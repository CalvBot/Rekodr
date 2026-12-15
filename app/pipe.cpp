// The pipe: a local two-way connection for programs that drive Rekodr and show its state, such as the Stream
// Deck plugin (streamdeck\). It is a named pipe, \\.\pipe\rekodr, so nothing listens on a network port and only
// programs on this PC can reach it.
//
// A client sends commands, one per line, the same ones `rekodr.exe <command>` takes ("save 30s", "toggle",
// "open"), plus "hello <name>" to say what it is (Options > Integrations shows who is connected) and "save <from> <to>", an exact stretch in Unix seconds (with an optional fraction) that lifelog's voice
// commands use. Rekodr sends lines of JSON:
//   {"type":"state","paused":false,"recording":true,"game":"Overwatch","oldest_us":...,"saving":0,"error":"",
//    "strain":false,"backup":"ok","accent":"#00897b","exe":"C:\\...\\rekodr.exe"}
//       when a client connects and whenever any of it changes. oldest_us is the oldest footage in the buffer
//       (0 = none), so a client can show how much the buffer holds; accent is the app's accent colour, for keys
//       drawn to match; exe is this rekodr.exe, so a client can start it while Rekodr isn't running.
//   {"type":"saved","ok":true,"kind":"clip","file":"C:\\...\\Overwatch 2026-11-16 21-04-10.mp4",
//    "from_us":...,"to_us":...,"trimmed":false}
//   {"type":"saved","ok":false,"kind":"clip","error":"..."}
//       when a save finishes, or when a range can't be saved at all. kind is clip, session, keep or share. A clip's
//       line says the range it saved (us since 1970), so a client can match it to what it asked for; trimmed means
//       the buffer didn't reach back to the start asked for.
//
// The recorder (record.cpp) serves it, so it is there while main is down. One thread waits for clients and each
// client has a thread reading its commands, which go to the recorder's thread as EV_COMMAND events; the recorder
// hands them to main while main is up (record.cpp rr_run). Main makes the state and saved lines and sends them to
// the recorder ("out"), which writes them to the clients; while main is down the recorder makes its own. Lines are
// written under the lock; a client that doesn't read is dropped rather than waited for.

struct PipeServer {
    SRWLOCK lock;        // clients and state
    HANDLE  clients[8];  // 0 = free
    char    names[8][32]; // what each client said it is ("streamdeck"); "" = it hasn't
    HANDLE  stop;        // set when Rekodr quits
    HANDLE  thread;      // the accepting thread (the recorder's; main has none)
    HANDLE  write_done;  // for overlapped writes (one at a time, under the lock)
    wchar_t name[64];
    char    state[2048]; // the last state line, sent to each client as it connects (main: sent to the recorder)
    volatile LONG seen_keys, seen_all; // main: the clients the recorder last told of, Stream Deck and all
};
static PipeServer g_pipe;

// Call with the lock held. A client that has gone, or can't take the line within a quarter of a second, is
// disconnected (its reading thread then closes it).
static void pipe_write(HANDLE h, const char *text)
{
    OVERLAPPED ov = {};
    ov.hEvent = g_pipe.write_done;
    ResetEvent(ov.hEvent);
    DWORD n = 0;
    if (WriteFile(h, text, (DWORD)strlen(text), &n, &ov)) return;
    if (GetLastError() == ERROR_IO_PENDING) { // only a write under way is waited for: a failed one never ends
        if (WaitForSingleObject(ov.hEvent, 250) == WAIT_OBJECT_0) return;
        CancelIoEx(h, &ov);
        GetOverlappedResult(h, &ov, &n, TRUE);
    }
    DisconnectNamedPipe(h);
}

static bool recorder_pipe_out(const char *line); // record.cpp

// Sends one line (ending in \n) to every client: from the recorder straight, from main through the recorder. A state
// line goes only when it differs from the last one.
static void pipe_send(const char *line)
{
    static const char STATE[] = "{\"type\":\"state\"";
    bool state = !strncmp(line, STATE, sizeof STATE - 1);
    AcquireSRWLockExclusive(&g_pipe.lock);
    if (state && !strcmp(line, g_pipe.state)) {
        ReleaseSRWLockExclusive(&g_pipe.lock);
        return;
    }
    bool sent = true;
    if (g_pipe.thread) {
        for (i32 i = 0; i < COUNT(g_pipe.clients); i++)
            if (g_pipe.clients[i]) pipe_write(g_pipe.clients[i], line);
    } else {
        sent = recorder_pipe_out(line);
    }
    if (state && sent) str_set(g_pipe.state, line);
    ReleaseSRWLockExclusive(&g_pipe.lock);
}

// Main: the recorder connected again, so the state goes to it again
static void pipe_state_resend()
{
    AcquireSRWLockExclusive(&g_pipe.lock);
    g_pipe.state[0] = 0;
    ReleaseSRWLockExclusive(&g_pipe.lock);
}

static const char *backup_state_name(); // backup.cpp

// Sends the state if it has changed since it was last sent: main's, once a second and after every command and
// event; the recorder's own while main is down. strain: the PC can't keep up while recording; backup: off, waiting,
// running, ok or failed.
static void pipe_publish()
{
    const Recorder &r = g_app.recorder;
    char name[128] = "", game[256], error[600], exe[MAX_PATH * 3], exe_json[MAX_PATH * 6], line[2048];
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(0, self, MAX_PATH);
    WideCharToMultiByte(CP_UTF8, 0, self, -1, exe, sizeof exe, 0, 0);
    json_escape(exe, exe_json, sizeof exe_json);
    if (g_app.audio.game.s[0]) audio_display_name(g_app.config, g_app.audio.game.s, name, sizeof name);
    json_escape(name, game, sizeof game);
    json_escape(r.last_error.s, error, sizeof error);
    snprintf(line, sizeof line,
             "{\"type\":\"state\",\"paused\":%s,\"recording\":%s,\"game\":\"%s\",\"oldest_us\":%lld,\"saving\":%d,"
             "\"error\":\"%s\",\"strain\":%s,\"backup\":\"%s\",\"accent\":\"#%06x\",\"exe\":\"%s\"}\n",
             r.paused ? "true" : "false", r.recording ? "true" : "false", game, r.oldest_us,
             g_app.saving.jobs_running, error, r.strain.s[0] && r.recording ? "true" : "false", backup_state_name(),
             g_app.config.accent & 0xffffff, exe_json);
    pipe_send(line);
}

// A save kind's name in the pipe's "saved" lines; 0 for one that isn't a saved file (a link's copy, a render).
static const char *pipe_kind_name(SaveKind kind)
{
    switch (kind) {
    case SAVE_CLIP: return "clip";
    case SAVE_SESSION: return "session";
    case SAVE_KEEP: return "keep";
    case SAVE_SHARE: return "share";
    case SAVE_LINK:
    case SAVE_RENDER: return 0;
    }
    return 0;
}

// A save has finished (main's thread, or the recorder's for its own saves).
// v is the job, or 0 for a clip that failed before it was queued.
static void pipe_saved(SaveKind kind, bool ok, const char *file_or_error, const SaveJobView *v = 0)
{
    const char *name = pipe_kind_name(kind);
    if (!name) return;
    char text[1100], range[128] = "", line[1400];
    json_escape(file_or_error, text, sizeof text);
    if (kind == SAVE_CLIP && v)
        snprintf(range, sizeof range, ",\"from_us\":%lld,\"to_us\":%lld,\"trimmed\":%s", v->from_us, v->to_us,
                 v->trimmed ? "true" : "false");
    snprintf(line, sizeof line, "{\"type\":\"saved\",\"ok\":%s,\"kind\":\"%s\",\"%s\":\"%s\"%s}\n", ok ? "true" : "false",
             name, ok ? "file" : "error", text, range);
    pipe_send(line);
}

// One client's commands, a line each, until it goes away.
static DWORD WINAPI pipe_client_thread(void *arg)
{
    i32 slot = (i32)(intptr_t)arg;
    HANDLE h = g_pipe.clients[slot];
    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(0, TRUE, FALSE, 0);
    char buf[1024];
    i32 used = 0;
    for (;;) {
        DWORD n = 0;
        ResetEvent(ov.hEvent);
        if (!ReadFile(h, buf + used, (DWORD)(sizeof buf - 1 - used), &n, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING) break;
            HANDLE wait[2] = {ov.hEvent, g_pipe.stop};
            if (WaitForMultipleObjects(2, wait, FALSE, INFINITE) != WAIT_OBJECT_0) {
                CancelIoEx(h, &ov);
                GetOverlappedResult(h, &ov, &n, TRUE);
                break;
            }
            if (!GetOverlappedResult(h, &ov, &n, FALSE)) break;
        }
        if (!n) break;
        used += (i32)n;
        buf[used] = 0;
        char *start = buf;
        for (char *nl; (nl = strchr(start, '\n')) != 0; start = nl + 1) {
            *nl = 0;
            char *line = trim(start);
            if (!*line) continue;
            DEV_LOG("pipe: \"%s\"", line);
            if (!strncmp(line, "hello ", 6)) {
                AcquireSRWLockExclusive(&g_pipe.lock);
                str_set(g_pipe.names[slot], trim(line + 6));
                ReleaseSRWLockExclusive(&g_pipe.lock);
                event_post(Event{}); // wakes the recorder's loop: it tells main who is connected
                continue;
            }
            // "<client's name>\t<command>", for the log; the name as one word
            char name[32];
            AcquireSRWLockExclusive(&g_pipe.lock);
            str_set(name, g_pipe.names[slot][0] ? g_pipe.names[slot] : "unnamed");
            ReleaseSRWLockExclusive(&g_pipe.lock);
            for (char *t = name; *t; t++)
                if (*t == ' ' || *t == '\t') *t = '_';
            Event e = {};
            e.kind = EV_COMMAND;
            e.a = CMD_FROM_PIPE;
            snprintf(e.text, sizeof e.text, "%s\t%s", name, line);
            event_post(e);
        }
        used = (i32)(buf + used - start);
        memmove(buf, start, (size_t)used);
        if (used >= (i32)sizeof buf - 1) used = 0; // a line too long to be a command
    }
    CloseHandle(ov.hEvent);
    AcquireSRWLockExclusive(&g_pipe.lock);
    g_pipe.clients[slot] = 0;
    g_pipe.names[slot][0] = 0;
    CloseHandle(h);
    ReleaseSRWLockExclusive(&g_pipe.lock);
    event_post(Event{}); // wakes the recorder's loop: it tells main who is connected
    DEV_LOG("pipe: a client left");
    return 0;
}

static DWORD WINAPI pipe_accept_thread(void *)
{
    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(0, TRUE, FALSE, 0);
    for (;;) {
        HANDLE h = CreateNamedPipeW(g_pipe.name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                    PIPE_UNLIMITED_INSTANCES, 8192, 8192, 0, 0);
        if (h == INVALID_HANDLE_VALUE) {
            log_line("pipe: couldn't create %ls (%lu); Stream Deck keys won't show Rekodr's state", g_pipe.name,
                     GetLastError());
            break;
        }
        ResetEvent(ov.hEvent);
        bool connected = ConnectNamedPipe(h, &ov) != 0;
        if (!connected) {
            DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (err == ERROR_IO_PENDING) {
                HANDLE wait[2] = {ov.hEvent, g_pipe.stop};
                connected = WaitForMultipleObjects(2, wait, FALSE, INFINITE) == WAIT_OBJECT_0;
            }
        }
        if (!connected) { // quitting, or the client had already gone
            bool stopping = WaitForSingleObject(g_pipe.stop, 0) == WAIT_OBJECT_0;
            CancelIoEx(h, &ov);
            CloseHandle(h);
            if (stopping) break;
            continue;
        }
        AcquireSRWLockExclusive(&g_pipe.lock);
        i32 slot = -1;
        for (i32 i = 0; i < COUNT(g_pipe.clients) && slot < 0; i++)
            if (!g_pipe.clients[i]) slot = i;
        if (slot >= 0) {
            g_pipe.clients[slot] = h;
            if (g_pipe.state[0]) pipe_write(h, g_pipe.state);
        }
        ReleaseSRWLockExclusive(&g_pipe.lock);
        if (slot < 0) {
            log_line("pipe: too many clients; one was turned away");
            CloseHandle(h);
            continue;
        }
        DEV_LOG("pipe: a client connected");
        CloseHandle(thread_start(pipe_client_thread, (void *)(intptr_t)slot));
    }
    CloseHandle(ov.hEvent);
    return 0;
}

// How many clients are connected that said they are `name` (0 = any client). Main knows only what the recorder
// last told it: the Stream Deck's and all.
static i32 pipe_clients(const char *name)
{
    if (!g_pipe.thread) return name ? g_pipe.seen_keys : g_pipe.seen_all;
    i32 n = 0;
    AcquireSRWLockShared(&g_pipe.lock);
    for (i32 i = 0; i < COUNT(g_pipe.clients); i++)
        n += g_pipe.clients[i] && (!name || !strcmp(g_pipe.names[i], name));
    ReleaseSRWLockShared(&g_pipe.lock);
    return n;
}

// A test copy (REKODR_HOME) has a pipe of its own, named after its home, so it never answers for the real one.
static const wchar_t REAL_PIPE[] = L"\\\\.\\pipe\\rekodr";
static void pipe_name(wchar_t *out, i32 cap)
{
    if (u32 h = test_home_hash()) swprintf(out, cap, L"\\\\.\\pipe\\rekodr-test-%08x", h);
    else swprintf(out, cap, L"%s", REAL_PIPE);
}

// FlushFileBuffers on the pipe in pipe_tell: it returns once the recorder has read the line
static DWORD WINAPI pipe_tell_flush(void *h)
{
    FlushFileBuffers((HANDLE)h);
    return 0;
}

// `rekodr.exe <command>` while main isn't running: the command goes to the recorder's pipe, and the pipe is closed
// once the recorder has read it (up to 5 s), as a client gone before then can lose it. False when there is none to
// take it.
static bool pipe_tell(const char *command)
{
    if (test_without_home()) return false;
    wchar_t name[64];
    pipe_name(name, COUNT(name));
    HANDLE h = CreateFileW(name, GENERIC_WRITE, 0, 0, OPEN_EXISTING, 0, 0);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY && WaitNamedPipeW(name, 1000))
        h = CreateFileW(name, GENERIC_WRITE, 0, 0, OPEN_EXISTING, 0, 0);
    if (h == INVALID_HANDLE_VALUE) return false;
    char line[1024];
    i32 len = snprintf(line, sizeof line, "%s\n", command);
    DWORD wrote = 0;
    bool ok = len < (i32)sizeof line && WriteFile(h, line, (DWORD)len, &wrote, 0) && wrote == (DWORD)len;
    if (ok) {
        HANDLE t = CreateThread(0, 0, pipe_tell_flush, h, 0, 0);
        if (t && WaitForSingleObject(t, 5000) != WAIT_OBJECT_0) {
            CancelSynchronousIo(t);
            WaitForSingleObject(t, 1000);
        }
        if (t) CloseHandle(t);
    }
    CloseHandle(h);
    return ok;
}

static void pipe_start()
{
    pipe_name(g_pipe.name, COUNT(g_pipe.name));
    g_pipe.stop = CreateEventW(0, TRUE, FALSE, 0);
    g_pipe.write_done = CreateEventW(0, TRUE, FALSE, 0);
    g_pipe.thread = thread_start(pipe_accept_thread, 0);
}

static void pipe_stop()
{
    if (!g_pipe.thread) return;
    SetEvent(g_pipe.stop);
    WaitForSingleObject(g_pipe.thread, 1000);
}
