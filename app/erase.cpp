// Deleting a stretch of the buffer for good (the Timeline's Delete footage), on a worker thread, a stretch at a time.
//
// - Video: every segment that overlaps the stretch is deleted, so it goes in the segments' 2 s steps, rounded out.
//   A segment missing from a run reads as a gap (buffer.cpp), and saves cut gaps out.
// - Sound: saves join a stream's segments end to end, so none is deleted. Every segment that overlaps the stretch
//   is written again by an export worker with the stretch silent, exactly at its edges, and the stream's waveform
//   is zeroed there (wavefile.cpp).
// - The webcam's video (buffer\cam) goes as the screen's does.
// - An unsaved session's poster made from a deleted segment is deleted too (thumbs\posters).
// Footage still being written (the newest video segment, a stream's open sound segment) is done once ffmpeg has
// finished it: the stretch is gone over every second until 15 s after its end. A file held open is tried again each
// second for ERASE_HELD_US, and a sound segment whose silencing takes longer than g_erase_silence_ms is left as it
// was; each pass first has the scrub workers let go of the big files they keep open. The Timeline's player is told to
// close before the job starts, and the job waits for its files first. Each pass that changed something posts EV_ERASE
// (b = 0), and the end of the job posts it with b = 1 and a = how many files are still there (0: all of the stretch
// is gone).

enum { ERASE_QUEUE = 8, ERASE_DONE_MAX = 4096 };
static const i64 ERASE_LIVE_US = 15 * 1000000LL; // after a stretch's end, everything over it has been finished
static const i64 ERASE_HELD_US = 10 * 1000000LL; // how long a file held open is tried again

// How long the export worker gets to silence one segment, which takes it well under a second: past this it is
// stopped. After ERASE_STUCK_MAX of those in a job, the job silences nothing more.
static u32 g_erase_silence_ms = 30000; // the tests change it
enum { ERASE_STUCK_MAX = 3 };
static i32 g_erase_stuck; // how many in this job; the erase thread's

static bool play_closing_wait(u32 ms); // play.cpp

struct EraseJob {
    i64  from_us, to_us;
    Path buffer_dir, posters; // posters: thumbs\posters
};

struct EraseDone { // a sound segment silenced in this job
    char dir[128];
    char name[20];
    bool placed; // the silenced copy took its place; until then it waits as erase-<name>.tmp
};

static struct {
    SRWLOCK            lock;
    CONDITION_VARIABLE wake;
    HANDLE             thread; // started on first use; main thread only
    EraseJob           q[ERASE_QUEUE];
    i32                n;
    bool               busy; // a job taken from q is being done
} g_erase;

static EraseDone *erase_done_find(EraseDone *done, i32 n, const char *dir, const char *name)
{
    for (i32 i = 0; i < n; i++)
        if (!strcmp(done[i].name, name) && !strcmp(done[i].dir, dir)) return &done[i];
    return 0;
}

// A sound segment and the silenced copy made for it
static void erase_paths(const Path &dir, const char *name, Path *in, Path *tmp)
{
    wchar_t wname[32], tname[48];
    utf8_to_wide(name, wname, COUNT(wname));
    swprintf(tname, COUNT(tname), L"erase-%s.tmp", wname);
    *in = path_join(dir, wname);
    *tmp = path_join(dir, tname);
}

// Puts a segment's silenced copy in its place. False while the segment is held open.
static bool erase_place(const Path &in, const Path &tmp) { return MoveFileExW(tmp.s, in.s, MOVEFILE_REPLACE_EXISTING); }

enum EraseSilenced { ERASE_SILENCE_FAILED, ERASE_SILENCE_PLACED, ERASE_SILENCE_WAITING };

static bool erase_silence_late(void *until) { return GetTickCount64() >= *(u64 *)until; }

// Writes `file` again with [a, b] (seconds of its stream) silent, through a temp file in the same folder. The temp
// file stays (ERASE_SILENCE_WAITING) when the segment is held open, for erase_place to try again.
static EraseSilenced erase_silence(const EraseJob &j, const Path &dir, const char *name, f64 a, f64 b)
{
    if (g_erase_stuck >= ERASE_STUCK_MAX) return ERASE_SILENCE_FAILED;
    Path in, tmp;
    erase_paths(dir, name, &in, &tmp);
    static MediaJob mj;
    media_job_reset(&mj);
    // The segment's timestamps carry on from the stream's start and are kept, so `t` is a stream time.
    media_add_input(&mj, in, false)->keep_ts = true;
    char graph[160];
    snprintf(graph, sizeof graph, "[0:a]volume=enable='between(t,%.6f,%.6f)':volume=0[a]", a, b);
    mj.graph = graph;
    MediaOut *o = media_add_output(&mj, "a", false);
    str_set(o->encoder, "libopus");
    str_set(o->opts, "b=128k application=audio");
    mj.out_path = tmp;
    str_set(mj.out_format, "matroska");
    u64 until = GetTickCount64() + g_erase_silence_ms;
    mj.cancelled = erase_silence_late;
    mj.ctx = &until;
    i32 code = export_media(&mj, 0);
    if (code != 0) {
        if (code == -2) g_erase_stuck++;
        log_line("erase: couldn't silence %s: %s", name, code == -2 ? "it took too long" : mj.error);
        DeleteFileW(tmp.s);
        return ERASE_SILENCE_FAILED;
    }
    return erase_place(in, tmp) ? ERASE_SILENCE_PLACED : ERASE_SILENCE_WAITING;
}

// Zeroes the stream's waveform over the stretch, in each chunk it touches, as far as it has been written.
static void erase_peaks(const EraseJob &j, const Path &dir, const AudioStreamInfo &st)
{
    i64 a = (j.from_us - st.start_us) / WAVE_BUF_CHUNK_US, z = (j.to_us - st.start_us - 1) / WAVE_BUF_CHUNK_US;
    for (i64 n = a < 0 ? 0 : a; n <= z; n++) wave_chunk_zero(wave_chunk_path(dir, n), j.from_us, j.to_us);
}

// After a DeleteFileW that failed: the file is still there (held open, read-only or denied), not gone already
static bool delete_left_it()
{
    DWORD e = GetLastError();
    return e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND;
}

// One pass over the stretch. True when something was deleted or silenced; *open when a part of it is still being
// written; *left: the files a hold kept (segments not deleted, sound not silent yet).
static bool erase_pass(const EraseJob &j, BufferIdx *b, EraseDone *done, i32 *done_n, i32 *videos, bool *open,
                       i32 *left)
{
    scrub_links_let_go(); // a scrub worker keeps a big file it read open
    *left = 0;
    buffer_read(j.buffer_dir, b);
    bool changed = false;
    *open = false;
    Path video = path_join(j.buffer_dir, L"video"), audio = path_join(j.buffer_dir, L"audio");
    for (i32 i = 0; i < b->seg_count; i++) {
        const VideoSeg &v = b->segs[i];
        if (v.end_us <= j.from_us || v.start_us >= j.to_us) continue;
        wchar_t run[64], name[32], poster[64];
        utf8_to_wide(b->runs[v.run].name, run, COUNT(run));
        utf8_to_wide(v.name, name, COUNT(name));
        Path p = path_join(path_join(video, run), name);
        if (DeleteFileW(p.s)) {
            (*videos)++;
            changed = true;
            if (v.name[0] == 'v' && v.name[1] == '_') pv_delete(path_join(video, run), atoi(v.name + 2));
        } else if (delete_left_it()) {
            (*left)++;
        }
        swprintf(poster, COUNT(poster), L"p-%016llx.jpg", (u64)v.start_us);
        DeleteFileW(path_join(j.posters, poster).s);
    }
    // The newest video segment isn't listed until it's finished, so it's not in the index yet
    if (b->video_written_us && now_us() - b->video_written_us < 10 * 1000000LL && b->newest_us < j.to_us) *open = true;

    // The webcam's segments the same way (not counted in *videos)
    static BufferIdx cam; // the erase thread's
    buffer_read_cam(j.buffer_dir, &cam);
    Path cam_dir = path_join(j.buffer_dir, L"cam");
    for (i32 i = 0; i < cam.seg_count; i++) {
        const VideoSeg &v = cam.segs[i];
        if (v.end_us <= j.from_us || v.start_us >= j.to_us) continue;
        wchar_t run[64], name[32];
        utf8_to_wide(cam.runs[v.run].name, run, COUNT(run));
        utf8_to_wide(v.name, name, COUNT(name));
        if (DeleteFileW(path_join(path_join(cam_dir, run), name).s)) changed = true;
        else if (delete_left_it()) (*left)++;
    }
    if (cam.video_written_us && now_us() - cam.video_written_us < 10 * 1000000LL && cam.newest_us < j.to_us) *open = true;

    for (i32 s = 0; s < b->stream_count; s++) {
        const AudioStreamInfo &st = b->streams[s];
        wchar_t wdir[128];
        utf8_to_wide(st.dir, wdir, COUNT(wdir));
        Path dir = path_join(audio, wdir);
        bool touched = false;
        for (i32 k = 0; k < st.seg_count; k++) {
            const AudioSeg &g = b->audio_segs[st.first_seg + k];
            if (g.open) {
                if (g.start_us < j.to_us) {
                    *open = true;
                    touched = true; // its waveform is being written
                }
                continue;
            }
            if (g.end_us <= j.from_us || g.start_us >= j.to_us) continue;
            touched = true;
            if (EraseDone *d = erase_done_find(done, *done_n, st.dir, g.name)) {
                if (d->placed) continue;
                Path in, tmp;
                erase_paths(dir, g.name, &in, &tmp);
                if ((d->placed = erase_place(in, tmp)) != false) changed = true;
                else (*left)++;
                continue;
            }
            f64 a = (f64)(j.from_us - st.start_us) / 1e6, z = (f64)(j.to_us - st.start_us) / 1e6;
            EraseSilenced r = erase_silence(j, dir, g.name, a, z);
            if (r == ERASE_SILENCE_PLACED) changed = true;
            else (*left)++;
            if (r != ERASE_SILENCE_FAILED && *done_n < ERASE_DONE_MAX) {
                str_set(done[*done_n].dir, st.dir);
                str_set(done[*done_n].name, g.name);
                done[*done_n].placed = r == ERASE_SILENCE_PLACED;
                (*done_n)++;
            }
        }
        if (touched) erase_peaks(j, dir, st);
    }
    return changed;
}

static DWORD WINAPI erase_thread(void *)
{
    BufferIdx *b = (BufferIdx *)VirtualAlloc(0, sizeof(BufferIdx), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    EraseDone *done = (EraseDone *)malloc(ERASE_DONE_MAX * sizeof(EraseDone));
    static EraseJob j;
    for (;;) {
        AcquireSRWLockExclusive(&g_erase.lock);
        g_erase.busy = false;
        while (!g_erase.n) SleepConditionVariableSRW(&g_erase.wake, &g_erase.lock, INFINITE, 0);
        j = g_erase.q[0];
        memmove(&g_erase.q[0], &g_erase.q[1], (g_erase.n - 1) * sizeof g_erase.q[0]);
        g_erase.n--;
        g_erase.busy = true;
        ReleaseSRWLockExclusive(&g_erase.lock);

        i32 done_n = 0, videos = 0, left = b && done ? 0 : 1;
        g_erase_stuck = 0;
        if (b && done) {
            play_closing_wait(5000); // the Timeline's player reads this footage
            i64 held_until = now_us() + ERASE_HELD_US;
            for (;;) {
                bool open = false, live = now_us() < j.to_us + ERASE_LIVE_US;
                bool changed = erase_pass(j, b, done, &done_n, &videos, &open, &left);
                if (changed) {
                    buffer_read_forget(); // mid-run deletes and rewritten sound aren't seen by a read since the last
                    Event e = {};
                    e.kind = EV_ERASE;
                    event_post(e);
                }
                if (!(live && open) && !(left && now_us() < held_until)) break;
                Sleep(1000);
            }
            Path audio = path_join(j.buffer_dir, L"audio");
            for (i32 i = 0; i < done_n; i++) { // silenced copies that never took their segment's place
                if (done[i].placed) continue;
                wchar_t wdir[128];
                utf8_to_wide(done[i].dir, wdir, COUNT(wdir));
                Path in, tmp;
                erase_paths(path_join(audio, wdir), done[i].name, &in, &tmp);
                DeleteFileW(tmp.s);
            }
        }
        log_line("erase: %lld s of footage deleted, %d video segments and %d sound segments; %d files not deleted",
                 (j.to_us - j.from_us) / 1000000, videos, done_n, left);
        Event e = {};
        e.kind = EV_ERASE;
        e.a = left;
        e.b = 1;
        event_post(e);
    }
}

// Main thread: deletes [from_us, to_us) of the buffer for good. False when too many stretches are waiting.
static bool erase_start(const Path &buffer_dir, const Path &posters, i64 from_us, i64 to_us)
{
    if (to_us <= from_us) return false;
    AcquireSRWLockExclusive(&g_erase.lock);
    bool queued = g_erase.n < ERASE_QUEUE;
    if (queued) {
        EraseJob &j = g_erase.q[g_erase.n++];
        j.from_us = from_us;
        j.to_us = to_us;
        j.buffer_dir = buffer_dir;
        j.posters = posters;
        WakeConditionVariable(&g_erase.wake);
    }
    ReleaseSRWLockExclusive(&g_erase.lock);
    if (!queued) log_line("erase: too many stretches waiting; this one wasn't deleted");
    if (!g_erase.thread) g_erase.thread = thread_start(erase_thread, 0);
    return queued;
}

// A stretch is waiting or being deleted.
static bool erase_running()
{
    AcquireSRWLockShared(&g_erase.lock);
    bool r = g_erase.n > 0 || g_erase.busy;
    ReleaseSRWLockShared(&g_erase.lock);
    return r;
}
