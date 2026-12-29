// The cache folder: everything Rekodr can make again, kept apart from what it can't (the save folder's Data and the
// settings), so the whole folder is safe to delete. It is config.cache_dir, <local>\cache unless moved in Options >
// Storage > Cache, with a folder per kind (CACHE_NAMES):
//   Thumbnails        the library's thumbnails and probe notes, and session posters in posters (library.cpp)
//   Waveforms         a clip's or session's waveforms, <name>.wave (wave.cpp)
//   Timeline colours  the Timeline's colour strip, <buffer run>.bin (timeline.cpp)
//   Game art          games' pictures and where they came from, their grey copies in Grey (gamedb.cpp, appicons.cpp)
//   Game lookups      the games list, the service's answers and its public files (gamedb.cpp, mcpack.cpp)
//   Webcam copies     the Advanced editor's webcam copies (adv_editor.cpp)
//   Updates           a downloaded update (update.cpp)
//   Share copies      Share's small copies (share.cpp)
// The thumbnails' pictures stay under CACHE_PICTURES_CAP: the least recently shown go first, and are made again the
// next time they're shown. Waveforms, game art and lookups not used in CACHE_UNUSED_DAYS go, but never the art or
// lookup of a game with clips or sessions. A file's last use is its last write time, which cache_touch moves up when
// it's read.
// Clear cache empties every kind's folder in a worker; files open at the time (a clip in the editor) and Share copies
// from the last hour stay. Kinds are emptied only in a cache folder Rekodr made (cache_mark).

static const u64 CACHE_PICTURES_CAP = 2ull << 30;
static const f64 CACHE_UNUSED_DAYS  = 90;

enum { CACHE_EV_COUNTED, CACHE_EV_CLEARED, CACHE_EV_MOVED };

static struct {
    volatile LONG   busy;     // a count, clear or move is running
    volatile LONG   trimming; // a picture trim is running
    volatile LONG   swept;    // the unused sweep ran this run
    volatile LONG   gen;      // one up with each clear or move, so folders made once are made again
    volatile LONG64 bytes;    // what the cache held when last counted; -1 = not counted yet
    volatile LONG64 freed;    // what the last clear freed; -1 = none this run
    volatile LONG   left;     // files the last clear couldn't delete (in use)
} g_cache = {0, 0, 0, 0, -1, -1, 0};

// The cache folder in use: the setting when it's a full path, else the default (config_load puts that back, but a
// command that runs before it, update-check, still gets a folder of its own and never a drive's root).
static Path cache_root()
{
    if (path_is_full(g_app.config.cache_dir)) return g_app.config.cache_dir;
    return path_is_full(g_app.paths.local_dir) ? cache_default_dir(g_app.paths.local_dir) : Path{};
}
static Path cache_path(CacheKind k) { return cache_kind_dir(cache_root(), k); }

// The cache folder is made, with CACHE_MARK in it, when it isn't there or is empty: a folder Rekodr made. A folder
// that already holds other files gets no mark, so Rekodr never empties kinds there. True when it's ours.
static bool cache_mark(const Path &cache, const Path &local)
{
    if (!path_is_full(cache)) return false;
    bool empty = true;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(cache, L"*").s, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do empty = !wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..");
        while (empty && FindNextFileW(h, &fd));
        FindClose(h);
    } else SHCreateDirectoryExW(0, cache.s, 0);
    Path mark = path_join(cache, CACHE_MARK);
    if (empty && !path_exists(mark.s))
        if (FILE *f = _wfopen(mark.s, L"wb")) {
            fputs("Rekodr's cache: everything in this folder is made again when needed.\r\n", f);
            fclose(f);
        }
    return cache_is_ours(cache, local);
}

// Files in the Share copies folder younger than this stay through a clear: a copy just pasted somewhere or still
// uploading is still needed.
static const u64 CACHE_SHARE_KEEP_FT = 36000000000ull; // an hour

// A cache file was used now: its last write time is moved up, so the trims keep it longest.
static void cache_touch(const Path &file)
{
    HANDLE h = CreateFileW(file.s, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0,
                           OPEN_EXISTING, 0, 0);
    if (h == INVALID_HANDLE_VALUE) return;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    SetFileTime(h, 0, 0, &now);
    CloseHandle(h);
}

static u64 cache_ft(const FILETIME &t) { return (u64)t.dwHighDateTime << 32 | t.dwLowDateTime; }
static u64 cache_now_ft()
{
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    return cache_ft(now);
}
static const u64 CACHE_FT_DAY = 864000000000ull;

// Every file under `dir`, through its folders but never a link out of them: fn(path, fd). With `prune`, folders left
// empty are removed.
template <typename F> static void cache_walk(const Path &dir, F &&fn, bool prune = false, i32 depth = 0)
{
    if (depth > 6) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(path_join(dir, L"*").s, FindExInfoBasic, &fd, FindExSearchNameMatch, 0,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        Path p = path_join(dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            cache_walk(p, fn, prune, depth + 1);
            if (prune) RemoveDirectoryW(p.s); // only goes when empty
        } else fn(p, fd);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static u64 cache_fd_bytes(const WIN32_FIND_DATAW &fd) { return (u64)fd.nFileSizeHigh << 32 | fd.nFileSizeLow; }

// What every kind's folder in `cache` holds
static u64 cache_bytes(const Path &cache)
{
    u64 bytes = 0;
    for (i32 k = 0; k < CACHE_KINDS; k++)
        cache_walk(cache_kind_dir(cache, (CacheKind)k),
                   [&](const Path &, const WIN32_FIND_DATAW &fd) { bytes += cache_fd_bytes(fd); });
    return bytes;
}

// Empties every kind's folder in `cache` but `keep` (and its record, `keep`.sig) and, with `share_young`, Share copies younger than
// CACHE_SHARE_KEEP_FT. Returns the bytes freed; *left: the files that couldn't go. Callers check cache_is_ours.
static u64 cache_empty(const Path &cache, i32 *left, const Path &keep = {}, bool share_young = false)
{
    u64 freed = 0, young = cache_now_ft() - CACHE_SHARE_KEEP_FT;
    *left = 0;
    for (i32 k = 0; k < CACHE_KINDS; k++) {
        Path dir = cache_kind_dir(cache, (CacheKind)k);
        if (!dir.s[0]) continue;
        bool shares = share_young && k == CACHE_SHARES;
        cache_walk(dir, [&](const Path &p, const WIN32_FIND_DATAW &fd) {
            size_t kl = wcslen(keep.s);
            if (kl && !_wcsnicmp(p.s, keep.s, kl) && (!p.s[kl] || !_wcsicmp(p.s + kl, L".sig"))) return; // and its record
            if (shares && cache_ft(fd.ftLastWriteTime) > young) return;
            SetFileAttributesW(p.s, FILE_ATTRIBUTE_NORMAL);
            if (DeleteFileW(p.s)) freed += cache_fd_bytes(fd);
            else (*left)++;
        }, true);
        RemoveDirectoryW(dir.s);
    }
    return freed;
}

// ---------------------------------------------------------------------------------------------------------------
// Options' Cache row: counting, clearing and moving, one at a time, in a worker. Each ends with an EV_CACHE.

struct CacheJob {
    i32  what;       // CACHE_EV_*
    Path cache, old; // old: a cache folder left behind by a move, emptied first
    Path keep;       // an update ready to swap in stays
    Path local;      // the local folder, whose cache folder is Rekodr's (cache_is_ours)
};

static DWORD WINAPI cache_job_thread(void *arg)
{
    CacheJob *j = (CacheJob *)arg;
    i32 left = 0;
    if (j->old.s[0]) {
        char old8[MAX_PATH * 3];
        wide_to_utf8(j->old.s, old8, sizeof old8);
        if (cache_is_ours(j->old, j->local)) {
            u64 freed = cache_empty(j->old, &left, j->keep);
            DeleteFileW(path_join(j->old, CACHE_MARK).s);
            RemoveDirectoryW(j->old.s);
            log_line("cache: emptied the old cache folder %s (%llu bytes, %d files in use stayed)", old8,
                     (unsigned long long)freed, left);
        } else log_line("cache: the old cache folder %s isn't one Rekodr made, so it stays", old8);
    }
    if (j->what == CACHE_EV_MOVED) cache_mark(j->cache, j->local);
    if (j->what == CACHE_EV_CLEARED && !cache_is_ours(j->cache, j->local)) {
        InterlockedExchange64(&g_cache.freed, 0);
        log_line("cache: not cleared: the cache folder isn't one Rekodr made");
    } else if (j->what == CACHE_EV_CLEARED) {
        u64 freed = cache_empty(j->cache, &left, j->keep, true);
        InterlockedIncrement(&g_cache.gen);
        InterlockedExchange64(&g_cache.freed, (LONG64)freed);
        InterlockedExchange(&g_cache.left, left);
        log_line("cache: cleared %llu bytes, %d files in use stayed", (unsigned long long)freed, left);
    }
    InterlockedExchange64(&g_cache.bytes, (LONG64)cache_bytes(j->cache));
    Event e = {};
    e.kind = EV_CACHE;
    e.a = j->what;
    free(j);
    InterlockedExchange(&g_cache.busy, 0);
    event_post(e);
    return 0;
}

static Path update_ready_file(); // update.cpp

// Starts a job unless one is running. Main thread.
static bool cache_job(i32 what, const Path &old = {})
{
    Path cache = cache_root();
    if (!cache.s[0]) return false;
    if (InterlockedCompareExchange(&g_cache.busy, 1, 0)) return false;
    CacheJob *j = (CacheJob *)calloc(1, sizeof *j);
    HANDLE th = 0;
    if (j) {
        j->what = what;
        j->cache = cache;
        j->old = path_is_full(old) ? old : Path{};
        j->local = g_app.paths.local_dir;
        j->keep = update_ready_file();
        th = thread_start(cache_job_thread, j);
    }
    if (!th) {
        free(j);
        InterlockedExchange(&g_cache.busy, 0);
        return false;
    }
    CloseHandle(th);
    return true;
}

static void cache_count() { cache_job(CACHE_EV_COUNTED); }
static bool cache_clear() { return cache_job(CACHE_EV_CLEARED); }

// The Cache folder setting changed from `old`: the old folder's kinds are emptied, and the new one counted.
static void cache_moved(const Path &old)
{
    if (!path_is_full(g_app.config.cache_dir) || !_wcsicmp(old.s, g_app.config.cache_dir.s)) return;
    InterlockedIncrement(&g_cache.gen);
    if (!cache_job(CACHE_EV_MOVED, old)) log_line("cache: moved while busy; the old folder stays");
}

static void library_cache_cleared(); // library.cpp

// A clear or a move ended: what was made from the old files is made again.
static void cache_on_event(const Event &e)
{
    if (e.a != CACHE_EV_COUNTED) library_cache_cleared();
}

// ---------------------------------------------------------------------------------------------------------------
// The thumbnails' pictures kept under CACHE_PICTURES_CAP, the least recently shown going first, down to nine tenths
// of it. Any thread; one trim at a time.

struct CacheFile {
    Path path;
    u64  bytes, used;
};

static int cache_file_cmp(const void *a, const void *b)
{
    u64 x = ((const CacheFile *)a)->used, y = ((const CacheFile *)b)->used;
    return x < y ? -1 : x > y;
}

static bool cache_is_picture(const wchar_t *name)
{
    size_t n = wcslen(name);
    return n > 4 && !_wcsicmp(name + n - 4, L".jpg");
}

static void cache_trim_pictures()
{
    if (!cache_is_ours(cache_root(), g_app.paths.local_dir)) return; // never a folder of the player's
    if (InterlockedCompareExchange(&g_cache.trimming, 1, 0)) return;
    CacheFile *files = 0;
    i32 n = 0, cap = 0;
    u64 total = 0;
    cache_walk(cache_path(CACHE_THUMBS), [&](const Path &p, const WIN32_FIND_DATAW &fd) {
        if (!cache_is_picture(fd.cFileName)) return; // probe notes are small and slow to make again
        if (n == cap) {
            i32 grown = cap ? cap * 2 : 1024;
            CacheFile *more = (CacheFile *)realloc(files, grown * sizeof *more);
            if (!more) return;
            files = more, cap = grown;
        }
        files[n++] = {p, cache_fd_bytes(fd), cache_ft(fd.ftLastWriteTime)};
        total += cache_fd_bytes(fd);
    });
    if (total > CACHE_PICTURES_CAP) {
        qsort(files, n, sizeof *files, cache_file_cmp);
        u64 was = total;
        i32 gone = 0;
        for (i32 i = 0; i < n && total > CACHE_PICTURES_CAP / 10 * 9; i++)
            if (DeleteFileW(files[i].path.s)) total -= files[i].bytes, gone++;
        log_line("cache: thumbnails held %llu MB; the %d least recently shown went",
                 (unsigned long long)(was >> 20), gone);
    }
    free(files);
    InterlockedExchange(&g_cache.trimming, 0);
}

// ---------------------------------------------------------------------------------------------------------------
// The unused sweep, once a run, when the library has been read and the games list is there (library.cpp asks):
// waveforms not opened in CACHE_UNUSED_DAYS go, and game art and lookups unused that long but for the games in
// `keep` (their art ids, gamedb.cpp). Pictures over their cap go too.

static i32 gamedb_sweep(const char (*keep)[48], i32 n, u64 older_than); // gamedb.cpp

struct CacheSweep {
    i32  n;
    char keep[1][48]; // n of them
};

static DWORD WINAPI cache_sweep_thread(void *arg)
{
    CacheSweep *s = (CacheSweep *)arg;
    u64 old = cache_now_ft() - (u64)(CACHE_UNUSED_DAYS * CACHE_FT_DAY);
    i32 waves = 0;
    cache_walk(cache_path(CACHE_WAVES), [&](const Path &p, const WIN32_FIND_DATAW &fd) {
        if (cache_ft(fd.ftLastWriteTime) < old && DeleteFileW(p.s)) waves++;
    });
    i32 games = gamedb_sweep(s->keep, s->n, old);
    if (waves || games)
        log_line("cache: %d waveforms and %d game art and lookup files unused for %g days went", waves, games,
                 CACHE_UNUSED_DAYS);
    free(s);
    cache_trim_pictures();
    return 0;
}

// Main thread, once a run, and only in a cache folder Rekodr made. `keep`: the art ids of the games with clips or
// sessions.
static void cache_sweep(const char (*keep)[48], i32 n)
{
    if (!cache_is_ours(cache_root(), g_app.paths.local_dir)) return;
    if (InterlockedExchange(&g_cache.swept, 1)) return;
    CacheSweep *s = (CacheSweep *)calloc(1, sizeof(CacheSweep) + (n > 0 ? n : 1) * 48);
    if (!s) return;
    s->n = n;
    if (n > 0) memcpy(s->keep, keep, (size_t)n * 48);
    HANDLE th = thread_start(cache_sweep_thread, s);
    if (th) CloseHandle(th);
    else free(s);
}

// ---------------------------------------------------------------------------------------------------------------
// The caches older versions kept elsewhere, deleted once by a thread of their own so the cache folder is the only
// one: <local>\thumbs, gamedb, arttex and update (but update\skip.txt, which an older exe put back by an update's
// rollback reads), the webcam copies (cam-<16 hex>.mp4) and Play files (preview-<digits>.mp4) in <local> and in the
// Playback cache folder older versions had (the settings' play_dir), %TEMP%\Rekodr\share, the Data folder's *.wave
// and the colours.bin of each buffer run Rekodr made (run_dir_is_ours). No video, edit, layer or session file is
// touched. It runs once (CACHE_OLD_DONE in the local folder, which an update's rollback deletes), never in a test
// copy. gamedb\packs.txt, which can't be made
// again, moves to <local>\packs.txt first, on the main thread, before anything reads it.
struct CacheOld {
    Path local, data, buffer, share, play;
};

static const wchar_t CACHE_OLD_DONE[] = L"old-caches-gone.txt";

static bool run_dir_is_ours(const Path &dir, bool video); // buflist.cpp

static i32 cache_old_delete(const CacheOld &o)
{
    i32 gone = 0;
    Path skip = o.local.s[0] ? path_join(o.local, L"update\\skip.txt") : Path{};
    auto del = [&](const Path &p, const WIN32_FIND_DATAW &) {
        if (skip.s[0] && !_wcsicmp(p.s, skip.s)) return;
        SetFileAttributesW(p.s, FILE_ATTRIBUTE_NORMAL);
        gone += delete_file(p.s);
    };
    auto tree = [&](const Path &dir) {
        if (!dir.s[0] || GetFileAttributesW(dir.s) == INVALID_FILE_ATTRIBUTES) return;
        cache_walk(dir, del, true);
        RemoveDirectoryW(dir.s);
    };
    auto each = [&](const Path &dir, const wchar_t *pattern, bool folders, auto &&fn) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(path_join(dir, pattern).s, &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            bool folder = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (folder != folders || fd.cFileName[0] == L'.' || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                continue;
            fn(path_join(dir, fd.cFileName), fd);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    };
    auto play = [&](const Path &dir) {
        each(dir, L"cam-*.mp4", false, [&](const Path &p, const WIN32_FIND_DATAW &fd) {
            const wchar_t *s = fd.cFileName + 4; // past "cam-"
            i32 hex = 0;
            while (iswxdigit(s[hex])) hex++;
            if (hex == 16 && !_wcsicmp(s + 16, L".mp4")) del(p, fd);
        });
        each(dir, L"preview-*.mp4", false, [&](const Path &p, const WIN32_FIND_DATAW &fd) {
            const wchar_t *s = fd.cFileName + 8; // past "preview-"
            bool digits = iswdigit(*s) != 0;
            while (iswdigit(*s)) s++;
            if (digits && !_wcsicmp(s, L".mp4")) del(p, fd);
        });
    };
    if (path_is_full(o.local)) {
        static const wchar_t *const OLD_TREES[] = {L"thumbs", L"gamedb", L"arttex", L"update"};
        for (const wchar_t *d : OLD_TREES) tree(path_join(o.local, d));
        play(o.local);
    }
    if (path_is_full(o.play) && _wcsicmp(o.play.s, o.local.s)) play(o.play);
    if (path_is_full(o.share)) tree(o.share);
    if (path_is_full(o.data)) each(o.data, L"*.wave", false, del);
    if (path_is_full(o.buffer))
        each(path_join(o.buffer, L"video"), L"*", true, [&](const Path &run, const WIN32_FIND_DATAW &) {
            if (run_dir_is_ours(run, true)) gone += DeleteFileW(path_join(run, L"colours.bin").s) != 0;
        });
    return gone;
}

// gamedb\packs.txt to <local>\packs.txt, never over one: the one file of the old caches that can't be made again
static void cache_old_packs(const Path &local)
{
    if (!path_is_full(local)) return;
    FileChange change;
    if (change.ok) MoveFileExW(path_join(local, L"gamedb\\packs.txt").s, path_join(local, L"packs.txt").s, 0);
}

// The Playback cache folder older versions had: the settings' play_dir, read once here; empty when there's none.
static Path cache_old_play_dir(const Path &settings)
{
    Path out = {};
    FILE *f = _wfopen(settings.s, L"rb");
    if (!f) return out;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        char *s = trim(line), *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        if (strcmp(trim(s), "play_dir")) continue;
        utf8_to_wide(trim(eq + 1), out.s, MAX_PATH);
        break;
    }
    fclose(f);
    return out;
}

static DWORD WINAPI cache_old_thread(void *arg)
{
    CacheOld *o = (CacheOld *)arg;
    if (i32 gone = cache_old_delete(*o)) log_line("cache: %d files of the caches kept elsewhere before went", gone);
    Path done = path_join(o->local, CACHE_OLD_DONE);
    FileChange change; // a rollback deletes it, so the next good version looks again
    if (change.ok)
        if (FILE *f = _wfopen(done.s, L"wb")) fclose(f);
    free(o);
    return 0;
}

// Whether the old caches are still to go: never in a test copy, and once
static bool cache_old_due(const Path &local, bool test_copy)
{
    return !test_copy && path_is_full(local) && !path_exists(path_join(local, CACHE_OLD_DONE).s);
}

// Main thread, at start, before the settings are first saved again (they still hold an older version's play_dir).
// The cache folder is marked as Rekodr's when it's new, then the old caches go once.
static void cache_old_start()
{
    cache_mark(cache_root(), g_app.paths.local_dir);
    if (!cache_old_due(g_app.paths.local_dir, is_test_copy())) return;
    cache_old_packs(g_app.paths.local_dir);
    CacheOld *o = (CacheOld *)calloc(1, sizeof(CacheOld));
    if (!o) return;
    o->local = g_app.paths.local_dir;
    o->buffer = g_app.config.buffer_dir;
    o->play = cache_old_play_dir(g_app.paths.settings);
    if (g_app.config.save_dir.s[0]) o->data = save_data_dir(g_app.config.save_dir);
    if (g_app.paths.link_dir.s[0]) { // %TEMP%\Rekodr\share, beside link
        o->share = g_app.paths.link_dir;
        if (wchar_t *slash = wcsrchr(o->share.s, L'\\')) wcscpy(slash + 1, L"share");
        else o->share = {};
    }
    HANDLE th = thread_start(cache_old_thread, o);
    if (th) CloseHandle(th);
    else free(o);
}
