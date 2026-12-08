// The first-run setup: a few short pages on a first start, over the library, while recording already runs on the
// defaults. They show the clip key and ask about tooltips, the save folder, game detection, usage stats and
// sharing. Each answer changes the setting at once; Done on the last page marks it finished. Options > General runs
// it again.

enum { SETUP_BEG_RESOURCE = 10, SETUP_EXAMPLE_RESOURCE = 11 };
// The begging picture (assets/images/setup-beg.jpg): 15 frames of 240 x 230, 5 across and 3 down, at 10 a second.
static const i32 BEG_COLS = 5, BEG_ROWS = 3, BEG_FRAMES = 15, BEG_FPS = 10;

static void open_url(const char *url)
{
    wchar_t w[512];
    utf8_to_wide(url, w, COUNT(w));
    ShellExecuteW(0, L"open", w, 0, 0, SW_SHOWNORMAL);
    log_line("opened %s", url);
}

// A picture built into the exe (an RCDATA resource) as a texture.
static ID3D11ShaderResourceView *resource_texture(i32 id, i32 *w, i32 *h)
{
    HRSRC res = FindResourceW(0, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10)); // RT_RCDATA
    HGLOBAL mem = res ? LoadResource(0, res) : 0;
    BYTE *data = mem ? (BYTE *)LockResource(mem) : 0;
    DWORD size = res ? SizeofResource(0, res) : 0;
    IWICImagingFactory *wic = 0;
    IWICStream *stream = 0;
    IWICBitmapDecoder *dec = 0;
    IWICBitmapFrameDecode *frame = 0;
    IWICFormatConverter *conv = 0;
    ID3D11ShaderResourceView *srv = 0;
    u32 *pixels = 0;
    UINT fw = 0, fh = 0;
    if (!data || !size) goto done;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, 0, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) goto done;
    if (FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromMemory(data, size))) goto done;
    if (FAILED(wic->CreateDecoderFromStream(stream, 0, WICDecodeMetadataCacheOnDemand, &dec))) goto done;
    if (FAILED(dec->GetFrame(0, &frame)) || FAILED(wic->CreateFormatConverter(&conv))) goto done;
    if (FAILED(conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, 0, 0, WICBitmapPaletteTypeCustom)))
        goto done;
    conv->GetSize(&fw, &fh);
    if (!fw || !fh || fw > 8192 || fh > 8192) goto done;
    pixels = (u32 *)HeapAlloc(GetProcessHeap(), 0, (size_t)fw * fh * 4);
    if (pixels && SUCCEEDED(conv->CopyPixels(0, fw * 4, fw * fh * 4, (BYTE *)pixels))) {
        srv = gpu_texture(pixels, (i32)fw, (i32)fh);
        *w = (i32)fw;
        *h = (i32)fh;
    }
done:
    if (pixels) HeapFree(GetProcessHeap(), 0, pixels);
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    if (stream) stream->Release();
    if (wic) wic->Release();
    if (!srv) log_line("setup: picture %d couldn't be loaded", id);
    return srv;
}

// One answer to a question: a card with a round mark, a bold title and a dim line under it. The picked one is
// raised and edged in the accent, with the accent mark; the other is flat and dim. Both keep their size and place.
static bool setup_choice(const char *id, const char *title, const char *sub, bool chosen, f32 w, f32 h)
{
    ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + w, a.y + h);
    bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    if (clicked) dev_click("choice", title);
    bool hot = ImGui::IsItemHovered() && !chosen;
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 rr = dp(12), r = dp(9);
    dl->AddRectFilled(a, b, col32(chosen ? COL_PANEL2 : hot ? COL_HOVER : COL_PANEL), rr);
    if (chosen) dl->AddRect(a, b, col32(COL_ACCENT), rr, 0, dp(1.5f));
    ImVec2 c(a.x + dp(20) + r, a.y + h / 2);
    if (chosen) {
        dl->AddCircleFilled(c, r, col32(COL_ACCENT), 32);
        dl->AddCircleFilled(c, dp(3.5f), col32(COL_ACCENT_INK), 24);
    } else {
        dl->AddCircle(c, r - dp(0.75f), col32(hot ? COL_DIM : COL_FAINT), 32, dp(1.5f));
    }
    f32 tx = c.x + r + dp(16), max_x = b.x - dp(16);
    f32 th = g_font_bold->FontSize, sh = sub ? g_font_small->FontSize : 0, gap = sub ? dp(5) : 0;
    f32 ty = floorf(a.y + (h - th - gap - sh) / 2);
    opt_text_at(dl, g_font_bold, ImVec2(tx, ty), chosen || hot ? COL_TEXT : COL_DIM, title, max_x);
    if (sub) opt_text_at(dl, g_font_small, ImVec2(tx, ty + th + gap), chosen ? COL_DIM : COL_FAINT, sub, max_x);
    return clicked;
}

// Text with its letters `track` px further apart than the font sets them (negative: tighter). Returns the end.
static f32 setup_text_tracked(ImDrawList *dl, ImFont *f, ImVec2 p, u32 col, const char *s, f32 track)
{
    ImU32 c = col32(col);
    for (; *s; s++) {
        dl->AddText(f, f->FontSize, ImVec2(floorf(p.x), p.y), c, s, s + 1);
        p.x += f->GetCharAdvance((ImWchar)(u8)*s) + track;
    }
    return p.x;
}

// A key cap h tall at p: a raised top over a darker lip along its bottom edge, the key's name in the title font.
// Returns its width.
static f32 setup_keycap(ImDrawList *dl, ImVec2 p, f32 h, const char *name)
{
    f32 tw = text_w(g_font_title, name), w = fmaxf(h, tw + dp(36)), lip = dp(4), r = dp(10);
    ImVec2 q(p.x + w, p.y + h);
    dl->AddRectFilled(p, q, col32(0x050505), r);
    dl->AddRectFilled(p, ImVec2(q.x, q.y - lip), col32(COL_OFF), r);
    dl->AddRect(p, ImVec2(q.x, q.y - lip), col32(0x4a4a4a), r, 0, dp(1));
    opt_text_at(dl, g_font_title, ImVec2(floorf(p.x + (w - tw) / 2), floorf(p.y + (h - lip - g_font_title->FontSize) / 2)),
                COL_TEXT, name, q.x);
    return w;
}

// The setup's pages, in order. Back and Next (Done on the last) sit in the same place on every page.
enum SetupPage { SETUP_WELCOME, SETUP_FOLDER, SETUP_DETECTION, SETUP_DEVELOPMENT, SETUP_SHARING, SETUP_PAGES };
static i32 g_setup_page;
static bool g_setup_key_edit; // Welcome's clip key card shows its keys and length to change

// The clip key card back to showing them; keys still being pressed are let go.
static void setup_key_edit_end()
{
    if (g_app.options.capture_slot) capture_end(true);
    g_setup_key_edit = false;
}

static void setup_finish(const char *how)
{
    Config &c = g_app.config;
    setup_key_edit_end();
    c.setup_done = true;
    g_app.ui.setup_open = false;
    g_setup_page = SETUP_WELCOME;
    options_apply(0);
    log_line("setup %s: look-up %s, game detection %s, own key %s, usage stats %s, crash reports %s, tooltips %s, "
             "cloudflare %s", how, c.game_lookup ? "on" : "off", c.art_service.s[0] ? c.art_service.s : "off",
             c.sgdb_key[0] ? "set" : "none", c.send_stats ? "on" : "off", c.send_crashes ? "on" : "off",
             c.tooltips ? "on" : "off", r2_set_up() ? "set up" : "none");
}

// The clip key: the first hotkey that saves, by its place in c.hotkeys; -1 with none.
static i32 setup_clip_key(const Config &c)
{
    for (i32 i = 0; i < c.hotkey_count; i++)
        if (!strncmp(c.hotkeys[i].action.s, "save", 4)) return i;
    return -1;
}

// What a save hotkey's action saves, in words: "save 30s" -> "Saves the last 30 seconds".
static void setup_save_words(const char *action, char *out, i32 cap)
{
    static const char *const units[] = {"second", "minute", "hour"};
    f64 amount;
    i32 unit;
    save_length(action, &amount, &unit);
    snprintf(out, cap, "Saves the last %g %s%s", amount, units[unit], amount == 1 ? "" : "s");
}

// Two answers side by side, each half of w; returns the one clicked (0 or 1), else -1.
static i32 setup_pair(const char *id, const char *const titles[2], const char *const subs[2], i32 chosen, f32 w, f32 h)
{
    f32 gap = dp(12), half = floorf((w - gap) / 2);
    ImVec2 a = ImGui::GetCursorScreenPos();
    i32 hit = -1;
    ImGui::PushID(id);
    for (i32 i = 0; i < 2; i++) {
        ImGui::SetCursorScreenPos(ImVec2(a.x + i * (half + gap), a.y));
        ImGui::PushID(i);
        if (setup_choice("##c", titles[i], subs[i], chosen == i, half, h) && chosen != i) hit = i;
        ImGui::PopID();
    }
    ImGui::PopID();
    ImGui::SetCursorScreenPos(ImVec2(a.x, a.y + h));
    return hit;
}

// A page's title and the dim lines under it (none when text is 0), wrapped to x1. Returns the y under them. With `privacy`, a Privacy
// policy link sits at the title's right end and opens the policy (ui.cpp privacy_window).
static f32 setup_page_head(ImDrawList *dl, f32 x0, f32 x1, f32 y, const char *title, const char *text,
                           bool privacy = false)
{
    setup_text_tracked(dl, g_font_title, ImVec2(x0, y), COL_TEXT, title, -dp(0.4f));
    if (privacy) {
        static const char link[] = "Privacy policy";
        f32 lw = text_w(g_font_small, link);
        ImVec2 at(x1 - lw, floorf(y + (g_font_title->FontSize - g_font_small->FontSize) / 2));
        if (opt_link_at("##setupprivacy", at, link)) g_app.ui.privacy_open = true;
    }
    y += g_font_title->FontSize + dp(10);
    if (!text) return y + dp(10);
    ImGui::SetCursorScreenPos(ImVec2(x0, y));
    ImGui::PushTextWrapPos(x1 - ImGui::GetWindowPos().x);
    ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_DIM));
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    return ImGui::GetCursorScreenPos().y + dp(20);
}

// A card with a bold name and a switch at its right end. Returns true when the switch is turned.
static bool setup_toggle_row(ImDrawList *dl, f32 x0, f32 x1, f32 y, const char *name, const char *id, bool *v)
{
    f32 rh = dp(64), tw = kit_px(36);
    dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y + rh), col32(COL_PANEL), dp(12));
    opt_text_at(dl, g_font_bold, ImVec2(x0 + dp(20), floorf(y + (rh - g_font_bold->FontSize) / 2)), COL_TEXT, name,
                x1 - tw - dp(40));
    ImGui::SetCursorScreenPos(ImVec2(x1 - dp(20) - tw, floorf(y + (rh - ImGui::GetFrameHeight()) / 2)));
    return kit_toggle(id, v);
}

// Keys ("Alt+F7") as key caps h tall from p, with a + between them; a + with nothing before it is the + key itself.
// Returns the x after the last cap.
static f32 setup_keycaps(ImDrawList *dl, ImVec2 p, f32 h, const char *keys)
{
    char part[64];
    i32 n = 0;
    bool first = true;
    f32 x = p.x;
    for (const char *k = keys;; k++) {
        bool end = !*k;
        if (!end && (*k != '+' || n == 0) && n < (i32)sizeof part - 1) {
            part[n++] = *k;
            continue;
        }
        part[n] = 0;
        if (n) {
            if (!first) {
                opt_text_at(dl, g_font_big, ImVec2(x, floorf(p.y + (h - dp(4) - g_font_big->FontSize) / 2)), COL_DIM, "+",
                            x + dp(30));
                x += text_w(g_font_big, "+") + dp(10);
            }
            x += setup_keycap(dl, ImVec2(x, p.y), h, part) + dp(10);
            first = false;
        }
        n = 0;
        if (end) break;
    }
    return x - dp(10);
}

// The clip key on a card: its key caps and what it saves, with Change at the right end. Change turns the card into
// the key's controls in the same place: its keys (click, then press new ones) and its length, and Done where Change
// was. With no key that saves, Change adds one and waits for its keys.
static void setup_clip_key_card(ImDrawList *dl, f32 x0, f32 x1, f32 y, f32 h)
{
    Config &c = g_app.config;
    OptionsUi &o = g_app.options;
    if (g_setup_key_edit) capture_keys();
    i32 hk = setup_clip_key(c);
    f32 pad = dp(24), fh = ImGui::GetFrameHeight(), bw = dp(110);
    f32 bx = x1 - pad - bw, by = floorf(y + (h - fh) / 2);
    dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y + h), col32(COL_PANEL), dp(12));
    if (!g_setup_key_edit) {
        f32 kh = dp(60), kx = x0 + pad;
        if (hk >= 0 && c.hotkeys[hk].keys.s[0]) kx = setup_keycaps(dl, ImVec2(kx, floorf(y + (h - kh) / 2)), kh, c.hotkeys[hk].keys.s) + dp(24);
        char head[96] = "No key saves a clip yet";
        if (hk >= 0) setup_save_words(c.hotkeys[hk].action.s, head, sizeof head);
        opt_text_at(dl, g_font_big, ImVec2(kx, floorf(y + (h - g_font_big->FontSize) / 2)), COL_TEXT, head, bx - dp(16));
        ImGui::SetCursorScreenPos(ImVec2(bx, by));
        if (kit_button("Change##setupkey", KIT_SECONDARY, ImVec2(bw, 0))) {
            g_setup_key_edit = true;
            if (hk < 0 && c.hotkey_count < COUNT(c.hotkeys)) {
                Hotkey *k = &c.hotkeys[c.hotkey_count++];
                *k = {};
                str_set(k->action.s, "save 30s");
                capture_start(c.hotkey_count - 1, true);
            }
        }
        return;
    }

    // KEYS and LENGTH over their controls
    f32 sh = g_font_small->FontSize, top = floorf(y + (h - sh - dp(8) - fh) / 2), cy = top + sh + dp(8);
    f32 kx = x0 + pad, kw = dp(250), lx = kx + kw + dp(20), nw = dp(64), uw = dp(80);
    opt_text_at(dl, g_font_small, ImVec2(kx, top), COL_DIM, "KEYS", kx + kw);
    opt_text_at(dl, g_font_small, ImVec2(lx, top), COL_DIM, "LENGTH", bx - dp(8));
    bool capturing = hk >= 0 && o.capture_slot == hk + 1;
    ImGui::SetCursorScreenPos(ImVec2(kx, cy));
    if (ImGui::InvisibleButton("##setupkeys", ImVec2(kw, fh)) && hk >= 0) {
        if (capturing) capture_end(true);
        else capture_start(hk, false);
        capturing = !capturing;
    }
    bool hot = ImGui::IsItemHovered();
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    f32 fr = ImGui::GetStyle().FrameRounding;
    dl->AddRectFilled(ImVec2(kx, cy), ImVec2(kx + kw, cy + fh), col32(capturing ? COL_ACCENT_SOFT : hot ? COL_HOVER : COL_PANEL2), fr);
    const char *keys = hk >= 0 ? c.hotkeys[hk].keys.s : "";
    if (capturing || !keys[0])
        opt_text_at(dl, g_font_bold, ImVec2(kx + dp(12), floorf(cy + (fh - g_font_bold->FontSize) / 2)),
                    capturing ? COL_TEXT : COL_DIM, capturing ? "Press keys..." : "Set keys", kx + kw);
    else
        opt_keycaps(dl, ImVec2(kx + dp(8), cy + floorf((fh - dp(26)) / 2)), dp(26), keys, kx + kw - dp(8));
    if (hk >= 0) {
        Hotkey *k = &c.hotkeys[hk];
        f64 amount;
        i32 unit;
        save_length(k->action.s, &amount, &unit);
        ImGui::SetCursorScreenPos(ImVec2(lx, cy));
        bool changed = opt_number("##setupamount", &amount, 0.1, 100000, nw);
        ImGui::SetCursorScreenPos(ImVec2(lx + nw + dp(6), cy));
        changed |= opt_combo("##setupunit", LENGTH_UNITS, 0, COUNT(LENGTH_UNITS), &unit, uw);
        if (changed) {
            set_save_action(&k->action, amount, unit);
            log_line("setup: hotkey %s does %s", k->keys.s, k->action.s);
            options_apply(APPLY_HOTKEYS);
        }
    }
    ImGui::SetCursorScreenPos(ImVec2(bx, by));
    if (kit_button("Done##setupkeydone", KIT_PRIMARY, ImVec2(bw, 0))) setup_key_edit_end();
}

// Welcome: what Rekodr does, the clip key, tooltips and starting with Windows.
static void setup_page_welcome(ImDrawList *dl, f32 x0, f32 x1, f32 y, f32 pair_h)
{
    Config &c = g_app.config;
    setup_text_tracked(dl, g_font_hero, ImVec2(x0, y), COL_TEXT, "Welcome to " APP_NAME, -dp(0.6f));
    y += g_font_hero->FontSize + dp(8);
    opt_text_at(dl, g_font, ImVec2(x0, y), COL_DIM, "It keeps the last while of your games, so you can save a clip after it happens.",
                x1);
    y += g_font->FontSize + dp(24);
    f32 ph = dp(108);
    setup_clip_key_card(dl, x0, x1, y, ph);
    y += ph + dp(32);

    opt_text_at(dl, g_font_big, ImVec2(x0, y), COL_TEXT, "Tooltips", x1);
    y += g_font_big->FontSize + dp(12);
    ImGui::SetCursorScreenPos(ImVec2(x0, y));
    static const char *const titles[] = {"Show tooltips", "I know what I'm doing"};
    static const char *const subs[] = {0, 0};
    i32 hit = setup_pair("tips", titles, subs, c.tooltips ? 0 : 1, x1 - x0, pair_h);
    if (hit >= 0) {
        c.tooltips = hit == 0;
        log_line("setup: tooltips %s", c.tooltips ? "on" : "off");
        options_apply(0);
    }
    y += pair_h + dp(24);

    // Start with Windows: the Run value, read when the page comes into view and after the switch is turned
    static bool on;
    static i32 read_frame;
    i32 frame = ImGui::GetFrameCount();
    if (!read_frame || frame - read_frame > 1) on = startup_on();
    read_frame = frame;
    if (setup_toggle_row(dl, x0, x1, y, "Start with Windows", "##setupstartup", &on)) {
        startup_set(on);
        log_line("setup: start with Windows %s", on ? "on" : "off");
    }
}

// A drive clips can go on
struct SetupDrive {
    wchar_t letter;
    char name[48]; // its label, "" with none
    u64 total, free;
};
static const i32 SETUP_DRIVES = 4;                 // the page shows this many at most
static const u64 SETUP_LOW_BYTES = 20000000000ull; // less free than this is drawn as a warning

// The folder for clips on a drive: the default folder on the default's own drive, <drive>:\Rekodr on any other.
static Path setup_folder_on(const Path &def, wchar_t letter)
{
    if (def.s[0] && def.s[1] == L':' && towupper(def.s[0]) == towupper(letter)) return def;
    Path p = {};
    swprintf(p.s, MAX_PATH, L"%c:\\" APP_NAME, towupper(letter));
    return p;
}

// Where the buffer goes when the save folder moves from `from` to `to`: on to's drive, as a hidden "buffer" folder
// in it beside Clips and Sessions, or the default folder (def) when to is on def's drive or on no drive. A buffer
// the player put somewhere else in Options (neither def nor the one for `from`) stays where it is.
static Path setup_buffer_for(const Path &from, const Path &to, const Path &buffer, const Path &def)
{
    auto own = [&](const Path &save) {
        bool on_def = save.s[1] == L':' && def.s[1] == L':' && towupper(save.s[0]) == towupper(def.s[0]);
        return save.s[1] != L':' || on_def ? def : path_join(save, L"buffer");
    };
    if (_wcsicmp(buffer.s, def.s) && _wcsicmp(buffer.s, own(from).s)) return buffer;
    return own(to);
}

// Keeps the `keep` drives with the most free space, in letter order. Returns how many are left.
static i32 setup_drives_keep(SetupDrive *d, i32 n, i32 keep)
{
    while (n > keep) {
        i32 least = 0;
        for (i32 i = 1; i < n; i++)
            if (d[i].free < d[least].free) least = i;
        for (i32 i = least; i + 1 < n; i++) d[i] = d[i + 1];
        n--;
    }
    return n;
}

// The PC's fixed drives, the SETUP_DRIVES with the most free space when there are more.
static i32 setup_drives(SetupDrive *out)
{
    SetupDrive all[26];
    i32 n = 0;
    DWORD mask = GetLogicalDrives();
    for (i32 i = 0; i < 26; i++) {
        if (!(mask & (1u << i))) continue;
        wchar_t root[] = {(wchar_t)(L'A' + i), L':', L'\\', 0}, label[64] = L"";
        ULARGE_INTEGER avail, total;
        if (GetDriveTypeW(root) != DRIVE_FIXED || !GetDiskFreeSpaceExW(root, &avail, &total, 0) || !total.QuadPart) continue;
        GetVolumeInformationW(root, label, COUNT(label), 0, 0, 0, 0, 0);
        SetupDrive &d = all[n++];
        d = {};
        d.letter = root[0];
        d.total = total.QuadPart;
        d.free = avail.QuadPart;
        wide_to_utf8(label, d.name, sizeof d.name);
    }
    n = setup_drives_keep(all, n, SETUP_DRIVES);
    memcpy(out, all, n * sizeof *out);
    return n;
}

// One drive: its letter and name, a bar of how full it is, and its free space. The one the save folder is on is
// raised and edged in the accent, as a picked answer is; all keep their size and place.
static bool setup_drive_card(const SetupDrive &d, bool chosen, f32 w, f32 h)
{
    ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + w, a.y + h);
    char letter[8], free_text[32], line[48];
    snprintf(letter, sizeof letter, "%c:", (char)d.letter);
    bool clicked = ImGui::InvisibleButton("##drive", ImVec2(w, h));
    if (clicked) dev_click("drive", letter);
    bool hot = ImGui::IsItemHovered() && !chosen;
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 rr = dp(12), pad = dp(16), x0 = a.x + pad, x1 = b.x - pad;
    dl->AddRectFilled(a, b, col32(chosen ? COL_PANEL2 : hot ? COL_HOVER : COL_PANEL), rr);
    if (chosen) dl->AddRect(a, b, col32(COL_ACCENT), rr, 0, dp(1.5f));
    f32 y = a.y + dp(14), lw = text_w(g_font_big, letter);
    opt_text_at(dl, g_font_big, ImVec2(x0, y), chosen || hot ? COL_TEXT : COL_DIM, letter, x1);
    opt_text_at(dl, g_font_small, ImVec2(x0 + lw + dp(8), floorf(y + g_font_big->FontSize - g_font_small->FontSize - dp(2))),
                COL_FAINT, d.name, x1);
    y += g_font_big->FontSize + dp(12);
    f32 bar_h = dp(6), used = d.total ? (f32)((f64)(d.total - d.free) / (f64)d.total) : 0;
    bool low = d.free < SETUP_LOW_BYTES;
    dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y + bar_h), col32(COL_OFF), bar_h / 2);
    f32 ux = fmaxf(x0 + bar_h, floorf(x0 + (x1 - x0) * fminf(1, used)));
    dl->AddRectFilled(ImVec2(x0, y), ImVec2(ux, y + bar_h), col32(low ? COL_WARN : chosen ? COL_ACCENT : COL_DIM), bar_h / 2);
    y += bar_h + dp(10);
    bytes_text((i64)d.free, free_text, sizeof free_text);
    snprintf(line, sizeof line, "%s free", free_text);
    opt_text_at(dl, g_font_bold, ImVec2(x0, y), low ? COL_WARN : chosen || hot ? COL_TEXT : COL_DIM, line, x1);
    return clicked;
}

// The save folder: the PC's drives side by side with their free space, and under them the folder in a box to type
// in and a button for any other one. A drive's card puts the folder on it (setup_folder_on); a typed or picked
// folder gets a Rekodr folder in it (app_folder_in). The folder is made at once if it isn't there.
static void setup_page_folder(ImDrawList *dl, f32 x0, f32 x1, f32 y)
{
    Config &c = g_app.config;
    y = setup_page_head(dl, x0, x1, y, "Where should footage go?", 0);
    // The drives, read when the page comes into view and after the folder changes
    static SetupDrive drives[SETUP_DRIVES];
    static i32 drive_count, read_frame;
    i32 frame = ImGui::GetFrameCount();
    if (!read_frame || frame - read_frame > 1) drive_count = setup_drives(drives);
    read_frame = frame;

    bool changed = false;
    Path from = c.save_dir;
    wchar_t on = c.save_dir.s[1] == L':' ? (wchar_t)towupper(c.save_dir.s[0]) : 0;
    f32 gap = dp(12), card_h = dp(104);
    i32 cols = drive_count < 2 ? 2 : drive_count;
    f32 cw = floorf((x1 - x0 - gap * (cols - 1)) / cols);
    for (i32 i = 0; i < drive_count; i++) {
        ImGui::SetCursorScreenPos(ImVec2(x0 + i * (cw + gap), y));
        ImGui::PushID(i);
        if (setup_drive_card(drives[i], drives[i].letter == on, cw, card_h) && drives[i].letter != on) {
            c.save_dir = setup_folder_on(config_default_save_dir(), drives[i].letter);
            changed = true;
        }
        ImGui::PopID();
    }
    if (drive_count) y += card_h + dp(16);

    // The folder, typed in place, and the picker
    f32 fh = ImGui::GetFrameHeight();
    char path[MAX_PATH * 3], text[MAX_PATH * 3];
    wide_to_utf8(c.save_dir.s, path, sizeof path);
    ImGui::SetCursorScreenPos(ImVec2(x0, y));
    if (opt_text("##setupsave", path, x1 - x0 - fh - dp(8), 0, 0, text, sizeof text) && trim(text)[0]) {
        Path typed = {};
        utf8_to_wide(trim(text), typed.s, MAX_PATH);
        typed = app_folder_in(typed);
        if (wcscmp(typed.s, c.save_dir.s)) {
            c.save_dir = typed;
            changed = true;
        }
    }
    ImGui::SetCursorScreenPos(ImVec2(x1 - fh, y));
    Path picked = {};
    kit_next_tip("Choose a folder");
    if (kit_icon_button(ICON_FOLDER, "##setupfolder", KIT_SECONDARY) && pick_folder(c.save_dir, &picked) &&
        (picked = app_folder_in(picked), wcscmp(picked.s, c.save_dir.s))) {
        c.save_dir = picked;
        changed = true;
    }
    if (changed) {
        SHCreateDirectoryExW(0, c.save_dir.s, 0);
        wide_to_utf8(c.save_dir.s, path, sizeof path);
        log_line("setup: save folder %s", path);
        Path def = config_default_buffer_dir(g_app.paths);
        Path buffer = setup_buffer_for(from, c.save_dir, c.buffer_want.s[0] ? c.buffer_want : c.buffer_dir, def);
        if (_wcsicmp(buffer.s, c.buffer_dir.s) || c.buffer_want.s[0]) {
            if (_wcsicmp(buffer.s, def.s)) {
                SHCreateDirectoryExW(0, buffer.s, 0);
                SetFileAttributesW(buffer.s, GetFileAttributesW(buffer.s) | FILE_ATTRIBUTE_HIDDEN);
            }
            wide_to_utf8(buffer.s, path, sizeof path);
            log_line("setup: buffer folder %s", path);
            if (!c.buffer_size_own) config_buffer_size_for_drive(&c, buffer); // sized for its new drive
            bm_pick(buffer); // the footage moves there, as from Options
        }
        options_apply(APPLY_RECORDER | APPLY_AUDIO);
        read_frame = 0; // read the free space again
    }
}

// What the service changes: the same clip with the game's icon and name, and without, where the game isn't known
// and the clip has only the exe's name; while No is picked, what the player does by hand under it, and a box for
// their own SteamGridDB key.
static const char SETUP_EXAMPLE_GAME[] = "Counter-Strike 2", SETUP_EXAMPLE_EXE[] = "cs2.exe";

// One example clip, w wide at a: its picture, and under it the game's icon and name, or with no game known a plain
// glyph and the exe's name. The picture is a frame built into the exe (assets/images/setup-example.jpg). Returns
// its height.
static f32 setup_example_card(ImDrawList *dl, ImVec2 a, f32 w, bool known)
{
    static ID3D11ShaderResourceView *pic;
    static bool pic_tried;
    if (!pic_tried) {
        pic_tried = true;
        i32 pw, ph;
        pic = resource_texture(SETUP_EXAMPLE_RESOURCE, &pw, &ph);
    }
    f32 r = kit_px(4), th = floorf(w * 9 / 16), isz = dp(24);
    ImVec2 t0 = a, t1(a.x + w, a.y + th);
    if (pic) dl->AddImageRounded((ImTextureID)pic, t0, t1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, r);
    else dl->AddRectFilled(t0, t1, col32(COL_PANEL2), r);
    f32 y = t1.y + dp(10);
    ID3D11ShaderResourceView *icon = known ? game_icon(SETUP_EXAMPLE_GAME) : 0;
    if (icon) dl->AddImageRounded((ImTextureID)icon, ImVec2(t0.x, y), ImVec2(t0.x + isz, y + isz), ImVec2(0, 0), ImVec2(1, 1),
                                  IM_COL32_WHITE, kit_px(3));
    else {
        dl->AddRectFilled(ImVec2(t0.x, y), ImVec2(t0.x + isz, y + isz), col32(COL_PANEL2), kit_px(3));
        ImVec2 is = g_font_icon->CalcTextSizeA(g_font_icon->FontSize, FLT_MAX, 0, ICON_VIDEO);
        dl->AddText(g_font_icon, g_font_icon->FontSize, ImVec2(floorf(t0.x + (isz - is.x) / 2), floorf(y + (isz - is.y) / 2)),
                    col32(COL_FAINT), ICON_VIDEO);
    }
    opt_text_at(dl, g_font_bold, ImVec2(t0.x + isz + dp(10), floorf(y + (isz - g_font_bold->FontSize) / 2)), COL_TEXT,
                known ? SETUP_EXAMPLE_GAME : SETUP_EXAMPLE_EXE, t1.x);
    return th + dp(10) + isz;
}

// The same clip with the service and without, side by side; returns the y under them.
static f32 setup_detection_example(ImDrawList *dl, f32 x0, f32 x1, f32 y)
{
    f32 sh = g_font_small->FontSize, gap = dp(24), ew = floorf((x1 - x0 - gap) / 2), pw = floorf(ew * 0.7f), card_h = 0;
    for (i32 i = 0; i < 2; i++) {
        f32 ex = x0 + i * (ew + gap);
        opt_text_at(dl, g_font_small, ImVec2(ex, y), COL_DIM, i == 0 ? "With our service" : "Without", ex + ew);
        card_h = setup_example_card(dl, ImVec2(ex, y + sh + dp(8)), pw, i == 0);
    }
    return y + sh + dp(8) + card_h;
}

// What is done by hand without the service, in two columns, and the player's own SteamGridDB key.
static void setup_detection_by_hand(ImDrawList *dl, f32 x0, f32 x1, f32 ly)
{
    Config &c = g_app.config;
    f32 sh = g_font_small->FontSize, bh = g_font_bold->FontSize, fh = ImGui::GetFrameHeight();
    f32 gap = dp(24), ew = floorf((x1 - x0 - gap) / 2);
    static const char *const icons[] = {ICON_EDIT, ICON_APPS, ICON_GAME, ICON_TAG};
    static const char *const lines[] = {"Name each game Discord doesn't know", "Sort it in Options > Apps",
                                        "Add your own key for its art", "Go without modpack names and emojis"};
    opt_text_at(dl, g_font_bold, ImVec2(x0, ly), COL_TEXT, "Without it, you", x1);
    ly += bh + dp(10);
    for (i32 i = 0; i < 4; i++) {
        f32 lx = x0 + (i % 2) * (ew + gap), row = ly + (i / 2) * (sh + dp(10)), is = dp(14);
        dl->AddText(g_font_icon, is, ImVec2(lx, floorf(row + (sh - is) / 2 + dp(1))), col32(COL_DIM), icons[i]);
        opt_text_at(dl, g_font_small, ImVec2(lx + dp(24), row), COL_DIM, lines[i], lx + ew);
    }

    // The player's own SteamGridDB key, for art the service would have found
    f32 pad = dp(16), cy = ly + 2 * (sh + dp(10)) + dp(10);
    f32 key_h = pad + bh + dp(4) + sh + dp(12) + fh + pad;
    dl->AddRectFilled(ImVec2(x0, cy), ImVec2(x1, cy + key_h), col32(COL_PANEL), dp(12));
    f32 bw = text_w(g_font, "Get a key") + dp(36), text_end = x1 - pad - bw - dp(12);
    opt_text_at(dl, g_font_bold, ImVec2(x0 + pad, cy + pad), COL_TEXT, "Your own SteamGridDB key", text_end);
    opt_text_at(dl, g_font_small, ImVec2(x0 + pad, cy + pad + bh + dp(4)), COL_DIM,
                "Free: sign in at steamgriddb.com, then Preferences > API", text_end);
    ImGui::SetCursorScreenPos(ImVec2(x1 - pad - bw, floorf(cy + pad + (bh + dp(4) + sh - fh) / 2)));
    if (kit_button("Get a key##setupsgdb", KIT_SECONDARY, ImVec2(bw, 0))) open_url(OPT_SGDB_KEY_URL);
    ImGui::SetCursorScreenPos(ImVec2(x0 + pad, cy + pad + bh + dp(4) + sh + dp(12)));
    char key[sizeof c.sgdb_key];
    if (opt_text("##setupsgdbkey", c.sgdb_key, x1 - x0 - 2 * pad, ImGuiInputTextFlags_Password, "Paste your key here", key,
                 sizeof key)) {
        str_set(c.sgdb_key, trim(key));
        log_line("setup: own SteamGridDB key %s", c.sgdb_key[0] ? "set" : "cleared");
        options_apply(0);
    }
}

// Game detection: whether Rekodr's service is asked about the player's games (art_service) and told the games the
// player picks (gamedb_pick). No turns it off, so nothing about a game goes to the service; games are then named from
// Discord's game list and the names the player types.
static void setup_page_detection(ImDrawList *dl, f32 x0, f32 x1, f32 y, f32 pair_h)
{
    Config &c = g_app.config;
    y = setup_page_head(dl, x0, x1, y, "Use our game detection?",
                        APP_NAME " looks at a game's exe and checks it against our list, so your clips get the game's "
                        "name and art.", true);
    ImGui::SetCursorScreenPos(ImVec2(x0, y));
    static const char *const titles[] = {"Sure", "No thanks"};
    static const char *const subs[] = {0, "Only Discord's game list; the rest by hand"};
    bool on = c.game_lookup && c.art_service.s[0];
    ImGui::BeginDisabled(!c.game_lookup);
    i32 hit = setup_pair("detect", titles, subs, on ? 0 : 1, x1 - x0, pair_h);
    ImGui::EndDisabled();
    if (hit >= 0) {
        bool yes = hit == 0;
        str_set(c.art_service.s, yes ? ART_SERVICE_HOST : "");
        gamedb_set_service(c.art_service.s);
        log_line("setup: game detection %s", yes ? "on" : "off");
        options_apply(0);
    }
    f32 ey = y + pair_h + dp(20);
    if (!c.game_lookup) { // Options' switch holds this one off; the page can't turn it back on
        static const char note[] = "Look up games online is off in Options, so this is too.";
        opt_text_at(dl, g_font_small, ImVec2(x0, y + pair_h + dp(10)), COL_DIM, note, x1);
        ey += g_font_small->FontSize + dp(10);
    }
    ey = setup_detection_example(dl, x0, x1, ey);
    if (!c.game_lookup || on) return;
    setup_detection_by_hand(dl, x0, x1, ey + dp(20));
}

// Help development: the daily report and the settings one (the same switch as Options' Send usage stats, in plainer
// words), and under them crash reports. The begging picture shows only once the answer to the first is no.
static void setup_page_development(ImDrawList *dl, f32 x0, f32 x1, f32 y, f32 pair_h)
{
    Config &c = g_app.config;
    y = setup_page_head(dl, x0, x1, y, "Help development?",
                        "We learn how " APP_NAME " runs on PCs like yours. Once a day: the version, Windows build, "
                        "encoder, FPS and resolution, slow-PC warnings, and how much it gets used in each game. We also "
                        "read your settings, to make better defaults. Never your clips, files or paths.", true);
    ImGui::SetCursorScreenPos(ImVec2(x0, y));
    static const char *const titles[] = {"Sure, send", "No thanks"};
    static const char *const subs[] = {0, 0};
    ImGui::BeginDisabled(!c.game_lookup);
    i32 hit = setup_pair("stats", titles, subs, c.send_stats && c.game_lookup ? 0 : 1, x1 - x0, pair_h);
    ImGui::EndDisabled();
    if (hit >= 0) {
        c.send_stats = hit == 0;
        log_line("setup: usage stats %s", c.send_stats ? "on" : "off");
        options_apply(0);
    }
    y += pair_h + dp(16);
    bool crashes = c.send_crashes && c.game_lookup;
    ImGui::BeginDisabled(!c.game_lookup);
    if (setup_toggle_row(dl, x0, x1, y, "Send crash reports", "##setupcrashes", &crashes)) {
        c.send_crashes = crashes;
        log_line("setup: crash reports %s", c.send_crashes ? "on" : "off");
        options_apply(0);
    }
    ImGui::EndDisabled();
    if (c.send_stats && c.game_lookup) return;
    static ID3D11ShaderResourceView *beg;
    static i32 beg_w, beg_h;
    static bool tried;
    if (!tried) {
        beg = resource_texture(SETUP_BEG_RESOURCE, &beg_w, &beg_h);
        tried = true;
    }
    if (!beg) return;
    f32 pic_h = dp(150), pic_w = floorf(pic_h * ((f32)beg_w / BEG_COLS) / ((f32)beg_h / BEG_ROWS));
    ImVec2 a(floorf((x0 + x1 - pic_w) / 2), y + dp(64) + dp(28));
    i32 f = (i32)(ImGui::GetTime() * BEG_FPS) % BEG_FRAMES;
    ImVec2 uv0((f32)(f % BEG_COLS) / BEG_COLS, (f32)(f / BEG_COLS) / BEG_ROWS);
    ImVec2 uv1(uv0.x + 1.0f / BEG_COLS, uv0.y + 1.0f / BEG_ROWS);
    dl->AddImageRounded((ImTextureID)beg, a, ImVec2(a.x + pic_w, a.y + pic_h), uv0, uv1, IM_COL32_WHITE, dp(4));
    ui_wake(2); // keep drawing: it moves
}

// Discord's upload limit on one file without Nitro, in MB.
static const i32 DISCORD_FREE_MB = 20;

// Sharing: the player's own Cloudflare, as the upgrade from posting the file in Discord. Discord's cap on one file,
// an arrow, and R2's free storage for links; under it the account, signed in the same way as in Options.
static void setup_page_sharing(ImDrawList *dl, f32 x0, f32 x1, f32 y)
{
    y = setup_page_head(dl, x0, x1, y, "Share with your own links",
                        "Free with a Cloudflare account. Your links last, and they play in Discord.");
    f32 pad = dp(28), sh = g_font_small->FontSize;
    f32 big_h = g_font_number->FontSize, pill_h = big_h + dp(10);
    f32 hero_h = pill_h + dp(8) + sh, acc_h = dp(64), card_h = pad + hero_h + pad + acc_h;
    ImVec2 a(x0, y), b(x1, y + card_h);
    dl->AddRectFilled(a, b, col32(COL_PANEL), dp(12));

    // 20 MB -> 10 GB
    {
        char from[24], to[24];
        snprintf(from, sizeof from, "%d MB", DISCORD_FREE_MB);
        snprintf(to, sizeof to, "%.0f GB", R2_FREE_GB);
        f32 left = x0 + pad, right = x1 - pad, top = y + pad, mid = floorf(top + pill_h / 2);
        f32 pill_w = text_w(g_font_number, to) + dp(40), pill_x = right - pill_w, cap_y = top + pill_h + dp(8);
        opt_text_at(dl, g_font_number, ImVec2(left, floorf(mid - big_h / 2)), COL_FAINT, from, pill_x);
        opt_text_at(dl, g_font_small, ImVec2(left, cap_y), COL_DIM, "a file in Discord", pill_x);
        f32 ax0 = left + text_w(g_font_number, from) + dp(24), ax1 = pill_x - dp(16), head = dp(8), thick = dp(2);
        if (ax1 - ax0 > head * 2) {
            dl->AddRectFilled(ImVec2(ax0, mid - thick / 2), ImVec2(ax1 - head, mid + thick / 2), col32(COL_DIM));
            dl->AddTriangleFilled(ImVec2(ax1 - head * 1.4f, mid - head), ImVec2(ax1, mid), ImVec2(ax1 - head * 1.4f, mid + head),
                                  col32(COL_DIM));
        }
        dl->AddRectFilled(ImVec2(pill_x, top), ImVec2(right, top + pill_h), col32(COL_ACCENT), pill_h / 2);
        opt_text_at(dl, g_font_number, ImVec2(pill_x + dp(20), floorf(mid - big_h / 2)), COL_ACCENT_INK, to, right);
        static const char store[] = "free storage";
        opt_text_at(dl, g_font_small, ImVec2(floorf(pill_x + (pill_w - text_w(g_font_small, store)) / 2), cap_y), COL_DIM,
                    store, right + 1);
    }

    // The account: Cloudflare's mark, its name and state, and the one button
    {
        f32 ay = y + pad + hero_h + pad;
        dl->AddLine(ImVec2(x0 + pad, ay), ImVec2(x1 - pad, ay), col32(COL_LINE), dp(1));
        f32 lg = dp(32), my = ay + acc_h / 2, tx = x0 + pad + lg + dp(14);
        host_logo_draw(dl, HOST_R2, ImVec2(x0 + pad, floorf(my - lg / 2)), lg);
        R2Status st = r2_status();
        char status[400];
        u32 col = r2_account_line(st, status, sizeof status);
        f32 th = g_font_bold->FontSize, ty = floorf(my - (th + dp(4) + sh) / 2);
        f32 bw = text_w(g_font, "Sign in with Cloudflare") + dp(36), fh = ImGui::GetFrameHeight();
        opt_text_at(dl, g_font_bold, ImVec2(tx, ty), COL_TEXT, "Cloudflare R2", x1 - pad - bw - dp(16));
        opt_text_at(dl, g_font_small, ImVec2(tx, ty + th + dp(4)), col, status, x1 - pad - bw - dp(16));
        ImGui::SetCursorScreenPos(ImVec2(x1 - pad - bw, floorf(my - fh / 2)));
        r2_account_button("setup", "Sign in with Cloudflare", bw);
    }
    opt_text_at(dl, g_font_small, ImVec2(x0, b.y + dp(12)), COL_DIM, "Or later, in Options > Integrations.", x1);
}

static void setup_window()
{
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(kit_px(28), kit_px(24)));
    ImGui::BeginChild("##setup", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding, 0);
    ImGui::PopStyleVar();
    ImVec2 avail = ImGui::GetContentRegionAvail(), top = ImGui::GetCursorScreenPos();
    f32 w = fminf(avail.x, dp(640)), x0 = floorf(top.x + (avail.x - w) / 2), x1 = x0 + w;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const f32 PAIR_H = dp(68), PAGE_H = dp(470);
    f32 y = top.y + dp(28);
    if (g_setup_key_edit && g_setup_page != SETUP_WELCOME) setup_key_edit_end();
    i32 page = g_setup_page;
    switch (page) {
    case SETUP_WELCOME: setup_page_welcome(dl, x0, x1, y, PAIR_H); break;
    case SETUP_FOLDER: setup_page_folder(dl, x0, x1, y); break;
    case SETUP_DETECTION: setup_page_detection(dl, x0, x1, y, PAIR_H); break;
    case SETUP_DEVELOPMENT: setup_page_development(dl, x0, x1, y, PAIR_H); break;
    default: setup_page_sharing(dl, x0, x1, y); break;
    }

    // Back, the page dots and Next or Done: at the window's foot, or under the tallest page if the window is short
    f32 fh = ImGui::GetFrameHeight(), bw = dp(120);
    f32 by = floorf(fmaxf(y + PAGE_H, top.y + avail.y - fh - dp(8)));
    ImGui::SetCursorScreenPos(ImVec2(x0, by));
    if (kit_button("Back##setupback", KIT_SECONDARY, ImVec2(bw, 0), page > 0)) g_setup_page = page - 1;
    {
        f32 d = dp(6), cur = dp(18), gap = dp(6), dw = (SETUP_PAGES - 1) * d + cur + (SETUP_PAGES - 1) * gap;
        f32 dx = floorf((x0 + x1 - dw) / 2), dy = floorf(by + (fh - d) / 2);
        for (i32 i = 0; i < SETUP_PAGES; i++) {
            f32 pw = i == page ? cur : d;
            dl->AddRectFilled(ImVec2(dx, dy), ImVec2(dx + pw, dy + d), col32(i == page ? COL_TEXT : COL_FAINT), d / 2);
            dx += pw + gap;
        }
    }
    ImGui::SetCursorScreenPos(ImVec2(x1 - bw, by));
    if (page < SETUP_PAGES - 1) {
        if (kit_button("Next##setupnext", KIT_PRIMARY, ImVec2(bw, 0))) g_setup_page = page + 1;
    } else if (kit_button("Done##setupdone", KIT_PRIMARY, ImVec2(bw, 0))) {
        setup_finish("finished");
    }
    ImGui::SetCursorScreenPos(ImVec2(x0, by + fh));
    ImGui::Dummy(ImVec2(0, dp(16)));
    kit_scroll_fade_window();
    ImGui::EndChild();
    ffget_bar();
}
