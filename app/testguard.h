// testguard.h: tests.exe only, included before the program. Every call in the program or the tests that deletes,
// moves, renames or writes a file goes through a check first: a path in a real Rekodr's folders is refused, printed
// with the calls that led to it, and counted as a failed check. The real folders are found once at the start
// (tg_init), before tests.exe makes its own home:
//   - %APPDATA%\Rekodr, %LOCALAPPDATA%\Rekodr, %LOCALAPPDATA%\Programs\Rekodr, %TEMP%\Rekodr, <Videos>\Rekodr
//   - the buffer_dir, save_dir and cache_dir in the real settings.txt, and every folder in the real buffers.txt
//   - <drive>:\Rekodr on every fixed or removable drive
// Reading is never refused. FFmpeg's own writes and child processes are outside it.

#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define UNICODE
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dbghelp.h>
#include <stdio.h>
#include <wchar.h>

enum { TG_ROOTS = 64 };
static wchar_t g_tg_roots[TG_ROOTS][MAX_PATH];
static int g_tg_root_count;
static volatile LONG g_tg_blocked; // refused calls: each is a failed check
static bool g_tg_quiet;            // the guard's own test: refused without a word

static void tg_add_root(const wchar_t *dir)
{
    if (!dir || !dir[0] || g_tg_root_count >= TG_ROOTS) return;
    wchar_t full[MAX_PATH];
    DWORD n = GetFullPathNameW(dir, MAX_PATH, full, 0);
    if (!n || n >= MAX_PATH) return;
    while (n > 3 && (full[n - 1] == L'\\' || full[n - 1] == L'/')) full[--n] = 0;
    if (n <= 3) return; // a drive's root is never a Rekodr folder
    for (int i = 0; i < g_tg_root_count; i++)
        if (!_wcsicmp(g_tg_roots[i], full)) return;
    wcscpy_s(g_tg_roots[g_tg_root_count++], MAX_PATH, full);
}

static void tg_add_known(REFKNOWNFOLDERID id, const wchar_t *sub)
{
    wchar_t *base = 0;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, 0, &base)) && base) {
        wchar_t p[MAX_PATH];
        swprintf(p, MAX_PATH, L"%s\\%s", base, sub);
        tg_add_root(p);
    }
    CoTaskMemFree(base);
}

// The folders named in a real file: `key = <path>` lines of settings.txt when key is given, else every line
static void tg_add_from_file(const wchar_t *file, const char *const *keys, int key_count)
{
    FILE *f = _wfopen(file, L"rb");
    if (!f) return;
    char line[2048];
    while (fgets(line, sizeof line, f)) {
        char *end = line + strlen(line);
        while (end > line && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ')) *--end = 0;
        const char *value = line;
        if (key_count) {
            value = 0;
            for (int k = 0; k < key_count && !value; k++) {
                size_t kl = strlen(keys[k]);
                if (!strncmp(line, keys[k], kl) && !strncmp(line + kl, " = ", 3)) value = line + kl + 3;
            }
        }
        if (!value || !value[0]) continue;
        wchar_t w[MAX_PATH];
        if (MultiByteToWideChar(CP_UTF8, 0, value, -1, w, MAX_PATH)) tg_add_root(w);
    }
    fclose(f);
}

static void tg_init()
{
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(GetCurrentProcess(), 0, TRUE);
    tg_add_known(FOLDERID_RoamingAppData, L"Rekodr");
    tg_add_known(FOLDERID_LocalAppData, L"Rekodr");
    tg_add_known(FOLDERID_LocalAppData, L"Programs\\Rekodr");
    tg_add_known(FOLDERID_Videos, L"Rekodr");
    wchar_t temp[MAX_PATH], p[MAX_PATH];
    GetTempPathW(MAX_PATH, temp); // ends in a backslash
    swprintf(p, MAX_PATH, L"%sRekodr", temp);
    tg_add_root(p);
    wchar_t *roaming = 0, *local = 0;
    SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, 0, &roaming);
    SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, 0, &local);
    const char *keys[] = {"buffer_dir", "save_dir", "cache_dir"};
    swprintf(p, MAX_PATH, L"%s\\Rekodr\\settings.txt", roaming ? roaming : L"");
    if (roaming) tg_add_from_file(p, keys, 3);
    swprintf(p, MAX_PATH, L"%s\\Rekodr\\buffers.txt", local ? local : L"");
    if (local) tg_add_from_file(p, 0, 0);
    CoTaskMemFree(roaming);
    CoTaskMemFree(local);
    DWORD drives = GetLogicalDrives();
    for (int d = 2; d < 26; d++) {
        if (!(drives & (1u << d))) continue;
        wchar_t root[4] = {(wchar_t)(L'A' + d), L':', L'\\', 0};
        UINT type = GetDriveTypeW(root);
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) continue;
        swprintf(p, MAX_PATH, L"%c:\\Rekodr", L'A' + d);
        tg_add_root(p);
    }
}

// Whether `path` is one of the real folders or inside one
static bool tg_real(const wchar_t *path)
{
    if (!path || !path[0]) return false;
    const wchar_t *in = path;
    if (!wcsncmp(in, L"\\\\?\\", 4)) in += 4;
    wchar_t full[MAX_PATH * 2];
    DWORD n = GetFullPathNameW(in, MAX_PATH * 2, full, 0);
    if (!n || n >= MAX_PATH * 2) return false;
    for (int i = 0; i < g_tg_root_count; i++) {
        size_t rl = wcslen(g_tg_roots[i]);
        if (!_wcsnicmp(full, g_tg_roots[i], rl) && (full[rl] == 0 || full[rl] == L'\\' || full[rl] == L'/')) return true;
    }
    return false;
}

// Refuses `what` on `path` when it is real: printed with the calls that led to it
static bool tg_refuse(const char *what, const wchar_t *path)
{
    if (!tg_real(path)) return false;
    InterlockedIncrement(&g_tg_blocked);
    SetLastError(ERROR_ACCESS_DENIED);
    if (g_tg_quiet) return true;
    printf("BLOCKED %s on a real Rekodr folder: %ls\n", what, path);
    void *frames[24];
    USHORT n = CaptureStackBackTrace(1, 24, frames, 0);
    HANDLE proc = GetCurrentProcess();
    for (USHORT i = 0; i < n; i++) {
        char buf[sizeof(SYMBOL_INFO) + 256] = {};
        SYMBOL_INFO *sym = (SYMBOL_INFO *)buf;
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 off = 0;
        IMAGEHLP_LINE64 line = {sizeof line};
        DWORD loff = 0;
        if (!SymFromAddr(proc, (DWORD64)frames[i], &off, sym)) continue;
        if (SymGetLineFromAddr64(proc, (DWORD64)frames[i], &loff, &line))
            printf("    %s (%s:%lu)\n", sym->Name, line.FileName, line.LineNumber);
        else printf("    %s\n", sym->Name);
        if (!strcmp(sym->Name, "main")) break;
    }
    fflush(stdout);
    SetLastError(ERROR_ACCESS_DENIED);
    return true;
}

static BOOL WINAPI tg_DeleteFileW(LPCWSTR p) { return tg_refuse("DeleteFile", p) ? FALSE : DeleteFileW(p); }
static BOOL WINAPI tg_RemoveDirectoryW(LPCWSTR p) { return tg_refuse("RemoveDirectory", p) ? FALSE : RemoveDirectoryW(p); }
static BOOL WINAPI tg_MoveFileExW(LPCWSTR from, LPCWSTR to, DWORD flags)
{
    if (tg_refuse("MoveFileEx from", from) || tg_refuse("MoveFileEx to", to)) return FALSE;
    return MoveFileExW(from, to, flags);
}
static BOOL WINAPI tg_MoveFileW(LPCWSTR from, LPCWSTR to)
{
    if (tg_refuse("MoveFile from", from) || tg_refuse("MoveFile to", to)) return FALSE;
    return MoveFileW(from, to);
}
static BOOL WINAPI tg_CopyFileW(LPCWSTR from, LPCWSTR to, BOOL fail_if_exists)
{
    return tg_refuse("CopyFile to", to) ? FALSE : CopyFileW(from, to, fail_if_exists);
}
static BOOL WINAPI tg_CopyFileExW(LPCWSTR from, LPCWSTR to, LPPROGRESS_ROUTINE fn, LPVOID data, LPBOOL cancel, DWORD flags)
{
    return tg_refuse("CopyFileEx to", to) ? FALSE : CopyFileExW(from, to, fn, data, cancel, flags);
}
static BOOL WINAPI tg_ReplaceFileW(LPCWSTR replaced, LPCWSTR with, LPCWSTR backup, DWORD flags, LPVOID a, LPVOID b)
{
    if (tg_refuse("ReplaceFile", replaced) || tg_refuse("ReplaceFile from", with)) return FALSE;
    return ReplaceFileW(replaced, with, backup, flags, a, b);
}
static HANDLE WINAPI tg_CreateFileW(LPCWSTR p, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition,
                                    DWORD flags, HANDLE tmpl)
{
    bool changes = (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE)) ||
                   disposition == CREATE_ALWAYS || disposition == TRUNCATE_EXISTING ||
                   (flags & FILE_FLAG_DELETE_ON_CLOSE);
    if (changes && tg_refuse("CreateFile for writing", p)) return INVALID_HANDLE_VALUE;
    return CreateFileW(p, access, share, sa, disposition, flags, tmpl);
}
static FILE *tg_wfopen(const wchar_t *p, const wchar_t *mode)
{
    if (wcspbrk(mode, L"wa+") && tg_refuse("_wfopen for writing", p)) return 0;
    return _wfopen(p, mode);
}
static int WINAPI tg_SHFileOperationW(LPSHFILEOPSTRUCTW op)
{
    for (const wchar_t *p = op->pFrom; p && *p; p += wcslen(p) + 1)
        if (op->wFunc != FO_COPY && tg_refuse("SHFileOperation", p)) return ERROR_ACCESS_DENIED;
    for (const wchar_t *p = op->pTo; op->wFunc != FO_DELETE && p && *p; p += wcslen(p) + 1)
        if (tg_refuse("SHFileOperation to", p)) return ERROR_ACCESS_DENIED;
    return SHFileOperationW(op);
}

#define DeleteFileW tg_DeleteFileW
#define RemoveDirectoryW tg_RemoveDirectoryW
#define MoveFileExW tg_MoveFileExW
#define MoveFileW tg_MoveFileW
#define CopyFileW tg_CopyFileW
#define CopyFileExW tg_CopyFileExW
#define ReplaceFileW tg_ReplaceFileW
#define CreateFileW tg_CreateFileW
#define _wfopen tg_wfopen
#define SHFileOperationW tg_SHFileOperationW
