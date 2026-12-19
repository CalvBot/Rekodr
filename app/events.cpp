// Worker threads -> main thread. A worker fills an Event and calls event_post; the main thread is woken by a
// WM_APP_EVENT message and handles every queued event in order (main.cpp, handle_event). Workers never touch App.

#define WM_APP_EVENT (WM_APP + 1)

enum EventKind : u8 {
    EV_NONE,
    EV_COMMAND, // text: a command ("save 30s", "open" ...); a: where it came from (CommandFrom)
    EV_LOG,     // text: a message to show in the status line
    // One kind per module; `a` is the module's own sub-kind and the module's *_on_event handles it.
    EV_RECORDER,
    EV_AUDIO,
    EV_SAVE,
    EV_LIBRARY, // library.cpp and player.cpp: scans, thumbnails, workers with something to show
    EV_TIMELINE,
    EV_GAMEDB,  // gamedb.cpp: the games list was loaded (b: how many), or art that was asked for has arrived
    EV_R2,      // r2.cpp: a link job or the bucket test moved on
    EV_ERASE,   // erase.cpp: footage was deleted from the buffer (b = 1: the stretch is done)
    EV_MARKER,  // replays.cpp: a marker from a game's replay (a = when, b = colour, text = note [tab detail])
    EV_AUTOMARKS, // automarks.cpp: the switches were applied; Options shows each game's state again
    EV_CACHE,     // cache.cpp: a count, clear or move of the cache folder ended (a: CACHE_EV_*)
};

// Where an EV_COMMAND came from, for the log. Main gets CMD_FROM_WINDOW (its own window's controls) and
// CMD_FROM_RECORDER (text: "<from>\t<command>", the recorder's own words for the source). The recorder gets
// CMD_FROM_PIPE and CMD_FROM_MAIN_LINE (main's command line, for the recorder to run). b: when it was asked for (the
// key's press, the client's line), 0 = now.
enum CommandFrom : u8 {
    CMD_FROM_WINDOW,
    CMD_FROM_RECORDER,
    CMD_FROM_PIPE,
    CMD_FROM_MAIN_LINE,
};

struct Event {
    EventKind kind;
    i64       a, b;
    char      text[512];
};

static const i64 ASKED_MAX_US = 600LL * 1000000; // a command waiting longer than this is taken as asked for now

// When the message being handled was posted: `now` less the time it waited, from the tick counts now and then
// (GetTickCount, GetMessageTime). `now` when the two make no sense together.
static i64 posted_us(i64 now, u32 ticks, u32 posted)
{
    i64 waited = (i64)(u32)(ticks - posted) * 1000;
    return waited <= ASKED_MAX_US ? now - waited : now;
}

// While a command runs (main thread): when it was asked for, 0 = now
static i64 g_asked_us;

// The moment a command asked for at `asked` is about: never in the future, nor further back than ASKED_MAX_US
static i64 asked_moment(i64 asked, i64 now)
{
    return asked && asked < now && now - asked <= ASKED_MAX_US ? asked : now;
}

struct EventQueue {
    SRWLOCK lock;
    Event   items[1024];
    u32     head, tail; // head == tail: empty
    u32     dropped;
};

static EventQueue g_events;

static void event_post(const Event &e)
{
    AcquireSRWLockExclusive(&g_events.lock);
    u32 next = (g_events.tail + 1) % COUNT(g_events.items);
    bool full = next == g_events.head;
    if (full) {
        g_events.dropped++;
    } else {
        g_events.items[g_events.tail] = e;
        g_events.tail = next;
    }
    ReleaseSRWLockExclusive(&g_events.lock);
    if (!full) PostMessageW(g_app.msg_hwnd, WM_APP_EVENT, 0, 0);
}

static void event_post_text(EventKind kind, const char *text)
{
    Event e = {};
    e.kind = kind;
    str_set(e.text, text);
    event_post(e);
}

// Main thread only. Returns false when the queue is empty.
static bool event_take(Event *out)
{
    AcquireSRWLockExclusive(&g_events.lock);
    bool any = g_events.head != g_events.tail;
    if (any) {
        *out = g_events.items[g_events.head];
        g_events.head = (g_events.head + 1) % COUNT(g_events.items);
    }
    u32 dropped = g_events.dropped;
    g_events.dropped = 0;
    ReleaseSRWLockExclusive(&g_events.lock);
    if (dropped) log_line("event queue full: %u events dropped", dropped);
    return any;
}
