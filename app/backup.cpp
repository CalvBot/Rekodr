// Backup: keeps a copy of the save folder's clips (and sessions, if asked) on another drive or a NAS folder, on a
// thread. It mirrors <save_dir>\{Data,Clips\<year>,Clips\<year>\Source,Sessions\<year>} into the same folders under
// backup_dir. Each run lists both sides and plans every file (backup_plan): Data is always kept, then the newest
// clips, then the newest sessions, up to the space cap; what's past the cap is deleted at the backup or not copied.
//
// Only the backup's own copies are ever deleted or written over: files it put there from this save folder, still with
// the size and time it left them. <local>\backup-<hash>.txt lists them, one list for each save folder and backup folder
// (backup_list_path). Any other file stays, takes no part in the cap, and a clip whose name it has isn't copied. With the
// list missing or damaged a run deletes nothing, and takes a file there with a clip's own size and time for its copy;
// with one that can't be read there is no run. Nor is there when the two folders are one, one is inside the other, or
// that can't be found out.
//
// 0.3.1 kept no list. The first run with no list on this PC, over a backup with 0.3.1's Deleted.txt in it, renames a
// file there that differs from the save folder's by that name to "<name> (older)" and copies the new one beside it.
//
// A clip or Data file deleted from the save folder stays at the backup for 30 days from the run that first finds it
// gone. Nothing counts as deleted in a folder that couldn't be listed whole. Sessions the save folder let go stay at
// the backup until the cap needs their room. Files written in the last two minutes wait for the next run. It runs a
// minute after start, then on a timer, and on Back up now. A measure-only run (Options) lists the backup without
// changing it.

enum BackupState : LONG { BACKUP_IDLE, BACKUP_RUNNING, BACKUP_DONE, BACKUP_FAILED };
enum BackupKind : u8 { BK_DATA, BK_CLIP, BK_SESSION, BK_KINDS };
enum BackupAct : u8 { BK_KEEP, BK_COPY, BK_DROP, BK_SKIP };

// One file, from either side or both
struct BackupFile {
    wchar_t rel[MAX_PATH]; // the same under the save folder and the backup folder
    u64 size;              // the save folder's, else the backup's
    i64 written;           // 100 ns since 1601: the save folder's, else the backup's
    u64 bk_size;           // the backup's
    i64 bk_written;
    u64 was_size;          // the save folder's when it was last copied
    i64 was_written;
    i64 gone_since;        // when a run first found it missing from the save folder; 0 = not gone
    u8 kind, act;
    bool at_src, at_bk;
    bool ours;             // the backup's file is our copy, as we left it
    bool unknown;          // its folder in the save folder couldn't be listed whole: missing there says nothing
    bool changed;          // the save folder's isn't what was last copied, or the backup has none
    bool fresh;            // written in the last two minutes, so maybe still being written: not copied this run
    bool older;            // the backup's file by this name is to be renamed first (backup_older)
};

struct Backup {
    volatile LONG state;
    volatile LONG stop;
    volatile LONG wanted;  // Back up now
    volatile LONG measure; // a measure-only run, for Options
    LONG before;           // the state before a measure-only run, which it puts back
    HANDLE thread;
    i64 next_us;           // the next run on the timer
    CRITICAL_SECTION lock; // guards what's below
    char current[128];     // the file being copied
    char error[200];       // the first failure of the last run
    i32 done, total, failed, dropped;
    i32 blocked;           // not copied: a file that isn't ours has the name
    char blocked_name[128]; // the first of them, shortened for Options
    u64 bytes;             // copied in the last run
    volatile LONG64 file_got, file_size;
    i64 ended_us;          // when the last run ended
    // What our copies take by kind, what other files in the same folders take, and the room: the drive's free space
    // plus our copies
    bool measured;
    u64 used[BK_KINDS], others, room;
    i64 last_us;           // the last backup without a failure (the list's `last`); 0 = none
    // What the run works on, copied from the config when it starts
    Path from, to;
    u64 list_hash;         // of the list's path: names this backup's half-copied file
    bool sessions, measure_only;
    f32 cap_gb;
};
static Backup g_backup;

static const i64 BACKUP_EVERY_US = 30ll * 60 * 1000000;
static const i64 BACKUP_SETTLE_100NS = 2ll * 60 * 10000000; // a file this fresh may still be being written
static const i64 BACKUP_KEEP_GONE_100NS = 30ll * 24 * 3600 * 10000000; // a deleted clip stays this long
static const u64 BACKUP_GB = 1000000000ull;
static const i64 BACKUP_STAMP_100NS = 2ll * 10000000; // how far a FAT drive or a NAS may round a file's time
static const ULONGLONG BACKUP_LIST_EVERY_MS = 60000;  // how often a long run writes its list

static void ui_wake(i32 frames); // ui.cpp

static i64 backup_ft(FILETIME ft) { return (i64)(((u64)ft.dwHighDateTime << 32) | ft.dwLowDateTime); }

static i64 backup_now_100ns()
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return backup_ft(ft);
}

// The cap when none is set: half the room, in whole GB, at least 1 GB
static u64 backup_default_cap(u64 room)
{
    u64 gb = room / 2 / BACKUP_GB;
    return (gb ? gb : 1) * BACKUP_GB;
}

static u64 backup_cap(f32 cap_gb, u64 room) { return cap_gb >= 0 ? (u64)((f64)cap_gb * BACKUP_GB) : backup_default_cap(room); }

static int backup_rank_cmp(const void *pa, const void *pb)
{
    const BackupFile &a = *(const BackupFile *)pa, &b = *(const BackupFile *)pb;
    if (a.kind != b.kind) return a.kind < b.kind ? -1 : 1;
    return a.written > b.written ? -1 : a.written < b.written;
}

// Decides each file's act, and sorts the files in the order they're kept: Data, then clips newest first, then
// sessions newest first. Data is always kept; the rest is kept until one doesn't fit under the cap, and from there on
// goes: deleted at the backup (BK_DROP) or not copied (BK_SKIP). Clip and Data files gone from the save folder for
// 30 days go first of all. A file only at the save folder isn't copied while fresh, nor a session unless sessions are
// wanted. A file at the backup that isn't ours is left out (BK_SKIP), and without `drop` nothing goes. Returns the
// bytes our copies take after the run.
static u64 backup_plan(BackupFile *f, i32 n, u64 cap, i64 now, bool sessions, bool drop)
{
    qsort(f, n, sizeof *f, backup_rank_cmp);
    u64 total = 0;
    bool full = false;
    for (i32 i = 0; i < n; i++) {
        BackupFile &e = f[i];
        if (e.at_bk && !e.ours) {
            e.act = BK_SKIP;
            continue;
        }
        if (!e.at_src && e.unknown) { // it may still be in the save folder
            total += e.bk_size;
            e.act = BK_KEEP;
            continue;
        }
        if (drop && !e.at_src && e.kind != BK_SESSION && e.gone_since && now - e.gone_since >= BACKUP_KEEP_GONE_100NS) {
            e.act = BK_DROP;
            continue;
        }
        bool wanted = e.kind != BK_SESSION || sessions;
        if (!e.at_bk && (e.fresh || !wanted)) {
            e.act = BK_SKIP;
            continue;
        }
        if (e.kind != BK_DATA && (full || total + e.size > cap)) {
            full = true;
            e.act = !e.at_bk ? BK_SKIP : drop ? BK_DROP : BK_KEEP;
            if (e.act == BK_KEEP) total += e.bk_size;
            continue;
        }
        bool copy = e.at_src && e.changed && !e.fresh && wanted;
        total += copy || !e.at_bk ? e.size : e.bk_size;
        e.act = copy ? BK_COPY : BK_KEEP;
    }
    return total;
}

static void backup_fail(const char *file, const char *fmt, ...)
{
    EnterCriticalSection(&g_backup.lock);
    if (!g_backup.error[0]) {
        char why[sizeof g_backup.error];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(why, sizeof why, fmt, ap);
        va_end(ap);
        snprintf(g_backup.error, sizeof g_backup.error, "%s%s%s", file ? file : "", file ? " " : "", why);
        log_line("backup: %s%s%s", file ? log_tag(file).s : "", file ? " " : "", why);
    }
    LeaveCriticalSection(&g_backup.lock);
}

static bool backup_skip_name(const wchar_t *name)
{
    size_t n = wcslen(name);
    return name[0] == L'.' || (n > 5 && !_wcsicmp(name + n - 5, L".part")) || (n > 4 && !_wcsicmp(name + n - 4, L".tmp"));
}

static bool backup_dir_exists(const wchar_t *p)
{
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static bool backup_is_year(const wchar_t *name)
{
    return wcslen(name) == 4 && iswdigit(name[0]) && iswdigit(name[1]) && iswdigit(name[2]) && iswdigit(name[3]);
}

struct BackupList {
    BackupFile *f;
    i32 n, cap;
    bool short_bk; // a folder at the backup couldn't be listed: its files aren't in here
};

static BackupFile *backup_add(BackupList *l)
{
    if (l->n == l->cap) {
        i32 cap = l->cap ? l->cap * 2 : 256;
        BackupFile *f = (BackupFile *)realloc(l->f, sizeof *f * (size_t)cap);
        if (!f) return 0;
        l->f = f;
        l->cap = cap;
    }
    BackupFile *e = &l->f[l->n++];
    memset(e, 0, sizeof *e);
    return e;
}

// The files of one mirrored folder on both sides (the save folder's only when `src`). When the backup's can't be
// listed whole, none of the folder's files are added: the run leaves it alone.
static void backup_list_dir(BackupList *l, const wchar_t *rel_dir, u8 kind, bool src, i64 now)
{
    i32 first = l->n;
    size_t rl = wcslen(rel_dir) + 1;
    bool unknown = false;
    for (i32 side = src ? 0 : 1; side < 2 && !g_backup.stop; side++) {
        WIN32_FIND_DATAW fd = {};
        Path dir = path_join(side ? g_backup.to : g_backup.from, rel_dir);
        DWORD err = g_read_fail ? g_read_fail(dir.s, 0) : 0;
        HANDLE h = err ? INVALID_HANDLE_VALUE : FindFirstFileW(path_join(dir, L"*").s, &fd);
        if (h == INVALID_HANDLE_VALUE && !err) err = GetLastError();
        if (!err) {
            i32 at = 1;
            do {
                if ((err = g_read_fail ? g_read_fail(dir.s, at++) : 0) != 0) break;
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || backup_skip_name(fd.cFileName)) continue;
                i64 written = backup_ft(fd.ftLastWriteTime);
                u64 size = ((u64)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
                BackupFile *e = 0;
                if (side)
                    for (i32 i = first; i < l->n && !e; i++)
                        if (!_wcsicmp(l->f[i].rel + rl, fd.cFileName)) e = &l->f[i];
                if (!e) {
                    if (!(e = backup_add(l))) {
                        err = ERROR_NOT_ENOUGH_MEMORY;
                        break;
                    }
                    swprintf(e->rel, MAX_PATH, L"%s\\%s", rel_dir, fd.cFileName);
                    e->kind = kind;
                    e->size = size;
                    e->written = written;
                }
                if (!side) {
                    e->at_src = true;
                    e->fresh = now - written < BACKUP_SETTLE_100NS;
                } else {
                    e->at_bk = true;
                    e->bk_size = size;
                    e->bk_written = written;
                }
            } while (!g_backup.stop && (FindNextFileW(h, &fd) || (err = GetLastError(), false)));
            if (err == ERROR_NO_MORE_FILES) err = 0;
            FindClose(h);
        }
        if (!err) continue;
        bool none = err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
        if (!none)
            backup_fail(0, "%ls %s couldn't be read (%d)", rel_dir, side ? "at the backup" : "in the save folder", (int)err);
        if (!side) {
            unknown = true; // also when it isn't there: a folder gone as a whole isn't taken for clips deleted
        } else if (!none) {
            l->n = first;
            l->short_bk = true;
        }
    }
    for (i32 i = first; i < l->n; i++) l->f[i].unknown = unknown;
}

// The year folders under <side>\<top> on either side, ascending
static i32 backup_years(BackupList *l, const wchar_t *top, i32 *out, i32 cap)
{
    i32 n = 0;
    for (i32 side = 0; side < 2; side++) {
        WIN32_FIND_DATAW fd;
        Path dir = path_join(side ? g_backup.to : g_backup.from, top);
        DWORD err = g_read_fail ? g_read_fail(dir.s, 0) : 0;
        HANDLE h = err ? INVALID_HANDLE_VALUE : FindFirstFileW(path_join(dir, L"*").s, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !backup_is_year(fd.cFileName)) continue;
                i32 y = _wtoi(fd.cFileName), k = 0;
                while (k < n && out[k] != y) k++;
                if (k == n && n < cap) out[n++] = y;
            } while (FindNextFileW(h, &fd));
            err = GetLastError();
            FindClose(h);
        } else if (!err) {
            err = GetLastError();
        }
        if (err == ERROR_NO_MORE_FILES || err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) continue;
        backup_fail(0, "%ls %s couldn't be read (%d)", top, side ? "at the backup" : "in the save folder", (int)err);
        if (side) l->short_bk = true;
    }
    for (i32 i = 1; i < n; i++)
        for (i32 j = i; j > 0 && out[j - 1] > out[j]; j--) {
            i32 t = out[j];
            out[j] = out[j - 1];
            out[j - 1] = t;
        }
    return n;
}

static void backup_list(BackupList *l, i64 now)
{
    backup_list_dir(l, L"Data", BK_DATA, true, now);
    i32 years[64];
    wchar_t rel[64];
    i32 n = backup_years(l, L"Clips", years, COUNT(years));
    for (i32 i = 0; i < n; i++) {
        swprintf(rel, COUNT(rel), L"Clips\\%d", years[i]);
        backup_list_dir(l, rel, BK_CLIP, true, now);
        swprintf(rel, COUNT(rel), L"Clips\\%d\\Source", years[i]);
        backup_list_dir(l, rel, BK_CLIP, true, now);
    }
    n = backup_years(l, L"Sessions", years, COUNT(years));
    for (i32 i = 0; i < n; i++) {
        swprintf(rel, COUNT(rel), L"Sessions\\%d", years[i]);
        backup_list_dir(l, rel, BK_SESSION, g_backup.sessions, now);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Which folders the two are

struct BackupFolder {
    Path path;  // the real one, without links and mapped drives in it
    u32 volume; // 0 when the drive doesn't say
    u64 id;     // 0 when the drive gives none: FAT32 doesn't for its top folder, some shares for nothing
};

static BOOL(WINAPI *g_backup_info)(HANDLE, LPBY_HANDLE_FILE_INFORMATION) = GetFileInformationByHandle; // tests' own
static DWORD(WINAPI *g_backup_final)(HANDLE, LPWSTR, DWORD, DWORD) = GetFinalPathNameByHandleW;        // tests' own

// What a folder (or file) is known by: 0, or the error when it has neither an ID nor a real path.
static DWORD backup_folder(const wchar_t *path, BackupFolder *out)
{
    *out = {};
    HANDLE h = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, 0);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    BY_HANDLE_FILE_INFORMATION info;
    if (g_backup_info(h, &info)) {
        out->volume = info.dwVolumeSerialNumber;
        out->id = ((u64)info.nFileIndexHigh << 32) | info.nFileIndexLow;
    } else {
        DWORD serial = 0;
        if (GetVolumeInformationByHandleW(h, 0, 0, &serial, 0, 0, 0, 0)) out->volume = serial;
    }
    DWORD n = g_backup_final(h, out->path.s, MAX_PATH, 0);
    DWORD err = !n ? GetLastError() : n >= MAX_PATH ? ERROR_FILENAME_EXCED_RANGE : 0;
    CloseHandle(h);
    if (!err) return 0;
    if (!out->id) return err;
    // Some virtual drives have no real path: the one it was asked by, written the same way
    Path full = {};
    n = GetFullPathNameW(path, MAX_PATH, full.s, 0);
    if (!n || n >= MAX_PATH) return ERROR_FILENAME_EXCED_RANGE;
    bool done = !wcsncmp(full.s, L"\\\\?\\", 4), share = !done && !wcsncmp(full.s, L"\\\\", 2);
    return swprintf(out->path.s, MAX_PATH, L"%s%s", done ? L"" : share ? L"\\\\?\\UNC\\" : L"\\\\?\\",
                    full.s + (share ? 2 : 0)) < 0 ? ERROR_FILENAME_EXCED_RANGE : 0;
}

// Whether `in` is the folder `of` or inside it: by their real paths, then by the IDs of the folders from `in` up to its
// drive or share, as one folder can have two paths there.
static bool backup_within(const BackupFolder &in, const BackupFolder &of)
{
    size_t l = wcslen(of.path.s);
    if (l && of.path.s[l - 1] == L'\\') l--;
    if (!_wcsnicmp(in.path.s, of.path.s, l) && (!in.path.s[l] || in.path.s[l] == L'\\')) return true;
    BackupFolder at = in;
    for (i32 i = 0; of.id && i < MAX_PATH; i++) {
        if (at.volume == of.volume && at.id == of.id) return true;
        Path up = at.path;
        wchar_t *root = up.s + (wcsncmp(up.s, L"\\\\?\\", 4) ? 0 : 4);
        size_t n = wcslen(root);
        while (n && root[n - 1] == L'\\') root[--n] = 0;
        i32 parts = 0;
        for (wchar_t *c = root; *c; c++) parts += *c == L'\\';
        if (parts < (_wcsnicmp(root, L"UNC\\", 4) ? 1 : 3)) return false; // at a drive, or UNC\<server>\<share>
        wchar_t *slash = wcsrchr(root, L'\\');
        slash[parts == 1] = 0; // "C:\" keeps its backslash
        if (backup_folder(up.s, &at)) return false; // not ours to read: the paths have told
    }
    return false;
}

// Why the backup can't run between the two folders, "" when it can: they are one folder, under whatever names, one is
// inside the other, or that can't be found out. `probe` also looks whether a file made in one shows in the other: two
// shares of a NAS can be one folder with two IDs.
static void backup_folders_check(const Path &from, const Path &to, bool probe, BackupFolder *f, BackupFolder *t,
                                 char *why, i32 cap)
{
    why[0] = 0;
    DWORD err = backup_folder(from.s, f);
    if (!err) err = backup_folder(to.s, t);
    bool one = !err && (backup_within(*t, *f) || backup_within(*f, *t));
    if (!one && !err && probe) {
        wchar_t name[48];
        LARGE_INTEGER tick;
        QueryPerformanceCounter(&tick);
        swprintf(name, COUNT(name), L".rekodr-%08x%016llx.tmp", (u32)GetCurrentProcessId(), (unsigned long long)tick.QuadPart);
        HANDLE h = CreateFileW(path_join(to, name).s, GENERIC_WRITE | DELETE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, CREATE_NEW,
                               FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE, 0);
        if (h == INVALID_HANDLE_VALUE) {
            snprintf(why, cap, "nothing can be written to the backup folder (%d)", (int)GetLastError());
            return;
        }
        Path seen = path_join(from, name);
        err = g_read_fail ? g_read_fail(seen.s, 0) : 0;
        if (!err && GetFileAttributesW(seen.s) == INVALID_FILE_ATTRIBUTES) err = GetLastError();
        one = !err;
        if (err == ERROR_FILE_NOT_FOUND) err = 0; // any other error doesn't say that it isn't there
        CloseHandle(h);
    }
    if (one) snprintf(why, cap, "the backup folder and the save folder are the same, or one is inside the other");
    else if (err) snprintf(why, cap, "it can't be told whether the backup folder is the save folder (%d)", (int)err);
}

// ---------------------------------------------------------------------------------------------------------------
// The list of our copies

struct BackupOwn {
    u64 hash;                 // of rel
    i64 was_written, written; // the save folder's file when it was copied, and the copy
    u64 was_size, size;
    i64 gone_since;
    wchar_t rel[MAX_PATH];
    bool seen;
};

struct BackupOwns {
    BackupOwn *e;
    i32 n, cap;
    i64 last; // when the last backup without a failure ended, 100 ns since 1601
};

static const char BACKUP_FORMAT[] = "rekodr backup 1";

static u64 backup_rel_hash(const wchar_t *rel, u64 h = 14695981039346656037ull)
{
    wchar_t low[MAX_PATH];
    size_t n = 0;
    for (; rel[n] && n < MAX_PATH - 1; n++) low[n] = towlower(rel[n]);
    return fnv64(low, n * sizeof(wchar_t), h);
}

// The list for this save folder and this backup folder. Another folder at the same path, as on a new drive, has
// another ID and so a list of its own. A drive that comes back under another letter keeps its list.
static Path backup_list_path(const BackupFolder &f, const BackupFolder &t)
{
    auto name_of = [](const BackupFolder &b) {
        bool letter = !wcsncmp(b.path.s, L"\\\\?\\", 4) && b.path.s[4] && b.path.s[5] == L':';
        return b.path.s + (letter ? 6 : 0);
    };
    u64 ids[] = {f.volume, f.id, t.volume, t.id};
    u64 h = backup_rel_hash(name_of(t), backup_rel_hash(name_of(f), fnv64(ids, sizeof ids)));
    wchar_t name[48];
    swprintf(name, COUNT(name), L"backup-%016llx.txt", (unsigned long long)h);
    return path_join(g_app.paths.local_dir, name);
}

// Reads the list: the format's line, "last <time>", a line per copy, then "end <hash of all before it>". 1 when it's
// read whole, 0 when there is none or it's damaged (`o` is empty then), -1 when it can't be read now (*err).
static i32 backup_owns_read(const Path &file, BackupOwns *o, DWORD *err)
{
    *o = {};
    i64 size = 0;
    char *text = read_file(file.s, &size, err);
    if (*err) return -1;
    if (!text) return 0;
    char *end = 0;
    for (char *p = text; (p = strstr(p, "\nend ")) != 0; p++) end = p + 1;
    bool ok = end && starts_with(text, BACKUP_FORMAT) && text[sizeof BACKUP_FORMAT - 1] == '\n';
    if (ok) {
        char *stop = 0;
        u64 want = _strtoui64(end + 4, &stop, 16);
        ok = stop == end + 20 && !strcmp(stop, "\n") && want == fnv64(text, (size_t)(end - text));
    }
    if (ok) {
        *end = 0;
        char *line = text + sizeof BACKUP_FORMAT, *next = strchr(line, '\n');
        ok = next && sscanf_s(line, "last %lld", &o->last) == 1;
        for (line = next ? next + 1 : line; ok && *line; line = next) {
            next = strchr(line, '\n');
            *next++ = 0; // every line before "end" has one
            BackupOwn e = {};
            i32 at = 0;
            ok = sscanf_s(line, "%lld %llu %lld %llu %lld %n", &e.was_written, &e.was_size, &e.written, &e.size,
                          &e.gone_since, &at) == 5 && at && line[at];
            if (!ok) break;
            utf8_to_wide(line + at, e.rel, MAX_PATH);
            e.hash = backup_rel_hash(e.rel);
            if (o->n == o->cap) {
                i32 cap = o->cap ? o->cap * 2 : 256;
                BackupOwn *g = (BackupOwn *)realloc(o->e, sizeof *g * (size_t)cap);
                if (!g) {
                    ok = false;
                    break;
                }
                o->e = g;
                o->cap = cap;
            }
            o->e[o->n++] = e;
        }
    }
    free(text);
    if (ok) return 1;
    free(o->e);
    *o = {};
    log_line("backup: the list of its copies is damaged: nothing is deleted this time, and a new one is started");
    return 0;
}

// Writes the list whole: our copies among the files, and those listed before in folders this run couldn't read. With
// `planned` also the copies still to be made, as they will be: after a run that was cut off they're known by that. One
// to be written over has two lines then.
static bool backup_owns_write(const Path &file, const BackupList &l, const BackupOwns &o, bool planned)
{
    FILE *f = file_new(file);
    if (!f) return false;
    u64 hash = fnv64("", 0);
    auto line = [&](const char *t) {
        fputs(t, f);
        hash = fnv64(t, strlen(t), hash);
    };
    auto copy = [&](const wchar_t *rel, i64 was_written, u64 was_size, i64 written, u64 size, i64 gone) {
        char u[MAX_PATH * 3], t[MAX_PATH * 3 + 128];
        wide_to_utf8(rel, u, sizeof u);
        snprintf(t, sizeof t, "%lld %llu %lld %llu %lld %s\n", (long long)was_written, (unsigned long long)was_size,
                 (long long)written, (unsigned long long)size, (long long)gone, u);
        line(t);
    };
    char head[80];
    snprintf(head, sizeof head, "%s\nlast %lld\n", BACKUP_FORMAT, (long long)o.last);
    line(head);
    for (i32 i = 0; i < l.n; i++) {
        const BackupFile &e = l.f[i];
        if (e.at_bk && e.ours) copy(e.rel, e.was_written, e.was_size, e.bk_written, e.bk_size, e.gone_since);
        if (planned && e.act == BK_COPY) copy(e.rel, e.written, e.size, e.written, e.size, 0);
    }
    for (i32 i = 0; l.short_bk && i < o.n; i++) {
        const BackupOwn &e = o.e[i];
        if (!e.seen) copy(e.rel, e.was_written, e.was_size, e.written, e.size, e.gone_since);
    }
    fprintf(f, "end %016llx\n", (unsigned long long)hash);
    return file_new_done(f, file);
}

static bool backup_stamp_same(u64 size, i64 written, u64 size2, i64 written2)
{
    i64 d = written - written2;
    return size == size2 && d <= BACKUP_STAMP_100NS && d >= -BACKUP_STAMP_100NS;
}

// Which of the backup's files are ours: those on the list that still are as we left them. Without a list (`listed`
// false) those with a clip's own size and time; with one such a file may have been put there by the player. Then what
// changed, and what is gone.
static void backup_own(BackupList *l, BackupOwns *o, bool listed, i64 now)
{
    for (i32 i = 0; i < l->n; i++) {
        BackupFile &e = l->f[i];
        BackupOwn *k = 0;
        u64 h = backup_rel_hash(e.rel);
        for (i32 j = 0; j < o->n; j++) {
            BackupOwn &c = o->e[j];
            if (c.hash != h || _wcsicmp(c.rel, e.rel)) continue;
            c.seen = true;
            if (e.at_bk && backup_stamp_same(e.bk_size, e.bk_written, c.size, c.written)) k = &c;
        }
        if (!e.at_bk) {
            e.changed = true;
            continue;
        }
        if (k) {
            e.ours = true;
            e.was_size = k->was_size;
            e.was_written = k->was_written;
            e.gone_since = e.at_src ? 0 : k->gone_since;
        } else if (!listed && e.at_src && backup_stamp_same(e.bk_size, e.bk_written, e.size, e.written)) {
            e.ours = true;
            e.was_size = e.size;
            e.was_written = e.written;
        }
        if (!e.ours) continue;
        e.changed = e.at_src && (e.size != e.was_size || e.written != e.was_written);
        if (!e.at_src && !e.unknown && e.kind != BK_SESSION && !e.gone_since) e.gone_since = now;
    }
}

// The free space where the backup folder is, or would be made. False when it can't be read.
static bool backup_free(const Path &to, u64 *bytes)
{
    Path p = to;
    *bytes = 0;
    for (;;) {
        ULARGE_INTEGER avail;
        if (GetDiskFreeSpaceExW(p.s, &avail, 0, 0)) {
            *bytes = avail.QuadPart;
            return true;
        }
        DWORD err = GetLastError();
        wchar_t *slash = wcsrchr(p.s, L'\\');
        if ((err != ERROR_PATH_NOT_FOUND && err != ERROR_FILE_NOT_FOUND) || !slash || slash - p.s < 2) return false;
        *slash = 0;
    }
}

// Whether the backup's file is another than the save folder's, which a link can lead to as well. False too when that
// can't be told.
static bool backup_two_files(const BackupFile &e)
{
    Path src = path_join(g_backup.from, e.rel), dst = path_join(g_backup.to, e.rel);
    BackupFolder s, d;
    if (backup_folder(src.s, &s) || backup_folder(dst.s, &d) || !_wcsicmp(s.path.s, d.path.s)) return false;
    if (s.id && d.id && (s.volume == d.volume || s.id != d.id)) return s.id != d.id;
    // Without IDs, or with one ID on what may be two shares of one drive: one file, held by us alone under the one name,
    // can't be opened by the other
    HANDLE held = CreateFileW(dst.s, GENERIC_READ, 0, 0, OPEN_EXISTING, 0, 0);
    if (held == INVALID_HANDLE_VALUE) return false;
    HANDLE other = CreateFileW(src.s, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0,
                               OPEN_EXISTING, 0, 0);
    if (other != INVALID_HANDLE_VALUE) CloseHandle(other);
    CloseHandle(held);
    return other != INVALID_HANDLE_VALUE;
}

// Whether the backup's file still is the copy we left there, looked at just before it's deleted or written over. False
// too when the save folder's isn't as it was listed: gone, or back.
static bool backup_as_left(const BackupFile &e)
{
    Path dst = path_join(g_backup.to, e.rel);
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!e.ours || !GetFileAttributesExW(dst.s, GetFileExInfoStandard, &a) ||
        !backup_stamp_same(((u64)a.nFileSizeHigh << 32) | a.nFileSizeLow, backup_ft(a.ftLastWriteTime), e.bk_size,
                           e.bk_written))
        return false;
    BackupFolder s;
    DWORD err = backup_folder(path_join(g_backup.from, e.rel).s, &s);
    if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return !e.at_src;
    if (err || (!e.at_src && e.kind != BK_SESSION)) return false; // sessions aren't listed there when they're off
    return backup_two_files(e);
}

// Whether this is the first run over a backup 0.3.1 made: no list of ours on this PC, for any folders, and its
// Deleted.txt is there.
static bool backup_first_run()
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(g_app.paths.local_dir, L"backup-*.txt").s, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        FindClose(h);
        return false;
    }
    return GetLastError() == ERROR_FILE_NOT_FOUND && path_exists(path_join(g_backup.to, L"Deleted.txt").s);
}

// Renames the backup's file to the first free of "<name> (older).<ext>", "<name> (older 2).<ext>" and so on, never over
// another file. False when it couldn't: it's where it was.
static bool backup_older(const BackupFile &e)
{
    Path was = path_join(g_backup.to, e.rel);
    const wchar_t *dot = wcsrchr(was.s, L'.'), *slash = wcsrchr(was.s, L'\\');
    if (!dot || dot < slash) dot = was.s + wcslen(was.s);
    if (!backup_two_files(e)) return false;
    for (i32 n = 1; n < 100; n++) {
        wchar_t number[8] = L"";
        if (n > 1) swprintf(number, COUNT(number), L" %d", n);
        Path to = {};
        if (swprintf(to.s, MAX_PATH, L"%.*s (older%s)%s", (int)(dot - was.s), was.s, number, dot) < 0) return false;
        if (MoveFileExW(was.s, to.s, 0)) return true;
        DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS && err != ERROR_FILE_EXISTS) return false;
    }
    return false;
}

// A file's name without its folder, for a line of Options: a long one keeps its start and its end.
static void backup_short_name(const wchar_t *rel, char *out, i32 cap)
{
    const wchar_t *name = wcsrchr(rel, L'\\');
    name = name ? name + 1 : rel;
    size_t n = wcslen(name), head = 22, tail = n > 10 ? n - 10 : 0;
    wchar_t w[40];
    if (n < COUNT(w)) {
        wide_to_utf8(name, out, cap);
        return;
    }
    if (IS_HIGH_SURROGATE(name[head - 1])) head--; // no half characters
    if (IS_LOW_SURROGATE(name[tail])) tail++;
    swprintf(w, COUNT(w), L"%.*s...%s", (int)head, name, name + tail);
    wide_to_utf8(w, out, cap);
}

static void backup_blocked(const BackupFile &e)
{
    EnterCriticalSection(&g_backup.lock);
    if (!g_backup.blocked++) backup_short_name(e.rel, g_backup.blocked_name, sizeof g_backup.blocked_name);
    LeaveCriticalSection(&g_backup.lock);
    log_line("backup: %s isn't copied: another file there has its name", log_tag(e.rel).s);
}

static DWORD CALLBACK backup_progress(LARGE_INTEGER total, LARGE_INTEGER got, LARGE_INTEGER, LARGE_INTEGER, DWORD,
                                      DWORD, HANDLE, HANDLE, LPVOID)
{
    InterlockedExchange64(&g_backup.file_size, total.QuadPart);
    InterlockedExchange64(&g_backup.file_got, got.QuadPart);
    return g_backup.stop ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
}

// Copies one file, over our own copy or to a name that is free: never over another file.
static void backup_copy(BackupFile &e)
{
    Path src = path_join(g_backup.from, e.rel), dst = path_join(g_backup.to, e.rel);
    const wchar_t *name = wcsrchr(e.rel, L'\\');
    char u[128];
    wide_to_utf8(name ? name + 1 : e.rel, u, sizeof u);
    EnterCriticalSection(&g_backup.lock);
    str_set(g_backup.current, u);
    LeaveCriticalSection(&g_backup.lock);
    InterlockedExchange64(&g_backup.file_got, 0);
    InterlockedExchange64(&g_backup.file_size, (LONG64)e.size);

    Path dir = dst;
    wchar_t *slash = wcsrchr(dir.s, L'\\');
    if (slash) *slash = 0;
    SHCreateDirectoryExW(0, dir.s, 0);
    wchar_t half[48];
    swprintf(half, COUNT(half), L".rekodr-%016llx.part", (unsigned long long)g_backup.list_hash);
    Path part = path_join(dir, half); // a name of our own, so no other file is written over
    BOOL cancel = FALSE;
    DWORD err = CopyFileExW(src.s, part.s, backup_progress, 0, &cancel, 0) ? 0 : GetLastError();
    bool taken = !err && e.at_bk && !backup_as_left(e);
    if (!err && !taken && !MoveFileExW(part.s, dst.s, MOVEFILE_WRITE_THROUGH | (e.at_bk ? MOVEFILE_REPLACE_EXISTING : 0))) {
        err = GetLastError();
        taken = !e.at_bk && (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS);
    }
    if (err || taken) {
        DeleteFileW(part.s); // only the half-copied file of this run
        if (g_backup.stop) return;
        if (taken) { // one of ours stays on the list, which knows it only while it's as we left it
            backup_blocked(e);
            return;
        }
        g_backup.failed++;
        backup_fail(u, "couldn't be copied (%d)", (int)err);
        return;
    }
    // What the drive made of its size and time: a later run knows the copy by them
    WIN32_FILE_ATTRIBUTE_DATA a;
    bool told = GetFileAttributesExW(dst.s, GetFileExInfoStandard, &a) != 0;
    e.bk_size = told ? ((u64)a.nFileSizeHigh << 32) | a.nFileSizeLow : e.size;
    e.bk_written = told ? backup_ft(a.ftLastWriteTime) : e.written;
    e.was_size = e.size;
    e.was_written = e.written;
    e.at_bk = e.ours = true;
    g_backup.done++;
    g_backup.bytes += e.size;
}

// What our copies and the other files take now
static void backup_count(const BackupList &l, u64 (&used)[BK_KINDS], u64 *others)
{
    memset(used, 0, sizeof used);
    *others = 0;
    for (i32 i = 0; i < l.n; i++)
        if (l.f[i].at_bk) (l.f[i].ours ? used[l.f[i].kind] : *others) += l.f[i].bk_size;
}

static i64 backup_us(i64 t) { return t ? (t - 116444736000000000LL) / 10 : 0; }

// The run between two folders that are there. A measure only reads.
static void backup_run(bool measure)
{
    Path list = {};
    BackupOwns own = {};
    i32 listed = 0;
    bool known = false; // whether the save folder is told from another one at its path later
    if (backup_dir_exists(g_backup.to.s)) { // a measure can come before the folder is made
        char why[160];
        BackupFolder from, to;
        backup_folders_check(g_backup.from, g_backup.to, !measure, &from, &to, why, sizeof why);
        if (why[0]) {
            if (!measure) backup_fail(0, "%s", why);
            return;
        }
        known = from.volume || from.id;
        list = backup_list_path(from, to);
        g_backup.list_hash = backup_rel_hash(list.s);
        DWORD err = 0;
        listed = backup_owns_read(list, &own, &err);
        if (listed < 0) {
            if (!measure) backup_fail(0, "the list of its copies can't be read (%d)", (int)err);
            return;
        }
    }
    i64 now = backup_now_100ns();
    BackupList l = {};
    backup_list(&l, now);
    // It went meanwhile: its copies aren't gone, so the list stays
    if ((listed || !measure) && !backup_dir_exists(g_backup.to.s)) {
        if (!measure) backup_fail(0, "the backup folder went away");
        free(l.f);
        free(own.e);
        return;
    }
    backup_own(&l, &own, listed > 0, now);
    u64 used[BK_KINDS], held = 0, others, left;
    backup_count(l, used, &others);
    for (u64 u : used) held += u;
    bool room = backup_free(g_backup.to, &left);
    if (room) {
        EnterCriticalSection(&g_backup.lock);
        memcpy(g_backup.used, used, sizeof used);
        g_backup.others = others;
        g_backup.room = left + held;
        g_backup.last_us = backup_us(own.last);
        g_backup.measured = true;
        LeaveCriticalSection(&g_backup.lock);
    } else if (!measure) {
        backup_fail(0, "the free space at the backup can't be read");
    }
    if (measure || !room || g_backup.stop) {
        free(l.f);
        free(own.e);
        return;
    }
    // A file to be renamed leaves its name free, so it's planned as one the backup doesn't have
    if (!listed && backup_first_run())
        for (i32 i = 0; i < l.n; i++) {
            BackupFile &e = l.f[i];
            if (!e.at_src || !e.at_bk || e.ours) continue;
            e.older = e.changed = true;
            e.at_bk = false;
        }
    backup_plan(l.f, l.n, backup_cap(g_backup.cap_gb, left + held), now, g_backup.sessions, listed > 0 && known);
    // All of them before the list is written, as the next run renames none. One still being written makes room too: the
    // next run copies it
    u64 older = 0;
    for (i32 i = 0; i < l.n; i++) {
        BackupFile &e = l.f[i];
        if (!e.older) continue;
        if (g_backup.stop) { // with no list written, the next start's run does the rest
            free(l.f);
            free(own.e);
            return;
        }
        if ((e.act == BK_COPY || e.fresh) && backup_older(e)) {
            older += e.bk_size;
        } else {
            e.at_bk = true;
            e.act = BK_SKIP;
        }
    }
    for (i32 i = 0; i < l.n; i++) {
        const BackupFile &e = l.f[i];
        g_backup.total += e.act == BK_COPY;
        if (e.at_src && e.at_bk && !e.ours && !backup_stamp_same(e.size, e.written, e.bk_size, e.bk_written))
            backup_blocked(e);
    }
    for (i32 i = 0; i < l.n && !g_backup.stop; i++) {
        BackupFile &e = l.f[i];
        if (e.act != BK_DROP || !backup_as_left(e) || !DeleteFileW(path_join(g_backup.to, e.rel).s)) continue;
        g_backup.dropped++;
        e.at_bk = false;
    }
    auto save = [&](bool planned) {
        if (!backup_owns_write(list, l, own, planned)) backup_fail(0, "the list of its copies couldn't be written");
    };
    save(true);
    ULONGLONG saved = GetTickCount64();
    for (i32 i = 0; i < l.n && !g_backup.stop; i++) {
        if (l.f[i].act != BK_COPY) continue;
        backup_copy(l.f[i]);
        l.f[i].act = BK_KEEP;
        if (GetTickCount64() - saved < BACKUP_LIST_EVERY_MS) continue;
        save(true);
        saved = GetTickCount64();
    }
    if (!g_backup.stop && !g_backup.error[0]) own.last = backup_now_100ns();
    save(false);
    backup_count(l, used, &others);
    others += older;
    EnterCriticalSection(&g_backup.lock);
    memcpy(g_backup.used, used, sizeof used);
    g_backup.others = others;
    g_backup.last_us = backup_us(own.last);
    LeaveCriticalSection(&g_backup.lock);
    free(l.f);
    free(own.e);
}

static DWORD WINAPI backup_thread(void *)
{
    char to[MAX_PATH * 3];
    wide_to_utf8(g_backup.to.s, to, sizeof to);
    bool measure = g_backup.measure_only;
    if (!measure) log_line("backup: to %s%s", to, g_backup.sessions ? ", sessions too" : "");
    if (!backup_dir_exists(g_backup.from.s)) {
        if (!measure) backup_fail(0, "the save folder can't be reached");
    } else {
        if (!measure) SHCreateDirectoryExW(0, g_backup.to.s, 0);
        if (!measure && !backup_dir_exists(g_backup.to.s))
            backup_fail(0, "%s can't be reached (%d)", to, (int)GetLastError());
        else backup_run(measure);
    }
    if (measure) {
        InterlockedExchange(&g_backup.state, g_backup.before);
        ui_wake(3);
        return 0;
    }
    EnterCriticalSection(&g_backup.lock);
    g_backup.ended_us = now_us();
    g_backup.current[0] = 0;
    LeaveCriticalSection(&g_backup.lock);
    log_line("backup: %d of %d files copied (%llu bytes), %d deleted, %d failed, %d with a name taken there%s",
             g_backup.done, g_backup.total, (unsigned long long)g_backup.bytes, g_backup.dropped, g_backup.failed,
             g_backup.blocked, g_backup.stop ? ", stopped" : "");
    InterlockedExchange(&g_backup.state, g_backup.error[0] ? BACKUP_FAILED : BACKUP_DONE);
    ui_wake(3);
    return 0;
}

static void backup_start(bool measure)
{
    const Config &c = g_app.config;
    if (g_backup.state == BACKUP_RUNNING) return;
    if (g_backup.thread) {
        WaitForSingleObject(g_backup.thread, INFINITE);
        CloseHandle(g_backup.thread);
        g_backup.thread = 0;
    }
    g_backup.from = c.save_dir;
    g_backup.to = c.backup_dir;
    g_backup.sessions = c.backup_sessions;
    g_backup.cap_gb = c.backup_cap_gb;
    g_backup.measure_only = measure;
    g_backup.before = g_backup.state;
    if (!measure) {
        g_backup.error[0] = 0;
        g_backup.done = g_backup.total = g_backup.failed = g_backup.dropped = g_backup.blocked = 0;
        g_backup.bytes = 0;
    }
    InterlockedExchange(&g_backup.state, BACKUP_RUNNING);
    g_backup.thread = thread_start(backup_thread, 0);
}

static void backup_init()
{
    InitializeCriticalSection(&g_backup.lock);
    g_backup.next_us = now_us() + 60ll * 1000000; // after start has settled
}

// Once a second on the main thread: starts a run when one is due, or a measure Options asked for.
static void backup_tick()
{
    const Config &c = g_app.config;
    if (g_backup.state == BACKUP_RUNNING) {
        ui_wake(2); // the status line moves
        return;
    }
    if (!c.backup_dir.s[0]) return;
    i64 now = now_us();
    bool due = c.backup_on && (InterlockedExchange(&g_backup.wanted, 0) || now >= g_backup.next_us);
    if (due) {
        g_backup.next_us = now + BACKUP_EVERY_US;
        InterlockedExchange(&g_backup.measure, 0);
        backup_start(false);
    } else if (InterlockedExchange(&g_backup.measure, 0)) {
        backup_start(true);
    }
}

static void backup_now() { InterlockedExchange(&g_backup.wanted, 1); }

// Options wants the backup's size: after the folder changed, or when it isn't known yet
static void backup_measure()
{
    EnterCriticalSection(&g_backup.lock);
    g_backup.measured = false;
    LeaveCriticalSection(&g_backup.lock);
    InterlockedExchange(&g_backup.measure, 1);
}

static void backup_stop()
{
    InterlockedExchange(&g_backup.stop, 1);
    if (g_backup.thread) {
        WaitForSingleObject(g_backup.thread, 5000);
        CloseHandle(g_backup.thread);
        g_backup.thread = 0;
    }
}

// For the pipe's state line (Stream Deck)
static const char *backup_state_name()
{
    const Config &c = g_app.config;
    LONG s = g_backup.state;
    if (s == BACKUP_RUNNING && !g_backup.measure_only) return "running";
    if (!c.backup_on || !c.backup_dir.s[0]) return "off";
    if (s == BACKUP_FAILED) return "failed";
    if (s == BACKUP_DONE || g_backup.last_us) return "ok";
    return "waiting";
}

// A time for the status line: "14:05" today, else "26 Nov 14:05"
static void backup_when(i64 us, char *out, i32 cap)
{
    static const char *const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    auto local = [](i64 t, SYSTEMTIME *st) {
        u64 ft = (u64)(t * 10 + 116444736000000000LL);
        FILETIME f = {(DWORD)ft, (DWORD)(ft >> 32)};
        SYSTEMTIME utc;
        FileTimeToSystemTime(&f, &utc);
        SystemTimeToTzSpecificLocalTime(0, &utc, st);
    };
    SYSTEMTIME t, n;
    local(us, &t);
    local(now_us(), &n);
    if (t.wYear == n.wYear && t.wMonth == n.wMonth && t.wDay == n.wDay) snprintf(out, cap, "%02d:%02d", t.wHour, t.wMinute);
    else snprintf(out, cap, "%d %s %02d:%02d", t.wDay, months[(t.wMonth + 11) % 12], t.wHour, t.wMinute);
}

// One line for Options: what the backup is doing or last did.
static void backup_status(char *out, i32 cap)
{
    const Config &c = g_app.config;
    LONG s = g_backup.state;
    EnterCriticalSection(&g_backup.lock);
    char at[32] = "", last[32] = "";
    if (g_backup.ended_us) backup_when(g_backup.ended_us, at, sizeof at);
    if (g_backup.last_us) backup_when(g_backup.last_us, last, sizeof last);
    if (!c.backup_dir.s[0]) {
        snprintf(out, cap, "Choose a folder on another drive or a NAS");
    } else if (s == BACKUP_RUNNING && !g_backup.measure_only) {
        LONG64 got = g_backup.file_got, size = g_backup.file_size;
        if (g_backup.current[0])
            snprintf(out, cap, "Copying %s, %d of %d, %d%%", g_backup.current, g_backup.done + g_backup.failed + 1,
                     g_backup.total, size > 0 ? (int)(got * 100 / size) : 0);
        else snprintf(out, cap, "Looking for new files");
    } else if (s == BACKUP_FAILED) {
        snprintf(out, cap, "Failed at %s: %s", at, g_backup.error);
    } else if (!c.backup_on) {
        snprintf(out, cap, "Off");
    } else if (last[0] && g_backup.blocked) {
        if (g_backup.blocked == 1)
            snprintf(out, cap, "%s. 1 not copied, another file there has its name: %s", last, g_backup.blocked_name);
        else
            snprintf(out, cap, "%s. %d not copied, other files there have their names. The first: %s", last,
                     g_backup.blocked, g_backup.blocked_name);
    } else if (last[0]) {
        snprintf(out, cap, "%s", last);
    } else {
        snprintf(out, cap, "Not yet");
    }
    LeaveCriticalSection(&g_backup.lock);
}

// ---------------------------------------------------------------------------------------------------------------
// Places found on this PC for the backup, offered as picks in Options: the Google Drive, OneDrive and Dropbox
// folders their desktop apps sync, from those apps' own registry keys and files (nothing is signed in to), and
// mapped network drives (a NAS). A pick backs up into an APP_NAME folder there.

#pragma comment(lib, "mpr.lib")

struct BackupPlace {
    char name[64];
    Path dir;
};

static void backup_place_add(BackupPlace *out, i32 cap, i32 *n, const char *name, const wchar_t *dir)
{
    if (*n >= cap || !dir[0]) return;
    for (i32 i = 0; i < *n; i++)
        if (!_wcsicmp(out[i].dir.s, dir)) return;
    str_set(out[*n].name, name);
    swprintf(out[*n].dir.s, COUNT(out[*n].dir.s), L"%s", dir);
    size_t l = wcslen(out[*n].dir.s);
    if (l > 3 && out[*n].dir.s[l - 1] == '\\') out[*n].dir.s[l - 1] = 0;
    (*n)++;
}

// Google Drive's mount point as its setting holds it ("G", "G:" or a folder) as a folder: "G:\".
static void backup_mount_dir(const wchar_t *v, wchar_t *out, i32 cap)
{
    if (iswalpha(v[0]) && (!v[1] || (v[1] == ':' && (!v[2] || (v[2] == '\\' && !v[3]))))) swprintf(out, cap, L"%c:\\", towupper(v[0]));
    else swprintf(out, cap, L"%s", v);
}

// Dropbox's info.json: {"personal": {"path": ...}, "business": {"path": ...}}. Returns how many it holds.
static i32 backup_dropbox_paths(const char *json, i64 len, char (*out)[MAX_PATH * 3], const char **names)
{
    static const char *const keys[2] = {"personal.path", "business.path"};
    static const char *const shown[2] = {"Dropbox", "Dropbox (work)"};
    i32 n = 0;
    for (i32 i = 0; i < 2; i++)
        if (json_path(json, len, keys[i], out[n], MAX_PATH * 3)) names[n++] = shown[i];
    return n;
}

static i32 backup_places(BackupPlace *out, i32 cap)
{
    i32 n = 0;
    wchar_t v[MAX_PATH], dir[MAX_PATH];

    // Google Drive for desktop: its mount point setting, else a drive it has mounted (named "Google Drive")
    bool drive = false;
    static const HKEY roots[2] = {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE};
    for (i32 r = 0; r < 2 && !drive; r++) {
        DWORD bytes = sizeof v;
        if (RegGetValueW(roots[r], L"Software\\Google\\DriveFS", L"DefaultMountPoint", RRF_RT_REG_SZ, 0, v, &bytes) == ERROR_SUCCESS && v[0]) {
            backup_mount_dir(v, dir, MAX_PATH);
            drive = backup_dir_exists(dir);
        }
    }
    DWORD letters = GetLogicalDrives();
    DWORD old_mode = 0;
    SetThreadErrorMode(SEM_FAILCRITICALERRORS, &old_mode); // an empty card reader fails quietly, no "no disk" box
    for (i32 d = 0; d < 26 && !drive; d++) {
        if (!(letters & (1u << d))) continue;
        wchar_t root[4] = {(wchar_t)('A' + d), ':', '\\', 0};
        UINT type = GetDriveTypeW(root);
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) continue;
        wchar_t label[64] = L"";
        if (GetVolumeInformationW(root, label, COUNT(label), 0, 0, 0, 0, 0) && !_wcsicmp(label, L"Google Drive")) {
            wcscpy_s(dir, root);
            drive = true;
        }
    }
    SetThreadErrorMode(old_mode, 0);
    if (drive) {
        wchar_t mine[MAX_PATH];
        swprintf(mine, MAX_PATH, L"%s%sMy Drive", dir, dir[wcslen(dir) - 1] == '\\' ? L"" : L"\\");
        backup_place_add(out, cap, &n, "Google Drive", backup_dir_exists(mine) ? mine : dir);
    }

    // OneDrive: each account's folder
    HKEY accounts;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\OneDrive\\Accounts", 0, KEY_READ, &accounts) == ERROR_SUCCESS) {
        wchar_t sub[128];
        for (DWORD i = 0; RegEnumKeyW(accounts, i, sub, COUNT(sub)) == ERROR_SUCCESS; i++) {
            DWORD bytes = sizeof v;
            if (RegGetValueW(accounts, sub, L"UserFolder", RRF_RT_REG_SZ, 0, v, &bytes) != ERROR_SUCCESS || !backup_dir_exists(v)) continue;
            backup_place_add(out, cap, &n, _wcsnicmp(sub, L"Business", 8) ? "OneDrive" : "OneDrive (work)", v);
        }
        RegCloseKey(accounts);
    }

    // Dropbox: info.json in either AppData folder
    static const wchar_t *const appdata[2] = {L"LOCALAPPDATA", L"APPDATA"};
    for (i32 a = 0; a < 2; a++) {
        wchar_t base[MAX_PATH], info[MAX_PATH];
        if (!GetEnvironmentVariableW(appdata[a], base, MAX_PATH)) continue;
        swprintf(info, MAX_PATH, L"%s\\Dropbox\\info.json", base);
        FILE *f = _wfopen(info, L"rb");
        if (!f) continue;
        char json[8192];
        size_t len = fread(json, 1, sizeof json - 1, f);
        fclose(f);
        json[len] = 0;
        static char paths[2][MAX_PATH * 3];
        const char *names[2];
        i32 k = backup_dropbox_paths(json, (i64)len, paths, names);
        for (i32 i = 0; i < k; i++) {
            utf8_to_wide(paths[i], v, MAX_PATH);
            if (backup_dir_exists(v)) backup_place_add(out, cap, &n, names[i], v);
        }
    }

    // Mapped network drives, named after their share; not touched (one that's offline would hang a moment)
    for (i32 d = 0; d < 26; d++) {
        if (!(letters & (1u << d))) continue;
        wchar_t root[4] = {(wchar_t)('A' + d), ':', '\\', 0}, local[3] = {(wchar_t)('A' + d), ':', 0};
        if (GetDriveTypeW(root) != DRIVE_REMOTE) continue;
        wchar_t unc[MAX_PATH] = L"";
        DWORD ul = MAX_PATH;
        char name[64];
        if (WNetGetConnectionW(local, unc, &ul) == NO_ERROR && unc[0]) {
            const wchar_t *share = wcsrchr(unc, '\\');
            snprintf(name, sizeof name, "%ls (%c:)", share && share[1] ? share + 1 : unc, 'A' + d);
        } else {
            snprintf(name, sizeof name, "%c:", 'A' + d);
        }
        backup_place_add(out, cap, &n, name, root);
    }
    return n;
}

// The folder a pick backs up into: <place>\APP_NAME.
static Path backup_place_target(const BackupPlace &p)
{
    Path t;
    size_t l = wcslen(p.dir.s);
    swprintf(t.s, COUNT(t.s), L"%s%s%hs", p.dir.s, l && p.dir.s[l - 1] == '\\' ? L"" : L"\\", APP_NAME);
    return t;
}
