// The tray icon: red dot while recording, grey with a pause sign while paused, while the first-run setup isn't done
// and while recording can't go on, with the reason in its tip.
// Left click opens the window; right click has the menu. Icons 1-3 come from rekodr.rc (app, recording, paused).

#define WM_APP_TRAY (WM_APP + 2)

enum TrayCommand : u32 { TRAY_OPEN = 1, TRAY_SAVE, TRAY_PAUSE, TRAY_FOLDER, TRAY_QUIT };

// What the menu's Save clip does: the first save hotkey's tap length, else 30 s. `label` is its menu text,
// "Save clip (30 s)".
static void tray_save(const Config &c, char *action, i32 action_cap, wchar_t *label, i32 label_cap)
{
    snprintf(action, action_cap, "save 30s");
    for (i32 i = 0; i < c.hotkey_count; i++)
        if (!strncmp(c.hotkeys[i].action.s, "save ", 5)) {
            snprintf(action, action_cap, "%s", c.hotkeys[i].action.s);
            break;
        }
    char *end = 0;
    f64 v = strtod(action + 5, &end);
    const wchar_t *unit = *end == 'h' ? L"h" : *end == 'm' ? L"min" : L"s";
    swprintf(label, label_cap, L"Save clip (%g %s)", v, unit);
}

static UINT g_taskbar_created; // Explorer restarted: add the icon again

// What the tray says of the recording: its icon (rekodr.rc's 2 or 3) and tip, the menu's line for it with the command
// that line runs, and whether Save clip can be picked. Nothing is recorded until the first-run setup is done, so till
// then it says that, and its line goes to the setup, at the page it was left on. A setup run again changes nothing.
// `why` is what keeps it from recording while it should (tray_trouble), empty when nothing does; recording is still on
// then, so the line stops it.
struct TrayState {
    i32            icon;
    wchar_t        tip[128]; // as long as Windows takes one
    const wchar_t *line;
    const char    *command;
    bool           can_save;
};
static TrayState tray_state(bool setup_done, bool paused, const char *why)
{
    if (!setup_done) return {3, L"" APP_NAME " (finish the setup to record)", L"Finish setup", "open", false};
    if (paused) return {3, L"" APP_NAME " (not recording)", L"Start recording", "toggle", true};
    if (!why[0]) return {2, L"" APP_NAME, L"Stop recording", "toggle", true};
    TrayState st = {3, L"" APP_NAME " (not recording: ", L"Stop recording", "toggle", true};
    wchar_t w[256];
    utf8_to_wide(why, w, COUNT(w));
    size_t n = wcslen(st.tip), room = COUNT(st.tip) - n - 2; // for ) and the end
    if (wcslen(w) > room) {
        size_t cut = room - 3;
        if (IS_HIGH_SURROGATE(w[cut - 1])) cut--;
        wcscpy_s(w + cut, COUNT(w) - cut, L"...");
    }
    swprintf(st.tip + n, COUNT(st.tip) - n, L"%ls)", w);
    return st;
}

// Recording that should go on and doesn't, with an error that says why. It's told once it has lasted: a new run, a
// resolution change, a driver reset and a recorder started again all stop it for some seconds, and the icon doesn't
// change for those. Once told it stays so until recording goes on, or isn't meant to. The time the PC slept, or main
// stood still, isn't counted.
static const u64 TRAY_TROUBLE_MS = 30000, TRAY_TROUBLE_LATE_MS = 6000;
struct TrayTrouble {
    u64  since, seen; // GetTickCount64 of its first tick and of the last one; 0 = none
    bool told;
};

// Once a second: `failing` is whether recording should go on and doesn't. True while the tray says so.
static bool tray_trouble(TrayTrouble *t, bool failing, u64 now)
{
    if (!failing) {
        *t = {};
        return false;
    }
    if (!t->since || now - t->seen > TRAY_TROUBLE_LATE_MS) t->since = now;
    t->seen = now;
    if (now - t->since >= TRAY_TROUBLE_MS) t->told = true;
    return t->told;
}

// Whether recording should go on and doesn't, with the reason known. Off by the player, waiting for a game (Games
// only) and before the setup is done it isn't meant to; with the screen locked the recorder waits without an error.
static bool tray_failing(const Recorder &r, bool setup_done, bool waiting)
{
    return setup_done && !r.paused && !waiting && !r.recording && r.last_error.s[0];
}

static TrayTrouble g_tray_trouble;

static TrayState tray_now()
{
    const Recorder &r = g_app.recorder;
    return tray_state(g_app.config.setup_done, r.paused, g_tray_trouble.told ? r.last_error.s : "");
}

// A test copy run off screen (REKODR_MONITOR=off) has no tray icon, so nothing of it shows on the taskbar. The dev
// window and other test copies keep theirs.
static bool tray_hidden() { return off_screen(); }

static wchar_t g_tray_tip[128]; // the tip it has
static void tray_update(HWND hwnd, bool add)
{
    if (tray_hidden()) return;
    NOTIFYICONDATAW n = {sizeof n};
    n.hWnd = hwnd;
    n.uID = 1;
    n.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP;
    n.uCallbackMessage = WM_APP_TRAY;
    TrayState st = tray_now();
    wcscpy_s(g_tray_tip, st.tip);
    n.hIcon = (HICON)LoadImageW(GetModuleHandleW(0), MAKEINTRESOURCEW(st.icon), IMAGE_ICON,
                                GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    wcscpy_s(n.szTip, st.tip);
    if (add) {
        Shell_NotifyIconW(NIM_ADD, &n);
        n.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &n);
    } else {
        Shell_NotifyIconW(NIM_MODIFY, &n);
    }
    if (n.hIcon) DestroyIcon(n.hIcon);
}

// Once a second: what the tray says follows whether recording goes on
static void tray_tick(HWND hwnd)
{
    bool told = g_tray_trouble.told;
    tray_trouble(&g_tray_trouble, tray_failing(g_app.recorder, g_app.config.setup_done, keep_waiting()),
                 GetTickCount64());
    if (g_tray_trouble.told != told)
        log_line("tray: %s%s", told ? "recording goes on, or isn't meant to" : "not recording: ",
                 told ? "" : g_app.recorder.last_error.s);
    if (wcscmp(g_tray_tip, tray_now().tip)) tray_update(hwnd, false);
}

static void tray_init(HWND hwnd)
{
    g_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    tray_update(hwnd, true);
}

static void tray_remove(HWND hwnd)
{
    NOTIFYICONDATAW n = {sizeof n};
    n.hWnd = hwnd;
    n.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &n);
}

// Returns the command the menu picked as text (empty if none), for run_command.
static void tray_menu(HWND hwnd, char *command, i32 command_size)
{
    command[0] = 0;
    HMENU menu = CreatePopupMenu();
    char save[64];
    wchar_t save_label[64];
    tray_save(g_app.config, save, sizeof save, save_label, COUNT(save_label));
    AppendMenuW(menu, MF_STRING, TRAY_OPEN, L"Open " APP_NAME);
    TrayState st = tray_now();
    AppendMenuW(menu, MF_STRING | (st.can_save ? 0 : MF_GRAYED), TRAY_SAVE, save_label);
    AppendMenuW(menu, MF_STRING, TRAY_PAUSE, st.line);
    AppendMenuW(menu, MF_STRING, TRAY_FOLDER, L"Open clips folder");
    AppendMenuW(menu, MF_SEPARATOR, 0, 0);
    AppendMenuW(menu, MF_STRING, TRAY_QUIT, L"Quit");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd); // so the menu closes when clicking elsewhere
    u32 cmd;
    {
        DiagModal modal;
        cmd = (u32)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, 0);
    }
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    switch (cmd) {
    case TRAY_OPEN: snprintf(command, command_size, "open"); break;
    case TRAY_SAVE: snprintf(command, command_size, "%s", save); break;
    case TRAY_PAUSE: snprintf(command, command_size, "%s", st.command); break;
    case TRAY_FOLDER: snprintf(command, command_size, "folder"); break;
    case TRAY_QUIT: snprintf(command, command_size, "quit"); break;
    default: break;
    }
}
