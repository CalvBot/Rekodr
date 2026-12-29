// How a mic sounds in saves: its MicSound (Options' Sound panel, kept per device) as an ffmpeg filter chain, run on
// that mic's track when a clip saves, and the same chain's EQ curve for the panel to draw.
//
// The chain: Clean's rumble cut, Steady's levelling, Clean's DeepFilterNet, the EQ (a low shelf, three peaks, a high
// shelf), the gain, a gentle compressor, then Steady's limiter. DeepFilterNet takes a quiet voice for noise, so the
// voice is levelled before it. The EQ is RBJ biquads, as ffmpeg's lowshelf,
// equalizer and highshelf are, so mic_curve_db() is what the filters do.
//
// DeepFilterNet isn't an ffmpeg filter. Clean's chain ends the graph at [dfin<k>] and starts it again at [dfout<k>];
// mic_df_link puts a sink and a source on those, and mic_df_pump runs what the sink gets through DeepFilterNet
// (rekodr_df.dll) into the source.

static const f32 MIC_BAND_HZ[MIC_BANDS] = {100, 300, 1000, 3000, 8000};
static const f32 MIC_BAND_Q[MIC_BANDS] = {0.707f, 1, 1, 1, 0.707f};
static const f32 MIC_DB_MAX = 12; // each band and the gain go from -12 to +12 dB

// The Mic's cleaning: rumble below a voice cut (MIC_CUT), then the voice taken out of everything else by DeepFilterNet
// (MIC_CLEAN), on one channel (both averaged) at 48 kHz, put back on both after. %d is the step's number, unique in
// its graph.
static const char MIC_CUT[] = "highpass=f=80";
static const char MIC_CLEAN[] = "aformat=sample_fmts=flt:sample_rates=48000:channel_layouts=stereo,"
                                "pan=mono|c0=0.5*c0+0.5*c1[dfin%d];[dfout%d]pan=stereo|c0=c0|c1=c0";
// Steady: the voice brought to about -18 dBFS RMS while talking (near -20 LUFS) and held there, its gain following
// the voice over about 5 s (250 ms frames, a 21-frame window) so it never pumps on a word. At most about +20 dB (its
// limit is eased in), so a long pause lifts the room by no more than that; a voice already loud is brought down.
static const char MIC_LEVEL[] = "dynaudnorm=f=250:g=21:p=0.9:m=15:r=0.126";
// Steady's limiter: shouting peaks held under -1 dBFS.
static const char MIC_LIMIT[] = "alimiter=limit=0.891:attack=5:release=80:level=disabled";
// Gentle: about 3:1 over -20 dB, a little made up after.
static const char MIC_COMPRESS[] = "acompressor=threshold=0.1:ratio=3:attack=10:release=150:makeup=1.5";

struct MicPreset { const char *name; f32 bands[MIC_BANDS]; };
static const MicPreset MIC_PRESETS[] = {
    {"Flat", {0, 0, 0, 0, 0}},
    {"Voice", {-4, -1, 0, 3, 1}},
    {"Bass cut", {-10, -4, 0, 0, 0}},
    {"Bright", {0, 0, 0, 3, 5}},
};

// A mic nobody has set: cleaned and kept steady, nothing else.
static MicSound mic_sound_default(const char *id)
{
    MicSound s = {};
    if (id) str_set(s.id, id);
    s.clean = true;
    s.steady = true;
    return s;
}

// The settings for device `id` (ignoring case, as Windows' ids vary), else the default.
static MicSound mic_sound_get(const MicSound *list, i32 n, const char *id)
{
    for (i32 i = 0; i < n; i++)
        if (id && id[0] && !_stricmp(list[i].id, id)) return list[i];
    return mic_sound_default(id);
}

// The settings for device `id` to change, added when it has none. 0 when the list is full.
static MicSound *mic_sound_edit(MicSound *list, i32 *n, i32 cap, const char *id)
{
    for (i32 i = 0; i < *n; i++)
        if (!_stricmp(list[i].id, id)) return &list[i];
    if (*n >= cap) return 0;
    list[*n] = mic_sound_default(id);
    return &list[(*n)++];
}

// The preset the bands are, -1 = none (Custom).
static i32 mic_preset_of(const MicSound &s)
{
    for (i32 p = 0; p < (i32)COUNT(MIC_PRESETS); p++) {
        bool same = true;
        for (i32 b = 0; b < MIC_BANDS; b++) same &= fabsf(s.bands[b] - MIC_PRESETS[p].bands[b]) < 0.05f;
        if (same) return p;
    }
    return -1;
}

// Whether the chain leaves the mic as it was recorded.
static bool mic_sound_plain(const MicSound &s)
{
    if (s.clean || s.comp || s.steady || fabsf(s.gain_db) >= 0.05f) return false;
    for (i32 b = 0; b < MIC_BANDS; b++)
        if (fabsf(s.bands[b]) >= 0.05f) return false;
    return true;
}

// The ffmpeg filters for `s`, comma separated; "anull" when it changes nothing. Clean's DeepFilterNet step is
// numbered `df`. Returns the length.
static i32 mic_chain(const MicSound &s, char *out, i32 cap, i32 df = 0)
{
    i32 n = 0;
    out[0] = 0;
    auto add = [&](const char *fmt, auto... args) {
        if (n && n < cap - 1) out[n++] = ',', out[n] = 0;
        if (n < cap) n += snprintf(out + n, cap - n, fmt, args...);
        if (n > cap - 1) n = cap - 1;
    };
    if (s.clean) add("%s", MIC_CUT);
    if (s.steady) add("%s", MIC_LEVEL);
    if (s.clean) add(MIC_CLEAN, df, df);
    for (i32 b = 0; b < MIC_BANDS; b++) {
        if (fabsf(s.bands[b]) < 0.05f) continue;
        const char *kind = b == 0 ? "lowshelf" : b == MIC_BANDS - 1 ? "highshelf" : "equalizer";
        add("%s=f=%g:t=q:w=%g:g=%.1f", kind, MIC_BAND_HZ[b], MIC_BAND_Q[b], s.bands[b]);
    }
    if (fabsf(s.gain_db) >= 0.05f) add("volume=%.1fdB", s.gain_db);
    if (s.comp) add("%s", MIC_COMPRESS);
    if (s.steady) add("%s", MIC_LIMIT);
    if (!n) add("anull");
    return n;
}

// One RBJ biquad's gain in dB at `hz`: kind 0 = low shelf, 1 = peak, 2 = high shelf.
static f64 biquad_db(i32 kind, f64 f0, f64 q, f64 gain_db, f64 hz, f64 rate = 48000)
{
    const f64 pi = 3.14159265358979323846;
    f64 A = pow(10, gain_db / 40), w0 = 2 * pi * f0 / rate, cs = cos(w0), alpha = sin(w0) / (2 * q);
    f64 b0, b1, b2, a0, a1, a2;
    if (kind == 1) {
        b0 = 1 + alpha * A, b1 = -2 * cs, b2 = 1 - alpha * A;
        a0 = 1 + alpha / A, a1 = -2 * cs, a2 = 1 - alpha / A;
    } else {
        f64 sq = 2 * sqrt(A) * alpha, s = kind == 0 ? 1 : -1;
        b0 = A * ((A + 1) - s * (A - 1) * cs + sq);
        b1 = s * 2 * A * ((A - 1) - s * (A + 1) * cs);
        b2 = A * ((A + 1) - s * (A - 1) * cs - sq);
        a0 = (A + 1) + s * (A - 1) * cs + sq;
        a1 = -s * 2 * ((A - 1) + s * (A + 1) * cs);
        a2 = (A + 1) + s * (A - 1) * cs - sq;
    }
    // |H(e^jw)| for z = e^jw
    f64 w = 2 * pi * hz / rate, c1 = cos(w), s1 = sin(w), c2 = cos(2 * w), s2 = sin(2 * w);
    f64 nr = b0 + b1 * c1 + b2 * c2, ni = -(b1 * s1 + b2 * s2);
    f64 dr = a0 + a1 * c1 + a2 * c2, di = -(a1 * s1 + a2 * s2);
    return 10 * log10((nr * nr + ni * ni) / (dr * dr + di * di));
}

// What the EQ and gain do to a tone at `hz`, in dB (Clean, Steady and the compressor aside).
static f32 mic_curve_db(const MicSound &s, f32 hz)
{
    f64 db = s.gain_db;
    for (i32 b = 0; b < MIC_BANDS; b++)
        if (fabsf(s.bands[b]) >= 0.05f)
            db += biquad_db(b == 0 ? 0 : b == MIC_BANDS - 1 ? 2 : 1, MIC_BAND_HZ[b], MIC_BAND_Q[b], s.bands[b], hz);
    return (f32)db;
}

// DeepFilterNet, from rekodr_df.dll, loaded once from where FFmpeg's DLLs are (the version folder, setup_dll_dir, or
// beside the exe). Without it Clean's step passes the sound through.
static struct {
    INIT_ONCE once;
    bool      ok;
    void *(*create)(f32 atten_lim_db);
    size_t (*frame)(const void *st);
    size_t (*delay)(const void *st);
    i32 (*process)(void *st, const f32 *in, f32 *out);
    void (*free)(void *st);
} g_rdf = {INIT_ONCE_STATIC_INIT};

static BOOL CALLBACK rdf_load(INIT_ONCE *, void *, void **)
{
    HMODULE m = LoadLibraryW(L"rekodr_df.dll");
    if (!m) {
        log_line("micfx: rekodr_df.dll didn't load (error %lu); Clean only cuts the rumble", GetLastError());
        return TRUE;
    }
    g_rdf.create = (void *(*)(f32))GetProcAddress(m, "rdf_create");
    g_rdf.frame = (size_t(*)(const void *))GetProcAddress(m, "rdf_frame");
    g_rdf.delay = (size_t(*)(const void *))GetProcAddress(m, "rdf_delay");
    g_rdf.process = (i32(*)(void *, const f32 *, f32 *))GetProcAddress(m, "rdf_process");
    g_rdf.free = (void (*)(void *))GetProcAddress(m, "rdf_free");
    g_rdf.ok = g_rdf.create && g_rdf.frame && g_rdf.delay && g_rdf.process && g_rdf.free;
    if (!g_rdf.ok) log_line("micfx: rekodr_df.dll is missing functions; Clean only cuts the rumble");
    return TRUE;
}

static bool rdf_ready()
{
    InitOnceExecuteOnce(&g_rdf.once, rdf_load, 0, 0);
    return g_rdf.ok;
}

static const i32 MIC_DF_FRAME = 480; // DeepFilterNet's frame at 48 kHz (10 ms)
static const i32 MIC_DF_MAX = 16;    // steps in one graph

// One DeepFilterNet step: mono 48 kHz float from `sink` through DeepFilterNet into `src`. Its output trails its input
// by `delay` samples, so that many are dropped from the front, and at the end silence is put through until every
// sample taken in has come out: the step's output lines up with its input, sample for sample.
struct MicDf {
    AVFilterContext *sink, *src;
    void            *st;          // 0 = passed through
    i32              delay;       // samples
    f32              in[MIC_DF_FRAME], out[MIC_DF_FRAME];
    i32              have;        // samples in `in`
    i64              n_in, n_out; // samples taken in, put out
    i64              skip;        // output still to drop
    i64              base;        // the first sample's pts, in 1/48000 s; AV_NOPTS_VALUE before it
    bool             ended;       // the end has gone into `src`
    AVFrame         *f;
};

// A graph's steps. A DeepFilterNet takes about 0.1 s to start, so a graph made again (the Timeline's, on each jump)
// takes the ones its last graph kept: their first `delay` samples, the only ones that heard the old audio, are
// dropped as always.
struct MicDfSet {
    MicDf df[MIC_DF_MAX];
    i32   n;
    void *kept[MIC_DF_MAX];
    i32   kept_n;
};

// Ends the steps. With `keep` their DeepFilterNets stay for the next graph, else they go too.
static void mic_df_free(MicDfSet *set, bool keep = false)
{
    for (i32 i = 0; i < set->n; i++) {
        void *st = set->df[i].st;
        if (st && keep && set->kept_n < MIC_DF_MAX) set->kept[set->kept_n++] = st;
        else if (st) g_rdf.free(st);
        av_frame_free(&set->df[i].f);
    }
    set->n = 0;
    if (!keep) {
        for (i32 i = 0; i < set->kept_n; i++) g_rdf.free(set->kept[i]);
        set->kept_n = 0;
    }
}

// Whether `name` is one of Clean's step labels: [dfin<k>] or [dfout<k>], its number in *k
static bool mic_df_label(const char *name, bool *in, i32 *k)
{
    if (!name) return false;
    const char *num = !strncmp(name, "dfin", 4) ? name + 4 : !strncmp(name, "dfout", 5) ? name + 5 : 0;
    if (!num || *num < '0' || *num > '9') return false;
    *in = name[2] == 'i';
    *k = atoi(num);
    return true;
}

// The step numbered k, made when first asked for. 0 when the set is full.
static MicDf *mic_df_get(MicDfSet *set, i32 k, i32 *ks)
{
    for (i32 i = 0; i < set->n; i++)
        if (ks[i] == k) return &set->df[i];
    if (set->n == MIC_DF_MAX) return 0;
    MicDf *d = &set->df[set->n];
    memset(d, 0, sizeof *d);
    d->base = AV_NOPTS_VALUE;
    ks[set->n++] = k;
    return d;
}

// Links each [dfin<k>] output of a parsed graph to a sink and each [dfout<k>] input to a source, and starts its
// DeepFilterNet. Other labels are left to the caller. False if a step has only one end or can't be made.
static bool mic_df_link(AVFilterGraph *graph, AVFilterInOut *ins, AVFilterInOut *outs, MicDfSet *set)
{
    i32 ks[MIC_DF_MAX];
    bool ok = true, in;
    i32 k;
    char name[32];
    for (AVFilterInOut *p = outs; p && ok; p = p->next) {
        if (!mic_df_label(p->name, &in, &k) || !in) continue;
        MicDf *d = mic_df_get(set, k, ks);
        snprintf(name, sizeof name, "dfsink%d", k);
        ok = d && !d->sink &&
             avfilter_graph_create_filter(&d->sink, avfilter_get_by_name("abuffersink"), name, 0, 0, graph) >= 0 &&
             avfilter_link(p->filter_ctx, p->pad_idx, d->sink, 0) >= 0;
    }
    for (AVFilterInOut *p = ins; p && ok; p = p->next) {
        if (!mic_df_label(p->name, &in, &k) || in) continue;
        MicDf *d = mic_df_get(set, k, ks);
        snprintf(name, sizeof name, "dfsrc%d", k);
        ok = d && !d->src &&
             avfilter_graph_create_filter(&d->src, avfilter_get_by_name("abuffer"), name,
                                          "time_base=1/48000:sample_rate=48000:sample_fmt=flt:channel_layout=mono", 0,
                                          graph) >= 0 &&
             avfilter_link(d->src, 0, p->filter_ctx, p->pad_idx) >= 0;
    }
    for (i32 i = 0; i < set->n && ok; i++) {
        MicDf *d = &set->df[i];
        ok = d->sink && d->src && (d->f = av_frame_alloc()) != 0;
        if (ok && set->kept_n) {
            d->st = set->kept[--set->kept_n];
        } else if (ok && rdf_ready()) {
            d->st = g_rdf.create(100);
            if (!d->st) log_line("micfx: DeepFilterNet didn't start; this Clean only cuts the rumble");
            else if ((i32)g_rdf.frame(d->st) != MIC_DF_FRAME) {
                log_line("micfx: DeepFilterNet's frame is %d samples, not %d", (i32)g_rdf.frame(d->st), MIC_DF_FRAME);
                g_rdf.free(d->st);
                d->st = 0;
            }
        }
        d->delay = d->st ? (i32)g_rdf.delay(d->st) : 0;
        d->skip = d->delay;
    }
    if (!ok) log_line("micfx: Clean's DeepFilterNet step couldn't be linked");
    return ok;
}

// Puts DeepFilterNet's output `x` (n samples) into the source, less what's still to drop and never past the input.
static void mic_df_emit(MicDf *d, const f32 *x, i32 n)
{
    i32 drop = (i32)(d->skip < n ? d->skip : n);
    d->skip -= drop, x += drop, n -= drop;
    if (d->n_in - d->n_out < n) n = (i32)(d->n_in - d->n_out);
    if (n <= 0) return;
    AVFrame *o = av_frame_alloc();
    if (!o) return;
    o->format = AV_SAMPLE_FMT_FLT, o->sample_rate = 48000, o->nb_samples = n;
    av_channel_layout_default(&o->ch_layout, 1);
    o->pts = d->base + d->n_out;
    o->time_base = AVRational{1, 48000};
    if (av_frame_get_buffer(o, 0) >= 0) {
        memcpy(o->data[0], x, sizeof(f32) * n);
        av_buffersrc_add_frame_flags(d->src, o, 0);
    }
    av_frame_free(&o);
    d->n_out += n;
}

static void mic_df_run(MicDf *d)
{
    if (d->st) g_rdf.process(d->st, d->in, d->out);
    else memcpy(d->out, d->in, sizeof d->out);
    mic_df_emit(d, d->out, MIC_DF_FRAME);
    d->have = 0;
}

// The end: silence through DeepFilterNet until every sample taken in is out, then the source ends.
static void mic_df_end(MicDf *d)
{
    if (d->base == AV_NOPTS_VALUE) d->base = 0;
    for (i32 guard = 0; d->n_out < d->n_in && guard < 64; guard++) {
        memset(d->in + d->have, 0, sizeof(f32) * (MIC_DF_FRAME - d->have));
        mic_df_run(d);
    }
    av_buffersrc_add_frame_flags(d->src, 0, 0);
    d->ended = true;
}

// Runs what each step's sink holds through DeepFilterNet into its source. `request` pulls through the graph to the
// sink, else only what has reached it. True if anything moved.
static bool mic_df_pump(MicDfSet *set, bool request)
{
    bool moved = false;
    for (i32 i = 0; i < set->n; i++) {
        MicDf *d = &set->df[i];
        while (!d->ended) {
            int e = av_buffersink_get_frame_flags(d->sink, d->f, request ? 0 : AV_BUFFERSINK_FLAG_NO_REQUEST);
            if (e == AVERROR(EAGAIN)) break;
            moved = true;
            if (e < 0) {
                mic_df_end(d);
                break;
            }
            if (d->base == AV_NOPTS_VALUE)
                d->base = d->f->pts == AV_NOPTS_VALUE
                              ? 0
                              : av_rescale_q(d->f->pts, av_buffersink_get_time_base(d->sink), AVRational{1, 48000});
            const f32 *x = (const f32 *)d->f->data[0];
            for (i32 left = d->f->nb_samples; left > 0;) {
                i32 take = left < MIC_DF_FRAME - d->have ? left : MIC_DF_FRAME - d->have;
                memcpy(d->in + d->have, x, sizeof(f32) * take);
                d->have += take, x += take, left -= take;
                d->n_in += take;
                if (d->have == MIC_DF_FRAME) mic_df_run(d);
            }
            av_frame_unref(d->f);
        }
    }
    return moved;
}
