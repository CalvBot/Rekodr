// The .wave format: waveforms of the buffer's sound (audio.cpp writes them, timeline.cpp reads them, prune.cpp and
// erase.cpp tidy them) and of saved files (wave.cpp).
//
// A .wave is a 64-byte header (WaveHead), then for each track its levels from the finest up, one byte a value: the
// loudest sample over the value's span, as the square root of its level times 255. The finest level is a value each
// WAVE_MS; each level above holds the loudest of two below and is half as long, rounded up, down to one value.
//
// The buffer keeps a stream's sound in chunks, buffer\audio\<stream>\w_<n>.wave: one track of 10 minutes each (60
// of the stream's 10 s segments, a_<60n> to a_<60n+59>), from the stream's start_us + n * 10 min. A chunk being
// written holds only its finest level, a second at a time, and its header says 1 level and 0 values; when it
// closes, the levels above go in and the header says how many values it has.

enum {
    WAVE_MS = 1, // a finest value's span
    WAVE_MAX_LEVELS = 32,
    WAVE_CHUNK_SEGS = 60,                                       // buffer segments in a buffer chunk...
    WAVE_BUF_CHUNK = WAVE_CHUNK_SEGS * 10 * 1000 / WAVE_MS,     // ...and its finest values
};

struct WaveHead {
    char magic[4];      // "RKWV"
    u32  ms;            // milliseconds a value of the finest level
    u32  tracks;
    u32  levels;
    i64  start_us;      // wall clock of the first value; 0 for a saved file
    i64  values;        // the finest level's length; 0 for a buffer chunk being written
    u8   reserved[32];
};
static_assert(sizeof(WaveHead) == 64, "a .wave header is 64 bytes");

// The levels of a track of `values` finest values: each one's size and where it starts. Returns how many.
static i32 wave_layout(i64 values, i64 *size, i64 *at, i64 *track_bytes)
{
    i32 levels = 0;
    i64 bytes = 0;
    for (i64 s = values < 1 ? 1 : values;; s = (s + 1) / 2) {
        at[levels] = bytes;
        size[levels] = s;
        bytes += s;
        levels++;
        if (s == 1 || levels == WAVE_MAX_LEVELS) break;
    }
    *track_bytes = bytes;
    return levels;
}

// Builds a track's levels above the finest from it, laid out as wave_layout says.
static void wave_build_levels(u8 *track, const i64 *size, const i64 *at, i32 levels)
{
    for (i32 l = 1; l < levels; l++) {
        const u8 *b = track + at[l - 1];
        u8 *h = track + at[l];
        for (i64 i = 0; i < size[l]; i++) {
            u8 x = b[2 * i], y = 2 * i + 1 < size[l - 1] ? b[2 * i + 1] : 0;
            h[i] = x > y ? x : y;
        }
    }
}

// Reads or writes n bytes at `at` in a .wave. Each call says where, so threads can share a handle.
static bool wave_file_io(HANDLE h, bool write, i64 at, void *p, i64 n)
{
    for (u8 *b = (u8 *)p; n > 0;) {
        DWORD part = (DWORD)(n < (1 << 24) ? n : (1 << 24)), done = 0;
        OVERLAPPED o = {};
        o.Offset = (DWORD)at;
        o.OffsetHigh = (DWORD)(at >> 32);
        BOOL ok = write ? WriteFile(h, b, part, &done, &o) : ReadFile(h, b, part, &done, &o);
        if (!ok || done != part) return false;
        b += part;
        at += part;
        n -= part;
    }
    return true;
}

static bool wave_head_write(HANDLE h, i32 tracks, i32 levels, i64 start_us, i64 values)
{
    WaveHead hd = {};
    memcpy(hd.magic, "RKWV", 4);
    hd.ms = WAVE_MS;
    hd.tracks = (u32)tracks;
    hd.levels = (u32)levels;
    hd.start_us = start_us;
    hd.values = values;
    return wave_file_io(h, true, 0, &hd, sizeof hd);
}

static Path wave_chunk_path(const Path &dir, i64 n)
{
    wchar_t name[32];
    swprintf(name, COUNT(name), L"w_%05lld.wave", (long long)n);
    return path_join(dir, name);
}

// A buffer chunk as found on disk
struct WaveChunk {
    HANDLE h;
    bool   open;   // being written: only its finest level, `values` of it so far
    i64    start_us, values;
    i32    levels;
    i64    size[WAVE_MAX_LEVELS], at[WAVE_MAX_LEVELS], track_bytes;
};

static void wave_chunk_shut(WaveChunk *c)
{
    if (c->h != INVALID_HANDLE_VALUE) CloseHandle(c->h);
    c->h = INVALID_HANDLE_VALUE;
}

// Opens buffer chunk `p` (for writing too with `write`). False if it isn't there or isn't a chunk.
static bool wave_chunk_open(const Path &p, bool write, WaveChunk *c)
{
    *c = {};
    c->h = CreateFileW(p.s, GENERIC_READ | (write ? GENERIC_WRITE : 0),
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING, 0, 0);
    if (c->h == INVALID_HANDLE_VALUE) return false;
    WaveHead hd = {};
    LARGE_INTEGER size = {};
    bool ok = wave_file_io(c->h, false, 0, &hd, sizeof hd) && !memcmp(hd.magic, "RKWV", 4) && hd.ms == WAVE_MS &&
              hd.tracks == 1 && GetFileSizeEx(c->h, &size);
    if (ok) {
        c->start_us = hd.start_us;
        c->open = hd.levels == 1 && hd.values == 0;
        c->values = c->open ? size.QuadPart - (i64)sizeof hd : hd.values;
        c->levels = wave_layout(c->values, c->size, c->at, &c->track_bytes);
        if (c->open) c->size[0] = c->values > 0 ? c->values : 0;
        else ok = c->levels == (i32)hd.levels && size.QuadPart == (i64)sizeof hd + c->track_bytes;
    }
    if (!ok) wave_chunk_shut(c);
    return ok;
}

// Level l's values from `from` (at most n of them) of a chunk, into `out`. An open chunk's are built from its finest,
// whole ones only. Returns how many.
static i64 wave_chunk_level(const WaveChunk *c, i32 l, i64 from, i64 n, u8 *out)
{
    if (!c->open) {
        if (l >= c->levels || from >= c->size[l]) return 0;
        if (n > c->size[l] - from) n = c->size[l] - from;
        return wave_file_io(c->h, false, (i64)sizeof(WaveHead) + c->at[l] + from, out, n) ? n : 0;
    }
    i64 g = (i64)1 << l, whole = c->values / g;
    if (from >= whole) return 0;
    if (n > whole - from) n = whole - from;
    u8 *fine = (u8 *)malloc((size_t)(n * g));
    if (!fine) return 0;
    bool ok = wave_file_io(c->h, false, (i64)sizeof(WaveHead) + from * g, fine, n * g);
    for (i64 i = 0; ok && i < n; i++) {
        u8 m = 0;
        for (i64 j = 0; j < g; j++) m = fine[i * g + j] > m ? fine[i * g + j] : m;
        out[i] = m;
    }
    free(fine);
    return ok ? n : 0;
}

// Closes a buffer chunk being written (its finest level in place): reads the finest back (Delete footage may have
// zeroed some of it), writes the levels above it, then the header.
static bool wave_chunk_close(HANDLE h)
{
    WaveHead hd = {};
    LARGE_INTEGER size = {};
    if (!wave_file_io(h, false, 0, &hd, sizeof hd) || !GetFileSizeEx(h, &size)) return false;
    i64 values = size.QuadPart - (i64)sizeof hd;
    if (values <= 0) return false;
    i64 sz[WAVE_MAX_LEVELS], at[WAVE_MAX_LEVELS], bytes;
    i32 levels = wave_layout(values, sz, at, &bytes);
    u8 *t = (u8 *)malloc((size_t)bytes);
    if (!t) return false;
    bool ok = wave_file_io(h, false, sizeof hd, t, values);
    if (ok) {
        wave_build_levels(t, sz, at, levels);
        ok = wave_file_io(h, true, (i64)sizeof hd + values, t + values, bytes - values) &&
             wave_head_write(h, 1, levels, hd.start_us, values);
    }
    free(t);
    return ok;
}

// Zeroes a buffer chunk from `a_us` to `z_us` (wall clock) in every level it has. A value partly in the stretch is
// zeroed, so nothing of it shows.
static void wave_chunk_zero(const Path &p, i64 a_us, i64 z_us)
{
    WaveChunk c;
    if (!wave_chunk_open(p, true, &c)) return;
    i64 a = (a_us - c.start_us) / (WAVE_MS * 1000), z = (z_us - c.start_us + WAVE_MS * 1000 - 1) / (WAVE_MS * 1000);
    if (a < 0) a = 0;
    if (z > c.values) z = c.values;
    if (a < z) {
        i64 n = c.open ? c.values : c.track_bytes;
        u8 *t = (u8 *)malloc((size_t)n);
        if (t && wave_file_io(c.h, false, sizeof(WaveHead), t, n)) {
            memset(t + a, 0, (size_t)(z - a));
            if (!c.open) wave_build_levels(t, c.size, c.at, c.levels);
            wave_file_io(c.h, true, sizeof(WaveHead), t, n);
        }
        free(t);
    }
    wave_chunk_shut(&c);
}
