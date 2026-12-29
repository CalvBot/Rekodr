// Saving: turning a wall-clock range of the buffer into an MP4 (clips and sessions), and the editor's Keep and
// Share, which render an edit of a saved file (edit_run).
//
// The main thread queues jobs (save_range, save_last) and owns the jobs table in g_app.saving. One worker thread
// runs them in order, one ffmpeg at a time so a long save never fights a short one for the disk. The worker gets a
// copy of the settings it needs with each job and reports back with EV_SAVE events; it never touches g_app.
//
// A save stream-copies the video segments covering the range (gaps such as the lock screen are cut out) and lays
// every audio stream overlapping it onto the SPEC's tracks, cut to match:
//   1. Mix (what Clip audio picks)   2. Mic   3+. one per other input, then per chat app or person, per game, per
//   other app
// Tracks 1 and 2 are always there, silent if nothing played, unless Clip audio says "Main track only": then the Mix is
// alone. A file has at most MEDIA_MAX_TRACKS tracks (what the editor reads); apps past that share a last "Other" track.
// The Mic and chat tracks are mono when Options says so.

// EV_SAVE: `a` is one of these, `b` is the job id in the low 32 bits and a value in the high 32.
enum SaveEventKind : i64 {
    SAVE_EV_STARTED,  // the worker took the job
    SAVE_EV_PATH,     // text: the file it's writing
    SAVE_EV_GAME,     // text: the game played most in it ("" for none)
    SAVE_EV_GAME_EXE, // text: that game's exe ("" for none)
    SAVE_EV_METHOD,   // text: what it did to the video (SaveWork.method), as it ends
    SAVE_EV_PROGRESS, // value: progress in 1/1000
    SAVE_EV_DONE,     // text: the file saved
    SAVE_EV_FAILED,   // text: why
    SAVE_EV_CANCELLED,
};

static const i64 SEGMENT_US = 2000000; // video segment length
static void recorder_flush(i64 to_us); // record.cpp
static const i32 CAM_SAVE_GROUPS = 32;  // stretches of webcam footage one save takes; any after them stay black
static const i32 JOIN_GROUPS = 32;      // stretches of one stream header a save joins (save_join); more fail it

// What the worker needs from Config and Paths, copied on the main thread with every job.
struct SaveSettings {
    Path    buffer_dir; // the job's own (SaveRequest.buffer_dir)
    Path    save_dir;
    Path    work_dir; // temp lists and graphs (under local_dir, so test copies keep to REKODR_HOME)
    char    clip_names[128], session_names[128];
    char    codec[64];
    u8      vendor; // the H.264 encoder Keep and Share use when they re-encode (Vendor)
    // The recorder's encoder and its options as it records now (capture_spec), for the ends of a smart cut; empty
    // while nothing records or when its options don't fit media.cpp's
    char    rec_encoder[32];
    char    rec_opts[256];
    u8      rec_vendor;
    i32     rec_fps;    // its frame rate, for a run whose anchor.txt doesn't say
    bool    voice_mono;
    bool    mic_raw;
    bool    dev_xmp_markers; // Config.dev_xmp_markers
    char    primary_mic[128]; // Config.primary_mic
    InputDevice inputs[16];
    i32     input_count;
    MicSound mic_sounds[32];
    i32     mic_sound_count;
    AppInfo apps[512];
    i32     app_count;
    i32     save_h; // Config.save_h, for games without a height of their own (save_h_for)
    FolderRule folders[32];
    i32     folder_count;
};

struct SaveRequest {
    u32      id;
    SaveKind kind;
    i64      from_us, to_us;
    char     name[256];
    bool     recording; // the recorder says it's capturing, so the newest segment is still being written
    u64      queued_ms; // GetTickCount64 when it was queued
    EditJob  edit;      // SAVE_KEEP, SAVE_SHARE and SAVE_LINK
    Path     buffer_dir; // the buffer folder it reads: a session's own, else the recorder's
    ClipAudio audio;     // a save of the buffer: what its Mix takes and which tracks it keeps
    bool     exact;     // a clip cut on from_us and to_us (the video encoded), not on the segments around them
    char     stem[256]; // a clip or session's file name typed by hand (no extension); empty = the name template
    char     game_exe[64]; // the exe of the game `name` names, when known; empty = found from the games played in it
    bool     source;       // a clip kept as recorded, whatever its game's save height (the timeline's saves)
};

static bool word_list_has(const char *list, const char *word); // plugins.cpp

// The only data shared between the main thread and the worker, always under `lock`.
struct SaveQueue {
    SRWLOCK            lock;
    CONDITION_VARIABLE wake;
    SaveRequest        items[32];
    i32                count;
    SaveSettings       settings;  // from the newest save_range: a job runs with the settings of when it started
    u32                cancel_id; // the running job should stop
    u32                running_id; // the job the worker has, 0 = none
    bool               running;   // the worker has a job
    bool               stop;
    HANDLE             thread;
};

// Two lanes, each with its own worker, one job at a time in each: Share's and links' copies (SAVE_SHARE, SAVE_LINK)
// go in g_share_q, every other job in g_save_q, so a share is made while a clip is still saving. Share has the GPU's
// video encoder first: while the share lane runs a job, a save encoding on the GPU is held (save_media_hold) and
// carries on once the share lane is done.
static SaveQueue g_save_q, g_share_q;
static SaveQueue *const g_save_lanes[] = {&g_save_q, &g_share_q};
static volatile LONG g_share_busy; // the share lane runs a job
static volatile LONG g_save_gpu;   // the save lane runs a job encoding on the GPU
static volatile LONG g_save_held;  // and it is held for the share lane

// ---------------------------------------------------------------------------------------------------------------
// Worker side. A lane's worker keeps its data in its own SaveWork; the rest are plain statics of g_save_q's worker.

// A chapter of a saved file: a marker, or (in a session) where a game starts
struct Chapter { i64 t_us; char title[256]; u8 colour; }; // t_us is wall clock; colour: MARKER_COLOURS, 0 = none

struct Track {
    char title[128];
    char exe[64]; // app tracks: the exe; input tracks: the device's endpoint id
    char device[128]; // a mic track's endpoint id, for its sound (MicSound); "" = not known (the default sound)
    bool input;   // an input other than Windows' default
    bool mic;     // the Mic or another input: its sound is applied
    bool chat;    // a Chat app (each Discord person is an exe of their own)
    bool mono;    // kept in mono (Options: voices in mono, or the input's own setting)
    bool game;
    bool raw;     // a mic as recorded, beside the processed one (Config.mic_raw): no streams of its own, in no Mix
    bool extra;   // a mic other than the main one (Config.primary_mic)
    bool in_mix;  // the Mix takes it (SaveRequest.audio)
    i32  raw_of;  // with raw: that processed track
    i32  rank;    // position in time played (most first); INT32_MAX for apps
};

// A track's kind as a file's comment says it (MediaInfo.kinds)
static char track_kind_letter(const Track &t)
{
    return t.raw ? 'r' : t.extra ? 'e' : t.mic ? 'm' : t.chat ? 'c' : t.game ? 'g' : 'a';
}

// A track's source ID (MediaInfo.ids): the same for a source in every save, so tracks of one source can be matched
// across files. A hash of what it records: an app's exe, an input's device, a mic as recorded apart from the mic.
// Never 0, which the Mix has.
static u32 track_source_id(const Track &t)
{
    char what[200];
    snprintf(what, sizeof what, "%s:%s", t.raw ? "raw" : t.mic || t.input ? "in" : "app", t.exe[0] ? t.exe : t.title);
    for (char *c = what; *c; c++) *c = (char)tolower((u8)*c);
    u64 h = fnv64(what, strlen(what));
    u32 id = (u32)(h ^ h >> 32);
    return id ? id : 1;
}

// The ids part of a Rekodr file's comment: "0,<hex>,..." a track each, in `out`
static void ids_text(const u32 *ids, i32 n, char *out, i32 cap)
{
    i32 k = 0;
    out[0] = 0;
    for (i32 i = 0; i < n && k < cap; i++) k += snprintf(out + k, cap - k, "%s%x", i ? "," : "", ids[i]);
}

struct SavePart { i64 from, to, delay; }; // one stretch of a stream used in one piece: us into the stream, delay

struct SaveWork {
    BufferIdx    buf;
    SaveSettings cfg;
    SaveRequest  req;
    Piece        pieces[512];
    i32          piece_count;
    i32          streams[128];      // indexes into buf.streams of those overlapping the clip
    i32          stream_track[128]; // the track each goes on, -1 = none (ignored apps)
    i32          stream_parts[128]; // stretches of it used (0 = it only overlaps a gap)
    i32          stream_segs[128][2]; // its segments that reach into the clip, [first, end) within the stream
    i32          stream_count;
    Track        tracks[130];
    i32          track_count;
    GameTime     games[64];
    i32          game_count;
    SavePart     parts[512];
    char         graph[1 << 20];
    i32          graph_len;
    bool         graph_full;
    MediaJob     job;               // a save's media work, run in this process (media.cpp)
    // How the last ffmpeg run went, for the save's timing line: ms from its start to its first progress, ms it ran,
    // and the last speed it reported ("1.23x")
    u64          ff_first_ms, ff_ms;
    char         ff_speed[24];
    // Where the progress of save_media lands in the save's 1000: from ff_from over ff_span (0 = all)
    i32          ff_from, ff_span;
    i64          ff_last_permille;
    Chapter      chapters[256];     // save_run's chapters, and the ffmetadata made of them
    char         chapter_meta[1 << 17];
    Marker       marks[256];
    MediaProbe   probe;             // copy_plan's probe of the footage
    i32          smart_ends;        // save_run's last smart cut: how many ends it encoded (0 = none)
    i32          smart_frames[2];   // and the frames in each (first, last)
    char         method[96];        // what its media work did to the video (save_method_note), for Share's log
};

static SaveWork g_save_work, g_share_work;

// The save lane and the share lane run at the same time, so what a save keeps outside its SaveWork and its stack is
// an array of two, one for each lane: this is the index.
enum { SAVE_LANES = 2 };
static i32 save_lane(const SaveWork *w) { return w == &g_share_work; }

static void save_post(i64 kind, u32 id, i64 value, const char *text)
{
    Event e = {};
    e.kind = EV_SAVE;
    e.a = kind;
    e.b = (i64)id | (value << 32);
    if (text) str_set(e.text, text);
    event_post(e);
}

static bool save_cancelled(u32 id)
{
    bool c = false;
    for (SaveQueue *q : g_save_lanes) {
        AcquireSRWLockShared(&q->lock);
        c |= q->cancel_id == id || q->stop;
        ReleaseSRWLockShared(&q->lock);
    }
    return c;
}

static const AppInfo *save_app(const SaveSettings &c, const char *exe)
{
    for (i32 i = 0; i < c.app_count; i++)
        if (!strcmp(c.apps[i].exe.s, exe)) return &c.apps[i];
    return 0;
}

// By the path it was recorded from, so a folder rule covers it.
static AppCategory save_category(const SaveSettings &c, const char *exe, const char *path)
{
    return app_category_in(c.apps, c.app_count, c.folders, c.folder_count, exe, path);
}

// Drops what a file name can't hold.
static void clean_name(char *s)
{
    char *w = s;
    for (char *r = s; *r; r++)
        if (!strchr("<>:\"/\\|?*", *r) && (u8)*r >= 32) *w++ = *r;
    *w = 0;
    char *t = trim(s);
    if (t != s) memmove(s, t, strlen(t) + 1);
    for (size_t n = strlen(s); n && s[n - 1] == '.'; n--) s[n - 1] = 0; // Windows drops trailing dots
}

// A readable name: the one set in Options (`a`, its entry, may be 0), else a VoiceStreams person's (voicestreams_name),
// else for a java not named yet Minecraft when it is sorted as a game, else Java (as audio_display_name), else the
// games list's (Counter-Strike 2 from cs2.exe), else "Overwatch" from overwatch.exe.
static void display_name_of(const AppInfo *a, const char *exe, char *out, i32 cap)
{
    GameInfo g;
    if (a && (a->name.s[0] || a->desc.s[0])) {
        snprintf(out, cap, "%s", a->name.s[0] ? a->name.s : a->desc.s);
    } else if (voicestreams_name(exe, out, cap)) {
    } else if (is_java_exe(exe)) {
        snprintf(out, cap, "%s", a && a->category == CAT_GAME ? "Minecraft" : "Java");
    } else if (gamedb_by_exe(exe, "", "", "", &g) && g.name[0]) {
        snprintf(out, cap, "%s", g.name);
    } else {
        snprintf(out, cap, "%s", exe);
        size_t n = strlen(out);
        if (n > 4 && !_stricmp(out + n - 4, ".exe")) out[n - 4] = 0;
        out[0] = (char)toupper((u8)out[0]);
    }
    clean_name(out);
}

static void display_name(const SaveSettings &c, const char *exe, char *out, i32 cap)
{
    display_name_of(save_app(c, exe), exe, out, cap);
}

// The exe of the game a save is filed under by `name`: `exe` when the caller knows it (a session's, whatever the
// game is called now), else the one of `games` (n of them) shown by that name, else "": a game picked by hand that
// wasn't played in the range has none.
static const char *save_game_exe(const SaveSettings &c, const GameTime *games, i32 n, const char *name, const char *exe)
{
    if (exe[0]) return exe;
    for (i32 i = 0; i < n; i++) {
        char shown[256];
        display_name(c, games[i].exe, shown, sizeof shown);
        clean_name(shown);
        if (!_stricmp(shown, name)) return games[i].exe;
    }
    return "";
}

static SYSTEMTIME local_time(i64 us)
{
    i64 t = us * 10 + 116444736000000000LL;
    FILETIME ft = {(DWORD)t, (DWORD)(t >> 32)};
    SYSTEMTIME utc, local;
    FileTimeToSystemTime(&ft, &utc);
    if (!SystemTimeToTzSpecificLocalTime(0, &utc, &local)) local = utc;
    return local;
}

// A clip's or session's file name (no folder, " (2)" or ".mp4") from a template: {game} is `game`, and {YYYY} {YY}
// {MM} {DD} {hh} {mm} {ss} the local time `start_us` (24-hour). What a file name can't hold is dropped; a template
// that leaves nothing gives the game.
static void save_name_expand(const char *tmpl, const char *game, i64 start_us, char *out, i32 cap)
{
    static const char *const tokens[] = {"{game}", "{YYYY}", "{YY}", "{MM}", "{DD}", "{hh}", "{mm}", "{ss}"};
    SYSTEMTIME t = local_time(start_us);
    const i32 nums[] = {0, t.wYear, t.wYear % 100, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond};
    i32 n = 0;
    for (const char *p = tmpl; *p && n < cap - 1;) {
        i32 k = 0;
        while (k < COUNT(tokens) && strncmp(p, tokens[k], strlen(tokens[k]))) k++;
        if (k == COUNT(tokens)) {
            out[n++] = *p++;
            continue;
        }
        char v[128];
        if (k == 0) snprintf(v, sizeof v, "%s", game);
        else snprintf(v, sizeof v, k == 1 ? "%04d" : "%02d", nums[k]);
        n += snprintf(out + n, cap - n, "%s", v);
        if (n > cap - 1) n = cap - 1;
        p += strlen(tokens[k]);
    }
    out[n] = 0;
    clean_name(out);
    if (!out[0]) snprintf(out, cap, "%s", game);
}

// The file name a clip or session of footage from `start_us` gets with its template in Options: `game_exe` is the
// game played most in it ("" = the desktop), `name` one typed for it, which stands in for the game ("" = none).
static void save_file_name(const char *game_exe, const char *name, i64 start_us, bool session, char *out, i32 cap)
{
    char game[256] = "";
    if (name && name[0]) {
        str_set(game, name);
        clean_name(game);
    }
    if (!game[0] && game_exe && game_exe[0]) {
        audio_display_name(g_app.config, game_exe, game, sizeof game);
        clean_name(game);
    }
    if (!game[0]) str_set(game, GAME_DESKTOP);
    save_name_expand(session ? g_app.config.session_names : g_app.config.clip_names, game, start_us, out, cap);
}

// A time of day the way Options > General sets it: "9:04 pm" or "21:04" ("9:04:05 pm", "21:04:05" with seconds).
static void fmt_hm(const SYSTEMTIME &t, char *out, i32 cap, bool secs = false)
{
    char sec[8] = "";
    if (secs) snprintf(sec, sizeof sec, ":%02d", t.wSecond);
    if (g_app.config.clock_24h) snprintf(out, cap, "%02d:%02d%s", t.wHour, t.wMinute, sec);
    else snprintf(out, cap, "%d:%02d%s %s", t.wHour % 12 ? t.wHour % 12 : 12, t.wMinute, sec, t.wHour < 12 ? "am" : "pm");
}

static void graph_add(SaveWork *w, const char *fmt, ...)
{
    if (w->graph_full) return;
    va_list args;
    va_start(args, fmt);
    i32 room = (i32)sizeof w->graph - w->graph_len;
    i32 n = vsnprintf(w->graph + w->graph_len, room, fmt, args);
    va_end(args);
    if (n < 0 || n >= room) { w->graph_full = true; return; }
    w->graph_len += n;
}

static void us_secs(i64 us, char (&out)[32]) { snprintf(out, sizeof out, "%.6f", (f64)us / 1e6); }

// The segments a save from `from` to `to` takes: [*first, the return value), from the first one that ends after
// `from` up to the last one that starts before `to`. The Timeline's Play maps its pieces with the same pick.
static i32 segs_pick(const BufferIdx &b, i64 from, i64 to, i32 *first)
{
    i32 i = 0;
    while (i < b.seg_count && b.segs[i].end_us <= from) i++;
    *first = i;
    while (i < b.seg_count && b.segs[i].start_us < to) i++;
    return i;
}

struct SegsTidy {
    i32 cut, dropped; // earlier segments cut short, and left out, where runs overlap
    i64 cut_us;       // the footage that took
};

// Concat plays the segments end to end, and the audio graph lays each piece at its own time, so no segment may
// start before the one ahead of it ends. A run the recorder starts before the last one has stopped overlaps it by
// a moment: the earlier run gives way, cut where the later one starts, and its segments past that point are left
// out. A segment with no length is left out too. Keeps the segments in [first, end) in place; returns the new end.
static i32 segs_tidy(VideoSeg *segs, i32 first, i32 end, SegsTidy *t)
{
    i32 n = first;
    for (i32 i = first; i < end; i++) {
        VideoSeg s = segs[i];
        if (s.end_us <= s.start_us) continue;
        while (n > first && segs[n - 1].end_us > s.start_us + 50000) {
            VideoSeg &p = segs[n - 1];
            if (p.start_us >= s.start_us - 50000) {
                t->cut_us += p.end_us - p.start_us;
                t->dropped++;
                n--;
                continue;
            }
            t->cut_us += p.end_us - s.start_us;
            p.outpoint -= (f64)(p.end_us - s.start_us) / 1e6;
            p.end_us = s.start_us;
            t->cut++;
            break;
        }
        segs[n++] = s;
    }
    return n;
}

// segs_tidy on a save's segments, logging what it left out.
static i32 tidy_segs(SaveWork *w, i32 first, i32 end)
{
    BufferIdx &b = w->buf;
    for (i32 i = first; i < end; i++) {
        const VideoSeg &s = b.segs[i];
        if (s.end_us <= s.start_us)
            log_line("save %u: segment %s\\%s has no length; left out", w->req.id, b.runs[s.run].name, s.name);
    }
    SegsTidy t = {};
    i32 n = segs_tidy(b.segs, first, end, &t);
    if (t.dropped || t.cut)
        log_line("save %u: runs overlap; %.3f s of the earlier footage left out (%d segments cut, %d left out)",
                 w->req.id, (f64)t.cut_us / 1e6, t.cut, t.dropped);
    return n;
}

// Segments that join up (within 50 ms) are one piece; a recording gap starts the next.
static void make_pieces(SaveWork *w, i32 first, i32 end)
{
    w->piece_count = 0;
    i64 offset = 0;
    for (i32 i = first; i < end; i++) {
        const VideoSeg &s = w->buf.segs[i];
        Piece *last = w->piece_count ? &w->pieces[w->piece_count - 1] : 0;
        i64 gap = last ? s.start_us - last->end_us : 0;
        if (last && gap <= 50000 && gap >= -50000) {
            offset += s.end_us - last->end_us;
            last->end_us = s.end_us;
        } else if (w->piece_count < COUNT(w->pieces)) {
            w->pieces[w->piece_count++] = {s.start_us, s.end_us, offset};
            offset += s.end_us - s.start_us;
        }
    }
}

// What render_saved_clip did to a clip's edit file, for render_saved_undo
struct SavedEdit {
    bool wrote, there; // it wrote the file; the file was there before
    i32  height;       // and the height it had
};
static SavedEdit render_saved_clip(const SaveSettings &c, const Path &clip, const char *game_exe); // render.cpp
static void render_saved_undo(const SaveSettings &c, const Path &clip, const SavedEdit &e);

// The clip's layers, [from, to) of the buffer's, written beside its edit as Data\<video's name>.layers.txt with
// its pieces. It is written even with no layers: the pieces place markers that come after the save (layers_mark_add).
static void save_layers(const SaveWork *w, i64 from, i64 to, const Path &video)
{
    static LayerSet set;
    layers_slice(from, to, &set);
    if (!layers_write(layers_video_path(w->cfg.save_dir, video), set, w->pieces, w->piece_count))
        log_line("save %u: couldn't write its layers", w->req.id);
    layer_set_free(&set);
}

// A colour (0xRRGGBB) as Premiere writes a marker's, its pproColor: 0xAABBGGRR as a number
static u32 ppro_colour(u32 rgb) { return 0xff000000u | (rgb & 255) << 16 | (rgb & 0xff00) | (rgb >> 16 & 255); }

// The same markers as XMP (an xpacket), which Premiere reads where it reads no MP4 chapters: one xmpDM marker each at
// its millisecond (frameRate f1000), without the lead. A coloured one carries the colour as Premiere writes it: a
// cue point parameter holding {"color":N}, N its pproColor (ppro_colour). False when it doesn't fit.
static bool xmp_markers_text(const Chapter *ch, const i64 *at, const i32 *kept, i32 m, char *out, i32 cap)
{
    i32 len = snprintf(out, cap,
                       "<?xpacket begin=\"\" id=\"W5M0MpCehiHzreSzNTczkc9d\"?><x:xmpmeta xmlns:x=\"adobe:ns:meta/\">"
                       "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
                       "<rdf:Description rdf:about=\"\" xmlns:xmpDM=\"http://ns.adobe.com/xmp/1.0/DynamicMedia/\">"
                       "<xmpDM:Tracks><rdf:Bag>"
                       "<rdf:li rdf:parseType=\"Resource\"><xmpDM:trackName>Markers</xmpDM:trackName>"
                       "<xmpDM:trackType>Comment</xmpDM:trackType><xmpDM:frameRate>f1000</xmpDM:frameRate>"
                       "<xmpDM:markers><rdf:Seq>");
    for (i32 i = 0; i < m && len < cap; i++) {
        if (kept[i] < 0) continue;
        len += snprintf(out + len, cap - len,
                        "<rdf:li rdf:parseType=\"Resource\"><xmpDM:startTime>%lld</xmpDM:startTime>"
                        "<xmpDM:duration>0</xmpDM:duration><xmpDM:name>", at[i] / 1000);
        for (const char *p = ch[kept[i]].title; *p && len + 8 < cap; p++) {
            const char *e = *p == '&' ? "&amp;" : *p == '<' ? "&lt;" : *p == '>' ? "&gt;" : *p == '"' ? "&quot;" : 0;
            if (e) len += snprintf(out + len, cap - len, "%s", e);
            else if (*p == '\r' || *p == '\n') out[len++] = ' ';
            else out[len++] = *p;
        }
        if (len < cap) len += snprintf(out + len, cap - len, "</xmpDM:name>");
        u8 colour = ch[kept[i]].colour;
        if (colour && colour < COUNT(MARKER_COLOURS) && len < cap) {
            len += snprintf(out + len, cap - len,
                            "<xmpDM:cuePointParams><rdf:Seq><rdf:li rdf:parseType=\"Resource\"><xmpDM:key>"
                            "keywordExtDVAv1_deca2d27-2be3-4c05-b564-7899e477f89b</xmpDM:key><xmpDM:value>"
                            "{&quot;color&quot;:%u}</xmpDM:value></rdf:li></rdf:Seq></xmpDM:cuePointParams>",
                            ppro_colour(MARKER_COLOURS[colour].rgb));
        }
        if (len < cap) len += snprintf(out + len, cap - len, "</rdf:li>");
    }
    if (len < cap)
        len += snprintf(out + len, cap - len, "</rdf:Seq></xmpDM:markers></rdf:li></rdf:Bag></xmpDM:Tracks>"
                        "</rdf:Description></rdf:RDF></x:xmpmeta><?xpacket end=\"w\"?>");
    return len < cap;
}

// The chapters as an ffmetadata file, each running to the next one (the last to the end). Chapters in a gap and
// ones on the same millisecond as the one before are left out. MP4 players start the first chapter at 0, so when
// the first is later, a chapter titled `lead` comes before it. With `xmp`, the same markers go there as XMP
// (xmp_markers_text), "" when they don't fit. Returns how many chapters were written; 0 = none.
static i32 chapters_text(const Piece *pieces, i32 piece_count, i64 total_us, Chapter *ch, i32 n, const char *lead,
                         char *out, i32 cap, char *xmp = 0, i32 xmp_cap = 0)
{
    for (i32 i = 1; i < n; i++) { // oldest first
        Chapter c = ch[i];
        i32 j = i;
        while (j > 0 && ch[j - 1].t_us > c.t_us) { ch[j] = ch[j - 1]; j--; }
        ch[j] = c;
    }
    i64 at[257];
    i32 kept[257], m = 0;
    for (i32 i = 0; i < n && m < COUNT(at) - 1; i++) { // room for the lead
        i64 t = file_time(pieces, piece_count, ch[i].t_us);
        if (t < 0 || t / 1000 >= total_us / 1000 || (m && t / 1000 <= at[m - 1] / 1000)) continue;
        at[m] = t;
        kept[m++] = i;
    }
    if (m && at[0] / 1000 > 0) {
        memmove(at + 1, at, m * sizeof at[0]);
        memmove(kept + 1, kept, m * sizeof kept[0]);
        at[0] = 0;
        kept[0] = -1;
        m++;
    }
    i32 len = snprintf(out, cap, ";FFMETADATA1\n");
    for (i32 i = 0; i < m && len < cap; i++) {
        len += snprintf(out + len, cap - len, "[CHAPTER]\nTIMEBASE=1/1000\nSTART=%lld\nEND=%lld\ntitle=", at[i] / 1000,
                        (i + 1 < m ? at[i + 1] : total_us) / 1000);
        for (const char *p = kept[i] < 0 ? lead : ch[kept[i]].title; *p && len + 3 < cap; p++) { // ffmetadata escapes these with a backslash
            if (*p == '\r' || *p == '\n') { out[len++] = ' '; continue; }
            if (strchr("=;#\\", *p)) out[len++] = '\\';
            out[len++] = *p;
        }
        if (len + 1 < cap) out[len++] = '\n';
        out[len < cap ? len : cap - 1] = 0;
    }
    if (xmp && !xmp_markers_text(ch, at, kept, m, xmp, xmp_cap)) xmp[0] = 0;
    return len < cap ? m : 0;
}

// XMP's box in an MP4: a top-level uuid box with this id, after the media data
static const u8 XMP_UUID[16] = {0xbe, 0x7a, 0xcf, 0xcb, 0x97, 0xa9, 0x42, 0xe8,
                                0x9c, 0x71, 0x99, 0x94, 0x91, 0xe3, 0xaf, 0xac};

// Appends the XMP in `xmp_file` (markers.xmp, written with the chapters) to the finished MP4 as XMP's uuid box
// (dev_xmp_markers). Nothing when there's no such file.
static void xmp_append(const Path &mp4, const Path &xmp_file, u32 id)
{
    enum { CAP = 1 << 17 };
    FILE *f = _wfopen(xmp_file.s, L"rb");
    if (!f) return;
    char *xmp = (char *)malloc(CAP);
    size_t n = xmp ? fread(xmp, 1, CAP, f) : 0;
    fclose(f);
    FILE *o = n && n < CAP ? _wfopen(mp4.s, L"ab") : 0;
    if (!o) {
        free(xmp);
        return;
    }
    u32 size = (u32)(8 + sizeof XMP_UUID + n);
    u8 head[8] = {(u8)(size >> 24), (u8)(size >> 16), (u8)(size >> 8), (u8)size, 'u', 'u', 'i', 'd'};
    bool ok = fwrite(head, 1, 8, o) == 8 && fwrite(XMP_UUID, 1, sizeof XMP_UUID, o) == sizeof XMP_UUID &&
              fwrite(xmp, 1, n, o) == n;
    ok = fclose(o) == 0 && ok;
    free(xmp);
    log_line("save %u: its markers as XMP%s", id, ok ? "" : ": couldn't write them");
}

// A clip's own block in its MP4: a top-level uuid box of fixed size, always the file's last 4 KB, with the clip's
// random ID. The first half is filled and the second left empty. Whatever changes a block writes over the half with
// the lower count, and the other one counts until that is whole, so the file's size never changes.
struct ClipBlockHalf {
    u32  count;      // 0: never written
    u32  sum;        // the low half of fnv64 over count and text
    char text[2028]; // "key = value" lines, the rest zeros: id (32 hex digits) and version (the Rekodr that saved it)
};
struct ClipBlock {
    u8 size[4]; // big-endian, as every box's
    u8 type[4];
    u8 uuid[16];
    ClipBlockHalf half[2];
};
static_assert(sizeof(ClipBlock) == 4096, "the block has no padding");
static const u8 CLIP_BLOCK_HEAD[24] = {0,    0,    0x10, 0,    'u',  'u',  'i',  'd',  0x52, 0x3b, 0x8e, 0x61,
                                       0x0f, 0xd4, 0x4c, 0x97, 0xa5, 0x2e, 0x7d, 0x18, 0xc6, 0x43, 0xb9, 0x0a};

static u32 clip_block_sum(const ClipBlockHalf &h)
{
    return (u32)fnv64(h.text, sizeof h.text, fnv64(&h.count, sizeof h.count));
}

// A block with a new ID; false when Windows gives no random numbers
static bool clip_block_make(ClipBlock *b)
{
    u8 raw[16];
    if (!BCRYPT_SUCCESS(BCryptGenRandom(0, raw, sizeof raw, BCRYPT_USE_SYSTEM_PREFERRED_RNG))) return false;
    memset(b, 0, sizeof *b);
    memcpy(b, CLIP_BLOCK_HEAD, sizeof CLIP_BLOCK_HEAD);
    char id[33];
    for (i32 i = 0; i < 16; i++) snprintf(id + i * 2, 3, "%02x", raw[i]);
    ClipBlockHalf &h = b->half[0];
    h.count = 1;
    snprintf(h.text, sizeof h.text, "id = %s\nversion = %s\n", id, REKODR_VERSION);
    h.sum = clip_block_sum(h);
    return true;
}

// Appends a block to the finished MP4. When it can't be written the file is cut back to what it was: the clip is
// kept without an ID.
static void clip_block_append(const Path &mp4, u32 id)
{
    ClipBlock b;
    HANDLE h = clip_block_make(&b) ? CreateFileW(mp4.s, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, 0,
                                                 OPEN_EXISTING, 0, 0)
                                   : INVALID_HANDLE_VALUE;
    LARGE_INTEGER end = {};
    bool ok = h != INVALID_HANDLE_VALUE && GetFileSizeEx(h, &end) && SetFilePointerEx(h, end, 0, FILE_BEGIN);
    if (ok) {
        DWORD wrote = 0;
        ok = WriteFile(h, &b, sizeof b, &wrote, 0) && wrote == sizeof b && !(g_write_fail && g_write_fail(mp4));
        if (!ok && SetFilePointerEx(h, end, 0, FILE_BEGIN)) SetEndOfFile(h);
    }
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (!ok) log_line("save %u: couldn't write the clip's ID: it's kept without one", id);
}

// The times of the markers in an MP4's XMP (xmp_markers_text's, in milliseconds) into ms, up to cap: the ones
// Premiere shows as the clip's own. How many; 0 when it carries no XMP.
static i32 xmp_marker_ms(const Path &mp4, i64 *ms, i32 cap)
{
    FILE *f = _wfopen(mp4.s, L"rb");
    if (!f) return 0;
    i32 n = 0;
    u8 h[8];
    while (fread(h, 1, 8, f) == 8) { // the top-level boxes
        u64 size = (u64)h[0] << 24 | (u64)h[1] << 16 | (u64)h[2] << 8 | h[3];
        u64 head = 8;
        if (size == 1) { // a 64-bit size
            u8 b[8];
            if (fread(b, 1, 8, f) != 8) break;
            size = 0;
            for (u8 x : b) size = size << 8 | x;
            head = 16;
        }
        if (size < head) break; // 0: to the end of the file, and no XMP after it
        u64 body = size - head;
        if (!memcmp(h + 4, "uuid", 4) && body > sizeof XMP_UUID && body <= (1 << 20)) {
            u8 id[sizeof XMP_UUID];
            if (fread(id, 1, sizeof id, f) != sizeof id) break;
            body -= sizeof id;
            if (!memcmp(id, XMP_UUID, sizeof id)) {
                char *x = (char *)malloc(body + 1);
                size_t got = x ? fread(x, 1, body, f) : 0;
                if (x) {
                    x[got] = 0;
                    for (const char *p = x; n < cap && (p = strstr(p, "<xmpDM:startTime>")) != 0;) {
                        p += 17;
                        ms[n++] = _strtoi64(p, 0, 10);
                    }
                    free(x);
                }
                break;
            }
        }
        if (_fseeki64(f, (i64)body, SEEK_CUR)) break;
    }
    fclose(f);
    return n;
}

// The wall-clock span of a stream's remaining segments; the end is INT64_MAX while it's still recording.
// Where the first sample of a stream's segment plays, from the stream's start, given where list.csv says the
// segment starts (its first packet, to the ms): that packet's place, less the priming the encoder put first.
static i64 opus_seg_first_us(i64 listed_us)
{
    return (listed_us + OPUS_PACKET_US / 2) / OPUS_PACKET_US * OPUS_PACKET_US - OPUS_LEAD * 1000000 / AUDIO_RATE;
}

static void stream_span(const BufferIdx &b, i32 s, i64 *start, i64 *end)
{
    const AudioStreamInfo &st = b.streams[s];
    const AudioSeg &first = b.audio_segs[st.first_seg];
    const AudioSeg &last = b.audio_segs[st.first_seg + st.seg_count - 1];
    *start = first.start_us;
    *end = last.open ? INT64_MAX : last.end_us;
}

static bool track_before(const Track &a, const Track &b)
{
    if (a.input != b.input) return a.input;
    if (a.chat != b.chat) return a.chat;
    if (a.game != b.game) return a.game;
    return a.rank < b.rank;
}

// A mic track's sound: its device's, else the default (cleaned only).
static MicSound track_sound(const SaveWork *w, const Track &tr)
{
    return mic_sound_get(w->cfg.mic_sounds, w->cfg.mic_sound_count, tr.device);
}

// Mic (Windows' default input), then one track per other input, then per app: chat apps and people (in order of
// first sound), games (the one played most first), then the rest in order of first sound. Every stream of one device
// or exe goes on its track, titled as the Timeline's row for it ("Mic", the input's name, the app's or the person's).
// The main mic is primary_mic, else the first mic heard; every other mic track is an extra one. Which tracks the Mix
// takes is the save's ClipAudio.mix. With mic_raw, each mic track heard whose sound changes it has "<title> (raw)"
// after it. What kind each track is goes in the file's comment (track_kind_letter).
static void make_tracks(SaveWork *w)
{
    w->track_count = 1;
    w->tracks[0] = {};
    str_set(w->tracks[0].title, "Mic");
    w->tracks[0].mono = w->cfg.voice_mono;
    w->tracks[0].mic = true;
    bool heard = false;
    for (i32 i = 0; i < w->stream_count; i++) {
        const AudioStreamInfo &st = w->buf.streams[w->streams[i]];
        if (!st.mic || st.path[0]) continue;
        heard = true;
        if (st.device[0]) str_set(w->tracks[0].device, st.device); // the newest stream's device, if it changed
    }
    i32 first = w->track_count; // the first track an input or app may take
    for (i32 i = 0; i < w->stream_count; i++) {
        const AudioStreamInfo &st = w->buf.streams[w->streams[i]];
        w->stream_track[i] = -1;
        if (st.mic && !st.path[0]) { w->stream_track[i] = 0; continue; }
        AppCategory cat = st.mic ? CAT_NONE : save_category(w->cfg, st.exe, st.path);
        if (cat == CAT_IGNORED) continue;
        const char *key = st.mic ? st.path : st.exe;
        i32 t = first;
        while (t < w->track_count && (w->tracks[t].input != st.mic || strcmp(w->tracks[t].exe, key))) t++;
        if (t == w->track_count) {
            if (t == COUNT(w->tracks)) continue;
            Track *tr = &w->tracks[w->track_count++];
            *tr = {};
            str_set(tr->exe, key);
            tr->input = tr->mic = st.mic;
            if (st.mic) str_set(tr->device, st.path);
            tr->chat = cat == CAT_COMMUNICATION;
            tr->game = cat == CAT_GAME;
            char name[96];
            if (tr->input) {
                const InputDevice *d = config_input(w->cfg.inputs, w->cfg.input_count, st.path);
                input_short_name(d ? d->name : st.exe, name, sizeof name);
                tr->mono = !d || !d->stereo;
            } else {
                display_name(w->cfg, st.exe, name, sizeof name);
                tr->mono = tr->chat && w->cfg.voice_mono;
            }
            snprintf(tr->title, sizeof tr->title, "%s", name);
            tr->rank = INT32_MAX;
            for (i32 g = 0; g < w->game_count; g++)
                if (!strcmp(w->games[g].exe, st.exe)) { tr->rank = g; break; }
        }
        w->stream_track[i] = t;
    }
    // Insertion sort (stable) of the app tracks, remembering where each one went.
    i32 order[COUNT(w->tracks)]; // order[new] = old
    for (i32 t = 0; t < w->track_count; t++) order[t] = t;
    for (i32 i = first + 1; i < w->track_count; i++) {
        Track tr = w->tracks[i];
        i32 old = order[i];
        i32 j = i;
        for (; j > first && track_before(tr, w->tracks[j - 1]); j--) {
            w->tracks[j] = w->tracks[j - 1];
            order[j] = order[j - 1];
        }
        w->tracks[j] = tr;
        order[j] = old;
    }
    i32 moved_to[COUNT(w->tracks)];
    for (i32 t = 0; t < w->track_count; t++) moved_to[order[t]] = t;
    for (i32 i = 0; i < w->stream_count; i++)
        if (w->stream_track[i] >= 0) w->stream_track[i] = moved_to[w->stream_track[i]];
    // The main mic: the one set when it's in the clip, else the first heard
    i32 main = -1;
    const char *set = w->cfg.primary_mic;
    for (i32 t = 0; t < w->track_count && main < 0; t++) {
        const Track &tr = w->tracks[t];
        if (tr.mic && (set[0] ? tr.input && !_stricmp(tr.exe, set) : t == 0 && heard)) main = t;
    }
    for (i32 t = 0; t < w->track_count && main < 0; t++)
        if (w->tracks[t].mic && (t > 0 || heard)) main = t;
    for (i32 t = 0; t < w->track_count; t++) {
        if (!w->tracks[t].mic || t == main) continue;
        w->tracks[t].extra = true;
    }
    for (i32 t = 0; t < w->track_count; t++) {
        Track &tr = w->tracks[t];
        u8 part = tr.mic ? (tr.extra ? MIX_EXTRA_MICS : MIX_MIC) : tr.chat ? MIX_CHAT : tr.game ? MIX_GAMES : MIX_APPS;
        tr.in_mix = (w->req.audio.mix & part) != 0;
    }
    // The raw tracks, each after its mic
    for (i32 t = 0; w->cfg.mic_raw && t < w->track_count && w->track_count < (i32)COUNT(w->tracks); t++) {
        if (!w->tracks[t].mic || (t == 0 && !heard) || mic_sound_plain(track_sound(w, w->tracks[t]))) continue;
        for (i32 k = w->track_count; k > t + 1; k--) w->tracks[k] = w->tracks[k - 1];
        w->track_count++;
        for (i32 i = 0; i < w->stream_count; i++)
            if (w->stream_track[i] > t) w->stream_track[i]++;
        Track *raw = &w->tracks[t + 1];
        *raw = w->tracks[t];
        snprintf(raw->title, sizeof raw->title, "%s%s", w->tracks[t].title, MIC_RAW_SUFFIX);
        raw->raw = true;
        raw->mic = false;
        raw->in_mix = false;
        raw->raw_of = t;
        t++;
    }
    // Past what the editor reads (the Mix is one of them), the last tracks share one: other apps go first.
    const i32 max = MEDIA_MAX_TRACKS - 1;
    if (w->track_count > max) {
        for (i32 i = 0; i < w->stream_count; i++)
            if (w->stream_track[i] > max - 1) w->stream_track[i] = max - 1;
        Track *last = &w->tracks[max - 1];
        *last = {};
        str_set(last->title, "Other");
        last->in_mix = (w->req.audio.mix & MIX_APPS) != 0;
        w->track_count = max;
    }
}

// The filter graph for the audio tracks. Input 0 is the video; stream i is input i + 1. A stream's concat input
// starts at its first remaining segment and is placed by its sample count from that segment's first sample (the
// recorder keeps sample n at n / 48000 s from the stream's start). Each stretch of it is trimmed and delayed to its
// place in the file.
// Each mic track gets its sound (micfx.cpp) before anything takes it; its raw track is the mic before that.
// `mix_only` (a copy, or "Main track only"): the Mix and nothing else, so no track is written on its own.
static void make_graph(SaveWork *w, i64 total_us, bool mix_only)
{
    w->graph_len = 0;
    w->graph_full = false;
    w->graph[0] = 0;
    char a[32], b[32], total[32];
    us_secs(total_us, total);
    for (i32 i = 0; i < w->stream_count; i++) {
        // An ignored app's stream is on no track: no pieces, or ffmpeg fails on outputs that go nowhere.
        if (w->stream_track[i] < 0) {
            w->stream_parts[i] = 0;
            continue;
        }
        // Its input is only the segments that reach into the clip, so it starts at the first one's start
        i64 start, avail_end;
        stream_span(w->buf, w->streams[i], &start, &avail_end);
        const AudioStreamInfo &st = w->buf.streams[w->streams[i]];
        i64 base = st.start_us + opus_seg_first_us(w->buf.audio_segs[st.first_seg + w->stream_segs[i][0]].start_us - st.start_us);
        SoundPart heard[16];
        i32 n = 0, heard_n = sound_parts(w->buf, w->streams[i], heard, COUNT(heard));
        for (i32 k = 0; k < w->piece_count; k++) {
            const Piece &p = w->pieces[k];
            for (i32 h = 0; h < heard_n && n < COUNT(w->parts); h++) {
                i64 from = p.start_us > start ? p.start_us : start, to = p.end_us < avail_end ? p.end_us : avail_end;
                if (heard[h].from > from) from = heard[h].from;
                if (heard[h].to < to) to = heard[h].to;
                if (to - from > 1000) w->parts[n++] = {from - base, to - base, p.offset_us + (from - p.start_us)};
            }
        }
        w->stream_parts[i] = n;
        if (n > 1) {
            graph_add(w, "[%d:a]asetpts=N/SR/TB,asplit=%d", i + 1, n);
            for (i32 j = 0; j < n; j++) graph_add(w, "[s%d_%d]", i, j);
            graph_add(w, ";\n");
        }
        for (i32 j = 0; j < n; j++) {
            us_secs(w->parts[j].from, a);
            us_secs(w->parts[j].to, b);
            if (n > 1) graph_add(w, "[s%d_%d]", i, j);
            else graph_add(w, "[%d:a]asetpts=N/SR/TB,", i + 1);
            graph_add(w,
                      "atrim=start=%s:end=%s,asetpts=PTS-STARTPTS,aformat=sample_fmts=fltp:sample_rates=48000:"
                      "channel_layouts=stereo,adelay=%lldS:all=1[p%d_%d];\n",
                      a, b, w->parts[j].delay * 48000 / 1000000, i, j);
        }
    }
    for (i32 t = 0; t < w->track_count; t++) {
        if (w->tracks[t].raw) { // a mic as it was, on its own: [r<its mic>] from below
            if (mix_only) continue;
            i32 of = w->tracks[t].raw_of;
            if (w->tracks[t].mono) graph_add(w, "[r%d]pan=mono|c0=0.5*c0+0.5*c1[o%d];\n", of, t);
            else graph_add(w, "[r%d]anull[o%d];\n", of, t);
            continue;
        }
        i32 inputs = 0;
        for (i32 i = 0; i < w->stream_count; i++)
            if (w->stream_track[i] == t) inputs += w->stream_parts[i];
        MicSound sound = {};
        if (w->tracks[t].mic) sound = track_sound(w, w->tracks[t]);
        bool processed = w->tracks[t].mic && inputs && !mic_sound_plain(sound);
        bool raw = !mix_only && t + 1 < w->track_count && w->tracks[t + 1].raw && w->tracks[t + 1].raw_of == t;
        bool mix_raw = processed && w->tracks[t].in_mix && w->req.audio.mic_raw; // the Mix takes it before its sound
        char lab[16];
        snprintf(lab, sizeof lab, "%s%d", processed ? "u" : "t", t);
        if (inputs == 0) {
            graph_add(w, "anullsrc=r=48000:cl=stereo,atrim=duration=%s[%s];\n", total, lab);
        } else {
            for (i32 i = 0; i < w->stream_count; i++)
                if (w->stream_track[i] == t)
                    for (i32 j = 0; j < w->stream_parts[i]; j++) graph_add(w, "[p%d_%d]", i, j);
            // amix stamps its frames from its first input; once that one ends before the others (a stream's first
            // piece), the rest can come out with no timestamps, and the Mix's amix fails on them ("Invalid argument").
            // Its output is every sample of the clip in order, so they are counted afresh.
            if (inputs > 1) graph_add(w, "amix=inputs=%d:normalize=0:dropout_transition=0,asetpts=N/SR/TB,", inputs);
            graph_add(w, "apad=whole_dur=%s,atrim=duration=%s[%s];\n", total, total, lab);
        }
        if (processed) {
            char chain[1024];
            mic_chain(sound, chain, sizeof chain, t);
            i32 takers = 1 + raw + mix_raw; // its sound, its raw track, the Mix
            if (takers == 1) graph_add(w, "[u%d]%s[t%d];\n", t, chain, t);
            else {
                graph_add(w, "[u%d]asplit=%d[v%d]", t, takers, t);
                if (raw) graph_add(w, "[r%d]", t);
                if (mix_raw) graph_add(w, "[m%d]", t);
                graph_add(w, ";\n[v%d]%s[t%d];\n", t, chain, t);
            }
        }
        // The track as it is goes to its own copy and to the Mix (unless the Mix took it before its sound). A mono
        // track is only its own copy, both channels averaged.
        bool own = !mix_only, mix = w->tracks[t].in_mix && !mix_raw;
        if (own && mix && w->tracks[t].mono)
            graph_add(w, "[t%d]asplit=2[c%d][m%d];\n[c%d]pan=mono|c0=0.5*c0+0.5*c1[o%d];\n", t, t, t, t, t);
        else if (own && mix) graph_add(w, "[t%d]asplit=2[o%d][m%d];\n", t, t, t);
        else if (own && w->tracks[t].mono) graph_add(w, "[t%d]pan=mono|c0=0.5*c0+0.5*c1[o%d];\n", t, t);
        else if (own) graph_add(w, "[t%d]anull[o%d];\n", t, t);
        else if (mix) graph_add(w, "[t%d]anull[m%d];\n", t, t);
        else graph_add(w, "[t%d]anullsink;\n", t);
    }
    i32 mixed = 0;
    for (i32 t = 0; t < w->track_count; t++)
        if (w->tracks[t].in_mix) mixed++;
    if (!mixed) { // nothing in it: the Mix is silence
        graph_add(w, "anullsrc=r=48000:cl=stereo,atrim=duration=%s[mix]", total);
        return;
    }
    for (i32 t = 0; t < w->track_count; t++)
        if (w->tracks[t].in_mix) graph_add(w, "[m%d]", t);
    graph_add(w,
              "amix=inputs=%d:normalize=0:dropout_transition=0,alimiter=limit=0.98:level=0:latency=1,"
              "atrim=duration=%s[mix]",
              mixed, total);
}

// One concat-list line. A single quote in the path is closed, escaped and reopened, as the concat demuxer wants.
static void concat_line(FILE *f, const wchar_t *path)
{
    char p[MAX_PATH * 3];
    wide_to_utf8(path, p, sizeof p);
    fputs("file '", f);
    for (char *c = p; *c; c++) {
        if (*c == '\\') fputc('/', f);
        else if (*c == '\'') fputs("'\\''", f);
        else fputc(*c, f);
    }
    fputs("'\n", f);
}

static Path work_file(const Path &dir, const wchar_t *fmt, i32 n)
{
    wchar_t name[64];
    swprintf(name, COUNT(name), fmt, n);
    return path_join(dir, name);
}

// The half-written files saves and exports are writing (their "<name>.mp4.part"), one path a line (UTF-8) in
// <local_dir>\parts.txt: a path is listed, on the drive, before the file is written and taken off when its job ends.
// What's still listed at the next start was left by a crash or a power cut, and parts_sweep deletes it, so a dead .part
// never holds a name ("(2)") or sits in a folder for good. Only these files are deleted, never another program's .part.
// A finished file that can't get its name, as a virus scanner has it open, is listed as "whole<TAB><path>": it gets
// the name later (parts_name_waiting).
static const char PART_WHOLE_MARK[] = "whole\t";
enum { PART_GONE, PART_WRITING, PART_WHOLE }; // how a .part is listed: not at all, half-written, finished

// Held while parts.txt is read or changed. Main and the recorder both keep it: one writing over the other's line could
// leave a finished file listed as half-written. Waits 5 s at most, then goes on without it.
struct PartsLock {
    HANDLE turn;
    bool   mine;
    PartsLock()
    {
        wchar_t name[64]; // of the list's own folder, so a test copy has its own
        swprintf(name, COUNT(name), L"Local\\rekodr.parts.%08x", home_hash(g_app.paths.local_dir.s));
        turn = CreateMutexW(0, FALSE, name);
        DWORD got = turn ? WaitForSingleObject(turn, 5000) : WAIT_FAILED;
        mine = got == WAIT_OBJECT_0 || got == WAIT_ABANDONED; // abandoned: the process that had it died
    }
    ~PartsLock()
    {
        if (mine) ReleaseMutex(turn);
        if (turn) CloseHandle(turn);
    }
};

// The path in a line of parts.txt, and whether the file is finished
static char *parts_line(char *line, bool *whole)
{
    *whole = starts_with(line, PART_WHOLE_MARK);
    return line + (*whole ? sizeof PART_WHOLE_MARK - 1 : 0);
}

// False when the list couldn't be read or written: it's as it was then.
static bool parts_note(const Path &part, i32 state)
{
    char p8[MAX_PATH * 3];
    wide_to_utf8(part.s, p8, sizeof p8);
    Path list = path_join(g_app.paths.local_dir, L"parts.txt");
    PartsLock lock;
    DWORD err = 0;
    char *text = read_file(list.s, 0, &err);
    bool ok = false;
    size_t cap = (text ? strlen(text) : 0) + sizeof PART_WHOLE_MARK + strlen(p8) + 4;
    char *out = err ? 0 : (char *)malloc(cap);
    if (out) {
        size_t n = 0;
        for (char *line = text, *next; line && *line; line = next) {
            next = strchr(line, '\n');
            if (next) *next++ = 0;
            size_t len = strlen(line);
            if (len && line[len - 1] == '\r') line[--len] = 0;
            bool whole;
            if (!len || !_stricmp(parts_line(line, &whole), p8)) continue;
            memcpy(out + n, line, len);
            n += len;
            out[n++] = '\n';
        }
        if (state != PART_GONE)
            n += (size_t)snprintf(out + n, cap - n, "%s%s\n", state == PART_WHOLE ? PART_WHOLE_MARK : "", p8);
        out[n] = 0;
        Path tmp = path_join(g_app.paths.local_dir, L"parts.txt.tmp");
        if (!n) {
            ok = delete_file(list.s) || !path_exists(list.s);
        } else {
            bool to_drive = state != PART_GONE; // a file still listed that is gone does no harm
            ok = write_whole_file(tmp.s, out, to_drive) && replace_file(tmp.s, list.s, to_drive);
            if (!ok) DeleteFileW(tmp.s);
        }
    }
    free(out);
    free(text);
    if (!ok) log_line("save: couldn't note %s in parts.txt", log_tag(p8).s);
    return ok;
}

// Whether a clip can't be called `file`: one is there, or the original of an edited clip by that name is in Source
// beside it (render.cpp). Without its rendered copy, which can be deleted outside Rekodr, the new clip would be taken
// for that copy and be replaced by the next one.
static bool save_name_taken(const Path &file)
{
    const wchar_t *name = wcsrchr(file.s, L'\\');
    if (path_exists(file.s)) return true;
    if (!name) return false;
    Path orig = {};
    swprintf(orig.s, MAX_PATH, L"%.*s\\Source%s", (int)(name - file.s), file.s, name);
    return path_exists(orig.s);
}

// The first free name for a file `stem` in `dir`, <stem>.mp4 or <stem> (2).mp4 and so on, and the .part ffmpeg writes,
// renamed when complete, so the library never sees half a file
static void save_free_name(const Path &dir, const wchar_t *stem, Path *file, Path *part)
{
    for (i32 n = 1; n < 1000; n++) {
        if (n == 1) swprintf(file->s, MAX_PATH, L"%s\\%s.mp4", dir.s, stem);
        else swprintf(file->s, MAX_PATH, L"%s\\%s (%d).mp4", dir.s, stem, n);
        swprintf(part->s, MAX_PATH, L"%s.part", file->s);
        if (!save_name_taken(*file) && !path_exists(part->s)) return;
    }
}

static void (*g_save_naming)(const Path &part); // the tests' program that opens a finished file before it's named

// Listed while it's alive: the .part a job writes. A `whole` one stays listed.
struct PartNote {
    Path part;
    bool whole = false; // finished, and waiting for its name
    bool listed = false; // as that, in parts.txt
    PartNote(const Path &p) : part(p) { parts_note(part, PART_WRITING); }
    ~PartNote() { if (!whole) parts_note(part, PART_GONE); }
};

static u32 g_save_name_ms = 5000; // how long a finished file's name is tried for (a test sets less)

// Has Windows write all of the finished .part to its drive, so that a power cut can't leave the clip's name on a file
// without what is in it. False with the error left for GetLastError when the drive says it couldn't. One that can't do
// this at all (some network drives) counts as done, as does a file another program, such as a virus scanner, keeps open
// for longer than g_save_name_ms: a finished clip isn't given up for it. While the drive is waited for nobody can
// delete the file: main starting meanwhile takes one the recorder still has listed for a crash's (parts_sweep).
static bool save_to_drive(const Path &part, u32 id)
{
    if (g_write_fail && g_write_fail(part)) return SetLastError(ERROR_DISK_FULL), false;
    u64 t = GetTickCount64();
    HANDLE h;
    for (;; Sleep(50)) {
        h = CreateFileW(part.s, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);
        if (h != INVALID_HANDLE_VALUE) break;
        DWORD e = GetLastError();
        if (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION && e != ERROR_LOCK_VIOLATION) return false;
        if (GetTickCount64() - t < g_save_name_ms) continue;
        log_line("save %u: another program has the file open (%d): not made sure that the drive has it", id, (int)e);
        return true;
    }
    DWORD e = FlushFileBuffers(h) ? 0 : GetLastError();
    CloseHandle(h);
    if (e == ERROR_INVALID_FUNCTION || e == ERROR_NOT_SUPPORTED) e = 0;
    log_line("save %u: %s the drive in %.2f s", id, e ? "couldn't be written to" : "written to",
             (GetTickCount64() - t) / 1000.0);
    SetLastError(e);
    return !e;
}

// Gives a job's finished .part its name. Another program that has the file open, as a virus scanner does with a new
// one, stops that for a moment, so it's tried again for g_save_name_ms. With `keep`, a file that still can't get it
// is `whole` then: it stays, and gets it later when it's `listed`. False with the move's error left for GetLastError.
static bool save_give_name(PartNote *n, const Path &file, bool keep)
{
    if (g_save_naming) g_save_naming(n->part);
    for (u64 until = GetTickCount64() + g_save_name_ms;;) {
        if (MoveFileExW(n->part.s, file.s, 0)) {
            n->whole = false;
            return true;
        }
        DWORD e = GetLastError();
        // Rekodr's other process named it meanwhile (parts_name_waiting)
        if (n->listed && e == ERROR_FILE_NOT_FOUND && path_exists(file.s)) {
            n->whole = false;
            return true;
        }
        // Listed at once, so that a crash while it's tried again doesn't get it deleted as half-written
        n->whole = keep;
        if (keep && !n->listed) n->listed = parts_note(n->part, PART_WHOLE);
        bool held = e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION;
        if (!held || GetTickCount64() >= until) {
            // Never left listed as half-written: the next start would delete it
            if (keep && !n->listed && !parts_note(n->part, PART_GONE))
                log_line("save: %s is finished but still listed as half-written: rename it before the next start",
                         log_tag(n->part.s).s);
            SetLastError(e);
            return false;
        }
        Sleep(50);
    }
}

// What the player is told of a finished file that waits for its name
static void save_waits_text(const PartNote &n, DWORD err, char *out, i32 cap)
{
    snprintf(out, cap, n.listed ? "couldn't name the new file (%d); it's listed after the next save or start"
                                : "couldn't name the new file (%d); it's in its folder, ending in .mp4.part", (int)err);
}

// The finished files that couldn't get their names get them now, or a free one when theirs was taken since. One that
// still can't, or whose folder is away, stays listed. At the start, and before each job of the saves' worker.
static void parts_name_waiting()
{
    char *text;
    {
        PartsLock lock;
        text = read_file(path_join(g_app.paths.local_dir, L"parts.txt").s, 0);
    }
    for (char *line = text, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        size_t len = strlen(line);
        if (len && line[len - 1] == '\r') line[--len] = 0;
        bool whole;
        char *p8 = parts_line(line, &whole);
        if (!whole) continue;
        Path part = {}, other = {};
        utf8_to_wide(p8, part.s, MAX_PATH);
        Path file = part, dir = part;
        size_t n = wcslen(part.s);
        wchar_t *slash = wcsrchr(dir.s, L'\\');
        if (n < 9 || _wcsicmp(part.s + n - 9, L".mp4.part") || !slash) {
            parts_note(part, PART_GONE);
            continue;
        }
        file.s[n - 5] = 0;
        *slash = 0;
        if (!path_exists(part.s)) {
            if (path_exists(dir.s)) parts_note(part, PART_GONE); // deleted or named by hand
            continue;
        }
        if (save_name_taken(file)) {
            Path stem = {};
            swprintf(stem.s, MAX_PATH, L"%.*s", (i32)(n - 9 - (slash + 1 - dir.s)), part.s + (slash + 1 - dir.s));
            save_free_name(dir, stem.s, &file, &other);
        }
        if (!MoveFileExW(part.s, file.s, 0)) {
            log_line("save: %s is finished, but still can't get its name (%d)", log_tag(p8).s, (int)GetLastError());
            continue;
        }
        parts_note(part, PART_GONE);
        log_line("save: %s has its name now", log_tag(file.s).s);
    }
    free(text);
}

// At the start, before any save: the .part files a crash left are deleted, and the finished ones get their names.
static void parts_sweep()
{
    parts_name_waiting();
    PartsLock lock; // to the end: what the recorder finishes meanwhile is noted after it
    char *text = read_file(path_join(g_app.paths.local_dir, L"parts.txt").s, 0);
    for (char *line = text, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        size_t len = strlen(line);
        if (len && line[len - 1] == '\r') line[--len] = 0;
        bool whole;
        parts_line(line, &whole);
        if (whole) continue;
        Path p = {};
        utf8_to_wide(line, p.s, MAX_PATH);
        parts_note(p, PART_GONE);
        size_t wn = wcslen(p.s);
        if (wn < 5 || _wcsicmp(p.s + wn - 5, L".part") || !path_exists(p.s)) continue;
        bool gone = DeleteFileW(p.s);
        DWORD err = GetLastError();
        if (gone) log_line("save: deleted %s, left half-written when Rekodr stopped", log_tag(line).s);
        else log_line("save: couldn't delete %s, left half-written (%d)", log_tag(line).s, (int)err);
    }
    free(text);
}

static bool save_media_cancelled(void *ctx) { return save_cancelled(((SaveWork *)ctx)->req.id); }

static void save_media_progress(void *ctx, i64 out_us, f64 speed)
{
    SaveWork *w = (SaveWork *)ctx;
    if (speed > 0) snprintf(w->ff_speed, sizeof w->ff_speed, "%.3gx", speed);
    i64 total = w->job.total_us;
    if (total <= 0) return;
    i64 permille = out_us <= 0 ? 0 : out_us >= total ? 1000 : out_us * 1000 / total;
    if (permille == w->ff_last_permille) return;
    w->ff_last_permille = permille;
    save_post(SAVE_EV_PROGRESS, w->req.id, w->ff_span ? w->ff_from + permille * w->ff_span / 1000 : permille, 0);
}

// The video output `j` encodes on a GPU (NVENC, AMF or QSV), 0 for none
static const MediaOut *media_gpu_out(const MediaJob &j)
{
    for (i32 i = 0; i < j.out_count; i++) {
        const char *e = j.out[i].encoder;
        if (strstr(e, "_nvenc") || strstr(e, "_amf") || strstr(e, "_qsv")) return &j.out[i];
    }
    return 0;
}

// Polled while a save lane job encodes on the GPU: true holds it, while the share lane runs a job. Logs when a hold
// starts and how long it lasted.
static bool save_media_hold(void *ctx)
{
    SaveWork *w = (SaveWork *)ctx;
    static u64 held_at;
    bool hold = g_share_busy && !save_cancelled(w->req.id);
    if (hold && !g_save_held) {
        held_at = GetTickCount64();
        log_line("save %u: held for a Share, which has the GPU's encoder first", w->req.id);
    } else if (!hold && g_save_held) {
        log_line("save %u: carries on after %.1f s held for a Share", w->req.id, (GetTickCount64() - held_at) / 1000.0);
    }
    InterlockedExchange(&g_save_held, hold);
    return hold;
}

// How busy the GPU's video encoder is (gpu_encode_load), for the share lane picking an encoder: a save encoding on
// the GPU is held first (save_media_hold), up to a second, and its encoder, which runs on until its queue is full,
// is given up to SHARE_DRAIN_MS to stop, so its use isn't counted against the share.
static const u64 SHARE_DRAIN_MS = 3000;
static f64 share_lane_load()
{
    for (i32 i = 0; i < 20 && g_save_gpu && !g_save_held; i++) Sleep(50);
    f64 load = gpu_encode_load();
    for (u64 t0 = GetTickCount64(); g_save_held && load >= EXPORT_GPU_BUSY && GetTickCount64() - t0 < SHARE_DRAIN_MS;)
        load = gpu_encode_load();
    return load;
}

// What a job's media work did to the video, for Share's log line (SaveWork.method): "stream copy", or "re-encode"
// with the encoder and its preset.
static void save_method_note(SaveWork *w, const MediaJob &j)
{
    for (i32 i = 0; i < j.out_count; i++) {
        const MediaOut &o = j.out[i];
        if (!strstr(o.encoder, "264") && !strstr(o.encoder, "hevc") && !strstr(o.encoder, "av1")) continue;
        const char *p = strstr(o.opts, "preset=");
        char preset[24] = "";
        if (p) sscanf(p + 7, "%23s", preset);
        snprintf(w->method, sizeof w->method, "re-encode %s%s%s", o.encoder, preset[0] ? " " : "", preset);
        return;
    }
    if (!w->method[0]) str_set(w->method, "stream copy");
}

// Runs w->job, reporting progress: Keep, Share, a link's copy and a render of a file in an export worker
// (export.cpp), which gives way to recording; a save or a copy of the buffer in this process. 0, -2 if cancelled,
// else -1 with `error`. A save lane job encoding on the GPU is held while the share lane runs one (save_media_hold).
static i32 save_media(SaveWork *w, char *error, i32 error_cap)
{
    MediaJob &j = w->job;
    j.ctx = w;
    j.cancelled = save_media_cancelled;
    j.progress = save_media_progress;
    bool share_lane = w == &g_share_work;
    bool gpu = !share_lane && media_gpu_out(j);
    j.hold = gpu ? save_media_hold : 0;
    if (gpu) InterlockedExchange(&g_save_gpu, 1);
    // A render may be made whenever an edit settles, so it gives way to everything else on the PC
    j.below_normal = w->req.kind == SAVE_RENDER;
    str_set(w->ff_speed, "?");
    w->ff_last_permille = -1;
    save_method_note(w, j);
    SaveKind kind = w->req.kind;
    bool exported = w->req.edit.src.s[0] &&
                    (kind == SAVE_KEEP || kind == SAVE_SHARE || kind == SAVE_LINK || kind == SAVE_RENDER);
    // The export turn keeps the save lane's exports one at a time; the share lane is one at a time already and
    // doesn't wait behind a save
    i32 code = exported ? export_media(&j, share_lane ? 0 : EXPORT_QUEUE) : media_run(&j);
    if (gpu) {
        InterlockedExchange(&g_save_gpu, 0);
        InterlockedExchange(&g_save_held, 0);
    }
    w->ff_first_ms = j.first_ms;
    w->ff_ms = j.ran_ms;
    error[0] = 0;
    if (code == -1) snprintf(error, error_cap, "%s", j.error);
    return code;
}

// Encoder settings for H.264 on `vendor`: a target bitrate for Share, else a constant quality for Keep (below).
static void edit_encoder(MediaOut *o, u8 vendor, i32 kbps, bool fast = false);

// Deletes the work folders (save-<number>, and edit-<number> of an edit's render) left by saves cut short by a crash
// or a restart. Only while no save is queued or running, as the folder could be its own; false when one is, to be
// tried again later.
static bool save_sweep_work()
{
    bool busy = false;
    for (SaveQueue *q : g_save_lanes) {
        AcquireSRWLockShared(&q->lock);
        busy |= q->count || q->running;
        ReleaseSRWLockShared(&q->lock);
    }
    if (busy) return false;
    const Path &local = g_app.paths.local_dir;
    static const wchar_t *const kinds[] = {L"save-*", L"edit-*"};
    for (const wchar_t *kind : kinds) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(path_join(local, kind).s, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            const wchar_t *n = fd.cFileName + 5;
            bool digits = *n != 0;
            for (const wchar_t *c = n; *c; c++) digits &= *c >= L'0' && *c <= L'9';
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !digits) continue;
            Path dir = path_join(local, fd.cFileName);
            WIN32_FIND_DATAW in;
            HANDLE hi = FindFirstFileW(path_join(dir, L"*").s, &in);
            if (hi != INVALID_HANDLE_VALUE) {
                do {
                    if (!(in.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(path_join(dir, in.cFileName).s);
                } while (FindNextFileW(hi, &in));
                FindClose(hi);
            }
            if (RemoveDirectoryW(dir.s))
                log_line("save: deleted the work folder %ls, left by a save cut short", fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return true;
}

static void remove_work_files(const Path &dir, i32 streams)
{
    DeleteFileW(path_join(dir, L"video.txt").s);
    DeleteFileW(path_join(dir, L"chapters.txt").s);
    DeleteFileW(path_join(dir, L"markers.xmp").s);
    for (i32 i = 0; i < streams; i++) DeleteFileW(work_file(dir, L"audio%d.txt", i).s);
    DeleteFileW(path_join(dir, L"cam.mkv").s);
    for (i32 i = 0; i < CAM_SAVE_GROUPS; i++) DeleteFileW(work_file(dir, L"cam%d.txt", i).s);
    DeleteFileW(path_join(dir, L"smart.txt").s);
    DeleteFileW(path_join(dir, L"join.mkv").s);
    for (i32 i = 0; i < JOIN_GROUPS; i++) DeleteFileW(work_file(dir, L"join%d.txt", i).s);
    for (i32 i = 0; i < 2; i++) {
        DeleteFileW(work_file(dir, L"end%d.txt", i).s);
        DeleteFileW(work_file(dir, L"end%d.mkv", i).s);
    }
    RemoveDirectoryW(dir.s);
}

// A smart cut (an exact clip or copy): the segments between the first and the last are copied as recorded, and only
// those two are encoded, from the frame at from_us and up to the one at to_us, by the recorder's own encoder with its
// own settings (SaveSettings.rec_encoder), so the copied middle and the encoded ends play as one stream. An end whose
// stream header (codec, size, parameter sets) comes out different from its recorded segment's can't be joined to the
// middle, and the clip is encoded whole instead.

// A video file's stream header: its codec, size and the codec's private data (H.264's SPS and PPS), the profile and
// colour it says, and with `count` its video packets. False when it can't be read or has no private data.
struct StreamHead {
    i32 codec, w, h, extra_len, frames;
    i32 profile, range, space, primaries, trc;
    u8  extra[2048];
};

static bool stream_head(const Path &file, StreamHead *h, bool count = false)
{
    char path[MAX_PATH * 3];
    wide_to_utf8(file.s, path, sizeof path);
    AVFormatContext *f = 0;
    if (avformat_open_input(&f, path, 0, 0) < 0) return false;
    i32 v = av_find_best_stream(f, AVMEDIA_TYPE_VIDEO, -1, -1, 0, 0);
    bool ok = v >= 0;
    if (ok) {
        const AVCodecParameters *c = f->streams[v]->codecpar;
        h->codec = c->codec_id;
        h->w = c->width;
        h->h = c->height;
        h->extra_len = c->extradata_size;
        h->profile = c->profile;
        h->range = c->color_range;
        h->space = c->color_space;
        h->primaries = c->color_primaries;
        h->trc = c->color_trc;
        ok = c->extradata && c->extradata_size > 0 && c->extradata_size <= (i32)sizeof h->extra;
        if (ok) memcpy(h->extra, c->extradata, c->extradata_size);
    }
    h->frames = 0;
    AVPacket *pkt = ok && count ? av_packet_alloc() : 0;
    while (pkt && av_read_frame(f, pkt) >= 0) {
        if (pkt->stream_index == v) h->frames++;
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&f);
    return ok;
}

static bool stream_heads_same(const StreamHead &a, const StreamHead &b)
{
    return a.codec == b.codec && a.w == b.w && a.h == b.h && a.extra_len == b.extra_len &&
           !memcmp(a.extra, b.extra, a.extra_len);
}

// The recorder's options for a smart cut's end, `opts`, with what its stream header says that the frames and the
// encoder's defaults don't: the profile (NVENC picks High for the screen's textures, Main for frames from memory) and
// the colours, unless the options name them already.
static void smart_end_opts(char *opts, i32 cap, const StreamHead &a)
{
    char name[32] = {};
    const char *p = avcodec_profile_name((AVCodecID)a.codec, a.profile);
    for (i32 k = 0; p && p[k] && k < (i32)sizeof name - 1; k++) name[k] = (char)tolower((u8)p[k]);
    size_t l = strlen(opts);
    if (name[0] && !strchr(name, ' ') && !strstr(opts, "profile="))
        snprintf(opts + l, cap - l, "%sprofile=%s", l ? " " : "", name);
    const char *keys[4] = {"color_range", "colorspace", "color_primaries", "color_trc"};
    i32 values[4] = {a.range, a.space, a.primaries, a.trc};
    i32 unknown[4] = {AVCOL_RANGE_UNSPECIFIED, AVCOL_SPC_UNSPECIFIED, AVCOL_PRI_UNSPECIFIED, AVCOL_TRC_UNSPECIFIED};
    for (i32 k = 0; k < 4; k++) {
        l = strlen(opts);
        if (values[k] != unknown[k] && !strstr(opts, keys[k]))
            snprintf(opts + l, cap - l, "%s%s=%d", l ? " " : "", keys[k], values[k]);
    }
}

// End `n` (0 the first, 1 the last) of a smart cut: buffer segment `i` from `from_s` to `to_s` seconds into it (to_s <
// 0: to its end), encoded by the recorder's encoder into <work>\end<n>.mkv. 0 = made, with the segment's stream
// header; -2 = cancelled; else -1, logged.
static i32 smart_end(SaveWork *w, i32 n, i32 i, f64 from_s, f64 to_s, const Path &work)
{
    const BufferIdx &b = w->buf;
    const VideoSeg &s = b.segs[i];
    i32 fps = b.runs[s.run].fps > 0 ? b.runs[s.run].fps : w->cfg.rec_fps;
    if (fps <= 0) {
        log_line("save %u: smart cut: the footage's frame rate isn't known", w->req.id);
        return -1;
    }
    wchar_t run[64], name[32];
    utf8_to_wide(b.runs[s.run].name, run, COUNT(run));
    utf8_to_wide(s.name, name, COUNT(name));
    Path seg = path_join(path_join(path_join(w->cfg.buffer_dir, L"video"), run), name);
    static StreamHead as[SAVE_LANES], es[SAVE_LANES];
    StreamHead &a = as[save_lane(w)], &e = es[save_lane(w)];
    if (!stream_head(seg, &a)) {
        log_line("save %u: smart cut: the footage's stream header can't be read", w->req.id);
        return -1;
    }
    Path list = work_file(work, L"end%d.txt", n), out = work_file(work, L"end%d.mkv", n);
    FILE *f = _wfopen(list.s, L"wb");
    if (!f) return -1;
    concat_line(f, seg.s);
    fprintf(f, "inpoint %.6f\noutpoint %.6f\n", s.inpoint, s.outpoint);
    fclose(f);
    char graph[256];
    i32 len = snprintf(graph, sizeof graph, "[0:v]trim=start=%.6f", from_s > 0 ? from_s : 0.0);
    if (to_s >= 0) len += snprintf(graph + len, sizeof graph - len, ":end=%.6f", to_s);
    // In the time base and at the frame rate the recorder's encoder has (1/fps, fps), which its stream header carries;
    // settb only restamps the frames, where an fps filter can drop the last one.
    snprintf(graph + len, sizeof graph - len, ",setpts=PTS-STARTPTS,settb=1/%d,format=%s[v]", fps,
             w->cfg.rec_vendor == VENDOR_QSV ? "nv12" : "yuv420p");
    MediaJob &j = w->job;
    media_job_reset(&j);
    media_add_input(&j, list, true);
    j.graph = graph;
    MediaOut *o = media_add_output(&j, "v", false);
    str_set(o->encoder, w->cfg.rec_encoder);
    str_set(o->opts, w->cfg.rec_opts);
    smart_end_opts(o->opts, sizeof o->opts, a);
    o->fps = fps;
    o->is_default = true;
    j.out_path = out;
    str_set(j.out_format, "matroska");
    f64 seg_s = (f64)(s.end_us - s.start_us) / 1e6;
    j.total_us = (i64)(((to_s >= 0 ? to_s : seg_s) - (from_s > 0 ? from_s : 0.0)) * 1e6);
    char err[512];
    i32 code = save_media(w, err, sizeof err);
    DeleteFileW(list.s);
    if (code == -2) return -2;
    if (code) {
        log_line("save %u: smart cut: the %s end failed (%s)", w->req.id, n ? "last" : "first", err);
        return -1;
    }
    if (!stream_head(out, &e, true) || !stream_heads_same(a, e)) {
        log_line("save %u: smart cut: the %s end's stream header isn't the recording's (%d and %d bytes)", w->req.id,
                 n ? "last" : "first", a.extra_len, e.extra_len);
        return -1;
    }
    w->smart_frames[n] = e.frames;
    return 0;
}

// A smart cut of the save's segments [first, end), `head` us cut off the first and `tail` us off the last: the ends
// encoded (smart_end) and <work>\smart.txt listing them with the segments between as recorded (an end cut nowhere is
// listed as recorded too). 0 = done, -2 = cancelled, -1 = it can't be (logged), so the clip is encoded whole.
static i32 smart_cut(SaveWork *w, i32 first, i32 end, i64 head, i64 tail, const Path &work)
{
    const BufferIdx &b = w->buf;
    if (!w->cfg.rec_encoder[0]) {
        log_line("save %u: smart cut: the recorder's encoder isn't known (not recording)", w->req.id);
        return -1;
    }
    if (end - first < 2) return -1; // one segment: it's all an end
    // The ends' progress is the first tenth of what's left of the save's
    i32 base = w->ff_span ? w->ff_from : 0, room = w->ff_span ? w->ff_span : 1000;
    i32 code = 0;
    if (head) {
        w->ff_from = base;
        w->ff_span = room / 20;
        code = smart_end(w, 0, first, (f64)(head - 2000) / 1e6, -1, work);
    }
    if (!code && tail) {
        const VideoSeg &s = b.segs[end - 1];
        w->ff_from = base + room / 20;
        w->ff_span = room / 20;
        code = smart_end(w, 1, end - 1, 0, (f64)(s.end_us - s.start_us - tail - 2000) / 1e6, work);
    }
    w->ff_from = base + room / 10;
    w->ff_span = room - room / 10;
    if (code) return code;
    FILE *f = _wfopen(path_join(work, L"smart.txt").s, L"wb");
    if (!f) return -1;
    Path video_dir = path_join(w->cfg.buffer_dir, L"video");
    for (i32 i = first; i < end; i++) {
        if ((i == first && head) || (i == end - 1 && tail)) {
            concat_line(f, work_file(work, L"end%d.mkv", i == first ? 0 : 1).s);
            continue;
        }
        const VideoSeg &s = b.segs[i];
        wchar_t run[64], name[32];
        utf8_to_wide(b.runs[s.run].name, run, COUNT(run));
        utf8_to_wide(s.name, name, COUNT(name));
        concat_line(f, path_join(path_join(video_dir, run), name).s);
        fprintf(f, "inpoint %.6f\noutpoint %.6f\n", s.inpoint, s.outpoint);
    }
    fclose(f);
    w->smart_ends = (head ? 1 : 0) + (tail ? 1 : 0);
    log_line("save %u: smart cut: %d of %d segments copied as recorded, the ends %d and %d frames", w->req.id,
             end - first - w->smart_ends, end - first, w->smart_frames[0], w->smart_frames[1]);
    return 0;
}

// Runs one job. Returns the event to finish with; `out` gets the path saved or the error.
static i64 edit_run(SaveWork *w, char *out, i32 out_cap); // Keep, Share and Link, below

static BufferIdx g_save_cam; // the worker's index of the webcam's footage

// The webcam over the clip's pieces as one H.264 file, <work>\cam.mkv, the clip's whole length: each stretch of
// footage at its place in the clip, black where the camera has none, all at the size of the first stretch's run.
// Reads g_save_cam. 1 = made; 0 = the clip has no webcam footage or the pass failed (the clip goes without it);
// -2 = cancelled.
static i32 save_cam(SaveWork *w, const Path &work, i64 total_us)
{
    const BufferIdx &c = g_save_cam;
    struct Group { i64 out_us, len_us; i32 run; } groups[CAM_SAVE_GROUPS];
    i32 n = 0;
    FILE *f = 0;
    bool full = false;
    Path cam_dir = path_join(w->cfg.buffer_dir, L"cam");
    for (i32 k = 0; k < w->piece_count && !full; k++) {
        const Piece &p = w->pieces[k];
        for (i32 i = 0; i < c.seg_count && !full; i++) {
            const VideoSeg &s = c.segs[i];
            i64 from = s.start_us > p.start_us ? s.start_us : p.start_us;
            i64 to = s.end_us < p.end_us ? s.end_us : p.end_us;
            if (to - from < 20000) continue;
            i64 at = p.offset_us + from - p.start_us; // in the clip
            Group *g = n ? &groups[n - 1] : 0;
            // A stretch carries on while the run does and lands where the last one ended
            if (!g || g->run != s.run || llabs(g->out_us + g->len_us - at) > 50000) {
                if (f) fclose(f);
                f = n < CAM_SAVE_GROUPS ? _wfopen(work_file(work, L"cam%d.txt", n).s, L"wb") : 0;
                if (!f) { full = true; break; }
                g = &groups[n++];
                *g = {at, 0, s.run};
            }
            wchar_t run[64], name[32];
            utf8_to_wide(c.runs[s.run].name, run, COUNT(run));
            utf8_to_wide(s.name, name, COUNT(name));
            concat_line(f, path_join(path_join(cam_dir, run), name).s);
            fprintf(f, "inpoint %.6f\noutpoint %.6f\n", s.inpoint + (f64)(from - s.start_us) / 1e6,
                    s.inpoint + (f64)(to - s.start_us) / 1e6);
            g->len_us = at + to - from - g->out_us;
        }
    }
    if (f) fclose(f);
    if (!n) return 0;

    // The size the camera's ffmpeg wrote down for the first run; a later run of another size is fitted inside it.
    i32 cw = 1280, ch = 720;
    {
        wchar_t run[64];
        utf8_to_wide(c.runs[groups[0].run].name, run, COUNT(run));
        char text[32];
        i32 x = 0, y = 0;
        if (read_small(path_join(path_join(cam_dir, run), L"size.txt"), text, sizeof text) &&
            sscanf(text, "%d %d", &x, &y) == 2 && x >= 16 && y >= 16 && x <= 4096 && y <= 4096) {
            cw = x & ~1;
            ch = y & ~1;
        }
    }
    const char *pf = w->cfg.vendor == VENDOR_QSV ? "nv12" : "yuv420p";
    w->graph_len = 0;
    w->graph_full = false;
    i32 parts = 0;
    i64 t = 0;
    for (i32 i = 0; i <= n; i++) {
        i64 next = i < n ? groups[i].out_us : total_us;
        if (next - t > 40000)
            graph_add(w, "color=c=black:s=%dx%d:r=30:d=%.6f,setsar=1,format=%s[p%d];\n", cw, ch, (f64)(next - t) / 1e6, pf,
                      parts++);
        if (i == n) break;
        // Each stretch at 30 fps, held on its last frame to exactly its length. Its list starts mid-segment, so the
        // demuxer gives the frames from the keyframe before: they come before 0 and go, else the camera lands late
        graph_add(w,
                  "[%d:v]trim=start=0,setpts=PTS-STARTPTS,"
                  "scale=%d:%d:force_original_aspect_ratio=decrease,pad=%d:%d:-1:-1,setsar=1,fps=30,format=%s,"
                  "tpad=stop_mode=clone:stop_duration=1,trim=duration=%.6f,setpts=PTS-STARTPTS[p%d];\n",
                  i, cw, ch, cw, ch, pf, (f64)groups[i].len_us / 1e6, parts++);
        t = groups[i].out_us + groups[i].len_us;
    }
    for (i32 i = 0; i < parts; i++) graph_add(w, "[p%d]", i);
    graph_add(w, "concat=n=%d:v=1:a=0[cam]\n", parts);
    if (w->graph_full) return 0;

    MediaJob &j = w->job;
    media_job_reset(&j);
    for (i32 i = 0; i < n; i++) // keeping its times, a list's inpoint is 0
        media_add_input(&j, work_file(work, L"cam%d.txt", i), true)->keep_ts = true;
    j.graph = w->graph;
    MediaOut *o = media_add_output(&j, "cam", false);
    edit_encoder(o, w->cfg.vendor, 0);
    j.out_path = path_join(work, L"cam.mkv");
    str_set(j.out_format, "matroska");
    j.total_us = total_us;
    w->ff_from = 0;
    w->ff_span = 300;
    char err[512];
    i32 code = save_media(w, err, sizeof err);
    w->ff_from = 300;
    w->ff_span = 700;
    if (code == -2) return -2;
    if (code) {
        log_line("save %u: the webcam is left out: %s", w->req.id, err[0] ? err : "ffmpeg failed");
        w->ff_span = 0;
        return 0;
    }
    log_line("save %u: webcam %dx%d in %d stretches, %.1f s", w->req.id, cw, ch, n, (f64)w->ff_ms / 1000);
    return 1;
}

// The frame rate every frame of segments [first, end) is on: their runs' one rate, as each run's anchor says it was
// recorded. 0 when a run doesn't say or two differ, and the footage then keeps the times it has.
static i32 save_fps(const SaveWork *w, i32 first, i32 end)
{
    i32 fps = 0;
    for (i32 i = first; i < end; i++) {
        i32 f = w->buf.runs[w->buf.segs[i].run].fps;
        if (f <= 0 || (fps && f != fps)) return 0;
        fps = f;
    }
    return fps;
}

// Footage whose stream header changes inside the save (the codec, the size, or the parameter sets) can't be joined
// as recorded: FFmpeg's concat reads every segment as the first one's stream. Such a save's video is first made one
// H.264 stream, <work>\join.mkv: each stretch of one header fitted into the largest size (black bars where its shape
// differs), at the highest frame rate, cut to the clip (`head` and `tail` us off its ends) so the save copies it, and
// video.txt then lists it alone. 0 = one header, nothing to do; 1 = made; -2 = cancelled; -1 = it failed (`out`).
static i32 save_join(SaveWork *w, i32 first, i32 end, i64 head, i64 tail, i64 segs_total, const Path &work,
                     char *out, i32 out_cap)
{
    const BufferIdx &b = w->buf;
    Path video_dir = path_join(w->cfg.buffer_dir, L"video");
    auto seg_file = [&](i32 i) {
        wchar_t run[64], name[32];
        utf8_to_wide(b.runs[b.segs[i].run].name, run, COUNT(run));
        utf8_to_wide(b.segs[i].name, name, COUNT(name));
        return path_join(path_join(video_dir, run), name);
    };
    // A group starts where a run starts with a header unlike the group's before it
    struct Group { i32 from, to, w, h, fps; } groups[JOIN_GROUPS];
    static StreamHead lane_heads[SAVE_LANES][2];
    StreamHead (&heads)[2] = lane_heads[save_lane(w)];
    i32 n = 0;
    for (i32 i = first; i < end; i++) {
        if (i > first && b.segs[i].run == b.segs[i - 1].run) {
            groups[n - 1].to = i + 1;
            continue;
        }
        StreamHead &h = heads[n ? 1 : 0];
        if (!stream_head(seg_file(i), &h)) {
            if (!n) return 0; // unreadable: left to the save as it is
            groups[n - 1].to = i + 1;
            continue;
        }
        i32 fps = b.runs[b.segs[i].run].fps > 0 ? b.runs[b.segs[i].run].fps : w->cfg.rec_fps;
        if (n && stream_heads_same(heads[0], h)) {
            groups[n - 1].to = i + 1;
            if (fps > groups[n - 1].fps) groups[n - 1].fps = fps;
            continue;
        }
        if (n == JOIN_GROUPS) {
            snprintf(out, out_cap, "the footage changes size or format more than %d times in this stretch",
                     JOIN_GROUPS);
            return -1;
        }
        if (n) heads[0] = h;
        groups[n++] = {i, i + 1, h.w, h.h, fps};
    }
    if (n < 2) return 0;

    i32 jw = 0, jh = 0, jfps = 0;
    for (i32 k = 0; k < n; k++) {
        if ((i64)groups[k].w * groups[k].h > (i64)jw * jh) jw = groups[k].w, jh = groups[k].h;
        if (groups[k].fps > jfps) jfps = groups[k].fps;
    }
    jw &= ~1;
    jh &= ~1;
    if (jw < 16 || jh < 16 || jfps <= 0) {
        snprintf(out, out_cap, "the footage's size or frame rate isn't known");
        return -1;
    }
    for (i32 k = 0; k < n; k++) {
        FILE *f = _wfopen(work_file(work, L"join%d.txt", k).s, L"wb");
        if (!f) {
            snprintf(out, out_cap, "couldn't write the save's work files");
            return -1;
        }
        for (i32 i = groups[k].from; i < groups[k].to; i++) {
            concat_line(f, seg_file(i).s);
            fprintf(f, "inpoint %.6f\noutpoint %.6f\n", b.segs[i].inpoint, b.segs[i].outpoint);
        }
        fclose(f);
    }
    const char *pf = w->cfg.vendor == VENDOR_QSV ? "nv12" : "yuv420p";
    w->graph_len = 0;
    w->graph_full = false;
    for (i32 k = 0; k < n; k++) {
        graph_add(w, "[%d:v]setpts=PTS-STARTPTS,scale=%d:%d:force_original_aspect_ratio=decrease,pad=%d:%d:-1:-1,"
                  "setsar=1", k, jw, jh, jw, jh);
        if (groups[k].fps != jfps) graph_add(w, ",fps=%d", jfps);
        graph_add(w, ",format=%s[p%d];\n", pf, k);
    }
    for (i32 k = 0; k < n; k++) graph_add(w, "[p%d]", k);
    // Matroska keeps times to the millisecond, so the trim reaches 2 ms early to keep the frame it lands on
    graph_add(w, "concat=n=%d:v=1:a=0,settb=1/%d,trim=start=%.6f", n, jfps, (f64)(head ? head - 2000 : 0) / 1e6);
    if (tail) graph_add(w, ":end=%.6f", (f64)(segs_total - tail - 2000) / 1e6);
    graph_add(w, ",setpts=PTS-STARTPTS[v]\n");
    if (w->graph_full) {
        snprintf(out, out_cap, "the video graph is too big");
        return -1;
    }
    MediaJob &j = w->job;
    media_job_reset(&j);
    for (i32 k = 0; k < n; k++) media_add_input(&j, work_file(work, L"join%d.txt", k), true);
    j.graph = w->graph;
    MediaOut *o = media_add_output(&j, "v", false);
    edit_encoder(o, w->cfg.vendor, 0);
    // No B-frames: Matroska keeps no decode times, so the copy into the clip would move the frames after the first ones
    size_t had = strlen(o->opts);
    snprintf(o->opts + had, sizeof o->opts - had, " bf=0");
    o->fps = jfps;
    o->is_default = true;
    Path made = path_join(work, L"join.mkv");
    j.out_path = made;
    str_set(j.out_format, "matroska");
    j.total_us = segs_total - head - tail;
    // The join is the first half of the save's progress
    i32 base = w->ff_span ? w->ff_from : 0, room = w->ff_span ? w->ff_span : 1000;
    w->ff_from = base;
    w->ff_span = room / 2;
    char err[512];
    i32 code = save_media(w, err, sizeof err);
    w->ff_from = base + room / 2;
    w->ff_span = room - room / 2;
    for (i32 k = 0; k < n; k++) DeleteFileW(work_file(work, L"join%d.txt", k).s);
    if (code == -2) return -2;
    if (code) {
        snprintf(out, out_cap, "%s", err[0] ? err : "ffmpeg failed");
        return -1;
    }
    FILE *f = _wfopen(path_join(work, L"video.txt").s, L"wb");
    if (!f) {
        snprintf(out, out_cap, "couldn't write the save's work files");
        return -1;
    }
    concat_line(f, made.s);
    fclose(f);
    log_line("save %u: the footage changes size or format %d times; made one %dx%d %d fps stream first, %.1f s",
             w->req.id, n - 1, jw, jh, jfps, (f64)w->ff_ms / 1000);
    return 1;
}

// A Share's or a link's copy made from the buffer's footage itself (save_range_copy): its encoder, bitrates and
// picture size, from copy_plan.
struct CopyPlan {
    u8  vendor;
    i32 video_kbps, audio_kbps; // 0 video: made at a constant quality, with 192 kbit/s of sound
    i32 fit_w, fit_h;           // the picture made smaller, 0 = as recorded
    i32 w, h;                   // the footage's size
    f64 fps;                    // the footage's frame rate, 0 = not known
    i64 ceiling, limit;         // what a made copy must come in under (ShareRate.ceiling) and its most, 0 = any
    f64 audio_bytes;
    bool h264;                  // the footage is H.264
};
static bool copy_plan(SaveWork *w, const Path &seg, f64 seconds, f64 src_kbps, CopyPlan *p, char *out, i32 out_cap);
static void copy_graph(SaveWork *w, const CopyPlan &p, f64 from, f64 to, bool video);
static i32 share_try_again(i32 *video_kbps, i64 size, i64 ceiling, i64 limit, f64 audio_bytes, u8 vendor, i32 attempt,
                           const char *what, u32 id, char *out, i32 out_cap);

// An EBML number at d[*at], of `len` bytes: an element's ID with its length marker, or its size (-1 when the file says
// it isn't known). False at the end of the data.
static bool ebml_num(const u8 *d, i64 len, i64 *at, bool id, i64 *out)
{
    if (*at >= len || !d[*at]) return false;
    i32 n = 1;
    while (!(d[*at] & (0x80 >> (n - 1)))) n++;
    if (*at + n > len) return false;
    u64 v = 0;
    for (i32 i = 0; i < n; i++) v = v << 8 | d[*at + i];
    *at += n;
    u64 mask = (1ull << (7 * n)) - 1;
    *out = id ? (i64)v : (v & mask) == mask ? -1 : (i64)(v & mask);
    return true;
}

// Where the sound on disk in a stream's file ends, from the stream's start; -1 when none is there yet. Only whole
// clusters count: the last one is still with the writer.
static i64 mka_sound_end_us(const u8 *d, i64 len)
{
    i64 at = 0, id, size, cluster_ms = 0, end = -1;
    while (ebml_num(d, len, &at, true, &id) && ebml_num(d, len, &at, false, &size)) {
        bool cluster = id == 0x1F43B675;
        if (cluster && (size < 0 || size > len - at)) break;
        if (id == 0x18538067 || cluster || id == 0xA0) continue; // the segment, a cluster, a block group: gone into
        if (size < 0 || size > len - at) break;
        if (id == 0xE7) { // the cluster's time
            cluster_ms = 0;
            for (i64 i = 0; i < size; i++) cluster_ms = cluster_ms << 8 | d[at + i];
        } else if ((id == 0xA3 || id == 0xA1) && size >= 4) { // a block: its track, then its time in the cluster
            i64 block_end = (cluster_ms + (i16)(d[at + 1] << 8 | d[at + 2])) * 1000 + OPUS_PACKET_US;
            if (block_end > end) end = block_end;
        }
        at += size;
    }
    return end;
}

// Sound reaches the disk about a second at a time, so a stream being written is this far behind at most; one further
// behind has stopped.
static const i64 SOUND_BEHIND_US = 1500000;
static const u32 SOUND_WAIT_MS = 1200; // the longest a save waits for it

// How many of the buffer's streams are being written and haven't reached `to` on disk yet.
static i32 sound_behind(const Path &buffer_dir, const BufferIdx &b, i64 to)
{
    if (now_us() - to > SOUND_BEHIND_US) return 0;
    Path audio_dir = path_join(buffer_dir, L"audio");
    i32 n = 0;
    for (i32 s = 0; s < b.stream_count; s++) {
        const AudioStreamInfo &st = b.streams[s];
        if (!st.seg_count || st.start_us >= to) continue;
        const AudioSeg &last = b.audio_segs[st.first_seg + st.seg_count - 1];
        if (!last.open) continue;
        wchar_t name[COUNT(last.name)];
        utf8_to_wide(last.name, name, COUNT(name));
        i64 len = 0;
        char *d = read_file(path_join(sub_dir(audio_dir, st.dir), name).s, &len);
        i64 end = d ? mka_sound_end_us((const u8 *)d, len) : -1;
        free(d);
        i64 reached = end < 0 ? last.start_us : st.start_us + end;
        if (reached < to && now_us() - reached < SOUND_BEHIND_US) n++;
    }
    return n;
}

static i64 save_run(SaveWork *w, char *out, i32 out_cap)
{
    const SaveRequest &req = w->req;
    out[0] = 0;
    w->ff_span = 0;
    w->smart_ends = 0;
    w->smart_frames[0] = w->smart_frames[1] = 0;
    // A Share or a link with no source file is a copy of the buffer (save_range_copy); with one, an edit of it
    bool copy = (req.kind == SAVE_SHARE || req.kind == SAVE_LINK) && !req.edit.src.s[0];
    if (!copy && (req.kind == SAVE_KEEP || req.kind == SAVE_SHARE || req.kind == SAVE_LINK || req.kind == SAVE_RENDER))
        return edit_run(w, out, out_cap);

    // The segment covering `to` is still being written: wait for it to finish (a couple of seconds, as a rule), so the
    // clip ends at the moment the save was asked for. "Being written" is the recorder saying it's capturing, or a
    // list.csv written moments ago (a recorder outside this process). A still monitor gives the capture nothing to
    // write until it changes, so the recorder is asked to write up to `to` now (recorder_flush): the repeats of up to
    // a minute, then the segment holding `to`, which ends at the next segment start. An encoder that holds frames back
    // (the CPU's) takes a few seconds more, so the wait is 12.5 s at most.
    u64 t_start = GetTickCount64(); // each stage is timed, logged when the save ends
    u64 deadline = t_start + 12500;
    for (bool wait = true, asked = false; wait;) {
        i64 end = 0, written = 0;
        bool known = buffer_video_newest_end(w->cfg.buffer_dir, &end, &written);
        bool live = req.recording || (known && now_us() - written < SEGMENT_US + 3000000);
        if (!live || end >= req.to_us - 100000 || GetTickCount64() > deadline) break;
        if (!asked) recorder_flush(req.to_us);
        asked = true;
        if (save_cancelled(req.id)) return SAVE_EV_CANCELLED;
        Sleep(150);
    }

    // The webcam's newest segment, when it's still recording, gets a moment more to cover `to` too. (A copy has no
    // webcam.)
    for (bool wait = !copy; wait;) {
        buffer_read_cam(w->cfg.buffer_dir, &g_save_cam);
        const BufferIdx &c = g_save_cam;
        i64 end = c.seg_count ? c.segs[c.seg_count - 1].end_us : 0;
        if (!end || end >= req.to_us - 100000 || now_us() - end > SEGMENT_US + 3000000 ||
            GetTickCount64() > t_start + SEGMENT_US / 1000 + 5000)
            break;
        if (save_cancelled(req.id)) return SAVE_EV_CANCELLED;
        Sleep(150);
    }

    u64 t_waited = GetTickCount64();
    if (!buffer_read_cached(w->cfg.buffer_dir, &w->buf)) {
        snprintf(out, out_cap, "out of memory reading the buffer");
        return SAVE_EV_FAILED;
    }
    // The sound up to `to` gets a moment to reach the disk, all the streams together
    u64 t_sound = GetTickCount64();
    i32 behind = sound_behind(w->cfg.buffer_dir, w->buf, req.to_us), left = behind;
    while (left && GetTickCount64() - t_sound < SOUND_WAIT_MS) {
        if (save_cancelled(req.id)) return SAVE_EV_CANCELLED;
        Sleep(50);
        if (!buffer_read_cached(w->cfg.buffer_dir, &w->buf)) {
            snprintf(out, out_cap, "out of memory reading the buffer");
            return SAVE_EV_FAILED;
        }
        left = sound_behind(w->cfg.buffer_dir, w->buf, req.to_us);
    }
    if (behind)
        log_line("save %u: waited %.2f s for the sound of %d streams, %d of them still short", req.id,
                 (GetTickCount64() - t_sound) / 1000.0, behind, left);
    u64 t_read = GetTickCount64();
    BufferIdx &b = w->buf;
    i32 first, end = segs_pick(b, req.from_us, req.to_us, &first);
    end = tidy_segs(w, first, end);
    if (end == first) {
        snprintf(out, out_cap, "nothing recorded in that time; is recording paused?");
        return SAVE_EV_FAILED;
    }
    make_pieces(w, first, end);
    i64 total_us = 0;
    for (i32 k = 0; k < w->piece_count; k++) total_us += w->pieces[k].end_us - w->pieces[k].start_us;
    // An exact clip: the segments' footage before from_us (`head`) and after to_us (`tail`) is cut off, from the
    // pieces here and from the video by the graph's trim, which needs it encoded.
    i64 head = 0, tail = 0, segs_total = total_us;
    if (req.exact) {
        head = req.from_us - w->pieces[0].start_us;
        tail = w->pieces[w->piece_count - 1].end_us - req.to_us;
        head = head > 1000 ? head : 0;
        tail = tail > 1000 ? tail : 0;
        w->pieces[0].start_us += head;
        for (i32 k = 1; k < w->piece_count; k++) w->pieces[k].offset_us -= head;
        w->pieces[w->piece_count - 1].end_us -= tail;
        total_us -= head + tail;
    }
    bool cut = head || tail;
    i64 clip_start = w->pieces[0].start_us, clip_end = w->pieces[w->piece_count - 1].end_us;

    w->stream_count = 0;
    for (i32 s = 0; s < b.stream_count; s++) {
        if (!b.streams[s].seg_count) continue;
        i64 start, stop;
        stream_span(b, s, &start, &stop);
        if (start >= clip_end || stop <= clip_start) continue;
        if (w->stream_count == COUNT(w->streams)) {
            log_line("save %u: more than %d audio streams; the rest left out", req.id, COUNT(w->streams));
            break;
        }
        // Only the segments that reach into the clip go to ffmpeg: atrim decodes everything before its start, which
        // hours into a long stream (the mic) is most of the save's time.
        const AudioStreamInfo &st = b.streams[s];
        i32 k0 = 0, k1 = st.seg_count;
        while (k0 < st.seg_count - 1) {
            const AudioSeg &g = b.audio_segs[st.first_seg + k0];
            if (g.open || g.end_us > clip_start) break;
            k0++;
        }
        while (k1 > k0 + 1 && b.audio_segs[st.first_seg + k1 - 1].start_us >= clip_end) k1--;
        w->stream_segs[w->stream_count][0] = k0;
        w->stream_segs[w->stream_count][1] = k1;
        w->streams[w->stream_count++] = s;
    }

    // The name asked for is the game it's filed under (a session's, one picked on the Timeline, an achievement's);
    // else the game played most names and tags it; no game at all is "Desktop".
    w->game_count = games_in(b, clip_start, clip_end, w->games, COUNT(w->games));
    make_tracks(w);
    char game[256], names[1024] = {}, exes[1024] = {};
    if (w->game_count) display_name(w->cfg, w->games[0].exe, game, sizeof game);
    else str_set(game, GAME_DESKTOP);
    bool tagged = w->game_count > 0;
    const char *game_exe = tagged ? w->games[0].exe : "";
    char asked[256];
    str_set(asked, req.name);
    clean_name(asked);
    if (asked[0] && strcmp(asked, game)) {
        str_set(game, asked);
        game_exe = save_game_exe(w->cfg, w->games, w->game_count, asked, req.game_exe);
        tagged = true;
    }
    for (i32 g = 0; g < w->game_count; g++) {
        char n[96];
        display_name(w->cfg, w->games[g].exe, n, sizeof n);
        size_t ln = strlen(names), le = strlen(exes);
        snprintf(names + ln, sizeof names - ln, "%s%s", g ? ", " : "", n);
        snprintf(exes + le, sizeof exes - le, "%s%s", g ? "," : "", w->games[g].exe);
    }

    // <save_dir>\Clips\<year>\<name>.mp4 or <save_dir>\Sessions\<year>\<name>.mp4, the name from the template in
    // Options with the game as {game}. The year is the year the footage starts in.
    // A copy goes in its job's folder under its stem (else the template's name).
    SYSTEMTIME t = local_time(clip_start);
    bool session = req.kind == SAVE_SESSION;
    Path dir = {};
    if (copy) dir = req.edit.out_dir;
    else dir = session ? save_sessions_dir(w->cfg.save_dir, t.wYear) : save_clips_dir(w->cfg.save_dir, t.wYear);
    int made = SHCreateDirectoryExW(0, dir.s, 0);
    if (made != ERROR_SUCCESS && made != ERROR_ALREADY_EXISTS && made != ERROR_FILE_EXISTS) {
        char d[MAX_PATH * 3];
        wide_to_utf8(dir.s, d, sizeof d);
        snprintf(out, out_cap, "couldn't create %s (%d)", d, made);
        return SAVE_EV_FAILED;
    }
    char stem[400];
    if (copy && req.edit.stem[0]) str_set(stem, req.edit.stem);
    else if (!copy && req.stem[0]) str_set(stem, req.stem);
    else save_name_expand(session ? w->cfg.session_names : w->cfg.clip_names, game, clip_start, stem, sizeof stem);
    wchar_t wstem[400];
    utf8_to_wide(stem, wstem, COUNT(wstem));
    Path final_path = {}, part_path = {};
    save_free_name(dir, wstem, &final_path, &part_path);
    PartNote noted(part_path);
    char final8[MAX_PATH * 3];
    wide_to_utf8(final_path.s, final8, sizeof final8);
    save_post(SAVE_EV_PATH, req.id, 0, final8);
    save_post(SAVE_EV_GAME, req.id, 0, tagged ? game : "");
    save_post(SAVE_EV_GAME_EXE, req.id, 0, game_exe);

    // Lists and the filter graph go in files (graphs get long).
    Path work = work_file(w->cfg.work_dir, L"save-%d", (i32)req.id);
    SHCreateDirectoryExW(0, work.s, 0);
    FILE *f = _wfopen(path_join(work, L"video.txt").s, L"wb");
    if (!f) { snprintf(out, out_cap, "couldn't write the save's work files"); return SAVE_EV_FAILED; }
    Path video_dir = path_join(w->cfg.buffer_dir, L"video");
    auto seg_file = [&](i32 i) {
        wchar_t run[64], name[32];
        utf8_to_wide(b.runs[b.segs[i].run].name, run, COUNT(run));
        utf8_to_wide(b.segs[i].name, name, COUNT(name));
        return path_join(path_join(video_dir, run), name);
    };
    for (i32 i = first; i < end; i++) {
        const VideoSeg &s = b.segs[i];
        // Segments keep the run's timestamps; in and out points let concat line them up end to end.
        concat_line(f, seg_file(i).s);
        fprintf(f, "inpoint %.6f\noutpoint %.6f\n", s.inpoint, s.outpoint);
    }
    fclose(f);
    // Footage that changes size or format inside the save is made one stream first, already cut to the clip
    i32 joined = save_join(w, first, end, head, tail, segs_total, work, out, out_cap);
    if (joined == -2 || joined == -1) {
        remove_work_files(work, 0);
        return joined == -2 ? SAVE_EV_CANCELLED : SAVE_EV_FAILED;
    }
    if (joined == 1) {
        head = tail = 0;
        segs_total = total_us;
        cut = false;
    }
    Path audio_dir = path_join(w->cfg.buffer_dir, L"audio");
    for (i32 i = 0; i < w->stream_count; i++) {
        const AudioStreamInfo &st = b.streams[w->streams[i]];
        f = _wfopen(work_file(work, L"audio%d.txt", i).s, L"wb");
        if (!f) { snprintf(out, out_cap, "couldn't write the save's work files"); remove_work_files(work, i); return SAVE_EV_FAILED; }
        wchar_t sdir[128];
        utf8_to_wide(st.dir, sdir, COUNT(sdir));
        Path stream_dir = path_join(audio_dir, sdir);
        for (i32 k = w->stream_segs[i][0]; k < w->stream_segs[i][1]; k++) {
            const AudioSeg &seg = b.audio_segs[st.first_seg + k];
            wchar_t name[32];
            utf8_to_wide(seg.name, name, COUNT(name));
            concat_line(f, path_join(stream_dir, name).s);
            // Each segment's timestamps carry on from the stream's start, and its Matroska duration is the absolute
            // end, so concat left to itself opens a growing gap after every file. The length of its packets keeps
            // them end to end. (The open last segment has none, and needs none.)
            i64 from = seg.start_us - st.start_us, to = seg.end_us - st.start_us;
            if (!seg.open) fprintf(f, "duration %.6f\n", (f64)(opus_seg_first_us(to) - opus_seg_first_us(from)) / 1e6);
        }
        fclose(f);
    }
    // Chapters: the markers in the clip, titled by their notes (not those kept on this PC), and in a session where
    // each game starts.
    Chapter *chapters = w->chapters;
    char *chapter_meta = w->chapter_meta;
    i32 chapter_count = 0;
    {
        Marker *marks = w->marks;
        i32 mark_count = markers_in(clip_start, clip_end, marks, COUNT(w->marks));
        for (i32 i = 0; i < mark_count; i++) {
            if (marker_local(marks[i].detail)) continue;
            chapters[chapter_count].t_us = marks[i].t_us;
            chapters[chapter_count].colour = marks[i].colour;
            str_set(chapters[chapter_count++].title, marks[i].note[0] ? marks[i].note : "Marker");
        }
        const char *prev = "";
        for (i32 i = 0; session && i < b.activity_count && chapter_count < COUNT(w->chapters); i++) {
            const ActivityEntry &e = b.activity[i];
            bool ends_before = i + 1 < b.activity_count && b.activity[i + 1].us <= clip_start;
            if (e.us >= clip_end) break;
            if (e.exe[0] && strcmp(e.exe, prev) && !ends_before) {
                chapters[chapter_count].t_us = e.us > clip_start ? e.us : clip_start;
                chapters[chapter_count].colour = 0;
                display_name(w->cfg, e.exe, chapters[chapter_count].title, sizeof chapters[0].title);
                chapter_count++;
            }
            prev = e.exe;
        }
    }
    char *xmp = w->cfg.dev_xmp_markers ? (char *)malloc(1 << 17) : 0;
    chapter_count = chapters_text(w->pieces, w->piece_count, total_us, chapters, chapter_count, game, chapter_meta,
                                  sizeof w->chapter_meta, xmp, xmp ? 1 << 17 : 0);
    if (chapter_count) {
        f = _wfopen(path_join(work, L"chapters.txt").s, L"wb");
        if (f) { fwrite(chapter_meta, 1, strlen(chapter_meta), f); fclose(f); }
        else chapter_count = 0;
    }
    if (chapter_count && xmp && xmp[0] && (f = _wfopen(path_join(work, L"markers.xmp").s, L"wb")) != 0) {
        fwrite(xmp, 1, strlen(xmp), f);
        fclose(f);
    }
    free(xmp);

    // The webcam goes beside the game as a second video stream, made first in a pass of its own (not in a copy).
    i32 cam = copy ? 0 : save_cam(w, work, total_us);
    if (cam == -2) {
        remove_work_files(work, w->stream_count);
        return SAVE_EV_CANCELLED;
    }
    // A copy's bitrates and size, from its first segment and the footage's own bitrate
    CopyPlan plan = {};
    u64 bytes = 0;
    if (copy) {
        for (i32 i = first; i < end; i++) bytes += b.segs[i].size;
        wchar_t run[64], name[32];
        utf8_to_wide(b.runs[b.segs[first].run].name, run, COUNT(run));
        utf8_to_wide(b.segs[first].name, name, COUNT(name));
        f64 src_kbps = segs_total > 0 ? bytes * 8 / 1000.0 / (segs_total / 1e6) : 0;
        Path from = joined == 1 ? path_join(work, L"join.mkv") : path_join(path_join(video_dir, run), name);
        if (!copy_plan(w, from, total_us / 1e6, src_kbps, &plan, out, out_cap)) {
            remove_work_files(work, w->stream_count);
            return SAVE_EV_FAILED;
        }
    }
    // A copy whose picture stays as recorded, H.264 already, that fits its size as recorded: its video is the footage
    // as recorded (`as_is`), smart cut when it's exact. An exact clip is smart cut too. Either is encoded whole when
    // the smart cut can't be.
    i64 fits = plan.ceiling ? plan.ceiling : req.edit.aim_bytes;
    f64 as_recorded = segs_total > 0 ? bytes * ((f64)total_us / segs_total) + plan.audio_bytes : 0;
    bool as_is = copy && !plan.fit_w && req.edit.end_card <= 0 && plan.h264 && (!fits || as_recorded <= fits);
    bool smart = false;
    if (cut && (!copy || as_is)) {
        i32 sc = smart_cut(w, first, end, head, tail, work);
        if (sc == -2) {
            remove_work_files(work, w->stream_count);
            return SAVE_EV_CANCELLED;
        }
        smart = sc == 0;
    }
    if (cut && !smart) as_is = false;
    // A copy has the Mix alone, and "Main track only" keeps the Mix alone
    bool mix_only = copy || req.audio.main_only;
    make_graph(w, total_us, mix_only);
    // The video from the frame at from_us up to the one at to_us. Matroska keeps times to the millisecond, so the
    // trim reaches 2 ms early to keep the frame it lands on.
    f64 trim_from = (f64)(head ? head - 2000 : 0) / 1e6, trim_to = (f64)(segs_total - tail - 2000) / 1e6;
    if (copy) copy_graph(w, plan, trim_from, cut ? trim_to : -1, !as_is);
    else if (cut && !smart)
        graph_add(w, ";\n[0:v]trim=start=%.6f:end=%.6f,setpts=PTS-STARTPTS,format=%s[vout]", trim_from, trim_to,
                  w->cfg.vendor == VENDOR_QSV ? "nv12" : "yuv420p");
    if (w->graph_full) {
        snprintf(out, out_cap, "the audio graph is too big");
        remove_work_files(work, w->stream_count);
        return SAVE_EV_FAILED;
    }

    // The job: the video copied (encoded when it's cut on the frame or a copy), the sound mixed and encoded beside it
    // (media.cpp runs the two side by side). A copy that comes out over its size is made again at a lower bitrate
    // (share_try_again), and one whose GPU encoder failed again on the CPU.
    MediaJob &j = w->job;
    i32 own_tracks = mix_only ? 0 : w->track_count;
    char hm[16];
    fmt_hm(t, hm, sizeof hm);
    u64 t_ready = GetTickCount64();
    i32 code = 0;
    for (i32 attempt = 0;; attempt++) {
        if (attempt && as_is) { // over its size as recorded: made again at a bitrate
            as_is = smart = false;
            make_graph(w, total_us, mix_only);
            copy_graph(w, plan, trim_from, cut ? trim_to : -1, true);
        }
        bool enc = copy ? !as_is : cut && !smart; // the video encoded, not copied
        media_job_reset(&j);
        media_add_input(&j, path_join(work, smart ? L"smart.txt" : L"video.txt"), true);
        // Sound is decoded whole: each segment's codec delay is priming only in the stream's first file (audio.cpp).
        for (i32 i = 0; i < w->stream_count; i++)
            media_add_input(&j, work_file(work, L"audio%d.txt", i), true)->skip_manual = true;
        if (chapter_count) {
            str_set(media_add_input(&j, path_join(work, L"chapters.txt"), false)->format, "ffmetadata");
            j.chapters_from = j.in_count - 1;
        }
        char spec[32];
        if (cam) media_add_input(&j, path_join(work, L"cam.mkv"), false);
        j.graph = w->graph;
        MediaOut *o = media_add_output(&j, enc ? "vout" : "0:v", !enc);
        o->is_default = true; // players show the game; the webcam is there for editors
        if (enc && copy)
            edit_encoder(o, plan.vendor, plan.video_kbps, req.edit.fast || (req.kind == SAVE_SHARE && plan.limit > 0));
        else if (enc) edit_encoder(o, w->cfg.vendor, 0);
        // The video as recorded (copied, or cut on the frame) is put back on its frames: the buffer's segments keep
        // milliseconds. A Share's copy, whose graph changes no rate, keeps its frames' times.
        if (!copy) o->fps = save_fps(w, first, end);
        if (cam) {
            snprintf(spec, sizeof spec, "%d:v", j.in_count - 1);
            str_set(media_add_output(&j, spec, true)->title, CAM_STREAM_TITLE);
        }
        for (i32 i = 0; i <= own_tracks; i++) {
            if (i) snprintf(spec, sizeof spec, "o%d", i - 1);
            o = media_add_output(&j, i ? spec : copy ? "loud" : "mix", false);
            str_set(o->encoder, "aac");
            if (copy) snprintf(o->opts, sizeof o->opts, "b=%dk", plan.audio_kbps ? plan.audio_kbps : 192);
            else str_set(o->opts, i > 0 && w->tracks[i - 1].mono ? "b=96k" : "b=192k");
            o->rate = 48000;
            str_set(o->title, i == 0 ? "Mix" : w->tracks[i - 1].title);
            o->is_default = i == 0;
        }
        // Genre = the game (Explorer can show, sort and group by it); the exes go in the comment, for icons.
        media_meta(&j, "title", "%s - %d %.3s %d %s", game, t.wDay, month_name(t.wMonth), t.wYear, hm);
        media_meta(&j, "genre", "%s", game);
        media_meta(&j, "description", "%s", names[0] ? names : GAME_DESKTOP);
        char kinds[MEDIA_MAX_TRACKS + 2] = "x"; // the Mix, then each track
        u32 ids[MEDIA_MAX_TRACKS + 1] = {};      // and their source IDs, the Mix's 0
        for (i32 i = 0; i < own_tracks && i + 1 < (i32)sizeof kinds - 1; i++) {
            kinds[i + 1] = track_kind_letter(w->tracks[i]);
            kinds[i + 2] = 0;
            ids[i + 1] = track_source_id(w->tracks[i]);
        }
        char id_list[MEDIA_MAX_TRACKS * 9 + 8];
        ids_text(ids, (i32)strlen(kinds), id_list, sizeof id_list);
        media_meta(&j, "comment", "rekodr; games=%s; kinds=%s; ids=%s", exes, kinds, id_list);
        j.faststart = true;
        str_set(j.out_format, "mp4");
        j.out_path = part_path;
        j.total_us = total_us;
        if (!attempt)
            log_line("save %u: %.1f s from %lld, %d video segments in %d pieces, %d audio streams on %d tracks, %d "
                     "chapters%s%s -> %s",
                     req.id, (f64)total_us / 1e6, clip_start, end - first, w->piece_count, w->stream_count,
                     own_tracks + 1, chapter_count, cam ? ", webcam" : "",
                     !cut ? (as_is ? ", video as recorded" : "") : smart ? ", cut on the frame (smart cut)"
                                                                         : ", cut on the frame",
                     log_tag(final8).s);
        code = save_media(w, out, out_cap);
        if (!copy) break;
        if (code != 0 && code != -2 && plan.vendor != VENDOR_CPU) {
            log_line("save %u: the GPU encoder failed (%s), so it's made on the CPU", req.id, out[0] ? out : "?");
            plan.vendor = VENDOR_CPU;
            attempt--;
            continue;
        }
        if (code != 0 || !plan.video_kbps || !plan.ceiling) break;
        WIN32_FILE_ATTRIBUTE_DATA fa = {};
        GetFileAttributesExW(part_path.s, GetFileExInfoStandard, &fa);
        i64 size = (i64)(((u64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow);
        i32 again = share_try_again(&plan.video_kbps, size, plan.ceiling, plan.limit, plan.audio_bytes, plan.vendor,
                                    attempt, req.kind == SAVE_SHARE ? "share" : "link", req.id, out, out_cap);
        if (again <= 0) {
            if (again < 0) code = -3;
            break;
        }
    }
    u64 t_ran = GetTickCount64();
    i64 result;
    if (code == 0 && chapter_count && w->cfg.dev_xmp_markers)
        xmp_append(part_path, path_join(work, L"markers.xmp"), req.id);
    if (code == 0 && !copy) clip_block_append(part_path, req.id);
    // A copy to share can be made again, so it isn't waited for
    if (code == 0 && !copy && !save_to_drive(part_path, req.id)) {
        code = -3;
        snprintf(out, out_cap, "the drive couldn't take the finished file (%d)", (int)GetLastError());
    }
    // The clip's edit is in place before the clip has its name: the Library can list it the moment it does
    SavedEdit edit = {};
    if (code == 0 && req.kind == SAVE_CLIP && !req.source) edit = render_saved_clip(w->cfg, final_path, game_exe);
    if (code == 0 && save_give_name(&noted, final_path, !copy)) {
        snprintf(out, out_cap, "%s", final8);
        result = SAVE_EV_DONE;
        if (!copy) save_layers(w, clip_start, clip_end, final_path);
    } else {
        DWORD move_err = GetLastError();
        // One that gets its name later has its edit and layers then
        if (noted.whole && !path_exists(final_path.s)) save_layers(w, clip_start, clip_end, final_path);
        else render_saved_undo(w->cfg, final_path, edit);
        if (!noted.whole) DeleteFileW(part_path.s);
        if (code == -2) {
            result = SAVE_EV_CANCELLED;
        } else if (noted.whole) {
            save_waits_text(noted, move_err, out, out_cap);
            result = SAVE_EV_FAILED;
        } else {
            if (code == 0) snprintf(out, out_cap, "couldn't rename the finished file (%d)", (int)move_err);
            else if (!out[0]) snprintf(out, out_cap, "the save failed");
            // The graph is the usual suspect: keep it for a look.
            FILE *g = _wfopen(path_join(w->cfg.work_dir, L"last-failed-graph.txt").s, L"wb");
            if (g) fwrite(w->graph, 1, w->graph_len, g), fclose(g);
            result = SAVE_EV_FAILED;
        }
    }
    remove_work_files(work, w->stream_count);
    u64 t_end = GetTickCount64();
    log_line("save %u: times: queued %.2f s, waiting for footage %.2f s, buffer read %.2f s, lists and graph %.2f s, media %.2f s "
             "(first packet after %.2f s, speed %s), finishing %.2f s",
             req.id, (t_start - req.queued_ms) / 1000.0, (t_waited - t_start) / 1000.0, (t_read - t_waited) / 1000.0, (t_ready - t_read) / 1000.0,
             (t_ran - t_ready) / 1000.0, w->ff_first_ms / 1000.0, w->ff_speed, (t_end - t_ran) / 1000.0);
    return result;
}

// ---------------------------------------------------------------------------------------------------------------
// Keep and Share: an edit of a saved file.
//
// Keep is the edit at full quality into Clips\<year>, every track kept. With one piece the video is stream-copied when
// there's no zoom or colour (cut at the keyframe before the start), else re-encoded at a constant quality; the audio is
// copied as it is when no volume was touched, else the Mix is rebuilt from the edited tracks and the separate tracks
// are copied as recorded. With several pieces everything is re-encoded, each stream cut into the pieces and joined,
// since a copy can only cut at keyframes. Share is a small file in the share folder: the pieces joined, zoomed,
// coloured, scaled down and encoded to the size asked for, with one stereo mix of the edited tracks.


// Pieces: the parts of a video an edit keeps, played one after another. Times on the joined result ("output time")
// run from 0 at the first piece's start; times in the file ("source time") are what keys and pieces are stored in,
// so a key stays on its moment whatever is cut around it. `dur` is the video's length.
static const f64 PIECE_LEAST = 0.1; // the shortest a piece gets

// The pieces as they play: the whole video when there are none, each held inside the video, an end within 0.01 s of
// the video's end taken as the end.
static i32 pieces_of(const EditRecord &e, f64 dur, EditPiece *out)
{
    i32 n = 0;
    for (i32 i = 0; i < e.piece_count && i < EDIT_MAX_PIECES; i++) {
        EditPiece p = e.pieces[i];
        if (p.from < 0) p.from = 0;
        if (dur > 0 && p.to >= dur - 0.01) p.to = dur;
        if (p.to > p.from) out[n++] = p;
    }
    if (!n) out[n++] = {0, dur};
    return n;
}

// Stores pieces; one that is the whole video is stored as none.
static void pieces_store(EditRecord *e, const EditPiece *p, i32 n, f64 dur)
{
    if (n > EDIT_MAX_PIECES) n = EDIT_MAX_PIECES;
    if (n == 1 && p[0].from <= 0.0005 && p[0].to >= dur - 0.01) n = 0;
    memmove(e->pieces, p, n * sizeof *p);
    e->piece_count = n;
}

static f64 pieces_len(const EditRecord &e, f64 dur)
{
    EditPiece p[EDIT_MAX_PIECES];
    i32 n = pieces_of(e, dur, p);
    f64 len = 0;
    for (i32 i = 0; i < n; i++) len += p[i].to - p[i].from;
    return len;
}

// Output time to source time, and the piece it's in. Before the start is the first piece's start, past the end the
// last piece's end.
static f64 piece_src(const EditRecord &e, f64 dur, f64 u, i32 *at = 0)
{
    EditPiece p[EDIT_MAX_PIECES];
    i32 n = pieces_of(e, dur, p);
    f64 o = 0;
    for (i32 i = 0; i < n; i++) {
        f64 len = p[i].to - p[i].from;
        if (u < o + len || i == n - 1) {
            if (at) *at = i;
            f64 d = u - o;
            return p[i].from + (d < 0 ? 0 : d > len ? len : d);
        }
        o += len;
    }
    if (at) *at = 0;
    return 0;
}

// Source time to output time; false when no piece holds it. A moment that is one piece's end and the next one's
// start is the next one's.
static bool piece_out(const EditRecord &e, f64 dur, f64 s, f64 *u, i32 *at = 0)
{
    EditPiece p[EDIT_MAX_PIECES];
    i32 n = pieces_of(e, dur, p);
    for (i32 pass = 0; pass < 2; pass++) {
        f64 o = 0;
        for (i32 i = 0; i < n; i++) {
            if (s >= p[i].from && (s < p[i].to || (pass && s <= p[i].to))) {
                *u = o + (s - p[i].from);
                if (at) *at = i;
                return true;
            }
            o += p[i].to - p[i].from;
        }
    }
    return false;
}

// Where piece i starts in output time.
static f64 piece_start(const EditRecord &e, f64 dur, i32 i)
{
    EditPiece p[EDIT_MAX_PIECES];
    i32 n = pieces_of(e, dur, p);
    f64 o = 0;
    for (i32 k = 0; k < i && k < n; k++) o += p[k].to - p[k].from;
    return o;
}

// Transitions as they play, for pieces p[0..n) of a video `dur` long. A transition sits on its cut, half before and
// half after, so the joined length stays the pieces' own. A fade dips each side to black over its half; a crossfade
// blends the two, so it also plays the footage past the first piece's end and before the second one's start, and is
// held to what the video has there. Each half and each end fade is held to half its piece; anything under 0.05 s
// is a cut. into[i] is the transition into piece i (into[0] none), with its length in len[i].
struct Transitions {
    u8  into[EDIT_MAX_PIECES];
    f64 len[EDIT_MAX_PIECES];
    f64 fade_in, fade_out;
};

static const f64 TRANS_LEAST = 0.05;

static Transitions transitions_of(const EditRecord &e, const EditPiece *p, i32 n, f64 dur)
{
    Transitions t = {};
    for (i32 i = 1; i < n; i++) {
        f64 l = p[i].trans_len, a = p[i - 1].to - p[i - 1].from, b = p[i].to - p[i].from;
        u8 k = p[i].trans < TRANS_COUNT ? p[i].trans : TRANS_CUT;
        if (l > a) l = a;
        if (l > b) l = b;
        if (k == TRANS_CROSS) {
            f64 after = dur - p[i - 1].to, before = p[i].from;
            if (l > 2 * after) l = 2 * after;
            if (l > 2 * before) l = 2 * before;
        }
        if (k == TRANS_CUT || l < TRANS_LEAST) k = TRANS_CUT, l = 0;
        t.into[i] = k;
        t.len[i] = l;
    }
    f64 first = p[0].to - p[0].from, last = p[n - 1].to - p[n - 1].from;
    t.fade_in = e.fade_in < first / 2 ? e.fade_in : first / 2;
    t.fade_out = e.fade_out < last / 2 ? e.fade_out : last / 2;
    if (t.fade_in < TRANS_LEAST) t.fade_in = 0;
    if (t.fade_out < TRANS_LEAST) t.fade_out = 0;
    return t;
}

static bool transitions_any(const Transitions &t, i32 n)
{
    for (i32 i = 1; i < n; i++)
        if (t.into[i] != TRANS_CUT) return true;
    return t.fade_in > 0 || t.fade_out > 0;
}

// The fades into and out of black on piece i: from its start over `in` seconds and to its end over `out`.
static void piece_fades(const Transitions &t, i32 n, i32 i, f64 *in, f64 *out)
{
    *in = !i ? t.fade_in : t.into[i] == TRANS_FADE ? t.len[i] / 2 : 0;
    *out = i == n - 1 ? t.fade_out : t.into[i + 1] == TRANS_FADE ? t.len[i + 1] / 2 : 0;
}

// How much of the picture and sound is left by the fades at source time s in piece i (1 = all, 0 = black and
// silent). A crossfade isn't a fade, so it leaves 1.
static f64 fade_gain(const EditRecord &e, f64 dur, i32 i, f64 s)
{
    EditPiece p[EDIT_MAX_PIECES];
    i32 n = pieces_of(e, dur, p);
    if (i < 0 || i >= n) return 1;
    Transitions t = transitions_of(e, p, n, dur);
    f64 in, out, g = 1;
    piece_fades(t, n, i, &in, &out);
    if (in > 0 && s < p[i].from + in) g = (s - p[i].from) / in;
    if (out > 0 && s > p[i].to - out && (p[i].to - s) / out < g) g = (p[i].to - s) / out;
    if (g < 0) g = 0;
    return g;
}

// Whether a file has the Rekodr layout: track 1 is a Mix of the tracks after it.
static bool edit_has_mix(const MediaInfo &m) { return m.track_count >= 2 && !strcmp(m.tracks[0], "Mix"); }

// Track t's kind letter (MediaInfo.kinds), 0 when the file doesn't say
static char media_kind(const MediaInfo &m, i32 t) { return t >= 0 && t < (i32)strlen(m.kinds) ? m.kinds[t] : 0; }

// A track of a Rekodr file that's in no Mix: a mic as recorded, or a mic other than the main one.
static bool track_is_spare(const MediaInfo &m, i32 t)
{
    char k = media_kind(m, t);
    return edit_has_mix(m) && (k == 'r' || k == 'e');
}

// A Rekodr file's comment with its kinds and ids parts saying `kinds` and `ids` (none when kinds is ""), for an
// edit whose sound streams aren't the source's. ids is left out when it's "".
static void comment_with_kinds(const char *comment, const char *kinds, const char *ids, char *out, i32 cap)
{
    snprintf(out, cap, "%s", comment);
    static const char *const parts[] = {"; kinds=", "; ids="};
    for (const char *part : parts)
        if (char *k = strstr(out, part)) {
            const char *rest = strchr(k + 2, ';');
            memmove(k, rest ? rest : k + strlen(k), strlen(rest ? rest : k + strlen(k)) + 1);
        }
    if (kinds[0] && starts_with(out, "rekodr")) {
        size_t n = strlen(out);
        snprintf(out + n, cap - n, "; kinds=%s", kinds);
        n = strlen(out);
        if (ids[0]) snprintf(out + n, cap - n, "; ids=%s", ids);
    }
}

// Eases (Ease in app.h): how far along (0..1) a value is, a fraction f of the way in time from one key to the next.
static bool ease_slow_leaving(u8 e) { return e == EASE_SMOOTH || e == EASE_OUT; }
static bool ease_slow_arriving(u8 e) { return e == EASE_SMOOTH || e == EASE_IN; }

static f64 ease_curve(u8 from, u8 to, f64 f)
{
    f = f < 0 ? 0 : f > 1 ? 1 : f;
    if (from == EASE_HOLD) return 0;
    bool l = ease_slow_leaving(from), a = ease_slow_arriving(to);
    if (l && a) return f * f * (3 - 2 * f);
    if (l) return f * f;
    if (a) return f * (2 - f);
    return f;
}

// The same curve as an ffmpeg expression of u (already 0..1); false for Hold (the value stays put).
static bool ease_expr(u8 from, u8 to, const char *u, char *out, i32 cap)
{
    if (from == EASE_HOLD) return false;
    bool l = ease_slow_leaving(from), a = ease_slow_arriving(to);
    if (l && a) snprintf(out, cap, "%s*%s*(3-2*%s)", u, u, u);
    else if (l) snprintf(out, cap, "%s*%s", u, u);
    else if (a) snprintf(out, cap, "%s*(2-%s)", u, u);
    else snprintf(out, cap, "%s", u);
    return true;
}

// A level's keys at `t`: eased between them, holding before the first and after the last, `rest` when there are none.
static f64 level_at(const VolKey *k, i32 n, f64 rest, f64 t)
{
    if (!n) return rest;
    if (t <= k[0].t) return k[0].v;
    for (i32 i = 1; i < n; i++)
        if (t < k[i].t) {
            f64 span = k[i].t - k[i - 1].t;
            return k[i - 1].v + (k[i].v - k[i - 1].v) * ease_curve(k[i - 1].ease, k[i].ease, (t - k[i - 1].t) / (span > 0.001 ? span : 0.001));
        }
    return k[n - 1].v;
}

// A track's volume (or the mix's, at EDIT_MASTER) at `t`, before muting: its keys, or its one level when it has none.
static f64 vol_at(const EditRecord &e, i32 track, f64 t)
{
    return level_at(e.vol[track], e.vol_count[track], 1.0 + e.boost[track], t);
}

// A colour value at `t`, 1 = as recorded.
static f64 color_at(const EditRecord &e, i32 c, f64 t) { return level_at(e.color[c], e.color_count[c], 1, t); }

// What ffmpeg's eq filter is given for a colour value v (0..2, 1 = as recorded): brightness is added (-0.3..0.3),
// contrast and saturation multiply. The editor's preview applies the same.
static const f64 EQ_BRIGHTNESS = 0.3;
static f64 color_eq(i32 c, f64 v) { return c == COLOR_BRIGHTNESS ? (v - 1) * EQ_BRIGHTNESS : v; }

// Whether the edit changes the picture's colour anywhere.
static bool edit_colored(const EditRecord &e)
{
    for (i32 c = 0; c < EDIT_COLORS; c++)
        for (i32 k = 0; k < e.color_count[c]; k++)
            if (fabs(e.color[c][k].v - 1) > 0.001) return true;
    return false;
}

// What's heard of a track at `t`: its volume, 0 when muted.
static f64 vol_heard(const EditRecord &e, i32 track, f64 t) { return e.muted[track] ? 0 : vol_at(e, track, t); }

// Whether a track's volume is anything but as recorded.
static bool vol_touched(const EditRecord &e, i32 track)
{
    if (e.muted[track] || e.vol_count[track]) return true;
    return e.boost[track] > 0.005f || e.boost[track] < -0.005f;
}

// Whether the edit changes what's heard: never for a file without sound.
static bool edit_audio_touched(const EditRecord &e, const MediaInfo &m)
{
    for (i32 t = 0; t < m.track_count && t < MEDIA_MAX_TRACKS; t++)
        if (vol_touched(e, t)) return true;
    return m.track_count > 0 && vol_touched(e, EDIT_MASTER);
}

static bool edit_zoomed(const EditRecord &e)
{
    for (i32 k = 0; k < e.key_count; k++)
        if (e.keys[k].z > 1.001) return true;
    return false;
}

// The zoom at `t` from keys k[0..n) (sorted by t): eased between them, the same curve the render uses; none is no
// zoom.
static void zoom_keys_at(const ZoomKey *k, i32 n, f64 t, f64 *z, f64 *x, f64 *y)
{
    *z = 1;
    *x = *y = 0.5;
    if (!n) return;
    const ZoomKey *a = &k[0], *b = a;
    if (t >= k[n - 1].t) a = b = &k[n - 1];
    else if (t > k[0].t)
        for (i32 i = 0; i + 1 < n; i++)
            if (t < k[i + 1].t) { a = &k[i]; b = &k[i + 1]; break; }
    f64 u = b->t > a->t ? ease_curve(a->ease, b->ease, (t - a->t) / (b->t - a->t)) : 0;
    *z = a->z + (b->z - a->z) * u;
    if (*z < 1) *z = 1;
    *x = a->x + (b->x - a->x) * u;
    *y = a->y + (b->y - a->y) * u;
}

// ---- Advanced edits (EditItem in app.h) ----
// `start` is on the sequence; from, to and the keys are in the video, so an item at sequence time u shows the video
// at from + (u - start).

static f64 item_end(const EditItem &i) { return i.start + (i.to - i.from); }

// The items on one track by start, as indexes into e.items.
static i32 track_items(const EditRecord &e, i32 track, i32 *out)
{
    i32 n = 0;
    for (i32 i = 0; i < e.item_count; i++) {
        if (e.items[i].track != track) continue;
        i32 at = n++;
        while (at > 0 && e.items[out[at - 1]].start > e.items[i].start) {
            out[at] = out[at - 1];
            at--;
        }
        out[at] = i;
    }
    return n;
}

// The sequence's length: to the end of its last item.
static f64 adv_len(const EditRecord &e)
{
    f64 len = 0;
    for (i32 i = 0; i < e.item_count; i++) len = ImMax(len, item_end(e.items[i]));
    return len;
}

static i32 item_find(const EditRecord &e, u16 id)
{
    for (i32 i = 0; i < e.item_count; i++)
        if (e.items[i].id == id) return i;
    return -1;
}

static u16 item_new_id(const EditRecord &e)
{
    u16 id = 1;
    for (i32 i = 0; i < e.item_count; i++)
        if (e.items[i].id >= id) id = (u16)(e.items[i].id + 1);
    return id;
}

// An item's keys of one kind: where they start in e.ikeys, and how many.
static i32 ikey_range(const EditRecord &e, u16 id, i32 what, i32 *first)
{
    i32 n = 0;
    *first = 0;
    for (i32 k = 0; k < e.ikey_count; k++)
        if (e.ikeys[k].item == id && e.ikeys[k].what == what) {
            if (!n) *first = k;
            n++;
        }
    return n;
}

// The same keys as levels or as zoom keys, for the curves and filters that take those.
static i32 item_levels(const EditRecord &e, u16 id, i32 what, VolKey *out)
{
    i32 first, n = ikey_range(e, id, what, &first);
    for (i32 k = 0; k < n; k++) {
        const ItemKey &q = e.ikeys[first + k];
        out[k] = {q.t, (f32)q.v, q.ease};
    }
    return n;
}

static i32 item_zooms(const EditRecord &e, u16 id, ZoomKey *out)
{
    i32 first, n = ikey_range(e, id, IKEY_ZOOM, &first);
    for (i32 k = 0; k < n; k++) {
        const ItemKey &q = e.ikeys[first + k];
        out[k] = {q.t, q.v, q.x, q.y, q.ease};
    }
    return n;
}

// An item's level (a colour or the volume, 1 when it has no keys) or zoom at source time t.
static f64 item_level_at(const EditRecord &e, u16 id, i32 what, f64 t)
{
    VolKey k[EDIT_MAX_ITEM_KEYS];
    return level_at(k, item_levels(e, id, what, k), 1, t);
}

static void item_zoom_at(const EditRecord &e, u16 id, f64 t, f64 *z, f64 *x, f64 *y)
{
    ZoomKey k[EDIT_MAX_ITEM_KEYS];
    zoom_keys_at(k, item_zooms(e, id, k), t, z, x, y);
}

static bool ikey_before(const ItemKey &a, const ItemKey &b)
{
    if (a.item != b.item) return a.item < b.item;
    if (a.what != b.what) return a.what < b.what;
    return a.t < b.t;
}

// Adds a key in order (after any at the same time); false when there's no room.
static bool ikey_add(EditRecord *e, const ItemKey &k)
{
    if (e->ikey_count >= EDIT_MAX_ITEM_KEYS) return false;
    i32 at = e->ikey_count;
    while (at > 0 && ikey_before(k, e->ikeys[at - 1])) at--;
    memmove(e->ikeys + at + 1, e->ikeys + at, (e->ikey_count - at) * sizeof k);
    e->ikeys[at] = k;
    e->ikey_count++;
    return true;
}

// Removes item i and its keys.
static void item_remove(EditRecord *e, i32 i)
{
    u16 id = e->items[i].id;
    memmove(e->items + i, e->items + i + 1, (e->item_count - i - 1) * sizeof *e->items);
    e->item_count--;
    e->items[e->item_count] = {}; // the slots past the end stay clear, so the same edit hashes the same (share_hash)
    i32 n = 0;
    for (i32 k = 0; k < e->ikey_count; k++)
        if (e->ikeys[k].item != id) e->ikeys[n++] = e->ikeys[k];
    memset(e->ikeys + n, 0, (e->ikey_count - n) * sizeof *e->ikeys);
    e->ikey_count = n;
}

// Keeps an edit playable after a change: items held inside the video and at or after the sequence's start, an item
// that runs over the start of the next one on its track cut back to it (dropped if that leaves under PIECE_LEAST),
// and no keys left for items that are gone.
static void adv_settle(EditRecord *e, f64 dur)
{
    for (i32 i = e->item_count - 1; i >= 0; i--) {
        EditItem &it = e->items[i];
        if (it.from < 0) it.from = 0;
        if (dur > 0 && it.to > dur) it.to = dur;
        if (it.start < 0) it.start = 0;
        if (it.to - it.from < PIECE_LEAST - 0.0005) item_remove(e, i);
    }
    for (i32 tr = 0; tr <= EDIT_CAM_TRACK; tr++) {
        i32 idx[EDIT_MAX_ITEMS], n = track_items(*e, tr, idx);
        u16 gone[EDIT_MAX_ITEMS];
        i32 ng = 0;
        for (i32 k = 0; k + 1 < n; k++) {
            EditItem &a = e->items[idx[k]];
            const EditItem &b = e->items[idx[k + 1]];
            if (item_end(a) <= b.start + 0.0005) continue;
            a.to = a.from + (b.start - a.start);
            if (a.to - a.from < PIECE_LEAST - 0.0005) gone[ng++] = a.id;
        }
        for (i32 g = 0; g < ng; g++) item_remove(e, item_find(*e, gone[g]));
    }
    i32 n = 0;
    for (i32 k = 0; k < e->ikey_count; k++)
        if (item_find(*e, e->ikeys[k].item) >= 0) e->ikeys[n++] = e->ikeys[k];
    e->ikey_count = n;
}

// An item's transitions as they play: each fade held to half the item; a crossfade (which plays half its length
// past the cut on each side) held to both items and to the footage there, and only where the item before ends
// where this one starts. It takes the place of the fades at its cut. Anything under TRANS_LEAST is none. The
// webcam's items only cut.
struct ItemFades {
    f64 in, out, cross; // cross: from the item before
};

static void track_fades(const EditRecord &e, f64 dur, const i32 *idx, i32 n, ItemFades *out)
{
    for (i32 k = 0; k < n; k++) {
        const EditItem &it = e.items[idx[k]];
        f64 len = it.to - it.from;
        out[k].in = ImMin((f64)it.fade_in, len / 2);
        out[k].out = ImMin((f64)it.fade_out, len / 2);
        out[k].cross = 0;
        if (k && it.cross > 0 && it.track != EDIT_CAM_TRACK) {
            const EditItem &p = e.items[idx[k - 1]];
            if (fabs(item_end(p) - it.start) < 0.001) {
                f64 l = ImMin((f64)it.cross, ImMin(p.to - p.from, len));
                l = ImMin(l, ImMin(2 * (dur - p.to), 2 * it.from));
                out[k].cross = l >= TRANS_LEAST ? l : 0;
            }
        }
        if (out[k].in < TRANS_LEAST) out[k].in = 0;
        if (out[k].out < TRANS_LEAST) out[k].out = 0;
    }
    for (i32 k = 1; k < n; k++)
        if (out[k].cross > 0) out[k].in = out[k - 1].out = 0;
}

// How much of item i is left by its fades at source time s (1 = all, 0 = black or silent).
static f64 item_fade_gain(const EditRecord &e, f64 dur, i32 i, f64 s)
{
    if (i < 0 || i >= e.item_count) return 1;
    i32 idx[EDIT_MAX_ITEMS], n = track_items(e, e.items[i].track, idx);
    ItemFades f[EDIT_MAX_ITEMS];
    track_fades(e, dur, idx, n, f);
    for (i32 k = 0; k < n; k++) {
        if (idx[k] != i) continue;
        const EditItem &it = e.items[i];
        f64 g = 1;
        if (f[k].in > 0 && s < it.from + f[k].in) g = ImMax(0.0, (s - it.from) / f[k].in);
        if (f[k].out > 0 && s > it.to - f[k].out) g = ImMin(g, ImMax(0.0, (it.to - s) / f[k].out));
        return g;
    }
    return 1;
}

// The item on a track at sequence time u, -1 for none (a gap). Where one item ends and the next starts, the next.
static i32 item_at(const EditRecord &e, i32 track, f64 u)
{
    i32 best = -1;
    for (i32 i = 0; i < e.item_count; i++) {
        const EditItem &it = e.items[i];
        if (it.track == track && u >= it.start - 0.0005 && u < item_end(it) - 0.0005 &&
            (best < 0 || it.start > e.items[best].start))
            best = i;
    }
    return best;
}

// The webcam over the picture. A cam item's width is a part of the picture's width; its height follows from the
// cam's own shape (cw x ch) and is never more than the picture's; the whole cam stays inside the picture.
static const f32 CAM_MIN_W = 0.08f, CAM_DEFAULT_W = 0.25f, CAM_MARGIN = 0.02f;
enum { CAM_TOP_LEFT, CAM_TOP_RIGHT, CAM_BOTTOM_LEFT, CAM_BOTTOM_RIGHT, CAM_CORNERS };

// A cam's size as parts of a fw x fh picture, from the width asked for.
static void cam_size(f64 want_w, f64 fw, f64 fh, i32 cw, i32 ch, f64 *w, f64 *h)
{
    f64 pa = fw > 0 && fh > 0 ? fw / fh : 16.0 / 9, ca = cw > 0 && ch > 0 ? (f64)cw / ch : 16.0 / 9;
    *w = ImClamp(want_w, (f64)CAM_MIN_W, 1.0);
    *h = *w * pa / ca;
    if (*h > 1) *h = 1, *w = ca / pa;
}

// Puts a cam item's centre at (x, y) and its width at w, held so the whole cam is inside the picture.
static void cam_place(EditItem *it, f64 x, f64 y, f64 w, i32 fw, i32 fh, i32 cw, i32 ch)
{
    f64 sw, sh;
    cam_size(w, fw, fh, cw, ch, &sw, &sh);
    it->cam_w = (f32)sw;
    it->cam_x = (f32)ImClamp(x, sw / 2, 1 - sw / 2);
    it->cam_y = (f32)ImClamp(y, sh / 2, 1 - sh / 2);
}

// Where a cam item puts the cam in corner c (CAM_*), CAM_MARGIN of the picture's width in from both edges.
static void cam_corner_at(const EditItem &it, i32 c, i32 fw, i32 fh, i32 cw, i32 ch, f64 *x, f64 *y)
{
    f64 sw, sh, mx = CAM_MARGIN, my = fh > 0 ? CAM_MARGIN * fw / fh : CAM_MARGIN;
    cam_size(it.cam_w, fw, fh, cw, ch, &sw, &sh);
    *x = c & 1 ? 1 - mx - sw / 2 : mx + sw / 2;
    *y = c & 2 ? 1 - my - sh / 2 : my + sh / 2;
}

static void cam_corner(EditItem *it, i32 c, i32 fw, i32 fh, i32 cw, i32 ch)
{
    f64 x, y;
    cam_corner_at(*it, c, fw, fh, cw, ch, &x, &y);
    cam_place(it, x, y, it->cam_w, fw, fh, cw, ch);
}

// The corner a cam item is in (as cam_corner puts it), -1 for none.
static i32 cam_corner_of(const EditItem &it, i32 fw, i32 fh, i32 cw, i32 ch)
{
    for (i32 c = 0; c < CAM_CORNERS; c++) {
        f64 x, y;
        cam_corner_at(it, c, fw, fh, cw, ch, &x, &y);
        if (fabs(it.cam_x - x) < 0.002 && fabs(it.cam_y - y) < 0.002) return c;
    }
    return -1;
}

// A cam item's place in a fw x fh picture, in pixels: even sizes for the encoder, inside the picture.
struct CamRect {
    i32 x, y, w, h;
};

static CamRect cam_rect(const EditItem &it, i32 fw, i32 fh, i32 cw, i32 ch)
{
    CamRect r = {};
    if (fw < 2 || fh < 2) return r;
    f64 sw, sh;
    cam_size(it.cam_w, fw, fh, cw, ch, &sw, &sh);
    r.w = ImMin(ImMax(2, (i32)(sw * fw + 0.5) & ~1), fw & ~1);
    r.h = ImMin(ImMax(2, (i32)(sh * fh + 0.5) & ~1), fh & ~1);
    r.x = ImClamp((i32)floor(it.cam_x * fw - r.w / 2.0 + 0.5), 0, fw - r.w);
    r.y = ImClamp((i32)floor(it.cam_y * fh - r.h / 2.0 + 0.5), 0, fh - r.h);
    return r;
}

// Keys for an item over [a, b] of the video from a curve with keys at kt[0..n) (eases ke) and values val(t, v, x,
// y): the keys inside the span, and one at each end with the curve's value there (its ease the one of the stretch it
// cuts into). A curve flat over the span is one key at a, or none when that's `rest` (as recorded).
template <typename F>
static void span_keys(EditRecord *e, u16 id, u8 what, f64 a, f64 b, const f64 *kt, const u8 *ke, i32 n, f64 rest,
                      F val)
{
    i32 lo = 0, hi; // the keys inside: [lo, hi)
    while (lo < n && kt[lo] < a - 0.0005) lo++;
    hi = lo;
    while (hi < n && kt[hi] <= b + 0.0005) hi++;
    ItemKey k = {};
    k.item = id;
    k.what = what;
    if (lo == hi) {
        f64 va, xa, ya, vb, xb, yb;
        val(a, &va, &xa, &ya);
        val(b, &vb, &xb, &yb);
        if (fabs(va - vb) < 1e-4 && fabs(xa - xb) < 1e-4 && fabs(ya - yb) < 1e-4) {
            if (fabs(va - rest) < 1e-4) return;
            k.t = a;
            k.v = va, k.x = xa, k.y = ya;
            k.ease = EASE_LINEAR;
            ikey_add(e, k);
            return;
        }
    }
    if (lo == hi || kt[lo] > a + 0.0005) {
        k.t = a;
        val(a, &k.v, &k.x, &k.y);
        k.ease = lo > 0 ? ke[lo - 1] : (u8)EASE_LINEAR;
        ikey_add(e, k);
    }
    for (i32 i = lo; i < hi; i++) {
        k.t = kt[i];
        val(kt[i], &k.v, &k.x, &k.y);
        k.ease = ke[i];
        ikey_add(e, k);
    }
    if (lo == hi || kt[hi - 1] < b - 0.0005) {
        k.t = b;
        val(b, &k.v, &k.x, &k.y);
        k.ease = hi < n ? ke[hi] : (u8)EASE_LINEAR;
        ikey_add(e, k);
    }
}

// Simple to Advanced: each piece becomes a linked set of items, the picture, every audio track and the webcam (in the
// bottom right corner, with the picture's fades), end to end. The keys are split at the cuts, and each track's
// volume times the whole mix's goes into its items' volume keys (held to 0..2); the whole mix muted mutes every
// track.
static void edit_to_advanced(EditRecord *e, const MediaInfo &m)
{
    if (e->mode == EDIT_ADVANCED) return;
    static EditRecord a;
    a = {};
    a.mode = EDIT_ADVANCED;
    f64 dur = m.duration;
    EditPiece pc[EDIT_MAX_PIECES];
    i32 np = pieces_of(*e, dur, pc);
    Transitions tr = transitions_of(*e, pc, np, dur);
    i32 first = edit_has_mix(m) ? 1 : 0;
    f64 kt[EDIT_MAX_KEYS + 2 * EDIT_MAX_VOL_KEYS];
    u8 ke[EDIT_MAX_KEYS + 2 * EDIT_MAX_VOL_KEYS];
    f64 at = 0;
    u16 id = 1;
    for (i32 i = 0; i < np; i++) {
        f64 fin, fout;
        piece_fades(tr, np, i, &fin, &fout);
        for (i32 t = -1; t < m.track_count && t < MEDIA_MAX_TRACKS && a.item_count < EDIT_MAX_ITEMS; t++) {
            if (t >= 0 && t < first) continue;
            EditItem it = {};
            it.start = at;
            it.from = pc[i].from;
            it.to = pc[i].to;
            it.fade_in = (f32)fin;
            it.fade_out = (f32)fout;
            it.cross = tr.into[i] == TRANS_CROSS ? (f32)tr.len[i] : 0;
            it.id = id++;
            it.link = (u16)(i + 1);
            it.track = (u8)(t + 1);
            a.items[a.item_count++] = it;
            if (t < 0) {
                for (i32 k = 0; k < e->key_count; k++) kt[k] = e->keys[k].t, ke[k] = e->keys[k].ease;
                span_keys(&a, it.id, IKEY_ZOOM, it.from, it.to, kt, ke, e->key_count, 1,
                          [&](f64 s, f64 *v, f64 *x, f64 *y) { zoom_keys_at(e->keys, e->key_count, s, v, x, y); });
                for (i32 c = 0; c < EDIT_COLORS; c++) {
                    const VolKey *ck = e->color[c];
                    i32 nc = e->color_count[c];
                    for (i32 k = 0; k < nc; k++) kt[k] = ck[k].t, ke[k] = ck[k].ease;
                    span_keys(&a, it.id, (u8)(IKEY_COLOR + c), it.from, it.to, kt, ke, nc, 1,
                              [&](f64 s, f64 *v, f64 *x, f64 *y) { *v = level_at(ck, nc, 1, s), *x = *y = 0; });
                }
            } else {
                // The track's keys and the mix's, merged in time; at the same time, the track's ease
                const VolKey *tk = e->vol[t], *mk = e->vol[EDIT_MASTER];
                i32 nt = e->vol_count[t], nm = e->vol_count[EDIT_MASTER], n = 0, p = 0, q = 0;
                while (p < nt || q < nm) {
                    bool take_t = q >= nm || (p < nt && tk[p].t <= mk[q].t + 0.0005);
                    const VolKey &k = take_t ? tk[p] : mk[q];
                    if (take_t && q < nm && fabs(tk[p].t - mk[q].t) <= 0.0005) q++;
                    if (take_t) p++;
                    else q++;
                    kt[n] = k.t, ke[n] = k.ease, n++;
                }
                span_keys(&a, it.id, IKEY_VOLUME, it.from, it.to, kt, ke, n, 1, [&](f64 s, f64 *v, f64 *x, f64 *y) {
                    f64 g = vol_at(*e, t, s) * vol_at(*e, EDIT_MASTER, s);
                    *v = g > 2 ? 2 : g, *x = *y = 0;
                });
            }
        }
        if (m.cam_w > 0 && a.item_count < EDIT_MAX_ITEMS) {
            EditItem it = {};
            it.start = at;
            it.from = pc[i].from;
            it.to = pc[i].to;
            it.fade_in = (f32)fin;
            it.fade_out = (f32)fout;
            it.id = id++;
            it.link = (u16)(i + 1);
            it.track = EDIT_CAM_TRACK;
            it.cam_w = CAM_DEFAULT_W;
            cam_corner(&it, CAM_BOTTOM_RIGHT, m.width, m.height, m.cam_w, m.cam_h);
            a.items[a.item_count++] = it;
        }
        at += pc[i].to - pc[i].from;
    }
    for (i32 t = 0; t < MEDIA_MAX_TRACKS; t++) a.muted[t] = e->muted[t] || e->muted[EDIT_MASTER];
    memcpy(a.layer_on, e->layer_on, sizeof a.layer_on);
    a.layer_on_count = e->layer_on_count;
    *e = a;
}

// Advanced to Simple, as near as Simple can say it: the picture's items become the pieces in their order (gaps
// closed up), their crossfades and fades the transitions at the cuts, and each kind of key the keys of all the
// items on its track, merged in time. Anything else is lost.
static void edit_to_simple(EditRecord *e, const MediaInfo &m)
{
    if (e->mode != EDIT_ADVANCED) return;
    static EditRecord s;
    s = {};
    i32 idx[EDIT_MAX_ITEMS], n = track_items(*e, 0, idx);
    EditPiece p[EDIT_MAX_PIECES];
    i32 np = 0;
    for (i32 k = 0; k < n && np < EDIT_MAX_PIECES; k++) {
        const EditItem &it = e->items[idx[k]];
        EditPiece q = {it.from, it.to};
        if (k) {
            const EditItem &prev = e->items[idx[k - 1]];
            if (it.cross > 0) q.trans = TRANS_CROSS, q.trans_len = it.cross;
            else if (prev.fade_out > 0 || it.fade_in > 0) q.trans = TRANS_FADE, q.trans_len = prev.fade_out + it.fade_in;
        }
        p[np++] = q;
    }
    if (np) {
        s.fade_in = e->items[idx[0]].fade_in;
        s.fade_out = e->items[idx[n - 1]].fade_out;
        pieces_store(&s, p, np, m.duration);
    }
    // Every key of one kind on the items of a track, by time, one per moment
    static ItemKey all[EDIT_MAX_ITEM_KEYS];
    auto merged = [&](i32 track, i32 what, auto put) {
        i32 ids[EDIT_MAX_ITEMS], ni = track_items(*e, track, ids), na = 0;
        for (i32 i = 0; i < ni; i++) {
            i32 first, c = ikey_range(*e, e->items[ids[i]].id, what, &first);
            for (i32 k = 0; k < c; k++) {
                const ItemKey &q = e->ikeys[first + k];
                i32 at = na++;
                while (at > 0 && all[at - 1].t > q.t) {
                    all[at] = all[at - 1];
                    at--;
                }
                all[at] = q;
            }
        }
        for (i32 k = 0; k < na; k++)
            if (!k || all[k].t - all[k - 1].t > 0.0005) put(all[k]);
    };
    merged(0, IKEY_ZOOM, [&](const ItemKey &q) {
        if (s.key_count < EDIT_MAX_KEYS) s.keys[s.key_count++] = {q.t, q.v, q.x, q.y, q.ease};
    });
    for (i32 c = 0; c < EDIT_COLORS; c++)
        merged(0, IKEY_COLOR + c, [&](const ItemKey &q) {
            if (s.color_count[c] < EDIT_MAX_VOL_KEYS) s.color[c][s.color_count[c]++] = {q.t, (f32)q.v, q.ease};
        });
    for (i32 t = 0; t < m.track_count && t < MEDIA_MAX_TRACKS; t++) {
        merged(t + 1, IKEY_VOLUME, [&](const ItemKey &q) {
            if (s.vol_count[t] < EDIT_MAX_VOL_KEYS) s.vol[t][s.vol_count[t]++] = {q.t, (f32)q.v, q.ease};
        });
        s.muted[t] = e->muted[t];
    }
    memcpy(s.layer_on, e->layer_on, sizeof s.layer_on);
    s.layer_on_count = e->layer_on_count;
    *e = s;
}

// Whether two Advanced edits play the same: the same items on each track (place, span and transitions as they
// play), linked the same way, the webcam in the same place, and the same zoom, colour and volume through each.
static bool adv_same(const EditRecord &a, const EditRecord &b, const MediaInfo &m)
{
    if (a.item_count != b.item_count) return false;
    f64 dur = m.duration;
    static u16 ab[65536]; // a's link to b's
    memset(ab, 0, sizeof ab);
    for (i32 t = 0; t < MEDIA_MAX_TRACKS; t++)
        if (a.muted[t] != b.muted[t]) return false;
    for (i32 tr = 0; tr <= EDIT_CAM_TRACK; tr++) {
        i32 ia[EDIT_MAX_ITEMS], ib[EDIT_MAX_ITEMS];
        i32 n = track_items(a, tr, ia);
        if (track_items(b, tr, ib) != n) return false;
        ItemFades fa[EDIT_MAX_ITEMS], fb[EDIT_MAX_ITEMS];
        track_fades(a, dur, ia, n, fa);
        track_fades(b, dur, ib, n, fb);
        for (i32 k = 0; k < n; k++) {
            const EditItem &x = a.items[ia[k]], &y = b.items[ib[k]];
            if (fabs(x.start - y.start) > 0.001 || fabs(x.from - y.from) > 0.001 || fabs(x.to - y.to) > 0.001) return false;
            if (fabs(fa[k].in - fb[k].in) > 0.001 || fabs(fa[k].out - fb[k].out) > 0.001 ||
                fabs(fa[k].cross - fb[k].cross) > 0.001)
                return false;
            if (!x.link != !y.link) return false;
            if (x.link) {
                if (!ab[x.link]) ab[x.link] = y.link;
                else if (ab[x.link] != y.link) return false;
            }
            if (tr == EDIT_CAM_TRACK) {
                if (fabs(x.cam_x - y.cam_x) > 0.001 || fabs(x.cam_y - y.cam_y) > 0.001 || fabs(x.cam_w - y.cam_w) > 0.001)
                    return false;
                continue;
            }
            // The curves, at both edits' keys and at even steps through the item
            for (i32 what = 0; what < IKEY_KINDS; what++) {
                if ((what == IKEY_VOLUME) != (tr > 0)) continue;
                static f64 at[2 * EDIT_MAX_ITEM_KEYS + 17];
                i32 na = 0;
                for (i32 s = 0; s <= 16; s++) at[na++] = x.from + (x.to - x.from) * s / 16;
                for (i32 side = 0; side < 2; side++) {
                    const EditRecord &r = side ? b : a;
                    i32 first, c = ikey_range(r, side ? y.id : x.id, what, &first);
                    for (i32 q = 0; q < c; q++)
                        if (r.ikeys[first + q].t > x.from && r.ikeys[first + q].t < x.to) at[na++] = r.ikeys[first + q].t;
                }
                for (i32 s = 0; s < na; s++) {
                    if (what == IKEY_ZOOM) {
                        f64 z1, x1, y1, z2, x2, y2;
                        item_zoom_at(a, x.id, at[s], &z1, &x1, &y1);
                        item_zoom_at(b, y.id, at[s], &z2, &x2, &y2);
                        if (fabs(z1 - z2) > 0.002) return false;
                        if (z1 > 1.001 && (fabs(x1 - x2) > 0.002 || fabs(y1 - y2) > 0.002)) return false;
                    } else if (fabs(item_level_at(a, x.id, what, at[s]) - item_level_at(b, y.id, what, at[s])) > 0.002)
                        return false;
                }
            }
        }
    }
    return true;
}

// Whether going back to Simple keeps an Advanced edit as it is: to Simple and back again plays the same.
static bool edit_round_trips(const EditRecord &e, const MediaInfo &m)
{
    if (e.mode != EDIT_ADVANCED) return true;
    static EditRecord c;
    c = e;
    edit_to_simple(&c, m);
    edit_to_advanced(&c, m);
    return adv_same(e, c, m);
}

// One of a keyframe's values (0 z, 1 x, 2 y) of keys[0..n) at time `t` (an ffmpeg expression), eased between keys.
static void smooth_expr(SaveWork *w, const ZoomKey *keys, i32 n, i32 field, const char *t)
{
    auto val = [&](i32 k) { return field == 0 ? keys[k].z : field == 1 ? keys[k].x : keys[k].y; };
    for (i32 k = 0; k + 1 < n; k++) {
        f64 ta = keys[k].t, tb = keys[k + 1].t, a = val(k), b = val(k + 1);
        f64 span = tb - ta > 0.001 ? tb - ta : 0.001;
        char u[160], c[560];
        snprintf(u, sizeof u, "clip((%s-%.4f)/%.4f,0,1)", t, ta, span);
        if (ease_expr(keys[k].ease, keys[k + 1].ease, u, c, sizeof c))
            graph_add(w, "if(lt(%s,%.4f),(%.5f+(%.5f)*(%s)),", t, tb, a, b - a, c);
        else graph_add(w, "if(lt(%s,%.4f),%.5f,", t, tb, a);
    }
    graph_add(w, "%.5f", val(n - 1));
    for (i32 k = 0; k + 1 < n; k++) graph_add(w, ")");
}

// A volume filter for a track (or the mix at EDIT_MASTER) cut from `start` seconds: a plain level, or a ramp
// between its keys evaluated every frame (ffmpeg's t starts at 0 at the cut).
// A level's keys (n > 0) as an expression of the time `t`, each value v written as v * mul + add.
static void level_expr(SaveWork *w, const VolKey *k, i32 n, const char *t, f64 mul, f64 add)
{
    graph_add(w, "if(lt(%s,%.4f),%.4f,", t, k[0].t, k[0].v * mul + add);
    for (i32 i = 1; i < n; i++) {
        f64 span = k[i].t - k[i - 1].t, a = k[i - 1].v * mul + add, b = k[i].v * mul + add;
        char u[128], c[480];
        snprintf(u, sizeof u, "clip((%s-%.4f)/%.4f,0,1)", t, k[i - 1].t, span > 0.001 ? span : 0.001);
        if (span < 0.001 || !ease_expr(k[i - 1].ease, k[i].ease, u, c, sizeof c))
            graph_add(w, "if(lt(%s,%.4f),%.4f,", t, k[i].t, span < 0.001 ? b : a);
        else graph_add(w, "if(lt(%s,%.4f),%.4f+(%.4f)*(%s),", t, k[i].t, a, b - a, c);
    }
    graph_add(w, "%.4f", k[n - 1].v * mul + add);
    for (i32 i = 0; i < n; i++) graph_add(w, ")");
}

static void vol_filter(SaveWork *w, const EditRecord &e, i32 track, f64 start)
{
    i32 n = e.vol_count[track];
    if (!n) {
        graph_add(w, "volume=%.4f", 1.0 + e.boost[track]);
        return;
    }
    char t[48];
    snprintf(t, sizeof t, "(t+%.4f)", start);
    graph_add(w, "volume='");
    level_expr(w, e.vol[track], n, t, 1, 0);
    graph_add(w, "':eval=frame");
}

// The colour as an eq filter, each value (keys k[c][0..n[c]), none = as recorded) a plain number or an expression of
// the frame's time, for input cut from `start` seconds. eq works on planar YUV, so the picture is put in that first.
static void color_filter(SaveWork *w, const VolKey *const *k, const i32 *n, f64 fps, f64 start)
{
    static const char *const names[EDIT_COLORS] = {"brightness", "contrast", "saturation"};
    char t[64];
    snprintf(t, sizeof t, "(n/%.4f+%.4f)", fps > 1 ? fps : 30, start);
    graph_add(w, "format=yuv420p,eq=");
    for (i32 c = 0; c < EDIT_COLORS; c++) {
        graph_add(w, "%s%s=", c ? ":" : "", names[c]);
        if (!n[c]) {
            graph_add(w, "%.4f", color_eq(c, 1));
            continue;
        }
        graph_add(w, "'");
        if (c == COLOR_BRIGHTNESS) level_expr(w, k[c], n[c], t, EQ_BRIGHTNESS, -EQ_BRIGHTNESS);
        else level_expr(w, k[c], n[c], t, 1, 0);
        graph_add(w, "'");
    }
    graph_add(w, ":eval=frame,");
}

// Joins the pieces cut out of the input: the video's [v<i>] into [v] (stream -1), the webcam's [k<i>] into [cam]
// (stream -2), or audio stream s's [e<s>_<i>] into [o<s>]. A crossfade overlaps the two pieces by its length (xfade,
// acrossfade); anything else follows on.
static void seq_join(SaveWork *w, const Transitions &tr, const f64 *sa, const f64 *sb, i32 np, i32 s)
{
    bool audio = s >= 0;
    const char *v = s == -2 ? "k" : "v";
    auto piece = [&](i32 i) {
        if (audio) graph_add(w, "[e%d_%d]", s, i);
        else graph_add(w, "[%s%d]", v, i);
    };
    auto result = [&]() {
        if (audio) graph_add(w, "[o%d];\n", s);
        else graph_add(w, s == -2 ? "[cam];\n" : "[v];\n");
    };
    bool cross = false;
    for (i32 i = 1; i < np; i++) cross |= tr.into[i] == TRANS_CROSS;
    if (!cross) {
        for (i32 i = 0; i < np; i++) piece(i);
        if (np == 1) graph_add(w, audio ? "anull" : "null");
        else graph_add(w, "concat=n=%d:v=%d:a=%d", np, audio ? 0 : 1, audio ? 1 : 0);
        result();
        return;
    }
    f64 len = sb[0] - sa[0]; // the joined length so far
    for (i32 i = 1; i < np; i++) {
        if (i == 1) piece(0);
        else if (audio) graph_add(w, "[ja%d_%d]", s, i - 1);
        else graph_add(w, "[j%s%d]", v, i - 1);
        piece(i);
        f64 l = tr.len[i];
        if (tr.into[i] == TRANS_CROSS) {
            if (audio) graph_add(w, "acrossfade=d=%.4f:c1=tri:c2=tri", l);
            else graph_add(w, "xfade=transition=fade:duration=%.4f:offset=%.4f", l, len - l);
            len += sb[i] - sa[i] - l;
        } else {
            graph_add(w, "concat=n=2:v=%d:a=%d", audio ? 0 : 1, audio ? 1 : 0);
            len += sb[i] - sa[i];
        }
        if (i == np - 1) result();
        else if (audio) graph_add(w, "[ja%d_%d];\n", s, i);
        else graph_add(w, "[j%s%d];\n", v, i);
    }
}

// The zoom (keys[0..n)) as a perspective filter that crops the view and stretches it to the whole frame, each frame,
// for input cut from `start` seconds.
static void zoom_filter(SaveWork *w, const ZoomKey *keys, i32 n, f64 fps, f64 start)
{
    char t[64];
    snprintf(t, sizeof t, "(in/%.4f+%.4f)", fps > 1 ? fps : 30, start);
    // The view's top-left corner, kept inside the picture: x = clip(cx*W - W/(2z), 0, W - W/z).
    auto z = [&]() { graph_add(w, "max(1,"); smooth_expr(w, keys, n, 0, t); graph_add(w, ")"); };
    auto corner = [&](const char *dim, i32 field, bool far_edge) {
        graph_add(w, "clip(");
        smooth_expr(w, keys, n, field, t);
        graph_add(w, "*%s-%s/(2*", dim, dim);
        z();
        graph_add(w, "),0,%s-%s/", dim, dim);
        z();
        graph_add(w, ")");
        if (far_edge) { graph_add(w, "+%s/", dim); z(); }
    };
    graph_add(w, "perspective=");
    for (i32 c = 0; c < 4; c++) {
        bool right = c & 1, down = c & 2;
        graph_add(w, "%sx%d='", c ? ":" : "", c);
        corner("W", 1, right);
        graph_add(w, "':y%d='", c);
        corner("H", 2, down);
        graph_add(w, "'");
    }
    graph_add(w, ":interpolation=linear:eval=frame,");
}

// The audio of a share, or Keep's rebuilt Mix, as [a], for input cut from `start` seconds and `len` long. With
// nothing heard it's silence of that length: a silence without one goes on for ever, and the export with it. Returns
// false if the file has no audio.
static bool edit_audio_graph(SaveWork *w, const EditJob &j, f64 start, f64 len)
{
    const MediaInfo &m = j.info;
    if (m.track_count <= 0) return false;
    if (!edit_audio_touched(j.edit, m)) {
        graph_add(w, "[0:a:0]anull[a];\n");
        return true;
    }
    i32 first = edit_has_mix(m) ? 1 : 0, n = 0;
    auto heard = [&](i32 t) { return !j.edit.muted[EDIT_MASTER] && !j.edit.muted[t] && !track_is_spare(m, t); };
    for (i32 t = first; t < m.track_count && t < MEDIA_MAX_TRACKS; t++) {
        if (!heard(t)) continue;
        graph_add(w, "[0:a:%d]", t);
        vol_filter(w, j.edit, t, start);
        graph_add(w, ",aformat=sample_fmts=fltp:sample_rates=48000:channel_layouts=stereo[s%d];\n", n);
        n++;
    }
    if (!n) {
        graph_add(w, "anullsrc=r=48000:cl=stereo,atrim=duration=%.4f[a];\n", len);
        return true;
    }
    for (i32 i = 0; i < n; i++) graph_add(w, "[s%d]", i);
    // The whole mix's volume goes on after the tracks are mixed, before the limiter.
    if (n > 1) graph_add(w, "amix=inputs=%d:normalize=0:dropout_transition=0,", n);
    else graph_add(w, "anull,");
    vol_filter(w, j.edit, EDIT_MASTER, start);
    graph_add(w, ",alimiter=limit=0.98:level=0[a];\n");
    return true;
}

// An Advanced edit's graph, for input cut from `from` seconds. Each track's items are cut out of the input (with half
// of any crossfade past each end), zoomed and coloured or set to their volume, faded, and joined with black or
// silence between them and up to the sequence's end. The picture then goes through `post` (filters, each ending in a
// comma) into [v], with the webcam's items laid over it first when the file has a webcam (cam_graph). The sound is
// written as [o<s>]: the mix of the unmuted tracks first, then for Keep (`tracks`)
// every track as edited; streams[s] is -1 for the mix, else the file's track. Returns how many.
// The webcam's items over the picture `v` (a label, changed to the result's): each cut from the file's webcam stream
// read from `from`, sized and placed as the item says, faded by its alpha, and laid over from its start until it
// ends. Nothing without a webcam.
static void cam_graph(SaveWork *w, const EditRecord &e, const MediaInfo &m, f64 from, f64 fps, char (&v)[24])
{
    i32 idx[EDIT_MAX_ITEMS], n = m.cam_w > 0 ? track_items(e, EDIT_CAM_TRACK, idx) : 0;
    if (!n) return;
    ItemFades fd[EDIT_MAX_ITEMS];
    track_fades(e, m.duration, idx, n, fd);
    graph_add(w, "[0:v:1]split=%d", n);
    for (i32 k = 0; k < n; k++) graph_add(w, "[cm%d]", k);
    graph_add(w, ";\n");
    for (i32 k = 0; k < n; k++) {
        const EditItem &it = e.items[idx[k]];
        CamRect r = cam_rect(it, m.width, m.height, m.cam_w, m.cam_h);
        graph_add(w, "[cm%d]trim=start=%.4f:end=%.4f,setpts=PTS-STARTPTS,fps=%.4f,scale=%d:%d,setsar=1,format=yuva420p", k,
                  it.from - from, it.to - from, fps, r.w, r.h);
        if (fd[k].in > 0) graph_add(w, ",fade=t=in:st=0:d=%.4f:alpha=1", fd[k].in);
        if (fd[k].out > 0) graph_add(w, ",fade=t=out:st=%.4f:d=%.4f:alpha=1", it.to - it.from - fd[k].out, fd[k].out);
        graph_add(w, ",settb=AVTB,setpts=PTS+%.4f/TB[cq%d];\n", it.start, k);
        graph_add(w, "%s[cq%d]overlay=x=%d:y=%d:eof_action=pass:repeatlast=0[cv%d];\n", v, k, r.x, r.y, k);
        snprintf(v, sizeof v, "[cv%d]", k);
    }
}

static i32 adv_graph(SaveWork *w, const EditJob &j, f64 from, const char *post, const char *vfmt, bool tracks,
                     i32 *streams)
{
    const EditRecord &e = j.edit;
    const MediaInfo &m = j.info;
    f64 dur = m.duration, len = adv_len(e), fps = m.fps > 1 ? m.fps : 30;
    static const char *const AFMT = "aformat=sample_fmts=fltp:sample_rates=48000:channel_layouts=stereo";
    static struct Keys {
        VolKey  lv[EDIT_MAX_ITEM_KEYS], cks[EDIT_COLORS][EDIT_MAX_ITEM_KEYS];
        ZoomKey zk[EDIT_MAX_ITEM_KEYS];
    } keys[SAVE_LANES];
    auto &[lv, cks, zk] = keys[save_lane(w)];
    // Track tr (0 the picture) from input `src`, its result's label put in `out`.
    auto track = [&](i32 tr, const char *src, char (&out)[24]) {
        bool audio = tr > 0;
        const char *a = audio ? "a" : "";
        i32 idx[EDIT_MAX_ITEMS], n = track_items(e, tr, idx);
        ItemFades fd[EDIT_MAX_ITEMS];
        track_fades(e, dur, idx, n, fd);
        if (n) {
            graph_add(w, "%s%ssplit=%d", src, a, n);
            for (i32 k = 0; k < n; k++) graph_add(w, "[c%d_%d]", tr, k);
            graph_add(w, ";\n");
        }
        f64 joined = 0;
        i32 joins = 0, gaps = 0;
        out[0] = 0;
        auto join = [&](const char *next, f64 next_len, f64 cross) {
            if (!out[0]) {
                snprintf(out, sizeof out, "%s", next);
                joined = next_len;
                return;
            }
            char lab[24];
            snprintf(lab, sizeof lab, "[j%d_%d]", tr, joins++);
            if (cross > 0 && audio) graph_add(w, "%s%sacrossfade=d=%.4f:c1=tri:c2=tri%s;\n", out, next, cross, lab);
            else if (cross > 0)
                graph_add(w, "%s%sxfade=transition=fade:duration=%.4f:offset=%.4f%s;\n", out, next, cross, joined - cross, lab);
            else graph_add(w, "%s%sconcat=n=2:v=%d:a=%d%s;\n", out, next, audio ? 0 : 1, audio ? 1 : 0, lab);
            joined += next_len - cross;
            snprintf(out, sizeof out, "%s", lab);
        };
        auto gap = [&](f64 d) {
            char g[24];
            snprintf(g, sizeof g, "[g%d_%d]", tr, gaps++);
            if (audio) graph_add(w, "anullsrc=r=48000:cl=stereo,atrim=duration=%.4f,%s%s;\n", d, AFMT, g);
            else
                graph_add(w, "color=c=black:s=%dx%d:r=%.4f:d=%.4f,format=yuv420p,setsar=1,settb=AVTB%s;\n", m.width,
                          m.height, fps, d, g);
            join(g, d, 0);
        };
        for (i32 k = 0; k < n; k++) {
            const EditItem &it = e.items[idx[k]];
            f64 sa = it.from - fd[k].cross / 2, sb = it.to + (k + 1 < n ? fd[k + 1].cross / 2 : 0);
            graph_add(w, "[c%d_%d]%strim=start=%.4f:end=%.4f,%ssetpts=PTS-STARTPTS,", tr, k, a, sa - from, sb - from, a);
            if (!audio) {
                i32 nz = item_zooms(e, it.id, zk);
                bool zoomed = false, colored = false;
                for (i32 q = 0; q < nz; q++) zoomed |= zk[q].z > 1.001;
                if (zoomed) zoom_filter(w, zk, nz, fps, sa);
                const VolKey *ck[EDIT_COLORS];
                i32 nc[EDIT_COLORS];
                for (i32 c = 0; c < EDIT_COLORS; c++) {
                    nc[c] = item_levels(e, it.id, IKEY_COLOR + c, cks[c]);
                    ck[c] = cks[c];
                    for (i32 q = 0; q < nc[c]; q++) colored |= fabs(cks[c][q].v - 1) > 0.001;
                }
                if (colored) color_filter(w, ck, nc, fps, sa);
                graph_add(w, "format=yuv420p,setsar=1,fps=%.4f,settb=AVTB", fps);
            } else {
                i32 nl = item_levels(e, it.id, IKEY_VOLUME, lv);
                if (nl) {
                    char t[48];
                    snprintf(t, sizeof t, "(t+%.4f)", sa);
                    graph_add(w, "volume='");
                    level_expr(w, lv, nl, t, 1, 0);
                    graph_add(w, "':eval=frame,");
                }
                graph_add(w, "%s", AFMT);
            }
            if (fd[k].in > 0) graph_add(w, ",%sfade=t=in:st=0:d=%.4f", a, fd[k].in);
            if (fd[k].out > 0) graph_add(w, ",%sfade=t=out:st=%.4f:d=%.4f", a, sb - sa - fd[k].out, fd[k].out);
            char p[24];
            snprintf(p, sizeof p, "[p%d_%d]", tr, k);
            graph_add(w, "%s;\n", p);
            if (!fd[k].cross && it.start > joined + 0.0005) gap(it.start - joined);
            join(p, sb - sa, fd[k].cross);
        }
        if (len > joined + 0.0005) gap(len - joined);
    };
    char v[24];
    track(0, "[0:v]", v);
    cam_graph(w, e, m, from, fps, v);
    graph_add(w, "%s%sformat=%s[v];\n", v, post, vfmt);
    if (m.track_count <= 0) return 0;
    // The tracks: in the mix when unmuted and with something on them, and each written alone for Keep
    i32 first = edit_has_mix(m) ? 1 : 0, mixed[MEDIA_MAX_TRACKS], nm = 0, ns = 1;
    char lab[MEDIA_MAX_TRACKS][24];
    streams[0] = -1;
    for (i32 t = first; t < m.track_count && t < MEDIA_MAX_TRACKS; t++) {
        i32 idx[EDIT_MAX_ITEMS];
        bool in_mix = !e.muted[t] && !track_is_spare(m, t) && track_items(e, t + 1, idx) > 0;
        if (!in_mix && !tracks) continue;
        char src[24];
        snprintf(src, sizeof src, "[0:a:%d]", t);
        track(t + 1, src, lab[t]);
        if (in_mix && tracks) {
            graph_add(w, "%sasplit=2[o%d][x%d];\n", lab[t], ns, t);
            snprintf(lab[t], sizeof lab[t], "[x%d]", t);
        } else if (tracks) graph_add(w, "%sanull[o%d];\n", lab[t], ns);
        if (tracks) streams[ns++] = t;
        if (in_mix) mixed[nm++] = t;
    }
    if (!nm) graph_add(w, "anullsrc=r=48000:cl=stereo,atrim=duration=%.4f,%s[o0];\n", len, AFMT);
    else {
        for (i32 i = 0; i < nm; i++) graph_add(w, "%s", lab[mixed[i]]);
        if (nm > 1) graph_add(w, "amix=inputs=%d:normalize=0:dropout_transition=0,", nm);
        graph_add(w, "alimiter=limit=0.98:level=0[o0];\n");
    }
    return ns;
}

// Share's sizes. A file is aimed 3% under the size it must fit, as the encoder lands a little either side of the
// bitrate asked for, with ~2% more for the mp4 container. Sizes the player sets are in MiB, which is what Discord
// means by MB.
enum { SHARE_MIN_VIDEO_KBPS = 80, SHARE_ATTEMPTS = 4, SHARE_AUDIO_KBPS = 128 };
static const f64 SHARE_MIB = 1024.0 * 1024.0, SHARE_MARGIN = 0.03;

// The video bitrate a clip needs to look right, in kbit/s, from a bitrate table (share_kbps; SHARE_KBPS_DEFAULT
// is YouTube's recommended upload bitrates): along the pixel count between its rows (16:9 pictures of their
// heights) and in proportion to it below 360p and above 2160p. Up to 30 fps the 30 fps column, from 60 the 60 fps
// one and in proportion to the frame rate above 60, in between along the frame rate. An unknown picture counts as
// 1080p, an unknown frame rate as 60.
static f64 share_reco_kbps_in(const i32 (*table)[2], i32 w, i32 h, f64 fps)
{
    f64 px[6];
    for (i32 i = 0; i < 6; i++) px[i] = SHARE_KBPS_HEIGHTS[i] * SHARE_KBPS_HEIGHTS[i] * 16.0 / 9;
    f64 p = w > 0 && h > 0 ? (f64)w * h : px[3];
    auto column = [&](i32 c) {
        if (p <= px[0]) return table[0][c] * p / px[0];
        if (p >= px[5]) return table[5][c] * p / px[5];
        i32 i = 0;
        while (p > px[i + 1]) i++;
        return table[i][c] + (table[i + 1][c] - table[i][c]) * (p - px[i]) / (px[i + 1] - px[i]);
    };
    if (fps <= 0) fps = 60;
    if (fps <= 30) return column(0);
    if (fps >= 60) return column(1) * fps / 60;
    return column(0) + (column(1) - column(0)) * (fps - 30) / 30;
}

static f64 share_reco_kbps(i32 w, i32 h, f64 fps)
{
    const Config &c = g_app.config;
    return share_reco_kbps_in(c.share_kbps_custom ? c.share_kbps : SHARE_KBPS_DEFAULT, w, h, fps);
}

// Options' line under Lower quality to fit: the lowest video bitrate, in kbit/s, a w x h clip at `fps` may be made
// at with `min_quality` (a percent, as share_min_quality).
static f64 share_lowest_kbps(i32 w, i32 h, f64 fps, i32 min_quality)
{
    return share_reco_kbps(w, h, fps) * min_quality / 100;
}

// Options' table: sets one cell (row of SHARE_KBPS_HEIGHTS, the 60 fps column when `high`), kept to 100 kbit/s to
// 500 Mbit/s. The caller saves the settings.
static void share_kbps_set(i32 row, bool high, i32 kbps)
{
    if (row < 0 || row >= 6) return;
    g_app.config.share_kbps[row][high] = kbps < 100 ? 100 : kbps > 500000 ? 500000 : kbps;
}

// Options' Reset: the table back to SHARE_KBPS_DEFAULT. The caller saves the settings.
static void share_kbps_reset() { memcpy(g_app.config.share_kbps, SHARE_KBPS_DEFAULT, sizeof g_app.config.share_kbps); }

// Whether the table is as it started (Reset has nothing to do).
static bool share_kbps_is_default()
{
    return !memcmp(g_app.config.share_kbps, SHARE_KBPS_DEFAULT, sizeof SHARE_KBPS_DEFAULT);
}

// A clip's recommended size: what it needs to look right, `seconds` long, with 128 kbit/s of sound when it has any.
static i64 share_reco_bytes(f64 seconds, i32 w, i32 h, f64 fps, bool audio)
{
    return (i64)((share_reco_kbps(w, h, fps) + (audio ? SHARE_AUDIO_KBPS : 0)) * 125 * (seconds > 0 ? seconds : 0));
}

// The bitrates for a copy `seconds` long with `audio` sound streams, aimed at `aim` bytes and never over `limit` (0 =
// no limit). Each sound stream gets a tier by the bitrate there is, the video the rest, never more than the source's
// own (`src_video_kbps`, 0 = unknown), which would only make a bigger file. False when even the lowest video bitrate
// doesn't fit.
struct ShareRate {
    i32 video_kbps, audio_kbps; // audio_kbps for each sound stream
    i64 ceiling; // what a made file must come in under, 0 = anything
    bool capped; // held to the source's own bitrate
};
static bool share_rate(f64 seconds, i32 audio, i64 aim, i64 limit, f64 src_video_kbps, ShareRate *out)
{
    *out = {};
    out->ceiling = limit > 0 ? (i64)(limit * (1 - SHARE_MARGIN)) : 0;
    if (out->ceiling && aim > out->ceiling) aim = out->ceiling;
    f64 total = aim * 8 * 0.98 / 1000 / (seconds > 0.1 ? seconds : 0.1);
    out->audio_kbps = !audio ? 0 : total >= 600 ? SHARE_AUDIO_KBPS : total >= 250 ? 96 : 64;
    f64 video = total - out->audio_kbps * (audio > 0 ? audio : 0);
    if (video > 200000) video = 200000;
    out->capped = src_video_kbps > 0 && video > src_video_kbps;
    if (out->capped) video = ceil(src_video_kbps);
    out->video_kbps = (i32)video;
    return out->capped || out->video_kbps >= SHARE_MIN_VIDEO_KBPS;
}

// Output `o` as H.264 from `vendor`'s encoder: at `kbps`, or at a constant quality when 0. Every re-encode gets a
// keyframe every SEGMENT_SECS, as the buffer has, so its clips seek and scrub as quickly as a stream copy. `fast`
// (a Share squeezed under its max size, a link card's small copy) takes NVENC's fastest preset in one pass: about
// twice as fast as p6 with two.
static void edit_encoder(MediaOut *o, u8 vendor, i32 kbps, bool fast)
{
    char *opts = o->opts;
    i32 cap = sizeof o->opts;
    str_set(o->encoder, encoder_name(vendor, "h264"));
    o->key_secs = SEGMENT_SECS;
    switch (vendor) {
    case VENDOR_NVENC:
        // For a size, constant bitrate with a one-second buffer: Compress for Discord measured it landing 0-2% over
        // what's asked at 1440p60, where variable bitrate landed anywhere from 21% under to 58% over.
        if (kbps && fast)
            snprintf(opts, cap, "preset=p1 tune=hq rc=cbr b=%dk maxrate=%dk bufsize=%dk", kbps, kbps, kbps);
        else if (kbps)
            snprintf(opts, cap, "preset=p6 tune=hq multipass=fullres rc=cbr b=%dk maxrate=%dk bufsize=%dk", kbps, kbps,
                     kbps);
        else snprintf(opts, cap, "preset=p5 rc=vbr cq=19 b=0");
        return;
    case VENDOR_AMF: snprintf(opts, cap, kbps ? "quality=quality rc=vbr_peak" : "quality=quality rc=cqp qp_i=19 qp_p=19"); break;
    case VENDOR_QSV: snprintf(opts, cap, kbps ? "preset=slower" : "preset=slower global_quality=19"); break;
    default: snprintf(opts, cap, kbps ? "preset=medium" : "preset=medium crf=19"); break;
    }
    if (kbps) {
        size_t l = strlen(opts);
        snprintf(opts + l, cap - l, " b=%dk maxrate=%dk bufsize=%dk", kbps, kbps * 3 / 2, kbps * 2);
    }
}

// Encoder options as media.cpp takes them ("preset=p5 rc=vbr"); false when one has a space or no value, or they
// don't fit in `cap`.
static bool enc_opts_text(const EncOpts &e, char *out, i32 cap)
{
    i32 len = 0;
    out[0] = 0;
    for (i32 i = 0; i < e.n; i++) {
        if (!e.o[i].v[0] || strchr(e.o[i].v, ' ')) return false;
        i32 n = snprintf(out + len, cap - len, "%s%s=%s", len ? " " : "", e.o[i].k, e.o[i].v);
        if (n < 0 || n >= cap - len) return false;
        len += n;
    }
    return true;
}

// A sound stream of an edit: `src` (a graph output, or an input stream) as AAC at `kbps` and 48 kHz, or copied
// when kbps is 0.
static void edit_audio_out(MediaJob *mj, const char *src, i32 kbps, const char *title, bool is_default)
{
    MediaOut *o = media_add_output(mj, src, kbps == 0);
    if (!o) return;
    if (kbps) {
        str_set(o->encoder, "aac");
        snprintf(o->opts, sizeof o->opts, "b=%dk", kbps);
        o->rate = 48000;
    }
    if (title) str_set(o->title, title);
    o->is_default = is_default;
}

// The picture size a w x h video is scaled down to so it's at most `max_h` tall and `max_w` wide (0 = any width), both
// even; 0 x 0 when it fits already. Chat apps halve a video wider than 1920.
static void link_fit_size(i32 w, i32 h, i32 max_h, i32 *fw, i32 *fh, i32 max_w = 1920)
{
    *fw = *fh = 0;
    if (w <= 0 || h <= 0 || max_h <= 0) return;
    f64 s = (f64)max_h / h;
    if (max_w > 0 && (f64)max_w / w < s) s = (f64)max_w / w;
    if (s >= 1) return;
    *fw = (i32)(w * s + 0.5) & ~1;
    *fh = (i32)(h * s + 0.5) & ~1;
}

// The end card a preview ends on (EditJob.end_card): its text centred on black, in Segoe UI.
#define END_CARD_TEXT "Continues on the page"
#define END_CARD_FONT "C\\:/Windows/Fonts/segoeui.ttf"
static const f32 END_CARD_S = 1.5f;

// Share and Link's sound starts with a fade in this short: too short to hear as a fade, it keeps the cut into the
// game's sound from ticking, which the loudness raise (loudnorm, often +20 dB and more on a quiet mix) makes heard
#define SHARE_FADE_IN "afade=t=in:d=0.015"

// loudnorm's output made safe to encode: from less than 3 s of digital silence it makes samples that aren't numbers,
// which the encoder refuses. They become silence again; any other sound goes through as it is.
#define SHARE_NUMBERS "aeval='if(lt(abs(val(ch)),10),val(ch),0)':c=same,"

// How loud Share and Link make the mix (loudnorm): integrated loudness in LUFS and the true peak in dBTP, the level
// streaming sites and chat apps play at.
enum { LOUD_LUFS = -14 };
static const f64 LOUD_PEAK = -1.5;

// After a sized copy's attempt made `size` bytes: 0 when it's under `ceiling` (on the last attempt, under `limit`)
// and is kept; 1 to make it again at the lower *video_kbps, by as much as it was over and a little more; -3 when it
// can't get under, with why in `out`. `what` and `id` are for the log.
static i32 share_try_again(i32 *video_kbps, i64 size, i64 ceiling, i64 limit, f64 audio_bytes, u8 vendor, i32 attempt,
                           const char *what, u32 id, char *out, i32 out_cap)
{
    log_line("%s %u: attempt %d made %.2f MB, under %.2f wanted", what, id, attempt + 1, size / SHARE_MIB,
             ceiling / SHARE_MIB);
    if (size <= ceiling) return 0;
    if (attempt == SHARE_ATTEMPTS - 1 && size <= limit) return 0;
    f64 video_made = size - audio_bytes > 1 ? size - audio_bytes : 1;
    f64 room = ceiling - audio_bytes > 1 ? ceiling - audio_bytes : 1;
    i32 next = (i32)floor(*video_kbps * (room / video_made) * (vendor == VENDOR_NVENC ? 0.97 : 0.92));
    if (next >= *video_kbps) next = *video_kbps * 9 / 10;
    if (attempt == SHARE_ATTEMPTS - 1 || next < SHARE_MIN_VIDEO_KBPS) {
        snprintf(out, out_cap, "couldn't get it under %.0f MB: trim it shorter", limit / SHARE_MIB);
        return -3;
    }
    *video_kbps = next;
    return 1;
}

// A Share's or a link's copy of the buffer (save_run): the encoder (the CPU's while the GPU's is busy), the bitrates
// for the job's aim under its limit, never over the footage's own (`src_kbps`), and the picture made smaller to a
// link's max_h and the height asked for (edit.height), from the size of the footage's first segment `seg`. False,
// with why in `out`, when even the lowest bitrate doesn't fit.
static bool copy_plan(SaveWork *w, const Path &seg, f64 seconds, f64 src_kbps, CopyPlan *p, char *out, i32 out_cap)
{
    const SaveRequest &req = w->req;
    const EditJob &j = req.edit;
    *p = {};
    p->vendor = w->cfg.vendor;
    if (p->vendor != VENDOR_CPU) {
        f64 load = w == &g_share_work ? share_lane_load() : gpu_encode_load();
        if (load >= EXPORT_GPU_BUSY) {
            log_line("save %u: the GPU's video encoder is %.0f%% busy, so it's made on the CPU", req.id, load);
            p->vendor = VENDOR_CPU;
        }
    }
    MediaProbe &sp = w->probe;
    char perr[256];
    i32 vw = 0, vh = 0;
    if (media_probe(seg, &sp, perr, sizeof perr))
        for (i32 i = 0; i < sp.stream_count && !vw; i++)
            if (sp.streams[i].type == 'v') {
                vw = sp.streams[i].width, vh = sp.streams[i].height, p->fps = sp.streams[i].fps;
                p->h264 = !strcmp(sp.streams[i].codec, "h264");
            }
    p->w = vw;
    p->h = vh;
    if (req.kind == SAVE_LINK) link_fit_size(vw, vh, j.max_h, &p->fit_w, &p->fit_h);
    if (j.edit.height && j.edit.height < (p->fit_h ? p->fit_h : vh))
        link_fit_size(vw, vh, j.edit.height, &p->fit_w, &p->fit_h, 0);
    p->limit = j.limit_bytes;
    if (j.aim_bytes > 0) {
        ShareRate rate;
        if (!share_rate(seconds + j.end_card, 1, j.aim_bytes, j.limit_bytes, src_kbps - SHARE_AUDIO_KBPS, &rate)) {
            snprintf(out, out_cap, "too long for %.0f MB: trim it shorter",
                     (j.limit_bytes ? j.limit_bytes : j.aim_bytes) / SHARE_MIB);
            return false;
        }
        p->video_kbps = rate.video_kbps;
        p->audio_kbps = rate.audio_kbps;
        p->ceiling = rate.ceiling;
        p->audio_bytes = rate.audio_kbps * 125.0 * seconds;
    }
    log_line("%s %u: from the buffer, %dx%d%s, aiming at %.2f MB, at most %.2f MB: video %d kbps, audio %d kbps",
             req.kind == SAVE_SHARE ? "share" : "link", req.id, p->fit_w ? p->fit_w : vw, p->fit_w ? p->fit_h : vh,
             p->fit_w ? " (made smaller)" : "", j.aim_bytes / SHARE_MIB, j.limit_bytes / SHARE_MIB, p->video_kbps,
             p->audio_kbps);
    return true;
}

// A copy's picture and sound (copy_plan): with `video`, the joined segments' video from `from` to `to` seconds (to <
// 0: all of it), made smaller when planned, then the job's end card when it has one, as [vout]; the Mix made evenly
// loud, as [loud].
static void copy_graph(SaveWork *w, const CopyPlan &p, f64 from, f64 to, bool video)
{
    if (!video) {
        graph_add(w, ";\n[mix]loudnorm=I=%d:TP=%.1f:LRA=11,aresample=48000," SHARE_NUMBERS SHARE_FADE_IN "[loud]",
                  LOUD_LUFS, LOUD_PEAK);
        return;
    }
    const char *fmt = p.vendor == VENDOR_QSV ? "nv12" : "yuv420p";
    f32 card = w->req.edit.end_card;
    i32 cw = p.fit_w ? p.fit_w : p.w, ch = p.fit_w ? p.fit_h : p.h;
    bool end = card > 0 && cw > 0 && ch > 0;
    graph_add(w, ";\n[0:v]");
    if (to >= 0) graph_add(w, "trim=start=%.6f:end=%.6f,setpts=PTS-STARTPTS,", from, to);
    graph_add(w, "format=%s", fmt);
    if (p.fit_w) graph_add(w, ",scale=%d:%d:flags=lanczos", p.fit_w, p.fit_h);
    graph_add(w, end ? ",setsar=1[vpic]" : "[vout]");
    if (end) // as edit_run's: the card after the picture; the sound just ends before it
        graph_add(w, ";\ncolor=c=black:s=%dx%d:r=%.3f:d=%.3f,format=%s,drawtext=fontfile='%s':text='%s'"
                     ":fontcolor=0xd6d9de:fontsize=%d:x=(w-text_w)/2:y=(h-text_h)/2,setsar=1[card];\n"
                     "[vpic][card]concat=n=2:v=1:a=0[vout]",
                  cw, ch, p.fps > 0 ? p.fps : 60.0, card, fmt, END_CARD_FONT, END_CARD_TEXT, ch / 18 > 8 ? ch / 18 : 8);
    graph_add(w, ";\n[mix]loudnorm=I=%d:TP=%.1f:LRA=11,aresample=48000," SHARE_NUMBERS SHARE_FADE_IN "[loud]", LOUD_LUFS,
              LOUD_PEAK);
}

// Where each stretch of the source lands in the output: an Advanced edit's main track items, else the pieces end to
// end. How many.
static i32 edit_spans(const EditJob &j, const EditPiece *pc, i32 np, LayerSpan *spans)
{
    i32 n = 0;
    if (j.edit.mode == EDIT_ADVANCED) {
        i32 idx[EDIT_MAX_ITEMS], count = track_items(j.edit, 0, idx);
        for (i32 k = 0; k < count; k++) {
            const EditItem &it = j.edit.items[idx[k]];
            spans[n++] = {it.from, it.to, it.start};
        }
    } else {
        f64 at = 0;
        for (i32 i = 0; i < np; i++) {
            spans[n++] = {pc[i].from, pc[i].to, at};
            at += pc[i].to - pc[i].from;
        }
    }
    return n;
}

// The layers an edit switches on, for drawing into its render: the clip's own (a Rekodr clip in the save folder), and
// where each stretch of the source plays (the pieces in turn, or the picture's items). False when there are none.
static bool edit_layers(const SaveWork *w, const EditJob &j, const EditPiece *pc, i32 np, LayerSet *set,
                        LayerSpan *spans, i32 *n_spans)
{
    *n_spans = 0;
    *set = {};
    size_t root = wcslen(w->cfg.save_dir.s);
    if (!j.edit.layer_on_count || !root || _wcsnicmp(j.src.s, w->cfg.save_dir.s, root) || j.src.s[root] != L'\\')
        return false;
    wchar_t stem[MAX_PATH];
    const wchar_t *name = wcsrchr(j.src.s, L'\\');
    wcscpy_s(stem, name + 1);
    wchar_t *dot = wcsrchr(stem, L'.');
    if (dot) *dot = 0;
    if (!layers_read(layers_clip_path(w->cfg.save_dir, stem), set)) return false;
    *n_spans = edit_spans(j, pc, np, spans);
    return true;
}

// The output's chapters as ffmetadata at `file`: the source's (the markers it was saved with, and in a session where
// each game starts) and the markers that came after it was saved (its layers file), each where it lands in the
// output; ones cut out go. `p`: the source's probe, or 0. How many were written; 0 = none.
static i32 edit_chapters(const SaveWork *w, const EditJob &j, const MediaProbe *p, const LayerSpan *spans, i32 n_spans,
                         f64 dur, const Path &file, const Path &xmp_file)
{
    static Chapter lane_ch[SAVE_LANES][256];
    Chapter (&ch)[256] = lane_ch[save_lane(w)];
    i32 n = 0;
    char lead[256] = "";
    if (p)
        for (i32 c = 0; c < p->chapter_count; c++) {
            f64 start = p->chapters[c].start;
            const char *title = p->chapters[c].title;
            if (!title[0] || start < 0) continue;
            if (start < 0.0005) str_set(lead, title); // the lead-in before the first marker
            else if (n < COUNT(ch)) // chapters keep no colour
                ch[n].t_us = (i64)llround(start * 1e6), ch[n].colour = 0, str_set(ch[n++].title, title);
        }
    size_t root = wcslen(w->cfg.save_dir.s);
    if (root && !_wcsnicmp(j.src.s, w->cfg.save_dir.s, root) && j.src.s[root] == L'\\') {
        static Marker lane_late[SAVE_LANES][256];
        Marker (&late)[256] = lane_late[save_lane(w)];
        i32 nl = layers_marks_read(layers_video_path(w->cfg.save_dir, j.src), late, COUNT(late));
        for (i32 i = 0; i < nl && n < COUNT(ch); i++)
            if (!marker_local(late[i].detail))
                ch[n].t_us = late[i].t_us, ch[n].colour = late[i].colour,
                str_set(ch[n++].title, late[i].note[0] ? late[i].note : "Marker");
    }
    i32 kept = 0;
    for (i32 i = 0; i < n; i++) {
        f64 t = ch[i].t_us / 1e6;
        for (i32 k = 0; k < n_spans; k++) {
            if (t < spans[k].from || t >= spans[k].to) continue;
            ch[kept] = ch[i];
            ch[kept++].t_us = (i64)llround((spans[k].at + t - spans[k].from) * 1e6);
            break;
        }
    }
    if (!kept) return 0;
    i64 total = (i64)llround(dur * 1e6);
    Piece whole = {0, total, 0};
    static char metas[SAVE_LANES][1 << 17], xmps[SAVE_LANES][1 << 17];
    char (&meta)[1 << 17] = metas[save_lane(w)], (&xmp)[1 << 17] = xmps[save_lane(w)];
    bool with_xmp = w->cfg.dev_xmp_markers;
    i32 written = chapters_text(&whole, 1, total, ch, kept, lead[0] ? lead : "Start", meta, sizeof meta,
                                with_xmp ? xmp : 0, with_xmp ? sizeof xmp : 0);
    FILE *f = written ? _wfopen(file.s, L"wb") : 0;
    if (!f) return 0;
    fwrite(meta, 1, strlen(meta), f);
    fclose(f);
    if (with_xmp && xmp[0] && (f = _wfopen(xmp_file.s, L"wb")) != 0) {
        fwrite(xmp, 1, strlen(xmp), f);
        fclose(f);
    }
    return written;
}

// A path as a filter's quoted option: forward slashes, the drive's colon escaped. False for one that can't be quoted.
static bool filter_path(const Path &p, char *out, i32 cap)
{
    char u[MAX_PATH * 3];
    wide_to_utf8(p.s, u, sizeof u);
    i32 n = 0;
    for (const char *c = u; *c; c++) {
        if (*c == '\'' || n + 3 >= cap) return false;
        if (*c == ':') out[n++] = '\\';
        out[n++] = *c == '\\' ? '/' : *c;
    }
    out[n] = 0;
    return true;
}

static i64 edit_run(SaveWork *w, char *out, i32 out_cap)
{
    const SaveRequest &req = w->req;
    const EditJob &j = req.edit;
    const MediaInfo &m = j.info;
    bool share = req.kind == SAVE_SHARE;
    // A link is played by Discord's player: H.264 and one track of sound. The picture is copied as it is when it's
    // H.264 already and the edit leaves it alone, else made at about the source's quality. The sound is the mix made
    // evenly loud (loudnorm), as for Share (`mixed`); a link with `tracks` keeps every track as Keep does.
    bool link = req.kind == SAVE_LINK, mixed = share || (link && !j.tracks);
    static MediaProbe probes[SAVE_LANES];
    MediaProbe &sp = probes[save_lane(w)];
    char perr[256];
    bool probed = export_probe(j.src, &sp, perr, sizeof perr);
    char vcodec[16] = {}, acodec[16] = {};
    for (i32 i = 0; probed && i < sp.stream_count; i++) {
        const MediaStreamInfo &s = sp.streams[i];
        if (s.type == 'v' && !s.cover && !vcodec[0]) str_set(vcodec, s.codec);
        else if (s.type == 'a' && !acodec[0]) str_set(acodec, s.codec);
    }
    bool link_video_ok = !strcmp(vcodec, "h264");
    // Each piece is read from sa to sb: its own span, and half a crossfade past each cut that has one. The input is
    // read from the earliest of those to the latest (`from`, `span`); `dur` is the joined length. With cuts or
    // transitions (`seq`) every piece is cut out of the input and they're joined. An Advanced edit (`adv`) is always
    // cut up and joined, every track on its own (adv_graph).
    bool adv = j.edit.mode == EDIT_ADVANCED;
    EditPiece pc[EDIT_MAX_PIECES];
    i32 np = pieces_of(j.edit, m.duration, pc);
    Transitions tr = transitions_of(j.edit, pc, np, m.duration);
    bool cuts = np > 1 || adv, seq = cuts || transitions_any(tr, np);
    f64 sa[EDIT_MAX_PIECES], sb[EDIT_MAX_PIECES];
    for (i32 i = 0; i < np; i++) {
        sa[i] = pc[i].from - (tr.into[i] == TRANS_CROSS ? tr.len[i] / 2 : 0);
        sb[i] = pc[i].to + (i + 1 < np && tr.into[i + 1] == TRANS_CROSS ? tr.len[i + 1] / 2 : 0);
    }
    f64 from = sa[0], to = sb[0];
    for (i32 i = 1; i < np; i++) {
        if (sa[i] < from) from = sa[i];
        if (sb[i] > to) to = sb[i];
    }
    if (adv) {
        from = m.duration, to = 0;
        for (i32 t = 0; t <= EDIT_CAM_TRACK; t++) {
            i32 idx[EDIT_MAX_ITEMS], n = track_items(j.edit, t, idx);
            ItemFades fd[EDIT_MAX_ITEMS];
            track_fades(j.edit, m.duration, idx, n, fd);
            for (i32 k = 0; k < n; k++) {
                const EditItem &it = j.edit.items[idx[k]];
                from = ImMin(from, it.from - fd[k].cross / 2);
                to = ImMax(to, it.to + (k + 1 < n ? fd[k + 1].cross / 2 : 0));
            }
        }
        if (to < from) from = to = 0;
    }
    f64 span = to - from, dur = adv ? adv_len(j.edit) : pieces_len(j.edit, m.duration);
    if (dur <= 0.05) {
        snprintf(out, out_cap, "the trim leaves nothing to save");
        return SAVE_EV_FAILED;
    }
    int made = SHCreateDirectoryExW(0, j.out_dir.s, 0);
    if (made != ERROR_SUCCESS && made != ERROR_ALREADY_EXISTS && made != ERROR_FILE_EXISTS) {
        snprintf(out, out_cap, "couldn't create the folder to save in (%d)", made);
        return SAVE_EV_FAILED;
    }
    wchar_t wstem[256];
    utf8_to_wide(j.stem, wstem, COUNT(wstem));
    Path final_path = {}, part_path = {};
    save_free_name(j.out_dir, wstem, &final_path, &part_path);
    PartNote noted(part_path);
    char final8[MAX_PATH * 3];
    wide_to_utf8(final_path.s, final8, sizeof final8);
    save_post(SAVE_EV_PATH, req.id, 0, final8);

    bool zoom = edit_zoomed(j.edit), colored = edit_colored(j.edit);
    bool touched = edit_audio_touched(j.edit, m);
    // Share and a sized Link are made at a bitrate for aim_bytes, under limit_bytes; the picture and frame rate stay.
    // A Link copy is stream-copied when the edit leaves the picture alone, it's H.264 already and the copy wouldn't
    // be much over the aim.
    i64 aim = j.aim_bytes, limit = j.limit_bytes;
    WIN32_FILE_ATTRIBUTE_DATA sfa = {};
    i64 src_bytes = GetFileAttributesExW(j.src.s, GetFileExInfoStandard, &sfa)
                        ? (i64)(((u64)sfa.nFileSizeHigh << 32) | sfa.nFileSizeLow) : 0;
    f64 src_kbps = m.duration > 0 ? src_bytes * 8 / 1000.0 / m.duration : 0;
    f64 copy_bytes = m.duration > 0 ? src_bytes * (span / m.duration) : 0;
    bool link_big = link && ((aim > 0 && copy_bytes > aim * 1.1) || (limit > 0 && copy_bytes > limit * (1 - SHARE_MARGIN)));
    // The picture made smaller: a Link's to max_h, and any kind's to the edit's height, keeping its shape
    i32 fit_w = 0, fit_h = 0;
    if (link) link_fit_size(m.width, m.height, j.max_h, &fit_w, &fit_h);
    if (j.edit.height && j.edit.height < (fit_h ? fit_h : m.height))
        link_fit_size(m.width, m.height, j.edit.height, &fit_w, &fit_h, 0);
    // Layers switched on are drawn into the picture, from layers.ass in the work folder
    static LayerSet lane_lays[SAVE_LANES];
    LayerSet &lays = lane_lays[save_lane(w)];
    LayerSpan lay_spans[EDIT_MAX_ITEMS + EDIT_MAX_PIECES];
    i32 n_lay_spans = 0;
    bool lay = edit_layers(w, j, pc, np, &lays, lay_spans, &n_lay_spans) &&
               layers_ass(0, lays, j.edit.layer_on, j.edit.layer_on_count, lay_spans, n_lay_spans, dur, m.width, m.height) > 0;
    if (!lay) layer_set_free(&lays);
    bool reencode = lay || share || zoom || colored || seq || j.end_card > 0 || fit_w || (link && (!link_video_ok || link_big));
    // A Keep made again keeps the webcam as its own stream, cut as the picture is (an Advanced edit draws it in)
    bool cam_enc = reencode && !adv && req.kind == SAVE_KEEP && m.cam_w > 0;
    // Recording wins: with the GPUs' video encoders busy, a re-encode is made on the CPU
    u8 vendor = w->cfg.vendor;
    if (reencode && vendor != VENDOR_CPU) {
        f64 load = w == &g_share_work ? share_lane_load() : gpu_encode_load();
        if (load >= EXPORT_GPU_BUSY) {
            log_line("save %u: the GPU's video encoder is %.0f%% busy, so it's made on the CPU", req.id, load);
            vendor = VENDOR_CPU;
        }
    }
    bool sized = reencode && (share || link) && aim > 0;
    // A Keep or a playable copy made smaller keeps the source's bits per pixel, so its file shrinks with the picture
    i32 fit_kbps = fit_w && !sized && !link && src_kbps > 0
                       ? (i32)ImMax(1000.0, src_kbps * ((f64)fit_w * fit_h) / ((f64)m.width * m.height)) : 0;
    // The sound streams written: the mix alone, or (a link with `tracks`) the tracks, after a rebuilt mix when there
    // is one; a sized copy encodes every one at rate.audio_kbps
    i32 first_track = edit_has_mix(m) ? 1 : 0, tc = m.track_count < MEDIA_MAX_TRACKS ? m.track_count : MEDIA_MAX_TRACKS;
    i32 n_audio = tc <= 0 ? 0 : mixed ? 1 : adv || touched ? 1 + tc - first_track : tc;
    ShareRate rate = {};
    i32 video_kbps = 0;
    if (sized) {
        bool audio = n_audio > 0;
        if (!share_rate(dur + j.end_card, n_audio, aim, limit, src_kbps - (audio ? SHARE_AUDIO_KBPS : 0), &rate)) {
            snprintf(out, out_cap, "too long for %.0f MB: trim it shorter", (limit ? limit : aim) / SHARE_MIB);
            return SAVE_EV_FAILED;
        }
        video_kbps = rate.video_kbps;
    }
    Path work = work_file(w->cfg.work_dir, L"edit-%d", (i32)req.id);
    SHCreateDirectoryExW(0, work.s, 0);
    Path ass = path_join(work, L"layers.ass");
    // Every marker goes into the output's chapters, from chapters.txt in the work folder
    Path chapters = path_join(work, L"chapters.txt"), xmp_file = path_join(work, L"markers.xmp");
    LayerSpan chapter_spans[EDIT_MAX_ITEMS + EDIT_MAX_PIECES];
    i32 chapter_count = edit_chapters(w, j, probed ? &sp : 0, chapter_spans, edit_spans(j, pc, np, chapter_spans), dur,
                                      chapters, xmp_file);
    char ass_arg[MAX_PATH * 3] = {};
    if (lay) {
        FILE *f = filter_path(ass, ass_arg, sizeof ass_arg) ? _wfopen(ass.s, L"wb") : 0;
        if (f) layers_ass(f, lays, j.edit.layer_on, j.edit.layer_on_count, lay_spans, n_lay_spans, dur, m.width, m.height), fclose(f);
        layer_set_free(&lays);
        if (!f) {
            snprintf(out, out_cap, "couldn't write the layers for the picture");
            DeleteFileW(chapters.s);
            DeleteFileW(xmp_file.s);
            RemoveDirectoryW(work.s);
            return SAVE_EV_FAILED;
        }
    }
    i32 code = 0;
    f64 audio_bytes = rate.audio_kbps * 125.0 * dur * n_audio;
    for (i32 attempt = 0;; attempt++) {
        // The graph: video (when re-encoded) as [v], audio (when re-mixed, or for a share) as [a]
        w->graph_len = 0;
        w->graph_full = false;
        w->graph[0] = 0;
        // The audio streams written when the pieces are joined, in order: -1 for the rebuilt mix, else a track
        i32 streams[MEDIA_MAX_TRACKS + 1], ns = 0;
        if (adv) {
            ns = adv_graph(w, j, from, "", vendor == VENDOR_QSV ? "nv12" : "yuv420p", !mixed, streams);
        } else if (reencode) {
            graph_add(w, "[0:v]");
            if (zoom) zoom_filter(w, j.edit.keys, j.edit.key_count, m.fps, from);
            if (colored) {
                const VolKey *ck[EDIT_COLORS] = {j.edit.color[0], j.edit.color[1], j.edit.color[2]};
                color_filter(w, ck, j.edit.color_count, m.fps, from);
            }
            graph_add(w, "format=%s", vendor == VENDOR_QSV ? "nv12" : "yuv420p");
            if (seq) {
                graph_add(w, ",split=%d", np);
                for (i32 i = 0; i < np; i++) graph_add(w, "[c%d]", i);
                graph_add(w, ";\n");
                for (i32 i = 0; i < np; i++) {
                    f64 in, fo;
                    piece_fades(tr, np, i, &in, &fo);
                    graph_add(w, "[c%d]trim=start=%.4f:end=%.4f,setpts=PTS-STARTPTS", i, sa[i] - from, sb[i] - from);
                    if (in > 0) graph_add(w, ",fade=t=in:st=0:d=%.4f", in);
                    if (fo > 0) graph_add(w, ",fade=t=out:st=%.4f:d=%.4f", sb[i] - sa[i] - fo, fo);
                    graph_add(w, "[v%d];\n", i);
                }
                seq_join(w, tr, sa, sb, np, -1);
            } else graph_add(w, "[v];\n");
        }
        if (cam_enc) { // the webcam's pieces, joined as [cam]
            graph_add(w, "[0:v:1]format=%s,split=%d", vendor == VENDOR_QSV ? "nv12" : "yuv420p", np);
            for (i32 i = 0; i < np; i++) graph_add(w, "[ks%d]", i);
            graph_add(w, ";\n");
            for (i32 i = 0; i < np; i++)
                graph_add(w, "[ks%d]trim=start=%.4f:end=%.4f,setpts=PTS-STARTPTS[k%d];\n", i, sa[i] - from,
                          sb[i] - from, i);
            seq_join(w, tr, sa, sb, np, -2);
        }
        bool mix = !adv && (mixed || touched) && edit_audio_graph(w, j, from, span);
        // With cuts or transitions each stream (the rebuilt mix [a], or a track as recorded) is cut into the pieces,
        // faded, and joined into [o<n>].
        if (seq && !adv) {
            if (mixed) {
                if (mix) streams[ns++] = -1;
            } else {
                i32 first = 0;
                if (touched) { streams[ns++] = -1; first = edit_has_mix(m) ? 1 : 0; }
                for (i32 t = first; t < m.track_count && t < MEDIA_MAX_TRACKS; t++) streams[ns++] = t;
            }
            for (i32 s = 0; s < ns; s++) {
                if (streams[s] < 0) graph_add(w, "[a]");
                else graph_add(w, "[0:a:%d]", streams[s]);
                graph_add(w, "asplit=%d", np);
                for (i32 i = 0; i < np; i++) graph_add(w, "[d%d_%d]", s, i);
                graph_add(w, ";\n");
                for (i32 i = 0; i < np; i++) {
                    f64 in, fo;
                    piece_fades(tr, np, i, &in, &fo);
                    graph_add(w, "[d%d_%d]atrim=start=%.4f:end=%.4f,asetpts=PTS-STARTPTS", s, i, sa[i] - from, sb[i] - from);
                    if (in > 0) graph_add(w, ",afade=t=in:st=0:d=%.4f", in);
                    if (fo > 0) graph_add(w, ",afade=t=out:st=%.4f:d=%.4f", sb[i] - sa[i] - fo, fo);
                    graph_add(w, "[e%d_%d];\n", s, i);
                }
                seq_join(w, tr, sa, sb, np, s);
            }
        }
        const char *pic = "v"; // the finished picture's label
        if (lay) { // the layers drawn on [v], as [vl]
            i32 end = w->graph_len;
            while (end > 0 && (w->graph[end - 1] == '\n' || w->graph[end - 1] == ' ')) end--;
            graph_add(w, "%s[v]subtitles=filename='%s':fontsdir='C\\:/Windows/Fonts'[vl];\n",
                      end > 0 && w->graph[end - 1] != ';' ? ";\n" : "", ass_arg);
            pic = "vl";
        }
        if (fit_w) { // the finished picture made smaller, as [vfit]
            i32 end = w->graph_len;
            while (end > 0 && (w->graph[end - 1] == '\n' || w->graph[end - 1] == ' ')) end--;
            graph_add(w, "%s[%s]scale=%d:%d:flags=lanczos[vfit];\n", end > 0 && w->graph[end - 1] != ';' ? ";\n" : "",
                      pic, fit_w, fit_h);
        }
        // Share and Link: the mix (the one sound stream, [o0] when joined, else [a]) made evenly loud, as [loud]
        const char *loud_from = !mixed ? 0 : seq ? (ns && streams[0] == -1 ? "o0" : 0) : mix ? "a" : 0;
        if (loud_from) {
            i32 end = w->graph_len;
            while (end > 0 && (w->graph[end - 1] == '\n' || w->graph[end - 1] == ' ')) end--;
            graph_add(w, "%s[%s]loudnorm=I=%d:TP=%.1f:LRA=11,aresample=48000," SHARE_NUMBERS SHARE_FADE_IN "[loud];\n",
                      end > 0 && w->graph[end - 1] != ';' ? ";\n" : "", loud_from, LOUD_LUFS, LOUD_PEAK);
        }
        if (j.end_card > 0) { // the card after the finished picture, as [vend]; the sound just ends before it
            i32 end = w->graph_len, cw = fit_w ? fit_w : m.width, ch = fit_w ? fit_h : m.height;
            while (end > 0 && (w->graph[end - 1] == '\n' || w->graph[end - 1] == ' ')) end--;
            graph_add(w, "%scolor=c=black:s=%dx%d:r=%.3f:d=%.3f,format=%s,drawtext=fontfile='%s':text='%s'"
                         ":fontcolor=0xd6d9de:fontsize=%d:x=(w-text_w)/2:y=(h-text_h)/2,setsar=1[card];\n",
                      end > 0 && w->graph[end - 1] != ';' ? ";\n" : "", cw, ch, m.fps > 0 ? m.fps : 60.0, j.end_card,
                      vendor == VENDOR_QSV ? "nv12" : "yuv420p", END_CARD_FONT, END_CARD_TEXT, ch / 18 > 8 ? ch / 18 : 8);
            graph_add(w, "[%s]setsar=1[vcut];\n[vcut][card]concat=n=2:v=1:a=0[vend];\n", fit_w ? "vfit" : pic);
        }
        if (w->graph_full) {
            snprintf(out, out_cap, "the zoom or colour has too many keyframes");
            DeleteFileW(ass.s);
            DeleteFileW(chapters.s);
            DeleteFileW(xmp_file.s);
            RemoveDirectoryW(work.s);
            return SAVE_EV_FAILED;
        }
        // The source read from `from` for `span`; the output is the picture, then the sound streams
        MediaJob &mj = w->job;
        media_job_reset(&mj);
        MediaIn *src = media_add_input(&mj, j.src, false);
        src->seek_us = (i64)llround(from * 1e6);
        src->duration_us = (i64)llround(span * 1e6);
        if (chapter_count) {
            str_set(media_add_input(&mj, chapters, false)->format, "ffmetadata");
            mj.chapters_from = 1;
        }
        mj.graph = w->graph_len ? w->graph : 0;
        MediaOut *vo;
        if (reencode) {
            vo = media_add_output(&mj, j.end_card > 0 ? "vend" : fit_w ? "vfit" : pic, false);
            edit_encoder(vo, vendor, sized ? video_kbps : fit_kbps, sized && (j.fast || (share && limit > 0)));
            // An Advanced edit's graph puts every frame on the clip's rate (adv_graph): counted in frames when
            // that rate is whole
            f64 af = m.fps > 1 ? m.fps : 30;
            if (adv && fabs(af - floor(af + 0.5)) < 0.001) vo->fps = (i32)floor(af + 0.5);
        } else {
            vo = media_add_output(&mj, "0:v:0", true);
        }
        vo->is_default = true;
        if (!reencode && !link && m.cam_w) // the webcam stays with a kept copy
            str_set(media_add_output(&mj, "0:v:1", true)->title, CAM_STREAM_TITLE);
        else if (cam_enc) {
            MediaOut *co = media_add_output(&mj, "cam", false);
            edit_encoder(co, vendor, 0);
            str_set(co->title, CAM_STREAM_TITLE);
        }
        i32 akbps = sized && rate.audio_kbps ? rate.audio_kbps : 0;
        char label[16];
        // The kinds of the sound streams put out, as the source says them (none when it doesn't)
        char kinds[MEDIA_MAX_TRACKS + 2] = "";
        u32 ids[MEDIA_MAX_TRACKS + 1] = {};
        i32 nk = 0;
        bool have_ids = false;
        for (i32 t = 0; t < m.track_count; t++) have_ids |= m.ids[t] != 0;
        auto kind = [&](char k, i32 t) { // t: the source's track, -1 for a Mix made here
            if (nk >= MEDIA_MAX_TRACKS + 1) return;
            ids[nk] = t >= 0 && t < MEDIA_MAX_TRACKS ? m.ids[t] : 0;
            kinds[nk++] = k ? k : 'a', kinds[nk] = 0;
        };
        if (seq) {
            for (i32 s = 0; s < ns; s++) {
                snprintf(label, sizeof label, "o%d", s);
                edit_audio_out(&mj, s == 0 && loud_from ? "loud" : label, akbps ? akbps : 192,
                               streams[s] < 0 ? "Mix" : m.tracks[streams[s]], s == 0);
                kind(streams[s] < 0 ? 'x' : media_kind(m, streams[s]), streams[s]);
            }
        } else if (mixed) {
            if (mix) edit_audio_out(&mj, loud_from ? "loud" : "a", akbps ? akbps : 192, 0, true), kind('x', -1);
        } else if (!touched) {
            for (i32 t = 0; t < m.track_count && t < MEDIA_MAX_TRACKS; t++) { // as recorded; a sized link's at its rate
                snprintf(label, sizeof label, "0:a:%d", t);
                edit_audio_out(&mj, label, akbps, m.tracks[t], t == 0);
                kind(media_kind(m, t), t);
            }
        } else {
            // The rebuilt Mix first, then the original tracks as recorded (a Rekodr file's old Mix is dropped); a
            // sized link's all at its rate.
            edit_audio_out(&mj, "a", akbps ? akbps : 192, "Mix", true);
            kind('x', -1);
            for (i32 t = edit_has_mix(m) ? 1 : 0; t < m.track_count && t < MEDIA_MAX_TRACKS; t++) {
                snprintf(label, sizeof label, "0:a:%d", t);
                edit_audio_out(&mj, label, akbps, m.tracks[t], false);
                kind(media_kind(m, t), t);
            }
        }
        if (!m.kinds[0]) kinds[0] = 0;
        // The source's tags (a Rekodr clip's game and title) carry over, the game as the Library files it now (a
        // game changed there after the save)
        if (probed) {
            bool filed = m.game[0] && strcmp(m.game, GAME_NOT_OURS);
            if (sp.title[0]) media_meta(&mj, "title", "%s", sp.title);
            if (sp.genre[0]) media_meta(&mj, "genre", "%s", filed ? m.game : sp.genre);
            if (sp.description[0]) media_meta(&mj, "description", "%s", sp.description);
            char comment[sizeof sp.comment + 48 + MEDIA_MAX_TRACKS * 9], id_list[MEDIA_MAX_TRACKS * 9 + 8] = "";
            if (have_ids) ids_text(ids, nk, id_list, sizeof id_list);
            comment_with_kinds(sp.comment, kinds, id_list, comment, sizeof comment);
            if (comment[0]) media_meta(&mj, "comment", "%s", comment);
        }
        mj.faststart = true;
        str_set(mj.out_format, "mp4");
        mj.out_path = part_path;
        mj.total_us = (i64)(dur * 1e6);

        log_line("%s %u: %.1f s in %d piece%s from %.2f s, transitions %s, zoom %d, colour %s, audio %s, %s -> %s",
                 share ? "share" : link ? "link" : "keep", req.id, dur, np, np == 1 ? "" : "s", from,
                 transitions_any(tr, np) ? "yes" : "no",
                 zoom ? j.edit.key_count : 0, colored ? "changed" : "as recorded", mix ? "re-mixed" : "as recorded",
                 reencode ? "re-encoded" : "copied", log_tag(final8).s);
        if (adv) log_line("%s %u: advanced, %d items", share ? "share" : link ? "link" : "keep", req.id, j.edit.item_count);
        if (fit_w && !link)
            log_line("%s %u: %dx%d made %dx%d%s", share ? "share" : "keep", req.id, m.width, m.height, fit_w, fit_h,
                     fit_kbps ? " at the source's bits per pixel" : "");
        if (link) log_line("link %u: source %s / %s%s", req.id, vcodec[0] ? vcodec : "-", acodec[0] ? acodec : "-",
                           fit_w ? ", made smaller" : "");
        if (sized)
            log_line("%s %u: aiming at %.2f MB, the file at most %.2f MB, attempt %d: video %d kbps%s, audio %d kbps",
                     share ? "share" : "link", req.id, aim / SHARE_MIB, limit / SHARE_MIB, attempt + 1, video_kbps,
                     rate.capped ? " (source's rate)" : "", rate.audio_kbps);
        code = save_media(w, out, out_cap);
        // A GPU encoder that failed (every session taken, or the driver): once more on the CPU
        if (code != 0 && code != -2 && reencode && vendor != VENDOR_CPU) {
            log_line("save %u: the GPU encoder failed (%s), so it's made on the CPU", req.id, out[0] ? out : "?");
            vendor = VENDOR_CPU;
            attempt--;
            continue;
        }
        if (code != 0 || !sized || !rate.ceiling) break;

        // Over the size: again at a lower bitrate
        WIN32_FILE_ATTRIBUTE_DATA fa = {};
        GetFileAttributesExW(part_path.s, GetFileExInfoStandard, &fa);
        i64 size = (i64)(((u64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow);
        i32 again = share_try_again(&video_kbps, size, rate.ceiling, limit, audio_bytes, vendor, attempt,
                                    share ? "share" : "link", req.id, out, out_cap);
        if (again <= 0) {
            if (again < 0) code = -3;
            break;
        }
    }
    i64 result;
    if (code == 0 && chapter_count && w->cfg.dev_xmp_markers) xmp_append(part_path, xmp_file, req.id);
    // A Keep is a clip of its own, a small one too (made as Share's file is, but not `quiet`, as Share's own are)
    if (code == 0 && (req.kind == SAVE_KEEP || (share && !j.quiet))) clip_block_append(part_path, req.id);
    // What goes in the save folder (a Keep, small or not, and a render); a copy to share isn't waited for
    size_t folder = wcslen(w->cfg.save_dir.s);
    bool kept = folder && !_wcsnicmp(part_path.s, w->cfg.save_dir.s, folder) && part_path.s[folder] == L'\\';
    if (code == 0 && kept && !save_to_drive(part_path, req.id)) {
        code = -3;
        snprintf(out, out_cap, "the drive couldn't take the finished file (%d)", (int)GetLastError());
    }
    bool named = code == 0 && save_give_name(&noted, final_path, req.kind == SAVE_KEEP);
    DWORD move_err = GetLastError();
    if (named || (noted.whole && !path_exists(final_path.s))) { // one that gets its name later has its layers then
        // A Keep carries the source's layers that play in it (a session's, for a clip cut from it)
        size_t root = wcslen(w->cfg.save_dir.s);
        if (req.kind == SAVE_KEEP && root && !_wcsnicmp(j.src.s, w->cfg.save_dir.s, root) && j.src.s[root] == L'\\' &&
            layers_carry(layers_video_path(w->cfg.save_dir, j.src), layers_video_path(w->cfg.save_dir, final_path),
                         chapter_spans, edit_spans(j, pc, np, chapter_spans)))
            log_line("keep %u: its layers carried over", req.id);
    }
    if (named) {
        snprintf(out, out_cap, "%s", final8);
        result = SAVE_EV_DONE;
    } else {
        if (!noted.whole) DeleteFileW(part_path.s);
        if (code == -2) {
            result = SAVE_EV_CANCELLED;
        } else if (noted.whole) {
            save_waits_text(noted, move_err, out, out_cap);
            result = SAVE_EV_FAILED;
        } else {
            if (code == 0) snprintf(out, out_cap, "couldn't rename the finished file (%d)", (int)move_err);
            else if (!out[0]) snprintf(out, out_cap, "the export failed");
            if (w->graph_len) { // the graph is the usual suspect: keep it for a look
                FILE *g = _wfopen(path_join(w->cfg.work_dir, L"last-failed-graph.txt").s, L"wb");
                if (g) fwrite(w->graph, 1, w->graph_len, g), fclose(g);
            }
            result = SAVE_EV_FAILED;
        }
    }
    DeleteFileW(ass.s);
    DeleteFileW(chapters.s);
    DeleteFileW(xmp_file.s);
    RemoveDirectoryW(work.s);
    return result;
}

// A lane's worker: `arg` is its queue.
static DWORD WINAPI save_thread(void *arg)
{
    SaveQueue &q = *(SaveQueue *)arg;
    SaveWork *w = &q == &g_share_q ? &g_share_work : &g_save_work;
    for (;;) {
        AcquireSRWLockExclusive(&q.lock);
        while (!q.count && !q.stop) SleepConditionVariableSRW(&q.wake, &q.lock, INFINITE, 0);
        if (q.stop) {
            ReleaseSRWLockExclusive(&q.lock);
            break;
        }
        w->req = q.items[0];
        q.count--;
        memmove(q.items, q.items + 1, q.count * sizeof q.items[0]);
        w->cfg = q.settings;
        w->cfg.buffer_dir = w->req.buffer_dir;
        q.cancel_id = 0;
        q.running_id = w->req.id;
        q.running = true;
        ReleaseSRWLockExclusive(&q.lock);

        bool share_lane = &q == &g_share_q;
        if (share_lane) InterlockedExchange(&g_share_busy, 1);
        save_post(SAVE_EV_STARTED, w->req.id, 0, 0);
        char out[512];
        u64 started = GetTickCount64();
        w->method[0] = 0;
        if (!share_lane) parts_name_waiting();
        i64 result = save_run(w, out, sizeof out);
        if (share_lane) InterlockedExchange(&g_share_busy, 0);
        if (result == SAVE_EV_DONE) log_line("save %u: took %.1f s", w->req.id, (GetTickCount64() - started) / 1000.0);
        if (w->smart_ends) {
            char m[96];
            snprintf(m, sizeof m, "smart cut (%d end%s, %s)", w->smart_ends, w->smart_ends > 1 ? "s" : "", w->method);
            str_set(w->method, m);
        }
        save_post(SAVE_EV_METHOD, w->req.id, 0, w->method);
        AcquireSRWLockExclusive(&q.lock);
        q.running = false;
        q.running_id = 0;
        ReleaseSRWLockExclusive(&q.lock);
        save_post(result, w->req.id, 0, out);
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Main thread side.

static SaveJobView *save_view(u32 id)
{
    for (i32 i = 0; i < COUNT(g_app.saving.jobs); i++)
        if (id && g_app.saving.jobs[i].id == id) return &g_app.saving.jobs[i];
    return 0;
}

// A finished job whose result something on screen or a session still follows (by id). Its slot isn't reused, or
// that reader would find the job gone and take it as failed.
static bool r2_holds_save(u32 id);
static bool share_holds_save(u32 id); // share.cpp
static bool save_job_held(u32 id)
{
    if (r2_holds_save(id) || share_holds_save(id)) return true;
    if (id == g_app.editor.keep_job || id == g_app.editor.share_job) return true;
    const Timeline &tl = g_app.timeline;
    if (id == tl.job || id == tl.share_for) return true;
    const Sessions &ss = g_app.sessions;
    for (i32 i = 0; i < COUNT(ss.items); i++)
        if (ss.items[i].state == SES_SAVING && ss.items[i].job == id) return true;
    return false;
}

static void save_cancel(u32 id);

// The clip saves of the buffer queued or running, in <local_dir>\pending-saves.bin from when each is queued until it
// ends (the size of a PendingSave, then the records). Main's thread only. A save still listed at the next start was
// cut short when Rekodr stopped: pending_load takes the list in before anything can queue, and saves_retry makes
// each again, once: one cut short again is given up, as it may be what stops Rekodr.
struct PendingSave {
    u32       id;    // the job's, in this run; 0: left by the last run, not made again yet (kept in the file till then)
    u8        tries; // starts it was already cut short in
    char      out[MAX_PATH * 3]; // the file it writes (UTF-8), once named: there, it was finished before the stop
    i64       from_us, to_us;
    char      name[256], stem[256], game_exe[64];
    Path      buffer_dir;
    ClipAudio audio;
    bool      exact;
};
static PendingSave g_pending[32];
static i32         g_pending_count;
static u8          g_pending_tries; // what the save being queued again had (saves_retry)
static char        g_pending_gave_up[160]; // the toast's line for the clips given up at the last start

static Path pending_file() { return path_join(g_app.paths.local_dir, L"pending-saves.bin"); }

static void pending_write()
{
    Path f = pending_file(), tmp = path_join(g_app.paths.local_dir, L"pending-saves.bin.tmp");
    if (!g_pending_count) {
        DeleteFileW(f.s);
        return;
    }
    FILE *o = _wfopen(tmp.s, L"wb");
    u32 size = sizeof(PendingSave);
    bool ok = o && fwrite(&size, sizeof size, 1, o) == 1 &&
              fwrite(g_pending, sizeof g_pending[0], g_pending_count, o) == (size_t)g_pending_count;
    if (o && fclose(o)) ok = false;
    if (!ok || !replace_file(tmp.s, f.s)) {
        DeleteFileW(tmp.s);
        log_line("save: couldn't note the saves under way (%d)", (int)GetLastError());
    }
}

// At the start, before anything can queue a save: the saves the last run left in pending-saves.bin
static void pending_load()
{
    Path f = pending_file();
    FILE *in = _wfopen(f.s, L"rb");
    if (!in) return;
    u32 size = 0;
    g_pending_count = 0;
    if (fread(&size, sizeof size, 1, in) == 1 && size == sizeof(PendingSave))
        g_pending_count = (i32)fread(g_pending, sizeof g_pending[0], COUNT(g_pending), in);
    else log_line("save: pending-saves.bin isn't this build's; the saves in it aren't made again");
    fclose(in);
    for (i32 i = 0; i < g_pending_count; i++) g_pending[i].id = 0;
    pending_write();
}

// The file a save writes, named as it starts
static void pending_named(u32 id, const char *out)
{
    for (i32 i = 0; i < g_pending_count; i++) {
        if (g_pending[i].id != id) continue;
        str_set(g_pending[i].out, out);
        pending_write();
        return;
    }
}

static void pending_drop(u32 id)
{
    for (i32 i = 0; i < g_pending_count; i++) {
        if (g_pending[i].id != id) continue;
        g_pending[i] = g_pending[--g_pending_count];
        pending_write();
        return;
    }
}

// Whether video up to now may still come: it's being recorded, or its last part is being written
static bool save_waits_for_video(const Recorder &r) { return r.recording || r.finishing; }

// Queues a save of the wall-clock range [from_us, to_us]: a clip into Clips\<year>, or a session into
// Sessions\<year>. An empty `name` names it after the game played most. It reads `buffer`, a session's footage
// folder, or by default the recorder's buffer folder. Its sound is `audio`, by default Options' Clip audio. Returns the
// job id, or 0 if it couldn't be queued (no free slot). An `exact` clip starts and ends on from_us and to_us; otherwise
// it takes the whole segments around them and the video is copied. A `stem` typed by hand names the file instead
// of the name template. `game_exe` is the exe of the game `name` names, when the caller knows it. A `source` clip is
// kept as recorded, whatever its game's save height.
static u32 save_queue(SaveKind kind, i64 from_us, i64 to_us, const char *name, const EditJob *edit,
                      const Path *buffer = 0, const ClipAudio *audio = 0, bool exact = false, const char *stem = 0,
                      const char *game_exe = 0, bool source = false)
{
    Saving &sv = g_app.saving;
    // Anything else goes before a render: one under way stops and is made again later (render.cpp)
    if (kind != SAVE_RENDER)
        for (i32 i = 0; i < COUNT(sv.jobs); i++)
            if (sv.jobs[i].id && sv.jobs[i].kind == SAVE_RENDER && sv.jobs[i].state < SAVE_DONE)
                save_cancel(sv.jobs[i].id);
    // A free slot, else the oldest finished job's.
    SaveJobView *v = 0;
    for (i32 i = 0; i < COUNT(sv.jobs); i++) {
        SaveJobView *j = &sv.jobs[i];
        if (!j->id) { v = j; break; }
        if (j->state >= SAVE_DONE && (!v || j->id < v->id) && !save_job_held(j->id)) v = j;
    }
    if (!v) {
        log_line("save: no free save slot (%d saves waiting or still followed); not queued", COUNT(sv.jobs));
        return 0;
    }
    *v = {};
    v->id = ++sv.next_id;
    v->kind = kind;
    v->state = SAVE_QUEUED;
    v->from_us = from_us;
    v->to_us = to_us;
    v->quiet = edit && edit->quiet;
    str_set(v->name, name);
    sv.jobs_running++;

    const Config &c = g_app.config;
    SaveQueue &q = kind == SAVE_SHARE || kind == SAVE_LINK ? g_share_q : g_save_q;
    AcquireSRWLockExclusive(&q.lock);
    CHECK(q.count < COUNT(q.items), "a free job slot means room in the queue; found %d queued", q.count);
    SaveRequest *r = &q.items[q.count++];
    *r = {};
    r->id = v->id;
    r->kind = kind;
    r->from_us = from_us;
    r->to_us = to_us;
    str_set(r->name, name);
    r->buffer_dir = buffer ? *buffer : c.buffer_dir;
    // Only the recorder's own folder has a segment being written
    r->recording = save_waits_for_video(g_app.recorder) && !_wcsicmp(r->buffer_dir.s, c.buffer_dir.s);
    r->queued_ms = GetTickCount64();
    r->audio = audio ? *audio : c.clip_audio;
    r->exact = exact;
    r->source = source;
    if (stem) {
        str_set(r->stem, stem);
        clean_name(r->stem);
    }
    if (game_exe) str_set(r->game_exe, game_exe);
    if (edit) r->edit = *edit;
    if (kind == SAVE_CLIP && g_pending_count < COUNT(g_pending)) {
        PendingSave &p = g_pending[g_pending_count++];
        p = {};
        p.id = r->id, p.tries = g_pending_tries, p.from_us = from_us, p.to_us = to_us;
        str_set(p.name, r->name);
        str_set(p.stem, r->stem);
        str_set(p.game_exe, r->game_exe);
        p.buffer_dir = r->buffer_dir, p.audio = r->audio, p.exact = exact;
        pending_write();
    }
    SaveSettings *s = &q.settings;
    s->save_dir = c.save_dir;
    s->work_dir = g_app.paths.local_dir;
    str_set(s->clip_names, c.clip_names);
    str_set(s->session_names, c.session_names);
    str_set(s->codec, c.codec.s);
    s->voice_mono = c.voice_mono;
    s->mic_raw = c.mic_raw;
    s->dev_xmp_markers = c.dev_xmp_markers;
    str_set(s->primary_mic, c.primary_mic);
    memcpy(s->inputs, c.inputs, sizeof s->inputs);
    s->input_count = c.input_count;
    memcpy(s->mic_sounds, c.mic_sounds, sizeof s->mic_sounds);
    s->mic_sound_count = c.mic_sound_count;
    // H.264 for edits: the encoder forced in Options if it's set, else the first whose test encode worked.
    i32 forced = vendor_parse(c.encoder.s);
    u8 ok = g_app.recorder.encoders_ok[0];
    s->vendor = VENDOR_CPU;
    if (forced >= 0) s->vendor = (u8)forced;
    else
        for (i32 vi = 0; vi < VENDOR_COUNT; vi++)
            if (ok & (1 << vi)) { s->vendor = (u8)vi; break; }
    // The recorder's encoder as it records now, for smart cuts
    s->rec_encoder[0] = s->rec_opts[0] = 0;
    s->rec_vendor = g_app.recorder.vendor;
    if (g_app.recorder.encoder_used.s[0]) {
        static CapSpec cs;
        capture_spec(&cs, g_app.recorder.vendor, rec_settings_from(c, g_app.audio.game.s, g_app.audio.window), true);
        if (!strcmp(cs.encoder, g_app.recorder.encoder_used.s) &&
            enc_opts_text(cs.opts, s->rec_opts, sizeof s->rec_opts))
            str_set(s->rec_encoder, cs.encoder);
        s->rec_fps = cs.fps;
    }
    memcpy(s->apps, c.apps, c.app_count * sizeof c.apps[0]);
    s->app_count = c.app_count;
    s->save_h = c.save_h;
    memcpy(s->folders, c.folders, c.folder_count * sizeof c.folders[0]);
    s->folder_count = c.folder_count;
    if (!q.thread) q.thread = thread_start(save_thread, &q);
    WakeConditionVariable(&q.wake);
    ReleaseSRWLockExclusive(&q.lock);
    return v->id;
}

static u32 save_range(i64 from_us, i64 to_us, SaveKind kind, const char *name, const Path *buffer = 0,
                      const ClipAudio *audio = 0, bool exact = false, const char *stem = 0,
                      const char *game_exe = 0, bool source = false)
{
    if (to_us <= from_us) {
        log_line("save: empty range");
        return 0;
    }
    return save_queue(kind, from_us, to_us, name, 0, buffer, audio, exact, stem, game_exe, source);
}

static void toast_notice(const char *title, const char *text, bool failed); // toast.cpp

// At the start, once the work folders saves left are gone: the clip saves Rekodr stopped in (pending_load) are
// queued again, each with what it was asked as, and listed as tried once before it starts. One whose file is
// there was finished. One already tried (Rekodr stopped in the retry too) is given up with a toast; its footage
// stays in the buffer. How many were queued.
static i32 saves_retry()
{
    g_pending_gave_up[0] = 0;
    static PendingSave left[COUNT(g_pending)];
    i32 n = 0;
    for (i32 i = 0; i < g_pending_count;) {
        if (g_pending[i].id) { i++; continue; }
        left[n++] = g_pending[i];
        g_pending[i] = g_pending[--g_pending_count];
    }
    if (!n) return 0;
    pending_write();
    i32 queued = 0, gave_up = 0;
    char first_hm[16] = {};
    for (i32 i = 0; i < n; i++) {
        const PendingSave &p = left[i];
        char hm[16];
        SYSTEMTIME t = local_time(p.from_us);
        fmt_hm(t, hm, sizeof hm, true);
        Path out = {};
        if (p.out[0]) utf8_to_wide(p.out, out.s, MAX_PATH);
        if (out.s[0] && path_exists(out.s)) {
            log_line("save: the clip from %s was finished when Rekodr stopped (%s)", hm, log_tag(p.out).s);
            continue;
        }
        if (p.tries) {
            log_line("save: the clip from %s was cut short again when Rekodr stopped; given up", hm);
            if (!gave_up++) str_set(first_hm, hm);
            continue;
        }
        g_pending_tries = (u8)(p.tries + 1);
        u32 id = save_range(p.from_us, p.to_us, SAVE_CLIP, p.name, &p.buffer_dir, &p.audio, p.exact,
                            p.stem[0] ? p.stem : 0, p.game_exe[0] ? p.game_exe : 0);
        g_pending_tries = 0;
        if (id) queued++;
        log_line("save %u: the clip from %s, cut short when Rekodr stopped, is made again", id, hm);
    }
    if (gave_up == 1)
        snprintf(g_pending_gave_up, sizeof g_pending_gave_up,
                 "Couldn't save the clip from %s. It's still in the Timeline.", first_hm);
    else if (gave_up)
        snprintf(g_pending_gave_up, sizeof g_pending_gave_up,
                 "Couldn't save %d clips from %s on. They're still in the Timeline.", gave_up, first_hm);
    if (gave_up) toast_notice("Clip not saved", g_pending_gave_up, true);
    return queued;
}

// Queues a Share's (SAVE_SHARE) or a link's (SAVE_LINK) copy of [from_us, to_us] of the buffer (the recorder's, or
// `buffer`), made from the footage itself as `job` says: out_dir, stem (empty: the clip's name), aim_bytes,
// limit_bytes, max_h and edit.height, with no src. It is cut on the frame and has the Mix alone, made evenly loud.
// Returns the job id, or 0 if it couldn't be queued.
static u32 save_range_copy(SaveKind kind, i64 from_us, i64 to_us, const EditJob &job, const Path *buffer = 0)
{
    if (to_us <= from_us) {
        log_line("save: empty range");
        return 0;
    }
    return save_queue(kind, from_us, to_us, job.stem, &job, buffer, 0, true);
}

// Queues the editor's Keep or Share of `job`. Returns the job id, or 0 if it couldn't be queued.
static u32 save_edit(SaveKind kind, const EditJob &job)
{
    return save_queue(kind, 0, 0, job.stem, &job);
}

// Queues a copy of `src` for a link, with `edit` applied (an empty record for the file as it is): H.264 with the
// first (Mix) track only, made evenly loud (with `tracks`, every track as Keep keeps them), +faststart, in the link folder as <stem>.mp4. The picture is copied when
// it's already H.264, the edit only trims and the copy isn't much over `aim` bytes; anything else is encoded at the
// bitrate for `aim`, under `limit` (0 = no limit). With no aim it's encoded at about the source's quality. Follow it
// with save_view(id) like any save; the caller deletes the file once it's done with it. Returns the job id, or 0 if
// it couldn't be queued. With `max_h` the picture is made at most that tall and 1920 wide (link_fit_size), and
// with `end_card` it ends on that many seconds of END_CARD_TEXT; with `fast` it's encoded in one fast pass.
static u32 save_link(const Path &src, const MediaInfo &info, const EditRecord &edit, const char *stem, i64 aim = 0,
                     i64 limit = 0, i32 max_h = 0, f32 end_card = 0, bool tracks = false, bool fast = false)
{
    static EditJob j;
    j = {};
    j.tracks = tracks;
    j.fast = fast;
    j.aim_bytes = aim;
    j.limit_bytes = limit;
    j.max_h = max_h;
    j.end_card = end_card;
    j.src = src;
    j.out_dir = g_app.paths.link_dir;
    j.info = info;
    j.edit = edit;
    str_set(j.stem, stem);
    clean_name(j.stem);
    if (!j.stem[0]) str_set(j.stem, "clip");
    return save_queue(SAVE_LINK, 0, 0, j.stem, &j);
}

// Whether `path` is a session: a file in a year folder of a Sessions folder (Sessions\<year>).
static bool path_is_session(const wchar_t *path)
{
    const wchar_t *name = wcsrchr(path, L'\\');
    if (!name || name - path < 14 || name[-5] != L'\\') return false;
    for (int i = 1; i <= 4; i++)
        if (name[-i] < L'0' || name[-i] > L'9') return false;
    return !_wcsnicmp(name - 14, L"\\Sessions", 9);
}

// ---------------------------------------------------------------------------------------------------------------
// The social copy: the H.264 copy a link's page gives chat apps to play, at most SOCIAL_H tall and 1920 wide. It's
// made at social_kbps' target (12 Mbps at 1080p60) when that fits the budget, lower down to the floor
// (5 Mbps at 1080p) when it doesn't; when not even the floor fits the whole clip, with SOCIAL_PREVIEW on, it's a
// preview: the first part at the floor, as long as the budget allows, then END_CARD_S of "Continues on the page".
// The budget is social_copy_mb (200 MB, up to 1 GB, which Discord's proxy has played); the copy is made
// SOCIAL_MARGIN under it. A copy is needed over SOCIAL_MAX_KBPS (14 Mbps) too.

#define SOCIAL_PREVIEW 1 // experimental: 0 makes every social copy the whole clip
enum { SOCIAL_H = 1080, SOCIAL_KBPS = 12000, SOCIAL_MIN_KBPS = 5000, SOCIAL_MAX_KBPS = 14000 };
static const f64 SOCIAL_MARGIN = 0.05;

// The social copy's video bitrates, in kbit/s, for a w x h clip at `fps`: `*target` what it's made at (the default
// bitrate table at its size after link_fit_size, at most SOCIAL_KBPS), `*least` the floor (SOCIAL_MIN_KBPS, or the
// target when that's lower).
static void social_kbps(i32 w, i32 h, f64 fps, f64 *target, f64 *least)
{
    i32 fw, fh;
    link_fit_size(w, h, SOCIAL_H, &fw, &fh);
    if (!fw) fw = w, fh = h;
    f64 t = share_reco_kbps_in(SHARE_KBPS_DEFAULT, fw, fh, fps);
    *target = t < (f64)SOCIAL_KBPS ? t : (f64)SOCIAL_KBPS;
    *least = *target < (f64)SOCIAL_MIN_KBPS ? *target : (f64)SOCIAL_MIN_KBPS;
}

// Whether the whole `full`-second clip fits `budget` bytes at `floor_kbps` of video or better.
static bool social_whole_fits(f64 full, bool audio, i64 budget, f64 floor_kbps)
{
    ShareRate r;
    return share_rate(full, audio, (i64)(budget * (1 - SOCIAL_MARGIN)), budget, 0, &r) && r.video_kbps >= floor_kbps;
}

// The edit cut to its first `secs` seconds of output: Simple pieces in order, Advanced items by where they start.
// Keys stay on their moments in the video, so they need no change; an item's keys go with it.
static void edit_first(EditRecord *e, f64 video_len, f64 secs)
{
    if (e->mode == EDIT_ADVANCED) {
        i32 n = 0;
        for (i32 i = 0; i < e->item_count; i++) {
            EditItem it = e->items[i];
            if (it.start >= secs - 0.01) continue;
            if (item_end(it) > secs) {
                it.to = it.from + (secs - it.start);
                it.fade_out = 0;
            }
            e->items[n++] = it;
        }
        e->item_count = n;
        n = 0;
        for (i32 k = 0; k < e->ikey_count; k++)
            if (item_find(*e, e->ikeys[k].item) >= 0) e->ikeys[n++] = e->ikeys[k];
        e->ikey_count = n;
        return;
    }
    EditPiece p[EDIT_MAX_PIECES];
    i32 n = pieces_of(*e, video_len, p), kept = 0;
    f64 at = 0;
    for (; kept < n && at < secs - 0.01; kept++) {
        f64 len = p[kept].to - p[kept].from;
        if (at + len > secs + 0.01) {
            p[kept].to = p[kept].from + (secs - at);
            e->fade_out = 0; // the end card follows the cut
        }
        at += len;
    }
    if (kept < n) e->fade_out = 0;
    pieces_store(e, p, kept, video_len);
}

// How long the preview of a `full`-second clip is in `budget` bytes: whole seconds at `floor_kbps` (and the sound)
// with room for the end card. 0 when the whole clip is the copy (it fits at `floor_kbps` and `max_h` > 0, or
// SOCIAL_PREVIEW is off) or there's no room for a preview.
static f64 social_preview_len(f64 full, bool audio, i64 budget, i32 max_h, f64 floor_kbps)
{
    if (!SOCIAL_PREVIEW || (max_h > 0 && social_whole_fits(full, audio, budget, floor_kbps))) return 0;
    f64 kbit = budget * (1 - SOCIAL_MARGIN) * 8 * 0.98 / 1000;
    f64 secs = floor(kbit / (floor_kbps + (audio ? SHARE_AUDIO_KBPS : 0)) - END_CARD_S);
    return secs >= 5 && secs < full ? secs : 0;
}

// Queues the social copy of `src` with `edit` applied, at most `budget` bytes (save_link): the whole clip at most
// `max_h` tall at social_kbps' target, or as much under it as the budget needs down to the floor; else the preview
// (social_preview_len) at the floor. `*preview_s` is the preview's length (0: the whole clip), `*full_s` the clip's.
// Follow it with save_view(id); 0 when it couldn't be queued or neither fits.
static u32 save_social_copy(const Path &src, const MediaInfo &info, const EditRecord &edit, const char *stem,
                            i64 budget, i32 max_h, f64 *preview_s, f64 *full_s)
{
    f64 full = edit.mode == EDIT_ADVANCED ? adv_len(edit) : pieces_len(edit, info.duration);
    bool audio = info.track_count > 0;
    f64 target, low;
    social_kbps(info.width, info.height, info.fps, &target, &low);
    f64 preview = social_preview_len(full, audio, budget, max_h, low);
    *preview_s = preview;
    *full_s = full;
    i64 most = (i64)(budget * (1 - SOCIAL_MARGIN));
    if (!preview) {
        if (max_h <= 0 || !social_whole_fits(full, audio, budget, low)) return 0;
        i64 aim = (i64)((target + (audio ? SHARE_AUDIO_KBPS : 0)) * 125 / 0.98 * full);
        return save_link(src, info, edit, stem, aim < most ? aim : most, budget, max_h, 0, false, true);
    }
    static EditRecord cut;
    cut = edit;
    edit_first(&cut, info.duration, preview);
    i64 aim = (i64)((low + (audio ? SHARE_AUDIO_KBPS : 0)) * 125 / 0.98 * (preview + END_CARD_S));
    u32 id = save_link(src, info, cut, stem, aim < most ? aim : most, budget, SOCIAL_H, END_CARD_S, false, true);
    if (id) log_line("social %u: preview, first %.0f of %.0f s", id, preview, full);
    return id;
}

// The social copy of [from, to] of the buffer `buffer`, made from the footage (save_range_copy) as save_social_copy
// makes it from a file: `info` is what the selection is as a file, `height` the Share size (0: as recorded). It goes
// in the copy lane before the link's own copy, so cards can play it first. `*preview_s` as save_social_copy's.
static u32 save_social_range(i64 from, i64 to, const Path &buffer, const MediaInfo &info, i32 height, i64 budget,
                             i32 max_h, f64 *preview_s)
{
    f64 full = (f64)(to - from) / 1e6;
    bool audio = info.track_count > 0;
    f64 target, low;
    social_kbps(info.width, info.height, info.fps, &target, &low);
    f64 preview = social_preview_len(full, audio, budget, max_h, low);
    *preview_s = preview;
    i64 most = (i64)(budget * (1 - SOCIAL_MARGIN));
    static EditJob e;
    e = {};
    e.edit.height = height > 0 && height < info.height ? height : 0;
    e.out_dir = g_app.paths.link_dir;
    str_set(e.stem, "social");
    e.limit_bytes = budget;
    e.quiet = true;
    e.fast = true;
    if (!preview) {
        if (max_h <= 0 || !social_whole_fits(full, audio, budget, low)) return 0;
        i64 aim = (i64)((target + (audio ? SHARE_AUDIO_KBPS : 0)) * 125 / 0.98 * full);
        e.aim_bytes = aim < most ? aim : most;
        e.max_h = max_h;
        return save_range_copy(SAVE_LINK, from, to, e, &buffer);
    }
    i64 aim = (i64)((low + (audio ? SHARE_AUDIO_KBPS : 0)) * 125 / 0.98 * (preview + END_CARD_S));
    e.aim_bytes = aim < most ? aim : most;
    e.max_h = SOCIAL_H;
    e.end_card = END_CARD_S;
    u32 id = save_range_copy(SAVE_LINK, from, from + (i64)(preview * 1e6), e, &buffer);
    if (id) log_line("social %u: preview from the footage, first %.0f of %.0f s", id, preview, full);
    return id;
}

static void toast_save_failed(SaveKind kind, const char *why); // toast.cpp

// Saves the last `secs` seconds of the buffer as a clip in <save_dir>\Clips\<year>, up to the moment it was asked for
// (g_asked_us), however late the command gets here. A start before the oldest footage is moved up to it, so the saved
// line says what the clip holds. Refused, with the Failed sound, while recording is paused, waiting for a game in
// Games only, stopped by an error, or not started as the first-run setup isn't done: the clip would only hold footage
// from before.
// A clip's start before the oldest footage moves up to it, when that is still before `to`. True when it moved
// (the clip is trimmed).
static bool save_trim_start(i64 *from, i64 to)
{
    i64 oldest = g_app.recorder.oldest_us;
    if (!oldest || *from >= oldest || oldest >= to) return false;
    *from = oldest;
    return true;
}

static void save_last(i64 secs)
{
    const Recorder &rec = g_app.recorder;
    bool waiting = keep_waiting();
    bool started = g_app.config.setup_done;
    if (!started || rec.paused || waiting || (!rec.recording && rec.last_error.s[0])) {
        const char *why = !started     ? "recording starts when the setup is finished"
                          : rec.paused ? "recording is paused"
                          : waiting    ? "Games only: nothing is buffered outside games"
                                       : "recording has stopped";
        log_line("save: not saved, %s", why);
        pipe_saved(SAVE_CLIP, false, why);
        sound_event(SOUND_FAILED);
        toast_save_failed(SAVE_CLIP, why);
        return;
    }
    i64 now = now_us(), to = asked_moment(g_asked_us, now), from = to - secs * 1000000;
    bool trimmed = save_trim_start(&from, to);
    u32 id = save_range(from, to, SAVE_CLIP, "");
    if (!id) {
        pipe_saved(SAVE_CLIP, false, "the clip couldn't be queued");
        return;
    }
    save_view(id)->trimmed = trimmed;
    save_view(id)->announce = true;
    char late[48] = "";
    if (now - to >= 100000) snprintf(late, sizeof late, ", asked for %.1f s before", (now - to) / 1e6);
    log_line("save %u: last %lld s queued%s", id, secs, late);
}

// Saves the wall-clock stretch [from_us, to_us] as a clip: "save <from> <to>" from the pipe or the command line,
// and achievement clips (`name` for its {game}; "" = the game played most). An end in the future is cut to now,
// and a start before the oldest footage is moved up to it (trimmed).
static void save_exact(i64 from_us, i64 to_us, const char *name = "")
{
    i64 now = now_us(), oldest = g_app.recorder.oldest_us;
    if (to_us > now) {
        log_line("save: the range ends %.1f s from now; it ends now instead", (to_us - now) / 1e6);
        to_us = now;
    }
    if (to_us <= from_us || (oldest && to_us <= oldest)) {
        log_line("save: range is no longer in the buffer");
        pipe_saved(SAVE_CLIP, false, "range is no longer in the buffer");
        return;
    }
    bool trimmed = save_trim_start(&from_us, to_us);
    u32 id = save_range(from_us, to_us, SAVE_CLIP, name);
    if (!id) {
        pipe_saved(SAVE_CLIP, false, "the clip couldn't be queued");
        return;
    }
    save_view(id)->trimmed = trimmed;
    save_view(id)->announce = true;
    SYSTEMTIME a = local_time(from_us), b = local_time(to_us);
    log_line("save %u: range %02d:%02d:%02d.%03d to %02d:%02d:%02d.%03d queued%s", id, a.wHour, a.wMinute, a.wSecond,
             a.wMilliseconds, b.wHour, b.wMinute, b.wSecond, b.wMilliseconds,
             trimmed ? " (the buffer starts later, so from there)" : "");
}

// The "save" command: save [<length>] (the last 30 s when none is given) or save <from> <to> in Unix seconds.
static void save_command(char *arg)
{
    i64 from_us, to_us;
    i32 range = parse_range_us(arg, &from_us, &to_us);
    if (range > 0) {
        save_exact(from_us, to_us);
    } else if (range < 0) {
        log_line("save: \"%s\" isn't a range (try save <from> <to> in Unix seconds)", arg);
        pipe_saved(SAVE_CLIP, false, "that isn't a range (try save <from> <to> in Unix seconds)");
    } else {
        i64 secs = parse_length_secs(*arg ? arg : "30s");
        if (secs <= 0) {
            log_line("save: \"%s\" isn't a length (try 30s, 2m, 1h)", arg);
            pipe_saved(SAVE_CLIP, false, "that isn't a length (try 30s, 2m, 1h)");
        } else {
            save_last(secs);
        }
    }
}

// Cancels a queued or running job. A cancelled save leaves no file behind.
static void save_cancel(u32 id)
{
    SaveJobView *v = save_view(id);
    if (!v || v->state >= SAVE_DONE) return;
    bool queued = false;
    for (SaveQueue *q : g_save_lanes) {
        AcquireSRWLockExclusive(&q->lock);
        for (i32 i = 0; i < q->count && !queued; i++) {
            if (q->items[i].id != id) continue;
            q->count--;
            memmove(q->items + i, q->items + i + 1, (q->count - i) * sizeof q->items[0]);
            queued = true;
        }
        if (q->running_id == id) q->cancel_id = id; // running: its worker stops it and reports
        ReleaseSRWLockExclusive(&q->lock);
    }
    if (queued) {
        v->state = SAVE_CANCELLED;
        g_app.saving.jobs_running--;
        log_line("save %u: cancelled", id);
    }
}

// At exit: a running save is cancelled (ffmpeg killed, its part file removed). Queued ones are dropped.
static void save_stop()
{
    for (SaveQueue *q : g_save_lanes) {
        if (!q->thread) continue;
        AcquireSRWLockExclusive(&q->lock);
        q->stop = true;
        WakeConditionVariable(&q->wake);
        ReleaseSRWLockExclusive(&q->lock);
    }
    for (SaveQueue *q : g_save_lanes) {
        if (!q->thread) continue;
        if (WaitForSingleObject(q->thread, 5000) != WAIT_OBJECT_0) log_line("save: a worker didn't stop in time");
        CloseHandle(q->thread);
        q->thread = 0;
    }
}

// Splits on tabs, keeping empty fields (saved.tsv here, sessions.txt in sessions.cpp). Returns how many.
static i32 split_tabs(char *s, char **fields, i32 max)
{
    i32 n = 0;
    fields[n++] = s;
    while (n < max && (s = strchr(s, '	')) != 0) {
        *s++ = 0;
        fields[n++] = s;
    }
    return n;
}

// What's been saved from the buffer, for the timeline: <local_dir>\saved.tsv, a line per clip or session,
// "from_us <tab> to_us <tab> clip|session <tab> path". Appended as saves finish; lines older than 30 days are dropped
// when it's read.
static const i64 SAVED_KEEP_US = 30LL * 86400 * 1000000;

static void saved_write_all()
{
    const Saving &sv = g_app.saving;
    Path file = path_join(g_app.paths.local_dir, L"saved.tsv");
    FILE *f = file_new(file);
    if (!f) return;
    for (i32 i = 0; i < sv.saved_count; i++) {
        const SavedRange &r = sv.saved[i];
        fprintf(f, "%lld\t%lld\t%s\t%s\n", (long long)r.from_us, (long long)r.to_us,
                r.kind == SAVE_SESSION ? "session" : "clip", r.path);
    }
    file_new_done(f, file);
}

static void saved_load()
{
    Saving &sv = g_app.saving;
    if (sv.saved_loaded) return;
    sv.saved_loaded = true;
    FILE *f = _wfopen(path_join(g_app.paths.local_dir, L"saved.tsv").s, L"rb");
    if (!f) return;
    i64 oldest = now_us() - SAVED_KEEP_US;
    bool dropped = false;
    char line[700];
    while (fgets(line, sizeof line, f)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = 0;
        char *fl[4];
        if (split_tabs(line, fl, COUNT(fl)) != 4) continue;
        SavedRange r = {};
        r.from_us = strtoll(fl[0], 0, 10);
        r.to_us = strtoll(fl[1], 0, 10);
        r.kind = !strcmp(fl[2], "session") ? SAVE_SESSION : SAVE_CLIP;
        str_set(r.path, fl[3]);
        if (r.to_us <= r.from_us || r.to_us < oldest) {
            dropped = true;
            continue;
        }
        if (sv.saved_count == COUNT(sv.saved)) { // full: the oldest goes
            memmove(sv.saved, sv.saved + 1, (COUNT(sv.saved) - 1) * sizeof sv.saved[0]);
            sv.saved_count--;
            dropped = true;
        }
        sv.saved[sv.saved_count++] = r;
    }
    fclose(f);
    if (dropped) saved_write_all();
}

static void saved_add(SaveKind kind, i64 from_us, i64 to_us, const char *path)
{
    if (kind != SAVE_CLIP && kind != SAVE_SESSION) return;
    Saving &sv = g_app.saving;
    saved_load();
    bool full = sv.saved_count == COUNT(sv.saved);
    if (full) {
        memmove(sv.saved, sv.saved + 1, (COUNT(sv.saved) - 1) * sizeof sv.saved[0]);
        sv.saved_count--;
    }
    SavedRange &r = sv.saved[sv.saved_count++];
    r = {};
    r.from_us = from_us;
    r.to_us = to_us;
    r.kind = kind;
    str_set(r.path, path);
    if (full) {
        saved_write_all();
        return;
    }
    FILE *f = _wfopen(path_join(g_app.paths.local_dir, L"saved.tsv").s, L"ab");
    if (!f) {
        log_line("saving: couldn't add to saved.tsv (%d)", errno);
        return;
    }
    fprintf(f, "%lld\t%lld\t%s\t%s\n", (long long)from_us, (long long)to_us, kind == SAVE_SESSION ? "session" : "clip", path);
    fclose(f);
}

// A saved file renamed: saved.tsv follows it, so the timeline still lists it.
static void saved_renamed(const wchar_t *from, const wchar_t *to)
{
    Saving &sv = g_app.saving;
    saved_load();
    char was[1040], now[1040];
    wide_to_utf8(from, was, sizeof was);
    wide_to_utf8(to, now, sizeof now);
    bool hit = false;
    for (i32 i = 0; i < sv.saved_count; i++) {
        SavedRange &r = sv.saved[i];
        if (_stricmp(r.path, was)) continue;
        str_set(r.path, now);
        r.gone = false;
        hit = true;
    }
    if (hit) saved_write_all();
}

static void lib_wake_post(); // player.cpp

// The look for saves whose file has gone, on a worker: a sleeping drive or a network folder would hold up the UI.
// The UI hands it the paths and takes the answers back on a later call. `busy` belongs to the worker while set.
struct SavedLook {
    volatile LONG busy;
    bool          done;
    i32           count;
    char          path[COUNT(Saving{}.saved)][512];
    bool          gone[COUNT(Saving{}.saved)];
};
static SavedLook g_saved_look;

static DWORD WINAPI saved_look_work(void *)
{
    SavedLook &k = g_saved_look;
    bool changed = false;
    for (i32 i = 0; i < k.count; i++) {
        wchar_t w[MAX_PATH * 2];
        utf8_to_wide(k.path[i], w, COUNT(w));
        bool gone = GetFileAttributesW(w) == INVALID_FILE_ATTRIBUTES;
        changed |= gone != k.gone[i];
        k.gone[i] = gone;
    }
    k.done = true;
    InterlockedExchange(&k.busy, 0);
    if (changed) lib_wake_post();
    return 0;
}

// Marks the saves whose file has been deleted or renamed, looked for at most every few seconds (the timeline calls
// it). A save whose place in the list moved while the worker looked keeps its mark until the next look.
static void saved_check()
{
    Saving &sv = g_app.saving;
    SavedLook &k = g_saved_look;
    saved_load();
    if (k.busy) return;
    if (k.done) {
        for (i32 i = 0; i < k.count && i < sv.saved_count; i++)
            if (!strcmp(k.path[i], sv.saved[i].path)) sv.saved[i].gone = k.gone[i];
        k.done = false;
    }
    u64 t = GetTickCount64();
    if (sv.saved_checked && t - sv.saved_checked < 3000) return;
    sv.saved_checked = t;
    if (!sv.saved_count) return;
    k.count = sv.saved_count;
    for (i32 i = 0; i < k.count; i++) {
        memcpy(k.path[i], sv.saved[i].path, sizeof k.path[i]);
        k.gone[i] = sv.saved[i].gone;
    }
    k.busy = 1;
    if (!QueueUserWorkItem(saved_look_work, 0, WT_EXECUTEDEFAULT)) k.busy = 0;
}

static void toast_saved(SaveKind kind, const char *path, const char *game, const char *game_exe); // toast.cpp
static void toast_save_failed(SaveKind kind, const char *why);
static void render_on_save(u32 id, i64 what, const char *text); // render.cpp
static void wave_after_save(const char *path); // wave.cpp
static bool wave_queue_busy();                 // wave.cpp

// Whether a saved file's waveform is still being measured
static bool after_save_busy() { return wave_queue_busy(); }

// Whether a finished save of `kind` says Clip saved (sound and popup). A link isn't a saved file, and a
// Share's copy says Share ready when Share ends instead.
static bool save_announced(SaveKind kind) { return kind != SAVE_LINK && kind != SAVE_SHARE; }

static void gpu_report_saved(const char *path8); // gpureport.cpp

static void save_on_event(const Event &e)
{
    u32 id = (u32)(e.b & 0xffffffff);
    i64 value = e.b >> 32;
    if (e.a >= SAVE_EV_DONE) pending_drop(id); // ended, one way or another: not to be made again
    if (e.a == SAVE_EV_PATH) pending_named(id, e.text);
    SaveJobView *v = save_view(id);
    if (!v) return;
    if (v->kind == SAVE_RENDER && e.a >= SAVE_EV_DONE) {
        // Not a saved file: render.cpp swaps it in, nothing is announced
        v->state = e.a == SAVE_EV_DONE ? SAVE_DONE : e.a == SAVE_EV_FAILED ? SAVE_FAILED : SAVE_CANCELLED;
        g_app.saving.jobs_running--;
        if (e.a == SAVE_EV_FAILED) log_line("save %u: render failed: %s", id, e.text);
        render_on_save(id, e.a, e.text);
        return;
    }
    switch (e.a) {
    case SAVE_EV_STARTED: v->state = SAVE_RUNNING; break;
    case SAVE_EV_PATH: str_set(v->path, e.text); break;
    case SAVE_EV_GAME: str_set(v->game, e.text); break;
    case SAVE_EV_GAME_EXE: str_set(v->game_exe, e.text); break;
    case SAVE_EV_METHOD: str_set(v->method, e.text); break;
    case SAVE_EV_PROGRESS: v->progress = (f32)value / 1000.0f; break;
    case SAVE_EV_DONE:
        v->state = SAVE_DONE;
        v->progress = 1;
        str_set(v->path, e.text);
        if (v->kind != SAVE_LINK) str_set(g_app.saving.last_saved, e.text);
        g_app.saving.jobs_running--;
        log_line("save %u: saved %s", id, log_tag(e.text).s);
        saved_add(v->kind, v->from_us, v->to_us, e.text);
        if (v->kind == SAVE_CLIP || v->kind == SAVE_SESSION || v->kind == SAVE_KEEP) {
            wave_after_save(e.text);
            gpu_report_saved(e.text);
        }
        pipe_saved(v->kind, true, e.text, v);
        if (v->quiet) break;
        if (v->announce) sound_event(v->kind == SAVE_SESSION ? SOUND_SESSION_SAVED : SOUND_CLIP_SAVED);
        toast_saved(v->kind, e.text, v->game, v->game_exe);
        break;
    case SAVE_EV_FAILED:
        v->state = SAVE_FAILED;
        str_set(v->error, e.text);
        g_app.saving.jobs_running--;
        log_line("save %u: failed: %s", id, e.text);
        pipe_saved(v->kind, false, e.text, v);
        if (v->quiet) break;
        if (v->kind != SAVE_LINK) sound_event(SOUND_FAILED);
        toast_save_failed(v->kind, e.text);
        break;
    case SAVE_EV_CANCELLED:
        v->state = SAVE_CANCELLED;
        g_app.saving.jobs_running--;
        log_line("save %u: cancelled", id);
        break;
    }
}
