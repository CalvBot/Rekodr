// Video: the screen capture (Windows Graphics Capture or Desktop Duplication -> GPU encoder -> 2 s segments in the
// buffer, all through FFmpeg's libraries in this process), finding a working encoder, and pruning the buffer to
// buffer_hours and the free-space floor.
//
// Workers, none of which touch g_app:
// - detection: a one-frame test encode per vendor and codec at start, retried while no GPU encoder works (the
//   driver can still be loading when Windows starts Rekodr);
// - the recorder thread: starts the capture on a thread of its own, and starts a new one when it ends (lock screen,
//   UAC, display change, driver reset), on pause and resume, and when settings that affect it change;
// - the pruner: every 30 s deletes footage older than buffer_hours, or the oldest early when free space is low.
// They run in the recorder role (`rekodr.exe record`, record.cpp), which gets its settings from main over a pipe and
// puts them in g_rec (under its lock); they report back with EV_RECORDER events, which the pipe carries to main.
//
// On-disk format:
//   <buffer>\video\<run>\v_00000.mkv ...   one folder per capture, named after its local start time
//                        list.csv         "v_00000.mkv,0.000000,2.000000" per finished segment (the segment muxer's)
//                        anchor.txt       the shared clock's us at the run's first frame and its fps ("<us> <fps>")
//   <buffer>\audio\<stream>\a_00000.mka   audio.cpp's, with list.csv and meta.json ("start_us": us)
//   <buffer>\cam\<run>\v_00000.mkv        webcam.cpp's, as the video's
//   <buffer>\activity.tsv, focus.tsv     "us<TAB>exe" lines; the pruner drops the old ones

#define SEGMENT_SECS 2

static const char *VENDOR_KEYS[VENDOR_COUNT] = {"nvenc", "amf", "qsv", "cpu"};
static const char *CODECS[CODEC_COUNT] = {"h264", "hevc", "av1"};

// Event.a for EV_RECORDER
enum RecEvent : i64 {
    REC_DETECTED = 1, // b: vendor bits per codec, codec i in byte i, and REC_DETECTED_CPU_ONLY
    REC_STARTED,      // b: vendor, + 0x100 when an encoder gave way; text: "<encoder>|<run>|<wgc or dxgi>|<the
                      // monitor's GPU, plus 1 when not the first, else 0>|<the encoder setting>"
    REC_STOPPED,      // nothing is captured any more; b: 1 while its last video is still being written, then 0
    REC_FRAME0,       // b: the run's first frame (wall clock, us), as soon as it came; text: the run folder
    REC_ERROR,        // text: what's wrong; empty when healthy again
    REC_BUFFER,       // b: oldest buffered video (us, 0 = none); text: "<buffer bytes> <free bytes> <folder>", the
                      // folder by its short name (rec_buffer_here)
    REC_STRAIN,       // text: the encoder or the buffer's drive can't keep up, with a tip; empty when it can again
    REC_PACE,         // text: a 10 s window while a game is played, "wall_ms|video_ms|frames|drops|late" (quality.cpp)
    // b: Recorder.cpu_fallback_to
    REC_CPU_FALLBACK, // text: an encoder gave way (it kept failing, or the forced one failed its test): why, and
                      // the one used now
    REC_CAPTURE_FALLBACK, // text: Automatic capture moved to Desktop Duplication (Graphics Capture didn't start twice,
                          // or froze twice): why; empty when it is back on Graphics Capture or the setting changed
    REC_FITTED,       // text: the size recorded when the encoder can't take the one asked for; empty when it can
    REC_STEPDOWN,     // main's own: the recorder kept dying, so it records with safer settings; text: which
    REC_KEYS,         // main's own, from the recorder's "refused": the hotkeys whose keys another program has
};

// Only the CPU encoder was tested, as the recorder was on the last step-down (rec_cpu_only)
static const i64 REC_DETECTED_CPU_ONLY = 1ll << 32;

// Whether a REC_BUFFER's text is about `dir`. A pass over the buffer takes a while, so one can report the folder that
// was the buffer when it began.
static bool rec_buffer_here(const char *text, const Path &dir)
{
    u32 folder = 0;
    return sscanf_s(text, "%*lld %*lld %x", &folder) == 1 && folder == home_hash(dir.s);
}

static void quality_pace(const char *game, const char *text);
static i64 qpc_100ns(); // audio.cpp

static i32 codec_index(const char *codec)
{
    for (i32 i = 0; i < CODEC_COUNT; i++)
        if (!strcmp(CODECS[i], codec)) return i;
    return 0; // anything else records H.264
}

static i32 vendor_parse(const char *s)
{
    for (i32 i = 0; i < VENDOR_COUNT; i++)
        if (!strcmp(VENDOR_KEYS[i], s)) return i;
    return -1; // "auto"
}

// FFmpeg's name for a vendor's encoder of `codec`.
static const char *encoder_name(i32 vendor, const char *codec)
{
    static const char *names[VENDOR_COUNT][CODEC_COUNT] = {
        {"h264_nvenc", "hevc_nvenc", "av1_nvenc"},
        {"h264_amf", "hevc_amf", "av1_amf"},
        {"h264_qsv", "hevc_qsv", "av1_qsv"},
        {"libx264", "libx265", "libsvtav1"},
    };
    return names[vendor][codec_index(codec)];
}

// The encoder family of a GPU by its PCI vendor id; -1 for none
static i32 gpu_vendor_encoder(u32 id)
{
    return id == 0x10de ? VENDOR_NVENC : id == 0x1002 ? VENDOR_AMF : id == 0x8086 ? VENDOR_QSV : -1;
}

// What goes after ddagrab in the capture graph. NVENC and AMF take its D3D11 textures as they are; QSV maps them
// to its own surfaces (its encoders want NV12, which its VPP makes in BT.601 at limited range, as NVENC does); the
// CPU needs them in memory.
static const char *capture_filter(i32 vendor)
{
    switch (vendor) {
    case VENDOR_QSV:
        return ",hwmap=derive_device=qsv,format=qsv,vpp_qsv=format=nv12:out_color_matrix=bt470bg:out_range=limited";
    case VENDOR_CPU: return ",hwdownload,format=bgra,format=yuv420p";
    default: return "";
    }
}

// The same, scaled down to w x h on the way. QSV scales on its own surfaces; the rest scale on the CPU, because
// FFmpeg's scale_d3d11 and the D3D11 to CUDA mapping both fail on ddagrab's frames. Bilinear 1440p to 1080p
// keeps up at 60 fps, and NVENC takes the BGRA frames from memory as they are.
static void capture_filter_scaled(i32 vendor, i32 w, i32 h, char *out, i32 cap)
{
    if (w <= 0 || h <= 0) { snprintf(out, cap, "%s", capture_filter(vendor)); return; }
    switch (vendor) {
    case VENDOR_QSV:
        snprintf(out, cap, "%s:w=%d:h=%d", capture_filter(vendor), w, h);
        break;
    case VENDOR_CPU: snprintf(out, cap, ",hwdownload,format=bgra,scale=%d:%d:flags=bilinear,format=yuv420p", w, h); break;
    case VENDOR_AMF: snprintf(out, cap, ",hwdownload,format=bgra,scale=%d:%d:flags=bilinear:threads=0,format=nv12", w, h); break;
    default: snprintf(out, cap, ",hwdownload,format=bgra,scale=%d:%d:flags=bilinear:threads=0", w, h); break;
    }
}

// A monitor's refresh rate as Windows reports it, in whole Hz: 59.94 Hz reports as 59, so it counts as 60.
static i32 display_hz(DWORD reported) { return reported > 1 && (reported + 1) % 10 == 0 ? (i32)reported + 1 : (i32)reported; }

enum { MONITOR_ADAPTERS = 8 }; // how many adapters are looked at

// Whether the monitors of adapter `a` count, by every adapter's DXGI flags. Windows' software adapter only has
// the monitors when no graphics driver is installed, as on some virtual machines, so its monitors count when there
// is no other adapter. With one whose monitor is only switched off, that monitor is waited for.
static bool monitors_on_adapter(const UINT *flags, i32 n, i32 a)
{
    if (!(flags[a] & DXGI_ADAPTER_FLAG_SOFTWARE)) return true;
    for (i32 i = 0; i < n; i++)
        if (!(flags[i] & DXGI_ADAPTER_FLAG_SOFTWARE)) return false;
    return true;
}

// The monitors on every GPU, in one list: the first GPU's outputs first (as ddagrab's output_idx counts them, so a PC
// with one GPU numbers them as it always has), then each other GPU's (monitors_on_adapter), a monitor already listed
// left out. `visit` gets each one's DXGI adapter, its output index on that adapter and its description, and stops
// the walk by returning false.
template <class F> static void monitors_each(F visit)
{
    IDXGIFactory1 *factory = 0;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;
    HMONITOR seen[32];
    i32 seen_n = 0;
    bool go = true;
    IDXGIAdapter1 *adapters[MONITOR_ADAPTERS];
    UINT flags[MONITOR_ADAPTERS];
    i32 n = 0;
    while (n < MONITOR_ADAPTERS && factory->EnumAdapters1((UINT)n, &adapters[n]) == S_OK) {
        DXGI_ADAPTER_DESC1 ad = {};
        adapters[n]->GetDesc1(&ad);
        flags[n++] = ad.Flags;
    }
    for (i32 a = 0; a < n; a++) {
        IDXGIOutput *out = 0;
        bool counts = monitors_on_adapter(flags, n, a);
        for (UINT o = 0; go && counts && adapters[a]->EnumOutputs(o, &out) == S_OK; o++) {
            DXGI_OUTPUT_DESC d = {};
            out->GetDesc(&d);
            out->Release();
            bool again = false;
            for (i32 k = 0; k < seen_n && !again; k++) again = seen[k] == d.Monitor;
            if (again) continue;
            if (seen_n < COUNT(seen)) seen[seen_n++] = d.Monitor;
            go = visit(a, (i32)o, d);
        }
        adapters[a]->Release();
    }
    factory->Release();
}

// A monitor's size in pixels, refresh rate and HMONITOR (gfxcapture's hmonitor), by its index in monitors_each's
// list, and the GPU it's on: its DXGI adapter and its output index there (ddagrab's output_idx on that GPU). False
// if it isn't there.
static bool monitor_mode(i32 idx, i32 *w, i32 *h, i32 *hz, u64 *hmon, i32 *adapter = 0, i32 *output = 0)
{
    *w = *h = *hz = 0;
    *hmon = 0;
    i32 at = 0;
    monitors_each([&](i32 a, i32 o, const DXGI_OUTPUT_DESC &d) {
        if (at++ != idx) return true;
        *hmon = (u64)(uintptr_t)d.Monitor;
        *w = d.DesktopCoordinates.right - d.DesktopCoordinates.left;
        *h = d.DesktopCoordinates.bottom - d.DesktopCoordinates.top;
        DEVMODEW mode = {};
        mode.dmSize = sizeof mode;
        if (EnumDisplaySettingsW(d.DeviceName, ENUM_CURRENT_SETTINGS, &mode)) *hz = display_hz(mode.dmDisplayFrequency);
        if (adapter) *adapter = a;
        if (output) *output = o;
        return false;
    });
    return *w > 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Shared between the main thread and the workers: only these fields cross threads, always under `lock`.

// What the workers need from Config, copied by the main thread.
struct RecSettings {
    Path  buffer_dir;
    bool  buffer_by_size;
    f32   buffer_hours;
    f32   buffer_gb;
    f32   min_free_gb;
    i32   output_idx;
    i32   fps;           // never above the monitor's refresh rate
    u64   hmonitor;      // output_idx's monitor, for Windows Graphics Capture
    i32   gpu;           // the DXGI adapter it's on, plus 1, when that isn't the first GPU: captured and encoded there
    i32   dxgi_output;   // its output index on that GPU (ddagrab's output_idx)
    u64   hwnd;          // a game's window to record instead of the monitor (Windows Graphics Capture only); 0 = none
    i32   capture;       // CAPTURE_*
    bool  game;          // a game is being played: its screen should keep changing (the frozen-frame check)
    Str64 game_exe;      // that game's exe, lower case (capture memory)
    i32   width, height; // scaled to this; 0 = the monitor's own size (never scaled up)
    Str64 codec;
    Str64 encoder;
    f32   bitrate_mbps;
    bool  draw_mouse;
    // The encoder settings in effect
    Str64 preset;
    Str64 rate_control;
    i32   cq;
    f32   peak_factor;
    bool  spatial_aq;
    char  encoder_args[256];
    bool  test_source;   // `record --test-source`: a test picture (testsrc2) on the CPU encoder, nothing captured
};

enum { CAPTURE_AUTO, CAPTURE_WGC, CAPTURE_DXGI };

static i32 capture_parse(const char *s)
{
    if (!strcmp(s, "wgc")) return CAPTURE_WGC;
    if (!strcmp(s, "dxgi")) return CAPTURE_DXGI;
    return CAPTURE_AUTO;
}

struct RecShared {
    SRWLOCK     lock;
    RecSettings settings;
    u32         generation; // bumped when the settings or the detection result change
    bool        paused;
    bool        detected;   // detection has a result
    u8          works[CODEC_COUNT]; // per codec, bit per vendor whose test encode worked
    wchar_t     run[64];    // the run folder being written; the pruner leaves it alone
    HANDLE      wake;        // auto-reset: the recorder thread looks at the shared state now
    HANDLE      stop;        // manual-reset: Rekodr is quitting
    HANDLE      detect_done; // manual-reset: detection has a result
    HANDLE      recorder_thread, prune_thread;
};

static RecShared g_rec;

// The buffer folder moving (bufmove.cpp): while g_buffer_hold is set (to the hold's number) nothing is captured, and
// the recorder puts that number in g_rec_held once its capture has ended
static volatile LONG g_buffer_hold, g_rec_held;

// A save waits for the video up to this time (the shared clock's, 0 for none). A still monitor gives the capture no
// frames, so nothing is written until it changes: the recorder nudges it until the segment holding that time is
// written.
static volatile i64 g_rec_flush_us;

static void rec_post(i64 sub, i64 b, const char *text)
{
    Event e = {};
    e.kind = EV_RECORDER;
    e.a = sub;
    e.b = b;
    str_set(e.text, text);
    event_post(e);
}

// The recorder thread's beat: moved on wherever it loops or waits, so main (record.cpp) can tell a stuck recorder
// from a busy one. Only that thread moves it.
static volatile LONG g_rec_beat;
static thread_local bool t_rec_beats;
static void rec_beat()
{
    if (t_rec_beats) InterlockedIncrement(&g_rec_beat);
}

static bool rec_stopping()
{
    return WaitForSingleObject(g_rec.stop, 0) == WAIT_OBJECT_0;
}

// Sleeps up to `ms`, ending early when Rekodr quits (then returns true) or, with `wake`, when the main thread
// changed something.
static bool rec_sleep(u32 ms, bool wake)
{
    HANDLE h[2] = {g_rec.stop, g_rec.wake};
    for (;;) {
        rec_beat();
        u32 part = ms < 1000 ? ms : 1000;
        DWORD r = WaitForMultipleObjects(wake ? 2 : 1, h, FALSE, part);
        if (r != WAIT_TIMEOUT) return r == WAIT_OBJECT_0;
        ms -= part;
        if (!ms) return false;
    }
}

// A test copy given REKODR_CAPTURE_WINDOW (an HWND as a number) records that window and nothing else: never the
// monitor, so a capture is tested without the window coming to the front or the desktop being recorded.
static u64 rec_test_window()
{
    wchar_t v[32];
    return is_test_copy() && GetEnvironmentVariableW(L"REKODR_CAPTURE_WINDOW", v, COUNT(v)) ? (u64)_wtoi64(v) : 0;
}

// What the recorder does with the window main asks for (`hwnd`, 0 for the monitor): records it, records nothing (it
// closed, or it's a window that couldn't be recorded and isn't in front), or records its monitor while it's in front
// and not minimised (a window that couldn't be recorded, `bad`). A window is never swapped for the monitor otherwise,
// so the desktop isn't recorded while a game is wanted.
enum { WIN_RECORD, WIN_NONE, WIN_FRONT };

static i32 rec_window_plan(u64 hwnd, u64 bad)
{
    if (!hwnd) return WIN_RECORD;
    HWND w = (HWND)(intptr_t)hwnd;
    if (!IsWindow(w)) return WIN_NONE;
    if (hwnd != bad) return WIN_RECORD;
    return GetForegroundWindow() == w && !IsIconic(w) ? WIN_FRONT : WIN_NONE;
}

// Whether a window at `win` with style `style` covers the monitor at `mon` with no border: borderless fullscreen, the
// monitor's rectangle exactly and no caption or sizing frame. The recorder is per-monitor DPI aware, so both are in
// the same pixels.
static bool covers_monitor(const RECT &win, const RECT &mon, LONG style)
{
    if (style & (WS_CAPTION | WS_THICKFRAME)) return false;
    return win.left == mon.left && win.top == mon.top && win.right == mon.right && win.bottom == mon.bottom;
}

// Whether a monitor's capture is Desktop Duplication rather than Graphics Capture because the game covers it: capture on
// auto, the monitor recorded rather than a game window, the game in front covering it borderless (`covers`), and
// Desktop Duplication not failed to start twice since (`dxgi_fails`). Windows may show such a game past the compositor,
// where Graphics Capture gets hardly a frame.
static bool dxgi_for_cover(i32 capture, u64 hwnd, bool covers, i32 dxgi_fails)
{
    return capture == CAPTURE_AUTO && !hwnd && covers && dxgi_fails < 2;
}

// Whether a kept covering window (`kept`) still counts: it's there (`exists`), and minimised (`iconic`, as a fullscreen
// game is while alt-tabbed away from) or still filling the monitor (`fills`). A window in front (not kept) counts
// only when it fills it.
static bool cover_counts(bool kept, bool exists, bool iconic, bool fills)
{
    return exists && ((fills && !iconic) || (kept && iconic));
}

// Window `w` covers monitor `mon` borderless (covers_monitor), or, when it's the window kept (`kept`), is minimised
static bool window_covers(HWND w, u64 mon, bool kept)
{
    if (!w || !IsWindow(w)) return false;
    RECT wr;
    MONITORINFO mi = {sizeof mi};
    bool iconic = IsIconic(w) != 0;
    bool fills = !iconic && GetWindowRect(w, &wr) && GetMonitorInfoW((HMONITOR)(uintptr_t)mon, &mi) &&
                 covers_monitor(wr, mi.rcMonitor, GetWindowLongW(w, GWL_STYLE));
    return cover_counts(kept, true, iconic, fills);
}

// Which window covers: the one kept while it still covers (`kept_covers`), else the one in front when it covers
enum { COVER_NONE, COVER_KEPT, COVER_FRONT };
static i32 cover_pick(bool kept_covers, bool front_covers)
{
    return kept_covers ? COVER_KEPT : front_covers ? COVER_FRONT : COVER_NONE;
}

// The window of the game being played (`exe`, lower case) that covers monitor `mon` borderless, 0 for none. `kept` is
// the one found before: it covers until it closes or, not minimised, no longer fills the monitor, whatever is in front
// meanwhile (an alt-tab, the Game Bar, a prompt, the game minimised by its alt-tab), as Desktop Duplication records the
// monitor either way. Else it's
// the window in front, when it is the game's. A test copy never looks.
static HWND game_covering(const char *exe, u64 mon, HWND kept)
{
    if (!exe[0] || !mon || is_test_copy()) return 0;
    bool kept_covers = window_covers(kept, mon, true);
    HWND fg = kept_covers ? 0 : GetForegroundWindow();
    i32 pick = cover_pick(kept_covers, window_covers(fg, mon, false));
    if (pick == COVER_KEPT) return kept;
    if (pick == COVER_NONE) return 0;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return 0;
    wchar_t path[MAX_PATH];
    DWORD len = MAX_PATH;
    bool same = false;
    if (QueryFullProcessImageNameW(h, 0, path, &len)) {
        const wchar_t *base = wcsrchr(path, L'\\');
        char name[MAX_PATH * 3];
        wide_to_utf8(base ? base + 1 : path, name, sizeof name);
        same = !_stricmp(name, exe);
    }
    CloseHandle(h);
    return same ? fg : 0;
}

// The Windows build number ("26100"), as the registry has it.
static void windows_build(char *out, i32 cap)
{
    wchar_t w[32] = L"";
    DWORD size = sizeof w;
    RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"CurrentBuildNumber",
                 RRF_RT_REG_SZ, 0, w, &size);
    wide_to_utf8(w, out, cap);
}

// Capture memory: <local_dir>\capture.tsv, a line per game whose window Windows Graphics Capture couldn't record (it
// didn't start, or froze), "exe<TAB>Windows build<TAB>last window try (unix seconds)". With capture on auto, such a
// game starts on its monitor while it's in front (rec_window_plan's `bad`) instead of losing its first seconds to
// the window again. Its window is tried again once a week, and on another Windows build; a window recorded for 10
// minutes takes the game off the list. Only the recorder process reads and writes it.
struct CapBad {
    Str64 exe;
    char  build[16];
    i64   tried;
};
static const i32 CAPMEM_MAX = 256;
static const i64 CAPMEM_RETRY_S = 7 * 24 * 3600;
static const u64 CAPMEM_OK_MS = 10 * 60 * 1000;
struct CapMem {
    CapBad e[CAPMEM_MAX];
    i32    n;
};

static i64 capmem_now()
{
    FILETIME t;
    GetSystemTimeAsFileTime(&t);
    return (((i64)t.dwHighDateTime << 32 | t.dwLowDateTime) - 116444736000000000ll) / 10000000;
}

static Path capmem_file() { return path_join(g_app.paths.local_dir, L"capture.tsv"); }

static void capmem_load(CapMem *m, const Path &file)
{
    m->n = 0;
    i64 size = 0;
    char *text = read_file(file.s, &size);
    if (!text) return;
    for (char *line = text; line && *line && m->n < CAPMEM_MAX;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *build = strchr(line, '\t');
        char *tried = build ? strchr(build + 1, '\t') : 0;
        if (tried) {
            *build++ = 0;
            *tried++ = 0;
            CapBad &b = m->e[m->n++];
            b = {};
            str_set(b.exe.s, line);
            snprintf(b.build, sizeof b.build, "%s", build);
            b.tried = _strtoi64(tried, 0, 10);
        }
        line = next;
    }
    free(text);
}

static void capmem_save(const CapMem &m, const Path &file)
{
    FILE *f = file_new(file);
    if (!f) return;
    for (i32 i = 0; i < m.n; i++) fprintf(f, "%s\t%s\t%lld\n", m.e[i].exe.s, m.e[i].build, m.e[i].tried);
    file_new_done(f, file);
}

static i32 capmem_find(const CapMem &m, const char *exe)
{
    for (i32 i = 0; i < m.n; i++)
        if (!strcmp(m.e[i].exe.s, exe)) return i;
    return -1;
}

// What a game's window gets at its start: CAPMEM_WINDOW (not listed: record the window), CAPMEM_MONITOR (listed:
// its monitor while it's in front) or CAPMEM_RETRY (listed, but tried a week ago or on another build: the window
// once more, which counts as this week's try). Returns whether m changed.
enum { CAPMEM_WINDOW, CAPMEM_MONITOR, CAPMEM_RETRY };

static bool capmem_plan(CapMem *m, const char *exe, const char *build, i64 now, i32 *plan)
{
    i32 i = capmem_find(*m, exe);
    *plan = CAPMEM_WINDOW;
    if (i < 0) return false;
    CapBad &b = m->e[i];
    if (!strcmp(b.build, build) && now - b.tried < CAPMEM_RETRY_S && now >= b.tried) {
        *plan = CAPMEM_MONITOR;
        return false;
    }
    *plan = CAPMEM_RETRY;
    snprintf(b.build, sizeof b.build, "%s", build);
    b.tried = now;
    return true;
}

// The game's window couldn't be recorded: listed, tried now. The oldest try goes when the list is full.
static void capmem_bad(CapMem *m, const char *exe, const char *build, i64 now)
{
    i32 i = capmem_find(*m, exe);
    if (i < 0) {
        if (m->n == CAPMEM_MAX) {
            i32 old = 0;
            for (i32 k = 1; k < m->n; k++)
                if (m->e[k].tried < m->e[old].tried) old = k;
            m->e[old] = m->e[--m->n];
        }
        i = m->n++;
        m->e[i] = {};
        str_set(m->e[i].exe.s, exe);
    }
    snprintf(m->e[i].build, sizeof m->e[i].build, "%s", build);
    m->e[i].tried = now;
}

// The game's window was recorded: off the list. Returns whether it was on it.
static bool capmem_ok(CapMem *m, const char *exe)
{
    i32 i = capmem_find(*m, exe);
    if (i < 0) return false;
    m->e[i] = m->e[--m->n];
    return true;
}

// The settings to record with while `game` (lower-case exe, empty = the desktop) is the game being played: the
// desktop bitrate with no game, else the game bitrate, then whatever that game sets for itself. `window` is the
// game window to record instead of the monitor (audio.cpp keeps it), 0 for the monitor.
static RecSettings rec_settings_from(const Config &c, const char *game, u64 window)
{
    RecSettings s = {};
    if (rec_test_window()) window = rec_test_window();
    s.buffer_dir = c.buffer_dir;
    s.buffer_by_size = c.buffer_by_size;
    s.buffer_hours = c.buffer_hours;
    s.buffer_gb = c.buffer_gb;
    s.min_free_gb = c.min_free_gb;
    s.output_idx = c.output_idx;
    s.fps = c.fps > 0 ? c.fps : 60;
    s.codec = c.codec;
    s.encoder = c.encoder;
    s.draw_mouse = c.draw_mouse;
    s.capture = capture_parse(c.capture.s);
    s.game = game && game[0];
    if (s.game) str_set(s.game_exe.s, game);
    s.preset = c.preset;
    s.rate_control = c.rate_control;
    s.cq = c.cq;
    s.peak_factor = c.peak_factor > 0 ? c.peak_factor : 2;
    s.spatial_aq = c.spatial_aq;
    str_set(s.encoder_args, c.encoder_args);
    f32 rate = c.bitrate_mbps;
    i32 want_h = c.height;
    const AppInfo *g = 0;
    if (game && game[0]) {
        for (i32 i = 0; i < c.app_count && !g; i++)
            if (app_category(c, c.apps[i]) == CAT_GAME && !strcmp(c.apps[i].exe.s, game)) g = &c.apps[i];
    } else {
        rate = c.desktop_bitrate_mbps;
    }
    if (g) {
        const RecOverride &o = g->rec;
        if (o.bitrate_mbps > 0) rate = o.bitrate_mbps;
        if (o.fps > 0) s.fps = o.fps;
        if (o.height) want_h = o.height > 0 ? o.height : 0; // -1 = the monitor's own
        if (o.preset.s[0]) s.preset = o.preset;
        if (o.rate_control.s[0]) s.rate_control = o.rate_control;
        if (o.cq > 0) s.cq = o.cq;
    }
    s.bitrate_mbps = rate > 0 ? rate : 20;
    // Recording above what the monitor shows only makes bigger files: a 4K setting on a 1440p screen records
    // 1440p, and 120 fps on a 60 Hz screen records 60.
    i32 mw, mh, hz, adapter = 0;
    s.dxgi_output = s.output_idx;
    if (monitor_mode(s.output_idx, &mw, &mh, &hz, &s.hmonitor, &adapter, &s.dxgi_output)) {
        s.gpu = adapter ? adapter + 1 : 0;
        i32 pretend = 0; // a test copy can pretend its monitor is on another GPU (REKODR_TEST_GPU=monitor-adapter=N)
        if (test_gpu("monitor-adapter", &pretend)) s.gpu = pretend ? pretend + 1 : 0;
        if (hz > 0 && s.fps > hz) s.fps = hz;
        if (want_h > 0 && want_h < mh) {
            s.height = want_h & ~1;
            s.width = (i32)(((i64)mw * want_h / mh + 1) & ~1);
        }
        if (window && s.capture != CAPTURE_DXGI && s.hmonitor) {
            s.hwnd = window;
            // Fitted into the monitor's size (bars where its shape differs), so a window's video is the size the
            // monitor's would be whatever size the window is.
            if (!s.width) {
                s.width = mw & ~1;
                s.height = mh & ~1;
            }
        }
    }
    return s;
}

// The vendor to record with, of those whose test encode passed (`works`) and that haven't kept failing while recording
// this run (`failed`): the one forced in Options, else the first in order (the GPU's, then the CPU). A forced one that
// can't be used gives way to the rest in the same order, with *forced_out set.
static i32 pick_vendor(const RecSettings &s, u8 works, u8 failed = 0, bool *forced_out = 0)
{
    i32 forced = vendor_parse(s.encoder.s);
    if (forced_out) *forced_out = false;
    if (forced >= 0 && (works & ~failed & (1 << forced))) return forced;
    if (forced_out) *forced_out = forced >= 0;
    for (i32 v = 0; v < VENDOR_COUNT; v++)
        if (works & ~failed & (1 << v)) return v;
    return -1;
}

// Whether a capture ended through its encoder: it wouldn't open (its error names it), or encoding failed. Not a capture
// that never got the screen, nor the disk.
static bool rec_encoder_fault(const char *error, const char *encoder)
{
    if (!error || !error[0]) return false;
    size_t n = strlen(encoder);
    return (!strncmp(error, encoder, n) && error[n] == ':') || starts_with(error, "encoding:") ||
           starts_with(error, "turning the frame into NV12") || starts_with(error, "the GPU's video processor");
}

// After each capture run on a GPU encoder: true when the encoder has now failed REC_GPU_FAILS times running, so
// recording moves to the next encoder that works (another GPU's family, then the CPU). A failure is a quick run (under
// REC_GPU_QUICK) whose capture worked (it had frames or opened a segment) or whose encoder failed (rec_encoder_fault),
// and which failed or stalled with an error, while the screen wasn't locked. Any
// run that lasted longer clears the count, however it ended; anything else (Rekodr stopping the capture itself, a
// settings restart, a capture that never got the screen) leaves the count as it is.
static const i32 REC_GPU_FAILS = 3;
static const u64 REC_GPU_QUICK = 120000;
static bool rec_gpu_failed(i32 *fails, bool failed_run, bool captured, u64 lived_ms, bool locked)
{
    if (lived_ms >= REC_GPU_QUICK) {
        *fails = 0;
        return false;
    }
    if (!failed_run || !captured || locked) return false;
    return ++*fails == REC_GPU_FAILS;
}

// ---------------------------------------------------------------------------------------------------------------
// What to capture and how to encode it: the capture filters in FFmpeg's text form, the encoder and its options.

// An encoder's options by FFmpeg's names; setting one again replaces it.
struct EncOpts {
    struct {
        char k[32];
        char v[160];
    } o[48];
    i32 n;
};

static void opt_set(EncOpts *e, const char *k, const char *v)
{
    for (i32 i = 0; i < e->n; i++)
        if (!strcmp(e->o[i].k, k)) {
            str_set(e->o[i].v, v);
            return;
        }
    if (e->n == COUNT(e->o)) return;
    str_set(e->o[e->n].k, k);
    str_set(e->o[e->n].v, v);
    e->n++;
}

static void opt_setf(EncOpts *e, const char *k, const char *fmt, ...)
{
    char v[160];
    va_list a;
    va_start(a, fmt);
    vsnprintf(v, sizeof v, fmt, a);
    va_end(a);
    opt_set(e, k, v);
}

// 0 (p1, fastest) ... 6 (p7, best).
static i32 preset_step(const char *preset)
{
    if (preset[0] != 'p') return 3;
    char *end = 0;
    long n = strtol(preset + 1, &end, 10);
    if (end == preset + 1 || *end) return 3;
    return (i32)(n < 1 ? 1 : n > 7 ? 7 : n) - 1;
}

// The encoder's rate control and speed. The keyframe interval and B-frames are capture_spec's, the same for every
// vendor.
static void record_opts(EncOpts *e, i32 v, const RecSettings &s)
{
    const char *codec = s.codec.s;
    const char *rc = s.rate_control.s;
    bool av1 = !strcmp(codec, "av1");
    bool cbr = !strcmp(rc, "cbr"), cqm = !strcmp(rc, "cq");
    char bitrate[32], peak[32], cq[16];
    snprintf(bitrate, sizeof bitrate, "%lldk", (i64)llround((f64)s.bitrate_mbps * 1000.0));
    snprintf(peak, sizeof peak, "%lldk", (i64)llround((f64)s.bitrate_mbps * (cbr ? 1.0 : (f64)s.peak_factor) * 1000.0));
    snprintf(cq, sizeof cq, "%d", s.cq);
    i32 step = preset_step(s.preset.s);
    auto rate = [&](const char *b, const char *max) {
        opt_set(e, "b", b);
        opt_set(e, "maxrate", max);
        opt_set(e, "bufsize", max);
    };

    switch (v) {
    case VENDOR_NVENC:
        opt_set(e, "preset", s.preset.s);
        // Constant quality: the bitrate is only a cap, so quiet scenes take far less space.
        if (cqm) opt_set(e, "rc", "vbr"), opt_set(e, "cq", cq), rate("0", peak);
        else if (cbr) opt_set(e, "rc", "cbr"), rate(bitrate, bitrate);
        else opt_set(e, "rc", "vbr"), rate(bitrate, peak);
        if (s.spatial_aq) opt_set(e, "spatial-aq", "1");
        break;
    case VENDOR_AMF: {
        // AMF has three speed levels (AV1 a fourth); p1-p7 spread over them.
        opt_set(e, "quality", step <= 1 ? "speed" : step <= 4 ? "balanced" : (av1 && step == 6) ? "high_quality" : "quality");
        if (cqm) {
            // No capped constant quality in AMF: fixed QP, on AV1's 0-255 scale there.
            char qp[16];
            snprintf(qp, sizeof qp, "%d", av1 ? (s.cq * 5 < 255 ? s.cq * 5 : 255) : s.cq);
            opt_set(e, "rc", "cqp");
            opt_set(e, "qp_i", qp);
            opt_set(e, "qp_p", qp);
        } else if (cbr) {
            opt_set(e, "rc", "cbr");
            rate(bitrate, bitrate);
        } else {
            opt_set(e, "rc", "vbr_peak");
            rate(bitrate, peak);
        }
        if (s.spatial_aq) opt_set(e, av1 ? "aq_mode" : "vbaq", av1 ? "caq" : "1");
        break;
    }
    case VENDOR_QSV: {
        static const char *presets[7] = {"veryfast", "faster", "fast", "medium", "slow", "slower", "veryslow"};
        opt_set(e, "preset", presets[step]);
        // QSV picks its mode from what's set: maxrate = bitrate is CBR, a quality level with a bitrate is QVBR
        // (the closest it has to a capped constant quality), else VBR.
        if (cqm) opt_set(e, "global_quality", cq);
        rate(bitrate, cbr ? bitrate : peak);
        break;
    }
    default: { // the CPU. Fast presets only: this runs on the cores the game wants.
        static const char *av1_presets[7] = {"12", "11", "10", "10", "9", "8", "7"};
        static const char *x26x_presets[7] = {"ultrafast", "superfast", "veryfast", "veryfast", "faster", "fast", "medium"};
        opt_set(e, "preset", av1 ? av1_presets[step] : x26x_presets[step]);
        if (cqm) {
            // CRF capped by the peak bitrate. SVT-AV1's scale goes to 63.
            opt_setf(e, "crf", "%d", av1 ? s.cq * 63 / 51 : s.cq);
            opt_set(e, "maxrate", peak);
            opt_set(e, "bufsize", peak);
        } else if (av1) {
            // SVT-AV1 takes a peak only with CRF, and its CBR needs a low-delay mode too slow to keep up.
            opt_set(e, "b", bitrate);
        } else {
            rate(bitrate, cbr ? bitrate : peak);
        }
        // No extra keyframes on scene cuts, which would make segments longer than 2 s.
        if (!strcmp(codec, "hevc")) opt_set(e, "x265-params", "log-level=error:scenecut=0");
        else if (!av1) opt_set(e, "sc_threshold", "0");
        break;
    }
    }
}

// The player's own encoder options, written as for the command line ("-rc-lookahead 20 -tune hq"): each "-name
// value" sets option `name` (a trailing ":v" dropped). Quotes hold a value with spaces.
static void custom_opts(EncOpts *e, const char *text)
{
    char buf[256];
    str_set(buf, text);
    char *words[64];
    i32 n = 0;
    for (char *p = buf; *p && n < COUNT(words);) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        char *start = p;
        if (*p == '"') {
            start = ++p;
            while (*p && *p != '"') p++;
        } else {
            while (*p && *p != ' ' && *p != '\t') p++;
        }
        if (*p) *p++ = 0;
        words[n++] = start;
    }
    for (i32 i = 0; i + 1 < n; i++) {
        if (words[i][0] != '-' || !words[i][1]) continue;
        char key[32];
        str_set(key, words[i] + 1);
        size_t len = strlen(key);
        if (len > 2 && !strcmp(key + len - 2, ":v")) key[len - 2] = 0;
        else if (len > 4 && !strcmp(key + len - 4, ":v:0")) key[len - 4] = 0;
        opt_set(e, key, words[++i]);
    }
}

// A capture: its filters end where the encoder takes the frames. Two compare equal (memcmp) exactly when a settings
// change doesn't need a new capture.
struct CapSpec {
    char    graph[512];
    char    encoder[32];
    EncOpts opts;
    i32     fps;
    bool    test; // a test picture, nothing captured: no GPU device unless it's uploaded to one
    i32     gpu;  // the DXGI adapter plus 1 the capture and encoder run on; 0 the default device (gpu_device_new)
};

// Whether the capture's filters run on a GPU device: a test picture only when it's uploaded there
static bool cap_on_gpu(const CapSpec &s) { return !s.test || strstr(s.graph, ",hwupload"); }

// Windows Graphics Capture (gfxcapture, `wgc`) is the default: Desktop Duplication (ddagrab) can keep running while
// handing out the same frame forever. gfxcapture scales on the GPU, and it only delivers a frame when the screen
// changed. The capture thread repeats frames to hold the frame rate and counts them, but only once the next frame
// comes: while the screen stays the same nothing is written, and the gap is filled in when it changes. The repeat
// count, beside the recorder's own look at the picture (ScreenWatch), is how a frozen capture is spotted.
static void capture_spec(CapSpec *c, i32 vendor, const RecSettings &s, bool wgc)
{
    memset(c, 0, sizeof *c);
    c->fps = s.fps;
    c->test = s.test_source || test_picture_only(); // a test copy records the test picture, whatever it was asked
    c->gpu = s.gpu;
    if (c->test && vendor != VENDOR_CPU && test_gpu("")) {
        // A test copy under REKODR_TEST_GPU: the test picture reaches the GPU's encoder as the screen does
        snprintf(c->graph, sizeof c->graph, "testsrc2=size=1280x720:rate=%d,realtime,format=bgra,hwupload%s", s.fps,
                 capture_filter(vendor));
    } else if (c->test) {
        snprintf(c->graph, sizeof c->graph, "testsrc2=size=1280x720:rate=%d,realtime,format=yuv420p", s.fps);
    } else if (wgc) {
        char size[64] = "";
        if (s.width > 0 && s.height > 0)
            snprintf(size, sizeof size, ":width=%d:height=%d:resize_mode=scale_aspect", s.width, s.height);
        snprintf(c->graph, sizeof c->graph, "gfxcapture=%s=%llu:max_framerate=%d:capture_cursor=%d:display_border=0%s%s",
                 s.hwnd ? "hwnd" : "hmonitor", (unsigned long long)(s.hwnd ? s.hwnd : s.hmonitor), s.fps,
                 s.draw_mouse ? 1 : 0, size, capture_filter(vendor));
    } else {
        char filter[160];
        capture_filter_scaled(vendor, s.width, s.height, filter, sizeof filter);
        snprintf(c->graph, sizeof c->graph, "ddagrab=output_idx=%d:framerate=%d:draw_mouse=%d%s", s.dxgi_output, s.fps,
                 s.draw_mouse ? 1 : 0, filter);
    }
    str_set(c->encoder, encoder_name(vendor, s.codec.s));
    record_opts(&c->opts, vendor, s);
    // No B-frames and a keyframe every segment: easy to cut, quick to scrub in an editor.
    opt_set(&c->opts, "bf", "0");
    opt_setf(&c->opts, "g", "%d", s.fps * SEGMENT_SECS);
    // The player's own options last, so they win
    custom_opts(&c->opts, s.encoder_args);
}

// ---------------------------------------------------------------------------------------------------------------
// Encoder detection

static bool capture_probe(i32 vendor, const char *codec, i32 adapter = -1, i32 w = 256, i32 h = 256);

// Fits w x h into what an encoder takes, in the same shape: GPU encoders make H.264 up to 4096 pixels a side and
// newer codecs up to 8192, and most screens are within the first. `takes` tries a size, on an encoder that works.
// False when w x h needs no fitting, or no smaller size works either.
template <class F> static bool enc_fit_size(i32 *w, i32 *h, F takes)
{
    static const i32 SIDES[] = {8192, 4096};
    i32 side = *w > *h ? *w : *h;
    if (side <= SIDES[COUNT(SIDES) - 1] || takes(*w & ~1, *h & ~1)) return false;
    for (i32 most : SIDES) {
        if (most >= side) continue;
        i32 fw = (i32)((i64)*w * most / side) & ~1, fh = (i32)((i64)*h * most / side) & ~1;
        if (!takes(fw, fh)) continue;
        *w = fw;
        *h = fh;
        return true;
    }
    return false;
}

// The same for `vendor`'s encoder of `codec` on GPU `gpu` (RecSettings.gpu), by test encodes. What was found is kept
// while the recorder runs. The recorder thread's.
static bool enc_fit(i32 vendor, const char *codec, i32 gpu, i32 *w, i32 *h)
{
    static struct { i32 vendor, codec, gpu, w, h, to_w, to_h; } known[8];
    static i32 known_n;
    if (vendor == VENDOR_CPU) return false; // takes any size
    i32 c = codec_index(codec), from_w = *w, from_h = *h;
    for (i32 i = 0; i < known_n && i < COUNT(known); i++) {
        const auto &k = known[i];
        if (k.vendor != vendor || k.codec != c || k.gpu != gpu || k.w != from_w || k.h != from_h) continue;
        *w = k.to_w;
        *h = k.to_h;
        return *w != from_w || *h != from_h;
    }
    bool took = false;
    bool fitted = enc_fit_size(w, h, [&](i32 tw, i32 th) {
        took = capture_probe(vendor, codec, gpu - 1, tw, th);
        return took;
    });
    if (!took) return false; // nothing to try, or nothing worked: tried again at the next run
    known[known_n++ % COUNT(known)] = {vendor, c, gpu, from_w, from_h, *w, *h};
    if (fitted)
        log_line("recorder: %s can't take %dx%d: recording %dx%d", encoder_name(vendor, codec), from_w, from_h, *w, *h);
    return fitted;
}

// Makes the size `s` records at one its encoder takes, before capture_spec. `said` is that size, or empty when the
// one asked for stays.
static void rec_fit(RecSettings *s, i32 vendor, char (&said)[32])
{
    said[0] = 0;
    if (vendor < 0 || s->test_source || test_picture_only()) return;
    i32 w = s->width, h = s->height, hz;
    u64 hmon;
    if ((w <= 0 || h <= 0) && !monitor_mode(s->output_idx, &w, &h, &hz, &hmon)) return;
    if (!enc_fit(vendor, s->codec.s, s->gpu, &w, &h)) return;
    s->width = w;
    s->height = h;
    snprintf(said, sizeof said, "%dx%d", w, h);
}

// Main hears the fitted size at the recorder's first run, and when it changes
static void rec_fit_tell(const char *said)
{
    static char told[32] = "?";
    if (!strcmp(told, said)) return;
    str_set(told, said);
    rec_post(REC_FITTED, 0, said);
}

// Whether the recorder kept dying down to the last step-down, the CPU encoder (record.cpp). A driver that crashes in
// its own encoder's test would end each new recorder there, so no GPU encoder is tested then.
static bool rec_cpu_only();

// AV1 is offered only on NVENC (RTX 40 and newer; the test encode fails on older cards): AMD's and Intel's AV1 and
// the CPU's aren't tried yet.
static bool probe_vendor_offered(i32 vendor, const char *codec)
{
    return strcmp(codec, "av1") || vendor == VENDOR_NVENC;
}

struct DetectJob {
    i32  codec;
    u8   works;
    bool cpu_only; // rec_cpu_only when the detection began
};

static DetectJob g_detect_jobs[CODEC_COUNT];

static DWORD WINAPI detect_codec_thread(void *arg)
{
    DetectJob *j = (DetectJob *)arg;
    j->works = 0;
    for (i32 v = j->cpu_only ? VENDOR_CPU : 0; v < VENDOR_COUNT; v++)
        if (probe_vendor_offered(v, CODECS[j->codec]) && capture_probe(v, CODECS[j->codec])) j->works |= (u8)(1 << v);
    return 0;
}

// The vendors whose test encode passes on DXGI adapter `adapter` for `codec`: tested the first time a monitor on
// that GPU is recorded, then kept. The CPU's needs no GPU.
static void detect_summary(const u8 *works, char *out, i32 cap);
static u8 works_on_gpu(i32 adapter, const char *codec)
{
    static u16 cache[8][CODEC_COUNT]; // works, with 0x100 once tested
    i32 c = codec_index(codec);
    if (adapter < 0 || adapter >= 8 || rec_cpu_only()) return 1 << VENDOR_CPU;
    if (!(cache[adapter][c] & 0x100)) {
        u8 works = 0;
        for (i32 v = 0; v < VENDOR_COUNT; v++)
            if (probe_vendor_offered(v, codec) && capture_probe(v, codec, v == VENDOR_CPU ? -1 : adapter))
                works |= (u8)(1 << v);
        cache[adapter][c] = (u16)(0x100 | works);
        u8 all[CODEC_COUNT] = {};
        all[c] = works;
        char summary[256];
        detect_summary(all, summary, sizeof summary);
        char *part = strstr(summary, codec), *more = part ? strstr(part, " - ") : 0;
        if (more) *more = 0; // only this format was tested
        log_line("recorder: encoders on GPU %d: %s", adapter, part ? part : summary);
    }
    return (u8)(cache[adapter][c] & 0xff);
}

// "h264 nvenc, cpu - hevc nvenc, cpu - av1 none"
static void detect_summary(const u8 *works, char *out, i32 cap)
{
    out[0] = 0;
    for (i32 c = 0; c < CODEC_COUNT; c++) {
        char part[64];
        i32 n = snprintf(part, sizeof part, "%s%s ", c ? " - " : "", CODECS[c]);
        bool any = false;
        for (i32 v = 0; v < VENDOR_COUNT; v++) {
            if (!(works[c] & (1 << v))) continue;
            n += snprintf(part + n, sizeof part - n, "%s%s", any ? ", " : "", VENDOR_KEYS[v]);
            any = true;
        }
        if (!any) snprintf(part + n, sizeof part - n, "none");
        strncat_s(out, cap, part, _TRUNCATE);
    }
}

// Logs which GPUs decode AV1, each by its DXGI index ("0 NVIDIA GeForce RTX 4070 Ti yes, 1 AMD Radeon(TM) no").
// Recording and the scrub both run on the first GPU (adapter 0), so only its test decode decides; the
// others are listed to show what a second GPU could do.
static void detect_log_gpus_av1()
{
    IDXGIFactory1 *factory = 0;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;
    char line[512] = "";
    IDXGIAdapter1 *a = 0;
    for (UINT i = 0; i < 8 && factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 d = {};
        a->GetDesc1(&d);
        bool yes = false;
        ID3D11Device *dev = 0;
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            SUCCEEDED(D3D11CreateDevice(a, D3D_DRIVER_TYPE_UNKNOWN, 0, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, 0, 0,
                                        D3D11_SDK_VERSION, &dev, 0, 0))) {
            ID3D11VideoDevice *vd = 0;
            if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&vd)))) {
                yes = media_video_av1(vd);
                vd->Release();
            }
            dev->Release();
        }
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            char name[128];
            wide_to_utf8(d.Description, name, sizeof name);
            size_t n = strlen(line);
            snprintf(line + n, sizeof line - n, "%s%u %s %s", n ? ", " : "", i, name, yes ? "yes" : "no");
        }
        a->Release();
    }
    factory->Release();
    log_line("recorder: AV1 decoding by GPU: %s", line[0] ? line : "no GPU");
}

// The encoders are tested at start. A GPU driver can still be loading when Windows starts Rekodr, so finding no GPU
// encoder is retried 4 times, 30 s apart. The recorder thread switches over when a retry finds one. With the recorder
// down to the CPU encoder (rec_cpu_only) only that one is tested, and all of them once that ends.
static DWORD WINAPI detect_thread(void *)
{
    char last[256] = "";
    bool gpus_logged = false;
    for (i32 attempt = 0;;) {
        bool cpu_only = rec_cpu_only();
        if (!cpu_only && !gpus_logged) {
            detect_log_gpus_av1();
            gpus_logged = true;
        }
        u8 works[CODEC_COUNT] = {};
        u64 took = GetTickCount64();
        HANDLE threads[CODEC_COUNT];
        for (i32 c = 0; c < CODEC_COUNT; c++) {
            g_detect_jobs[c].codec = c;
            g_detect_jobs[c].cpu_only = cpu_only;
            threads[c] = thread_start(detect_codec_thread, &g_detect_jobs[c]);
        }
        WaitForMultipleObjects(CODEC_COUNT, threads, TRUE, INFINITE);
        for (i32 c = 0; c < CODEC_COUNT; c++) {
            CloseHandle(threads[c]);
            works[c] = g_detect_jobs[c].works;
        }
        char summary[256];
        detect_summary(works, summary, sizeof summary);
        if (strcmp(summary, last)) {
            log_line("recorder: encoders (%.1fs): %s", (GetTickCount64() - took) / 1000.0, summary);
            str_set(last, summary);
        }

        AcquireSRWLockExclusive(&g_rec.lock);
        memcpy(g_rec.works, works, sizeof works);
        g_rec.detected = true;
        g_rec.generation++;
        ReleaseSRWLockExclusive(&g_rec.lock);
        SetEvent(g_rec.detect_done);
        SetEvent(g_rec.wake);
        i64 packed = 0;
        for (i32 c = 0; c < CODEC_COUNT; c++) packed |= (i64)works[c] << (8 * c);
        rec_post(REC_DETECTED, packed | (cpu_only ? REC_DETECTED_CPU_ONLY : 0), summary);

        if (cpu_only) {
            while (rec_cpu_only())
                if (rec_sleep(1000, false)) return 0;
            continue;
        }
        bool gpu = false;
        for (i32 c = 0; c < CODEC_COUNT; c++) gpu |= (works[c] & ~(1 << VENDOR_CPU)) != 0;
        if (gpu || ++attempt > 4 || rec_sleep(30000, false)) break;
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// System info: each GPU Windows has, its driver and monitors, and which formats it encodes and decodes for Rekodr,
// as text for a bug report (Options > General > Troubleshooting). Each GPU's own encoder gets the detection's test
// encode on that GPU; its decoding is what its video device lists. Runs on a worker of its own, when asked.

static const char *const CODEC_LABELS[CODEC_COUNT] = {"H.264", "HEVC", "AV1"};

static const char *gpu_vendor_name(u32 id)
{
    return id == 0x10de ? "NVIDIA" : id == 0x1002 ? "AMD" : id == 0x8086 ? "Intel" : id == 0x1414 ? "Microsoft" : "other";
}

// Lines for each GPU:
//   GPU 0: NVIDIA GeForce RTX 4070 Ti (NVIDIA 10de:2782), driver 32.0.16.2124, 11994 MB, 3 monitors
//     encodes: H.264, HEVC, AV1 (NVENC) - decodes: H.264, HEVC, AV1
static void sysinfo_gpus(char *out, i32 cap)
{
    i32 n = 0;
    out[0] = 0;
    IDXGIFactory1 *factory = 0;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        snprintf(out, cap, "GPUs: Windows didn't list them\n");
        return;
    }
    IDXGIAdapter1 *a = 0;
    for (UINT i = 0; i < 8 && n < cap - 1 && factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 d = {};
        a->GetDesc1(&d);
        char name[64], driver[32];
        perf_model(d.Description, name, sizeof name);
        adapter_driver(a, driver, sizeof driver);
        i32 monitors = 0;
        for (IDXGIOutput *o = 0; a->EnumOutputs((UINT)monitors, &o) == S_OK; monitors++) o->Release();
        bool soft = (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
        n += snprintf(out + n, cap - n, "GPU %u: %s (%s %04x:%04x), driver %s, %llu MB, %d monitor%s%s\n", i, name,
                      gpu_vendor_name(d.VendorId), d.VendorId, d.DeviceId, driver[0] ? driver : "unknown",
                      (unsigned long long)(d.DedicatedVideoMemory >> 20), monitors, monitors == 1 ? "" : "s",
                      soft ? ", Windows' software renderer" : "");
        if (n > cap - 1) n = cap - 1;
        if (soft) {
            a->Release();
            continue;
        }
        char enc[64] = "", dec[64] = "";
        i32 v = gpu_vendor_encoder(d.VendorId);
        for (i32 c = 0; v >= 0 && c < CODEC_COUNT; c++)
            if (capture_probe(v, CODECS[c], (i32)i))
                snprintf(enc + strlen(enc), sizeof enc - strlen(enc), "%s%s", enc[0] ? ", " : "", CODEC_LABELS[c]);
        ID3D11Device *dev = 0;
        ID3D11VideoDevice *vd = 0;
        if (SUCCEEDED(D3D11CreateDevice(a, D3D_DRIVER_TYPE_UNKNOWN, 0, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, 0, 0,
                                        D3D11_SDK_VERSION, &dev, 0, 0)) &&
            SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&vd)))) {
            const GUID *profiles[CODEC_COUNT] = {&DECODE_H264, &DECODE_HEVC, &DECODE_AV1};
            for (i32 c = 0; c < CODEC_COUNT; c++)
                if (c == 2 ? media_video_av1(vd) : media_video_decodes(vd, *profiles[c]))
                    snprintf(dec + strlen(dec), sizeof dec - strlen(dec), "%s%s", dec[0] ? ", " : "", CODEC_LABELS[c]);
        }
        if (vd) vd->Release();
        if (dev) dev->Release();
        a->Release();
        static const char *const families[VENDOR_COUNT] = {"NVENC", "AMF", "Quick Sync", "CPU"};
        n += snprintf(out + n, cap - n, "  encodes: %s%s%s%s - decodes: %s\n", enc[0] ? enc : "none", v >= 0 ? " (" : "",
                      v >= 0 ? families[v] : "", v >= 0 ? ")" : "", dec[0] ? dec : "none");
        if (n > cap - 1) n = cap - 1;
    }
    factory->Release();
}

// The look at each GPU, on a worker: idle, looking, then done with its text in `gpus`
enum { SYSINFO_IDLE, SYSINFO_LOOKING, SYSINFO_DONE };
static struct {
    volatile LONG state;
    char          gpus[4096];
} g_sysinfo;

static DWORD WINAPI sysinfo_thread(void *)
{
    sysinfo_gpus(g_sysinfo.gpus, sizeof g_sysinfo.gpus);
    InterlockedExchange(&g_sysinfo.state, SYSINFO_DONE);
    return 0;
}

static void sysinfo_start()
{
    if (InterlockedCompareExchange(&g_sysinfo.state, SYSINFO_LOOKING, SYSINFO_IDLE) != SYSINFO_IDLE) return;
    HANDLE t = thread_start(sysinfo_thread, 0);
    if (t) CloseHandle(t);
    else InterlockedExchange(&g_sysinfo.state, SYSINFO_IDLE);
}

// ---------------------------------------------------------------------------------------------------------------
// The capture: FFmpeg's libraries on a thread of its own, from the capture filters through the encoder to 2 s
// Matroska segments (FFmpeg's segment muxer, which lists each finished one in list.csv). Clusters of up to 1 s are
// flushed as they're made, so the segment being written can be read up to its last second.
//
// The files are another thread's (cap_writer): a drive that holds a write up for a while doesn't keep the capture from
// taking the screen's next frames. The encoder's packets wait for it in a queue, CAP_QUEUE of them or CAP_QUEUE_BYTES
// at most; with that full the capture waits too, and the frames it misses are repeats (Capture::late).

enum { CAP_QUEUE = 1200, CAP_QUEUE_BYTES = 32 << 20 };
static i32 g_cap_queue_max = CAP_QUEUE; // the tests fill a shorter one
static u32 g_cap_slow_ms = 3000;        // a packet that has waited this long: the drive is slow (cap_drive)
static u32 g_cap_stuck_ms = 15000;      // and one write that takes this long: it is stuck
static u32 g_cap_room_ms = 10000;       // the queue had room for this long: no more video is lost (cap_losing)
static int (*g_cap_drive_test)(i64 us); // the tests' slow or failing drive, asked before each packet's write

// One thing for the writer: a packet, or the stream's parameters from the next segment on (another encoder, cap_put)
struct CapItem {
    AVPacket          *pkt;
    AVCodecParameters *par;
    i64                end_us; // where the video ends with this packet
    u64                tick;   // GetTickCount64 when it was queued
    i32                bytes;
};

struct CapQueue {
    SRWLOCK            lock;
    CONDITION_VARIABLE data, space;
    CapItem            items[CAP_QUEUE]; // a ring; the one being written stays in it until it is
    i32                head, n;
    i64                bytes;
    bool               closing;    // nothing more comes: the writer ends once it's empty
    bool               waiting;    // the capture waits for room
    bool               losing;     // it had to, so frames are lost, until cap_losing finds that over
    u64                full_at;    // GetTickCount64 when it last waited
    volatile bool      failed;     // a write failed (Capture::error says how): the rest is dropped
    volatile i64       since;      // GetTickCount64 when the write in hand began, 0 for none
    volatile i64       drop_at;    // from this GetTickCount64 on nothing more is written (a quit), 0 = never
    volatile LONG      write_ms;   // the longest write, and the most that waited, since the last report (cap_report)
    volatile LONG      most;
};

enum { REC_RECENT = 8 };
struct Capture {
    CapSpec       spec;
    Path          run_dir;
    HANDLE        thread;
    volatile LONG refs;    // the capture thread and the recorder thread: the last to let go frees it
    volatile LONG stop;    // finish the segment and end
    volatile LONG ended;   // the thread is done, and `code` says how
    i32           code;    // 0 = ended when asked, 1 = failed
    volatile LONG in_pull; // waiting on the capture for a frame (a still screen keeps it there)
    volatile LONG renew;   // 1: build the capture again in place after its next frame, 0 once done, 2 if it couldn't
    // A settings change taken in place, the run going on: `next` is set, then change = 1. Its capture is built after
    // the next frame and its encoder opened at the next segment; then change = 0, or 2 if it couldn't be done (the
    // run ends there). Only a change of capture (the graph) or of the encoder's options: the encoder, frame rate and
    // picture size stay.
    CapSpec       next;
    volatile LONG change;
    volatile i64  renewals;     // captures built again in place
    volatile i64  segment_tick; // GetTickCount64 when a segment began (a keyframe was written)
    volatile i64  frame_tick;   // GetTickCount64 when the last frame was encoded
    volatile i64  frames, dups; // frames encoded, and how many of them repeated the one before
    // Frames the capture gave, counted as each comes: before the repeats that fill the gap before it are encoded,
    // which after a still stretch takes seconds
    volatile i64  pulled;
    volatile i64  drops;        // frames the capture gave that the frame rate had no room for
    // Repeats written for slots that passed while the capture thread was still at work on the frame before: frames
    // the screen may have had that the recorder had no time to take, the only frames it loses itself
    volatile i64  late;
    volatile i64  out_us;       // how much video has been written
    volatile i64  anchor_us;    // the shared clock's time of frame 0, once the first frame came
    i32           output_idx;   // the monitor recorded (monitor_mode's index); -1 for a window or a test picture
    volatile i64  hmonitor;     // its handle as the capture last found it: a new one when Windows gave it one
    SRWLOCK       lock;         // the lines and the error
    char          recent[REC_RECENT][320]; // FFmpeg's newest error lines, a ring: the newest is (recent_n - 1)
    i32           recent_n;
    char          error[400];   // what ended it, when it failed
    CapQueue      q;            // what its writer has still to write
};

// Capture threads asked to stop that haven't ended: still waiting on a frame (a capture that stopped handing them out)
// or on a drive that is stuck. Each ends by itself once that comes.
static volatile LONG g_cap_abandoned;

// Nothing is captured for the buffer move's hold (its number, 0 for none): it's said once no capture has a file open in
// the old folder any more, one left behind by a stop (capture_stop) neither
static void rec_hold_reached(LONG hold)
{
    if (hold && !InterlockedCompareExchange(&g_cap_abandoned, 0, 0)) InterlockedExchange(&g_rec_held, hold);
}

static void capture_release(Capture *c)
{
    if (InterlockedDecrement(&c->refs)) return;
    if (c->thread) CloseHandle(c->thread);
    delete c;
}

static void cap_line(void *ctx, const char *line)
{
    Capture *c = (Capture *)ctx;
    AcquireSRWLockExclusive(&c->lock);
    str_set(c->recent[c->recent_n % REC_RECENT], line);
    c->recent_n++;
    ReleaseSRWLockExclusive(&c->lock);
}

static bool cap_fail(Capture *c, const char *what, int e)
{
    char b[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(e, b, sizeof b);
    AcquireSRWLockExclusive(&c->lock);
    if (!c->error[0]) snprintf(c->error, sizeof c->error, "%s: %s", what, b);
    ReleaseSRWLockExclusive(&c->lock);
    return false;
}

enum CapDrive { CAP_DRIVE_OK, CAP_DRIVE_SLOW, CAP_DRIVE_STUCK };

// How the buffer's drive takes the capture's video
static CapDrive cap_drive(Capture *c)
{
    CapQueue &q = c->q;
    AcquireSRWLockShared(&q.lock);
    u64 now = GetTickCount64(), since = (u64)q.since;
    bool slow = q.n && now - q.items[q.head].tick >= g_cap_slow_ms;
    ReleaseSRWLockShared(&q.lock);
    if (since && now - since >= g_cap_stuck_ms) return CAP_DRIVE_STUCK;
    return slow ? CAP_DRIVE_SLOW : CAP_DRIVE_OK;
}

// Whether video is being lost because the queue is full: from the first wait for room until the drive keeps up again.
// The log has a line for the start (cap_queue) and one for the end.
static bool cap_losing(Capture *c)
{
    CapQueue &q = c->q;
    bool slow = cap_drive(c) != CAP_DRIVE_OK;
    AcquireSRWLockExclusive(&q.lock);
    bool over = q.losing && !q.waiting && !slow && GetTickCount64() - q.full_at >= g_cap_room_ms;
    if (over) q.losing = false;
    bool losing = q.losing;
    ReleaseSRWLockExclusive(&q.lock);
    if (over) log_line("recorder: the buffer's drive keeps up again");
    return losing;
}

// How much video waits to be written, in seconds
static f64 cap_queued_secs(Capture *c)
{
    CapQueue &q = c->q;
    AcquireSRWLockShared(&q.lock);
    i64 to = q.n ? q.items[(q.head + q.n - 1) % CAP_QUEUE].end_us : 0;
    ReleaseSRWLockShared(&q.lock);
    return to > c->out_us ? (to - c->out_us) / 1e6 : 0;
}

// The capture thread's own FFmpeg objects. From cap_open_file on, `oc` and what it writes are the writer's.
struct CapRun {
    AVBufferRef     *device; // D3D11, for every filter of the graph
    AVFilterGraph   *graph;
    AVFilterContext *sink;
    AVCodecContext  *enc;
    AVFormatContext *oc;
    AVStream        *st;
    bool             header;
    Capture         *cap;     // for the writer
    HANDLE           writer;
    int              end;     // the trailer's error, set by the writer as it ends
    i64              full_us; // time spent waiting for room in the queue
    AVFrame         *frame, *last;
    AVFrame         *own;      // cap_own's copy, kept for the run (empty between frames)
    AVPacket        *pkt;
    i64              anchor_us; // the shared clock's time of frame 0
    bool             swap;      // the change's encoder waits for the next segment (cap_put)
    bool             closed;    // the capture ended: its window closed, or its monitor's capture item did
    // AMF's H.264 fails on BGRA textures (AMF error 18 at every size): for it each frame is turned into NV12 on the
    // GPU first, by the video processor (preview.cpp's scaler), into a pool of the encoder's own
    PvScaler         nv12;
    DXGI_FORMAT      nv12_in;   // the texture format the scaler was opened for
    AVBufferRef     *nv12_pool;
    AVFrame         *nv12_frame;
    f64              enc_ms;    // time spent encoding the master since the last report, and its frames
    i64              enc_frames;
    u64              report_tick;
    i64              report_drops, report_late;
};

static void cap_run_free(CapRun *r)
{
    avfilter_graph_free(&r->graph);
    avcodec_free_context(&r->enc);
    if (r->oc) avformat_free_context(r->oc);
    r->oc = 0;
    av_frame_free(&r->frame);
    av_frame_free(&r->last);
    av_frame_free(&r->own);
    av_packet_free(&r->pkt);
    pv_scaler_free(&r->nv12);
    av_buffer_unref(&r->nv12_pool);
    av_frame_free(&r->nv12_frame);
    av_buffer_unref(&r->device);
}

// Whether the encoder `name` gets frames like `like` through cap_nv12: AMF's H.264 given BGRA textures
static bool cap_needs_nv12(const char *name, const AVFrame *like)
{
    if (strcmp(name, "h264_amf") || !like || like->format != AV_PIX_FMT_D3D11 || !like->hw_frames_ctx) return false;
    AVPixelFormat sw = ((AVHWFramesContext *)like->hw_frames_ctx->data)->sw_format;
    return sw == AV_PIX_FMT_BGRA || sw == AV_PIX_FMT_RGBA;
}

// The video processor, on the frames' own device, for frames like `like` into NV12 the same size. False if the GPU
// can't.
static bool cap_nv12_scaler(CapRun *r, const AVFrame *like)
{
    pv_scaler_free(&r->nv12);
    AVHWFramesContext *src = (AVHWFramesContext *)like->hw_frames_ctx->data;
    AVD3D11VADeviceContext *hw = (AVD3D11VADeviceContext *)src->device_ctx->hwctx;
    D3D11_TEXTURE2D_DESC td;
    ((ID3D11Texture2D *)like->data[0])->GetDesc(&td);
    r->nv12_in = td.Format;
    return pv_scaler_open(&r->nv12, hw, like->width, like->height, td.Format, pv_in_colours(like, td.Format),
                          like->width, like->height);
}

// The video processor (cap_nv12_scaler) and an NV12 pool, on the frames' own device, for frames like `like`, the
// same size. False if the GPU can't.
static bool cap_nv12_open(CapRun *r, const AVFrame *like)
{
    av_buffer_unref(&r->nv12_pool);
    if (!cap_nv12_scaler(r, like)) return false;
    AVHWFramesContext *src = (AVHWFramesContext *)like->hw_frames_ctx->data;
    r->nv12_pool = av_hwframe_ctx_alloc(src->device_ref);
    if (!r->nv12_pool) return false;
    AVHWFramesContext *fc = (AVHWFramesContext *)r->nv12_pool->data;
    fc->format = AV_PIX_FMT_D3D11;
    fc->sw_format = AV_PIX_FMT_NV12;
    fc->width = like->width, fc->height = like->height;
    ((AVD3D11VAFramesContext *)fc->hwctx)->BindFlags = D3D11_BIND_RENDER_TARGET;
    if (av_hwframe_ctx_init(r->nv12_pool) < 0) return av_buffer_unref(&r->nv12_pool), false;
    if (!r->nv12_frame) r->nv12_frame = av_frame_alloc();
    return r->nv12_frame != 0;
}

// The frame to give the encoder for `f`: `f` itself, or with cap_nv12 its NV12 copy, coded as the scaler makes it
// (BT.709 at limited range). 0 if that failed.
static AVFrame *cap_nv12(CapRun *r, AVFrame *f)
{
    if (!r->nv12_pool || !f) return f;
    AVFrame *o = r->nv12_frame;
    av_frame_unref(o);
    if (av_hwframe_get_buffer(r->nv12_pool, o, 0) < 0 || !pv_scale(&r->nv12, f, o)) return 0;
    av_frame_copy_props(o, f);
    o->colorspace = AVCOL_SPC_BT709, o->color_primaries = AVCOL_PRI_BT709, o->color_trc = AVCOL_TRC_BT709;
    o->color_range = AVCOL_RANGE_MPEG;
    return o;
}

// The graph from its text, ending in a sink. Every filter gets the D3D11 device before it starts (hwupload wants it
// then).
static bool cap_graph(Capture *c, CapRun *r, const char *text, bool gpu)
{
    if (!video_source_allowed(text)) return cap_fail(c, "a test copy records only its test picture", AVERROR(EPERM));
    int e = 0;
    if (gpu && !r->device && c->spec.gpu > 0) {
        char idx[12];
        snprintf(idx, sizeof idx, "%d", c->spec.gpu - 1);
        if ((e = av_hwdevice_ctx_create(&r->device, AV_HWDEVICE_TYPE_D3D11VA, idx, 0, 0)) < 0)
            return cap_fail(c, "the GPU the monitor is on (it can't be opened to record from)", e);
    }
    if (gpu && !r->device && (e = gpu_device_new(&r->device)) < 0)
        return cap_fail(c, "the GPU device", e);
    r->graph = avfilter_graph_alloc();
    if (!r->graph) return cap_fail(c, "the capture", AVERROR(ENOMEM));
    AVFilterGraphSegment *seg = 0;
    AVFilterInOut *in = 0, *out = 0;
    e = avfilter_graph_segment_parse(r->graph, text, 0, &seg);
    if (e >= 0) e = avfilter_graph_segment_create_filters(seg, 0);
    for (unsigned i = 0; e >= 0 && r->device && i < r->graph->nb_filters; i++)
        if (!r->graph->filters[i]->hw_device_ctx) r->graph->filters[i]->hw_device_ctx = av_buffer_ref(r->device);
    if (e >= 0) e = avfilter_graph_segment_apply_opts(seg, 0);
    if (e >= 0) e = avfilter_graph_segment_init(seg, 0);
    if (e >= 0) e = avfilter_graph_segment_link(seg, 0, &in, &out);
    avfilter_graph_segment_free(&seg);
    if (e >= 0 && (in || !out || out->next)) e = AVERROR(EINVAL); // a source and its filters: one end, no inputs
    if (e >= 0) e = avfilter_graph_create_filter(&r->sink, avfilter_get_by_name("buffersink"), "out", 0, 0, r->graph);
    if (e >= 0) e = avfilter_link(out->filter_ctx, out->pad_idx, r->sink, 0);
    avfilter_inout_free(&in);
    avfilter_inout_free(&out);
    if (e < 0) return cap_fail(c, "the capture's filters", e);
    e = avfilter_graph_config(r->graph, 0);
    if (e < 0) return cap_fail(c, "starting the capture", e);
    if (!r->frame) r->frame = av_frame_alloc();
    if (!r->last) r->last = av_frame_alloc();
    if (!r->pkt) r->pkt = av_packet_alloc();
    if (!r->frame || !r->last || !r->pkt) return cap_fail(c, "the capture", AVERROR(ENOMEM));
    return true;
}

// The next frame from the capture into r->frame. False on an error, or when the capture ended (r->closed).
static bool cap_pull(Capture *c, CapRun *r)
{
    InterlockedExchange(&c->in_pull, 1);
    int e = av_buffersink_get_frame(r->sink, r->frame);
    InterlockedExchange(&c->in_pull, 0);
    if (e == AVERROR_EOF) {
        r->closed = true;
        AcquireSRWLockExclusive(&c->lock);
        bool window = !strncmp(c->spec.graph, "gfxcapture=hwnd=", 16);
        if (!c->error[0])
            snprintf(c->error, sizeof c->error, window ? "the captured window closed" : "the monitor's capture closed");
        ReleaseSRWLockExclusive(&c->lock);
        return false;
    }
    return e < 0 ? cap_fail(c, "capturing", e) : true;
}

// The colours a master is coded in, which its tags say, from a frame like the ones the encoder gets. The screen's BGRA
// goes into NVENC and AMF as it is: NVENC codes it in BT.601 at limited range whatever it is told, and AMF codes it as
// its tags ask, so both are told that. Frames already in YUV are coded as they are: those that name no YUV matrix come
// from FFmpeg's scaler, which makes BT.601 then, at the range they say.
static void cap_colours(AVCodecContext *e, const AVFrame *like)
{
    e->color_range = like->color_range;
    e->color_primaries = like->color_primaries;
    e->color_trc = like->color_trc;
    e->colorspace = like->colorspace;
    AVPixelFormat fmt = e->hw_frames_ctx ? ((AVHWFramesContext *)e->hw_frames_ctx->data)->sw_format : e->pix_fmt;
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(fmt);
    if (d && (d->flags & AV_PIX_FMT_FLAG_RGB)) {
        e->colorspace = AVCOL_SPC_BT470BG;
        e->color_range = AVCOL_RANGE_MPEG;
    } else if (like->colorspace == AVCOL_SPC_RGB || like->colorspace == AVCOL_SPC_UNSPECIFIED) {
        e->colorspace = AVCOL_SPC_BT470BG;
    }
}

// The encoder, shaped by the sink and a frame (cap_colours).
static bool cap_encoder(Capture *c, CapRun *r, const char *name, const EncOpts *opts, i32 fps, bool global_header,
                        const AVFrame *like)
{
    const AVCodec *codec = test_gpu_encoder_missing(name) ? 0 : avcodec_find_encoder_by_name(name);
    if (!codec) return cap_fail(c, name, AVERROR_ENCODER_NOT_FOUND);
    AVCodecContext *e = r->enc = avcodec_alloc_context3(codec);
    if (!e) return cap_fail(c, name, AVERROR(ENOMEM));
    e->width = av_buffersink_get_w(r->sink);
    e->height = av_buffersink_get_h(r->sink);
    e->pix_fmt = (AVPixelFormat)av_buffersink_get_format(r->sink);
    bool nv12 = cap_needs_nv12(name, like);
    pv_scaler_free(&r->nv12);
    av_buffer_unref(&r->nv12_pool);
    if (nv12 && !cap_nv12_open(r, like)) return cap_fail(c, "the GPU's video processor for AMF", AVERROR(ENOSYS));
    if (nv12) e->hw_frames_ctx = av_buffer_ref(r->nv12_pool);
    else if (AVBufferRef *hw = av_buffersink_get_hw_frames_ctx(r->sink)) e->hw_frames_ctx = av_buffer_ref(hw);
    e->sample_aspect_ratio = AVRational{1, 1};
    e->time_base = AVRational{1, fps};
    e->framerate = AVRational{fps, 1};
    cap_colours(e, like);
    if (nv12) { // as cap_nv12 makes them
        e->colorspace = AVCOL_SPC_BT709, e->color_primaries = AVCOL_PRI_BT709, e->color_trc = AVCOL_TRC_BT709;
        e->color_range = AVCOL_RANGE_MPEG;
    }
    if (global_header) e->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    AVDictionary *d = 0;
    for (i32 i = 0; opts && i < opts->n; i++) av_dict_set(&d, opts->o[i].k, opts->o[i].v, 0);
    int err = avcodec_open2(e, codec, &d);
    for (const AVDictionaryEntry *left = 0; err >= 0 && (left = av_dict_iterate(d, left));)
        log_line("recorder: %s took no option %s", name, left->key);
    av_dict_free(&d);
    return err < 0 ? cap_fail(c, name, err) : true;
}

// The writer: the queue's packets into the segments, in order, until the capture thread is done (cap_writer_end), then
// the last segment closed and listed. After a write that failed, and once a quit can't wait longer, the rest is
// dropped.
static DWORD WINAPI cap_writer(void *arg)
{
    CapRun *r = (CapRun *)arg;
    Capture *c = r->cap;
    CapQueue &q = c->q;
    t_media_lines = cap_line; // a full drive is told from FFmpeg's lines too (rec_out_of_space)
    t_media_lines_ctx = c;
    i64 lost_to = 0;
    for (;;) {
        AcquireSRWLockExclusive(&q.lock);
        while (!q.n && !q.closing) SleepConditionVariableSRW(&q.data, &q.lock, INFINITE, 0);
        bool done = !q.n;
        CapItem it = done ? CapItem{} : q.items[q.head];
        u64 t0 = GetTickCount64();
        q.since = (i64)t0;
        ReleaseSRWLockExclusive(&q.lock);
        if (done) break;
        int e = 0;
        if (q.failed) {
        } else if (q.drop_at && t0 >= (u64)q.drop_at) {
            if (it.pkt) lost_to = it.end_us;
        } else if (it.par) {
            e = avcodec_parameters_copy(r->st->codecpar, it.par);
        } else {
            bool key = (it.pkt->flags & AV_PKT_FLAG_KEY) != 0;
            if (g_cap_drive_test) e = g_cap_drive_test(it.end_us);
            if (e >= 0) e = av_interleaved_write_frame(r->oc, it.pkt);
            if (e >= 0) {
                if (key) c->segment_tick = (i64)GetTickCount64();
                c->out_us = it.end_us;
            }
            LONG ms = (LONG)(GetTickCount64() - t0);
            if (ms > q.write_ms) q.write_ms = ms;
        }
        if (e < 0) {
            q.failed = true; // before the error, which the capture thread otherwise clears as it rebuilds (cap_run)
            cap_fail(c, "writing", e);
        }
        AcquireSRWLockExclusive(&q.lock);
        q.bytes -= it.bytes;
        q.head = (q.head + 1) % CAP_QUEUE;
        if (!--q.n) q.since = 0;
        ReleaseSRWLockExclusive(&q.lock);
        WakeConditionVariable(&q.space);
        av_packet_free(&it.pkt);
        avcodec_parameters_free(&it.par);
    }
    if (lost_to > c->out_us)
        log_line("recorder: the buffer's drive was too slow for the quit: the last %.1f s of video are lost",
                 (lost_to - c->out_us) / 1e6);
    r->end = av_write_trailer(r->oc);
    if (r->end < 0) {
        q.failed = true;
        cap_fail(c, "closing the segment", r->end);
    }
    q.since = 0;
    t_media_lines = 0;
    return 0;
}

// Queues `it` for the writer, which owns it from here, waiting while there's no room. False once a write has failed.
static bool cap_queue(Capture *c, CapRun *r, CapItem it)
{
    CapQueue &q = c->q;
    it.bytes = it.pkt ? it.pkt->size : 0;
    auto full = [&]() { return q.n >= g_cap_queue_max || (q.n && q.bytes + it.bytes > CAP_QUEUE_BYTES); };
    AcquireSRWLockExclusive(&q.lock);
    if (!q.failed && full()) {
        bool first = !q.losing;
        q.waiting = q.losing = true;
        ReleaseSRWLockExclusive(&q.lock);
        i64 t0 = now_us();
        if (first)
            log_line("recorder: the buffer's drive is slow: %.1f s of video wait to be written, and frames are lost "
                     "until it catches up", cap_queued_secs(c));
        AcquireSRWLockExclusive(&q.lock);
        while (!q.failed && full()) SleepConditionVariableSRW(&q.space, &q.lock, INFINITE, 0);
        r->full_us += now_us() - t0;
        q.waiting = false;
        q.full_at = GetTickCount64();
    }
    bool ok = !q.failed;
    if (ok) {
        it.tick = GetTickCount64();
        q.items[(q.head + q.n) % CAP_QUEUE] = it;
        q.n++;
        q.bytes += it.bytes;
        if (q.n > q.most) q.most = q.n;
    }
    ReleaseSRWLockExclusive(&q.lock);
    if (ok) {
        WakeConditionVariable(&q.data);
    } else {
        av_packet_free(&it.pkt);
        avcodec_parameters_free(&it.par);
    }
    return ok;
}

// Waits until the writer has written what is queued and closed the last segment: the trailer's error, 0 for none.
static int cap_writer_end(Capture *c, CapRun *r)
{
    if (!r->writer) return av_write_trailer(r->oc); // it couldn't start
    AcquireSRWLockExclusive(&c->q.lock);
    c->q.closing = true;
    ReleaseSRWLockExclusive(&c->q.lock);
    WakeConditionVariable(&c->q.data);
    WaitForSingleObject(r->writer, INFINITE);
    CloseHandle(r->writer);
    r->writer = 0;
    return r->end;
}

// The encoder's packets so far, to the writer.
static bool cap_write(Capture *c, CapRun *r)
{
    for (;;) {
        int e = avcodec_receive_packet(r->enc, r->pkt);
        if (e == AVERROR(EAGAIN) || e == AVERROR_EOF) return true;
        if (e < 0) return cap_fail(c, "encoding", e);
        CapItem it = {};
        it.end_us = av_rescale_q(r->pkt->pts + (r->pkt->duration > 0 ? r->pkt->duration : 1), r->enc->time_base,
                                 AV_TIME_BASE_Q);
        av_packet_rescale_ts(r->pkt, r->enc->time_base, r->st->time_base);
        r->pkt->stream_index = 0;
        it.pkt = av_packet_alloc();
        if (!it.pkt) return cap_fail(c, "writing", AVERROR(ENOMEM));
        av_packet_move_ref(it.pkt, r->pkt);
        if (!cap_queue(c, r, it)) return false;
    }
}

static bool cap_encode(Capture *c, CapRun *r, AVFrame *f)
{
    AVFrame *g = cap_nv12(r, f);
    if (f && !g) return cap_fail(c, "turning the frame into NV12", AVERROR_EXTERNAL);
    int e = avcodec_send_frame(r->enc, g);
    if (e < 0) return cap_fail(c, "encoding", e);
    c->frame_tick = (i64)GetTickCount64();
    return cap_write(c, r);
}

// The run's anchor: the shared clock's time of frame 0, which lines the video up with the audio, and its frame
// rate, which the timeline snaps to.
static i64 cap_anchor(const Path &run_dir, i32 fps)
{
    char text[32];
    i64 at = now_us();
    snprintf(text, sizeof text, "%lld %d", at, fps);
    if (!write_whole_file(path_join(run_dir, L"anchor.txt").s, text))
        log_line("recorder: couldn't write the video anchor (%d)", (int)GetLastError());
    return at;
}

static bool cap_open_file(Capture *c, CapRun *r)
{
    char pattern[MAX_PATH * 3], list[MAX_PATH * 3];
    wide_to_utf8(path_join(c->run_dir, L"v_%05d.mkv").s, pattern, sizeof pattern);
    wide_to_utf8(path_join(c->run_dir, L"list.csv").s, list, sizeof list);
    int e = avformat_alloc_output_context2(&r->oc, 0, "segment", pattern);
    if (e < 0) return cap_fail(c, "the segments", e);
    r->st = avformat_new_stream(r->oc, 0);
    if (!r->st) return cap_fail(c, "the segments", AVERROR(ENOMEM));
    e = avcodec_parameters_from_context(r->st->codecpar, r->enc);
    if (e < 0) return cap_fail(c, "the segments", e);
    r->st->time_base = r->enc->time_base;
    e = seg_write_header(r->oc, SEGMENT_SECS, list, false);
    if (e < 0) return cap_fail(c, "the segments", e);
    r->header = true;
    r->cap = c;
    r->writer = CreateThread(0, 1 << 20, cap_writer, r, 0, 0);
    return r->writer ? true : cap_fail(c, "the segments' thread", AVERROR(ENOMEM));
}

// A GPU frame from another pool than the encoder's (a capture built again in place, or an encoder opened again),
// copied into the encoder's own frames: the encoders take only textures from the pool they were opened with.
static bool cap_own(Capture *c, CapRun *r, AVFrame *f)
{
    if (r->nv12_pool) return true; // the encoder gets cap_nv12's copy of it, made from any frame
    AVHWFramesContext *src = (AVHWFramesContext *)f->hw_frames_ctx->data;
    if (src->format != AV_PIX_FMT_D3D11) return cap_fail(c, "the renewed capture's frames", AVERROR(ENOSYS));
    if (!r->own && !(r->own = av_frame_alloc())) return cap_fail(c, "copying the frame", AVERROR(ENOMEM));
    AVFrame *own = r->own;
    int e = av_hwframe_get_buffer(r->enc->hw_frames_ctx, own, 0);
    if (e >= 0) {
        AVD3D11VADeviceContext *hw = (AVD3D11VADeviceContext *)src->device_ctx->hwctx;
        D3D11_BOX box = {0, 0, 0, (UINT)f->width, (UINT)f->height, 1};
        hw->lock(hw->lock_ctx);
        hw->device_context->CopySubresourceRegion((ID3D11Resource *)own->data[0], (UINT)(intptr_t)own->data[1], 0, 0, 0,
                                                  (ID3D11Resource *)f->data[0], (UINT)(intptr_t)f->data[1], &box);
        hw->unlock(hw->lock_ctx);
        e = av_frame_copy_props(own, f);
    }
    if (e < 0) {
        av_frame_unref(own);
        return cap_fail(c, "copying the frame", e);
    }
    av_frame_unref(f);
    av_frame_move_ref(f, own);
    return true;
}

// `graph` with the monitor handle `hmon` in place of the one it names (gfxcapture=hmonitor=...).
static void graph_set_monitor(char *graph, size_t size, u64 hmon)
{
    const char *key = "gfxcapture=hmonitor=";
    if (strncmp(graph, key, strlen(key))) return;
    const char *rest = graph + strlen(key);
    while (*rest >= '0' && *rest <= '9') rest++;
    char out[512];
    snprintf(out, sizeof out, "%s%llu%s", key, (unsigned long long)hmon, rest);
    if (strlen(out) < size) strcpy(graph, out);
}

// The capture built again from `graph` on the same device, its first frame in r->frame. The encoder and the segments
// go on, so the new frames must be the same size and kind. With cap_nv12 they must be the same size and on the GPU:
// the encoder keeps its NV12 pool, and the video processor is opened again when their texture format changed (HDR
// turned on or off).
static bool cap_renew(Capture *c, CapRun *r, const char *graph)
{
    avfilter_graph_free(&r->graph);
    r->sink = 0;
    if (!cap_graph(c, r, graph, cap_on_gpu(c->spec)) || !cap_pull(c, r)) return false;
    if (r->nv12_pool) {
        const AVFrame *f = r->frame;
        if (f->width != r->enc->width || f->height != r->enc->height || f->format != AV_PIX_FMT_D3D11 ||
            !f->hw_frames_ctx)
            return cap_fail(c, "the renewed capture", AVERROR(EINVAL));
        D3D11_TEXTURE2D_DESC td;
        ((ID3D11Texture2D *)f->data[0])->GetDesc(&td);
        if (td.Format != r->nv12_in && !cap_nv12_scaler(r, f))
            return cap_fail(c, "the renewed capture's video processor", AVERROR(ENOSYS));
        return true;
    }
    AVBufferRef *hw = av_buffersink_get_hw_frames_ctx(r->sink);
    AVPixelFormat sw = hw ? ((AVHWFramesContext *)hw->data)->sw_format : AV_PIX_FMT_NONE;
    AVPixelFormat enc_sw = r->enc->hw_frames_ctx ? ((AVHWFramesContext *)r->enc->hw_frames_ctx->data)->sw_format : AV_PIX_FMT_NONE;
    if (av_buffersink_get_w(r->sink) != r->enc->width || av_buffersink_get_h(r->sink) != r->enc->height ||
        av_buffersink_get_format(r->sink) != r->enc->pix_fmt || sw != enc_sw)
        return cap_fail(c, "the renewed capture", AVERROR(EINVAL));
    return true;
}

// Once a minute, the encoders' load: each one's time per frame (on this thread), the GPU encoder's busy share
// (NVIDIA's), and the capture's frames the frame rate had no room for; and the drive's, its longest write and the most
// packets that waited for it.
static void cap_report(Capture *c, CapRun *r)
{
    u64 now = GetTickCount64();
    if (!r->report_tick) r->report_tick = now;
    if (now - r->report_tick < 60000) return;
    i32 load = gpu_encoder_load();
    char gpu[32] = "";
    if (load >= 0) snprintf(gpu, sizeof gpu, ", GPU encoder %d%% busy", load);
    log_line("recorder: the last minute: master %lld frames, %.2f ms each, %lld dropped, %lld late, longest "
             "write %ld ms, %ld waiting at most%s", r->enc_frames, r->enc_frames ? r->enc_ms / r->enc_frames : 0.0,
             c->drops - r->report_drops, c->late - r->report_late, InterlockedExchange(&c->q.write_ms, 0),
             InterlockedExchange(&c->q.most, 0), gpu);
    r->report_tick = now;
    r->report_drops = c->drops;
    r->report_late = c->late;
    r->enc_ms = 0;
    r->enc_frames = 0;
}

// Frame `f` into slot `slot`. A change's encoder (r->swap) takes over at the first slot of a segment, a keyframe
// either way: what the old encoder holds goes into the segment ending there, and the segment muxer makes the next
// segment's file with the new encoder's header (it copies the stream's parameters into each file it starts, and they go
// through the queue, so they're changed after the old encoder's last packet). A frame from another pool than the
// encoder's is copied into the encoder's own first.
static bool cap_put(Capture *c, CapRun *r, AVFrame *f, i64 slot)
{
    if (r->swap && slot % ((i64)c->spec.fps * SEGMENT_SECS) == 0) {
        if (!cap_encode(c, r, 0)) return false;
        avcodec_free_context(&r->enc);
        if (!cap_encoder(c, r, c->next.encoder, &c->next.opts, c->next.fps, true, f)) return false;
        CapItem it = {};
        it.end_us = slot * 1000000 / c->spec.fps;
        it.par = avcodec_parameters_alloc();
        int e = it.par ? avcodec_parameters_from_context(it.par, r->enc) : AVERROR(ENOMEM);
        if (e < 0) {
            avcodec_parameters_free(&it.par);
            return cap_fail(c, "the segments", e);
        }
        if (!cap_queue(c, r, it)) return false;
        c->spec = c->next;
        r->swap = false;
        InterlockedExchange(&c->change, 0);
    }
    if (f->hw_frames_ctx && r->enc->hw_frames_ctx && f->hw_frames_ctx->data != r->enc->hw_frames_ctx->data &&
        !cap_own(c, r, f))
        return false;
    f->pts = slot;
    i64 t0 = qpc_100ns();
    if (!cap_encode(c, r, f)) return false;
    r->enc_ms += (qpc_100ns() - t0) / 1e4;
    r->enc_frames++;
    cap_report(c, r);
    return true;
}

// Captures until asked to stop or something fails. Frames go out at a steady frame rate: a gap since the last frame
// is filled with repeats of it, and a frame that comes before its slot is dropped. Asked to (renew, or a change of
// capture), it builds the capture again in place: the run goes on, and the new capture's frames are placed by the
// shared clock.
static bool cap_run(Capture *c, CapRun *r)
{
    CapSpec &s = c->spec;
    if (!cap_graph(c, r, s.graph, cap_on_gpu(s))) return false;
    if (!cap_pull(c, r)) return false;
    if (c->stop) return true; // a frame that came after the stop was asked for isn't written: nor is the run
    r->anchor_us = c->anchor_us = cap_anchor(c->run_dir, s.fps);
    SetEvent(g_rec.wake); // the recorder's loop tells main the first frame at once (REC_FRAME0)
    if (!cap_encoder(c, r, s.encoder, &s.opts, s.fps, true, r->frame) || !cap_open_file(c, r)) return false;
    i64 break_at = test_gpu_encoder_breaks(s.encoder) ? s.fps : -1; // REKODR_TEST_GPU's "<encoder>-run"
    AVRational tb = av_buffersink_get_time_base(r->sink), rate = {1, s.fps};
    i64 first = r->frame->pts, base = 0, last_slot = -1;
    i64 got_us = 0, pull_us = 0; // when this frame came, and when the thread went for the next one (0: rebuilt)
    for (;;) {
        InterlockedIncrement64(&c->pulled);
        // The thread's work on the frame before: its own encode, not the repeats written ahead of it
        i64 busy_us = got_us && pull_us > got_us ? pull_us - got_us : 0;
        got_us = now_us();
        pull_us = 0;
        livepic_put(r->frame); // the Timeline's live picture, while it asks
        i64 slot = base + av_rescale_q_rnd(r->frame->pts - first, tb, rate, AV_ROUND_NEAR_INF);
        if (slot <= last_slot) {
            c->drops++;
        } else {
            if (slot - last_slot > 1 && r->last->buf[0]) {
                i64 gap = slot - last_slot - 1, busy = busy_us * s.fps / 1000000;
                c->late += busy < gap ? busy : gap;
            }
            i64 full_us = r->full_us;
            for (i64 at = last_slot + 1; at < slot && r->last->buf[0]; at++) {
                if (!cap_put(c, r, r->last, at)) return false;
                c->frames++;
                c->dups++;
            }
            // The repeats' own encoding isn't the next frame's wait, but waiting for a slow drive is
            got_us = now_us() - (r->full_us - full_us);
            r->frame->duration = 1;
            if (!cap_put(c, r, r->frame, slot)) return false;
            av_frame_unref(r->last);
            if (av_frame_ref(r->last, r->frame) < 0) return cap_fail(c, "the capture", AVERROR(ENOMEM));
            c->frames++;
            last_slot = slot;
            if (break_at >= 0 && c->frames >= break_at) return cap_fail(c, "encoding", AVERROR_EXTERNAL);
        }
        av_frame_unref(r->frame);
        if (c->stop) return true;
        const char *graph = c->renew ? s.graph : 0;
        bool taken = false; // a change with nothing left for the next segment
        if (c->change == 1 && !r->swap) {
            r->swap = memcmp(&c->next.opts, &s.opts, sizeof s.opts) != 0;
            if (strcmp(c->next.graph, s.graph)) graph = c->next.graph;
            taken = !r->swap;
        }
        // A capture built again: its frames are placed by the shared clock from here
        auto rebuilt = [&]() {
            tb = av_buffersink_get_time_base(r->sink);
            first = r->frame->pts;
            base = av_rescale(now_us() - r->anchor_us, s.fps, 1000000);
            if (base <= last_slot) base = last_slot + 1;
        };
        if (graph) {
            if (!cap_renew(c, r, graph)) {
                // The run ends here, and the recorder starts a new one
                if (c->renew) InterlockedExchange(&c->renew, 2);
                if (c->change) InterlockedExchange(&c->change, 2);
                return true;
            }
            if (graph != s.graph) memcpy(s.graph, graph, sizeof s.graph);
            rebuilt();
            if (c->renew) {
                InterlockedIncrement64(&c->renewals);
                InterlockedExchange(&c->renew, 0);
            }
        }
        if (taken) {
            s = c->next;
            InterlockedExchange(&c->change, 0);
        }
        if (graph) continue;
        pull_us = now_us();
        if (cap_pull(c, r)) {
            if (c->stop) return true; // (as above): a stop's nudge, or the screen after a pause
            continue;
        }
        // A capture that isn't a window's ends only when Windows closes its monitor's capture item, which it does
        // when it resets that monitor's output (the monitor waking up, say), often giving it a new handle. It's built
        // again in place on the monitor as it is now (up to 3 s for it to come back), as a renewal is, and the run
        // goes on; one that can't be (the monitor is gone, or its picture is another size now) ends the run, and the
        // recorder starts a new one at once.
        if (!r->closed || !strncmp(s.graph, "gfxcapture=hwnd=", 16) || c->stop) return false;
        r->closed = false;
        AcquireSRWLockExclusive(&c->lock);
        if (!c->q.failed) c->error[0] = 0;
        ReleaseSRWLockExclusive(&c->lock);
        char graph_now[sizeof s.graph];
        memcpy(graph_now, s.graph, sizeof graph_now);
        if (c->output_idx >= 0) {
            i32 mw, mh, hz;
            u64 hmon = 0;
            for (i32 i = 0; i < 12 && !c->stop && !monitor_mode(c->output_idx, &mw, &mh, &hz, &hmon); i++) Sleep(250);
            if (hmon && hmon != (u64)c->hmonitor) graph_set_monitor(graph_now, sizeof graph_now, hmon);
            if (hmon) InterlockedExchange64(&c->hmonitor, (i64)hmon);
        }
        log_line(strcmp(graph_now, s.graph) ? "the monitor's capture closed: building it again in place (the monitor has a new handle)"
                                            : "the monitor's capture closed: building it again in place");
        if (c->stop) return true;
        if (!cap_renew(c, r, graph_now)) {
            InterlockedExchange(&c->renew, 2);
            return true;
        }
        memcpy(s.graph, graph_now, sizeof s.graph);
        rebuilt();
        InterlockedIncrement64(&c->renewals);
    }
}

// The first and last whole video frame's times (seconds, as the run counts them) in a segment that was cut off
// mid-write: its packets are read until the file stops making sense, and the last one read is left out, as it may
// be cut short. False if there are fewer than two.
static bool cap_seg_span(const Path &file, f64 *first, f64 *last)
{
    char p8[MAX_PATH * 3];
    wide_to_utf8(file.s, p8, sizeof p8);
    AVFormatContext *f = 0;
    if (avformat_open_input(&f, p8, 0, 0) < 0) return false;
    i32 vs = av_find_best_stream(f, AVMEDIA_TYPE_VIDEO, -1, -1, 0, 0);
    AVPacket *k = av_packet_alloc();
    f64 lo = 1e300, hi = -1e300, prev = -1e300, tb = vs >= 0 ? av_q2d(f->streams[vs]->time_base) : 0;
    i32 n = 0;
    while (vs >= 0 && k && av_read_frame(f, k) >= 0) {
        if (k->stream_index == vs && k->pts != AV_NOPTS_VALUE) {
            f64 t = k->pts * tb;
            if (n) hi = ImMax(hi, prev); // the one before this: whole
            lo = ImMin(lo, t);
            prev = t;
            n++;
        }
        av_packet_unref(k);
    }
    av_packet_free(&k);
    avformat_close_input(&f);
    *first = lo, *last = hi;
    return n >= 2 && hi >= lo;
}

// A recorder that was killed leaves its run's last segment unlisted: the segment muxer lists one only when it ends.
// What's whole in it (most of it: clusters are flushed every second) is listed, from the listed segment's end to
// its last whole frame's end, so saves and the Timeline have the seconds before the crash. The newest run other
// than `new_run` is looked at, once a recorder: its own runs end with their trailers, which list the last segment.
// A list.csv that can't be read is left alone: written again with the one line, it would lose all the others.
static void cap_list_dead_tail(const Path &video_dir, const wchar_t *new_run)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(video_dir, L"*").s, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    wchar_t newest[64] = {};
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        if (!wcscmp(fd.cFileName, new_run) || wcslen(fd.cFileName) >= COUNT(newest)) continue;
        if (wcscmp(fd.cFileName, newest) > 0) wcscpy_s(newest, fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (!newest[0]) return;
    Path run_dir = path_join(video_dir, newest);
    i32 fps = 0;
    if (!run_anchor(run_dir, &fps) || fps <= 0) return;
    Path list = path_join(run_dir, L"list.csv");
    DWORD err = 0;
    char *text = read_file(list.s, 0, &err);
    if (err) {
        log_line("recorder: %ls\\list.csv can't be read (%lu): what a crash left unlisted stays so", newest, err);
        return;
    }
    ListLine last = {};
    bool listed = text && list_tail(text, &last);
    free(text);
    u32 num = listed ? last.num + 1 : 0;
    wchar_t name[32];
    swprintf(name, COUNT(name), L"v_%05u.mkv", num);
    Path seg = path_join(run_dir, name);
    if (!path_is_file(seg.s)) return; // a new recorder: the one that wrote it is gone
    f64 first, end;
    char n8[64];
    wide_to_utf8(name, n8, sizeof n8);
    if (!cap_seg_span(seg, &first, &end)) {
        log_line("recorder: %ls\\%s, left unlisted by a crash, has no whole frames", newest, n8);
        return;
    }
    end += 1.0 / fps;
    f64 start = listed ? last.end : first;
    if (listed && fabs(first - last.end) > 0.5) { // not where the run left off: left alone
        log_line("recorder: %ls\\%s, left unlisted by a crash, starts at %.3f s, not at %.3f s", newest, n8, first,
                 last.end);
        return;
    }
    if (end - start < 0.05) return;
    text = read_file(list.s, 0, &err);
    if (err) return;
    size_t had = text ? strlen(text) : 0;
    char *out = (char *)malloc(had + 128);
    if (out) {
        memcpy(out, text ? text : "", had);
        if (had && out[had - 1] != '\n') out[had++] = '\n';
        snprintf(out + had, 128, "%s,%.6f,%.6f\n", n8, start, end);
        Path tmp = path_join(run_dir, L"list.csv.tmp");
        if (write_whole_file(tmp.s, out) && replace_file(tmp.s, list.s))
            log_line("recorder: %ls\\%s, left unlisted by a crash, listed: %.3f to %.3f s", newest, n8, start, end);
        else
            DeleteFileW(tmp.s);
    }
    free(out);
    free(text);
}

// A stop just after a keyframe leaves a last segment of one frame, listed with the same start and end. It's
// unlisted and deleted: the segment before it ends the run. True when it was the run's only segment: the run is
// nothing but that frame.
static bool cap_drop_one_frame_tail(const Path &run_dir)
{
    Path list = path_join(run_dir, L"list.csv");
    char *text = read_file(list.s, 0);
    if (!text) return false;
    size_t n = strlen(text);
    while (n && (text[n - 1] == '\n' || text[n - 1] == '\r')) n--;
    size_t at = n;
    while (at && text[at - 1] != '\n') at--;
    text[n] = 0;
    ListLine last;
    bool one_frame = list_line(text + at, &last) && last.end - last.start < 0.001;
    bool only = false;
    if (!at && one_frame) {
        only = true;
    } else if (at && one_frame) {
        text[at] = 0;
        Path tmp = path_join(run_dir, L"list.csv.tmp");
        HANDLE f = CreateFileW(tmp.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
        DWORD written = 0;
        bool ok = f != INVALID_HANDLE_VALUE && WriteFile(f, text, (DWORD)at, &written, 0) && written == at;
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        if (ok && replace_file(tmp.s, list.s)) {
            wchar_t wname[64];
            utf8_to_wide(last.name, wname, COUNT(wname));
            DeleteFileW(path_join(run_dir, wname).s);
            pv_delete(run_dir, atoi(last.name + 2));
        } else {
            DeleteFileW(tmp.s);
        }
    }
    free(text);
    return only;
}

// Deletes a run that holds no footage: its files, then its folder.
static void cap_remove_run(const Path &run_dir)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(run_dir, L"*").s, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(path_join(run_dir, fd.cFileName).s);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(run_dir.s);
}

static DWORD WINAPI capture_thread(void *arg)
{
    Capture *c = (Capture *)arg;
    media_init();
    t_media_lines = cap_line;
    t_media_lines_ctx = c;
    CapRun r = {};
    bool ok = cap_run(c, &r);
    if (r.header) {
        // What the encoder still holds, then the last segment closed and listed
        if (ok) ok = cap_encode(c, &r, 0);
        int e = cap_writer_end(c, &r);
        if (e < 0 || c->q.failed) ok = false;
        if (e >= 0 && cap_drop_one_frame_tail(c->run_dir)) cap_remove_run(c->run_dir);
    } else {
        cap_remove_run(c->run_dir); // stopped or failed before its first frame was written
    }
    cap_run_free(&r);
    t_media_lines = 0;
    c->code = ok ? 0 : 1;
    if (InterlockedExchange(&c->ended, 1) == 2) InterlockedDecrement(&g_cap_abandoned);
    capture_release(c);
    return 0;
}

// A capture of `spec` into `run_dir`, on a thread of its own. 0 if it couldn't start.
static Capture *capture_start(const CapSpec &spec, const Path &run_dir, i32 output_idx = -1, u64 hmonitor = 0)
{
    Capture *c = new Capture();
    c->spec = spec;
    c->run_dir = run_dir;
    c->output_idx = output_idx;
    c->hmonitor = (i64)hmonitor;
    c->refs = 2;
    c->thread = CreateThread(0, 1 << 20, capture_thread, c, CREATE_SUSPENDED, 0);
    if (!c->thread) {
        delete c;
        return 0;
    }
    ResumeThread(c->thread);
    return c;
}

// -1 while it runs, else 0 (ended when asked) or 1 (failed).
static i32 capture_code(const Capture *c)
{
    return InterlockedCompareExchange((volatile LONG *)&c->ended, 0, 0) ? c->code : -1;
}

// Whether the screen is locked (or another desktop, such as a UAC prompt's, has the input): no capture works then.
static bool screen_locked()
{
    HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!d) return true;
    wchar_t name[64] = L"";
    GetUserObjectInformationW(d, UOI_NAME, name, sizeof name, 0);
    CloseDesktop(d);
    return _wcsicmp(name, L"Default") != 0;
}

// The capture thread sees a request (stop, renew) after its next frame, and Windows Graphics Capture hands out a
// frame only when the screen changes: on a still screen it would wait forever. So while a request waits, a 1x1 fully
// transparent window that never takes focus or clicks hops between two pixels in a corner of the captured monitor
// (0 when the capture isn't a monitor's). It's shown and hidden in turn: a fully transparent window that only moves
// changes nothing Graphics Capture sees, and each showing gives it a frame.
struct Nudge {
    HWND        hop;
    MONITORINFO mi;
    i32         n;
};

static void nudge_open(Nudge *g, HMONITOR monitor)
{
    *g = {};
    g->mi.cbSize = sizeof g->mi;
    if (!monitor || !GetMonitorInfoW(monitor, &g->mi)) return;
    g->hop = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
                             L"STATIC", L"", WS_POPUP, g->mi.rcMonitor.right - 1, g->mi.rcMonitor.bottom - 1, 1, 1, 0, 0, 0, 0);
    if (g->hop) SetLayeredWindowAttributes(g->hop, 0, 0, LWA_ALPHA);
}

static void nudge_hop(Nudge *g)
{
    if (!g->hop) return;
    bool show = (g->n++ & 1) == 0;
    SetWindowPos(g->hop, HWND_TOPMOST, g->mi.rcMonitor.right - 1 - (show ? 0 : 1), g->mi.rcMonitor.bottom - 1, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE | (show ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    MSG msg;
    while (PeekMessageW(&msg, 0, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
}

static void nudge_close(Nudge *g)
{
    if (g->hop) DestroyWindow(g->hop);
    g->hop = 0;
}

static const u32 CAP_STOP_SLOW_MS = 60000; // the longest a stop waits for a drive that still takes video

// Asks the capture to finish its segment and end, waiting up to `patience` ms (a stalled capture gets only a
// second), nudging the screen of monitor `nudge`. One that still writes what waited for a slow drive gets up to a
// minute: the next capture would wait for the same drive. With `other_drive` the next one records into another folder,
// so it isn't waited for past `patience`. A quit can't wait that long either, so near the end of its patience the rest
// is dropped and the last segment closed. One that doesn't end is left to end by itself once a frame comes, or its
// drive does; while three are left like that, the recorder ends, and main starts a new one. Main is told at once that
// nothing is recorded any more.
static void capture_stop(Capture *c, HMONITOR nudge, bool quiet = false, u32 patience = 5000, bool other_drive = false)
{
    InterlockedExchange(&c->stop, 1);
    bool told = capture_code(c) < 0 && !rec_stopping();
    if (told) rec_post(REC_STOPPED, 1, "");
    Nudge g;
    nudge_open(&g, nudge);
    u64 asked = GetTickCount64();
    u64 until = asked + patience;
    bool quit = false;
    while (capture_code(c) < 0) {
        u64 now = GetTickCount64();
        if (!quit && rec_stopping()) {
            quit = true;
            until = now + patience;
            c->q.drop_at = (i64)(now + patience / 4 * 3);
        }
        bool writing = c->q.since && cap_drive(c) != CAP_DRIVE_STUCK;
        if (now >= until && (quit || other_drive || !writing || now - asked >= CAP_STOP_SLOW_MS)) break;
        if (now - asked < patience) nudge_hop(&g);
        rec_beat();
        WaitForSingleObject(c->thread, 100);
    }
    nudge_close(&g);
    if (told) rec_post(REC_STOPPED, 0, "");
    if (capture_code(c) >= 0) return;
    // Not ended: marked as left to itself (ended goes 0 -> 2), unless it ended just now
    if (InterlockedCompareExchange(&c->ended, 2, 0) != 0) return;
    LONG left = InterlockedIncrement(&g_cap_abandoned);
    f64 left_secs = cap_queued_secs(c);
    if (left_secs > 0)
        log_line("recorder: the %sbuffer's drive is %s: %.1f s of video %s", other_drive ? "old " : "",
                 cap_drive(c) == CAP_DRIVE_STUCK ? "stuck" : "slow", left_secs,
                 quit ? "are lost" : "are still to be written");
    else if (!quiet)
        log_line("recorder: the video capture didn't stop when asked; it ends once a frame comes");
    c->code = 1;
    if (left >= 3) {
        log_line("recorder: three video captures are stuck: restarting the recorder");
        log_flush();
        TerminateProcess(GetCurrentProcess(), 3);
    }
}

// Whether `pkt`, the test encode's frame from `enc`, decodes on the GPU behind `dev` as the scrub and players decode
// it (media_decoder): AV1 is offered only where it plays back on the GPU too.
static bool probe_gpu_decodes(AVBufferRef *dev, const AVCodecContext *enc, const AVPacket *pkt)
{
    const AVCodec *c = dev ? media_decoder(enc->codec_id, dev) : 0;
    AVCodecContext *dec = c ? avcodec_alloc_context3(c) : 0;
    AVCodecParameters *par = avcodec_parameters_alloc();
    AVFrame *fr = av_frame_alloc();
    bool ok = dec && par && fr && avcodec_parameters_from_context(par, enc) >= 0 &&
              avcodec_parameters_to_context(dec, par) >= 0;
    if (ok) {
        dec->hw_device_ctx = av_buffer_ref(dev);
        dec->get_format = media_hw_format;
        ok = avcodec_open2(dec, c, 0) >= 0 && avcodec_send_packet(dec, pkt) >= 0 && avcodec_send_packet(dec, 0) >= 0 &&
             avcodec_receive_frame(dec, fr) >= 0 && fr->format == AV_PIX_FMT_D3D11;
    }
    av_frame_free(&fr);
    avcodec_parameters_free(&par);
    avcodec_free_context(&dec);
    return ok;
}

// One frame, a small one by default, through the path a recording takes: uploaded to a D3D11 device (the captures'
// frames are BGRA textures there), mapped like capture_filter does, then encoded. So a second GPU that can't take the
// captured frames (an AMD iGPU next to an NVIDIA card) counts as missing. On the GPU Rekodr records with, or on DXGI
// adapter `adapter` (System info's look at each GPU).
static bool capture_probe(i32 vendor, const char *codec, i32 adapter, i32 w, i32 h)
{
    Capture c = {};
    media_init();
    t_media_lines = cap_line; // its errors say nothing while looking: they're not logged
    t_media_lines_ctx = &c;
    char graph[256];
    if (vendor == VENDOR_CPU) snprintf(graph, sizeof graph, "color=s=%dx%d:r=30:d=0.1,format=yuv420p", w, h);
    else snprintf(graph, sizeof graph, "color=s=%dx%d:r=30:d=0.1,format=bgra,hwupload%s", w, h, capture_filter(vendor));
    CapRun r = {};
    char idx[12];
    snprintf(idx, sizeof idx, "%d", adapter);
    bool ok = (adapter < 0 || vendor == VENDOR_CPU ||
               av_hwdevice_ctx_create(&r.device, AV_HWDEVICE_TYPE_D3D11VA, idx, 0, 0) >= 0) &&
              cap_graph(&c, &r, graph, vendor != VENDOR_CPU) && cap_pull(&c, &r) &&
              cap_encoder(&c, &r, encoder_name(vendor, codec), 0, 30, false, r.frame);
    if (ok) {
        r.frame->pts = 0;
        AVFrame *f = cap_nv12(&r, r.frame);
        ok = f && avcodec_send_frame(r.enc, f) >= 0 && avcodec_send_frame(r.enc, 0) >= 0 &&
             avcodec_receive_packet(r.enc, r.pkt) >= 0;
    }
    if (ok && !strcmp(codec, "av1")) ok = probe_gpu_decodes(r.device, r.enc, r.pkt);
    cap_run_free(&r);
    t_media_lines = 0;
    return ok;
}

// What ended the capture, in one line: the step that failed and why ("encoding: Generic error in an external
// library"), else the newest of FFmpeg's error lines, one whose message starts with "Error" first, else one naming an
// error anywhere. 0 when there is none.
static const char *rec_error(const Capture &r)
{
    if (r.error[0]) return r.error;
    i32 from = r.recent_n > REC_RECENT ? r.recent_n - REC_RECENT : 0;
    for (i32 pass = 0; pass < 2; pass++)
        for (i32 i = r.recent_n - 1; i >= from; i--) {
            const char *line = r.recent[i % REC_RECENT], *msg = line;
            if (line[0] == '[' && strstr(line, "] ")) msg = strstr(line, "] ") + 2;
            if (pass == 0 ? starts_with(msg, "Error") : (strstr(line, "error") || strstr(line, "Error")) != 0) return line;
        }
    return 0;
}

static const char *rec_why(const Capture &r)
{
    const char *e = rec_error(r);
    return e ? e : "no error from FFmpeg";
}

// The buffer's drive is full: under REC_FULL_BYTES free stops recording, and it starts again at REC_ROOM_BYTES.
static const i64 REC_FULL_BYTES = 64ll << 20, REC_ROOM_BYTES = 256ll << 20;

// Free bytes on the drive `dir` is on, -1 when that can't be read
static i64 rec_free_bytes(const Path &dir)
{
    ULARGE_INTEGER f = {};
    return GetDiskFreeSpaceExW(dir.s, &f, 0, 0) ? (i64)f.QuadPart : -1;
}

// Whether the capture ended for want of space: FFmpeg's or Windows' words for it in its error lines
static bool rec_out_of_space(const Capture &r)
{
    auto full = [](const char *t) { return strstr(t, "No space left") || strstr(t, "not enough space"); };
    if (full(r.error)) return true;
    i32 from = r.recent_n > REC_RECENT ? r.recent_n - REC_RECENT : 0;
    for (i32 i = from; i < r.recent_n; i++)
        if (full(r.recent[i % REC_RECENT])) return true;
    return false;
}

// What the recorder says while the buffer's drive is full: "Disk full: recording stopped, free space on D:"
static void rec_full_text(const Path &dir, char *out, i32 cap)
{
    wchar_t vol[MAX_PATH];
    if (!GetVolumePathNameW(dir.s, vol, MAX_PATH)) wcscpy_s(vol, dir.s);
    size_t n = wcslen(vol);
    if (n == 3 && vol[1] == L':') vol[2] = 0; // a drive's root as "D:"
    else if (n > 1 && vol[n - 1] == L'\\') vol[n - 1] = 0;
    char v8[MAX_PATH * 3];
    wide_to_utf8(vol, v8, sizeof v8);
    snprintf(out, cap, "Disk full: recording stopped, free space on %s", v8);
}

// Writes the capture's last error lines from FFmpeg to the log. Once per kind of failure: a capture failing the same
// way every few seconds logs its lines once. Call it after the capture ended.
static void rec_log_recent(const Capture &r, u64 *logged)
{
    // The same failure, told apart from another: its lines without the addresses FFmpeg prints ("[h264_amf @ 0000...]")
    u64 h = 1469598103934665603ull;
    i32 from = r.recent_n > REC_RECENT ? r.recent_n - REC_RECENT : 0;
    for (i32 i = from; i < r.recent_n; i++) {
        bool addr = false;
        for (const char *c = r.recent[i % REC_RECENT]; *c; c++) {
            if (c[0] == '@' && c[1] == ' ') addr = true;
            else if (*c == ']') addr = false;
            if (!addr) h = (h ^ (u8)*c) * 1099511628211ull;
        }
    }
    if (!r.recent_n || h == *logged) return;
    *logged = h;
    log_line("recorder: FFmpeg's last lines:");
    for (i32 i = from; i < r.recent_n; i++) log_line("  %s", r.recent[i % REC_RECENT]);
}

// The recorder's own look at the picture. Windows Graphics Capture hands out a frame for every change, so a
// picture that keeps changing while no new frame comes is a stuck capture, and one that doesn't change is a still
// picture (a paused game, a menu behind the Steam overlay, a desktop nobody uses) that the capture is right to send
// nothing for. In each second the capture sent no new frame the picture is read and hashed, and a hash that differs
// from the one before is a change: a monitor as a 64 x 36 copy of what DWM shows, through GDI (about 17 ms for a
// 1080p screen); a window by PrintWindow, which draws it even behind other windows. Neither has the mouse pointer.
// A second with new frames drops the last hash, so the first look after it starts the comparison afresh and the
// picture's change since the last look is never taken for one the capture missed. New frames are the ones the
// capture gave (Capture.pulled), not the ones encoded: a frame after a still stretch is encoded after the repeats
// filling the gap before it, and the picture already shows it all that time. A picture in motion with a working
// capture is never looked at.
struct ScreenWatch {
    i64 pulled;       // Capture.pulled at the last look
    u64 hash;
    u64 sample_tick;  // the last look, taken or not
    u64 fresh_tick;   // when new frames were last seen
    u64 change_tick;  // the last change seen
    i64 changes;      // changes seen since the capture started
    bool have;        // `hash` holds a sample
};

// A look begun at `tick`. One begun before the last new frames were seen may show the picture before them, and is
// left out: taken as the first look after them, the next look would show their change as one the capture missed.
static void screen_watch_push(ScreenWatch *w, u64 hash, u64 tick)
{
    if (tick < w->fresh_tick) return;
    if (w->have && hash != w->hash) {
        w->changes++;
        w->change_tick = tick;
    }
    w->hash = hash;
    w->have = true;
}

// Once a second, at `now`: true when the capture gave a frame since the last call (`pulled` is Capture.pulled), and
// then the next look starts afresh.
static bool screen_watch_new_frames(ScreenWatch *w, i64 pulled, u64 now)
{
    bool fresh = pulled != w->pulled;
    w->pulled = pulled;
    if (fresh) {
        w->have = false;
        w->fresh_tick = now;
    }
    return fresh;
}

// A window that is closed, hidden or minimised, or a desktop that can't be read (locked), gives no sample.
static bool screen_sample(HMONITOR mon, HWND hwnd, u64 *hash)
{
    if (is_test_copy()) return false; // a test copy never looks at the screen
    RECT r;
    if (hwnd) {
        if (!IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd) || !GetWindowRect(hwnd, &r)) return false;
    } else {
        MONITORINFO mi = {sizeof mi};
        if (!GetMonitorInfoW(mon, &mi)) return false;
        r = mi.rcMonitor;
    }
    i32 rw = r.right - r.left, rh = r.bottom - r.top;
    if (rw <= 0 || rh <= 0 || rw > 16384 || rh > 16384) return false;
    i32 W = hwnd ? rw : 64, H = hwnd ? rh : 36;
    HDC screen = GetDC(0);
    if (!screen) return false;
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = 0;
    HBITMAP bmp = mem ? CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, 0, 0) : 0;
    bool ok = false;
    if (bmp) {
        HGDIOBJ old = SelectObject(mem, bmp);
        if (hwnd) {
            ok = PrintWindow(hwnd, mem, PW_RENDERFULLCONTENT) != 0;
        } else {
            SetStretchBltMode(mem, HALFTONE);
            SetBrushOrgEx(mem, 0, 0, 0);
            ok = StretchBlt(mem, 0, 0, W, H, screen, r.left, r.top, rw, rh, SRCCOPY) != 0;
        }
        GdiFlush();
        if (ok) *hash = fnv64(bits, (size_t)W * H * 4);
        SelectObject(mem, old);
        DeleteObject(bmp);
    }
    if (mem) DeleteDC(mem);
    ReleaseDC(0, screen);
    return ok;
}

// ScreenWatch's looks run on a thread of their own: GDI can block for seconds (the compositor busy while a game
// starts, a hung window's PrintWindow), and the recorder thread must keep moving on. A look still running isn't asked
// for again; a finished one is handed over once, with what it looked at and when.
static struct {
    HANDLE        thread, ask;
    volatile LONG busy, done;
    HMONITOR      mon;
    HWND          hwnd;
    u64           hash, tick;
    bool          ok;
} g_look;

static DWORD WINAPI screen_look_thread(void *)
{
    for (;;) {
        WaitForSingleObject(g_look.ask, INFINITE);
        u64 h = 0, began = GetTickCount64();
        g_look.ok = screen_sample(g_look.mon, g_look.hwnd, &h);
        g_look.hash = h;
        g_look.tick = began;
        InterlockedExchange(&g_look.done, 1);
        InterlockedExchange(&g_look.busy, 0);
    }
}

// Asks for a look at `mon` or `hwnd` unless one is running. True with the hash of a finished look at the same monitor
// or window and when it began, once.
static bool screen_look(HMONITOR mon, HWND hwnd, u64 *hash, u64 *tick)
{
    bool got = false;
    if (InterlockedCompareExchange(&g_look.done, 0, 1) == 1)
        got = g_look.ok && g_look.mon == mon && g_look.hwnd == hwnd;
    if (got) {
        *hash = g_look.hash;
        *tick = g_look.tick;
    }
    if (!g_look.thread) {
        g_look.ask = CreateEventW(0, FALSE, FALSE, 0);
        g_look.thread = g_look.ask ? CreateThread(0, 0, screen_look_thread, 0, 0, 0) : 0;
        if (!g_look.thread) return got;
    }
    if (!InterlockedCompareExchange(&g_look.busy, 1, 0)) {
        g_look.mon = mon;
        g_look.hwnd = hwnd;
        SetEvent(g_look.ask);
    }
    return got;
}

// Desktop Duplication's count of the pictures Windows showed on output `output` of DXGI adapter `adapter` in about
// `ms`: what Windows Graphics Capture should have been handed as well. It sees a game that shows its frames past the
// compositor (fullscreen), which Graphics Capture and the GDI look at the monitor can miss. -1 when it can't be asked
// (a test copy, a locked screen, another program's fullscreen that takes the output).
static i32 dup_presents(i32 adapter, i32 output, u32 ms)
{
    if (is_test_copy()) return -1; // a test copy never looks at the screen
    IDXGIFactory1 *factory = 0;
    IDXGIAdapter1 *a = 0;
    IDXGIOutput *o = 0;
    IDXGIOutput1 *o1 = 0;
    ID3D11Device *dev = 0;
    IDXGIOutputDuplication *dup = 0;
    i32 n = -1;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory->EnumAdapters1((UINT)adapter, &a) == S_OK &&
        a->EnumOutputs((UINT)output, &o) == S_OK && SUCCEEDED(o->QueryInterface(IID_PPV_ARGS(&o1))) &&
        SUCCEEDED(D3D11CreateDevice(a, D3D_DRIVER_TYPE_UNKNOWN, 0, 0, 0, 0, D3D11_SDK_VERSION, &dev, 0, 0)) &&
        SUCCEEDED(o1->DuplicateOutput(dev, &dup))) {
        n = 0;
        for (u64 end = GetTickCount64() + ms; GetTickCount64() < end;) {
            DXGI_OUTDUPL_FRAME_INFO info = {};
            IDXGIResource *res = 0;
            HRESULT hr = dup->AcquireNextFrame(50, &info, &res);
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
            if (FAILED(hr)) {
                n = -1;
                break;
            }
            if (info.LastPresentTime.QuadPart) n += info.AccumulatedFrames ? (i32)info.AccumulatedFrames : 1;
            if (res) res->Release();
            dup->ReleaseFrame();
        }
    }
    if (dup) dup->Release();
    if (dev) dev->Release();
    if (o1) o1->Release();
    if (o) o->Release();
    if (a) a->Release();
    if (factory) factory->Release();
    return n;
}

// Before a game covering its monitor switches the capture to Desktop Duplication (dxgi_for_cover): whether Desktop
// Duplication can start on that output, asked of `probe` (dup_presents for no time: it only starts it) at `now`. One
// that can't counts as Desktop Duplication not starting once (`dxgi_fails`), and the next probe waits a minute
// (`probe_after`): it may only have been taken for a moment. Two such give up, and the capture stays Graphics
// Capture. Until then the switch waits. Nor is it asked while our own Desktop Duplication look runs (`look_busy`,
// dup_look): Windows refuses a second duplication of an output by the same program, which isn't a failure; the next
// look asks. True when the switch goes ahead.
static bool cover_probe(i32 capture, u64 hwnd, i32 *dxgi_fails, u64 *probe_after, u64 now, bool look_busy,
                        i32 (*probe)(i32, i32, u32), i32 adapter, i32 output)
{
    if (!dxgi_for_cover(capture, hwnd, true, *dxgi_fails) || now < *probe_after || look_busy) return false;
    if (probe(adapter, output, 0) >= 0) return true;
    ++*dxgi_fails;
    *probe_after = now + 60000;
    return false;
}

// Whether a run starting with a game covering the monitor (`covered`) records it as covered: as before when it
// covered the last run too (`was`) or the look that ended that run just probed Desktop Duplication (`probed`),
// else only when `starts` (the probe, cover_probe) says Desktop Duplication can start. Not covered, it records with
// Graphics Capture, and the once-a-second look tries the switch again later.
template <typename F> static bool cover_at_start(bool covered, bool was, bool probed, F starts)
{
    return covered && (was || probed || starts());
}

// dup_presents' looks run on a thread of their own, as ScreenWatch's do: one takes a second. A look still running
// isn't asked for again; a finished one is handed over once.
static struct {
    HANDLE        thread, ask;
    volatile LONG busy, done;
    i32           adapter, output, presents;
} g_dup;

static DWORD WINAPI dup_look_thread(void *)
{
    for (;;) {
        WaitForSingleObject(g_dup.ask, INFINITE);
        g_dup.presents = dup_presents(g_dup.adapter, g_dup.output, 1000);
        InterlockedExchange(&g_dup.done, 1);
        InterlockedExchange(&g_dup.busy, 0);
    }
}

// Asks for a Desktop Duplication look at an output unless one is running
static void dup_look(i32 adapter, i32 output)
{
    if (!g_dup.thread) {
        g_dup.ask = CreateEventW(0, FALSE, FALSE, 0);
        g_dup.thread = g_dup.ask ? CreateThread(0, 0, dup_look_thread, 0, 0, 0) : 0;
        if (!g_dup.thread) return;
    }
    if (!InterlockedCompareExchange(&g_dup.busy, 1, 0)) {
        InterlockedExchange(&g_dup.done, 0);
        g_dup.adapter = adapter;
        g_dup.output = output;
        SetEvent(g_dup.ask);
    }
}

// The count of a finished look at that output, once; -1 when none finished
static i32 dup_take(i32 adapter, i32 output)
{
    if (InterlockedCompareExchange(&g_dup.done, 0, 1) != 1) return -1;
    return g_dup.adapter == adapter && g_dup.output == output ? g_dup.presents : -1;
}

// Frozen, over one window of a game being played (`window_ms` long): the capture gave under one frame a second of
// its own (`frames` written, `dups` of them repeats) while ScreenWatch saw the picture change in 6 or more looks. A
// trickle of frames is a lost screen as much as none: an overlay or a notification still gets through. Or Desktop
// Duplication, asked as the window before trickled, counted 10 or more pictures shown in its second (`presents`, -1
// when none was taken) while this window got about that many frames of its own at most: a game shown past the
// compositor is composited again while Desktop Duplication looks, so the capture gets that second's frames and no
// more. A capture that got going again (the game resumed during the look) has hundreds, and isn't lost.
static bool cap_lost(i64 frames, i64 dups, u64 window_ms, i64 changes, i32 presents)
{
    if (presents >= 10 && frames - dups <= presents + 10) return true;
    return (frames - dups) * 1000 < (i64)window_ms && changes >= 6;
}

static void run_name(wchar_t *out, i32 cap)
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    swprintf(out, cap, L"%04d%02d%02d_%02d%02d%02d_%03d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
             t.wMilliseconds);
}

struct RecSnapshot {
    RecSettings s;
    u32         generation;
    bool        paused;
    LONG        hold;       // g_buffer_hold
    bool        detected;
    u8          works;
};

static void rec_snapshot(RecSnapshot *out)
{
    AcquireSRWLockShared(&g_rec.lock);
    out->s = g_rec.settings;
    out->generation = g_rec.generation;
    out->hold = InterlockedCompareExchange(&g_buffer_hold, 0, 0);
    out->paused = g_rec.paused || !keep_on() || out->hold;
    out->detected = g_rec.detected;
    out->works = g_rec.works[codec_index(g_rec.settings.codec.s)];
    ReleaseSRWLockShared(&g_rec.lock);
}

// Runs until Rekodr quits. Only changes of state are logged, so hours on the lock screen don't flood the log.
static DWORD WINAPI recorder_thread(void *)
{
    static RecSnapshot snap, now; // big (paths); static keeps them off the thread's stack
    static CapSpec spec, spec_now;
    bool healthy = true;
    char last_encoder[64] = "";
    u32 backoff = 2000;
    // A capture that ended while the screen was locked: none starts again until it is unlocked, as none can work,
    // or for 10 minutes, so a lock check that is wrong on some PC never stops video for good
    bool lock_wait = false;
    u64 lock_since = 0;
    // Automatic capture uses Windows Graphics Capture until it fails to start twice running, or freezes twice
    // within 2 minutes; then Desktop Duplication until the capture setting changes, or until Desktop Duplication
    // fails to start twice running too (some GPUs and VMs refuse it), which goes back to Graphics Capture.
    i32 wgc_fails = 0;
    i32 dxgi_fails = 0;
    u64 logged_fail = 0; // the last failure whose FFmpeg lines were logged (rec_log_recent)
    i32 last_capture = -1;
    u64 last_frozen = 0;
    // The GPU encoder failing again and again (rec_gpu_failed): this run records on the CPU until the encoder
    // setting changes. The next start tries the GPU again.
    i32 gpu_fails = 0;
    u8 failed = 0;         // encoders that kept failing this run (rec_gpu_failed), each skipped from then on
    Str64 failed_for = {}; // the encoder setting they failed under
    char forced_said[64] = ""; // the forced encoder whose giving way was last logged
    t_rec_beats = true;
    // A game's window covers the recorded monitor borderless (game_covering), as last looked: that window, and its game
    bool covered = false;
    HWND cover_hwnd = 0;
    Str64 cover_exe = {};
    auto covering = [&](const RecSettings &rs) {
        return rs.hwnd ? (HWND)0
                       : game_covering(rs.game_exe.s, rs.hmonitor, strcmp(rs.game_exe.s, cover_exe.s) ? 0 : cover_hwnd);
    };
    auto use_wgc = [&](const RecSettings &rs) {
        if (rs.test_source || rs.capture == CAPTURE_DXGI || !rs.hmonitor) return false;
        if (dxgi_for_cover(rs.capture, rs.hwnd, covered, dxgi_fails)) return false;
        return rs.hwnd || rs.capture == CAPTURE_WGC || wgc_fails < 2; // only it can record a window
    };
    // A game covering the monitor whose switch to Desktop Duplication is up next: whether Desktop Duplication can
    // start there (cover_probe), so a monitor where it can't keeps its Graphics Capture run. `cover_probed`: the run
    // that just ended asked already, and it could.
    bool cover_probed = false;
    u64 cover_probe_after = 0;
    auto cover_dxgi_starts = [&](const RecSettings &rs) {
        i32 fails_before = dxgi_fails;
        if (!rs.test_source && rs.hmonitor && wgc_fails < 2 &&
            !cover_probe(rs.capture, rs.hwnd, &dxgi_fails, &cover_probe_after, GetTickCount64(),
                         InterlockedCompareExchange(&g_dup.busy, 0, 0) != 0, dup_presents, rs.gpu > 0 ? rs.gpu - 1 : 0,
                         rs.dxgi_output)) {
            if (fails_before < 2 && dxgi_fails >= 2)
                log_line("recorder: %s covers its monitor borderless, but Desktop Duplication can't start there: "
                         "Graphics Capture goes on", cover_exe.s);
            return false;
        }
        return true;
    };
    // A window that couldn't be recorded (it didn't start, or froze): rec_window_plan
    u64 bad_hwnd = 0;
    // Capture memory (capmem_plan): the window already looked up, and the window being recorded and
    // since when, across renewals and restarts, until it counts as recorded
    static CapMem capmem;
    capmem_load(&capmem, capmem_file());
    char build[16];
    windows_build(build, sizeof build);
    u64 looked_up = 0, ok_hwnd = 0, ok_since = 0;
    bool window_waiting = false;
    // The game window of `rs` as it can be recorded now (rec_window_plan), its capture memory looked up the first time
    // it's seen. One recorded only while it's in front comes back in `front`, and `rs` records its monitor instead.
    auto window_plan = [&](RecSettings &rs, u64 *front) {
        if (!rs.hwnd) bad_hwnd = 0;
        if (rs.hwnd && rs.hwnd != looked_up && rs.capture == CAPTURE_AUTO && rs.game_exe.s[0] && !rec_test_window()) {
            looked_up = rs.hwnd;
            i32 cp;
            if (capmem_plan(&capmem, rs.game_exe.s, build, capmem_now(), &cp)) capmem_save(capmem, capmem_file());
            if (cp == CAPMEM_MONITOR) {
                bad_hwnd = rs.hwnd;
                log_line("recorder: %s's window couldn't be recorded before: recording its monitor while it's in front",
                         rs.game_exe.s);
            } else if (cp == CAPMEM_RETRY) {
                log_line("recorder: %s's window couldn't be recorded before: trying it again", rs.game_exe.s);
            }
        }
        i32 p = rec_window_plan(rs.hwnd, bad_hwnd);
        *front = p == WIN_FRONT ? rs.hwnd : 0;
        if (*front) rs.hwnd = 0;
        return p;
    };

    auto fail = [&](const char *msg) {
        if (!healthy) return;
        log_line("%s", msg);
        rec_post(REC_ERROR, 0, msg);
        healthy = false;
    };
    // The buffer's drive full: said once, whatever was wrong before, and nothing starts until there's room again
    bool full = false, tail_listed = false;
    auto told_full = [&](const Path &dir) {
        if (full) return;
        char msg[MAX_PATH * 3 + 64];
        rec_full_text(dir, msg, sizeof msg);
        log_line("recorder: %s (%lld MB free)", msg, (long long)(rec_free_bytes(dir) >> 20));
        rec_post(REC_ERROR, 0, msg);
        healthy = false;
        full = true;
    };

    while (!rec_stopping()) {
        rec_beat();
        rec_snapshot(&snap);
        if (snap.paused) {
            rec_hold_reached(snap.hold);
            rec_sleep(1000, true);
            continue;
        }
        if (lock_wait) {
            bool locked = screen_locked();
            if (locked && GetTickCount64() - lock_since < 600000) {
                rec_sleep(1000, true);
                continue;
            }
            if (!locked) log_line("recorder: screen unlocked: recording video again");
            lock_wait = false;
            backoff = 2000;
        }
        if (!snap.detected) {
            HANDLE h[2] = {g_rec.stop, g_rec.detect_done};
            WaitForMultipleObjects(2, h, FALSE, 1000);
            continue;
        }
        RecSettings s = snap.s;
        u64 front_only; // recording its monitor while it's in front
        i32 plan = window_plan(s, &front_only);
        if (plan == WIN_NONE) {
            if (!window_waiting) log_line("recorder: the game's window can't be recorded now: nothing is recorded "
                                          "until it can");
            window_waiting = true;
            rec_sleep(1000, true);
            continue;
        }
        window_waiting = false;
        if (rec_test_window() && !s.hwnd && !s.test_source) {
            rec_sleep(1000, true);
            continue;
        }
        if (!s.hwnd && !s.test_source) {
            // The monitor as it is now: one switched off or unplugged is gone, and its handle with it, until it
            // comes back (often with a new handle). Nothing is started for a monitor that isn't there.
            i32 mw, mh, hz;
            u64 hmon;
            if (!monitor_mode(s.output_idx, &mw, &mh, &hz, &hmon)) {
                fail("the monitor to record is off or unplugged: waiting for it");
                rec_sleep(2000, true);
                continue;
            }
            s.hmonitor = hmon;
        }
        if (failed && strcmp(failed_for.s, s.encoder.s)) {
            failed = 0;
            gpu_fails = 0;
        }
        // The test picture goes to the CPU, but under REKODR_TEST_GPU to the GPU's encoder, as the screen would
        // A monitor on another GPU is recorded with that GPU's encoders (tested there once)
        u8 works = s.gpu > 0 ? works_on_gpu(s.gpu - 1, s.codec.s) : snap.works;
        bool gave_way = false;
        i32 vendor = s.test_source && !test_gpu("") ? VENDOR_CPU : pick_vendor(s, works, failed, &gave_way);
        if (gave_way && vendor >= 0 && strcmp(forced_said, s.encoder.s)) {
            str_set(forced_said, s.encoder.s);
            char why[200];
            bool kept = (failed & (1 << vendor_parse(s.encoder.s))) != 0;
            snprintf(why, sizeof why, "the encoder set in Options (%s) %s; recording with %s", s.encoder.s,
                     kept ? "kept failing" : "failed its test encode",
                     encoder_name(vendor, s.codec.s));
            log_line("recorder: %s", why);
            rec_post(REC_CPU_FALLBACK, kept ? 1 + vendor : 0, why);
        } else if (!gave_way) {
            forced_said[0] = 0;
        }
        if (vendor < 0) {
            char msg[128];
            snprintf(msg, sizeof msg, "no working %s encoder found (see the encoders line in the log)", s.codec.s);
            fail(msg);
            rec_sleep(5000, true);
            continue;
        }
        const char *name = encoder_name(vendor, s.codec.s);
        if (strcmp(name, last_encoder)) {
            if (vendor == VENDOR_CPU)
                log_line("recorder: encoding with %s on the CPU (no working GPU encoder): this costs game "
                         "frames", name);
            else log_line("recorder: encoding with %s", name);
            str_set(last_encoder, name);
        }

        i64 room = rec_free_bytes(s.buffer_dir);
        if (room >= 0 && room < (full ? REC_ROOM_BYTES : REC_FULL_BYTES)) {
            told_full(s.buffer_dir);
            rec_sleep(5000, true);
            continue;
        }
        if (full) log_line("recorder: %lld MB free on the buffer's drive again: recording", (long long)(room >> 20));
        full = false;

        // A new run, and a new anchor for the shared clock, which stamps the run's anchor.txt
        clock_anchor();
        i64 run_zero = clock_zero_us();
        wchar_t run[64];
        run_name(run, COUNT(run));
        Path video_dir = path_join(s.buffer_dir, L"video");
        Path run_dir = path_join(video_dir, run);
        i32 made = SHCreateDirectoryExW(0, run_dir.s, 0);
        if (made != ERROR_SUCCESS && made != ERROR_ALREADY_EXISTS) {
            char msg[MAX_PATH * 3 + 64], dir8[MAX_PATH * 3];
            wide_to_utf8(run_dir.s, dir8, sizeof dir8);
            snprintf(msg, sizeof msg, "couldn't create %s (%d)", dir8, made);
            fail(msg);
            rec_sleep(backoff, true);
            continue;
        }

        if (s.capture != last_capture) {
            if (last_capture >= 0 && wgc_fails >= 2) rec_post(REC_CAPTURE_FALLBACK, 0, "");
            last_capture = s.capture;
            wgc_fails = 0;
            dxgi_fails = 0;
        }
        if (!tail_listed) { // once, at the recorder's first run: the run before it is the one a crash may have cut
            tail_listed = true;
            cap_list_dead_tail(video_dir, run);
        }
        bool was_covered = covered;
        bool wgc_before = use_wgc(s);
        cover_hwnd = covering(s);
        covered = cover_hwnd != 0;
        if (covered) cover_exe = s.game_exe;
        covered = cover_at_start(covered, was_covered, cover_probed, [&] { return cover_dxgi_starts(s); });
        cover_probed = false;
        if (covered != was_covered && use_wgc(s) != wgc_before) // said only when the capture changes with it
            log_line(covered ? "recorder: %s covers its monitor borderless: recording it with Desktop Duplication"
                             : "recorder: %s no longer covers its monitor: back to the usual capture",
                     cover_exe.s);
        bool wgc = use_wgc(s);
        char fitted[32];
        rec_fit(&s, vendor, fitted);
        rec_fit_tell(fitted);
        capture_spec(&spec, vendor, s, wgc);
        bool on_monitor = wgc && !s.hwnd;
        Capture *cap = capture_start(spec, run_dir, on_monitor ? s.output_idx : -1, on_monitor ? s.hmonitor : 0);
        if (!cap) {
            fail("the video capture couldn't start");
            rec_sleep(backoff, true);
            continue;
        }
        AcquireSRWLockExclusive(&g_rec.lock);
        wcscpy_s(g_rec.run, run);
        ReleaseSRWLockExclusive(&g_rec.lock);
        HMONITOR nudge = wgc && !s.hwnd ? (HMONITOR)(uintptr_t)s.hmonitor : 0;
        ScreenWatch watch = {};
        i64 window_changes = 0;
        dup_take(s.gpu > 0 ? s.gpu - 1 : 0, s.dxgi_output); // an earlier run's look isn't this one's
        u64 dup_quiet_until = 0;

        u64 started = GetTickCount64();
        bool announced = false, told_frame0 = false;
        bool frozen = false, idle = false, renewed = false;
        // A game's window started or stopped covering the monitor (game_covering): the run ends for one with the other
        // capture. `cover_seen` is the looks in a row that differed, `cover_tick` the last look.
        bool cover_switch = false;
        i32 cover_seen = 0;
        u64 cover_tick = started;
        // A renewal asked of the capture (cap->renew), and when; the nudge window runs until it's done
        u64 renew_asked = 0, renew_done = 0;
        Nudge renew_nudge = {};
        // A settings change taken in place (cap->change) whose capture is built again, and when it was asked: a
        // monitor's capture is nudged meanwhile
        u64 change_asked = 0;
        Nudge change_nudge = {};
        // A save waiting for the video up to g_rec_flush_us, since when; a still monitor is nudged meanwhile
        u64 flush_asked = 0;
        Nudge flush_nudge = {};
        // Settings count once they've held for 1.5 s, so a run of edits or quick switches between games is one change
        u32 seen_gen = snap.generation;
        u64 seen_at = 0;
        // Stopped here although the capture was running: it stalled
        bool stalled = false;
        u64 window_tick = started;
        // The first change ScreenWatch saw since the last segment: a still screen that changes gets 10 s to write
        // the segment holding the change (and the repeats before it) before the capture counts as stalled
        u64 change_since = 0, first_change = 0;
        i64 window_frames = 0, window_dups = 0, window_drops = 0, window_late = 0, window_out = 0;
        // Strain: while a game is played, video should be written as fast as time passes. Three 10 s windows
        // in a row under 92% of real time means the encoder is behind; three good ones clear it.
        i32 slow_windows = 0, good_windows = 0;
        bool strained = false;
        char strain_tip[200] = "";
        bool drive_slow = false; // video is lost as the buffer's drive is too slow (cap_losing): told in its place
        i32 code = -1;
        u32 generation = snap.generation;
        for (;;) {
            code = capture_code(cap);
            if (code >= 0) break;
            // A write failed: the capture ends, also one that waits for a still screen's next frame
            if (cap->q.failed) {
                capture_stop(cap, nudge, true);
                code = 1;
                break;
            }
            // The capture found its monitor under a new handle when it built itself again: the run goes on with it
            if (nudge && (u64)cap->hmonitor != s.hmonitor) {
                s.hmonitor = (u64)cap->hmonitor;
                nudge = (HMONITOR)(uintptr_t)s.hmonitor;
                capture_spec(&spec, vendor, s, wgc);
                watch = {};
            }
            rec_snapshot(&now);
            bool restart = false, other_folder = false;
            if (now.generation != seen_gen) {
                seen_gen = now.generation;
                seen_at = GetTickCount64();
            }
            if (now.generation != generation && GetTickCount64() - seen_at >= 1500 && cap->change != 1) {
                generation = now.generation;
                // A detection retry can find a GPU whose driver wasn't ready at start, which also lands here.
                u8 works2 = now.s.gpu > 0 ? works_on_gpu(now.s.gpu - 1, now.s.codec.s) : now.works;
                if (failed && strcmp(failed_for.s, now.s.encoder.s)) { // another one picked: all are tried again
                    failed = 0;
                    gpu_fails = 0;
                }
                i32 v2 = now.s.test_source && !test_gpu("") ? VENDOR_CPU : pick_vendor(now.s, works2, failed);
                RecSettings ns = now.s;
                u64 nfront;
                i32 np = window_plan(ns, &nfront);
                if (!ns.hwnd && ns.output_idx == s.output_idx) ns.hmonitor = s.hmonitor; // checked when it started
                bool nwgc = use_wgc(ns);
                char fitted2[32] = "";
                rec_fit(&ns, v2, fitted2);
                if (v2 >= 0) capture_spec(&spec_now, v2, ns, nwgc);
                // What the run can't go on through. Anything else (another window, the mouse, the encoder's options)
                // is taken in place; a new window of another size can't be, and ends the run there.
                const char *why = np == WIN_NONE ? "the game's window can't be recorded now"
                                  : v2 != vendor ? "another encoder"
                                  : wcscmp(ns.buffer_dir.s, s.buffer_dir.s) ? "another buffer folder"
                                  : nwgc != wgc ? "another capture method"
                                  : strcmp(spec_now.encoder, spec.encoder) ? "another codec"
                                  : spec_now.fps != spec.fps ? "another frame rate"
                                  : spec_now.test != spec.test ? "another source" : 0;
                if (why) {
                    log_line("recorder: video settings changed (%s): restarting the capture", why);
                    restart = true;
                    other_folder = wcscmp(ns.buffer_dir.s, s.buffer_dir.s) != 0;
                } else {
                    if (memcmp(&spec_now, &spec, sizeof spec)) {
                        bool graph = strcmp(spec_now.graph, spec.graph) != 0;
                        if (ns.hwnd && ns.hwnd != s.hwnd) log_line("recorder: recording %s's window: switched in place",
                                                                   ns.game_exe.s);
                        else if (!ns.hwnd && s.hwnd) log_line("recorder: recording the monitor: switched in place");
                        else log_line("recorder: video settings changed: taken in place");
                        cap->next = spec_now;
                        InterlockedExchange(&cap->change, 1);
                        spec = spec_now;
                        if (graph) {
                            change_asked = GetTickCount64();
                            nudge_open(&change_nudge, nudge);
                            nudge_hop(&change_nudge);
                        }
                    }
                    // The run goes on with these settings: its window, its game, what it's checked against
                    if (ns.hwnd != s.hwnd || ns.hmonitor != s.hmonitor) {
                        watch = {};
                        window_changes = 0;
                    }
                    s = ns;
                    rec_fit_tell(fitted2);
                    front_only = nfront;
                    nudge = wgc && !s.hwnd ? (HMONITOR)(uintptr_t)s.hmonitor : 0;
                }
            }
            // A change whose capture is built again waits for the old capture's next frame; one that doesn't come
            // within 5 s ends the run, and the next starts with the new settings
            if (change_asked) {
                if (cap->change != 1) {
                    nudge_close(&change_nudge);
                    change_asked = 0;
                } else if (GetTickCount64() - change_asked > 5000) {
                    log_line("recorder: the capture couldn't take the change in place: restarting it");
                    restart = true;
                } else {
                    nudge_hop(&change_nudge);
                }
            }
            // A save waits for the video up to its time: a still monitor is nudged until the segment holding it is
            // written (it ends at the next segment start at most), for 10 s at most. A window's capture gets a frame
            // each second anyway (ScreenWatch's look at a window that sent none makes it paint), and Desktop
            // Duplication writes as time passes: neither needs it.
            i64 flush_to = g_rec_flush_us;
            if (flush_to && nudge) {
                if (!flush_asked) flush_asked = GetTickCount64();
                if (cap->anchor_us + cap->out_us >= flush_to + (i64)SEGMENT_SECS * 1000000 ||
                    GetTickCount64() - flush_asked > 10000) {
                    InterlockedCompareExchange64(&g_rec_flush_us, 0, flush_to);
                    nudge_close(&flush_nudge);
                    flush_asked = 0;
                } else {
                    if (!flush_nudge.hop) nudge_open(&flush_nudge, nudge);
                    nudge_hop(&flush_nudge);
                }
            } else if (flush_to) {
                InterlockedCompareExchange64(&g_rec_flush_us, 0, flush_to);
            }
            // The monitor stands in for a game's window only while that window is in front
            if (front_only && rec_window_plan(front_only, bad_hwnd) != WIN_FRONT) restart = true;
            // The clock caught up after a sleep or a pause: this run's frames are on the old one, so a new run starts
            static ClockWatch clock_watch; // this loop's thread only
            clock_catch_up(&clock_watch);
            if (clock_moved(run_zero)) {
                log_line("recorder: the clock moved (a sleep or a pause): a new run");
                restart = true;
            }
            if (rec_stopping() || now.paused || restart) {
                capture_stop(cap, nudge, false, 5000, other_folder);
                break;
            }
            // A capture or encoder can hang without an error. No new segment for 15 s (they come every 2 s) means
            // it's stuck.
            i64 last_seg = cap->segment_tick;
            u64 since = last_seg ? (u64)last_seg : started;
            if (renew_done > since) since = renew_done;
            if (wgc && GetTickCount64() - watch.sample_tick >= 1000) {
                watch.sample_tick = GetTickCount64();
                u64 h, at;
                if (!screen_watch_new_frames(&watch, cap->pulled, watch.sample_tick) &&
                    screen_look((HMONITOR)(uintptr_t)s.hmonitor, (HWND)(intptr_t)s.hwnd, &h, &at))
                    screen_watch_push(&watch, h, at);
            }
            // Windows Graphics Capture on a screen that isn't changing writes nothing either. That's a still picture,
            // not a stuck capture, when the capture thread is waiting for a frame and the recorded picture hasn't
            // changed since the last segment (ScreenWatch): wait, and the repeats fill the gap once the picture
            // changes. Encoding those repeats takes a few seconds with no new segment yet, and that counts as still
            // too. Mouse and keyboard use elsewhere (another monitor, another window) doesn't count. Up to a minute,
            // so the encoder never has a long stretch of repeats to catch up on.
            if (change_since != since) {
                change_since = since;
                first_change = 0;
            }
            if (!first_change && watch.change_tick >= since) first_change = watch.change_tick;
            //
            // With video waiting for the buffer's drive (cap_drive), no new segment says nothing about the capture, and
            // another one would wait for the same drive: it's stopped only once a single write takes that long.
            CapDrive drive = cap_drive(cap);
            if (cap_losing(cap) != drive_slow) {
                drive_slow = !drive_slow;
                rec_post(REC_STRAIN, 0, drive_slow ? "The buffer's drive is too slow, so some of the video is lost. "
                                                     "Pick another drive in Options > Storage"
                                        : strained ? strain_tip : "");
            }
            bool waiting = wgc && drive == CAP_DRIVE_OK &&
                           (cap->in_pull || GetTickCount64() - (u64)cap->frame_tick < 3000);
            bool still = waiting && (!first_change || GetTickCount64() - first_change < 10000);
            u64 quiet = GetTickCount64() - since;
            // The screen changed 10 s ago and Graphics Capture still sent nothing: it lost the screen. It's built
            // again in place, and the run goes on; if that can't be done within 5 s, a new run starts at once.
            if (renew_asked) {
                LONG r = cap->renew;
                if (r == 0) {
                    nudge_close(&renew_nudge);
                    renew_asked = 0;
                    renew_done = GetTickCount64(); // quiet, and changes, count from here
                    quiet = 0;
                } else if (r == 2 || GetTickCount64() - renew_asked > 5000) {
                    nudge_close(&renew_nudge);
                    capture_stop(cap, nudge, true, 1000);
                    renewed = true;
                    break;
                } else {
                    nudge_hop(&renew_nudge);
                }
            } else if (waiting && !still && quiet > 15000) {
                log_line("recorder: no new frame although the screen changed; capture restarted");
                InterlockedExchange(&cap->renew, 1);
                renew_asked = GetTickCount64();
                nudge_open(&renew_nudge, nudge);
                nudge_hop(&renew_nudge);
            }
            if (renew_asked || drive == CAP_DRIVE_SLOW) {
                // waiting for the renewal, or for the drive
            } else if (still && quiet > 15000 && quiet <= 60000) {
                if (!idle) log_line("recorder: screen unchanged: the capture waits for it to change");
                idle = true;
            } else if (still && quiet > 60000) {
                capture_stop(cap, nudge); // a fresh capture starts the next stretch with the screen as it is
                renewed = true;
                break;
            } else if (quiet > 15000) {
                if (announced && !screen_locked())
                    log_line("recorder: video capture stalled: no new segment for 15 s (%s); restarting it",
                             drive == CAP_DRIVE_STUCK ? "the buffer's drive is stuck" : rec_why(*cap));
                capture_stop(cap, nudge, true, 1000);
                code = 2; // handled like the capture failing by itself: retry with backoff
                stalled = true;
                break;
            }
            // Once a second: a game's window started or stopped covering the monitor borderless. Two looks in a
            // row that say so end the run when the capture would be the other one (use_wgc).
            if (!s.hwnd && GetTickCount64() - cover_tick >= 1000) {
                cover_tick = GetTickCount64();
                RecSettings look = now.s;
                look.hmonitor = s.hmonitor;
                bool c = covering(look) != 0;
                cover_seen = c != covered ? cover_seen + 1 : 0;
                if (cover_seen >= 2) {
                    bool was = covered;
                    covered = c;
                    bool other = use_wgc(s) != wgc;
                    covered = was; // taken again, and logged, as the next run starts
                    cover_seen = 0;
                    if (other && c) {
                        Str64 exe_was = cover_exe;
                        cover_exe = now.s.game_exe;
                        other = cover_probed = cover_dxgi_starts(s);
                        if (!other) cover_exe = exe_was;
                    }
                    if (other) {
                        capture_stop(cap, nudge);
                        cover_switch = renewed = true;
                        break;
                    }
                }
            }
            // Frozen: a game is being played, its picture kept changing over the last 10 s (cap_lost), and yet
            // nearly every frame written repeated the one before. The capture lost it; a new capture picks it up
            // again. A picture that stays the same gets no new frames either, and that is a still picture, so it
            // keeps being recorded. While the capture waits for the buffer's drive it takes no new frames, which
            // isn't its own fault. A monitor's capture that trickles gets a Desktop Duplication look, read at the
            // next window: it sees a game shown past the compositor (fullscreen) that the GDI look misses.
            u64 tick = GetTickCount64();
            if (tick - window_tick >= 10000) {
                i64 f = cap->frames, d = cap->dups, dr = cap->drops, lt = cap->late, o = cap->out_us;
                i32 dup_adapter = s.gpu > 0 ? s.gpu - 1 : 0;
                i32 presents = on_monitor ? dup_take(dup_adapter, s.dxgi_output) : -1;
                bool trickle = ((f - window_frames) - (d - window_dups)) * 1000 < (i64)(tick - window_tick);
                bool lost = drive == CAP_DRIVE_OK && cap_lost(f - window_frames, d - window_dups, tick - window_tick,
                                                              watch.changes - window_changes, presents);
                if (presents >= 10)
                    log_line("recorder: Desktop Duplication saw %d pictures in a second while the capture trickled",
                             presents);
                // A look that saw a still screen (a game paused on one) waits a minute before the next
                if (presents >= 0 && presents < 10) dup_quiet_until = tick + 60000;
                if (on_monitor && announced && now.s.game && drive == CAP_DRIVE_OK && trickle && !lost &&
                    tick >= dup_quiet_until)
                    dup_look(dup_adapter, s.dxgi_output);
                window_changes = watch.changes;
                f64 pace = window_out && o > window_out ? (f64)(o - window_out) / ((f64)(tick - window_tick) * 1000) : 0;
                if (announced && now.s.game && pace > 0) {
                    // The window for the quality warning (quality.cpp)
                    char window[96];
                    snprintf(window, sizeof window, "%lld|%lld|%lld|%lld|%lld", (long long)(tick - window_tick),
                             (long long)((o - window_out) / 1000), (long long)(f - window_frames),
                             (long long)(dr - window_drops), (long long)(lt - window_late));
                    rec_post(REC_PACE, 0, window);
                }
                window_out = o;
                window_drops = dr;
                window_late = lt;
                if (announced && now.s.game && pace > 0 && drive == CAP_DRIVE_OK && !drive_slow) {
                    if (pace < 0.92) { slow_windows++; good_windows = 0; }
                    else { good_windows++; slow_windows = 0; }
                    if (!strained && slow_windows >= 3) {
                        strained = true;
                        snprintf(strain_tip, sizeof strain_tip, "The PC can't keep up: video is written at %d%% of "
                                 "real time. Try a lower frame rate or size in Options > Recording", (int)(pace * 100));
                        log_line("recorder: recording strained: pace %.2f", pace);
                        rec_post(REC_STRAIN, 0, strain_tip);
                    } else if (strained && good_windows >= 3) {
                        strained = false;
                        log_line("recorder: recording keeps up again");
                        rec_post(REC_STRAIN, 0, "");
                    }
                }
                window_tick = tick;
                window_frames = f;
                window_dups = d;
                if (wgc && announced && now.s.game && lost) {
                    bool again = last_frozen && tick - last_frozen < 120000;
                    last_frozen = tick;
                    if (again && now.s.capture == CAPTURE_AUTO) {
                        wgc_fails = 2;
                        dxgi_fails = 0;
                        log_line("recorder: video frozen again while a game is played: switching to Desktop "
                                 "Duplication");
                        rec_post(REC_CAPTURE_FALLBACK, 0, "Graphics Capture froze twice: recording with Desktop "
                                 "Duplication");
                    } else {
                        log_line("recorder: video frozen: the game's picture kept changing but hardly a new frame "
                                 "came for 10 s; restarting the capture");
                    }
                    capture_stop(cap, nudge);
                    frozen = true;
                    break;
                }
            }
            if (!announced && GetTickCount64() - started > 4000 && (wgc ? cap->frames > 0 : cap->segment_tick)) {
                // Alive for 4 s: the capture got the screen and the encoder took the frames. Graphics Capture hands
                // out the picture as it is when it starts, so even a still screen has a frame by then. Desktop
                // Duplication must also have written a segment.
                log_line(healthy ? "recording video" : "recording video again");
                char text[160], run8[64];
                wide_to_utf8(run, run8, sizeof run8);
                snprintf(text, sizeof text, "%s|%s|%s|%d|%s", name, run8, wgc ? "wgc" : "dxgi", s.gpu, s.encoder.s);
                rec_post(REC_STARTED, vendor | (gave_way || failed ? 0x100 : 0), text); // 0x100: an encoder gave way
                if (!healthy) rec_post(REC_ERROR, 0, "");
                announced = true;
                healthy = true;
            }
            if (announced && s.hwnd && s.game_exe.s[0]) {
                u64 t = GetTickCount64();
                if (ok_hwnd != s.hwnd) {
                    ok_hwnd = s.hwnd;
                    ok_since = t;
                } else if (ok_since && t - ok_since > CAPMEM_OK_MS) {
                    ok_since = 0;
                    if (capmem_ok(&capmem, s.game_exe.s)) {
                        capmem_save(capmem, capmem_file());
                        log_line("recorder: %s's window is recorded again: it starts on its window from now on",
                                 s.game_exe.s);
                    }
                }
            }
            // The run's first frame, told at once (REC_STARTED waits 4 s for the capture to prove healthy): the
            // Timeline draws the footage from it as it is recorded
            if (!told_frame0 && cap->anchor_us) {
                char run8[64];
                wide_to_utf8(run, run8, sizeof run8);
                rec_post(REC_FRAME0, cap->anchor_us, run8);
                told_frame0 = true;
            }
            rec_sleep(200, true);
        }
        nudge_close(&renew_nudge);
        nudge_close(&change_nudge);
        nudge_close(&flush_nudge);
        u64 lived = GetTickCount64() - started;
        // A renewal or a change in place ended the run: a new one starts at once
        if (code >= 0 && (cap->renew == 2 || cap->change == 2)) renewed = true;
        if (code >= 0) rec_log_recent(*cap, &logged_fail);
        AcquireSRWLockExclusive(&g_rec.lock);
        g_rec.run[0] = 0;
        ReleaseSRWLockExclusive(&g_rec.lock);
        if (announced) rec_post(REC_STOPPED, 0, "");
        if (strained || drive_slow) rec_post(REC_STRAIN, 0, "");
        if (s.hwnd && code >= 0 && (!announced || frozen)) {
            bad_hwnd = s.hwnd;
            ok_hwnd = 0;
            if (s.capture == CAPTURE_AUTO && s.game_exe.s[0] && !rec_test_window()) {
                capmem_bad(&capmem, s.game_exe.s, build, capmem_now());
                capmem_save(capmem, capmem_file());
            }
            log_line("recorder: that game's window couldn't be recorded (%s): recording its monitor while it's in "
                     "front",
                     frozen ? "no new frames" : rec_why(*cap));
        } else if (wgc && s.capture == CAPTURE_AUTO && !announced && !frozen && !cover_switch && code >= 0) {
            // Didn't get going: a Windows without Graphics Capture.
            if (++wgc_fails == 2) {
                dxgi_fails = 0;
                log_line("recorder: Windows Graphics Capture didn't start twice (%s): using Desktop Duplication",
                         rec_why(*cap));
                rec_post(REC_CAPTURE_FALLBACK, 0, "Graphics Capture didn't start: recording with Desktop Duplication");
            }
        } else if (wgc && announced && !frozen) {
            wgc_fails = 0;
        } else if (!wgc && s.capture == CAPTURE_AUTO && !announced && !cover_switch && code >= 0) {
            if (++dxgi_fails == 2) {
                wgc_fails = 0;
                last_frozen = 0;
                log_line("recorder: Desktop Duplication didn't start twice (%s): back to Windows Graphics Capture",
                         rec_why(*cap));
                rec_post(REC_CAPTURE_FALLBACK, 0, "");
            }
        } else if (!wgc && announced) {
            dxgi_fails = 0;
        }

        bool captured = cap->frames > 0 || cap->segment_tick;
        i64 room_after = rec_free_bytes(s.buffer_dir);
        bool no_room = code > 0 && (rec_out_of_space(*cap) || (room_after >= 0 && room_after < REC_ROOM_BYTES));
        // An encoder that fails to open counts as well as one that fails running: either way it's the encoder
        bool enc_fault = rec_encoder_fault(rec_error(*cap), name);
        if (vendor != VENDOR_CPU && !(failed & (1 << vendor)) &&
            rec_gpu_failed(&gpu_fails, code > 0 && !no_room && !frozen && !renewed && rec_error(*cap),
                           captured || enc_fault, lived, screen_locked())) {
            u8 works_now = s.gpu > 0 ? works_on_gpu(s.gpu - 1, s.codec.s) : snap.works;
            i32 next = pick_vendor(s, works_now, (u8)(failed | (1 << vendor)));
            if (next >= 0) {
                failed |= (u8)(1 << vendor);
                str_set(failed_for.s, s.encoder.s);
                gpu_fails = 0;
                char why[400];
                snprintf(why, sizeof why, "%s failed %d times (%s); recording with %s", name, REC_GPU_FAILS,
                         rec_why(*cap), encoder_name(next, s.codec.s));
                log_line("recorder: the GPU encoder %s%s", why,
                         next == VENDOR_CPU ? " on the CPU, which costs game frames" : "");
                rec_post(REC_CPU_FALLBACK, 1 + next, why);
            }
            backoff = 2000;
        }
        if (no_room) { // not the encoder's fault: recording waits for room (the check before a run)
            told_full(s.buffer_dir);
            backoff = 2000;
            rec_sleep(5000, true);
        } else if (frozen || renewed) {
            backoff = 2000;
        } else if (code >= 0 && s.hwnd && !IsWindow((HWND)(intptr_t)s.hwnd)) {
            // The game's window closed: nothing is recorded until main asks for another (rec_window_plan)
            log_line("recorder: the recorded window closed");
            backoff = 2000;
        } else if (code >= 0 && screen_locked()) {
            // Locked: no error and no retries; the capture starts again once the screen is unlocked
            log_line("recorder: screen locked: video waits for it to unlock");
            lock_wait = true;
            lock_since = GetTickCount64();
        } else if (code >= 0) {
            // It stopped by itself. Retry soon, backing off while it keeps failing; a run that recorded for a
            // minute starts the backoff over.
            if (lived > 60000 && announced) backoff = 2000;
            // A stall after the capture got going was logged when it was seen
            char msg[700];
            if (stalled && !announced)
                snprintf(msg, sizeof msg, "video capture didn't start: no segment in 15 s (%s); retrying in %u s",
                         rec_why(*cap), backoff / 1000);
            else
                snprintf(msg, sizeof msg, "video capture failed: %s; retrying in %u s", rec_why(*cap), backoff / 1000);
            if (!stalled || !announced) fail(msg);
            rec_sleep(backoff, true);
            backoff = backoff * 2 > 60000 ? 60000 : backoff * 2;
        } else {
            backoff = 2000;
        }
        capture_release(cap);
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Main's side is in record.cpp: main starts the recorder role and hands it settings over a pipe.

static void recorder_start();
// The recorder and the webcam, once the first-run setup is done: at start, or as the setup ends
static void recording_begin();
static void recorder_stop();
static void recorder_wake();
static void recorder_set_paused(bool paused);
static void recorder_settings_changed();
static void recorder_config_changed();
static void recorder_hotkeys(bool on);
static void recorder_stepdown_reset();
static void recorder_fallback_text(const Recorder &r, char *out, i32 cap);
static void recorder_on_event(const Event &e);
static bool rec_captures();
