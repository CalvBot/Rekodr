// How Rekodr runs on this PC, for the "perf" object of the daily usage stats (telemetry.cpp, /v1/stats), sent only
// while "Send usage stats" is on. Only numbers, on/off and fixed choices: the hardware's model names, never a name,
// path, title, game, clip, user or link.
//   hardware   CPU model, cores and threads, RAM, the main GPU's name, vendor, driver and memory, each monitor's
//              size, refresh rate, HDR and bit depth, the buffer drive's kind and its free space as a band
//   recording  capture (wgc or dxgi), the encoder used, chroma, whether it fell back to the CPU, and samples taken
//              every PERF_SAMPLE_MS while recording: the GPU encoder's load, the CPU's, frames lost (quality.cpp)
//   times      start to first frame, the Timeline's Play to its first frame, saves by length and Shares, each as
//              p50/p95 and a count; the upload speed as a band
//   day        crashes, hangs, failed saves and Shares, CPU fallbacks
//   use        saves by hotkey vs Rekodr's window, editor opens, Shares by kind, the Max size setting, the usual clip
//              length as a band, the buffer's length
// What the report in flight carries is taken off once it goes through (perf_sent); the rest waits for the next one.
// Kept in <local_dir>\perf.txt so it outlives a restart.

#include <dxgi1_6.h>
#include <intrin.h>

static i32 quality_lost(u64 now);   // quality.cpp
static f64 gpu_encode_load();       // export.cpp
enum DriveKind : u8;
static DriveKind drive_kind(wchar_t letter); // quality.cpp

enum PerfSeries : u8 {
    PERF_START,      // ms from start to the window's first frame
    PERF_PLAY,       // ms from the Timeline's Play to its first frame
    PERF_SAVE_SHORT, // ms a save took: clips up to 30 s, up to 2 min, longer
    PERF_SAVE_MID,
    PERF_SAVE_LONG,
    PERF_SHARE,      // ms a Share took, pressed to ready
    PERF_UPLOAD,     // a link's upload speed, in 100 KB/s
    PERF_CLIP_S,     // a saved clip's length, s
    PERF_ENC_LOAD,   // samples while recording, percent
    PERF_CPU_LOAD,
    PERF_LOST,
    PERF_SERIES
};
static const char *const PERF_SERIES_NAMES[PERF_SERIES] = {"start", "play", "save_short", "save_mid", "save_long",
                                                           "share", "upload", "clip_s", "enc_load", "cpu_load", "lost"};

enum PerfCount : u8 {
    PERF_CRASHES,
    PERF_HANGS,
    PERF_SAVES_FAILED,
    PERF_SHARES_FAILED,
    PERF_FALLBACKS,
    PERF_SAVES_HOTKEY,
    PERF_SAVES_WINDOW,
    PERF_EDITOR,
    PERF_SHARES_FILE,
    PERF_SHARES_SQUEEZED,
    PERF_SHARES_LINK,
    PERF_COUNTS
};
static const char *const PERF_COUNT_NAMES[PERF_COUNTS] = {"crashes", "hangs", "saves_failed", "shares_failed",
                                                          "fallbacks", "saves_hotkey", "saves_window", "editor",
                                                          "shares_file", "shares_squeezed", "shares_link"};

enum { PERF_KEEP = 64 }; // samples kept a series, the newest
static const u64 PERF_SAMPLE_MS = 5 * 60 * 1000;

struct PerfState {
    i32 v[PERF_SERIES][PERF_KEEP];
    i32 n[PERF_SERIES];
    i32 counts[PERF_COUNTS];
    i64 reports_since; // unix seconds: crash and hang reports newer than this are counted at the next report
};

static struct {
    SRWLOCK   lock;
    PerfState s;
    PerfState sending; // what the report in flight carries
    bool      loaded;
    u64       save_started[32][2]; // a save job's id and when it started (GetTickCount64)
    u64       share_started[16][2];
    HANDLE    thread;
    volatile LONG stop;
} g_perf = {SRWLOCK_INIT};

static Path perf_file() { return path_join(g_app.paths.local_dir, L"perf.txt"); }

static i64 perf_unix_now()
{
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    return (((i64)now.dwHighDateTime << 32 | now.dwLowDateTime) - 116444736000000000ll) / 10000000;
}

// With the lock held
static void perf_save_locked()
{
    Path p = perf_file();
    FILE *f = file_new(p);
    if (!f) return;
    const PerfState &s = g_perf.s;
    fprintf(f, "reports_since = %lld\n", s.reports_since);
    for (i32 c = 0; c < PERF_COUNTS; c++) fprintf(f, "%s = %d\n", PERF_COUNT_NAMES[c], s.counts[c]);
    for (i32 k = 0; k < PERF_SERIES; k++) {
        if (!s.n[k]) continue;
        fprintf(f, "%s =", PERF_SERIES_NAMES[k]);
        for (i32 i = 0; i < s.n[k]; i++) fprintf(f, " %d", s.v[k][i]);
        fprintf(f, "\n");
    }
    file_new_done(f, p);
}

static void perf_load_locked()
{
    if (g_perf.loaded) return;
    g_perf.loaded = true;
    PerfState &s = g_perf.s;
    s.reports_since = perf_unix_now();
    Path p = perf_file();
    FILE *f = _wfopen(p.s, L"rb");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        char key[32];
        i32 at = 0;
        if (sscanf(line, "%31s =%n", key, &at) != 1 || !at) continue;
        if (!strcmp(key, "reports_since")) {
            s.reports_since = _atoi64(line + at);
            continue;
        }
        for (i32 c = 0; c < PERF_COUNTS; c++)
            if (!strcmp(key, PERF_COUNT_NAMES[c])) s.counts[c] = atoi(line + at);
        for (i32 k = 0; k < PERF_SERIES; k++) {
            if (strcmp(key, PERF_SERIES_NAMES[k])) continue;
            const char *q = line + at;
            i32 v, used;
            while (s.n[k] < PERF_KEEP && sscanf(q, "%d%n", &v, &used) == 1) {
                s.v[k][s.n[k]++] = v;
                q += used;
            }
        }
    }
    fclose(f);
}

static void perf_sample(PerfSeries k, i64 value)
{
    if (value < 0) return;
    AcquireSRWLockExclusive(&g_perf.lock);
    perf_load_locked();
    PerfState &s = g_perf.s;
    if (s.n[k] == PERF_KEEP) memmove(s.v[k], s.v[k] + 1, (PERF_KEEP - 1) * sizeof s.v[k][0]);
    else s.n[k]++;
    s.v[k][s.n[k] - 1] = (i32)ImMin(value, (i64)INT32_MAX);
    perf_save_locked();
    ReleaseSRWLockExclusive(&g_perf.lock);
}

static void perf_count(PerfCount c)
{
    AcquireSRWLockExclusive(&g_perf.lock);
    perf_load_locked();
    g_perf.s.counts[c]++;
    perf_save_locked();
    ReleaseSRWLockExclusive(&g_perf.lock);
}

// A job's start, by id, in one of the small tables; 0 when it wasn't seen starting
static void perf_mark(u64 (*t)[2], i32 n, u64 id)
{
    i32 slot = (i32)(id % (u64)n);
    t[slot][0] = id;
    t[slot][1] = GetTickCount64();
}
static u64 perf_since(u64 (*t)[2], i32 n, u64 id)
{
    i32 slot = (i32)(id % (u64)n);
    if (t[slot][0] != id || !t[slot][1]) return 0;
    u64 ms = GetTickCount64() - t[slot][1];
    t[slot][1] = 0;
    return ms ? ms : 1;
}

// Saves, from telemetry_on_save: when each started and how long it took, by its length; failures; and for clips,
// whether a hotkey (or the tray, Stream Deck, a command) or Rekodr's window (a source save) asked for it
static void perf_on_save(i64 ev, const SaveJobView &v)
{
    if (v.quiet) return; // the editor's own renders
    if (ev == 0) { // SAVE_EV_STARTED
        perf_mark(g_perf.save_started, COUNT(g_perf.save_started), v.id);
        return;
    }
    u64 ms = perf_since(g_perf.save_started, COUNT(g_perf.save_started), v.id);
    if (ev == 2) { // failed
        perf_count(PERF_SAVES_FAILED);
        return;
    }
    i64 secs = (v.to_us - v.from_us) / 1000000;
    if (ms) perf_sample(secs <= 30 ? PERF_SAVE_SHORT : secs <= 120 ? PERF_SAVE_MID : PERF_SAVE_LONG, (i64)ms);
    if (v.kind == SAVE_CLIP) {
        perf_count(v.source ? PERF_SAVES_WINDOW : PERF_SAVES_HOTKEY);
        perf_sample(PERF_CLIP_S, secs);
    }
}

static void perf_share_started(u32 id) { perf_mark(g_perf.share_started, COUNT(g_perf.share_started), id); }

// A Share's end: how long it took and its kind, or that it failed; a cancelled one isn't counted
static void perf_share_ended(u32 id, ShareKind kind, bool ok, bool cancelled)
{
    u64 ms = perf_since(g_perf.share_started, COUNT(g_perf.share_started), id);
    if (cancelled) return;
    if (!ok) {
        perf_count(PERF_SHARES_FAILED);
        return;
    }
    if (ms) perf_sample(PERF_SHARE, (i64)ms);
    perf_count(kind == SHARE_LINK       ? PERF_SHARES_LINK
               : kind == SHARE_SQUEEZED ? PERF_SHARES_SQUEEZED
                                        : PERF_SHARES_FILE);
}

// An upload of `bytes` in `secs` (r2/jobs.cpp), as its speed
static void perf_upload(i64 bytes, f64 secs)
{
    if (bytes >= 1 << 20 && secs > 0.1) perf_sample(PERF_UPLOAD, (i64)(bytes / secs / 100000));
}

// The value at `pct` percent (nearest rank) of n values, -1 for none
static i32 perf_pct(const i32 *v, i32 n, i32 pct)
{
    if (n <= 0) return -1;
    i32 s[PERF_KEEP];
    memcpy(s, v, n * sizeof *s);
    qsort(s, n, sizeof *s, [](const void *a, const void *b) { return *(const i32 *)a - *(const i32 *)b; });
    i32 at = (pct * n + 99) / 100 - 1;
    return s[ImClamp(at, 0, n - 1)];
}

// The band a value falls in: names[i] for v < bounds[i], names[n] past them all
static const char *perf_band(f64 v, const f64 *bounds, const char *const *names, i32 n)
{
    for (i32 i = 0; i < n; i++)
        if (v < bounds[i]) return names[i];
    return names[n];
}

// Every PERF_SAMPLE_MS while recording: the GPU encoder's and the CPU's load over a quarter second
static DWORD WINAPI perf_thread(void *)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
    while (!g_perf.stop) {
        for (u64 waited = 0; waited < PERF_SAMPLE_MS && !g_perf.stop; waited += 1000) Sleep(1000);
        if (g_perf.stop || !g_app.recorder.recording) continue;
        FILETIME idle0, kern0, user0, idle1, kern1, user1;
        GetSystemTimes(&idle0, &kern0, &user0);
        f64 enc = gpu_encode_load(); // a quarter second
        GetSystemTimes(&idle1, &kern1, &user1);
        auto u = [](FILETIME f) { return (u64)f.dwHighDateTime << 32 | f.dwLowDateTime; };
        u64 idle = u(idle1) - u(idle0), all = (u(kern1) - u(kern0)) + (u(user1) - u(user0)); // kernel time has idle
        perf_sample(PERF_ENC_LOAD, (i64)(enc + 0.5));
        if (all) perf_sample(PERF_CPU_LOAD, (i64)(100.0 * (all - idle) / all + 0.5));
    }
    return 0;
}

// Each second from telemetry_tick: the sampling thread once the setup is done, frames lost every PERF_SAMPLE_MS
// while recording, and CPU fallbacks as they start
static void perf_tick()
{
    if (!g_perf.thread) g_perf.thread = thread_start(perf_thread, 0);
    static u64 lost_next;
    static bool fell_back;
    u64 now = GetTickCount64();
    if (g_app.recorder.recording && now >= lost_next) {
        lost_next = now + PERF_SAMPLE_MS;
        i32 lost = quality_lost(now);
        if (lost >= 0) perf_sample(PERF_LOST, lost);
    }
    bool fb = g_app.recorder.cpu_fallback.s[0] != 0;
    if (fb && !fell_back) perf_count(PERF_FALLBACKS);
    fell_back = fb;
}

static void perf_stop()
{
    InterlockedExchange(&g_perf.stop, 1);
    if (g_perf.thread) {
        WaitForSingleObject(g_perf.thread, 3000);
        CloseHandle(g_perf.thread);
        g_perf.thread = 0;
    }
}

// The crash and hang reports diag.cpp wrote after `since` (unix seconds)
static void perf_reports(i64 since, i32 *crashes, i32 *hangs)
{
    *crashes = *hangs = 0;
    Path pat = path_join(path_join(g_app.paths.local_dir, L"reports"), L"*.txt");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat.s, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        i64 t = (((i64)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime) -
                 116444736000000000ll) / 10000000;
        if (t <= since) continue;
        if (wcsstr(fd.cFileName, L"hang")) (*hangs)++;
        else (*crashes)++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// A GPU's driver version as Windows shows it ("32.0.16.2124"); empty when it doesn't say
static void adapter_driver(IDXGIAdapter1 *a, char *out, i32 cap)
{
    LARGE_INTEGER umd;
    out[0] = 0;
    if (SUCCEEDED(a->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)))
        snprintf(out, cap, "%u.%u.%u.%u", (u32)(umd.HighPart >> 16), (u32)(umd.HighPart & 0xffff),
                 (u32)(umd.LowPart >> 16), (u32)(umd.LowPart & 0xffff));
}

// A model name as sent: printable ASCII only, runs of spaces as one, at most 63 characters
static void perf_model(const wchar_t *w, char *out, i32 cap)
{
    char u[256];
    wide_to_utf8(w, u, sizeof u);
    i32 k = 0;
    for (const char *p = u; *p && k < cap - 1 && k < 63; p++) {
        char c = *p;
        if (c < 32 || c > 126) continue;
        if (c == ' ' && (!k || out[k - 1] == ' ')) continue;
        out[k++] = c;
    }
    while (k && out[k - 1] == ' ') k--;
    out[k] = 0;
}

// The hardware part of the perf object, into out at k. Returns the new length.
static i32 perf_hw_json(char *out, i32 cap, i32 k)
{
    // CPU
    wchar_t cpu_w[128] = L"";
    DWORD size = sizeof cpu_w;
    RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString",
                 RRF_RT_REG_SZ, 0, cpu_w, &size);
    char cpu[64], esc[160];
    perf_model(cpu_w, cpu, sizeof cpu);
    json_escape(cpu, esc, sizeof esc);
    i32 cores = 0, threads = 0;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, 0, &len);
    if (len) {
        u8 *buf = (u8 *)malloc(len);
        if (buf && GetLogicalProcessorInformationEx(RelationProcessorCore,
                                                    (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)buf, &len))
            for (DWORD at = 0; at < len;) {
                auto *e = (const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)(buf + at);
                cores++;
                for (WORD g = 0; g < e->Processor.GroupCount; g++)
                    threads += __popcnt64(e->Processor.GroupMask[g].Mask);
                at += e->Size;
            }
        free(buf);
    }
    MEMORYSTATUSEX ms = {sizeof ms};
    GlobalMemoryStatusEx(&ms);
    k += snprintf(out + k, cap - k, "\"cpu\":\"%s\",\"cores\":%d,\"threads\":%d,\"ram_gb\":%d", esc, cores, threads,
                  (int)((ms.ullTotalPhys + (512ull << 20)) >> 30));

    // The first GPU that isn't Windows' software one, and every monitor on any GPU
    IDXGIFactory1 *f = 0;
    char gpu[64] = "", driver[32] = "";
    const char *vendor = "other";
    i32 vram_gb = 0;
    char mons[512] = "";
    i32 mk = 0, mon_n = 0;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&f))) {
        IDXGIAdapter1 *a = 0;
        for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d;
            if (SUCCEEDED(a->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && !gpu[0]) {
                perf_model(d.Description, gpu, sizeof gpu);
                vendor = d.VendorId == 0x10de ? "nvidia" : d.VendorId == 0x1002 ? "amd"
                         : d.VendorId == 0x8086 ? "intel" : "other";
                vram_gb = (i32)((d.DedicatedVideoMemory + (512ull << 20)) >> 30);
                adapter_driver(a, driver, sizeof driver);
            }
            IDXGIOutput *o = 0;
            for (UINT j = 0; a->EnumOutputs(j, &o) != DXGI_ERROR_NOT_FOUND && mon_n < 6; j++) {
                IDXGIOutput6 *o6 = 0;
                DXGI_OUTPUT_DESC1 od = {};
                if (SUCCEEDED(o->QueryInterface(__uuidof(IDXGIOutput6), (void **)&o6))) {
                    o6->GetDesc1(&od);
                    o6->Release();
                } else {
                    DXGI_OUTPUT_DESC od0;
                    o->GetDesc(&od0);
                    od.DesktopCoordinates = od0.DesktopCoordinates;
                    wcscpy_s(od.DeviceName, od0.DeviceName);
                }
                o->Release();
                DEVMODEW dm = {};
                dm.dmSize = sizeof dm;
                i32 hz = 0;
                if (EnumDisplaySettingsW(od.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) hz = (i32)dm.dmDisplayFrequency;
                bool hdr = od.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                RECT r = od.DesktopCoordinates;
                mk += snprintf(mons + mk, sizeof mons - mk, "%s{\"w\":%d,\"h\":%d,\"hz\":%d,\"hdr\":%s,\"bits\":%u}",
                               mon_n ? "," : "", (int)(r.right - r.left), (int)(r.bottom - r.top), hz,
                               hdr ? "true" : "false", od.BitsPerColor);
                mon_n++;
            }
            a->Release();
        }
        f->Release();
    }
    json_escape(gpu, esc, sizeof esc);
    k += snprintf(out + k, cap - k, ",\"gpu\":\"%s\",\"gpu_vendor\":\"%s\",\"driver\":\"%s\",\"vram_gb\":%d,"
                                    "\"monitors\":[%s]", esc, vendor, driver, vram_gb, mons);

    // The buffer's drive
    static const char *const kinds[] = {"other", "nvme", "ssd", "ssd", "hdd", "removable", "network"};
    const wchar_t *dir = g_app.config.buffer_dir.s;
    DriveKind dk = dir[0] && dir[1] == L':' ? drive_kind(dir[0]) : (DriveKind)0;
    static const f64 free_gb[] = {20, 100, 500};
    static const char *const free_names[] = {"<20", "20-100", "100-500", ">500"};
    i64 fb = g_app.recorder.free_bytes;
    k += snprintf(out + k, cap - k, ",\"drive\":\"%s\",\"free_gb\":\"%s\"", kinds[(i32)dk < 7 ? (i32)dk : 0],
                  fb < 0 ? "" : perf_band((f64)fb / 1e9, free_gb, free_names, 3));
    return k;
}

// The whole perf object, from state s
static void perf_json(const PerfState &s, char *out, i32 cap)
{
    i32 k = snprintf(out, cap, "{");
    k = perf_hw_json(out, cap, k);
    auto pair = [&](const char *name, PerfSeries ser) {
        if (k >= cap) return;
        i32 n = s.n[ser];
        k += snprintf(out + k, cap - k, ",\"%s\":[%d,%d,%d]", name, perf_pct(s.v[ser], n, 50),
                      perf_pct(s.v[ser], n, 95), n);
    };
    const Recorder &r = g_app.recorder;
    char enc[48];
    json_escape(r.encoder_used.s[0] ? r.encoder_used.s : g_app.config.encoder.s, enc, sizeof enc);
    if (k < cap)
        k += snprintf(out + k, cap - k, ",\"capture\":\"%s\",\"encoder\":\"%s\",\"chroma\":\"420\",\"cpu_fallback\":%s",
                      r.wgc ? "wgc" : "dxgi", enc, r.cpu_fallback.s[0] ? "true" : "false");
    pair("enc_load", PERF_ENC_LOAD);
    pair("cpu_load", PERF_CPU_LOAD);
    pair("lost_pct", PERF_LOST);
    pair("start_ms", PERF_START);
    pair("play_ms", PERF_PLAY);
    pair("save_short_ms", PERF_SAVE_SHORT);
    pair("save_mid_ms", PERF_SAVE_MID);
    pair("save_long_ms", PERF_SAVE_LONG);
    pair("share_ms", PERF_SHARE);
    static const f64 up[] = {10, 50, 200, 500}; // 100 KB/s: 1, 5, 20, 50 MB/s
    static const char *const up_names[] = {"<1", "1-5", "5-20", "20-50", ">50"};
    i32 up50 = perf_pct(s.v[PERF_UPLOAD], s.n[PERF_UPLOAD], 50);
    static const f64 clip[] = {15, 30, 60, 180};
    static const char *const clip_names[] = {"<15", "15-30", "30-60", "60-180", ">180"};
    i32 clip50 = perf_pct(s.v[PERF_CLIP_S], s.n[PERF_CLIP_S], 50);
    const Config &c = g_app.config;
    if (k < cap)
        k += snprintf(out + k, cap - k,
                      ",\"upload_mbs\":\"%s\",\"clip_s\":\"%s\",\"share_max_mb\":%d,\"buffer\":\"%s\",\"buffer_n\":%g",
                      up50 < 0 ? "" : perf_band(up50, up, up_names, 4),
                      clip50 < 0 ? "" : perf_band(clip50, clip, clip_names, 4),
                      (int)c.share_max_mb, c.buffer_by_size ? "gb" : "hours",
                      (double)(c.buffer_by_size ? c.buffer_gb : c.buffer_hours));
    for (i32 i = 0; i < PERF_COUNTS && k < cap; i++)
        k += snprintf(out + k, cap - k, ",\"%s\":%d", PERF_COUNT_NAMES[i], s.counts[i]);
    if (k < cap) snprintf(out + k, cap - k, "}");
}

// The report about to go: its perf object into out, and what it carries kept until it went through (perf_sent)
static void perf_report(char *out, i32 cap)
{
    AcquireSRWLockExclusive(&g_perf.lock);
    perf_load_locked();
    i32 crashes, hangs;
    perf_reports(g_perf.s.reports_since, &crashes, &hangs);
    g_perf.sending = g_perf.s;
    g_perf.sending.counts[PERF_CRASHES] += crashes;
    g_perf.sending.counts[PERF_HANGS] += hangs;
    g_perf.sending.reports_since = perf_unix_now();
    PerfState s = g_perf.sending;
    ReleaseSRWLockExclusive(&g_perf.lock);
    perf_json(s, out, cap);
}

// The report went through: what it carried is taken off (counts since keep going)
static void perf_sent()
{
    AcquireSRWLockExclusive(&g_perf.lock);
    PerfState &s = g_perf.s;
    const PerfState &d = g_perf.sending;
    for (i32 c = 0; c < PERF_COUNTS; c++)
        if (c != PERF_CRASHES && c != PERF_HANGS) s.counts[c] = ImMax(0, s.counts[c] - d.counts[c]);
    for (i32 ser = 0; ser < PERF_SERIES; ser++) {
        // the samples it carried are the oldest; newer ones came after
        i32 gone = 0;
        while (gone < d.n[ser] && gone < s.n[ser] && s.v[ser][gone] == d.v[ser][gone]) gone++;
        memmove(s.v[ser], s.v[ser] + gone, (s.n[ser] - gone) * sizeof s.v[ser][0]);
        s.n[ser] -= gone;
    }
    s.reports_since = d.reports_since;
    perf_save_locked();
    ReleaseSRWLockExclusive(&g_perf.lock);
}
