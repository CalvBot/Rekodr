// The dev window's state (app\live.ps1). With REKODR_LIVE set, a test copy (REKODR_HOME) writes what's on screen to
// <home>\local\live.txt as it changes and when it quits, and opens the same way from it, so a copy restarted on a new
// build is where the last one was: the window's place and size, the screen, Options' tab and lists, the Library's
// filters, scroll and player, the Timeline's view, In, Out, playhead and muted rows, the editor's file, view and
// playhead, the help, the open popup and every window's scroll. REKODR_LIVE says where the window goes: "main" the
// primary monitor, "side" the rightmost (a game is in front on the main one).

struct LiveScroll { u32 id; f32 y; };

struct LiveState {
    i32  win_x, win_y, win_w, win_h; // the window, in screen pixels; win_w 0 = none saved
    i32  screen;
    bool help, news, privacy;
    i32  opt_tab, opt_filter, opt_apps_page, opt_folders_page, opt_hotkeys_page;
    char opt_find[64], opt_search[64];
    i32  lib_view, lib_range, lib_sort;
    i64  lib_from, lib_to;
    char lib_search[128], lib_game[64], lib_folder[64];
    f32  lib_scroll;
    char lib_playing[MAX_PATH * 3]; // the file the Library's player has open (UTF-8); empty = none
    f64  lib_pos;
    i64  tl_end, tl_span, tl_in, tl_out, tl_play, tl_marker; // tl_span 0 = the Timeline wasn't opened
    bool tl_follow;
    f32  tl_lanes;
    char tl_folder[MAX_PATH * 3];   // a reviewed session's folder; empty = the buffer
    char tl_muted[1024];            // the rows left out of Play (Timeline::muted)
    char tl_solo[1024];             // the rows soloed (Timeline::solo)
    char ed_path[MAX_PATH * 3];     // the file the editor has open (UTF-8); empty = none
    i32  ed_tab, ed_solo;
    f64  ed_from, ed_span, ed_pos, ed_adv;
    f32  ed_lanes;
    u32  popup;                     // the ImGui id of the popup at the bottom of the stack; 0 = none
    LiveScroll scrolls[32];         // windows scrolled down, by ImGui id
    i32  scroll_count;
};

enum LiveType : u8 { LV_I32, LV_I64, LV_F32, LV_F64, LV_BOOL, LV_STR };
struct LiveField { const char *key; LiveType type; u32 at, size; };
#define LIVE_F(key, type, f) {key, type, (u32)offsetof(LiveState, f), (u32)sizeof(LiveState::f)}
static const LiveField LIVE_FIELDS[] = {
    LIVE_F("win_x", LV_I32, win_x), LIVE_F("win_y", LV_I32, win_y), LIVE_F("win_w", LV_I32, win_w),
    LIVE_F("win_h", LV_I32, win_h), LIVE_F("screen", LV_I32, screen), LIVE_F("help", LV_BOOL, help),
    LIVE_F("news", LV_BOOL, news), LIVE_F("privacy", LV_BOOL, privacy), LIVE_F("opt_tab", LV_I32, opt_tab),
    LIVE_F("opt_filter", LV_I32, opt_filter), LIVE_F("opt_apps_page", LV_I32, opt_apps_page),
    LIVE_F("opt_folders_page", LV_I32, opt_folders_page), LIVE_F("opt_hotkeys_page", LV_I32, opt_hotkeys_page),
    LIVE_F("opt_find", LV_STR, opt_find), LIVE_F("opt_search", LV_STR, opt_search),
    LIVE_F("lib_view", LV_I32, lib_view), LIVE_F("lib_range", LV_I32, lib_range), LIVE_F("lib_sort", LV_I32, lib_sort),
    LIVE_F("lib_from", LV_I64, lib_from), LIVE_F("lib_to", LV_I64, lib_to), LIVE_F("lib_search", LV_STR, lib_search),
    LIVE_F("lib_game", LV_STR, lib_game), LIVE_F("lib_folder", LV_STR, lib_folder),
    LIVE_F("lib_scroll", LV_F32, lib_scroll), LIVE_F("lib_playing", LV_STR, lib_playing),
    LIVE_F("lib_pos", LV_F64, lib_pos), LIVE_F("tl_end", LV_I64, tl_end), LIVE_F("tl_span", LV_I64, tl_span),
    LIVE_F("tl_in", LV_I64, tl_in), LIVE_F("tl_out", LV_I64, tl_out), LIVE_F("tl_play", LV_I64, tl_play),
    LIVE_F("tl_marker", LV_I64, tl_marker), LIVE_F("tl_follow", LV_BOOL, tl_follow),
    LIVE_F("tl_lanes", LV_F32, tl_lanes), LIVE_F("tl_folder", LV_STR, tl_folder),
    LIVE_F("tl_muted", LV_STR, tl_muted), LIVE_F("tl_solo", LV_STR, tl_solo),
    LIVE_F("ed_path", LV_STR, ed_path), LIVE_F("ed_tab", LV_I32, ed_tab),
    LIVE_F("ed_solo", LV_I32, ed_solo),
    LIVE_F("ed_from", LV_F64, ed_from), LIVE_F("ed_span", LV_F64, ed_span), LIVE_F("ed_pos", LV_F64, ed_pos),
    LIVE_F("ed_adv", LV_F64, ed_adv), LIVE_F("ed_lanes", LV_F32, ed_lanes),
    LIVE_F("popup", LV_I32, popup),
};
#undef LIVE_F

// live.txt: "key = value" lines, then "scroll = <id> <y>" per scrolled window
static void live_text(const LiveState &s, char *out, i32 cap)
{
    i32 n = 0;
    auto room = [&]() { return n < cap ? (size_t)(cap - n) : 0; };
    for (const LiveField &f : LIVE_FIELDS) {
        const u8 *p = (const u8 *)&s + f.at;
        switch (f.type) {
        case LV_I32: n += snprintf(out + n, room(), "%s = %d\n", f.key, *(const i32 *)p); break;
        case LV_I64: n += snprintf(out + n, room(), "%s = %lld\n", f.key, (long long)*(const i64 *)p); break;
        case LV_F32: n += snprintf(out + n, room(), "%s = %.9g\n", f.key, *(const f32 *)p); break;
        case LV_F64: n += snprintf(out + n, room(), "%s = %.17g\n", f.key, *(const f64 *)p); break;
        case LV_BOOL: n += snprintf(out + n, room(), "%s = %d\n", f.key, *(const bool *)p ? 1 : 0); break;
        case LV_STR: n += snprintf(out + n, room(), "%s = %s\n", f.key, (const char *)p); break;
        }
    }
    for (i32 i = 0; i < s.scroll_count; i++)
        n += snprintf(out + n, room(), "scroll = %u %.9g\n", s.scrolls[i].id, s.scrolls[i].y);
}

static void live_parse(char *text, LiveState *s)
{
    *s = {};
    s->ed_solo = -1;
    for (char *line = strtok(text, "\r\n"); line; line = strtok(0, "\r\n")) {
        char *eq = strstr(line, " = ");
        if (!eq) continue;
        *eq = 0;
        const char *v = eq + 3;
        if (!strcmp(line, "scroll")) {
            if (s->scroll_count >= COUNT(s->scrolls)) continue;
            char *end;
            LiveScroll &sc = s->scrolls[s->scroll_count];
            sc.id = (u32)strtoul(v, &end, 10);
            sc.y = strtof(end, 0);
            if (sc.id) s->scroll_count++;
            continue;
        }
        for (const LiveField &f : LIVE_FIELDS) {
            if (strcmp(line, f.key)) continue;
            u8 *p = (u8 *)s + f.at;
            switch (f.type) {
            case LV_I32: *(i32 *)p = (i32)strtoll(v, 0, 10); break;
            case LV_I64: *(i64 *)p = strtoll(v, 0, 10); break;
            case LV_F32: *(f32 *)p = strtof(v, 0); break;
            case LV_F64: *(f64 *)p = strtod(v, 0); break;
            case LV_BOOL: *(bool *)p = *v == '1'; break;
            case LV_STR: snprintf((char *)p, f.size, "%s", v); break;
            }
        }
    }
}

// Where the window opens: where it was when that's on `work` (the monitor it goes on), else its size centred there.
// Never bigger than `work`.
static RECT live_place_rect(RECT was, RECT work)
{
    i32 w = ImMin((i32)(was.right - was.left), (i32)(work.right - work.left));
    i32 h = ImMin((i32)(was.bottom - was.top), (i32)(work.bottom - work.top));
    POINT mid = {(was.left + was.right) / 2, (was.top + was.bottom) / 2};
    i32 x = work.left + (work.right - work.left - w) / 2, y = work.top + (work.bottom - work.top - h) / 2;
    if (PtInRect(&work, mid)) {
        x = ImClamp((i32)was.left, (i32)work.left, (i32)work.right - w);
        y = ImClamp((i32)was.top, (i32)work.top, (i32)work.bottom - h);
    }
    return {x, y, x + w, y + h};
}

// What's still to be put back once its screen has what it needs. The Timeline's view waits for its buffer to be
// read, whenever the Timeline is first opened; LIVE_DATA is waited for (15 s at most) before the popup and scrolls.
enum { LIVE_TIMELINE = 1, LIVE_EDITOR = 2, LIVE_PLAYER = 4, LIVE_LIB_SCROLL = 8, LIVE_POPUP = 16, LIVE_SCROLLS = 32 };
enum { LIVE_DATA = LIVE_EDITOR | LIVE_PLAYER | LIVE_LIB_SCROLL };

static struct {
    bool      on;      // REKODR_LIVE is set in a test copy
    bool      side;    // the window goes on the rightmost monitor
    Path      file;
    LiveState want;    // read at start
    u32       waiting; // LIVE_* still to put back
    u64       started; // GetTickCount64 at live_start
    i32       frames;  // frames drawn since then
    i32       popup_frame; // the frame the popup was opened again in
    u64       written; // GetTickCount64 of the last write
    char      last[16384];
} g_livestate;

static void live_load()
{
    wchar_t v[16] = {};
    if (!is_test_copy() || !GetEnvironmentVariableW(L"REKODR_LIVE", v, COUNT(v)) || !v[0]) return;
    g_livestate.on = true;
    g_livestate.side = !wcscmp(v, L"side");
    g_livestate.file = path_join(g_app.paths.local_dir, L"live.txt");
    g_livestate.want.ed_solo = -1;
    if (char *text = read_file(g_livestate.file.s, 0)) {
        live_parse(text, &g_livestate.want);
        free(text);
    }
    log_line("live: on, the window on the %s monitor, %s", g_livestate.side ? "rightmost" : "main",
             g_livestate.want.win_w ? "where it was" : "nothing saved yet");
}

static bool live_main() { return g_livestate.on && !g_livestate.side; }

// ui_init: the window's place, given the default one (x, y, w, h) on the monitor whose work area is `work`
static void live_place(const RECT &work, i32 *x, i32 *y, i32 *w, i32 *h)
{
    const LiveState &s = g_livestate.want;
    if (!g_livestate.on || s.win_w <= 0 || s.win_h <= 0) return;
    RECT r = live_place_rect({s.win_x, s.win_y, s.win_x + s.win_w, s.win_y + s.win_h}, work);
    *x = r.left;
    *y = r.top;
    *w = r.right - r.left;
    *h = r.bottom - r.top;
}

// After the start's own command ("open"): the screen and what needs nothing loaded; the rest waits in live_frame
static void live_start()
{
    if (!g_livestate.on) return;
    const LiveState &s = g_livestate.want;
    g_livestate.started = GetTickCount64();
    if (s.ed_path[0]) {
        editor_open_file(s.ed_path);
        g_livestate.waiting |= LIVE_EDITOR;
    }
    Ui &ui = g_app.ui;
    if (!ui.setup_open) ui.screen = (Screen)ImClamp(s.screen, 0, (i32)SCREEN_OPTIONS);
    ui.help_open = s.help;
    ui.news_open = ui.news_since = s.news;
    ui.privacy_open = s.privacy;
    OptionsUi &o = g_app.options;
    o.tab = ImClamp(s.opt_tab, 0, OPT_TAB_COUNT - 1);
    str_set(o.find, s.opt_find);
    str_set(o.search, s.opt_search);
    o.filter = s.opt_filter;
    o.apps_page = s.opt_apps_page;
    o.folders_page = s.opt_folders_page;
    o.hotkeys_page = s.opt_hotkeys_page;
    o.order_dirty = true;
    Library &lib = g_app.library;
    lib.view = s.lib_view == LIB_SESSIONS ? LIB_SESSIONS : LIB_CLIPS;
    lib.range = s.lib_range;
    lib.range_from = s.lib_from;
    lib.range_to = s.lib_to;
    lib.sort = s.lib_sort;
    str_set(lib.search, s.lib_search);
    str_set(lib.game, s.lib_game);
    str_set(lib.folder, s.lib_folder);
    lib_refilter();
    if (s.lib_playing[0]) g_livestate.waiting |= LIVE_PLAYER;
    if (s.lib_scroll > 0) g_livestate.waiting |= LIVE_LIB_SCROLL;
    utf8_to_wide(s.tl_folder, g_app.timeline.folder.s, MAX_PATH);
    if (s.tl_span) g_livestate.waiting |= LIVE_TIMELINE;
    if (s.popup) g_livestate.waiting |= LIVE_POPUP;
    if (s.scroll_count) g_livestate.waiting |= LIVE_SCROLLS;
    ui_wake();
}

static void live_timeline()
{
    const LiveState &s = g_livestate.want;
    Timeline &tl = g_app.timeline;
    tl.view_end_us = s.tl_end;
    tl.view_span_us = s.tl_span;
    tl.follow = s.tl_follow;
    tl.sel_in = s.tl_in;
    tl.sel_out = s.tl_out;
    tl.playhead_us = s.tl_play;
    tl.marker_pick = s.tl_marker;
    tl.lane_scroll = s.tl_lanes;
    str_set(tl.muted, s.tl_muted);
    str_set(tl.solo, s.tl_solo);
    g_livestate.waiting &= ~LIVE_TIMELINE;
}

// Each frame, right after NewFrame: puts back what has become possible
static void live_frame()
{
    if (!g_livestate.on) return;
    g_livestate.frames++;
    if (!(g_livestate.waiting & ~LIVE_TIMELINE)) {
        if (g_livestate.waiting && g_app.timeline.loaded) live_timeline();
        return;
    }
    ui_wake(2);
    LiveState &s = g_livestate.want;
    Library &lib = g_app.library;
    Timeline &tl = g_app.timeline;
    Editor &ed = g_app.editor;
    if ((g_livestate.waiting & LIVE_TIMELINE) && tl.loaded) live_timeline();
    if ((g_livestate.waiting & LIVE_PLAYER) && lib.scanned) {
        wchar_t want[MAX_PATH];
        utf8_to_wide(s.lib_playing, want, MAX_PATH);
        for (i32 i = 0; i < lib.item_count; i++)
            if (!_wcsicmp(lib_item_path(lib.items[i]).s, want)) {
                library_play(lib.items[i]);
                lib.player.start_at = s.lib_pos;
                break;
            }
        g_livestate.waiting &= ~LIVE_PLAYER;
    }
    if ((g_livestate.waiting & LIVE_LIB_SCROLL) && lib.scanned && g_livestate.frames > 2) {
        lib.scroll = lib.scroll_to = s.lib_scroll;
        g_livestate.waiting &= ~LIVE_LIB_SCROLL;
    }
    if (g_livestate.waiting & LIVE_EDITOR) {
        if (ed.open) {
            ed.tab = s.ed_tab;
            ed.solo = s.ed_solo;
            if (s.ed_span > 0) {
                ed.view_from = s.ed_from;
                ed.view_span = s.ed_span;
            }
            ed.lane_scroll = s.ed_lanes;
            ed.adv_u = s.ed_adv;
            if (ed.player.loaded) player_seek(&ed.player, s.ed_pos);
            else ed.player.start_at = s.ed_pos;
            g_livestate.waiting &= ~LIVE_EDITOR;
        } else if (!ed.pending[0]) g_livestate.waiting &= ~LIVE_EDITOR; // it never turned up
    }
    // Data that never comes is given up on, so the popup and scrolls still come back
    if ((g_livestate.waiting & LIVE_DATA) && GetTickCount64() - g_livestate.started > 15000) {
        log_line("live: gave up waiting to put back %u", g_livestate.waiting & LIVE_DATA);
        g_livestate.waiting &= ~LIVE_DATA;
    }
    if (g_livestate.waiting & LIVE_DATA) return;
    ImGuiContext &g = *GImGui;
    if (g_livestate.waiting & LIVE_POPUP) {
        if (!g_livestate.popup_frame) {
            if (g_livestate.frames > 3 && !g.OpenPopupStack.Size) {
                ImGui::OpenPopupEx(s.popup);
                g_livestate.popup_frame = g_livestate.frames;
            }
        } else if (g_livestate.frames - g_livestate.popup_frame > 10) {
            // A popup only its own code can fill (a card's menu with no card) isn't drawn: closed again
            if (g.OpenPopupStack.Size && g.OpenPopupStack[0].PopupId == s.popup &&
                !(g.OpenPopupStack[0].Window && g.OpenPopupStack[0].Window->Active))
                ImGui::ClosePopupToLevel(0, false);
            g_livestate.waiting &= ~LIVE_POPUP;
        }
    }
    if (g_livestate.waiting & LIVE_SCROLLS) {
        bool left = false;
        for (i32 i = 0; i < s.scroll_count; i++) {
            LiveScroll &sc = s.scrolls[i];
            if (!sc.id) continue;
            ImGuiWindow *w = ImGui::FindWindowByID(sc.id);
            if (w && w->ScrollMax.y + 0.5f >= sc.y) {
                w->ScrollTarget.y = sc.y;
                w->ScrollTargetCenterRatio.y = 0;
                sc.id = 0;
            } else left = true;
        }
        if (!left || g_livestate.frames > 120) g_livestate.waiting &= ~LIVE_SCROLLS;
    }
}

// What's on screen now
static void live_capture(LiveState *s)
{
    LiveState was = *s;
    *s = {};
    const Ui &ui = g_app.ui;
    RECT r;
    if (ui.hwnd && !IsIconic(ui.hwnd) && GetWindowRect(ui.hwnd, &r)) {
        MONITORINFO mi = {sizeof mi};
        if (IsZoomed(ui.hwnd) && GetMonitorInfoW(MonitorFromWindow(ui.hwnd, MONITOR_DEFAULTTONEAREST), &mi))
            r = mi.rcWork; // a maximised window's edges hang off its monitor
        s->win_x = r.left;
        s->win_y = r.top;
        s->win_w = r.right - r.left;
        s->win_h = r.bottom - r.top;
    } else {
        s->win_x = was.win_x;
        s->win_y = was.win_y;
        s->win_w = was.win_w;
        s->win_h = was.win_h;
    }
    s->screen = ui.screen;
    s->help = ui.help_open;
    s->news = ui.news_open;
    s->privacy = ui.privacy_open;
    const OptionsUi &o = g_app.options;
    s->opt_tab = o.tab;
    s->opt_filter = o.filter;
    s->opt_apps_page = o.apps_page;
    s->opt_folders_page = o.folders_page;
    s->opt_hotkeys_page = o.hotkeys_page;
    str_set(s->opt_find, o.find);
    str_set(s->opt_search, o.search);
    const Library &lib = g_app.library;
    s->lib_view = lib.view;
    s->lib_range = lib.range;
    s->lib_sort = lib.sort;
    s->lib_from = lib.range_from;
    s->lib_to = lib.range_to;
    str_set(s->lib_search, lib.search);
    str_set(s->lib_game, lib.game);
    str_set(s->lib_folder, lib.folder);
    s->lib_scroll = lib.scroll_to;
    if (lib.player.open) {
        wide_to_utf8(lib.player.path.s, s->lib_playing, COUNT(s->lib_playing));
        s->lib_pos = lib.player.pos;
    }
    // The Timeline's view as it was saved, until it's been put back
    const Timeline &tl = g_app.timeline;
    if (g_livestate.waiting & LIVE_TIMELINE) {
        s->tl_end = g_livestate.want.tl_end;
        s->tl_span = g_livestate.want.tl_span;
        s->tl_in = g_livestate.want.tl_in;
        s->tl_out = g_livestate.want.tl_out;
        s->tl_play = g_livestate.want.tl_play;
        s->tl_marker = g_livestate.want.tl_marker;
        s->tl_follow = g_livestate.want.tl_follow;
        s->tl_lanes = g_livestate.want.tl_lanes;
        str_set(s->tl_muted, g_livestate.want.tl_muted);
        str_set(s->tl_solo, g_livestate.want.tl_solo);
    } else {
        s->tl_end = tl.view_end_us;
        s->tl_span = tl.view_span_us;
        s->tl_in = tl.sel_in;
        s->tl_out = tl.sel_out;
        s->tl_play = tl.playhead_us;
        s->tl_marker = tl.marker_pick;
        s->tl_follow = tl.follow;
        s->tl_lanes = tl.lane_scroll;
        str_set(s->tl_muted, tl.muted);
        str_set(s->tl_solo, tl.solo);
    }
    wide_to_utf8(tl.folder.s, s->tl_folder, COUNT(s->tl_folder));
    const Editor &ed = g_app.editor;
    s->ed_solo = -1;
    if (ed.open) {
        wide_to_utf8(ed.path.s, s->ed_path, COUNT(s->ed_path));
        s->ed_tab = ed.tab;
        s->ed_solo = ed.solo;
        s->ed_from = ed.view_from;
        s->ed_span = ed.view_span;
        s->ed_pos = ed.player.pos;
        s->ed_adv = ed.adv_u;
        s->ed_lanes = ed.lane_scroll;
    }
    ImGuiContext *g = ImGui::GetCurrentContext();
    if (!g) return;
    if (g->OpenPopupStack.Size) s->popup = g->OpenPopupStack[0].PopupId;
    for (ImGuiWindow *w : g->Windows)
        if (w->Active && w->Scroll.y > 0.5f && s->scroll_count < COUNT(s->scrolls))
            s->scrolls[s->scroll_count++] = {w->ID, w->Scroll.y};
}

// The main loop, every turn: writes live.txt when what's on screen changed, at most 5 times a second (`now`: at
// once, as it quits). Nothing is written until what was saved has been put back.
static void live_save(bool now)
{
    if (!g_livestate.on || ((g_livestate.waiting & ~LIVE_TIMELINE) && !now)) return;
    u64 ms = GetTickCount64();
    if (!now && ms - g_livestate.written < 200) return;
    static LiveState s;
    live_capture(&s);
    static char text[sizeof g_livestate.last];
    live_text(s, text, sizeof text);
    if (!strcmp(text, g_livestate.last)) return;
    if (!write_whole_file(g_livestate.file.s, text)) {
        log_line("live: couldn't write %ls (%lu)", g_livestate.file.s, GetLastError());
        return;
    }
    str_set(g_livestate.last, text);
    g_livestate.written = ms;
}
