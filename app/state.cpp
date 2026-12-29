// The main window's place between starts, in state.txt in the local folder: its place and size, whether it was
// maximised, and the monitor it was on ("window = x y w h max \\.\DISPLAY2"); and the screen it showed last
// ("screen = timeline"), for the hotkey that opens Rekodr where it was left. It opens there again when that monitor
// is still there and the window's middle is on it; else in the default place on the main monitor. A test copy works
// out the place and logs it, but keeps a place of its own (ui_init).
// Read at start (state_load). Written through a .tmp when it changed, at most once a minute, and at quit (state_save).

struct StateWindow { i32 x, y, w, h; bool max; char monitor[32]; };

static struct {
    Path        file;
    StateWindow win;      // the window as last seen; w 0 = none
    i32         screen;   // the Screen it showed last; -1 = none
    bool        open_max; // the first show maximises the window
    u64         written;  // GetTickCount64 of the last write
    char        last[256];
} g_state;

static void state_text(const StateWindow &w, i32 screen, char *out, i32 cap)
{
    i32 n = snprintf(out, cap, "# Rekodr keeps this between starts (state.cpp)\n");
    if (w.w > 0 && w.h > 0 && w.monitor[0] && n < cap)
        n += snprintf(out + n, cap - n, "window = %d %d %d %d %d %s\n", w.x, w.y, w.w, w.h, w.max, w.monitor);
    if (screen >= 0 && screen < COUNT(SCREEN_NAMES) && n < cap) snprintf(out + n, cap - n, "screen = %s\n", SCREEN_NAMES[screen]);
}

// Reads `text` into *w and *screen; w->w 0 when it has no window line whole, *screen -1 without a screen line
static void state_parse(char *text, StateWindow *w, i32 *screen)
{
    *w = {};
    *screen = -1;
    for (char *line = strtok(text, "\r\n"); line; line = strtok(0, "\r\n")) {
        char *eq = strstr(line, " = ");
        if (!eq) continue;
        *eq = 0;
        if (!strcmp(line, "screen"))
            for (i32 i = 0; i < COUNT(SCREEN_NAMES); i++)
                if (!strcmp(eq + 3, SCREEN_NAMES[i])) *screen = i;
        if (strcmp(line, "window")) continue;
        i32 max = 0;
        if (sscanf(eq + 3, "%d %d %d %d %d %31s", &w->x, &w->y, &w->w, &w->h, &max, w->monitor) != 6 || w->w <= 0 ||
            w->h <= 0)
            *w = {};
        w->max = max != 0;
    }
}

// The place for a window saved as `s` when its monitor's work area is `work` (found: the monitor is still there).
// False when the monitor is gone or the window's middle is off it: the default place on the main monitor then.
static bool state_place_pick(const StateWindow &s, bool found, RECT work, RECT *out)
{
    if (!found || s.w <= 0 || s.h <= 0) return false;
    POINT mid = {s.x + s.w / 2, s.y + s.h / 2};
    if (!PtInRect(&work, mid)) return false;
    *out = live_place_rect({s.x, s.y, s.x + s.w, s.y + s.h}, work);
    return true;
}

// The work area of the monitor named `device` ("\\.\DISPLAY2"), if it is there
static bool state_monitor_work(const char *device, RECT *work)
{
    struct Find { const char *device; RECT work; bool found; } find = {device, {}, false};
    EnumDisplayMonitors(0, 0, [](HMONITOR m, HDC, LPRECT, LPARAM lp) -> BOOL {
        Find &f = *(Find *)lp;
        MONITORINFOEXA mi = {};
        mi.cbSize = sizeof mi;
        if (!GetMonitorInfoA(m, &mi) || _stricmp(mi.szDevice, f.device)) return TRUE;
        f.work = mi.rcWork;
        f.found = true;
        return FALSE;
    }, (LPARAM)&find);
    *work = find.work;
    return find.found;
}

// At start, before the window
static void state_load()
{
    g_state.file = path_join(g_app.paths.local_dir, L"state.txt");
    g_state.screen = -1;
    char *text = read_file(g_state.file.s, 0);
    if (!text) return;
    state_parse(text, &g_state.win, &g_state.screen);
    free(text);
}

// The screen to open on where it was left: the one shown last, the Library when none is known or it was the editor
// with no clip open now
static Screen state_last_screen(bool editor_open)
{
    i32 s = g_state.screen;
    if (s < 0 || s >= COUNT(SCREEN_NAMES) || (s == SCREEN_EDITOR && !editor_open)) return SCREEN_LIBRARY;
    return (Screen)s;
}

static bool state_open_max() { return g_state.open_max; }

// ui_init: the window where it was, on the monitor it was on, else left in the default place on the main monitor
static void state_place(i32 *x, i32 *y, i32 *w, i32 *h)
{
    const StateWindow &s = g_state.win;
    if (s.w <= 0) return;
    RECT work, r;
    bool found = state_monitor_work(s.monitor, &work);
    bool test = is_test_copy();
    if (!state_place_pick(s, found, work, &r)) {
        log_line("state: the window was on %s, %s: it opens on the main monitor%s", s.monitor,
                 found ? "but the window is off it now" : "which is gone",
                 test ? " (a test copy keeps its own place)" : "");
        return;
    }
    log_line("state: the window opens where it was, on %s at %ld,%ld %ldx%ld%s%s", s.monitor, r.left, r.top,
             r.right - r.left, r.bottom - r.top, s.max ? ", maximised" : "",
             test ? " (a test copy keeps its own place)" : "");
    if (test) return;
    g_state.open_max = s.max;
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
    if (hwnd && IsWindowVisible(hwnd) && !IsIconic(hwnd)) g_state.screen = g_app.ui.screen;
    if (hwnd && IsWindowVisible(hwnd) && !IsIconic(hwnd) && !off_screen()) {
        // Maximised, it keeps the place it goes back to, which Windows moves with it to another monitor. That
        // place is in workspace coordinates: the main monitor's work area starts at 0,0
        MONITORINFOEXA mi = {};
        mi.cbSize = sizeof mi;
        RECT r = {};
        WINDOWPLACEMENT wp = {sizeof wp};
        bool max = IsZoomed(hwnd) != 0;
        bool place = max ? GetWindowPlacement(hwnd, &wp) != 0 : GetWindowRect(hwnd, &r) != 0;
        if (max && place) {
            MONITORINFO main = {sizeof main};
            r = wp.rcNormalPosition;
            if (GetMonitorInfoA(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &main))
                OffsetRect(&r, main.rcWork.left - main.rcMonitor.left, main.rcWork.top - main.rcMonitor.top);
        }
        if (place && GetMonitorInfoA(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
            g_state.win = {r.left, r.top, r.right - r.left, r.bottom - r.top};
            g_state.win.max = max;
            str_set(g_state.win.monitor, mi.szDevice);
        }
    }
    u64 ms = GetTickCount64();
    if (!now && g_state.written && ms - g_state.written < 60000) return;
    char text[sizeof g_state.last];
    state_text(g_state.win, g_state.screen, text, sizeof text);
    if (!strcmp(text, g_state.last)) return;
    FILE *f = file_new(g_state.file);
    if (!f) return;
    fputs(text, f);
    if (!file_new_done(f, g_state.file)) return;
    str_set(g_state.last, text);
    g_state.written = ms;
}
