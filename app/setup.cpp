// The first-run setup: a few short pages on a first start, over the library. They show the clip key and ask about
// tooltips, the save folder, game detection and Share raw file, usage stats and sharing. Each answer changes the
// setting at once; picking one of the last page's two cards marks it finished, and recording starts then.
// Options > General runs it again.

enum { SETUP_BEG_RESOURCE = 10, SETUP_EXAMPLE_RESOURCE = 11 };
// The begging picture (assets/images/setup-beg.jpg): 15 frames of 240 x 230, 5 across and 3 down, at 10 a second.
static const i32 BEG_COLS = 5, BEG_ROWS = 3, BEG_FRAMES = 15, BEG_FPS = 10;

// Opens a web address in the browser. Only an https:// address (https_url) is handed to Windows to open: a link an
// upload server sent, or one kept from it, never opens a file or starts a program.
static void open_url(const char *url)
{
    if (!https_url(url)) {
        log_line("not opened: not an https:// address");
        return;
    }
    wchar_t w[512];
    utf8_to_wide(url, w, COUNT(w));
    shell_open(w);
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

// An answer card's back, a to b: the picked one raised and edged in the accent, the others flat, lighter under the
// mouse (`hot`)
static void setup_choice_back(ImDrawList *dl, ImVec2 a, ImVec2 b, bool chosen, bool hot)
{
    f32 rr = dp(12);
    dl->AddRectFilled(a, b, col32(chosen ? COL_PANEL2 : hot ? COL_HOVER : COL_PANEL), rr);
    if (chosen) dl->AddRect(a, b, col32(COL_ACCENT), rr, 0, dp(1.5f));
}

// One answer to a question: a card (setup_choice_back) with a round mark, a bold title and a dim line under it. The
// picked one has the accent mark; the other is dim. Both keep their size and place.
static bool setup_choice(const char *id, const char *title, const char *sub, bool chosen, f32 w, f32 h)
{
    ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + w, a.y + h);
    bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    if (clicked) dev_click("choice", title);
    bool hot = ImGui::IsItemHovered() && !chosen;
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 r = dp(9);
    setup_choice_back(dl, a, b, chosen, hot);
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

static const f32 SETUP_CAP_H = 60; // the key cap the title font fits; a shorter one is that one scaled down whole
static const f32 SETUP_CLIP_CAP_H = 44; // the clip key's caps on Welcome

// A key cap h tall at p: a raised top over a darker lip along its bottom edge, the key's name in the title font;
// `ring`, when set, lightens the top and edges it in that colour. Shorter than SETUP_CAP_H, all of it is scaled down
// alike. Returns its width; with no dl, only that.
static f32 setup_keycap(ImDrawList *dl, ImVec2 p, f32 h, const char *name, u32 ring = 0)
{
    f32 s = h / dp(SETUP_CAP_H), fs = g_font_title->FontSize * s;
    f32 tw = text_w(g_font_title, name) * s, w = fmaxf(h, tw + dp(36) * s), lip = dp(4) * s, r = dp(10) * s;
    if (!dl) return w;
    ImVec2 q(p.x + w, p.y + h);
    dl->AddRectFilled(p, q, col32(0x050505), r);
    dl->AddRectFilled(p, ImVec2(q.x, q.y - lip), col32(ring ? 0x424242 : COL_OFF), r);
    dl->AddRect(p, ImVec2(q.x, q.y - lip), col32(ring ? ring : 0x4a4a4a), r, 0, dp(ring ? 1.5f : 1));
    dl->AddText(g_font_title, fs, ImVec2(floorf(p.x + (w - tw) / 2), floorf(p.y + (h - lip - fs) / 2)), col32(COL_TEXT),
                name);
    return w;
}

// The setup's pages, in order. Back (none on the first) and Next (Done on the last) sit in the same place on every
// page.
enum SetupPage { SETUP_WELCOME, SETUP_FOLDER, SETUP_DETECTION, SETUP_DEVELOPMENT, SETUP_SHARING, SETUP_PAGES };

static i32 g_setup_page;
static bool g_setup_key_listen; // Welcome's clip key is waiting for new keys
static bool g_setup_key_ask;        // show setup-key: Welcome starts waiting for keys when it is drawn
static bool g_setup_key_hover_show; // show setup-key-hover: Welcome's keys look as they do under the mouse
static bool g_setup_tip_show;       // show setup-key-tip: the example tooltip shows under its card

// Welcome's clip key stops waiting for keys; keys still being pressed are let go.
static void setup_key_listen_end()
{
    if (g_setup_key_listen && g_app.options.capture_slot) capture_end(true);
    g_setup_key_listen = false;
    g_setup_key_hover_show = false;
}

// Whether what waits for a hotkey's new keys is on show: Welcome's clip key, or Options with its hotkeys.
static bool capture_on_show()
{
    const Ui &ui = g_app.ui;
    if (!ui.shown || IsIconic(ui.hwnd)) return false;
    if (ui.setup_open) return g_setup_key_listen && g_setup_page == SETUP_WELCOME;
    return ui.screen == SCREEN_OPTIONS && (g_app.options.tab == OPT_HOTKEYS || g_app.options.find[0]);
}

// Every hotkey is off while one's new keys are waited for (capture_start), so the wait ends as Esc ends it once
// nobody can see it: the window closed (`closed`, at once), hidden or minimised, or another page shown. Main thread,
// once a second, as a window not on show draws nothing. Without the focus alone it goes on (capture_focus).
static void capture_watch(bool closed)
{
    if (!g_app.options.capture_slot || (!closed && capture_on_show())) return;
    log_line("options: the wait for a hotkey's keys ended: %s", closed ? "the window was closed" : "it isn't on show");
    capture_end(true);
    g_setup_key_listen = false;
    g_setup_key_hover_show = false;
}

static bool update_may_check(const Config &c); // update.cpp

// What goes online by itself starts: game lookups, the game list and art, and the update check, each if its switch is
// on. Nothing does until the first-run setup is finished or skipped. At start, and as a first setup ends.
static void online_begin()
{
    gamedb_go_online();
    if (update_may_check(g_app.config)) update_start();
}

// Whether "Help development?" is shown by itself at this start: the settings come from a version that didn't ask, and
// there is something to ask about (a service to send to, and no Look up games online switched off, which holds
// every report back). The window isn't opened for it, and recording goes on.
static bool development_due(const Config &c, bool service)
{
    return c.setup_done && !c.development_asked && c.game_lookup && service;
}

// In a test copy only with REKODR_TEST_ASK=1, as its settings are made without the answer
static void development_start()
{
    char v[8] = "";
    if (is_test_copy() && (!GetEnvironmentVariableA("REKODR_TEST_ASK", v, sizeof v) || v[0] != '1')) return;
    g_app.ui.development_open = development_due(g_app.config, g_gamedb.service[0] != 0);
    if (g_app.ui.development_open) log_line("setup: asks about usage stats and crash reports; none are sent until then");
}

// The page goes for good, by Done or with the window closed (`how`). What wasn't answered stays off.
static void development_end(const char *how)
{
    if (!g_app.ui.development_open) return;
    Config &c = g_app.config;
    g_app.ui.development_open = false;
    c.development_asked = true;
    options_apply(0);
    log_line("setup: Help development %s: usage stats %s, crash reports %s", how, c.send_stats ? "on" : "off",
             c.send_crashes ? "on" : "off");
}

static void setup_finish(const char *how)
{
    Config &c = g_app.config;
    bool first = !c.setup_done;
    setup_key_listen_end();
    c.setup_done = c.development_asked = true;
    c.setup_page = 0;
    g_app.ui.setup_open = g_app.ui.development_open = false;
    g_setup_page = SETUP_WELCOME;
    options_apply(0);
    if (first) {
        online_begin();
        Event e = {}; // the apps are named and art is looked for again, now that the service can be asked
        e.kind = EV_GAMEDB;
        e.a = GAMEDB_ONLINE;
        event_post(e);
    }
    recording_begin();
    tray_update(g_app.msg_hwnd, false); // it said to finish the setup
    log_line("setup %s: online names (Discord's list) %s, game detection %s, own key %s, usage stats %s, "
             "crash reports %s, share raw file %s, tooltips %s, cloudflare %s",
             how, c.game_lookup ? "on" : "off", c.art_service.s[0] ? c.art_service.s : "off",
             c.sgdb_key[0] ? "set" : "none", c.send_stats ? "on" : "off", c.send_crashes ? "on" : "off",
             c.raw_share ? "on" : "off", c.tooltips ? "on" : "off", r2_set_up() ? "set up" : "none");
}

// The clip key: the first hotkey that saves, by its place in c.hotkeys; -1 with none.
static i32 setup_clip_key(const Config &c)
{
    for (i32 i = 0; i < c.hotkey_count; i++)
        if (!strncmp(c.hotkeys[i].action.s, "save", 4)) return i;
    return -1;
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

// A card with a bold name, a dim line under it when `sub` is given, and a switch at its right end. Returns true when
// the switch is turned.
static bool setup_toggle_row(ImDrawList *dl, f32 x0, f32 x1, f32 y, const char *name, const char *id, bool *v,
                             const char *sub = 0)
{
    f32 rh = dp(64), tw = kit_px(36), tx = x1 - tw - dp(40);
    dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y + rh), col32(COL_PANEL), dp(12));
    f32 bh = g_font_bold->FontSize, sh = sub ? dp(4) + g_font_small->FontSize : 0, ty = floorf(y + (rh - bh - sh) / 2);
    opt_text_at(dl, g_font_bold, ImVec2(x0 + dp(20), ty), COL_TEXT, name, tx);
    if (sub) opt_text_at(dl, g_font_small, ImVec2(x0 + dp(20), ty + bh + dp(4)), COL_DIM, sub, tx);
    ImGui::SetCursorScreenPos(ImVec2(x1 - dp(20) - tw, floorf(y + (rh - ImGui::GetFrameHeight()) / 2)));
    return kit_toggle(id, v);
}

// Keys ("Alt+F7") as key caps h tall from p, with a + between them; a + with nothing before it is the + key itself.
// `hot` draws them under the mouse, edged in `ring`; shorter than SETUP_CAP_H, the +s and gaps shrink with them.
// Returns the x after the last cap; with no dl, only that.
static f32 setup_keycaps(ImDrawList *dl, ImVec2 p, f32 h, const char *keys, bool hot = false, u32 ring = 0)
{
    if (!keys[0]) return p.x;
    f32 s = h / dp(SETUP_CAP_H), fs = g_font_big->FontSize * s, gap = dp(10) * s;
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
                f32 py = floorf(p.y + (h - dp(4) * s - fs) / 2);
                if (dl) dl->AddText(g_font_big, fs, ImVec2(floorf(x), py), col32(COL_DIM), "+");
                x += text_w(g_font_big, "+") * s + gap;
            }
            x += setup_keycap(dl, ImVec2(x, p.y), h, part, hot ? ring : 0) + gap;
            first = false;
        }
        n = 0;
        if (end) break;
    }
    return x - gap;
}

// The clip key on a card: its keys as big key caps, then "Saves the last", the length's number and its unit. Nothing
// leaves the card: when all of it doesn't fit on one row, the length goes on its own row under the caps, and caps too
// wide for the card on their own are drawn smaller. Returns the card's height. The caps
// are one button: under the mouse they are edged in the accent with a pencil after them, and a click (or Enter or
// Space) turns them into a box with a pulsing edge that waits for new keys right there; Esc keeps the old ones. With no key that saves,
// the box adds one. The number and the unit change the length in place.
static f32 setup_clip_key_card(ImDrawList *dl, f32 x0, f32 x1, f32 y)
{
    Config &c = g_app.config;
    OptionsUi &o = g_app.options;
    capture_keys();
    i32 hk = setup_clip_key(c);
    bool capturing = g_setup_key_listen && o.capture_slot && (hk < 0 || o.capture_slot == hk + 1);
    if (g_setup_key_listen && !capturing) g_setup_key_listen = false;
    if (g_setup_key_ask) {
        g_setup_key_ask = false;
        if (hk >= 0 && !o.capture_slot) capture_start(hk, false), g_setup_key_listen = capturing = true;
    }
    f32 pad = dp(24), fh = ImGui::GetFrameHeight(), kh = dp(SETUP_CLIP_CAP_H), room = x1 - x0 - 2 * pad;

    // The caps, with room kept right of them for the pencil; the room is as wide as the waiting box too, so nothing
    // beside it moves while it waits
    const char *keys = hk >= 0 ? c.hotkeys[hk].keys.s : "", *say = capturing ? "Press your new keys..." : "Set a key";
    f32 kx = x0 + pad, pen = dp(30);
    f32 cw = setup_keycaps(0, ImVec2(0, 0), kh, keys);
    if (cw + pen > room) { // caps scale whole, so their width goes with their height
        kh = floorf(kh * (room - pen) / cw);
        cw = setup_keycaps(0, ImVec2(0, 0), kh, keys);
    }
    f32 kw = fmaxf(cw + pen, text_w(g_font_big, "Press your new keys...") + dp(48));
    // Saves the last [30] [seconds]: beside the caps when it fits, else on a row of its own under them
    static const char words[] = "Saves the last";
    f32 nw = dp(84), uw = dp(116), lw = text_w(g_font_big, words) + dp(16) + nw + dp(8) + uw;
    bool one_row = hk < 0 || kw + dp(32) + lw <= room;
    f32 h = one_row ? dp(100) : pad + kh + dp(16) + fh + pad;
    f32 ky = one_row ? floorf(y + (h - kh) / 2) : y + pad;
    dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y + h), col32(COL_PANEL), dp(12));
    ImGui::SetCursorScreenPos(ImVec2(kx, ky));
    bool click = ImGui::InvisibleButton("##setupkeys", ImVec2(kw, kh));
    bool hot = ImGui::IsItemHovered() || g_setup_key_hover_show;
    bool focused = ImGui::IsItemFocused() && GImGui->NavCursorVisible;
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    u32 ring = rgb_mix(COL_ACCENT, 0xffffff, 0.17f);
    if (capturing || !keys[0]) {
        // A box where the caps are: its edge pulses in the accent while it waits for keys
        f32 r = dp(10), pulse = capturing ? 0.5f + 0.5f * sinf((f32)ImGui::GetTime() * 4) : 0;
        ImVec2 p(kx, ky), q(kx + kw, ky + kh - dp(4));
        dl->AddRectFilled(p, q, col32(capturing ? COL_ACCENT_SOFT : hot ? COL_HOVER : COL_PANEL2), r);
        dl->AddRect(p, q, col32(capturing || hot ? ring : COL_OFF, capturing ? 0.55f + 0.45f * pulse : 1), r, 0,
                    dp(1.5f));
        opt_text_at(dl, g_font_big, ImVec2(floorf(kx + (kw - text_w(g_font_big, say)) / 2),
                                           floorf(ky + (kh - dp(4) - g_font_big->FontSize) / 2)),
                    capturing ? COL_TEXT : COL_DIM, say, q.x);
        if (capturing) ui_wake();
    } else {
        setup_keycaps(dl, ImVec2(kx, ky), kh, keys, hot, ring);
        if (hot || focused) {
            f32 is = dp(16);
            ImVec2 sz = g_font_icon->CalcTextSizeA(is, FLT_MAX, 0, ICON_EDIT);
            dl->AddText(g_font_icon, is, ImVec2(floorf(kx + cw + dp(12)), floorf(ky + (kh - dp(4) - sz.y) / 2)),
                        col32(ring), ICON_EDIT);
        }
    }
    // The keyboard's focus ring round the whole room; Enter or Space presses it like a click
    if (focused)
        dl->AddRect(ImVec2(kx - dp(5), ky - dp(5)), ImVec2(kx + kw + dp(5), ky + kh + dp(1)), col32(COL_TEXT), dp(14),
                    0, dp(2));
    if (click) {
        g_setup_key_hover_show = false;
        dev_click("setup", capturing ? "clip key stop" : "clip key change");
        if (capturing) {
            setup_key_listen_end();
        } else if (hk >= 0) {
            capture_start(hk, false);
            g_setup_key_listen = true;
        } else if (c.hotkey_count < COUNT(c.hotkeys)) {
            Hotkey *k = &c.hotkeys[c.hotkey_count++];
            *k = {};
            str_set(k->action.s, "save 30s");
            capture_start(c.hotkey_count - 1, true);
            g_setup_key_listen = true;
        }
    }

    if (hk < 0) return h;
    Hotkey *k = &c.hotkeys[hk];
    f64 amount;
    i32 unit;
    save_length(k->action.s, &amount, &unit);
    f32 lx = one_row ? kx + kw + dp(32) : kx, cy = one_row ? floorf(y + (h - fh) / 2) : ky + kh + dp(16);
    opt_text_at(dl, g_font_big, ImVec2(lx, floorf(cy + (fh - g_font_big->FontSize) / 2)), COL_TEXT, words, x1 - pad);
    lx += text_w(g_font_big, words) + dp(16);
    ImGui::SetCursorScreenPos(ImVec2(lx, cy));
    bool changed = opt_number("##setupamount", &amount, 0.1, 100000, nw);
    ImGui::SetCursorScreenPos(ImVec2(lx + nw + dp(8), cy));
    static const char *const units[] = {"seconds", "minutes", "hours"};
    changed |= opt_combo("##setupunit", units, 0, COUNT(units), &unit, uw);
    if (changed) {
        set_save_action(&k->action, amount, unit);
        log_line("setup: hotkey %s does %s", k->keys.s, k->action.s);
        options_apply(APPLY_HOTKEYS);
    }
    return h;
}

// Welcome's line under its name: when recording starts, on a first setup; what it is for, on one run again.
static const char *setup_welcome_line(bool done)
{
    return done ? APP_NAME " keeps recording, so you can clip something after it happens."
                : "Recording starts when you finish this setup.";
}

// Welcome: its step, its line (setup_welcome_line), the clip key, and under PREFERENCES tooltips and starting with
// Windows side by side.
static void setup_page_welcome(ImDrawList *dl, f32 x0, f32 x1, f32 y)
{
    Config &c = g_app.config;
    setup_text_tracked(dl, g_font_hero, ImVec2(x0, y), COL_TEXT, "Welcome to " APP_NAME, -dp(0.6f));
    y += g_font_hero->FontSize + dp(8);
    opt_text_at(dl, g_font, ImVec2(x0, y), COL_DIM, setup_welcome_line(c.setup_done), x1);
    y += g_font->FontSize + dp(24);
    y += setup_clip_key_card(dl, x0, x1, y) + dp(32);

    setup_text_tracked(dl, g_font_small, ImVec2(x0, y), COL_DIM, "PREFERENCES", dp(1));
    y += g_font_small->FontSize + dp(12);
    f32 gap = dp(12), half = floorf((x1 - x0 - gap) / 2);
    bool tips = c.tooltips;
    if (setup_toggle_row(dl, x0, x0 + half, y, "Show tooltips", "##setuptips", &tips)) {
        c.tooltips = tips;
        log_line("setup: tooltips %s", c.tooltips ? "on" : "off");
        options_apply(0);
    }
    // Resting on the card shows what a tooltip is, switched on or not
    static const char tip[] = "This is a tooltip. They explain things when you hover.";
    if (ImGui::IsMouseClicked(0)) g_setup_tip_show = false;
    if (g_setup_tip_show) {
        ImGui::SetNextWindowPos(ImVec2(x0 + dp(20), y + dp(64) + dp(8)));
        kit_tip_show(tip, 0);
    } else {
        kit_tip_rect(ImVec2(x0, y), ImVec2(x0 + half, y + dp(64)), tip, true);
    }

    // Start with Windows: the Run value, read when the page comes into view and after the switch is turned
    static bool on;
    static i32 read_frame;
    i32 frame = ImGui::GetFrameCount();
    if (!read_frame || frame - read_frame > 1) on = startup_on();
    read_frame = frame;
    if (setup_toggle_row(dl, x1 - half, x1, y, "Start with Windows", "##setupstartup", &on)) {
        startup_set(on);
        log_line("setup: start with Windows %s", on ? "on" : "off");
    }
}

// A drive clips can go on
struct SetupDrive {
    wchar_t letter;
    char name[48];  // its label, else Windows' name for its kind ("Local Disk")
    u64 total, free;
    DriveKind kind; // drive_kind
    bool windows;   // Windows is on it
};
static const i32 SETUP_DRIVES = 26;
static const i32 SETUP_DRIVE_COLS = 4, SETUP_DRIVE_ROWS = 2; // the cards in a row, and the rows shown before the grid scrolls
static const u64 SETUP_LOW_BYTES = 20000000000ull;           // less free than this is drawn as a warning

// The folder for clips on a drive: the default folder on the default's own drive, <drive>:\Rekodr on any other.
static Path setup_folder_on(const Path &def, wchar_t letter)
{
    if (def.s[0] && def.s[1] == L':' && towupper(def.s[0]) == towupper(letter)) return def;
    Path p = {};
    swprintf(p.s, MAX_PATH, L"%c:\\" APP_NAME, towupper(letter));
    return p;
}

// The folder a drive's card picks: `had`, the folder that was picked on that drive before, when it has a library; else
// the drive's root when that is one; else setup_folder_on's.
static Path setup_card_folder(const Path &def, const Path &had, wchar_t letter)
{
    if (had.s[0] && had.s[1] == L':' && towupper(had.s[0]) == towupper(letter) && save_folder_has_library(had)) return had;
    Path p = setup_folder_on(def, letter), root = {};
    if (!_wcsicmp(p.s, def.s) || save_folder_has_library(p)) return p;
    swprintf(root.s, MAX_PATH, L"%c:\\", towupper(letter));
    return save_folder_has_library(root) ? root : p;
}

// Where the buffer goes when the save folder moves from `from` to `to`: a "buffer" folder in `to` beside Clips and
// Sessions, on any drive, or the fallback folder (def) when to is on no drive letter. A buffer the player put
// somewhere else in Options (neither def nor the one for `from`) stays where it is.
static Path setup_buffer_for(const Path &from, const Path &to, const Path &buffer, const Path &def)
{
    auto own = [&](const Path &save) { return save.s[1] != L':' ? def : path_join(save, L"buffer"); };
    if (_wcsicmp(buffer.s, def.s) && _wcsicmp(buffer.s, own(from).s)) return buffer;
    return own(to);
}

// The save folder has changed from `from`: the buffer goes along (setup_buffer_for), footage and all, also when it is
// on its way to a folder picked before
static void setup_buffer_go(const Path &from)
{
    Config &c = g_app.config;
    Path def = config_default_buffer_dir(g_app.paths), heading = bm_heading();
    Path buffer = setup_buffer_for(from, c.save_dir, heading, def);
    if (!_wcsicmp(buffer.s, heading.s) && !c.buffer_want.s[0]) return;
    if (_wcsicmp(buffer.s, def.s)) SHCreateDirectoryExW(0, buffer.s, 0);
    char path[MAX_PATH * 3];
    wide_to_utf8(buffer.s, path, sizeof path);
    log_line("setup: buffer folder %s", path);
    bm_go(buffer); // the footage moves there, as from Options
}

// The drives' grid: SETUP_DRIVE_COLS in a row at most (two at least, so one drive isn't page-wide), as many rows as
// they need.
static void setup_drive_grid(i32 n, i32 *cols, i32 *rows)
{
    *cols = n < 2 ? 2 : n > SETUP_DRIVE_COLS ? SETUP_DRIVE_COLS : n;
    *rows = (n + *cols - 1) / *cols;
}

// The PC's drives (fixed, removable with something in them, and network), read on a worker: a drive's size and kind
// can take a while to come, a network drive's seconds. The local ones are published first. A test copy can be given
// a made-up list instead (show setup-folder-drives-<n>).
static struct {
    SRWLOCK lock;
    SetupDrive drives[SETUP_DRIVES];
    i32 count;
    bool read;             // read at least once
    volatile LONG busy, again;
    i32 fake;              // made-up drives, 0 for the PC's own
} g_setup_drives;

static void setup_drives_publish(const SetupDrive *d, i32 n)
{
    AcquireSRWLockExclusive(&g_setup_drives.lock);
    memcpy(g_setup_drives.drives, d, n * sizeof *d);
    g_setup_drives.count = n;
    g_setup_drives.read = true;
    ReleaseSRWLockExclusive(&g_setup_drives.lock);
    ui_wake();
}

// One drive's size, name and kind into d; false if it has no space to read (an empty card reader, a lost share).
static bool setup_drive_read(wchar_t letter, wchar_t windows, SetupDrive *d)
{
    wchar_t root[] = {letter, L':', L'\\', 0}, label[64] = L"";
    UINT type = GetDriveTypeW(root);
    ULARGE_INTEGER avail, total;
    if (!GetDiskFreeSpaceExW(root, &avail, &total, 0) || !total.QuadPart) return false;
    *d = {};
    d->letter = letter;
    d->total = total.QuadPart;
    d->free = avail.QuadPart;
    d->windows = letter == windows;
    d->kind = drive_kind(letter);
    GetVolumeInformationW(root, label, COUNT(label), 0, 0, 0, 0, 0);
    wide_to_utf8(label, d->name, sizeof d->name);
    if (!d->name[0])
        str_set(d->name, type == DRIVE_REMOTE ? "Network Drive" : d->kind == DRIVE_KIND_REMOVABLE ? "USB Drive" : "Local Disk");
    return true;
}

static DWORD WINAPI setup_drives_thread(void *)
{
    do {
        InterlockedExchange(&g_setup_drives.again, 0);
        wchar_t win[MAX_PATH] = L"";
        GetWindowsDirectoryW(win, MAX_PATH);
        SetupDrive d[SETUP_DRIVES];
        i32 n = 0;
        DWORD mask = GetLogicalDrives();
        for (i32 pass = 0; pass < 2; pass++) { // the PC's own drives, then the network's
            for (i32 i = 0; i < 26; i++) {
                if (!(mask & (1u << i))) continue;
                wchar_t root[] = {(wchar_t)(L'A' + i), L':', L'\\', 0};
                UINT type = GetDriveTypeW(root);
                bool want = pass == 0 ? type == DRIVE_FIXED || type == DRIVE_REMOVABLE : type == DRIVE_REMOTE;
                if (want && setup_drive_read(root[0], (wchar_t)towupper(win[0]), &d[n])) n++;
            }
            if (pass == 0 || n) {
                // in letter order
                for (i32 a = 1; a < n; a++)
                    for (i32 b = a; b > 0 && d[b].letter < d[b - 1].letter; b--) {
                        SetupDrive t = d[b];
                        d[b] = d[b - 1];
                        d[b - 1] = t;
                    }
                if (!g_setup_drives.fake) setup_drives_publish(d, n);
            }
        }
    } while (g_setup_drives.again);
    InterlockedExchange(&g_setup_drives.busy, 0);
    return 0;
}

// Reads the drives again, on the worker (once more after the one running, if one is).
static void setup_drives_refresh()
{
    InterlockedExchange(&g_setup_drives.again, 1);
    if (InterlockedCompareExchange(&g_setup_drives.busy, 1, 0)) return;
    HANDLE t = CreateThread(0, 0, setup_drives_thread, 0, 0, 0);
    if (t) CloseHandle(t);
    else InterlockedExchange(&g_setup_drives.busy, 0);
}

// A test copy's n made-up drives, of every kind, for screenshots of a long list.
static void setup_drives_fake(i32 n)
{
    static const DriveKind kinds[] = {DRIVE_KIND_NVME, DRIVE_KIND_HDD, DRIVE_KIND_SATA_SSD, DRIVE_KIND_REMOVABLE,
                                      DRIVE_KIND_NETWORK, DRIVE_KIND_UNKNOWN, DRIVE_KIND_SSD};
    static const char *const names[] = {"", "Hard Drive", "Games", "USB Drive", "Network Drive", "Old Disk", "Work Drive"};
    SetupDrive d[SETUP_DRIVES];
    n = n < 0 ? 0 : n > SETUP_DRIVES - 2 ? SETUP_DRIVES - 2 : n;
    for (i32 i = 0; i < n; i++) {
        d[i] = {};
        d[i].letter = (wchar_t)(L'C' + i);
        d[i].kind = kinds[i % COUNT(kinds)];
        d[i].windows = i == 0;
        str_set(d[i].name, i == 0 ? "Local Disk" : names[i % COUNT(names)]);
        d[i].total = (u64)(500 + 250 * (i % 5)) * 1000000000ull;
        d[i].free = d[i].total / (u64)(2 + i % 4);
    }
    g_setup_drives.fake = n;
    setup_drives_publish(d, n);
}

// What a drive kind is called on its card, and its icon (Segoe Fluent: HardDrive, USB, Network)
static const char *setup_drive_kind_word(DriveKind k)
{
    switch (k) {
    case DRIVE_KIND_NVME: return "NVMe SSD";
    case DRIVE_KIND_SATA_SSD: return "SATA SSD";
    case DRIVE_KIND_SSD: return "SSD";
    case DRIVE_KIND_HDD: return "Hard drive";
    case DRIVE_KIND_REMOVABLE: return "Removable";
    case DRIVE_KIND_NETWORK: return "Network";
    default: return "Unknown";
    }
}
static const char *setup_drive_kind_icon(DriveKind k)
{
    return k == DRIVE_KIND_REMOVABLE ? "\xEE\xA2\x8E" : k == DRIVE_KIND_NETWORK ? ICON_SERVER : "\xEE\xB6\xA2"; // E88E, EDA2
}

// One drive: its letter and name; its kind; a bar of how full it is; its free space; and under that, on the drive
// Windows is on, Windows drive. The one the save folder is on is raised and edged in the accent, as a picked answer is; all keep
// their size and place.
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
    y += g_font_big->FontSize + dp(8);
    {
        f32 sh = g_font_small->FontSize, isz = sh + dp(1);
        dl->AddText(g_font_icon, isz, ImVec2(x0, floorf(y)), col32(COL_FAINT), setup_drive_kind_icon(d.kind));
        opt_text_at(dl, g_font_small, ImVec2(x0 + isz + dp(6), y), COL_DIM, setup_drive_kind_word(d.kind), x1);
        y += sh + dp(10);
    }
    f32 bar_h = dp(6), used = d.total ? (f32)((f64)(d.total - d.free) / (f64)d.total) : 0;
    bool low = d.free < SETUP_LOW_BYTES;
    dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y + bar_h), col32(COL_OFF), bar_h / 2);
    f32 ux = fmaxf(x0 + bar_h, floorf(x0 + (x1 - x0) * fminf(1, used)));
    dl->AddRectFilled(ImVec2(x0, y), ImVec2(ux, y + bar_h), col32(low ? COL_WARN : chosen ? COL_ACCENT : COL_DIM), bar_h / 2);
    y += bar_h + dp(10);
    bytes_text((i64)d.free, free_text, sizeof free_text);
    snprintf(line, sizeof line, "%s free", free_text);
    opt_text_at(dl, g_font_bold, ImVec2(x0, y), low ? COL_WARN : chosen || hot ? COL_TEXT : COL_DIM, line, x1);
    y += g_font_bold->FontSize + dp(6);
    if (d.windows) opt_text_at(dl, g_font_small, ImVec2(x0, y), COL_FAINT, "Windows drive", x1);
    return clicked;
}

// The save folder: the PC's drives side by side with their free space, and under them the folder in a box to type
// in and a button for any other one. A drive's card puts the folder on it (setup_card_folder); a typed or picked
// folder gets a Rekodr folder in it unless it has a library (save_folder_in). The folder is made at once if it isn't
// there.
static void setup_page_folder(ImDrawList *dl, f32 x0, f32 x1, f32 y)
{
    Config &c = g_app.config;
    y = setup_page_head(dl, x0, x1, y, "Where should footage go?", 0);
    // The drives, read again (on a worker) when the page comes into view and after the folder changes. They sit in
    // a grid of SETUP_DRIVE_COLS; past SETUP_DRIVE_ROWS rows it scrolls in its box, which keeps its height.
    static i32 read_frame;
    i32 frame = ImGui::GetFrameCount();
    if (!read_frame || frame - read_frame > 1) {
        if (!g_setup_drives.fake) setup_drives_refresh();
    }
    read_frame = frame;
    static SetupDrive drives[SETUP_DRIVES];
    AcquireSRWLockShared(&g_setup_drives.lock);
    i32 drive_count = g_setup_drives.count;
    memcpy(drives, g_setup_drives.drives, drive_count * sizeof *drives);
    ReleaseSRWLockShared(&g_setup_drives.lock);

    bool changed = false;
    Path from = c.save_dir;
    static Path had[26]; // by drive letter: the folder last moved away from
    wchar_t on = c.save_dir.s[1] == L':' ? (wchar_t)towupper(c.save_dir.s[0]) : 0;
    f32 gap = dp(12), card_h = dp(136);
    i32 cols, rows;
    setup_drive_grid(drive_count, &cols, &rows);
    bool scrolls = rows > SETUP_DRIVE_ROWS;
    f32 box_h = (scrolls ? SETUP_DRIVE_ROWS : rows) * (card_h + gap) - gap;
    f32 bar_w = scrolls ? ImGui::GetStyle().ScrollbarSize + dp(6) : 0;
    f32 cw = floorf((x1 - x0 - bar_w - gap * (cols - 1)) / cols);
    if (drive_count) {
        ImGui::SetCursorScreenPos(ImVec2(x0, y));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##drives", ImVec2(x1 - x0, box_h), 0, scrolls ? 0 : ImGuiWindowFlags_NoScrollbar);
        ImGui::PopStyleVar();
        ImVec2 top = ImGui::GetCursorScreenPos();
        for (i32 i = 0; i < drive_count; i++) {
            ImGui::SetCursorScreenPos(ImVec2(top.x + (i % cols) * (cw + gap), top.y + (i / cols) * (card_h + gap)));
            ImGui::PushID(i);
            if (setup_drive_card(drives[i], drives[i].letter == on, cw, card_h) && drives[i].letter != on) {
                wchar_t d = (wchar_t)towupper(drives[i].letter);
                c.save_dir = setup_card_folder(config_default_save_dir(), d >= L'A' && d <= L'Z' ? had[d - L'A'] : Path{}, d);
                changed = true;
            }
            ImGui::PopID();
        }
        ImGui::EndChild();
        y += box_h + dp(16);
    }

    // The folder, typed in place, and the picker
    f32 fh = ImGui::GetFrameHeight();
    char path[MAX_PATH * 3], text[MAX_PATH * 3];
    wide_to_utf8(c.save_dir.s, path, sizeof path);
    // Not being typed in, a long path is cut in the middle so the folder's own name shows; a click puts the whole
    // path in the box to type in
    static bool typing;
    static i32 typing_frames;
    f32 bw = x1 - x0 - fh - dp(8);
    ImGui::SetCursorScreenPos(ImVec2(x0, y));
    if (!typing) {
        if (ImGui::InvisibleButton("##setupsaveshow", ImVec2(bw, fh))) {
            typing = true;
            typing_frames = 0;
        }
        uit_item("Setup folder box");
        bool hot = ImGui::IsItemHovered();
        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
        ImGuiStyle &st = ImGui::GetStyle();
        dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + bw, y + fh),
                          ImGui::GetColorU32(hot ? ImGuiCol_FrameBgHovered : ImGuiCol_FrameBg), st.FrameRounding);
        opt_text_mid(dl, g_font, ImVec2(x0 + st.FramePadding.x, floorf(y + (fh - g_font->FontSize) / 2)), COL_TEXT, path,
                     x0 + bw - st.FramePadding.x);
    } else {
        if (typing_frames++ == 0) ImGui::SetKeyboardFocusHere();
        if (opt_text("##setupsave", path, bw, 0, 0, text, sizeof text) && trim(text)[0]) {
            Path typed = {};
            utf8_to_wide(trim(text), typed.s, MAX_PATH);
            typed = save_folder_in(typed);
            if (wcscmp(typed.s, c.save_dir.s)) {
                c.save_dir = typed;
                changed = true;
            }
        }
        if (typing_frames > 2 && !ImGui::IsItemActive()) typing = false;
    }
    ImGui::SetCursorScreenPos(ImVec2(x1 - fh, y));
    Path picked = {};
    kit_next_tip("Choose a folder");
    if (kit_icon_button(ICON_FOLDER, "##setupfolder", KIT_SECONDARY) && pick_folder(c.save_dir, &picked) &&
        (picked = save_folder_in(picked), wcscmp(picked.s, c.save_dir.s))) {
        c.save_dir = picked;
        changed = true;
    }
    if (changed) {
        if (on >= L'A' && on <= L'Z') had[on - L'A'] = from;
        SHCreateDirectoryExW(0, c.save_dir.s, 0);
        wide_to_utf8(c.save_dir.s, path, sizeof path);
        log_line("setup: save folder %s", path);
        setup_buffer_go(from);
        options_apply(APPLY_RECORDER | APPLY_AUDIO);
        read_frame = 0; // read the free space again
    }
}

// What the service changes: the same clip with the game's icon and name, and without, where the game isn't known
// and the clip has only the exe's name; while No is picked, what the player does by hand under it.
static const char SETUP_EXAMPLE_GAME[] = "Counter-Strike 2", SETUP_EXAMPLE_EXE[] = "cs2.exe";

// The play button over a video, as Discord draws it: a dark see-through disc on the picture t0-t1's middle, sized
// to the picture, and a solid white triangle with slightly rounded corners.
static void play_badge(ImDrawList *dl, ImVec2 t0, ImVec2 t1)
{
    ImVec2 c((t0.x + t1.x) / 2, (t0.y + t1.y) / 2);
    f32 d = fminf(fmaxf((t1.x - t0.x) * 0.16f, dp(36)), dp(56));
    dl->AddCircleFilled(c, d / 2, IM_COL32(0, 0, 0, 153), 48);
    f32 h = d * 0.42f, w = h * 0.9f, cx = c.x + w * 0.1f, rr = h * 0.09f;
    ImVec2 p[3] = {ImVec2(cx - w / 2, c.y - h / 2), ImVec2(cx + w / 2, c.y), ImVec2(cx - w / 2, c.y + h / 2)};
    for (i32 i = 0; i < 3; i++) {
        // Each corner cut rr along both its edges and joined by a curve through the corner
        ImVec2 b = p[i], u = p[(i + 2) % 3], v = p[(i + 1) % 3];
        f32 lu = sqrtf((u.x - b.x) * (u.x - b.x) + (u.y - b.y) * (u.y - b.y));
        f32 lv = sqrtf((v.x - b.x) * (v.x - b.x) + (v.y - b.y) * (v.y - b.y));
        dl->PathLineTo(ImVec2(b.x + (u.x - b.x) * rr / lu, b.y + (u.y - b.y) * rr / lu));
        dl->PathBezierQuadraticCurveTo(b, ImVec2(b.x + (v.x - b.x) * rr / lv, b.y + (v.y - b.y) * rr / lv), 6);
    }
    dl->PathFillConvex(IM_COL32_WHITE);
}

// Rekodr's logo and its name at a, the name in `col`: the line a shared clip ends with.
static void setup_rekodr_line(ImDrawList *dl, ImVec2 a, u32 col, f32 max_x)
{
    f32 lg = g_font_small->FontSize;
    dl->AddText(g_font_icon, lg, a, col32(COL_TEXT), ICON_MARK_REKODR);
    opt_text_at(dl, g_font_small, ImVec2(a.x + lg + dp(5), a.y), col, APP_NAME, max_x);
}

// One example clip, w wide at a: its picture, and under it the game's icon and name, or with no game known a plain
// glyph and the exe's name. On a first start nothing is fetched yet, so the game has its initials for an icon. The
// picture is a frame built into the exe (assets/images/setup-example.jpg). Returns its height.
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
    play_badge(dl, t0, t1);
    f32 y = t1.y + dp(10);
    if (known) game_icon_tile(dl, SETUP_EXAMPLE_GAME, ImVec2(t0.x, y), isz, kit_px(3));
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
    f32 sh = g_font_small->FontSize, gap = dp(24), ew = floorf((x1 - x0 - gap) / 2), card_h = 0;
    for (i32 i = 0; i < 2; i++) {
        f32 ex = x0 + i * (ew + gap);
        opt_text_at(dl, g_font_small, ImVec2(ex, y), COL_DIM, i == 0 ? "With our service" : "Without", ex + ew);
        card_h = setup_example_card(dl, ImVec2(ex, y + sh + dp(8)), ew, i == 0);
    }
    return y + sh + dp(8) + card_h;
}

// Game detection: whether Rekodr's service is asked about the player's games (art_service) and told the games the
// player picks (gamedb_pick). No turns it off, so nothing about a game goes to the service; games are then named from
// Discord's game list and the names the player types. With No, a line under the pictures says so. The answer cards
// are shorter than the other pages' (pair_h less 16). A line under them says what detection sends. Under it, Share raw
// file's own switch (raw_share), which uses the service whatever the answer, with a line saying what it sends.
static void setup_page_detection(ImDrawList *dl, f32 x0, f32 x1, f32 y, f32 pair_h)
{
    Config &c = g_app.config;
    pair_h -= dp(16);
    y = setup_page_head(dl, x0, x1, y, "Use our game detection?",
                        APP_NAME " detects which game is running using our API, so your clips get categorised "
                        "correctly with the game's name and icon.", true);
    ImGui::SetCursorScreenPos(ImVec2(x0, y));
    static const char *const titles[] = {"Sure", "No thanks"};
    static const char *const subs[] = {0, 0};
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
    // What detection sends; with Options' switch holding it off (the page can't turn it back on), that instead
    const char *line = c.game_lookup ? "Sends each game's exe and folder names, store id and install clues such as mods, never a path."
                                     : "Look up games online is off in Options, so this is too.";
    opt_text_at(dl, g_font_small, ImVec2(x0, y + pair_h + dp(10)), COL_DIM, line, x1);
    f32 ey = y + pair_h + dp(10) + g_font_small->FontSize + dp(16);
    if (setup_toggle_row(dl, x0, x1, ey, "Share raw file", "##setuprawshare", &c.raw_share,
                         "The clip goes PC to PC. Our service, Cloudflare and Google see your address.")) {
        log_line("setup: share raw file %s", c.raw_share ? "on" : "off");
        options_apply(0);
    }
    ey += dp(64) + dp(24);
    ey = setup_detection_example(dl, x0, x1, ey);
    if (!c.game_lookup) return;
    if (on) return;
    opt_text_at(dl, g_font_small, ImVec2(x0, ey + dp(16)), COL_DIM,
                "Uses Discord's game list and the names you type to name your games.", x1);
}

// Help development: the daily report and the settings one (the same switch as Options' Send usage stats, in plainer
// words), and under them crash reports. The begging picture shows only once the answer to the first is no.
static void setup_page_development(ImDrawList *dl, f32 x0, f32 x1, f32 y, f32 pair_h)
{
    Config &c = g_app.config;
    y = setup_page_head(dl, x0, x1, y, "Help development?",
                        "We learn how " APP_NAME " runs on PCs like yours. Once a day: the version, Windows build, "
                        "encoder, FPS and resolution, your PC's parts (CPU, graphics card, RAM, monitors), how fast "
                        "saves, shares and the Timeline are, slow-PC warnings and crashes, how many clips, saves and "
                        "shares you make, and how much it gets used in each game. We also read your settings, to make "
                        "better defaults. If Cloudflare charges you for sharing or a limit stops it, we get a report. "
                        "Never your clips, names, files or paths.", true);
    ImGui::SetCursorScreenPos(ImVec2(x0, y));
    static const char *const titles[] = {"Sure, send", "No thanks"};
    static const char *const subs[] = {0, 0};
    ImGui::BeginDisabled(!c.game_lookup);
    bool asking = c.setup_done && !c.development_asked; // neither answer is marked yet
    i32 hit = setup_pair("stats", titles, subs, asking ? -1 : c.send_stats && c.game_lookup ? 0 : 1, x1 - x0, pair_h);
    ImGui::EndDisabled();
    if (hit >= 0) {
        c.send_stats = hit == 0;
        c.development_asked = true;
        log_line("setup: usage stats %s", c.send_stats ? "on" : "off");
        options_apply(0);
    }
    y += pair_h + dp(16);
    bool crashes = c.send_crashes && c.game_lookup;
    ImGui::BeginDisabled(!c.game_lookup);
    if (setup_toggle_row(dl, x0, x1, y, "Send crash reports", "##setupcrashes", &crashes,
                         "What failed after a crash. On some PCs also a graphics report.")) {
        c.send_crashes = crashes;
        c.development_asked = true;
        log_line("setup: crash reports %s", c.send_crashes ? "on" : "off");
        options_apply(0);
    }
    ImGui::EndDisabled();
    if (asking || (c.send_stats && c.game_lookup)) return;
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

// The usual cap on one shared file (Discord's without Nitro), in MB.
static const i32 USUAL_SHARE_MB = 20;

// A line of text centred between x0 and x1.
static void setup_text_centred(ImDrawList *dl, ImFont *f, f32 x0, f32 x1, f32 y, u32 col, const char *s)
{
    f32 w = fminf(text_w(f, s), x1 - x0);
    opt_text_at(dl, f, ImVec2(floorf((x0 + x1 - w) / 2), y), col, s, x1);
}

// show setup-sharing-hover-<1|2>: the Sharing page's left or right card looks as it does under the mouse; 0 none.
static i32 g_setup_share_hover_show;

// A Sharing page card: an answer card's back (setup_choice_back), `chosen` for the one to take, and its bold title.
// Returns where its picture box starts.
static f32 setup_share_card(ImDrawList *dl, ImVec2 a, ImVec2 b, const char *title, bool chosen, bool hot)
{
    f32 pad = dp(20);
    setup_choice_back(dl, a, b, chosen, hot);
    opt_text_at(dl, g_font_bold, ImVec2(a.x + pad, a.y + pad), COL_TEXT, title, b.x - pad);
    return a.y + pad + g_font_bold->FontSize + dp(16);
}

// The left card's picture: a chat's refusal of a file over the usual limit, as chat apps draw it: a grey box with a
// close X, the title, the limit and one wide grey Okay.
static void setup_share_refused(ImDrawList *dl, ImVec2 a, ImVec2 b)
{
    f32 th = g_font_big->FontSize, mh = g_font->FontSize, bh = g_font_bold->FontSize, fh = ImGui::GetFrameHeight();
    f32 ew = fminf(b.x - a.x - dp(40), dp(300)), eh = dp(24) + th + dp(10) + mh + dp(20) + fh + dp(16);
    f32 ex0 = floorf((a.x + b.x - ew) / 2), ey0 = floorf((a.y + b.y - eh) / 2), ex1 = ex0 + ew;
    dl->AddRectFilled(ImVec2(ex0, ey0), ImVec2(ex1, ey0 + eh), IM_COL32(46, 46, 46, 255), dp(8));
    f32 xs = dp(4), xc = ex1 - dp(14), yc = ey0 + dp(14);
    dl->AddLine(ImVec2(xc - xs, yc - xs), ImVec2(xc + xs, yc + xs), col32(COL_DIM), dp(1.5f));
    dl->AddLine(ImVec2(xc - xs, yc + xs), ImVec2(xc + xs, yc - xs), col32(COL_DIM), dp(1.5f));
    f32 y = ey0 + dp(24);
    setup_text_centred(dl, g_font_big, ex0, ex1, y, COL_TEXT, "Your files are too powerful");
    y += th + dp(10);
    char max[48];
    snprintf(max, sizeof max, "Max file size is %d.00 MB, please.", USUAL_SHARE_MB);
    setup_text_centred(dl, g_font, ex0, ex1, y, COL_DIM, max);
    y += mh + dp(20);
    dl->AddRectFilled(ImVec2(ex0 + dp(16), y), ImVec2(ex1 - dp(16), y + fh), IM_COL32(78, 78, 78, 255), dp(4));
    setup_text_centred(dl, g_font_bold, ex0, ex1, floorf(y + (fh - bh) / 2), COL_WHITE, "Okay");
}

// The right card's picture: the same clip sent as a link, a chat message with the link and under it the embed as
// Discord draws our clip link's card (card() in clips/worker.js): a 4px bar in the accent, the clip's name in bold, the
// game's emoji and name, the 16:9 video with its play button at most 400 wide, and the icon + Rekodr line. The embed
// is as wide as its video.
// The embed's sizes: its padding (8 top, 16 right and bottom, 12 left of the bar's edge), its game icon, and the
// height of its rows besides the video
struct ShareEmbed {
    f32 in, av, bar, pl, pr, pt, pb, isz, rows;
};
static ShareEmbed setup_share_embed()
{
    f32 sh = g_font_small->FontSize, bh = g_font_bold->FontSize, isz = dp(20);
    return {dp(14), dp(36), dp(4), dp(12), dp(16), dp(8), dp(16), isz, bh + dp(8) + isz + dp(12) + dp(10) + sh};
}

// How tall setup_share_link's picture is at its full size, w wide: the video as wide as the room allows, up to 400
static f32 setup_share_link_h(f32 w)
{
    ShareEmbed e = setup_share_embed();
    f32 vw = fminf(w - 2 * e.in - e.av - dp(14) - e.bar - e.pl - e.pr, dp(400));
    return e.in + g_font_bold->FontSize + dp(4) + g_font_small->FontSize + dp(8) + e.pt + e.rows + floorf(vw * 9 / 16) +
           e.pb + e.in;
}

static void setup_share_link(ImDrawList *dl, ImVec2 a, ImVec2 b)
{
    static ID3D11ShaderResourceView *pic;
    static bool pic_tried;
    if (!pic_tried) {
        pic_tried = true;
        i32 pw, ph;
        pic = resource_texture(SETUP_EXAMPLE_RESOURCE, &pw, &ph);
    }
    ShareEmbed e = setup_share_embed();
    f32 sh = g_font_small->FontSize, bh = g_font_bold->FontSize, in = e.in, av = e.av;
    f32 x = a.x + in, y = a.y + in, tx = x + av + dp(14), right = b.x - in;
    // The sender
    ImVec2 c(x + av / 2, y + av / 2);
    dl->AddCircleFilled(c, av / 2, col32(COL_ACCENT_SOFT));
    ImVec2 ls = g_font_bold->CalcTextSizeA(bh, FLT_MAX, 0, "L");
    dl->AddText(g_font_bold, bh, ImVec2(floorf(c.x - ls.x / 2), floorf(c.y - ls.y / 2)), col32(COL_TEXT), "L");
    opt_text_at(dl, g_font_bold, ImVec2(tx, y), COL_TEXT, "legend27", right);
    opt_text_at(dl, g_font_small, ImVec2(tx + text_w(g_font_bold, "legend27") + dp(8), y + bh - sh), COL_FAINT,
                "Today at 10:19 PM", right);
    y += bh + dp(4);
    opt_text_at(dl, g_font_small, ImVec2(tx, y), COL_BLUE, "https://rekodr.legend27.workers.dev/cs2_scout_flick.mp4",
                right);
    // The embed
    f32 bar = e.bar, pl = e.pl, pr = e.pr, pt = e.pt, pb = e.pb, isz = e.isz, rows = e.rows, ey0 = y + sh + dp(8);
    // The video as wide as the room allows; in a box too short for a 200 wide one, the embed goes on without it
    f32 vw = fminf(right - tx - bar - pl - pr, dp(400));
    vw = floorf(fminf(vw, (b.y - in - ey0 - pt - pb - rows) * 16 / 9));
    bool video = vw >= dp(200);
    if (!video) {
        vw = fminf(right - tx - bar - pl - pr, dp(300));
        rows -= dp(12);
    }
    f32 vh = video ? floorf(vw * 9 / 16) : 0, ex1 = tx + bar + pl + vw + pr, ey1 = ey0 + pt + rows + vh + pb;
    dl->AddRectFilled(ImVec2(tx, ey0), ImVec2(ex1, ey1), col32(COL_PANEL2), dp(4));
    dl->AddRectFilled(ImVec2(tx, ey0), ImVec2(tx + bar, ey1), col32(COL_ACCENT), dp(4), ImDrawFlags_RoundCornersLeft);
    f32 ix = tx + bar + pl, ir = ex1 - pr, iy = ey0 + pt;
    opt_text_at(dl, g_font_bold, ImVec2(ix, iy), COL_TEXT, "Scout flick shot on a teammate", ir);
    iy += bh + dp(8);
    ImVec2 i1(ix + isz, iy + isz);
    game_icon_tile(dl, SETUP_EXAMPLE_GAME, ImVec2(ix, iy), isz, kit_px(3));
    f32 gh = g_font->FontSize;
    opt_text_at(dl, g_font, ImVec2(i1.x + dp(6), floorf(iy + (isz - gh) / 2)), COL_TEXT, SETUP_EXAMPLE_GAME, ir);
    iy += isz;
    if (video) {
        ImVec2 t0(ix, iy + dp(12)), t1(ix + vw, iy + dp(12) + vh);
        if (pic) dl->AddImageRounded((ImTextureID)pic, t0, t1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, dp(4));
        else dl->AddRectFilled(t0, t1, col32(COL_OFF), dp(4));
        play_badge(dl, t0, t1);
        iy = t1.y;
    }
    iy += dp(10);
    setup_rekodr_line(dl, ImVec2(ix, iy), COL_BLUE, ir);
}

// Sharing: one choice between two answer cards (setup_choice_back) that fill the window, each with its say under its
// title and its picture under that. Left, raw files only: what files only means and that Cloudflare can come later, a
// chat refusing the file, and Continue without it, which finishes the setup. Right, links from the player's own
// Cloudflare, the picked one: what the free account gives (the account's line once a sign-in starts), the link playing
// in the chat and the sign-in button; once set up, Sign out and Continue. One card is always greyed: the files card, or
// the links card while the files card is under the mouse. When a sign-in finds R2 off, the links card says so with
// Activate R2, and R2 is checked in the background while the page shows (r2_off_watch); once it's on, the sign-in
// carries on. Once a sign-in's setup is past R2, the name window asks for the links' name; Use this name finishes the
// setup and the rest goes on in the background (r2_setup_background). A sign-in's setup that ended without it
// finishes too once the name window is done. Setup never signs out (Options does): already set up, the card has
// Continue. Under the links card's button, the beta notice (r2_beta_note); both cards keep its room, so their feet
// line up. Returns the y under the cards.
static f32 setup_page_sharing(ImDrawList *dl, f32 x0, f32 x1, f32 y)
{
    f32 sh = g_font_small->FontSize, bh = g_font_bold->FontSize, fh = ImGui::GetFrameHeight();
    // The cards: wider than the page's text where the window has room, up to 900, and as tall as the window leaves
    // up to the link picture's full size, so each card's button comes right after its picture and is always whole;
    // in a window too short for even a small picture the pictures go and the buttons stay. The title starts at their
    // left edge, and both sit in the middle of the room left over.
    f32 room = ImGui::GetWindowWidth() - dp(56), w = fmaxf(x1 - x0, fminf(dp(900), room)), gap = dp(20);
    f32 cx0 = floorf((x0 + x1 - w) / 2), cw = floorf((w - gap) / 2), pad = dp(20), rw = cw - 2 * pad;
    R2Status st = r2_status();
    if (st.state == R2_SETUP_R2_OFF) r2_off_watch();
    if (r2_address_picked()) {
        r2_setup_background();
        setup_finish("finished");
    } else if ((st.state == R2_SETUP_OK || st.state == R2_SETUP_STARTING) && !r2_address().ask)
        setup_finish("finished");
    // Each card's say, under its title: what files only means, and what the free account gives
    char raw[240], free_say[200];
    snprintf(raw, sizeof raw, "Your clips are saved as raw files. Most apps cap uploads (Discord's free limit is %d "
             "MB), so longer or higher-quality clips may not send. You can set up Cloudflare later in Options.",
             USUAL_SHARE_MB);
    snprintf(free_say, sizeof free_say, "Stop fighting app limits. Sign up for a free Cloudflare account, get %.0f GB "
             "of free storage, and share links that embed and play right in chat.", R2_FREE_GB);
    f32 raw_h = g_font_small->CalcTextSizeA(sh, FLT_MAX, rw, raw).y;
    f32 free_h = g_font_small->CalcTextSizeA(sh, FLT_MAX, rw, free_say).y;
    f32 say_h = fmaxf(raw_h, free_h), say_y = pad + bh + dp(8);
    f32 beta_h = r2_beta_h(rw), head_h = say_y + say_h + dp(16), foot_h = dp(14) + fh + dp(12) + beta_h + pad;
    f32 floor_y = ImGui::GetWindowPos().y + ImGui::GetWindowHeight() - dp(28);
    f32 title_h = g_font_title->FontSize + dp(20);
    f32 box_h = fminf(floor_y - y - title_h - head_h - foot_h, setup_share_link_h(rw));
    bool pictures = box_h >= dp(150);
    if (!pictures) box_h = 0;
    f32 card_h = head_h + box_h + foot_h;
    y += fmaxf(0, floorf((floor_y - y - title_h - card_h) / 2));
    y = setup_page_head(dl, cx0, cx0 + w, y, "Share with your own links", 0);
    ImVec2 la(cx0, y), lb(cx0 + cw, y + card_h), ra(cx0 + w - cw, y), rb(cx0 + w, y + card_h);
    bool here = ImGui::IsWindowHovered();
    auto hot = [&](ImVec2 a, ImVec2 b, i32 n) {
        return g_setup_share_hover_show ? g_setup_share_hover_show == n : here && ImGui::IsMouseHoveringRect(a, b);
    };
    auto picture_box = [&](ImVec2 b0, ImVec2 b1) {
        dl->AddRectFilled(b0, b1, col32(COL_BG), dp(8));
        dl->AddRect(b0, b1, col32(COL_LINE), dp(8), 0, dp(1));
    };
    f32 foot_y = y + head_h + box_h + dp(14);
    // Left: files only
    bool hot_l = hot(la, lb, 1), hot_r = !hot_l && hot(ra, rb, 2);
    setup_share_card(dl, la, lb, "Share raw files only", false, hot_l);
    dl->AddText(g_font_small, sh, ImVec2(la.x + pad, y + say_y), col32(COL_DIM), raw, 0, rw);
    ImVec2 b0(la.x + pad, y + head_h), b1(lb.x - pad, y + head_h + box_h);
    if (pictures) {
        picture_box(b0, b1);
        setup_share_refused(dl, b0, b1);
    }
    ImGui::SetCursorScreenPos(ImVec2(la.x + pad, foot_y));
    bool without = kit_button("Continue without it##setupnolinks", KIT_SECONDARY, ImVec2(rw, 0));
    kit_outline_item();
    if (without) {
        dev_click("setup", "sharing continue without it");
        setup_finish("finished without sharing");
    }

    // Right: links
    setup_share_card(dl, ra, rb, "Share your clips with links", true, hot_r);
    char pill[40];
    snprintf(pill, sizeof pill, "UP TO %.0f GB FREE", R2_FREE_GB);
    f32 pl = ra.x + pad + text_w(g_font_bold, "Share your clips with links") + dp(8);
    opt_pill(dl, ImVec2(pl, ra.y + pad + bh / 2 + dp(1)), pill, COL_ACCENT, COL_ACCENT_INK);
    if (st.state != R2_SETUP_IDLE || r2_ready()) {
        char status[400];
        u32 col = r2_account_line(st, status, sizeof status);
        if (st.state == R2_SETUP_BUSY) snprintf(status, sizeof status, "Connecting to Cloudflare..."); // never setup
        dl->AddText(g_font_small, sh, ImVec2(ra.x + pad, y + say_y), col32(col), status, 0, rw);
    } else dl->AddText(g_font_small, sh, ImVec2(ra.x + pad, y + say_y), col32(COL_DIM), free_say, 0, rw);
    b0 = ImVec2(ra.x + pad, y + head_h);
    b1 = ImVec2(rb.x - pad, y + head_h + box_h);
    if (pictures) {
        picture_box(b0, b1);
        setup_share_link(dl, b0, b1);
    }
    f32 bw = rw;
    ImGui::SetCursorScreenPos(ImVec2(ra.x + pad, foot_y));
    if (r2_ready() && st.state == R2_SETUP_IDLE) {
        if (kit_button("Continue##setupwithlinks", KIT_PRIMARY, ImVec2(bw, 0))) setup_finish("finished");
    } else r2_account_button("setup", "Sign in with Cloudflare", bw, true, true);
    r2_beta_note(dl, ImVec2(ra.x + pad, foot_y + fh + dp(12)), rw);
    // The card not in focus is greyed, at once: the files card, or the links card while the files card is hovered
    {
        ImVec2 d0 = hot_l ? ra : la, d1 = hot_l ? rb : lb;
        dl->AddRectFilled(d0, d1, col32(COL_BG, 0.55f), dp(12));
    }
    return y + card_h;
}

// The page, which scrolls when the window is too short for it, over a bar that stays at the window's foot: Back (from
// the second page on), the page dots and Next (none on the last page, where a card is the way on).
// With only development_open, its one page, with Done and no way to the others.
static void setup_window()
{
    bool alone = !g_app.ui.setup_open;
    static bool drives_asked; // read now, so the footage page has them when it comes
    if (!drives_asked && !alone) {
        drives_asked = true;
        setup_drives_refresh();
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(kit_px(28), kit_px(24)));
    ImGui::BeginChild("##setup", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleVar();
    f32 fh = ImGui::GetFrameHeight(), bar_h = fh + dp(16);
    // The page and its footer keep a capped height and sit in the middle of a taller window
    ImVec2 avail = ImGui::GetContentRegionAvail();
    f32 page_h = fmaxf(fminf(avail.y - bar_h, dp(700)), fh);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + floorf(fmaxf(avail.y - bar_h - page_h, 0) / 2));
    ImGui::BeginChild("##setuppage", ImVec2(0, page_h), 0, 0);
    ImVec2 top = ImGui::GetCursorScreenPos();
    f32 w = fminf(avail.x, dp(640)), x0 = floorf(top.x + (avail.x - w) / 2), x1 = x0 + w;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    // The page is as tall as what it draws, so it scrolls only when that doesn't fit; Sharing also counts the room it
    // keeps for its sign-in's status
    const f32 PAIR_H = dp(68);
    f32 y = top.y + dp(28), bottom = y;
    if (g_setup_key_listen && g_setup_page != SETUP_WELCOME) setup_key_listen_end();
    i32 page = alone ? (i32)SETUP_DEVELOPMENT : g_setup_page, vtx0 = dl->VtxBuffer.Size;
    Config &cfg = g_app.config;
    if (!cfg.setup_done && cfg.setup_page != page) { // a setup closed part-way opens here at the next start
        cfg.setup_page = page;
        config_save(cfg, g_app.paths);
    }
    switch (page) {
    case SETUP_WELCOME: setup_page_welcome(dl, x0, x1, y); break;
    case SETUP_FOLDER: setup_page_folder(dl, x0, x1, y); break;
    case SETUP_DETECTION: setup_page_detection(dl, x0, x1, y, PAIR_H); break;
    case SETUP_DEVELOPMENT: setup_page_development(dl, x0, x1, y, PAIR_H); break;
    default: bottom = setup_page_sharing(dl, x0, x1, y); break;
    }
    for (i32 i = vtx0; i < dl->VtxBuffer.Size; i++) bottom = fmaxf(bottom, dl->VtxBuffer[i].pos.y);
    ImGui::SetCursorScreenPos(ImVec2(x0, top.y));
    ImGui::Dummy(ImVec2(0, bottom + dp(28) - top.y));
    kit_scroll_fade_window();
    ImGui::EndChild();

    // The footer keeps the page column on every page, so Back and Next stay put while the pages change
    f32 bw = dp(120), by = floorf(ImGui::GetCursorScreenPos().y + dp(8));
    dl = ImGui::GetWindowDrawList();
    if (alone) {
        ImGui::SetCursorScreenPos(ImVec2(x1 - bw, by));
        if (kit_button("Done##developmentdone", KIT_PRIMARY, ImVec2(bw, 0))) development_end("done");
        ImGui::EndChild();
        return;
    }
    ImGui::SetCursorScreenPos(ImVec2(x0, by));
    if (page > 0 && kit_button("Back##setupback", KIT_SECONDARY, ImVec2(bw, 0))) {
        g_setup_page = page - 1;
    }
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
    if (page < SETUP_PAGES - 1 && kit_button("Next##setupnext", KIT_PRIMARY, ImVec2(bw, 0))) g_setup_page = page + 1;
    ImGui::EndChild();
}
