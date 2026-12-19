// Play: the picture and sound of a play list (the Timeline's buffer, a clip) played straight from its files, with
// nothing made for it first.
//
// A play list has one video lane and up to PLAY_LANES audio lanes, each a run of clips: stretches of files placed on
// the list's time (the wall clock, for the buffer). A Play plays one with three threads of its own:
// - the picture: one decoder reads the video lane's files in turn, going on with the same decoder while the files are
//   coded alike (one run's segments are) and opening the next file's own where they aren't (another codec, a new
//   run). It decodes on a D3D11 device of its own, so it never holds the window's;
//   each frame is turned to BGRA by the video processor into a texture the window's device opens too (a shared
//   texture with a keyed mutex), a ring of PLAY_SLOTS of them ahead of the playhead.
// - the sound's feed: each audio lane's files are decoded in turn through a filter graph of its own (the mic's
//   effects where it has them, then 48 kHz stereo float) into the lane's ring, PLAY_LEAD ahead of what is heard.
//   The graph runs on across files and gaps (silence is fed for those), so effects that listen over seconds carry on.
// - the output: the lanes summed with their gains (eased over PLAY_RAMP), limited as saves limit the Mix, into the
//   default sound device (WASAPI, shared), whose clock is the play clock. With no device, or in a silent test copy
//   (test_silent), a timer stands in. A test copy with REKODR_SOUND=1 writes silence unless the user started Play
//   and its window is in front.
// The list's time at each output sample is kept as anchors: a jump or a gap in the video lane starts a new one.
// A picture shows once the clock is within PLAY_PICK_US of its time (play_picture); late ones are passed over,
// so the sound never waits for the picture.
//
// Stopped, a Play parks at the playhead: the frames there and after decoded, each lane's next sound decoded, the
// device open. Play then only starts the clock, and wakes the output at once. Its next picture shows straight away:
// the picture leads the sound by what was left to it (PLAY_LEAD_MAX_US at most), easing back to none over
// PLAY_LEAD_EASE_US, so Play moves on the next frame and not a frame's time later.

static const i32 PLAY_LANES = 24, PLAY_SLOTS = 6;
static const i32 PLAY_RATE = 48000;
// Each lane's ring, in frames (stereo float): room for what the mic's effects hold back (Steady's levelling looks
// about 5 s ahead) and the lead after it
static const i32 PLAY_RING = PLAY_RATE * 12;
static const i32 PLAY_LEAD = PLAY_RATE / 4;  // the feed keeps this much decoded ahead of what is heard
static const i32 PLAY_BLOCK = 960;           // the feed's step, 20 ms
static const i32 PLAY_RAMP = PLAY_RATE / 100; // a gain change eases over 10 ms
static const i64 PLAY_GAP_US = 50000;        // video clips further apart than this are a gap, skipped
static const f64 PLAY_LEAD_MAX_US = 50000;   // Play's next picture is shown early by at most this
static const f64 PLAY_LEAD_EASE_US = 250000; // and the picture's lead eases back to none over this
// A picture is taken once the clock is this close to its time, and the window is woken half of it before its time.
// The window then draws in the middle of the span where the picture is taken, not on its edge: the clock it reads
// moves in the sound device's steps, and a draw on the edge that just missed the picture would show the one before
// for another refresh and then skip ahead.
static const f64 PLAY_PICK_US = 4000;

// ---------------------------------------------------------------------------------------------------------------
// The play list

struct PlayClip {
    i64 at_us, end_us; // where it plays, on the list's time
    f64 from_s;        // the file's own time at at_us, seconds from its first packet
    i32 dir;           // PlayList::dirs
    u32 name;          // PlayList::names (UTF-8)
};

struct PlayLaneDef {
    i32       first, n; // its clips in PlayList::aclips
    f32       gain;
    i32       stream;   // which of its files' audio streams it plays, counted among them; -1: the main one
    i32       src;      // play_list_buffer's: the buffer stream it plays (its index in BufferIdx::streams)
    bool      joined;   // its files carry on from each other (the buffer's segments): nothing skipped at their starts
    bool      fx;       // the mic's effects (sound) are run on it
    MicSound  sound;
};

struct PlayList {
    Path       *dirs;
    i32         dir_n, dir_cap;
    char       *names;
    u32         names_n, names_cap;
    PlayClip   *vclips;
    i32         vn, vcap;
    PlayClip   *aclips;
    i32         an, acap;
    PlayLaneDef lanes[PLAY_LANES];
    i32         lane_n;
    bool        gaps;   // its gaps play (an edit's sequence, the Timeline's buffer): the clock runs on over them
    i64         end_us; // where a list whose gaps play ends; 0: at its last clip's end
};

static void play_list_free(PlayList *l)
{
    free(l->dirs);
    free(l->names);
    free(l->vclips);
    free(l->aclips);
    *l = {};
}

static i32 play_list_dir(PlayList *l, const Path &dir)
{
    for (i32 i = l->dir_n - 1; i >= 0; i--)
        if (!wcscmp(l->dirs[i].s, dir.s)) return i;
    if (!buf_grow(l->dirs, l->dir_cap, l->dir_n + 1)) return -1;
    l->dirs[l->dir_n] = dir;
    return l->dir_n++;
}

static bool play_list_clip(PlayList *l, bool video, i32 dir, const char *name, i64 at, i64 end, f64 from_s)
{
    u32 len = (u32)strlen(name) + 1;
    if (dir < 0 || end <= at) return false;
    if (l->names_n + len > l->names_cap) {
        u32 cap = l->names_cap ? l->names_cap * 2 : 4096;
        while (cap < l->names_n + len) cap *= 2;
        char *more = (char *)realloc(l->names, cap);
        if (!more) return false;
        l->names = more, l->names_cap = cap;
    }
    PlayClip *&arr = video ? l->vclips : l->aclips;
    i32 &n = video ? l->vn : l->an, &cap = video ? l->vcap : l->acap;
    if (!buf_grow(arr, cap, n + 1)) return false;
    memcpy(l->names + l->names_n, name, len);
    arr[n++] = {at, end, from_s, dir, l->names_n};
    l->names_n += len;
    if (!video) l->lanes[l->lane_n - 1].n++;
    return true;
}

static bool play_list_video(PlayList *l, i32 dir, const char *name, i64 at, i64 end, f64 from_s = 0)
{
    return play_list_clip(l, true, dir, name, at, end, from_s);
}

// Starts a lane: the play_list_audio calls after it add to it, in time order. -1 when the lanes are full.
static i32 play_list_lane(PlayList *l, f32 gain = 1)
{
    if (l->lane_n == PLAY_LANES) return -1;
    PlayLaneDef &d = l->lanes[l->lane_n];
    d = {};
    d.first = l->an, d.gain = gain, d.stream = -1;
    return l->lane_n++;
}

static bool play_list_audio(PlayList *l, i32 dir, const char *name, i64 at, i64 end, f64 from_s = 0)
{
    return l->lane_n && play_list_clip(l, false, dir, name, at, end, from_s);
}

static void play_list_copy(PlayList *dst, const PlayList &src)
{
    play_list_free(dst);
    *dst = src;
    dst->dirs = (Path *)malloc(sizeof(Path) * (src.dir_n ? src.dir_n : 1));
    dst->names = (char *)malloc(src.names_n ? src.names_n : 1);
    dst->vclips = (PlayClip *)malloc(sizeof(PlayClip) * (src.vn ? src.vn : 1));
    dst->aclips = (PlayClip *)malloc(sizeof(PlayClip) * (src.an ? src.an : 1));
    if (!dst->dirs || !dst->names || !dst->vclips || !dst->aclips) {
        play_list_free(dst);
        return;
    }
    memcpy(dst->dirs, src.dirs, sizeof(Path) * src.dir_n);
    memcpy(dst->names, src.names, src.names_n);
    memcpy(dst->vclips, src.vclips, sizeof(PlayClip) * src.vn);
    memcpy(dst->aclips, src.aclips, sizeof(PlayClip) * src.an);
    dst->dir_cap = src.dir_n, dst->names_cap = src.names_n, dst->vcap = src.vn, dst->acap = src.an;
}

static Path play_clip_path(const PlayList &l, const PlayClip &c)
{
    wchar_t name[MAX_PATH];
    utf8_to_wide(l.names + c.name, name, MAX_PATH);
    return path_join(l.dirs[c.dir], name);
}

// The clip of `clips` (n, in time order) playing at `t`, else the first after it (n when none)
static i32 play_clip_at(const PlayClip *clips, i32 n, i64 t)
{
    i32 lo = 0, hi = n;
    while (lo < hi) {
        i32 mid = (lo + hi) / 2;
        if (clips[mid].end_us <= t) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

// The buffer's footage from `from` to `to` as a play list: the video segments, and a lane at gain 1 for each audio
// stream with sound in that stretch, up to PLAY_LANES of them in the buffer's order, its segments where their first
// samples play. Returns how many more had sound and got no lane.
static i32 play_list_buffer(PlayList *l, const BufferIdx &b, const Path &buffer_dir, i64 from, i64 to)
{
    play_list_free(l);
    Path video = path_join(buffer_dir, L"video"), audio = path_join(buffer_dir, L"audio");
    for (i32 r = 0; r < b.run_count; r++) {
        const VideoRun &run = b.runs[r];
        wchar_t wrun[64];
        utf8_to_wide(run.name, wrun, 64);
        i32 dir = play_list_dir(l, path_join(video, wrun));
        for (i32 i = run.first_seg; i < run.first_seg + run.seg_count; i++) {
            const VideoSeg &s = b.segs[i];
            if (s.end_us <= from || s.start_us >= to) continue;
            play_list_video(l, dir, s.name, s.start_us, s.end_us);
        }
    }
    // The runs' segments come run after run; the lane wants them in time order
    qsort(l->vclips, l->vn, sizeof(PlayClip), [](const void *a, const void *b) -> int {
        i64 x = ((const PlayClip *)a)->at_us, y = ((const PlayClip *)b)->at_us;
        return x < y ? -1 : x > y;
    });
    i32 left_out = 0;
    for (i32 s = 0; s < b.stream_count; s++) {
        const AudioStreamInfo &st = b.streams[s];
        i32 i = st.first_seg, last = st.first_seg + st.seg_count;
        auto seg_at = [&](const AudioSeg &a) { return st.start_us + opus_seg_first_us(a.start_us - st.start_us); };
        auto seg_end = [](const AudioSeg &a) { return a.open ? INT64_MAX / 4 : a.end_us; };
        while (i < last && seg_end(b.audio_segs[i]) <= from) i++;
        if (i == last || seg_at(b.audio_segs[i]) >= to) continue; // no sound in the stretch: no lane
        if (l->lane_n == PLAY_LANES) {
            left_out++;
            continue;
        }
        wchar_t wdir[128];
        utf8_to_wide(st.dir, wdir, 128);
        i32 dir = play_list_dir(l, path_join(audio, wdir));
        play_list_lane(l);
        l->lanes[l->lane_n - 1].joined = true;
        l->lanes[l->lane_n - 1].src = s;
        SoundPart parts[16];
        i32 part_n = sound_parts(b, s, parts, COUNT(parts));
        for (; i < last; i++) {
            const AudioSeg &a = b.audio_segs[i];
            i64 at = seg_at(a), end = seg_end(a);
            if (end <= from || at >= to) continue;
            for (i32 k = 0; k < part_n; k++) {
                i64 x = at > parts[k].from ? at : parts[k].from, z = end < parts[k].to ? end : parts[k].to;
                if (z > x) play_list_audio(l, dir, a.name, x, z, (f64)(x - at) / 1e6);
            }
        }
    }
    return left_out;
}

// ---------------------------------------------------------------------------------------------------------------
// The engine

static const f64 PLAY_US = 1e6 / PLAY_RATE;     // one sample, in us
static const i32 PLAY_LOOK = PLAY_RATE / 200;   // the limiter looks 5 ms ahead
static const f32 PLAY_LIMIT = 0.98f;            // as saves limit the Mix (alimiter limit=0.98)
static const i32 PLAY_DEV_FRAMES = PLAY_RATE / 25; // the stand-in device's buffer, 40 ms
static const i32 PLAY_PCM = 16384;              // a lane's decoded frame, at most, in stereo frames
static const i32 PLAY_ANCHORS = 16;

struct PlaySlot {
    ID3D11Texture2D                *tex; // on the decode device, shared with the window's
    IDXGIKeyedMutex                *km;
    HANDLE                          handle;
    ID3D11VideoProcessorOutputView *ov;
    u32                             ov_vp; // the video processor ov was made for (PlayVideo::vp_serial)
    i32                             w, h;
    u32                             serial; // counts the textures it has had
    i64                             t;      // its frame's list time
    u32                             gen;
    // The window's side, the main thread's
    ID3D11Texture2D                *ui_tex;
    IDXGIKeyedMutex                *ui_km;
    ID3D11ShaderResourceView       *ui_srv;
    u32                             ui_serial;
    bool                            ui_held; // its keyed mutex is held while the frame is drawn
};

struct PlayLane {
    // The feed's
    AVFormatContext *f;
    AVCodecContext  *dec;
    SwrContext      *swr;
    AVPacket        *pkt;
    AVFrame         *fr;
    i32              as;
    bool             eof;
    bool             open;      // a clip is open: the list's from clip_at to clip_end
    i64              clip_at, clip_end;
    bool             joins;     // the clip runs on into the next: one decoder reads both files, end to end
    f64              next_t;    // the list time of the clip's next sample
    bool             joined;    // PlayLaneDef::joined
    f32             *pcm;       // decoded, 48 kHz stereo float
    i32              pcm_n, pcm_at;
    f64              pcm_t;     // the file time of pcm's first sample, seconds from the stream's start; -1 unknown
    i64              dry_at, dry_until; // the open clip at dry_at ran dry: not read again before dry_until
    AVFilterGraph   *graph;     // the mic's effects
    AVFilterContext *src, *sink;
    MicDfSet         df;        // Clean's DeepFilterNet step, kept from graph to graph
    bool             ended;     // the graph has been given its end (the list's)
    i64              in_k, S0;  // samples given the graph; the output sample of its first
    // Shared
    f32             *ring;      // PLAY_RING stereo frames, by output sample
    i64              ready;     // output samples before this are in the ring (under the Play's lock)
    volatile f32     gain;
    // The output's
    f32              mix_gain, ramp_to, ramp_step;
    i32              ramp_left;
};

struct PlayAnchor {
    i64 S; // an output sample
    f64 t; // its list time
};

struct PlayOut {
    IAudioClient       *ac;
    IAudioRenderClient *rc;
    IAudioClock        *clk;
    HANDLE              ev;
    u32                 frames;  // the buffer's
    u64                 freq;    // IAudioClock's
    bool                started;
    // The stand-in with no device
    i64                 fake_pos, fake_qpc, fake_written;
};

struct PlayLimiter {
    f32 delay[PLAY_LOOK * 2];
    i64 n;          // samples taken
    f32 g;
    f32 dq_req[PLAY_LOOK + 1];
    i64 dq_at[PLAY_LOOK + 1];
    i32 dq_head, dq_n;
};

struct PlayVideo; // the picture thread's own

// The development log's line a second while playing (play_stats_draw): draws, pictures shown and passed over, how
// many draws each picture stayed for, how late or early it came on, and how far the sound clock's readings strayed
// from the line its last reading set. Under the Play's lock.
struct PlayStats {
    i64 since;             // the second's start (100 ns QPC units); 0: none yet
    u32 draws, shown, passed;
    u32 stay[4];           // pictures shown for 1, 2, 3, 4 or more draws
    u32 run;               // draws the current picture has been shown for
    f64 late_us, early_us; // the most a picture came on after its time, and before it
    u32 reads;
    f64 off_us;            // the most a clock reading was off the line from the one before
};

struct Play {
    SRWLOCK      lock;
    PlayList     list;
    u32          list_serial;
    HANDLE       thread[3];
    HANDLE       v_wake, f_wake, o_wake; // the picture thread, the feed, the output
    volatile i32 quit;
    bool         manual; // no output thread: play_test_pull takes the sound, and the clock is what it took
    f64          end_t;  // the list's end, for a list with no picture or whose gaps play
    f64          rate;   // the speed: list time played in a second (under the lock; changed by a seek)
    // Where it plays, under the lock
    u32          gen;    // counts seeks; 0 until the first
    f64          seek_t;
    i64          seek_S;
    bool         running;
    f64          lead_us; // the picture's lead on the sound as Play started (list time), easing from lead_at
    i64          lead_at; // (100 ns QPC units)
    bool         audible; // a test copy's Play is heard only when the user started it (sound_by_user)
    PlayAnchor   anchors[PLAY_ANCHORS];
    i32          anchor_n;
    i64          end_S;   // the list ended at this sample; INT64_MAX until it has
    i64          fed;     // the feed's next sample
    i64          written; // the output's next sample
    i64          base_S;  // the sample at the device's position 0
    i64          clock_S, clock_at; // the device's last reading, and when (100 ns QPC units)
    bool         clock_runs;
    // The picture
    ID3D11Device  *ui;
    ID3D11Device1 *ui1;
    ID3D11Device  *dev;
    AVBufferRef   *hw;
    PlaySlot       slots[PLAY_SLOTS];
    i32            q[PLAY_SLOTS]; // slots ahead of the one shown, in time order
    i32            q_n, cur;
    u32            cur_gen, v_end_gen; // the gen of the picture shown; the gen whose pictures have all come
    i64            v_last_t;           // the list time of the picture thread's newest decoded frame,
    u32            v_last_gen;         // and the seek it was for
    u8             carry;              // how the picture thread goes on after seek carry_gen: 1 from the frames kept,
    u32            carry_gen;          // 2 decoding on to it with no seek; 0 a seek in the file
    u32            shown_n; // pictures shown, counted
    PlayStats      stats;
    // The sound
    PlayLane       lanes[PLAY_LANES];
    i32            lane_n;
    PlayLimiter    lim;
    u32            mix_gen; // the seek the tests' output last started from
    PlayOut        out;
};

static Play *g_plays[8]; // the open ones, for the render hooks

static i64 play_qpc100()
{
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (i64)((f64)c.QuadPart * 1e7 / (f64)f.QuadPart);
}

// The list time at output sample S (under the lock)
static f64 play_time_at(const Play *p, i64 S)
{
    i32 i = p->anchor_n - 1;
    while (i > 0 && p->anchors[i].S > S) i--;
    return p->anchors[i].t + (f64)(S - p->anchors[i].S) * PLAY_US * p->rate;
}

static void play_anchor_add(Play *p, i64 S, f64 t)
{
    if (p->anchor_n == PLAY_ANCHORS) { // the oldest goes: it lies behind what is heard
        memmove(p->anchors, p->anchors + 1, sizeof(PlayAnchor) * (PLAY_ANCHORS - 1));
        p->anchor_n--;
    }
    p->anchors[p->anchor_n++] = {S, t};
}

// The output sample being heard now (under the lock)
static i64 play_heard(const Play *p)
{
    i64 S = p->clock_S;
    if (p->clock_runs) S += (play_qpc100() - p->clock_at) * PLAY_RATE / 10000000;
    i64 most = p->written - PLAY_LOOK;
    if (S > most) S = most;
    return S < p->base_S ? p->base_S : S;
}

// ---------------------------------------------------------------------------------------------------------------
// The picture

struct PlayVideo {
    ScrubState           *ss;
    ScrubDec             *d;
    AVD3D11VADeviceContext *hw;
    PvScaler              sc;       // the video processor from the decoder's frames to BGRA
    DXGI_COLOR_SPACE_TYPE cs;
    u32                   vp_serial;
    SwsContext           *sws;
    i32                   sws_w, sws_h, sws_fmt;
    u8                   *bgra;
    i64                   bgra_cap;
    AVFrame              *down;     // a GPU frame copied down
};

static void play_slot_drop(PlaySlot *s)
{
    if (s->ov) s->ov->Release();
    if (s->km) s->km->Release();
    if (s->tex) s->tex->Release();
    if (s->handle) CloseHandle(s->handle);
    s->ov = 0, s->km = 0, s->tex = 0, s->handle = 0;
    s->w = s->h = 0;
}

static void play_slot_ui_drop(PlaySlot *s)
{
    if (s->ui_srv) s->ui_srv->Release();
    if (s->ui_km) s->ui_km->Release();
    if (s->ui_tex) s->ui_tex->Release();
    s->ui_srv = 0, s->ui_km = 0, s->ui_tex = 0, s->ui_serial = 0;
}

// Slot `s` made w x h BGRA, shared with the window's device
static bool play_slot_size(Play *p, PlaySlot *s, i32 w, i32 h)
{
    if (s->tex && s->w == w && s->h == h) return true;
    play_slot_drop(s);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w, td.Height = (UINT)h, td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM, td.SampleDesc.Count = 1, td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    IDXGIResource1 *r = 0;
    bool ok = SUCCEEDED(p->dev->CreateTexture2D(&td, 0, &s->tex)) &&
              SUCCEEDED(s->tex->QueryInterface(IID_PPV_ARGS(&r))) &&
              SUCCEEDED(r->CreateSharedHandle(0, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, 0,
                                              &s->handle)) &&
              SUCCEEDED(s->tex->QueryInterface(IID_PPV_ARGS(&s->km)));
    if (r) r->Release();
    if (!ok) {
        play_slot_drop(s);
        return false;
    }
    s->w = w, s->h = h;
    s->serial++;
    return true;
}

// Frame `fr` drawn into slot `s` as BGRA
static bool play_slot_put(Play *p, PlayVideo *v, PlaySlot *s, AVFrame *fr)
{
    if (!p->dev || !play_slot_size(p, s, fr->width, fr->height)) return false;
    AVD3D11VADeviceContext *hw = v->hw;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    if (fr->format == AV_PIX_FMT_D3D11 && fr->hw_frames_ctx) {
        AVHWFramesContext *fc = (AVHWFramesContext *)fr->hw_frames_ctx->data;
        fmt = fc->sw_format == AV_PIX_FMT_NV12 ? DXGI_FORMAT_NV12 :
              fc->sw_format == AV_PIX_FMT_P010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_UNKNOWN;
    }
    if (fmt != DXGI_FORMAT_UNKNOWN) {
        DXGI_COLOR_SPACE_TYPE cs = pv_in_colours(fr, fmt);
        if (!v->sc.vp || v->sc.in_w != fr->width || v->sc.in_h != fr->height || v->sc.in_fmt != fmt || v->cs != cs) {
            pv_scaler_free(&v->sc);
            v->sc.hw = hw;
            v->sc.in_w = v->sc.out_w = fr->width, v->sc.in_h = v->sc.out_h = fr->height, v->sc.in_fmt = fmt;
            v->cs = cs;
            v->vp_serial++;
            if (FAILED(hw->device->QueryInterface(IID_PPV_ARGS(&v->sc.vdev))) ||
                FAILED(hw->device_context->QueryInterface(IID_PPV_ARGS(&v->sc.vctx))) ||
                !pv_vp_make(&v->sc, fr->width, fr->height, fmt, cs, fr->width, fr->height,
                            DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, &v->sc.en, &v->sc.vp))
                pv_scaler_free(&v->sc);
        }
        if (v->sc.vp) {
            hw->lock(hw->lock_ctx);
            if (s->ov && s->ov_vp != v->vp_serial) s->ov->Release(), s->ov = 0;
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od = {D3D11_VPOV_DIMENSION_TEXTURE2D};
            if (!s->ov && SUCCEEDED(v->sc.vdev->CreateVideoProcessorOutputView(s->tex, v->sc.en, &od, &s->ov)))
                s->ov_vp = v->vp_serial;
            ID3D11VideoProcessorInputView *iv =
                pv_in_view(&v->sc, (ID3D11Texture2D *)fr->data[0], (UINT)(intptr_t)fr->data[1]);
            bool ok = false;
            if (iv && s->ov && SUCCEEDED(s->km->AcquireSync(0, 500))) {
                D3D11_VIDEO_PROCESSOR_STREAM st = {};
                st.Enable = TRUE;
                st.pInputSurface = iv;
                ok = SUCCEEDED(v->sc.vctx->VideoProcessorBlt(v->sc.vp, s->ov, 0, 1, &st));
                hw->device_context->Flush();
                s->km->ReleaseSync(0);
            }
            hw->unlock(hw->lock_ctx);
            if (ok) return true;
        }
    }
    // On the CPU: a GPU frame the video processor can't take is copied down first
    const AVFrame *src = fr;
    if (fr->format == AV_PIX_FMT_D3D11) {
        if (!v->down) v->down = av_frame_alloc();
        av_frame_unref(v->down);
        if (!v->down || av_hwframe_transfer_data(v->down, fr, 0) < 0) return false;
        src = v->down;
    }
    if (!v->sws || v->sws_w != src->width || v->sws_h != src->height || v->sws_fmt != src->format) {
        sws_freeContext(v->sws);
        v->sws = sws_getContext(src->width, src->height, (AVPixelFormat)src->format, src->width, src->height,
                                AV_PIX_FMT_BGRA, SWS_BILINEAR, 0, 0, 0);
        v->sws_w = src->width, v->sws_h = src->height, v->sws_fmt = src->format;
    }
    i64 need = (i64)src->width * src->height * 4;
    if (need > v->bgra_cap) {
        free(v->bgra);
        v->bgra = (u8 *)malloc((size_t)need);
        v->bgra_cap = v->bgra ? need : 0;
    }
    if (!v->sws || !v->bgra) return false;
    u8 *dst[4] = {v->bgra};
    int pitch[4] = {src->width * 4};
    sws_scale(v->sws, src->data, src->linesize, 0, src->height, dst, pitch);
    hw->lock(hw->lock_ctx);
    bool ok = SUCCEEDED(s->km->AcquireSync(0, 500));
    if (ok) {
        hw->device_context->UpdateSubresource(s->tex, 0, 0, v->bgra, (UINT)src->width * 4, 0);
        hw->device_context->Flush();
        s->km->ReleaseSync(0);
    }
    hw->unlock(hw->lock_ctx);
    return ok;
}

// A slot neither shown nor waiting (under the lock); -1 when there is none
static i32 play_slot_free(const Play *p)
{
    for (i32 i = 0; i < PLAY_SLOTS; i++) {
        bool used = i == p->cur;
        for (i32 k = 0; k < p->q_n && !used; k++) used = p->q[k] == i;
        if (!used) return i;
    }
    return -1;
}

// Frame `fr` at list time t put in a free slot and queued, unless a seek came first
static void play_deliver(Play *p, PlayVideo *v, u32 gen, AVFrame *fr, i64 t)
{
    AcquireSRWLockExclusive(&p->lock);
    i32 i = p->gen == gen ? play_slot_free(p) : -1;
    ReleaseSRWLockExclusive(&p->lock);
    if (i < 0) return;
    play_slot_put(p, v, &p->slots[i], fr);
    AcquireSRWLockExclusive(&p->lock);
    if (p->gen == gen && p->q_n < PLAY_SLOTS) {
        p->slots[i].t = t, p->slots[i].gen = gen;
        p->q[p->q_n++] = i;
    }
    ReleaseSRWLockExclusive(&p->lock);
}

// The first video clip that can be read of those ending after list time `after`, opened in v->d, at list time `t` when
// it's past the clip's start. Its place in the list, -1 when there is none. The list can be replaced between two
// tries, so each finds its clip by the time, with the list's count read under the same lock.
static i32 play_video_open(Play *p, PlayVideo *v, i64 after, i64 t, PlayClip *c)
{
    for (;; after = c->end_us) {
        AcquireSRWLockShared(&p->lock);
        i32 ci = play_clip_at(p->list.vclips, p->list.vn, after);
        bool in = ci < p->list.vn;
        if (in) *c = p->list.vclips[ci];
        Path path = in ? play_clip_path(p->list, *c) : Path{};
        ReleaseSRWLockShared(&p->lock);
        if (!in) return -1;
        char err[256];
        if (scrub_open(v->ss, v->d, path, p->hw != 0, err, sizeof err)) {
            f64 at = c->from_s + (t > c->at_us ? (t - c->at_us) / 1e6 : 0);
            if (at > 0) scrub_seek(v->d, at);
            return ci;
        }
        char u[MAX_PATH * 3];
        wide_to_utf8(path.s, u, sizeof u);
        log_line("play: %s: %s", u, err);
    }
}

static DWORD WINAPI play_video_thread(void *arg)
{
    Play *p = (Play *)arg;
    PlayVideo v = {};
    v.ss = (ScrubState *)calloc(1, sizeof(ScrubState));
    if (!v.ss) return 0;
    v.d = &v.ss->dec[0];
    v.ss->hw_tried = true;
    v.ss->pkt = av_packet_alloc();
    if (p->hw) {
        v.ss->hw_device = av_buffer_ref(p->hw);
        v.hw = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)p->hw->data)->hwctx;
    }
    u32 gen = 0, serial = 0;
    i32 ci = -1;         // the clip open
    PlayClip c = {};
    i64 target = 0;      // after a seek, the frame at this time comes first
    bool seeking = false;
    AVFrame *held = 0;   // after a seek, the last frame before `target`
    i64 held_t = 0;
    AVFrame *pend = 0;   // decoded and waiting for a slot
    i64 pend_t = 0;
    while (!p->quit) {
        AcquireSRWLockShared(&p->lock);
        u32 g = p->gen, ls = p->list_serial;
        f64 st = p->seek_t;
        bool room = play_slot_free(p) >= 0;
        ReleaseSRWLockShared(&p->lock);
        AcquireSRWLockShared(&p->lock);
        u8 carry = p->carry_gen == g ? p->carry : 0;
        ReleaseSRWLockShared(&p->lock);
        if (g != gen && gen && carry) { // on from where the decoder is
            gen = g;
            if (carry == 2) { // on to the time; the newest frame decoded (held while seeking) shows if it's the one
                target = (i64)st;
                seeking = true;
                if (pend) av_frame_free(&held), held = pend, held_t = pend_t, pend = 0;
            } else av_frame_free(&held);
        } else if (g != gen) {
            gen = g;
            av_frame_free(&held);
            av_frame_free(&pend);
            target = (i64)st;
            seeking = true;
            ci = play_video_open(p, &v, target, target, &c);
            serial = ls;
        } else if (ls != serial && ci >= 0) { // a new list: the clip open is found in it by its time
            serial = ls;
            AcquireSRWLockShared(&p->lock);
            i32 k = play_clip_at(p->list.vclips, p->list.vn, c.at_us);
            ci = k < p->list.vn && p->list.vclips[k].at_us == c.at_us ? k : -1;
            ReleaseSRWLockShared(&p->lock);
        }
        if (!gen || (ci < 0 && !pend && !held)) {
            if (gen) {
                AcquireSRWLockExclusive(&p->lock);
                if (p->gen == gen) p->v_end_gen = gen;
                ReleaseSRWLockExclusive(&p->lock);
            }
            WaitForSingleObject(p->v_wake, 50);
            continue;
        }
        if (!room) {
            WaitForSingleObject(p->v_wake, 50);
            continue;
        }
        if (pend) {
            play_deliver(p, &v, gen, pend, pend_t);
            av_frame_free(&pend);
            continue;
        }
        AVFrame *fr = 0;
        i64 t = 0;
        bool over = ci < 0 || !scrub_next(v.ss, v.d, &fr);
        if (!over) {
            f64 ft = scrub_t(v.d, fr);
            t = c.at_us + (i64)llround((ft - c.from_s) * 1e6);
            AcquireSRWLockExclusive(&p->lock);
            i64 limit = c.end_us;
            if (ci + 1 < p->list.vn && p->list.vclips[ci + 1].at_us < limit) limit = p->list.vclips[ci + 1].at_us;
            if (p->gen == gen) p->v_last_t = t, p->v_last_gen = gen;
            ReleaseSRWLockExclusive(&p->lock);
            if (ft < 0 || t < c.at_us - 500) { // before the clip
                av_frame_free(&fr);
                continue;
            }
            if (t >= limit - 500) { // past it: the next clip's
                av_frame_free(&fr);
                over = true;
            }
        }
        if (over) {
            if (ci < 0) continue;
            ci = play_video_open(p, &v, c.end_us, 0, &c);
            if (ci < 0) {
                scrub_dec_close(v.d);
                if (held) { // the seek was past the last frame: it shows
                    play_deliver(p, &v, gen, held, held_t);
                    av_frame_free(&held);
                }
                seeking = false;
            }
            continue;
        }
        if (seeking) {
            if (t <= target + 500) {
                av_frame_free(&held);
                held = fr, held_t = t;
                continue;
            }
            seeking = false;
            if (held) {
                play_deliver(p, &v, gen, held, held_t);
                av_frame_free(&held);
                pend = fr, pend_t = t;
                continue;
            }
        }
        play_deliver(p, &v, gen, fr, t);
        av_frame_free(&fr);
    }
    av_frame_free(&held);
    av_frame_free(&pend);
    av_frame_free(&v.down);
    pv_scaler_free(&v.sc);
    sws_freeContext(v.sws);
    free(v.bgra);
    scrub_free(v.ss);
    free(v.ss);
    return 0;
}

// The decode device, on the window's adapter (the default one with no window), wrapped for libav
static bool play_dev_open(Play *p)
{
    IDXGIAdapter *ad = 0;
    if (p->ui) {
        IDXGIDevice *dd = 0;
        if (SUCCEEDED(p->ui->QueryInterface(IID_PPV_ARGS(&dd)))) {
            dd->GetAdapter(&ad);
            dd->Release();
        }
    }
    ID3D11Device *dev = 0;
    HRESULT hr = D3D11CreateDevice(ad, ad ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, 0,
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, 0, 0,
                                   D3D11_SDK_VERSION, &dev, 0, 0);
    if (ad) ad->Release();
    if (FAILED(hr)) {
        log_line("play: no decode device (0x%08lx); the picture is decoded on the CPU and not shown", hr);
        return false;
    }
    p->hw = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (p->hw) {
        AVD3D11VADeviceContext *h = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)p->hw->data)->hwctx;
        h->device = dev;
        dev->AddRef(); // libav lets go of its own
        if (av_hwdevice_ctx_init(p->hw) < 0) av_buffer_unref(&p->hw);
    }
    if (!p->hw) {
        dev->Release();
        return false;
    }
    p->dev = dev;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// The sound's feed

static void play_lane_close(PlayLane *L)
{
    avformat_close_input(&L->f);
    avcodec_free_context(&L->dec);
    swr_free(&L->swr);
    L->open = false;
    L->pcm_n = L->pcm_at = 0;
    L->eof = false;
}

static void play_lane_graph_free(PlayLane *L, bool keep = true)
{
    avfilter_graph_free(&L->graph);
    mic_df_free(&L->df, keep);
    L->src = L->sink = 0;
}

// The lane's graph, from 48 kHz stereo float through the mic's effects (`fx`) and the speed back to it; its first
// sample plays at S0
static bool play_lane_graph(PlayLane *L, const MicSound *fx, f64 rate, i64 S0)
{
    play_lane_graph_free(L);
    char chain[2048] = "anull", tempo[48] = "", spec[2400];
    if (fx) mic_chain(*fx, chain, sizeof chain);
    if (rate != 1) snprintf(tempo, sizeof tempo, ",atempo=%.4f", rate);
    snprintf(spec, sizeof spec, "%s%s,aformat=sample_fmts=flt:sample_rates=48000:channel_layouts=stereo", chain, tempo);
    L->graph = avfilter_graph_alloc();
    if (!L->graph) return false;
    L->graph->nb_threads = 1;
    AVFilterInOut *outs = avfilter_inout_alloc(), *ins = avfilter_inout_alloc();
    bool ok = outs && ins &&
              avfilter_graph_create_filter(&L->src, avfilter_get_by_name("abuffer"), "in",
                                           "time_base=1/48000:sample_rate=48000:sample_fmt=flt:channel_layout=stereo",
                                           0, L->graph) >= 0 &&
              avfilter_graph_create_filter(&L->sink, avfilter_get_by_name("abuffersink"), "out", 0, 0, L->graph) >= 0;
    if (ok) {
        outs->name = av_strdup("in"), outs->filter_ctx = L->src, outs->pad_idx = 0, outs->next = 0;
        ins->name = av_strdup("out"), ins->filter_ctx = L->sink, ins->pad_idx = 0, ins->next = 0;
        ok = avfilter_graph_parse_ptr(L->graph, spec, &ins, &outs, 0) >= 0 &&
             mic_df_link(L->graph, ins, outs, &L->df) && avfilter_graph_config(L->graph, 0) >= 0;
    }
    avfilter_inout_free(&ins);
    avfilter_inout_free(&outs);
    if (!ok) {
        log_line("play: the lane's graph can't run (%s); the lane plays without it", spec);
        play_lane_graph_free(L);
    }
    L->in_k = 0, L->S0 = S0, L->ended = false;
    return ok;
}

// The file's audio stream that `stream` counts to (among its audio streams), or its main one for -1; -1 when none
static i32 play_audio_stream(AVFormatContext *f, i32 stream)
{
    if (stream < 0) return av_find_best_stream(f, AVMEDIA_TYPE_AUDIO, -1, -1, 0, 0);
    for (u32 i = 0; i < f->nb_streams; i++)
        if (f->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && !stream--) return (i32)i;
    return -1;
}

static bool play_lane_open(PlayLane *L, const Path &path, i32 stream, bool joined)
{
    play_lane_close(L);
    char u[MAX_PATH * 3];
    wide_to_utf8(path.s, u, sizeof u);
    const AVCodec *c = 0;
    bool ok = avformat_open_input(&L->f, u, 0, 0) >= 0 && avformat_find_stream_info(L->f, 0) >= 0 &&
              (L->as = play_audio_stream(L->f, stream)) >= 0 &&
              (c = avcodec_find_decoder(L->f->streams[L->as]->codecpar->codec_id)) &&
              (L->dec = avcodec_alloc_context3(c)) &&
              avcodec_parameters_to_context(L->dec, L->f->streams[L->as]->codecpar) >= 0;
    if (ok) {
        L->dec->thread_count = 1;
        L->dec->pkt_timebase = L->f->streams[L->as]->time_base;
        // Joined files skip nothing at their starts: a buffer segment's first sample is where its priming plays, and
        // the next file a decoder goes on into carries on from it (as saves decode them)
        if (joined) L->dec->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;
        L->joined = joined;
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        ok = avcodec_open2(L->dec, c, 0) >= 0 &&
             swr_alloc_set_opts2(&L->swr, &stereo, AV_SAMPLE_FMT_FLT, PLAY_RATE, &L->dec->ch_layout,
                                 L->dec->sample_fmt, L->dec->sample_rate, 0, 0) >= 0 &&
             swr_init(L->swr) >= 0;
    }
    if (!ok) {
        log_line("play: %s: no sound to read", u);
        play_lane_close(L);
        return false;
    }
    for (u32 i = 0; i < L->f->nb_streams; i++)
        if ((i32)i != L->as) L->f->streams[i]->discard = AVDISCARD_ALL;
    if (!L->pkt) L->pkt = av_packet_alloc();
    if (!L->fr) L->fr = av_frame_alloc();
    if (!L->pcm) L->pcm = (f32 *)malloc(sizeof(f32) * 2 * PLAY_PCM);
    return L->pkt && L->fr && L->pcm;
}

// The next file under the lane's decoder, as saves join a stream's segments: the encoder ran on across them, so its
// packets decode as one. False when it can't be read or is coded otherwise.
static bool play_lane_next_file(PlayLane *L, const Path &path)
{
    avformat_close_input(&L->f);
    char u[MAX_PATH * 3];
    wide_to_utf8(path.s, u, sizeof u);
    if (avformat_open_input(&L->f, u, 0, 0) < 0 || avformat_find_stream_info(L->f, 0) < 0) return false;
    L->as = av_find_best_stream(L->f, AVMEDIA_TYPE_AUDIO, -1, -1, 0, 0);
    if (L->as < 0 || L->f->streams[L->as]->codecpar->codec_id != L->dec->codec_id) return false;
    for (u32 i = 0; i < L->f->nb_streams; i++)
        if ((i32)i != L->as) L->f->streams[i]->discard = AVDISCARD_ALL;
    L->eof = false;
    return true;
}

// Whether lane clip k runs on into the one after it: that one starts where it ends, to PLAY_JOIN_US (a segment's
// listed end and the next one's first sample differ by the encoder's priming)
static const i64 PLAY_JOIN_US = 20000;
static bool play_clip_joins(const PlayList &l, const PlayLaneDef &d, i32 k)
{
    return k + 1 < d.first + d.n && l.aclips[k].end_us < INT64_MAX / 8 &&
           llabs(l.aclips[k + 1].at_us - l.aclips[k].end_us) < PLAY_JOIN_US;
}

// The lane's next decoded samples into L->pcm. False at the end of the file (or where it can't be read on).
static bool play_lane_decode(PlayLane *L)
{
    L->pcm_n = L->pcm_at = 0;
    for (;;) {
        int e = avcodec_receive_frame(L->dec, L->fr);
        if (e >= 0) {
            AVStream *st = L->f->streams[L->as];
            i64 ts = L->fr->best_effort_timestamp;
            i64 start = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
            L->pcm_t = ts != AV_NOPTS_VALUE ? (ts - start) * av_q2d(st->time_base) : -1;
            i32 in = L->fr->nb_samples;
            i32 cap = PLAY_PCM;
            u8 *out = (u8 *)L->pcm;
            i32 n = swr_convert(L->swr, &out, cap, (const u8 **)L->fr->extended_data, in);
            av_frame_unref(L->fr);
            if (n > 0) {
                L->pcm_n = n;
                return true;
            }
            continue;
        }
        if (e == AVERROR_EOF || (e == AVERROR(EAGAIN) && L->eof)) {
            u8 *out = (u8 *)L->pcm;
            i32 n = swr_convert(L->swr, &out, PLAY_PCM, 0, 0);
            if (n > 0) {
                L->pcm_n = n;
                return true;
            }
            return false;
        }
        if (e != AVERROR(EAGAIN)) return false;
        if (av_read_frame(L->f, L->pkt) < 0) {
            if (L->joins) return false; // the decoder goes on into the next file
            avcodec_send_packet(L->dec, 0);
            L->eof = true;
            continue;
        }
        if (L->pkt->stream_index == L->as) avcodec_send_packet(L->dec, L->pkt);
        av_packet_unref(L->pkt);
    }
}

// The lane's open file moved to `s` seconds in (from its stream's start), its decoded sound from there in pcm and
// `*skip` set to the samples of it before `s`. False when it can't be.
static bool play_lane_seek(PlayLane *L, f64 s, i64 *skip)
{
    AVStream *st = L->f->streams[L->as];
    i64 start = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
    i64 ts = start + av_rescale_q((i64)((s - 0.5) * 1e6), AVRational{1, 1000000}, st->time_base);
    if (av_seek_frame(L->f, L->as, ts, AVSEEK_FLAG_BACKWARD) < 0) return false;
    avcodec_flush_buffers(L->dec);
    swr_close(L->swr);
    if (swr_init(L->swr) < 0) return false;
    L->eof = false;
    if (!play_lane_decode(L) || L->pcm_t < 0) return false;
    i64 k = (i64)llround((s - L->pcm_t) * PLAY_RATE);
    *skip = k > 0 ? k : 0;
    return true;
}

// Lane `li`'s sound from list time t, n samples, into `out` (stereo). The clip open plays on while the time runs
// on from it; a clip that ends where the next starts (within 2 ms) goes straight on into it, sample for sample.
static void play_lane_read(Play *p, PlayLane *L, i32 li, f64 t, i32 n, f32 *out)
{
    i32 done = 0;
    while (done < n) {
        f64 at_t = t + done * PLAY_US;
        if (L->open && fabs(L->next_t - at_t) > PLAY_US) play_lane_close(L);
        if (!L->open) {
            AcquireSRWLockShared(&p->lock);
            const PlayLaneDef &d = p->list.lanes[li];
            i32 k = play_clip_at(p->list.aclips + d.first, d.n, (i64)(at_t + PLAY_US));
            PlayClip c = k < d.n ? p->list.aclips[d.first + k] : PlayClip{};
            Path path = k < d.n ? play_clip_path(p->list, c) : Path{};
            i32 stream = d.stream;
            bool joined = d.joined, joins = k < d.n && play_clip_joins(p->list, d, d.first + k);
            ReleaseSRWLockShared(&p->lock);
            // Silent up to the next clip, or to the end of one that can't be read (an open one is tried again)
            i32 gap = n - done;
            i64 until = k == d.n ? INT64_MAX : c.at_us > at_t + PLAY_US / 2 ? c.at_us : c.end_us;
            if (until < INT64_MAX / 8) {
                i64 g = (i64)ceil((until - at_t) / PLAY_US);
                if (g < gap) gap = (i32)(g < 1 ? 1 : g);
            }
            bool dry = k < d.n && c.at_us == L->dry_at && now_us() < L->dry_until;
            bool open_ended = c.end_us >= INT64_MAX / 8;
            if (k == d.n || c.at_us > at_t + PLAY_US / 2 || dry || !play_lane_open(L, path, stream, joined)) {
                if (k < d.n && !dry && c.at_us <= at_t + PLAY_US / 2) // unreadable
                    L->dry_at = c.at_us, L->dry_until = open_ended ? now_us() + 250000 : INT64_MAX;
                memset(out + done * 2, 0, sizeof(f32) * 2 * gap);
                done += gap;
                continue;
            }
            L->open = true, L->clip_at = c.at_us, L->clip_end = c.end_us, L->joins = joins;
            L->next_t = at_t;
            i64 skip = (i64)llround((at_t - c.at_us) / PLAY_US + c.from_s * PLAY_RATE);
            // Far into a file that isn't joined to others: found by a seek in it, not decoded from its start
            if (!joined && skip > 2 * PLAY_RATE && !play_lane_seek(L, skip / (f64)PLAY_RATE, &skip)) {
                L->dry_at = c.at_us, L->dry_until = now_us() + 250000;
                play_lane_close(L);
                continue;
            }
            while (skip > 0) {
                if (L->pcm_at == L->pcm_n && !play_lane_decode(L)) break;
                i32 k2 = L->pcm_n - L->pcm_at;
                if (k2 > skip) k2 = (i32)skip;
                L->pcm_at += k2, skip -= k2;
            }
            if (skip > 0) { // the file ends before the time: silent to the clip's end (an open one fills later)
                L->dry_at = c.at_us, L->dry_until = open_ended ? now_us() + 250000 : INT64_MAX;
                play_lane_close(L);
                continue;
            }
        }
        i64 left = L->joins ? INT64_MAX / 8 : (i64)((L->clip_end - L->next_t) / PLAY_US + 0.5);
        bool over = left <= 0;
        if (!over && L->pcm_at == L->pcm_n && !play_lane_decode(L)) {
            if (L->clip_end >= INT64_MAX / 8) { // the clip being written: more comes later
                L->dry_at = L->clip_at, L->dry_until = now_us() + 250000;
                play_lane_close(L);
                continue;
            }
            over = true;
        }
        if (over) { // on into the next clip where it starts here
            AcquireSRWLockShared(&p->lock);
            const PlayLaneDef &d = p->list.lanes[li];
            // The next clip is found by this one's end, not its place: the list may have been replaced since this one
            // was opened (play_set_list), with clips gone from the lanes' fronts and new ones at their ends
            i32 k = d.first + play_clip_at(p->list.aclips + d.first, d.n, L->clip_end);
            bool in = k < d.first + d.n;
            // The same decoder goes on into the next file
            bool on = L->joins && in && llabs(p->list.aclips[k].at_us - L->clip_end) < PLAY_JOIN_US;
            // A clip from further into its file is found from the top, by the time
            bool join = on || (in && fabs(p->list.aclips[k].at_us - L->next_t) < 2000 &&
                               p->list.aclips[k].from_s == 0);
            PlayClip c = join ? p->list.aclips[k] : PlayClip{};
            Path path = join ? play_clip_path(p->list, c) : Path{};
            bool joins = join && play_clip_joins(p->list, d, k);
            i32 stream = d.stream;
            ReleaseSRWLockShared(&p->lock);
            f64 nt = L->next_t;
            if (join && ((on && play_lane_next_file(L, path)) || play_lane_open(L, path, stream, L->joined))) {
                L->clip_at = c.at_us, L->clip_end = c.end_us, L->joins = joins;
                L->next_t = nt;
            } else {
                // This clip is done: the next found by the time, the time left before it silent
                f64 end_t = L->next_t;
                play_lane_close(L);
                L->dry_at = L->clip_at, L->dry_until = INT64_MAX;
                i64 g = (i64)llround((end_t - at_t) / PLAY_US);
                if (g > 0) {
                    if (g > n - done) g = n - done;
                    memset(out + done * 2, 0, sizeof(f32) * 2 * g);
                    done += (i32)g;
                }
            }
            continue;
        }
        i32 k = L->pcm_n - L->pcm_at;
        if (k > n - done) k = n - done;
        if (k > left) k = (i32)left;
        memcpy(out + done * 2, L->pcm + L->pcm_at * 2, sizeof(f32) * 2 * k);
        L->pcm_at += k, done += k;
        L->next_t += k * PLAY_US;
    }
}

// n samples from `in` written to the lane's ring at S
static void play_ring_put(PlayLane *L, i64 S, const f32 *in, i32 n)
{
    for (i32 i = 0; i < n; i++) {
        i64 at = ((S + i) % PLAY_RING) * 2;
        L->ring[at] = in[i * 2], L->ring[at + 1] = in[i * 2 + 1];
    }
}

// The lanes started again at output sample S: their graphs where they have effects or the speed isn't 1
static void play_lanes_reset(Play *p, i64 S)
{
    for (i32 i = 0; i < p->lane_n; i++) {
        PlayLane *L = &p->lanes[i];
        const PlayLaneDef &d = p->list.lanes[i];
        play_lane_close(L);
        L->next_t = 0, L->dry_at = 0, L->dry_until = 0;
        bool fx = d.fx && !mic_sound_plain(d.sound);
        if (fx || p->rate != 1) play_lane_graph(L, fx ? &d.sound : 0, p->rate, S);
        else play_lane_graph_free(L);
    }
}

static DWORD WINAPI play_feed_thread(void *arg)
{
    Play *p = (Play *)arg;
    static const i32 B = PLAY_BLOCK;
    static const i32 B_IN = B * 2 + 2; // a block's list time at the fastest speed, in samples
    f32 *buf = (f32 *)malloc(sizeof(f32) * 2 * B_IN);
    AVFrame *in = av_frame_alloc(), *got = av_frame_alloc();
    if (!buf || !in || !got) return 0;
    u32 gen = 0;
    while (!p->quit) {
        AcquireSRWLockExclusive(&p->lock);
        if (p->gen != gen) {
            gen = p->gen;
            p->fed = p->seek_S;
            play_lanes_reset(p, p->seek_S);
        }
        i64 fed = p->fed, want = p->written + PLAY_LEAD;
        bool need = gen && fed + B <= p->written + PLAY_RING - PLAY_LOOK - B;
        if (need) {
            bool short_one = p->lane_n == 0 && fed < want;
            for (i32 i = 0; i < p->lane_n; i++) short_one = short_one || p->lanes[i].ready < want;
            need = short_one;
        }
        f64 t = 0;
        i32 n = B, n_in = B;
        if (need) {
            t = play_time_at(p, fed);
            const PlayList &l = p->list;
            if (p->end_S == INT64_MAX) {
                if (l.vn && !l.gaps) {
                    i32 i = play_clip_at(l.vclips, l.vn, (i64)t);
                    if (i == l.vn) {
                        p->end_S = fed;
                    } else {
                        if (l.vclips[i].at_us > t + PLAY_GAP_US) { // a gap in the picture: skipped
                            t = (f64)l.vclips[i].at_us;
                            play_anchor_add(p, fed, t);
                        }
                        i64 e = l.vclips[i].end_us;
                        if (i + 1 == l.vn || l.vclips[i + 1].at_us > e + PLAY_GAP_US) {
                            i64 g = (i64)ceil((e - t) / (PLAY_US * p->rate));
                            if (g < n) n = (i32)(g < 1 ? 1 : g);
                        }
                    }
                } else if (t >= p->end_t) {
                    p->end_S = fed;
                }
            }
            n_in = (i32)llround((play_time_at(p, fed + n) - t) / PLAY_US);
            n_in = n_in < 1 ? 1 : n_in > B_IN ? B_IN : n_in;
        }
        i64 end_S = p->end_S;
        ReleaseSRWLockExclusive(&p->lock);
        if (!need) {
            WaitForSingleObject(p->f_wake, 5);
            continue;
        }
        i64 ready[PLAY_LANES];
        for (i32 li = 0; li < p->lane_n; li++) {
            PlayLane *L = &p->lanes[li];
            memset(buf, 0, sizeof(f32) * 2 * B_IN);
            play_lane_read(p, L, li, t, n_in, buf);
            ready[li] = fed + n;
            if (!L->graph) {
                play_ring_put(L, fed, buf, n);
                continue;
            }
            // At the list's end the graph is ended, so what it still holds (Clean's last 30 ms) comes out
            bool last = end_S != INT64_MAX && fed + n >= end_S;
            if (L->ended) last = false;
            av_frame_unref(in);
            in->format = AV_SAMPLE_FMT_FLT, in->sample_rate = PLAY_RATE, in->nb_samples = n_in;
            av_channel_layout_default(&in->ch_layout, 2);
            in->pts = L->in_k;
            L->in_k += n_in;
            if (av_frame_get_buffer(in, 0) < 0) continue;
            memcpy(in->data[0], buf, sizeof(f32) * 2 * n_in);
            if (!L->ended) av_buffersrc_add_frame(L->src, in);
            if (last) {
                av_buffersrc_add_frame(L->src, 0);
                L->ended = true;
                while (mic_df_pump(&L->df, true)) {}
            } else {
                mic_df_pump(&L->df, true);
            }
            AVRational tb = av_buffersink_get_time_base(L->sink);
            i64 top = L->S0;
            AcquireSRWLockShared(&p->lock);
            top = L->ready;
            ReleaseSRWLockShared(&p->lock);
            while (av_buffersink_get_frame(L->sink, got) >= 0) {
                i64 S = L->S0 + av_rescale_q(got->pts, tb, AVRational{1, PLAY_RATE});
                if (S >= top) {
                    play_ring_put(L, S, (const f32 *)got->data[0], got->nb_samples);
                    top = S + got->nb_samples;
                }
                av_frame_unref(got);
            }
            ready[li] = top;
        }
        AcquireSRWLockExclusive(&p->lock);
        if (p->gen == gen) {
            p->fed = fed + n;
            for (i32 li = 0; li < p->lane_n; li++) p->lanes[li].ready = ready[li];
        }
        ReleaseSRWLockExclusive(&p->lock);
    }
    av_frame_free(&in);
    av_frame_free(&got);
    free(buf);
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// The output

static void play_limiter_reset(PlayLimiter *m)
{
    *m = {};
    m->g = 1;
}

// n stereo samples limited in place, PLAY_LOOK late: the gain comes down ahead of a peak over the lookahead and
// recovers over ~50 ms, and anything still over the limit is clipped to it.
static void play_limit(PlayLimiter *m, f32 *x, i32 n)
{
    const f32 att = 1 - expf(-5.0f / PLAY_LOOK), rel = 1 - expf(-1.0f / (0.05f * PLAY_RATE));
    for (i32 i = 0; i < n; i++) {
        f32 l = x[i * 2], r = x[i * 2 + 1];
        f32 peak = fabsf(l) > fabsf(r) ? fabsf(l) : fabsf(r);
        f32 req = peak > PLAY_LIMIT ? PLAY_LIMIT / peak : 1;
        i64 at = m->n++;
        while (m->dq_n) { // the lookahead's lowest gain needed, a monotonic queue
            i32 back = (m->dq_head + m->dq_n - 1) % (PLAY_LOOK + 1);
            if (m->dq_req[back] < req) break;
            m->dq_n--;
        }
        i32 slot = (m->dq_head + m->dq_n) % (PLAY_LOOK + 1);
        m->dq_req[slot] = req, m->dq_at[slot] = at, m->dq_n++;
        while (m->dq_at[m->dq_head] <= at - PLAY_LOOK) m->dq_head = (m->dq_head + 1) % (PLAY_LOOK + 1), m->dq_n--;
        f32 want = m->dq_req[m->dq_head];
        m->g += (want - m->g) * (want < m->g ? att : rel);
        i32 d = (i32)(at % PLAY_LOOK) * 2;
        f32 ol = m->delay[d] * m->g, orr = m->delay[d + 1] * m->g;
        m->delay[d] = l, m->delay[d + 1] = r;
        x[i * 2] = ol > PLAY_LIMIT ? PLAY_LIMIT : ol < -PLAY_LIMIT ? -PLAY_LIMIT : ol;
        x[i * 2 + 1] = orr > PLAY_LIMIT ? PLAY_LIMIT : orr < -PLAY_LIMIT ? -PLAY_LIMIT : orr;
    }
}

// n samples of the mix from p->written into `out`, and p->written moved on (the output's thread, or the test's).
// A lane not ready that far gives silence there: the sound never waits.
static void play_mix(Play *p, f32 *out, i32 n)
{
    memset(out, 0, sizeof(f32) * 2 * n);
    AcquireSRWLockShared(&p->lock);
    i64 S = p->written, ready[PLAY_LANES], end = p->end_S;
    for (i32 i = 0; i < p->lane_n; i++) ready[i] = p->lanes[i].ready;
    ReleaseSRWLockShared(&p->lock);
    for (i32 li = 0; li < p->lane_n; li++) {
        PlayLane *L = &p->lanes[li];
        f32 to = L->gain;
        if (to != L->ramp_to) {
            L->ramp_to = to;
            L->ramp_step = (to - L->mix_gain) / PLAY_RAMP;
            L->ramp_left = PLAY_RAMP;
        }
        for (i32 i = 0; i < n; i++) {
            if (L->ramp_left) {
                L->mix_gain += L->ramp_step;
                if (!--L->ramp_left) L->mix_gain = L->ramp_to;
            }
            i64 s = S + i;
            if (s >= ready[li] || s >= end) continue;
            i64 at = (s % PLAY_RING) * 2;
            out[i * 2] += L->ring[at] * L->mix_gain;
            out[i * 2 + 1] += L->ring[at + 1] * L->mix_gain;
        }
    }
    play_limit(&p->lim, out, n);
    AcquireSRWLockExclusive(&p->lock);
    p->written += n;
    ReleaseSRWLockExclusive(&p->lock);
    SetEvent(p->f_wake);
}

static void play_out_close(PlayOut *o)
{
    if (o->ac && o->started) o->ac->Stop();
    if (o->clk) o->clk->Release();
    if (o->rc) o->rc->Release();
    if (o->ac) o->ac->Release();
    if (o->ev) CloseHandle(o->ev);
    *o = {};
}

// The default sound device, shared, 48 kHz stereo float; false when there is none
static bool play_out_open(PlayOut *o)
{
    *o = {};
    IMMDeviceEnumerator *en = 0;
    IMMDevice *dev = 0;
    WAVEFORMATEX fmt = {};
    fmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT, fmt.nChannels = 2, fmt.nSamplesPerSec = PLAY_RATE;
    fmt.wBitsPerSample = 32, fmt.nBlockAlign = 8, fmt.nAvgBytesPerSec = PLAY_RATE * 8;
    o->ev = CreateEventW(0, FALSE, FALSE, 0);
    bool ok = o->ev && SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), 0, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
              SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) &&
              SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, 0, (void **)&o->ac)) &&
              SUCCEEDED(o->ac->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                          AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                              AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                          400000, 0, &fmt, 0)) &&
              SUCCEEDED(o->ac->SetEventHandle(o->ev)) && SUCCEEDED(o->ac->GetBufferSize(&o->frames)) &&
              SUCCEEDED(o->ac->GetService(IID_PPV_ARGS(&o->rc))) &&
              SUCCEEDED(o->ac->GetService(IID_PPV_ARGS(&o->clk))) && SUCCEEDED(o->clk->GetFrequency(&o->freq));
    if (dev) dev->Release();
    if (en) en->Release();
    if (!ok) play_out_close(o);
    return ok;
}

// Whether the picture at the current seek is decoded (or there is none to wait for); under the lock
static bool play_pic_ready_locked(const Play *p)
{
    bool pic = !p->list.vn || p->v_end_gen == p->gen || p->cur_gen == p->gen;
    for (i32 i = 0; i < p->q_n && !pic; i++) pic = p->slots[p->q[i]].gen == p->gen;
    return pic;
}

static DWORD WINAPI play_out_thread(void *arg)
{
    Play *p = (Play *)arg;
    CoInitializeEx(0, COINIT_MULTITHREADED);
    PlayOut &o = p->out;
    // A list with no sound, or a silent test copy's (test_silent), keeps its time by a timer, with no device opened
    bool silent = test_silent(), dev = p->lane_n && !silent && play_out_open(&o);
    if (!dev && p->lane_n)
        log_line("play: %s; a timer keeps the time", silent ? "test copy, silent" : "no sound device");
    f32 *buf = (f32 *)malloc(sizeof(f32) * 2 * PLAY_RATE);
    u32 gen = 0;
    while (!p->quit && buf) {
        if (dev) {
            HANDLE evs[2] = {o.ev, p->o_wake};
            WaitForMultipleObjects(2, evs, FALSE, 10);
        } else WaitForSingleObject(p->o_wake, 5);
        AcquireSRWLockExclusive(&p->lock);
        bool reset = p->gen != gen, run = p->running && p->gen;
        if (reset) {
            gen = p->gen;
            p->base_S = p->written = p->seek_S;
            play_limiter_reset(&p->lim);
        }
        i64 ready = p->lane_n ? INT64_MAX : p->fed;
        for (i32 i = 0; i < p->lane_n; i++) ready = ImMin(ready, p->lanes[i].ready);
        if (p->end_S != INT64_MAX) ready = INT64_MAX;
        // The clock starts once the picture there is decoded too, so a seek's sound doesn't run on ahead of it
        bool pic = play_pic_ready_locked(p);
        i64 written = p->written;
        ReleaseSRWLockExclusive(&p->lock);
        if (!gen) continue;
        if (reset) {
            if (dev) {
                if (o.started) o.ac->Stop();
                o.ac->Reset();
            }
            o.started = false;
            o.fake_pos = o.fake_written = 0;
        }
        // Room in the device's buffer
        u32 pad = 0;
        if (dev) {
            HRESULT hr = o.ac->GetCurrentPadding(&pad);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) { // another device: the time goes on from what was written
                play_out_close(&o);
                dev = play_out_open(&o);
                log_line("play: the sound device went; %s", dev ? "on the new default one" : "a timer keeps the time");
                AcquireSRWLockExclusive(&p->lock);
                p->base_S = p->written;
                ReleaseSRWLockExclusive(&p->lock);
                continue;
            }
        } else {
            i64 pos = o.fake_pos + (o.started ? (play_qpc100() - o.fake_qpc) * PLAY_RATE / 10000000 : 0);
            pad = (u32)ImMax((i64)0, o.fake_written - pos);
        }
        u32 frames = dev ? o.frames : PLAY_DEV_FRAMES;
        i64 room = frames - pad;
        // Stopped, only sound that is ready goes in, so Play starts with the device's buffer full
        if (!o.started && written + room > ready) room = ImMax((i64)0, ready - written);
        if (room > PLAY_RATE) room = PLAY_RATE;
        if (room > 0) {
            BYTE *data = 0;
            if (!dev) {
                play_mix(p, buf, (i32)room);
                o.fake_written += room;
            } else if (SUCCEEDED(o.rc->GetBuffer((UINT32)room, &data))) {
                play_mix(p, (f32 *)data, (i32)room);
                bool heard = !is_test_copy() || (p->audible && sound_in_front());
                o.rc->ReleaseBuffer((UINT32)room, heard ? 0 : AUDCLNT_BUFFERFLAGS_SILENT);
            }
            pad += (u32)room;
        }
        if (run && !o.started && pic && (pad >= frames / 2 || ready == INT64_MAX)) {
            if (dev) o.started = SUCCEEDED(o.ac->Start());
            else o.started = true, o.fake_qpc = play_qpc100();
        } else if (!run && o.started) {
            if (dev) o.ac->Stop();
            else o.fake_pos += (play_qpc100() - o.fake_qpc) * PLAY_RATE / 10000000;
            o.started = false;
        }
        // The clock
        i64 pos = 0, at = play_qpc100();
        if (dev) {
            UINT64 dp = 0, qp = 0;
            if (SUCCEEDED(o.clk->GetPosition(&dp, &qp))) pos = (i64)(dp * PLAY_RATE / o.freq), at = (i64)qp;
        } else {
            pos = o.fake_pos;
            if (o.started) pos += (at - o.fake_qpc) * PLAY_RATE / 10000000;
        }
        AcquireSRWLockExclusive(&p->lock);
        if (p->gen == gen && g_dev && p->clock_runs && o.started) {
            f64 off = fabs((f64)(p->base_S + pos - PLAY_LOOK - p->clock_S) -
                           (f64)(at - p->clock_at) * PLAY_RATE / 10000000) * PLAY_US;
            p->stats.reads++;
            if (off > p->stats.off_us) p->stats.off_us = off;
        }
        if (p->gen == gen) {
            p->clock_S = p->base_S + pos - PLAY_LOOK;
            p->clock_at = at, p->clock_runs = o.started;
        }
        ReleaseSRWLockExclusive(&p->lock);
    }
    play_out_close(&o);
    free(buf);
    CoUninitialize();
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// What the window and the tests call

static void play_show(Play *p);

// Where a list with no picture, or whose gaps play, ends: its end_us, else its last clip's end (under the lock)
static void play_end_t(Play *p)
{
    const PlayList &l = p->list;
    p->end_t = 0;
    for (i32 i = 0; i < l.an; i++)
        if (l.aclips[i].end_us < INT64_MAX / 8 && l.aclips[i].end_us > p->end_t) p->end_t = (f64)l.aclips[i].end_us;
    for (i32 i = 0; l.gaps && i < l.vn; i++)
        if (l.vclips[i].end_us > p->end_t) p->end_t = (f64)l.vclips[i].end_us;
    if (l.gaps && l.end_us) p->end_t = (f64)l.end_us;
}

// A Play of `l`, its picture opened on `ui` (the window's device; 0: none shown). Parked nowhere until play_seek.
// `manual`: no sound device; play_test_pull takes the sound. Any thread may make one; it is drawn once play_show is
// called on the window's (play_open does both).
static Play *play_create(const PlayList &l, ID3D11Device *ui, bool manual = false)
{
    Play *p = (Play *)calloc(1, sizeof(Play));
    if (!p) return 0;
    InitializeSRWLock(&p->lock);
    play_list_copy(&p->list, l);
    p->manual = manual;
    p->rate = 1;
    p->cur = -1;
    p->end_S = INT64_MAX;
    play_end_t(p);
    p->lane_n = l.lane_n;
    for (i32 i = 0; i < p->lane_n; i++) {
        PlayLane *L = &p->lanes[i];
        L->gain = L->mix_gain = L->ramp_to = l.lanes[i].gain;
        L->ring = (f32 *)calloc((size_t)PLAY_RING * 2, sizeof(f32));
    }
    if (ui) {
        p->ui = ui;
        ui->AddRef();
        ui->QueryInterface(IID_PPV_ARGS(&p->ui1));
    }
    play_dev_open(p);
    p->v_wake = CreateEventW(0, FALSE, FALSE, 0);
    p->f_wake = CreateEventW(0, FALSE, FALSE, 0);
    p->o_wake = CreateEventW(0, FALSE, FALSE, 0);
    p->thread[0] = CreateThread(0, 0, play_video_thread, p, 0, 0);
    p->thread[1] = CreateThread(0, 0, play_feed_thread, p, 0, 0);
    if (!manual) p->thread[2] = CreateThread(0, 0, play_out_thread, p, 0, 0);
    return p;
}

// The window's drawing holds its pictures from the decode device (play_render_begin)
static void play_show(Play *p)
{
    for (i32 i = 0; i < COUNT(g_plays); i++)
        if (!g_plays[i]) {
            g_plays[i] = p;
            break;
        }
}

static Play *play_open(const PlayList &l, ID3D11Device *ui, bool manual = false)
{
    Play *p = play_create(l, ui, manual);
    if (p) play_show(p);
    return p;
}

static void play_free(Play *p)
{
    if (!p) return;
    for (i32 i = 0; i < COUNT(g_plays); i++)
        if (g_plays[i] == p) g_plays[i] = 0;
    p->quit = 1;
    SetEvent(p->v_wake);
    SetEvent(p->f_wake);
    SetEvent(p->o_wake);
    for (HANDLE t : p->thread)
        if (t) {
            WaitForSingleObject(t, INFINITE);
            CloseHandle(t);
        }
    for (i32 i = 0; i < p->lane_n; i++) {
        PlayLane *L = &p->lanes[i];
        play_lane_close(L);
        play_lane_graph_free(L, false);
        av_packet_free(&L->pkt);
        av_frame_free(&L->fr);
        free(L->pcm);
        free(L->ring);
    }
    for (PlaySlot &s : p->slots) {
        play_slot_ui_drop(&s);
        play_slot_drop(&s);
    }
    av_buffer_unref(&p->hw);
    if (p->dev) p->dev->Release();
    if (p->ui1) p->ui1->Release();
    if (p->ui) p->ui->Release();
    CloseHandle(p->v_wake);
    CloseHandle(p->f_wake);
    CloseHandle(p->o_wake);
    play_list_free(&p->list);
    free(p);
}

// After a seek to t (under the lock): the frames decoded for the seek before that are at and after t are kept, with
// the frame showing at t, and the picture thread goes on from them; or, with t a little past its newest frame, it
// decodes on to t. Either needs no seek in the file, so a step or a short move on is quick.
static void play_carry(Play *p, u32 old, i64 t)
{
    p->carry = 0;
    p->carry_gen = p->gen;
    if (!old) return;
    i32 f[PLAY_SLOTS + 1], n = 0; // the old seek's frames, in time order
    if (p->cur >= 0 && p->cur_gen == old) f[n++] = p->cur;
    for (i32 i = 0; i < p->q_n; i++)
        if (p->slots[p->q[i]].gen == old) f[n++] = p->q[i];
    i32 at = -1;
    for (i32 i = 0; i < n; i++)
        if (p->slots[f[i]].t <= t + 500) at = i;
    bool ended = p->v_end_gen == old;
    // Covered: a frame shows at t and the next is decoded too (or there are no more)
    if (at >= 0 && (at + 1 < n || (ended && t - p->slots[f[at]].t < 100000))) {
        for (i32 i = at; i < n; i++) p->slots[f[i]].gen = p->gen;
        if (f[at] == p->cur) p->cur_gen = p->gen;
        if (ended) p->v_end_gen = p->gen;
        p->carry = 1;
    } else if (!ended && p->v_last_gen == old && t > p->v_last_t && t - p->v_last_t < 1000000) {
        p->carry = 2;
    }
}

static volatile LONG g_play_closing; // the Plays play_free_later was given that still have threads or files open

static DWORD WINAPI play_free_work(void *arg)
{
    play_free((Play *)arg);
    InterlockedDecrement(&g_play_closing);
    return 0;
}

// As play_free, its threads waited for on a pool thread so the window doesn't. They are told to stop here, so its
// sound ends at once; its files stay open until play_closing_wait says they aren't.
static void play_free_later(Play *p)
{
    if (!p) return;
    for (i32 i = 0; i < COUNT(g_plays); i++)
        if (g_plays[i] == p) g_plays[i] = 0;
    p->quit = 1;
    SetEvent(p->v_wake);
    SetEvent(p->f_wake);
    SetEvent(p->o_wake);
    InterlockedIncrement(&g_play_closing);
    if (!QueueUserWorkItem(play_free_work, p, WT_EXECUTELONGFUNCTION)) play_free_work(p);
}

// Waits up to `ms` for every Play given to play_free_later to have closed its files. Called by the threads that
// delete or move the buffer's files, before they start. False when one is still open then.
static bool play_closing_wait(u32 ms)
{
    u64 until = GetTickCount64() + ms;
    while (InterlockedCompareExchange(&g_play_closing, 0, 0)) {
        if (GetTickCount64() >= until) return false;
        Sleep(10);
    }
    return true;
}

// Parks at list time t: its picture and sound decoded there, ready for Play. `carry`: frames decoded for where it
// was may be kept (play_carry); not after the list changed under them.
static void play_seek(Play *p, i64 t, bool carry = true)
{
    AcquireSRWLockExclusive(&p->lock);
    u32 old = p->gen;
    p->gen++;
    play_carry(p, carry ? old : 0, t);
    // Pictures still queued from before the seek (not carried) never show: their slots go back to the decoder now,
    // as nothing takes them off the queue while paused
    i32 kept = 0;
    for (i32 i = 0; i < p->q_n; i++)
        if (p->slots[p->q[i]].gen == p->gen) p->q[kept++] = p->q[i];
    p->q_n = kept;
    p->seek_t = (f64)t;
    p->seek_S = p->written;
    p->base_S = p->clock_S = p->written;
    p->clock_runs = false;
    p->anchor_n = 0;
    play_anchor_add(p, p->seek_S, (f64)t);
    p->end_S = INT64_MAX;
    p->fed = p->seek_S;
    for (i32 i = 0; i < p->lane_n; i++) p->lanes[i].ready = p->seek_S;
    ReleaseSRWLockExclusive(&p->lock);
    SetEvent(p->v_wake);
    SetEvent(p->f_wake);
}

// Play runs or stops. A test copy's Play is heard when the user started it (sound_by_user), or with `resume` when
// the Play it goes on from was; its window in front too (play_out_thread).
static bool g_play_audible;
static void play_run(Play *p, bool on, bool resume = false)
{
    AcquireSRWLockExclusive(&p->lock);
    // From a parked picture, the next one decoded shows at once (the lead, play_lead_locked)
    p->lead_us = 0;
    if (on && !p->running && p->gen && p->cur >= 0 && p->cur_gen == p->gen && p->q_n &&
        p->slots[p->q[0]].gen == p->gen) {
        f64 lead = p->slots[p->q[0]].t - play_time_at(p, play_heard(p));
        if (lead > 0 && lead <= PLAY_LEAD_MAX_US) p->lead_us = lead, p->lead_at = play_qpc100();
    }
    p->running = on;
    if (on) p->audible = g_play_audible = resume ? g_play_audible : sound_by_user();
    ReleaseSRWLockExclusive(&p->lock);
    SetEvent(p->o_wake); // the clock starts (or stops) now, not at the output's next turn
}

// The list time being heard (shown), and whether the list has ended there
static i64 play_pos(Play *p, bool *ended = 0)
{
    AcquireSRWLockShared(&p->lock);
    i64 S = play_heard(p);
    bool end = S >= p->end_S;
    if (end) S = p->end_S;
    i64 t = (i64)llround(play_time_at(p, S));
    ReleaseSRWLockShared(&p->lock);
    if (ended) *ended = end;
    return t;
}

// The speed (list time played in a second); play goes on from where it is
static void play_set_rate(Play *p, f64 rate)
{
    i64 t = play_pos(p);
    AcquireSRWLockExclusive(&p->lock);
    bool same = p->rate == rate;
    p->rate = rate;
    bool parked = p->gen != 0;
    ReleaseSRWLockExclusive(&p->lock);
    if (!same && parked) play_seek(p, t);
}

static void play_lane_gain(Play *p, i32 lane, f32 gain)
{
    if (lane >= 0 && lane < p->lane_n) p->lanes[lane].gain = gain;
}

// The list replaced by `l`, a longer one with the same lanes (the buffer as it grows); play goes on where it is
static void play_set_list(Play *p, const PlayList &l)
{
    PlayList copy = {};
    play_list_copy(&copy, l);
    AcquireSRWLockExclusive(&p->lock);
    if (copy.lane_n == p->lane_n) {
        play_list_free(&p->list);
        p->list = copy;
        p->list_serial++;
        play_end_t(p);
        copy = {};
    }
    ReleaseSRWLockExclusive(&p->lock);
    play_list_free(&copy);
    SetEvent(p->v_wake);
}

// The list replaced by `l`, with the same lanes (an edit changed): play goes on from where it is, on the new list.
// False, with nothing changed, when the lanes differ.
static bool play_relist(Play *p, const PlayList &l)
{
    if (l.lane_n != p->lane_n) return false;
    i64 t = play_pos(p);
    PlayList copy = {};
    play_list_copy(&copy, l);
    AcquireSRWLockExclusive(&p->lock);
    play_list_free(&p->list);
    p->list = copy;
    p->list_serial++;
    play_end_t(p);
    bool parked = p->gen != 0;
    ReleaseSRWLockExclusive(&p->lock);
    if (parked) play_seek(p, t, false);
    return true;
}

// The video file time (seconds) of list time t: false in a gap in the picture
static bool play_source(Play *p, i64 t, f64 *s)
{
    AcquireSRWLockShared(&p->lock);
    const PlayList &l = p->list;
    i32 i = play_clip_at(l.vclips, l.vn, t);
    bool in = i < l.vn && l.vclips[i].at_us <= t;
    if (in) *s = l.vclips[i].from_s + (t - l.vclips[i].at_us) / 1e6;
    ReleaseSRWLockShared(&p->lock);
    return in;
}

// The picture to show now (0 when there is none yet), its size, and when the next is due (now_us time; 0: none
// waiting); with `keep`, the one before a seek shows until the seek's own is in. The window draws it between
// play_render_begin and play_render_end.
// The picture's lead on the sound now (list time; under the lock): what Play started with, eased back to none
static f64 play_lead_locked(const Play *p)
{
    if (!p->running || p->lead_us <= 0) return 0;
    f64 left = 1 - (play_qpc100() - p->lead_at) / 10.0 / PLAY_LEAD_EASE_US;
    return left > 0 ? p->lead_us * left : 0;
}

// One draw while playing, into the second's stats (under the lock): `took` pictures came off the queue, the last of
// them shown at list time `t` with the clock at `pos`. Fills `line` when a second is up.
static void play_stats_draw(Play *p, i32 took, f64 t, f64 pos, char *line, i32 cap)
{
    PlayStats &st = p->stats;
    i64 now = play_qpc100();
    if (!st.since) st.since = now;
    st.draws++;
    if (took) {
        if (st.run) st.stay[ImMin(st.run, 4u) - 1]++;
        st.run = 1;
        st.shown++;
        st.passed += took - 1;
        f64 d = (pos - t) / p->rate;
        if (d > st.late_us) st.late_us = d;
        if (-d > st.early_us) st.early_us = -d;
    } else if (st.run) st.run++;
    if (now - st.since < 10000000) return;
    snprintf(line, cap, "play: in 1 s %u draws, %u pictures shown, %u passed over; shown for 1/2/3/4+ draws "
             "%u/%u/%u/%u; on up to %.1f ms late, %.1f ms early; %u clock readings, off the line by up to %.2f ms",
             st.draws, st.shown, st.passed, st.stay[0], st.stay[1], st.stay[2], st.stay[3], st.late_us / 1000,
             st.early_us / 1000, st.reads, st.off_us / 1000);
    u32 run = st.run;
    st = {};
    st.since = now, st.run = run;
}

static ID3D11ShaderResourceView *play_picture(Play *p, i32 *w, i32 *h, i64 *due_us = 0, bool keep = false)
{
    char line[320] = "";
    AcquireSRWLockExclusive(&p->lock);
    i64 S = play_heard(p);
    f64 pos = play_time_at(p, S) + play_lead_locked(p);
    bool moved = false;
    i32 took = 0;
    f64 took_t = 0;
    while (p->q_n) {
        PlaySlot &s = p->slots[p->q[0]];
        bool take = s.gen != p->gen ? false : s.t <= pos + PLAY_PICK_US || p->cur < 0 || p->cur_gen != p->gen;
        if (s.gen == p->gen && !take) break;
        if (take) p->cur = p->q[0], p->cur_gen = s.gen, p->shown_n++, took++, took_t = (f64)s.t;
        memmove(p->q, p->q + 1, sizeof(i32) * (p->q_n - 1));
        p->q_n--;
        moved = true;
    }
    if (g_dev && p->running) play_stats_draw(p, took, took_t, pos, line, sizeof line);
    else p->stats = {};
    if (due_us) *due_us = 0;
    if (due_us && p->running) { // the next picture's time; with none decoded yet, soon again
        f64 ahead = p->q_n ? (p->slots[p->q[0]].t - PLAY_PICK_US / 2 - pos) / p->rate : 5000;
        *due_us = now_us() + (ahead > 0 ? (i64)ahead : 0);
    }
    i32 c = p->cur_gen == p->gen || keep ? p->cur : -1; // a picture from before a seek shows only if kept
    ReleaseSRWLockExclusive(&p->lock);
    if (line[0]) log_line("%s", line);
    if (moved) SetEvent(p->v_wake);
    if (c < 0 || !p->ui1) return 0;
    PlaySlot &s = p->slots[c];
    if (!s.handle) return 0;
    if (s.ui_serial != s.serial) {
        play_slot_ui_drop(&s);
        if (FAILED(p->ui1->OpenSharedResource1(s.handle, IID_PPV_ARGS(&s.ui_tex))) ||
            FAILED(s.ui_tex->QueryInterface(IID_PPV_ARGS(&s.ui_km))) ||
            FAILED(p->ui->CreateShaderResourceView(s.ui_tex, 0, &s.ui_srv))) {
            play_slot_ui_drop(&s);
            return 0;
        }
        s.ui_serial = s.serial;
    }
    *w = s.w, *h = s.h;
    return s.ui_srv;
}

// Whether a parked Play is ready to start at once: the picture at its seek is decoded and every lane's sound is in
// for the output's first buffer
static bool play_ready(Play *p)
{
    AcquireSRWLockShared(&p->lock);
    bool pic = play_pic_ready_locked(p);
    bool snd = true;
    for (i32 i = 0; i < p->lane_n; i++) snd = snd && p->lanes[i].ready - p->written >= PLAY_DEV_FRAMES;
    bool on = p->gen && pic && (snd || p->end_S != INT64_MAX);
    ReleaseSRWLockShared(&p->lock);
    return on;
}

// Pictures shown so far
static u32 play_frames(Play *p)
{
    AcquireSRWLockShared(&p->lock);
    u32 n = p->shown_n;
    ReleaseSRWLockShared(&p->lock);
    return n;
}

// The list time of the picture shown (0: none)
static i64 play_shown_t(Play *p)
{
    AcquireSRWLockShared(&p->lock);
    i64 t = p->cur >= 0 && p->cur_gen == p->gen ? p->slots[p->cur].t : 0;
    ReleaseSRWLockShared(&p->lock);
    return t;
}

static bool play_running(Play *p)
{
    AcquireSRWLockShared(&p->lock);
    bool on = p->running;
    ReleaseSRWLockShared(&p->lock);
    return on;
}

// Whether the picture where it was last moved to is in (or there is none to come)
static bool play_settled(Play *p)
{
    AcquireSRWLockShared(&p->lock);
    bool ok = p->gen && (p->cur_gen == p->gen || p->v_end_gen == p->gen);
    ReleaseSRWLockShared(&p->lock);
    return ok;
}

// Around the window's drawing: the pictures shown are held from the decode device meanwhile
static void play_render_begin()
{
    for (Play *p : g_plays) {
        if (!p || p->cur < 0) continue;
        PlaySlot &s = p->slots[p->cur];
        s.ui_held = s.ui_km && s.ui_serial == s.serial && SUCCEEDED(s.ui_km->AcquireSync(0, 100));
    }
}

static void play_render_end()
{
    for (Play *p : g_plays) {
        if (!p) continue;
        for (PlaySlot &s : p->slots)
            if (s.ui_held) s.ui_km->ReleaseSync(0), s.ui_held = false;
    }
}

// The tests' output: n samples of the mix, once the feed has them (or the list has ended)
static void play_test_pull(Play *p, f32 *out, i32 n)
{
    for (i32 tries = 0; tries < 20000; tries++) {
        AcquireSRWLockExclusive(&p->lock);
        if (p->mix_gen != p->gen) p->mix_gen = p->gen, play_limiter_reset(&p->lim);
        bool ok = p->end_S != INT64_MAX && p->fed >= p->end_S;
        i64 want = p->written + n;
        if (!ok) {
            ok = p->lane_n ? true : p->fed >= want;
            for (i32 i = 0; i < p->lane_n; i++) ok = ok && p->lanes[i].ready >= want;
        }
        ReleaseSRWLockExclusive(&p->lock);
        if (ok) break;
        Sleep(1);
    }
    play_mix(p, out, n);
    AcquireSRWLockExclusive(&p->lock);
    p->clock_S = p->written - PLAY_LOOK;
    p->clock_runs = false;
    ReleaseSRWLockExclusive(&p->lock);
}

// The tests' picture: the list time of the frame shown now, once the frames after now have been decoded (-1: none)
static i64 play_test_shown(Play *p)
{
    for (i32 tries = 0; tries < 20000; tries++) {
        AcquireSRWLockShared(&p->lock);
        f64 pos = play_time_at(p, play_heard(p));
        bool ok = p->v_end_gen == p->gen;
        for (i32 i = 0; i < p->q_n && !ok; i++)
            ok = p->slots[p->q[i]].gen == p->gen && p->slots[p->q[i]].t > pos + PLAY_PICK_US;
        ok = ok || (p->q_n == PLAY_SLOTS - (p->cur >= 0));
        ReleaseSRWLockShared(&p->lock);
        if (ok) break;
        Sleep(1);
    }
    i32 w, h;
    play_picture(p, &w, &h);
    AcquireSRWLockShared(&p->lock);
    i64 t = p->cur >= 0 && p->cur_gen == p->gen ? p->slots[p->cur].t : -1;
    ReleaseSRWLockShared(&p->lock);
    return t;
}
