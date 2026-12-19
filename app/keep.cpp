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
    volatile LONG no_recorder; // main starts none as settings.txt can't be read (sup_no_settings)
};
static KeepState g_keep;

static void layers_close_held(i64 at); // layers.cpp
static void recorder_wake();           // recorder.cpp

static bool keep_on() { return InterlockedCompareExchange(&g_keep.off, 0, 0) == 0; }

// The player turned recording off.
static bool keep_paused() { return (InterlockedCompareExchange(&g_keep.off, 0, 0) & KEEP_PAUSED) != 0; }

// How many times recording went off: a source whose held line was ended while this stayed the same holds it again.
static LONG keep_offs() { return InterlockedCompareExchange(&g_keep.offs, 0, 0); }

// Games only, waiting for a game (and not stopped by the player): what the texts say. Not so while no recorder is
// started, as a game would change nothing; recording counts as off all the same (keep_on).
static bool keep_waiting()
{
    return InterlockedCompareExchange(&g_keep.off, 0, 0) == KEEP_WAITING &&
           !InterlockedCompareExchange(&g_keep.no_recorder, 0, 0);
}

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

// ---------------------------------------------------------------------------------------------------------------
// Nobody of this account at the PC: it's locked, or another account is on screen. The mics and the webcam are let go
// then, and the apps' sound too (AWAY_STOPS_APPS), as the screen can't be recorded either. Windows' "do you want to
// allow" window is neither. The recorder hears of it from Windows (record.cpp, rr_away_hear) and starts them again
// after it. What can't be found out counts as at the PC.

static const bool AWAY_STOPS_APPS = true; // false: the apps' sound is recorded all the same
static const u64 AWAY_SETTLE_MS = 10000;  // after a notice, how long until Windows' answer can end it
static const u32 AWAY_LATE_MS = 10000;    // how old a notice can be by its own time for that to count
static const u32 AWAY_TICK_MS = 16;       // how far GetTickCount is behind at most

struct AwayState {
    bool locked;  // the session is locked
    bool gone;    // the session isn't on a screen, here or remotely
    u64  told_ms; // the last notice
};
static AwayState g_away; // the recorder's main thread
static volatile LONG g_away_off; // locked or gone
static volatile LONG g_away_count; // how many times it has begun...
static volatile i64  g_away_at;    // ...and when it last did (qpc_100ns), set after the count (worker_cut)

static bool away_mics() { return InterlockedCompareExchange(&g_away_off, 0, 0) != 0; } // and the webcam
static bool away_apps() { return AWAY_STOPS_APPS && away_mics(); }

// A WM_WTSSESSION_CHANGE notice. False for one that says nothing about this.
static bool away_notice(AwayState *a, WPARAM what, u64 now)
{
    switch (what) {
    case WTS_SESSION_LOCK: a->locked = true; break;
    case WTS_SESSION_UNLOCK: a->locked = false; break;
    case WTS_CONSOLE_DISCONNECT: case WTS_REMOTE_DISCONNECT: a->gone = true; break;
    case WTS_CONSOLE_CONNECT: case WTS_REMOTE_CONNECT: a->gone = false; break;
    default: return false;
    }
    a->told_ms = now;
    return true;
}

// When a notice handled at `now` was posted (qpc_100ns): its own time (`posted`, 0 for none, as `ticks` is GetTickCount
// now), rounded to the early side. A time that can't be right counts for nothing, and the moment is `now`: one to come,
// one more than AWAY_LATE_MS old, or one before the last notice (`last`). Both times can be a tick behind, so a right
// one comes out up to two ticks early.
static i64 away_moment(i64 now, u32 ticks, u32 posted, i64 last)
{
    u32 late = ticks - posted; // a time to come makes it huge
    if (!posted || late > AWAY_LATE_MS) return now;
    if (!late) return now > last ? now : last;
    i64 at = now - (i64)(late + AWAY_TICK_MS) * 10000;
    if (at < last - 2 * (i64)AWAY_TICK_MS * 10000) return now;
    return at > last ? at : last;
}

// Windows' own answer (away_ask). `set`: it says both ways, as at the start and while no notices come. Otherwise the
// notices do, and the answer only ends what a lost notice would leave on for good. No answer (`told` false) says
// nothing, but never keeps it off without notices.
static void away_answer(AwayState *a, bool told, i32 state, LONG flags, bool set, u64 now)
{
    if (set) {
        a->locked = told && flags == WTS_SESSIONSTATE_LOCK;
        a->gone = told && state == WTSDisconnected;
    } else if (told && now - a->told_ms >= AWAY_SETTLE_MS) {
        if (flags == WTS_SESSIONSTATE_UNLOCK) a->locked = false;
        if (state != WTSDisconnected) a->gone = false;
    }
}

// This session's state and lock flags. False when Windows doesn't say.
static bool away_ask(i32 *state, LONG *flags)
{
    WTSINFOEXW *info = 0;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSSessionInfoEx, (LPWSTR *)&info,
                                     &bytes) || !info)
        return false;
    bool ok = bytes >= sizeof *info && info->Level == 1;
    if (ok) {
        *state = info->Data.WTSInfoExLevel1.SessionState;
        *flags = info->Data.WTSInfoExLevel1.SessionFlags;
    }
    WTSFreeMemory(info);
    return ok;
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
