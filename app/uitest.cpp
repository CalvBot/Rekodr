// Scripted UI tests, in a test copy (REKODR_HOME) only. `rekodr.exe uitest <script>` runs a script in the running
// copy: it moves and clicks the copy's own mouse through ImGui's input queue (the real mouse and keyboard are never
// used, and the window needn't have focus), waits for what should follow, and logs each check as
// "uitest: ok <what>" or "uitest: FAIL <what>", then "uitest: done <script>: <n> ok, <m> failed". uitest.ps1 starts a
// copy over a copy of the buffer, runs the scripts and reads the log.
//
// The drawing code names what a script clicks (uit_target: a menu item by its label, the Timeline's "Video" name
// and Play, and the video row to drag on) and counts what it shows (g_uit_seen: the colour strip, the video row's
// frames, the preview's source and its frame), while a script runs.

enum UitOp : u8 { UIT_CLICK, UIT_RCLICK, UIT_DRAG, UIT_WAIT, UIT_DO, UIT_END };

struct UitStep {
    UitOp       op;
    const char *target; // UIT_CLICK, UIT_RCLICK, UIT_DRAG: the target clicked or dragged on
    bool (*until)();    // UIT_WAIT: what should come
    const char *what;   // UIT_WAIT: the check's name in the log
    i32         ms;     // UIT_WAIT: how long it may take; UIT_DRAG: how long the drag takes (0: a click)
    void (*run)();      // UIT_DO: what's done
    f64 from_s, to_s;   // UIT_DRAG on the Timeline: from and to, in seconds before the newest footage
};

struct UitTarget {
    char   name[48];
    ImVec2 a, z;
    u32    frame;
};

// What the last frame drawn showed, counted while a script runs
struct UitSeen {
    i32 colour_steps;  // the Timeline's colour strip: steps drawn with a colour
    i32 thumbs;        // the Timeline's video row: frames drawn
    u8  preview;       // the Timeline's preview showed: 0 nothing, 1 a still frame, 2 the playing video, 3 live
    u32 player_frames; // the playing video's frames shown so far, with preview 2
    i64 frame_key;     // the still frame's key (tl_frame_store: odd for an exact frame), 0 with none
    i64 want_key;      // the key the preview asked for
};
static UitSeen g_uit_seen, g_uit_seen_last;

static struct {
    bool           on;
    char           script[32];
    const UitStep *steps;
    i32            step, ok, failed;
    u64            step_ms;
    u32            frame;
    UitTarget      targets[32];
    i32            target_count;
    i32            press;  // a click under way: the frames left of it (move, down, up)
    i32            button; // its button
    ImVec2         at;     // where
    i32            drag;   // a drag under way: 1 the mouse at its start, 2 down, 3 moving, 4 up
    u64            drag_t0;
} g_uit;

// Names what's drawn from a to z, for a script to click
static void uit_target(const char *name, ImVec2 a, ImVec2 z)
{
    if (!g_uit.on) return;
    UitTarget *t = 0;
    for (i32 i = 0; i < g_uit.target_count && !t; i++)
        if (!strcmp(g_uit.targets[i].name, name)) t = &g_uit.targets[i];
    if (!t && g_uit.target_count < COUNT(g_uit.targets)) t = &g_uit.targets[g_uit.target_count++];
    if (!t) return;
    str_set(t->name, name);
    t->a = a, t->z = z, t->frame = g_uit.frame;
}

// The target drawn in the last frame, or 0
static const UitTarget *uit_find(const char *name)
{
    for (i32 i = 0; i < g_uit.target_count; i++) {
        const UitTarget &t = g_uit.targets[i];
        if (!strcmp(t.name, name) && t.frame + 1 >= g_uit.frame) return &t;
    }
    return 0;
}

static void uit_check(bool ok, const char *what)
{
    (ok ? g_uit.ok : g_uit.failed)++;
    log_line("uitest: %s %s", ok ? "ok" : "FAIL", what);
}

static void uit_next()
{
    g_uit.step++;
    g_uit.step_ms = GetTickCount64();
}

// Play, measured from a press (uit_measure_start) for UIT_MEASURE_MS of playing: how long until the playing video
// shows, the longest gap between its new frames, the gaps over 100 ms, and the frames drawn after it showed that
// weren't the playing video (a still frame or nothing: a visible switch).
static const u64 UIT_MEASURE_MS = 12000;
static struct {
    bool on, shown;
    u64  t0, first_ms, last_ms, max_gap, there_ms;
    u32  frames;
    i32  gaps, switches;
    i64  target_us; // a jump: where to; there_ms is when the playing video got there
} g_uit_play;

static void uit_measure_start()
{
    g_uit_play = {};
    g_uit_play.on = true;
    g_uit_play.t0 = GetTickCount64();
}

// Each frame while measuring: what the last frame drawn showed
static void uit_measure_frame()
{
    if (!g_uit_play.on) return;
    u64 ms = GetTickCount64();
    const UitSeen &s = g_uit_seen_last;
    if (s.preview == 2 && s.player_frames != g_uit_play.frames) {
        if (!g_uit_play.shown) {
            g_uit_play.shown = true;
            g_uit_play.first_ms = ms - g_uit_play.t0;
        } else {
            u64 gap = ms - g_uit_play.last_ms;
            if (gap > g_uit_play.max_gap) g_uit_play.max_gap = gap;
            if (gap > 100) g_uit_play.gaps++;
        }
        g_uit_play.frames = s.player_frames;
        g_uit_play.last_ms = ms;
        const Timeline &tl = g_app.timeline;
        if (g_uit_play.target_us && !g_uit_play.there_ms && !tl.jump_us && tl.playhead_us >= g_uit_play.target_us &&
            tl.playhead_us < g_uit_play.target_us + 2 * 1000000LL)
            g_uit_play.there_ms = ms - g_uit_play.t0;
    } else if (g_uit_play.shown && s.preview != 2) {
        g_uit_play.switches++;
    }
}

static bool uit_measure_done()
{
    u64 ms = GetTickCount64() - g_uit_play.t0;
    return g_uit_play.shown ? ms >= g_uit_play.first_ms + UIT_MEASURE_MS : ms >= 5000;
}

// The measure's checks, `what` naming the Play measured
static void uit_measure_report(const char *what)
{
    g_uit_play.on = false;
    char line[160];
    if (!g_uit_play.shown) {
        snprintf(line, sizeof line, "%s: the playing video shows (it didn't in 5 s)", what);
        uit_check(false, line);
        return;
    }
    log_line("uitest: %s: first frame %llu ms, longest gap %llu ms, %d gaps over 100 ms, %d frames not the video",
             what, g_uit_play.first_ms, g_uit_play.max_gap, g_uit_play.gaps, g_uit_play.switches);
    snprintf(line, sizeof line, "%s: first frame within 1000 ms (%llu)", what, g_uit_play.first_ms);
    uit_check(g_uit_play.first_ms <= 1000, line);
    snprintf(line, sizeof line, "%s: no gap over 150 ms (%llu)", what, g_uit_play.max_gap);
    uit_check(g_uit_play.max_gap <= 150, line);
    snprintf(line, sizeof line, "%s: no switch away from the video (%d frames)", what, g_uit_play.switches);
    uit_check(!g_uit_play.switches, line);
    if (g_uit_play.target_us) {
        snprintf(line, sizeof line, "%s: the video is at the new spot within 1000 ms (%llu)", what,
                 g_uit_play.there_ms);
        uit_check(g_uit_play.there_ms && g_uit_play.there_ms <= 1000, line);
    }
}

// A playhead drag or click on the Timeline, measured from the press: the still frames shown while the mouse was
// down (each new one counted), the first of them, the longest the window went without drawing, and how long after
// the release the exact frame at the playhead showed.
static struct {
    bool on, down;
    u64  t_down, t_up, last_draw, first_ms, max_draw_gap, exact_ms; // exact_ms: 1 + the time, 0 not yet
    i64  key;
    i32  frames;
} g_uit_scrub;

static void uit_scrub_frame()
{
    if (!g_uit_scrub.on) return;
    u64 ms = GetTickCount64();
    if (g_uit_scrub.down && g_uit_scrub.last_draw && ms - g_uit_scrub.last_draw > g_uit_scrub.max_draw_gap)
        g_uit_scrub.max_draw_gap = ms - g_uit_scrub.last_draw;
    g_uit_scrub.last_draw = ms;
    i64 key = g_uit_seen_last.frame_key;
    if (g_uit_scrub.down && key && key != g_uit_scrub.key) {
        g_uit_scrub.frames++;
        if (!g_uit_scrub.first_ms) g_uit_scrub.first_ms = ms - g_uit_scrub.t_down;
    }
    g_uit_scrub.key = key;
    if (!g_uit_scrub.down && g_uit_scrub.t_up && !g_uit_scrub.exact_ms && (key & 1) &&
        key == g_uit_seen_last.want_key)
        g_uit_scrub.exact_ms = ms - g_uit_scrub.t_up + 1;
}

static bool uit_scrub_exact() { return g_uit_scrub.exact_ms > 0; }

// The checks of the drag or click just made: `drag_ms` long (0: a click), named `what`
static void uit_scrub_report(const char *what, i32 drag_ms)
{
    char line[160];
    f64 fps = drag_ms ? g_uit_scrub.frames * 1000.0 / drag_ms : 0;
    u64 exact = g_uit_scrub.exact_ms ? g_uit_scrub.exact_ms - 1 : 0;
    log_line("uitest: %s: %d frames while dragging (%.1f /s), the first %llu ms after the press, the window drawn at "
             "least every %llu ms, the exact frame %llu ms after the release",
             what, g_uit_scrub.frames, fps, g_uit_scrub.first_ms, g_uit_scrub.max_draw_gap, exact);
    if (drag_ms) {
        snprintf(line, sizeof line, "%s: 3 or more new frames a second while dragging (%.1f)", what, fps);
        uit_check(fps >= 3, line);
        snprintf(line, sizeof line, "%s: the first new frame within 500 ms of the press (%llu)", what,
                 g_uit_scrub.first_ms);
        uit_check(g_uit_scrub.first_ms && g_uit_scrub.first_ms <= 500, line);
        snprintf(line, sizeof line, "%s: the window drew at least every 100 ms while dragging (%llu)", what,
                 g_uit_scrub.max_draw_gap);
        uit_check(g_uit_scrub.max_draw_gap <= 100, line);
    }
    snprintf(line, sizeof line, "%s: the exact frame within 1000 ms of the release (%llu)", what, exact);
    uit_check(g_uit_scrub.exact_ms && exact <= 1000, line);
    g_uit_scrub = {};
}

// The view on the newest 5 minutes, still
static void uit_scrub_view()
{
    Timeline &tl = g_app.timeline;
    if (!tl.idx || !tl.idx->seg_count) return;
    tl.follow = false;
    tl.view_span_us = 5 * 60 * 1000000LL;
    tl.view_end_us = tl.idx->newest_us;
}
static void uit_fast_report() { uit_scrub_report("a fast drag (4 minutes in 2 s)", 2000); }
static void uit_slow_report() { uit_scrub_report("a slow drag (10 s in 4 s)", 4000); }
static void uit_click_report() { uit_scrub_report("a click part way into a segment", 0); }

// The playhead a minute before the newest footage, still, with it in view
static void uit_play_place()
{
    Timeline &tl = g_app.timeline;
    if (!tl.idx || !tl.idx->seg_count) {
        uit_check(false, "the Timeline has footage to play");
        return;
    }
    tl.follow = false;
    tl.playhead_us = tl.idx->newest_us - 60 * 1000000LL;
    tl.view_span_us = 5 * 60 * 1000000LL;
    tl.view_end_us = tl.idx->newest_us + 10 * 1000000LL;
}
static bool uit_timeline_ready() { return g_app.timeline.idx && g_app.timeline.idx->seg_count > 0; }
static void uit_play_report() { uit_measure_report("Play"); }
// While playing, the playhead moved 20 s on, as a click there does: Play goes on from there
static void uit_play_jump()
{
    g_app.timeline.playhead_us += 20 * 1000000LL;
    uit_measure_start();
    g_uit_play.target_us = g_app.timeline.playhead_us;
}
static void uit_jump_report() { uit_measure_report("a click 20 s on while playing"); }
static void uit_scrub_play_report() { uit_measure_report("Play after scrubbing"); }

static const UitStep UIT_PLAY[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_play_place},
    {UIT_CLICK, "Play"},
    {UIT_DO, 0, 0, 0, 0, uit_measure_start},
    {UIT_WAIT, 0, uit_measure_done, "Play was measured", 30000},
    {UIT_DO, 0, 0, 0, 0, uit_play_report},
    {UIT_DO, 0, 0, 0, 0, uit_play_jump},
    {UIT_WAIT, 0, uit_measure_done, "the jump was measured", 30000},
    {UIT_DO, 0, 0, 0, 0, uit_jump_report},
    {UIT_END},
};

// Playhead drags on the video row, fast and slow, and a click, each to its exact frame; then Play
static const UitStep UIT_SCRUB[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_scrub_view},
    {UIT_DRAG, "Video row", 0, 0, 2000, 0, 280, 40},
    {UIT_WAIT, 0, uit_scrub_exact, "the exact frame shows after a fast drag", 5000},
    {UIT_DO, 0, 0, 0, 0, uit_fast_report},
    {UIT_DRAG, "Video row", 0, 0, 4000, 0, 150, 140},
    {UIT_WAIT, 0, uit_scrub_exact, "the exact frame shows after a slow drag", 5000},
    {UIT_DO, 0, 0, 0, 0, uit_slow_report},
    {UIT_DRAG, "Video row", 0, 0, 0, 0, 100.7, 100.7},
    {UIT_WAIT, 0, uit_scrub_exact, "the exact frame shows after a click", 5000},
    {UIT_DO, 0, 0, 0, 0, uit_click_report},
    {UIT_CLICK, "Play"},
    {UIT_DO, 0, 0, 0, 0, uit_measure_start},
    {UIT_WAIT, 0, uit_measure_done, "Play after scrubbing was measured", 30000},
    {UIT_DO, 0, 0, 0, 0, uit_scrub_play_report},
    {UIT_END},
};

// The view on the newest 2 minutes, where the video row shows frames
static void uit_view_close()
{
    Timeline &tl = g_app.timeline;
    if (!tl.idx || !tl.idx->seg_count) return;
    tl.follow = false;
    tl.view_span_us = 120 * 1000000LL;
    tl.view_end_us = tl.idx->newest_us;
}

// The video row's style menu: each pick shows, and the last (colours) is kept for uitest video-style-kept
static bool uit_colours_shown() { return g_app.config.timeline_colours && g_uit_seen_last.colour_steps > 0; }
static bool uit_thumbs_shown() { return !g_app.config.timeline_colours && g_uit_seen_last.thumbs > 0; }
static bool uit_colours_kept() { return g_app.config.timeline_colours; }
static bool uit_video_menu_open() { return uit_find("Prominent colours") && uit_find("Thumbnails"); }

static const UitStep UIT_VIDEO_STYLE[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_view_close},
    {UIT_RCLICK, "Video"},
    {UIT_WAIT, 0, uit_video_menu_open, "a right-click on Video opens Thumbnails / Prominent colours", 3000},
    {UIT_CLICK, "Prominent colours"},
    {UIT_WAIT, 0, uit_colours_shown, "Prominent colours shows the colour strip", 60000},
    {UIT_RCLICK, "Video"},
    {UIT_CLICK, "Thumbnails"},
    {UIT_WAIT, 0, uit_thumbs_shown, "Thumbnails shows frames", 30000},
    {UIT_RCLICK, "Video"},
    {UIT_CLICK, "Prominent colours"},
    {UIT_WAIT, 0, uit_colours_shown, "Prominent colours shows the colour strip again", 60000},
    {UIT_END},
};
static const UitStep UIT_VIDEO_STYLE_KEPT[] = {
    {UIT_WAIT, 0, uit_colours_kept, "Prominent colours is still picked after a restart", 3000},
    {UIT_WAIT, 0, uit_colours_shown, "the colour strip shows after a restart", 60000},
    {UIT_END},
};

static const struct {
    const char    *name;
    const UitStep *steps;
} UIT_SCRIPTS[] = {
    {"video-style", UIT_VIDEO_STYLE},
    {"video-style-kept", UIT_VIDEO_STYLE_KEPT},
    {"play", UIT_PLAY},
    {"scrub", UIT_SCRUB},
};

// `uitest <script>`: starts it, in a test copy only
static void uit_start(const char *name)
{
    if (!is_test_copy()) return;
    for (const auto &s : UIT_SCRIPTS) {
        if (strcmp(s.name, name)) continue;
        g_uit = {};
        g_uit.on = true;
        str_set(g_uit.script, name);
        g_uit.steps = s.steps;
        g_uit.step_ms = GetTickCount64();
        log_line("uitest: start %s", name);
        ui_wake(2);
        return;
    }
    log_line("uitest: no script %s", name);
}

// Each frame, between the window's input and ImGui's frame: the script's next move. Frames keep coming while it
// runs.
static void uit_frame()
{
    if (!g_uit.on) return;
    g_uit.frame++;
    g_uit_seen_last = g_uit_seen;
    g_uit_seen = {};
    uit_measure_frame();
    uit_scrub_frame();
    ui_wake(2);
    ImGuiIO &io = ImGui::GetIO();
    if (g_uit.press) { // a click: the mouse there, the button down, then up, a frame each
        if (g_uit.press == 3) io.AddMousePosEvent(g_uit.at.x, g_uit.at.y);
        else io.AddMouseButtonEvent(g_uit.button, g_uit.press == 2);
        if (--g_uit.press == 0) uit_next();
        return;
    }
    const UitStep &s = g_uit.steps[g_uit.step];
    u64 waited = GetTickCount64() - g_uit.step_ms;
    if (g_uit.drag) { // a drag on the Timeline, from_s to to_s before the newest footage over s.ms: a move a frame
        const UitTarget *t = uit_find(s.target);
        const Timeline &tl = g_app.timeline;
        if (!t || !tl.idx) {
            uit_check(false, "the drag's target stayed there");
            g_uit.drag = 0;
            uit_next();
            return;
        }
        u64 ms = GetTickCount64();
        f64 k = g_uit.drag < 3 ? 0 : g_uit.drag == 4 || !s.ms ? 1 : ImMin((f64)(ms - g_uit.drag_t0) / s.ms, 1.0);
        f64 sec = s.from_s + (s.to_s - s.from_s) * k;
        i64 start = tl.view_end_us - tl.view_span_us, at = tl.idx->newest_us - (i64)(sec * 1000000);
        f32 x = t->a.x + (f32)((f64)(at - start) / (f64)tl.view_span_us * (t->z.x - t->a.x));
        io.AddMousePosEvent(x, floorf((t->a.y + t->z.y) / 2));
        if (g_uit.drag == 1) {
            g_uit.drag = 2;
        } else if (g_uit.drag == 2) {
            io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
            g_uit_scrub = {};
            g_uit_scrub.on = g_uit_scrub.down = true;
            g_uit_scrub.t_down = g_uit.drag_t0 = ms;
            g_uit.drag = 3;
        } else if (g_uit.drag == 3) {
            if (k >= 1) g_uit.drag = 4;
        } else {
            io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
            g_uit_scrub.down = false;
            g_uit_scrub.t_up = ms;
            g_uit.drag = 0;
            uit_next();
        }
        return;
    }
    char what[96];
    switch (s.op) {
    case UIT_CLICK:
    case UIT_RCLICK:
        if (const UitTarget *t = uit_find(s.target)) {
            g_uit.at = ImVec2(floorf((t->a.x + t->z.x) / 2), floorf((t->a.y + t->z.y) / 2));
            g_uit.button = s.op == UIT_RCLICK ? ImGuiMouseButton_Right : ImGuiMouseButton_Left;
            g_uit.press = 3;
        } else if (waited > 5000) {
            snprintf(what, sizeof what, "%s is there to click", s.target);
            uit_check(false, what);
            uit_next();
        }
        break;
    case UIT_DRAG:
        if (uit_find(s.target)) {
            g_uit.drag = 1;
        } else if (waited > 5000) {
            snprintf(what, sizeof what, "%s is there to drag", s.target);
            uit_check(false, what);
            uit_next();
        }
        break;
    case UIT_WAIT:
        if (s.until()) {
            uit_check(true, s.what);
            uit_next();
        } else if (waited > (u64)s.ms) {
            uit_check(false, s.what);
            uit_next();
        }
        break;
    case UIT_DO:
        s.run();
        uit_next();
        break;
    case UIT_END:
        log_line("uitest: done %s: %d ok, %d failed", g_uit.script, g_uit.ok, g_uit.failed);
        g_uit.on = false;
        break;
    }
}
