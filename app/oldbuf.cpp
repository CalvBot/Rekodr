// oldbuf.cpp: old buffer folders, ones that hold Rekodr's footage but aren't the buffer now (the rows under Buffer
// folder in Options, opt_old_buffer_rows in options.cpp). They are looked for among the folders sessions point at,
// the folders the buffer has been in (buffers.txt, bufmove.cpp) and <drive>:\Rekodr\buffer on every drive that's
// there (not in a test copy). A thread checks which of them hold footage, then adds up each one's size.
//
// A folder some Rekodr is recording into (bm_in_use), or one a test copy doesn't own (test_copy_owns), is never
// listed or deleted, and the delete checks both again just before it starts. Deleting one removes only the
// buffer's own files (BM_ITEMS), then the folder if nothing else is left in it, and drops the sessions whose footage
// was there. Making one the buffer again records into it as it is (bm_pick).

enum { OB_MAX = 8, OB_CANDIDATES = 64 };

struct OldBuffer {
    Path         dir;
    volatile i64 bytes;       // its buffer files, -1 while they're being counted
    i64          drive_total; // its drive's size, 0 = not known
    bool         deleted;     // deleted while the list was shown
    bool         in_use;      // made the buffer while the list was shown
    i32          left;        // files its last delete couldn't delete
};

static struct {
    HANDLE        thread;
    volatile LONG listed;      // `items` is ready; sizes come in after
    Path          current;     // the buffer when the scan started, never listed
    Path          cand[OB_CANDIDATES];
    i32           cand_count;
    OldBuffer     items[OB_MAX];
    i32           count;
    HANDLE        del_thread;  // a delete under way
    i32           del_item;    // its row, -1 = none
    volatile i64  del_done;    // bytes deleted so far
    volatile LONG del_failed;  // files that couldn't be deleted
    const char   *del_refused; // why the delete didn't start, set by its thread
} g_ob = {0, 0, {}, {}, 0, {}, 0, 0, -1, 0, 0, 0};

static i32 sessions_unsaved_in(const Path &dir); // sessions.cpp
static bool sessions_saving_in(const Path &dir);
static i32 sessions_drop_in(const Path &dir);

static bool ob_count_one(const wchar_t *, i64 size, void *ctx)
{
    *(i64 *)ctx += size;
    return true;
}

static DWORD WINAPI ob_scan_main(void *)
{
    i32 n = 0;
    for (i32 i = 0; i < g_ob.cand_count && n < OB_MAX; i++) {
        const Path &d = g_ob.cand[i];
        if (!d.s[0] || !_wcsicmp(d.s, g_ob.current.s)) continue;
        bool seen = false;
        for (i32 j = 0; j < i && !seen; j++) seen = !_wcsicmp(g_ob.cand[j].s, d.s);
        if (seen || !test_copy_owns(d.s) || !buffer_drive_present(d) || !bm_has_buffer(d) || bm_in_use(d)) continue;
        OldBuffer &o = g_ob.items[n++];
        o = {};
        o.dir = d;
        o.bytes = -1;
        ULARGE_INTEGER total;
        if (GetDiskFreeSpaceExW(d.s, 0, &total, 0)) o.drive_total = (i64)total.QuadPart;
    }
    g_ob.count = n;
    InterlockedExchange(&g_ob.listed, 1);
    ui_wake();
    for (i32 i = 0; i < n; i++) {
        i64 sum = 0;
        bm_walk(g_ob.items[i].dir, ob_count_one, &sum);
        InterlockedExchange64(&g_ob.items[i].bytes, sum);
        ui_wake();
    }
    return 0;
}

// <drive>:\Rekodr\buffer on every fixed or removable drive, C: on; none in a test copy, which keeps to its own
// folders: the real Rekodr's buffers are never listed in it, to delete.
static i32 ob_drive_buffers(Path *out, i32 cap)
{
    DWORD drives = is_test_copy() ? 0 : GetLogicalDrives();
    i32 n = 0;
    for (i32 d = 2; d < 26 && n < cap; d++) { // A: and B: are floppy letters
        if (!(drives & (1u << d))) continue;
        wchar_t root[4] = {(wchar_t)(L'A' + d), L':', L'\\', 0};
        UINT type = GetDriveTypeW(root);
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) continue;
        out[n] = {};
        swprintf(out[n++].s, MAX_PATH, L"%c:\\" APP_NAME L"\\buffer", L'A' + d);
    }
    return n;
}

static void ob_candidate(const Path &dir)
{
    if (dir.s[0] && g_ob.cand_count < OB_CANDIDATES) g_ob.cand[g_ob.cand_count++] = dir;
}

static bool ob_busy() { return g_ob.thread && WaitForSingleObject(g_ob.thread, 0) != WAIT_OBJECT_0; }

// Looks through the candidates given with ob_candidate, on a thread.
static void ob_scan_run()
{
    if (g_ob.thread) CloseHandle(g_ob.thread);
    g_ob.current = g_app.config.buffer_dir;
    g_ob.listed = 0;
    g_ob.count = 0;
    g_ob.thread = thread_start(ob_scan_main, 0);
}

// Looks for old buffers: the folders of the sessions, buffers.txt's and Rekodr\buffer on each local drive. Not while
// a scan or a delete is under way: the list shown stays.
static void ob_scan_start()
{
    if (ob_busy() || g_ob.del_thread) return;
    g_ob.cand_count = 0;
    for (const Session &s : g_app.sessions.items)
        if (s.state != SES_FREE) ob_candidate(s.buffer);
    Path known[OB_CANDIDATES];
    i32 n = bm_known_read(known, 32);
    for (i32 i = 0; i < n; i++) ob_candidate(known[i]);
    Path roots[26];
    for (i32 i = 0, k = ob_drive_buffers(roots, 26); i < k; i++) ob_candidate(roots[i]);
    ob_scan_run();
}

// What making old buffer `i` the buffer again costs: the buffer keeps only so much (buffer_gb or buffer_hours), so
// that folder's oldest footage past it goes. *bytes is how much (-1 = not known), *sessions how many of its unsaved
// sessions lose footage. The footage's times come from the start-up read of the folder (sessions_away_index), there
// for every folder sessions are in.
static void ob_use_cost(i32 i, i64 now, i64 *bytes, i32 *sessions)
{
    const OldBuffer &o = g_ob.items[i];
    const Config &c = g_app.config;
    const BufferIdx *b = sessions_away_index(o.dir);
    *bytes = 0;
    *sessions = 0;
    i64 total = o.bytes, video = 0;
    if (b)
        for (i32 k = 0; k < b->seg_count; k++) video += b->segs[k].size;
    i64 cutoff = INT64_MIN; // footage that ends before it goes
    if (c.buffer_by_size) {
        i64 over = total - (i64)((f64)(c.buffer_gb > 0 ? c.buffer_gb : 100) * 1e9);
        if (total < 0 || over <= 0) {
            *bytes = total < 0 ? -1 : 0;
            return;
        }
        *bytes = over;
        // The video's share of what goes, oldest first: audio and webcam go alongside it
        f64 scale = video > 0 ? (f64)total / (f64)video : 0;
        i64 freed = 0;
        for (i32 k = 0; b && k < b->seg_count && freed < over; k++) {
            freed += (i64)(b->segs[k].size * scale);
            cutoff = b->segs[k].end_us;
        }
    } else {
        cutoff = now - (i64)((f64)(c.buffer_hours > 0 ? c.buffer_hours : 24) * 3600e6);
        if (!b) *bytes = -1;
        else {
            f64 scale = video > 0 && total > 0 ? (f64)total / (f64)video : 1;
            for (i32 k = 0; k < b->seg_count && b->segs[k].end_us < cutoff; k++) *bytes += (i64)(b->segs[k].size * scale);
        }
    }
    for (const Session &s : g_app.sessions.items)
        if ((s.state == SES_NOT_SAVED || s.state == SES_ASKING) && !_wcsicmp(s.buffer.s, o.dir.s) && s.start_us < cutoff)
            (*sessions)++;
}

static bool ob_delete_one(const wchar_t *rel, i64 size, void *)
{
    Path p = bm_in(g_ob.items[g_ob.del_item].dir, rel);
    if (DeleteFileW(p.s)) InterlockedAdd64(&g_ob.del_done, size);
    else if (delete_left_it()) InterlockedIncrement(&g_ob.del_failed);
    return true;
}

// Why `dir` is never deleted as an old buffer, or 0
static const char *ob_never_delete(const Path &dir)
{
    if (!test_copy_owns(dir.s)) return "a test copy deletes only its own folders";
    if (bm_in_use(dir)) return "a Rekodr is recording into it";
    return 0;
}

static DWORD WINAPI ob_delete_main(void *)
{
    const Path dir = g_ob.items[g_ob.del_item].dir;
    g_ob.del_refused = ob_never_delete(dir);
    if (g_ob.del_refused) return 0;
    play_closing_wait(5000);
    for (i32 tries = 0; tries < 5; tries++) { // a file held open is tried again for 8 s
        if (tries) Sleep(2000);
        scrub_links_let_go(); // a scrub worker keeps a big file it read open
        g_ob.del_failed = 0;
        bm_walk(dir, ob_delete_one, 0);
        if (!g_ob.del_failed) break;
    }
    bm_prune_root(dir);
    return 0;
}

// Why old buffer `i` can't be deleted or made the buffer now, or 0 when it can.
static const char *ob_blocked(i32 i)
{
    if (i < 0 || i >= g_ob.count) return "no such folder";
    const OldBuffer &o = g_ob.items[i];
    if (o.deleted || o.in_use) return "it's gone from the list";
    if (!_wcsicmp(o.dir.s, g_app.config.buffer_dir.s)) return "it's the buffer";
    if (g_ob.del_thread) return "another folder is being deleted";
    if (ob_busy()) return "its size is still being counted";
    if (bm_busy()) return "the buffer is moving";
    if (!g_app.sessions.loaded) return "the sessions aren't read yet, so some in it may not be counted";
    if (sessions_saving_in(o.dir)) return "a session in it is being saved";
    return 0;
}

// Deletes old buffer `i` on a thread (ob_tick finishes it). False, with the reason logged, when it can't now.
static bool ob_delete(i32 i)
{
    char a[MAX_PATH * 3];
    wide_to_utf8(i >= 0 && i < g_ob.count ? g_ob.items[i].dir.s : L"", a, sizeof a);
    const char *why = ob_blocked(i);
    if (!why) why = ob_never_delete(g_ob.items[i].dir);
    if (why) {
        log_line("buffer: old buffer %s not deleted: %s", a, why);
        return false;
    }
    char size[32];
    bytes_text(g_ob.items[i].bytes, size, sizeof size); // counted: ob_blocked waits for the count
    log_line("buffer: deleting old buffer %s (%s, %d unsaved sessions)", a, size, sessions_unsaved_in(g_ob.items[i].dir));
    g_ob.del_item = i;
    g_ob.del_done = 0;
    g_ob.del_failed = 0;
    g_ob.del_refused = 0;
    tl_play_let_go(); // it may have this folder's files open
    g_ob.del_thread = thread_start(ob_delete_main, 0);
    return true;
}

// Records into old buffer `i` again (bm_pick: a folder with footage of its own is switched to, nothing moved).
static bool ob_use(i32 i)
{
    if (const char *why = ob_blocked(i)) {
        log_line("buffer: old buffer not made the buffer: %s", why);
        return false;
    }
    bm_pick(g_ob.items[i].dir);
    g_ob.items[i].in_use = !_wcsicmp(g_app.config.buffer_dir.s, g_ob.items[i].dir.s);
    return g_ob.items[i].in_use;
}

// For uitest's oldbuf-held: the first old buffer's delete ended with files left, its row kept
static bool ob_first_left_shown()
{
    return !g_ob.del_thread && g_ob.count && g_ob.items[0].left && !g_ob.items[0].deleted;
}

// Main thread, once a second and while the rows are drawn: a finished delete drops the folder's sessions. One that
// left files held open keeps the row, its sessions and its place in buffers.txt, to be deleted again.
static void ob_tick()
{
    if (g_ob.del_thread) ui_wake(2); // the row follows the delete
    if (!g_ob.del_thread || WaitForSingleObject(g_ob.del_thread, 0) != WAIT_OBJECT_0) return;
    CloseHandle(g_ob.del_thread);
    g_ob.del_thread = 0;
    OldBuffer &o = g_ob.items[g_ob.del_item];
    g_ob.del_item = -1;
    char a[MAX_PATH * 3], size[32];
    wide_to_utf8(o.dir.s, a, sizeof a);
    if (g_ob.del_refused) {
        log_line("buffer: old buffer %s not deleted: %s", a, g_ob.del_refused);
        return;
    }
    bytes_text(g_ob.del_done, size, sizeof size);
    o.left = g_ob.del_failed;
    if (o.left) {
        log_line("buffer: old buffer %s: %s freed, %d files couldn't be deleted", a, size, o.left);
        o.bytes = o.bytes >= g_ob.del_done ? o.bytes - g_ob.del_done : 0;
        return;
    }
    o.deleted = true;
    i32 lost = sessions_drop_in(o.dir);
    bm_known_remove(o.dir);
    log_line("buffer: old buffer %s deleted, %s freed, %d unsaved sessions gone", a, size, lost);
}
