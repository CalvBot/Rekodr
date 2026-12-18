// Waveforms: every audio track of a saved clip or session (the approach of Compress for Discord's Waveform.cs).
//
// The finest level holds the loudest sample of each slice, a millisecond at the default Waveform detail, so zoomed all
// the way in there's still detail; each level above holds the loudest of two below it, so drawing any zoom reads only a
// value or two per pixel. Values are one byte, the square root of the level, which is the scale it's drawn at.
//
// It's measured in chunks of WAVE_CHUNK slices (10 s at 1 ms): the part on screen first, then outwards from it, by a
// few export workers at once, each reading a run of up to 30 chunks of every track (each to mono at 8 kHz, padded so a
// short one doesn't end the others, merged one track per channel, raw 16-bit samples on its stdout). So a long
// session's waveform pops in where you're looking rather than from the start. The measure is kept with the clip, in
// Data\<name>.wave (lib_wave_path): it lives as long as the clip, and goes, or is renamed, with it.
//
// A saved clip or session is measured once its save finishes (wave_after_save): one file at a time, in save order,
// by one export worker at idle priority, so the editor finds it ready. A file being measured is measured once: the
// editor opening it shares that measure, and its view goes first.
//
// The .wave format is wavefile.cpp's, with every track of the file. Its header is written last, once every chunk is
// measured, so a file left half-made isn't read.
//
// Only the coarse levels (from WAVE_DISK_LEVELS up, 32 ms a value and wider) are held in memory, a 32nd of the file.
// The fine ones go to the file as each chunk is measured, and the editor zoomed in that far reads them back a chunk
// at a time, keeping the last few it read (wave_fine).
//
// The workers write while the window reads; a chunk is marked known (with a barrier) once its levels are built and
// written, and a stale read only means it shows a moment late. The workers and the window each hold a reference,
// and whichever lets go last frees it.

enum {
    WAVE_SAMPLE_RATE = 8000,
    WAVE_CHUNK = 10000, // slices in a chunk: 10 s at 1 ms, 100 s at 10 ms
    WAVE_RUN_CHUNKS = 30,                  // the most one worker measures: fewer means following the view sooner
    WAVE_MAX_WORKERS = 4,
    WAVE_DISK_LEVELS = 5, // the fine levels, kept only in the file
    WAVE_CACHE = 128,     // fine chunks the editor keeps: a lane zoomed in that far shows 7 at most
};
static_assert(WAVE_CHUNK % (1 << (WAVE_DISK_LEVELS - 1)) == 0, "a chunk is a whole number of each fine level's values");
enum : u8 { WAVE_UNKNOWN, WAVE_CLAIMED, WAVE_KNOWN };
enum : u32 {
    WAVE_BACKGROUND = 1, // measured after its save: one worker at idle priority, no lanes
    WAVE_AGAIN = 2,      // measured again: the .wave isn't read, nor a measure running shared
};

// Where fine level l starts in a chunk's fine values (each level's in turn), and their size
static constexpr i32 wave_fine_at(i32 l) { return l ? wave_fine_at(l - 1) + (WAVE_CHUNK >> (l - 1)) : 0; }
enum { WAVE_FINE_BYTES = wave_fine_at(WAVE_DISK_LEVELS) };

struct WaveCached {
    i32 track, chunk; // chunk -1: empty
    u32 used;
};

struct WaveData {
    volatile LONG refs;
    volatile LONG wanted;  // the openers still holding it (wave_open); the last to let go stops the measure
    volatile LONG cancel;  // nobody wants it: stop measuring
    volatile LONG state;   // 0 measuring, 1 finished, 2 failed
    volatile LONG known_count, failed_runs, workers;
    volatile f64  view_from, view_to; // what the editor shows, so that's measured first
    SRWLOCK       lock;    // claiming chunks, and building the coarse levels above them
    HANDLE        fh;      // the .wave, read and written at given places by the workers and the window
    i32  count;            // tracks measured: every audio track of the file, in its order
    i32  ms;               // a slice's span: the file's own, else the Waveform detail it's measured at
    i32  max_workers;
    u32  flags;            // WAVE_BACKGROUND, WAVE_AGAIN
    i32  lanes;            // the tracks the editor shows...
    i32  map[MEDIA_MAX_TRACKS]; // ...and which of the file's each one is
    i32  slices, levels, chunks;
    i32  fine;             // the levels kept only in the file: WAVE_DISK_LEVELS, or all of them when there are fewer
    i32  size[WAVE_MAX_LEVELS]; // entries in each level
    i64  at[WAVE_MAX_LEVELS];   // where each level starts in a track's bytes
    i64  track_bytes;
    u8  *lvl[MEDIA_MAX_TRACKS][WAVE_MAX_LEVELS]; // the coarse levels; 0 for the fine ones
    u8  *block;            // every coarse level of every track, one allocation
    volatile u8 *known;    // each chunk's WAVE_UNKNOWN / CLAIMED / KNOWN
    WaveCached cached[WAVE_CACHE]; // the window's: fine chunks read back from the file...
    u8  *cache;                    // ...their values, WAVE_FINE_BYTES each
    u32  cache_tick;
    i32  cache_last;
    Path src, file;        // the video, and its .wave
    f64  duration;
    u64  started;
};

// The waveforms being read or measured, so a file is measured once at a time
static SRWLOCK    g_wave_lock = SRWLOCK_INIT;
static WaveData  *g_wave_open[8];
static i32        g_wave_open_count;

static void wave_release(WaveData *w)
{
    if (!w) return;
    AcquireSRWLockExclusive(&g_wave_lock);
    bool last = !InterlockedDecrement(&w->refs);
    if (last)
        for (i32 i = 0; i < g_wave_open_count; i++)
            if (g_wave_open[i] == w) g_wave_open[i] = g_wave_open[--g_wave_open_count];
    ReleaseSRWLockExclusive(&g_wave_lock);
    if (!last) return;
    if (w->fh != INVALID_HANDLE_VALUE) CloseHandle(w->fh);
    if (w->block) HeapFree(GetProcessHeap(), 0, w->block);
    if (w->cache) HeapFree(GetProcessHeap(), 0, w->cache);
    if (w->known) HeapFree(GetProcessHeap(), 0, (void *)w->known);
    HeapFree(GetProcessHeap(), 0, w);
}

static u8 wave_encode(i32 sample)
{
    f64 v = ceil(sqrt(sample / 32768.0) * 255);
    return (u8)(v > 255 ? 255 : v);
}

// Reads or writes n bytes at `at` in the .wave. Workers and the window share the handle, so each says where.
static bool wave_io(const WaveData *w, bool write, i64 at, void *p, i64 n)
{
    return wave_file_io(w->fh, write, at, p, n);
}

// Where track c's level l value i is in the .wave
static i64 wave_pos(const WaveData *w, i32 c, i32 l, i64 i)
{
    return (i64)sizeof(WaveHead) + c * w->track_bytes + w->at[l] + i;
}

// How many of fine level l's values chunk k has
static i32 wave_fine_len(const WaveData *w, i32 l, i32 k)
{
    i32 per = WAVE_CHUNK >> l, n = w->size[l] - k * per;
    return n < per ? n : per;
}

// The coarse levels from `from` up, for entries lo..hi of the one below (a stretch just measured). Under the lock:
// two workers finishing neighbouring chunks share the entries above their edge.
static void wave_build(WaveData *w, i32 from, i32 lo, i32 hi)
{
    for (i32 l = from; l < w->levels; l++) {
        lo >>= 1;
        hi = (hi + 1) >> 1;
        if (hi > w->size[l]) hi = w->size[l];
        i32 below = w->size[l - 1];
        for (i32 c = 0; c < w->count; c++) {
            u8 *b = w->lvl[c][l - 1], *h = w->lvl[c][l];
            for (i32 i = lo; i < hi; i++) {
                u8 x = b[2 * i], y = 2 * i + 1 < below ? b[2 * i + 1] : 0;
                h[i] = x > y ? x : y;
            }
        }
    }
}

// Lets the window see chunk k.
static void wave_known(WaveData *w, i32 k)
{
    MemoryBarrier();
    w->known[k] = WAVE_KNOWN;
    InterlockedIncrement(&w->known_count);
}

// Chunk k is measured. `fine` holds each track's fine levels of it (WAVE_FINE_BYTES a track, only level 0 filled
// in), or is 0 when it's silence. Builds the levels above, writes the fine ones to the file, then lets the window
// see it.
static void wave_chunk_done(WaveData *w, i32 k, u8 *fine)
{
    for (i32 c = 0; fine && c < w->count; c++) {
        u8 *f = fine + c * WAVE_FINE_BYTES;
        for (i32 l = 1; l < w->fine; l++) {
            const u8 *b = f + wave_fine_at(l - 1);
            u8 *h = f + wave_fine_at(l);
            i32 nb = wave_fine_len(w, l - 1, k), nh = wave_fine_len(w, l, k);
            for (i32 i = 0; i < nh; i++) {
                u8 x = b[2 * i], y = 2 * i + 1 < nb ? b[2 * i + 1] : 0;
                h[i] = x > y ? x : y;
            }
        }
        for (i32 l = 0; l < w->fine; l++)
            wave_io(w, true, wave_pos(w, c, l, (i64)k * (WAVE_CHUNK >> l)), f + wave_fine_at(l), wave_fine_len(w, l, k));
    }
    AcquireSRWLockExclusive(&w->lock);
    if (fine && w->fine < w->levels) {
        // The first coarse level, from the finest below it. A value at the chunk's edge takes in the next chunk's
        // too, so it keeps the louder.
        i32 l = w->fine, a = k * (WAVE_CHUNK >> (l - 1)), n = wave_fine_len(w, l - 1, k);
        for (i32 c = 0; c < w->count; c++) {
            const u8 *b = fine + c * WAVE_FINE_BYTES + wave_fine_at(l - 1);
            u8 *h = w->lvl[c][l];
            for (i32 i = 0; i < n; i++)
                if (b[i] > h[(a + i) >> 1]) h[(a + i) >> 1] = b[i];
        }
        wave_build(w, l + 1, a >> 1, (a + n + 1) >> 1);
    }
    wave_known(w, k);
    ReleaseSRWLockExclusive(&w->lock);
    ui_wake();
}

// Reads the coarse levels from the file's .wave when it's of this file: the same tracks and length, at this
// resolution, and finished.
static bool wave_load(WaveData *w)
{
    WaveHead h = {};
    LARGE_INTEGER size = {};
    bool ok = wave_io(w, false, 0, &h, sizeof h) && !memcmp(h.magic, "RKWV", 4) && (i32)h.ms == w->ms &&
              (i32)h.tracks == w->count && (i32)h.levels == w->levels && h.values == w->slices &&
              GetFileSizeEx(w->fh, &size) && size.QuadPart == (i64)sizeof h + w->count * w->track_bytes;
    for (i32 c = 0; ok && c < w->count; c++)
        for (i32 l = w->fine; ok && l < w->levels; l++)
            ok = wave_io(w, false, wave_pos(w, c, l, 0), w->lvl[c][l], w->size[l]);
    if (!ok) return false;
    for (i32 k = 0; k < w->chunks; k++) wave_known(w, k);
    ui_wake();
    return true;
}

// Empties the .wave and sizes it for this file, every value 0 until measured.
static bool wave_clear(WaveData *w)
{
    LARGE_INTEGER zero = {}, end = {};
    end.QuadPart = (i64)sizeof(WaveHead) + w->count * w->track_bytes;
    return SetFilePointerEx(w->fh, zero, 0, FILE_BEGIN) && SetEndOfFile(w->fh) &&
           SetFilePointerEx(w->fh, end, 0, FILE_BEGIN) && SetEndOfFile(w->fh);
}

// Every chunk is measured: the coarse levels, held in memory until now, go in after the fine ones the chunks wrote,
// then the header, and the file can be read.
static void wave_finish(WaveData *w)
{
    bool ok = true;
    for (i32 c = 0; ok && c < w->count; c++)
        for (i32 l = w->fine; ok && l < w->levels; l++)
            ok = wave_io(w, true, wave_pos(w, c, l, 0), w->lvl[c][l], w->size[l]);
    if (ok) wave_head_write(w->fh, w->ms, w->count, w->levels, 0, w->slices);
}

// Track c's fine values of chunk k (as wave_fine_at lays them out), read from the file the first time; 0 if it
// can't be read. The window's thread only.
static const u8 *wave_fine(WaveData *w, i32 c, i32 k)
{
    WaveCached *e = w->cached;
    if (!w->cache) {
        w->cache = (u8 *)HeapAlloc(GetProcessHeap(), 0, (size_t)WAVE_CACHE * WAVE_FINE_BYTES);
        if (!w->cache) return 0;
        for (i32 i = 0; i < WAVE_CACHE; i++) e[i] = {0, -1, 0};
    }
    i32 last = w->cache_last;
    if (e[last].track == c && e[last].chunk == k) return w->cache + (size_t)last * WAVE_FINE_BYTES;
    i32 slot = 0;
    for (i32 i = 0; i < WAVE_CACHE; i++) {
        if (e[i].track == c && e[i].chunk == k) {
            e[i].used = ++w->cache_tick;
            w->cache_last = i;
            return w->cache + (size_t)i * WAVE_FINE_BYTES;
        }
        if (e[i].used < e[slot].used) slot = i;
    }
    u8 *f = w->cache + (size_t)slot * WAVE_FINE_BYTES;
    e[slot] = {0, -1, 0};
    for (i32 l = 0; l < w->fine; l++)
        if (!wave_io(w, false, wave_pos(w, c, l, (i64)k * (WAVE_CHUNK >> l)), f + wave_fine_at(l),
                     wave_fine_len(w, l, k)))
            return 0;
    e[slot] = {c, k, ++w->cache_tick};
    w->cache_last = slot;
    return f;
}

// Picks the next stretch to measure and claims it: the first chunk not yet taken from the left of the view, else
// the nearest one outside it, then the ones after it up to a run. False when every chunk is taken.
static bool wave_claim(WaveData *w, i32 *first, i32 *end)
{
    f64 vf = w->view_from, vt = w->view_to;
    f64 chunk_s = WAVE_CHUNK * w->ms / 1000.0;
    i32 a = (i32)(vf / chunk_s), b = (i32)(vt / chunk_s);
    if (a < 0) a = 0;
    if (b >= w->chunks) b = w->chunks - 1;
    if (b < a) b = a;
    AcquireSRWLockExclusive(&w->lock);
    i32 k = -1;
    for (i32 i = a; i <= b && i < w->chunks && k < 0; i++)
        if (w->known[i] == WAVE_UNKNOWN) k = i;
    for (i32 d = 1; k < 0 && (a - d >= 0 || b + d < w->chunks); d++) {
        if (b + d < w->chunks && w->known[b + d] == WAVE_UNKNOWN) k = b + d;
        else if (a - d >= 0 && w->known[a - d] == WAVE_UNKNOWN) k = a - d;
    }
    if (k >= 0) {
        i32 e = k;
        while (e < w->chunks && e - k < WAVE_RUN_CHUNKS && w->known[e] == WAVE_UNKNOWN) w->known[e++] = WAVE_CLAIMED;
        *first = k;
        *end = e;
    }
    ReleaseSRWLockExclusive(&w->lock);
    return k >= 0;
}

// Measures chunks first..end-1 with one export worker. Returns false if it read no sound.
static bool wave_measure(WaveData *w, i32 first, i32 end)
{
    i32 n = w->count;
    i32 s0 = first * WAVE_CHUNK, s1 = end * WAVE_CHUNK < w->slices ? end * WAVE_CHUNK : w->slices;
    // Each track as 8 kHz mono s16, padded or cut to the stretch's length, the tracks side by side as channels.
    i32 per_slice = WAVE_SAMPLE_RATE / 1000 * w->ms;
    i64 samples = (i64)(s1 - s0) * per_slice;
    char *graph = (char *)HeapAlloc(GetProcessHeap(), 0, 16384);
    i32 gl = 0;
    for (i32 c = 0; c < n; c++)
        gl += snprintf(graph + gl, 16384 - gl,
                       "%s[0:a:%d]aformat=channel_layouts=mono,aresample=%d,aformat=sample_fmts=s16:channel_layouts=mono:"
                       "sample_rates=%d,apad=whole_len=%lld,atrim=end_sample=%lld[w%d]",
                       c ? ";" : "", c, (int)WAVE_SAMPLE_RATE, (int)WAVE_SAMPLE_RATE, samples, samples, c);
    if (n > 1) {
        gl += snprintf(graph + gl, 16384 - gl, ";");
        for (i32 c = 0; c < n; c++) gl += snprintf(graph + gl, 16384 - gl, "[w%d]", c);
        gl += snprintf(graph + gl, 16384 - gl, "amerge=inputs=%d[w]", n);
    }
    MediaJob *j = (MediaJob *)malloc(sizeof(MediaJob));
    if (!j) {
        HeapFree(GetProcessHeap(), 0, graph);
        return false;
    }
    media_job_reset(j);
    MediaIn *in = media_add_input(j, w->src, false);
    if (s0 > 0) in->seek_us = (i64)s0 * w->ms * 1000;
    in->duration_us = (i64)(s1 - s0) * w->ms * 1000;
    j->graph = graph;
    str_set(media_add_output(j, n > 1 ? "w" : "w0", false)->encoder, "pcm_s16le");
    j->out_path = Path{L"pipe:1"};
    str_set(j->out_format, "s16le");
    Proc p = {};
    bool started = export_media_start(j, w->flags & WAVE_BACKGROUND ? EXPORT_IDLE : 0, &p);
    free(j);
    HeapFree(GetProcessHeap(), 0, graph);
    if (!started) return false;

    i32 frame = 2 * n; // one sample of every track
    u8 *buf = (u8 *)HeapAlloc(GetProcessHeap(), 0, 1 << 16);
    u8 *fine = (u8 *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (size_t)n * WAVE_FINE_BYTES); // the chunk's
    if (!buf || !fine) {
        if (buf) HeapFree(GetProcessHeap(), 0, buf);
        if (fine) HeapFree(GetProcessHeap(), 0, fine);
        proc_kill(&p);
        proc_close(&p);
        return false;
    }
    i32 have = 0, in_slice = 0, slice = s0, chunk = first;
    i32 peak[MEDIA_MAX_TRACKS] = {};
    u64 got = 0;
    for (;;) {
        if (w->cancel) break;
        DWORD r = 0;
        if (!ReadFile(p.out, buf + have, (DWORD)((1 << 16) - have), &r, 0) || !r) break;
        got += r;
        have += (i32)r;
        i32 i = 0;
        for (; i + frame <= have && slice < s1; i += frame) {
            const i16 *s = (const i16 *)(buf + i);
            for (i32 c = 0; c < n; c++) {
                i32 v = s[c] < 0 ? -(i32)s[c] : s[c];
                if (v > peak[c]) peak[c] = v;
            }
            if (++in_slice < per_slice) continue;
            for (i32 c = 0; c < n; c++) {
                fine[c * WAVE_FINE_BYTES + slice - chunk * WAVE_CHUNK] = wave_encode(peak[c]);
                peak[c] = 0;
            }
            in_slice = 0;
            slice++;
            if (slice == (chunk + 1) * WAVE_CHUNK && chunk < end) {
                wave_chunk_done(w, chunk++, fine);
                memset(fine, 0, (size_t)n * WAVE_FINE_BYTES);
            }
        }
        memmove(buf, buf + i, have - i);
        have -= i;
    }
    HeapFree(GetProcessHeap(), 0, buf);
    if (w->cancel) proc_kill(&p);
    i32 code = proc_wait(&p, 10000);
    proc_close(&p);
    if (!w->cancel) {
        if (in_slice && slice < s1)
            for (i32 c = 0; c < n; c++) fine[c * WAVE_FINE_BYTES + slice - chunk * WAVE_CHUNK] = wave_encode(peak[c]);
        // What the sound didn't reach is silence.
        if (chunk < end) wave_chunk_done(w, chunk++, fine);
        while (chunk < end) wave_chunk_done(w, chunk++, 0);
    }
    HeapFree(GetProcessHeap(), 0, fine);
    if (w->cancel) return false;
    if (!got) {
        log_line("waveform: no sound read from %.0f s (exit code %d)", s0 * w->ms / 1000.0, code);
        return false;
    }
    return true;
}

static DWORD WINAPI wave_worker(void *arg)
{
    WaveData *w = (WaveData *)arg;
    i32 first, end;
    while (!w->cancel && wave_claim(w, &first, &end))
        if (!wave_measure(w, first, end)) InterlockedIncrement(&w->failed_runs);
    // The last one out says how it went, and finishes the file when it all read.
    if (!InterlockedDecrement(&w->workers) && !w->cancel) {
        bool ok = w->failed_runs == 0 && w->known_count == w->chunks;
        if (ok) {
            wave_finish(w);
            log_line("waveform: %d tracks, %.0f s measured in %.1f s", w->count, w->duration,
                     (GetTickCount64() - w->started) / 1000.0);
        }
        InterlockedExchange(&w->state, ok ? 1 : 2);
        ui_wake();
    }
    wave_release(w);
    return 0;
}

// Reads the .wave, or starts the workers measuring into it.
static DWORD WINAPI wave_thread(void *arg)
{
    WaveData *w = (WaveData *)arg;
    if (!(w->flags & WAVE_AGAIN) && wave_load(w)) {
        InterlockedExchange(&w->state, 1);
        ui_wake();
        wave_release(w);
        return 0;
    }
    if (!wave_clear(w)) {
        log_line("waveform: couldn't make %ls (error %lu)", w->file.s, GetLastError());
        InterlockedExchange(&w->state, 2);
        ui_wake();
        wave_release(w);
        return 0;
    }
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    i32 n = (i32)si.dwNumberOfProcessors / 2;
    n = n < 1 ? 1 : n > w->max_workers ? w->max_workers : n;
    if (n > w->chunks) n = w->chunks;
    // This thread's reference goes to the first worker; each other one takes its own.
    InterlockedExchange(&w->workers, n);
    InterlockedAdd(&w->refs, n - 1);
    for (i32 i = 1; i < n; i++) {
        HANDLE th = thread_start(wave_worker, w);
        if (th) {
            CloseHandle(th);
        } else { // fewer workers, that's all: this thread is one, so the count can't reach 0 here
            InterlockedDecrement(&w->workers);
            wave_release(w);
        }
    }
    return wave_worker(w);
}

// Sets the editor's lanes: `tracks` (n of them) are the file's tracks it shows.
static void wave_lanes(WaveData *w, const i32 *tracks, i32 n)
{
    i32 lanes = 0;
    for (i32 i = 0; i < n && lanes < MEDIA_MAX_TRACKS; i++)
        if (tracks[i] >= 0 && tracks[i] < w->count) w->map[lanes++] = tracks[i];
    MemoryBarrier();
    w->lanes = lanes;
}

// Slices of `ms` in `duration` seconds
static i32 wave_slices(f64 duration, i32 ms)
{
    i32 s = (i32)ceil(duration * 1000.0 / ms);
    return s < 1 ? 1 : s;
}

// A waveform of `file_tracks` tracks and `duration` seconds kept in `file`, opened, with nothing read or measured
// yet: at the detail the file was made at when it's of this file (unless it's WAVE_AGAIN), else at `ms`. One
// reference, one opener. 0 if it can't be made.
static WaveData *wave_new(const Path &file, f64 duration, i32 file_tracks, i32 ms, u32 flags)
{
    WaveData *w = (WaveData *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(WaveData));
    if (!w) return 0;
    InitializeSRWLock(&w->lock);
    w->refs = w->wanted = 1;
    w->fh = INVALID_HANDLE_VALUE;
    w->count = file_tracks;
    w->flags = flags;
    w->max_workers = flags & WAVE_BACKGROUND ? 1 : WAVE_MAX_WORKERS;
    w->duration = duration;
    w->started = GetTickCount64();
    w->file = file;
    Path dir = file;
    if (wchar_t *slash = wcsrchr(dir.s, L'\\')) *slash = 0;
    SHCreateDirectoryExW(0, dir.s, 0);
    // Shared for writing and deleting: a measure stopping may still hold it while it's measured again, renamed or
    // put in the Recycle Bin with its clip.
    w->fh = CreateFileW(file.s, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        0, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    if (w->fh == INVALID_HANDLE_VALUE) {
        log_line("waveform: couldn't open %ls (error %lu)", file.s, GetLastError());
        wave_release(w);
        return 0;
    }
    w->ms = wave_ms_valid(ms);
    WaveHead h = {};
    if (!(flags & WAVE_AGAIN) && wave_io(w, false, 0, &h, sizeof h) && !memcmp(h.magic, "RKWV", 4) &&
        wave_ms_valid((i32)h.ms) == (i32)h.ms && (i32)h.tracks == file_tracks &&
        h.values == wave_slices(duration, (i32)h.ms))
        w->ms = (i32)h.ms;
    w->slices = wave_slices(duration, w->ms);
    w->chunks = (w->slices + WAVE_CHUNK - 1) / WAVE_CHUNK;
    w->view_to = duration;
    i64 size[WAVE_MAX_LEVELS];
    w->levels = wave_layout(w->slices, size, w->at, &w->track_bytes);
    for (i32 l = 0; l < w->levels; l++) w->size[l] = (i32)size[l];
    w->fine = w->levels < WAVE_DISK_LEVELS ? w->levels : WAVE_DISK_LEVELS;
    i64 coarse = w->track_bytes - w->at[w->fine - 1] - w->size[w->fine - 1];
    w->block = coarse ? (u8 *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (size_t)(coarse * file_tracks)) : 0;
    w->known = (volatile u8 *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (size_t)w->chunks);
    if ((coarse && !w->block) || !w->known) {
        wave_release(w);
        return 0;
    }
    u8 *at = w->block;
    for (i32 c = 0; c < file_tracks; c++)
        for (i32 l = w->fine; l < w->levels; l++) {
            w->lvl[c][l] = at;
            at += w->size[l];
        }
    return w;
}

// The memory a waveform holds while it's open: its coarse levels, the editor's fine chunks and each worker's chunk.
static i64 wave_memory(const WaveData *w)
{
    i64 coarse = w->track_bytes - w->at[w->fine - 1] - w->size[w->fine - 1];
    return coarse * w->count + (i64)WAVE_CACHE * WAVE_FINE_BYTES + (i64)w->max_workers * w->count * WAVE_FINE_BYTES;
}

// The waveform of a file with `file_tracks` audio tracks, read from its .wave `file` or else measured into it, every
// track, at `ms` (the Waveform detail). `tracks` (n of them) are the ones the editor shows, its lanes: wave_peak's
// track is an index into them; a measure after a save (WAVE_BACKGROUND) shows none. When `file` is being measured
// already, this shares that measure, unless it's WAVE_AGAIN. Returns the waveform to read (the caller lets go with
// wave_close), or 0 without sound.
static WaveData *wave_open(const Path &src, const Path &file, f64 duration, i32 file_tracks, const i32 *tracks, i32 n,
                           i32 ms, u32 flags = 0)
{
    if (file_tracks <= 0 || duration <= 0 || (n <= 0 && !(flags & WAVE_BACKGROUND))) return 0;
    if (file_tracks > MEDIA_MAX_TRACKS) file_tracks = MEDIA_MAX_TRACKS;
    AcquireSRWLockExclusive(&g_wave_lock);
    for (i32 i = 0; i < g_wave_open_count && !(flags & WAVE_AGAIN); i++) {
        WaveData *o = g_wave_open[i];
        if (o->cancel || o->count != file_tracks || o->duration != duration || _wcsicmp(o->file.s, file.s)) continue;
        InterlockedIncrement(&o->refs);
        InterlockedIncrement(&o->wanted);
        ReleaseSRWLockExclusive(&g_wave_lock);
        if (n > 0) wave_lanes(o, tracks, n);
        return o;
    }
    ReleaseSRWLockExclusive(&g_wave_lock);
    WaveData *w = wave_new(file, duration, file_tracks, ms, flags);
    if (!w) return 0;
    wave_lanes(w, tracks, n);
    w->src = src;
    w->refs = 2; // the caller's and the thread's
    AcquireSRWLockExclusive(&g_wave_lock);
    if (g_wave_open_count < COUNT(g_wave_open)) g_wave_open[g_wave_open_count++] = w;
    ReleaseSRWLockExclusive(&g_wave_lock);
    HANDLE th = thread_start(wave_thread, w);
    if (!th) {
        w->refs = 1;
        wave_release(w);
        return 0;
    }
    CloseHandle(th);
    return w;
}

// Lets go of it, and stops measuring (if it still is) when nobody else holds it.
static void wave_close(WaveData **w)
{
    if (!*w) return;
    if (!InterlockedDecrement(&(*w)->wanted)) InterlockedExchange(&(*w)->cancel, 1);
    wave_release(*w);
    *w = 0;
}

// Saved files waiting to be measured, in save order: each the video, its .wave and the Waveform detail
static struct {
    SRWLOCK lock;
    Path    src[32], file[32];
    i32     ms[32];
    i32     count;
    bool    running;
} g_wave_queue = {SRWLOCK_INIT};

// Whether saved files are waiting to be measured, or one is being measured
static bool wave_queue_busy()
{
    AcquireSRWLockShared(&g_wave_queue.lock);
    bool busy = g_wave_queue.running;
    ReleaseSRWLockShared(&g_wave_queue.lock);
    return busy;
}

static DWORD WINAPI wave_queue_thread(void *)
{
    for (;;) {
        Path src, file;
        AcquireSRWLockExclusive(&g_wave_queue.lock);
        if (!g_wave_queue.count) {
            g_wave_queue.running = false;
            ReleaseSRWLockExclusive(&g_wave_queue.lock);
            return 0;
        }
        src = g_wave_queue.src[0];
        file = g_wave_queue.file[0];
        i32 ms = g_wave_queue.ms[0];
        g_wave_queue.count--;
        memmove(g_wave_queue.src, g_wave_queue.src + 1, g_wave_queue.count * sizeof(Path));
        memmove(g_wave_queue.file, g_wave_queue.file + 1, g_wave_queue.count * sizeof(Path));
        memmove(g_wave_queue.ms, g_wave_queue.ms + 1, g_wave_queue.count * sizeof(i32));
        ReleaseSRWLockExclusive(&g_wave_queue.lock);
        MediaInfo m;
        char tagged[512];
        if (!lib_probe(src, &m, tagged, sizeof tagged) || m.track_count <= 0) continue;
        WaveData *w = wave_open(src, file, m.duration, m.track_count, 0, 0, ms, WAVE_BACKGROUND);
        while (w && !w->state) Sleep(250);
        wave_close(&w);
    }
}

// A clip or session (`path`, UTF-8) was saved: measure its waveform into Data\<name>.wave, after the ones before it.
static void wave_after_save(const char *path)
{
    if (!g_app.config.save_dir.s[0]) return;
    wchar_t src[MAX_PATH], stem[256];
    utf8_to_wide(path, src, COUNT(src));
    const wchar_t *name = wcsrchr(src, L'\\');
    swprintf(stem, COUNT(stem), L"%s", name ? name + 1 : src);
    if (wchar_t *dot = wcsrchr(stem, L'.')) *dot = 0;
    Path file = {};
    swprintf(file.s, MAX_PATH, L"%s\\%s.wave", save_data_dir(g_app.config.save_dir).s, stem);
    AcquireSRWLockExclusive(&g_wave_queue.lock);
    bool start = false;
    if (g_wave_queue.count < COUNT(g_wave_queue.src)) {
        swprintf(g_wave_queue.src[g_wave_queue.count].s, MAX_PATH, L"%s", src);
        g_wave_queue.ms[g_wave_queue.count] = g_app.config.wave_ms;
        g_wave_queue.file[g_wave_queue.count++] = file;
        start = !g_wave_queue.running;
        g_wave_queue.running = true;
    }
    ReleaseSRWLockExclusive(&g_wave_queue.lock);
    if (!start) return;
    HANDLE th = thread_start(wave_queue_thread, 0);
    if (th) {
        CloseHandle(th);
        return;
    }
    AcquireSRWLockExclusive(&g_wave_queue.lock);
    g_wave_queue.running = false;
    ReleaseSRWLockExclusive(&g_wave_queue.lock);
}

// What the editor shows, so it's measured first.
static void wave_view(WaveData *w, f64 from, f64 to)
{
    if (!w) return;
    w->view_from = from;
    w->view_to = to;
}

// The loudest sample (0..1, as a linear amplitude) of the editor's track `lane` between t0 and t1 seconds, read from
// the level where that's a value or two: a fine one from the file. False if none of it has been measured yet. The
// window's thread only.
static bool wave_peak(WaveData *w, i32 lane, f64 t0, f64 t1, f32 *out)
{
    *out = 0;
    if (!w || lane < 0 || lane >= w->lanes) return false;
    i32 c = w->map[lane];
    f64 s0 = t0 * 1000.0 / w->ms, s1 = t1 * 1000.0 / w->ms;
    if (s1 < s0 + 1e-6) s1 = s0 + 1e-6;
    if (s0 < 0) s0 = 0;
    if (s1 > w->slices) s1 = w->slices;
    if (s0 >= s1) return false;
    i32 k0 = (i32)(s0 / (f64)WAVE_CHUNK), k1 = (i32)((s1 - 1e-6) / (f64)WAVE_CHUNK);
    bool any = false;
    for (i32 k = k0; k <= k1 && k < w->chunks && !any; k++) any = w->known[k] == WAVE_KNOWN;
    if (!any) return false;
    MemoryBarrier();
    i32 level = 0;
    for (f64 span = s1 - s0; span >= 2 && level + 1 < w->levels; span /= 2) level++;
    f64 scale = (f64)(1 << level);
    i32 i0 = (i32)(s0 / scale), i1 = (i32)ceil(s1 / scale);
    if (i0 < 0) i0 = 0;
    if (i1 <= i0) i1 = i0 + 1;
    if (i1 > w->size[level]) i1 = w->size[level];
    u8 m = 0;
    if (level >= w->fine) {
        const u8 *a = w->lvl[c][level];
        for (i32 i = i0; i < i1; i++) m = a[i] > m ? a[i] : m;
    } else {
        i32 per = WAVE_CHUNK >> level;
        for (i32 i = i0; i < i1; i++) {
            i32 k = i / per;
            if (w->known[k] != WAVE_KNOWN) continue;
            const u8 *f = wave_fine(w, c, k);
            u8 v = f ? f[wave_fine_at(level) + i - k * per] : 0;
            m = v > m ? v : m;
        }
    }
    f32 v = m / 255.f;
    *out = v * v;
    return true;
}

// The audio previews in thumbs (w*.bin): how many, and their size.
static void wave_cache_stats(i32 *files, u64 *bytes)
{
    *files = 0;
    *bytes = 0;
    Path pat = path_join(path_join(g_app.paths.local_dir, L"thumbs"), L"w*.bin");
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(pat.s, &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        (*files)++;
        *bytes += ((u64)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

// Cached waveforms not opened in this long are deleted when the editor opens a file
static const f64 WAVE_KEEP_DAYS = 30;

// Deletes the audio previews in thumbs not used in `days` (all of them when days <= 0). Returns how many went.
static i32 wave_cache_clear(f64 days)
{
    Path dir = path_join(g_app.paths.local_dir, L"thumbs");
    Path pat = path_join(dir, L"w*.bin");
    FILETIME now_ft;
    GetSystemTimeAsFileTime(&now_ft);
    u64 now = ((u64)now_ft.dwHighDateTime << 32) | now_ft.dwLowDateTime;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(pat.s, &fd);
    if (f == INVALID_HANDLE_VALUE) return 0;
    i32 n = 0;
    do {
        u64 t = ((u64)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
        if (days > 0 && now - t < (u64)(days * 864000000000.0)) continue;
        if (DeleteFileW(path_join(dir, fd.cFileName).s)) n++;
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return n;
}
