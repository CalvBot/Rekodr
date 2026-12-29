// FFmpeg's libraries, in this process: one runner for every job that reads, filters, encodes or writes media
// (demux -> decode -> filter graph -> encode -> mux), plus a probe and a single-frame read.
//
// A job names its inputs (files or concat lists), one filter graph in FFmpeg's text form whose unlinked pads are
// labelled like the command line's ("[1:a]" in, "[mix]" out), and its output streams: each either a copy of an
// input stream or a graph output through an encoder. Work runs on threads of its own:
//   - each input that only feeds copies is read on its own thread;
//   - each input the graph reads is read and decoded on its own thread, the graph runs on one, and each of its
//     outputs is encoded on its own;
//   - the calling thread writes their packets to the file in time order.
// So a save's video copy and its sound mix run side by side, and the save takes about as long as the slower one.

// How an exported edit (editor.cpp) names its media, and how the Projects folder's rewrite finds it again
enum MediaUrl {
    MU_FCP7,   // file://localhost/C:/Clips/a%20b.mp4
    MU_FCPXML, // file:///C:/Clips/a%20b.mp4
    MU_OTIO,   // file:///C:/Clips/a b.mp4: slashes swapped, nothing encoded, as Resolve wants it
};

// `path` (UTF-8, \ or /) as a URL of kind `kind` in `out`. Percent-encoding writes upper-case hex. Cut short to fit
// `cap`.
static void media_url(const char *path, MediaUrl kind, char *out, i32 cap)
{
    const char *head = kind == MU_FCP7 ? "file://localhost/" : "file:///";
    i32 n = 0;
    auto put = [&](char c) {
        if (n < cap - 1) out[n++] = c;
    };
    for (const char *h = head; *h; h++) put(*h);
    for (const u8 *p = (const u8 *)path; *p; p++) {
        u8 c = *p == '\\' ? '/' : *p;
        bool plain = kind == MU_OTIO || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                     strchr("/-_.~:", c);
        if (plain) {
            put((char)c);
            continue;
        }
        if (n + 3 >= cap) break;
        put('%');
        put("0123456789ABCDEF"[c >> 4]);
        put("0123456789ABCDEF"[c & 15]);
    }
    if (cap > 0) out[n] = 0;
}

static const i64 MEDIA_NONE = INT64_MIN;
static const i32 MEDIA_MAX_IN = 160, MEDIA_MAX_OUT = 140;

struct MediaIn {
    Path        path;
    bool        concat;      // a concat list (FFmpeg's concat demuxer, unsafe paths allowed)
    char        format[24];  // a demuxer to use ("ffmetadata", "lavfi"), or empty to guess
    bool        skip_manual; // decoders leave each packet's own skip-samples side data alone (+skip_manual)
    bool        keys_only;   // video decodes keyframes alone (skip_frame nokey)
    bool        keep_ts;     // timestamps stay as the file has them, not from its start (-copyts)
    bool        hw;          // video decodes to D3D11 frames on the GPU
    i64         seek_us;     // starts here (the keyframe before for copies; decoded streams are cut to it), or MEDIA_NONE
    i64         offset_us;   // added to every timestamp
    i64         duration_us; // reads this long from the start (or the seek), 0 = to the end
};

struct MediaOut {
    char src[32];       // the graph output's label ("mix"), or for a copy the input stream ("0:v", "1:a:2")
    bool copy;
    char encoder[32];   // for a graph output: "aac", "h264_nvenc" ...
    char opts[256];     // the encoder's options, space-separated key=value ("b=192k profile=high")
    i32  rate;          // sound: the sample rate to encode at, 0 = as the graph gives it
    char title[96];     // the stream's title and handler name, or empty
    bool is_default;    // its disposition: default, or none
    f32  key_secs;      // video: a keyframe at least this often, from the stream's frame rate (60 when unknown);
                        // 0 = the encoder's own interval
    i32  fps;           // video: the frame rate the encoder is told, which its stream header carries, and its time
                        // base (1/fps), for a graph whose every frame is on that rate; 0 = the graph's rate and time
                        // base. A copy's timestamps are put on its frames (1/fps); 0 = the input's time base
};

struct MediaJob {
    MediaIn     in[MEDIA_MAX_IN];
    i32         in_count;
    const char *graph;          // filter graph text, or 0
    MediaOut    out[MEDIA_MAX_OUT];
    i32         out_count;
    Path        out_path;
    char        out_format[16]; // "mp4", "matroska", "null" ...
    bool        faststart;      // mp4: the index goes in front, in a second pass at the end
    i32         chapters_from;  // the input whose chapters are copied, -1 = none
    char        meta[8][2][1024]; // the file's tags, key and value
    i32         meta_count;
    i64         total_us;       // the output's length, for progress
    bool        below_normal;   // its threads give way to everything else on the PC
    // Polled about every 50 ms from the calling thread: true stops the job
    bool      (*cancelled)(void *ctx);
    // Polled with `cancelled`: while true the job waits, its encoders idle (0 = never)
    bool      (*hold)(void *ctx);
    // About every 100 ms: how far the output has got and how fast (1 = real time)
    void      (*progress)(void *ctx, i64 out_us, f64 speed);
    void       *ctx;
    char        error[1024];    // why it failed
    u64         first_ms, ran_ms; // ms to the first packet written, and the whole run
};

static void media_job_reset(MediaJob *j)
{
    memset(j, 0, sizeof *j);
    j->chapters_from = -1;
    for (i32 i = 0; i < MEDIA_MAX_IN; i++) j->in[i].seek_us = MEDIA_NONE;
}

static MediaIn *media_add_input(MediaJob *j, const Path &p, bool concat)
{
    if (j->in_count >= MEDIA_MAX_IN) return 0;
    MediaIn *in = &j->in[j->in_count++];
    in->path = p;
    in->concat = concat;
    return in;
}

static MediaOut *media_add_output(MediaJob *j, const char *src, bool copy)
{
    if (j->out_count >= MEDIA_MAX_OUT) return 0;
    MediaOut *o = &j->out[j->out_count++];
    str_set(o->src, src);
    o->copy = copy;
    return o;
}

static void media_meta(MediaJob *j, const char *key, const char *fmt, ...)
{
    if (j->meta_count >= COUNT(j->meta)) return;
    str_set(j->meta[j->meta_count][0], key);
    va_list a;
    va_start(a, fmt);
    vsnprintf(j->meta[j->meta_count][1], sizeof j->meta[0][1], fmt, a);
    va_end(a);
    j->meta_count++;
}

// ---------------------------------------------------------------------------------------------------------------
// Errors: FFmpeg's error messages go to the log, and to the error of the job whose thread printed them.

struct MediaRun;
static thread_local MediaRun *t_media_run;
// A thread that keeps FFmpeg's messages for itself (the screen capture) sets this; they go to it, not the log
static thread_local void (*t_media_lines)(void *ctx, const char *line);
static thread_local void *t_media_lines_ctx;
static void media_fail(MediaRun *r, const char *fmt, ...);
static void media_note(MediaRun *r, const char *msg, bool fail);

static void media_av_log(void *avcl, int level, const char *fmt, va_list vl)
{
    if (level > AV_LOG_ERROR) return;
    char line[1024];
    int prefix = 1;
    av_log_format_line2(avcl, level, fmt, vl, line, sizeof line, &prefix);
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (!n) return;
    log_hide_paths(line, sizeof line);
    // A message alone doesn't stop the job (a damaged packet is skipped); it explains a failure that follows
    if (t_media_lines) t_media_lines(t_media_lines_ctx, line);
    else if (t_media_run) media_note(t_media_run, line, false);
    else log_line("ffmpeg: %s", line);
}

// How a YUV frame's colours are coded: BT.709 or BT.601, full range or limited.
static void media_yuv_colours(const AVFrame *f, bool *hd, bool *full)
{
    *hd = f->colorspace == AVCOL_SPC_BT709 || (f->colorspace == AVCOL_SPC_UNSPECIFIED && f->height >= 720);
    *full = f->color_range == AVCOL_RANGE_JPEG;
}

// `sws` (to RGB) reads frames like `f` by the colours they're really coded in (media_yuv_colours)
static void media_sws_colours(SwsContext *sws, const AVFrame *f)
{
    bool hd, full;
    media_yuv_colours(f, &hd, &full);
    sws_setColorspaceDetails(sws, sws_getCoefficients(hd ? SWS_CS_ITU709 : SWS_CS_ITU601), full,
                             sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
}

static void media_init()
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, [](PINIT_ONCE, PVOID, PVOID *) -> BOOL {
        avdevice_register_all(); // lavfi and dshow inputs
        av_log_set_level(AV_LOG_ERROR);
        av_log_set_callback(media_av_log);
        return TRUE;
    }, 0, 0);
}

// The header of a buffer writer's segment muxer (`oc`, made with the "segment" format and its streams added):
// Matroska files of `secs` seconds, listed in `list` (list.csv, UTF-8) with times from the stream's start, in small
// clusters flushed as they're written so a save can read the file still being written. `outer_flush` flushes the
// segment muxer itself too: on the inner muxer alone the open file stays empty. avformat_write_header's answer.
static int seg_write_header(AVFormatContext *oc, i32 secs, const char *list, bool outer_flush)
{
    AVDictionary *o = 0;
    av_dict_set_int(&o, "segment_time", secs, 0);
    av_dict_set(&o, "segment_format", "matroska", 0);
    av_dict_set(&o, "segment_format_options", "cluster_time_limit=1000:flush_packets=1", 0);
    if (outer_flush) av_dict_set(&o, "flush_packets", "1", 0);
    av_dict_set(&o, "reset_timestamps", "0", 0);
    av_dict_set(&o, "segment_list_type", "csv", 0);
    av_dict_set(&o, "segment_list", list, 0);
    int e = avformat_write_header(oc, &o);
    av_dict_free(&o);
    return e;
}

static const char *media_err(int e, char (&buf)[AV_ERROR_MAX_STRING_SIZE])
{
    av_strerror(e, buf, sizeof buf);
    return buf;
}

// ---------------------------------------------------------------------------------------------------------------
// The run: inputs open, the output's streams with their packet queues, and the threads that fill them.

static const i32 MEDIA_QUEUE = 256; // packets a stream holds before its producer waits

struct MediaQueue {
    AVPacket **pkt;
    i32        head, count, cap;
};

struct MediaOStream {
    AVStream     *st;
    AVRational    src_tb;     // the time base its queued packets are in
    MediaQueue    q;
    i32           producer;   // the thread that fills it
    bool          ready;      // its codec parameters are set
    bool          finished;   // its producer will add nothing more
    bool          started;    // a copy: its first keyframe has gone through
    i64           last_dts;   // in the stream's own time base, for keeping it rising
    i64           copy_offset; // a copy: added to its input packets, in the input stream's time base
    AVRational    frames;     // a video copy put on its frames (MediaOut.fps): 1/fps, else 0/0
    i64           last_frame; // its last packet's decode time in frames
    i64           next_dts;   // the decode time a packet without one gets, in src_tb
    i32           delay;      // a copy: the frames its decoder holds back (B-frames)
};

struct MediaInput {
    AVFormatContext *fmt;
    i64              offset_us; // added to every timestamp
    i64              end_us;    // with a duration: where it ends, after the offset; else MEDIA_NONE
    i32              producer;
    i32              copies[MEDIA_MAX_OUT]; // output streams copied from each of this input's streams: out index
    i32              copy_src[MEDIA_MAX_OUT]; // ... and the input stream each copies
    i32              copy_count;
};

struct MediaRun {
    MediaJob          *job;
    AVFormatContext   *oc;
    MediaInput         in[MEDIA_MAX_IN];
    MediaOStream       os[MEDIA_MAX_OUT];
    SRWLOCK            lock;
    // Threads are woken only when they can go on: the writer when a queue it waits on gets a packet, the producers
    // when a full queue gets room
    CONDITION_VARIABLE data, space;
    bool               writer_waiting;
    bool               abort;
    bool               failed;
    i32                producer_count;
    HANDLE             threads[MEDIA_MAX_IN + 1];
    i32                thread_count;
};

// Logs `msg` and adds it to the job's error; `fail` stops the job.
static void media_note(MediaRun *r, const char *msg, bool fail)
{
    log_line("media: %s", msg);
    AcquireSRWLockExclusive(&r->lock);
    char *e = r->job->error;
    size_t have = strlen(e), add = strlen(msg);
    if (have + add + 3 >= sizeof r->job->error) have = 0; // keep the newest that fit
    snprintf(e + have, sizeof r->job->error - have, "%s%s", have ? "; " : "", msg);
    if (fail) {
        r->failed = r->abort = true;
        WakeAllConditionVariable(&r->data);
        WakeAllConditionVariable(&r->space);
    }
    ReleaseSRWLockExclusive(&r->lock);
}

static void media_fail(MediaRun *r, const char *fmt, ...)
{
    char msg[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(msg, sizeof msg, fmt, a);
    va_end(a);
    log_hide_paths(msg, sizeof msg);
    media_note(r, msg, true);
}

// Whether producer `p` has a full packet in every stream it still fills: it waits until the writer takes one. A
// producer never waits while any of its streams is empty, so the writer, waiting for that stream, can't hold it up.
static bool media_producer_full(MediaRun *r, i32 p)
{
    bool any = false;
    for (i32 i = 0; i < r->job->out_count; i++) {
        const MediaOStream &o = r->os[i];
        if (o.producer != p || o.finished) continue;
        if (o.q.count < MEDIA_QUEUE) return false;
        any = true;
    }
    return any;
}

// Queues `pkt` (in `tb`) on output stream `i`, taking its reference. False once the job is stopping.
static bool media_push(MediaRun *r, i32 i, AVPacket *pkt)
{
    AVPacket *mine = av_packet_alloc();
    if (!mine) { media_fail(r, "out of memory"); return false; }
    av_packet_move_ref(mine, pkt);
    MediaOStream &o = r->os[i];
    AcquireSRWLockExclusive(&r->lock);
    while (!r->abort && media_producer_full(r, o.producer)) SleepConditionVariableSRW(&r->space, &r->lock, 50, 0);
    bool ok = !r->abort;
    if (ok) {
        MediaQueue &q = o.q;
        if (q.count == q.cap) {
            i32 cap = q.cap ? q.cap * 2 : 64;
            AVPacket **p = (AVPacket **)malloc(sizeof *p * cap);
            if (!p) ok = false;
            else {
                for (i32 k = 0; k < q.count; k++) p[k] = q.pkt[(q.head + k) % q.cap];
                free(q.pkt);
                q.pkt = p;
                q.head = 0;
                q.cap = cap;
            }
        }
        if (ok) {
            q.pkt[(q.head + q.count++) % q.cap] = mine;
            mine = 0;
            if (q.count == 1 && r->writer_waiting) WakeConditionVariable(&r->data);
        }
    }
    ReleaseSRWLockExclusive(&r->lock);
    if (mine) av_packet_free(&mine);
    return ok;
}

static void media_finish_streams(MediaRun *r, i32 producer)
{
    AcquireSRWLockExclusive(&r->lock);
    for (i32 i = 0; i < r->job->out_count; i++)
        if (r->os[i].producer == producer) r->os[i].finished = true;
    WakeAllConditionVariable(&r->data);
    WakeAllConditionVariable(&r->space);
    ReleaseSRWLockExclusive(&r->lock);
}

static void media_finish_stream(MediaRun *r, i32 i)
{
    AcquireSRWLockExclusive(&r->lock);
    r->os[i].finished = true;
    WakeAllConditionVariable(&r->data);
    WakeAllConditionVariable(&r->space);
    ReleaseSRWLockExclusive(&r->lock);
}

static void media_set_ready(MediaRun *r, i32 i)
{
    AcquireSRWLockExclusive(&r->lock);
    r->os[i].ready = true;
    WakeAllConditionVariable(&r->data);
    ReleaseSRWLockExclusive(&r->lock);
}

// "2:a:1" -> input 2, the second sound stream. False if it names no stream.
static bool media_stream_spec(const MediaRun *r, const char *spec, i32 *in, i32 *stream)
{
    char *end = 0;
    long i = strtol(spec, &end, 10);
    if (end == spec || i < 0 || i >= r->job->in_count || !r->in[i].fmt) return false;
    AVMediaType type = AVMEDIA_TYPE_UNKNOWN;
    long nth = 0;
    if (*end == ':') {
        end++;
        if (*end == 'v') type = AVMEDIA_TYPE_VIDEO;
        else if (*end == 'a') type = AVMEDIA_TYPE_AUDIO;
        else if (*end == 's') type = AVMEDIA_TYPE_SUBTITLE;
        else return false;
        end++;
        if (*end == ':') nth = strtol(end + 1, &end, 10);
        else if (*end) return false;
    } else if (*end) {
        return false;
    }
    const AVFormatContext *f = r->in[i].fmt;
    for (u32 s = 0; s < f->nb_streams; s++) {
        AVMediaType t = f->streams[s]->codecpar->codec_type;
        if (t == AVMEDIA_TYPE_ATTACHMENT || (f->streams[s]->disposition & AV_DISPOSITION_ATTACHED_PIC)) continue;
        if (type != AVMEDIA_TYPE_UNKNOWN && t != type) continue;
        if (nth-- == 0) {
            *in = (i32)i;
            *stream = (i32)s;
            return true;
        }
    }
    return false;
}

// Whether `pkt` of input `in` is a second past its duration: nothing after it is wanted, and the input is done.
static bool media_past_end(const MediaRun *r, i32 in, const AVPacket *pkt)
{
    const MediaInput &mi = r->in[in];
    i64 ts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
    if (mi.end_us == MEDIA_NONE || ts == AV_NOPTS_VALUE) return false;
    i64 us = av_rescale_q(ts, mi.fmt->streams[pkt->stream_index]->time_base, AV_TIME_BASE_Q) + mi.offset_us;
    return us > mi.end_us + 1000000;
}

// A copied packet from input `in`: its timestamps moved by the input's offset, queued on each stream copying it.
static bool media_copy_packet(MediaRun *r, i32 in, AVPacket *pkt)
{
    MediaInput &mi = r->in[in];
    bool ok = true;
    for (i32 c = 0; c < mi.copy_count && ok; c++) {
        if (mi.copy_src[c] != pkt->stream_index) continue;
        MediaOStream &o = r->os[mi.copies[c]];
        if (mi.end_us != MEDIA_NONE && pkt->pts != AV_NOPTS_VALUE &&
            av_rescale_q(pkt->pts + o.copy_offset, o.src_tb, AV_TIME_BASE_Q) >= mi.end_us)
            continue;
        if (!o.started) {
            if (o.st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(pkt->flags & AV_PKT_FLAG_KEY)) continue;
            o.started = true;
        }
        AVPacket *p = av_packet_clone(pkt);
        if (!p) { media_fail(r, "out of memory"); return false; }
        if (p->pts != AV_NOPTS_VALUE) p->pts += o.copy_offset;
        if (p->dts != AV_NOPTS_VALUE) p->dts += o.copy_offset;
        ok = media_push(r, mi.copies[c], p);
        av_packet_free(&p);
    }
    return ok;
}

static DWORD WINAPI media_copy_thread(void *arg)
{
    MediaRun *r = (MediaRun *)((void **)arg)[0];
    i32 in = (i32)(intptr_t)((void **)arg)[1];
    free(arg);
    t_media_run = r;
    MediaInput &mi = r->in[in];
    AVPacket *pkt = av_packet_alloc();
    while (pkt && !r->abort) {
        int e = av_read_frame(mi.fmt, pkt);
        if (e == AVERROR_EOF || (e >= 0 && media_past_end(r, in, pkt))) break;
        if (e < 0) {
            char b[AV_ERROR_MAX_STRING_SIZE];
            media_fail(r, "reading input %d: %s", in, media_err(e, b));
            break;
        }
        bool ok = media_copy_packet(r, in, pkt);
        av_packet_unref(pkt);
        if (!ok) break;
    }
    av_packet_free(&pkt);
    media_finish_streams(r, mi.producer);
    t_media_run = 0;
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// The graph: each of its inputs read and decoded on a thread of its own, the filter graph on one, and each encoder on
// one.

struct MediaGIn { // an input stream the graph reads
    i32              in, stream;
    AVCodecContext  *dec;
    AVRational       rate;   // its frame rate, from the file (an AV1 decoder forgets it when the stream has none)
    AVFilterContext *src[8]; // the sources fed from it, one per label naming it
    i32              src_count;
    AVFrame        **q;      // decoded frames waiting for the graph, a ring
    i32              head, count, cap;
    bool             eof;    // its reader has queued its last frame
    bool             closed; // ... and the graph has been told
    AVBufferRef     *hw_device;
};

// A graph output: its sink, and its encoder on a thread of its own, fed frames through a short queue, so several
// tracks encode at once.
static const i32 MEDIA_FRAMES = 32;

struct MediaGraph;

struct MediaGOut {
    i32                out;   // the job's output
    AVFilterContext   *sink;
    AVCodecContext    *enc;
    bool               done;  // the sink has ended
    MediaGraph        *g;
    HANDLE             thread;
    SRWLOCK            lock;
    CONDITION_VARIABLE cv;
    AVFrame           *frames[MEDIA_FRAMES];
    i32                head, count;
    bool               ended; // no more frames: the encoder flushes and stops
    AVPacket          *pkt;
    i64                last_pts; // the encoder's last frame's, in its time base
};

static DWORD WINAPI media_encoder_thread(void *arg);

struct MediaGraph {
    MediaRun          *r;
    i32                producer;
    AVFilterGraph     *graph;
    MediaGIn           gin[MEDIA_MAX_IN];
    i32                gin_count;
    MediaGOut          gout[MEDIA_MAX_OUT];
    i32                gout_count;
    AVFrame           *frame;
    // The frame queues, between the readers and the graph
    SRWLOCK            lock;
    CONDITION_VARIABLE cv;
    bool               built; // before, the queues have no limit: the graph waits for every input's first frame
    bool               stop;  // the graph is done: the readers stop
    HANDLE             readers[MEDIA_MAX_IN];
    i32                reader_count;
    MicDfSet           df; // the mic's DeepFilterNet steps (micfx.cpp)
};

static MediaGIn *media_gin(MediaGraph *g, i32 in, i32 stream)
{
    for (i32 i = 0; i < g->gin_count; i++)
        if (g->gin[i].in == in && g->gin[i].stream == stream) return &g->gin[i];
    return 0;
}

// A D3D11 device for FFmpeg on the first GPU (DXGI adapter 0), where Rekodr records and decodes; on
// adapter N with a test copy's REKODR_TEST_GPU adapter=N.
static int gpu_device_new(AVBufferRef **dev)
{
    i32 n = 0;
    char idx[12] = "";
    if (test_gpu("adapter", &n)) snprintf(idx, sizeof idx, "%d", n);
    return av_hwdevice_ctx_create(dev, AV_HWDEVICE_TYPE_D3D11VA, idx[0] ? idx : 0, 0, 0);
}

// Decoded frames as D3D11 textures where the GPU decodes them, else in memory: the CPU decodes then. FFmpeg asks
// again, without it, when the GPU format it was given fails to start (a profile that GPU doesn't decode).
static enum AVPixelFormat media_hw_format(AVCodecContext *, const enum AVPixelFormat *fmts)
{
    bool gpu = !test_gpu("gpudecode");
    for (const enum AVPixelFormat *f = fmts; gpu && *f != AV_PIX_FMT_NONE; f++)
        if (*f == AV_PIX_FMT_D3D11) return *f;
    for (const enum AVPixelFormat *f = fmts; *f != AV_PIX_FMT_NONE; f++) {
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(*f);
        if (d && !(d->flags & AV_PIX_FMT_FLAG_HWACCEL)) return *f;
    }
    return fmts[0];
}

static const GUID DECODE_H264 = {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
static const GUID DECODE_HEVC = {0x5b11d51b, 0x2f4c, 0x4452, {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}};
static const GUID DECODE_AV1 = {0xb8be4ccb, 0xcf53, 0x46ba, {0x8d, 0x59, 0xd6, 0xb8, 0xa6, 0xda, 0x5d, 0x2a}};

// Whether a GPU's video device decodes `profile` (one of the above, 8-bit 4:2:0) into NV12
static bool media_video_decodes(ID3D11VideoDevice *vd, const GUID &profile)
{
    if (!vd || test_gpu("gpudecode")) return false;
    for (UINT i = 0, n = vd->GetVideoDecoderProfileCount(); i < n; i++) {
        GUID g;
        BOOL ok = FALSE;
        if (SUCCEEDED(vd->GetVideoDecoderProfile(i, &g)) && IsEqualGUID(g, profile))
            return SUCCEEDED(vd->CheckVideoDecoderFormat(&g, DXGI_FORMAT_NV12, &ok)) && ok;
    }
    return false;
}

// Whether a GPU's video device decodes AV1 (Main profile, 8-bit NV12)
static bool media_video_av1(ID3D11VideoDevice *vd) { return !test_gpu("av1decode") && media_video_decodes(vd, DECODE_AV1); }

// Whether the GPU behind `dev` (a D3D11VA device) decodes AV1
static bool media_gpu_av1(AVBufferRef *dev)
{
    if (!dev) return false;
    AVD3D11VADeviceContext *hw = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)dev->data)->hwctx;
    return hw && media_video_av1(hw->video_device);
}

// The decoder for `id`, decoding on the GPU behind `dev` (0 = the CPU). AV1 takes FFmpeg's own decoder where that GPU
// decodes AV1, since dav1d (FFmpeg's pick) decodes only on the CPU; elsewhere dav1d.
static const AVCodec *media_decoder(enum AVCodecID id, AVBufferRef *dev)
{
    if (id == AV_CODEC_ID_AV1 && media_gpu_av1(dev))
        if (const AVCodec *c = avcodec_find_decoder_by_name("av1")) return c;
    return avcodec_find_decoder(id);
}

static bool media_open_decoder(MediaGraph *g, MediaGIn *gi)
{
    MediaRun *r = g->r;
    AVStream *st = r->in[gi->in].fmt->streams[gi->stream];
    const MediaIn &mi = r->job->in[gi->in];
    bool hw = mi.hw && st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
    if (hw && gpu_device_new(&gi->hw_device) < 0) {
        log_line("media: input %d: no D3D11 decoding here; decoding on the CPU", gi->in);
        hw = false;
    }
    const AVCodec *codec = media_decoder(st->codecpar->codec_id, hw ? gi->hw_device : 0);
    if (!codec) {
        media_fail(r, "input %d stream %d: no decoder for %s", gi->in, gi->stream, avcodec_get_name(st->codecpar->codec_id));
        return false;
    }
    gi->dec = avcodec_alloc_context3(codec);
    if (!gi->dec || avcodec_parameters_to_context(gi->dec, st->codecpar) < 0) { media_fail(r, "out of memory"); return false; }
    gi->dec->pkt_timebase = st->time_base;
    gi->dec->framerate = gi->rate = av_guess_frame_rate(r->in[gi->in].fmt, st, 0);
    if (hw) {
        gi->dec->hw_device_ctx = av_buffer_ref(gi->hw_device);
        gi->dec->get_format = media_hw_format;
    }
    AVDictionary *opts = 0;
    if (mi.skip_manual) av_dict_set(&opts, "flags2", "+skip_manual", 0);
    if (mi.keys_only) av_dict_set(&opts, "skip_frame", "nokey", 0);
    av_dict_set(&opts, "threads", "auto", 0);
    int e = avcodec_open2(gi->dec, codec, &opts);
    av_dict_free(&opts);
    if (e < 0) {
        char b[AV_ERROR_MAX_STRING_SIZE];
        media_fail(r, "input %d stream %d: opening its decoder: %s", gi->in, gi->stream, media_err(e, b));
        return false;
    }
    return true;
}

// Whether input `in`'s reader has a full queue for every stream of it the graph reads and that hasn't ended: it
// waits. It never waits while one is short, so the graph, waiting on that one, can't hold it up.
static bool media_reader_full(MediaGraph *g, i32 in)
{
    bool any = false;
    for (i32 i = 0; i < g->gin_count; i++) {
        const MediaGIn &gi = g->gin[i];
        if (gi.in != in || gi.eof) continue;
        if (gi.count < MEDIA_FRAMES) return false;
        any = true;
    }
    return any;
}

// Queues decoded frame `f` (its reference taken) for the graph; dropped once the graph is done. False once the job
// stops.
static bool media_queue_frame(MediaGraph *g, MediaGIn *gi, AVFrame *f)
{
    MediaRun *r = g->r;
    if (g->stop) {
        av_frame_unref(f);
        return !r->abort;
    }
    // Channels in no stated order get the usual layout for their count, as the command line does
    if (f->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC && f->ch_layout.nb_channels) {
        int n = f->ch_layout.nb_channels;
        av_channel_layout_uninit(&f->ch_layout);
        av_channel_layout_default(&f->ch_layout, n);
    }
    // A picture's colours its stream leaves unnamed are the ones its file's header names
    if (f->width) {
        const AVCodecParameters *cp = r->in[gi->in].fmt->streams[gi->stream]->codecpar;
        if (f->colorspace == AVCOL_SPC_UNSPECIFIED) f->colorspace = cp->color_space;
        if (f->color_range == AVCOL_RANGE_UNSPECIFIED) f->color_range = cp->color_range;
    }
    AVFrame *mine = av_frame_alloc();
    if (!mine) { media_fail(r, "out of memory"); return false; }
    av_frame_move_ref(mine, f);
    AcquireSRWLockExclusive(&g->lock);
    while (!r->abort && !g->stop && g->built && media_reader_full(g, gi->in))
        SleepConditionVariableSRW(&g->cv, &g->lock, 50, 0);
    bool ok = !r->abort;
    if (g->stop) { // done while this waited
        ReleaseSRWLockExclusive(&g->lock);
        av_frame_free(&mine);
        return ok;
    }
    if (ok && gi->count == gi->cap) {
        i32 cap = gi->cap ? gi->cap * 2 : 64;
        AVFrame **q = (AVFrame **)malloc(sizeof *q * cap);
        if (!q) ok = false;
        else {
            for (i32 k = 0; k < gi->count; k++) q[k] = gi->q[(gi->head + k) % gi->cap];
            free(gi->q);
            gi->q = q;
            gi->head = 0;
            gi->cap = cap;
        }
    }
    if (ok) {
        gi->q[(gi->head + gi->count++) % gi->cap] = mine;
        mine = 0;
        if (gi->count == 1) WakeAllConditionVariable(&g->cv); // the graph may wait on it
    }
    ReleaseSRWLockExclusive(&g->lock);
    av_frame_free(&mine);
    return ok;
}

static void media_gin_eof(MediaGraph *g, MediaGIn *gi)
{
    AcquireSRWLockExclusive(&g->lock);
    gi->eof = true;
    WakeAllConditionVariable(&g->cv);
    ReleaseSRWLockExclusive(&g->lock);
}

static bool media_send_frame(MediaGraph *g, MediaGIn *gi, AVFrame *f)
{
    for (i32 s = 0; s < gi->src_count; s++) {
        int e = av_buffersrc_add_frame_flags(gi->src[s], f, AV_BUFFERSRC_FLAG_KEEP_REF);
        if (e < 0 && e != AVERROR_EOF) {
            char b[AV_ERROR_MAX_STRING_SIZE];
            media_fail(g->r, "input %d stream %d: into the graph: %s", gi->in, gi->stream, media_err(e, b));
            return false;
        }
    }
    return true;
}

// Queues every frame the decoder has ready.
static bool media_drain_decoder(MediaGraph *g, MediaGIn *gi, AVFrame *f)
{
    for (;;) {
        int e = avcodec_receive_frame(gi->dec, f);
        if (e == AVERROR(EAGAIN) || e == AVERROR_EOF) return true;
        if (e < 0) {
            char b[AV_ERROR_MAX_STRING_SIZE];
            media_fail(g->r, "input %d stream %d: decoding: %s", gi->in, gi->stream, media_err(e, b));
            return false;
        }
        f->pts = f->best_effort_timestamp;
        if (!media_queue_frame(g, gi, f)) return false;
    }
}

// A graph input's reader: its packets decoded into the graph's queues, or copied, or dropped.
static DWORD WINAPI media_reader_thread(void *arg)
{
    MediaGraph *g = (MediaGraph *)((void **)arg)[0];
    i32 in = (i32)(intptr_t)((void **)arg)[1];
    free(arg);
    MediaRun *r = g->r;
    t_media_run = r;
    MediaInput &mi = r->in[in];
    AVPacket *pkt = av_packet_alloc();
    AVFrame *f = av_frame_alloc();
    bool ok = pkt && f;
    if (!ok) media_fail(r, "out of memory");
    // Once the graph is done, it reads on only for its copies
    while (ok && !r->abort && !(g->stop && !mi.copy_count)) {
        int e = av_read_frame(mi.fmt, pkt);
        if (e >= 0 && media_past_end(r, in, pkt)) {
            av_packet_unref(pkt);
            e = AVERROR_EOF;
        }
        if (e == AVERROR_EOF) {
            for (i32 i = 0; i < g->gin_count && ok; i++) {
                MediaGIn *gi = &g->gin[i];
                if (gi->in != in) continue;
                avcodec_send_packet(gi->dec, 0);
                ok = media_drain_decoder(g, gi, f);
            }
            break;
        }
        if (e < 0) {
            char b[AV_ERROR_MAX_STRING_SIZE];
            media_fail(r, "reading input %d: %s", in, media_err(e, b));
            break;
        }
        ok = media_copy_packet(r, in, pkt);
        MediaGIn *gi = ok && !g->stop ? media_gin(g, in, pkt->stream_index) : 0;
        if (gi) {
            AVRational tb = mi.fmt->streams[gi->stream]->time_base;
            i64 off = av_rescale_q(mi.offset_us, AV_TIME_BASE_Q, tb);
            if (pkt->pts != AV_NOPTS_VALUE) pkt->pts += off;
            if (pkt->dts != AV_NOPTS_VALUE) pkt->dts += off;
            e = avcodec_send_packet(gi->dec, pkt);
            if (e < 0 && e != AVERROR(EAGAIN) && e != AVERROR_INVALIDDATA) {
                char b[AV_ERROR_MAX_STRING_SIZE];
                media_fail(r, "input %d stream %d: decoding: %s", in, gi->stream, media_err(e, b));
                ok = false;
            } else {
                ok = media_drain_decoder(g, gi, f);
            }
        }
        av_packet_unref(pkt);
    }
    // Ended, failed or stopped: the graph waits no longer for any of its streams
    for (i32 i = 0; i < g->gin_count; i++)
        if (g->gin[i].in == in) media_gin_eof(g, &g->gin[i]);
    av_frame_free(&f);
    av_packet_free(&pkt);
    t_media_run = 0;
    return 0;
}

// Feeds the graph `gi`'s next frame, waiting for its reader; at its end, closes its sources. False once the job stops.
static bool media_feed(MediaGraph *g, MediaGIn *gi)
{
    MediaRun *r = g->r;
    AcquireSRWLockExclusive(&g->lock);
    while (!gi->count && !gi->eof && !r->abort) SleepConditionVariableSRW(&g->cv, &g->lock, 50, 0);
    AVFrame *f = 0;
    if (gi->count) {
        f = gi->q[gi->head];
        gi->head = (gi->head + 1) % gi->cap;
        if (gi->count-- == MEDIA_FRAMES) WakeAllConditionVariable(&g->cv); // its reader may wait
    }
    ReleaseSRWLockExclusive(&g->lock);
    if (r->abort) {
        av_frame_free(&f);
        return false;
    }
    if (!f) {
        gi->closed = true;
        for (i32 s = 0; s < gi->src_count; s++) av_buffersrc_close(gi->src[s], AV_NOPTS_VALUE, 0);
        return true;
    }
    bool ok = media_send_frame(g, gi, f);
    av_frame_free(&f);
    return ok;
}

// A source for `gi`, shaped like its first frame (or its stream when it has none), linked to `pad` of `to`. With a
// seek, a trim between cuts away what decodes before it.
static bool media_link_source(MediaGraph *g, MediaGIn *gi, AVFilterContext *to, int pad, i32 n)
{
    MediaRun *r = g->r;
    AVStream *st = r->in[gi->in].fmt->streams[gi->stream];
    // Its reader is still queueing, and gives a full queue a new array; the frame itself stays until it's fed
    AcquireSRWLockExclusive(&g->lock);
    const AVFrame *f = gi->count ? gi->q[gi->head] : 0;
    ReleaseSRWLockExclusive(&g->lock);
    char args[512], name[32];
    snprintf(name, sizeof name, "in%d_%d_%d", gi->in, gi->stream, n);
    bool video = st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
    AVFilterContext *src = 0;
    if (video) {
        i32 w = f ? f->width : gi->dec->width, h = f ? f->height : gi->dec->height;
        i32 fmt = f ? f->format : gi->dec->pix_fmt;
        AVRational sar = f ? f->sample_aspect_ratio : gi->dec->sample_aspect_ratio;
        AVRational fr = gi->dec->framerate.num > 0 && gi->dec->framerate.den > 0 ? gi->dec->framerate : gi->rate;
        // and its colours, which the graph's pictures and so the encoders take on (a YUV stream that says it's RGB
        // says nothing)
        i32 space = f ? f->colorspace : gi->dec->colorspace, range = f ? f->color_range : gi->dec->color_range;
        const AVPixFmtDescriptor *pd = av_pix_fmt_desc_get((AVPixelFormat)fmt);
        if (space == AVCOL_SPC_RGB && pd && !(pd->flags & AV_PIX_FMT_FLAG_RGB)) space = AVCOL_SPC_UNSPECIFIED;
        snprintf(args, sizeof args,
                 "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d:colorspace=%d:range=%d", w, h, fmt,
                 st->time_base.num, st->time_base.den, sar.num ? sar.num : 1, sar.den ? sar.den : 1, space, range);
        if (fr.num > 0 && fr.den > 0) {
            size_t l = strlen(args);
            snprintf(args + l, sizeof args - l, ":frame_rate=%d/%d", fr.num, fr.den);
        }
        if (avfilter_graph_create_filter(&src, avfilter_get_by_name("buffer"), name, args, 0, g->graph) < 0) goto fail;
        if (f && f->hw_frames_ctx) {
            AVBufferSrcParameters *p = av_buffersrc_parameters_alloc();
            if (!p) goto fail;
            p->hw_frames_ctx = f->hw_frames_ctx;
            int e = av_buffersrc_parameters_set(src, p);
            av_free(p);
            if (e < 0) goto fail;
        }
    } else {
        i32 rate = f ? f->sample_rate : gi->dec->sample_rate;
        i32 fmt = f ? f->format : gi->dec->sample_fmt;
        char layout[64] = "stereo";
        const AVChannelLayout *cl = f ? &f->ch_layout : &gi->dec->ch_layout;
        if (cl->nb_channels) av_channel_layout_describe(cl, layout, sizeof layout);
        snprintf(args, sizeof args, "time_base=%d/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%s", st->time_base.num,
                 st->time_base.den, rate, av_get_sample_fmt_name((AVSampleFormat)fmt), layout);
        if (avfilter_graph_create_filter(&src, avfilter_get_by_name("abuffer"), name, args, 0, g->graph) < 0) goto fail;
    }
    {
        AVFilterContext *last = src;
        const MediaIn &in = r->job->in[gi->in];
        if (in.seek_us != MEDIA_NONE || in.duration_us > 0) {
            AVFilterContext *trim = 0;
            char targs[96];
            snprintf(targs, sizeof targs, "start=%.6f", in.offset_us / 1e6);
            if (in.duration_us > 0) {
                size_t l = strlen(targs);
                snprintf(targs + l, sizeof targs - l, ":end=%.6f", (in.offset_us + in.duration_us) / 1e6);
            }
            snprintf(name, sizeof name, "cut%d_%d_%d", gi->in, gi->stream, n);
            if (avfilter_graph_create_filter(&trim, avfilter_get_by_name(video ? "trim" : "atrim"), name, targs, 0,
                                             g->graph) < 0 ||
                avfilter_link(src, 0, trim, 0) < 0)
                goto fail;
            last = trim;
        }
        if (avfilter_link(last, 0, to, pad) < 0) goto fail;
    }
    gi->src[gi->src_count++] = src;
    return true;
fail:
    media_fail(r, "input %d stream %d: couldn't make its graph source (%s)", gi->in, gi->stream, args);
    return false;
}

// The encoder's formats as a format filter's list ("fltp|s16"), empty when it takes any.
static void media_enc_formats(const AVCodec *c, bool video, char *out, i32 cap)
{
    out[0] = 0;
    const void *list = 0;
    int n = 0;
    if (avcodec_get_supported_config(0, c, video ? AV_CODEC_CONFIG_PIX_FORMAT : AV_CODEC_CONFIG_SAMPLE_FORMAT, 0, &list,
                                     &n) < 0 || !list)
        return;
    for (int i = 0; i < n; i++) {
        const char *name = video ? av_get_pix_fmt_name(((const AVPixelFormat *)list)[i])
                                 : av_get_sample_fmt_name(((const AVSampleFormat *)list)[i]);
        if (!name) continue;
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%s%s", l ? "|" : "", name);
    }
}

// A sink for graph output `go`, after a format filter that gives its encoder what it takes.
static bool media_link_sink(MediaGraph *g, MediaGOut *go, AVFilterContext *from, int pad)
{
    MediaRun *r = g->r;
    const MediaOut &o = r->job->out[go->out];
    const AVCodec *c = test_gpu_encoder_missing(o.encoder) ? 0 : avcodec_find_encoder_by_name(o.encoder);
    if (!c) {
        media_fail(r, "no encoder %s", o.encoder);
        return false;
    }
    bool video = c->type == AVMEDIA_TYPE_VIDEO;
    char name[32], fmts[512], args[640];
    snprintf(name, sizeof name, "out%d", go->out);
    if (avfilter_graph_create_filter(&go->sink, avfilter_get_by_name(video ? "buffersink" : "abuffersink"), name, 0, 0,
                                     g->graph) < 0) {
        media_fail(r, "couldn't make the sink for %s", o.src);
        return false;
    }
    media_enc_formats(c, video, fmts, sizeof fmts);
    args[0] = 0;
    // A hardware encoder takes the graph's GPU frames as they are
    bool hw = video && (c->capabilities & AV_CODEC_CAP_HARDWARE) && strstr(fmts, "d3d11");
    if (video && fmts[0] && !hw) snprintf(args, sizeof args, "pix_fmts=%s", fmts);
    if (!video) {
        if (fmts[0]) snprintf(args, sizeof args, "sample_fmts=%s", fmts);
        if (o.rate) {
            size_t l = strlen(args);
            snprintf(args + l, sizeof args - l, "%ssample_rates=%d", l ? ":" : "", o.rate);
        }
    }
    AVFilterContext *last = from;
    int last_pad = pad;
    if (args[0]) {
        AVFilterContext *f = 0;
        snprintf(name, sizeof name, "outfmt%d", go->out);
        if (avfilter_graph_create_filter(&f, avfilter_get_by_name(video ? "format" : "aformat"), name, args, 0, g->graph) < 0 ||
            avfilter_link(from, pad, f, 0) < 0) {
            media_fail(r, "couldn't fit %s to %s (%s)", o.src, o.encoder, args);
            return false;
        }
        last = f;
        last_pad = 0;
    }
    if (avfilter_link(last, last_pad, go->sink, 0) < 0) {
        media_fail(r, "couldn't link %s", o.src);
        return false;
    }
    return true;
}

// The encoder for `go`, shaped by its sink now the graph is built; its stream is then ready.
static bool media_open_encoder(MediaGraph *g, MediaGOut *go)
{
    MediaRun *r = g->r;
    const MediaOut &o = r->job->out[go->out];
    const AVCodec *c = avcodec_find_encoder_by_name(o.encoder);
    AVCodecContext *e = go->enc = avcodec_alloc_context3(c);
    if (!e) { media_fail(r, "out of memory"); return false; }
    AVFilterContext *s = go->sink;
    e->time_base = av_buffersink_get_time_base(s);
    if (c->type == AVMEDIA_TYPE_VIDEO) {
        e->width = av_buffersink_get_w(s);
        e->height = av_buffersink_get_h(s);
        e->pix_fmt = (AVPixelFormat)av_buffersink_get_format(s);
        e->sample_aspect_ratio = av_buffersink_get_sample_aspect_ratio(s);
        e->framerate = o.fps > 0 ? AVRational{o.fps, 1} : av_buffersink_get_frame_rate(s);
        // Counted in frames when the job gives the rate its graph keeps, so every frame lasts the same: the graph's
        // microseconds (or a file's milliseconds) would make a 120 fps video's frames 8 and 9 ms by turns, which
        // editors read as a variable frame rate. A graph with no such rate keeps its own time base, so each frame
        // keeps its real time.
        if (o.fps > 0) e->time_base = AVRational{1, o.fps};
        e->color_range = av_buffersink_get_color_range(s);
        e->colorspace = av_buffersink_get_colorspace(s);
        // Primaries and transfer from the first video read, which the graph doesn't change: MP4 writes its colours
        // only with all of them
        for (i32 i = 0; i < g->gin_count; i++) {
            const AVCodecContext *d = g->gin[i].dec;
            if (!d || d->codec_type != AVMEDIA_TYPE_VIDEO) continue;
            e->color_primaries = d->color_primaries;
            e->color_trc = d->color_trc;
            break;
        }
        if (AVBufferRef *hw = av_buffersink_get_hw_frames_ctx(s)) e->hw_frames_ctx = av_buffer_ref(hw);
        if (o.key_secs > 0) {
            f64 fps = e->framerate.num > 0 && e->framerate.den > 0 ? av_q2d(e->framerate) : 60.0;
            e->gop_size = (int)ImMax(1.0, floor(o.key_secs * fps + 0.5));
        }
    } else {
        e->sample_rate = av_buffersink_get_sample_rate(s);
        e->sample_fmt = (AVSampleFormat)av_buffersink_get_format(s);
        av_buffersink_get_ch_layout(s, &e->ch_layout);
        e->time_base = AVRational{1, e->sample_rate};
    }
    if (r->oc->oformat->flags & AVFMT_GLOBALHEADER) e->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    AVDictionary *opts = 0;
    if (o.opts[0] && av_dict_parse_string(&opts, o.opts, "=", " ", 0) < 0) {
        media_fail(r, "%s: bad options \"%s\"", o.encoder, o.opts);
        av_dict_free(&opts);
        return false;
    }
    int err = avcodec_open2(e, c, &opts);
    const AVDictionaryEntry *left = av_dict_iterate(opts, 0);
    if (err >= 0 && left) log_line("media: %s took no option %s", o.encoder, left->key);
    av_dict_free(&opts);
    if (err < 0) {
        char b[AV_ERROR_MAX_STRING_SIZE];
        media_fail(r, "opening %s for %s: %s", o.encoder, o.src, media_err(err, b));
        return false;
    }
    if (c->type == AVMEDIA_TYPE_AUDIO && e->frame_size && !(c->capabilities & AV_CODEC_CAP_VARIABLE_FRAME_SIZE))
        av_buffersink_set_frame_size(s, e->frame_size);
    MediaOStream &os = r->os[go->out];
    if (avcodec_parameters_from_context(os.st->codecpar, e) < 0) { media_fail(r, "out of memory"); return false; }
    os.st->time_base = e->time_base;
    os.src_tb = e->time_base;
    media_set_ready(r, go->out);
    return true;
}

// Builds the graph from its text: each unlinked input fed from the stream its label names, each unlinked output
// to the encoder of the job's output with that label; Clean's DeepFilterNet steps to their own ends (mic_df_link).
static bool media_build_graph(MediaGraph *g)
{
    MediaRun *r = g->r;
    g->graph = avfilter_graph_alloc();
    if (!g->graph) { media_fail(r, "out of memory"); return false; }
    AVFilterInOut *ins = 0, *outs = 0;
    int e = avfilter_graph_parse_ptr(g->graph, r->job->graph, &ins, &outs, 0);
    if (e < 0) {
        char b[AV_ERROR_MAX_STRING_SIZE];
        media_fail(r, "the filter graph: %s", media_err(e, b));
        return false;
    }
    bool ok = mic_df_link(g->graph, ins, outs, &g->df), df_in;
    if (!ok) media_fail(r, "the mic's Clean (DeepFilterNet) couldn't be linked into the graph");
    i32 n = 0, df_k;
    for (AVFilterInOut *p = ins; p && ok; p = p->next, n++) {
        if (mic_df_label(p->name, &df_in, &df_k)) continue;
        i32 in = 0, stream = 0;
        MediaGIn *gi = p->name && media_stream_spec(r, p->name, &in, &stream) ? media_gin(g, in, stream) : 0;
        if (!gi) {
            media_fail(r, "the graph reads [%s], which names no input", p->name ? p->name : "");
            ok = false;
        } else if (gi->src_count == COUNT(gi->src)) {
            media_fail(r, "the graph reads [%s] too often", p->name);
            ok = false;
        } else {
            ok = media_link_source(g, gi, p->filter_ctx, p->pad_idx, n);
        }
    }
    for (AVFilterInOut *p = outs; p && ok; p = p->next) {
        if (mic_df_label(p->name, &df_in, &df_k)) continue;
        MediaGOut *go = 0;
        for (i32 i = 0; i < g->gout_count; i++)
            if (p->name && !strcmp(r->job->out[g->gout[i].out].src, p->name)) go = &g->gout[i];
        if (!go || go->sink) {
            media_fail(r, "the graph's output [%s] goes nowhere", p->name ? p->name : "");
            ok = false;
        } else {
            ok = media_link_sink(g, go, p->filter_ctx, p->pad_idx);
        }
    }
    avfilter_inout_free(&ins);
    avfilter_inout_free(&outs);
    for (i32 i = 0; i < g->gout_count && ok; i++)
        if (!g->gout[i].sink) {
            media_fail(r, "the graph has no output [%s]", r->job->out[g->gout[i].out].src);
            ok = false;
        }
    if (!ok) return false;
    e = avfilter_graph_config(g->graph, 0);
    if (e < 0) {
        char b[AV_ERROR_MAX_STRING_SIZE];
        media_fail(r, "setting up the filter graph: %s", media_err(e, b));
        return false;
    }
    for (i32 i = 0; i < g->gout_count; i++) {
        MediaGOut *go = &g->gout[i];
        if (!media_open_encoder(g, go)) return false;
        go->g = g;
        go->pkt = av_packet_alloc();
        InitializeSRWLock(&go->lock);
        InitializeConditionVariable(&go->cv);
        go->thread = go->pkt ? CreateThread(0, 1 << 20, media_encoder_thread, go, 0, 0) : 0;
        if (!go->thread) {
            media_fail(r, "couldn't start an encoder thread");
            return false;
        }
        if (r->job->below_normal) SetThreadPriority(go->thread, THREAD_PRIORITY_BELOW_NORMAL);
    }
    AcquireSRWLockExclusive(&g->lock);
    g->built = true;
    ReleaseSRWLockExclusive(&g->lock);
    return true;
}

// Encodes `f` (0 = the end) for `go` on its encoder thread, queueing its packets.
static bool media_encode_now(MediaRun *r, MediaGOut *go, AVFrame *f)
{
    if (f && f->pict_type != AV_PICTURE_TYPE_NONE) f->pict_type = AV_PICTURE_TYPE_NONE;
    int e = avcodec_send_frame(go->enc, f);
    if (e < 0 && e != AVERROR_EOF) {
        char b[AV_ERROR_MAX_STRING_SIZE];
        media_fail(r, "encoding %s: %s", r->job->out[go->out].src, media_err(e, b));
        return false;
    }
    for (;;) {
        e = avcodec_receive_packet(go->enc, go->pkt);
        if (e == AVERROR(EAGAIN) || e == AVERROR_EOF) return true;
        if (e < 0) {
            char b[AV_ERROR_MAX_STRING_SIZE];
            media_fail(r, "encoding %s: %s", r->job->out[go->out].src, media_err(e, b));
            return false;
        }
        // A video packet without a length gets one frame's: the MP4 ends where the last packet's length does, and
        // the frame shown last is cut off when that packet has none.
        AVRational fr = go->enc->framerate;
        if (!go->pkt->duration && go->enc->codec_type == AVMEDIA_TYPE_VIDEO && fr.num > 0 && fr.den > 0)
            go->pkt->duration = av_rescale_q(1, AVRational{fr.den, fr.num}, go->enc->time_base);
        if (!media_push(r, go->out, go->pkt)) return false;
    }
}

static DWORD WINAPI media_encoder_thread(void *arg)
{
    MediaGOut *go = (MediaGOut *)arg;
    MediaRun *r = go->g->r;
    t_media_run = r;
    for (;;) {
        AcquireSRWLockExclusive(&go->lock);
        while (!go->count && !go->ended && !r->abort) SleepConditionVariableSRW(&go->cv, &go->lock, 50, 0);
        AVFrame *f = 0;
        bool end = false;
        if (go->count) {
            f = go->frames[go->head];
            go->head = (go->head + 1) % MEDIA_FRAMES;
            if (go->count-- == MEDIA_FRAMES) WakeAllConditionVariable(&go->cv); // the graph may wait
        } else {
            end = true;
        }
        ReleaseSRWLockExclusive(&go->lock);
        if (r->abort) {
            av_frame_free(&f);
            break;
        }
        bool ok = media_encode_now(r, go, f);
        av_frame_free(&f);
        if (!ok || end) break;
    }
    // Its stream is done, so the writer doesn't wait on it while the graph's inputs are still being copied
    media_finish_stream(r, go->out);
    t_media_run = 0;
    return 0;
}

// Hands `f` (0 = the end) to `go`'s encoder thread, waiting while its queue is full. False once the job stops.
static bool media_encode(MediaGraph *g, MediaGOut *go, AVFrame *f)
{
    MediaRun *r = g->r;
    AVFrame *mine = 0;
    if (f) {
        mine = av_frame_alloc();
        if (!mine) { media_fail(r, "out of memory"); return false; }
        av_frame_move_ref(mine, f);
    }
    AcquireSRWLockExclusive(&go->lock);
    while (mine && go->count == MEDIA_FRAMES && !r->abort) SleepConditionVariableSRW(&go->cv, &go->lock, 50, 0);
    bool ok = !r->abort;
    if (ok && mine) {
        go->frames[(go->head + go->count++) % MEDIA_FRAMES] = mine;
        mine = 0;
    } else if (ok) {
        go->ended = true;
    }
    if (go->count <= 1) WakeAllConditionVariable(&go->cv); // the encoder may wait
    ReleaseSRWLockExclusive(&go->lock);
    av_frame_free(&mine);
    return ok;
}

// Every frame the sinks hold, encoded. `request` pulls through the graph (at its end), else only what's there.
static bool media_drain_sinks(MediaGraph *g, bool request)
{
    // DeepFilterNet's steps first: at the end, each pulled through to its end, as the outputs wait on them
    if (request) while (mic_df_pump(&g->df, true)) {}
    else mic_df_pump(&g->df, false);
    for (i32 i = 0; i < g->gout_count; i++) {
        MediaGOut *go = &g->gout[i];
        while (!go->done) {
            int e = av_buffersink_get_frame_flags(go->sink, g->frame, request ? 0 : AV_BUFFERSINK_FLAG_NO_REQUEST);
            if (e == AVERROR(EAGAIN)) break;
            if (e == AVERROR_EOF) {
                go->done = true;
                if (!media_encode(g, go, 0)) return false;
                break;
            }
            if (e < 0) {
                char b[AV_ERROR_MAX_STRING_SIZE];
                media_fail(g->r, "the graph's [%s]: %s", g->r->job->out[go->out].src, media_err(e, b));
                return false;
            }
            // The sink's time base is the graph's; the encoder counts in its own
            AVRational tb = av_buffersink_get_time_base(go->sink);
            AVFrame *f = g->frame;
            if (f->pts != AV_NOPTS_VALUE) {
                // On the encoder's frames (with MediaOut.fps); two that land on one stay one frame apart
                f->pts = av_rescale_q(f->pts, tb, go->enc->time_base);
                if (go->last_pts != AV_NOPTS_VALUE && f->pts <= go->last_pts) f->pts = go->last_pts + 1;
                go->last_pts = f->pts;
            }
            if (f->duration) f->duration = av_rescale_q(f->duration, tb, go->enc->time_base);
            f->time_base = go->enc->time_base;
            if (!media_encode(g, go, f)) return false;
        }
    }
    return true;
}

static bool media_graph_run(MediaGraph *g)
{
    MediaRun *r = g->r;
    for (i32 i = 0; i < g->gin_count; i++) {
        if (!media_open_decoder(g, &g->gin[i])) return false;
    }
    // A reader for each input
    for (i32 in = 0; in < r->job->in_count; in++) {
        bool read = false;
        for (i32 i = 0; i < g->gin_count; i++) read |= g->gin[i].in == in;
        if (!read) continue;
        void **arg = (void **)malloc(2 * sizeof(void *));
        HANDLE t = arg ? CreateThread(0, 1 << 20, media_reader_thread, arg, CREATE_SUSPENDED, 0) : 0;
        if (!t) {
            free(arg);
            media_fail(r, "couldn't start a thread");
            return false;
        }
        arg[0] = g;
        arg[1] = (void *)(intptr_t)in;
        if (r->job->below_normal) SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
        g->readers[g->reader_count++] = t;
        ResumeThread(t);
    }
    // Each input stream's first frame shapes its source
    AcquireSRWLockExclusive(&g->lock);
    for (i32 i = 0; i < g->gin_count && !r->abort; i++)
        while (!g->gin[i].count && !g->gin[i].eof && !r->abort) SleepConditionVariableSRW(&g->cv, &g->lock, 50, 0);
    ReleaseSRWLockExclusive(&g->lock);
    if (r->abort || !media_build_graph(g)) return false;
    // Then the graph asks: the source that has gone hungry most often is fed next
    i32 idle = 0;
    while (!r->abort) {
        if (!media_drain_sinks(g, false)) return false;
        int e = avfilter_graph_request_oldest(g->graph);
        if (e == AVERROR_EOF) break;
        if (e >= 0) continue;
        if (e != AVERROR(EAGAIN)) {
            char b[AV_ERROR_MAX_STRING_SIZE];
            media_fail(r, "running the filter graph: %s", media_err(e, b));
            return false;
        }
        MediaGIn *feed = 0;
        u32 most = 0;
        for (i32 i = 0; i < g->gin_count; i++) {
            MediaGIn *gi = &g->gin[i];
            if (gi->closed) continue;
            u32 n = 0;
            for (i32 s = 0; s < gi->src_count; s++) n += av_buffersrc_get_nb_failed_requests(gi->src[s]);
            if (!feed || n > most) feed = gi, most = n;
        }
        if (!feed) {
            if (++idle > 3) break; // every input has ended: what the graph still holds comes out below
            continue;
        }
        idle = 0;
        if (!media_feed(g, feed)) return false;
    }
    return !r->abort && media_drain_sinks(g, true);
}

static DWORD WINAPI media_graph_thread(void *arg)
{
    MediaGraph *g = (MediaGraph *)arg;
    MediaRun *r = g->r;
    t_media_run = r;
    InitializeSRWLock(&g->lock);
    InitializeConditionVariable(&g->cv);
    g->frame = av_frame_alloc();
    if (!g->frame) media_fail(r, "out of memory");
    else media_graph_run(g);
    // The readers stop
    AcquireSRWLockExclusive(&g->lock);
    g->stop = true;
    WakeAllConditionVariable(&g->cv);
    ReleaseSRWLockExclusive(&g->lock);
    if (g->reader_count) WaitForMultipleObjects(g->reader_count, g->readers, TRUE, INFINITE);
    for (i32 i = 0; i < g->reader_count; i++) CloseHandle(g->readers[i]);
    // The encoders finish what they hold (or stop, on a failure); then the graph's streams are done
    for (i32 i = 0; i < g->gout_count; i++) {
        MediaGOut *go = &g->gout[i];
        if (!go->thread) continue;
        if (!go->ended) media_encode(g, go, 0);
        WaitForSingleObject(go->thread, INFINITE);
        CloseHandle(go->thread);
        for (i32 k = 0; k < go->count; k++) av_frame_free(&go->frames[(go->head + k) % MEDIA_FRAMES]);
        av_packet_free(&go->pkt);
    }
    // Copies that read from the graph's inputs, and anything not reached
    media_finish_streams(r, g->producer);
    for (i32 i = 0; i < g->gin_count; i++) {
        MediaGIn *gi = &g->gin[i];
        for (i32 k = 0; k < gi->count; k++) av_frame_free(&gi->q[(gi->head + k) % gi->cap]);
        free(gi->q);
        avcodec_free_context(&gi->dec);
        av_buffer_unref(&gi->hw_device);
    }
    for (i32 i = 0; i < g->gout_count; i++) avcodec_free_context(&g->gout[i].enc);
    avfilter_graph_free(&g->graph);
    mic_df_free(&g->df);
    av_frame_free(&g->frame);
    t_media_run = 0;
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// The run itself, on the calling thread: open, start the producers, write in time order, finish.

static bool media_open_input(MediaRun *r, i32 i)
{
    const MediaIn &mi = r->job->in[i];
    char path[MAX_PATH * 3];
    wide_to_utf8(mi.path.s, path, sizeof path);
    const AVInputFormat *fmt = 0;
    AVDictionary *opts = 0;
    if (mi.concat) {
        fmt = av_find_input_format("concat");
        av_dict_set(&opts, "safe", "0", 0);
    } else if (mi.format[0]) {
        fmt = av_find_input_format(mi.format);
    }
    int e = avformat_open_input(&r->in[i].fmt, path, fmt, &opts);
    av_dict_free(&opts);
    char b[AV_ERROR_MAX_STRING_SIZE];
    if (e < 0) {
        media_fail(r, "opening %s: %s", path, media_err(e, b));
        return false;
    }
    AVFormatContext *f = r->in[i].fmt;
    e = avformat_find_stream_info(f, 0);
    if (e < 0) {
        media_fail(r, "reading %s: %s", path, media_err(e, b));
        return false;
    }
    // As the command line does: timestamps start from the input's start (or the seek), then the offset
    i64 start = mi.seek_us != MEDIA_NONE ? mi.seek_us : 0;
    if (mi.seek_us == MEDIA_NONE && f->start_time != AV_NOPTS_VALUE) start += f->start_time;
    if (mi.seek_us != MEDIA_NONE) {
        i64 at = mi.seek_us + (f->start_time != AV_NOPTS_VALUE ? f->start_time : 0);
        e = avformat_seek_file(f, -1, INT64_MIN, at, at, 0);
        if (e < 0)
            log_line("media: %s: couldn't seek to %.3f s: %s", log_tag(path).s, mi.seek_us / 1e6, media_err(e, b));
        if (f->start_time != AV_NOPTS_VALUE) start = at;
    }
    r->in[i].offset_us = mi.offset_us - (mi.keep_ts ? 0 : start);
    r->in[i].end_us = mi.duration_us > 0 ? mi.offset_us + mi.duration_us : MEDIA_NONE;
    return true;
}

static void media_copy_chapters(MediaRun *r)
{
    MediaJob *j = r->job;
    if (j->chapters_from < 0 || j->chapters_from >= j->in_count) return;
    const AVFormatContext *f = r->in[j->chapters_from].fmt;
    i64 off_us = r->in[j->chapters_from].offset_us;
    for (u32 i = 0; i < f->nb_chapters; i++) {
        const AVChapter *c = f->chapters[i];
        AVChapter **list = (AVChapter **)av_realloc_array(r->oc->chapters, r->oc->nb_chapters + 1, sizeof *list);
        if (!list) return;
        r->oc->chapters = list;
        AVChapter *o = (AVChapter *)av_mallocz(sizeof *o);
        if (!o) return;
        i64 off = av_rescale_q(off_us, AV_TIME_BASE_Q, c->time_base);
        o->id = c->id;
        o->time_base = c->time_base;
        o->start = c->start + off;
        o->end = c->end + off;
        av_dict_copy(&o->metadata, c->metadata, 0);
        list[r->oc->nb_chapters++] = o;
    }
}

static bool media_setup_outputs(MediaRun *r, char *graph_inputs)
{
    MediaJob *j = r->job;
    char path[MAX_PATH * 3];
    wide_to_utf8(j->out_path.s, path, sizeof path);
    int e = avformat_alloc_output_context2(&r->oc, 0, j->out_format[0] ? j->out_format : 0, path);
    if (e < 0 || !r->oc) {
        media_fail(r, "no muxer for %s", path);
        return false;
    }
    for (i32 k = 0; k < j->meta_count; k++) av_dict_set(&r->oc->metadata, j->meta[k][0], j->meta[k][1], 0);
    for (i32 i = 0; i < j->out_count; i++) {
        const MediaOut &o = j->out[i];
        MediaOStream &os = r->os[i];
        os.st = avformat_new_stream(r->oc, 0);
        if (!os.st) { media_fail(r, "out of memory"); return false; }
        os.last_dts = AV_NOPTS_VALUE;
        os.next_dts = AV_NOPTS_VALUE;
        if (o.title[0]) {
            av_dict_set(&os.st->metadata, "title", o.title, 0);
            av_dict_set(&os.st->metadata, "handler_name", o.title, 0);
        }
        os.st->disposition = o.is_default ? AV_DISPOSITION_DEFAULT : 0;
        if (!o.copy) continue;
        i32 in = 0, s = 0;
        if (!media_stream_spec(r, o.src, &in, &s)) {
            media_fail(r, "copy of %s: no such stream", o.src);
            return false;
        }
        AVStream *ist = r->in[in].fmt->streams[s];
        if (avcodec_parameters_copy(os.st->codecpar, ist->codecpar) < 0) { media_fail(r, "out of memory"); return false; }
        // HEVC in an MP4 is tagged hvc1: Apple and browser players don't take the muxer's own choice, hev1
        bool hvc1 = ist->codecpar->codec_id == AV_CODEC_ID_HEVC && !strcmp(j->out_format, "mp4");
        os.st->codecpar->codec_tag = hvc1 ? MKTAG('h', 'v', 'c', '1') : 0;
        // A video copy with its frame rate given is put on its frames: the buffer's Matroska segments keep
        // milliseconds, which leave a 120 fps video's frames 8 and 9 ms by turns, and an MP4 then reads as a
        // variable frame rate. Each timestamp rounds to the frame it is, exactly below 1000 fps.
        bool on_frames = o.fps > 0 && ist->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
        os.st->time_base = on_frames ? AVRational{1, o.fps} : ist->time_base;
        os.frames = on_frames ? AVRational{1, o.fps} : AVRational{0, 0};
        os.last_frame = AV_NOPTS_VALUE;
        os.delay = ist->codecpar->video_delay;
        os.src_tb = ist->time_base;
        os.copy_offset = av_rescale_q(r->in[in].offset_us, AV_TIME_BASE_Q, ist->time_base);
        if (on_frames) os.st->avg_frame_rate = AVRational{o.fps, 1};
        else if (ist->avg_frame_rate.num) os.st->avg_frame_rate = ist->avg_frame_rate;
        MediaInput &mi = r->in[in];
        mi.copies[mi.copy_count] = i;
        mi.copy_src[mi.copy_count++] = s;
        os.ready = true;
    }
    media_copy_chapters(r);
    // An input read only for its chapters needs no thread
    if (j->chapters_from >= 0 && j->chapters_from < j->in_count) graph_inputs[j->chapters_from] |= 2;
    return true;
}

// The input streams the graph's labels name ("[1:a]"), each made a graph input, and their inputs marked.
static void media_graph_streams(MediaRun *r, MediaGraph *g, char *graph_inputs)
{
    for (const char *p = r->job->graph; p && *p; p++) {
        if (*p != '[' || !isdigit((u8)p[1])) continue;
        char label[32];
        i32 n = 0;
        for (const char *c = p + 1; *c && *c != ']' && n < (i32)sizeof label - 1; c++) label[n++] = *c;
        label[n] = 0;
        i32 in = 0, stream = 0;
        if (!media_stream_spec(r, label, &in, &stream) || media_gin(g, in, stream)) continue;
        MediaGIn *gi = &g->gin[g->gin_count++];
        gi->in = in;
        gi->stream = stream;
        graph_inputs[in] |= 1;
        if (g->gin_count == MEDIA_MAX_IN) break;
    }
}

static void media_set_thread_priority(HANDLE t, bool low)
{
    if (low) SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
}

// The packet to write next: the earliest at the front of a queue, once every stream still being filled has one.
// -1 = wait, -2 = all written.
static i32 media_next(MediaRun *r)
{
    i32 best = -1;
    i64 best_us = 0;
    bool any_open = false;
    for (i32 i = 0; i < r->job->out_count; i++) {
        const MediaOStream &o = r->os[i];
        if (!o.q.count) {
            if (!o.finished) return -1;
            continue;
        }
        any_open = true;
        const AVPacket *p = o.q.pkt[o.q.head];
        i64 ts = p->dts != AV_NOPTS_VALUE ? p->dts : p->pts;
        i64 us = ts == AV_NOPTS_VALUE ? INT64_MIN : av_rescale_q(ts, o.src_tb, AV_TIME_BASE_Q);
        if (best < 0 || us < best_us) best = i, best_us = us;
    }
    return any_open ? best : -2;
}

// Matroska keeps no decode times, so a stream with B-frames starts with packets that have none: they go a frame
// apart from its delay before the first frame, as the command line has them. Their own times would put the first
// frames out of order, and the frames between moved up behind them. Never past the packet's own time, which a delay
// read short (a B-pyramid) would give, and a muxer refuses.
static void media_fill_dts(MediaOStream &o, AVPacket *p)
{
    if (p->dts == AV_NOPTS_VALUE && p->pts != AV_NOPTS_VALUE) {
        p->dts = o.next_dts != AV_NOPTS_VALUE ? o.next_dts : p->pts - o.delay * (p->duration > 0 ? p->duration : 1);
        if (p->dts > p->pts) p->dts = p->pts;
    }
    if (p->dts != AV_NOPTS_VALUE) o.next_dts = p->dts + (p->duration > 0 ? p->duration : 1);
}

// Writes one packet of stream `i`, its timestamps in the file's terms and its decode times rising.
static bool media_write(MediaRun *r, i32 i, AVPacket *p, i64 *out_us)
{
    MediaOStream &o = r->os[i];
    media_fill_dts(o, p);
    // Through its frames first: the muxer may count in a time base of its own (an MP4's 1/15360 for 120 fps)
    if (o.frames.den) {
        av_packet_rescale_ts(p, o.src_tb, o.frames);
        if (p->duration <= 0) p->duration = 1;
        // Two packets on one frame (footage faster than the rate given): the later moves a whole frame on
        if (p->dts != AV_NOPTS_VALUE) {
            if (o.last_frame != AV_NOPTS_VALUE && p->dts <= o.last_frame) {
                i64 by = o.last_frame + 1 - p->dts;
                p->dts += by;
                if (p->pts != AV_NOPTS_VALUE) p->pts += by;
            }
            o.last_frame = p->dts;
        }
        av_packet_rescale_ts(p, o.frames, o.st->time_base);
    } else av_packet_rescale_ts(p, o.src_tb, o.st->time_base);
    p->stream_index = i;
    if (p->dts != AV_NOPTS_VALUE) {
        if (o.last_dts != AV_NOPTS_VALUE && p->dts <= o.last_dts) {
            p->dts = o.last_dts + 1;
            if (p->pts != AV_NOPTS_VALUE && p->pts < p->dts) p->pts = p->dts;
        }
        o.last_dts = p->dts;
        i64 us = av_rescale_q(p->pts != AV_NOPTS_VALUE ? p->pts : p->dts, o.st->time_base, AV_TIME_BASE_Q);
        if (us > *out_us) *out_us = us;
    }
    int e = av_interleaved_write_frame(r->oc, p);
    if (e < 0) {
        char b[AV_ERROR_MAX_STRING_SIZE];
        media_fail(r, "writing: %s", media_err(e, b));
        return false;
    }
    return true;
}

// Runs `j`. 0 = done, -2 = cancelled, -1 = failed (j->error says why). The output is removed unless done.
static i32 media_run(MediaJob *j)
{
    media_init();
    u64 started = GetTickCount64();
    j->error[0] = 0;
    j->first_ms = j->ran_ms = 0;
    MediaRun *r = (MediaRun *)calloc(1, sizeof(MediaRun));
    MediaGraph *g = (MediaGraph *)calloc(1, sizeof(MediaGraph));
    if (!r || !g) {
        free(r);
        free(g);
        snprintf(j->error, sizeof j->error, "out of memory");
        return -1;
    }
    r->job = j;
    InitializeSRWLock(&r->lock);
    InitializeConditionVariable(&r->data);
    InitializeConditionVariable(&r->space);
    char graph_inputs[MEDIA_MAX_IN] = {};
    bool opened = false, header = false, cancelled = false;
    i64 out_us = 0;
    t_media_run = r;
    for (i32 i = 0; i < j->in_count && !r->failed; i++) media_open_input(r, i);
    if (!r->failed && media_setup_outputs(r, graph_inputs)) {
        // The producers: the graph thread with its inputs, a thread for each input only copied
        g->r = r;
        g->producer = r->producer_count++;
        bool graph = j->graph && j->graph[0];
        for (i32 i = 0; i < j->out_count; i++) {
            if (j->out[i].copy) continue;
            if (!graph) { media_fail(r, "output %s needs a filter graph", j->out[i].src); break; }
            r->os[i].producer = g->producer;
            g->gout[g->gout_count].last_pts = AV_NOPTS_VALUE;
            g->gout[g->gout_count++].out = i;
        }
        if (graph) media_graph_streams(r, g, graph_inputs);
        for (i32 i = 0; i < j->in_count && !r->failed; i++) {
            MediaInput &mi = r->in[i];
            if (graph_inputs[i] & 1) {
                mi.producer = g->producer;
                for (i32 c = 0; c < mi.copy_count; c++) r->os[mi.copies[c]].producer = g->producer;
            } else {
                mi.producer = r->producer_count++;
                for (i32 c = 0; c < mi.copy_count; c++) r->os[mi.copies[c]].producer = mi.producer;
            }
        }
        if (graph && !r->failed) {
            HANDLE t = CreateThread(0, 1 << 20, media_graph_thread, g, 0, 0);
            if (t) media_set_thread_priority(t, j->below_normal), r->threads[r->thread_count++] = t;
            else media_fail(r, "couldn't start a thread");
        } else {
            media_finish_streams(r, g->producer);
        }
        for (i32 i = 0; i < j->in_count && !r->failed; i++) {
            if (graph_inputs[i] || !r->in[i].copy_count) continue;
            void **arg = (void **)malloc(2 * sizeof(void *));
            arg[0] = r;
            arg[1] = (void *)(intptr_t)i;
            HANDLE t = CreateThread(0, 1 << 20, media_copy_thread, arg, 0, 0);
            if (t) media_set_thread_priority(t, j->below_normal), r->threads[r->thread_count++] = t;
            else free(arg), media_fail(r, "couldn't start a thread");
        }
        opened = true;
    }

    // The writer: the header once every stream knows its codec, then packets in time order
    u64 last_report = 0, last_poll = 0;
    if (j->below_normal) media_set_thread_priority(GetCurrentThread(), true);
    AcquireSRWLockExclusive(&r->lock);
    while (opened && !r->abort) {
        u64 now = GetTickCount64();
        if (now - last_poll >= 50) {
            last_poll = now;
            ReleaseSRWLockExclusive(&r->lock);
            if (j->cancelled && j->cancelled(j->ctx)) cancelled = true;
            while (!cancelled && j->hold && j->hold(j->ctx)) {
                Sleep(50);
                if (j->cancelled && j->cancelled(j->ctx)) cancelled = true;
            }
            if (j->progress && header && now - last_report >= 100) {
                last_report = now;
                f64 secs = (now - started) / 1000.0;
                j->progress(j->ctx, out_us, secs > 0 ? out_us / 1e6 / secs : 0);
            }
            AcquireSRWLockExclusive(&r->lock);
            if (cancelled) {
                r->abort = true;
                WakeAllConditionVariable(&r->space);
                break;
            }
        }
        if (!header) {
            bool ready = true;
            for (i32 i = 0; i < j->out_count; i++) ready &= r->os[i].ready || r->os[i].finished;
            if (!ready) {
                r->writer_waiting = true;
                SleepConditionVariableSRW(&r->data, &r->lock, 50, 0);
                r->writer_waiting = false;
                continue;
            }
            for (i32 i = 0; i < j->out_count; i++)
                if (!r->os[i].ready) { r->abort = true; break; } // a producer stopped before its stream began
            if (r->abort) break;
            ReleaseSRWLockExclusive(&r->lock);
            bool ok = true;
            char path[MAX_PATH * 3];
            wide_to_utf8(j->out_path.s, path, sizeof path);
            if (!(r->oc->oformat->flags & AVFMT_NOFILE)) {
                int e = avio_open(&r->oc->pb, path, AVIO_FLAG_WRITE);
                if (e < 0) {
                    char b[AV_ERROR_MAX_STRING_SIZE];
                    media_fail(r, "writing %s: %s", path, media_err(e, b));
                    ok = false;
                }
            }
            if (ok) {
                AVDictionary *opts = 0;
                if (j->faststart) av_dict_set(&opts, "movflags", "+faststart", 0);
                int e = avformat_write_header(r->oc, &opts);
                av_dict_free(&opts);
                if (e < 0) {
                    char b[AV_ERROR_MAX_STRING_SIZE];
                    media_fail(r, "starting %s: %s", path, media_err(e, b));
                    ok = false;
                }
            }
            AcquireSRWLockExclusive(&r->lock);
            if (!ok) break;
            header = true;
            continue;
        }
        i32 next = media_next(r);
        if (next == -2) break;
        if (next == -1) {
            r->writer_waiting = true;
            SleepConditionVariableSRW(&r->data, &r->lock, 50, 0);
            r->writer_waiting = false;
            continue;
        }
        MediaQueue &q = r->os[next].q;
        AVPacket *p = q.pkt[q.head];
        q.head = (q.head + 1) % q.cap;
        if (q.count-- == MEDIA_QUEUE) WakeAllConditionVariable(&r->space); // its producer may wait
        ReleaseSRWLockExclusive(&r->lock);
        bool ok = media_write(r, next, p, &out_us);
        if (!j->first_ms) j->first_ms = GetTickCount64() - started;
        av_packet_free(&p);
        AcquireSRWLockExclusive(&r->lock);
        if (!ok) break;
    }
    r->abort = r->abort || r->failed || cancelled;
    bool stop = r->abort;
    r->abort = true; // the producers stop here either way
    WakeAllConditionVariable(&r->space);
    ReleaseSRWLockExclusive(&r->lock);
    WaitForMultipleObjects(r->thread_count, r->threads, TRUE, INFINITE);
    for (i32 i = 0; i < r->thread_count; i++) CloseHandle(r->threads[i]);
    if (header && !stop) {
        int e = av_write_trailer(r->oc); // with faststart, the second pass happens here
        if (e < 0) {
            char b[AV_ERROR_MAX_STRING_SIZE];
            media_fail(r, "finishing the file: %s", media_err(e, b));
        }
    }
    bool ok = header && !stop && !r->failed;
    bool wrote = r->oc && r->oc->pb;
    if (r->oc) {
        if (r->oc->pb) avio_closep(&r->oc->pb);
        avformat_free_context(r->oc);
    }
    if (!ok && wrote) DeleteFileW(j->out_path.s);
    for (i32 i = 0; i < j->out_count; i++) {
        MediaQueue &q = r->os[i].q;
        for (i32 k = 0; k < q.count; k++) av_packet_free(&q.pkt[(q.head + k) % q.cap]);
        free(q.pkt);
    }
    for (i32 i = 0; i < j->in_count; i++) avformat_close_input(&r->in[i].fmt);
    if (j->below_normal) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    if (!ok && !cancelled && !j->error[0]) snprintf(j->error, sizeof j->error, "it stopped before writing anything");
    if (j->progress && ok) j->progress(j->ctx, j->total_us > out_us ? j->total_us : out_us, 0);
    t_media_run = 0;
    free(r);
    free(g);
    j->ran_ms = GetTickCount64() - started;
    return ok ? 0 : cancelled ? -2 : -1;
}

// ---------------------------------------------------------------------------------------------------------------
// Probe: what a file holds.

static const i32 MEDIA_PROBE_STREAMS = 64, MEDIA_PROBE_CHAPTERS = 256;

struct MediaStreamInfo {
    char type;        // 'v', 'a', 's' or 'd' (data, attachments)
    char codec[24];
    i32  width, height;
    f64  fps;
    i32  rate, channels;
    char title[64];
    bool cover;       // an attached picture
};

struct MediaChapter {
    f64  start; // seconds
    char title[128];
};

struct MediaProbe {
    f64             duration; // seconds
    i64             bit_rate;
    MediaStreamInfo streams[MEDIA_PROBE_STREAMS];
    i32             stream_count;
    MediaChapter    chapters[MEDIA_PROBE_CHAPTERS];
    i32             chapter_count;
    char            title[256], genre[128], comment[1024], description[1024];
};

static void media_tag_copy(const AVDictionary *d, const char *key, char *out, i32 cap)
{
    const AVDictionaryEntry *e = av_dict_get(d, key, 0, 0);
    snprintf(out, cap, "%s", e ? e->value : "");
}

// The chapters of an opened file into `out`, up to `cap`. How many.
static i32 media_chapters_of(const AVFormatContext *f, MediaChapter *out, i32 cap)
{
    i32 n = 0;
    for (u32 i = 0; i < f->nb_chapters && n < cap; i++) {
        const AVChapter *c = f->chapters[i];
        out[n].start = c->start * av_q2d(c->time_base);
        media_tag_copy(c->metadata, "title", out[n].title, sizeof out[n].title);
        n++;
    }
    return n;
}

// A file's chapters from its header alone: no stream is probed and no frame decoded, so it's quick enough for the
// main thread. How many went into `out`; 0 when the file can't be read.
static i32 media_chapters(const Path &path, MediaChapter *out, i32 cap)
{
    media_init();
    char p[MAX_PATH * 3];
    wide_to_utf8(path.s, p, sizeof p);
    AVFormatContext *f = 0;
    if (avformat_open_input(&f, p, 0, 0) < 0) return 0;
    i32 n = media_chapters_of(f, out, cap);
    avformat_close_input(&f);
    return n;
}

// False if the file isn't media FFmpeg can read; `err` says why.
static bool media_probe(const Path &path, MediaProbe *out, char *err, i32 err_cap)
{
    media_init();
    memset(out, 0, sizeof *out);
    err[0] = 0;
    char p[MAX_PATH * 3];
    wide_to_utf8(path.s, p, sizeof p);
    AVFormatContext *f = 0;
    char b[AV_ERROR_MAX_STRING_SIZE];
    int e = avformat_open_input(&f, p, 0, 0);
    if (e < 0) {
        snprintf(err, err_cap, "%s", media_err(e, b));
        return false;
    }
    e = avformat_find_stream_info(f, 0);
    if (e < 0) {
        snprintf(err, err_cap, "%s", media_err(e, b));
        avformat_close_input(&f);
        return false;
    }
    out->duration = f->duration != AV_NOPTS_VALUE ? f->duration / 1e6 : 0;
    out->bit_rate = f->bit_rate;
    out->chapter_count = media_chapters_of(f, out->chapters, MEDIA_PROBE_CHAPTERS);
    media_tag_copy(f->metadata, "title", out->title, sizeof out->title);
    media_tag_copy(f->metadata, "genre", out->genre, sizeof out->genre);
    media_tag_copy(f->metadata, "comment", out->comment, sizeof out->comment);
    media_tag_copy(f->metadata, "description", out->description, sizeof out->description);
    for (u32 i = 0; i < f->nb_streams && out->stream_count < MEDIA_PROBE_STREAMS; i++) {
        const AVStream *st = f->streams[i];
        const AVCodecParameters *c = st->codecpar;
        MediaStreamInfo &s = out->streams[out->stream_count++];
        s.type = c->codec_type == AVMEDIA_TYPE_VIDEO ? 'v' : c->codec_type == AVMEDIA_TYPE_AUDIO ? 'a'
                 : c->codec_type == AVMEDIA_TYPE_SUBTITLE                                       ? 's'
                                                                                                : 'd';
        str_set(s.codec, avcodec_get_name(c->codec_id));
        s.width = c->width;
        s.height = c->height;
        AVRational fr = av_guess_frame_rate(f, (AVStream *)st, 0);
        s.fps = fr.num && fr.den ? av_q2d(fr) : 0;
        s.rate = c->sample_rate;
        s.channels = c->ch_layout.nb_channels;
        s.cover = (st->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0;
        media_tag_copy(st->metadata, "title", s.title, sizeof s.title);
        if (!s.title[0]) media_tag_copy(st->metadata, "handler_name", s.title, sizeof s.title);
    }
    avformat_close_input(&f);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Scrubbing and stills, in a long-lived export worker (EXPORT_SCRUB): one frame per ask. A few decoders stay open,
// each where it last stopped, so a drag that moves on decodes only the frames in between. The pictures it gave, and
// one every SCRUB_CHECKPOINT seconds of what it decoded on the way, are kept to give again at once. The frame "at" a
// time is the one showing then: the last at or before it; the first frame before the start, the last past the end.
// Times are seconds from the file's start.

static const i32 SCRUB_DECODERS = 2, SCRUB_SHOTS = 96;
static const i64 SCRUB_SHOT_BYTES = 64ll << 20;
static const f64 SCRUB_CHECKPOINT = 0.2;
// Decoding on is quicker than a seek this close, keyframe or not; with no index, as far as one buffer segment
static const f64 SCRUB_WALK = 0.3, SCRUB_WALK_BLIND = 2.5;

struct ScrubAsk {
    Path file;
    f64  at;
    f32  near_s;       // a picture kept this close to `at` will do; 0: only the frame at it
    i32  max_w, max_h; // fitted inside; 0 = as it is
    u8   hw;           // decoded on the GPU (D3D11VA) where it can be
    u8   pool;         // answered by the decoder pool (spool_frame): the full recording is shown
    u32  cache_mb;     // the decoder pool's frame cache (scrub_cache_mb); scrub_ask fills it in
    u8   light;        // the decoder pool decodes on one decoder (scrub_light); scrub_ask fills it in
};

// Where an answer's time went, in ms (for the tests)
struct ScrubTimes {
    f32 open, decode, down, scale; // opening the file, decoding, copying from the GPU, scaling to BGRA
    i32 decoded;                   // frames decoded
    f32 gpu_wait;                  // of down: waiting for the GPU to finish decoding up to the frame
};

struct ScrubAnswer {
    u8         ok;
    u8         gpu; // the frame was decoded on the GPU
    i32        w, h; // the BGRA pixels that follow
    f64        t;    // the time of the frame given
    ScrubTimes took;
    char       err[256];
};

// A file being read. A short one (a buffer segment) is read whole when it opens, its video packets
// kept, so a seek is picking the keyframe before a time; a longer one is read as it's decoded, seeking in the file.
struct ScrubDec {
    Path             path;
    bool             open;
    AVFormatContext *f; // a longer file's; 0 for a short one
    AVCodecContext  *dec;
    i32              vs;
    AVPacket       **pk; // a short file's video packets, and the next to decode
    i32              pk_n, pk_cap, next;
    f64              start_s, tb;
    bool             fresh, eof; // just opened, at the start; the decoder was told the file ended
    AVFrame         *best;       // the last frame decoded at or before the last ask
    AVFrame         *ahead;      // the frame decoded after it
    u64              used;
};

static const i64 SCRUB_WHOLE_BYTES = 32ll << 20; // files this small are read whole

struct ScrubShot {
    u64 file; // fnv64 of the path
    i32 max_w, max_h;
    f64 t, end; // it shows from t to end
    i32 w, h;
    u8 *px;
    u64 used;
    bool gpu; // decoded on the GPU
};

// How far a kept picture is from `at`, in seconds: 0 if it's the frame showing then. A frame's time comes from its
// pts and can sit a hair past the time asked for; one within SCRUB_SAME of `at` is the frame at it, as the decoders
// take it when they walk to `at`.
static const f64 SCRUB_SAME = 0.0005;
static f64 scrub_shot_off(const ScrubShot &k, f64 at)
{
    return at + SCRUB_SAME < k.t ? k.t - at : at < k.end ? 0 : at - k.t;
}

struct ScrubState {
    ScrubDec     dec[SCRUB_DECODERS];
    ScrubShot    shot[SCRUB_SHOTS];
    i64          shot_bytes;
    u64          clock;
    AVBufferRef *hw_device;
    bool         hw_tried;
    AVPacket    *pkt;
    AVFrame     *sw; // a GPU frame copied down
    SwsContext  *sws;
    struct PvShrink *shrink; // the GPU's shrink of D3D11 frames (preview.cpp), 0 until one is kept
    bool         no_shrink;  // the GPU couldn't: they're copied down whole
    ScrubTimes   took;       // this ask's
};

struct PvShrink;
static PvShrink *pv_shrink_new();                                          // preview.cpp
static void pv_shrink_free(PvShrink *k);                                   // preview.cpp
static bool pv_shrink(PvShrink *k, const AVFrame *in, i32 w, i32 h, u8 *bgra, f32 *wait_ms); // preview.cpp

static f64 scrub_ms()
{
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (f64)c.QuadPart * 1000.0 / (f64)f.QuadPart;
}

// The file `d` read let go of, its packets and frames freed; its decoder too unless `keep` (it's returned then)
static AVCodecContext *scrub_dec_drop(ScrubDec *d, bool keep)
{
    av_frame_free(&d->best);
    av_frame_free(&d->ahead);
    for (i32 i = 0; i < d->pk_n; i++) av_packet_free(&d->pk[i]);
    free(d->pk);
    avformat_close_input(&d->f);
    AVCodecContext *dec = d->dec;
    if (!keep) avcodec_free_context(&dec);
    *d = {};
    return dec;
}

static void scrub_dec_close(ScrubDec *d) { scrub_dec_drop(d, false); }

static void scrub_free(ScrubState *s)
{
    for (ScrubDec &d : s->dec) scrub_dec_close(&d);
    for (ScrubShot &k : s->shot) free(k.px);
    pv_shrink_free(s->shrink);
    free(s->shrink);
    av_buffer_unref(&s->hw_device);
    av_packet_free(&s->pkt);
    av_frame_free(&s->sw);
    sws_freeContext(s->sws);
    *s = {};
}

static f64 scrub_t(const ScrubDec *d, const AVFrame *fr)
{
    i64 pts = fr->best_effort_timestamp != AV_NOPTS_VALUE ? fr->best_effort_timestamp : fr->pts;
    return pts == AV_NOPTS_VALUE ? -1 : pts * d->tb - d->start_s;
}

// A small file's video packets read into `d` and the file closed; its time starts at its first packet
static void scrub_read_whole(ScrubDec *d)
{
    AVPacket *k = av_packet_alloc();
    f64 first = 1e300;
    while (k && av_read_frame(d->f, k) >= 0) {
        i64 ts = k->pts != AV_NOPTS_VALUE ? k->pts : k->dts;
        if (ts != AV_NOPTS_VALUE) first = ImMin(first, ts * av_q2d(d->f->streams[k->stream_index]->time_base));
        if (k->stream_index != d->vs) {
            av_packet_unref(k);
            continue;
        }
        if (d->pk_n == d->pk_cap) {
            i32 cap = d->pk_cap ? d->pk_cap * 2 : 256;
            AVPacket **grown = (AVPacket **)realloc(d->pk, cap * sizeof *grown);
            if (!grown) break;
            d->pk = grown, d->pk_cap = cap;
        }
        d->pk[d->pk_n++] = k;
        k = av_packet_alloc();
    }
    av_packet_free(&k);
    avformat_close_input(&d->f);
    d->start_s = first < 1e300 ? first : 0;
}

// Opens `path` in `d`, in place of what it had. The decoder it had goes on with the new file when its video is
// coded the same (one run's segments are): a GPU decoder takes ~35 ms to set up, a short file ~1 ms to read.
static bool scrub_open(ScrubState *s, ScrubDec *d, const Path &path, bool hw, char *err, i32 err_cap)
{
    AVCodecContext *had = scrub_dec_drop(d, true);
    char p[MAX_PATH * 3], b[AV_ERROR_MAX_STRING_SIZE];
    wide_to_utf8(path.s, p, sizeof p);
    d->path = path;
    d->open = true;
    int e = avformat_open_input(&d->f, p, 0, 0);
    // A small file of video alone (a buffer segment) is read whole, so it needs no probing (which
    // decodes a frame: ~30 ms at 1440p) when its header says how its video is coded, as Matroska's does; its time
    // starts at its first packet's. A file with sound is probed: its start allows for the sound encoder's priming.
    i64 size = e < 0 ? 0 : avio_size(d->f->pb);
    bool whole = size > 0 && size <= SCRUB_WHOLE_BYTES;
    for (u32 i = 0; whole && i < d->f->nb_streams; i++)
        whole = d->f->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
    if (e >= 0 && !whole && avformat_find_stream_info(d->f, 0) < 0) e = AVERROR_INVALIDDATA;
    if (e < 0) {
        snprintf(err, err_cap, "%s", e == AVERROR_INVALIDDATA ? "unreadable" : media_err(e, b));
        avcodec_free_context(&had);
        return false;
    }
    d->vs = av_find_best_stream(d->f, AVMEDIA_TYPE_VIDEO, -1, -1, 0, 0);
    if (d->vs >= 0 && whole && !d->f->streams[d->vs]->codecpar->width) { // the header doesn't say: probed after all
        whole = avformat_find_stream_info(d->f, 0) >= 0;
        d->vs = whole ? av_find_best_stream(d->f, AVMEDIA_TYPE_VIDEO, -1, -1, 0, 0) : -1;
    }
    if (d->vs < 0) {
        snprintf(err, err_cap, "no picture");
        avcodec_free_context(&had);
        return false;
    }
    for (u32 i = 0; !whole && i < d->f->nb_streams; i++)
        if ((i32)i != d->vs) d->f->streams[i]->discard = AVDISCARD_ALL;
    AVStream *st = d->f->streams[d->vs];
    const AVCodecParameters *par = st->codecpar;
    d->tb = av_q2d(st->time_base);
    d->start_s = d->f->start_time != AV_NOPTS_VALUE ? d->f->start_time / 1e6 : 0;
    d->fresh = true;
    // A picture of 720 lines or fewer decodes quicker on the CPU than on the GPU, frame by frame: slices on every core,
    // no frames held back as frame threading does.
    bool lite = par->height <= 720;
    if (lite) hw = false;
    if (hw && !s->hw_tried) {
        s->hw_tried = true;
        if (gpu_device_new(&s->hw_device) < 0)
            log_line("scrub: no D3D11 decoding here; decoding on the CPU");
    }
    hw = hw && s->hw_device;
    if (had && had->codec_id == par->codec_id && had->width == par->width && had->height == par->height &&
        (had->hw_device_ctx != 0) == hw && had->extradata_size == par->extradata_size &&
        (!par->extradata_size || !memcmp(had->extradata, par->extradata, par->extradata_size))) {
        d->dec = had;
        avcodec_flush_buffers(d->dec);
        d->dec->pkt_timebase = st->time_base;
        if (whole) scrub_read_whole(d);
        return true;
    }
    avcodec_free_context(&had);
    const AVCodec *c = media_decoder(par->codec_id, hw ? s->hw_device : 0);
    d->dec = c ? avcodec_alloc_context3(c) : 0;
    if (!d->dec || avcodec_parameters_to_context(d->dec, par) < 0) {
        snprintf(err, err_cap, "no decoder for %s", avcodec_get_name(par->codec_id));
        return false;
    }
    d->dec->pkt_timebase = st->time_base;
    if (hw) {
        d->dec->hw_device_ctx = av_buffer_ref(s->hw_device);
        d->dec->get_format = media_hw_format; // the CPU for what the GPU can't decode
        d->dec->extra_hw_frames = 2;          // best and ahead are held
    }
    // The GPU decodes a frame at a time: frame threading would hold frames back. On the CPU, Rekodr's 1440p footage
    // is about 11 ms a frame on one thread, ~4x quicker on every core; the worker runs below normal priority, so a
    // game still comes first.
    d->dec->thread_count = hw ? 1 : 0;
    if (lite) d->dec->thread_type = FF_THREAD_SLICE;
    if (avcodec_open2(d->dec, c, 0) < 0) {
        snprintf(err, err_cap, "no decoder for %s", avcodec_get_name(par->codec_id));
        return false;
    }
    if (whole) scrub_read_whole(d);
    return true;
}

// The next frame decoded, from av_frame_alloc. False at the end.
static bool scrub_next(ScrubState *s, ScrubDec *d, AVFrame **out)
{
    AVFrame *fr = av_frame_alloc();
    while (fr) {
        int e = avcodec_receive_frame(d->dec, fr);
        if (e >= 0) {
            s->took.decoded++;
            d->fresh = false;
            *out = fr;
            return true;
        }
        if (e != AVERROR(EAGAIN) || d->eof) break;
        if (!d->f) {
            if (d->next < d->pk_n) avcodec_send_packet(d->dec, d->pk[d->next++]);
            else avcodec_send_packet(d->dec, 0), d->eof = true;
            continue;
        }
        if (av_read_frame(d->f, s->pkt) < 0) {
            avcodec_send_packet(d->dec, 0);
            d->eof = true;
            continue;
        }
        if (s->pkt->stream_index == d->vs) avcodec_send_packet(d->dec, s->pkt);
        av_packet_unref(s->pkt);
    }
    av_frame_free(&fr);
    return false;
}

// To the keyframe at or before `at` (the first, for a time before it).
// The packet of a short file's last keyframe at or before `at` (the first packet, for a time before them all)
static i32 scrub_key_before(const ScrubDec *d, f64 at)
{
    i32 k = 0;
    for (i32 i = 0; i < d->pk_n; i++) {
        const AVPacket *p = d->pk[i];
        i64 ts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
        if (ts != AV_NOPTS_VALUE && ts * d->tb - d->start_s > at + 0.0005) break;
        if (p->flags & AV_PKT_FLAG_KEY) k = i;
    }
    return k;
}

static void scrub_seek(ScrubDec *d, f64 at)
{
    i64 ts = (i64)floor((d->start_s + (at > 0 ? at : 0)) / d->tb);
    if (!d->f) d->next = scrub_key_before(d, at);
    else if (avformat_seek_file(d->f, d->vs, INT64_MIN, ts, ts, 0) < 0)
        avformat_seek_file(d->f, d->vs, INT64_MIN, ts, INT64_MAX, 0);
    avcodec_flush_buffers(d->dec);
    av_frame_free(&d->best);
    av_frame_free(&d->ahead);
    d->fresh = d->eof = false;
}

// Whether `d` gets to `at` by decoding on from where it is: it isn't past it, and no keyframe lies between that a
// seek would start nearer from.
static bool scrub_walks(const ScrubDec *d, f64 at)
{
    if (d->best && scrub_t(d, d->best) > at) return false;
    const AVFrame *last = d->ahead ? d->ahead : d->best;
    if (!last && !d->fresh) return false;
    f64 cur = last ? scrub_t(d, last) : 0;
    if (!d->f) { // no keyframe between: a seek would start no nearer
        const AVPacket *k = d->pk_n ? d->pk[scrub_key_before(d, at)] : 0;
        i64 ts = k ? (k->pts != AV_NOPTS_VALUE ? k->pts : k->dts) : AV_NOPTS_VALUE;
        return ts == AV_NOPTS_VALUE || ts * d->tb - d->start_s <= cur + 0.0005;
    }
    if (at - cur < SCRUB_WALK) return true;
    AVStream *st = d->f->streams[d->vs];
    const AVIndexEntry *k =
        avformat_index_get_entry_from_timestamp(st, (i64)floor((d->start_s + at) / d->tb), AVSEEK_FLAG_BACKWARD);
    if (!k) return at - cur < SCRUB_WALK_BLIND;
    return k->timestamp * d->tb - d->start_s <= cur + 0.0005;
}

// Keeps frame `fr` of `d`, showing from its time to `end`, scaled for `a`, in place of the least recently used once
// the shots are full. 0 if it can't be converted.
static ScrubShot *scrub_keep(ScrubState *s, u64 file, const ScrubAsk &a, const ScrubDec *d, AVFrame *fr, f64 end,
                             char *err, i32 err_cap)
{
    f64 t = scrub_t(d, fr);
    for (ScrubShot &k : s->shot)
        if (k.px && k.file == file && k.max_w == a.max_w && k.max_h == a.max_h && fabs(k.t - t) < 0.0005) {
            if (end > k.end) k.end = end;
            k.used = ++s->clock;
            return &k;
        }
    i32 sw = fr->width, sh = fr->height, dw = sw, dh = sh;
    if (a.max_w > 0 && a.max_h > 0 && (sw > a.max_w || sh > a.max_h)) {
        if ((i64)sw * a.max_h > (i64)sh * a.max_w) dw = a.max_w, dh = (i32)((i64)sh * a.max_w / sw);
        else dh = a.max_h, dw = (i32)((i64)sw * a.max_h / sh);
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
    }
    i64 bytes = (i64)dw * dh * 4;
    u8 *px = (u8 *)malloc((size_t)bytes);
    if (!px) {
        snprintf(err, err_cap, "couldn't convert the picture");
        return 0;
    }
    f64 t0 = scrub_ms();
    bool gpu = fr->format == AV_PIX_FMT_D3D11;
    if (gpu && !s->no_shrink && !s->shrink) s->shrink = pv_shrink_new();
    if (gpu && !s->no_shrink && s->shrink && pv_shrink(s->shrink, fr, dw, dh, px, &s->took.gpu_wait)) {
        s->took.down += (f32)(scrub_ms() - t0);
    } else {
        if (gpu && !s->no_shrink) {
            s->no_shrink = true;
            log_line("scrub: the GPU can't shrink the frames; they're copied down whole");
        }
        const AVFrame *src = fr;
        if (gpu) {
            av_frame_unref(s->sw);
            if (av_hwframe_transfer_data(s->sw, fr, 0) < 0) {
                free(px);
                snprintf(err, err_cap, "couldn't copy the picture from the GPU");
                return 0;
            }
            src = s->sw;
        }
        f64 t1 = scrub_ms();
        s->took.down += (f32)(t1 - t0);
        s->sws = sws_getCachedContext(s->sws, sw, sh, (AVPixelFormat)src->format, dw, dh, AV_PIX_FMT_BGRA,
                                      SWS_BILINEAR, 0, 0, 0);
        if (!s->sws) {
            free(px);
            snprintf(err, err_cap, "couldn't convert the picture");
            return 0;
        }
        u8 *dst[1] = {px};
        int stride[1] = {dw * 4};
        media_sws_colours(s->sws, fr);
        sws_scale(s->sws, src->data, src->linesize, 0, sh, dst, stride);
        s->took.scale += (f32)(scrub_ms() - t1);
    }
    ScrubShot *slot = 0;
    for (;;) { // a free slot with room, else the oldest let go
        ScrubShot *old = 0;
        for (ScrubShot &k : s->shot) {
            if (!k.px && !slot) slot = &k;
            if (k.px && (!old || k.used < old->used)) old = &k;
        }
        if (slot && s->shot_bytes + bytes <= SCRUB_SHOT_BYTES) break;
        if (!old) break;
        s->shot_bytes -= (i64)old->w * old->h * 4;
        free(old->px);
        *old = {};
    }
    if (!slot) {
        free(px);
        snprintf(err, err_cap, "no room for the picture");
        return 0;
    }
    *slot = {file, a.max_w, a.max_h, t, end, dw, dh, px, ++s->clock, fr->format == AV_PIX_FMT_D3D11};
    s->shot_bytes += bytes;
    return slot;
}

// The frame at a.at: kept, or decoded. 0 with ans->err if there's none.
static const ScrubShot *scrub_frame(ScrubState *s, const ScrubAsk &a, ScrubAnswer *ans)
{
    media_init();
    *ans = {};
    s->took = {};
    f64 t0 = scrub_ms();
    if (!s->pkt) s->pkt = av_packet_alloc();
    if (!s->sw) s->sw = av_frame_alloc();
    u64 file = fnv64(a.file.s, wcslen(a.file.s) * sizeof(wchar_t));
    ScrubShot *hit = 0;
    f64 off = 1e9;
    for (ScrubShot &k : s->shot) {
        if (!k.px || k.file != file || k.max_w != a.max_w || k.max_h != a.max_h) continue;
        f64 o = scrub_shot_off(k, a.at);
        if (o < off && (o == 0 || o <= a.near_s)) hit = &k, off = o;
    }
    if (hit) {
        hit->used = ++s->clock;
        *ans = {1, hit->gpu, hit->w, hit->h, hit->t};
        return hit;
    }

    ScrubDec *d = 0;
    for (ScrubDec &x : s->dec)
        if (x.open && !_wcsicmp(x.path.s, a.file.s)) d = &x;
    if (!d) {
        for (ScrubDec &x : s->dec)
            if (!d || x.used < d->used) d = &x;
        f64 o0 = scrub_ms();
        bool opened = scrub_open(s, d, a.file, a.hw != 0, ans->err, sizeof ans->err);
        s->took.open = (f32)(scrub_ms() - o0);
        if (!opened) {
            scrub_dec_close(d);
            return 0;
        }
    }
    d->used = ++s->clock;
    if (!scrub_walks(d, a.at)) scrub_seek(d, a.at);
    // On to the frame at a.at, keeping one each SCRUB_CHECKPOINT seconds on the way
    for (;;) {
        if (d->ahead) {
            f64 t = scrub_t(d, d->ahead);
            if (t > a.at + 0.0005) break;
            if (d->best && floor(t / SCRUB_CHECKPOINT) != floor(scrub_t(d, d->best) / SCRUB_CHECKPOINT) &&
                a.at - t > SCRUB_CHECKPOINT / 2)
                scrub_keep(s, file, a, d, d->ahead, t + 0.001, ans->err, sizeof ans->err);
            av_frame_free(&d->best);
            d->best = d->ahead;
            d->ahead = 0;
        }
        AVFrame *n = 0;
        if (!scrub_next(s, d, &n)) break;
        d->ahead = n;
    }
    AVFrame *fr = d->best ? d->best : d->ahead;
    if (!fr) {
        snprintf(ans->err, sizeof ans->err, "no frame at %.3f s", a.at);
        return 0;
    }
    f64 end = fr == d->best && d->ahead ? scrub_t(d, d->ahead) : d->eof ? 1e18 : scrub_t(d, fr) + 0.001;
    ScrubShot *k = scrub_keep(s, file, a, d, fr, end, ans->err, sizeof ans->err);
    if (!k) return 0;
    *ans = {1, k->gpu, k->w, k->h, k->t};
    ans->took = s->took;
    ans->took.decode = (f32)(scrub_ms() - t0) - s->took.open - s->took.down - s->took.scale;
    return k;
}

// ---------------------------------------------------------------------------------------------------------------
// For asks with `pool` or with REKODR_SCRUB_POOL set. A pool of
// decoders, each on a thread of its own with its own place in the file. An ask goes to the decoder that gets there soonest: one already behind it with
// no keyframe between, else an idle one (it seeks), else the one given work longest ago. Each decoder keeps the
// keyframe it seeks to and a checkpoint every SCRUB_CHECKPOINT on its way. While dragging (near_s > 0) the answer is
// the nearest picture ready after REKODR_SCRUB_WAIT ms (10 by default); the decoders go on toward their targets
// meanwhile, so later asks find more ready. An exact ask (near_s 0) waits for its frame.

// SPOOL_SHOTS slots hold up to the scrub_cache_mb of the last ask; at the largest step, 2 GB of 640x360 frames
static const i32 SPOOL_MAX = 16, SPOOL_SHOTS = 2560;

struct SpoolDec {
    ScrubState conv; // its decoding scratch and GPU shrink; the GPU device is the pool's
    ScrubDec   d;
    // under the pool's lock:
    bool has;    // a target to decode to
    u64  gen;    // bumped with each new target
    f64  target;
    f64  pos;    // the time of its last decoded frame, -1 with none
    u64  given;  // when it was last given a target (the pool's clock)
    bool opened; // it has a decoder open
    bool drag;   // the target is a drag's (near), not an exact ask's
};

static struct {
    SRWLOCK            lock;
    CONDITION_VARIABLE work, ready;
    i32                n, wait_ms;
    SpoolDec           dec[SPOOL_MAX];
    ScrubShot          shot[SPOOL_SHOTS];
    i64                shot_bytes, cap_bytes;
    u64                clock;
    AVBufferRef       *hw_device;
    Path               file;
    u64                file_key;
    i32                max_w, max_h;
    AVFormatContext   *index; // the file opened for its keyframe index
    i32                index_vs;
    f64                index_start, index_tb;
    u32                seeks, walks, retargets, cancels;
    f64                open_ms; // decoders opened, and the time it took
    u32                opens;
    f64                stale_s; // a decoder's target this far from the newest ask is dropped
    f64                keys_s;  // REKODR_SCRUB_KEYS: a drag ask this far past the keyframe gets the keyframe alone
    bool               dynamic;
    i32                cap, live, most, closes, held; // the dynamic pool's cap, decoders open now and at most
    u64                parked; // the clock when the fixed pool was parked: those targets are never dropped
    bool               light;  // the last ask's ScrubAsk.light: only the first decoder is given work
} g_spool;

// REKODR_SCRUB_POOL: a number for that many decoders, all opened at once and parked spread over the file; "dyn" (or
// unset, for asks with `pool`) for a dynamic pool, which opens one only when an ask needs a decoder at a new spot,
// closes one idle for SPOOL_IDLE_MS, and stops opening more at spool_cap's count or while the GPU's decoder is
// SPOOL_BUSY % busy.
static const u32 SPOOL_IDLE_MS = 5000;
// While a game's window is in front (Ui.game_front): nothing is asked of the pool, and an idle decoder closes after
// SPOOL_QUIET_MS, freeing its GPU memory, in any pool
static volatile bool g_scrub_quiet;
static const u32 SPOOL_QUIET_MS = 2000;
static const i32 SPOOL_BUSY = 90;

static i32 spool_count()
{
    char v[16] = {};
    if (!GetEnvironmentVariableA("REKODR_SCRUB_POOL", v, sizeof v)) return 0;
    if (!strcmp(v, "dyn")) return SPOOL_MAX;
    i32 n = atoi(v);
    return n < 0 ? 0 : n > SPOOL_MAX ? SPOOL_MAX : n;
}

// The GPU decoder's load (NVML, NVIDIA only): percent busy over its last sample period; -1 when it can't be read
typedef int (*SpoolNvmlInit)();
typedef int (*SpoolNvmlHandle)(unsigned, void **);
typedef int (*SpoolNvmlUtil)(void *, unsigned *, unsigned *);
static i32 spool_decoder_load()
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    static SpoolNvmlUtil util;
    static void *dev;
    InitOnceExecuteOnce(&once, [](PINIT_ONCE, PVOID, PVOID *) -> BOOL {
        HMODULE m = LoadLibraryExW(L"nvml.dll", 0, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) return TRUE;
        SpoolNvmlInit init = (SpoolNvmlInit)(void *)GetProcAddress(m, "nvmlInit_v2");
        SpoolNvmlHandle handle = (SpoolNvmlHandle)(void *)GetProcAddress(m, "nvmlDeviceGetHandleByIndex_v2");
        SpoolNvmlUtil u = (SpoolNvmlUtil)(void *)GetProcAddress(m, "nvmlDeviceGetDecoderUtilization");
        if (init && handle && u && init() == 0 && handle(0, &dev) == 0) util = u;
        return TRUE;
    }, 0, 0);
    unsigned pct = 0, period = 0;
    return util && util(dev, &pct, &period) == 0 ? (i32)pct : -1;
}

// How many decoders the machine takes: no more than its CPU threads (each decoder is a thread), nor than fit in a
// quarter of the GPU memory free now at SPOOL_DEC_MB each, nor SPOOL_MAX
static const i64 SPOOL_DEC_MB = 120;
static i32 spool_cap(AVBufferRef *hw)
{
    i32 cap = ImMin((i32)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS), SPOOL_MAX);
    if (!hw) return ImMin(cap, 2);
    AVD3D11VADeviceContext *dc = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)hw->data)->hwctx;
    IDXGIDevice *xd = 0;
    IDXGIAdapter *ad = 0;
    IDXGIAdapter3 *a3 = 0;
    if (SUCCEEDED(dc->device->QueryInterface(IID_PPV_ARGS(&xd))) && SUCCEEDED(xd->GetAdapter(&ad)) &&
        SUCCEEDED(ad->QueryInterface(IID_PPV_ARGS(&a3)))) {
        DXGI_QUERY_VIDEO_MEMORY_INFO mi = {};
        if (SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi)) &&
            mi.Budget > mi.CurrentUsage) {
            i64 fit = (i64)((mi.Budget - mi.CurrentUsage) / 4 / (SPOOL_DEC_MB << 20));
            cap = (i32)ImMax((i64)1, ImMin((i64)cap, fit));
        }
    }
    if (a3) a3->Release();
    if (ad) ad->Release();
    if (xd) xd->Release();
    return cap;
}

// fr as BGRA fitted in max_w x max_h, with s's shrink or scaler; 0 if it can't be converted
static u8 *spool_convert(ScrubState *s, AVFrame *fr, i32 max_w, i32 max_h, i32 *w, i32 *h)
{
    i32 sw = fr->width, sh = fr->height, dw = sw, dh = sh;
    if (max_w > 0 && max_h > 0 && (sw > max_w || sh > max_h)) {
        if ((i64)sw * max_h > (i64)sh * max_w) dw = max_w, dh = (i32)((i64)sh * max_w / sw);
        else dh = max_h, dw = (i32)((i64)sw * max_h / sh);
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
    }
    u8 *px = (u8 *)malloc((size_t)dw * dh * 4);
    if (!px) return 0;
    f64 t0 = scrub_ms();
    bool gpu = fr->format == AV_PIX_FMT_D3D11;
    if (gpu && !s->shrink) s->shrink = pv_shrink_new();
    if (gpu && s->shrink && pv_shrink(s->shrink, fr, dw, dh, px, &s->took.gpu_wait)) {
        s->took.down += (f32)(scrub_ms() - t0);
    } else {
        const AVFrame *src = fr;
        if (gpu) {
            av_frame_unref(s->sw);
            if (av_hwframe_transfer_data(s->sw, fr, 0) < 0) {
                free(px);
                return 0;
            }
            src = s->sw;
        }
        s->sws = sws_getCachedContext(s->sws, sw, sh, (AVPixelFormat)src->format, dw, dh, AV_PIX_FMT_BGRA,
                                      SWS_BILINEAR, 0, 0, 0);
        if (!s->sws) {
            free(px);
            return 0;
        }
        u8 *dst[1] = {px};
        int stride[1] = {dw * 4};
        media_sws_colours(s->sws, fr);
        sws_scale(s->sws, src->data, src->linesize, 0, sh, dst, stride);
        s->took.down += (f32)(scrub_ms() - t0);
    }
    *w = dw, *h = dh;
    return px;
}

// Keeps fr, showing from its time to `end`, in place of the least recently used once full; wakes the asker
static void spool_keep(SpoolDec *p, u64 key, i32 max_w, i32 max_h, AVFrame *fr, f64 end)
{
    f64 t = scrub_t(&p->d, fr);
    i32 w, h;
    u8 *px = spool_convert(&p->conv, fr, max_w, max_h, &w, &h);
    if (!px) return;
    i64 bytes = (i64)w * h * 4;
    AcquireSRWLockExclusive(&g_spool.lock);
    ScrubShot *slot = 0;
    for (ScrubShot &k : g_spool.shot)
        if (k.px && k.file == key && k.max_w == max_w && k.max_h == max_h && fabs(k.t - t) < 0.0005) {
            if (end > k.end) k.end = end;
            k.used = ++g_spool.clock;
            free(px);
            px = 0;
            break;
        }
    while (px) {
        ScrubShot *old = 0;
        for (ScrubShot &k : g_spool.shot) {
            if (!k.px && !slot) slot = &k;
            if (k.px && (!old || k.used < old->used)) old = &k;
        }
        if (slot && g_spool.shot_bytes + bytes <= g_spool.cap_bytes) break;
        if (!old) break;
        g_spool.shot_bytes -= (i64)old->w * old->h * 4;
        free(old->px);
        *old = {};
        if (!slot) slot = old;
    }
    if (px && slot) {
        *slot = {key, max_w, max_h, t, end, w, h, px, ++g_spool.clock, fr->format == AV_PIX_FMT_D3D11};
        g_spool.shot_bytes += bytes;
    } else free(px);
    WakeAllConditionVariable(&g_spool.ready);
    ReleaseSRWLockExclusive(&g_spool.lock);
}

static void spool_pos(SpoolDec *p, f64 t)
{
    AcquireSRWLockExclusive(&g_spool.lock);
    p->pos = t;
    ReleaseSRWLockExclusive(&g_spool.lock);
}

static f64 spool_key_before(f64 at);

static DWORD WINAPI spool_thread(void *arg)
{
    SpoolDec *p = (SpoolDec *)arg;
    media_init();
    for (;;) {
        AcquireSRWLockExclusive(&g_spool.lock);
        while (!p->has) { // idle in the dynamic pool, or in light mode (any pool), it closes after SPOOL_IDLE_MS;
                          // with a game in front, in any pool after SPOOL_QUIET_MS
            bool closes = (g_spool.dynamic || g_spool.light || g_scrub_quiet) && p->opened;
            DWORD wait = !closes ? INFINITE : g_scrub_quiet ? SPOOL_QUIET_MS : SPOOL_IDLE_MS;
            BOOL woke = SleepConditionVariableSRW(&g_spool.work, &g_spool.lock, wait, 0);
            if (!woke && !p->has && p->opened) { // idle too long: closed
                p->opened = false;
                p->pos = -1;
                g_spool.live--;
                g_spool.closes++;
                ReleaseSRWLockExclusive(&g_spool.lock);
                scrub_dec_close(&p->d);
                AcquireSRWLockExclusive(&g_spool.lock);
            }
        }
        f64 at = p->target;
        bool drag = p->drag;
        u64 gen = p->gen, key = g_spool.file_key;
        Path file = g_spool.file;
        i32 mw = g_spool.max_w, mh = g_spool.max_h;
        ReleaseSRWLockExclusive(&g_spool.lock);
        char err[256] = {};
        bool ok = true, seeked = false, reached = false;
        if (!p->d.open || _wcsicmp(p->d.path.s, file.s)) {
            f64 o0 = scrub_ms();
            ok = scrub_open(&p->conv, &p->d, file, true, err, sizeof err);
            AcquireSRWLockExclusive(&g_spool.lock);
            g_spool.open_ms += scrub_ms() - o0;
            g_spool.opens++;
            if (ok && !p->opened) {
                p->opened = true;
                g_spool.live++;
                g_spool.most = ImMax(g_spool.most, g_spool.live);
            }
            ReleaseSRWLockExclusive(&g_spool.lock);
            if (!ok) {
                log_line("scrub pool: couldn't open %s: %s", log_tag(file.s).s, err);
                scrub_dec_close(&p->d);
            }
            seeked = true;
        }
        bool key_only = false;
        if (ok && !scrub_walks(&p->d, at)) {
            scrub_seek(&p->d, at);
            seeked = true;
            AcquireSRWLockShared(&g_spool.lock);
            key_only = drag && at - spool_key_before(at) > g_spool.keys_s;
            ReleaseSRWLockShared(&g_spool.lock);
        }
        while (ok) {
            AcquireSRWLockShared(&g_spool.lock);
            u64 g = p->gen, fk = g_spool.file_key;
            f64 t2 = p->target;
            bool has = p->has;
            ReleaseSRWLockShared(&g_spool.lock);
            // Dropped; or a new target: on toward it when it's ahead in the same file with no keyframe between. A
            // target in another file starts over there: walking on in this one would never reach it.
            if (g != gen) {
                if (!has || fk != key || !scrub_walks(&p->d, t2)) break;
                at = t2, gen = g;
            }
            if (p->d.ahead) {
                f64 t = scrub_t(&p->d, p->d.ahead);
                if (t > at + 0.0005) {
                    reached = true;
                    break;
                }
                bool cp = !p->d.best ||
                          floor(t / SCRUB_CHECKPOINT) != floor(scrub_t(&p->d, p->d.best) / SCRUB_CHECKPOINT);
                if (seeked || (cp && at - t > SCRUB_CHECKPOINT / 2)) spool_keep(p, key, mw, mh, p->d.ahead, t + 0.001);
                seeked = false;
                if (key_only) { // the keyframe will do; the decoder stays there
                    av_frame_free(&p->d.best);
                    p->d.best = p->d.ahead;
                    p->d.ahead = 0;
                    spool_pos(p, t);
                    break;
                }
                av_frame_free(&p->d.best);
                p->d.best = p->d.ahead;
                p->d.ahead = 0;
                spool_pos(p, t);
            }
            AVFrame *n = 0;
            if (!scrub_next(&p->conv, &p->d, &n)) {
                reached = true; // the end: the last frame is the one
                break;
            }
            p->d.ahead = n;
        }
        AVFrame *fr = p->d.best ? p->d.best : p->d.ahead;
        if (ok && reached && fr) {
            f64 end = fr == p->d.best && p->d.ahead ? scrub_t(&p->d, p->d.ahead) : p->d.eof ? 1e18 :
                                                                                       scrub_t(&p->d, fr) + 0.001;
            spool_keep(p, key, mw, mh, fr, end);
        }
        AcquireSRWLockExclusive(&g_spool.lock);
        if (p->gen == gen || !ok) p->has = false;
        WakeAllConditionVariable(&g_spool.ready);
        ReleaseSRWLockExclusive(&g_spool.lock);
    }
}

// The time of the keyframe at or before `at`, from the file's index; at - 1 when it can't say
static f64 spool_key_before(f64 at)
{
    if (!g_spool.index || g_spool.index_vs < 0) return at - 1;
    AVStream *st = g_spool.index->streams[g_spool.index_vs];
    const AVIndexEntry *k = avformat_index_get_entry_from_timestamp(
        st, (i64)floor((g_spool.index_start + at) / g_spool.index_tb), AVSEEK_FLAG_BACKWARD);
    return k ? k->timestamp * g_spool.index_tb - g_spool.index_start : at - 1;
}

// A decoder given `at`, under the lock. The others' work far from it is dropped; all of it for an exact ask, which
// then has the GPU's decoding to itself.
static void spool_send(f64 at, bool exact)
{
    f64 kt = spool_key_before(at);
    SpoolDec *pick = 0;
    f64 best = 1e18;
    if (g_spool.light) { // the first decoder takes every ask and the others' targets are dropped; idle, they close,
                         // the fixed pool's too (spool_thread)
        pick = &g_spool.dec[0];
        pick->target = at;
        pick->drag = !exact;
        pick->has = true;
        pick->gen++;
        pick->given = ++g_spool.clock;
        for (i32 i = 1; i < g_spool.n; i++)
            if (g_spool.dec[i].has) g_spool.dec[i].has = false, g_spool.dec[i].gen++, g_spool.cancels++;
        WakeAllConditionVariable(&g_spool.work);
        return;
    }
    for (i32 i = 0; i < g_spool.n; i++) { // one behind it, no keyframe between
        SpoolDec &p = g_spool.dec[i];
        f64 w = p.has ? ImMax(p.target, p.pos) : p.pos;
        if (w < 0 || w > at + 0.0005 || kt > w + 0.0005 || at - w > SCRUB_WALK_BLIND) continue;
        if (at - w < best) best = at - w, pick = &p;
    }
    if (pick) g_spool.walks++;
    for (i32 i = 0; !pick && i < g_spool.n; i++) { // an idle open one, the longest idle
        SpoolDec &p = g_spool.dec[i];
        if (!p.has && p.opened && (!pick || p.given < pick->given)) pick = &p;
    }
    // A new one: in the dynamic pool only below the cap and while the GPU's decoder has room
    bool room = !g_spool.dynamic || (g_spool.live < g_spool.cap && spool_decoder_load() < SPOOL_BUSY);
    if (g_spool.dynamic && !pick && !room) g_spool.held++;
    for (i32 i = 0; !pick && room && i < g_spool.n; i++)
        if (!g_spool.dec[i].has && !g_spool.dec[i].opened) pick = &g_spool.dec[i];
    for (i32 i = 0; !pick && i < g_spool.n; i++) { // an idle one, even unopened (the fixed pool)
        SpoolDec &p = g_spool.dec[i];
        if (!p.has && (!g_spool.dynamic || p.opened) && (!pick || p.given < pick->given)) pick = &p;
    }
    if (!pick) { // the one given work longest ago
        for (i32 i = 0; i < g_spool.n; i++)
            if ((!g_spool.dynamic || g_spool.dec[i].opened || g_spool.dec[i].has) &&
                (!pick || g_spool.dec[i].given < pick->given))
                pick = &g_spool.dec[i];
        if (!pick) pick = &g_spool.dec[0];
        g_spool.retargets++;
    } else if (best == 1e18) g_spool.seeks++;
    pick->target = at;
    pick->drag = !exact;
    pick->has = true;
    pick->gen++;
    pick->given = ++g_spool.clock;
    for (i32 i = 0; i < g_spool.n; i++) {
        SpoolDec &p = g_spool.dec[i];
        if (&p == pick || !p.has || p.given <= g_spool.parked || (!exact && fabs(p.target - at) <= g_spool.stale_s))
            continue;
        p.has = false;
        p.gen++;
        g_spool.cancels++;
    }
    WakeAllConditionVariable(&g_spool.work);
}

// The kept picture for `a`: the frame at it, or with near_s one that near; 0 with none
static ScrubShot *spool_hit(const ScrubAsk &a)
{
    ScrubShot *hit = 0;
    f64 off = 1e9;
    for (ScrubShot &k : g_spool.shot) {
        if (!k.px || k.file != g_spool.file_key || k.max_w != a.max_w || k.max_h != a.max_h) continue;
        f64 o = scrub_shot_off(k, a.at);
        if (o < off && (o == 0 || o <= a.near_s)) hit = &k, off = o;
    }
    return hit;
}

// The nearest kept picture to `at`: at or before it first
static ScrubShot *spool_nearest(const ScrubAsk &a)
{
    ScrubShot *before = 0, *after = 0;
    for (ScrubShot &k : g_spool.shot) {
        if (!k.px || k.file != g_spool.file_key || k.max_w != a.max_w || k.max_h != a.max_h) continue;
        if (k.t <= a.at + 0.0005) {
            if (!before || k.t > before->t) before = &k;
        } else if (!after || k.t < after->t) after = &k;
    }
    return before ? before : after;
}

// An ask answered from the pool: its pixels in *px from malloc. False with ans->err if there's no frame.
static bool spool_frame(const ScrubAsk &a, ScrubAnswer *ans, u8 **px)
{
    *ans = {};
    *px = 0;
    f64 t0 = scrub_ms();
    AcquireSRWLockExclusive(&g_spool.lock); // the cache size can change between asks; a smaller one frees as it fills
    g_spool.cap_bytes = (i64)(a.cache_mb ? a.cache_mb : SCRUB_CACHE_DEFAULT_MB) << 20;
    if (g_spool.light != (a.light != 0)) { // the idle decoders wait again, now with light mode's closing timer
        log_line("scrub pool: %s", a.light ? "one decoder while a game runs" : "all decoders");
        g_spool.light = a.light != 0;
        WakeAllConditionVariable(&g_spool.work);
    }
    ReleaseSRWLockExclusive(&g_spool.lock);
    if (!g_spool.n) {
        media_init();
        char v[16] = {};
        g_spool.wait_ms = GetEnvironmentVariableA("REKODR_SCRUB_WAIT", v, sizeof v) ? atoi(v) : 10;
        g_spool.stale_s = GetEnvironmentVariableA("REKODR_SCRUB_STALE", v, sizeof v) ? atof(v) : 1.0;
        g_spool.keys_s = GetEnvironmentVariableA("REKODR_SCRUB_KEYS", v, sizeof v) ? atof(v) : 1e9;
        if (gpu_device_new(&g_spool.hw_device) < 0)
            log_line("scrub pool: no D3D11 decoding here; decoding on the CPU");
        char pv[16] = {};
        GetEnvironmentVariableA("REKODR_SCRUB_POOL", pv, sizeof pv);
        g_spool.dynamic = !pv[0] || !strcmp(pv, "dyn");
        g_spool.n = g_spool.dynamic ? SPOOL_MAX : spool_count();
        g_spool.cap = g_spool.dynamic ? spool_cap(g_spool.hw_device) : g_spool.n;
        for (i32 i = 0; i < g_spool.n; i++) {
            SpoolDec &p = g_spool.dec[i];
            p.pos = -1;
            p.conv.hw_tried = true;
            p.conv.hw_device = g_spool.hw_device ? av_buffer_ref(g_spool.hw_device) : 0;
            p.conv.pkt = av_packet_alloc();
            p.conv.sw = av_frame_alloc();
            HANDLE th = thread_start(spool_thread, &p);
            if (th) CloseHandle(th);
        }
        log_line("scrub pool: %s %d decoders, answers after %d ms while dragging", g_spool.dynamic ? "up to" : "",
                 g_spool.cap, g_spool.wait_ms);
    }
    AcquireSRWLockExclusive(&g_spool.lock);
    if (_wcsicmp(g_spool.file.s, a.file.s) || g_spool.max_w != a.max_w || g_spool.max_h != a.max_h) {
        g_spool.file = a.file;
        g_spool.file_key = fnv64(a.file.s, wcslen(a.file.s) * sizeof(wchar_t));
        g_spool.max_w = a.max_w, g_spool.max_h = a.max_h;
        avformat_close_input(&g_spool.index);
        char p8[MAX_PATH * 3];
        wide_to_utf8(a.file.s, p8, sizeof p8);
        g_spool.index_vs = -1;
        if (avformat_open_input(&g_spool.index, p8, 0, 0) >= 0) {
            g_spool.index_vs = av_find_best_stream(g_spool.index, AVMEDIA_TYPE_VIDEO, -1, -1, 0, 0);
            if (g_spool.index_vs >= 0) {
                g_spool.index_tb = av_q2d(g_spool.index->streams[g_spool.index_vs]->time_base);
                g_spool.index_start = g_spool.index->start_time != AV_NOPTS_VALUE ? g_spool.index->start_time / 1e6 : 0;
            }
        }
        for (i32 i = 0; i < g_spool.n; i++) g_spool.dec[i].pos = -1; // they open it when given work
        f64 dur = 0;
        if (g_spool.index_vs >= 0) {
            const AVStream *vst = g_spool.index->streams[g_spool.index_vs];
            dur = vst->duration > 0 ? vst->duration * g_spool.index_tb : 0;
        }
        // the fixed pool parks them spread out, unless one decoder is to do the work
        for (i32 i = 0; !g_spool.dynamic && !g_spool.light && dur > 0 && i < g_spool.n; i++) {
            SpoolDec &p = g_spool.dec[i];
            p.target = dur * (i + 0.5) / g_spool.n;
            p.has = true;
            p.gen++;
            p.given = ++g_spool.clock;
            g_spool.parked = g_spool.clock;
        }
        WakeAllConditionVariable(&g_spool.work);
    }
    ScrubShot *hit = spool_hit(a);
    if (!hit) {
        spool_send(a.at, a.near_s == 0);
        f64 until = scrub_ms() + (a.near_s > 0 ? g_spool.wait_ms : 5000);
        for (f64 now = scrub_ms(); !(hit = spool_hit(a)) && now < until; now = scrub_ms())
            SleepConditionVariableSRW(&g_spool.ready, &g_spool.lock, (DWORD)ceil(until - now), 0);
        if (!hit && a.near_s > 0) {
            for (f64 until2 = scrub_ms() + 2000; !(hit = spool_nearest(a)) && scrub_ms() < until2;)
                SleepConditionVariableSRW(&g_spool.ready, &g_spool.lock, 50, 0);
        }
    }
    if (hit) {
        hit->used = ++g_spool.clock;
        size_t n = (size_t)hit->w * hit->h * 4;
        *px = (u8 *)malloc(n);
        if (*px) memcpy(*px, hit->px, n);
        *ans = {1, hit->gpu, hit->w, hit->h, hit->t};
    }
    ReleaseSRWLockExclusive(&g_spool.lock);
    ans->took.decode = (f32)(scrub_ms() - t0);
    AcquireSRWLockShared(&g_spool.lock); // for the bench: the decoders opened so far, and the time each took
    ans->took.scale = (f32)g_spool.opens;
    ans->took.open = g_spool.opens ? (f32)(g_spool.open_ms / g_spool.opens) : 0;
    ans->took.gpu_wait = (f32)(g_spool.most * 1000 + g_spool.cap); // most open at once, and the cap
    ReleaseSRWLockShared(&g_spool.lock);
    if (!*px) {
        ans->ok = 0;
        snprintf(ans->err, sizeof ans->err, "no frame at %.3f s", a.at);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// A colour's saturation (max - min over max) and value (max), 0 to 1
static void media_sat_val(const f32 c[3], f32 *sat, f32 *val)
{
    f32 hi = ImMax(c[0], ImMax(c[1], c[2])), lo = ImMin(c[0], ImMin(c[1], c[2]));
    *val = hi / 255.f;
    *sat = hi > 0 ? (hi - lo) / hi : 0;
}

// The colour strip's colours of `n` BGRA pixels, blue, green and red: the most prominent colour, and the plain
// average of them all. The most prominent: saturated colours count for more, each pixel going in one of 8x8x8 colour
// boxes, weighted 0.02 plus its chroma squared (chroma: max - min channel, 0 to 1), so a grey or dark pixel counts
// for next to nothing beside a vivid one. Of the four boxes leading by their weight with their neighbours' (down to a
// quarter of the first's), the most saturated wins, and its pixels' weighted mean is taken. They're kept as they are,
// and mixed and lifted as they're drawn (media_col_look).
static void media_colours(const u8 *px, i32 n, u8 prom[3], u8 avg[3])
{
    enum { Q = 8 };
    static f32 w[Q * Q * Q], sum[Q * Q * Q][3], around[Q * Q * Q];
    memset(w, 0, sizeof w);
    memset(sum, 0, sizeof sum);
    f64 all[3] = {};
    for (i32 i = 0; i < n; i++) {
        const u8 *c = px + i * 4;
        u8 hi = ImMax(c[0], ImMax(c[1], c[2])), lo = ImMin(c[0], ImMin(c[1], c[2]));
        f32 chroma = (hi - lo) / 255.f, wt = 0.02f + chroma * chroma;
        i32 box = (c[0] * Q / 256) * Q * Q + (c[1] * Q / 256) * Q + c[2] * Q / 256;
        w[box] += wt;
        for (i32 k = 0; k < 3; k++) sum[box][k] += wt * c[k], all[k] += c[k];
    }
    for (i32 k = 0; k < 3; k++) avg[k] = n ? (u8)(all[k] / n + 0.5) : 0;
    f32 best_w = 0;
    for (i32 b = 0; b < Q * Q * Q; b++) {
        around[b] = 0;
        if (w[b] <= 0) continue;
        i32 x = b / (Q * Q), y = b / Q % Q, z = b % Q;
        for (i32 dx = -1; dx <= 1; dx++)
            for (i32 dy = -1; dy <= 1; dy++)
                for (i32 dz = -1; dz <= 1; dz++) {
                    i32 X = x + dx, Y = y + dy, Z = z + dz;
                    if (X >= 0 && X < Q && Y >= 0 && Y < Q && Z >= 0 && Z < Q) around[b] += w[(X * Q + Y) * Q + Z];
                }
        best_w = ImMax(best_w, around[b]);
    }
    f32 taken[4] = {};
    i32 top[4] = {-1, -1, -1, -1};
    for (i32 b = 0; b < Q * Q * Q; b++) {
        if (w[b] <= 0 || around[b] < best_w / 4) continue;
        for (i32 k = 0; k < 4; k++)
            if (around[b] > taken[k]) {
                for (i32 m = 3; m > k; m--) taken[m] = taken[m - 1], top[m] = top[m - 1];
                taken[k] = around[b], top[k] = b;
                break;
            }
    }
    i32 best = -1;
    f32 most = -1;
    for (i32 k = 0; k < 4 && top[k] >= 0; k++) {
        f32 c[3] = {sum[top[k]][0] / w[top[k]], sum[top[k]][1] / w[top[k]], sum[top[k]][2] / w[top[k]]}, sat, val;
        media_sat_val(c, &sat, &val);
        if (sat * sqrtf(val) > most) most = sat * sqrtf(val), best = top[k];
    }
    for (i32 k = 0; k < 3; k++) prom[k] = best < 0 ? 0 : (u8)ImClamp(sum[best][k] / w[best] + 0.5f, 0.f, 255.f);
}

// How a picture's colours are drawn (media_col_look)
struct MediaColLook {
    f32 prominent;  // the prominent colour's share in its mix with the plain average, 0 to 1
    f32 sat_lift;   // the mix's saturation times this (up to full), 0 to 4
    f32 sat_floor;  // a colour with a hue at least this saturated (eased in over the greyest, so grey stays grey)
    f32 bright;     // its brightness (0 to 1) to this power: below 1 lifts the middle and dark tones
    f32 dark_lift;  // and then lifted from this up, so a dark game doesn't go grey, 0 to 0.5
    f32 luma_floor; // and raised, hue and saturation kept, until it's at least this light (Rec. 709 luma, 0 to 1)
                    // or at full brightness
};

// The colour drawn from a picture's prominent and average colours (media_colours; red, green and blue, out in the
// same): `prominent` of the first mixed with the rest of the second, then lifted by `look`'s saturation and
// brightness, its hue kept.
static void media_col_look(const f32 prom[3], const f32 avg[3], const MediaColLook &look, f32 out[3])
{
    for (i32 k = 0; k < 3; k++) out[k] = look.prominent * prom[k] + (1 - look.prominent) * avg[k];
    f32 sat, val;
    media_sat_val(out, &sat, &val);
    f32 hi = val * 255.f, nsat = ImMin(1.f, ImMax(sat * look.sat_lift, look.sat_floor * ImMin(1.f, sat / 0.15f)));
    f32 nval = look.dark_lift + (1 - look.dark_lift) * powf(val, look.bright);
    f32 nf[3];
    for (i32 k = 0; k < 3; k++) {
        f32 f = hi > 0 ? out[k] / hi : 0; // the channel against the brightest: 1 - sat for the lowest
        nf[k] = ImClamp(1 - (1 - f) * (sat > 0 ? nsat / sat : 0), 0.f, 1.f);
    }
    f32 luma = nval * (0.2126f * nf[0] + 0.7152f * nf[1] + 0.0722f * nf[2]);
    if (luma > 0 && luma < look.luma_floor) nval = ImMin(1.f, nval * look.luma_floor / luma);
    for (i32 k = 0; k < 3; k++) out[k] = ImClamp(255.f * nval * nf[k], 0.f, 255.f);
}

// The colours of a file's first picture, for the Timeline's colour strip: its first keyframe decoded on one thread
// without the deblocking filter, shrunk to 32x18, and its prominent and average colours (media_colours), blue, green
// and red. *none is set when the file opened but has no picture to give (no video, or no frame
// in it): a lasting answer, unlike a file that couldn't be opened, which may be locked or short of memory for now.
static bool media_colour(const Path &path, u8 prom[3], u8 avg[3], char *err, i32 err_cap, bool *none)
{
    media_init();
    err[0] = 0;
    *none = false;
    char p[MAX_PATH * 3], b[AV_ERROR_MAX_STRING_SIZE];
    wide_to_utf8(path.s, p, sizeof p);
    AVFormatContext *f = 0;
    AVCodecContext *dec = 0;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    SwsContext *sws = 0;
    bool ok = false, got = false, flushed = false;
    int vs = -1;
    enum { CW = 32, CH = 18 };
    static u8 px[CW * CH * 4];
    int e = avformat_open_input(&f, p, 0, 0);
    if (e < 0) {
        snprintf(err, err_cap, "%s", media_err(e, b));
        goto done;
    }
    vs = av_find_best_stream(f, AVMEDIA_TYPE_VIDEO, -1, -1, 0, 0);
    if (vs < 0) {
        snprintf(err, err_cap, "no picture");
        *none = true;
        goto done;
    }
    {
        const AVCodec *c = avcodec_find_decoder(f->streams[vs]->codecpar->codec_id);
        dec = c ? avcodec_alloc_context3(c) : 0;
        if (!dec || avcodec_parameters_to_context(dec, f->streams[vs]->codecpar) < 0) {
            snprintf(err, err_cap, "no decoder");
            goto done;
        }
        dec->thread_count = 1;
        dec->skip_frame = AVDISCARD_NONKEY;
        dec->skip_loop_filter = AVDISCARD_ALL;
        if (avcodec_open2(dec, c, 0) < 0) {
            snprintf(err, err_cap, "no decoder for %s", avcodec_get_name(dec->codec_id));
            goto done;
        }
    }
    while (!got) {
        if (!flushed) {
            if (av_read_frame(f, pkt) < 0) {
                avcodec_send_packet(dec, 0);
                flushed = true;
            } else {
                if (pkt->stream_index == vs) avcodec_send_packet(dec, pkt);
                av_packet_unref(pkt);
            }
        }
        got = avcodec_receive_frame(dec, fr) >= 0;
        if (flushed && !got) break;
    }
    if (!got) {
        snprintf(err, err_cap, "no frame");
        *none = true;
        goto done;
    }
    sws = sws_getContext(fr->width, fr->height, (AVPixelFormat)fr->format, CW, CH, AV_PIX_FMT_BGRA, SWS_AREA, 0, 0, 0);
    if (!sws) {
        snprintf(err, err_cap, "couldn't convert the picture");
        goto done;
    }
    media_sws_colours(sws, fr);
    {
        u8 *dst[1] = {px};
        int stride[1] = {CW * 4};
        sws_scale(sws, fr->data, fr->linesize, 0, fr->height, dst, stride);
        media_colours(px, CW * CH, prom, avg);
        ok = true;
    }
done:
    sws_freeContext(sws);
    av_frame_free(&fr);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    avformat_close_input(&f);
    return ok;
}

// ---------------------------------------------------------------------------------------------------------------
// The frames just before a time, for stepping back through a paused video (player.cpp): up to max_n frames, the
// last one the frame showing at `at_s` seconds, each fitted inside max_w x max_h as top-down BGRA. Times are from
// the file's start, as the player counts them. They are kept as a ring: frame i is media_frames_at(m, i), the
// oldest first.

struct MediaFrames {
    i32  n, cap, first; // frames held, slots, the ring's oldest
    i32  w, h;
    f64 *t;
    u8  *px;
};

static u8 *media_frames_at(const MediaFrames &m, i32 i)
{
    return m.px + (size_t)((m.first + i) % m.cap) * m.w * m.h * 4;
}

static f64 media_frames_t(const MediaFrames &m, i32 i) { return m.t[(m.first + i) % m.cap]; }

static void media_frames_free(MediaFrames *m)
{
    free(m->t);
    free(m->px);
    *m = {};
}

static bool media_frames(const Path &path, f64 at_s, i32 max_w, i32 max_h, i32 max_n, MediaFrames *out, char *err,
                         i32 err_cap)
{
    media_init();
    *out = {};
    err[0] = 0;
    char p[MAX_PATH * 3], b[AV_ERROR_MAX_STRING_SIZE];
    wide_to_utf8(path.s, p, sizeof p);
    AVFormatContext *f = 0;
    AVCodecContext *dec = 0;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    SwsContext *sws = 0;
    bool ok = false;
    int vs = -1;
    int e = avformat_open_input(&f, p, 0, 0);
    if (max_n < 1 || e < 0 || avformat_find_stream_info(f, 0) < 0) {
        snprintf(err, err_cap, "%s", e < 0 ? media_err(e, b) : "unreadable");
        goto done;
    }
    vs = av_find_best_stream(f, AVMEDIA_TYPE_VIDEO, -1, -1, 0, 0);
    if (vs < 0) {
        snprintf(err, err_cap, "no picture");
        goto done;
    }
    {
        AVStream *st = f->streams[vs];
        const AVCodec *c = avcodec_find_decoder(st->codecpar->codec_id);
        dec = c ? avcodec_alloc_context3(c) : 0;
        if (dec) dec->thread_count = 0; // as many as there are cores: the frames before the first kept are decoded too
        if (!dec || avcodec_parameters_to_context(dec, st->codecpar) < 0 || avcodec_open2(dec, c, 0) < 0) {
            snprintf(err, err_cap, "no decoder for %s", avcodec_get_name(st->codecpar->codec_id));
            goto done;
        }
        AVRational rate = av_guess_frame_rate(f, st, 0);
        f64 fps = rate.num > 0 && rate.den > 0 ? av_q2d(rate) : 60;
        f64 start = f->start_time != AV_NOPTS_VALUE ? f->start_time / 1e6 : 0;
        // From the keyframe before the oldest frame wanted; frames before that oldest one are decoded, not kept
        f64 from = at_s - (max_n + 1) / fps;
        i64 from_us = (i64)((start + (from > 0 ? from : 0)) * 1e6);
        if (from > 0) avformat_seek_file(f, -1, INT64_MIN, from_us, from_us, 0);
        f64 tb = av_q2d(st->time_base);
        bool flushed = false, past = false;
        while (!past) {
            if (!flushed) {
                e = av_read_frame(f, pkt);
                if (e < 0) {
                    avcodec_send_packet(dec, 0);
                    flushed = true;
                } else {
                    if (pkt->stream_index == vs) avcodec_send_packet(dec, pkt);
                    av_packet_unref(pkt);
                }
            }
            bool got = false;
            while (!past && avcodec_receive_frame(dec, fr) >= 0) {
                got = true;
                i64 pts = fr->best_effort_timestamp;
                f64 t = pts == AV_NOPTS_VALUE ? -1 : pts * tb - start;
                if (t > at_s + 0.001) past = true; // the frame after the one at `at_s`
                else if (t >= from - 0.5 / fps) {
                    if (!out->px) {
                        i32 sw = fr->width, sh = fr->height, dw = sw, dh = sh;
                        if (max_w > 0 && max_h > 0 && (sw > max_w || sh > max_h)) {
                            if ((i64)sw * max_h > (i64)sh * max_w) dw = max_w, dh = (i32)((i64)sh * max_w / sw);
                            else dh = max_h, dw = (i32)((i64)sw * max_h / sh);
                            if (dw < 1) dw = 1;
                            if (dh < 1) dh = 1;
                        }
                        out->w = dw;
                        out->h = dh;
                        out->cap = max_n;
                        out->t = (f64 *)malloc(sizeof(f64) * max_n);
                        out->px = (u8 *)malloc((size_t)max_n * dw * dh * 4);
                        sws = sws_getContext(sw, sh, (AVPixelFormat)fr->format, dw, dh, AV_PIX_FMT_BGRA, SWS_BICUBIC,
                                             0, 0, 0);
                        if (!out->t || !out->px || !sws) {
                            snprintf(err, err_cap, "no room for %d frames of %dx%d", max_n, dw, dh);
                            media_frames_free(out);
                            goto done;
                        }
                        media_sws_colours(sws, fr);
                    }
                    i32 slot = (out->first + out->n) % out->cap;
                    if (out->n == out->cap) out->first = (out->first + 1) % out->cap;
                    else out->n++;
                    out->t[slot] = t;
                    u8 *dst[1] = {out->px + (size_t)slot * out->w * out->h * 4};
                    int stride[1] = {out->w * 4};
                    sws_scale(sws, fr->data, fr->linesize, 0, fr->height, dst, stride);
                }
                av_frame_unref(fr);
            }
            if (flushed && !got) break;
        }
        if (!out->n) {
            snprintf(err, err_cap, "no frame at %.3f s", at_s);
            media_frames_free(out);
            goto done;
        }
        ok = true;
    }
done:
    sws_freeContext(sws);
    av_frame_free(&fr);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    avformat_close_input(&f);
    return ok;
}
