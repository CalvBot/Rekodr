// bufmove.cpp: moving the buffer to another folder (the Buffer folder setting).
//
// Only the buffer's own things move: video, audio, cam, activity.tsv and focus.tsv (BM_ITEMS). On the same drive
// the recording and the audio writers stop for a moment (the hold), the items are renamed into the new folder and
// the setting switches. Elsewhere the player is asked first (bm_draw_row in options.cpp): Move copies while
// recording goes on into the old folder, file by file and checked by size, each folder's list.csv last; then a
// brief hold copies what changed meanwhile, the setting switches, and only then are the old files with a checked
// copy deleted. A file is copied under a .part name and renamed when whole, so a copy cut off by closing or a crash
// is never taken for a finished one. Start empty switches at once and leaves the old folder as it is, to be deleted by the player's click.
//
// buffer-move.txt in the local folder names the move while it runs. A Rekodr closed mid-copy carries on at the next
// start; one closed after the switch deletes the old copies then. The old files stay until the switch is saved.

static const wchar_t *const BM_ITEMS[] = {L"video", L"audio", L"cam", L"activity.tsv", L"focus.tsv"};

enum BmPhase : LONG {
    BM_IDLE,
    BM_SIZING, // counting the footage before asking
    BM_ASK,    // Move / Start empty / Cancel
    BM_RENAME, // same drive: hold, rename, switch
    BM_COPY,   // copying while recording goes on, then the hold
    BM_DELETE, // the switch is done: deleting the old files that have a checked copy
    BM_OLD,    // deleting the old buffer that Start empty left
};

enum BmResult : LONG { BM_RES_NONE, BM_RES_OK, BM_RES_FULL, BM_RES_FAILED, BM_RES_CANCELLED };

struct BufMove {
    volatile LONG phase;
    Path          from, to;
    volatile i64  total, done; // bytes to copy (or found, while sizing), and copied
    i64           free;        // free bytes on the new folder's drive, -1 = unknown
    bool          same_drive;
    volatile LONG cancel;      // CopyFileEx's cancel flag: the player cancelled
    volatile LONG result;      // what the thread ended with
    char          fail[200];   // what went wrong, for the thread's result
    char          note[200];   // shown on the Buffer row until the next pick
    HANDLE        thread;
    volatile i64  old_bytes;   // the old buffer Start empty left (Config.buffer_old), -1 while counting
    u32           hold;        // the hold's number while this move holds the writers
};
static BufMove g_bm = {BM_IDLE, {}, {}, 0, 0, -1, false, 0, 0, "", "", 0, -1, 0};

static Path bm_state_file() { return path_join(g_app.paths.local_dir, L"buffer-move.txt"); }

static void bm_state_write(const Path &from, const Path &to)
{
    FILE *f = _wfopen(bm_state_file().s, L"wb");
    if (!f) return;
    char a[MAX_PATH * 3], b[MAX_PATH * 3];
    wide_to_utf8(from.s, a, sizeof a);
    wide_to_utf8(to.s, b, sizeof b);
    fprintf(f, "%s\n%s\n", a, b);
    fclose(f);
}

static bool bm_state_read(Path *from, Path *to)
{
    FILE *f = _wfopen(bm_state_file().s, L"rb");
    if (!f) return false;
    char a[MAX_PATH * 3] = "", b[MAX_PATH * 3] = "";
    bool ok = fgets(a, sizeof a, f) && fgets(b, sizeof b, f);
    fclose(f);
    if (!ok) return false;
    utf8_to_wide(trim(a), from->s, MAX_PATH);
    utf8_to_wide(trim(b), to->s, MAX_PATH);
    return from->s[0] && to->s[0];
}

// ---------------------------------------------------------------------------------------------------------------
// Walking the buffer's items

// Calls fn for every file under dir\rel (rel "" for dir itself), files before folders and each folder's list.csv
// after its other files. Stops when fn returns false; returns false then.
typedef bool (*BmFileFn)(const wchar_t *rel, i64 size, void *ctx);

static bool bm_walk_dir(const Path &root, const wchar_t *rel, BmFileFn fn, void *ctx)
{
    wchar_t pattern[MAX_PATH];
    swprintf(pattern, MAX_PATH, L"%s\\%s\\*", root.s, rel);
    WIN32_FIND_DATAW fd;
    for (i32 pass = 0; pass < 3; pass++) { // files, list.csv, folders
        HANDLE h = FindFirstFileExW(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, 0, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) return true;
        bool go = true;
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            bool dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, list = !_wcsicmp(fd.cFileName, L"list.csv");
            if (pass != (dir ? 2 : list ? 1 : 0)) continue;
            wchar_t sub[MAX_PATH];
            swprintf(sub, MAX_PATH, L"%s\\%s", rel, fd.cFileName);
            if (dir) go = bm_walk_dir(root, sub, fn, ctx);
            else go = fn(sub, ((i64)fd.nFileSizeHigh << 32) | fd.nFileSizeLow, ctx);
        } while (go && FindNextFileW(h, &fd));
        FindClose(h);
        if (!go) return false;
    }
    return true;
}

// Every file of the buffer's items in root, as "video\run\v_00001.mkv" and the like.
static bool bm_walk(const Path &root, BmFileFn fn, void *ctx)
{
    for (const wchar_t *item : BM_ITEMS) {
        Path p = path_join(root, item);
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (!GetFileAttributesExW(p.s, GetFileExInfoStandard, &a)) continue;
        bool go = (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                      ? bm_walk_dir(root, item, fn, ctx)
                      : fn(item, ((i64)a.nFileSizeHigh << 32) | a.nFileSizeLow, ctx);
        if (!go) return false;
    }
    return true;
}

static i64 bm_size_of(const wchar_t *path)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &a) || (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return -1;
    return ((i64)a.nFileSizeHigh << 32) | a.nFileSizeLow;
}

static Path bm_in(const Path &root, const wchar_t *rel)
{
    Path p = {};
    swprintf(p.s, MAX_PATH, L"%s\\%s", root.s, rel);
    return p;
}

// Whether a folder holds any of the buffer's items
static bool bm_has_buffer(const Path &dir)
{
    for (const wchar_t *item : BM_ITEMS)
        if (GetFileAttributesW(path_join(dir, item).s) != INVALID_FILE_ATTRIBUTES) return true;
    return false;
}

// Removes the empty folders under dir\rel and then dir\rel itself, if it is empty.
static void bm_prune_dirs(const Path &root, const wchar_t *rel)
{
    wchar_t pattern[MAX_PATH], sub[MAX_PATH];
    swprintf(pattern, MAX_PATH, L"%s\\%s\\*", root.s, rel);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, 0, 0);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
                continue;
            swprintf(sub, MAX_PATH, L"%s\\%s", rel, fd.cFileName);
            bm_prune_dirs(root, sub);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(bm_in(root, rel).s);
}

// Removes the buffer's empty item folders in root, then root itself when nothing else is left in it.
static void bm_prune_root(const Path &root)
{
    for (const wchar_t *item : BM_ITEMS) bm_prune_dirs(root, item);
    RemoveDirectoryW(root.s);
}

// ---------------------------------------------------------------------------------------------------------------
// The hold: the capture and the audio writers stop and stay stopped, with every file closed (recorder.cpp, audio.cpp)

static u32 g_bm_hold_number;

static bool bm_hold_begin(u32 *number)
{
    *number = ++g_bm_hold_number;
    InterlockedExchange(&g_buffer_hold, (LONG)*number);
    recorder_wake();
    u64 until = GetTickCount64() + 30000;
    while (GetTickCount64() < until) {
        bool rec = !g_rec.recorder_thread || InterlockedCompareExchange(&g_rec_held, 0, 0) == (LONG)*number;
        bool aw = InterlockedCompareExchange(&g_aw_held, 0, 0) == (LONG)*number;
        if (rec && aw) return true;
        Sleep(100);
    }
    return false;
}

static void bm_hold_end()
{
    InterlockedExchange(&g_buffer_hold, 0);
    recorder_wake();
}

// ---------------------------------------------------------------------------------------------------------------
// The threads

struct BmCopy {
    BufMove *m;
    bool     hard;       // the second pass: every file must end up with a checked copy
    i32      failed_err; // GetLastError of the copy that failed
    Path     failed_at;
};

static DWORD CALLBACK bm_progress(LARGE_INTEGER, LARGE_INTEGER done, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD,
                                  HANDLE, HANDLE, void *ctx)
{
    i64 *last = (i64 *)ctx;
    InterlockedAdd64(&g_bm.done, done.QuadPart - *last);
    *last = done.QuadPart;
    return PROGRESS_CONTINUE;
}

static bool bm_count_one(const wchar_t *rel, i64 size, void *ctx)
{
    BufMove *m = (BufMove *)ctx;
    if (bm_size_of(bm_in(m->to, rel).s) != size) InterlockedAdd64(&m->total, size);
    return !m->cancel;
}

static bool bm_copy_one(const wchar_t *rel, i64 size, void *ctx)
{
    BmCopy *c = (BmCopy *)ctx;
    if (c->m->cancel) return false;
    Path src = bm_in(c->m->from, rel), dst = bm_in(c->m->to, rel);
    if (bm_size_of(dst.s) == size) return true;
    Path parent = dst;
    wchar_t *slash = wcsrchr(parent.s, L'\\');
    if (slash) *slash = 0;
    SHCreateDirectoryExW(0, parent.s, 0);
    // CopyFileEx sizes the file before writing it: a copy cut off midway would have the right size
    Path part = dst;
    wcscat_s(part.s, L".part");
    i64 last = 0;
    BOOL ok = CopyFileExW(src.s, part.s, bm_progress, &last, (BOOL *)&c->m->cancel, 0);
    DWORD err = ok ? 0 : GetLastError();
    if (ok && bm_size_of(src.s) == bm_size_of(part.s)) {
        if (MoveFileExW(part.s, dst.s, MOVEFILE_REPLACE_EXISTING)) return true;
        err = GetLastError();
        ok = false;
    }
    DeleteFileW(part.s);
    if (!ok && (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)) return true; // pruned meanwhile
    if (err == ERROR_DISK_FULL || err == ERROR_HANDLE_DISK_FULL) {
        c->failed_err = (i32)err;
        c->failed_at = src;
        return false;
    }
    if (!c->hard) return true; // a file being written: the second pass, in the hold, copies it
    c->failed_err = ok ? -1 : (i32)err;
    c->failed_at = src;
    return false;
}

// Deletes old files whose copy is there and at least as big: activity.tsv and focus.tsv gain lines in the new folder
// once it switched
static bool bm_delete_one(const wchar_t *rel, i64 size, void *ctx)
{
    BufMove *m = (BufMove *)ctx;
    if (bm_size_of(bm_in(m->to, rel).s) >= size && DeleteFileW(bm_in(m->from, rel).s)) InterlockedAdd64(&m->done, size);
    return true;
}

// Deletes the copies in m->to of the files in m->from (a move that stopped)
static bool bm_uncopy_one(const wchar_t *rel, i64, void *ctx)
{
    BufMove *m = (BufMove *)ctx;
    Path dst = bm_in(m->to, rel), part = dst;
    wcscat_s(part.s, L".part");
    DeleteFileW(dst.s);
    DeleteFileW(part.s);
    return true;
}

static bool bm_sum_one(const wchar_t *, i64 size, void *ctx)
{
    InterlockedAdd64((volatile i64 *)ctx, size);
    return true;
}

static bool bm_remove_one(const wchar_t *rel, i64, void *ctx)
{
    DeleteFileW(bm_in(*(Path *)ctx, rel).s);
    return true;
}

static void bm_fail(BufMove *m, BmResult r, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vsnprintf(m->fail, sizeof m->fail, fmt, args);
    va_end(args);
    InterlockedExchange(&m->result, r);
}

// The drive of a path, for the messages: "E:"
static void bm_drive(const Path &p, char *out, i32 cap)
{
    if (p.s[1] == L':') snprintf(out, cap, "%c:", (char)p.s[0]);
    else snprintf(out, cap, "the new folder's drive");
}

static DWORD WINAPI bm_sizing_thread(void *arg)
{
    BufMove *m = (BufMove *)arg;
    bm_walk(m->from, bm_count_one, m);
    // Free space on the new folder's drive, and whether it is the old folder's volume
    Path probe = m->to;
    while (GetFileAttributesW(probe.s) == INVALID_FILE_ATTRIBUTES) {
        wchar_t *slash = wcsrchr(probe.s, L'\\');
        if (!slash) break;
        *slash = 0;
    }
    ULARGE_INTEGER free_bytes;
    m->free = GetDiskFreeSpaceExW(probe.s, &free_bytes, 0, 0) ? (i64)free_bytes.QuadPart : -1;
    wchar_t va[MAX_PATH] = L"", vb[MAX_PATH] = L"";
    m->same_drive = GetVolumePathNameW(probe.s, va, MAX_PATH) && GetVolumePathNameW(m->from.s, vb, MAX_PATH) &&
                    !_wcsicmp(va, vb);
    InterlockedExchange(&m->result, BM_RES_OK);
    return 0;
}

// Same drive: the items renamed into the new folder in the hold. One that can't move (a file still open, or the new
// folder already has one of that name) puts back what moved, and the player is asked as for another drive.
static DWORD WINAPI bm_rename_thread(void *arg)
{
    BufMove *m = (BufMove *)arg;
    if (!bm_hold_begin(&m->hold)) {
        bm_hold_end();
        bm_fail(m, BM_RES_FAILED, "recording didn't stop for the move");
        return 0;
    }
    SHCreateDirectoryExW(0, m->to.s, 0);
    i32 moved = 0;
    bool ok = true;
    for (const wchar_t *item : BM_ITEMS) {
        Path a = path_join(m->from, item), b = path_join(m->to, item);
        if (GetFileAttributesW(a.s) == INVALID_FILE_ATTRIBUTES) {
            moved++;
            continue;
        }
        if (!MoveFileExW(a.s, b.s, 0)) {
            ok = false;
            break;
        }
        moved++;
    }
    if (!ok) {
        for (i32 i = 0; i < moved; i++) MoveFileExW(path_join(m->to, BM_ITEMS[i]).s, path_join(m->from, BM_ITEMS[i]).s, 0);
        RemoveDirectoryW(m->to.s);
        bm_fail(m, BM_RES_FAILED, "");
        return 0;
    }
    RemoveDirectoryW(m->from.s);
    InterlockedExchange(&m->result, BM_RES_OK); // the hold lasts until the main thread switches (bm_tick)
    return 0;
}

static DWORD WINAPI bm_copy_thread(void *arg)
{
    BufMove *m = (BufMove *)arg;
    char drive[32];
    bm_drive(m->to, drive, sizeof drive);
    m->total = m->done = 0;
    bm_walk(m->from, bm_count_one, m);
    BmCopy c = {m, false, 0, {}};
    bool go = bm_walk(m->from, bm_copy_one, &c), held = true;
    if (go && !m->cancel) {
        // What was written meanwhile, in the hold; every file must then have its copy
        held = go = bm_hold_begin(&m->hold);
        if (go) {
            m->total = m->done;
            bm_walk(m->from, bm_count_one, m);
            c.hard = true;
            go = bm_walk(m->from, bm_copy_one, &c);
        }
    }
    if (go && !m->cancel) {
        InterlockedExchange(&m->result, BM_RES_OK); // the hold lasts until the main thread switches (bm_tick)
        return 0;
    }
    bm_hold_end();
    bm_walk(m->from, bm_uncopy_one, m); // the copies made so far; the old folder is untouched
    bm_prune_root(m->to);
    if (m->cancel) InterlockedExchange(&m->result, BM_RES_CANCELLED);
    else if (!held) bm_fail(m, BM_RES_FAILED, "recording didn't stop for the switch: the buffer stays where it was");
    else if (c.failed_err == ERROR_DISK_FULL || c.failed_err == ERROR_HANDLE_DISK_FULL)
        bm_fail(m, BM_RES_FULL, "%s filled up: the buffer stays where it was", drive);
    else bm_fail(m, BM_RES_FAILED, "a file didn't copy (error %d): the buffer stays where it was", c.failed_err);
    return 0;
}

static DWORD WINAPI bm_delete_thread(void *arg)
{
    BufMove *m = (BufMove *)arg;
    m->done = 0;
    bm_walk(m->from, bm_delete_one, m);
    bm_prune_root(m->from);
    InterlockedExchange(&m->result, BM_RES_OK);
    return 0;
}

static DWORD WINAPI bm_old_size_thread(void *arg)
{
    Path *dir = (Path *)arg;
    volatile i64 sum = 0;
    bm_walk(*dir, bm_sum_one, (void *)&sum);
    InterlockedExchange64(&g_bm.old_bytes, sum);
    delete dir;
    return 0;
}

static DWORD WINAPI bm_old_delete_thread(void *arg)
{
    BufMove *m = (BufMove *)arg;
    bm_walk(m->from, bm_remove_one, &m->from);
    bm_prune_root(m->from);
    InterlockedExchange(&m->result, BM_RES_OK);
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// The main thread's side

static bool bm_busy() { return g_bm.phase != BM_IDLE && g_bm.phase != BM_ASK; }

static void bm_run(BmPhase phase, LPTHREAD_START_ROUTINE fn)
{
    g_bm.result = BM_RES_NONE;
    g_bm.cancel = 0;
    g_bm.fail[0] = 0;
    g_bm.phase = phase;
    g_bm.thread = thread_start(fn, &g_bm);
}

// Switches the setting to the new folder. Called in the hold, which it ends.
static void bm_switch(const Path &to)
{
    Config &c = g_app.config;
    c.buffer_dir = to;
    c.buffer_want = {};
    config_save(c, g_app.paths);
    recorder_settings_changed();
    audio_config_changed();
    bm_hold_end();
    char to8[MAX_PATH * 3];
    wide_to_utf8(to.s, to8, sizeof to8);
    log_line("buffer: moved to %s", to8);
}

static void bm_count_old()
{
    if (!g_app.config.buffer_old.s[0]) return;
    g_bm.old_bytes = -1;
    CloseHandle(thread_start(bm_old_size_thread, new Path(g_app.config.buffer_old)));
}

// The player picked (or typed) a new Buffer folder.
static void bm_pick(const Path &to)
{
    Config &c = g_app.config;
    if (bm_busy() || !_wcsicmp(to.s, c.buffer_dir.s)) return;
    g_bm.note[0] = 0;
    // Nothing to move (or the setting's drive is missing and the default folder is in use): it simply switches
    if (c.buffer_want.s[0] || !bm_has_buffer(c.buffer_dir)) {
        g_bm.phase = BM_IDLE;
        c.buffer_dir = to;
        c.buffer_want = {};
        if (!_wcsicmp(to.s, c.buffer_old.s)) c.buffer_old = {};
        config_save(c, g_app.paths);
        recorder_settings_changed();
        audio_config_changed();
        return;
    }
    g_bm.from = c.buffer_dir;
    g_bm.to = to;
    g_bm.total = g_bm.done = 0;
    g_bm.free = -1;
    bm_run(BM_SIZING, bm_sizing_thread);
}

static void bm_move()
{
    if (g_bm.phase != BM_ASK) return;
    bm_state_write(g_bm.from, g_bm.to);
    char a[MAX_PATH * 3], b[MAX_PATH * 3];
    wide_to_utf8(g_bm.from.s, a, sizeof a);
    wide_to_utf8(g_bm.to.s, b, sizeof b);
    log_line("buffer: moving %s to %s", a, b);
    bm_run(BM_COPY, bm_copy_thread);
}

static void bm_start_empty()
{
    if (g_bm.phase != BM_ASK) return;
    Config &c = g_app.config;
    Path from = g_bm.from;
    g_bm.phase = BM_IDLE;
    c.buffer_old = from;
    c.buffer_dir = g_bm.to;
    c.buffer_want = {};
    if (!_wcsicmp(c.buffer_old.s, c.buffer_dir.s)) c.buffer_old = {};
    char a[MAX_PATH * 3];
    wide_to_utf8(c.buffer_dir.s, a, sizeof a);
    log_line("buffer: started empty in %s; the old buffer stays until deleted", a);
    config_save(c, g_app.paths);
    recorder_settings_changed();
    audio_config_changed();
    bm_count_old();
}

static void bm_cancel()
{
    if (g_bm.phase == BM_ASK) g_bm.phase = BM_IDLE;
    else if (g_bm.phase == BM_COPY) InterlockedExchange(&g_bm.cancel, 1);
}

static void bm_delete_old()
{
    if (bm_busy() || !g_app.config.buffer_old.s[0]) return;
    g_bm.from = g_app.config.buffer_old;
    char a[MAX_PATH * 3];
    wide_to_utf8(g_bm.from.s, a, sizeof a);
    log_line("buffer: deleting the old buffer in %s", a);
    bm_run(BM_OLD, bm_old_delete_thread);
}

// At the start: a move that Rekodr closed in the middle of carries on, and the old buffer left by Start empty is
// counted.
static void bm_start()
{
    Path from = {}, to = {};
    if (bm_state_read(&from, &to)) {
        g_bm.from = from;
        g_bm.to = to;
        if (!_wcsicmp(g_app.config.buffer_dir.s, from.s)) {
            log_line("buffer: carrying on with the move");
            bm_run(BM_COPY, bm_copy_thread);
        } else if (!_wcsicmp(g_app.config.buffer_dir.s, to.s)) {
            bm_run(BM_DELETE, bm_delete_thread);
        } else {
            DeleteFileW(bm_state_file().s);
        }
    }
    bm_count_old();
}

// Once a second and whenever the Buffer row is drawn: a thread that ended moves the move on.
static void bm_tick()
{
    if (bm_busy()) ui_wake(2); // the bar follows the copy
    if (!g_bm.thread || WaitForSingleObject(g_bm.thread, 0) != WAIT_OBJECT_0) return;
    CloseHandle(g_bm.thread);
    g_bm.thread = 0;
    BmResult r = (BmResult)g_bm.result;
    switch ((BmPhase)g_bm.phase) {
    case BM_SIZING:
        if (g_bm.same_drive) bm_run(BM_RENAME, bm_rename_thread);
        else g_bm.phase = BM_ASK;
        break;
    case BM_RENAME:
        if (r == BM_RES_OK) {
            bm_switch(g_bm.to);
            g_bm.phase = BM_IDLE;
        } else {
            bm_hold_end();
            if (g_bm.fail[0]) {
                str_set(g_bm.note, g_bm.fail);
                g_bm.phase = BM_IDLE;
            } else {
                g_bm.phase = BM_ASK; // something in it was open: copied instead, as for another drive
            }
        }
        break;
    case BM_COPY:
        if (r == BM_RES_OK) {
            bm_switch(g_bm.to);
            bm_run(BM_DELETE, bm_delete_thread);
        } else {
            DeleteFileW(bm_state_file().s);
            if (r != BM_RES_CANCELLED) {
                str_set(g_bm.note, g_bm.fail);
                log_line("buffer: the move stopped: %s", g_bm.fail);
            } else {
                log_line("buffer: move cancelled; the buffer stays where it was");
            }
            g_bm.phase = BM_IDLE;
        }
        break;
    case BM_DELETE:
        DeleteFileW(bm_state_file().s);
        g_bm.phase = BM_IDLE;
        break;
    case BM_OLD:
        g_app.config.buffer_old = {};
        config_save(g_app.config, g_app.paths);
        g_bm.phase = BM_IDLE;
        break;
    default: g_bm.phase = BM_IDLE; break;
    }
    ui_wake(3);
}
