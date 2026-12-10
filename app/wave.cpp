// Waveforms: every audio track of a saved clip or session (the approach of Compress for Discord's Waveform.cs).
//
// The finest level holds the loudest sample of each millisecond, so zoomed all the way in there's still detail;
// each level above holds the loudest of two below it, so drawing any zoom reads only a value or two per pixel.
// Values are one byte, the square root of the level, which is the scale it's drawn at.
//
// It's measured in 10-second chunks: the part on screen first, then outwards from it, by a few export workers at once,
// each reading a run of up to 30 chunks of every track (each to mono at 8 kHz, padded so a short one doesn't end
// the others, merged one track per channel, raw 16-bit samples on its stdout). So a long session's waveform pops in
// where you're looking rather than from the start. A finished measure is kept with the clip, in
// Data\<name>.wave (lib_wave_path): it lives as long as the clip, and goes, or is renamed, with it.
//
// A saved clip or session is measured once its save finishes (wave_after_save): one file at a time, in save order,
// by one export worker at idle priority, so the editor finds it ready. A file being measured is measured once: the
// editor opening it shares that measure, and its view goes first.
//
// A .wave file: a 64-byte header (WaveHead), then for each track its levels from the finest up, one byte a value.
// The levels' lengths follow from the finest's: each is half the one below, rounded up, down to one value.
//
// The workers write while the window reads; a chunk is marked known (with a barrier) once its levels are built, and
// a stale read only means it shows a moment late. The workers and the window each hold a reference, and whichever
// lets go last frees it.

enum {
    WAVE_RATE = 1000, // finest slices a second
    WAVE_SAMPLE_RATE = 8000,
    WAVE_PER_SLICE = WAVE_SAMPLE_RATE / WAVE_RATE,
    WAVE_CHUNK_S = 10,
    WAVE_CHUNK = WAVE_CHUNK_S * WAVE_RATE, // slices in a chunk
    WAVE_RUN_CHUNKS = 30,                  // the most one worker measures: fewer means following the view sooner
    WAVE_MAX_WORKERS = 4,
    WAVE_MAX_LEVELS = 32,
};
enum : u8 { WAVE_UNKNOWN, WAVE_CLAIMED, WAVE_KNOWN };

struct WaveHead {
    char magic[4];      // "RKWV"
    u32  ms;            // milliseconds a value of the finest level
    u32  tracks;
    u32  levels;
    i64  start_us;      // wall clock of the first value; 0 for a saved file
    i64  values;        // the finest level's length
    u8   reserved[24];
};
static_assert(sizeof(WaveHead) == 64, "a .wave header is 64 bytes");

struct WaveData {
    volatile LONG refs;
    volatile LONG wanted;  // the openers still holding it (wave_open); the last to let go stops the measure
    volatile LONG cancel;  // nobody wants it: stop measuring
    volatile LONG state;   // 0 measuring, 1 finished, 2 failed
    volatile LONG known_count, failed_runs, workers;
    volatile f64  view_from, view_to; // what the editor shows, so that's measured first
    SRWLOCK       lock;    // claiming chunks, and building the levels above them
    i32  count;            // tracks measured: every audio track of the file, in its order
    i32  max_workers;
    u32  export_flags;     // EXPORT_IDLE for one measured after its save
    i32  lanes;            // the tracks the editor shows...
    i32  map[MEDIA_MAX_TRACKS]; // ...and which of the file's each one is
    i32  slices, levels, chunks;
    i32  size[WAVE_MAX_LEVELS];   // entries in each level
    u8  *lvl[MEDIA_MAX_TRACKS][WAVE_MAX_LEVELS];
    u8  *block;            // every level of every track, one allocation
    volatile u8 *known;    // each chunk's WAVE_UNKNOWN / CLAIMED / KNOWN
    u8   loudest[MEDIA_MAX_TRACKS];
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
    if (w->block) HeapFree(GetProcessHeap(), 0, w->block);
    if (w->known) HeapFree(GetProcessHeap(), 0, (void *)w->known);
    HeapFree(GetProcessHeap(), 0, w);
}

static u8 wave_encode(i32 sample)
{
    f64 v = ceil(sqrt(sample / 32768.0) * 255);
    return (u8)(v > 255 ? 255 : v);
}

// The levels above the finest, for slices lo..hi of it (a stretch just measured). Under the lock: two workers
// finishing neighbouring chunks share the entries above their edge.
static void wave_build(WaveData *w, i32 lo, i32 hi)
{
    for (i32 l = 1; l < w->levels; l++) {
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

// Chunk k is measured (or given up on): build above it, then let the window see it.
static void wave_chunk_done(WaveData *w, i32 k)
{
    i32 lo = k * WAVE_CHUNK, hi = lo + WAVE_CHUNK < w->slices ? lo + WAVE_CHUNK : w->slices;
    AcquireSRWLockExclusive(&w->lock);
    wave_build(w, lo, hi);
    for (i32 c = 0; c < w->count; c++)
        for (i32 i = lo; i < hi; i++)
            if (w->lvl[c][0][i] > w->loudest[c]) w->loudest[c] = w->lvl[c][0][i];
    MemoryBarrier();
    w->known[k] = WAVE_KNOWN;
    ReleaseSRWLockExclusive(&w->lock);
    InterlockedIncrement(&w->known_count);
    ui_wake();
}

// The bytes of every level of one track
static i64 wave_track_bytes(const WaveData *w)
{
    i64 n = 0;
    for (i32 l = 0; l < w->levels; l++) n += w->size[l];
    return n;
}

// Reads the file's .wave when it's of this file: the same tracks and length, at this resolution.
static bool wave_load(WaveData *w)
{
    FILE *f = _wfopen(w->file.s, L"rb");
    if (!f) return false;
    WaveHead h = {};
    bool ok = fread(&h, sizeof h, 1, f) == 1 && !memcmp(h.magic, "RKWV", 4) && h.ms == 1000 / WAVE_RATE &&
              (i32)h.tracks == w->count && (i32)h.levels == w->levels && h.values == w->slices;
    i64 bytes = wave_track_bytes(w);
    for (i32 c = 0; ok && c < w->count; c++) ok = fread(w->lvl[c][0], 1, (size_t)bytes, f) == (size_t)bytes;
    fclose(f);
    if (!ok) return false;
    for (i32 k = 0; k < w->chunks; k++) wave_chunk_done(w, k);
    return true;
}

static void wave_save(const WaveData *w)
{
    Path tmp = {};
    swprintf(tmp.s, MAX_PATH, L"%s.tmp", w->file.s);
    FILE *f = _wfopen(tmp.s, L"wb");
    if (!f) return;
    WaveHead h = {};
    memcpy(h.magic, "RKWV", 4);
    h.ms = 1000 / WAVE_RATE;
    h.tracks = (u32)w->count;
    h.levels = (u32)w->levels;
    h.values = w->slices;
    bool ok = fwrite(&h, sizeof h, 1, f) == 1;
    i64 bytes = wave_track_bytes(w);
    for (i32 c = 0; ok && c < w->count; c++) ok = fwrite(w->lvl[c][0], 1, (size_t)bytes, f) == (size_t)bytes;
    fclose(f);
    if (ok) MoveFileExW(tmp.s, w->file.s, MOVEFILE_REPLACE_EXISTING);
    else DeleteFileW(tmp.s);
}

// Picks the next stretch to measure and claims it: the first chunk not yet taken from the left of the view, else
// the nearest one outside it, then the ones after it up to a run. False when every chunk is taken.
static bool wave_claim(WaveData *w, i32 *first, i32 *end)
{
    f64 vf = w->view_from, vt = w->view_to;
    i32 a = (i32)(vf / (f64)WAVE_CHUNK_S), b = (i32)(vt / (f64)WAVE_CHUNK_S);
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
    i64 samples = (i64)(s1 - s0) * WAVE_PER_SLICE;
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
    if (s0 > 0) in->seek_us = (i64)s0 * 1000000 / WAVE_RATE;
    in->duration_us = (i64)(s1 - s0) * 1000000 / WAVE_RATE;
    j->graph = graph;
    str_set(media_add_output(j, n > 1 ? "w" : "w0", false)->encoder, "pcm_s16le");
    j->out_path = Path{L"pipe:1"};
    str_set(j->out_format, "s16le");
    Proc p = {};
    bool started = export_media_start(j, w->export_flags, &p);
    free(j);
    HeapFree(GetProcessHeap(), 0, graph);
    if (!started) return false;

    i32 frame = 2 * n; // one sample of every track
    u8 *buf = (u8 *)HeapAlloc(GetProcessHeap(), 0, 1 << 16);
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
            if (++in_slice < WAVE_PER_SLICE) continue;
            for (i32 c = 0; c < n; c++) {
                w->lvl[c][0][slice] = wave_encode(peak[c]);
                peak[c] = 0;
            }
            in_slice = 0;
            slice++;
            if (slice == (chunk + 1) * WAVE_CHUNK && chunk < end) wave_chunk_done(w, chunk++);
        }
        memmove(buf, buf + i, have - i);
        have -= i;
    }
    HeapFree(GetProcessHeap(), 0, buf);
    if (w->cancel) proc_kill(&p);
    i32 code = proc_wait(&p, 10000);
    proc_close(&p);
    if (w->cancel) return false;
    if (in_slice && slice < s1) {
        for (i32 c = 0; c < n; c++) w->lvl[c][0][slice] = wave_encode(peak[c]);
    }
    // What the sound didn't reach is silence.
    while (chunk < end) wave_chunk_done(w, chunk++);
    if (!got) {
        log_line("waveform: no sound read from %.0f s (exit code %d)", s0 / (f64)WAVE_RATE, code);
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
    // The last one out says how it went, and keeps it when it all read.
    if (!InterlockedDecrement(&w->workers) && !w->cancel) {
        bool ok = w->failed_runs == 0 && w->known_count == w->chunks;
        if (ok) {
            wave_save(w);
            log_line("waveform: %d tracks, %.0f s measured in %.1f s", w->count, w->duration,
                     (GetTickCount64() - w->started) / 1000.0);
        }
        InterlockedExchange(&w->state, ok ? 1 : 2);
        ui_wake();
    }
    wave_release(w);
    return 0;
}

// Reads the .wave, or starts the workers measuring.
static DWORD WINAPI wave_thread(void *arg)
{
    WaveData *w = (WaveData *)arg;
    if (wave_load(w)) {
        InterlockedExchange(&w->state, 1);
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

// The waveform of a file with `file_tracks` audio tracks, read from its .wave `file` or else measured into it, every
// track. `tracks` (n of them) are the ones the editor shows, its lanes: wave_peak's track is an index into them; a
// measure after a save shows none (background). When `file` is being measured already, this shares that measure.
// Returns the waveform to read (the caller holds a reference and lets go with wave_close), or 0 without sound.
static WaveData *wave_open(const Path &src, const Path &file, f64 duration, i32 file_tracks, const i32 *tracks, i32 n,
                           bool background = false)
{
    if (file_tracks <= 0 || duration <= 0 || (n <= 0 && !background)) return 0;
    if (file_tracks > MEDIA_MAX_TRACKS) file_tracks = MEDIA_MAX_TRACKS;
    i32 slices = (i32)ceil(duration * (f64)WAVE_RATE);
    if (slices < 1) slices = 1;
    AcquireSRWLockExclusive(&g_wave_lock);
    for (i32 i = 0; i < g_wave_open_count; i++) {
        WaveData *o = g_wave_open[i];
        if (o->cancel || o->count != file_tracks || o->slices != slices || _wcsicmp(o->file.s, file.s)) continue;
        InterlockedIncrement(&o->refs);
        InterlockedIncrement(&o->wanted);
        ReleaseSRWLockExclusive(&g_wave_lock);
        if (n > 0) wave_lanes(o, tracks, n);
        return o;
    }
    ReleaseSRWLockExclusive(&g_wave_lock);
    WaveData *w = (WaveData *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(WaveData));
    if (!w) return 0;
    InitializeSRWLock(&w->lock);
    w->count = file_tracks;
    wave_lanes(w, tracks, n);
    w->max_workers = background ? 1 : WAVE_MAX_WORKERS;
    w->export_flags = background ? EXPORT_IDLE : 0;
    w->duration = duration;
    w->started = GetTickCount64();
    w->slices = slices;
    w->chunks = (w->slices + WAVE_CHUNK - 1) / WAVE_CHUNK;
    w->view_to = duration;
    for (i32 s = w->slices;; s = (s + 1) / 2) {
        w->size[w->levels++] = s;
        if (s == 1 || w->levels == WAVE_MAX_LEVELS) break;
    }
    w->block = (u8 *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (size_t)(wave_track_bytes(w) * file_tracks));
    w->known = (volatile u8 *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (size_t)w->chunks);
    if (!w->block || !w->known) {
        w->refs = 1;
        wave_release(w);
        return 0;
    }
    u8 *at = w->block;
    for (i32 c = 0; c < file_tracks; c++)
        for (i32 l = 0; l < w->levels; l++) {
            w->lvl[c][l] = at;
            at += w->size[l];
        }
    w->src = src;
    w->file = file;
    Path dir = file;
    wchar_t *slash = wcsrchr(dir.s, L'\\');
    if (slash) *slash = 0;
    SHCreateDirectoryExW(0, dir.s, 0);
    w->refs = 2; // the caller's and the thread's
    w->wanted = 1;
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

// Saved files waiting to be measured, in save order: each the video and its .wave
static struct {
    SRWLOCK lock;
    Path    src[32], file[32];
    i32     count;
    bool    running;
} g_wave_queue = {SRWLOCK_INIT};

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
        g_wave_queue.count--;
        memmove(g_wave_queue.src, g_wave_queue.src + 1, g_wave_queue.count * sizeof(Path));
        memmove(g_wave_queue.file, g_wave_queue.file + 1, g_wave_queue.count * sizeof(Path));
        ReleaseSRWLockExclusive(&g_wave_queue.lock);
        MediaInfo m;
        char tagged[512];
        if (!lib_probe(src, &m, tagged, sizeof tagged) || m.track_count <= 0) continue;
        WaveData *w = wave_open(src, file, m.duration, m.track_count, 0, 0, true);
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
// the level where that's a value or two. False if none of it has been measured yet.
static bool wave_peak(const WaveData *w, i32 lane, f64 t0, f64 t1, f32 *out)
{
    *out = 0;
    if (!w || lane < 0 || lane >= w->lanes) return false;
    i32 c = w->map[lane];
    f64 s0 = t0 * (f64)WAVE_RATE, s1 = t1 * (f64)WAVE_RATE;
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
    const u8 *a = w->lvl[c][level];
    u8 m = 0;
    for (i32 i = i0; i < i1; i++) m = a[i] > m ? a[i] : m;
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
