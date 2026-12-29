// Options: every setting.
//
// Every change applies at once: it's written to settings.txt (config_save) and handed to whatever uses it
// (options_apply). There's no Save button. Text and number boxes count only when the edit is finished (Enter or
// clicking away), so a half-typed bitrate never restarts the capture.
//
// Layout rules (docs/SPEC.md, "UI rules"): fixed-width controls, fixed-size paged lists whose order is frozen while
// Options is open, and settings that don't apply are disabled, never hidden.

#include <shobjidl.h>
#include <math.h>

// What a change touches, for options_apply.
enum : u32 {
    APPLY_RECORDER = 1, // recorder_settings_changed: capture, encoder, buffer folder and limits
    APPLY_AUDIO = 2,    // audio_config_changed: app categories, names, the mic
    APPLY_HOTKEYS = 4,  // the recorder takes the hotkeys again, as config.ini has them
    APPLY_BACKGROUND = 8, // the recorder reads config.ini again: Activity, plugins, Auto markers, achievements
};

// The Apps tabs: not sorted yet, recorded (as a game, an app or chat), never recorded, and the folder rules.
enum AppsFilter : i32 { FILTER_NEW, FILTER_INCLUDED, FILTER_IGNORED, FILTER_FOLDERS };

static f32 dp(f32 v) { return v * g_dpi_scale; }

static void options_apply(u32 what)
{
    config_save(g_app.config, g_app.paths);
    if (what & APPLY_RECORDER) {
        recorder_stepdown_reset();
        recorder_config_changed();
    }
    if (what & APPLY_AUDIO) audio_config_changed();
    if (what & APPLY_HOTKEYS) {
        recorder_hotkeys(true);
        recorder_config_changed();
    }
    if (what & APPLY_BACKGROUND) recorder_config_changed();
    ui_wake();
}

// ---------------------------------------------------------------------------------------------------------------
// Start with Windows: a "Rekodr" value under HKCU\...\Run, and nothing else keeps the choice. A new install sets it
// (on by default) and the setup and Options turn it on or off. Windows' own switch for it (StartupApproved, Task
// Manager's Disabled) is left alone, so it still wins. A test copy leaves the Run value alone and keeps the switch in
// g_startup_test_on.

static const wchar_t *RUN_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

// The Run value: this exe with `tray`, so the start with Windows stays in the tray (a start by hand opens the Library)
static void startup_command(wchar_t *out, i32 cap)
{
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(0, exe, MAX_PATH);
    swprintf(out, cap, L"\"%s\" tray", exe);
}

// The Run value as it is now. Returns false if there's none.
static bool startup_read(wchar_t *out, i32 cap)
{
    DWORD bytes = (DWORD)(cap * sizeof(wchar_t));
    out[0] = 0;
    return RegGetValueW(HKEY_CURRENT_USER, RUN_KEY, L"rekodr", RRF_RT_REG_SZ, 0, out, &bytes) == ERROR_SUCCESS;
}

static bool g_startup_test_on = true;

// Whether this exe is the Run value
static bool startup_on()
{
    if (is_test_copy()) return g_startup_test_on;
    wchar_t now[MAX_PATH + 16], cmd[MAX_PATH + 16];
    startup_command(cmd, COUNT(cmd));
    return startup_read(now, COUNT(now)) && !_wcsicmp(now, cmd);
}

static void startup_set(bool on)
{
    wchar_t cmd[MAX_PATH + 16];
    startup_command(cmd, COUNT(cmd));
    if (is_test_copy()) {
        g_startup_test_on = on;
        log_line("start with Windows %s; a test copy leaves the Run key alone (it would %s HKCU\\%ls\\rekodr%s%ls)",
                 on ? "on" : "off", on ? "set" : "delete", RUN_KEY, on ? " = " : "", on ? cmd : L"");
        return;
    }
    HKEY key = 0;
    LSTATUS r = RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_SET_VALUE, &key);
    if (r == ERROR_SUCCESS) {
        if (on) r = RegSetValueExW(key, L"rekodr", 0, REG_SZ, (const BYTE *)cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t)));
        else {
            r = RegDeleteValueW(key, L"rekodr");
            if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS; // already gone
        }
        RegCloseKey(key);
    }
    if (r == ERROR_SUCCESS) log_line("start with Windows %s", on ? "on" : "off");
    else log_line("start with Windows: updating the Run key failed (%d)", (int)r);
}

// Whether the Run value `now` starts `exe` with no command, which would open the Library at every sign-in
static bool startup_bare(const wchar_t *now, const wchar_t *exe)
{
    wchar_t bare[MAX_PATH + 16];
    swprintf(bare, COUNT(bare), L"\"%s\"", exe);
    return !_wcsicmp(now, bare);
}

// At a start: a Run value that starts this exe with no command is written again with `tray`
static void startup_fix_bare()
{
    wchar_t now[MAX_PATH + 16], exe[MAX_PATH] = {};
    GetModuleFileNameW(0, exe, MAX_PATH);
    if (is_test_copy() || !startup_read(now, COUNT(now)) || !startup_bare(now, exe)) return;
    startup_set(true);
}


// ---------------------------------------------------------------------------------------------------------------
// Monitors on every GPU, in monitors_each's order (the first GPU's first), with the names Display settings shows.

// Each listed monitor's place on the desktop, by output index, for the popups' monitor map
static RECT g_monitor_rect[16];

static void options_list_monitors()
{
    OptionsUi &o = g_app.options;
    o.monitor_count = 0;

    // GDI device name (\\.\DISPLAY1) -> monitor name
    static DISPLAYCONFIG_PATH_INFO paths[32];
    static DISPLAYCONFIG_MODE_INFO modes[64];
    UINT32 np = COUNT(paths), nm = COUNT(modes);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths, &nm, modes, 0) != ERROR_SUCCESS) np = 0;

    monitors_each([&](i32, i32, const DXGI_OUTPUT_DESC &d) {
        if (o.monitor_count >= COUNT(o.monitors)) return false;
        g_monitor_rect[o.monitor_count] = d.DesktopCoordinates;
        MonitorInfo *m = &o.monitors[o.monitor_count++];
        *m = {};
        m->width = d.DesktopCoordinates.right - d.DesktopCoordinates.left;
        m->height = d.DesktopCoordinates.bottom - d.DesktopCoordinates.top;
        m->primary = d.DesktopCoordinates.left == 0 && d.DesktopCoordinates.top == 0;
        DEVMODEW mode = {};
        mode.dmSize = sizeof mode;
        if (EnumDisplaySettingsW(d.DeviceName, ENUM_CURRENT_SETTINGS, &mode))
            m->hz = display_hz(mode.dmDisplayFrequency);
        wide_to_utf8(d.DeviceName[0] == '\\' ? d.DeviceName + 4 : d.DeviceName, m->name, sizeof m->name);
        for (UINT32 k = 0; k < np; k++) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME src = {};
            src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            src.header.size = sizeof src;
            src.header.adapterId = paths[k].sourceInfo.adapterId;
            src.header.id = paths[k].sourceInfo.id;
            DISPLAYCONFIG_TARGET_DEVICE_NAME tgt = {};
            tgt.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
            tgt.header.size = sizeof tgt;
            tgt.header.adapterId = paths[k].targetInfo.adapterId;
            tgt.header.id = paths[k].targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&src.header) || DisplayConfigGetDeviceInfo(&tgt.header)) continue;
            if (_wcsicmp(src.viewGdiDeviceName, d.DeviceName) || !tgt.monitorFriendlyDeviceName[0]) continue;
            wide_to_utf8(tgt.monitorFriendlyDeviceName, m->name, sizeof m->name);
            break;
        }
        return true;
    });
}

// ---------------------------------------------------------------------------------------------------------------
// Controls. A page is built from cards (opt_card_begin/end) holding rows (opt_row_begin/end): the setting's name on
// the left with at most one short dim line under it, its control right-aligned. Rows have fixed heights and
// controls fixed widths, so nothing moves when a value changes. The opt_card, opt_row, opt_combo, opt_keycaps,
// opt_pill and opt_pager helpers are generic and could move to the kit in ui.cpp.

static const f32 OPT_PAD = 16;     // a card's padding left and right
static const f32 OPT_FIELD_W = 84; // a number box
static const f32 OPT_UNIT_W = 44;  // the unit after it ("Mbps", "hours")

// The marker colours as a row of dots, as the marker pop-up draws them: the one picked has a ring of the text colour
// around it, the one under the mouse grows a little. Returns true when a click picked another; never colour 0 (none).
static const f32 OPT_DOT = 18, OPT_DOT_GAP = 8;
static f32 opt_colour_dots_w() { return dp(OPT_DOT) * (COUNT(MARKER_COLOURS) - 1) + dp(OPT_DOT_GAP) * (COUNT(MARKER_COLOURS) - 2); }

static bool opt_colour_dots(const char *id, ImVec2 at, u8 *colour)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 d = dp(OPT_DOT), fh = ImGui::GetFrameHeight(), y = at.y + floorf((fh - d) / 2);
    bool changed = false;
    ImGui::PushID(id);
    for (i32 k = 1; k < COUNT(MARKER_COLOURS); k++) {
        ImVec2 a(at.x + (k - 1) * (d + dp(OPT_DOT_GAP)), y);
        ImGui::SetCursorScreenPos(a);
        ImGui::PushID(k);
        if (ImGui::InvisibleButton("##dot", ImVec2(d, d)) && *colour != k) {
            *colour = (u8)k;
            changed = true;
        }
        bool hot = ImGui::IsItemHovered();
        kit_tip(MARKER_COLOURS[k].name);
        ImGui::PopID();
        ImVec2 c(a.x + d / 2, a.y + d / 2);
        if (*colour == k) {
            dl->AddCircleFilled(c, d / 2 + dp(4), col32(COL_TEXT), 24);
            dl->AddCircleFilled(c, d / 2 + dp(2), col32(COL_PANEL), 24);
        }
        dl->AddCircleFilled(c, d / 2 + (hot ? dp(1) : 0), col32(MARKER_COLOURS[k].rgb), 24);
    }
    ImGui::PopID();
    return changed;
}

// A text box whose edit counts only once it's finished. Returns true then, with the text in `out`.
static bool opt_text(const char *id, const char *current, f32 width, ImGuiInputTextFlags flags, const char *hint,
                     char *out, i32 cap)
{
    OptionsUi &o = g_app.options;
    bool active = ImGui::GetActiveID() == ImGui::GetID(id);
    char shown[MAX_PATH * 3];
    str_set(shown, current);
    char *buf = active ? o.edit : shown;
    ImGui::SetNextItemWidth(width);
    if (hint) ImGui::InputTextWithHint(id, hint, buf, sizeof o.edit, flags);
    else ImGui::InputText(id, buf, sizeof o.edit, flags);
    if (ImGui::IsItemActivated()) str_set(o.edit, current);
    if (!ImGui::IsItemDeactivatedAfterEdit()) return false;
    snprintf(out, cap, "%s", o.edit);
    return true;
}

// A number box; a click selects its whole value, so typing replaces it. Returns true when an edit finished with a
// different number; it's clamped to lo..hi. With
// `blank_zero`, 0 shows as an empty box (and an empty box means 0).
static bool opt_number(const char *id, f64 *v, f64 lo, f64 hi, f32 width, bool blank_zero = false, const char *hint = 0)
{
    char cur[64] = "";
    if (!(blank_zero && *v == 0)) snprintf(cur, sizeof cur, "%g", *v);
    char text[64];
    if (!opt_text(id, cur, width, ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_AutoSelectAll, hint, text, sizeof text))
        return false;
    char *s = trim(text);
    f64 n = 0;
    if (*s) {
        char *end = 0;
        n = strtod(s, &end);
        if (end == s) return false;
        if (n < lo) n = lo;
        if (n > hi) n = hi;
    } else if (!blank_zero) {
        return false;
    }
    if (n == *v) return false;
    *v = n;
    return true;
}

static bool opt_f32(const char *id, f32 *v, f64 lo, f64 hi, f32 width)
{
    f64 d = *v;
    if (!opt_number(id, &d, lo, hi, width)) return false;
    *v = (f32)d;
    return true;
}

static bool opt_i32(const char *id, i32 *v, f64 lo, f64 hi, f32 width)
{
    f64 d = *v;
    if (!opt_number(id, &d, lo, hi, width)) return false;
    d = floor(d + 0.5);
    if ((i32)d == *v) return false;
    *v = (i32)d;
    return true;
}

// Text in `font` at p, cut short with an ellipsis before max_x. Fades inside BeginDisabled like the widgets.
static void opt_text_at(ImDrawList *dl, ImFont *font, ImVec2 p, u32 col, const char *text, f32 max_x)
{
    if (max_x <= p.x) return;
    ImGui::PushFont(font);
    ImGui::PushStyleColor(ImGuiCol_Text, rgb(col));
    ImGui::RenderTextEllipsis(dl, p, ImVec2(max_x, p.y + ImGui::GetFontSize()), max_x, max_x, text, 0, 0);
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

// `text` cut in the middle ("C:\Users\...\bin\ffmpeg.exe") to fit `room` in `font`: `text` itself when it fits, else
// `buf`.
static const char *text_cut_mid(ImFont *font, const char *text, f32 room, char *buf, i32 cap)
{
    f32 size = font->FontSize;
    const char *draw = text;
    i32 n = (i32)strlen(text), head = n / 2, tail = n - head;
    while (font->CalcTextSizeA(size, FLT_MAX, 0, draw).x > room && head + tail > 0) {
        // Drop a whole character from the longer side, never half of a UTF-8 one
        if (head >= tail) do head--; while (head > 0 && (text[head] & 0xC0) == 0x80);
        else do tail--; while (tail > 0 && (text[n - tail] & 0xC0) == 0x80);
        snprintf(buf, cap, "%.*s...%s", head, text, text + n - tail);
        draw = buf;
    }
    return draw;
}

// The same as opt_text_at, cut in the middle when it is too long, for paths.
static void opt_text_mid(ImDrawList *dl, ImFont *font, ImVec2 p, u32 col, const char *text, f32 max_x)
{
    f32 room = max_x - p.x;
    if (room <= 0) return;
    char buf[1024];
    dl->AddText(font, font->FontSize, p, col32(col), text_cut_mid(font, text, room, buf, sizeof buf));
}

// The same, ending at right_x (and starting no further left than min_x).
static void opt_text_right(ImDrawList *dl, ImFont *font, f32 right_x, f32 y, u32 col, const char *text, f32 min_x)
{
    ImGui::PushFont(font);
    f32 w = ImGui::CalcTextSize(text).x;
    ImGui::PopFont();
    opt_text_at(dl, font, ImVec2(fmaxf(min_x, right_x - w), y), col, text, right_x + 1);
}

static f32 text_w(ImFont *font, const char *text)
{
    ImGui::PushFont(font);
    f32 w = ImGui::CalcTextSize(text).x;
    ImGui::PopFont();
    return w;
}

// A small rounded tag: a count on a tab, "new" on an app. p is its left end, vertically centred.
static f32 opt_pill_w(const char *text) { return fmaxf(dp(18), text_w(g_font_small, text) + dp(12)); }
static void opt_pill(ImDrawList *dl, ImVec2 p, const char *text, u32 fill, u32 ink)
{
    f32 h = dp(18), w = opt_pill_w(text);
    dl->AddRectFilled(ImVec2(p.x, p.y - h / 2), ImVec2(p.x + w, p.y + h / 2), col32(fill), h / 2);
    f32 tw = text_w(g_font_small, text);
    opt_text_at(dl, g_font_small, ImVec2(floorf(p.x + (w - tw) / 2), floorf(p.y - g_font_small->FontSize / 2) - 1), ink,
                text, p.x + w);
}

// Search: does every word of `q` (split at spaces) appear, in any case, in one of the `n` texts? Null texts are
// skipped; a query of no words matches nothing.
static bool opt_search_match(const char *q, const char *const *texts, i32 n)
{
    bool any = false;
    for (const char *w = q; *w;) {
        while (*w == ' ') w++;
        i32 len = 0;
        while (w[len] && w[len] != ' ') len++;
        if (!len) break;
        bool found = false;
        for (i32 i = 0; i < n && !found; i++)
            for (const char *h = texts[i]; h && *h && !found; h++) found = !_strnicmp(h, w, len);
        if (!found) return false;
        any = true;
        w += len;
    }
    return any;
}

// The settings search draws every page but Apps one after another and shows only the rows that match, each under
// its page's name and its section's caption, working as on their page. What isn't shown is drawn hidden: clipped
// to nothing, so it takes no clicks, and the cursor goes back to where the hiding began, so it takes no room.
struct OptSearch {
    bool on;
    const char *q;
    const char *page, *icon; // the page being drawn
    const char *section;     // its last opt_section
    bool page_shown, section_shown, row_shown;
    const char *find;        // opt_find: the next row's own words
    bool force;              // opt_find_force: the next row is shown
    i32 shown;               // rows shown
    bool hidden;
    ImVec2 cursor, prev_line, max_pos, ideal_max, line_size, prev_line_size;
};
static OptSearch g_search;

// Words the next row is also found by, for a row that draws its name by hand (or has none, as a hotkey).
static void opt_find(const char *words) { g_search.find = words; }
static void opt_find_force(bool show) { g_search.force = show; }

static void opt_hide()
{
    OptSearch &s = g_search;
    if (s.hidden) return;
    ImGuiWindow *w = ImGui::GetCurrentWindow();
    s.cursor = w->DC.CursorPos;
    s.prev_line = w->DC.CursorPosPrevLine;
    s.max_pos = w->DC.CursorMaxPos;
    s.ideal_max = w->DC.IdealMaxPos;
    s.line_size = w->DC.CurrLineSize;
    s.prev_line_size = w->DC.PrevLineSize;
    ImGui::PushClipRect(ImVec2(-1e6f, -1e6f), ImVec2(-1e6f, -1e6f), false);
    s.hidden = true;
}

static void opt_show()
{
    OptSearch &s = g_search;
    if (!s.hidden) return;
    ImGui::PopClipRect();
    ImGuiWindow *w = ImGui::GetCurrentWindow();
    w->DC.CursorPos = s.cursor;
    w->DC.CursorPosPrevLine = s.prev_line;
    w->DC.CursorMaxPos = s.max_pos;
    w->DC.IdealMaxPos = s.ideal_max;
    w->DC.CurrLineSize = s.line_size;
    w->DC.PrevLineSize = s.prev_line_size;
    s.hidden = false;
}

// A shown row's page name and section caption, the first time each has one
static void opt_search_heads()
{
    OptSearch &s = g_search;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (!s.page_shown) {
        s.page_shown = true;
        if (s.shown) ImGui::Dummy(ImVec2(0, dp(10)));
        ImVec2 p = ImGui::GetCursorScreenPos();
        f32 h = g_font_bold->FontSize;
        ImGui::PushFont(g_font_icon);
        f32 iw = ImGui::CalcTextSize(s.icon).x;
        dl->AddText(ImVec2(p.x + dp(4), floorf(p.y + (h - g_font_icon->FontSize) / 2)), col32(COL_DIM), s.icon);
        ImGui::PopFont();
        opt_text_at(dl, g_font_bold, ImVec2(p.x + dp(4) + iw + dp(10), p.y), COL_TEXT, s.page, p.x + ImGui::GetContentRegionAvail().x);
        ImGui::Dummy(ImVec2(0, h + dp(4)));
    }
    if (!s.section_shown && s.section) {
        s.section_shown = true;
        ImGui::PushFont(g_font_small);
        ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_DIM));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + dp(4));
        ImGui::TextUnformatted(s.section);
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - dp(4));
    }
}

// Is a row with this name and line shown? Shows or hides what follows. A row with neither and no opt_find words
// goes with the row before it in its card (the second line of a setting, a list's empty rows).
static bool opt_search_row(const char *name, const char *sub, bool first_in_card)
{
    OptSearch &s = g_search;
    const char *find = s.find;
    bool force = s.force;
    s.find = 0;
    s.force = false;
    bool show = force;
    if (!show && !name && !find) show = s.row_shown && !first_in_card;
    else if (!show) {
        const char *texts[] = {name, sub, find, s.section};
        show = opt_search_match(s.q, texts, COUNT(texts));
    }
    s.row_shown = show;
    if (!show) {
        opt_hide();
        return false;
    }
    opt_show();
    s.shown++;
    return true;
}

// Cards: a raised panel as tall as what's drawn in it. The draw list is split so the panel goes under its rows.
struct OptCard { ImVec2 a; f32 w; i32 rows; };
static OptCard g_card;

static void opt_card_begin()
{
    g_card = {};
    g_card.a = ImGui::GetCursorScreenPos();
    g_card.w = ImGui::GetContentRegionAvail().x;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->ChannelsSplit(2);
    dl->ChannelsSetCurrent(1);
    ImGui::SetCursorScreenPos(ImVec2(g_card.a.x, g_card.a.y + dp(4)));
}

static void opt_card_end(f32 space_after = 12)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (g_search.on) {
        if (!g_card.rows) {
            dl->ChannelsMerge();
            return;
        }
        opt_show();
        space_after = 12;
    }
    f32 y = ImGui::GetCursorScreenPos().y + dp(4);
    dl->ChannelsSetCurrent(0);
    dl->AddRectFilled(g_card.a, ImVec2(g_card.a.x + g_card.w, y), col32(COL_PANEL), dp(10));
    dl->ChannelsMerge();
    ImGui::SetCursorScreenPos(ImVec2(g_card.a.x, y));
    ImGui::Dummy(ImVec2(g_card.w, dp(space_after) - ImGui::GetStyle().ItemSpacing.y));
    if (g_search.on) opt_hide();
}

// Opens a folder in Explorer (made first if it isn't there yet).
static void opt_open_dir(Path dir)
{
    shell_open(dir.s, 0, true);
    log_line("options: opened a cache folder");
}

// A small caption over a card: "VIDEO", "BUFFER".
static bool opt_link_at(const char *id, ImVec2 at, const char *text, bool on = true);

// A section's heading. With `link`, that link sits at the heading's right end, over the card's right edge; returns
// whether it was clicked. While searching, the heading is drawn over the first row shown and the link isn't.
static bool opt_section(const char *text, const char *link = 0)
{
    if (g_search.on) { // drawn over the first row shown under it
        g_search.section = text;
        g_search.section_shown = false;
        return false;
    }
    f32 right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x - dp(OPT_PAD);
    ImGui::PushFont(g_font_small);
    ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_DIM));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + dp(4));
    ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    bool clicked = false;
    if (link) {
        ImVec2 after = ImGui::GetCursorScreenPos();
        clicked = opt_link_at("##sectionlink", ImVec2(right - text_w(g_font_small, link), at.y), link);
        ImGui::SetCursorScreenPos(after);
    }
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - dp(4));
    return clicked;
}

// Rows: begin draws the name (and the dim line) and puts the cursor where a control `control_w` wide ends at the
// right edge, vertically centred; end moves to the next row. Rows after the first get a hairline above them
// (unless `line` is false: the empty rows that keep a paged list's size).
struct OptRow { f32 x0, x1, y, h; };
static OptRow g_row;
static const char *g_row_warn;      // opt_warn: the next row's dim line, in amber
static const char *g_row_warn_path; // and a folder after it, cut in the middle so its end shows

// The next row's dim line is this reason, in amber with a warning mark (a setting more than this PC keeps up
// with). Only for rows that have a dim line, so the row keeps its height. "" or 0 = none. A `path` follows it.
static void opt_warn(const char *why, const char *path = 0)
{
    g_row_warn = why && why[0] ? why : 0;
    g_row_warn_path = g_row_warn && path && path[0] ? path : 0;
}

// The next row's dim line is shown whole, wrapped, and the row grows by its extra lines. For the few rows whose
// words must all be read (what Privacy sends); every other row is one line cut short with "...".
static bool g_row_wrap;
static void opt_wrap() { g_row_wrap = true; }

static void opt_row_begin(const char *name, const char *sub, f32 control_w, f32 h = 0, bool line = true)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const char *warn = sub ? g_row_warn : 0, *warn_path = warn ? g_row_warn_path : 0;
    bool wrap = sub && g_row_wrap && !warn;
    g_row_warn = g_row_warn_path = 0;
    g_row_wrap = false;
    char warn_line[256];
    if (warn) {
        snprintf(warn_line, sizeof warn_line, ICON_WARNING "  %s", warn);
        sub = warn_line;
    }
    bool counted = true;
    if (g_search.on) {
        counted = opt_search_row(name, sub, !g_card.rows);
        if (counted && !g_card.rows) { // the card starts at its first row shown
            opt_search_heads();
            g_card.a = ImGui::GetCursorScreenPos();
            ImGui::SetCursorScreenPos(ImVec2(g_card.a.x, g_card.a.y + dp(4)));
        }
    }
    g_row.x0 = g_card.a.x + dp(OPT_PAD);
    g_row.x1 = g_card.a.x + g_card.w - dp(OPT_PAD);
    g_row.y = ImGui::GetCursorScreenPos().y;
    g_row.h = h > 0 ? h : dp(sub ? 52.f : 44.f);
    f32 wrap_w = fmaxf(g_row.x1 - control_w - dp(20) - g_row.x0, dp(80));
    f32 sub_h = g_font_small->FontSize; // the dim line's height, all its lines when wrapped
    if (wrap) {
        sub_h = g_font_small->CalcTextSizeA(sub_h, FLT_MAX, wrap_w, sub).y;
        if (h <= 0) g_row.h += floorf(sub_h - g_font_small->FontSize);
    }
    if (counted && g_card.rows++ && line) dl->AddLine(ImVec2(g_row.x0, g_row.y), ImVec2(g_row.x1, g_row.y), col32(COL_LINE));
    if (name) {
        f32 max_x = g_row.x1 - control_w - dp(20), nx = g_row.x0;
        f32 nh = g_font->FontSize, sh = g_font_small->FontSize, gap = dp(3);
        f32 ty = floorf(g_row.y + (g_row.h - nh - (sub ? gap + sub_h : 0)) / 2);
        opt_text_at(dl, g_font, ImVec2(nx, ty), COL_TEXT, name, max_x);
        if (wrap) dl->AddText(g_font_small, sh, ImVec2(nx, ty + nh + gap), col32(COL_DIM), sub, 0, wrap_w);
        else if (sub) opt_text_at(dl, g_font_small, ImVec2(nx, ty + nh + gap), warn ? COL_WARN : COL_DIM, sub, max_x);
        if (warn_path) {
            f32 px = nx + g_font_small->CalcTextSizeA(sh, FLT_MAX, 0, sub).x + dp(4);
            if (px < max_x) opt_text_mid(dl, g_font_small, ImVec2(px, ty + nh + gap), COL_WARN, warn_path, max_x);
        }
    }
    ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - control_w, g_row.y + floorf((g_row.h - ImGui::GetFrameHeight()) / 2)));
}

static void opt_row_end()
{
    ImGui::SetCursorScreenPos(ImVec2(g_card.a.x, g_row.y + g_row.h));
    if (g_search.on) opt_hide(); // what comes between rows
}

// Where a list row's text sits: vertically centred in the row.
static f32 opt_row_text_y(ImFont *font) { return floorf(g_row.y + (g_row.h - font->FontSize) / 2); }
static f32 opt_row_frame_y() { return g_row.y + floorf((g_row.h - ImGui::GetFrameHeight()) / 2); }

static f32 opt_number_w() { return dp(OPT_FIELD_W + 8 + OPT_UNIT_W); }

// The unit after the number box just drawn, in the slot kept for it.
static void opt_unit(const char *unit)
{
    ImVec2 a = ImGui::GetItemRectMin(), z = ImGui::GetItemRectMax();
    opt_text_at(ImGui::GetWindowDrawList(), g_font, ImVec2(z.x + dp(8), floorf(a.y + (z.y - a.y - g_font->FontSize) / 2)),
                COL_DIM, unit, z.x + dp(8 + OPT_UNIT_W));
}

static bool opt_row_f32(const char *name, const char *sub, const char *id, f32 *v, f64 lo, f64 hi, const char *unit)
{
    opt_row_begin(name, sub, opt_number_w());
    bool changed = opt_f32(id, v, lo, hi, dp(OPT_FIELD_W));
    opt_unit(unit);
    opt_row_end();
    return changed;
}

static bool opt_row_i32(const char *name, const char *sub, const char *id, i32 *v, f64 lo, f64 hi, const char *unit)
{
    opt_row_begin(name, sub, opt_number_w());
    bool changed = opt_i32(id, v, lo, hi, dp(OPT_FIELD_W));
    opt_unit(unit);
    opt_row_end();
    return changed;
}

// The control column of a slider row: more than half the row, so a slider is never short.
static f32 opt_wide_w() { return floorf(fmaxf(dp(320), (g_card.w - 2 * dp(OPT_PAD)) * 0.56f)); }

static bool opt_row_toggle(const char *name, const char *sub, const char *id, bool *v)
{
    opt_row_begin(name, sub, dp(36));
    bool changed = kit_toggle(id, v);
    opt_row_end();
    return changed;
}

// A row whose right side is a read-only value.
static void opt_row_value(const char *name, const char *sub, const char *value, u32 col = COL_TEXT)
{
    f32 w = fminf(dp(360), g_card.w * 0.5f);
    opt_row_begin(name, sub, w);
    opt_text_right(ImGui::GetWindowDrawList(), g_font, g_row.x1, opt_row_text_y(g_font), col, value, g_row.x1 - w);
    opt_row_end();
}

// Drop-downs: a filled box of fixed width with its own chevron, and a popup that can be wider than the box so each
// item fits its note (a dim word or two on the right). A list of games gives each item and the box its game's icon
// (`game`: the one shown, "" for none, which keeps the icon's place; null for a list that isn't of games).
static f32 opt_combo_icon() { return dp(20); }
static const char *g_opt_open_combo; // "show art-games", "show hotkey-games": the drop-down with this id opens, once
static bool opt_combo_begin(const char *id, const char *preview, f32 width, f32 popup_w = 0, u32 preview_col = COL_TEXT,
                            const char *game = 0, const char *none_glyph = 0)
{
    ImDrawList *dl = ImGui::GetWindowDrawList(); // the box's window: once open, the current window is the popup
    ImVec2 a = ImGui::GetCursorScreenPos();
    f32 h = ImGui::GetFrameHeight(), pad = ImGui::GetStyle().FramePadding.x;
    ImGui::SetNextItemWidth(width);
    ImGui::SetNextWindowSizeConstraints(ImVec2(fmaxf(width, popup_w), 0), ImVec2(FLT_MAX, FLT_MAX));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(dp(6), dp(6)));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, rgb(COL_PANEL2));
    // Clicked while its list was open: the click closed the list (ui_popups_click_through) and must not open it again
    if (g_opt_open_combo && !strcmp(id, g_opt_open_combo)) {
        ImGui::OpenPopupEx(ImHashStr("##ComboPopup", 0, ImGui::GetID(id)));
        g_opt_open_combo = 0;
    }
    bool closed_here = kit_closed_here(ImGui::GetID(id));
    if (closed_here) {
        ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 1);
        ImGui::BeginDisabled();
    }
    bool open = ImGui::BeginCombo(id, "", ImGuiComboFlags_NoArrowButton);
    if (closed_here) {
        ImGui::EndDisabled();
        ImGui::PopStyleVar();
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    f32 chev = text_w(g_font_small, ICON_DOWN);
    opt_text_at(dl, g_font_small, ImVec2(a.x + width - pad - chev, floorf(a.y + (h - g_font_small->FontSize) / 2)),
                COL_DIM, ICON_DOWN, a.x + width);
    f32 tx = a.x + pad;
    if (game) {
        f32 is = opt_combo_icon();
        game_icon_tile(dl, game, ImVec2(tx, a.y + (h - is) / 2), is, dp(4), true, none_glyph);
        tx += is + dp(10);
    }
    opt_text_at(dl, g_font, ImVec2(tx, floorf(a.y + (h - g_font->FontSize) / 2)), preview_col, preview,
                a.x + width - pad - chev - dp(6));
    if (open) { // the items draw their own rounded fill and focus ring (opt_combo_item)
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(dp(6), dp(2)));
        ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
    }
    return open;
}

// `under`: the note is a line of its own under the label, for notes too long to share the label's row
static bool opt_combo_item(const char *label, const char *note, bool selected, bool disabled = false,
                           const char *game = 0, const char *none_glyph = 0, bool under = false)
{
    ImGui::PushID(label);
    bool clicked = ImGui::Selectable("##item", selected, disabled ? ImGuiSelectableFlags_Disabled : 0,
                                     ImVec2(0, dp(under ? 46 : 30)));
    ImGui::PopID();
    ImVec2 a = ImGui::GetItemRectMin(), z = ImGui::GetItemRectMax();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    // A rounded fill under the mouse and on the chosen one; the keyboard's focus is a rounded ring
    bool focused = ImGui::IsItemFocused() && GImGui->NavCursorVisible, hot = !disabled && (ImGui::IsItemHovered() || focused);
    f32 r = ImGui::GetStyle().FrameRounding;
    if (hot || selected) dl->AddRectFilled(a, z, col32(hot ? 0x313131 : 0x2a2a2a), r);
    if (focused) dl->AddRect(a, z, col32(COL_TEXT), r, 0, dp(1.5f));
    f32 ty = floorf(a.y + (z.y - a.y - g_font->FontSize) / 2);
    if (under) ty = floorf(a.y + dp(6));
    u32 ink = disabled ? COL_FAINT : COL_TEXT;
    f32 tx = a.x + dp(10);
    if (game) {
        f32 is = opt_combo_icon();
        game_icon_tile(dl, game, ImVec2(tx, a.y + (z.y - a.y - is) / 2), is, dp(4), true, none_glyph);
        tx += is + dp(10);
    }
    opt_text_at(dl, selected ? g_font_bold : g_font, ImVec2(tx, ty), ink, label, z.x - dp(10));
    if (under && note && note[0])
        opt_text_at(dl, g_font_small, ImVec2(tx, floorf(z.y - dp(6) - g_font_small->FontSize)),
                    disabled ? COL_FAINT : COL_DIM, note, z.x - dp(10));
    else if (note && note[0])
        opt_text_right(dl, g_font, z.x - dp(10), ty, disabled ? COL_FAINT : COL_DIM, note, a.x + dp(10));
    if (selected && ImGui::IsWindowAppearing()) ImGui::SetScrollHereY();
    return clicked && !disabled;
}

static void opt_combo_end()
{
    kit_scroll_fade_window(COL_PANEL2);
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar();
    ImGui::EndCombo();
}

// The popup width that fits the widest label and note: side by side, or with `under` the note below the label (its
// smaller font measured as the regular one, which the popup needs)
static f32 opt_combo_popup_w(const char *const *items, const char *const *notes, i32 count, bool under = false)
{
    f32 lw = 0, nw = 0;
    for (i32 i = 0; i < count; i++) {
        lw = fmaxf(lw, text_w(g_font_bold, items[i]));
        if (notes && notes[i]) nw = fmaxf(nw, text_w(g_font, notes[i]));
    }
    return (under ? fmaxf(lw, nw) : lw + (nw > 0 ? dp(32) + nw : 0)) + dp(20 + 12);
}

// A whole drop-down. Items whose bit is set in `disabled` show greyed out and can't be picked.
// The wheel over a closed one steps its choice only on the list pages, which don't scroll (screen_options). On a
// page that scrolls, the first drop-down to pass under the mouse would take the wheel: the page stops and the
// choice changes.
static bool g_combo_wheel;

// `games`: the items are games' names, each shown with its icon.
// `under`: each note on a line under its item (opt_combo_item).
static bool opt_combo(const char *id, const char *const *items, const char *const *notes, i32 count, i32 *index,
                      f32 width, u32 disabled = 0, const char *preview = 0, u32 preview_col = COL_TEXT, bool games = false,
                      bool under = false)
{
    const char *shown = preview ? preview : (*index >= 0 && *index < count ? items[*index] : "");
    bool changed = false;
    const char *game = !games ? 0 : *index >= 0 && *index < count ? items[*index] : "";
    f32 popup_w = opt_combo_popup_w(items, notes, count, under) + (games ? opt_combo_icon() + dp(10) : 0);
    bool open = opt_combo_begin(id, shown, width, popup_w, preview_col, game);
    if (!open && g_combo_wheel && kit_wheel_step(index, count, disabled)) {
        changed = true;
        dev_click(id, items[*index]);
    }
    if (open) {
        for (i32 i = 0; i < count; i++) {
            if (opt_combo_item(items[i], notes ? notes[i] : 0, i == *index, (disabled >> i) & 1, games ? items[i] : 0, 0,
                               under) &&
                i != *index) {
                *index = i;
                changed = true;
                dev_click(id, items[i]);
            }
        }
        opt_combo_end();
    }
    return changed;
}

static bool opt_row_combo(const char *name, const char *sub, const char *id, const char *const *items,
                          const char *const *notes, i32 count, i32 *index, f32 width, u32 disabled = 0,
                          const char *preview = 0)
{
    opt_row_begin(name, sub, width);
    bool changed = opt_combo(id, items, notes, count, index, width, disabled, preview);
    opt_row_end();
    return changed;
}

// Keys as caps: "Ctrl+Shift+S" draws [Ctrl] [Shift] [S] from p (top left), h high, stopping before max_x.
static void opt_keycaps(ImDrawList *dl, ImVec2 p, f32 h, const char *keys, f32 max_x)
{
    f32 x = p.x;
    for (const char *s = keys; *s;) {
        const char *e = strchr(s, '+');
        i32 n = e ? (i32)(e - s) : (i32)strlen(s);
        char part[32];
        snprintf(part, sizeof part, "%.*s", n < 31 ? n : 31, s);
        f32 tw = text_w(g_font_bold, part), w = fmaxf(h, tw + dp(18));
        if (x + w > max_x) break;
        dl->AddRectFilled(ImVec2(x, p.y + dp(2)), ImVec2(x + w, p.y + h), col32(COL_BG), dp(6)); // the cap's edge
        dl->AddRectFilled(ImVec2(x, p.y), ImVec2(x + w, p.y + h - dp(2)), col32(0x2a2a2a), dp(6));
        opt_text_at(dl, g_font_bold, ImVec2(floorf(x + (w - tw) / 2), floorf(p.y + (h - dp(2) - g_font_bold->FontSize) / 2)),
                    COL_TEXT, part, x + w);
        x += w + dp(6);
        s = e ? e + 1 : s + n;
    }
}

static f32 opt_pager_h() { return ImGui::GetFrameHeight() + dp(14); }

// How many rows rh high fit in what's left of the page, leaving `below` for what follows (the pager).
static i32 opt_rows_fit(f32 rh, f32 below)
{
    f32 h = ImGui::GetContentRegionAvail().y - below - dp(8); // the card's own padding
    i32 rows = (i32)(h / rh);
    return rows < 3 ? 3 : rows > 30 ? 30 : rows;
}

// A footer line: `left` dim on the left, and  <  2 / 5  >  on the right, all fixed sizes. The mouse wheel over the
// page turns pages too.
static void opt_pager(const char *id, i32 *page, i32 total, i32 per_page, const char *left, bool *chip = 0,
                      const char *chip_label = 0, i32 chip_count = 0)
{
    i32 pages = total > 0 ? (total + per_page - 1) / per_page : 1;
    if (ImGui::IsWindowHovered() && !ImGui::IsAnyItemActive()) {
        f32 wheel = ImGui::GetIO().MouseWheel;
        if (wheel < 0) (*page)++;
        else if (wheel > 0) (*page)--;
    }
    if (*page >= pages) *page = pages - 1;
    if (*page < 0) *page = 0;
    ImGui::PushID(id);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + dp(4));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + dp(4));
    ImGui::AlignTextToFramePadding();
    kit_dim("%s", left);
    if (chip) { // a switch after the count, a fixed width so nothing moves when it's turned
        ImGui::SameLine(dp(150));
        char n[16], cid[64];
        snprintf(n, sizeof n, "%d", chip_count);
        snprintf(cid, sizeof cid, "%s##pagerchip", chip_label);
        f32 w = ImGui::CalcTextSize(chip_label).x + ImGui::CalcTextSize("000").x + dp(36);
        if (kit_chip(cid, *chip, n, w)) *chip = !*chip;
    }
    f32 bh = ImGui::GetFrameHeight(), slot = dp(64);
    kit_align_right(2 * bh + slot);
    kit_next_tip("Previous page");
    if (kit_icon_button(ICON_LEFT, "##prev", KIT_GHOST, *page > 0)) (*page)--;
    ImGui::SameLine(0, 0);
    char text[32];
    snprintf(text, sizeof text, "%d / %d", *page + 1, pages);
    ImVec2 a = ImGui::GetCursorScreenPos();
    f32 tw = ImGui::CalcTextSize(text).x;
    opt_text_at(ImGui::GetWindowDrawList(), g_font, ImVec2(floorf(a.x + (slot - tw) / 2), floorf(a.y + (bh - g_font->FontSize) / 2)),
                COL_DIM, text, a.x + slot);
    ImGui::Dummy(ImVec2(slot, bh));
    ImGui::SameLine(0, 0);
    kit_next_tip("Next page");
    if (kit_icon_button(ICON_RIGHT, "##next", KIT_GHOST, *page < pages - 1)) (*page)++;
    ImGui::PopID();
}

// A list row's column caption (inside the card's first row).
static void opt_caption(f32 x, const char *text, bool right = false)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 y = opt_row_text_y(g_font_small);
    if (right) opt_text_right(dl, g_font_small, x, y, COL_FAINT, text, x - dp(200));
    else opt_text_at(dl, g_font_small, ImVec2(x, y), COL_FAINT, text, x + dp(200));
}

// A list row's hover: a soft fill across the card. Returns whether the mouse is on the row.
static bool opt_row_hover()
{
    ImVec2 a(g_card.a.x + dp(6), g_row.y + 1), z(g_card.a.x + g_card.w - dp(6), g_row.y + g_row.h);
    bool hot = ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(a, z);
    if (hot) ImGui::GetWindowDrawList()->AddRectFilled(a, z, col32(0x1d1d1d), dp(6));
    return hot;
}

static void opt_empty_row(const char *text)
{
    opt_text_at(ImGui::GetWindowDrawList(), g_font, ImVec2(g_row.x0, opt_row_text_y(g_font)), COL_DIM, text, g_row.x1);
}

static void bytes_text(i64 bytes, char *out, i32 cap)
{
    if (bytes < 0) snprintf(out, cap, "unknown");
    else if (bytes >= 1000000000000LL) snprintf(out, cap, "%.2f TB", bytes / 1e12);
    else if (bytes >= 1000000000LL) snprintf(out, cap, "%.1f GB", bytes / 1e9);
    else snprintf(out, cap, "%.0f MB", bytes / 1e6);
}

static void ago_text(i64 us, char *out, i32 cap)
{
    if (!us) { snprintf(out, cap, "-"); return; } // -: not since Rekodr started
    i64 s = (now_us() - us) / 1000000;
    if (s < 90) snprintf(out, cap, "just now");
    else if (s < 90 * 60) snprintf(out, cap, "%lld min ago", s / 60);
    else if (s < 36 * 3600) snprintf(out, cap, "%lld h ago", s / 3600);
    else snprintf(out, cap, "%lld days ago", s / 86400);
}

// ---------------------------------------------------------------------------------------------------------------
// Apps

// Each category has a colour and a short name, used for its button on every app row and its filter chip.
static const char *CATEGORY_LABELS[] = {"New", "App", "Game", "Chat", "Excluded"};
static u32 category_colour(i32 cat)
{
    static const i32 kinds[] = {-1, KIND_APP, KIND_GAME, KIND_CHAT};
    return cat == 0 ? COL_WARN : cat < 4 ? kind_rgb(kinds[cat]) : 0x969696;
}

// The name an app gets when it has none of its own: "Overwatch" for overwatch.exe (as audio_display_name).
static void default_app_name(const char *exe, char *out, i32 cap)
{
    snprintf(out, cap, "%s", exe);
    size_t n = strlen(out);
    if (n > 4 && !strcmp(out + n - 4, ".exe")) out[n - 4] = 0;
    out[0] = (char)toupper((u8)out[0]);
}

// Filters go by what an app ends up as, so an app sorted by its folder's rule is under that category, not New.
// An app with no category of its own that a folder rule sorts.
static bool app_folder_only(const AppInfo &a)
{
    return a.category == CAT_NONE && app_category(g_app.config, a) != CAT_NONE;
}

static bool app_matches(const AppInfo &a, i32 filter, const char *search)
{
    if (app_folder_only(a)) return false; // its folder's row stands for it
    AppCategory cat = app_category(g_app.config, a);
    switch (filter) {
    case FILTER_NEW: if (cat != CAT_NONE) return false; break;
    case FILTER_INCLUDED: if (cat == CAT_NONE || cat == CAT_IGNORED) return false; break;
    case FILTER_IGNORED: if (cat != CAT_IGNORED) return false; break;
    default: break;
    }
    char needle[64];
    str_set(needle, search);
    char *n = trim(needle);
    if (!n[0]) return true;
    for (char *p = n; *p; p++) *p = (char)tolower((u8)*p);
    char hay[256];
    snprintf(hay, sizeof hay, "%s %s %s", a.exe.s, a.name.s, a.desc.s);
    for (char *p = hay; *p; p++) *p = (char)tolower((u8)*p);
    return strstr(hay, n) != 0;
}

// New apps first (sorting them is like clearing an inbox), then the most recently heard, then by name.
static int app_order_cmp(const void *pa, const void *pb)
{
    const AppInfo &a = g_app.config.apps[*(const i16 *)pa], &b = g_app.config.apps[*(const i16 *)pb];
    bool na = app_category(g_app.config, a) == CAT_NONE, nb = app_category(g_app.config, b) == CAT_NONE;
    if (na != nb) return na ? -1 : 1;
    if (a.last_heard_us != b.last_heard_us) return a.last_heard_us > b.last_heard_us ? -1 : 1;
    return strcmp(a.exe.s, b.exe.s);
}

static void apps_order_make()
{
    OptionsUi &o = g_app.options;
    const Config &c = g_app.config;
    o.order_count = 0;
    for (i32 i = 0; i < c.app_count; i++)
        if (app_matches(c.apps[i], o.filter, o.search)) o.order[o.order_count++] = (i16)i;
    qsort(o.order, o.order_count, sizeof o.order[0], app_order_cmp);
    o.order_app_count = c.app_count;
    o.order_dirty = false;
}

// Apps heard (or added) since the order was made go on the end, so nothing already shown moves.
static void apps_order_extend()
{
    OptionsUi &o = g_app.options;
    const Config &c = g_app.config;
    for (i32 i = o.order_app_count; i < c.app_count; i++)
        if (app_matches(c.apps[i], o.filter, o.search) && o.order_count < COUNT(o.order)) o.order[o.order_count++] = (i16)i;
    o.order_app_count = c.app_count;
}

static bool app_playing(const char *exe)
{
    for (i32 i = 0; i < g_app.audio.stream_count; i++)
        if (str_eq(g_app.audio.streams[i].exe.s, exe)) return true;
    return false;
}

static void app_set_category(AppInfo *a, AppCategory cat)
{
    if (a->category == cat) return;
    log_named("options: %s is now %s", a->exe.s, category_name(cat));
    a->category = cat;
    options_apply(APPLY_AUDIO | (cat == CAT_GAME || a->rec.bitrate_mbps ? APPLY_RECORDER : 0));
}

// Forgets an app: its category, name and settings go, and it comes back as new the next time it plays.
static void app_dismiss(i32 idx)
{
    Config &c = g_app.config;
    if (idx < 0 || idx >= c.app_count) return;
    log_named("options: %s dismissed", c.apps[idx].exe.s);
    memmove(&c.apps[idx], &c.apps[idx + 1], (c.app_count - idx - 1) * sizeof c.apps[0]);
    c.app_count--;
    OptionsUi &o = g_app.options;
    o.menu_app = -1;
    o.order_dirty = true;
    options_apply(APPLY_AUDIO | APPLY_RECORDER);
}

// The folder an exe path is in ("" for none).
static void path_folder(const char *path, char *out, i32 cap)
{
    snprintf(out, cap, "%s", path);
    char *s = strrchr(out, '\\'), *f = strrchr(out, '/');
    if (f > s) s = f;
    if (s) *s = 0;
    else out[0] = 0;
}

static i32 folder_find(const char *path)
{
    const Config &c = g_app.config;
    for (i32 i = 0; i < c.folder_count; i++)
        if (!_stricmp(c.folders[i].path, path)) return i;
    return -1;
}

// Adds a rule (or changes the one for that folder). Returns its index, -1 if the list is full.
static i32 folder_set(const char *path, AppCategory cat)
{
    Config &c = g_app.config;
    i32 i = folder_find(path);
    if (i < 0) {
        if (c.folder_count == COUNT(c.folders)) return -1;
        i = c.folder_count++;
        str_set(c.folders[i].path, path);
    }
    c.folders[i].category = cat;
    log_line("options: folder %s is %s", path, category_name(cat));
    g_app.options.order_dirty = true;
    options_apply(APPLY_AUDIO | APPLY_RECORDER);
    return i;
}

static void folder_remove(i32 i)
{
    Config &c = g_app.config;
    if (i < 0 || i >= c.folder_count) return;
    log_line("options: folder rule %s removed", c.folders[i].path);
    memmove(&c.folders[i], &c.folders[i + 1], (c.folder_count - i - 1) * sizeof c.folders[0]);
    c.folder_count--;
    g_app.options.order_dirty = true;
    options_apply(APPLY_AUDIO | APPLY_RECORDER);
}

// How many known apps a rule decides (ones with their own category don't count).
static i32 folder_app_count(i32 rule)
{
    const Config &c = g_app.config;
    i32 n = 0;
    for (i32 i = 0; i < c.app_count; i++)
        n += c.apps[i].category == CAT_NONE && folder_rule_for(c.folders, c.folder_count, c.apps[i].path) == rule;
    return n;
}

// ---------------------------------------------------------------------------------------------------------------
// The icon in a square at a, or a tile with the first letter in the category's colour.
static void app_icon_draw(ImDrawList *dl, ImVec2 a, f32 size, const AppInfo &info, const char *name)
{
    // A game shows its art from the games database; anything else (and a game without any) its exe's icon
    ID3D11ShaderResourceView *srv = app_category(g_app.config, info) == CAT_GAME ? game_db_icon(name) : 0;
    if (!srv) srv = app_icon(info.exe.s);
    if (srv) {
        dl->AddImage((ImTextureID)srv, a, ImVec2(a.x + size, a.y + size));
        return;
    }
    u32 col = category_colour(info.category);
    dl->AddRectFilled(a, ImVec2(a.x + size, a.y + size), col32(col, 0.18f), dp(8));
    char letter[8];
    ui_first_letter(name, letter);
    ImGui::PushFont(g_font_big);
    ImVec2 ls = ImGui::CalcTextSize(letter);
    dl->AddText(ImVec2(floorf(a.x + (size - ls.x) / 2), floorf(a.y + (size - ls.y) / 2)), col32(col), letter);
    ImGui::PopFont();
}

// ---------------------------------------------------------------------------------------------------------------
// A game's own recording settings (Recording settings in its row's menu). Empty fields use Recording's.

static const char *PRESET_LABELS[] = {"P1", "P2", "P3", "P4", "P5", "P6", "P7"};
static const char *PRESET_NOTES[] = {"fastest", 0, 0, "balanced", 0, 0, "best quality, more GPU"};
static const char *PRESET_KEYS[] = {"p1", "p2", "p3", "p4", "p5", "p6", "p7"};
static const char *RC_LABELS[] = {"VBR", "CBR", "Constant quality"};
static const char *RC_NOTES[] = {"peaks allowed", "fixed bitrate", "the bitrate is a cap"};
static const char *RC_KEYS[] = {"vbr", "cbr", "cq"};
static const char *SESSION_LABELS[] = {"Ask when it ends", "Always save", "Never"};

static i32 rc_index(const char *rc) { return !strcmp(rc, "cbr") ? 1 : !strcmp(rc, "cq") ? 2 : 0; }

// Chips for a Clip saved popup choice, from `first` (TOAST_CLIP_DEFAULT for a game's "Same as all", else
// TOAST_CLIP_FULL) to TOAST_CLIP_OFF, each as wide as its label, from the cursor. True when one was picked.
static const char *const TOAST_CLIP_CHIPS[] = {"Same as all", "Full", "Small", "Off"};
static ImTextureID toast_preview(bool pill, f32 scale, const char *name, i32 *w, i32 *h); // toast.cpp

// While Full or Small (`style`) is under the mouse, its popup floats by the chip (item min a, max b): under it, or
// over it where there's no room, at three quarters of the window's size. A picture, so the Tooltips switch leaves it.
static void toast_clip_preview(ToastClip style, ImVec2 a, ImVec2 b)
{
    char name[256], file[300];
    save_file_name(g_app.audio.game.s, "", now_us(), false, name, sizeof name); // as a clip of the game in front
    snprintf(file, sizeof file, "%s.mp4", name);
    f32 s = dp(0.75f);
    i32 w, h;
    ImTextureID tex = toast_preview(style == TOAST_CLIP_SMALL, s, file, &w, &h);
    if (!tex) return;
    ImVec2 vp = ImGui::GetMainViewport()->Pos, vs = ImGui::GetMainViewport()->Size;
    f32 gap = dp(8), x = fminf(a.x, vp.x + vs.x - w - gap), y = b.y + gap;
    if (y + h > vp.y + vs.y - gap) y = a.y - gap - h;
    x = floorf(fmaxf(x, vp.x + gap)), y = floorf(y);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    ImVec2 p0(x, y), p1(x + w, y + h);
    if (style == TOAST_CLIP_SMALL) dl->AddImage(tex, p0, p1);
    else {
        f32 r = floorf(TOAST_ROUND * s);
        dl->AddImageRounded(tex, p0, p1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, r);
        dl->AddRect(p0, p1, col32(COL_LINE), r, 0, 1);
    }
}

// Chips for the height clips are kept at: a game's own from "Same as all" (0, then -1 for Source), else from Source
// (0). True when one was picked.
static const char *const SAVE_H_CHIPS[] = {"Same as all", "Source", "1080p", "720p", "480p"};
static i32 save_h_chip_value(i32 i, bool game) { return i == 1 ? (game ? -1 : 0) : i ? SAVE_HEIGHTS[i - 2] : 0; }
static bool save_h_chips(const char *id, bool game, i32 *v)
{
    i32 first = game ? 0 : 1, n = COUNT(SAVE_H_CHIPS) - first;
    u32 lit = 0;
    for (i32 i = 0; i < n; i++)
        if (save_h_chip_value(first + i, game) == *v) lit |= 1u << i;
    i32 hit = kit_chip_row(id, SAVE_H_CHIPS + first, n, lit);
    if (hit < 0 || save_h_chip_value(first + hit, game) == *v) return false;
    *v = save_h_chip_value(first + hit, game);
    return true;
}

// Full's and Small's chips show their popup under the mouse (`ctx`: the row's first choice)
static void toast_clip_chip_hover(i32 i, void *ctx)
{
    i32 style = *(const i32 *)ctx + i;
    if ((style == TOAST_CLIP_FULL || style == TOAST_CLIP_SMALL) && ImGui::IsItemHovered())
        toast_clip_preview((ToastClip)style, ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
}

static bool toast_clip_chips(const char *id, i32 first, ToastClip *v)
{
    u32 lit = *v >= first ? 1u << (*v - first) : 0;
    i32 n = TOAST_CLIP_OFF + 1 - first;
    i32 hit = kit_chip_row(id, TOAST_CLIP_CHIPS + first, n, lit, toast_clip_chip_hover, &first);
    if (hit < 0 || first + hit == *v) return false;
    *v = (ToastClip)(first + hit);
    return true;
}

// A volume slider at (x, y), `w` wide with its percent at the right end. True when the drag ends with the value
// changed, for the caller to save it then.
static bool opt_sound_volume(const char *id, i32 *v, f32 x, f32 y, f32 w)
{
    f32 vw = dp(56), sh = dp(24);
    f32 s = (f32)*v;
    static i32 was = -1; // the value when this drag began
    ImGui::SetCursorScreenPos(ImVec2(x, y));
    bool moved = kit_slider(id, &s, 0, 100, w - vw, sh, 100);
    if (ImGui::IsItemActivated()) was = *v;
    if (moved) *v = (i32)(s + 0.5f);
    char pct[8];
    snprintf(pct, sizeof pct, "%d%%", *v);
    opt_text_right(ImGui::GetWindowDrawList(), g_font, x + w, floorf(y + (sh - g_font->FontSize) / 2), COL_DIM, pct,
                   x + w - vw);
    return ImGui::IsItemDeactivated() && *v != was;
}

// Sounds: the Custom sound effects tick, All sounds (the volume every sound plays at, times its own), then a row per
// event on two lines. On top, right to left: its switch, with the tick on its uploaded sound (Remove, Upload and the
// file's name, or "Rekodr's sound" when it has none), and play; under them its volume. Off, every event plays
// Rekodr's sound and the uploads are kept for next time. An upload plays as it's picked, a volume when its drag
// ends. A row that is off keeps its controls where they are, dimmed. A file that can't be an own sound is refused,
// its reason beside the event's name until another is picked.
static bool pick_file(const Path &start, Path *out, const wchar_t *kind, const wchar_t *spec); // below
static void opt_sounds_card(Config &c)
{
    opt_section("SOUNDS");
    opt_card_begin();
    opt_find("Custom sound effects");
    opt_row_begin(0, 0, 0);
    f32 check_h = ImMax(kit_px(20), ImGui::GetTextLineHeight());
    ImGui::SetCursorScreenPos(ImVec2(g_row.x0, floorf(g_row.y + (g_row.h - check_h) / 2)));
    if (kit_dialog_check("Custom sound effects", &c.custom_sounds, true)) {
        log_line("options: custom sound effects %s", c.custom_sounds ? "on" : "off");
        options_apply(0);
    }
    opt_row_end();
    f32 cw = opt_wide_w();
    opt_find("volume loudness");
    opt_row_begin("All sounds", 0, cw);
    if (opt_sound_volume("##allvolume", &c.sound_volume, g_row.x1 - cw, floorf(g_row.y + (g_row.h - dp(24)) / 2), cw)) {
        log_line("options: all sounds volume %d%%", c.sound_volume);
        options_apply(0);
    }
    opt_row_end();
    f32 h = ImGui::GetFrameHeight(), gap = dp(8), name_w = dp(180), toggle_w = dp(36);
    f32 control_w = h + gap + toggle_w;
    if (c.custom_sounds) control_w += name_w + gap + h + gap + h + gap;
    f32 pad_y = dp(12), line_gap = dp(8), row_h = pad_y + h + line_gap + dp(24) + pad_y;
    if (control_w > cw) cw = control_w;
    static char refused[SOUND_EVENT_COUNT][96];
    for (i32 ei = 0; ei < SOUND_EVENT_COUNT; ei++) {
        SoundEvent e = (SoundEvent)ei;
        SoundPick &p = c.sounds[e];
        bool changed = false, play = false;
        ImGui::PushID(SOUND_EVENTS[e].key); // a name, not e: the page's other rows push numbers
        opt_row_begin(SOUND_EVENTS[e].label, 0, cw, row_h);
        if (refused[e][0]) {
            char line[128];
            snprintf(line, sizeof line, ICON_WARNING "  %s", refused[e]);
            opt_text_at(ImGui::GetWindowDrawList(), g_font_small,
                        ImVec2(g_row.x0 + text_w(g_font, SOUND_EVENTS[e].label) + dp(12), opt_row_text_y(g_font_small)),
                        COL_WARN, line, g_row.x1 - cw - dp(20));
        }
        f32 x = g_row.x1 - control_w, y = g_row.y + pad_y;
        ImGui::SetCursorScreenPos(ImVec2(x, y));
        if (!p.on) ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.45f);
        if (kit_icon_button(ICON_PLAY, "##play")) play = true;
        if (c.custom_sounds) {
            f32 nx = x + h + gap;
            char own_name[MAX_PATH * 3] = "";
            if (p.own.s[0]) {
                const wchar_t *slash = wcsrchr(p.own.s, L'\\');
                wide_to_utf8(slash ? slash + 1 : p.own.s, own_name, sizeof own_name);
            }
            opt_text_at(ImGui::GetWindowDrawList(), g_font, ImVec2(nx, floorf(y + (h - g_font->FontSize) / 2)),
                        own_name[0] ? COL_TEXT : COL_DIM, own_name[0] ? own_name : "Rekodr's sound", nx + name_w);
            ImGui::SetCursorScreenPos(ImVec2(nx + name_w + gap, y));
            if (kit_icon_button(ICON_UPLOAD, "##upload")) {
                Path file, copy;
                if (pick_file({}, &file, L"Sounds", L"*.wav;*.mp3;*.ogg")) {
                    if (!sound_own_check(file, refused[e], sizeof refused[e])) {
                        log_line("options: %s own sound refused: %s", SOUND_EVENTS[e].key, refused[e]);
                    } else if (!sound_own_copy(file, e, &copy)) {
                        snprintf(refused[e], sizeof refused[e], "Couldn't be copied");
                        log_line("options: %s own sound not copied (%lu)", SOUND_EVENTS[e].key, GetLastError());
                    } else {
                        p.own = copy;
                        changed = play = true;
                        refused[e][0] = 0;
                    }
                }
            }
            ImGui::SetCursorScreenPos(ImVec2(nx + name_w + gap + h + gap, y));
            if (kit_icon_button(ICON_CLOSE, "##remove", KIT_GHOST, p.own.s[0] != 0)) {
                sound_own_delete(p.own, e);
                p.own = {};
                changed = play = true;
                refused[e][0] = 0;
            }
        }
        if (opt_sound_volume("##volume", &p.volume, g_row.x1 - cw, y + h + line_gap, cw)) {
            changed = true;
            play = p.on;
        }
        if (!p.on) ImGui::PopStyleVar();
        ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - toggle_w, y));
        if (kit_toggle("##on", &p.on)) {
            changed = true;
            play = p.on;
        }
        opt_row_end();
        ImGui::PopID();

        if (play) sound_play(e, sound_own_for(c, e), false, true);
        if (changed) {
            log_line("options: %s sound %s, %d%%, %s", SOUND_EVENTS[e].key, p.on ? "on" : "off", p.volume,
                     p.own.s[0] ? "uploaded" : "Rekodr's");
            options_apply(0);
        }
    }
    opt_card_end();
}

// A line of the game popup: the name on the left, the cursor at x for the control.
static void game_line(const char *name, f32 x)
{
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(name);
    ImGui::SameLine(x);
}

// Resolutions offered, as output heights. The width follows the monitor's shape.
static const i32 RES_HEIGHTS[] = {2160, 1440, 1080, 720};
static const char *RES_LABELS[] = {"2160p", "1440p", "1080p", "720p"};

// The recorded monitor's height, 0 if it isn't known.
static i32 rec_monitor_h()
{
    const OptionsUi &o = g_app.options;
    i32 i = g_app.config.output_idx;
    return i >= 0 && i < o.monitor_count ? o.monitors[i].height : 0;
}

// "Native", or a height ("1080p"); one above the monitor says what it records instead.
static void res_label(i32 height, char *out, i32 cap)
{
    i32 mh = rec_monitor_h();
    if (height <= 0) snprintf(out, cap, "Native");
    else if (mh && height >= mh) snprintf(out, cap, "%dp - records %dp", height, mh);
    else snprintf(out, cap, "%dp", height);
}

// The items after `first` ones: Native, then each height. notes[] says when one is the monitor's own.
static void res_items(const char **items, const char **notes, char (*buf)[48], i32 first)
{
    i32 mh = rec_monitor_h();
    static char native_note[32];
    snprintf(native_note, sizeof native_note, mh ? "%dp" : "", mh);
    items[first] = "Native";
    notes[first] = mh ? native_note : 0;
    for (i32 i = 0; i < COUNT(RES_HEIGHTS); i++) {
        items[first + 1 + i] = RES_LABELS[i];
        notes[first + 1 + i] = 0;
        if (mh && RES_HEIGHTS[i] > mh) {
            snprintf(buf[i], 48, "records %dp", mh);
            notes[first + 1 + i] = buf[i];
        }
    }
}

static i32 res_index(i32 height)
{
    for (i32 i = 0; i < COUNT(RES_HEIGHTS); i++)
        if (RES_HEIGHTS[i] == height) return i + 1;
    return 0;
}

static void game_settings_popup()
{
    OptionsUi &o = g_app.options;
    Config &c = g_app.config;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(dp(20), dp(18)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(dp(8), dp(10)));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, rgb(COL_PANEL2));
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    bool open = ImGui::BeginPopup("game settings");
    ImGui::PopStyleColor();
    if (!open) {
        ImGui::PopStyleVar(2);
        return;
    }
    if (o.menu_app < 0 || o.menu_app >= c.app_count) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        ImGui::PopStyleVar(2);
        return;
    }
    AppInfo &a = c.apps[o.menu_app];
    RecOverride &r = a.rec;
    char name[64];
    audio_display_name(c, a.exe.s, name, sizeof name);

    // Its icon and name
    f32 is = dp(36);
    ImVec2 p = ImGui::GetCursorScreenPos();
    app_icon_draw(ImGui::GetWindowDrawList(), p, is, a, name);
    ImGui::SetCursorScreenPos(ImVec2(p.x + is + dp(12), p.y + (is - g_font_big->FontSize - g_font_small->FontSize - dp(2)) / 2));
    ImGui::PushFont(g_font_big);
    ImGui::TextUnformatted(name);
    ImGui::PopFont();
    ImGui::SetCursorScreenPos(ImVec2(p.x + is + dp(12), ImGui::GetCursorScreenPos().y - dp(8)));
    ImGui::PushFont(g_font_small);
    kit_dim("%s", a.exe.s);
    ImGui::PopFont();
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + is + dp(14)));

    f32 x = dp(150), cw = dp(220);
    bool rec_changed = false;
    char hint[48];

    ImGui::PushStyleColor(ImGuiCol_FrameBg, rgb(COL_HOVER));
    game_line("Bitrate", x);
    f64 v = r.bitrate_mbps;
    snprintf(hint, sizeof hint, "%g", c.bitrate_mbps);
    if (opt_number("##rate", &v, 1, 300, dp(OPT_FIELD_W), true, hint)) {
        r.bitrate_mbps = (f32)v;
        rec_changed = true;
    }
    opt_unit("Mbps");

    game_line("Frame rate", x);
    v = r.fps;
    snprintf(hint, sizeof hint, "%d", c.fps);
    if (opt_number("##fps", &v, 1, 240, dp(OPT_FIELD_W), true, hint)) {
        r.fps = (i32)floor(v + 0.5);
        rec_changed = true;
    }
    opt_unit("fps");
    ImGui::SetCursorPosX(x);
    ImGui::PushFont(g_font_small);
    kit_dim("Empty uses Recording's.");
    ImGui::PopFont();

    // Drop-downs: "Default" first, which shows what the default is
    const char *items[8], *notes[8];
    char def[48];
    game_line("Resolution", x);
    {
        char rl[48], rbuf[COUNT(RES_HEIGHTS)][48];
        res_label(c.height, rl, sizeof rl);
        snprintf(def, sizeof def, "Default - %s", rl);
        items[0] = def;
        notes[0] = 0;
        res_items(items, notes, rbuf, 1);
        i32 rsel = r.height < 0 ? 1 : r.height ? res_index(r.height) + 1 : 0;
        if (r.height > 0 && rsel == 1) rsel = 0; // a height not offered: Default
        if (opt_combo("##res", items, notes, 2 + COUNT(RES_HEIGHTS), &rsel, cw)) {
            r.height = rsel == 0 ? 0 : rsel == 1 ? -1 : RES_HEIGHTS[rsel - 2];
            rec_changed = true;
        }
    }

    game_line("Preset", x);
    snprintf(def, sizeof def, "Default - %s", PRESET_LABELS[preset_step(c.preset.s)]);
    items[0] = def;
    notes[0] = 0;
    for (i32 i = 0; i < COUNT(PRESET_LABELS); i++) {
        items[i + 1] = PRESET_LABELS[i];
        notes[i + 1] = PRESET_NOTES[i];
    }
    i32 sel = r.preset.s[0] ? preset_step(r.preset.s) + 1 : 0;
    if (opt_combo("##preset", items, notes, COUNT(PRESET_LABELS) + 1, &sel, cw)) {
        str_set(r.preset.s, sel ? PRESET_KEYS[sel - 1] : "");
        rec_changed = true;
    }

    game_line("Rate control", x);
    snprintf(def, sizeof def, "Default - %s", RC_LABELS[rc_index(c.rate_control.s)]);
    items[0] = def;
    for (i32 i = 0; i < COUNT(RC_LABELS); i++) {
        items[i + 1] = RC_LABELS[i];
        notes[i + 1] = RC_NOTES[i];
    }
    sel = r.rate_control.s[0] ? rc_index(r.rate_control.s) + 1 : 0;
    if (opt_combo("##rc", items, notes, COUNT(RC_LABELS) + 1, &sel, cw)) {
        str_set(r.rate_control.s, sel ? RC_KEYS[sel - 1] : "");
        rec_changed = true;
    }

    bool cq_on = !strcmp(r.rate_control.s[0] ? r.rate_control.s : c.rate_control.s, "cq");
    ImGui::BeginDisabled(!cq_on);
    game_line("Quality level", x);
    v = r.cq;
    snprintf(hint, sizeof hint, "%d", c.cq);
    if (opt_number("##cq", &v, 1, 51, dp(OPT_FIELD_W), true, hint)) {
        r.cq = (i32)floor(v + 0.5);
        rec_changed = true;
    }
    opt_unit("0-" "51");
    ImGui::EndDisabled();

    game_line("Capture window", x);
    {
        static const char *const wnotes[] = {0, "this game's window, not the whole screen", "the whole screen"};
        snprintf(def, sizeof def, "Default - %s", c.window_capture ? "On" : "Off");
        const char *witems[] = {def, "On", "Off"};
        i32 wsel = r.window > 0 ? 1 : r.window < 0 ? 2 : 0;
        if (opt_combo("##window", witems, wnotes, 3, &wsel, cw)) {
            r.window = wsel == 1 ? 1 : wsel == 2 ? -1 : 0;
            log_named("options: %s capture window: %s", a.exe.s, wsel == 1 ? "on" : wsel == 2 ? "off" : "default");
            options_apply(APPLY_RECORDER | APPLY_AUDIO);
        }
    }

    game_line("Mic", x);
    {
        static const char *const mnotes[] = {0, "on the Mic track while it's played", "no Mic track while it's played"};
        snprintf(def, sizeof def, "Default - %s", c.mic ? "On" : "Off");
        const char *mitems[] = {def, "On", "Off"};
        i32 msel = a.mic > 0 ? 1 : a.mic < 0 ? 2 : 0;
        if (opt_combo("##mic", mitems, mnotes, 3, &msel, cw)) {
            a.mic = (i8)(msel == 1 ? 1 : msel == 2 ? -1 : 0);
            log_named("options: %s mic: %s", a.exe.s, msel == 1 ? "on" : msel == 2 ? "off" : "default");
            options_apply(APPLY_AUDIO);
        }
    }

    game_line("Sessions", x);
    i32 m = a.session_mode;
    if (opt_combo("##mode", SESSION_LABELS, 0, COUNT(SESSION_LABELS), &m, cw)) {
        a.session_mode = (SessionMode)m;
        log_named("options: %s sessions: %s", a.exe.s, session_mode_name(a.session_mode));
        options_apply(0);
    }

    // Clip saved over this game: its chips under the label, as they don't fit the column
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Clip saved popup");
    if (toast_clip_chips("gameclip", TOAST_CLIP_DEFAULT, &a.toast_clip)) {
        log_named("options: %s clip saved popup: %s", a.exe.s, a.toast_clip ? toast_clip_name(a.toast_clip) : "same as all");
        options_apply(0);
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Keep clips at");
    i32 keep_h = a.save_h;
    if (save_h_chips("gamekeep", true, &keep_h)) {
        a.save_h = (i16)keep_h;
        log_named("options: %s clips kept at %d (0 = same as all, -1 = as recorded)", a.exe.s, keep_h);
        options_apply(0);
    }
    ImGui::PopStyleColor();

    if (rec_changed) {
        log_line("options: %s records at %g Mbps, %d fps, height %d, preset %s, %s, quality %d (0 or empty = the default)",
                 a.exe.s, r.bitrate_mbps, r.fps, r.height, r.preset.s, r.rate_control.s, r.cq);
        options_apply(APPLY_RECORDER);
    }

    ImGui::Dummy(ImVec2(0, dp(2)));
    f32 bw = dp(84);
    bool custom = r.bitrate_mbps || r.fps || r.height || r.preset.s[0] || r.rate_control.s[0] || r.cq || r.window;
    ImGui::SetCursorPosX(x + cw - 2 * bw - dp(8));
    if (kit_button("Reset", KIT_GHOST, ImVec2(bw, 0), custom)) {
        r = {};
        log_named("options: %s records with the default settings", a.exe.s);
        options_apply(APPLY_RECORDER | APPLY_AUDIO);
    }
    ImGui::SameLine(0, dp(8));
    if (kit_button("Done", KIT_PRIMARY, ImVec2(bw, 0))) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    ImGui::PopStyleVar(2);
}

// What a game records with, if it differs: "60 Mbps - 120 fps".
static void game_summary(const AppInfo &a, char *out, i32 cap)
{
    const RecOverride &r = a.rec;
    out[0] = 0;
    i32 n = 0;
    auto add = [&](const char *t) { n += snprintf(out + n, cap - n, "%s%s", n ? " - " : "", t); };
    char t[32];
    if (r.bitrate_mbps) { snprintf(t, sizeof t, "%g Mbps", r.bitrate_mbps); add(t); }
    if (r.height) { if (r.height < 0) add("native"); else { snprintf(t, sizeof t, "%dp", r.height); add(t); } }
    if (r.fps) { snprintf(t, sizeof t, "%d fps", r.fps); add(t); }
    if (r.preset.s[0]) add(PRESET_LABELS[preset_step(r.preset.s)]);
    if (r.rate_control.s[0]) add(RC_LABELS[rc_index(r.rate_control.s)]);
    if (r.window) add(r.window > 0 ? "its window" : "whole screen");
    if (a.session_mode == SESSION_ALWAYS) add("sessions saved");
    else if (a.session_mode == SESSION_NEVER) add("no sessions");
    if (a.toast_clip == TOAST_CLIP_FULL) add("full popup");
    else if (a.toast_clip == TOAST_CLIP_SMALL) add("small popup");
    else if (a.toast_clip == TOAST_CLIP_OFF) add("no popup");
    if (a.mic) add(a.mic > 0 ? "mic on" : "mic off");
    if (a.save_h < 0) add("clips as recorded");
    else if (a.save_h) { snprintf(t, sizeof t, "clips at %dp", a.save_h); add(t); }
    i32 keys = 0;
    for (i32 i = 0; i < g_app.config.hotkey_count; i++) keys += !strcmp(g_app.config.hotkeys[i].game.s, a.exe.s);
    if (keys) { snprintf(t, sizeof t, "%d hotkey%s", keys, keys == 1 ? "" : "s"); add(t); }
}

// ---------------------------------------------------------------------------------------------------------------
// Apps

// "Add app": a small popup under its button with the exe name and its category.
static void apps_add_popup(ImVec2 at, i32 rows)
{
    OptionsUi &o = g_app.options;
    Config &c = g_app.config;
    static const char *add_cats[] = {"Game", "App", "Chat", "Excluded"};
    static const AppCategory add_cat_values[] = {CAT_GAME, CAT_APP, CAT_COMMUNICATION, CAT_IGNORED};
    ImGui::SetNextWindowPos(at, ImGuiCond_Appearing, ImVec2(1, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(dp(18), dp(16)));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, rgb(COL_PANEL2));
    bool open = ImGui::BeginPopup("add app");
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (!open) return;
    f32 w = dp(300);
    ImGui::PushFont(g_font_bold);
    ImGui::TextUnformatted("Add an app");
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, dp(2)));
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::PushStyleColor(ImGuiCol_FrameBg, rgb(COL_HOVER));
    ImGui::SetNextItemWidth(w);
    bool enter = ImGui::InputTextWithHint("##add", "name.exe", o.add_exe, sizeof o.add_exe, ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::PopStyleColor();
    if (o.add_category < 0 || o.add_category >= COUNT(add_cats)) o.add_category = 0;
    kit_segmented("##addcat", add_cats, COUNT(add_cats), &o.add_category, (w - 3 * dp(4)) / 4);
    ImGui::Dummy(ImVec2(0, dp(2)));

    char exe[64];
    str_set(exe, o.add_exe);
    char *ex = trim(exe);
    for (char *p = ex; *p; p++) *p = (char)tolower((u8)*p);
    f32 bw = dp(84), gap = dp(8);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + w - 2 * bw - gap);
    if (kit_button("Cancel", KIT_GHOST, ImVec2(bw, 0))) ImGui::CloseCurrentPopup();
    ImGui::SameLine(0, gap);
    bool add = kit_button("Add", KIT_PRIMARY, ImVec2(bw, 0), ex[0] && c.app_count < COUNT(c.apps));
    if ((add || enter) && ex[0] && c.app_count < COUNT(c.apps)) {
        char name[64];
        size_t n = strlen(ex);
        snprintf(name, sizeof name, "%s%s", ex, n < 4 || strcmp(ex + n - 4, ".exe") ? ".exe" : "");
        AppInfo *a = config_app(&c, name);
        if (a) {
            app_set_category(a, add_cat_values[o.add_category]);
            o.add_exe[0] = 0;
            apps_order_extend();
            for (i32 i = 0; i < o.order_count; i++) // turn to its page
                if (&c.apps[o.order[i]] == a) o.apps_page = i / rows;
        }
        ImGui::CloseCurrentPopup();
    }
    kit_scroll_fade_window(COL_PANEL2);
    ImGui::EndPopup();
}

// Renaming an app (the right-click menu): the name it gets in files and on tracks. It starts as the app's name, or
// its exe's, all selected so typing replaces it. What is typed is looked for in the games list and on the art service;
// picking a game names the app that.
static void apps_rename_popup()
{
    OptionsUi &o = g_app.options;
    Config &c = g_app.config;
    ImGui::SetNextWindowSize(ImVec2(kit_px(480), 0));
    if (!kit_modal_begin("rename app", 18)) return;
    if (o.menu_app < 0 || o.menu_app >= c.app_count) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    AppInfo &a = c.apps[o.menu_app];
    char title[160];
    snprintf(title, sizeof title, "Name for %s", a.exe.s);
    kit_heading(title);

    static f64 changed_at;
    if (ImGui::IsWindowAppearing()) {
        if (a.name.s[0]) str_set(o.edit, a.name.s);
        else {
            snprintf(o.edit, 64, "%s", a.exe.s);
            size_t n = strlen(o.edit);
            if (n > 4 && !_stricmp(o.edit + n - 4, ".exe")) o.edit[n - 4] = 0;
        }
        changed_at = ImGui::GetTime();
        ImGui::SetKeyboardFocusHere();
    }
    ImGui::PushStyleColor(ImGuiCol_FrameBg, rgb(COL_HOVER));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(dp(12), dp(10)));
    ImGui::SetNextItemWidth(-1);
    bool enter = ImGui::InputText("##name", o.edit, 64, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
    if (ImGui::IsItemEdited()) changed_at = ImGui::GetTime();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();

    // The games: the games list's, which answer each key at once, then the art service's below them, asked once the
    // text stays the same a moment and shown only while they are for the text in the box. A name that is what was
    // typed goes first among the list's. Six rows, always, and the line under them, so the buttons stay where they are.
    // Icons are fetched only for the rows shown once the text has settled; while typing, only ones already loaded.
    const i32 ROWS = 6;
    static char local[ROWS][128], online[8][128], names[ROWS][128];
    static i32 online_years[8], years[ROWS];
    char q[64];
    str_set(q, o.edit);
    char *tq = trim(q);
    i32 nl = gamedb_find_local(tq, local, ROWS);
    bool settled = ImGui::GetTime() - changed_at > 0.2;
    if (*tq && !settled) ui_wake(); // drawn on until it settles, so the search goes out then
    i32 no = *tq && settled ? gamedb_find_online(tq, online, online_years, 8) : *tq ? -1 : 0;
    char want[128], letters[128];
    gdb_letters(tq, want, sizeof want);
    i32 n = 0;
    for (i32 pass = 0; pass < 3; pass++) // 0: the list's names that are what was typed; 1: the list's; 2: the art service's
        for (i32 i = pass < 2 ? 0 : nl; i < (pass < 2 ? nl : nl + (no > 0 ? no : 0)) && n < ROWS; i++) {
            const char *name = i < nl ? local[i] : online[i - nl];
            gdb_letters(name, letters, sizeof letters);
            if (pass == 0 && strcmp(letters, want)) continue;
            bool dup = false;
            for (i32 d = 0; d < n && !dup; d++) {
                char seen[128];
                gdb_letters(names[d], seen, sizeof seen);
                dup = !strcmp(seen, letters);
            }
            if (dup) continue;
            str_set(names[n], name);
            years[n++] = i < nl ? 0 : online_years[i - nl];
        }

    ImGui::Dummy(ImVec2(0, dp(2)));
    bool picked = false;
    f32 w = ImGui::GetContentRegionAvail().x, rh = dp(46), is = dp(32);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 l0 = ImGui::GetCursorScreenPos();
    for (i32 i = 0; i < n; i++) {
        ImVec2 r0(l0.x, l0.y + i * rh);
        ImGui::SetCursorScreenPos(r0);
        ImGui::PushID(i);
        if (ImGui::Selectable("##pick", false, 0, ImVec2(w, rh - dp(2)))) {
            snprintf(o.edit, 64, "%s", names[i]);
            picked = true;
        }
        ImGui::PopID();
        ImVec2 i0(r0.x + dp(8), floorf(r0.y + (rh - dp(2) - is) / 2));
        ID3D11ShaderResourceView *icon = game_db_icon(names[i], settled);
        if (icon) dl->AddImageRounded((ImTextureID)icon, i0, ImVec2(i0.x + is, i0.y + is), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, dp(6));
        else game_initials_tile(dl, names[i], i0, is, dp(6));
        f32 right = r0.x + w - dp(10);
        if (years[i]) {
            char y[8];
            snprintf(y, sizeof y, "%d", years[i]);
            ImGui::PushFont(g_font_small);
            f32 yw = ImGui::CalcTextSize(y).x;
            ImGui::PopFont();
            right -= yw;
            opt_text_at(dl, g_font_small, ImVec2(right, floorf(r0.y + (rh - dp(2) - g_font_small->FontSize) / 2)), COL_FAINT, y, right + yw + 1);
            right -= dp(12);
        }
        opt_text_at(dl, g_font, ImVec2(i0.x + is + dp(12), floorf(r0.y + (rh - dp(2) - g_font->FontSize) / 2)), COL_TEXT, names[i], right);
    }
    ImGui::SetCursorScreenPos(ImVec2(l0.x, l0.y + ROWS * rh));
    const char *status = !o.edit[0] ? "Type a name, or pick the game it is"
                       : no < 0    ? "Searching..."
                       : !n        ? "No game has that name; it is kept as typed"
                                   : " ";
    ImGui::PushFont(g_font_small);
    ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_FAINT));
    ImGui::TextUnformatted(status);
    ImGui::PopStyleColor();
    ImGui::PopFont();

    i32 b = kit_dialog_buttons(ICON_RENAME "  Save", KIT_PRIMARY);
    if (b == -1 || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
    else if (b == 1 || enter || picked) {
        char hint[64];
        if (a.desc.s[0]) str_set(hint, a.desc.s); // what it shows as with no name: its File description
        else default_app_name(a.exe.s, hint, sizeof hint);
        char name[64];
        str_set(name, o.edit);
        for (char *p = name; *p; p++) if (*p == '|') *p = ' '; // | separates fields in settings.txt
        char was[64];
        str_set(was, a.name.s[0] ? a.name.s : hint);
        str_set(a.name.s, trim(name));
        log_named("options: %s is shown as \"%s\"", a.exe.s, a.name.s[0] ? a.name.s : hint);
        if (picked) { // a game from the list, not a typed name: the app is that game
            if (app_category(g_app.config, a) != CAT_GAME) app_set_category(&a, CAT_GAME);
            gamedb_pick(a, was, a.name.s);
            gamedb_game_picked(a.name.s);
        }
        sessions_game_renamed(a.exe.s, false);
        options_apply(APPLY_AUDIO);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// The controls on an app row: an arrow that moves it between Included and Excluded, then the three categories an
// included app can have, the app's own one filled in its colour. All of it keeps its place whatever is chosen.
static const AppCategory ROW_CATS[] = {CAT_GAME, CAT_APP, CAT_COMMUNICATION};
static f32 cat_pill_w() { return dp(84); }
static f32 cat_pills_w() { return ImGui::GetFrameHeight() + dp(14) + COUNT(ROW_CATS) * cat_pill_w() + (COUNT(ROW_CATS) - 1) * dp(4); }

// An arrow pointing the way the app would go along the tabs (right to Excluded, left back to Included), then the
// categories. `own` is filled; `inherited` (a folder's rule, when there's no own one) is only outlined. Moving it
// back makes it an App; picking a category of an excluded one includes it too.
static bool cat_pills_draw(AppCategory own, AppCategory inherited, f32 x, f32 y, AppCategory *picked)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 w = cat_pill_w(), h = ImGui::GetFrameHeight(), gap = dp(4);
    bool changed = false;
    AppCategory effective = own != CAT_NONE ? own : inherited;
    bool included = effective != CAT_IGNORED;
    ImGui::SetCursorScreenPos(ImVec2(x, y));
    kit_next_tip(included ? "Move to Excluded" : "Move to Included");
    if (kit_icon_button(included ? ICON_FORWARD : ICON_BACK, "##move", KIT_GHOST)) {
        *picked = included ? CAT_IGNORED : CAT_APP;
        changed = true;
    }
    x += h + dp(14);
    for (i32 i = 0; i < COUNT(ROW_CATS); i++) {
        AppCategory cat = ROW_CATS[i];
        ImVec2 p(x + i * (w + gap), y);
        ImGui::SetCursorScreenPos(p);
        ImGui::PushID(i);
        bool clicked = ImGui::InvisibleButton("##cat", ImVec2(w, h));
        ImGui::PopID();
        bool hot = ImGui::IsItemHovered(), on = own == cat, via = !on && own == CAT_NONE && inherited == cat;
        u32 col = category_colour(cat);
        if (on) dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), col32(col, 0.2f), h / 2);
        else if (hot) dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), col32(COL_PANEL2), h / 2);
        if (on || via) dl->AddRect(p, ImVec2(p.x + w, p.y + h), col32(col, on ? 0.7f : 0.45f), h / 2, 0, dp(1));
        const char *label = CATEGORY_LABELS[cat];
        ImFont *font = on ? g_font_bold : g_font;
        f32 tw = text_w(font, label);
        opt_text_at(dl, font, ImVec2(floorf(p.x + (w - tw) / 2), floorf(p.y + (h - font->FontSize) / 2)),
                    on || via ? col : hot ? COL_TEXT : included ? COL_DIM : 0x4d4d4d, label, p.x + w);
        if (clicked && !on) {
            *picked = cat;
            changed = true;
        }
    }
    return changed;
}

static bool cat_pills(AppInfo *a, f32 x, f32 y)
{
    AppCategory picked;
    if (!cat_pills_draw(a->category, app_category(g_app.config, *a), x, y, &picked)) return false;
    app_set_category(a, picked);
    // One that now belongs under another tab goes there at once
    OptionsUi &o = g_app.options;
    if (!app_matches(*a, o.filter, o.search)) o.order_dirty = true;
    return true;
}

static bool pick_folder(const Path &start, Path *out, HWND owner = 0);

// Where Rekodr's things go when the player picks or types `picked` for them: a Rekodr folder inside it (D:\ gives
// D:\Rekodr), or the folder itself when it's already named Rekodr.
static Path app_folder_in(const Path &picked)
{
    Path p = picked;
    size_t n = wcslen(p.s);
    while (n > 3 && (p.s[n - 1] == L'\\' || p.s[n - 1] == L'/')) p.s[--n] = 0;
    const wchar_t *slash = wcsrchr(p.s, L'\\');
    if (!_wcsicmp(slash ? slash + 1 : p.s, L"" APP_NAME)) return p;
    return path_join(p, L"" APP_NAME);
}

// Whether a file in a save folder's Data folder starts as Rekodr writes it: one kind's first line.
static bool save_note_is_ours(const Path &dir, const wchar_t *pattern, const char *first)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(dir, pattern).s, &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ours = false;
    i32 left = 8; // files looked into
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char line[64] = "";
        if (FILE *f = _wfopen(path_join(dir, fd.cFileName).s, L"rb")) {
            if (!fgets(line, sizeof line, f)) line[0] = 0;
            fclose(f);
        }
        ours = starts_with(line, first);
    } while (!ours && --left && FindNextFileW(h, &fd));
    FindClose(h);
    return ours;
}

// Whether one of the first videos in the year folders of `top` (Clips or Sessions) has Rekodr's tag.
static bool save_video_is_ours(const Path &top)
{
    WIN32_FIND_DATAW fd, v;
    HANDLE years = FindFirstFileW(path_join(top, L"*").s, &fd);
    if (years == INVALID_HANDLE_VALUE) return false;
    bool ours = false;
    i32 left = 4; // videos read
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !backup_is_year(fd.cFileName)) continue;
        Path dir = path_join(top, fd.cFileName);
        HANDLE h = FindFirstFileW(path_join(dir, L"*.mp4").s, &v);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (v.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            static MediaProbe p;
            char err[512];
            left--;
            ours = export_probe(path_join(dir, v.cFileName), &p, err, sizeof err) && starts_with(p.comment, "rekodr");
        } while (!ours && left && FindNextFileW(h, &v));
        FindClose(h);
    } while (!ours && left && FindNextFileW(years, &fd));
    FindClose(years);
    return ours;
}

// Whether a folder is a save folder with a library in it: its Data folder has a layers file or a session's record
// (every save writes one), or, with those gone, its Clips or Sessions has a video Rekodr tagged in a year folder.
// Another program's Clips or Data folder is neither.
static bool save_folder_has_library(const Path &dir)
{
    Path data = save_data_dir(dir);
    return save_note_is_ours(data, L"*.layers.txt", "# Rekodr layers") ||
           save_note_is_ours(data, L"*.session.txt", "# Rekodr session record") ||
           save_video_is_ours(path_join(dir, L"Clips")) || save_video_is_ours(path_join(dir, L"Sessions"));
}

// The save folder for a folder the player picks or types: the folder itself when it already has a library in it,
// whatever its name, else Rekodr's folder there (app_folder_in).
static Path save_folder_in(const Path &picked)
{
    Path p = picked;
    size_t n = wcslen(p.s);
    while (n > 3 && (p.s[n - 1] == L'\\' || p.s[n - 1] == L'/')) p.s[--n] = 0;
    return save_folder_has_library(p) ? p : app_folder_in(p);
}

// The Projects folder for a folder the player picks or types: the folder itself, or a Projects folder in a drive's
// root (D:\ gives D:\Projects)
static Path projects_folder_in(const Path &picked)
{
    Path p = picked;
    size_t n = wcslen(p.s);
    while (n > 3 && (p.s[n - 1] == L'\\' || p.s[n - 1] == L'/')) p.s[--n] = 0;
    return n <= 3 ? path_join(p, L"Projects") : p;
}

// Where the buffer goes when the player picks or types `picked`: a buffer folder in Rekodr's folder there (D:\ gives
// D:\Rekodr\buffer), or the folder itself when it's named buffer or already holds one and has nothing else in it
// (bm_only_buffer). A folder with other things in it is never the buffer itself.
static Path buffer_folder_in(const Path &picked)
{
    Path p = picked;
    size_t n = wcslen(p.s);
    while (n > 3 && (p.s[n - 1] == L'\\' || p.s[n - 1] == L'/')) p.s[--n] = 0;
    const wchar_t *slash = wcsrchr(p.s, L'\\');
    bool named = !_wcsicmp(slash ? slash + 1 : p.s, L"buffer");
    if ((named || bm_has_buffer(p)) && bm_only_buffer(p)) return p;
    return path_join(app_folder_in(p), L"buffer");
}

// Where the cache goes when the player picks or types `picked`: a cache folder in Rekodr's folder there (D:\ gives
// D:\Rekodr\cache), or the folder itself when it's named cache.
static Path cache_folder_in(const Path &picked)
{
    Path p = picked;
    size_t n = wcslen(p.s);
    while (n > 3 && (p.s[n - 1] == L'\\' || p.s[n - 1] == L'/')) p.s[--n] = 0;
    const wchar_t *slash = wcsrchr(p.s, L'\\');
    if (!_wcsicmp(slash ? slash + 1 : p.s, L"cache")) return p;
    return path_join(app_folder_in(p), L"cache");
}

// Editing a folder rule's path, where a * can stand for one folder of any name (VoiceStreams\*\clips-off).
static void folder_edit_popup()
{
    OptionsUi &o = g_app.options;
    Config &c = g_app.config;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(dp(18), dp(16)));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, rgb(COL_PANEL2));
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    bool open = ImGui::BeginPopup("edit folder");
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (!open) return;
    if (o.menu_folder < 0 || o.menu_folder >= c.folder_count) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    FolderRule &r = c.folders[o.menu_folder];
    f32 w = dp(520);
    ImGui::PushFont(g_font_bold);
    ImGui::TextUnformatted("Folder");
    ImGui::PopFont();
    if (ImGui::IsWindowAppearing()) {
        str_set(o.edit, r.path);
        ImGui::SetKeyboardFocusHere();
    }
    ImGui::PushStyleColor(ImGuiCol_FrameBg, rgb(COL_HOVER));
    ImGui::SetNextItemWidth(w);
    bool enter = ImGui::InputText("##path", o.edit, sizeof r.path, ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::PopStyleColor();
    ImGui::PushFont(g_font_small);
    kit_dim("A * matches any one folder");
    ImGui::PopFont();
    f32 bw = dp(84), gap = dp(8);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + w - 2 * bw - gap);
    if (kit_button("Cancel", KIT_GHOST, ImVec2(bw, 0))) ImGui::CloseCurrentPopup();
    ImGui::SameLine(0, gap);
    char path[MAX_PATH * 2];
    str_set(path, trim(o.edit));
    for (char *p = path; *p; p++) if (*p == '|') *p = ' '; // | separates fields in settings.txt
    i32 other = folder_find(path);
    bool ok = path[0] && (other < 0 || other == o.menu_folder);
    if ((kit_button("Save", KIT_PRIMARY, ImVec2(bw, 0), ok) || enter) && ok) {
        log_line("options: folder rule %s is now %s", r.path, path);
        str_set(r.path, path);
        o.order_dirty = true;
        options_apply(APPLY_AUDIO | APPLY_RECORDER);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// Opens a rule's folder in Explorer (for one with a *, the part above it).
static void folder_open(const char *path)
{
    char u[MAX_PATH * 2];
    str_set(u, path);
    char *star = strchr(u, '*');
    if (star) *star = 0;
    wchar_t w[MAX_PATH];
    utf8_to_wide(u, w, MAX_PATH);
    shell_open(w);
    log_line("showing %s in Explorer", u);
}

// The Folders list: one row per rule, the same size as an app row.
static void folders_rows(i32 rows, f32 rh, i32 *open_popup)
{
    OptionsUi &o = g_app.options;
    Config &c = g_app.config;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 fh = ImGui::GetFrameHeight();
    f32 x0 = g_card.a.x + dp(OPT_PAD), x1 = g_card.a.x + g_card.w - dp(OPT_PAD);
    f32 more_x = x1 - fh, pills_x = more_x - fh - dp(24) - cat_pills_w(); // in line with the apps' pills
    f32 is = dp(34), text_x = x0 + is + dp(14), text_max = pills_x - dp(16);
    i16 shown[COUNT(c.folders)];
    i32 n = 0;
    for (i32 i = 0; i < c.folder_count; i++) {
        char hay[MAX_PATH * 2], needle[64];
        str_set(hay, c.folders[i].path);
        str_set(needle, o.search);
        char *nd = trim(needle);
        for (char *p = hay; *p; p++) *p = (char)tolower((u8)*p);
        for (char *p = nd; *p; p++) *p = (char)tolower((u8)*p);
        if (!nd[0] || strstr(hay, nd)) shown[n++] = (i16)i;
    }
    for (i32 r = 0; r < rows; r++) {
        i32 k = o.folders_page * rows + r;
        opt_row_begin(0, 0, 0, rh, k < n);
        if (k >= n) {
            if (n == 0 && r == 0) opt_empty_row(o.search[0] ? "No match" : "No folder rules. Add one with Add folder.");
            opt_row_end();
            continue;
        }
        i32 idx = shown[k];
        FolderRule &f = c.folders[idx];
        ImGui::PushID(idx);
        bool hot = opt_row_hover();
        f32 cy = opt_row_frame_y();
        ImVec2 ia(x0, floorf(g_row.y + (rh - is) / 2));
        u32 col = category_colour(f.category);
        dl->AddRectFilled(ia, ImVec2(ia.x + is, ia.y + is), col32(col, 0.18f), dp(8));
        ImGui::PushFont(g_font_icon);
        ImVec2 gs = ImGui::CalcTextSize(ICON_FOLDER);
        dl->AddText(ImVec2(floorf(ia.x + (is - gs.x) / 2), floorf(ia.y + (is - gs.y) / 2)), col32(col), ICON_FOLDER);
        ImGui::PopFont();

        // Its last folder name, and under it the whole path and how many apps it sorts
        const char *name = f.path;
        for (const char *p = f.path; *p; p++)
            if ((*p == '\\' || *p == '/') && p[1] && p[1] != '\\' && p[1] != '/') name = p + 1;
        f32 nh = g_font_bold->FontSize, sh = g_font_small->FontSize, ty = floorf(g_row.y + (rh - nh - dp(3) - sh) / 2);
        opt_text_at(dl, g_font_bold, ImVec2(text_x, ty), COL_TEXT, name, text_max);
        char line[MAX_PATH * 2 + 32];
        i32 apps = folder_app_count(idx);
        snprintf(line, sizeof line, "%s - %d app%s", f.path, apps, apps == 1 ? "" : "s");
        opt_text_at(dl, g_font_small, ImVec2(text_x, ty + nh + dp(3)), COL_DIM, line, text_max);

        AppCategory picked;
        if (cat_pills_draw(f.category, CAT_NONE, pills_x, cy, &picked)) folder_set(f.path, picked);

        ImGui::SetCursorScreenPos(ImVec2(more_x, cy));
        kit_next_tip("More options. Right-click the row too");
        bool more = kit_icon_button(ICON_MORE, "##more");
        if (more || (hot && ImGui::IsMouseClicked(ImGuiMouseButton_Right))) {
            o.menu_folder = idx;
            *open_popup = 4;
        }
        ImGui::PopID();
        opt_row_end();
    }
    o.folders_shown = n;
}

static bool g_opt_show_game; // "show game-settings": the first game's Recording settings, once
static void options_apps()
{
    OptionsUi &o = g_app.options;
    Config &c = g_app.config;
    if (o.order_dirty) apps_order_make();
    apps_order_extend();

    // Tabs with their counts (each as wide as the widest can be, so none moves); search and Add on the right
    static const char *tabs[] = {"New", "Included", "Excluded", "Folders"};
    i32 counts[4] = {}, folder_only = 0;
    for (i32 i = 0; i < c.app_count; i++) {
        AppCategory cat = app_category(c, c.apps[i]);
        if (app_folder_only(c.apps[i])) {
            folder_only++;
            continue;
        }
        counts[cat == CAT_NONE ? FILTER_NEW : cat == CAT_IGNORED ? FILTER_IGNORED : FILTER_INCLUDED]++;
    }
    counts[FILTER_FOLDERS] = c.folder_count;
    bool folders = o.filter == FILTER_FOLDERS;
    f32 fh = ImGui::GetFrameHeight();
    f32 search_w = dp(220), add_w = dp(118), tab_w = text_w(g_font, "Excluded") + text_w(g_font, "999") + kit_px(36);
    ImVec2 filter_at = ImGui::GetCursorScreenPos();
    for (i32 i = 0; i < COUNT(tabs); i++) {
        char id[32], n[16];
        snprintf(id, sizeof id, "%s##tab%d", tabs[i], i);
        snprintf(n, sizeof n, "%d", counts[i]);
        if (i) ImGui::SameLine(0, dp(6));
        if (kit_chip(id, o.filter == i, n, tab_w) && o.filter != i) {
            o.filter = i;
            o.order_dirty = true;
            o.apps_page = 0;
            o.folders_page = 0;
        }
    }
    f32 filter_w = COUNT(tabs) * tab_w + (COUNT(tabs) - 1) * dp(6);
    // The search takes what the row has left, between a narrowest and a widest
    ImGui::SetCursorScreenPos(ImVec2(filter_at.x + filter_w + dp(10), filter_at.y));
    f32 room = ImGui::GetContentRegionAvail().x - add_w - dp(10);
    search_w = room < dp(120) ? dp(120) : room > search_w ? search_w : room;
    f32 right_w = search_w + dp(10) + add_w;
    if (ImGui::GetContentRegionAvail().x > right_w) kit_align_right(right_w);
    if (kit_search("##search", o.search, sizeof o.search, "Search", search_w)) {
        o.order_dirty = true;
        o.apps_page = 0;
        o.folders_page = 0;
    }
    ImGui::SameLine(0, dp(10));
    ImVec2 add_at = ImGui::GetCursorScreenPos();
    if (folders) {
        Path start = {}, picked = {};
        if (kit_button(ICON_ADD "  Add folder##add", KIT_SECONDARY, ImVec2(add_w, 0), c.folder_count < COUNT(c.folders)) &&
            pick_folder(start, &picked)) {
            char u[MAX_PATH * 2];
            wide_to_utf8(picked.s, u, sizeof u);
            if (folder_find(u) < 0) folder_set(u, CAT_APP);
        }
    } else if (kit_button(ICON_ADD "  Add app##add", KIT_SECONDARY, ImVec2(add_w, 0), c.app_count < COUNT(c.apps))) {
        str_set(o.add_exe, o.search);
        ImGui::OpenPopup("add app");
    }
    ImGui::Dummy(ImVec2(0, dp(2)));

    f32 rh = dp(50);
    i32 rows = opt_rows_fit(rh, opt_pager_h());
    i32 open_popup = 0; // 1 the menu, 2 a game's settings, 3 rename, 4 a folder's menu: opened outside the rows' ID scopes
    opt_card_begin();
    if (folders) folders_rows(rows, rh, &open_popup);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 x0 = g_card.a.x + dp(OPT_PAD), x1 = g_card.a.x + g_card.w - dp(OPT_PAD);
    // A new app's row has Remove from list beside its menu; the slot is kept on every row so nothing moves
    f32 more_x = x1 - fh, remove_x = more_x - fh - dp(4), pills_x = remove_x - dp(20) - cat_pills_w();
    f32 is = dp(34), text_x = x0 + is + dp(14), text_max = pills_x - dp(16);
    i32 remove = -1; // done after the rows: it takes the app out of the list they are drawn from

    for (i32 r = 0; r < rows && !folders; r++) {
        i32 k = o.apps_page * rows + r;
        opt_row_begin(0, 0, 0, rh, k < o.order_count);
        if (k >= o.order_count) {
            if (o.order_count == 0 && r == 0) {
                char msg[96];
                if (o.search[0]) snprintf(msg, sizeof msg, "No match. Add %s with Add app.", o.search);
                else snprintf(msg, sizeof msg, "%s", o.filter == FILTER_NEW      ? "Nothing new. Apps show up here when they play sound"
                                                     : o.filter == FILTER_INCLUDED ? "Nothing recorded yet. Pick Game, App or Chat on a new app"
                                                                                   : "Nothing excluded. An app's arrow moves it here");
                opt_empty_row(msg);
            }
            opt_row_end();
            continue;
        }
        i32 idx = o.order[k];
        AppInfo &a = c.apps[idx];
        ImGui::PushID(idx);
        bool hot = opt_row_hover();
        f32 cy = opt_row_frame_y();

        char name[64];
        audio_display_name(c, a.exe.s, name, sizeof name);
        app_icon_draw(dl, ImVec2(x0, floorf(g_row.y + (rh - is) / 2)), is, a, name);

        // Name, with a "new" tag; under it the exe, when it was heard, and what a game does differently
        AppCategory cat = app_category(c, a);
        bool is_new = cat == CAT_NONE;
        f32 nh = g_font_bold->FontSize, sh = g_font_small->FontSize, ty = floorf(g_row.y + (rh - nh - dp(3) - sh) / 2);
        f32 tag_w = is_new ? opt_pill_w("new") + dp(8) : 0;
        opt_text_at(dl, g_font_bold, ImVec2(text_x, ty), COL_TEXT, name, text_max - tag_w);
        if (is_new) {
            f32 nw = fminf(text_w(g_font_bold, name), text_max - tag_w - text_x);
            opt_pill(dl, ImVec2(text_x + nw + dp(8), ty + nh / 2 + dp(1)), "new", 0x3a2e14, COL_WARN);
        }
        char line[192], when[32], summary[96] = "";
        bool playing = app_playing(a.exe.s);
        if (playing) str_set(when, "playing now");
        else ago_text(a.last_heard_us, when, sizeof when);
        if (cat == CAT_GAME) game_summary(a, summary, sizeof summary);
        if (!playing && !a.last_heard_us) when[0] = 0; // added by hand, not heard yet
        snprintf(line, sizeof line, "%s%s%s%s%s", a.exe.s, when[0] ? " - " : "", when, summary[0] ? " - " : "", summary);
        opt_text_at(dl, g_font_small, ImVec2(text_x, ty + nh + dp(3)), playing ? COL_OK : COL_DIM, line, text_max);

        cat_pills(&a, pills_x, cy);

        if (is_new) {
            ImGui::SetCursorScreenPos(ImVec2(remove_x, cy));
            kit_next_tip("Remove from list");
            if (kit_icon_button(ICON_CLOSE, "##remove")) remove = idx;
        }
        ImGui::SetCursorScreenPos(ImVec2(more_x, cy));
        kit_next_tip("More options. Right-click the row too");
        bool more = kit_icon_button(ICON_MORE, "##more");
        if (more || (hot && ImGui::IsMouseClicked(ImGuiMouseButton_Right))) {
            o.menu_app = idx;
            app_find_path(a.exe.s, &o.menu_path);
            open_popup = 1;
        }
        ImGui::PopID();
        opt_row_end();
    }
    opt_card_end(10);
    if (remove >= 0) app_dismiss(remove);

    if (open_popup == 1) ImGui::OpenPopup("app menu");
    kit_popup_style_push(8);
    bool menu = ImGui::BeginPopup("app menu");
    kit_popup_style_pop();
    if (menu) {
        // The app, its file (only when its path is known), its folder's rule, then taking it off the list
        AppInfo *a = o.menu_app >= 0 && o.menu_app < c.app_count ? &c.apps[o.menu_app] : 0;
        if (a) {
            if (app_category(c, *a) == CAT_GAME && kit_menu_item(ICON_SETTINGS, "Recording settings")) open_popup = 2;
            // A java's given name names no game (app_given_name), so a java has none to give
            if (!is_java_exe(a->exe.s) && kit_menu_item(ICON_RENAME, "Name or game")) open_popup = 3;
            if (o.menu_path.s[0]) {
                ImGui::Separator();
                if (kit_menu_item(ICON_FOLDER, "Show in folder")) reveal_file(o.menu_path);
            }
            // Its folder: a rule for every app in it (shown under Folders), or back to following the one there is
            char dir[MAX_PATH * 2] = "";
            path_folder(a->path, dir, sizeof dir);
            bool follow = a->category != CAT_NONE && folder_rule_for(c.folders, c.folder_count, a->path) >= 0;
            bool add = dir[0] && folder_find(dir) < 0 && c.folder_count < COUNT(c.folders);
            if (follow || add) ImGui::Separator();
            if (follow && kit_menu_item(ICON_FOLDER, "Follow its folder's rule")) {
                app_set_category(a, CAT_NONE);
                o.order_dirty = true;
            }
            if (add && kit_menu_item(ICON_ADD, "Rule for its folder")) {
                AppCategory cat = app_category(c, *a);
                folder_set(dir, cat != CAT_NONE ? cat : CAT_APP);
                o.filter = FILTER_FOLDERS;
                o.folders_page = 0;
                o.search[0] = 0;
            }
            ImGui::Separator();
            if (kit_menu_item(ICON_CLOSE, "Remove from list")) app_dismiss(o.menu_app);
        }
        ImGui::EndPopup();
    }
    if (open_popup == 4) ImGui::OpenPopup("folder menu");
    kit_popup_style_push(8);
    bool fmenu = ImGui::BeginPopup("folder menu");
    kit_popup_style_pop();
    if (fmenu) {
        bool have = o.menu_folder >= 0 && o.menu_folder < c.folder_count;
        if (have && kit_menu_item(ICON_FOLDER, "Open in Explorer")) folder_open(c.folders[o.menu_folder].path);
        if (have && kit_menu_item(ICON_EDIT, "Edit path")) open_popup = 5;
        if (have && kit_menu_item(ICON_DELETE, "Remove", true)) folder_remove(o.menu_folder);
        ImGui::EndPopup();
    }
    if (open_popup == 5) ImGui::OpenPopup("edit folder");
    folder_edit_popup();
    if (g_opt_show_game) {
        g_opt_show_game = false;
        for (i32 i = 0; i < c.app_count; i++)
            if (app_category(c, c.apps[i]) == CAT_GAME) {
                o.menu_app = i;
                open_popup = 2;
                break;
            }
    }
    if (open_popup == 2) ImGui::OpenPopup("game settings");
    if (open_popup == 3) ImGui::OpenPopup("rename app");
    game_settings_popup();
    apps_rename_popup();
    apps_add_popup(ImVec2(add_at.x + add_w, add_at.y + fh + dp(6)), rows);

    char left[48];
    if (folders) {
        snprintf(left, sizeof left, "%d folder%s", o.folders_shown, o.folders_shown == 1 ? "" : "s");
        opt_pager("folders", &o.folders_page, o.folders_shown, rows, left);
    } else {
        if (folder_only && o.filter != FILTER_NEW)
            snprintf(left, sizeof left, "%d app%s, %d more under Folders", o.order_count, o.order_count == 1 ? "" : "s", folder_only);
        else snprintf(left, sizeof left, "%d app%s", o.order_count, o.order_count == 1 ? "" : "s");
        opt_pager("apps", &o.apps_page, o.order_count, rows, left);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Hotkeys

// What a hotkey does, and its choice: a save's is its length, the others' one of a list, each a command. A Custom
// marker's command carries its colour and note ("mark red Clutch").
static const char *ACTION_LABELS[] = {"Save the last", "Add a marker", "Recording", "Open Rekodr"};
enum { ACT_SAVE, ACT_MARK, ACT_RECORDING, ACT_OPEN };
enum { MARK_DEFAULT, MARK_ADVANCED, MARK_CUSTOM };
struct ActionChoice { const char *label, *command, *note; }; // note: under its name in the list, and its tooltip
static const ActionChoice MARK_CHOICES[] = {
    {"Default", "mark", "Adds a marker. Nothing pops up, you keep playing"},
    {"Advanced", "mark ask", "A pop-up on each press: choose the colour and type a note"},
    {"Custom", "mark red", "Always the colour and note you set here"},
};
static const ActionChoice RECORDING_CHOICES[] = {
    {"On / off", "toggle", "One key turns recording off, and on again"},
    {"On", "resume", "Turns recording on. Does nothing if it is on"},
    {"Off", "pause", "Turns recording off. Does nothing if it is off"},
};
static const ActionChoice OPEN_CHOICES[] = {
    {"Library", "open", "Opens Rekodr on the Library"},
    {"Timeline", "timeline", "Opens Rekodr on the timeline"},
    {"Options", "options", "Opens Rekodr on Options"},
    {"Last clip in editor", "edit-last", "Opens the newest clip in the editor"},
    {"Last session", "last-session", "Opens the timeline on your last game session"},
    {"Clips folder", "folder", "Opens the clips folder in Explorer, the newest clip picked"},
    {"Where I left it", "last-screen", "Opens Rekodr on the screen you used last"},
};
struct ActionChoices { const ActionChoice *list; i32 count; };
static const ActionChoices ACTION_CHOICES[] = {
    {0, 0}, {MARK_CHOICES, COUNT(MARK_CHOICES)}, {RECORDING_CHOICES, COUNT(RECORDING_CHOICES)}, {OPEN_CHOICES, COUNT(OPEN_CHOICES)}};
static const char *LENGTH_UNITS[] = {"sec", "min", "hr"};

static void marker_args(const char *arg, u8 *colour, char (&note)[256]); // markers.cpp

// Which action a hotkey's action is, -1 for one not listed, and which of its choices (0 for a save)
static i32 action_index(const char *action, i32 *choice = 0)
{
    i32 none;
    if (!choice) choice = &none;
    *choice = 0;
    if (!strcmp(action, "save") || !strncmp(action, "save ", 5)) return ACT_SAVE;
    if (!strncmp(action, "mark ", 5) && strcmp(action, "mark ask")) {
        *choice = MARK_CUSTOM;
        return ACT_MARK;
    }
    for (i32 a = 0; a < COUNT(ACTION_CHOICES); a++)
        for (i32 k = 0; k < ACTION_CHOICES[a].count; k++)
            if (!strcmp(action, ACTION_CHOICES[a].list[k].command)) {
                *choice = k;
                return a;
            }
    return -1;
}

// A Custom marker's colour (an index into MARKER_COLOURS, never 0: it always has one) and note
static void mark_custom_read(const char *action, u8 *colour, char (&note)[256])
{
    marker_args(action + 4, colour, note);
    if (!*colour) *colour = 1;
}

// Sets a Custom marker's command; a note too long for it is cut at the start of a character
static void mark_custom_set(Str64 *action, u8 colour, const char *note)
{
    const char *name = MARKER_COLOURS[colour ? colour : 1].name;
    char cut[sizeof action->s];
    i32 room = (i32)sizeof action->s - 7 - (i32)strlen(name); // "mark ", the colour, " " and the NUL
    str_set(cut, note);
    if ((i32)strlen(cut) > room) {
        while (room > 0 && ((u8)cut[room] & 0xC0) == 0x80) room--;
        cut[room] = 0;
    }
    snprintf(action->s, sizeof action->s, "mark %s%s%s", name, cut[0] ? " " : "", cut);
}

// "save 90s" -> 90 and seconds; "save 2m" -> 2 and minutes.
static void save_length(const char *action, f64 *amount, i32 *unit)
{
    const char *arg = strchr(action, ' ');
    *amount = 30;
    *unit = 0;
    if (!arg) return;
    char *end = 0;
    f64 v = strtod(arg + 1, &end);
    if (end == arg + 1 || v <= 0) return;
    *amount = v;
    *unit = *end == 'm' ? 1 : *end == 'h' ? 2 : 0;
}

static void set_save_action(Str64 *action, f64 amount, i32 unit)
{
    snprintf(action->s, sizeof action->s, "save %g%c", amount, "smh"[unit]);
}

// The name hotkey_parse knows for an ImGui key, or 0.
static const char *key_name(ImGuiKey k)
{
    static char buf[8];
    if (k >= ImGuiKey_A && k <= ImGuiKey_Z) { snprintf(buf, sizeof buf, "%c", 'A' + (k - ImGuiKey_A)); return buf; }
    if (k >= ImGuiKey_0 && k <= ImGuiKey_9) { snprintf(buf, sizeof buf, "%c", '0' + (k - ImGuiKey_0)); return buf; }
    if (k >= ImGuiKey_F1 && k <= ImGuiKey_F24) { snprintf(buf, sizeof buf, "F%d", 1 + (k - ImGuiKey_F1)); return buf; }
    if (k >= ImGuiKey_Keypad0 && k <= ImGuiKey_Keypad9) { snprintf(buf, sizeof buf, "Num%d", k - ImGuiKey_Keypad0); return buf; }
    switch (k) {
    case ImGuiKey_Space: return "Space";
    case ImGuiKey_Enter: return "Enter";
    case ImGuiKey_Tab: return "Tab";
    case ImGuiKey_Escape: return "Esc";
    case ImGuiKey_Backspace: return "Backspace";
    case ImGuiKey_Insert: return "Insert";
    case ImGuiKey_Delete: return "Delete";
    case ImGuiKey_Home: return "Home";
    case ImGuiKey_End: return "End";
    case ImGuiKey_PageUp: return "PageUp";
    case ImGuiKey_PageDown: return "PageDown";
    case ImGuiKey_UpArrow: return "Up";
    case ImGuiKey_DownArrow: return "Down";
    case ImGuiKey_LeftArrow: return "Left";
    case ImGuiKey_RightArrow: return "Right";
    case ImGuiKey_PrintScreen: return "PrintScreen";
    case ImGuiKey_Pause: return "Pause";
    case ImGuiKey_ScrollLock: return "ScrollLock";
    default: return 0;
    }
}

static void hotkey_remove(i32 i)
{
    Config &c = g_app.config;
    log_line("options: hotkey %s (%s) removed", c.hotkeys[i].keys.s[0] ? c.hotkeys[i].keys.s : "with no keys",
             c.hotkeys[i].action.s);
    memmove(&c.hotkeys[i], &c.hotkeys[i + 1], (c.hotkey_count - i - 1) * sizeof c.hotkeys[0]);
    c.hotkey_count--;
}

// Controller buttons while a hotkey's keys are being set: the buttons held so far (counted once every button was
// up), set as the keys when they're all let go.
static u32 g_capture_pad;
static bool g_capture_pad_up;
static bool g_capture_unfocused; // the window is without the focus while a hotkey's keys are being set

static void capture_start(i32 i, bool added)
{
    OptionsUi &o = g_app.options;
    o.capture_slot = i + 1;
    o.capture_added = added;
    g_capture_pad = 0;
    g_capture_pad_up = false;
    g_capture_unfocused = false;
    // Our own hotkeys would fire on the keys being pressed (RegisterHotKey takes them before the window does).
    recorder_hotkeys(false);
    // Nothing keeps the keyboard focus, so Enter or Space set the hotkey rather than press a button.
    ImGui::SetWindowFocus(0);
}

static void capture_end(bool cancelled)
{
    OptionsUi &o = g_app.options;
    i32 i = o.capture_slot - 1;
    o.capture_slot = 0;
    if (cancelled && o.capture_added && i < g_app.config.hotkey_count) hotkey_remove(i);
    options_apply(APPLY_HOTKEYS);
}

// The window lost the focus or has it again. Without it the hotkeys work, so a game gone to can be clipped, and the
// wait for keys goes on: a key being set can take the focus itself (Print Screen with the screen capture).
static void capture_focus(bool has)
{
    if (!g_app.options.capture_slot) return;
    g_capture_unfocused = !has;
    g_capture_pad = 0;
    g_capture_pad_up = false;
    recorder_hotkeys(!has);
}

static void capture_set(const char *keys)
{
    Hotkey *h = &g_app.config.hotkeys[g_app.options.capture_slot - 1];
    str_set(h->keys.s, keys);
    log_line("options: hotkey %s does %s", h->keys.s, h->action.s);
    capture_end(false);
}

// While a hotkey's keys are being set: the first key or mouse side or middle button pressed with whatever modifiers
// are held, or controller buttons held together.
static void capture_keys()
{
    OptionsUi &o = g_app.options;
    if (!o.capture_slot) return;
    ImGuiIO &io = ImGui::GetIO();
    bool any_mod = io.KeyCtrl || io.KeyAlt || io.KeySuper || io.KeyShift;
    char mods[32];
    snprintf(mods, sizeof mods, "%s%s%s%s", io.KeyCtrl ? "Ctrl+" : "", io.KeyAlt ? "Alt+" : "",
             io.KeyShift ? "Shift+" : "", io.KeySuper ? "Win+" : "");
    char keys[64];
    HotkeyKeys parsed;
    for (i32 k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; k++) {
        if (!ImGui::IsKeyPressed((ImGuiKey)k, false)) continue;
        const char *name = key_name((ImGuiKey)k);
        if (!name) continue; // modifiers, mouse buttons, keys hotkey_parse doesn't know
        if (k == ImGuiKey_Escape && !any_mod) {
            capture_end(true);
            return;
        }
        snprintf(keys, sizeof keys, "%s%s", mods, name);
        if (!hotkey_parse(keys, &parsed)) continue;
        capture_set(keys);
        return;
    }
    static const char *const MOUSE[] = {"MouseMiddle", "Mouse4", "Mouse5"}; // ImGui's mouse buttons 2, 3 and 4
    for (i32 b = 0; b < 3; b++)
        if (ImGui::IsMouseClicked(2 + b)) {
            snprintf(keys, sizeof keys, "%s%s", mods, MOUSE[b]);
            capture_set(keys);
            return;
        }
    // Controller: buttons already held when this began count only once they've all been let go. They are read whatever
    // has the focus, so a game's own are left alone
    if (g_capture_unfocused) return;
    u32 pad = hotkey_pads_now();
    if (!g_capture_pad_up) {
        g_capture_pad_up = pad == 0;
        return;
    }
    g_capture_pad |= pad;
    if (pad || !g_capture_pad) return;
    hotkey_pad_name(g_capture_pad, keys, sizeof keys);
    capture_set(keys);
}

static void options_hotkeys()
{
    OptionsUi &o = g_app.options;
    Config &c = g_app.config;
    capture_keys();

    f32 fh = ImGui::GetFrameHeight(), rh = dp(46), head_h = dp(30);
    i32 rows = opt_rows_fit(rh, head_h + opt_pager_h() + ImGui::GetFrameHeightWithSpacing() + dp(2));
    // In a search: every hotkey on one page, found by what it does
    bool search = g_search.on;
    i32 page = search ? 0 : o.hotkeys_page;
    if (search) rows = c.hotkey_count;
    auto action_words = [&](const Hotkey &h) {
        i32 choice, act = action_index(h.action.s, &choice);
        return act >= 0 ? ACTION_LABELS[act] : h.action.s;
    };
    bool any = false;
    for (i32 i = 0; search && i < c.hotkey_count; i++) {
        const char *texts[] = {action_words(c.hotkeys[i])};
        any |= opt_search_match(g_search.q, texts, 1);
    }
    f32 add_w = dp(132);
    ImGui::AlignTextToFramePadding();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + dp(4));
    kit_dim("Keys that work anywhere, even in a game. A hotkey can be for one game only");
    kit_align_right(add_w);
    if (kit_button(ICON_ADD "  Add hotkey", KIT_SECONDARY, ImVec2(add_w, 0), c.hotkey_count < COUNT(c.hotkeys) && !o.capture_slot)) {
        Hotkey *h = &c.hotkeys[c.hotkey_count++];
        *h = {};
        str_set(h->action.s, "save 30s");
        o.hotkeys_page = (c.hotkey_count - 1) / rows;
        capture_start(c.hotkey_count - 1, true);
    }
    ImGui::Dummy(ImVec2(0, dp(2)));

    i32 remove = -1;
    opt_card_begin();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 x0 = g_card.a.x + dp(OPT_PAD), x1 = g_card.a.x + g_card.w - dp(OPT_PAD);
    // The columns at their full widths, all narrower together on a narrow window, so a warning still has room
    // before the remove button
    f32 del_x = x1 - fh + dp(6), keys_x = x0 - dp(6);
    f32 widths = dp(210 + 140 + 160 + 208), gaps = dp(12 + 12 + 10 + 14);
    f32 s = fminf(1, fmaxf(0.7f, (del_x - dp(12) - keys_x - gaps - dp(160)) / widths));
    f32 keys_w = floorf(dp(210) * s);
    f32 game_x = keys_x + keys_w + dp(12), game_w = floorf(dp(140) * s);
    f32 act_x = game_x + game_w + dp(12), act_w = floorf(dp(160) * s);
    f32 amt_x = act_x + act_w + dp(10), amt_w = floorf(dp(56) * s);
    f32 unit_x = amt_x + amt_w + dp(6), unit_w = floorf(dp(76) * s);
    f32 set_w = floorf(dp(208) * s); // the SETTING column: a save's length, or another action's choice
    f32 warn_x = amt_x + set_w + dp(14);
    f32 pad = ImGui::GetStyle().FramePadding.x;

    opt_find_force(any);
    opt_row_begin(0, 0, 0, head_h);
    opt_caption(x0, "KEYS");
    opt_caption(game_x + pad, "GAME");
    opt_caption(act_x + pad, "ACTION");
    opt_caption(amt_x + pad, "SETTING");
    opt_row_end();
    for (i32 r = 0; r < rows; r++) {
        i32 i = page * rows + r;
        if (i < c.hotkey_count) opt_find(action_words(c.hotkeys[i]));
        opt_row_begin(0, 0, 0, rh, i < c.hotkey_count);
        if (i >= c.hotkey_count) {
            if (c.hotkey_count == 0 && r == 0) opt_empty_row("No hotkeys");
            opt_row_end();
            continue;
        }
        Hotkey *h = &c.hotkeys[i];
        ImGui::PushID(i);
        bool hot = opt_row_hover();
        f32 cy = opt_row_frame_y();
        bool capturing = o.capture_slot == i + 1;

        // The keys: caps in a fixed slot; click to press new ones ("Press keys..." in the same slot)
        ImGui::SetCursorScreenPos(ImVec2(keys_x, cy));
        ImGui::BeginDisabled(o.capture_slot && !capturing);
        if (ImGui::InvisibleButton("##keys", ImVec2(keys_w, fh))) {
            if (capturing) capture_end(true);
            else capture_start(i, false);
        }
        bool slot_hot = ImGui::IsItemHovered();
        f32 cap_h = dp(26), cap_y = cy + floorf((fh - cap_h) / 2);
        if (capturing) {
            dl->AddRectFilled(ImVec2(keys_x, cy), ImVec2(keys_x + keys_w, cy + fh), col32(COL_ACCENT_SOFT), ImGui::GetStyle().FrameRounding);
            opt_text_at(dl, g_font_bold, ImVec2(x0, floorf(cy + (fh - g_font_bold->FontSize) / 2)), 0xff8a92,
                        "Press keys...", keys_x + keys_w);
        } else {
            if (slot_hot) dl->AddRectFilled(ImVec2(keys_x, cy), ImVec2(keys_x + keys_w, cy + fh), col32(COL_PANEL2), ImGui::GetStyle().FrameRounding);
            if (h->keys.s[0]) opt_keycaps(dl, ImVec2(x0, cap_y), cap_h, h->keys.s, keys_x + keys_w - dp(6));
            else opt_text_at(dl, g_font, ImVec2(x0, floorf(cy + (fh - g_font->FontSize) / 2)), COL_DIM, "Set keys", keys_x + keys_w);
        }
        ImGui::EndDisabled();

        // The game it's for: every game, or one, where it wins over an every-game hotkey on the same keys
        ImGui::SetCursorScreenPos(ImVec2(game_x, cy));
        char game_name[64] = "All games";
        if (h->game.s[0]) audio_display_name(c, h->game.s, game_name, sizeof game_name);
        if (opt_combo_begin("##game", game_name, game_w, dp(250), h->game.s[0] ? COL_TEXT : COL_DIM,
                            h->game.s[0] ? game_name : "", ICON_GAME)) {
            if (opt_combo_item("All games", 0, !h->game.s[0], false, "", ICON_GAME)) {
                h->game = {};
                log_line("options: hotkey %s is for every game", h->keys.s);
                options_apply(APPLY_HOTKEYS);
            }
            for (i32 k = 0; k < c.app_count; k++) {
                const AppInfo &a = c.apps[k];
                if (app_category(c, a) != CAT_GAME) continue;
                char name[64];
                audio_display_name(c, a.exe.s, name, sizeof name);
                ImGui::PushID(k);
                if (opt_combo_item(name, 0, !strcmp(h->game.s, a.exe.s), false, name)) {
                    h->game = a.exe;
                    log_named("options: hotkey %s is for %s only", h->keys.s, a.exe.s);
                    options_apply(APPLY_HOTKEYS);
                }
                ImGui::PopID();
            }
            opt_combo_end();
        }

        ImGui::SetCursorScreenPos(ImVec2(act_x, cy));
        i32 choice, act = action_index(h->action.s, &choice);
        if (opt_combo("##action", ACTION_LABELS, 0, COUNT(ACTION_LABELS), &act, act_w, 0, act < 0 ? h->action.s : 0)) {
            str_set(h->action.s, act == ACT_SAVE ? "save 30s" : ACTION_CHOICES[act].list[0].command);
            choice = 0;
            log_line("options: hotkey %s does %s", h->keys.s, h->action.s);
            options_apply(APPLY_HOTKEYS);
        }

        // Any other action's choice, where a save's length is; a Custom marker's colour and note after it
        f32 choice_w = set_w, row_warn_x = warn_x;
        if (act > ACT_SAVE) {
            const ActionChoices &cs = ACTION_CHOICES[act];
            const char *labels[8], *notes[8];
            static_assert(COUNT(OPEN_CHOICES) <= COUNT(labels) && COUNT(MARK_CHOICES) <= COUNT(labels) &&
                              COUNT(RECORDING_CHOICES) <= COUNT(labels), "room for each action's choices");
            for (i32 k = 0; k < cs.count; k++) labels[k] = cs.list[k].label, notes[k] = cs.list[k].note;
            ImGui::SetCursorScreenPos(ImVec2(amt_x, cy));
            bool picked = opt_combo("##choice", labels, notes, cs.count, &choice, choice_w, 0, 0, COL_TEXT, false, true);
            kit_tip(cs.list[choice].note);
            if (picked) {
                str_set(h->action.s, cs.list[choice].command);
                log_line("options: hotkey %s does %s", h->keys.s, act == ACT_MARK ? "a marker" : h->action.s);
                options_apply(APPLY_HOTKEYS);
            }
            if (act == ACT_MARK && choice == MARK_CUSTOM) {
                u8 colour;
                char note[256];
                mark_custom_read(h->action.s, &colour, note);
                f32 dots_x = amt_x + choice_w + dp(14), note_x = dots_x + opt_colour_dots_w() + dp(14);
                f32 note_w = fminf(dp(160), del_x - dp(12) - note_x);
                bool changed = opt_colour_dots("##colour", ImVec2(dots_x, cy), &colour);
                char typed[256];
                ImGui::SetCursorScreenPos(ImVec2(note_x, cy));
                if (note_w > dp(40) && opt_text("##note", note, note_w, 0, "Note", typed, sizeof typed)) {
                    str_set(note, trim(typed));
                    changed = true;
                }
                if (changed) {
                    mark_custom_set(&h->action, colour, note);
                    log_line("options: hotkey %s makes a %s marker%s", h->keys.s, MARKER_COLOURS[colour].name,
                             note[0] ? " with a note" : "");
                    options_apply(APPLY_HOTKEYS);
                }
                row_warn_x = note_x + note_w + dp(14);
            }
        }

        f64 amount = 30;
        i32 unit = 0;
        bool save = act == ACT_SAVE;
        if (save) save_length(h->action.s, &amount, &unit);
        // A save's length, in the SETTING column where the other actions have their choice
        if (save) {
            ImGui::SetCursorScreenPos(ImVec2(amt_x, cy));
            if (opt_number("##amount", &amount, 0.1, 100000, amt_w)) {
                set_save_action(&h->action, amount, unit);
                log_line("options: hotkey %s does %s", h->keys.s, h->action.s);
                options_apply(APPLY_HOTKEYS);
            }
            ImGui::SetCursorScreenPos(ImVec2(unit_x, cy));
            if (opt_combo("##unit", LENGTH_UNITS, 0, COUNT(LENGTH_UNITS), &unit, unit_w)) {
                set_save_action(&h->action, amount, unit);
                log_line("options: hotkey %s does %s", h->keys.s, h->action.s);
                options_apply(APPLY_HOTKEYS);
            }
        }

        HotkeyKeys parsed;
        bool same = false;
        for (i32 k = 0; k < c.hotkey_count; k++)
            same |= k != i && h->keys.s[0] && !_stricmp(c.hotkeys[k].keys.s, h->keys.s) &&
                    !strcmp(c.hotkeys[k].game.s, h->game.s); // one game's own keys may match an every-game one
        bool known = hotkey_parse(h->keys.s, &parsed);
        const char *warn = !capturing && !known ? "Not a key combination"
                           : same ? "Same keys as another hotkey"
                           : !capturing && hotkey_refused(parsed) ? "Used by another program" : 0;
        if (warn) opt_text_at(dl, g_font, ImVec2(row_warn_x, opt_row_text_y(g_font)), COL_WARN, warn, del_x - dp(8));

        ImGui::SetCursorScreenPos(ImVec2(del_x, cy));
        kit_next_tip("Remove");
        if (kit_icon_button(ICON_DELETE, "##remove", hot ? KIT_GHOST : KIT_QUIET, !o.capture_slot)) remove = i;
        ImGui::PopID();
        opt_row_end();
    }
    opt_card_end(10);
    if (remove >= 0) {
        hotkey_remove(remove);
        options_apply(APPLY_HOTKEYS);
    }
    char left[96];
    if (is_test_copy()) snprintf(left, sizeof left, "Test copy: the real " APP_NAME " keeps the hotkeys");
    else snprintf(left, sizeof left, "%d hotkey%s", c.hotkey_count, c.hotkey_count == 1 ? "" : "s");
    if (!search) opt_pager("hotkeys", &o.hotkeys_page, c.hotkey_count, rows, left);
}

// ---------------------------------------------------------------------------------------------------------------
// Recording: what's captured, how it's encoded, and how much the buffer keeps.

static const char *VENDOR_LABELS[VENDOR_COUNT] = {"NVIDIA NVENC", "AMD AMF", "Intel Quick Sync", "CPU"};

// The vendor recording now, or the one that would record with these settings; -1 = not known yet.
static i32 options_vendor()
{
    const Recorder &r = g_app.recorder;
    if (r.recording) return r.vendor;
    i32 forced = vendor_parse(g_app.config.encoder.s);
    if (forced >= 0) return forced;
    if (!r.encoders_known) return -1;
    u8 works = r.encoders_ok[codec_index(g_app.config.codec.s)];
    for (i32 v = 0; v < VENDOR_COUNT; v++)
        if (works & (1 << v)) return v;
    return -1;
}

static void monitor_label(i32 i, char *out, i32 cap)
{
    snprintf(out, cap, "%d. %s", i + 1, g_app.options.monitors[i].name);
}

static void monitor_note(i32 i, char *out, i32 cap)
{
    const MonitorInfo &m = g_app.options.monitors[i];
    snprintf(out, cap, "%dx%d, %d Hz%s", m.width, m.height, m.hz, m.primary ? ", main" : "");
}

// The mics plugged in, listed again every 2 s, and which one is Windows' default.
struct MicLive { InputDevice dev[16]; i32 count; char default_id[128]; u64 listed; };
static MicLive g_mic_live;

static void mic_live_refresh()
{
    MicLive &m = g_mic_live;
    if (m.listed && GetTickCount64() - m.listed < 2000) return;
    m.count = audio_list_inputs(m.dev, COUNT(m.dev), m.default_id, sizeof m.default_id);
    m.listed = GetTickCount64();
}

static const InputDevice *mic_live_find(const char *id)
{
    for (i32 i = 0; i < g_mic_live.count; i++)
        if (!_stricmp(g_mic_live.dev[i].id, id)) return &g_mic_live.dev[i];
    return 0;
}

// The Sound panel: which mic it's for. input = the added mic's index, -1 = the default input.
struct MicPanel { char id[128]; char name[96]; i32 input; bool open; };
static MicPanel g_mic_panel;

// Where a frequency and a level sit in the curve's box: 20 Hz to 20 kHz across, +-15 dB up and down.
struct MicCurveBox { ImVec2 a, z; };
static f32 mic_curve_x(const MicCurveBox &b, f32 hz)
{
    return b.a.x + (b.z.x - b.a.x) * (log10f(hz) - log10f(20)) / (log10f(20000) - log10f(20));
}
static f32 mic_curve_y(const MicCurveBox &b, f32 db) { return (b.a.y + b.z.y) / 2 - db / 15 * (b.z.y - b.a.y) / 2; }

// The EQ: its curve, and a handle on each band to drag up or down (a double-click sets it back to 0). Returns
// whether a band changed; *done when a handle is let go.
static bool mic_eq_draw(MicSound *s, f32 w, f32 h, bool *done)
{
    *done = false;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    MicCurveBox b = {ImGui::GetCursorScreenPos(), {}};
    b.z = ImVec2(b.a.x + w, b.a.y + h);
    dl->AddRectFilled(b.a, b.z, col32(COL_BG), dp(8));
    static const f32 grid_hz[] = {100, 1000, 10000};
    for (f32 hz : grid_hz) dl->AddLine(ImVec2(mic_curve_x(b, hz), b.a.y), ImVec2(mic_curve_x(b, hz), b.z.y), col32(COL_LINE));
    static const f32 grid_db[] = {-12, -6, 6, 12};
    for (f32 db : grid_db)
        dl->AddLine(ImVec2(b.a.x, mic_curve_y(b, db)), ImVec2(b.z.x, mic_curve_y(b, db)), col32(COL_LINE, 0.5f));
    dl->AddLine(ImVec2(b.a.x, mic_curve_y(b, 0)), ImVec2(b.z.x, mic_curve_y(b, 0)), col32(COL_FAINT));

    MicSound eq = *s;
    eq.gain_db = 0;
    ImVec2 pts[160];
    for (i32 i = 0; i < COUNT(pts); i++) {
        f32 x = b.a.x + w * i / (COUNT(pts) - 1);
        f32 hz = powf(10, log10f(20) + (log10f(20000) - log10f(20)) * i / (COUNT(pts) - 1));
        f32 db = fmaxf(-15, fminf(15, mic_curve_db(eq, hz)));
        pts[i] = ImVec2(x, mic_curve_y(b, db));
    }
    dl->PushClipRect(b.a, b.z, true);
    dl->AddPolyline(pts, COUNT(pts), col32(COL_ACCENT), 0, dp(2));
    dl->PopClipRect();

    static const char *const band_names[MIC_BANDS] = {"100", "300", "1k", "3k", "8k"};
    bool changed = false;
    f32 r = dp(7), hit = dp(22);
    for (i32 k = 0; k < MIC_BANDS; k++) {
        ImVec2 c(mic_curve_x(b, MIC_BAND_HZ[k]), mic_curve_y(b, s->bands[k]));
        ImGui::SetCursorScreenPos(ImVec2(c.x - hit / 2, c.y - hit / 2));
        ImGui::PushID(k);
        ImGui::InvisibleButton("##band", ImVec2(hit, hit));
        ImGui::PopID();
        bool held = ImGui::IsItemActive(), hot = held || ImGui::IsItemHovered();
        if (held && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0)) {
            f32 my = ImGui::GetIO().MousePos.y, mid = (b.a.y + b.z.y) / 2;
            f32 db = -(my - mid) / ((b.z.y - b.a.y) / 2) * 15;
            db = roundf(fmaxf(-MIC_DB_MAX, fminf(MIC_DB_MAX, db)) * 2) / 2;
            if (db != s->bands[k]) s->bands[k] = db, changed = true;
        }
        if (hot && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && s->bands[k] != 0) {
            s->bands[k] = 0;
            changed = *done = true;
        }
        if (ImGui::IsItemDeactivated()) *done = true;
        c.y = mic_curve_y(b, s->bands[k]);
        dl->AddCircleFilled(c, hot ? r + dp(2) : r, col32(hot ? COL_WHITE : COL_ACCENT));
        dl->AddCircle(c, hot ? r + dp(2) : r, col32(COL_WHITE), 0, dp(1.5f));
        if (hot) {
            char v[16];
            snprintf(v, sizeof v, "%+.1f dB", s->bands[k]);
            f32 tw = text_w(g_font_small, v), ty = s->bands[k] > 6 ? c.y + r + dp(6) : c.y - r - dp(6) - g_font_small->FontSize;
            opt_text_at(dl, g_font_small, ImVec2(floorf(c.x - tw / 2), floorf(ty)), COL_TEXT, v, c.x + tw);
        }
        f32 nw = text_w(g_font_small, band_names[k]);
        opt_text_at(dl, g_font_small, ImVec2(floorf(c.x - nw / 2), b.z.y + dp(6)), COL_DIM, band_names[k], c.x + nw);
    }
    ImGui::SetCursorScreenPos(ImVec2(b.a.x, b.z.y + dp(6) + g_font_small->FontSize + dp(4)));
    ImGui::Dummy(ImVec2(w, 1));
    return changed;
}

// A mic's Sound: presets, the EQ, gain, Clean and the compressor, and mono or stereo for an added mic. Kept per
// device: the default input's is its device's, whichever device that is.
static void mic_sound_popup()
{
    Config &c = g_app.config;
    MicPanel &p = g_mic_panel;
    if (p.open) {
        ImGui::OpenPopup("mic sound");
        p.open = false;
    }
    ImGui::SetNextWindowSize(ImVec2(kit_px(600), 0));
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!kit_modal_begin("mic sound", 18)) {
        if (g_mic_test.state != MT_IDLE) mic_test_end();
        return;
    }
    InputDevice *in = p.input >= 0 && p.input < c.input_count && !_stricmp(c.inputs[p.input].id, p.id) ? &c.inputs[p.input] : 0;
    if (p.input >= 0 && !in) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    kit_heading(p.name);
    MicSound s = mic_sound_get(c.mic_sounds, c.mic_sound_count, p.id);
    bool changed = false, done = false;

    i32 preset = mic_preset_of(s);
    for (i32 i = 0; i <= (i32)COUNT(MIC_PRESETS); i++) {
        bool custom = i == (i32)COUNT(MIC_PRESETS);
        char id[48];
        snprintf(id, sizeof id, "%s##preset%d", custom ? "Custom" : MIC_PRESETS[i].name, i);
        if (i) ImGui::SameLine();
        if (kit_chip(id, custom ? preset < 0 : preset == i) && !custom && preset != i) {
            memcpy(s.bands, MIC_PRESETS[i].bands, sizeof s.bands);
            changed = done = true;
        }
    }

    f32 w = ImGui::GetContentRegionAvail().x;
    bool eq_done;
    changed |= mic_eq_draw(&s, w, dp(180), &eq_done);
    done |= eq_done;

    // Steady: the name, its switch
    {
        ImVec2 a = ImGui::GetCursorScreenPos();
        f32 fh = ImGui::GetFrameHeight();
        const char *name = "Keep my mic at a steady volume";
        f32 ty = floorf(a.y + (fh - g_font->FontSize) / 2);
        opt_text_at(ImGui::GetWindowDrawList(), g_font, ImVec2(a.x, ty), COL_TEXT, name, a.x + w);
        f32 nw = g_font->CalcTextSizeA(g_font->FontSize, FLT_MAX, 0, name).x;
        ImGui::SetCursorScreenPos(ImVec2(a.x + nw + dp(16), a.y));
        if (kit_toggle("##steady", &s.steady)) changed = done = true;
        ImGui::SetCursorScreenPos(ImVec2(a.x, a.y + fh + dp(10)));
    }

    // Gain: the name, a slider across the rest, the value
    {
        ImVec2 a = ImGui::GetCursorScreenPos();
        f32 lw = dp(80), vw = dp(70), sh = dp(24);
        opt_text_at(ImGui::GetWindowDrawList(), g_font, ImVec2(a.x, floorf(a.y + (sh - g_font->FontSize) / 2)), COL_TEXT, "Gain", a.x + lw);
        ImGui::SetCursorScreenPos(ImVec2(a.x + lw, a.y));
        f32 g = s.gain_db;
        if (kit_slider("##gain", &g, -MIC_DB_MAX, MIC_DB_MAX, w - lw - vw, sh, 0)) {
            s.gain_db = roundf(g * 2) / 2;
            changed = true;
        }
        if (ImGui::IsItemDeactivated()) done = true;
        char v[16];
        snprintf(v, sizeof v, "%+.1f dB", s.gain_db);
        opt_text_right(ImGui::GetWindowDrawList(), g_font, a.x + w, floorf(a.y + (sh - g_font->FontSize) / 2), COL_DIM, v, a.x + w - vw);
        ImGui::SetCursorScreenPos(ImVec2(a.x, a.y + sh + dp(10)));
    }

    // The switches, on one line
    {
        auto named = [&](const char *name, f32 at) {
            ImVec2 a = ImGui::GetCursorScreenPos();
            f32 fh = ImGui::GetFrameHeight();
            opt_text_at(ImGui::GetWindowDrawList(), g_font, ImVec2(a.x, floorf(a.y + (fh - g_font->FontSize) / 2)), COL_TEXT, name, a.x + at);
            ImGui::SetCursorScreenPos(ImVec2(a.x + at, a.y));
        };
        ImVec2 row = ImGui::GetCursorScreenPos();
        named("Clean", dp(80));
        if (kit_toggle("##clean", &s.clean)) changed = done = true;
        ImGui::SetCursorScreenPos(ImVec2(row.x + dp(180), row.y));
        named("Compress", dp(90));
        if (kit_toggle("##comp", &s.comp)) changed = done = true;
        if (in) {
            static const char *const chans[] = {"Mono", "Stereo"};
            i32 sel = in->stereo ? 1 : 0;
            ImGui::SetCursorScreenPos(ImVec2(row.x + w - dp(180), row.y));
            if (kit_segmented("##chans", chans, 2, &sel, dp(90))) {
                in->stereo = sel == 1;
                log_named("options: mic %s %s", in->name, chans[sel]);
                options_apply(APPLY_AUDIO);
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(row.x, row.y + ImGui::GetFrameHeight() + dp(16)));
    }

    // Test: a few seconds from the mic, then Before and After. The bar fills as it records, its brightness the level.
    {
        MicTest &t = g_mic_test;
        if (t.autoplay) {
            mic_test_play(t.autoplay == 1 ? 0 : 1, 1);
            t.autoplay = 0;
        }
        LONG st = t.state;
        ImVec2 a = ImGui::GetCursorScreenPos();
        f32 tw = dp(110), cw = dp(96), fh2 = ImGui::GetFrameHeight();
        bool busy = st == MT_RECORDING || st == MT_RENDERING;
        if (kit_button(ICON_MIC "  Test", KIT_SECONDARY, ImVec2(tw, 0), !busy)) {
            mic_test_start(p.id, s, is_test_copy(), cache_path(CACHE_SHARES));
        }
        ImDrawList *dl = ImGui::GetWindowDrawList();
        f32 bx = a.x + tw + dp(12), bw = w - tw - dp(12) - 2 * cw - dp(20), bh = dp(8), by = floorf(a.y + (fh2 - bh) / 2);
        dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bw, by + bh), col32(COL_BG), bh / 2);
        if (st == MT_RECORDING) {
            f32 lv = fminf(1, t.level * 2);
            dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bw * t.progress, by + bh), col32(COL_ACCENT, 0.45f + 0.55f * lv), bh / 2);
        } else if (st == MT_RENDERING || st == MT_READY) {
            dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bw, by + bh), col32(COL_ACCENT, st == MT_READY ? 0.35f : 0.2f), bh / 2);
        } else if (st == MT_FAILED) {
            dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bw, by + bh), col32(COL_WARN, 0.6f), bh / 2);
        }
        static const char *const ab[] = {"Before##mt", "After##mt"};
        for (i32 k = 0; k < 2; k++) {
            ImGui::SetCursorScreenPos(ImVec2(a.x + w - (2 - k) * cw - (1 - k) * dp(8), a.y));
            if (kit_chip(ab[k], t.playing == k, 0, cw) && st == MT_READY) {
                if (t.playing == k) mic_test_play_stop();
                else mic_test_play(k, k);
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(a.x, a.y + fh2 + dp(16)));
    }

    if (kit_button("Reset", KIT_GHOST)) {
        char id[128];
        str_set(id, s.id);
        s = mic_sound_default(id);
        changed = done = true;
    }
    ImGui::SameLine();
    kit_align_right(dp(100));
    if (kit_button("Done", KIT_PRIMARY, ImVec2(dp(100), 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();

    if (changed) {
        MicSound *e = mic_sound_edit(c.mic_sounds, &c.mic_sound_count, COUNT(c.mic_sounds), p.id);
        if (e) *e = s;
    }
    if (done) {
        log_named("options: mic sound %s", p.name);
        options_apply(0);
        mic_test_resound(s);
    }
    ImGui::EndPopup();
}

static void mic_panel_open(const char *id, const char *name, i32 input)
{
    MicPanel &p = g_mic_panel;
    mic_test_end();
    str_set(p.id, id);
    str_set(p.name, name);
    p.input = input;
    p.open = true;
}

// MICROPHONES: Windows' default input, the mics added (each on a track of its own while it's on, and listed while
// it's off or unplugged), then Add mic, which lists the ones plugged in that aren't added. Each has its Sound.
static void opt_mics(Config &c)
{
    mic_live_refresh();
    const MicLive &m = g_mic_live;
    f32 fh = ImGui::GetFrameHeight(), gap = dp(10), cw = 2 * fh + dp(36) + 2 * gap;
    // The controls from the right: remove, the switch, Sound
    auto controls = [&](const char *id, const char *name, i32 input, bool *on, bool sound_ok) -> i32 {
        f32 x = g_row.x1 - cw, y = opt_row_frame_y();
        i32 what = 0;
        ImGui::SetCursorScreenPos(ImVec2(x, y));
        kit_next_tip("Sound");
        if (kit_icon_button(ICON_SLIDERS, "##sound", KIT_GHOST, sound_ok)) mic_panel_open(id, name, input);
        ImGui::SetCursorScreenPos(ImVec2(x + fh + gap, y));
        if (kit_toggle("##on", on)) what = 1;
        if (input >= 0) {
            ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - fh, y));
            kit_next_tip("Remove");
            if (kit_icon_button(ICON_CLOSE, "##remove")) what = 2;
        }
        return what;
    };

    const InputDevice *def = m.default_id[0] ? mic_live_find(m.default_id) : 0;
    opt_row_begin("Default input", def ? def->name : "No mic plugged in", cw);
    ImGui::PushID("default");
    if (controls(m.default_id, def ? def->name : "", -1, &c.mic, def != 0) == 1) {
        log_line("options: mic %s", c.mic ? "on" : "off");
        options_apply(APPLY_AUDIO);
    }
    ImGui::PopID();
    opt_row_end();

    for (i32 i = 0; i < c.input_count; i++) {
        InputDevice &d = c.inputs[i];
        bool plugged = mic_live_find(d.id) != 0;
        opt_row_begin(d.name, plugged ? 0 : "Not plugged in", cw);
        ImGui::PushID(i);
        i32 what = controls(d.id, d.name, i, &d.on, true);
        ImGui::PopID();
        opt_row_end();
        if (what == 1) {
            log_named("options: mic %s %s", d.name, d.on ? "on" : "off");
            options_apply(APPLY_AUDIO);
        } else if (what == 2) {
            log_named("options: mic %s removed", d.name);
            if (!_stricmp(d.id, c.primary_mic)) c.primary_mic[0] = 0;
            memmove(&c.inputs[i], &c.inputs[i + 1], (c.input_count - i - 1) * sizeof c.inputs[0]);
            c.input_count--;
            i--;
            options_apply(APPLY_AUDIO);
        }
    }

    // The main mic, the only one in a save's Mix: the default input or an added one
    {
        const char *items[1 + COUNT(c.inputs)];
        i32 n = 0, at = 0;
        items[n++] = "Default input";
        for (i32 i = 0; i < c.input_count; i++) {
            if (!_stricmp(c.inputs[i].id, c.primary_mic)) at = n;
            items[n++] = c.inputs[i].name;
        }
        if (opt_row_combo("Main mic", "The one in the Mix; the others get tracks of their own", "##mainmic", items, 0,
                          n, &at, dp(220))) {
            str_set(c.primary_mic, at > 0 ? c.inputs[at - 1].id : "");
            log_named("options: main mic %s", items[at]);
            options_apply(0);
        }
    }

    // Add mic
    f32 aw = dp(220);
    opt_row_begin(0, 0, g_card.w - 2 * dp(OPT_PAD));
    ImGui::SetCursorScreenPos(ImVec2(g_row.x0, opt_row_frame_y()));
    const char *names[16], *notes[16];
    i32 idx[16], n = 0;
    for (i32 i = 0; i < m.count && n < COUNT(names); i++) {
        if (config_input(c.inputs, c.input_count, m.dev[i].id)) continue;
        names[n] = m.dev[i].name;
        notes[n] = !_stricmp(m.dev[i].id, m.default_id) ? "default" : 0;
        idx[n++] = i;
    }
    static const char *const none[] = {"No other mics"};
    f32 pw = n ? opt_combo_popup_w(names, notes, n) : opt_combo_popup_w(none, 0, 1);
    if (opt_combo_begin("##addmic", ICON_ADD "  Add mic", aw, pw, COL_DIM)) {
        for (i32 k = 0; k < n; k++)
            if (opt_combo_item(names[k], notes[k], false) && c.input_count < COUNT(c.inputs)) {
                InputDevice d = m.dev[idx[k]];
                d.on = true, d.stereo = false;
                c.inputs[c.input_count++] = d;
                log_named("options: mic %s added", d.name);
                options_apply(APPLY_AUDIO);
            }
        if (!n) opt_combo_item(none[0], 0, false, true);
        opt_combo_end();
    }
    opt_row_end();
}

// Monitor, resolution and frame rate: Options > Recording and the first-run setup.
// What quality_check says of the settings now. The buffer's disk is asked again only when its drive changes.
static const QualityWarn &opt_quality()
{
    static QualityWarn w;
    static wchar_t drive;
    static bool hdd;
    const Config &c = g_app.config;
    const OptionsUi &o = g_app.options;
    if (drive != c.buffer_dir.s[0]) {
        drive = c.buffer_dir.s[0];
        hdd = quality_drive_hdd(c.buffer_dir.s);
    }
    QualityHw hw = {};
    if (c.output_idx >= 0 && c.output_idx < o.monitor_count) {
        hw.mon_h = o.monitors[c.output_idx].height;
        hw.mon_hz = o.monitors[c.output_idx].hz;
    }
    hw.threads = (i32)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    hw.vendor = options_vendor();
    hw.hdd = hdd;
    hw.lost_pct = quality_lost();
    quality_check(c, hw, &w);
    return w;
}

static void opt_rows_video(f32 wide)
{
    OptionsUi &o = g_app.options;
    Config &c = g_app.config;
    const QualityWarn &q = opt_quality();
    char preview[160], note[64];
    snprintf(preview, sizeof preview, "%d. not connected", c.output_idx + 1);
    if (c.output_idx >= 0 && c.output_idx < o.monitor_count) {
        monitor_label(c.output_idx, preview, sizeof preview);
        monitor_note(c.output_idx, note, sizeof note);
        size_t n = strlen(preview);
        snprintf(preview + n, sizeof preview - n, " - %s", note);
    }
    opt_row_begin("Monitor", 0, wide);
    f32 popup_w = 0;
    for (i32 i = 0; i < o.monitor_count; i++) {
        char label[96];
        monitor_label(i, label, sizeof label);
        monitor_note(i, note, sizeof note);
        popup_w = fmaxf(popup_w, text_w(g_font_bold, label) + dp(32) + text_w(g_font, note) + dp(32));
    }
    if (opt_combo_begin("##monitor", preview, wide, popup_w)) {
        if (ImGui::IsWindowAppearing()) options_list_monitors(); // monitors come and go
        for (i32 i = 0; i < o.monitor_count; i++) {
            char label[96];
            monitor_label(i, label, sizeof label);
            monitor_note(i, note, sizeof note);
            if (opt_combo_item(label, note, i == c.output_idx) && i != c.output_idx) {
                c.output_idx = i;
                log_line("options: monitor %s, %s", label, note);
                options_apply(APPLY_RECORDER);
            }
        }
        opt_combo_end();
    }
    opt_row_end();
    {
        const char *items[1 + COUNT(RES_HEIGHTS)], *notes[1 + COUNT(RES_HEIGHTS)];
        char buf[COUNT(RES_HEIGHTS)][48];
        res_items(items, notes, buf, 0);
        i32 sel = res_index(c.height);
        opt_warn(q.why[Q_RES]);
        const char *fitted = g_app.recorder.fitted.s;
        char about[96] = "Never above the monitor's";
        if (fitted[0]) snprintf(about, sizeof about, "The most this encoder takes is recorded: %s", fitted);
        if (opt_row_combo("Resolution", about, "##res", items, notes, COUNT(items), &sel, wide)) {
            c.height = sel ? RES_HEIGHTS[sel - 1] : 0;
            log_line("options: resolution %d (0 = native)", c.height);
            options_apply(APPLY_RECORDER);
        }
    }
    opt_warn(q.why[Q_FPS]);
    if (opt_row_i32("Frame rate", "Never above the monitor's refresh rate", "##fps", &c.fps, 1, 240, "fps")) {
        log_line("options: %d fps", c.fps);
        options_apply(APPLY_RECORDER);
    }
}

// How much the buffer keeps, by length or by size: Options > Recording and the first-run setup. The other is
// shown as an estimate at the game bitrate (the highest a game records at, if one has its own).
static void opt_rows_buffer()
{
    Config &c = g_app.config;
    static const char *limits[] = {"Length", "Size"};
    i32 by = c.buffer_by_size ? 1 : 0;
    opt_row_begin("Limit the buffer by", 0, 2 * dp(98) + kit_px(6));
    if (kit_segmented("##by", limits, 2, &by, dp(98))) {
        c.buffer_by_size = by == 1;
        c.buffer_size_own = true;
        log_line("options: buffer limited by %s", c.buffer_by_size ? "size" : "length");
        options_apply(APPLY_RECORDER);
    }
    opt_row_end();
    f32 rate = c.bitrate_mbps;
    for (i32 i = 0; i < c.app_count; i++)
        if (c.apps[i].category == CAT_GAME) rate = fmaxf(rate, c.apps[i].rec.bitrate_mbps);
    f64 bytes_per_hour = 3600.0 * rate / 8.0 * 1e6;
    char est[32], line[128];
    if (!c.buffer_by_size) {
        bytes_text((i64)(c.buffer_hours * bytes_per_hour), est, sizeof est);
        if (rate > c.bitrate_mbps) snprintf(line, sizeof line, "Up to about %s, at a game's own %g Mbps", est, rate);
        else snprintf(line, sizeof line, "Up to about %s at %g Mbps", est, rate);
        if (opt_row_f32("Keep the last", line, "##hours", &c.buffer_hours, 0.1, 24 * 14, "hours")) {
            log_line("options: buffer keeps %g h", c.buffer_hours);
            c.buffer_size_own = true;
            options_apply(APPLY_RECORDER);
        }
    } else {
        f64 h = c.buffer_gb * 1e9 / bytes_per_hour;
        snprintf(line, sizeof line, "At least %.0f h %02.0f min at %s%g Mbps", floor(h), fmod(h * 60, 60),
                 rate > c.bitrate_mbps ? "a game's own " : "", rate);
        if (opt_row_f32("Keep up to", line, "##gb", &c.buffer_gb, 1, 100000, "GB")) {
            log_line("options: buffer keeps %g GB", c.buffer_gb);
            c.buffer_size_own = true;
            options_apply(APPLY_RECORDER);
        }
    }
}

static bool g_opt_show_audio; // "show audio": Recording scrolled to its Audio
static bool g_opt_top;     // "show <tab>": the page opens scrolled to its top, once
static bool g_opt_show_r2; // "show cloudflare": Integrations scrolled to Cloudflare's Advanced rows, open
// Clip audio's controls: what the Mix takes, a chip per kind of track; the mics in it with their sound or as
// recorded; the tracks the file keeps. Each returns true on a change.
static const char *const CLIP_MIX_CHIPS[] = {"Games", "Chat", "Other apps", "Mic", "Extra mics"}; // MixPart order
static const char *const CLIP_MIC_LABELS[] = {"With effects", "Raw"};
static const char *const CLIP_TRACK_LABELS[] = {"Main + every track", "Main track only"};

static bool clip_mix_chips(const char *id, ClipAudio *a)
{
    i32 hit = kit_chip_row(id, CLIP_MIX_CHIPS, COUNT(CLIP_MIX_CHIPS), a->mix);
    if (hit < 0) return false;
    a->mix ^= (u8)(1 << hit);
    return true;
}

static f32 clip_seg_w(const char *const *labels, i32 n)
{
    f32 w = 0;
    for (i32 i = 0; i < n; i++) w = fmaxf(w, ImGui::CalcTextSize(labels[i]).x + 2 * ImGui::GetStyle().FramePadding.x);
    return n * w + 2 * kit_px(3);
}

static bool clip_mic_seg(const char *id, ClipAudio *a)
{
    i32 sel = a->mic_raw ? 1 : 0;
    if (!kit_segmented(id, CLIP_MIC_LABELS, 2, &sel)) return false;
    a->mic_raw = sel == 1;
    return true;
}

static bool clip_tracks_seg(const char *id, ClipAudio *a)
{
    i32 sel = a->main_only ? 1 : 0;
    if (!kit_segmented(id, CLIP_TRACK_LABELS, 2, &sel)) return false;
    a->main_only = sel == 1;
    return true;
}

// The choice in a few words, for the log when it changes: "Games, Chat, Other apps, Mic".
static void clip_audio_text(const ClipAudio &a, char *out, i32 cap)
{
    i32 len = 0;
    out[0] = 0;
    for (i32 i = 0; i < COUNT(CLIP_MIX_CHIPS); i++)
        if (a.mix & (1 << i)) len += snprintf(out + len, cap - len, "%s%s", len ? ", " : "", CLIP_MIX_CHIPS[i]);
    if (!len) len = snprintf(out, cap, "Silent main track");
    if (a.mic_raw && (a.mix & (MIX_MIC | MIX_EXTRA_MICS)) && len < cap) len += snprintf(out + len, cap - len, ", raw mic");
    if (a.main_only && len < cap) snprintf(out + len, cap - len, ", main track only");
}

static void options_clip_audio(Config &c)
{
    ClipAudio was = c.clip_audio;
    opt_row_begin("In the main track", 0, kit_chip_row_w(CLIP_MIX_CHIPS, COUNT(CLIP_MIX_CHIPS)));
    bool changed = clip_mix_chips("##clipmix", &c.clip_audio);
    opt_row_end();
    opt_row_begin("Mic in the main track", 0, clip_seg_w(CLIP_MIC_LABELS, 2));
    changed |= clip_mic_seg("##clipmic", &c.clip_audio);
    opt_row_end();
    opt_row_begin("Tracks in the file", 0, clip_seg_w(CLIP_TRACK_LABELS, 2));
    changed |= clip_tracks_seg("##cliptracks", &c.clip_audio);
    opt_row_end();
    if (changed) {
        char a[128], b[128];
        clip_audio_text(was, a, sizeof a);
        clip_audio_text(c.clip_audio, b, sizeof b);
        log_line("options: clip audio %s -> %s", a, b);
        options_apply(0);
    }
}

static void options_recording()
{
    Config &c = g_app.config;
    const Recorder &rec = g_app.recorder;
    f32 wide = dp(320);

    opt_section("RECORD");
    opt_card_begin();
    {
        static const char *modes[] = {"Games and desktop", "Games only"};
        i32 mode = c.record_mode == RECORD_GAMES ? 1 : 0;
        opt_wrap();
        opt_row_begin("What is recorded",
                      "Games only records the monitor picked here while a game is in front, or a captured game window "
                      "while it's open. Mark games Rekodr doesn't know in Apps.",
                      2 * dp(140) + kit_px(6));
        if (kit_segmented("##recmode", modes, 2, &mode, dp(140))) {
            c.record_mode = mode == 1 ? RECORD_GAMES : RECORD_ALL;
            log_line("options: recording %s", mode == 1 ? "games only" : "games and the desktop");
            // Off at once; the watcher turns it on when it finds a game in front (keep.cpp)
            keep_set(KEEP_WAITING, c.record_mode == RECORD_GAMES);
            options_apply(APPLY_RECORDER | APPLY_AUDIO);
        }
        opt_row_end();
    }
    opt_card_end();

    opt_section("VIDEO");
    opt_card_begin();
    opt_rows_video(wide);
    if (opt_row_toggle("Show the mouse pointer", 0, "##mouse", &c.draw_mouse)) {
        log_line("options: mouse %s", c.draw_mouse ? "shown" : "hidden");
        options_apply(APPLY_RECORDER);
    }
    {
        // The decoder pool's frame cache: frames scrubbed past stay, so going back over them is instant. The hint
        // counts frames at the Timeline's size (TL_FRAME_BYTES).
        static const char *steps[] = {"128 MB", "256 MB", "512 MB", "1 GB", "2 GB"};
        i32 sel = 1;
        for (i32 k = 0; k < COUNT(SCRUB_CACHE_MB); k++)
            if (SCRUB_CACHE_MB[k] == c.scrub_cache_mb) sel = k;
        i32 frames = (i32)(((i64)SCRUB_CACHE_MB[sel] << 20) / TL_FRAME_BYTES);
        char sub[96];
        snprintf(sub, sizeof sub, "About %d frames kept for scrubbing back over", frames);
        f32 seg_w = dp(64);
        opt_row_begin("Frame cache", sub, COUNT(steps) * seg_w + 2 * kit_px(3));
        if (kit_segmented("##scrubcache", steps, COUNT(steps), &sel, seg_w)) {
            c.scrub_cache_mb = SCRUB_CACHE_MB[sel];
            log_line("options: frame cache %u MB", c.scrub_cache_mb);
            options_apply(0);
        }
        opt_row_end();
    }
    if (opt_row_toggle("Capture game windows", "Records the window of the game you are in, not the whole screen. Each game can set its own.",
                       "##wincap", &c.window_capture)) {
        log_line("options: capture window %s by default", c.window_capture ? "on" : "off");
        options_apply(APPLY_RECORDER | APPLY_AUDIO);
    }
    {
        static const char *keys[] = {"auto", "wgc", "dxgi"};
        static const char *items[] = {"Automatic", "Graphics Capture", "Desktop Duplication"};
        static const char *notes[] = {0, "Windows 10 1903 and later", "the older way; can freeze"};
        i32 sel = 0;
        for (i32 i = 0; i < COUNT(keys); i++)
            if (!strcmp(c.capture.s, keys[i])) sel = i;
        char cap_preview[64], sub[64];
        const char *used = rec.wgc ? "Graphics Capture" : "Desktop Duplication";
        if (sel == 0 && rec.recording) snprintf(cap_preview, sizeof cap_preview, "Automatic - %s", used);
        else snprintf(cap_preview, sizeof cap_preview, "%s", items[sel]);
        snprintf(sub, sizeof sub, "%s", rec.recording ? (rec.wgc ? "Recording with Graphics Capture" : "Recording with Desktop Duplication") : "How the screen is read");
        // The set method failed this run and a backup records: in amber, until a restart or a settings change
        opt_warn(rec.stepdown.s[0] ? rec.stepdown.s : rec.capture_fallback.s);
        if (opt_row_combo("Capture method", sub, "##capture", items, notes, COUNT(items), &sel, wide, 0, cap_preview)) {
            str_set(c.capture.s, keys[sel]);
            log_line("options: capture %s", c.capture.s);
            options_apply(APPLY_RECORDER);
        }
    }
    opt_card_end();

    const QualityWarn &q = opt_quality();
    opt_section("BITRATE");
    opt_card_begin();
    opt_warn(q.why[Q_BITRATE]);
    if (opt_row_f32("While playing a game", "A game can have its own: Recording settings in its menu under Apps", "##bitrate",
                    &c.bitrate_mbps, 1, 300, "Mbps")) {
        log_line("options: game bitrate %g Mbps", c.bitrate_mbps);
        options_apply(APPLY_RECORDER);
    }
    opt_warn(q.why[Q_DESKTOP_BITRATE]);
    if (opt_row_f32("On the desktop", "While no game is being played", "##desktop", &c.desktop_bitrate_mbps, 1, 300, "Mbps")) {
        log_line("options: desktop bitrate %g Mbps", c.desktop_bitrate_mbps);
        options_apply(APPLY_RECORDER);
    }
    opt_card_end();

    opt_section("ENCODER");
    opt_card_begin();
    static const char *codecs[CODEC_COUNT] = {"H.264", "HEVC", "AV1"};
    const char *codec_notes[CODEC_COUNT] = {"plays everywhere", "smaller files", "smallest, not every editor opens it"};
    u32 no_codec = 0;
    if (rec.encoders_known)
        for (i32 i = 0; i < CODEC_COUNT; i++)
            if (!rec.encoders_ok[i]) no_codec |= 1u << i;
    // AV1 only where this PC's test encode passed (NVENC, where the GPU also decodes it): the note says what was found
    if (no_codec & 4) codec_notes[2] = "this PC's graphics can't record it";
    i32 codec = codec_index(c.codec.s);
    if (opt_row_combo("Format", 0, "##codec", codecs, codec_notes, CODEC_COUNT, &codec, wide, no_codec)) {
        str_set(c.codec.s, CODECS[codec]);
        log_line("options: format %s", c.codec.s);
        options_apply(APPLY_RECORDER);
    }

    // Encoders: Automatic, then each vendor; the ones whose test encode failed for this format are greyed out.
    u8 works = rec.encoders_ok[codec];
    i32 first = -1;
    for (i32 v = 0; v < VENDOR_COUNT && first < 0; v++)
        if (works & (1 << v)) first = v;
    const char *items[VENDOR_COUNT + 1], *notes[VENDOR_COUNT + 1];
    items[0] = "Automatic";
    notes[0] = !rec.encoders_known ? "testing..." : first < 0 ? "none works" : VENDOR_LABELS[first];
    u32 no_vendor = 0;
    for (i32 v = 0; v < VENDOR_COUNT; v++) {
        bool ok = !rec.encoders_known || (works & (1 << v));
        items[v + 1] = VENDOR_LABELS[v];
        notes[v + 1] = !ok ? "doesn't work here" : v == VENDOR_CPU ? "costs game frames" : 0;
        if (!ok) no_vendor |= 1u << (v + 1);
    }
    i32 enc = vendor_parse(c.encoder.s) + 1;
    char enc_preview[96];
    if (enc == 0) snprintf(enc_preview, sizeof enc_preview, "Automatic - %s", notes[0]);
    else snprintf(enc_preview, sizeof enc_preview, "%s", items[enc]);
    char status[400];
    if (rec.paused) snprintf(status, sizeof status, "Off");
    else if (keep_waiting()) snprintf(status, sizeof status, "Waiting for a game");
    else if (rec.recording && rec.cpu_fallback.s[0]) recorder_fallback_text(rec, status, sizeof status);
    else if (rec.recording) snprintf(status, sizeof status, "Recording with %s", rec.encoder_used.s);
    else if (starts_with(rec.last_error.s, "Disk full")) snprintf(status, sizeof status, "%s", rec.last_error.s);
    else if (rec.last_error.s[0]) snprintf(status, sizeof status, "Not recording: %s", rec.last_error.s);
    else snprintf(status, sizeof status, "Starting");
    opt_warn(q.why[Q_ENCODER]);
    if (opt_row_combo("Encoder", status, "##encoder", items, notes, VENDOR_COUNT + 1, &enc, wide, no_vendor, enc_preview)) {
        str_set(c.encoder.s, enc == 0 ? "auto" : VENDOR_KEYS[enc - 1]);
        log_line("options: encoder %s", c.encoder.s);
        options_apply(APPLY_RECORDER);
    }

    i32 vendor = options_vendor();
    static const char *vendor_notes[VENDOR_COUNT] = {"Speed against quality", "AMF has three speeds; P1 to P7 spread over them",
                                                     "Quick Sync's veryfast to veryslow", "CPU: fast presets only"};
    i32 preset = preset_step(c.preset.s);
    opt_warn(q.why[Q_PRESET]);
    if (opt_row_combo("Preset", vendor >= 0 ? vendor_notes[vendor] : vendor_notes[0], "##preset", PRESET_LABELS, PRESET_NOTES,
                      COUNT(PRESET_LABELS), &preset, wide)) {
        str_set(c.preset.s, PRESET_KEYS[preset]);
        log_line("options: preset %s", c.preset.s);
        options_apply(APPLY_RECORDER);
    }
    i32 rc = rc_index(c.rate_control.s);
    if (opt_row_combo("Rate control", 0, "##rc", RC_LABELS, RC_NOTES, COUNT(RC_LABELS), &rc, wide)) {
        str_set(c.rate_control.s, RC_KEYS[rc]);
        log_line("options: rate control %s", c.rate_control.s);
        options_apply(APPLY_RECORDER);
    }

    // What record_args (recorder.cpp) does with each setting, per vendor
    bool cq_on = rc == 2;
    bool av1 = !strcmp(c.codec.s, "av1");
    bool peak_on = rc != 1 && !(vendor == VENDOR_AMF && rc == 2) && !(vendor == VENDOR_CPU && av1 && rc != 2);
    bool aq_on = vendor < 0 || vendor == VENDOR_NVENC || vendor == VENDOR_AMF;
    ImGui::BeginDisabled(!cq_on);
    if (opt_row_i32("Quality level", "0 to 51, lower is better. Constant quality only", "##cq", &c.cq, 0, 51, "")) {
        log_line("options: quality level %d", c.cq);
        options_apply(APPLY_RECORDER);
    }
    ImGui::EndDisabled();
    ImGui::BeginDisabled(!peak_on);
    if (opt_row_f32("Peak bitrate", "Times the bitrate, 1 to 4. Not with CBR", "##peak", &c.peak_factor, 1, 4, "x")) {
        log_line("options: peak %g times the bitrate", c.peak_factor);
        options_apply(APPLY_RECORDER);
    }
    ImGui::EndDisabled();
    ImGui::BeginDisabled(!aq_on);
    if (opt_row_toggle("Adaptive quantisation", "Fewer bands in flat areas. NVENC and AMF only", "##aq", &c.spatial_aq)) {
        log_line("options: adaptive quantisation %s", c.spatial_aq ? "on" : "off");
        options_apply(APPLY_RECORDER);
    }
    ImGui::EndDisabled();
    // ffmpeg options of the player's own, added after Rekodr's; a typo shows as "Not recording" on Encoder
    {
        f32 tw = fminf(dp(360), g_card.w * 0.5f);
        opt_row_begin("Custom encoder options", "ffmpeg options added after " APP_NAME "'s, such as -tune ll", tw);
        char args[sizeof c.encoder_args];
        if (opt_text("##encargs", c.encoder_args, tw, 0, "None", args, sizeof args) && strcmp(trim(args), c.encoder_args)) {
            str_set(c.encoder_args, trim(args));
            log_line("options: custom encoder options \"%s\"", c.encoder_args);
            options_apply(APPLY_RECORDER);
        }
        opt_row_end();
    }
    opt_card_end();

    opt_section("BUFFER");
    opt_card_begin();
    opt_rows_buffer();
    if (opt_row_f32("Keep free on its drive", "The oldest footage goes early rather than fill the drive", "##free",
                    &c.min_free_gb, 0, 100000, "GB")) {
        log_line("options: keep %g GB free", c.min_free_gb);
        c.buffer_size_own = true;
        options_apply(APPLY_RECORDER);
    }
    {
        // Taken up by streams and saves that start after a change; what's made stays as it was made
        static const char *const detail[] = {"1 ms", "2 ms", "5 ms", "10 ms"};
        static_assert(COUNT(detail) == COUNT(WAVE_MS_CHOICES), "a chip for each Waveform detail");
        opt_row_begin("Waveform detail", "Finer shows more when zoomed in, and takes more space",
                      kit_chip_row_w(detail, COUNT(detail)));
        u32 lit = 0;
        for (i32 i = 0; i < COUNT(detail); i++)
            if (WAVE_MS_CHOICES[i] == wave_ms_valid(c.wave_ms)) lit = 1u << i;
        i32 hit = kit_chip_row("wavems", detail, COUNT(detail), lit);
        if (hit >= 0) {
            c.wave_ms = WAVE_MS_CHOICES[hit];
            log_line("options: waveform detail %d ms", c.wave_ms);
            options_apply(APPLY_AUDIO);
        }
        opt_row_end();
    }
    char used[32], free_text[32], holds[96];
    bytes_text((i64)rec.buffer_bytes, used, sizeof used);
    bytes_text(rec.free_bytes, free_text, sizeof free_text);
    if (rec.oldest_us) {
        i64 mins = (now_us() - rec.oldest_us) / 60000000;
        snprintf(holds, sizeof holds, "%s, the last %lld h %02lld min", used, mins / 60, mins % 60);
    } else snprintf(holds, sizeof holds, "%s", rec.buffer_bytes ? used : "Nothing yet");
    opt_row_value("Holds now", 0, holds, rec.oldest_us ? COL_TEXT : COL_DIM);
    opt_row_value("Free on its drive", 0, free_text);
    opt_card_end();

    if (g_opt_show_audio) { // "show audio": scrolled to here, once
        ImGui::SetScrollHereY(0);
        g_opt_show_audio = false;
    }
    opt_section("MICROPHONES");
    opt_card_begin();
    opt_mics(c);
    opt_card_end();
    mic_sound_popup();

    opt_section("CLIP AUDIO");
    opt_card_begin();
    options_clip_audio(c);
    if (opt_row_toggle("Voices in mono", "The Mic and chat tracks in saves, at half the size", "##voicemono", &c.voice_mono)) {
        log_line("options: voices %s", c.voice_mono ? "mono" : "stereo");
        options_apply(0);
    }
    if (opt_row_toggle("Keep a raw track", "Each mic as recorded too, beside the processed one", "##micraw", &c.mic_raw)) {
        log_line("options: raw mic track %s", c.mic_raw ? "on" : "off");
        options_apply(0);
    }
    opt_card_end();

    opt_section("WEBCAM");
    opt_card_begin();
    {
        // The camera list is read when this section comes into view
        static i32 seen_frame;
        i32 frame_now = ImGui::GetFrameCount();
        if (!seen_frame || frame_now - seen_frame > 1) webcam_list_again();
        seen_frame = frame_now;
        char err[256];
        webcam_error(err, sizeof err);
        if (opt_row_toggle("Record the webcam", err[0] ? err : "In clips as a picture of its own, for the Advanced editor",
                           "##camon", &c.cam_on)) {
            log_line("options: webcam %s", c.cam_on ? "on" : "off");
            options_apply(0);
        }
        static char devs[16][128];
        i32 n = 0;
        bool known = webcam_devices(devs, 16, &n);
        const char *cams[17];
        i32 count = 0, sel = 0;
        for (i32 i = 0; i < n; i++) cams[count++] = devs[i];
        for (i32 i = 0; i < count; i++)
            if (!strcmp(cams[i], c.cam_device.s)) sel = i;
        if (c.cam_device.s[0] && (!count || strcmp(cams[sel], c.cam_device.s))) { // picked, and not plugged in now
            sel = count;
            cams[count++] = c.cam_device.s;
        }
        if (!count) {
            opt_row_value("Camera", 0, known ? "None found" : "Looking...", COL_DIM);
        } else if (opt_row_combo("Camera", 0, "##camdev", cams, 0, count, &sel, wide)) {
            str_set(c.cam_device.s, cams[sel]);
            log_line("options: webcam %s", c.cam_device.s);
            options_apply(0);
        }
        // The picture: the camera is open for it only while this row is on screen
        if (count) {
            f32 pw = dp(256), ph = dp(144);
            opt_row_begin("Preview", 0, pw, ph + dp(24));
            ImVec2 a = ImGui::GetCursorScreenPos();
            a.y = g_row.y + dp(12);
            ImVec2 z(a.x + pw, a.y + ph);
            ImDrawList *dl = ImGui::GetWindowDrawList();
            ID3D11ShaderResourceView *pic = ImGui::IsRectVisible(a, z) ? webcam_picture() : 0;
            if (pic) dl->AddImageRounded((ImTextureID)pic, a, z, ImVec2(0, 0), ImVec2(1, 1), col32(COL_WHITE), dp(8));
            else {
                dl->AddRectFilled(a, z, col32(COL_WHITE, 0.05f), dp(8));
                const char *t = "Opening the camera";
                ImVec2 ts = ImGui::CalcTextSize(t);
                dl->AddText(ImVec2(floorf(a.x + (pw - ts.x) / 2), floorf(a.y + (ph - ts.y) / 2)), col32(COL_DIM), t);
            }
            opt_row_end();
        }
    }
    opt_card_end();
}

// ---------------------------------------------------------------------------------------------------------------
// Integrations: other programs that work with Rekodr. Stream Deck keys (streamdeck\ in the repo, talking over the
// pipe) and the video editors a clip opens in.

static void open_url(const char *url); // setup.cpp
static void update_start(); // update.cpp
static void update_stop();  // update.cpp

// A file of one type ("Programs", "*.exe"), starting in start's folder. False when none was picked.
static bool pick_file(const Path &start, Path *out, const wchar_t *kind, const wchar_t *spec)
{
    if (off_screen()) return log_line("off screen: no file picker"), false;
    IFileOpenDialog *d = 0;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, 0, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return false;
    COMDLG_FILTERSPEC types[] = {{kind, spec}};
    d->SetFileTypes(1, types);
    DWORD opts = 0;
    d->GetOptions(&opts);
    d->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
    if (start.s[0]) {
        Path dir = start;
        if (wchar_t *slash = wcsrchr(dir.s, L'\\')) *slash = 0;
        IShellItem *folder = 0;
        if (SUCCEEDED(SHCreateItemFromParsingName(dir.s, 0, IID_PPV_ARGS(&folder)))) {
            d->SetFolder(folder);
            folder->Release();
        }
    }
    bool ok = false;
    HRESULT shown;
    {
        FRAME_PART("file dialog"); // open until the player picks: the frame waits, the window doesn't hang
        DiagModal modal;
        shown = d->Show(g_app.ui.hwnd);
    }
    if (SUCCEEDED(shown)) {
        IShellItem *item = 0;
        if (SUCCEEDED(d->GetResult(&item))) {
            wchar_t *p = 0;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                wcscpy_s(out->s, p);
                CoTaskMemFree(p);
                ok = true;
            }
            item->Release();
        }
    }
    d->Release();
    ImGui::GetIO().AddMouseButtonEvent(0, false); // the dialog took the button-up
    return ok;
}

// A status line on the right of a row: a dot in the status colour and the text.
static void opt_status(const char *text, u32 col, f32 right, f32 left)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 y = opt_row_text_y(g_font), tw = text_w(g_font, text), r = dp(4);
    f32 x = fmaxf(left + 2 * r + dp(8), right - tw);
    dl->AddCircleFilled(ImVec2(x - dp(8) - r, y + g_font->FontSize / 2), r, col32(col));
    opt_text_at(dl, g_font, ImVec2(x, y), col == COL_DIM ? COL_DIM : COL_TEXT, text, right);
}

// Sharing: links to clips (r2.cpp). With no setup they go to the free public hosts and the player's uploaders (ShareX
// .sxcu files) in link_hosts; with the player's own Cloudflare R2 bucket they go there. The secret key goes to
// Windows' Credential Manager, never settings.txt. Rekodr's space in the bucket is what's left of the account's free
// 10 GB (r2_space), never paid space; the oldest links are removed before an upload that wouldn't fit.

// "$" where Windows' currency is US dollars, else "US$", so it's never read as another dollar
static const char *opt_usd()
{
    static char sign[8];
    if (!sign[0]) {
        wchar_t iso[9] = L"";
        GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SINTLSYMBOL, iso, COUNT(iso));
        str_set(sign, !wcscmp(iso, L"USD") ? "$" : "US$");
    }
    return sign;
}

// A size in GB, or TB from 1000 GB: "10 GB", "9.5 GB", "1.2 TB"
static void opt_gb(f64 gb, char *out, i32 cap)
{
    const char *unit = "GB";
    if (gb >= 1000) gb /= 1000, unit = "TB";
    if (fabs(gb - floor(gb + 0.5)) < 0.05) snprintf(out, cap, "%.0f %s", gb, unit);
    else snprintf(out, cap, "%.1f %s", gb, unit);
}

// A row's name and line drawn by hand, for rows whose name is bold or whose line has its own colour and a dot.
static void opt_row_lines(const char *name, ImFont *nf, const char *sub, u32 sub_col, bool dot, f32 max_x)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 nh = nf->FontSize, sh = g_font_small->FontSize, gap = dp(3);
    f32 ty = floorf(g_row.y + (g_row.h - nh - gap - sh) / 2), x = g_row.x0;
    opt_text_at(dl, nf, ImVec2(x, ty), COL_TEXT, name, max_x);
    if (dot) {
        f32 r = dp(3);
        dl->AddCircleFilled(ImVec2(x + r, ty + nh + gap + sh / 2), r, col32(sub_col));
        x += 2 * r + dp(6);
    }
    opt_text_at(dl, g_font_small, ImVec2(x, ty + nh + gap), dot && sub_col != COL_DIM ? COL_TEXT : sub_col, sub, max_x);
}

// The bars in the Space and Reads rows: across the control column, with a small value in a slot on their right.
static const f32 OPT_BAR_H = 14, OPT_BAR_TEXT_W = 120;

static void opt_bar_frame(ImVec2 *a, ImVec2 *z)
{
    f32 cw = opt_wide_w(), w = cw - dp(OPT_BAR_TEXT_W) - dp(10), h = dp(OPT_BAR_H);
    *a = ImVec2(g_row.x1 - cw, floorf(g_row.y + (g_row.h - h) / 2));
    *z = ImVec2(a->x + w, a->y + h);
    ImGui::GetWindowDrawList()->AddRectFilled(*a, *z, col32(COL_PANEL2), dp(3));
}

static void opt_bar_value(ImVec2 z, const char *text, u32 col)
{
    f32 h = dp(OPT_BAR_H);
    opt_text_at(ImGui::GetWindowDrawList(), g_font_small,
                ImVec2(z.x + dp(10), floorf(z.y - h + (h - g_font_small->FontSize) / 2)), col, text, g_row.x1);
}

// What's in the bucket, oldest first, for the Space row: each link, whether it's over Rekodr's space already (`now`:
// other buckets grew; the next cleanup removes it) and whether it goes next, to make room for a clip of the max file
// size (`next`). Read again when the history or the space changes, and every 2 s.
struct OptSpace {
    R2Share s[R2_MAX_SHARES];
    u8 now[R2_MAX_SHARES], next[R2_MAX_SHARES];
    i32 n;
    i64 other, total, limit;
    u32 gen;
    f64 at;
};
static OptSpace g_space;
static R2Share g_space_menu; // the link whose Delete link confirm is open from the Space bar

static void opt_space_read(i64 limit)
{
    OptSpace &v = g_space;
    f64 t = ImGui::GetTime();
    u32 gen = r2_history_gen();
    if (v.at > 0 && v.gen == gen && v.limit == limit && t - v.at < 2) return;
    v.gen = gen;
    v.limit = limit;
    v.at = t;
    static u8 with[R2_MAX_SHARES];
    v.n = r2_evict_preview(limit, 0, v.now, v.s, R2_MAX_SHARES);
    r2_evict_preview(limit, (i64)(g_app.config.share_max_mb * 1e6), with, v.s, R2_MAX_SHARES);
    v.other = r2_untracked_bytes();
    v.total = v.other;
    for (i32 i = 0; i < v.n; i++) {
        v.next[i] = with[i] && !v.now[i];
        v.total += v.s[i].bytes;
    }
}

// The block under `mx` on a Space bar from `x0`, `w` wide for `scale` bytes: a link's index, -2 for the other files,
// -1 for none.
static i32 opt_space_hit(const OptSpace &v, f32 x0, f32 w, i64 scale, f32 mx)
{
    f64 x = x0;
    for (i32 i = 0; i <= v.n; i++) {
        i64 bytes = i < v.n ? v.s[i].bytes : v.other;
        if (bytes <= 0) continue;
        f64 x1 = x + (f64)w * bytes / scale;
        if (mx >= x && mx < x1) return i < v.n ? i : -2;
        x = x1;
    }
    return -1;
}

// A link's block was right-clicked: its menu is for that link, even when the bar is read again under it.
static void opt_space_pick(i32 i)
{
    g_space_menu = g_space.s[i];
    dev_click("options", "space", "clip menu");
}

// A block's menu: Open in player and Show in Library (when the library has the clip), Copy link, and Delete link,
// which opens the Share menu's confirm.
static void opt_space_menu()
{
    const R2Share &s = g_space_menu;
    bool del = false;
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("space_clip_menu")) {
        f32 w = kit_px(220);
        bool have = lib_item_index(s.lib_key) >= 0;
        ImGui::BeginDisabled(!have);
        if (kit_menu_item(ICON_PLAY, "Open in player", false, w)) {
            dev_click("options", "space", "open in player");
            library_play_key(s.lib_key);
        }
        if (kit_menu_item(ICON_LIBRARY, "Show in Library", false, w)) {
            dev_click("options", "space", "show in library");
            library_reveal(s.lib_key);
        }
        ImGui::EndDisabled();
        kit_menu_separator(w);
        if (kit_menu_item(ICON_LINK, "Copy link", false, w)) {
            dev_click("options", "space", "copy link");
            ImGui::SetClipboardText(s.url);
            lib_note_link(s.title);
        }
        if (kit_menu_item(ICON_DELETE, "Delete link...", true, w)) {
            dev_click("options", "space", "delete link");
            del = true;
        }
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
    if (del) ImGui::OpenPopup("space_link_delete");
}

// The bucket as a bar of Rekodr's space: a block per link, sized by its bytes, the oldest on the left. The
// ones that go next are amber, and the ones over the space already are red and struck
// through. Other files in the bucket are grey, at the end. Hovering a block names its clip and size in the line under
// the name; double-clicking one opens its clip in the Library's player, and right-clicking one opens its menu
// (opt_space_menu). Otherwise the line says how much of the free 10 GB the account's other buckets use, after an
// info icon.
static void opt_space_row()
{
    OptSpace &v = g_space;
    bool ready = r2_ready();
    i64 limit = r2_cap_now(), others = r2_others_now();
    if (ready) opt_space_read(limit);
    opt_find("Space");
    opt_row_begin(0, 0, opt_wide_w(), dp(52));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 a, z;
    opt_bar_frame(&a, &z);
    f32 w = z.x - a.x;
    i64 scale = ready && v.total > limit ? v.total : limit > 0 ? limit : 1;
    ImGui::SetCursorScreenPos(a);
    ImGui::InvisibleButton("##space", ImVec2(w, z.y - a.y));
    bool over = ImGui::IsItemHovered();
    f32 mid = floorf((a.y + z.y) / 2);
    i32 hot = ready && over ? opt_space_hit(v, a.x, w, scale, ImGui::GetIO().MousePos.x) : -1;
    if (hot >= 0 && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
        opt_space_pick(hot);
        ImGui::OpenPopup("space_clip_menu");
    }
    if (hot >= 0 && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        dev_click("options", "space", "open in player");
        library_play_key(v.s[hot].lib_key);
    }
    opt_space_menu();
    lib_link_delete_menu("space_link_delete", g_space_menu);
    if (ready) {
        dl->PushClipRect(a, z, true);
        f64 x = a.x;
        for (i32 i = 0; i <= v.n; i++) {
            i64 bytes = i < v.n ? v.s[i].bytes : v.other;
            if (bytes <= 0) continue;
            f32 x0 = (f32)x, x1 = (f32)(x + (f64)w * bytes / scale);
            x += (f64)w * bytes / scale;
            bool now = i < v.n && v.now[i], next = i < v.n && v.next[i];
            u32 col = i == v.n ? COL_FAINT : now ? COL_RED : next ? COL_WARN : COL_BLUE;
            f32 x1g = x1 - (x1 - x0 > dp(3) ? kit_px(1) : 0);
            bool lit = hot == (i < v.n ? i : -2);
            dl->AddRectFilled(ImVec2(x0, a.y), ImVec2(x1g, z.y), col32(col, lit ? 1.f : 0.8f));
            if (now) dl->AddLine(ImVec2(x0, mid), ImVec2(x1g, mid), col32(COL_BG), dp(2));
        }
        // Where the space ends, when the links are over it
        if (scale > limit) {
            f32 lx = floorf(a.x + w * (f32)((f64)limit / scale));
            dl->AddLine(ImVec2(lx, a.y - dp(3)), ImVec2(lx, z.y + dp(3)), col32(COL_TEXT), dp(2));
        }
        dl->PopClipRect();
    }
    char used[32], lim[32], t[80], sub[320];
    u32 sub_col = COL_DIM;
    bool info = false;
    lib_r2_size(ready ? v.total : 0, used, sizeof used);
    lib_r2_size(limit, lim, sizeof lim);
    snprintf(t, sizeof t, "%s of %s", used, lim);
    opt_bar_value(z, ready ? t : "Not set up", COL_DIM);
    R2Usage u = r2_usage();
    if (hot >= 0) {
        const R2Share &h = v.s[hot];
        char size[32];
        lib_r2_size(h.bytes, size, sizeof size);
        snprintf(sub, sizeof sub, "%s - %s%s", h.title[0] ? h.title : h.game[0] ? h.game : "Clip", size,
                 v.now[hot] ? ", over the space" : v.next[hot] ? ", goes next" : "");
        sub_col = COL_TEXT;
    } else if (hot == -2) {
        char size[32];
        lib_r2_size(v.other, size, sizeof size);
        snprintf(sub, sizeof sub, "Other files - %s", size);
        sub_col = COL_TEXT;
    } else if (ready && others > 0) {
        char size[32];
        lib_r2_size(others, size, sizeof size);
        snprintf(sub, sizeof sub, "Other things on your Cloudflare use %s", size);
        info = true;
    } else if (ready && u.class_a >= 0 && u.month_cost >= 0.005)
        snprintf(sub, sizeof sub, "About %s%.2f this month", opt_usd(), u.month_cost);
    else sub[0] = 0;
    if (info) {
        // The info icon where the line starts, the line after it
        f32 nh = g_font->FontSize, sh = g_font_small->FontSize, ty = floorf(g_row.y + (g_row.h - nh - dp(3) - sh) / 2);
        f32 x0 = g_row.x0;
        dl->AddText(g_font_icon, sh, ImVec2(x0, ty + nh + dp(3)), col32(COL_DIM), ICON_INFO);
        opt_text_at(dl, g_font, ImVec2(x0, ty), COL_TEXT, "Space", a.x - dp(20));
        opt_text_at(dl, g_font_small, ImVec2(x0 + sh + dp(4), ty + nh + dp(3)), sub_col, sub, a.x - dp(20));
    } else opt_row_lines("Space", g_font, sub, sub_col, false, a.x - dp(20));
    opt_row_end();
}

// While the Worker stops sharing for a charge: what was billed and for what, and Resume (r2_sharing_resume), which
// re-arms the stop at what billing shows now. Every other limit stays on.
static void opt_stop_row()
{
    R2Usage u = r2_usage();
    if (!r2_ready() || !u.charged) return;
    const char *words = "Resume sharing";
    f32 bw = text_w(g_font, words) + dp(32);
    char sub[420], said[96];
    charge_said(said, sizeof said);
    snprintf(sub, sizeof sub, "Cloudflare billed $%.2f%s%s. " APP_NAME "'s limits stay on; sharing stops again at any "
             "new charge%s%s", u.stop_amount, u.stop_items[0] ? ": " : "", u.stop_items, said[0] ? ". " : "", said);
    opt_row_begin("Sharing stopped", sub, bw);
    if (kit_button("Resume sharing##r2unstop", KIT_PRIMARY, ImVec2(bw, 0))) {
        dev_click("options", "r2 resume sharing");
        r2_sharing_resume();
    }
    opt_row_end();
}

// The account's reads this month as a bar of r2_read_cap (r2.cpp pauses the links near it). Like every row of the
// card it has its dim line: when the links pause, or why they are paused or stopped.
static void opt_reads_row()
{
    Config &c = g_app.config;
    R2Usage u = r2_usage();
    bool known = r2_ready() && u.account_reads >= 0;
    opt_row_begin("Reads this month",
                  u.charged ? "Links are stopped: Cloudflare billed a new charge"
                  : u.today  ? "Links are paused until 00:00 UTC: today's share of the month is used"
                  : u.capped ? "Links are paused until the 1st"
                             : "Links pause near the limit, or for the day past its share",
                  opt_wide_w());
    ImVec2 a, z;
    opt_bar_frame(&a, &z);
    char got[24], cap[24], t[64];
    if (known) {
        f32 f = fminf(1.f, (f32)((f64)u.account_reads / c.r2_read_cap));
        u32 col = u.capped ? COL_RED : f > 0.8f ? COL_WARN : COL_BLUE;
        if (f > 0) ImGui::GetWindowDrawList()->AddRectFilled(a, ImVec2(a.x + fmaxf(dp(3), (z.x - a.x) * f), z.y), col32(col), dp(3));
    }
    if (!r2_ready()) str_set(t, "Not set up");
    else if (u.account_reads < 0) str_set(t, "Not read yet");
    else {
        r2_fmt_reads(u.account_reads, got, sizeof got);
        r2_fmt_reads(c.r2_read_cap, cap, sizeof cap);
        snprintf(t, sizeof t, "%s of %s", got, cap);
    }
    opt_bar_value(z, t, COL_DIM);
    opt_row_end();
}

// The clip pages' Worker's requests today (UTC) as a bar of R2_WORKER_DAY_CAP, where the Worker rests until the day
// ends; its dim line says so, or warns when the account has Workers Paid
static void opt_pages_row()
{
    R2Usage u = r2_usage();
    bool known = r2_ready() && u.worker_requests >= 0, resting = known && u.worker_requests > R2_WORKER_DAY_CAP;
    opt_row_begin("Page requests today",
                  resting ? "Clip pages are resting until 00:00 UTC" :
                  u.workers_paid ? "Your account has Workers Paid: requests past its allowance are billed"
                                 : "Clip pages pause at the limit, until 00:00 UTC",
                  opt_wide_w());
    ImVec2 a, z;
    opt_bar_frame(&a, &z);
    char got[24], cap[24], t[64];
    if (known) {
        f32 f = fminf(1.f, (f32)((f64)u.worker_requests / R2_WORKER_DAY_CAP));
        u32 col = resting ? COL_RED : f > 0.8f ? COL_WARN : COL_BLUE;
        if (f > 0)
            ImGui::GetWindowDrawList()->AddRectFilled(a, ImVec2(a.x + fmaxf(dp(3), (z.x - a.x) * f), z.y), col32(col),
                                                      dp(3));
    }
    if (!r2_ready()) str_set(t, "Not set up");
    else if (u.worker_requests < 0) str_set(t, "Not read yet");
    else {
        r2_fmt_reads(u.worker_requests, got, sizeof got);
        r2_fmt_reads(R2_WORKER_DAY_CAP, cap, sizeof cap);
        snprintf(t, sizeof t, "%s of %s", got, cap);
    }
    opt_bar_value(z, t, COL_DIM);
    opt_row_end();
}

// The backup's cap being picked, -1 for none: a draft the backup's Space bar previews until Save writes it to
// backup_cap_gb, or the undo button drops it.
static f32 g_backup_cap_draft = -1;

// What the backup's last run or measure found (backup.cpp)
struct OptBackup {
    bool measured;
    u64 used[BK_KINDS], others, room;
};

static OptBackup opt_backup_read()
{
    OptBackup b;
    EnterCriticalSection(&g_backup.lock);
    b.measured = g_backup.measured;
    memcpy(b.used, g_backup.used, sizeof b.used);
    b.others = g_backup.others;
    b.room = g_backup.room;
    LeaveCriticalSection(&g_backup.lock);
    return b;
}

// What the backup's copies take as a bar of its cap: clips, then sessions. Other files in its folders are named below
// the bar: they take room too, and never go. Past the cap (a draft below what it holds) is red:
// the oldest sessions go first, then the oldest clips.
static void opt_backup_space_row(const OptBackup &b)
{
    Config &c = g_app.config;
    bool draft = g_backup_cap_draft >= 0;
    u64 cap = backup_cap(draft ? g_backup_cap_draft : c.backup_cap_gb, b.room);
    u64 clips = b.used[BK_DATA] + b.used[BK_CLIP], sessions = b.used[BK_SESSION], held = clips + sessions;
    opt_find("Space");
    opt_row_begin(0, 0, opt_wide_w(), dp(52));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 a, z;
    opt_bar_frame(&a, &z);
    f64 w = z.x - a.x, scale = (f64)(held > cap ? held : cap);
    if (b.measured && held && scale > 0) {
        f32 x1 = a.x + (f32)(w * clips / scale), x2 = a.x + (f32)(w * held / scale), xc = a.x + (f32)(w * cap / scale);
        dl->PushClipRect(a, z, true);
        if (clips) dl->AddRectFilled(a, ImVec2(fmaxf(x1, a.x + dp(3)), z.y), col32(COL_BLUE));
        if (sessions) dl->AddRectFilled(ImVec2(x1, a.y), ImVec2(fmaxf(x2, x1 + dp(3)), z.y), col32(0x9fc4ff));
        if (held > cap) dl->AddRectFilled(ImVec2(xc, a.y), ImVec2(x2, z.y), col32(COL_RED));
        dl->PopClipRect();
    }
    char got[24], of[24], t[64], sub[128];
    opt_gb((f64)held / BACKUP_GB, got, sizeof got);
    opt_gb((f64)cap / BACKUP_GB, of, sizeof of);
    snprintf(t, sizeof t, "%s of %s", got, of);
    opt_bar_value(z, b.measured ? t : "Not read yet", COL_DIM);
    u32 sub_col = COL_DIM;
    if (b.measured && held > cap) {
        char over[24];
        opt_gb((f64)(held - cap) / BACKUP_GB, over, sizeof over);
        if (draft) snprintf(sub, sizeof sub, "Save removes %s, the oldest first", over);
        else snprintf(sub, sizeof sub, "%s over: the oldest go at the next backup", over);
        sub_col = COL_RED;
    } else if (b.measured) {
        char cs[24], ss[24];
        opt_gb((f64)clips / BACKUP_GB, cs, sizeof cs);
        opt_gb((f64)sessions / BACKUP_GB, ss, sizeof ss);
        if (sessions || c.backup_sessions) snprintf(sub, sizeof sub, "Clips %s, sessions %s", cs, ss);
        else snprintf(sub, sizeof sub, "Clips %s", cs);
        if (b.others) {
            char os[24];
            size_t n = strlen(sub);
            opt_gb((f64)b.others / BACKUP_GB, os, sizeof os);
            snprintf(sub + n, sizeof sub - n, ". Other files there take %s", os);
        }
    } else sub[0] = 0;
    opt_row_lines("Space", g_font, sub, sub_col, false, a.x - dp(20));
    opt_row_end();
}

// Keep up to: a slider over the backup's room (the drive's free space and what the backup holds), with the player's
// cap or, until they move it, the default (marked on the track). Save and undo sit in fixed slots.
static void opt_backup_cap_row(const OptBackup &b)
{
    Config &c = g_app.config;
    f32 &draft = g_backup_cap_draft;
    f32 room = (f32)((f64)b.room / BACKUP_GB), deflt = (f32)((f64)backup_default_cap(b.room) / BACKUP_GB);
    f32 saved = c.backup_cap_gb >= 0 ? c.backup_cap_gb : deflt;
    if (draft >= 0 && c.backup_cap_gb >= 0 && fabsf(draft - c.backup_cap_gb) < 0.5f && !ImGui::IsAnyItemActive())
        draft = -1;
    f32 shown = draft >= 0 ? draft : saved;
    bool dirty = draft >= 0 && (c.backup_cap_gb < 0 || fabsf(draft - c.backup_cap_gb) >= 0.5f);
    char size[24], all[24], label[96];
    opt_gb(shown, size, sizeof size);
    opt_gb(room, all, sizeof all);
    if (b.measured) snprintf(label, sizeof label, "%s of %s on that drive", size, all);
    else str_set(label, "Not read yet");
    f32 cw = opt_wide_w(), fh = ImGui::GetFrameHeight(), gap = dp(8), save_w = dp(72);
    f32 slider_w = cw - save_w - fh - 2 * gap;
    opt_row_begin("Keep up to", label, cw);
    f32 x = g_row.x1 - cw, y = opt_row_frame_y(), top = fmaxf(room, 1);
    f32 v = fminf(fmaxf(shown, 0), top);
    ImGui::SetCursorScreenPos(ImVec2(x, floorf(y + (fh - dp(24)) / 2)));
    if (kit_slider("##backupcap", &v, 0, top, slider_w, dp(24), c.backup_cap_gb >= 0 || draft >= 0 ? deflt : -1e9f,
                   b.measured))
        draft = fmaxf(1, floorf(v + 0.5f));
    ImGui::SetCursorScreenPos(ImVec2(x + slider_w + gap, y));
    if (kit_button("Save##backupcapsave", KIT_PRIMARY, ImVec2(save_w, 0), dirty)) {
        c.backup_cap_gb = draft;
        draft = -1;
        log_line("options: backup keeps up to %.0f GB", c.backup_cap_gb);
        options_apply(0);
        if (c.backup_on) backup_now();
    }
    ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - fh, y));
    kit_next_tip("Put it back");
    if (kit_icon_button(ICON_UNDO, "##backupcapundo", KIT_GHOST, dirty)) draft = -1;
    opt_row_end();
}

// The player's ShareX uploaders (.sxcu in the uploaders folder, r2/uploaders.cpp): stem, name and the host they send to.
// Read again every 3 s, and at once after one is added or removed (link_uploader_add / _remove, library.cpp).
struct OptUploader {
    char stem[64], name[64], host[96];
};
static OptUploader g_uploaders[32];
static i32 g_uploader_count = -1;
static f64 g_uploaders_at;

static i32 opt_uploaders()
{
    f64 t = ImGui::GetTime();
    if (g_uploader_count >= 0 && t - g_uploaders_at < 3) return g_uploader_count;
    g_uploaders_at = t;
    static char stems[32][64];
    static Uploader u;
    i32 n = uploader_list(stems, COUNT(stems));
    for (i32 i = 0; i < n; i++) {
        OptUploader &o = g_uploaders[i];
        char why[160];
        str_set(o.stem, stems[i]);
        bool ok = uploader_load(stems[i], &u, why, sizeof why);
        str_set(o.name, ok && u.name[0] ? u.name : stems[i]);
        o.host[0] = 0;
        if (ok) {
            const char *h = strstr(u.url, "://");
            h = h ? h + 3 : u.url;
            snprintf(o.host, sizeof o.host, "%.*s", (int)strcspn(h, "/?:"), h);
        } else snprintf(o.host, sizeof o.host, "%s", why);
    }
    return g_uploader_count = n;
}

// Your servers: one row with an icon, the name, how many, a link to how to set one up, and Add. Once there's one,
// a list of OPT_UPLOADER_ROWS rows under it, paged so the card keeps its size: an icon, the name, the host, remove
// and a switch.
enum { OPT_UPLOADER_ROWS = 3 };

static void opt_uploader_rows()
{
    Config &c = g_app.config;
    static i32 page;
    static char note[200]; // what Add did, under the name
    i32 n = opt_uploaders(), pages = n ? (n + OPT_UPLOADER_ROWS - 1) / OPT_UPLOADER_ROWS : 1;
    if (page >= pages) page = pages - 1;
    f32 fh = ImGui::GetFrameHeight(), sw = dp(36), is = dp(30);
    {
        const char *how = "How to set one up";
        f32 bw = dp(96), arrows = 2 * fh + dp(4), how_w = text_w(g_font_small, how);
        opt_find("Your servers");
        opt_row_begin(0, 0, 0, dp(52));
        ImDrawList *dl = ImGui::GetWindowDrawList();
        ImVec2 ic(g_row.x0 + is / 2, g_row.y + g_row.h / 2);
        dl->AddCircleFilled(ic, is / 2, col32(COL_PANEL2));
        f32 gw = text_w(g_font_icon, ICON_GLOBE);
        opt_text_at(dl, g_font_icon, ImVec2(floorf(ic.x - gw / 2), floorf(ic.y - g_font_icon->FontSize / 2)), COL_DIM,
                    ICON_GLOBE, ic.x + is);
        f32 how_x = g_row.x1 - bw - dp(12) - arrows - dp(16) - how_w;
        f32 tx = g_row.x0 + is + dp(12), max_x = how_x - dp(20), nh = g_font->FontSize, sh = g_font_small->FontSize;
        f32 ty = note[0] ? floorf(g_row.y + (g_row.h - nh - dp(3) - sh) / 2) : opt_row_text_y(g_font);
        const char *name = "Your servers";
        opt_text_at(dl, g_font, ImVec2(tx, ty), COL_TEXT, name, max_x);
        if (n) {
            char count[16];
            snprintf(count, sizeof count, "%d", n);
            opt_pill(dl, ImVec2(tx + text_w(g_font, name) + dp(8), ty + nh / 2 + 1), count, COL_PANEL2, COL_DIM);
        }
        if (note[0]) opt_text_at(dl, g_font_small, ImVec2(tx, ty + nh + dp(3)), COL_DIM, note, max_x);
        // How to set one up: a small underlined link
        ImVec2 at(how_x, floorf(g_row.y + (g_row.h - sh) / 2));
        ImGui::SetCursorScreenPos(at);
        if (ImGui::InvisibleButton("##uphow", ImVec2(how_w, sh))) {
            dev_click("options", "servers how");
            open_url("https://getsharex.com/docs/custom-uploader");
        }
        bool hot = ImGui::IsItemHovered();
        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        opt_text_at(dl, g_font_small, at, hot ? COL_TEXT : COL_DIM, how, at.x + how_w + 1);
        dl->AddLine(ImVec2(at.x, at.y + sh), ImVec2(at.x + how_w, at.y + sh), col32(hot ? COL_TEXT : COL_DIM, 0.5f));
        f32 x = g_row.x1 - bw - dp(12) - arrows, y = opt_row_frame_y();
        if (pages > 1) {
            ImGui::SetCursorScreenPos(ImVec2(x, y));
            kit_next_tip("Previous page");
            if (kit_icon_button(ICON_LEFT, "##uppageback", KIT_GHOST, page > 0)) page--;
            ImGui::SetCursorScreenPos(ImVec2(x + fh + dp(4), y));
            kit_next_tip("Next page");
            if (kit_icon_button(ICON_RIGHT, "##uppagenext", KIT_GHOST, page < pages - 1)) page++;
        }
        ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - bw, y));
        if (kit_button(ICON_ADD "  Add...##addup", KIT_SECONDARY, ImVec2(bw, 0))) {
            Path file = {};
            if (pick_file(file, &file, L"Servers", L"*.sxcu")) {
                char stem[64], why[160];
                if (link_uploader_add(file.s, stem, sizeof stem, why, sizeof why)) {
                    g_uploader_count = -1;
                    snprintf(note, sizeof note, "Added %s", stem);
                    // Show the page it's on
                    i32 m = opt_uploaders();
                    for (i32 i = 0; i < m; i++)
                        if (!strcmp(g_uploaders[i].stem, stem)) page = i / OPT_UPLOADER_ROWS;
                    options_apply(0);
                } else snprintf(note, sizeof note, "Couldn't add it: %s", why);
                log_line("options: server: %s", note);
            }
        }
        opt_row_end();
    }
    if (!n) return;
    for (i32 r = 0; r < OPT_UPLOADER_ROWS; r++) {
        i32 k = page * OPT_UPLOADER_ROWS + r;
        if (k >= n) {
            opt_row_begin(0, 0, 0, dp(52), false);
            opt_row_end();
            continue;
        }
        const OptUploader &u = g_uploaders[k];
        ImGui::PushID(k);
        opt_find(u.name);
        opt_row_begin(0, 0, fh + dp(12) + sw, dp(52));
        ImDrawList *dl = ImGui::GetWindowDrawList();
        // The icon: the name's first letter on a disc
        ImVec2 ic(g_row.x0 + is / 2, g_row.y + g_row.h / 2);
        dl->AddCircleFilled(ic, is / 2, col32(COL_PANEL2));
        char letter[8];
        ui_first_letter(u.name, letter);
        f32 lw = text_w(g_font_bold, letter);
        opt_text_at(dl, g_font_bold, ImVec2(floorf(ic.x - lw / 2), floorf(ic.y - g_font_bold->FontSize / 2)), COL_TEXT,
                    letter, ic.x + is);
        f32 tx = g_row.x0 + is + dp(12), max_x = g_row.x1 - fh - dp(12) - sw - dp(20);
        f32 nh = g_font->FontSize, sh = g_font_small->FontSize, ty = floorf(g_row.y + (g_row.h - nh - dp(3) - sh) / 2);
        opt_text_at(dl, g_font, ImVec2(tx, ty), COL_TEXT, u.name, max_x);
        opt_text_at(dl, g_font_small, ImVec2(tx, ty + nh + dp(3)), COL_DIM, u.host, max_x);
        f32 y = opt_row_frame_y();
        ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - sw - dp(12) - fh, y));
        kit_next_tip("Remove");
        if (kit_icon_button(ICON_DELETE, "##upremove", KIT_GHOST)) {
            char stem[64];
            str_set(stem, u.stem);
            if (!link_uploader_remove(stem)) snprintf(note, sizeof note, "Couldn't delete %s's file", stem);
            else note[0] = 0;
            g_uploader_count = -1;
            log_line("options: server %s removed", stem);
            options_apply(0);
        }
        ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - sw, y));
        bool on = link_host_on(u.stem);
        if (kit_toggle("##upon", &on)) {
            link_uploader_set(u.stem, on);
            log_line("options: servers \"%s\"", c.link_uploaders);
            options_apply(0);
        }
        ImGui::PopID();
        opt_row_end();
    }
}

// The reads limit last saved, so a drag saves once, when it ends
static i32 g_read_cap_saved = -1;

// The reads limit (r2_read_cap): bucket links pause near it until the month ends. A slider of 1 to 9 million in
// steps of a million, all under R2's free 10 million, and a box for the number.
static void opt_read_cap_row()
{
    Config &c = g_app.config;
    static const i32 MAX_M = 9;
    i32 m = c.r2_read_cap / 1000000;
    m = m < 1 ? 1 : m > MAX_M ? MAX_M : m;
    f32 cw = opt_wide_w(), fh = ImGui::GetFrameHeight(), gap = dp(8), box_w = dp(92);
    f32 slider_w = cw - box_w - gap;
    opt_row_begin("Reads limit", "Free", cw, dp(52));
    f32 x = g_row.x1 - cw, y = opt_row_frame_y();
    i32 was = m;
    f32 v = (f32)m;
    ImGui::SetCursorScreenPos(ImVec2(x, floorf(y + (fh - dp(24)) / 2)));
    if (kit_slider("##readcap", &v, 1, MAX_M, slider_w, dp(24))) m = (i32)(v + 0.5f);
    bool slid = ImGui::IsItemDeactivated();
    // The number, in millions, with the M inside the box
    static char typed[16];
    static bool editing;
    if (!editing) snprintf(typed, sizeof typed, "%d", m);
    f32 pad = dp(8), unit_w = text_w(g_font, "M");
    ImVec2 box(x + slider_w + gap, y);
    ImGui::SetCursorScreenPos(box);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(pad, ImGui::GetStyle().FramePadding.y));
    ImGui::SetNextItemWidth(box_w);
    ImGui::InputText("##readcaptype", typed, sizeof typed, ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_AutoSelectAll);
    editing = ImGui::IsItemActive();
    bool typed_done = ImGui::IsItemDeactivated();
    ImGui::PopStyleVar();
    opt_text_at(ImGui::GetWindowDrawList(), g_font, ImVec2(box.x + box_w - pad - unit_w, floorf(box.y + (fh - g_font->FontSize) / 2)),
                COL_DIM, "M", box.x + box_w);
    if (typed_done) {
        i32 t = atoi(typed);
        if (t >= 1) m = t > MAX_M ? MAX_M : t;
    }
    if (m != was) c.r2_read_cap = m * 1000000;
    if ((slid || typed_done) && c.r2_read_cap != g_read_cap_saved) {
        g_read_cap_saved = c.r2_read_cap;
        log_line("options: R2 reads limit %dM", m);
        options_apply(0);
    }
    opt_row_end();
}

// A small underlined link in the dim small font at `at`; true when clicked. Greyed and not clickable unless `on`.
static bool opt_link_at(const char *id, ImVec2 at, const char *text, bool on)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 w = text_w(g_font_small, text), sh = g_font_small->FontSize;
    ImGui::SetCursorScreenPos(at);
    bool clicked = ImGui::InvisibleButton(id, ImVec2(w, sh)) && on;
    bool hot = on && ImGui::IsItemHovered();
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    u32 col = !on ? COL_FAINT : hot ? COL_TEXT : COL_DIM;
    opt_text_at(dl, g_font_small, at, col, text, at.x + w + 1);
    dl->AddLine(ImVec2(at.x, at.y + sh), ImVec2(at.x + w, at.y + sh), col32(col, 0.5f));
    return clicked;
}

// A host row's name: the host's own icon, the name (bold when `bold`) and an info icon after it that opens the
// host's page; under them `sub` when given. Takes the row's left part up to max_x.
static void opt_host_name(LinkHost host, const char *name, bool bold, const char *url, const char *sub, u32 sub_col,
                          bool dot, f32 max_x)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 lg = dp(22), x = g_row.x0;
    host_logo_draw(dl, host, ImVec2(x, floorf(g_row.y + (g_row.h - lg) / 2)), lg);
    f32 x0 = g_row.x0;
    g_row.x0 = x + lg + dp(10);
    ImFont *nf = bold ? g_font_bold : g_font;
    if (sub) opt_row_lines(name, nf, sub, sub_col, dot, max_x);
    else opt_text_at(dl, nf, ImVec2(g_row.x0, opt_row_text_y(nf)), COL_TEXT, name, max_x);
    f32 nh = nf->FontSize, sh = g_font_small->FontSize;
    f32 ty = sub ? floorf(g_row.y + (g_row.h - nh - dp(3) - sh) / 2) : opt_row_text_y(nf);
    f32 iz = g_font_small->FontSize + dp(4);
    ImVec2 at(g_row.x0 + text_w(nf, name) + dp(6), floorf(ty + (nh - iz) / 2));
    g_row.x0 = x0;
    ImGui::SetCursorScreenPos(at);
    char id[48];
    snprintf(id, sizeof id, "##hostinfo%s", name);
    if (ImGui::InvisibleButton(id, ImVec2(iz, iz))) {
        dev_click("options", name, "info");
        open_url(url);
    }
    bool hot = ImGui::IsItemHovered();
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    kit_tip("Their page, in the browser");
    dl->AddText(g_font_icon, iz, at, col32(hot ? COL_TEXT : COL_DIM), ICON_INFO);
}

// A bitrate in kbit/s as Mbps for a box: "8", "1.5", "0.25"
static void opt_mbps_text(i32 kbps, char *out, i32 cap)
{
    if (kbps % 1000 == 0) snprintf(out, cap, "%d", kbps / 1000);
    else if (kbps % 100 == 0) snprintf(out, cap, "%.1f", kbps / 1000.0);
    else snprintf(out, cap, "%.2f", kbps / 1000.0);
}

// Quality: "Use recommended", with the source of its numbers (SHARE_KBPS_DEFAULT) as a link under it, and the
// switch. Off (share_kbps_custom), the table opens under it with the player's own numbers, kept while the switch is
// on: the bitrate for each picture height at 30 and 60 fps, a box per cell in Mbps. Reset, in its slot beside the
// switch while the table's open, puts the recommended numbers in the table; dimmed while nothing differs.
static void opt_quality_table()
{
    Config &c = g_app.config;
    static char typed[6][2][16];
    static i32 editing = -1; // the cell being typed in, row * 2 + column
    f32 cw = opt_wide_w(), fh = ImGui::GetFrameHeight(), sh = g_font_small->FontSize, nh = g_font->FontSize;
    f32 reset_w = dp(72), toggle_w = kit_px(36), gap = dp(8);
    opt_find("Use recommended");
    opt_row_begin(0, 0, reset_w + gap + toggle_w, dp(52));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 ty = floorf(g_row.y + (g_row.h - nh - dp(3) - sh) / 2);
    opt_text_at(dl, g_font, ImVec2(g_row.x0, ty), COL_TEXT, "Use recommended", g_row.x1 - reset_w - gap - toggle_w - dp(20));
    if (opt_link_at("##kbpssource", ImVec2(g_row.x0, ty + nh + dp(3)), "Source: YouTube recommended upload settings")) {
        dev_click("options", "bitrate source");
        open_url("https://support.google.com/youtube/answer/1722171");
    }
    f32 fy = opt_row_frame_y();
    if (c.share_kbps_custom) {
        ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - toggle_w - gap - reset_w, fy));
        bool reset = kit_button("Reset##kbpsreset", KIT_SECONDARY, ImVec2(reset_w, 0), !share_kbps_is_default());
        kit_tip("Put the recommended numbers in the table");
        if (reset) {
            share_kbps_reset();
            editing = -1;
            log_line("options: share bitrates reset");
            options_apply(0);
        }
    }
    ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - toggle_w, fy));
    bool reco = !c.share_kbps_custom;
    if (kit_toggle("##kbpsreco", &reco)) {
        c.share_kbps_custom = !reco;
        editing = -1;
        log_line("options: share bitrates %s", reco ? "recommended" : "custom");
        options_apply(0);
    }
    opt_row_end();
    if (!c.share_kbps_custom) return;

    f32 head_h = dp(22), cell_h = fh + dp(6), pad = dp(4);
    opt_row_begin(0, 0, cw, head_h + 6 * cell_h + 2 * pad, false);
    f32 x = g_row.x1 - cw, label_w = dp(64), box_w = floorf((cw - label_w - gap) / 2);
    f32 y = g_row.y + pad;
    static const char *const heads[2] = {"30 fps", "60 fps"};
    for (i32 k = 0; k < 2; k++)
        opt_text_at(dl, g_font_small, ImVec2(x + label_w + k * (box_w + gap), y + floorf((head_h - sh) / 2)), COL_DIM,
                    heads[k], x + label_w + k * (box_w + gap) + box_w);
    y += head_h;
    f32 in_pad = dp(8), unit_w = text_w(g_font, "Mbps");
    for (i32 r = 0; r < 6; r++, y += cell_h) {
        char label[16];
        snprintf(label, sizeof label, "%dp", SHARE_KBPS_HEIGHTS[r]);
        opt_text_at(dl, g_font, ImVec2(x, y + floorf((fh - g_font->FontSize) / 2)), COL_DIM, label, x + label_w);
        for (i32 k = 0; k < 2; k++) {
            i32 cell = r * 2 + k;
            if (editing != cell) opt_mbps_text(c.share_kbps[r][k], typed[r][k], sizeof typed[r][k]);
            ImVec2 box(x + label_w + k * (box_w + gap), y);
            char id[24];
            snprintf(id, sizeof id, "##kbps%d", cell);
            ImGui::SetCursorScreenPos(box);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(in_pad, ImGui::GetStyle().FramePadding.y));
            ImGui::SetNextItemWidth(box_w);
            ImGui::InputText(id, typed[r][k], sizeof typed[r][k], ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_AutoSelectAll);
            if (ImGui::IsItemActive()) editing = cell;
            else if (editing == cell) editing = -1;
            bool done = ImGui::IsItemDeactivated();
            ImGui::PopStyleVar();
            opt_text_at(dl, g_font, ImVec2(box.x + box_w - in_pad - unit_w, floorf(box.y + (fh - g_font->FontSize) / 2)),
                        COL_DIM, "Mbps", box.x + box_w);
            if (done) {
                f64 v = atof(typed[r][k]);
                i32 kbps = (i32)(v * 1000 + 0.5);
                if (v > 0 && kbps != c.share_kbps[r][k]) {
                    share_kbps_set(r, k == 1, kbps);
                    log_line("options: share bitrate %dp %s %d kbit/s", SHARE_KBPS_HEIGHTS[r], k ? "60" : "30",
                             c.share_kbps[r][k]);
                    options_apply(0);
                }
            }
        }
    }
    opt_row_end();
}

// The Lower quality to fit setting last saved, so a drag saves once, when it ends
static i32 g_min_quality_saved = -1;

// Lower quality to fit (share_min_quality): how far under the recommended bitrate a file may go to fit the max
// size, from 100% (never) to 50% in steps of 1%, with a tick at 67% and a box for the number. The line is an
// example from the Quality table.
static void opt_min_quality_row()
{
    Config &c = g_app.config;
    i32 q = c.share_min_quality < 50 ? 50 : c.share_min_quality > 100 ? 100 : c.share_min_quality;
    char line[64];
    if (q >= 100) str_set(line, "Bigger clips go as a link");
    else snprintf(line, sizeof line, "1080p 60 can drop to %.1f Mbps", share_lowest_kbps(1920, 1080, 60, q) / 1000);
    f32 cw = opt_wide_w(), fh = ImGui::GetFrameHeight(), gap = dp(8), box_w = dp(72);
    f32 slider_w = cw - box_w - gap;
    opt_row_begin("Lower quality to fit", line, cw, dp(52));
    f32 x = g_row.x1 - cw, y = opt_row_frame_y();
    i32 was = q;
    f32 v = (f32)q;
    ImGui::SetCursorScreenPos(ImVec2(x, floorf(y + (fh - dp(24)) / 2)));
    if (kit_slider("##minquality", &v, 50, 100, slider_w, dp(24), 67)) q = (i32)(v + 0.5f);
    bool slid = ImGui::IsItemDeactivated();
    static char typed[8];
    static bool editing;
    if (!editing) snprintf(typed, sizeof typed, "%d", q);
    f32 pad = dp(8), unit_w = text_w(g_font, "%");
    ImVec2 box(x + slider_w + gap, y);
    ImGui::SetCursorScreenPos(box);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(pad, ImGui::GetStyle().FramePadding.y));
    ImGui::SetNextItemWidth(box_w);
    ImGui::InputText("##minqualitytype", typed, sizeof typed, ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_AutoSelectAll);
    editing = ImGui::IsItemActive();
    bool typed_done = ImGui::IsItemDeactivated();
    ImGui::PopStyleVar();
    opt_text_at(ImGui::GetWindowDrawList(), g_font, ImVec2(box.x + box_w - pad - unit_w, floorf(box.y + (fh - g_font->FontSize) / 2)),
                COL_DIM, "%", box.x + box_w);
    if (typed_done && typed[0]) {
        i32 t = atoi(typed);
        q = t < 50 ? 50 : t > 100 ? 100 : t;
    }
    if (q != was) c.share_min_quality = q;
    if ((slid || typed_done) && c.share_min_quality != g_min_quality_saved) {
        g_min_quality_saved = c.share_min_quality;
        log_line("options: share min quality %d%%", c.share_min_quality);
        options_apply(0);
    }
    opt_row_end();
}

// The card styles as chips, two rows across the control column; shown only when there's more than one.
static void opt_card_styles()
{
    Config &c = g_app.config;
    i32 n = embed_style_count();
    if (n < 2) return;
    i32 per = (n + 1) / 2;
    f32 cw = opt_wide_w(), gap = dp(6), fh = ImGui::GetFrameHeight(), chip_w = floorf((cw - (per - 1) * gap) / per);
    opt_row_begin("Style", "What the card shows", cw, 2 * fh + gap + dp(24));
    f32 x = g_row.x1 - cw, y = g_row.y + dp(12);
    for (i32 i = 0; i < n; i++) {
        ImGui::SetCursorScreenPos(ImVec2(x + (i % per) * (chip_w + gap), y + (i / per) * (fh + gap)));
        char label[64];
        snprintf(label, sizeof label, "%s##cardstyle%d", embed_style_name(i), i);
        if (kit_chip(label, c.embed_style == i, 0, chip_w)) {
            c.embed_style = (u8)i;
            log_line("options: card style %s", embed_style_id(i));
            options_apply(0);
        }
    }
    opt_row_end();
}

// The Cloudflare account's line: who it is and what the setup is doing. Returns its colour: green when it works,
// amber when it needs the player, dim on the way. Options' Cloudflare row and the first-run setup show the same.
static u32 r2_account_line(const R2Status &st, char *text, i32 cap)
{
    if (st.state == R2_SETUP_IDLE) snprintf(text, cap, "%s", r2_ready() ? "Set up" : "Not set up");
    else if (st.who[0] && st.state == R2_SETUP_OK) snprintf(text, cap, "%s  -  %s", st.who, st.text);
    else if (st.state == R2_SETUP_R2_OFF)
        snprintf(text, cap, "R2 is free, but it isn't activated on your account yet. Activate it with a card; you "
                            "won't be charged.");
    else snprintf(text, cap, "%s", st.text);
    return st.state == R2_SETUP_OK ? COL_OK
           : st.state == R2_SETUP_FAILED || st.state == R2_SETUP_NO_TOKEN_SCOPE || st.state == R2_SETUP_LOST ||
                   st.state == R2_SETUP_R2_OFF
               ? COL_WARN
                                                                                                             : COL_DIM;
}

// Keeps what a workers.dev subdomain may hold as the name is typed: lower-case letters, digits and dashes.
static int r2_address_filter(ImGuiInputTextCallbackData *d)
{
    ImWchar c = d->EventChar;
    if (c >= 'A' && c <= 'Z') c = (ImWchar)(c - 'A' + 'a');
    if (c == ' ' || c == '_' || c == '.') c = '-';
    d->EventChar = c;
    return !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-');
}

// The screen whose r2_account_button shows a window that opens by itself (the links' address, R2 off): the first to
// draw it while it's wanted. r2_host gives 1 to that screen, 0 to others, and -1 when the window is `open` but 4
// frames went by without that screen (setup closed, another screen): the window is dropped rather than shown over
// something else. A page sliding in skips a frame or two, which is not a stop. A host gone stale with the window shut
// just hands over to the screen drawing now.
struct R2Host {
    const char *where;
    i32         frame;
};
static i32 r2_host(R2Host *h, const char *where, bool want, bool open)
{
    i32 f = ImGui::GetFrameCount();
    if (!want) {
        h->where = 0;
        return 0;
    }
    if (h->where && f - h->frame > 4) {
        h->where = 0;
        if (open) return -1;
    }
    if (!h->where) h->where = where;
    if (strcmp(h->where, where)) return 0;
    h->frame = f;
    return 1;
}

// The page in Cloudflare's dashboard that turns R2 on: the account's R2 payment step, with R2's $0 / month; Cloudflare
// picks the account first when it isn't known.
static void r2_dashboard_url(const R2Status &st, char *url, i32 cap)
{
    if (st.account[0]) snprintf(url, cap, "https://dash.cloudflare.com/%s/r2/checkout/payment", st.account);
    else snprintf(url, cap, "https://dash.cloudflare.com/?to=/:account/r2/checkout/payment");
}

// Activate R2, `w` wide at the cursor, a primary in blue (KIT_BLUE): opens R2's checkout page (r2_dashboard_url)
static void r2_activate_button(const char *where, const R2Status &st, f32 w)
{
    char label[48];
    snprintf(label, sizeof label, "Activate R2##r2activate%s", where);
    if (kit_button(label, KIT_BLUE, ImVec2(w, 0))) {
        dev_click(where, "r2 off activate");
        char url[160];
        r2_dashboard_url(st, url, sizeof url);
        open_url(url);
    }
}

// `show cloudflare-r2-<how>` and `setup-sharing-r2-<how>`, in a test copy only, made-up states for screenshots:
// signed in, R2 off on the account; with on, an account whose R2 is on at the first check (r2_off_fake_on); with
// waiting, a sign-in waiting for Cloudflare's page in the browser; with starting, a Worker whose address doesn't
// answer yet; failed (the sign-in), offline, cferror (Cloudflare refused a step), busy, scope (no token scope).
static void r2_off_show(const char *how)
{
    if (!is_test_copy()) return;
    if (!strcmp(how, "failed") || !strcmp(how, "offline") || !strcmp(how, "cferror") || !strcmp(how, "busy") ||
        !strcmp(how, "scope")) {
        bool in = !strcmp(how, "cferror") || !strcmp(how, "busy");
        if (in) r2_signed_in_fake();
        if (!strcmp(how, "failed"))
            r2_status_set_now(R2_SETUP_FAILED, "Cloudflare didn't finish the sign-in: access_denied");
        else if (!strcmp(how, "offline")) r2_status_set_now(R2_SETUP_FAILED, "Couldn't reach Cloudflare");
        else if (!strcmp(how, "cferror"))
            r2_status_set_now(R2_SETUP_FAILED, "Couldn't put up the clip pages' Worker: Cloudflare answered 500: "
                                               "Internal server error");
        else if (!strcmp(how, "busy")) r2_status_set_now(R2_SETUP_BUSY, "Making a key for the bucket...");
        else r2_status_set_now(R2_SETUP_NO_TOKEN_SCOPE, R2_NEED_TOKENS_WRITE);
    } else if (!strcmp(how, "on")) r2_off_fake_on();
    else if (!strcmp(how, "waiting")) r2_status_set_now(R2_SETUP_WAITING, "Waiting for Cloudflare in the browser...");
    else if (!strcmp(how, "starting")) r2_status_set_now(R2_SETUP_STARTING, "Starting up your clip page...");
    else r2_status_set_now(R2_SETUP_R2_OFF, "R2 isn't activated on your account yet");
}

// The clip links' name, rekodr.<name>.workers.dev, after a sign-in's setup and from Options' Change link name: a box
// for the name inside the whole link, so the link reads as it's typed, and Use this name, which renames the account's
// subdomain (r2_address_change). A name Rekodr made up (r2_subdomain_random) starts the box empty and the button off
// until a name is typed, so it's picked on purpose; a name picked before is in the box. Cloudflare has no way to ask
// whether a name is free, so the typed name's DNS name is looked up a moment after typing stops (r2_name_ask): the
// line under the box says whether it's free, and a taken one gets up to 5 free names like it as chips, in a row kept
// either way, that fill the box. Use this name waits for a free name (or one that couldn't be looked up: renaming
// then says if it's taken). Cancel and Escape close it. From Options (`change`) it says what a new name breaks, in
// red while the box holds another name, which a reset button in the box puts back; Use this name asks once more,
// with the number of links that stop, before it renames. In setup (`pick`) Use this name hands the name to the setup
// waiting for it (r2_address_pick), the account's own name too, and Cancel stops that setup (r2_address_drop).
// `show setup-sharing-address-<how>` in a test copy: free, taken, checking, error, invalid (each with =<name> to type
// that name), or a name to type and look up
static char g_r2_address_demo[64];
static void r2_address_popup(const char *where, const R2Address &ad)
{
    static R2Host host;
    static bool focus;
    static char name[64], typed[64];
    static i64 typed_us;
    i32 here = r2_host(&host, where, ad.ask, ImGui::IsPopupOpen("r2 address"));
    if (here < 0) r2_address_ask(false);
    bool ask = ad.ask && here > 0;
    if (ask && !ImGui::IsPopupOpen("r2 address")) {
        ImGui::OpenPopup("r2 address");
        ui_wake(10); // a popup is placed and sized over its first few frames
        focus = true;
        // a name picked in setup and refused (r2_pick_refused) is in the box again
        str_set(name, ad.change && ad.want[0] ? ad.want : r2_subdomain_random(ad.sub) ? "" : ad.sub);
        if (g_r2_address_demo[0] && is_test_copy()) { // a made-up check of a typed name, for screenshots
            // <how>=<name> types that name instead
            char how[64];
            str_set(how, g_r2_address_demo);
            char *typed_name = strchr(how, '=');
            if (typed_name) *typed_name++ = 0;
            bool made_up = !strcmp(how, "free") || !strcmp(how, "taken") || !strcmp(how, "invalid") ||
                           !strcmp(how, "checking") || !strcmp(how, "error");
            str_set(name, typed_name      ? typed_name
                          : !made_up              ? how
                          : !strcmp(how, "taken")   ? "legend"
                          : !strcmp(how, "invalid") ? "legend-"
                                                    : "legend27"); // any other word: that name typed, looked up
            str_set(typed, name);
            typed_us = 0;
            if (made_up)
                r2_name_fake(name, !strcmp(how, "taken")      ? R2_NAME_TAKEN
                                   : !strcmp(how, "checking") ? R2_NAME_CHECKING
                                                              : R2_NAME_FREE);
            if (!strcmp(how, "error")) r2_address_failed_now("Couldn't reach Cloudflare");
            g_r2_address_demo[0] = 0;
        }
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (!kit_dialog_begin("r2 address")) return;
    if (!ask) {
        ImGui::CloseCurrentPopup();
        kit_dialog_end();
        return;
    }
    // As wide as the link with a name of the longest kind (63 characters) in it, where the window has room
    static const char *const LONGEST = "abcdefghijklmnopqrstuvwxyz0123456789-abcdefghijklmnopqrstuvwxyz0";
    f32 icon = g_font_icon->FontSize, mark_w = icon + dp(6) + ImGui::CalcTextSize("Available").x + dp(12);
    f32 link_w = ImGui::CalcTextSize("rekodr.").x + ImGui::CalcTextSize(".workers.dev").x +
                 ImGui::CalcTextSize(LONGEST, LONGEST + 63).x + mark_w + dp(32);
    f32 room = ImGui::GetMainViewport()->Size.x - dp(96) - 2 * ImGui::GetStyle().WindowPadding.x;
    f32 w = fmaxf(kit_px(440), fminf(link_w, room)), x0 = ImGui::GetCursorScreenPos().x, sh = g_font_small->FontSize;
    bool valid = r2_subdomain_valid(name), saving = ad.state == R2_ADDR_SAVING, mine = !strcmp(name, ad.sub);
    // The name is looked up 400 ms after typing stops
    i64 now = now_us();
    if (strcmp(typed, name)) {
        str_set(typed, name);
        typed_us = now;
    }
    bool settled = now - typed_us >= 400000;
    if (!settled) ui_wake();
    if (!r2_name_faked(name)) r2_name_ask(valid && !mine && settled ? name : "");
    R2NameCheck nc = r2_name_check(name);
    // A name that couldn't be looked up (no connection yet) is looked up again every 5 s, and at Try again
    if (nc.state == R2_NAME_UNKNOWN) {
        if (now - nc.at_us >= 5000000) r2_name_again();
        ui_wake();
    }
    kit_heading("Name your clip links");
    ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_DIM));
    ImGui::PushTextWrapPos(x0 + w - ImGui::GetWindowPos().x);
    ImGui::TextUnformatted("This is in every clip link you share. Pick something you're happy for friends to see.");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    // What the check says about the typed name, shown in the box and, when there's more to say, under it
    enum { SAY_NONE, SAY_CHECKING, SAY_FREE, SAY_TAKEN, SAY_UNKNOWN } is = SAY_NONE;
    if (name[0] && valid && !mine && ad.state != R2_ADDR_FAILED)
        is = nc.state == R2_NAME_FREE      ? SAY_FREE
             : nc.state == R2_NAME_TAKEN   ? SAY_TAKEN
             : nc.state == R2_NAME_UNKNOWN ? SAY_UNKNOWN
                                           : SAY_CHECKING;
    // One bordered box holding the link: "rekodr.", then the name's box from there to where ".workers.dev" fits, and
    // ".workers.dev" drawn right after the name; a name too long for its box scrolls inside it. At the right end, kept
    // free either way: a spinner while the name is looked up, then Available or Taken, the border tinted to match.
    bool enter;
    {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const char *head = "rekodr.", *tail = ".workers.dev", *hint = "your-name";
        f32 fh = ImGui::GetFrameHeight() + dp(6), pad = dp(12);
        ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + w, a.y + fh);
        bool active = ImGui::GetActiveID() == ImGui::GetID("##r2addrname");
        u32 tint = is == SAY_FREE ? COL_ACCENT : is == SAY_TAKEN ? COL_RED : COL_LINE;
        dl->AddRectFilled(a, b, col32(COL_HOVER), dp(6));
        dl->AddRect(a, b, col32(tint), dp(6), 0, dp(1));
        f32 hw = ImGui::CalcTextSize(head).x, tw = ImGui::CalcTextSize(tail).x;
        f32 ty = floorf(a.y + (fh - g_font->FontSize) / 2), my = a.y + fh / 2;
        dl->AddText(ImVec2(a.x + pad, ty), col32(COL_DIM), head);
        f32 reset_w = ad.change ? ImGui::GetFrameHeight() + dp(6) : 0;
        f32 nx = a.x + pad + hw, nw = b.x - pad - mark_w - reset_w - tw - nx;
        ImGui::SetCursorScreenPos(ImVec2(nx, floorf(a.y + (fh - ImGui::GetFrameHeight()) / 2)));
        ImGui::SetNextItemWidth(nw);
        if (focus) ImGui::SetKeyboardFocusHere();
        focus = false;
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, ImGui::GetStyle().FramePadding.y));
        enter = ImGui::InputTextWithHint("##r2addrname", hint, name, sizeof name,
                                         ImGuiInputTextFlags_CallbackCharFilter | ImGuiInputTextFlags_EnterReturnsTrue,
                                         r2_address_filter);
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        f32 shown = ImGui::CalcTextSize(name[0] ? name : hint).x;
        dl->AddText(ImVec2(nx + fminf(shown + dp(1), nw), ty), col32(COL_DIM), tail);
        if (is == SAY_CHECKING) {
            f32 r = floorf(icon / 2) - dp(1), a0 = (f32)fmod(ImGui::GetTime() * 5.0, 2 * IM_PI);
            ImVec2 c(floorf(b.x - pad - r), floorf(my));
            dl->AddCircle(c, r, col32(COL_DIM, 0.35f), 24, dp(1.5f));
            dl->PathArcTo(c, r, a0, a0 + IM_PI * 0.7f, 16);
            dl->PathStroke(col32(COL_ACCENT), 0, dp(1.5f));
            ui_wake();
        } else if (is == SAY_FREE || is == SAY_TAKEN) {
            bool free = is == SAY_FREE;
            const char *glyph = free ? ICON_CHECK : ICON_CLOSE, *word = free ? "Available" : "Taken";
            u32 col = free ? COL_ACCENT : COL_RED;
            f32 ww = ImGui::CalcTextSize(word).x, wx = b.x - pad - ww;
            dl->AddText(ImVec2(wx, ty), col32(col), word);
            ImVec2 gs = g_font_icon->CalcTextSizeA(icon, FLT_MAX, 0, glyph);
            dl->AddText(g_font_icon, icon, ImVec2(floorf(wx - dp(6) - gs.x), floorf(my - gs.y / 2)), col32(col), glyph);
        }
        // From Options, once the box holds another name: the reset button, left of the check's room, puts the
        // links' name now back
        bool reset = false;
        if (ad.change && !mine && !saving) {
            ImGui::SetCursorScreenPos(ImVec2(b.x - pad - mark_w - reset_w, floorf(my - ImGui::GetFrameHeight() / 2)));
            kit_next_tip("Back to your links' name now");
            reset = kit_icon_button(ICON_UNDO, "##r2addrreset", KIT_GHOST);
            if (reset) {
                dev_click(where, "r2 address reset");
                str_set(name, ad.sub);
                focus = true;
            }
        }
        // A click anywhere else in the box goes to the name
        ImGui::SetCursorScreenPos(a);
        if (!active && !reset && ImGui::IsMouseHoveringRect(a, b) && ImGui::IsMouseClicked(0)) focus = true;
        ImGui::Dummy(ImVec2(w, fh - ImGui::GetStyle().ItemSpacing.y));
    }
    // Use this name: to the setup waiting for it, or a rename
    bool retry = false;
    auto use_name = [&]() {
        if (ad.change && !retry && ad.links > 0) { // links shared under the name now stop: asked once more
            dev_click(where, "r2 address use (asks)");
            ImGui::OpenPopup("r2 address sure");
            return;
        }
        dev_click(where, retry ? "r2 address save again" : "r2 address use");
        if (ad.pick) r2_address_pick(name);
        else r2_address_change(name);
    };
    // One row under it, its room kept either way, used only when there's more to say: what a name may hold while the
    // box is empty, why a name can't be used, a check or a rename that couldn't be done with Try again, or for a
    // taken name free names like it as chips, a click putting one in the box
    {
        const char *say = "";
        u32 col = COL_WARN;
        bool check_again = false, save_again = false;
        if (ad.state == R2_ADDR_FAILED && ad.why[0]) say = ad.why, save_again = ad.retry && valid;
        else if (!name[0]) say = "Lower-case letters, digits and dashes", col = COL_DIM;
        else if (!valid) say = "Letters, digits and dashes, not starting or ending with a dash";
        else if (is == SAY_UNKNOWN) say = "Couldn't check the name", check_again = settled;
        f32 fh = ImGui::GetFrameHeight(), y = ImGui::GetCursorScreenPos().y, x = x0;
        if (say[0]) {
            ImGui::GetWindowDrawList()->AddText(g_font_small, sh, ImVec2(x0, floorf(y + (fh - sh) / 2)), col32(col),
                                                say);
            x += text_w(g_font_small, say) + dp(10);
        }
        if (check_again || save_again) {
            ImGui::SetCursorScreenPos(ImVec2(x, y));
            if (kit_chip("Try again##r2nameagain", false)) {
                if (save_again) {
                    retry = true;
                    use_name();
                } else {
                    dev_click(where, "r2 address check again");
                    r2_name_again();
                }
            }
        }
        if (is == SAY_TAKEN && settled)
            for (i32 i = 0; i < nc.idea_count; i++) {
                char label[80];
                snprintf(label, sizeof label, "%s##r2idea%d", nc.ideas[i], i);
                f32 cw = ImGui::CalcTextSize(nc.ideas[i]).x + dp(24);
                if (x + cw > x0 + w) break;
                ImGui::SetCursorScreenPos(ImVec2(x, y));
                if (kit_chip(label, false, 0, cw)) {
                    dev_click(where, "r2 address idea");
                    str_set(name, nc.ideas[i]);
                    focus = true;
                }
                x += cw + dp(6);
            }
        ImGui::SetCursorScreenPos(ImVec2(x0, y));
        ImGui::Dummy(ImVec2(w, fh));
    }
    // From Options: what a new name breaks
    if (ad.change) {
        char lines[2][200] = {};
        snprintf(lines[0], sizeof lines[0], "%s already shared stop working: workers.dev doesn't send old names on.",
                 ad.links == 1 ? "The 1 link" : ad.links > 1 ? "Links" : "Links you've");
        if (ad.others > 0)
            snprintf(lines[1], sizeof lines[1], "%d other Worker%s on this account move to the new name too.",
                     ad.others, ad.others == 1 ? "" : "s");
        else if (ad.others < 0) str_set(lines[1], "Any other Workers on this account move to the new name too.");
        ImGui::PushStyleColor(ImGuiCol_Text, rgb(mine ? COL_WARN : COL_RED));
        ImGui::PushTextWrapPos(x0 + w - ImGui::GetWindowPos().x);
        for (const char *l : lines)
            if (l[0]) ImGui::TextUnformatted(l);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    bool can = valid && !saving && ((ad.pick && mine) || (!mine && settled && (nc.state == R2_NAME_FREE ||
                                                                              nc.state == R2_NAME_UNKNOWN ||
                                                                              ad.state == R2_ADDR_FAILED)));
    // Cancel (and Escape) closes it: in setup the setup waiting for the name stops, and the page is as it was
    f32 bw2 = dp(140);
    ImGui::SetCursorScreenPos(ImVec2(x0 + w - 2 * bw2 - dp(8), ImGui::GetCursorScreenPos().y));
    bool cancel = kit_button("Cancel##r2addr", KIT_SECONDARY, ImVec2(bw2, 0), !saving);
    kit_outline_item();
    bool sure_open = ImGui::IsPopupOpen("r2 address sure");
    if (cancel || (!saving && !sure_open && ImGui::IsKeyPressed(ImGuiKey_Escape, false))) {
        dev_click(where, "r2 address cancel");
        if (ad.pick) r2_address_drop();
        else r2_address_ask(false);
    }
    ImGui::SameLine(0, dp(8));
    bool use = kit_button(saving ? "Saving...##r2addr" : "Use this name##r2addr", KIT_PRIMARY, ImVec2(bw2, 0), can);
    if (use || (enter && can && !sure_open)) use_name();
    if (saving) ui_wake();
    // The second ask, from Options: how many shared links stop. Use this name renames, Cancel goes back to the name.
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (kit_dialog_begin("r2 address sure")) {
        char sure[200];
        snprintf(sure, sizeof sure,
                 "Are you sure? %d shared link%s will stop working because you're changing the name.", ad.links,
                 ad.links == 1 ? "" : "s");
        f32 sw = kit_px(420), sx = ImGui::GetCursorScreenPos().x;
        ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_RED));
        ImGui::PushTextWrapPos(sx + sw - ImGui::GetWindowPos().x);
        ImGui::TextUnformatted(sure);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(sw, kit_px(8)));
        i32 r = kit_dialog_pair("Use this name", KIT_DANGER, sx + sw);
        if (r > 0) {
            dev_click(where, "r2 address use");
            r2_address_change(name);
            ImGui::CloseCurrentPopup();
        } else if (r < 0 || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            dev_click(where, "r2 address sure cancel");
            ImGui::CloseCurrentPopup();
        }
        kit_dialog_end();
    }
    kit_dialog_end();
}

// Cloudflare's mark and `words` in the middle of the primary button just drawn, as its text.
static void r2_button_logo(const char *words)
{
    ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 lg = floorf((b.y - a.y) * 0.62f), gap = dp(8), tw = text_w(g_font_bold, words), my = (a.y + b.y) / 2;
    f32 x = floorf((a.x + b.x - lg - gap - tw) / 2);
    host_logo_draw(dl, HOST_R2, ImVec2(x, floorf(my - lg / 2)), lg);
    dl->AddText(g_font_bold, g_font_bold->FontSize, ImVec2(x + lg + gap, floorf(my - g_font_bold->FontSize / 2)),
                col32(COL_BG), words);
}

// Cloudflare links' beta notice: a "Beta" tag, and its line beside it in small dim text, wrapped in `w` from `p`.
// Shown on the Cloudflare card in Options and under setup's sign-in, where links are turned on, and nowhere else.
static const char R2_BETA_LINE[] = "Cloudflare links are in beta. " APP_NAME " is built to keep you within Cloudflare's "
                                   "free tier, so sharing should cost you nothing. While we're still testing, we can't "
                                   "promise that a bug won't cause a charge on your Cloudflare account.";
static f32 r2_beta_text_w(f32 w) { return fmaxf(dp(80), w - opt_pill_w("Beta") - dp(8)); }
static f32 r2_beta_h(f32 w)
{
    f32 sh = g_font_small->FontSize;
    return fmaxf(dp(18), g_font_small->CalcTextSizeA(sh, FLT_MAX, r2_beta_text_w(w), R2_BETA_LINE).y);
}
static void r2_beta_note(ImDrawList *dl, ImVec2 p, f32 w)
{
    f32 sh = g_font_small->FontSize, tw = r2_beta_text_w(w);
    opt_pill(dl, ImVec2(p.x, p.y + floorf(sh / 2) + dp(1)), "Beta", 0x3a2e14, COL_WARN);
    dl->AddText(g_font_small, sh, ImVec2(p.x + w - tw, p.y), col32(COL_DIM), R2_BETA_LINE, 0, tw);
}

static void options_show_service(); // below

// The account's one button, `w` wide at the cursor: signs in (`sign_in` its words, straight to Cloudflare's page in
// the browser, with the budget alert; `logo` puts Cloudflare's mark before them), Cancel while the browser is out
// (a tab closed before the sign-in ends never comes back), or signs out. `where` names the screen in the log. In
// `setup`, never Sign out: while it connects the button is off and says so (the name window opens over it as soon
// as R2 is on), and a failed one can sign in again.
static void r2_account_button(const char *where, const char *sign_in, f32 w, bool logo = false, bool setup = false)
{
    R2Status st = r2_status();
    bool signed_in = r2_signed_in(), has = r2_has_key(), waiting = st.state == R2_SETUP_WAITING;
    char label[64];
    if (waiting) {
        bool cancel = kit_button("Cancel##r2main", KIT_SECONDARY, ImVec2(w, 0));
        kit_outline_item(); // setup's card under it is raised to a secondary button's colour
        if (cancel) {
            dev_click(where, "r2 sign-in cancel");
            r2_sign_in_cancel();
        }
    } else if (st.state == R2_SETUP_R2_OFF) {
        r2_activate_button(where, st, w);
    } else if (st.state == R2_SETUP_NO_TOKEN_SCOPE || st.state == R2_SETUP_LOST || (!signed_in && !has)) {
        bool again = signed_in || has || st.state == R2_SETUP_NO_TOKEN_SCOPE || st.state == R2_SETUP_LOST;
        const char *words = again ? "Sign in again" : sign_in;
        snprintf(label, sizeof label, "%s##r2main", logo ? "" : words);
        if (kit_button(label, KIT_PRIMARY, ImVec2(w, 0))) {
            dev_click(where, "r2 sign in");
            r2_keyless_sign_in();
        }
        if (logo) r2_button_logo(words);
    } else if (st.state == R2_SETUP_FAILED && !strcmp(st.text, R2_TOO_OLD) && update_status(label, sizeof label)) {
        // no Worker in the feed reads this app's pages: the update waiting is the way on
        if (kit_button("Update##r2main", KIT_PRIMARY, ImVec2(w, 0))) {
            dev_click(where, "r2 update for the clip pages");
            update_apply(true);
        }
    } else if (st.state == R2_SETUP_FAILED && !strcmp(st.text, R2_NEEDS_SERVICE)) {
        if (kit_button("Turn it on##r2main", KIT_PRIMARY, ImVec2(w, 0))) {
            dev_click(where, "r2 to the service switch");
            options_show_service();
        }
    } else if (setup) { // idle: a setup stopped at its name window (r2_address_drop), the button as before it
        bool failed = st.state == R2_SETUP_FAILED, idle = st.state == R2_SETUP_IDLE;
        const char *words = failed ? "Sign in again" : idle ? sign_in : "Connecting...";
        snprintf(label, sizeof label, "%s##r2main", idle && logo ? "" : words);
        if (kit_button(label, KIT_PRIMARY, ImVec2(w, 0), failed || idle)) {
            dev_click(where, "r2 sign in");
            r2_sign_in(true);
        }
        if (idle && logo) r2_button_logo(words);
    } else {
        kit_next_tip("This PC stops sharing. Links keep playing: pause or delete them first to stop them");
        bool out = kit_button("Sign out##r2main", KIT_SECONDARY, ImVec2(w, 0));
        kit_outline_item();
        if (out) {
            log_line("%s: R2 sign out", where);
            r2_sign_out();
        }
    }
    r2_address_popup(where, r2_address());
    if (st.state == R2_SETUP_BUSY || waiting) ui_wake();
}

// A storage service's card, one per service under STORAGE at the end of Integrations, so opening or closing one
// moves nothing above it. Its head row: a chevron (once the player is signed in), the service's mark and name with
// its info link, the account line when there's one, and `right_w` at the right end for the service's buttons, where
// the cursor is left. Signed in, a click on the head opens or closes the card (*open). Returns whether its rows
// show; the caller draws its buttons, calls opt_row_end, then its rows if so, then opt_card_end.
static bool opt_storage_head(const char *id, LinkHost host, const char *name, const char *url, const char *line,
                             u32 line_col, bool signed_in, bool *open, f32 right_w)
{
    opt_card_begin();
    opt_find(name);
    opt_row_begin(0, 0, right_w, dp(60));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 cz = dp(14), slot = cz + dp(14), end = g_row.x1 - right_w - dp(20);
    bool shown = signed_in && (*open || g_search.on);
    if (signed_in) {
        ImGui::SetCursorScreenPos(ImVec2(g_row.x0, g_row.y));
        ImGui::PushID(id);
        if (ImGui::InvisibleButton("##storagehead", ImVec2(fmaxf(1, end - g_row.x0), g_row.h))) {
            *open = !*open;
            dev_click("options", name, *open ? "open" : "closed");
        }
        ImGui::PopID();
        bool hot = ImGui::IsItemHovered();
        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        dl->AddText(g_font_icon, cz, ImVec2(g_row.x0, floorf(g_row.y + (g_row.h - cz) / 2)), col32(hot ? COL_TEXT : COL_DIM),
                    *open ? ICON_CHEVRON_UP : ICON_DOWN);
    }
    f32 x0 = g_row.x0;
    g_row.x0 += slot;
    opt_host_name(host, name, true, url, line, line_col, line_col != COL_DIM, end);
    g_row.x0 = x0;
    ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - right_w, opt_row_frame_y()));
    return shown;
}

// Cloudflare: the player's own R2 storage bucket. Signed out, its card is the sign-in button and the beta notice under
// it. Signed in, the head has Sign out (Cancel while the browser is out), and the card opens to the space, the
// month's reads, today's page requests, the link name, clip page updates and, last, the Advanced rows: the reads
// limit, links as pages or files, Change link name, Set up again and Reinstall Worker.
// The links' name, rekodr.<name>.workers.dev; changed in the Advanced rows
static void opt_link_name_row()
{
    const char *url = g_app.config.r2_public_url;
    bool named = r2_ready() && r2_link_name(url)[0];
    opt_row_begin("Link name", named ? url + 8 : "Not set up", 0);
    opt_row_end();
}

// The Advanced rows' buttons: a row with the button's words on its right. True when pressed.
static bool opt_r2_button_row(const char *name, const char *sub, const char *words, const char *id, KitKind kind,
                              bool enabled)
{
    f32 bw = text_w(g_font, words) + dp(32);
    opt_row_begin(name, sub, bw);
    char label[96];
    snprintf(label, sizeof label, "%s%s", words, id);
    bool pressed = kit_button(label, kind, ImVec2(bw, 0), enabled);
    kit_outline_item();
    opt_row_end();
    return pressed;
}

static void opt_pcs_rows(bool drop);

// Cloudflare's Advanced rows, under the Advanced link
static void opt_r2_advanced_rows(const R2Status &st, bool in)
{
    Config &c = g_app.config;
    bool waiting = st.state == R2_SETUP_WAITING;
    opt_read_cap_row();
    // The address window as a change, which says what a new name stops (r2_address_change_open). Links on a domain of
    // the player's own have no such name: the button is off.
    bool named = r2_ready() && r2_link_name(c.r2_public_url)[0];
    if (opt_r2_button_row("Change link name", "Links made before stop working", "Change link name", "##r2linkname",
                          KIT_SECONDARY, named)) {
        dev_click("options", "r2 change link name");
        r2_address_change_open();
    }
    if (opt_r2_button_row("Set up again", "Puts the bucket and the clip page's Worker back as Rekodr sets them up",
                          "Set up again", "##r2again", KIT_SECONDARY,
                          in && st.state != R2_SETUP_BUSY && st.state != R2_SETUP_NO_TOKEN_SCOPE && !waiting)) {
        log_line("options: R2 set up again");
        r2_setup_again();
    }
    if (opt_r2_button_row("Reinstall Worker", "Puts the clip pages' Worker up again: the bucket, clips and links stay",
                          "Reinstall", "##r2reinstall2", KIT_SECONDARY,
                          r2_ready() && st.state != R2_SETUP_BUSY && !waiting)) {
        dev_click("options", "r2 reinstall");
        ImGui::OpenPopup("r2 reinstall");
    }
    opt_pcs_rows(true);
}

// Reinstall Worker: a sign-in that sets up again and puts the clip pages' Worker up again (r2_sign_in with
// reinstall). The bucket, its clips and the links stay; the confirm says so in one line.
static void opt_reinstall_popup()
{
    ImGui::SetNextWindowSize(ImVec2(kit_px(520), 0));
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!kit_modal_begin("r2 reinstall", 18)) return;
    kit_heading("Reinstall Worker");
    ImGui::Dummy(ImVec2(0, dp(4)));
    f32 w = ImGui::GetContentRegionAvail().x, bw = dp(120);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + w);
    ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_DIM));
    ImGui::TextUnformatted("Signs in to Cloudflare and puts the clip pages' Worker up again. Your bucket, clips and "
                           "links stay.");
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, dp(14)));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + w - bw * 2 - dp(8));
    if (kit_button("Cancel##r2re", KIT_SECONDARY, ImVec2(bw, 0))) {
        dev_click("options", "r2 reinstall cancel");
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine(0, dp(8));
    if (kit_button("Reinstall##r2re", KIT_PRIMARY, ImVec2(bw, 0))) {
        log_line("options: R2 reinstall the Worker");
        r2_sign_in(false, 0, true);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// The clip pages' Worker, in view only while it isn't answering right (g_r2.worker_bad): the line in amber, with
// its Reinstall Worker button (opt_reinstall_popup).
static void opt_worker_row()
{
    if (!r2_ready() || !g_r2.worker_bad) return;
    R2Status st = r2_status();
    opt_warn("Your clip pages' Worker isn't answering right");
    if (opt_r2_button_row("Clip pages' Worker", R2_WORKER_NAME, "Reinstall Worker", "##r2reinstall", KIT_SECONDARY,
                          st.state != R2_SETUP_BUSY && st.state != R2_SETUP_WAITING)) {
        dev_click("options", "r2 reinstall");
        ImGui::OpenPopup("r2 reinstall");
    }
}

// The PCs sharing to this Cloudflare, one upload key each (the Worker's /_keys), read when the rows first show. With
// `drop` (the Advanced rows), each other PC with its Drop button instead, which takes its key away: it can't share
// until it signs in again.
static void opt_pcs_rows(bool drop)
{
    if (!r2_ready()) return;
    static R2Pc pcs[R2_PCS_MAX];
    AcquireSRWLockShared(&g_r2.lock);
    i8 state = g_r2.pcs_state;
    i32 n = g_r2.pc_count;
    memcpy(pcs, g_r2.pcs, sizeof pcs);
    ReleaseSRWLockShared(&g_r2.lock);
    if (!state) r2_pcs_read();
    f32 bw = text_w(g_font, "Retry") + dp(32);
    if (state != 2 && drop) return;
    if (state != 2) {
        opt_row_begin("PCs sharing", state < 0 ? "Couldn't read them" : "Reading...", bw);
        if (state < 0 && kit_button("Retry##r2pcs", KIT_SECONDARY, ImVec2(bw, 0))) r2_pcs_read();
        opt_row_end();
        return;
    }
    bool first = true;
    for (i32 i = 0; i < n; i++) {
        char sub[120];
        if (pcs[i].me) snprintf(sub, sizeof sub, "%s, this PC", pcs[i].name);
        else snprintf(sub, sizeof sub, "%s, last used %s", pcs[i].name, pcs[i].used[0] ? pcs[i].used : "never");
        if (!drop) {
            opt_row_begin(i ? "" : "PCs sharing", sub, 0);
            opt_row_end();
            continue;
        }
        if (pcs[i].me) continue;
        ImGui::PushID(i);
        if (opt_r2_button_row(first ? "Drop a PC" : "", sub, "Drop", "##r2pcdrop", KIT_SECONDARY, true)) {
            dev_click("options", "r2 drop pc");
            log_line("options: R2 drop the key of PC %s", pcs[i].id);
            r2_pcs_read(pcs[i].id);
        }
        ImGui::PopID();
        first = false;
    }
}

static void opt_storage_cloudflare()
{
    Config &c = g_app.config;
    static bool open = true, advanced;
    if (g_opt_show_r2) { // "show cloudflare": scrolled to here, open, with the Advanced rows out, once
        open = advanced = true;
        ImGui::SetScrollHereY(0);
        g_opt_show_r2 = false;
    }
    R2Status st = r2_status();
    bool in = r2_signed_in() || r2_has_key();
    f32 mw = text_w(g_font_bold, "Sign in with Cloudflare") + dp(36), right = mw;
    char text[400];
    u32 col = r2_account_line(st, text, sizeof text);
    bool quiet = st.state == R2_SETUP_IDLE; // "Set up" or "Not set up": the card says that already
    bool rows = opt_storage_head("r2", HOST_R2, "Cloudflare", "https://developers.cloudflare.com/r2/pricing/",
                                 quiet ? 0 : text, col, in, &open, right);
    f32 y = opt_row_frame_y();
    ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - mw, y));
    r2_account_button("options", "Sign in with Cloudflare", mw);
    opt_row_end();
    // The beta notice, under the head whether the card is open or closed, so opening it moves nothing
    {
        f32 nw = g_card.w - 2 * dp(OPT_PAD), nh = r2_beta_h(nw);
        opt_row_begin(0, 0, 0, nh + dp(24));
        r2_beta_note(ImGui::GetWindowDrawList(), ImVec2(g_row.x0, g_row.y + dp(12)), g_row.x1 - g_row.x0);
        opt_row_end();
    }
    if (rows) {
        opt_space_row();
        opt_stop_row();
        opt_reads_row();
        opt_pages_row();
        opt_link_name_row();
        opt_worker_row();
        opt_pcs_rows(false);
        // Last in the card, so opening it moves nothing above: the Advanced rows. The link has a slot as wide as
        // its longer wording, so it doesn't move when clicked.
        opt_row_begin(0, 0, 0, dp(36));
        {
            const char *link = advanced ? "Hide advanced" : "Advanced";
            f32 lw = text_w(g_font_small, link);
            ImVec2 at(g_row.x0, floorf(g_row.y + (g_row.h - g_font_small->FontSize) / 2));
            ImGui::SetCursorScreenPos(at);
            if (ImGui::InvisibleButton("##r2advanced", ImVec2(lw, g_font_small->FontSize))) advanced = !advanced;
            bool hot = ImGui::IsItemHovered();
            if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImDrawList *dl = ImGui::GetWindowDrawList();
            opt_text_at(dl, g_font_small, at, hot ? COL_TEXT : COL_DIM, link, g_row.x1);
            dl->AddLine(ImVec2(at.x, at.y + g_font_small->FontSize), ImVec2(at.x + lw, at.y + g_font_small->FontSize),
                        col32(hot ? COL_TEXT : COL_DIM, 0.5f));
        }
        opt_row_end();
        if (advanced) opt_r2_advanced_rows(st, in);
        opt_reinstall_popup();
    }
    opt_card_end();
}

static void options_sharing()
{
    Config &c = g_app.config;
    {
        ImVec2 top = ImGui::GetCursorScreenPos();
        f32 full = ImGui::GetContentRegionAvail().x, sz = g_font_small->FontSize + dp(4);
        opt_section("SHARING");
        ImVec2 back = ImGui::GetCursorScreenPos(), at(top.x + full - sz - dp(4), top.y - dp(2));
        ImGui::SetCursorScreenPos(at);
        if (ImGui::InvisibleButton("##sharinghelp", ImVec2(sz, sz))) {
            dev_click("options", "sharing help");
            g_help_jump = "SHARING";
            g_app.ui.help_open = true;
        }
        bool hot = ImGui::IsItemHovered();
        kit_tip("How sharing works, in Help");
        ImGui::GetWindowDrawList()->AddText(g_font_icon, sz, at, col32(hot ? COL_TEXT : COL_DIM), ICON_INFO);
        ImGui::SetCursorScreenPos(back);
    }
    opt_card_begin();
    // The largest file Share sends: five sizes and Custom as chips across the control column. Picking Custom turns
    // that chip into its number box, the same size, so nothing moves.
    {
        static const f32 sizes[] = {20, 50, 100, 500, 1024};
        static bool custom;
        i32 n = (i32)COUNT(sizes), at = -1;
        for (i32 i = 0; i < n; i++)
            if (fabsf(c.share_max_mb - sizes[i]) < 0.5f) at = i;
        if (at < 0) custom = true;
        f32 cw = opt_wide_w(), gap = dp(6), chip_w = floorf((cw - n * gap) / (n + 1));
        opt_row_begin("Max file size", 0, cw);
        f32 x = g_row.x1 - cw, y = opt_row_frame_y();
        for (i32 i = 0; i <= n; i++) {
            ImGui::SetCursorScreenPos(ImVec2(x + i * (chip_w + gap), y));
            if (i == n && custom) {
                ImGui::SetNextItemWidth(chip_w);
                if (ImGui::InputFloat("##sharemax", &c.share_max_mb, 0, 0, "%.0f MB")) {
                    c.share_max_mb = c.share_max_mb < 1 ? 1 : c.share_max_mb > 100000 ? 100000 : c.share_max_mb;
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    log_line("options: share max %g MB", c.share_max_mb);
                    options_apply(0);
                }
                continue;
            }
            char label[32];
            if (i < n) {
                share_size_label(sizes[i], label, sizeof label);
                snprintf(label + strlen(label), sizeof label - strlen(label), "##max%d", i);
            } else snprintf(label, sizeof label, "Custom##maxc");
            if (kit_chip(label, i < n && !custom && at == i, 0, chip_w)) {
                custom = i == n;
                if (i < n) c.share_max_mb = sizes[i];
                log_line("options: share max %s", custom ? "custom" : label);
                options_apply(0);
            }
        }
        opt_row_end();
    }

    // Share raw file's own switch, apart from game detection: the service only introduces the two PCs
    if (opt_row_toggle("Share raw file", "Sends " APP_NAME "'s service the file's name and size and a PIN check, and once the PIN is right both PCs' connection details. The clip goes PC to PC. Off stops the links you have",
                       "##rawshare", &c.raw_share)) {
        log_line("options: share raw file %s", c.raw_share ? "on" : "off");
        options_apply(0);
    }
    // Share raw file's upload limit: Auto, the steps and none, as chips across the control column; greyed with it off
    ImGui::BeginDisabled(!c.raw_share);
    {
        i32 n = (i32)COUNT(RAW_UPLOAD_STEPS) + 2;
        f32 cw = opt_wide_w(), gap = dp(6), chip_w = floorf((cw - (n - 1) * gap) / n);
        opt_row_begin("Raw file upload", "How fast Share raw file sends. Auto stays under your connection's speed, "
                      "and halves while a game records", cw);
        f32 x = g_row.x1 - cw, y = opt_row_frame_y();
        for (i32 i = 0; i < n; i++) {
            i32 v = i == 0 ? 0 : i == n - 1 ? -1 : RAW_UPLOAD_STEPS[i - 1];
            char label[32];
            if (i == 0) str_set(label, "Auto##rawup");
            else if (i == n - 1) str_set(label, "No limit##rawup");
            else snprintf(label, sizeof label, "%d Mbps##rawup%d", v, i);
            ImGui::SetCursorScreenPos(ImVec2(x + i * (chip_w + gap), y));
            if (kit_chip(label, c.raw_upload == v, 0, chip_w)) {
                c.raw_upload = v;
                log_line("options: raw file upload %d", v);
                options_apply(0);
            }
        }
        opt_row_end();
    }
    ImGui::EndDisabled();

    opt_quality_table();
    opt_min_quality_row();

    opt_uploader_rows();

    opt_card_end();

    // A link's card in Discord: how it looks
    opt_section("LINK CARD");
    opt_card_begin();
    // The small copy a link's card plays: four sizes and Custom as chips across the control column, as Max file size
    // has them. Picking Custom turns that chip into its number box, the same size, so nothing moves.
    {
        static const f32 sizes[] = {50, 100, 200, SOCIAL_COPY_MAX_MB};
        static bool custom;
        i32 n = (i32)COUNT(sizes), at = -1;
        for (i32 i = 0; i < n; i++)
            if (fabsf(c.social_copy_mb - sizes[i]) < 0.5f) at = i;
        if (at < 0) custom = true;
        f32 cw = opt_wide_w(), gap = dp(6), chip_w = floorf((cw - n * gap) / (n + 1));
        opt_row_begin("Card video size", "The copy the card plays when the clip is bigger. Up to 1 GB", cw);
        f32 x = g_row.x1 - cw, y = opt_row_frame_y();
        for (i32 i = 0; i <= n; i++) {
            ImGui::SetCursorScreenPos(ImVec2(x + i * (chip_w + gap), y));
            if (i == n && custom) {
                ImGui::SetNextItemWidth(chip_w);
                if (ImGui::InputFloat("##socialmb", &c.social_copy_mb, 0, 0, "%.0f MB"))
                    c.social_copy_mb = social_copy_clamp(c.social_copy_mb);
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    log_line("options: card video %g MB", c.social_copy_mb);
                    options_apply(0);
                }
                continue;
            }
            char label[32];
            if (i < n) {
                share_size_label(sizes[i], label, sizeof label);
                snprintf(label + strlen(label), sizeof label - strlen(label), "##social%d", i);
            } else snprintf(label, sizeof label, "Custom##socialc");
            if (kit_chip(label, i < n && !custom && at == i, 0, chip_w)) {
                custom = i == n;
                if (i < n) c.social_copy_mb = sizes[i];
                log_line("options: card video %s", custom ? "custom" : label);
                options_apply(0);
            }
        }
        opt_row_end();
    }
    opt_card_styles();
    opt_card_end();

    opt_section("STORAGE");
    opt_storage_cloudflare();
}

// Auto markers: a card for each game that opens and closes. Its header: a chevron, its box art, its name and a
// status line, how many of its events are ticked, and its switch on the right. Open, its event ticks sit in columns
// under the name, and its extras under them; they grey while the game is off and keep their ticks. Which cards are
// open is saved (am_open).
struct AmChoice { u32 bit; const char *label; };
static const f32 AM_ART_W = 64, AM_ART_H = 96, AM_PAD = 14, AM_HEAD_H = 124;
static ImVec2 g_am_row;
static bool g_am_row_open;
static f32 g_am_row_alpha;
static f32 g_am_text_end; // the right edge of what a row puts in its body
static f32 g_am_grid_x, g_am_grid_w; // the page's tick grid: where its first column starts, and a column's width

// How Auto markers knows a game is on this PC: an exe Apps has heard (or, for a token with a \ in it, a part of the
// path it was heard from), or its Steam app in a Steam library.
struct AmFind { const char *key, *exes; u32 steam; };
static const AmFind AM_FIND[] = {
    {"cs2", "cs2.exe", 730},
    {"dota2", "dota2.exe", 570},
    {"lol", "league of legends.exe|leagueclient.exe", 0},
    {"minecraft", "minecraft.exe|javaw.exe|minecraftlauncher.exe", 0},
    {"poe", "\\path of exile\\", 238960},
    {"poe2", "\\path of exile 2\\", 2694490},
    {"tf2", "tf_win64.exe|tf.exe", 440},
    {"f1_25", "f1_25.exe", 3059520},
    {"iracing", "iracingsim64dx11.exe|iracingui.exe", 266410},
    {"acc", "ac2-win64-shipping.exe", 805550},
    {"fortnite", "fortniteclient-win64-shipping.exe", 0},
    {"siege", "rainbowsix.exe|rainbowsix_vulkan.exe|rainbowsix_be.exe", 359550},
    {"rocket_league", "rocketleague.exe", 252950},
    {"hearthstone", "hearthstone.exe", 0},
    {"war_thunder", "aces.exe", 236390},
    {"tarkov", "escapefromtarkov.exe", 3932890},
    {"rust", "rustclient.exe", 252490},
    {"star_citizen", "starcitizen.exe", 0},
};
static_assert(COUNT(AM_FIND) == AMG_COUNT, "a way to find each game");

enum { AM_PC_NONE, AM_PC_HERE, AM_PC_LEFT_OUT };

// Whether Apps has heard game g: AM_PC_HERE, AM_PC_LEFT_OUT when every app of it is set to not include (Ignored),
// else AM_PC_NONE.
static i32 am_pc_apps(const Config &c, i32 g)
{
    const AmFind *f = 0;
    for (i32 i = 0; i < COUNT(AM_FIND); i++)
        if (!strcmp(AM_FIND[i].key, AM_GAMES[g].key)) f = &AM_FIND[i];
    if (!f) return AM_PC_NONE;
    bool heard = false, kept = false;
    for (i32 a = 0; a < c.app_count; a++) {
        const AppInfo &app = c.apps[a];
        char path[MAX_PATH];
        str_set(path, app.path);
        for (char *p = path; *p; p++) *p = (char)tolower((u8)*p);
        bool match = false;
        for (const char *s = f->exes; *s && !match;) {
            const char *bar = strchr(s, '|');
            size_t len = bar ? (size_t)(bar - s) : strlen(s);
            char tok[64] = "";
            if (len < sizeof tok) memcpy(tok, s, len), tok[len] = 0;
            match = strchr(tok, '\\') ? strstr(path, tok) != 0 : !_stricmp(app.exe.s, tok);
            s = bar ? bar + 1 : s + len;
        }
        if (!match) continue;
        heard = true;
        if (app_category(c, app) != CAT_IGNORED) kept = true;
    }
    return kept ? AM_PC_HERE : heard ? AM_PC_LEFT_OUT : AM_PC_NONE;
}

static bool steam_app_library(u32 app, Path *out); // automarks.cpp

// am_pc_apps, and a game Apps hasn't heard is on this PC when Steam has it installed.
static i32 am_pc(const Config &c, i32 g)
{
    i32 r = am_pc_apps(c, g);
    if (r != AM_PC_NONE) return r;
    Path dir;
    return AM_FIND[g].steam && steam_app_library(AM_FIND[g].steam, &dir) ? AM_PC_HERE : AM_PC_NONE;
}

// A game's box art in p0..p1, the middle of the cover cut to the box's shape: its hand-picked cover, else the games
// database's; a game icon on a box without one.
static void opt_am_art(ImDrawList *dl, const char *game, ImVec2 p0, ImVec2 p1, f32 alpha)
{
    f32 round = dp(4);
    i32 tw = 0, th = 0;
    bool fixed = false;
    ID3D11ShaderResourceView *art = game_fixed_cover(game, &tw, &th, &fixed);
    if (!fixed) art = game_db_cover(game, &tw, &th);
    if (art && tw > 0 && th > 0) {
        f32 want = (p1.x - p0.x) / (p1.y - p0.y), have = (f32)tw / th, u = 0, v = 0;
        if (have > want) u = (1 - want / have) / 2;
        else v = (1 - have / want) / 2;
        dl->AddImageRounded((ImTextureID)art, p0, p1, ImVec2(u, v), ImVec2(1 - u, 1 - v), col32(COL_WHITE, alpha), round);
        return;
    }
    dl->AddRectFilled(p0, p1, col32(COL_PANEL2, alpha), round);
    ImGui::PushFont(g_font_icon);
    ImVec2 is = ImGui::CalcTextSize(ICON_GAME);
    dl->AddText(ImVec2(floorf((p0.x + p1.x - is.x) / 2), floorf((p0.y + p1.y - is.y) / 2)), col32(COL_FAINT, alpha), ICON_GAME);
    ImGui::PopFont();
}

// A card's header, AM_HEAD_H tall whatever it holds: its chevron, art (game; 0 leaves its place empty), name, status, count and,
// with `on`, its switch. A click on it opens or closes the card under `key` in am_open. True when it is open; with
// `body`, the cursor is then left under the name for the body, in a group that opt_am_row_end closes. *flipped: the
// switch.
static bool opt_am_row_begin(const char *key, const char *game, const char *name, const char *status, u32 status_col,
                             bool *on, const char *count, bool dim, bool body, bool *flipped)
{
    Config &c = g_app.config;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (g_search.on && opt_search_row(name, status, false)) opt_search_heads();
    ImVec2 a = ImGui::GetCursorScreenPos();
    g_am_row = a;
    g_am_row_alpha = dim ? 0.5f : 1;
    f32 w = ImGui::GetContentRegionAvail().x, pad = dp(AM_PAD), head = dp(AM_HEAD_H), tog = kit_px(36);
    bool open = word_list_has(c.am_open, key);
    dl->ChannelsSplit(2); // the card goes under what is drawn on it, once its height is known
    dl->ChannelsSetCurrent(1);
    ImGui::PushID(key);
    f32 right = a.x + w - pad - tog - dp(16); // the switch's place, kept on a card without one
    ImGui::SetCursorScreenPos(a);
    if (ImGui::InvisibleButton("##head", ImVec2(fmaxf(1, (on ? right : a.x + w) - a.x), head))) {
        word_list_toggle(c.am_open, sizeof c.am_open, key);
        open = !open;
        dev_click("row", key, open ? "open" : "closed");
        options_apply(0);
    }
    if (ImGui::IsItemHovered())
        dl->AddRectFilled(a, ImVec2(a.x + w, a.y + head), col32(COL_HOVER), dp(10), open ? ImDrawFlags_RoundCornersTop : 0);
    f32 alpha = g_am_row_alpha * (on && !*on ? 0.5f : 1);
    ImGui::PushFont(g_font_icon);
    const char *chev = open ? ICON_DOWN : ICON_RIGHT;
    ImVec2 cs = ImGui::CalcTextSize(chev);
    dl->AddText(ImVec2(a.x + pad, floorf(a.y + (head - cs.y) / 2)), col32(COL_DIM, g_am_row_alpha), chev);
    ImGui::PopFont();
    f32 x = a.x + pad + dp(28);
    ImVec2 p0(x, floorf(a.y + (head - dp(AM_ART_H)) / 2)), p1(p0.x + dp(AM_ART_W), p0.y + dp(AM_ART_H));
    if (game) opt_am_art(dl, game, p0, p1, alpha);
    x = p1.x + dp(14);
    // The count, in a pill of one width for any count, left of the switch
    ImGui::PushFont(g_font_small);
    f32 pill_w = ImGui::CalcTextSize("00 / 00").x + dp(20), pill_h = g_font_small->FontSize + dp(8);
    f32 px = right - pill_w;
    if (count && count[0]) {
        ImVec2 ts = ImGui::CalcTextSize(count);
        f32 py = floorf(a.y + (head - pill_h) / 2);
        dl->AddRectFilled(ImVec2(px, py), ImVec2(px + pill_w, py + pill_h), col32(COL_WHITE, 0.08f * g_am_row_alpha), pill_h / 2);
        dl->AddText(ImVec2(floorf(px + (pill_w - ts.x) / 2), floorf(py + (pill_h - ts.y) / 2)), col32(COL_DIM, g_am_row_alpha), count);
    }
    ImGui::PopFont();
    f32 text_end = px - dp(12);
    f32 block = g_font_bold->FontSize + (status ? dp(2) + g_font_small->FontSize : 0);
    f32 top = floorf(a.y + (head - block) / 2);
    opt_text_at(dl, g_font_bold, ImVec2(x, top), dim ? COL_DIM : COL_TEXT, name, text_end);
    if (status) opt_text_at(dl, g_font_small, ImVec2(x, top + g_font_bold->FontSize + dp(2)), dim ? COL_FAINT : status_col, status, text_end);
    *flipped = false;
    if (on) {
        ImGui::SetCursorScreenPos(ImVec2(a.x + w - pad - tog, floorf(a.y + (head - ImGui::GetFrameHeight()) / 2)));
        *flipped = kit_toggle("##on", on);
    }
    ImGui::PopID();
    g_am_row_open = open && body;
    if (!g_am_row_open) return open;
    g_am_text_end = a.x + w - pad;
    ImGui::SetCursorScreenPos(ImVec2(x, a.y + head));
    ImGui::BeginGroup();
    ImGui::BeginDisabled(on && !*on);
    return true;
}

static void opt_am_row_end()
{
    f32 head = dp(AM_HEAD_H), y = g_am_row.y + head;
    if (g_am_row_open) {
        ImGui::EndDisabled();
        ImGui::EndGroup();
        y = fmaxf(y, ImGui::GetItemRectMax().y + dp(AM_PAD));
    }
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 a = g_am_row;
    f32 w = ImGui::GetContentRegionAvail().x;
    dl->ChannelsSetCurrent(0);
    dl->AddRectFilled(a, ImVec2(a.x + w, y), col32(COL_PANEL), dp(10));
    dl->ChannelsMerge();
    ImGui::SetCursorScreenPos(ImVec2(a.x, y));
    ImGui::Dummy(ImVec2(w, dp(8) - ImGui::GetStyle().ItemSpacing.y));
    if (g_search.on) opt_hide();
}

// A game's events as ticks on the page's grid, so every card's ticks sit in the same columns. True when one changed.
static bool opt_am_events(const char *game, u32 *events, const AmChoice *choices, i32 n)
{
    bool changed = false;
    ImVec2 o(g_am_grid_x, ImGui::GetCursorScreenPos().y);
    f32 colw = g_am_grid_w;
    i32 cols = (i32)((g_am_text_end - o.x) / colw);
    cols = cols < 1 ? 1 : cols > n ? n : cols;
    f32 rowh = kit_px(20) + dp(8);
    ImGui::PushID(game);
    for (i32 i = 0; i < n; i++) {
        ImGui::SetCursorScreenPos(ImVec2(o.x + (i % cols) * colw, o.y + (i / cols) * rowh));
        bool v = (*events & choices[i].bit) != 0;
        if (kit_dialog_check(choices[i].label, &v, true)) {
            *events ^= choices[i].bit;
            changed = true;
        }
    }
    ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + ((n + cols - 1) / cols - 1) * rowh + kit_px(20)));
    ImGui::Dummy(ImVec2(0, 0));
    ImGui::PopID();
    return changed;
}

// Rust's row under its ticks: the keys that print the combat log for kills, a row each with its switch and whether
// keys.cfg has it, and while it doesn't, the bind line to paste in the game's console. True when the setting changed.
static bool g_opt_show_rust; // "show rust": Auto markers scrolled to Rust's row

static bool opt_am_rust(AmState st)
{
    (void)st;
    Config &c = g_app.config;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    opt_text_at(dl, g_font_small, p, COL_DIM, "Kills show only when Rust's combat log has them", g_am_text_end);
    ImGui::Dummy(ImVec2(0, g_font_small->FontSize + dp(6)));
    p = ImGui::GetCursorScreenPos();
    opt_text_at(dl, g_font_small, p, COL_DIM, "Keys that print it", g_am_text_end);
    ImGui::Dummy(ImVec2(0, g_font_small->FontSize + dp(2)));
    bool changed = false;
    f32 fh = ImGui::GetFrameHeight(), gap = dp(8);
    ImGuiStyle &gs = ImGui::GetStyle();
    // One width for both labels, so what follows stays put while "Copied" shows
    f32 bw = fmaxf(ImGui::CalcTextSize(ICON_COPY "  Copy").x, ImGui::CalcTextSize(ICON_CHECK "  Copied").x) + 2 * gs.FramePadding.x;
    f32 label_w = fmaxf(ImGui::CalcTextSize("Print on death (F15)").x, ImGui::CalcTextSize("Space").x) + dp(24);
    static i64 copied_at[RUST_BIND_COUNT];
    for (i32 i = 0; i < RUST_BIND_COUNT; i++) {
        ImGui::PushID(i);
        RustBindView v;
        rust_bind_view(i, &v);
        bool on = c.rust_binds & (1u << i);
        p = ImGui::GetCursorScreenPos();
        if (kit_toggle("##bind", &on)) {
            c.rust_binds = (u8)(on ? c.rust_binds | (1u << i) : c.rust_binds & ~(1u << i));
            changed = true;
            log_line("options: Rust bind %s %s", RUST_BIND_WORDS[i], on ? "on" : "off");
        }
        f32 x = p.x + kit_px(36) + dp(12), ty = floorf(p.y + (fh - g_font->FontSize) / 2);
        char label[48];
        if (i == RUST_BIND_DEATH) {
            char key[16];
            str_set(key, v.key[0] ? v.key : "f15");
            for (char *k = key; *k; k++) *k = (char)toupper(*k);
            snprintf(label, sizeof label, "Print on death (%s)", key);
        } else str_set(label, "Space");
        opt_text_at(dl, g_font, ImVec2(x, ty), on ? COL_TEXT : COL_DIM, label, g_am_text_end);
        static const char *const shows[] = {"", "Bound", "Will bind when Rust closes", "Will unbind when Rust closes", "Not bound"};
        i32 show = v.show >= 0 && v.show < (i32)COUNT(shows) ? v.show : 0;
        f32 sx = x + label_w;
        opt_text_at(dl, g_font_small, ImVec2(sx, floorf(p.y + (fh - g_font_small->FontSize) / 2)),
                    show == RUST_SHOW_BOUND ? COL_OK : COL_DIM, shows[show], g_am_text_end);
        // While keys.cfg hasn't the bind, the line to paste after the status, at one place whatever the status says
        if (on && (show == RUST_SHOW_PENDING || show == RUST_SHOW_NOT_BOUND)) {
            ImGui::PushFont(g_font_small);
            f32 cx = sx + ImGui::CalcTextSize(shows[RUST_SHOW_UNBIND]).x + dp(16);
            ImGui::PopFont();
            f32 tw = ImGui::CalcTextSize(v.line).x, pad = dp(10);
            dl->AddRectFilled(ImVec2(cx, p.y), ImVec2(cx + tw + 2 * pad, p.y + fh), col32(COL_FAINT, 0.18f), kit_px(6));
            opt_text_at(dl, g_font, ImVec2(cx + pad, floorf(p.y + (fh - g_font->FontSize) / 2)), COL_TEXT, v.line, cx + tw + pad + 1);
            ImGui::SetCursorScreenPos(ImVec2(cx + tw + 2 * pad + dp(8), p.y));
            bool copied = copied_at[i] && now_us() - copied_at[i] < 2500000;
            if (kit_button(copied ? ICON_CHECK "  Copied###copy" : ICON_COPY "  Copy###copy", KIT_GHOST, ImVec2(bw, 0))) {
                ImGui::SetClipboardText(v.line);
                copied_at[i] = now_us();
                log_line("options: Rust bind line copied");
            }
            ImGui::SameLine(0, dp(12));
            ImVec2 q = ImGui::GetCursorScreenPos();
            opt_text_at(dl, g_font_small, ImVec2(q.x, floorf(q.y + (fh - g_font_small->FontSize) / 2)), COL_DIM,
                        "paste in F1 console", g_am_text_end);
        }
        ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + fh + gap));
        ImGui::Dummy(ImVec2(0, 0));
        ImGui::PopID();
    }
    return changed;
}

// Options > Auto markers: markers put on the timeline by games and by rare Steam achievements, under one switch.
// First the games on this PC, the plugins and Steam achievements; then "Other supported games", closed, holding the
// games not seen here; then, greyed, the games set to not include in Apps. The order is made as the page opens, so
// nothing moves while it is open.
static void options_automarks()
{
    Config &c = g_app.config;
    bool marks = false, ach = false;
    opt_card_begin();
    if (opt_row_toggle("Auto markers", "Markers on the timeline from what happens in your games", "##automarks", &c.auto_marks)) {
        log_line("options: auto markers %s", c.auto_marks ? "on" : "off");
        marks = ach = true;
    }
    opt_card_end();

    static i32 shown_frame = -10, pc[AMG_COUNT];
    if (ImGui::GetFrameCount() - shown_frame > 1)
        for (i32 g = 0; g < AMG_COUNT; g++) pc[g] = am_pc(c, g);
    shown_frame = ImGui::GetFrameCount();
    if (g_opt_show_rust) {
        if (!word_list_has(c.am_open, "rust")) word_list_toggle(c.am_open, sizeof c.am_open, "rust");
        if (pc[AMG_RUST] == AM_PC_NONE && !word_list_has(c.am_open, "other")) word_list_toggle(c.am_open, sizeof c.am_open, "other");
    }

    ImGui::BeginDisabled(!c.auto_marks);
    // Each event's tick, in AmEvent bit order; a game with round wins calls its wins match wins, and Rocket League's
    // kills and deaths are demolitions
    static const char *const labels[] = {"Kills", "Multi-kills", "Deaths", "Round wins", "Wins", "Objectives", "Assists",
                                         "Advancements", "Level-ups", "Best laps", "Overtakes", "Incidents", "Goals", "Saves",
                                         "Raid starts", "Raid ends", "Quests done", "Group joins", "Downs",
                                         "Contracts taken", "Zones", "Jumps", "Spawns", "Server joins", "Playing as",
                                         "Headshots", "MVPs", "Bomb plants", "Bomb defuses"};
    static_assert(COUNT(labels) == COUNT(AM_EVENT_WORDS), "a label for each event");
    // The tick grid: one column width for every label a card can show, from where a top-level card's body starts
    {
        static const char *const renamed[] = {"Match wins", "Demolitions", "Demolished", "Contracts done", "Jobs done",
                                              "Achievements", "Mission results", "Match starts", "Match ends"};
        f32 cw = 0;
        for (const char *l : labels) cw = fmaxf(cw, kit_dialog_check_w(l));
        for (const char *l : renamed) cw = fmaxf(cw, kit_dialog_check_w(l));
        g_am_grid_w = cw + dp(28);
        g_am_grid_x = ImGui::GetCursorScreenPos().x + dp(AM_PAD) + dp(28) + dp(AM_ART_W) + dp(14);
    }
    // The order a game's ticks show in: each event by its kin (Headshots after Multi-kills, a round's MVP and the
    // bomb before round wins), else in bit order
    static const u8 AM_TICK_ORDER[] = {0, 1, 25, 2, 26, 27, 28, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18,
                                       19, 20, 21, 22, 23, 24};
    static_assert(COUNT(AM_TICK_ORDER) == COUNT(labels), "a place for each tick");
    auto game_row = [&](i32 g, bool dim) {
        const AmGame &game = AM_GAMES[g];
        AmChoice choices[COUNT(labels)];
        i32 n = 0, ticked = 0;
        for (i32 o = 0; o < COUNT(labels); o++) {
            i32 i = AM_TICK_ORDER[o];
            if (!(game.events & (1u << i))) continue;
            const char *l = labels[i];
            if ((1u << i) == AM_WIN && (game.events & AM_ROUND)) l = "Match wins";
            if (g == AMG_CS2 && (1u << i) == AM_RAID_START) l = "Match starts";
            if (g == AMG_CS2 && (1u << i) == AM_RAID_END) l = "Match ends";
            if (g == AMG_ROCKET_LEAGUE && (1u << i) == AM_KILL) l = "Demolitions";
            if (g == AMG_STAR_CITIZEN && (1u << i) == AM_QUEST) l = "Contracts done";
            if (g == AMG_ROCKET_LEAGUE && (1u << i) == AM_DEATH) l = "Demolished";
            if (g == AMG_WAR_THUNDER && (1u << i) == AM_WIN) l = "Mission results";
            if (c.auto_marks_events[g] & (1u << i)) ticked++;
            choices[n++] = {1u << i, l};
        }
        AmState st = c.auto_marks && c.auto_marks_on[g] ? automarks_state(g) : AM_OFF;
        const char *sub = st == AM_NOT_FOUND ? "Not installed on this PC"
                          : st == AM_PORT_BUSY ? "Another program is using its port"
                          : st == AM_READY && g == AMG_WAR_THUNDER && !c.wt_name[0] ? "Type your in-game name below"
                          : st == AM_READY && (g == AMG_CS2 || g == AMG_TF2 || g == AMG_ROCKET_LEAGUE || g == AMG_HEARTHSTONE) ? "From the game's next start"
                          : game.need;
        bool bad = st == AM_NOT_FOUND || st == AM_PORT_BUSY || (st == AM_READY && g == AMG_WAR_THUNDER && !c.wt_name[0]);
        char count[16];
        snprintf(count, sizeof count, "%d / %d", ticked, n);
        bool flipped;
        bool open = opt_am_row_begin(game.key, game.name, game.name, sub, bad ? COL_WARN : COL_DIM, &c.auto_marks_on[g], count, dim, true, &flipped);
        if (flipped) {
            log_line("options: %s markers %s", game.name, c.auto_marks_on[g] ? "on" : "off");
            marks = true;
        }
        if (open) {
            if (opt_am_events(game.name, &c.auto_marks_events[g], choices, n)) {
                log_line("options: %s marks 0x%x", game.name, c.auto_marks_events[g]);
                marks = true;
            }
            if (g == AMG_WAR_THUNDER) {
                char name[64];
                ImGui::Dummy(ImVec2(0, dp(2)));
                if (opt_text("##wtname", c.wt_name, fminf(dp(260), g_am_text_end - ImGui::GetCursorScreenPos().x), 0,
                             "Your name in War Thunder", name, sizeof name)) {
                    str_set(c.wt_name, trim(name));
                    log_line("options: War Thunder name set");
                    marks = true;
                }
            }
            if (g == AMG_RUST && opt_am_rust(st)) marks = true;
            if (g == AMG_TARKOV) {
                opt_text_at(ImGui::GetWindowDrawList(), g_font_small, ImGui::GetCursorScreenPos(), COL_DIM,
                            "Open the kill list after the raid and scroll it, so Rekodr can read it", g_am_text_end);
                ImGui::Dummy(ImVec2(0, g_font_small->FontSize + dp(6)));
            }
        }
        opt_am_row_end();
        // The whole row in view, its bottom clear of the page's fade
        if (g == AMG_RUST && g_opt_show_rust) {
            ImGui::SetScrollFromPosY(ImGui::GetCursorScreenPos().y - ImGui::GetWindowPos().y + dp(64), 1);
            g_opt_show_rust = false;
        }
    };

    for (i32 g = 0; g < AMG_COUNT; g++)
        if (pc[g] == AM_PC_HERE) game_row(g, false);

    // Plugins that send events: a card each, its switch the plugin's own (as in Integrations)
    for (i32 i = 0; i < g_plugins.count; i++) {
        Plugin &p = g_plugins.p[i];
        if (!p.events) continue;
        AmChoice choices[COUNT(labels)];
        i32 n = 0, ticked = 0;
        u32 ev = plugin_ticks(&c, &p);
        for (i32 b = 0; b < COUNT(labels); b++)
            if (p.events & (1u << b)) {
                if (ev & (1u << b)) ticked++;
                choices[n++] = {1u << b, labels[b]};
            }
        bool on = !word_list_has(c.plugins_off, p.folder), broken = p.state == PLUGIN_BROKEN || p.state == PLUGIN_FAILED;
        char sub[128], key[96], count[16];
        if (p.state == PLUGIN_BROKEN) snprintf(sub, sizeof sub, "%s", p.why);
        else if (p.state == PLUGIN_FAILED) snprintf(sub, sizeof sub, "Stopped: it kept ending");
        else sub[0] = 0;
        snprintf(key, sizeof key, "plugin:%s", p.folder);
        snprintf(count, sizeof count, "%d / %d", ticked, n);
        ImGui::PushID(i);
        bool flipped;
        bool open = opt_am_row_begin(key, p.name, p.name, sub[0] ? sub : 0, broken ? COL_WARN : COL_DIM, &on, count, false, true, &flipped);
        if (flipped) {
            word_list_toggle(c.plugins_off, sizeof c.plugins_off, p.folder);
            log_line("options: plugin %s %s", p.folder, on ? "on" : "off");
            marks = true;
        }
        if (open && opt_am_events(p.name, &ev, choices, n)) {
            AmPluginTicks *t = am_plugin_ticks(&c, p.folder, true);
            if (t) t->events = ev;
            log_line("options: plugin %s marks 0x%x", p.folder, ev);
            marks = true;
        }
        opt_am_row_end();
        ImGui::PopID();
    }

    {
        static const char *rarer[] = {"1%", "5%", "10%", "Any"};
        static const i32 rarer_v[] = {1, 5, 10, 100};
        i32 r = 1;
        for (i32 i = 0; i < 4; i++)
            if (c.ach_rarer == rarer_v[i]) r = i;
        bool flipped;
        bool open = opt_am_row_begin("ach", "Steam achievements", "Steam achievements", "A marker when Steam gives you a rare one, in any game", COL_DIM,
                                     &c.ach_marks, rarer[r], false, true, &flipped);
        if (flipped) {
            log_line("options: achievement markers %s", c.ach_marks ? "on" : "off");
            ach = true;
        }
        if (open) {
            f32 fh = ImGui::GetFrameHeight();
            ImVec2 p = ImGui::GetCursorScreenPos();
            f32 label_w = ImGui::CalcTextSize("Rarer than").x + dp(14);
            opt_text_at(ImGui::GetWindowDrawList(), g_font, ImVec2(p.x, floorf(p.y + (fh - g_font->FontSize) / 2)), COL_DIM,
                        "Rarer than", p.x + label_w);
            ImGui::SetCursorScreenPos(ImVec2(p.x + label_w, p.y));
            if (kit_segmented("##achrarer", rarer, 4, &r, dp(64))) {
                c.ach_rarer = rarer_v[r];
                log_line("options: achievement markers for under %d%%", c.ach_rarer);
                ach = true;
            }
        }
        opt_am_row_end();
    }

    // The supported games not seen on this PC, in one card that holds theirs
    i32 others = 0;
    for (i32 g = 0; g < AMG_COUNT; g++) others += pc[g] == AM_PC_NONE;
    if (others) {
        char count[16];
        snprintf(count, sizeof count, "%d", others);
        bool flipped;
        bool open = opt_am_row_begin("other", 0, "Other supported games", "Not seen on this PC yet", COL_DIM, 0, count, false, false, &flipped);
        opt_am_row_end();
        if (open) {
            ImGui::Indent(dp(24));
            for (i32 g = 0; g < AMG_COUNT; g++)
                if (pc[g] == AM_PC_NONE) game_row(g, false);
            ImGui::Unindent(dp(24));
        }
    }

    // Games set to not include in Apps, out of the way
    for (i32 g = 0; g < AMG_COUNT; g++)
        if (pc[g] == AM_PC_LEFT_OUT) game_row(g, true);

    ImGui::EndDisabled();

    if (marks || ach) options_apply(APPLY_BACKGROUND); // the recorder listens to the games
    if (marks) automarks_apply();                       // Tarkov's kill list
}

// Options at the Activity switch: Integrations scrolled to it, its row lit for a moment (the Timeline's rows menu)
static bool g_opt_show_activity;
static f64  g_opt_activity_lit; // ImGui time it was asked for
static const f64 OPT_LIT_S = 1.5;

// Options at the service's switch, or at game lookup while that is off and keeps the switch off: General scrolled to
// it, its row lit for a moment (clip pages that need the service)
static bool g_opt_show_service;
static f64  g_opt_service_lit;

static void options_show_service()
{
    g_app.options.tab = OPT_GENERAL;
    ui_show(SCREEN_OPTIONS);
    g_opt_show_service = true;
    g_opt_service_lit = ImGui::GetTime();
}

static void options_show_activity()
{
    g_app.options.tab = OPT_INTEGRATIONS;
    ui_show(SCREEN_OPTIONS);
    g_opt_show_activity = true;
    g_opt_activity_lit = ImGui::GetTime();
}

static void options_integrations()
{
    Config &c = g_app.config;
    StreamDeckStatus sd = streamdeck_status();
    i32 keys = pipe_clients("streamdeck"), others = pipe_clients(0) - keys;
    static const char GET_APP[] = "Get the Stream Deck app";
    f32 fh = ImGui::GetFrameHeight(), sw = dp(300);
    f32 bw = fmaxf(dp(150), text_w(g_font, GET_APP) + 2 * ImGui::GetStyle().FramePadding.x); // fits every label

    opt_section("STREAM DECK");
    opt_card_begin();
    // One row: where things stand, and the button for the next step. The button is always there, so nothing moves.
    enum { SD_NONE, SD_NO_APP, SD_NO_KEYS, SD_STOPPED, SD_WAITING, SD_CONNECTED };
    i32 sd_st = !sd.have ? (sd.device ? SD_NO_APP : SD_NONE) : !sd.plugin_in ? SD_NO_KEYS : !sd.running ? SD_STOPPED
              : keys ? SD_CONNECTED : SD_WAITING;
    static const char *sd_text[] = {"Not installed", "Plugged in, no app", "Keys not installed", "Not running", "Waiting",
                                    "Connected"};
    u32 sd_col = sd_st == SD_CONNECTED ? COL_OK : sd.msg_error || sd_st == SD_STOPPED ? COL_WARN : COL_DIM;
    opt_row_begin("Stream Deck",
                  sd.msg[0]       ? sd.msg
                  : sd.plugin_old ? "These keys are older than this " APP_NAME
                                  : "Keys for Save clip, Recording and Open " APP_NAME,
                  sw + dp(12) + bw);
    {
        f32 x = ImGui::GetCursorScreenPos().x;
        opt_status(sd.known ? sd_text[sd_st] : "Looking", sd.known ? sd_col : COL_DIM, x + sw, x);
        ImGui::SetCursorScreenPos(ImVec2(x + sw + dp(12), opt_row_frame_y()));
        if (!sd.known) {
            kit_button("Install keys##sd", KIT_SECONDARY, ImVec2(bw, 0), false); // greyed until the first look
        } else if (sd_st == SD_NONE || sd_st == SD_NO_APP) {
            char label[64];
            snprintf(label, sizeof label, "%s##sd", sd_st == SD_NO_APP ? GET_APP : "Get Stream Deck");
            if (kit_button(label, sd_st == SD_NO_APP ? KIT_PRIMARY : KIT_SECONDARY, ImVec2(bw, 0)))
                open_url("https://www.elgato.com/downloads");
        } else if (sd_st == SD_STOPPED) {
            if (kit_button("Start Stream Deck##sd", KIT_SECONDARY, ImVec2(bw, 0))) {
                Path exe;
                if (streamdeck_exe(&exe)) shell_open(exe.s);
            }
        } else if (kit_button(sd_st == SD_NO_KEYS ? "Install keys##sd"
                              : sd.plugin_old     ? "Update the keys##sd"
                                                  : "Reinstall keys##sd",
                              sd_st == SD_NO_KEYS || sd.plugin_old ? KIT_PRIMARY : KIT_SECONDARY, ImVec2(bw, 0),
                              sd.plugin_with_us && !sd.busy)) {
            streamdeck_status(true);
        }
    }
    opt_row_end();
    opt_card_end();

    opt_section("VIDEO EDITORS");
    opt_card_begin();
    {
        // DaVinci Resolve, then Open with's editors, looked for again each time Options is shown: a row per editor
        // found, each with one menu (Change, Find it again, Show in folder, Remove), so no row is cut short however
        // narrow the window is
        static i32 shown_frame, menu_row; // menu_row: the row whose menu is open, -1 = Resolve's
        if (ImGui::GetFrameCount() - shown_frame > 1) open_with_find();
        shown_frame = ImGui::GetFrameCount();
        f32 ib = ImGui::GetFrameHeight();
        bool open_menu = false;
        Path rexe = {};
        bool rhave = editor_exe(&rexe);
        char shown[MAX_PATH * 3] = "";
        if (rhave) wide_to_utf8(rexe.s, shown, sizeof shown);
        opt_row_begin("DaVinci Resolve", rhave ? shown : "Not found: pick its exe to open clips in it", ib);
        if (kit_icon_button(ICON_MORE, "##resolvemenu")) {
            menu_row = -1;
            open_menu = true;
        }
        opt_row_end();
        for (i32 i = 0; i < g_open_with_count; i++) {
            OpenWith &o = g_open_with[i];
            if (o.resolve) continue; // on its own row above
            ImGui::PushID(i);
            wide_to_utf8(o.exe.s, shown, sizeof shown);
            opt_row_begin(o.name, shown, ib);
            if (kit_icon_button(ICON_MORE, "##editormenu")) {
                menu_row = i;
                open_menu = true;
            }
            opt_row_end();
            ImGui::PopID();
        }
        i32 free_slot = -1;
        for (i32 a = EDITORS_ADDED - 1; a >= 0; a--)
            if (!c.editors_added[a].s[0]) free_slot = a;
        bool changed = false;
        opt_row_begin("Add an editor", "Any program that opens a video it's started with", ib);
        kit_next_tip("Choose its exe");
        if (kit_icon_button(ICON_ADD, "##addeditor", KIT_GHOST, free_slot >= 0)) {
            Path picked = {};
            bool have = false;
            if (pick_file(Path{}, &picked, L"Programs", L"*.exe")) {
                for (i32 a = 0; a < EDITORS_ADDED; a++) have = have || !_wcsicmp(c.editors_added[a].s, picked.s);
                if (!have) {
                    c.editors_added[free_slot] = picked;
                    char u[MAX_PATH * 3];
                    wide_to_utf8(picked.s, u, sizeof u);
                    log_line("options: added %s to Open with", u);
                    changed = true;
                }
            }
        }
        opt_row_end();

        if (open_menu) ImGui::OpenPopup("editor menu");
        kit_popup_style_push(8);
        bool menu = ImGui::BeginPopup("editor menu");
        kit_popup_style_pop();
        if (menu) {
            bool resolve = menu_row < 0;
            OpenWith *o = !resolve && menu_row < g_open_with_count ? &g_open_with[menu_row] : 0;
            const char *name = resolve ? "DaVinci Resolve" : o ? o->name : "";
            Path exe = resolve ? rexe : o ? o->exe : Path{};
            bool found = resolve ? rhave : o != 0;
            Path *set = resolve ? &c.resolve : o && o->kind >= 0 ? &c.editors[o->kind] : 0;
            if (set && kit_menu_item(ICON_EDIT, found ? "Change" : "Choose its exe")) {
                Path picked = {};
                if (pick_file(exe, &picked, L"Programs", L"*.exe")) {
                    *set = picked;
                    wide_to_utf8(picked.s, shown, sizeof shown);
                    log_line("options: %s is %s", name, shown);
                    changed = true;
                }
            }
            if (set && set->s[0] && kit_menu_item(ICON_REFRESH, "Find it again")) {
                set->s[0] = 0;
                log_line("options: %s found by itself", name);
                changed = true;
            }
            if (found && kit_menu_item(ICON_FOLDER, "Show in folder")) reveal_file(exe);
            if (o && o->kind < 0) {
                u8 bit = (u8)(1u << o->added);
                if (kit_menu_item((c.editors_xml & bit) ? ICON_CHECK : "", "Give it an edit as XML")) {
                    c.editors_xml ^= bit;
                    log_line("options: %s gets %s", o->name, (c.editors_xml & bit) ? "an edit as XML" : "the video");
                    changed = true;
                }
            }
            if (o && o->kind < 0 && kit_menu_item(ICON_CLOSE, "Remove")) {
                c.editors_added[o->added].s[0] = 0;
                c.editors_xml &= (u8)~(1u << o->added);
                log_line("options: %s taken off Open with", o->name);
                changed = true;
            }
            ImGui::EndPopup();
        }
        if (changed) {
            options_apply(0);
            open_with_find();
        }
    }
    opt_card_end();

    // Layers: the Front window, then each plugin in <config_dir>\Plugins with its switch
    opt_section("LAYERS");
    opt_card_begin();
    if (opt_row_toggle("Front window", "The app in front, as a band on the timeline", "##frontwin", &c.front_window)) {
        log_line("options: front window %s", c.front_window ? "on" : "off");
        options_apply(0);
    }
    ImVec2 busy0 = ImGui::GetCursorScreenPos();
    static f32 busy_h; // the row's height, from the frame before
    if (g_opt_show_activity) { // asked for from the Timeline: scrolled to, once
        ImGui::SetScrollHereY(0.3f);
        g_opt_show_activity = false;
    }
    f64 lit = ImGui::GetTime() - g_opt_activity_lit;
    if (g_opt_activity_lit > 0 && lit < OPT_LIT_S && busy_h > 0) { // the row lit in the accent behind it, fading out
        ImVec2 busy1(busy0.x + ImGui::GetContentRegionAvail().x, busy0.y + busy_h);
        ImGui::GetWindowDrawList()->AddRectFilled(busy0, busy1, col32(COL_ACCENT, 0.25f * (f32)(1 - lit / OPT_LIT_S)),
                                                  kit_px(6));
        ui_wake(2);
    }
    if (opt_row_toggle(BUSY_LABEL, "How much your keys and mouse are used, as a bar on the timeline", "##busy",
                       &c.input_busy)) {
        log_line("options: activity %s", c.input_busy ? "on" : "off");
        if (c.input_busy && !word_list_has(c.timeline_show, BUSY_LAYER))
            word_list_toggle(c.timeline_show, sizeof c.timeline_show, BUSY_LAYER);
        options_apply(APPLY_BACKGROUND);
    }
    busy_h = ImGui::GetCursorScreenPos().y - busy0.y;
    {
        // How fine the Activity bar is: a value each step. Greyed while Activity is off, so nothing below moves.
        static const char *steps[] = {"1 s", "0.5 s", "0.25 s", "0.1 s"};
        i32 sel = 0;
        for (i32 k = 0; k < COUNT(BUSY_STEPS_MS); k++)
            if (BUSY_STEPS_MS[k] == busy_step_fit(c.busy_step_ms)) sel = k;
        f32 seg_w = dp(64);
        opt_row_begin("Activity detail", "How often it takes a value", COUNT(steps) * seg_w + 2 * kit_px(3));
        ImGui::BeginDisabled(!c.input_busy);
        if (kit_segmented("##busystep", steps, COUNT(steps), &sel, seg_w)) {
            c.busy_step_ms = BUSY_STEPS_MS[sel];
            log_line("options: activity a value each %d ms", c.busy_step_ms);
            options_apply(APPLY_BACKGROUND);
        }
        ImGui::EndDisabled();
        opt_row_end();
    }
    for (i32 i = 0; i < g_plugins.count; i++) {
        Plugin &p = g_plugins.p[i];
        char sub[160] = "";
        for (i32 k = 0; k < p.layer_count; k++) {
            if (k) strncat_s(sub, ", ", _TRUNCATE);
            strncat_s(sub, p.layers[k].label, _TRUNCATE);
        }
        if (p.events) strncat_s(sub, sub[0] ? ", Auto markers" : "Auto markers", _TRUNCATE);
        bool on = !word_list_has(c.plugins_off, p.folder);
        PluginState st = p.state;
        const char *status = st == PLUGIN_BROKEN ? p.why : st == PLUGIN_FAILED ? "Stopped: it kept ending"
                           : st == PLUGIN_RUNNING ? "Running" : st == PLUGIN_WAITING ? "Starting again"
                           : on && (p.game_only || p.game[0]) ? "Waits for a game" : on ? "Starting" : "Off";
        u32 col = st == PLUGIN_BROKEN || st == PLUGIN_FAILED ? COL_WARN : st == PLUGIN_RUNNING ? COL_OK : COL_DIM;
        ImGui::PushID(i);
        opt_row_begin(p.name, st == PLUGIN_BROKEN ? "plugin.txt" : sub, sw + dp(12) + dp(36));
        f32 x = ImGui::GetCursorScreenPos().x;
        opt_status(status, col, x + sw, x);
        ImGui::SetCursorScreenPos(ImVec2(x + sw + dp(12), opt_row_frame_y()));
        ImGui::BeginDisabled(st == PLUGIN_BROKEN);
        if (kit_toggle("##plugon", &on)) {
            word_list_toggle(c.plugins_off, sizeof c.plugins_off, p.folder);
            log_line("options: plugin %s %s", p.folder, on ? "on" : "off");
            options_apply(APPLY_BACKGROUND);
        }
        ImGui::EndDisabled();
        opt_row_end();
        ImGui::PopID();
    }
    opt_row_begin("Plugins folder", g_plugins.count ? "Read when " APP_NAME " starts" : "None yet: each is a folder here, read when " APP_NAME " starts", bw);
    if (kit_button("Open folder##plugdir", KIT_SECONDARY, ImVec2(bw, 0))) opt_open_dir(plugins_dir());
    opt_row_end();
    opt_card_end();

    options_sharing();

    if (others > 0) {
        opt_section("OTHER PROGRAMS");
        opt_card_begin();
        char n[64];
        snprintf(n, sizeof n, "%d connected", others);
        opt_row_value("On the pipe", "Programs driving " APP_NAME ", such as lifelog's voice commands", n, COL_TEXT);
        opt_card_end();
    }
    (void)fh;
}

// ---------------------------------------------------------------------------------------------------------------
// General: sessions, folders, sharing, startup and the look.

// A folder picked in Windows' folder picker, opened over `owner` (Rekodr's window when none).
static bool pick_folder(const Path &start, Path *out, HWND owner)
{
    if (off_screen()) return log_line("off screen: no folder picker"), false;
    IFileOpenDialog *d = 0;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, 0, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return false;
    DWORD opts = 0;
    d->GetOptions(&opts);
    d->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    // It opens at start, or at the nearest folder above it that exists (a save folder made at the first clip)
    Path at = start;
    while (at.s[0] && GetFileAttributesW(at.s) == INVALID_FILE_ATTRIBUTES) {
        wchar_t *cut = wcsrchr(at.s, L'\\');
        if (!cut || !cut[1]) at.s[0] = 0;            // nothing above it, or a drive that isn't there
        else cut[cut > at.s && cut[-1] == L':'] = 0; // a folder up; from a drive's top folder, its root
    }
    IShellItem *folder = 0;
    if (SUCCEEDED(SHCreateItemFromParsingName(at.s, 0, IID_PPV_ARGS(&folder)))) {
        d->SetFolder(folder);
        folder->Release();
    }
    bool ok = false;
    HRESULT shown;
    {
        FRAME_PART("folder dialog");
        DiagModal modal;
        shown = d->Show(owner ? owner : g_app.ui.hwnd);
    }
    if (SUCCEEDED(shown)) {
        IShellItem *item = 0;
        if (SUCCEEDED(d->GetResult(&item))) {
            wchar_t *p = 0;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                wcscpy_s(out->s, p);
                CoTaskMemFree(p);
                ok = true;
            }
            item->Release();
        }
    }
    d->Release();
    // The dialog took the button-up, so ImGui would think the mouse is still down.
    ImGui::GetIO().AddMouseButtonEvent(0, false);
    return ok;
}

static f32 opt_folder_field_w() { return fmaxf(dp(220), fminf(dp(420), (g_card.w - 2 * dp(OPT_PAD)) * 0.55f)); }

// A folder row's controls: the path in a box (edits count when finished) and a button that opens the folder picker.
// A folder typed or picked goes through `fit` (save_folder_in, buffer_folder_in) when there is one.
static bool opt_folder_controls(const char *name, const char *id, Path *p, Path (*fit)(const Path &))
{
    f32 field_w = opt_folder_field_w();
    char cur[MAX_PATH * 3], text[MAX_PATH * 3];
    wide_to_utf8(p->s, cur, sizeof cur);
    bool changed = false;
    ImGui::PushID(id);
    bool typed_in = opt_text("##path", cur, field_w, 0, 0, text, sizeof text);
    uit_item(name, " box");
    if (typed_in && trim(text)[0]) {
        Path typed = {};
        utf8_to_wide(trim(text), typed.s, MAX_PATH);
        if (fit) typed = fit(typed);
        if (wcscmp(typed.s, p->s)) {
            *p = typed;
            changed = true;
        }
    }
    ImGui::SameLine(0, dp(8));
    Path picked = {};
    kit_next_tip("Choose a folder");
    if (kit_icon_button(ICON_FOLDER, "##choose", KIT_SECONDARY) && pick_folder(*p, &picked) &&
        (!fit || (picked = fit(picked), true)) && wcscmp(picked.s, p->s)) {
        *p = picked;
        changed = true;
    }
    ImGui::PopID();
    if (changed) {
        wide_to_utf8(p->s, cur, sizeof cur);
        log_line("options: %s %s", name, cur);
    }
    return changed;
}

static bool opt_row_folder(const char *name, const char *sub, const char *id, Path *p, Path (*fit)(const Path &) = 0)
{
    opt_row_begin(name, sub, opt_folder_field_w() + dp(8) + ImGui::GetFrameHeight());
    bool changed = opt_folder_controls(name, id, p, fit);
    opt_row_end();
    return changed;
}

// The cache (cache.cpp): its folder, like the other folders, and a row with what it holds, Clear cache and Open
// folder. It's counted when the rows come into view and after a clear or a move, not every frame; what a clear freed
// shows until the rows are next scrolled to.
static void opt_cache_rows(Config &c)
{
    static i32 seen_frame;
    static bool clearing;
    i32 frame = ImGui::GetFrameCount();
    if (!seen_frame || frame - seen_frame > 1) {
        InterlockedExchange64(&g_cache.freed, -1);
        cache_count();
    }
    seen_frame = frame;
    Path old = c.cache_dir;
    if (opt_row_folder("Cache folder", "Thumbnails, waveforms, Timeline colours and game art, made again when needed",
                       "cache", &c.cache_dir, cache_folder_in)) {
        options_apply(0);
        cache_moved(old);
    }
    bool busy = g_cache.busy != 0, ours = cache_is_ours(cache_root(), g_app.paths.local_dir);
    if (!busy) clearing = false;
    i64 bytes = g_cache.bytes, freed = g_cache.freed;
    char size[32], sub[160];
    if (clearing) str_set(sub, "Clearing");
    else if (!ours) str_set(sub, "Rekodr didn't make this folder, so it doesn't clear it");
    else if (freed >= 0) {
        bytes_text(freed, size, sizeof size);
        snprintf(sub, sizeof sub, "Freed %s. Share copies from the last hour%s stay", size,
                 g_cache.left ? " and files in use" : "");
    } else if (bytes < 0) str_set(sub, "Counting");
    else {
        bytes_text(bytes, size, sizeof size);
        snprintf(sub, sizeof sub, "Holds %s. Safe to delete: it fills again as it's used", size);
    }
    f32 bw = text_w(g_font, "Clear cache") + dp(32), ow = text_w(g_font, "Open folder") + dp(32);
    opt_row_begin("Cache", sub, bw + dp(8) + ow);
    if (kit_button("Clear cache##cacheclear", KIT_SECONDARY, ImVec2(bw, 0), !busy && ours && bytes != 0) &&
        cache_clear()) {
        clearing = true;
        log_line("options: clearing the cache");
    }
    ImGui::SameLine(0, dp(8));
    if (kit_button("Open folder##cachedir", KIT_SECONDARY, ImVec2(ow, 0))) {
        SHCreateDirectoryExW(0, c.cache_dir.s, 0);
        opt_open_dir(c.cache_dir);
    }
    opt_row_end();
}

// The Buffer folder row (bufmove.cpp). Its height never changes: the dim line says what's going on and the controls
// swap in place. A new folder's move shows its progress there, with a button that stops a copy.
static void opt_buffer_row(Config &c)
{
    bm_tick();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 fh = ImGui::GetFrameHeight(), field_w = opt_folder_field_w(), control_w = field_w + dp(8) + fh;
    BmPhase ph = (BmPhase)g_bm.phase;
    char sub[320] = "", gb[32], to8[MAX_PATH * 3];
    bytes_text(g_bm.total, gb, sizeof gb);
    wide_to_utf8(g_bm.to.s, to8, sizeof to8);
    const char *warn = 0;
    if (ph == BM_SIZING) snprintf(sub, sizeof sub, "Counting the footage");
    else if (ph == BM_RENAME || ph == BM_COPY) snprintf(sub, sizeof sub, "Moving to %s", to8);
    else if (ph == BM_DELETE) snprintf(sub, sizeof sub, "Moved. Removing the old copy");
    else if (g_bm.note[0]) warn = g_bm.note;
    else snprintf(sub, sizeof sub, "The last hours of video and audio");
    if (warn) opt_warn(warn, g_bm.note_dir);
    opt_row_begin("Buffer folder", warn ? warn : sub, control_w);

    ImVec2 at = ImGui::GetCursorScreenPos();
    if (ph == BM_SIZING || ph == BM_RENAME || ph == BM_COPY) {
        // The bar where the path box is, and Cancel where the folder button is
        f32 r = fh / 2, frac = ph == BM_COPY && g_bm.total > 0 ? fminf(1.f, (f32)g_bm.done / (f32)g_bm.total) : 0;
        dl->AddRectFilled(at, ImVec2(at.x + field_w, at.y + fh), col32(COL_PANEL2), r);
        if (frac > 0) dl->AddRectFilled(at, ImVec2(at.x + fmaxf(fh, field_w * frac), at.y + fh), col32(COL_ACCENT, 0.55f), r);
        char done[32], text[80] = "";
        if (ph == BM_COPY && g_bm.total > 0) {
            bytes_text(g_bm.done, done, sizeof done);
            snprintf(text, sizeof text, "%s / %s", done, gb);
        }
        ImVec2 ts = ImGui::CalcTextSize(text);
        dl->AddText(ImVec2(at.x + (field_w - ts.x) / 2, at.y + (fh - ts.y) / 2), col32(COL_TEXT), text);
        ImGui::SetCursorScreenPos(ImVec2(at.x + field_w + dp(8), at.y));
        kit_next_tip("Stop moving");
        if (kit_icon_button(ICON_CLOSE, "##bmcancel", KIT_SECONDARY, ph == BM_COPY)) bm_cancel();
    } else {
        Path p = c.buffer_dir;
        if (opt_folder_controls("Buffer folder", "buffer", &p, buffer_folder_in)) bm_pick(p);
    }
    opt_row_end();
}

// Old buffers (oldbuf.cpp): a row for each folder that holds footage but isn't the buffer, under Buffer folder. The
// list is read when the rows come into view and stays as it is while they're shown, so nothing moves under the
// mouse: a folder deleted or made the buffer keeps its row, greyed. Each row: the folder and what's going on with it,
// a bar of its drive with its share, its unsaved sessions, then Save, Delete (Undo while it's a draft) and Use, in
// fixed slots. Delete is a draft, red, until Save, and Save asks first; so does Use.
static i32 g_ob_draft = -1;               // the row whose Delete is a draft
static i32 g_ob_ask = -1, g_ob_use_ask = -1; // the row whose confirm opens next
static i32 g_ob_asking = -1;              // the row the open confirm is about
static i32 g_ob_show;                     // "show old-buffer[-delete|-use]": 1 the first row's Delete as a draft,
                                          // 2 its delete confirm, 3 its Use confirm, once the list is read

static void opt_old_buffer_row(i32 i)
{
    OldBuffer &o = g_ob.items[i];
    char path[MAX_PATH * 3], size[32], sub[160];
    wide_to_utf8(o.dir.s, path, sizeof path);
    i64 bytes = InterlockedCompareExchange64(&o.bytes, 0, 0);
    if (bytes >= 0) bytes_text(bytes, size, sizeof size);
    else str_set(size, "...");
    i32 unsaved = o.deleted ? 0 : sessions_unsaved_in(o.dir);
    bool deleting = g_ob.del_item == i, draft = g_ob_draft == i && !o.deleted && !o.in_use;
    bool gone = o.deleted || o.in_use, can = !gone && !deleting && !ob_blocked(i);
    u32 sub_col = COL_DIM;
    if (o.in_use) str_set(sub, "The buffer now");
    else if (o.deleted) str_set(sub, "Deleted");
    else if (deleting) {
        char done[32];
        bytes_text(g_ob.del_done, done, sizeof done);
        snprintf(sub, sizeof sub, "Deleting, %s of %s", done, size);
    } else if (!g_app.sessions.loaded) str_set(sub, "Delete waits until the list of sessions can be read");
    else if (draft) {
        if (unsaved) snprintf(sub, sizeof sub, "Save deletes it and %d unsaved session%s", unsaved, unsaved == 1 ? "" : "s");
        else str_set(sub, "Save deletes it");
        sub_col = COL_RED;
    } else if (o.left) {
        snprintf(sub, sizeof sub, "%d file%s couldn't be deleted. Delete again to try once more", o.left,
                 o.left == 1 ? "" : "s");
        sub_col = COL_RED;
    } else str_set(sub, "Old buffer");

    f32 cw = opt_wide_w(), fh = ImGui::GetFrameHeight(), gap = dp(8), save_w = dp(72), text_w = dp(64), chip_w = dp(48);
    f32 bar_w = cw - text_w - chip_w - save_w - 2 * fh - 5 * gap, bh = dp(OPT_BAR_H);
    opt_find("Old buffer folder delete");
    opt_row_begin(0, 0, cw, dp(52));
    f32 x = g_row.x1 - cw, y = opt_row_frame_y();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    { // the folder, cut in the middle so its end shows, and what's going on with it
        f32 nh = g_font->FontSize, lead = dp(3), ty = floorf(g_row.y + (g_row.h - nh - lead - g_font_small->FontSize) / 2);
        opt_text_mid(dl, g_font, ImVec2(g_row.x0, ty), gone ? COL_DIM : COL_TEXT, path, x - dp(20));
        opt_text_at(dl, g_font_small, ImVec2(g_row.x0, ty + nh + lead), sub_col, sub, x - dp(20));
    }
    ImGui::PushID(i);

    // The drive, with the folder's share of it
    ImVec2 a(x, floorf(g_row.y + (g_row.h - bh) / 2)), z(x + bar_w, a.y + bh);
    dl->AddRectFilled(a, z, col32(COL_PANEL2), dp(3));
    if (bytes > 0 && o.drive_total > 0 && !o.deleted) {
        f32 fx = a.x + fmaxf(dp(3), bar_w * (f32)fmin(1.0, (f64)bytes / (f64)o.drive_total));
        u32 col = draft || deleting ? COL_RED : gone ? COL_FAINT : COL_BLUE;
        dl->PushClipRect(a, ImVec2(fx, z.y), true);
        dl->AddRectFilled(a, z, col32(col, 0.85f), dp(3));
        dl->PopClipRect();
    }
    if (deleting && bytes > 0) { // what's deleted so far, struck out of the share
        f32 dx = a.x + bar_w * (f32)fmin(1.0, (f64)g_ob.del_done / (f64)(o.drive_total > 0 ? o.drive_total : bytes));
        dl->AddRectFilled(a, ImVec2(fmaxf(a.x, dx), z.y), col32(COL_PANEL2), dp(3));
    }
    ImGui::SetCursorScreenPos(a);
    ImGui::InvisibleButton("##obbar", ImVec2(bar_w, bh));
    if (o.drive_total > 0) {
        char tot[32], tip[96];
        bytes_text(o.drive_total, tot, sizeof tot);
        snprintf(tip, sizeof tip, "%s of a %s drive", size, tot);
        kit_tip(tip);
    }
    f32 tx = z.x + gap;
    opt_text_at(dl, g_font_small, ImVec2(tx, floorf(a.y + (bh - g_font_small->FontSize) / 2)),
                o.deleted ? COL_FAINT : draft ? COL_RED : COL_DIM, o.deleted ? "-" : size, tx + text_w);

    // Its unsaved sessions: a game icon and how many
    f32 cx = tx + text_w + gap, cy = floorf(y + (fh - g_font_small->FontSize) / 2);
    char count[16];
    if (g_app.sessions.loaded) snprintf(count, sizeof count, ICON_GAME " %d", unsaved);
    else str_set(count, ICON_GAME " -");
    u32 ccol = unsaved == 0 ? COL_FAINT : draft ? COL_RED : COL_TEXT;
    opt_text_at(dl, g_font_small, ImVec2(cx, cy), ccol, count, cx + chip_w);
    ImGui::SetCursorScreenPos(ImVec2(cx, y));
    ImGui::InvisibleButton("##obses", ImVec2(chip_w, fh));
    kit_tip("Unsaved sessions in it");

    // Save, Delete or Undo, Use
    f32 bx = cx + chip_w + gap;
    ImGui::SetCursorScreenPos(ImVec2(bx, y));
    if (kit_button("Save##obsave", KIT_PRIMARY, ImVec2(save_w, 0), draft && can)) g_ob_ask = i;
    ImGui::SetCursorScreenPos(ImVec2(bx + save_w + gap, y));
    if (draft) {
        kit_next_tip("Keep it");
        if (kit_icon_button(ICON_UNDO, "##obundo", KIT_GHOST, true)) g_ob_draft = -1;
    } else {
        kit_next_tip("Delete this old buffer");
        if (kit_icon_button(ICON_DELETE, "##obdel", KIT_GHOST, can)) g_ob_draft = i;
    }
    ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - fh, y));
    kit_next_tip("Record into it again");
    if (kit_icon_button(ICON_RECORD, "##obuse", KIT_GHOST, can && !draft)) g_ob_use_ask = i;
    ImGui::PopID();
    opt_row_end();
}

// The confirms: Delete for good, and Use
static void opt_old_buffer_dialogs()
{
    if (g_ob_ask >= 0) {
        g_ob_asking = g_ob_ask;
        g_ob_ask = -1;
        ImGui::OpenPopup("Delete old buffer");
    }
    if (g_ob_use_ask >= 0) {
        g_ob_asking = g_ob_use_ask;
        g_ob_use_ask = -1;
        ImGui::OpenPopup("Use old buffer");
    }
    i32 i = g_ob_asking;
    if (i < 0 || i >= g_ob.count) return;
    const OldBuffer &o = g_ob.items[i];
    char path[MAX_PATH * 3], size[32], name[MAX_PATH * 3 + 48], note[200];
    wide_to_utf8(o.dir.s, path, sizeof path);
    i64 bytes = InterlockedCompareExchange64((volatile i64 *)&o.bytes, 0, 0);
    if (bytes >= 0) bytes_text(bytes, size, sizeof size);
    else str_set(size, "...");
    // The path is cut in the middle to the dialog's width (kit_confirm), so the folder's own name and size show
    char cut[MAX_PATH * 3];
    f32 room = kit_px(480) - ImGui::CalcTextSize("   ").x - ImGui::CalcTextSize(size).x;
    snprintf(name, sizeof name, "%s   %s", text_cut_mid(ImGui::GetFont(), path, room, cut, sizeof cut), size);
    if (kit_dialog_begin("Delete old buffer")) {
        i32 unsaved = sessions_unsaved_in(o.dir);
        if (unsaved)
            snprintf(note, sizeof note, "Its video and sound are gone for good, and %d unsaved session%s with them. Saved "
                     "clips stay.", unsaved, unsaved == 1 ? "" : "s");
        else str_set(note, "Its video and sound are gone for good. Saved clips stay.");
        i32 b = kit_confirm("Delete old buffer?", name, note, 0, 0, false, ICON_DELETE "  Delete for good", KIT_DANGER);
        bool close = b == -1 || ImGui::IsKeyPressed(ImGuiKey_Escape);
        if (b == 1) {
            ob_delete(i);
            g_ob_draft = -1;
            close = true;
        }
        if (close) {
            g_ob_asking = -1;
            ImGui::CloseCurrentPopup();
        }
        kit_dialog_end();
    }
    if (kit_dialog_begin("Use old buffer")) {
        i64 gone = 0;
        i32 hit = 0;
        ob_use_cost(i, now_us(), &gone, &hit);
        const Config &c = g_app.config;
        char keep[48], cur[MAX_PATH * 3], gone_text[32];
        if (c.buffer_by_size) snprintf(keep, sizeof keep, "%g GB", c.buffer_gb > 0 ? c.buffer_gb : 100);
        else snprintf(keep, sizeof keep, "%g h", c.buffer_hours > 0 ? c.buffer_hours : 24);
        wide_to_utf8(c.buffer_dir.s, cur, sizeof cur);
        bytes_text(gone, gone_text, sizeof gone_text);
        if (gone > 0 && hit)
            snprintf(note, sizeof note, "The buffer keeps %s: its oldest %s go, and %d unsaved session%s lose footage.", keep,
                     gone_text, hit, hit == 1 ? "" : "s");
        else if (gone > 0) snprintf(note, sizeof note, "The buffer keeps %s: its oldest %s go.", keep, gone_text);
        else if (gone < 0) snprintf(note, sizeof note, "The buffer keeps %s: older footage in it goes.", keep);
        else snprintf(note, sizeof note, "What's in %s stays there.", cur);
        i32 b = kit_confirm("Record into it again?", name, note, 0, 0, false, ICON_RECORD "  Use it", KIT_PRIMARY);
        bool close = b == -1 || ImGui::IsKeyPressed(ImGuiKey_Escape);
        if (b == 1) {
            ob_use(i);
            close = true;
        }
        if (close) {
            g_ob_asking = -1;
            ImGui::CloseCurrentPopup();
        }
        kit_dialog_end();
    }
}

static void opt_old_buffer_rows()
{
    static i32 read_frame;
    i32 frame = ImGui::GetFrameCount();
    if (!read_frame || frame - read_frame > 1) { // on coming into view
        ob_scan_start();
        g_ob_draft = -1;
    }
    read_frame = frame;
    ob_tick();
    if (g_ob_show && g_ob.listed && g_ob.count) {
        if (g_ob_show <= 2) g_ob_draft = 0;
        if (g_ob_show == 2) g_ob_ask = 0;
        if (g_ob_show == 3) g_ob_use_ask = 0;
        g_ob_show = 0;
    }
    if (InterlockedCompareExchange(&g_ob.listed, 0, 0))
        for (i32 i = 0; i < g_ob.count; i++) opt_old_buffer_row(i);
    opt_old_buffer_dialogs();
}

// A bar of colours across w from x0 at y, one frame high: `stops` blended evenly from end to end, and a knob of
// colour `knob` at *t (0 to 1). A press or drag on it moves *t to the mouse. Returns true when *t changes.
static bool opt_colour_bar(const char *bid, f32 x0, f32 y, f32 w, const u32 *stops, i32 n, f32 *t, u32 knob)
{
    f32 fh = ImGui::GetFrameHeight(), th = dp(10), r = th / 2, knob_r = dp(9), gx0 = x0 + knob_r, gx1 = x0 + w - knob_r;
    f32 cy = y + fh / 2;
    bool changed = false;
    ImGui::SetCursorScreenPos(ImVec2(x0, y));
    ImGui::InvisibleButton(bid, ImVec2(w, fh));
    if (ImGui::IsItemActive()) {
        f32 v = fminf(fmaxf((ImGui::GetIO().MousePos.x - gx0) / (gx1 - gx0), 0), 1);
        if (v != *t) {
            *t = v;
            changed = true;
        }
    }
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddCircleFilled(ImVec2(gx0, cy), r, col32(stops[0]), 16);
    dl->AddCircleFilled(ImVec2(gx1, cy), r, col32(stops[n - 1]), 16);
    for (i32 k = 0; k < n - 1; k++) {
        f32 xa = floorf(gx0 + (gx1 - gx0) * k / (n - 1)), xb = floorf(gx0 + (gx1 - gx0) * (k + 1) / (n - 1));
        u32 ca = col32(stops[k]), cb = col32(stops[k + 1]);
        dl->AddRectFilledMultiColor(ImVec2(xa, cy - r), ImVec2(xb + 1, cy + r), ca, cb, cb, ca);
    }
    ImVec2 at(gx0 + (gx1 - gx0) * *t, cy);
    dl->AddCircleFilled(at, knob_r, col32(knob), 24);
    dl->AddCircle(at, knob_r, col32(0xffffff), 24, dp(2));
    return changed;
}

// Colour h, s, v (each 0 to 1) as 0xRRGGBB
static u32 opt_hsv(f32 h, f32 s, f32 v)
{
    f32 r, g, b;
    ImGui::ColorConvertHSVtoRGB(h, s, v, r, g, b);
    return (u32)(r * 255 + 0.5f) << 16 | (u32)(g * 255 + 0.5f) << 8 | (u32)(b * 255 + 0.5f);
}

// A colour row: the colour in a box as hex, and a button back to the default, which stays put and is only greyed
// while the default is in use. With `at` (the accent) the colour is a hue alone, at a lightness and chroma of its
// kind: one bar of the hues, `at` giving hue step k's colour, `step_of` a colour's step and `lock` a typed colour as
// one of its kind. Without it (the Timeline's rows) the colour is any: bars of hue, saturation and brightness, one
// under another, and what's typed is taken as it is. `slot` keeps each row's typing apart. Returns 1 while the
// colour changes, 2 when the change is done (the mouse let go), for saving it.
enum { OPT_HUE_SLOTS = 1 + ROW_COLOURS };
static i32 opt_hue_row(const char *label, const char *note, const char *id, i32 slot, u32 *value, u32 def,
                       u32 (*at)(i32) = 0, i32 (*step_of)(u32) = 0, u32 (*lock)(u32) = 0)
{
    f32 fh = ImGui::GetFrameHeight(), box_w = dp(112), gap = dp(8), cw = opt_wide_w();
    opt_row_begin(label, note, cw, at ? 0 : 3 * fh + dp(20));
    static bool unsaved[OPT_HUE_SLOTS], editing[OPT_HUE_SLOTS];
    static char typed[OPT_HUE_SLOTS][8];
    bool changed = false;
    f32 y = at ? opt_row_frame_y() : g_row.y + dp(10), x0 = g_row.x1 - cw, bx = g_row.x1 - fh - gap - box_w;
    f32 bar_w = bx - gap * 2 - x0;
    char bid[48];
    snprintf(bid, sizeof bid, "##%sbar", id);
    if (at) {
        // Every hue of the kind; the knob snaps to the nearest step
        static u32 hues[ACCENT_HUES];
        static u32 (*made_by)(i32);
        if (made_by != at) {
            made_by = at;
            for (i32 k = 0; k < ACCENT_HUES; k++) hues[k] = at(k);
        }
        f32 t = step_of(*value) / (f32)(ACCENT_HUES - 1);
        if (opt_colour_bar(bid, x0, y, bar_w, hues, ACCENT_HUES, &t, *value)) {
            u32 v = hues[(i32)floorf(t * (ACCENT_HUES - 1) + 0.5f)];
            if (v != *value) {
                *value = v;
                changed = true;
            }
        }
    } else {
        // Hue, saturation and brightness. A grey or black colour has no hue of its own, so the last one is kept
        static f32 hsv[OPT_HUE_SLOTS][3];
        static u32 from[OPT_HUE_SLOTS];
        f32 *c = hsv[slot];
        if (from[slot] != (*value | 0x1000000)) {
            f32 h, sat, v;
            u32 x = *value;
            ImGui::ColorConvertRGBtoHSV((x >> 16 & 255) / 255.f, (x >> 8 & 255) / 255.f, (x & 255) / 255.f, h, sat, v);
            if (sat > 0 && v > 0) c[0] = h;
            if (v > 0) c[1] = sat;
            c[2] = v;
        }
        enum { STOPS = 25 };
        u32 stops[3][STOPS];
        for (i32 k = 0; k < STOPS; k++) {
            f32 t = k / (f32)(STOPS - 1);
            stops[0][k] = opt_hsv(t, fmaxf(c[1], 0.5f), fmaxf(c[2], 0.6f)); // hues, always seen
            stops[1][k] = opt_hsv(c[0], t, c[2]);
            stops[2][k] = opt_hsv(c[0], c[1], t);
        }
        bool moved = false;
        for (i32 b = 0; b < 3; b++) {
            snprintf(bid, sizeof bid, "##%sbar%d", id, b);
            f32 t = c[b];
            if (opt_colour_bar(bid, x0, y + b * fh, bar_w, stops[b], STOPS, &t, *value)) {
                c[b] = t;
                moved = true;
            }
        }
        if (moved) {
            u32 v = opt_hsv(c[0] >= 1 ? 0 : c[0], c[1], c[2]);
            if (v != *value) {
                *value = v;
                changed = true;
            }
        }
        from[slot] = *value | 0x1000000;
    }
    ImDrawList *dl = ImGui::GetWindowDrawList();

    // The box: a dot of the colour, then its hex; what's typed applies once it is six digits
    f32 dot = dp(7);
    if (!editing[slot]) snprintf(typed[slot], sizeof typed[slot], "%06x", *value);
    ImGui::SetCursorScreenPos(ImVec2(bx, y));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(dp(10) + 2 * dot + dp(8), ImGui::GetStyle().FramePadding.y));
    ImGui::SetNextItemWidth(box_w);
    snprintf(bid, sizeof bid, "##%shex", id);
    bool typed_now = ImGui::InputText(bid, typed[slot], sizeof typed[slot],
                                      ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_AutoSelectAll);
    editing[slot] = ImGui::IsItemActive(); // left half-typed, it shows the colour in use again
    ImGui::PopStyleVar();
    ImVec2 dc(bx + dp(10) + dot, y + fh / 2);
    dl->AddCircleFilled(dc, dot, col32(*value));
    dl->AddCircle(dc, dot, col32(0xffffff, 0.15f), 0, dp(1));
    if (typed_now && strlen(typed[slot]) == 6) {
        u32 v = (u32)strtoul(typed[slot], 0, 16);
        if (lock) v = lock(v);
        if (v != *value) {
            *value = v;
            changed = true;
        }
    }

    ImGui::SetCursorScreenPos(ImVec2(bx + box_w + gap, y));
    kit_next_tip("Default colour");
    snprintf(bid, sizeof bid, "##%sreset", id);
    if (kit_icon_button(ICON_UNDO, bid, KIT_GHOST, *value != def)) {
        *value = def;
        changed = true;
    }
    opt_row_end();

    if (changed) unsaved[slot] = true;
    if (unsaved[slot] && !ImGui::IsMouseDown(ImGuiMouseButton_Left) && !editing[slot]) {
        unsaved[slot] = false;
        return 2;
    }
    return changed ? 1 : 0;
}

// The accent colour: the app takes it as it changes; it is saved when the change is done
static void opt_accent_row()
{
    Config &c = g_app.config;
    i32 r = opt_hue_row("Accent colour", 0, "accent", 0, &c.accent, ACCENT_DEFAULT, accent_at_step, accent_step,
                        accent_lock);
    if (r) ui_apply_accent(c.accent);
    if (r == 2) {
        log_line("options: accent %06x", c.accent);
        options_apply(0);
        r2_repage_all(); // the links' pages take it too
    }
}

// Whether the four colour pickers show: Custom pressed, or colours that are no theme
static bool g_opt_row_custom;

// The Timeline's themes (ROW_THEMES) and Custom as chips, two rows across the control column, each under a strip of
// its four categories' colours (Custom's: the ones in use). A theme's click sets them all at once and hides the
// pickers; Custom's shows them. The dim line names the theme in use, or Custom.
static void opt_row_themes()
{
    Config &c = g_app.config;
    i32 now = row_theme_of(c), chips = ROW_THEME_COUNT + 1, per = (chips + 1) / 2;
    bool custom = g_opt_row_custom || now < 0;
    f32 cw = opt_wide_w(), gap = dp(6), fh = ImGui::GetFrameHeight(), strip = dp(8);
    f32 chip_w = floorf((cw - (per - 1) * gap) / per);
    f32 cell = strip + dp(4) + fh;
    opt_row_begin("Theme", custom ? "Custom" : ROW_THEMES[now].name, cw, 2 * cell + gap + dp(24));
    f32 x = g_row.x1 - cw, y = g_row.y + dp(12);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    for (i32 t = 0; t < chips; t++) {
        bool is_custom = t == ROW_THEME_COUNT;
        f32 cx = x + (t % per) * (chip_w + gap), cy = y + (t / per) * (cell + gap);
        // The strip: the four categories' colours side by side
        i32 n = COUNT(ROW_CATEGORIES);
        f32 seg = (chip_w + dp(2)) / n;
        for (i32 i = 0; i < n; i++) {
            f32 sx = cx + seg * i;
            u32 rgb = is_custom ? c.row_colour[ROW_CATEGORIES[i]] : ROW_THEMES[t].cat[i];
            dl->AddRectFilled(ImVec2(floorf(sx), cy), ImVec2(floorf(sx + seg - dp(2)), cy + strip), col32(rgb), dp(2));
        }
        ImGui::SetCursorScreenPos(ImVec2(cx, cy + strip + dp(4)));
        char label[48];
        snprintf(label, sizeof label, "%s##rowtheme%d", is_custom ? "Custom" : ROW_THEMES[t].name, t);
        bool on = is_custom ? custom : !custom && now == t;
        if (kit_chip(label, on, 0, chip_w) && !on) {
            if (is_custom) {
                g_opt_row_custom = true;
            } else {
                g_opt_row_custom = false;
                row_theme_set(&c, t);
                log_line("options: timeline theme %s", ROW_THEMES[t].name);
                options_apply(0);
            }
            ui_wake();
        }
    }
    opt_row_end();
}

// The Timeline's four categories' colours (ROW_CATEGORIES), each any colour under Custom: the Timeline and the
// editors take them as they change; saved when the change is done
static void opt_row_colours()
{
    Config &c = g_app.config;
    opt_row_themes();
    if (g_opt_row_custom || row_theme_of(c) < 0)
        for (RowColour i : ROW_CATEGORIES) {
            char id[16];
            snprintf(id, sizeof id, "rowcol%d", i);
            i32 r = opt_hue_row(ROW_LABELS[i], 0, id, 1 + i, &c.row_colour[i], row_default(i));
            if (r) ui_wake();
            if (r == 2) {
                log_line("options: %s colour %06x", ROW_LABELS[i], c.row_colour[i]);
                options_apply(0);
            }
        }
}

// The monitor map's height, fixed so nothing moves whatever the monitors are
static const f32 OPT_MAP_H = 132;

// The corner slot c of monitor rect a..b in the map: a quarter of its width by a sixth of its height, inset
static void opt_map_corner(ImVec2 a, ImVec2 b, i32 c, ImVec2 *s0, ImVec2 *s1)
{
    f32 in = dp(5), w = floorf((b.x - a.x) * 0.26f), h = floorf((b.y - a.y) * 0.16f);
    bool right = c == CORNER_BR || c == CORNER_TR, top = c == CORNER_TR || c == CORNER_TL;
    f32 x = right ? b.x - in - w : a.x + in, y = top ? a.y + in : b.y - in - h;
    *s0 = ImVec2(x, y);
    *s1 = ImVec2(x + w, y + h);
}

// A dashed outline round a..b
static void opt_dashed_rect(ImDrawList *dl, ImVec2 a, ImVec2 b, ImU32 col)
{
    f32 dash = dp(3), gap = dp(3), t = dp(1);
    for (f32 x = a.x; x < b.x; x += dash + gap) {
        f32 x1 = fminf(x + dash, b.x);
        dl->AddRectFilled(ImVec2(x, a.y), ImVec2(x1, a.y + t), col);
        dl->AddRectFilled(ImVec2(x, b.y - t), ImVec2(x1, b.y), col);
    }
    for (f32 y = a.y; y < b.y; y += dash + gap) {
        f32 y1 = fminf(y + dash, b.y);
        dl->AddRectFilled(ImVec2(a.x, y), ImVec2(a.x + t, y1), col);
        dl->AddRectFilled(ImVec2(b.x - t, y), ImVec2(b.x, y1), col);
    }
}

static const char *const CORNER_NAMES[] = {"Bottom right", "Bottom left", "Top right", "Top left"};

// The monitors as Windows lays them out, to scale, cw x OPT_MAP_H from the cursor. `shown` is the monitor picked
// (an output index), outlined in the accent with its four corner slots, `corner` filled in as a small toast. The
// monitor recorded has a red dot. A click on a monitor picks it, on a corner slot (of any monitor) it and the
// corner: *mon_out / *corner_out, true. Greyed and still while `live` is false.
static bool opt_monitor_map(const char *id, i32 shown, PopupCorner corner, bool live, i32 *mon_out, PopupCorner *corner_out)
{
    OptionsUi &o = g_app.options;
    f32 cw = opt_wide_w(), h = dp(OPT_MAP_H);
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::PushID(id);
    if (!live) ImGui::BeginDisabled();
    bool clicked = ImGui::InvisibleButton("##map", ImVec2(cw, h));
    if (!live) ImGui::EndDisabled();
    ImGui::PopID();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    i32 n = o.monitor_count;
    if (n <= 0) {
        opt_text_at(dl, g_font, ImVec2(a.x, floorf(a.y + (h - g_font->FontSize) / 2)), COL_DIM, "No monitor found", a.x + cw);
        return false;
    }
    // The desktop's bounds, scaled into the box and centred
    RECT all = g_monitor_rect[0];
    for (i32 i = 1; i < n; i++) {
        const RECT &r = g_monitor_rect[i];
        all.left = r.left < all.left ? r.left : all.left;
        all.top = r.top < all.top ? r.top : all.top;
        all.right = r.right > all.right ? r.right : all.right;
        all.bottom = r.bottom > all.bottom ? r.bottom : all.bottom;
    }
    f32 dw = (f32)(all.right - all.left), dh = (f32)(all.bottom - all.top);
    f32 sc = fminf(cw / fmaxf(dw, 1), h / fmaxf(dh, 1));
    ImVec2 o0(floorf(a.x + (cw - dw * sc) / 2), floorf(a.y + (h - dh * sc) / 2));
    ImVec2 mouse = ImGui::GetIO().MousePos;
    bool over = live && ImGui::IsItemHovered();
    f32 alpha = live ? 1 : 0.4f;
    i32 rec = g_app.config.output_idx;
    bool picked = false;
    for (i32 i = 0; i < n; i++) {
        const RECT &r = g_monitor_rect[i];
        f32 gap = dp(2);
        ImVec2 m0(floorf(o0.x + (r.left - all.left) * sc) + gap, floorf(o0.y + (r.top - all.top) * sc) + gap);
        ImVec2 m1(floorf(o0.x + (r.right - all.left) * sc) - gap, floorf(o0.y + (r.bottom - all.top) * sc) - gap);
        bool on = i == shown, hot = over && mouse.x >= m0.x && mouse.x < m1.x && mouse.y >= m0.y && mouse.y < m1.y;
        f32 rr = dp(6);
        dl->AddRectFilled(m0, m1, col32(on || hot ? COL_HOVER : COL_PANEL2, alpha), rr);
        dl->AddRect(m0, m1, col32(on ? COL_ACCENT : COL_LINE, alpha), rr, 0, on ? dp(2) : dp(1));
        // Its number, centred, with the recorded one's dot after it
        char num[8];
        snprintf(num, sizeof num, "%d", i + 1);
        ImVec2 ts = g_font_bold->CalcTextSizeA(g_font_bold->FontSize, FLT_MAX, 0, num);
        ImVec2 tc(floorf((m0.x + m1.x - ts.x) / 2), floorf((m0.y + m1.y - ts.y) / 2));
        dl->AddText(g_font_bold, g_font_bold->FontSize, tc, col32(on ? COL_TEXT : COL_DIM, alpha), num);
        if (i == rec) dl->AddCircleFilled(ImVec2(tc.x + ts.x + dp(7), tc.y + ts.y / 2), dp(3), col32(COL_RED, alpha));
        // Corner slots: the picked monitor's always, the one under the mouse's too
        i32 hot_corner = -1;
        if (on || hot)
            for (i32 c = 0; c < 4; c++) {
                ImVec2 s0, s1;
                opt_map_corner(m0, m1, c, &s0, &s1);
                bool chot = hot && mouse.x >= s0.x && mouse.x < s1.x && mouse.y >= s0.y && mouse.y < s1.y;
                if (chot) hot_corner = c;
                if (on && c == corner) {
                    dl->AddRectFilled(s0, s1, col32(COL_PANEL, alpha), dp(3));
                    dl->AddRect(s0, s1, col32(COL_ACCENT, alpha), dp(3), 0, dp(1));
                } else {
                    opt_dashed_rect(dl, s0, s1, col32(chot ? COL_TEXT : COL_DIM, alpha * (on ? 1 : 0.6f)));
                }
            }
        if (live) {
            char tip[160];
            if (hot_corner >= 0) {
                ImVec2 s0, s1;
                opt_map_corner(m0, m1, hot_corner, &s0, &s1);
                kit_tip_rect(s0, s1, CORNER_NAMES[hot_corner]);
            } else {
                char name[96], note[64];
                monitor_label(i, name, sizeof name);
                monitor_note(i, note, sizeof note);
                snprintf(tip, sizeof tip, "%s, %s%s", name, note, i == rec ? ", recorded" : "");
                kit_tip_rect(m0, m1, tip);
            }
        }
        if (clicked && hot && !picked) {
            picked = true;
            *mon_out = i;
            *corner_out = hot_corner >= 0 ? (PopupCorner)hot_corner : corner;
        }
    }
    return picked;
}

// The map at a glance, h high from `a` and at most max_w wide, against the right of that: the monitors as outlines,
// the one picked in the accent with a dot in its corner. Returns the width it took.
static f32 opt_mini_map(ImVec2 a, f32 h, f32 max_w, i32 shown, PopupCorner corner)
{
    i32 n = g_app.options.monitor_count;
    if (n <= 0) return 0;
    RECT all = g_monitor_rect[0];
    for (i32 i = 1; i < n; i++) {
        const RECT &r = g_monitor_rect[i];
        all.left = r.left < all.left ? r.left : all.left;
        all.top = r.top < all.top ? r.top : all.top;
        all.right = r.right > all.right ? r.right : all.right;
        all.bottom = r.bottom > all.bottom ? r.bottom : all.bottom;
    }
    f32 dw = (f32)(all.right - all.left), dh = (f32)(all.bottom - all.top);
    f32 sc = fminf(max_w / fmaxf(dw, 1), h / fmaxf(dh, 1)), w = floorf(dw * sc);
    ImVec2 o0(a.x + max_w - w, floorf(a.y + (h - dh * sc) / 2));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    for (i32 i = 0; i < n; i++) {
        const RECT &r = g_monitor_rect[i];
        f32 gap = dp(1);
        ImVec2 m0(floorf(o0.x + (r.left - all.left) * sc) + gap, floorf(o0.y + (r.top - all.top) * sc) + gap);
        ImVec2 m1(floorf(o0.x + (r.right - all.left) * sc) - gap, floorf(o0.y + (r.bottom - all.top) * sc) - gap);
        bool on = i == shown;
        dl->AddRectFilled(m0, m1, col32(on ? COL_HOVER : COL_PANEL2), dp(2));
        dl->AddRect(m0, m1, col32(on ? COL_ACCENT : COL_LINE), dp(2), 0, dp(1));
        if (on) {
            f32 in = dp(4);
            bool right = corner == CORNER_BR || corner == CORNER_TR, top = corner == CORNER_TR || corner == CORNER_TL;
            dl->AddCircleFilled(ImVec2(right ? m1.x - in : m0.x + in, top ? m0.y + in : m1.y - in), dp(2), col32(COL_ACCENT));
        }
    }
    return w;
}

// The output index a popup monitor setting shows on the map: POPUP_RECORDED is the monitor recorded; one no longer
// connected shows as the first.
static i32 opt_map_index(i32 v)
{
    i32 n = g_app.options.monitor_count;
    if (v == POPUP_RECORDED) v = g_app.config.output_idx;
    return v >= 0 && v < n ? v : 0;
}

// A pick on the map as a setting: the monitor recorded stays POPUP_RECORDED, so it follows Recording's monitor
static i32 opt_map_value(i32 i) { return i == g_app.config.output_idx ? POPUP_RECORDED : i; }

// Popups (Config.popup_monitor, popup_corner): the map alone. Other place in games: a switch, off as
// POPUP_AS_NORMAL; on, a map of its own (popup_monitor_game, popup_corner_game) under it, starting from Popups'.
// Both behind "Popup areas": closed (as it starts), the row has the normal choice as a mini map and Edit; open, the
// two rows follow it.
static void opt_popup_maps()
{
    Config &c = g_app.config;
    static i32 listed_frame = -100;
    static bool open;
    if (ImGui::GetFrameCount() > listed_frame + 1) options_list_monitors(); // entered again: the monitors may have changed
    listed_frame = ImGui::GetFrameCount();
    f32 cw = opt_wide_w(), mh = dp(OPT_MAP_H), pad = dp(12);

    f32 edit_w = dp(84), mini_w = dp(64), mini_h = dp(20);
    opt_row_begin("Popup areas", 0, mini_w + dp(12) + edit_w);
    f32 fy = opt_row_frame_y();
    ImVec2 ma(g_row.x1 - edit_w - dp(12) - mini_w, floorf(g_row.y + (g_row.h - mini_h) / 2));
    opt_mini_map(ma, mini_h, mini_w, opt_map_index(c.popup_monitor), c.popup_corner);
    ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - edit_w, fy));
    bool flip = kit_button(open ? "Edit  " ICON_CHEVRON_UP "##popupareas" : "Edit  " ICON_DOWN "##popupareas", KIT_SECONDARY,
                           ImVec2(edit_w, 0));
    kit_tip(open ? "Hide where the popups go" : "Where the popups go: a monitor and a corner");
    if (flip) {
        open = !open;
        dev_click("options", "popup areas", open ? "open" : "shut");
    }
    opt_row_end();
    if (!open) return;

    opt_row_begin("Popups", 0, cw, mh + 2 * pad);
    ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - cw, g_row.y + pad));
    i32 mon;
    PopupCorner corner;
    if (opt_monitor_map("popups", opt_map_index(c.popup_monitor), c.popup_corner, true, &mon, &corner)) {
        c.popup_monitor = opt_map_value(mon);
        c.popup_corner = corner;
        log_line("options: popups on %d, %s", c.popup_monitor, corner_name(corner));
        options_apply(0);
    }
    opt_row_end();

    bool other = c.popup_monitor_game != POPUP_AS_NORMAL;
    if (opt_row_toggle("Other place in games", 0, "##popupsgameon", &other)) {
        c.popup_monitor_game = other ? c.popup_monitor : POPUP_AS_NORMAL;
        c.popup_corner_game = c.popup_corner;
        log_line("options: popups in games %d", c.popup_monitor_game);
        options_apply(0);
    }
    if (!other) return;
    opt_row_begin(0, 0, cw, mh + 2 * pad);
    ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - cw, g_row.y + pad));
    if (opt_monitor_map("popupsgame", opt_map_index(c.popup_monitor_game), c.popup_corner_game, true, &mon, &corner)) {
        c.popup_monitor_game = opt_map_value(mon);
        c.popup_corner_game = corner;
        log_line("options: popups in games on %d, %s", c.popup_monitor_game, corner_name(corner));
        options_apply(0);
    }
    opt_row_end();
}

// Playable copies of edits turned off, not saved yet: the copies show as going until Save turns render_edits off
// or the undo button drops it.
static bool g_render_edits_off;

// Playable copies of edits (render_edits): a bar of the clips' space with the rendered copies at its end and their
// size beside it, then Save, undo and the switch, in fixed slots. Turning it off is a draft that shows the copies
// going; turning it on applies at once.
static void opt_copies_row()
{
    Config &c = g_app.config;
    const Library &lib = g_app.library;
    bool &off = g_render_edits_off;
    if (!c.render_edits) off = false;
    i64 copies_bytes = 0, clips_bytes = 0;
    i32 copies = render_copies(&copies_bytes);
    for (i32 i = 0; i < lib.item_count; i++) clips_bytes += (i64)lib.items[i].size;
    char size[32], sub[96];
    bytes_text(copies_bytes, size, sizeof size);
    u32 sub_col = COL_DIM;
    if (off && copies) {
        snprintf(sub, sizeof sub, "Save frees %d cop%s, %s", copies, copies == 1 ? "y" : "ies", size);
        sub_col = COL_RED;
    } else if (off || !c.render_edits) str_set(sub, "Edits play only in the library");
    else str_set(sub, "Edited clips in Clips play as edited anywhere");
    f32 cw = opt_wide_w(), fh = ImGui::GetFrameHeight(), gap = dp(8), save_w = dp(72), toggle_w = kit_px(36);
    f32 text_w_ = dp(72), bar_w = cw - text_w_ - save_w - fh - toggle_w - 4 * gap, bh = dp(OPT_BAR_H);
    opt_find("Playable copies of edits");
    opt_row_begin(0, 0, cw, dp(52));
    opt_row_lines("Playable copies of edits", g_font, sub, sub_col, false, g_row.x1 - cw - dp(20));
    f32 x = g_row.x1 - cw, y = opt_row_frame_y();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 a(x, floorf(g_row.y + (g_row.h - bh) / 2)), z(x + bar_w, a.y + bh);
    dl->AddRectFilled(a, z, col32(COL_PANEL2), dp(3));
    i64 total = clips_bytes + copies_bytes;
    if (total > 0) {
        f32 cx = floorf(a.x + bar_w * (f32)((f64)clips_bytes / total));
        dl->PushClipRect(a, ImVec2(cx, z.y), true);
        dl->AddRectFilled(a, z, col32(COL_BLUE, 0.8f), dp(3));
        dl->PopClipRect();
        if (copies_bytes > 0) {
            dl->PushClipRect(ImVec2(fminf(cx, z.x - dp(3)), a.y), z, true);
            dl->AddRectFilled(a, z, col32(off ? COL_RED : COL_OK), dp(3));
            dl->PopClipRect();
        }
    }
    ImGui::SetCursorScreenPos(a);
    ImGui::InvisibleButton("##copiesbar", ImVec2(bar_w, bh));
    char clips_text[32], tip[96];
    bytes_text(clips_bytes, clips_text, sizeof clips_text);
    snprintf(tip, sizeof tip, "Clips %s, playable copies %s", clips_text, size);
    kit_tip(tip);
    opt_text_at(dl, g_font_small, ImVec2(z.x + dp(10), floorf(a.y + (bh - g_font_small->FontSize) / 2)),
                off && copies ? COL_RED : COL_DIM, copies ? size : "None", z.x + dp(10) + text_w_);
    f32 bx = z.x + gap + text_w_ + gap;
    ImGui::SetCursorScreenPos(ImVec2(bx, y));
    if (kit_button("Save##copiessave", KIT_PRIMARY, ImVec2(save_w, 0), off)) {
        c.render_edits = false;
        off = false;
        log_line("options: playable copies of edits off, %d copies go", copies);
        options_apply(0);
    }
    ImGui::SetCursorScreenPos(ImVec2(bx + save_w + gap, y));
    kit_next_tip("Put it back");
    if (kit_icon_button(ICON_UNDO, "##copiesundo", KIT_GHOST, off)) off = false;
    ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - toggle_w, y));
    bool v = c.render_edits && !off;
    if (kit_toggle("##renderedits", &v)) {
        if (!v) off = true;
        else if (off) off = false;
        else {
            c.render_edits = true;
            log_line("options: playable copies of edits on");
            options_apply(0);
        }
    }
    opt_row_end();
}

// Other apps' clips: the folders whose videos show in the library too (Config.watch_dirs). Each folder another
// recorder on the PC saves to (watch_found) has a row of its own with a switch, whether it's shown or not; one added
// by hand has a row while it's shown, with a button that takes it off. Each row opens its folder too.
static void opt_watch_rows(Config &c)
{
    static Path found[WATCH_MAX];
    static const char *from[WATCH_MAX];
    static i32 found_count, read_frame;
    i32 frame = ImGui::GetFrameCount();
    if (!read_frame || frame - read_frame > 1) found_count = watch_found(found, from, WATCH_MAX); // on coming into view
    read_frame = frame;

    f32 fh = ImGui::GetFrameHeight(), gap = dp(8), toggle_w = kit_px(36);
    bool changed = false;
    opt_row_begin("Other apps' clips", "Videos in these folders and the ones right under them show in the library", fh);
    kit_next_tip("Add a folder");
    Path picked = {};
    if (kit_icon_button(ICON_ADD, "##watchadd", KIT_SECONDARY, c.watch_count < WATCH_MAX) &&
        pick_folder(c.save_dir, &picked)) {
        watch_tidy(picked.s);
        bool have = false;
        for (i32 i = 0; i < c.watch_count; i++) have |= !_wcsicmp(c.watch_dirs[i].s, picked.s);
        if (!have) {
            c.watch_dirs[c.watch_count++] = picked;
            changed = true;
        }
    }
    opt_row_end();

    auto shown_at = [&](const Path &p) {
        for (i32 i = 0; i < c.watch_count; i++)
            if (!_wcsicmp(c.watch_dirs[i].s, p.s)) return i;
        return -1;
    };
    auto row = [&](const char *name, const Path &p, i32 id) {
        char sub[MAX_PATH * 3];
        wide_to_utf8(p.s, sub, sizeof sub);
        char sid[16];
        snprintf(sid, sizeof sid, "watch%d", id); // a name, not id: the page's other rows push numbers
        ImGui::PushID(sid);
        opt_row_begin(name, sub, fh + gap + toggle_w);
        f32 y = opt_row_frame_y();
        ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - toggle_w - gap - fh, y));
        kit_next_tip("Open the folder");
        if (kit_icon_button(ICON_FOLDER, "##open", KIT_GHOST)) opt_open_dir(p);
        ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - toggle_w, y));
    };
    for (i32 f = 0; f < found_count; f++) {
        i32 at = shown_at(found[f]);
        row(from[f], found[f], f);
        bool on = at >= 0;
        if (kit_toggle("##on", &on)) {
            if (!on) c.watch_dirs[at] = c.watch_dirs[--c.watch_count];
            else if (c.watch_count < WATCH_MAX) c.watch_dirs[c.watch_count++] = found[f];
            changed = true;
        }
        opt_row_end();
        ImGui::PopID();
    }
    // Discord's clips: the folder picked in Discord's own settings, picked here again (Config.discord_dir)
    {
        char sub[MAX_PATH * 3] = "From Discord's Settings > Clips";
        if (c.discord_dir.s[0]) wide_to_utf8(c.discord_dir.s, sub, sizeof sub);
        opt_row_begin("Discord", sub, fh + gap + fh);
        f32 y = opt_row_frame_y();
        kit_next_tip("Choose the folder");
        Path pick = {};
        if (kit_icon_button(ICON_FOLDER, "##discord", KIT_SECONDARY) &&
            pick_folder(c.discord_dir.s[0] ? c.discord_dir : c.save_dir, &pick)) {
            watch_tidy(pick.s);
            if (_wcsicmp(pick.s, c.discord_dir.s)) {
                c.discord_dir = pick;
                changed = true;
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - fh, y));
        kit_next_tip("Stop showing it");
        if (kit_icon_button(ICON_CLOSE, "##discordoff", KIT_GHOST, c.discord_dir.s[0] != 0)) {
            c.discord_dir = {};
            changed = true;
        }
        opt_row_end();
    }
    for (i32 i = 0; i < c.watch_count; i++) {
        bool is_found = false;
        for (i32 f = 0; f < found_count; f++) is_found |= !_wcsicmp(found[f].s, c.watch_dirs[i].s);
        if (is_found) continue;
        row("Folder", c.watch_dirs[i], WATCH_MAX + i);
        ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - fh, opt_row_frame_y()));
        kit_next_tip("Stop showing it");
        if (kit_icon_button(ICON_CLOSE, "##off", KIT_GHOST)) {
            memmove(c.watch_dirs + i, c.watch_dirs + i + 1, (c.watch_count - i - 1) * sizeof c.watch_dirs[0]);
            c.watch_count--;
            changed = true;
        }
        opt_row_end();
        ImGui::PopID();
    }
    if (changed) {
        log_line("options: %d other apps' folders", c.watch_count);
        options_apply(0);
        library_rescan();
    }
}

static bool g_opt_show_folders; // "show folders": Storage scrolled to its Folders
static bool g_opt_show_row_colours; // "show timeline-colours": General scrolled to Look's Theme row
static bool g_opt_show_sounds;      // "show sounds": General scrolled to Sounds
static bool g_opt_show_startup; // "show startup": General scrolled to its Startup
static bool g_opt_show_reset;   // "show reset-settings": General's Startup with Reset all settings' confirm open

static bool install_start(const wchar_t *exe, const wchar_t *args, DWORD *pid); // install.cpp

// Reset all settings' confirm: what is cleared and what is kept (the privacy choices too), side by side. Reset
// starts rekodr.exe reset-settings (install.cpp), which quits this Rekodr, resets the settings and starts it again at
// its first-run setup.
static void opt_reset_popup()
{
    ImGui::SetNextWindowSize(ImVec2(kit_px(600), 0));
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!kit_modal_begin("reset settings", 18)) return;
    kit_heading("Reset all settings");
    ImGui::Dummy(ImVec2(0, dp(4)));
    ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_DIM));
    ImGui::TextUnformatted(APP_NAME " restarts at its first-run setup.");
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0, dp(12)));
    struct Row { const char *icon, *what, *detail; };
    static const Row CLEARED[] = {
        {ICON_SLIDERS, "Settings", "Options, clip key, app list"},
        {ICON_LINK, "Sign-ins", "Cloudflare and the service key"},
        {ICON_REFRESH, "Caches", "Game art and thumbnails"},
        {ICON_SERVER, "Your add-ons", "Plugins and added upload servers"},
    };
    static const Row KEPT[] = {
        {ICON_VIDEO, "Clips", "With names, games and markers"},
        {ICON_LIBRARY, "Sessions", "With their footage"},
        {ICON_FOLDER, "Folders", "Buffer, save and backup"},
        {ICON_VIEW, "Privacy and updates", "Stats, crash reports, game lookup"},
    };
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 a = ImGui::GetCursorScreenPos();
    f32 w = ImGui::GetContentRegionAvail().x, gap = dp(12), cw = (w - gap) / 2, isz = dp(18), rh = dp(46);
    f32 pad = dp(14), head = g_font_small->FontSize + dp(10);
    f32 ch = pad + head + rh * COUNT(KEPT) + pad - dp(6);
    for (i32 col = 0; col < 2; col++) {
        const Row *rows = col ? KEPT : CLEARED;
        i32 rows_n = col ? COUNT(KEPT) : COUNT(CLEARED);
        u32 tint = col ? COL_OK : COL_WARN;
        f32 x0 = a.x + col * (cw + gap), x1 = x0 + cw, y = a.y + pad;
        dl->AddRectFilled(ImVec2(x0, a.y), ImVec2(x1, a.y + ch), col32(COL_PANEL), dp(12));
        dl->AddRectFilled(ImVec2(x0, a.y), ImVec2(x0 + dp(4), a.y + ch), col32(tint), dp(12), ImDrawFlags_RoundCornersLeft);
        opt_text_at(dl, g_font_small, ImVec2(x0 + pad, y), tint, col ? "KEPT" : "CLEARED", x1);
        y += head;
        for (i32 i = 0; i < rows_n; i++) {
            const Row &r = rows[i];
            f32 th = g_font_bold->FontSize + dp(2) + g_font_small->FontSize, ty = floorf(y + (rh - th) / 2);
            dl->AddText(g_font_icon, isz, ImVec2(x0 + pad, floorf(y + (rh - isz) / 2)), col32(tint), r.icon);
            f32 tx = x0 + pad + isz + dp(14);
            opt_text_at(dl, g_font_bold, ImVec2(tx, ty), COL_TEXT, r.what, x1 - pad);
            opt_text_at(dl, g_font_small, ImVec2(tx, ty + g_font_bold->FontSize + dp(2)), COL_DIM, r.detail, x1 - pad);
            y += rh;
        }
    }
    ImGui::Dummy(ImVec2(w, ch + dp(18)));
    f32 bw = dp(120);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + w - bw * 2 - dp(8));
    if (kit_button("Cancel##optreset", KIT_SECONDARY, ImVec2(bw, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        dev_click("options", "reset settings cancel");
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine(0, dp(8));
    if (kit_button("Reset##optreset", KIT_DANGER, ImVec2(bw, 0))) {
        log_line("options: reset all settings");
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(0, self, MAX_PATH);
        install_start(self, L"reset-settings", 0);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// Where the game with the key chosen is in the list of keys; -1 when none is chosen or it's gone from the list.
static i32 art_pick_at(const char *const *keys, i32 count, const char *chosen)
{
    if (!chosen[0]) return -1;
    for (i32 i = 0; i < count; i++)
        if (!strcmp(keys[i], chosen)) return i;
    return -1;
}

// The games a Game art report can be about: the player's games the service knows, the ones heard last first (the
// one in front among them). The list is made again every 2 s and keeps the pick by its key; none is picked at first.
struct ArtGames {
    enum { MAX = 40 };
    struct Pick { char name[64], key[64]; i64 heard; };
    Pick games[MAX];
    const char *names[MAX], *keys[MAX];
    i32 count, at;
    u64 read_ms;
    char chosen_key[64];
};
static ArtGames g_art_games;

static void art_games_refresh(const Config &c, u64 now)
{
    ArtGames &l = g_art_games;
    if (l.read_ms && now - l.read_ms <= 2000) return;
    l.read_ms = now;
    l.count = 0;
    for (i32 i = 0; i < c.app_count; i++) {
        const AppInfo &a = c.apps[i];
        char key[64];
        if (a.category != CAT_GAME || !a.name.s[0] || !gamedb_key_for(a.name.s, key, sizeof key)) continue;
        i64 heard = !_stricmp(a.exe.s, g_app.audio.game.s) ? INT64_MAX : a.last_heard_us;
        i32 slot = -1;
        for (i32 j = 0; j < l.count && slot < 0; j++) if (!strcmp(l.games[j].key, key)) slot = j; // one row a game
        if (slot < 0 && l.count < ArtGames::MAX) slot = l.count++, l.games[slot].heard = INT64_MIN;
        if (slot < 0) { // full: it takes the place of the one heard longest ago
            slot = 0;
            for (i32 j = 1; j < l.count; j++) if (l.games[j].heard < l.games[slot].heard) slot = j;
        }
        if (l.games[slot].heard >= heard) continue;
        ArtGames::Pick &g = l.games[slot];
        str_set(g.name, a.name.s);
        str_set(g.key, key);
        g.heard = heard;
    }
    for (i32 i = 1; i < l.count; i++) // the ones heard last first
        for (i32 j = i; j > 0 && l.games[j].heard > l.games[j - 1].heard; j--) {
            ArtGames::Pick t = l.games[j];
            l.games[j] = l.games[j - 1];
            l.games[j - 1] = t;
        }
    for (i32 i = 0; i < l.count; i++) {
        l.names[i] = l.games[i].name;
        l.keys[i] = l.games[i].key;
    }
    l.at = art_pick_at(l.keys, l.count, l.chosen_key);
}

static void opt_general_look(Config &c)
{
    opt_section("LOOK");
    opt_card_begin();
    opt_accent_row();
    static const char *const clocks[] = {"12-hour", "24-hour"}, *const clock_notes[] = {"9:04 pm", "21:04"};
    i32 clock = c.clock_24h ? 1 : 0;
    if (opt_row_combo("Clock", 0, "##clock", clocks, clock_notes, 2, &clock, dp(200))) {
        c.clock_24h = clock == 1;
        log_line("options: %s clock", c.clock_24h ? "24-hour" : "12-hour");
        options_apply(0);
    }
    if (opt_row_toggle("Tooltips", "Point at a button to see what it does and its key", "##tooltips", &c.tooltips)) {
        log_line("options: tooltips %s", c.tooltips ? "on" : "off");
        options_apply(0);
    }
    if (opt_row_toggle("Flat look", "Plain flat colours: no game art behind the window, no grain", "##flatlook",
                       &c.flat_look)) {
        log_line("options: flat look %s", c.flat_look ? "on" : "off");
        options_apply(0);
    }
    // Where the toasts go: Clip saved, Session ended and the marker window, a monitor and a corner on a map of them.
    // In games picks another while a game is in front. Clip saved popup picks how Clip saved shows over a game:
    // whole, the small pill or not at all.
    opt_popup_maps();
    opt_row_begin("Clip saved popup", "Over a game. A game can have its own, in Apps", 
                  kit_chip_row_w(TOAST_CLIP_CHIPS + TOAST_CLIP_FULL, TOAST_CLIP_OFF + 1 - TOAST_CLIP_FULL));
    if (toast_clip_chips("clip", TOAST_CLIP_FULL, &c.toast_clip)) {
        log_line("options: clip saved popup: %s", toast_clip_name(c.toast_clip));
        options_apply(0);
    }
    opt_row_end();
    if (g_opt_show_row_colours) { // "show timeline-colours": scrolled to here, once
        ImGui::SetScrollHereY(0);
        g_opt_show_row_colours = false;
    }
    opt_row_colours();
    opt_card_end();
    if (g_opt_show_sounds) { // "show sounds": scrolled to here, once
        ImGui::SetScrollHereY(0);
        g_opt_show_sounds = false;
    }
    opt_sounds_card(c);
}

static void opt_general_sessions(Config &c)
{
    opt_section("SESSIONS");
    opt_card_begin();
    if (opt_row_f32("Gap that ends a session", "How long a game can be away before its session ends", "##gap",
                    &c.session_gap_min, 0.5, 600, "min")) {
        log_line("options: session gap %g min", c.session_gap_min);
        options_apply(0);
    }
    if (opt_row_f32("Shortest session to offer", "Each game asks, always saves or never: Recording settings in its menu under Apps", "##minlen",
                    &c.session_min_length_min, 0, 1440, "min")) {
        log_line("options: shortest session %g min", c.session_min_length_min);
        options_apply(0);
    }
    opt_card_end();
}

static void opt_storage_folders(Config &c)
{
    if (g_opt_show_folders) { // "show folders": scrolled to here, once
        ImGui::SetScrollHereY(0);
        g_opt_show_folders = false;
    }
    opt_section("FOLDERS");
    opt_card_begin();
    if (opt_row_folder("Save folder", "Clips and sessions, in a folder per year", "save", &c.save_dir, save_folder_in))
        options_apply(0);
    Path projects = projects_root(), was = projects;
    if (opt_row_folder("Projects folder", "Exports for other editors, a folder for each video", "projects", &projects,
                       projects_folder_in)) {
        projects_move(was, projects);
        c.projects_dir = projects;
        options_apply(0);
    }
    opt_buffer_row(c);
    opt_old_buffer_rows();
    opt_cache_rows(c);
    opt_watch_rows(c);
    {
        char held[32], sub[160];
        bytes_text((i64)g_lib_folder_bytes, held, sizeof held);
        snprintf(sub, sizeof sub, "The Library warns past this. They hold %s now; nothing is deleted. 0 = never", held);
        if (opt_row_f32("Warn when clips pass", sub, "##folderwarn", &c.folder_warn_gb, 0, 100000, "GB")) {
            log_line("options: warn past %g GB of clips", c.folder_warn_gb);
            options_apply(0);
        }
    }
    if (opt_row_f32("Keep share copies for",
                    "Share's small copies go this long after they were last shared. Clips stay", "##share",
                    &c.share_keep_days, 0.1, 365, "days")) {
        log_line("options: share copies kept %g days", c.share_keep_days);
        options_apply(0);
    }
    opt_copies_row();
    opt_row_begin("Keep clips at",
                  "Lower makes smaller files, once no game is played. A game can have its own, in Apps",
                  kit_chip_row_w(SAVE_H_CHIPS + 1, COUNT(SAVE_H_CHIPS) - 1));
    if (save_h_chips("keep", false, &c.save_h)) {
        log_line("options: clips kept at %d (0 = as recorded)", c.save_h);
        options_apply(0);
    }
    opt_row_end();
    opt_card_end();
}

static void opt_storage_names(Config &c)
{
    opt_section("FILE NAMES");
    opt_card_begin();
    // What clips and what sessions are named, each its own template: with what a save of the game in front would be
    // called now under the name, and a line of chips under the field that add the game, the date or the time to its
    // end (the last one puts the default back)
    for (i32 session = 0; session < 2; session++) {
        char *tmpl = session ? c.session_names : c.clip_names;
        ImGui::PushID(session);
        f32 field_w = fmaxf(dp(220), fminf(dp(420), (g_card.w - 2 * dp(OPT_PAD)) * 0.55f));
        char example[256], sub[320];
        save_file_name(g_app.audio.game.s, "", now_us(), session, example, sizeof example);
        snprintf(sub, sizeof sub, "As in %s", example);
        opt_row_begin(session ? "Session names" : "Clip names", sub, field_w);
        char text[sizeof c.clip_names];
        const char *picked = 0;
        if (opt_text("##names", tmpl, field_w, 0, SAVE_NAME_DEFAULT, text, sizeof text)) {
            char *t = trim(text);
            picked = *t ? t : SAVE_NAME_DEFAULT;
        }
        opt_row_end();

        static const char *const labels[] = {"Game", "Date", "Time", ICON_UNDO};
        static const char *const adds[] = {"{game}", "{MM}-{DD}", "{hh}-{mm}", 0};
        f32 pad = kit_px(14), gap = dp(6), chips_w = 0;
        for (i32 i = 0; i < COUNT(labels); i++) chips_w += text_w(g_font, labels[i]) + 2 * pad + (i ? gap : 0);
        opt_row_begin(0, 0, field_w, dp(40), false);
        ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - chips_w, ImGui::GetCursorScreenPos().y));
        for (i32 i = 0; i < COUNT(labels); i++) {
            if (i) ImGui::SameLine(0, gap);
            char id[48];
            snprintf(id, sizeof id, "%s##namechip%d", labels[i], i);
            if (!kit_chip(id, false, 0, text_w(g_font, labels[i]) + 2 * pad)) continue;
            if (!adds[i]) picked = SAVE_NAME_DEFAULT;
            else {
                size_t n = strlen(tmpl);
                bool space = n && tmpl[n - 1] != ' ';
                snprintf(text, sizeof text, "%s%s%s", tmpl, space ? " " : "", adds[i]);
                picked = text;
            }
        }
        opt_row_end();

        if (picked && strcmp(picked, tmpl)) {
            snprintf(tmpl, sizeof c.clip_names, "%s", picked);
            log_line("options: %s names %s", session ? "session" : "clip", tmpl);
            options_apply(0);
            library_rescan(); // names are read with the template
        }
        ImGui::PopID();
    }
    opt_card_end();
}

// Where options_show_service goes, at the cursor: scrolled to once, and lit for a moment; `h` is the row's height from
// the frame before
static void opt_service_mark(f32 h)
{
    ImVec2 a = ImGui::GetCursorScreenPos();
    if (g_opt_show_service) {
        ImGui::SetScrollHereY(0.3f);
        g_opt_show_service = false;
    }
    f64 lit = ImGui::GetTime() - g_opt_service_lit;
    if (g_opt_service_lit > 0 && lit < OPT_LIT_S && h > 0)
        ImGui::GetWindowDrawList()->AddRectFilled(a, ImVec2(a.x + ImGui::GetContentRegionAvail().x, a.y + h),
                                                  col32(COL_ACCENT, 0.25f * (f32)(1 - lit / OPT_LIT_S)), kit_px(6));
}

static void opt_general_privacy(Config &c)
{
    if (opt_section("PRIVACY", "Privacy policy")) g_app.ui.privacy_open = true;
    opt_card_begin();
    ImVec2 lookup0 = ImGui::GetCursorScreenPos();
    static f32 lookup_h; // the row's height, from the frame before
    if (!c.game_lookup) opt_service_mark(lookup_h); // the service's switch is off while games aren't looked up
    opt_wrap();
    if (opt_row_toggle("Look up games online", "Names, icons and art for your games. Sends each game's exe and folder names, store id and other install clues, such as which mods it uses, plus what you search for and pick; counted per game to name games better. Never a path. Applies from the next start",
                       "##lookup", &c.game_lookup)) {
        log_line("options: look up games %s", c.game_lookup ? "on" : "off");
        options_apply(0);
    }
    lookup_h = ImGui::GetCursorScreenPos().y - lookup0.y;
    ImGui::BeginDisabled(!c.game_lookup);
    opt_wrap();
    if (opt_row_toggle("Send usage stats", "Once a day: version, Windows build, encoder, fps and height, counts of clips, saves, shares, links and slow-PC warnings, and per game the play time and clips. How it runs: your CPU, graphics card, RAM and monitors (models and sizes), load and lost frames while recording, start, save, share and upload times, crashes, and which features you use. Your settings when they change, at most weekly: values only, for folders, keys, hotkeys and anything you typed only whether you changed it. With sharing set up, if Cloudflare charges you or a limit stops sharing: one report with your clip pages' counters and a few scrubbed sharing log lines. No names, paths or files",
                       "##stats", &c.send_stats)) {
        c.development_asked = true;
        log_line("options: usage stats %s", c.send_stats ? "on" : "off");
        options_apply(0);
    }
    opt_wrap();
    if (opt_row_toggle("Send crash reports", "After a crash or freeze, the next start sends where it stopped and the log's last lines, without your folder names, window titles or links. On a PC with more than one graphics card, or when a video encoder fails, also a graphics report: the cards, drivers, monitors, encoder and frame rate",
                       "##crashes", &c.send_crashes)) {
        c.development_asked = true;
        log_line("options: crash reports %s", c.send_crashes ? "on" : "off");
        options_apply(0);
    }
    ImGui::EndDisabled();
    opt_card_end();
}

static void opt_general_games(Config &c)
{
    opt_section("GAMES");
    opt_card_begin();
    ImGui::BeginDisabled(!c.game_lookup);
    bool service = c.art_service.s[0] != 0;
    ImVec2 lit0 = ImGui::GetCursorScreenPos();
    static f32 lit_h; // the row's height, from the frame before
    if (c.game_lookup) opt_service_mark(lit_h);
    opt_wrap();
    if (opt_row_toggle("Use " APP_NAME "'s service", "Game art and clip page updates",
                       "##artservice", &service)) {
        str_set(c.art_service.s, service ? ART_SERVICE_HOST : "");
        gamedb_set_service(c.art_service.s);
        log_line("options: art service %s", service ? "on" : "off");
        options_apply(0);
    }
    lit_h = ImGui::GetCursorScreenPos().y - lit0.y;
    ImGui::BeginDisabled(!service);
    // A service of the player's own: its host, and the key it signs with (none set = nothing is sent there)
    if (service && strcmp(c.art_service.s, ART_SERVICE_HOST)) {
        f32 key_w = fminf(dp(300), ImGui::GetContentRegionAvail().x * 0.45f);
        opt_row_begin(c.art_service.s, "Your own service, from settings.txt. Its key stays in Windows' Credential Manager", key_w);
        static char shown[72], key[72];
        static bool loaded;
        if (!loaded) {
            service_key_get(shown, sizeof shown);
            loaded = true;
        }
        if (opt_text("##servicekey", shown, key_w, ImGuiInputTextFlags_Password, "Its signing key", key, sizeof key)) {
            str_set(shown, trim(key));
            service_key_store(shown);
            gamedb_set_service(c.art_service.s);
            log_line("options: own service key %s", shown[0] ? "set" : "cleared");
        }
        opt_row_end();
    }
    if (opt_row_toggle("Keep Steam's apps out of Games", "Apps Steam installs beside games, like Wallpaper Engine, are sorted as apps, by what Steam's store calls them",
                       "##steamtype", &c.steam_type_check)) {
        log_line("options: steam type check %s", c.steam_type_check ? "on" : "off");
        options_apply(0);
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    opt_card_end();
}

static void opt_storage_backup(Config &c)
{
    // Backup: a copy of clips (and sessions) on another drive or a NAS (backup.cpp). The status line moves while it runs.
    opt_section("BACKUP");
    opt_card_begin();
    if (opt_row_toggle("Backup", "Deleted clips stay there 30 days, or until their room is needed", "##backup",
                       &c.backup_on)) {
        log_line("options: backup %s", c.backup_on ? "on" : "off");
        options_apply(0);
        if (c.backup_on) backup_now();
    }
    if (opt_row_folder("Backup folder", "Another drive, or a NAS folder such as \\\\nas\\clips", "backupdir", &c.backup_dir)) {
        options_apply(0);
        backup_measure();
        if (c.backup_on) backup_now();
    }
    {
        // Cloud folders and network drives on this PC, looked for when this section comes into view
        static BackupPlace places[8];
        static i32 n_places, seen_frame;
        i32 frame_now = ImGui::GetFrameCount();
        if (!seen_frame || frame_now - seen_frame > 1) n_places = backup_places(places, COUNT(places));
        seen_frame = frame_now;
        if (n_places) {
            f32 gap = kit_px(6), w = 0, max_w = opt_wide_w();
            i32 shown = 0;
            for (i32 i = 0; i < n_places; i++) {
                f32 cw = kit_chip_w(places[i].name);
                if (w + (shown ? gap : 0) + cw > max_w) break;
                w += (shown ? gap : 0) + cw;
                shown++;
            }
            opt_row_begin("Found on this PC", 0, w);
            for (i32 i = 0; i < shown; i++) {
                Path target = backup_place_target(places[i]);
                char id[96];
                snprintf(id, sizeof id, "%s##bkplace%d", places[i].name, i);
                if (i) ImGui::SameLine(0, gap);
                if (kit_chip(id, !_wcsicmp(c.backup_dir.s, target.s))) {
                    c.backup_dir = target;
                    log_line("options: backup folder %ls (%s)", target.s, places[i].name);
                    options_apply(0);
                    backup_measure();
                    if (c.backup_on) backup_now();
                }
            }
            opt_row_end();
        }
    }
    {
        static const char *const what[] = {"Clips", "Clips and sessions"};
        opt_row_begin("What to back up", 0, kit_chip_row_w(what, 2));
        i32 hit = kit_chip_row("bkwhat", what, 2, c.backup_sessions ? 2 : 1);
        if (hit >= 0) {
            c.backup_sessions = hit == 1;
            log_line("options: backup %s", c.backup_sessions ? "clips and sessions" : "clips");
            options_apply(0);
            if (c.backup_on) backup_now();
        }
        opt_row_end();
    }
    {
        // What the backup holds, read once when this section is first drawn with a folder set
        static bool asked;
        OptBackup b = opt_backup_read();
        if (!b.measured && !asked && c.backup_dir.s[0] && g_backup.state != BACKUP_RUNNING) {
            asked = true;
            backup_measure();
        }
        opt_backup_space_row(b);
        opt_backup_cap_row(b);
    }
    {
        char status[300];
        backup_status(status, sizeof status);
        f32 now_w = text_w(g_font, "Back up now") + dp(32);
        opt_row_begin("Last backup", status, now_w);
        if (kit_button("Back up now##backupnow", KIT_SECONDARY, ImVec2(now_w, 0),
                       c.backup_on && c.backup_dir.s[0] && !(g_backup.state == BACKUP_RUNNING && !g_backup.measure_only)))
            backup_now();
        opt_row_end();
    }
    opt_card_end();
}

static void opt_general_startup()
{
    if (g_opt_show_startup) { // "show startup": scrolled to here, once
        ImGui::SetScrollHereY(0);
        g_opt_show_startup = false;
    }
    opt_section("STARTUP");
    // The Run value is read when this section comes into view and after the switch is turned, not every frame.
    static wchar_t now_value[MAX_PATH + 16];
    static bool set;
    static i32 read_frame;
    wchar_t cmd[MAX_PATH + 16];
    i32 frame_now = ImGui::GetFrameCount();
    if (!read_frame || frame_now - read_frame > 1) set = startup_read(now_value, COUNT(now_value));
    read_frame = frame_now;
    startup_command(cmd, COUNT(cmd));
    if (!g_app.options.startup_logged) {
        log_line("start with Windows: the Run value is %ls; on, it would be %ls", set ? now_value : L"not set", cmd);
        g_app.options.startup_logged = true;
    }
    char u[MAX_PATH * 3];
    wide_to_utf8(now_value, u, sizeof u);
    const char *runs = !set ? "Nothing runs at sign-in now" : !_wcsicmp(now_value, cmd) ? "This " APP_NAME " runs at sign-in" : u;
    // On is this exe in the Run list (the installer puts it there); nothing else keeps it.
    bool on = set && !_wcsicmp(now_value, cmd), locked = is_test_copy();
    if (is_test_copy()) runs = "Test copy: the Run list is left alone";
    opt_card_begin();
    ImGui::BeginDisabled(locked);
    if (opt_row_toggle("Start with Windows", runs, "##startup", &on)) {
        startup_set(on);
        read_frame = 0; // read it again
    }
    ImGui::EndDisabled();
    f32 sw = text_w(g_font, "Run again") + dp(32);
    opt_row_begin("First-run setup", "The clip key, tooltips and game detection", sw);
    if (kit_button("Run again##setup", KIT_SECONDARY, ImVec2(sw, 0))) {
        g_app.ui.setup_open = true;
        log_line("options: setup run again");
    }
    opt_row_end();
    opt_row_begin("Reset all settings", "Start over at the first-run setup; clips and sessions stay", sw);
    if (kit_button("Reset##resetsettings", KIT_SECONDARY, ImVec2(sw, 0)) || g_opt_show_reset) {
        g_opt_show_reset = false;
        dev_click("options", "reset settings");
        ImGui::OpenPopup("reset settings");
    }
    opt_row_end();
    opt_reset_popup();
    opt_card_end();
}

// The system info a bug report wants: Rekodr's version, Windows', each GPU (sysinfo_gpus, done), and what Rekodr
// records with now.
static void sysinfo_text(char *out, i32 cap)
{
    typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW *);
    OSVERSIONINFOW os = {sizeof os};
    RtlGetVersionFn get = (RtlGetVersionFn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    if (get) get(&os);
    const Recorder &r = g_app.recorder;
    char works[256] = "not tested yet";
    if (r.encoders_known) detect_summary(r.encoders_ok, works, sizeof works);
    i32 adapter = 0;
    test_gpu("adapter", &adapter);
    const char *commit = UPDATE_RELEASE_BUILD ? "" : REKODR_COMMIT;
    i32 n = snprintf(out, cap, "%s %s%s%s%s, Windows %lu.%lu.%lu\n%s", APP_NAME, REKODR_VERSION,
                     UPDATE_RELEASE_BUILD ? "" : " dev build", commit[0] ? " " : "", commit,
                     os.dwMajorVersion, os.dwMinorVersion, os.dwBuildNumber, g_sysinfo.gpus);
    if (n < 0 || n >= cap) return;
    snprintf(out + n, cap - n, "Records and decodes on GPU %d\nEncoders that passed at start: %s\n%s%s%s\n",
             adapter, works, r.recording ? "Recording with " : "Not recording", r.recording ? r.encoder_used.s : "",
             r.cpu_fallback.s[0] ? " (the GPU encoder failed, so the CPU's)" : "");
}

// The reports sent lately (report_recent): the newest three, each its kind and day, its ID and Copy. The row keeps
// the room of three, so nothing below moves when one is added.
static void opt_recent_reports()
{
    enum { SHOWN = 3 };
    ReportRecent r[SHOWN];
    i32 n = report_recent(r, SHOWN);
    f32 line_h = ImGui::GetFrameHeight() + dp(6), copy_w = text_w(g_font, "Copied") + dp(32);
    f32 list_w = opt_wide_w();
    opt_row_begin("Recent reports", n ? "An ID to give when asking for help" : "None sent yet", list_w,
                  SHOWN * line_h + dp(16));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 x0 = g_row.x1 - list_w, y0 = g_row.y + dp(8);
    static char copied[REPORT_ID_MAX];
    static u64 copied_at;
    u64 now = GetTickCount64();
    for (i32 i = 0; i < n; i++) {
        f32 y = y0 + i * line_h, ty = floorf(y + (line_h - g_font->FontSize) / 2);
        char when[32] = "";
        FILETIME ft;
        SYSTEMTIME st;
        i64 w = r[i].at * 10000000ll + 116444736000000000ll;
        ft.dwLowDateTime = (DWORD)w, ft.dwHighDateTime = (DWORD)(w >> 32);
        FILETIME local;
        if (FileTimeToLocalFileTime(&ft, &local) && FileTimeToSystemTime(&local, &st)) {
            static const char *const MON[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
            snprintf(when, sizeof when, "%s, %d %s", r[i].kind, st.wDay, MON[(st.wMonth + 11) % 12]);
        }
        opt_text_at(dl, g_font, ImVec2(x0, ty), COL_DIM, when, x0 + dp(150));
        opt_text_at(dl, g_font, ImVec2(x0 + dp(160), ty), COL_TEXT, r[i].id, g_row.x1 - copy_w - dp(8));
        ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - copy_w, floorf(y + (line_h - ImGui::GetFrameHeight()) / 2)));
        bool just = copied_at && now - copied_at < 2000 && !strcmp(copied, r[i].id);
        char label[48];
        snprintf(label, sizeof label, "%s##report%d", just ? "Copied" : "Copy", i);
        if (kit_button(label, KIT_SECONDARY, ImVec2(copy_w, 0))) {
            clipboard_text(r[i].id);
            str_set(copied, r[i].id);
            copied_at = now;
        }
        if (just) ui_wake(2);
    }
    opt_row_end();
}

// Share logs (sharelogs.cpp): the window with the text that would go, all of it, then Send and the code with Copy.
// Its size, and every button's, stay the same through each step, so nothing moves as it goes. Also the question
// after a crash (a copy started by one that crashed), once, when no other window is open.
static void share_logs_window()
{
    share_logs_tick();
    LONG st = g_logs.state;
    if (st == SL_LOOKING || st == SL_BUILDING || st == SL_SENDING) ui_wake(2);
    if (g_logs.after_crash && !g_app.ui.setup_open && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        g_logs.after_crash = false;
        ImGui::OpenPopup("##crashask");
    }
    if (kit_dialog_begin("##crashask")) {
        i32 r = kit_confirm("Rekodr closed after a crash", "It started again by itself.",
                            "Share logs shows what it would send, then gives you a code for the developer.", 0, 0,
                            false, "Share logs", KIT_PRIMARY, "Not now");
        if (r > 0) {
            dev_click("crash question", "share logs");
            share_logs_start();
        }
        if (r != 0 || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
        kit_dialog_end();
    }
    if (g_logs.open && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        g_logs.open = false;
        ImGui::OpenPopup("##sharelogs");
    }
    if (!kit_dialog_begin("##sharelogs")) return;
    g_logs.open = false; // a Share logs asked for while it is up is this one: Close doesn't open it again
    g_logs.drawn = ImGui::GetFrameCount();
    static u64 copied_at;
    u64 now = GetTickCount64();
    bool service = g_gamedb.service[0] != 0, copied = copied_at && now - copied_at < 2000;
    if (copied) ui_wake(2);
    f32 w = kit_px(720);
    ImGui::PushFont(g_font_title);
    ImGui::TextUnformatted("Share logs");
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_DIM));
    ImGui::TextUnformatted("All of what would be sent. Names, file names, keys and links are blanked. Folders stay.");
    ImGui::PopStyleColor();
    // Unwrapped, so ImGui draws only the lines in view of a text of megabytes; long lines scroll sideways
    ImGui::BeginChild("##sharetext", ImVec2(w, kit_px(380)), 0, ImGuiWindowFlags_HorizontalScrollbar);
    if (st >= SL_READY && g_logs.text) ImGui::TextUnformatted(g_logs.text, g_logs.text + g_logs.text_len);
    else if (st == SL_LOOKING || st == SL_BUILDING) kit_dim("Getting it ready");
    else if (st == SL_FAILED) kit_dim("It couldn't be made. Close this and try again.");
    ImGui::EndChild();
    // The line under it: what happens to it, then the code with Copy
    f32 line_h = kit_px(40);
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(w, line_h));
    ImVec2 below = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 ty = floorf(a.y + (line_h - g_font->FontSize) / 2);
    if (st == SL_SENT) {
        const char *was = "Your code: ";
        dl->AddText(g_font, g_font->FontSize, ImVec2(a.x, ty), col32(COL_DIM), was);
        f32 cx = a.x + text_w(g_font, was), th = g_font_title->FontSize;
        dl->AddText(g_font_title, th, ImVec2(cx, floorf(a.y + (line_h - th) / 2)), col32(COL_TEXT), g_logs.code);
        f32 cw = text_w(g_font_title, g_logs.code);
        f32 bw = ImMax(text_w(g_font, "Copied"), text_w(g_font, "Copy")) + dp(32);
        ImGui::SetCursorScreenPos(ImVec2(cx + cw + kit_px(16), floorf(a.y + (line_h - ImGui::GetFrameHeight()) / 2)));
        if (kit_button(copied ? "Copied##sharecode" : "Copy##sharecode", KIT_SECONDARY, ImVec2(bw, 0))) {
            dev_click("share logs", "copy code");
            clipboard_text(g_logs.code);
            copied_at = now;
        }
        ImGui::SetCursorScreenPos(below);
    } else {
        char note[160];
        u32 col = COL_DIM;
        if (st == SL_SENDING) snprintf(note, sizeof note, "Sending");
        else if (st == SL_FAILED && g_logs.text) col = COL_WARN, snprintf(note, sizeof note, "It couldn't be sent. Copy it as text and send that instead.");
        else if (!service) snprintf(note, sizeof note, "The service is off: copy it as text instead.");
        else snprintf(note, sizeof note, "Send gives you a code to share. It's kept %d days, and only the developer can read it.", LOGS_DAYS);
        if (st != SL_FAILED || g_logs.text) dl->AddText(g_font, g_font->FontSize, ImVec2(a.x, ty), col32(col), note);
    }
    // Close, then Send (Copy as text with no service or after a failure); both keep their size
    bool as_text = !service || st == SL_FAILED;
    const char *action = st == SL_SENDING ? "Sending##shareact"
                         : st == SL_SENT  ? "Sent##shareact"
                         : as_text        ? (copied ? "Copied##shareact" : "Copy as text##shareact")
                                          : "Send##shareact";
    f32 bw = ImMax(ImGui::CalcTextSize("Copy as text").x, ImGui::CalcTextSize("Close").x) + kit_px(32);
    f32 gap = kit_px(8), right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
    ImGui::Dummy(ImVec2(1, kit_px(4)));
    ImGui::SetCursorScreenPos(ImVec2(right - 2 * bw - gap, ImGui::GetCursorScreenPos().y));
    bool close = kit_dialog_button("Close##shareclose", COL_HOVER, 0x383838, COL_TEXT, bw);
    ImGui::SameLine(0, gap);
    bool can = as_text ? g_logs.text != 0 : st == SL_READY;
    ImGui::BeginDisabled(!can);
    if (kit_dialog_button(action, COL_WHITE, 0xe6e6e6, COL_BG, bw)) {
        if (as_text) {
            dev_click("share logs", "copy text");
            bool ok = text_copy(g_logs.text, L"shared-log.txt");
            log_line("share logs: the text%s copied", ok ? "" : " not");
            copied_at = now;
        } else {
            dev_click("share logs", "send");
            share_logs_send();
        }
    }
    ImGui::EndDisabled();
    if (close || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        dev_click("share logs", "close");
        copied_at = 0;
        ImGui::CloseCurrentPopup();
    }
    kit_dialog_end();
}

// Share logs' row: opens its window (share_logs_window)
static void opt_share_logs_row()
{
    f32 bw = text_w(g_font, "Share") + dp(32);
    opt_row_begin("Share logs", "Shows what would be sent, then gives you a code for Discord. No keys. It names your games",
                  bw);
    if (kit_button("Share##sharelogs", KIT_SECONDARY, ImVec2(bw, 0))) {
        dev_click("share logs", "open");
        share_logs_start();
    }
    opt_row_end();
}

static void opt_general_troubleshooting(Config &c)
{
    opt_section("TROUBLESHOOTING");
    opt_card_begin();
    // System info and the setup code are copied once the look at each GPU (a worker's) is done, for whichever asked.
    // A look already done (the GPU report's) is used as it is; one is let go only after a click used it. While one
    // runs, the buttons and What's included are greyed. The buttons keep their size.
    static u64 copied_at, code_at;
    static bool info_asked, code_asked;
    static i32 code_len; // the last code's length; over SETUP_CODE_FITS it isn't copied
    u64 now = GetTickCount64();
    LONG st = g_sysinfo.state;
    if (st == SYSINFO_DONE && (info_asked || code_asked)) {
        if (info_asked) {
            static char text[6144];
            sysinfo_text(text, sizeof text);
            ImGui::SetClipboardText(text);
            log_line("options: system info copied");
            copied_at = now;
        }
        if (code_asked) {
            static char code[16 * 1024];
            code_len = setup_code_now(code, sizeof code);
            bool ok = code_len > 0 && code_len <= SETUP_CODE_FITS && setup_code_copy(code);
            log_line("options: setup code of %d characters%s", code_len, ok ? " copied" : ", not copied");
            code_at = now;
        }
        info_asked = code_asked = false;
        InterlockedExchange(&g_sysinfo.state, SYSINFO_IDLE);
        st = SYSINFO_IDLE;
    }
    bool copied = copied_at && now - copied_at < 2000, code_shown = code_at && now - code_at < 2000;
    bool too_long = code_len > SETUP_CODE_FITS || (code_at && code_len <= 0);
    if (st == SYSINFO_LOOKING || copied || code_shown) ui_wake(2);
    opt_share_logs_row();
    f32 cw = ImMax(text_w(g_font, "Too long"), text_w(g_font, "Copying")) + dp(32);
    opt_row_begin("Setup code",
                  too_long ? "Too long for one message: share logs instead"
                           : "Your settings as one line to paste in Discord when asking for help. No keys. "
                             "It names your games",
                  cw);
    const char *code_label = code_asked ? "Copying##setupcode" : too_long ? "Too long##setupcode"
                             : code_shown                         ? "Copied##setupcode"
                                                                  : "Copy##setupcode";
    if (kit_button(code_label, KIT_SECONDARY, ImVec2(cw, 0), st != SYSINFO_LOOKING)) {
        dev_click("setup code", "copy");
        code_asked = true;
        code_at = 0;
        code_len = 0;
        sysinfo_start();
    }
    opt_row_end();
    f32 bw = text_w(g_font, "Show the log") + dp(32);
    opt_row_begin("Log and crash dumps", "rekodr-native.log, record.log and export.log, and the dumps after a crash", bw);
    if (kit_button("Show the log##showlog", KIT_SECONDARY, ImVec2(bw, 0))) {
        Path log = {};
        wcscpy_s(log.s, g_log_path);
        reveal_file(log);
    }
    opt_row_end();
    f32 sw = text_w(g_font, "Copying") + dp(32);
    opt_row_begin("System info", "Each GPU, its driver and what it records and plays, for a bug report", sw);
    const char *label = info_asked ? "Copying##sysinfo" : copied ? "Copied##sysinfo" : "Copy##sysinfo";
    if (kit_button(label, KIT_SECONDARY, ImVec2(sw, 0), st != SYSINFO_LOOKING)) {
        dev_click("system info", "copy");
        info_asked = true;
        sysinfo_start();
    }
    opt_row_end();
    opt_recent_reports();
    opt_card_end();
}

static void opt_general_feedback(Config &c)
{
    // Feedback: Bug, Idea or Game art, and Send. Bug and Idea take a text; Game art a game (none picked at first)
    // and a short note, in the same room. The answer shows under it, where room is kept for it.
    bool art_games = g_opt_open_combo && !strcmp(g_opt_open_combo, "##artgame");
    if (art_games) ImGui::SetScrollHereY(0); // "show art-games": scrolled to here
    opt_section("FEEDBACK");
    opt_card_begin();
    {
        static i32 tab = 0; // FEEDBACK_KINDS, then FB_TAB_ART
        static char text[FB_TEXT_MAX + 1], note[ART_NOTE_MAX + 1];
        enum { FB_TAB_ART = COUNT(FEEDBACK_KINDS) };
        if (art_games) tab = FB_TAB_ART;
        ArtGames &l = g_art_games;
        u64 now = GetTickCount64();
        bool art = tab == FB_TAB_ART;
        if (art) art_games_refresh(c, now);
        bool busy = g_tel.fb_busy != 0;
        f32 chip_w = text_w(g_font, "Game art") + dp(24), send_w = text_w(g_font, "Sending") + dp(32), gap = dp(8);
        bool to = c.game_lookup && g_gamedb.service[0];
        const char *sub = !c.game_lookup        ? "Needs Look up games online"
                          : !to                 ? "Needs the art service on"
                          : art && !l.count     ? "No game " APP_NAME " has art for yet"
                          : art                 ? "Sent with the game and the version number"
                                                : "Sent with the version number";
        opt_row_begin("A bug, an idea or odd game art", sub, 3 * chip_w + 2 * gap + dp(16) + send_w);
        static const char *const labels[] = {"Bug##fbkind", "Idea##fbkind", "Game art##fbkind"};
        for (i32 i = 0; i < 3; i++) {
            if (i) ImGui::SameLine(0, gap);
            if (kit_chip(labels[i], tab == i, 0, chip_w)) tab = i;
        }
        ImGui::SameLine(0, dp(16));
        bool any = false;
        for (const char *p = text; *p && !any; p++) any = !isspace((u8)*p);
        f32 wait = busy ? 0 : feedback_wait_left(art ? g_tel.art_sent_ms : g_tel.fb_sent_ms, now);
        bool ready = art ? l.at >= 0 && l.at < l.count : any;
        bool can = to && !busy && wait <= 0 && ready;
        bool sending = busy && g_tel.fb_art == art;
        if (kit_button(sending ? "Sending##fbsend" : wait > 0 ? "##fbsend" : "Send##fbsend", KIT_PRIMARY,
                       ImVec2(send_w, 0), can)) {
            if (art) {
                dev_click("art report", l.games[l.at].key);
                if (art_report_send(l.games[l.at].key, l.games[l.at].name, note)) note[0] = 0;
            } else {
                dev_click("feedback", FEEDBACK_KINDS[tab]);
                feedback_send(tab, text);
            }
        }
        if (wait > 0) { // the wait after a send: a ring that empties, in the greyed button
            ImVec2 a = ImGui::GetItemRectMin(), z = ImGui::GetItemRectMax();
            ImVec2 mid((a.x + z.x) / 2, (a.y + z.y) / 2);
            f32 r = (z.y - a.y) * 0.28f, top = -IM_PI / 2;
            ImDrawList *rl = ImGui::GetWindowDrawList();
            rl->AddCircle(mid, r, col32(COL_FAINT, 0.5f), 32, dp(2));
            rl->PathArcTo(mid, r, top, top + 2 * IM_PI * wait, 32);
            rl->PathStroke(col32(COL_DIM), 0, dp(2));
            ui_wake(2); // it moves on its own
        }
        opt_row_end();
        f32 x0 = g_card.a.x + dp(OPT_PAD), box_w = g_card.w - 2 * dp(OPT_PAD), box_h = dp(96);
        f32 y0 = ImGui::GetCursorScreenPos().y + dp(4);
        ImGui::SetCursorScreenPos(ImVec2(x0, y0));
        if (art) {
            ImGui::BeginDisabled(!c.game_lookup || busy || !l.count);
            if (opt_combo("##artgame", l.names, 0, l.count, &l.at, box_w, 0, !l.count ? "" : l.at < 0 ? "Pick a game" : 0,
                          l.at < 0 ? COL_DIM : COL_TEXT, true))
                str_set(l.chosen_key, l.games[l.at].key);
            ImGui::SetCursorScreenPos(ImVec2(x0, y0 + ImGui::GetFrameHeight() + dp(8)));
            ImGui::SetNextItemWidth(box_w);
            ImGui::InputTextWithHint("##artnote", "What looks wrong (optional)", note, sizeof note);
            ImGui::EndDisabled();
            ImGui::SetCursorScreenPos(ImVec2(x0, y0));
            ImGui::Dummy(ImVec2(box_w, box_h)); // the same room as the text box
        } else {
            ImGui::BeginDisabled(!c.game_lookup || busy);
            ImGui::InputTextMultiline("##fbtext", text, sizeof text, ImVec2(box_w, box_h));
            ImGui::EndDisabled();
        }
        static bool cleared;
        if (!busy && g_tel.fb_ok && !g_tel.fb_art && !cleared) { // sent: the box empties once
            text[0] = 0;
            cleared = true;
        }
        if (busy) cleared = false;
        f32 ly = ImGui::GetCursorScreenPos().y + dp(4);
        char count[48];
        snprintf(count, sizeof count, "%d of %d", (int)strlen(art ? note : text), art ? (int)ART_NOTE_MAX : FB_TEXT_MAX);
        ImDrawList *dl = ImGui::GetWindowDrawList();
        if (!busy && g_tel.fb_result[0] && g_tel.fb_art == art)
            opt_text_at(dl, g_font_small, ImVec2(x0, ly), g_tel.fb_ok ? COL_OK : 0xff8a92, g_tel.fb_result, x0 + box_w - dp(100));
        f32 cw = text_w(g_font_small, count);
        opt_text_at(dl, g_font_small, ImVec2(x0 + box_w - cw, ly), COL_DIM, count, x0 + box_w + 1);
        ImGui::SetCursorScreenPos(ImVec2(g_card.a.x, ly + g_font_small->FontSize + dp(10)));
    }
    opt_card_end();
}


// General: what is about the app itself. Where things are kept is Storage's.
static void options_general()
{
    Config &c = g_app.config;
    opt_general_look(c);
    opt_general_sessions(c);
    opt_general_privacy(c);
    opt_general_games(c);
    opt_general_startup();
    opt_general_troubleshooting(c);
    opt_general_feedback(c);
}

// Storage: where clips, sessions, the buffer and copies are kept and for how long, what saves are named, and the
// backup
static void options_storage()
{
    Config &c = g_app.config;
    opt_storage_folders(c);
    opt_storage_names(c);
    opt_storage_backup(c);
}

// ---------------------------------------------------------------------------------------------------------------

// About: this version and its updates, the clip pages' Worker and its updates, FFmpeg's notice, and links
static void update_check_now();                 // update.cpp
static bool update_status(char *ver, i32 cap);
static bool update_press();
static bool update_waits_for_jobs();
static void update_asked_text(char *out, i32 cap);
static LONG update_asked();
static bool update_can_check();
static void wu_running(char out[32]);            // workerupd.cpp
static const char FFMPEG_SOURCE_URL[] = "https://github.com/CalvBot/rekodr-deps/releases/tag/" FFMPEG_TAG;

static void options_about()
{
    Config &c = g_app.config;
    opt_section("ABOUT");
    opt_card_begin();
    // The version, what the last check found, and Check for updates, which turns into Update once one is ready.
    // What's new has its place left of the button whether it shows or not.
    bool can = update_can_check();
    char ver[32], status[200];
    bool ready = update_status(ver, sizeof ver);
    LONG asked = update_asked();
    update_asked_text(status, sizeof status);
    bool waits = ready && update_waits_for_jobs();
    if (ready) snprintf(status, sizeof status, APP_NAME " %s is downloaded. Update to restart into it", ver);
    if (!status[0]) snprintf(status, sizeof status, UPDATE_RELEASE_BUILD ? "Built " __DATE__ : "Dev build, " __DATE__ ". It doesn't update itself");
    f32 btn_w = text_w(g_font, "Updates after the save") + dp(32), news_w = text_w(g_font, "What's new") + dp(28);
    if (asked == ASKED_FAILED && !ready) opt_warn(status);
    opt_row_begin(APP_NAME " " REKODR_VERSION, status, can ? news_w + dp(10) + btn_w : 0);
    if (can) {
        f32 y = opt_row_frame_y();
        if (ready) {
            ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - btn_w - dp(10) - news_w, y));
            if (kit_button("What's new##aboutnews", KIT_GHOST, ImVec2(news_w, 0))) {
                char url[160];
                snprintf(url, sizeof url, "%s/releases/tag/v%s", UI_REPO_URL, ver);
                open_url(url);
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(g_row.x1 - btn_w, y));
        if (ready) {
            if (kit_button(waits ? "Updates after the save##aboutcheck" : "Update##aboutcheck", KIT_PRIMARY,
                           ImVec2(btn_w, 0), !waits)) {
                dev_click("options", "update");
                update_press();
            }
        } else if (kit_button(asked == ASKED_CHECKING ? "Checking...##aboutcheck" : "Check for updates##aboutcheck",
                              KIT_PRIMARY, ImVec2(btn_w, 0), asked != ASKED_CHECKING)) {
            dev_click("options", "check for updates");
            update_check_now();
        }
    }
    opt_row_end();
    // a dev build isn't updated
    if (UPDATE_RELEASE_BUILD && opt_row_toggle("Download updates by itself",
                                          c.update_when_away ? "Installs when you press Update, or while you're away"
                                                             : "Installs only when you press Update",
                                          "##autoupdate", &c.auto_update)) {
        log_line("options: update by itself %s", c.auto_update ? "on" : "off");
        if (c.auto_update) update_start();
        else update_stop();
        options_apply(0);
    }
    if (UPDATE_RELEASE_BUILD) {
        ImGui::BeginDisabled(!c.auto_update);
        if (opt_row_toggle("Show the update chip", "In the top bar once an update is downloaded, until you press it",
                           "##updatechip", &c.update_chip)) {
            log_line("options: update chip %s", c.update_chip ? "on" : "off");
            options_apply(0);
        }
        ImGui::EndDisabled();
    }
    if (UPDATE_RELEASE_BUILD) {
        ImGui::BeginDisabled(!c.auto_update);
        if (opt_row_toggle("Install updates while I'm away",
                           "After 15 minutes with no input, no game and nothing saving or sharing", "##updateaway",
                           &c.update_when_away)) {
            log_line("options: update while away %s", c.update_when_away ? "on" : "off");
            options_apply(0);
        }
        ImGui::EndDisabled();
    }
    // The clip pages' Worker on the player's Cloudflare, and how it's updated (workerupd.cpp); that needs the service
    static char worker[32];
    static u64 worker_read;
    if (GetTickCount64() - worker_read > 2000) { // two small files: not every frame
        wu_running(worker);
        worker_read = GetTickCount64();
    }
    char clip_sub[96];
    if (r2_ready()) snprintf(clip_sub, sizeof clip_sub, "Version %s on your Cloudflare", worker[0] ? worker : "?");
    else snprintf(clip_sub, sizeof clip_sub, "Not set up: sign in with Cloudflare in Integrations");
    static const char *const items[] = {"Automatic", "Only with app updates"};
    static const char *const notes[] = {"Fixes and new looks as they come out, checked after each",
                                        "Only fixes you pick in between"};
    ImGui::BeginDisabled(!c.art_service.s[0]);
    if (opt_row_combo("Clip pages", clip_sub, "##clipupdates", items, notes, COUNT(items), &c.clip_updates, dp(360))) {
        log_line("options: clip page updates %s", c.clip_updates ? "with app updates" : "automatic");
        options_apply(0);
    }
    ImGui::EndDisabled();
    ImGui::BeginDisabled(!c.game_lookup);
    if (opt_row_toggle("Report clip page update failures", "When an update to your clip pages fails its checks and is undone: its version, the version put back, " APP_NAME "'s version, which check failed and its HTTP status. No links or clips",
                       "##workerreports", &c.worker_reports)) {
        log_line("options: clip page update reports %s", c.worker_reports ? "on" : "off");
        options_apply(0);
    }
    ImGui::EndDisabled();
    // FFmpeg's notice: its libraries come with Rekodr (built in CalvBot/rekodr-deps), under the GPL; Source opens the
    // release with their licences and the source of every library built in
    f32 src_w = text_w(g_font, "Source") + dp(32);
    char ffname[64];
    snprintf(ffname, sizeof ffname, "FFmpeg %s", av_version_info());
    opt_row_begin(ffname, "Records and saves the video. Its libraries come with " APP_NAME ", under the GPL", src_w);
    if (kit_button("Source##ffsource", KIT_SECONDARY, ImVec2(src_w, 0))) open_url(FFMPEG_SOURCE_URL);
    opt_row_end();
    // Links, as chips in one row
    opt_row_begin(0, 0, 0, ImGui::GetFrameHeight() + dp(24));
    {
        struct Link { const char *label; i32 what; };
        static const Link LINKS[] = {{"What's new##aboutlink", 0}, {"Help and shortcuts##aboutlink", 1},
                                     {"Source on GitHub##aboutlink", 2}, {"Licences##aboutlink", 3}};
        f32 x = g_row.x0, y = opt_row_frame_y();
        for (const Link &l : LINKS) {
            ImGui::SetCursorScreenPos(ImVec2(x, y));
            if (kit_chip(l.label, false)) {
                if (l.what == 0) g_app.ui.news_open = true, g_app.ui.news_since = false;
                else if (l.what == 1) g_app.ui.help_open = true;
                else open_url(l.what == 2 ? UI_REPO_URL : FFMPEG_SOURCE_URL);
            }
            x = ImGui::GetItemRectMax().x + dp(8);
        }
    }
    opt_row_end();
    opt_card_end(0);
}

// The settings search's results: the pages but Apps, each drawn with only its rows that match (OptSearch).
static void options_search(const char *const *names, const char *const *icons)
{
    OptSearch &s = g_search;
    s = {};
    s.on = true;
    s.q = g_app.options.find;
    static const i32 pages[] = {OPT_GENERAL, OPT_RECORDING, OPT_HOTKEYS, OPT_INTEGRATIONS, OPT_AUTOMARKS, OPT_STORAGE,
                                OPT_ABOUT};
    for (i32 t : pages) {
        s.page = names[t];
        s.icon = icons[t];
        s.section = 0;
        s.page_shown = s.section_shown = s.row_shown = false;
        ImGui::PushID(names[t]);
        opt_hide();
        switch (t) {
        case OPT_RECORDING: options_recording(); break;
        case OPT_HOTKEYS: options_hotkeys(); break;
        case OPT_INTEGRATIONS: options_integrations(); break;
        case OPT_AUTOMARKS: options_automarks(); break;
        case OPT_GENERAL: options_general(); break;
        case OPT_STORAGE: options_storage(); break;
        case OPT_ABOUT: options_about(); break;
        default: break;
        }
        opt_show();
        ImGui::PopID();
    }
    s.on = false;
    if (!s.shown) {
        ImGui::Dummy(ImVec2(0, dp(24)));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + dp(4));
        kit_dim("No settings match");
    }
    ImGui::Dummy(ImVec2(0, 0));
}

static void screen_options()
{
    OptionsUi &o = g_app.options;
    i32 frame = ImGui::GetFrameCount();
    if (!o.last_frame || frame - o.last_frame > 1) { // entered again: new apps may have arrived, monitors may have changed
        o.order_dirty = true;
        options_list_monitors();
        app_icons_retry();
        if (o.capture_slot) capture_end(true);
        // Apps opens on New when something's waiting to be sorted, else on what's recorded
        bool any_new = false;
        for (i32 i = 0; i < g_app.config.app_count; i++)
            any_new |= app_category(g_app.config, g_app.config.apps[i]) == CAT_NONE;
        if (o.filter == FILTER_NEW && !any_new) o.filter = FILTER_INCLUDED;
        if (o.filter == FILTER_INCLUDED && any_new) o.filter = FILTER_NEW;
    }
    o.last_frame = frame;

    // The sections down the left, like the Library's list: docked to the window's left edge from the top bar to the
    // bottom, a row each with its icon, the current one lit, Apps with an accent pill of how many apps wait to be
    // sorted (none at 0). The page is right of it, in the screen's usual padding (the Options screen has none of its
    // own, as the Library).
    static const char *names[OPT_TAB_COUNT] = {"General", "Apps", "Recording", "Hotkeys", "Integrations",
                                               "Auto markers", "Storage", "About"};
    static const char *icons[OPT_TAB_COUNT] = {ICON_SLIDERS, ICON_APPS, ICON_VIDEO, ICON_KEYBOARD, ICON_LINK, ICON_PIN,
                                               ICON_FOLDER, ICON_INFO};
    if (o.tab < 0 || o.tab >= OPT_TAB_COUNT) o.tab = OPT_GENERAL;
    i32 new_apps = 0;
    for (i32 i = 0; i < g_app.config.app_count; i++) // as the New chip counts: not ones a folder rule sorts
        new_apps += app_category(g_app.config, g_app.config.apps[i]) == CAT_NONE;
    f32 pad_y = kit_px(LIB_PAD_Y), side_w = kit_px(2 * 104 + 4 + 12), row_w = side_w - kit_px(12);
    ImVec2 s0 = ImGui::GetCursorScreenPos();
    s0.x += kit_px(8);
    ImGui::SetCursorScreenPos(ImVec2(s0.x + kit_px(6), s0.y + pad_y));
    ImGui::BeginGroup();
    // The settings search, over the sections. While it has words no section is lit; a section clicked clears it
    bool searching = false;
    for (const char *q = o.find; *q && !searching; q++) searching = *q != ' ';
    ImGui::BeginDisabled(o.capture_slot != 0);
    if (ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_F, false) && !o.capture_slot) ImGui::SetKeyboardFocusHere();
    kit_search("##find", o.find, sizeof o.find, "Search", row_w);
    ImGui::EndDisabled();
    ImGui::Dummy(ImVec2(0, kit_px(4)));
    for (i32 t = 0; t < OPT_TAB_COUNT; t++) {
        ImGui::PushID(t);
        ImGui::BeginDisabled(o.capture_slot != 0 && o.tab != t); // finish setting the hotkey first
        bool picked = lib_game_item(0, names[t], -1, !searching && o.tab == t, row_w, false, icons[t]);
        if (t == OPT_APPS && new_apps) { // right-aligned on the row, as the Library's counts
            char n[16];
            snprintf(n, sizeof n, "%d", new_apps);
            ImVec2 r0 = ImGui::GetItemRectMin(), r1 = ImGui::GetItemRectMax();
            opt_pill(ImGui::GetWindowDrawList(), ImVec2(r1.x - kit_px(8) - opt_pill_w(n), floorf((r0.y + r1.y) / 2)), n,
                     COL_ACCENT, COL_ACCENT_INK);
        }
        if (picked) {
            o.tab = t;
            o.find[0] = 0;
            dev_click("tab", names[t]);
        }
        ImGui::EndDisabled();
        ImGui::PopID();
    }
    ImGui::EndGroup();
    ImGui::SetCursorScreenPos(ImVec2(s0.x + side_w - kit_px(14), s0.y)); // the page starts 16 px past the rows
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(kit_px(UI_GUTTER), pad_y));
    ImGui::BeginChild("##optmain", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar();

    // The page is one column of at most 1080, in the middle of what's left
    ImVec2 a = ImGui::GetCursorScreenPos();
    f32 avail = ImGui::GetContentRegionAvail().x, col_w = fminf(avail, dp(1080));
    a.x = floorf(a.x + (avail - col_w) / 2);

    // List pages fit their page and turn pages; the others scroll if the window is short. A scrollbar goes to the
    // right of the column, so the cards keep the column's width (whether it scrolls is known from the last frame).
    bool list = !searching && (o.tab == OPT_APPS || o.tab == OPT_HOTKEYS);
    g_combo_wheel = list;
    static bool scrolls;
    f32 bar = !list && scrolls ? ImGui::GetStyle().ScrollbarSize : 0;
    ImGui::SetCursorScreenPos(a);
    ImGui::BeginChild("page", ImVec2(col_w + bar, 0), ImGuiChildFlags_None,
                      list ? ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse : 0);
    static char searched[sizeof o.find];
    if (searching && strcmp(searched, o.find)) ImGui::SetScrollY(0);
    if (g_opt_top) ImGui::SetScrollY(0);
    g_opt_top = false;
    str_set(searched, searching ? o.find : "");
    if (searching) options_search(names, icons);
    else switch (o.tab) {
    case OPT_APPS: options_apps(); break;
    case OPT_RECORDING: options_recording(); break;
    case OPT_HOTKEYS: options_hotkeys(); break;
    case OPT_INTEGRATIONS: options_integrations(); break;
    case OPT_AUTOMARKS: options_automarks(); break;
    case OPT_GENERAL: options_general(); break;
    case OPT_STORAGE: options_storage(); break;
    case OPT_ABOUT: options_about(); break;
    default: break;
    }
    scrolls = ImGui::GetScrollMaxY() > 0;
    kit_scroll_fade_window();
    ImGui::EndChild();
    ImGui::EndChild(); // ##optmain
    if (o.capture_slot) ui_wake(); // keep drawing while waiting for keys
}
