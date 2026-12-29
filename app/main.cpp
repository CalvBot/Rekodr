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

// `show <page>`'s pages, tried in this order: a page with `prefix` takes any name that starts with its own. `run`
// returns false when the page can't be shown now (a card's menu with no cards), and the next pages are tried.
struct ShowPage {
    const char *name;
    bool        prefix;
    bool (*run)(char *arg);
};

static bool show_library_view(char *arg)
{
    library_close_player();
    ui_show(SCREEN_LIBRARY);
    lib_set_view(!strcmp(arg, "clips") ? LIB_CLIPS : LIB_SESSIONS);
    return true;
}

// the newest clip playing, [its Share menu, or paused, zoomed in 2x and the picture's menu open]
static bool show_player(char *arg)
{
    Library &lib = g_app.library;
    ui_show(SCREEN_LIBRARY);
    if (lib.shown_count > 0) library_play(lib.items[lib.shown[0]]);
    g_lib_share_ask = !strcmp(arg, "share-menu");
    g_lib_frame_ask = !strcmp(arg, "frame-menu");
    return true;
}

// the timeline's save panel on its Session tab
static bool show_session(char *)
{
    ui_show(SCREEN_TIMELINE);
    g_tl_session_show = true;
    return true;
}

static bool show_editor_tab(char *arg)
{
    g_app.editor.tab = !strcmp(arg, "share");
    return true;
}

// the library's list on the left, or its rail
static bool show_list(char *arg)
{
    g_app.config.games_collapsed = !strcmp(arg, "list-collapsed");
    return true;
}

// the first card's Comment, or its Tags
static bool show_card_text(char *arg)
{
    Library &lib = g_app.library;
    if (lib.shown_count <= 0) return false;
    if (!strcmp(arg, "comment")) lib_comment_open(lib.items[lib.shown[0]]);
    else lib_tags_open(lib.items[lib.shown[0]]);
    return true;
}

// Integrations, scrolled to Cloudflare's Advanced rows, open; cloudflare-r2-off signed in to an account without R2,
// -on (a test copy) as R2 turns on, -starting with the Worker's address not answering yet
static bool show_cloudflare(char *arg)
{
    ui_show(SCREEN_OPTIONS);
    g_app.options.tab = OPT_INTEGRATIONS;
    g_opt_show_r2 = true;
    if (arg[10]) r2_off_show(arg + 14);
    return true;
}

// A test copy only: Integrations as if signed in to Cloudflare, with made-up usage and links, in memory only (the
// history file isn't written), for screenshots of the signed-in Cloudflare card
static bool show_cloudflare_demo(char *)
{
    if (!is_test_copy()) return false;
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
    g_r2.signed_in = g_r2.has_key = 1;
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
        sh.plays_today = sh.plays_month = sh.plays_24h = sh.views_month = -1;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    ui_show(SCREEN_OPTIONS);
    g_app.options.tab = OPT_INTEGRATIONS;
    g_opt_show_r2 = true;
    return true;
}

// General, scrolled to its Startup; reset-settings: Reset all settings' confirm open
static bool show_startup(char *arg)
{
    ui_show(SCREEN_OPTIONS);
    g_app.options.tab = OPT_GENERAL;
    g_opt_show_startup = true;
    g_opt_show_reset = !strcmp(arg, "reset-settings");
    return true;
}

// the first-run setup, at its first page (setup-key: with the clip key waiting for keys, setup-key-hover: as under
// the mouse, setup-key-units: with the length's units open, setup-key-tip: with the example tooltip under its card),
// its folder, game detection, development or sharing page; setup-sharing-hover-<1|2> with its left or right card as
// under the mouse. In a test copy only: setup-sharing-address with the links' address window for a made-up name
// (-free, -taken, -checking, -error: a made-up check of a typed name), setup-sharing-r2-off as for an account without
// R2, and setup-folder-drives-<n> with n made-up drives
static bool show_setup(char *arg)
{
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
    if (starts_with(arg, "setup-sharing-address") && is_test_copy()) { // a made-up name: test copies only
        r2_address_ask(true, "k3x9q2v7m1", false, true); // as setup's, its setup waiting for the name
        r2_off_show("busy");                              // as a sign-in's setup does behind it
        str_set(g_r2_address_demo, arg[21] == '-' ? arg + 22 : "");
    }
    if (starts_with(arg, "setup-sharing-r2-")) r2_off_show(arg + 17); // as cloudflare-r2-...
    return true;
}

// General's Game art report, or Hotkeys with its first list of games or of an action's choices open
static bool show_game_list(char *arg)
{
    ui_show(SCREEN_OPTIONS);
    bool art = arg[0] == 'a';
    g_app.options.tab = art ? OPT_GENERAL : OPT_HOTKEYS;
    g_app.options.find[0] = 0;
    g_opt_open_combo = art ? "##artgame" : !strcmp(arg, "hotkey-choices") ? "##choice" : "##game";
    return true;
}

static const ShowPage SHOW_PAGES[] = {
    {"clips", false, show_library_view},
    {"sessions", false, show_library_view},
    {"player", false, show_player},
    {"share-menu", false, show_player},
    {"frame-menu", false, show_player},
    {"timeline", false, [](char *) { ui_show(SCREEN_TIMELINE); return true; }},
    // timeline-at <from> <to> [<marker>]: the timeline showing [from, to] (Unix seconds), [with the note of the
    // marker made at <marker> (microseconds) open, or its crowd's list]
    {"timeline-at", true,
     [](char *arg) {
         long long from = 0, to = 0, mark = 0;
         if (sscanf(arg + 11, "%lld %lld %lld", &from, &to, &mark) >= 2 && to > from) {
             ui_show(SCREEN_TIMELINE);
             g_app.timeline.follow = false;
             g_app.timeline.view_end_us = to * 1000000;
             g_app.timeline.view_span_us = (to - from) * 1000000;
             g_tl_mark_show = mark;
         }
         return true;
     }},
    // the timeline with 20 s selected and its Delete footage confirm
    {"erase", false,
     [](char *) {
         ui_show(SCREEN_TIMELINE);
         g_app.timeline.sel_out = now_us() - 5000000;
         g_app.timeline.sel_in = g_app.timeline.sel_out - 20000000;
         g_app.timeline.erase_ask = true;
         return true;
     }},
    // the timeline with 20 s selected and the box that sets In open
    {"time", false,
     [](char *) {
         ui_show(SCREEN_TIMELINE);
         g_app.timeline.sel_out = now_us() - 5000000;
         g_app.timeline.sel_in = g_app.timeline.sel_out - 20000000;
         g_tl_time_show = true;
         return true;
     }},
    {"session", false, show_session},
    {"edit", false, show_editor_tab},
    {"share", false, show_editor_tab},
    // the editor's Edit tab, scrolled to OPEN IN
    {"open-in", false, [](char *) { g_app.editor.tab = 0; g_ed_show_open_in = true; return true; }},
    {"list", false, show_list},
    {"list-collapsed", false, show_list},
    {"delete", false, [](char *) { g_show_dialog = 1; return true; }}, // the first card's Delete dialog
    // the first card's menu
    {"card-menu", false,
     [](char *) {
         Library &lib = g_app.library;
         if (lib.shown_count <= 0) return false;
         lib.target = lib.items[lib.shown[0]];
         lib.open_menu = true;
         return true;
     }},
    // the first card's Details
    {"details", false,
     [](char *) {
         Library &lib = g_app.library;
         if (lib.shown_count <= 0) return false;
         lib_details_open(lib.items[lib.shown[0]]);
         return true;
     }},
    {"sound", false, [](char *) { g_lib_sound_show = true; return true; }}, // the player's sound menu
    {"comment", false, show_card_text},
    {"tags", false, show_card_text},
    // select <n>: the first n cards selected, with the selection bar
    {"select", true,
     [](char *arg) {
         Library &lib = g_app.library;
         ui_show(SCREEN_LIBRARY);
         lib_sel_clear();
         for (i32 i = 0; i < atoi(trim(arg + 6)) && i < lib.shown_count; i++)
             lib_sel_set(lib.items[lib.shown[i]].key, true);
         if (lib.selected_count) lib.select_anchor = lib.items[lib.shown[0]].key;
         return true;
     }},
    // the Library's note
    {"note", false,
     [](char *) { lib_note(false, "Compressing for upload Minecraft 2026-11-21 20-14-03"); return true; }},
    // session-toast [<more>]: Session ended for a made-up session
    {"session-toast", true,
     [](char *arg) {
         Session s = {};
         str_set(s.name, "Minecraft");
         s.end_us = now_us();
         s.start_us = s.end_us - (i64)(83 * 60e6);
         toast_session(s, atoi(trim(arg + 13)));
         return true;
     }},
    // saved-toast [small|session] [<game>]: Clip saved (Session saved) for a made-up clip of the game, Minecraft
    // when none is named
    {"saved-toast", true,
     [](char *arg) {
         char *rest = trim(arg + 11);
         bool brief = starts_with(rest, "small"), session = starts_with(rest, "session");
         if (brief || session) rest = trim(rest + (brief ? 5 : 7));
         const char *game = rest[0] ? rest : "Minecraft";
         char path[MAX_PATH];
         snprintf(path, sizeof path, "C:\\Clips\\%s 2026-11-21 20-14-03.mp4", game);
         toast_saved_show(session ? SAVE_SESSION : SAVE_CLIP, path, brief, game);
         return true;
     }},
    // on the list of folders, which it belongs to
    {"delete-folder", true,
     [](char *arg) {
         g_app.config.side_folders = true;
         g_app.config.games_collapsed = false;
         g_show_dialog = strstr(arg, "ticked") ? 3 : 2;
         return true;
     }},
    // Apps with the first game's Recording settings open
    {"game-settings", false,
     [](char *) {
         ui_show(SCREEN_OPTIONS);
         g_app.options.tab = OPT_APPS;
         g_opt_show_game = true;
         return true;
     }},
    // Recording, scrolled to its Audio
    {"audio", false,
     [](char *) {
         ui_show(SCREEN_OPTIONS);
         g_app.options.tab = OPT_RECORDING;
         g_opt_show_audio = true;
         return true;
     }},
    // game [<text>]: the editor's game picker, with <text> typed
    {"game", true,
     [](char *arg) {
         g_app.editor.tab = 0;
         str_set(g_game_pick_typed, trim(arg + 4));
         g_game_pick_show = true;
         return true;
     }},
    {"help", false, [](char *) { g_app.ui.help_open = true; g_app.ui.help_close = false; return true; }},
    // What's new since seen_version
    {"news", false, [](char *) { g_app.ui.news_open = g_app.ui.news_since = true; return true; }},
    {"privacy", false, [](char *) { g_app.ui.privacy_open = true; return true; }}, // the privacy policy
    // Share logs' window, the text being made; the question after a crash
    {"share-logs", false, [](char *) { share_logs_start(); return true; }},
    {"crash-question", false, [](char *) { g_logs.after_crash = true; return true; }},
    {"cloudflare", false, show_cloudflare},
    {"cloudflare-r2-", true, show_cloudflare},
    {"cloudflare-demo", false, show_cloudflare_demo},
    // A test copy only: a made-up link Share of the newest clip runs (share_demo_start), shown as a running Share
    // is: its card's ring, the Timeline row's bar and the share toast, through its steps, for screenshots
    {"share-demo", false,
     [](char *) {
         Library &lib = g_app.library;
         if (!is_test_copy() || lib.shown_count <= 0) return false;
         const LibItem &it = lib.items[lib.shown[0]];
         const char *name = it.display_name[0] ? it.display_name : it.name;
         u32 id = share_demo_start(name, it.key);
         if (!id) return false;
         lib_upload_add(id, name, true);
         g_lib_share_job = id;
         g_lib_share_job_key = it.key;
         return true;
     }},
    // cloudflare-demo with Change link name's window open over it
    {"cloudflare-demo-link-name", false,
     [](char *arg) {
         if (!show_cloudflare_demo(arg)) return false;
         r2_address_change_open();
         return true;
     }},
    // Auto markers, scrolled to Rust's row
    {"rust", false,
     [](char *) {
         ui_show(SCREEN_OPTIONS);
         g_app.options.tab = OPT_AUTOMARKS;
         g_opt_show_rust = true;
         return true;
     }},
    // Storage, scrolled to its Folders
    {"folders", false,
     [](char *) {
         ui_show(SCREEN_OPTIONS);
         g_app.options.tab = OPT_STORAGE;
         g_opt_show_folders = true;
         return true;
     }},
    // General, scrolled to Look's Theme row
    {"timeline-colours", false,
     [](char *) {
         ui_show(SCREEN_OPTIONS);
         g_app.options.tab = OPT_GENERAL;
         g_opt_show_row_colours = true;
         return true;
     }},
    // General, scrolled to Sounds
    {"sounds", true,
     [](char *arg) {
         ui_show(SCREEN_OPTIONS);
         g_app.options.tab = OPT_GENERAL;
         g_app.options.find[0] = 0;
         (void)arg;
         g_opt_show_sounds = true;
         return true;
     }},
    // old-buffer[-delete|-use]: Folders, the first old buffer's Delete as a draft, or its confirm
    {"old-buffer", true,
     [](char *arg) {
         ui_show(SCREEN_OPTIONS);
         g_app.options.tab = OPT_STORAGE;
         g_opt_show_folders = true;
         g_ob_show = !strcmp(arg, "old-buffer-delete") ? 2 : !strcmp(arg, "old-buffer-use") ? 3 : 1;
         return true;
     }},
    {"startup", false, show_startup},
    {"reset-settings", false, show_startup},
    {"setup", false, show_setup},
    {"setup-key", true, show_setup},
    {"setup-folder", true, show_setup},
    {"setup-detection", false, show_setup},
    {"setup-development", false, show_setup},
    {"setup-sharing", true, show_setup},
    {"art-games", false, show_game_list},
    {"hotkey-games", false, show_game_list},
    {"hotkey-choices", false, show_game_list},
    // search <words>: Options with the settings search showing what matches
    {"search ", true,
     [](char *arg) {
         ui_show(SCREEN_OPTIONS);
         str_set(g_app.options.find, arg + 7);
         return true;
     }},
};

// show <page>: a page or tab by name, for screenshots and Stream Deck keys. An Options tab is a page by its name.
static void show_page(char *arg)
{
    g_app.ui.help_close = true;
    // The setup covers every page; the privacy policy opens over it
    if (g_app.ui.setup_open && !starts_with(arg, "setup") && strcmp(arg, "privacy"))
        setup_finish("left for another page");
    bool shown = false;
    for (const ShowPage &p : SHOW_PAGES)
        if ((p.prefix ? starts_with(arg, p.name) : !strcmp(arg, p.name)) && p.run(arg)) {
            shown = true;
            break;
        }
    if (!shown) {
        static const char *const tabs[OPT_TAB_COUNT] = {"general", "apps", "recording", "hotkeys", "integrations",
                                                        "auto-markers", "storage", "about"};
        i32 t = -1;
        for (i32 i = 0; i < COUNT(tabs); i++)
            if (!strcmp(arg, tabs[i])) t = i;
        if (t >= 0) {
            ui_show(SCREEN_OPTIONS);
            g_app.options.tab = t;
            g_app.options.find[0] = 0;
            g_opt_top = true;
        } else {
            log_line("show: no page \"%s\" (clips, sessions, player, share-menu, timeline, timeline-at, edit, share, "
                     "game, list, list-collapsed, delete, delete-folder, comment, tags, session-toast, saved-toast, "
                     "note, free-links, help, news, privacy, share-logs, crash-question, folders, cloudflare, cloudflare-demo, "
                     "cloudflare-demo-link-name, share-demo, rust, audio, apps, "
                     "recording, hotkeys, hotkey-games, hotkey-choices, integrations, auto-markers, general, art-games, search "
                     "<words>, game-settings, setup, setup-key, setup-key-hover, setup-folder, "
                     "setup-folder-drives-<n>, setup-detection, setup-development, setup-sharing, "
                     "setup-sharing-address, setup-sharing-r2-off, setup-sharing-hover-<1|2>, cloudflare-r2-off)",
                     arg);
        }
    }
    ui_wake();
}

// pause, resume or toggle: recording paused or going again
static void command_pause(const char *cmd, char *)
{
    bool pause = !strcmp(cmd, "pause") ? true : !strcmp(cmd, "resume") ? false : !g_app.recorder.paused;
    if (pause != g_app.recorder.paused) sound_event(pause ? SOUND_RECORDING_OFF : SOUND_RECORDING_ON);
    if (pause && !g_app.recorder.paused) sessions_pause(now_us());
    if (!pause && g_app.recorder.paused) sessions_resume(now_us());
    recorder_set_paused(pause);
    tray_update(g_app.msg_hwnd, false);
    ui_wake();
}

// The commands: a line's first word, and what runs it with the rest of the line (trimmed; "" when there's none). One
// with `needs_arg` is a command only with something after it.
struct Command {
    const char *name;
    bool        needs_arg;
    void (*run)(const char *cmd, char *arg);
};

#ifndef REKODR_RELEASE
static char g_quit_crash[16]; // the part whose stop crashes (quit-crash), empty = none
#endif

static const Command COMMANDS[] = {
    {"", false, [](const char *, char *) { ui_show(SCREEN_LIBRARY); }}, // a start by hand
    {"tray", false, [](const char *, char *) {}},                     // the start with Windows: stays in the tray
    {"open", false, [](const char *, char *) { ui_show(SCREEN_LIBRARY); }},
    {"timeline", false, [](const char *, char *) { ui_show(SCREEN_TIMELINE); }},
    {"quick", false, [](const char *, char *) { timeline_quick(); }}, // the live timeline with the last 30 s picked
    {"options", false, [](const char *, char *) { ui_show(SCREEN_OPTIONS); }},
    // edit <path>: a saved file in the editor
    {"edit", true,
     [](const char *, char *arg) {
         ui_show(SCREEN_EDITOR);
         editor_open_file(arg);
     }},
    // the newest clip in the editor; the Library while there's none
    {"edit-last", false,
     [](const char *, char *) {
         const LibItem *newest = lib_newest_clip();
         ui_show(SCREEN_LIBRARY);
         if (newest) editor_open(*newest);
     }},
    // the timeline on the newest session, as its Review shows it; the Timeline while there's none
    {"last-session", false,
     [](const char *, char *) {
         const Session *s = session_newest();
         ui_show(SCREEN_TIMELINE);
         if (s) timeline_review(s->start_us, s->end_us, s->name, s->buffer);
     }},
    // the window on the screen it showed last (state.cpp)
    {"last-screen", false, [](const char *, char *) { ui_show(state_last_screen(g_app.editor.open)); }},
    // link [host] <path>: shares a file as a link, on the host if one is named (bucket or an uploader's name), else
    // where Share's rule sends it; the log gets the address
    {"link", true,
     [](const char *, char *arg) {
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
     }},
    // share <path>: shares a file as Share's rule picks, a clip with its edit; while Rekodr's
    // window isn't in front the share toast shows it
    {"share", true,
     [](const char *, char *arg) {
         wchar_t w[MAX_PATH];
         utf8_to_wide(arg, w, MAX_PATH);
         Path file = lib_share_source(w);
         MediaInfo m = {};
         char game[64] = "";
         bool unread = false;
         if (!lib_probe(file, &m, game, sizeof game)) log_line("share: couldn't read %s", log_tag(arg).s);
         else if (!lib_share_file(file.s, m, game, "the pipe", &unread, 0, 0) && !unread)
             log_line("share: every share job is busy");
     }},
    // open-in <name>: the editor's clip in the video editor whose name starts so, while the editor is open
    {"open-in", true,
     [](const char *, char *arg) {
         if (g_app.ui.screen != SCREEN_EDITOR) return;
         Editor &ed = g_app.editor;
         for (i32 i = 0; i < open_with_count(); i++) {
             if (_strnicmp(g_open_with[i].name, arg, strlen(arg))) continue;
             if (g_open_with[i].xml) ed_open_in(i);
             else {
                 ed_save_record();
                 ed.result_error = !open_with(i, ed.item, ed.result, sizeof ed.result);
             }
             break;
         }
     }},
    // save [<length>] | save <from> <to> in Unix seconds
    {"save", false, [](const char *, char *arg) { save_command(arg); }},
    // session <from> <to> in Unix seconds: saved as a session
    {"session", false,
     [](const char *, char *arg) {
         i64 from_us, to_us;
         if (parse_range_us(arg, &from_us, &to_us) <= 0)
             return log_line("session: \"%s\" isn't a range (try session <from> <to> in Unix seconds)", arg);
         if (u32 id = save_range(from_us, to_us, SAVE_SESSION, "")) save_view(id)->announce = true;
     }},
    // session-save <id>: an unsaved session saved, as its Save does
    {"session-save", false, [](const char *, char *arg) { sessions_save((u32)strtoul(arg, 0, 10)); }},
    {"pause", false, command_pause},
    // toast-png <file>: the open toast as a PNG, in a test copy only (toast.cpp)
    {"toast-png", true,
     [](const char *, char *arg) {
         wchar_t w[MAX_PATH];
         utf8_to_wide(trim(arg), w, COUNT(w));
         if (!is_test_copy()) log_line("toast-png: only in a test copy");
         else if (!toast_png(w)) log_line("toast-png: no toast open, or %s couldn't be written", trim(arg));
     }},
    // export-xml: the editor's clip's edit as XML and OTIO beside the clip (edit_export_xml, edit_export_otio), in a
    // test copy only; the log gets the files
    {"export-xml", false,
     [](const char *, char *) {
         Path xml = {}, otio = {};
         char where[MAX_PATH * 3], where2[MAX_PATH * 3];
         if (!is_test_copy()) log_line("export-xml: only in a test copy");
         else if (!g_app.editor.open) log_line("export-xml: no clip in the editor");
         else if (!ed_export_xml(&xml) || !ed_export_otio(&otio)) log_line("export-xml: couldn't be written");
         else {
             wide_to_utf8(xml.s, where, sizeof where);
             wide_to_utf8(otio.s, where2, sizeof where2);
             log_line("export-xml: %s and %s", where, where2);
         }
     }},
    // uitest <script>: a scripted UI test, in a test copy only (uitest.cpp)
    {"uitest", false, [](const char *, char *arg) { uit_start(arg); }},
    {"resume", false, command_pause},
    {"toggle", false, command_pause},
    // mark [<colour>] [<note>] | mark ask: a marker at this moment, made by the recorder
    {"mark", false, [](const char *, char *arg) { recorder_mark(arg); }},
    // the newest clip picked in its folder in Explorer; with none, this year's clips folder, else the save folder
    {"folder", false,
     [](const char *, char *) {
         if (const LibItem *newest = lib_newest_clip()) return show_in_folder(lib_item_path(*newest).s);
         SYSTEMTIME t;
         GetLocalTime(&t);
         Path dir = save_clips_dir(g_app.config.save_dir, t.wYear);
         if (GetFileAttributesW(dir.s) == INVALID_FILE_ATTRIBUTES) dir = g_app.config.save_dir;
         shell_execute(dir.s, 0, 0, SW_SHOWNORMAL);
     }},
    // the development log on (`dev`) or off (`dev off`): dev_log in the settings
    {"dev", false,
     [](const char *, char *arg) {
         bool on = strcmp(arg, "off") != 0;
         g_app.config.dev_log = on;
         g_dev = on || dev_env();
         config_save(g_app.config, g_app.paths);
         log_line("main: development log %s", g_dev ? "on" : "off");
         ui_wake();
     }},
    {"show", false, [](const char *, char *arg) { show_page(arg); }},
    // as Options' Sign out: the PC's upload key deleted, the account forgotten
    {"sign-out", false, [](const char *, char *) { r2_sign_out(); }},
    {"gsi-dump", false, [](const char *, char *) { recorder_run("gsi-dump"); }},
    // as Options' Install keys, with what it found in the log
    {"streamdeck-install", false,
     [](const char *, char *) {
         Path sd = {}, opener = {};
         bool have = streamdeck_exe(&sd), opens = streamdeck_opener(&opener);
         log_line("streamdeck-install: app %ls, opens plugin files: %ls, plugged in: %s", have ? sd.s : L"none",
                  opens ? opener.s : L"nothing", streamdeck_plugged_in() ? "yes" : "no");
         char msg[160];
         bool ok = streamdeck_install(msg, sizeof msg);
         log_line("streamdeck-install: %s%s", ok ? "" : "failed: ", msg);
     }},
    // A test copy only: raw-share <days> <pin 0|1> <file> makes a raw file link without the window, and logs its
    // address and PIN; raw-stop stops every link. For the end-to-end runs against a local service.
    {"raw-share", true,
     [](const char *, char *arg) { // "<days> <pin 0|1> <path>"
         if (!is_test_copy()) return;
         i32 days = 30, pin = 1, used = 0;
         sscanf(arg, "%d %d %n", &days, &pin, &used);
         wchar_t path[MAX_PATH];
         utf8_to_wide(arg + used, path, MAX_PATH);
         u32 id = raw_can_share() ? raw_share_new(path, 0, pin != 0, days) : 0;
         log_line("raw: test share %u of %s (%d days, %s)", id, arg + used, days, pin ? "PIN" : "no PIN");
     }},
    {"raw-stop", false,
     [](const char *, char *) {
         if (!is_test_copy()) return;
         static RawView v[RAW_VIEWS_MAX];
         i32 n = raw_views(v, RAW_VIEWS_MAX);
         for (i32 i = 0; i < n; i++)
             if (v[i].state != RAW_ENDED) raw_share_stop(v[i].id);
     }},
    // lib-scan reads the Library; lib-delete deletes the card of <path> as its Delete does
    {"lib-scan", false,
     [](const char *, char *) {
         if (is_test_copy()) library_rescan();
     }},
    {"lib-delete", true,
     [](const char *, char *arg) {
         if (!is_test_copy()) return;
         wchar_t path[MAX_PATH];
         utf8_to_wide(arg, path, MAX_PATH);
         Library &lib = g_app.library;
         for (i32 i = 0; i < lib.item_count; i++)
             if (!_wcsicmp(lib_item_path(lib.items[i]).s, path)) {
                 log_line("library: test delete of %s: %s", arg, lib_items_delete(&i, 1) ? "started" : "refused");
                 return;
             }
         log_line("library: test delete of %s: not in the Library", arg);
     }},
#ifndef REKODR_RELEASE
    // A test copy of a dev build only: hang-main <seconds> holds the main thread busy that long (at most 10 minutes),
    // for the watchdog's restart (diag_watch_step) to be tried. A release build doesn't have it.
    {"hang-main", true,
     [](const char *, char *arg) {
         if (!is_test_copy()) return;
         i64 s = atoll(arg);
         if (s <= 0 || s > 600) return;
         log_line("main: test hang for %lld s", s);
         for (u64 end = GetTickCount64() + (u64)s * 1000; GetTickCount64() < end;) Sleep(100);
     }},
    // The same: quit-crash <part> quits and crashes at the stop of that part (wWinMain's list), and quit-crash gpu
    // <part> does in the restart for a lost graphics device; gpu-lost takes that device as lost (main_gpu_lost)
    {"quit-crash", true,
     [](const char *, char *arg) {
         if (!is_test_copy()) return;
         if (starts_with(arg, "gpu ")) {
             str_set(g_quit_crash, arg + 4);
             log_line("main: told to restart for a lost graphics device and crash at %s", g_quit_crash);
             g_gpu.lost = true;
             return;
         }
         str_set(g_quit_crash, arg);
         log_line("main: told to quit and crash at %s", arg);
         g_app.quitting = true;
         PostQuitMessage(0);
     }},
    {"gpu-lost", false,
     [](const char *, char *) {
         if (is_test_copy()) g_gpu.lost = true;
     }},
#endif
    {"quit", false,
     [](const char *, char *) {
         log_line("main: told to quit");
         g_app.quitting = true;
         PostQuitMessage(0);
     }},
};

// The command that runs the first word cmd with the rest of its line arg, 0 for none
static const Command *command_find(const char *cmd, const char *arg)
{
    for (const Command &k : COMMANDS)
        if (!strcmp(cmd, k.name) && (*arg || !k.needs_arg)) return &k;
    return 0;
}

// Run on the main thread for every command, whatever it came from; `from` says what that was, for the log.
static void run_command(const char *text, const char *from)
{
    char cmd[512];
    str_set(cmd, text);
    char *arg = strchr(cmd, ' ');
    if (arg) *arg++ = 0;
    else arg = cmd + strlen(cmd);
    arg = trim(arg);
    DEV_LOG("main: command \"%s\" (%s)", cmd, from); // its argument can be a path or a marker's note
    const Command *c = command_find(cmd, arg);
    if (c) c->run(cmd, arg);
    else log_line("main: unknown command \"%s\"", cmd);
    pipe_publish();
}

// An EV_COMMAND: from this window's controls, or from the recorder ("<from>\t<command>").
static void command_event(const Event &e)
{
    const char *tab = e.a == CMD_FROM_RECORDER ? strchr(e.text, '\t') : 0;
    char from[64];
    if (tab) snprintf(from, sizeof from, "the recorder: %.*s", (int)(tab - e.text), e.text);
    else str_set(from, e.a == CMD_FROM_RECORDER ? "the recorder" : "the window");
    g_asked_us = e.b;
    run_command(tab ? tab + 1 : e.text, from);
    g_asked_us = 0;
}

static void handle_event(const Event &e)
{
    switch (e.kind) {
    case EV_COMMAND: command_event(e); break;
    case EV_LOG: log_line("%s", e.text); break;
    case EV_RECORDER: recorder_on_event(e); break;
    case EV_AUDIO: audio_on_event(e); break;
    case EV_SAVE: save_on_event(e); editor_on_save_event(e); library_on_save_event(e); r2_on_save_event(e);
        telemetry_on_save(e); toast_share_watch(); break;
    case EV_LIBRARY: library_on_event(e); break;
    case EV_TIMELINE: timeline_on_event(e); break;
    case EV_ERASE: timeline_on_erase(e); break;
    case EV_CACHE: cache_on_event(e); break;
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
    case EV_R2: r2_on_event(e); library_r2_event(); toast_share_watch(); break;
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
    recorder_config_changed();
    sessions_folder_changed();
}

// Sleep and wake, the display going off and on, and the session's lock, each a line in the log, so a freeze after
// sleep can be lined up with them. The message window hears no broadcasts, so it asks for these itself. A tick that
// comes more than 6 s late, or a system clock that jumps, is logged too: some sleeps (a paused virtual machine) send
// nothing. The log's own times run on QPC from the start, so that line also says how far they are behind the clock.
static u64 g_wake_tick_ms;
static i64 g_wake_wall_us;

static void wake_log_init(HWND hwnd)
{
    if (!RegisterSuspendResumeNotification(hwnd, DEVICE_NOTIFY_WINDOW_HANDLE))
        log_line("main: sleep and wake won't be logged (%lu)", GetLastError());
    if (!RegisterPowerSettingNotification(hwnd, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE))
        log_line("main: the display going off won't be logged (%lu)", GetLastError());
    if (!WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION))
        log_line("main: the session's lock won't be logged (%lu)", GetLastError());
    g_wake_tick_ms = GetTickCount64();
    g_wake_wall_us = system_us();
}

static void wake_log_power(WPARAM wp, LPARAM lp)
{
    if (wp == PBT_APMSUSPEND) log_line("power: going to sleep");
    else if (wp == PBT_APMRESUMEAUTOMATIC) log_line("power: woke up");
    else if (wp == PBT_APMRESUMESUSPEND) log_line("power: woke up, the player is back");
    else if (wp == PBT_POWERSETTINGCHANGE) {
        const POWERBROADCAST_SETTING *s = (const POWERBROADCAST_SETTING *)lp;
        if (!s || !IsEqualGUID(s->PowerSetting, GUID_CONSOLE_DISPLAY_STATE) || s->DataLength < sizeof(DWORD)) return;
        DWORD v = *(const DWORD *)s->Data;
        log_line("power: the display is %s", v == 0 ? "off" : v == 2 ? "dimmed" : "on");
    }
}

static void wake_log_session(WPARAM wp)
{
    const char *what = wp == WTS_SESSION_LOCK      ? "locked"
                       : wp == WTS_SESSION_UNLOCK  ? "unlocked"
                       : wp == WTS_CONSOLE_CONNECT ? "back on this screen"
                       : wp == WTS_CONSOLE_DISCONNECT ? "off this screen"
                       : wp == WTS_REMOTE_CONNECT     ? "connected remotely"
                       : wp == WTS_REMOTE_DISCONNECT  ? "no longer connected remotely"
                                                      : 0;
    if (what) log_line("session: %s", what);
}

static void wake_log_tick()
{
    u64 tick = GetTickCount64();
    i64 wall = system_us();
    double late_s = (tick - g_wake_tick_ms) / 1000.0, wall_s = (wall - g_wake_wall_us) / 1e6;
    if (late_s > 6 || wall_s > 6 || wall_s < -1)
        log_line("main: the once-a-second tick came %.1f s after the last; the clock moved %.1f s; the log's times are "
                 "%.1f s behind it", late_s, wall_s, (wall - now_us()) / 1e6);
    g_wake_tick_ms = tick;
    g_wake_wall_us = wall;
}

static LRESULT msg_wndproc_body(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_POWERBROADCAST: wake_log_power(wp, lp); return TRUE;
    case WM_WTSSESSION_CHANGE: wake_log_session(wp); return 0;
    case WM_TIMER:
        if (wp == TIMER_TICK) {
            wake_log_tick();
            gpu_watch();
            static ClockWatch clock_watch;
            clock_catch_up(&clock_watch);
            buffer_follow_tick();
            layers_pickup();
            markers_pickup();
            eftkills_poll();
            bm_tick();
            ob_tick();
            capture_watch(false);
            sessions_tick();
            timeline_tick();
            backup_tick();
            r2_tick();
            old_links_tick();
            toast_share_watch();
            raw_tick();
            telemetry_tick();
            state_save(false);
            render_tick();
            update_after_jobs_tick();
            update_away_tick();
            webcam_tick();
            soak_tick();
            pipe_publish();
            tray_tick(hwnd);
        }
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
        // The sender puts its process id in wp (send_to_running, install_quit_running); anyone else may not
        u32 pid = (u32)wp, parent = pid ? process_parent(pid) : 0;
        char exe[MAX_PATH], parent_exe[MAX_PATH], from[MAX_PATH * 2 + 96];
        proc_image_path(pid, exe, sizeof exe);
        proc_image_path(parent, parent_exe, sizeof parent_exe);
        char started[MAX_PATH + 64];
        if (!parent) str_set(started, "started by a process that has ended");
        else if (!parent_exe[0])
            snprintf(started, sizeof started, "started by pid %u, which has ended or can't be opened", parent);
        else snprintf(started, sizeof started, "started by pid %u %s", parent, parent_exe);
        if (!pid) str_set(from, "WM_COPYDATA from a sender that didn't give its process id");
        else snprintf(from, sizeof from, "WM_COPYDATA from pid %u %s, %s", pid, exe[0] ? exe : "(its exe unknown)",
                      started);
        run_command(text, from);
        return TRUE;
    }
    case WM_APP_TRAY:
        switch (LOWORD(lp)) {
        case NIN_SELECT:
        case NIN_KEYSELECT: run_command("open", "tray icon"); break;
        case WM_CONTEXTMENU: {
            char command[64];
            tray_menu(hwnd, command, sizeof command);
            if (command[0]) run_command(command, "tray menu");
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

// ---------------------------------------------------------------------------------------------------------------
// Crashes: a log line, a minidump, the stack, and then Rekodr starts itself again. (Windows' own restart,
// RegisterApplicationRestart, only acts on crashes that reach Windows Error Reporting; this handler ends the
// process first.) The new copy is told the old one's pid in REKODR_AFTER_CRASH and waits for it to be gone. A
// copy that was itself a restart and crashes within a minute is not restarted, so a crash at startup can't loop.
// A copy on trial after an update that crashes within a minute restarts as the version before it (update_rollback).

static u64  g_started_ms;
static bool g_after_crash; // this copy was started by a crashing one
static bool g_after_gpu;   // and by one whose graphics device was lost (main_gpu_lost)
static bool g_after_hang;  // and by one whose main thread was stuck (main_hang_restart)
static bool g_gpu_restart; // this copy quits to start a new one with a new device

// Whether a crash while quitting still starts Rekodr again: in a rollback, and in a restart for a new graphics device
// (`gpu`), whose recorder records on and would be left with no main and no tray icon.
static bool crash_restarts(bool quitting, bool gpu, bool going_back) { return !quitting || gpu || going_back; }

static void restart_after_crash()
{
    static volatile LONG once;
    if (InterlockedExchange(&once, 1)) return;
    bool rolled_back = update_rollback(); // a new version that crashed straight away: the one before it restarts
    if (!crash_restarts(g_app.quitting, g_gpu_restart, update_going_back())) return;
    if (!rolled_back && g_after_crash && GetTickCount64() - g_started_ms < 60000) {
        log_line("main: not restarting: this copy was started after a crash and ran for under a minute");
        return;
    }
    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 16], pid[16];
    GetModuleFileNameW(0, exe, MAX_PATH);
    swprintf(pid, COUNT(pid), L"%lu", GetCurrentProcessId());
    SetEnvironmentVariableW(L"REKODR_AFTER_CRASH", pid);
    keep_handover();
    swprintf(cmd, COUNT(cmd), L"\"%s\" %s", exe, install_again_args()); // the window comes back if it was open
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

// Whether a copy may take itself over again (main_gpu_lost, main_hang_restart): not when it was itself started that
// way (`restarted`) less than `window_ms` ago, so a copy that fails the same way every time doesn't go round for ever.
static bool main_restart_allowed(bool restarted, u64 started_ms, u64 now_ms, u64 window_ms)
{
    return !restarted || now_ms - started_ms >= window_ms;
}

static const u64 MAIN_GPU_AGAIN_MS = 60 * 1000;       // a new device lost again within this: no second restart
static const u64 MAIN_HANG_AGAIN_MS = 10 * 60 * 1000; // stuck again within this: no second restart

// The window's graphics device was lost (gpu_check): this copy quits and starts a new one, which makes its own.
// The recorder isn't stopped: it records on without a main, as through a hang restart, and the new copy connects to
// it, so a driver reset in a game keeps the buffer. A copy that loses its device within a minute of such a start, or
// of one after a crash, carries on without a picture until the minute is over, drawing nothing (main_draw_now). So the
// two kinds of restart can't take turns for ever, and a crash in this one's quitting always starts Rekodr again
// (restart_after_crash).
static void main_gpu_lost()
{
    if (!g_gpu.lost || g_app.quitting || g_gpu_restart) return;
    if (!main_restart_allowed(g_after_gpu || g_after_crash, g_started_ms, GetTickCount64(), MAIN_GPU_AGAIN_MS)) {
        static bool said;
        if (!said) log_line("main: not restarting for a new graphics device: this copy was a restart itself, "
                            "under a minute ago");
        said = true;
        return;
    }
    log_line("main: restarting Rekodr for a new graphics device");
    g_gpu_restart = true;
    g_app.quitting = true;
    PostQuitMessage(0);
}

// Starts a new copy to take over from this one: `why` is gpu (main_gpu_lost) or hang (main_hang_restart). It waits
// for this one to end (REKODR_RESTARTED, "<pid> <why>"), and opens its window if this one's was open. Calls
// CreateProcessW itself and logs nothing (the watchdog runs it while main may hold the log's lock). 0 if it didn't
// start.
static DWORD main_restart_start(const wchar_t *why)
{
    wchar_t exe[MAX_PATH], from[48], cmd[MAX_PATH + 16], dir[MAX_PATH];
    GetModuleFileNameW(0, exe, MAX_PATH);
    wcscpy_s(dir, exe);
    if (wchar_t *slash = wcsrchr(dir, L'\\')) *slash = 0;
    swprintf(cmd, COUNT(cmd), L"\"%s\" %s", exe, install_again_args());
    swprintf(from, COUNT(from), L"%lu %s", GetCurrentProcessId(), why);
    SetEnvironmentVariableW(L"REKODR_RESTARTED", from);
    keep_handover();
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi = {};
    DWORD started = 0;
    if (CreateProcessW(exe, cmd, 0, 0, FALSE, 0, 0, dir, &si, &pi)) {
        AllowSetForegroundWindow(pi.dwProcessId);
        started = pi.dwProcessId;
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    SetEnvironmentVariableW(L"REKODR_RESTARTED", 0);
    keep_handover_drop();
    return started;
}

// The watchdog's answer to a main thread stuck for 5 minutes (g_diag_restart), on its thread: a new copy, then this
// one ends. The recorder goes on recording without a main, and the new copy connects to it. A copy that was itself
// started this way less than 10 minutes ago stays as it is. Nothing here logs: the 15 s dump has said where main was.
static void main_hang_restart()
{
    if (!main_restart_allowed(g_after_hang, g_started_ms, GetTickCount64(), MAIN_HANG_AGAIN_MS)) return;
    main_restart_start(L"hang");
    TerminateProcess(GetCurrentProcess(), 4);
}

// Whether the window has a frame to draw now, and whether one comes at a known time (ui.frame_due). Never on a lost
// device: it shows nothing, the textures made on it fail, and Present doesn't wait for the screen.
static bool main_draw_now(const Ui &ui)
{
    if (!ui.shown || g_gpu.lost) return false;
    return ui.frames_left > 0 || ui.animating || (ui.frame_due && now_us() >= ui.frame_due);
}
static bool main_draw_later(const Ui &ui) { return ui.shown && !g_gpu.lost && ui.frame_due; }

// Quitting stops the recorder, except for a restart for a new graphics device (main_gpu_lost): the new copy takes it
// over as it runs. It's asked to before anything else stops, so that a main that crashes while it quits, which isn't
// started again, doesn't leave it recording with no tray icon to end it by; main_recorder_stop waits for it.
static void main_recorder_ask()
{
    if (!g_gpu_restart) recorder_stop_ask();
}

static void main_recorder_stop()
{
    if (!g_gpu_restart) return recorder_stop();
    // The recorder goes on: it gets the marker changes told last (sup_marker_tell) before this copy ends
    for (i32 i = 0; i < 50 && InterlockedCompareExchange(&g_markers_unsent, 0, 0); i++) Sleep(10);
}

// The last word of a main that ends without "main: quitting". ExitProcess, called from anywhere (exit(), a library),
// runs this on the way out; a kill or a crash doesn't, and the recorder logs main's exit code for those. Written
// straight to the file without the log's locks: a thread ended in the middle of a line may hold them.
static volatile bool g_main_running;
static void NTAPI main_tls_callback(void *, DWORD reason, void *)
{
    if (reason != DLL_PROCESS_DETACH || !g_main_running || !g_log_path[0]) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[160];
    int n = snprintf(line, sizeof line, "[%04d-%02d-%02d %02d:%02d:%02d.%03d] main: the process is ending without "
                     "quitting: something called ExitProcess\r\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
                     t.wSecond, t.wMilliseconds);
    HANDLE f = CreateFileW(g_log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, 0);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD written;
    WriteFile(f, line, (DWORD)n, &written, 0);
    CloseHandle(f);
}
#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:g_main_tls_callback")
#pragma const_seg(".CRT$XLB")
extern "C" const PIMAGE_TLS_CALLBACK g_main_tls_callback = main_tls_callback;
#pragma const_seg()

static LONG WINAPI on_crash(EXCEPTION_POINTERS *info)
{
    g_main_running = false; // the crash's own lines say how it ended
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

// Whether a command starts Rekodr when no copy is running: only a plain start, `open` or `tray`.
static bool command_starts_app(const char *command)
{
    while (*command == ' ') command++;
    return !*command || !strcmp(command, "open") || !strncmp(command, "open ", 5) || !strcmp(command, "tray");
}

// The settings can't be read (`err`), so Rekodr can't start: without them it would record into another folder by other
// limits, and save those over the player's. Whether the player wants it to try again.
static bool main_ask_settings(DWORD err)
{
    log_line("main: settings.txt can't be read (%lu): not started", err);
    log_flush();
    char dir8[MAX_PATH * 3], text[1024];
    wide_to_utf8(g_app.paths.config_dir.s, dir8, sizeof dir8);
    snprintf(text, sizeof text, APP_NAME " can't read its settings, so it hasn't started and nothing is being "
             "recorded. Your settings and clips are as they were.\n\nAnother program may have settings.txt open, in "
             "this folder:\n%.700s\n\nClose that program, then choose Retry.", dir8);
    return install_box(install_place(), text, MB_RETRYCANCEL | MB_ICONERROR) == IDRETRY;
}

// How long a copy started by one that crashed, took itself over or updated waits for that one to end: first, then at
// the mutex in all, before it gives up
static const DWORD MAIN_OLD_WAIT_MS = 10000, MAIN_OLD_WAIT_MAX_MS = 120000;

// The copy that started this one and is ending, 0 for any other start: one that crashed, that took itself over
// (main_restart_start), or that an update replaced (update_apply). Read once, with why it did.
static DWORD main_old_pid()
{
    DWORD old_pid = update_old_pid();
    wchar_t after[16] = {};
    if (GetEnvironmentVariableW(L"REKODR_AFTER_CRASH", after, COUNT(after)) && after[0]) {
        g_after_crash = g_logs.after_crash = true;
        SetEnvironmentVariableW(L"REKODR_AFTER_CRASH", 0);
        old_pid = wcstoul(after, 0, 10);
    }
    wchar_t restarted[48] = {};
    if (GetEnvironmentVariableW(L"REKODR_RESTARTED", restarted, COUNT(restarted)) && restarted[0]) {
        SetEnvironmentVariableW(L"REKODR_RESTARTED", 0);
        wchar_t *why = 0;
        old_pid = wcstoul(restarted, &why, 10);
        while (why && *why == L' ') why++;
        g_after_gpu = why && !wcscmp(why, L"gpu");
        g_after_hang = why && !wcscmp(why, L"hang");
    }
    return old_pid;
}

// Waits up to `ms` for the copy before this one (`old`) to end, then takes its mutex. False when it hasn't ended.
// `taken`: another copy has the mutex by then. One that only has it open, as a start by the player during the wait
// does while it looks for a running copy, doesn't count.
static bool main_take_over(HANDLE old, HANDLE single, DWORD ms, bool *taken)
{
    if (WaitForSingleObject(old, ms) != WAIT_OBJECT_0) return false;
    DWORD got = WaitForSingleObject(single, 0);
    *taken = got != WAIT_OBJECT_0 && got != WAIT_ABANDONED;
    return true;
}

// Sends the command to a running copy. Returns false if there isn't one.
static bool send_to_running(const char *command)
{
    if (test_without_home()) return false;
    HWND other = FindWindowExW(HWND_MESSAGE, 0, MSG_CLASS, 0);
    if (!other) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(other, &pid);
    AllowSetForegroundWindow(pid); // so "open" can bring its window to the front
    const char *text = *command ? command : "open";
    COPYDATASTRUCT cd = {COPYDATA_COMMAND, (DWORD)strlen(text), (void *)text};
    DWORD_PTR result = 0;
    return SendMessageTimeoutW(other, WM_COPYDATA, GetCurrentProcessId(), (LPARAM)&cd, SMTO_ABORTIFHUNG, 5000,
                               &result) != 0;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    // Started from tests.exe (REKODR_TEST) without a test home: it would be the real Rekodr, so it doesn't start
    if (test_without_home()) return 1;
    setup_dll_dir();
    CoInitializeEx(0, COINIT_APARTMENTTHREADED);
    InitializeSRWLock(&g_log_lock);
    InitializeSRWLock(&g_events.lock);

    char command[1024];
    command_from_args(command, sizeof command);
    if (!strncmp(command, "record", 6) && (!command[6] || command[6] == ' ')) return record_main(command + 6);

    // Started by a copy that is ending (main_old_pid): wait until it has gone, so its mutex, hotkeys and tray icon are
    // free. One stuck ending (in a driver, say) is waited for again at the mutex.
    g_started_ms = GetTickCount64();
    DWORD old_pid = main_old_pid();
    HANDLE old = old_pid ? OpenProcess(SYNCHRONIZE, FALSE, old_pid) : 0;
    if (old) WaitForSingleObject(old, MAIN_OLD_WAIT_MS);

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
    HANDLE single = CreateMutexW(0, TRUE, mutex_name);
    bool taken = GetLastError() == ERROR_ALREADY_EXISTS;
    if (taken && old) { // the copy before this one holds it still: waited for up to MAIN_OLD_WAIT_MAX_MS in all
        if (!main_take_over(old, single, MAIN_OLD_WAIT_MAX_MS - MAIN_OLD_WAIT_MS, &taken)) {
            paths_init(&g_app.paths);
            log_line("main: the copy before this one (pid %lu) is still ending after %lu s, so this one doesn't "
                     "start and there's no window%s", old_pid, MAIN_OLD_WAIT_MAX_MS / 1000,
                     g_update_started_ms ? "" : "; the recorder goes on recording"); // an update's old copy stops it
            log_flush();
            CloseHandle(old);
            CloseHandle(single);
            return 1;
        }
    }
    if (old) CloseHandle(old);
    if (taken) {
        for (i32 tries = 0; tries < 20; tries++) { // the running copy may still be starting
            if (send_to_running(command)) return 0;
            Sleep(250);
        }
        return 1;
    }
    if (!command_starts_app(command)) {
        if (!strncmp(command, "save", 4) && (!command[4] || command[4] == ' ')) {
            if (pipe_tell(command)) { // the recorder is still running: it saves
                CloseHandle(single);
                return 0;
            }
            paths_init(&g_app.paths);
            config_load(&g_app.config, g_app.paths);
            sound_event(SOUND_FAILED, true);
        }
        CloseHandle(single);
        return 1;
    }

    paths_init(&g_app.paths);
    proc_init();
    g_layers_read_only = true; // the recorder writes the layers; main reads them (layers_pickup)
    g_markers_tell = sup_marker_tell; // and markers.tsv (markers_pickup)
    g_am_in_main = true;              // and listens to the games for Auto markers
    diag_init();
    diag_prune();
    SetUnhandledExceptionFilter(on_crash);
    // Stack kept back for on_crash: after a stack overflow the handler runs on what's left of the stack, and with
    // too little it overflows too and the process ends with no log line and no dump
    ULONG guarantee = 64 * 1024;
    SetThreadStackGuarantee(&guarantee);
    // The C runtime's own fatal errors (abort, a bad argument to a CRT function, a pure virtual call) would end
    // the process with no log line and no dump: turn them into a crash the handler sees.
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    signal(SIGABRT, [](int) { log_line("main: abort() called"); __debugbreak(); });
    _set_invalid_parameter_handler([](const wchar_t *, const wchar_t *, const wchar_t *, unsigned, uintptr_t) {
        log_line("main: a C runtime function was given a bad argument");
        __debugbreak();
    });
    _set_purecall_handler([] { log_line("main: pure virtual call"); __debugbreak(); });
    char why[700];
    if (!update_files_ready(why, sizeof why)) {
        update_stuck(why, command, single);
        return 1;
    }
    bool first;
    DWORD err = 0;
    while (!config_load_wait(&g_app.config, g_app.paths, CONFIG_WAIT_MS, &first, &err)) {
        if (!main_ask_settings(err)) {
            update_keep_later();
            CloseHandle(single);
            return 1;
        }
        if (g_update_started_ms) g_update_started_ms = GetTickCount64(); // an update's first minute starts after it
    }
    if (!update_keep_start(why, sizeof why)) {
        update_stuck(why, command, single);
        return 1;
    }
    if (first) {
        config_first_run(&g_app.config, g_app.paths);
        g_app.config.setup_done = false;
        config_save(g_app.config, g_app.paths);
    }
    cache_old_start(); // the caches older versions kept outside the cache folder, before the settings are saved again
    if (store_folders_update(&g_app.config)) config_save(g_app.config, g_app.paths);
    config_buffer_follow(&g_app.config, config_default_buffer_dir(g_app.paths), buffer_drive_present);
    bm_known_add(g_app.config.buffer_want.s[0] ? g_app.config.buffer_want : g_app.config.buffer_dir);
    // The top bar offers What's new for versions after seen_version. A first start, or going back to an older
    // version, has nothing new to show.
    if (!g_app.config.seen_version[0] || version_cmp(REKODR_VERSION, g_app.config.seen_version) < 0) {
        str_set(g_app.config.seen_version, REKODR_VERSION);
        config_save(g_app.config, g_app.paths);
    }
    g_app.ui.setup_open = !g_app.config.setup_done;
    g_dev = g_app.config.dev_log || dev_env();
    live_load();
    state_load(); // before the window and the recorder: they start as they were
    {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(0, exe, MAX_PATH);
        log_line("main: starting: %ls, built %s %s, pid %lu%s%s", exe, __DATE__, __TIME__,
                 GetCurrentProcessId(), g_dev ? ", development log on" : "",
                 g_after_crash ? ", restarted after a crash"
                 : g_after_gpu  ? ", restarted for a new graphics device"
                 : g_after_hang ? ", restarted after it was stuck for 5 minutes"
                                : "");
    }
    // Recording stays off over a restart of Rekodr's own. Taken here, as a start that ends before this (update_stuck)
    // leaves it for the copy it starts.
    if (keep_handover_take()) recorder_set_paused(true);
    update_cleanup(); // the copy an install or update moved aside
    parts_sweep();    // what a crash left half-written
    pending_load();   // the clip saves it cut short, made again once the work folders are swept
    install_forget_old_name();
    g_diag_restart = main_hang_restart;
    diag_watchdog_start();
    backup_init();

    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = diag_wndproc<msg_wndproc_body>;
    wc.hInstance = inst;
    wc.lpszClassName = MSG_CLASS;
    RegisterClassExW(&wc);
    g_app.msg_hwnd = CreateWindowExW(0, MSG_CLASS, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, 0, inst, 0);
    CHECK(g_app.msg_hwnd, "the message window couldn't be created (%d)", (int)GetLastError());

    if (!ui_init()) log_line("main: the window couldn't be created; Rekodr keeps recording without it");
    tray_init(g_app.msg_hwnd);
    wake_log_init(g_app.msg_hwnd);
    SetTimer(g_app.msg_hwnd, TIMER_TICK, 1000, 0);
    // Games only starts waiting; the recorder's watcher finds the game in front within 2 s and says (keep.cpp)
    keep_set(KEEP_WAITING, g_app.config.record_mode == RECORD_GAMES);
    if (g_app.config.setup_done) recording_begin();
    else log_line("main: nothing is recorded until the first-run setup is done");
    bm_start(); // a buffer move Rekodr was closed in the middle of carries on; one in the fallback goes home
    gamedb_start();
    online_begin();
    workerupd_start();
    automarks_apply(); // only what Tarkov's kill list reads: the recorder listens to the games
    plugins_scan(); // for Options: the recorder runs them and says how they are
    if (g_app.ui.setup_open) {
        g_setup_page = ImClamp(g_app.config.setup_page, 0, (i32)SETUP_PAGES - 1);
        ui_show(SCREEN_LIBRARY);
    }
    development_start();
    startup_fix_bare();
    run_command(command, "command line"); // a plain start opens the Library; `tray` keeps it hidden
    live_start();

    // The main loop. While the window is hidden or idle it sleeps in GetMessage; it only draws while shown, for a
    // few frames after input or a change, continuously while something animates (Present waits for vsync), and
    // when a playing video's next frame is due (ui.frame_due), waiting for it on a high-resolution timer.
    g_main_running = true;
    MSG msg;
    HANDLE frame_timer = CreateWaitableTimerExW(0, 0, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    while (!g_app.quitting) {
        Ui &ui = g_app.ui;
        bool draw = main_draw_now(ui);
        diag_beat();
        if (!draw && main_draw_later(ui) && frame_timer) {
            LARGE_INTEGER at;
            i64 left = ui.frame_due - now_us(); // at most a frame's gap: the clock's anchor can move (clock_anchor)
            if (left > 250000) left = 250000;
            at.QuadPart = -10 * (left > 0 ? left : 1); // relative, in 100 ns
            SetWaitableTimerEx(frame_timer, &at, 0, 0, 0, 0, 0);
            g_diag.waiting = 1;
            MsgWaitForMultipleObjectsEx(1, &frame_timer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            diag_beat();
            g_diag.waiting = 0;
        } else if (!draw) {
            g_diag.waiting = 1; // idle, not stuck
            BOOL got = GetMessageW(&msg, 0, 0, 0);
            diag_beat();
            g_diag.waiting = 0;
            if (got <= 0) {
                if (!g_app.quitting) log_line("main: %s", got ? "GetMessage failed" : "a quit message came");
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        while (PeekMessageW(&msg, 0, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                if (!g_app.quitting) log_line("main: a quit message came");
                g_app.quitting = true;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        main_gpu_lost();
        if (g_app.quitting) break;
        if (main_draw_now(ui)) {
            u64 t0 = GetTickCount64();
            ui.frame_due = 0; // the players that play on set it again
            ui_frame();
            u64 took = GetTickCount64() - t0;
            static bool first_drawn;
            if (!first_drawn) { // the start's time to the window's first frame; a start in the tray isn't timed
                first_drawn = true;
                if (t0 + took - g_started_ms < 60000) perf_sample(PERF_START, (i64)(t0 + took - g_started_ms));
            }
            frame_time_log(took, (i32)ui.screen);
            frame_parts_reset();
            if (ui.frames_left > 0) ui.frames_left--;
        }
        live_save(false);
    }

    g_main_running = false;
    main_recorder_ask();
    live_save(true);
    state_save(true);
    play_volume_flush(true);
    ed_save_record(); // an edit that couldn't be written before: one more try
    log_line("main: quitting");
    // Each part's stop, timed: the log names any that held the quit up
    struct { const char *name; void (*stop)(); } parts[] = {
        {"library", library_stop},     {"automarks", automarks_stop}, {"webcam", webcam_stop},
        {"sessions", sessions_stop},   {"workerupd", workerupd_stop}, {"raw", raw_quit},
        {"gamedb", gamedb_stop},       {"r2", r2_stop},               {"update", update_stop},
        {"backup", backup_stop},       {"telemetry", telemetry_stop}, {"recorder", main_recorder_stop},
        {"save", save_stop},
    };
    u64 quit_t0 = GetTickCount64();
    for (auto &part : parts) {
        u64 t0 = GetTickCount64();
#ifndef REKODR_RELEASE
        if (!strcmp(part.name, g_quit_crash)) RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, 0);
#endif
        part.stop();
        u64 took = GetTickCount64() - t0;
        if (took >= 200) log_line("main: %s took %llu ms to stop", part.name, took);
    }
    log_line("main: stopped in %llu ms", GetTickCount64() - quit_t0);
    tray_remove(g_app.msg_hwnd);
    ReleaseMutex(single);
    if (update_going_back()) {
        update_back_finish(single);
        return 0;
    }
    if (g_gpu_restart) {
        CloseHandle(single); // the mutex is gone before the new copy looks for it, however long this one takes to end
        DWORD started = main_restart_start(L"gpu");
        if (started) g_gpu_restart = false; // a crash from here on starts no second one
        if (started) log_line("main: started again (pid %lu)", started);
        else log_line("main: couldn't start again");
        log_flush();
    }
    return 0;
}
