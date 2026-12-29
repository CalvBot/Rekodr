// Basics shared by every part of rekodr: integer types, fixed-size strings, the log and CHECK.
//
// Code rules (see docs/SPEC.md, "Code"): plain structs that are valid when zeroed, functions that work on them, no
// class hierarchies or RAII wrappers, fixed arrays where the maximum is known.

typedef int8_t   i8;
typedef int16_t  i16;
typedef int32_t  i32;
typedef int64_t  i64;
typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef float    f32;
typedef double   f64;

#define COUNT(a) ((i32)(sizeof(a) / sizeof((a)[0])))

// ---------------------------------------------------------------------------------------------------------------
// Log: %LOCALAPPDATA%\Rekodr\rekodr-native.log (see paths_init), one line per call, also to the debugger.
//
// A call only queues its line; the log thread writes the queue to the file. A slow disk (a scan of the log, a busy
// VM) then never holds up the thread that logged, the UI's among them. log_flush writes what's queued at once: on a
// crash and at exit.

static SRWLOCK            g_log_lock;      // the queue
static SRWLOCK            g_log_file_lock; // the file: one writer at a time, so lines keep their order
static CONDITION_VARIABLE g_log_wake;
static wchar_t            g_log_path[MAX_PATH];
static char               g_log_queue[512 * 1024];
static int                g_log_queued;
static int                g_log_lost; // lines that didn't fit while the disk was stalled
static INIT_ONCE          g_log_once = INIT_ONCE_STATIC_INIT;
static const i64          LOG_ROLL_BYTES = 10 << 20; // a log past this starts again (log_roll)

// A log past LOG_ROLL_BYTES becomes <name>.old.log, in place of the one before, and the next line starts a new
// <name>.log. The size is read again here, so when several processes share the file (export.log) only the first
// moves it.
static void log_roll()
{
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(g_log_path, GetFileExInfoStandard, &fa)) return;
    if (((i64)fa.nFileSizeHigh << 32 | fa.nFileSizeLow) <= LOG_ROLL_BYTES) return;
    wchar_t old[MAX_PATH];
    size_t n = wcslen(g_log_path);
    if (n < 4 || _wcsicmp(g_log_path + n - 4, L".log")) return;
    swprintf(old, MAX_PATH, L"%.*s.old.log", (int)(n - 4), g_log_path);
    MoveFileExW(g_log_path, old, MOVEFILE_REPLACE_EXISTING);
}

// Takes the queue and appends it to the file (dropped while there's no file yet). Must hold g_log_file_lock.
static void log_write_queued()
{
    static char batch[sizeof g_log_queue + 128];
    AcquireSRWLockExclusive(&g_log_lock);
    int n = g_log_queued, lost = g_log_lost;
    memcpy(batch, g_log_queue, n);
    g_log_queued = 0;
    g_log_lost = 0;
    ReleaseSRWLockExclusive(&g_log_lock);
    if (lost) n += snprintf(batch + n, 128, "(%d log lines lost: the log file couldn't keep up)\r\n", lost);
    if (!n || !g_log_path[0]) return;
    HANDLE f = CreateFileW(g_log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, 0);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD written;
    WriteFile(f, batch, (DWORD)n, &written, 0);
    LARGE_INTEGER size;
    bool big = GetFileSizeEx(f, &size) && size.QuadPart > LOG_ROLL_BYTES;
    CloseHandle(f);
    if (big) log_roll();
}

static DWORD WINAPI log_thread(void *)
{
    for (;;) {
        AcquireSRWLockExclusive(&g_log_lock);
        while (!g_log_queued && !g_log_lost) SleepConditionVariableSRW(&g_log_wake, &g_log_lock, INFINITE, 0);
        ReleaseSRWLockExclusive(&g_log_lock);
        AcquireSRWLockExclusive(&g_log_file_lock);
        log_write_queued();
        ReleaseSRWLockExclusive(&g_log_file_lock);
    }
}

// Writes what's queued now. Gives up after 2 s if the log thread is stuck writing (it may be the one crashing).
static void log_flush()
{
    for (int i = 0; !TryAcquireSRWLockExclusive(&g_log_file_lock); i++) {
        if (i == 200) return;
        Sleep(10);
    }
    log_write_queued();
    ReleaseSRWLockExclusive(&g_log_file_lock);
}

static BOOL CALLBACK log_start(INIT_ONCE *, void *, void **)
{
    HANDLE t = CreateThread(0, 0, log_thread, 0, 0, 0);
    if (t) {
        SetThreadDescription(t, L"log");
        CloseHandle(t);
    }
    atexit(log_flush);
    return TRUE;
}

// Two logs in one file. log_line is the normal log, for everyone: errors, crashes, hangs, recorder restarts, each
// save and share and how it ended, settings changes, sign-ins, setup answers, start, quit, updates, the buffer moving
// or the disk filling, the Timeline's first read of the buffer and frames slower than 0.2 s. DEV_LOG is the
// development log, written only in dev mode: the Timeline's re-reads and colour timings, scrub and full-picture
// timings, art lookups, pipe messages, every click, key and focus change, and the 5-minute resource line. Dev mode is
// on with dev_log = true in settings.txt (`rekodr.exe dev` sets it), REKODR_DEV=1, and in every test copy
// (REKODR_HOME) unless REKODR_DEV=0. An export worker follows main's (EXPORT_DEV).
static volatile bool g_dev;
#define DEV_LOG(...) do { if (g_dev) log_line(__VA_ARGS__); } while (0)

static i64 now_us();

// A link's name in the bucket, "rekodr/<16 random letters and digits>", keeps its first four in the log: whoever has it
// whole has the clip, also while the link is paused.
static void log_short_keys(char *msg)
{
    for (char *p = msg; (p = strstr(p, "rekodr/")) != 0;) {
        p += 7;
        i32 n = 0;
        while (isalnum((u8)p[n])) n++;
        if (n != 16) continue;
        memcpy(p + 4, "...", 3);
        memmove(p + 7, p + 16, strlen(p + 16) + 1);
    }
}

static void log_line(const char *fmt, ...)
{
    char msg[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof msg, fmt, args);
    va_end(args);
    log_short_keys(msg);

    // On the shared clock, in local time, so every role's log lines up
    i64 t100 = now_us() * 10 + 116444736000000000LL;
    FILETIME ft = {(DWORD)t100, (DWORD)(t100 >> 32)};
    SYSTEMTIME utc, t;
    FileTimeToSystemTime(&ft, &utc);
    if (!SystemTimeToTzSpecificLocalTime(0, &utc, &t)) t = utc;
    char line[2200], thread[16] = "";
    if (g_dev) snprintf(thread, sizeof thread, " t%lu", GetCurrentThreadId()); // which thread, in dev mode
    int n = snprintf(line, sizeof line, "[%04d-%02d-%02d %02d:%02d:%02d.%03d%s] %s\r\n", t.wYear, t.wMonth, t.wDay,
                     t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, thread, msg);
    if (n < 0) return;
    if (n >= (int)sizeof line) n = (int)sizeof line - 1;
    OutputDebugStringA(line);

    InitOnceExecuteOnce(&g_log_once, log_start, 0, 0);
    AcquireSRWLockExclusive(&g_log_lock);
    if (g_log_queued + n <= (int)sizeof g_log_queue) {
        memcpy(g_log_queue + g_log_queued, line, n);
        g_log_queued += n;
    } else {
        g_log_lost++;
    }
    ReleaseSRWLockExclusive(&g_log_lock);
    WakeConditionVariable(&g_log_wake);
}

// CHECK states what was expected and what was found. A failed CHECK logs where and why, then crashes so the
// crash handler writes a minidump and restarts Rekodr (main.cpp).
#define CHECK(cond, ...)                                                                                          \
    do {                                                                                                          \
        if (!(cond)) {                                                                                            \
            log_line("CHECK failed at %s:%d: %s", __FILE__, __LINE__, #cond);                                     \
            log_line(__VA_ARGS__);                                                                                \
            __debugbreak();                                                                                       \
        }                                                                                                         \
    } while (0)

// ---------------------------------------------------------------------------------------------------------------
// Fixed-size strings. UTF-8 for anything shown or stored in our files, UTF-16 only at Windows API calls.

struct Str64  { char s[64]; };
struct Str256 { char s[256]; };
struct Path   { wchar_t s[MAX_PATH]; };

template <int N> static void str_set(char (&dst)[N], const char *src)
{
    snprintf(dst, N, "%s", src ? src : "");
}

template <int N> static bool str_eq(const char (&a)[N], const char *b)
{
    return strcmp(a, b) == 0;
}

static bool starts_with(const char *s, const char *prefix)
{
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

// Whether `s` is a web address for a browser: https://, a host name (letters, digits, dots and hyphens) or an
// [IPv6 address], an optional port, then nothing or a path, query or fragment, with no space, control character,
// quote, angle bracket or backslash anywhere. Text another machine sent is kept or opened as a link only when it is
// one: anything else handed to Windows to open could name a file or a program.
static bool https_url(const char *s)
{
    if (_strnicmp(s, "https://", 8)) return false;
    const char *host = s + 8, *p = host;
    if (*p == '[') {
        for (p++; isxdigit((unsigned char)*p) || *p == ':' || *p == '.'; p++) {}
        if (*p != ']' || p - host < 3) return false;
        p++;
    } else {
        while (isalnum((unsigned char)*p) || *p == '-' || *p == '.') p++;
        if (p == host) return false;
    }
    if (*p == ':') {
        const char *port = ++p;
        while (isdigit((unsigned char)*p)) p++;
        if (p == port || p - port > 5) return false;
    }
    if (*p && *p != '/' && *p != '?' && *p != '#') return false;
    for (; *p; p++)
        if ((unsigned char)*p <= ' ' || *p == 0x7f || strchr("\"<>\\", *p)) return false;
    return true;
}

static void utf8_to_wide(const char *src, wchar_t *dst, int dst_count)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, dst_count);
    if (n == 0) dst[0] = 0;
}

static void wide_to_utf8(const wchar_t *src, char *dst, int dst_count)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, dst_count, 0, 0);
    if (n == 0) dst[0] = 0;
}

// src as the inside of a JSON string.
static void json_escape(const char *src, char *out, i32 cap)
{
    i32 n = 0;
    for (; *src && n + 7 < cap; src++) {
        u8 c = (u8)*src;
        if (c == '"' || c == '\\') {
            out[n++] = '\\';
            out[n++] = (char)c;
        } else if (c < 0x20) {
            n += snprintf(out + n, cap - n, "\\u%04x", c);
        } else {
            out[n++] = (char)c;
        }
    }
    out[n] = 0;
}

// dir\name; a dir that already ends in a separator (a drive's root, "D:\") gets no second one.
static Path path_join(const Path &dir, const wchar_t *name)
{
    Path p = {};
    size_t n = wcslen(dir.s);
    bool sep = n && (dir.s[n - 1] == L'\\' || dir.s[n - 1] == L'/');
    swprintf(p.s, MAX_PATH, sep ? L"%s%s" : L"%s\\%s", dir.s, name);
    return p;
}

// Whether anything (a file or a folder) is at `p`.
static bool path_exists(const wchar_t *p) { return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES; }

// Whether a file (not a folder) is at `p`.
static bool path_is_file(const wchar_t *p)
{
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// A retry's wait: `ms` in steps of at most 250 ms, ended early when *stop is set. False when it was, so the
// caller gives up instead of trying again.
static bool wait_unless(volatile LONG *stop, u32 ms)
{
    for (u32 waited = 0; waited < ms && !*stop; waited += 250) Sleep(ms - waited < 250 ? ms - waited : 250);
    return !*stop;
}

// Logs to dir\<name>.log from here on. Past LOG_ROLL_BYTES it starts again, at start and while running; the
// previous one is kept as <name>.old.log (log_roll).
static void log_open(const Path &dir, const wchar_t *name)
{
    wchar_t file[64];
    swprintf(file, COUNT(file), L"%s.log", name);
    wcscpy_s(g_log_path, path_join(dir, file).s);
    log_roll();
}

// A whole file written so that a crash or a full disk never leaves it half done: file_new opens <path>.tmp, and
// file_new_done closes it and puts it in place of <path>. On any failure the old file stays, the .tmp goes and the
// log says so.
static Path file_new_tmp(const Path &path)
{
    Path tmp = path;
    wcscat_s(tmp.s, L".tmp");
    return tmp;
}

// An update's rollback (update_rollback) puts back the files the version before it left, while this copy's other threads
// still run. From going_back_start on, no other thread deletes, moves or replaces a file it may put back: those of the
// settings and local folders, gamedb\packs.txt and the Data folder's old edits. Each such change, and the start of a
// recorder (sup_spawn), is made under a FileChange, and only when that is `ok`; the rollback waits for the ones already
// under way.
static volatile LONG g_going_back;   // the id of the thread rolling back, 0 when none is
static volatile LONG g_file_changes; // FileChanges under way

static bool going_back()
{
    DWORD by = (DWORD)g_going_back;
    return by && by != GetCurrentThreadId();
}

struct FileChange {
    bool ok;
    FileChange()
    {
        InterlockedIncrement(&g_file_changes); // first, so that this sees the flag or going_back_start sees this
        ok = !going_back();
        if (!ok) SetLastError(ERROR_OPERATION_ABORTED);
    }
    ~FileChange() { InterlockedDecrement(&g_file_changes); }
};

// False when a change under way didn't end within two seconds (the crash was in the middle of one)
static bool going_back_start()
{
    InterlockedExchange(&g_going_back, (LONG)GetCurrentThreadId());
    for (i32 i = 0; g_file_changes > 0; i++) {
        if (i == 200) return false;
        Sleep(10);
    }
    return true;
}

// DeleteFileW for a file a rollback may put back
static bool delete_file(const wchar_t *path)
{
    FileChange change;
    return change.ok && DeleteFileW(path);
}

// Moves the finished `from` over `to`. A `to` another program holds open for a moment (a virus scanner or the
// search indexer reading a file just written) is tried again for up to half a second. If it still can't, `from` is
// deleted and the old `to` stays, with the move's error left for GetLastError. `to_drive`: it's on the drive when this
// returns, so a power cut can't undo it.
static bool replace_file(const wchar_t *from, const wchar_t *to, bool to_drive = false)
{
    DWORD e = 0, how = MOVEFILE_REPLACE_EXISTING | (to_drive ? MOVEFILE_WRITE_THROUGH : 0);
    for (i32 i = 0;; i++) {
        {
            FileChange change;
            if (change.ok && MoveFileExW(from, to, how)) return true;
            e = GetLastError();
        }
        if (i == 20 || (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION)) break;
        Sleep(25);
    }
    DeleteFileW(from);
    SetLastError(e);
    return false;
}

// FNV-1a, for cache keys and names made from a path.
static u64 fnv64(const void *data, size_t n, u64 h = 14695981039346656037ull)
{
    const u8 *b = (const u8 *)data;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

// How a clip, an export or another file the player can name is written in the log, which crash reports and shared logs
// carry: "#4821", made from its name. The same for its name alone, its path, and its files in Data, in any case.
struct LogTag { char s[8]; };
static LogTag log_tag(const char *name_or_path)
{
    const char *b = name_or_path;
    for (const char *p = b; *p; p++)
        if (*p == '\\' || *p == '/') b = p + 1;
    char low[MAX_PATH * 3];
    i32 n = 0;
    for (; b[n] && n < (i32)sizeof low - 1; n++) low[n] = b[n] >= 'A' && b[n] <= 'Z' ? (char)(b[n] + 32) : b[n];
    low[n] = 0;
    static const char *const EXTS[] = {".mp4", ".mkv", ".mov", ".webm", ".part", ".tmp", ".rkdr", ".wave", ".txt",
                                       ".session", ".layers", ".render", ".edit", ".xml", ".otio"};
    for (bool again = true; again;) {
        again = false;
        for (const char *e : EXTS) {
            i32 en = (i32)strlen(e);
            if (n > en && !strcmp(low + n - en, e)) low[n -= en] = 0, again = true;
        }
    }
    LogTag t;
    snprintf(t.s, sizeof t.s, "#%04u", (u32)(fnv64(low, n) % 10000));
    return t;
}
static LogTag log_tag(const wchar_t *name_or_path)
{
    char u[MAX_PATH * 3];
    wide_to_utf8(name_or_path, u, sizeof u);
    return log_tag(u);
}

// Whether a path on the network, or one for Windows' own "\\?\", starts at `p`: "\\NAS\clips"
static bool log_path_net(const char *p) { return p[0] == '\\' && p[1] == '\\' && p[2] && p[2] != '\\' && p[2] != ' '; }

// Where what may belong to the path at `p` ends. A folder's name can hold a quote mark, a comma or a bracket, so only
// what no path can hold ends it: a double quote, a |, ": " or the line's end. Words after the path count as part of it.
static const char *log_path_end(const char *p)
{
    const char *e = p + 2;
    while (*e && !strchr("\r\n\"|", *e) && !(e[0] == ':' && e[1] == ' ')) e++;
    return e;
}

static bool log_letter(char c) { return isalnum((u8)c) || (u8)c >= 0x80; }

// Whether a quote opens at `s` in the text `in`. A ' after a letter doesn't: it is in a word ("couldn't") or ends one.
static bool log_quote_at(const char *in, const char *s)
{
    return *s == '"' || (*s == '\'' && (s == in || !log_letter(s[-1])));
}

// Where the quote opened at `s` closes: at its next mark that isn't a ' between two letters, which is in a name
// ("Zebra's clip"). With only such ones left, the last of them. 0 when there is none.
static const char *log_quote_end(const char *s)
{
    for (const char *e = s; (e = strchr(e + 1, *s)) != 0;)
        if (*s == '"' || e == s + 1 || !log_letter(e[-1]) || !log_letter(e[1])) return e;
    const char *last = strrchr(s, *s);
    return last > s ? last : 0;
}

// Each path in a message not written here (FFmpeg's) becomes its file's log_tag. A path ends after the last extension
// in the rest of the message, or with the message: a file's name can hold anything, a quote or ": " too. A dot in a
// network path's server or share is no extension.
static void log_hide_paths(char *msg, i32 cap)
{
    for (char *p = msg; *p; p++) {
        bool net = log_path_net(p);
        if (!net && (!isalpha((u8)p[0]) || p[1] != ':' || (p[2] != '\\' && p[2] != '/'))) continue;
        if (!net && p > msg && isalnum((u8)p[-1])) continue; // "http://"
        char *end = p + strlen(p), *file = end, *from = p + (net ? 2 : 3);
        for (i32 parts = !net ? 0 : !_strnicmp(p, "\\\\?\\UNC\\", 8) ? 4 : 2; parts && *from; from++)
            if (*from == '\\') parts--;
        for (char *d = from; *d; d++) {
            i32 n = 0;
            while (d[0] == '.' && isalnum((u8)d[1 + n])) n++;
            if (n >= 2 && n <= 5 && isalpha((u8)d[1])) file = d + 1 + n;
        }
        char rest[2048], at = *file;
        str_set(rest, file);
        *file = 0;
        LogTag t = log_tag(p);
        *file = at;
        snprintf(p, cap - (p - msg), "%s%s", t.s, rest);
    }
}

// A file's name for the log: Rekodr's own as it is, a clip's (its .rkdr, .wave, .session.txt and the like) as its tag.
struct LogFile { char s[64]; };
static LogFile log_file(const Path &path)
{
    const wchar_t *b = wcsrchr(path.s, L'\\') ? wcsrchr(path.s, L'\\') + 1 : path.s;
    const wchar_t *dot = wcschr(b, L'.'), *last = wcsrchr(b, L'.');
    LogFile f;
    if (dot != last || (last && (!_wcsicmp(last, L".rkdr") || !_wcsicmp(last, L".wave"))))
        snprintf(f.s, sizeof f.s, "%s%.12ls", log_tag(b).s, last);
    else wide_to_utf8(b, f.s, sizeof f.s);
    return f;
}

// For tests: whether writing `path` is to fail partway, as on a full drive
static bool (*g_write_fail)(const Path &path);

static FILE *file_new(const Path &path)
{
    FILE *f = _wfopen(file_new_tmp(path).s, L"wb");
    if (!f) log_line("couldn't write %s (%d)", log_file(path).s, errno);
    return f;
}

static bool file_new_done(FILE *f, const Path &path)
{
    Path tmp = file_new_tmp(path);
    // A write that failed midway: fclose only tells of the last one
    bool written = !ferror(f) && !(g_write_fail && g_write_fail(path));
    bool ok = fclose(f) == 0 && written && replace_file(tmp.s, path.s);
    if (!ok) {
        DWORD e = GetLastError();
        log_line("couldn't save %s (%d)", log_file(path).s, (int)e);
        DeleteFileW(tmp.s);
    }
    return ok;
}

// A home's short name: FNV-1a over its path, lowered, never 0.
static u32 home_hash(const wchar_t *home)
{
    u32 h = 2166136261u;
    for (const wchar_t *c = home; *c; c++) h = (h ^ (u32)towlower(*c)) * 16777619u;
    return h ? h : 1;
}

// A short name for REKODR_HOME, so a test copy's mutex, window class and pipe are its own. 0 = not a test copy.
// Once a process has had a home it stays a test copy: with REKODR_HOME emptied later it keeps the last home's name,
// so it never names the real Rekodr's mutex, window class or pipe.
static u32 test_home_hash()
{
    static volatile LONG64 seen; // the last home's hash, 0 before one
    wchar_t home[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"REKODR_HOME", home, MAX_PATH) || !home[0])
        return (u32)InterlockedCompareExchange64(&seen, 0, 0);
    u32 h = home_hash(home);
    InterlockedExchange64(&seen, h);
    return h;
}

// A process tests.exe started (REKODR_TEST) with no home: it would be the real Rekodr, so it starts, sends and quits
// nothing.
static bool test_without_home() { return GetEnvironmentVariableW(L"REKODR_TEST", 0, 0) && !test_home_hash(); }

// Called where the real Rekodr's folders would be taken: a process tests.exe marked (REKODR_TEST) whose REKODR_HOME is
// empty now stops there rather than read or write them.
static void test_home_needed()
{
    wchar_t home[4];
    if (!GetEnvironmentVariableW(L"REKODR_TEST", 0, 0) || GetEnvironmentVariableW(L"REKODR_HOME", home, 4)) return;
    fprintf(stderr, "a test process without REKODR_HOME would use the real Rekodr's folders: stopped\n");
    ExitProcess(3);
}

// ---------------------------------------------------------------------------------------------------------------
// Time. Everything recorded is placed on the wall clock in microseconds since 1970 (UTC), like the buffer's files.
//
// The clock is QPC counted from one anchor: a moment read once from both QPC and the system clock. Every Rekodr
// process of a home (main, recorder, export workers) shares the anchor through a named mapping, so their times agree
// to the microsecond and never step when the system clock is set. The first process of a home sets it; the recorder
// sets a new one at the start of each recording run (clock_anchor), which keeps QPC's drift from the system clock to
// one run's length, and one is set again when a sleep or a pause left the clock behind (clock_catch_up). A QPC
// timestamp from a device (an audio packet, a captured frame) maps onto it with clock_from_qpc.
//
// The mapping holds two anchors and which one is in use. A setter writes the other one and then switches to it, so a
// reader never waits on a setter, and one that dies halfway leaves the one in use as it was. Setters take turns under
// a named mutex, which Windows hands on when its holder dies. Each anchor's seq is odd while it's written: a reader
// that finds it odd or changed (two switches while it read) reads again.

struct ClockSlot {
    volatile LONG64 seq;
    i64 qpc, wall_us;
};
struct ClockAnchor {
    volatile LONG in_use; // 0 or 1
    ClockSlot slot[2];
};
static ClockAnchor *g_clock;
static ClockAnchor  g_clock_local; // when the mapping can't be made
static HANDLE       g_clock_mutex; // the setters' turn; 0 for the local anchor
static i64          g_clock_freq;
static INIT_ONCE    g_clock_once = INIT_ONCE_STATIC_INIT;

// The system clock in microseconds since 1970 (UTC).
static i64 system_us()
{
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    i64 t = ((i64)ft.dwHighDateTime << 32) | ft.dwLowDateTime; // 100 ns since 1601
    return (t - 116444736000000000LL) / 10;
}

static i64 clock_qpc()
{
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return q.QuadPart;
}

// Writes the anchor not in use, moved by `shift_us` from now (0 but in the tests), and switches to it, in the setters'
// turn under `mutex` (0: none): QPC on either side of the system clock read, so the pair is within a microsecond or
// two. Returns the new anchor's time.
static i64 clock_set(ClockAnchor *a, i64 shift_us = 0, HANDLE mutex = g_clock_mutex)
{
    // WAIT_ABANDONED: its holder died, the turn is ours
    if (mutex) WaitForSingleObject(mutex, INFINITE);
    LONG next = a->in_use ^ 1;
    ClockSlot &s = a->slot[next];
    LONG64 seq = s.seq | 1; // odd from here (a setter that died here left it odd already)
    InterlockedExchange64(&s.seq, seq);
    i64 before = clock_qpc(), wall = system_us() + shift_us, after = clock_qpc();
    s.qpc = before + (after - before) / 2;
    s.wall_us = wall;
    InterlockedExchange64(&s.seq, seq + 1);
    InterlockedExchange(&a->in_use, next);
    if (mutex) ReleaseMutex(mutex);
    return wall;
}

// ClockAnchor's layout, in the mapping's and the lock's names: a process of a build with another layout (the copy an
// update replaces, still running) keeps an anchor of its own and never reads this one's fields as its own. A change
// to ClockAnchor or ClockSlot changes it.
static const u32 CLOCK_LAYOUT = 2;

// The anchor of the home whose hash is `home` (0: the player's own) and its setters' lock, made and set when it's
// new; 0 when the mapping can't be made. `map` gets the mapping, which keeps the anchor while it's open.
static ClockAnchor *clock_open(u32 home, HANDLE *map, HANDLE *mutex)
{
    wchar_t name[64], lock[64];
    if (home) {
        swprintf(name, 64, L"Local\\rekodr.clock.%u.%08x", CLOCK_LAYOUT, home);
        swprintf(lock, 64, L"Local\\rekodr.clock.%u.lock.%08x", CLOCK_LAYOUT, home);
    } else {
        swprintf(name, 64, L"Local\\rekodr.clock.%u", CLOCK_LAYOUT);
        swprintf(lock, 64, L"Local\\rekodr.clock.%u.lock", CLOCK_LAYOUT);
    }
    *map = *mutex = 0;
    HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, 0, PAGE_READWRITE, 0, sizeof(ClockAnchor), name);
    bool made = m && GetLastError() != ERROR_ALREADY_EXISTS;
    ClockAnchor *a = m ? (ClockAnchor *)MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(ClockAnchor)) : 0;
    if (!a) {
        if (m) CloseHandle(m);
        return 0;
    }
    *map = m;
    *mutex = CreateMutexW(0, FALSE, lock);
    if (made) {
        clock_set(a, 0, *mutex);
    } else {
        // Another process is making it: wait for its first anchor, and set one if none comes
        auto set = [a] { return a->slot[0].seq | a->slot[1].seq; };
        for (i32 i = 0; i < 1000 && !set(); i++) Sleep(1);
        if (!set()) clock_set(a, 0, *mutex);
    }
    return a;
}

static BOOL CALLBACK clock_start(INIT_ONCE *, void *, void **)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_clock_freq = f.QuadPart;
    // Kept open for the process's life: the anchor lasts while any process of the home runs
    HANDLE map;
    g_clock = clock_open(test_home_hash(), &map, &g_clock_mutex);
    if (!g_clock) {
        g_clock = &g_clock_local;
        clock_set(g_clock, 0, 0);
    }
    return TRUE;
}

// The anchor in use: its QPC reading and its time
static void clock_read(i64 *q0, i64 *wall)
{
    for (;;) {
        const ClockSlot &s = g_clock->slot[g_clock->in_use];
        LONG64 seq = s.seq;
        MemoryBarrier();
        *q0 = s.qpc;
        *wall = s.wall_us;
        MemoryBarrier();
        if (!(seq & 1) && s.seq == seq) return;
        YieldProcessor();
    }
}

// The wall-clock time of a QPC reading, in microseconds since 1970 (UTC).
static i64 clock_from_qpc(i64 qpc)
{
    InitOnceExecuteOnce(&g_clock_once, clock_start, 0, 0);
    i64 q0, wall;
    clock_read(&q0, &wall);
    i64 d = qpc - q0, whole = d / g_clock_freq, rest = d % g_clock_freq;
    return wall + whole * 1000000 + rest * 1000000 / g_clock_freq;
}

static i64 now_us()
{
    return clock_from_qpc(clock_qpc());
}

// Starts a new anchor for every process of the home, from the system clock now: the recorder, at a run's start.
// Returns it, the run's anchor in microseconds since 1970 (UTC).
static i64 clock_anchor()
{
    InitOnceExecuteOnce(&g_clock_once, clock_start, 0, 0);
    return clock_set(g_clock);
}

// Where the clock puts QPC's zero, in microseconds since 1970: what places a run's frames. A run whose clock has
// moved by more than CLOCK_MOVED_US since it started (clock_catch_up) has its frames on the old clock: it ends, and a
// new one starts.
static const i64 CLOCK_MOVED_US = 2000000;
static i64  clock_zero_us() { return clock_from_qpc(0); }
static bool clock_moved(i64 zero_us) { return llabs(clock_zero_us() - zero_us) > CLOCK_MOVED_US; }

// The clock and the system clock as one caller last saw them (clock_catch_up)
struct ClockWatch {
    i64 now_us, system_us;
};

// QPC can stand still while the system clock goes on (a paused virtual machine, some sleeps), leaving the clock that
// far behind. A pause shows as the clock falling more than CLOCK_MOVED_US behind the system clock between two looks
// (`w`, the caller's last), and a new anchor puts it right. QPC's slow drift, a few seconds a day, never falls that
// far between looks: each run's anchor takes it up (clock_anchor), so a run's picture and sound stay on one clock. The
// system clock set back sends nothing back. Main calls it each second and the recorder each pass. Returns how far it
// moved, 0 if it didn't.
static i64 clock_catch_up(ClockWatch *w)
{
    i64 now = now_us(), sys = system_us();
    i64 fell = w->now_us ? (sys - w->system_us) - (now - w->now_us) : 0;
    w->now_us = now;
    w->system_us = sys;
    if (fell <= CLOCK_MOVED_US) return 0;
    clock_anchor();
    w->now_us = now_us();
    log_line("clock: %.1f s behind the system clock (a sleep or a pause): set again", fell / 1e6);
    return fell;
}

// For tests: the error a read is to fail with, 0 for none. `path` is the file, or the folder listed; `entry` is 0 for
// opening it, then counts the listing's entries.
static DWORD (*g_read_fail)(const wchar_t *path, i32 entry);

// Reads a whole file (up to 64 MB) into memory from malloc, zero-terminated; free() it. Other programs may be
// writing it. Returns 0 if it can't be read: *err then says why, 0 when there's no such file.
static char *read_file(const wchar_t *path, i64 *size_out, DWORD *err = 0)
{
    DWORD none;
    if (!err) err = &none;
    if (size_out) *size_out = 0;
    *err = g_read_fail ? g_read_fail(path, 0) : 0;
    if (*err) return 0;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, 0);
    if (f == INVALID_HANDLE_VALUE) {
        *err = GetLastError();
        if (*err == ERROR_FILE_NOT_FOUND) *err = 0;
        return 0;
    }
    LARGE_INTEGER size = {};
    char *buf = 0;
    DWORD got = 0;
    if (!GetFileSizeEx(f, &size)) {
        *err = GetLastError();
    } else if (size.QuadPart > (64 << 20) || !(buf = (char *)malloc((size_t)size.QuadPart + 1))) {
        *err = ERROR_NOT_ENOUGH_MEMORY;
    } else if (!ReadFile(f, buf, (DWORD)size.QuadPart, &got, 0)) {
        *err = GetLastError();
        free(buf);
        buf = 0;
    } else {
        buf[got] = 0;
        if (size_out) *size_out = got;
    }
    CloseHandle(f);
    return buf;
}

// The tries at a file of Rekodr's own, or a game's, that is there but can't be read, as another program has it. They go
// on for READ_TRIES_MS from the first that failed; then there are none until Rekodr is started again, so `over` means
// the file is still unread: nothing is written over it and nothing dropped for what it may say. A read that works sets
// the whole to {}. The caller sees to it that one thread at a time uses it.
static u32 READ_TRIES_MS = 5 * 60 * 1000; // tests set a short one
struct ReadTries {
    u64  first_ms; // GetTickCount64 at the first failure, 0 when there's been none
    bool over;
};

// A read failed. `what` names the file in the log, when that was the last try.
static void read_tries_failed(ReadTries *t, const char *what)
{
    u64 now = GetTickCount64();
    if (!t->first_ms) t->first_ms = now;
    else if (!t->over && now - t->first_ms >= READ_TRIES_MS) {
        t->over = true;
        log_line("%s still can't be read after %u s: not tried again until Rekodr is restarted", what,
                 (u32)((now - t->first_ms) / 1000));
    }
}

// Writes `text` as the whole of the file at `path`, replacing it. False if it couldn't (the caller logs why it
// mattered). `to_drive`: Windows has written it to its drive when this returns; a drive that can't do that is let be.
static bool write_whole_file(const wchar_t *path, const char *text, bool to_drive = false)
{
    FileChange change;
    if (!change.ok) return false;
    HANDLE f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(f, text, (DWORD)strlen(text), &written, 0);
    if (ok && to_drive) FlushFileBuffers(f);
    CloseHandle(f);
    return ok && written == strlen(text);
}


static const char *const MONTH_NAMES[] = {"January", "February", "March", "April", "May", "June", "July", "August",
                                          "September", "October", "November", "December"};
static const char *month_name(i32 month) { return MONTH_NAMES[(month + 11) % 12]; } // 1 = January; "%.3s" for Jan

// Parses a length like "30s", "2m", "1h", "90" (seconds), capitals too. Returns 0 if it isn't one.
static i64 parse_length_secs(const char *s)
{
    char *end = 0;
    double v = strtod(s, &end);
    if (end == s || v <= 0) return 0;
    switch (*end) {
    case 0: case 's': case 'S': return (i64)v;
    case 'm': case 'M': return (i64)(v * 60);
    case 'h': case 'H': return (i64)(v * 3600);
    default: return 0;
    }
}

// Parses a range "<from> <to>" in Unix seconds, each with an optional fraction, into us on now_us()'s clock.
// Returns 1 for a range, 0 for a single word (not a range: a length, say) and -1 for two words that aren't one.
static i32 parse_range_us(const char *s, i64 *from_us, i64 *to_us)
{
    while (*s == ' ') s++;
    const char *gap = strchr(s, ' ');
    if (!gap) return 0;
    double v[2];
    const char *at = s;
    for (i32 i = 0; i < 2; i++) {
        while (*at == ' ') at++;
        char *end = 0;
        v[i] = strtod(at, &end);
        if (end == at || v[i] <= 0 || (*end && *end != ' ')) return -1;
        at = end;
    }
    while (*at == ' ') at++;
    if (*at) return -1;
    *from_us = (i64)llround(v[0] * 1e6);
    *to_us = (i64)llround(v[1] * 1e6);
    return *to_us > *from_us ? 1 : -1;
}
