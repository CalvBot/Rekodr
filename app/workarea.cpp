// What the Timeline and the editor share on their tracks. The work area is the part shown, picked on the bar over
// the whole; the selected region is the in and out, on the ruler. Also the playhead, the time pill, and Shift's
// scaling around the playhead (of the work area from the bar's ends, of the selected region from its ends). Both
// draw and handle them alike; times are each caller's own units, passed as f64.

// The sizes both use
static f32 wa_ruler_h() { return kit_px(28); }
static f32 wa_viewbar_h() { return kit_px(10); }
static f32 wa_grab() { return kit_px(7); } // how near an end of the in and out the mouse takes hold of it

// A text in a pill centred on x, kept between lo and hi
static void wa_pill(ImDrawList *dl, f32 x, f32 y, f32 lo, f32 hi, const char *text, ImU32 bg, ImU32 fg)
{
    ImVec2 ts = ImGui::CalcTextSize(text);
    f32 px = kit_px(7), py = kit_px(2);
    f32 w = ts.x + 2 * px, h = ts.y + 2 * py;
    f32 a = x - w / 2;
    if (a + w > hi) a = hi - w;
    if (a < lo) a = lo;
    dl->AddRectFilled(ImVec2(a, y), ImVec2(a + w, y + h), bg, h / 2);
    dl->AddText(ImVec2(floorf(a + px), floorf(y + py)), fg, text);
}

// The colour of the in and out, and of them lit
static const u32 WA_INOUT = 0xd6d6d6, WA_INOUT_HOT = COL_WHITE;

// A line's width at this scale, in whole pixels: one, two from 175%
static f32 wa_line_w() { return kit_px(1) >= 1.75f ? 2.0f : 1.0f; }

// The first pixel column of a line w wide drawn on x; the playhead and the in and out all sit by it
static f32 wa_line_left(f32 x, f32 w) { return floorf(x - (w - 1) / 2); }

// The work area bar: the whole, with the window on the work area (grips at its ends, never past the bar's), the in
// and out faintly (sa >= sz for none) and the playhead. The bar's, the window's and the in and out's edges are on
// whole pixels.
static void wa_draw_viewbar(ImDrawList *dl, f32 x0, f32 x1, f32 y, f32 wa, f32 wb, bool hot, f32 sa, f32 sz, f32 px)
{
    f32 s = kit_px(1), h = wa_viewbar_h(), r = h / 2;
    x0 = floorf(x0), x1 = floorf(x1), y = floorf(y);
    f32 y1 = y + floorf(h);
    dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y1), col32(COL_PANEL2), r);
    if (sz > sa) {
        sa = floorf(ImClamp(sa, x0, x1));
        sz = floorf(ImClamp(sz, x0, x1));
        dl->AddRectFilled(ImVec2(sa, y), ImVec2(ImMax(sz, sa + 1 * s), y1), col32(COL_WHITE, 0.3f));
    }
    // The window stays on the bar, wide enough for its two grips
    wa = ImClamp(wa, x0, x1), wb = ImClamp(wb, x0, x1);
    if (wb - wa < 14 * s) {
        f32 m = ImClamp((wa + wb) / 2, x0 + 7 * s, x1 - 7 * s);
        wa = m - 7 * s;
        wb = m + 7 * s;
    }
    wa = floorf(wa), wb = floorf(wb);
    dl->AddRectFilled(ImVec2(wa, y), ImVec2(wb, y1), hot ? col32(COL_TEXT, 0.55f) : col32(COL_DIM), r);
    f32 grips[2] = {wa + 4 * s, wb - 4 * s};
    for (f32 gx : grips)
        dl->AddLine(ImVec2(floorf(gx) + 0.5f, y + 2.5f * s), ImVec2(floorf(gx) + 0.5f, y1 - 2.5f * s), IM_COL32(255, 255, 255, 190), 1.5f * s);
    px = ImClamp(px, x0, x1);
    dl->AddRectFilled(ImVec2(px - 1 * s, y), ImVec2(px + 1 * s, y1), IM_COL32(255, 255, 255, 230));
}

// Where the band of the in and out sits, on a ruler from y_ruler
static f32 wa_band_y(f32 y_ruler) { return floorf(y_ruler + wa_ruler_h() - kit_px(6)); }

// The in and out: a tint over the tracks between them, a band along the ruler's foot, and a handle on each end, lit
// while held or under the mouse. In light grey, so the playhead is the one thing in the accent. The tint and the ends'
// lines run from y_tracks to y_bottom. Everything sits on whole pixels: each end's line in the pixel columns under
// its x, the handle centred on it, its two grips one line wide at the same distance either side.
static void wa_draw_inout(ImDrawList *dl, f32 xa, f32 xb, f32 y_ruler, f32 y_tracks, f32 y_bottom, bool hot_in, bool hot_out)
{
    f32 s = kit_px(1), y_band = wa_band_y(y_ruler), lw = ImMax(wa_line_w(), floorf(2 * s)), gw = wa_line_w();
    f32 la = wa_line_left(xa, lw), lb = wa_line_left(xb, lw);
    f32 yt = floorf(y_tracks), yb = floorf(y_bottom);
    dl->AddRectFilled(ImVec2(la, yt), ImVec2(lb + lw, yb), col32(COL_WHITE, 0.07f));
    dl->AddRectFilled(ImVec2(la, y_band), ImVec2(lb + lw, y_band + floorf(4 * s)), col32(WA_INOUT));
    f32 hw = floorf(5 * s), hy = y_band + floorf(2 * s), hh = floorf(11 * s), gh = floorf(5 * s);
    f32 gap = floorf(1.5f * s); // between the line's columns and each grip
    for (i32 k = 0; k < 2; k++) {
        f32 left = k ? lb : la;
        ImU32 col = col32((k ? hot_out : hot_in) ? WA_INOUT_HOT : WA_INOUT);
        dl->AddRectFilled(ImVec2(left, y_band), ImVec2(left + lw, yb), col);
        dl->AddRectFilled(ImVec2(left - hw, hy - hh), ImVec2(left + lw + hw, hy + hh), col, floorf(4 * s));
        ImU32 grip = col32(0x000000, 0.45f);
        f32 ga = left - gap - gw, gb = left + lw + gap;
        dl->AddRectFilled(ImVec2(ga, hy - gh), ImVec2(ga + gw, hy + gh), grip);
        dl->AddRectFilled(ImVec2(gb, hy - gh), ImVec2(gb + gw, hy + gh), grip);
    }
}

// The playhead: a line down from y_tracks with a head over it, a tab coming to a point on the line; in the accent, or
// red while the Timeline is live. Everything sits on whole pixels: the line one pixel wide (two from 175% scale), in
// the pixel column under x, and the head centred on it, so it stays sharp and doesn't shimmer as it moves.
// Play's glow (play_pulse_draw, `pulse` from play_pulse) around the playhead wa_draw_playhead draws with the same
// x, y_tracks and y_bottom: around its line and around its head. Drawn before it, under it.
static void wa_draw_playhead_pulse(ImDrawList *dl, f32 x, f32 y_tracks, f32 y_bottom, f32 pulse)
{
    f32 s = kit_px(1), lw = wa_line_w(), left = wa_line_left(x, lw), mid = left + lw / 2;
    f32 hw = floorf(5 * s) + lw / 2, body = floorf(y_tracks - 3 * s) - floorf(4 * s);
    play_pulse_draw(dl, ImVec2(left, y_tracks), ImVec2(left + lw, y_bottom), lw / 2, pulse);
    play_pulse_draw(dl, ImVec2(mid - hw, body - floorf(7 * s)), ImVec2(mid + hw, body), floorf(2 * s), pulse);
}

static void wa_draw_playhead(ImDrawList *dl, f32 x, f32 y_tracks, f32 y_bottom, u32 rgb = COL_ACCENT)
{
    f32 s = kit_px(1);
    ImU32 col = col32(rgb);
    f32 lw = wa_line_w(), left = wa_line_left(x, lw), mid = left + lw / 2;
    f32 tip = floorf(y_tracks - 3 * s), body = tip - floorf(4 * s), top = body - floorf(7 * s);
    f32 hw = floorf(5 * s) + lw / 2;
    dl->AddRectFilled(ImVec2(left, tip), ImVec2(left + lw, floorf(y_bottom)), col);
    dl->AddRectFilled(ImVec2(mid - hw, top), ImVec2(mid + hw, body), col, floorf(2 * s), ImDrawFlags_RoundCornersTop);
    dl->AddTriangleFilled(ImVec2(mid - hw, body), ImVec2(mid + hw, body), ImVec2(mid, tip + 1), col);
}

// Shift on an end of the work area: both ends scale around the playhead p, the other end moving in proportion, so the
// playhead keeps its place relative to them (inside or not). in0 and out0 are the ends as the drag began, t
// where the dragged end goes; neither end leaves [lo, hi] and they stay least apart. False when the dragged end is
// on the playhead, where there is nothing to scale by.
static bool wa_scale(f64 p, f64 in0, f64 out0, bool in, f64 t, f64 lo, f64 hi, f64 least, f64 *in_to, f64 *out_to)
{
    f64 a = in0 - p, z = out0 - p; // the ends from the playhead, signed
    if ((in ? a : z) == 0 || z <= a) return false;
    f64 f = (t - p) / (in ? a : z);
    f64 fewest = least / (z - a), most = 1e300;
    f64 ends[2] = {a, z};
    for (f64 e : ends) {
        if (e < 0) most = ImMin(most, (p - lo) / -e);
        if (e > 0) most = ImMin(most, (hi - p) / e);
    }
    f = f > most ? most : f < fewest ? fewest : f;
    *in_to = p + a * f;
    *out_to = p + z * f;
    return true;
}

// A drag on a view bar to t: grab 1 moves the view's start, 2 its end, 3 the whole view (grab_span long). The view
// stays between lo and hi, so neither end goes past the bar, an end that isn't held stays where it is, and the view
// is at least `least` long.
static void wa_bar_drag(i32 grab, f64 t, f64 lo, f64 hi, f64 least, f64 grab_span, f64 *from, f64 *to)
{
    if (grab == 1) {
        if (t < lo) t = lo;
        if (t > *to - least) t = *to - least;
        *from = t;
    } else if (grab == 2) {
        if (t > hi) t = hi;
        if (t < *from + least) t = *from + least;
        *to = t;
    } else {
        if (t + grab_span > hi) t = hi - grab_span;
        if (t < lo) t = lo;
        *from = t;
        *to = t + grab_span;
    }
}

// What a view bar keeps from its press for the drag
struct WaBarHold { i32 grab; f64 off, from, to, play, lo, hi; };

// What a view bar did this frame: hot (under the mouse or held), pressed, moved the view, double-clicked
struct WaBarIo { bool hot, pressed, moved, all; };

// A view bar's input over x0..x1 at y, h tall: the axis lo..hi, with a window on the view *from..*to as drawn. Drag
// the window to pan, either end to zoom (with `shift_zoom`, Shift scales the view around `play`, which keeps its
// place on screen), beside it to bring it there and hold it. While it's dragged lo and hi stay as they were at the
// press (wa_bar_drag). A double-click asks for everything (`all`); the caller shows it. *from and *to change only
// when `moved`; the caller keeps the view in its own limits after. Draw it with wa_draw_viewbar.
static WaBarIo wa_view_bar(const char *id, WaBarHold *hold, f32 x0, f32 x1, f32 y, f32 h, f64 lo, f64 hi, f64 least,
                           f64 play, bool shift_zoom, f64 *from, f64 *to)
{
    WaBarIo io = {};
    ImGuiIO &g = ImGui::GetIO();
    f32 s = kit_px(1), bw = x1 - x0, mx = g.MousePos.x;
    ImGui::SetCursorScreenPos(ImVec2(x0, y - 4 * s));
    ImGui::InvisibleButton(id, ImVec2(bw, h + 8 * s));
    bool active = ImGui::IsItemActive();
    io.hot = ImGui::IsItemHovered() || active;
    if (active && hold->grab) lo = hold->lo, hi = hold->hi; // still for the whole drag
    f64 whole = hi - lo;
    if (bw <= 0 || whole <= 0) return io;
    auto bx = [&](f64 t) { return x0 + (f32)((t - lo) / whole * bw); };
    auto bt = [&](f32 x) { return lo + (f64)(x - x0) / bw * whole; };
    // The window as drawn: on the bar, at least wide enough for its two grips
    f32 wa = ImClamp(bx(*from), x0, x1), wb = ImClamp(bx(*to), x0, x1);
    if (wb - wa < 14 * s) {
        f32 m = ImClamp((wa + wb) / 2, x0 + 7 * s, x1 - 7 * s);
        wa = m - 7 * s;
        wb = m + 7 * s;
    }
    i32 over = fabsf(mx - wa) <= 7 * s && mx < (wa + wb) / 2 ? 1
               : fabsf(mx - wb) <= 7 * s                  ? 2
               : mx > wa && mx < wb                       ? 3
                                                          : 0;
    if (ImGui::IsItemActivated()) {
        io.pressed = true;
        *hold = {over, 0, *from, *to, play, lo, hi};
        if (!over) { // beside the window: it comes here and is held
            f64 span = *to - *from;
            wa_bar_drag(3, bt(mx) - span / 2, lo, hi, least, span, from, to);
            hold->grab = 3;
            hold->from = *from, hold->to = *to;
            io.moved = true;
        }
        hold->off = bt(mx) - (hold->grab == 2 ? *to : *from);
    } else if (active && hold->grab && ImGui::IsMousePosValid()) {
        f64 t = bt(mx) - hold->off, a, z;
        if ((hold->grab == 1 || hold->grab == 2) && shift_zoom && g.KeyShift &&
            wa_scale(hold->play, hold->from, hold->to, hold->grab == 1, t, lo, hi, least, &a, &z)) {
            *from = a, *to = z;
        } else {
            wa_bar_drag(hold->grab, t, lo, hi, least, hold->to - hold->from, from, to);
        }
        io.moved = true;
    }
    if (ImGui::IsItemDeactivated()) hold->grab = 0;
    io.all = io.hot && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
    if ((io.hot && !active && (over == 1 || over == 2)) || (active && (hold->grab == 1 || hold->grab == 2)))
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    return io;
}

// The keys the Timeline and both editors share, each one's job the same in all three: In (I or Q), Out (O or E),
// Play (Space), Play In to Out (Shift+Space), Mute (M) and Home. None of them with Ctrl. The \ zoom keys come in
// through g_tl_backslash.
enum WaKey { WA_KEY_IN, WA_KEY_OUT, WA_KEY_PLAY, WA_KEY_PLAY_RANGE, WA_KEY_MUTE, WA_KEY_HOME };
struct WaKeyDef {
    ImGuiKey key;
    i32      shift; // 0 either way, 1 without Shift, 2 with it
    WaKey    act;
};
static const WaKeyDef WA_KEYS[] = {
    {ImGuiKey_I, 0, WA_KEY_IN},       {ImGuiKey_Q, 0, WA_KEY_IN},           {ImGuiKey_O, 0, WA_KEY_OUT},
    {ImGuiKey_E, 0, WA_KEY_OUT},      {ImGuiKey_Space, 1, WA_KEY_PLAY},     {ImGuiKey_Space, 2, WA_KEY_PLAY_RANGE},
    {ImGuiKey_M, 0, WA_KEY_MUTE},     {ImGuiKey_Home, 0, WA_KEY_HOME},
};

// Whether a key for `act` was pressed this frame (WA_KEYS)
static bool wa_key(WaKey act)
{
    ImGuiIO &io = ImGui::GetIO();
    if (io.KeyCtrl) return false;
    for (const WaKeyDef &k : WA_KEYS)
        if (k.act == act && (!k.shift || (k.shift == 2) == io.KeyShift) && ImGui::IsKeyPressed(k.key, false))
            return true;
    return false;
}

// Pin active (timeline_pin): only the sound lanes with sound in the view show, in their own order; the rest have no
// lane and no name. On the Timeline and in the Simple editor.
static const f32 WA_PIN_LEVEL = 0.02f; // the loudest peak a lane needs in the view to have sound

// The lanes' places: each lane with sound (`loud[k]`) in lane order, the rest hidden (-1). Returns how many show.
static i32 wa_pin_order(const bool *loud, i32 lanes, i8 *pos)
{
    i32 n = 0;
    for (i32 k = 0; k < lanes; k++) pos[k] = loud[k] ? (i8)n++ : (i8)-1;
    return n;
}

// Sound lanes' places and height as drawn, easing to the layout's (pos, from wa_pin_order, and the lane height) over
// about 3 * WA_LANE_EASE_S: a lane that comes in opens in its place while the lanes below it move down by as much,
// on the same curve, so none overlap and none jumps; one that goes leaves the rest to move up. `open`: how much of a
// lane's height shows, from its top. Each lane's state goes with its name (`key`), so a row that comes in between
// others moves the ones after it in the list without their places jumping. The Timeline and the Simple editor each
// keep their own.
static const f32 WA_LANE_EASE_S = 0.05f;
struct WaLanes {
    f32  place[64], open[64], h;
    bool on[64];
    char key[64][64];
    i32  frame, lanes;
    bool summed;
};

// Each frame once the layout is known: the places drawn take a step toward it. Lanes just shown, another grouping
// (`summed`) and a height picked with Shift+wheel take theirs at once. key(k): lane k's name, the same while it stays.
template <typename Key>
static void wa_lanes_ease(WaLanes &e, const i8 *pos, i32 lanes, bool summed, f32 line_h, bool at_once, Key key)
{
    if (lanes > COUNT(e.place)) lanes = COUNT(e.place);
    at_once |= e.frame != ImGui::GetFrameCount() - 1 || e.summed != summed;
    bool same = !at_once && e.lanes == lanes;
    for (i32 i = 0; same && i < lanes; i++) same = !strcmp(e.key[i], key(i));
    if (!same) { // the lanes came, went or moved in the list: each takes the state it had under its name
        static f32 place[64], open[64];
        static bool on[64];
        for (i32 i = 0; i < lanes; i++) {
            on[i] = false;
            for (i32 j = 0; !at_once && j < e.lanes; j++)
                if (!strcmp(e.key[j], key(i))) {
                    place[i] = e.place[j], open[i] = e.open[j], on[i] = e.on[j];
                    break;
                }
        }
        for (i32 i = 0; i < lanes; i++) {
            e.place[i] = place[i], e.open[i] = open[i], e.on[i] = on[i];
            str_set(e.key[i], key(i));
        }
    }
    e.frame = ImGui::GetFrameCount(), e.lanes = lanes, e.summed = summed;
    f32 k = at_once ? 1 : 1 - expf(-ImGui::GetIO().DeltaTime / WA_LANE_EASE_S);
    bool moving = false;
    auto step = [&](f32 *v, f32 to, f32 close) {
        *v += (to - *v) * k;
        if (fabsf(to - *v) < close) *v = to;
        else moving = true;
    };
    step(&e.h, line_h, 0.5f);
    for (i32 i = 0; i < lanes; i++) {
        if (pos[i] < 0) {
            e.on[i] = false;
            continue;
        }
        if (!e.on[i]) { // a lane given a place opens there
            e.on[i] = true;
            e.place[i] = pos[i];
            e.open[i] = at_once ? 1.f : 0.f;
        }
        step(&e.place[i], pos[i], 0.01f);
        step(&e.open[i], 1, 0.01f);
    }
    if (moving) ui_wake(2);
}
