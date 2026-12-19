// The tray icon: red dot while recording, grey with a pause sign while paused or the first-run setup isn't done.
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
struct TrayState {
    i32            icon;
    const wchar_t *tip, *line;
    const char    *command;
    bool           can_save;
};
static TrayState tray_state(bool setup_done, bool paused)
{
    if (!setup_done) return {3, L"" APP_NAME " (finish the setup to record)", L"Finish setup", "open", false};
    if (paused) return {3, L"" APP_NAME " (not recording)", L"Start recording", "toggle", true};
    return {2, L"" APP_NAME, L"Stop recording", "toggle", true};
}

// A test copy run off screen (REKODR_MONITOR=off) has no tray icon, so nothing of it shows on the taskbar. The dev
// window and other test copies keep theirs.
static bool tray_hidden() { return off_screen(); }

static void tray_update(HWND hwnd, bool add)
{
    if (tray_hidden()) return;
    NOTIFYICONDATAW n = {sizeof n};
    n.hWnd = hwnd;
    n.uID = 1;
    n.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP;
    n.uCallbackMessage = WM_APP_TRAY;
    TrayState st = tray_state(g_app.config.setup_done, g_app.recorder.paused);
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
    TrayState st = tray_state(g_app.config.setup_done, g_app.recorder.paused);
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
