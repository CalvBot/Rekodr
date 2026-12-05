// The export worker: `rekodr.exe export`, a short-lived process for one trim, edit or share.
//
// Main starts it with the job on its stdin and reads its output on its stdout pipe: -progress lines
// ("out_time_us=", "speed=") and any other line as an error message, or for a raw job, the tool's stdout byte for
// byte (decoded frames or samples). Its exit code is the job's: 0 when done.
// A crash or a kill ends only that export, which fails cleanly in main. The worker runs below normal priority, so
// recording wins, and a queued job waits its turn: one queued export runs at a time across every Rekodr process
// (per REKODR_HOME). The worker's children are in its own job object, so killing the worker ends them too.
//
// The job, UTF-8 lines:
//   tool=<the program to run>
//   queue=<1: wait for the export turn, 0: run now>
//   raw=<1: the tool's stdout alone, its stderr dropped; 0: both, merged>
//   args=<its command line, without the program>

// Starts an export worker that runs `tool args`. The worker's output comes on p->out; wait for it with proc_wait.
static bool export_start(const wchar_t *tool, const wchar_t *args, bool queue, bool raw, Proc *p)
{
    wchar_t self[MAX_PATH];
    if (!GetModuleFileNameW(0, self, COUNT(self))) return false;
    if (!proc_start(self, L"export", PROC_STDIN | PROC_MERGE, p)) return false;
    // A command line holds at most 32767 characters, each up to 3 UTF-8 bytes
    i32 cap = 32768 * 3 + 2 * MAX_PATH * 3 + 64;
    char *job = (char *)malloc(cap);
    char tool8[MAX_PATH * 3];
    wide_to_utf8(tool, tool8, sizeof tool8);
    i32 n = snprintf(job, cap, "tool=%s\nqueue=%d\nraw=%d\nargs=", tool8, queue ? 1 : 0, raw ? 1 : 0);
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
    if (!export_start(tool, args, false, false, &p)) return -1;
    return proc_finish(p, timeout_ms, output, output_cap);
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

// The worker: reads the job, waits for its turn if it's queued, runs it and passes its output on.
static i32 export_work()
{
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS); // its children start below normal too
    i32 cap = 32768 * 3 + 2 * MAX_PATH * 3 + 64, n = 0;
    char *job = (char *)malloc(cap);
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    for (DWORD got = 0; n < cap - 1 && ReadFile(in, job + n, cap - 1 - n, &got, 0) && got; n += got) {}
    job[n] = 0;
    char *tool = 0, *args = 0;
    bool queue = false, raw = false;
    for (char *line = job; *line;) {
        char *end = strchr(line, '\n');
        if (end) *end = 0;
        if (starts_with(line, "tool=")) tool = line + 5;
        else if (starts_with(line, "queue=")) queue = line[6] == '1';
        else if (starts_with(line, "raw=")) raw = line[4] == '1';
        else if (starts_with(line, "args=")) args = line + 5;
        if (!end) break;
        line = end + 1;
    }
    if (!tool || !args) {
        export_say("the export job is incomplete");
        return -1;
    }

    // The turn is a mutex; Windows releases it when the worker ends, a kill included
    if (queue) {
        wchar_t name[64] = L"Local\\rekodr.export";
        if (u32 h = test_home_hash()) swprintf(name, COUNT(name), L"Local\\rekodr.export.%08x", h);
        HANDLE turn = CreateMutexW(0, FALSE, name);
        if (turn) WaitForSingleObject(turn, INFINITE);
    }

    proc_init();
    static wchar_t tool_w[MAX_PATH], args_w[32768];
    utf8_to_wide(tool, tool_w, COUNT(tool_w));
    utf8_to_wide(args, args_w, COUNT(args_w));
    free(job);
    Proc p;
    if (!proc_start(tool_w, args_w, raw ? PROC_STDOUT : PROC_MERGE, &p)) {
        char t8[MAX_PATH * 3];
        wide_to_utf8(tool_w, t8, sizeof t8);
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
    return code;
}

// `rekodr.exe export`: true if `command` is it, with the worker's exit code in `code`.
static bool export_command(const char *command, i32 *code)
{
    if (strcmp(command, "export")) return false;
    *code = export_work();
    return true;
}
