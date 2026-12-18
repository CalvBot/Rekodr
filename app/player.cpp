// The video player the library and the editor share: one file played by play.cpp's engine (the picture decoded on
// the GPU into a texture the window draws, every audio track a lane of its own with its own volume), drawn as an
// ImGui image. The file is read for what's in it on a thread of its own first (PlayerProbe), so opening a long
// recording never holds the window. An Advanced edit plays its sequence on the same engine (player_sequence): the
// picture's items on the video lane, each track's items on its lane.

// EV_LIBRARY sub-kinds (`a`), shared with library.cpp.
enum LibEventKind : i64 {
    LIB_EV_SCANNED, // b: scan gen; the scan worker has published new items
    LIB_EV_RESULTS, // thumbnails or strips are ready to upload
    LIB_EV_DELETED, // b: (how many were to go << 32) | how many went; a Delete of the selection has finished
    LIB_EV_WAKE,    // a worker has something to show: frames for stepping back (step_landed), the webcam's copy
};

// From a worker thread: the UI draws again (ui_wake is the UI thread's alone)
static void lib_wake_post()
{
    Event e = {};
    e.kind = EV_LIBRARY;
    e.a = LIB_EV_WAKE;
    event_post(e);
}

// A player following another clock (the webcam under Advanced's items): one under SYNC_CARRY from where the next
// item starts carries on with no seek; one SYNC_DRIFT off is moved back, but only SYNC_SETTLE s after it was last
// moved, since a seek in a long file takes a while and judging it again straight after only seeks it again.
static const f64 SYNC_CARRY = 0.08, SYNC_DRIFT = 0.15, SYNC_SETTLE = 1.0;

static bool sync_carries(f64 at, f64 want) { return fabs(at - want) < SYNC_CARRY; }

// At `at` where it should be at `want`, last moved at `moved` (ImGui time): settled, and too far off
static bool sync_drifted(f64 at, f64 want, f64 moved, f64 now)
{
    return now - moved > SYNC_SETTLE && fabs(at - want) > SYNC_DRIFT;
}

// Stepping back. The engine goes back only by a seek, which decodes from the keyframe before (one every 2 s in
// Rekodr's footage) and takes up to half a second. So once the library's player has stood paused a moment, an
// export worker decodes the frames just before where it stands (export_frames), and they are kept here. A step back
// shows the one before from them at once, in place of the engine's picture, and the engine stays where it is until
// it plays or moves. When the steps near the oldest frame held, the ones before it are fetched and held in front of
// those, which stay for stepping forward again; frames further on than that are let go.

static const f64 STEP_IDLE = 0.3;                         // paused this long (s) before the frames are fetched
static const i64 STEP_FETCH_BYTES = 192ll << 20;          // bytes of frames in one fetch; two are held
static const i32 STEP_MAX = 120, STEP_MIN = 8;            // frames in one fetch
static const i32 STEP_AHEAD = 60; // frames before the last held at which a step on sends the engine past them
static const i32 STEP_VIEW_W = 1280, STEP_VIEW_H = 720;   // frames are at least this sharp, when the video is,
static const i32 STEP_SHARP_W = 1920, STEP_SHARP_H = 1080; // and at most this

// One fetch, on a thread of its own. If the player lets it go first, the thread frees it.
struct StepFill {
    Path          path;
    u32           gen;
    f64           at;
    i32           max_w, max_h, max_n;
    MediaFrames   got;
    char          err[256];
    u64           started_ms;
    volatile LONG state; // 0 working, 1 done, 2 let go
};

// The frames held: those of the newest fetch (c[0]), then those of the fetch before it past them (c[1] from `skip`).
struct StepCache {
    MediaFrames               c[2]; // each in order (first 0)
    i32                       skip;
    i32                       shown; // the frame on show in place of the engine's, -1 none
    i32                       back;  // steps back waiting for a fetch
    ID3D11Texture2D          *tex;
    ID3D11ShaderResourceView *srv;
    i32                       tex_w, tex_h;
    i32                       view_w, view_h; // the size the whole picture was last drawn at, in pixels
    f64                       still_since;    // ImGui time it was last playing or moving
    f64                       failed_at;      // where the last fetch failed: not tried there again
    f64                       ahead;          // where the engine was sent out of sight (player_step)
    StepFill                 *fill;
};

static i32 step_n(const StepCache &s) { return s.c[0].n + (s.c[1].n ? s.c[1].n - s.skip : 0); }

static f64 step_t(const StepCache &s, i32 i)
{
    return i < s.c[0].n ? s.c[0].t[i] : s.c[1].t[i - s.c[0].n + s.skip];
}

static const u8 *step_px(const StepCache &s, i32 i)
{
    return i < s.c[0].n ? media_frames_at(s.c[0], i) : media_frames_at(s.c[1], i - s.c[0].n + s.skip);
}

static void step_drop(StepCache *s)
{
    media_frames_free(&s->c[0]);
    media_frames_free(&s->c[1]);
    s->skip = 0;
    s->shown = -1;
}

static DWORD WINAPI step_fill_thread(void *arg)
{
    StepFill *f = (StepFill *)arg;
    export_frames(f->path, f->at, f->max_w, f->max_h, f->max_n, &f->got, f->err, sizeof f->err);
    if (InterlockedCompareExchange(&f->state, 1, 0) == 2) {
        media_frames_free(&f->got);
        free(f);
        return 0;
    }
    lib_wake_post();
    return 0;
}

static void step_let_go(StepCache *s)
{
    StepFill *f = s->fill;
    s->fill = 0;
    s->back = 0;
    if (f && InterlockedCompareExchange(&f->state, 2, 0) == 1) {
        media_frames_free(&f->got);
        free(f);
    }
}

static void step_free(Player *p)
{
    StepCache *s = p->step;
    if (!s) return;
    step_let_go(s);
    step_drop(s);
    gpu_release(s->srv);
    gpu_release(s->tex);
    free(s);
    p->step = 0;
}

static bool step_shown(const Player &p) { return p.step && p.step->shown >= 0; }

// The length of a frame in the frames held.
static f64 step_dt(const StepCache &s)
{
    const MediaFrames &m = s.c[0];
    return m.n > 1 ? (m.t[m.n - 1] - m.t[0]) / (m.n - 1) : 1.0 / 60;
}

// The frame held that shows at `t`, -1 if none does.
static i32 step_index(const StepCache &s, f64 t)
{
    i32 i = step_n(s) - 1;
    while (i >= 0 && step_t(s, i) > t + 0.001) i--;
    return i >= 0 && t - step_t(s, i) < 1.5 * step_dt(s) ? i : -1;
}

// Fetches the frames up to the one at `at`, unless a fetch is on its way.
static void step_fetch(Player *p, f64 at)
{
    StepCache *s = p->step;
    if (s->fill || fabs(at - s->failed_at) < 0.001) return;
    StepFill *f = (StepFill *)calloc(1, sizeof *f);
    if (!f) return;
    f->path = p->path;
    f->gen = p->gen;
    f->at = at;
    f->max_w = ImMin(ImMin((i32)p->width, ImMax(s->view_w, STEP_VIEW_W)), STEP_SHARP_W);
    f->max_h = ImMin(ImMin((i32)p->height, ImMax(s->view_h, STEP_VIEW_H)), STEP_SHARP_H);
    f->max_n = (i32)ImClamp(STEP_FETCH_BYTES / ((i64)f->max_w * f->max_h * 4), (i64)STEP_MIN, (i64)STEP_MAX);
    f->started_ms = GetTickCount64();
    HANDLE th = CreateThread(0, 0, step_fill_thread, f, 0, 0);
    if (!th) {
        free(f);
        return;
    }
    CloseHandle(th);
    s->fill = f;
}

static void step_show(Player *p, i32 i)
{
    StepCache *s = p->step;
    i32 w = s->c[0].w, h = s->c[0].h;
    if (!s->tex || s->tex_w != w || s->tex_h != h) {
        gpu_release(s->srv);
        gpu_release(s->tex);
        s->srv = 0;
        s->tex = 0;
        if (!gpu_texture_bgra(w, h, &s->tex, &s->srv)) return;
        s->tex_w = w;
        s->tex_h = h;
    }
    g_gpu.context->UpdateSubresource(s->tex, 0, 0, step_px(*s, i), (UINT)w * 4, 0);
    s->shown = i;
    p->pos = step_t(*s, i);
    ui_wake();
}

// One step back from the frames held. False when they don't hold the frame before.
static bool step_back(Player *p)
{
    StepCache *s = p->step;
    if (!s || !step_n(*s)) return false;
    i32 i = s->shown >= 0 ? s->shown : step_index(*s, p->pos);
    if (i < 0) return false;
    if (i > 0) step_show(p, i - 1);
    return i > 0 || step_t(*s, 0) < 0.001; // at the file's first frame there's nothing before
}

// A fetch that's done. Its frames go in front of those held when it ends among them (the fetch before is let go),
// else in their place; but not while a frame on show isn't among them. Steps back that waited for it are taken.
static void step_landed(Player *p)
{
    StepCache *s = p->step;
    StepFill *f = s->fill;
    if (!f || f->state != 1) return;
    s->fill = 0;
    MediaFrames &g = f->got;
    if (!g.n) {
        s->failed_at = f->at;
        log_line("player %d: no frames before %.3f s: %s", p->id, f->at, f->err);
    } else if (f->gen == p->gen) {
        log_line("player %d: %d frames of %dx%d before %.3f s in %llu ms", p->id, g.n, g.w, g.h, f->at,
                 GetTickCount64() - f->started_ms);
        const MediaFrames &c = s->c[0];
        f64 dt = step_dt(*s), last = g.t[g.n - 1], was = s->shown >= 0 ? step_t(*s, s->shown) : -1;
        bool joins = c.n && c.w == g.w && c.h == g.h && last >= c.t[0] - 1.5 * dt && last <= c.t[c.n - 1] + 0.5 * dt;
        if (was < 0 || (last >= was - 0.5 * dt && g.t[0] <= was + 0.5 * dt)) {
            if (joins) {
                media_frames_free(&s->c[1]);
                s->c[1] = s->c[0];
                s->skip = 0;
                while (s->skip < s->c[1].n && s->c[1].t[s->skip] <= last + 0.5 * dt) s->skip++;
            } else step_drop(s);
            s->c[0] = g;
            g = {};
            s->shown = -1;
            if (was >= 0)
                for (i32 i = 0; i < step_n(*s) && s->shown < 0; i++)
                    if (fabs(step_t(*s, i) - was) < 0.5 * dt) s->shown = i;
        }
    }
    media_frames_free(&g);
    free(f);
    i32 back = s->back;
    s->back = 0;
    while (back-- > 0 && step_back(p)) {}
}

// Each frame for the library's player: takes a fetch that's done, and once it has stood paused a moment, fetches
// the frames before the one on show unless they're held. True while it waits to.
static bool step_update(Player *p)
{
    if (p->id != 0 || !p->loaded || !p->frame_ready || !p->width) return false;
    f64 now = ImGui::GetTime();
    bool still = p->paused && !p->seeking && !p->scrubbing;
    if (!p->step) {
        if (!still) return false;
        p->step = (StepCache *)calloc(1, sizeof *p->step);
        if (!p->step) return false;
        p->step->shown = -1;
        p->step->failed_at = -1;
        p->step->still_since = now;
    }
    StepCache *s = p->step;
    step_landed(p);
    if (!still) {
        s->still_since = now;
        return false;
    }
    if (s->fill) return false;
    if (now - s->still_since < STEP_IDLE) return true;
    f64 cur = s->shown >= 0 ? step_t(*s, s->shown) : p->pos;
    i32 i = s->shown >= 0 ? s->shown : step_index(*s, cur);
    if (i < 0 || (i < s->c[0].n / 2 && step_t(*s, 0) > 0.001)) step_fetch(p, cur);
    return false;
}

// Scrubbing: while a scrub bar or playhead is held, the picture comes from the scrub worker (export.cpp's g_scrub,
// shared with the Timeline) instead of from the engine seeking. A paused engine seeks once when it's let go; the
// scrub's picture stays up until the engine's frame from there is in.
static const i32 PSCRUB_W = 1280, PSCRUB_H = 720;
static const f32 PSCRUB_NEAR = 0.1f;   // a picture kept this close will do while the drag goes on
static const f64 PSCRUB_SETTLE = 1.0;  // the longest a near picture waits for the engine after it's let go

struct PlayerScrub {
    ID3D11Texture2D          *tex;
    ID3D11ShaderResourceView *srv;
    i32                       tex_w, tex_h;
    bool                      shown;    // its picture is on show in place of the engine's
    bool                      active;   // held, or let go and waiting for the engine's frame
    bool                      settling; // let go
    f64                       settle_since;
    u32                       pictures; // scrub pictures shown so far
    bool                      exact;    // the one shown is the frame at the playhead (asked for on letting go)
    bool                      rest;     // the one shown is the full-resolution frame at rest (prest_update)
    bool                      rest_wait; // and it's been asked for, at rest_t
    f64                       rest_t;
};

// The thread that asks for the players' scrub pictures, the newest ask first; answers wait for player_update.
static struct {
    SRWLOCK            lock;
    CONDITION_VARIABLE wake;
    HANDLE             thread;
    bool               want;
    ScrubAsk           ask;
    u8                 id;
    u32                gen;
    u8                *px; // the answer, from malloc; 0 with none
    u8                 px_id;
    u32                px_gen;
    bool               px_exact;
    bool               rest, px_rest; // the ask is, and the answer was, a full-resolution frame at rest
    f64                px_at;         // the time the answer was asked for
    i32                w, h;
    // The seek bar's hover picture: asked for after the ask above, in a slot of its own
    bool               hover_want;
    ScrubAsk           hover_ask;
    u8                 hover_id;
    u32                hover_gen;
    u8                *hover_px; // the answer, from malloc; 0 with none
    u8                 hover_px_id;
    u32                hover_px_gen;
    f64                hover_px_at;
    i32                hover_w, hover_h;
} g_pscrub;

static DWORD WINAPI pscrub_thread(void *)
{
    static ScrubAsk a;
    for (;;) {
        AcquireSRWLockExclusive(&g_pscrub.lock);
        while (!g_pscrub.want && !g_pscrub.hover_want)
            SleepConditionVariableSRW(&g_pscrub.wake, &g_pscrub.lock, INFINITE, 0);
        bool hover = !g_pscrub.want; // a scrub or a picture at rest first
        a = hover ? g_pscrub.hover_ask : g_pscrub.ask;
        bool rest = g_pscrub.rest;
        u8 id = hover ? g_pscrub.hover_id : g_pscrub.id;
        u32 gen = hover ? g_pscrub.hover_gen : g_pscrub.gen;
        (hover ? g_pscrub.hover_want : g_pscrub.want) = false;
        ReleaseSRWLockExclusive(&g_pscrub.lock);

        ScrubAnswer ans;
        u8 *px = 0;
        f64 t0 = scrub_ms();
        if (!scrub_ask(&g_scrub, a, &ans, &px)) {
            DEV_LOG("player %d: no scrub picture at %.3f s: %s", id, a.at, ans.err);
            continue;
        }
        if (hover) {
            AcquireSRWLockExclusive(&g_pscrub.lock);
            free(g_pscrub.hover_px);
            g_pscrub.hover_px = px;
            g_pscrub.hover_px_id = id;
            g_pscrub.hover_px_gen = gen;
            g_pscrub.hover_px_at = a.at;
            g_pscrub.hover_w = ans.w;
            g_pscrub.hover_h = ans.h;
            ReleaseSRWLockExclusive(&g_pscrub.lock);
            lib_wake_post();
            continue;
        }
        g_pscrub_ask_ms += scrub_ms() - t0;
        g_pscrub_took.open += ans.took.open;
        g_pscrub_took.decode += ans.took.decode;
        g_pscrub_took.down += ans.took.down;
        g_pscrub_took.scale += ans.took.scale;
        g_pscrub_took.decoded += ans.took.decoded;
        g_pscrub_took_n++;
        AcquireSRWLockExclusive(&g_pscrub.lock);
        free(g_pscrub.px);
        g_pscrub.px = px;
        g_pscrub.px_id = id;
        g_pscrub.px_gen = gen;
        g_pscrub.px_exact = a.near_s == 0;
        g_pscrub.px_rest = rest;
        g_pscrub.px_at = a.at;
        g_pscrub.w = ans.w;
        g_pscrub.h = ans.h;
        ReleaseSRWLockExclusive(&g_pscrub.lock);
        lib_wake_post(); // shown at once, not at the window's next draw
    }
}

// Asks for the picture at `t`: while dragging, one kept nearby will do; `exact` (let go) wants the frame itself.
static void pscrub_want(Player *p, f64 t, bool exact)
{
    if (!p->scrub) p->scrub = (PlayerScrub *)calloc(1, sizeof *p->scrub);
    if (!p->scrub) return;
    p->scrub->active = true;
    p->scrub->settling = false;
    if (p->scrub->rest) p->scrub->rest = p->scrub->shown = false;
    p->scrub->rest_wait = false;
    ScrubAsk a = {};
    a.file = p->path;
    a.at = t;
    a.near_s = exact ? 0 : PSCRUB_NEAR;
    a.max_w = PSCRUB_W;
    a.max_h = PSCRUB_H;
    a.hw = 1;
    a.pool = !scrub_copies_shown();
    AcquireSRWLockExclusive(&g_pscrub.lock);
    g_pscrub.ask = a;
    g_pscrub.rest = false;
    g_pscrub.id = p->id;
    g_pscrub.gen = p->gen;
    g_pscrub.want = true;
    WakeConditionVariable(&g_pscrub.wake);
    if (!g_pscrub.thread) g_pscrub.thread = thread_start(pscrub_thread, 0);
    ReleaseSRWLockExclusive(&g_pscrub.lock);
}

// The scrub picture's texture with w x h BGRA `px` in it; false if it couldn't be made
static bool pscrub_put(PlayerScrub *s, const u8 *px, i32 w, i32 h)
{
    if (!s->tex || s->tex_w != w || s->tex_h != h) {
        gpu_release(s->srv);
        gpu_release(s->tex);
        s->srv = 0;
        s->tex = 0;
        if (gpu_texture_bgra(w, h, &s->tex, &s->srv)) s->tex_w = w, s->tex_h = h;
    }
    if (!s->tex) return false;
    g_gpu.context->UpdateSubresource(s->tex, 0, 0, px, (UINT)w * 4, 0);
    return true;
}

// At rest: a player showing a lighter copy (`full` set), paused and still for PREST_S, shows the same frame from the
// full-resolution file at the size it's drawn, in place of the engine's, until it moves or plays. One that comes
// back after it moved is dropped.
static const f64 PREST_S = 0.15;

static void prest_update(Player *p)
{
    if (!p->full.s[0] || !p->eng) return;
    f64 now = ImGui::GetTime();
    bool still = p->loaded && p->frame_ready && p->paused && !p->scrubbing && !p->seeking &&
                 play_settled(p->eng);
    PlayerScrub *s = p->scrub;
    if (!still || fabs(p->pos - p->rest_pos) > 0.0005) {
        p->rest_pos = p->pos;
        p->rest_since = now;
        p->rest_asked = false;
        if (s && s->rest) s->rest = s->shown = false; // never a stale one
        if (s) s->rest_wait = false;
        return;
    }
    if (s && s->rest_wait) {
        AcquireSRWLockExclusive(&g_pscrub.lock);
        u8 *px = 0;
        i32 w = g_pscrub.w, h = g_pscrub.h;
        if (g_pscrub.px && g_pscrub.px_rest && g_pscrub.px_id == p->id && g_pscrub.px_gen == p->gen &&
            fabs(g_pscrub.px_at - s->rest_t) < 0.0005) {
            px = g_pscrub.px;
            g_pscrub.px = 0;
        }
        ReleaseSRWLockExclusive(&g_pscrub.lock);
        if (px) {
            s->rest_wait = false;
            if (pscrub_put(s, px, w, h)) {
                s->shown = s->rest = s->exact = true;
                s->pictures++;
                g_prest_ms_sum += (now - p->rest_since - PREST_S) * 1000;
                g_prest_n++;
                DEV_LOG("player %d: full-resolution frame %dx%d at rest", p->id, w, h);
                ui_wake();
            }
            free(px);
        }
        return;
    }
    if (p->rest_asked || (s && s->active)) return;
    if (now - p->rest_since < PREST_S) {
        ui_wake(1); // it comes to rest with nothing else happening
        return;
    }
    if (!s) s = p->scrub = (PlayerScrub *)calloc(1, sizeof *p->scrub);
    if (!s) return;
    p->rest_asked = true;
    s->rest_wait = true;
    s->rest_t = p->pos;
    ScrubAsk a = {};
    a.file = p->full;
    a.at = p->pos;
    a.max_w = p->view_w > 0 ? ImMin(p->view_w, 3840) : 1920;
    a.max_h = p->view_h > 0 ? ImMin(p->view_h, 2160) : 1080;
    a.hw = 1;
    AcquireSRWLockExclusive(&g_pscrub.lock);
    g_pscrub.ask = a;
    g_pscrub.rest = true;
    g_pscrub.id = p->id;
    g_pscrub.gen = p->gen;
    g_pscrub.want = true;
    WakeConditionVariable(&g_pscrub.wake);
    if (!g_pscrub.thread) g_pscrub.thread = thread_start(pscrub_thread, 0);
    ReleaseSRWLockExclusive(&g_pscrub.lock);
}

// Each frame: shows a picture that's back, and once let go, hands back to the engine when its frame is in.
static void pscrub_update(Player *p, bool engine_frame)
{
    PlayerScrub *s = p->scrub;
    if (!s || !s->active) return;
    AcquireSRWLockExclusive(&g_pscrub.lock);
    u8 *px = 0;
    i32 w = g_pscrub.w, h = g_pscrub.h;
    bool exact = g_pscrub.px_exact;
    if (g_pscrub.px && !g_pscrub.px_rest && g_pscrub.px_id == p->id && g_pscrub.px_gen == p->gen) {
        px = g_pscrub.px;
        g_pscrub.px = 0;
    }
    ReleaseSRWLockExclusive(&g_pscrub.lock);
    if (px) {
        if (pscrub_put(s, px, w, h)) {
            s->shown = true;
            s->exact = exact;
            s->pictures++;
        }
        free(px);
    }
    f64 now = ImGui::GetTime();
    if (!p->scrubbing && !s->settling) {
        s->settling = true;
        s->settle_since = now;
    }
    if (s->settling) {
        bool seeking = p->seeking;
        bool waited = !s->exact && now - s->settle_since > PSCRUB_SETTLE; // an exact one stays till the engine's
        if ((!seeking && engine_frame) || waited) s->active = s->shown = false;
    }
}

static void pscrub_free(Player *p)
{
    PlayerScrub *s = p->scrub;
    if (!s) return;
    gpu_release(s->srv);
    gpu_release(s->tex);
    free(s);
    p->scrub = 0;
}

// The seek bar's hover picture: a small frame of the moment under the mouse, from the same scrub worker. The newest
// one in stays on show while the next is on its way. One player's at a time.
static const i32 PHOVER_W = 384, PHOVER_H = 216;
static struct {
    PlayerScrub pic;    // its texture
    u8          id;     // the player it's from
    u32         gen;
    bool        shown;  // it holds a picture of that player's file
    f64         at;     // the time it shows
    f64         asked;  // the time last asked for, -1 for none
} g_phover = {{}, 0, 0, false, 0, -1};

// The hover picture for time `t` of `p`'s file: asks for it unless it was just asked for, and returns the newest one
// in (with the time it shows in *at), or 0 with none yet.
static ID3D11ShaderResourceView *player_hover_picture(Player *p, f64 t, f64 *at)
{
    if (g_phover.id != p->id || g_phover.gen != p->gen) {
        g_phover.id = p->id;
        g_phover.gen = p->gen;
        g_phover.shown = false;
        g_phover.asked = -1;
    }
    AcquireSRWLockExclusive(&g_pscrub.lock);
    u8 *px = 0;
    i32 w = g_pscrub.hover_w, h = g_pscrub.hover_h;
    f64 px_at = g_pscrub.hover_px_at;
    if (g_pscrub.hover_px && g_pscrub.hover_px_id == p->id && g_pscrub.hover_px_gen == p->gen) {
        px = g_pscrub.hover_px;
        g_pscrub.hover_px = 0;
    }
    if (fabs(t - g_phover.asked) > PSCRUB_NEAR / 2) {
        ScrubAsk a = {};
        a.file = p->path;
        a.at = t;
        a.near_s = PSCRUB_NEAR;
        a.max_w = PHOVER_W;
        a.max_h = PHOVER_H;
        a.hw = 1;
        a.pool = !scrub_copies_shown();
        g_pscrub.hover_ask = a;
        g_pscrub.hover_id = p->id;
        g_pscrub.hover_gen = p->gen;
        g_pscrub.hover_want = true;
        g_phover.asked = t;
        WakeConditionVariable(&g_pscrub.wake);
        if (!g_pscrub.thread) g_pscrub.thread = thread_start(pscrub_thread, 0);
    }
    ReleaseSRWLockExclusive(&g_pscrub.lock);
    if (px) {
        if (pscrub_put(&g_phover.pic, px, w, h)) {
            g_phover.shown = true;
            g_phover.at = px_at;
        }
        free(px);
    }
    *at = g_phover.at;
    return g_phover.shown ? g_phover.pic.srv : 0;
}

// The hover picture's texture goes with the player it's from
static void player_hover_free(Player *p)
{
    if (g_phover.id != p->id) return;
    gpu_release(g_phover.pic.srv);
    gpu_release(g_phover.pic.tex);
    g_phover.pic = {};
    g_phover.shown = false;
    g_phover.asked = -1;
}

// The picture on show: the scrub's, a held step back, or the engine's; 0 with none yet.
static ID3D11ShaderResourceView *player_picture(const Player &p)
{
    if (p.scrub && p.scrub->shown && p.scrub->srv) return p.scrub->srv;
    if (step_shown(p) && p.step->srv) return p.step->srv;
    return p.srv && p.frame_ready ? p.srv : 0;
}

// The file at `path` as a play list on its own time: its video (with `video`), and `audio` lanes, one for each of
// its audio streams at gain[i], or for an Advanced sequence (items != 0) each track's items on its lane (the picture's
// on track 0, audio stream i's on track 1 + i). The file's directory and name go in the list.
static void player_list_file(PlayList *l, const Path &path, f64 duration, bool video, i32 audio, const f32 *gain,
                             const EditItem *items = 0, i32 item_n = 0)
{
    play_list_free(l);
    Path dir = path;
    wchar_t *slash = wcsrchr(dir.s, L'\\');
    char name[MAX_PATH * 3];
    wide_to_utf8(slash ? slash + 1 : path.s, name, sizeof name);
    if (slash) *slash = 0;
    i32 d = play_list_dir(l, dir);
    i64 end = duration > 0 ? (i64)llround(duration * 1e6) : 24ll * 3600 * 1000000;
    // Track `track`'s items as clips: where several overlap, the one that started last plays (as item_at says)
    auto track_clips = [&](i32 track, bool v) {
        f64 b[2 * EDIT_MAX_ITEMS];
        i32 nb = 0;
        for (i32 i = 0; i < item_n; i++)
            if (items[i].track == track)
                b[nb++] = items[i].start, b[nb++] = items[i].start + (items[i].to - items[i].from);
        qsort(b, nb, sizeof(f64), [](const void *x, const void *y) -> int {
            f64 a = *(const f64 *)x, c = *(const f64 *)y;
            return a < c ? -1 : a > c;
        });
        i32 last = -1;
        for (i32 k = 0; k + 1 < nb; k++) {
            f64 a = b[k], z = b[k + 1];
            if (z - a < 1e-6) continue;
            i32 w = -1;
            f64 mid = (a + z) / 2;
            for (i32 i = 0; i < item_n; i++) {
                const EditItem &it = items[i];
                if (it.track == track && mid >= it.start && mid < it.start + (it.to - it.from) &&
                    (w < 0 || it.start > items[w].start))
                    w = i;
            }
            if (w < 0) continue;
            PlayClip *arr = v ? l->vclips : l->aclips;
            i32 n = v ? l->vn : l->an;
            if (w == last && n && arr[n - 1].end_us == (i64)llround(a * 1e6)) { // the same item goes on
                arr[n - 1].end_us = (i64)llround(z * 1e6);
                continue;
            }
            f64 from = items[w].from + (a - items[w].start);
            if (v) play_list_video(l, d, name, (i64)llround(a * 1e6), (i64)llround(z * 1e6), from);
            else play_list_audio(l, d, name, (i64)llround(a * 1e6), (i64)llround(z * 1e6), from);
            last = w;
        }
    };
    l->gaps = items != 0;
    if (video) {
        if (items) track_clips(0, true);
        else play_list_video(l, d, name, 0, end);
    }
    for (i32 a = 0; a < audio; a++) {
        if (play_list_lane(l, gain[a]) < 0) break;
        l->lanes[l->lane_n - 1].stream = a;
        if (items) track_clips(1 + a, false);
        else play_list_audio(l, d, name, 0, end);
    }
}

// The file read for what's in it and its play list (the video, and each audio track a lane) made into an engine,
// on a thread of its own, since that takes a while (a decode device of its own). If the player lets it go first, the
// thread frees it.
struct PlayerProbe {
    Path          path;
    bool          sound;
    f32           gain[MEDIA_MAX_TRACKS];
    f64           rate;
    bool          ok;
    char          err[256];
    f64           duration;
    i32           w, h;   // the video's; 0 with none
    i32           audio;  // audio streams
    Play         *eng;
    volatile LONG state;  // 0 working, 1 done, 2 let go
};

static DWORD WINAPI player_probe_thread(void *arg)
{
    PlayerProbe *r = (PlayerProbe *)arg;
    MediaProbe *m = (MediaProbe *)calloc(1, sizeof *m);
    if (m && media_probe(r->path, m, r->err, sizeof r->err)) {
        r->ok = true;
        r->duration = m->duration > 0 ? m->duration : 0;
        for (i32 i = 0; i < m->stream_count; i++) {
            const MediaStreamInfo &st = m->streams[i];
            if (st.type == 'v' && !st.cover && !r->w) r->w = st.width, r->h = st.height;
            if (st.type == 'a' && r->audio < MEDIA_MAX_TRACKS) r->audio++;
        }
    } else if (!m) str_set(r->err, "out of memory");
    free(m);
    if (r->ok) {
        PlayList l = {};
        player_list_file(&l, r->path, r->duration, r->w > 0, r->sound ? r->audio : 0, r->gain);
        r->eng = play_create(l, g_gpu.device);
        play_list_free(&l);
        if (r->eng && r->rate != 1) play_set_rate(r->eng, r->rate);
        if (!r->eng) r->ok = false, str_set(r->err, "the player couldn't start");
    }
    if (InterlockedCompareExchange(&r->state, 1, 0) == 2) {
        play_free(r->eng);
        free(r);
        return 0;
    }
    lib_wake_post();
    return 0;
}

static void player_probe_let_go(Player *p)
{
    PlayerProbe *r = p->probe;
    p->probe = 0;
    if (r && InterlockedCompareExchange(&r->state, 2, 0) == 1) {
        play_free_later(r->eng);
        free(r);
    }
}

static void player_close(Player *p)
{
    step_free(p);
    pscrub_free(p);
    player_hover_free(p);
    player_probe_let_go(p);
    if (!p->open) return;
    play_free_later(p->eng);
    g_app.ui.animating &= ~(1u << p->id);
    u8 id = p->id;
    u32 gen = p->gen;
    *p = {};
    p->id = id;
    p->gen = gen + 1;
}

// Opens `path` and starts at `start` seconds; plays at once if `autoplay`. `sound`: its audio tracks are played (the
// first at full volume, the rest silent until player_gain says otherwise). False with p->error when it can't start.
static bool player_open(Player *p, const Path &path, f64 start, bool autoplay, bool sound = true)
{
    player_close(p);
    p->gen++;
    p->open = true;
    p->path = path;
    p->start_at = start;
    p->autoplay = autoplay;
    p->paused = true;
    p->sound = sound;
    p->gain[0] = 1;
    PlayerProbe *r = (PlayerProbe *)calloc(1, sizeof *r);
    if (!r) {
        str_set(p->error, "Couldn't start the video player.");
        return false;
    }
    r->path = path;
    r->sound = sound;
    memcpy(r->gain, p->gain, sizeof r->gain);
    r->rate = p->rate > 0 ? p->rate : 1;
    HANDLE th = CreateThread(0, 0, player_probe_thread, r, 0, 0);
    if (!th) {
        free(r);
        str_set(p->error, "Couldn't start the video player.");
        return false;
    }
    CloseHandle(th);
    p->probe = r;
    char p8[MAX_PATH * 3];
    wide_to_utf8(path.s, p8, sizeof p8);
    log_line("player %d: open %s at %.2f s", p->id, p8, start);
    ui_wake();
    return true;
}

static void player_play(Player *p);

// The file read and its engine made: parked where it starts. Gains and the speed set meanwhile are handed on.
static void player_start(Player *p)
{
    PlayerProbe *r = p->probe;
    p->probe = 0;
    if (!r->ok) {
        snprintf(p->error, sizeof p->error, "This file couldn't be played (%s).", r->err);
        log_line("player %d: can't play: %s", p->id, r->err);
        free(r);
        return;
    }
    p->duration = r->duration;
    p->width = (u32)r->w, p->height = (u32)r->h;
    p->audio_count = r->audio;
    p->eng = r->eng;
    free(r);
    play_show(p->eng);
    for (i32 a = 0; a < p->audio_count; a++) play_lane_gain(p->eng, a, p->gain[a]);
    play_set_rate(p->eng, p->rate > 0 ? p->rate : 1);
    p->loaded = true;
    f64 t = p->start_at > 0 ? p->start_at : 0;
    p->start_at = 0;
    p->pos = t;
    play_seek(p->eng, (i64)llround(t * 1e6));
    p->seeking = true;
    log_line("player %d: %ux%u, %.2f s, %d audio streams", p->id, p->width, p->height, p->duration, p->audio_count);
    if (p->autoplay) player_play(p);
}

// ---------------------------------------------------------------------------------------------------------------
// The playback volume: one for the Timeline, the Library's player and the editor (Config.play_volume and
// play_muted), so a change in one place is heard in the others at once. Listening only: never what's recorded or
// saved. Saved once a drag ends, a click, or the wheel has rested half a second (play_volume_flush).

static f32 play_volume() { return g_app.config.play_muted ? 0 : g_app.config.play_volume; }

static i64 g_play_volume_wheel_us; // when the wheel last moved it, 0 once that is saved

static void play_volume_flush(bool now)
{
    if (!g_play_volume_wheel_us || (!now && now_us() - g_play_volume_wheel_us < 500000)) return;
    g_play_volume_wheel_us = 0;
    config_save(g_app.config, g_app.paths);
}

static void play_mute_toggle()
{
    g_app.config.play_muted = !g_app.config.play_muted;
    log_line("playback: sound %s", g_app.config.play_muted ? "muted" : "on");
    config_save(g_app.config, g_app.paths);
}

// The speaker (mutes; muted, or at 0, it shows as silent) and the slider (dimmed while muted; the wheel over it
// moves it 5% a notch), at the cursor, `h` high, the slider `w` wide. `id` makes the two unique. True when the
// volume or mute changed this frame.
static bool play_volume_control(const char *id, f32 w, f32 h)
{
    Config &cfg = g_app.config;
    ImVec2 at = ImGui::GetCursorScreenPos();
    char bid[48], sid[48];
    snprintf(bid, sizeof bid, "##%smute", id);
    snprintf(sid, sizeof sid, "##%svolume", id);
    bool changed = false;
    kit_next_tip(cfg.play_muted ? "Unmute" : "Mute", "M");
    if (kit_icon_button(cfg.play_muted || cfg.play_volume <= 0 ? ICON_MUTE : ICON_VOLUME, bid, KIT_GHOST)) {
        play_mute_toggle();
        changed = true;
    }
    uit_target("Sound", ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    ImGui::SetCursorScreenPos(ImVec2(at.x + h, at.y));
    bool moved = kit_slider(sid, &cfg.play_volume, 0, 1, w, h, -1e9f, true, cfg.play_muted ? COL_FAINT : COL_ACCENT);
    uit_target("Volume", ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    f32 wheel = ImGui::IsItemHovered() ? ImGui::GetIO().MouseWheel : 0;
    if (wheel != 0) {
        f32 v = cfg.play_volume + wheel * 0.05f;
        cfg.play_volume = v < 0 ? 0 : v > 1 ? 1 : v;
        cfg.play_muted = false;
        g_play_volume_wheel_us = now_us(); // saved once the wheel rests
        changed = true;
    } else if (moved) {
        cfg.play_muted = false;
        changed = true;
        if (!ImGui::IsItemActive()) config_save(cfg, g_app.paths);
    } else if (ImGui::IsItemDeactivated()) {
        config_save(cfg, g_app.paths); // a drag is saved when it ends
    }
    return changed;
}

// Audio track `track`'s volume: 1 as recorded, louder above it
static void player_gain(Player *p, i32 track, f32 v)
{
    if (track < 0 || track >= MEDIA_MAX_TRACKS) return;
    p->gain[track] = v;
    if (p->eng) play_lane_gain(p->eng, track, v);
}

static void player_seek(Player *p, f64 t)
{
    if (!p->open) return;
    if (p->step) p->step->shown = -1;
    f64 end = p->duration > 0 ? p->duration : t;
    if (t > end) t = end;
    if (t < 0) t = 0;
    p->pos = t;
    p->ended = false;
    if (p->scrubbing && p->loaded) {
        pscrub_want(p, t, false);
        if (p->paused) return; // the engine moves once it's let go
    }
    // Let go: the scrub worker's exact frame shows until the engine's picture from there is in
    if (p->loaded && p->paused && p->scrub && p->scrub->active) pscrub_want(p, t, true);
    if (!p->eng) {
        p->start_at = t;
        return;
    }
    play_seek(p->eng, (i64)llround(t * 1e6));
    p->seeking = true;
    ui_wake(6);
}

static void player_play(Player *p)
{
    p->autoplay = true;
    if (!p->eng) return;
    if (p->step) { // the engine goes on from the frame on show; the frames held are let go
        if (p->step->shown >= 0) player_seek(p, p->pos);
        step_let_go(p->step);
        step_drop(p->step);
    }
    // The editor plays its trimmed range: from outside it, start again at its start.
    bool outside = p->stop_at > 0 && (p->pos >= p->stop_at - 0.02 || p->pos < p->loop_from - 0.02);
    if (p->seq) { // the sequence starts again where the editor puts it
    } else if (outside) player_seek(p, p->loop_from);
    else if (p->ended || (p->duration > 0 && p->pos >= p->duration - 0.02)) player_seek(p, p->loop_from);
    play_run(p->eng, true);
    p->paused = false;
    ui_wake();
}

static void player_pause(Player *p)
{
    p->autoplay = false;
    if (!p->eng) return;
    play_run(p->eng, false);
    p->paused = true;
    ui_wake();
}

// Pauses and steps one frame (dir 1 forward, -1 back). Forward is a move to the next frame, which the engine has
// decoded already where it stands. Back is from the frames held (step_back), or while there are none, a seek: the
// engine decodes from the keyframe before it (one every 2 s in Rekodr's footage) up to the frame, so it takes
// longer the further the frame is past its keyframe.
static void player_step(Player *p, i32 dir, f64 fps)
{
    player_pause(p);
    StepCache *s = p->step;
    if (dir < 0 && s) {
        if (step_back(p)) return;
        // The oldest frame held is on show, or a fetch for where it stands is on its way: wait for it
        if (s->shown >= 0 || (s->fill && fabs(s->fill->at - p->pos) < 0.001)) {
            if (s->shown >= 0) step_fetch(p, p->pos);
            if (s->back < 4) s->back++;
            return;
        }
    }
    if (dir > 0 && s && s->shown >= 0 && p->eng) {
        // On through the frames held, then back to the engine's picture where it is
        i32 i = s->shown + 1;
        i32 n = step_n(*s);
        f64 dt = step_dt(*s), next = i < n ? step_t(*s, i) : step_t(*s, s->shown) + dt;
        f64 e = play_pos(p->eng) / 1e6;
        if (i < n && next < e - 0.5 * dt) {
            step_show(p, i);
            // Near the last frame held, the engine goes out of sight to the frame after it, to be there in time
            f64 after = step_t(*s, n - 1) + dt;
            if (n - i <= STEP_AHEAD && fabs(after - e) >= 0.5 * dt && !p->seeking) {
                p->seeking = true;
                s->ahead = after;
                play_seek(p->eng, (i64)llround(after * 1e6));
            }
        } else if (p->seeking && fabs(next - s->ahead) < 0.5 * dt) {
            // the engine isn't there yet: the step waits on the last frame held
        } else if (fabs(next - e) < 0.5 * dt) {
            s->shown = -1;
            p->pos = e;
            ui_wake();
        } else player_seek(p, next);
        return;
    }
    // From the frame on show, so a frame rate that isn't quite the file's doesn't land on the same frame again
    i64 shown = p->eng && !p->seeking ? play_shown_t(p->eng) : 0;
    player_seek(p, (shown > 0 ? shown / 1e6 : p->pos) + dir / (fps > 1 ? fps : 60));
}

// Play or Pause; a Play gives the knob its glow (play_pulse)
static void player_toggle(Player *p)
{
    if (p->paused) p->pulse_us = now_us(), player_play(p);
    else player_pause(p);
}

// Playback speed (1 = normal)
static void player_set_rate(Player *p, f32 rate)
{
    p->rate = rate;
    if (p->eng) play_set_rate(p->eng, rate > 0 ? rate : 1);
}

// An Advanced edit's `items` played as its sequence from here on (p->seq_pos is where on it, p->pos the picture's
// time in the file); with none, the file again. Called again whenever the items change.
static void player_sequence(Player *p, const EditItem *items, i32 item_n)
{
    if (!p->eng || (!items && !p->seq)) return;
    PlayList l = {};
    player_list_file(&l, p->path, p->duration, p->width > 0, p->sound ? p->audio_count : 0, p->gain, items, item_n);
    if (!items) l.gaps = false;
    if (play_relist(p->eng, l)) p->seq = items != 0;
    play_list_free(&l);
    p->seeking = true;
}

// Plays `path`, a file with the same timing and tracks as the one playing (a clip's preview copy), from where it is,
// on the same engine. A sequence is listed again on it by the editor's next adv_update.
static void player_switch(Player *p, const Path &path)
{
    if (!p->eng) return;
    PlayList l = {};
    player_list_file(&l, path, p->duration, p->width > 0, p->sound ? p->audio_count : 0, p->gain);
    bool ok = play_relist(p->eng, l);
    play_list_free(&l);
    if (!ok) return;
    step_free(p); // frames of the other file
    p->path = path;
    p->seq = false;
    p->seeking = true;
    char p8[MAX_PATH * 3];
    wide_to_utf8(path.s, p8, sizeof p8);
    log_line("player %d: on %s", p->id, p8);
}

// To sequence time u (seconds)
static void player_seq_seek(Player *p, f64 u)
{
    if (!p->eng) return;
    p->seq_pos = u < 0 ? 0 : u;
    p->ended = false;
    play_seek(p->eng, (i64)llround(p->seq_pos * 1e6));
    p->seeking = true;
    ui_wake(6);
}

// Every frame the player is on screen: the file read, the clock, the picture, the editor's range.
static void player_update(Player *p)
{
    FRAME_PART("player_update");
    Ui &ui = g_app.ui;
    bool want = false;
    if (p->open && p->probe && p->probe->state == 1) player_start(p);
    if (p->open && p->eng) {
        bool ended = false;
        i64 t = play_pos(p->eng, &ended);
        f64 pos = t / 1e6;
        if (p->seq) { // the picture's time where there's a picture; held over a gap
            p->seq_pos = pos;
            play_source(p->eng, t, &p->pos);
        } else if (!p->scrubbing && !step_shown(*p)) p->pos = pos;
        if (p->duration > 0 && p->pos > p->duration) p->pos = p->duration;
        p->ended = ended;
        if (ended && !p->paused) player_pause(p); // stopped at the end, so Play shows
        if (!p->seq && p->stop_at > 0 && !p->paused && p->pos >= p->stop_at) {
            player_pause(p);
            player_seek(p, p->stop_at);
        }
        i32 w = 0, h = 0;
        i64 due = 0;
        ID3D11ShaderResourceView *pic = play_picture(p->eng, &w, &h, &due, true);
        bool settled = play_settled(p->eng);
        p->seeking = !settled;
        if (pic) {
            p->srv = pic;
            p->frame_ready = true;
            if (w && h && !p->width) p->width = (u32)w, p->height = (u32)h;
        }
        p->frames = play_frames(p->eng);
        pscrub_update(p, settled && pic);
        prest_update(p);
        bool waits = step_update(p) || (p->scrub && p->scrub->active);
        bool busy = p->seeking || !p->frame_ready || waits;
        // Playing, the window draws when the next picture is due (ui.frame_due) instead of every vsync
        want = !p->error[0] && (busy || (!p->paused && !due));
        if (!p->error[0] && !p->paused && due && (!ui.frame_due || due < ui.frame_due)) ui.frame_due = due;
    } else if (p->open && p->probe) {
        want = true; // Loading...
    }
    u32 bit = 1u << p->id;
    if (want) ui.animating |= bit;
    else if (ui.animating & bit) {
        ui.animating &= ~bit;
        ui_wake(2);
    }
}

// The largest rectangle of the video's shape that fits in `size`, centred.
static void player_fit(const Player &p, ImVec2 pos, ImVec2 size, ImVec2 *out_min, ImVec2 *out_max)
{
    f32 aspect = p.width && p.height ? (f32)p.width / (f32)p.height : 16.f / 9.f;
    f32 w = size.x, h = size.x / aspect;
    if (h > size.y) { h = size.y; w = h * aspect; }
    *out_min = ImVec2(pos.x + (size.x - w) * 0.5f, pos.y + (size.y - h) * 0.5f);
    *out_max = ImVec2(out_min->x + w, out_min->y + h);
}

// Draws the video (or black, or the error) into the given rectangle; uv0/uv1 crop it (the editor's zoom).
static void player_draw(const Player &p, ImVec2 a, ImVec2 b, ImVec2 uv0 = ImVec2(0, 0), ImVec2 uv1 = ImVec2(1, 1))
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, b, IM_COL32(0, 0, 0, 255));
    if (ID3D11ShaderResourceView *pic = player_picture(p)) {
        dl->AddImage((ImTextureID)(intptr_t)pic, a, b, uv0, uv1);
        bool scrub = p.scrub && p.scrub->shown && pic == p.scrub->srv;
        g_uit_seen.picture = scrub ? (1ull << 32) + p.scrub->pictures : p.frames;
        g_uit_seen.settled = scrub ? p.scrub->exact && !p.scrubbing : !p.seeking && !(p.scrub && p.scrub->active);
    }
    if (uv1.x > uv0.x && uv1.y > uv0.y) { // the size the whole picture is drawn at
        p.view_w = (i32)((b.x - a.x) / (uv1.x - uv0.x));
        p.view_h = (i32)((b.y - a.y) / (uv1.y - uv0.y));
    }
    if (p.step && uv1.x > uv0.x && uv1.y > uv0.y) { // for its frames
        p.step->view_w = (i32)((b.x - a.x) / (uv1.x - uv0.x));
        p.step->view_h = (i32)((b.y - a.y) / (uv1.y - uv0.y));
    }
    const char *msg = p.error[0] ? p.error : !p.loaded && p.open ? "Loading..." : 0;
    if (msg) {
        ImVec2 ts = ImGui::CalcTextSize(msg);
        dl->AddText(ImVec2((a.x + b.x - ts.x) * 0.5f, (a.y + b.y - ts.y) * 0.5f), ImGui::GetColorU32(rgb(COL_DIM)), msg);
    }
}

// The frame on show, whole and at its own size, onto the clipboard as a picture. False if there's none yet or the
// clipboard is busy.
static bool player_copy_frame(const Player &p)
{
    // A frame held for stepping back is on show in place of the engine's
    ID3D11Resource *src = 0;
    bool held = step_shown(p) && p.step->tex;
    if (held) src = p.step->tex, src->AddRef();
    else if (p.frame_ready && p.srv) p.srv->GetResource(&src);
    if (!src) return false;
    ID3D11Texture2D *tex = 0;
    src->QueryInterface(IID_PPV_ARGS(&tex));
    src->Release();
    if (!tex) return false;
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ID3D11Texture2D *st = 0;
    if (FAILED(g_gpu.device->CreateTexture2D(&d, 0, &st))) {
        tex->Release();
        return false;
    }
    if (!held) play_render_begin(); // the engine's picture is held from its decoder meanwhile
    g_gpu.context->CopyResource(st, tex);
    if (!held) play_render_end();
    tex->Release();
    HGLOBAL mem = 0;
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_gpu.context->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        u32 w = d.Width, h = d.Height, row = w * 4;
        mem = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + (size_t)row * h);
        u8 *out = mem ? (u8 *)GlobalLock(mem) : 0;
        if (mem && !out) {
            GlobalFree(mem);
            mem = 0;
        }
        if (out) {
            BITMAPINFOHEADER bh = {};
            bh.biSize = sizeof bh;
            bh.biWidth = (LONG)w;
            bh.biHeight = (LONG)h; // bottom-up rows
            bh.biPlanes = 1;
            bh.biBitCount = 32;
            bh.biCompression = BI_RGB;
            bh.biSizeImage = row * h;
            memcpy(out, &bh, sizeof bh);
            u8 *px = out + sizeof bh;
            for (u32 y = 0; y < h; y++) { // BGRA, as the texture holds it, made opaque
                u8 *dst = px + (size_t)(h - 1 - y) * row;
                memcpy(dst, (const u8 *)m.pData + (size_t)y * m.RowPitch, row);
                for (u32 x = 0; x < w; x++) dst[x * 4 + 3] = 255;
            }
            GlobalUnlock(mem);
        }
        g_gpu.context->Unmap(st, 0);
    }
    st->Release();
    if (!mem) return false;
    if (!OpenClipboard(g_app.ui.hwnd)) {
        GlobalFree(mem);
        return false;
    }
    EmptyClipboard();
    bool ok = SetClipboardData(CF_DIB, mem) != 0;
    CloseClipboard();
    if (!ok) GlobalFree(mem);
    return ok;
}

// "1:05", "1:02:03"; with tenths, "1:05.3".
static void fmt_time(f64 s, char *out, i32 cap, bool tenths = false)
{
    if (!(s > 0)) s = 0;
    i64 t = tenths ? (i64)(s * 10) : (i64)s;
    i64 secs = tenths ? t / 10 : t;
    i32 h = (i32)(secs / 3600), m = (i32)(secs / 60 % 60), sec = (i32)(secs % 60);
    if (h) snprintf(out, cap, "%d:%02d:%02d", h, m, sec);
    else snprintf(out, cap, "%d:%02d", m, sec);
    if (tenths) {
        size_t n = strlen(out);
        snprintf(out + n, cap - n, ".%d", (i32)(t % 10));
    }
}

// Play's acknowledgement: one short glow in the accent around the playhead after Space or Play started playing
// at `since_us` (now_us), so a press shows even before the picture moves. How far through it is, 0 to 1, or -1 when
// it's over; it asks for the frames it needs while it shows, and none after.
static const i64 PLAY_PULSE_US = 350000;
static f32 play_pulse(i64 since_us)
{
    i64 us = since_us ? now_us() - since_us : PLAY_PULSE_US;
    if (us < 0 || us >= PLAY_PULSE_US) return -1;
    ui_wake(2);
    return (f32)us / PLAY_PULSE_US;
}

// The glow at `t` (play_pulse): layers around the rect a..z (corner `round`), reaching out further as it fades,
// eased out. Drawn under what it's around.
static void play_pulse_draw(ImDrawList *dl, ImVec2 a, ImVec2 z, f32 round, f32 t)
{
    if (t < 0) return;
    f32 fade = (1 - t) * (1 - t), reach = kit_px(3 + 6 * (1 - (1 - t) * (1 - t) * (1 - t)));
    for (i32 i = 4; i >= 1; i--) {
        f32 g = reach * i / 4;
        dl->AddRectFilled(ImVec2(a.x - g, a.y - g), ImVec2(z.x + g, z.y + g), col32(COL_ACCENT, 0.22f * fade), round + g);
    }
}

// A seek bar: a thin track, the played part in the accent, a knob at the playhead; track and knob grow under the
// mouse. Dragging scrubs (approximate seeks while held, exact when let go). `inset`: how far in from the ends the
// line runs (default: room for the knob). `hover_t`, if given: the time under the mouse while it's over the bar and
// not held, else -1. Returns true while held.
static bool scrub_bar(const char *id, Player *p, f32 width, f32 height, f32 inset = -1, f64 *hover_t = 0)
{
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(id, ImVec2(width, height));
    bool held = ImGui::IsItemActive();
    bool hot = held || ImGui::IsItemHovered();
    f32 pad = inset >= 0 ? inset : kit_px(7); // how far in the line starts; by default the knob stays inside the item
    f32 x0 = a.x + pad, x1 = a.x + width - pad, len = x1 - x0 > 1 ? x1 - x0 : 1;
    f64 dur = p->duration;
    if (hover_t) {
        f32 x = ImGui::GetIO().MousePos.x - x0;
        *hover_t = !held && ImGui::IsItemHovered() && dur > 0 ? (x < 0 ? 0 : x > len ? len : x) / len * dur : -1;
    }
    if (held && dur > 0) {
        f32 x = ImGui::GetIO().MousePos.x - x0;
        f64 t = (x < 0 ? 0 : x > len ? len : x) / len * dur;
        p->scrubbing = true;
        if (t < p->pos - 0.03 || t > p->pos + 0.03) player_seek(p, t);
    } else if (p->scrubbing) {
        p->scrubbing = false;
        player_seek(p, p->pos); // the exact frame where it was let go
    }
    // The knob as drawn eases to the playhead after a jump (a click, a key), as the Timeline's does, about 75 ms to
    // 95%. It follows a drag and playing 1:1, and shows where it is when the bar wasn't drawn last frame or another
    // file was opened.
    i32 fc = ImGui::GetFrameCount();
    bool dragged = held && ImGui::IsMouseDragging(ImGuiMouseButton_Left, kit_px(3));
    if (dragged || !p->paused || p->shown_frame != fc - 1 || p->shown_gen != p->gen || !(dur > 0)) {
        p->shown_pos = p->pos;
    } else {
        f32 dt = ImGui::GetIO().DeltaTime;
        if (dt > 1 / 50.f) dt = 1 / 50.f; // the first frame after a quiet wait eases from where it was
        f64 d = p->pos - p->shown_pos, k = 1 - exp(-(f64)dt / 0.025);
        if (fabs(d) / dur * len < 0.5) p->shown_pos = p->pos;
        else {
            p->shown_pos += d * k;
            ui_wake(2);
        }
    }
    p->shown_frame = fc;
    p->shown_gen = p->gen;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 cy = floorf(a.y + height * 0.5f), th = kit_px(hot ? 6.f : 4.f);
    f32 frac = dur > 0 ? (f32)(p->shown_pos / dur) : 0;
    if (frac > 1) frac = 1;
    f32 kx = x0 + len * frac;
    dl->AddRectFilled(ImVec2(x0, cy - th / 2), ImVec2(x1, cy + th / 2), col32(COL_HOVER), th);
    dl->AddRectFilled(ImVec2(x0, cy - th / 2), ImVec2(kx, cy + th / 2), col32(COL_ACCENT), th);
    f32 kr = kit_px(hot ? 7.f : 5.f);
    f32 pulse = play_pulse(p->pulse_us);
    play_pulse_draw(dl, ImVec2(kx - kr, cy - kr), ImVec2(kx + kr, cy + kr), kr, pulse);
    g_uit_seen.pulse = pulse, g_uit_seen.pulse_at = ImVec2(kx, cy), g_uit_seen.pulse_r = kr;
    dl->AddCircleFilled(ImVec2(kx, cy), kr, col32(0xffffff));
    return held;
}
