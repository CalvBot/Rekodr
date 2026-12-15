// The video player the library and the editor share: one file through Media Foundation into a texture on the UI's
// D3D11 device, drawn as an ImGui image.
//
// Why the Media Engine (IMFMediaEngine in frame-server mode) and not a Source Reader: the engine does the audio
// output, the A/V clock and seeking itself, and still decodes on the GPU straight into a texture through the DXGI
// device manager. A Source Reader hands over decoded frames and samples, and we'd have to write the WASAPI
// renderer, the clock and the frame pacing. The engine's one limit is that it plays one audio track at a time and
// can't make it louder than recorded; the editor works round the first by playing each track on its own
// audio-only engine (see player_set_tracks), and the second is fine for a preview.
//
// Media Foundation calls PlayerNotify on its own threads; that only posts EV_LIBRARY events, and everything else
// happens on the main thread (player_on_media, player_update).

// EV_LIBRARY sub-kinds (`a`), shared with library.cpp.
enum LibEventKind : i64 {
    LIB_EV_SCANNED, // b: scan gen; the scan worker has published new items
    LIB_EV_RESULTS, // thumbnails or strips are ready to upload
    LIB_EV_MEDIA,   // b: (tag << 32) | MF_MEDIA_ENGINE_EVENT; text: "<param1> <param2>"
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

// An engine following another clock (a track's sound, Advanced's items): one under SYNC_CARRY from where the next
// item starts carries on with no seek; one SYNC_DRIFT off is moved back, but only SYNC_SETTLE s after it was last
// moved, since a seek in a long file takes a while and judging it again straight after only seeks it again.
static const f64 SYNC_CARRY = 0.08, SYNC_DRIFT = 0.15, SYNC_SETTLE = 1.0;

static bool sync_carries(f64 at, f64 want) { return fabs(at - want) < SYNC_CARRY; }

// At `at` where it should be at `want`, last moved at `moved` (ImGui time): settled, and too far off
static bool sync_drifted(f64 at, f64 want, f64 moved, f64 now)
{
    return now - moved > SYNC_SETTLE && fabs(at - want) > SYNC_DRIFT;
}

struct MediaFoundation {
    bool                        started, failed;
    IMFDXGIDeviceManager       *dxgi;
    UINT                        token;
    IMFMediaEngineClassFactory *factory;
};

static MediaFoundation g_mf;

// Media Foundation wants a COM object to call back. This is the one place with a base class, because COM's vtable
// needs it. Each engine has its own, freed when the engine lets go of it, so an engine shutting down on another
// thread (engine_free) still posts events with its own tag, which the main thread drops as stale.
struct PlayerNotify : IMFMediaEngineNotify {
    volatile LONG refs = 1;
    u32 tag = 0; // player id, engine slot and the player's gen, so stale events can be told apart

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override
    {
        if (riid == __uuidof(IMFMediaEngineNotify) || riid == __uuidof(IUnknown)) {
            *out = (IMFMediaEngineNotify *)this;
            return S_OK;
        }
        *out = 0;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        LONG n = InterlockedDecrement(&refs);
        if (!n) delete this;
        return (ULONG)n;
    }
    HRESULT STDMETHODCALLTYPE EventNotify(DWORD event, DWORD_PTR param1, DWORD param2) override
    {
        if (event == MF_MEDIA_ENGINE_EVENT_NOTIFYSTABLESTATE) { // the engine waits on this
            SetEvent((HANDLE)param1);
            return S_OK;
        }
        // Only what the main thread acts on: TIMEUPDATE and PROGRESS come many times a second.
        switch (event) {
        case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA:
        case MF_MEDIA_ENGINE_EVENT_ERROR:
        case MF_MEDIA_ENGINE_EVENT_ENDED:
        case MF_MEDIA_ENGINE_EVENT_SEEKED:
        case MF_MEDIA_ENGINE_EVENT_FIRSTFRAMEREADY:
        case MF_MEDIA_ENGINE_EVENT_PLAYING:
        case MF_MEDIA_ENGINE_EVENT_PAUSE: break;
        default: return S_OK;
        }
        Event e = {};
        e.kind = EV_LIBRARY;
        e.a = LIB_EV_MEDIA;
        e.b = ((i64)tag << 32) | (i64)event;
        snprintf(e.text, sizeof e.text, "%llu %u", (unsigned long long)param1, (u32)param2);
        event_post(e);
        return S_OK;
    }
};

static u32 player_tag(const Player &p, i32 slot) { return (p.id & 15) | ((u32)slot << 4) | ((p.gen & 0xffffff) << 8); }

static bool mf_init()
{
    if (g_mf.started) return !g_mf.failed;
    g_mf.started = true;
    g_mf.failed = true;
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) { log_line("player: MFStartup failed (0x%08x)", (u32)hr); return false; }
    // Media Foundation decodes on the UI's device from its own threads, so the device's context must lock.
    ID3D11Multithread *mt = 0;
    if (SUCCEEDED(g_gpu.context->QueryInterface(IID_PPV_ARGS(&mt)))) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }
    hr = MFCreateDXGIDeviceManager(&g_mf.token, &g_mf.dxgi);
    if (SUCCEEDED(hr)) hr = g_mf.dxgi->ResetDevice(g_gpu.device, g_mf.token);
    if (FAILED(hr)) { log_line("player: the DXGI device manager failed (0x%08x)", (u32)hr); return false; }
    hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, 0, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_mf.factory));
    if (FAILED(hr)) { log_line("player: no Media Engine (0x%08x)", (u32)hr); return false; }
    g_mf.failed = false;
    log_line("player: Media Foundation ready");
    return true;
}

static IMFMediaEngine *player_engine(Player *p, i32 slot, bool audio_only)
{
    PlayerNotify *n = new PlayerNotify;
    n->tag = player_tag(*p, slot);
    IMFAttributes *attr = 0;
    MFCreateAttributes(&attr, 3);
    attr->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, (IMFMediaEngineNotify *)n);
    if (!audio_only) {
        attr->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, g_mf.dxgi);
        attr->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    }
    IMFMediaEngine *e = 0;
    HRESULT hr = g_mf.factory->CreateInstance(audio_only ? MF_MEDIA_ENGINE_AUDIOONLY : 0, attr, &e);
    attr->Release();
    n->Release();
    if (FAILED(hr)) {
        log_line("player: couldn't create a media engine (0x%08x)", (u32)hr);
        return 0;
    }
    BSTR url = SysAllocString(p->path.s);
    e->SetPreload(MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC);
    hr = e->SetSource(url);
    SysFreeString(url);
    if (FAILED(hr)) log_line("player: SetSource failed (0x%08x)", (u32)hr);
    return e;
}

// Shutdown waits for a file still opening to give up, which can take seconds on a long recording, so it runs on a
// pool thread.
static DWORD WINAPI engine_free_work(void *arg)
{
    IMFMediaEngine *e = (IMFMediaEngine *)arg;
    CoInitializeEx(0, COINIT_MULTITHREADED);
    e->Shutdown();
    e->Release();
    CoUninitialize();
    return 0;
}

static void engine_free(IMFMediaEngine **e)
{
    if (!*e) return;
    if (!QueueUserWorkItem(engine_free_work, *e, WT_EXECUTEDEFAULT)) engine_free_work(*e);
    *e = 0;
}

static void player_clear_tracks(Player *p)
{
    for (i32 i = 0; i < p->track_engine_count; i++) engine_free(&p->track_engine[i]);
    p->track_engine_count = 0;
}

// Stepping back. The engine goes back only by an exact seek, which decodes from the keyframe before (one every 2 s
// in Rekodr's footage) and takes up to half a second. So once the library's player has stood paused a moment, an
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
        if (!gpu_texture_bgra(w, h, false, &s->tex, &s->srv)) return;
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
    bool still = p->paused && !p->seeking && !p->has_seek && !p->scrubbing && !p->engine->IsSeeking();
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
// shared with the Timeline) instead of from the engine seeking. A paused engine seeks once, exactly, when it's let
// go; the scrub's picture stays up until the engine's frame from there is in.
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
    i32                w, h;
} g_pscrub;

static DWORD WINAPI pscrub_thread(void *)
{
    static ScrubAsk a;
    for (;;) {
        AcquireSRWLockExclusive(&g_pscrub.lock);
        while (!g_pscrub.want) SleepConditionVariableSRW(&g_pscrub.wake, &g_pscrub.lock, INFINITE, 0);
        a = g_pscrub.ask;
        u8 id = g_pscrub.id;
        u32 gen = g_pscrub.gen;
        g_pscrub.want = false;
        ReleaseSRWLockExclusive(&g_pscrub.lock);

        ScrubAnswer ans;
        u8 *px = 0;
        f64 t0 = scrub_ms();
        if (!scrub_ask(&g_scrub, a, &ans, &px)) {
            DEV_LOG("player %d: no scrub picture at %.3f s: %s", id, a.at, ans.err);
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
    ScrubAsk a = {};
    a.file = p->path;
    a.at = t;
    a.near_s = exact ? 0 : PSCRUB_NEAR;
    a.max_w = PSCRUB_W;
    a.max_h = PSCRUB_H;
    a.hw = 1;
    a.pool = g_app.config.preview_master;
    AcquireSRWLockExclusive(&g_pscrub.lock);
    g_pscrub.ask = a;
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
    if (g_pscrub.px && g_pscrub.px_id == p->id && g_pscrub.px_gen == p->gen) {
        px = g_pscrub.px;
        g_pscrub.px = 0;
    }
    ReleaseSRWLockExclusive(&g_pscrub.lock);
    if (px) {
        if (!s->tex || s->tex_w != w || s->tex_h != h) {
            gpu_release(s->srv);
            gpu_release(s->tex);
            s->srv = 0;
            s->tex = 0;
            if (gpu_texture_bgra(w, h, false, &s->tex, &s->srv)) s->tex_w = w, s->tex_h = h;
        }
        if (s->tex) {
            g_gpu.context->UpdateSubresource(s->tex, 0, 0, px, (UINT)w * 4, 0);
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
        bool seeking = p->seeking || p->has_seek || p->engine->IsSeeking();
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

// The picture on show: the scrub's, a held step back, or the engine's; 0 with none yet.
static ID3D11ShaderResourceView *player_picture(const Player &p)
{
    if (p.scrub && p.scrub->shown && p.scrub->srv) return p.scrub->srv;
    if (step_shown(p) && p.step->srv) return p.step->srv;
    return p.srv && p.frame_ready ? p.srv : 0;
}

static void player_close(Player *p)
{
    step_free(p);
    pscrub_free(p);
    if (!p->open && !p->engine) return;
    player_clear_tracks(p);
    if (p->engine_ex) p->engine_ex->Release();
    engine_free(&p->engine);
    gpu_release(p->srv);
    gpu_release(p->tex);
    g_app.ui.animating &= ~(1u << p->id);
    u8 id = p->id;
    u32 gen = p->gen;
    *p = {};
    p->id = id;
    p->gen = gen + 1; // late events from this file are dropped
}

// Opens `path` and starts at `start` seconds; plays at once if `autoplay`. Returns false (with p->error) if Media
// Foundation isn't there.
static bool player_open(Player *p, const Path &path, f64 start, bool autoplay)
{
    player_close(p);
    p->gen++;
    p->open = true;
    p->path = path;
    p->start_at = start;
    p->autoplay = autoplay;
    p->paused = true;
    p->sound = 0;
    if (!mf_init()) {
        str_set(p->error, "Media Foundation isn't available, so this can't play here.");
        return false;
    }
    p->engine = player_engine(p, 0, false);
    if (!p->engine) {
        str_set(p->error, "Couldn't start the video player.");
        return false;
    }
    p->engine->QueryInterface(IID_PPV_ARGS(&p->engine_ex));
    char p8[MAX_PATH * 3];
    wide_to_utf8(path.s, p8, sizeof p8);
    log_line("player %d: open %s at %.2f s", p->id, p8, start);
    ui_wake();
    return true;
}

// Which of the engine's streams are audio, in order. The MP4s Rekodr writes have the video first.
static void player_find_audio(Player *p)
{
    p->audio_count = 0;
    if (!p->engine_ex) return;
    DWORD n = 0;
    p->engine_ex->GetNumberOfStreams(&n);
    bool typed = false;
    for (DWORD i = 0; i < n && p->audio_count < MEDIA_MAX_TRACKS; i++) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(p->engine_ex->GetStreamAttribute(i, MF_MT_MAJOR_TYPE, &v)) && v.vt == VT_CLSID && v.puuid) {
            typed = true;
            if (*v.puuid == MFMediaType_Audio) p->audio_stream[p->audio_count++] = (i32)i;
        }
        PropVariantClear(&v);
    }
    if (!typed)
        for (DWORD i = 1; i < n && p->audio_count < MEDIA_MAX_TRACKS; i++) p->audio_stream[p->audio_count++] = (i32)i;
}

// Plays only audio track `track` on `e` (0 = the first, which is the Mix in Rekodr's files).
static void engine_pick_audio(IMFMediaEngine *e, const Player &p, i32 track)
{
    IMFMediaEngineEx *ex = 0;
    if (FAILED(e->QueryInterface(IID_PPV_ARGS(&ex)))) return;
    for (i32 i = 0; i < p.audio_count; i++) ex->SetStreamSelection(p.audio_stream[i], i == track);
    ex->ApplyStreamSelections();
    ex->Release();
}

static void player_set_sound(Player *p, i32 track)
{
    if (track < 0 || track >= p->audio_count) track = 0;
    p->sound = track;
    if (p->engine && p->loaded && p->audio_count > 1) engine_pick_audio(p->engine, *p, track);
}

static void player_seek(Player *p, f64 t)
{
    if (!p->engine) return;
    if (p->step) p->step->shown = -1;
    f64 end = p->duration > 0 ? p->duration : t;
    if (t > end) t = end;
    if (t < 0) t = 0;
    p->pos = t;
    p->ended = false;
    p->clock_from = t;
    p->clock_moved = false;
    p->frame_pts = -1;
    if (p->scrubbing && p->loaded) {
        pscrub_want(p, t, false);
        if (p->paused) return; // the engine moves once it's let go
    }
    // Let go: the scrub worker's exact frame shows until the engine's seek (which can take a second) lands
    if (p->loaded && p->paused && p->scrub && p->scrub->active) pscrub_want(p, t, true);
    if (!p->loaded || p->engine->IsSeeking()) { // one at a time, the newest wins
        if (!p->loaded) p->start_at = t;
        else { p->has_seek = true; p->seek_to = t; }
        return;
    }
    p->has_seek = false;
    p->seeking = true;
    if (p->scrubbing && p->engine_ex) p->engine_ex->SetCurrentTimeEx(t, MF_MEDIA_ENGINE_SEEK_MODE_APPROXIMATE);
    else p->engine->SetCurrentTime(t);
    for (i32 i = 0; i < p->track_engine_count && !p->tracks_free; i++)
        if (p->track_engine[i]) {
            p->track_engine[i]->SetCurrentTime(t);
            p->track_synced[i] = ImGui::GetTime();
        }
    ui_wake(6);
}

// With tracks_free: track engine i to source time t, and playing or not.
static void player_track_seek(Player *p, i32 i, f64 t)
{
    if (i < 0 || i >= p->track_engine_count || !p->track_engine[i]) return;
    p->track_engine[i]->SetCurrentTime(t < 0 ? 0 : t);
    p->track_synced[i] = ImGui::GetTime();
    ui_wake(6);
}

static void player_track_run(Player *p, i32 i, bool run)
{
    if (i < 0 || i >= p->track_engine_count || !p->track_engine[i]) return;
    IMFMediaEngine *te = p->track_engine[i];
    if (te->GetReadyState() < MF_MEDIA_ENGINE_READY_HAVE_METADATA) return;
    bool paused = te->IsPaused() != FALSE;
    if (run && paused) te->Play();
    if (!run && !paused) te->Pause();
}

// Where track engine i is in the file, -1 when it can't be told yet (loading or seeking).
static f64 player_track_pos(const Player &p, i32 i)
{
    if (i < 0 || i >= p.track_engine_count || !p.track_engine[i]) return -1;
    IMFMediaEngine *te = p.track_engine[i];
    if (te->GetReadyState() < MF_MEDIA_ENGINE_READY_HAVE_ENOUGH_DATA || te->IsSeeking()) return -1;
    return te->GetCurrentTime();
}

static void player_play(Player *p)
{
    if (!p->engine) return;
    p->autoplay = true;
    if (!p->loaded) return;
    if (p->step) { // the engine goes on from the frame on show; the frames held are let go
        if (p->step->shown >= 0) player_seek(p, p->pos);
        step_let_go(p->step);
        step_drop(p->step);
    }
    // The editor plays its trimmed range: from outside it, start again at its start.
    if (p->stop_at > 0 && (p->pos >= p->stop_at - 0.02 || p->pos < p->loop_from - 0.02)) player_seek(p, p->loop_from);
    else if (p->ended || (p->duration > 0 && p->pos >= p->duration - 0.02)) player_seek(p, p->loop_from);
    p->engine->Play();
    p->paused = false;
    p->clock_from = p->pos;
    p->clock_moved = false;
    ui_wake();
}

static void player_pause(Player *p)
{
    p->autoplay = false;
    if (!p->engine) return;
    p->engine->Pause();
    p->paused = true;
    ui_wake();
}

// Pauses and steps one frame (dir 1 forward, -1 back). Forward is the engine's FrameStep, which decodes just the
// next frame (about 11 ms). Back is from the frames held (step_back), or while there are none, an exact seek: the
// engine decodes from the keyframe before it (one every 2 s in Rekodr's footage) up to the frame, so it takes
// longer the further the frame is past its keyframe. FrameStep can't go back.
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
    if (dir > 0 && s && s->shown >= 0) {
        // On through the frames held, then back to the engine's picture where it is
        i32 i = s->shown + 1;
        i32 n = step_n(*s);
        f64 dt = step_dt(*s), next = i < n ? step_t(*s, i) : step_t(*s, s->shown) + dt;
        f64 e = p->engine->GetCurrentTime();
        if (i < n && next < e - 0.5 * dt) {
            step_show(p, i);
            // Near the last frame held, the engine goes out of sight to the frame after it, to be there in time
            f64 after = step_t(*s, n - 1) + dt;
            if (n - i <= STEP_AHEAD && fabs(after - e) >= 0.5 * dt && !p->seeking && !p->has_seek &&
                !p->engine->IsSeeking()) {
                p->seeking = true;
                s->ahead = after;
                p->engine->SetCurrentTime(after);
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
    if (dir > 0 && p->engine_ex && p->loaded && !p->has_seek && !p->engine->IsSeeking() && !p->ended) {
        p->engine_ex->FrameStep(TRUE);
        ui_wake(6);
        return;
    }
    player_seek(p, p->pos + dir / (fps > 1 ? fps : 60));
}

static void player_toggle(Player *p)
{
    if (p->paused) player_play(p);
    else player_pause(p);
}

// Playback speed (1 = normal), for the video and every track engine.
static void player_set_rate(Player *p, f32 rate)
{
    p->rate = rate;
    if (p->engine) p->engine->SetPlaybackRate(rate);
    for (i32 i = 0; i < p->track_engine_count; i++)
        if (p->track_engine[i]) p->track_engine[i]->SetPlaybackRate(rate);
}

// The editor: each of `tracks` gets its own audio-only engine, so each has its own volume; the video's engine is
// muted. Called once the video's audio streams are known (p->loaded).
static void player_set_tracks(Player *p, const i32 *tracks, i32 n)
{
    player_clear_tracks(p);
    if (!p->engine) return;
    p->engine->SetMuted(n > 0);
    for (i32 i = 0; i < n && i < PLAYER_MAX_TRACK_ENGINES; i++) {
        p->track_engine[i] = player_engine(p, 1 + i, true);
        p->track_of_engine[i] = tracks[i];
        p->track_engine_count = i + 1;
    }
}

static void player_track_volume(Player *p, i32 track, f32 volume, bool muted)
{
    for (i32 i = 0; i < p->track_engine_count; i++) {
        if (p->track_of_engine[i] != track || !p->track_engine[i]) continue;
        p->track_engine[i]->SetVolume(volume < 1 ? volume : 1); // the engine can't go louder than recorded
        p->track_engine[i]->SetMuted(muted);
    }
}

static void player_on_media(const Event &e)
{
    u32 tag = (u32)(e.b >> 32);
    u32 event = (u32)(e.b & 0xffffffff);
    u8 id = tag & 15;
    i32 slot = (tag >> 4) & 15;
    Timeline &tl = g_app.timeline;
    Player *p = id == 0             ? &g_app.library.player
                : id == 1           ? &g_app.editor.player
                : id == 2 || id == 5 ? (tl.player.id == id ? &tl.player : &tl.ahead)
                : id == 3           ? &g_app.library.hover
                                    : &g_app.editor.cam;
    if (!p->open || ((tag >> 8) & 0xffffff) != (p->gen & 0xffffff)) return;

    if (slot > 0) { // a track engine
        i32 i = slot - 1;
        if (i >= p->track_engine_count || !p->track_engine[i]) return;
        IMFMediaEngine *te = p->track_engine[i];
        if (event == MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA) {
            engine_pick_audio(te, *p, p->track_of_engine[i]);
            if (p->rate > 0) te->SetPlaybackRate(p->rate);
            if (p->tracks_free) p->track_synced[i] = -1; // for the editor to put in place
            else te->SetCurrentTime(p->pos); // player_update starts it with the picture
        }
        return;
    }
    switch (event) {
    case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA: {
        DWORD w = 0, h = 0;
        p->engine->GetNativeVideoSize(&w, &h);
        p->duration = p->engine->GetDuration();
        if (!(p->duration > 0)) p->duration = 0;
        if (w && h) {
            gpu_texture_bgra((i32)w, (i32)h, true, &p->tex, &p->srv);
            p->width = w;
            p->height = h;
        }
        player_find_audio(p);
        p->loaded = true;
        if (p->audio_count > 1) engine_pick_audio(p->engine, *p, p->sound);
        if (p->start_at > 0.01) {
            f64 t = p->start_at;
            p->start_at = 0;
            player_seek(p, t);
        }
        if (p->autoplay) player_play(p);
        log_line("player %d: %ux%u, %.2f s, %d audio streams", p->id, w, h, p->duration, p->audio_count);
        break;
    }
    case MF_MEDIA_ENGINE_EVENT_ERROR: {
        unsigned long long code = 0;
        u32 hr = 0;
        sscanf_s(e.text, "%llu %u", &code, &hr);
        snprintf(p->error, sizeof p->error, "This file couldn't be played (Media Foundation error %llu, 0x%08x).", code,
                 hr);
        log_line("player %d: error %llu (0x%08x)", p->id, code, hr);
        break;
    }
    case MF_MEDIA_ENGINE_EVENT_ENDED: p->ended = true; break;
    case MF_MEDIA_ENGINE_EVENT_SEEKED:
        p->seeking = false;
        if (p->has_seek) player_seek(p, p->seek_to);
        ui_wake(6);
        break;
    default: break;
    }
}

// Every frame the player is on screen: the newest frame into the texture, the clock, the editor's range.
static void player_update(Player *p)
{
    FRAME_PART("player_update");
    Ui &ui = g_app.ui;
    bool want = false;
    if (p->open && p->engine) {
        if (p->loaded) {
            if (!p->scrubbing && !p->has_seek && !p->engine->IsSeeking() && !step_shown(*p))
                p->pos = p->engine->GetCurrentTime();
            // An audio stream longer than the video runs the clock past the duration; the end is the end.
            if (p->duration > 0 && p->pos > p->duration) p->pos = p->duration;
            p->ended = p->engine->IsEnded() != FALSE;
            // At the end the engine reports neither paused nor playing; it's stopped, so Play shows.
            p->paused = p->engine->IsPaused() != FALSE || p->ended;
            if (p->has_seek && !p->engine->IsSeeking()) player_seek(p, p->seek_to);
            if (p->stop_at > 0 && !p->paused && p->pos >= p->stop_at) {
                player_pause(p);
                player_seek(p, p->stop_at);
            }
            if (!p->clock_moved && !p->paused && !p->engine->IsSeeking() && fabs(p->pos - p->clock_from) > 0.001)
                p->clock_moved = true;
            // The track engines follow the video, playing once its clock runs, from where it is; one that has
            // drifted is moved back once settled (sync_drifted)
            f64 now = ImGui::GetTime();
            bool run = !p->paused && p->clock_moved;
            for (i32 i = 0; i < p->track_engine_count && !p->tracks_free; i++) {
                IMFMediaEngine *te = p->track_engine[i];
                if (!te || te->GetReadyState() < MF_MEDIA_ENGINE_READY_HAVE_METADATA) continue;
                bool tp = te->IsPaused() != FALSE;
                if (!run && !tp) te->Pause();
                if (run && tp) {
                    if (!te->IsSeeking() && fabs(te->GetCurrentTime() - p->pos) > SYNC_DRIFT)
                        te->SetCurrentTime(p->pos);
                    te->Play();
                    p->track_synced[i] = now;
                }
                if (!run || p->engine->IsSeeking() || te->IsSeeking() ||
                    te->GetReadyState() < MF_MEDIA_ENGINE_READY_HAVE_ENOUGH_DATA)
                    continue;
                f64 at = te->GetCurrentTime();
                if (sync_drifted(at, p->pos, p->track_synced[i], now)) {
                    DEV_LOG("player %d: track engine %d off by %.0f ms; moving it", p->id, i, (at - p->pos) * 1000);
                    te->SetCurrentTime(p->pos);
                    p->track_synced[i] = now;
                }
            }
        }
        LONGLONG pts = 0;
        bool engine_frame = false;
        if (p->tex && p->engine->OnVideoStreamTick(&pts) == S_OK) {
            MFVideoNormalizedRect src = {0, 0, 1, 1};
            RECT dst = {0, 0, (LONG)p->width, (LONG)p->height};
            MFARGB border = {0, 0, 0, 255};
            if (SUCCEEDED(p->engine->TransferVideoFrame(p->tex, &src, &dst, &border))) {
                p->frame_ready = true;
                p->frames++;
                engine_frame = true;
                f64 dt = (pts - p->frame_pts) / 1e7;
                if (p->frame_pts >= 0 && dt >= 1.0 / 480 && dt <= 0.25) p->frame_dt = dt;
                p->frame_pts = pts;
            }
        }
        pscrub_update(p, engine_frame);
        bool waits = step_update(p) || (p->scrub && p->scrub->active);
        bool busy = p->seeking || p->has_seek || !p->frame_ready || !p->loaded || waits || p->engine->IsSeeking();
        // Playing steadily, the picture changes only when the engine has its next frame: the window draws then
        // (ui.frame_due) instead of every vsync. Its time is the last frame's plus the gap between frames, at the
        // playing speed, and 2 ms more; a frame not in yet by then is looked for again 3 ms later.
        bool paced = !p->paused && !busy && p->frame_dt > 0 && p->frame_pts >= 0;
        want = !p->error[0] && (busy || (!p->paused && !paced));
        if (!p->error[0] && paced) {
            f64 rate = p->rate > 0 ? p->rate : 1;
            f64 wait = ((p->frame_pts / 1e7 + p->frame_dt) - p->engine->GetCurrentTime()) / rate;
            if (wait > p->frame_dt / rate) wait = p->frame_dt / rate;
            if (wait < 0.003) wait = 0.003;
            i64 due = now_us() + (i64)(wait * 1e6) + 2000;
            if (!ui.frame_due || due < ui.frame_due) ui.frame_due = due;
        }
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
        g_uit_seen.settled = scrub ? p.scrub->exact && !p.scrubbing
                                   : !p.seeking && !p.has_seek && !(p.scrub && p.scrub->active);
    }
    if (p.step && uv1.x > uv0.x && uv1.y > uv0.y) { // the size the whole picture is drawn at, for its frames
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
    ID3D11Texture2D *src = step_shown(p) && p.step->tex ? p.step->tex : p.frame_ready ? p.tex : 0;
    if (!src) return false;
    D3D11_TEXTURE2D_DESC d;
    src->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ID3D11Texture2D *st = 0;
    if (FAILED(g_gpu.device->CreateTexture2D(&d, 0, &st))) return false;
    g_gpu.context->CopyResource(st, src);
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

// A seek bar: a thin track, the played part in the accent, a knob at the playhead; track and knob grow under the
// mouse. Dragging scrubs (approximate seeks while held, exact when let go). `inset`: how far in from the ends the
// line runs (default: room for the knob). Returns true while held.
static bool scrub_bar(const char *id, Player *p, f32 width, f32 height, f32 inset = -1)
{
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(id, ImVec2(width, height));
    bool held = ImGui::IsItemActive();
    bool hot = held || ImGui::IsItemHovered();
    f32 pad = inset >= 0 ? inset : kit_px(7); // how far in the line starts; by default the knob stays inside the item
    f32 x0 = a.x + pad, x1 = a.x + width - pad, len = x1 - x0 > 1 ? x1 - x0 : 1;
    f64 dur = p->duration;
    if (held && dur > 0) {
        f32 x = ImGui::GetIO().MousePos.x - x0;
        f64 t = (x < 0 ? 0 : x > len ? len : x) / len * dur;
        p->scrubbing = true;
        if (t < p->pos - 0.03 || t > p->pos + 0.03) player_seek(p, t);
    } else if (p->scrubbing) {
        p->scrubbing = false;
        player_seek(p, p->pos); // the exact frame where it was let go
    }
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 cy = floorf(a.y + height * 0.5f), th = kit_px(hot ? 6.f : 4.f);
    f32 frac = dur > 0 ? (f32)(p->pos / dur) : 0;
    if (frac > 1) frac = 1;
    f32 kx = x0 + len * frac;
    dl->AddRectFilled(ImVec2(x0, cy - th / 2), ImVec2(x1, cy + th / 2), col32(COL_HOVER), th);
    dl->AddRectFilled(ImVec2(x0, cy - th / 2), ImVec2(kx, cy + th / 2), col32(COL_ACCENT), th);
    dl->AddCircleFilled(ImVec2(kx, cy), kit_px(hot ? 7.f : 5.f), col32(0xffffff));
    return held;
}
