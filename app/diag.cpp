// Diagnostics: stack traces in the log for crashes and hangs, a watchdog that notices a stuck main thread, and the
// minidumps both write. Dev mode (the development log) is in base.h; what it logs is spread through the code as
// DEV_LOG and dev_click (ui.cpp).

#include <psapi.h>

struct Diag {
    SRWLOCK        sym_lock;   // dbghelp is single threaded
    bool           sym_ready;
    HANDLE         main_thread;
    DWORD          main_tid;
    volatile i64   beat_ms;    // when the main thread last got round its loop or handled a message (diag_ms)
    volatile LONG  waiting;    // 1 while the main thread sleeps in GetMessage: idle, not stuck
    // A copy of a suspended thread's stack, so it can be walked after the thread runs on (walking it while
    // suspended could deadlock on a lock it holds: the heap's, the log's, dbghelp's).
    u64            snap_base;
    u32            snap_size;
    u8             snap[256 * 1024];
};
static Diag g_diag;
// "record-" in the recorder role, "export-" in an export worker: its dumps and reports are named so
static const wchar_t *g_diag_role = L"";

// The development log whatever the setting: REKODR_DEV=1, or a test copy (REKODR_HOME) unless REKODR_DEV=0.
static bool dev_env()
{
    wchar_t v[8] = {};
    if (GetEnvironmentVariableW(L"REKODR_DEV", v, COUNT(v)) && v[0]) return wcscmp(v, L"0") != 0;
    return test_home_hash() != 0;
}

// Milliseconds that don't count time asleep: a main thread that was busy as the PC went to sleep isn't stuck for
// the hours it slept
static i64 diag_ms()
{
    ULONGLONG t = 0;
    QueryUnbiasedInterruptTime(&t); // 100 ns
    return (i64)(t / 10000);
}

static void diag_beat() { g_diag.beat_ms = diag_ms(); }

// Main sets this: what the watchdog does with a main thread stuck for DIAG_RESTART_MS (a new copy, then this one
// ends). The recorder role leaves it 0: its supervisor in main ends a recorder that stops responding.
static void (*g_diag_restart)();

// Every window procedure runs inside this. A message handled there is work even when it arrives while the main
// loop sleeps in GetMessage (a sent message, a modal loop's timer), so it counts as busy until it returns.
template <LRESULT (*proc)(HWND, UINT, WPARAM, LPARAM)>
static LRESULT CALLBACK diag_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    LONG waiting = g_diag.waiting;
    diag_beat();
    g_diag.waiting = 0;
    LRESULT r = proc(hwnd, msg, wp, lp);
    diag_beat();
    g_diag.waiting = waiting;
    return r;
}

// Around a call that runs a modal loop on the main thread (a shell box, a file picker, a menu): it waits on the
// player, so the watchdog leaves it alone. Messages our windows get meanwhile still count as work (diag_wndproc).
// On another thread it does nothing.
struct DiagModal {
    LONG was;
    bool main;
    DiagModal() : was(g_diag.waiting), main(g_diag.main_tid && GetCurrentThreadId() == g_diag.main_tid)
    {
        if (!main) return;
        diag_beat();
        g_diag.waiting = 1;
    }
    ~DiagModal()
    {
        if (!main) return;
        diag_beat();
        g_diag.waiting = was;
    }
};

static void diag_init()
{
    InitializeSRWLock(&g_diag.sym_lock);
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_diag.main_thread,
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
    g_diag.main_tid = GetCurrentThreadId();
    diag_beat();
    // Symbols from rekodr.pdb next to the exe (build.ps1 writes it there), loaded the first time a stack is walked.
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_FAIL_CRITICAL_ERRORS);
    wchar_t dir[MAX_PATH];
    GetModuleFileNameW(0, dir, MAX_PATH);
    wchar_t *slash = wcsrchr(dir, L'\\');
    if (slash) *slash = 0;
    g_diag.sym_ready = SymInitializeW(GetCurrentProcess(), dir, TRUE) != 0;
    if (!g_diag.sym_ready) log_line("stack traces won't be logged: SymInitialize failed (%lu)", GetLastError());
}

// Reads for StackWalk64: from the stack copy where it covers the address, else from memory.
static BOOL CALLBACK diag_read(HANDLE process, DWORD64 addr, PVOID out, DWORD size, LPDWORD got)
{
    if (g_diag.snap_size && addr >= g_diag.snap_base && addr + size <= g_diag.snap_base + g_diag.snap_size) {
        memcpy(out, g_diag.snap + (addr - g_diag.snap_base), size);
        if (got) *got = size;
        return TRUE;
    }
    SIZE_T n = 0;
    BOOL ok = ReadProcessMemory(process, (void *)addr, out, size, &n);
    if (got) *got = (DWORD)n;
    return ok;
}

// Logs the stack of `thread` from `ctx`, one frame per line: module!function+offset  file:line.
static void diag_log_stack(HANDLE thread, CONTEXT ctx, bool from_snapshot)
{
    if (!g_diag.sym_ready) return;
    AcquireSRWLockExclusive(&g_diag.sym_lock);
    if (!from_snapshot) g_diag.snap_size = 0;
    HANDLE proc = GetCurrentProcess();
    STACKFRAME64 f = {};
    f.AddrPC.Offset = ctx.Rip;
    f.AddrPC.Mode = AddrModeFlat;
    f.AddrFrame.Offset = ctx.Rbp;
    f.AddrFrame.Mode = AddrModeFlat;
    f.AddrStack.Offset = ctx.Rsp;
    f.AddrStack.Mode = AddrModeFlat;
    for (i32 n = 0; n < 64; n++) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, thread, &f, &ctx, diag_read, SymFunctionTableAccess64,
                         SymGetModuleBase64, 0))
            break;
        DWORD64 pc = f.AddrPC.Offset;
        if (!pc) break;
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
        SYMBOL_INFO *sym = (SYMBOL_INFO *)buf;
        memset(sym, 0, sizeof(SYMBOL_INFO));
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 off = 0;
        IMAGEHLP_MODULE64 mod = {sizeof mod};
        bool have_mod = SymGetModuleInfo64(proc, pc, &mod) != 0;
        const char *mod_name = have_mod ? mod.ModuleName : "?";
        // Without symbols, the offset in the module: the build's .pdb names it later
        char func[320] = "?";
        if (SymFromAddr(proc, pc, &off, sym)) snprintf(func, sizeof func, "%s+0x%llx", sym->Name, off);
        else if (have_mod) snprintf(func, sizeof func, "+0x%llx", pc - mod.BaseOfImage);
        IMAGEHLP_LINE64 line = {sizeof line};
        DWORD disp = 0;
        if (SymGetLineFromAddr64(proc, pc, &disp, &line) && line.FileName) {
            const char *file = strrchr(line.FileName, '\\');
            log_line("  #%d %s!%s  %s:%lu", n, mod_name, func, file ? file + 1 : line.FileName, line.LineNumber);
        } else {
            log_line("  #%d %s!%s  (0x%llx)", n, mod_name, func, pc);
        }
    }
    g_diag.snap_size = 0;
    ReleaseSRWLockExclusive(&g_diag.sym_lock);
}

// Deletes all but the newest `keep` files in dir matching pattern, by when they were written. With twin set, each
// deleted file's twin with that extension goes too (a report's .txt and its .dmp).
static void diag_keep_newest(const Path &dir, const wchar_t *pattern, i32 keep, const wchar_t *twin = 0)
{
    struct Found { wchar_t name[MAX_PATH]; FILETIME t; };
    Found *all = 0;
    i32 n = 0, cap = 0;
    WIN32_FIND_DATAW fd;
    Path pat = path_join(dir, pattern);
    HANDLE h = FindFirstFileW(pat.s, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            all = (Found *)realloc(all, cap * sizeof *all);
        }
        wcscpy_s(all[n].name, fd.cFileName);
        all[n].t = fd.ftLastWriteTime;
        n++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    for (i32 i = 1; i < n; i++) // newest first
        for (i32 j = i; j > 0 && CompareFileTime(&all[j].t, &all[j - 1].t) > 0; j--) {
            Found s = all[j];
            all[j] = all[j - 1];
            all[j - 1] = s;
        }
    for (i32 i = keep; i < n; i++) {
        Path p = path_join(dir, all[i].name);
        DeleteFileW(p.s);
        if (!twin) continue;
        wchar_t *dot = wcsrchr(p.s, L'.');
        if (dot) *dot = 0;
        wcscat_s(p.s, twin);
        DeleteFileW(p.s);
    }
    free(all);
}

// How many full dumps (crash, hang, record-*, export-*) and crash report pairs are kept; older ones are deleted at
// each start, whether or not crash reports are sent.
static const i32 DIAG_KEEP = 3;

static void diag_prune()
{
    diag_keep_newest(g_app.paths.local_dir, L"*.dmp", DIAG_KEEP);
    diag_keep_newest(path_join(g_app.paths.local_dir, L"reports"), L"*.txt", DIAG_KEEP, L".dmp");
}

// A minidump in the local folder named <kind>-<date>-<time>.dmp: every thread's stack and the memory it points to. info is 0 for a dump that isn't a crash (a hang).
static Path diag_dump(EXCEPTION_POINTERS *info, const wchar_t *kind)
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf(name, 64, L"%s%s-%04d%02d%02d-%02d%02d%02d.dmp", g_diag_role, kind, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    Path dump = path_join(g_app.paths.local_dir, name);
    HANDLE f = CreateFileW(dump.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    if (f == INVALID_HANDLE_VALUE) {
        log_line("couldn't write a dump to %ls (%lu)", dump.s, GetLastError());
        return dump;
    }
    MINIDUMP_EXCEPTION_INFORMATION mei = {GetCurrentThreadId(), info, FALSE};
    MINIDUMP_TYPE type = (MINIDUMP_TYPE)(MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo |
                                         MiniDumpWithUnloadedModules | MiniDumpWithHandleData);
    if (!MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f, type, info ? &mei : 0, 0, 0))
        log_line("MiniDumpWriteDump failed (0x%08lx)", GetLastError());
    CloseHandle(f);
    return dump;
}

// The crash reports waiting to be sent (Options > Privacy > Send crash reports) are in <local_dir>\reports, a pair
// each: <kind>-<date>-<time>.dmp, a small dump with no memory but the stack pointers and no folder names, and .txt,
// a few facts and the last lines of every role's log as they were. telemetry.cpp scrubs the lines and sends the pair.
static const i32 REPORT_LOG_LINES = 200;

static Path diag_reports_dir() { return path_join(g_app.paths.local_dir, L"reports"); }

// The last `lines` lines of the file into out (at most cap - 1 bytes); their length. No heap: it runs in a crash.
static i32 diag_file_tail(const wchar_t *path, i32 lines, char *out, i32 cap)
{
    out[0] = 0;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);
    if (f == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER size = {}, at = {};
    GetFileSizeEx(f, &size);
    at.QuadPart = size.QuadPart > cap - 1 ? size.QuadPart - (cap - 1) : 0;
    SetFilePointerEx(f, at, 0, FILE_BEGIN);
    DWORD n = 0;
    if (!ReadFile(f, out, (DWORD)(cap - 1), &n, 0)) n = 0;
    CloseHandle(f);
    out[n] = 0;
    i32 start = 0, seen = 0;
    for (i32 i = (i32)n - 2; i >= 0; i--) // from the end, not counting a last newline
        if (out[i] == '\n' && ++seen == lines) {
            start = i + 1;
            break;
        }
    if (!start && at.QuadPart > 0) { // the first line read is cut
        char *nl = strchr(out, '\n');
        start = nl ? (i32)(nl + 1 - out) : (i32)n;
    }
    memmove(out, out + start, n - start + 1);
    return (i32)n - start;
}

// The last REPORT_LOG_LINES lines of the three roles' logs (main's, the recorder's, the export workers') into out, in
// time order: they share one clock (base.h), so their "[date time" stamps sort. A stamped line gets its role after the
// stamp ("[...] record ..."); a line with no stamp stays after the one before it. No heap: it runs in a crash.
static i32 diag_logs_tail(char *out, i32 cap)
{
    static const wchar_t *files[3] = {L"rekodr-native.log", L"record.log", L"export.log"};
    static const char *roles[3] = {"main", "record", "export"};
    static char tails[3][32 * 1024];
    const char *at[3], *stamp[3];
    for (i32 f = 0; f < 3; f++) {
        diag_file_tail(path_join(g_app.paths.local_dir, files[f]).s, REPORT_LOG_LINES, tails[f], sizeof tails[f]);
        at[f] = tails[f];
        stamp[f] = "";
    }
    i32 n = 0, lines = 0;
    out[0] = 0;
    for (;;) {
        // The file whose next line is the oldest
        i32 pick = -1;
        for (i32 f = 0; f < 3; f++) {
            if (!*at[f]) continue;
            if (at[f][0] == '[') stamp[f] = at[f];
            if (pick < 0 || strncmp(stamp[f], stamp[pick], 24) < 0) pick = f;
        }
        if (pick < 0) break;
        const char *line = at[pick], *end = strchr(line, '\n');
        end = end ? end + 1 : line + strlen(line);
        at[pick] = end;
        const char *close = line[0] == '[' ? strchr(line, ']') : 0;
        i32 head = close && close < end ? (i32)(close + 1 - line) : 0;
        i32 need = (i32)(end - line) + 8;
        if (n + need >= cap) { // full: drop the oldest line
            char *nl = strchr(out, '\n');
            if (!nl) break;
            i32 cut = (i32)(nl + 1 - out);
            memmove(out, out + cut, n - cut + 1);
            n -= cut;
            lines--;
            if (n + need >= cap) continue;
        }
        if (head) {
            memcpy(out + n, line, head);
            n += head;
            n += snprintf(out + n, cap - n, " %s", roles[pick]);
            line += head;
        }
        memcpy(out + n, line, end - line);
        n += (i32)(end - line);
        out[n] = 0;
        if (++lines > REPORT_LOG_LINES) {
            char *nl = strchr(out, '\n');
            i32 cut = nl ? (i32)(nl + 1 - out) : n;
            memmove(out, out + cut, n - cut + 1);
            n -= cut;
            lines--;
        }
    }
    return n;
}

// Writes a report pair for a crash (info) or a hang (info 0). The log is flushed first so its last lines are there.
static void diag_report(EXCEPTION_POINTERS *info, const wchar_t *kind)
{
    static char text[96 * 1024];
    Path dir = diag_reports_dir();
    CreateDirectoryW(dir.s, 0);
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf(name, 64, L"%s%s-%04d%02d%02d-%02d%02d%02d", g_diag_role, kind, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    Path base = path_join(dir, name);
    Path dmp = base, txt = base;
    wcscat_s(dmp.s, L".dmp");
    wcscat_s(txt.s, L".txt");
    HANDLE f = CreateFileW(dmp.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    if (f == INVALID_HANDLE_VALUE) return;
    MINIDUMP_EXCEPTION_INFORMATION mei = {GetCurrentThreadId(), info, FALSE};
    MINIDUMP_TYPE type = (MINIDUMP_TYPE)(MiniDumpNormal | MiniDumpFilterMemory | MiniDumpFilterModulePaths |
                                         MiniDumpWithUnloadedModules);
    bool ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f, type, info ? &mei : 0, 0, 0) != 0;
    CloseHandle(f);
    if (!ok) {
        DeleteFileW(dmp.s);
        return;
    }
    // Where: the module the crash was in and how far into it
    char where[96] = "";
    if (info) {
        void *pc = info->ExceptionRecord->ExceptionAddress;
        HMODULE mod = 0;
        wchar_t mpath[MAX_PATH] = L"";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)pc, &mod) && GetModuleFileNameW(mod, mpath, MAX_PATH)) {
            const wchar_t *slash = wcsrchr(mpath, L'\\');
            snprintf(where, sizeof where, "%ls+0x%llx", slash ? slash + 1 : mpath, (u64)((u8 *)pc - (u8 *)mod));
        }
    }
    FILETIME made, gone, kt, ut, now;
    GetProcessTimes(GetCurrentProcess(), &made, &gone, &kt, &ut);
    GetSystemTimeAsFileTime(&now);
    i64 up = (i64)((((u64)now.dwHighDateTime << 32 | now.dwLowDateTime) - ((u64)made.dwHighDateTime << 32 | made.dwLowDateTime)) / 10000000);
    log_flush();
    i32 n = snprintf(text, sizeof text, "kind %ls\ncode 0x%08x\nwhere %s\nuptime %lld\nlog\n", kind,
                     info ? (u32)info->ExceptionRecord->ExceptionCode : 0, where, up);
    n += diag_logs_tail(text + n, (i32)sizeof text - n);
    f = CreateFileW(txt.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    if (f == INVALID_HANDLE_VALUE) {
        DeleteFileW(dmp.s);
        return;
    }
    DWORD w = 0;
    WriteFile(f, text, (DWORD)n, &w, 0);
    CloseHandle(f);
}

// Suspends `thread` (of this process) just long enough to copy its registers and stack, then logs where it was.
static void diag_log_thread_stack(HANDLE thread)
{
    CONTEXT ctx = {};
    ctx.ContextFlags = CONTEXT_FULL;
    AcquireSRWLockExclusive(&g_diag.sym_lock); // the snapshot is shared with diag_log_stack
    bool got = false;
    if (SuspendThread(thread) != (DWORD)-1) {
        got = GetThreadContext(thread, &ctx) != 0;
        g_diag.snap_size = 0;
        if (got) { // the committed stack above rsp: one VirtualQuery region
            MEMORY_BASIC_INFORMATION mb = {};
            if (VirtualQuery((void *)ctx.Rsp, &mb, sizeof mb)) {
                u64 end = (u64)mb.BaseAddress + mb.RegionSize, size = end - ctx.Rsp;
                if (size > sizeof g_diag.snap) size = sizeof g_diag.snap;
                SIZE_T n = 0;
                if (ReadProcessMemory(GetCurrentProcess(), (void *)ctx.Rsp, g_diag.snap, (SIZE_T)size, &n)) {
                    g_diag.snap_base = ctx.Rsp;
                    g_diag.snap_size = (u32)n;
                }
            }
        }
        ResumeThread(thread);
    }
    ReleaseSRWLockExclusive(&g_diag.sym_lock);
    // Another walker could take the lock in between and clear the copy; then the walk reads live memory instead.
    if (got) diag_log_stack(thread, ctx, true);
    else log_line("  (couldn't read its registers: %lu)", GetLastError());
}

// The watchdog: if the main thread hasn't come round for 1 s while not idle, log where it is; at 15 s write a dump;
// at 5 minutes have main start a new copy and end this one (g_diag_restart). A second already reads as a freeze, and
// the stack walk is cheap. Recording goes on through a restart: the recorder is its own process, and the new main
// connects to it.
static const i64 DIAG_RESTART_MS = 5 * 60 * 1000;
enum DiagStep { DIAG_NONE, DIAG_STUCK, DIAG_DUMP, DIAG_RESTART, DIAG_BACK };
struct DiagWatch {
    bool stuck, dumped, restarted;
    i64  since; // the beat it got stuck after
};

// One look of the watchdog at `now`, with the main thread's last beat and whether it's idle: what to do.
static i32 diag_watch_step(DiagWatch *w, i64 now, i64 beat, bool waiting)
{
    i64 age = now - beat;
    bool busy = !waiting && age > 1000;
    if (busy && !w->stuck) {
        *w = {};
        w->stuck = true;
        w->since = beat;
        return DIAG_STUCK;
    }
    if (busy && !w->dumped && age > 15000) {
        w->dumped = true;
        return DIAG_DUMP;
    }
    if (busy && !w->restarted && age > DIAG_RESTART_MS) {
        w->restarted = true;
        return DIAG_RESTART;
    }
    if (!busy && w->stuck) {
        w->stuck = false;
        return DIAG_BACK;
    }
    return DIAG_NONE;
}

static DWORD WINAPI diag_watchdog(void *)
{
    DiagWatch w = {};
    for (;;) {
        Sleep(500);
        if (g_app.quitting) return 0;
        i64 beat = g_diag.beat_ms, age = diag_ms() - beat;
        switch (diag_watch_step(&w, diag_ms(), beat, g_diag.waiting != 0)) {
        case DIAG_STUCK:
            log_line("the main thread hasn't responded for %lld ms; it is at:", age);
            diag_log_thread_stack(g_diag.main_thread);
            break;
        case DIAG_DUMP: {
            log_line("still stuck after %lld ms, now at:", age);
            diag_log_thread_stack(g_diag.main_thread);
            Path dump = diag_dump(0, L"hang");
            log_line("dump: %ls", dump.s);
            diag_report(0, L"hang");
        } break;
        case DIAG_RESTART:
            if (!g_diag_restart) break;
            log_line("still stuck after %lld ms, now at:", age);
            diag_log_thread_stack(g_diag.main_thread);
            g_diag_restart();
            break;
        case DIAG_BACK:
            log_line("the main thread is responding again (stuck for %lld ms)", g_diag.beat_ms - w.since);
            break;
        }
    }
}

static void diag_watchdog_start()
{
    HANDLE t = CreateThread(0, 0, diag_watchdog, 0, 0, 0);
    if (t) {
        SetThreadDescription(t, L"" APP_NAME " watchdog");
        CloseHandle(t);
    }
}

// Parts of a frame, timed so a slow frame can say where its time went. A part is timed by a FRAME_PART("name")
// in its scope; the totals per name are kept for the frame and logged only when it was slow.
struct FramePartTotal { const char *name; i64 ticks; i32 calls; };
static FramePartTotal g_frame_parts[24];
static i32 g_frame_part_count;

static void frame_parts_reset() { g_frame_part_count = 0; }

static void frame_part_add(const char *name, i64 ticks)
{
    for (i32 i = 0; i < g_frame_part_count; i++)
        if (g_frame_parts[i].name == name || !strcmp(g_frame_parts[i].name, name)) {
            g_frame_parts[i].ticks += ticks;
            g_frame_parts[i].calls++;
            return;
        }
    if (g_frame_part_count < COUNT(g_frame_parts)) g_frame_parts[g_frame_part_count++] = {name, ticks, 1};
}

struct FramePartTimer {
    const char *name;
    i64         t0;
    FramePartTimer(const char *n) : name(n), t0(clock_qpc()) {}
    ~FramePartTimer() { frame_part_add(name, clock_qpc() - t0); }
};
#define FRAME_PART_CAT2(a, b) a##b
#define FRAME_PART_CAT(a, b) FRAME_PART_CAT2(a, b)
#define FRAME_PART(name) FramePartTimer FRAME_PART_CAT(frame_part_, __LINE__)(name)

// The timed parts of the frame just drawn, slowest first, as "player 310 ms (2), uploads 120 ms (14)".
static void frame_parts_text(char *out, i32 cap)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    FramePartTotal sorted[COUNT(g_frame_parts)];
    i32 n = g_frame_part_count;
    memcpy(sorted, g_frame_parts, n * sizeof sorted[0]);
    for (i32 i = 1; i < n; i++)
        for (i32 j = i; j > 0 && sorted[j].ticks > sorted[j - 1].ticks; j--) {
            FramePartTotal t = sorted[j];
            sorted[j] = sorted[j - 1];
            sorted[j - 1] = t;
        }
    out[0] = 0;
    for (i32 i = 0; i < n; i++) {
        size_t len = strlen(out);
        snprintf(out + len, cap - len, "%s%s %.0f ms (%d)", i ? ", " : "", sorted[i].name,
                 sorted[i].ticks * 1000.0 / f.QuadPart, sorted[i].calls);
    }
    if (!n) snprintf(out, cap, "none of the timed parts");
}

// A frame that took `took` ms on screen `screen`: over 200 ms in the normal log with where its time went, over 100 ms
// in the development log.
static void frame_time_log(u64 took, i32 screen)
{
    if (took > 200) {
        char parts[600];
        frame_parts_text(parts, sizeof parts);
        log_line("main: slow frame: %llu ms on screen %d; since the last frame: %s", took, screen, parts);
    } else if (took > 100) DEV_LOG("main: slow frame: %llu ms", took);
}

// Soak samples, in the development log only: every SOAK_MS one line with main's and the recorder's memory (working set
// and private bytes), the CPU time each used since the previous line (since it started, for the first line or a new
// recorder), their handle and thread counts, then the buffer's size and the free space on its drive. Days of normal
// use then show slow drift. The numbers are read on a pool thread; the buffer's are the ones the recorder reports
// every 30 s (REC_BUFFER).
static const u64 SOAK_MS = 5 * 60 * 1000;
static DWORD recorder_pid(); // record.cpp

struct SoakProc {
    DWORD pid;          // 0 = not running
    u64   working;      // bytes
    u64   priv;         // bytes
    u64   cpu;          // 100 ns units, kernel and user, since the process started
    u64   cpu_since;    // 100 ns units since the previous line
    u32   handles;
    u32   threads;
};

struct Soak {
    u64          asked_ms;     // when the last sample was asked for; 0 = the development log was off
    volatile LONG busy;        // a sample is being taken
    DWORD        pid[2];       // main, recorder: the pids of the previous line
    u64          cpu[2];       // and their CPU time then
    DWORD        rec_pid;      // what this sample reads, set before it is queued
    i64          buffer_bytes, free_bytes; // -1 = unknown
};
static Soak g_soak;

// The soak line for main and the recorder: "soak: main 412 MB working, 380 MB private, 12.3 s CPU, 1234 handles,
// 45 threads; recorder ...; buffer 45.21 GB, 120.30 GB free". A buffer_bytes under 0 (the recorder hasn't reported
// yet) is "buffer unknown".
static void soak_text(const SoakProc p[2], i64 buffer_bytes, i64 free_bytes, char *out, size_t cap)
{
    static const char *const names[] = {"main", "recorder"};
    i32 len = snprintf(out, cap, "soak:");
    for (i32 i = 0; i < 2 && len > 0 && (size_t)len < cap; i++) {
        if (!p[i].pid) len += snprintf(out + len, cap - len, " %s not running;", names[i]);
        else
            len += snprintf(out + len, cap - len, " %s %llu MB working, %llu MB private, %.1f s CPU, %u handles, %u threads;",
                            names[i], (unsigned long long)(p[i].working >> 20), (unsigned long long)(p[i].priv >> 20),
                            p[i].cpu_since / 1e7, p[i].handles, p[i].threads);
    }
    if (len <= 0 || (size_t)len >= cap) return;
    if (buffer_bytes < 0) snprintf(out + len, cap - len, " buffer unknown");
    else if (free_bytes >= 0)
        snprintf(out + len, cap - len, " buffer %.2f GB, %.2f GB free", buffer_bytes / 1e9, free_bytes / 1e9);
    else snprintf(out + len, cap - len, " buffer %.2f GB, free space unknown", buffer_bytes / 1e9);
}

// One process's numbers; false when it can't be opened (gone, or a pid now used by another program: the thread
// count's snapshot checks the name).
static bool soak_read(HANDLE h, SoakProc *p)
{
    PROCESS_MEMORY_COUNTERS_EX m = {sizeof m};
    if (!K32GetProcessMemoryInfo(h, (PROCESS_MEMORY_COUNTERS *)&m, sizeof m)) return false;
    p->working = m.WorkingSetSize;
    p->priv = m.PrivateUsage;
    FILETIME c, e, k, u;
    if (GetProcessTimes(h, &c, &e, &k, &u))
        p->cpu = ((u64)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((u64)u.dwHighDateTime << 32 | u.dwLowDateTime);
    DWORD n = 0;
    if (GetProcessHandleCount(h, &n)) p->handles = n;
    return true;
}

static DWORD WINAPI soak_work(void *)
{
    SoakProc p[2] = {};
    p[0].pid = GetCurrentProcessId();
    soak_read(GetCurrentProcess(), &p[0]);
    if (g_soak.rec_pid) {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, g_soak.rec_pid);
        if (h && soak_read(h, &p[1])) p[1].pid = g_soak.rec_pid;
        if (h) CloseHandle(h);
    }
    // Thread counts, from the process list; the recorder is the same exe as main
    wchar_t self[MAX_PATH];
    DWORD self_len = GetModuleFileNameW(0, self, MAX_PATH);
    const wchar_t *self_name = self_len ? wcsrchr(self, L'\\') : 0;
    self_name = self_name ? self_name + 1 : self;
    bool rec_seen = false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe = {sizeof pe};
        for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
            if (pe.th32ProcessID == p[0].pid) p[0].threads = pe.cntThreads;
            else if (p[1].pid && pe.th32ProcessID == p[1].pid && !_wcsicmp(pe.szExeFile, self_name)) {
                p[1].threads = pe.cntThreads;
                rec_seen = true;
            }
        }
        CloseHandle(snap);
        if (!rec_seen) p[1] = {};
    }
    for (i32 i = 0; i < 2; i++) {
        p[i].cpu_since = p[i].pid && p[i].pid == g_soak.pid[i] && p[i].cpu >= g_soak.cpu[i] ? p[i].cpu - g_soak.cpu[i] : p[i].cpu;
        g_soak.pid[i] = p[i].pid;
        g_soak.cpu[i] = p[i].cpu;
    }
    char line[512];
    soak_text(p, g_soak.buffer_bytes, g_soak.free_bytes, line, sizeof line);
    log_line("%s", line);
    InterlockedExchange(&g_soak.busy, 0);
    return 0;
}

// Main's once-a-second tick: a sample every SOAK_MS while the development log is on, the first SOAK_MS after it is.
static void soak_tick()
{
    if (!g_dev) {
        g_soak.asked_ms = 0;
        return;
    }
    u64 now = GetTickCount64();
    if (!g_soak.asked_ms) g_soak.asked_ms = now;
    if (now - g_soak.asked_ms < SOAK_MS || g_soak.busy) return;
    g_soak.asked_ms = now;
    g_soak.rec_pid = recorder_pid();
    g_soak.buffer_bytes = g_app.recorder.buffer_known ? g_app.recorder.buffer_bytes : -1;
    g_soak.free_bytes = g_app.recorder.buffer_known ? g_app.recorder.free_bytes : -1;
    InterlockedExchange(&g_soak.busy, 1);
    if (!QueueUserWorkItem(soak_work, 0, WT_EXECUTEDEFAULT)) InterlockedExchange(&g_soak.busy, 0);
}
