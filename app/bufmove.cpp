// bufmove.cpp: moving the buffer to another folder (the Buffer folder setting, and the first-run setup).
//
// A new folder always gets the footage, with its progress on the Buffer row (opt_buffer_row in options.cpp). Only
// the buffer's own things move: its logs, and in video, audio and cam the run folders Rekodr made (run_dir_is_ours).
// Anything else in the folder, or in those three, stays where it is. On the same drive the recording, the webcam
// and the audio writers stop for a moment (the hold), the items are renamed into the new folder and the setting
// switches. Elsewhere, or when a rename fails or would take something that isn't Rekodr's along, the footage is
// copied while recording goes on into the old folder, file by file and checked by size, each folder's list.csv
// last; then a brief hold copies what changed meanwhile, the setting switches, and only then are the old files
// with a checked copy deleted. A file is copied under a .part name and renamed when whole, so a copy cut off by
// closing or a crash is never taken for a finished one. A drive without room for the footage and 2 GB more keeps
// the buffer where it is. The timeline reads the folder in the setting, so it shows the footage in the old folder
// until the switch and in the new one after it.
//
// buffer-move.txt in the local folder names the move while it runs. A Rekodr closed mid-copy carries on at the next
// start; one closed after the switch deletes the old copies then. The old files stay until the switch is saved.
//
// Another folder picked during a move (bm_go) ends a count or a copy: the copies made go, the buffer stays where it
// was, and from there it goes to the folder picked last, if that is another one. A move past its switch is finished
// first.
//
// While an update is on trial (update_trial) no move starts by itself: going back brings back the
// settings with the old folder, where the version before looks for the footage. Once one has begun, nothing is renamed
// or deleted.

static const wchar_t *const BM_ITEMS[] = {L"video",     L"audio",    L"cam",         L"activity.tsv",
                                          L"focus.tsv", L"gaps.tsv", L"gaps.pending"};
// The items that are folders of run folders
static const wchar_t *const BM_RUN_ITEMS[] = {L"video", L"audio", L"cam"};

static bool bm_run_item(const wchar_t *item)
{
    for (const wchar_t *r : BM_RUN_ITEMS)
        if (!_wcsicmp(item, r)) return true;
    return false;
}

enum BmPhase : LONG {
    BM_IDLE,
    BM_SIZING, // counting the footage, and the new drive's free space
    BM_RENAME, // same drive: hold, rename, switch
    BM_COPY,   // copying while recording goes on, then the hold
    BM_DELETE, // the switch is done: deleting the old files that have a checked copy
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
    u32           hold;        // the hold's number while this move holds the writers
    i32           left;        // BM_DELETE: old files a pass couldn't delete
    char          note_dir[MAX_PATH * 3]; // the folder the note names, after it, cut in the middle to fit
};
static Path    g_bm_next;  // where the buffer goes once the running move has ended (bm_go), "" = nowhere
static bool    g_bm_later; // bm_start waits for an update's trial to end (bm_tick)
static BufMove g_bm = {BM_IDLE, {}, {}, 0, 0, -1, false, 0, 0, "", "", 0, 0};

static void bytes_text(i64 bytes, char *out, i32 cap); // options.cpp
static void webcam_tick();                              // webcam.cpp
static bool play_closing_wait(u32 ms);                  // play.cpp
static void tl_play_let_go();                           // timeline.cpp
static bool update_trial();                             // update.cpp

static void sessions_buffer_moved(const Path &from, const Path &to, bool only_open = false); // sessions.cpp

static void sessions_folder_changed(); // sessions.cpp

static Path bm_state_file() { return path_join(g_app.paths.local_dir, L"buffer-move.txt"); }

// buffers.txt in the local folder: every folder the buffer has been in, one a line, newest last, so an old one is
// found again after the settings are reset (oldbuf.cpp). It keeps the last BM_KNOWN_MAX.
enum { BM_KNOWN_MAX = 32 };

static Path bm_known_file() { return path_join(g_app.paths.local_dir, L"buffers.txt"); }

static i32 bm_known_read(Path *out, i32 max)
{
    FILE *f = _wfopen(bm_known_file().s, L"rb");
    if (!f) return 0;
    char line[MAX_PATH * 3 + 8];
    i32 n = 0;
    while (n < max && fgets(line, sizeof line, f)) {
        char *t = trim(line);
        if (!*t) continue;
        out[n] = {};
        utf8_to_wide(t, out[n].s, MAX_PATH);
        n++;
    }
    fclose(f);
    return n;
}

static void bm_known_write(const Path *dirs, i32 n)
{
    Path file = bm_known_file();
    FILE *f = file_new(file);
    if (!f) return;
    for (i32 i = 0; i < n; i++) {
        char a[MAX_PATH * 3];
        wide_to_utf8(dirs[i].s, a, sizeof a);
        fprintf(f, "%s\n", a);
    }
    file_new_done(f, file);
}

static void bm_known_add(const Path &dir)
{
    if (!dir.s[0]) return;
    static Path dirs[BM_KNOWN_MAX + 1];
    i32 n = bm_known_read(dirs, BM_KNOWN_MAX);
    for (i32 i = 0; i < n; i++)
        if (!_wcsicmp(dirs[i].s, dir.s)) return;
    if (n == BM_KNOWN_MAX) memmove(dirs, dirs + 1, --n * sizeof dirs[0]);
    dirs[n++] = dir;
    bm_known_write(dirs, n);
}

static void bm_known_remove(const Path &dir)
{
    static Path dirs[BM_KNOWN_MAX];
    i32 n = bm_known_read(dirs, BM_KNOWN_MAX), w = 0;
    for (i32 i = 0; i < n; i++)
        if (_wcsicmp(dirs[i].s, dir.s)) dirs[w++] = dirs[i];
    if (w != n) bm_known_write(dirs, w);
}

static void bm_state_write(const Path &from, const Path &to)
{
    Path file = bm_state_file();
    FILE *f = file_new(file);
    if (!f) return;
    char a[MAX_PATH * 3], b[MAX_PATH * 3];
    wide_to_utf8(from.s, a, sizeof a);
    wide_to_utf8(to.s, b, sizeof b);
    fprintf(f, "%s\n%s\n", a, b);
    file_new_done(f, file);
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

// Calls `each` for every folder in root\item (video, audio or cam) with whether it is a run folder Rekodr made, and
// for every file there with `file` set. Stops when `each` returns false; returns false then. A link is never followed.
typedef bool (*BmRunFn)(const wchar_t *item, const WIN32_FIND_DATAW &fd, bool file, bool ours, void *ctx);

static bool bm_each_run(const Path &root, const wchar_t *item, BmRunFn each, void *ctx)
{
    Path top = path_join(root, item);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(path_join(top, L"*").s, FindExInfoBasic, &fd, FindExSearchNameMatch, 0, 0);
    if (h == INVALID_HANDLE_VALUE) return true;
    bool go = true, video = _wcsicmp(item, L"audio") != 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        bool file = (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) !=
                    FILE_ATTRIBUTE_DIRECTORY;
        go = each(item, fd, file, !file && run_dir_is_ours(path_join(top, fd.cFileName), video), ctx);
    } while (go && FindNextFileW(h, &fd));
    FindClose(h);
    return go;
}

// Every file of the buffer's in root, as "video\run\v_00001.mkv" and the like: its logs, and what is in the run
// folders Rekodr made.
static bool bm_walk(const Path &root, BmFileFn fn, void *ctx)
{
    struct Walk { const Path *root; BmFileFn fn; void *ctx; } w = {&root, fn, ctx};
    for (const wchar_t *item : BM_ITEMS) {
        Path p = path_join(root, item);
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (!GetFileAttributesExW(p.s, GetFileExInfoStandard, &a)) continue;
        bool go = true;
        if (!(a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            if (!bm_run_item(item)) go = fn(item, ((i64)a.nFileSizeHigh << 32) | a.nFileSizeLow, ctx);
        } else if (bm_run_item(item) && !(a.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            BmRunFn run = [](const wchar_t *top, const WIN32_FIND_DATAW &fd, bool, bool ours, void *c) {
                Walk &walk = *(Walk *)c;
                if (!ours) return true;
                wchar_t rel[MAX_PATH];
                swprintf(rel, MAX_PATH, L"%s\\%s", top, fd.cFileName);
                return bm_walk_dir(*walk.root, rel, walk.fn, walk.ctx);
            };
            go = bm_each_run(root, item, run, &w);
        }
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

// Whether a folder holds a buffer's footage or logs
static bool bm_has_buffer(const Path &dir)
{
    return !bm_walk(dir, [](const wchar_t *, i64, void *) { return false; }, 0);
}

static bool bm_dir_empty(const Path &dir)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(path_join(dir, L"*").s, FindExInfoBasic, &fd, FindExSearchNameMatch, 0, 0);
    if (h == INVALID_HANDLE_VALUE) return true;
    bool empty = true;
    do {
        empty = !wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..");
    } while (empty && FindNextFileW(h, &fd));
    FindClose(h);
    return empty;
}

// Whether video, audio and cam in `dir` hold only run folders Rekodr made and empty folders
static bool bm_runs_only(const Path &dir)
{
    for (const wchar_t *item : BM_RUN_ITEMS) {
        DWORD a = GetFileAttributesW(path_join(dir, item).s);
        if (a == INVALID_FILE_ATTRIBUTES) continue;
        if ((a & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY) return false;
        Path top = path_join(dir, item);
        BmRunFn ours_or_empty = [](const wchar_t *, const WIN32_FIND_DATAW &fd, bool file, bool ours, void *c) {
            return !file && (ours || bm_dir_empty(path_join(*(const Path *)c, fd.cFileName)));
        };
        bool only = bm_each_run(dir, item, ours_or_empty, &top);
        if (!only) return false;
    }
    return true;
}

// Whether everything in `dir` is a buffer's: its items, their .tmp files and its README.txt, with only Rekodr's run
// folders in video, audio and cam. So is a folder that is empty or not there. Only such a folder is recorded into
// as it is when the player picks it (buffer_folder_in in options.cpp).
static bool bm_only_buffer(const Path &dir)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(path_join(dir, L"*").s, FindExInfoBasic, &fd, FindExSearchNameMatch, 0, 0);
    if (h == INVALID_HANDLE_VALUE) return true;
    bool only = true;
    do {
        const wchar_t *name = fd.cFileName;
        if (!wcscmp(name, L".") || !wcscmp(name, L"..")) continue;
        only = !_wcsicmp(name, L"README.txt");
        for (const wchar_t *item : BM_ITEMS) {
            size_t n = wcslen(item);
            if (!_wcsnicmp(name, item, n) && (!name[n] || !_wcsicmp(name + n, L".tmp"))) only = true;
        }
    } while (only && FindNextFileW(h, &fd));
    FindClose(h);
    return only && bm_runs_only(dir);
}

// Whether a Rekodr is recording into `dir` now, whichever one: the newest segment of one of its runs (video, audio or
// webcam) is held open by its writer, so it can't be opened alone. A folder in use is never listed or deleted as an
// old buffer.
static bool bm_in_use(const Path &dir)
{
    static const wchar_t *const TOPS[] = {L"video", L"audio", L"cam"};
    for (const wchar_t *top : TOPS) {
        Path root = path_join(dir, top);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileExW(path_join(root, L"*").s, FindExInfoBasic, &fd, FindExSearchNameMatch, 0, 0);
        if (h == INVALID_HANDLE_VALUE) continue;
        bool used = false;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
            Path run = path_join(root, fd.cFileName);
            wchar_t newest[MAX_PATH] = {};
            WIN32_FIND_DATAW sf;
            HANDLE s = FindFirstFileExW(path_join(run, L"*.mk?").s, FindExInfoBasic, &sf, FindExSearchNameMatch, 0, 0);
            if (s == INVALID_HANDLE_VALUE) continue;
            do {
                if (wcscmp(sf.cFileName, newest) > 0) wcscpy_s(newest, sf.cFileName);
            } while (FindNextFileW(s, &sf));
            FindClose(s);
            HANDLE f = CreateFileW(path_join(run, newest).s, GENERIC_READ, 0, 0, OPEN_EXISTING, 0, 0);
            if (f == INVALID_HANDLE_VALUE) used = GetLastError() == ERROR_SHARING_VIOLATION;
            else CloseHandle(f);
        } while (!used && FindNextFileW(h, &fd));
        FindClose(h);
        if (used) return true;
    }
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

// README.txt in the buffer folder: what the folder is, for someone who finds it. Not one of the buffer's items, so
// it is never moved, counted, scanned for or deleted as footage. Written when missing, checked each second (bm_tick),
// and only into a folder that is there.
static const char BM_README[] =
    "Rekodr replay buffer\r\n"
    "\r\n"
    "This folder is Rekodr's replay buffer: the last stretch of recording, the footage behind the timeline.\r\n"
    "\r\n"
    "It is kept in many small pieces, so the oldest footage can be dropped bit by bit as new footage comes in.\r\n"
    "\r\n"
    "Leave it where it is. Don't move, rename or edit the files in it, or the timeline breaks.\r\n"
    "To keep the buffer somewhere else, change Buffer folder in Rekodr's Options.\r\n";

static Path bm_readme(const Path &dir) { return path_join(dir, L"README.txt"); }

static void bm_readme_write(const Path &dir)
{
    if (!dir.s[0] || GetFileAttributesW(dir.s) == INVALID_FILE_ATTRIBUTES) return;
    Path file = bm_readme(dir);
    if (GetFileAttributesW(file.s) != INVALID_FILE_ATTRIBUTES) return;
    HANDLE h = CreateFileW(file.s, GENERIC_WRITE, 0, 0, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, 0);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    WriteFile(h, BM_README, (DWORD)(sizeof BM_README - 1), &put, 0);
    CloseHandle(h);
}

// The buffer folder's README.txt is kept on its own thread, checked once a second: the buffer can be on a drive slow
// to answer (a network share, a disk waking from sleep), and the window must never wait on it.
static struct {
    SRWLOCK lock; // dir
    Path    dir;  // the folder to keep a README in, "" none (while the buffer moves)
    HANDLE  thread, wake;
} g_bm_readme;

static DWORD WINAPI bm_readme_thread(void *)
{
    for (;;) {
        AcquireSRWLockShared(&g_bm_readme.lock);
        Path dir = g_bm_readme.dir;
        ReleaseSRWLockShared(&g_bm_readme.lock);
        bm_readme_write(dir);
        WaitForSingleObject(g_bm_readme.wake, 1000);
    }
}

// Keeps a README in `dir` ("" none) from now on, on bm_readme_thread; never touches the disk itself
static void bm_readme_keep(const Path &dir)
{
    if (!g_bm_readme.wake) g_bm_readme.wake = CreateEventW(0, FALSE, FALSE, 0);
    AcquireSRWLockExclusive(&g_bm_readme.lock);
    bool changed = wcscmp(g_bm_readme.dir.s, dir.s) != 0;
    g_bm_readme.dir = dir;
    ReleaseSRWLockExclusive(&g_bm_readme.lock);
    if (!g_bm_readme.thread) g_bm_readme.thread = CreateThread(0, 0, bm_readme_thread, 0, 0, 0);
    else if (changed) SetEvent(g_bm_readme.wake);
}

// Removes the buffer's empty item folders in root, then root itself when nothing else is left in it (its README.txt
// goes once none of the buffer's items are left).
static void bm_prune_root(const Path &root)
{
    for (const wchar_t *item : BM_ITEMS) bm_prune_dirs(root, item);
    if (!bm_has_buffer(root)) DeleteFileW(bm_readme(root).s);
    RemoveDirectoryW(root.s);
}

// ---------------------------------------------------------------------------------------------------------------
// The hold: the capture, the webcam and the audio writers stop and stay stopped, with every file closed
// (recorder.cpp, webcam.cpp, audio.cpp)

static u32 g_bm_hold_number;

static bool bm_hold_begin(u32 *number)
{
    *number = ++g_bm_hold_number;
    InterlockedExchange(&g_buffer_hold, (LONG)*number);
    recorder_wake();
    u64 until = GetTickCount64() + CAP_STOP_SLOW_MS + 10000; // longer than any stop takes (capture_stop)
    while (GetTickCount64() < until) {
        if (!rec_captures() || InterlockedCompareExchange(&g_rec_held, 0, 0) == (LONG)*number) return true;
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
        if (replace_file(part.s, dst.s)) return true;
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
    if (bm_size_of(bm_in(m->to, rel).s) < size) return true;
    if (delete_file(bm_in(m->from, rel).s)) InterlockedAdd64(&m->done, size);
    else if (delete_left_it()) m->left++;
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
// folder already has one of that name) puts back what moved, and the footage is copied as for another drive. So is
// footage whose video, audio or cam folder holds something that isn't Rekodr's: a rename would take that along.
static DWORD WINAPI bm_rename_thread(void *arg)
{
    BufMove *m = (BufMove *)arg;
    play_closing_wait(10000); // before the hold, so recording isn't stopped for it
    if (!bm_hold_begin(&m->hold)) {
        bm_hold_end();
        bm_fail(m, BM_RES_FAILED, "recording didn't stop for the move");
        return 0;
    }
    scrub_links_let_go(); // a scrub worker keeps a big file it read open, which stops a folder's rename
    SHCreateDirectoryExW(0, m->to.s, 0);
    i32 moved = 0;
    bool ok = bm_runs_only(m->from); // a folder with something else in it is copied run by run
    FileChange change; // only over the renames: a rollback waits for it
    ok = ok && change.ok;
    for (i32 i = 0; ok && i < COUNT(BM_ITEMS); i++) {
        const wchar_t *item = BM_ITEMS[i];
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
        bm_fail(m, BM_RES_FAILED, "%s", change.ok ? "" : "the version before this one is coming back");
        return 0;
    }
    DeleteFileW(bm_readme(m->from).s);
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
    play_closing_wait(5000);
    for (i32 tries = 0; tries < 5; tries++) { // a file held open is tried again for 8 s
        if (tries) Sleep(2000);
        scrub_links_let_go(); // a scrub worker keeps a big file it read open
        m->left = 0;
        bm_walk(m->from, bm_delete_one, m);
        if (!m->left) break;
    }
    if (m->left) log_line("buffer: %d old files couldn't be deleted and stay in %ls", m->left, m->from.s);
    bm_prune_root(m->from);
    InterlockedExchange(&m->result, BM_RES_OK);
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// The main thread's side

static bool bm_busy() { return g_bm.phase != BM_IDLE; }
static bool bm_renaming() { return g_bm.phase == BM_RENAME; }

// What follows the count: a rename on the same drive, else a copy when the new drive has room for the footage and
// 2 GB more (or its free space isn't known), else nothing (BM_IDLE): the buffer stays where it is.
static BmPhase bm_after_sizing(bool same_drive, i64 free, i64 total)
{
    if (same_drive) return BM_RENAME;
    return free < 0 || free >= total + ((i64)2 << 30) ? BM_COPY : BM_IDLE;
}

static void bm_run(BmPhase phase, LPTHREAD_START_ROUTINE fn)
{
    g_bm.result = BM_RES_NONE;
    g_bm.cancel = 0;
    g_bm.fail[0] = 0;
    g_bm.phase = phase;
    if (phase == BM_RENAME || phase == BM_DELETE) tl_play_let_go(); // one file it has open stops the rename
    g_bm.thread = thread_start(fn, &g_bm);
}

// Makes `to` the buffer's folder. In the save folder, limits the player didn't set are sized for its drive, with the
// `held` bytes a move brought there; not before, as the recorder keeps the old folder to them during a copy. An old
// buffer there (held -1) keeps the limits as they are.
static void bm_use(const Path &to, i64 held)
{
    Config &c = g_app.config;
    c.buffer_dir = to;
    c.buffer_want = {};
    bool with_save = !_wcsicmp(to.s, config_buffer_in(c.save_dir, g_app.paths).s);
    if (with_save && held >= 0 && !c.buffer_size_own) config_buffer_size_for_drive(&c, to, held);
    config_save(c, g_app.paths);
    recorder_config_changed();
}

// Switches the setting to the new folder. Called in the hold, which it ends.
static void bm_switch(const Path &to)
{
    sessions_buffer_moved(g_app.config.buffer_dir, to);
    bm_known_add(to);
    bm_use(to, g_bm.total);
    webcam_tick(); // the webcam has the new folder before the hold ends
    bm_hold_end();
    char to8[MAX_PATH * 3];
    wide_to_utf8(to.s, to8, sizeof to8);
    log_line("buffer: moved to %s", to8);
}

enum BmPickKind { BM_PICK_EMPTY, BM_PICK_OWN, BM_PICK_MOVE };

// What picking `to` as the buffer does: a plain switch when there's nothing to move (or the setting's drive is
// missing and the default folder is in use); a switch with nothing moved when `to` holds footage of its own (an old
// buffer: moving this footage in would mix the two buffers' logs, and this one stays where it is, an old buffer
// itself); else a move.
static BmPickKind bm_pick_kind(const Path &from, bool want, const Path &to)
{
    if (want || !bm_has_buffer(from)) return BM_PICK_EMPTY;
    return bm_has_buffer(to) ? BM_PICK_OWN : BM_PICK_MOVE;
}

// A new Buffer folder: picked or typed in Options, the first-run setup's, or an old buffer made the buffer again.
static void bm_pick(const Path &to)
{
    const Config &c = g_app.config;
    if (bm_busy() || !_wcsicmp(to.s, c.buffer_dir.s)) return;
    g_bm.note[0] = 0;
    g_bm.note_dir[0] = 0;
    BmPickKind kind = bm_pick_kind(c.buffer_dir, c.buffer_want.s[0] != 0, to);
    if (kind != BM_PICK_MOVE) {
        g_bm.phase = BM_IDLE;
        // The fallback folder's footage stays in it, and so do the sessions that ended; with none there they go along
        if (kind == BM_PICK_EMPTY) sessions_buffer_moved(c.buffer_dir, to, bm_has_buffer(c.buffer_dir));
        bm_known_add(c.buffer_dir);
        bm_known_add(to);
        char a[MAX_PATH * 3], b[MAX_PATH * 3];
        wide_to_utf8(c.buffer_dir.s, a, sizeof a);
        wide_to_utf8(to.s, b, sizeof b);
        if (kind == BM_PICK_OWN) log_line("buffer: records into %s again; the footage in %s stays there", b, a);
        bm_use(to, kind == BM_PICK_OWN ? -1 : 0);
        sessions_folder_changed(); // the folder left is checked and shown as another folder now
        return;
    }
    g_bm.from = c.buffer_dir;
    g_bm.to = to;
    g_bm.total = g_bm.done = 0;
    g_bm.free = -1;
    bm_run(BM_SIZING, bm_sizing_thread);
}

static void bm_copy_begin()
{
    bm_state_write(g_bm.from, g_bm.to);
    char a[MAX_PATH * 3], b[MAX_PATH * 3];
    wide_to_utf8(g_bm.from.s, a, sizeof a);
    wide_to_utf8(g_bm.to.s, b, sizeof b);
    log_line("buffer: moving %s to %s", a, b);
    bm_run(BM_COPY, bm_copy_thread);
}

static void bm_cancel()
{
    if (g_bm.phase == BM_COPY) InterlockedExchange(&g_bm.cancel, 1);
}

// Whether another folder than the running move's was picked during it
static bool bm_elsewhere() { return g_bm_next.s[0] && _wcsicmp(g_bm_next.s, g_bm.to.s); }

// Where the buffer is going, or is
static Path bm_heading()
{
    const Config &c = g_app.config;
    if (g_bm_next.s[0]) return g_bm_next;
    if (bm_busy()) return g_bm.to;
    return c.buffer_want.s[0] ? c.buffer_want : c.buffer_dir;
}

// bm_pick, also during a move: the buffer goes to `to` once that has ended (bm_tick), and a copy to another folder is
// cancelled for it
static void bm_go(const Path &to)
{
    if (!bm_busy()) return bm_pick(to);
    g_bm_next = to;
    if (bm_elsewhere()) bm_cancel();
}

// At the start: a move that Rekodr closed in the middle of carries on.
// The buffer lives in the save folder (config_buffer_in), as a folder that shows. One recording into the fallback
// folder while the setting isn't waiting for a missing drive goes there as a pick does, footage and all; one made
// hidden shows again.
static void bm_follow_save()
{
    Config &c = g_app.config;
    Path in = config_buffer_in(c.save_dir, g_app.paths);
    const Path *dirs[] = {&c.buffer_dir, &in};
    for (const Path *dir : dirs) {
        DWORD a = GetFileAttributesW(dir->s);
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_HIDDEN))
            SetFileAttributesW(dir->s, a & ~(DWORD)FILE_ATTRIBUTE_HIDDEN);
    }
    if (c.buffer_want.s[0] || _wcsicmp(c.buffer_dir.s, config_default_buffer_dir(g_app.paths).s) ||
        !_wcsicmp(in.s, c.buffer_dir.s) || !buffer_drive_present(c.save_dir))
        return;
    SHCreateDirectoryExW(0, in.s, 0);
    char in8[MAX_PATH * 3];
    wide_to_utf8(in.s, in8, sizeof in8);
    log_line("buffer: in the fallback folder, going to the save folder's %s", in8);
    bm_pick(in);
}

static void bm_start()
{
    g_bm_later = update_trial();
    if (g_bm_later) return;
    Path from = {}, to = {};
    if (!bm_state_read(&from, &to)) return bm_follow_save();
    g_bm.from = from;
    g_bm.to = to;
    if (!_wcsicmp(g_app.config.buffer_dir.s, from.s)) {
        log_line("buffer: carrying on with the move");
        bm_run(BM_COPY, bm_copy_thread);
    } else if (!_wcsicmp(g_app.config.buffer_dir.s, to.s)) {
        bm_run(BM_DELETE, bm_delete_thread);
    } else {
        delete_file(bm_state_file().s);
    }
}

// Once a second and whenever the Buffer row is drawn: a thread that ended moves the move on.
static void bm_tick()
{
    if (g_bm_later && !update_trial() && !going_back()) {
        g_bm_later = false;
        if (!bm_busy()) bm_start(); // busy: the player picked a folder meanwhile
    }
    bm_readme_keep(bm_busy() ? Path{} : g_app.config.buffer_dir); // not mid-move: the old folder's goes as it empties
    if (bm_busy()) ui_wake(2); // the bar follows the copy
    if (!g_bm.thread || WaitForSingleObject(g_bm.thread, 0) != WAIT_OBJECT_0) return;
    CloseHandle(g_bm.thread);
    g_bm.thread = 0;
    BmResult r = (BmResult)g_bm.result;
    switch ((BmPhase)g_bm.phase) {
    case BM_SIZING:
        if (bm_elsewhere()) { // nothing has moved yet
            g_bm.phase = BM_IDLE;
            break;
        }
        switch (bm_after_sizing(g_bm.same_drive, g_bm.free, g_bm.total)) {
        case BM_RENAME: bm_run(BM_RENAME, bm_rename_thread); break;
        case BM_COPY: bm_copy_begin(); break;
        default: {
            char drive[32], free_text[32], gb[32];
            bm_drive(g_bm.to, drive, sizeof drive);
            bytes_text(g_bm.free, free_text, sizeof free_text);
            bytes_text(g_bm.total, gb, sizeof gb);
            snprintf(g_bm.note, sizeof g_bm.note, "%s has %s free, too little for %s of footage: the buffer stays",
                     drive, free_text, gb);
            log_line("buffer: %s", g_bm.note);
            g_bm.phase = BM_IDLE;
        } break;
        }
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
            } else if (bm_elsewhere()) {
                g_bm.phase = BM_IDLE;
            } else {
                bm_copy_begin(); // something in it was open: copied instead, as for another drive
            }
        }
        break;
    case BM_COPY:
        if (r == BM_RES_OK) {
            bm_switch(g_bm.to);
            bm_run(BM_DELETE, bm_delete_thread);
        } else {
            delete_file(bm_state_file().s);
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
        delete_file(bm_state_file().s);
        if (g_bm.left) { // the Buffer row says what stayed behind, in amber, and where
            snprintf(g_bm.note, sizeof g_bm.note, "Moved. %d old file%s couldn't be deleted, in", g_bm.left,
                     g_bm.left == 1 ? "" : "s");
            wide_to_utf8(g_bm.from.s, g_bm.note_dir, sizeof g_bm.note_dir);
        }
        g_bm.phase = BM_IDLE;
        break;
    default: g_bm.phase = BM_IDLE; break;
    }
    if (!bm_busy() && g_bm_next.s[0]) {
        Path next = g_bm_next;
        g_bm_next = {};
        bm_pick(next);
    }
    ui_wake(3);
}
