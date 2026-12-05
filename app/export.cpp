// The export worker: `rekodr.exe export`, a short-lived process for one trim, edit or share.
//
// Main starts it with the job on its stdin and reads its output on its stdout pipe: -progress lines
// ("out_time_us=", "speed=") and any other line as an error message, or for a raw job, the tool's stdout byte for
// byte (decoded frames or samples). Its exit code is the job's: 0 when done.
// A crash or a kill ends only that export, which fails cleanly in main. The worker runs below normal priority (idle
// for background scans), so recording wins, and a queued job waits its turn: one queued export runs at a time across
// every Rekodr process (per REKODR_HOME). The worker's children are in its own job object, so killing the worker ends
// them too.
//
// The job, UTF-8 lines:
//   tool=<the program to run>
//   flags=<ExportFlags>
//   args=<its command line, without the program>

#pragma comment(lib, "pdh.lib")

// The GPUs' video encoders are busy (recording, mostly) from this much use, in percent: a re-encode is made on the
// CPU then, so recording wins.
static const f64 EXPORT_GPU_BUSY = 50;

enum ExportFlags : u32 {
    EXPORT_QUEUE = 1, // wait for the export turn
    EXPORT_RAW   = 2, // the tool's stdout alone, byte for byte, its stderr dropped; else both, merged
    EXPORT_IDLE  = 4, // idle priority rather than below normal: a scan in the background
};

// Starts an export worker that runs `tool args`. The worker's output comes on p->out; wait for it with proc_wait.
static bool export_start(const wchar_t *tool, const wchar_t *args, u32 flags, Proc *p)
{
    wchar_t self[MAX_PATH];
    if (!GetModuleFileNameW(0, self, COUNT(self))) return false;
    if (!proc_start(self, L"export", PROC_STDIN | PROC_MERGE, p)) return false;
    // A command line holds at most 32767 characters, each up to 3 UTF-8 bytes
    i32 cap = 32768 * 3 + 2 * MAX_PATH * 3 + 64;
    char *job = (char *)malloc(cap);
    char tool8[MAX_PATH * 3];
    wide_to_utf8(tool, tool8, sizeof tool8);
    i32 n = snprintf(job, cap, "tool=%s\nflags=%u\nargs=", tool8, flags);
    wide_to_utf8(args, job + n, cap - n - 1);
    n += (i32)strlen(job + n);
    job[n++] = '\n';
    DWORD wrote = 0;
    bool ok = WriteFile(p->in, job, (DWORD)n, &wrote, 0) && wrote == (DWORD)n;
    free(job);
    proc_close_stdin(p);
    if (!ok) {
        proc_kill(p);
        proc_close(p);
        return false;
    }
    return true;
}

// proc_run in an export worker, without waiting for the export turn: a probe, a thumbnail or a stream copy. The
// worker's own errors come in `output` as the tool's would.
static i32 export_run(const wchar_t *tool, const wchar_t *args, u32 timeout_ms, char *output, i32 output_cap)
{
    if (output && output_cap) output[0] = 0;
    Proc p;
    if (!export_start(tool, args, 0, &p)) return -1;
    return proc_finish(p, timeout_ms, output, output_cap);
}

// How busy the GPUs' video encoders are, in percent: the busiest encoder engine's use by every process together,
// over a quarter second, from Windows' GPU Engine counters. 0 when the counters can't be read.
static f64 gpu_encode_load()
{
    PDH_HQUERY q;
    if (PdhOpenQueryW(0, 0, &q) != ERROR_SUCCESS) return 0;
    PDH_HCOUNTER c;
    f64 busiest = 0;
    if (PdhAddEnglishCounterW(q, L"\\GPU Engine(*engtype_VideoEncode)\\Utilization Percentage", 0, &c) ==
            ERROR_SUCCESS &&
        PdhCollectQueryData(q) == ERROR_SUCCESS) {
        Sleep(250);
        DWORD size = 0, count = 0;
        PdhCollectQueryData(q);
        if (PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &size, &count, 0) == PDH_MORE_DATA && size) {
            PDH_FMT_COUNTERVALUE_ITEM_W *items = (PDH_FMT_COUNTERVALUE_ITEM_W *)malloc(size);
            if (PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &size, &count, items) == ERROR_SUCCESS) {
                // An instance is one process on one engine, "pid_<n>_luid_<adapter>_phys_<n>_eng_<n>_engtype_...":
                // an engine's use is the sum over the instances sharing the part from "luid_"
                const wchar_t *engines[32];
                f64 use[32];
                i32 n = 0;
                for (DWORD i = 0; i < count; i++) {
                    if (items[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA) continue;
                    const wchar_t *key = wcsstr(items[i].szName, L"luid_");
                    if (!key) continue;
                    i32 e = 0;
                    while (e < n && wcscmp(engines[e], key)) e++;
                    if (e == n) {
                        if (n == COUNT(engines)) continue;
                        engines[n] = key, use[n++] = 0;
                    }
                    use[e] += items[i].FmtValue.doubleValue;
                }
                for (i32 e = 0; e < n; e++)
                    if (use[e] > busiest) busiest = use[e];
            }
            free(items);
        }
    }
    PdhCloseQuery(q);
    return busiest > 100 ? 100 : busiest;
}

// One line to main, on stdout.
static void export_say(const char *fmt, ...)
{
    char line[1024];
    va_list args;
    va_start(args, fmt);
    i32 n = vsnprintf(line, sizeof line - 1, fmt, args);
    va_end(args);
    if (n < 0) return;
    if (n > (i32)sizeof line - 2) n = (i32)sizeof line - 2;
    line[n++] = '\n';
    DWORD wrote;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, (DWORD)n, &wrote, 0);
}

// The workers' log: export.log in the local folder, beside main's, every worker appending. A line starts with
// "export <worker's process id>", which is the job's id. Past 10 MB it starts again; the previous one is kept as
// export.old.log.
static void export_log_init()
{
    Path dir = g_app.paths.local_dir;
    SHCreateDirectoryExW(0, dir.s, 0);
    Path log = path_join(dir, L"export.log");
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(log.s, GetFileExInfoStandard, &fa) && (fa.nFileSizeHigh || fa.nFileSizeLow > 10u << 20))
        MoveFileExW(log.s, path_join(dir, L"export.old.log").s, MOVEFILE_REPLACE_EXISTING);
    wcscpy_s(g_log_path, log.s);
}

// A crash in the worker: export-crash-*.dmp beside main's, a report pair, and the export fails in main.
static LONG WINAPI export_on_crash(EXCEPTION_POINTERS *info)
{
    u32 code = (u32)info->ExceptionRecord->ExceptionCode;
    log_line("export %lu crashed (0x%08x at %p)", GetCurrentProcessId(), code, info->ExceptionRecord->ExceptionAddress);
    Path dump = diag_dump(info, L"crash");
    log_line("dump: %ls", dump.s);
    if (code != EXCEPTION_STACK_OVERFLOW) {
        diag_init(); // symbols load only now: a worker starts often and rarely crashes
        log_line("it was at:");
        diag_log_stack(GetCurrentThread(), *info->ContextRecord, false);
    }
    log_flush();
    diag_report(info, L"crash");
    log_flush();
    return EXCEPTION_EXECUTE_HANDLER;
}

// The worker: reads the job, waits for its turn if it's queued, runs it and passes its output on.
static i32 export_work()
{
    // A crash ends the worker quietly, with no Windows dialog; main fails the export. Its children inherit this.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    g_diag_role = L"export-";
    g_app.paths.local_dir = local_dir_from_env();
    export_log_init();
    SetUnhandledExceptionFilter(export_on_crash);
    DWORD id = GetCurrentProcessId();
    i32 cap = 32768 * 3 + 2 * MAX_PATH * 3 + 64, n = 0;
    char *job = (char *)malloc(cap);
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    for (DWORD got = 0; n < cap - 1 && ReadFile(in, job + n, cap - 1 - n, &got, 0) && got; n += got) {}
    job[n] = 0;
    char *tool = 0, *args = 0;
    u32 flags = 0;
    for (char *line = job; *line;) {
        char *end = strchr(line, '\n');
        if (end) *end = 0;
        if (starts_with(line, "tool=")) tool = line + 5;
        else if (starts_with(line, "flags=")) flags = strtoul(line + 6, 0, 10);
        else if (starts_with(line, "args=")) args = line + 5;
        if (!end) break;
        line = end + 1;
    }
    if (!tool || !args) {
        log_line("export %lu: the job is incomplete", id);
        export_say("the export job is incomplete");
        return -1;
    }
    char name[64];
    const char *slash = strrchr(tool, '\\');
    str_set(name, slash ? slash + 1 : tool);
    bool raw = flags & EXPORT_RAW;
    // Its children start at its priority too
    SetPriorityClass(GetCurrentProcess(), flags & EXPORT_IDLE ? IDLE_PRIORITY_CLASS : BELOW_NORMAL_PRIORITY_CLASS);

    // The turn is a mutex; Windows releases it when the worker ends, a kill included
    u64 asked = GetTickCount64();
    if (flags & EXPORT_QUEUE) {
        wchar_t turn_name[64] = L"Local\\rekodr.export";
        if (u32 h = test_home_hash()) swprintf(turn_name, COUNT(turn_name), L"Local\\rekodr.export.%08x", h);
        HANDLE turn = CreateMutexW(0, FALSE, turn_name);
        if (turn) WaitForSingleObject(turn, INFINITE);
    }
    u64 started = GetTickCount64();
    log_line("export %lu: %s, flags %u, waited %llu ms for the turn", id, name, flags, started - asked);

    proc_init();
    static wchar_t tool_w[MAX_PATH], args_w[32768];
    utf8_to_wide(tool, tool_w, COUNT(tool_w));
    utf8_to_wide(args, args_w, COUNT(args_w));
    free(job);
    Proc p;
    if (!proc_start(tool_w, args_w, raw ? PROC_STDOUT : PROC_MERGE, &p)) {
        char t8[MAX_PATH * 3];
        wide_to_utf8(tool_w, t8, sizeof t8);
        log_line("export %lu: couldn't start %s", id, t8);
        if (!raw) export_say("couldn't start %s", t8);
        return -1;
    }
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    char buf[4096];
    for (DWORD got = 0; ReadFile(p.out, buf, sizeof buf, &got, 0) && got;) {
        DWORD wrote;
        WriteFile(out, buf, got, &wrote, 0);
    }
    i32 code = proc_wait(&p, INFINITE);
    proc_close(&p);
    log_line("export %lu: %s ended with %d after %llu ms", id, name, code, GetTickCount64() - started);
    return code;
}

// `rekodr.exe export`: true if `command` is it, with the worker's exit code in `code`.
static bool export_command(const char *command, i32 *code)
{
    if (strcmp(command, "export")) return false;
    *code = export_work();
    return true;
}
