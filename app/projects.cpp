// The Projects folder: where the editor's exports for other editors go (FCP7 XML, FCPXML, OTIO), a subfolder per
// clip or session named after it. An export points at the footage by its full path and the footage is never copied,
// so whenever Rekodr moves a clip's file (a rename, its original going to Source for a render and back) it rewrites
// that path in every export here.

// The Projects folder: the one set in Options, else <save folder>\Projects
static Path projects_root()
{
    const Config &c = g_app.config;
    return c.projects_dir.s[0] ? c.projects_dir : path_join(c.save_dir, L"Projects");
}

// How an export file names its footage, by its extension; false if it isn't one
static bool project_kind(const wchar_t *name, MediaUrl *kind)
{
    const wchar_t *dot = wcsrchr(name, L'.');
    if (!dot) return false;
    if (!_wcsicmp(dot, L".xml")) *kind = MU_FCP7;
    else if (!_wcsicmp(dot, L".fcpxml")) *kind = MU_FCPXML;
    else if (!_wcsicmp(dot, L".otio")) *kind = MU_OTIO;
    else return false;
    return true;
}

// The next place in `text` from `p` on where `url` (case ignored) is a whole file's address: what follows it ends the
// attribute, the element or the string it's in, so C:/a.mp4 never matches inside C:/a.mp4.bak. 0 if none.
static const char *project_url_find(const char *p, const char *url)
{
    size_t n = strlen(url);
    for (; *p; p++)
        if (!_strnicmp(p, url, n) && p[n] && strchr("\"'<", p[n])) return p;
    return 0;
}

// Every address of `from` in `text`, written as an export of `kind` writes it, swapped for `to`'s. Returns the new
// text from malloc (free it), or 0 when nothing in it changed.
static char *project_text_moved(const char *text, const char *from, const char *to, MediaUrl kind)
{
    char a[MAX_PATH * 9], b[MAX_PATH * 9];
    media_url(from, kind, a, sizeof a);
    media_url(to, kind, b, sizeof b);
    i32 hits = 0;
    for (const char *p = text; (p = project_url_find(p, a)); p += strlen(a)) hits++;
    if (!hits) return 0;
    size_t an = strlen(a), bn = strlen(b);
    char *out = (char *)malloc(strlen(text) + hits * (bn > an ? bn - an : 0) + 1), *o = out;
    const char *p = text;
    for (const char *hit; (hit = project_url_find(p, a)); p = hit + an) {
        memcpy(o, p, hit - p);
        o += hit - p;
        memcpy(o, b, bn);
        o += bn;
    }
    strcpy(o, p);
    return out;
}

// How Rekodr's exports begin (editor.cpp writes them): its own are told from another program's files by it
static const char PROJECT_XML_HEAD[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE xmeml>\n"
                                       "<xmeml version=\"5\">\n<sequence id=\"sequence-1\">\n<name>";
static const char PROJECT_OTIO_HEAD[] = "{\"OTIO_SCHEMA\": \"Timeline.1\", \"name\": ";

// Whether `dir`, a subfolder of Projects called `name`, holds an export Rekodr wrote: a file named after the folder
// (project_export_path) that begins as Rekodr's do
static bool project_dir_ours(const Path &dir, const wchar_t *name)
{
    const struct { const wchar_t *ext; const char *head; } kinds[] = {{L".xml", PROJECT_XML_HEAD},
                                                                      {L".otio", PROJECT_OTIO_HEAD}};
    for (const auto &k : kinds) {
        wchar_t file[MAX_PATH];
        if (_snwprintf_s(file, _TRUNCATE, L"%s%s", name, k.ext) < 0) continue;
        FILE *f = _wfopen(path_join(dir, file).s, L"rb");
        if (!f) continue;
        char head[256];
        size_t want = strlen(k.head), n = fread(head, 1, want, f);
        fclose(f);
        if (n == want && !memcmp(head, k.head, want)) return true;
    }
    return false;
}

// Whether the export `file` points at the footage `media` (UTF-8)
static bool project_file_uses(const Path &file, const char *media)
{
    MediaUrl kind;
    char *text = project_kind(file.s, &kind) ? read_file(file.s, 0) : 0;
    if (!text) return false;
    char url[MAX_PATH * 9];
    media_url(media, kind, url, sizeof url);
    bool uses = project_url_find(text, url) != 0;
    free(text);
    return uses;
}

// Calls fn(path) for each export in the Projects subfolder `dir`
template <typename F> static void project_files(const Path &dir, F fn)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(dir, L"*").s, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do
        if (MediaUrl kind; !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && project_kind(fd.cFileName, &kind))
            fn(path_join(dir, fd.cFileName));
    while (FindNextFileW(h, &fd));
    FindClose(h);
}

// Calls fn(path, name) for each subfolder of the Projects folder `root`
template <typename F> static void project_dirs(const Path &root, F fn)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(root, L"*").s, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && wcscmp(fd.cFileName, L".") &&
            wcscmp(fd.cFileName, L".."))
            fn(path_join(root, fd.cFileName), fd.cFileName);
    while (FindNextFileW(h, &fd));
    FindClose(h);
}

// A file name's stem: the name after the last \ without its extension
static void path_stem(const wchar_t *path, wchar_t *out, size_t cap)
{
    const wchar_t *base = wcsrchr(path, L'\\');
    wcsncpy_s(out, cap, base ? base + 1 : path, _TRUNCATE);
    if (wchar_t *dot = wcsrchr(out, L'.')) *dot = 0;
}

// Where an export of `media` with extension `ext` goes: Projects\<name>\<name><ext>, named after the video, with the
// folder made. The same video's export goes to the same folder, written over; another video with the same name
// (another app's clip, a session and a clip) gets "<name> (2)". False if it can't be made.
static bool project_export_path(const LibItem &item, const Path &media, const wchar_t *ext, Path *out)
{
    Path root = projects_root();
    char media8[MAX_PATH * 3];
    wide_to_utf8(media.s, media8, sizeof media8);
    wchar_t stem[MAX_PATH], name[MAX_PATH];
    path_stem(media.s, stem, COUNT(stem));
    for (i32 i = 1; i < 100; i++) {
        if (i == 1) wcscpy_s(name, stem);
        else swprintf(name, COUNT(name), L"%s (%d)", stem, i);
        Path dir = path_join(root, name);
        bool ours = true, any = false;
        project_files(dir, [&](const Path &f) {
            any = true;
            ours = ours && project_file_uses(f, media8);
        });
        if (any && !ours) continue;
        if (SHCreateDirectoryExW(0, dir.s, 0) != ERROR_SUCCESS && !path_exists(dir.s)) return false;
        wchar_t file[MAX_PATH];
        swprintf(file, COUNT(file), L"%s%s", name, ext);
        *out = path_join(dir, file);
        return true;
    }
    return false;
}

// The footage at `from` is now at `to`: every export in Projects that points at it points at `to`. A rename takes
// the subfolder and its files named after the old name along. Returns how many exports were rewritten.
static i32 projects_media_moved(const Path &from, const Path &to)
{
    char from8[MAX_PATH * 3], to8[MAX_PATH * 3];
    wide_to_utf8(from.s, from8, sizeof from8);
    wide_to_utf8(to.s, to8, sizeof to8);
    wchar_t old_stem[MAX_PATH], new_stem[MAX_PATH];
    path_stem(from.s, old_stem, COUNT(old_stem));
    path_stem(to.s, new_stem, COUNT(new_stem));
    Path root = projects_root();
    i32 rewritten = 0;
    project_dirs(root, [&](const Path &dir, const wchar_t *dir_name) {
        bool touched = false;
        project_files(dir, [&](const Path &f) {
            MediaUrl kind;
            project_kind(f.s, &kind);
            char *text = read_file(f.s, 0);
            char *moved = text ? project_text_moved(text, from8, to8, kind) : 0;
            if (moved) {
                Path part = f;
                wcscat_s(part.s, L".part");
                if (write_whole_file(part.s, moved) && MoveFileExW(part.s, f.s, MOVEFILE_REPLACE_EXISTING)) {
                    rewritten++;
                    touched = true;
                } else {
                    DWORD err = GetLastError();
                    DeleteFileW(part.s);
                    log_line("projects: couldn't rewrite %s (%lu)", log_tag(f.s).s, err);
                }
            }
            free(moved);
            free(text);
        });
        // The folder is named after the video, maybe with " (n)": the new name takes the old one's place
        size_t on = wcslen(old_stem);
        if (!touched || !_wcsicmp(old_stem, new_stem) || _wcsnicmp(dir_name, old_stem, on) ||
            (dir_name[on] && wcsncmp(dir_name + on, L" (", 2)))
            return;
        wchar_t new_dir[MAX_PATH];
        swprintf(new_dir, COUNT(new_dir), L"%s%s", new_stem, dir_name + on);
        Path to_dir = path_join(root, new_dir);
        if (path_exists(to_dir.s)) return;
        project_files(dir, [&](const Path &f) {
            const wchar_t *base = wcsrchr(f.s, L'\\') + 1;
            if (_wcsnicmp(base, dir_name, wcslen(dir_name)) || base[wcslen(dir_name)] != L'.') return;
            wchar_t name[MAX_PATH];
            swprintf(name, COUNT(name), L"%s%s", new_dir, base + wcslen(dir_name));
            MoveFileExW(f.s, path_join(dir, name).s, 0);
        });
        if (MoveFileExW(dir.s, to_dir.s, 0)) return;
        DWORD err = GetLastError();
        log_line("projects: couldn't rename %s's folder (%lu)", log_tag(dir_name).s, err);
    });
    if (rewritten) log_line("projects: %d exports point at %s now", rewritten, log_tag(to.s).s);
    return rewritten;
}

// Moves the Projects folder's subfolders that hold Rekodr's exports from `from` to `to` (Options). The exports keep
// their footage paths. Every other folder and file in `from` is the player's own and stays: any folder can be picked
// as the Projects folder. Returns how many couldn't be moved; those stay where they were.
static i32 projects_move(const Path &from, const Path &to)
{
    if (!_wcsicmp(from.s, to.s)) return 0;
    i32 left = 0;
    SHCreateDirectoryExW(0, to.s, 0);
    project_dirs(from, [&](const Path &dir, const wchar_t *name) {
        if (!project_dir_ours(dir, name)) return;
        Path dst = path_join(to, name);
        if (path_exists(dst.s)) {
            left++;
            return;
        }
        if (MoveFileExW(dir.s, dst.s, 0)) return;
        // Another drive: the files are copied over, then deleted here
        CreateDirectoryW(dst.s, 0);
        bool ok = true;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(path_join(dir, L"*").s, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                    ok = CopyFileW(path_join(dir, fd.cFileName).s, path_join(dst, fd.cFileName).s, TRUE) && ok;
            while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        if (!ok) {
            left++;
            return;
        }
        h = FindFirstFileW(path_join(dir, L"*").s, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(path_join(dir, fd.cFileName).s);
            while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        RemoveDirectoryW(dir.s);
    });
    RemoveDirectoryW(from.s);
    log_line("projects: moved to %ls, %d left behind", to.s, left);
    return left;
}
