// Scripted UI tests, in a test copy (REKODR_HOME) only. `rekodr.exe uitest <script>` runs a script in the running
// copy: it moves and clicks the copy's own mouse through ImGui's input queue (the real mouse and keyboard are never
// used, and the window needn't have focus), waits for what should follow, and logs each check as
// "uitest: ok <what>" or "uitest: FAIL <what>", then "uitest: done <script>: <n> ok, <m> failed". uitest.ps1
// (in rekodr-dev) starts a copy over a copy of the buffer, runs the scripts and reads the log.
//
// The drawing code names what a script clicks (uit_target, uit_item: the kit's buttons, switches, pills and menu
// items by their labels, the list rows by their names, the Library's cards as "card 0", "card 1"... in the order
// drawn, the splitters, the Timeline's video row to drag on) and counts what it shows (g_uit_seen: the colour strip,
// the video row's frames, the preview's source and its frame), while a script runs.
//
// An input step given a name is timed, up to the UIT_SETTLE after it: how long from the input to the first frame
// that looks different, how long until it stops changing, and how smooth the frames were meanwhile. The log line is
// "uitest: time <name>: first <ms> ms, settled <ms> ms, <n> frames, <n> slow, longest <ms> ms, most work <ms> ms".
// A frame "looks different" when what ImGui draws changed: its vertices or its textures; a video texture's new
// picture alone doesn't count.

enum UitOp : u8 { UIT_CLICK, UIT_RCLICK, UIT_DCLICK, UIT_DRAG, UIT_SCRUB_DRAG, UIT_WHEEL, UIT_TYPE, UIT_KEY,
                  UIT_SETTLE, UIT_WAIT, UIT_DO, UIT_END };

struct UitStep {
    UitOp       op;
    const char *target; // the target clicked, dragged or wheeled over
    bool (*until)();    // UIT_WAIT: what should come
    const char *what;   // UIT_WAIT: the check's name in the log; an input step: its timing's name (0: untimed)
    i32         ms;     // UIT_WAIT, UIT_SETTLE: how long it may take; UIT_SCRUB_DRAG: the drag's length (0: a click)
    void (*run)();      // UIT_DO: what's done
    f32         dx, dy; // UIT_DRAG: how far; UIT_WHEEL: the wheel each frame (dy)
    i32         frames; // UIT_DRAG, UIT_WHEEL: over how many frames
    const char *text;   // UIT_TYPE: what's typed, "\n" as Enter
    ImGuiKey    key;    // UIT_KEY, with Ctrl when `dx` is 1
    f64 from_s, to_s;   // UIT_SCRUB_DRAG: from and to, in the target's time (UitTarget's t_a, t_z)
};

static constexpr UitStep uit_click(const char *t, const char *timed = 0) { return {UIT_CLICK, t, 0, timed}; }
static constexpr UitStep uit_rclick(const char *t, const char *timed = 0) { return {UIT_RCLICK, t, 0, timed}; }
static constexpr UitStep uit_dclick(const char *t, const char *timed = 0) { return {UIT_DCLICK, t, 0, timed}; }
static constexpr UitStep uit_drag(const char *t, f32 dx, f32 dy, i32 frames, const char *timed = 0)
{
    return {UIT_DRAG, t, 0, timed, 0, 0, dx, dy, frames};
}
static constexpr UitStep uit_scrub_drag(const char *t, i32 ms, f64 from_s, f64 to_s)
{
    return {UIT_SCRUB_DRAG, t, 0, 0, ms, 0, 0, 0, 0, 0, ImGuiKey_None, from_s, to_s};
}
static constexpr UitStep uit_wheel(const char *t, f32 per_frame, i32 frames, const char *timed)
{
    return {UIT_WHEEL, t, 0, timed, 0, 0, 0, per_frame, frames};
}
static constexpr UitStep uit_type(const char *text, const char *timed = 0)
{
    return {UIT_TYPE, 0, 0, timed, 0, 0, 0, 0, 0, text};
}
static constexpr UitStep uit_key(ImGuiKey k, const char *timed = 0, bool ctrl = false)
{
    return {UIT_KEY, 0, 0, timed, 0, 0, ctrl ? 1.f : 0.f, 0, 0, 0, k};
}
static constexpr UitStep uit_settle(i32 ms = 3000) { return {UIT_SETTLE, 0, 0, 0, ms}; }
static constexpr UitStep uit_wait(bool (*until)(), const char *what, i32 ms) { return {UIT_WAIT, 0, until, what, ms}; }
static constexpr UitStep uit_do(void (*run)()) { return {UIT_DO, 0, 0, 0, 0, run}; }

struct UitTarget {
    char   name[48];
    ImVec2 a, z;
    f64    t_a, t_z; // a target dragged on: the time at its left and right edges
    u32    frame;
};

// What the last frame drawn showed, counted while a script runs
struct UitSeen {
    i32 colour_steps;  // the Timeline's colour strip: steps drawn with a colour
    i32 thumbs;        // the Timeline's video row: frames drawn
    i32 wave_cols;     // the Timeline's waveform: columns drawn
    u8  preview;       // the Timeline's preview showed: 0 nothing, 1 a still frame, 2 the playing video, 3 live
    u32 player_frames; // the playing video's frames shown so far, with preview 2
    i64 av_us;         // Play's sound ahead of its picture shown, us
    i64 frame_key;     // the still frame's key (tl_frame_store: odd for an exact frame), 0 with none
    i64 want_key;      // the key the preview asked for
    bool dimmed;       // the still frame is dimmed, as while Play gets ready
    u64 picture;       // a player's picture: its scrub picture's number (above 1 << 32) or the engine's frames
    bool settled;      // and that's the engine's, at rest where it was put
    i64 foot_end;      // the Timeline's video row: where the footage drawn ends (now_us clock), 0 with none
    i64 live_play;     // its playhead as drawn while live (no playhead put), 0 otherwise
    i64 drawn_at;      // now_us() when the Timeline drew
    u32 sharp;         // the Timeline's preview shows its full-resolution frame at rest: its width; 0 the small one
    bool card_over;    // a Library card has the mouse
    bool card_live;    // and shows its video playing
    ImVec2 card_a, card_z; // that card's picture
    void *card_srv;    // the card's picture drawn
    u32 card_frames;   // the card's video: frames shown since it opened
    f64 card_pos;      // and where it is, seconds
    f32 nav_alpha;     // the Library player's previous and next arrows: how much they show, 0 to 1
    bool zoomed;       // the Library player's picture is zoomed in
    bool hover;        // the Library player's seek bar shows the moment under the mouse
    f64 hover_t;       // and that moment, s
    f64 hover_at;      // the time of the picture it shows, -1 with none yet
    f32 pulse;         // Play's glow (play_pulse) on the playhead or knob drawn last: how far through, -1 none
    ImVec2 pulse_at;   // and where: the Timeline's playhead line where the tracks start, or the knob's centre
    f32 pulse_r;       // the line's half width or the knob's radius
};
static UitSeen g_uit_seen, g_uit_seen_last;
static f64     g_tl_sharp_ms_sum; // the Timeline's full-resolution frames at rest: their time, summed
static i32     g_tl_sharp_n;

static struct {
    bool           on;
    char           script[32];
    const UitStep *steps;
    i32            step, ok, failed;
    u64            step_ms;
    u32            frame;
    UitTarget      targets[256];
    i32            target_count;
    i32            cards;   // the Library's cards drawn this frame, for their names
    i32            in_at;   // an input step under way: the frames of it done
    i32            in_len;  // and all it takes
    i32            button;  // a click's button
    ImVec2         at;      // where it's at
    i64            frame_t; // QPC when this frame started
    i64            shown_t; // QPC when the last frame was shown
    u64            hash;    // what the last frame drew
    i32            drag;    // a Timeline drag under way: 1 the mouse at its start, 2 down, 3 moving, 4 up
    u64            drag_t0;
} g_uit;

// A timed input, from its first input to its UIT_SETTLE
static const f64 UIT_SLOW_MS = 25, UIT_STILL_MS = 400;
static struct {
    bool on;
    char name[64];
    u64  before;           // what the frame before the input drew
    i64  in_t, first_t, change_t;
    i32  frames, slow;
    f64  longest_ms, work_ms;
    i32  font_loads;       // frames drawn again because the fonts lacked characters
    char longest[320];     // where the longest frame's time went (frame_parts_text)
} g_uit_time;

static f64 uit_ms(i64 qpc)
{
    static i64 freq;
    if (!freq) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        freq = f.QuadPart;
    }
    return qpc * 1000.0 / freq;
}

static void uit_time_start(const char *name)
{
    if (!name) return;
    g_uit_time = {};
    g_uit_time.on = true;
    str_set(g_uit_time.name, name);
    g_uit_time.before = g_uit.hash;
    g_uit_time.in_t = clock_qpc();
}

// What ImGui is about to draw, as one number
static u64 uit_draw_hash()
{
    ImDrawData *d = ImGui::GetDrawData();
    if (!d) return 0;
    u64 h = 14695981039346656037ull;
    for (ImDrawList *l : d->CmdLists) {
        const u64 *w = (const u64 *)l->VtxBuffer.Data;
        size_t n = (size_t)l->VtxBuffer.Size * sizeof(ImDrawVert) / 8;
        for (size_t i = 0; i < n; i++) h = (h ^ w[i]) * 1099511628211ull;
        for (const ImDrawCmd &c : l->CmdBuffer)
            h = (h ^ (u64)(uintptr_t)c.GetTexID() ^ (u64)c.ElemCount << 40) * 1099511628211ull;
    }
    return h;
}

// The fonts lacked characters this frame, so it's drawn again
static void uit_font_load()
{
    if (g_uit.on && g_uit_time.on) g_uit_time.font_loads++;
}

// After ImGui::Render, before Present: this frame's work, and whether it looks different
static void uit_rendered()
{
    if (!g_uit.on) return;
    i64 now = clock_qpc();
    u64 h = uit_draw_hash();
    if (g_uit_time.on && g_uit_time.in_t) {
        f64 work = uit_ms(now - g_uit.frame_t);
        if (work > g_uit_time.work_ms) g_uit_time.work_ms = work;
        if (!g_uit_time.first_t && h != g_uit_time.before) g_uit_time.first_t = -1; // stamped once it's shown
        if (h != g_uit.hash) g_uit_time.change_t = -1;
    }
    g_uit.hash = h;
}

static void uit_scrub_presented(i64 now);
static void uit_ff_presented(i64 now);
static void uit_ff_press();

// The editor's scrub asks answered so far (player.cpp adds to them), their round trips and the worker's parts
static ScrubTimes g_pscrub_took;
static i32        g_pscrub_took_n;
static f64        g_pscrub_ask_ms;

// After Present: when it was shown, and how long since the frame before
static void uit_presented()
{
    if (!g_uit.on) return;
    i64 now = clock_qpc();
    uit_scrub_presented(now);
    uit_ff_presented(now);
    if (g_uit_time.on && g_uit_time.in_t) {
        if (g_uit_time.first_t < 0) g_uit_time.first_t = now;
        if (g_uit_time.change_t < 0) g_uit_time.change_t = now;
        if (g_uit.shown_t) {
            f64 gap = uit_ms(now - g_uit.shown_t);
            g_uit_time.frames++;
            if (gap > UIT_SLOW_MS) g_uit_time.slow++;
            if (gap > g_uit_time.longest_ms) {
                g_uit_time.longest_ms = gap;
                if (gap > UIT_SLOW_MS) frame_parts_text(g_uit_time.longest, sizeof g_uit_time.longest);
            }
        }
    }
    g_uit.shown_t = now;
}

// UIT_SETTLE: true once the timed input stopped changing what's drawn for UIT_STILL_MS (or never changed it)
static bool uit_time_settled(bool timed_out)
{
    if (!g_uit_time.on) return true;
    i64 now = clock_qpc();
    f64 since = uit_ms(now - (g_uit_time.change_t > 0 ? g_uit_time.change_t : g_uit_time.in_t));
    if (since < UIT_STILL_MS && !timed_out) return false;
    char first[32], settled[48];
    if (g_uit_time.first_t > 0) snprintf(first, sizeof first, "%.0f ms", uit_ms(g_uit_time.first_t - g_uit_time.in_t));
    else str_set(first, "no change");
    if (timed_out) str_set(settled, "still changing");
    else if (g_uit_time.change_t > 0)
        snprintf(settled, sizeof settled, "%.0f ms", uit_ms(g_uit_time.change_t - g_uit_time.in_t));
    else str_set(settled, "0 ms");
    log_line("uitest: time %s: first %s, settled %s, %d frames, %d slow, longest %.0f ms, most work %.0f ms%s%s%s",
             g_uit_time.name, first, settled, g_uit_time.frames, g_uit_time.slow, g_uit_time.longest_ms,
             g_uit_time.work_ms, g_uit_time.font_loads ? ", fonts loaded again" : "",
             g_uit_time.longest[0] ? "; the longest: " : "", g_uit_time.longest);
    g_uit_time.on = false;
    return true;
}

// Names what's drawn from a to z, for a script to click, or drag on from time t_a at a to t_z at z
static void uit_target(const char *name, ImVec2 a, ImVec2 z, f64 t_a = 0, f64 t_z = 0)
{
    if (!g_uit.on) return;
    UitTarget *t = 0;
    for (i32 i = 0; i < g_uit.target_count && !t; i++)
        if (!strcmp(g_uit.targets[i].name, name)) t = &g_uit.targets[i];
    if (!t && g_uit.target_count < COUNT(g_uit.targets)) t = &g_uit.targets[g_uit.target_count++];
    if (!t) return;
    str_set(t->name, name);
    t->a = a, t->z = z, t->t_a = t_a, t->t_z = t_z, t->frame = g_uit.frame;
}

// Names the item just drawn by its label, as dev_click writes it: "##play" is "play", an icon before it dropped
static void uit_item(const char *label, const char *suffix = "")
{
    if (!g_uit.on || !label) return;
    while ((u8)label[0] == 0xEE || (u8)label[0] == 0xEF || label[0] == ' ') label += (u8)label[0] == ' ' ? 1 : 3;
    const char *hash = strstr(label, "##");
    char name[48];
    if (hash == label) snprintf(name, sizeof name, "%s%s", label + 2, suffix);
    else snprintf(name, sizeof name, "%.*s%s", hash ? (int)(hash - label) : (int)strlen(label), label, suffix);
    uit_target(name, ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
}

// A Library card, by the order the cards are drawn in this frame
static void uit_card(ImVec2 a, ImVec2 z)
{
    if (!g_uit.on) return;
    char name[16];
    snprintf(name, sizeof name, "card %d", g_uit.cards++);
    uit_target(name, a, z);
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

// The target's middle is inside the window
static bool uit_in_window(const UitTarget *t)
{
    ImVec2 size = ImGui::GetIO().DisplaySize, m((t->a.x + t->z.x) / 2, (t->a.y + t->z.y) / 2);
    return m.x >= 0 && m.y >= 0 && m.x < size.x && m.y < size.y;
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
static const u64 UIT_MEASURE_MS = 12000, UIT_MEASURE_LONG_MS = 130000;
static struct {
    bool on, shown;
    u64  t0, first_ms, last_ms, max_gap, there_ms, len_ms;
    u32  frames, first_frames;
    i32  gaps, switches, draws; // draws: the window's frames drawn since the video showed
    i64  target_us;  // a jump: where to; there_ms is when the playing video got there
    u64  first_max;  // the first frame within this, ms
    i64  worst_av;   // the sound furthest ahead of (or behind) the picture, us
} g_uit_play;

static void uit_measure_start()
{
    g_uit_play = {};
    g_uit_play.on = true;
    g_uit_play.t0 = GetTickCount64();
    g_uit_play.len_ms = UIT_MEASURE_MS;
    g_uit_play.first_max = 1000;
}

// Play from a playhead it was parked at: the first new frame within 150 ms
static void uit_measure_quick_start()
{
    uit_measure_start();
    g_uit_play.first_max = 150;
}

static void uit_measure_long_start()
{
    uit_measure_start();
    g_uit_play.len_ms = UIT_MEASURE_LONG_MS;
}

// Each frame while measuring: what the last frame drawn showed
static void uit_measure_frame()
{
    if (!g_uit_play.on) return;
    u64 ms = GetTickCount64();
    const UitSeen &s = g_uit_seen_last;
    if (g_uit_play.shown) g_uit_play.draws++;
    if (s.preview == 2 && s.player_frames != g_uit_play.frames) {
        if (!g_uit_play.shown) {
            g_uit_play.shown = true;
            g_uit_play.first_ms = ms - g_uit_play.t0;
            g_uit_play.first_frames = s.player_frames;
        } else {
            u64 gap = ms - g_uit_play.last_ms;
            if (gap > g_uit_play.max_gap) g_uit_play.max_gap = gap;
            if (gap > 100) {
                g_uit_play.gaps++;
                const Timeline &tl = g_app.timeline;
                log_line("uitest: a gap of %llu ms, %llu ms in: reading a still %d", gap, ms - g_uit_play.t0,
                         tl.pending_key != 0);
            }
        }
        g_uit_play.frames = s.player_frames;
        g_uit_play.last_ms = ms;
        if (_abs64(s.av_us) > _abs64(g_uit_play.worst_av)) g_uit_play.worst_av = s.av_us;
        const Timeline &tl = g_app.timeline;
        if (g_uit_play.target_us && !g_uit_play.there_ms && tl.playhead_us >= g_uit_play.target_us &&
            tl.playhead_us < g_uit_play.target_us + 2 * 1000000LL)
            g_uit_play.there_ms = ms - g_uit_play.t0;
    } else if (g_uit_play.shown && s.preview != 2) {
        g_uit_play.switches++;
    }
}

static bool uit_measure_done()
{
    u64 ms = GetTickCount64() - g_uit_play.t0;
    return g_uit_play.shown ? ms >= g_uit_play.first_ms + g_uit_play.len_ms : ms >= 5000;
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
    f64 secs = (GetTickCount64() - g_uit_play.t0 - g_uit_play.first_ms) / 1000.0; // since the video showed
    log_line("uitest: %s: first frame %llu ms, longest gap %llu ms, %d gaps over 100 ms, %d frames not the video, "
             "%.0f draws/s, %.1f video frames/s",
             what, g_uit_play.first_ms, g_uit_play.max_gap, g_uit_play.gaps, g_uit_play.switches,
             secs > 0 ? g_uit_play.draws / secs : 0.0,
             secs > 0 ? (g_uit_play.frames - g_uit_play.first_frames) / secs : 0.0);
    snprintf(line, sizeof line, "%s: first frame within %llu ms (%llu)", what, g_uit_play.first_max,
             g_uit_play.first_ms);
    uit_check(g_uit_play.first_ms <= g_uit_play.first_max, line);
    snprintf(line, sizeof line, "%s: the picture within 50 ms of the sound (%.1f ms)", what,
             g_uit_play.worst_av / 1000.0);
    uit_check(_abs64(g_uit_play.worst_av) <= 50000, line);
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

// Play's first pictures on screen, each timed from the press that started Play (the click's release, as it goes in)
// to the vertical blank that first showed it: DXGI's frame statistics for the window name the newest Present shown
// and its blank, and a thread of their own reads them every half millisecond while a press is timed (frames come
// only when a picture is due, too seldom to see each one). The first blank showing that Present or a later one is
// the picture's. Two pictures: Play's first, and the first one after it (the picture moving). The Timeline's first
// is the frame at the playhead the still already showed, so its moving one is when Play is seen to start; the
// Library's player goes on from where it was paused, so its first is a new frame. Windows at times names no Present
// for a while (often while other windows are busy) and then a much later one: a round whose blank showed a Present
// two or more after the picture's has no screen time, only its Present times. Presents carry on at their pace
// through such a gap, so nothing stalled: with one frame queued at most, a compositor that stops taking frames
// stops Present within two. Each round's times are logged and kept for uit_ff_summary.
static u32 play_frames(Play *p); // play.cpp
static const i32 UIT_FF_MAX = 16;
static struct {
    bool armed, on, lib;
    i64  in_t;             // QPC: the press
    u32  base, first_n;    // the pictures counted before the press; at Play's first picture
    i64  pic_t, new_t;     // QPC after the Present that drew them
    u32  pic_id, new_id;   // that Present's number
    i64  pic_scr, new_scr; // QPC of the blank that showed them, 0 not known yet
    bool pic_exact, new_exact; // that blank is the one Windows said showed that very Present
    u32  pic_shown, new_shown; // the Present Windows said that blank showed
    u32  pr_id[32];        // this round's Presents after the press: number and QPC after it
    i64  pr_t[32];
    i32  pr_n;
} g_uit_ff;

// The rounds kept for uit_ff_summary: screen times of rounds with their blanks known, Present times of all
static struct {
    i32 n, pr_n;  // rounds with screen times; all rounds
    i32 exact_n;  // rounds whose two blanks were both exact
    f64 pic_ms[UIT_FF_MAX], new_ms[UIT_FF_MAX], pic_pr[UIT_FF_MAX], new_pr[UIT_FF_MAX];
} g_uit_ffk;

// The blanks read on their thread: each Present Windows said it showed, in order, with its blank's QPC
static struct {
    SRWLOCK       lock;
    HANDLE        thread;
    volatile LONG stop;
    u32           id[256];
    i64           qpc[256];
    i32           n;
} g_uit_blanks;

static DWORD WINAPI uit_blanks_thread(void *)
{
    HANDLE timer = CreateWaitableTimerExW(0, 0, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    u32 last = 0;
    while (!g_uit_blanks.stop) {
        DXGI_FRAME_STATISTICS st;
        if (SUCCEEDED(g_gpu.swapchain->GetFrameStatistics(&st)) && st.PresentCount && st.PresentCount != last) {
            last = st.PresentCount;
            AcquireSRWLockExclusive(&g_uit_blanks.lock);
            if (g_uit_blanks.n < COUNT(g_uit_blanks.id)) {
                g_uit_blanks.id[g_uit_blanks.n] = st.PresentCount;
                g_uit_blanks.qpc[g_uit_blanks.n++] = st.SyncQPCTime.QuadPart;
            }
            ReleaseSRWLockExclusive(&g_uit_blanks.lock);
        }
        LARGE_INTEGER at;
        at.QuadPart = -5000; // 0.5 ms
        if (timer && SetWaitableTimerEx(timer, &at, 0, 0, 0, 0, 0)) WaitForSingleObject(timer, 5);
        else Sleep(1);
    }
    if (timer) CloseHandle(timer);
    return 0;
}

static void uit_blanks_stop()
{
    if (!g_uit_blanks.thread) return;
    InterlockedExchange(&g_uit_blanks.stop, 1);
    WaitForSingleObject(g_uit_blanks.thread, 1000);
    CloseHandle(g_uit_blanks.thread);
    g_uit_blanks.thread = 0;
}

static void uit_blanks_start()
{
    uit_blanks_stop();
    g_uit_blanks.n = 0;
    g_uit_blanks.stop = 0;
    if (g_gpu.swapchain) g_uit_blanks.thread = CreateThread(0, 0, uit_blanks_thread, 0, 0, 0);
}

// The blank that first showed Present `id` or a later one, 0 not yet; `shown`: the Present it showed
static i64 uit_blank_of(u32 id, u32 *shown)
{
    i64 q = 0;
    AcquireSRWLockShared(&g_uit_blanks.lock);
    for (i32 i = 0; i < g_uit_blanks.n && !q; i++)
        if (g_uit_blanks.id[i] >= id) q = g_uit_blanks.qpc[i], *shown = g_uit_blanks.id[i];
    ReleaseSRWLockShared(&g_uit_blanks.lock);
    return q;
}

// The playing pictures counted so far: the Timeline's preview while it shows Play's picture, the Library's player
static u32 uit_ff_count(const UitSeen &s)
{
    if (g_uit_ff.lib) return s.picture < (1ull << 32) ? (u32)s.picture : 0;
    return s.preview == 2 ? s.player_frames : 0;
}
static u32 uit_ff_source_count()
{
    if (g_uit_ff.lib) return g_app.library.player.frames;
    return g_app.timeline.eng ? play_frames(g_app.timeline.eng) : 0;
}

// The next click (its release) is a Play press to time, on the Timeline's preview or the Library's player
static void uit_ff_arm(bool lib)
{
    g_uit_ff = {};
    g_uit_ff.armed = true;
    g_uit_ff.lib = lib;
}
static void uit_ff_arm_tl() { uit_ff_arm(false); }
static void uit_ff_arm_lib() { uit_ff_arm(true); }

static void uit_ff_press()
{
    if (!g_uit_ff.armed) return;
    g_uit_ff.armed = false;
    g_uit_ff.on = true;
    g_uit_ff.in_t = clock_qpc();
    g_uit_ff.base = ImMax(uit_ff_source_count(), uit_ff_count(g_uit_seen_last));
    uit_blanks_start();
}

// The blanks that showed the two Presents, once Windows has said
static void uit_ff_blanks()
{
    if (!g_uit_ff.on) return;
    if (g_uit_ff.pic_id && !g_uit_ff.pic_scr) g_uit_ff.pic_scr = uit_blank_of(g_uit_ff.pic_id, &g_uit_ff.pic_shown);
    if (g_uit_ff.new_id && !g_uit_ff.new_scr) g_uit_ff.new_scr = uit_blank_of(g_uit_ff.new_id, &g_uit_ff.new_shown);
    g_uit_ff.pic_exact = g_uit_ff.pic_scr && g_uit_ff.pic_shown == g_uit_ff.pic_id;
    g_uit_ff.new_exact = g_uit_ff.new_scr && g_uit_ff.new_shown == g_uit_ff.new_id;
}

// After Present: whether this frame drew Play's first picture or the one after it
static void uit_ff_presented(i64 now)
{
    if (!g_uit_ff.on) return;
    uit_ff_blanks();
    u32 c = uit_ff_count(g_uit_seen);
    UINT id = 0;
    g_gpu.swapchain->GetLastPresentCount(&id);
    if (g_uit_ff.pr_n < COUNT(g_uit_ff.pr_id)) g_uit_ff.pr_id[g_uit_ff.pr_n] = id, g_uit_ff.pr_t[g_uit_ff.pr_n++] = now;
    if (!g_uit_ff.pic_t) {
        if (c > g_uit_ff.base) g_uit_ff.pic_t = now, g_uit_ff.pic_id = id, g_uit_ff.first_n = c;
    } else if (!g_uit_ff.new_t && c > g_uit_ff.first_n) {
        g_uit_ff.new_t = now, g_uit_ff.new_id = id;
    }
}

// Both pictures shown and their blanks known (or not said within 300 ms of the second Present)
static bool uit_ff_done()
{
    uit_ff_blanks();
    if (!g_uit_ff.new_t) return false;
    return (g_uit_ff.pic_scr && g_uit_ff.new_scr) || uit_ms(clock_qpc() - g_uit_ff.new_t) > 300;
}

// One round's line: each picture on screen (and its Present) after the press
static void uit_ff_round(const char *what)
{
    uit_ff_blanks();
    uit_blanks_stop();
    g_uit_ff.on = false;
    char line[200];
    if (!g_uit_ff.new_t) {
        snprintf(line, sizeof line, "%s: Play's pictures show (%s)", what,
                 g_uit_ff.pic_t ? "only the first did" : "none did");
        uit_check(false, line);
        return;
    }
    // A blank is known when it showed the picture's Present or the one after it
    bool pk = g_uit_ff.pic_scr && g_uit_ff.pic_shown <= g_uit_ff.pic_id + 1;
    bool nk = g_uit_ff.new_scr && g_uit_ff.new_shown <= g_uit_ff.new_id + 1;
    f64 pic = uit_ms(g_uit_ff.pic_scr - g_uit_ff.in_t), nw = uit_ms(g_uit_ff.new_scr - g_uit_ff.in_t);
    f64 pic_pr = uit_ms(g_uit_ff.pic_t - g_uit_ff.in_t), new_pr = uit_ms(g_uit_ff.new_t - g_uit_ff.in_t);
    auto how = [](bool known, bool exact, i64 scr) {
        return !scr ? "blank unknown" : !known ? "Windows skipped Presents" : exact ? "its blank"
                                                                             : "with the Present after it";
    };
    log_line("uitest: time %s: first picture on screen %.1f ms (presented %.1f ms, %s), the next %.1f ms "
             "(presented %.1f ms, %s)",
             what, pk ? pic : 0, pic_pr, how(pk, g_uit_ff.pic_exact, g_uit_ff.pic_scr), nk ? nw : 0, new_pr,
             how(nk, g_uit_ff.new_exact, g_uit_ff.new_scr));
    // What Windows said it showed after the press: each Present's number and its blank, ms after the press
    char shown[400];
    i32 w = snprintf(shown, sizeof shown, "uitest: %s: Presents %u and %u; shown:", what, g_uit_ff.pic_id,
                     g_uit_ff.new_id);
    for (i32 i = 0; i < g_uit_blanks.n && i < 16 && w < (i32)sizeof shown - 24; i++)
        w += snprintf(shown + w, sizeof shown - w, " %u at %.1f", g_uit_blanks.id[i],
                      uit_ms(g_uit_blanks.qpc[i] - g_uit_ff.in_t));
    log_line("%s", shown);
    w = snprintf(shown, sizeof shown, "uitest: %s: presented:", what);
    for (i32 i = 0; i < g_uit_ff.pr_n && w < (i32)sizeof shown - 24; i++)
        w += snprintf(shown + w, sizeof shown - w, " %u at %.1f", g_uit_ff.pr_id[i],
                      uit_ms(g_uit_ff.pr_t[i] - g_uit_ff.in_t));
    log_line("%s", shown);
    if (g_uit_ffk.pr_n < UIT_FF_MAX)
        g_uit_ffk.pic_pr[g_uit_ffk.pr_n] = pic_pr, g_uit_ffk.new_pr[g_uit_ffk.pr_n] = new_pr, g_uit_ffk.pr_n++;
    if (pk && nk && g_uit_ffk.n < UIT_FF_MAX) {
        g_uit_ffk.pic_ms[g_uit_ffk.n] = pic, g_uit_ffk.new_ms[g_uit_ffk.n] = nw, g_uit_ffk.n++;
        if (g_uit_ff.pic_exact && g_uit_ff.new_exact) g_uit_ffk.exact_n++;
    }
}

static f64 uit_ff_median(f64 *v, i32 n)
{
    for (i32 i = 1; i < n; i++) // sorted, smallest first
        for (i32 j = i; j > 0 && v[j - 1] > v[j]; j--) {
            f64 t = v[j];
            v[j] = v[j - 1], v[j - 1] = t;
        }
    return n ? (n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2) : 0;
}

// The rounds' median and worst, checked against the limits (ms) for the first picture and the moving one: on screen
// in the rounds whose blanks are known (one at least), presented in all of them
static void uit_ff_summary(const char *what, f64 pic_max, f64 new_max)
{
    i32 n = g_uit_ffk.n, pn = g_uit_ffk.pr_n;
    f64 *pic = g_uit_ffk.pic_ms, *nw = g_uit_ffk.new_ms, *pp = g_uit_ffk.pic_pr, *np = g_uit_ffk.new_pr;
    f64 pm = uit_ff_median(pic, n), nm = uit_ff_median(nw, n), ppm = uit_ff_median(pp, pn), npm = uit_ff_median(np, pn);
    f64 pw = n ? pic[n - 1] : 0, ww = n ? nw[n - 1] : 0, ppw = pn ? pp[pn - 1] : 0, npw = pn ? np[pn - 1] : 0;
    log_line("uitest: time %s, %d rounds, %d with blanks known (%d with both Presents shown themselves): on screen, "
             "first picture median %.1f ms, worst %.1f ms; moving median %.1f ms, worst %.1f ms", what, pn, n,
             g_uit_ffk.exact_n, pm, pw, nm, ww);
    log_line("uitest: time %s, presented: first picture median %.1f ms, worst %.1f ms; moving median %.1f ms, "
             "worst %.1f ms", what, ppm, ppw, npm, npw);
    char line[160];
    snprintf(line, sizeof line, "%s: %d rounds timed, %d with blanks known", what, pn, n);
    uit_check(pn >= 3 && n >= 1, line);
    snprintf(line, sizeof line, "%s: first picture on screen within %.0f ms every time (worst %.1f)", what, pic_max, pw);
    uit_check(n && pw <= pic_max, line);
    snprintf(line, sizeof line, "%s: moving on screen within %.0f ms every time (worst %.1f)", what, new_max, ww);
    uit_check(n && ww <= new_max, line);
    snprintf(line, sizeof line, "%s: presented within %.0f and %.0f ms every time (worst %.1f, %.1f)", what, pic_max,
             new_max, ppw, npw);
    uit_check(pn && ppw <= pic_max && npw <= new_max, line);
    g_uit_ff = {};
    g_uit_ffk = {};
}

// A playhead drag or click on the Timeline, measured from the press: the still frames shown while the mouse was
// down (each new one counted), the first of them, the longest the window went without drawing, and how long after
// the release the exact frame at the playhead showed.
static struct {
    bool on, down, player; // the editor's player, else the Timeline's preview
    u64  t_down, t_up, first_ms, max_draw_gap, exact_ms; // exact_ms: 1 + the time, 0 not yet
    u64  sharp_ms;         // 1 + the time from the release to the full-resolution frame, 0 not yet
    u32  sharp_w;          // its width
    i64  exact_key;        // the exact frame's key: the full-resolution frame shows the same one
    i64  key, last_draw;   // last_draw: QPC
    i32  frames, draws, late; // late: draws more than 20 ms after the one before
    f64  draw_ms;          // all the time between draws, for the average
    char longest[320];     // where the frame before the longest gap spent its time (frame_parts_text)
} g_uit_scrub;

// After Present, while dragging: how long since the frame before, and where a frame's time went when it was the
// longest yet
static void uit_scrub_presented(i64 now)
{
    if (!g_uit_scrub.on || !g_uit_scrub.down) {
        g_uit_scrub.last_draw = 0;
        return;
    }
    if (g_uit_scrub.last_draw) {
        f64 gap = uit_ms(now - g_uit_scrub.last_draw);
        g_uit_scrub.draws++;
        g_uit_scrub.draw_ms += gap;
        if (gap > 20) g_uit_scrub.late++;
        if ((u64)gap > g_uit_scrub.max_draw_gap) {
            g_uit_scrub.max_draw_gap = (u64)gap;
            frame_parts_text(g_uit_scrub.longest, sizeof g_uit_scrub.longest);
        }
    }
    g_uit_scrub.last_draw = now;
}

static void uit_scrub_frame()
{
    if (!g_uit_scrub.on) return;
    u64 ms = GetTickCount64();
    const UitSeen &s = g_uit_seen_last;
    i64 key = g_uit_scrub.player ? (i64)s.picture : s.frame_key;
    if (g_uit_scrub.down && key && key != g_uit_scrub.key) {
        g_uit_scrub.frames++;
        if (!g_uit_scrub.first_ms) g_uit_scrub.first_ms = ms - g_uit_scrub.t_down;
    }
    g_uit_scrub.key = key;
    bool exact = g_uit_scrub.player ? s.picture && s.settled : (key & 1) && key == s.want_key;
    if (!g_uit_scrub.down && g_uit_scrub.t_up && !g_uit_scrub.exact_ms && exact) {
        g_uit_scrub.exact_ms = ms - g_uit_scrub.t_up + 1;
        g_uit_scrub.exact_key = key;
    }
    if (!g_uit_scrub.player && !g_uit_scrub.down && g_uit_scrub.t_up && !g_uit_scrub.sharp_ms && s.sharp && exact) {
        g_uit_scrub.sharp_ms = ms - g_uit_scrub.t_up + 1;
        g_uit_scrub.sharp_w = s.sharp;
        if (key != g_uit_scrub.exact_key) g_uit_scrub.exact_key = -1; // another frame: a jump
    }
}

static bool uit_scrub_exact() { return g_uit_scrub.exact_ms > 0; }
static bool uit_scrub_sharp() { return g_uit_scrub.sharp_ms > 0; }

// The checks of the drag or click just made: `drag_ms` long (0: a click), named `what`
static void uit_scrub_report(const char *what, i32 drag_ms)
{
    char line[160];
    f64 fps = drag_ms ? g_uit_scrub.frames * 1000.0 / drag_ms : 0;
    u64 exact = g_uit_scrub.exact_ms ? g_uit_scrub.exact_ms - 1 : 0;
    log_line("uitest: %s: %d frames while dragging (%.1f /s), the first %llu ms after the press, the window drawn at "
             "least every %llu ms, the exact frame %llu ms after the release",
             what, g_uit_scrub.frames, fps, g_uit_scrub.first_ms, g_uit_scrub.max_draw_gap, exact);
    if (g_uit_scrub.player && g_pscrub_took_n) {
        f64 n = g_pscrub_took_n;
        log_line("uitest: %s: %d asks, each %.1f ms there and back: open %.1f, decode %.1f (%.1f frames), down %.1f, "
                 "scale %.1f", what, g_pscrub_took_n, g_pscrub_ask_ms / n, g_pscrub_took.open / n,
                 g_pscrub_took.decode / n, g_pscrub_took.decoded / n, g_pscrub_took.down / n,
                 g_pscrub_took.scale / n);
    }
    g_pscrub_took = {};
    g_pscrub_took_n = 0;
    g_pscrub_ask_ms = 0;
    if (g_uit_scrub.draws)
        log_line("uitest: %s: %d draws, %.1f ms apart on average, %d more than 20 ms apart; the frame before the "
                 "longest gap: %s", what, g_uit_scrub.draws, g_uit_scrub.draw_ms / g_uit_scrub.draws,
                 g_uit_scrub.late, g_uit_scrub.longest);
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
    if (g_uit_scrub.sharp_ms) {
        u64 sharp = g_uit_scrub.sharp_ms - 1;
        log_line("uitest: %s: the full-resolution frame (%u wide) %llu ms after the release, %llu after the exact "
                 "one; %.0f ms an ask on average over %d", what, g_uit_scrub.sharp_w, sharp, sharp - exact,
                 g_tl_sharp_n ? g_tl_sharp_ms_sum / g_tl_sharp_n : 0.0, g_tl_sharp_n);
        snprintf(line, sizeof line, "%s: the full-resolution frame is the exact one, within 1000 ms (%llu)", what,
                 sharp);
        uit_check(g_uit_scrub.exact_key > 0 && sharp <= 1000, line);
    }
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
static void uit_sharp_report() { uit_scrub_report("a click with a big preview", 0); }
static void uit_scrub_grow();

// The editor on a clip of 2 minutes or more (uitest.ps1 makes one), loaded
static bool uit_edit_scrub_ready()
{
    const Editor &ed = g_app.editor;
    return g_app.ui.screen == SCREEN_EDITOR && ed.open && ed.player.loaded && ed.player.frame_ready &&
           ed.player.duration >= 120 && uit_find("Editor video");
}
static void uit_ed_fast_report() { uit_scrub_report("the editor: a fast drag (110 s in 2 s)", 2000); }
static void uit_ed_slow_report() { uit_scrub_report("the editor: a slow drag (10 s in 4 s)", 4000); }
static void uit_ed_click_report() { uit_scrub_report("the editor: a click", 0); }

static void adv_set_mode(bool to_adv, bool sure); // adv_editor.cpp
static void adv_toggle();

// Advanced playing its sequence: the playhead and the picture go on with the clock
static struct {
    u64 t0;
    f64 u0;
    u32 frames0;
} g_uit_adv;

static void uit_adv_play()
{
    Editor &ed = g_app.editor;
    adv_set_mode(true, true);
    ed.adv_u = 10;
    ed.adv_place = true;
    if (!ed.adv_playing) adv_toggle();
    g_uit_adv.t0 = 0;
}

// 3 s since the Advanced playhead first moved
static bool uit_adv_played()
{
    Editor &ed = g_app.editor;
    u64 ms = GetTickCount64();
    if (!g_uit_adv.t0) {
        if (!ed.player.seq || ed.adv_u <= 10.001 || ed.player.seeking) return false;
        g_uit_adv = {ms, ed.adv_u, ed.player.frames};
        return false;
    }
    return ms - g_uit_adv.t0 >= 3000;
}

static void uit_adv_report()
{
    Editor &ed = g_app.editor;
    f64 secs = (GetTickCount64() - g_uit_adv.t0) / 1000.0;
    f64 moved = ed.adv_u - g_uit_adv.u0, fps = (ed.player.frames - g_uit_adv.frames0) / secs;
    log_line("uitest: Advanced: the playhead went %.2f s in %.2f s, %.1f frames a second", moved, secs, fps);
    char line[160];
    snprintf(line, sizeof line, "Advanced: the playhead keeps time with the clock (%.2f s in %.2f s)", moved, secs);
    uit_check(fabs(moved - secs) < 0.25, line);
    snprintf(line, sizeof line, "Advanced: 50 or more pictures a second (%.1f)", fps);
    uit_check(fps >= 50, line);
    if (ed.adv_playing) adv_toggle();
    adv_set_mode(false, true);
}

// The same in the editor, on its video row: the picture while dragging, then the engine's frame once let go
static const UitStep UIT_EDIT_SCRUB[] = {
    {UIT_WAIT, 0, uit_edit_scrub_ready, "the editor has the clip open", 30000},
    uit_scrub_drag("Editor video", 2000, 5, 115),
    {UIT_WAIT, 0, uit_scrub_exact, "the exact frame shows after a fast drag in the editor", 5000},
    {UIT_DO, 0, 0, 0, 0, uit_ed_fast_report},
    uit_scrub_drag("Editor video", 4000, 40, 50),
    {UIT_WAIT, 0, uit_scrub_exact, "the exact frame shows after a slow drag in the editor", 5000},
    {UIT_DO, 0, 0, 0, 0, uit_ed_slow_report},
    uit_scrub_drag("Editor video", 0, 70.3, 70.3),
    {UIT_WAIT, 0, uit_scrub_exact, "the exact frame shows after a click in the editor", 5000},
    {UIT_DO, 0, 0, 0, 0, uit_ed_click_report},
    {UIT_DO, 0, 0, 0, 0, uit_adv_play},
    {UIT_WAIT, 0, uit_adv_played, "Advanced plays its sequence for 3 s", 10000},
    {UIT_DO, 0, 0, 0, 0, uit_adv_report},
    {UIT_END},
};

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
static bool play_ready(Play *p); // play.cpp
// Parked at the playhead: the Timeline's Play is there, its picture and sound in
static bool uit_parked()
{
    const Timeline &tl = g_app.timeline;
    return tl.parked_us == tl.playhead_us && tl.eng && play_ready(tl.eng);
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
// While playing, the playhead moved two and a half minutes back, as a click there does
static void uit_play_far_jump()
{
    Timeline &tl = g_app.timeline;
    tl.playhead_us = tl.idx->newest_us - 150 * 1000000LL;
    uit_measure_start();
    g_uit_play.target_us = tl.playhead_us;
}
static void uit_far_jump_report() { uit_measure_report("a click 150 s back while playing"); }
static void tl_play_stop(); // timeline.cpp
// Paused, the playhead put 3 minutes back and left still (parked there), then Play for over 2 minutes
static void uit_play_long_place()
{
    Timeline &tl = g_app.timeline;
    tl_play_stop();
    tl.playhead_us = tl.idx->newest_us - 180 * 1000000LL;
}
static void uit_long_report() { uit_measure_report("Play for over 2 minutes"); }
static void uit_scrub_play_report() { uit_measure_report("Play after scrubbing"); }

static const UitStep UIT_PLAY[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_play_place},
    {UIT_WAIT, 0, uit_parked, "Play is parked at the playhead", 5000},
    {UIT_CLICK, "Play"},
    {UIT_DO, 0, 0, 0, 0, uit_measure_quick_start},
    {UIT_WAIT, 0, uit_measure_done, "Play was measured", 30000},
    {UIT_DO, 0, 0, 0, 0, uit_play_report},
    {UIT_DO, 0, 0, 0, 0, uit_play_jump},
    {UIT_WAIT, 0, uit_measure_done, "the jump was measured", 30000},
    {UIT_DO, 0, 0, 0, 0, uit_jump_report},
    {UIT_DO, 0, 0, 0, 0, uit_play_far_jump},
    {UIT_WAIT, 0, uit_measure_done, "the jump back was measured", 30000},
    {UIT_DO, 0, 0, 0, 0, uit_far_jump_report},
    {UIT_DO, 0, 0, 0, 0, uit_play_long_place},
    {UIT_WAIT, 0, uit_parked, "Play is parked at the playhead", 5000},
    {UIT_CLICK, "Play"},
    {UIT_DO, 0, 0, 0, 0, uit_measure_long_start},
    {UIT_WAIT, 0, uit_measure_done, "the long Play was measured", 160000},
    {UIT_DO, 0, 0, 0, 0, uit_long_report},
    {UIT_END},
};

// Playhead drags on the video row, fast and slow, and a click, each to its exact frame; then Play
static const UitStep UIT_SCRUB[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_scrub_view},
    uit_scrub_drag("Video row", 2000, 280, 40),
    {UIT_WAIT, 0, uit_scrub_exact, "the exact frame shows after a fast drag", 5000},
    {UIT_DO, 0, 0, 0, 0, uit_fast_report},
    uit_scrub_drag("Video row", 4000, 150, 140),
    {UIT_WAIT, 0, uit_scrub_exact, "the exact frame shows after a slow drag", 5000},
    {UIT_DO, 0, 0, 0, 0, uit_slow_report},
    uit_scrub_drag("Video row", 0, 100.7, 100.7),
    {UIT_WAIT, 0, uit_scrub_exact, "the exact frame shows after a click", 5000},
    {UIT_DO, 0, 0, 0, 0, uit_click_report},
    {UIT_DO, 0, 0, 0, 0, uit_scrub_grow},
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline drew at the new size", 5000},
    uit_scrub_drag("Video row", 0, 90.3, 90.3),
    {UIT_WAIT, 0, uit_scrub_sharp, "the full-resolution frame shows after a click", 5000},
    {UIT_DO, 0, 0, 0, 0, uit_sharp_report},
    {UIT_CLICK, "Play"},
    {UIT_DO, 0, 0, 0, 0, uit_measure_start},
    {UIT_WAIT, 0, uit_measure_done, "Play after scrubbing was measured", 30000},
    {UIT_DO, 0, 0, 0, 0, uit_scrub_play_report},
    {UIT_END},
};

// The sound rows' live edge while the copy records sound (REKODR_TEST_SOUND): how far the waveform drawn trails now,
// and its biggest step forward from one frame to the next
static i64 tl_wave_drawn_end(i64 *now);
static bool uit_recording();
static struct {
    bool on;
    u64  t0;
    i32  frames, drawn;
    i64  lag, lag_sum, step, last_end;
} g_uit_lw;
static void uit_lw_frame()
{
    if (!g_uit_lw.on) return;
    i64 now, end = tl_wave_drawn_end(&now);
    g_uit_lw.frames++;
    if (!end) return;
    g_uit_lw.drawn++;
    g_uit_lw.lag = ImMax(g_uit_lw.lag, now - end);
    g_uit_lw.lag_sum += now - end;
    if (g_uit_lw.last_end && end - g_uit_lw.last_end > g_uit_lw.step) g_uit_lw.step = end - g_uit_lw.last_end;
    g_uit_lw.last_end = end;
}
static void uit_lw_on()
{
    Timeline &tl = g_app.timeline;
    tl.playhead_us = 0;
    tl.follow = true;
    tl.view_span_us = 20 * 1000000LL;
    tl.view_end_us = now_us();
}
static bool uit_lw_sound()
{
    const Timeline &tl = g_app.timeline;
    if (!uit_recording()) return false;
    for (i32 st = 0; st < tl.idx->stream_count; st++) {
        const AudioStreamInfo &info = tl.idx->streams[st];
        if (info.seg_count && tl.idx->audio_segs[info.first_seg + info.seg_count - 1].open) return true;
    }
    return false;
}
static void uit_lw_start() { g_uit_lw = {}; g_uit_lw.on = true; g_uit_lw.t0 = GetTickCount64(); }
static bool uit_lw_done() { return GetTickCount64() - g_uit_lw.t0 >= 15000; }
static void uit_lw_report()
{
    g_uit_lw.on = false;
    i64 mean = g_uit_lw.drawn ? g_uit_lw.lag_sum / g_uit_lw.drawn : 0;
    log_line("uitest: live waves: %d frames, %d with a waveform, it trails now by %lld ms on average and %lld ms at "
             "most, its biggest step %lld ms", g_uit_lw.frames, g_uit_lw.drawn, mean / 1000, g_uit_lw.lag / 1000,
             g_uit_lw.step / 1000);
    char line[160];
    snprintf(line, sizeof line, "the waveform reaches now, within 250 ms (%lld)", g_uit_lw.lag / 1000);
    uit_check(g_uit_lw.drawn > 0 && g_uit_lw.lag <= 250000, line);
    snprintf(line, sizeof line, "the waveform grows in steps of 100 ms at most (%lld)", g_uit_lw.step / 1000);
    uit_check(g_uit_lw.drawn > 0 && g_uit_lw.step <= 100000, line);
}
static const UitStep UIT_LIVE_WAVES[] = {
    {UIT_WAIT, 0, uit_lw_sound, "the test copy records sound and the Timeline has it", 40000},
    {UIT_DO, 0, 0, 0, 0, uit_lw_on},
    {UIT_SETTLE, 0, 0, 0, 3000},
    {UIT_DO, 0, 0, 0, 0, uit_lw_start},
    {UIT_WAIT, 0, uit_lw_done, "15 s of the sound rows at Live were measured", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_lw_report},
    {UIT_END},
};

// The bands behind the tracks over a zoom: from 20 s in view out to 6 h and back in over 16 s, the view's end on the
// newest footage, for a look at the bands stretching and fading (uitest.ps1 -Shots takes the window after)
static i64 tl_max_span(const BufferIdx &b, i64 now); // timeline.cpp
static u64 g_uit_bands_t0;
static i64 g_uit_bands_end;
static void uit_bands_start()
{
    Timeline &tl = g_app.timeline;
    g_uit_bands_t0 = GetTickCount64();
    g_uit_bands_end = tl.idx->seg_count ? tl.idx->segs[tl.idx->seg_count - 1].end_us : now_us();
    tl.follow = false;
    tl.playhead_us = g_uit_bands_end - 5 * 1000000LL;
}
static bool uit_bands_zoomed()
{
    Timeline &tl = g_app.timeline;
    f64 u = (GetTickCount64() - g_uit_bands_t0) / 16000.0;
    f64 v = u < 0.5 ? u * 2 : u < 1 ? (1 - u) * 2 : 0; // out, then back in
    f64 lo = 10e6, hi = (f64)tl_max_span(*tl.idx, now_us()); // fully in (TL_MIN_SPAN) to fully out
    tl.view_span_us = (i64)(lo * pow(hi / lo, v));
    tl.view_end_us = g_uit_bands_end;
    return u >= 1;
}
static const UitStep UIT_BANDS[] = {
    {UIT_DO, 0, 0, 0, 0, uit_bands_start},
    {UIT_SETTLE, 0, 0, 0, 2000},
    {UIT_WAIT, 0, uit_bands_zoomed, "zoomed fully out and back in", 20000},
    {UIT_END},
};

// For shots of the playhead against the In and Out (wa_draw_playhead, wa_draw_inout): "head-<in|out|mid>" puts it
// on the In, on the Out or between them, 60 s in view on the newest footage, held 2 s
static bool uit_held();
static void uit_head_start()
{
    Timeline &tl = g_app.timeline;
    const char *at = g_uit.script + 5;
    i64 newest = tl.idx->segs[tl.idx->seg_count - 1].end_us;
    tl.follow = false;
    tl.view_span_us = 60 * 1000000LL;
    tl.view_end_us = newest - 5 * 1000000LL;
    tl.sel_in = newest - 45 * 1000000LL;
    tl.sel_out = newest - 20 * 1000000LL;
    tl.playhead_us = !strcmp(at, "in") ? tl.sel_in : !strcmp(at, "out") ? tl.sel_out : (tl.sel_in + tl.sel_out) / 2;
}
static const UitStep UIT_HEAD[] = {
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 20000), uit_do(uit_head_start), uit_settle(2500),
    uit_wait(uit_held, "held for a shot", 5000), {UIT_END},
};
// "head-drag": the same view, then the playhead dragged slowly across it on the video row, over the In and the
// Out, for a recording mid-drag
static const UitStep UIT_HEAD_DRAG[] = {
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 20000), uit_do(uit_head_start), uit_settle(2500),
    uit_scrub_drag("Video row", 6000, 55, 10), uit_settle(1000), {UIT_END},
};

// "gap-play", for a recording of the playhead in a gap: 60 s in view around the newest gap of 2 to 30 s between runs,
// the playhead 3 s before it; Play runs through the gap (black and silent) into the footage after it and pauses, then
// the playhead is dragged on the video row from the footage before the gap across it
static void tl_play_toggle();
static void tl_play_stop();
static bool tl_no_video(const BufferIdx &b, i64 t);
static i64 g_uit_gap_a, g_uit_gap_z;
static void uit_gap_start()
{
    Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    g_uit_gap_a = g_uit_gap_z = 0;
    for (i32 i = b.seg_count - 1; i > 0 && !g_uit_gap_a; i--) {
        i64 d = b.segs[i].start_us - b.segs[i - 1].end_us;
        if (d >= 2000000 && d <= 30000000) g_uit_gap_a = b.segs[i - 1].end_us, g_uit_gap_z = b.segs[i].start_us;
    }
    if (!g_uit_gap_a) return;
    tl.follow = false;
    tl.view_span_us = 60 * 1000000LL;
    tl.view_end_us = g_uit_gap_a - 4 * 1000000LL + tl.view_span_us / 2; // the video row's middle 4 s before the gap
    tl.playhead_us = g_uit_gap_a - 3 * 1000000LL;
}
static bool uit_gap_found() { return g_uit_gap_a != 0; }
static void uit_gap_play() { tl_play_toggle(); }
static bool uit_gap_through()
{
    const Timeline &tl = g_app.timeline;
    return tl.playing && tl.playhead_us > g_uit_gap_z + 2000000;
}
static u32 g_uit_gap_frames;
static void uit_gap_mark() { g_uit_gap_frames = g_uit_seen_last.player_frames; }
static bool uit_gap_pictures()
{
    const BufferIdx &b = *g_app.timeline.idx;
    return g_uit_seen_last.preview == 2 && g_uit_seen_last.player_frames > g_uit_gap_frames + 10 &&
           !tl_no_video(b, g_app.timeline.playhead_us);
}
static void uit_gap_pause() { tl_play_stop(); }
static bool uit_gap_still() { return g_uit_seen_last.preview == 1 && g_uit_seen_last.frame_key; }
static const UitStep UIT_GAP_PLAY[] = {
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 20000), uit_do(uit_gap_start),
    uit_wait(uit_gap_found, "a gap of 2 to 30 s", 1000), uit_settle(2000), uit_do(uit_gap_play),
    uit_wait(uit_gap_through, "Play went on through the gap into the footage after it", 45000), uit_do(uit_gap_mark),
    uit_wait(uit_gap_pictures, "the footage after the gap plays with its picture", 3000), uit_do(uit_gap_pause),
    uit_settle(1500), uit_wait(uit_gap_still, "paused there, its still frame shows", 3000),
    uit_drag("Video row", 320, 0, 240), uit_settle(2000), {UIT_END},
};

// "sound-only", over a buffer of a minute of tone and no video (uitest.ps1): 60 s in view ending 25 s past the
// newest sound and no playhead; a click on the video row 5 s before the newest sound puts the playhead there, and
// Play runs on over the sound
static i64 g_uit_sound_at, g_uit_sound_to;
static i32 g_uit_sound_frames;
static bool uit_sound_read()
{
    const BufferIdx *b = g_app.timeline.idx;
    return b && !b->seg_count && b->stream_count && b->newest_us;
}
static void uit_sound_view()
{
    Timeline &tl = g_app.timeline;
    tl_play_stop();
    tl.follow = false;
    tl.view_span_us = 60 * 1000000LL;
    tl.view_end_us = tl.idx->newest_us + 25 * 1000000LL; // the last 35 s of sound, and 25 s past it
    tl.playhead_us = 0;
    g_uit_sound_frames = 0;
}
// The Video row's place on screen is the last frame's: a few frames on, it is the view's set above
static bool uit_sound_shown() { return ++g_uit_sound_frames > 10; }
static bool uit_sound_head()
{
    const Timeline &tl = g_app.timeline;
    if (tl.playhead_us != g_uit_sound_at)
        log_line("uitest: playhead %+.3f s from the newest sound (%.1f s of sound)",
                 (tl.playhead_us - tl.idx->newest_us) / 1e6, (tl.idx->newest_us - tl.idx->oldest_us) / 1e6);
    g_uit_sound_at = tl.playhead_us;
    return tl.playhead_us && tl.playhead_us >= tl.idx->oldest_us && tl.playhead_us <= tl.idx->newest_us;
}
static bool uit_sound_plays()
{
    const Timeline &tl = g_app.timeline;
    g_uit_sound_to = tl.playhead_us;
    return tl.playing && tl.playhead_us > g_uit_sound_at + 2000000;
}
static bool uit_sound_paused()
{
    const Timeline &tl = g_app.timeline;
    log_line("uitest: paused at %+.3f s from where Play had got to", (tl.playhead_us - g_uit_sound_to) / 1e6);
    return !tl.playing && tl.playhead_us >= g_uit_sound_to && tl.playhead_us < g_uit_sound_to + 1000000;
}
static const UitStep UIT_SOUND_ONLY[] = {
    uit_wait(uit_sound_read, "the Timeline read a buffer of sound with no video", 20000), uit_do(uit_sound_view),
    uit_wait(uit_sound_shown, "the Timeline shows the minute around the newest sound", 2000),
    uit_scrub_drag("Video row", 0, 5, 5),
    uit_wait(uit_sound_head, "a click on the video row put the playhead on the sound", 2000), uit_do(uit_gap_play),
    uit_wait(uit_sound_plays, "Play runs on over the sound", 10000), uit_do(uit_gap_pause),
    uit_wait(uit_sound_paused, "paused, the playhead stays where Play had got to", 2000), uit_settle(1000), {UIT_END},
};

// preview-zoom: the wheel zooms the Timeline's preview in 4 steps (about 2.4x) on its middle, for shots of the same
// crop at rest and playing
static const UitStep UIT_PREVIEW_ZOOM[] = {
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 20000), uit_settle(1000),
    uit_wheel("Preview", 1, 4, 0), uit_settle(1000), {UIT_END},
};

// Tooltips, each held for a shot (uitest.ps1 -Shots): on the Timeline with an In and Out set ("tip-<target>"), and
// in the editor on its 2-minute clip ("edit-tip-<target>"; edit-tip-split in Advanced)
static void uit_select();
static void uit_tip_adv() { adv_set_mode(true, true); }
static const UitStep UIT_TIP_FIT[] = {
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 20000), uit_do(uit_select), uit_settle(),
    uit_wheel("fit_sel", 0, 1, 0), uit_wait(uit_held, "held with its tooltip", 5000), {UIT_END},
};
static const UitStep UIT_TIP_IN[] = {
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 20000), uit_do(uit_select), uit_settle(),
    uit_wheel("In time", 0, 1, 0), uit_wait(uit_held, "held with its tooltip", 5000), {UIT_END},
};
static const UitStep UIT_TIP_CLEAR[] = {
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 20000), uit_do(uit_select), uit_settle(),
    uit_wheel("clear", 0, 1, 0), uit_wait(uit_held, "held with its tooltip", 5000), {UIT_END},
};
static const UitStep UIT_TIP_ED_PLAY[] = {
    uit_wait(uit_edit_scrub_ready, "the editor has the clip open", 30000), uit_settle(),
    uit_wheel("play", 0, 1, 0), uit_wait(uit_held, "held with its tooltip", 5000), {UIT_END},
};
static const UitStep UIT_TIP_ED_ZOOM[] = {
    uit_wait(uit_edit_scrub_ready, "the editor has the clip open", 30000), uit_settle(),
    uit_wheel("view_in", 0, 1, 0), uit_wait(uit_held, "held with its tooltip", 5000), {UIT_END},
};
static const UitStep UIT_TIP_ED_SPLIT[] = {
    uit_wait(uit_edit_scrub_ready, "the editor has the clip open", 30000), uit_do(uit_tip_adv), uit_settle(),
    uit_wheel("Split", 0, 1, 0), uit_wait(uit_held, "held with its tooltip", 5000), {UIT_END},
};

// The zoom keys, pressed as the window's key messages press them, 3 s apart: \ out to the whole buffer and back,
// Shift+\ in around the playhead, then \ out and back to that close view, then Ctrl+\ to an In and Out set around
// the playhead and back. Each way back lands on the view it left.
static void tl_zoom_key(i32 k); // timeline.cpp
static u64 g_uit_zk_t0;
static i32 g_uit_zk_n;
static i64 g_uit_zk_end, g_uit_zk_span;
static void uit_zk_start()
{
    Timeline &tl = g_app.timeline;
    i64 newest = tl.idx->seg_count ? tl.idx->segs[tl.idx->seg_count - 1].end_us : now_us();
    tl.follow = false;
    tl.playhead_us = newest - 150 * 1000000LL; // out of view
    tl.view_span_us = 120 * 1000000LL;
    tl.view_end_us = newest - 10 * 1000000LL;
    g_uit_zk_t0 = GetTickCount64() + 2000;
    g_uit_zk_n = 0;
}
static bool uit_zk_back_to(const char *what)
{
    const Timeline &tl = g_app.timeline;
    bool ok = tl.view_end_us == g_uit_zk_end && tl.view_span_us == g_uit_zk_span;
    if (!ok)
        log_line("uitest: the view ends %.3f s after the one left and is %.3f s long, not %.3f s",
                 (tl.view_end_us - g_uit_zk_end) / 1e6, tl.view_span_us / 1e6, g_uit_zk_span / 1e6);
    uit_check(ok, what);
    return ok;
}
// One step every 0.5 s or 3 s, by the schedule: a press, or a look at where it went
static bool uit_zk_pressed()
{
    static const i32 at_ms[] = {0, 3000, 3500, 6000, 6500, 9000, 12000, 12500, 15500, 16000, 19000, 19500, 22500};
    if (g_uit_zk_n >= (i32)COUNT(at_ms)) return true;
    if (GetTickCount64() < g_uit_zk_t0 + (u64)at_ms[g_uit_zk_n]) return false;
    Timeline &tl = g_app.timeline;
    switch (g_uit_zk_n++) {
    case 0: // \: out to the whole buffer, from the view kept to come back to
    case 5:
        g_uit_zk_end = tl.view_end_us, g_uit_zk_span = tl.view_span_us;
        tl_zoom_key(1);
        break;
    case 1: // \ again: back
    case 6: tl_zoom_key(1); break;
    case 2: uit_zk_back_to("\\ went back to the view before the whole buffer"); break;
    case 3: tl_zoom_key(2); break; // Shift+\.
    case 4:
        uit_check(tl.view_span_us < 60 * 1000000LL && tl.view_end_us - tl.view_span_us / 2 == tl.playhead_us,
                  "Shift+\\ zoomed in around the playhead");
        break;
    case 7: uit_zk_back_to("\\ went back to the close view"); break;
    case 8: // Ctrl+\: In to Out, 42 s around the playhead
        tl.sel_in = tl.playhead_us - 21 * 1000000LL, tl.sel_out = tl.playhead_us + 21 * 1000000LL;
        g_uit_zk_end = tl.view_end_us, g_uit_zk_span = tl.view_span_us;
        tl_zoom_key(3);
        break;
    case 9:
        uit_check(tl.view_span_us == 50 * 1000000LL && tl.view_end_us == tl.sel_out + 4 * 1000000LL,
                  "Ctrl+\\ zoomed to In and Out with a margin");
        break;
    case 10: tl_zoom_key(3); break;
    case 11:
        uit_zk_back_to("Ctrl+\\ went back to the view before");
        tl.sel_in = tl.sel_out = 0;
        break;
    default: break;
    }
    return false;
}
static const UitStep UIT_ZOOM_KEYS[] = {
    {UIT_DO, 0, 0, 0, 0, uit_zk_start},
    {UIT_WAIT, 0, uit_zk_pressed, "the zoom keys pressed", 30000},
    {UIT_END},
};

// The view bar's ends dragged far past the bar's own ends, on a minute of the view a minute back: the window drawn
// never goes past the bar (g_uit_vb_over, the most it went past in pixels), and the end not held stays where it was
static f32 g_uit_vb_over;
static i64 g_uit_vb_end, g_uit_vb_start;
static void tl_view_snap(); // timeline.cpp
static void uit_vb_start()
{
    Timeline &tl = g_app.timeline;
    i64 newest = tl.idx->segs[tl.idx->seg_count - 1].end_us;
    tl.follow = false;
    tl.playhead_us = newest - 90 * 1000000LL;
    tl.view_span_us = 60 * 1000000LL;
    tl.view_end_us = newest - 60 * 1000000LL;
    tl_view_snap(); // shown there at once, not eased to: a drag starts from the view drawn
}
static void uit_vb_mark()
{
    const Timeline &tl = g_app.timeline;
    g_uit_vb_over = 0;
    g_uit_vb_end = tl.view_end_us;
    g_uit_vb_start = tl.view_end_us - tl.view_span_us;
}
static void uit_vb_check(const char *grip, bool start_held)
{
    const Timeline &tl = g_app.timeline;
    char what[160];
    log_line("uitest: the view bar's window went %.1f px past the bar; the view is %.1f s, ending %.1f s after "
             "it did", g_uit_vb_over, tl.view_span_us / 1e6, (tl.view_end_us - g_uit_vb_end) / 1e6);
    snprintf(what, sizeof what, "the %s grip dragged past the bar's end kept the window on the bar", grip);
    uit_check(g_uit_vb_over <= 1, what);
    snprintf(what, sizeof what, "dragging the %s grip left the other end where it was", grip);
    uit_check(start_held ? tl.view_end_us == g_uit_vb_end : tl.view_end_us - tl.view_span_us == g_uit_vb_start, what);
}
static void uit_vb_check_start() { uit_vb_check("left", true); }
static void uit_vb_check_end() { uit_vb_check("right", false); }
static const UitStep UIT_VIEWBAR_ENDS[] = {
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 20000), uit_do(uit_vb_start), uit_settle(1500),
    uit_do(uit_vb_mark), uit_drag("View bar start", -3000, 0, 40), uit_settle(1500), uit_do(uit_vb_check_start),
    uit_do(uit_vb_start), uit_settle(1500),
    uit_do(uit_vb_mark), uit_drag("View bar end", 3000, 0, 40), uit_settle(1500), uit_do(uit_vb_check_end),
    {UIT_END},
};
// For a shot: the left grip dragged far past the bar's start and let go there
static const UitStep UIT_VIEWBAR_LEFT[] = {
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 20000), uit_do(uit_vb_start), uit_settle(1500),
    uit_do(uit_vb_mark), uit_drag("View bar start", -3000, 0, 40), uit_settle(1500), uit_do(uit_vb_check_start),
    {UIT_END},
};

// Storage, as a new player sets it: the first-run setup's folder page given <home>\store-a (a folder on another
// drive, say), then Options > Storage's Buffer folder given <home>\store-b\Rekodr. Rekodr makes one Rekodr folder in
// store-a with the buffer in it, then puts the buffer in store-b\Rekodr\buffer; the footage goes along each time and
// the Timeline shows it. Every folder made under both is logged ("uitest: folder ...").
static void show_page(char *arg); // main.cpp
static char g_uit_store_a[MAX_PATH * 3], g_uit_store_b[MAX_PATH * 3];
static Path g_uit_store_home;
static void uit_store_show(const char *page)
{
    char arg[32];
    str_set(arg, page);
    show_page(arg);
}
static void uit_store_start()
{
    GetEnvironmentVariableW(L"REKODR_HOME", g_uit_store_home.s, MAX_PATH);
    char home[MAX_PATH * 3];
    wide_to_utf8(g_uit_store_home.s, home, sizeof home);
    snprintf(g_uit_store_a, sizeof g_uit_store_a, "%s\\store-a\n", home);
    snprintf(g_uit_store_b, sizeof g_uit_store_b, "%s\\store-b\\Rekodr\n", home);
    // One made-up drive card, C:, where the copy's folder already is: a click on it changes nothing, and no click
    // can land on a real drive's card
    uit_store_show("setup-folder-drives-1");
}
static bool uit_store_at(const wchar_t *save, const wchar_t *buffer)
{
    const Config &c = g_app.config;
    if (save && _wcsicmp(c.save_dir.s, path_join(g_uit_store_home, save).s)) return false;
    return !bm_busy() && !_wcsicmp(c.buffer_dir.s, path_join(g_uit_store_home, buffer).s);
}
static bool uit_store_a_set() { return uit_store_at(L"store-a\\Rekodr", L"store-a\\Rekodr\\buffer"); }
static bool uit_store_b_set() { return uit_store_at(0, L"store-b\\Rekodr\\buffer"); }
static void uit_store_timeline() { uit_store_show("timeline"); }
// What the copy has now, in the log
static void uit_store_say()
{
    char save[MAX_PATH * 3], buf[MAX_PATH * 3];
    wide_to_utf8(g_app.config.save_dir.s, save, sizeof save);
    wide_to_utf8(g_app.config.buffer_dir.s, buf, sizeof buf);
    log_line("uitest: save folder %s, buffer %s, setup %s, a move %s", save, buf, g_app.ui.setup_open ? "open" : "shut",
             bm_busy() ? "running" : "idle");
}
static void uit_store_options() { uit_store_show("storage"); }
static bool uit_store_footage()
{
    const Timeline &tl = g_app.timeline;
    return tl.idx && tl.idx->seg_count > 0 && bm_has_buffer(g_app.config.buffer_dir);
}
// The folders under `dir`, three deep, each logged by its path under the test home
static void uit_store_list(const Path &dir, i32 depth)
{
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW(path_join(dir, L"*").s, &f);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !wcscmp(f.cFileName, L".") || !wcscmp(f.cFileName, L".."))
            continue;
        Path sub = path_join(dir, f.cFileName);
        char rel[MAX_PATH * 3];
        wide_to_utf8(sub.s + wcslen(g_uit_store_home.s) + 1, rel, sizeof rel);
        log_line("uitest: folder %s", rel);
        if (depth > 1) uit_store_list(sub, depth - 1);
    } while (FindNextFileW(h, &f));
    FindClose(h);
}
static void uit_store_report()
{
    Path a = path_join(g_uit_store_home, L"store-a"), b = path_join(g_uit_store_home, L"store-b");
    uit_store_list(a, 3);
    uit_store_list(b, 3);
    Path old = path_join(g_uit_store_home, L"store-a\\Rekodr\\buffer");
    uit_check(!bm_has_buffer(old), "no footage was left behind in store-a's buffer");
}
static const UitStep UIT_STORAGE[] = {
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 20000), uit_do(uit_store_start),
    uit_wait(uit_held, "the setup's folder page is up", 5000), uit_do(uit_store_say), uit_click("Setup folder box"), uit_settle(500), uit_key(ImGuiKey_A, 0, true),
    {UIT_TYPE, 0, 0, 0, 0, 0, 0, 0, 0, g_uit_store_a}, uit_settle(500), uit_do(uit_store_say),
    uit_wait(uit_store_a_set, "setup: the save folder and the buffer went into store-a\\Rekodr", 60000),
    uit_do(uit_store_timeline), uit_wait(uit_store_footage, "the Timeline shows the footage after the setup", 20000),
    uit_do(uit_store_options), uit_wait(uit_held, "Options > Storage is up", 5000), uit_click("Buffer folder box"), uit_settle(500),
    uit_key(ImGuiKey_A, 0, true), {UIT_TYPE, 0, 0, 0, 0, 0, 0, 0, 0, g_uit_store_b},
    uit_settle(500), uit_do(uit_store_say),
    uit_wait(uit_store_b_set, "Options: the buffer went into store-b\\Rekodr\\buffer", 60000), uit_settle(1500),
    uit_do(uit_store_timeline), uit_wait(uit_store_footage, "the Timeline shows the footage after the move", 20000),
    uit_do(uit_store_report), uit_settle(1000), {UIT_END},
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

// The live edge, measured for UIT_LIVE_MS of frames: how far the footage drawn and the live playhead trail now, and
// the footage's biggest jump forward from one frame to the next
static const u64 UIT_LIVE_MS = 10000;
static struct {
    bool on;
    u64  t0;
    i32  frames;
    i64  foot_lag, play_lag, step, last_end;
} g_uit_live;

static void uit_live_frame()
{
    const UitSeen &s = g_uit_seen_last;
    if (!g_uit_live.on || !s.drawn_at || !s.foot_end) return;
    g_uit_live.frames++;
    g_uit_live.foot_lag = ImMax(g_uit_live.foot_lag, s.drawn_at - s.foot_end);
    if (s.live_play) g_uit_live.play_lag = ImMax(g_uit_live.play_lag, s.drawn_at - s.live_play);
    if (g_uit_live.last_end) g_uit_live.step = ImMax(g_uit_live.step, s.foot_end - g_uit_live.last_end);
    g_uit_live.last_end = s.foot_end;
}

// Live, on the newest 30 s, following now
static void uit_live_on()
{
    Timeline &tl = g_app.timeline;
    tl.playhead_us = 0;
    tl.follow = true;
    tl.view_span_us = 30 * 1000000LL;
    tl.view_end_us = now_us();
}
static bool uit_recording()
{
    return g_app.recorder.recording && g_app.timeline.idx && g_app.timeline.idx->seg_count > 1;
}
static void uit_live_start()
{
    g_uit_live = {};
    g_uit_live.on = true;
    g_uit_live.t0 = GetTickCount64();
}
static bool uit_live_done() { return GetTickCount64() - g_uit_live.t0 >= UIT_LIVE_MS; }
static void uit_live_report()
{
    g_uit_live.on = false;
    log_line("uitest: live edge: %d frames in %llu ms, footage trails now by %lld ms at most, the playhead by %lld ms, "
             "the footage's biggest step %lld ms", g_uit_live.frames, UIT_LIVE_MS, g_uit_live.foot_lag / 1000,
             g_uit_live.play_lag / 1000, g_uit_live.step / 1000);
    char line[160];
    snprintf(line, sizeof line, "the footage reaches now, within 100 ms (%lld)", g_uit_live.foot_lag / 1000);
    uit_check(g_uit_live.foot_lag <= 100000, line);
    snprintf(line, sizeof line, "the live playhead is at now, within 50 ms (%lld)", g_uit_live.play_lag / 1000);
    uit_check(g_uit_live.play_lag <= 50000, line);
    snprintf(line, sizeof line, "the footage grows in steps of 100 ms at most (%lld)", g_uit_live.step / 1000);
    uit_check(g_uit_live.step <= 100000, line);
}
static const UitStep UIT_LIVE[] = {
    {UIT_WAIT, 0, uit_recording, "the test copy records and the Timeline has its footage", 30000},
    {UIT_DO, 0, 0, 0, 0, uit_live_on},
    {UIT_DO, 0, 0, 0, 0, uit_live_start},
    {UIT_WAIT, 0, uit_live_done, "the live edge was measured", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_live_report},
    {UIT_END},
};

// Every lane at the live edge, measured for UIT_LANES_MS: the Timeline names each lane as it draws it (uit_lane: the
// Video row and its colours, the Game row, Saved, each data row, each sound lane's bars and its waveform) with its
// newest stretch drawn, start and end. Per lane, from one frame to the next: how often its end moved on (and back),
// its biggest jump (how much further it moved on than the clock did), how far its end trailed now from its first
// move on to its last, and the longest stretch that came in at once (a lane, or a new stretch in it, that came in
// already that long). A lane is growing at the live edge, and checked, once it moved on UIT_LANE_GROWS times and
// came within a second of now; one that ended (a copied stream, an app gone quiet) isn't. The longest gap between
// frames and the times the sound lanes were laid out again are logged too, with the most a sound lane's name moved
// in one frame (the lanes not scrolled): a new lane moves those below it, which must ease, never jump. live-start
// measures the same for 20 s from a Record after a pause, and when each lane first drew the new run.
static const u64 UIT_LANES_MS = 60000;
static const i32 UIT_LANE_GROWS = 3;
struct UitLaneStat {
    char name[40];
    i32  frames, moves, back; // frames drawn, its end moved on in, moved back in
    i64  jump, lag, pend;     // biggest jump, most behind now, behind now since its last move on
    i64  came, z;             // the longest stretch that came in at once; its end in the frame before
    bool reached;             // came within a second of now
};
static struct {
    bool on;
    u64  t0, ms;    // measured from t0 (GetTickCount64) for ms
    i64  record_us; // live-start: when Record was pressed (wall clock), else 0
    i64  first[48]; // live-start: when each lane (stat) first drew the new run, 0 = not yet
    struct { char name[40]; f32 y; } top[48], was_top[48]; // the sound lanes' names' tops, this frame and the last
    i32  top_n, was_n;
    f32  scroll, was_scroll, step; // the lanes' scroll; the most a lane moved in one frame
    char step_name[40];
    i32  frames, n, lane_n, shown, relaid;
    f32  line_h;
    i64  now, was, gap; // the frame being drawn: its now; the frame before's; the longest gap between them
    struct { char name[40]; i64 a, z; } lane[48]; // and its lanes' newest stretches
    UitLaneStat stat[48];
} g_uit_ll;

static bool uit_lanes_on() { return g_uit_ll.on; }

// Sound lane `name`'s name drawn with its top at y, the lanes scrolled by `scroll`
static void uit_lane_top(const char *name, f32 y, f32 scroll)
{
    auto &m = g_uit_ll;
    if (!m.on || m.top_n == (i32)COUNT(m.top)) return;
    str_set(m.top[m.top_n].name, name);
    m.top[m.top_n++].y = y;
    m.scroll = scroll;
}

// The frame being drawn: its now, and how many sound lanes show at what height
static void uit_lanes_frame(i64 now, i32 shown, f32 line_h)
{
    if (!g_uit_ll.on) return;
    g_uit_ll.now = now;
    if (g_uit_ll.frames && (shown != g_uit_ll.shown || line_h != g_uit_ll.line_h)) g_uit_ll.relaid++;
    g_uit_ll.shown = shown, g_uit_ll.line_h = line_h;
}

// Lane `name` drew a stretch from a to z this frame
static void uit_lane(const char *name, i64 a, i64 z)
{
    if (!g_uit_ll.on || z <= a) return;
    for (i32 i = 0; i < g_uit_ll.lane_n; i++) {
        auto &l = g_uit_ll.lane[i];
        if (strcmp(l.name, name)) continue;
        if (z > l.z) l.a = a, l.z = z;
        return;
    }
    if (g_uit_ll.lane_n == (i32)COUNT(g_uit_ll.lane)) return;
    auto &l = g_uit_ll.lane[g_uit_ll.lane_n++];
    str_set(l.name, name);
    l.a = a, l.z = z;
}

// At the start of a frame: the frame before's lanes, measured
static void uit_ll_frame()
{
    auto &m = g_uit_ll;
    if (!m.on || !m.lane_n) return;
    m.frames++;
    i64 clock = m.was ? m.now - m.was : 0;
    m.gap = ImMax(m.gap, clock);
    for (i32 i = 0; i < m.lane_n; i++) {
        const auto &l = m.lane[i];
        i32 k = 0;
        while (k < m.n && strcmp(m.stat[k].name, l.name)) k++;
        if (k == m.n) {
            if (m.n == (i32)COUNT(m.stat)) continue;
            m.stat[m.n] = {};
            str_set(m.stat[m.n].name, l.name);
            m.first[m.n] = 0;
            m.n++;
        }
        UitLaneStat &s = m.stat[k];
        if (m.record_us && !m.first[k] && l.z > m.record_us && l.a >= m.record_us - 1000000) m.first[k] = m.now;
        i64 lag = m.now - l.z;
        if (lag < 1000000) s.reached = true;
        if (s.frames && l.z > s.z) {
            s.moves++;
            if (l.a > s.z) s.came = ImMax(s.came, l.z - l.a); // a new stretch
            else s.jump = ImMax(s.jump, l.z - s.z - clock);
            s.lag = ImMax(ImMax(s.lag, s.pend), lag);
            s.pend = 0;
        } else if (s.moves) s.pend = ImMax(s.pend, lag);
        if (!s.frames && m.frames > 1) s.came = ImMax(s.came, l.z - l.a); // a lane that came in
        if (s.frames && l.z < s.z) s.back++;
        s.frames++;
        s.z = l.z;
    }
    m.was = m.now;
    m.lane_n = 0;
    for (i32 i = 0; i < m.top_n && m.scroll == m.was_scroll; i++)
        for (i32 j = 0; j < m.was_n; j++)
            if (!strcmp(m.top[i].name, m.was_top[j].name) && fabsf(m.top[i].y - m.was_top[j].y) > m.step) {
                m.step = fabsf(m.top[i].y - m.was_top[j].y);
                str_set(m.step_name, m.top[i].name);
            }
    memcpy(m.was_top, m.top, sizeof m.top);
    m.was_n = m.top_n, m.top_n = 0, m.was_scroll = m.scroll;
}

static void uit_ll_start()
{
    g_uit_ll = {};
    g_uit_ll.on = true;
    g_uit_ll.t0 = GetTickCount64();
    g_uit_ll.ms = UIT_LANES_MS;
}
static bool uit_ll_done() { return GetTickCount64() - g_uit_ll.t0 >= g_uit_ll.ms; }
static void uit_ll_report()
{
    auto &m = g_uit_ll;
    m.on = false;
    log_line("uitest: live lanes: %d frames in %llu ms, the longest gap between them %lld ms, %d lanes, the sound "
             "lanes laid out again %d times, a lane moved %.1f px at most in one frame (%s; lanes %.0f px high)",
             m.frames, m.ms, m.gap / 1000, m.n, m.relaid, m.step, m.step_name[0] ? m.step_name : "none", m.line_h);
    char moved[160];
    snprintf(moved, sizeof moved,
             "the lanes ease when laid out again: none moved over half a lane in a frame (%.1f px)", m.step);
    if (m.relaid) uit_check(m.step <= m.line_h / 2, moved);
    for (i32 k = 0; m.record_us && k < m.n; k++)
        if (m.first[k])
            log_line("uitest: lane %s: the new run drawn %lld ms after Record", m.stat[k].name,
                     (m.first[k] - m.record_us) / 1000);
    char line[200];
    for (i32 k = 0; k < m.n; k++) {
        const UitLaneStat &s = m.stat[k];
        bool growing = s.moves >= UIT_LANE_GROWS && s.reached;
        log_line("uitest: lane %s: drawn in %d frames, moved on in %d and back in %d, biggest jump %lld ms, trails now "
                 "by %lld ms at most, %lld ms came in at once%s", s.name, s.frames, s.moves, s.back, s.jump / 1000,
                 s.lag / 1000, s.came / 1000, growing ? "" : " (not growing at the live edge)");
        if (!growing) continue;
        snprintf(line, sizeof line, "lane %s grows with the clock, jumps of 50 ms at most (%lld)", s.name, s.jump / 1000);
        uit_check(s.jump <= 50000, line);
        snprintf(line, sizeof line, "lane %s reaches now, within 250 ms (%lld)", s.name, s.lag / 1000);
        uit_check(s.lag <= 250000, line);
        snprintf(line, sizeof line, "lane %s has no stretch come in at once over 250 ms (%lld)", s.name, s.came / 1000);
        uit_check(s.came <= 250000, line);
    }
    uit_check(m.frames > 0 && m.n > 0, "the Timeline drew its lanes while recording");
}
// The copy records and the Timeline draws its own footage up to now (not only the copied buffer's)
static bool uit_ll_ready()
{
    const BufferIdx *b = g_app.timeline.idx;
    return uit_recording() && b->segs[b->seg_count - 1].end_us > now_us() - 8 * 1000000LL;
}
// live-start: Record pressed after a pause, the lanes measured for 20 s from the press. The Video row must show the
// new run within 2 s of the press (its first frame comes about 0.3 s in), growing from there
static void command_pause(const char *cmd, char *); // main.cpp
static void uit_ls_pause() { command_pause("pause", 0); }
static bool uit_ls_paused() { return g_app.recorder.paused && !g_app.recorder.recording && !g_app.recorder.frame0_us; }
static void uit_ls_record()
{
    uit_ll_start();
    g_uit_ll.ms = 20000;
    g_uit_ll.record_us = now_us();
    command_pause("resume", 0);
}
static void uit_ls_report()
{
    uit_ll_report();
    const auto &m = g_uit_ll;
    i64 video = 0;
    for (i32 k = 0; k < m.n; k++)
        if (!strcmp(m.stat[k].name, "Video")) video = m.first[k];
    char line[120];
    snprintf(line, sizeof line, "the Video row shows the new run within 2 s of Record (%lld ms)",
             video ? (video - m.record_us) / 1000 : -1);
    uit_check(video && video - m.record_us <= 2000000, line);
}
static const UitStep UIT_LIVE_START[] = {
    {UIT_WAIT, 0, uit_ll_ready, "the test copy records and the Timeline has its footage up to now", 40000},
    {UIT_DO, 0, 0, 0, 0, uit_live_on},
    {UIT_DO, 0, 0, 0, 0, uit_ls_pause},
    {UIT_WAIT, 0, uit_ls_paused, "the recording paused", 15000},
    {UIT_SETTLE, 0, 0, 0, 3000},
    {UIT_DO, 0, 0, 0, 0, uit_ls_record},
    {UIT_WAIT, 0, uit_ll_done, "20 s from Record were measured", 30000},
    {UIT_DO, 0, 0, 0, 0, uit_ls_report},
    {UIT_END},
};

static const UitStep UIT_LIVE_LANES[] = {
    {UIT_WAIT, 0, uit_ll_ready, "the test copy records and the Timeline has its footage up to now", 40000},
    {UIT_DO, 0, 0, 0, 0, uit_live_on},
    {UIT_SETTLE, 0, 0, 0, 3000},
    {UIT_DO, 0, 0, 0, 0, uit_ll_start},
    {UIT_WAIT, 0, uit_ll_done, "a minute of every lane at Live was measured", 70000},
    {UIT_DO, 0, 0, 0, 0, uit_ll_report},
    {UIT_END},
};

// The video row's style menu: each pick shows, and the last (colours) is kept for uitest video-style-kept
static bool uit_colours_shown() { return g_app.config.timeline_colours && g_uit_seen_last.colour_steps > 0; }
static bool uit_thumbs_shown() { return !g_app.config.timeline_colours && g_uit_seen_last.thumbs > 0; }
static bool uit_colours_kept() { return g_app.config.timeline_colours; }
static bool uit_video_menu_open() { return uit_find("Colours") && uit_find("Thumbnails"); }

static const UitStep UIT_VIDEO_STYLE[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_view_close},
    {UIT_RCLICK, "Video"},
    {UIT_WAIT, 0, uit_video_menu_open, "a right-click on Video opens Thumbnails / Colours", 3000},
    {UIT_CLICK, "Colours"},
    {UIT_WAIT, 0, uit_colours_shown, "Colours shows the colour strip", 60000},
    {UIT_RCLICK, "Video"},
    {UIT_CLICK, "Thumbnails"},
    {UIT_WAIT, 0, uit_thumbs_shown, "Thumbnails shows frames", 30000},
    {UIT_RCLICK, "Video"},
    {UIT_CLICK, "Colours"},
    {UIT_WAIT, 0, uit_colours_shown, "Colours shows the colour strip again", 60000},
    {UIT_END},
};
// The video row as its style shows it, on the newest 2 minutes: for a screenshot of either style
static bool uit_row_shown() { return uit_colours_shown() || uit_thumbs_shown(); }
static const UitStep UIT_VIDEO_ROW[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_view_close},
    {UIT_WAIT, 0, uit_row_shown, "the video row shows its colours or frames", 60000},
    {UIT_END},
};
// The waveform of footage whose chunks were taken away (uitest.ps1 leaves the copy's streams only their sound): the
// Timeline builds chunks for what's in view and draws them
static bool uit_waves_built()
{
    const Timeline &tl = g_app.timeline;
    if (!tl.idx || g_uit_seen_last.wave_cols <= 0) return false;
    for (i32 st = 0; st < tl.idx->stream_count; st++) {
        wchar_t wdir[128];
        utf8_to_wide(tl.idx->streams[st].dir, wdir, COUNT(wdir));
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileW(path_join(path_join(path_join(tl.idx_dir, L"audio"), wdir), L"w_*.wave").s, &fd);
        if (f == INVALID_HANDLE_VALUE) continue;
        FindClose(f);
        return true;
    }
    return false;
}
// While chunks arrive, frame by frame: the waveform's columns drawn never fall below half the most drawn so far
static struct {
    i64 t0;
    i32 top, frames, dips, low;
} g_uit_blink;
static bool uit_blink_watch()
{
    i32 w = g_uit_seen_last.wave_cols;
    if (!g_uit_blink.t0 && w > 0) g_uit_blink = {now_us(), w, 0, 0, w};
    if (!g_uit_blink.t0) return false;
    g_uit_blink.frames++;
    if (w > g_uit_blink.top) g_uit_blink.top = w;
    if (w * 2 < g_uit_blink.top) g_uit_blink.dips++;
    if (w < g_uit_blink.low || g_uit_blink.low <= 0) g_uit_blink.low = w;
    return now_us() - g_uit_blink.t0 > 8000000;
}
static void uit_blink_report()
{
    log_line("uitest: waves: %d frames over 8 s, %d to %d columns, %d frames under half the most", g_uit_blink.frames,
             g_uit_blink.low, g_uit_blink.top, g_uit_blink.dips);
    uit_check(g_uit_blink.frames > 0 && g_uit_blink.dips == 0, "the waveform never blinks while chunks arrive");
}
static const UitStep UIT_WAVES[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_view_close},
    {UIT_WAIT, 0, uit_blink_watch, "the waveform was watched for 8 s from its first columns", 60000},
    {UIT_DO, 0, 0, 0, 0, uit_blink_report},
    {UIT_WAIT, 0, uit_waves_built, "waveform chunks are built from the sound and drawn", 60000},
    {UIT_END},
};
// Solo on a game's row (an app's when there's no game), and the mic's menu open: for screenshots of each
static void tl_lane_solo_toggle(i32 k, bool summed); // timeline.cpp
static bool uit_solo_on() { return g_app.timeline.solo[0] != 0; }
static void uit_solo_game()
{
    const Timeline &tl = g_app.timeline;
    bool summed = g_app.config.timeline_simple;
    i32 pick = -1;
    for (i32 r = 0; r < tl.row_count && pick < 0; r++)
        if (tl.rows[r].kind == KIND_GAME) pick = r;
    for (i32 r = 0; r < tl.row_count && pick < 0; r++)
        if (tl.rows[r].kind == KIND_APP) pick = r;
    if (pick >= 0) tl_lane_solo_toggle(summed ? tl.rows[pick].kind : pick, summed);
}
static bool uit_mic_menu_open() { return uit_find("With effects") && uit_find("Raw"); }
static const UitStep UIT_SOLO[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_view_close},
    {UIT_DO, 0, 0, 0, 0, uit_solo_game},
    {UIT_WAIT, 0, uit_solo_on, "a row is soloed", 3000},
    {UIT_END},
};
static const UitStep UIT_MIC_MENU[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_view_close},
    {UIT_CLICK, "micpick"},
    {UIT_WAIT, 0, uit_mic_menu_open, "the mic's menu lists With effects and Raw", 3000},
    {UIT_END},
};
// The colour strip of footage the copy recorded with the Timeline closed, on the newest 2 minutes: it shows at once,
// its colours read by the background fill (uitest.ps1 colours-bg checks its run's colours file before and the
// strip's own reading after)
static const UitStep UIT_COLOURS_BG[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_view_close},
    {UIT_WAIT, 0, uit_colours_shown, "the colour strip shows at once", 3000},
    uit_settle(2000),
    {UIT_END},
};
// The Video menu's colour sliders: all four are there under Colours, and a drag to the right on Brightness brightens
// the strip and is kept in the settings; the menu is left open for the screenshot
static bool uit_bright_shown()
{
    return uit_find("Brightness") && uit_find("Vividness") && uit_find("Darkest allowed") && uit_find("Blend");
}
static f32 g_uit_bright_was;
static void uit_bright_note() { g_uit_bright_was = g_app.config.timeline_col_bright; }
static bool uit_bright_up() { return g_app.config.timeline_col_bright > g_uit_bright_was + 0.1f; }
static const UitStep UIT_COLOUR_BRIGHT[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_view_close},
    {UIT_WAIT, 0, uit_colours_shown, "the colour strip shows", 60000},
    {UIT_RCLICK, "Video"},
    {UIT_WAIT, 0, uit_bright_shown, "the Video menu has its four colour sliders", 3000},
    {UIT_DO, 0, 0, 0, 0, uit_bright_note},
    uit_drag("Brightness", 40, 0, 10),
    {UIT_WAIT, 0, uit_bright_up, "a drag to the right raises Brightness", 3000},
    uit_settle(1500),
    {UIT_END},
};
static const UitStep UIT_VIDEO_STYLE_KEPT[] = {
    {UIT_WAIT, 0, uit_colours_kept, "Colours is still picked after a restart", 3000},
    {UIT_WAIT, 0, uit_colours_shown, "the colour strip shows after a restart", 60000},
    {UIT_END},
};

// ---------------------------------------------------------------------------------------------------------------
// Responsiveness: each script times the main interactions of one part of the app (see the top of this file).

static void lib_set_view(LibView v); // library.cpp

static void uit_show_library()
{
    g_app.ui.screen = SCREEN_LIBRARY;
    if (g_app.library.view != LIB_CLIPS) lib_set_view(LIB_CLIPS);
}
// The Library on show with its first card inside the window, where it has stayed for 3 frames: a card's place in
// the frames just after the page changes can be far outside it, and a click there hits nothing
static bool uit_library_ready()
{
    static ImVec2 at;
    static u32 seen_frame, still;
    const UitTarget *t = g_app.ui.screen == SCREEN_LIBRARY ? uit_find("card 0") : 0;
    ImVec2 size = ImGui::GetIO().DisplaySize;
    if (!t || t->a.x < 0 || t->a.y < 0 || t->z.x > size.x || t->z.y > size.y) {
        still = 0;
        return false;
    }
    if (t->frame != seen_frame) {
        still = t->a.x == at.x && t->a.y == at.y ? still + 1 : 0;
        at = t->a, seen_frame = t->frame;
    }
    return still >= 3;
}
static bool uit_editor_ready()
{
    const Player &p = g_app.editor.player;
    return g_app.ui.screen == SCREEN_EDITOR && p.loaded && p.frame_ready;
}
static bool uit_menu_open() { return uit_find("Rename") != 0; }
static bool uit_card_renamed()
{
    const Library &lib = g_app.library;
    for (i32 i = 0; i < lib.item_count; i++)
        if (!strcmp(lib.items[i].name, "uitest rename")) return true;
    return false;
}
static bool uit_card_playing() { return g_app.library.player.open; }
// Renamed in the player's title: it plays on, the file under its new name
static bool uit_title_renamed()
{
    const Library &lib = g_app.library;
    return lib.player.open && !strcmp(lib.playing.name, "uitest title") && wcsstr(lib.player.path.s, L"uitest title");
}

// The window this much bigger or smaller, timed as `name`; it keeps its place and never takes focus
static void uit_resize(i32 dw, i32 dh, const char *name)
{
    RECT r;
    if (!GetWindowRect(g_app.ui.hwnd, &r)) return;
    uit_time_start(name);
    SetWindowPos(g_app.ui.hwnd, 0, 0, 0, r.right - r.left + dw, r.bottom - r.top + dh,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}
static void uit_shrink() { uit_resize(-400, -200, "window smaller"); }
static void uit_grow() { uit_resize(400, 200, "window bigger"); }
// The window big enough that the preview is bigger than its small frames (TL_FRAME_W)
static void uit_scrub_grow() { uit_resize(600, 260, "window bigger"); }

// A selection of 20 s near the newest footage, for the save panel
static void uit_select()
{
    Timeline &tl = g_app.timeline;
    if (!tl.idx || !tl.idx->seg_count) return;
    tl.follow = false;
    tl.view_span_us = 5 * 60 * 1000000LL;
    tl.view_end_us = tl.idx->newest_us + 10 * 1000000LL;
    tl.sel_in = tl.idx->newest_us - 60 * 1000000LL;
    tl.sel_out = tl.sel_in + 20 * 1000000LL;
}

static const UitStep UIT_PAGES[] = {
    uit_do(uit_show_library),
    uit_wait(uit_library_ready, "the Library shows its cards", 20000),
    uit_settle(),
    uit_click("Timeline", "page Library -> Timeline (first)"), uit_settle(),
    uit_click("Options", "page Timeline -> Options (first)"), uit_settle(),
    uit_click("Library", "page Options -> Library"), uit_settle(),
    uit_click("Timeline", "page Library -> Timeline"), uit_settle(),
    uit_click("Options", "page Timeline -> Options"), uit_settle(),
    uit_click("Library", "page Options -> Library (again)"), uit_settle(),
    {UIT_END},
};

static const UitStep UIT_LIBRARY[] = {
    uit_do(uit_show_library),
    uit_wait(uit_library_ready, "the Library shows its cards", 20000),
    uit_settle(),
    uit_click("view", "Library: Sessions"), uit_settle(),
    uit_click("view", "Library: Clips"), uit_settle(),
    uit_click("range", "Library: the date list opens"), uit_settle(),
    uit_click("This week", "Library: This week"), uit_settle(),
    uit_click("range"), uit_settle(),
    uit_click("All time", "Library: All time"), uit_settle(),
    uit_click("sort", "Library: the order list opens"), uit_settle(),
    uit_click("Oldest", "Library: Oldest first"), uit_settle(),
    uit_click("sort"), uit_settle(),
    uit_click("Newest", "Library: Newest first"), uit_settle(),
    uit_click("game 1", "Library: the first game"), uit_settle(),
    uit_click("game 0", "Library: All games"), uit_settle(),
    uit_click("search"), uit_settle(),
    uit_type("a", "Library: search, 1st letter"), uit_settle(),
    uit_type("p", "Library: search, 2nd letter"), uit_settle(),
    uit_type("e", "Library: search, 3rd letter"), uit_settle(),
    uit_key(ImGuiKey_A, 0, true), uit_key(ImGuiKey_Backspace, "Library: search cleared"), uit_settle(),
    uit_key(ImGuiKey_Escape), uit_settle(),
    uit_wheel("grid", -1, 40, "Library: scroll down"), uit_settle(),
    uit_wheel("grid", 1, 40, "Library: scroll up"), uit_settle(),
    {UIT_END},
};

static const UitStep UIT_MENUS[] = {
    uit_do(uit_show_library),
    uit_wait(uit_library_ready, "the Library shows its cards", 20000),
    uit_settle(),
    uit_rclick("card 0", "Library: a card's menu opens"), uit_settle(),
    uit_wait(uit_menu_open, "a right-click on a card opens its menu", 3000),
    uit_key(ImGuiKey_Escape, "Library: the menu closes"), uit_settle(),
    uit_rclick("card 0"), uit_settle(),
    uit_click("Rename", "Library: Rename starts"), uit_settle(),
    uit_type("uitest rename\n", "Library: a name typed and kept"), uit_settle(),
    uit_wait(uit_card_renamed, "a renamed card takes its new name", 5000),
    uit_rclick("game 1", "Library: a game's menu"), uit_settle(),
    uit_key(ImGuiKey_Escape), uit_settle(),
    uit_click("card 0"),
    uit_wait(uit_card_playing, "a click on a card plays it", 20000),
    uit_settle(),
    uit_dclick("player title"), uit_settle(),
    uit_type("uitest title\n", "Library: the player's title renamed"), uit_settle(),
    uit_wait(uit_title_renamed, "a clip renamed in the player plays on under its new name", 5000),
    {UIT_END},
};

// Deleting a card's clip, from a fresh Library and just after it played: it needs two clips
static i32 g_uit_cards, g_uit_cached;

// The files in the library's cache (Thumbnails\c-<key>.*), and whether each is of a listed card (its key, or its file's
// size and time)
static i32 uit_cached(bool *all_listed)
{
    const Library &lib = g_app.library;
    Path dir = cache_path(CACHE_THUMBS);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(dir, L"c-*").s, &fd);
    i32 n = 0;
    *all_listed = true;
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        u64 key = wcstoull(fd.cFileName + 2, 0, 16);
        bool listed = false;
        for (i32 i = 0; i < lib.item_count && !listed; i++) {
            const LibItem &it = lib.items[i];
            listed = it.key == key ||
                     fnv64(&it.mtime_us, sizeof it.mtime_us, fnv64(&it.size, sizeof it.size)) == key;
        }
        *all_listed &= listed;
        n++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}
static void uit_cards_mark()
{
    bool all;
    g_uit_cards = g_app.library.item_count;
    g_uit_cached = uit_cached(&all);
}
static bool uit_card_gone() { return g_app.library.item_count == g_uit_cards - 1 && !g_app.library.deleting; }
static bool uit_cache_gone()
{
    bool all;
    return uit_cached(&all) < g_uit_cached && all;
}
static const UitStep UIT_DELETE[] = {
    uit_do(uit_show_library),
    uit_wait(uit_library_ready, "the Library shows its cards", 20000),
    uit_settle(),
    uit_do(uit_cards_mark),
    uit_rclick("card 0"), uit_settle(),
    uit_click("Delete..."), uit_settle(),
    uit_click("Delete"), uit_settle(),
    uit_wait(uit_card_gone, "a card's Delete takes its clip away", 10000),
    uit_wait(uit_cache_gone, "its pictures in the cache go with it", 5000),
    uit_do(uit_cards_mark),
    uit_click("card 0"),
    uit_wait(uit_card_playing, "a click on a card plays it", 20000),
    uit_settle(1000),
    uit_click("back"), uit_settle(),
    uit_rclick("card 0"), uit_settle(),
    uit_click("Delete..."), uit_settle(),
    uit_click("Delete"), uit_settle(),
    uit_wait(uit_card_gone, "a clip just played deletes too", 10000),
    uit_wait(uit_cache_gone, "the played clip's pictures in the cache go with it", 5000),
    {UIT_END},
};

// Deletes that Ctrl+Z takes back: two cards, one after the other, then two presses, each bringing one back from
// the Recycle Bin. Run where deleting sends files to a Recycle Bin (uitest.ps1 runs it in the test machine).
static bool uit_card_back() { return g_app.library.item_count == g_uit_cards && !g_app.library.deleting; }
static i32  g_uit_cards_full;
static void uit_cards_full() { g_uit_cards_full = g_app.library.item_count; }
static bool uit_cards_all_back() { return g_app.library.item_count == g_uit_cards_full && !g_app.library.deleting; }
static const UitStep UIT_DELETE_UNDO[] = {
    uit_do(uit_show_library),
    uit_wait(uit_library_ready, "the Library shows its cards", 20000),
    uit_settle(),
    uit_do(uit_cards_full),
    uit_do(uit_cards_mark),
    uit_rclick("card 0"), uit_settle(),
    uit_click("Delete..."), uit_settle(),
    uit_click("Delete"), uit_settle(),
    uit_wait(uit_card_gone, "a card's Delete takes its clip away", 10000),
    uit_settle(),
    uit_do(uit_cards_mark),
    uit_rclick("card 0"), uit_settle(),
    uit_click("Delete..."), uit_settle(),
    uit_click("Delete"), uit_settle(),
    uit_wait(uit_card_gone, "a second card's Delete takes its clip away", 10000),
    uit_settle(),
    uit_key(ImGuiKey_Z, "Ctrl+Z", true),
    uit_wait(uit_card_back, "Ctrl+Z brings the last clip deleted back", 10000),
    uit_settle(),
    uit_key(ImGuiKey_Z, "Ctrl+Z again", true),
    uit_wait(uit_cards_all_back, "Ctrl+Z again brings the first one back", 10000),
    {UIT_END},
};

// A delete that leaves files held open by another program (uitest.ps1 holds them): the Timeline's erase of a
// stretch says some of it couldn't be deleted, never Footage deleted, and an old buffer's row stays with what's left.
static bool tl_erase_left_now();     // timeline.cpp
static bool tl_erase_running_now();  // timeline.cpp
static bool tl_erase_old_there();    // timeline.cpp
static void tl_erase_ask_old();      // timeline.cpp
static bool ob_first_left_shown();   // oldbuf.cpp
static bool uit_erase_ended() { return !tl_erase_running_now(); }
static bool uit_delete_asks() { return uit_find("Delete for good") != 0; }
static const UitStep UIT_ERASE_HELD[] = {
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 20000),
    uit_wait(tl_erase_old_there, "the buffer holds footage 2 minutes old", 1000),
    uit_do(tl_erase_ask_old), uit_settle(),
    uit_wait(uit_delete_asks, "Delete footage asks", 5000),
    uit_click("Delete for good"), uit_settle(),
    uit_wait(uit_erase_ended, "the erase ends", 40000),
    uit_wait(tl_erase_left_now, "held footage: some of it couldn't be deleted, not Footage deleted", 1000),
    uit_settle(1000),
    {UIT_END},
};
static const UitStep UIT_OLDBUF_HELD[] = {
    uit_wait(uit_delete_asks, "the old buffer's Delete asks", 30000),
    uit_click("Delete for good"), uit_settle(),
    uit_wait(ob_first_left_shown, "an old buffer with a held file keeps its row, with what's left", 30000),
    uit_settle(1000),
    {UIT_END},
};

// The editor's markers on the footage (0688), on a clip whose markers are its chapters (Kill at 1.5 s, Objective at
// 3.5 s): each drawn at its moment within its block, on the axis where that block puts it. Trimmed to start at 2 s,
// Kill is gone and Objective stays at 3.5 s; as two pieces, 3 s to the end then 0 to 2 s, Objective is at 0.5 s and
// Kill after the first piece; in Advanced, on the picture items where each item's part of the file is. Each
// arrangement holds for a shot, with the mouse on a marker ("uitest: hold <what>"). Made a game's markers (a kill, an
// objective), each is its event's icon at the Timeline's size, the one under the mouse puts its name after the time
// on the ruler, and a click on one puts the playhead on it, as the Timeline does.
static f64  ed_duration();                // editor.cpp
static void ed_set_trim(f64 a, f64 z);    // editor.cpp
static void uit_ed_mark_at(const char *name, f64 u, bool shown)
{
    char target[48], what[160];
    snprintf(target, sizeof target, "Editor marker %s", name);
    const UitTarget *m = uit_find(target), *axis = uit_find("Editor axis");
    if (!shown) {
        snprintf(what, sizeof what, "%s, trimmed out, isn't drawn", name);
        uit_check(!m, what);
        return;
    }
    f32 x = m ? (m->a.x + m->z.x) / 2 : -1, want = -1;
    if (axis && axis->t_z > axis->t_a)
        want = axis->a.x + (f32)((u - axis->t_a) / (axis->t_z - axis->t_a)) * (axis->z.x - axis->a.x);
    log_line("uitest: marker %s drawn at x %.1f, its moment on the axis (%.2f s) at x %.1f", name, x, u, want);
    snprintf(what, sizeof what, "%s is drawn on the footage at its moment, %.2f s on the axis", name, u);
    uit_check(m && axis && fabsf(x - floorf(want) - 0.5f) <= 1.5f, what);
}
static void uit_em_whole()
{
    uit_ed_mark_at("Kill", 1.5, true);
    uit_ed_mark_at("Objective", 3.5, true);
}
static void ed_marks_as_game();     // editor.cpp
static const char *ed_pill_text(); // editor.cpp
static f32  mark_icon_r(f32 s);    // timeline.cpp
static f32  kit_px(f32 v);         // ui.cpp
static void uit_em_game_check()
{
    f32 want = 2 * mark_icon_r(kit_px(1));
    static const char *const NAMES[] = {"Kill", "Objective"};
    for (const char *name : NAMES) {
        char target[48], what[160];
        snprintf(target, sizeof target, "Editor marker %s", name);
        const UitTarget *m = uit_find(target);
        f32 w = m ? m->z.x - m->a.x : -1;
        log_line("uitest: marker %s drawn %.1f px across, the Timeline's icons %.1f", name, w, want);
        snprintf(what, sizeof what, "%s is its event's icon at the Timeline's size", name);
        uit_check(m && fabsf(w - want) <= 0.5f, what);
    }
}
static void uit_em_pill_kill()
{
    log_line("uitest: the ruler's pill says \"%s\"", ed_pill_text());
    uit_check(strstr(ed_pill_text(), "   Kill") != 0, "with the mouse on Kill the ruler says its time and its name");
}
static f64  ed_play_u(); // editor.cpp
static void uit_em_click_check()
{
    f64 u = ed_play_u();
    log_line("uitest: after a click on Objective the playhead is at %.3f s", u);
    uit_check(fabs(u - 3.5) < 0.05, "a click on Objective puts the playhead on it, 3.5 s");
}
static void uit_em_trim() { ed_set_trim(2.0, ed_duration()); }
static void uit_em_trimmed()
{
    uit_ed_mark_at("Kill", 0, false);
    uit_ed_mark_at("Objective", 3.5, true);
}
static void uit_em_swap()
{
    f64 dur = ed_duration();
    EditPiece p[2] = {{3.0, dur}, {0, 2.0}};
    pieces_store(&g_app.editor.edit, p, 2, dur);
    g_app.editor.dirty = true;
}
static void uit_em_swapped()
{
    uit_ed_mark_at("Objective", 0.5, true);
    uit_ed_mark_at("Kill", ed_duration() - 3.0 + 1.5, true);
}
static void uit_em_adv() { adv_set_mode(true, true); }
static void uit_em_adv_check()
{
    const EditRecord &e = g_app.editor.edit;
    static const struct { const char *name; f64 t; } marks[] = {{"Kill", 1.5}, {"Objective", 3.5}};
    for (const auto &mk : marks) {
        f64 u = -1;
        for (i32 i = 0; i < e.item_count && u < 0; i++)
            if (e.items[i].track == 0 && mk.t >= e.items[i].from && mk.t <= e.items[i].to)
                u = e.items[i].start + (mk.t - e.items[i].from);
        uit_ed_mark_at(mk.name, u, u >= 0);
    }
}
// A hold for a shot: logged, then 8 s with the mouse where it is (a settle ends as soon as nothing changes)
static u64  g_uit_em_until;
static void uit_em_hold(const char *what)
{
    log_line("uitest: hold %s", what);
    g_uit_em_until = GetTickCount64() + 8000;
}
static bool uit_em_held() { return GetTickCount64() >= g_uit_em_until; }
static void uit_em_hold_simple() { uit_em_hold("Simple, two pieces swapped, the mouse on Kill"); }
static void uit_em_hold_adv() { uit_em_hold("Advanced, the mouse on Objective"); }
static const UitStep UIT_EDITOR_MARKS[] = {
    uit_do(uit_show_library),
    uit_wait(uit_library_ready, "the Library shows its cards", 20000),
    uit_settle(),
    uit_rclick("card 0"), uit_settle(),
    uit_click("Edit"), uit_settle(),
    uit_wait(uit_editor_ready, "the editor shows the clip", 15000), uit_settle(),
    uit_do(uit_em_whole),
    uit_do(ed_marks_as_game), uit_settle(), uit_do(uit_em_game_check), uit_do(uit_em_whole),
    uit_wheel("Editor marker Kill", 0, 1, 0), uit_settle(1500), uit_do(uit_em_pill_kill),
    uit_click("Editor marker Objective"), uit_settle(1500), uit_do(uit_em_click_check),
    uit_do(uit_em_trim), uit_settle(), uit_do(uit_em_trimmed),
    uit_do(uit_em_swap), uit_settle(), uit_do(uit_em_swapped),
    uit_wheel("Editor marker Kill", 0, 1, 0), uit_settle(1500), uit_do(uit_em_hold_simple),
    uit_wait(uit_em_held, "the hold for the Simple shot ends", 20000),
    uit_do(uit_em_adv), uit_settle(), uit_do(uit_em_adv_check),
    uit_wheel("Editor marker Objective", 0, 1, 0), uit_settle(1500), uit_do(uit_em_hold_adv),
    uit_wait(uit_em_held, "the hold for the Advanced shot ends", 20000),
    {UIT_END},
};

// The editors closer to the Timeline (0705), on any clip: a zoom eases there over frames, a step at a time, as the
// Timeline's view does, and lands where it was sent; Play glows around the playhead. Holds 8 s in Simple and in
// Advanced for shots of the bands, the lane colours and the markers ("uitest: hold <what>").
static void ed_view_zoom_mid(f64 factor); // editor.cpp
static void ed_toggle();                  // editor.cpp
static f32  play_pulse(i64 since_us);     // player.cpp
static f64  g_uit_el_from, g_uit_el_to;
static void uit_el_zoom()
{
    g_uit_el_from = g_app.editor.view_span;
    ed_view_zoom_mid(0.5);
    g_uit_el_to = g_uit_el_from * 0.5;
    log_line("uitest: zoom in from a %.3f s view to %.3f s", g_uit_el_from, g_uit_el_to);
}
static void uit_el_zoom_step()
{
    f64 v = g_app.editor.view_span;
    log_line("uitest: a frame later the view is %.3f s", v);
    uit_check(v < g_uit_el_from - 1e-6 && v > g_uit_el_to + 1e-6, "a zoom eases: a frame later it's on its way");
}
static void uit_el_zoom_landed()
{
    f64 v = g_app.editor.view_span;
    log_line("uitest: settled, the view is %.3f s", v);
    uit_check(fabs(v - g_uit_el_to) < 1e-6, "the zoom lands where it was sent");
}
static void uit_el_pulse()
{
    f32 t = play_pulse(g_app.editor.player.pulse_us);
    log_line("uitest: Play's glow %.2f of the way through", t);
    uit_check(t >= 0 && t < 1, "Play glows around the playhead");
}
static void uit_el_hold_simple() { uit_em_hold("Simple, its bands and track colours"); }
static void uit_el_hold_adv() { uit_em_hold("Advanced, its bands and track colours"); }
static const UitStep UIT_EDITOR_LOOK[] = {
    uit_do(uit_show_library),
    uit_wait(uit_library_ready, "the Library shows its cards", 20000),
    uit_settle(),
    uit_rclick("card 0"), uit_settle(),
    uit_click("Edit"), uit_settle(),
    uit_wait(uit_editor_ready, "the editor shows the clip", 15000), uit_settle(),
    uit_do(uit_el_zoom), uit_do(uit_el_zoom_step), uit_settle(1000), uit_do(uit_el_zoom_landed),
    uit_do(ed_toggle), uit_do(uit_el_pulse), uit_settle(500), uit_do(ed_toggle), uit_settle(),
    uit_do(uit_el_hold_simple), uit_wait(uit_em_held, "the hold for the Simple shot ends", 20000),
    uit_do(uit_em_adv), uit_settle(),
    uit_do(uit_el_zoom), uit_do(uit_el_zoom_step), uit_settle(1000), uit_do(uit_el_zoom_landed),
    uit_do(uit_el_hold_adv), uit_wait(uit_em_held, "the hold for the Advanced shot ends", 20000),
    {UIT_END},
};

static const UitStep UIT_EDITOR[] = {
    uit_do(uit_show_library),
    uit_wait(uit_library_ready, "the Library shows its cards", 20000),
    uit_settle(),
    uit_rclick("card 0"), uit_settle(),
    uit_click("Edit", "Editor: opens from a card"), uit_settle(15000),
    uit_wait(uit_editor_ready, "the editor shows the clip", 15000),
    uit_drag("editor scrub", 400, 0, 60, "Editor: scrub forward, 1 s drag"), uit_settle(),
    uit_drag("editor scrub", -400, 0, 15, "Editor: scrub back, fast drag"), uit_settle(),
    uit_click("editor scrub", "Editor: a click mid-clip"), uit_settle(),
    uit_click("play", "Editor: Play"), uit_settle(2000),
    uit_click("play", "Editor: Pause"), uit_settle(),
    uit_drag("split_side", -150, 0, 30, "Editor: the side splitter"), uit_settle(),
    uit_drag("split_side", 150, 0, 30), uit_settle(),
    uit_drag("split_editor", 0, -100, 30, "Editor: the timeline splitter"), uit_settle(),
    uit_drag("split_editor", 0, 100, 30), uit_settle(),
    uit_click("back", "Editor: back to the Library"), uit_settle(),
    {UIT_END},
};

static const UitStep UIT_SAVE_PANEL[] = {
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 20000),
    uit_do(uit_select),
    uit_settle(),
    uit_click("tlsave arrow", "Timeline: the Save menu opens"), uit_settle(),
    uit_key(ImGuiKey_Escape), uit_settle(),
    uit_click("tlsave", "Timeline: Save"), uit_settle(20000),
    uit_drag("split_top", 0, 120, 30, "Timeline: the top splitter"), uit_settle(),
    uit_drag("split_top", 0, -120, 30), uit_settle(),
    uit_drag("split_names", 80, 0, 30, "Timeline: the names splitter"), uit_settle(),
    uit_drag("split_names", -80, 0, 30), uit_settle(),
    {UIT_END},
};

static const UitStep UIT_OPTIONS[] = {
    uit_click("Options", "page -> Options"), uit_settle(),
    uit_click("Recording", "Options: Recording"), uit_settle(),
    uit_click("Hotkeys", "Options: Hotkeys"), uit_settle(),
    uit_click("Integrations", "Options: Integrations"), uit_settle(),
    uit_click("Auto markers", "Options: Auto markers"), uit_settle(),
    uit_click("General", "Options: General"), uit_settle(),
    uit_click("Apps", "Options: Apps"), uit_settle(),
    uit_do(uit_shrink), uit_settle(),
    uit_do(uit_grow), uit_settle(),
    {UIT_END},
};

// Share logs (sharelogs.cpp), against a test service on this PC: the window shows the text, with no Windows user
// name in it and the profile folder as <folder of profiles>\<user>\; Send gives a code back; Copy copies it (a test
// copy writes no clipboard). The blanked path is made from USERPROFILE, so the exe holds no profile path.
static bool uit_share_ready() { return g_logs.state == SL_READY && g_logs.text; }
static bool uit_share_clean()
{
    char profile[MAX_PATH] = "";
    GetEnvironmentVariableA("USERPROFILE", profile, sizeof profile);
    const char *user = strrchr(profile, '\\');
    if (!g_logs.text || !user || strlen(user + 1) < 3) return false;
    char *low = _strdup(g_logs.text), name[MAX_PATH], blanked[MAX_PATH + 8];
    str_set(name, user + 1);
    snprintf(blanked, sizeof blanked, "%.*s<user>\\", (int)(user + 1 - profile), profile);
    _strlwr_s(low, strlen(low) + 1);
    _strlwr_s(name);
    _strlwr_s(blanked);
    bool clean = !strstr(low, name) && strstr(low, blanked);
    free(low);
    return clean;
}
static bool uit_share_sent() { return g_logs.state == SL_SENT && report_id_valid(g_logs.code); }
static const UitStep UIT_SHARE_LOGS[] = {
    uit_do(share_logs_start),
    uit_wait(uit_share_ready, "Share logs: the text is shown", 30000),
    uit_wait(uit_share_clean, "Share logs: the Windows user name is blanked as <user> in the profile path", 1000),
    uit_settle(1500),
    uit_click("Send", "Share logs: Send"),
    uit_wait(uit_share_sent, "Share logs: the service gave a code", 30000),
    uit_settle(1000),
    uit_click("Copy", "Share logs: Copy the code"),
    uit_settle(1500),
    {UIT_END},
};
// Close shuts it and it stays shut, though Share logs was asked for again while it was up
static bool uit_share_shut() { return ImGui::GetFrameCount() - g_logs.drawn > 30; }
static const UitStep UIT_SHARE_LOGS_CLOSE[] = {
    uit_do(share_logs_start),
    uit_click("Close", "Share logs: Close"),
    uit_wait(uit_share_shut, "Share logs: Close shuts it for good", 5000),
    {UIT_END},
};
// A game picked by hand from the Library's picker, as a player does: a clip with no game, "Pick a game" on its card,
// GregTech New Horizons typed, and the art service's GregTech: New Horizons clicked. The clip is filed under it, and
// its icon arrives (the art service's /v1/art for that key, then the picture): how long it took is logged.
#define UIT_GP_GAME "GregTech: New Horizons"
static u64 g_uit_gp_at;
static bool uit_gp_card() { return uit_find("Pick a game") != 0; }
static bool uit_gp_found() { return uit_find("row " UIT_GP_GAME) != 0; }
static bool uit_gp_filed()
{
    const Library &lib = g_app.library;
    for (i32 i = 0; i < lib.item_count; i++)
        if (!strcmp(lib.items[i].info.game, UIT_GP_GAME)) return true;
    return false;
}
static void uit_gp_mark() { g_uit_gp_at = GetTickCount64(); }
static bool uit_gp_icon()
{
    GameInfo g;
    WIN32_FILE_ATTRIBUTE_DATA fa;
    return gamedb_for_art(UIT_GP_GAME, &g) &&
           GetFileAttributesExW(gamedb_art_file(g.id, ART_ICON).s, GetFileExInfoStandard, &fa) && fa.nFileSizeLow > 0;
}
static void uit_gp_say()
{
    GameInfo g = {};
    gamedb_for_art(UIT_GP_GAME, &g);
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    GetFileAttributesExW(gamedb_art_file(g.id, ART_ICON).s, GetFileExInfoStandard, &fa);
    i64 len = 0;
    char *json = read_file(gamedb_art_json(g.id).s, &len), url[512] = "", from[16] = "";
    if (json) art_pick_url(json, len, ART_ICON, url, sizeof url, from, sizeof from);
    free(json);
    log_line("uitest: %s is key %s; its icon (%s, from %s) came %llu ms after the pick, %lu bytes", UIT_GP_GAME,
             g.key[0] ? g.key : "none", url[0] ? url : "no address", from[0] ? from : "nowhere",
             (unsigned long long)(GetTickCount64() - g_uit_gp_at), fa.nFileSizeLow);
}
static const UitStep UIT_GAME_PICK[] = {
    uit_wait(uit_gp_card, "the Library shows a clip with no game", 30000),
    uit_click("Pick a game", "Library: Pick a game"),
    uit_settle(800),
    uit_type("GregTech New Horizons", "picker: the name typed"),
    uit_wait(uit_gp_found, "the search found " UIT_GP_GAME, 15000),
    uit_settle(500),
    uit_do(uit_gp_mark),
    uit_click("row " UIT_GP_GAME, "picker: " UIT_GP_GAME " picked"),
    uit_wait(uit_gp_filed, "the clip is filed under " UIT_GP_GAME, 5000),
    uit_wait(uit_gp_icon, UIT_GP_GAME " has its icon", 30000),
    uit_do(uit_gp_say),
    uit_settle(2000),
    {UIT_END},
};

// Repeat scrubbing, measured: drags of 2 s back and forth over the same stretch of the 5-minute view, 5 passes each,
// over 5, 15, 30 and 60 s stretches not visited before (the first pass is fresh ground), then clicks on fresh
// ground. Each pass logs its new frames a second.
static i32 g_uit_rep_stretch, g_uit_rep_pass;
static const i32 UIT_REP_LEN[] = {5, 15, 30, 60};
static void uit_repeat_next()
{
    g_uit_rep_stretch++;
    g_uit_rep_pass = 0;
}
static void uit_repeat_report()
{
    i32 len = UIT_REP_LEN[ImClamp(g_uit_rep_stretch - 1, 0, 3)];
    log_line("uitest: repeat %d s, pass %d: %.1f frames/s (%d frames), the first %llu ms after the press", len,
             ++g_uit_rep_pass, g_uit_scrub.frames / 2.0, g_uit_scrub.frames, g_uit_scrub.first_ms);
    g_uit_scrub = {};
}
static void uit_repeat_click_report() { uit_scrub_report("repeat: a click on fresh ground", 0); }

static const UitStep UIT_REPEAT[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_scrub_view},
    {UIT_DO, 0, 0, 0, 0, uit_repeat_next},
    uit_scrub_drag("Video row", 2000, 20, 25),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 25, 20),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 20, 25),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 25, 20),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 20, 25),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    {UIT_DO, 0, 0, 0, 0, uit_repeat_next},
    uit_scrub_drag("Video row", 2000, 50, 65),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 65, 50),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 50, 65),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 65, 50),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 50, 65),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    {UIT_DO, 0, 0, 0, 0, uit_repeat_next},
    uit_scrub_drag("Video row", 2000, 90, 120),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 120, 90),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 90, 120),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 120, 90),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 90, 120),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    {UIT_DO, 0, 0, 0, 0, uit_repeat_next},
    uit_scrub_drag("Video row", 2000, 150, 210),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 210, 150),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 150, 210),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 210, 150),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 2000, 150, 210),
    {UIT_DO, 0, 0, 0, 0, uit_repeat_report},
    uit_scrub_drag("Video row", 0, 230.3, 230.3),
    {UIT_WAIT, 0, uit_scrub_exact, "the exact frame shows after a click", 5000},
    {UIT_DO, 0, 0, 0, 0, uit_repeat_click_report},
    uit_scrub_drag("Video row", 0, 250.7, 250.7),
    {UIT_WAIT, 0, uit_scrub_exact, "the exact frame shows after a click", 5000},
    {UIT_DO, 0, 0, 0, 0, uit_repeat_click_report},
    uit_scrub_drag("Video row", 0, 270.4, 270.4),
    {UIT_WAIT, 0, uit_scrub_exact, "the exact frame shows after a click", 5000},
    {UIT_DO, 0, 0, 0, 0, uit_repeat_click_report},
    {UIT_END},
};

// For a clip of frame stepping: the copy records its test picture (uitest.ps1 -Scripts frame-step) for a few
// seconds, then Live goes off with the playhead 4 s back in a 3 s view, and period and comma each step 8 frames
static void tl_live_to(bool on, i64 now);
static bool uit_held();
static f64 g_uit_wait_at;
static bool uit_waited(f64 s)
{
    f64 now = ImGui::GetTime();
    if (!g_uit_wait_at) g_uit_wait_at = now;
    if (now - g_uit_wait_at < s) return false;
    g_uit_wait_at = 0;
    return true;
}
static bool uit_recorded() { return uit_waited(8); }
static bool uit_step_held() { return uit_waited(0.5); }
static void uit_step_park()
{
    Timeline &tl = g_app.timeline;
    if (!tl.idx || !tl.idx->seg_count) return;
    i64 now = now_us();
    tl_live_to(false, now);
    tl.playhead_us = tl.idx->newest_us - 4 * 1000000LL;
    tl.view_span_us = 3 * 1000000LL;
    tl.view_end_us = tl.playhead_us + tl.view_span_us / 2;
}
#define UIT_STEP(k) uit_key(k), {UIT_WAIT, 0, uit_step_held, "held on the frame", 3000}
static const UitStep UIT_FRAME_STEP[] = {
    {UIT_WAIT, 0, uit_recording, "the test copy records and the Timeline has its footage", 30000},
    {UIT_WAIT, 0, uit_recorded, "8 s of the test picture recorded", 12000},
    {UIT_DO, 0, 0, 0, 0, uit_step_park},
    {UIT_WAIT, 0, uit_held, "held, Live off", 5000},
    UIT_STEP(ImGuiKey_Period), UIT_STEP(ImGuiKey_Period), UIT_STEP(ImGuiKey_Period), UIT_STEP(ImGuiKey_Period),
    UIT_STEP(ImGuiKey_Period), UIT_STEP(ImGuiKey_Period), UIT_STEP(ImGuiKey_Period), UIT_STEP(ImGuiKey_Period),
    {UIT_WAIT, 0, uit_held, "held after period", 5000},
    UIT_STEP(ImGuiKey_Comma), UIT_STEP(ImGuiKey_Comma), UIT_STEP(ImGuiKey_Comma), UIT_STEP(ImGuiKey_Comma),
    UIT_STEP(ImGuiKey_Comma), UIT_STEP(ImGuiKey_Comma), UIT_STEP(ImGuiKey_Comma), UIT_STEP(ImGuiKey_Comma),
    {UIT_WAIT, 0, uit_held, "held after comma", 5000},
    {UIT_END},
};
#undef UIT_STEP

// For measuring what each Timeline state costs to draw (0304): each held 20 s while the copy records its test
// picture, frames coming only as the app asks for them. Each state's frames, time and CPU go to the log, with
// the wall clock, so GPU and power samples taken outside can be matched to it.
static i64 g_uit_free_due; // while set, a wait draws only the app's own frames and one at this time
static struct {
    const char *name;
    i64 t0, unix0;
    u64 frame0, ui0, proc0;
} g_uit_rd;
static u64 uit_cpu_100ns(HANDLE h, bool thread)
{
    FILETIME c, e, k, u;
    if (!(thread ? GetThreadTimes(h, &c, &e, &k, &u) : GetProcessTimes(h, &c, &e, &k, &u))) return 0;
    return ((u64)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((u64)u.dwHighDateTime << 32 | u.dwLowDateTime);
}
static i64 uit_unix_ms()
{
    FILETIME f;
    GetSystemTimePreciseAsFileTime(&f);
    return (i64)(((u64)f.dwHighDateTime << 32 | f.dwLowDateTime) / 10000 - 11644473600000ULL);
}
static void uit_rd_mark(const char *next)
{
    i64 t = now_us(), unix_ms = uit_unix_ms();
    u64 ui = uit_cpu_100ns(GetCurrentThread(), true), proc = uit_cpu_100ns(GetCurrentProcess(), false);
    if (g_uit_rd.name) {
        f64 ms = (t - g_uit_rd.t0) / 1000.0;
        u64 frames = g_uit.frame - g_uit_rd.frame0;
        log_line("uitest: redraw: %s: %.0f ms, %llu frames, %.1f a second, UI thread %.1f%%, process %.1f%% "
                 "(of one core), unix ms %lld-%lld", g_uit_rd.name, ms, frames, frames * 1000.0 / ms,
                 (ui - g_uit_rd.ui0) / 100.0 / ms, (proc - g_uit_rd.proc0) / 100.0 / ms, g_uit_rd.unix0, unix_ms);
    }
    g_uit_rd = {next, t, unix_ms, g_uit.frame, ui, proc};
}
static bool uit_rd_held()
{
    i64 end = g_uit_rd.t0 + 20 * 1000000LL;
    g_uit_free_due = now_us() < end ? end : 0;
    return !g_uit_free_due;
}
// Idle: Live off, the view still on 5 minutes ending a minute back, the playhead in it
static void uit_rd_idle()
{
    Timeline &tl = g_app.timeline;
    tl_live_to(false, now_us());
    tl.playhead_us = tl.idx->newest_us - 120 * 1000000LL;
    tl.view_span_us = 5 * 60 * 1000000LL;
    tl.view_end_us = tl.idx->newest_us - 60 * 1000000LL;
    uit_rd_mark("idle");
}
// Eases: the same view zoomed between 1 and 3 minutes every 0.5 s
static i64 g_uit_rd_next;
static void uit_rd_eases_start() { g_uit_rd_next = now_us(); uit_rd_mark("eases (a zoom every 0.5 s)"); }
static bool uit_rd_eases()
{
    Timeline &tl = g_app.timeline;
    i64 now = now_us(), end = g_uit_rd.t0 + 20 * 1000000LL;
    if (now >= end) {
        g_uit_free_due = 0;
        return true;
    }
    if (now >= g_uit_rd_next) {
        i64 mid = tl.view_end_us - tl.view_span_us / 2;
        tl.view_span_us = tl.view_span_us == 60 * 1000000LL ? 180 * 1000000LL : 60 * 1000000LL;
        tl.view_end_us = mid + tl.view_span_us / 2;
        g_uit_rd_next += 500000;
    }
    g_uit_free_due = ImMin(g_uit_rd_next, end);
    return false;
}
// Live on 20 s, following now
static void uit_rd_live()
{
    Timeline &tl = g_app.timeline;
    tl.view_span_us = 20 * 1000000LL;
    tl_live_to(true, now_us());
    uit_rd_mark("Live, following now on 20 s");
}
// Live off there: the view holds still and the recording goes on past its right edge
static void uit_rd_live_off()
{
    tl_live_to(false, now_us());
    uit_rd_mark("Live off on 20 s, the view still");
}
static void uit_rd_play_place()
{
    uit_rd_mark(0);
    uit_play_place();
}
static void uit_rd_play() { uit_rd_mark("Play on 5 minutes"); }
static void uit_rd_scrub()
{
    tl_play_stop();
    uit_scrub_view();
    uit_rd_mark("scrubbing (drags back and forth on 5 minutes)");
}
static void uit_rd_end() { uit_rd_mark(0); }
static const UitStep UIT_REDRAW[] = {
    {UIT_WAIT, 0, uit_recording, "the test copy records and the Timeline has its footage", 30000},
    {UIT_WAIT, 0, uit_recorded, "8 s of the test picture recorded", 12000},
    {UIT_DO, 0, 0, 0, 0, uit_rd_idle},
    {UIT_WAIT, 0, uit_rd_held, "idle held 20 s", 30000},
    {UIT_DO, 0, 0, 0, 0, uit_rd_eases_start},
    {UIT_WAIT, 0, uit_rd_eases, "eases for 20 s", 30000},
    {UIT_DO, 0, 0, 0, 0, uit_rd_live},
    {UIT_WAIT, 0, uit_rd_held, "Live held 20 s", 30000},
    {UIT_DO, 0, 0, 0, 0, uit_rd_live_off},
    {UIT_WAIT, 0, uit_rd_held, "Live off held 20 s", 30000},
    {UIT_DO, 0, 0, 0, 0, uit_rd_play_place},
    {UIT_WAIT, 0, uit_parked, "Play is parked at the playhead", 5000},
    {UIT_CLICK, "Play"},
    {UIT_DO, 0, 0, 0, 0, uit_rd_play},
    {UIT_WAIT, 0, uit_rd_held, "Play held 20 s", 30000},
    {UIT_DO, 0, 0, 0, 0, uit_rd_scrub},
    uit_scrub_drag("Video row", 2500, 280, 200), uit_scrub_drag("Video row", 2500, 200, 280),
    uit_scrub_drag("Video row", 2500, 280, 200), uit_scrub_drag("Video row", 2500, 200, 280),
    uit_scrub_drag("Video row", 2500, 280, 200), uit_scrub_drag("Video row", 2500, 200, 280),
    uit_scrub_drag("Video row", 2500, 280, 200), uit_scrub_drag("Video row", 2500, 200, 280),
    {UIT_DO, 0, 0, 0, 0, uit_rd_end},
    {UIT_END},
};

// Held 2 s, for a shot or a clip
static f64 g_uit_hold_at;
static bool uit_held()
{
    f64 now = ImGui::GetTime();
    if (!g_uit_hold_at) g_uit_hold_at = now;
    if (now - g_uit_hold_at < 2) return false;
    g_uit_hold_at = 0;
    return true;
}
// For shots of the rows menu with Activity not recorded: open, the mouse on the greyed Activity (its tooltip), held
// 2 s; rows-menu-options then clicks it and ends while Options' Activity row is still lit (a third of a second in)
static bool uit_activity_off() { return !g_app.config.input_busy; }
static bool uit_options_shown() { return g_app.ui.screen == SCREEN_OPTIONS; }
static f64 g_uit_lit_at;
static void uit_lit_start() { g_uit_lit_at = ImGui::GetTime(); }
static bool uit_lit_third() { return ImGui::GetTime() - g_uit_lit_at > 0.33; }
static const UitStep UIT_ROWS_MENU[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_WAIT, 0, uit_activity_off, "Activity isn't recorded", 1000},
    {UIT_CLICK, "rows"},
    {UIT_WAIT, 0, uit_held, "held with the rows menu open", 5000},
    uit_wheel("Activity", 0, 1, 0),
    {UIT_WAIT, 0, uit_held, "held with the mouse on Activity", 5000},
    {UIT_END},
};
static const UitStep UIT_ROWS_MENU_OPTIONS[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_WAIT, 0, uit_activity_off, "Activity isn't recorded", 1000},
    {UIT_CLICK, "rows"},
    {UIT_WAIT, 0, uit_held, "held with the rows menu open", 5000},
    {UIT_CLICK, "Activity"},
    {UIT_WAIT, 0, uit_options_shown, "a click on the greyed Activity opens Options", 3000},
    {UIT_DO, 0, 0, 0, 0, uit_lit_start},
    {UIT_WAIT, 0, uit_lit_third, "a third of a second into the highlight", 2000},
    {UIT_END},
};

// For shots of the Video row's name: the mouse resting on it (a wheel of nothing moves it there), then its menu open,
// each held 2 s
static const UitStep UIT_VIDEO_HOVER[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_view_close},
    {UIT_WAIT, 0, uit_row_shown, "the video row shows its colours or frames", 60000},
    {UIT_WAIT, 0, uit_held, "held at rest", 5000},
    uit_wheel("Video", 0, 1, 0),
    {UIT_WAIT, 0, uit_held, "held with the mouse on Video", 5000},
    {UIT_RCLICK, "Video"},
    {UIT_WAIT, 0, uit_video_menu_open, "a right-click on Video opens Thumbnails / Colours", 3000},
    {UIT_WAIT, 0, uit_held, "held with the menu open", 5000},
    {UIT_END},
};

// The play bar's sound: at rest, the mouse on the speaker, a click on it mutes, M unmutes, and the wheel over the
// slider turns it down, each held 2 s for shots
static bool uit_tl_muted() { return g_app.config.play_muted; }
static bool uit_tl_unmuted() { return !g_app.config.play_muted; }
static bool uit_tl_quieter() { return g_app.config.play_volume < 0.9f; }
static const UitStep UIT_TIMELINE_SOUND[] = {
    {UIT_WAIT, 0, uit_timeline_ready, "the Timeline's footage is read", 20000},
    {UIT_DO, 0, 0, 0, 0, uit_view_close},
    {UIT_WAIT, 0, uit_row_shown, "the video row shows its colours or frames", 60000},
    {UIT_WAIT, 0, uit_tl_unmuted, "the sound starts on", 1000},
    {UIT_WAIT, 0, uit_held, "held at rest", 5000},
    uit_wheel("Sound", 0, 1, 0),
    {UIT_WAIT, 0, uit_held, "held with the mouse on the speaker", 5000},
    {UIT_CLICK, "Sound"},
    {UIT_WAIT, 0, uit_tl_muted, "a click on the speaker mutes", 3000},
    {UIT_WAIT, 0, uit_held, "held muted", 5000},
    uit_key(ImGuiKey_M),
    {UIT_WAIT, 0, uit_tl_unmuted, "M unmutes", 3000},
    uit_wheel("Volume", -1, 3, 0),
    {UIT_WAIT, 0, uit_tl_quieter, "the wheel over the slider turns it down", 3000},
    {UIT_WAIT, 0, uit_held, "held turned down", 5000},
    {UIT_END},
};

// The Library's player: a clip played from its card, the side arrows (each held 2 s for shots), a click in the
// middle pauses, then the seek bar's knob and the picture's zoom each ease after a jump.
static bool lib_view_easing(); // library.cpp
static u64 g_uit_lp_key;
static bool uit_lp_open()
{
    const Player &p = g_app.library.player;
    return p.open && p.loaded && p.frame_ready && uit_find("video");
}
static void uit_lp_mark() { g_uit_lp_key = g_app.library.playing.key; }
static bool uit_lp_other() { return g_app.library.playing.key != g_uit_lp_key && uit_lp_open(); }
static bool uit_lp_paused() { return g_app.library.player.paused; }
static void player_seek(Player *p, f64 t); // player.cpp
// lib-play's rounds: a clip within 4 s of its end starts again, so each round's click pauses it and not its end
static void uit_lp_rewind()
{
    Player &p = g_app.library.player;
    if (p.duration > 0 && p.pos > p.duration - 4) player_seek(&p, 0);
}
static bool uit_lp_settled() { return !g_app.library.player.seeking && g_app.library.player.frame_ready; }
static bool uit_lp_knob_moving() { return g_app.library.player.shown_pos != g_app.library.player.pos; }
static bool uit_lp_knob_landed() { return g_app.library.player.shown_pos == g_app.library.player.pos; }
static bool uit_lp_zoom_moving() { return lib_view_easing(); }
static bool uit_lp_zoom_landed() { return !lib_view_easing(); }
static const UitStep UIT_LIB_PLAYER[] = {
    uit_do(uit_show_library),
    uit_wait(uit_library_ready, "the Library shows its cards", 20000),
    uit_settle(),
    uit_click("card 0"),
    uit_wait(uit_lp_open, "a click on a card plays it", 20000),
    uit_wait(uit_held, "held playing", 5000),
    uit_wheel("nextside", 0, 1, 0),
    uit_wait(uit_held, "held with the mouse on the right side", 5000),
    uit_do(uit_lp_mark),
    uit_click("nextside"),
    uit_wait(uit_lp_other, "a click on the right side plays the next clip", 20000),
    uit_wheel("prevside", 0, 1, 0),
    uit_wait(uit_held, "held with the mouse on the left side", 5000),
    uit_click("video"),
    uit_wait(uit_lp_paused, "a click in the middle pauses", 3000),
    uit_wait(uit_held, "held paused", 5000),
    uit_key(ImGuiKey_RightArrow),
    uit_wait(uit_lp_knob_moving, "the seek bar's knob eases after a jump", 1000),
    uit_wait(uit_lp_knob_landed, "and lands on the playhead", 2000),
    uit_key(ImGuiKey_Period), uit_settle(500),
    uit_key(ImGuiKey_Period), uit_settle(500),
    uit_wheel("video", 1, 3, 0),
    uit_wait(uit_lp_zoom_moving, "the picture's zoom eases", 1000),
    uit_wait(uit_lp_zoom_landed, "and lands", 2000),
    uit_wait(uit_held, "held zoomed", 5000),
    uit_rclick("video"), uit_settle(500),
    uit_click("Reset zoom"),
    uit_wait(uit_lp_zoom_moving, "Reset zoom eases out", 1000),
    uit_wait(uit_lp_zoom_landed, "and lands on the whole picture", 2000),
    uit_do(uit_lp_mark),
    uit_click("prevside"),
    uit_wait(uit_lp_other, "a click on the left side plays the clip before", 20000),
    uit_wait(uit_held, "held back on the first clip", 5000),
    {UIT_END},
};

// A Library card's video with the mouse resting on it: held 5 s, then the mouse moved across the card (hover
// scrubbing) and held 5 s again. Each frame drawn, the middle of the card's picture is read back from the window's
// back buffer and counted black or not, with the video's frames and time. The card plays within 2 s, no frame is
// black once its picture has shown, and its frames keep coming.
static const i64 UIT_CARD_HOLD_US = 5000000, UIT_CARD_STILL_US = 250000;
static const i32 UIT_CARD_PROBE = 16; // the square read back, pixels
static struct {
    bool        on;
    const char *name;
    i64         t0, first_t, new_t, longest_still; // now_us: the hold's start, its first picture, its last new frame
    i32         draws, live, black, black_after;   // frames drawn; with the video; black; black after the first picture
    i32         gone;                              // frames without the video once its first picture showed
    i32         unheld; // frames whose picture drawn wasn't the one held from the decoder (play_render_begin)
    u32         frames0, frames;                   // the video's frames shown at its first picture, and now
    f64         pos0, pos;
    ID3D11Texture2D *stage;
} g_uit_card;
static i32 g_uit_card_scrub_f;

// The middle of the card's picture as drawn this frame: black (every channel at most 12) or not
static bool uit_card_black(const UitSeen &s)
{
    ID3D11Resource *back = 0;
    g_gpu.target->GetResource(&back);
    ID3D11Texture2D *bt = 0;
    back->QueryInterface(IID_PPV_ARGS(&bt));
    D3D11_TEXTURE2D_DESC d;
    bt->GetDesc(&d);
    bt->Release();
    if (!g_uit_card.stage) {
        D3D11_TEXTURE2D_DESC sd = d;
        sd.Width = sd.Height = UIT_CARD_PROBE;
        sd.MipLevels = sd.ArraySize = 1;
        sd.SampleDesc = {1, 0};
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = sd.MiscFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        g_gpu.device->CreateTexture2D(&sd, 0, &g_uit_card.stage);
    }
    i32 x = (i32)((s.card_a.x + s.card_z.x) / 2) - UIT_CARD_PROBE / 2;
    i32 y = (i32)((s.card_a.y + s.card_z.y) / 2) - UIT_CARD_PROBE / 2;
    x = ImClamp(x, 0, (i32)d.Width - UIT_CARD_PROBE), y = ImClamp(y, 0, (i32)d.Height - UIT_CARD_PROBE);
    D3D11_BOX box = {(UINT)x, (UINT)y, 0, (UINT)(x + UIT_CARD_PROBE), (UINT)(y + UIT_CARD_PROBE), 1};
    bool black = false;
    if (g_uit_card.stage) {
        g_gpu.context->CopySubresourceRegion(g_uit_card.stage, 0, 0, 0, 0, back, 0, &box);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(g_gpu.context->Map(g_uit_card.stage, 0, D3D11_MAP_READ, 0, &m))) {
            u8 most = 0;
            for (i32 r = 0; r < UIT_CARD_PROBE; r++) {
                const u8 *px = (const u8 *)m.pData + r * m.RowPitch;
                for (i32 c = 0; c < UIT_CARD_PROBE * 4; c++)
                    if (c % 4 != 3 && px[c] > most) most = px[c];
            }
            g_gpu.context->Unmap(g_uit_card.stage, 0);
            black = most <= 12;
        }
    }
    back->Release();
    return black;
}

// After the window's drawing, before Present: the card's picture this frame, while a hold is measured
static void uit_drawn_card()
{
    if (!g_uit.on || !g_uit_card.on) return;
    g_uit_card.draws++;
    const UitSeen &s = g_uit_seen;
    if (s.card_over && !s.card_live && g_uit_card.first_t) g_uit_card.gone++;
    if (!s.card_live) return;
    i64 now = now_us();
    g_uit_card.live++;
    if (s.card_srv != (void *)g_app.library.hover.srv) g_uit_card.unheld++;
    if (uit_card_black(s)) {
        g_uit_card.black++;
        if (g_uit_card.first_t) g_uit_card.black_after++;
    } else if (!g_uit_card.first_t) {
        g_uit_card.first_t = g_uit_card.new_t = now;
        g_uit_card.frames0 = g_uit_card.frames = s.card_frames;
        g_uit_card.pos0 = s.card_pos;
    }
    if (!g_uit_card.first_t) return;
    if (s.card_frames != g_uit_card.frames) {
        g_uit_card.longest_still = ImMax(g_uit_card.longest_still, now - g_uit_card.new_t);
        g_uit_card.new_t = now;
        g_uit_card.frames = s.card_frames;
    }
    g_uit_card.pos = s.card_pos;
}

static void uit_card_start(const char *name)
{
    g_uit_card = {};
    g_uit_card.on = true;
    g_uit_card.name = name;
    g_uit_card.t0 = now_us();
}
static void uit_card_rest_start() { uit_card_start("resting"); }
static void uit_card_scrubbed_start() { uit_card_start("after moving across"); }

// A hold, the window drawing only the frames the app asks for; at its end, its numbers and checks
static bool uit_card_held()
{
    i64 now = now_us(), end = g_uit_card.t0 + UIT_CARD_HOLD_US;
    if (now < end) {
        g_uit_free_due = end;
        return false;
    }
    g_uit_free_due = 0;
    g_uit_card.on = false;
    gpu_release(g_uit_card.stage);
    g_uit_card.stage = 0;
    const auto &c = g_uit_card;
    if (c.first_t) {
        i64 still = ImMax(c.longest_still, now - c.new_t);
        f64 s = (now - c.first_t) / 1e6;
        log_line("uitest: card play %s: first picture %.0f ms after the mouse rested, %d frames drawn, %d with the "
                 "video, %d black (%d after the first picture), %d without the video after it, %d not held from the decoder, %u video frames in %.1f s (%.1f a second), longest "
                 "still %.0f ms, its time %.2f to %.2f s",
                 c.name, (c.first_t - c.t0) / 1000.0, c.draws, c.live, c.black, c.black_after, c.gone, c.unheld, c.frames - c.frames0, s,
                 (c.frames - c.frames0) / ImMax(s, 0.001), still / 1000.0, c.pos0, c.pos);
        char what[128];
        snprintf(what, sizeof what, "card play %s: the video shows within 2 s", c.name);
        uit_check(c.first_t - c.t0 < 2000000, what);
        snprintf(what, sizeof what, "card play %s: no black frame or drop-out once its picture shows", c.name);
        uit_check(c.black_after == 0 && c.gone == 0, what);
        snprintf(what, sizeof what, "card play %s: each picture drawn is the one held from its decoder", c.name);
        uit_check(c.unheld == 0, what);
        snprintf(what, sizeof what, "card play %s: its frames keep coming (none held over 250 ms)", c.name);
        uit_check(still <= UIT_CARD_STILL_US && c.frames - c.frames0 >= 30 && c.pos > c.pos0 + 1, what);
    } else {
        log_line("uitest: card play %s: no picture: %d frames drawn, %d with the video, %d black", c.name, c.draws,
                 c.live, c.black);
        char what[128];
        snprintf(what, sizeof what, "card play %s: the video shows within 2 s", c.name);
        uit_check(false, what);
    }
    return true;
}

// The mouse across card 0, from a fifth of its width to seven tenths, over a second (60 frames)
static bool uit_card_scrub()
{
    const UitTarget *t = uit_find("card 0");
    if (!t) return false;
    f32 k = g_uit_card_scrub_f++ / 60.f;
    f32 x = t->a.x + (t->z.x - t->a.x) * (0.2f + 0.5f * ImMin(k, 1.f));
    ImGui::GetIO().AddMousePosEvent(floorf(x), floorf((t->a.y + t->z.y) / 2));
    if (k < 1) return false;
    g_uit_card_scrub_f = 0;
    return true;
}

static const UitStep UIT_CARD_PLAY[] = {
    uit_do(uit_show_library),
    uit_wait(uit_library_ready, "the Library shows its cards", 20000),
    uit_settle(),
    uit_wheel("card 0", 0, 1, 0),
    uit_do(uit_card_rest_start),
    uit_wait(uit_card_held, "held 5 s with the mouse resting on a card", 8000),
    uit_wait(uit_card_scrub, "the mouse moved across the card", 5000),
    uit_do(uit_card_scrubbed_start),
    uit_wait(uit_card_held, "held 5 s after moving across the card", 8000),
    {UIT_END},
};

// The Library player's arrows and seek bar, on the middle card so both arrows show: the arrows near the area's
// edges while the mouse moves, gone after 2 s still and back when it moves, gone while zoomed in; hovering the seek
// bar shows that moment, and a click there jumps to it. Each state held 2 s for shots.
static f64 g_uit_seek_t;
static bool uit_nav_shown() { return g_uit_seen_last.nav_alpha >= 1; }
static bool uit_nav_hidden() { return g_uit_seen_last.nav_alpha <= 0 && !g_uit_seen_last.zoomed; }
static bool uit_nav_zoomed() { return g_uit_seen_last.nav_alpha <= 0 && g_uit_seen_last.zoomed; }
static bool uit_nav_edges()
{
    const UitTarget *l = uit_find("prev arrow"), *r = uit_find("next arrow"), *pic = uit_find("picture area");
    if (!l || !r || !pic) return false;
    f32 w = pic->z.x - pic->a.x, lc = (l->a.x + l->z.x) / 2, rc = (r->a.x + r->z.x) / 2;
    return w > 0 && lc > pic->a.x && lc - pic->a.x < w * 0.05f && rc < pic->z.x && pic->z.x - rc < w * 0.05f;
}
static bool uit_seek_preview()
{
    const UitSeen &s = g_uit_seen_last;
    f64 dur = g_app.library.player.duration;
    return s.hover && s.hover_at >= 0 && fabs(s.hover_at - s.hover_t) < 0.15 && fabs(s.hover_t - dur / 2) < dur * 0.01;
}
static void uit_seek_mark() { g_uit_seek_t = g_uit_seen_last.hover_t; }
static void uit_nudge() { ImGui::GetIO().AddMousePosEvent(g_uit.at.x + 40, g_uit.at.y + 20); } // the mouse moves on
static bool uit_seek_landed()
{
    const Player &p = g_app.library.player;
    return !p.scrubbing && !p.seeking && fabs(p.pos - g_uit_seek_t) < 0.1;
}
static const UitStep UIT_LIB_SEEK_NAV[] = {
    uit_do(uit_show_library),
    uit_wait(uit_library_ready, "the Library shows its cards", 20000),
    uit_settle(),
    uit_click("card 1"),
    uit_wait(uit_lp_open, "a click on a card plays it", 20000),
    uit_click("video"),
    uit_wait(uit_lp_paused, "a click in the middle pauses", 3000),
    uit_wheel("prev arrow", 0, 1, 0),
    uit_wait(uit_nav_shown, "the arrows show when the mouse moves over the picture", 1000),
    uit_wait(uit_nav_edges, "the arrows sit near the left and right edges", 1000),
    uit_wait(uit_held, "held with the arrows showing", 5000),
    uit_wait(uit_nav_hidden, "the arrows fade out with the mouse still", 3000),
    uit_wait(uit_held, "held with the arrows gone", 5000),
    uit_wheel("video", 0, 1, 0),
    uit_wait(uit_nav_shown, "and show again as soon as it moves", 1000),
    uit_wheel("video", 1, 3, 0),
    uit_wait(uit_nav_zoomed, "the arrows hide while zoomed in", 2000),
    uit_do(uit_nudge), uit_settle(300),
    uit_wait(uit_nav_zoomed, "and stay hidden as the mouse moves", 1000),
    uit_wait(uit_held, "held zoomed", 5000),
    uit_rclick("video"), uit_settle(500),
    uit_click("Reset zoom"),
    uit_wait(uit_lp_zoom_landed, "Reset zoom lands on the whole picture", 2000),
    uit_wheel("seek", 0, 1, 0),
    uit_wait(uit_seek_preview, "the seek bar shows the moment under the mouse", 5000),
    uit_wait(uit_held, "held with the seek bar's preview", 5000),
    uit_do(uit_seek_mark),
    uit_click("seek"),
    uit_wait(uit_seek_landed, "a click on the seek bar jumps there", 5000),
    uit_wait(uit_held, "held after the jump", 5000),
    {UIT_END},
};

// Play's glow (play_pulse) on the Timeline's playhead and the Library player's knob, read back from what's drawn.
// The frame before Space is the baseline; from the press, every frame for UIT_PULSE_US is read around the playhead
// or knob (g_uit_seen.pulse_at): glow pixels are the baseline's tinted toward the accent, in a band beside
// the line (below the head) or a ring round the knob that leaves the seek bar out. Each frame's count is logged and
// its crop goes to <local>\pulse\<where>-<ms>.png, the baseline's to <where>-base.png.
static const i64 UIT_PULSE_US = 600000;
static const i32 UIT_PULSE_HALF = 96; // the crops' half size, px
static const i32 UIT_PULSE_MAX = 128; // frames read after a press
static struct {
    i32    stage;   // 0 off, 1 the baseline is read next frame, 2 waiting for the press, 3 reading, 4 done
    char   where[16];
    bool   knob;    // the player's knob, not the Timeline's playhead
    i64    old_us;  // the pulse's start before the press
    i64    press_us;
    u32    base[UIT_PULSE_HALF * 2 * UIT_PULSE_HALF * 2];
    u32    cur[UIT_PULSE_HALF * 2 * UIT_PULSE_HALF * 2];
    i32    base_c[2]; // where the playhead or knob is in the baseline's crop
    i32    n;
    i32    ms[UIT_PULSE_MAX], glow[UIT_PULSE_MAX];
    f32    drawn[UIT_PULSE_MAX];
    ID3D11Texture2D *staging;
} g_uit_pulse;

static i64 uit_pulse_start_us()
{
    return g_uit_pulse.knob ? g_app.library.player.pulse_us : g_app.timeline.play_pulse_us;
}

// The crop around `at` (ImGui's coordinates) into `out`, centred on it unless that would leave the back buffer;
// `centre`: where `at` is in the crop. False when the back buffer is smaller than a crop.
static bool uit_pulse_read(ImVec2 at, u32 *out, i32 centre[2])
{
    const i32 n = UIT_PULSE_HALF * 2;
    ImVec2 o = ImGui::GetMainViewport()->Pos; // the back buffer's 0,0
    i32 ax = (i32)floorf(at.x - o.x), ay = (i32)floorf(at.y - o.y);
    ID3D11Texture2D *back = 0;
    if (FAILED(g_gpu.swapchain->GetBuffer(0, IID_PPV_ARGS(&back)))) return false;
    D3D11_TEXTURE2D_DESC d;
    back->GetDesc(&d);
    bool ok = (i32)d.Width >= n && (i32)d.Height >= n;
    i32 x = ImClamp(ax - UIT_PULSE_HALF, 0, (i32)d.Width - n), y = ImClamp(ay - UIT_PULSE_HALF, 0, (i32)d.Height - n);
    centre[0] = ax - x, centre[1] = ay - y;
    if (ok && !g_uit_pulse.staging) {
        d.Width = d.Height = n;
        d.MipLevels = d.ArraySize = 1;
        d.SampleDesc = {1, 0};
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        d.MiscFlags = 0;
        ok = SUCCEEDED(g_gpu.device->CreateTexture2D(&d, 0, &g_uit_pulse.staging));
    }
    if (ok) {
        D3D11_BOX box = {(UINT)x, (UINT)y, 0, (UINT)(x + n), (UINT)(y + n), 1};
        g_gpu.context->CopySubresourceRegion(g_uit_pulse.staging, 0, 0, 0, 0, back, 0, &box);
        D3D11_MAPPED_SUBRESOURCE m;
        ok = SUCCEEDED(g_gpu.context->Map(g_uit_pulse.staging, 0, D3D11_MAP_READ, 0, &m));
        if (ok) {
            for (i32 r = 0; r < n; r++) memcpy(out + r * n, (u8 *)m.pData + r * m.RowPitch, n * 4);
            g_gpu.context->Unmap(g_uit_pulse.staging, 0);
            for (i32 i = 0; i < n * n; i++) out[i] |= 0xff000000;
        }
    }
    back->Release();
    return ok;
}

static void uit_pulse_png(const char *name, const u32 *px)
{
    const i32 n = UIT_PULSE_HALF * 2;
    Path dir = path_join(g_app.paths.local_dir, L"pulse");
    CreateDirectoryW(dir.s, 0);
    wchar_t wname[64];
    swprintf(wname, 64, L"%hs-%hs.png", g_uit_pulse.where, name);
    Path file = path_join(dir, wname);
    IWICImagingFactory *wic = 0;
    IWICStream *stream = 0;
    IWICBitmapEncoder *enc = 0;
    IWICBitmapFrameEncode *frame = 0;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, 0, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
              SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(file.s, GENERIC_WRITE)) &&
              SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, 0, &enc)) &&
              SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&frame, 0)) &&
              SUCCEEDED(frame->Initialize(0)) && SUCCEEDED(frame->SetSize(n, n)) &&
              SUCCEEDED(frame->SetPixelFormat(&fmt)) && IsEqualGUID(fmt, GUID_WICPixelFormat32bppBGRA) &&
              SUCCEEDED(frame->WritePixels(n, n * 4, n * n * 4, (BYTE *)px)) && SUCCEEDED(frame->Commit()) &&
              SUCCEEDED(enc->Commit());
    if (frame) frame->Release();
    if (enc) enc->Release();
    if (stream) stream->Release();
    if (wic) wic->Release();
    if (!ok) log_line("uitest: pulse: couldn't write %ls", file.s);
}

// Whether `cur` is `base` tinted toward the accent: on the way from one to the other, a visible step along it
static bool uit_pulse_tinted(u32 cur, u32 base)
{
    f32 d[3], e[3], de = 0, ee = 0;
    for (i32 k = 0; k < 3; k++) {
        d[k] = (f32)(i32)((cur >> (8 * k)) & 0xff) - (f32)(i32)((base >> (8 * k)) & 0xff);
        e[k] = (f32)(i32)((COL_ACCENT >> (8 * k)) & 0xff) - (f32)(i32)((base >> (8 * k)) & 0xff);
        de += d[k] * e[k], ee += e[k] * e[k];
    }
    if (ee < 900) return false; // the baseline is the accent already
    f32 a = de / ee, off = 0, step = 0;
    for (i32 k = 0; k < 3; k++) off += fabsf(d[k] - a * e[k]), step += fabsf(d[k]);
    return a > 0.04f && step >= 9 && off <= 10;
}

// The glow pixels in the crop: tinted toward the accent from the baseline's at the same place beside the line or knob
static i32 uit_pulse_count(const u32 *cur, const i32 cc[2], const u32 *base, const i32 bc[2], f32 r)
{
    const i32 n = UIT_PULSE_HALF * 2, c = UIT_PULSE_HALF;
    i32 in = (i32)ceilf(r) + 2, out = in + (i32)(12 * g_dpi_scale), count = 0;
    for (i32 y = 0; y < n; y++)
        for (i32 x = 0; x < n; x++) {
            i32 dx = x - c, dy = y - c;
            if (g_uit_pulse.knob) {
                f32 d = sqrtf((f32)(dx * dx + dy * dy));
                if (d < in || d > out || abs(dy) <= (i32)(4 * g_dpi_scale)) continue; // the ring, the seek bar left out
            } else if (abs(dx) < in || abs(dx) > out || dy < 4 || dy > 60) continue; // beside the line, below the head
            i32 cx = cc[0] + dx, cy = cc[1] + dy, bx = bc[0] + dx, by = bc[1] + dy;
            if (cx < 0 || cy < 0 || cx >= n || cy >= n || bx < 0 || by < 0 || bx >= n || by >= n) continue;
            if (uit_pulse_tinted(cur[cy * n + cx], base[by * n + bx])) count++;
        }
    return count;
}

// After each frame is drawn, before it's shown: Play's glow
static void uit_drawn_pulse()
{
    if (!g_uit.on || !g_uit_pulse.stage || g_uit_pulse.stage == 4 || g_uit_seen.pulse_r <= 0) return;
    if (g_uit_pulse.stage == 1) {
        if (!uit_pulse_read(g_uit_seen.pulse_at, g_uit_pulse.base, g_uit_pulse.base_c)) return;
        uit_pulse_png("base", g_uit_pulse.base);
        g_uit_pulse.old_us = uit_pulse_start_us();
        g_uit_pulse.stage = 2;
        return;
    }
    if (g_uit_pulse.stage == 2) {
        if (uit_pulse_start_us() == g_uit_pulse.old_us) return;
        g_uit_pulse.press_us = uit_pulse_start_us();
        g_uit_pulse.stage = 3;
    }
    i64 us = now_us() - g_uit_pulse.press_us;
    if (us > UIT_PULSE_US || g_uit_pulse.n == UIT_PULSE_MAX) {
        g_uit_pulse.stage = 4;
        return;
    }
    i32 cc[2];
    if (!uit_pulse_read(g_uit_seen.pulse_at, g_uit_pulse.cur, cc)) return;
    i32 i = g_uit_pulse.n++;
    g_uit_pulse.ms[i] = (i32)(us / 1000);
    g_uit_pulse.glow[i] = uit_pulse_count(g_uit_pulse.cur, cc, g_uit_pulse.base, g_uit_pulse.base_c, g_uit_seen.pulse_r);
    g_uit_pulse.drawn[i] = g_uit_seen.pulse;
    char name[16];
    snprintf(name, sizeof name, "%03d", g_uit_pulse.ms[i]);
    uit_pulse_png(name, g_uit_pulse.cur);
}

// After the window's drawing, before Present
static void uit_drawn()
{
    uit_drawn_card();
    uit_drawn_pulse();
}

static void uit_pulse_arm(const char *where, bool knob)
{
    ID3D11Texture2D *staging = g_uit_pulse.staging;
    memset(&g_uit_pulse, 0, sizeof g_uit_pulse);
    g_uit_pulse.staging = staging;
    snprintf(g_uit_pulse.where, sizeof g_uit_pulse.where, "%s", where);
    g_uit_pulse.knob = knob;
    g_uit_pulse.stage = 1;
}
static bool uit_pulse_armed() { return g_uit_pulse.stage == 2; }
static bool uit_pulse_done() { return g_uit_pulse.stage == 4; }

// Each frame's glow logged; then: Space played, the glow showed at once and faded, and it's gone by 400 ms
static void uit_pulse_report()
{
    const auto &g = g_uit_pulse;
    i32 peak = 0, first = -1, mid = -1, late = 0, late_n = 0;
    bool drawn_late = false;
    for (i32 i = 0; i < g.n; i++) {
        log_line("uitest: pulse %s +%d ms: drawn %.2f, %d glow px", g.where, g.ms[i], g.drawn[i], g.glow[i]);
        if (g.glow[i] > peak) peak = g.glow[i];
        if (g.ms[i] < 60 && g.glow[i] > first) first = g.glow[i]; // the press may come after the knob is drawn
        if (mid < 0 && g.ms[i] >= 200) mid = g.glow[i];
        if (g.ms[i] >= 400) late = late > g.glow[i] ? late : g.glow[i], late_n++, drawn_late |= g.drawn[i] >= 0;
    }
    bool played = g.knob ? !g_app.library.player.paused : g_app.timeline.playing;
    char what[160];
    snprintf(what, sizeof what, "%s: Space started Play and its glow began", g.where);
    uit_check(played && g.press_us, what);
    snprintf(what, sizeof what, "%s: the glow shows within 60 ms of the press (%d px at most)", g.where, first);
    uit_check(first >= 20, what);
    snprintf(what, sizeof what, "%s: it fades (%d px at 200 ms, %d at its peak)", g.where, mid, peak);
    uit_check(mid >= 0 && mid < peak, what);
    snprintf(what, sizeof what, "%s: it's gone by 400 ms (%d px at most over %d frames)", g.where, late, late_n);
    uit_check(late_n > 0 && late <= peak / 20 && !drawn_late, what);
}

static void uit_pulse_tl_arm() { uit_pulse_arm("timeline", false); }
static void uit_pulse_tl_cold_arm() { uit_pulse_arm("timeline-cold", false); }
static void uit_pulse_player_arm() { uit_pulse_arm("player", true); }
// Live off, the playhead 5 s back with 5 minutes in view, so it barely moves while the glow is read
static void uit_pulse_place()
{
    Timeline &tl = g_app.timeline;
    if (!tl.idx || !tl.idx->seg_count) return;
    tl_live_to(false, now_us());
    tl.follow = false;
    tl.playhead_us = tl.idx->newest_us - 5 * 1000000LL;
    tl.view_span_us = 5 * 60 * 1000000LL;
    tl.view_end_us = tl.idx->newest_us + 10 * 1000000LL;
}
// Paused, and the playhead 3 s further back: Space comes before that spot's footage is in
static void uit_pulse_cold_place()
{
    Timeline &tl = g_app.timeline;
    tl_play_stop();
    tl.playhead_us = tl.idx->newest_us - 8 * 1000000LL;
}
static bool uit_tl_paused() { return !g_app.timeline.playing; }
static const UitStep UIT_PULSE_TIMELINE[] = {
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 30000),
    uit_wait(uit_recorded, "8 s on", 12000),
    uit_do(uit_pulse_place),
    uit_wait(uit_parked, "Play is parked at the playhead", 5000),
    uit_do(uit_pulse_tl_arm),
    uit_wait(uit_pulse_armed, "the frame before Space is read", 2000),
    uit_key(ImGuiKey_Space),
    uit_wait(uit_pulse_done, "the frames after Space are read", 3000),
    uit_do(uit_pulse_report),
    uit_do(uit_pulse_cold_place),
    uit_wait(uit_tl_paused, "paused", 2000),
    uit_do(uit_pulse_tl_cold_arm),
    uit_wait(uit_pulse_armed, "the frame before Space is read", 2000),
    uit_key(ImGuiKey_Space),
    uit_wait(uit_pulse_done, "the frames after Space are read", 3000),
    uit_do(uit_pulse_report),
    {UIT_END},
};
static void player_seek(Player *p, f64 t); // player.cpp
// Halfway in, so the knob's crop is clear of the bar's ends
static void uit_pulse_player_middle() { player_seek(&g_app.library.player, g_app.library.player.duration / 2); }
static const UitStep UIT_PULSE_PLAYER[] = {
    uit_do(uit_show_library),
    uit_wait(uit_library_ready, "the Library shows its cards", 20000),
    uit_settle(),
    uit_click("card 0"),
    uit_wait(uit_lp_open, "a click on a card plays it", 20000),
    uit_key(ImGuiKey_Space),
    uit_wait(uit_lp_paused, "Space pauses", 3000),
    uit_do(uit_pulse_player_middle),
    uit_wait(uit_held, "held paused halfway in", 5000),
    uit_do(uit_pulse_player_arm),
    uit_wait(uit_pulse_armed, "the frame before Space is read", 2000),
    uit_key(ImGuiKey_Space),
    uit_wait(uit_pulse_done, "the frames after Space are read", 3000),
    uit_do(uit_pulse_report),
    {UIT_END},
};

// play-first: the Timeline's Play pressed 5 times, each from a playhead parked at a new place, timed from the click to
// its pictures on screen (uit_ff_round)
static void uit_ff_tl_place()
{
    Timeline &tl = g_app.timeline;
    tl_play_stop();
    uit_play_place();
    tl.playhead_us = tl.idx->newest_us - (60 + 13 * g_uit_ffk.pr_n) * 1000000LL;
}
static void uit_ff_tl_round() { uit_ff_round("Timeline Play"); }
static void uit_ff_tl_summary() { uit_ff_summary("Timeline Play", 50, 100); }
#define UIT_FF_TL_ROUND                                                                                                \
    uit_do(uit_ff_tl_place), uit_wait(uit_parked, "Play is parked at the playhead", 5000), uit_settle(500),           \
        uit_do(uit_ff_arm_tl), uit_click("Play"), uit_wait(uit_ff_done, "Play's pictures show", 5000),                 \
        uit_do(uit_ff_tl_round), uit_wait(uit_held, "held playing", 5000)
static const UitStep UIT_PLAY_FIRST[] = {
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 20000),
    UIT_FF_TL_ROUND, UIT_FF_TL_ROUND, UIT_FF_TL_ROUND, UIT_FF_TL_ROUND, UIT_FF_TL_ROUND,
    uit_do(uit_ff_tl_summary), uit_do(tl_play_stop),
    {UIT_END},
};

// lib-play: a card's click to its clip on screen, then the Library player's Play 5 times, each after 2 s paused, timed
// from the click in the middle of the picture to its pictures on screen
static void uit_ff_open_report()
{
    uit_ff_round("Library: a card's click, its clip");
    g_uit_ffk = {}; // the rounds are Play's own
}
static void uit_ff_lib_round() { uit_ff_round("Library Play"); }
static void uit_ff_lib_summary() { uit_ff_summary("Library Play", 50, 100); }
#define UIT_FF_LIB_ROUND                                                                                               \
    uit_do(uit_lp_rewind), uit_wait(uit_lp_settled, "the clip plays on, from its start near its end", 5000),           \
        uit_click("video"), uit_wait(uit_lp_paused, "a click in the middle pauses", 3000),                             \
        uit_wait(uit_held, "held paused", 5000), uit_do(uit_ff_arm_lib), uit_click("video"),                           \
        uit_wait(uit_ff_done, "Play's pictures show", 5000), uit_do(uit_ff_lib_round),                                 \
        uit_wait(uit_held, "held playing", 5000)
static const UitStep UIT_LIB_PLAY[] = {
    uit_do(uit_show_library),
    uit_wait(uit_library_ready, "the Library shows its cards", 20000),
    uit_settle(),
    uit_do(uit_ff_arm_lib), uit_click("card 0"),
    uit_wait(uit_ff_done, "a click on a card shows its clip playing", 20000),
    uit_do(uit_ff_open_report),
    uit_wait(uit_held, "held playing", 5000),
    UIT_FF_LIB_ROUND, UIT_FF_LIB_ROUND, UIT_FF_LIB_ROUND, UIT_FF_LIB_ROUND, UIT_FF_LIB_ROUND,
    uit_do(uit_ff_lib_summary),
    {UIT_END},
};

// quit: the copy records for 5 s, then Quit as the tray menu's does it. The press's time (system time, in 100 ns
// since 1601) is logged with the script's end; uitest.ps1 times the copy's processes' exits from it.
static void run_command(const char *text, const char *from); // main.cpp
static bool uit_rec_5s() { return uit_waited(5); }
static void uit_quit()
{
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    log_line("uitest: quit pressed at %llu", ((u64)ft.dwHighDateTime << 32) | ft.dwLowDateTime);
    log_line("uitest: done %s: %d ok, %d failed", g_uit.script, g_uit.ok, g_uit.failed);
    g_uit.on = g_driven = false;
    log_flush();
    run_command("quit", "tray menu");
}
static const UitStep UIT_QUIT[] = {
    uit_wait(uit_recording, "the copy records", 30000),
    uit_wait(uit_rec_5s, "recording for 5 s", 10000),
    uit_do(uit_quit),
    {UIT_END},
};

// erase: the copy records its test picture until its buffer reaches back 75 s, then the stretch from 60 s to 40 s
// before the newest frame is scrubbed over, marked with I and O, and deleted for good with Delete. Every video segment
// it touched is gone from the disk, and the status says Footage deleted. The files are logged ("uitest: erase file"),
// and uitest.ps1 looks for them again once the copy has quit.
static Path tl_seg_file(const BufferIdx &b, const Path &dir, const VideoSeg &seg); // timeline.cpp
static bool tl_erase_done_now();                                                  // timeline.cpp
static i64 tl_newest_frame();                                                     // timeline.cpp
static const i32 UIT_ERASE_FILES = 64;
static Path g_uit_erase_files[UIT_ERASE_FILES];
static i32 g_uit_erase_n;
static bool uit_erase_room()
{
    const BufferIdx *b = g_app.timeline.idx;
    return b && b->seg_count && b->segs[0].start_us <= tl_newest_frame() - 75000000;
}
static void uit_erase_view()
{
    Timeline &tl = g_app.timeline;
    tl.follow = false;
    tl.view_span_us = 120 * 1000000LL;
    tl.view_end_us = tl.idx->newest_us + 5 * 1000000LL;
}
static bool uit_erase_marked()
{
    const Timeline &tl = g_app.timeline;
    i64 len = tl.sel_out - tl.sel_in;
    return tl.sel_in && len >= 15000000 && len <= 25000000;
}
static void uit_erase_note()
{
    const Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    g_uit_erase_n = 0;
    i32 there = 0;
    for (i32 i = 0; i < b.seg_count && g_uit_erase_n < UIT_ERASE_FILES; i++) {
        const VideoSeg &v = b.segs[i];
        if (v.end_us <= tl.sel_in || v.start_us >= tl.sel_out) continue;
        Path &f = g_uit_erase_files[g_uit_erase_n++];
        f = tl_seg_file(b, tl.idx_dir, v);
        char u[MAX_PATH * 3];
        wide_to_utf8(f.s, u, sizeof u);
        log_line("uitest: erase file %s", u);
        there += GetFileAttributesW(f.s) != INVALID_FILE_ATTRIBUTES;
    }
    char line[96];
    snprintf(line, sizeof line, "the stretch's %d video segments are on the disk before the delete (%d)",
             g_uit_erase_n, there);
    uit_check(g_uit_erase_n >= 8 && there == g_uit_erase_n, line);
}
static void uit_erase_check()
{
    i32 left = 0;
    for (i32 i = 0; i < g_uit_erase_n; i++) {
        if (GetFileAttributesW(g_uit_erase_files[i].s) == INVALID_FILE_ATTRIBUTES) continue;
        char u[MAX_PATH * 3];
        wide_to_utf8(g_uit_erase_files[i].s, u, sizeof u);
        log_line("uitest: still on the disk: %s", u);
        left++;
    }
    char line[96];
    snprintf(line, sizeof line, "every one of the %d segments is gone from the disk (%d left)", g_uit_erase_n, left);
    uit_check(g_uit_erase_n && !left, line);
}
static const UitStep UIT_ERASE[] = {
    uit_wait(uit_recording, "the copy records", 30000),
    uit_wait(uit_erase_room, "the buffer reaches back 75 s", 120000),
    uit_do(uit_erase_view), uit_settle(1000),
    uit_scrub_drag("Video row", 4000, 65, 35),
    uit_wait(uit_held, "held after scrubbing over the stretch", 5000),
    uit_scrub_drag("Video row", 0, 60, 60), uit_settle(500), uit_key(ImGuiKey_I), uit_settle(500),
    uit_scrub_drag("Video row", 0, 40, 40), uit_settle(500), uit_key(ImGuiKey_O), uit_settle(500),
    uit_wait(uit_erase_marked, "I and O mark about 20 s", 2000),
    uit_do(uit_erase_note),
    uit_key(ImGuiKey_Delete), uit_settle(500),
    uit_wait(uit_delete_asks, "Delete asks", 5000),
    uit_click("Delete for good"), uit_settle(),
    uit_wait(uit_erase_ended, "the erase ends", 40000),
    uit_wait(tl_erase_done_now, "the status says Footage deleted", 1000),
    uit_do(uit_erase_check),
    uit_settle(1000),
    {UIT_END},
};

// Clear cache (Options > Storage > Cache) on a clip the Library and the editor have shown: the cache empties, and the
// Library's thumbnails, the Timeline's colours and the editor's waveform are made again as each is shown
static i32 g_uit_cache_had[CACHE_KINDS];
static i32 uit_cache_n(CacheKind k)
{
    i32 n = 0;
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW(path_join(cache_path(k), L"*").s, &f);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do n += !(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    while (FindNextFileW(h, &f));
    FindClose(h);
    return n;
}
static void uit_cache_say(const char *when)
{
    char line[256];
    i32 at = snprintf(line, sizeof line, "uitest: cache %s:", when);
    for (i32 k = 0; k < CACHE_KINDS && at < (i32)sizeof line; k++)
        at += snprintf(line + at, sizeof line - at, " %ls %d", CACHE_NAMES[k], uit_cache_n((CacheKind)k));
    log_line("%s", line);
    static const CacheKind LISTED[] = {CACHE_THUMBS, CACHE_COLOURS};
    for (CacheKind k : LISTED) {
        WIN32_FIND_DATAW f;
        HANDLE h = FindFirstFileW(path_join(cache_path(k), L"*").s, &f);
        if (h == INVALID_HANDLE_VALUE) continue;
        do
            if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                log_line("uitest:   %ls\\%ls %lu", CACHE_NAMES[k], f.cFileName, f.nFileSizeLow);
        while (FindNextFileW(h, &f));
        FindClose(h);
    }
}
static void uit_cache_start()
{
    for (auto &s : g_app.config.sounds) s.on = false; // a test copy never sounds
    g_app.config.timeline_colours = true;
}
static void uit_cache_timeline() { uit_store_show("timeline"); }
static void uit_cache_before()
{
    uit_cache_say("before");
    for (i32 k = 0; k < CACHE_KINDS; k++) g_uit_cache_had[k] = uit_cache_n((CacheKind)k);
    uit_check(g_uit_cache_had[CACHE_THUMBS] > 0, "the Library made the clip's thumbnail in the cache");
    uit_check(g_uit_cache_had[CACHE_COLOURS] > 0, "the Timeline made its colours in the cache");
}
static void uit_cache_options() { uit_store_show("storage"); }
static LONG g_uit_cache_gen;
static void uit_cache_click() { g_uit_cache_gen = g_cache.gen; }
static bool uit_cache_done() { return !g_cache.busy && g_cache.gen != g_uit_cache_gen; }
// Every file but those in use (which Clear cache leaves, and says so) is gone. The Timeline's background fill may
// have written its run's colours again by now, so they aren't counted.
static void uit_cache_cleared()
{
    uit_cache_say("cleared");
    i32 n = 0;
    for (i32 k = 0; k < CACHE_KINDS; k++) n += k == CACHE_COLOURS ? 0 : uit_cache_n((CacheKind)k);
    char line[160];
    snprintf(line, sizeof line, "Clear cache leaves only the files in use (%d left, %d in use, %lld bytes freed)", n,
             (int)g_cache.left, (long long)g_cache.freed);
    uit_check(g_cache.freed > 0 && n <= g_cache.left, line);
}
// The Library reads its clips again; a picture it has on show stays in memory and goes to the cache when next made
static bool uit_cache_thumbs() { return uit_cache_n(CACHE_THUMBS) > 0; }
static bool uit_cache_colours() { return uit_cache_n(CACHE_COLOURS) > 0; }
static bool uit_cache_waves() { return !g_uit_cache_had[CACHE_WAVES] || uit_cache_n(CACHE_WAVES) > 0; }
static void uit_cache_after() { uit_cache_say("after"); }
static const UitStep UIT_EDIT_CACHE[] = {
    uit_do(uit_cache_start),
    {UIT_WAIT, 0, uit_edit_scrub_ready, "the editor has the clip open", 30000}, uit_settle(3000),
    uit_do(uit_cache_timeline), uit_wait(uit_timeline_ready, "the Timeline's footage is read", 20000),
    uit_wait(uit_cache_colours, "the Timeline's colours are made", 60000),
    uit_do(uit_show_library), uit_wait(uit_library_ready, "the Library shows its cards", 20000), uit_settle(2000),
    uit_do(uit_cache_before),
    uit_do(uit_cache_options), uit_settle(2000),
    uit_do(uit_cache_click), uit_click("Clear cache", "Options: Clear cache"),
    uit_wait(uit_cache_done, "Clear cache finishes", 30000), uit_do(uit_cache_cleared),
    uit_do(uit_show_library), uit_wait(uit_library_ready, "the Library shows its cards again", 20000),
    uit_wait(uit_cache_thumbs, "the Library reads its clips again into the cache", 30000),
    uit_do(uit_cache_timeline), uit_wait(uit_cache_colours, "the Timeline makes its colours again", 60000),
    uit_do(uit_show_library), uit_wait(uit_library_ready, "back on the Library", 20000), uit_settle(1000),
    uit_rclick("card 0"), uit_settle(), uit_click("Edit"),
    uit_wait(uit_editor_ready, "the editor opens the clip again", 15000), uit_settle(3000),
    uit_wait(uit_cache_waves, "the editor makes its waveform again, if it made one before", 20000),
    uit_do(uit_cache_after), uit_click("back"), uit_settle(1000),
    {UIT_END},
};

// Options' sounds card with every sound off: Rekodr's own sounds at first, with no upload rows; the Custom sound
// effects tick brings them in (each saying Rekodr's sound) and takes them out again, keeping nothing it shouldn't
static void uit_snd_start()
{
    for (auto &s : g_app.config.sounds) s.on = false, s.own = {}; // a test copy never sounds
    g_app.config.custom_sounds = false;
    uit_store_show("sounds");
}
static bool uit_snd_builtin()
{
    return !g_app.config.custom_sounds && uit_find("Custom sound effects") && !uit_find("upload");
}
static bool uit_snd_custom() { return g_app.config.custom_sounds && uit_find("upload") && uit_find("remove"); }
static void uit_snd_quiet()
{
    bool any = false;
    for (const auto &s : g_app.config.sounds) any |= s.on;
    uit_check(!any, "every sound stayed off");
}
static const UitStep UIT_SOUNDS[] = {
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 20000),
    uit_do(uit_snd_start), uit_settle(2000),
    uit_wait(uit_snd_builtin, "Sounds: Rekodr's own, no upload rows", 5000),
    uit_click("Custom sound effects", "Sounds: tick Custom sound effects"), uit_settle(),
    uit_wait(uit_snd_custom, "Sounds: ticked, each sound has its upload and remove", 5000),
    uit_click("Custom sound effects", "Sounds: untick"), uit_settle(),
    uit_wait(uit_snd_builtin, "Sounds: unticked, the upload rows are gone", 5000),
    uit_click("Custom sound effects"), uit_settle(),
    uit_wait(uit_snd_custom, "Sounds: ticked again for the shot", 5000),
    uit_do(uit_snd_quiet), uit_settle(1000),
    {UIT_END},
};

// small-set, then small-kept after a restart (prove.py small): the playback volume is one for the Timeline, the
// Library's player and the editor, and M mutes and Space plays and pauses in each; a theme picked in Options and the
// volume are kept over the restart. Each logs "uitest: small volume <v> theme <t>".
static i32 row_theme_of(const Config &c); // config.cpp
static f32 g_uit_small_volume;
static void uit_show_timeline() { g_app.ui.screen = SCREEN_TIMELINE; }
static bool uit_tl_volume_shown() { return g_app.ui.screen == SCREEN_TIMELINE && uit_find("Volume"); }
static void uit_small_note() { g_uit_small_volume = g_app.config.play_volume; }
static bool uit_small_same()
{
    return !g_app.config.play_muted && fabsf(g_app.config.play_volume - g_uit_small_volume) < 0.0005f;
}
static bool uit_tl_unmuted_same() { return uit_small_same(); }
static bool uit_tl_playing() { return g_app.timeline.playing; }
static bool uit_lp_playing() { return g_app.library.player.open && !g_app.library.player.paused; }
static bool uit_ed_playing() { return !g_app.editor.player.paused; }
static bool uit_ed_paused() { return g_app.editor.player.paused; }
static bool uit_theme_ocean() { return row_theme_of(g_app.config) == 2; } // ROW_THEMES: Softened, Pastel, Ocean, Neon
static void uit_small_log()
{
    log_line("uitest: small volume %.4f theme %d", g_app.config.play_volume, row_theme_of(g_app.config));
}
static const UitStep UIT_SMALL_SET[] = {
    uit_do(uit_show_timeline),
    uit_wait(uit_timeline_ready, "the Timeline's footage is read", 30000),
    uit_do(uit_view_close),
    uit_wait(uit_tl_volume_shown, "the Timeline shows its volume", 10000),
    uit_settle(1000),
    uit_wheel("Volume", -1, 3, 0),
    uit_wait(uit_tl_quieter, "Timeline: the wheel over the slider turns it down", 3000),
    uit_settle(1500), // the wheel's change is saved once it rests
    uit_do(uit_small_note),
    uit_key(ImGuiKey_M),
    uit_wait(uit_tl_muted, "Timeline: M mutes", 3000),
    uit_key(ImGuiKey_M),
    uit_wait(uit_tl_unmuted_same, "Timeline: M unmutes, at the same volume", 3000),
    uit_key(ImGuiKey_Space),
    uit_wait(uit_tl_playing, "Timeline: Space plays", 5000),
    uit_key(ImGuiKey_Space),
    uit_wait(uit_tl_paused, "Timeline: Space pauses", 3000),
    uit_do(uit_show_library),
    uit_wait(uit_library_ready, "the Library shows its cards", 20000),
    uit_settle(),
    uit_click("card 0"),
    uit_wait(uit_lp_open, "a click on a card plays it", 20000),
    uit_wait(uit_small_same, "Library's player: the Timeline's volume", 1000),
    uit_key(ImGuiKey_M),
    uit_wait(uit_tl_muted, "Library's player: M mutes", 3000),
    uit_key(ImGuiKey_M),
    uit_wait(uit_small_same, "Library's player: M unmutes, at the same volume", 3000),
    uit_wait(uit_lp_playing, "Library's player: playing", 3000),
    uit_key(ImGuiKey_Space),
    uit_wait(uit_lp_paused, "Library's player: Space pauses", 3000),
    uit_key(ImGuiKey_Space),
    uit_wait(uit_lp_playing, "Library's player: Space plays", 3000),
    uit_key(ImGuiKey_Escape), uit_settle(), // the player closes
    uit_wait(uit_library_ready, "the Library shows its cards again", 20000),
    uit_rclick("card 0"), uit_settle(),
    uit_click("Edit"),
    uit_wait(uit_editor_ready, "the editor shows the clip", 15000),
    uit_wait(uit_small_same, "editor: the Timeline's volume", 1000),
    uit_key(ImGuiKey_M),
    uit_wait(uit_tl_muted, "editor: M mutes", 3000),
    uit_key(ImGuiKey_M),
    uit_wait(uit_small_same, "editor: M unmutes, at the same volume", 3000),
    uit_wait(uit_ed_paused, "editor: paused at the start", 3000),
    uit_key(ImGuiKey_Space),
    uit_wait(uit_ed_playing, "editor: Space plays", 3000),
    uit_key(ImGuiKey_Space),
    uit_wait(uit_ed_paused, "editor: Space pauses", 3000),
    uit_click("Options"), uit_settle(),
    uit_click("General"), uit_settle(),
    uit_click("Ocean"),
    uit_wait(uit_theme_ocean, "Options: the Ocean theme is picked", 3000),
    uit_settle(1000),
    uit_do(uit_small_log),
    {UIT_END},
};
static const UitStep UIT_SMALL_KEPT[] = {
    uit_do(uit_show_timeline),
    uit_wait(uit_tl_volume_shown, "the Timeline shows its volume", 30000),
    uit_wait(uit_theme_ocean, "the Ocean theme is kept", 1000),
    uit_do(uit_small_log),
    {UIT_END},
};

// enter and quick-done, for prove.py enter: Enter as the Timeline's key (a save of what's picked), and the quick
// save's end, back to the game
static void tl_quick_done(); // timeline.cpp
static const UitStep UIT_ENTER[] = {uit_key(ImGuiKey_Enter), {UIT_END}};
static const UitStep UIT_QUICK_DONE[] = {uit_do(tl_quick_done), {UIT_END}};

static const struct {
    const char    *name;
    const UitStep *steps;
} UIT_SCRIPTS[] = {
    {"card-play", UIT_CARD_PLAY},
    {"small-set", UIT_SMALL_SET},
    {"small-kept", UIT_SMALL_KEPT},
    {"enter", UIT_ENTER},
    {"quick-done", UIT_QUICK_DONE},
    {"game-pick", UIT_GAME_PICK},
    {"video-style", UIT_VIDEO_STYLE},
    {"video-style-kept", UIT_VIDEO_STYLE_KEPT},
    {"live-edge", UIT_LIVE},
    {"video-row", UIT_VIDEO_ROW},
    {"colours-bg", UIT_COLOURS_BG},
    {"colour-bright", UIT_COLOUR_BRIGHT},
    {"waves", UIT_WAVES},
    {"solo", UIT_SOLO},
    {"mic-menu", UIT_MIC_MENU},
    {"play", UIT_PLAY},
    {"preview-zoom", UIT_PREVIEW_ZOOM},
    {"scrub", UIT_SCRUB},
    {"live-waves", UIT_LIVE_WAVES},
    {"live-lanes", UIT_LIVE_LANES},
    {"live-start", UIT_LIVE_START},
    {"bands", UIT_BANDS},
    {"zoom-keys", UIT_ZOOM_KEYS},
    {"pages", UIT_PAGES},
    {"library", UIT_LIBRARY},
    {"lib-player", UIT_LIB_PLAYER},
    {"lib-seek-nav", UIT_LIB_SEEK_NAV},
    {"pulse-timeline", UIT_PULSE_TIMELINE},
    {"pulse-player", UIT_PULSE_PLAYER},
    {"lib-play", UIT_LIB_PLAY},
    {"play-first", UIT_PLAY_FIRST},
    {"quit", UIT_QUIT},
    {"erase", UIT_ERASE},
    {"menus", UIT_MENUS},
    {"delete", UIT_DELETE},
    {"delete-undo", UIT_DELETE_UNDO},
    {"editor", UIT_EDITOR},
    {"editor-marks", UIT_EDITOR_MARKS},
    {"editor-look", UIT_EDITOR_LOOK},
    {"save-panel", UIT_SAVE_PANEL},
    {"options", UIT_OPTIONS},
    {"share-logs", UIT_SHARE_LOGS},
    {"share-logs-close", UIT_SHARE_LOGS_CLOSE},
    {"erase-held", UIT_ERASE_HELD},
    {"oldbuf-held", UIT_OLDBUF_HELD},
    {"edit-scrub", UIT_EDIT_SCRUB},
    {"edit-cache", UIT_EDIT_CACHE},
    {"repeat", UIT_REPEAT},
    {"video-hover", UIT_VIDEO_HOVER},
    {"rows-menu", UIT_ROWS_MENU},
    {"rows-menu-options", UIT_ROWS_MENU_OPTIONS},
    {"timeline-sound", UIT_TIMELINE_SOUND},
    {"frame-step", UIT_FRAME_STEP},
    {"redraw", UIT_REDRAW},
    {"head-in", UIT_HEAD}, {"head-out", UIT_HEAD}, {"head-mid", UIT_HEAD}, {"head-drag", UIT_HEAD_DRAG},
    {"gap-play", UIT_GAP_PLAY}, {"sound-only", UIT_SOUND_ONLY},
    {"viewbar-ends", UIT_VIEWBAR_ENDS},
    {"viewbar-left", UIT_VIEWBAR_LEFT},
    {"storage", UIT_STORAGE},
    {"sounds", UIT_SOUNDS},
    {"tip-fit", UIT_TIP_FIT}, {"tip-in", UIT_TIP_IN}, {"tip-clear", UIT_TIP_CLEAR},
    {"edit-tip-play", UIT_TIP_ED_PLAY}, {"edit-tip-zoom", UIT_TIP_ED_ZOOM}, {"edit-tip-split", UIT_TIP_ED_SPLIT},
};

// `uitest <script>`: starts it, in a test copy only
static void uit_start(const char *name)
{
    if (!is_test_copy()) return;
    for (const auto &s : UIT_SCRIPTS) {
        if (strcmp(s.name, name)) continue;
        g_uit = {};
        g_uit.on = g_driven = true;
        str_set(g_uit.script, name);
        g_uit.steps = s.steps;
        g_uit.step_ms = GetTickCount64();
        log_line("uitest: start %s", name);
        ui_wake(2);
        return;
    }
    log_line("uitest: no script %s", name);
}

// One frame of the input step under way. A click is the mouse there, the button down, then up, a frame each (a
// double click twice); its timing starts at the press that does it: the release for the left button, the press for
// the right. A drag: there, down, moved a little each frame, up. The wheel: there, then a turn each frame. Typing:
// a character each frame. A key: down, then up.
static void uit_input(const UitStep &s)
{
    ImGuiIO &io = ImGui::GetIO();
    i32 f = g_uit.in_at++;
    switch (s.op) {
    case UIT_CLICK:
    case UIT_RCLICK:
    case UIT_DCLICK:
        if (f == 0) io.AddMousePosEvent(g_uit.at.x, g_uit.at.y);
        else io.AddMouseButtonEvent(g_uit.button, f % 2 == 1);
        if (f == (s.op == UIT_RCLICK ? 1 : s.op == UIT_DCLICK ? 3 : 2)) uit_time_start(s.what), uit_ff_press();
        break;
    case UIT_DRAG:
        if (f == 0) io.AddMousePosEvent(g_uit.at.x, g_uit.at.y);
        else if (f == 1) io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        else if (f < g_uit.in_len - 1) {
            f32 k = (f32)(f - 1) / s.frames;
            io.AddMousePosEvent(floorf(g_uit.at.x + s.dx * k), floorf(g_uit.at.y + s.dy * k));
            if (f == 2) uit_time_start(s.what);
        } else io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        break;
    case UIT_WHEEL:
        if (f == 0) io.AddMousePosEvent(g_uit.at.x, g_uit.at.y);
        else {
            io.AddMouseWheelEvent(0, s.dy);
            if (f == 1) uit_time_start(s.what);
        }
        break;
    case UIT_TYPE:
        if (f == 0) uit_time_start(s.what);
        if (s.text[f] == '\n') {
            io.AddKeyEvent(ImGuiKey_Enter, true);
            io.AddKeyEvent(ImGuiKey_Enter, false);
        } else io.AddInputCharacter((u8)s.text[f]);
        break;
    case UIT_KEY:
        if (f == 0) {
            uit_time_start(s.what);
            if (s.dx == 1) io.AddKeyEvent(ImGuiMod_Ctrl, true);
            io.AddKeyEvent(s.key, true);
        } else {
            io.AddKeyEvent(s.key, false);
            if (s.dx == 1) io.AddKeyEvent(ImGuiMod_Ctrl, false);
        }
        break;
    default: break;
    }
    if (g_uit.in_at == g_uit.in_len) {
        g_uit.in_len = 0;
        uit_next();
    }
}

// Each frame, between the window's input and ImGui's frame: the script's next move. Frames keep coming while it
// runs (while Play is measured, at least every 50 ms). A frame drawn inside a step (the window resized draws as it
// goes) only counts.
static void uit_frame()
{
    static bool in_step;
    if (!g_uit.on) return;
    g_uit.frame_t = clock_qpc();
    if (in_step) return;
    g_uit.frame++;
    g_uit.cards = 0;
    g_uit_seen_last = g_uit_seen;
    g_uit_seen = {};
    uit_measure_frame();
    uit_live_frame();
    uit_lw_frame();
    uit_ll_frame();
    uit_scrub_frame();
    // While Play is measured the window draws as it would without a script (a playing video draws at its own
    // frames), and at least every 50 ms for the script's waits
    // While the live edge is measured, only the Timeline's own timed frames come (the edge's pixel steps), and one a
    // second at least for the wait
    if (g_uit_free_due && g_uit.steps[g_uit.step].op == UIT_WAIT) {
        if (!g_app.ui.frame_due || g_uit_free_due < g_app.ui.frame_due) g_app.ui.frame_due = g_uit_free_due;
    } else if ((g_uit_play.on || g_uit_live.on || g_uit_ll.on || g_uit_ff.on) &&
               g_uit.steps[g_uit.step].op == UIT_WAIT) {
        i64 due = now_us() + (g_uit_live.on || g_uit_ll.on ? 1000000 : 50000);
        if (!g_app.ui.frame_due || due < g_app.ui.frame_due) g_app.ui.frame_due = due;
    } else ui_wake(2);
    ImGui::GetIO().ConfigInputTextCursorBlink = false; // a blinking caret never settles
    const UitStep &s = g_uit.steps[g_uit.step];
    if (g_uit.in_len) {
        uit_input(s);
        return;
    }
    u64 waited = GetTickCount64() - g_uit.step_ms;
    ImGuiIO &io = ImGui::GetIO();
    if (g_uit.drag) { // a scrub drag from from_s to to_s on the target's time, over s.ms: a move a frame
        const UitTarget *t = uit_find(s.target);
        if (!t || t->t_z == t->t_a) {
            uit_check(false, "the drag's target stayed there");
            g_uit.drag = 0;
            uit_next();
            return;
        }
        u64 ms = GetTickCount64();
        f64 k = g_uit.drag < 3 ? 0 : g_uit.drag == 4 || !s.ms ? 1 : ImMin((f64)(ms - g_uit.drag_t0) / s.ms, 1.0);
        f64 sec = s.from_s + (s.to_s - s.from_s) * k;
        f32 x = t->a.x + (f32)((sec - t->t_a) / (t->t_z - t->t_a) * (t->z.x - t->a.x));
        io.AddMousePosEvent(x, floorf((t->a.y + t->z.y) / 2));
        if (g_uit.drag == 1) {
            g_uit.drag = 2;
        } else if (g_uit.drag == 2) {
            io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
            g_uit_scrub = {};
            g_uit_scrub.on = g_uit_scrub.down = true;
            g_uit_scrub.player = strcmp(s.target, "Video row") != 0;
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
    case UIT_DCLICK:
    case UIT_DRAG:
    case UIT_WHEEL:
        if (const UitTarget *t = uit_find(s.target); t && !uit_in_window(t)) {
            // Drawn outside the window this frame (a page just shown lays out again): a click there hits nothing
            if (waited > 5000) {
                snprintf(what, sizeof what, "%s is inside the window (at %.0f,%.0f)", s.target, t->a.x, t->a.y);
                uit_check(false, what);
                uit_next();
            }
        } else if (t) {
            g_uit.at = ImVec2(floorf((t->a.x + t->z.x) / 2), floorf((t->a.y + t->z.y) / 2));
            g_uit.button = s.op == UIT_RCLICK ? ImGuiMouseButton_Right : ImGuiMouseButton_Left;
            g_uit.in_at = 0;
            g_uit.in_len = s.op == UIT_DCLICK  ? 5
                           : s.op == UIT_DRAG  ? s.frames + 3
                           : s.op == UIT_WHEEL ? s.frames + 1
                                               : 3;
            uit_input(s);
        } else if (waited > 5000) {
            snprintf(what, sizeof what, "%s is there", s.target);
            uit_check(false, what);
            uit_next();
        }
        break;
    case UIT_SCRUB_DRAG:
        if (uit_find(s.target)) {
            g_uit.drag = 1;
        } else if (waited > 5000) {
            snprintf(what, sizeof what, "%s is there to drag", s.target);
            uit_check(false, what);
            uit_next();
        }
        break;
    case UIT_TYPE:
    case UIT_KEY:
        g_uit.in_at = 0;
        g_uit.in_len = s.op == UIT_TYPE ? (i32)strlen(s.text) : 2;
        uit_input(s);
        break;
    case UIT_SETTLE:
        if (uit_time_settled(waited > (u64)s.ms)) uit_next();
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
        in_step = true;
        s.run();
        in_step = false;
        uit_next();
        break;
    case UIT_END:
        log_line("uitest: done %s: %d ok, %d failed", g_uit.script, g_uit.ok, g_uit.failed);
        g_uit.on = g_driven = false;
        break;
    }
}
