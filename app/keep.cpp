// keep.cpp: whether what the player does is kept. Only while recording is on: not stopped by the player
// (KEEP_PAUSED), and in Games only not waiting for a game (KEEP_WAITING). While it is off, nothing about which app
// is in front or what runs is written anywhere that lasts or sent anywhere: no timeline lines (layers.cpp,
// activity.tsv, focus.tsv), no sessions, no new apps in Options, no lookups, no play time, no markers and no log line
// that names an app or a window. What switches modes (a game's own settings and hotkeys) still runs, in memory. When
// recording comes on again, all of it starts afresh from that moment, but for a session: one open when the player
// turned recording off carries on if that was for less than the session gap (sessions_pause), without the time off.

enum KeepWhy : LONG {
    KEEP_PAUSED = 1,  // the player turned recording off
    KEEP_WAITING = 2, // Games only, and no game in front or recorded
};

struct KeepState {
    SRWLOCK       lock;
    volatile LONG off; // KeepWhy bits
    volatile LONG offs; // how many times it went off
    // This run's stretches while off, oldest first, in memory only: a marker made late for a moment in one (a
    // match's replay read afterwards) is dropped too. The last one's `to` is 0 while it lasts.
    struct { i64 from, to; } stretches[64];
    i32 count;
};
static KeepState g_keep;

static void layers_close_held(i64 at); // layers.cpp
static void recorder_wake();           // recorder.cpp

static bool keep_on() { return InterlockedCompareExchange(&g_keep.off, 0, 0) == 0; }

// The player turned recording off.
static bool keep_paused() { return (InterlockedCompareExchange(&g_keep.off, 0, 0) & KEEP_PAUSED) != 0; }

// How many times recording went off: a source whose held line was ended while this stayed the same holds it again.
static LONG keep_offs() { return InterlockedCompareExchange(&g_keep.offs, 0, 0); }

// Games only, waiting for a game (and not stopped by the player).
static bool keep_waiting() { return InterlockedCompareExchange(&g_keep.off, 0, 0) == KEEP_WAITING; }

// Off goes along to the copy that takes over when Rekodr starts itself again (a crash, a stuck main, a lost graphics
// device, an update): REKODR_PAUSED=1 in its environment, set only while the player has recording off. Without it, or
// with anything else in it, a start records, as one by the player does.
static void keep_handover()
{
    if (keep_paused()) SetEnvironmentVariableW(L"REKODR_PAUSED", L"1");
}

// The copy to take over didn't start, or has it: nothing else started from here gets it.
static void keep_handover_drop() { SetEnvironmentVariableW(L"REKODR_PAUSED", 0); }

// At start: whether the copy before this one had recording off. Read once.
static bool keep_handover_take()
{
    wchar_t v[4] = {};
    DWORD n = GetEnvironmentVariableW(L"REKODR_PAUSED", v, COUNT(v));
    keep_handover_drop();
    return n == 1 && v[0] == L'1';
}

// Whether what happened at t_us may be kept: recording was on then.
static bool keep_at(i64 t_us)
{
    AcquireSRWLockShared(&g_keep.lock);
    bool on = true;
    for (i32 i = 0; i < g_keep.count && on; i++)
        on = t_us < g_keep.stretches[i].from || (g_keep.stretches[i].to && t_us >= g_keep.stretches[i].to);
    ReleaseSRWLockShared(&g_keep.lock);
    return on;
}

// Sets or clears one reason for being off. Turning off ends the timeline's held lines at once; the recorder and
// the audio watcher stop capturing when they next look (at once for the recorder). Any thread.
static void keep_set(KeepWhy why, bool set)
{
    AcquireSRWLockExclusive(&g_keep.lock);
    LONG before = g_keep.off, after = set ? before | why : before & ~why;
    i64 now = now_us();
    if (!before && after) {
        InterlockedIncrement(&g_keep.offs);
        if (g_keep.count == COUNT(g_keep.stretches)) {
            memmove(g_keep.stretches, g_keep.stretches + 1, (g_keep.count - 1) * sizeof g_keep.stretches[0]);
            g_keep.count--;
        }
        g_keep.stretches[g_keep.count].from = now;
        g_keep.stretches[g_keep.count++].to = 0;
    } else if (before && !after && g_keep.count) {
        g_keep.stretches[g_keep.count - 1].to = now;
    }
    InterlockedExchange(&g_keep.off, after);
    ReleaseSRWLockExclusive(&g_keep.lock);
    if (before == after) return;
    if ((before ^ after) & KEEP_WAITING)
        log_line(after & KEEP_WAITING ? "games only: waiting for a game" : "games only: a game is in front");
    if (!before && after) layers_close_held(now);
    recorder_wake();
}

// A log line that names an app, a window or a game: only while recording is on.
static void log_named(const char *fmt, ...)
{
    if (!keep_on()) return;
    char msg[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof msg, fmt, args);
    va_end(args);
    log_line("%s", msg);
}
