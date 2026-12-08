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

// A soft glow `col` round a rounded box: rings fading out to about 3 px, as strong as `strength` (0 to 1).
static void setup_glow(ImDrawList *dl, ImVec2 a, ImVec2 b, f32 r, u32 col, f32 strength)
{
    for (i32 i = 1; i <= 3; i++) {
        f32 e = dp((f32)i);
        dl->AddRect(ImVec2(a.x - e, a.y - e), ImVec2(b.x + e, b.y + e), col32(col, strength * (0.55f - 0.15f * i)),
                    r + e, 0, dp(1.5f));
    }
}

// A key cap h tall at p: a raised top over a darker lip along its bottom edge, the key's name in the title font;
// `ring`, when set, lightens the top and edges it in that colour with a soft glow. Returns its width; with no dl, only
// that.
static f32 setup_keycap(ImDrawList *dl, ImVec2 p, f32 h, const char *name, u32 ring = 0)
{
    f32 tw = text_w(g_font_title, name), w = fmaxf(h, tw + dp(36)), lip = dp(4), r = dp(10);
    if (!dl) return w;
    ImVec2 q(p.x + w, p.y + h);
    if (ring) setup_glow(dl, p, q, r, ring, 1);
    dl->AddRectFilled(p, q, col32(0x050505), r);
    dl->AddRectFilled(p, ImVec2(q.x, q.y - lip), col32(ring ? 0x424242 : COL_OFF), r);
    dl->AddRect(p, ImVec2(q.x, q.y - lip), col32(ring ? ring : 0x4a4a4a), r, 0, dp(ring ? 1.5f : 1));
    opt_text_at(dl, g_font_title, ImVec2(floorf(p.x + (w - tw) / 2), floorf(p.y + (h - lip - g_font_title->FontSize) / 2)),
                COL_TEXT, name, q.x);
    return w;
}

// The setup's pages, in order. Back (none on the first) and Next (Done on the last) sit in the same place on every
// page.
enum SetupPage { SETUP_WELCOME, SETUP_FOLDER, SETUP_DETECTION, SETUP_DEVELOPMENT, SETUP_SHARING, SETUP_PAGES };

// A page's step and name in a rounded outline at (x0, y): "STEP 1 OF 5 - WELCOME". Returns the y under it.
static f32 setup_step_chip(ImDrawList *dl, f32 x0, f32 y, i32 page, const char *name)
{
    char chip[64];
    snprintf(chip, sizeof chip, "STEP %d OF %d - %s", page + 1, SETUP_PAGES, name);
    f32 sh = g_font_small->FontSize, ch = sh + dp(8), cw = text_w(g_font_small, chip) + dp(20);
    dl->AddRect(ImVec2(x0, y), ImVec2(x0 + cw, y + ch), col32(COL_OFF), ch / 2, 0, dp(1));
    opt_text_at(dl, g_font_small, ImVec2(x0 + dp(10), y + dp(4)), COL_DIM, chip, x0 + cw);
    return y + ch + dp(14);
}
static i32 g_setup_page;
static bool g_setup_key_listen; // Welcome's clip key is waiting for new keys
static bool g_setup_key_ask;        // show setup-key: Welcome starts waiting for keys when it is drawn
static bool g_setup_key_hover_show; // show setup-key-hover: Welcome's keys look as they do under the mouse

// Welcome's clip key stops waiting for keys; keys still being pressed are let go.
static void setup_key_listen_end()
{
    if (g_setup_key_listen && g_app.options.capture_slot) capture_end(true);
    g_setup_key_listen = false;
    g_setup_key_hover_show = false;
}

static void setup_finish(const char *how)
{
    Config &c = g_app.config;
    setup_key_listen_end();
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
// `hot` draws them under the mouse, edged in `ring`. Returns the x after the last cap; with no dl, only that.
static f32 setup_keycaps(ImDrawList *dl, ImVec2 p, f32 h, const char *keys, bool hot = false, u32 ring = 0)
{
    if (!keys[0]) return p.x;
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
                f32 py = floorf(p.y + (h - dp(4) - g_font_big->FontSize) / 2);
                if (dl) opt_text_at(dl, g_font_big, ImVec2(x, py), COL_DIM, "+", x + dp(30));
                x += text_w(g_font_big, "+") + dp(10);
            }
            x += setup_keycap(dl, ImVec2(x, p.y), h, part, hot ? ring : 0) + dp(10);
            first = false;
        }
        n = 0;
        if (end) break;
    }
    return x - dp(10);
}

// A number box with up and down arrows at its right end, w wide at the cursor; the arrows step whole numbers, from
// 1 up to hi. Returns true when the number changed.
static bool setup_number_arrows(const char *id, f64 *v, f64 hi, f32 w)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 fh = ImGui::GetFrameHeight(), aw = dp(26), fr = ImGui::GetStyle().FrameRounding;
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::PushID(id);
    bool changed = opt_number("##n", v, 0.1, hi, w - aw - dp(2));
    f32 ax = a.x + w - aw, hh = floorf(fh / 2);
    dl->AddRectFilled(ImVec2(ax, a.y), ImVec2(a.x + w, a.y + fh), col32(COL_PANEL2), fr, ImDrawFlags_RoundCornersRight);
    for (i32 i = 0; i < 2; i++) {
        ImVec2 p(ax, a.y + i * hh);
        ImGui::SetCursorScreenPos(p);
        ImGui::PushID(i);
        bool hit = ImGui::InvisibleButton("##step", ImVec2(aw, i ? fh - hh : hh));
        ImGui::PopID();
        bool hot = ImGui::IsItemHovered();
        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        const char *icon = i ? ICON_DOWN : ICON_CHEVRON_UP;
        f32 is = dp(10);
        ImVec2 sz = g_font_icon->CalcTextSizeA(is, FLT_MAX, 0, icon);
        dl->AddText(g_font_icon, is, ImVec2(floorf(ax + (aw - sz.x) / 2), floorf(p.y + (hh - sz.y) / 2 + (i ? 0 : 1))),
                    col32(hot ? COL_TEXT : COL_DIM), icon);
        if (!hit) continue;
        f64 n = i ? fmax(1, ceil(*v) - 1) : fmin(hi, floor(*v) + 1);
        if (n != *v) *v = n, changed = true;
    }
    ImGui::PopID();
    return changed;
}

// The clip key on a card: its keys as big key caps, then "Saves the last", the length's number and its unit. The caps
// are one button: under the mouse they glow in the accent with a pencil after them, and a click (or Enter or Space)
// turns them into a pulsing box that waits for new keys right there; Esc keeps the old ones. With no key that saves,
// the box adds one. The number, its arrows and the unit change the length in place.
static void setup_clip_key_card(ImDrawList *dl, f32 x0, f32 x1, f32 y, f32 h)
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
    f32 pad = dp(24), fh = ImGui::GetFrameHeight(), kh = dp(60);
    dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y + h), col32(COL_PANEL), dp(12));

    // The caps, with room kept right of them for the pencil; the room is as wide as the waiting box too, so nothing
    // beside it moves while it waits
    const char *keys = hk >= 0 ? c.hotkeys[hk].keys.s : "", *say = capturing ? "Press your new keys..." : "Set a key";
    f32 ky = floorf(y + (h - kh) / 2), kx = x0 + pad, pen = dp(30);
    f32 cw = setup_keycaps(0, ImVec2(0, 0), kh, keys);
    f32 kw = fmaxf(cw + pen, text_w(g_font_big, "Press your new keys...") + dp(48));
    ImGui::SetCursorScreenPos(ImVec2(kx, ky));
    bool click = ImGui::InvisibleButton("##setupkeys", ImVec2(kw, kh));
    bool hot = ImGui::IsItemHovered() || g_setup_key_hover_show;
    bool focused = ImGui::IsItemFocused() && GImGui->NavCursorVisible;
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    u32 ring = rgb_mix(COL_ACCENT, 0xffffff, 0.17f);
    if (capturing || !keys[0]) {
        // A box where the caps are: pulsing in the accent while it waits for keys
        f32 r = dp(10), pulse = capturing ? 0.5f + 0.5f * sinf((f32)ImGui::GetTime() * 4) : 0;
        ImVec2 p(kx, ky), q(kx + kw, ky + kh - dp(4));
        if (capturing) setup_glow(dl, p, q, r, ring, 0.4f + 0.6f * pulse);
        else if (hot) setup_glow(dl, p, q, r, ring, 1);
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

    // Saves the last [30] [seconds]
    if (hk < 0) return;
    Hotkey *k = &c.hotkeys[hk];
    f64 amount;
    i32 unit;
    save_length(k->action.s, &amount, &unit);
    f32 lx = kx + kw + dp(32), cy = floorf(y + (h - fh) / 2), nw = dp(84), uw = dp(116);
    static const char words[] = "Saves the last";
    opt_text_at(dl, g_font_big, ImVec2(lx, floorf(y + (h - g_font_big->FontSize) / 2)), COL_TEXT, words, x1 - pad);
    lx += text_w(g_font_big, words) + dp(16);
    ImGui::SetCursorScreenPos(ImVec2(lx, cy));
    bool changed = setup_number_arrows("setupamount", &amount, 100000, nw);
    ImGui::SetCursorScreenPos(ImVec2(lx + nw + dp(8), cy));
    static const char *const units[] = {"seconds", "minutes", "hours"};
    changed |= opt_combo("##setupunit", units, 0, COUNT(units), &unit, uw);
    if (changed) {
        set_save_action(&k->action, amount, unit);
        log_line("setup: hotkey %s does %s", k->keys.s, k->action.s);
        options_apply(APPLY_HOTKEYS);
    }
}

// Welcome: its step, what Rekodr does, the clip key, and under PREFERENCES tooltips and starting with Windows side by
// side.
static void setup_page_welcome(ImDrawList *dl, f32 x0, f32 x1, f32 y)
{
    Config &c = g_app.config;
    y = setup_step_chip(dl, x0, y, SETUP_WELCOME, "WELCOME");
    setup_text_tracked(dl, g_font_hero, ImVec2(x0, y), COL_TEXT, "Welcome to " APP_NAME, -dp(0.6f));
    y += g_font_hero->FontSize + dp(8);
    opt_text_at(dl, g_font, ImVec2(x0, y), COL_DIM, APP_NAME " is always recording, so you can clip something after it happens.",
                x1);
    y += g_font->FontSize + dp(24);
    f32 ph = dp(124);
    setup_clip_key_card(dl, x0, x1, y, ph);
    y += ph + dp(32);

    setup_text_tracked(dl, g_font_small, ImVec2(x0, y), COL_DIM, "PREFERENCES", dp(1));
    y += g_font_small->FontSize + dp(12);
    f32 gap = dp(12), half = floorf((x1 - x0 - gap) / 2);
    bool tips = c.tooltips;
    if (setup_toggle_row(dl, x0, x0 + half, y, "Show tooltips", "##setuptips", &tips)) {
        c.tooltips = tips;
        log_line("setup: tooltips %s", c.tooltips ? "on" : "off");
        options_apply(0);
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

// The drive to suggest: the solid-state one Windows isn't on with the most free space, if it has room. -1 for none.
static i32 setup_drive_recommended(const SetupDrive *d, i32 n)
{
    i32 best = -1;
    for (i32 i = 0; i < n; i++) {
        bool ssd = d[i].kind == DRIVE_KIND_NVME || d[i].kind == DRIVE_KIND_SATA_SSD || d[i].kind == DRIVE_KIND_SSD;
        if (ssd && !d[i].windows && d[i].free >= SETUP_LOW_BYTES && (best < 0 || d[i].free > d[best].free)) best = i;
    }
    return best;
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

// One drive: its letter and name; its kind; a bar of how full it is; its free space; and under that, Recommended
// or Windows drive where one fits. The one the save folder is on is raised and edged in the accent, as a picked answer is; all keep
// their size and place.
static bool setup_drive_card(const SetupDrive &d, bool chosen, bool recommended, f32 w, f32 h)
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
    if (recommended) opt_text_at(dl, g_font_small, ImVec2(x0, y), COL_ACCENT, "Recommended", x1);
    else if (d.windows) opt_text_at(dl, g_font_small, ImVec2(x0, y), COL_FAINT, "Windows drive", x1);
    return clicked;
}

// The save folder: the PC's drives side by side with their free space, and under them the folder in a box to type
// in and a button for any other one. A drive's card puts the folder on it (setup_folder_on); a typed or picked
// folder gets a Rekodr folder in it (app_folder_in). The folder is made at once if it isn't there.
static void setup_page_folder(ImDrawList *dl, f32 x0, f32 x1, f32 y)
{
    Config &c = g_app.config;
    y = setup_step_chip(dl, x0, y, SETUP_FOLDER, "FOOTAGE");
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
    wchar_t on = c.save_dir.s[1] == L':' ? (wchar_t)towupper(c.save_dir.s[0]) : 0;
    f32 gap = dp(12), card_h = dp(136);
    i32 cols, rows, best = setup_drive_recommended(drives, drive_count);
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
            if (setup_drive_card(drives[i], drives[i].letter == on, i == best, cw, card_h) && drives[i].letter != on) {
                c.save_dir = setup_folder_on(config_default_save_dir(), drives[i].letter);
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
            typed = app_folder_in(typed);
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
    play_badge(dl, t0, t1);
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
    f32 sh = g_font_small->FontSize, gap = dp(24), ew = floorf((x1 - x0 - gap) / 2), card_h = 0;
    for (i32 i = 0; i < 2; i++) {
        f32 ex = x0 + i * (ew + gap);
        opt_text_at(dl, g_font_small, ImVec2(ex, y), COL_DIM, i == 0 ? "With our service" : "Without", ex + ew);
        card_h = setup_example_card(dl, ImVec2(ex, y + sh + dp(8)), ew, i == 0);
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
    ly += bh + dp(8);
    for (i32 i = 0; i < 4; i++) {
        f32 lx = x0 + (i % 2) * (ew + gap), row = ly + (i / 2) * (sh + dp(8)), is = dp(14);
        dl->AddText(g_font_icon, is, ImVec2(lx, floorf(row + (sh - is) / 2 + dp(1))), col32(COL_DIM), icons[i]);
        opt_text_at(dl, g_font_small, ImVec2(lx + dp(24), row), COL_DIM, lines[i], lx + ew);
    }

    // The player's own SteamGridDB key, for art the service would have found
    f32 pad = dp(16), cy = ly + 2 * (sh + dp(8)) + dp(4);
    f32 key_h = pad + bh + dp(4) + sh + dp(8) + fh + pad;
    dl->AddRectFilled(ImVec2(x0, cy), ImVec2(x1, cy + key_h), col32(COL_PANEL), dp(12));
    f32 bw = text_w(g_font, "Get a key") + dp(36), text_end = x1 - pad - bw - dp(12);
    opt_text_at(dl, g_font_bold, ImVec2(x0 + pad, cy + pad), COL_TEXT, "Your own SteamGridDB key", text_end);
    opt_text_at(dl, g_font_small, ImVec2(x0 + pad, cy + pad + bh + dp(4)), COL_DIM,
                "Free: sign in at steamgriddb.com, then Preferences > API", text_end);
    ImGui::SetCursorScreenPos(ImVec2(x1 - pad - bw, floorf(cy + pad + (bh + dp(4) + sh - fh) / 2)));
    if (kit_button("Get a key##setupsgdb", KIT_SECONDARY, ImVec2(bw, 0))) open_url(OPT_SGDB_KEY_URL);
    ImGui::SetCursorScreenPos(ImVec2(x0 + pad, cy + pad + bh + dp(4) + sh + dp(8)));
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
    y = setup_step_chip(dl, x0, y, SETUP_DETECTION, "GAME DETECTION");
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
    f32 ey = y + pair_h + dp(14);
    if (!c.game_lookup) { // Options' switch holds this one off; the page can't turn it back on
        static const char note[] = "Look up games online is off in Options, so this is too.";
        opt_text_at(dl, g_font_small, ImVec2(x0, y + pair_h + dp(10)), COL_DIM, note, x1);
        ey += g_font_small->FontSize + dp(10);
    }
    ey = setup_detection_example(dl, x0, x1, ey);
    if (!c.game_lookup || on) return;
    setup_detection_by_hand(dl, x0, x1, ey + dp(14));
}

// Help development: the daily report and the settings one (the same switch as Options' Send usage stats, in plainer
// words), and under them crash reports. The begging picture shows only once the answer to the first is no.
static void setup_page_development(ImDrawList *dl, f32 x0, f32 x1, f32 y, f32 pair_h)
{
    Config &c = g_app.config;
    y = setup_step_chip(dl, x0, y, SETUP_DEVELOPMENT, "HELP DEVELOPMENT");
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

// The usual cap on one shared file (Discord's without Nitro), in MB.
static const i32 USUAL_SHARE_MB = 20;

// A line of text centred between x0 and x1.
static void setup_text_centred(ImDrawList *dl, ImFont *f, f32 x0, f32 x1, f32 y, u32 col, const char *s)
{
    f32 w = fminf(text_w(f, s), x1 - x0);
    opt_text_at(dl, f, ImVec2(floorf((x0 + x1 - w) / 2), y), col, s, x1);
}

// One of the Sharing page's two cards: its frame, bold title and dim line; returns where its picture box starts.
static f32 setup_share_card(ImDrawList *dl, ImVec2 a, ImVec2 b, const char *title, const char *sub)
{
    f32 pad = dp(20);
    dl->AddRectFilled(a, b, col32(COL_PANEL), dp(12));
    dl->AddRect(a, b, col32(COL_LINE), dp(12), 0, dp(1));
    opt_text_at(dl, g_font_bold, ImVec2(a.x + pad, a.y + pad), COL_TEXT, title, b.x - pad);
    f32 y = a.y + pad + g_font_bold->FontSize + dp(6);
    opt_text_at(dl, g_font_small, ImVec2(a.x + pad, y), COL_DIM, sub, b.x - pad);
    return y + g_font_small->FontSize + dp(16);
}

// The left card's picture: a chat's refusal of a file over the usual limit, as chat apps draw it: a dark box with a
// close X, the title, the limit and one wide Okay in the chat's blue.
static void setup_share_refused(ImDrawList *dl, ImVec2 a, ImVec2 b)
{
    f32 sh = g_font_small->FontSize, bh = g_font_bold->FontSize, fh = ImGui::GetFrameHeight();
    f32 ew = fminf(b.x - a.x - dp(40), dp(260)), eh = dp(22) + bh + dp(8) + sh + dp(18) + fh + dp(16);
    f32 ex0 = floorf((a.x + b.x - ew) / 2), ey0 = floorf((a.y + b.y - eh) / 2), ex1 = ex0 + ew;
    dl->AddRectFilled(ImVec2(ex0, ey0), ImVec2(ex1, ey0 + eh), IM_COL32(43, 45, 49, 255), dp(8));
    f32 xs = dp(4), xc = ex1 - dp(14), yc = ey0 + dp(14);
    dl->AddLine(ImVec2(xc - xs, yc - xs), ImVec2(xc + xs, yc + xs), col32(COL_DIM), dp(1.5f));
    dl->AddLine(ImVec2(xc - xs, yc + xs), ImVec2(xc + xs, yc - xs), col32(COL_DIM), dp(1.5f));
    f32 y = ey0 + dp(22);
    setup_text_centred(dl, g_font_bold, ex0, ex1, y, COL_TEXT, "Your files are too powerful");
    y += bh + dp(8);
    char max[48];
    snprintf(max, sizeof max, "Max file size is %d.00 MB, please.", USUAL_SHARE_MB);
    setup_text_centred(dl, g_font_small, ex0, ex1, y, COL_DIM, max);
    y += sh + dp(18);
    dl->AddRectFilled(ImVec2(ex0 + dp(16), y), ImVec2(ex1 - dp(16), y + fh), IM_COL32(88, 101, 242, 255), dp(4));
    setup_text_centred(dl, g_font_bold, ex0, ex1, floorf(y + (fh - bh) / 2), COL_WHITE, "Okay");
}

// The right card's picture: the same clip sent as a link, a chat message with the link and its embed.
static void setup_share_link(ImDrawList *dl, ImVec2 a, ImVec2 b)
{
    static ID3D11ShaderResourceView *pic;
    static bool pic_tried;
    if (!pic_tried) {
        pic_tried = true;
        i32 pw, ph;
        pic = resource_texture(SETUP_EXAMPLE_RESOURCE, &pw, &ph);
    }
    f32 sh = g_font_small->FontSize, bh = g_font_bold->FontSize, in = dp(14), av = dp(32);
    f32 x = a.x + in, y = a.y + in, tx = x + av + dp(12), right = b.x - in;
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
    // The embed: a bar in the accent, the clip's name, its game and the picture
    f32 ey0 = y + sh + dp(8), ey1 = b.y - in;
    dl->AddRectFilled(ImVec2(tx, ey0), ImVec2(right, ey1), col32(COL_PANEL2), dp(6));
    dl->AddRectFilled(ImVec2(tx, ey0), ImVec2(tx + dp(3), ey1), col32(COL_ACCENT), dp(6), ImDrawFlags_RoundCornersLeft);
    f32 ix = tx + dp(14), ir = right - dp(14), iy = ey0 + dp(12), isz = dp(16);
    opt_text_at(dl, g_font_bold, ImVec2(ix, iy), COL_TEXT, "Scout flick on a teammate", ir);
    iy += bh + dp(8);
    ID3D11ShaderResourceView *icon = game_icon(SETUP_EXAMPLE_GAME);
    ImVec2 i0(ix, iy), i1(ix + isz, iy + isz);
    if (icon) dl->AddImageRounded((ImTextureID)icon, i0, i1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, kit_px(3));
    else dl->AddRectFilled(i0, i1, col32(COL_OFF), kit_px(3));
    opt_text_at(dl, g_font_small, ImVec2(i1.x + dp(8), floorf(iy + (isz - sh) / 2)), COL_DIM, SETUP_EXAMPLE_GAME, ir);
    iy += isz + dp(8);
    f32 th = fminf(floorf((ir - ix) * 9 / 16), ey1 - dp(12) - sh - dp(8) - iy), tw = floorf(th * 16 / 9);
    ImVec2 t0(ix, iy), t1(ix + tw, iy + th);
    if (pic) dl->AddImageRounded((ImTextureID)pic, t0, t1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, dp(4));
    else dl->AddRectFilled(t0, t1, col32(COL_OFF), dp(4));
    play_badge(dl, t0, t1);
    f32 dw = text_w(g_font_small, "0:15") + dp(10);
    ImVec2 d0(t0.x + dp(6), t1.y - dp(6) - sh - dp(4));
    dl->AddRectFilled(d0, ImVec2(d0.x + dw, t1.y - dp(6)), IM_COL32(0, 0, 0, 170), dp(4));
    opt_text_at(dl, g_font_small, ImVec2(d0.x + dp(5), d0.y + dp(2)), COL_WHITE, "0:15", d0.x + dw);
    setup_rekodr_line(dl, ImVec2(ix, t1.y + dp(8)), COL_BLUE, ir);
}

// Where R2 is off on the account: a warning box with the page in Cloudflare's dashboard that turns it on and Try
// again, which carries on with the same sign-in.
static void setup_share_r2_off(ImDrawList *dl, f32 x0, f32 x1, f32 y, f32 h, const R2Status &st)
{
    f32 sh = g_font_small->FontSize, fh = ImGui::GetFrameHeight(), pad = dp(14);
    dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y + h), col32(COL_WARN, 0.08f), dp(8));
    dl->AddRect(ImVec2(x0, y), ImVec2(x1, y + h), col32(COL_WARN, 0.45f), dp(8), 0, dp(1));
    ImVec2 is = g_font_icon->CalcTextSizeA(g_font_icon->FontSize, FLT_MAX, 0, ICON_WARNING);
    f32 tx = x0 + pad + is.x + dp(12), bw = dp(120), tr = x1 - pad - bw - dp(12);
    f32 ty = floorf(y + (h - sh * 2 - dp(6)) / 2);
    dl->AddText(g_font_icon, g_font_icon->FontSize, ImVec2(x0 + pad, floorf(y + (h - is.y) / 2)), col32(COL_WARN),
                ICON_WARNING);
    static const char head[] = "R2 Object Storage required";
    opt_text_at(dl, g_font_small, ImVec2(tx, ty), COL_TEXT, head, tr);
    opt_text_at(dl, g_font_small, ImVec2(tx + text_w(g_font_small, head), ty), COL_DIM,
                " - Turn on R2 in your Cloudflare dashboard first.", tr);
    static const char link[] = "Open Cloudflare dashboard";
    ImVec2 la(tx, ty + sh + dp(6));
    f32 lw = text_w(g_font_small, link);
    ImVec2 os = g_font_icon->CalcTextSizeA(sh, FLT_MAX, 0, ICON_OPEN);
    ImGui::SetCursorScreenPos(la);
    bool open = ImGui::InvisibleButton("##setupr2dash", ImVec2(lw + dp(6) + os.x, sh + dp(2)));
    bool hot = ImGui::IsItemHovered();
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    u32 lc = hot ? COL_TEXT : COL_WARN;
    opt_text_at(dl, g_font_small, la, lc, link, la.x + lw + 1);
    dl->AddLine(ImVec2(la.x, la.y + sh), ImVec2(la.x + lw, la.y + sh), col32(lc, 0.6f));
    dl->AddText(g_font_icon, sh, ImVec2(la.x + lw + dp(6), la.y), col32(lc), ICON_OPEN);
    if (open) {
        dev_click("setup", "r2 off open dashboard");
        char url[160];
        r2_dashboard_url(st, url, sizeof url);
        open_url(url);
    }
    ImGui::SetCursorScreenPos(ImVec2(x1 - pad - bw, floorf(y + (h - fh) / 2)));
    if (kit_button("Try again##setupr2off", KIT_SECONDARY, ImVec2(bw, 0))) {
        dev_click("setup", "r2 off try again");
        r2_try_again();
    }
}

// Sharing: links from the player's own Cloudflare. The step it is, then the same clip both ways side by side: a chat
// refusing the file, and the link playing in the chat; when a sign-in finds R2 off, one card in their place with the
// steps that turn it on, until it's on or the sign-in ends. Under them the sign-in button, the same as in Options,
// centred and as wide as its words; under that, in a slot that keeps its height, the account's line or what to do
// when R2 is off. Done moves on without an account. Returns the y under it.
static f32 setup_page_sharing(ImDrawList *dl, f32 x0, f32 x1, f32 y)
{
    f32 sh = g_font_small->FontSize, fh = ImGui::GetFrameHeight();
    y = setup_step_chip(dl, x0, y, SETUP_SHARING, "STORAGE & LINKS");
    char lead[240];
    snprintf(lead, sizeof lead, "Instead of fighting the usual %d MB file limit, upload clips to your free Cloudflare "
             "R2 storage and share links that embed and play right in chat.", USUAL_SHARE_MB);
    y = setup_page_head(dl, x0, x1, y, "Share with your own links", lead);
    R2Status st = r2_status();
    static bool guide;
    if (st.state == R2_SETUP_R2_OFF) guide = true;
    else if (st.state != R2_SETUP_BUSY) guide = false, g_r2_guide_step = 0;

    // The two cards, wider than the page's text where the window has room
    {
        f32 room = ImGui::GetWindowWidth() - dp(56), w = fmaxf(x1 - x0, fminf(dp(820), room)), gap = dp(20);
        f32 cx0 = floorf((x0 + x1 - w) / 2), cw = floorf((w - gap) / 2), pad = dp(20), box_h = dp(250);
        f32 card_h = pad + g_font_bold->FontSize + dp(6) + sh + dp(16) + box_h + dp(10) + sh + pad;
        ImVec2 la(cx0, y), lb(cx0 + cw, y + card_h), ra(cx0 + w - cw, y), rb(cx0 + w, y + card_h);
        if (guide) {
            f32 gy = setup_share_card(dl, la, rb, "Turn on R2", "Cloudflare's storage is off on this account");
            r2_off_guide(dl, ImVec2(la.x + pad, gy), ImVec2(rb.x - pad, rb.y - pad));
        } else {
            f32 by = setup_share_card(dl, la, lb, "Uploading files", "Sending the file");
            ImVec2 b0(la.x + pad, by), b1(lb.x - pad, by + box_h);
            dl->AddRectFilled(b0, b1, col32(COL_BG), dp(8));
            dl->AddRect(b0, b1, col32(COL_LINE), dp(8), 0, dp(1));
            setup_share_refused(dl, b0, b1);
            char cap[48];
            snprintf(cap, sizeof cap, "Blocked by the %d MB limit", USUAL_SHARE_MB);
            setup_text_centred(dl, g_font_small, b0.x, b1.x, b1.y + dp(10), COL_FAINT, cap);

            by = setup_share_card(dl, ra, rb, "Sharing links", "Cloudflare R2 storage");
            char pill[40];
            snprintf(pill, sizeof pill, "UP TO %.0f GB FREE", R2_FREE_GB);
            f32 ph = sh + dp(8), pw = text_w(g_font_small, pill) + dp(20), px = rb.x - pad - pw, py = ra.y + pad;
            dl->AddRectFilled(ImVec2(px, py), ImVec2(px + pw, py + ph), col32(COL_ACCENT), ph / 2);
            opt_text_at(dl, g_font_small, ImVec2(px + dp(10), py + dp(4)), COL_ACCENT_INK, pill, px + pw);
            b0 = ImVec2(ra.x + pad, by);
            b1 = ImVec2(rb.x - pad, by + box_h);
            dl->AddRectFilled(b0, b1, col32(COL_BG), dp(8));
            dl->AddRect(b0, b1, col32(COL_LINE), dp(8), 0, dp(1));
            setup_share_link(dl, b0, b1);
        }
        y += card_h + dp(20);
    }

    // The button, one width whatever it says, and the slot under it
    const char *sign_in = "Sign in with Cloudflare";
    f32 bw = floorf(fh * 0.62f + dp(8) + text_w(g_font_bold, sign_in) + dp(48));
    ImGui::SetCursorScreenPos(ImVec2(floorf((x0 + x1 - bw) / 2), y));
    r2_account_button("setup", sign_in, bw, true);
    y += fh + dp(10);
    f32 slot_h = dp(50);
    if (st.state == R2_SETUP_R2_OFF) setup_share_r2_off(dl, x0, x1, y, slot_h, st);
    else if (st.state != R2_SETUP_IDLE || r2_ready()) {
        char status[400];
        u32 col = r2_account_line(st, status, sizeof status);
        setup_text_centred(dl, g_font_small, x0, x1, floorf(y + (slot_h - sh) / 2), col, status);
    }
    return y + slot_h;
}

// The page, which scrolls when the window is too short for it, over a bar that stays at the window's foot: Back (from
// the second page on), the page dots and Next or Done.
static void setup_window()
{
    static bool drives_asked; // read now, so the footage page has them when it comes
    if (!drives_asked) {
        drives_asked = true;
        setup_drives_refresh();
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(kit_px(28), kit_px(24)));
    ImGui::BeginChild("##setup", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleVar();
    f32 fh = ImGui::GetFrameHeight(), bar_h = fh + dp(16);
    ImVec2 avail = ImGui::GetContentRegionAvail();
    ImGui::BeginChild("##setuppage", ImVec2(0, fmaxf(avail.y - bar_h, fh)), 0, 0);
    ImVec2 top = ImGui::GetCursorScreenPos();
    f32 w = fminf(avail.x, dp(640)), x0 = floorf(top.x + (avail.x - w) / 2), x1 = x0 + w;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    // The page is as tall as what it draws, so it scrolls only when that doesn't fit; Sharing also counts the room it
    // keeps for its sign-in's status
    const f32 PAIR_H = dp(68);
    f32 y = top.y + dp(28), bottom = y;
    if (g_setup_key_listen && g_setup_page != SETUP_WELCOME) setup_key_listen_end();
    i32 page = g_setup_page, vtx0 = dl->VtxBuffer.Size;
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

    f32 bw = dp(120), by = floorf(ImGui::GetCursorScreenPos().y + dp(8));
    dl = ImGui::GetWindowDrawList();
    ImGui::SetCursorScreenPos(ImVec2(x0, by));
    if (page > 0 && kit_button("Back##setupback", KIT_SECONDARY, ImVec2(bw, 0))) g_setup_page = page - 1;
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
    ImGui::EndChild();
}
