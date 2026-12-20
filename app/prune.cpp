// Pruning the buffer, on its own thread in the recorder role (record.cpp starts prune_thread). It reads the
// buffer's index files through buflist.cpp, as buffer.cpp does.
//
// Every finished file in the buffer, video and audio alike, is placed on the wall clock by its end time; the
// oldest go first. A file is finished when it's in its folder's list.csv, or, for files never listed
// (it died mid-segment), when it hasn't been written to for 5 minutes. The newest minute is never touched.
// Only run folders Rekodr made are read (run_dir_is_ours): a file in any other folder of the buffer stays.

struct PruneDir {
    wchar_t name[128];
    bool    video;    // v_*.mkv with anchor.txt: the screen's, or the webcam's (cam)
    bool    cam;
    bool    current;  // the run being written
    bool    ours;     // a run folder Rekodr made (run_dir_is_ours): the only kind whose files are deleted
    i64     idle_us;  // when list.csv (or the folder) last changed
    i32     media;    // media files in it
    i32     deleted;
};

struct PruneFile {
    i64  start_us, end_us;
    i64  size;
    i32  dir;
    i32  num;    // v_<num>.mkv / a_<num>.mka, or p_<num>.mkv (a preview: its master's times)
    bool listed; // finished for certain
    bool preview;
};

struct Pruner {
    PruneDir  *dirs;      // every folder of the buffer, grown as needed
    i32        dir_count, dir_cap;
    PruneFile *files;     // every segment of the buffer, grown as needed
    i32        file_count, file_cap;
    ListLine  *list;      // the folder being scanned's list.csv, grown as needed
    i32        list_count, list_cap;
    bool       freeing;      // the last pass deleted for free space (logged once per episode)
    u32       passes;
    bool      unread;     // this pass couldn't read a run's anchor.txt or list.csv: the oldest footage isn't known
};

static Pruner g_prune;

// "v_00012.mkv" -> 12 (and a preview's "p_00012.mkv"), or -1 when it isn't one of ours. Only names that match are
// ever deleted.
static i32 media_num(const char *name, bool video)
{
    if (name[0] != (video ? 'v' : 'a') && !(video && name[0] == 'p')) return -1;
    if (name[1] != '_' || !isdigit((u8)name[2])) return -1;
    char *end = 0;
    long n = strtol(name + 2, &end, 10);
    if (strcmp(end, video ? ".mkv" : ".mka")) return -1;
    return (i32)n;
}

static i32 media_num_w(const wchar_t *name, bool video)
{
    char n8[MAX_PATH];
    wide_to_utf8(name, n8, sizeof n8);
    return media_num(n8, video);
}

static int file_cmp(const void *a, const void *b)
{
    i64 x = ((const PruneFile *)a)->end_us, y = ((const PruneFile *)b)->end_us;
    return x < y ? -1 : x > y;
}

static const ListLine *list_find(i32 num)
{
    i32 lo = 0, hi = g_prune.list_count - 1;
    while (lo <= hi) {
        i32 mid = (lo + hi) / 2;
        i32 n = (i32)g_prune.list[mid].num;
        if (n == num) return &g_prune.list[mid];
        if (n < num) lo = mid + 1;
        else hi = mid - 1;
    }
    return 0;
}

// The time the folder's footage is measured from: anchor.txt for a video run, meta.json's start_us for an audio
// stream. 0 if there's none yet.
static i64 dir_origin(const Path &dir, bool video)
{
    if (video) return run_anchor(dir);
    char *text = read_file(path_join(dir, L"meta.json").s, 0);
    if (!text) return 0;
    i64 us = 0;
    const char *k = strstr(text, "\"start_us\"");
    if (k) k = strchr(k, ':');
    if (k) us = _strtoi64(k + 1, 0, 10);
    free(text);
    return us;
}

static void scan_dir(const Path &parent, const WIN32_FIND_DATAW &fd, bool video, const wchar_t *current_run, bool cam)
{
    if (wcslen(fd.cFileName) >= COUNT(g_prune.dirs[0].name)) return; // not a folder Rekodr made
    if (!buf_grow(g_prune.dirs, g_prune.dir_cap, g_prune.dir_count + 1)) return;
    i32 di = g_prune.dir_count++;
    PruneDir *d = &g_prune.dirs[di];
    *d = {};
    wcscpy_s(d->name, fd.cFileName);
    d->video = video;
    d->cam = cam;
    d->current = video && current_run[0] && !wcscmp(fd.cFileName, current_run);
    d->idle_us = filetime_to_us(fd.ftLastWriteTime);

    Path dir = path_join(parent, fd.cFileName);
    d->ours = run_dir_is_ours(dir, video);
    if (!d->ours) return;
    i64 origin = dir_origin(dir, video);
    bool unread = video && !origin && dir_file_unread(dir, L"anchor.txt");
    g_prune.list_count = list_read(dir, g_prune.list, g_prune.list_cap, &unread);
    if (unread && video && !cam) g_prune.unread = true;
    Path list = path_join(dir, L"list.csv");
    WIN32_FILE_ATTRIBUTE_DATA la;
    if (GetFileAttributesExW(list.s, GetFileExInfoStandard, &la)) d->idle_us = filetime_to_us(la.ftLastWriteTime);

    Path pattern = path_join(dir, video ? L"*.mkv" : L"*.mka");
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW(pattern.s, &f);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        i32 num = media_num_w(f.cFileName, video);
        if (num < 0) continue;
        d->media++;
        if (!buf_grow(g_prune.files, g_prune.file_cap, g_prune.file_count + 1)) continue;
        PruneFile *pf = &g_prune.files[g_prune.file_count++];
        *pf = {};
        pf->dir = di;
        pf->num = num;
        pf->preview = f.cFileName[0] == L'p';
        pf->size = ((i64)f.nFileSizeHigh << 32) | f.nFileSizeLow;
        const ListLine *e = origin ? list_find(num) : 0;
        if (e) {
            pf->listed = true;
            pf->start_us = origin + llround(e->start * 1e6);
            pf->end_us = origin + llround(e->end * 1e6);
        } else {
            pf->start_us = pf->end_us = filetime_to_us(f.ftLastWriteTime);
        }
    } while (FindNextFileW(h, &f));
    FindClose(h);
}

static void scan_tree(const Path &root, bool video, const wchar_t *current_run, bool cam = false)
{
    Path pattern = path_join(root, L"*");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern.s, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            continue;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        scan_dir(root, fd, video, current_run, cam);
    } while (!rec_stopping() && FindNextFileW(h, &fd));
    FindClose(h);
}

static Path prune_dir_path(const RecSettings &s, const PruneDir &d)
{
    Path parent = path_join(s.buffer_dir, d.cam ? L"cam" : d.video ? L"video" : L"audio");
    return path_join(parent, d.name);
}

// Drops a log's lines older than the buffer (activity.tsv, focus.tsv), keeping the one that says what was on at
// its start.
static void prune_activity(const RecSettings &s, i64 oldest_us, const wchar_t *name)
{
    Path path = path_join(s.buffer_dir, name);
    AcquireSRWLockExclusive(&g_activity_lock);
    i64 size = 0;
    char *text = read_file(path.s, &size);
    if (!text) { ReleaseSRWLockExclusive(&g_activity_lock); return; }
    // The start of the last line at or before oldest_us
    char *keep = 0;
    i32 index = 0, keep_index = 0;
    for (char *line = text; *line; index++) {
        char *next = strchr(line, '\n');
        next = next ? next + 1 : line + strlen(line);
        char *tab = strchr(line, '\t');
        if (tab && tab < next) {
            i64 t = _strtoi64(line, 0, 10);
            if (t <= oldest_us) { keep = line; keep_index = index; }
        }
        line = next;
    }
    if (keep && keep_index > 0) {
        // Through a temp file, so a crash mid-write never leaves half a log.
        Path tmp = path;
        wcscat_s(tmp.s, L".tmp");
        HANDLE f = CreateFileW(tmp.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
        if (f == INVALID_HANDLE_VALUE) {
            log_line("prune: couldn't rewrite %ls (%d)", name, (int)GetLastError());
        } else {
            DWORD written = 0;
            DWORD n = (DWORD)(text + size - keep);
            BOOL ok = WriteFile(f, keep, n, &written, 0) && written == n;
            CloseHandle(f);
            if (!ok || !replace_file(tmp.s, path.s)) {
                log_line("prune: couldn't rewrite %ls (%d)", name, (int)GetLastError());
                DeleteFileW(tmp.s);
            }
        }
    }
    free(text);
    ReleaseSRWLockExclusive(&g_activity_lock);
}

// Whether a gaps.tsv line ends before `oldest_us`. A line whose end can't be read is kept.
static bool prune_gap_old(const char *line, const char *next, i64 oldest_us)
{
    const char *tab = (const char *)memchr(line, '\t', next - line);
    if (!tab) return false;
    char *end;
    i64 to = _strtoi64(tab + 1, &end, 10);
    return end > tab + 1 && end <= next && (*end == '\t' || *end == '\n' || *end == '\r') && to < oldest_us;
}

// Drops the lines of <buffer>\gaps.tsv ("from_us<TAB>to_us<TAB>why") for gaps that end before the buffer's oldest
// footage, so it holds only gaps the buffer still has; past PRUNE_GAPS_MAX bytes, the oldest of the rest go too.
// Rewritten only when a line goes. Holds g_gaps_lock, so a gap the supervisor adds meanwhile isn't lost.
static const i32 PRUNE_GAPS_MAX = 256 * 1024;
static void prune_gaps(const Path &buffer_dir, i64 oldest_us)
{
    Path path = path_join(buffer_dir, L"gaps.tsv");
    AcquireSRWLockExclusive(&g_gaps_lock);
    char *text = read_file(path.s, 0);
    if (!text) {
        ReleaseSRWLockExclusive(&g_gaps_lock);
        return;
    }
    // The bytes the lines kept by age take (each with its newline), and so how many of the oldest must go
    i64 total = 0;
    for (char *line = text; *line;) {
        char *nl = strchr(line, '\n'), *next = nl ? nl + 1 : line + strlen(line);
        if (!prune_gap_old(line, next, oldest_us)) total += (next - line) + !nl;
        line = next;
    }
    i64 over = total > PRUNE_GAPS_MAX ? total - PRUNE_GAPS_MAX : 0;
    static char kept[PRUNE_GAPS_MAX];
    i32 n = 0, gone = 0;
    for (char *line = text; *line;) {
        char *nl = strchr(line, '\n'), *next = nl ? nl + 1 : line + strlen(line);
        i64 len = (next - line) + !nl;
        if (prune_gap_old(line, next, oldest_us)) {
            gone++;
        } else if (over > 0) {
            over -= len;
            gone++;
        } else {
            memcpy(kept + n, line, next - line);
            n += (i32)(next - line);
            if (!nl) kept[n++] = '\n';
        }
        line = next;
    }
    free(text);
    bool done = false;
    if (gone) {
        FILE *f = file_new(path);
        if (f) {
            fwrite(kept, 1, n, f);
            done = file_new_done(f, path);
        }
    }
    ReleaseSRWLockExclusive(&g_gaps_lock);
    if (done) log_line("prune: %d old gaps dropped from gaps.tsv", gone);
}

static void prune_pass()
{
    static RecSettings s;
    wchar_t current_run[64];
    AcquireSRWLockShared(&g_rec.lock);
    s = g_rec.settings;
    wcscpy_s(current_run, g_rec.run);
    ReleaseSRWLockShared(&g_rec.lock);
    if (!s.buffer_dir.s[0]) return;

    g_prune.dir_count = 0;
    g_prune.file_count = 0;
    g_prune.unread = false;
    scan_tree(path_join(s.buffer_dir, L"video"), true, current_run);
    scan_tree(path_join(s.buffer_dir, L"audio"), false, current_run);
    wchar_t cam_run[64];
    webcam_run(cam_run, COUNT(cam_run));
    scan_tree(path_join(s.buffer_dir, L"cam"), true, cam_run, true);
    if (rec_stopping()) return; // a quit doesn't wait for a pass: the next start does the rest
    qsort(g_prune.files, g_prune.file_count, sizeof(PruneFile), file_cmp);

    i64 now = now_us();
    // One limit: by length, or by size (then footage of any age stays while it fits).
    f64 hours = s.buffer_hours > 0 ? s.buffer_hours : 24;
    i64 cutoff = s.buffer_by_size ? INT64_MIN : now - (i64)(hours * 3600e6);
    i64 over = 0;
    if (s.buffer_by_size) {
        i64 total = 0;
        for (i32 i = 0; i < g_prune.file_count; i++) total += g_prune.files[i].size;
        i64 limit = (i64)((f64)(s.buffer_gb > 0 ? s.buffer_gb : 100) * 1e9);
        over = total > limit ? total - limit : 0;
    }
    i64 keep_after = now - 60 * 1000000LL;
    i64 settled = now - 300 * 1000000LL; // unlisted files untouched this long aren't being written
    ULARGE_INTEGER free_bytes = {};
    bool have_free = GetDiskFreeSpaceExW(s.buffer_dir.s, &free_bytes, 0, 0) != 0;
    i64 floor = (i64)((f64)s.min_free_gb * 1e9);
    i64 need = have_free && floor > (i64)free_bytes.QuadPart ? floor - (i64)free_bytes.QuadPart : 0;

    i64 freed = 0, freed_for_space = 0;
    for (i32 i = 0; i < g_prune.file_count && !rec_stopping(); i++) {
        PruneFile *f = &g_prune.files[i];
        if (f->end_us > keep_after) break;
        PruneDir *d = &g_prune.dirs[f->dir];
        bool old = f->end_us < cutoff || freed < over;
        bool short_on_space = freed < need;
        if (!old && !short_on_space) break; // sorted by end: nothing later is due either
        if (!f->listed && (d->current || f->end_us > settled)) continue; // may be the segment being written
        Path dir = prune_dir_path(s, *d);
        wchar_t name[32];
        swprintf(name, COUNT(name), !d->video ? L"a_%05d.mka" : f->preview ? L"p_%05d.mkv" : L"v_%05d.mkv", f->num);
        Path p = path_join(dir, name);
        if (DeleteFileW(p.s)) {
            freed += f->size;
            if (!old) freed_for_space += f->size;
            d->deleted++;
            f->size = -1; // gone
            // A stream's waveform chunk goes with the last segment it covers: they go oldest first
            if (!d->video && f->num % WAVE_CHUNK_SEGS == WAVE_CHUNK_SEGS - 1)
                DeleteFileW(wave_chunk_path(dir, f->num / WAVE_CHUNK_SEGS).s);
        }
    }
    if (freed_for_space && !g_prune.freeing) {
        log_line("prune: under %.0f GB free, deleting the oldest footage early (%.1f GB so far)", s.min_free_gb,
                 freed_for_space / 1e9);
    }
    g_prune.freeing = freed_for_space > 0;
    if (rec_stopping()) return;

    // Run folders with no media left whose list hasn't changed for 5 minutes are finished, and go with what's left
    // in them. A folder that isn't a run folder goes only when it's empty: nothing in it is deleted.
    for (i32 i = 0; i < g_prune.dir_count; i++) {
        PruneDir *d = &g_prune.dirs[i];
        if (d->current || d->media - d->deleted > 0 || d->idle_us > settled) continue;
        Path dir = prune_dir_path(s, *d);
        Path pattern = path_join(dir, L"*");
        WIN32_FIND_DATAW fd = {};
        HANDLE h = d->ours ? FindFirstFileW(pattern.s, &fd) : INVALID_HANDLE_VALUE;
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                Path p = path_join(dir, fd.cFileName);
                DeleteFileW(p.s);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        RemoveDirectoryW(dir.s); // fails harmlessly if something's still in it
    }

    // What's left, for the UI and the activity log. Both drop what is older than the oldest footage, as do the layers
    // and the sessions: with a run whose list can't be read that isn't known, and the next pass tells it.
    if (g_prune.unread) return;
    i64 oldest = 0, bytes = 0;
    for (i32 i = 0; i < g_prune.file_count; i++) {
        const PruneFile &f = g_prune.files[i];
        if (f.size < 0) continue;
        bytes += f.size;
        if (f.listed && !f.preview && g_prune.dirs[f.dir].video && !g_prune.dirs[f.dir].cam &&
            (!oldest || f.start_us < oldest))
            oldest = f.start_us;
    }
    if (g_prune.passes++ % 120 == 0) { // at start, then hourly
        prune_activity(s, oldest ? oldest : cutoff, L"activity.tsv");
        prune_activity(s, oldest ? oldest : cutoff, L"focus.tsv");
        prune_gaps(s.buffer_dir, oldest ? oldest : cutoff);
    }

    if (have_free) GetDiskFreeSpaceExW(s.buffer_dir.s, &free_bytes, 0, 0);
    char text[64];
    snprintf(text, sizeof text, "%lld %lld %08x", bytes, have_free ? (i64)free_bytes.QuadPart : -1LL,
             home_hash(s.buffer_dir.s));
    rec_post(REC_BUFFER, oldest, text);
}

static DWORD WINAPI prune_thread(void *)
{
    do {
        prune_pass();
    } while (!rec_sleep(30000, false));
    return 0;
}
