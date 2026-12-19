// Share raw file's window (rawshare.cpp makes the links): opened from the Share menu, a saved session's menu or an
// unsaved session's, it goes through
// - the IP warning, the first time only (Options keeps the OK: raw_warned);
// - the link's choices: how long it lasts (1, 7 or 30 days or Forever, 30 at first) and the PIN (on at first);
// - the link being made: the session saved, the network checked, the signaller asked;
// - the link and its PIN, each with Copy, and what the network check found.
// For an original that has an edit, a line under its name says that the edit isn't in it.
// It is one fixed size from the choices on, so nothing moves as the link is made.

enum RawUiStage : u8 { RAWUI_WARN, RAWUI_CHOOSE, RAWUI_MAKING };

struct RawUi {
    bool       ask;        // open it this frame
    RawUiStage stage;
    Path       path;       // a saved file
    u32        session;    // or an unsaved session, saved first
    char       name[256];
    i64        size;
    bool       edited;     // the file is an original whose edit, or one that can't be read now, isn't in it
    bool       pin;
    i32        days;
    u32        share;      // the share being made, once Make link was pressed
    char       copied[24]; // "Link" or "PIN" just copied, for the button's tick
};
static RawUi g_rawui;

static void raw_ui_open(const wchar_t *path, u32 session, const char *name, i64 size)
{
    RawUi &u = g_rawui;
    u = {};
    if (path) wcsncpy_s(u.path.s, path, _TRUNCATE);
    u.session = session;
    str_set(u.name, name);
    u.size = size;
    u.pin = true;
    u.days = 30;
    u.stage = g_app.config.raw_warned ? RAWUI_CHOOSE : RAWUI_WARN;
    u.ask = true;
    log_line("raw: share window for %s", session ? "an unsaved session" : "a file");
}

// Share raw file for a saved file
static void raw_ui_open_file(const wchar_t *path)
{
    WIN32_FILE_ATTRIBUTE_DATA fa;
    i64 size = GetFileAttributesExW(path, GetFileExInfoStandard, &fa)
                   ? ((i64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow : 0;
    const wchar_t *base = wcsrchr(path, L'\\');
    char name[256];
    wide_to_utf8(base ? base + 1 : path, name, sizeof name);
    raw_ui_open(path, 0, name, size);
    char path8[MAX_PATH * 3];
    wide_to_utf8(path, path8, sizeof path8);
    i32 i = lib_find_file(path8);
    static EditRecord rec;
    const LibItem *it = i >= 0 ? &g_app.library.items[i] : 0;
    if (!it || _wcsicmp(lib_item_path(*it).s, path)) return;
    g_rawui.edited = lib_item_edit(*it, &rec) == LIB_EDIT_UNREAD;
    rec.height = 0; // the height its game's clips are kept at isn't an edit of the player's
    g_rawui.edited |= !edit_is_default(rec);
}

// Share raw file for an unsaved session: it is saved when the link is made
static void raw_ui_open_session(u32 id)
{
    Session *s = session_find(id);
    if (!s) return;
    char file[300];
    save_file_name(s->exe, s->name, s->start_us, true, file, sizeof file);
    raw_ui_open(0, id, file, 0);
}

// The window's width, and its body's height from the choices on, so it keeps one size
static f32 raw_ui_w() { return kit_px(440); }

static void raw_ui_title(const char *title)
{
    ImGui::PushFont(g_font_title);
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
}

// A row: a dim label, then `value` in a box the width of the window less the Copy button, then Copy
static void raw_ui_copy_row(const char *id, const char *label, const char *value, bool big)
{
    f32 w = raw_ui_w(), fh = ImGui::GetFrameHeight(), bw = kit_px(84);
    kit_label(label);
    ImVec2 a = ImGui::GetCursorScreenPos();
    f32 h = big ? kit_px(44) : fh;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, ImVec2(a.x + w - bw - kit_px(8), a.y + h), col32(COL_HOVER), kit_px(6));
    if (big) ImGui::PushFont(g_font_title);
    ImVec2 ts = ImGui::CalcTextSize(value);
    text_clipped(dl, ImVec2(a.x + kit_px(10), floorf(a.y + (h - ts.y) / 2)), w - bw - kit_px(28), col32(COL_TEXT),
                 value);
    if (big) ImGui::PopFont();
    ImGui::SetCursorScreenPos(ImVec2(a.x + w - bw, a.y + (h - kit_px(34)) / 2));
    bool done = !strcmp(g_rawui.copied, id);
    char text[48];
    snprintf(text, sizeof text, "%s##%s", done ? ICON_CHECK "  Copied" : ICON_COPY "  Copy", id);
    if (kit_button(text, KIT_SECONDARY, ImVec2(bw, kit_px(34)), value[0] != 0)) {
        ImGui::SetClipboardText(value);
        str_set(g_rawui.copied, id);
        log_line("raw: %s copied", id);
    }
    ImGui::SetCursorScreenPos(ImVec2(a.x, a.y + h + kit_px(6)));
}

// The file's line under the window's title, and for an original with an edit what isn't in it: from the link's choices
// on, so the window keeps one size
static void raw_ui_file_line(const char *text)
{
    f32 w = raw_ui_w();
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(w, ImGui::GetTextLineHeight()));
    text_clipped(ImGui::GetWindowDrawList(), a, w, col32(COL_DIM), text);
    if (g_rawui.edited) {
        ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_WARN));
        ImGui::TextUnformatted("This is the original: your cuts, mutes and other edits aren't in it.");
        ImGui::PopStyleColor();
    }
    ImGui::Dummy(ImVec2(1, kit_px(10)));
}

// What the network check found, as one line (empty when nothing needs saying)
static const char *raw_ui_nat_line(P2pNat nat)
{
    if (nat == P2P_NAT_STRICT)
        return "Your network blocks most direct connections, so most people won't be able to download this. A "
               "different network, such as home internet instead of mobile data, may work.";
    return "";
}

static void raw_ui_choose()
{
    RawUi &u = g_rawui;
    f32 w = raw_ui_w();
    raw_ui_title("Share raw file");
    char size[24] = "", line[320];
    if (u.size) fmt_size((u64)u.size, size, sizeof size);
    snprintf(line, sizeof line, "%s%s%s", u.name, size[0] ? "  -  " : "", size);
    raw_ui_file_line(line);

    kit_label("LINK LASTS");
    f32 gap = kit_px(6), cw = floorf((w - (COUNT(P2P_DAYS) - 1) * gap) / COUNT(P2P_DAYS));
    for (i32 i = 0; i < COUNT(P2P_DAYS); i++) {
        char label[32];
        if (!P2P_DAYS[i]) snprintf(label, sizeof label, "Forever##rawdays%d", i);
        else snprintf(label, sizeof label, "%d day%s##rawdays%d", P2P_DAYS[i], P2P_DAYS[i] == 1 ? "" : "s", i);
        if (i) ImGui::SameLine(0, gap);
        if (kit_chip(label, u.days == P2P_DAYS[i], 0, cw)) u.days = P2P_DAYS[i];
    }
    ImGui::Dummy(ImVec2(1, kit_px(10)));

    ImVec2 r = ImGui::GetCursorScreenPos();
    f32 fh = ImGui::GetFrameHeight();
    ImVec2 ts = ImGui::CalcTextSize("PIN");
    ImGui::GetWindowDrawList()->AddText(ImVec2(r.x, floorf(r.y + (fh - ts.y) / 2)), col32(COL_TEXT), "PIN");
    ImGui::SetCursorScreenPos(ImVec2(r.x + w - kit_px(36), r.y));
    kit_toggle("##rawpin", &u.pin);
    ImGui::SetCursorScreenPos(ImVec2(r.x, r.y + fh + kit_px(4)));
    // The line under it is there either way, so nothing below moves when the PIN goes off or Forever is picked
    f32 lh = 2 * ImGui::GetTextLineHeightWithSpacing();
    ImVec2 l = ImGui::GetCursorScreenPos();
    ImGui::PushTextWrapPos(l.x - ImGui::GetWindowPos().x + w);
    if (u.pin && u.days) kit_dim("The person you send it to types the PIN to download.");
    else {
        ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_WARN));
        ImGui::TextWrapped("Anyone with the link%s can download this while your PC is on, until you stop it or delete "
                           "the footage.", u.pin ? " and PIN" : "");
        ImGui::PopStyleColor();
    }
    ImGui::PopTextWrapPos();
    ImGui::SetCursorScreenPos(ImVec2(l.x, l.y + lh));
    ImGui::Dummy(ImVec2(1, kit_px(6)));
    ImGui::PushTextWrapPos(l.x - ImGui::GetWindowPos().x + w);
    kit_dim("Rekodr has to stay open on this PC until the download is done.");
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(1, kit_px(8)));
    i32 k = kit_dialog_pair("Make link", KIT_PRIMARY, l.x + w);
    if (k < 0) ImGui::CloseCurrentPopup();
    if (k > 0) {
        u32 job = 0;
        if (u.session) {
            Session *s = session_find(u.session);
            if (s && (s->state == SES_NOT_SAVED || s->state == SES_ASKING) && session_save(s)) job = s->job;
            else if (s && s->state == SES_SAVING) job = s->job;
        }
        if (u.session && !job) {
            lib_message(true, "The session couldn't be saved");
            ImGui::CloseCurrentPopup();
            return;
        }
        u.share = raw_share_new(u.session ? 0 : u.path.s, job, u.pin, u.days);
        if (!u.share) {
            lib_message(true, "Stop a raw file link first: %d is the most", (int)RAW_MAX);
            ImGui::CloseCurrentPopup();
            return;
        }
        log_line("raw: making link %u (%d days, 0 Forever, %s)", u.share, u.days, u.pin ? "PIN" : "no PIN");
        u.stage = RAWUI_MAKING;
    }
}

static void raw_ui_making()
{
    RawUi &u = g_rawui;
    f32 w = raw_ui_w();
    static RawView v[RAW_VIEWS_MAX];
    RawView *x = 0;
    i32 n = raw_views(v, RAW_VIEWS_MAX);
    for (i32 i = 0; i < n; i++)
        if (v[i].id == u.share) x = &v[i];
    raw_ui_title("Share raw file");
    raw_ui_file_line(x && x->state > RAW_SAVING ? x->name : u.name);
    char status[96] = "";
    if (!x) str_set(status, "The link is gone");
    else if (x->state == RAW_SAVING)
        snprintf(status, sizeof status, "Saving the session  %d%%", (int)(x->save_progress * 100));
    else if (x->state == RAW_CHECKING) str_set(status, "Checking your network");
    else if (x->state == RAW_OPENING)
        str_set(status, x->unreached ? "Can't reach Rekodr's service yet. Still trying" : "Making the link");
    bool live = x && x->state == RAW_LIVE, failed = !x || x->state == RAW_FAILED;
    ui_wake(live || failed ? 1 : 10);
    // The link and PIN rows have their place from the start; while the link is made they're empty
    raw_ui_copy_row("link", "LINK", live ? x->url : status, false);
    if (u.pin) raw_ui_copy_row("pin", "PIN", live ? x->pin : "", true);
    ImGui::Dummy(ImVec2(1, kit_px(4)));
    f32 lh = 3 * ImGui::GetTextLineHeightWithSpacing();
    ImVec2 l = ImGui::GetCursorScreenPos();
    ImGui::PushTextWrapPos(l.x - ImGui::GetWindowPos().x + w);
    if (failed) {
        ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_RED));
        ImGui::TextWrapped("%s", x && x->error[0] ? x->error : "The link couldn't be made");
        ImGui::PopStyleColor();
    } else if (live && raw_ui_nat_line(x->nat)[0]) {
        ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_WARN));
        ImGui::TextWrapped("%s", raw_ui_nat_line(x->nat));
        ImGui::PopStyleColor();
    } else if (live && !u.days) {
        kit_dim("Lasts until you stop it. Stop it any time from Recent shares.");
    } else if (live) {
        kit_dim("Lasts %d day%s. Stop it any time from Recent shares.", u.days, u.days == 1 ? "" : "s");
    }
    ImGui::PopTextWrapPos();
    ImGui::SetCursorScreenPos(ImVec2(l.x, l.y + lh));
    ImGui::Dummy(ImVec2(1, kit_px(4)));
    i32 k = kit_dialog_pair(failed ? "Close" : "Done", KIT_PRIMARY, l.x + w, failed ? KIT_CANCEL : "Stop sharing");
    if (k < 0 && !failed && x) raw_share_stop(x->id);
    if (k != 0) {
        if (failed && x) raw_share_forget(x->id);
        ImGui::CloseCurrentPopup();
    }
}

static void raw_ui_warn()
{
    RawUi &u = g_rawui;
    f32 w = raw_ui_w();
    raw_ui_title(ICON_WARNING "  Before you share a raw file");
    ImGui::Dummy(ImVec2(w, kit_px(4)));
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + w);
    ImGui::TextWrapped("The file goes straight from your PC to the other person. They can see your IP address, so "
                       "only send the link to people you trust.");
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(1, kit_px(10)));
    i32 k = kit_dialog_pair("I understand", KIT_PRIMARY, ImGui::GetCursorScreenPos().x + w);
    if (k < 0) ImGui::CloseCurrentPopup();
    if (k > 0) {
        g_app.config.raw_warned = true;
        options_apply(0);
        log_line("raw: the IP warning was OKed");
        u.stage = RAWUI_CHOOSE;
    }
}

// Drawn every frame (ui.cpp)
static void raw_window()
{
    if (g_rawui.ask) {
        ImGui::OpenPopup("##rawshare");
        g_rawui.ask = false;
    }
    if (!kit_dialog_begin("##rawshare")) return;
    if (g_rawui.stage == RAWUI_WARN) raw_ui_warn();
    else if (g_rawui.stage == RAWUI_CHOOSE) raw_ui_choose();
    else raw_ui_making();
    kit_dialog_end();
}
