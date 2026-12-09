// Startup, the single instance, commands and the main loop.
//
// `rekodr.exe` with no arguments starts Rekodr (or opens the window of the copy already running).
// `rekodr.exe <command>` hands the command to the running copy as WM_COPYDATA and exits; Stream Deck keys use
// this. With no running copy only `open` starts Rekodr; any other command exits without starting it, and `save`
// plays the Failed sound first: there's no buffer to save from.
//
// Commands: open | timeline | options | save <length> | pause | resume | toggle | folder | quit | dev [off] |
// streamdeck-install
//
// `rekodr.exe record` is the recorder role (record.cpp), which this copy starts and keeps running.

#define COPYDATA_COMMAND 0x4B424C43 // "CLBK"

static const wchar_t *MSG_CLASS = L"rekodr.msg";

#define TIMER_TICK 1 // once a second on the main thread, for anything that checks the clock
#define TIMER_HOLD 2 // while a hotkey with a hold action is down: tap or hold

// Run on the main thread for every command, whatever it came from.
static void run_command(const char *text)
{
    char cmd[512];
    str_set(cmd, text);
    char *arg = strchr(cmd, ' ');
    if (arg) *arg++ = 0;
    else arg = cmd + strlen(cmd);
    arg = trim(arg);
    DEV_LOG("main: command \"%s\"", text);

    if (!*cmd || !strcmp(cmd, "open")) ui_show(SCREEN_LIBRARY);
    else if (!strcmp(cmd, "timeline")) ui_show(SCREEN_TIMELINE);
    else if (!strcmp(cmd, "quick")) timeline_quick(); // the live timeline with the last 30 s picked
    else if (!strcmp(cmd, "options")) ui_show(SCREEN_OPTIONS);
    else if (!strcmp(cmd, "edit") && *arg) { // edit <path>: a saved file in the editor
        ui_show(SCREEN_EDITOR);
        editor_open_file(arg);
    }
    else if (!strcmp(cmd, "link") && *arg) {
        // link [host] <path>: shares a file as a link, on the host if one is named (bucket or an uploader's
        // name), else where Share's rule sends it; the log gets the address
        char host[64] = "";
        const char *path = arg;
        if (const char *sp = strchr(arg, ' ')) { // a host is one plain word: no \ / : or .
            size_t n = sp - arg;
            if (!memchr(arg, '\\', n) && !memchr(arg, '/', n) && !memchr(arg, ':', n) && !memchr(arg, '.', n)) {
                snprintf(host, sizeof host, "%.*s", (int)(sp - arg), arg);
                path = sp + 1;
            }
        }
        wchar_t w[MAX_PATH];
        utf8_to_wide(path, w, MAX_PATH);
        if (!r2_share_file(w, "", "", 0, 0, 0, host[0] ? host : 0)) log_line("link: every link job is busy");
    }
    else if (!strcmp(cmd, "open-in") && *arg && g_app.ui.screen == SCREEN_EDITOR) { // open-in <name>: the editor's clip in
        Editor &ed = g_app.editor;                                            // the video editor whose name starts so
        for (i32 i = 0; i < open_with_count(); i++) {
            if (_strnicmp(g_open_with[i].name, arg, strlen(arg))) continue;
            if (g_open_with[i].xml) ed_open_in(i);
            else {
                ed_save_record();
                ed.result_error = !open_with(i, ed.item, ed.result, sizeof ed.result);
            }
            break;
        }
    }
    else if (!strcmp(cmd, "save")) {
        i64 from_us, to_us;
        i32 range = parse_range_us(arg, &from_us, &to_us);
        if (range > 0) save_exact(from_us, to_us);
        else if (range < 0) {
            log_line("save: \"%s\" isn't a range (try save <from> <to> in Unix seconds)", arg);
            pipe_saved(SAVE_CLIP, false, "that isn't a range (try save <from> <to> in Unix seconds)");
        } else {
            i64 secs = parse_length_secs(*arg ? arg : "30s");
            if (secs <= 0) log_line("save: \"%s\" isn't a length (try 30s, 2m, 1h)", arg);
            else save_last(secs);
        }
    } else if (!strcmp(cmd, "session")) { // session <from> <to> in Unix seconds: saved as a session
        i64 from_us, to_us;
        if (parse_range_us(arg, &from_us, &to_us) > 0) save_range(from_us, to_us, SAVE_SESSION, "");
        else log_line("session: \"%s\" isn't a range (try session <from> <to> in Unix seconds)", arg);
    } else if (!strcmp(cmd, "session-save")) { // session-save <id>: an unsaved session saved, as its Save does
        sessions_save((u32)strtoul(arg, 0, 10));
    } else if (!strcmp(cmd, "pause") || !strcmp(cmd, "resume") || !strcmp(cmd, "toggle")) {
        bool pause = !strcmp(cmd, "pause") ? true : !strcmp(cmd, "resume") ? false : !g_app.recorder.paused;
        if (pause != g_app.recorder.paused) sound_event(pause ? SOUND_RECORDING_OFF : SOUND_RECORDING_ON);
        if (pause && !g_app.recorder.paused) sessions_pause();
        recorder_set_paused(pause);
        tray_update(g_app.msg_hwnd, false);
        ui_wake();
    } else if (!strcmp(cmd, "mark")) { // mark [<colour>] [<note>] | mark ask: a marker at this moment
        marker_command(arg);
    } else if (!strcmp(cmd, "folder")) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        Path dir = save_clips_dir(g_app.config.save_dir, t.wYear);
        if (GetFileAttributesW(dir.s) == INVALID_FILE_ATTRIBUTES) dir = g_app.config.save_dir;
        ShellExecuteW(0, L"open", dir.s, 0, 0, SW_SHOWNORMAL);
    } else if (!strcmp(cmd, "dev")) { // the detailed log on (`dev`) or off (`dev off`), kept in the settings
        bool on = strcmp(arg, "off") != 0;
        g_app.config.dev_log = on;
        g_dev = on || dev_env();
        config_save(g_app.config, g_app.paths);
        log_line("main: detailed log %s", g_dev ? "on" : "off");
        ui_wake();
    } else if (!strcmp(cmd, "show")) { // show <page>: a page or tab by name, for screenshots and Stream Deck keys
        Library &lib = g_app.library;
        g_app.ui.help_close = true;
        // The setup covers every page; the privacy policy opens over it
        if (g_app.ui.setup_open && !starts_with(arg, "setup") && strcmp(arg, "privacy")) setup_finish("left for another page");
        if (!strcmp(arg, "clips") || !strcmp(arg, "sessions")) {
            library_close_player();
            ui_show(SCREEN_LIBRARY);
            lib_set_view(!strcmp(arg, "clips") ? LIB_CLIPS : LIB_SESSIONS);
        } else if (!strcmp(arg, "player") || !strcmp(arg, "share-menu") || !strcmp(arg, "frame-menu")) {
            // the newest clip playing, [its Share menu, or paused, zoomed in 2x and the picture's menu open]
            ui_show(SCREEN_LIBRARY);
            if (lib.shown_count > 0) library_play(lib.items[lib.shown[0]]);
            g_lib_share_ask = !strcmp(arg, "share-menu");
            g_lib_frame_ask = !strcmp(arg, "frame-menu");
        } else if (!strcmp(arg, "timeline")) ui_show(SCREEN_TIMELINE);
        else if (starts_with(arg, "timeline-at")) { // timeline-at <from> <to> [<marker>]: the timeline showing
            // [from, to] (Unix seconds), [with the note of the marker made at <marker> (microseconds) open, or its crowd's list]
            long long from = 0, to = 0, mark = 0;
            if (sscanf(arg + 11, "%lld %lld %lld", &from, &to, &mark) >= 2 && to > from) {
                ui_show(SCREEN_TIMELINE);
                g_app.timeline.follow = false;
                g_app.timeline.view_end_us = to * 1000000;
                g_app.timeline.view_span_us = (to - from) * 1000000;
                g_tl_mark_show = mark;
            }
        }
        else if (!strcmp(arg, "erase")) { // the timeline with 20 s selected and its Delete footage confirm
            ui_show(SCREEN_TIMELINE);
            g_app.timeline.sel_out = now_us() - 5000000;
            g_app.timeline.sel_in = g_app.timeline.sel_out - 20000000;
            g_app.timeline.erase_ask = true;
        }
        else if (!strcmp(arg, "session") || !strcmp(arg, "session-sound")) { // the timeline's session dialog[, its
            ui_show(SCREEN_TIMELINE);                                         // sound unfolded]
            g_tl_session_show = !strcmp(arg, "session-sound") ? 2 : 1;
        }
        else if (!strcmp(arg, "edit") || !strcmp(arg, "share")) g_app.editor.tab = !strcmp(arg, "share");
        else if (!strcmp(arg, "open-in")) { // the editor's Edit tab, scrolled to OPEN IN
            g_app.editor.tab = 0;
            g_ed_show_open_in = true;
        }
        else if (!strcmp(arg, "list") || !strcmp(arg, "list-collapsed")) // the library's list on the left, or its rail
            g_app.config.games_collapsed = !strcmp(arg, "list-collapsed");
        else if (!strcmp(arg, "delete")) g_show_dialog = 1; // the first card's Delete dialog
        else if (!strcmp(arg, "card-menu") && lib.shown_count > 0) { // the first card's menu
            lib.target = lib.items[lib.shown[0]];
            lib.open_menu = true;
        }
        else if (!strcmp(arg, "sound")) g_lib_sound_show = true; // the player's sound menu
        else if (!strcmp(arg, "comment") && lib.shown_count > 0) lib_comment_open(lib.items[lib.shown[0]]); // its Comment
        else if (!strcmp(arg, "tags") && lib.shown_count > 0) lib_tags_open(lib.items[lib.shown[0]]); // its Tags
        else if (starts_with(arg, "select")) { // select <n>: the first n cards selected, with the selection bar
            ui_show(SCREEN_LIBRARY);
            lib_sel_clear();
            for (i32 i = 0; i < atoi(trim(arg + 6)) && i < lib.shown_count; i++) lib_sel_set(lib.items[lib.shown[i]].key, true);
            if (lib.selected_count) lib.select_anchor = lib.items[lib.shown[0]].key;
        }
        else if (!strcmp(arg, "note")) lib_note(false, "Compressing for upload Minecraft 2026-11-21 20-14-03"); // the Library's note
        else if (starts_with(arg, "session-toast")) { // session-toast [<more>]: Session ended for a made-up session
            Session s = {};
            str_set(s.name, "Minecraft");
            s.end_us = now_us();
            s.start_us = s.end_us - (i64)(83 * 60e6);
            toast_session(s, atoi(trim(arg + 13)));
        }
        else if (starts_with(arg, "saved-toast")) { // saved-toast [small|session] [<game>]: Clip saved (Session
            // saved) for a made-up clip of the game, Minecraft when none is named
            char *rest = trim(arg + 11);
            bool brief = starts_with(rest, "small"), session = starts_with(rest, "session");
            if (brief || session) rest = trim(rest + (brief ? 5 : 7));
            const char *game = rest[0] ? rest : "Minecraft";
            char path[MAX_PATH];
            snprintf(path, sizeof path, "C:\\Clips\\%s 2026-11-21 20-14-03.mp4", game);
            toast_saved_show(session ? SAVE_SESSION : SAVE_CLIP, path, brief, game);
        }
        else if (starts_with(arg, "delete-folder")) { // on the list of folders, which it belongs to
            g_app.config.side_folders = true;
            g_app.config.games_collapsed = false;
            g_show_dialog = strstr(arg, "ticked") ? 3 : 2;
        }
        else if (!strcmp(arg, "game-settings")) { // Apps with the first game's Recording settings open
            ui_show(SCREEN_OPTIONS);
            g_app.options.tab = OPT_APPS;
            g_opt_show_game = true;
        }
        else if (!strcmp(arg, "audio")) { // Recording, scrolled to its Audio
            ui_show(SCREEN_OPTIONS);
            g_app.options.tab = OPT_RECORDING;
            g_opt_show_audio = true;
        }
        else if (starts_with(arg, "game")) { // game [<text>]: the editor's game picker, with <text> typed
            g_app.editor.tab = 0;
            str_set(g_game_pick_typed, trim(arg + 4));
            g_game_pick_show = true;
        }
        else if (!strcmp(arg, "help")) { g_app.ui.help_open = true; g_app.ui.help_close = false; }
        else if (!strcmp(arg, "news")) g_app.ui.news_open = g_app.ui.news_since = true; // What's new since seen_version
        else if (!strcmp(arg, "privacy")) g_app.ui.privacy_open = true; // the privacy policy
        else if (!strcmp(arg, "cloudflare") || starts_with(arg, "cloudflare-r2-")) {
            // Integrations, scrolled to Cloudflare's Advanced rows, open; cloudflare-r2-off signed in to an account
            // without R2, -on (a test copy) as R2 turns on, -starting with the Worker's address not answering yet
            ui_show(SCREEN_OPTIONS);
            g_app.options.tab = OPT_INTEGRATIONS;
            g_opt_show_r2 = true;
            if (arg[10]) r2_off_show(arg + 14);
        }
        else if (!strcmp(arg, "cloudflare-demo") && is_test_copy()) {
            // A test copy only: Integrations as if signed in to Cloudflare, with made-up usage and links, in memory
            // only (the history file isn't written), for screenshots of the signed-in Cloudflare card
            Config &c = g_app.config;
            str_set(c.r2_account, "demo");
            str_set(c.r2_access_key, "demo");
            str_set(c.r2_bucket, "rekodr");
            str_set(c.r2_public_url, "https://rekodr.demo.workers.dev");
            static const char *const titles[] = {"Ace on Mirage", "Clutch 1v3", "Ragdoll", "Last circle", "Team wipe"};
            static const i64 sizes[] = {420000000, 900000000, 260000000, 1300000000, 700000000};
            i64 now = now_us();
            AcquireSRWLockExclusive(&g_r2.lock);
            r2_load_locked();
            g_r2.signed_in = g_r2.has_token = 1;
            g_r2.usage_us = g_r2.usage_asked_us = now;
            g_r2.fetched = {};
            g_r2.fetched.bytes = 3580000000;
            g_r2.fetched.account_bytes = 4200000000;
            g_r2.fetched.class_a = 1200;
            g_r2.fetched.class_b = 1840000;
            g_r2.fetched.account_reads = 1840000;
            g_r2.fetched.worker_requests = g_r2.fetched.rekodr_requests = 21500;
            for (i32 i = 0; i < COUNT(titles) && g_r2.count < R2_MAX_SHARES; i++) {
                R2Share &sh = g_r2.shares[g_r2.count++];
                sh = {};
                snprintf(sh.key, sizeof sh.key, "rekodr/demo%d/clip.mp4", i);
                str_set(sh.title, titles[i]);
                str_set(sh.game, "Counter-Strike 2");
                sh.bytes = sizes[i];
                sh.uploaded_us = now - (i64)(COUNT(titles) - i) * 86400ll * 1000000;
                sh.version = 1;
                sh.host = HOST_R2;
                sh.pinned = i == 1;
                sh.plays_today = sh.plays_month = sh.plays_24h = sh.views_month = -1;
            }
            ReleaseSRWLockExclusive(&g_r2.lock);
            ui_show(SCREEN_OPTIONS);
            g_app.options.tab = OPT_INTEGRATIONS;
            g_opt_show_r2 = true;
        }
        else if (!strcmp(arg, "rust")) { // Auto markers, scrolled to Rust's row
            ui_show(SCREEN_OPTIONS);
            g_app.options.tab = OPT_AUTOMARKS;
            g_opt_show_rust = true;
        }
        else if (!strcmp(arg, "folders")) { // General, scrolled to its Folders
            ui_show(SCREEN_OPTIONS);
            g_app.options.tab = OPT_GENERAL;
            g_opt_show_folders = true;
        }
        else if (starts_with(arg, "old-buffer")) { // old-buffer[-delete|-use]: Folders, the first old buffer's Delete
            ui_show(SCREEN_OPTIONS);                // as a draft, or its confirm
            g_app.options.tab = OPT_GENERAL;
            g_opt_show_folders = true;
            g_ob_show = !strcmp(arg, "old-buffer-delete") ? 2 : !strcmp(arg, "old-buffer-use") ? 3 : 1;
        }
        else if (!strcmp(arg, "startup") || !strcmp(arg, "reset-settings")) { // General, scrolled to its Startup;
            ui_show(SCREEN_OPTIONS);                                          // reset-settings: Reset all settings'
            g_app.options.tab = OPT_GENERAL;                                  // confirm open
            g_opt_show_startup = true;
            g_opt_show_reset = !strcmp(arg, "reset-settings");
        }
        else if (!strcmp(arg, "setup") || starts_with(arg, "setup-key") || starts_with(arg, "setup-folder") ||
                 !strcmp(arg, "setup-detection") || !strcmp(arg, "setup-development") ||
                 starts_with(arg, "setup-sharing")) {
            // the first-run setup, at its first page (setup-key: with the clip key waiting for keys, setup-key-hover:
            // as under the mouse, setup-key-units: with the length's units open, setup-key-tip: with the example
            // tooltip under its card), its folder, game detection, development or sharing page;
            // setup-sharing-address with the links' address window for a made-up name (-free, -taken, -checking,
            // -error: a test copy's made-up check of a typed name), setup-sharing-r2-off as
            // for an account without R2, setup-sharing-hover-<1|2> with its left or right card as under the mouse; in a
            // test copy
            // setup-folder-drives-<n> shows n made-up drives
            ui_show(SCREEN_LIBRARY);
            g_app.ui.setup_open = true;
            g_setup_page = !arg[5] || arg[6] == 'k' ? SETUP_WELCOME : arg[6] == 'f' ? SETUP_FOLDER
                         : arg[6] == 's'            ? SETUP_SHARING
                         : arg[8] == 'v'            ? SETUP_DEVELOPMENT
                                                    : SETUP_DETECTION;
            g_setup_key_ask = !strcmp(arg, "setup-key");
            g_setup_key_hover_show = !strcmp(arg, "setup-key-hover");
            g_setup_tip_show = !strcmp(arg, "setup-key-tip");
            if (!strcmp(arg, "setup-key-units")) g_opt_open_combo = "##setupunit";
            if (starts_with(arg, "setup-folder-drives-") && is_test_copy()) setup_drives_fake(atoi(arg + 20));
            g_setup_share_hover_show = starts_with(arg, "setup-sharing-hover-") ? atoi(arg + 20) : 0;
            if (starts_with(arg, "setup-sharing-address")) {
                r2_address_ask(true, "k3x9q2v7m1", false, true); // as setup's, its setup waiting for the name
                if (is_test_copy()) r2_off_show("busy"); // as a sign-in's setup does behind it
                str_set(g_r2_address_demo, arg[21] == '-' ? arg + 22 : "");
            }
            if (starts_with(arg, "setup-sharing-r2-")) r2_off_show(arg + 17); // as cloudflare-r2-...
        }
        else if (!strcmp(arg, "art-games") || !strcmp(arg, "hotkey-games")) { // General's Game art report, or Hotkeys,
            ui_show(SCREEN_OPTIONS);                                          // with its list of games open
            bool art = arg[0] == 'a';
            g_app.options.tab = art ? OPT_GENERAL : OPT_HOTKEYS;
            g_app.options.find[0] = 0;
            g_opt_open_combo = art ? "##artgame" : "##game";
        }
        else if (starts_with(arg, "search ")) { // search <words>: Options with the settings search showing what matches
            ui_show(SCREEN_OPTIONS);
            str_set(g_app.options.find, arg + 7);
        }
        else {
            static const char *const tabs[OPT_TAB_COUNT] = {"apps", "recording", "hotkeys", "integrations", "auto-markers", "general"};
            i32 t = -1;
            for (i32 i = 0; i < COUNT(tabs); i++)
                if (!strcmp(arg, tabs[i])) t = i;
            if (t >= 0) {
                ui_show(SCREEN_OPTIONS);
                g_app.options.tab = t;
                g_app.options.find[0] = 0;
                g_opt_top = true;
            } else log_line("show: no page \"%s\" (clips, sessions, player, share-menu, timeline, timeline-at, edit, share, game, list, list-collapsed, delete, delete-folder, comment, tags, session-toast, saved-toast, note, free-links, help, news, privacy, folders, cloudflare, cloudflare-demo, rust, audio, apps, recording, hotkeys, hotkey-games, integrations, auto-markers, general, art-games, search <words>, game-settings, setup, setup-key, setup-key-hover, setup-folder, setup-folder-drives-<n>, setup-detection, setup-development, setup-sharing, setup-sharing-address, setup-sharing-r2-off, setup-sharing-hover-<1|2>, cloudflare-r2-off)", arg);
        }
        ui_wake();
    } else if (!strcmp(cmd, "sign-out")) { // as Options' Sign out: the key at Cloudflare deleted, the account forgotten
        r2_sign_out();
    } else if (!strcmp(cmd, "gsi-dump")) {
        automarks_gsi_dump();
    } else if (!strcmp(cmd, "streamdeck-install")) { // as Options' Install keys, with what it found in the log
        Path sd = {}, opener = {};
        bool have = streamdeck_exe(&sd), opens = streamdeck_opener(&opener);
        log_line("streamdeck-install: app %ls, opens plugin files: %ls, plugged in: %s", have ? sd.s : L"none",
                 opens ? opener.s : L"nothing", streamdeck_plugged_in() ? "yes" : "no");
        char msg[160];
        bool ok = streamdeck_install(msg, sizeof msg);
        log_line("streamdeck-install: %s%s", ok ? "" : "failed: ", msg);
    } else if (!strcmp(cmd, "quit")) {
        g_app.quitting = true;
        PostQuitMessage(0);
    } else {
        log_line("main: unknown command \"%s\"", text);
    }
    pipe_publish();
}

static void hotkey_run(const char *action)
{
    run_command(!strcmp(action, "timeline") ? "quick" : action); // from a game: quick save
}

// The hotkey whose keys are down, while it's not yet known whether it's a tap or a hold.
static struct { i32 index = -1; u64 since; HotkeyKeys keys; } g_hotkey_hold;

static void hotkey_pressed(HWND hwnd, i32 i)
{
    const Hotkey &h = g_app.config.hotkeys[i];
    if (g_hotkey_hold.index >= 0) return; // still telling the last press apart
    if (!h.hold.s[0] || !hotkey_parse(h.keys.s, &g_hotkey_hold.keys)) {
        hotkey_run(h.action.s);
        return;
    }
    g_hotkey_hold.index = i;
    g_hotkey_hold.since = GetTickCount64();
    SetTimer(hwnd, TIMER_HOLD, 15, 0);
}

static void hotkey_hold_tick(HWND hwnd)
{
    i32 i = g_hotkey_hold.index;
    HoldVerdict v = i < 0 || i >= g_app.config.hotkey_count
                        ? HOLD_TAP
                        : hotkey_hold_verdict(hotkey_down(g_hotkey_hold.keys), GetTickCount64() - g_hotkey_hold.since);
    if (v == HOLD_WAIT) return;
    KillTimer(hwnd, TIMER_HOLD);
    g_hotkey_hold.index = -1;
    if (i < 0 || i >= g_app.config.hotkey_count) return;
    const Hotkey &h = g_app.config.hotkeys[i];
    log_line("main: hotkey %s %s", h.keys.s, v == HOLD_HELD ? "held" : "tapped");
    hotkey_run(v == HOLD_HELD ? h.hold.s : h.action.s);
}

static void handle_event(const Event &e)
{
    switch (e.kind) {
    case EV_COMMAND: run_command(e.text); break;
    case EV_LOG: log_line("%s", e.text); break;
    case EV_RECORDER: recorder_on_event(e); break;
    case EV_AUDIO: audio_on_event(e); break;
    case EV_SAVE: save_on_event(e); editor_on_save_event(e); library_on_save_event(e); r2_on_save_event(e);
        telemetry_on_save(e); break;
    case EV_LIBRARY: library_on_event(e); break;
    case EV_TIMELINE: timeline_on_event(e); break;
    case EV_ERASE: timeline_on_erase(e); break;
    case EV_MARKER: { // text: the note, and a tab and the detail when it has one
        char note[sizeof e.text];
        str_set(note, e.text);
        char *tab = strchr(note, '\t');
        if (tab) *tab++ = 0;
        markers_add_late(e.a, (u8)e.b, note, tab);
        ui_wake();
        break;
    }
    case EV_GAMEDB:
        if (e.a == GAMEDB_EMOJI) r2_emoji_changed(e.text);
        else gamedb_on_event(e);
        break;
    case EV_R2: r2_on_event(e); library_r2_event(); break;
    default: break;
    }
    pipe_publish();
    ui_wake();
}

// The buffer's drive, checked once a second: recording moves to the default folder while it is missing and back
// when it returns (config_buffer_follow).
static void buffer_follow_tick()
{
    if (!config_buffer_follow(&g_app.config, config_default_buffer_dir(g_app.paths), buffer_drive_present)) return;
    recorder_settings_changed();
    audio_config_changed();
}

static LRESULT msg_wndproc_body(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_TIMER:
        if (wp == TIMER_TICK) {
            buffer_follow_tick();
            bm_tick();
            ob_tick();
            sessions_tick();
            timeline_tick();
            backup_tick();
            r2_tick();
            telemetry_tick();
            render_tick();
            webcam_tick();
            plugins_tick();
            pipe_publish();
        }
        if (wp == TIMER_HOLD) hotkey_hold_tick(hwnd);
        return 0;
    case WM_APP_EVENT: {
        Event e;
        while (event_take(&e)) handle_event(e);
        return 0;
    }
    case WM_COPYDATA: {
        COPYDATASTRUCT *cd = (COPYDATASTRUCT *)lp;
        if (cd->dwData != COPYDATA_COMMAND || cd->cbData == 0 || cd->cbData > 4096) return FALSE;
        char text[1024] = {};
        memcpy(text, cd->lpData, cd->cbData < sizeof text - 1 ? cd->cbData : sizeof text - 1);
        run_command(text);
        return TRUE;
    }
    case WM_HOTKEY: {
        i32 i = (i32)wp - 1;
        DEV_LOG("main: hotkey %d", i);
        if (i >= 0 && i < g_app.config.hotkey_count) hotkey_pressed(hwnd, i);
        return 0;
    }
    case WM_APP_TRAY:
        switch (LOWORD(lp)) {
        case NIN_SELECT:
        case NIN_KEYSELECT: run_command("open"); break;
        case WM_CONTEXTMENU: {
            char command[64];
            tray_menu(hwnd, command, sizeof command);
            if (command[0]) run_command(command);
            break;
        }
        }
        return 0;
    }
    if (msg == g_taskbar_created && msg != 0) {
        tray_update(hwnd, true);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Sleep and the end of the Windows session are told only to top-level windows: a hidden one of its own hears them,
// and the layers' held lines (the program in front) end then, not where Rekodr next starts.
static LRESULT power_wndproc_body(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if ((msg == WM_POWERBROADCAST && wp == PBT_APMSUSPEND) || msg == WM_QUERYENDSESSION || (msg == WM_ENDSESSION && wp))
        layers_close_held(now_us());
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------------------------------------------
// Crashes: a log line, a minidump, the stack, and then Rekodr starts itself again. (Windows' own restart,
// RegisterApplicationRestart, only acts on crashes that reach Windows Error Reporting; this handler ends the
// process first.) The new copy is told the old one's pid in REKODR_AFTER_CRASH and waits for it to be gone. A
// copy that was itself a restart and crashes within a minute is not restarted, so a crash at startup can't loop.
// A copy an update started that crashes within a minute restarts as the version before it (update_rollback).

static u64  g_started_ms;
static bool g_after_crash; // this copy was started by a crashing one

static void restart_after_crash()
{
    static volatile LONG once;
    if (InterlockedExchange(&once, 1)) return;
    bool rolled_back = update_rollback(); // a new version that crashed straight away: the one before it restarts
    if (g_app.quitting) return;
    if (!rolled_back && g_after_crash && GetTickCount64() - g_started_ms < 60000) {
        log_line("main: not restarting: this copy was started after a crash and ran for under a minute");
        return;
    }
    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 16], pid[16];
    GetModuleFileNameW(0, exe, MAX_PATH);
    swprintf(pid, COUNT(pid), L"%lu", GetCurrentProcessId());
    SetEnvironmentVariableW(L"REKODR_AFTER_CRASH", pid);
    swprintf(cmd, COUNT(cmd), L"\"%s\"%s", exe, g_app.ui.shown ? L" open" : L""); // the window comes back if it was open
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(exe, cmd, 0, 0, FALSE, 0, 0, 0, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        log_line("main: restarting Rekodr (pid %lu)", pi.dwProcessId);
    } else {
        log_line("main: couldn't restart Rekodr (%lu)", GetLastError());
    }
}

static LONG WINAPI on_crash(EXCEPTION_POINTERS *info)
{
    u32 code = (u32)info->ExceptionRecord->ExceptionCode;
    log_line("main: crashed (0x%08x at %p) on thread %lu", code, info->ExceptionRecord->ExceptionAddress,
             GetCurrentThreadId());
    Path dump = diag_dump(info, L"crash");
    log_line("dump: %ls", dump.s);
    if (code != EXCEPTION_STACK_OVERFLOW) { // no stack left to walk with
        log_line("main: it was at:");
        diag_log_stack(GetCurrentThread(), *info->ContextRecord, false);
    }
    log_flush(); // before the new copy starts adding to the same log
    diag_report(info, L"crash");
    restart_after_crash();
    log_flush();
    return EXCEPTION_EXECUTE_HANDLER;
}

// ---------------------------------------------------------------------------------------------------------------

// The command line after the exe name, as UTF-8 ("save 30s").
static void command_from_args(char *out, i32 out_size)
{
    out[0] = 0;
    i32 argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (i32 i = 1; i < argc; i++) {
        char part[512];
        wide_to_utf8(argv[i], part, sizeof part);
        if (i > 1) strncat_s(out, out_size, " ", _TRUNCATE);
        strncat_s(out, out_size, part, _TRUNCATE);
    }
    LocalFree(argv);
}

// Whether a command starts Rekodr when no copy is running: only a plain start, or `open`.
static bool command_starts_app(const char *command)
{
    while (*command == ' ') command++;
    return !*command || !strcmp(command, "open") || !strncmp(command, "open ", 5);
}

// Sends the command to a running copy. Returns false if there isn't one.
static bool send_to_running(const char *command)
{
    HWND other = FindWindowExW(HWND_MESSAGE, 0, MSG_CLASS, 0);
    if (!other) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(other, &pid);
    AllowSetForegroundWindow(pid); // so "open" can bring its window to the front
    const char *text = *command ? command : "open";
    COPYDATASTRUCT cd = {COPYDATA_COMMAND, (DWORD)strlen(text), (void *)text};
    DWORD_PTR result = 0;
    return SendMessageTimeoutW(other, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG, 5000, &result) != 0;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    // Started from tests.exe (REKODR_TEST) without a test home: it would be the real Rekodr, so it doesn't start
    if (GetEnvironmentVariableW(L"REKODR_TEST", 0, 0) && !test_home_hash()) return 1;
    setup_dll_dir();
    CoInitializeEx(0, COINIT_APARTMENTTHREADED);
    InitializeSRWLock(&g_log_lock);
    InitializeSRWLock(&g_events.lock);

    char command[1024];
    command_from_args(command, sizeof command);
    if (!strncmp(command, "record", 6) && (!command[6] || command[6] == ' ')) return record_main(command + 6);

    // Started by a copy that crashed: wait until it has gone, so its mutex, hotkeys and tray icon are free.
    g_started_ms = GetTickCount64();
    wchar_t after[16] = {};
    if (GetEnvironmentVariableW(L"REKODR_AFTER_CRASH", after, COUNT(after)) && after[0]) {
        g_after_crash = true;
        SetEnvironmentVariableW(L"REKODR_AFTER_CRASH", 0);
        HANDLE old = OpenProcess(SYNCHRONIZE, FALSE, wcstoul(after, 0, 10));
        if (old) {
            WaitForSingleObject(old, 10000);
            CloseHandle(old);
        }
    }

    // One Rekodr per user (per REKODR_HOME in development, so a test copy can run next to the real one)
    wchar_t mutex_name[MAX_PATH + 32] = L"Local\\rekodr.native";
    if (u32 h = test_home_hash()) {
        swprintf(mutex_name, COUNT(mutex_name), L"Local\\rekodr.native.%08x", h);
        // Per home too, so a command (quit) from one test copy never reaches another test copy.
        static wchar_t dev_class[64];
        swprintf(dev_class, COUNT(dev_class), L"rekodr.msg.dev.%08x", h);
        MSG_CLASS = dev_class;
    }
    // install, uninstall (install.cpp) and the export worker (export.cpp) run on their own, beside a Rekodr that's
    // running
    {
        i32 code = 0;
        if (install_command(command, MSG_CLASS, COPYDATA_COMMAND, &code)) return code;
        if (update_command(command, &code)) return code;
        if (export_command(command, &code)) return code;
    }
    update_wait_for_old(); // started by an update: the old copy is quitting
    HANDLE single = CreateMutexW(0, TRUE, mutex_name);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        for (i32 tries = 0; tries < 20; tries++) { // the running copy may still be starting
            if (send_to_running(command)) return 0;
            Sleep(250);
        }
        return 1;
    }
    if (!command_starts_app(command)) {
        if (!strncmp(command, "save", 4) && (!command[4] || command[4] == ' ')) {
            paths_init(&g_app.paths);
            config_load(&g_app.config, g_app.paths);
            const SoundPick &p = g_app.config.sounds[SOUND_FAILED];
            if (p.on) sound_play_pick(p.sound, p.own, true);
        }
        CloseHandle(single);
        return 1;
    }

    paths_init(&g_app.paths);
    proc_init();
    diag_init();
    SetUnhandledExceptionFilter(on_crash);
    // The C runtime's own fatal errors (abort, a bad argument to a CRT function, a pure virtual call) would end
    // the process with no log line and no dump: turn them into a crash the handler sees.
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    signal(SIGABRT, [](int) { log_line("main: abort() called"); __debugbreak(); });
    _set_invalid_parameter_handler([](const wchar_t *, const wchar_t *, const wchar_t *, unsigned, uintptr_t) {
        log_line("main: a C runtime function was given a bad argument");
        __debugbreak();
    });
    _set_purecall_handler([] { log_line("main: pure virtual call"); __debugbreak(); });
    if (!config_load(&g_app.config, g_app.paths)) {
        config_first_run(&g_app.config, g_app.paths);
        g_app.config.setup_done = false;
        config_save(g_app.config, g_app.paths);
    }
    if (store_folders_update(&g_app.config)) config_save(g_app.config, g_app.paths);
    config_buffer_follow(&g_app.config, config_default_buffer_dir(g_app.paths), buffer_drive_present);
    bm_known_add(g_app.config.buffer_want.s[0] ? g_app.config.buffer_want : g_app.config.buffer_dir);
    // The top bar offers What's new for versions after seen_version. A first start, or going back to an older
    // version, has nothing new to show.
    // The first start (a new install, or after Reset all settings) turns Start with Windows on, so the first-run
    // setup's switch starts on: a package's startup task, or the installed exe's Run value. A copy run from anywhere
    // else is left alone.
    if (!g_app.config.seen_version[0] && (app_packaged() || install_is_self())) startup_set(true);
    if (!g_app.config.seen_version[0] || version_cmp(REKODR_VERSION, g_app.config.seen_version) < 0) {
        str_set(g_app.config.seen_version, REKODR_VERSION);
        config_save(g_app.config, g_app.paths);
    }
    g_app.ui.setup_open = !g_app.config.setup_done;
    g_dev = g_app.config.dev_log || dev_env();
    {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(0, exe, MAX_PATH);
        log_line("main: starting: %ls, built %s %s, pid %lu%s%s", exe, __DATE__, __TIME__,
                 GetCurrentProcessId(), g_dev ? ", detailed log on" : "", g_after_crash ? ", restarted after a crash" : "");
    }
    update_cleanup(); // the copy an install or update moved aside
    diag_watchdog_start();
    backup_init();

    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = diag_wndproc<msg_wndproc_body>;
    wc.hInstance = inst;
    wc.lpszClassName = MSG_CLASS;
    RegisterClassExW(&wc);
    g_app.msg_hwnd = CreateWindowExW(0, MSG_CLASS, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, 0, inst, 0);
    CHECK(g_app.msg_hwnd, "the message window couldn't be created (%d)", (int)GetLastError());
    WNDCLASSEXW pc = {sizeof pc};
    pc.lpfnWndProc = diag_wndproc<power_wndproc_body>;
    pc.hInstance = inst;
    pc.lpszClassName = L"rekodr.power";
    RegisterClassExW(&pc);
    if (!CreateWindowExW(WS_EX_TOOLWINDOW, pc.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, 0, 0, inst, 0))
        log_line("main: the power window couldn't be created (%d); sleep and shutdown aren't heard",
                 (int)GetLastError());

    if (!ui_init()) log_line("main: the window couldn't be created; Rekodr keeps recording without it");
    tray_init(g_app.msg_hwnd);
    SetTimer(g_app.msg_hwnd, TIMER_TICK, 1000, 0);
    // Test copies (REKODR_HOME) leave the hotkeys to the real Rekodr.
    if (!test_home_hash()) hotkeys_apply(g_app.config, g_app.msg_hwnd, g_app.audio.game.s);
    // Games only starts waiting; the watcher finds the game in front within 2 s (keep.cpp)
    keep_set(KEEP_WAITING, g_app.config.record_mode == RECORD_GAMES);
    recorder_start();
    audio_start();
    bm_start(); // a buffer move Rekodr was closed in the middle of carries on; one in the fallback goes home
    if (g_app.config.auto_update) update_start();
    gamedb_start(g_app.config.game_lookup);
    workerupd_start();
    pipe_start();
    automarks_apply();
    achievements_apply();
    busy_apply();
    webcam_start();
    if (g_app.ui.setup_open) ui_show(SCREEN_LIBRARY);
    if (command[0]) run_command(command);

    // The main loop. While the window is hidden or idle it sleeps in GetMessage; it only draws while shown, for a
    // few frames after input or a change, or continuously while something animates (Present waits for vsync).
    MSG msg;
    while (!g_app.quitting) {
        Ui &ui = g_app.ui;
        bool draw = ui.shown && (ui.frames_left > 0 || ui.animating);
        diag_beat();
        if (!draw) {
            g_diag.waiting = 1; // idle, not stuck
            BOOL got = GetMessageW(&msg, 0, 0, 0);
            diag_beat();
            g_diag.waiting = 0;
            if (got <= 0) break;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        while (PeekMessageW(&msg, 0, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) g_app.quitting = true;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (g_app.quitting) break;
        if (ui.shown && (ui.frames_left > 0 || ui.animating)) {
            u64 t0 = GetTickCount64();
            ui_frame();
            u64 took = GetTickCount64() - t0;
            if (took > 200) {
                char parts[600];
                frame_parts_text(parts, sizeof parts);
                log_line("main: slow frame: %llu ms on screen %d; since the last frame: %s", took, (int)ui.screen,
                         parts);
            } else if (took > 100) DEV_LOG("main: slow frame: %llu ms", took);
            frame_parts_reset();
            if (ui.frames_left > 0) ui.frames_left--;
        }
    }

    log_line("main: quitting");
    audio_stop(); // first, so no stream starts while the rest stops
    pipe_stop();
    library_stop();
    automarks_stop();
    achievements_stop();
    webcam_stop();
    sessions_stop();
    workerupd_stop();
    gamedb_stop();
    r2_stop();
    update_stop();
    backup_stop();
    telemetry_stop();
    layers_close_held(now_us());
    recorder_stop();
    save_stop();
    tray_remove(g_app.msg_hwnd);
    ReleaseMutex(single);
    return 0;
}
