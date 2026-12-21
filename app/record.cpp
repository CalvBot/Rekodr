// The recorder role and main's side of it.
//
// One rekodr.exe runs in roles. Main (`rekodr.exe`: the window, tray, hotkeys and library) starts the recorder,
// `rekodr.exe record`, which runs recorder.cpp's workers (the capture, the encoder detection and the pruner) and
// the webcam's (webcam.cpp) in a process of its own:
// - It is outside main's job object and holds its own mutex, so it goes on recording when main crashes or is
//   ended. At start main reattaches to a recorder that is already running, or ends one of another build and starts
//   its own.
// - Main talks to it over a named pipe, a line per message:
//     main -> recorder   config | step <n> | detect | detected <works> | pause 0|1 | hold <n> | flush <us> |
//                        keys 0|1 | out <line> | run <command> | marker <op> <marker's line> | quit
//     recorder -> main   hi <pid> <captures 0|1> <build> | hb <beat> | ev <a> <b> <text> | held <n> |
//                        do <command> | clients <streamdeck> <all> | au <a> <b> <text> | wait 0|1 |
//                        plug <state> <tab> <folder> <tab> <why> | am <state> ... |
//                        rustbind <i> <show> <tab> <key> <tab> <line>
//   Footage never goes over it: both read the buffer's files.
// - The recorder runs audio.cpp's watcher: it records the apps' sound and the mic, writes activity.tsv and
//   focus.tsv, follows the game in front and makes its recording settings and the Games only pause from it and
//   config.ini. Main says "config" when it wrote config.ini, the step-down, and the player's own pause. The
//   watcher's events go to main ("au"), with Games only's waiting ("wait"); a main that connects first hears the
//   streams, the game and the window as they are, and the apps heard while it was down.
// - The recorder writes the layers (layers.cpp): the Front window from its watcher, Activity (busy.cpp) and the
//   plugins' (plugins.cpp, which run as its children), with seen.txt and the held lines' ends. Main reads the files
//   as they grow (layers_pickup) and hears the plugins' states ("plug") while it is there. The recorder keeps the
//   layers back to the buffer's oldest, or to the start of a session in another folder (sessions.txt, which main
//   writes and the recorder reads).
// - The recorder writes markers.tsv (markers.cpp): it runs the `mark` command, from a hotkey, a pipe client or main
//   ("run", the command line's), shows its toast and keeps the plugins' markers. Main's own changes go to it as
//   "marker" lines, kept until a recorder takes them; main reads the file again when it changes (markers_pickup).
// - The recorder listens to the games for Auto markers (automarks.cpp, with replays, Rust and Star Citizen) and to
//   Steam's achievements, and tells main each game's state ("am") and Rust's binds ("rustbind") for Options. Main
//   reads Tarkov's kill list itself (eftkills.cpp), from the buffer's video.
// - The recorder says hb every second with a count its capture loop moves on (rec_beat). Main ends a recorder
//   whose count has stood still for 5 s, or that stopped saying anything, and starts a new one; while its video is
//   still being written (the run's list grows) it waits, up to 60 s. When main's own look at it comes over 2 s late,
//   as after the PC slept, the recorder gets a fresh 5 s (sup_silent). Before ending one it writes a dump of it
//   (record-hang-*.dmp), and a recorder whose count stands still for 3 s logs where its recorder thread is.
// - A recorder that died or hung is started again after 1 s, then 5 s, 30 s and 2 min while it keeps dying; one
//   that ran for 2 minutes starts the count over. Three deaths in a row step the recording down a level
//   (Windows Graphics Capture -> Desktop Duplication -> the other GPU encoder -> the CPU encoder at 720p at most),
//   with one toast, until the recording settings change or Rekodr starts again. Each step starts the waits over. On
//   the last one the recorder tests no GPU encoder at its start either, and the waits go on up to the longest.
// - The stretch with no video between a recorder dying and the next one recording goes in <buffer>\gaps.tsv, a
//   line each: "from_us<TAB>to_us<TAB>why".
// - The recorder holds the hotkeys (hotkeys.cpp, the game's own included) and serves the pipe Stream Deck keys and
//   other programs use (pipe.cpp). A hotkey's action or a client's command goes to main ("do") while main is up;
//   while it is down the recorder runs the saves itself (save.cpp, with the sound and the toast) and drops the
//   rest. Main drops the hotkeys while Options takes a hotkey's keys ("keys 0"), sends its state and saved lines
//   for the clients ("out") and hears who is connected ("clients") and which hotkeys another program has
//   ("refused").
// Its log is record.log and its dumps record-crash-*.dmp and record-hang-*.dmp, beside main's in the local folder.

static const u32 SUP_SILENT_MS = 5000;   // a recorder that long without a beat is stuck
static const u32 SUP_WRITING_MS = 60000; // or this long, while its video is still being written
static const u32 SUP_LATE_MS = 2000;     // main's look at it, every 250 ms, that late was held up itself, as by sleep
static const i32 SUP_LATE_LOOKS = 3;     // how many late looks give a recorder without a beat fresh time
static const u64 SUP_CALM_MS = 120000;  // a recorder that ran this long starts the backoff over
static const i32 SUP_STEP_DEATHS = 3;    // this many deaths in a row step the recording down
static const u32 REC_SETTINGS_WAIT_MS = 5000; // how long a starting recorder tries to read settings.txt
enum { REC_NO_SETTINGS = 40 };                // the exit code of one that couldn't
static const u32 SUP_BACKOFF_MS[] = {1000, 5000, 30000, 120000};
enum { SUP_STEP_DXGI = 1, SUP_STEP_ENCODER, SUP_STEP_CPU };

// The build a recorder must be to be reattached to: the same exe.
static void rec_build(char *out, i32 cap) { snprintf(out, cap, "%s %s %s", REKODR_VERSION, __DATE__, __TIME__); }

// The recorder's pipe, one for each Windows session: every program on the PC sees the same pipe names, and two accounts
// signed in at once each have a recorder.
static void rec_pipe_name_in(DWORD session, wchar_t *out, i32 cap)
{
    if (u32 h = test_home_hash()) swprintf(out, cap, L"\\\\.\\pipe\\rekodr-record-%lu-%08x", session, h);
    else swprintf(out, cap, L"\\\\.\\pipe\\rekodr-record-%lu", session);
}

// This session's
static void rec_pipe_name(wchar_t *out, i32 cap)
{
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    rec_pipe_name_in(session, out, cap);
}

// ---------------------------------------------------------------------------------------------------------------
// A line link over an overlapped pipe handle: one thread reads, any thread writes.

struct RecLink {
    HANDLE     h;
    HANDLE     rd_ev, wr_ev;
    SRWLOCK    wlock;
    OVERLAPPED rov;
    bool       reading; // rov is under way
    char       chunk[8192];
    char       buf[32768];
    i32        n;
};

static void link_init(RecLink *l)
{
    l->rd_ev = CreateEventW(0, TRUE, FALSE, 0);
    l->wr_ev = CreateEventW(0, TRUE, FALSE, 0);
    CHECK(l->rd_ev && l->wr_ev, "CreateEvent failed (%d)", (int)GetLastError());
}

static void link_close(RecLink *l)
{
    if (!l->h) return;
    CancelIoEx(l->h, 0);
    if (l->reading) {
        DWORD got;
        GetOverlappedResult(l->h, &l->rov, &got, TRUE);
        l->reading = false;
    }
    AcquireSRWLockExclusive(&l->wlock);
    CloseHandle(l->h);
    l->h = 0;
    ReleaseSRWLockExclusive(&l->wlock);
    l->n = 0;
}

// Sends a line (a newline is added). False when it couldn't within 2 s or the link is gone.
static bool link_send(RecLink *l, const char *line)
{
    AcquireSRWLockExclusive(&l->wlock);
    bool ok = false;
    if (l->h) {
        char text[16384];
        i32 len = snprintf(text, sizeof text, "%s\n", line);
        if (len >= (i32)sizeof text) len = (i32)sizeof text - 1;
        OVERLAPPED ov = {};
        ov.hEvent = l->wr_ev;
        ResetEvent(ov.hEvent);
        DWORD wrote = 0;
        ok = WriteFile(l->h, text, (DWORD)len, 0, &ov) != 0;
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ov.hEvent, 2000) != WAIT_OBJECT_0) CancelIoEx(l->h, &ov);
            ok = GetOverlappedResult(l->h, &ov, &wrote, TRUE) != 0;
        } else if (ok) {
            ok = GetOverlappedResult(l->h, &ov, &wrote, TRUE) != 0;
        }
        ok = ok && wrote == (DWORD)len;
    }
    ReleaseSRWLockExclusive(&l->wlock);
    return ok;
}

// The next line, without its newline. 1: a line; 0: none within `ms`, or `stop` set; -1: the other end has gone.
static i32 link_line(RecLink *l, char *out, i32 cap, u32 ms, HANDLE stop = 0)
{
    for (;;) {
        char *nl = (char *)memchr(l->buf, '\n', l->n);
        if (nl) {
            i32 len = (i32)(nl - l->buf), keep = len < cap - 1 ? len : cap - 1;
            memcpy(out, l->buf, keep);
            out[keep] = 0;
            if (keep && out[keep - 1] == '\r') out[keep - 1] = 0;
            l->n -= len + 1;
            memmove(l->buf, nl + 1, l->n);
            return 1;
        }
        if (l->n == (i32)sizeof l->buf) l->n = 0; // a line longer than the buffer: dropped
        if (!l->h) return -1;
        if (!l->reading) {
            l->rov = {};
            l->rov.hEvent = l->rd_ev;
            ResetEvent(l->rd_ev);
            DWORD want = (DWORD)sizeof l->chunk;
            if (!ReadFile(l->h, l->chunk, want, 0, &l->rov) && GetLastError() != ERROR_IO_PENDING) return -1;
            l->reading = true;
        }
        HANDLE evs[2] = {l->rd_ev, stop};
        if (WaitForMultipleObjects(stop ? 2 : 1, evs, FALSE, ms) != WAIT_OBJECT_0) return 0;
        DWORD got = 0;
        l->reading = false;
        if (!GetOverlappedResult(l->h, &l->rov, &got, FALSE) && GetLastError() != ERROR_MORE_DATA) return -1;
        i32 room = (i32)sizeof l->buf - l->n;
        if ((i32)got > room) got = (DWORD)room;
        memcpy(l->buf + l->n, l->chunk, got);
        l->n += (i32)got;
    }
}

// An event's text as one line: no line breaks.
static void rec_flat(char *s)
{
    for (; *s; s++)
        if (*s == '\r' || *s == '\n') *s = ' ';
}

static void hex_put(const void *src, i32 n, char *out)
{
    static const char digits[] = "0123456789abcdef";
    const u8 *p = (const u8 *)src;
    for (i32 i = 0; i < n; i++) {
        out[2 * i] = digits[p[i] >> 4];
        out[2 * i + 1] = digits[p[i] & 15];
    }
    out[2 * n] = 0;
}

static bool hex_get(const char *text, void *dst, i32 n)
{
    if ((i32)strlen(text) != 2 * n) return false;
    u8 *p = (u8 *)dst;
    for (i32 i = 0; i < 2 * n; i++) {
        char c = text[i];
        i32 v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (v < 0) return false;
        p[i / 2] = (u8)(i & 1 ? (p[i / 2] | v) : v << 4);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// The recorder role

struct RecRole {
    RecLink link;
    HANDLE  stop;         // manual-reset: main said quit
    bool    test_source;  // the test picture: --test-source, or any test copy
    bool    records;      // rr_records_video
    bool    started;      // the workers run (after the first settings)
    bool    reread;       // settings.txt couldn't be read: it is read again once a second (rr_reread_due)
    ReadTries tries;      // at it
    bool    detecting;    // detect_thread was started
    bool    main_seen;    // main has connected at least once
    bool    main_up;      // main is connected
    volatile LONG main_pid; // its process, 0 while none is connected
    volatile LONG step;   // the step-down main says (SUP_STEP_*), 0 = as set
    volatile LONG keys_off;           // main said "keys 0": Options is taking a hotkey's keys
    volatile LONG told_keys, told_all; // the pipe's clients as main was last told, -1 = not yet
    volatile LONG au_reset; // main connected: it hears the watcher's state afresh (rr_audio_replay)
    bool    au_live;      // main has the watcher's state and hears its events
    LONG    told_wait;    // Games only's waiting as main was last told, -1 = not yet
    char    told_refused[480]; // the keys another program has (hotkeys_refused_text), as main was last told
    bool    told_refused_any;  // false: main hasn't been told them yet
    Event   streams[32];  // the watcher's streams (AE_STARTED), for a main that connects
    i32     stream_count;
    Event   game, window;  // its newest AE_GAME and AE_WINDOW (kind 0: none yet)
    u8      plug_told[PLUGIN_MAX]; // each plugin's state as main was last told, 0xff = not yet
    char    plug_why[PLUGIN_MAX][96];
    LONG    am_told[AMG_COUNT];    // each game's Auto markers state as main was last told
    bool    am_told_any;           // false: main hasn't been told them yet
    RustBindView rust_told[RUST_BIND_COUNT];
    bool    rust_told_any;
    Event   heard[32];    // AE_HEARD while main was down, one per app
    i32     heard_count;
    SRWLOCK state_lock;
    Event   state[REC_STEPDOWN + 1]; // the newest event of each kind that tells a state, for a main that connects
    bool    has[REC_STEPDOWN + 1];
};
static RecRole g_rr;

#define WM_APP_MAIN_GONE (WM_APP + 2)
#define WM_APP_MAIN_BACK (WM_APP + 3)
#define WM_APP_CONFIG    (WM_APP + 4) // main wrote config.ini, or the step-down changed: the recorder reads it again
#define WM_APP_KEYS      (WM_APP + 5) // main said "keys": the hotkeys are taken or dropped

// A state event as main should hear it when it connects: the encoders found, recording (or not), what's wrong, the
// strain, the CPU and capture fallbacks and the buffer's size.
static void rr_keep_state(const Event &e)
{
    AcquireSRWLockExclusive(&g_rr.state_lock);
    switch (e.a) {
    case REC_DETECTED: case REC_ERROR: case REC_STRAIN: case REC_CPU_FALLBACK: case REC_CAPTURE_FALLBACK:
    case REC_BUFFER: case REC_STARTED: case REC_FITTED:
        g_rr.state[e.a] = e;
        g_rr.has[e.a] = true;
        // Started as set: a main that connects later isn't told of an encoder that gave way before
        if (e.a == REC_STARTED && !(e.b & 0x100)) g_rr.has[REC_CPU_FALLBACK] = false;
        break;
    case REC_STOPPED:
        g_rr.has[REC_STARTED] = false;
        g_rr.state[e.a] = e;
        g_rr.has[e.a] = e.b != 0;
        break;
    default: break;
    }
    ReleaseSRWLockExclusive(&g_rr.state_lock);
}

static void rr_send_event(const Event &e)
{
    static char line[700];
    char text[512];
    str_set(text, e.text);
    rec_flat(text);
    snprintf(line, sizeof line, "ev %lld %lld %s", (long long)e.a, (long long)e.b, text);
    link_send(&g_rr.link, line);
}

static i64 sessions_file_layers_from(i64 oldest); // sessions.cpp

// What the recorder's own saves check (save_last) and its own pipe state says: recording, the error, the strain, the
// buffer's oldest footage, the encoders. The buffer's oldest also prunes the layers.
static void rr_apply(const Event &e)
{
    Recorder &r = g_app.recorder;
    switch (e.a) {
    case REC_DETECTED:
        r.encoders_known = true;
        for (i32 c = 0; c < CODEC_COUNT; c++) r.encoders_ok[c] = (u8)(e.b >> (8 * c));
        break;
    case REC_STARTED:
        r.recording = true;
        r.finishing = false;
        break;
    case REC_STOPPED:
        r.recording = false;
        r.finishing = e.b != 0;
        break;
    case REC_ERROR: str_set(r.last_error.s, e.text); break;
    case REC_STRAIN: str_set(r.strain.s, e.text); break;
    case REC_BUFFER: // the layers older than the buffer's oldest go, or than a session's start in another folder
        if (!rec_buffer_here(e.text, g_app.config.buffer_dir)) break;
        r.oldest_us = e.b;
        if (!g_layers_read_only) layers_prune(sessions_file_layers_from(e.b));
        break;
    default: break;
    }
}

static void rr_start_workers()
{
    if (g_rr.started) return;
    g_rr.started = true;
    char dir8[MAX_PATH * 3];
    AcquireSRWLockShared(&g_rec.lock);
    RecSettings s = g_rec.settings;
    ReleaseSRWLockShared(&g_rec.lock);
    wide_to_utf8(s.buffer_dir.s, dir8, sizeof dir8);
    if (s.buffer_by_size) log_line("buffer %s: keeping %g GB, at least %g GB free", dir8, s.buffer_gb, s.min_free_gb);
    else log_line("buffer %s: keeping %g h, at least %g GB free", dir8, s.buffer_hours, s.min_free_gb);
    if (g_rr.records && g_rr.test_source) log_line("recorder: recording a test picture");
    if (g_rr.records) g_rec.recorder_thread = thread_start(recorder_thread, 0);
    else log_line("test copy: nothing is recorded (test_record = true records video)");
    if (capture_allowed(g_app.config) && !g_rr.test_source && !is_test_copy()) cam_worker_start(); // never a test copy
    g_rec.prune_thread = thread_start(prune_thread, 0);
}

static void rr_command(char *line)
{
    char *arg = strchr(line, ' ');
    if (arg) *arg++ = 0;
    else arg = line + strlen(line);
    DWORD_PTR done;
    if (!strcmp(line, "config")) { // read before the next line, so a buffer move's hold ends on the new folder
        SendMessageTimeoutW(g_app.msg_hwnd, WM_APP_CONFIG, 0, 0, SMTO_ABORTIFHUNG, 5000, &done);
    } else if (!strcmp(line, "step")) {
        InterlockedExchange(&g_rr.step, atol(arg));
        SendMessageTimeoutW(g_app.msg_hwnd, WM_APP_CONFIG, 0, 0, SMTO_ABORTIFHUNG, 5000, &done);
    } else if (!strcmp(line, "detect")) {
        if (!g_rr.detecting) CloseHandle(thread_start(detect_thread, 0)); // not waited for
        g_rr.detecting = true;
    } else if (!strcmp(line, "detected")) {
        if (g_rr.detecting) return;
        i64 packed = _atoi64(arg);
        AcquireSRWLockExclusive(&g_rec.lock);
        for (i32 c = 0; c < CODEC_COUNT; c++) g_rec.works[c] = (u8)(packed >> (8 * c));
        g_rec.detected = true;
        g_rec.generation++;
        ReleaseSRWLockExclusive(&g_rec.lock);
        SetEvent(g_rec.detect_done);
        SetEvent(g_rec.wake);
        Event e = {};
        e.kind = EV_RECORDER;
        e.a = REC_DETECTED;
        e.b = packed;
        rr_apply(e);
        rr_keep_state(e);
    } else if (!strcmp(line, "pause")) { // the player's own pause; the recorder's loop follows it
        keep_set(KEEP_PAUSED, atoi(arg) != 0);
        PostMessageW(g_app.msg_hwnd, WM_NULL, 0, 0);
    } else if (!strcmp(line, "hold")) {
        LONG n = atol(arg);
        if (InterlockedExchange(&g_buffer_hold, n) != n) SetEvent(g_rec.wake);
    } else if (!strcmp(line, "flush")) {
        InterlockedExchange64(&g_rec_flush_us, _atoi64(arg));
        SetEvent(g_rec.wake);
    } else if (!strcmp(line, "keys")) {
        InterlockedExchange(&g_rr.keys_off, atoi(arg) == 0);
        SendMessageTimeoutW(g_app.msg_hwnd, WM_APP_KEYS, 0, 0, SMTO_ABORTIFHUNG, 5000, &done);
    } else if (!strcmp(line, "run")) { // a command line's command the recorder runs (rr_run), on its loop
        Event e = {};
        e.kind = EV_COMMAND;
        e.a = CMD_FROM_MAIN_LINE;
        str_set(e.text, arg);
        event_post(e);
    } else if (!strcmp(line, "marker")) { // a change main made to its markers
        markers_apply(arg);
    } else if (!strcmp(line, "out")) { // a line main made for the pipe's clients
        char text[2100];
        snprintf(text, sizeof text, "%s\n", arg);
        pipe_send(text);
    } else if (!strcmp(line, "quit")) {
        log_line("recorder: main says quit");
        SetEvent(g_rr.stop);
        PostMessageW(g_app.msg_hwnd, WM_NULL, 0, 0);
    }
}

// How a process ended, from its exit code. A crash main's handler saw ends with the exception's code too; one that
// left no log line or dump is named here all the same.
static const char *exit_code_text(DWORD code)
{
    switch (code) {
    case STILL_ACTIVE: return "still running, or not known";
    case 0: return "it quit";
    case 1: return "ended from outside (Task Manager, taskkill) or exited with 1";
    case 0xFFFFFFFF: return "ended from outside (a script's kill) or exited with -1";
    case 0xC0000005: return "access violation";
    case 0xC00000FD: return "stack overflow";
    case 0xC0000374: return "heap corruption";
    case 0xC0000409: return "fail-fast: a security check or __fastfail";
    case 0xC0000417: return "bad argument to a C runtime function";
    case 0xC0000420: return "assertion failure";
    case 0x80000003: return "breakpoint";
    case 0x40010004: return "ended by a debugger or the end of the session";
    case 0xC000013A: return "Ctrl+C or its console closed";
    case 0xE06D7363: return "C++ exception nothing caught";
    }
    return "another code";
}

// Waits for main, reads its commands, and starts waiting again when it goes.
static DWORD WINAPI rr_pipe_thread(void *)
{
    wchar_t name[64];
    rec_pipe_name(name, COUNT(name));
    HANDLE connected = CreateEventW(0, TRUE, FALSE, 0);
    // Only this account may open the pipe (pipe_security_make), and one another program made under the name is
    // never joined: it is tried again each second until the name is free.
    static PipeSecurity sec;
    bool secured = pipe_security_make(&sec), said = false;
    if (!secured)
        log_line("recorder: couldn't make its pipe's access list (%lu): main can't connect", GetLastError());
    while (secured && WaitForSingleObject(g_rr.stop, 0) != WAIT_OBJECT_0) {
        HANDLE h = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
                                    65536, 65536, 0, &sec.sa);
        if (h == INVALID_HANDLE_VALUE) {
            if (!said) log_line("recorder: couldn't create %ls (%lu)", name, GetLastError());
            said = true;
            if (WaitForSingleObject(g_rr.stop, 1000) == WAIT_OBJECT_0) break;
            continue;
        }
        said = false;
        OVERLAPPED ov = {};
        ov.hEvent = connected;
        ResetEvent(connected);
        bool ok = ConnectNamedPipe(h, &ov) != 0 || GetLastError() == ERROR_PIPE_CONNECTED;
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            HANDLE w[2] = {g_rr.stop, connected};
            if (WaitForMultipleObjects(2, w, FALSE, INFINITE) == WAIT_OBJECT_0) {
                CancelIoEx(h, &ov);
                CloseHandle(h);
                break;
            }
            DWORD got;
            ok = GetOverlappedResult(h, &ov, &got, FALSE) != 0;
        }
        if (!ok) {
            CloseHandle(h);
            continue;
        }
        DWORD_PTR done;
        SendMessageTimeoutW(g_app.msg_hwnd, WM_APP_MAIN_BACK, 0, 0, SMTO_ABORTIFHUNG, 2000, &done);
        g_rr.link.h = h;
        g_rr.link.n = 0;
        char hi[200], build[96];
        rec_build(build, sizeof build);
        snprintf(hi, sizeof hi, "hi %lu %d %s", GetCurrentProcessId(), g_rec.recorder_thread ? 1 : 0, build);
        link_send(&g_rr.link, hi);
        AcquireSRWLockShared(&g_rr.state_lock);
        static Event state[COUNT(g_rr.state)];
        bool has[COUNT(g_rr.has)];
        memcpy(state, g_rr.state, sizeof state);
        memcpy(has, g_rr.has, sizeof has);
        ReleaseSRWLockShared(&g_rr.state_lock);
        for (i32 i = 0; i < COUNT(state); i++)
            if (has[i]) rr_send_event(state[i]);
        InterlockedExchange(&g_rr.told_keys, -1); // the recorder's loop tells it who is on the pipe
        InterlockedExchange(&g_rr.au_reset, 1);   // and what the watcher knows
        PostMessageW(g_app.msg_hwnd, WM_NULL, 0, 0);
        g_rr.main_seen = true;
        // Main's process, held so its exit code says how it ended once it has gone
        ULONG main_pid = 0;
        HANDLE main_proc = GetNamedPipeClientProcessId(h, &main_pid)
                               ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, main_pid)
                               : 0;
        InterlockedExchange(&g_rr.main_pid, (LONG)main_pid);
        log_line("recorder: main connected (pid %lu)", main_pid);
        static char line[40000];
        while (WaitForSingleObject(g_rr.stop, 0) != WAIT_OBJECT_0) {
            i32 r = link_line(&g_rr.link, line, sizeof line, 500);
            if (r < 0) break;
            if (r > 0) rr_command(line);
        }
        InterlockedExchange(&g_rr.main_pid, 0);
        DisconnectNamedPipe(h);
        link_close(&g_rr.link);
        DWORD code = STILL_ACTIVE;
        if (main_proc) { // a main that's going is gone within moments; one that stays (it reconnects) holds it 0.5 s
            HANDLE w[2] = {main_proc, g_rr.stop};
            WaitForMultipleObjects(2, w, FALSE, 500);
            if (!GetExitCodeProcess(main_proc, &code)) code = STILL_ACTIVE;
            CloseHandle(main_proc);
        }
        if (WaitForSingleObject(g_rr.stop, 0) == WAIT_OBJECT_0) break;
        log_line("recorder: main has gone (pid %lu, exit code 0x%08lx: %s): the recorder goes on recording", main_pid,
                 code, exit_code_text(code));
        PostMessageW(g_app.msg_hwnd, WM_APP_MAIN_GONE, 0, 0);
    }
    CloseHandle(connected);
    return 0;
}

// The hold this recorder has reached: the capture's (rec), once the watcher (aw) and the webcam's worker, when it
// runs, have reached it too
static LONG rr_held(LONG rec, LONG aw, bool cam_worker, LONG cam)
{
    return aw == rec && (!cam_worker || cam == rec) ? rec : 0;
}

// Every 100 ms: the hold the capture and the webcam have reached; every second the beat, which this thread moves on
// itself while nothing captures.
static DWORD WINAPI rr_beat_thread(void *)
{
    LONG told_held = 0;
    // The recorder thread's beat standing still for 3 s: where it is goes in the log, once, before main may end it
    LONG last_beat = -1;
    u64 beat_since = GetTickCount64();
    bool told_stuck = false;
    for (i32 tick = 0; WaitForSingleObject(g_rr.stop, 100) == WAIT_TIMEOUT; tick++) {
        LONG b = InterlockedCompareExchange(&g_rec_beat, 0, 0);
        if (b != last_beat) {
            if (told_stuck) log_line("recorder: thread moves on again (stood still for %llu ms)",
                                     GetTickCount64() - beat_since);
            last_beat = b;
            beat_since = GetTickCount64();
            told_stuck = false;
        } else if (g_rec.recorder_thread && !told_stuck && GetTickCount64() - beat_since > 3000) {
            told_stuck = true;
            log_line("recorder: thread hasn't moved on for 3 s; it is at:");
            diag_log_thread_stack(g_rec.recorder_thread);
            log_flush();
        }
        LONG held = rr_held(InterlockedCompareExchange(&g_rec_held, 0, 0), InterlockedCompareExchange(&g_aw_held, 0, 0),
                            g_camh.thread != 0, InterlockedCompareExchange(&g_cam_held, 0, 0));
        if (held != told_held && g_rr.link.h) {
            char line[32];
            snprintf(line, sizeof line, "held %ld", held);
            if (link_send(&g_rr.link, line)) told_held = held;
        }
        if (tick % 10) continue;
        if (!g_rec.recorder_thread) InterlockedIncrement(&g_rec_beat);
        if (g_rr.link.h) {
            char line[32];
            snprintf(line, sizeof line, "hb %ld", InterlockedCompareExchange(&g_rec_beat, 0, 0));
            link_send(&g_rr.link, line);
        }
    }
    return 0;
}

// `s` stepped down to `step` (SUP_STEP_*), for a recorder that keeps dying. `works` is the codec's encoders whose test
// encode worked (a bit per vendor).
static void rec_step_down(RecSettings *s, LONG step, u8 works)
{
    if (step >= SUP_STEP_DXGI) {
        s->capture = CAPTURE_DXGI;
        s->hwnd = 0;
    }
    if (step >= SUP_STEP_ENCODER) {
        // The first GPU vendor whose test encode worked other than the one that kept failing, else the CPU
        i32 now = pick_vendor(*s, works), other = VENDOR_CPU;
        for (i32 v = 0; v < VENDOR_CPU; v++)
            if (v != now && (works & (1 << v))) { other = v; break; }
        str_set(s->encoder.s, VENDOR_KEYS[step >= SUP_STEP_CPU ? VENDOR_CPU : other]);
    }
    if (step >= SUP_STEP_CPU && !strcmp(s->codec.s, "av1")) str_set(s->codec.s, "h264"); // the CPU makes no AV1 here
    if (step >= SUP_STEP_CPU && (s->height > 720 || (!s->height && s->hmonitor))) {
        i32 mw, mh, hz;
        u64 hmon;
        if (monitor_mode(s->output_idx, &mw, &mh, &hz, &hmon) && mh > 720) {
            s->height = 720;
            s->width = (i32)(((i64)mw * 720 / mh + 1) & ~1);
        }
    }
}

// Whether the capture can record a window: Desktop Duplication, set in Options or stepped down to, only takes the
// monitor.
static bool rec_takes_window(const Config &c)
{
    return capture_parse(c.capture.s) != CAPTURE_DXGI &&
           InterlockedCompareExchange(&g_rr.step, 0, 0) < SUP_STEP_DXGI;
}

// The recorder follows the game in front itself, from its start: audio.cpp's watcher runs here and tells which
// game is played and which window to capture. From them and config.ini come the recording settings
// (rec_settings_from, stepped down as main says: rec_step_down) and the pause: the player's own, as main last said,
// or in Games only no game in front. Main only says when config.ini changed ("config"), the step-down ("step"), the
// player's pause ("pause") and a buffer move's hold ("hold").
static void rr_follow_settings()
{
    RecSettings s = rec_settings_from(g_app.config, g_app.audio.game.s, g_app.audio.window);
    AcquireSRWLockExclusive(&g_rec.lock);
    rec_step_down(&s, InterlockedCompareExchange(&g_rr.step, 0, 0), g_rec.works[codec_index(s.codec.s)]);
    if (g_rr.test_source) s.test_source = true;
    g_rec.settings = s;
    g_rec.generation++;
    ReleaseSRWLockExclusive(&g_rec.lock);
    SetEvent(g_rec.wake);
}

// The hotkeys that work while the game in front is played, unless main said to drop them. A test copy leaves them
// to the real Rekodr.
static void rr_hotkeys()
{
    if (is_test_copy()) return;
    if (InterlockedCompareExchange(&g_rr.keys_off, 0, 0)) hotkeys_clear(g_app.msg_hwnd);
    else hotkeys_apply(g_app.config, g_app.msg_hwnd, g_app.audio.game.s);
}

static void rr_follow_pause()
{
    bool p = !keep_on();
    if (p == g_app.recorder.paused) return;
    g_app.recorder.paused = p;
    AcquireSRWLockExclusive(&g_rec.lock);
    g_rec.paused = p;
    ReleaseSRWLockExclusive(&g_rec.lock);
    SetEvent(g_rec.wake);
    if (p && !g_rr.main_up) webcam_stop_alone(); // main's webcam want, while main is there
    log_line(p ? "recorder: paused" : "recorder: recording");
}

// settings.txt again, with the buffer's own drive check (config_buffer_follow). False when it couldn't be read: every
// setting stays as it was, as the defaults would prune the buffer by other limits or record into another folder, and
// rr_tick tries again, until the tries are over; then only when main says they changed, or goes.
static bool rr_settings_read()
{
    static Config fresh; // big: not on the stack
    DWORD err = 0;
    if (!config_load(&fresh, g_app.paths, &err)) {
        if (!g_rr.reread) log_line("recorder: settings.txt can't be read (%lu): the settings stay as they are", err);
        g_rr.reread = true;
        read_tries_failed(&g_rr.tries, "recorder: settings.txt");
        return false;
    }
    if (g_rr.reread) log_line("recorder: the settings are read again");
    g_rr.reread = false;
    g_rr.tries = {};
    config_buffer_follow(&fresh, config_default_buffer_dir(g_app.paths), buffer_drive_present);
    g_app.config = fresh;
    return true;
}

static bool rr_reread_due() { return g_rr.reread && !g_rr.tries.over; }

// The settings as the recorder starts, tried for `ms`. False when they can't be read. Without a settings.txt they are
// the defaults.
static bool rr_settings_start(u32 ms)
{
    u64 until = GetTickCount64() + ms;
    for (DWORD err = 0;; Sleep(100)) {
        if (config_load(&g_app.config, g_app.paths, &err) || !err) return true;
        if (GetTickCount64() < until) continue;
        log_line("recorder: settings.txt couldn't be read for %.0f s (%lu): ending, with nothing recorded",
                 ms / 1000.0, err);
        return false;
    }
}

// config.ini again, as main wrote it: the watcher's copy and the recording settings follow it
static void rr_reread()
{
    if (!rr_settings_read()) return;
    audio_watch_config(g_app.config);
    rr_follow_settings();
    rr_hotkeys();
    busy_apply();
    automarks_apply();
    achievements_apply();
}

static void rr_follow_start()
{
    keep_set(KEEP_WAITING, g_app.config.record_mode == RECORD_GAMES); // until the watcher first looks
    rr_follow_pause();
    rr_follow_settings();
    rr_hotkeys();
    audio_start();
}

static void rr_follow_event(const Event &e)
{
    if (e.a == AE_GAME) {
        char path[MAX_PATH];
        split_exe_path(e.text, &g_app.audio.game, path, sizeof path);
        rr_hotkeys(); // a game can have hotkeys of its own
    } else if (e.a == AE_WINDOW) {
        g_app.audio.window = (u64)e.b;
    } else {
        return;
    }
    rr_follow_settings();
    rr_follow_pause();
}

// Tells main Games only's waiting when it changed (keep.cpp's KEEP_WAITING, which the watcher sets).
static void rr_tell_wait()
{
    if (!g_rr.au_live) return;
    LONG w = (InterlockedCompareExchange(&g_keep.off, 0, 0) & KEEP_WAITING) ? 1 : 0;
    if (w == g_rr.told_wait) return;
    char line[16];
    snprintf(line, sizeof line, "wait %ld", w);
    if (link_send(&g_rr.link, line)) g_rr.told_wait = w;
}

static bool rr_au_send(const Event &e)
{
    static char line[700];
    char text[512];
    str_set(text, e.text);
    rec_flat(text);
    snprintf(line, sizeof line, "au %lld %lld %s", (long long)e.a, (long long)e.b, text);
    return link_send(&g_rr.link, line);
}

// The exe an AE_HEARD is about: its text up to the tab
static bool rr_heard_same(const Event &a, const Event &b)
{
    size_t n = strcspn(a.text, "\t");
    return n == strcspn(b.text, "\t") && !strncmp(a.text, b.text, n);
}

// A watcher event: kept for a main that connects later, and sent to main while it is there.
static void rr_audio_event(const Event &e)
{
    switch (e.a) {
    case AE_STARTED:
        if (g_rr.stream_count < COUNT(g_rr.streams)) g_rr.streams[g_rr.stream_count++] = e;
        break;
    case AE_STOPPED:
        for (i32 i = 0; i < g_rr.stream_count; i++) {
            if ((u32)g_rr.streams[i].b != (u32)e.b) continue;
            memmove(&g_rr.streams[i], &g_rr.streams[i + 1], (g_rr.stream_count - i - 1) * sizeof g_rr.streams[0]);
            g_rr.stream_count--;
            break;
        }
        break;
    case AE_GAME: g_rr.game = e; break;
    case AE_WINDOW: g_rr.window = e; break;
    case AE_FRONT: audio_front_on(e); return; // the recorder's own: main reads the layer's file
    case AE_HEARD:
        if (g_rr.au_live) break;
        {
            i32 i = 0;
            while (i < g_rr.heard_count && !rr_heard_same(g_rr.heard[i], e)) i++;
            if (i == COUNT(g_rr.heard)) break; // full: main hears that app the next time it plays
            g_rr.heard[i] = e;
            if (i == g_rr.heard_count) g_rr.heard_count++;
        }
        break;
    default: break;
    }
    if (!g_rr.au_live) return;
    rr_tell_wait(); // first: an AE_GAME is kept only if main knows recording is on
    if (!rr_au_send(e)) g_rr.au_live = false;
}

// Main connected: it hears what the watcher knows, as if it had heard every event: its streams, the window, the game
// (no new process: main knew of none) and the apps heard while it was down.
static void rr_audio_replay()
{
    g_rr.au_live = true;
    g_rr.told_wait = -1;
    memset(g_rr.plug_told, 0xff, sizeof g_rr.plug_told);
    g_rr.am_told_any = g_rr.rust_told_any = g_rr.told_refused_any = false;
    rr_tell_wait();
    Event e = {};
    e.kind = EV_AUDIO;
    e.a = AE_RESET;
    bool ok = rr_au_send(e);
    for (i32 i = 0; i < g_rr.stream_count && ok; i++) ok = rr_au_send(g_rr.streams[i]);
    if (ok && g_rr.window.kind) ok = rr_au_send(g_rr.window);
    if (ok && g_rr.game.kind) {
        e = g_rr.game;
        e.b &= ~(1ll << 32);
        ok = rr_au_send(e);
    }
    for (i32 i = 0; i < g_rr.heard_count && ok; i++) ok = rr_au_send(g_rr.heard[i]);
    if (ok) g_rr.heard_count = 0;
    g_rr.au_live = ok;
}

// Tells main the plugins' states that changed, for Options (all of them after it connected).
static void rr_tell_plugins()
{
    if (!g_rr.au_live) return;
    for (i32 i = 0; i < g_plugins.count && i < PLUGIN_MAX; i++) {
        const Plugin &p = g_plugins.p[i];
        if (g_rr.plug_told[i] == (u8)p.state && !strcmp(g_rr.plug_why[i], p.why)) continue;
        char line[256];
        snprintf(line, sizeof line, "plug %d\t%s\t%s", (int)p.state, p.folder, p.why);
        if (!link_send(&g_rr.link, line)) return;
        g_rr.plug_told[i] = (u8)p.state;
        str_set(g_rr.plug_why[i], p.why);
    }
}

// Each game's Auto markers state and Rust's binds, for Options: what changed since main was last told.
static void rr_tell_am()
{
    if (!g_rr.au_live) return;
    LONG st[AMG_COUNT];
    bool changed = !g_rr.am_told_any;
    for (i32 g = 0; g < AMG_COUNT; g++) {
        st[g] = InterlockedCompareExchange(&g_am.state[g], 0, 0);
        changed |= st[g] != g_rr.am_told[g];
    }
    if (changed) {
        char line[16 + AMG_COUNT * 4];
        i32 n = snprintf(line, sizeof line, "am");
        for (i32 g = 0; g < AMG_COUNT && n < (i32)sizeof line; g++)
            n += snprintf(line + n, sizeof line - n, " %ld", st[g]);
        if (!link_send(&g_rr.link, line)) return;
        memcpy(g_rr.am_told, st, sizeof st);
        g_rr.am_told_any = true;
    }
    for (i32 i = 0; i < RUST_BIND_COUNT; i++) {
        RustBindView v;
        rust_bind_view(i, &v);
        const RustBindView &t = g_rr.rust_told[i];
        if (g_rr.rust_told_any && v.show == t.show && !strcmp(v.key, t.key) && !strcmp(v.line, t.line)) continue;
        char text[sizeof v.line];
        str_set(text, v.line);
        for (char *c = text; *c; c++)
            if (*c == '\t') *c = ' '; // the line's fields are split at tabs
        char line[256];
        snprintf(line, sizeof line, "rustbind %d %d\t%s\t%s", i, v.show, v.key, text);
        if (!link_send(&g_rr.link, line)) return;
        g_rr.rust_told[i] = v;
    }
    g_rr.rust_told_any = true;
}

// The hotkeys whose keys another program has, when that changed: Options and a popup say so.
static void rr_tell_refused()
{
    char keys[sizeof g_rr.told_refused], line[sizeof keys + 16];
    if (!g_rr.au_live || !hotkeys_refused_text(keys, sizeof keys)) return;
    if (g_rr.told_refused_any && !strcmp(keys, g_rr.told_refused)) return;
    snprintf(line, sizeof line, "refused %s", keys);
    if (!link_send(&g_rr.link, line)) return;
    str_set(g_rr.told_refused, keys);
    g_rr.told_refused_any = true;
}

// A plugin's marker (EV_MARKER): kept here, main up or not. Its text is the note, and a tab and the detail when it
// has one.
static void rr_marker(const Event &e)
{
    char note[sizeof e.text];
    str_set(note, e.text);
    char *tab = strchr(note, '\t');
    if (tab) *tab++ = 0;
    markers_add_late(e.a, (u8)e.b, note, tab);
}

// Windows' notice being handled, for rr_away_apply
static struct {
    i64  at;   // the moment of the notice being handled (away_moment), 0 for none
    i64  last; // of the last one
    i32  late; // how old it is by its own time, ms
    bool timed, used; // whether it has one, and it counted
} g_away_told;

// A notice is being handled, maybe late: this thread also reads and writes files
static void rr_away_told()
{
    i64 now = qpc_100ns();
    bool sent = InSendMessageEx(0) != ISMEX_NOSEND; // only a posted one has a time
    u32 ticks = GetTickCount(), posted = sent ? 0 : (u32)GetMessageTime();
    g_away_told.at = away_moment(now, ticks, posted, g_away_told.last);
    g_away_told.last = g_away_told.at;
    g_away_told.late = (i32)(ticks - posted);
    g_away_told.timed = posted != 0;
    g_away_told.used = posted && (g_away_told.at != now || ticks == posted);
}

// Nobody of this account at the PC (keep.cpp): what it changes is said in the log and looked at by the sound's and the
// webcam's threads at once.
static void rr_away_apply()
{
    LONG off = g_away.locked || g_away.gone;
    i64 at = g_away_told.at;
    g_away_told.at = 0;
    if (off && !g_away_off) {
        InterlockedIncrement(&g_away_count);
        InterlockedExchange64(&g_away_at, at ? at : qpc_100ns());
    }
    if (InterlockedExchange(&g_away_off, off) == off) return;
    if (at && g_away_told.timed)
        log_line("recorder: Windows' notice was %d ms old by its own time%s", g_away_told.late,
                 g_away_told.used ? "" : ", which can't be right: the moment it's handled counts");
    else if (at)
        log_line("recorder: Windows' notice has no time of its own: the moment it's handled counts");
    if (off)
        log_line("recorder: %s: no mic, webcam%s until that ends",
                 g_away.gone ? "this account isn't on screen" : "the PC is locked",
                 AWAY_STOPS_APPS ? " or apps' sound" : "");
    else
        log_line("recorder: this account is at the PC again: mic, webcam and apps' sound as set");
    audio_wake();
    cam_worker_wake();
}

static HWND g_away_hwnd;  // the window that hears the notices, 0 while there is none
static bool g_away_heard; // and they come

// Once a second, and first as the recorder starts. Windows is only asked while there is something to find out: no
// notices yet (its service can start after Rekodr), or an account that is away. A test copy doesn't look: it records
// no mic and no webcam, and its tests run on a locked PC too.
static void rr_away_tick(bool first)
{
    if (is_test_copy()) return;
    bool set = first || !g_away_heard;
    if (!g_away_heard && g_away_hwnd)
        g_away_heard = WTSRegisterSessionNotification(g_away_hwnd, NOTIFY_FOR_THIS_SESSION) != 0;
    if (first && !g_away_heard)
        log_line("recorder: Windows doesn't tell of locking yet (%lu): asked each second", GetLastError());
    if (!set && !away_mics()) return;
    i32 state = WTSActive;
    LONG flags = (LONG)WTS_SESSIONSTATE_UNKNOWN;
    bool told = away_ask(&state, &flags);
    away_answer(&g_away, told, state, flags, set, GetTickCount64());
    rr_away_apply();
}

// Once a second: the Front window's line, seen.txt, the plugins, an unread markers.tsv, settings that couldn't be read,
// and hotkeys another program has
static void rr_tick()
{
    static u64 last;
    u64 ms = GetTickCount64();
    if (ms - last < 1000) return;
    last = ms;
    if (rr_reread_due()) rr_reread();
    rr_away_tick(false);
    audio_front_tick();
    plugins_tick();
    rr_tell_plugins();
    rr_tell_am();
    if (!is_test_copy() && !InterlockedCompareExchange(&g_rr.keys_off, 0, 0))
        hotkeys_retry(g_app.config, g_app.msg_hwnd, g_app.audio.game.s, ms);
    rr_tell_refused();
    markers_retry();
}

// Sleep and the end of the Windows session are told only to top-level windows: a hidden one hears them, and the
// layers' held lines end then, not where the recorder next starts. The end is the session's WM_ENDSESSION: the query
// before it can still be turned down by another program. It hears the lock and a switch to another account too.
static LRESULT rr_power_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    AwayState what = g_away;
    if (msg == WM_WTSSESSION_CHANGE && away_notice(&what, wp, 0)) rr_away_told();
    if (msg == WM_POWERBROADCAST && wp == PBT_APMSUSPEND) log_line("recorder: going to sleep");
    if (msg == WM_POWERBROADCAST && wp == PBT_APMRESUMEAUTOMATIC) log_line("recorder: woke up");
    if ((msg == WM_POWERBROADCAST && wp == PBT_APMSUSPEND) || (msg == WM_ENDSESSION && wp))
        layers_close_held(now_us());
    if (msg == WM_WTSSESSION_CHANGE && away_notice(&g_away, wp, GetTickCount64())) rr_away_apply();
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// A hotkey's action or a pipe client's command: the recorder runs `mark` and `gsi-dump` itself; main runs the rest
// while it is up, told `from` (one word: "hotkey", "pipe:<client>", "command-line") for its log and when it was asked
// for (at_us, 0 = now). While it is down the recorder runs a save itself and drops anything else.
static void rr_run(const char *command, const char *from, i64 at_us)
{
    if (!command || !command[0]) return;
    char cmd[1024];
    str_set(cmd, command);
    char *arg = strchr(cmd, ' ');
    if (arg) *arg++ = 0;
    else arg = cmd + strlen(cmd);
    if (!strcmp(cmd, "mark")) {
        marker_command(trim(arg));
        return;
    }
    if (!strcmp(cmd, "gsi-dump")) {
        automarks_gsi_dump();
        return;
    }
    char line[1100];
    snprintf(line, sizeof line, "do %lld %s\t%s", at_us, from, command);
    if (g_rr.main_up && link_send(&g_rr.link, line)) return;
    if (strcmp(cmd, "save")) {
        log_line("recorder: \"%s\" (%s) dropped: it needs main, which is down", cmd, from);
        return;
    }
    log_line("recorder: \"%s\" (%s) while main is down", command, from);
    g_asked_us = at_us;
    save_command(trim(arg));
    g_asked_us = 0;
}

// Windows' own, but for a test
static decltype(&AllowSetForegroundWindow) g_front_give = AllowSetForegroundWindow;

// The action of a hotkey pressed at at_us: "timeline" from a game is the quick save. Windows lets only the program that
// got the key press come to the front, which is the recorder, so it hands that to main for an action that opens main's
// window.
static void rr_hotkey_run(const char *action, i64 at_us)
{
    if (!action) return;
    if (!strcmp(action, "timeline")) action = "quick";
    size_t n = strcspn(action, " ");
    static const char *const OPENS[] = {"open", "quick", "options", "edit"};
    for (const char *opens : OPENS) {
        if (strlen(opens) != n || strncmp(action, opens, n)) continue;
        DWORD pid = (DWORD)g_rr.main_pid; // 0 when main has gone
        if (g_rr.main_up && pid && !g_front_give(pid))
            log_line("hotkeys: Windows won't let \"%s\" come to the front (error %lu)", action, GetLastError());
    }
    rr_run(action, "hotkey", at_us);
}

// A command on the recorder's queue: a pipe client's ("<client>\t<command>") or main's command line's.
static void rr_command_event(const Event &e)
{
    if (e.a != CMD_FROM_PIPE) {
        rr_run(e.text, "command-line", e.b);
        return;
    }
    char from[48] = "pipe:";
    const char *tab = strchr(e.text, '\t');
    if (!tab) return;
    i32 n = (i32)(tab - e.text);
    if (n > (i32)sizeof from - 6) n = (i32)sizeof from - 6;
    memcpy(from + 5, e.text, (size_t)n);
    from[5 + n] = 0;
    rr_run(tab + 1, from, e.b);
}

// Tells main who is on the pipe when that changed: Options > Integrations shows it.
static void rr_tell_clients()
{
    if (!g_rr.main_up) return;
    LONG keys = pipe_clients("streamdeck"), all = pipe_clients(0);
    if (keys == g_rr.told_keys && all == g_rr.told_all) return;
    char line[48];
    snprintf(line, sizeof line, "clients %ld %ld", keys, all);
    if (!link_send(&g_rr.link, line)) return;
    InterlockedExchange(&g_rr.told_keys, keys);
    InterlockedExchange(&g_rr.told_all, all);
}

static LRESULT rr_wndproc_body(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_APP_EVENT: return 0; // drained by the loop
    case WM_HOTKEY: {
        i64 at = posted_us(now_us(), GetTickCount(), (u32)GetMessageTime());
        rr_hotkey_run(hotkey_pressed(hwnd, g_app.config, hotkey_of(wp), at), at);
        return 0;
    }
    case WM_TIMER:
        if (wp == TIMER_HOLD) rr_hotkey_run(hotkey_hold_tick(hwnd, g_app.config), g_hotkey_hold.at_us);
        return 0;
    case WM_APP_CONFIG:
        rr_reread();
        if (g_rr.reread) rr_follow_settings(); // a changed step-down all the same
        return 0;
    case WM_APP_KEYS: rr_hotkeys(); return 0;
    case WM_APP_MAIN_GONE:
        g_rr.main_up = false;
        g_rr.au_live = false;
        // The settings as main last wrote them: hotkeys, sounds, the save folder, with every hotkey taken again
        // (Options may have been taking one's keys). Main's webcam want isn't followed: in Games only the camera
        // stops until main is back.
        InterlockedExchange(&g_rr.keys_off, 0);
        rr_reread();
        if (g_rr.reread) rr_hotkeys();
        if (g_app.config.record_mode == RECORD_GAMES) webcam_stop_alone();
        return 0;
    case WM_APP_MAIN_BACK: g_rr.main_up = true; return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static LONG WINAPI rr_on_crash(EXCEPTION_POINTERS *info)
{
    u32 code = (u32)info->ExceptionRecord->ExceptionCode;
    log_line("recorder: crashed (0x%08x at %p) on thread %lu", code, info->ExceptionRecord->ExceptionAddress,
             GetCurrentThreadId());
    Path dump = diag_dump(info, L"crash");
    log_line("dump: %ls", dump.s);
    if (code != EXCEPTION_STACK_OVERFLOW) {
        log_line("recorder: it was at:");
        diag_log_stack(GetCurrentThread(), *info->ContextRecord, false);
    }
    log_flush();
    diag_report(info, L"crash");
    log_flush();
    return EXCEPTION_EXECUTE_HANDLER; // main sees the exit and starts a new recorder
}

// Whether the recorder records the test picture: asked to, or in any test copy, which never records the screen
static bool rr_wants_test_source(const char *args) { return strstr(args, "--test-source") || test_picture_only(); }

// Whether the recorder records video at all: the real Rekodr always, a test copy only when asked for the test
// picture (--test-source) or with test_record = true. Otherwise it writes no buffer.
static bool rr_records_video(const Config &c, const char *args)
{
    return capture_allowed(c) || strstr(args, "--test-source");
}

// Whether the player has recording off as the recorder starts (sup_command): main's "pause" line comes only once it
// is connected, and the audio watcher starts before that.
static bool rr_starts_paused(const char *args) { return strstr(args, "--paused") != 0; }

// `rekodr.exe record [--test-source] [--paused]`. Returns the exit code.
static int record_main(const char *args)
{
    g_diag_role = L"record-";
    g_rr.test_source = rr_wants_test_source(args);
    wchar_t mutex_name[64] = L"Local\\rekodr.record";
    if (u32 h = test_home_hash()) swprintf(mutex_name, COUNT(mutex_name), L"Local\\rekodr.record.%08x", h);
    HANDLE single = CreateMutexW(0, TRUE, mutex_name);
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0; // one is running: main finds it

    paths_init(&g_app.paths);
    proc_init(); // its children (a save's export workers, the plugins) end with it
    log_open(g_app.paths.local_dir, L"record");
    diag_init();
    SetUnhandledExceptionFilter(rr_on_crash);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    signal(SIGABRT, [](int) { log_line("recorder: abort() called"); __debugbreak(); });
    _set_invalid_parameter_handler([](const wchar_t *, const wchar_t *, const wchar_t *, unsigned, uintptr_t) {
        log_line("recorder: a C runtime function was given a bad argument");
        __debugbreak();
    });
    _set_purecall_handler([] { log_line("recorder: pure virtual call"); __debugbreak(); });
    if (!rr_settings_start(REC_SETTINGS_WAIT_MS)) { // main starts another
        log_flush();
        ReleaseMutex(single);
        return REC_NO_SETTINGS;
    }
    g_rr.records = rr_records_video(g_app.config, args);
    g_dev = g_app.config.dev_log || dev_env();
    {
        char build[96];
        rec_build(build, sizeof build);
        log_line("recorder: starting: %s, pid %lu", build, GetCurrentProcessId());
    }
    diag_watchdog_start();

    wchar_t cls[64] = L"rekodr.record";
    if (u32 h = test_home_hash()) swprintf(cls, COUNT(cls), L"rekodr.record.%08x", h);
    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = diag_wndproc<rr_wndproc_body>;
    wc.hInstance = GetModuleHandleW(0);
    wc.lpszClassName = cls;
    RegisterClassExW(&wc);
    g_app.msg_hwnd = CreateWindowExW(0, cls, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, 0, wc.hInstance, 0);
    CHECK(g_app.msg_hwnd, "the recorder's message window couldn't be created (%d)", (int)GetLastError());
    {
        WNDCLASSEXW pc = {sizeof pc};
        pc.lpfnWndProc = diag_wndproc<rr_power_proc>;
        pc.hInstance = wc.hInstance;
        wchar_t pcls[64];
        swprintf(pcls, COUNT(pcls), L"%s.power", cls);
        pc.lpszClassName = pcls;
        RegisterClassExW(&pc);
        g_away_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, pcls, L"", WS_POPUP, 0, 0, 0, 0, 0, 0, wc.hInstance, 0);
        if (!g_away_hwnd)
            log_line("recorder: the power window couldn't be created (%d); sleep isn't heard", (int)GetLastError());
    }
    rr_away_tick(true); // before any sound or webcam starts

    g_rec.wake = CreateEventW(0, FALSE, FALSE, 0);
    g_rec.stop = CreateEventW(0, TRUE, FALSE, 0);
    g_rec.detect_done = CreateEventW(0, TRUE, FALSE, 0);
    g_rr.stop = CreateEventW(0, TRUE, FALSE, 0);
    CHECK(g_rec.wake && g_rec.stop && g_rec.detect_done && g_rr.stop, "CreateEvent failed (%d)", (int)GetLastError());
    link_init(&g_rr.link);
    config_buffer_follow(&g_app.config, config_default_buffer_dir(g_app.paths), buffer_drive_present);
    if (rr_starts_paused(args)) keep_set(KEEP_PAUSED, true);
    rr_follow_start();
    busy_apply();
    automarks_apply();
    achievements_apply();
    rr_start_workers();
    pipe_start();
    HANDLE pipe = thread_start(rr_pipe_thread, 0);
    HANDLE beat = thread_start(rr_beat_thread, 0);

    // Until main says quit: events from the workers go to main (and the ones that tell a state are kept for a main
    // that connects later); the recorder's own saves and the pipe's commands are followed here.
    MSG msg;
    while (WaitForSingleObject(g_rr.stop, 0) != WAIT_OBJECT_0) {
        diag_beat();
        g_diag.waiting = 1;
        DWORD r = MsgWaitForMultipleObjects(1, &g_rr.stop, FALSE, 1000, QS_ALLINPUT);
        diag_beat();
        g_diag.waiting = 0;
        if (r == WAIT_OBJECT_0) break;
        while (PeekMessageW(&msg, 0, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (g_rr.main_up && InterlockedExchange(&g_rr.au_reset, 0)) rr_audio_replay();
        Event e;
        while (event_take(&e)) {
            if (e.kind == EV_RECORDER) {
                rr_apply(e);
                rr_keep_state(e);
                if (g_rr.link.h) rr_send_event(e);
            } else if (e.kind == EV_SAVE) {
                save_on_event(e);
            } else if (e.kind == EV_LOG) {
                log_line("%s", e.text);
            } else if (e.kind == EV_AUDIO) {
                rr_follow_event(e);
                rr_audio_event(e);
            } else if (e.kind == EV_AUTOMARKS) {
                rr_tell_am();
            } else if (e.kind == EV_COMMAND) {
                rr_command_event(e);
            } else if (e.kind == EV_MARKER) {
                rr_marker(e);
            }
        }
        rr_follow_pause(); // the player's pause, or Games only waiting, as the watcher last looked
        rr_tell_wait();
        rr_tick();
        if (!g_rr.main_up) pipe_publish(); // the pipe's state, while main isn't there to make it
        rr_tell_clients();
    }

    log_line("recorder: quitting");
    u64 qt = GetTickCount64(), q0 = qt;
    auto step = [&](const char *what) {
        u64 now = GetTickCount64();
        if (now - qt >= 200) log_line("recorder: %s took %llu ms to stop", what, now - qt);
        qt = now;
    };
    audio_stop(); // first, so no stream starts while the rest stops
    step("audio");
    SetEvent(g_rec.stop);
    if (g_rec.recorder_thread && WaitForSingleObject(g_rec.recorder_thread, 10000) != WAIT_OBJECT_0)
        log_line("recorder: thread didn't stop in time");
    step("recording");
    if (g_rec.prune_thread) WaitForSingleObject(g_rec.prune_thread, 5000);
    step("pruner");
    cam_worker_stop();
    step("webcam");
    save_stop();
    step("saves");
    pipe_stop();
    WaitForSingleObject(pipe, 2000);
    WaitForSingleObject(beat, 2000);
    step("pipe");
    if (!is_test_copy()) hotkeys_clear(g_app.msg_hwnd);
    busy_stop();
    step("busy");
    automarks_stop();
    step("automarks");
    achievements_stop();
    step("achievements");
    markers_retry(MARKERS_QUIT_MS);
    step("markers");
    layers_close_held(now_us());
    step("layers");
    log_line("recorder: stopped in %llu ms", GetTickCount64() - q0);
    log_flush();
    ReleaseMutex(single);
    // A normal end waits on the camera driver's own clean-up, which a thread hung in it can hold forever
    if (g_cam_hung) TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Main's side: the supervisor thread starts the recorder, or finds the one running, and keeps it going.

struct Supervisor {
    HANDLE   thread;
    HANDLE   stop;          // manual-reset: Rekodr is quitting
    RecLink  link;
    HANDLE   process;       // the recorder connected to, or being started
    DWORD    pid;
    volatile LONG captures; // it runs a capture (bufmove waits for its hold)
    bool     test_source;   // start it with --test-source (tests)
    volatile LONG stepdown; // SUP_STEP_*, 0 = as set
    bool     told_fallback; // the toast for a step-down or a fallback was shown (once a run)
    i32      in_a_row;      // deaths without a calm run between them, for the backoff and the step-down
    i64      gap_from_us;   // a recorder died while recording: video stops here, until a newer run records
    char     gap_after[64]; // the newest run when it died; the gap ends at the first frame of a run after it
    char     gap_why[64];
    bool     recording;
    volatile i64 flush_us;  // a save waits for the video up to this time: the recorder is asked to write it now
    volatile LONG config_serial; // bumped when config.ini changes (recorder_config_changed): the recorder reads it
    volatile LONG keys_off;      // Options is taking a hotkey's keys: the recorder drops the hotkeys meanwhile
    void (*spawned)();           // tests: called just after a recorder is started
};
static Supervisor g_sup;

// On the last step-down: as main told the recorder, and in main as it has counted
static bool rec_cpu_only()
{
    return InterlockedCompareExchange(&g_rr.step, 0, 0) >= SUP_STEP_CPU ||
           InterlockedCompareExchange(&g_sup.stepdown, 0, 0) >= SUP_STEP_CPU;
}

// Main's marker changes for the recorder (markers_changed_locked), oldest first, kept until one takes them
enum { SUP_TELL_MAX = 64 };
static struct {
    SRWLOCK lock;
    i32     from, count;
    char    lines[SUP_TELL_MAX][1100];
} g_sup_tell;

// g_markers_tell in main. Any thread.
static void sup_marker_tell(const char *line)
{
    AcquireSRWLockExclusive(&g_sup_tell.lock);
    if (g_sup_tell.count == SUP_TELL_MAX) {
        log_line("markers: a change dropped, the recorder took none of the last %d", SUP_TELL_MAX);
        g_sup_tell.from = (g_sup_tell.from + 1) % SUP_TELL_MAX;
        g_sup_tell.count--;
        InterlockedDecrement(&g_markers_unsent);
    }
    str_set(g_sup_tell.lines[(g_sup_tell.from + g_sup_tell.count++) % SUP_TELL_MAX], line);
    InterlockedIncrement(&g_markers_unsent);
    ReleaseSRWLockExclusive(&g_sup_tell.lock);
}

// A command line's command the recorder runs (rr_run): sent to it, and a toast it shows may come to the front.
// False when no recorder is there. Main thread.
static bool recorder_run(const char *command)
{
    char line[1100];
    snprintf(line, sizeof line, "run %s", command);
    AllowSetForegroundWindow(g_sup.pid);
    if (link_send(&g_sup.link, line)) return true;
    log_line("recorder: \"%.*s\" not sent: the recorder is down", (int)strcspn(command, " "), command); // no note
    return false;
}

// The `mark` command, from the command line: the recorder runs it. While no recorder is there, main makes a plain
// one itself, told to the recorder when one comes (`ask` is dropped: its toast is the recorder's). Main thread.
static void recorder_mark(const char *arg)
{
    char command[1100];
    snprintf(command, sizeof command, "mark %s", arg);
    if (recorder_run(command) || !strcmp(arg, "ask") || !keep_on()) return;
    u8 colour;
    char note[256];
    marker_args(arg, &colour, note);
    markers_add(now_us(), colour, note);
    sound_event(SOUND_MARKER);
    log_line("markers: %s%s, while the recorder is down", MARKER_COLOURS[colour].name, note[0] ? ", with a note" : "");
}

static bool rec_captures() { return g_rec.recorder_thread || InterlockedCompareExchange(&g_sup.captures, 0, 0); }

// What main tells the recorder, the lines that changed since the last call (all of them after `reset`): config.ini
// changed (recorder_config_changed), the step-down, the player's own pause, a buffer move's hold, and a save's
// flush.
static void sup_push(bool reset)
{
    static LONG sent_config, sent_step, sent_hold, sent_keys_off;
    static i32 sent_paused;
    static i64 sent_flush;
    LONG config = InterlockedCompareExchange(&g_sup.config_serial, 0, 0);
    LONG step = InterlockedCompareExchange(&g_sup.stepdown, 0, 0);
    LONG hold = InterlockedCompareExchange(&g_buffer_hold, 0, 0);
    AcquireSRWLockShared(&g_rec.lock);
    i32 paused = g_rec.paused ? 1 : 0;
    ReleaseSRWLockShared(&g_rec.lock);
    i64 flush = InterlockedCompareExchange64(&g_sup.flush_us, 0, 0);
    LONG keys_off = InterlockedCompareExchange(&g_sup.keys_off, 0, 0);
    if (reset) pipe_state_resend();
    char line[48];
    if ((reset || config != sent_config) && link_send(&g_sup.link, "config")) sent_config = config;
    snprintf(line, sizeof line, "step %ld", step);
    if ((reset || step != sent_step) && link_send(&g_sup.link, line)) sent_step = step;
    snprintf(line, sizeof line, "pause %d", paused);
    if ((reset || paused != sent_paused) && link_send(&g_sup.link, line)) sent_paused = paused;
    snprintf(line, sizeof line, "hold %ld", hold);
    if ((reset || hold != sent_hold) && link_send(&g_sup.link, line)) sent_hold = hold;
    snprintf(line, sizeof line, "flush %lld", (long long)flush);
    if (flush != sent_flush && link_send(&g_sup.link, line)) sent_flush = flush;
    snprintf(line, sizeof line, "keys %d", keys_off ? 0 : 1);
    if ((reset || keys_off != sent_keys_off) && link_send(&g_sup.link, line)) sent_keys_off = keys_off;
    for (;;) {
        char tell[1100];
        AcquireSRWLockShared(&g_sup_tell.lock);
        bool any = g_sup_tell.count > 0;
        if (any) str_set(tell, g_sup_tell.lines[g_sup_tell.from]);
        ReleaseSRWLockShared(&g_sup_tell.lock);
        if (!any || !link_send(&g_sup.link, tell)) break;
        AcquireSRWLockExclusive(&g_sup_tell.lock); // only this thread takes them, so the first is still this one
        g_sup_tell.from = (g_sup_tell.from + 1) % SUP_TELL_MAX;
        g_sup_tell.count--;
        ReleaseSRWLockExclusive(&g_sup_tell.lock);
        InterlockedExchange64(&g_markers_settle_ms, (LONG64)GetTickCount64() + 2000); // the recorder writes it then
        InterlockedDecrement(&g_markers_unsent);
    }
}

static void sup_post(i64 sub, i64 b, const char *text)
{
    Event e = {};
    e.kind = EV_RECORDER;
    e.a = sub;
    e.b = b;
    str_set(e.text, text);
    event_post(e);
}

static bool sup_stopping() { return WaitForSingleObject(g_sup.stop, 0) == WAIT_OBJECT_0; }

// Where the video of `run` (a folder under <buffer>\video) ends on the wall clock, as its list.csv has it; 0 when
// it can't be told.
static i64 sup_run_end_us(const Path &buffer, const char *run)
{
    wchar_t wrun[64];
    utf8_to_wide(run, wrun, COUNT(wrun));
    Path dir = path_join(path_join(buffer, L"video"), wrun);
    i64 anchor = run_anchor(dir);
    ListLine last;
    return anchor && list_last(dir, &last) && last.end > 0 ? anchor + secs_to_us(last.end) : 0;
}

// The run's first frame on the wall clock (its anchor.txt); 0 when it isn't there yet.
static i64 sup_run_start_us(const Path &buffer, const char *run)
{
    wchar_t wrun[64];
    utf8_to_wide(run, wrun, COUNT(wrun));
    return run_anchor(path_join(path_join(buffer, L"video"), wrun));
}

static void sup_gap_write(const Path &buffer, i64 from, i64 to, const char *why)
{
    log_line("recorder: gap in the video: %.1f s (%s)", (to - from) / 1e6, why);
    AcquireSRWLockExclusive(&g_gaps_lock);
    FILE *f = _wfopen(path_join(buffer, L"gaps.tsv").s, L"ab");
    if (f) {
        fprintf(f, "%lld\t%lld\t%s\n", (long long)from, (long long)to, why);
        fclose(f);
    }
    ReleaseSRWLockExclusive(&g_gaps_lock);
    if (!f) log_line("recorder: couldn't add the gap to gaps.tsv (%d)", errno);
}

// A line from the recorder.
static void sup_line(char *line, LONG *beat, u64 *beat_moved)
{
    if (!strncmp(line, "hb ", 3)) {
        LONG b = atol(line + 3);
        if (b != *beat) {
            *beat = b;
            *beat_moved = GetTickCount64();
        }
    } else if (!strncmp(line, "held ", 5)) {
        InterlockedExchange(&g_rec_held, atol(line + 5));
    } else if (!strncmp(line, "ev ", 3)) {
        char *p = line + 3, *end;
        i64 a = _strtoi64(p, &end, 10);
        i64 b = _strtoi64(end, &end, 10);
        if (*end == ' ') end++;
        if (a == REC_STARTED) g_sup.recording = true;
        else if (a == REC_STOPPED) g_sup.recording = false;
        sup_post(a, b, end);
    } else if (!strncmp(line, "au ", 3)) { // the watcher's event (audio.cpp)
        char *p = line + 3, *end;
        Event e = {};
        e.kind = EV_AUDIO;
        e.a = _strtoi64(p, &end, 10);
        e.b = _strtoi64(end, &end, 10);
        if (*end == ' ') end++;
        str_set(e.text, end);
        event_post(e);
    } else if (!strncmp(line, "wait ", 5)) { // Games only, waiting for a game
        keep_set(KEEP_WAITING, atoi(line + 5) != 0);
    } else if (!strncmp(line, "am ", 3)) { // each game's Auto markers state, for Options
        char *p = line + 3;
        for (i32 g = 0; g < AMG_COUNT; g++) InterlockedExchange(&g_am.state[g], strtol(p, &p, 10));
        Event e = {};
        e.kind = EV_AUTOMARKS;
        event_post(e);
    } else if (!strncmp(line, "rustbind ", 9)) { // a Rust bind's state, for Options
        char *p = line + 9;
        i32 i = (i32)strtol(p, &p, 10);
        RustBindView v = {};
        v.show = (i32)strtol(p, &p, 10);
        char *f[2] = {};
        if (*p == '\t' && i >= 0 && i < RUST_BIND_COUNT) {
            i32 nf = split_tabs(p + 1, f, 2);
            str_set(v.key, f[0]);
            str_set(v.line, nf == 2 ? f[1] : "");
            AcquireSRWLockExclusive(&g_rust_lock);
            g_rust_view[i] = v;
            ReleaseSRWLockExclusive(&g_rust_lock);
            event_post(Event{}); // Options shows it
        }
    } else if (!strncmp(line, "plug ", 5)) { // a plugin's state, for Options
        char *folder = strchr(line + 5, '\t'), *why = folder ? strchr(folder + 1, '\t') : 0;
        if (why) {
            *folder++ = 0;
            *why++ = 0;
            plugin_state_told(folder, (PluginState)atoi(line + 5), why);
        }
    } else if (!strncmp(line, "refused ", 8)) { // the hotkeys whose keys another program has
        sup_post(REC_KEYS, 0, line + 8);
    } else if (!strncmp(line, "do ", 3)) { // a hotkey's action or a client's: "do <when, us> <from>\t<command>"
        Event e = {};
        e.kind = EV_COMMAND;
        e.a = CMD_FROM_RECORDER;
        char *p = line + 3;
        e.b = strtoll(p, &p, 10);
        str_set(e.text, *p == ' ' ? p + 1 : p);
        event_post(e);
    } else if (!strncmp(line, "clients ", 8)) {
        long keys = 0, all = 0;
        sscanf_s(line + 8, "%ld %ld", &keys, &all);
        InterlockedExchange(&g_pipe.seen_keys, keys);
        InterlockedExchange(&g_pipe.seen_all, all);
        event_post(Event{}); // wakes the window: Integrations shows who is connected
    }
}

// The newest run folder under <buffer>ideo (runs are named by their start time); "" when there's none.
static void sup_newest_run(const Path &buffer, char *out, i32 cap)
{
    out[0] = 0;
    if (!buffer.s[0]) return;
    wchar_t newest[64] = {};
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(path_join(path_join(buffer, L"video"), L"*").s, FindExInfoBasic, &fd,
                                FindExSearchNameMatch, 0, 0);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.' &&
            wcslen(fd.cFileName) < COUNT(newest) && wcscmp(fd.cFileName, newest) > 0)
            wcscpy_s(newest, fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    wide_to_utf8(newest, out, cap);
}

static Path sup_buffer()
{
    AcquireSRWLockShared(&g_rec.lock);
    Path buffer = g_rec.settings.buffer_dir;
    ReleaseSRWLockShared(&g_rec.lock);
    return buffer;
}

// Whether the recorder's video is still being written: its newest run's list grew within SUP_SILENT_MS. `list` is that
// list once found (an empty path: find it).
static bool sup_video_moving(Path *list)
{
    if (!list->s[0]) {
        char run[64];
        Path buffer = sup_buffer();
        sup_newest_run(buffer, run, sizeof run);
        if (!run[0]) return false;
        wchar_t w[64];
        utf8_to_wide(run, w, COUNT(w));
        *list = path_join(path_join(path_join(buffer, L"video"), w), L"list.csv");
    }
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(list->s, GetFileExInfoStandard, &fa)) return false;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    i64 age_us = filetime_to_us(now) - filetime_to_us(fa.ftLastWriteTime);
    return age_us >= 0 && age_us < (i64)SUP_SILENT_MS * 1000;
}

// Main's looks at the recorder's beat
struct SupLooks {
    u64 last;  // the last one
    u64 fresh; // the latest that came late, from which the silence counts
    i32 late;  // how many did since the beat last moved on
};

// Main looks at the recorder: how long it has been silent, when its beat last moved on at `beat_moved`. GetTickCount64
// goes on while the PC sleeps and both processes stand still, so after a late look the silence counts from now. Only
// SUP_LATE_LOOKS times until the beat moves on: a recorder that hangs is ended also when main keeps being held up.
static u64 sup_silent(SupLooks *l, u64 beat_moved, u64 now)
{
    if (beat_moved > l->fresh) l->late = 0;
    if (now - l->last > SUP_LATE_MS && l->late < SUP_LATE_LOOKS) {
        l->fresh = now;
        l->late++;
    }
    l->last = now;
    return now - (l->fresh > beat_moved ? l->fresh : beat_moved);
}

// A dump of the recorder before main ends it, in the local folder: every thread's stack and the memory it points to
static void sup_hang_dump()
{
    if (!g_sup.process) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf(name, 64, L"record-hang-%04d%02d%02d-%02d%02d%02d.dmp", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    Path dump = path_join(g_app.paths.local_dir, name);
    HANDLE f = CreateFileW(dump.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    if (f == INVALID_HANDLE_VALUE) {
        log_line("recorder: couldn't write the recorder's dump to %ls (%lu)", dump.s, GetLastError());
        return;
    }
    MINIDUMP_TYPE type = (MINIDUMP_TYPE)(MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo |
                                         MiniDumpWithUnloadedModules | MiniDumpWithHandleData);
    bool ok = MiniDumpWriteDump(g_sup.process, GetProcessId(g_sup.process), f, type, 0, 0, 0) != 0;
    DWORD e = GetLastError();
    CloseHandle(f);
    if (ok) {
        log_line("recorder: dump: %ls", dump.s);
    } else {
        log_line("recorder: couldn't write the recorder's dump (0x%08lx)", e);
        DeleteFileW(dump.s);
    }
}

// The gap waiting for its end is kept in <buffer>\gaps.pending (from, after and why, tab-separated), so a main
// started after this one ends it.
static void sup_gap_keep(const Path &buffer)
{
    Path p = path_join(buffer, L"gaps.pending");
    if (!g_sup.gap_from_us) {
        DeleteFileW(p.s);
        return;
    }
    FILE *f = file_new(p);
    if (!f) return;
    fprintf(f, "%lld\t%s\t%s\n", (long long)g_sup.gap_from_us, g_sup.gap_after, g_sup.gap_why);
    file_new_done(f, p);
}

static void sup_gap_load()
{
    char *text = read_file(path_join(sup_buffer(), L"gaps.pending").s, 0);
    if (!text) return;
    char *after = strchr(text, '\t'), *why = after ? strchr(after + 1, '\t') : 0;
    if (why) {
        *after++ = 0;
        *why++ = 0;
        why[strcspn(why, "\r\n")] = 0;
        g_sup.gap_from_us = _atoi64(text);
        str_set(g_sup.gap_after, after);
        str_set(g_sup.gap_why, why);
    }
    free(text);
}

// A gap waiting for its end: the first frame of a run newer than the one that died, once its anchor.txt is there
// (a second or more after the run starts, while the capture opens).
static void sup_gap_try()
{
    if (!g_sup.gap_from_us) return;
    Path buffer = sup_buffer();
    char run[64];
    sup_newest_run(buffer, run, sizeof run);
    if (!run[0] || strcmp(run, g_sup.gap_after) <= 0) return;
    i64 to = sup_run_start_us(buffer, run);
    if (!to) return;
    if (to > g_sup.gap_from_us) sup_gap_write(buffer, g_sup.gap_from_us, to, g_sup.gap_why);
    g_sup.gap_from_us = 0;
    sup_gap_keep(buffer);
}

// The recorder's command line: whether it records the test picture, and whether the player has recording off.
static void sup_command(const wchar_t *exe, wchar_t *out, i32 cap)
{
    AcquireSRWLockShared(&g_rec.lock);
    bool paused = g_rec.paused;
    ReleaseSRWLockShared(&g_rec.lock);
    swprintf(out, cap, L"\"%s\" record%s%s", exe, g_sup.test_source ? L" --test-source" : L"",
             paused ? L" --paused" : L"");
}

// Windows didn't start the recorder: main hears why it isn't recording. Returns the wait before the next try.
static u32 sup_not_started(DWORD error)
{
    log_line("recorder: couldn't be started (%lu)", error);
    char msg[96];
    snprintf(msg, sizeof msg, "Windows couldn't start the recorder (%lu)", error);
    sup_post(REC_ERROR, 0, msg);
    return 5000;
}

// Starts `rekodr.exe record`, outside the job object main's children are in. Not while an update is rolled back: the
// rollback ends the recorder, which writes the local folder's files too, and the version before starts its own.
// Returns the wait before another try, 0 when it started.
static u32 sup_spawn()
{
    FileChange change;
    if (!change.ok) return 5000;
    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 48];
    GetModuleFileNameW(0, exe, MAX_PATH);
    sup_command(exe, cmd, COUNT(cmd));
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi = {};
    // Main may itself be in a job (a launcher's, a terminal's): break away from it when that's allowed
    bool ok = CreateProcessW(exe, cmd, 0, 0, FALSE, CREATE_BREAKAWAY_FROM_JOB, 0, 0, &si, &pi) ||
              CreateProcessW(exe, cmd, 0, 0, FALSE, 0, 0, 0, &si, &pi);
    if (!ok) return sup_not_started(GetLastError());
    CloseHandle(pi.hThread);
    if (g_sup.process) CloseHandle(g_sup.process);
    g_sup.process = pi.hProcess;
    g_sup.pid = pi.dwProcessId;
    return 0;
}

// The recorder's pid, 0 while none is running; for the soak samples (diag.cpp)
static DWORD recorder_pid() { return g_sup.process ? g_sup.pid : 0; }

static bool sup_connect()
{
    wchar_t name[64];
    rec_pipe_name(name, COUNT(name));
    HANDLE h = pipe_open(name, GENERIC_READ | GENERIC_WRITE, FILE_FLAG_OVERLAPPED);
    if (h == INVALID_HANDLE_VALUE) return false;
    g_sup.link.h = h;
    g_sup.link.n = 0;
    return true;
}

// Ends the connected recorder: asked first when `ask`, else killed. Waits for it.
static void sup_end(bool ask)
{
    if (ask) link_send(&g_sup.link, "quit");
    if (g_sup.process) {
        if (!ask || WaitForSingleObject(g_sup.process, 12000) != WAIT_OBJECT_0) {
            if (ask) log_line("recorder: didn't quit when asked; ending it");
            TerminateProcess(g_sup.process, 1);
            WaitForSingleObject(g_sup.process, 5000);
        }
    }
    link_close(&g_sup.link);
}

// Ends a recorder running without a main (the uninstaller's, once main has gone): asked to quit over its pipe, and
// ended if it hasn't gone in 12 s. Only one run from `exe` or its folder: every copy shares the pipe's name, so one
// from another install is left alone. True when none is left; false when one still runs, or isn't this install's.
static bool rec_end_left(const Path &exe)
{
    wchar_t name[64];
    rec_pipe_name(name, COUNT(name));
    HANDLE h = pipe_open(name, GENERIC_READ | GENERIC_WRITE, 0);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() != ERROR_PIPE_BUSY;
    ULONG pid = 0;
    GetNamedPipeServerProcessId(h, &pid);
    Path image = {};
    DWORD image_len = COUNT(image.s);
    if (HANDLE q = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : 0) {
        if (!QueryFullProcessImageNameW(q, 0, image.s, &image_len)) image.s[0] = 0;
        CloseHandle(q);
    }
    Path dir = exe;
    if (wchar_t *slash = wcsrchr(dir.s, L'\\')) *slash = 0;
    char image8[MAX_PATH * 3], dir8[MAX_PATH * 3];
    wide_to_utf8(image.s, image8, sizeof image8);
    wide_to_utf8(dir.s, dir8, sizeof dir8);
    if (!image.s[0] || (_wcsicmp(image.s, exe.s) && !path_under(image8, dir8))) {
        CloseHandle(h);
        log_line("recorder: one runs from another install (pid %lu, %ls): left alone", pid,
                 image.s[0] ? image.s : L"unknown");
        return false;
    }
    HANDLE proc = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, pid);
    DWORD wrote = 0;
    WriteFile(h, "quit\n", 5, &wrote, 0);
    bool gone = proc && WaitForSingleObject(proc, 12000) == WAIT_OBJECT_0;
    if (proc && !gone) {
        TerminateProcess(proc, 1);
        gone = WaitForSingleObject(proc, 5000) == WAIT_OBJECT_0;
    }
    CloseHandle(h);
    if (proc) CloseHandle(proc);
    log_line("recorder: one ran without a main (pid %lu): %s", pid, gone ? "ended" : "still running");
    return gone;
}

// Whether `run` was being written lately: its folder or its list.csv changed in the last 30 s.
static bool sup_run_lively(const Path &buffer, const char *run)
{
    wchar_t wrun[64];
    utf8_to_wide(run, wrun, COUNT(wrun));
    Path dir = path_join(path_join(buffer, L"video"), wrun);
    i64 newest = 0;
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (GetFileAttributesExW(dir.s, GetFileExInfoStandard, &a)) newest = filetime_to_us(a.ftLastWriteTime);
    if (GetFileAttributesExW(path_join(dir, L"list.csv").s, GetFileExInfoStandard, &a))
        newest = filetime_to_us(a.ftLastWriteTime) > newest ? filetime_to_us(a.ftLastWriteTime) : newest;
    return newest > now_us() - 30000000;
}

// A recorder died (`why`): when footage was being written, the gap starts where the newest run's video ends. Returns
// the wait before the next one starts, and steps the settings down after three deaths in a row, with no run of
// SUP_CALM_MS between them. A step starts the waits and the count over.
static u32 sup_died(const char *why, u64 lived)
{
    // One that dies before a newer run has a frame leaves the gap where it began
    if (!g_sup.gap_from_us) {
        Path buffer = sup_buffer();
        char run[64];
        sup_newest_run(buffer, run, sizeof run);
        if (run[0] && sup_run_lively(buffer, run)) {
            str_set(g_sup.gap_after, run);
            i64 end = sup_run_end_us(buffer, run);
            g_sup.gap_from_us = end ? end : now_us();
            str_set(g_sup.gap_why, why);
            sup_gap_keep(buffer);
        }
    }
    g_sup.recording = false;
    sup_post(REC_STOPPED, 0, ""); // also for one that said its last video was still being written
    char msg[160];
    snprintf(msg, sizeof msg, "the recorder %s: starting it again", why);
    sup_post(REC_ERROR, 0, msg);
    if (lived >= SUP_CALM_MS) g_sup.in_a_row = 0;
    u32 wait = SUP_BACKOFF_MS[g_sup.in_a_row < COUNT(SUP_BACKOFF_MS) ? g_sup.in_a_row : COUNT(SUP_BACKOFF_MS) - 1];
    g_sup.in_a_row++;
    LONG step = InterlockedCompareExchange(&g_sup.stepdown, 0, 0);
    if (g_sup.in_a_row >= SUP_STEP_DEATHS && step < SUP_STEP_CPU) {
        static const char *steps[] = {"the settings as set", "Desktop Duplication", "the other GPU encoder",
                                      "the CPU encoder"};
        InterlockedExchange(&g_sup.stepdown, ++step);
        g_sup.in_a_row = 0;
        wait = SUP_BACKOFF_MS[0];
        log_line("recorder: died 3 times in a row recording with %s: recording with %s until Rekodr restarts or "
                 "the settings change", steps[step - 1], steps[step]);
        sup_post(REC_STEPDOWN, step, steps[step]);
    }
    log_line("recorder: %s; starting it again in %u s", why, wait / 1000);
    return wait;
}

// Whether it died three times in a row on the last step-down
static bool sup_last_step()
{
    return g_sup.stepdown >= SUP_STEP_CPU && g_sup.in_a_row >= SUP_STEP_DEATHS;
}

// A recorder died with `code`, 0 when it hung: sup_died, and whether this version, on trial after an update, goes back
// for it (`back`). On trial the next recorder comes within 5 s, so that it's soon known whether a step-down helps.
static u32 sup_trial_died(const char *why, u64 lived, u32 code, bool *back)
{
    u32 wait = sup_died(why, lived);
    *back = update_recorder_ended(code, sup_last_step());
    return update_trial() && wait > 5000 ? 5000 : wait;
}

// A recorder ended as it couldn't read settings.txt. Returns the wait before the next one starts. Once the tries are
// over it waits here, until Options writes the settings (the serial moves on from `serial`, taken before that recorder
// started) or Rekodr quits: each change gets one more try. Nothing records meanwhile, and Options, the tray and the
// top bar keep saying why, in Games only too, where "Waiting for a game" would stand in its place.
static u32 sup_no_settings(ReadTries *tries, LONG serial)
{
    read_tries_failed(tries, "recorder: settings.txt, for a new recorder,");
    sup_post(REC_ERROR, 0, "settings.txt can't be read; another program may have it open");
    if (!tries->over) return 1000;
    sup_post(REC_STOPPED, 0, "");
    InterlockedExchange(&g_keep.no_recorder, 1);
    while (InterlockedCompareExchange(&g_sup.config_serial, 0, 0) == serial &&
           WaitForSingleObject(g_sup.stop, 250) != WAIT_OBJECT_0) {}
    InterlockedExchange(&g_keep.no_recorder, 0);
    return 0;
}

static DWORD WINAPI sup_thread(void *)
{
    sup_gap_load();
    u32 wait = 0;
    bool back = false;
    ReadTries tries = {}; // at settings.txt, by recorders that start
    while (!sup_stopping()) {
        if (wait && WaitForSingleObject(g_sup.stop, wait) == WAIT_OBJECT_0) break;
        wait = 0;
        // The recorder running already (left by a main that crashed), else a new one
        bool started = false;
        LONG serial = InterlockedCompareExchange(&g_sup.config_serial, 0, 0);
        if (!sup_connect()) {
            wait = sup_spawn();
            if (wait) continue;
            started = true;
            if (g_sup.spawned) g_sup.spawned();
            u64 until = GetTickCount64() + 10000;
            while (!sup_connect() && !sup_stopping() && GetTickCount64() < until &&
                   WaitForSingleObject(g_sup.process, 50) == WAIT_TIMEOUT) {}
            if (!g_sup.link.h) {
                if (sup_stopping()) {
                    // Quitting as it was starting: it ends too, so no recorder is left running without a main
                    TerminateProcess(g_sup.process, 1);
                    WaitForSingleObject(g_sup.process, 5000);
                    break;
                }
                DWORD code = 0;
                GetExitCodeProcess(g_sup.process, &code);
                if (code == REC_NO_SETTINGS) { // no fault of what it records with: no step-down, nor is it the update's
                    wait = sup_no_settings(&tries, serial);
                    continue;
                }
                char why[64];
                snprintf(why, sizeof why, code == STILL_ACTIVE ? "didn't answer" : "ended at start (0x%08lx)", code);
                if (code == STILL_ACTIVE) TerminateProcess(g_sup.process, 1);
                wait = sup_trial_died(why, 0, code == STILL_ACTIVE ? 0 : code, &back);
                if (back) break;
                continue;
            }
        }
        char line[1024];
        if (link_line(&g_sup.link, line, sizeof line, 5000) != 1 || strncmp(line, "hi ", 3)) {
            log_line("recorder: didn't say hello: ending it");
            sup_post(REC_ERROR, 0, "the recorder didn't answer: starting it again");
            sup_end(false);
            wait = 1000;
            continue;
        }
        char *end;
        DWORD pid = strtoul(line + 3, &end, 10);
        LONG captures = strtol(end, &end, 10);
        char build[96];
        rec_build(build, sizeof build);
        if (!started) {
            if (g_sup.process) CloseHandle(g_sup.process);
            g_sup.process = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
            g_sup.pid = pid;
        }
        if (strcmp(trim(end), build)) {
            log_line("recorder: a recorder of another build is running (%s): ending it", trim(end));
            sup_end(true);
            continue;
        }
        tries = {};
        InterlockedExchange(&g_sup.captures, captures);
        FILETIME made = {}, x, k, u;
        if (g_sup.process && GetProcessTimes(g_sup.process, &made, &x, &k, &u))
            InterlockedCompareExchange64(&g_ses_rec_since_us, filetime_to_us(made), 0); // the first one
        log_line(started ? "recorder started (pid %lu)" : "reattached to the recorder (pid %lu)", pid);
        g_sup.recording = false;
        AcquireSRWLockShared(&g_rec.lock);
        bool detected = g_rec.detected;
        i64 packed = 0;
        for (i32 c = 0; c < CODEC_COUNT; c++) packed |= (i64)g_rec.works[c] << (8 * c);
        ReleaseSRWLockShared(&g_rec.lock);
        // What it follows from main first, so the capture knows its folder before detection lets it start
        sup_push(true);
        if (detected) snprintf(line, sizeof line, "detected %lld", (long long)packed);
        else str_set(line, "detect");
        link_send(&g_sup.link, line);

        u64 began = GetTickCount64(), beat_moved = began;
        SupLooks looks = {began, 0, 0};
        LONG beat = -1;
        Path video_list = {}; // the run whose list sup_video_moving watches while the beat stands still
        bool told_writing = false;
        const char *why = 0;
        char why_text[64];
        DWORD ended = 0;     // its exit code, when it ended by itself
        u64 recording_ms = 0; // since when it records, 0 while it doesn't
        for (;;) {
            i32 r = link_line(&g_sup.link, line, sizeof line, 250, g_sup.stop); // a quit doesn't wait out the 250 ms
            if (r < 0) {
                DWORD code = STILL_ACTIVE;
                if (g_sup.process && WaitForSingleObject(g_sup.process, 2000) == WAIT_OBJECT_0)
                    GetExitCodeProcess(g_sup.process, &code);
                if (code == STILL_ACTIVE) str_set(why_text, "closed the pipe");
                else snprintf(why_text, sizeof why_text, "ended (0x%08lx)", ended = code);
                why = why_text;
                if (code == STILL_ACTIVE && g_sup.process) TerminateProcess(g_sup.process, 1);
                break;
            }
            if (r > 0) sup_line(line, &beat, &beat_moved);
            if (!g_sup.recording) recording_ms = 0;
            else if (!recording_ms) recording_ms = GetTickCount64();
            else if (GetTickCount64() - recording_ms >= UPDATE_RECORDED_MS) update_recorder_works();
            sup_gap_try();
            if (sup_stopping()) break;
            sup_push(false);
            u64 silent = sup_silent(&looks, beat_moved, GetTickCount64());
            if (silent <= SUP_SILENT_MS) {
                if (told_writing) log_line("recorder: moves on again (stood still for %.1f s)", silent / 1000.0);
                told_writing = false;
                video_list = {};
            } else if (silent < SUP_WRITING_MS && sup_video_moving(&video_list)) {
                if (!told_writing)
                    log_line("recorder: hasn't moved on for %u s, but its video is still being written: waiting, up "
                             "to %u s",
                             SUP_SILENT_MS / 1000, SUP_WRITING_MS / 1000);
                told_writing = true;
            } else {
                why = "stopped responding";
                log_line("recorder: hasn't moved on for %.0f s: ending it", silent / 1000.0);
                sup_hang_dump();
                if (g_sup.process) {
                    TerminateProcess(g_sup.process, 1);
                    WaitForSingleObject(g_sup.process, 5000);
                }
                break;
            }
        }
        InterlockedExchange(&g_sup.captures, 0);
        if (sup_stopping()) {
            if (!why) sup_push(false); // what main changed just before: its markers, the video a save waits for
            sup_end(true);
            break;
        }
        link_close(&g_sup.link);
        InterlockedExchange(&g_pipe.seen_keys, 0); // its pipe went with it
        InterlockedExchange(&g_pipe.seen_all, 0);
        Event reset = {};
        reset.kind = EV_AUDIO;
        reset.a = AE_RESET; // its streams went with it
        event_post(reset);
        wait = sup_trial_died(why, GetTickCount64() - began, ended, &back);
        if (back) break;
    }
    return 0;
}

// The settings to record with, from the config and the game being played (main thread).
static void sup_settings_set(bool bump)
{
    AcquireSRWLockExclusive(&g_rec.lock);
    g_rec.settings = rec_settings_from(g_app.config, g_app.audio.game.s, g_app.audio.window);
    if (bump) g_rec.generation++;
    ReleaseSRWLockExclusive(&g_rec.lock);
}

static void recorder_start()
{
    g_ses_wait_recorder = true;
    if (!g_sup.test_source && is_test_copy()) {
        wchar_t v[8] = {};
        g_sup.test_source = GetEnvironmentVariableW(L"REKODR_TEST_SOURCE", v, COUNT(v)) && v[0] && wcscmp(v, L"0");
    }
    g_rec.wake = CreateEventW(0, FALSE, FALSE, 0);
    g_sup.stop = CreateEventW(0, TRUE, FALSE, 0);
    CHECK(g_rec.wake && g_sup.stop, "CreateEvent failed (%d)", (int)GetLastError());
    g_rec.paused = g_app.recorder.paused;
    sup_settings_set(false);
    link_init(&g_sup.link);
    g_sup.thread = thread_start(sup_thread, 0);
}

static void recording_begin()
{
    if (g_sup.thread) return;
    recorder_start();
    webcam_start();
}

// Quitting: the supervisor tells the recorder to quit, on its own thread and without a wait here. It finishes its
// segment and ends, also when main crashes after this.
static void recorder_stop_ask()
{
    if (g_sup.thread) SetEvent(g_sup.stop);
}

// The recorder has ended: the marker changes it didn't get (one a game's log gave while Rekodr quits) main writes
// itself, into the file as the recorder left it. So are those made after. A file another program holds is waited for.
static void sup_tell_rest()
{
    AcquireSRWLockExclusive(&g_markers.lock); // a change is told under it, so none comes after this
    bool told = g_markers_tell != 0;
    g_markers_tell = 0;
    if (told) { // read again: it has what the recorder made, and main's own changes were all told
        g_markers.loaded = g_markers.unread = false;
        g_markers.tries = {};
        g_markers.count = g_markers.later_count = 0;
    }
    ReleaseSRWLockExclusive(&g_markers.lock);
    i32 n = 0;
    for (; g_sup_tell.count > 0; n++) {
        markers_apply(g_sup_tell.lines[g_sup_tell.from] + strlen("marker "));
        g_sup_tell.from = (g_sup_tell.from + 1) % SUP_TELL_MAX;
        g_sup_tell.count--;
        InterlockedDecrement(&g_markers_unsent);
    }
    markers_retry(MARKERS_QUIT_MS);
    if (n && !g_markers.unread) log_line("markers: %d changes the recorder didn't get, written by main", n);
}

// Waits until the recorder has ended, asked to if it wasn't yet
static void recorder_stop()
{
    if (!g_sup.thread) return;
    recorder_stop_ask();
    if (WaitForSingleObject(g_sup.thread, 20000) == WAIT_OBJECT_0) sup_tell_rest();
    else log_line("recorder: didn't stop in time");
}

// Something the recorder follows changed (the hold, keep.cpp's state): the supervisor sends it within 250 ms.
static void recorder_wake() {}

// A save waits for the video up to `to_us`: the recorder makes a still capture write it now (sent within 250 ms).
static void recorder_flush(i64 to_us) { InterlockedExchange64(&g_sup.flush_us, to_us); }

// Pause stops the capture, the audio and everything kept about what the player does (keep.cpp); resume starts a
// new run.
static void recorder_set_paused(bool paused)
{
    if (g_app.recorder.paused != paused) log_line(paused ? "paused" : "resumed");
    g_app.recorder.paused = paused;
    if (paused) g_app.recorder.frame0_us = 0;
    AcquireSRWLockExclusive(&g_rec.lock);
    g_rec.paused = paused;
    ReleaseSRWLockExclusive(&g_rec.lock);
    keep_set(KEEP_PAUSED, paused);
}

// Call when the game being played changes: main's own copy of the recording settings (the recorder follows the game
// itself).
static void recorder_settings_changed() { sup_settings_set(true); }

// Call after config.ini was written with changed recording settings, or after the buffer's drive came or went: the
// recorder reads it again and takes the new settings once they've held for 1.5 s. Another window, the mouse or the
// encoder's options (a game's own too) are taken in place and the run goes on; another codec, encoder, frame rate,
// picture size, capture method or buffer folder starts a new run.
static void recorder_config_changed()
{
    sup_settings_set(true);
    InterlockedIncrement(&g_sup.config_serial);
}

// Options takes a hotkey's keys (false) and is done (true): the recorder drops the hotkeys and takes them again.
static void recorder_hotkeys(bool on) { InterlockedExchange(&g_sup.keys_off, on ? 0 : 1); }

// A line (ending in \n) main made for the pipe's clients, which the recorder serves. False when it couldn't go.
static bool recorder_pipe_out(const char *line)
{
    if (!g_sup.link.h) return false;
    char text[2100];
    i32 len = snprintf(text, sizeof text, "out %s", line);
    if (len > 0 && len < (i32)sizeof text && text[len - 1] == '\n') text[len - 1] = 0;
    return link_send(&g_sup.link, text);
}

// Options changed the recording settings: a step-down for a recorder that kept dying ends.
static void recorder_stepdown_reset()
{
    if (InterlockedExchange(&g_sup.stepdown, 0)) log_line("recorder: recording settings changed: the step-down ends");
    g_sup.in_a_row = 0;
    g_app.recorder.stepdown.s[0] = 0;
}

static void toast_notice(const char *title, const char *line, bool failed); // toast.cpp
static i64  sessions_layers_from(i64 oldest);                               // sessions.cpp

// A step-down or a fallback: a toast the first time in a run, as well as the warning in Options > Recording
static void recorder_fallback_toast(const char *line)
{
    if (g_sup.told_fallback) return;
    g_sup.told_fallback = true;
    toast_notice("Recording switched to a backup", line, true);
}

// Why another encoder records than the one set, for Options > Recording and the top bar's chip
static void recorder_fallback_text(const Recorder &r, char *out, i32 cap)
{
    if (r.cpu_fallback_to == 1 + VENDOR_CPU)
        snprintf(out, cap, "The graphics card failed, so the processor records now: restart Rekodr to try the card "
                 "again (%s)", r.cpu_fallback.s);
    else if (r.cpu_fallback_to)
        snprintf(out, cap, "The encoder failed, so another one records now: restart Rekodr to try it again (%s)",
                 r.cpu_fallback.s);
    else snprintf(out, cap, "Encoder changed this run: %s", r.cpu_fallback.s);
}

static void recorder_on_event(const Event &e)
{
    Recorder &r = g_app.recorder;
    switch (e.a) {
    case REC_DETECTED:
        r.encoders_known = true;
        AcquireSRWLockExclusive(&g_rec.lock);
        for (i32 c = 0; c < CODEC_COUNT; c++) r.encoders_ok[c] = g_rec.works[c] = (u8)(e.b >> (8 * c));
        g_rec.detected = !(e.b & REC_DETECTED_CPU_ONLY); // the CPU's alone isn't kept: the next recorder looks again
        ReleaseSRWLockExclusive(&g_rec.lock);
        break;
    case REC_STARTED: {
        r.recording = true;
        r.finishing = false;
        r.last_error.s[0] = 0; // also what main said of a recorder that died: the new one doesn't know of it
        r.vendor = (u8)e.b;
        if (!(e.b & 0x100)) { // started as set: no encoder gave way
            r.cpu_fallback.s[0] = 0;
            r.cpu_chip = false;
        }
        r.recording_since_us = now_us();
        char text[512];
        str_set(text, e.text);
        char *bar = strchr(text, '|');
        if (bar) *bar++ = 0;
        char *bar2 = bar ? strchr(bar, '|') : 0;
        if (bar2) *bar2++ = 0;
        char *bar3 = bar2 ? strchr(bar2, '|') : 0;
        if (bar3) *bar3++ = 0;
        char *bar4 = bar3 ? strchr(bar3, '|') : 0;
        if (bar4) *bar4++ = 0;
        str_set(r.encoder_used.s, text);
        str_set(r.run.s, bar ? bar : "");
        r.wgc = bar2 && !strcmp(bar2, "wgc");
        gpu_report_started(text, r.wgc ? "wgc" : "dxgi", bar3 ? atoi(bar3) : 0, bar4 ? bar4 : "", (e.b & 0x100) != 0);
        break;
    }
    case REC_FRAME0: r.frame0_us = e.b; break;
    case REC_STOPPED:
        r.recording = false;
        r.finishing = e.b != 0;
        r.frame0_us = 0;
        r.encoder_used.s[0] = 0;
        r.run.s[0] = 0;
        break;
    case REC_ERROR:
        // The buffer's drive full: a toast too when Rekodr's window isn't in front, once each time it fills
        if (starts_with(e.text, "Disk full") && !starts_with(r.last_error.s, "Disk full") &&
            !(g_app.ui.shown && GetForegroundWindow() == g_app.ui.hwnd)) {
            const char *line = strchr(e.text, ':');
            toast_notice("Disk full", line ? line + 2 : e.text, true);
        }
        str_set(r.last_error.s, e.text);
        break;
    case REC_STRAIN: str_set(r.strain.s, e.text); break;
    case REC_FITTED: str_set(r.fitted.s, e.text); break;
    case REC_CPU_FALLBACK:
        str_set(r.cpu_fallback.s, e.text[0] ? e.text : "no reason given");
        r.cpu_fallback_to = (i32)e.b;
        r.cpu_chip = true;
        gpu_report_fallback(r.cpu_fallback.s);
        recorder_fallback_toast(!e.b ? "The encoder set in Options failed: see Options > Recording"
                                : e.b == 1 + VENDOR_CPU ? "The graphics card failed: restart Rekodr to try it again"
                                                        : "The encoder failed: restart Rekodr to try it again");
        break;
    case REC_CAPTURE_FALLBACK:
        str_set(r.capture_fallback.s, e.text);
        if (e.text[0]) recorder_fallback_toast(e.text);
        break;
    case REC_PACE:
        quality_pace(g_app.audio.game.s, e.text);
        gpu_report_pace(e.text);
        break;
    case REC_BUFFER:
        if (!rec_buffer_here(e.text, g_app.config.buffer_dir)) break;
        r.oldest_us = e.b;
        layers_prune(sessions_layers_from(e.b)); // main's copy; the recorder prunes the files
        sscanf_s(e.text, "%lld %lld", &r.buffer_bytes, &r.free_bytes);
        r.buffer_known = true;
        break;
    case REC_STEPDOWN: {
        snprintf(r.stepdown.s, sizeof r.stepdown.s, "Recording kept stopping, so it uses %s until a restart or a "
                 "settings change", e.text);
        char line[128];
        snprintf(line, sizeof line, "Recording kept stopping: now with %s", e.text);
        recorder_fallback_toast(line);
        break;
    }
    case REC_KEYS: {
        char title[96];
        hotkeys_refused_told(e.text, title, sizeof title);
        if (title[0]) toast_notice(title, "Another program uses these keys. Change them in Options", true);
        break;
    }
    default: break;
    }
}
