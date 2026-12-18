// What Rekodr keeps between starts that isn't a setting, in state.txt in the local folder:
// - the window's place and size, and whether it was maximised ("window = x y w h max"); a test copy keeps its own
//   place (ui_init) and only writes it
// - the recorder's step-down, with a hash of the recording settings it was for ("stepdown = step hash"): it carries
//   on until those settings change, also when they change in settings.txt while Rekodr is closed
// - the newest frame-loss windows of play, each with its game (quality.cpp), one "pace = wall|video|frames|drops|game"
//   line each, oldest first
// Read at start (state_load). Written through a .tmp when something changed: at once for a new step-down, else at most
// once a minute, and at quit (state_save).

struct StateWindow { i32 x, y, w, h; bool max; };

static struct {
    Path        file;
    StateWindow win;      // the window as last seen; w 0 = none
    bool        open_max; // the first show maximises the window
    LONG        step;     // the step-down last written
    u64         written;  // GetTickCount64 of the last write
    char        last[32 * 1024];
} g_state;

// The recording settings a step-down is for: what the recorder is set up with
static u64 state_rec_hash(const Config &c)
{
    char s[600];
    i32 n = snprintf(s, sizeof s, "%d|%d|%d|%d|%s|%s|%g|%g|%d|%s|%d|%s|%s|%d|%g|%d|%s", (int)c.record_mode,
                     c.output_idx, c.fps, c.height, c.codec.s, c.encoder.s, c.bitrate_mbps, c.desktop_bitrate_mbps,
                     c.draw_mouse, c.capture.s, c.window_capture, c.preset.s, c.rate_control.s, c.cq, c.peak_factor,
                     c.spatial_aq, c.encoder_args);
    return fnv64(s, n > 0 && n < (i32)sizeof s ? n : sizeof s - 1);
}

static void state_text(const StateWindow &w, LONG step, u64 hash, char *out, i32 cap)
{
    i32 n = snprintf(out, cap, "# Rekodr keeps this between starts (state.cpp)\n");
    auto room = [&]() { return n < cap ? (size_t)(cap - n) : 0; };
    if (w.w > 0 && w.h > 0) n += snprintf(out + n, room(), "window = %d %d %d %d %d\n", w.x, w.y, w.w, w.h, w.max);
    if (step) n += snprintf(out + n, room(), "stepdown = %ld %016llx\n", step, (unsigned long long)hash);
    for (i32 k = g_pace_count - 1; k >= 0; k--) {
        const QualityPace &p = g_pace[(g_pace_next - 1 - k + 2 * COUNT(g_pace)) % COUNT(g_pace)];
        n += snprintf(out + n, room(), "pace = %lld|%lld|%lld|%lld|%s\n", (long long)p.wall_ms, (long long)p.video_ms,
                      (long long)p.frames, (long long)p.drops, p.game);
    }
}

// Reads `text` into *w, the step-down (0 unless it was for settings hashing to `hash`) and the pace windows
static void state_parse(char *text, u64 hash, StateWindow *w, LONG *step)
{
    *w = {};
    *step = 0;
    g_pace_count = g_pace_next = 0;
    for (char *line = strtok(text, "\r\n"); line; line = strtok(0, "\r\n")) {
        char *eq = strstr(line, " = ");
        if (!eq) continue;
        *eq = 0;
        const char *v = eq + 3;
        if (!strcmp(line, "window")) {
            i32 max = 0;
            if (sscanf(v, "%d %d %d %d %d", &w->x, &w->y, &w->w, &w->h, &max) != 5 || w->w <= 0 || w->h <= 0) *w = {};
            w->max = max != 0;
        } else if (!strcmp(line, "stepdown")) {
            long s = 0;
            unsigned long long h = 0;
            if (sscanf(v, "%ld %llx", &s, &h) == 2 && h == hash && s > 0 && s <= SUP_STEP_CPU) *step = s;
        } else if (!strcmp(line, "pace")) {
            const char *game = v;
            for (i32 bars = 0; *game && bars < 4; game++) bars += *game == '|';
            quality_pace(game, v); // sscanf stops at the game
        }
    }
}

// At start, before the window and the recorder: the window's place, the step-down and the pace windows
static void state_load()
{
    g_state.file = path_join(g_app.paths.local_dir, L"state.txt");
    char *text = read_file(g_state.file.s, 0);
    if (!text) return;
    LONG step;
    state_parse(text, state_rec_hash(g_app.config), &g_state.win, &step);
    free(text);
    g_state.open_max = g_state.win.max && !is_test_copy();
    if (step) {
        static const char *steps[] = {"", "Desktop Duplication", "the other GPU encoder", "the CPU encoder"};
        InterlockedExchange(&g_sup.stepdown, step);
        log_line("state: the recorder keeps recording with %s, as before the restart, until the settings change",
                 steps[step]);
    }
    g_state.step = step;
    if (g_pace_count) log_line("state: %d windows of play measured before the restart", g_pace_count);
}

static bool state_open_max() { return g_state.open_max; }

// ui_init: the window where it was, on the monitor it was on when that's still there, else on `work`. Not in a test
// copy, which has a place of its own.
static void state_place(RECT work, i32 *x, i32 *y, i32 *w, i32 *h)
{
    const StateWindow &s = g_state.win;
    if (s.w <= 0 || s.h <= 0 || is_test_copy()) return;
    RECT was = {s.x, s.y, s.x + s.w, s.y + s.h};
    MONITORINFO mi = {sizeof mi};
    if (HMONITOR m = MonitorFromRect(&was, MONITOR_DEFAULTTONULL); m && GetMonitorInfoW(m, &mi)) work = mi.rcWork;
    RECT r = live_place_rect(was, work);
    *x = r.left;
    *y = r.top;
    *w = r.right - r.left;
    *h = r.bottom - r.top;
}

// Once a second and at quit (`now`): notes the window and writes state.txt when it changed
static void state_save(bool now)
{
    if (!g_state.file.s[0]) g_state.file = path_join(g_app.paths.local_dir, L"state.txt");
    HWND hwnd = g_app.ui.hwnd;
    if (hwnd && IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
        g_state.win.max = IsZoomed(hwnd) != 0;
        RECT r;
        if (!g_state.win.max && GetWindowRect(hwnd, &r) && !off_screen())
            g_state.win = {r.left, r.top, r.right - r.left, r.bottom - r.top, false};
    }
    LONG step = InterlockedCompareExchange(&g_sup.stepdown, 0, 0);
    u64 ms = GetTickCount64();
    if (!now && step == g_state.step && g_state.written && ms - g_state.written < 60000) return;
    static char text[sizeof g_state.last];
    state_text(g_state.win, step, state_rec_hash(g_app.config), text, sizeof text);
    if (!strcmp(text, g_state.last)) return;
    FILE *f = file_new(g_state.file);
    if (!f) return;
    fputs(text, f);
    if (!file_new_done(f, g_state.file)) return;
    str_set(g_state.last, text);
    g_state.step = step;
    g_state.written = ms;
}
