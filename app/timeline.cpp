// Timeline: the buffer on a zoomable, pannable bar, a range picked on it, and Save / Edit / Session. The preview
// sits top left: a still frame at the playhead, or the footage playing with its sound after Play.
//
// Two workers, neither touching g_app:
// - the index worker reads the buffer (buffer_read) every 3 s while the screen is shown: from a copy of its last
//   read it reads only the folders that changed, and the whole buffer after a prune. There are two heap blocks of
//   BufferIdx (about 8 MB each): the main thread draws from one while the worker fills the other, and they swap
//   on EV_TIMELINE. A third holds the worker's copy. All are freed while the screen isn't shown.
// - the preview worker has an export worker read one small frame of the segment under the wanted time (the newest
//   request wins) and hands back BGRA pixels. The main thread uploads them as D3D11 textures and keeps the last few.
//
// Rows, top to bottom: the time ruler, what has been saved (saved.tsv; a click selects it, a double-click plays it,
// a right click has the Library's menu), the game being played (from activity.tsv, a band per game in its
// colour), the video (gaps in recording are gaps; frames along it once zoomed in), then one row per app that made
// sound (every stream of one exe on one row; a stream lasts while the app plays sound, plus 30 s).

enum TimelineEventKind : i64 {
    TL_EV_INDEX,   // b = how long the read took, ms
    TL_EV_PREVIEW, // a frame (or a failure) is waiting in g_tl
    TL_EV_PEAKS,   // waveform reads are waiting in g_tl_peak_io
    TL_EV_WAVES,   // waveform chunks were built for streams that had none (g_tl_wavew.built)
};

// Timeline::erase_step; LEFT: the job ended with files still there, held open by another program
enum { TL_ERASE_NONE, TL_ERASE_RUNNING, TL_ERASE_DONE, TL_ERASE_FAILED, TL_ERASE_LEFT };

enum { TL_FRAME_W = 640, TL_FRAME_H = 360, TL_FRAME_BYTES = TL_FRAME_W * TL_FRAME_H * 4 };

static const i64 TL_SEC = 1000000;
static const i64 TL_MIN_SPAN = 10 * TL_SEC;
static const i64 TL_DAY = 24 * 3600 * TL_SEC;
static const i64 TL_DEFAULT_SPAN = 3600 * TL_SEC;

struct TlPreviewReq {
    i64  key;
    bool exact;  // the frame at `offset`; otherwise the segment's first keyframe, which is much quicker
    f32  near_s; // not exact, from the full recording: the nearest picture the decoder pool has ready to `offset`
    f64  offset; // seconds into the segment file
    Path file;
};

// Keyframes asked for in a batch (timeline_keyframes): at most this many queued, being read or read and not taken.
enum { TL_BATCH_MAX = 20, TL_BATCH_THREADS = 4 };

struct TlBatchDone {
    i64 key;
    u8 *px; // TL_FRAME_BYTES from malloc, the main thread frees it; 0 when no frame was read
};

// The only data shared between the main thread and the workers, always under `lock`.
struct TlShared {
    SRWLOCK            lock;
    CONDITION_VARIABLE index_wake, preview_wake, batch_wake;
    HANDLE             index_thread, preview_thread; // started on first use; main thread only
    bool               index_want;
    Path               buffer_dir;
    BufferIdx         *spare; // the block the worker fills next; 0 while it's filling it
    BufferIdx         *ready; // filled, not taken by the main thread yet
    Path               ready_dir; // the folder `ready` was read from
    u64                ready_since; // GetTickCount64 when its read began
    bool               preview_want;
    TlPreviewReq       req;
    bool               result_ready, result_ok;
    i64                result_key;
    u8                 result_px[TL_FRAME_BYTES];
    HANDLE             batch_threads[TL_BATCH_THREADS]; // started on first use; main thread only
    TlPreviewReq       batch_q[TL_BATCH_MAX];           // waiting for a batch worker, oldest first
    i32                batch_n;
    TlBatchDone        batch_done[TL_BATCH_MAX];
    i32                batch_done_n;
    // The full-resolution frame at rest (tl_sharp_thread): the newest ask, and the answer to the one before
    HANDLE             sharp_thread; // started on first use; main thread only
    CONDITION_VARIABLE sharp_wake;
    bool               sharp_want;
    TlPreviewReq       sharp_req;
    i32                sharp_req_w, sharp_req_h;
    bool               sharp_ready;
    i64                sharp_key;
    u8                *sharp_px; // sharp_w x sharp_h BGRA from malloc, letterboxed; 0 when no frame was read
    i32                sharp_w, sharp_h;
    f64                sharp_ms; // from the ask to the answer
};

static TlShared g_tl;

static i64 g_tl_mark_show; // `show timeline-at`: the marker whose note to open, by its time; 0 = none
static bool g_tl_session_show; // `show session`: open the save panel's Session tab
static bool g_tl_time_show;   // `show time`: open the box that sets In

// Main thread: when the index was last used off the Timeline screen (timeline_keyframe, timeline_keyframes). The
// tick keeps it for TL_KEEP_MS after that, so a caller that keeps asking never sees it freed and read whole again.
static u64 g_tl_used_at;
enum { TL_KEEP_MS = 60000 };

// Main thread only: the batch's keys asked for and not taken back yet, and those that gave no frame (the last
// TL_BATCH_MAX of them, not asked again until the screen is left).
static i64 g_tl_batch_asked[TL_BATCH_MAX], g_tl_batch_failed[TL_BATCH_MAX];
static i32 g_tl_batch_asked_n, g_tl_batch_failed_n;

// Takes `key` off the asked list.
static void tl_batch_unask(i64 key)
{
    for (i32 k = 0; k < g_tl_batch_asked_n; k++)
        if (g_tl_batch_asked[k] == key) {
            g_tl_batch_asked[k] = g_tl_batch_asked[--g_tl_batch_asked_n];
            return;
        }
}

// ---------------------------------------------------------------------------------------------------------------
// Workers

static BufferIdx *tl_alloc_idx()
{
    return (BufferIdx *)VirtualAlloc(0, sizeof(BufferIdx), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}

static DWORD WINAPI tl_index_thread(void *)
{
    static Path dir;
    for (;;) {
        AcquireSRWLockExclusive(&g_tl.lock);
        while (!g_tl.index_want || !g_tl.spare) SleepConditionVariableSRW(&g_tl.index_wake, &g_tl.lock, INFINITE, 0);
        BufferIdx *b = g_tl.spare;
        g_tl.spare = 0;
        g_tl.index_want = false;
        dir = g_tl.buffer_dir;
        ReleaseSRWLockExclusive(&g_tl.lock);

        u64 started = GetTickCount64();
        bool full = true;
        buffer_read_cached(dir, b, &full);
        u64 ms = GetTickCount64() - started;
        AcquireSRWLockExclusive(&g_tl.lock);
        g_tl.ready = b;
        g_tl.ready_dir = dir;
        g_tl.ready_since = started;
        ReleaseSRWLockExclusive(&g_tl.lock);
        if (full || ms >= 500) DEV_LOG("timeline: %s buffer read in %llu ms", full ? "full" : "partial", ms);
        Event e = {};
        e.kind = EV_TIMELINE;
        e.a = TL_EV_INDEX;
        e.b = (i64)ms;
        event_post(e);
    }
}

// Frames read, decoded on the GPU and on the CPU, for the tests
static volatile LONG g_tl_frames_gpu, g_tl_frames_cpu;
// The preview thread's asks, for the tests: their round trips and where the worker's time went, summed
static ScrubTimes g_tl_took;
static i32        g_tl_took_n;
static f64        g_tl_ask_ms;

// One frame, fitted and letterboxed on black to TL_FRAME_W x TL_FRAME_H BGRA, read by the scrub worker of `link`,
// on the GPU with `hw`.
static bool tl_extract(const TlPreviewReq &r, u8 *px, ScrubLink *link, bool hw)
{
    ScrubAsk a = {};
    a.file = r.file;
    a.at = r.exact || r.near_s > 0 ? r.offset : 0;
    a.near_s = r.near_s;
    a.max_w = TL_FRAME_W;
    a.max_h = TL_FRAME_H;
    // A segment's keyframe alone is one frame of a file not read before: quicker on the CPU, and not worth moving
    // the decoder pool to a new file for
    bool key = !r.exact && r.near_s == 0;
    a.hw = hw && !key;
    a.pool = !key;
    ScrubAnswer ans;
    u8 *f = 0;
    f64 t0 = scrub_ms();
    bool asked = scrub_ask(link, a, &ans, &f);
    InterlockedIncrement(ans.gpu ? &g_tl_frames_gpu : &g_tl_frames_cpu);
    if (asked && link == &g_scrub) { // the preview thread's alone
        g_tl_ask_ms += scrub_ms() - t0;
        g_tl_took.open += ans.took.open;
        g_tl_took.decode += ans.took.decode;
        g_tl_took.down += ans.took.down;
        g_tl_took.scale += ans.took.scale;
        g_tl_took.decoded += ans.took.decoded;
        g_tl_took_n++;
    }
    if (!asked) {
        char f8[MAX_PATH * 3];
        wide_to_utf8(r.file.s, f8, sizeof f8);
        log_line("timeline: no preview frame from %s at %.3f s: %s", f8, r.offset, ans.err);
        return false;
    }
    i32 w = ans.w, h = ans.h;
    for (i32 i = 0; i < TL_FRAME_W * TL_FRAME_H; i++) ((u32 *)px)[i] = 0xff000000;
    i32 x0 = (TL_FRAME_W - w) / 2, y0 = (TL_FRAME_H - h) / 2;
    for (i32 y = 0; y < h; y++)
        memcpy(px + ((size_t)(y0 + y) * TL_FRAME_W + x0) * 4, f + (size_t)y * w * 4, (size_t)w * 4);
    free(f);
    return true;
}

static DWORD WINAPI tl_preview_thread(void *)
{
    static TlPreviewReq req;
    static u8 px[TL_FRAME_BYTES];
    for (;;) {
        AcquireSRWLockExclusive(&g_tl.lock);
        while (!g_tl.preview_want) SleepConditionVariableSRW(&g_tl.preview_wake, &g_tl.lock, INFINITE, 0);
        req = g_tl.req;
        g_tl.preview_want = false;
        ReleaseSRWLockExclusive(&g_tl.lock);

        bool ok = tl_extract(req, px, &g_scrub, true);
        AcquireSRWLockExclusive(&g_tl.lock);
        if (ok) memcpy(g_tl.result_px, px, TL_FRAME_BYTES);
        g_tl.result_ok = ok;
        g_tl.result_key = req.key;
        g_tl.result_ready = true;
        ReleaseSRWLockExclusive(&g_tl.lock);
        Event e = {};
        e.kind = EV_TIMELINE;
        e.a = TL_EV_PREVIEW;
        event_post(e);
    }
}

// The preview's frame at rest, from the full recording at the preview's size in pixels, on the GPU, by a scrub
// worker of its own, so it's read while the preview thread reads the small exact frame. An answer to an ask that a
// newer one has replaced is dropped.
static ScrubLink g_tl_sharp_scrub;

static DWORD WINAPI tl_sharp_thread(void *)
{
    static TlPreviewReq r;
    for (;;) {
        AcquireSRWLockExclusive(&g_tl.lock);
        while (!g_tl.sharp_want) SleepConditionVariableSRW(&g_tl.sharp_wake, &g_tl.lock, INFINITE, 0);
        r = g_tl.sharp_req;
        i32 cw = g_tl.sharp_req_w, ch = g_tl.sharp_req_h;
        g_tl.sharp_want = false;
        ReleaseSRWLockExclusive(&g_tl.lock);

        f64 t0 = scrub_ms();
        ScrubAsk a = {};
        a.file = r.file;
        a.at = r.offset;
        a.max_w = cw;
        a.max_h = ch;
        a.hw = 1;
        ScrubAnswer ans;
        u8 *f = 0, *px = 0;
        if (scrub_ask(&g_tl_sharp_scrub, a, &ans, &f)) {
            px = (u8 *)malloc((size_t)cw * ch * 4);
            if (px) {
                for (i32 i = 0; i < cw * ch; i++) ((u32 *)px)[i] = 0xff000000;
                i32 x0 = (cw - ans.w) / 2, y0 = (ch - ans.h) / 2;
                for (i32 y = 0; y < ans.h; y++)
                    memcpy(px + ((size_t)(y0 + y) * cw + x0) * 4, f + (size_t)y * ans.w * 4, (size_t)ans.w * 4);
            }
            free(f);
        } else {
            DEV_LOG("timeline: no full-resolution frame at %.3f s: %s", r.offset, ans.err);
        }
        f64 ms = scrub_ms() - t0;
        AcquireSRWLockExclusive(&g_tl.lock);
        if (g_tl.sharp_want) { // moved on meanwhile
            ReleaseSRWLockExclusive(&g_tl.lock);
            free(px);
            continue;
        }
        free(g_tl.sharp_px);
        g_tl.sharp_px = px;
        g_tl.sharp_key = r.key;
        g_tl.sharp_w = cw;
        g_tl.sharp_h = ch;
        g_tl.sharp_ms = ms;
        g_tl.sharp_ready = true;
        ReleaseSRWLockExclusive(&g_tl.lock);
        Event e = {};
        e.kind = EV_TIMELINE;
        e.a = TL_EV_PREVIEW;
        event_post(e);
    }
}

// TL_BATCH_THREADS of these read the batch's keyframes, each with its own scrub worker. A keyframe is one frame of
// a file not read before, quicker on the CPU than with a GPU decoder set up for it.
static ScrubLink g_tl_batch_scrub[TL_BATCH_THREADS];

static DWORD WINAPI tl_batch_thread(void *arg)
{
    ScrubLink *link = &g_tl_batch_scrub[(intptr_t)arg];
    TlPreviewReq req;
    for (;;) {
        AcquireSRWLockExclusive(&g_tl.lock);
        while (!g_tl.batch_n) SleepConditionVariableSRW(&g_tl.batch_wake, &g_tl.lock, INFINITE, 0);
        req = g_tl.batch_q[0];
        g_tl.batch_n--;
        memmove(g_tl.batch_q, g_tl.batch_q + 1, g_tl.batch_n * sizeof g_tl.batch_q[0]);
        ReleaseSRWLockExclusive(&g_tl.lock);

        u8 *px = (u8 *)malloc(TL_FRAME_BYTES);
        if (px && !tl_extract(req, px, link, false)) {
            free(px);
            px = 0;
        }
        AcquireSRWLockExclusive(&g_tl.lock);
        // Never full: the main thread keeps queued, running and done together at TL_BATCH_MAX at most
        g_tl.batch_done[g_tl.batch_done_n++] = {req.key, px};
        ReleaseSRWLockExclusive(&g_tl.lock);
        Event e = {};
        e.kind = EV_TIMELINE;
        e.a = TL_EV_PREVIEW;
        event_post(e);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Main thread: the index

static void tl_index_in(BufferIdx *fresh, const Path &dir, u64 since, i64 ms);

// The Timeline opens on the index the keeper holds (buffer_cache_peek), drawn at once; a read of what changed since
// is asked for alongside.
static void tl_ask_index()
{
    Timeline &tl = g_app.timeline;
    const Path &dir = tl.folder.s[0] ? tl.folder : g_app.config.buffer_dir;
    if (!tl.idx) {
        BufferIdx *a = tl_alloc_idx(), *b = tl_alloc_idx();
        if (!a || !b) {
            log_line("timeline: out of memory for the buffer index");
            if (a) VirtualFree(a, 0, MEM_RELEASE); // nothing read into them yet
            if (b) VirtualFree(b, 0, MEM_RELEASE);
            return;
        }
        tl.loaded = false;
        AcquireSRWLockExclusive(&g_tl.lock);
        g_tl.spare = b;
        ReleaseSRWLockExclusive(&g_tl.lock);
        u64 at;
        if (buffer_cache_peek(dir, a, &at)) tl_index_in(a, dir, at, 0);
        else tl.idx = a; // empty until the first read lands
    }
    AcquireSRWLockExclusive(&g_tl.lock);
    g_tl.index_want = true;
    g_tl.buffer_dir = dir;
    WakeConditionVariable(&g_tl.index_wake);
    ReleaseSRWLockExclusive(&g_tl.lock);
    if (!g_tl.index_thread) g_tl.index_thread = thread_start(tl_index_thread, 0);
}

// Sound rows are grouped by kind: the mic, then games, chat, and other apps.
static i32 tl_row_group(const TimelineRow &r) { return r.kind; }

// One row per exe, by group, and within a group in the order they were first heard.
static void tl_make_rows()
{
    Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    tl.row_count = 0;
    for (i32 s = 0; s < b.stream_count && s < COUNT(tl.stream_row); s++) {
        const AudioStreamInfo &st = b.streams[s];
        const char *exe = st.mic ? "mic" : st.exe;
        tl.stream_row[s] = -1;
        if (!st.seg_count) continue;
        if (!st.mic && audio_category_at(g_app.config, exe, st.path) == CAT_IGNORED) continue;
        i32 r = 0;
        while (r < tl.row_count && strcmp(tl.rows[r].exe, exe)) r++;
        if (r == tl.row_count) {
            if (r == COUNT(tl.rows)) continue;
            TimelineRow *row = &tl.rows[tl.row_count++];
            str_set(row->exe, exe);
            if (st.mic) str_set(row->name, "Mic");
            else audio_display_name(g_app.config, exe, row->name, sizeof row->name);
            AppCategory cat = st.mic ? CAT_NONE : audio_category_at(g_app.config, exe, st.path);
            row->kind = st.mic ? KIND_MIC : cat == CAT_GAME ? KIND_GAME : cat == CAT_COMMUNICATION ? KIND_CHAT : KIND_APP;
        }
        tl.stream_row[s] = (i16)r;
    }
    // Stable insertion sort by group, remapping stream_row as rows move.
    i32 order[COUNT(tl.rows)];
    for (i32 i = 0; i < tl.row_count; i++) order[i] = i;
    for (i32 i = 1; i < tl.row_count; i++) {
        TimelineRow row = tl.rows[i];
        i32 old = order[i], j = i;
        for (; j > 0 && tl_row_group(row) < tl_row_group(tl.rows[j - 1]); j--) {
            tl.rows[j] = tl.rows[j - 1];
            order[j] = order[j - 1];
        }
        tl.rows[j] = row;
        order[j] = old;
    }
    i32 moved_to[COUNT(tl.rows)];
    for (i32 i = 0; i < tl.row_count; i++) moved_to[order[i]] = i;
    for (i32 s = 0; s < b.stream_count && s < COUNT(tl.stream_row); s++)
        if (tl.stream_row[s] >= 0) tl.stream_row[s] = (i16)moved_to[tl.stream_row[s]];
}

static void tl_runs_take(const BufferIdx &b);
static void tl_colours_take(const BufferIdx &b);
static void tl_col_bg_tick(bool strip_shown);
static void tl_peak_sums_take(const BufferIdx &b);
static void tl_drawn_free();
static void tl_quick_frames();
static void tl_index_landed(u64 since);
static void ui_grain_over(ImDrawList *dl, ImVec2 a0, ImVec2 a1); // ui.cpp

static void tl_take_index(i64 ms)
{
    FRAME_PART("timeline index swap");
    Timeline &tl = g_app.timeline;
    AcquireSRWLockExclusive(&g_tl.lock);
    BufferIdx *fresh = g_tl.ready;
    Path dir = g_tl.ready_dir;
    u64 since = g_tl.ready_since;
    if (fresh) {
        g_tl.ready = 0;
        g_tl.spare = tl.idx; // the one drawn so far is filled next
        if (g_tl.index_want) WakeConditionVariable(&g_tl.index_wake); // asked for while that one was read
    }
    ReleaseSRWLockExclusive(&g_tl.lock);
    if (fresh) tl_index_in(fresh, dir, since, ms);
}

// `fresh`, read of `dir` from tick `since` on in `ms` (0: the keeper's), is the index drawn from now on
static void tl_index_in(BufferIdx *fresh, const Path &dir, u64 since, i64 ms)
{
    Timeline &tl = g_app.timeline;
    tl.idx_dir = dir;
    if (!tl.loaded) {
        tl.failed_key = 0; // a frame that failed may have been asked of the folder shown before
        char took[48] = "opened on the kept index";
        if (ms) snprintf(took, sizeof took, "buffer read in %lld ms", ms);
        log_line("timeline: %s: %d video segments in %d runs, %d audio streams, %d activity lines", took,
                 fresh->seg_count, fresh->run_count, fresh->stream_count, fresh->activity_count);
    }
    tl_runs_take(*fresh);
    tl_colours_take(*fresh);
    tl_peak_sums_take(*fresh);
    tl.idx = fresh;
    tl_index_landed(since);
    tl_make_rows();
}

static void tl_play_stop();
static void tl_play_close();
static void adv_cam_sweep(); // adv_editor.cpp
static void tl_frames_drop();

// Whether the index is of the folder shown and as new as what's picked. Until it is, nothing picked is moved to fit it
// or saved; what it holds may still be drawn.
static bool tl_index_current()
{
    const Timeline &tl = g_app.timeline;
    return tl.idx && tl.loaded && !tl.behind_ms;
}

// Footage was picked that the index may not have: an index kept while the Timeline is hidden isn't read again, and the
// keeper's, which a closed Timeline opens on, is up to BUF_KEEP_MS old. Asks for a read now.
static void tl_index_behind()
{
    Timeline &tl = g_app.timeline;
    tl.behind_ms = GetTickCount64();
    tl_ask_index();
}

// The read begun at `since` is the index drawn from now on
static void tl_index_landed(u64 since)
{
    Timeline &tl = g_app.timeline;
    tl.loaded = true;
    if (since >= tl.behind_ms) tl.behind_ms = 0;
    if (tl_index_current()) tl_quick_frames();
}

// The index is of a folder that isn't shown any more: Play, whose list is of that folder, closes, and nothing is
// drawn until the index of the folder shown is read.
static void tl_index_drop()
{
    Timeline &tl = g_app.timeline;
    tl_play_close();
    if (!tl.idx) return;
    tl.loaded = false;
    tl_frames_drop();
    tl_drawn_free();
    tl_ask_index();
}

// Every frame: whether the folder shown is still the one the index was read from. The buffer's folder changes when
// it's moved.
static void tl_folder_check()
{
    Timeline &tl = g_app.timeline;
    const Path &shown = tl.folder.s[0] ? tl.folder : g_app.config.buffer_dir;
    if (tl.idx && tl.loaded && _wcsicmp(tl.idx_dir.s, shown.s)) tl_index_drop();
}

// Opens the timeline on a stretch of the buffer, to look at it before saving: the stretch is selected and fills
// the view, the playhead is at its start, and the session box has its name. The session popup's Review, and the
// unsaved sessions in the Library. `folder` is where the footage is: the Timeline shows that folder until it's left.
static void timeline_review(i64 from_us, i64 to_us, const char *name, const Path &folder)
{
    Timeline &tl = g_app.timeline;
    if (to_us <= from_us) return;
    tl_play_stop();
    tl_play_close(); // its list is of the folder shown
    tl.folder = _wcsicmp(folder.s, g_app.config.buffer_dir.s) ? folder : Path{};
    if (tl.idx && _wcsicmp(tl.idx_dir.s, tl.folder.s[0] ? tl.folder.s : g_app.config.buffer_dir.s)) tl_index_drop();
    tl_index_behind();
    i64 span = to_us - from_us;
    tl.sel_in = from_us;
    tl.sel_out = to_us;
    tl.follow = false;
    tl.view_span_us = span + span / 5; // a tenth of room each side
    if (tl.view_span_us < TL_MIN_SPAN) tl.view_span_us = TL_MIN_SPAN;
    tl.view_end_us = to_us + (tl.view_span_us - span) / 2;
    tl.playhead_us = from_us;
    str_set(tl.session_name, name);
    log_line("timeline: reviewing a session");
    g_app.ui.screen = SCREEN_TIMELINE;
    ui_wake(4);
}

// How the colour row and the bands behind the tracks are drawn. The colours are kept as read (prominent and
// average, media_colours) and these make what's drawn of them.
struct TlLook {
    // The mix and its lift (media_col_look): prominent 0.40, saturation times 1.10 and at least 0.30, brightness to
    // the power 0.85 then from 0.22 up, and at least 0.28 light
    MediaColLook col = {0.40f, 1.10f, 0.30f, 0.85f, 0.22f, 0.28f};
    f32 blur_s = 1.16f;      // the colours blurred along the footage, this many seconds either side, 0 to 10
    f32 grain = 1.0f;        // the grain's strength, 0 (none) to 3
    f32 grain_ms = 8.6f;     // a grain texel's length of footage in ms, 1 to 50 (about 2 px at the closest zoom)
    f32 grain_fade = 12.0f;  // zoomed out this many halvings past the grain's finest, it has faded to even, 1 to 12
    f32 border = 0.38f;      // the colour row's outline's opacity, 0 to 1
    f32 band = 0.0148f;      // the lit bands' opacity behind the tracks (every other step of a tier), 0 to 0.15
    // A tier's bands (px at 100%): shown fully while this wide or wider, crossfading to the next tier up below it,
    // gone under band_gone_px, so no band narrower than that shows
    f32 band_full_px = 160.0f, band_gone_px = 100.0f;
};
static TlLook g_tl_look;

// The look of the colours as the Video menu's sliders set it, each 0 to 3 with 1 `base` as it is. Brightness lifts
// the middle and dark tones (base.bright to its power: none at 0, more above 1). Vividness scales the saturation's
// lift and floor (grey at 0). Darkest allowed scales the dark lift and the light floor, so very dark scenes stay a
// colour (black allowed at 0).
static MediaColLook tl_col_look(const MediaColLook &base, f32 bright, f32 vivid, f32 dark)
{
    MediaColLook l = base;
    l.bright = powf(base.bright, ImClamp(bright, 0.f, 3.f));
    vivid = ImClamp(vivid, 0.f, 3.f);
    l.sat_lift = base.sat_lift * vivid;
    l.sat_floor = ImMin(1.f, base.sat_floor * vivid);
    dark = ImClamp(dark, 0.f, 3.f);
    l.dark_lift = ImMin(0.5f, base.dark_lift * dark);
    l.luma_floor = ImMin(1.f, base.luma_floor * dark);
    return l;
}

// The recorder's live picture (livepic.cpp), w x h; asking for it is what makes the recorder copy frames, so the
// Timeline asks only while it's live and on screen. 0 when none came in the last second.
// The live picture's colours over the last seconds, for the colour strip's newest part: eased (a 0.4 s time
// constant) so a busy picture doesn't flicker, kept every 100 ms
struct TlLiveCol {
    i64 t;       // now_us() when taken
    f32 rgb[3];  // its prominent colour, red, green and blue
    f32 avg[3];  // and its average
};
enum { TL_LIVE_COLS = 256 };
static TlLiveCol g_tl_lc[TL_LIVE_COLS];
static i32       g_tl_lc_at, g_tl_lc_n; // the next slot, and how many are kept
static TlLiveCol g_tl_lc_now;           // the eased colour now

static void tl_live_col_sample(const u8 prom_bgr[3], const u8 avg_bgr[3])
{
    i64 t = now_us();
    f32 in[6] = {(f32)prom_bgr[2], (f32)prom_bgr[1], (f32)prom_bgr[0],
                 (f32)avg_bgr[2],  (f32)avg_bgr[1],  (f32)avg_bgr[0]};
    f32 *now6[6] = {&g_tl_lc_now.rgb[0], &g_tl_lc_now.rgb[1], &g_tl_lc_now.rgb[2],
                    &g_tl_lc_now.avg[0], &g_tl_lc_now.avg[1], &g_tl_lc_now.avg[2]};
    bool fresh = !g_tl_lc_now.t || t - g_tl_lc_now.t > 2 * TL_SEC;
    f32 k = fresh ? 1 : 1 - expf(-(f32)(t - g_tl_lc_now.t) / 400000.0f);
    for (i32 i = 0; i < 6; i++) *now6[i] += (in[i] - *now6[i]) * k;
    g_tl_lc_now.t = t;
    i32 last = (g_tl_lc_at + TL_LIVE_COLS - 1) % TL_LIVE_COLS;
    if (g_tl_lc_n && t - g_tl_lc[last].t < 100000) return;
    g_tl_lc[g_tl_lc_at] = g_tl_lc_now;
    g_tl_lc_at = (g_tl_lc_at + 1) % TL_LIVE_COLS;
    if (g_tl_lc_n < TL_LIVE_COLS) g_tl_lc_n++;
}

// When the window draws next for the live picture, at `t` with the recorder's last picture put at `put`: when the
// next is due, a period after it and 2 ms for the copy, so each frame drawn for it has a new one; while one is late,
// every half period, and with none for a second (the picture still, or recording paused), every 100 ms.
static i64 tl_live_due(i64 t, i64 put)
{
    i64 due = put + LP_EVERY_MS * 1000 + 2000;
    if (due > t) return due;
    return t + (t - put > 1000000 ? 100000 : LP_EVERY_MS * 500);
}

static ID3D11ShaderResourceView *tl_live_picture(i32 *w, i32 *h)
{
    static ID3D11Texture2D *tex;
    static ID3D11ShaderResourceView *srv;
    static i32 tw, th;
    static i64 shown;
    static u32 px[LP_W * LP_H];
    if (!g_live && !live_attach(true)) return 0;
    u64 now = GetTickCount64();
    InterlockedExchange64(&g_live->want_tick, (LONG64)now);
    i64 t = now_us(), put = g_live->put_us, due = tl_live_due(t, put);
    if (!g_app.ui.frame_due || due < g_app.ui.frame_due) g_app.ui.frame_due = due;
    if (t - put > 1000000) return 0;
    i64 seq = g_live->seq;
    LONG cur = g_live->cur;
    MemoryBarrier();
    i32 pw = g_live->w[cur], ph = g_live->h[cur];
    if (seq != shown && pw > 0 && ph > 0 && pw <= LP_W && ph <= LP_H) {
        memcpy(px, g_live->px[cur], (size_t)pw * ph * 4);
        MemoryBarrier();
        if (g_live->seq - seq < 2) { // else the recorder came round to this buffer while it was read
            for (i32 i = 0; i < pw * ph; i++) px[i] |= 0xff000000u; // opaque, whatever the capture's alpha says
            // Its colours, from a 32 x 18 grid of it, as a segment's are read (media_colour), for the colour strip's
            // newest seconds
            static u32 grid[32 * 18];
            for (i32 gy = 0; gy < 18; gy++)
                for (i32 gx = 0; gx < 32; gx++) grid[gy * 32 + gx] = px[(gy * ph / 18) * pw + gx * pw / 32]; // BGRA
            u8 prom[3], avg[3];
            media_colours((const u8 *)grid, 32 * 18, prom, avg);
            tl_live_col_sample(prom, avg);
            if (!tex || pw != tw || ph != th) {
                gpu_release(srv);
                gpu_release(tex);
                gpu_texture_bgra(pw, ph, &tex, &srv);
                tw = pw, th = ph;
            }
            if (tex) g_gpu.context->UpdateSubresource(tex, 0, 0, px, (UINT)pw * 4, 0);
            shown = seq;
        }
    }
    *w = tw, *h = th;
    return srv;
}

// Lets go of the preview textures, and of the frames asked for and not read yet.
static void tl_frames_drop()
{
    Timeline &tl = g_app.timeline;
    for (i32 i = 0; i < COUNT(tl.frames); i++) {
        gpu_release(tl.frames[i].srv);
        tl.frames[i] = {};
    }
    tl.pending_key = tl.shown_key = tl.failed_key = 0;
    gpu_release(tl.sharp.srv);
    tl.sharp = {};
    tl.sharp_asked = 0;
    // The batch's queued keyframes are dropped; those being read come back and are let go
    AcquireSRWLockExclusive(&g_tl.lock);
    for (i32 i = 0; i < g_tl.batch_n; i++) tl_batch_unask(g_tl.batch_q[i].key);
    g_tl.batch_n = 0;
    ReleaseSRWLockExclusive(&g_tl.lock);
    g_tl_batch_failed_n = 0;
}

// Frees the index blocks and preview textures while the screen isn't shown (SPEC: hidden, the window holds nothing).
static void tl_release()
{
    Timeline &tl = g_app.timeline;
    tl_play_stop();
    tl_play_close();
    tl_frames_drop();
    if (!tl.idx) return;
    AcquireSRWLockExclusive(&g_tl.lock);
    BufferIdx *spare = g_tl.spare, *ready = g_tl.ready;
    bool idle = spare || ready; // otherwise the worker is reading into the second block
    if (idle) {
        g_tl.spare = g_tl.ready = 0;
        g_tl.index_want = false;
    }
    ReleaseSRWLockExclusive(&g_tl.lock);
    if (!idle) return; // next tick
    BufferIdx *all[] = {tl.idx, spare, ready};
    for (BufferIdx *b : all)
        if (b) {
            buffer_idx_free(b);
            VirtualFree(b, 0, MEM_RELEASE);
        }
    tl.idx = 0;
    tl.loaded = false;
    tl.row_count = 0;
    tl_drawn_free();
}

// ---------------------------------------------------------------------------------------------------------------
// Main thread: preview frames

static ID3D11ShaderResourceView *tl_upload(const u8 *px)
{
    return gpu_texture((const u32 *)px, TL_FRAME_W, TL_FRAME_H);
}

static TimelineFrame *tl_frame_find(i64 key)
{
    Timeline &tl = g_app.timeline;
    for (i32 i = 0; i < COUNT(tl.frames); i++)
        if (key && tl.frames[i].key == key) return &tl.frames[i];
    return 0;
}

// Puts a frame in the cache, in place of the least recently shown one (free slots first: their `used` is 0).
static void tl_frame_store(i64 key, ID3D11ShaderResourceView *srv)
{
    Timeline &tl = g_app.timeline;
    TimelineFrame *slot = &tl.frames[0];
    for (i32 i = 1; i < COUNT(tl.frames); i++)
        if (tl.frames[i].used < slot->used) slot = &tl.frames[i];
    gpu_release(slot->srv);
    slot->key = key;
    slot->srv = srv;
    slot->used = ++tl.frame_clock;
}

// The batch's keyframes that are back: into the cache, or onto the failed list.
static void tl_take_batch()
{
    Timeline &tl = g_app.timeline;
    TlBatchDone done[TL_BATCH_MAX];
    AcquireSRWLockExclusive(&g_tl.lock);
    i32 n = g_tl.batch_done_n;
    memcpy(done, g_tl.batch_done, n * sizeof done[0]);
    g_tl.batch_done_n = 0;
    ReleaseSRWLockExclusive(&g_tl.lock);
    for (i32 i = 0; i < n; i++) {
        tl_batch_unask(done[i].key);
        // Let go while the screen holds nothing (tl_release has run)
        ID3D11ShaderResourceView *srv = done[i].px && tl.idx ? tl_upload(done[i].px) : 0;
        free(done[i].px);
        if (srv) tl_frame_store(done[i].key, srv);
        else if (tl.idx) {
            if (g_tl_batch_failed_n == TL_BATCH_MAX) {
                memmove(g_tl_batch_failed, g_tl_batch_failed + 1, (TL_BATCH_MAX - 1) * sizeof g_tl_batch_failed[0]);
                g_tl_batch_failed_n--;
            }
            g_tl_batch_failed[g_tl_batch_failed_n++] = done[i].key;
        }
    }
}

// Takes the full-resolution frame at rest when it's the one still wanted
static void tl_take_sharp()
{
    Timeline &tl = g_app.timeline;
    AcquireSRWLockExclusive(&g_tl.lock);
    bool have = g_tl.sharp_ready;
    u8 *px = g_tl.sharp_px;
    i64 key = g_tl.sharp_key;
    i32 w = g_tl.sharp_w, h = g_tl.sharp_h;
    f64 ms = g_tl.sharp_ms;
    g_tl.sharp_px = 0;
    g_tl.sharp_ready = false;
    ReleaseSRWLockExclusive(&g_tl.lock);
    if (!have) return;
    if (key == tl.sharp_asked) {
        tl.sharp_asked = 0;
        ID3D11ShaderResourceView *srv = px ? gpu_texture((const u32 *)px, w, h) : 0;
        if (srv) {
            gpu_release(tl.sharp.srv);
            tl.sharp = {key, srv, 0};
            tl.sharp_w = w, tl.sharp_h = h;
            g_tl_sharp_ms_sum += ms;
            g_tl_sharp_n++;
            DEV_LOG("timeline: full-resolution frame %dx%d in %.0f ms", w, h, ms);
            ui_wake();
        }
    }
    free(px);
}

static void tl_take_preview()
{
    Timeline &tl = g_app.timeline;
    tl_take_batch();
    tl_take_sharp();
    AcquireSRWLockExclusive(&g_tl.lock);
    bool have = g_tl.result_ready, ok = g_tl.result_ok;
    i64 key = g_tl.result_key;
    ID3D11ShaderResourceView *srv = have && ok ? tl_upload(g_tl.result_px) : 0;
    g_tl.result_ready = false;
    ReleaseSRWLockExclusive(&g_tl.lock);
    if (!have) return;
    if (key == tl.pending_key) tl.pending_key = 0;
    if (!srv) {
        tl.failed_key = key; // not asked again until something else is wanted
        return;
    }
    tl_frame_store(key, srv);
}

// A preview's cache key: the time it shows, doubled, plus 1 for an exact frame. A keyframe preview is keyed by its
// segment's start, so hovering anywhere in one segment reuses it.
static i64 tl_frame_key(i64 t, bool exact) { return t * 2 + (exact ? 1 : 0); }

// A video segment's file in the buffer folder `dir`.
static Path tl_seg_file(const BufferIdx &b, const Path &dir, const VideoSeg &seg)
{
    wchar_t run[64], name[32];
    utf8_to_wide(b.runs[seg.run].name, run, COUNT(run));
    utf8_to_wide(seg.name, name, COUNT(name));
    return path_join(path_join(path_join(dir, L"video"), run), name);
}

static i32 tl_seg_at(const BufferIdx &b, i64 t)
{
    i32 lo = 0, hi = b.seg_count - 1, found = -1;
    while (lo <= hi) {
        i32 mid = (lo + hi) / 2;
        if (b.segs[mid].start_us <= t) { found = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    if (found >= 0 && t < b.segs[found].end_us) return found;
    return -1;
}

// The first segment ending after `t`.
static i32 tl_seg_after(const BufferIdx &b, i64 t)
{
    i32 lo = 0, hi = b.seg_count;
    while (lo < hi) {
        i32 mid = (lo + hi) / 2;
        if (b.segs[mid].end_us <= t) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

// The index with `dir`'s footage: the Timeline's when it was read from that folder, else the start-up read of a
// folder that isn't the buffer (sessions_away_index). Null while neither has it.
static const BufferIdx *tl_index_of(const Path &dir)
{
    const Timeline &tl = g_app.timeline;
    if (tl.idx && tl.loaded && !_wcsicmp(dir.s, tl.idx_dir.s)) return tl.idx;
    return sessions_away_index(dir);
}

// Exact frames to the frame, at 60 a second
static const i64 TL_EXACT_US = 1000000 / 60;

// Asks for the frame at `t` in `b`, the index of `dir`, unless it's cached or already asked for. Returns its key, 0
// if there's no footage there.
static i64 tl_want_frame_in(const BufferIdx &b, const Path &dir, i64 t, bool exact)
{
    Timeline &tl = g_app.timeline;
    i32 s = tl_seg_at(b, t);
    if (s < 0) return 0;
    const VideoSeg &seg = b.segs[s];
    Path file = tl_seg_file(b, dir, seg);
    // From the full recording a drag within one segment asks the decoder pool for the nearest picture it has ready
    // to `t`, and it goes on decoding toward `t` meanwhile; a drag across segments shows each one's keyframe
    static i32 last_seg = -1;
    bool nearest = !exact && s == last_seg;
    last_seg = s;
    i64 shown_t = exact || nearest ? t / TL_EXACT_US * TL_EXACT_US : seg.start_us;
    if (shown_t < seg.start_us) shown_t = seg.start_us;
    i64 key = tl_frame_key(shown_t, exact);
    TimelineFrame *f = tl_frame_find(key);
    if (f) {
        f->used = ++tl.frame_clock;
        return key;
    }
    if (key == tl.pending_key || key == tl.failed_key) return key;
    // Dragged across segments of the full recording, the keyframes come from the batch workers (tl_drag_ahead)
    if (!exact && !nearest && tl.drag == TL_DRAG_SEEK && tl.dragged) return key;

    AcquireSRWLockExclusive(&g_tl.lock);
    g_tl.req.key = key;
    g_tl.req.exact = exact;
    g_tl.req.near_s = nearest ? 0.1f : 0;
    g_tl.req.offset = (f64)(shown_t - seg.start_us) / 1e6;
    g_tl.req.file = file;
    g_tl.preview_want = true;
    WakeConditionVariable(&g_tl.preview_wake);
    ReleaseSRWLockExclusive(&g_tl.lock);
    if (!g_tl.preview_thread) g_tl.preview_thread = thread_start(tl_preview_thread, 0);
    tl.pending_key = key;
    return key;
}

// A dragged playhead held still this long is at rest: the exact frame, then the full-resolution one
static const f64 TL_REST_S = 0.15;

static bool tl_dragging() { return g_app.timeline.drag == TL_DRAG_SEEK && g_app.timeline.dragged; }

// Whether the preview pane asks for the exact frame at the playhead: not while the playhead is dragged and moving,
// when its segment's keyframe (or from the full recording, the nearest picture ready) shows instead.
static bool tl_preview_exact()
{
    const Timeline &tl = g_app.timeline;
    return !tl_dragging() || scrub_ms() / 1000 - tl.pv_rest_since >= TL_REST_S;
}

// Asks for the frame shown at rest, `key` (exact), from the full recording in `b`, the index of `dir`, at w x h
// pixels: the preview's size. Not when the small frame is as big, nor while scrub_light.
static void tl_sharp_want(const BufferIdx &b, const Path &dir, i64 key, i32 w, i32 h)
{
    Timeline &tl = g_app.timeline;
    w = ImMin(w, 3840) & ~1, h = ImMin(h, 2160) & ~1;
    if (w <= TL_FRAME_W || h <= TL_FRAME_H || scrub_light()) return;
    if (tl.sharp.key == key && tl.sharp_w == w && tl.sharp_h == h) return;
    if (tl.sharp_asked == key && tl.sharp_ask_w == w && tl.sharp_ask_h == h) return;
    i64 t = key / 2;
    i32 s = tl_seg_at(b, t);
    if (s < 0) return;
    const VideoSeg &seg = b.segs[s];
    AcquireSRWLockExclusive(&g_tl.lock);
    g_tl.sharp_req = {};
    g_tl.sharp_req.key = key;
    g_tl.sharp_req.exact = true;
    g_tl.sharp_req.offset = (f64)(t - seg.start_us) / 1e6;
    g_tl.sharp_req.file = tl_seg_file(b, dir, seg);
    g_tl.sharp_req_w = w;
    g_tl.sharp_req_h = h;
    g_tl.sharp_want = true;
    WakeConditionVariable(&g_tl.sharp_wake);
    ReleaseSRWLockExclusive(&g_tl.lock);
    if (!g_tl.sharp_thread) g_tl.sharp_thread = thread_start(tl_sharp_thread, 0);
    tl.sharp_asked = key;
    tl.sharp_ask_w = w;
    tl.sharp_ask_h = h;
}

// Asks for the preview pane's frame at `t` in `b`, the index of `dir`, and returns its key: the exact frame, or while
// the playhead is dragged its segment's keyframe, and once that's in and nothing else is being read, the exact
// frame after all, so a slow drag shows exact frames.
static i64 tl_preview_want(const BufferIdx &b, const Path &dir, i64 t)
{
    const Timeline &tl = g_app.timeline;
    bool exact = tl_preview_exact();
    i64 key = tl_want_frame_in(b, dir, t, exact);
    if (!exact && key && tl_frame_find(key) && !tl.pending_key) key = tl_want_frame_in(b, dir, t, true);
    return key;
}

// The frame the preview pane shows for the playhead at `t`, having asked for `want_key` (0: none): that one once
// it's cached; while it's on its way, the cached frame nearest `t` (the video row's keyframes are cached too, so a
// drag shows the nearest of those at once); while Play gets ready (`busy`), the last one shown.
static TimelineFrame *tl_frame_pick(i64 want_key, i64 t, bool busy)
{
    Timeline &tl = g_app.timeline;
    TimelineFrame *f = tl_frame_find(want_key);
    if (!f && want_key && !busy) {
        i64 best = INT64_MAX;
        for (i32 i = 0; i < COUNT(tl.frames); i++) {
            if (!tl.frames[i].key) continue;
            i64 d = tl.frames[i].key / 2 - t;
            if (d < 0) d = -d;
            if (d < best) best = d, f = &tl.frames[i];
        }
    }
    if (f) tl.shown_key = f->key;
    else if (want_key || busy) f = tl_frame_find(tl.shown_key);
    return f;
}

// The frame at `t` in the Timeline's own index.
static i64 tl_want_frame(i64 t, bool exact)
{
    const Timeline &tl = g_app.timeline;
    return tl_want_frame_in(*tl.idx, tl.idx_dir, t, exact);
}

// ---------------------------------------------------------------------------------------------------------------
// Main thread: events, the tick, saving

static void tl_peaks_take();
static void tl_waves_take();

static void timeline_on_event(const Event &e)
{
    if (e.a == TL_EV_INDEX) tl_take_index(e.b);
    else if (e.a == TL_EV_PREVIEW) tl_take_preview();
    else if (e.a == TL_EV_PEAKS) tl_peaks_take();
    else if (e.a == TL_EV_WAVES) tl_waves_take();
}

// ---------------------------------------------------------------------------------------------------------------
// Share: a copy of the range is made straight from the footage and shared as the editor's Share would share the
// whole file (share_decide), or as a link to the host picked from the arrow; the range is saved as a clip after it.
// A link to an uploader that takes only a preview (share_range_takes) goes the other way: the range is saved as a
// clip, probed on a thread, then shared from it.

enum { TL_SHARE_NONE, TL_SHARE_SAVING, TL_SHARE_READING, TL_SHARE_RUNNING, TL_SHARE_DONE, TL_SHARE_FAILED };

static ShareProbe g_tl_probe, g_tl_clip_probe;
static void tl_share_clip_poll();

static void tl_share_end(bool ok, const char *line)
{
    Timeline &tl = g_app.timeline;
    tl.share_step = (u8)(ok ? TL_SHARE_DONE : TL_SHARE_FAILED);
    str_set(tl.share_line, line);
    log_line("timeline: share %s after %.2f s: %s", ok ? "done" : "failed",
             (GetTickCount64() - tl.share_started_ms) / 1000.0, line);
    ui_wake();
}

static bool tl_sharing() { return g_app.timeline.share_step >= TL_SHARE_SAVING && g_app.timeline.share_step <= TL_SHARE_RUNNING; }

// What the selection would be as a file, for judging the hosts before it's saved: its length at the recording's
// size and frame rate.
static MediaInfo tl_share_guess()
{
    Timeline &tl = g_app.timeline;
    const Config &c = g_app.config;
    MediaInfo m = {};
    i32 sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    m.height = c.height > 0 ? c.height : sh > 0 ? sh : 1080;
    m.width = sh > 0 ? (i32)((i64)m.height * sw / sh) : m.height * 16 / 9;
    m.fps = c.fps > 0 ? c.fps : 60;
    m.duration = tl.sel_out > tl.sel_in ? (f64)(tl.sel_out - tl.sel_in) / 1e6 : 0;
    m.track_count = 1;
    return m;
}

// The kind tl.share_pick asks for: SHARE_LINK or SHARE_FILE, else Share's rule (SHARE_AS_IS)
static ShareKind tl_share_kind()
{
    u8 p = g_app.timeline.share_pick;
    return p == SHARE_PICK_LINK ? SHARE_LINK : p == SHARE_PICK_FILE ? SHARE_FILE : SHARE_AS_IS;
}

// The Share's read of the clip saved as `path` (UTF-8), the step after its save
static void tl_share_read(const char *path)
{
    Timeline &tl = g_app.timeline;
    if (g_tl_probe.state == 1) return tl_share_end(false, "Busy: try again in a moment");
    wchar_t w[MAX_PATH];
    utf8_to_wide(path, w, MAX_PATH);
    if (!share_probe_start(&g_tl_probe, w)) return tl_share_end(false, "Couldn't read the clip");
    tl.share_step = TL_SHARE_READING;
    str_set(tl.share_line, "Getting it ready");
}

// Each frame and tick while a Share runs: the save, the read, then the share's step and percent, then its end.
static void tl_share_poll()
{
    Timeline &tl = g_app.timeline;
    tl_share_clip_poll();
    if ((tl.share_step == TL_SHARE_SAVING || tl.share_step == TL_SHARE_READING) && share_presses() != tl.share_presses)
        return tl_share_end(false, "Cancelled"); // a newer Share was pressed: its clip goes on saving
    if (tl.share_step == TL_SHARE_SAVING) {
        SaveJobView *v = save_view(tl.share_save);
        if (v && v->state < SAVE_DONE) return;
        if (!v || v->state != SAVE_DONE) return tl_share_end(false, v && v->error[0] ? v->error : "The save didn't finish");
        tl_share_read(v->path);
    } else if (tl.share_step == TL_SHARE_READING) {
        i32 read = share_probe_done(&g_tl_probe);
        if (!read) return;
        if (read < 0) return tl_share_end(false, "Couldn't read the clip");
        if (tl.share_pick == SHARE_PICK_ORIGINAL) { // the clip's own file
            if (!clipboard_copy_file(g_tl_probe.file.s)) return tl_share_end(false, "Couldn't copy the clip");
            sound_event(SOUND_SHARE_READY);
            return tl_share_end(true, "Copied, ready to paste");
        }
        tl.share = share_clip(g_tl_probe.file.s, g_tl_probe.m, g_tl_probe.game, 0, tl.share_host,
                              tl.share_run_h, tl_share_kind(), "timeline");
        if (!tl.share) return tl_share_end(false, "Share is busy: try again in a moment");
        tl.share_step = TL_SHARE_RUNNING;
    } else if (tl.share_step == TL_SHARE_RUNNING) {
        ShareJobView j = share_job(tl.share);
        if (!j.id) tl_share_end(false, "Couldn't share it");
        else if (j.state == SHARE_FAILED) tl_share_end(false, j.error);
        else if (j.state == SHARE_DONE) tl_share_end(true, share_clip_done(j));
        else {
            snprintf(tl.share_line, sizeof tl.share_line, "%s %d%%", j.verb[0] ? j.verb : "Sharing", (i32)(j.progress * 100));
        }
    }
}

static bool tl_save(SaveKind kind, bool edit);
static bool tl_has_video(const BufferIdx &b, i64 a, i64 z);

// The clip of save `clip` is the one Share `of` is made from. The one before it still saving, of a Share whose link is
// out, is kept beside it, so that link is named after its clip too (tl_share_clip_poll).
static void tl_share_clip_set(u32 clip, u32 of)
{
    Timeline &tl = g_app.timeline;
    if (tl.share_clip && tl.share_clip_of != of)
        for (auto &left : tl.share_left) {
            if (left[0]) continue;
            left[0] = tl.share_clip;
            left[1] = tl.share_clip_of;
            break;
        }
    tl.share_clip = clip;
    tl.share_clip_of = of;
}

// A Share pressed in the Timeline for [a, z] (to `host`, as `pick`): the newest press wins. The same Share running
// already is left to run, its link given again when it's out (false). Another running here stops (its copy and
// upload), unless its link is out; a clip saved for it goes on saving, as every save finishes. Any other Share
// running elsewhere is cancelled too (share_press).
static bool tl_share_replace(i64 a, i64 z, const char *host, u8 pick)
{
    Timeline &tl = g_app.timeline;
    u64 key = fnv64(&a, sizeof a);
    key = fnv64(&z, sizeof z, key);
    key = fnv64(host ? host : "", host ? strlen(host) : 0, key);
    key = fnv64(&pick, sizeof pick, key);
    key = fnv64(&g_app.config.share_height, sizeof g_app.config.share_height, key);
    bool out = tl.share_step == TL_SHARE_RUNNING && share_job(tl.share).early;
    if (tl_sharing() && key == tl.share_key) {
        if (tl.share_step == TL_SHARE_RUNNING) share_again(tl.share);
        return false;
    }
    if (out) {
        log_line("timeline: share %u goes on uploading, its link is out", tl.share);
        tl.share_step = TL_SHARE_NONE;
    } else if (tl_sharing()) {
        log_line("timeline: its Share is replaced by a newer one");
        tl.share_clip = 0;
        tl_share_end(false, "Cancelled");
    }
    share_press(key);
    tl.share_key = key;
    tl.share_presses = share_presses();
    return true;
}

// Stops a running Share at whichever step it's on. A read already under way finishes on its own and is ignored.
static void tl_share_cancel()
{
    Timeline &tl = g_app.timeline;
    if (!tl_sharing()) return;
    if (tl.share_step == TL_SHARE_SAVING && tl.share_own) save_cancel(tl.share_save);
    else if (tl.share_step == TL_SHARE_RUNNING) share_cancel(tl.share);
    if (tl.share_clip && tl.share_own) { // the clip saved beside its copy
        save_cancel(tl.share_clip);
        tl.share_clip = 0;
    }
    tl_share_end(false, "Cancelled");
}

// Share the selection (host: a link there; 0 Share's rule), as tl.share_pick says: a copy made from the footage and
// shared, then the selection saved as a clip; or, for the Original file, or when share_range_takes says no, saved as
// a clip, then shared. False when it can't start.
static bool tl_share(const char *host)
{
    Timeline &tl = g_app.timeline;
    if (tl_sharing()) return false;
    MediaInfo m = tl_share_guess();
    i32 height = g_app.config.share_height;
    ShareKind kind = tl_share_kind();
    if (tl.share_pick == SHARE_PICK_ORIGINAL || !share_range_takes(m, host, height, kind)) {
        if (!tl_save(SAVE_CLIP, false)) return false;
        tl.share_step = TL_SHARE_SAVING;
        tl.share_save = tl.share_for = tl.job;
        tl.share_own = true;
        str_set(tl.share_host, host ? host : "");
        tl.share_run_h = height;
        str_set(tl.share_line, "Saving the clip");
        tl.share_started_ms = GetTickCount64();
        log_line("timeline: share queued%s%s, from the clip", host ? " to " : "", host ? host : "");
        return true;
    }
    if (!tl.sel_in || tl.sel_out <= tl.sel_in || tl.job_edit || !tl_index_current()) return false;
    if (!tl_has_video(*tl.idx, tl.sel_in, tl.sel_out)) return false;
    // The copy and the clip are made side by side (save.cpp's two lanes)
    u32 id = share_start_range(tl.sel_in, tl.sel_out, tl.idx_dir, m, host, height, kind);
    if (!id) return false;
    if (!tl_save(SAVE_CLIP, false)) {
        share_cancel(id);
        return false;
    }
    tl.share = id;
    tl_share_clip_set(tl.job, id);
    tl.share_for = tl.job;
    tl.share_own = true;
    tl.share_step = TL_SHARE_RUNNING;
    str_set(tl.share_host, host ? host : "");
    tl.share_run_h = height;
    str_set(tl.share_line, "Sharing");
    tl.share_started_ms = GetTickCount64();
    log_line("timeline: share %u queued%s%s, from the footage, then save %u", id, host ? " to " : "",
             host ? host : "", tl.job);
    return true;
}

// The clip saved after a Share's copy: once it's saved it's read, and the Share counts what it made as made from it
// (share_range_saved), so Share of the same selection gives that again.
static void tl_share_clip_poll()
{
    Timeline &tl = g_app.timeline;
    static u32 reading_of; // the Share whose clip is being read
    if (g_tl_clip_probe.state == 1) return;
    if (i32 read = share_probe_done(&g_tl_clip_probe)) {
        if (read > 0) share_range_saved(reading_of, g_tl_clip_probe.file.s, g_tl_clip_probe.m);
        return;
    }
    for (i32 i = -1; i < COUNT(tl.share_left); i++) {
        u32 &clip = i < 0 ? tl.share_clip : tl.share_left[i][0];
        if (!clip) continue;
        SaveJobView *v = save_view(clip);
        if (v && v->state < SAVE_DONE) continue;
        clip = 0;
        if (!v || v->state != SAVE_DONE) continue;
        wchar_t w[MAX_PATH];
        utf8_to_wide(v->path, w, MAX_PATH);
        reading_of = i < 0 ? tl.share_clip_of : tl.share_left[i][1];
        if (share_probe_start(&g_tl_clip_probe, w)) return;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// One clip per selection: Save clip, Save and edit and Share use a clip already saved from exactly the selection,
// with no edit since and still there, instead of saving it again, even after the Timeline was closed (saved.tsv
// keeps the ranges). Any other selection, In or Out moved included, saves a new clip and leaves the saved one as
// it is.

enum { TL_ACT_NONE, TL_ACT_SAVE, TL_ACT_EDIT, TL_ACT_SHARE };

// The clip saved from the buffer from exactly [a, z], as saved.tsv has it and not marked gone: its index in
// `sv.saved`, the newest such, or -1.
static i32 tl_clip_saved_at(const Saving &sv, i64 a, i64 z)
{
    for (i32 i = sv.saved_count - 1; i >= 0; i--) {
        const SavedRange &r = sv.saved[i];
        if (!r.gone && r.kind == SAVE_CLIP && r.from_us == a && r.to_us == z) return i;
    }
    return -1;
}

static bool edit_now(const Path &file, EditRecord *e, u32 ms); // editor.cpp
static bool edit_is_default(const EditRecord &e);

// The edit of the clip saved as `path` (UTF-8), where the library keeps it (lib_edit_path), an empty one for none.
// False when it's there but can't be read.
static bool tl_clip_edit(const char *path, EditRecord *e)
{
    const char *file = strrchr(path, '\\');
    wchar_t stem[256];
    utf8_to_wide(file ? file + 1 : path, stem, COUNT(stem));
    if (wchar_t *dot = wcsrchr(stem, L'.')) *dot = 0;
    Path ef = {};
    swprintf(ef.s, MAX_PATH, L"%s\\%s.rkdr", save_data_dir(g_app.config.save_dir).s, stem);
    return edit_now(ef, e, 0);
}

// Whether the clip saved as `path` (UTF-8) has been edited: an edit of more than the height it's kept at, which a
// clip saved from the buffer elsewhere gets from its game (render_saved_clip). So has one whose edit can't be read.
static bool tl_clip_edited(const char *path)
{
    static EditRecord e;
    if (!tl_clip_edit(path, &e)) return true;
    e.height = 0;
    return !edit_is_default(e);
}

// The clip tl_clip_act uses for [a, z] instead of saving it again: one saved from exactly that range, still there and
// not edited since (UTF-8, in `sv`). 0 = a new clip is saved.
static const char *tl_clip_reuse(const Saving &sv, i64 a, i64 z)
{
    i32 i = tl_clip_saved_at(sv, a, z);
    if (i < 0) return 0;
    const SavedRange &r = sv.saved[i];
    wchar_t w[MAX_PATH * 2];
    utf8_to_wide(r.path, w, COUNT(w));
    return path_is_file(w) && !tl_clip_edited(r.path) ? r.path : 0;
}

static void tl_quick_done();

// Starts `act` on a new clip of the selection
static void tl_clip_go(u8 act, const char *host)
{
    bool ok = act == TL_ACT_SHARE ? tl_share(host) : tl_save(SAVE_CLIP, act == TL_ACT_EDIT);
    if (ok && act == TL_ACT_SAVE) tl_quick_done();
}

// `act` on the clip already saved as `path` (UTF-8)
static void tl_clip_use(u8 act, const char *path, const char *host)
{
    Timeline &tl = g_app.timeline;
    const char *file = strrchr(path, '\\');
    log_line("timeline: the selection is saved already as %s", log_tag(path).s);
    if (act == TL_ACT_EDIT) {
        ui_show(SCREEN_EDITOR);
        editor_open_file(path);
    } else if (act == TL_ACT_SHARE) {
        str_set(tl.share_host, host ? host : "");
        tl.share_run_h = g_app.config.share_height;
        tl.erase_step = TL_ERASE_NONE;
        tl.share_started_ms = GetTickCount64();
        tl_share_read(path);
    } else {
        snprintf(tl.note, sizeof tl.note, "Saved already as %s", file ? file + 1 : path);
        tl.note_warn = false;
        tl.share_step = TL_SHARE_NONE;
        tl.erase_step = TL_ERASE_NONE;
        tl.job = 0;
        tl_quick_done();
    }
}

// Save clip (TL_ACT_SAVE), Save and edit and Share (to `host`, 0 = Share's rule; as `pick`, a SharePick) of the
// selection
static void tl_clip_act(u8 act, const char *host = 0, u8 pick = SHARE_PICK_RULE)
{
    Timeline &tl = g_app.timeline;
    if (!tl.sel_in || tl.sel_out <= tl.sel_in || tl.job_edit || (tl_sharing() && act != TL_ACT_SHARE)) return;
    if (act == TL_ACT_SHARE && !tl_share_replace(tl.sel_in, tl.sel_out, host, pick)) return;
    if (act == TL_ACT_SHARE) tl.share_pick = pick;
    saved_load();
    if (const char *path = tl_clip_reuse(g_app.saving, tl.sel_in, tl.sel_out)) return tl_clip_use(act, path, host);
    tl_clip_go(act, host);
}

// The Share menu's state of the selection's Share: the save, the read and the share as one running step, then how
// it went, for 4 s.
static ShareMenuState tl_share_menu_state()
{
    Timeline &tl = g_app.timeline;
    static u8 step;
    static u64 step_ms;
    u64 now = GetTickCount64();
    if (tl.share_step != step) step = tl.share_step, step_ms = now;
    ShareMenuState st = {};
    st.progress = -1;
    if (!tl_sharing() && now - step_ms >= 4000) return st;
    if (tl_sharing()) {
        st.running = true;
        str_set(st.line, tl.share_line);
        if (tl.share_step == TL_SHARE_RUNNING) st.progress = share_job(tl.share).progress;
        else if (SaveJobView *v = tl.share_step == TL_SHARE_SAVING ? save_view(tl.share_save) : 0)
            if (v->state == SAVE_RUNNING) st.progress = v->progress;
        ui_wake();
    } else if (tl.share_step == TL_SHARE_DONE) {
        st.done = 1;
        str_set(st.line, strstr(tl.share_line, "Link") ? "Link copied" : "Copied");
        ui_wake();
    } else if (tl.share_step == TL_SHARE_FAILED) {
        st.done = -1;
        str_set(st.line, "Not shared");
        str_set(st.error, tl.share_line);
        ui_wake();
    }
    return st;
}

// The selection's Share menu (share_pick_menu), for a Share submenu: a pick shares it that way at once. Link with
// no host for one opens Cloudflare's setup in Options instead.
static void tl_share_menu()
{
    MediaInfo m = tl_share_guess();
    char host[64];
    u8 pick = share_pick_menu(m, share_sized(m, g_app.config.share_height), m.height, 0, host);
    if (!pick) return;
    ImGui::CloseCurrentPopup();
    if (pick == SHARE_PICK_LINK && !host[0] && !links_any_host()) return lib_note(true, "%s", share_link_why_none());
    tl_clip_act(TL_ACT_SHARE, host[0] ? host : 0, pick);
}

static i64 tl_on_frame(i64 t);
static void tl_pin_hold(i64 old_end, i64 old_span);

// Share's too-big menu's Trim for the clip saved as `path` (UTF-8) from the footage shown: the In/Out over its
// first `secs` seconds, to slide and Share from. False when that footage isn't shown here.
static bool tl_trim_saved(const char *path, i32 secs)
{
    Timeline &tl = g_app.timeline;
    if (!tl.idx || secs <= 0 || tl.job_edit || tl_sharing()) return false;
    saved_load();
    for (i32 i = g_app.saving.saved_count - 1; i >= 0; i--) {
        const SavedRange &r = g_app.saving.saved[i];
        if (r.gone || _stricmp(r.path, path)) continue;
        i64 a = r.from_us, z = tl_on_frame(a + secs * TL_SEC);
        if (!tl_has_video(*tl.idx, a, z)) return false;
        tl.sel_in = a;
        tl.sel_out = z;
        tl.follow = false;
        if (a < tl.view_end_us - tl.view_span_us || z > tl.view_end_us) {
            i64 old_end = tl.view_end_us;
            tl.view_end_us = z + tl.view_span_us / 8;
            tl_pin_hold(old_end, tl.view_span_us);
        }
        log_line("timeline: In/Out set to the first %d s of %s, to fit a file", secs, log_tag(path).s);
        return true;
    }
    return false;
}

// After "Save and edit": open the editor once the file is there. A Share goes on a step.
// Links cut off between their small copy and their clip by a quit, a crash or a kill (r2_coming_list), once the bucket
// is set up after the start, one at a time: a link that plays, of a clip still there, and the newest playing link of
// its library card gets the clip put in place (share_update_link). It stays listed until the clip is in
// (r2_upload_held), so each start tries once. Any other is deleted from the bucket and the history (r2_delete); one
// not in the history any more is only taken off the list.
static void tl_coming_poll()
{
    static bool listed;
    static char keys[16][R2_KEY_MAX], key[R2_KEY_MAX];
    static i32 count, next;
    static u64 lib_key;
    static ShareProbe probe;
    if (!listed) {
        if (!r2_ready()) return;
        listed = true;
        count = r2_coming_list(keys, COUNT(keys));
    }
    if (key[0]) { // its clip is being read
        i32 read = share_probe_done(&probe);
        if (!read) return;
        char path[MAX_PATH * 3], playing[R2_KEY_MAX] = "";
        wide_to_utf8(probe.file.s, path, sizeof path);
        bool still = r2_playing_link(lib_key, playing, sizeof playing) && !strcmp(playing, key);
        if (read > 0 && still) {
            static EditRecord e;
            bool known = tl_clip_edit(path, &e);
            char name[MAX_PATH * 3];
            const char *slash = strrchr(path, '\\');
            str_set(name, slash ? slash + 1 : path);
            if (char *dot = strrchr(name, '.')) *dot = 0;
            if (!known)
                log_line("link %s: cut off before its clip went up: the clip's edit can't be read, it's tried at the "
                         "next start", key);
            else if (share_update_link(probe.file.s, probe.m, edit_is_default(e) ? 0 : &e, name, probe.game, lib_key))
                log_line("link %s: cut off before its clip went up: the clip goes into it now", key);
            else log_line("link %s: cut off before its clip went up: Share is busy, it's tried at the next start", key);
        } else {
            log_line("link %s: cut off before its clip went up, and %s: deleted", key,
                     read < 0 ? "its clip couldn't be read" : "it isn't its clip's link any more");
            r2_delete(key);
            r2_coming_note(key, false);
        }
        key[0] = 0;
    }
    while (next < count && !key[0]) {
        const char *k = keys[next++];
        static R2Share s;
        i32 st = r2_coming_state(k, &s);
        if (!st) {
            r2_coming_note(k, false);
            continue;
        }
        wchar_t w[MAX_PATH];
        utf8_to_wide(s.path, w, MAX_PATH);
        char playing[R2_KEY_MAX] = "";
        bool newest = s.lib_key && r2_playing_link(s.lib_key, playing, sizeof playing) && !strcmp(playing, k);
        if (st == 2 && newest && path_is_file(w) && share_probe_start(&probe, w)) {
            str_set(key, k);
            lib_key = s.lib_key;
            return;
        }
        log_line("link %s: cut off before its clip went up, and it %s: deleted", k,
                 st != 2 ? "doesn't play any more" : !newest ? "isn't its clip's newest link"
                                                       : "has no clip to finish it with");
        r2_delete(k);
        r2_coming_note(k, false);
    }
}

static void tl_ren_later_poll();

static void tl_check_job()
{
    Timeline &tl = g_app.timeline;
    tl_ren_later_poll();
    tl_share_poll();
    tl_coming_poll();
    if (!tl.job_edit) return;
    SaveJobView *v = save_view(tl.job);
    if (v && v->state < SAVE_DONE) return;
    tl.job_edit = false;
    if (v && v->state == SAVE_DONE) {
        log_line("timeline: opening the editor on %s", log_tag(v->path).s);
        ui_show(SCREEN_EDITOR);
        editor_open_file(v->path);
    }
}

static bool tl_visible() { return g_app.ui.shown && g_app.ui.screen == SCREEN_TIMELINE && !IsIconic(g_app.ui.hwnd); }

// The Library's unsaved sessions show the buffer's frames too, so the index is kept while the Library is shown, on
// either tab, and Sessions has it ready the moment it's picked.
static bool tl_wanted_by_library()
{
    const Library &lib = g_app.library;
    return g_app.ui.shown && g_app.ui.screen == SCREEN_LIBRARY && !IsIconic(g_app.ui.hwnd) && !lib.player.open &&
           g_app.sessions.row_count > 0;
}

// A keyframe of `dir`'s footage at `t` (the start of its segment, or the next one if `t` falls in a gap) for the
// Library's session previews: `dir` is the session's folder. Null until it's been read; `ask` reads it (one at a
// time).
static ID3D11ShaderResourceView *timeline_keyframe(i64 t, bool ask, const Path &dir)
{
    Timeline &tl = g_app.timeline;
    g_tl_used_at = GetTickCount64();
    if (!tl.idx) tl_ask_index();
    const BufferIdx *bp = tl_index_of(dir);
    if (!bp) return 0;
    const BufferIdx &b = *bp;
    i32 s = tl_seg_at(b, t);
    if (s < 0) {
        s = tl_seg_after(b, t);
        if (s >= b.seg_count) return 0;
        t = b.segs[s].start_us;
    }
    TimelineFrame *f = tl_frame_find(tl_frame_key(b.segs[s].start_us, false));
    if (f) {
        f->used = ++tl.frame_clock;
        return f->srv;
    }
    if (ask && !tl.pending_key && tl.drag != TL_DRAG_SEEK) tl_want_frame_in(b, dir, t, false); // a scrub has the reader
    return 0;
}

// Asks for the keyframes timeline_keyframe would give for each of `ts` that aren't cached, read by up to
// TL_BATCH_THREADS export workers at once; timeline_keyframe(t, false) then gives each as it's read. Meant to be called
// every frame with what's on screen: a keyframe still queued that isn't in `ts` is dropped. The cache holds
// COUNT(Timeline::frames) frames, shared with the Timeline, so `ts` should be a page of tiles, not a whole list.
static void timeline_keyframes(const i64 *ts, i32 n)
{
    Timeline &tl = g_app.timeline;
    if (g_app.ui.game_front) return; // a game in front: nothing decoded for show
    g_tl_used_at = GetTickCount64();
    if (!tl.idx) {
        tl_ask_index();
        return;
    }
    const BufferIdx &b = *tl.idx;
    i64 keys[TL_BATCH_MAX];
    i32 segs[TL_BATCH_MAX], kn = 0;
    for (i32 i = 0; i < n && kn < TL_BATCH_MAX; i++) {
        i32 s = tl_seg_at(b, ts[i]);
        if (s < 0) s = tl_seg_after(b, ts[i]);
        if (s >= b.seg_count) continue;
        i64 key = tl_frame_key(b.segs[s].start_us, false);
        bool skip = tl_frame_find(key) != 0;
        for (i32 k = 0; k < kn && !skip; k++) skip = keys[k] == key;
        for (i32 k = 0; k < g_tl_batch_failed_n && !skip; k++) skip = g_tl_batch_failed[k] == key;
        if (skip) continue;
        keys[kn] = key;
        segs[kn++] = s;
    }

    AcquireSRWLockExclusive(&g_tl.lock);
    // Queued ones no longer on screen go
    i32 kept = 0;
    for (i32 i = 0; i < g_tl.batch_n; i++) {
        bool want = false;
        for (i32 k = 0; k < kn && !want; k++) want = keys[k] == g_tl.batch_q[i].key;
        if (want) {
            g_tl.batch_q[kept++] = g_tl.batch_q[i];
            continue;
        }
        tl_batch_unask(g_tl.batch_q[i].key);
    }
    g_tl.batch_n = kept;
    i32 added = 0;
    for (i32 i = 0; i < kn && g_tl_batch_asked_n < TL_BATCH_MAX; i++) {
        bool asked = false;
        for (i32 k = 0; k < g_tl_batch_asked_n && !asked; k++) asked = g_tl_batch_asked[k] == keys[i];
        if (asked) continue;
        TlPreviewReq &r = g_tl.batch_q[g_tl.batch_n++];
        r = {};
        r.key = keys[i];
        r.file = tl_seg_file(b, tl.idx_dir, b.segs[segs[i]]);
        g_tl_batch_asked[g_tl_batch_asked_n++] = keys[i];
        added++;
    }
    if (added) WakeAllConditionVariable(&g_tl.batch_wake);
    ReleaseSRWLockExclusive(&g_tl.lock);
    if (added && !g_tl.batch_threads[0])
        for (i32 i = 0; i < TL_BATCH_THREADS; i++)
            g_tl.batch_threads[i] = thread_start(tl_batch_thread, (void *)(intptr_t)i);
}

// The tick while the Timeline isn't on show (another page, or the window hidden or minimised): let go, or kept while
// the Library shows the buffer's frames. Its Play stops either way, with the playhead where it stopped.
static void tl_unseen_tick()
{
    Timeline &tl = g_app.timeline;
    if (tl.playing || tl.row_play[0]) tl_play_stop();
    if (tl_wanted_by_library()) {
        if (tl.ticks++ % 3 == 0) tl_ask_index();
        return;
    }
    if (GetTickCount64() - g_tl_used_at < TL_KEEP_MS) return; // kept, not refreshed: its user asks as it needs
    tl.ticks = 0;
    tl_release();
}

// Main thread, once a second.

static void timeline_tick()
{
    play_volume_flush(false);
    Timeline &tl = g_app.timeline;
    tl_check_job();
    buffer_keep(g_app.config.buffer_dir);
    // Play's files left over (from a crash, or a build cut short) are deleted at the start and whenever it opens,
    // so names aren't taken when save ids start again from 1. At the start, so are saves' work folders, once no
    // save is running.
    static bool started, was_shown, work_swept;
    bool shown = tl_visible();
    if (tl.folder.s[0] && g_app.ui.screen != SCREEN_TIMELINE) {
        tl.folder = {};
        tl_index_drop();
    }
    if (!started || (shown && !was_shown)) adv_cam_sweep();
    static bool retried;
    if (!work_swept) work_swept = save_sweep_work();
    if (work_swept && !retried) retried = true, saves_retry(); // then the clips a crash cut short are made again
    started = true;
    was_shown = shown;
    tl_col_bg_tick(shown && g_app.config.timeline_colours);
    if (!tl_visible()) {
        tl_unseen_tick();
        return;
    }
    if (tl.ticks++ % 3 == 0) tl_ask_index();
    ui_wake(1); // one frame for the clock's text; the now edge asks for its own frames as it moves (ui.frame_due)
}

// Whether any video was recorded between a and z: a range that falls in a gap has nothing to save.
static bool tl_has_video(const BufferIdx &b, i64 a, i64 z)
{
    for (i32 i = 0; i < b.seg_count; i++)
        if (b.segs[i].end_us > a && b.segs[i].start_us < z) return true;
    return false;
}

// The bytes of the buffer's segments (video and sound) in [a, z]: each segment's share of its size by time, about
// what a clip saved as recorded takes.
static u64 tl_range_bytes(const BufferIdx &b, i64 a, i64 z)
{
    f64 bytes = 0;
    for (i32 i = 0; i < b.seg_count; i++) {
        const VideoSeg &g = b.segs[i];
        i64 lo = g.start_us > a ? g.start_us : a, hi = g.end_us < z ? g.end_us : z;
        if (hi > lo && g.end_us > g.start_us) bytes += (f64)g.size * (f64)(hi - lo) / (f64)(g.end_us - g.start_us);
    }
    for (i32 i = 0; i < b.audio_seg_count; i++) {
        const AudioSeg &g = b.audio_segs[i];
        if (g.open) continue;
        i64 lo = g.start_us > a ? g.start_us : a, hi = g.end_us < z ? g.end_us : z;
        if (hi > lo && g.end_us > g.start_us) bytes += (f64)g.size * (f64)(hi - lo) / (f64)(g.end_us - g.start_us);
    }
    return (u64)bytes;
}

// The games the save panel's game picker lists first: the games in the selection, then the rest of the buffer, the
// games in Options and the games in the library, so a game that was only watched (not played here) can be picked.
// Made when the picker opens. Each has its exe when it's one played or in Options ("" for the library's others).
static char g_tl_games[200][64];
static char g_tl_game_exes[200][64];
static i32  g_tl_game_count;

static void tl_games_add(const char *name, const char *exe = "")
{
    if (!name[0] || g_tl_game_count >= (i32)COUNT(g_tl_games)) return;
    if (game_is_none(name)) return;
    for (i32 i = 0; i < g_tl_game_count; i++)
        if (!_stricmp(g_tl_games[i], name)) return;
    str_set(g_tl_game_exes[g_tl_game_count], exe);
    str_set(g_tl_games[g_tl_game_count++], name);
}

static void tl_games_make(const BufferIdx &b, i64 now)
{
    Timeline &tl = g_app.timeline;
    const Config &c = g_app.config;
    g_tl_game_count = 0;
    GameTime g[64];
    char name[64];
    for (i32 pass = 0; pass < 2; pass++) {
        i32 n = !b.seg_count ? 0 : pass ? games_in(b, b.oldest_us, now, g, COUNT(g))
                                        : games_in(b, tl.sel_in, tl.sel_out, g, COUNT(g));
        for (i32 i = 0; i < n; i++) {
            audio_display_name(c, g[i].exe, name, sizeof name);
            tl_games_add(name, g[i].exe);
        }
    }
    for (i32 i = 0; i < c.app_count; i++)
        if (app_category(c, c.apps[i]) == CAT_GAME) {
            audio_display_name(c, c.apps[i].exe.s, name, sizeof name);
            tl_games_add(name, c.apps[i].exe.s);
        }
    const Library &lib = g_app.library;
    for (i32 i = 0; i < lib.game_count; i++) tl_games_add(lib.games[i]);
}

// Clip audio's controls (options.cpp)

// A typed name is for one save: after it the tab's name box shows the name template's name again.
static void tl_name_reset(SaveKind kind)
{
    Timeline &tl = g_app.timeline;
    bool session = kind == SAVE_SESSION;
    (session ? tl.session_name : tl.clip_name)[0] = 0;
    (session ? tl.session_typed : tl.clip_typed) = false;
}

static bool tl_save(SaveKind kind, bool edit)
{
    Timeline &tl = g_app.timeline;
    if (!tl.sel_in || tl.sel_out <= tl.sel_in || tl.job_edit || tl_sharing() || !tl_index_current())
        return false; // one job
    if (!tl_has_video(*tl.idx, tl.sel_in, tl.sel_out)) return false;
    u32 id = 0;
    if (kind == SAVE_SESSION)
        id = sessions_save_range(*tl.idx, tl.sel_in, tl.sel_out, tl.game_pick, &tl.idx_dir,
                                 tl.session_typed ? tl.session_name : 0, tl.game_pick_exe);
    else
        id = save_range(tl.sel_in, tl.sel_out, kind, tl.game_pick, &tl.idx_dir, 0, true,
                        tl.clip_typed ? tl.clip_name : 0, tl.game_pick_exe, true);
    if (!id) return false;
    tl_name_reset(kind);
    tl.job = id;
    tl.game_pick[0] = tl.game_pick_exe[0] = 0; // a pick is for the next save only
    if (SaveJobView *v = save_view(id)) v->source = true; // the timeline's clips are kept as recorded
    tl.job_edit = edit;
    tl.note[0] = 0;
    tl.job_played = false;
    if (tl.share_step >= TL_SHARE_DONE) tl.share_step = TL_SHARE_NONE; // the status shows this save now
    tl.erase_step = TL_ERASE_NONE;
    log_line("timeline: save %u queued (%s%s, %.1f s)", id, kind == SAVE_SESSION ? "session" : "clip",
             edit ? ", then edit" : "", (f64)(tl.sel_out - tl.sel_in) / 1e6);
    return true;
}

// The game a save of the selection is filed under unless one is picked: the one played most in it, by the name the
// app shows for it; Desktop when no game was played.
static void tl_game_guess(char *out, i32 cap)
{
    const Timeline &tl = g_app.timeline;
    GameTime top[1];
    if (tl.idx && tl.sel_in && tl.sel_out > tl.sel_in && games_in(*tl.idx, tl.sel_in, tl.sel_out, top, 1))
        audio_display_name(g_app.config, top[0].exe, out, cap);
    else snprintf(out, cap, "%s", GAME_DESKTOP);
}

// The game the next save is filed under, and named after: the one picked, else the guess.
static void tl_game_now(char *out, i32 cap)
{
    if (g_app.timeline.game_pick[0]) snprintf(out, cap, "%s", g_app.timeline.game_pick);
    else tl_game_guess(out, cap);
}

// Picks the game the next save is filed under, with its exe when the picker's list has one; picking the guess takes
// the pick away. True when that changed.
static bool tl_game_set(const char *game)
{
    Timeline &tl = g_app.timeline;
    char guess[96];
    tl_game_guess(guess, sizeof guess);
    const char *pick = strcmp(game, guess) ? game : "";
    if (!strcmp(pick, tl.game_pick)) return false;
    str_set(tl.game_pick, pick);
    tl.game_pick_exe[0] = 0;
    for (i32 i = 0; i < g_tl_game_count && pick[0]; i++)
        if (!strcmp(g_tl_games[i], pick)) str_set(tl.game_pick_exe, g_tl_game_exes[i]);
    log_line("timeline: the next save is filed under %s", game);
    return true;
}

// The save panel's game: its logo at the right of the `w` x `h` slot at `a`, no box, labelled with its name on
// hover (with tooltips switched off too: it's the logo's label). A double-click opens a search over the games (the
// library's picker, with the timeline's games first and nothing typed taken as a game); Enter or a click picks, Esc
// or a click away leaves it. Nothing shows without a selection.
// True when the pick changed, so a name that follows the template can follow it.
static bool tl_game_picker(ImVec2 a, f32 w, f32 h)
{
    Timeline &tl = g_app.timeline;
    if (!tl.idx || !tl.sel_in || tl.sel_out <= tl.sel_in) return false;
    f32 s = g_dpi_scale, gi = ImMin(h - 6 * s, 24 * s);
    char game[96];
    tl_game_now(game, sizeof game);
    ImGui::PushID("tl_game");
    ImVec2 b(a.x + w - h, a.y); // the logo's square, at the right
    ImGui::SetCursorScreenPos(b);
    ImGui::InvisibleButton("##game", ImVec2(h, h));
    bool hot = ImGui::IsItemHovered();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
        char label[160];
        snprintf(label, sizeof label, "%s - Double-click to change", game);
        kit_tip_show(label, 0);
    }
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (hot) dl->AddRectFilled(b, ImVec2(b.x + h, b.y + h), col32(COL_HOVER), ImGui::GetStyle().FrameRounding);
    // The game's logo, else its exe's own icon (as the Game row has it), else a tile
    char exe[64] = "";
    GameTime top[1];
    if (tl.game_pick[0]) str_set(exe, tl.game_pick_exe);
    else if (games_in(*tl.idx, tl.sel_in, tl.sel_out, top, 1)) str_set(exe, top[0].exe);
    ImVec2 i0(floorf(b.x + (h - gi) / 2), floorf(b.y + (h - gi) / 2));
    ID3D11ShaderResourceView *own = exe[0] && !game_icon(game) ? app_icon(exe) : 0;
    if (own) dl->AddImageRounded((ImTextureID)own, i0, ImVec2(i0.x + gi, i0.y + gi), ImVec2(0, 0), ImVec2(1, 1),
                                 IM_COL32_WHITE, 4 * s);
    else game_icon_tile(dl, game, i0, gi, 4 * s);
    if (hot && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        tl_games_make(*tl.idx, tl.idx->newest_us);
        ImGui::OpenPopup("##pick");
    }
    // The search box over the slot, its right edge on the slot's
    ImGui::SetNextWindowPos(ImVec2(a.x + w, a.y - kit_px(10)), ImGuiCond_Appearing, ImVec2(1, 0));
    const GamePickRow *r = lib_game_pick("##pick", game, g_tl_games, g_tl_game_count, false);
    bool changed = r && tl_game_set(r->name);
    if (r) game_pick_filed(*r);
    ImGui::PopID();
    return changed;
}

// Whether Delete this footage may ask about the selection: not while a save waits to open the editor or a Share
// runs, and only for the buffer's own footage (a folder the buffer left isn't trimmed or deleted from).
static bool tl_erase_ok()
{
    const Timeline &tl = g_app.timeline;
    return tl.sel_in && tl.sel_out > tl.sel_in && !tl.folder.s[0] && !tl.job_edit && !tl_sharing();
}

static void tl_clock(i64 us, bool secs, char *out, i32 cap);
static void tl_length(i64 us, char *out, i32 cap);
static void tl_clock_tenths(i64 us, char *out, i32 cap);
static void tl_length_tenths(i64 us, char *out, i32 cap);

// For uitest's erase-held and erase: the erase ended with files left, its status; one running; one done with all of
// it gone; and the confirm asked over 20 s of footage from 120 s to 100 s before the newest (past the erase's live
// stretch), once the buffer reaches back that far
static i64 tl_newest_frame();
static bool tl_erase_left_now() { return g_app.timeline.erase_step == TL_ERASE_LEFT; }
static bool tl_erase_running_now() { return g_app.timeline.erase_step == TL_ERASE_RUNNING; }
static bool tl_erase_done_now() { return g_app.timeline.erase_step == TL_ERASE_DONE; }
static bool tl_erase_old_there()
{
    const BufferIdx &b = *g_app.timeline.idx;
    return b.seg_count && b.segs[0].start_us <= tl_newest_frame() - 120000000;
}
static void tl_erase_ask_old()
{
    Timeline &tl = g_app.timeline;
    tl.sel_out = tl_newest_frame() - 100000000;
    tl.sel_in = tl.sel_out - 20000000;
    tl.erase_ask = true;
}

// Delete footage: a confirm over the window naming the selection, which shows red behind it. Delete for good hands
// it to erase.cpp; until then nothing is touched.
static void tl_erase_dialog()
{
    Timeline &tl = g_app.timeline;
    bool has_sel = tl.sel_in && tl.sel_out > tl.sel_in;
    if (tl.erase_ask && has_sel && !tl.job_edit) ImGui::OpenPopup("Delete footage");
    tl.erase_ask = false;
    tl.erase_open = false;
    if (!kit_dialog_begin("Delete footage")) return;
    tl.erase_open = has_sel;
    char a[24], z[24], len[32], range[96];
    tl_clock_tenths(tl.sel_in, a, sizeof a);
    tl_clock_tenths(tl.sel_out, z, sizeof z);
    tl_length_tenths(tl.sel_out - tl.sel_in, len, sizeof len);
    snprintf(range, sizeof range, "%s - %s   %s", a, z, len);
    i32 b = kit_confirm("Delete footage?", range, "The video and sound recorded then are gone for good. Saved clips "
                        "and sessions stay.", 0, 0, false, ICON_DELETE "  Delete for good", KIT_DANGER);
    bool close = b == -1 || ImGui::IsKeyPressed(ImGuiKey_Escape) || !has_sel;
    if (b == 1 && has_sel) {
        Path posters = path_join(cache_path(CACHE_THUMBS), L"posters");
        tl_play_stop();
        tl_play_close(); // it reads this footage
        if (erase_start(g_app.config.buffer_dir, posters, tl.sel_in, tl.sel_out)) {
            log_line("timeline: deleting %s", range);
            tl.erase_step = TL_ERASE_RUNNING;
            tl.sel_in = tl.sel_out = 0;
        } else {
            tl.erase_step = TL_ERASE_FAILED;
        }
        if (tl.share_step >= TL_SHARE_DONE) tl.share_step = TL_SHARE_NONE; // the status shows this now
        close = true;
    }
    if (close) {
        tl.erase_open = false;
        ImGui::CloseCurrentPopup();
    }
    kit_dialog_end();
}

// ---------------------------------------------------------------------------------------------------------------
// Play: the buffer played straight from its segments by a Play (play.cpp). It stays parked at the playhead, its
// picture and sound decoded there and the sound device open, so Play only starts its clock. Its list is a stretch of
// the buffer from a little before the playhead, made again as play nears its end, as the newest footage comes in
// while it plays up to it, and when the sound's streams change.

static bool erase_running(); // erase.cpp
static bool bm_renaming();   // bufmove.cpp
static i64 tl_playhead();
static i64 tl_newest_frame();
static f32 tl_stream_gain(const Timeline &tl, i32 s);
// The play bar's volume, 0 while muted: every stream Play hears is at this
static f32 tl_volume() { return play_volume(); }
static bool tl_stream_fx(const Timeline &tl, i32 s);

static const i64 TL_PLAY_BACK = 60 * TL_SEC, TL_PLAY_SPAN = 30 * 60 * TL_SEC;
static const u64 TL_PLAY_REST_MS = 120; // a playhead left still this long is parked at

// True when no video was recorded at `t`: in a gap between runs, or before or after the footage. Segments of one run
// a few milliseconds apart count as one (PLAY_GAP_US).
static bool tl_no_video(const BufferIdx &b, i64 t)
{
    i32 i = tl_seg_after(b, t - PLAY_GAP_US);
    return i >= b.seg_count || b.segs[i].start_us > t + PLAY_GAP_US;
}

// Where Play asked at `at` starts: at the live edge, 30 s back. Anywhere else it starts where it's asked, and
// stretches with no video play as black and silence (tl_play_list).
static i64 tl_play_from(i64 at)
{
    const BufferIdx &b = *g_app.timeline.idx;
    return at >= b.newest_us - TL_SEC ? b.newest_us - 30 * TL_SEC : at;
}

// Where Play from `at` stops: Out while playing In to Out from inside them, else wherever the footage ends. Play
// from outside them is plain Play.
static i64 tl_play_end(i64 at)
{
    Timeline &tl = g_app.timeline;
    if (tl.play_range && tl.sel_in && at >= tl.sel_in && at < tl.sel_out) return tl.sel_out;
    tl.play_range = false;
    return INT64_MAX / 2;
}

// The buffer from `from` to `to` as Play's list: a lane per stream with sound there, heard as tl_stream_gain says,
// a mic's with its sound unless it's picked raw
static void tl_play_list(PlayList *l, i64 from, i64 to)
{
    Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    const Config &c = g_app.config;
    i32 left_out = play_list_buffer(l, b, tl.idx_dir, from, to);
    l->gaps = true; // the clock runs on through gaps, in real time
    l->end_us = to < b.newest_us ? to : b.newest_us;
    if (left_out) log_line("timeline: %d sound streams have sound here past Play's %d lanes; they go unheard", left_out,
                           l->lane_n);
    for (i32 k = 0; k < l->lane_n; k++) {
        PlayLaneDef &d = l->lanes[k];
        d.gain = tl_stream_gain(tl, d.src) * tl_volume();
        d.fx = tl_stream_fx(tl, d.src);
        if (d.fx) d.sound = mic_sound_get(c.mic_sounds, c.mic_sound_count, b.streams[d.src].device);
    }
}

// The buffer stream Play's lane k plays, in the index as it is now (a read drops the oldest streams, moving the
// rest); -1 once it's gone
static i32 tl_eng_stream(i32 k)
{
    Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    i32 s = tl.eng_stream[k];
    if (s >= 0 && s < b.stream_count && !strcmp(b.streams[s].dir, tl.eng_dir[k])) return s;
    for (s = 0; s < b.stream_count; s++)
        if (!strcmp(b.streams[s].dir, tl.eng_dir[k])) return tl.eng_stream[k] = s;
    return -1;
}

// Lets go of the Play: nothing decoded, the sound device closed. Its files close on a pool thread: what deletes or
// moves them waits for that on its own thread (play_closing_wait).
static void tl_play_close()
{
    Timeline &tl = g_app.timeline;
    play_free_later(tl.eng);
    tl.eng = 0;
    tl.playing = false;
    tl.parked_us = 0;
}

// The Play's list made again around `at` (opened when there's none, or the lanes changed)
static void tl_play_relist(i64 at)
{
    Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    static PlayList l;
    tl.eng_from = at - TL_PLAY_BACK, tl.eng_to = at + TL_PLAY_SPAN;
    tl_play_list(&l, tl.eng_from, tl.eng_to);
    tl.eng_newest = b.newest_us;
    tl.eng_streams = b.stream_count;
    // The same streams on the same lanes take the new list as they play; other streams open it again
    bool same = tl.eng && l.lane_n == tl.eng_lanes;
    for (i32 k = 0; same && k < l.lane_n; k++) same = !strcmp(b.streams[l.lanes[k].src].dir, tl.eng_dir[k]);
    if (same) {
        play_set_list(tl.eng, l);
    } else {
        bool was = tl.playing;
        tl_play_close();
        tl.eng = play_open(l, g_gpu.device);
        tl.eng_lanes = l.lane_n;
        for (i32 k = 0; k < l.lane_n; k++) {
            str_set(tl.eng_dir[k], b.streams[l.lanes[k].src].dir);
            tl.eng_stream[k] = l.lanes[k].src;
            tl.eng_fx[k] = l.lanes[k].fx;
        }
        if (tl.eng && was) {
            play_seek(tl.eng, at);
            play_run(tl.eng, true, true);
            tl.playing = true;
        }
    }
    play_list_free(&l);
}

// Parks the Play at `at` (it plays on from there when it was playing); `asked` is the playhead it is parked for
static void tl_play_park(i64 at, i64 asked)
{
    Timeline &tl = g_app.timeline;
    if (!tl.eng || at < tl.eng_from || at > tl.eng_to - 10 * TL_SEC || tl.idx->stream_count != tl.eng_streams)
        tl_play_relist(at);
    if (!tl.eng) return;
    play_seek(tl.eng, at);
    tl.parked_us = asked;
}

// Pauses Play, and closes a save from the save panel shown in the preview
static void tl_play_stop()
{
    Timeline &tl = g_app.timeline;
    player_close(&tl.player);
    tl.row_play[0] = 0;
    tl.play_range = false;
    if (tl.eng && tl.playing) {
        play_run(tl.eng, false);
        tl.playing = false;
        tl.playhead_us = tl.play_set_us = tl.parked_us = play_pos(tl.eng);
    }
}

// Before the buffer's files are moved or deleted: the Play, which can be kept for a while after the Timeline is left
// (TL_KEEP_MS), lets go of those it has open
static void tl_play_let_go()
{
    tl_play_stop();
    tl_play_close();
}

// Whether the status line still shows the timeline's save: a save that Play took the line from shows while it runs,
// and a failure stays, but its "Saved" or "Save cancelled" doesn't come back over the preview.
static bool tl_job_shown(const SaveJobView *v, bool played)
{
    if (!v) return false;
    return !played || v->state < SAVE_DONE || v->state == SAVE_FAILED;
}

// A new preview takes the status line: the last save's or share's outcome (a cancelled share's "Cancelled", say)
// goes, and when it's Play (`played`), a save still running goes when it ends (tl_job_shown), unless something still
// follows that save.
static void tl_status_drop(bool played)
{
    Timeline &tl = g_app.timeline;
    if (tl_sharing() || tl.job_edit) return;
    if (tl.share_step >= TL_SHARE_DONE) tl.share_step = TL_SHARE_NONE;
    tl.note[0] = 0;
    SaveJobView *v = save_view(tl.job);
    if (!v || v->state >= SAVE_DONE) tl.job = 0;
    else if (played) tl.job_played = true;
}

// Plays from the playhead at `at`; `range`: In to Out (tl_play_range), else on past them
static void tl_play_start(i64 at, bool range = false)
{
    Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    tl.play_range = range;
    player_close(&tl.player);
    tl.row_play[0] = 0;
    tl_status_drop(true);
    tl.play_error[0] = 0;
    if (!tl.loaded || !b.newest_us) return;
    i64 from = tl_play_from(at);
    if (!tl.eng || tl.parked_us != at) tl_play_park(from, at);
    if (!tl.eng) {
        str_set(tl.play_error, "Couldn't start the preview");
        return;
    }
    tl.play_end = tl_play_end(from);
    tl.play_asked = GetTickCount64();
    tl.play_shown = false;
    tl.play_frames = play_frames(tl.eng);
    play_run(tl.eng, true);
    tl.playing = true;
    tl.playhead_us = tl.play_set_us = play_pos(tl.eng);
}

// Play or Pause. A Play gives the playhead its glow (play_pulse), whether or not the footage is in yet.
static void tl_play_toggle()
{
    Timeline &tl = g_app.timeline;
    Player &p = tl.player;
    if (tl.row_play[0]) { // a save from the save panel: pause and play it
        if (!p.paused && !p.ended) player_pause(&p);
        else {
            if (p.ended) player_seek(&p, 0);
            tl.play_pulse_us = now_us();
            player_play(&p);
        }
        return;
    }
    if (tl.playing) tl_play_stop();
    else tl.play_pulse_us = now_us(), tl_play_start(tl_playhead());
}

// Range play (Shift+Space, Shift+click on Play) zooms to In-Out as it starts. Off: the view stays as it is.
static const bool TL_RANGE_ZOOM = true;
static void tl_zoom_to_sel(i64 now);

// Shift+Space and Shift+click on Play: plays In to Out, from the playhead when it's inside them, else from In, and
// stops at Out. Pauses when playing; plain Play with no In and Out.
static void tl_play_range(i64 now)
{
    Timeline &tl = g_app.timeline;
    bool playing = tl.playing || (tl.player.open && !tl.player.paused);
    if (playing || tl.row_play[0] || !tl.sel_in || tl.sel_out <= tl.sel_in) return tl_play_toggle();
    i64 at = tl_playhead();
    if (at < tl.sel_in || at >= tl.sel_out) at = tl.sel_in;
    tl.playhead_us = at;
    tl.play_pulse_us = now_us();
    tl_play_start(at, true);
    if (!tl.playing) return;
    log_line("timeline: plays In to Out");
    // Zoomed to them unless they're in view already and fill a quarter of it
    i64 view_start = tl.view_end_us - tl.view_span_us, span = tl.sel_out - tl.sel_in;
    bool shown = !tl.follow && tl.sel_in >= view_start && tl.sel_out <= tl.view_end_us && span * 4 >= tl.view_span_us;
    if (TL_RANGE_ZOOM && !shown) tl_zoom_to_sel(now);
}

// Whether sound lane k is muted: its row, or summed (lane k is kind k), every row of that kind.
static bool tl_lane_muted(i32 k, bool summed)
{
    const Timeline &tl = g_app.timeline;
    if (!summed) return k < tl.row_count && word_list_has(tl.muted, tl.rows[k].exe);
    bool any = false;
    for (i32 r = 0; r < tl.row_count; r++) {
        if (tl.rows[r].kind != k) continue;
        if (!word_list_has(tl.muted, tl.rows[r].exe)) return false;
        any = true;
    }
    return any;
}

// Whether sound lane k is soloed: its row, or summed, every row of that kind.
static bool tl_lane_soloed(i32 k, bool summed)
{
    const Timeline &tl = g_app.timeline;
    if (!summed) return k < tl.row_count && word_list_has(tl.solo, tl.rows[k].exe);
    bool any = false;
    for (i32 r = 0; r < tl.row_count; r++) {
        if (tl.rows[r].kind != k) continue;
        if (!word_list_has(tl.solo, tl.rows[r].exe)) return false;
        any = true;
    }
    return any;
}

// Whether row r plays: while any row is soloed, the soloed ones (muted or not); otherwise the ones not muted
static bool tl_row_heard(const Timeline &tl, i32 r)
{
    return tl.solo[0] ? word_list_has(tl.solo, tl.rows[r].exe) : !word_list_has(tl.muted, tl.rows[r].exe);
}

// Whether any row of sound lane k plays
static bool tl_lane_heard(i32 k, bool summed)
{
    const Timeline &tl = g_app.timeline;
    if (!summed) return k < tl.row_count && tl_row_heard(tl, k);
    for (i32 r = 0; r < tl.row_count; r++)
        if (tl.rows[r].kind == k && tl_row_heard(tl, r)) return true;
    return false;
}

// The main mic's endpoint id in buffer index b ("" for Windows' default input), as a save picks it: the one set
// (Config.primary_mic) when it's there, else the default input, else the first mic. False with no mic at all.
static bool tl_mic_main(const BufferIdx &b, char *out, i32 cap)
{
    const char *set = g_app.config.primary_mic;
    i32 first = -1;
    bool fallback = false;
    for (i32 s = 0; s < b.stream_count; s++) {
        const AudioStreamInfo &st = b.streams[s];
        if (!st.mic || !st.seg_count) continue;
        if (set[0] && !strcmp(st.path, set)) {
            strcpy_s(out, cap, st.path);
            return true;
        }
        if (!st.path[0]) fallback = true;
        if (first < 0) first = s;
    }
    if (first < 0) return false;
    strcpy_s(out, cap, fallback ? "" : b.streams[first].path);
    return true;
}

// The mic the Timeline plays (Config.timeline_mic) as it applies to buffer index b: "" the main mic with its sound,
// "raw" the main mic as recorded, else an added input's endpoint id. A mic the buffer doesn't have plays the main
// one with its sound.
static const char *tl_mic_pick(const BufferIdx &b)
{
    const char *pick = g_app.config.timeline_mic;
    if (!pick[0] || !strcmp(pick, "raw")) return pick;
    for (i32 s = 0; s < b.stream_count; s++)
        if (b.streams[s].mic && b.streams[s].seg_count && !strcmp(b.streams[s].path, pick)) return pick;
    return "";
}

// How loud the Timeline plays buffer stream s (its index in tl.idx->streams): 1 or 0, from its row's mute and solo
// and, for a mic, which one is picked (tl_mic_pick). Play hears it at this times tl_volume.
static f32 tl_stream_gain(const Timeline &tl, i32 s)
{
    if (!tl.idx || s < 0 || s >= tl.idx->stream_count || s >= COUNT(tl.stream_row)) return 0;
    i32 r = tl.stream_row[s];
    if (r < 0 || r >= tl.row_count || !tl_row_heard(tl, r)) return 0;
    const AudioStreamInfo &st = tl.idx->streams[s];
    if (!st.mic) return 1;
    const char *pick = tl_mic_pick(*tl.idx);
    if (pick[0] && strcmp(pick, "raw")) return !strcmp(st.path, pick) ? 1.0f : 0.0f;
    char main[128];
    return tl_mic_main(*tl.idx, main, sizeof main) && !strcmp(st.path, main) ? 1.0f : 0.0f;
}

// Whether buffer stream s, a mic, plays with its sound (micfx.cpp): every mic but the main one picked raw
static bool tl_stream_fx(const Timeline &tl, i32 s)
{
    if (!tl.idx || s < 0 || s >= tl.idx->stream_count || !tl.idx->streams[s].mic) return false;
    return strcmp(tl_mic_pick(*tl.idx), "raw") != 0;
}

// The sound changed (a mute, a solo, the mic picked): Play's lanes take their gains at once; a mic's effects
// going on or off opens it again, as a lane's effects are set when it opens
static void tl_play_sound_changed()
{
    Timeline &tl = g_app.timeline;
    if (!tl.eng) return;
    bool fx = false;
    for (i32 k = 0; k < tl.eng_lanes; k++) fx = fx || tl_stream_fx(tl, tl_eng_stream(k)) != tl.eng_fx[k];
    if (fx) { // opened again, its lanes made with the new effects
        bool was = tl.playing;
        i64 at = was ? play_pos(tl.eng) : tl_playhead();
        tl_play_close();
        tl_play_relist(at);
        if (tl.eng && was) {
            play_seek(tl.eng, at);
            play_run(tl.eng, true, true);
            tl.playing = true;
            tl.play_set_us = tl.playhead_us = at;
        }
        return;
    }
    for (i32 k = 0; k < tl.eng_lanes; k++)
        play_lane_gain(tl.eng, k, tl_stream_gain(tl, tl_eng_stream(k)) * tl_volume());
}

// The play bar's volume or mute changed: Play takes it at once (a save previewed, as the bar is drawn). `save` writes
// it to the settings, left for the end of a drag.
static void tl_volume_changed(bool save)
{
    tl_play_sound_changed();
    if (save) config_save(g_app.config, g_app.paths);
}

static void tl_mute_toggle()
{
    play_mute_toggle();
    tl_volume_changed(false);
}

// Mutes sound lane k, or turns it back on, in Play at once
static void tl_lane_mute_toggle(i32 k, bool summed)
{
    Timeline &tl = g_app.timeline;
    bool to = !tl_lane_muted(k, summed);
    for (i32 r = 0; r < tl.row_count; r++)
        if ((summed ? tl.rows[r].kind == k : r == k) && word_list_has(tl.muted, tl.rows[r].exe) != to)
            word_list_toggle(tl.muted, sizeof tl.muted, tl.rows[r].exe);
    tl_play_sound_changed();
}

// Takes every solo off: every row plays again, as its mute says.
static void tl_solo_clear()
{
    Timeline &tl = g_app.timeline;
    tl.solo[0] = 0;
    log_line("timeline: solo off");
    tl_play_sound_changed();
}

// Solos sound lane k, or takes its solo off. Mutes stay as they are and count again once nothing is soloed.
static void tl_lane_solo_toggle(i32 k, bool summed)
{
    Timeline &tl = g_app.timeline;
    bool to = !tl_lane_soloed(k, summed);
    for (i32 r = 0; r < tl.row_count; r++)
        if ((summed ? tl.rows[r].kind == k : r == k) && word_list_has(tl.solo, tl.rows[r].exe) != to)
            word_list_toggle(tl.solo, sizeof tl.solo, tl.rows[r].exe);
    log_line("timeline: solo %s", tl.solo[0] ? tl.solo : "off");
    tl_play_sound_changed();
}

static void tl_mic_set(const char *pick);

// The mic lane's menu: the main mic with its sound, as recorded, then each other mic by name. One with no sound in
// the work area is greyed.
static void tl_mic_menu()
{
    Timeline &tl = g_app.timeline;
    kit_popup_style_push(6);
    if (tl.idx && ImGui::BeginPopup("##micmenu")) {
        const BufferIdx &b = *tl.idx;
        const Config &cfg = g_app.config;
        const char *pick = tl_mic_pick(b);
        char main[128] = "";
        bool has_main = tl_mic_main(b, main, sizeof main);
        i64 a = tl.view_end_us - tl.view_span_us, z = tl.view_end_us;
        auto here = [&](const char *path) { // a stream of that mic reaches into the work area
            for (i32 s = 0; s < b.stream_count; s++) {
                if (!b.streams[s].mic || !b.streams[s].seg_count || strcmp(b.streams[s].path, path)) continue;
                i64 from, to;
                stream_span(b, s, &from, &to);
                if (from < z && to > a) return true;
            }
            return false;
        };
        bool main_here = has_main && here(main);
        ImGui::BeginDisabled(!main_here);
        if (kit_menu_item(!pick[0] ? ICON_CHECK : "", "With effects")) tl_mic_set("");
        if (kit_menu_item(!strcmp(pick, "raw") ? ICON_CHECK : "", "Raw")) tl_mic_set("raw");
        ImGui::EndDisabled();
        for (i32 s = 0; s < b.stream_count; s++) {
            const AudioStreamInfo &st = b.streams[s];
            if (!st.mic || !st.seg_count || (has_main && !strcmp(st.path, main))) continue;
            bool seen = false; // one item a mic, at its first stream
            for (i32 e = 0; e < s && !seen; e++)
                seen = b.streams[e].mic && b.streams[e].seg_count && !strcmp(b.streams[e].path, st.path);
            if (seen) continue;
            const InputDevice *d = config_input(cfg.inputs, cfg.input_count, st.path);
            char name[96];
            input_short_name(d ? d->name : st.exe, name, sizeof name);
            ImGui::PushID(s);
            ImGui::BeginDisabled(!here(st.path));
            if (kit_menu_item(!strcmp(pick, st.path) ? ICON_CHECK : "", name)) tl_mic_set(st.path);
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
}

// Picks the mic the Timeline plays (Config.timeline_mic), kept in the settings
static void tl_mic_set(const char *pick)
{
    if (!strcmp(g_app.config.timeline_mic, pick)) return;
    str_set(g_app.config.timeline_mic, pick);
    config_save(g_app.config, g_app.paths);
    log_line("timeline: plays the mic %s", pick[0] ? pick : "with its sound");
    tl_play_sound_changed();
}

// Every frame: the playhead on what is playing, Play on from a playhead moved while it plays, the list made again
// ahead of where it plays, and the Play parked at a playhead left still.
static void tl_play_update()
{
    Timeline &tl = g_app.timeline;
    Player &p = tl.player;
    if (tl.row_play[0]) { // a save from the save panel: until the playhead is moved, or it's closed
        if (!p.open || tl.playhead_us != tl.play_set_us) tl_play_stop();
        else player_update(&p);
        return;
    }
    const BufferIdx &b = *tl.idx;
    if (!tl.loaded || !b.newest_us) {
        tl_play_close();
        return;
    }
    if (tl.behind_ms && !tl.playing) return; // the playhead may be past its end: parked once it's read again
    u64 ms = GetTickCount64();
    if (tl.playing) {
        if (tl.playhead_us != tl.play_set_us) { // moved by hand: plays on from there
            i64 at = tl.playhead_us, from = tl_play_from(at);
            tl.play_end = tl_play_end(from);
            tl_play_park(from, at);
            tl.playhead_us = tl.play_set_us = from;
            return;
        }
        bool ended = false;
        i64 pos = play_pos(tl.eng, &ended);
        if (!tl.play_shown && play_frames(tl.eng) > tl.play_frames + 1) {
            tl.play_shown = true;
            DEV_LOG("timeline: playing %llu ms after Play", ms - tl.play_asked);
            perf_sample(PERF_PLAY, (i64)(ms - tl.play_asked));
        }
        if (pos >= tl.play_end || ended) { // Play In to Out pauses on Out's frame
            play_run(tl.eng, false);
            tl.playing = false;
            tl.play_range = false;
            if (pos > tl.play_end) pos = tl.play_end;
            tl_play_park(pos, pos);
            tl.playhead_us = tl.play_set_us = pos;
            return;
        }
        tl.playhead_us = tl.play_set_us = pos;
        // The list made again: near its end, or as new footage comes in while it plays near the newest
        if (pos > tl.eng_to - 60 * TL_SEC || (b.newest_us > tl.eng_newest && pos > tl.eng_newest - 60 * TL_SEC))
            tl_play_relist(pos);
        return;
    }
    // A playhead left still is parked at, not at the live edge, which moves on
    if (tl.playhead_us != tl.rest_us || tl.drag != TL_DRAG_NONE) {
        if (tl.playhead_us != tl.rest_us) tl.play_error[0] = 0; // it was about the spot the playhead left
        tl.rest_us = tl.playhead_us;
        tl.rest_since = ms;
        return;
    }
    // Not while footage is deleted or the buffer's folder is renamed: parked, it would hold open a file they change
    if (tl.playhead_us && tl.parked_us != tl.playhead_us && ms - tl.rest_since >= TL_PLAY_REST_MS &&
        !erase_running() && !bm_renaming()) {
        tl_play_park(tl_play_from(tl.playhead_us), tl.playhead_us);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Drawing

static void tl_clock(i64 us, bool secs, char *out, i32 cap)
{
    fmt_hm(local_time(us), out, cap, secs);
}

// A selection edge: the clock time to the tenth of a second ("12:03:04.5", "3:03:04.5 pm")
static void tl_clock_tenths(i64 us, char *out, i32 cap)
{
    SYSTEMTIME t = local_time(us);
    i32 tenth = t.wMilliseconds / 100;
    if (g_app.config.clock_24h) snprintf(out, cap, "%02d:%02d:%02d.%d", t.wHour, t.wMinute, t.wSecond, tenth);
    else
        snprintf(out, cap, "%d:%02d:%02d.%d %s", t.wHour % 12 ? t.wHour % 12 : 12, t.wMinute, t.wSecond, tenth,
                 t.wHour < 12 ? "am" : "pm");
}

// A time in the bar (the playhead, In, Out): the clock time to the millisecond ("22:15:14.617", "10:15:14.617 pm")
static void tl_clock_ms(i64 us, char *out, i32 cap)
{
    SYSTEMTIME t = local_time(us);
    if (g_app.config.clock_24h)
        snprintf(out, cap, "%02d:%02d:%02d.%03d", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    else
        snprintf(out, cap, "%d:%02d:%02d.%03d %s", t.wHour % 12 ? t.wHour % 12 : 12, t.wMinute, t.wSecond,
                 t.wMilliseconds, t.wHour < 12 ? "am" : "pm");
}

// A selection's length, to the tenth of a second under an hour
static void tl_length_tenths(i64 us, char *out, i32 cap)
{
    i64 d = (us + 50000) / 100000; // tenths
    if (d < 600) snprintf(out, cap, "%lld.%lld s", d / 10, d % 10);
    else if (d < 36000) snprintf(out, cap, "%lld min %02lld.%lld s", d / 600, d / 10 % 60, d % 10);
    else snprintf(out, cap, "%lld h %02lld min", d / 36000, d / 600 % 60);
}

static void tl_length(i64 us, char *out, i32 cap)
{
    i64 s = (us + 500000) / TL_SEC;
    if (s < 60) snprintf(out, cap, "%lld s", s);
    else if (s < 3600) snprintf(out, cap, "%lld min %02lld s", s / 60, s % 60);
    else snprintf(out, cap, "%lld h %02lld min", s / 3600, s / 60 % 60);
}

// Local time minus UTC, in us, so ruler ticks fall on round local times.
static i64 tl_utc_offset(i64 now)
{
    SYSTEMTIME local = local_time(now);
    FILETIME ft;
    SystemTimeToFileTime(&local, &ft);
    i64 t = ((i64)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (t - 116444736000000000LL) / 10 - now;
}

// The faint bands behind the tracks: every other step of local time, so zooming only stretches them. Tiers of steps,
// the finest first; the one shown is the finest whose bands are wide enough.
static const i64 TL_BAND_TIERS[] = {5 * TL_SEC, 60 * TL_SEC, 600 * TL_SEC, 3600 * TL_SEC};
enum { TL_BAND_TIER_N = COUNT(TL_BAND_TIERS) };

// Whether the band starting at `t` is a lit one: the even steps of local time (UTC + `off`)
static bool tl_band_on(i64 t, i64 step, i64 off) { return ((t + off) / step) % 2 == 0; }

// How much the bands stand apart when each is `band_px` wide (`s` the UI scale): fully at `full_px` and wider, then
// easing (smoothstep) to none at `gone_px` (g_tl_look.band_full_px, band_gone_px)
static f32 tl_band_fade(f32 band_px, f32 s, f32 gone_px, f32 full_px)
{
    f32 u = ImClamp((band_px - gone_px * s) / ImMax((full_px - gone_px) * s, 1.f), 0.f, 1.f);
    return u * u * (3 - 2 * u);
}

// How strongly each tier's bands show at `px_per_us` (w, one per tier), and the even tint's share, returned: a tier
// narrowing past what tl_band_fade keeps hands its share on to the next tier up, and the top tier's to the tint, so
// the shares always add up to one and the tiers crossfade. The tiers are at least 6x apart, so at most two show.
static f32 tl_band_weights(f64 px_per_us, f32 s, f32 gone_px, f32 full_px, f32 w[TL_BAND_TIER_N])
{
    f32 left = 1;
    for (i32 i = 0; i < TL_BAND_TIER_N; i++) {
        f32 k = tl_band_fade((f32)(TL_BAND_TIERS[i] * px_per_us), s, gone_px, full_px);
        w[i] = left * k;
        left -= w[i];
    }
    return left;
}

// The bands behind a view from x0 to x1 showing `start` on at `px_per_us`, between y0 and y1, `off` added to the
// times they step on (the Timeline's local time; 0 for a clip's own): every other step a faint band, its tier the
// finest wide enough, crossfading to the next as they narrow; past the top tier one even tint of half their
// strength. The editors draw theirs with this too.
static void tl_draw_bands(ImDrawList *dl, f32 x0, f32 x1, i64 start, f64 px_per_us, i64 off, f32 y0, f32 y1, f32 s)
{
    const f32 band_a = g_tl_look.band;
    i64 end = start + (i64)((f64)(x1 - x0) / px_per_us);
    auto x_of = [&](i64 t) { return x0 + (f32)((f64)(t - start) * px_per_us); };
    f32 bw[TL_BAND_TIER_N];
    f32 even = tl_band_weights(px_per_us, s, g_tl_look.band_gone_px, g_tl_look.band_full_px, bw);
    if (even > 0) dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), col32(0xffffff, band_a / 2 * even));
    for (i32 i = 0; i < TL_BAND_TIER_N; i++) {
        i64 bs = TL_BAND_TIERS[i];
        for (i64 t = ((start + off) / bs) * bs - off; bw[i] > 0 && t < end; t += bs) {
            if (!tl_band_on(t, bs, off)) continue;
            f32 xa = ImMax(floorf(x_of(t)), x0), xb = ImMin(floorf(x_of(t + bs)), x1);
            if (xb > xa) dl->AddRectFilled(ImVec2(xa, y0), ImVec2(xb, y1), col32(0xffffff, band_a * bw[i]));
        }
    }
}

static i64 tl_max_span(const BufferIdx &b, i64 now)
{
    i64 have = b.oldest_us ? now - b.oldest_us : 0;
    have += have / 20;
    return have > TL_DAY ? have : TL_DAY;
}

// The footage still being recorded past the index's newest segment: from that segment's end (`from`) to now. The
// segment being written and the next index read only add it in 2 s steps, so while the recorder records and the
// newest segment ended under TL_LIVE_SLACK ago, the Timeline draws the footage up to now, the capture's newest
// picture standing in for its frames (livepic.cpp). A run that just started draws from its first frame on, before
// its first segment is listed. False otherwise, and for another folder's footage.
static const i64 TL_LIVE_SLACK = 8 * TL_SEC;
static bool tl_live_footage(const BufferIdx &b, i64 now, i64 *from)
{
    const Recorder &r = g_app.recorder;
    if (!(r.recording || r.frame0_us) || r.paused || g_app.timeline.folder.s[0]) return false;
    i64 end = b.seg_count ? b.segs[b.seg_count - 1].end_us : 0;
    if (r.frame0_us && end < r.frame0_us) end = r.frame0_us; // none of the run's segments is listed yet
    if (!end || now <= end || now - end > TL_LIVE_SLACK) return false;
    *from = end;
    return true;
}

// Whether stream `st` of the index is one being recorded now: the newest of its app's (or the mic's) streams, while
// the recorder records into this buffer and has that app's stream (or the mic) open (Audio.streams). Its newest
// stretch then reaches now, between a segment listed as done and the next one being listed too.
static bool tl_stream_live(const BufferIdx &b, i32 st, i64 now)
{
    if (!g_app.recorder.recording || g_app.recorder.paused || g_app.timeline.folder.s[0]) return false;
    const AudioStreamInfo &info = b.streams[st];
    if (!info.seg_count) return false;
    const AudioSeg &last = b.audio_segs[info.first_seg + info.seg_count - 1];
    if (!last.open && now - last.end_us > 12 * TL_SEC) return false;
    bool open = false;
    for (i32 i = 0; i < g_app.audio.stream_count && !open; i++) {
        const AudioLive &l = g_app.audio.streams[i];
        open = (l.kind == AUDIO_MIC) == info.mic && (info.mic || !strcmp(l.exe.s, info.exe));
    }
    for (i32 k = 0; open && k < b.stream_count; k++)
        if (b.streams[k].mic == info.mic && (info.mic || !strcmp(b.streams[k].exe, info.exe)) &&
            b.streams[k].start_us > info.start_us)
            return false;
    return open;
}

// While something being recorded isn't in the index yet (a stream that just opened, the game just started), the
// index is read again every TL_CATCH_MS instead of every few seconds, for up to TL_CATCH_FOR_MS: its lane and band
// come in with the least already recorded.
static const u64 TL_CATCH_MS = 150, TL_CATCH_FOR_MS = 5000;
static bool tl_index_lacks(const BufferIdx &b, i64 now)
{
    const Audio &a = g_app.audio;
    if (!g_app.recorder.recording || g_app.timeline.folder.s[0]) return false;
    for (i32 i = 0; i < a.stream_count; i++) {
        const AudioLive &l = a.streams[i];
        bool found = false;
        for (i32 st = 0; st < b.stream_count && !found; st++) {
            const AudioStreamInfo &info = b.streams[st];
            if ((l.kind == AUDIO_MIC) != info.mic || (!info.mic && strcmp(l.exe.s, info.exe)) || !info.seg_count)
                continue;
            const AudioSeg &last = b.audio_segs[info.first_seg + info.seg_count - 1];
            found = last.open || now - last.end_us < 2 * TL_SEC;
        }
        if (!found) return true;
    }
    const char *played = b.activity_count ? b.activity[b.activity_count - 1].exe : "";
    return _stricmp(played, a.game.s) != 0;
}
static void tl_index_catch_up(const BufferIdx &b, i64 now)
{
    static u64 lacks_since, asked;
    u64 ms = GetTickCount64();
    if (!tl_index_lacks(b, now)) {
        lacks_since = 0;
        return;
    }
    if (!lacks_since) lacks_since = ms;
    if (ms - lacks_since > TL_CATCH_FOR_MS || ms - asked < TL_CATCH_MS) return;
    asked = ms;
    tl_ask_index();
}

// Keeps the view within the buffer. A view following now keeps its right edge there. Going live starts following,
// and while live, so does a pan or zoom that reaches the now edge; never when not live.
static void tl_clamp_view(i64 now)
{
    Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    i64 max_span = tl_max_span(b, now);
    if (tl.view_span_us < TL_MIN_SPAN) tl.view_span_us = TL_MIN_SPAN;
    bool current = tl_index_current(); // else how far back the footage goes isn't known yet
    if (current && tl.view_span_us > max_span) tl.view_span_us = max_span;
    i64 margin = tl.view_span_us / 30; // room to see the now edge
    i64 latest = now + margin;
    if (tl.follow) tl.view_end_us = latest;
    i64 earliest = (b.oldest_us ? b.oldest_us : now - TL_DAY) - margin + tl.view_span_us;
    if (current && tl.view_end_us < earliest) tl.view_end_us = earliest;
    if (tl.view_end_us > latest) tl.view_end_us = latest;
    if (!tl.playhead_us && tl.view_end_us == latest) tl.follow = true;
}

// Live on: the playhead on the newest footage (Play stops) and the view following it. Off: the playhead stays on the
// newest footage and the view holds still.
static void tl_live_to(bool on, i64 now)
{
    Timeline &tl = g_app.timeline;
    if (on) {
        tl_play_stop();
        tl.playhead_us = 0;
    } else if (!tl.playhead_us) {
        i64 t = tl_newest_frame(); // a frame that's there, not the edge still being recorded
        tl.playhead_us = t ? t : now;
    }
    tl.follow = on;
    tl_clamp_view(now);
}

// Live on or off, by the player (the Live switch, Home): kept as the Timeline's choice for next time.
static void tl_live_set(bool on, i64 now)
{
    tl_live_to(on, now);
    if (g_app.config.timeline_live != on) {
        g_app.config.timeline_live = on;
        config_save(g_app.config, g_app.paths);
    }
    log_line("timeline: live %s", on ? "on" : "off");
}

// Moving the view to show In and Out only zooms: Pin active keeps the lanes of the view it moved from (a to z), until
// the view moves another way (end and span: the view it moved to).
static struct TlPinHold {
    i64 a, z, end, span;
} g_tl_pin_hold;

// After the view moved to show In and Out, from the view that ended at old_end, old_span long. Moved again with
// nothing else between, it keeps the lanes held already.
static void tl_pin_hold(i64 old_end, i64 old_span)
{
    const Timeline &tl = g_app.timeline;
    TlPinHold &h = g_tl_pin_hold;
    if (!(h.span && h.end == old_end && h.span == old_span)) {
        h.a = old_end - old_span;
        h.z = old_end;
    }
    h.end = tl.view_end_us;
    h.span = tl.view_span_us;
}

// The range Pin active looks for sound in: the view (a to z), or the one held while the view is still where In and
// Out put it
static void tl_pin_range(i64 *a, i64 *z)
{
    const Timeline &tl = g_app.timeline;
    TlPinHold &h = g_tl_pin_hold;
    if (h.span && tl.view_end_us == h.end && tl.view_span_us == h.span) {
        *a = h.a;
        *z = h.z;
    } else {
        h = {};
    }
}

// The view on the selection, with 8% of the view free before In and after Out
static void tl_zoom_to_sel(i64 now)
{
    Timeline &tl = g_app.timeline;
    i64 old_end = tl.view_end_us, old_span = tl.view_span_us;
    i64 span = tl.sel_out - tl.sel_in;
    tl.follow = false;
    tl.view_span_us = span * 100 / 84;
    if (tl.view_span_us < TL_MIN_SPAN) tl.view_span_us = TL_MIN_SPAN;
    tl.view_end_us = tl.sel_out + (tl.view_span_us - span) / 2;
    tl_clamp_view(now);
    tl_pin_hold(old_end, old_span);
}

// The view on the whole buffer, zoomed all the way out
static void tl_zoom_all(const BufferIdx &b, i64 now)
{
    Timeline &tl = g_app.timeline;
    i64 have = now - (b.oldest_us ? b.oldest_us : now - TL_DAY);
    tl.view_span_us = have * 30 / 28; // the whole buffer inside the margins
    tl.view_end_us = now + tl.view_span_us / 30;
    tl.follow = false;
    tl_clamp_view(now);
}

// The bar's zoom button. True when the last press zoomed to the selection, so the next shows the whole buffer;
// cleared with the selection.
static bool g_tl_fitted;

// True when the button's next press shows the whole buffer: always, with no selection
static bool tl_fit_next_all(bool has_sel)
{
    if (!has_sel) g_tl_fitted = false;
    return g_tl_fitted || !has_sel;
}

static void tl_fit_press(const BufferIdx &b, bool has_sel, i64 now)
{
    if (tl_fit_next_all(has_sel)) tl_zoom_all(b, now);
    else tl_zoom_to_sel(now);
    g_tl_fitted = has_sel && !g_tl_fitted;
}

// The \ key: the whole buffer, and pressed again the view it left, as it was. Ctrl+\ does the same with In to Out.
// Any other zoom or pan in between forgets that view, so the next press zooms again.
static struct TlFitBack {
    bool back;                 // the next press of `key` goes back to `end` and `span`
    i32  key;                  // 1 for \, 3 for Ctrl+\ (the key it zoomed with)
    i64  end, span;            // the view before the whole buffer
    bool follow;
    i64  fit_end, fit_span;    // the whole buffer's view, to see whether it was left
    bool fit_follow;
} g_tl_fit_back;

// Whether the view is still the one shown at end and span (one following now moves with it). Rounding as the view
// is kept in the buffer moves it by a few us, far under a pixel: that still counts as the same view.
static bool tl_view_still(i64 end, i64 span, bool follow)
{
    const Timeline &tl = g_app.timeline;
    i64 slack = span / 4096 + 1;
    return llabs(tl.view_span_us - span) <= slack && tl.follow == follow &&
           (follow || llabs(tl.view_end_us - end) <= slack);
}

// \ (key 1): the whole buffer; Ctrl+\ (key 3): In to Out, as the bar's zoom button does, or nothing without them
static void tl_fit_toggle(const BufferIdx &b, i64 now, i32 key = 1)
{
    Timeline &tl = g_app.timeline;
    TlFitBack &f = g_tl_fit_back;
    if (f.back && f.key == key && tl_view_still(f.fit_end, f.fit_span, f.fit_follow)) {
        tl.view_end_us = f.end;
        tl.view_span_us = f.span;
        tl.follow = f.follow;
        tl_clamp_view(now);
        f.back = false;
        if (key == 3) g_tl_fitted = false;
        log_line("timeline: zoom key: back to the view before");
        return;
    }
    if (key == 3 && !(tl.sel_in && tl.sel_out > tl.sel_in)) {
        log_line("timeline: zoom key: Ctrl+\\ with no In/Out");
        return;
    }
    f = {true, key, tl.view_end_us, tl.view_span_us, tl.follow};
    if (key == 3) {
        tl_zoom_to_sel(now);
        g_tl_fitted = true; // the bar's button shows the whole buffer next, as after its own zoom to In/Out
        log_line("timeline: zoom key: In to Out");
    } else {
        tl_zoom_all(b, now);
        log_line("timeline: zoom key: the whole buffer");
    }
    f.fit_end = tl.view_end_us, f.fit_span = tl.view_span_us, f.fit_follow = tl.follow;
}

// Shift+\: this much in view, around the playhead, wherever it is. A view at Live keeps following.
static const i64 TL_CLOSE_SPAN = 15 * TL_SEC;

static void tl_zoom_playhead(i64 at, i64 now)
{
    Timeline &tl = g_app.timeline;
    tl.view_span_us = TL_CLOSE_SPAN;
    tl.view_end_us = at + TL_CLOSE_SPAN / 2;
    tl.follow = false;
    tl_clamp_view(now);
    g_tl_fit_back.back = false;
    log_line("timeline: zoom key: close around the playhead");
}

// The \ key, wherever it is on this keyboard layout (VkKeyScan), from the window's messages (g_tl_backslash).
// Windows sends keys only to the window with the focus, so these work only then. Where typing \ takes AltGr
// (Ctrl+Alt), Ctrl+\ can't be told from \ and there is none.

// A press of \ (1), Shift+\ (2) or Ctrl+\ (3), for the next frame
static void tl_zoom_key(i32 k)
{
    g_tl_backslash = k;
    ui_wake();
}

static void tl_zoom_key_message(UINT msg, WPARAM wp, LPARAM lp)
{
    if ((msg != WM_KEYDOWN && msg != WM_SYSKEYDOWN) || (lp & (1 << 30))) return; // a held key's repeats aren't presses
    if (g_app.ui.screen != SCREEN_TIMELINE && g_app.ui.screen != SCREEN_EDITOR) return;
    SHORT scan = VkKeyScanW(L'\\');
    if (scan == -1 || (WPARAM)(scan & 0xff) != wp) return;
    i32 needs = (scan >> 8) & 7; // what typing \ takes: 1 Shift, 2 Ctrl, 4 Alt (Ctrl+Alt: AltGr)
    bool shift = GetKeyState(VK_SHIFT) < 0, ctrl = GetKeyState(VK_CONTROL) < 0, alt = GetKeyState(VK_MENU) < 0;
    bool need_shift = needs & 1, need_ctrl = needs & 2;
    if (alt != ((needs & 4) != 0) || (need_ctrl && !ctrl) || (need_shift && !shift)) return;
    bool more_ctrl = ctrl && !need_ctrl, more_shift = shift && !need_shift;
    if (more_ctrl && more_shift) return;
    tl_zoom_key(more_ctrl ? 3 : more_shift ? 2 : 1);
}

static i64 replay_local_us(const SYSTEMTIME &local); // replays.cpp

// A time in the bar being typed: the playhead's, In or Out. `base` is the time it started from, whose day
// the typed clock time is on.
enum { TL_EDIT_NONE, TL_EDIT_PLAY, TL_EDIT_IN, TL_EDIT_OUT };
static struct {
    i32 what;
    i64 base;
    f32 x, w; // its place in the bar
    char text[32];
    bool bad, focus, armed; // armed: it has had the keyboard, so losing it closes the box
} g_tl_edit;

static KitClock tl_clock_of(i64 us)
{
    SYSTEMTIME t = local_time(us);
    return {t.wHour, t.wMinute, t.wSecond, t.wMilliseconds};
}

// The clock time `c` as wall-clock us: on the day before, of or after `base`, whichever is nearest `base` among those
// in lo..hi (the footage), or nearest `base` when none is. So 23:50 typed at 00:10 is last night's when there's
// footage then.
static i64 tl_clock_us(const KitClock &c, i64 base, i64 lo, i64 hi)
{
    i64 best = 0;
    bool best_in = false;
    for (i32 d = -1; d <= 1; d++) {
        SYSTEMTIME t = local_time(base + d * 24 * 3600 * TL_SEC);
        t.wHour = (WORD)c.h, t.wMinute = (WORD)c.m, t.wSecond = (WORD)c.s, t.wMilliseconds = (WORD)c.ms;
        i64 u = replay_local_us(t);
        bool in = u >= lo && u <= hi;
        bool nearer = llabs(u - base) < llabs(best - base);
        if (!best || (in && !best_in) || (in == best_in && nearer)) best = u, best_in = in;
    }
    return best;
}

// A time for the playhead, from a click or drag on the tracks, Go to time or a frame step: anywhere up to now, gaps
// and the stretches before and after the footage too (the preview is black there). On the footage still being
// recorded (tl_live_footage) the capture's newest picture shows.
static i64 tl_on_footage(const BufferIdx &, i64 t)
{
    i64 now = now_us();
    return t < now ? t : now - 1;
}

static i64 tl_on_frame(i64 t);

// Puts what the box is for at `t`, kept on the footage and on its nearest frame: the playhead, In or Out. False,
// and nothing set, when In would land at or after Out, or Out at or before In.
static bool tl_edit_apply(i64 t, i64 now)
{
    Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    i64 oldest = b.oldest_us ? b.oldest_us : now, newest = b.newest_us > oldest ? b.newest_us : now;
    t = tl_on_frame(ImClamp(t, oldest, newest));
    if (g_tl_edit.what == TL_EDIT_IN) {
        if (t >= tl.sel_out) return false;
        tl.sel_in = t;
    } else if (g_tl_edit.what == TL_EDIT_OUT) {
        if (t <= tl.sel_in) return false;
        tl.sel_out = t;
    } else {
        tl.playhead_us = tl_on_footage(b, t);
        if (t < tl.view_end_us - tl.view_span_us || t > tl.view_end_us) { // out of sight: brought to the middle
            tl.follow = false;
            tl.view_end_us = t + tl.view_span_us / 2;
            tl_clamp_view(now);
        }
    }
    return true;
}

static void tl_zoom(f64 factor, i64 around, i64 now)
{
    Timeline &tl = g_app.timeline;
    i64 start = tl.view_end_us - tl.view_span_us;
    f64 frac = zoom_keep_frac((f64)around, (f64)start, (f64)tl.view_span_us);
    i64 span = (i64)((f64)tl.view_span_us * factor);
    i64 max_span = tl_max_span(*tl.idx, now);
    if (span < TL_MIN_SPAN) span = TL_MIN_SPAN;
    if (span > max_span) span = max_span;
    tl.view_span_us = span;
    // The time zoomed around stays put. A view following now keeps following while its right edge still reaches
    // now; one that zoomed in away from the now edge stops following, as a pan does.
    i64 end = around + (i64)((1 - frac) * (f64)span);
    if (!tl.follow || end < now) {
        tl.follow = false;
        tl.view_end_us = end;
    }
    tl_clamp_view(now);
}

// The view as drawn takes the real one: for what follows the mouse, which never eases
static void tl_view_snap()
{
    Timeline &tl = g_app.timeline;
    tl.shown_end = tl.view_end_us;
    tl.shown_span = tl.view_span_us;
}

// The view stops where it is drawn, for a drag that takes it from there
static void tl_view_hold()
{
    Timeline &tl = g_app.timeline;
    if (!tl.shown_span) return;
    tl.view_end_us = tl.shown_end;
    tl.view_span_us = tl.shown_span;
}

// Before the view is drawn: when the Timeline wasn't drawn last frame, the view and playhead show as they are
static void tl_ease_begin()
{
    Timeline &tl = g_app.timeline;
    if (tl.shown_span && tl.shown_frame == ImGui::GetFrameCount() - 1) return;
    tl_view_snap();
    tl.shown_play = tl_playhead();
    tl.shown_last_end = tl.view_end_us;
    tl.shown_last_span = tl.view_span_us;
    tl.shown_last_follow = tl.follow;
}

// One frame's step of the view drawn (end, span) toward (to_end, to_span), `k` of the way. A zoom keeps the time it
// zooms around in its place and changes the span by even ratios, so a minute-to-a-day Fit passes through the zooms
// between; a move whose still point lies far outside the view goes evenly. Lands when under half a pixel off, `w`
// pixels across. False once landed.
static bool tl_ease_view(i64 *end, i64 *span, i64 to_end, i64 to_span, f64 k, f64 w)
{
    f64 s0 = (f64)*span, s1 = (f64)to_span, a0 = (f64)(*end - *span), a1 = (f64)(to_end - to_span);
    f64 px_us = w / s1;
    if (fabs(a1 - a0) * px_us < 0.5 && fabs((f64)(to_end - *end)) * px_us < 0.5) {
        *end = to_end, *span = to_span;
        return false;
    }
    f64 f = s0 != s1 ? (a1 - a0) / (s0 - s1) : 1e9; // where the still point sits across the view
    f64 s, a;
    if (fabs(f - 0.5) <= 1.5) {
        s = exp(log(s0) + (log(s1) - log(s0)) * k);
        a = a0 + f * s0 - f * s;
    } else {
        s = s0 + (s1 - s0) * k;
        a = a0 + (a1 - a0) * k;
    }
    *span = (i64)s;
    *end = (i64)(a + s);
    return true;
}

// How far a frame `dt` s after the last steps an ease (tl_ease_view's k): a fast ease-out, about 75 ms to 95%. The
// editors' views ease with it too.
static f64 tl_ease_k(f32 dt)
{
    const f64 TAU = 0.025;
    if (dt > 1 / 50.f) dt = 1 / 50.f; // the first frame after a quiet wait eases from where it was
    return 1 - exp(-(f64)dt / TAU);
}

// After this frame's input: the view and the playhead as drawn step toward the real ones (tl_ease_k). Wheel ticks
// move the real view, so they stack. A view following now moves with it, unless it just started following or its
// span changed. The playhead doesn't ease while it plays or a drag moves it. `w`: the bars' width in pixels.
static void tl_ease(f32 w)
{
    Timeline &tl = g_app.timeline;
    tl.shown_frame = ImGui::GetFrameCount();
    f64 k = tl_ease_k(ImGui::GetIO().DeltaTime);
    if (tl.follow && tl.shown_last_follow && tl.view_span_us == tl.shown_last_span)
        tl.shown_end += tl.view_end_us - tl.shown_last_end;
    tl.shown_last_end = tl.view_end_us;
    tl.shown_last_span = tl.view_span_us;
    tl.shown_last_follow = tl.follow;
    f64 px = w > 1 ? (f64)w : 1;
    bool moving = tl_ease_view(&tl.shown_end, &tl.shown_span, tl.view_end_us, tl.view_span_us, k, px);
    i64 play = tl_playhead();
    bool playing = (tl.player.open && !tl.player.paused) || tl.playing;
    // Live: the playhead is the edge moving with the clock, drawn where it is
    if (!play || !tl.shown_play || playing || !tl.playhead_us || (tl.drag != TL_DRAG_NONE && tl.dragged)) {
        tl.shown_play = play;
    } else {
        f64 d = (f64)(play - tl.shown_play);
        i64 step = (i64)(d * k);
        if (fabs(d) * px / (f64)tl.shown_span < 0.5 || !step) tl.shown_play = play;
        else tl.shown_play += step, moving = true;
    }
    if (moving) ui_wake(2);
}

// Keeps the selection on footage times, at least a second long.
// Keeps the in and out on the footage and, unless any_length (a Shift drag still held), at least a second apart
static void tl_clamp_selection(bool any_length = false)
{
    Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    if (!tl.sel_in || !b.seg_count || !tl_index_current()) return;
    i64 lo = b.oldest_us, hi = b.newest_us;
    if (tl.sel_in < lo) tl.sel_in = lo;
    if (tl.sel_out > hi) tl.sel_out = hi;
    if (!any_length && tl.sel_out - tl.sel_in < TL_SEC) {
        if (tl.sel_in + TL_SEC <= hi) tl.sel_out = tl.sel_in + TL_SEC;
        else tl.sel_in = tl.sel_out - TL_SEC;
    }
}

static void tl_move_selection(i64 by)
{
    Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    if (!tl.sel_in) return;
    i64 len = tl.sel_out - tl.sel_in;
    if (tl.sel_in + by < b.oldest_us) by = b.oldest_us - tl.sel_in;
    if (tl.sel_out + by > b.newest_us) by = b.newest_us - tl.sel_out;
    tl.sel_in += by;
    tl.sel_out = tl.sel_in + len;
}

// `t` on the nearest frame of the footage there: its run's frames come every 1/fps of that run from its first one.
// As it is when the run doesn't say its frame rate.
static i64 tl_on_frame(i64 t)
{
    if (!g_app.timeline.idx) return t;
    const BufferIdx &b = *g_app.timeline.idx;
    if (!b.seg_count) return t;
    i32 i = tl_seg_after(b, t);
    if (i >= b.seg_count) i = b.seg_count - 1;
    const VideoRun &r = b.runs[b.segs[i].run];
    if (r.fps <= 0) return t;
    f64 fps = r.fps;
    i64 a = r.anchor_us;
    f64 k = floor((f64)(t - a) * fps / 1e6 + 0.5);
    return a + (i64)(k * 1e6 / fps + 0.5);
}

// Sets the start (or end) of the selection at `t`, on its frame, making a 30 s one if there's none.
static void tl_set_edge(bool in, i64 t)
{
    Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    if (!b.seg_count) return;
    t = tl_on_frame(t);
    // With no other end, or the other end on the wrong side, it goes as far as the buffer reaches
    if (in) {
        if (!tl.sel_in || tl.sel_out <= t) tl.sel_out = b.newest_us;
        tl.sel_in = t;
    } else {
        if (!tl.sel_in || tl.sel_in >= t) tl.sel_in = b.oldest_us;
        tl.sel_out = t;
    }
    tl_clamp_selection();
}

// The newest footage's first frame (its keyframe); with no video the end of the sound, 0 with neither
static i64 tl_newest_frame()
{
    const BufferIdx &b = *g_app.timeline.idx;
    return b.seg_count ? b.segs[b.seg_count - 1].start_us : b.newest_us;
}

// The playhead: where it was put, or with none (Live) the live edge: now while the footage is being recorded
// (tl_live_footage), else the newest footage's first frame
static i64 tl_playhead()
{
    Timeline &tl = g_app.timeline;
    if (tl.playhead_us) return tl.playhead_us;
    i64 now = now_us(), from;
    return tl_live_footage(*tl.idx, now, &from) ? now : tl_newest_frame();
}

// The hotkey's selection: the last 30 s, or the one left there if it ended within the minute. The index may not be
// there yet (it's read once the Timeline shows), so the 30 s are put on their frames when it lands.
static void tl_quick_pick(i64 now)
{
    Timeline &tl = g_app.timeline;
    if (!(tl.sel_in && tl.sel_out > tl.sel_in && now - tl.sel_out < 60 * TL_SEC)) {
        tl.sel_out = tl_on_frame(now - TL_SEC);
        tl.sel_in = tl.sel_out - 30 * TL_SEC;
        tl.sel_unframed = !tl_index_current();
    }
    tl.playhead_us = tl.sel_in;
}

// An index landed: a selection picked without one goes on its frames, and the playhead with it if it's still at In
static void tl_quick_frames()
{
    Timeline &tl = g_app.timeline;
    if (!tl.sel_unframed) return;
    tl.sel_unframed = false;
    if (!tl.sel_in || tl.sel_out <= tl.sel_in) return;
    bool at_in = tl.playhead_us == tl.sel_in;
    tl.sel_in = tl_on_frame(tl.sel_in);
    tl.sel_out = tl_on_frame(tl.sel_out);
    if (at_in) tl.playhead_us = tl.sel_in;
}

// The timeline hotkey, pressed in a game: the last 2 minutes following now, the last 30 s picked (or the selection
// left there, if it ended within the minute). Enter saves it and hides the window, Esc just hides it.
static void timeline_quick()
{
    Timeline &tl = g_app.timeline;
    ui_show(SCREEN_TIMELINE);
    i64 now = now_us();
    tl.quick = true;
    tl.follow = g_app.config.timeline_live;
    tl.view_span_us = 120 * TL_SEC;
    tl.view_end_us = now + tl.view_span_us / 30;
    tl_index_behind();
    tl_quick_pick(now);
    log_line("timeline: quick save");
}

// Quick save is done: back to the game
static void tl_quick_done()
{
    Timeline &tl = g_app.timeline;
    if (!tl.quick) return;
    tl.quick = false;
    PostMessageW(g_app.ui.hwnd, WM_CLOSE, 0, 0);
}

// Steps the playhead one frame of the footage there (60 fps when its run doesn't say), pausing Play.
static void tl_frame_step(i32 dir)
{
    Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    if (!b.seg_count) return;
    tl_play_stop();
    i64 at = tl_on_frame(tl_playhead());
    i32 i = tl_seg_after(b, at);
    if (i >= b.seg_count) i = b.seg_count - 1;
    i32 fps = b.runs[b.segs[i].run].fps;
    i64 t = tl_on_footage(b, tl_on_frame(at + dir * (i64)(1e6 / (fps > 0 ? fps : 60) + 0.5)));
    tl.playhead_us = t;
    if (t < tl.view_end_us - tl.view_span_us || t > tl.view_end_us) { // out of sight: brought to the middle
        tl.follow = false;
        tl.view_end_us = t + tl.view_span_us / 2;
    }
}

static void tl_keys(i64 now)
{
    Timeline &tl = g_app.timeline;
    ImGuiIO &io = ImGui::GetIO();
    i32 backslash = g_tl_backslash; // taken each frame, so a press while typing or in a popup is dropped
    g_tl_backslash = 0;
    if (io.WantTextInput || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        if (backslash) log_line("timeline: zoom key dropped (%s)", io.WantTextInput ? "typing" : "a popup is open");
        return;
    }
    // Keyboard navigation would act on these too (Enter pressing the focused button), so the timeline owns them.
    static const ImGuiKey owned[] = {ImGuiKey_LeftArrow, ImGuiKey_RightArrow, ImGuiKey_UpArrow, ImGuiKey_DownArrow,
                                     ImGuiKey_Enter, ImGuiKey_KeypadEnter, ImGuiKey_Space};
    ImGuiID owner = ImGui::GetID("timeline keys");
    for (ImGuiKey k : owned) ImGui::SetKeyOwner(k, owner);

    i64 step = io.KeyShift ? 10 * TL_SEC : TL_SEC;
    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) tl_move_selection(-step);
    if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) tl_move_selection(step);
    if (wa_key(WA_KEY_IN)) tl_set_edge(true, tl_playhead());
    if (wa_key(WA_KEY_OUT)) tl_set_edge(false, tl_playhead());
    if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))
        tl_clip_act(TL_ACT_SAVE);
    bool has_sel = tl.sel_in && tl.sel_out > tl.sel_in;
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        if (tl.row_play[0]) tl_play_stop(); // back to the footage
        else if (has_sel) {
            tl.sel_in = tl.sel_out = 0;
            log_line("timeline: selection cleared");
        } else tl_quick_done();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Delete, false) && tl_erase_ok()) tl.erase_ask = true;
    if (wa_key(WA_KEY_PLAY_RANGE)) tl_play_range(now);
    if (wa_key(WA_KEY_PLAY)) tl_play_toggle();
    if (!io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Comma)) tl_frame_step(-1);
    if (!io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Period)) tl_frame_step(1);
    i64 centre = tl.view_end_us - tl.view_span_us / 2;
    if (ImGui::IsKeyPressed(ImGuiKey_Equal) || ImGui::IsKeyPressed(ImGuiKey_KeypadAdd)) tl_zoom(0.5, centre, now);
    if (ImGui::IsKeyPressed(ImGuiKey_Minus) || ImGui::IsKeyPressed(ImGuiKey_KeypadSubtract)) tl_zoom(2, centre, now);
    if (wa_key(WA_KEY_HOME)) tl_live_set(tl.playhead_us != 0, now);
    if (wa_key(WA_KEY_MUTE)) tl_mute_toggle();
    if (backslash == 1 || backslash == 3) tl_fit_toggle(*tl.idx, now, backslash);
    if (backslash == 2) tl_zoom_playhead(tl_playhead(), now);
}

// The ruler's tick step: the smallest that leaves `min_px` between labels.
static i64 tl_tick_step(f64 px_per_us, f32 min_px)
{
    static const i64 steps[] = {1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600, 7200, 10800, 21600, 43200};
    for (i64 s : steps)
        if ((f64)(s * TL_SEC) * px_per_us >= min_px) return s * TL_SEC;
    return 86400 * TL_SEC;
}

struct TlCanvas {
    ImDrawList *dl;
    f32         x0, x1;      // the bar area, left of it are the row labels
    i64         start, span; // the view
    f64         px_per_us;
};

static f32 tl_x(const TlCanvas &c, i64 t) { return c.x0 + (f32)((f64)(t - c.start) * c.px_per_us); }

static i64 tl_t(const TlCanvas &c, f32 x) { return c.start + (i64)((f64)(x - c.x0) / c.px_per_us); }

// How long a column of the bars is: two pixels, the narrowest anything is drawn as. Gathered into columns, a row
// has at most about two runs a column, so TL_RUNS_MAX holds them at any zoom on any screen.
static i64 tl_col_us(const TlCanvas &c) { return (i64)(2 / c.px_per_us) + 1; }
enum { TL_RUNS_MAX = 8192 };

// Draws [a, b] as a bar in one row, clipped to the view, at least a pixel wide.
static void tl_span(const TlCanvas &c, i64 a, i64 b, f32 y, f32 h, ImU32 col)
{
    f32 xa = tl_x(c, a), xb = tl_x(c, b);
    if (xb < c.x0 || xa > c.x1) return;
    if (xa < c.x0) xa = c.x0;
    if (xb > c.x1) xb = c.x1;
    if (xb - xa < 1) xb = xa + 1;
    c.dl->AddRectFilled(ImVec2(xa, y), ImVec2(xb, y + h), col, 2);
}

// Spans that touch, or whose gap is under a pixel and couldn't be seen anyway, are drawn as one.
struct TlRun { i64 a, z; };

// Returns the run it drew to make room for [a, z] (a = 0 when it drew none).
static TlRun tl_run_add(const TlCanvas &c, TlRun *r, i64 a, i64 z, f32 y, f32 h, ImU32 col)
{
    TlRun drawn = {};
    if (r->a && (a - r->z <= 50000 || (f64)(a - r->z) * c.px_per_us < 1)) {
        if (z > r->z) r->z = z;
        return drawn;
    }
    if (r->a) tl_span(c, r->a, r->z, y, h, col), drawn = *r;
    r->a = a;
    r->z = z;
    return drawn;
}

// The footage and each sound stream as runs: segments joined where the gap between them is 50 ms or less, as
// tl_run_add joins them. Made once per index, so a wide view draws from a few hundred runs, not every segment.
// A stream's open last segment has no end yet: its run's `open` is that segment's start, and the run reaches on to
// min(now, open + 12 s) (tl_snd_end).
struct TlSpan { i64 a, z, open; };
static TlSpan *g_tl_foot; // the footage's runs (tl.idx's segs)
static i32 g_tl_foot_count;
static TlSpan *g_tl_snd;      // every stream's runs, by stream
static i32 *g_tl_snd_first;   // stream st's runs are g_tl_snd[g_tl_snd_first[st]] up to g_tl_snd_first[st + 1]
static i32 g_tl_snd_streams;

// Adds a segment to the runs out[0..n), returns the new count
static i32 tl_span_join(TlSpan *out, i32 n, i64 a, i64 z, i64 open)
{
    if (n && !out[n - 1].open && a - out[n - 1].z <= 50000) {
        if (z > out[n - 1].z) out[n - 1].z = z;
        out[n - 1].open = open;
        return n;
    }
    out[n] = {a, z, open};
    return n + 1;
}

static i64 tl_snd_end(const TlSpan &r, i64 now)
{
    if (!r.open) return r.z;
    i64 e = ImMin(now, r.open + 12 * TL_SEC);
    return e > r.z ? e : r.z;
}

// The first of runs[0..n) that ends after t
static i32 tl_span_after(const TlSpan *runs, i32 n, i64 t)
{
    i32 lo = 0, hi = n;
    while (lo < hi) {
        i32 mid = (lo + hi) / 2;
        if (runs[mid].z <= t) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static void tl_runs_take(const BufferIdx &b)
{
    free(g_tl_foot);
    free(g_tl_snd);
    free(g_tl_snd_first);
    g_tl_foot = (TlSpan *)malloc((b.seg_count ? b.seg_count : 1) * sizeof *g_tl_foot);
    g_tl_snd = (TlSpan *)malloc((b.audio_seg_count ? b.audio_seg_count : 1) * sizeof *g_tl_snd);
    g_tl_snd_first = (i32 *)malloc((b.stream_count + 1) * sizeof *g_tl_snd_first);
    g_tl_foot_count = g_tl_snd_streams = 0;
    if (!g_tl_foot || !g_tl_snd || !g_tl_snd_first) return;
    for (i32 i = 0; i < b.seg_count; i++)
        g_tl_foot_count = tl_span_join(g_tl_foot, g_tl_foot_count, b.segs[i].start_us, b.segs[i].end_us, 0);
    i32 n = 0;
    for (i32 st = 0; st < b.stream_count; st++) {
        g_tl_snd_first[st] = n;
        i32 first = n;
        const AudioStreamInfo &info = b.streams[st];
        for (i32 j = 0; j < info.seg_count; j++) {
            const AudioSeg &seg = b.audio_segs[info.first_seg + j];
            // An open segment is the one being written, or one left behind when Rekodr was killed: segments are
            // 10 s, so it can't reach past that (else a dead stream would seem to run up to now).
            n = first + tl_span_join(g_tl_snd + first, n - first, seg.start_us, seg.open ? seg.start_us : seg.end_us,
                                     seg.open ? seg.start_us : 0);
        }
    }
    g_tl_snd_first[b.stream_count] = n;
    g_tl_snd_streams = b.stream_count;
}

// ---------------------------------------------------------------------------------------------------------------
// The video row's colour strip: each segment's most prominent colour (its first keyframe's, media_colour), drawn as a
// gradient on the time grid. Colours are kept in the cache's Timeline colours, a file a run, <run>.bin (tl_col_bin):
// TL_COL_FILE, then 8 bytes a segment by its number (v_00012.mkv's at 100), so each is read once; a run's file goes
// once the run is gone from the buffer. A file made by another pick
// is emptied the first time it's read, so its run is read again once. While the strip is drawn, EXPORT_COLOURS_MAX
// segments at a time that have none yet are read: those in view first, oldest first, then the rest of the buffer from
// the newest back, by two idle export workers side by side. Each colour is taken as it comes. Those that come in for
// footage in view show only as one continuous fill (tl_fill_*). While the strip isn't on screen, the background fill
// (tl_col_bg_*) reads the colours of the segments the recorder finishes, so the strip is ready when the Timeline opens.

static const u32 TL_COL_NONE = EXPORT_COLOUR_NONE; // a segment with no picture to give: kept, so not asked again
static const u32 TL_COL_FILE = 0x434c0005;  // a colours file's first 4 bytes: how its colours were read (media_colours)

struct TlColRun {
    Path bin;      // the run's colours file (tl_col_bin)
    u32 (*c)[2];   // by segment number: its prominent colour (0 not read yet, TL_COL_NONE, else 0xff000000 |
    i32  n;        // 0xRRGGBB) and its average
};

// Shared with the colour worker, under g_tl.lock
struct TlColShared {
    CONDITION_VARIABLE wake;
    HANDLE             thread; // started on first use; main thread only
    bool               want, done;
    i32                n;
    Path               files[EXPORT_COLOURS_MAX], bins[EXPORT_COLOURS_MAX];
    i32                num[EXPORT_COLOURS_MAX];
    u32                out[EXPORT_COLOURS_MAX][2]; // prominent and average (export_colours)
    bool               have[EXPORT_COLOURS_MAX]; // answers in out so far
    bool               ok;
};
static TlColShared g_tl_colw;

// Main thread only
static TlColRun *g_tl_col_runs;
static i32       g_tl_col_run_n;
static u32      *g_tl_seg_col;               // tl.idx's segments' prominent colours, by index (0 when none yet)
static u32      *g_tl_seg_avg;               // and their average colours
static i32      *g_tl_seg_num;               // and their numbers
static i32       g_tl_col_asked[EXPORT_COLOURS_MAX]; // the asked segments' runs (in g_tl_col_runs)
static i64       g_tl_col_asked_us[EXPORT_COLOURS_MAX]; // and their starts
static i64       g_tl_col_asked_end[EXPORT_COLOURS_MAX]; // and ends
static const u64 TL_COL_FADE_MS = 300;       // a newest segment's colour fades in over the live colours this long
static struct {
    i64 start_us; // the segment's start
    u64 tick;     // when its colour came
} g_tl_col_came[64];
static i32 g_tl_col_came_at;

// The fill: colours that came in for footage in view show as one continuous run from where the fill stands
// (g_tl_fill.at). It moves on, at most TL_FILL_PX_S screen pixels a second, over footage whose colour has come in,
// and waits at the first segment whose colour is still being read; one that came in further on waits, hidden, until
// the fill reaches it. With nothing waiting, there is no fill.
static const f32 TL_FILL_PX_S = 1500;
static const i64 TL_FILL_GAP_US = 50000; // footage closer than this counts as one run
static struct {
    struct { i64 a, z; } wait[512]; // came in, not reached yet, by start
    i32 n;
    i64 at;      // where the fill stands, 0 with none
    u64 tick;    // when it last moved
} g_tl_fill;

// A colour came in for footage [a, z) on show: it waits for the fill
static void tl_fill_add(i64 a, i64 z)
{
    auto &f = g_tl_fill;
    if (f.n == COUNT(f.wait)) return; // shown at once
    i32 k = f.n++;
    while (k > 0 && f.wait[k - 1].a > a) f.wait[k] = f.wait[k - 1], k--;
    f.wait[k] = {a, z};
    if (f.n == 1 || a < f.at) f.at = a; // the first to wait starts the fill
}

// The fill moved on by `budget_us` of footage: over what waits at it, and across stretches where `pending(a, z)`
// says no colour is still being read (already shown, or no footage); it stops at one that is.
template <class P> static void tl_fill_step(i64 budget_us, P pending)
{
    auto &f = g_tl_fill;
    while (f.n && budget_us > 0) {
        if (f.at >= f.wait[0].z) { // reached its end: shown
            memmove(f.wait, f.wait + 1, (f.n - 1) * sizeof f.wait[0]);
            f.n--;
            continue;
        }
        if (f.wait[0].a > f.at + TL_FILL_GAP_US) { // a stretch before the next: crossed at once unless one is pending
            if (pending(f.at, f.wait[0].a)) return;
            f.at = f.wait[0].a;
            continue;
        }
        i64 step = ImMin(budget_us, f.wait[0].z - f.at);
        f.at += step, budget_us -= step;
    }
    if (!f.n) f.at = 0;
}

// The part of [a, z) the fill hasn't reached, as spans by time (at most `cap`). Wakes the next frame while any waits.
static i32 tl_col_hidden(i64 a, i64 z, i64 *ha, i64 *hz, i32 cap)
{
    auto &f = g_tl_fill;
    i32 m = 0;
    for (i32 i = 0; i < f.n; i++) {
        i64 from = ImMax(f.wait[i].a, f.at), to = f.wait[i].z;
        if (to <= from || to <= a || from >= z) continue;
        if (m && from - hz[m - 1] <= TL_FILL_GAP_US) hz[m - 1] = ImMax(hz[m - 1], to);
        else if (m < cap) ha[m] = from, hz[m] = to, m++;
    }
    if (f.n) ui_wake();
    return m;
}

// When the colour of the segment starting at `start_us` came in, 0 if not lately
static u64 tl_col_came(i64 start_us)
{
    for (auto &e : g_tl_col_came)
        if (e.start_us == start_us) return e.tick;
    return 0;
}
static i32       g_tl_col_asked_n;
static i32       g_tl_col_pick[EXPORT_COLOURS_MAX]; // the asked segments' indexes in tl.idx
static bool      g_tl_col_taken[EXPORT_COLOURS_MAX]; // answers taken so far
static u64       g_tl_col_asked_ms;          // when the batch was asked for
static u64       g_tl_col_wait_until;        // after a worker that failed

// A segment's colours into its run's colours file `bin` by its number, unless it couldn't be read now (0): that one is
// asked for again when Rekodr next starts. tl_col_write: the strip's answer `i`.
static void tl_col_put(const Path &bin, i32 num, u32 c, u32 avg)
{
    if (!c) return;
    u32 both[2] = {c, avg};
    auto open = [&] {
        return CreateFileW(bin.s, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_ALWAYS,
                           0, 0);
    };
    HANDLE h = open();
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PATH_NOT_FOUND) { // the cache was cleared or moved
        Path dir = bin;
        if (wchar_t *slash = wcsrchr(dir.s, L'\\')) *slash = 0;
        SHCreateDirectoryExW(0, dir.s, 0);
        h = open();
    }
    if (h != INVALID_HANDLE_VALUE) {
        DWORD wrote;
        if (GetLastError() != ERROR_ALREADY_EXISTS) WriteFile(h, &TL_COL_FILE, 4, &wrote, 0); // made here
        LARGE_INTEGER at;
        at.QuadPart = 4 + (i64)num * 8;
        if (num >= 0 && SetFilePointerEx(h, at, 0, FILE_BEGIN)) WriteFile(h, both, 8, &wrote, 0);
        CloseHandle(h);
    }
}
static void tl_col_write(i32 i, u32 c, u32 avg)
{
    AcquireSRWLockShared(&g_tl.lock);
    Path bin = g_tl_colw.bins[i];
    i32 num = g_tl_colw.num[i];
    ReleaseSRWLockShared(&g_tl.lock);
    tl_col_put(bin, num, c, avg);
}

// Each answer as the worker gives it: written to its run's file (tl_col_write), then handed to main
static void tl_col_answer(i32 i, u32 c, u32 avg, void *)
{
    tl_col_write(i, c, avg);
    AcquireSRWLockExclusive(&g_tl.lock);
    g_tl_colw.out[i][0] = c ? c : TL_COL_NONE; // either way not asked for again while Rekodr runs
    g_tl_colw.out[i][1] = avg;
    g_tl_colw.have[i] = true;
    ReleaseSRWLockExclusive(&g_tl.lock);
    ui_wake();
}

// A batch is read by two idle workers side by side, each every other segment, so the colours still come in close to
// time order. Each worker's answers go to tl_col_answer by the batch's index.
struct TlColHalf {
    Path files[EXPORT_COLOURS_MAX];
    i32  index[EXPORT_COLOURS_MAX];
    i32  n;
    u32  out[EXPORT_COLOURS_MAX][2];
    bool ok;
};
static void tl_col_half_answer(i32 i, u32 c, u32 avg, void *ctx)
{
    tl_col_answer(((TlColHalf *)ctx)->index[i], c, avg, 0);
}
static DWORD WINAPI tl_col_half_thread(void *arg)
{
    TlColHalf *h = (TlColHalf *)arg;
    h->ok = !h->n || export_colours(h->files, h->n, h->out, tl_col_half_answer, h);
    return 0;
}

static DWORD WINAPI tl_col_thread(void *)
{
    static Path files[EXPORT_COLOURS_MAX], bins[EXPORT_COLOURS_MAX];
    i32 num[EXPORT_COLOURS_MAX];
    for (;;) {
        AcquireSRWLockExclusive(&g_tl.lock);
        while (!g_tl_colw.want) SleepConditionVariableSRW(&g_tl_colw.wake, &g_tl.lock, INFINITE, 0);
        g_tl_colw.want = false;
        i32 n = g_tl_colw.n;
        memcpy(files, g_tl_colw.files, sizeof(Path) * n);
        memcpy(bins, g_tl_colw.bins, sizeof(Path) * n);
        memcpy(num, g_tl_colw.num, sizeof(i32) * n);
        ReleaseSRWLockExclusive(&g_tl.lock);

        static TlColHalf half[2];
        half[0].n = half[1].n = 0;
        for (i32 i = 0; i < n; i++) {
            TlColHalf &h = half[i & 1];
            h.files[h.n] = files[i], h.index[h.n++] = i;
        }
        HANDLE second = thread_start(tl_col_half_thread, &half[1]);
        tl_col_half_thread(&half[0]);
        if (second) WaitForSingleObject(second, INFINITE), CloseHandle(second);
        else half[1].ok = false;
        bool ok = half[0].ok && half[1].ok;
        AcquireSRWLockExclusive(&g_tl.lock);
        g_tl_colw.ok = ok;
        g_tl_colw.done = true;
        ReleaseSRWLockExclusive(&g_tl.lock);
    }
}

// A run's colours file: Timeline colours\<run>.bin. Any thread.
static Path tl_col_bin(const wchar_t *run)
{
    wchar_t name[80];
    swprintf(name, COUNT(name), L"%s.bin", run);
    return path_join(cache_path(CACHE_COLOURS), name);
}

// A run's colours file `bin` (emptied when another pick made it), by segment number: put in r->c and r->n
static void tl_col_read(const Path &bin, TlColRun *r)
{
    r->c = 0, r->n = 0;
    HANDLE h = CreateFileW(bin.s, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING, 0, 0);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size = {};
    u32 stamp = 0;
    DWORD got = 0;
    GetFileSizeEx(h, &size);
    bool ours = ReadFile(h, &stamp, 4, &got, 0) && got == 4 && stamp == TL_COL_FILE;
    if (ours && size.QuadPart >= 12 && size.QuadPart < (64 << 20)) {
        r->n = (i32)((size.QuadPart - 4) / 8);
        r->c = (u32(*)[2])calloc(r->n, 8);
        if (!r->c || !ReadFile(h, r->c, (DWORD)r->n * 8, &got, 0)) r->n = 0;
        for (i32 i = 0; i < r->n; i++)
            if (r->c[i][0] != TL_COL_NONE && (r->c[i][0] >> 24) != 0xff) r->c[i][0] = r->c[i][1] = 0;
    }
    if (!ours) { // another pick's: emptied, so the run is read again
        LARGE_INTEGER zero = {};
        DWORD wrote;
        if (SetFilePointerEx(h, zero, 0, FILE_BEGIN) && SetEndOfFile(h)) WriteFile(h, &TL_COL_FILE, 4, &wrote, 0);
    }
    CloseHandle(h);
}

// The run whose colours file is `bin`, read the first time
static i32 tl_col_run(const Path &bin)
{
    for (i32 i = 0; i < g_tl_col_run_n; i++)
        if (!_wcsicmp(g_tl_col_runs[i].bin.s, bin.s)) return i;
    TlColRun *grown = (TlColRun *)realloc(g_tl_col_runs, sizeof *grown * (g_tl_col_run_n + 1));
    if (!grown) return -1;
    g_tl_col_runs = grown;
    TlColRun &r = g_tl_col_runs[g_tl_col_run_n];
    r = {};
    r.bin = bin;
    tl_col_read(bin, &r);
    return g_tl_col_run_n++;
}

// ---------------------------------------------------------------------------------------------------------------
// The background fill: while the strip isn't on screen, a thread of its own reads the colours of the buffer's
// finished segments that have none yet, so the strip is ready when the Timeline opens. No pass starts while a game is
// being played; its footage gets its colours afterwards. Every TL_COL_BG_MS it looks
// through the video runs' list.csv and colours files (a run found complete is passed over until its list.csv grows)
// and reads up to TL_COL_BG_MAX of them, the newest first, in one idle export worker (as the strip's), each into
// its run's colours file as it comes. While some are left it goes on after TL_COL_BG_MORE_MS, or after four times as
// long as the batch took if that's longer, so a long buffer never takes more than a fifth of a core. The strip's own reading
// waits while it works, and the strip reads the runs' colours files again after it wrote to them.
static const u64 TL_COL_BG_MS = 20000, TL_COL_BG_MORE_MS = 2000, TL_COL_BG_FIRST_MS = 10000;
enum { TL_COL_BG_MAX = 16, TL_COL_BG_RUNS = 256 };

struct TlColBg { // shared with its thread, under g_tl.lock
    CONDITION_VARIABLE wake;
    HANDLE             thread;  // started on first use; main thread only
    bool               want, busy;
    bool               more;    // its last pass left some
    bool               started; // a pass whose end the tick hasn't seen; main thread only
    u64                next_ms; // when the next pass is due, 0 = not set yet; main thread only
    Path               buffer;  // the buffer it looks through
    u64                took_ms; // how long its last pass's worker took
    volatile LONG      wrote;   // colours it has written, counted up: the strip reads its runs again when it changes
};
static TlColBg g_tl_colbg;
static LONG    g_tl_col_bg_seen; // main thread: g_tl_colbg.wrote when the strip last read its runs

static DWORD WINAPI tl_col_bg_thread(void *)
{
    static struct { wchar_t name[64]; i64 list; } done[TL_COL_BG_RUNS]; // runs found complete: their list.csv's size
    static i32 done_n, done_at;
    static wchar_t runs[TL_COL_BG_RUNS][64];
    static ListLine *lines;
    static i32 cap;
    static Path files[TL_COL_BG_MAX], bins[TL_COL_BG_MAX];
    static i32 nums[TL_COL_BG_MAX];
    static u32 out[TL_COL_BG_MAX][2];
    static u64 keys[TL_COL_BG_MAX], fails[TL_COL_BG_RUNS]; // segments that couldn't be read: not asked again
    static i32 fails_n;
    for (;;) {
        AcquireSRWLockExclusive(&g_tl.lock);
        while (!g_tl_colbg.want) SleepConditionVariableSRW(&g_tl_colbg.wake, &g_tl.lock, INFINITE, 0);
        g_tl_colbg.want = false;
        g_tl_colbg.busy = true;
        Path video = path_join(g_tl_colbg.buffer, L"video");
        ReleaseSRWLockExclusive(&g_tl.lock);

        // The runs, the newest first (they're named by their start)
        i32 nr = 0;
        WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileExW(path_join(video, L"*").s, FindExInfoBasic, &fd, FindExSearchNameMatch, 0, 0);
        if (fh != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.' ||
                    wcslen(fd.cFileName) >= COUNT(runs[0]))
                    continue;
                if (nr == TL_COL_BG_RUNS && wcscmp(fd.cFileName, runs[nr - 1]) <= 0) continue; // older than those kept
                i32 k = nr < TL_COL_BG_RUNS ? nr++ : nr - 1;
                for (; k > 0 && wcscmp(fd.cFileName, runs[k - 1]) > 0; k--) wcscpy(runs[k], runs[k - 1]);
                wcscpy(runs[k], fd.cFileName);
            } while (FindNextFileW(fh, &fd));
            FindClose(fh);
        }
        i32 n = 0;
        bool more = false;
        for (i32 r = 0; r < nr && !more; r++) {
            Path dir = path_join(video, runs[r]);
            WIN32_FILE_ATTRIBUTE_DATA fa;
            i64 list = GetFileAttributesExW(path_join(dir, L"list.csv").s, GetFileExInfoStandard, &fa) ?
                           ((i64)fa.nFileSizeHigh << 32 | fa.nFileSizeLow) : -1;
            if (list <= 0) continue;
            bool known = false;
            for (i32 d = 0; d < done_n && !known; d++) known = !wcscmp(done[d].name, runs[r]) && done[d].list == list;
            if (known) continue;
            TlColRun have = {};
            Path bin = tl_col_bin(runs[r]);
            tl_col_read(bin, &have);
            i32 nl = list_read(dir, lines, cap), left = 0;
            u64 run_key = fnv64(runs[r], wcslen(runs[r]) * sizeof(wchar_t));
            for (i32 i = nl - 1; i >= 0; i--) { // the newest first
                i32 num = (i32)lines[i].num;
                if (num < have.n && have.c[num][0]) continue;
                bool failed = false;
                for (i32 f = 0; f < ImMin(fails_n, (i32)TL_COL_BG_RUNS) && !failed; f++)
                    failed = fails[f] == (run_key ^ (u64)num);
                if (failed) continue;
                if (n == TL_COL_BG_MAX) {
                    more = true;
                    break;
                }
                wchar_t name[32];
                utf8_to_wide(lines[i].name, name, COUNT(name));
                files[n] = path_join(dir, name), bins[n] = bin;
                keys[n] = run_key ^ (u64)num, nums[n++] = num, left++;
            }
            free(have.c);
            if (!left && !more) { // complete: passed over until its list grows
                i32 d = 0;
                while (d < done_n && wcscmp(done[d].name, runs[r])) d++;
                if (d == done_n) d = done_n < TL_COL_BG_RUNS ? done_n++ : done_at++ % TL_COL_BG_RUNS;
                wcscpy(done[d].name, runs[r]);
                done[d].list = list;
            }
        }
        u64 t0 = GetTickCount64();
        i32 read = 0;
        f64 cpu_ms = 0;
        if (n) {
            bool ok = export_colours(files, n, out, 0, 0, &cpu_ms); // else asked again next time
            for (i32 i = 0; i < n; i++) {
                tl_col_put(bins[i], nums[i], out[i][0], out[i][1]);
                read += out[i][0] != 0;
                if (ok && !out[i][0]) fails[fails_n++ % TL_COL_BG_RUNS] = keys[i];
            }
            if (read) InterlockedAdd(&g_tl_colbg.wrote, read);
        }
        u64 took = GetTickCount64() - t0;
        if (n)
            DEV_LOG("timeline: %d of %d colours read in the background in %llu ms, %.0f ms of CPU", read, n, took,
                    cpu_ms);
        AcquireSRWLockExclusive(&g_tl.lock);
        g_tl_colbg.busy = false;
        g_tl_colbg.more = more && read;
        g_tl_colbg.took_ms = took;
        ReleaseSRWLockExclusive(&g_tl.lock);
    }
}

// Main thread, every tick: starts the background fill's next pass when it's due, the strip isn't on screen, no game
// is being played, and neither it nor the strip's reading is under way
static void tl_col_bg_tick(bool strip_shown)
{
    u64 now = GetTickCount64();
    if (!g_tl_colbg.next_ms) g_tl_colbg.next_ms = now + TL_COL_BG_FIRST_MS;
    AcquireSRWLockExclusive(&g_tl.lock);
    bool working = g_tl_colbg.want || g_tl_colbg.busy;
    if (g_tl_colbg.started && !working) { // a pass ended: the next after a while
        g_tl_colbg.started = false;
        g_tl_colbg.next_ms =
            now + (g_tl_colbg.more ? ImMax(TL_COL_BG_MORE_MS, 4 * g_tl_colbg.took_ms) : TL_COL_BG_MS);
    }
    bool go = !working && !strip_shown && !g_app.audio.game.s[0] && g_app.config.timeline_colours &&
              now >= g_tl_colbg.next_ms &&
              !(g_tl_col_asked_n && !g_tl_colw.done) && g_app.config.buffer_dir.s[0];
    if (go) {
        g_tl_colbg.buffer = g_app.config.buffer_dir;
        g_tl_colbg.want = true;
        g_tl_colbg.started = true;
        WakeConditionVariable(&g_tl_colbg.wake);
    }
    ReleaseSRWLockExclusive(&g_tl.lock);
    if (go && !g_tl_colbg.thread) g_tl_colbg.thread = thread_start(tl_col_bg_thread, 0);
}

// Main thread: whether the background fill is reading now
static bool tl_col_bg_working()
{
    AcquireSRWLockShared(&g_tl.lock);
    bool working = g_tl_colbg.want || g_tl_colbg.busy;
    ReleaseSRWLockShared(&g_tl.lock);
    return working;
}

static void tl_col_set(TlColRun &r, i32 num, u32 c, u32 avg)
{
    if (num < 0) return;
    if (num >= r.n) {
        i32 n = num + 1024;
        u32(*grown)[2] = (u32(*)[2])realloc(r.c, 8 * (size_t)n);
        if (!grown) return;
        memset(grown + r.n, 0, 8 * (size_t)(n - r.n));
        r.c = grown;
        r.n = n;
    }
    r.c[num][0] = c, r.c[num][1] = avg;
}

// Deletes the colours files of runs no longer in the buffer `b`, when its runs have changed
static void tl_col_sweep(const BufferIdx &b)
{
    static i32 swept_runs = -1;
    if (!b.run_count || b.run_count == swept_runs) return;
    swept_runs = b.run_count;
    Path dir = cache_path(CACHE_COLOURS);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(dir, L"*.bin").s, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    i32 gone = 0;
    do {
        char name[MAX_PATH * 3];
        wide_to_utf8(fd.cFileName, name, sizeof name);
        name[strlen(name) - 4] = 0; // the run, without ".bin"
        bool live = false;
        for (i32 k = 0; k < b.run_count && !live; k++) live = !strcmp(b.runs[k].name, name);
        if (!live && DeleteFileW(path_join(dir, fd.cFileName).s)) gone++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (gone) DEV_LOG("timeline: %d runs' colours went with their footage", gone);
}

// Fills g_tl_seg_col and g_tl_seg_avg for `b`
static void tl_colours_take(const BufferIdx &b)
{
    tl_col_sweep(b);
    LONG wrote = g_tl_colbg.wrote;
    if (wrote != g_tl_col_bg_seen && !g_tl_col_asked_n) { // the background fill wrote to the runs: read again
        for (i32 i = 0; i < g_tl_col_run_n; i++) free(g_tl_col_runs[i].c);
        g_tl_col_run_n = 0;
        g_tl_col_bg_seen = wrote;
    }
    free(g_tl_seg_col);
    free(g_tl_seg_avg);
    free(g_tl_seg_num);
    g_tl_seg_col = (u32 *)calloc(b.seg_count ? b.seg_count : 1, sizeof(u32));
    g_tl_seg_avg = (u32 *)calloc(b.seg_count ? b.seg_count : 1, sizeof(u32));
    g_tl_seg_num = (i32 *)calloc(b.seg_count ? b.seg_count : 1, sizeof(i32));
    if (!g_tl_seg_col || !g_tl_seg_avg || !g_tl_seg_num) {
        free(g_tl_seg_col), free(g_tl_seg_avg), free(g_tl_seg_num);
        g_tl_seg_col = g_tl_seg_avg = 0, g_tl_seg_num = 0;
        return;
    }
    for (i32 k = 0; k < b.run_count; k++) {
        const VideoRun &run = b.runs[k];
        wchar_t name[64];
        utf8_to_wide(run.name, name, COUNT(name));
        i32 ri = run.seg_count ? tl_col_run(tl_col_bin(name)) : -1;
        for (i32 i = run.first_seg; i < run.first_seg + run.seg_count && i < b.seg_count; i++) {
            const char *d = b.segs[i].name;
            while (*d && (*d < '0' || *d > '9')) d++;
            i32 num = g_tl_seg_num[i] = *d ? atoi(d) : -1;
            if (ri >= 0 && num >= 0 && num < g_tl_col_runs[ri].n)
                g_tl_seg_col[i] = g_tl_col_runs[ri].c[num][0], g_tl_seg_avg[i] = g_tl_col_runs[ri].c[num][1];
        }
    }
}

// Asks the worker for colours the strip lacks, and takes back what it read. Called as the strip is drawn.
static void tl_colours_want(const TlCanvas &c)
{
    Timeline &tl = g_app.timeline;
    if (!tl.idx || !g_tl_seg_col || tl_col_bg_working()) return; // the strip waits for the background fill
    const BufferIdx &b = *tl.idx;
    if (!g_tl_col_asked_n && g_tl_colbg.wrote != g_tl_col_bg_seen) tl_colours_take(b);
    if (g_tl_col_asked_n) {
        AcquireSRWLockExclusive(&g_tl.lock);
        bool done = g_tl_colw.done, ok = g_tl_colw.ok;
        bool have[EXPORT_COLOURS_MAX];
        u32 out[EXPORT_COLOURS_MAX][2];
        memcpy(have, g_tl_colw.have, sizeof(bool) * g_tl_col_asked_n);
        memcpy(out, g_tl_colw.out, sizeof(out[0]) * g_tl_col_asked_n);
        if (done) g_tl_colw.done = false;
        ReleaseSRWLockExclusive(&g_tl.lock);
        u64 tick = GetTickCount64();
        // The live colours stand in for the newest segments: theirs fade over them (tl_draw_colours)
        i64 live_from = g_tl_lc_n ? g_tl_lc[(g_tl_lc_at + TL_LIVE_COLS - g_tl_lc_n) % TL_LIVE_COLS].t : INT64_MAX;
        for (i32 i = 0; i < g_tl_col_asked_n; i++) { // each as it comes
            if (!have[i] || g_tl_col_taken[i]) continue;
            g_tl_col_taken[i] = true;
            tl_col_set(g_tl_col_runs[g_tl_col_asked[i]], g_tl_colw.num[i], out[i][0], out[i][1]);
            i32 k = g_tl_col_pick[i];
            if (k < b.seg_count && b.segs[k].start_us == g_tl_col_asked_us[i])
                g_tl_seg_col[k] = out[i][0], g_tl_seg_avg[k] = out[i][1];
            g_tl_col_came[g_tl_col_came_at] = {g_tl_col_asked_us[i], tick};
            g_tl_col_came_at = (g_tl_col_came_at + 1) % COUNT(g_tl_col_came);
            i64 a = g_tl_col_asked_us[i], z = g_tl_col_asked_end[i];
            bool seen = z > c.start && a < c.start + c.span && z <= live_from;
            if (seen && (out[i][0] >> 24) == 0xff) tl_fill_add(a, z); // else shown at once: not seen coming in
        }
        if (!done) return;
        u64 took = GetTickCount64() - g_tl_col_asked_ms;
        DEV_LOG("timeline: %d colours in %llu ms (%.1f a second)", g_tl_col_asked_n, took,
                took ? g_tl_col_asked_n * 1000.0 / took : 0.0);
        g_tl_col_asked_n = 0;
        if (!ok) g_tl_col_wait_until = GetTickCount64() + 10000;
        tl_colours_take(b);
    }
    if (GetTickCount64() < g_tl_col_wait_until) return;
    i32 pick[EXPORT_COLOURS_MAX], n = 0;
    i32 first = tl_seg_after(b, c.start), last = tl_seg_after(b, c.start + c.span);
    if (last >= b.seg_count || b.segs[last].start_us >= c.start + c.span) last--;
    for (i32 i = ImMax(first, 0); i <= last && i < b.seg_count && n < EXPORT_COLOURS_MAX; i++)
        if (!g_tl_seg_col[i]) pick[n++] = i;
    for (i32 i = b.seg_count - 1; i >= 0 && n < EXPORT_COLOURS_MAX; i--)
        if (!g_tl_seg_col[i] && (i < first || i > last)) pick[n++] = i;
    if (!n) return;
    AcquireSRWLockExclusive(&g_tl.lock);
    for (i32 k = 0; k < n; k++) {
        const VideoSeg &seg = b.segs[pick[k]];
        g_tl_colw.files[k] = tl_seg_file(b, tl.idx_dir, seg);
        g_tl_col_pick[k] = pick[k];
        wchar_t name[64];
        utf8_to_wide(b.runs[seg.run].name, name, COUNT(name));
        g_tl_colw.bins[k] = tl_col_bin(name);
        g_tl_colw.num[k] = g_tl_seg_num[pick[k]];
        g_tl_col_asked[k] = tl_col_run(g_tl_colw.bins[k]);
        g_tl_col_asked_us[k] = seg.start_us;
        g_tl_col_asked_end[k] = seg.end_us;
        g_tl_seg_col[pick[k]] = TL_COL_NONE; // asked: not again until it's back
    }
    g_tl_colw.n = g_tl_col_asked_n = n;
    memset(g_tl_colw.have, 0, sizeof g_tl_colw.have);
    memset(g_tl_col_taken, 0, sizeof g_tl_col_taken);
    g_tl_col_asked_ms = GetTickCount64();
    g_tl_colw.want = true;
    g_tl_colw.done = false;
    WakeConditionVariable(&g_tl_colw.wake);
    ReleaseSRWLockExclusive(&g_tl.lock);
    if (!g_tl_colw.thread) g_tl_colw.thread = thread_start(tl_col_thread, 0);
}

static const u32 TL_COL_LANE = 0x121212;
// Footage whose colour isn't in yet: opaque and neutral, so no other row shows through
static const u32 TL_COL_EMPTY = 0x2a2a2c;

// The Video row's bar and colour strip, a scaled pixel in from the row's top and bottom: on whole pixels, so the
// bar, the colours and their outline share their top and bottom edges at any scale
static void tl_video_strip(f32 row_y, f32 row_h, f32 scale, f32 *y, f32 *h)
{
    *y = roundf(row_y + scale);
    *h = roundf(row_y + row_h - scale) - *y;
}

// The colour row is a picture of the footage: every size in it is a length of footage, so zooming only stretches it
// and scrolling only moves it, like magnifying a printed strip. Two stages, each set in g_tl_look:
// 1. the colours, blurred along the footage: at each moment the average colour of the footage blur_s either side of
//    it;
// 2. fine grain over them: brightness that varies, fixed to the footage's time, a texel grain_ms long (8.6 ms is
//    about 2 px at the closest zoom, TL_MIN_SPAN across a track about 2300 px wide).
// Zoomed out, finer than a pixel and a half, both are drawn from averages made beforehand (the colours sampled at
// twice, four times... the spacing, the noise from its coarser levels, faded from one level to the next), so nothing
// shimmers: from far away the noise evens out, as it would on paper.
static const i64 TL_COL_SAMPLE_US = 250000; // the colours' finest spacing

// The noise: TL_GRAIN_W texels across (repeating), TL_GRAIN_H rows, and its levels, each half as many texels across,
// each texel the average of two of the level before. Each texel light (white) or dark (black) with a little opacity,
// three times what's drawn at g_tl_look.grain 1.
// Made once, the same every time (a fixed seed).
enum { TL_GRAIN_W = 4096, TL_GRAIN_H = 24, TL_GRAIN_LEVELS = 12 };
static ID3D11ShaderResourceView *tl_grain(i32 level)
{
    static ID3D11Texture2D *tex[TL_GRAIN_LEVELS];
    static ID3D11ShaderResourceView *srv[TL_GRAIN_LEVELS];
    static bool tried;
    if (!tried) {
        tried = true;
        static f32 g[TL_GRAIN_H][TL_GRAIN_W];
        static u32 px[TL_GRAIN_H * TL_GRAIN_W];
        u32 seed = 0x2545f491u;
        for (i32 r = 0; r < TL_GRAIN_H; r++)
            for (i32 x = 0; x < TL_GRAIN_W; x++) {
                seed = seed * 1664525u + 1013904223u;
                g[r][x] = (f32)(seed >> 8) / (f32)(1 << 24) - 0.5f; // -0.5 .. 0.5
            }
        for (i32 l = 0, w = TL_GRAIN_W; l < TL_GRAIN_LEVELS; l++, w /= 2) {
            if (l)
                for (i32 r = 0; r < TL_GRAIN_H; r++)
                    for (i32 x = 0; x < w; x++) g[r][x] = (g[r][2 * x] + g[r][2 * x + 1]) / 2;
            for (i32 r = 0; r < TL_GRAIN_H; r++)
                for (i32 x = 0; x < w; x++) {
                    u32 a = (u32)ImMin(fabsf(g[r][x]) * 0.96f * 255, 192.0f);
                    px[r * w + x] = (a << 24) | (g[r][x] > 0 ? 0xffffffu : 0);
                }
            if (gpu_texture_bgra(w, TL_GRAIN_H, &tex[l], &srv[l]))
                g_gpu.context->UpdateSubresource(tex[l], 0, 0, px, w * 4, 0);
        }
    }
    return srv[level];
}

// The noise over [a, z) of the strip, y to y + h: a tile per TL_GRAIN_W texels of footage, from a multiple of it (the
// sampler doesn't wrap), at the finest level whose texels are a pixel and a half or more wide, faded into the next,
// and as strong as g_tl_look.grain.
static void tl_draw_grain(const TlCanvas &c, i64 a, i64 z, f32 y, f32 h, ImU32 tint)
{
    const TlLook &look = g_tl_look;
    i64 texel_us = ImMax((i64)(look.grain_ms * 1000), (i64)100);
    f64 texel_px = (f64)texel_us * c.px_per_us;
    f64 lf = texel_px >= 1.5 ? 0 : log2(1.5 / texel_px);
    i32 l0 = (i32)lf;
    f32 f = (f32)(lf - l0);
    // Zoomed out past grain_fade levels it's even: it fades out
    f32 fade = (f32)ImClamp(ImMin((f64)look.grain_fade, (f64)TL_GRAIN_LEVELS) - lf, 0.0, 1.0);
    fade *= ImClamp(look.grain / 3, 0.f, 1.f); // the texture is three times grain 1
    if (fade <= 0) return;
    i64 period = texel_us * TL_GRAIN_W, va = ImMax(a, c.start), vz = ImMin(z, c.start + c.span);
    for (i32 k = 0; k < 2; k++) {
        i32 l = l0 + k;
        f32 share = k ? f : 1 - f;
        if (l >= TL_GRAIN_LEVELS || share <= 0.001f) continue;
        ID3D11ShaderResourceView *grain = tl_grain(l);
        if (!grain) continue;
        ImU32 tk = (tint & 0x00ffffff) | ((ImU32)((tint >> 24) * share * fade) << 24);
        for (i64 t = va - ((va % period) + period) % period; t < vz; t += period)
            c.dl->AddImage((ImTextureID)grain, ImVec2(tl_x(c, t), y), ImVec2(tl_x(c, t + period), y + h), ImVec2(0, 0),
                           ImVec2(1, 1), tk);
    }
}

// Calls `draw` under clip rects that cover [xa, xz] x [y, y + h] but for a square of r at each rounded corner (the
// left end's with round_l, the right's with round_r), so what it draws keeps inside the footage bar's rounded ends
// (tl_span) and the colour strip's border; the bar shows in those corners. Each rect is clipped to the one current.
template <class F>
static void tl_clip_rounded(ImDrawList *dl, f32 xa, f32 xz, f32 y, f32 h, f32 r, bool round_l, bool round_r, F draw)
{
    auto clip = [&](f32 x0, f32 y0, f32 x1, f32 y1) {
        if (x1 <= x0 || y1 <= y0) return;
        dl->PushClipRect(ImVec2(x0, y0), ImVec2(x1, y1), true);
        draw();
        dl->PopClipRect();
    };
    f32 l = round_l ? ImMin(r, (xz - xa) / 2) : 0, rr = round_r ? ImMin(r, (xz - xa) / 2) : 0;
    clip(xa + l, y, xz - rr, y + h);
    clip(xa, y + r, xa + l, y + h - r);
    clip(xz - rr, y + r, xz, y + h - r);
}
static const f32 TL_BAR_ROUND = 2; // the footage bar's and the colour border's rounding (tl_span, tl_draw_colours)

// The live picture's colours (g_tl_lc) over [a, z), each weighted by how much of it it covers times `wt`, added to
// the sums: each sample stands for the time up to the next, the last for TL_LIVE_COL_HOLD_US at most, so footage
// left unread after Live was off doesn't take a stale colour.
static const i64 TL_LIVE_COL_HOLD_US = 2 * TL_SEC;
static void tl_live_col_add(i64 a, i64 z, f64 wt, f64 prom[3], f64 avg[3], f64 *w)
{
    for (i32 k = 0; k < g_tl_lc_n; k++) {
        const TlLiveCol &v = g_tl_lc[(g_tl_lc_at + TL_LIVE_COLS - g_tl_lc_n + k) % TL_LIVE_COLS];
        i64 va = v.t, vz = k + 1 < g_tl_lc_n ? g_tl_lc[(g_tl_lc_at + TL_LIVE_COLS - g_tl_lc_n + k + 1) % TL_LIVE_COLS].t
                                             : v.t + TL_LIVE_COL_HOLD_US;
        if (vz <= a) continue;
        if (va >= z) break;
        f64 o = (f64)(ImMin(z, vz) - ImMax(a, va)) * wt;
        if (o <= 0) continue;
        for (i32 c = 0; c < 3; c++) prom[c] += o * v.rgb[c], avg[c] += o * v.avg[c];
        *w += o;
    }
}

// The strip over the video row's footage, y to y + h: the colours blurred along the footage (stage 1) at fixed
// moments, joined by gradients. While recording, the newest footage whose colour isn't read yet takes the live
// picture's colours (tl_live_col_add) in the same blur, up to now, and a segment's colour that comes in fades over
// them in TL_COL_FADE_MS. Footage with no colour yet leaves the bar showing, as does a colour still hidden by its
// wipe (tl_col_hidden). Over the colours the noise (tl_draw_grain); over all of it each run's faint outline, with the
// colours kept inside its rounded corners.
static void tl_draw_colours(const TlCanvas &c, f32 y, f32 h, i64 now)
{
    if (!g_tl_seg_col) return;
    const BufferIdx &b = *g_app.timeline.idx;
    i64 live_from = 0;
    bool live = tl_live_footage(b, now, &live_from);
    i64 lc_from = g_tl_lc_n ? g_tl_lc[(g_tl_lc_at + TL_LIVE_COLS - g_tl_lc_n) % TL_LIVE_COLS].t : INT64_MAX;
    u64 tick = GetTickCount64();
    { // The fill moves on, at most TL_FILL_PX_S on screen a second, and waits at a segment still being read
        u64 dt = g_tl_fill.tick ? ImMin(tick - g_tl_fill.tick, (u64)100) : 0;
        g_tl_fill.tick = tick;
        auto pending = [&](i64 a, i64 z) {
            for (i32 k = ImMax(tl_seg_after(b, a), 0); k < b.seg_count && b.segs[k].start_us < z; k++) {
                if (!g_tl_seg_col[k]) return true; // not asked yet
                for (i32 i = 0; i < g_tl_col_asked_n; i++)
                    if (!g_tl_col_taken[i] && g_tl_col_asked_us[i] == b.segs[k].start_us) return true; // being read
            }
            return false;
        };
        tl_fill_step((i64)(dt / 1000.0 * TL_FILL_PX_S / c.px_per_us), pending);
    }
    // Stage 1 at fixed moments of the footage: every TL_COL_SAMPLE_US, doubled while closer than 2 px. Each the average
    // colour of the coloured footage within blur_s of it, and half the spacing more (what it stands for).
    enum { SAMPLES = 4096 };
    static ImU32 col[SAMPLES];
    static bool has[SAMPLES];
    i64 sp = TL_COL_SAMPLE_US;
    while ((f64)sp * c.px_per_us < 2) sp *= 2;
    i64 t0 = (c.start / sp - 1) * sp, end = c.start + c.span + sp;
    i32 ns = (i32)((end - t0) / sp) + 1;
    if (ns > SAMPLES) ns = SAMPLES;
    const TlLook &look = g_tl_look;
    const Config &cfg = g_app.config;
    MediaColLook col_look =
        tl_col_look(look.col, cfg.timeline_col_bright, cfg.timeline_col_vivid, cfg.timeline_col_dark);
    i64 reach = (i64)(look.blur_s * ImClamp(cfg.timeline_col_blend, 0.f, 3.f) * TL_SEC) + sp / 2; // Blend
    i32 seg0 = tl_seg_after(b, t0 - reach);
    for (i32 k = 0; k < ns; k++) {
        i64 t = t0 + k * sp, wa = t - reach, wz = t + reach;
        f64 pr[3] = {}, av[3] = {}, w = 0; // red, green and blue
        while (seg0 >= 0 && seg0 < b.seg_count && b.segs[seg0].end_us <= wa) seg0++;
        for (i32 i = seg0; i >= 0 && i < b.seg_count && b.segs[i].start_us < wz; i++) {
            u32 cv = g_tl_seg_col[i];
            i64 sa = ImMax(wa, b.segs[i].start_us), sz = ImMin(wz, b.segs[i].end_us);
            if (sz <= sa) continue;
            f64 own = (cv >> 24) == 0xff ? 1 : 0; // its own colour's share, the live colours' the rest
            if (own > 0 && b.segs[i].end_us > lc_from) {
                u64 came = tl_col_came(b.segs[i].start_us);
                if (came && tick - came < TL_COL_FADE_MS) own = (f64)(tick - came) / TL_COL_FADE_MS, ui_wake();
            }
            if (own > 0) {
                f64 o = (f64)(sz - sa) * own;
                u32 ca = g_tl_seg_avg[i];
                for (i32 ch = 0; ch < 3; ch++)
                    pr[ch] += o * ((cv >> (16 - 8 * ch)) & 0xff), av[ch] += o * ((ca >> (16 - 8 * ch)) & 0xff);
                w += o;
            }
            if (own < 1 && b.segs[i].end_us > lc_from) tl_live_col_add(sa, sz, 1 - own, pr, av, &w);
        }
        if (live && wz > live_from) tl_live_col_add(ImMax(wa, live_from), ImMin(wz, now), 1, pr, av, &w);
        has[k] = w > 0;
        if (has[k]) {
            f32 p3[3], a3[3], o3[3];
            for (i32 ch = 0; ch < 3; ch++) p3[ch] = (f32)(pr[ch] / w), a3[ch] = (f32)(av[ch] / w);
            media_col_look(p3, a3, col_look, o3);
            col[k] = IM_COL32((i32)(o3[0] + 0.5f), (i32)(o3[1] + 0.5f), (i32)(o3[2] + 0.5f), 255);
        }
    }
    ImDrawList *dl = c.dl;
    // Clipped to the footage, so a gap stays empty; runs closer than a pixel are drawn as one
    i64 view_end = c.start + c.span;
    i32 i = tl_span_after(g_tl_foot, g_tl_foot_count, c.start);
    bool live_drawn = !live || live_from >= view_end;
    while ((i < g_tl_foot_count && g_tl_foot[i].a < view_end) || !live_drawn) {
        i64 a, z;
        if (i < g_tl_foot_count && g_tl_foot[i].a < view_end) a = g_tl_foot[i].a, z = g_tl_foot[i++].z;
        else a = live_from, z = now, live_drawn = true; // the footage still being recorded
        for (; i < g_tl_foot_count && g_tl_foot[i].a < view_end && tl_x(c, g_tl_foot[i].a) - tl_x(c, z) < 1; i++)
            z = g_tl_foot[i].z;
        if (!live_drawn && tl_x(c, live_from) - tl_x(c, z) < 1) z = now, live_drawn = true;
        f32 xa = ImMax(tl_x(c, a), c.x0), xz = ImMin(tl_x(c, z), c.x1);
        if (xz - xa < 0.5f) continue;
        i64 ka = (a - t0) / sp - 1, kz = (z - t0) / sp + 1;
        if (ka < 0) ka = 0;
        if (kz >= ns) kz = ns - 1;
        auto content = [&] {
            // From sample to sample a gradient; a sample with no colour on one side leaves half a spacing of its own
            for (i64 k = ka; k <= kz; k++) {
                if (!has[k]) continue;
                g_uit_seen.colour_steps++;
                f32 xk = tl_x(c, t0 + k * sp), half = (f32)(sp / 2 * c.px_per_us);
                if (k == 0 || !has[k - 1]) dl->AddRectFilled(ImVec2(xk - half, y), ImVec2(xk, y + h), col[k]);
                if (k + 1 < ns && has[k + 1])
                    dl->AddRectFilledMultiColor(ImVec2(xk, y), ImVec2(tl_x(c, t0 + (k + 1) * sp), y + h), col[k],
                                                col[k + 1], col[k + 1], col[k]);
                else dl->AddRectFilled(ImVec2(xk, y), ImVec2(xk + half, y + h), col[k]);
            }
            tl_draw_grain(c, a, z, y, h, IM_COL32_WHITE);
        };
        // The colours the fill hasn't reached are left out: the rest is drawn a stretch at a time, each edge on a
        // whole pixel shared with the next stretch, so no seam shows where they meet
        static i64 ha[COUNT(g_tl_fill.wait)], hz[COUNT(g_tl_fill.wait)];
        i32 hn = tl_col_hidden(a, z, ha, hz, COUNT(ha));
        tl_clip_rounded(dl, floorf(xa), ceilf(xz), y, h, TL_BAR_ROUND, true, true, [&] {
            i64 from = a;
            for (i32 k = 0; k <= hn; k++) {
                i64 to = k < hn ? ha[k] : z;
                if (to > from) {
                    uit_lane("Video colours", from, to);
                    f32 cx0 = from == a ? floorf(tl_x(c, from)) : roundf(tl_x(c, from));
                    f32 cx1 = to == z ? ceilf(tl_x(c, to)) : roundf(tl_x(c, to));
                    dl->PushClipRect(ImVec2(cx0, y), ImVec2(cx1, y + h), true);
                    content();
                    dl->PopClipRect();
                }
                if (k < hn) from = ImMax(from, hz[k]);
            }
        });
        // A faint white outline, as the app's other neutral edges
        f32 bw = floorf(ImMax(1.0f, kit_px(1)));
        dl->AddRect(ImVec2(floorf(xa) + bw / 2, y + bw / 2), ImVec2(ceilf(xz) - bw / 2, y + h - bw / 2),
                    col32(COL_WHITE, look.border), TL_BAR_ROUND, 0, bw);
    }
}

// Where a block's label goes, inside the block from xa to xb: the icon (when there is one and it fits) and the room
// left for the name. A block too narrow for its icon shows nothing at all.
struct TlLabelFit {
    bool icon;
    f32  icon_x, text_x, text_w; // text_w <= 0: no name
};

static TlLabelFit tl_label_fit(f32 xa, f32 xb, f32 isz, f32 s, bool has_icon)
{
    TlLabelFit f = {};
    f32 pad = 6 * s;
    f.icon_x = f.text_x = xa + pad;
    if (has_icon) {
        if (xb - xa < isz + 2 * pad) return f;
        f.icon = true;
        f.text_x += isz + 5 * s;
    }
    f.text_w = xb - pad - f.text_x;
    return f;
}

// ---------------------------------------------------------------------------------------------------------------
// Drawing helpers.

#define TL_ICON_DOWN "\xEE\x9C\x8D" // E70D chevron down


// Something saved from the buffer, as the Saved row draws it
struct TlSaved {
    i64  a, z;
    bool session;
    char name[96];
    char path[512]; // UTF-8
};

// The saves that reach into [from, to]: sessions first (drawn under), then clips, each oldest first.
static i32 tl_saved_make(TlSaved *out, i32 cap, i64 from, i64 to)
{
    const Saving &sv = g_app.saving;
    i32 n = 0;
    for (i32 pass = 0; pass < 2; pass++) {
        bool sessions = pass == 0;
        for (i32 i = 0; i < sv.saved_count && n < cap; i++) {
            const SavedRange &r = sv.saved[i];
            if (r.gone || (r.kind == SAVE_SESSION) != sessions || r.to_us < from || r.from_us > to) continue;
            TlSaved &v = out[n++];
            v.a = r.from_us;
            v.z = r.to_us;
            v.session = sessions;
            str_set(v.path, r.path);
            const char *file = strrchr(r.path, '\\');
            str_set(v.name, file ? file + 1 : r.path);
            char *dot = strrchr(v.name, '.');
            if (dot) *dot = 0;
        }
    }
    return n;
}

// ---------------------------------------------------------------------------------------------------------------
// The save panel's lists: the clips (and the sessions) saved from the footage shown whose files are still there

struct TlSaveRow {
    char    path[512]; // UTF-8
    char    name[128]; // the file name without its extension
    i64     a, z;      // where it was saved from
    u64     size;
    i64     saved_us;  // the file's time
    u64     fresh_ms;  // GetTickCount64 when it first showed in the list, 0 = there from the start
    bool    listed;    // `it` is its library card
    bool    session;   // a session: it has no Share
    LibItem it;
    u32     job;       // a save still running (or waiting): its job, the row greyed with its progress; 0 = saved
};

static TlSaveRow g_tl_rows[2][256]; // [0] clips, [1] sessions
static i32 g_tl_row_count[2];
static u64 g_tl_rows_ms;            // GetTickCount64 of the last make; 0 = make them again now
static i32 g_tl_rows_saved = -1;    // sv.saved_count and lib.item_count then
static i32 g_tl_rows_items = -1;
static const BufferIdx *g_tl_rows_of;
static bool g_tl_rows_by_time;
static bool g_tl_rows_top[2];       // a new save showed: the list scrolls back to its top
static u32 g_tl_rows_jobs;          // the saves running then (tl_rows_jobs)

// The clip and session saves running or waiting, summed up so a change is seen
static u32 tl_rows_jobs()
{
    u32 sum = 0;
    for (const SaveJobView &v : g_app.saving.jobs)
        if (v.id && v.state < SAVE_DONE && (v.kind == SAVE_CLIP || v.kind == SAVE_SESSION)) sum = sum * 31 + v.id;
    return sum;
}

// Sorts `n` rows in place, keeping the order of equal ones: the newest save job first, or (`by_time`) the newest in
// the timeline first.
static void tl_rows_sort(TlSaveRow *rows, i32 n, bool by_time)
{
    static TlSaveRow t;
    for (i32 i = 1; i < n; i++) {
        t = rows[i];
        i32 j = i;
        for (; j > 0 && (by_time ? rows[j - 1].a < t.a : rows[j - 1].job < t.job); j--) rows[j] = rows[j - 1];
        rows[j] = t;
    }
}

// Makes both lists: the saves still running from this footage at the top, then saved.tsv's, newest saved first or
// newest in the timeline first. A row that wasn't there in the last make for the same footage is fresh.
static void tl_rows_make(const BufferIdx &b)
{
    const Saving &sv = g_app.saving;
    static TlSaveRow before[256];
    for (i32 k = 0; k < 2; k++) {
        bool sessions = k == 1, same = g_tl_rows_of == &b && g_tl_rows_saved >= 0;
        i32 had = g_tl_row_count[k];
        memcpy(before, g_tl_rows[k], had * sizeof before[0]);
        i32 n = 0, running = 0;
        for (i32 i = COUNT(sv.jobs) - 1; i >= 0 && n < COUNT(g_tl_rows[k]); i--) {
            const SaveJobView &v = sv.jobs[i];
            if (!v.id || v.state >= SAVE_DONE || v.kind != (sessions ? SAVE_SESSION : SAVE_CLIP) ||
                !tl_has_video(b, v.from_us, v.to_us))
                continue;
            TlSaveRow &row = g_tl_rows[k][n++];
            row = {};
            row.session = sessions;
            row.job = v.id;
            row.a = v.from_us;
            row.z = v.to_us;
        }
        tl_rows_sort(g_tl_rows[k], n, false);
        running = n;
        for (i32 i = sv.saved_count - 1; i >= 0 && n < COUNT(g_tl_rows[k]); i--) {
            const SavedRange &r = sv.saved[i];
            if (r.gone || (r.kind == SAVE_SESSION) != sessions || !tl_has_video(b, r.from_us, r.to_us)) continue;
            TlSaveRow &row = g_tl_rows[k][n];
            row = {};
            row.session = sessions;
            str_set(row.path, r.path);
            row.a = r.from_us;
            row.z = r.to_us;
            i32 c = lib_find_file(r.path);
            if (c >= 0) {
                row.listed = true;
                row.it = g_app.library.items[c];
                row.size = row.it.size;
                row.saved_us = row.it.mtime_us;
            } else { // not listed yet: from the file itself
                wchar_t w[MAX_PATH * 2];
                utf8_to_wide(r.path, w, COUNT(w));
                WIN32_FILE_ATTRIBUTE_DATA fa = {};
                if (!GetFileAttributesExW(w, GetFileExInfoStandard, &fa)) continue;
                row.size = ((u64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
                row.saved_us = filetime_to_us(fa.ftLastWriteTime);
            }
            const char *file = strrchr(r.path, '\\');
            str_set(row.name, file ? file + 1 : r.path);
            if (char *dot = strrchr(row.name, '.')) *dot = 0;
            row.fresh_ms = same ? GetTickCount64() : 0;
            for (i32 j = 0; j < had; j++)
                if (!_stricmp(before[j].path, row.path)) {
                    row.fresh_ms = before[j].fresh_ms;
                    break;
                }
            if (row.fresh_ms && row.fresh_ms == GetTickCount64() && same) g_tl_rows_top[k] = true;
            n++;
        }
        if (g_app.config.timeline_rows_by_time) // newest in the timeline first; the same place, newest saved first
            tl_rows_sort(g_tl_rows[k] + running, n - running, true);
        g_tl_row_count[k] = n;
    }
    g_tl_rows_of = &b;
    g_tl_rows_saved = sv.saved_count;
    g_tl_rows_items = g_app.library.item_count;
    g_tl_rows_by_time = g_app.config.timeline_rows_by_time;
    g_tl_rows_jobs = tl_rows_jobs();
    g_tl_rows_ms = GetTickCount64();
}

// The lists, made again when a save starts or ends, the library changes, the order does, or every 2 s.
static void tl_rows_update(const BufferIdx &b)
{
    saved_load();
    if (g_tl_rows_of != &b || g_tl_rows_saved != g_app.saving.saved_count ||
        g_tl_rows_items != g_app.library.item_count || g_tl_rows_by_time != g_app.config.timeline_rows_by_time ||
        g_tl_rows_jobs != tl_rows_jobs() ||
        GetTickCount64() - g_tl_rows_ms >= 2000)
        tl_rows_make(b);
}

// Shows the save at `path` (UTF-8) in the preview, playing from its start. Play and Space pause and play it; a
// click on the timeline or Esc goes back to the footage.
static void tl_row_preview(const char *path)
{
    Timeline &tl = g_app.timeline;
    tl_play_stop();
    tl.play_error[0] = 0;
    Path w = {};
    utf8_to_wide(path, w.s, COUNT(w.s));
    if (tl.player.id != 5) tl.player.id = 2;
    if (!player_open(&tl.player, w, 0, true)) {
        str_set(tl.play_error, "This file couldn't be played");
        return;
    }
    str_set(tl.row_play, path);
    tl.play_set_us = tl.playhead_us;
    log_line("timeline: previewing %s", log_tag(path).s);
}

static char g_tl_ren_path[512]; // the row being renamed (UTF-8); empty = none
static char g_tl_ren_buf[256];
static bool g_tl_ren_focus;
static bool g_tl_ren_display; // the row's session display name is typed, not its file name

// Renames the row's file to what's typed, as the Library's Rename does. True when done or unchanged.
static bool tl_row_rename(const TlSaveRow &row)
{
    Library &lib = g_app.library;
    if (!row.listed) return true;
    lib.target = row.it;
    lib.rename_display_name = g_tl_ren_display;
    lib.rename_error[0] = 0;
    str_set(lib.rename_buf, g_tl_ren_buf);
    if (lib_rename_apply()) {
        g_tl_rows_ms = 0;
        return true;
    }
    Timeline &tl = g_app.timeline;
    str_set(tl.note, lib.rename_error);
    tl.note_warn = true;
    return false;
}

// Rename and the display name from the Library's menu (lib_item_menu): typed on the save's row in the panel, its
// tab shown
static void tl_menu_rename(const LibItem &it, bool display_name)
{
    for (i32 k = 0; k < 2; k++)
        for (i32 i = 0; i < g_tl_row_count[k]; i++) {
            const TlSaveRow &row = g_tl_rows[k][i];
            if (!row.listed || row.it.key != it.key) continue;
            g_app.timeline.save_tab = (u8)k;
            str_set(g_tl_ren_path, row.path);
            str_set(g_tl_ren_buf, display_name ? it.display_name : lib_own_name(row.it));
            g_tl_ren_display = display_name;
            g_tl_ren_focus = true;
            return;
        }
}

// Names typed on a row still saving: each goes to the file once its save is done and the library lists it.
struct TlRenameLater {
    u32  job;
    char name[256];
};
static TlRenameLater g_tl_ren_later[8];

static TlRenameLater *tl_ren_later_find(u32 job)
{
    for (TlRenameLater &r : g_tl_ren_later)
        if (job && r.job == job) return &r;
    return 0;
}

static bool tl_ren_later_has(u32 job) { return tl_ren_later_find(job) != 0; }

// Keeps `name` for the file job `job` is writing. False, with the Timeline's note saying why, when it can't be a name.
static bool tl_ren_later_set(u32 job, const char *name)
{
    char typed[256], cleaned[256];
    str_set(typed, name);
    char *t = trim(typed);
    str_set(cleaned, t);
    clean_name(cleaned);
    Timeline &tl = g_app.timeline;
    if (!*t || strcmp(cleaned, t)) {
        str_set(tl.note, *t ? "A name can't hold < > : \" / \\ | ? * or end in a dot" : "The name can't be empty");
        tl.note_warn = true;
        return false;
    }
    TlRenameLater *r = tl_ren_later_find(job);
    for (i32 i = 0; !r && i < COUNT(g_tl_ren_later); i++)
        if (!g_tl_ren_later[i].job) r = &g_tl_ren_later[i];
    if (!r) r = &g_tl_ren_later[0];
    r->job = job;
    str_set(r->name, t);
    log_line("timeline: job %u will be named %s", job, log_tag(t).s);
    return true;
}

enum { TL_REN_WAIT = -1, TL_REN_DROP = -2 };

// What to do with a name typed for a save: wait (still saving, or saved and not listed yet), drop it (the save failed
// or was cancelled), or rename the library's item at the index returned.
static i32 tl_ren_later_step(const TlRenameLater &r)
{
    const SaveJobView *v = save_view(r.job);
    if (!v || v->state > SAVE_DONE) return TL_REN_DROP;
    if (v->state < SAVE_DONE) return TL_REN_WAIT;
    i32 c = lib_find_file(v->path);
    return c >= 0 ? c : TL_REN_WAIT;
}

// Each frame: renames the files of the saves that are done and listed, as Rename does, and drops the names of saves
// that failed or were cancelled. The editor, when it waits for one of them, opens it under its new name.
static void tl_ren_later_poll()
{
    Library &lib = g_app.library;
    Timeline &tl = g_app.timeline;
    for (TlRenameLater &r : g_tl_ren_later) {
        if (!r.job) continue;
        i32 c = tl_ren_later_step(r);
        if (c == TL_REN_WAIT) continue;
        u32 job = r.job;
        r.job = 0;
        if (c < 0) continue;
        lib.target = lib.items[c];
        lib.rename_display_name = false;
        lib.rename_error[0] = 0;
        str_set(lib.rename_buf, r.name);
        LibItem renamed = lib.target;
        str_set(renamed.name, trim(r.name));
        bool done = lib_rename_apply();
        if (!done) {
            str_set(tl.note, lib.rename_error);
            tl.note_warn = true;
        }
        g_tl_rows_ms = 0;
        if (g_app.editor.pending_job == job) {
            g_app.editor.pending_job = 0;
            char path[MAX_PATH * 3];
            wide_to_utf8(lib_item_path(done ? renamed : lib.target).s, path, sizeof path);
            editor_open_file(path);
        }
    }
}

static void tl_row_saving(const TlSaveRow &row, f32 w);

// Share the range of `row`, a clip still saving (host: a link there; 0 Share's rule; pick: SharePick), as tl_share
// does, its save left as it is: a copy made from the footage beside the save, or for the Original file, or when
// share_range_takes says no, the clip shared once it's saved. False when it can't start.
static bool tl_share_row(const TlSaveRow &row, const char *host, u8 pick)
{
    Timeline &tl = g_app.timeline;
    if (!row.job || !tl_share_replace(row.a, row.z, host, pick)) return false;
    tl.share_pick = pick;
    MediaInfo m = tl_share_guess();
    m.duration = (f64)(row.z - row.a) / 1e6;
    i32 height = g_app.config.share_height;
    ShareKind kind = tl_share_kind();
    str_set(tl.share_host, host ? host : "");
    tl.share_run_h = height;
    tl.share_own = false;
    tl.share_for = row.job;
    tl.share_started_ms = GetTickCount64();
    if (pick == SHARE_PICK_ORIGINAL || !tl.idx || !share_range_takes(m, host, height, kind) ||
        !tl_has_video(*tl.idx, row.a, row.z)) {
        tl.share_save = row.job;
        tl.share_step = TL_SHARE_SAVING;
        str_set(tl.share_line, "Saving the clip");
        log_line("timeline: share%s%s of save %u, once it's saved", host ? " to " : "", host ? host : "", row.job);
        return true;
    }
    u32 id = share_start_range(row.a, row.z, tl.idx_dir, m, host, height, kind);
    if (!id) {
        tl.share_for = 0;
        return false;
    }
    tl.share = id;
    tl_share_clip_set(row.job, id);
    tl.share_step = TL_SHARE_RUNNING;
    str_set(tl.share_line, "Sharing");
    log_line("timeline: share %u%s%s from the footage, beside save %u", id, host ? " to " : "", host ? host : "",
             row.job);
    return true;
}


// Whether the Timeline's Share running, or just ended, belongs to `row`: started from it, or from the selection it
// was saved from
static bool tl_row_shares(const TlSaveRow &row)
{
    const Timeline &tl = g_app.timeline;
    if (!tl.share_for || (!tl_sharing() && !tl_share_menu_state().done)) return false;
    if (row.job) return row.job == tl.share_for;
    const SaveJobView *v = save_view(tl.share_for);
    return v && v->state == SAVE_DONE && !strcmp(v->path, row.path);
}

static bool tl_row_step(const TlSaveRow &row, char *line, size_t n, f32 *progress);

// A row's Share, the card's button from s0 to s1: a listed saved clip's is the card's own (lib_card_share), its
// right-click the card's Share menu. A clip still saving has the same square: a click shares it as it saves
// (tl_share_row), a right-click opens the pick menu (the Original file, a file, a link and its host) under it, as
// there is no file yet for the card's menu. While the row's share runs the square is its Cancel, the ring filled as
// the row's bar is.
static void tl_row_share(const TlSaveRow &row, ImVec2 s0, ImVec2 s1)
{
    bool running = tl_row_shares(row) && tl_sharing();
    if (!row.job && !running) {
        if (row.listed) lib_card_share_menu(row.it, s0, s1);
        else share_square("##share", s0, s1, ICON_SHARE, KIT_SECONDARY, true, -1, 0);
        return;
    }
    ImGui::PushID("##share");
    char line[96];
    f32 progress = 0;
    if (running) tl_row_step(row, line, sizeof line, &progress);
    const char *tip = running ? "Cancel the share" : "Share\nShare options";
    i32 b = share_square("##square", s0, s1, ICON_SHARE, KIT_SECONDARY, false, running ? progress : -1, tip);
    if (running && b == 1) {
        log_line("timeline: share of save %u cancelled from its row", row.job);
        tl_share_cancel();
    } else if (!running && b == 1) tl_share_row(row, 0, SHARE_PICK_RULE);
    else if (!running && b == 2) ImGui::OpenPopup("row_share");
    kit_menu_under(s0, s1, "row_share");
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("row_share")) {
        MediaInfo m = tl_share_guess();
        m.duration = (f64)(row.z - row.a) / 1e6;
        char host[64];
        u8 pick = share_pick_menu(m, share_sized(m, g_app.config.share_height), m.height, 0, host);
        if (pick) {
            ImGui::CloseCurrentPopup();
            if (pick == SHARE_PICK_LINK && !host[0] && !links_any_host()) lib_note(true, "%s", share_link_why_none());
            else tl_share_row(row, host[0] ? host : 0, pick);
        }
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
    ImGui::PopID();
}

// The row's line for a share job's step: "Uploading..." while it uploads, else "Making share copy..."
static const char *tl_row_share_verb(const ShareJobView &j)
{
    return !strcmp(j.verb, "Uploading") ? "Uploading..." : "Making share copy...";
}

// What runs in `row`, for its line and bar, whatever is being worked on: its save ("Saving clip..."), or its share's
// step ("Making share copy...", then "Uploading..."), the Timeline's or the Library's, with `progress` 0..1. A Share
// pressed while the row saves runs first, the save held; once its link or file is ready the row is the save again,
// carrying on where it was held. False when nothing runs.
static bool tl_row_step(const TlSaveRow &row, char *line, size_t n, f32 *progress)
{
    const Timeline &tl = g_app.timeline;
    *progress = 0;
    bool beside = tl_row_shares(row) && tl_sharing() && tl.share_step != TL_SHARE_SAVING;
    if (const SaveJobView *v = row.job && !beside ? save_view(row.job) : 0) {
        if (v->state == SAVE_QUEUED) snprintf(line, n, "Waiting to save");
        else {
            *progress = v->state == SAVE_RUNNING ? v->progress : v->state == SAVE_DONE ? 1 : 0;
            snprintf(line, n, "Saving clip... %d%%", (int)(*progress * 100));
        }
        return true;
    }
    ShareJobView j = {};
    if (tl_row_shares(row) && tl_sharing()) {
        if (tl.share_step == TL_SHARE_SAVING) {
            if (const SaveJobView *v = save_view(tl.share_save))
                *progress = v->state == SAVE_RUNNING ? v->progress : v->state == SAVE_DONE ? 1 : 0;
            snprintf(line, n, "Saving clip... %d%%", (int)(*progress * 100));
            return true;
        }
        if (tl.share_step == TL_SHARE_READING) {
            snprintf(line, n, "Making share copy...");
            return true;
        }
        j = share_job(tl.share);
    } else if (row.listed && g_lib_share_job && g_lib_share_job_key == row.it.key) j = share_job(g_lib_share_job);
    if (!j.id || j.state >= SHARE_DONE) return false;
    *progress = j.progress;
    snprintf(line, n, "%s %d%%", tl_row_share_verb(j), (int)(*progress * 100));
    return true;
}

// Cancels what runs in `row` (tl_row_step): its save and the share that waits for it or runs beside it
static void tl_row_cancel(const TlSaveRow &row)
{
    if (tl_row_shares(row) && tl_sharing()) tl_share_cancel();
    else if (!row.job && row.listed && g_lib_share_job && g_lib_share_job_key == row.it.key) {
        log_line("timeline: share %u cancelled", g_lib_share_job);
        share_cancel(g_lib_share_job);
    }
    if (const SaveJobView *v = row.job ? save_view(row.job) : 0) save_cancel(v->id);
}

// The thin bar along the bottom of a row from a to z, `progress` of it filled
static void tl_row_bar(ImVec2 a, ImVec2 z, f32 progress)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 bh = kit_px(3), round = kit_px(8), bx0 = a.x + round, bx1 = z.x - round, y0 = z.y - bh - kit_px(2);
    dl->AddRectFilled(ImVec2(bx0, y0), ImVec2(bx1, z.y - kit_px(2)), col32(COL_PANEL), bh / 2);
    if (progress > 0)
        dl->AddRectFilled(ImVec2(bx0, y0), ImVec2(bx0 + (bx1 - bx0) * progress, z.y - kit_px(2)), col32(COL_ACCENT),
                          bh / 2);
    ui_wake();
}

// One row, `w` wide at the cursor: the picture with its length (a click shows it in the preview), the name (a
// double-click renames it) over when it was saved and its size, Edit, and Share (tl_row_share).
static void tl_row_draw(const TlSaveRow &row, f32 w)
{
    if (row.job) return tl_row_saving(row, w);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 pad = kit_px(5), th = kit_px(40), tw = floorf(th * 16 / 9), h = th + 2 * pad, fh = ImGui::GetFrameHeight();
    f32 gap = kit_px(6);
    ImVec2 a = ImGui::GetCursorScreenPos(), z(a.x + w, a.y + h);
    ImGui::PushID(row.path);
    dl->AddRectFilled(a, z, col32(COL_PANEL2), kit_px(8));
    u64 age = row.fresh_ms ? GetTickCount64() - row.fresh_ms : 0;
    if (row.fresh_ms && age < 2500) { // a new save, outlined for a moment
        dl->AddRect(a, z, col32(COL_ACCENT, age < 1500 ? 1.f : (2500 - age) / 1000.f), kit_px(8), 0, kit_px(1.5f));
        ui_wake();
    }

    // The picture: a click shows the save in the preview
    ImVec2 t0(a.x + pad, a.y + pad), t1(t0.x + tw, t0.y + th);
    ImGui::SetCursorScreenPos(t0);
    if (ImGui::InvisibleButton("##pic", ImVec2(tw, th))) tl_row_preview(row.path);
    bool pic_hot = ImGui::IsItemHovered();
    LibThumb *thumb = row.listed ? lib_thumb(row.it) : 0;
    f32 round = kit_px(6);
    if (thumb && thumb->srv)
        dl->AddImageRounded((ImTextureID)(intptr_t)thumb->srv, t0, t1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE,
                            round);
    else dl->AddRectFilled(t0, t1, col32(COL_PANEL), round);
    if (pic_hot) {
        dl->AddRectFilled(t0, t1, IM_COL32(0, 0, 0, 60), round);
        lib_play_mark(dl, ImVec2((t0.x + t1.x) / 2, (t0.y + t1.y) / 2), kit_px(14));
    }
    char len[32];
    f64 secs = row.listed && row.it.info.duration > 0 ? row.it.info.duration : (f64)(row.z - row.a) / 1e6;
    fmt_time(secs, len, sizeof len);
    ImGui::PushFont(g_font_small);
    badge(dl, ImVec2(t1.x - kit_px(3), t1.y - kit_px(3)), true, true, len);
    ImGui::PopFont();

    // Share on the right, Edit before it, and while the row's share runs, the X that cancels it
    f32 xs = z.x - pad - fh, xe = xs - gap - fh, xc = xe - gap - fh, by = floorf(a.y + (h - fh) / 2);
    char step[64];
    f32 progress;
    bool runs = tl_row_step(row, step, sizeof step, &progress);
    if (runs) {
        ImGui::SetCursorScreenPos(ImVec2(xc, by));
        kit_next_tip("Cancel");
        if (kit_icon_button(ICON_CLOSE, "##cancel", KIT_GHOST)) tl_row_cancel(row);
    }
    ImGui::SetCursorScreenPos(ImVec2(xe, by));
    kit_next_tip("Edit");
    if (kit_icon_button(ICON_EDIT, "##edit", KIT_SECONDARY)) {
        log_line("timeline: editing %s", log_tag(row.path).s);
        ui_show(SCREEN_EDITOR);
        editor_open_file(row.path);
    }
    if (!row.session) tl_row_share(row, ImVec2(xs, by), ImVec2(xs + fh, by + fh)); // a session's place stays empty

    // The name, renamed in place on a double-click, over when it was saved and its size, or the share's step while
    // it runs, or for a moment how it went
    f32 nx = t1.x + kit_px(10), nw = xc - gap - nx;
    f32 lh = g_font_bold->FontSize + kit_px(2) + g_font_small->FontSize, ny = floorf(a.y + (h - lh) / 2);
    bool renaming = !strcmp(g_tl_ren_path, row.path);
    if (renaming) {
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(kit_px(4), kit_px(1)));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, kit_px(4));
        ImGui::SetCursorScreenPos(ImVec2(nx - kit_px(4), ny - kit_px(1)));
        ImGui::SetNextItemWidth(nw + kit_px(4));
        if (g_tl_ren_focus) {
            ImGui::SetKeyboardFocusHere();
            g_tl_ren_focus = false;
        }
        bool enter = ImGui::InputTextWithHint("##rename", g_tl_ren_display ? "Add a display name" : "", g_tl_ren_buf,
                                              sizeof g_tl_ren_buf,
                                              ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
        bool left = ImGui::IsItemDeactivated(), esc = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        ImGui::PopStyleVar(2);
        if (esc) g_tl_ren_path[0] = 0;
        else if (enter || left) {
            if (tl_row_rename(row)) g_tl_ren_path[0] = 0;
            else g_tl_ren_focus = true;
        }
    } else {
        ImGui::SetCursorScreenPos(ImVec2(nx, ny));
        ImGui::InvisibleButton("##name", ImVec2(nw > 1 ? nw : 1, lh));
        if (row.listed && ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            str_set(g_tl_ren_path, row.path);
            str_set(g_tl_ren_buf, lib_own_name(row.it));
            g_tl_ren_display = false;
            g_tl_ren_focus = true;
        }
        ImGui::PushFont(g_font_bold);
        text_clipped(dl, ImVec2(nx, ny), nw, col32(COL_TEXT), row.listed ? lib_own_name(row.it) : row.name);
        ImGui::PopFont();
    }
    char when[48], size[24], line[96];
    u32 ink = COL_DIM;
    ShareMenuState st = {};
    if (!runs && tl_row_shares(row)) st = tl_share_menu_state();
    if (runs) str_set(line, step);
    else if (st.done) {
        snprintf(line, sizeof line, "%s%s%s", st.line, st.error[0] ? ": " : "", st.error);
        if (st.done < 0) ink = COL_RED;
    } else {
        fmt_when(row.saved_us, when, sizeof when);
        fmt_size(row.size, size, sizeof size);
        snprintf(line, sizeof line, "%s  %s", when, size);
    }
    ImGui::PushFont(g_font_small);
    text_clipped(dl, ImVec2(nx, ny + g_font_bold->FontSize + kit_px(2)), nw, col32(ink), line);
    ImGui::PopFont();
    if (runs) tl_row_bar(a, z, progress);

    // A right-click left of Share (whose own right-click is its menu): the Library's menu for the save
    if (row.listed && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(a, ImVec2(xs, z.y)) &&
        ImGui::IsMouseClicked(ImGuiMouseButton_Right))
        lib_item_menu_open(row.it);

    ImGui::PopID();
    ImGui::SetCursorScreenPos(a);
    ImGui::Dummy(ImVec2(w, h));
}

// A save still running, `w` wide at the cursor: a row like a saved one with its picture greyed, the step under its
// name and a thin bar along its bottom (tl_row_step: the save, then a share started from the row), and an X that
// cancels both. Edit opens the editor, which shows the file once it's written; a name typed (double-click) goes to
// the file then. Share shares it as it saves (tl_row_share).
static void tl_row_saving(const TlSaveRow &row, f32 w)
{
    const SaveJobView *v = save_view(row.job);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 pad = kit_px(5), th = kit_px(40), tw = floorf(th * 16 / 9), h = th + 2 * pad, fh = ImGui::GetFrameHeight();
    f32 gap = kit_px(6), round = kit_px(8);
    ImVec2 a = ImGui::GetCursorScreenPos(), z(a.x + w, a.y + h);
    ImGui::PushID((i32)row.job);
    dl->AddRectFilled(a, z, col32(COL_PANEL2), round);
    ImVec2 t0(a.x + pad, a.y + pad), t1(t0.x + tw, t0.y + th);
    dl->AddRectFilled(t0, t1, col32(COL_PANEL), kit_px(6));
    char len[32];
    fmt_time((f64)(row.z - row.a) / 1e6, len, sizeof len);
    ImGui::PushFont(g_font_small);
    badge(dl, ImVec2(t1.x - kit_px(3), t1.y - kit_px(3)), true, true, len);
    ImGui::PopFont();

    f32 xs = z.x - pad - fh, xe = xs - gap - fh, xc = xe - gap - fh, by = floorf(a.y + (h - fh) / 2);
    ImGui::SetCursorScreenPos(ImVec2(xc, by));
    kit_next_tip("Cancel");
    if (kit_icon_button(ICON_CLOSE, "##cancel", KIT_GHOST)) tl_row_cancel(row);
    ImGui::SetCursorScreenPos(ImVec2(xe, by));
    kit_next_tip("Edit");
    if (kit_icon_button(ICON_EDIT, "##edit", KIT_SECONDARY) && v) {
        log_line("timeline: editing job %u once it's saved", v->id);
        editor_open_job(v->id);
    }
    if (!row.session) tl_row_share(row, ImVec2(xs, by), ImVec2(xs + fh, by + fh)); // a session's place stays empty

    // Its name: one typed for it, the file's once the save knows it, else the one the name template gives
    char name[256], key[24];
    const char *file = v ? strrchr(v->path, '\\') : 0;
    if (const TlRenameLater *later = tl_ren_later_find(row.job)) str_set(name, later->name);
    else {
        if (file) str_set(name, file + 1);
        else save_file_name(v ? v->game_exe : "", v ? v->name : "", row.a, row.session, name, sizeof name);
        if (char *dot = strrchr(name, '.')) *dot = 0;
    }
    f32 nx = t1.x + kit_px(10), nw = xc - gap - nx;
    f32 lh = g_font_bold->FontSize + kit_px(2) + g_font_small->FontSize, ny = floorf(a.y + (h - lh) / 2);
    snprintf(key, sizeof key, "job:%u", row.job);
    if (!strcmp(g_tl_ren_path, key)) {
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(kit_px(4), kit_px(1)));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, kit_px(4));
        ImGui::SetCursorScreenPos(ImVec2(nx - kit_px(4), ny - kit_px(1)));
        ImGui::SetNextItemWidth(nw + kit_px(4));
        if (g_tl_ren_focus) {
            ImGui::SetKeyboardFocusHere();
            g_tl_ren_focus = false;
        }
        bool enter = ImGui::InputText("##rename", g_tl_ren_buf, sizeof g_tl_ren_buf,
                                      ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
        bool left = ImGui::IsItemDeactivated(), esc = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        ImGui::PopStyleVar(2);
        if (esc) g_tl_ren_path[0] = 0;
        else if (enter || left) {
            if (!strcmp(g_tl_ren_buf, name) || tl_ren_later_set(row.job, g_tl_ren_buf)) g_tl_ren_path[0] = 0;
            else g_tl_ren_focus = true;
        }
    } else {
        ImGui::SetCursorScreenPos(ImVec2(nx, ny));
        ImGui::InvisibleButton("##name", ImVec2(nw > 1 ? nw : 1, lh));
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            str_set(g_tl_ren_path, key);
            str_set(g_tl_ren_buf, name);
            g_tl_ren_focus = true;
        }
        ImGui::PushFont(g_font_bold);
        text_clipped(dl, ImVec2(nx, ny), nw, col32(COL_TEXT), name);
        ImGui::PopFont();
    }
    char line[64];
    f32 progress;
    tl_row_step(row, line, sizeof line, &progress);
    ImGui::PushFont(g_font_small);
    text_clipped(dl, ImVec2(nx, ny + g_font_bold->FontSize + kit_px(2)), nw, col32(COL_DIM), line);
    ImGui::PopFont();
    tl_row_bar(a, z, progress);

    ImGui::PopID();
    ImGui::SetCursorScreenPos(a);
    ImGui::Dummy(ImVec2(w, h));
}

// The lists' order and filter at `a`, the Library's switches: newest saved first or newest in the timeline first, and
// all saves or only those in the timeline's view. Both remembered; left out when they don't fit in `w`.
static void tl_rows_head(ImVec2 a, f32 w)
{
    static const char *const order[] = {"Recent", "Chronological"};
    static const char *const filter[] = {"All", "In view"};
    f32 pad = kit_px(12), gap = kit_px(10), h = ImGui::GetFrameHeight(), order_w = 0, filter_w = 0;
    ImFont *f = g_font_bold;
    for (const char *l : order) order_w = fmaxf(order_w, f->CalcTextSizeA(f->FontSize, FLT_MAX, 0, l).x);
    for (const char *l : filter) filter_w = fmaxf(filter_w, f->CalcTextSizeA(f->FontSize, FLT_MAX, 0, l).x);
    order_w = floorf(2 * (order_w + 2 * pad)), filter_w = floorf(2 * (filter_w + 2 * pad));
    if (order_w + gap + filter_w > w) return;
    ImGui::SetCursorScreenPos(a);
    bool by_time = g_app.config.timeline_rows_by_time;
    if (kit_switch("##tlrows_order", order, order_w, h, by_time, COL_PANEL2, COL_HOVER, COL_OFF)) {
        g_app.config.timeline_rows_by_time = !by_time;
        config_save(g_app.config, g_app.paths);
        log_line("timeline: saves listed %s", by_time ? "newest saved first" : "chronologically");
    }
    ImGui::SetCursorScreenPos(ImVec2(a.x + order_w + gap, a.y));
    bool in_view = g_app.config.timeline_rows_in_view;
    if (kit_switch("##tlrows_filter", filter, filter_w, h, in_view, COL_PANEL2, COL_HOVER, COL_OFF)) {
        g_app.config.timeline_rows_in_view = !in_view;
        config_save(g_app.config, g_app.paths);
        log_line("timeline: saves listed %s", in_view ? "all" : "in view only");
    }
}

// Whether a row shows with "In view": its footage overlaps the timeline's view, or it's saving, or it was saved while
// this footage was shown.
static bool tl_row_in_view(const TlSaveRow &row)
{
    const Timeline &tl = g_app.timeline;
    if (!g_app.config.timeline_rows_in_view || row.job || row.fresh_ms) return true;
    return row.z > tl.view_end_us - tl.view_span_us && row.a < tl.view_end_us;
}

// The clips (or sessions) saved from the footage shown, in a..z: they scroll, with no scrollbar.
static void tl_rows_list(bool sessions, ImVec2 a, ImVec2 z)
{
    Timeline &tl = g_app.timeline;
    if (!tl.idx) return;
    tl_rows_update(*tl.idx);
    i32 k = sessions ? 1 : 0;
    ImGui::SetCursorScreenPos(a);
    ImVec2 size(z.x - a.x, z.y - a.y);
    if (size.x < 1 || size.y < 1) return;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, kit_px(6)));
    if (ImGui::BeginChild(sessions ? "##tlrows_s" : "##tlrows_c", size, ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground)) {
        if (g_tl_rows_top[k]) {
            ImGui::SetScrollY(0);
            g_tl_rows_top[k] = false;
        }
        for (i32 i = 0; i < g_tl_row_count[k]; i++)
            if (tl_row_in_view(g_tl_rows[k][i])) tl_row_draw(g_tl_rows[k][i], size.x);
        kit_scroll_fade_window(COL_PANEL);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
}

// The time between frames along the video row for frames at least `least` apart; 0 when zoomed out too far for them.
static i64 tl_thumb_step(i64 least)
{
    static const i64 steps[] = {2, 4, 10, 20, 30, 60, 120};
    for (i64 st : steps)
        if (st * TL_SEC >= least) return st * TL_SEC;
    return 0;
}

// The keyframe at `t` for the video row; asked for when nothing else is being read and no scrub is waiting for frames.
static ID3D11ShaderResourceView *tl_thumb(i64 t)
{
    Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    i32 sg = tl_seg_at(b, t);
    if (sg < 0) return 0;
    TimelineFrame *f = tl_frame_find(tl_frame_key(b.segs[sg].start_us, false));
    if (f) {
        f->used = ++tl.frame_clock;
        return f->srv;
    }
    if (!tl.pending_key && tl.drag != TL_DRAG_SEEK) tl_want_frame(t, false);
    return 0;
}

// Sound groups, collapsible from their header in the track list. Kept for the run, like the view.
// The sound lanes' waveforms: each stream's waveform chunks (audio.cpp writes them, wavefile.cpp), read as a peak
// every TL_PEAK_US. Three copies:
// - every stream's summed up (TlPeakSum): the loudest of each TL_PEAK_COARSE peaks and of each TL_PEAK_COARSE2,
//   kept for the whole buffer (a day of a stream is under 25 KB), so a wide view never reads a file;
// - the peaks themselves (TlPeaks), read for a close view and kept for the streams drawn lately;
// - a closer view's finer levels (TlFine), a chunk of one level each, kept for the chunks drawn lately.
// Each is read whole once and then as the stream grows. Chunks made at any Waveform detail land on the same grid of
// peaks, each the loudest of the chunk's values over it (tl_chunk_grid). A chunk's coarse levels aren't read: their
// values straddle the chunk's edges, where a peak's line up with the wall clock across chunks.
enum {
    TL_PEAKS_MAX = 192,
    TL_PEAK_LEVEL = 6, // a peak is 2^6 ms...
    TL_PEAK_US = (1 << TL_PEAK_LEVEL) * 1000,
    TL_PEAK_CHUNK = (i32)(WAVE_BUF_CHUNK_US / TL_PEAK_US), // ...and a chunk is a whole number of them
    TL_PEAK_COARSE = 64,
    TL_PEAK_COARSE2 = 1024,
    TL_FINE_MAX = 64,
};
static_assert(WAVE_BUF_CHUNK_US % TL_PEAK_US == 0, "a chunk is a whole number of peaks");
// A stream still being written is read again this often, as its peaks come (audio.cpp flushes them as often)
static const u64 TL_GROW_READ_MS = 50;
// A stream still being written is drawn up to this long before now, so its edge moves on with the clock instead of
// jumping as each flush is read; its peaks are in by then.
static const i64 TL_WAVE_LIVE_US = 150000;
// At that edge the newest stretch also rises from the lane's floor, each moment of it over this long (ease out),
// and a faint line runs along its top while it's being written
static const f64 TL_WAVE_RISE_US = 200000;

// How far the moment `t` of a stream whose drawn edge is `edge` has risen, 0..1
static f32 tl_wave_rise(i64 edge, i64 t)
{
    f64 u = (f64)(edge - t) / TL_WAVE_RISE_US;
    if (u >= 1) return 1;
    if (u <= 0) return 0;
    f64 r = 1 - u;
    return (f32)(1 - r * r * r);
}

struct TlPeaks {
    char dir[128];
    u8  *v;
    i32  count, cap;
    u64  read_tick;  // GetTickCount64 when the file was last asked for, 0 = not yet
    u32  used;       // the frame it was last drawn in
};
static TlPeaks g_tl_peaks[TL_PEAKS_MAX];
static i64 g_tl_wave_end, g_tl_wave_now; // where the waveform drawn last ends, and its now, for the tests
static i64 tl_wave_drawn_end(i64 *now) { *now = g_tl_wave_now; return g_tl_wave_end; }
static u32 g_tl_peaks_frame;

struct TlPeakSum {
    char dir[128];
    u8  *c1, *c2;   // the loudest of each TL_PEAK_COARSE peaks, of each TL_PEAK_COARSE2
    i32  count;     // peaks summed up
    i32  cap;       // room for, in peaks
    u64  read_tick; // when last asked for, 0 = not yet
};
static TlPeakSum *g_tl_sums; // one per stream of the index drawn (tl.idx), in its order
static i32 g_tl_sum_count;
static i32 g_tl_sum_reads;   // first reads this frame: a wide view of a long buffer reads its streams over a few frames

struct TlFine {
    char dir[128];
    i32  chunk, level; // level: a value of 2^level ms is wanted...
    i64  per_us;       // ...and the chunk's values are this long (no shorter than it has)
    u8  *v;            // room for the whole chunk
    i32  count;
    u64  read_tick;  // when last asked for, 0 = not yet
    u32  used;       // the frame it was last drawn in
};
static TlFine g_tl_fine[TL_FINE_MAX];

// A stream's folder, buffer\audio\<dir>
static Path tl_stream_dir(const Path &buffer, const char *dir)
{
    wchar_t wdir[128];
    utf8_to_wide(dir, wdir, COUNT(wdir));
    return path_join(path_join(buffer, L"audio"), wdir);
}

// Chunk c's values on a grid of `per_us` from its value `from` (counted from the chunk's start), at most n, into
// `out`: each the loudest of the chunk's values over it, from its finest level no coarser than the grid. Returns how
// many are whole: all of a finished chunk's, only those its finest has reached in one being written.
static i64 tl_chunk_grid(const WaveChunk &c, i64 per_us, i64 from, i64 n, u8 *out)
{
    i32 l = 0;
    while (((i64)c.ms * 1000 << (l + 1)) <= per_us && (c.open || l + 1 < c.levels)) l++;
    i64 vus = (i64)c.ms * 1000 << l;
    i64 v0 = from * per_us / vus, v1 = ((from + n) * per_us + vus - 1) / vus;
    u8 *v = (u8 *)malloc((size_t)(v1 - v0));
    if (!v) return 0;
    i64 got = wave_chunk_level(&c, l, v0, v1 - v0, v);
    bool to_end = !c.open && v0 + got >= c.size[l];
    i64 end_us = to_end ? c.values * c.ms * 1000 : (v0 + got) * vus;
    i64 whole = (to_end ? (end_us + per_us - 1) / per_us : end_us / per_us) - from;
    if (whole > n) whole = n;
    for (i64 j = 0; j < whole; j++) {
        i64 a = (from + j) * per_us, i0 = a / vus - v0, i1 = (a + per_us + vus - 1) / vus - v0;
        if (i1 > got) i1 = got;
        u8 m = 0;
        for (i64 i = i0; i < i1; i++) m = v[i] > m ? v[i] : m;
        out[j] = m;
    }
    free(v);
    return whole > 0 ? whole : 0;
}

// A stream's peaks past its first `from` (malloc'd, *n bytes), from its waveform chunks; a chunk pruned away reads
// as silence. 0 when there is nothing more or it can't be read.
static u8 *tl_peaks_read(const Path &buffer, const char *dir, i32 from, i32 *n)
{
    *n = 0;
    Path sdir = tl_stream_dir(buffer, dir);
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(path_join(sdir, L"w_*.wave").s, &fd);
    if (f == INVALID_HANDLE_VALUE) return 0;
    i64 last = -1;
    do {
        i64 k = _wtoi64(fd.cFileName + 2);
        if (k > last) last = k;
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    i64 want = (last + 1) * TL_PEAK_CHUNK - from;
    if (want <= 0 || want >= (1 << 24)) return 0;
    u8 *buf = (u8 *)calloc((size_t)want, 1);
    if (!buf) return 0;
    i64 end = from;
    for (i64 k = from / TL_PEAK_CHUNK; k <= last; k++) {
        WaveChunk c;
        if (!wave_chunk_open(wave_chunk_path(sdir, k), false, &c)) continue;
        i64 at = k * TL_PEAK_CHUNK > from ? k * TL_PEAK_CHUNK : from;
        i64 got = tl_chunk_grid(c, TL_PEAK_US, at - k * TL_PEAK_CHUNK, (k + 1) * TL_PEAK_CHUNK - at, buf + (at - from));
        if (got > 0) end = at + got;
        wave_chunk_shut(&c);
    }
    *n = (i32)(end - from);
    if (!*n) free(buf), buf = 0;
    return buf;
}

// The peaks of chunk `chunk` of a stream alone (malloc'd, *n bytes), from the chunk's start. 0 when it can't be read.
static u8 *tl_peaks_read_chunk(const Path &buffer, const char *dir, i32 chunk, i32 *n)
{
    *n = 0;
    WaveChunk c;
    if (!wave_chunk_open(wave_chunk_path(tl_stream_dir(buffer, dir), chunk), false, &c)) return 0;
    u8 *buf = (u8 *)calloc(TL_PEAK_CHUNK, 1);
    i64 got = buf ? tl_chunk_grid(c, TL_PEAK_US, 0, TL_PEAK_CHUNK, buf) : 0;
    wave_chunk_shut(&c);
    *n = (i32)(got > 0 ? got : 0);
    if (!*n) free(buf), buf = 0;
    return buf;
}

// Chunk `chunk` of a stream past its first `from` values (malloc'd, *n bytes), at its level nearest a value of 2^level
// ms without being coarser (its finest when that's coarser already), whose values are *per_us long. 0 when there is
// nothing more or it can't be read.
static u8 *tl_fine_read(const Path &buffer, const char *dir, i32 chunk, i32 level, i32 from, i32 *n, i64 *per_us)
{
    *n = 0;
    WaveChunk c;
    if (!wave_chunk_open(wave_chunk_path(tl_stream_dir(buffer, dir), chunk), false, &c)) return 0;
    i32 l = 0;
    while (((i64)c.ms << (l + 1)) <= ((i64)1 << level) && (c.open || l + 1 < c.levels)) l++;
    *per_us = (i64)c.ms * 1000 << l;
    i64 room = WAVE_BUF_CHUNK_US / *per_us + 1 - from;
    u8 *buf = room > 0 ? (u8 *)malloc((size_t)room) : 0;
    if (buf) *n = (i32)wave_chunk_level(&c, l, from, room, buf);
    wave_chunk_shut(&c);
    if (!*n) free(buf), buf = 0;
    return buf;
}

// Waveform chunks are read on their own thread: a save or the recording can keep the disk so busy that opening a
// file takes seconds. The waveform's caches ask (tl_peaks_ask) and take what came back (tl_peaks_take, on
// TL_EV_PEAKS); a read lands only if its cache still holds `from` values, and none asked before footage was deleted.
enum TlAskKind : u8 { TL_ASK_PEAKS, TL_ASK_SUM, TL_ASK_FINE };
struct TlPeakAsk {
    Path buffer;
    char dir[128];
    i32  from;
    TlAskKind kind; // for g_tl_peaks, g_tl_sums or g_tl_fine...
    i32  chunk, level; // ...the fine values' chunk and level wanted...
    bool patch;        // ...or, for peaks or a summary, chunk `chunk` alone: one built since the cache was read
    i64  per_us;       // ...and the length of the values read
    u32  gen;  // g_tl_peak_io.gen when asked
    bool used; // the slot holds an ask
    bool busy; // being read
    bool done;
    u8  *bytes; // what came back (malloc'd), 0 for nothing
    i32  n;
};
static struct {
    SRWLOCK            lock;
    CONDITION_VARIABLE wake;
    HANDLE             thread;
    TlPeakAsk          asks[128]; // slots, which never move while a read is busy
    u32                gen; // main thread: bumped when footage is deleted
} g_tl_peak_io;

static DWORD WINAPI tl_peaks_thread(void *)
{
    for (;;) {
        AcquireSRWLockExclusive(&g_tl_peak_io.lock);
        TlPeakAsk *a = 0;
        for (;;) {
            for (TlPeakAsk &q : g_tl_peak_io.asks)
                if (q.used && !q.busy && !q.done) { a = &q; break; }
            if (a) break;
            SleepConditionVariableSRW(&g_tl_peak_io.wake, &g_tl_peak_io.lock, INFINITE, 0);
        }
        a->busy = true;
        static Path buffer;
        char dir[128];
        buffer = a->buffer;
        str_set(dir, a->dir);
        i32 from = a->from, chunk = a->chunk, level = a->level;
        bool fine = a->kind == TL_ASK_FINE, patch = a->patch;
        ReleaseSRWLockExclusive(&g_tl_peak_io.lock);
        i32 n = 0;
        i64 per_us = 0;
        u8 *bytes = fine ? tl_fine_read(buffer, dir, chunk, level, from, &n, &per_us)
                  : patch ? tl_peaks_read_chunk(buffer, dir, chunk, &n)
                          : tl_peaks_read(buffer, dir, from, &n);
        AcquireSRWLockExclusive(&g_tl_peak_io.lock);
        a->bytes = bytes;
        a->n = n;
        a->per_us = per_us;
        a->busy = false;
        a->done = true;
        ReleaseSRWLockExclusive(&g_tl_peak_io.lock);
        Event e = {};
        e.kind = EV_TIMELINE;
        e.a = TL_EV_PEAKS;
        event_post(e);
    }
}

// Asks for what `dir`'s waveform has past `from` (for a fine read, chunk `chunk` at `level`; with `patch`, the
// peaks of chunk `chunk` alone), unless that's being asked for already. False when there is no room to ask now.
static bool tl_peaks_ask(const char *dir, i32 from, TlAskKind kind, i32 chunk = 0, i32 level = 0, bool patch = false)
{
    if (!g_tl_peak_io.thread) {
        InitializeSRWLock(&g_tl_peak_io.lock);
        InitializeConditionVariable(&g_tl_peak_io.wake);
        g_tl_peak_io.thread = thread_start(tl_peaks_thread, 0);
        if (!g_tl_peak_io.thread) return false;
    }
    bool asked = false;
    TlPeakAsk *free_slot = 0;
    AcquireSRWLockExclusive(&g_tl_peak_io.lock);
    for (TlPeakAsk &a : g_tl_peak_io.asks) {
        if (!a.used && !free_slot) free_slot = &a;
        if (a.used && a.kind == kind && a.chunk == chunk && a.level == level && a.patch == patch && !a.done &&
            !strcmp(a.dir, dir))
            asked = true;
    }
    if (!asked && free_slot) {
        TlPeakAsk &a = *free_slot;
        a = {};
        a.used = true;
        a.buffer = g_app.timeline.idx_dir; // the folder of the index its sums are of
        str_set(a.dir, dir);
        a.from = from;
        a.kind = kind;
        a.chunk = chunk;
        a.level = level;
        a.patch = patch;
        a.gen = g_tl_peak_io.gen;
        asked = true;
        WakeConditionVariable(&g_tl_peak_io.wake);
    }
    ReleaseSRWLockExclusive(&g_tl_peak_io.lock);
    return asked;
}

static const TlPeaks *tl_peaks(const AudioStreamInfo &info, bool growing)
{
    TlPeaks *p = 0, *oldest = &g_tl_peaks[0];
    for (TlPeaks &q : g_tl_peaks) {
        if (q.dir[0] && !strcmp(q.dir, info.dir)) { p = &q; break; }
        if (q.used < oldest->used) oldest = &q;
    }
    u64 tick = GetTickCount64();
    if (!p) {
        p = oldest;
        free(p->v);
        *p = {};
        str_set(p->dir, info.dir);
    } else if (p->read_tick && (!growing || tick - p->read_tick < TL_GROW_READ_MS)) {
        p->used = g_tl_peaks_frame;
        return p;
    }
    p->used = g_tl_peaks_frame;
    if (tl_peaks_ask(info.dir, p->count, TL_ASK_PEAKS)) p->read_tick = tick;
    else ui_wake(2);
    return p;
}

// Chunk `chunk` of a stream at `level`, asked for when it hasn't been and again each second while it grows
static const TlFine *tl_fine(const AudioStreamInfo &info, i32 chunk, i32 level, bool growing)
{
    TlFine *p = 0, *oldest = &g_tl_fine[0];
    for (TlFine &q : g_tl_fine) {
        if (q.dir[0] && q.chunk == chunk && q.level == level && !strcmp(q.dir, info.dir)) { p = &q; break; }
        if (q.used < oldest->used) oldest = &q;
    }
    u64 tick = GetTickCount64();
    if (!p) {
        p = oldest;
        free(p->v);
        *p = {};
        str_set(p->dir, info.dir);
        p->chunk = chunk;
        p->level = level;
    } else if (p->read_tick && (!growing || tick - p->read_tick < TL_GROW_READ_MS)) {
        p->used = g_tl_peaks_frame;
        return p;
    }
    p->used = g_tl_peaks_frame;
    if (tl_peaks_ask(info.dir, p->count, TL_ASK_FINE, chunk, level)) p->read_tick = tick;
    else ui_wake(2);
    return p;
}

// Adds values [at, at + n), each per_us long, to a chunk's fine values
static void tl_fine_add(TlFine *p, const u8 *v, i32 n, i32 at, i64 per_us)
{
    if (!p->v) {
        p->per_us = per_us;
        p->v = (u8 *)malloc((size_t)(WAVE_BUF_CHUNK_US / per_us + 1));
    }
    if (!p->v || per_us != p->per_us) return;
    i32 cap = (i32)(WAVE_BUF_CHUNK_US / per_us + 1);
    if (at + n > cap) n = cap - at;
    if (n <= 0) return;
    memcpy(p->v + at, v, n);
    p->count = at + n;
}

// The loudest of a chunk's fine values from a to z (wall clock), 0..1 as drawn. A value counts in the span it
// starts in, so each lands in one pixel column.
static f32 tl_fine_in(const TlFine &p, i64 chunk_us, i64 a, i64 z)
{
    i64 per = p.per_us;
    i64 i0 = (a - chunk_us + per - 1) / per, i1 = (z - chunk_us + per - 1) / per;
    if (a < chunk_us) i0 = 0;
    if (i1 <= i0) i0 = (a - chunk_us) / per, i1 = i0 + 1; // none starts in it: the one it's in
    if (i0 < 0) i0 = 0;
    if (i1 > p.count) i1 = p.count;
    u8 m = 0;
    for (i64 i = i0; i < i1; i++) m = p.v[i] > m ? p.v[i] : m;
    return m / 255.f;
}

// Adds peaks [at, at + n) to a stream's peaks
static void tl_peaks_add(TlPeaks *p, const u8 *v, i32 n, i32 at)
{
    if (at + n > p->cap) {
        i32 cap = at + n + TL_PEAK_CHUNK; // ten minutes to grow into
        u8 *grown = (u8 *)realloc(p->v, cap);
        if (!grown) return;
        p->v = grown, p->cap = cap;
    }
    memcpy(p->v + at, v, n);
    p->count = at + n;
}

// Puts peaks [at, at + n) over a stream's peaks wherever they go: those before stay, a gap before them is silence
static void tl_peaks_put(TlPeaks *p, const u8 *v, i32 n, i32 at)
{
    i32 count = p->count;
    if (at + n > p->cap) {
        i32 cap = at + n + TL_PEAK_CHUNK;
        u8 *grown = (u8 *)realloc(p->v, cap);
        if (!grown) return;
        p->v = grown, p->cap = cap;
    }
    if (at > count) memset(p->v + count, 0, at - count);
    memcpy(p->v + at, v, n);
    p->count = at + n > count ? at + n : count;
}

// Adds peaks [at, at + n) to a summary
static void tl_peak_sum_add(TlPeakSum *p, const u8 *v, i32 n, i32 at)
{
    if (at + n > p->cap) {
        i32 cap = at + n + TL_PEAK_CHUNK, was1 = p->cap ? p->cap / TL_PEAK_COARSE + 1 : 0;
        i32 was2 = p->cap ? p->cap / TL_PEAK_COARSE2 + 1 : 0;
        u8 *c1 = (u8 *)realloc(p->c1, cap / TL_PEAK_COARSE + 1);
        if (c1) p->c1 = c1;
        u8 *c2 = (u8 *)realloc(p->c2, cap / TL_PEAK_COARSE2 + 1);
        if (c2) p->c2 = c2;
        if (!c1 || !c2) return;
        memset(p->c1 + was1, 0, cap / TL_PEAK_COARSE + 1 - was1);
        memset(p->c2 + was2, 0, cap / TL_PEAK_COARSE2 + 1 - was2);
        p->cap = cap;
    }
    for (i32 i = 0; i < n; i++) {
        i32 j = at + i;
        if (v[i] > p->c1[j / TL_PEAK_COARSE]) p->c1[j / TL_PEAK_COARSE] = v[i];
        if (v[i] > p->c2[j / TL_PEAK_COARSE2]) p->c2[j / TL_PEAK_COARSE2] = v[i];
    }
    if (at + n > p->count) p->count = at + n;
}

// Stream `st`'s summary, asked for when it hasn't been yet (64 streams a frame at most) and again each second while
// it grows. 0 when it hasn't been asked for yet.
static const TlPeakSum *tl_peak_sum(i32 st, bool growing)
{
    if (st >= g_tl_sum_count) return 0;
    TlPeakSum *p = &g_tl_sums[st];
    u64 tick = GetTickCount64();
    if (p->read_tick && (!growing || tick - p->read_tick < TL_GROW_READ_MS)) return p;
    if (!p->read_tick && g_tl_sum_reads++ >= 64) {
        ui_wake(2);
        return 0;
    }
    if (tl_peaks_ask(p->dir, p->count, TL_ASK_SUM)) p->read_tick = tick;
    else ui_wake(2);
    return p;
}

// Chunks built for streams that had none ease in over TL_WAVE_GROW_MS as they arrive, the waveform's height
// growing from the lane's floor; what was there before shows at once.
static const f64 TL_WAVE_GROW_MS = 120;
static struct {
    char dir[128];
    i32  chunk;
    f64  t0; // when it arrived (now_us, in ms); 0 = a free slot
} g_tl_grow[16];

static void tl_wave_arrived(const char *dir, i32 chunk)
{
    f64 now = (now_us() / 1000.0);
    i32 slot = 0;
    for (i32 i = 0; i < COUNT(g_tl_grow); i++) {
        if (g_tl_grow[i].t0 && g_tl_grow[i].chunk == chunk && !strcmp(g_tl_grow[i].dir, dir)) return; // growing
        if (g_tl_grow[i].t0 < g_tl_grow[slot].t0) slot = i;
    }
    str_set(g_tl_grow[slot].dir, dir);
    g_tl_grow[slot].chunk = chunk;
    g_tl_grow[slot].t0 = now;
    ui_wake(2);
}

// Whether any chunk of stream `dir` is growing in
static bool tl_wave_growing(const char *dir)
{
    f64 now = (now_us() / 1000.0);
    for (auto &g : g_tl_grow) {
        if (!g.t0) continue;
        if (now - g.t0 >= TL_WAVE_GROW_MS) {
            g.t0 = 0;
            continue;
        }
        if (!strcmp(g.dir, dir)) return true;
    }
    return false;
}

// How much of its height chunk `chunk` of stream `dir` has grown to, 0..1 (ease out)
static f32 tl_wave_grow(const char *dir, i32 chunk)
{
    for (const auto &g : g_tl_grow) {
        if (!g.t0 || g.chunk != chunk || strcmp(g.dir, dir)) continue;
        f64 u = ((now_us() / 1000.0) - g.t0) / TL_WAVE_GROW_MS;
        if (u >= 1) return 1;
        ui_wake(2);
        f64 r = 1 - u;
        return (f32)(1 - r * r * r);
    }
    return 1;
}

// What the peaks thread has read, into the caches still waiting for it
static void tl_peaks_take()
{
    struct Got { char dir[128]; i32 from, n, chunk, level; i64 per_us; TlAskKind kind; bool patch; u8 *bytes; };
    static Got got[COUNT(g_tl_peak_io.asks)];
    i32 count = 0;
    AcquireSRWLockExclusive(&g_tl_peak_io.lock);
    for (TlPeakAsk &a : g_tl_peak_io.asks) {
        if (!a.used || !a.done) continue;
        if (a.gen == g_tl_peak_io.gen && a.bytes) {
            Got &g = got[count++];
            str_set(g.dir, a.dir);
            g.from = a.from;
            g.n = a.n;
            g.kind = a.kind;
            g.chunk = a.chunk;
            g.level = a.level;
            g.per_us = a.per_us;
            g.patch = a.patch;
            g.bytes = a.bytes;
        } else {
            free(a.bytes);
        }
        a.used = false;
    }
    ReleaseSRWLockExclusive(&g_tl_peak_io.lock);
    for (i32 k = 0; k < count; k++) {
        const Got &g = got[k];
        if (g.patch) { // a chunk built since: it eases in where it's drawn
            i32 at = g.chunk * TL_PEAK_CHUNK;
            if (g.kind == TL_ASK_SUM) {
                for (i32 i = 0; i < g_tl_sum_count; i++)
                    if (g_tl_sums[i].read_tick && !strcmp(g_tl_sums[i].dir, g.dir))
                        tl_peak_sum_add(&g_tl_sums[i], g.bytes, g.n, at);
            } else {
                for (TlPeaks &q : g_tl_peaks)
                    if (q.read_tick && q.dir[0] && !strcmp(q.dir, g.dir)) tl_peaks_put(&q, g.bytes, g.n, at);
            }
            tl_wave_arrived(g.dir, g.chunk);
        } else if (g.kind == TL_ASK_SUM) {
            for (i32 i = 0; i < g_tl_sum_count; i++)
                if (g_tl_sums[i].count == g.from && !strcmp(g_tl_sums[i].dir, g.dir))
                    tl_peak_sum_add(&g_tl_sums[i], g.bytes, g.n, g.from);
        } else if (g.kind == TL_ASK_FINE) {
            for (TlFine &q : g_tl_fine)
                if (q.count == g.from && q.chunk == g.chunk && q.level == g.level && q.dir[0] && !strcmp(q.dir, g.dir))
                    tl_fine_add(&q, g.bytes, g.n, g.from, g.per_us);
        } else {
            for (TlPeaks &q : g_tl_peaks)
                if (q.count == g.from && q.dir[0] && !strcmp(q.dir, g.dir)) tl_peaks_add(&q, g.bytes, g.n, g.from);
        }
        free(g.bytes);
    }
    if (count) ui_wake(2);
}

// The loudest of a summary's peaks from a to z (wall clock), 0..1 as drawn: from the coarser copy when that still
// gives a few values. A coarse value counts in the span its first peak is in, so each lands in one pixel column.
static f32 tl_peak_sum_in(const TlPeakSum &p, i64 start_us, i64 a, i64 z)
{
    i64 i0 = (a - start_us) / TL_PEAK_US, i1 = (z - start_us) / TL_PEAK_US;
    if (i0 < 0) i0 = 0;
    if (i1 <= i0) i1 = i0 + 1; // narrower than a peak: the one it's in
    if (i1 > p.count) i1 = p.count;
    if (i1 <= i0) return 0;
    i64 step = i1 - i0 > 2 * TL_PEAK_COARSE2 ? TL_PEAK_COARSE2 : TL_PEAK_COARSE;
    const u8 *v = step == TL_PEAK_COARSE2 ? p.c2 : p.c1;
    i64 k = (i0 + step - 1) / step;
    if (k * step >= i1) k = i0 / step; // none starts in it: the one it's in
    u8 m = 0;
    for (; k * step < i1; k++) m = v[k] > m ? v[k] : m;
    return m / 255.f;
}

static void tl_peak_sums_free()
{
    for (i32 i = 0; i < g_tl_sum_count; i++) {
        free(g_tl_sums[i].c1);
        free(g_tl_sums[i].c2);
    }
    free(g_tl_sums);
    g_tl_sums = 0;
    g_tl_sum_count = 0;
}

// A new index's summaries: the ones its streams had in the last index are carried over (by folder), the rest start
// unread
static void tl_peak_sums_take(const BufferIdx &b)
{
    TlPeakSum *sums = (TlPeakSum *)calloc(b.stream_count ? b.stream_count : 1, sizeof *sums);
    if (!sums) return;
    i32 slots = 16; // the old ones by their folder's hash, in a table at least twice their number
    while (slots < 2 * g_tl_sum_count) slots *= 2;
    i32 *table = (i32 *)malloc(slots * sizeof *table);
    for (i32 k = 0; table && k < slots; k++) table[k] = -1;
    for (i32 i = 0; table && i < g_tl_sum_count; i++) {
        i32 k = (i32)(fnv64(g_tl_sums[i].dir, strlen(g_tl_sums[i].dir)) & (slots - 1));
        while (table[k] >= 0) k = (k + 1) & (slots - 1);
        table[k] = i;
    }
    for (i32 st = 0; st < b.stream_count; st++) {
        const char *dir = b.streams[st].dir;
        if (table) {
            for (i32 k = (i32)(fnv64(dir, strlen(dir)) & (slots - 1)); table[k] >= 0; k = (k + 1) & (slots - 1)) {
                TlPeakSum &old = g_tl_sums[table[k]];
                if (old.dir[0] && !strcmp(old.dir, dir)) {
                    sums[st] = old;
                    old = {};
                    break;
                }
            }
        }
        if (!sums[st].dir[0]) str_set(sums[st].dir, dir);
    }
    free(table);
    tl_peak_sums_free();
    g_tl_sums = sums;
    g_tl_sum_count = b.stream_count;
}

// Waveform chunks a stream lacks (footage recorded without them) are built from its sound, a_<n>.mka, on a thread
// of its own at low priority while the Timeline is shown: the streams in view first, then the rest, each newest
// chunk first. A chunk whose last segment may still be written (the newest of a stream being recorded) waits until
// it isn't. A stream found whole isn't looked at again until Rekodr starts, one being recorded each 30 s. The
// caches of a stream that got a chunk are read again.
enum { TL_WAVE_STREAMS = 2048, TL_WAVE_BUILT = 64 };
static const i64 TL_AUDIO_SEG_FRAMES = 10 * AUDIO_RATE; // a sound segment: 10 s

struct TlWaveStream {
    char dir[128];
    i64  start_us;
    bool open;    // being recorded
    bool in_view;
};
static struct {
    SRWLOCK            lock;
    CONDITION_VARIABLE wake;
    HANDLE             thread;
    Path               buffer;
    TlWaveStream       want[TL_WAVE_STREAMS]; // the main thread's latest list, in the order to look
    i32                want_n;
    i64                view_a, view_z;
    i32                wave_ms;
    bool               fresh;                 // the list changed since the thread took it
    char               built[TL_WAVE_BUILT][128]; // streams that got a chunk, for the main thread...
    i32                built_chunk[TL_WAVE_BUILT]; // ...and which
    i32                built_n;
} g_tl_wavew;

// The worker's own record of each stream looked at
struct TlWaveSeen {
    char dir[128];
    u64  tick;  // when last looked at
    bool whole; // every chunk it can have is there
};

// A stream's sound segments decoded one after another through one decoder, as a save reads them: a file decoded
// on its own starts cold, and its first milliseconds come out louder than the sound was.
struct TlWaveDec {
    AVCodecContext *dec;
    AVPacket       *pkt;
    AVFrame        *fr;
    i64             pos;   // the stream's sample the next one decoded is
    i64             base;  // the chunk's first sample
    i64             per;   // samples a value
    f32            *peak;  // each value's loudest sample so far
    i64             cap;   // values in a chunk
    i64             end;   // values reached
};

static void tl_wave_dec_take(TlWaveDec *d)
{
    while (avcodec_receive_frame(d->dec, d->fr) >= 0) {
        const AVFrame *x = d->fr;
        i32 ch = x->ch_layout.nb_channels;
        bool planar = av_sample_fmt_is_planar((AVSampleFormat)x->format);
        bool flt = x->format == AV_SAMPLE_FMT_FLT || x->format == AV_SAMPLE_FMT_FLTP;
        for (i32 i = 0; flt && i < x->nb_samples; i++) {
            i64 v = (d->pos + i - d->base) / d->per;
            if (d->pos + i < d->base || v >= d->cap) continue;
            f32 m = 0;
            for (i32 k = 0; k < ch && k < 2; k++) {
                f32 s = fabsf(planar ? ((const f32 *)x->extended_data[k])[i] : ((const f32 *)x->data[0])[i * ch + k]);
                m = s > m ? s : m;
            }
            if (m > d->peak[v]) d->peak[v] = m;
            if (v + 1 > d->end) d->end = v + 1;
        }
        d->pos += x->nb_samples;
        av_frame_unref(d->fr);
    }
}

// Decodes segment `path` on from where the last one ended. With `at` >= 0 the decoder starts afresh there (the
// stream's sample of the file's first one): nothing before it was decoded, or the file before is missing.
static void tl_wave_dec_file(TlWaveDec *d, const Path &path, i64 at)
{
    char p[MAX_PATH * 3];
    wide_to_utf8(path.s, p, sizeof p);
    AVFormatContext *f = 0;
    if (avformat_open_input(&f, p, 0, 0) < 0) return;
    i32 as = avformat_find_stream_info(f, 0) >= 0 ? av_find_best_stream(f, AVMEDIA_TYPE_AUDIO, -1, -1, 0, 0) : -1;
    if (as >= 0 && !d->dec) {
        const AVCodec *c = avcodec_find_decoder(f->streams[as]->codecpar->codec_id);
        d->dec = c ? avcodec_alloc_context3(c) : 0;
        AVDictionary *opts = 0;
        av_dict_set(&opts, "flags2", "+skip_manual", 0); // the priming is placed, not skipped (opus_seg_first_us)
        if (d->dec && (avcodec_parameters_to_context(d->dec, f->streams[as]->codecpar) < 0 ||
                       avcodec_open2(d->dec, c, &opts) < 0))
            avcodec_free_context(&d->dec);
        av_dict_free(&opts);
    }
    if (as >= 0 && d->dec) {
        if (at >= 0) {
            avcodec_flush_buffers(d->dec);
            d->pos = at;
        }
        while (av_read_frame(f, d->pkt) >= 0) {
            if (d->pkt->stream_index == as && avcodec_send_packet(d->dec, d->pkt) >= 0) tl_wave_dec_take(d);
            av_packet_unref(d->pkt);
        }
    }
    avformat_close_input(&f);
}

// The stream's sample where segment `num`'s first decoded one plays, from where list.csv says it starts (`listed`,
// in us; -1 when it isn't listed: 10 s a segment)
static i64 tl_wave_seg_at(i32 num, i64 listed)
{
    if (listed < 0) listed = num * TL_AUDIO_SEG_FRAMES * 1000000 / AUDIO_RATE;
    return opus_seg_first_us(listed) * AUDIO_RATE / 1000000;
}

// Builds stream `dir`'s chunk k from its sound segments `nums` (n of them, in order, all in the chunk; listed[num]
// where list.csv starts each, -1 unknown), finished: its levels and header as wave_chunk_close leaves them. The
// segment before the chunk is decoded first when it's there, so the chunk's first one doesn't start cold. Written
// under another name, then put in place.
static bool tl_wave_build(const Path &dir, i64 start_us, i64 k, const i32 *nums, i32 n, i32 ms, const i64 *listed)
{
    TlWaveDec d = {};
    d.per = AUDIO_RATE / 1000 * ms;
    d.cap = wave_buf_values(ms);
    d.base = k * WAVE_CHUNK_SEGS * TL_AUDIO_SEG_FRAMES;
    i64 size[WAVE_MAX_LEVELS], at[WAVE_MAX_LEVELS], bytes;
    i32 levels = wave_layout(d.cap, size, at, &bytes);
    u8 *t = (u8 *)calloc((size_t)bytes, 1);
    d.peak = (f32 *)calloc((size_t)d.cap, sizeof(f32));
    d.pkt = av_packet_alloc();
    d.fr = av_frame_alloc();
    bool ok = t && d.peak && d.pkt && d.fr && n > 0;
    auto seg = [&](i32 num) {
        wchar_t name[32];
        swprintf(name, COUNT(name), L"a_%05d.mka", num);
        return path_join(dir, name);
    };
    i32 prev = -1;
    if (ok && nums[0] > 0 && path_exists(seg(nums[0] - 1).s)) {
        tl_wave_dec_file(&d, seg(nums[0] - 1), tl_wave_seg_at(nums[0] - 1, listed[nums[0] - 1]));
        prev = nums[0] - 1;
    }
    for (i32 i = 0; ok && i < n; i++) {
        tl_wave_dec_file(&d, seg(nums[i]), prev == nums[i] - 1 ? -1 : tl_wave_seg_at(nums[i], listed[nums[i]]));
        prev = nums[i];
    }
    if (ok && d.dec && avcodec_send_packet(d.dec, 0) >= 0) tl_wave_dec_take(&d);
    ok = ok && d.end > 0;
    if (ok) {
        for (i64 v = 0; v < d.end; v++) t[v] = (u8)(sqrtf(d.peak[v] > 1 ? 1 : d.peak[v]) * 255 + 0.5f);
        levels = wave_layout(d.end, size, at, &bytes); // the finest stays where it is; the levels above go after it
        wave_build_levels(t, size, at, levels);
        Path part = path_join(dir, L"w_build.part");
        HANDLE h = CreateFileW(part.s, GENERIC_READ | GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
        ok = h != INVALID_HANDLE_VALUE;
        if (ok) {
            ok = wave_head_write(h, ms, 1, levels, start_us + k * WAVE_BUF_CHUNK_US, d.end) &&
                 wave_file_io(h, true, sizeof(WaveHead), t, bytes);
            CloseHandle(h);
        }
        // Never over a chunk that appeared meanwhile (one being recorded)
        ok = ok && MoveFileExW(part.s, wave_chunk_path(dir, k).s, 0);
        if (!ok) DeleteFileW(part.s);
    }
    avcodec_free_context(&d.dec);
    av_frame_free(&d.fr);
    av_packet_free(&d.pkt);
    free(d.peak);
    free(t);
    return ok;
}

// One stream looked at: builds its newest missing chunk, those in [view_a, view_z) first with `view`. True when
// it built one (*built, which); *whole when it has every chunk it can have.
static bool tl_wave_stream(const Path &buffer, const TlWaveStream &w, bool view, i64 view_a, i64 view_z, i32 ms,
                           bool *whole, i64 *built = 0)
{
    *whole = false;
    Path dir = tl_stream_dir(buffer, w.dir);
    static i32 nums[1 << 16];
    static u8 has_chunk[(1 << 16) / WAVE_CHUNK_SEGS + 1];
    i32 n = 0, newest = -1;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(path_join(dir, L"a_*.mka").s, &fd);
    if (f == INVALID_HANDLE_VALUE) return false;
    do {
        i32 num = _wtoi(fd.cFileName + 2);
        if (num >= 0 && num < COUNT(nums) && n < COUNT(nums)) nums[n++] = num, newest = num > newest ? num : newest;
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    // Where list.csv starts each segment ("a_00012.mka,120.001000,130.001000")
    static i64 listed[1 << 16];
    for (i64 &l : listed) l = -1;
    i64 len = 0;
    char *list = read_file(path_join(dir, L"list.csv").s, &len);
    for (char *line = list; line && *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        i32 num = -1;
        f64 from = 0;
        if (sscanf(line, "a_%d.mka,%lf", &num, &from) == 2 && num >= 0 && num < COUNT(listed))
            listed[num] = (i64)llround(from * 1000000);
        line = next;
    }
    free(list);
    memset(has_chunk, 0, sizeof has_chunk);
    f = FindFirstFileW(path_join(dir, L"w_*.wave").s, &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            i64 k = _wtoi64(fd.cFileName + 2);
            if (k >= 0 && k < COUNT(has_chunk)) has_chunk[k] = 1;
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    i64 last_k = newest < 0 ? -1 : newest / WAVE_CHUNK_SEGS;
    i64 pick = -1;
    bool missing = false;
    for (i64 k = last_k; k >= 0; k--) {
        if (has_chunk[k] || (w.open && k == last_k)) continue;
        bool any = false;
        for (i32 i = 0; i < n && !any; i++) any = nums[i] / WAVE_CHUNK_SEGS == k;
        if (!any) continue;
        missing = true;
        i64 a = w.start_us + k * WAVE_BUF_CHUNK_US, z = a + WAVE_BUF_CHUNK_US;
        if (view && (z <= view_a || a >= view_z)) continue;
        pick = k;
        break;
    }
    *whole = !missing && !w.open;
    if (pick < 0) return false;
    static i32 in[WAVE_CHUNK_SEGS];
    i32 m = 0;
    for (i32 i = 0; i < n && m < WAVE_CHUNK_SEGS; i++)
        if (nums[i] / WAVE_CHUNK_SEGS == pick) in[m++] = nums[i];
    for (i32 i = 1; i < m; i++) // in order: they're decoded one after another
        for (i32 j = i; j > 0 && in[j] < in[j - 1]; j--) {
            i32 x = in[j];
            in[j] = in[j - 1], in[j - 1] = x;
        }
    if (built) *built = pick;
    return tl_wave_build(dir, w.start_us, pick, in, m, ms, listed);
}

static DWORD WINAPI tl_wave_thread(void *)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    static TlWaveStream list[TL_WAVE_STREAMS];
    static TlWaveSeen seen[TL_WAVE_STREAMS];
    static Path buffer;
    i32 seen_n = 0;
    for (;;) {
        AcquireSRWLockExclusive(&g_tl_wavew.lock);
        if (!g_tl_wavew.fresh) SleepConditionVariableSRW(&g_tl_wavew.wake, &g_tl_wavew.lock, 30000, 0);
        g_tl_wavew.fresh = false;
        i32 n = g_tl_wavew.want_n;
        memcpy(list, g_tl_wavew.want, sizeof list[0] * n);
        i64 va = g_tl_wavew.view_a, vz = g_tl_wavew.view_z;
        i32 ms = g_tl_wavew.wave_ms;
        if (_wcsicmp(buffer.s, g_tl_wavew.buffer.s)) buffer = g_tl_wavew.buffer, seen_n = 0;
        ReleaseSRWLockExclusive(&g_tl_wavew.lock);
        // In view first, then the rest; a chunk at a time, so a new list is taken up soon
        bool built = false;
        for (i32 pass = 0; pass < 2 && !built; pass++)
            for (i32 i = 0; i < n && !built; i++) {
                const TlWaveStream &w = list[i];
                if (pass == 0 && !w.in_view) continue;
                TlWaveSeen *s = 0;
                for (i32 j = 0; j < seen_n && !s; j++)
                    if (!strcmp(seen[j].dir, w.dir)) s = &seen[j];
                if (!s && seen_n < COUNT(seen)) s = &seen[seen_n++], *s = {}, str_set(s->dir, w.dir);
                u64 now = GetTickCount64();
                if (s && (s->whole || (s->tick && pass == 1 && now - s->tick < 30000))) continue;
                bool whole = false;
                i64 chunk = -1;
                built = tl_wave_stream(buffer, w, pass == 0, va, vz, ms, &whole, &chunk);
                if (s && pass == 1) s->tick = now, s->whole = whole;
                if (!built) continue;
                if (s) s->tick = 0; // more of it, maybe
                AcquireSRWLockExclusive(&g_tl_wavew.lock);
                if (g_tl_wavew.built_n < TL_WAVE_BUILT) {
                    g_tl_wavew.built_chunk[g_tl_wavew.built_n] = (i32)chunk;
                    str_set(g_tl_wavew.built[g_tl_wavew.built_n++], w.dir);
                }
                g_tl_wavew.fresh = true; // look again at once
                ReleaseSRWLockExclusive(&g_tl_wavew.lock);
                Event e = {};
                e.kind = EV_TIMELINE;
                e.a = TL_EV_WAVES;
                event_post(e);
            }
    }
}

// The streams of the index drawn, for the worker: those reaching into the view first, each set newest first. Sent
// when the index or the view's place changed, at most twice a second.
static void tl_waves_want(const BufferIdx &b, const Path &buffer, i64 view_a, i64 view_z, i64 now)
{
    static const BufferIdx *sent_b;
    static i64 sent_a, sent_z;
    static u64 sent_tick;
    u64 tick = GetTickCount64();
    if (&b == sent_b && sent_a == view_a && sent_z == view_z && tick - sent_tick < 30000) return;
    if (tick - sent_tick < 500) return;
    sent_b = &b, sent_a = view_a, sent_z = view_z, sent_tick = tick;
    if (!g_tl_wavew.thread) {
        InitializeSRWLock(&g_tl_wavew.lock);
        InitializeConditionVariable(&g_tl_wavew.wake);
    }
    AcquireSRWLockExclusive(&g_tl_wavew.lock);
    i32 n = 0;
    for (i32 pass = 0; pass < 2; pass++)
        for (i32 st = b.stream_count - 1; st >= 0 && n < TL_WAVE_STREAMS; st--) {
            const AudioStreamInfo &info = b.streams[st];
            if (!info.seg_count) continue;
            const AudioSeg &last = b.audio_segs[info.first_seg + info.seg_count - 1];
            i64 end = last.open ? now : last.end_us;
            bool in_view = end > view_a && info.start_us < view_z;
            if (in_view != (pass == 0)) continue;
            TlWaveStream &w = g_tl_wavew.want[n++];
            str_set(w.dir, info.dir);
            w.start_us = info.start_us;
            w.open = last.open;
            w.in_view = in_view;
        }
    g_tl_wavew.want_n = n;
    g_tl_wavew.view_a = view_a;
    g_tl_wavew.view_z = view_z;
    g_tl_wavew.wave_ms = wave_ms_valid(g_app.config.wave_ms);
    g_tl_wavew.buffer = buffer;
    g_tl_wavew.fresh = true;
    WakeConditionVariable(&g_tl_wavew.wake);
    ReleaseSRWLockExclusive(&g_tl_wavew.lock);
    if (!g_tl_wavew.thread) g_tl_wavew.thread = thread_start(tl_wave_thread, 0);
}

// Streams that got a chunk: their waveforms are read again, from the start
// A built chunk's peaks are read into the waveform caches that have the stream, over what's there (silence, as the
// chunk wasn't): nothing already shown is dropped, so nothing blinks. Its finer levels are read when drawn.
static void tl_waves_take()
{
    char built[TL_WAVE_BUILT][128];
    i32 chunks[TL_WAVE_BUILT];
    i32 n = 0;
    AcquireSRWLockExclusive(&g_tl_wavew.lock);
    n = g_tl_wavew.built_n;
    memcpy(built, g_tl_wavew.built, sizeof built[0] * n);
    memcpy(chunks, g_tl_wavew.built_chunk, sizeof chunks[0] * n);
    g_tl_wavew.built_n = 0;
    ReleaseSRWLockExclusive(&g_tl_wavew.lock);
    for (i32 i = 0; i < n; i++) {
        for (TlFine &q : g_tl_fine)
            if (q.dir[0] && q.chunk == chunks[i] && !strcmp(q.dir, built[i])) free(q.v), q = {};
        bool peaks = false, sum = false;
        for (TlPeaks &q : g_tl_peaks) peaks |= q.read_tick && q.dir[0] && !strcmp(q.dir, built[i]);
        for (i32 k = 0; k < g_tl_sum_count; k++) sum |= g_tl_sums[k].read_tick && !strcmp(g_tl_sums[k].dir, built[i]);
        if (peaks) tl_peaks_ask(built[i], 0, TL_ASK_PEAKS, chunks[i], 0, true);
        if (sum) tl_peaks_ask(built[i], 0, TL_ASK_SUM, chunks[i], 0, true);
        if (!peaks && !sum) tl_wave_arrived(built[i], chunks[i]);
    }
    if (n) ui_wake(2);
}

// Footage was deleted (erase.cpp, which makes the next buffer read a whole one): the frames and waveforms are read
// again.
static void timeline_on_erase(const Event &e)
{
    Timeline &tl = g_app.timeline;
    g_tl_peak_io.gen++;
    tl_frames_drop();
    for (TlPeaks &q : g_tl_peaks) {
        free(q.v);
        q = {};
    }
    for (TlFine &q : g_tl_fine) {
        free(q.v);
        q = {};
    }
    for (i32 i = 0; i < g_tl_sum_count; i++) { // read again from the start
        free(g_tl_sums[i].c1);
        free(g_tl_sums[i].c2);
        g_tl_sums[i].c1 = g_tl_sums[i].c2 = 0;
        g_tl_sums[i].count = g_tl_sums[i].cap = 0;
        g_tl_sums[i].read_tick = 0;
    }
    if (tl.idx) tl_ask_index();
    if (e.b && tl.erase_step == TL_ERASE_RUNNING) tl.erase_step = e.a ? TL_ERASE_LEFT : TL_ERASE_DONE;
    ui_wake(2);
}

// The loudest of a stream's peaks from a to z (wall clock), 0..1 as drawn
static f32 tl_peak_in(const TlPeaks &p, i64 start_us, i64 a, i64 z)
{
    i64 i0 = (a - start_us) / TL_PEAK_US, i1 = (z - start_us) / TL_PEAK_US + 1;
    if (i0 < 0) i0 = 0;
    if (i1 > p.count) i1 = p.count;
    u8 m = 0;
    for (i64 i = i0; i < i1; i++) m = p.v[i] > m ? p.v[i] : m;
    return m / 255.f;
}

// ---------------------------------------------------------------------------------------------------------------
// Data rows: the layers switched on in timeline_show, a band each between the video and the sound. A Value is a
// line over its range whose colour follows the value, each pixel column its highest, with spikes drawn thicker and
// a dot at each peak. Spans and Text are named stretches, one colour per name. Input layers aren't drawn.

struct TlData {
    Layer   heads[LAYER_MAX]; // the rows, in the order registered
    i32     count;
    LayerSet set;             // a slice of the view, taken again as it moves
    i64     from, to;
    u64     at_ms;
};
static TlData g_tl_data;

// What was made from the index for drawing (runs, waveforms, data rows): let go with the index, or when another
// folder's is coming, so nothing of the old one is drawn
static void tl_drawn_free()
{
    free(g_tl_foot);
    free(g_tl_snd);
    free(g_tl_snd_first);
    g_tl_foot = g_tl_snd = 0;
    g_tl_snd_first = 0;
    free(g_tl_seg_col);
    free(g_tl_seg_avg);
    free(g_tl_seg_num);
    g_tl_seg_col = g_tl_seg_avg = 0;
    g_tl_seg_num = 0;
    g_tl_foot_count = g_tl_snd_streams = 0;
    g_tl_peak_io.gen++; // reads under way are dropped
    for (TlPeaks &q : g_tl_peaks) {
        free(q.v);
        q = {};
    }
    tl_peak_sums_free();
    layer_set_free(&g_tl_data.set);
    g_tl_data.at_ms = 0;
}

// A layer's row: switched on in timeline_show, and Activity only while it's recorded (Options), whatever older
// footage holds
static bool tl_data_shown(const Config &cfg, const Layer &l)
{
    if (!strcmp(l.name, BUSY_LAYER) && !cfg.input_busy) return false;
    return l.kind != LAYER_INPUT && word_list_has(cfg.timeline_show, l.name);
}

// The rows to draw now
static void tl_data_rows(const Config &cfg)
{
    Layer all[LAYER_MAX];
    i32 n = layers_heads(all, LAYER_MAX);
    g_tl_data.count = 0;
    for (i32 i = 0; i < n; i++)
        if (tl_data_shown(cfg, all[i])) g_tl_data.heads[g_tl_data.count++] = all[i];
}

// The view's samples, sliced again when the view has moved a little or half a second has gone by
static void tl_data_slice(i64 from, i64 to)
{
    TlData &d = g_tl_data;
    u64 ms = GetTickCount64();
    i64 slack = (to - from) / 200;
    if (d.at_ms && ms - d.at_ms < 500 && llabs(from - d.from) <= slack && llabs(to - d.to) <= slack) return;
    layer_set_free(&d.set);
    layers_slice(from, to, &d.set);
    d.from = from, d.to = to, d.at_ms = ms;
}

static const Layer *tl_data_layer(const char *name)
{
    for (i32 k = 0; k < g_tl_data.set.count; k++)
        if (!strcmp(g_tl_data.set.layers[k].name, name)) return &g_tl_data.set.layers[k];
    return 0;
}

// The value line's colour at `f` (0-1 of the range): grey, blue, green, yellow, orange, red
static u32 tl_value_colour(f64 f)
{
    static const f32 at[] = {0, 0.22f, 0.42f, 0.6f, 0.78f, 1};
    static const u8 rgb[][3] = {{150, 160, 168}, {60, 130, 230}, {60, 190, 90}, {240, 200, 40}, {245, 130, 30}, {232, 32, 20}};
    f32 v = (f32)ImClamp(f, 0.0, 1.0);
    i32 k = 0;
    while (k < 4 && v > at[k + 1]) k++;
    f32 u = (v - at[k]) / (at[k + 1] - at[k]);
    u32 out = 0;
    for (i32 ch = 0; ch < 3; ch++) out = out << 8 | (u32)(rgb[k][ch] + (rgb[k + 1][ch] - rgb[k][ch]) * u + 0.5f);
    return out;
}

// A Value's line in the band [y, y + h). Returns the value under `mouse_x` in `*hover` (NAN when none there).
// `open_end`: now while recording into this buffer (the line stops there), else 0.
static void tl_draw_value(const TlCanvas &c, const Layer &l, f32 y, f32 h, f32 s, f32 mouse_x, i64 open_end,
                          f64 *hover)
{
    *hover = NAN;
    if (!l.count) return;
    f64 lo, hi;
    layer_range(l, &lo, &hi);
    const i64 held = 5 * TL_SEC; // a column with no sample of its own shows the last one this long
    f32 wstep = floorf(2 * s) > 1 ? floorf(2 * s) : 1;
    i32 columns = (i32)((c.x1 - c.x0) / wstep) + 1;
    if (columns > 2048) columns = 2048;
    static f32 col_v[2048];
    i32 i = 0;
    for (i32 k = 0; k < columns; k++) {
        i64 a = tl_t(c, c.x0 + k * wstep), z = tl_t(c, c.x0 + (k + 1) * wstep);
        f32 most = NAN;
        while (i < l.count && l.s[i].t_us < a) i++;
        for (i32 j = i; j < l.count && l.s[j].t_us < z; j++)
            if (isnan(most) || l.s[j].value > most) most = (f32)l.s[j].value;
        if (isnan(most) && i > 0 && a - l.s[i - 1].t_us < held && (!open_end || a < open_end))
            most = (f32)l.s[i - 1].value;
        col_v[k] = most;
    }
    auto vy = [&](f64 v) { return y + h - 2 * s - (f32)ImClamp((v - lo) / (hi - lo), 0.0, 1.0) * (h - 4 * s); };
    LayerSpike spikes[64];
    i32 ns = layer_spikes(l, lo, hi, spikes, COUNT(spikes));
    for (i32 k = 1; k < columns; k++) {
        if (isnan(col_v[k - 1]) || isnan(col_v[k])) continue;
        f32 xa = c.x0 + (k - 1) * wstep, xb = c.x0 + k * wstep;
        i64 t = tl_t(c, xb);
        bool spike = false;
        for (i32 q = 0; q < ns && !spike; q++) spike = t >= spikes[q].a - (i64)(wstep / c.px_per_us) && t <= spikes[q].z;
        c.dl->AddLine(ImVec2(xa, vy(col_v[k - 1])), ImVec2(xb, vy(col_v[k])),
                      col32(tl_value_colour((col_v[k] - lo) / (hi - lo))), (spike ? 3 : 1.5f) * s);
        uit_lane(l.name, tl_t(c, xa), t);
    }
    // A dot at each spike's peak; dots closer than 8 px are one, at the higher
    f32 last_x = -1e9f, last_v = 0;
    i32 dots = 0;
    ImVec2 dot_p[64];
    f64 dot_v[64];
    for (i32 q = 0; q < ns; q++) {
        f32 x = tl_x(c, spikes[q].peak_us);
        if (x < c.x0 - 8 * s || x > c.x1 + 8 * s) continue;
        if (dots && x - last_x < 8 * s) {
            if (spikes[q].peak > last_v) dot_p[dots - 1] = ImVec2(x, vy(spikes[q].peak)), dot_v[dots - 1] = spikes[q].peak;
            last_v = (f32)fmax(last_v, spikes[q].peak);
            continue;
        }
        dot_p[dots] = ImVec2(x, vy(spikes[q].peak));
        dot_v[dots++] = spikes[q].peak;
        last_x = x, last_v = (f32)spikes[q].peak;
    }
    for (i32 q = 0; q < dots; q++) {
        c.dl->AddCircleFilled(dot_p[q], 3.5f * s, col32(tl_value_colour((dot_v[q] - lo) / (hi - lo))));
        c.dl->AddCircle(dot_p[q], 3.5f * s, col32(0xffffff), 0, 1.2f * s);
    }
    if (mouse_x >= c.x0 && mouse_x <= c.x1) {
        i32 k = (i32)((mouse_x - c.x0) / wstep);
        if (k >= 0 && k < columns && !isnan(col_v[k])) *hover = col_v[k];
    }
}

// The busy bar's colour for a second's value: grey when idle, warming to red as it gets busier
static u32 tl_busy_colour(f64 v)
{
    static const u8 idle[3] = {74, 79, 85}, busy[3] = {232, 32, 20};
    f64 f = ImClamp(v / BUSY_HI, 0.0, 1.0);
    u32 out = 0;
    for (i32 k = 0; k < 3; k++) out = out << 8 | (u32)(idle[k] + (busy[k] - idle[k]) * f + 0.5);
    return out;
}

// The Activity layer as a bar filling the band, each column its samples' average over it (busy_mean): zoomed in, a
// sample spans columns and each shows it; zoomed out, a column evens out the many it holds. A column with no sample
// in it (not recorded then) is left empty. While recording (`open_end` is now, else 0), the newest sample reaches on
// to now until the next comes. Returns the value under `mouse_x` in `*hover` (NAN when none there).
static void tl_draw_busy(const TlCanvas &c, const Layer &l, f32 y, f32 h, f32 s, f32 mouse_x, i64 open_end,
                         f64 *hover)
{
    *hover = NAN;
    f32 wstep = floorf(2 * s) > 1 ? floorf(2 * s) : 1, in = h > 12 * s ? 2 * s : 1 * s;
    i64 last_end = l.count ? busy_sample_end(l.s, l.count, l.count - 1) : 0;
    bool reach = open_end && l.count && open_end > last_end && open_end - last_end <= BUSY_SAMPLE_MAX_US;
    i32 i = 0;
    for (f32 x = c.x0; x < c.x1; x += wstep) {
        i64 xa = tl_t(c, x);
        f64 v = busy_mean(l.s, l.count, &i, xa, tl_t(c, x + wstep));
        if (isnan(v) && reach && xa >= last_end && xa < open_end) v = l.s[l.count - 1].value;
        if (isnan(v)) continue;
        c.dl->AddRectFilled(ImVec2(x, y + in), ImVec2(ImMin(x + wstep, c.x1), y + h - in), col32(tl_busy_colour(v)));
        uit_lane(BUSY_LABEL, xa, reach && xa < open_end && tl_t(c, x + wstep) > open_end ? open_end
                                                                                        : tl_t(c, ImMin(x + wstep, c.x1)));
        if (mouse_x >= x && mouse_x < x + wstep) *hover = v;
    }
}

// The stretches of a Spans or Text layer in view. Spans switches under LAYER_STEADY_US are left out. Drawn, they
// are gathered into columns (col_us, LayerRunLod); listed, every one is.
static i32 tl_data_runs(const Layer &l, const TlCanvas &c, i64 open_end, i64 col_us, LayerRun *out, i32 cap)
{
    return layer_steady_runs(l, c.start, c.start + c.span, open_end, l.kind == LAYER_SPANS ? LAYER_STEADY_US : 0,
                             col_us, out, cap);
}

// An app's bar, solid, in its icon's colour. Every app's bar on the Game row and the Front window layer sits at one
// OKLab lightness, well under the waveforms'; each keeps its icon's hue, its chroma held between TL_APP_CHROMA_MIN
// and _MAX so a vivid icon still reads as its colour and none glows. An icon with less chroma than
// TL_APP_GREY_BELOW, or none, gives a neutral grey at the same lightness.
static const f64 TL_APP_L = 0.54;
static const f64 TL_APP_CHROMA_MIN = 0.07, TL_APP_CHROMA_MAX = 0.15, TL_APP_GREY_BELOW = 0.035;
static const f64 TL_APP_HOVER_L = 0.05; // a hovered Front window block, this much lighter

// OKLab lightness L and hue (a unit vector a, b) at chroma ch, the chroma given up until the screen can show it
static u32 tl_app_rgb(f64 L, f64 a, f64 b, f64 ch)
{
    u32 rgb = 0x808080;
    for (; ch > 0.001; ch *= 0.98)
        if (oklab_rgb(L, ch * a, ch * b, &rgb)) return rgb;
    oklab_rgb(L, 0, 0, &rgb);
    u32 v = rgb >> 8 & 255; // a grey with its three channels equal
    return v << 16 | v << 8 | v;
}

// The bar colour for an icon's colour (icon_tint_of's tint: hue, then chroma; none for a grey icon)
static u32 tl_app_tint_rgb(const f32 *tint)
{
    if (!tint || tint[2] < TL_APP_GREY_BELOW) return tl_app_rgb(TL_APP_L, 0, 0, 0);
    return tl_app_rgb(TL_APP_L, tint[0], tint[1], ImClamp((f64)tint[2], TL_APP_CHROMA_MIN, TL_APP_CHROMA_MAX));
}

// An app's colour, from its icon: the top Game row's and the Front window layer's bars
struct TlAppColour {
    u32 rgb;
    ID3D11ShaderResourceView *icon;
    bool own; // from its icon; else a grey
};

// Under an app's icon `isz` square at `ia` on a bar in `rgb`: a soft shadow a few px wide in a dark shade of the
// bar's own colour, fading into the bar
static void tl_icon_shadow(ImDrawList *dl, ImVec2 ia, f32 isz, u32 rgb, f32 s)
{
    f64 lab[3];
    rgb_oklab(rgb, lab);
    u32 dark = 0;
    for (f64 k = 0.7; k > 0.01; k *= 0.9)
        if (oklab_rgb(0.22, lab[1] * k, lab[2] * k, &dark)) break;
    for (i32 n = 4; n >= 1; n--) {
        f32 p = n * s;
        dl->AddRectFilled(ImVec2(ia.x - p, ia.y - p), ImVec2(ia.x + isz + p, ia.y + isz + p), col32(dark, 0.1f),
                          2 * s + p);
    }
}

// An app's bar colour from its icon's colour (icon_tint_of), or a grey while its icon is grey, none or not in yet.
// The colour is made once per icon and kept in its slot. The icon is the games database's for `name`, else
// the exe's own; with `ask_db` false only a database icon already loaded is used, so nothing is fetched for an app
// that isn't a game.
static TlAppColour tl_app_colour(const char *name, const char *exe, bool ask_db = true)
{
    TlAppColour o = {};
    AppIcon *slot = 0;
    o.icon = game_db_icon(name, ask_db, 0, &slot);
    if (!o.icon && exe && exe[0]) o.icon = app_icon(exe, &slot);
    if (slot && slot->tinted && slot->tint[2] >= TL_APP_GREY_BELOW) {
        if (!slot->tint_made) {
            slot->tint_rgb = tl_app_tint_rgb(slot->tint);
            slot->tint_made = true;
        }
        o.rgb = slot->tint_rgb;
        o.own = true;
        return o;
    }
    o.rgb = tl_app_tint_rgb(0);
    return o;
}

// rgb `by` lighter in OKLab, its hue and chroma kept as far as the screen can show them
static u32 tl_app_lighter(u32 rgb, f64 by)
{
    f64 lab[3];
    rgb_oklab(rgb, lab);
    f64 ch = sqrt(lab[1] * lab[1] + lab[2] * lab[2]);
    return ch > 0 ? tl_app_rgb(lab[0] + by, lab[1] / ch, lab[2] / ch, ch) : tl_app_rgb(lab[0] + by, 0, 0, 0);
}

// The exe whose display name (audio_display_name) is `name`, from the apps in the settings; "" for none. Kept per
// name until an app is added, removed or renamed; past 256 names a name is looked up without being kept.
static const char *tl_name_exe(const char *name)
{
    struct NameExe { char name[64]; char exe[64]; };
    static NameExe known[256];
    static i32 count, frame = -1;
    static u32 apps_key;
    const Config &cf = g_app.config;
    if (frame != ImGui::GetFrameCount()) { // the apps' names, once a frame
        frame = ImGui::GetFrameCount();
        u32 h = 2166136261u ^ (u32)cf.app_count;
        for (i32 i = 0; i < cf.app_count; i++) {
            for (const char *p = cf.apps[i].exe.s; *p; p++) h = (h ^ (u8)*p) * 16777619u;
            for (const char *p = cf.apps[i].name.s; *p; p++) h = (h ^ (u8)*p) * 16777619u;
            h = (h ^ 0xff) * 16777619u;
        }
        if (h != apps_key) count = 0, apps_key = h;
    }
    for (i32 i = 0; i < count; i++)
        if (str_eq(known[i].name, name)) return known[i].exe;
    static NameExe spare;
    NameExe &k = count < COUNT(known) ? known[count++] : spare;
    str_set(k.name, name);
    k.exe[0] = 0;
    for (i32 i = 0; i < cf.app_count && !k.exe[0]; i++) {
        char shown[64];
        audio_display_name(cf, cf.apps[i].exe.s, shown, sizeof shown);
        if (!strcmp(shown, name)) str_set(k.exe, cf.apps[i].exe.s);
    }
    return k.exe;
}

// Stretches drawn as named blocks; with `apps`, each in its app's icon colour (the Front window layer). Returns the
// one under `mouse_x`, or -1.
static i32 tl_draw_runs(const TlCanvas &c, const LayerRun *runs, i32 n, f32 y, f32 h, f32 s, f32 mouse_x, i32 row,
                        bool apps = false)
{
    i32 hit = -1;
    ImGui::PushFont(g_font_small);
    for (i32 i = 0; i < n; i++) {
        f32 xa = ImMax(tl_x(c, runs[i].a), c.x0), xb = ImMin(tl_x(c, runs[i].z), c.x1);
        if (mouse_x >= xa && mouse_x < xb) hit = i;
        u32 rgb = row_named(row, runs[i].label);
        f32 alpha = hit == i ? 1.0f : 0.85f;
        if (apps) {
            TlAppColour ac = tl_app_colour(runs[i].label, tl_name_exe(runs[i].label), false);
            rgb = hit == i ? tl_app_lighter(ac.rgb, TL_APP_HOVER_L) : ac.rgb, alpha = 1;
        }
        tl_span(c, runs[i].a, runs[i].z, y, h, col32(rgb, alpha));
        text_clipped(c.dl, ImVec2(xa + 5 * s, floorf(y + (h - ImGui::GetTextLineHeight()) / 2)), xb - xa - 10 * s,
                    col32(0xffffff), runs[i].label);
    }
    ImGui::PopFont();
    return hit;
}

// A small box by the mouse: what is under it on a data row
static void tl_pin(ImDrawList *dl, ImVec2 mouse, f32 s, const char *text)
{
    ImGui::PushFont(g_font_small);
    ImVec2 ts = ImGui::CalcTextSize(text);
    ImVec2 a(mouse.x + 12 * s, mouse.y - ts.y - 14 * s), z(a.x + ts.x + 12 * s, a.y + ts.y + 8 * s);
    dl->AddRectFilled(a, z, col32(COL_PANEL2), 4 * s);
    dl->AddRect(a, z, col32(COL_LINE), 4 * s);
    dl->AddText(ImVec2(a.x + 6 * s, a.y + 4 * s), col32(COL_TEXT), text);
    ImGui::PopFont();
}

static bool marker_detail_next(const char **at, char *key, i32 key_cap, char *value, i32 value_cap); // markers.cpp
static bool marker_detail_get(const char *d, const char *key, char *out, i32 cap);                  // markers.cpp
static const i64 TL_SPAN_MAX_US = 4 * 3600 * 1000000ll; // the longest a band between paired markers is drawn

// How much a marker matters when a crowd of them shows one: a kill (any kind), then a death, then any other game
// event; 0 for one with no event icon (the player's own)
static i32 tl_mark_rank(const char *detail)
{
    if (!evi_of_marker(detail)) return 0;
    char v[32] = "";
    marker_detail_get(detail, "event", v, sizeof v);
    return !strcmp(v, "kill") || !strcmp(v, "multi") || !strcmp(v, "headshot") ? 3 : !strcmp(v, "death") ? 2 : 1;
}

// Crowds of markers on the ruler: neighbours closer than `room` (x: each marker's place, rank: its tl_mark_rank) are
// one crowd. lead[i] is the marker i's crowd shows: the one that matters most (the first of equals), i itself when
// it stands alone, or -1 when no marker in its crowd has an event icon.
static void tl_marker_crowds(const i32 *ranks, i32 n, const f32 *x, f32 room, i16 *lead)
{
    for (i32 a = 0; a < n;) {
        i32 z = a + 1;
        while (z < n && x[z] - x[z - 1] < room) z++;
        i32 best = a, rank = -1;
        for (i32 i = a; i < z; i++) {
            i32 r = ranks[i];
            if (r > rank) rank = r, best = i;
        }
        for (i32 i = a; i < z; i++) lead[i] = (i16)(z - a == 1 ? a : rank > 0 ? best : -1);
        a = z;
    }
}

// The size of a marker's icon (its radius), how far apart crowded markers must be for an icon each, and how far each
// outline of a crowd's stack sits up and to the right of the one before, at scale s
static f32 mark_icon_r(f32 s) { return 7 * s; }
static f32 mark_room(f32 s) { return 2 * mark_icon_r(s) + 3 * s; }
static f32 mark_stack_off(f32 s) { return 2 * s; }

// A marker as the Timeline's ruler draws it, standing on y `base` at x: with an event icon (an EvIcon, `stack` the
// outlines of its crowd behind it, up to 2), the icon in its colour on a tint when hot or picked; without, a diamond,
// bigger when hot or picked. A picked one is outlined. `plate` puts the panel's colour behind it, for one drawn over
// a picture. The editors draw a clip's markers on its footage with this too.
static void mark_draw(ImDrawList *dl, f32 x, f32 base, u8 icon, u32 rgb, i32 stack, bool hot, bool picked, bool plate,
                      f32 s)
{
    if (icon) {
        f32 r = mark_icon_r(s), cy = base - r - 1 * s, off = mark_stack_off(s);
        for (i32 k = stack; k >= 1; k--) {
            ImVec2 o(x + k * off, cy - k * off), h(r + 1 * s, r + 1 * s);
            dl->AddRectFilled(o - h, o + h, col32(COL_PANEL), 3 * s);
            dl->AddRect(o - h, o + h, col32(rgb, k == 1 ? 0.75f : 0.45f), 3 * s, 0, 1.2f * s);
        }
        ImVec2 c(x, cy), h(r + 1 * s, r + 1 * s);
        ImVec2 lit_a(x - r - 2 * s, cy - r - 2 * s), lit_z(x + r + 2 * s, cy + r + 1 * s); // the tint, the outline
        if (stack || plate) dl->AddRectFilled(c - h, c + h, col32(COL_PANEL), 3 * s);
        if (hot || picked) dl->AddRectFilled(lit_a, lit_z, col32(rgb, 0.2f), 3 * s);
        evi_draw(dl, (EvIcon)icon, c, 2 * r, col32(rgb), col32(COL_PANEL));
        if (picked) dl->AddRect(lit_a, lit_z, col32(COL_TEXT), 3 * s, 0, 1.5f * s);
        return;
    }
    f32 r = (hot || picked ? 5.5f : 4.5f) * s, cy = base - r - 1 * s;
    ImVec2 c(x, cy), h(r + 1 * s, r + 1 * s);
    if (plate) dl->AddRectFilled(c - h, c + h, col32(COL_PANEL), 3 * s);
    ImVec2 d[4] = {ImVec2(x, cy - r), ImVec2(x + r, cy), ImVec2(x, cy + r), ImVec2(x - r, cy)};
    dl->AddConvexPolyFilled(d, 4, col32(rgb));
    if (picked) dl->AddPolyline(d, 4, col32(COL_TEXT), ImDrawFlags_Closed, 1.5f * s);
}

// A span's band between paired markers, from xa to xb, in its start's colour, on the line markers standing on `base`
// have their diamonds on
static void mark_band(ImDrawList *dl, f32 xa, f32 xb, f32 base, u32 rgb, f32 s)
{
    f32 r = 4.5f * s, cy = base - r - 1 * s;
    if (xb - xa >= 1) dl->AddRectFilled(ImVec2(xa, cy - r), ImVec2(xb, cy + r), col32(rgb, 0.3f), r);
}

// Where a span that starts at a paired marker ends. The start's detail says span=<kind>, its end's span_end=<kind>
// (`after`: the markers after it, oldest first). With no end, it stops where the game played at its start stopped
// being played (activity), at the next start of its kind, or after TL_SPAN_MAX_US, whichever is first; one whose
// game isn't known stops only at an end. Never past `now`. False when it isn't a span or has no length.
static bool tl_marker_span(const Marker &start, const Marker *after, i32 n, const ActivityEntry *activity, i32 activity_count,
                           i64 now, i64 *end)
{
    char kind[32], k[32];
    if (!marker_detail_get(start.detail, "span", kind, sizeof kind) || !kind[0]) return false;
    i64 a = start.t_us, z = a + TL_SPAN_MAX_US;
    bool ended = false;
    for (i32 j = 0; j < n; j++) {
        if (after[j].t_us <= a) continue;
        bool fin = marker_detail_get(after[j].detail, "span_end", k, sizeof k) && !strcmp(k, kind);
        bool again = marker_detail_get(after[j].detail, "span", k, sizeof k) && !strcmp(k, kind);
        if (fin || again) {
            if (after[j].t_us < z) z = after[j].t_us, ended = fin;
            break;
        }
    }
    i64 game_end = 0;
    for (i32 g = activity_count - 1; g >= 0; g--)
        if (activity[g].us <= a) {
            if (activity[g].exe[0]) game_end = g + 1 < activity_count ? activity[g + 1].us : now;
            break;
        }
    if (game_end && game_end < z) z = game_end;
    else if (!game_end && !ended) return false;
    if (z > now) z = now;
    if (z <= a) return false;
    *end = z;
    return true;
}
static void open_url(const char *url); // setup.cpp

// What a marker's detail key is called in its popup.
static const char *tl_detail_label(const char *key)
{
    static const char *const names[][2] = {{"killer", "Killed by"}, {"target", "Target"}, {"attacker", "By"},
                                           {"weapon", "Weapon"}, {"area", "Hit"}, {"distance", "Distance"},
                                           {"cause", "Cause"}, {"server", "Server"}, {"map", "Map"},
                                           {"side", "Side"}};
    for (auto &n : names)
        if (!strcmp(key, n[0])) return n[1];
    return key;
}

// A sound lane's colour `c` when it doesn't play (muted, or another lane is soloed): grey, dimmer. The editors' tracks
// take it too.
static u32 tl_lane_grey(u32 c)
{
    u32 l = (((c >> 16) & 255) * 3 + ((c >> 8) & 255) * 6 + (c & 255)) / 10 * 6 / 10;
    return (l << 16) | (l << 8) | l;
}

// A sound lane's ground under what was recorded, from xa to xb on the lane at y showing `shows` of its height: the
// lane's colour `rgb`, faint (ROW_GROUND_ALPHA), rounded, 1 px in from the lane's edges. The editors' tracks too.
static void tl_lane_ground(ImDrawList *dl, f32 xa, f32 xb, f32 y, f32 shows, u32 rgb, f32 s)
{
    f32 lane_in = ImMax(floorf(1 * s), 1.0f), lane_r = 6 * s;
    if (xb - xa < 1 || shows - 2 * lane_in < 1) return;
    dl->AddRectFilled(ImVec2(xa, y + lane_in), ImVec2(xb, y + shows - lane_in), col32(rgb, ROW_GROUND_ALPHA),
                      ImMin(lane_r, (shows - 2 * lane_in) / 2));
}

// The sound lanes: a lane for each app, or every app of a kind summed into one of four (the quick clip timeline
// always, the main one in Simple).
static const i32 TL_LANES = 4;

// Pin active (timeline_pin): only the sound lanes with sound in the view show, in their own order (Mic, Game,
// Communication, Apps); the rest have no lane and no name. Any lane counts: the mic, a game, an app, a voice. Made
// every frame from the view alone (In and Out don't count, nor the view moving to show them: tl_pin_range), so
// lanes come and go at once as the view zooms or scrolls. pos[k]: lane k's place, -1 = hidden.
static i8 g_tl_pin_pos[64];
static WaLanes g_tl_lane; // the lanes as drawn (wa_lanes_ease)

// Each frame, before the lanes are laid out: which lanes have sound from a to z (all of them with Pin active off).
// A stream whose summary isn't read yet counts as having sound until it is. Returns how many lanes show.
static i32 tl_pin_update(const BufferIdx &b, const i8 *row_lane, i32 lanes, i64 a, i64 z, i64 now)
{
    const Timeline &tl = g_app.timeline;
    bool on = g_app.config.timeline_pin;
    if (lanes > COUNT(g_tl_pin_pos)) lanes = COUNT(g_tl_pin_pos);
    bool loud[COUNT(g_tl_pin_pos)] = {};
    for (i32 k = 0; k < lanes; k++) loud[k] = !on;
    for (i32 st = 0; on && st < b.stream_count && st < COUNT(tl.stream_row); st++) {
        if (tl.stream_row[st] < 0) continue;
        i32 k = row_lane[tl.stream_row[st]];
        const AudioStreamInfo &info = b.streams[st];
        if (k < 0 || k >= lanes || loud[k] || !info.seg_count) continue;
        const AudioSeg &last = b.audio_segs[info.first_seg + info.seg_count - 1];
        i64 st_end = last.open ? now : last.end_us;
        if (st_end < a || info.start_us > z) continue;
        const TlPeakSum *sum = tl_peak_sum(st, last.open);
        loud[k] = !sum || !sum->count || tl_peak_sum_in(*sum, info.start_us, a, z) >= WA_PIN_LEVEL;
    }
    return wa_pin_order(loud, lanes, g_tl_pin_pos);
}

// A crowd's list (markers[0..n), opened at `pos`): each marker with its icon, time and note. A click on one puts the
// playhead there and picks it. icon_r: the icons' radius.
static void tl_crowd_list(ImVec2 pos, const Marker *markers, i32 n, f32 icon_r)
{
    Timeline &tl = g_app.timeline;
    f32 s = g_dpi_scale;
    ImGui::SetNextWindowPos(pos, ImGuiCond_Appearing);
    ImGui::SetNextWindowSize(ImVec2(320 * s, 0));
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("##markcrowd")) {
        ImGui::PushFont(g_font_small);
        f32 rh = 26 * s;
        f32 gap = ImGui::GetStyle().ItemSpacing.y;
        ImGui::BeginChild("##markcrowd_rows", ImVec2(0, ImMin(n * (rh + gap) - gap, 260 * s)));
        for (i32 i = 0; i < n; i++) {
            const Marker &m = markers[i];
            char at[16], id[24];
            tl_clock(m.t_us, true, at, sizeof at);
            snprintf(id, sizeof id, "##mc%d", i);
            ImVec2 p = ImGui::GetCursorScreenPos();
            f32 w = ImGui::GetContentRegionAvail().x;
            if (ImGui::Selectable(id, m.t_us == tl.marker_pick, 0, ImVec2(w, rh))) {
                tl.playhead_us = m.t_us;
                tl.marker_pick = m.t_us;
                ImGui::CloseCurrentPopup();
            }
            ImDrawList *pd = ImGui::GetWindowDrawList();
            u32 rgb = MARKER_COLOURS[m.colour < COUNT(MARKER_COLOURS) ? m.colour : 0].rgb;
            ImVec2 ic(p.x + 8 * s + icon_r, p.y + rh / 2);
            EvIcon icon = evi_of_marker(m.detail);
            if (icon) evi_draw(pd, icon, ic, 2 * icon_r, col32(rgb), col32(COL_PANEL));
            else {
                f32 r = 4.5f * s;
                ImVec2 d[4] = {ImVec2(ic.x, ic.y - r), ImVec2(ic.x + r, ic.y), ImVec2(ic.x, ic.y + r),
                               ImVec2(ic.x - r, ic.y)};
                pd->AddConvexPolyFilled(d, 4, col32(rgb));
            }
            f32 ty = floorf(p.y + (rh - ImGui::GetTextLineHeight()) / 2);
            pd->AddText(ImVec2(p.x + 34 * s, ty), col32(COL_DIM), at);
            text_clipped(pd, ImVec2(p.x + 104 * s, ty), w - 112 * s, col32(COL_TEXT), m.note[0] ? m.note : "Marker");
        }
        ImGui::EndChild();
        ImGui::PopFont();
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
}

// A data row's list (the row named `name`), under the timeline at y: every switch or line in view, or a value's
// spikes. A click on one puts the playhead there.
static void tl_data_list(const TlCanvas &c, f32 y, const char *name, i64 now)
{
    Timeline &tl = g_app.timeline;
    f32 s = g_dpi_scale;
    ImGui::SetNextWindowPos(ImVec2(c.x0, y));
    ImGui::SetNextWindowSize(ImVec2(ImMin(420 * s, c.x1 - c.x0), 0));
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("##datalist")) {
        const Layer *l = tl_data_layer(name);
        ImGui::BeginChild("##datalist_rows", ImVec2(0, 240 * s));
        ImGui::PushFont(g_font_small);
        i32 shown = 0;
        auto row = [&](i64 t, const char *what, const char *right) {
            char at[16], id[40];
            tl_clock(t, true, at, sizeof at);
            snprintf(id, sizeof id, "##dl%d", shown++);
            ImVec2 p = ImGui::GetCursorScreenPos();
            f32 w = ImGui::GetContentRegionAvail().x, rh = 24 * s;
            if (ImGui::Selectable(id, false, 0, ImVec2(w, rh))) {
                tl.playhead_us = t;
                ImGui::CloseCurrentPopup();
            }
            ImDrawList *pd = ImGui::GetWindowDrawList();
            f32 ty = floorf(p.y + (rh - ImGui::GetTextLineHeight()) / 2), rw = ImGui::CalcTextSize(right).x;
            pd->AddText(ImVec2(p.x + 8 * s, ty), col32(COL_DIM), at);
            text_clipped(pd, ImVec2(p.x + 90 * s, ty), w - 110 * s - rw, col32(COL_TEXT), what);
            pd->AddText(ImVec2(p.x + w - 8 * s - rw, ty), col32(COL_DIM), right);
        };
        if (l && l->kind == LAYER_VALUE) {
            f64 lo, hi;
            layer_range(*l, &lo, &hi);
            static LayerSpike spikes[256];
            i32 n = layer_spikes(*l, lo, hi, spikes, COUNT(spikes));
            for (i32 i = 0; i < n; i++) {
                if (spikes[i].peak_us < c.start || spikes[i].peak_us > c.start + c.span) continue;
                char v[48];
                snprintf(v, sizeof v, "%.0f %s", spikes[i].peak, l->unit);
                row(spikes[i].peak_us, "Spike", v);
            }
        } else if (l) {
            static LayerRun runs[TL_RUNS_MAX];
            i32 n = tl_data_runs(*l, c, now, 0, runs, COUNT(runs));
            for (i32 i = 0; i < n; i++) {
                char len[32];
                tl_length(runs[i].z - runs[i].a, len, sizeof len);
                row(runs[i].a, runs[i].label, len);
            }
        }
        if (!shown) ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(col32(COL_DIM)), "Nothing in view");
        ImGui::PopFont();
        ImGui::EndChild();
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
}

// The small menus: a save's right-click menu (for `saved`), the rows menu (which data rows the timeline shows) and
// the selection's right-click menu.
// The lane head's switches, from their buttons or its menu. View: every app in its own lane, or a lane per kind.
static void tl_view_flip()
{
    Config &cfg = g_app.config;
    cfg.timeline_simple = !cfg.timeline_simple;
    g_app.timeline.lane_scroll = 0;
    config_save(cfg, g_app.paths);
    log_line("timeline: simple %s", cfg.timeline_simple ? "on" : "off");
}

// The game row's height, unscaled
static const f32 TL_GAME_ROW_H = 22.0f;

// The video row's height, unscaled: tall enough for frames to show, or, with the colour strip, the game row's height
static f32 tl_video_row_h(bool colours) { return colours ? TL_GAME_ROW_H : 36.0f; }

// The video row's style, kept: each segment's most prominent colour, or the footage's frames
static void tl_video_style(bool colours)
{
    Config &cfg = g_app.config;
    if (cfg.timeline_colours == colours) return;
    cfg.timeline_colours = colours;
    config_save(cfg, g_app.paths);
    log_line("timeline: video row %s", colours ? "colours" : "thumbnails");
}

// Pin active: only the lanes with sound in the view show
static void tl_pin_flip()
{
    Config &cfg = g_app.config;
    cfg.timeline_pin = !cfg.timeline_pin;
    config_save(cfg, g_app.paths);
    log_line("timeline: pin active %s", cfg.timeline_pin ? "on" : "off");
}

static void options_show_activity(); // options.cpp

// The rows menu's data rows: each layer head but the Input ones, by its name and label, greyed when it can't be
// switched on here. Activity, while it isn't recorded, is listed greyed whether or not any footage has it, so it's
// seen to be there; recorded, it's listed only with data, as every layer is.
struct TlRowItem {
    char name[LAYER_NAME_MAX], label[LAYER_NAME_MAX];
    bool greyed;
};

static i32 tl_rows_list(const Config &cfg, const Layer *heads, i32 n, TlRowItem *out, i32 cap)
{
    i32 k = 0;
    bool busy_listed = false;
    for (i32 i = 0; i < n && k < cap; i++) {
        if (heads[i].kind == LAYER_INPUT) continue;
        bool busy = !strcmp(heads[i].name, BUSY_LAYER);
        busy_listed |= busy;
        out[k] = {};
        str_set(out[k].name, heads[i].name);
        str_set(out[k].label, heads[i].label);
        out[k++].greyed = busy && !cfg.input_busy;
    }
    if (!cfg.input_busy && !busy_listed && k < cap) {
        out[k] = {};
        str_set(out[k].name, BUSY_LAYER);
        str_set(out[k].label, BUSY_LABEL);
        out[k++].greyed = true;
    }
    return k;
}

// The rows menu's items: which rows the timeline shows, ticked when shown. A greyed one (Activity while it isn't
// recorded) opens Options at the switch that records it when clicked.
static void tl_rows_items()
{
    Config &cfg = g_app.config;
    auto toggle = [&](const char *name, const char *label) {
        bool on = word_list_has(cfg.timeline_show, name);
        if (kit_menu_item(on ? ICON_CHECK : "", label)) {
            word_list_toggle(cfg.timeline_show, sizeof cfg.timeline_show, name);
            config_save(cfg, g_app.paths);
            log_line("timeline: row %s %s", name, on ? "off" : "on");
        }
    };
    toggle("Clips", "Clips");
    toggle("Sessions", "Sessions");
    static Layer heads[LAYER_MAX];
    static TlRowItem items[LAYER_MAX + 1];
    i32 n = tl_rows_list(cfg, heads, layers_heads(heads, LAYER_MAX), items, COUNT(items));
    for (i32 i = 0; i < n; i++) {
        if (!items[i].greyed) {
            toggle(items[i].name, items[i].label);
            continue;
        }
        ImGui::BeginDisabled();
        kit_menu_item("", items[i].label);
        ImGui::EndDisabled();
        kit_tip("Off in Options: click to turn it on there");
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            log_line("timeline: row %s is off in Options: showing it there", items[i].name);
            ImGui::CloseCurrentPopup();
            options_show_activity();
        }
    }
}

// One of the Video menu's colour sliders: its name and value (100% the default look) over a slider across the menu
// from 0% to 300%, applied to the strip as it's dragged and saved when let go; a double-click sets it back to 100%.
// Greyed while the row shows thumbnails.
static void tl_col_slider(const char *name, f32 *value)
{
    Config &cfg = g_app.config;
    f32 w = kit_px(300), pad = kit_px(10), lh = ImGui::GetTextLineHeight(), sh = kit_px(24);
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    u32 ink = cfg.timeline_colours ? COL_TEXT : COL_DIM;
    dl->AddText(ImVec2(a.x + pad, a.y + kit_px(4)), col32(ink), name);
    char pct[16];
    snprintf(pct, sizeof pct, "%d%%", (i32)(*value * 100 + 0.5f));
    dl->AddText(ImVec2(a.x + w - pad - ImGui::CalcTextSize(pct).x, a.y + kit_px(4)), col32(ink), pct);
    ImGui::Dummy(ImVec2(w, lh + kit_px(6)));
    ImGui::SetCursorScreenPos(ImVec2(a.x + pad, ImGui::GetCursorScreenPos().y));
    ImVec2 s0 = ImGui::GetCursorScreenPos();
    static f32 at_grab; // its value when the drag began
    f32 v = *value;
    ImGui::PushID(name);
    bool moved = kit_slider("##colour", &v, 0.f, 3.f, w - 2 * pad, sh, 1.f, cfg.timeline_colours);
    ImGui::PopID();
    if (ImGui::IsItemActivated()) at_grab = *value;
    bool let_go = ImGui::IsItemDeactivated();
    uit_target(name, s0, ImVec2(s0.x + w - 2 * pad, s0.y + sh));
    bool reset = cfg.timeline_colours && ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
    if (moved || reset) *value = reset ? 1.f : v;
    if (reset || (let_go && *value != at_grab)) {
        config_save(cfg, g_app.paths);
        log_line("timeline: colours: brightness %d%%, vividness %d%%, darkest allowed %d%%, blend %d%%",
                 (i32)(cfg.timeline_col_bright * 100 + 0.5f), (i32)(cfg.timeline_col_vivid * 100 + 0.5f),
                 (i32)(cfg.timeline_col_dark * 100 + 0.5f), (i32)(cfg.timeline_col_blend * 100 + 0.5f));
    }
}

static void tl_menus()
{
    Timeline &tl = g_app.timeline;
    Config &cfg = g_app.config;
    lib_item_menu(tl_menu_rename); // a save's, from its range or its row in the panel

    // The rows menu: which data rows the timeline shows
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("##rowsmenu")) {
        tl_rows_items();
        ImGui::EndPopup();
    }
    kit_popup_style_pop();

    // The video row's style: the footage's frames, or each segment's most prominent colour
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("##videomenu")) {
        if (kit_menu_item(cfg.timeline_colours ? "" : ICON_CHECK, "Thumbnails")) tl_video_style(false);
        if (kit_menu_item(cfg.timeline_colours ? ICON_CHECK : "", "Colours")) tl_video_style(true);
        kit_menu_separator();
        tl_col_slider("Brightness", &cfg.timeline_col_bright);
        tl_col_slider("Vividness", &cfg.timeline_col_vivid);
        tl_col_slider("Darkest allowed", &cfg.timeline_col_dark);
        tl_col_slider("Blend", &cfg.timeline_col_blend);
        ImGui::EndPopup();
    }
    kit_popup_style_pop();

    // The lane head's switches in one menu, for a names column too narrow for their buttons
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("##lanesmore")) {
        if (kit_menu_item(cfg.timeline_simple ? "" : ICON_CHECK, "View: every app in its own lane")) tl_view_flip();
        if (kit_menu_item(cfg.timeline_pin ? ICON_CHECK : "", "Pin active")) tl_pin_flip();
        if (kit_submenu_begin(ICON_VIEW, "Rows")) {
            tl_rows_items();
            kit_submenu_end();
        }
        ImGui::EndPopup();
    }
    kit_popup_style_pop();

    // The selection's right-click menu: its saves, Clear In/Out, and Delete this footage, which asks first. Only the
    // buffer's own footage can be deleted: a folder the buffer left isn't trimmed or deleted from.
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("##selmenu")) {
        bool busy = tl.job_edit || tl_sharing();
        bool can = !busy && tl_index_current() && tl_has_video(*tl.idx, tl.sel_in, tl.sel_out);
        ImGui::BeginDisabled(!can);
        if (kit_menu_item(ICON_SAVE, "Save clip")) tl_clip_act(TL_ACT_SAVE);
        if (kit_submenu_begin(ICON_SHARE, "Share")) {
            tl_share_menu();
            kit_submenu_end();
        }
        if (kit_menu_item(ICON_EDIT, "Save and edit")) tl_clip_act(TL_ACT_EDIT);
        ImGui::EndDisabled();
        if (kit_menu_item(ICON_CLOSE, "Clear In/Out")) {
            tl.sel_in = tl.sel_out = 0;
            log_line("timeline: selection cleared");
        }
        ImVec2 at = ImGui::GetCursorScreenPos();
        f32 s = g_dpi_scale, ly = at.y + 3 * s;
        ImGui::GetWindowDrawList()->AddLine(ImVec2(at.x + 6 * s, ly), ImVec2(at.x + kit_px(216) - 6 * s, ly),
                                            col32(COL_HOVER), 1);
        ImGui::Dummy(ImVec2(1, 4 * s));
        ImGui::BeginDisabled(!tl_erase_ok());
        if (kit_menu_item(ICON_DELETE, "Delete this footage", true)) tl.erase_ask = true;
        ImGui::EndDisabled();
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
}

// What tl_zoom_bar leaves for tl_zoom_bar_draw: the frame, the bar's place, the times at its ends, and whether it's hot
struct TlBarDraw { i32 frame; f32 x0, w, y; i64 lo; f64 whole; bool hot; };
static TlBarDraw g_tl_bar;

// The zoom bar at y (h tall) over the bars c.x0..c.x1: the whole buffer, with a window on the part shown. Drag the
// window to pan, either end to zoom (with Shift around the playhead), beside it to bring it there; double-click
// shows everything (wa_view_bar). Changes the view; `c` is as it was before.
static void tl_zoom_bar(const TlCanvas &c, f32 y_zoom, f32 zoom_bar_h, i64 now)
{
    Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    f32 s = g_dpi_scale;
    static WaBarHold hold;
    i64 lo = (b.oldest_us ? b.oldest_us : now - TL_DAY) - c.span / 30, hi = now + c.span / 30;
    if (c.start < lo) lo = c.start;
    if (c.start + c.span > hi) hi = c.start + c.span;
    f64 from = (f64)(tl.shown_end - tl.shown_span), to = (f64)tl.shown_end;
    WaBarIo io = wa_view_bar("##zoombar", &hold, c.x0, c.x1, y_zoom, zoom_bar_h, (f64)lo, (f64)hi,
                             (f64)TL_MIN_SPAN, (f64)tl_playhead(), true, &from, &to);
    if (ImGui::IsItemActive() && hold.grab) lo = (i64)hold.lo, hi = (i64)hold.hi;
    if (io.pressed) {
        tl_view_hold();
        tl.follow = false;
    }
    if (io.moved) {
        tl.view_end_us = (i64)to;
        tl.view_span_us = (i64)to - (i64)from;
        tl.follow = false;
        tl_clamp_view(now);
        tl_view_snap();
    }
    if (io.all) tl_zoom_all(b, now);
    f64 whole = (f64)(hi - lo);
    f32 bw = c.x1 - c.x0;
    auto bx = [&](i64 t) { return c.x0 + (f32)((f64)(t - lo) / whole * bw); };
    f32 wa = bx(tl.shown_end - tl.shown_span), wb = bx(tl.shown_end);
    uit_target("View bar start", ImVec2(wa, y_zoom), ImVec2(wa + 4 * s, y_zoom + zoom_bar_h));
    uit_target("View bar end", ImVec2(wb - 4 * s, y_zoom), ImVec2(wb, y_zoom + zoom_bar_h));
    g_tl_bar = {ImGui::GetFrameCount(), c.x0, bw, y_zoom, lo, whole, io.hot};
}

// The work area bar, drawn once the playhead and the in and out have this frame's mouse
static void tl_zoom_bar_draw(ImDrawList *dl)
{
    Timeline &tl = g_app.timeline;
    const TlBarDraw &d = g_tl_bar;
    if (d.frame != ImGui::GetFrameCount()) return;
    auto bx = [&](i64 t) { return d.x0 + (f32)((f64)(t - d.lo) / d.whole * d.w); };
    bool has_sel = tl.sel_in && tl.sel_out > tl.sel_in;
    if (g_uit.on) {
        f32 over = fmaxf(d.x0 - bx(tl.shown_end - tl.shown_span), bx(tl.shown_end) - (d.x0 + d.w));
        if (over > g_uit_vb_over) g_uit_vb_over = over;
    }
    wa_draw_viewbar(dl, d.x0, d.x0 + d.w, d.y, bx(tl.shown_end - tl.shown_span), bx(tl.shown_end), d.hot,
                    has_sel ? bx(tl.sel_in) : 0, has_sel ? bx(tl.sel_out) : 0, bx(tl.shown_play));
}

// A marker's whole note, with its time and a copy button on the top line. The note wraps at a reading width; a
// short one gets a window just wide enough, a long one a taller window. Under it, its detail a line a pair, and a
// Steam profile button when it names a player's SteamID64, or an Achievements button (the player's achievements
// page for the game) for an achievement. An achievement's own keys (its name too) show as that button, not as
// lines. Player and map names keep their underscores. `show_at`: where it opens, once; (0, 0) = at the mouse.
static void tl_marker_note(const Marker &m, ImVec2 *show_at, f32 s, f32 fh)
{
    const char *note = m.note[0] ? m.note : "No note";
    f32 pad = 12 * s, wrap = 300 * s, bs = fh;
    char when[64];
    tl_clock(m.t_us, true, when, sizeof when);
    f32 head = 16 * s + ImGui::CalcTextSize(when).x + 12 * s + (m.note[0] ? bs : 0);
    f32 body = ImGui::CalcTextSize(note).x;
    char lines[8][160], steam_id[24] = "", app[16] = "", player[24] = "";
    i32 nl = 0;
    {
        char k[32], v[128];
        bool achievement = marker_detail_get(m.detail, "achievement", v, sizeof v);
        for (const char *at = m.detail; nl < COUNT(lines) && marker_detail_next(&at, k, sizeof k, v, sizeof v);) {
            if (!v[0]) continue;
            if (!strcmp(k, "steam_id")) str_set(steam_id, v);
            else if (!strcmp(k, "app")) str_set(app, v);
            else if (!strcmp(k, "player")) str_set(player, v);
            if (!strcmp(k, "steam_id") || !strcmp(k, "app") || !strcmp(k, "player") || !strcmp(k, "achievement") ||
                (achievement && !strcmp(k, "name")) || !strcmp(k, "icon") || !strcmp(k, "local") ||
                !strcmp(k, "span") || !strcmp(k, "span_end") || !strcmp(k, "event"))
                continue;
            for (char *ch = v; *ch; ch++)
                if (*ch == '_' && strcmp(k, "killer") && strcmp(k, "target") && strcmp(k, "attacker") &&
                    strcmp(k, "map"))
                    *ch = ' ';
            snprintf(lines[nl++], sizeof lines[0], "%s  %s", tl_detail_label(k), v);
            body = ImMax(body, ImGui::CalcTextSize(lines[nl - 1]).x);
        }
    }
    f32 w = ImClamp(ImMax(head, body), 160 * s, wrap);
    ImGui::SetNextWindowSize(ImVec2(w + 2 * pad, 0));
    if (show_at->x > 0) ImGui::SetNextWindowPos(*show_at), *show_at = ImVec2(0, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8 * s, 6 * s));
    bool open = ImGui::BeginPopup("##marknote", ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleVar(2);
    if (open) {
        u32 mrgb = MARKER_COLOURS[m.colour < COUNT(MARKER_COLOURS) ? m.colour : 0].rgb;
        ImVec2 p = ImGui::GetCursorScreenPos();
        f32 lh = ImGui::GetTextLineHeight(), ty = floorf(p.y + (bs - lh) / 2);
        // The event's icon in the marker's colour, as on the ruler; a dot for a marker without one
        ImVec2 dot(p.x + 5 * s, ty + lh / 2);
        if (EvIcon icon = evi_of_marker(m.detail))
            evi_draw(ImGui::GetWindowDrawList(), icon, ImVec2(p.x + 7 * s, dot.y), 14 * s, col32(mrgb),
                     ImGui::GetColorU32(ImGuiCol_PopupBg));
        else ImGui::GetWindowDrawList()->AddCircleFilled(dot, 5 * s, col32(mrgb));
        ImGui::GetWindowDrawList()->AddText(ImVec2(p.x + 16 * s, ty), col32(COL_DIM), when);
        if (m.note[0]) {
            ImGui::SetCursorScreenPos(ImVec2(p.x + w - bs, p.y));
            kit_next_tip("Copy the note");
            if (kit_icon_button(ICON_COPY, "##copynote", KIT_GHOST, true, false, bs)) {
                ImGui::SetClipboardText(m.note);
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + bs + 6 * s));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + w);
        ImGui::TextUnformatted(note);
        for (i32 i = 0; i < nl; i++) ImGui::TextColored(rgb(COL_DIM), "%s", lines[i]);
        ImGui::PopTextWrapPos();
        if (steam_id[0] && kit_button(ICON_OPEN "  Steam profile##steamprofile", KIT_GHOST)) {
            char url[96];
            snprintf(url, sizeof url, "https://steamcommunity.com/profiles/%s", steam_id);
            open_url(url);
            ImGui::CloseCurrentPopup();
        }
        if (app[0] && player[0] && kit_button(ICON_OPEN "  Achievements##steamach", KIT_GHOST)) {
            char url[128];
            snprintf(url, sizeof url, "https://steamcommunity.com/profiles/%s/stats/%s/?tab=achievements", player, app);
            open_url(url);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

// The least the top (preview and save panel) may be, for controls `fh` tall at scale `s`: the panel's padding, its
// name row, Save row and the list's toggles, one whole row of the list (tl_row_draw), and the status line under it.
static f32 tl_top_min(f32 fh, f32 s)
{
    f32 row = 2 * 5 * s + 40 * s;
    f32 h = 14 * s + (fh + 8 * s) + (fh + 12 * s) + (fh + 6 * s) + row + 8 * s + fh + 14 * s;
    return floorf(h > 160 * s ? h : 160 * s);
}

// The preview area's width in a top `avail_w` wide and `top_h` tall, with `gap` before the save panel right of it:
// the picture's 16:9 width, narrower when the panel would be under `panel_min`. The panel takes at most half: past
// that the preview's area takes the rest, so the gap's centre is on the middle of `avail_w`.
static f32 tl_preview_area_w(f32 avail_w, f32 top_h, f32 gap, f32 panel_min)
{
    f32 pv_w = floorf(top_h * (f32)TL_FRAME_W / (f32)TL_FRAME_H);
    if (pv_w > avail_w - gap - panel_min) pv_w = floorf(avail_w - gap - panel_min);
    f32 panel_max = floorf((avail_w - gap) / 2);
    if (avail_w - gap - pv_w > panel_max) pv_w = avail_w - gap - panel_max;
    return pv_w < 0 ? 0 : pv_w;
}

// The corner radius of the preview's black area a0..a1 with the footage f0..f1 drawn square on it: `r` when the
// footage keeps at least `r` from both ends of one axis, so every rounded corner lies wholly in a black bar; else 0,
// a square area, so no rounded corner shows half beside the footage.
static f32 tl_preview_round(ImVec2 a0, ImVec2 a1, ImVec2 f0, ImVec2 f1, f32 r)
{
    f32 bar_x = ImMin(f0.x - a0.x, a1.x - f1.x), bar_y = ImMin(f0.y - a0.y, a1.y - f1.y);
    return bar_x >= r || bar_y >= r ? r : 0;
}

static void timeline_keyframes(const i64 *ts, i32 n);

// While the playhead is dragged across segments of the full recording: the keyframes of the segment at `t` and of
// the next ones the way it's going, as far apart as it moves a frame, read by the batch workers at once
static void tl_drag_ahead(const BufferIdx &b, i64 t)
{
    static i64 last_t;
    static i32 dir = 1;
    i32 s = tl_seg_at(b, t), was = tl_seg_at(b, last_t);
    if (t != last_t && last_t) dir = t > last_t ? 1 : -1;
    i32 step = s >= 0 && was >= 0 ? ImMax(1, abs(s - was)) : 1;
    last_t = t;
    if (s < 0) return;
    i64 ts[8];
    i32 n = 0;
    for (i32 i = 0; i < COUNT(ts); i++) {
        i32 k = s + dir * i * step;
        if (k < 0 || k >= b.seg_count) break;
        ts[n++] = b.segs[k].start_us;
    }
    timeline_keyframes(ts, n);
}

// A w x h picture at its own shape in the preview's box at p0, pw x ph: the largest that fits, centred, on whole
// pixels (black bars beside or above and below it), never past the box.
static void tl_fit(ImVec2 p0, f32 pw, f32 ph, i32 w, i32 h, ImVec2 *v0, ImVec2 *v1)
{
    f32 k = ImMin(pw / (f32)w, ph / (f32)h), fw = floorf(w * k + 0.01f), fh = floorf(h * k + 0.01f);
    *v0 = ImVec2(floorf(p0.x + (pw - fw) / 2), floorf(p0.y + (ph - fh) / 2));
    *v1 = ImVec2(v0->x + fw, v0->y + fh);
}

// Where a picture placed at v0..v1 in the preview's box at p0, pw x ph shows with the box zoomed z times, its view's
// top left at u, v of the box (0..1 - 1/z). The still frame (its bars in its texture) and a picture fitted to its own
// shape so show the same part at the same size.
static void tl_zoomed(ImVec2 p0, f32 pw, f32 ph, f32 z, f32 u, f32 v, ImVec2 *v0, ImVec2 *v1)
{
    *v0 = ImVec2(p0.x + (v0->x - p0.x - u * pw) * z, p0.y + (v0->y - p0.y - v * ph) * z);
    *v1 = ImVec2(p0.x + (v1->x - p0.x - u * pw) * z, p0.y + (v1->y - p0.y - v * ph) * z);
}

// The preview, top left, top_h tall in an area avail.x wide: the video playing, or the still frame at the playhead
// `play`, or the live picture.
static void tl_preview(ImDrawList *dl, ImVec2 top, ImVec2 avail, f32 top_h, i64 play)
{
    Timeline &tl = g_app.timeline;
    const BufferIdx &b = *tl.idx;
    ImGuiIO &io = ImGui::GetIO();
    f32 s = g_dpi_scale;
    // The picture at its aspect ratio, centred in the area `avail.x` wide (black bars at its sides when it's wider)
    f32 pw = top_h * (f32)TL_FRAME_W / (f32)TL_FRAME_H;
    if (pw > avail.x) pw = avail.x;
    f32 ph = floorf(pw * (f32)TL_FRAME_H / (f32)TL_FRAME_W);
    ImVec2 p0(top.x + floorf((avail.x - pw) / 2), top.y + floorf((top_h - ph) / 2));
    ImVec2 p1(p0.x + pw, p0.y + ph);
    f32 pr = 10 * s;
    // The wheel zooms the preview in toward the cursor (up to 8x) and back out; a middle drag moves around in it.
    // Only the view: nothing saved changes.
    static f32 pv_z = 1, pv_u = 0, pv_v = 0; // the zoom, and the picture's top left as shown (0..1 - 1/zoom)
    {
        ImGui::SetCursorScreenPos(p0);
        ImGui::SetNextItemAllowOverlap(); // the dev source switch on top of it
        ImGui::InvisibleButton("##preview", ImVec2(pw > 1 ? pw : 1, ph > 1 ? ph : 1),
                               ImGuiButtonFlags_MouseButtonMiddle);
        ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
        f32 w = 1 / pv_z;
        auto clamp_view = [&]() {
            w = 1 / pv_z;
            pv_u = ImClamp(pv_u, 0.f, 1 - w);
            pv_v = ImClamp(pv_v, 0.f, 1 - w);
        };
        if (ImGui::IsItemHovered() && io.MouseWheel != 0) {
            f32 mu = ImClamp((io.MousePos.x - p0.x) / pw, 0.f, 1.f);
            f32 mv = ImClamp((io.MousePos.y - p0.y) / ph, 0.f, 1.f);
            f32 at_u = pv_u + mu * w, at_v = pv_v + mv * w; // the point under the cursor stays under it
            pv_z = ImClamp(pv_z * powf(1.25f, io.MouseWheel), 1.f, 8.f);
            pv_u = at_u - mu / pv_z;
            pv_v = at_v - mv / pv_z;
            clamp_view();
        }
        if (ImGui::IsItemActive() && pv_z > 1) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
            pv_u -= io.MouseDelta.x / pw * w;
            pv_v -= io.MouseDelta.y / ph * w;
            clamp_view();
        }
    }
    // A picture at v0..v1 in the box, zoomed as the view is, inside the box
    auto pic = [&](ID3D11ShaderResourceView *t, ImVec2 v0, ImVec2 v1) {
        tl_zoomed(p0, pw, ph, pv_z, pv_u, pv_v, &v0, &v1);
        dl->PushClipRect(p0, p1, true);
        dl->AddImage((ImTextureID)(intptr_t)t, v0, v1);
        dl->PopClipRect();
    };
    // The black area behind the footage, drawn once the footage's place is known; the footage is always square
    ImVec2 a0(top.x, p0.y), a1(top.x + avail.x, p1.y);
    auto ground = [&](ImVec2 f0, ImVec2 f1) {
        dl->AddRectFilled(a0, a1, col32(0x000000), tl_preview_round(a0, a1, f0, f1, pr));
    };
    Player &pl = tl.player;
    bool playing_view = pl.open && pl.frame_ready && !pl.error[0];
    // Play's picture while it plays (at rest, the still frame at the playhead shows)
    i32 ew = 0, eh = 0;
    i64 due = 0;
    ID3D11ShaderResourceView *eng_pic = tl.eng && tl.playing && !pl.open ? play_picture(tl.eng, &ew, &eh, &due) : 0;
    if (due && (!g_app.ui.frame_due || due < g_app.ui.frame_due)) g_app.ui.frame_due = due;
    // Live: the recorder's picture of now, about 30 a second
    i32 lw = 0, lh = 0;
    // Live, or the playhead on the footage still being recorded (tl_live_footage): the capture's newest picture
    i64 live_from = 0;
    bool on_live = !tl.playhead_us ||
                   (tl_live_footage(b, now_us(), &live_from) && tl.playhead_us >= live_from);
    ID3D11ShaderResourceView *live_pic =
        !playing_view && !eng_pic && on_live && !pl.open && b.seg_count ? tl_live_picture(&lw, &lh) : 0;
    if (eng_pic) {
        ImVec2 v0 = p0, v1 = p1;
        if (ew > 0 && eh > 0) tl_fit(p0, pw, ph, ew, eh, &v0, &v1);
        ground(v0, v1);
        // Played through a stretch with no video: black (the picture shown last waits for the next footage)
        if (!tl_no_video(b, play_pos(tl.eng))) pic(eng_pic, v0, v1);
        g_uit_seen.preview = 2;
        g_uit_seen.player_frames = play_frames(tl.eng);
        g_uit_seen.av_us = tl.playing ? play_pos(tl.eng) - play_shown_t(tl.eng) : 0;
    } else if (playing_view) {
        ImVec2 v0, v1;
        player_fit(pl, p0, ImVec2(pw, ph), &v0, &v1);
        ground(v0, v1);
        pic(pl.srv, v0, v1);
        g_uit_seen.preview = 2;
        g_uit_seen.player_frames = pl.frames;
    } else if (live_pic && lw > 0 && lh > 0) {
        g_uit_seen.preview = 3;
        ImVec2 v0, v1;
        tl_fit(p0, pw, ph, lw, lh, &v0, &v1);
        ground(v0, v1);
        pic(live_pic, v0, v1);
    } else {
        // The frame at the playhead, wherever the mouse is (tl_preview_exact, tl_frame_pick); while a save from the
        // save panel opens, the last one shown, dimmed.
        // At rest, the same frame from the full recording at the preview's size is asked for alongside the exact one
        // and shows once it's in.
        bool busy_play = pl.open || g_app.ui.game_front; // a game in front: the frame shown stays, nothing is asked
        i64 want_t = play;
        if (want_t != tl.pv_rest_t)
            tl.pv_rest_t = want_t, tl.pv_rest_since = scrub_ms() / 1000;
        bool resting = !tl_dragging() || scrub_ms() / 1000 - tl.pv_rest_since >= TL_REST_S;
        if (!resting) ui_wake(1); // held still, it comes to rest without the mouse moving
        if (tl_dragging() && b.seg_count && !busy_play) tl_drag_ahead(b, want_t);
        i64 want_key = b.seg_count && want_t && !busy_play ? tl_preview_want(b, tl.idx_dir, want_t) : 0;
        TimelineFrame *frame = tl_frame_pick(want_key, want_t, busy_play);
        if ((want_key & 1) && resting && !g_app.ui.game_front)
            tl_sharp_want(b, tl.idx_dir, want_key, (i32)pw, (i32)ph);
        bool sharp = resting && (want_key & 1) && tl.sharp.srv && tl.sharp.key == want_key;
        ground(p0, p1);
        if (frame || sharp) pic(sharp ? tl.sharp.srv : frame->srv, p0, p1);
        g_uit_seen.sharp = sharp ? (u32)tl.sharp_w : 0;
        if (frame) g_uit_seen.preview = 1;
        g_uit_seen.dimmed = busy_play;
        g_uit_seen.frame_key = frame ? frame->key : 0;
        g_uit_seen.want_key = want_key;
        char msg[200] = "";
        if (pl.error[0]) str_set(msg, "This stretch couldn't be played");
        else if (!b.seg_count) str_set(msg, tl.loaded ? "No footage" : "Loading...");
        else if (busy_play || !want_key) msg[0] = 0; // nothing recorded at the playhead: plain black
        else if (want_key == tl.failed_key) str_set(msg, "No frame here");
        else if (!frame) str_set(msg, "Loading...");
        if (msg[0] && !frame) {
            ImVec2 sz = ImGui::CalcTextSize(msg);
            ImVec2 at(floorf((p0.x + p1.x - sz.x) / 2), floorf((p0.y + p1.y - sz.y) / 2));
            dl->AddText(at, col32(COL_DIM), msg);
        }
        if (busy_play) dl->AddRectFilled(p0, p1, col32(0x000000, 0.45f));
    }
}

// Play's button as drawn last frame, for a click on it to act before the preview draws
static ImGuiID g_tl_play_id;
static ImRect  g_tl_play_rect;

static void screen_timeline()
{
    Timeline &tl = g_app.timeline;
    f32 s = g_dpi_scale;
    i64 now = now_us();
    if (!tl.idx) tl_ask_index();
    if (!tl.idx) {
        kit_dim("Not enough memory to show the buffer.");
        return;
    }
    if (!tl.view_span_us) {
        tl.view_span_us = TL_DEFAULT_SPAN;
        tl.view_end_us = now + tl.view_span_us / 30;
        tl.follow = g_app.config.timeline_live;
        if (!tl.follow && !tl.playhead_us) tl_live_to(false, now);
    }
    tl_check_job();
    tl_folder_check();
    const BufferIdx &b = *tl.idx;
    // While an edge is being dragged the view holds still, even when following now: the time under the mouse must
    // not slide away (at 1 min shown, now moves a pixel every few frames).
    bool holding = tl.drag == TL_DRAG_NEW || tl.drag == TL_DRAG_IN || tl.drag == TL_DRAG_OUT;
    if (!holding) tl_clamp_view(now);
    tl_clamp_selection();
    tl_keys(now);
    tl_play_update();
    bool has_sel = tl.sel_in && tl.sel_out > tl.sel_in;
    ImGuiIO &io = ImGui::GetIO();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 avail = ImGui::GetContentRegionAvail();
    ImVec2 top = ImGui::GetCursorScreenPos();
    f32 fh = ImGui::GetFrameHeight();

    // --- Sizes: fixed for a given window size and video row style -------------------------------------------------
    // The preview on top, then one row of controls, then the tracks filling the rest. The gap above the controls is
    // a splitter (dragged, double-click for the default), kept as a share of the height.
    Config &cfg = g_app.config;
    const f32 gap = 12 * s;
    const f32 pad_r = 14 * s, ruler_h = wa_ruler_h(), saved_h = 9 * s, game_h = TL_GAME_ROW_H * s;
    const f32 video_h = tl_video_row_h(cfg.timeline_colours) * s;
    const f32 zoom_bar_h = wa_viewbar_h(), zoom_bar_room = zoom_bar_h + 6 * s;
    const f32 line_max = 40 * s, line_min = 20 * s; // a sound lane: as tall as fits, between these
    tl_data_rows(cfg);
    const i32 data_n = tl.quick ? 0 : g_tl_data.count;
    f32 data_top[LAYER_MAX + 2]; // each data row's top below the first's, by its layer's height
    layer_row_tops(g_tl_data.heads, data_n, s, data_top);
    const f32 data_h = data_top[data_n];
    const f32 min_tracks = 8 * s + zoom_bar_room + ruler_h + saved_h + game_h + video_h + data_h + 3 * s + TL_LANES * line_min + 10 * s;
    const f32 top_min = tl_top_min(fh, s); // the splitter stops where the save panel still shows a whole row
    auto top_height = [&]() {
        // By default the tracks get what they use at their tallest and the preview the rest
        const f32 tracks_full = 8 * s + zoom_bar_room + ruler_h + saved_h + game_h + video_h + data_h + 3 * s + TL_LANES * line_max + 10 * s;
        f32 h = cfg.timeline_top > 0 ? avail.y * cfg.timeline_top : avail.y - fh - 2 * gap - tracks_full;
        if (h > avail.y - fh - 2 * gap - min_tracks) h = avail.y - fh - 2 * gap - min_tracks;
        if (h < top_min) h = top_min;
        return floorf(h);
    };
    f32 top_h = top_height();
    {
        static f32 grab_dy;
        ImGui::SetCursorScreenPos(ImVec2(top.x, top.y + top_h));
        ImGui::InvisibleButton("##split_top", ImVec2(avail.x, gap));
        uit_item("##split_top");
        bool hot = ImGui::IsItemHovered() || ImGui::IsItemActive();
        if (ImGui::IsItemActivated()) grab_dy = io.MousePos.y - (top.y + top_h);
        if (ImGui::IsItemActive() && ImGui::IsMousePosValid() && avail.y > 0) {
            cfg.timeline_top = (io.MousePos.y - grab_dy - top.y) / avail.y;
            if (cfg.timeline_top < 0.01f) cfg.timeline_top = 0.01f;
            top_h = top_height();
            cfg.timeline_top = top_h / avail.y; // where it stopped, so a drag past the end comes straight back
        }
        if (hot && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            cfg.timeline_top = 0;
            top_h = top_height();
        }
        if (ImGui::IsItemDeactivated()) config_save(cfg, g_app.paths);
        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        f32 cx = top.x + avail.x / 2, cy = floorf(top.y + top_h + gap / 2);
        dl->AddRectFilled(ImVec2(cx - 22 * s, cy - 1.5f * s), ImVec2(cx + 22 * s, cy + 1.5f * s),
                          col32(hot ? COL_DIM : COL_PANEL2), 2 * s);
    }
    f32 y_tools = top.y + top_h + gap;
    f32 card_h = avail.y - (top_h + gap + fh + gap);
    if (card_h < min_tracks) card_h = min_tracks;
    // The track names' column; its right edge is dragged (double-click for the default), down to the icons alone
    auto names_width = [&]() {
        f32 w = (cfg.timeline_names > 0 ? cfg.timeline_names : 176) * s, most = ImMin(360 * s, avail.x * 0.4f);
        if (w > most) w = most;
        if (w < 44 * s) w = 44 * s;
        return floorf(w);
    };
    f32 label_w = names_width();

    ImVec2 origin(top.x, y_tools + fh + gap);
    ImVec2 card_z(origin.x + avail.x, origin.y + card_h);
    TlCanvas c = {};
    c.dl = dl;
    c.x1 = card_z.x - pad_r;
    f32 y_zoom = origin.y + 8 * s, y_ruler = y_zoom + zoom_bar_room, y_tracks = y_ruler + ruler_h;
    f32 y_saved = y_tracks + 2 * s, y_game = y_saved + saved_h + 1 * s, y_video = y_game + game_h;
    f32 y_data = y_video + video_h, y_snd = y_data + data_h; // each row is inset 1 px, so every gap is 2
    f32 y_bottom = card_z.y - 10 * s;
    bool names_hot = false;
    {
        static f32 grab_dx;
        f32 ex = origin.x + label_w;
        ImGui::SetCursorScreenPos(ImVec2(ex - 7 * s, y_tracks));
        ImGui::InvisibleButton("##split_names", ImVec2(7 * s, y_bottom - y_tracks));
        uit_item("##split_names");
        bool hot = ImGui::IsItemHovered() || ImGui::IsItemActive();
        if (ImGui::IsItemActivated()) grab_dx = io.MousePos.x - ex;
        if (ImGui::IsItemActive() && ImGui::IsMousePosValid()) {
            cfg.timeline_names = (i32)((io.MousePos.x - grab_dx - origin.x) / s + 0.5f);
            if (cfg.timeline_names < 1) cfg.timeline_names = 1;
            label_w = names_width();
            cfg.timeline_names = (i32)(label_w / s + 0.5f);
        }
        if (hot && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            cfg.timeline_names = 0;
            label_w = names_width();
        }
        if (ImGui::IsItemDeactivated()) config_save(cfg, g_app.paths);
        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        names_hot = hot;
    }
    c.x0 = origin.x + label_w;
    auto set_view = [&]() { // the view as drawn
        c.span = tl.shown_span;
        c.start = tl.shown_end - tl.shown_span;
        c.px_per_us = (f64)(c.x1 - c.x0) / (f64)c.span;
    };
    tl_ease_begin();
    set_view();

    // The sound lanes share what's left below the video, scrolled when there are more than fit
    bool summed = tl.quick || cfg.timeline_simple || !tl.row_count;
    i32 lanes = summed ? TL_LANES : tl.row_count;
    i8 row_lane[COUNT(tl.rows)];
    for (i32 r = 0; r < tl.row_count; r++) row_lane[r] = (i8)(summed ? tl_row_group(tl.rows[r]) : r);
    if (lanes > COUNT(g_tl_pin_pos)) lanes = COUNT(g_tl_pin_pos);
    i64 pin_a = c.start, pin_z = c.start + c.span;
    tl_pin_range(&pin_a, &pin_z);
    i32 shown = tl_pin_update(b, row_lane, lanes, pin_a, pin_z, now); // the lanes with a place
    // As tall as fits, or the height picked with Shift+wheel over the tracks
    f32 line_h = floorf((y_bottom - y_snd) / (shown < TL_LANES ? TL_LANES : shown));
    if (line_h > line_max) line_h = line_max;
    if (line_h < line_min) line_h = line_min;
    const f32 lane_least = 16 * s, lane_most = 120 * s;
    if (cfg.timeline_lane > 0) line_h = ImClamp(floorf(cfg.timeline_lane * s), lane_least, lane_most);
    bool over_lanes = ImGui::IsWindowHovered() && io.MousePos.y >= y_snd && io.MousePos.y < y_bottom &&
                      io.MousePos.x >= origin.x && io.MousePos.x < c.x1;
    bool resized = false;
    if (over_lanes && io.MouseWheel != 0 && io.KeyShift && !io.KeyAlt) {
        resized = true;
        f32 old_h = line_h;
        line_h = ImClamp(floorf(line_h + (io.MouseWheel > 0 ? 4 : -4) * s), lane_least, lane_most);
        cfg.timeline_lane = (i32)(line_h / s + 0.5f);
        tl.lane_scroll *= line_h / old_h; // the same lanes stay in view
        config_save(cfg, g_app.paths);
    }
    f32 scroll_most = shown * line_h - (y_bottom - y_snd);
    if (scroll_most < 0) scroll_most = 0;
    if (over_lanes && io.MouseWheel != 0 && !io.KeyShift && !io.KeyAlt && io.MousePos.x < c.x0)
        tl.lane_scroll -= io.MouseWheel * line_h; // the wheel on the names scrolls the lanes (on the bars it pans)
    if (tl.lane_scroll > scroll_most) tl.lane_scroll = scroll_most;
    if (tl.lane_scroll < 0) tl.lane_scroll = 0;
    f32 y_lanes = y_snd - tl.lane_scroll; // where the first place is (lane k is in place g_tl_pin_pos[k])
    wa_lanes_ease(g_tl_lane, g_tl_pin_pos, lanes, summed, line_h, resized,
                  [&](i32 k) { return summed ? KIND_LOOK[k].name : (const char *)tl.rows[k].exe; });
    // Lane k as drawn: its top, its full height, and how much of it shows from the top
    auto lane_top = [&](i32 k) { return y_lanes + g_tl_lane.place[k] * g_tl_lane.h; };
    auto lane_shows = [&](i32 k) { return g_tl_lane.h * g_tl_lane.open[k]; };
    // Summed, lane k is the kind k (KIND_MIC to KIND_APP); otherwise row k
    auto lane_icon = [&](i32 k) { return KIND_LOOK[summed ? k : tl.rows[k].kind].icon; };
    auto lane_name = [&](i32 k) { return summed ? KIND_LOOK[k].name : (const char *)tl.rows[k].name; };
    auto lane_col = [&](i32 k) { // a lane that doesn't play (muted, or another is soloed) in grey, dimmer
        u32 c = kind_rgb(summed ? k : tl.rows[k].kind);
        return tl_lane_heard(k, summed) ? c : tl_lane_grey(c);
    };
    f32 lane_in = ImMax(floorf(1 * s), 1.0f), bar_in = lane_in; // rows 2 px apart

    // What's been saved from here: sessions under, clips over them. A click on one selects it.
    saved_check();
    const Saving &sv = g_app.saving;
    static TlSaved saved[COUNT(sv.saved) + COUNT(g_app.sessions.items)];
    i32 saved_count = tl_saved_make(saved, COUNT(saved), c.start - c.span, c.start + 2 * c.span); // room for a pan
    { // only the kinds switched on in the rows menu
        bool show_clips = word_list_has(cfg.timeline_show, "Clips"), show_sessions = word_list_has(cfg.timeline_show, "Sessions");
        i32 kept = 0;
        for (i32 i = 0; i < saved_count; i++)
            if (saved[i].session ? show_sessions : show_clips) saved[kept++] = saved[i];
        saved_count = kept;
    }
    // Kept through a press that hasn't moved, so its release (a click) still knows the save
    i32 saved_hit = -1;
    if (ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && io.MousePos.y >= y_saved - 2 * s &&
        io.MousePos.y < y_saved + saved_h + 2 * s && io.MousePos.x >= c.x0 && io.MousePos.x <= c.x1 &&
        (tl.drag == TL_DRAG_NONE || !tl.dragged)) {
        i64 t = tl_t(c, io.MousePos.x), slack = (i64)(3 * s / c.px_per_us); // tiny clips stay clickable
        for (i32 i = saved_count - 1; i >= 0 && saved_hit < 0; i--)
            if (t >= saved[i].a - slack && t <= saved[i].z + slack) saved_hit = i;
    }

    // The game part under the mouse, on the game row: Shift and a click adds it to the selected region
    i64 game_a = 0, game_z = 0;
    if (ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && io.MousePos.y >= y_game &&
        io.MousePos.y < y_game + game_h && io.MousePos.x >= c.x0 && io.MousePos.x <= c.x1) {
        i64 t = tl_t(c, io.MousePos.x);
        for (i32 i = b.activity_count - 1; i >= 0; i--) {
            i64 end = i + 1 < b.activity_count ? b.activity[i + 1].us : now;
            if (b.activity[i].exe[0] && t >= b.activity[i].us && t < end) {
                game_a = b.activity[i].us;
                game_z = end;
                break;
            }
        }
    }

    // The data rows' samples in view, and the row under the mouse. A click on a row opens its list.
    if (data_n) tl_data_slice(c.start - c.span / 20, ImMin(c.start + c.span, now));
    i32 data_hit = -1;
    if (data_n && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && io.MousePos.y >= y_data &&
        io.MousePos.y < y_data + data_h && io.MousePos.x >= c.x0 && io.MousePos.x <= c.x1)
        data_hit = layer_row_hit(data_top, data_n, io.MousePos.y - y_data);
    static char data_open[LAYER_NAME_MAX]; // the row whose list is open

    // Markers in view, on the ruler. A click on one puts the playhead there and shows its note; a right click opens
    // the whole note.
    static Marker marks[2048]; // every marker in view: a crowd draws as one icon however many it holds
    static Marker mark_open; // the one whose note is open
    static ImVec2 mark_show_at; // where `show timeline-at` opens it; (0, 0) = at the mouse
    i32 mark_count = markers_in(c.start - c.span / 50, c.start + c.span + c.span / 50, marks, COUNT(marks));
    i32 mark_hit = -1;
    // Crowds (tl_marker_crowds): markers too close for an icon each show as their lead's icon on a small stack, one
    // outline behind it for two markers and two for more. A click on a crowd lists its markers.
    const f32 icon_r = mark_icon_r(s), stack_off = mark_stack_off(s);
    static i16 mark_lead[COUNT(marks)], mark_crowd[COUNT(marks)]; // mark_crowd: at a crowd's lead, its size
    {
        static f32 xs[COUNT(marks)];
        static i32 ranks[COUNT(marks)];
        for (i32 i = 0; i < mark_count; i++)
            xs[i] = tl_x(c, marks[i].t_us), ranks[i] = tl_mark_rank(marks[i].detail), mark_crowd[i] = 0;
        tl_marker_crowds(ranks, mark_count, xs, mark_room(s), mark_lead);
        for (i32 i = 0; i < mark_count; i++)
            if (mark_lead[i] >= 0) mark_crowd[mark_lead[i]]++;
    }
    auto stack_of = [&](i32 i) { return ImClamp(mark_crowd[i] - 1, 0, 2); };
    static Marker crowd_open[COUNT(marks)]; // the crowd whose list is open
    static i32 crowd_open_n;
    static ImVec2 crowd_at;
    auto open_crowd = [&](i32 l) {
        crowd_open_n = 0;
        for (i32 i = 0; i < mark_count; i++)
            if (mark_lead[i] == l) crowd_open[crowd_open_n++] = marks[i];
        crowd_at = ImVec2(tl_x(c, marks[l].t_us) - 12 * s, y_tracks);
        ImGui::OpenPopup("##markcrowd");
    };
    for (i32 i = 0; g_tl_mark_show && i < mark_count; i++) // `show timeline-at`: its note, or its crowd's list
        if (marks[i].t_us == g_tl_mark_show) {
            g_tl_mark_show = 0;
            if (mark_lead[i] >= 0 && mark_crowd[mark_lead[i]] > 1) {
                open_crowd(mark_lead[i]);
                break;
            }
            mark_open = marks[i];
            tl.marker_pick = mark_open.t_us;
            ImGui::OpenPopup("##marknote");
            mark_show_at = ImVec2(tl_x(c, mark_open.t_us), y_tracks);
        }
    if (ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && io.MousePos.y >= y_ruler &&
        io.MousePos.y < y_tracks && (tl.drag == TL_DRAG_NONE || !tl.dragged)) { // the timeline's own click is active
        f32 best = 8 * s;
        for (i32 i = 0; i < mark_count; i++) {
            if (mark_lead[i] >= 0 && mark_lead[i] != i) continue; // a crowd is hit at its icon
            f32 d = fabsf(io.MousePos.x - tl_x(c, marks[i].t_us));
            if (d <= best) { best = d; mark_hit = i; }
        }
    }

    dl->AddRectFilled(origin, card_z, col32(COL_PANEL), 10 * s);
    { // the Library's grain on the card around the lanes, never under them, and clear of the card's round corners
        f32 r = 10 * s;
        ui_grain_over(dl, ImVec2(origin.x + r, origin.y), ImVec2(card_z.x - r, origin.y + r));
        ui_grain_over(dl, ImVec2(origin.x, origin.y + r), ImVec2(card_z.x, y_tracks));
        ui_grain_over(dl, ImVec2(origin.x, y_tracks), ImVec2(c.x0, y_bottom));
        ui_grain_over(dl, ImVec2(c.x1, y_tracks), ImVec2(card_z.x, y_bottom));
        ui_grain_over(dl, ImVec2(origin.x + r, y_bottom), ImVec2(card_z.x - r, card_z.y));
    }
    if (names_hot) {
        f32 x = floorf(c.x0 - 3 * s) + 0.5f;
        dl->AddLine(ImVec2(x, y_tracks), ImVec2(x, y_bottom), col32(COL_DIM), 1.5f * s);
    }

    tl_zoom_bar(c, y_zoom, zoom_bar_h, now);
    set_view();

    // --- Top left over the track names, a toggle: lit, every app has its own lane; off, the sound is in four lanes
    // (every app summed into its kind's). Its icon is drawn: three staggered track bars. Then Pin active and Rows.
    // A column too narrow for the three has one button instead, its menu holding them.
    f32 head_bs = 24 * s;
    if (!tl.quick && label_w < 14 * s + 3 * head_bs + 2 * 4 * s + 8 * s) {
        ImGui::SetCursorScreenPos(ImVec2(origin.x + floorf((label_w - 4 * s - head_bs) / 2),
                                         floorf(y_ruler + (ruler_h - head_bs) / 2) - 2 * s));
        kit_next_tip("View, Pin active, Rows");
        if (kit_icon_button(ICON_MORE, "##lanes_more", KIT_GHOST, true, false, head_bs))
            ImGui::OpenPopup("##lanesmore");
    } else if (!tl.quick) {
        f32 bs = head_bs;
        bool all = !cfg.timeline_simple;
        ImGui::SetCursorScreenPos(ImVec2(origin.x + 14 * s, floorf(y_ruler + (ruler_h - bs) / 2) - 2 * s));
        kit_next_tip(all ? "View: every app in its own lane"
                         : "View: a lane per kind of sound");
        if (kit_icon_button("", "##lanes", KIT_GHOST, true, all, bs)) tl_view_flip();
        ImVec2 a = ImGui::GetItemRectMin();
        ImU32 ink = col32(all || ImGui::IsItemHovered() ? COL_TEXT : 0xc8c8c8);
        static const f32 bars[3][2] = {{5, 15}, {9, 19}, {5, 13}}; // each bar's start and end, of 24
        for (i32 k = 0; k < 3; k++) {
            f32 y = a.y + (7 + 4.5f * k) * s;
            dl->AddRectFilled(ImVec2(a.x + bars[k][0] * s, floorf(y)), ImVec2(a.x + bars[k][1] * s, floorf(y) + 2 * s), ink, 1 * s);
        }
        // Beside it Pin active, lit while on (tl_pin_update), then the rows menu: which data rows show
        ImGui::SetCursorScreenPos(ImVec2(origin.x + 14 * s + bs + 4 * s, floorf(y_ruler + (ruler_h - bs) / 2) - 2 * s));
        kit_next_tip(cfg.timeline_pin ? "Pin active: only lanes with sound here" : "Pin active: off");
        if (kit_icon_button(ICON_PIN, "##pin", KIT_GHOST, true, cfg.timeline_pin, bs)) tl_pin_flip();
        ImGui::SetCursorScreenPos(
            ImVec2(origin.x + 14 * s + 2 * (bs + 4 * s), floorf(y_ruler + (ruler_h - bs) / 2) - 2 * s));
        kit_next_tip("Rows");
        if (kit_icon_button(ICON_VIEW, "##rows", KIT_GHOST, true, false, bs)) ImGui::OpenPopup("##rowsmenu");
    }

    // --- The mouse on the bars: one invisible button, so ImGui keeps the drag even outside it ---------------------
    ImGui::SetCursorScreenPos(ImVec2(c.x0, y_ruler));
    ImGui::InvisibleButton("bar", ImVec2(c.x1 - c.x0, card_z.y - y_ruler),
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight |
                               ImGuiButtonFlags_MouseButtonMiddle);
    bool bar_hovered = ImGui::IsItemHovered();
    uit_target("Video row", ImVec2(c.x0, y_video), ImVec2(c.x1, y_video + video_h),
               (f64)(b.newest_us - c.start) / 1e6, (f64)(b.newest_us - c.start - c.span) / 1e6); // s before now
    ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
    f32 mx = io.MousePos.x < c.x0 ? c.x0 : io.MousePos.x > c.x1 ? c.x1 : io.MousePos.x;
    i64 mouse_t = tl_t(c, mx);
    i64 mouse_frame = tl_on_frame(mouse_t);
    // No position while the mouse is outside the window (WM_MOUSELEAVE): leave the drag where it was rather than
    // jumping it to the left edge.
    bool mouse_ok = ImGui::IsMousePosValid();
    // Shift and a drag anywhere draws a new selection. On the ruler its ends and the band between are taken hold
    // of (a marker first, over the band); everywhere else a press moves the playhead.
    f32 grab = wa_grab();
    bool on_ruler = io.MousePos.y >= y_ruler && io.MousePos.y < y_tracks + 2 * s;
    bool near_in = has_sel && on_ruler && fabsf(io.MousePos.x - tl_x(c, tl.sel_in)) <= grab;
    bool near_out = has_sel && on_ruler && !near_in && fabsf(io.MousePos.x - tl_x(c, tl.sel_out)) <= grab;
    bool on_band = has_sel && on_ruler && !near_in && !near_out && mark_hit < 0 && mouse_t > tl.sel_in &&
                   mouse_t < tl.sel_out;
    // The playhead kept on footage
    auto on_footage = [&](i64 t) { return tl_on_footage(b, t); };
    // An end of the in and out lands on a marker that comes close
    auto on_marker = [&](i64 t) {
        f32 best = grab;
        i64 to = t;
        for (i32 i = 0; i < mark_count; i++) {
            f32 d = fabsf(tl_x(c, marks[i].t_us) - tl_x(c, t));
            if (d <= best) { best = d; to = marks[i].t_us; }
        }
        return to;
    };
    static i64 grab_off, grab_len, grab_play;
    // Close enough to the playhead (where it was when the drag began) on screen to land on it
    auto near_play = [&](i64 t) { return fabsf(tl_x(c, t) - tl_x(c, grab_play)) <= grab; };
    // With Shift, an end of the in and out catches the nearest edge that comes close on screen: where the video or a
    // shown sound track starts or stops (gaps of up to 50 ms don't count), a game's part, a save, a marker, the
    // buffer's ends, or the playhead (where it was when the drag began).
    auto snap_edge = [&](i64 t) {
        f32 best = 10 * s;
        i64 to = t, w = (i64)(best / c.px_per_us) + 1;
        auto take = [&](i64 e) {
            f32 d = fabsf(tl_x(c, e) - tl_x(c, t));
            if (d <= best) { best = d; to = e; }
        };
        for (i32 i = tl_seg_after(b, t - w); i < b.seg_count && b.segs[i].start_us <= t + w; i++) {
            if (!i || b.segs[i].start_us - b.segs[i - 1].end_us > 50000) take(b.segs[i].start_us);
            if (i + 1 == b.seg_count || b.segs[i + 1].start_us - b.segs[i].end_us > 50000) take(b.segs[i].end_us);
        }
        for (i32 st = 0; st < b.stream_count && st < COUNT(tl.stream_row); st++) {
            if (tl.stream_row[st] < 0) continue;
            const AudioStreamInfo &info = b.streams[st];
            const AudioSeg *sg = b.audio_segs + info.first_seg;
            auto seg_end = [&](i32 j) { return sg[j].open ? ImMin(now, sg[j].start_us + 12 * TL_SEC) : sg[j].end_us; };
            for (i32 j = 0; j < info.seg_count; j++) {
                if (!j || sg[j].start_us - seg_end(j - 1) > 50000) take(sg[j].start_us);
                if (j + 1 == info.seg_count || sg[j + 1].start_us - seg_end(j) > 50000) take(seg_end(j));
            }
        }
        for (i32 i = 0; i < b.activity_count; i++)
            if (b.activity[i].exe[0]) {
                take(b.activity[i].us);
                take(i + 1 < b.activity_count ? b.activity[i + 1].us : now);
            }
        for (i32 i = 0; i < saved_count; i++) { take(saved[i].a); take(saved[i].z); }
        for (i32 i = 0; i < mark_count; i++) take(marks[i].t_us);
        take(b.oldest_us);
        take(b.newest_us);
        take(grab_play);
        return to;
    };
    if (ImGui::IsItemActivated() && b.newest_us) {
        tl.drag_x = io.MousePos.x;
        tl.dragged = false;
        tl.drag_anchor_us = mouse_frame;
        tl.drag_view_end = tl.view_end_us;
        grab_off = mouse_t - tl.sel_in;
        grab_len = tl.sel_out - tl.sel_in;
        grab_play = tl_playhead();
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) tl.drag = TL_DRAG_PAN;
        else if (near_in) tl.drag = TL_DRAG_IN;
        else if (near_out) tl.drag = TL_DRAG_OUT;
        else if (io.KeyShift) tl.drag = TL_DRAG_NEW;
        else if (mark_hit >= 0) tl.drag = TL_DRAG_MARK;
        else if (on_band) tl.drag = TL_DRAG_RANGE;
        else tl.drag = TL_DRAG_SEEK;
        if (tl.drag == TL_DRAG_PAN) {
            tl_view_hold();
            tl.drag_view_end = tl.view_end_us;
        }
        if (tl.drag == TL_DRAG_SEEK) tl.playhead_us = on_footage(mouse_t);
        if (tl.drag == TL_DRAG_MARK) tl.playhead_us = marks[mark_hit].t_us;
    }
    // Dragging an end or the band, the playhead follows the start or the end being moved so its frame shows, and goes
    // back when it's let go. The band lands on the playhead when close; with Shift an end lands on an edge.
    if (ImGui::IsItemActive() && tl.drag != TL_DRAG_NONE && mouse_ok) {
        if (fabsf(io.MousePos.x - tl.drag_x) > 4 * s) tl.dragged = true;
        bool keep = io.KeyShift;
        if (tl.drag == TL_DRAG_PAN) {
            tl.follow = false;
            tl.view_end_us = tl.drag_view_end - (i64)((f64)(io.MousePos.x - tl.drag_x) / c.px_per_us);
            tl_clamp_view(now);
            tl_view_snap();
        } else if (tl.drag == TL_DRAG_SEEK) {
            tl.playhead_us = on_footage(mouse_t);
        } else if (tl.drag == TL_DRAG_NEW && tl.dragged) {
            i64 m = on_marker(mouse_frame);
            tl.sel_in = tl.drag_anchor_us < m ? tl.drag_anchor_us : m;
            tl.sel_out = tl.drag_anchor_us < m ? m : tl.drag_anchor_us;
            tl_clamp_selection(true);
        } else if (tl.drag == TL_DRAG_RANGE && tl.dragged) {
            i64 to = tl_on_frame(mouse_t - grab_off);
            if (near_play(to)) to = grab_play;
            else if (near_play(to + grab_len)) to = grab_play - grab_len;
            if (to + grab_len > b.newest_us) to = b.newest_us - grab_len;
            if (to < b.oldest_us) to = b.oldest_us;
            tl.sel_in = to;
            tl.sel_out = to + grab_len;
            tl.playhead_us = tl.sel_in;
        } else if (tl.drag == TL_DRAG_IN) {
            i64 t = keep ? snap_edge(mouse_t) : on_marker(mouse_frame);
            tl.sel_in = t < tl.sel_out - TL_SEC ? t : tl.sel_out - TL_SEC;
            tl_clamp_selection();
            tl.playhead_us = on_footage(tl.sel_in);
        } else if (tl.drag == TL_DRAG_OUT) {
            i64 t = keep ? snap_edge(mouse_t) : on_marker(mouse_frame);
            tl.sel_out = t > tl.sel_in + TL_SEC ? t : tl.sel_in + TL_SEC;
            tl_clamp_selection();
            tl.playhead_us = on_footage(tl.sel_out);
        }
    }
    // A double-click on a save plays it from its start, once the button is let go
    static i64 play_saved_at;
    if (bar_hovered && saved_hit >= 0 && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) play_saved_at = saved[saved_hit].a;
    if (ImGui::IsItemDeactivated()) {
        bool click = !tl.dragged && mouse_ok;
        // Moving an end or the band shows its frame while dragging; the playhead stays where it was
        if (tl.drag == TL_DRAG_IN || tl.drag == TL_DRAG_OUT || tl.drag == TL_DRAG_RANGE) tl.playhead_us = grab_play;
        if (play_saved_at) {
            tl.playhead_us = play_saved_at;
            tl.marker_pick = 0;
            play_saved_at = 0;
            tl_play_stop();
            tl_play_start(tl.playhead_us);
        }
        if (click && (tl.drag == TL_DRAG_SEEK || tl.drag == TL_DRAG_NEW)) tl.marker_pick = 0;
        // A Shift drag held at any length: let go under a second, its loose end goes on to make one, the clicked
        // frame staying put
        if (tl.drag == TL_DRAG_NEW && tl.dragged && tl.sel_in && tl.sel_out - tl.sel_in < TL_SEC) {
            if (tl.sel_in < tl.drag_anchor_us) tl.sel_in = tl.sel_out - TL_SEC;
            else tl.sel_out = tl.sel_in + TL_SEC;
            tl_clamp_selection();
        }
        // Shift and a click on a game part: the selected region becomes it, or grows to take it in. A part already
        // inside it is taken out again by the nearer end moving past it (all of it, the region is cleared).
        if (click && tl.drag == TL_DRAG_NEW && game_z > game_a) {
            i64 a = tl_on_frame(game_a), z = tl_on_frame(game_z);
            bool had = tl.sel_in && tl.sel_out > tl.sel_in;
            // the part as the region would hold it: within the footage
            i64 ca = ImMax(a, b.oldest_us), cz = ImMin(z, b.newest_us);
            if (had && ca >= tl.sel_in && cz <= tl.sel_out) {
                if (ca <= tl.sel_in && cz >= tl.sel_out) tl.sel_in = tl.sel_out = 0;
                else if (ca - tl.sel_in <= tl.sel_out - cz) tl.sel_in = cz;
                else tl.sel_out = ca;
            } else {
                tl.sel_in = had && tl.sel_in < a ? tl.sel_in : a;
                tl.sel_out = had && tl.sel_out > z ? tl.sel_out : z;
            }
            tl_clamp_selection();
        }
        if (tl.drag == TL_DRAG_PAN && click && mark_hit >= 0 && mark_crowd[mark_hit] > 1) open_crowd(mark_hit);
        else if (tl.drag == TL_DRAG_PAN && click && mark_hit >= 0) { // a right (or middle) click
            mark_open = marks[mark_hit];
            tl.marker_pick = mark_open.t_us;
            ImGui::OpenPopup("##marknote");
        } else if (tl.drag == TL_DRAG_PAN && click && saved_hit >= 0) {
            i32 c = lib_find_file(saved[saved_hit].path); // the Library's menu, once it lists the save
            if (c >= 0) lib_item_menu_open(g_app.library.items[c], true);
        } else if (tl.drag == TL_DRAG_PAN && click && has_sel && mouse_t >= tl.sel_in && mouse_t <= tl.sel_out) {
            ImGui::OpenPopup("##selmenu"); // a right click on the selection
        } else if (tl.drag == TL_DRAG_MARK && click && mark_hit >= 0 && mark_crowd[mark_hit] > 1) {
            open_crowd(mark_hit);
        } else if (tl.drag == TL_DRAG_MARK && click && mark_hit >= 0) {
            tl.playhead_us = marks[mark_hit].t_us;
            tl.marker_pick = marks[mark_hit].t_us;
        } else if (tl.drag == TL_DRAG_SEEK && click && saved_hit >= 0) {
            // A click on something saved: it becomes the selection
            tl.sel_in = saved[saved_hit].a;
            tl.sel_out = saved[saved_hit].z;
            if (tl.sel_out <= tl.sel_in) tl.sel_out = tl.sel_in + TL_SEC;
            tl_clamp_selection();
            tl.playhead_us = tl.sel_in;
        } else if (click && data_hit >= 0 && (tl.drag == TL_DRAG_SEEK || tl.drag == TL_DRAG_NEW)) {
            str_set(data_open, g_tl_data.heads[data_hit].name);
            ImGui::OpenPopup("##datalist");
        }
        tl.drag = TL_DRAG_NONE;
    }
    // The wheel pans; with Alt it zooms around the mouse, with Alt and Shift around the playhead
    if (bar_hovered && io.MouseWheel != 0) {
        if (io.KeyAlt) {
            tl_zoom(pow(0.75, (f64)io.MouseWheel), io.KeyShift ? tl_playhead() : mouse_t, now);
        } else if (!io.KeyShift) { // Shift: the lanes' height (above)
            tl.follow = false;
            tl.view_end_us -= (i64)((f64)tl.view_span_us * 0.15 * io.MouseWheel);
            tl_clamp_view(now);
        }
    }
    if (tl.drag == TL_DRAG_IN || tl.drag == TL_DRAG_OUT || (bar_hovered && tl.drag == TL_DRAG_NONE && (near_in || near_out)))
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    else if (tl.drag == TL_DRAG_PAN || tl.drag == TL_DRAG_RANGE || (bar_hovered && tl.drag == TL_DRAG_NONE && on_band))
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    else if (bar_hovered && (saved_hit >= 0 || mark_hit >= 0 || (io.KeyShift && game_z > game_a)))
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    tl_ease(c.x1 - c.x0);
    set_view(); // the view may have moved: draw it where it is now
    tl.hovering = bar_hovered && tl.drag == TL_DRAG_NONE && b.newest_us;
    tl.hover_us = tl_t(c, mx);
    has_sel = tl.sel_in && tl.sel_out > tl.sel_in;
    i64 view_end = c.start + c.span;
    // The time shown on the ruler: under the mouse, or at the edge being dragged
    i64 pill_t = 0;
    if (tl.hovering) pill_t = tl.hover_us;
    else if (tl.drag == TL_DRAG_IN) pill_t = tl.sel_in;
    else if (tl.drag == TL_DRAG_OUT) pill_t = tl.sel_out;
    else if (tl.drag == TL_DRAG_RANGE) pill_t = tl.sel_in;
    else if (tl.drag == TL_DRAG_SEEK) pill_t = tl.playhead_us;
    else if (tl.drag == TL_DRAG_NEW && tl.dragged) pill_t = mouse_frame;

    // --- Track names on the left, all in the small font whatever the row's height, centred and clipped to their row.
    // A column too narrow for them shows each row's icon alone, centred, its name on hover (a tooltip, so it follows
    // the Tooltips switch).
    f32 tx = origin.x + 18 * s, th = ImGui::GetTextLineHeight();
    f32 name_w = c.x0 - 16 * s - tx;
    bool narrow = label_w < 90 * s;
    auto icon_x = [&](f32 w) { return narrow ? origin.x + floorf((label_w - 4 * s - w) / 2) : tx; };
    auto row_tip = [&](f32 y0, f32 h, const char *name) {
        if (narrow) kit_tip_rect(ImVec2(origin.x, y0), ImVec2(c.x0 - 7 * s, y0 + h), name);
    };
    // The Video row's name opens its style menu (frames or colours): lit while hovered, with a chevron at its right
    f32 vx0 = narrow ? origin.x + 8 * s : tx, vx1 = narrow ? origin.x + label_w - 12 * s : c.x0 - 16 * s;
    bool video_hot = tl.drag == TL_DRAG_NONE && ImGui::IsWindowHovered() &&
                     ImGui::IsMouseHoveringRect(ImVec2(vx0, y_video), ImVec2(vx1, y_video + video_h));
    if (video_hot)
        dl->AddRectFilled(ImVec2(vx0 - 4 * s, y_video + 1 * s), ImVec2(vx1, y_video + video_h - 1 * s),
                          col32(COL_HOVER), 4 * s);
    {
        ImGui::PushFont(g_font_small);
        f32 sh = ImGui::GetTextLineHeight();
        auto glyph = [&](f32 y, f32 h, const char *icon) {
            dl->AddText(ImVec2(icon_x(ImGui::CalcTextSize(icon).x), floorf(y + (h - sh) / 2)), col32(COL_FAINT), icon);
        };
        glyph(y_video, video_h, ICON_VIDEO);
        glyph(y_game, game_h, ICON_GAME);
        glyph(y_saved, saved_h, ICON_SAVE); // the saves' row has its icon only, no word beside its clips
        if (!narrow) dl->AddText(ImVec2(tx + 22 * s, floorf(y_game + (game_h - sh) / 2)), col32(COL_DIM), "Game");
        row_tip(y_saved, saved_h, "Saved");
        row_tip(y_game, game_h, "Game");
        row_tip(y_video, video_h, "Video");
        for (i32 k = 0; k < data_n; k++) {
            const Layer &l = g_tl_data.heads[k];
            f32 y = y_data + data_top[k], row_h = data_top[k + 1] - data_top[k];
            glyph(y, row_h, l.kind == LAYER_SPANS ? ICON_WINDOW : l.kind == LAYER_TEXT ? ICON_CHAT : ICON_SLIDERS);
            if (!narrow) {
                dl->PushClipRect(ImVec2(origin.x, y), ImVec2(c.x0, y + row_h), true);
                text_clipped(dl, ImVec2(tx + 22 * s, floorf(y + (row_h - sh) / 2)), name_w - 22 * s,
                             col32(COL_DIM), l.label);
                dl->PopClipRect();
            }
            row_tip(y, row_h, l.label);
        }
        if (!narrow)
            dl->AddText(ImVec2(tx + 22 * s, floorf(y_video + (video_h - sh) / 2)),
                        col32(video_hot ? COL_TEXT : COL_DIM), "Video");
        ImGui::PopFont();
        if (!narrow) { // as the Mic row's arrow (kit_icon_button): its size, place and ink
            f32 csz = floorf(ImMin(20 * s, video_h - 2 * s)), cy = floorf(y_video + (video_h - csz) / 2);
            ImVec2 a(vx1 - csz, cy), z(vx1, cy + csz);
            if (video_hot && ImGui::IsMouseHoveringRect(a, z)) // its button's veil, fainter while pressed
                dl->AddRectFilled(a, z, col32(COL_WHITE, ImGui::IsMouseDown(ImGuiMouseButton_Left) ? 0.064f : 0.08f),
                                  csz / 2);
            kit_icon_at(dl, ImVec2(vx1 - csz / 2, cy + csz / 2), col32(video_hot ? COL_TEXT : 0xc8c8c8), ICON_DOWN);
        }
        if (tl.drag == TL_DRAG_NONE) {
            ImGui::SetCursorScreenPos(ImVec2(vx0, y_video));
            if (ImGui::InvisibleButton("##videostyle", ImVec2(vx1 - vx0, video_h),
                                       ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight))
                ImGui::OpenPopup("##videomenu");
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            kit_tip("Thumbnails or Colours: click or right-click");
            uit_target("Video", ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
        }
    }
    dl->PushClipRect(ImVec2(origin.x, y_snd), ImVec2(c.x0, y_bottom), true);
    for (i32 k = 0; k < lanes; k++) {
        if (g_tl_pin_pos[k] < 0) continue;
        f32 y = lane_top(k), lh = g_tl_lane.h, shows = lane_shows(k);
        if (y + shows < y_snd || y > y_bottom || shows < 1) continue;
        dl->PushClipRect(ImVec2(origin.x, ImMax(y, y_snd)), ImVec2(c.x0, ImMin(y + shows, y_bottom)), true);
        uit_lane_top(lane_name(k), y, tl.lane_scroll);
        // An app's lane shows its icon (a game its art from the games database, a Discord person their picture);
        // a person without one shows a person, the mic, the sums and other apps the kind's symbol
        ID3D11ShaderResourceView *srv = 0;
        const char *sym = lane_icon(k);
        if (!summed && strcmp(tl.rows[k].exe, "mic")) {
            if (tl_row_group(tl.rows[k]) == 1) srv = game_db_icon(tl.rows[k].name);
            if (!srv) srv = app_icon(tl.rows[k].exe);
            char who[64], id[24];
            if (voicestreams_person(tl.rows[k].exe, who, sizeof who, id, sizeof id)) sym = ICON_PERSON;
        }
        bool quiet = !tl_lane_heard(k, summed);
        bool mic = summed ? k == KIND_MIC : tl.rows[k].kind == KIND_MIC;
        f32 isz = floorf(ImMin(16 * s, lh - 4 * s));
        if (srv) {
            ImVec2 ia(icon_x(isz), floorf(y + (lh - isz) / 2));
            dl->AddImage((ImTextureID)srv, ia, ImVec2(ia.x + isz, ia.y + isz), ImVec2(0, 0), ImVec2(1, 1),
                         col32(0xffffff, quiet ? 0.3f : 1));
        } else {
            ImGui::PushFont(g_font_small);
            f32 sh = ImGui::GetTextLineHeight();
            dl->AddText(ImVec2(icon_x(ImGui::CalcTextSize(sym).x), floorf(y + (lh - sh) / 2)),
                        col32(COL_FAINT, quiet ? 0.5f : 1), sym);
            ImGui::PopFont();
        }
        // At the names' right edge, on the mic's lane, which mic plays
        f32 csz = floorf(ImMin(20 * s, lh - 2 * s)), cy = floorf(y + (lh - csz) / 2);
        f32 ctl_w = narrow || !mic ? 0 : csz + 4 * s, text_w = name_w - 22 * s - ctl_w;
        // The mic's lane says which mic plays when it isn't the main one with its sound
        char mic_name[160];
        const char *name = lane_name(k);
        if (mic && tl.idx) {
            const char *pick = tl_mic_pick(*tl.idx);
            if (!strcmp(pick, "raw")) {
                snprintf(mic_name, sizeof mic_name, "%s%s", name, MIC_RAW_SUFFIX);
                name = mic_name;
            } else if (pick[0]) {
                const InputDevice *d = config_input(cfg.inputs, cfg.input_count, pick);
                input_short_name(d ? d->name : pick, mic_name, sizeof mic_name);
                name = mic_name;
            }
        }
        f32 nw = 0;
        if (!narrow) {
            ImGui::PushFont(g_font_small);
            f32 nh = ImGui::GetTextLineHeight(), ny = floorf(y + (lh - nh) / 2);
            nw = ImMin(ImGui::CalcTextSize(name).x, text_w);
            dl->PushClipRect(ImVec2(origin.x, ImMax(y, y_snd)), ImVec2(c.x0, ImMin(y + shows, y_bottom)), true);
            text_clipped(dl, ImVec2(tx + 22 * s, ny), text_w, col32(quiet ? COL_FAINT : COL_DIM), name);
            dl->PopClipRect();
            ImGui::PopFont();
        }
        // A click on the icon and name (narrow, the icon's place) mutes the lane while the timeline plays, or turns
        // it back on. Alt+click solos it or takes its solo off, so several can be soloed; Alt+double-click takes
        // every solo off. A right-click on the mic's picks which mic plays.
        f32 by0 = ImMax(y, y_snd), by1 = ImMin(y + shows, y_bottom), bw = 22 * s + ImMax(nw, 0.0f);
        f32 bx = narrow ? origin.x + 8 * s : tx;
        if (narrow) bw = label_w - 20 * s;
        if (by1 - by0 >= 1 && tl.drag == TL_DRAG_NONE) {
            ImGui::SetCursorScreenPos(ImVec2(bx, by0));
            ImGui::PushID(k);
            if (ImGui::InvisibleButton("##lanemute", ImVec2(bw, by1 - by0), ImGuiButtonFlags_MouseButtonLeft |
                                       ImGuiButtonFlags_MouseButtonRight)) {
                if (ImGui::IsMouseReleased(ImGuiMouseButton_Right)) {
                    if (mic) ImGui::OpenPopup("##micmenu");
                } else if (ImGui::GetIO().KeyAlt && ImGui::GetIO().MouseClickedLastCount[0] == 2) {
                    tl_solo_clear();
                } else if (ImGui::GetIO().KeyAlt) {
                    tl_lane_solo_toggle(k, summed);
                } else {
                    tl_lane_mute_toggle(k, summed);
                }
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            {
                char tip[256];
                snprintf(tip, sizeof tip, "%s%sClick: mute\nAlt+click: solo, several at once\nAlt+double-click: "
                         "hear every row", narrow ? lane_name(k) : "", narrow ? "\n" : "");
                kit_tip(tip);
            }
            f32 cx = c.x0 - 16 * s - csz;
            if (!narrow && cy >= y_snd && cy + csz <= y_bottom) {
                if (mic) {
                    ImGui::SetCursorScreenPos(ImVec2(cx, cy));
                    kit_next_tip("Which mic plays");
                    if (kit_icon_button(ICON_DOWN, "##micpick", KIT_GHOST, true, false, csz))
                        ImGui::OpenPopup("##micmenu");
                }
            }
            if (mic) tl_mic_menu();
            ImGui::PopID();
        }
        dl->PopClipRect();
    }
    dl->PopClipRect();
    if (scroll_most > 0) { // where the scrolled lanes are: a thin thumb at the names' left edge
        f32 track = y_bottom - y_snd, thumb = track * track / (shown * line_h);
        f32 ty = y_snd + (track - thumb) * tl.lane_scroll / scroll_most;
        dl->AddRectFilled(ImVec2(origin.x + 6 * s, ty), ImVec2(origin.x + 9 * s, ty + thumb), col32(COL_FAINT), 2 * s);
    }

    // --- The bars -------------------------------------------------------------------------------------------------
    uit_lanes_frame(now, shown, line_h);
    tl_index_catch_up(b, now);
    dl->PushClipRect(ImVec2(c.x0 - 6 * s, origin.y), ImVec2(c.x1 + 6 * s, card_z.y), true);
    f32 lane_r = 6 * s;
    dl->AddRectFilled(ImVec2(c.x0, y_saved), ImVec2(c.x1, y_saved + saved_h), col32(TL_COL_LANE), 3 * s);
    dl->AddRectFilled(ImVec2(c.x0, y_game), ImVec2(c.x1, y_game + game_h), col32(TL_COL_LANE), lane_r);
    dl->AddRectFilled(ImVec2(c.x0, y_video + 1 * s), ImVec2(c.x1, y_video + video_h - 1 * s), col32(TL_COL_LANE), lane_r);
    for (i32 k = 0; k < data_n; k++) {
        f32 y = y_data + data_top[k], row_h = data_top[k + 1] - data_top[k];
        dl->AddRectFilled(ImVec2(c.x0, y + 1 * s), ImVec2(c.x1, y + row_h - 1 * s), col32(TL_COL_LANE),
                          ImMin(lane_r, row_h / 2 - 1 * s));
    }
    // Each lane's recorded stretches: every stream's segments in it (in Simple, every app of its kind), for its
    // ground here and its bars further on
    struct LaneSpan { i64 a, z; i32 k; };
    static LaneSpan *spans;
    static i32 spans_cap;
    i32 span_count = 0;
    for (i32 st = 0; st < b.stream_count && st < COUNT(tl.stream_row); st++) {
        if (tl.stream_row[st] < 0) continue;
        i32 k = row_lane[tl.stream_row[st]];
        if (st >= g_tl_snd_streams) break;
        if (k >= lanes || g_tl_pin_pos[k] < 0) continue;
        bool live = tl_stream_live(b, st, now);
        for (i32 j = g_tl_snd_first[st]; j < g_tl_snd_first[st + 1]; j++) {
            const TlSpan &r = g_tl_snd[j];
            i64 e = tl_snd_end(r, now);
            if (live && j + 1 == g_tl_snd_first[st + 1]) e = ImMax(e, now); // past an open segment's 12 s too
            if (e < c.start || r.a > view_end) continue;
            if (span_count == spans_cap) {
                i32 cap = spans_cap ? spans_cap * 2 : 4096;
                LaneSpan *grown = (LaneSpan *)realloc(spans, cap * sizeof *spans);
                if (!grown) break;
                spans = grown;
                spans_cap = cap;
            }
            spans[span_count++] = {r.a, e, k};
        }
    }
    qsort(spans, span_count, sizeof *spans, [](const void *x, const void *y) {
        const LaneSpan &p = *(const LaneSpan *)x, &q = *(const LaneSpan *)y;
        return p.k != q.k ? p.k - q.k : p.a < q.a ? -1 : p.a > q.a ? 1 : 0;
    });
    // Each sound row's ground, under its recorded stretches only: in a gap the Timeline's own background shows
    dl->PushClipRect(ImVec2(c.x0 - 6 * s, y_snd - 4 * s), ImVec2(c.x1 + 6 * s, y_bottom), true);
    for (i32 i = 0; i < span_count;) {
        i32 k = spans[i].k;
        f32 y = lane_top(k), shows = lane_shows(k);
        while (i < span_count && spans[i].k == k) {
            i64 a = spans[i].a, z = spans[i].z;
            for (i++; i < span_count && spans[i].k == k && tl_x(c, spans[i].a) - tl_x(c, z) < 1; i++)
                z = ImMax(z, spans[i].z);
            tl_lane_ground(dl, ImMax(tl_x(c, a), c.x0), ImMin(tl_x(c, z), c.x1), y, shows, lane_col(k), s);
        }
    }
    dl->PopClipRect();

    // Which markers show their event's icon (evicons.cpp): a game's that stands alone or leads its crowd. A ruler
    // label or tick an icon or its stack would touch isn't drawn.
    static EvIcon mark_icon[COUNT(marks)];
    for (i32 i = 0; i < mark_count; i++) mark_icon[i] = mark_lead[i] == i ? evi_of_marker(marks[i].detail) : EVI_NONE;
    auto icon_near = [&](i32 i, f32 a, f32 z) { // whether [a, z] touches marker i's icon and stack
        f32 bx = tl_x(c, marks[i].t_us);
        return mark_icon[i] && a < bx + icon_r + 2 * s + stack_of(i) * stack_off && z > bx - icon_r - 2 * s;
    };

    // Ruler, ticks on round local times. Behind the tracks, every other step of local time a faint band, its tier the
    // finest wide enough, crossfading to the next as they narrow; past the top tier one even tint of half their
    // strength. A tick or label a marker's icon would touch isn't drawn on the ruler.
    {
        i64 step = tl_tick_step(c.px_per_us, 96 * s);
        i64 off = tl_utc_offset(now);
        ImGui::PushFont(g_font_small);
        f32 sh = ImGui::GetTextLineHeight();
        tl_draw_bands(dl, c.x0, c.x1, c.start, c.px_per_us, off, y_tracks, y_bottom, s);
        f32 pill_x = pill_t ? tl_x(c, pill_t) : -1e9f, pill_half = ImGui::CalcTextSize(g_app.config.clock_24h ? "00:00:00" : "00:00:00 pm").x / 2 + 10 * s;
        for (i64 t = ((c.start + off) / step + 1) * step - off; t < view_end; t += step) {
            f32 x = floorf(tl_x(c, t)) + 0.5f;
            bool under = false; // an icon's tick isn't drawn
            for (i32 i = 0; i < mark_count && !under; i++) under = icon_near(i, x, x);
            if (!under) dl->AddLine(ImVec2(x, y_ruler + ruler_h - 7 * s), ImVec2(x, y_ruler + ruler_h), col32(COL_FAINT));
            char label[16];
            SYSTEMTIME lt = local_time(t);
            if (step >= 3600 * TL_SEC && lt.wHour == 0 && lt.wMinute == 0)
                snprintf(label, sizeof label, "%d %.3s", lt.wDay, month_name(lt.wMonth));
            else tl_clock(t, step < 60 * TL_SEC, label, sizeof label);
            f32 lw = ImGui::CalcTextSize(label).x;
            if (x + 5 * s < pill_x + pill_half && x + 5 * s + lw > pill_x - pill_half) continue; // under the time pill
            bool covered = false;
            for (i32 i = 0; i < mark_count && !covered; i++) covered = icon_near(i, x + 5 * s, x + 5 * s + lw);
            if (covered) continue;
            dl->AddText(ImVec2(x + 5 * s, floorf(y_ruler + (ruler_h - 7 * s - sh) / 2)), col32(COL_DIM), label);
        }
        ImGui::PopFont();
    }

    // Video: footage as bars, gaps (lock screen, paused, Rekodr not running) empty. Over them the colour strip, or,
    // zoomed in far enough, a frame every so often: each the keyframe at a step of the time grid, so a pan keeps the
    // same frames.
    {
        f32 y, h;
        tl_video_strip(y_video, video_h, s, &y, &h);
        TlRun run = {};
        // With the colour strip on, footage whose colour isn't in yet is a faint, neutral strip the fill covers
        ImU32 col = g_app.config.timeline_colours ? col32(TL_COL_EMPTY) : col32(row_shade(ROW_VIDEO), 0.9f);
        for (i32 i = tl_span_after(g_tl_foot, g_tl_foot_count, c.start); i < g_tl_foot_count && g_tl_foot[i].a < view_end; i++)
            tl_run_add(c, &run, g_tl_foot[i].a, g_tl_foot[i].z, y, h, col);
        // The footage still being recorded, up to now (tl_live_footage)
        i64 live_from = 0;
        bool live = tl_live_footage(b, now, &live_from) && live_from < view_end;
        if (live) tl_run_add(c, &run, live_from, now, y, h, col);
        if (run.a) tl_span(c, run.a, run.z, y, h, col), uit_lane("Video", run.a, run.z);
        g_uit_seen.foot_end = live ? now : g_tl_foot_count ? g_tl_foot[g_tl_foot_count - 1].z : 0;
        g_uit_seen.live_play = tl.playhead_us ? 0 : tl.shown_play;
        g_uit_seen.drawn_at = now;
        f32 thumb_w = floorf(h * (f32)TL_FRAME_W / (f32)TL_FRAME_H);
        i64 step = tl_thumb_step((i64)((f64)thumb_w / c.px_per_us));
        if (g_app.config.timeline_colours) {
            tl_colours_want(c);
            tl_draw_colours(c, y, h, now);
        } else if (step) {
            dl->PushClipRect(ImVec2(c.x0, y), ImVec2(c.x1, y + h), true);
            for (i64 t = (c.start / step) * step; t < view_end; t += step) {
                i32 sg = tl_seg_at(b, t);
                if (sg < 0) continue;
                // Cut off where the footage ends
                i64 end = b.segs[sg].end_us;
                for (i32 k = sg + 1; k < b.seg_count && b.segs[k].start_us - end <= 50000 && end < t + step; k++) end = b.segs[k].end_us;
                f32 xa = tl_x(c, t), xb = ImMin(tl_x(c, end), xa + thumb_w);
                ImVec2 a(floorf(xa), y), z(floorf(xb), y + h);
                ID3D11ShaderResourceView *pic = tl_thumb(t);
                // Kept inside the footage bar's rounded ends where it starts or stops with the footage
                i64 run_a = b.segs[sg].start_us;
                for (i32 k = sg - 1; k >= 0 && run_a - b.segs[k].end_us <= 50000; k--) run_a = b.segs[k].start_us;
                bool at_start = tl_x(c, run_a) >= a.x - 0.5f, at_end = tl_x(c, end) <= xa + thumb_w;
                if (pic) {
                    tl_clip_rounded(dl, a.x, z.x, y, h, TL_BAR_ROUND, at_start, at_end, [&] {
                        dl->AddImage((ImTextureID)pic, a, ImVec2(a.x + thumb_w, z.y));
                    });
                    g_uit_seen.thumbs++;
                }
                dl->AddLine(ImVec2(a.x + 0.5f, y), ImVec2(a.x + 0.5f, y + h), col32(TL_COL_LANE, 0.8f));
            }
            dl->PopClipRect();
        }
        // Over the footage still being recorded, the capture's newest picture: its colour on the strip, or it in each
        // frame's place no segment has yet
        f32 lxa = live ? ImMax(tl_x(c, live_from), c.x0) : 0, lxb = live ? ImMin(tl_x(c, now), c.x1) : 0;
        if (live && lxb > lxa) {
            i32 lw, lh;
            ID3D11ShaderResourceView *lp = tl_live_picture(&lw, &lh);
            dl->PushClipRect(ImVec2(floorf(lxa), y), ImVec2(ceilf(lxb), y + h), true);
            if (!g_app.config.timeline_colours && step && lp) {
                for (i64 t = (live_from / step) * step; t < now; t += step) {
                    if (tl_seg_at(b, t) >= 0) continue; // its own frame is drawn above
                    f32 xa = floorf(tl_x(c, t));
                    dl->AddImage((ImTextureID)lp, ImVec2(xa, y), ImVec2(xa + thumb_w, y + h));
                    dl->AddLine(ImVec2(xa + 0.5f, y), ImVec2(xa + 0.5f, y + h), col32(TL_COL_LANE, 0.8f));
                }
            }
            dl->PopClipRect();
        }
    }

    // The now edge on screen moves with the clock: the next frame is drawn when it has moved a pixel (at least 16 ms
    // apart, at most the tick's second), so zoomed in it grows smoothly and zoomed out it costs next to nothing
    if (now >= c.start && now <= view_end + (i64)(1 / c.px_per_us)) {
        i64 per_px = (i64)(1 / c.px_per_us), due = now + ImClamp(per_px, (i64)16000, (i64)1000000);
        Ui &ui = g_app.ui;
        if (!ui.frame_due || due < ui.frame_due) ui.frame_due = due;
    }

    // The game being played, a band each in its own icon's colour (a grey while its icon is grey, none or not in yet)
    // with its icon on a soft shadow, and its name. Bands may overlap.
    {
        f32 y = y_game + 1 * s, h = game_h - 2 * s, isz = floorf(ImMin(16 * s, h - 2 * s));
        i64 live_from = 0;
        bool live = tl_live_footage(b, now, &live_from); // the footage still being recorded counts too
        ImGui::PushFont(g_font_small);
        for (i32 i = 0; i < b.activity_count; i++) {
            const ActivityEntry &e = b.activity[i];
            i64 end = i + 1 < b.activity_count ? b.activity[i + 1].us : now;
            if (!e.exe[0] || end < c.start || e.us > view_end) continue;
            char name[64];
            audio_display_name(g_app.config, e.exe, name, sizeof name);
            TlAppColour ac = tl_app_colour(name, e.exe);
            ID3D11ShaderResourceView *icon = ac.icon;
            ImU32 gc = col32(ac.rgb);
            // Each block drawn (the game's time with footage) carries its own label, kept inside it
            auto label = [&](TlRun r) {
                f32 xa = ImMax(tl_x(c, r.a), c.x0), xb = ImMin(tl_x(c, r.z), c.x1);
                TlLabelFit f = tl_label_fit(xa, xb, isz, s, icon != 0);
                if (f.icon) {
                    ImVec2 ia(f.icon_x, floorf(y + (h - isz) / 2));
                    dl->PushClipRect(ImVec2(xa, y), ImVec2(xb, y + h), true); // the shadow stays on the bar
                    tl_icon_shadow(dl, ia, isz, ac.rgb, s);
                    dl->PopClipRect();
                    dl->AddImage((ImTextureID)icon, ia, ImVec2(ia.x + isz, ia.y + isz));
                }
                if (f.icon || !icon)
                    text_clipped(dl, ImVec2(f.text_x, floorf(y + (h - ImGui::GetTextLineHeight()) / 2)), f.text_w,
                                col32(0xffffff), name);
            };
            TlRun gr = {};
            i64 lo = e.us > c.start ? e.us : c.start, hi = end < view_end ? end : view_end;
            for (i32 k = tl_span_after(g_tl_foot, g_tl_foot_count, lo); k < g_tl_foot_count && g_tl_foot[k].a < hi; k++) {
                i64 sa = g_tl_foot[k].a > e.us ? g_tl_foot[k].a : e.us, sz = g_tl_foot[k].z < end ? g_tl_foot[k].z : end;
                if (sz <= sa) continue;
                TlRun drawn = tl_run_add(c, &gr, sa, sz, y, h, gc);
                if (drawn.a) label(drawn);
            }
            i64 la = ImMax(live_from, e.us), lz = ImMin(now, end);
            if (live && lz > la && la < view_end) {
                TlRun drawn = tl_run_add(c, &gr, la, lz, y, h, gc);
                if (drawn.a) label(drawn);
            }
            if (gr.a) tl_span(c, gr.a, gr.z, y, h, gc), label(gr), uit_lane("Game", gr.a, gr.z);
        }
        ImGui::PopFont();
    }

    // The data rows. What is under the mouse goes in a small box by it.
    char data_pin[LAYER_NAME_MAX + LAYER_TEXT_MAX + 48] = "";
    for (i32 k = 0; k < data_n; k++) {
        const Layer &head = g_tl_data.heads[k];
        f32 y = y_data + data_top[k] + 1 * s, h = data_top[k + 1] - data_top[k] - 2 * s;
        const Layer *l = tl_data_layer(head.name);
        if (!l) continue;
        f32 mouse_x = k == data_hit && bar_hovered ? io.MousePos.x : -1e9f;
        if (l->kind == LAYER_VALUE) {
            f64 v;
            i64 open_end = g_app.recorder.recording && !tl.folder.s[0] ? now : 0;
            if (!strcmp(l->name, BUSY_LAYER)) tl_draw_busy(c, *l, y, h, s, mouse_x, open_end, &v);
            else tl_draw_value(c, *l, y, h, s, mouse_x, open_end, &v);
            if (!isnan(v)) snprintf(data_pin, sizeof data_pin, "%s  %.0f %s", head.label, v, head.unit);
        } else {
            static LayerRun runs[TL_RUNS_MAX];
            i32 n = tl_data_runs(*l, c, now, tl_col_us(c), runs, COUNT(runs));
            i32 hit = tl_draw_runs(c, runs, n, y, h, s, mouse_x, l->kind == LAYER_TEXT ? ROW_TEXT : ROW_DATA,
                                   !strcmp(l->name, "Front window"));
            for (i32 q = 0; q < n; q++) uit_lane(head.label, runs[q].a, runs[q].z);
            if (hit >= 0) {
                char len[32];
                tl_length(runs[hit].z - runs[hit].a, len, sizeof len);
                snprintf(data_pin, sizeof data_pin, "%s  %s", runs[hit].label, len);
            }
        }
    }

    if (data_pin[0]) tl_pin(ImGui::GetForegroundDrawList(), io.MousePos, s, data_pin);

    // Saved, a thin stripe at the top: sessions faint, clips solid over them
    for (i32 i = 0; i < saved_count; i++) {
        const TlSaved &v = saved[i];
        bool hot = i == saved_hit && bar_hovered;
        ImU32 col = v.session ? col32(COL_ACCENT, hot ? 0.75f : 0.4f) : col32(hot ? COL_ACCENT_HOVER : COL_ACCENT, 0.95f);
        tl_span(c, v.a, v.z, y_saved + 1 * s, saved_h - 2 * s, col);
        uit_lane("Saved", v.a, v.z);
    }

    // Sound: when each app had a stream open, faintly, and over it the loudest of the lane's apps at each moment
    g_tl_peaks_frame++;
    g_tl_sum_reads = 0;
    tl_waves_want(b, tl.idx_dir, c.start, view_end, now);
    // A column per screen pixel
    enum { TL_WAVE_COLUMNS = 8192 };
    static f32 lane_peak[COUNT(tl.rows)][TL_WAVE_COLUMNS];
    static f32 lane_cov[COUNT(tl.rows)][TL_WAVE_COLUMNS][2]; // the part of each column the lane's bars cover, x0 x1
    f32 wstep = 1;
    i32 columns = (i32)((c.x1 - c.x0) / wstep) + 1;
    if (columns > TL_WAVE_COLUMNS) columns = TL_WAVE_COLUMNS;
    memset(lane_peak, 0, lanes * sizeof lane_peak[0]);
    memset(lane_cov, 0, lanes * sizeof lane_cov[0]);
    // Where each lane's stream being written has its edge, for the line along its newest stretch; 0 = none
    static i64 lane_edge[COUNT(tl.rows)];
    memset(lane_edge, 0, lanes * sizeof lane_edge[0]);
    dl->PushClipRect(ImVec2(c.x0 - 6 * s, y_snd - 4 * s), ImVec2(c.x1 + 6 * s, y_bottom), true);
    for (i32 st = 0; st < b.stream_count && st < COUNT(tl.stream_row); st++) {
        if (tl.stream_row[st] < 0) continue;
        const AudioStreamInfo &info = b.streams[st];
        if (!info.seg_count) continue;
        const AudioSeg &last = b.audio_segs[info.first_seg + info.seg_count - 1];
        bool open = last.open || tl_stream_live(b, st, now); // still being written
        i64 st_end = open ? ImMax(now - TL_WAVE_LIVE_US, last.end_us) : last.end_us;
        if (st_end < c.start || info.start_us > view_end) continue;
        // Only the columns the stream is in
        i32 i0 = (i32)ImClamp((tl_x(c, info.start_us) - c.x0) / wstep, 0.f, (f32)columns);
        i32 i1 = (i32)ImClamp((tl_x(c, st_end) - c.x0) / wstep + 1, 0.f, (f32)columns);
        i32 k = row_lane[tl.stream_row[st]];
        if (k >= lanes || g_tl_pin_pos[k] < 0) continue;
        // A chunk just built grows in from the lane's floor
        bool growing = tl_wave_growing(info.dir);
        if (open && st_end > lane_edge[k]) lane_edge[k] = st_end;
        auto grow = [&](i64 t) {
            f32 g = growing ? tl_wave_grow(info.dir, (i32)((t - info.start_us) / WAVE_BUF_CHUNK_US)) : 1.0f;
            return open ? g * tl_wave_rise(st_end, t) : g;
        };
        // A wide view reads the stream's summary, a close one its peaks, a closer one a finer level of its chunks
        f64 col_us = (f64)wstep / c.px_per_us;
        if (col_us > 2 * TL_PEAK_COARSE * TL_PEAK_US) {
            const TlPeakSum *sum = tl_peak_sum(st, open);
            if (!sum || !sum->count) continue;
            for (i32 i = i0; i < i1; i++) {
                f32 x = c.x0 + i * wstep;
                f32 v = tl_peak_sum_in(*sum, info.start_us, tl_t(c, x), tl_t(c, x + wstep)) * grow(tl_t(c, x));
                if (v > lane_peak[k][i]) lane_peak[k][i] = v;
            }
        } else if (col_us >= 2 * TL_PEAK_US) {
            const TlPeaks *pk = tl_peaks(info, open);
            if (!pk->count) continue;
            for (i32 i = i0; i < i1; i++) {
                f32 x = c.x0 + i * wstep;
                f32 v = tl_peak_in(*pk, info.start_us, tl_t(c, x), tl_t(c, x + wstep)) * grow(tl_t(c, x));
                if (v > lane_peak[k][i]) lane_peak[k][i] = v;
            }
        } else {
            // The level with a value or two a column; the peaks show while it's read
            i32 level = 0;
            for (f64 span = col_us / 1000.0; span >= 2 && level + 1 < TL_PEAK_LEVEL; span /= 2) level++;
            const TlPeaks *pk = tl_peaks(info, open);
            i64 open_chunk = open ? (st_end - info.start_us) / WAVE_BUF_CHUNK_US : -1;
            const TlFine *f = 0;
            i64 fk = -1;
            for (i32 i = i0; i < i1; i++) {
                f32 x = c.x0 + i * wstep;
                i64 a = tl_t(c, x), z = tl_t(c, x + wstep);
                i64 k0 = (a - info.start_us) / WAVE_BUF_CHUNK_US, k1 = (z - 1 - info.start_us) / WAVE_BUF_CHUNK_US;
                if (k0 < 0) k0 = 0;
                f32 v = 0;
                bool all = true;
                for (i64 ck = k0; ck <= k1; ck++) {
                    if (ck != fk) {
                        f = tl_fine(info, (i32)ck, level, ck == open_chunk);
                        fk = ck;
                    }
                    if (!f->count) {
                        all = false;
                        continue;
                    }
                    f32 w = tl_fine_in(*f, info.start_us + ck * WAVE_BUF_CHUNK_US, a, z);
                    if (w > v) v = w;
                }
                if (!all && pk->count) {
                    f32 w = tl_peak_in(*pk, info.start_us, a, z);
                    if (w > v) v = w;
                }
                v *= grow(a);
                if (v > lane_peak[k][i]) lane_peak[k][i] = v;
            }
        }
    }
    // Each lane's bars, merged so that where streams overlap the bar is drawn once. Each bar is also marked on the
    // columns it covers, so the waveform stays inside the bars.
    for (i32 i = 0; i < span_count;) {
        i32 k = spans[i].k;
        f32 y = lane_top(k) + bar_in, h = ImMax(lane_shows(k) - 2 * bar_in, 0.f);
        ImU32 col = col32(lane_col(k), ROW_BODY_ALPHA);
        auto cover = [&](i64 ta, i64 tz) {
            f32 xa = ImMax(tl_x(c, ta), c.x0), xb = ImMin(tl_x(c, tz), c.x1);
            if (xb <= xa) return;
            for (i32 n = ImMax((i32)((xa - c.x0) / wstep), 0); n < columns; n++) {
                f32 x = c.x0 + n * wstep;
                if (x >= xb) break;
                f32 *cv = lane_cov[k][n], ca = ImMax(x, xa), cz = ImMin(x + wstep, xb);
                if (cv[1] <= cv[0]) { cv[0] = ca; cv[1] = cz; }
                else { cv[0] = ImMin(cv[0], ca); cv[1] = ImMax(cv[1], cz); }
            }
        };
        TlRun run = {};
        for (; i < span_count && spans[i].k == k; i++) {
            TlRun was = run;
            tl_run_add(c, &run, spans[i].a, spans[i].z, y, h, col);
            if (was.a && run.a != was.a) cover(was.a, was.z); // the run before was drawn
        }
        if (run.a) {
            tl_span(c, run.a, run.z, y, h, col);
            cover(run.a, run.z);
            if (uit_lanes_on()) {
                char name[80];
                snprintf(name, sizeof name, "Sound %s", lane_name(k));
                uit_lane(name, run.a, run.z);
            }
        }
    }
    // The waveform stands on the lane's floor
    g_tl_wave_end = 0;
    g_tl_wave_now = now;
    for (i32 k = 0; k < lanes; k++) {
        if (g_tl_pin_pos[k] < 0) continue;
        f32 floor_y = lane_top(k) + lane_shows(k) - lane_in - 1 * s, most = lane_shows(k) - 2 * lane_in - 2 * s;
        if (most < 1 || floor_y < y_snd || floor_y - most > y_bottom) continue;
        // The row's colour itself, the brightest of its tones
        ImU32 col = col32(lane_col(k), ROW_WAVE_ALPHA);
        // The line on top of the stretch being written: the rising part, or 24 px zoomed out, fading back
        // from the edge
        f32 x_edge = lane_edge[k] ? tl_x(c, lane_edge[k]) : 0;
        f32 line_w = lane_edge[k] ? ImMax(x_edge - tl_x(c, lane_edge[k] - (i64)TL_WAVE_RISE_US), 24 * s) : 0;
        for (i32 i = 0; i < columns; i++) {
            // Columns touch, and sound too quiet to rise a pixel draws nothing
            f32 hh = lane_peak[k][i] * most;
            const f32 *cv = lane_cov[k][i];
            if (hh < 1 * s || cv[1] <= cv[0]) continue;
            dl->AddRectFilled(ImVec2(cv[0], floor_y - hh), ImVec2(cv[1], floor_y), col);
            f32 back = x_edge - cv[1];
            if (line_w > 0 && back > -wstep && back < line_w)
                dl->AddRectFilled(ImVec2(cv[0], floor_y - hh), ImVec2(cv[1], floor_y - hh + 1 * s),
                                  col32(COL_TEXT, 0.6f * (1 - ImMax(back, 0.f) / line_w)));
            g_uit_seen.wave_cols++;
            g_tl_wave_end = ImMax(g_tl_wave_end, tl_t(c, cv[1]));
            if (uit_lanes_on()) {
                char name[80];
                snprintf(name, sizeof name, "Wave %s", lane_name(k));
                uit_lane(name, tl_t(c, cv[0]), tl_t(c, cv[1]));
            }
        }
    }

    dl->PopClipRect();

    // The future, dimmed, and the now edge
    f32 x_now = tl_x(c, now);
    if (x_now < c.x1) {
        dl->AddRectFilled(ImVec2(x_now, y_tracks), ImVec2(c.x1 + 6 * s, y_bottom), col32(COL_PANEL, 0.7f));
        dl->AddLine(ImVec2(x_now, y_tracks), ImVec2(x_now, y_bottom), col32(COL_FAINT), 1.5f * s);
    }

    // Playing In to Out: the rows and the ruler outside them darken, easing in and out over 150 ms, under the
    // handles and the playhead
    {
        f32 want = tl.playing && tl.play_range && has_sel ? 1.0f : 0.0f, step = ImGui::GetIO().DeltaTime / 0.15f;
        tl.range_dim = want > tl.range_dim ? ImMin(want, tl.range_dim + step) : ImMax(want, tl.range_dim - step);
        if (tl.range_dim > 0 && has_sel) {
            ImU32 shade = col32(0x000000, 0.45f * tl.range_dim);
            f32 xa = ImClamp(tl_x(c, tl.sel_in), c.x0, c.x1), xb = ImClamp(tl_x(c, tl.sel_out), c.x0, c.x1);
            if (xa > c.x0) dl->AddRectFilled(ImVec2(c.x0, y_ruler), ImVec2(xa, y_bottom), shade);
            if (xb < c.x1) dl->AddRectFilled(ImVec2(xb, y_ruler), ImVec2(c.x1, y_bottom), shade);
        }
        if (tl.range_dim > 0 && tl.range_dim < 1) ui_wake();
    }
    // The selection: an accent tint, a band on the ruler, and a handle on each edge
    if (has_sel) {
        bool idle = bar_hovered && tl.drag == TL_DRAG_NONE;
        wa_draw_inout(dl, tl_x(c, tl.sel_in), tl_x(c, tl.sel_out), y_ruler, y_tracks, y_bottom,
                      tl.drag == TL_DRAG_IN || (idle && near_in), tl.drag == TL_DRAG_OUT || (idle && near_out));
        // Asked to delete it: red and hatched on every row until the confirm closes
        if (tl.erase_open) {
            f32 xa = ImMax(tl_x(c, tl.sel_in), c.x0), xb = ImMin(tl_x(c, tl.sel_out), c.x1);
            if (xb > xa) {
                dl->AddRectFilled(ImVec2(xa, y_tracks), ImVec2(xb, y_bottom), col32(COL_RED, 0.28f));
                dl->PushClipRect(ImVec2(xa, y_tracks), ImVec2(xb, y_bottom), true);
                f32 step = 10 * s, hgt = y_bottom - y_tracks;
                for (f32 x = xa - hgt; x < xb; x += step)
                    dl->AddLine(ImVec2(x, y_bottom), ImVec2(x + hgt, y_tracks), col32(COL_RED, 0.45f), 1.5f * s);
                dl->PopClipRect();
            }
        }
    }

    // Spans between paired markers (a raid's start and end): a see-through band on the ruler, behind the diamonds,
    // in the start's colour.
    {
        static Marker around[1024], after[256];
        i32 nn = markers_in(c.start - TL_SPAN_MAX_US, view_end, around, COUNT(around));
        for (i32 i = 0; i < nn; i++) {
            char kind[32];
            if (!marker_detail_get(around[i].detail, "span", kind, sizeof kind) || !kind[0]) continue;
            i64 a = around[i].t_us, z = 0;
            i32 later = markers_in(a + 1, a + TL_SPAN_MAX_US, after, COUNT(after));
            if (!tl_marker_span(around[i], after, later, b.activity, b.activity_count, now, &z)) continue;
            if (z < c.start || a > view_end) continue;
            u32 rgb = MARKER_COLOURS[around[i].colour < COUNT(MARKER_COLOURS) ? around[i].colour : 0].rgb;
            mark_band(dl, ImMax(tl_x(c, a), c.x0), ImMin(tl_x(c, z), c.x1), y_ruler + ruler_h, rgb, s);
        }
    }

    // Markers: a diamond on the ruler in the marker's colour (the playhead's is a white triangle), bigger when picked
    // or under the mouse. A game's marker standing alone is its event's icon in that colour instead, and a crowd its
    // lead's icon on a stack of outlines, up and to the right behind it. The line down through the tracks shows only
    // while the mouse is on it.
    for (i32 i = 0; i < mark_count; i++) {
        if (mark_lead[i] >= 0 && mark_lead[i] != i) continue; // shown by its crowd's lead
        f32 x = floorf(tl_x(c, marks[i].t_us)) + 0.5f;
        u32 rgb = MARKER_COLOURS[marks[i].colour < COUNT(MARKER_COLOURS) ? marks[i].colour : 0].rgb;
        bool picked = marks[i].t_us == tl.marker_pick, hot = i == mark_hit;
        if (hot) dl->AddLine(ImVec2(x, y_tracks), ImVec2(x, y_bottom), col32(rgb, 0.8f), 1 * s);
        mark_draw(dl, x, y_ruler + ruler_h, mark_icon[i], rgb, mark_icon[i] ? stack_of(i) : 0, hot, picked, false, s);
    }

    // Soft edges: the rows fade into the card at a side with more footage past it (none at the buffer's start, none
    // with the now edge in view), as a list fades at its scrolled ends. Under the playhead; clicks go through.
    {
        f32 fw = floorf(32 * s);
        ImU32 solid = col32(COL_PANEL), clear = col32(COL_PANEL, 0);
        bool more_before = b.newest_us && b.oldest_us < c.start, more_after = now > view_end;
        if (more_before)
            dl->AddRectFilledMultiColor(ImVec2(c.x0, y_tracks), ImVec2(c.x0 + fw, y_bottom), solid, clear, clear,
                                        solid);
        if (more_after)
            dl->AddRectFilledMultiColor(ImVec2(c.x1 - fw, y_tracks), ImVec2(c.x1, y_bottom), clear, solid, solid,
                                        clear);
    }
    // The line under the mouse, then the playhead (where the preview comes from) over every row and it
    if (pill_t && tl.hovering) {
        f32 x = floorf(tl_x(c, pill_t)) + 0.5f;
        dl->AddLine(ImVec2(x, y_tracks), ImVec2(x, y_bottom), col32(COL_TEXT, 0.3f));
    }
    // A dragged playhead goes where this frame's mouse put it, not where the frame began
    if (tl.drag != TL_DRAG_NONE && tl.dragged) tl.shown_play = tl_playhead();
    tl_zoom_bar_draw(dl);
    i64 play = tl.shown_play;
    if (play) {
        // The glow around the line and around the head (wa_draw_playhead's shapes)
        f32 px = tl_x(c, play), lw = wa_line_w(), mid = wa_line_left(px, lw) + lw / 2;
        f32 pulse = play_pulse(tl.play_pulse_us);
        wa_draw_playhead_pulse(dl, px, y_tracks, y_bottom, pulse);
        g_uit_seen.pulse = pulse, g_uit_seen.pulse_at = ImVec2(mid, y_tracks), g_uit_seen.pulse_r = lw / 2;
        wa_draw_playhead(dl, px, y_tracks, y_bottom, tl.playhead_us ? COL_ACCENT : COL_RED);
    }
    // The time under the mouse, or at the edge being dragged, on the ruler
    {
        i64 t = pill_t;
        if (t) {
            f32 x = tl_x(c, t);
            char when[200];
            tl_clock(t, true, when, sizeof when);
            if (mark_hit >= 0 && bar_hovered) {
                tl_clock(marks[mark_hit].t_us, true, when, sizeof when);
                size_t l = strlen(when);
                snprintf(when + l, sizeof when - l, "   %s", marks[mark_hit].note[0] ? marks[mark_hit].note : "Marker");
            } else if (saved_hit >= 0 && bar_hovered) {
                size_t l = strlen(when);
                snprintf(when + l, sizeof when - l, "   %s", saved[saved_hit].name);
            }
            ImGui::PushFont(g_font_small);
            wa_pill(dl, x, y_ruler + 2 * s, c.x0, c.x1, when, col32(COL_HOVER), col32(COL_TEXT));
            ImGui::PopFont();
        }
    }
    // The picked marker's note, under the ruler
    for (i32 i = 0; i < mark_count; i++) {
        if (marks[i].t_us != tl.marker_pick || (pill_t && mark_hit == i)) continue;
        ImGui::PushFont(g_font_small);
        wa_pill(dl, tl_x(c, marks[i].t_us), y_tracks + 2 * s, c.x0, c.x1, marks[i].note[0] ? marks[i].note : "Marker",
                col32(MARKER_COLOURS[marks[i].colour < COUNT(MARKER_COLOURS) ? marks[i].colour : 0].rgb, 0.9f), col32(0x000000));
        ImGui::PopFont();
    }
    tl_crowd_list(crowd_at, crowd_open, crowd_open_n, icon_r);

    tl_data_list(c, card_z.y + 4 * s, data_open, now);

    tl_menus();
    lib_note_draw(false); // a Share's note, such as why a link can't be shared, where it was pressed
    tl_marker_note(mark_open, &mark_show_at, s, fh);
    if (!tl.loaded || !b.newest_us) {
        const char *msg = !tl.loaded ? "Reading the buffer..." : "Nothing recorded yet";
        ImVec2 sz = ImGui::CalcTextSize(msg);
        dl->AddText(ImVec2(floorf((c.x0 + c.x1 - sz.x) / 2), floorf(y_video + (video_h - th) / 2)), col32(COL_DIM), msg);
    }
    dl->PopClipRect();

    // The preview on the left, 16:9 at the top's height; the save panel fills the rest of the width, as tall, up to
    // half the width. Past that the preview's area takes the rest, the picture centred in it, and the gap between
    // them is centred under the splitter's bar.
    f32 pv_w = tl_preview_area_w(avail.x, top_h, gap, 260 * s);
    // A click on Play let go this frame (the button held, and let go over it, as it was drawn last frame) starts Play
    // before the preview draws, so its first picture is in this frame and not the next; the button doesn't act on it
    // again
    bool play_early = g_tl_play_id && ImGui::GetActiveID() == g_tl_play_id && !kit_closed_here(g_tl_play_id) &&
                      ImGui::IsMouseReleased(ImGuiMouseButton_Left) && g_tl_play_rect.Contains(io.MousePos);
    if (play_early) {
        dev_click("button", "##play");
        if (io.KeyShift) tl_play_range(now);
        else tl_play_toggle();
    }
    tl_preview(dl, top, ImVec2(pv_w, avail.y), top_h, play);
    f32 pic_w = ImMin(top_h * (f32)TL_FRAME_W / (f32)TL_FRAME_H, pv_w);
    f32 pv_h = floorf(pic_w * (f32)TL_FRAME_H / (f32)TL_FRAME_W), pv_y = top.y + floorf((top_h - pv_h) / 2);
    ImVec2 panel_a(top.x + pv_w + gap, pv_y), panel_z(top.x + avail.x, pv_y + pv_h);
    dl->AddRectFilled(panel_a, panel_z, col32(COL_PANEL), 10 * s);
    Player &pl = tl.player;

    // --- One row under the preview: Play, the playhead's time and Live on the left; In, Out, the zoom button and
    // clear on the right. Every part has its own place, so nothing moves. The saves and what's going on are in the
    // save panel.
    {
        bool busy = tl.job_edit || tl_sharing(); // waiting for the save to open the editor, or a Share's save
        bool has_video = has_sel && tl_index_current() && tl_has_video(b, tl.sel_in, tl.sel_out);
        bool can = has_video && !busy;
        f32 ty = y_tools, x = top.x, mid = floorf(ty + (fh - ImGui::GetFontSize()) / 2);
        const char *clock_w = g_app.config.clock_24h ? "00:00:00.000" : "00:00:00.000 pm";

        bool active = tl.playing || (pl.open && !pl.paused);
        ImGui::SetCursorScreenPos(ImVec2(x, ty));
        if (active) kit_next_tip("Pause", "Space");
        else kit_next_tip("Play\nPlay In to Out", "Space\nShift+Space or Shift+Click");
        if (kit_icon_button(active ? ICON_PAUSE : ICON_PLAY, "##play", KIT_PRIMARY, b.newest_us > 0) && !play_early) {
            if (ImGui::GetIO().KeyShift) tl_play_range(now);
            else tl_play_toggle();
        }
        g_tl_play_id = ImGui::GetItemID();
        g_tl_play_rect = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
        uit_target("Play", ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
        x += fh + 12 * s;
        // A time in the bar (the playhead's, In, Out), showing `shown`: a click turns it into a box to type a time in,
        // in its place. True while the box is there, so the caller leaves the text out.
        auto time_slot = [&](i32 what, f32 at, f32 w, i64 value, bool on, const char *tip, const char *shown,
                             const char *tip_keys = 0) {
            if (g_tl_edit.what == what) return true;
            ImGui::SetCursorScreenPos(ImVec2(at - 6 * s, ty));
            ImGui::PushID(what);
            bool click = ImGui::InvisibleButton("##time", ImVec2(w + 12 * s, fh)) && on;
            uit_item(what == TL_EDIT_IN ? "In time" : what == TL_EDIT_OUT ? "Out time" : "Playhead time");
            if (g_tl_time_show && what == TL_EDIT_IN && on) click = true, g_tl_time_show = false;
            ImGui::PopID();
            if (!on) return false;
            kit_tip(tip, tip_keys);
            if (ImGui::IsItemHovered())
                dl->AddRectFilled(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), col32(COL_HOVER), 6 * s);
            if (!click) return false;
            g_tl_edit = {};
            g_tl_edit.what = what;
            g_tl_edit.base = value;
            g_tl_edit.x = at - 6 * s;
            g_tl_edit.w = w + 12 * s;
            g_tl_edit.focus = true;
            str_set(g_tl_edit.text, shown);
            return true;
        };
        char when[24] = "--:--:--.---";
        if (play) tl_clock_ms(play, when, sizeof when);
        ImGui::PushFont(g_font_bold);
        f32 clock_px = ImGui::CalcTextSize(clock_w).x;
        ImGui::PopFont();
        bool typing_play =
            time_slot(TL_EDIT_PLAY, x, clock_px, play ? play : now, b.newest_us > 0, "Go to a time", when);
        ImGui::PushFont(g_font_bold);
        if (!typing_play) dl->AddText(ImVec2(x, floorf(ty + (fh - ImGui::GetFontSize()) / 2)), col32(COL_TEXT), when);
        x += clock_px + 18 * s;
        ImGui::PopFont();

        ImGui::SetCursorScreenPos(ImVec2(x, ty));
        // Live: the playhead on the newest footage, in red. Clicking or dragging the playhead leaves it.
        bool live = !tl.playhead_us;
        if (kit_toggle("##live", &live)) tl_live_set(live, now);
        kit_tip(live ? "Live: click to hold the playhead here" : "Go live", "Home");
        ImGui::SameLine(0, 6 * s);
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, col32(live ? COL_TEXT : COL_DIM));
        ImGui::TextUnformatted("Live");
        ImGui::PopStyleColor();
        // The sound: the playback volume every player shares (play_volume_control). A change made in the Library or
        // the editor is heard here at once too.
        {
            static f32 heard = -1;
            f32 vx = ImGui::GetItemRectMax().x + 18 * s, vol_w = kit_px(96);
            ImGui::SetCursorScreenPos(ImVec2(vx, ty));
            play_volume_control("tl", vol_w, fh);
            if (heard != tl_volume()) {
                heard = tl_volume();
                tl_volume_changed(false);
            }
            if (tl.player.open && tl.player.gain[0] != tl_volume()) player_gain(&tl.player, 0, tl_volume());
        }

        // The save panel. Its top row: tabs Clip and Session, the name box, the game. Under it the selection's length
        // and size, and Save; then what was saved from this footage with its order and filter, down to the bottom. A
        // running Share makes Save its Cancel (the X in its ring).
        const f32 ppad = 14 * s, sp_w = panel_z.x - panel_a.x - 2 * ppad;
        f32 sp_x = panel_a.x + ppad, sp_y = panel_a.y + ppad;
        if (g_tl_session_show) { // `show session`
            tl.save_tab = 1;
            g_tl_session_show = false;
        }
        ImGui::SetCursorScreenPos(ImVec2(sp_x, sp_y));
        // Clip or Session: the Library's Clips | Sessions switch
        static const char *const tabs[] = {ICON_VIDEO "  Clip", ICON_GAME "  Session"};
        const f32 tab_w = kit_px(2 * 104 + 4);
        if (kit_switch("##tltab", tabs, tab_w, fh, tl.save_tab == 1, COL_PANEL2, COL_HOVER, COL_OFF)) {
            tl.save_tab = tl.save_tab == 1 ? 0 : 1;
            log_line("timeline: save panel shows %s", tl.save_tab ? "session" : "clip");
        }
        bool session_tab = tl.save_tab == 1;
        f32 name_x = sp_x + tab_w + 10 * s;

        // The game the next save is filed under, at the right: the one played most until another is picked
        const f32 game_w = fh;
        f32 game_x = sp_x + sp_w - game_w;
        tl_game_picker(ImVec2(game_x, sp_y), game_w, fh);
        char game[96];
        tl_game_now(game, sizeof game);

        // The name box: the name template's name for the selection until something is name_typed in it
        char *name = session_tab ? tl.session_name : tl.clip_name;
        bool *name_typed = session_tab ? &tl.session_typed : &tl.clip_typed;
        if (!*name_typed) {
            if (has_sel) save_file_name("", game, tl.sel_in, session_tab, name, sizeof tl.clip_name);
            else name[0] = 0;
        }
        ImGui::SetCursorScreenPos(ImVec2(name_x, sp_y));
        ImGui::SetNextItemWidth(game_x - 10 * s - name_x);
        ImGui::InputText(session_tab ? "##tlname_s" : "##tlname_c", name, sizeof tl.clip_name);
        if (ImGui::IsItemEdited()) {
            *name_typed = false;
            for (const char *ch = name; *ch && !*name_typed; ch++) *name_typed = *ch != ' ';
        }
        sp_y += fh + 8 * s;

        // The selection's length and the size of its footage on the left; Save on the right. Once the selection is
        // saved (one clip, or session, per selection) it says Saved until the selection changes.
        const f32 w1 = 150 * s, save_x = sp_x + sp_w - w1;
        i32 k = session_tab ? 1 : 0;
        tl_rows_update(b);
        bool done = false;
        for (i32 i = 0; i < g_tl_row_count[k] && has_sel && !done; i++)
            done = !g_tl_rows[k][i].job && g_tl_rows[k][i].a == tl.sel_in && g_tl_rows[k][i].z == tl.sel_out;
        SaveJobView *jv = save_view(tl.job);
        bool saving = has_sel && jv && jv->state < SAVE_DONE && jv->from_us == tl.sel_in && jv->to_us == tl.sel_out &&
                      (jv->kind == SAVE_SESSION) == session_tab;
        if (has_sel) {
            char len[32], size[32], info[80];
            tl_length_tenths(tl.sel_out - tl.sel_in, len, sizeof len);
            fmt_size(tl_range_bytes(b, tl.sel_in, tl.sel_out), size, sizeof size);
            snprintf(info, sizeof info, "%s  ~%s", len, size);
            text_clipped(dl, ImVec2(sp_x, floorf(sp_y + (fh - ImGui::GetFontSize()) / 2)), save_x - 10 * s - sp_x,
                         col32(COL_DIM),
                         info);
        }
        char save_label[48];
        if (done && !saving) str_set(save_label, ICON_CHECK "  Saved");
        else str_set(save_label, session_tab ? ICON_SAVE "  Save session" : ICON_SAVE "  Save clip");
        ImVec2 save_at(save_x, sp_y);
        ImGui::SetCursorScreenPos(save_at);
        i32 sb = kit_split_button(save_label, "##tlsave", KIT_PRIMARY, ImVec2(w1, 0), can && !done && !saving,
                                  can && !saving);
        if (sb == 1 && session_tab) tl_save(SAVE_SESSION, false);
        else if (sb == 1) tl_clip_act(TL_ACT_SAVE);
        else if (sb == 2) ImGui::OpenPopup("tl_save_menu");
        // The menu opens straight under Save, from the arrow or a right-click alike
        kit_split_menu_next(save_at, w1, "tl_save_menu");
        kit_popup_style_push(6);
        if (ImGui::BeginPopup("tl_save_menu")) {
            if (kit_menu_item(ICON_EDIT, "Save and edit")) {
                if (!session_tab) tl_clip_act(TL_ACT_EDIT);
                else if (!done) tl_save(SAVE_SESSION, true);
                else
                    for (i32 i = 0; i < g_tl_row_count[1]; i++)
                        if (g_tl_rows[1][i].a == tl.sel_in && g_tl_rows[1][i].z == tl.sel_out) {
                            ui_show(SCREEN_EDITOR);
                            editor_open_file(g_tl_rows[1][i].path);
                            break;
                        }
            }
            ImGui::EndPopup();
        }
        kit_popup_style_pop();
        sp_y += fh + 12 * s;
        tl_erase_dialog();


        // The selection: a button (its place kept while there's no selection) that zooms to it and, pressed again,
        // out to the whole buffer, then In and Out, and a button to clear it
        const char *edge_w = g_app.config.clock_24h ? "00:00:00.000" : "00:00:00.000 pm";
        f32 time_w = ImGui::CalcTextSize(edge_w).x;
        f32 x_clear = top.x + avail.x - fh;
        f32 x_out = x_clear - 12 * s - time_w, x_in = x_out - 18 * s - ImGui::CalcTextSize("Out").x - 6 * s - time_w;
        f32 x_fit = x_in - 6 * s - ImGui::CalcTextSize("In").x - 12 * s - fh;
        bool all_next = tl_fit_next_all(has_sel);
        ImGui::SetCursorScreenPos(ImVec2(x_fit, ty));
        kit_next_tip(all_next ? "Show the whole timeline\nZoom to In/Out\nClose around the playhead\nZoom in\nZoom out"
                                "\nZoom around the mouse\nZoom around the playhead"
                              : "Zoom to In/Out\nShow the whole timeline\nClose around the playhead\nZoom in\nZoom out"
                                "\nZoom around the mouse\nZoom around the playhead",
                     all_next ? "\\\nCtrl+\\\nShift+\\\n+\n-\nAlt+Wheel\nAlt+Shift+Wheel"
                              : "Ctrl+\\\n\\\nShift+\\\n+\n-\nAlt+Wheel\nAlt+Shift+Wheel");
        if (kit_icon_button(all_next ? ICON_ZOOM_ALL : ICON_ZOOM_SEL, "##fit_sel")) tl_fit_press(b, has_sel, now);
        ImGui::SetCursorScreenPos(ImVec2(x_clear, ty));
        kit_next_tip("Clear the selection", "Esc");
        if (kit_icon_button(ICON_CLOSE, "##clear", KIT_GHOST, has_sel)) tl.sel_in = tl.sel_out = 0;
        {
            char a[24] = "--:--:--.---", z[24] = "--:--:--.---";
            if (has_sel) {
                tl_clock_ms(tl.sel_in, a, sizeof a);
                tl_clock_ms(tl.sel_out, z, sizeof z);
            }
            bool typing_in =
                time_slot(TL_EDIT_IN, x_in, time_w, tl.sel_in, has_sel, "Set In\nIn at the playhead", a, "\nI or Q");
            bool typing_out =
                time_slot(TL_EDIT_OUT, x_out, time_w, tl.sel_out, has_sel, "Set Out\nOut at the playhead", z,
                          "\nO or E");
            u32 ink = has_sel ? COL_TEXT : COL_FAINT;
            f32 lw = ImGui::CalcTextSize("In").x;
            dl->AddText(ImVec2(x_in - 6 * s - lw, mid), col32(COL_DIM), "In");
            if (!typing_in) dl->AddText(ImVec2(x_in, mid), col32(ink), a);
            lw = ImGui::CalcTextSize("Out").x;
            dl->AddText(ImVec2(x_out - 6 * s - lw, mid), col32(COL_DIM), "Out");
            if (!typing_out) dl->AddText(ImVec2(x_out, mid), col32(ink), z);
        }
        // The box a time is typed in, in its place in the bar (kit_clock_typed: 221514 is 22:15:14). Enter sets it;
        // one that can't be (not a time, In after Out) turns the box red and leaves it open. Esc or a click away
        // leaves the time as it was.
        if (g_tl_edit.what) {
            ImGuiStyle &st = ImGui::GetStyle();
            bool bold = g_tl_edit.what == TL_EDIT_PLAY;
            ImGui::SetCursorScreenPos(ImVec2(g_tl_edit.x, ty));
            if (g_tl_edit.focus) ImGui::SetKeyboardFocusHere();
            g_tl_edit.focus = false;
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6 * s, st.FramePadding.y));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1);
            ImGui::PushStyleColor(ImGuiCol_Border, col32(g_tl_edit.bad ? COL_RED : COL_LINE));
            if (bold) ImGui::PushFont(g_font_bold);
            ImGui::SetNextItemWidth(g_tl_edit.w);
            bool enter = ImGui::InputText("##tl_time_text", g_tl_edit.text, sizeof g_tl_edit.text,
                                          ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
            bool typing = ImGui::IsItemActive();
            if (ImGui::IsItemEdited()) g_tl_edit.bad = false;
            if (bold) ImGui::PopFont();
            ImGui::PopStyleColor();
            ImGui::PopStyleVar(2);
            KitClock typed;
            if (enter) {
                if (kit_clock_typed(g_tl_edit.text, g_app.config.clock_24h, tl_clock_of(g_tl_edit.base), &typed) &&
                    tl_edit_apply(tl_clock_us(typed, g_tl_edit.base, b.oldest_us, b.newest_us), now))
                    g_tl_edit.what = TL_EDIT_NONE;
                else g_tl_edit.bad = g_tl_edit.focus = true, g_tl_edit.armed = false;
            } else if (typing) g_tl_edit.armed = true;
            else if (g_tl_edit.armed) g_tl_edit.what = TL_EDIT_NONE; // Esc or a click away
        }

        // What's going on, along the bottom of the save panel: why Play can't, or how the last save here ended. A
        // running save shows on its row and a share on its row's Share, not here.
        f32 sx = panel_a.x + ppad, sy = panel_z.y - ppad - fh, sz = panel_z.x - ppad - fh - 6 * s - sx;
        char status[600] = "";
        u32 ink = COL_TEXT;
        const char *icon = 0;
        SaveJobView *v = save_view(tl.job);
        if (!tl_sharing() && !tl.job_edit && !tl_job_shown(v, tl.job_played)) v = 0, tl.job = 0;
        if (tl.play_error[0]) {
            str_set(status, tl.play_error);
            ink = COL_WARN;
        } else if (pl.error[0]) {
            str_set(status, pl.error);
            ink = COL_WARN;
        } else if (pl.open && !pl.loaded) {
            str_set(status, "Opening...");
        } else if (tl.erase_step != TL_ERASE_NONE) {
            if (tl.erase_step == TL_ERASE_RUNNING) str_set(status, "Deleting footage...");
            else if (tl.erase_step == TL_ERASE_DONE) str_set(status, "Footage deleted"), icon = ICON_CHECK, ink = COL_OK;
            else if (tl.erase_step == TL_ERASE_LEFT)
                str_set(status, "Some of it couldn't be deleted. Delete again to try once more"),
                    icon = ICON_WARNING, ink = COL_RED;
            else str_set(status, "Too many deletes waiting; try again"), icon = ICON_WARNING, ink = COL_RED;
        } else if (tl.note[0]) {
            str_set(status, tl.note);
            icon = tl.note_warn ? ICON_WARNING : ICON_CHECK;
            ink = tl.note_warn ? COL_WARN : COL_OK;
        } else if (v && v->state >= SAVE_DONE) {
            if (v->state == SAVE_DONE) {
                const char *file = strrchr(v->path, '\\');
                snprintf(status, sizeof status, "Saved %s", file ? file + 1 : v->path);
                icon = ICON_CHECK;
                ink = COL_OK;
            } else if (v->state == SAVE_FAILED) {
                snprintf(status, sizeof status, "Save failed: %s", v->error);
                icon = ICON_WARNING;
                ink = COL_RED;
            } else str_set(status, "Save cancelled");
        }
        if (status[0] && sz > 20 * s) {
            ImGui::PushFont(g_font_small);
            f32 sh = ImGui::GetTextLineHeight(), y = floorf(sy + (fh - sh) / 2), x2 = sx;
            if (icon) {
                dl->AddText(ImVec2(x2, y), col32(ink), icon);
                x2 += 20 * s;
            }
            text_clipped(dl, ImVec2(x2, y), sx + sz - x2, col32(icon ? COL_TEXT : ink), status);
            ImGui::PopFont();
        }

        // Under a line, what was saved from this footage with its order and filter over it, down to the bottom, or
        // to the status line while it says something
        f32 list_z = status[0] ? sy - 8 * s : panel_z.y - ppad, list_a = sp_y + fh + 6 * s;
        if (list_z > list_a + fh) {
            dl->AddLine(ImVec2(sp_x, sp_y - 6 * s), ImVec2(sp_x + sp_w, sp_y - 6 * s), col32(COL_PANEL2), 1 * s);
            tl_rows_head(ImVec2(sp_x, sp_y), sp_w);
            tl_rows_list(session_tab, ImVec2(sp_x, list_a), ImVec2(sp_x + sp_w, list_z));
        }


    }
    ImGui::SetCursorScreenPos(top);
    ImGui::Dummy(avail);
}
