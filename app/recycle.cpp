// Taking files back out of the Windows Recycle Bin: Ctrl+Z in the Library after a delete, and a clip's file
// (clipfile.cpp) whose footage was restored by hand.
//
// Each drive's bin is <drive>:\$Recycle.Bin\<the user's SID>. A deleted file is there as $R<id><ext>, beside
// $I<id><ext>, which says where it was and when it went: version (8 bytes; 1 or 2), its size (8), the time it went (a
// FILETIME, 8), then its full path: in version 2 a length in characters (4) and the path, in version 1 the path in
// 520 bytes. Putting it back is moving $R to that path and deleting $I, as Explorer's Restore does.

struct RecycleItem {
    Path r_file, i_file;
    Path original;
    i64  deleted_us; // when it went (wall clock)
};

// The user's bin on the drive of `path`, "" when there's none
static Path recycle_bin_dir(const wchar_t *path)
{
    static wchar_t sid[96];
    if (!sid[0]) {
        HANDLE token;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
            BYTE buf[256];
            DWORD got = 0;
            LPWSTR text = 0;
            if (GetTokenInformation(token, TokenUser, buf, sizeof buf, &got) &&
                ConvertSidToStringSidW(((TOKEN_USER *)buf)->User.Sid, &text)) {
                wcsncpy_s(sid, text, _TRUNCATE);
                LocalFree(text);
            }
            CloseHandle(token);
        }
    }
    Path p = {};
    if (!sid[0] || !path[0] || path[1] != L':') return p;
    swprintf(p.s, MAX_PATH, L"%c:\\$Recycle.Bin\\%s", path[0], sid);
    return p;
}

// One $I file read: true with *it filled when it's one of a file still in the bin
static bool recycle_read_info(const Path &bin, const wchar_t *i_name, RecycleItem *it)
{
    *it = {};
    it->i_file = path_join(bin, i_name);
    HANDLE h = CreateFileW(it->i_file.s, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, 0, OPEN_EXISTING, 0, 0);
    if (h == INVALID_HANDLE_VALUE) return false;
    BYTE buf[28 + 2 * 1024];
    DWORD got = 0;
    bool ok = ReadFile(h, buf, sizeof buf, &got, 0) && got >= 28;
    CloseHandle(h);
    if (!ok) return false;
    i64 version, when;
    memcpy(&version, buf, 8);
    memcpy(&when, buf + 16, 8);
    const wchar_t *name = 0;
    size_t chars = 0;
    if (version == 2) {
        u32 n;
        memcpy(&n, buf + 24, 4);
        if (n < 2 || 28 + 2 * (size_t)n > got) return false;
        name = (const wchar_t *)(buf + 28);
        chars = n;
    } else if (version == 1 && got >= 24 + 520) {
        name = (const wchar_t *)(buf + 24);
        chars = 260;
    } else return false;
    size_t len = wcsnlen(name, chars);
    if (!len || len >= MAX_PATH) return false;
    wmemcpy(it->original.s, name, len);
    it->original.s[len] = 0;
    FILETIME ft = {(DWORD)when, (DWORD)((u64)when >> 32)};
    it->deleted_us = filetime_to_us(ft);
    wchar_t r_name[MAX_PATH];
    wcscpy_s(r_name, i_name);
    r_name[1] = L'R'; // $I... -> $R...
    it->r_file = path_join(bin, r_name);
    return path_exists(it->r_file.s);
}

// The bin's newest file that was at `original` and went at `since_us` or later: true and *out
static bool recycle_find(const Path &bin, const wchar_t *original, i64 since_us, RecycleItem *out)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(bin, L"$I*").s, &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    do {
        // A $I file is written as its file goes: one older than `since_us` (less 5 s, for the clocks) isn't opened
        if (since_us && filetime_to_us(fd.ftLastWriteTime) < since_us - 5000000) continue;
        RecycleItem it;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY || !recycle_read_info(bin, fd.cFileName, &it)) continue;
        if (_wcsicmp(it.original.s, original) || it.deleted_us < since_us) continue;
        if (!found || it.deleted_us > out->deleted_us) *out = it;
        found = true;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

// Whether the file that was at `original` is in its drive's Recycle Bin, gone at `since_us` (less 5 s) or later: a
// drive without one deletes for good
static bool recycle_went(const wchar_t *original, i64 since_us)
{
    Path bin = recycle_bin_dir(original);
    RecycleItem it;
    return bin.s[0] && recycle_find(bin, original, since_us - 5000000, &it);
}

// Puts the bin's newest file from `original` (gone at `since_us` or later) back there, unless something is there
// now, or (`match` not 0) it is a clip's file for other footage (clipfile.cpp). True when it's back.
static bool recycle_restore_from(const Path &bin, const wchar_t *original, i64 since_us, u64 match = 0)
{
    RecycleItem it;
    if (!bin.s[0] || path_exists(original) || !recycle_find(bin, original, since_us, &it)) return false;
    if (match) {
        static ClipNotes c;
        clipfile_read(it.r_file, &c);
        if (c.match != match) return false;
    }
    Path dir = it.original;
    if (wchar_t *slash = wcsrchr(dir.s, L'\\')) *slash = 0;
    SHCreateDirectoryExW(0, dir.s, 0);
    if (!MoveFileExW(it.r_file.s, original, 0)) {
        log_line("recycle: couldn't put a file back (%lu)", GetLastError());
        return false;
    }
    DeleteFileW(it.i_file.s);
    SHChangeNotify(SHCNE_CREATE, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, original, 0);
    return true;
}

// A clip's file (or one beside it) put back from the Recycle Bin, where its footage was restored by hand
// (clipfile.cpp): a clip's file only when it is one of the footage with the key `match`. The bin is looked through
// once for all of a scan's files (its names kept 10 s), as a first scan asks for each clip.
static bool recycle_restore(const wchar_t *original, u64 match)
{
    static struct { Path bin; Path *originals; i32 count, cap; u64 read; } seen;
    Path bin = recycle_bin_dir(original);
    if (!bin.s[0]) return false;
    u64 now = GetTickCount64();
    if (_wcsicmp(seen.bin.s, bin.s) || now - seen.read > 10000) {
        seen.bin = bin;
        seen.read = now;
        seen.count = 0;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(path_join(bin, L"$I*").s, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                RecycleItem it;
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY || !recycle_read_info(bin, fd.cFileName, &it)) continue;
                if (seen.count == seen.cap) {
                    seen.cap = seen.cap ? 2 * seen.cap : 64;
                    seen.originals = (Path *)realloc(seen.originals, seen.cap * sizeof(Path));
                }
                seen.originals[seen.count++] = it.original;
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    bool listed = false;
    for (i32 i = 0; i < seen.count && !listed; i++) listed = !_wcsicmp(seen.originals[i].s, original);
    if (!listed || !recycle_restore_from(bin, original, 0, match)) return false;
    seen.read = 0;
    if (match) log_line("recycle: a clip's file came back from the Recycle Bin with its footage");
    return true;
}

// The Library's deletes this run, newest last, for Ctrl+Z (library.cpp): each the files it sent to the bin. Kept
// for the run only.
enum { RECYCLE_UNDO_MAX = 10 };
struct RecycleUndo {
    Path *files; // malloc'd
    i32   count;
    i32   cards; // the clips and sessions it took
    i64   when_us;
};
static RecycleUndo g_recycle_undo[RECYCLE_UNDO_MAX];
static i32         g_recycle_undo_count;

// A delete that went: `files` (n, empty ones left out) are in the bin now
static void recycle_undo_push(const Path *files, i32 n, i32 cards, i64 when_us)
{
    if (g_recycle_undo_count == RECYCLE_UNDO_MAX) {
        free(g_recycle_undo[0].files);
        memmove(g_recycle_undo, g_recycle_undo + 1, sizeof g_recycle_undo - sizeof g_recycle_undo[0]);
        g_recycle_undo_count--;
    }
    RecycleUndo &u = g_recycle_undo[g_recycle_undo_count++];
    u = {(Path *)malloc((n ? n : 1) * sizeof(Path)), 0, cards, when_us};
    for (i32 i = 0; i < n; i++)
        if (files[i].s[0]) u.files[u.count++] = files[i];
}

// The newest delete's files put back. The cards it took, 0 when nothing could come back (the bin was emptied), -1
// when there's no delete to undo.
static i32 recycle_undo()
{
    if (!g_recycle_undo_count) return -1;
    RecycleUndo u = g_recycle_undo[--g_recycle_undo_count];
    i32 back = 0;
    for (i32 i = 0; i < u.count; i++)
        back += recycle_restore_from(recycle_bin_dir(u.files[i].s), u.files[i].s, u.when_us - 5000000);
    log_line("recycle: Ctrl+Z put %d of %d files back", back, u.count);
    free(u.files);
    return back ? u.cards : 0;
}
