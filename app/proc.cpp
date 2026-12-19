// Child processes (Rekodr's own roles, plugins) and worker threads.
//
// Every child goes into one job object that kills it when Rekodr exits for any reason, so nothing keeps
// recording unsupervised. Children start without a console window. Any of stdin, stdout and stderr can be a pipe;
// the rest go to NUL. PROC_MERGE sends stderr down the stdout pipe, so one reader sees all output and can't
// deadlock on the other pipe filling up.

enum ProcFlags : u32 {
    PROC_STDIN  = 1,
    PROC_STDOUT = 2,
    PROC_STDERR = 4,
    PROC_MERGE  = 8, // stderr into the stdout pipe (implies PROC_STDOUT)
};

struct Proc {
    HANDLE process;
    DWORD  pid;
    HANDLE in;  // write end of the child's stdin, or 0
    HANDLE out; // read end of the child's stdout, or 0
    HANDLE err; // read end of the child's stderr, or 0
};

static HANDLE g_job;

static void proc_init()
{
    g_job = CreateJobObjectW(0, 0);
    CHECK(g_job, "CreateJobObject failed (%d)", (int)GetLastError());
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info = {};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &info, sizeof info);
}

// Appends one argument to a command line, quoted the way CommandLineToArgvW (and ffmpeg) reads it back.
static void cmd_arg(wchar_t *cmd, i32 cap, const wchar_t *arg)
{
    size_t n = wcslen(cmd);
    auto put = [&](wchar_t c) { if (n + 1 < (size_t)cap) { cmd[n++] = c; cmd[n] = 0; } };
    if (n) put(L' ');
    bool quote = !*arg || wcspbrk(arg, L" \t\"");
    if (!quote) {
        for (const wchar_t *c = arg; *c; c++) put(*c);
        return;
    }
    put(L'"');
    for (const wchar_t *c = arg;; c++) {
        i32 slashes = 0;
        while (*c == L'\\') { slashes++; c++; }
        if (!*c) { for (i32 i = 0; i < slashes * 2; i++) put(L'\\'); break; }
        if (*c == L'"') { for (i32 i = 0; i < slashes * 2 + 1; i++) put(L'\\'); }
        else { for (i32 i = 0; i < slashes; i++) put(L'\\'); }
        put(*c);
    }
    put(L'"');
}

// The UTF-8 version, for arguments built with snprintf.
static void cmd_arg8(wchar_t *cmd, i32 cap, const char *arg)
{
    wchar_t w[2048];
    utf8_to_wide(arg, w, COUNT(w));
    cmd_arg(cmd, cap, w);
}

// Starts `exe` with the command line `args` (arguments only; the exe is put first). Returns false and logs if it
// couldn't start.
static bool proc_start(const wchar_t *exe, const wchar_t *args, u32 flags, Proc *p)
{
    *p = {};
    if (flags & PROC_MERGE) flags |= PROC_STDOUT;
    SECURITY_ATTRIBUTES sa = {sizeof sa, 0, TRUE};
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, 0, 0);
    HANDLE in_r = nul, out_w = nul, err_w = nul;
    if (flags & PROC_STDIN) {
        CreatePipe(&in_r, &p->in, &sa, 1 << 20);
        SetHandleInformation(p->in, HANDLE_FLAG_INHERIT, 0);
    }
    if (flags & PROC_STDOUT) {
        CreatePipe(&p->out, &out_w, &sa, 1 << 16);
        SetHandleInformation(p->out, HANDLE_FLAG_INHERIT, 0);
    }
    if (flags & PROC_MERGE) {
        err_w = out_w;
    } else if (flags & PROC_STDERR) {
        CreatePipe(&p->err, &err_w, &sa, 1 << 16);
        SetHandleInformation(p->err, HANDLE_FLAG_INHERIT, 0);
    }

    static wchar_t cmd[32768];
    static SRWLOCK cmd_lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&cmd_lock);
    cmd[0] = 0;
    cmd_arg(cmd, COUNT(cmd), exe);
    if (args && *args) { wcsncat_s(cmd, COUNT(cmd), L" ", _TRUNCATE); wcsncat_s(cmd, COUNT(cmd), args, _TRUNCATE); }

    // Only the three std handles are inherited, so two children started at once can't hold each other's pipes.
    HANDLE inherit[3];
    i32 inherit_count = 0;
    HANDLE std3[3] = {in_r, out_w, err_w};
    for (HANDLE h : std3) {
        bool seen = false;
        for (i32 i = 0; i < inherit_count; i++) seen |= inherit[i] == h;
        if (!seen) inherit[inherit_count++] = h;
    }
    // The child starts in the job, so no moment exists in which Rekodr's end could leave it running outside it
    i32 attr_count = g_job ? 2 : 1;
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(0, attr_count, 0, &attr_size);
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, attr_size);
    InitializeProcThreadAttributeList(attrs, attr_count, 0, &attr_size);
    UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, inherit_count * sizeof(HANDLE), 0, 0);
    if (g_job) UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &g_job, sizeof g_job, 0, 0);

    STARTUPINFOEXW si = {};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in_r;
    si.StartupInfo.hStdOutput = out_w;
    si.StartupInfo.hStdError = err_w;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(0, cmd, 0, 0, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, 0, 0,
                             &si.StartupInfo, &pi);
    DWORD error = GetLastError();
    ReleaseSRWLockExclusive(&cmd_lock);
    DeleteProcThreadAttributeList(attrs);
    HeapFree(GetProcessHeap(), 0, attrs);

    if (in_r != nul) CloseHandle(in_r);
    if (out_w != nul) CloseHandle(out_w);
    if (err_w != nul && err_w != out_w) CloseHandle(err_w);
    CloseHandle(nul);

    if (!ok) {
        char exe8[MAX_PATH * 3];
        wide_to_utf8(exe, exe8, sizeof exe8);
        log_line("couldn't start %s (%d)", exe8, (int)error);
        if (p->in) CloseHandle(p->in);
        if (p->out) CloseHandle(p->out);
        if (p->err) CloseHandle(p->err);
        *p = {};
        return false;
    }
    CloseHandle(pi.hThread);
    p->process = pi.hProcess;
    p->pid = pi.dwProcessId;
    return true;
}

// Closes the child's stdin, which tells ffmpeg reading from a pipe that the input has ended.
static void proc_close_stdin(Proc *p)
{
    if (p->in) { CloseHandle(p->in); p->in = 0; }
}

// Waits up to `ms` for the child to exit. Returns its exit code, or -1 if it's still running.
static i32 proc_wait(Proc *p, u32 ms)
{
    if (!p->process) return -1;
    if (WaitForSingleObject(p->process, ms) != WAIT_OBJECT_0) return -1;
    DWORD code = 0;
    GetExitCodeProcess(p->process, &code);
    return (i32)code;
}

// Ends the child and waits for it to be gone, so the files it had open are let go before the caller goes on.
static void proc_kill(Proc *p)
{
    if (!p->process) return;
    TerminateProcess(p->process, 1);
    WaitForSingleObject(p->process, 5000);
}

// Closes every handle. The child keeps running if it hasn't exited (the job still ends it when Rekodr exits).
static void proc_close(Proc *p)
{
    proc_close_stdin(p);
    if (p->out) CloseHandle(p->out);
    if (p->err) CloseHandle(p->err);
    if (p->process) CloseHandle(p->process);
    *p = {};
}

// Reads one line (without the line ending) from a pipe, a byte at a time so nothing past the line is consumed.
// ffmpeg ends progress lines with \r, so \r also ends a line. Returns false at the end of the output.
static bool pipe_read_line(HANDLE pipe, char *line, i32 cap)
{
    i32 n = 0;
    for (;;) {
        char c;
        DWORD got = 0;
        if (!ReadFile(pipe, &c, 1, &got, 0) || got == 0) {
            line[n] = 0;
            return n > 0;
        }
        if (c == '\n' || c == '\r') {
            if (n == 0) continue; // the \n after a \r, or a blank line
            line[n] = 0;
            return true;
        }
        if (n + 1 < cap) line[n++] = c;
    }
}

// Waits for a started child to end, then closes it, and returns its exit code (-1 if it took longer than
// `timeout_ms`, in which case it's killed). What comes on its stdout pipe, if it has one, goes into `output` (cut to
// fit) if that isn't null.
static i32 proc_finish(Proc &p, u32 timeout_ms, char *output, i32 output_cap)
{
    if (output && output_cap) output[0] = 0;
    i32 n = 0;
    u64 deadline = GetTickCount64() + timeout_ms;
    if (p.out) {
        // Read until the pipe ends; a reader thread isn't needed because the timeout is checked between reads
        // and a stuck child is killed, which ends the pipe.
        for (;;) {
            DWORD avail = 0;
            if (!PeekNamedPipe(p.out, 0, 0, 0, &avail, 0)) break; // ended
            if (avail == 0) {
                if (GetTickCount64() > deadline) { proc_kill(&p); break; }
                if (proc_wait(&p, 0) >= 0) {
                    if (!PeekNamedPipe(p.out, 0, 0, 0, &avail, 0) || avail == 0) break;
                } else {
                    Sleep(5);
                    continue;
                }
            }
            char buf[4096];
            DWORD got = 0;
            if (!ReadFile(p.out, buf, avail < sizeof buf ? avail : sizeof buf, &got, 0) || got == 0) break;
            i32 keep = !output ? 0 : (i32)got < output_cap - 1 - n ? (i32)got : output_cap - 1 - n;
            if (keep > 0) { memcpy(output + n, buf, keep); n += keep; output[n] = 0; }
        }
    }
    u64 now = GetTickCount64();
    i32 code = proc_wait(&p, now < deadline ? (u32)(deadline - now) : 0);
    if (code < 0) proc_kill(&p);
    proc_close(&p);
    return code;
}

// Runs a child to the end and returns its exit code (-1 if it couldn't start or took longer than `timeout_ms`, in
// which case it's killed). Its stdout and stderr together go into `output` (cut to fit) if that isn't null.
static i32 proc_run(const wchar_t *exe, const wchar_t *args, u32 timeout_ms, char *output, i32 output_cap)
{
    if (output && output_cap) output[0] = 0;
    Proc p;
    if (!proc_start(exe, args, output ? PROC_MERGE : 0, &p)) return -1;
    return proc_finish(p, timeout_ms, output, output_cap);
}

// ---------------------------------------------------------------------------------------------------------------
// Worker threads

static HANDLE thread_start(DWORD (WINAPI *fn)(void *), void *arg)
{
    HANDLE t = CreateThread(0, 0, fn, arg, 0, 0);
    CHECK(t, "CreateThread failed (%d)", (int)GetLastError());
    return t;
}

struct ProcEntry {
    u32            pid, parent;
    const wchar_t *exe; // the file name, "" for the idle process
    bool           here; // in this Windows session; true for every one when this one's number can't be read
};

// Calls `f(entry)` for each process running on the PC, until it returns false. One NtQuerySystemInformation into
// a buffer kept for the next look (a Toolhelp snapshot of the same takes about four times as long, and the audio
// watcher and the markers' worker look every second or two). One thread at a time: `f` mustn't call it again.
static SRWLOCK g_procs_lock = SRWLOCK_INIT;

template <typename F> static void process_each_on_pc(F f)
{
    typedef LONG(NTAPI * QueryFn)(ULONG, void *, ULONG, ULONG *);
    static QueryFn query =
        (QueryFn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
    static u8 *buf;
    static ULONG cap;
    const ULONG PROCESS_INFORMATION = 5; // SystemProcessInformation
    const LONG LENGTH_MISMATCH = (LONG)0xC0000004;
    static DWORD session;
    static const bool session_known = ProcessIdToSessionId(GetCurrentProcessId(), &session) != 0;
    if (!query) return;
    AcquireSRWLockExclusive(&g_procs_lock);
    ULONG got = 0;
    LONG st = LENGTH_MISMATCH;
    for (i32 i = 0; i < 4; i++) {
        if (buf) st = query(PROCESS_INFORMATION, buf, cap, &got);
        if (st != LENGTH_MISMATCH) break;
        ULONG want = (got > cap ? got : cap) + (256 << 10); // room for the processes started meanwhile
        u8 *more = (u8 *)realloc(buf, want);
        if (!more) break;
        buf = more, cap = want;
    }
    // Each SYSTEM_PROCESS_INFORMATION (x64): the next one's offset at 0, the image name (a UNICODE_STRING: its
    // length in bytes at 56, its characters at 64), the process's id at 80, its parent's at 88 and its Windows
    // session at 100
    for (u8 *p = buf; st >= 0;) {
        const wchar_t *name = *(const wchar_t **)(p + 64);
        wchar_t exe[MAX_PATH];
        u32 n = name ? *(u16 *)(p + 56) / 2 : 0;
        if (n >= MAX_PATH) n = MAX_PATH - 1;
        if (n) memcpy(exe, name, n * 2);
        exe[n] = 0;
        ProcEntry e = {(u32)(uintptr_t)*(HANDLE *)(p + 80), (u32)(uintptr_t)*(HANDLE *)(p + 88), exe,
                       !session_known || *(ULONG *)(p + 100) == session};
        ULONG next = *(ULONG *)p;
        if (!f(e) || !next) break;
        p += next;
    }
    ReleaseSRWLockExclusive(&g_procs_lock);
}

// process_each_on_pc for this Windows session's processes only. Another account signed in at once has a session of its
// own, and what runs there is never recorded, marked, counted as played or ended.
template <typename F> static void process_each(F f)
{
    process_each_on_pc([&](const ProcEntry &e) { return !e.here || f(e); });
}

// The id of a running process named `exe_name` (case ignored), 0 if none runs.
static DWORD process_find(const wchar_t *exe_name)
{
    DWORD pid = 0;
    process_each([&](const ProcEntry &e) {
        if (!_wcsicmp(e.exe, exe_name)) pid = e.pid;
        return !pid;
    });
    return pid;
}

// The id of the process that started process `pid`, 0 if `pid` doesn't run. That one may be gone, and its id
// taken by another since.
static u32 process_parent(u32 pid)
{
    u32 parent = 0;
    process_each([&](const ProcEntry &e) {
        if (e.pid == pid) parent = e.parent;
        return e.pid != pid;
    });
    return parent;
}

// ShellExecute's "open" on a thread of its own, so a click never waits on Explorer or the shell, which can take
// seconds. `make_dir` makes the folder `file` first. A failure is logged.
struct ShellOpen { wchar_t file[MAX_PATH * 2], args[MAX_PATH * 2]; bool make_dir, asked; };

static DWORD WINAPI shell_open_thread(void *arg)
{
    ShellOpen *o = (ShellOpen *)arg;
    CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (o->make_dir) CreateDirectoryW(o->file, 0);
    INT_PTR r = shell_execute(o->file, o->args[0] ? o->args : 0, 0, SW_SHOWNORMAL, o->asked);
    if (r <= 32) log_line("couldn't open %ls (%d)", o->file, (int)r);
    CoUninitialize();
    free(o);
    return 0;
}

// `asked`: it goes on with something the user started (shell_execute)
static void shell_open(const wchar_t *file, const wchar_t *args = 0, bool make_dir = false, bool asked = false)
{
    ShellOpen *o = (ShellOpen *)calloc(1, sizeof(ShellOpen));
    if (!o) return;
    wcsncpy_s(o->file, file, _TRUNCATE);
    if (args) wcsncpy_s(o->args, args, _TRUNCATE);
    o->make_dir = make_dir;
    o->asked = asked;
    HANDLE t = CreateThread(0, 0, shell_open_thread, o, 0, 0);
    if (t) CloseHandle(t);
    else free(o);
}
