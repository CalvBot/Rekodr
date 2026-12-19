// Webcam: the camera the player picks, recorded into the buffer beside the screen (Options > Recording; off by
// default), and a small live picture in Options while that row is on screen.
//
// FFmpeg's libraries read the camera through DirectShow (libavdevice's dshow) in this process. One filter graph
// splits the camera's frames: while recording, one branch goes through an H.264 encoder into 2 s segments in the
// video's format; the other is the small picture. For the Options picture alone only the picture branch runs. The
// camera is open only while one of the two is wanted, and recording follows the screen's recording switch. It's closed
// while the PC is locked or another account is on screen (keep.cpp, away_mics).
//
// On-disk format, as recorder.cpp's video (the pruner and buffer_read_cam read it the same way):
//   <buffer>\cam\<run>\v_00000.mkv ...   list.csv, anchor.txt (now_us() as frame 0 leaves the graph), size.txt
//
// The camera is recorded by the recorder role (`rekodr.exe record`, record.cpp), so it goes on when main ends: its
// worker owns the capture, on a thread of its own per opening. Main and the worker share g_cam, a named mapping of
// the home under a named mutex: main writes what's wanted every frame (webcam_tick) and reads back what the worker
// is doing and the Options picture.

enum { CAM_PW = 256, CAM_PH = 144, CAM_FPS = 30, CAM_MAX_DEVICES = 16, CAM_NAME = 128 };

struct CamWant {
    bool record;
    char device[CAM_NAME]; // "" = the first camera
    Path buffer_dir;
    i32  vendor;           // the H.264 encoder's Vendor
};

struct CamShared {
    CamWant want;
    volatile LONG64 preview_tick; // GetTickCount64 when Options last drew the picture
    volatile LONG   list_now;     // Options wants the camera list read again
    // The worker's, read by main
    char devices[CAM_MAX_DEVICES][CAM_NAME];
    i32  device_count;
    bool devices_known;
    bool open;            // the camera is open
    bool recording;       // and segments are being written
    wchar_t run[64];      // the run folder being written; the pruner leaves it alone
    char error[256];      // why it isn't working; empty while it is
    u32  pic[CAM_PW * CAM_PH];
    u64  pic_seq;         // counts pictures; 0 = none since the camera opened
};
static CamShared *g_cam;
static struct {
    HANDLE map, mutex;
    HANDLE wake;         // auto-reset, named: main wakes the worker
    HANDLE stop, thread; // the worker's, in the recorder
} g_camh;

static void cam_lock() { WaitForSingleObject(g_camh.mutex, INFINITE); }
static void cam_unlock() { ReleaseMutex(g_camh.mutex); }

// Maps g_cam: the home's (`shared`), or one of this process's own (the tests).
static bool cam_attach(bool shared)
{
    if (g_cam) return true;
    wchar_t map[64] = L"", mutex[64] = L"", wake[64] = L"";
    if (shared) {
        wchar_t home[16] = L"";
        if (u32 h = test_home_hash()) swprintf(home, COUNT(home), L".%08x", h);
        swprintf(map, COUNT(map), L"Local\\rekodr.cam%s", home);
        swprintf(mutex, COUNT(mutex), L"Local\\rekodr.cam.lock%s", home);
        swprintf(wake, COUNT(wake), L"Local\\rekodr.cam.wake%s", home);
    }
    g_camh.map = CreateFileMappingW(INVALID_HANDLE_VALUE, 0, PAGE_READWRITE, 0, sizeof(CamShared), shared ? map : 0);
    g_camh.mutex = CreateMutexW(0, FALSE, shared ? mutex : 0);
    g_camh.wake = CreateEventW(0, FALSE, FALSE, shared ? wake : 0);
    void *view = g_camh.map ? MapViewOfFile(g_camh.map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(CamShared)) : 0;
    if (!view || !g_camh.mutex || !g_camh.wake) {
        log_line("webcam: couldn't share its state (%lu)", GetLastError());
        return false;
    }
    g_cam = (CamShared *)view; // a new mapping is all zeros
    return true;
}

// The H.264 encoder and its settings for the camera: small, steady quality, a keyframe every segment.
static const char *cam_encoder(i32 vendor, char *opts, i32 cap)
{
    const char *name, *o;
    switch (vendor) {
    case VENDOR_NVENC: name = "h264_nvenc"; o = "preset=p4 rc=vbr cq=26 b=0 maxrate=4M bufsize=8M"; break;
    case VENDOR_AMF: name = "h264_amf"; o = "quality=balanced rc=vbr_peak b=3M maxrate=4M bufsize=8M"; break;
    case VENDOR_QSV: name = "h264_qsv"; o = "preset=faster global_quality=26 b=3M maxrate=4M bufsize=8M"; break;
    default: name = "libx264"; o = "preset=veryfast crf=24 maxrate=4M bufsize=8M sc_threshold=0"; break;
    }
    snprintf(opts, cap, "%s bf=0 g=%d", o, CAM_FPS * SEGMENT_SECS);
    return name;
}

// The graph from the camera's frames ([in]) to the recording ([rec], when recording) and the picture ([pic], raw
// BGRA, CAM_PW x CAM_PH, 10 a second).
static void cam_graph(bool record, char *out, i32 cap)
{
    char pic[160];
    snprintf(pic, sizeof pic, "fps=10,scale=%d:%d:force_original_aspect_ratio=decrease,pad=%d:%d:-1:-1,format=bgra",
             CAM_PW, CAM_PH, CAM_PW, CAM_PH);
    if (record)
        snprintf(out, cap,
                 "[in]setpts=PTS-STARTPTS,scale=w=-2:h='min(720,ih)',fps=%d,format=nv12,split=2[rec][p];[p]%s[pic]",
                 CAM_FPS, pic);
    else snprintf(out, cap, "[in]%s[pic]", pic);
}

struct CamRun {
    HANDLE thread;
    volatile LONG stop;   // set by the worker: finish and end
    volatile LONG ended;  // set by the thread when it has ended, on its own or asked
    char   format[16];    // the input: "dshow", or "lavfi" in the tests
    char   url[CAM_NAME + 8];
    bool   record;
    i32    vendor;
    Path   run_dir;       // recording: where the segments go; else empty
    char   error[256];    // why it ended on its own
    i64    frames;        // frames encoded
};

// A small file in the run's folder. A run without its anchor.txt is skipped by every reader, so a failure is logged.
static void cam_write_small(const Path &dir, const wchar_t *name, const char *text)
{
    if (!write_whole_file(path_join(dir, name).s, text))
        log_line("webcam: couldn't write %ls (%d)", name, (int)GetLastError());
}

struct CamCapture {
    AVFormatContext *ic, *oc;
    AVCodecContext  *dec, *enc;
    AVFilterGraph   *graph;
    AVFilterContext *src, *rec, *pic;
    AVPacket        *pkt;
    AVFrame         *frame;
    i32              stream;
    bool             header;
};

static bool cam_fail(CamRun *r, const char *what, int e)
{
    char b[AV_ERROR_MAX_STRING_SIZE];
    snprintf(r->error, sizeof r->error, "%s: %s", what, media_err(e, b));
    return false;
}

// The graph, from the camera's first frame.
static bool cam_build_graph(CamRun *r, CamCapture *c, const AVFrame *f)
{
    AVStream *st = c->ic->streams[c->stream];
    c->graph = avfilter_graph_alloc();
    if (!c->graph) return cam_fail(r, "the camera's graph", AVERROR(ENOMEM));
    char args[256], text[512];
    AVRational sar = f->sample_aspect_ratio;
    snprintf(args, sizeof args, "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d", f->width, f->height,
             f->format, st->time_base.num, st->time_base.den, sar.num ? sar.num : 1, sar.den ? sar.den : 1);
    int e = avfilter_graph_create_filter(&c->src, avfilter_get_by_name("buffer"), "in", args, 0, c->graph);
    if (e >= 0) e = avfilter_graph_create_filter(&c->pic, avfilter_get_by_name("buffersink"), "pic", 0, 0, c->graph);
    if (e >= 0 && r->record)
        e = avfilter_graph_create_filter(&c->rec, avfilter_get_by_name("buffersink"), "rec", 0, 0, c->graph);
    if (e < 0) return cam_fail(r, "the camera's graph", e);
    cam_graph(r->record, text, sizeof text);
    AVFilterInOut *ins = 0, *outs = 0;
    e = avfilter_graph_parse_ptr(c->graph, text, &ins, &outs, 0);
    for (AVFilterInOut *p = ins; p && e >= 0; p = p->next) e = avfilter_link(c->src, 0, p->filter_ctx, p->pad_idx);
    for (AVFilterInOut *p = outs; p && e >= 0; p = p->next)
        e = avfilter_link(p->filter_ctx, p->pad_idx, !strcmp(p->name, "rec") ? c->rec : c->pic, 0);
    avfilter_inout_free(&ins);
    avfilter_inout_free(&outs);
    if (e >= 0) e = avfilter_graph_config(c->graph, 0);
    return e >= 0 || cam_fail(r, "the camera's graph", e);
}

static bool cam_open_encoder(CamRun *r, CamCapture *c, i32 vendor)
{
    char opts[256];
    const char *name = cam_encoder(vendor, opts, sizeof opts);
    const AVCodec *codec = avcodec_find_encoder_by_name(name);
    if (!codec) return cam_fail(r, name, AVERROR_ENCODER_NOT_FOUND);
    c->enc = avcodec_alloc_context3(codec);
    if (!c->enc) return cam_fail(r, name, AVERROR(ENOMEM));
    c->enc->width = av_buffersink_get_w(c->rec);
    c->enc->height = av_buffersink_get_h(c->rec);
    c->enc->pix_fmt = (AVPixelFormat)av_buffersink_get_format(c->rec);
    c->enc->sample_aspect_ratio = av_buffersink_get_sample_aspect_ratio(c->rec);
    c->enc->time_base = av_buffersink_get_time_base(c->rec);
    c->enc->framerate = {CAM_FPS, 1};
    if (c->oc->oformat->flags & AVFMT_GLOBALHEADER) c->enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    AVDictionary *d = 0;
    av_dict_parse_string(&d, opts, "=", " ", 0);
    int e = avcodec_open2(c->enc, codec, &d);
    av_dict_free(&d);
    if (e < 0) {
        avcodec_free_context(&c->enc);
        return cam_fail(r, name, e);
    }
    return true;
}

// The encoder, the stream and the segment muxer's header, from the graph's [rec]. A GPU encoder that won't open
// (a busy NVENC, say) gives way to the CPU's.
static bool cam_start_output(CamRun *r, CamCapture *c)
{
    char list[MAX_PATH * 3], pattern[MAX_PATH * 3];
    wide_to_utf8(path_join(r->run_dir, L"list.csv").s, list, sizeof list);
    wide_to_utf8(path_join(r->run_dir, L"v_%05d.mkv").s, pattern, sizeof pattern);
    int e = avformat_alloc_output_context2(&c->oc, 0, "segment", pattern);
    if (e < 0) return cam_fail(r, "the camera's files", e);
    if (!cam_open_encoder(r, c, r->vendor)) {
        if (r->vendor == VENDOR_CPU) return false;
        log_line("webcam: %s; recording on the CPU", r->error);
        if (!cam_open_encoder(r, c, VENDOR_CPU)) return false;
    }
    AVStream *st = avformat_new_stream(c->oc, 0);
    if (!st) return cam_fail(r, "the camera's files", AVERROR(ENOMEM));
    e = avcodec_parameters_from_context(st->codecpar, c->enc);
    st->time_base = c->enc->time_base;
    st->avg_frame_rate = c->enc->framerate;
    if (e >= 0) e = seg_write_header(c->oc, SEGMENT_SECS, list, true);
    if (e < 0) return cam_fail(r, "the camera's files", e);
    c->header = true;
    char text[32];
    snprintf(text, sizeof text, "%d %d", c->enc->width, c->enc->height); // saves fit a later run of another size in
    cam_write_small(r->run_dir, L"size.txt", text);
    return true;
}

// Writes out what the encoder has made.
static bool cam_drain_encoder(CamRun *r, CamCapture *c)
{
    for (;;) {
        int e = avcodec_receive_packet(c->enc, c->pkt);
        if (e == AVERROR(EAGAIN) || e == AVERROR_EOF) return true;
        if (e < 0) return cam_fail(r, "encoding the camera", e);
        av_packet_rescale_ts(c->pkt, c->enc->time_base, c->oc->streams[0]->time_base);
        c->pkt->stream_index = 0;
        e = av_interleaved_write_frame(c->oc, c->pkt);
        if (e < 0) return cam_fail(r, "writing the camera", e);
    }
}

// Takes what the graph has ready: pictures to g_cam, frames to the encoder (0 frames at the end).
static bool cam_drain_graph(CamRun *r, CamCapture *c)
{
    for (;;) {
        int e = av_buffersink_get_frame(c->pic, c->frame);
        if (e < 0) break;
        cam_lock();
        for (i32 y = 0; y < CAM_PH && y < c->frame->height; y++)
            memcpy(g_cam->pic + y * CAM_PW, c->frame->data[0] + (i64)y * c->frame->linesize[0], CAM_PW * 4);
        g_cam->pic_seq++;
        g_cam->error[0] = 0;
        cam_unlock();
        av_frame_unref(c->frame);
    }
    while (c->rec) {
        int e = av_buffersink_get_frame(c->rec, c->frame);
        if (e == AVERROR(EAGAIN) || e == AVERROR_EOF) break;
        if (e < 0) return cam_fail(r, "the camera's graph", e);
        if (!c->header) {
            char text[32];
            snprintf(text, sizeof text, "%lld", (long long)now_us()); // frame 0 leaving the graph
            if (!cam_start_output(r, c)) return false;
            cam_write_small(r->run_dir, L"anchor.txt", text);
        }
        c->frame->pict_type = AV_PICTURE_TYPE_NONE;
        e = avcodec_send_frame(c->enc, c->frame);
        av_frame_unref(c->frame);
        if (e < 0) return cam_fail(r, "encoding the camera", e);
        r->frames++;
        if (!cam_drain_encoder(r, c)) return false;
    }
    return true;
}

// Decodes a packet (0 = the end) into the graph.
static bool cam_decode(CamRun *r, CamCapture *c, AVPacket *p)
{
    int e = avcodec_send_packet(c->dec, p);
    if (e < 0 && e != AVERROR_EOF) return true; // a damaged frame from the camera is skipped
    for (;;) {
        e = avcodec_receive_frame(c->dec, c->frame);
        if (e == AVERROR(EAGAIN) || e == AVERROR_EOF) break;
        if (e < 0) return cam_fail(r, "decoding the camera", e);
        if (!c->graph && !cam_build_graph(r, c, c->frame)) return false;
        e = av_buffersrc_add_frame(c->src, c->frame);
        if (e < 0) return cam_fail(r, "the camera's graph", e);
        if (!cam_drain_graph(r, c)) return false;
    }
    if (!p && c->graph) {
        av_buffersrc_add_frame(c->src, 0);
        if (!cam_drain_graph(r, c)) return false;
    }
    return true;
}

static bool cam_capture(CamRun *r, CamCapture *c)
{
    c->pkt = av_packet_alloc();
    c->frame = av_frame_alloc();
    c->ic = avformat_alloc_context();
    if (!c->pkt || !c->frame || !c->ic) return cam_fail(r, "the camera", AVERROR(ENOMEM));
    c->ic->flags |= AVFMT_FLAG_NONBLOCK; // so a stop is seen while the camera sends nothing
    AVDictionary *d = 0;
    if (!strcmp(r->format, "dshow")) av_dict_set(&d, "rtbufsize", "64M", 0);
    int e = avformat_open_input(&c->ic, r->url, av_find_input_format(r->format), &d);
    av_dict_free(&d);
    if (e < 0) return cam_fail(r, "opening the camera", e);
    e = avformat_find_stream_info(c->ic, 0);
    if (e >= 0) e = c->stream = av_find_best_stream(c->ic, AVMEDIA_TYPE_VIDEO, -1, -1, 0, 0);
    if (e < 0) return cam_fail(r, "reading the camera", e);
    const AVCodecParameters *cp = c->ic->streams[c->stream]->codecpar;
    const AVCodec *codec = avcodec_find_decoder(cp->codec_id);
    c->dec = codec ? avcodec_alloc_context3(codec) : 0;
    if (!c->dec) return cam_fail(r, "the camera's format", AVERROR_DECODER_NOT_FOUND);
    e = avcodec_parameters_to_context(c->dec, cp);
    c->dec->pkt_timebase = c->ic->streams[c->stream]->time_base;
    if (e >= 0) e = avcodec_open2(c->dec, codec, 0);
    if (e < 0) return cam_fail(r, "the camera's format", e);
    while (!r->stop) {
        e = av_read_frame(c->ic, c->pkt);
        if (e == AVERROR(EAGAIN)) {
            Sleep(5);
            continue;
        }
        if (e < 0) return cam_fail(r, "the camera stopped", e);
        bool ok = c->pkt->stream_index != c->stream || cam_decode(r, c, c->pkt);
        av_packet_unref(c->pkt);
        if (!ok) return false;
    }
    if (!cam_decode(r, c, 0)) return false;
    if (c->header) {
        e = avcodec_send_frame(c->enc, 0);
        if (e < 0) return cam_fail(r, "encoding the camera", e);
        if (!cam_drain_encoder(r, c)) return false;
    }
    return true;
}

static DWORD WINAPI cam_thread_capture(void *arg)
{
    CamRun *r = (CamRun *)arg;
    static CamCapture c; // one run at a time
    c = {};
    bool ok = cam_capture(r, &c);
    if (c.header) {
        int e = av_write_trailer(c.oc);
        if (e < 0 && ok) ok = cam_fail(r, "finishing the camera's files", e);
    }
    if (!ok && !r->error[0]) str_set(r->error, "it may be in use");
    avfilter_graph_free(&c.graph);
    avcodec_free_context(&c.enc);
    avcodec_free_context(&c.dec);
    avformat_close_input(&c.ic);
    avformat_free_context(c.oc);
    av_packet_free(&c.pkt);
    av_frame_free(&c.frame);
    if (r->stop && ok) r->error[0] = 0;
    InterlockedExchange(&r->ended, 1);
    return 0;
}

// Reads the camera list (no camera is opened for it): DirectShow's video inputs, by the name they show.
static void cam_list()
{
    media_init();
    static char found[CAM_MAX_DEVICES][CAM_NAME];
    i32 n = 0;
    AVDeviceInfoList *l = 0;
    const AVInputFormat *f = av_find_input_format("dshow");
    if (f && avdevice_list_input_sources(f, 0, 0, &l) >= 0) {
        for (i32 i = 0; i < l->nb_devices && n < CAM_MAX_DEVICES; i++) {
            const AVDeviceInfo *d = l->devices[i];
            bool video = false;
            for (i32 t = 0; t < d->nb_media_types; t++) video |= d->media_types[t] == AVMEDIA_TYPE_VIDEO;
            const char *name =
                d->device_description && d->device_description[0] ? d->device_description : d->device_name;
            if (!video || !name || strlen(name) >= CAM_NAME) continue;
            str_set(found[n++], name);
        }
    }
    avdevice_free_list_devices(&l);
    cam_lock();
    memcpy(g_cam->devices, found, sizeof found);
    g_cam->device_count = n;
    g_cam->devices_known = true;
    cam_unlock();
    log_line("webcam: %d camera%s found", n, n == 1 ? "" : "s");
}

static LPTHREAD_START_ROUTINE g_cam_capture = cam_thread_capture; // the tests put a camera that hangs here

// Opens the camera: `format` and `url` name the input ("dshow", "video=<name>").
static bool cam_open(CamRun *r, const char *format, const char *url, bool record, i32 vendor, const Path &buffer_dir,
                     wchar_t *run)
{
    *r = {};
    media_init();
    if (!video_source_allowed(strcmp(format, "lavfi") ? format : url)) return cam_fail(r, "a test copy opens no camera", AVERROR(EPERM));
    str_set(r->format, format);
    str_set(r->url, url);
    r->record = record;
    r->vendor = vendor;
    run[0] = 0;
    if (record) {
        run_name(run, 64);
        r->run_dir = path_join(path_join(buffer_dir, L"cam"), run);
        i32 made = SHCreateDirectoryExW(0, r->run_dir.s, 0);
        if (made != ERROR_SUCCESS && made != ERROR_ALREADY_EXISTS) {
            log_line("webcam: couldn't create its buffer folder (%d)", made);
            return false;
        }
    }
    r->thread = thread_start(g_cam_capture, r);
    if (!r->thread) return false;
    log_line("webcam: %s opened%s", url, record ? ", recording" : " for the Options picture");
    return true;
}

// Ends the run, waiting up to wait_ms for its thread. False when the thread is still going (a camera's driver can
// keep a call forever): it still uses `r`, so nothing else may until a later call returns true.
static u32 g_cam_close_ms = 10000;
static bool cam_close(CamRun *r, u32 wait_ms)
{
    InterlockedExchange(&r->stop, 1);
    if (r->thread) {
        if (WaitForSingleObject(r->thread, wait_ms) != WAIT_OBJECT_0) return false;
        CloseHandle(r->thread);
    }
    *r = {};
    return true;
}

// The buffer folder moving (bufmove.cpp): while g_buffer_hold is set the webcam writes nothing, and once its file is
// closed the worker puts the hold's number in g_cam_held, which the recorder's "held" waits for (rr_held).
static volatile LONG g_cam_held;

// The worker ended with a run's thread still going: the recorder then ends without waiting for it (record.cpp)
static volatile LONG g_cam_hung;

// Whether the webcam records into the buffer: it's open, recording is wanted, there's a folder, and no hold.
static bool cam_records(bool open, const CamWant &w, LONG hold)
{
    return open && w.record && w.buffer_dir.s[0] && !hold;
}

static DWORD WINAPI cam_thread(void *)
{
    static CamRun r;
    bool running = false, running_record = false;
    bool hung = false; // the last run was told to stop and its thread hasn't: nothing opens until it has
    char running_dev[CAM_NAME] = "";
    Path running_buffer = {};
    wchar_t run[64] = L"";
    i64 run_zero = 0; // the clock when the run started (clock_moved)
    u64 retry_at = 0;
    for (;;) {
        CamWant w;
        cam_lock();
        w = g_cam->want;
        bool known = g_cam->devices_known;
        cam_unlock();
        u64 now = GetTickCount64();
        bool preview = now - (u64)g_cam->preview_tick < 1500;
        if (away_mics()) w.record = preview = false; // nobody of this account at the PC (keep.cpp): the camera closes
        if (InterlockedExchange(&g_cam->list_now, 0) || ((w.record || preview) && !w.device[0] && !known)) cam_list();
        char dev[CAM_NAME];
        cam_lock();
        str_set(dev, w.device[0] ? w.device : g_cam->device_count ? g_cam->devices[0] : "");
        cam_unlock();
        bool want_open = dev[0] && (w.record || preview);
        LONG hold = InterlockedCompareExchange(&g_buffer_hold, 0, 0);
        bool want_record = cam_records(want_open, w, hold);

        if (hung && cam_close(&r, 0)) {
            hung = false;
            log_line("webcam: the camera that didn't stop has stopped");
            cam_lock();
            g_cam->error[0] = 0;
            cam_unlock();
        }
        if (running) {
            bool exited = r.ended != 0;
            // The clock caught up after a sleep or a pause: the run's frames are on the old one, so a new run starts
            bool moved = running_record && clock_moved(run_zero);
            if (moved) log_line("webcam: the clock moved (a sleep or a pause): a new run");
            if (exited || moved || !want_open || want_record != running_record || strcmp(dev, running_dev) ||
                (want_record && wcscmp(w.buffer_dir.s, running_buffer.s))) {
                char last[256];
                str_set(last, r.error);
                hung = !cam_close(&r, g_cam_close_ms);
                running = false;
                if (hung) log_line("webcam: the camera didn't stop: it opens again once it has");
                if (exited) {
                    log_line("webcam: stopped: %s", last[0] ? last : "(nothing said)");
                    cam_lock();
                    snprintf(g_cam->error, sizeof g_cam->error, "The camera stopped: %s",
                             last[0] ? last : "it may be in use");
                    cam_unlock();
                    retry_at = now + 10000;
                } else if (!hung) {
                    log_line("webcam: closed");
                }
            }
        }
        if (!running && !hung && want_open && now >= retry_at) {
            char url[CAM_NAME + 8];
            snprintf(url, sizeof url, "video=%s", dev);
            if (cam_open(&r, "dshow", url, want_record, w.vendor, w.buffer_dir, run)) {
                running = true;
                running_record = want_record;
                str_set(running_dev, dev);
                running_buffer = w.buffer_dir;
                run_zero = clock_zero_us();
            } else {
                retry_at = now + 10000;
            }
        }
        bool writing = (running || hung) && running_record; // a hung run may still have its file open
        InterlockedExchange(&g_cam_held, writing ? 0 : hold);
        cam_lock();
        g_cam->open = running;
        g_cam->recording = running && running_record;
        wcscpy_s(g_cam->run, writing ? run : L"");
        if (!running) g_cam->pic_seq = 0;
        if (w.record && known && !dev[0]) str_set(g_cam->error, "No camera found");
        else if (hung && want_open) str_set(g_cam->error, "The camera isn't answering");
        else if (!want_open && !w.record) g_cam->error[0] = 0;
        cam_unlock();

        HANDLE waits[2] = {g_camh.stop, g_camh.wake};
        if (WaitForMultipleObjects(2, waits, FALSE, 250) == WAIT_OBJECT_0) break;
    }
    if (running || hung) hung = !cam_close(&r, hung ? 0 : g_cam_close_ms);
    if (hung) log_line("webcam: the camera didn't stop: the recorder quits without it");
    InterlockedExchange(&g_cam_hung, hung);
    return 0;
}

// The recorder role starts the worker with its capture, and stops it when it quits.
static void cam_worker_start()
{
    if (is_test_copy()) return; // a test copy never opens a camera
    if (!cam_attach(true) || g_camh.thread) return;
    g_camh.stop = CreateEventW(0, TRUE, FALSE, 0);
    g_camh.thread = thread_start(cam_thread, 0);
}

// The worker looks now, not within a quarter of a second
static void cam_worker_wake()
{
    if (g_camh.thread) SetEvent(g_camh.wake);
}

static void cam_worker_stop()
{
    if (!g_camh.thread) return;
    SetEvent(g_camh.stop);
    // The worker itself can hang too, reading the camera list
    if (WaitForSingleObject(g_camh.thread, 12000) != WAIT_OBJECT_0) InterlockedExchange(&g_cam_hung, 1);
    CloseHandle(g_camh.thread);
    g_camh.thread = 0;
    cam_lock();
    g_cam->open = g_cam->recording = false;
    g_cam->run[0] = 0;
    g_cam->pic_seq = 0;
    cam_unlock();
}

// ---------------------------------------------------------------------------------------------------------------
// Main's side

static struct {
    ID3D11ShaderResourceView *srv; // the Options picture
    u64 seq;
} g_cam_ui;

static void webcam_start() { cam_attach(true); }

static void webcam_stop()
{
    gpu_release(g_cam_ui.srv);
    g_cam_ui = {};
}

// What the worker should be doing, from the settings and the recording switch; it's woken when that changes.
static void webcam_tick()
{
    if (!g_cam) return;
    const Config &c = g_app.config;
    const Recorder &rec = g_app.recorder;
    CamWant w = {};
    // H.264 on the encoder the screen uses when it can make H.264, else the first that can, else the CPU
    w.vendor = VENDOR_CPU;
    u8 ok = rec_cpu_only() ? 0 : rec.encoders_ok[0]; // it runs in the recorder, and would end it too
    if (ok & (1u << rec.vendor)) w.vendor = rec.vendor;
    else
        for (i32 v = 0; v < VENDOR_COUNT; v++)
            if (ok & (1u << v)) { w.vendor = v; break; }
    w.record = c.cam_on && keep_on() && rec.encoders_known; // not while recording is off (keep.cpp)
    str_set(w.device, c.cam_device.s);
    w.buffer_dir = c.buffer_dir;
    bool changed;
    cam_lock();
    changed = memcmp(&w, &g_cam->want, sizeof w) != 0;
    if (changed) g_cam->want = w;
    cam_unlock();
    if (changed) SetEvent(g_camh.wake);
}

// The camera stops recording until the next webcam_tick: main is gone and Rekodr records games only (record.cpp)
static void webcam_stop_alone()
{
    if (!g_cam) return;
    cam_lock();
    bool changed = g_cam->want.record;
    g_cam->want.record = false;
    cam_unlock();
    if (changed) SetEvent(g_camh.wake);
}

// The cameras found; false until they've been looked for.
static bool webcam_devices(char (*out)[128], i32 cap, i32 *n)
{
    *n = 0;
    if (!g_cam) return false;
    cam_lock();
    *n = g_cam->device_count < cap ? g_cam->device_count : cap;
    memcpy(out, g_cam->devices, (size_t)*n * CAM_NAME);
    bool known = g_cam->devices_known;
    cam_unlock();
    return known;
}

static void webcam_list_again()
{
    if (!g_cam) return;
    InterlockedExchange(&g_cam->list_now, 1);
    SetEvent(g_camh.wake);
}

static bool webcam_recording()
{
    if (!g_cam) return false;
    cam_lock();
    bool r = g_cam->recording;
    cam_unlock();
    return r;
}

static void webcam_error(char *out, i32 cap)
{
    out[0] = 0;
    if (!g_cam) return;
    cam_lock();
    snprintf(out, cap, "%s", g_cam->error);
    cam_unlock();
}

// The run being written; the pruner, in the recorder, leaves it alone.
static void webcam_run(wchar_t *out, i32 cap)
{
    out[0] = 0;
    if (!g_cam) return;
    cam_lock();
    swprintf(out, cap, L"%s", g_cam->run);
    cam_unlock();
}

// The live picture for Options, CAM_PW x CAM_PH; 0 until the camera sends one. Calling it is what keeps the camera
// open for the picture, so Options calls it only while the row is on screen.
static ID3D11ShaderResourceView *webcam_picture()
{
    if (!g_cam) return 0;
    u64 now = GetTickCount64();
    if (now - (u64)InterlockedExchange64(&g_cam->preview_tick, (LONG64)now) > 1500) SetEvent(g_camh.wake); // just shown
    ui_wake(100);
    static u32 px[CAM_PW * CAM_PH];
    bool fresh = false;
    cam_lock();
    u64 seq = g_cam->pic_seq;
    if (seq && seq != g_cam_ui.seq) {
        memcpy(px, g_cam->pic, sizeof px);
        fresh = true;
    }
    cam_unlock();
    if (!seq && g_cam_ui.srv) {
        gpu_release(g_cam_ui.srv);
        g_cam_ui.srv = 0;
    }
    if (fresh) {
        for (u32 &p : px) p |= 0xff000000u; // opaque, whatever the camera's alpha says
        ID3D11ShaderResourceView *srv = gpu_texture(px, CAM_PW, CAM_PH);
        if (srv) {
            gpu_release(g_cam_ui.srv);
            g_cam_ui.srv = srv;
        }
        g_cam_ui.seq = seq;
    }
    return g_cam_ui.srv;
}
