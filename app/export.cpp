// The export worker: `rekodr.exe export`, a short-lived process for one edit, share, probe or picture, or a
// long-lived one for scrubbing and stills.
//
// Main starts it with the job on its stdin and reads its answer on its stdout pipe; its exit code is the job's, 0
// when done. A crash or a kill ends only that export, which fails cleanly in main. The worker runs below normal
// priority (idle for background scans), so recording wins, and a queued job waits its turn: one queued export runs
// at a time across every Rekodr process (per REKODR_HOME).
//
// A job starts with an ExportHead, then by kind:
//   EXPORT_MEDIA  the MediaJob, the graph's length (u32) and text. media.cpp runs it in the worker. The answer is
//                 lines: "progress <out_us> <speed>" and, if it failed, "error <why>". A job whose output is
//                 "pipe:1" (EXPORT_PIPE) writes the file itself to stdout instead, for main to read as it comes.
//   EXPORT_PROBE  a Path. The answer: ok (u8), the MediaProbe, the error (EXPORT_ERR bytes).
//   EXPORT_FRAMES a Path, at (f64), max_w, max_h and max_n (i32): media_frames. The answer: ok (u8), n, w and h
//                 (i32), the error (EXPORT_ERR bytes), then n frames, the oldest first, each its time (f64) and
//                 w * h BGRA pixels.
//   EXPORT_COLOURS n (i32) and n Paths: media_colour of each. The answer, as each is read: 8 bytes, the prominent
//                 colour's blue, green, red and 1 if read, 2 if the file has no picture to give, 0 if it couldn't be
//                 read now; then the average colour's blue, green, red and 0.
//   EXPORT_SCRUB  nothing more: then ScrubAsks, one at a time, for as long as main keeps stdin open. Each answer is a
//                 ScrubAnswer, then w * h BGRA pixels if it's ok (media.cpp's scrub_frame).

#pragma comment(lib, "pdh.lib")

// The GPUs' video encoders are busy (recording, mostly) from this much use, in percent: a re-encode is made on the
// CPU then, so recording wins.
static const f64 EXPORT_GPU_BUSY = 50;
static const i32 EXPORT_ERR = 256;
static const wchar_t EXPORT_PIPE[] = L"pipe:1";

enum ExportKind : u32 { EXPORT_MEDIA = 1, EXPORT_PROBE, EXPORT_FRAMES, EXPORT_COLOURS, EXPORT_SCRUB };

enum ExportFlags : u32 {
    EXPORT_QUEUE = 1, // wait for the export turn
    EXPORT_IDLE  = 2, // idle priority rather than below normal: a scan in the background
};

struct ExportHead {
    u32 kind, flags;
};

// Starts an export worker and sends it the job: `head`, then `n` parts. The worker's answer comes on p->out. Its
// stdin is closed after, unless `keep_in`.
static bool export_send(ExportHead head, const void *const *parts, const i32 *sizes, i32 n, Proc *p,
                        bool keep_in = false)
{
    wchar_t self[MAX_PATH];
    if (!GetModuleFileNameW(0, self, COUNT(self))) return false;
    if (!proc_start(self, L"export", PROC_STDIN | PROC_STDOUT, p)) return false;
    DWORD wrote = 0;
    bool ok = WriteFile(p->in, &head, sizeof head, &wrote, 0) && wrote == sizeof head;
    for (i32 i = 0; ok && i < n; i++)
        ok = WriteFile(p->in, parts[i], (DWORD)sizes[i], &wrote, 0) && wrote == (DWORD)sizes[i];
    if (!keep_in) proc_close_stdin(p);
    if (!ok) {
        proc_kill(p);
        proc_close(p);
        return false;
    }
    return true;
}

// Starts `j` in an export worker. With j->out_path EXPORT_PIPE, the file comes on p->out as it's written; read it
// to the end, then proc_wait. j's callbacks aren't called: export_media does that.
static bool export_media_start(const MediaJob *j, u32 flags, Proc *p)
{
    u32 graph_n = j->graph ? (u32)strlen(j->graph) : 0;
    const void *parts[] = {j, &graph_n, j->graph ? j->graph : ""};
    i32 sizes[] = {(i32)sizeof *j, (i32)sizeof graph_n, (i32)graph_n};
    return export_send({EXPORT_MEDIA, flags}, parts, sizes, 3, p);
}

// Suspends (or resumes) every thread of process `pid`: an export held for a Share (MediaJob.hold) waits so.
static void export_suspend(DWORD pid, bool suspend)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te = {sizeof te};
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid) continue;
        HANDLE t = OpenThread(THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!t) continue;
        if (suspend) SuspendThread(t);
        else ResumeThread(t);
        CloseHandle(t);
    }
    CloseHandle(snap);
}

// media_run in an export worker: the same answer (0, -2 if j->cancelled said so, else -1 with j->error), the same
// callbacks, and j->first_ms and j->ran_ms as main saw them. A crashed or killed worker fails the job, and an output
// it left behind is removed.
static i32 export_media(MediaJob *j, u32 flags)
{
    j->error[0] = 0;
    j->first_ms = j->ran_ms = 0;
    u64 started = GetTickCount64();
    Proc p;
    if (!export_media_start(j, flags, &p)) {
        str_set(j->error, "couldn't start the export worker");
        return -1;
    }
    char line[1200];
    i32 n = 0;
    bool cancelled = false;
    // Polled rather than a blocking read, so a cancel is seen within 50 ms even while the worker is quiet. While
    // j->hold says so the worker is suspended.
    for (;;) {
        if (j->hold && j->hold(j->ctx)) {
            export_suspend(p.pid, true);
            while (j->hold(j->ctx) && !(j->cancelled && j->cancelled(j->ctx))) Sleep(50);
            export_suspend(p.pid, false);
        }
        DWORD avail = 0;
        if (!PeekNamedPipe(p.out, 0, 0, 0, &avail, 0)) break; // the worker ended
        if (avail == 0) {
            if (j->cancelled && j->cancelled(j->ctx)) {
                proc_kill(&p);
                cancelled = true;
                break;
            }
            if (proc_wait(&p, 50) >= 0 && (!PeekNamedPipe(p.out, 0, 0, 0, &avail, 0) || avail == 0)) break;
            continue;
        }
        char buf[4096];
        DWORD got = 0;
        if (!ReadFile(p.out, buf, avail < sizeof buf ? avail : sizeof buf, &got, 0) || got == 0) break;
        for (DWORD k = 0; k < got; k++) {
            if (buf[k] != '\n') {
                if (n + 1 < (i32)sizeof line) line[n++] = buf[k];
                continue;
            }
            line[n] = 0;
            n = 0;
            if (starts_with(line, "progress ")) {
                char *end;
                i64 out_us = strtoll(line + 9, &end, 10);
                f64 speed = strtod(end, 0);
                if (!j->first_ms && out_us > 0) j->first_ms = GetTickCount64() - started;
                if (j->progress) j->progress(j->ctx, out_us, speed);
            } else if (starts_with(line, "error ")) {
                str_set(j->error, line + 6);
            }
        }
    }
    i32 code = proc_wait(&p, INFINITE);
    proc_close(&p);
    j->ran_ms = GetTickCount64() - started;
    // The worker exits 0 when done and 1 when media_run failed; anything else is a crash
    if (cancelled) {
        code = -2;
    } else if (code == 1) {
        if (!j->error[0]) str_set(j->error, "?");
        code = -1;
    } else if (code != 0) {
        snprintf(j->error, sizeof j->error, "the export stopped (0x%08x)", (u32)code);
        code = -1;
    }
    if (code != 0 && j->out_path.s[0] && wcscmp(j->out_path.s, EXPORT_PIPE)) DeleteFileW(j->out_path.s);
    return code;
}

// Reads the worker's whole answer into memory from malloc (free() it), its length in *n. Past `timeout_ms` the
// worker is killed. The worker's exit code, or -1.
static i32 export_answer(Proc &p, u32 timeout_ms, u8 **out, i64 *n)
{
    *out = 0;
    *n = 0;
    i64 cap = 0;
    u64 deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(p.out, 0, 0, 0, &avail, 0)) break; // ended
        if (avail == 0) {
            if (GetTickCount64() > deadline) {
                proc_kill(&p);
                break;
            }
            if (proc_wait(&p, 5) >= 0 && (!PeekNamedPipe(p.out, 0, 0, 0, &avail, 0) || avail == 0)) break;
            continue;
        }
        if (*n + avail > cap) {
            cap = (*n + avail) * 2 + 4096;
            u8 *grown = (u8 *)realloc(*out, cap);
            if (!grown) {
                proc_kill(&p);
                break;
            }
            *out = grown;
        }
        DWORD got = 0;
        if (!ReadFile(p.out, *out + *n, avail, &got, 0) || got == 0) break;
        *n += got;
    }
    i32 code = proc_wait(&p, 1000);
    if (code < 0) proc_kill(&p);
    proc_close(&p);
    return code;
}

// media_probe in an export worker, waiting at most 20 s.
static bool export_probe(const Path &path, MediaProbe *out, char *err, i32 err_cap)
{
    memset(out, 0, sizeof *out);
    err[0] = 0;
    Proc p;
    const void *parts[] = {&path};
    i32 sizes[] = {(i32)sizeof path};
    if (!export_send({EXPORT_PROBE, 0}, parts, sizes, 1, &p)) {
        snprintf(err, err_cap, "couldn't start the export worker");
        return false;
    }
    u8 *a;
    i64 n;
    export_answer(p, 20000, &a, &n);
    bool ok = false;
    if (n == 1 + (i64)sizeof *out + EXPORT_ERR) {
        ok = a[0] != 0;
        memcpy(out, a + 1, sizeof *out);
        snprintf(err, err_cap, "%s", (const char *)a + 1 + sizeof *out);
    } else {
        snprintf(err, err_cap, "the probe stopped");
    }
    free(a);
    return ok;
}

static bool export_read(HANDLE from, void *b, i64 n);

// media_frames in an export worker, read as it comes. There is no time limit: the worker ends once it has read up
// to `at_s`, and Rekodr's job object (proc.cpp) ends it with Rekodr. The frames are in order, out->first 0.
static bool export_frames(const Path &path, f64 at_s, i32 max_w, i32 max_h, i32 max_n, MediaFrames *out, char *err,
                          i32 err_cap)
{
    *out = {};
    err[0] = 0;
    Proc p;
    const void *parts[] = {&path, &at_s, &max_w, &max_h, &max_n};
    i32 sizes[] = {(i32)sizeof path, (i32)sizeof at_s, (i32)sizeof max_w, (i32)sizeof max_h, (i32)sizeof max_n};
    if (!export_send({EXPORT_FRAMES, 0}, parts, sizes, 5, &p)) {
        snprintf(err, err_cap, "couldn't start the export worker");
        return false;
    }
    u8 ok = 0;
    i32 n = 0, w = 0, h = 0;
    char why[EXPORT_ERR] = {};
    bool read = export_read(p.out, &ok, 1) && export_read(p.out, &n, sizeof n) && export_read(p.out, &w, sizeof w) &&
                export_read(p.out, &h, sizeof h) && export_read(p.out, why, sizeof why);
    why[EXPORT_ERR - 1] = 0;
    if (!read) snprintf(err, err_cap, "the frames read stopped");
    else if (!ok || n < 1 || w < 1 || h < 1) snprintf(err, err_cap, "%s", why[0] ? why : "no frames");
    else {
        out->t = (f64 *)malloc(sizeof(f64) * n);
        out->px = (u8 *)malloc((size_t)n * w * h * 4);
        out->cap = n;
        out->w = w;
        out->h = h;
        if (!out->t || !out->px) snprintf(err, err_cap, "no room for %d frames of %dx%d", n, w, h);
        while (out->t && out->px && out->n < n && export_read(p.out, &out->t[out->n], sizeof(f64)) &&
               export_read(p.out, media_frames_at(*out, out->n), (i64)w * h * 4))
            out->n++;
        if (out->n < n) {
            if (!err[0]) snprintf(err, err_cap, "the frames read stopped after %d of %d", out->n, n);
            media_frames_free(out);
        }
    }
    if (proc_wait(&p, 1000) < 0) proc_kill(&p);
    proc_close(&p);
    return out->n > 0;
}

// media_colour of each of `n` files (at most EXPORT_COLOURS_MAX) in one idle export worker. out[i] is 0 for a file
// it couldn't read, else 0xff000000 | the colour as 0xRRGGBB; `each` (when given) gets each one as it comes, in order.
// False if the worker stopped before the end.
static const i32 EXPORT_COLOURS_MAX = 64;
// export_colours' answer for a file with no picture to give (0: one that couldn't be read now)
static const u32 EXPORT_COLOUR_NONE = 0x01000000;

// The colours of `n` files (EXPORT_COLOURS), each as it's read to `each` and into out: its prominent colour
// (0xff000000 | 0xRRGGBB, EXPORT_COLOUR_NONE or 0) and its average (0xff000000 | 0xRRGGBB, or 0).
static bool export_colours(const Path *files, i32 n, u32 (*out)[2],
                           void (*each)(i32 i, u32 prom, u32 avg, void *ctx) = 0, void *ctx = 0)
{
    memset(out, 0, sizeof(u32) * 2 * n);
    Proc p;
    const void *parts[] = {&n, files};
    i32 sizes[] = {(i32)sizeof n, (i32)sizeof(Path) * n};
    if (n < 1 || n > EXPORT_COLOURS_MAX || !export_send({EXPORT_COLOURS, EXPORT_IDLE}, parts, sizes, 2, &p))
        return false;
    i32 got = 0;
    u8 c[8];
    for (; got < n && export_read(p.out, c, 8); got++) {
        if (c[3] == 1) {
            out[got][0] = 0xff000000u | (u32)c[2] << 16 | (u32)c[1] << 8 | c[0];
            out[got][1] = 0xff000000u | (u32)c[6] << 16 | (u32)c[5] << 8 | c[4];
        } else if (c[3] == 2) out[got][0] = EXPORT_COLOUR_NONE;
        if (each) each(got, out[got][0], out[got][1], ctx);
    }
    if (proc_wait(&p, 1000) < 0) proc_kill(&p);
    proc_close(&p);
    return got == n;
}

// A long-lived scrub worker (EXPORT_SCRUB) and the lock its users take turns on. It starts on the first ask, ends
// after SCRUB_IDLE_MS without one, starts again when it has died, and is killed if an ask takes SCRUB_STUCK_MS.
struct ScrubLink {
    SRWLOCK     lock;
    Proc        proc;
    u64         last_ms;         // when the last ask ended
    volatile u64 asked_ms;       // when the ask under way was sent, 0 with none
    volatile bool killed;        // the janitor ended it in an ask
};

static const u32 SCRUB_IDLE_MS = 30000, SCRUB_STUCK_MS = 15000;

// The Timeline's stills and every player's scrubbing share this one
static ScrubLink g_scrub;

static struct {
    SRWLOCK    lock;
    ScrubLink *links[8];
    i32        n;
    HANDLE     thread;
} g_scrub_links;

static void scrub_link_close(ScrubLink *l)
{
    if (!l->proc.process) return;
    proc_close_stdin(&l->proc); // the worker ends at the end of its stdin
    if (proc_wait(&l->proc, 2000) < 0) proc_kill(&l->proc);
    proc_close(&l->proc);
}

static DWORD WINAPI scrub_janitor(void *)
{
    for (;;) {
        Sleep(2000);
        u64 now = GetTickCount64();
        AcquireSRWLockShared(&g_scrub_links.lock);
        for (i32 i = 0; i < g_scrub_links.n; i++) {
            ScrubLink *l = g_scrub_links.links[i];
            if (TryAcquireSRWLockExclusive(&l->lock)) {
                if (l->proc.process && now - l->last_ms > SCRUB_IDLE_MS) scrub_link_close(l);
                ReleaseSRWLockExclusive(&l->lock);
            } else {
                u64 asked = l->asked_ms;
                if (asked && now - asked > SCRUB_STUCK_MS) { // the asker holds the lock and the handle open
                    l->killed = true;
                    proc_kill(&l->proc);
                }
            }
        }
        ReleaseSRWLockShared(&g_scrub_links.lock);
    }
}

// Asks `l`'s worker for a frame, waiting for the answer: its pixels in *px from malloc (free() them). False with
// ans->err if there's no frame.
static bool scrub_ask(ScrubLink *l, const ScrubAsk &asked, ScrubAnswer *ans, u8 **px)
{
    *px = 0;
    *ans = {};
    ScrubAsk a = asked;
    a.cache_mb = g_app.config.scrub_cache_mb;
    a.light = scrub_light();
    AcquireSRWLockExclusive(&g_scrub_links.lock);
    bool known = false;
    for (i32 i = 0; i < g_scrub_links.n; i++) known |= g_scrub_links.links[i] == l;
    if (!known && g_scrub_links.n < COUNT(g_scrub_links.links)) g_scrub_links.links[g_scrub_links.n++] = l;
    if (!g_scrub_links.thread) g_scrub_links.thread = thread_start(scrub_janitor, 0);
    ReleaseSRWLockExclusive(&g_scrub_links.lock);

    AcquireSRWLockExclusive(&l->lock);
    bool answered = false;
    l->killed = false;
    for (i32 tries = 0; tries < 2 && !answered && !l->killed; tries++) {
        if (!l->proc.process && !export_send({EXPORT_SCRUB, 0}, 0, 0, 0, &l->proc, true)) break;
        l->asked_ms = GetTickCount64();
        DWORD wrote = 0;
        answered = WriteFile(l->proc.in, &a, sizeof a, &wrote, 0) && wrote == sizeof a &&
                   export_read(l->proc.out, ans, sizeof *ans);
        if (answered && ans->ok) {
            i64 n = (i64)ans->w * ans->h * 4;
            *px = n > 0 ? (u8 *)malloc((size_t)n) : 0;
            answered = *px && export_read(l->proc.out, *px, n);
        }
        l->asked_ms = 0;
        if (!answered) { // it died, or was ended: a new one, once
            free(*px);
            *px = 0;
            proc_kill(&l->proc);
            proc_close(&l->proc);
        }
    }
    l->last_ms = GetTickCount64();
    ReleaseSRWLockExclusive(&l->lock);
    if (!answered) {
        *ans = {};
        snprintf(ans->err, sizeof ans->err, "the scrub worker stopped");
    }
    ans->err[sizeof ans->err - 1] = 0;
    return answered && ans->ok;
}

// What `l`'s worker holds at max_w x max_h (ScrubAsk.list), into out: how many, or -1 when no worker runs (none is
// started for this) or it didn't answer.
static i32 scrub_kept(ScrubLink *l, i32 max_w, i32 max_h, ScrubKept *out, i32 cap)
{
    if (!TryAcquireSRWLockExclusive(&l->lock)) return -1; // asked for a frame right now: next time
    i32 n = -1;
    if (l->proc.process) {
        ScrubAsk a = {};
        a.max_w = max_w, a.max_h = max_h, a.list = 1;
        ScrubAnswer ans = {};
        DWORD wrote = 0;
        l->asked_ms = GetTickCount64();
        if (WriteFile(l->proc.in, &a, sizeof a, &wrote, 0) && wrote == sizeof a &&
            export_read(l->proc.out, &ans, sizeof ans) && ans.ok && ans.w >= 0) {
            static ScrubKept all[256];
            i32 got = ImMin(ans.w, (i32)COUNT(all));
            if (ans.w <= (i32)COUNT(all) && (!got || export_read(l->proc.out, all, (i64)got * (i64)sizeof all[0]))) {
                n = ImMin(got, cap);
                memcpy(out, all, (size_t)n * sizeof *out);
            }
        }
        l->asked_ms = 0;
        if (n < 0) { // it died: the next frame's ask starts another
            proc_kill(&l->proc);
            proc_close(&l->proc);
        }
    }
    ReleaseSRWLockExclusive(&l->lock);
    return n;
}

static bool export_past(void *deadline) { return GetTickCount64() > *(u64 *)deadline; }

// One JPEG at `jpg` from the video of `src`: the first picture the filter chain `vf` ("" for none) gives from what is
// read from seek_us (MEDIA_NONE: the start) for duration_us (0: to the end), keyframes alone with keys_only. `q` is
// the JPEG's quantizer, 2 (best) to 31. Stopped after timeout_ms. False, and no file, if it fails.
static bool export_jpeg(const Path &src, i64 seek_us, i64 duration_us, bool keys_only, const char *vf, i32 q,
                        u32 timeout_ms, const Path &jpg)
{
    MediaJob *j = (MediaJob *)malloc(sizeof *j);
    if (!j) return false;
    media_job_reset(j);
    MediaIn *in = media_add_input(j, src, false);
    in->seek_us = seek_us;
    in->duration_us = duration_us;
    in->keys_only = keys_only;
    char graph[512];
    snprintf(graph, sizeof graph, "[0:v]%s%sformat=yuvj420p,trim=end_frame=1[v]", vf, vf[0] ? "," : "");
    j->graph = graph;
    MediaOut *o = media_add_output(j, "v", false);
    str_set(o->encoder, "mjpeg");
    snprintf(o->opts, sizeof o->opts, "flags=+qscale global_quality=%d", q * FF_QP2LAMBDA);
    j->out_path = jpg;
    str_set(j->out_format, "mjpeg");
    u64 deadline = GetTickCount64() + timeout_ms;
    j->cancelled = export_past;
    j->ctx = &deadline;
    i32 code = export_media(j, 0);
    if (code != 0) log_line("export: no JPEG from %ls: %s", src.s, code == -2 ? "it took too long" : j->error);
    free(j);
    return code == 0 && GetFileAttributesW(jpg.s) != INVALID_FILE_ATTRIBUTES;
}

// A strip of `frames` pictures `width` wide, side by side, spread evenly over `duration_us` of `src`, as one JPEG at
// `jpg`. Each picture is the first keyframe at or after its place, read with a seek and keyframes alone, at most
// `look_us` past it, so a long file costs `frames` short reads rather than a decode of the whole file. False, and no
// file, if any place has no keyframe that close or it takes longer than timeout_ms.
static bool export_strip(const Path &src, i64 duration_us, i32 frames, i32 width, i64 look_us, u32 timeout_ms,
                         const Path &jpg)
{
    MediaJob *j = (MediaJob *)malloc(sizeof *j);
    if (!j) return false;
    media_job_reset(j);
    char graph[8192];
    i32 n = 0;
    for (i32 k = 0; k < frames; k++) {
        MediaIn *in = media_add_input(j, src, false);
        if (!in) break;
        in->seek_us = (i64)((k + 0.5) * duration_us / frames);
        in->duration_us = look_us;
        in->keys_only = true;
        n += snprintf(graph + n, sizeof graph - n, "[%d:v]scale=%d:-2:flags=bilinear,trim=end_frame=1,setpts=PTS-STARTPTS[s%d];",
                      k, width, k);
    }
    for (i32 k = 0; k < frames; k++) n += snprintf(graph + n, sizeof graph - n, "[s%d]", k);
    snprintf(graph + n, sizeof graph - n, "hstack=inputs=%d,format=yuvj420p,trim=end_frame=1[v]", frames);
    j->graph = graph;
    MediaOut *o = media_add_output(j, "v", false);
    str_set(o->encoder, "mjpeg");
    snprintf(o->opts, sizeof o->opts, "flags=+qscale global_quality=%d", 6 * FF_QP2LAMBDA);
    j->out_path = jpg;
    str_set(j->out_format, "mjpeg");
    j->below_normal = true;
    u64 deadline = GetTickCount64() + timeout_ms;
    j->cancelled = export_past;
    j->ctx = &deadline;
    i32 code = export_media(j, 0);
    if (code != 0) log_line("export: no strip from %ls: %s", src.s, code == -2 ? "it took too long" : j->error);
    free(j);
    return code == 0 && GetFileAttributesW(jpg.s) != INVALID_FILE_ATTRIBUTES;
}

// How busy the GPUs' video encoders are, in percent: the busiest encoder engine's use by every process together,
// over a quarter second, from Windows' GPU Engine counters. 0 when the counters can't be read.
static f64 gpu_encode_load()
{
    PDH_HQUERY q;
    if (PdhOpenQueryW(0, 0, &q) != ERROR_SUCCESS) return 0;
    PDH_HCOUNTER c;
    f64 busiest = 0;
    if (PdhAddEnglishCounterW(q, L"\\GPU Engine(*engtype_VideoEncode)\\Utilization Percentage", 0, &c) ==
            ERROR_SUCCESS &&
        PdhCollectQueryData(q) == ERROR_SUCCESS) {
        Sleep(250);
        DWORD size = 0, count = 0;
        PdhCollectQueryData(q);
        if (PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &size, &count, 0) == PDH_MORE_DATA && size) {
            PDH_FMT_COUNTERVALUE_ITEM_W *items = (PDH_FMT_COUNTERVALUE_ITEM_W *)malloc(size);
            if (PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &size, &count, items) == ERROR_SUCCESS) {
                // An instance is one process on one engine, "pid_<n>_luid_<adapter>_phys_<n>_eng_<n>_engtype_...":
                // an engine's use is the sum over the instances sharing the part from "luid_"
                const wchar_t *engines[32];
                f64 use[32];
                i32 n = 0;
                for (DWORD i = 0; i < count; i++) {
                    if (items[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA) continue;
                    const wchar_t *key = wcsstr(items[i].szName, L"luid_");
                    if (!key) continue;
                    i32 e = 0;
                    while (e < n && wcscmp(engines[e], key)) e++;
                    if (e == n) {
                        if (n == COUNT(engines)) continue;
                        engines[n] = key, use[n++] = 0;
                    }
                    use[e] += items[i].FmtValue.doubleValue;
                }
                for (i32 e = 0; e < n; e++)
                    if (use[e] > busiest) busiest = use[e];
            }
            free(items);
        }
    }
    PdhCloseQuery(q);
    return busiest > 100 ? 100 : busiest;
}

// ---------------------------------------------------------------------------------------------------------------
// The worker's side.

static void export_put(const void *b, i64 n)
{
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    const u8 *at = (const u8 *)b;
    while (n > 0) {
        DWORD wrote = 0, part = n > (1 << 20) ? 1 << 20 : (DWORD)n;
        if (!WriteFile(out, at, part, &wrote, 0) || !wrote) return;
        at += wrote;
        n -= wrote;
    }
}

// One line to main, on stdout.
static void export_say(const char *fmt, ...)
{
    char line[1200];
    va_list args;
    va_start(args, fmt);
    i32 n = vsnprintf(line, sizeof line - 1, fmt, args);
    va_end(args);
    if (n < 0) return;
    if (n > (i32)sizeof line - 2) n = (i32)sizeof line - 2;
    for (i32 i = 0; i < n; i++)
        if (line[i] == '\n' || line[i] == '\r') line[i] = ' ';
    line[n++] = '\n';
    export_put(line, n);
}

// Reads exactly n bytes of the job from stdin.
// Reads n bytes from a pipe. False when it ends first.
static bool export_read(HANDLE in, void *b, i64 n)
{
    u8 *at = (u8 *)b;
    while (n > 0) {
        DWORD got = 0, part = n > (1 << 20) ? 1 << 20 : (DWORD)n;
        if (!ReadFile(in, at, part, &got, 0) || !got) return false;
        at += got;
        n -= got;
    }
    return true;
}

static bool export_get(void *b, i64 n) { return export_read(GetStdHandle(STD_INPUT_HANDLE), b, n); }

static void export_progress(void *, i64 out_us, f64 speed) { export_say("progress %lld %.3f", out_us, speed); }

// The workers' log: export.log in the local folder, beside main's, every worker appending. A line starts with
// "export <worker's process id>", which is the job's id.
static void export_log_init()
{
    Path dir = g_app.paths.local_dir;
    SHCreateDirectoryExW(0, dir.s, 0);
    log_open(dir, L"export");
}

// A crash in the worker: export-crash-*.dmp beside main's, a report pair, and the export fails in main.
static LONG WINAPI export_on_crash(EXCEPTION_POINTERS *info)
{
    u32 code = (u32)info->ExceptionRecord->ExceptionCode;
    log_line("export %lu: crashed (0x%08x at %p)", GetCurrentProcessId(), code,
             info->ExceptionRecord->ExceptionAddress);
    Path dump = diag_dump(info, L"crash");
    log_line("dump: %ls", dump.s);
    if (code != EXCEPTION_STACK_OVERFLOW) {
        diag_init(); // symbols load only now: a worker starts often and rarely crashes
        log_line("export: it was at:");
        diag_log_stack(GetCurrentThread(), *info->ContextRecord, false);
    }
    log_flush();
    diag_report(info, L"crash");
    log_flush();
    return EXCEPTION_EXECUTE_HANDLER;
}

// A media job: media_run, its progress and error to main.
static i32 export_media_job(DWORD id, u64 started)
{
    static MediaJob j;
    u32 graph_n = 0;
    if (!export_get(&j, sizeof j) || !export_get(&graph_n, sizeof graph_n) || graph_n > (64u << 20)) {
        log_line("export %lu: the job is incomplete", id);
        return -1;
    }
    char *graph = (char *)malloc(graph_n + 1);
    if (!graph || !export_get(graph, graph_n)) {
        log_line("export %lu: the job is incomplete", id);
        free(graph);
        return -1;
    }
    graph[graph_n] = 0;
    j.graph = graph_n ? graph : 0;
    bool piped = !wcscmp(j.out_path.s, EXPORT_PIPE);
    j.cancelled = 0;
    j.hold = 0;
    j.progress = piped ? 0 : export_progress; // a piped job's stdout is the file
    j.ctx = 0;
    const wchar_t *slash = wcsrchr(j.out_path.s, L'\\');
    log_line("export %lu: media to %ls (%s), %d in, %d out", id, slash ? slash + 1 : j.out_path.s, j.out_format,
             j.in_count, j.out_count);
    i32 code = media_run(&j);
    free(graph);
    if (code != 0) {
        log_line("export %lu: failed: %s", id, j.error);
        if (!piped) export_say("error %s", j.error[0] ? j.error : "?");
    }
    log_line("export %lu: media ended with %d after %llu ms", id, code, GetTickCount64() - started);
    return code == 0 ? 0 : 1;
}

static i32 export_probe_job(DWORD id)
{
    static Path path;
    static MediaProbe pr;
    char err[EXPORT_ERR] = {};
    if (!export_get(&path, sizeof path)) return -1;
    u8 ok = media_probe(path, &pr, err, sizeof err);
    if (!ok) log_line("export %lu: probe of %ls failed: %s", id, path.s, err);
    export_put(&ok, 1);
    export_put(&pr, sizeof pr);
    export_put(err, sizeof err);
    return ok ? 0 : 1;
}

static i32 export_frames_job(DWORD id)
{
    static Path path;
    f64 at = 0;
    i32 max_w = 0, max_h = 0, max_n = 0;
    char err[EXPORT_ERR] = {};
    if (!export_get(&path, sizeof path) || !export_get(&at, sizeof at) || !export_get(&max_w, sizeof max_w) ||
        !export_get(&max_h, sizeof max_h) || !export_get(&max_n, sizeof max_n))
        return -1;
    MediaFrames m;
    u8 ok = media_frames(path, at, max_w, max_h, max_n, &m, err, sizeof err);
    if (!ok) log_line("export %lu: frames of %ls before %.3f failed: %s", id, path.s, at, err);
    export_put(&ok, 1);
    export_put(&m.n, sizeof m.n);
    export_put(&m.w, sizeof m.w);
    export_put(&m.h, sizeof m.h);
    export_put(err, sizeof err);
    for (i32 i = 0; i < m.n; i++) {
        f64 t = media_frames_t(m, i);
        export_put(&t, sizeof t);
        export_put(media_frames_at(m, i), (i64)m.w * m.h * 4);
    }
    media_frames_free(&m);
    return ok ? 0 : 1;
}

static i32 export_colours_job(DWORD id)
{
    static Path files[EXPORT_COLOURS_MAX];
    i32 n = 0;
    if (!export_get(&n, sizeof n) || n < 1 || n > EXPORT_COLOURS_MAX || !export_get(files, (i64)sizeof(Path) * n))
        return -1;
    u64 started = GetTickCount64();
    i32 read = 0;
    for (i32 i = 0; i < n; i++) {
        u8 c[8] = {};
        char err[EXPORT_ERR];
        bool none;
        c[3] = media_colour(files[i], c, c + 4, err, sizeof err, &none) ? 1 : none ? 2 : 0;
        if (c[3] != 1) log_line("export %lu: colour of %ls failed: %s", id, files[i].s, err);
        read += c[3] == 1;
        export_put(c, 8);
    }
    log_line("export %lu: %d of %d colours in %llu ms", id, read, n, GetTickCount64() - started);
    return 0;
}

// Scrubbing: asks answered one by one until main closes stdin.
static i32 export_scrub_job(DWORD id)
{
    static ScrubState s;
    static ScrubAsk a;
    u32 n = 0, failed = 0;
    u64 busy_ms = 0;
    bool pool = spool_count() > 0;
    while (export_get(&a, sizeof a)) {
        u64 t0 = GetTickCount64();
        ScrubAnswer ans;
        if (a.list) { // what's held, no frame
            static ScrubKept kept[256];
            ans = {};
            ans.ok = 1;
            ans.w = scrub_kept_list(&s, a.max_w, a.max_h, kept, COUNT(kept));
            export_put(&ans, sizeof ans);
            if (ans.w) export_put(kept, (i64)ans.w * (i64)sizeof kept[0]);
            continue;
        }
        if (pool || a.pool) {
            u8 *px = 0;
            bool got = spool_frame(a, &ans, &px);
            busy_ms += GetTickCount64() - t0;
            n++;
            if (!got) failed++;
            export_put(&ans, sizeof ans);
            if (got) export_put(px, (i64)ans.w * ans.h * 4);
            free(px);
            continue;
        }
        const ScrubShot *k = scrub_frame(&s, a, &ans);
        busy_ms += GetTickCount64() - t0;
        n++;
        if (!k) {
            failed++;
            log_line("export %lu: scrub of %ls at %.3f failed: %s", id, a.file.s, a.at, ans.err);
        }
        export_put(&ans, sizeof ans);
        if (k) export_put(k->px, (i64)k->w * k->h * 4);
    }
    log_line("export %lu: scrub: %u frames (%u failed), %llu ms busy", id, n, failed, busy_ms);
    if (g_spool.n)
        log_line("export %lu: scrub pool: %u walks, %u seeks, %u taken from other work, %u dropped, %d closed idle, "
                 "%d held back by the cap or the GPU's load", id, g_spool.walks, g_spool.seeks, g_spool.retargets,
                 g_spool.cancels, g_spool.closes, g_spool.held);
    scrub_free(&s);
    return 0;
}

// The worker: reads the job, waits for its turn if it's queued, runs it and answers.
// The worker ends with Rekodr: main's job object (proc.cpp) kills it, and should the worker not be in the job
// (assigning it failed), this thread ends it once the process that started it is gone.
static DWORD WINAPI export_parent_watch(void *parent)
{
    WaitForSingleObject((HANDLE)parent, INFINITE);
    log_line("export %lu: Rekodr ended: stopping", GetCurrentProcessId());
    log_flush();
    TerminateProcess(GetCurrentProcess(), 1);
    return 0;
}

static void export_watch_parent()
{
    DWORD self = GetCurrentProcessId(), parent_id = 0;
    // ntdll's process information: PROCESS_BASIC_INFORMATION's last field is the parent's id
    struct BasicInfo {
        LONG      exit;
        void     *peb;
        ULONG_PTR affinity;
        LONG      priority;
        ULONG_PTR id, parent;
    } bi = {};
    typedef LONG(WINAPI * QueryFn)(HANDLE, ULONG, void *, ULONG, ULONG *);
    QueryFn query = (QueryFn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess");
    if (query && query(GetCurrentProcess(), 0, &bi, sizeof bi, 0) >= 0) parent_id = (DWORD)bi.parent;
    HANDLE parent = parent_id ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, parent_id) : 0;
    // A process id is used again once its process is gone: the parent started before this worker, or it's gone
    FILETIME pc, me, x1, x2, x3;
    if (parent && GetProcessTimes(parent, &pc, &x1, &x2, &x3) && GetProcessTimes(GetCurrentProcess(), &me, &x1, &x2,
                                                                                  &x3) &&
        CompareFileTime(&pc, &me) > 0) {
        CloseHandle(parent);
        parent = 0;
    }
    if (!parent) {
        log_line("export %lu: Rekodr is gone already: stopping", self);
        log_flush();
        TerminateProcess(GetCurrentProcess(), 1);
    }
    HANDLE th = CreateThread(0, 0, export_parent_watch, parent, 0, 0);
    if (th) CloseHandle(th);
}

static i32 export_work()
{
    // A crash ends the worker quietly, with no Windows dialog; main fails the export. Its children inherit this.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    g_diag_role = L"export-";
    g_app.paths.local_dir = local_dir_from_env();
    export_log_init();
    SetUnhandledExceptionFilter(export_on_crash);
    export_watch_parent();
    DWORD id = GetCurrentProcessId();
    ExportHead head = {};
    if (!export_get(&head, sizeof head) || head.kind < EXPORT_MEDIA || head.kind > EXPORT_SCRUB) {
        log_line("export %lu: the job is incomplete", id);
        return -1;
    }
    // Its threads and children start at its priority too
    SetPriorityClass(GetCurrentProcess(), head.flags & EXPORT_IDLE ? IDLE_PRIORITY_CLASS : BELOW_NORMAL_PRIORITY_CLASS);

    // The turn is a mutex; Windows releases it when the worker ends, a kill included
    u64 asked = GetTickCount64();
    if (head.flags & EXPORT_QUEUE) {
        wchar_t turn_name[64] = L"Local\\rekodr.export";
        if (u32 h = test_home_hash()) swprintf(turn_name, COUNT(turn_name), L"Local\\rekodr.export.%08x", h);
        HANDLE turn = CreateMutexW(0, FALSE, turn_name);
        if (turn) WaitForSingleObject(turn, INFINITE);
    }
    u64 started = GetTickCount64();
    static const char *kinds[] = {"", "media", "probe", "frames", "colours", "scrub"};
    log_line("export %lu: %s, flags %u, waited %llu ms for the turn", id, kinds[head.kind], head.flags,
             started - asked);
    switch (head.kind) {
    case EXPORT_MEDIA: return export_media_job(id, started);
    case EXPORT_PROBE: return export_probe_job(id);
    case EXPORT_FRAMES: return export_frames_job(id);
    case EXPORT_COLOURS: return export_colours_job(id);
    default: return export_scrub_job(id);
    }
}

// `rekodr.exe export`: true if `command` is it, with the worker's exit code in `code`.
static bool export_command(const char *command, i32 *code)
{
    if (strcmp(command, "export")) return false;
    *code = export_work();
    return true;
}
