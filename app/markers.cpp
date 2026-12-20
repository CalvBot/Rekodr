// markers.cpp: moments marked in the buffer, each with an optional colour and note.
//
// The `mark` command makes one, from a hotkey or `rekodr.exe mark`:
//   mark                    a plain marker at this moment
//   mark <note>             one with a note
//   mark <colour> <note>    one with a colour (red, orange, yellow, green, blue, purple) and, if given, a note
//   mark ask                a plain marker at this moment, and a toast to give it a colour and a note (toast.cpp)
// The moment is when the command came, not when the note was finished, and the marker is kept even if the window
// is closed without a word.
//
// They are kept in <local>\markers.tsv, a line each of <time in us> <tab> <colour's name> <tab> <note>, and
// <tab> <detail> when it has one (marker_detail_add), oldest first, the newest MARKER_MAX of them. markers_in gives
// the ones in a stretch of time, for the timeline to draw and for a save to write into the file as chapters.
//
// The recorder writes markers.tsv: it runs the `mark` command and its toast, and keeps plugins' markers, main up or
// not. Main changes its own copy and tells the recorder each change as a line (g_markers_tell, "marker <op> <line>",
// markers_apply), and reads the file again when the recorder has written it (markers_pickup).
//
// While markers.tsv is there but can't be read (another program holds it), what it holds isn't known: nothing is
// written, and the markers made meanwhile, and the changes to ones not read yet, are kept in memory until it can be.
// Once the tries at it are over (ReadTries) that stays so, but for the recorder's last tries as it ends.

enum { MARKER_MAX = 2048 };
static const u32 MARKERS_RETRY_MS = 500;  // how often an unread markers.tsv is tried again
static const u32 MARKERS_QUIT_MS = 2000;  // and for how long as the recorder ends
struct MarkerChange {
    char   op[8]; // "set", "colour" or "detail"
    Marker m;
};
struct Markers {
    SRWLOCK  lock;
    bool     loaded;
    i32      count;
    Marker   items[MARKER_MAX]; // oldest first
    i64      file_size;         // markers.tsv as last read (main)
    FILETIME file_written;
    bool     unread;            // markers.tsv couldn't be read: items are only the markers made since
    u64      try_ms;            // GetTickCount64 from which it's tried again
    ReadTries tries;            // at the first read, and at main's later ones; under lock
    MarkerChange *later;        // changes to markers not in items, made once it is read; grown as needed
    i32      later_count, later_cap;
};
static Markers g_markers;
static void (*g_markers_tell)(const char *line); // main: its changes go to the recorder, which writes the file
static volatile LONG   g_markers_unsent;         // main: changes told and not yet sent to a recorder
static volatile LONG64 g_markers_settle_ms;      // main: GetTickCount64 until which the last one sent may be unwritten

// The colour a word names, 0 if it names none.
static u8 marker_colour_named(const char *word, size_t len)
{
    for (i32 i = 1; i < COUNT(MARKER_COLOURS); i++)
        if (strlen(MARKER_COLOURS[i].name) == len && !_strnicmp(MARKER_COLOURS[i].name, word, len)) return (u8)i;
    return 0;
}

// A note as it is kept: one line, no tabs, nothing around it.
static void marker_note_set(char (&note)[256], const char *text)
{
    while (*text == ' ') text++;
    i32 n = 0;
    for (; *text && n < (i32)sizeof note - 1; text++) note[n++] = (u8)*text < 0x20 ? ' ' : *text;
    while (n && note[n - 1] == ' ') n--;
    note[n] = 0;
}

// What follows `mark` on the command line: a colour if the first word names one, and the rest as the note.
static void marker_args(const char *arg, u8 *colour, char (&note)[256])
{
    while (*arg == ' ') arg++;
    size_t word = strcspn(arg, " ");
    *colour = marker_colour_named(arg, word);
    marker_note_set(note, *colour ? arg + word : arg);
}

// A marker's detail: what a game says of it beyond the note (who killed the player, the weapon), as "key=value"
// pairs joined by ';', each value with '%', ';', '=' and control characters written %XX. It stays on this PC: the
// note alone goes into chapters, shared pages and cards.
static void marker_detail_add(char (&d)[256], const char *key, const char *value)
{
    if (!value || !value[0]) return;
    char one[256];
    i32 n = snprintf(one, sizeof one, "%s%s=", d[0] ? ";" : "", key);
    for (const u8 *c = (const u8 *)value; *c && n < (i32)sizeof one - 4; c++) {
        if (*c < 0x20 || *c == '%' || *c == ';' || *c == '=') n += snprintf(one + n, sizeof one - n, "%%%02X", *c);
        else one[n++] = (char)*c;
    }
    one[n] = 0;
    size_t have = strlen(d);
    if (have + n < sizeof d) memcpy(d + have, one, (size_t)n + 1);
}

// `detail` with event=<word> in front: the AmEvent that made the marker, which the timeline draws as its icon.
static void marker_detail_event(char (&d)[256], u32 event, const char *detail)
{
    d[0] = 0;
    for (i32 i = 0; i < COUNT(AM_EVENT_WORDS); i++)
        if (event == 1u << i) marker_detail_add(d, "event", AM_EVENT_WORDS[i]);
    if (detail && detail[0]) snprintf(d + strlen(d), sizeof d - strlen(d), "%s%s", d[0] ? ";" : "", detail);
}

// The next pair of a detail from *at, its value decoded; false at the end.
static bool marker_detail_next(const char **at, char *key, i32 key_cap, char *value, i32 value_cap)
{
    const char *p = *at;
    if (!*p) return false;
    const char *end = strchr(p, ';');
    if (!end) end = p + strlen(p);
    const char *eq = (const char *)memchr(p, '=', (size_t)(end - p));
    if (!eq) eq = end;
    snprintf(key, key_cap, "%.*s", (int)(eq - p), p);
    i32 n = 0;
    for (const char *c = eq < end ? eq + 1 : end; c < end && n < value_cap - 1; c++) {
        if (*c == '%' && end - c >= 3 && isxdigit((u8)c[1]) && isxdigit((u8)c[2])) {
            char hex[3] = {c[1], c[2], 0};
            value[n++] = (char)strtol(hex, 0, 16);
            c += 2;
        } else value[n++] = *c;
    }
    value[n] = 0;
    *at = *end ? end + 1 : end;
    return true;
}

// A detail's value for `key`, "" when it has none.
static bool marker_detail_get(const char *d, const char *key, char *out, i32 cap)
{
    char k[32];
    for (const char *at = d; marker_detail_next(&at, k, sizeof k, out, cap);)
        if (!strcmp(k, key)) return true;
    out[0] = 0;
    return false;
}

// A detail as it is kept: one line with no tabs.
static void marker_detail_set(char (&d)[256], const char *text)
{
    i32 n = 0;
    for (; text && *text && n < (i32)sizeof d - 1; text++)
        if ((u8)*text >= 0x20) d[n++] = *text;
    d[n] = 0;
}

static i32 marker_line(const Marker &m, char *out, i32 cap)
{
    return snprintf(out, cap, "%lld\t%s\t%s%s%s\n", (long long)m.t_us, MARKER_COLOURS[m.colour].name, m.note,
                    m.detail[0] ? "\t" : "", m.detail);
}

// A line of markers.tsv. False if it isn't one.
static bool marker_from_line(char *line, Marker *m)
{
    size_t len = strlen(line);
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = 0;
    char *f[4];
    i32 nf = split_tabs(line, f, 4);
    if (nf < 3) return false;
    *m = {};
    m->t_us = strtoll(f[0], 0, 10);
    if (m->t_us <= 0) return false;
    m->colour = marker_colour_named(f[1], strlen(f[1]));
    marker_note_set(m->note, f[2]);
    if (nf == 4) marker_detail_set(m->detail, f[3]);
    return true;
}

// Puts a marker in its place by time, moved on a microsecond at a time until its time is its own. With the list
// full, the oldest goes. Returns the time it was given.
static i64 markers_insert(Markers *ms, Marker m)
{
    if (ms->count == MARKER_MAX) {
        memmove(&ms->items[0], &ms->items[1], (MARKER_MAX - 1) * sizeof ms->items[0]);
        ms->count--;
    }
    i32 at = ms->count;
    while (at > 0 && ms->items[at - 1].t_us > m.t_us) at--;
    while (at > 0 && ms->items[at - 1].t_us == m.t_us) m.t_us++;
    while (at < ms->count && ms->items[at].t_us <= m.t_us) {
        if (ms->items[at].t_us == m.t_us) m.t_us++;
        at++;
    }
    memmove(&ms->items[at + 1], &ms->items[at], (ms->count - at) * sizeof ms->items[0]);
    ms->items[at] = m;
    ms->count++;
    return m.t_us;
}

// The markers in [from, to], oldest first. How many.
static i32 markers_range(const Markers *ms, i64 from, i64 to, Marker *out, i32 cap)
{
    i32 n = 0;
    for (i32 i = 0; i < ms->count && n < cap; i++)
        if (ms->items[i].t_us >= from && ms->items[i].t_us <= to) out[n++] = ms->items[i];
    return n;
}

// markers.tsv's size and when it was written; false when it isn't there.
static bool markers_file_stat(i64 *size, FILETIME *written)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(path_join(g_app.paths.local_dir, L"markers.tsv").s, GetFileExInfoStandard, &a)) {
        *size = -1, *written = {};
        return false;
    }
    *size = (i64)a.nFileSizeHigh << 32 | a.nFileSizeLow;
    *written = a.ftLastWriteTime;
    return true;
}

// Reads markers.tsv into ms, noting its size and time first, so a write meanwhile is read again. False when it's
// there but couldn't be read.
static bool markers_read(Markers *ms)
{
    ms->count = 0;
    markers_file_stat(&ms->file_size, &ms->file_written);
    DWORD err = 0;
    char *text = read_file(path_join(g_app.paths.local_dir, L"markers.tsv").s, 0, &err);
    Marker m;
    for (char *line = text, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        if (marker_from_line(line, &m)) markers_insert(ms, m);
    }
    free(text);
    return !err || err == ERROR_PATH_NOT_FOUND; // with no folder there is nothing to write over
}

// Makes the change `op` ("set": colour and note, "colour", "detail": each key it doesn't have yet) to the marker of
// `to`'s time. False when there's none; *changed is whether it made a difference.
static bool markers_change(Markers *ms, const char *op, const Marker &to, bool *changed)
{
    *changed = false;
    for (i32 i = 0; i < ms->count; i++) {
        Marker &m = ms->items[i];
        if (m.t_us != to.t_us) continue;
        if (!strcmp(op, "set")) {
            m.colour = to.colour;
            str_set(m.note, to.note);
            *changed = true;
        } else if (!strcmp(op, "colour")) {
            *changed = m.colour != to.colour;
            m.colour = to.colour;
        } else {
            char k[64], v[256], have[256];
            for (const char *at = to.detail; marker_detail_next(&at, k, sizeof k, v, sizeof v);) {
                if (marker_detail_get(m.detail, k, have, sizeof have)) continue;
                marker_detail_add(m.detail, k, v);
                *changed = true;
            }
        }
        return true;
    }
    return false;
}

static void markers_write_locked();

// The list is read at its first use. A file that can't be read is tried again every MARKERS_RETRY_MS, until the tries
// are over. Once it's read, what was made meanwhile is added to it: by the recorder into the file too, by main only
// what the file doesn't have yet.
static void markers_load_locked()
{
    Markers &g = g_markers;
    if (g.loaded || (g.unread && (g.tries.over || GetTickCount64() < g.try_ms))) return;
    g.try_ms = GetTickCount64() + MARKERS_RETRY_MS;
    Markers *read = (Markers *)calloc(1, sizeof *read);
    if (!read || !markers_read(read)) {
        free(read);
        if (!g.unread) {
            g.count = 0;
            log_line("markers: markers.tsv can't be read: it's left as it is, and new markers wait until it can");
        }
        g.unread = true;
        read_tries_failed(&g.tries, "markers: markers.tsv");
        return;
    }
    g.tries = {};
    bool write = false;
    if (g.unread) {
        log_line("markers: markers.tsv is read now: %d markers, %d made meanwhile", read->count, g.count);
        for (i32 i = 0; i < g.count; i++) {
            const Marker &m = g.items[i];
            Marker there;
            if (g_markers_tell && markers_range(read, m.t_us, m.t_us, &there, 1)) continue;
            markers_insert(read, m);
            write = true;
        }
        for (i32 i = 0; i < g.later_count; i++) {
            bool changed;
            markers_change(read, g.later[i].op, g.later[i].m, &changed);
            write |= changed;
        }
        free(g.later);
        g.later = 0;
        g.later_count = g.later_cap = 0;
    }
    g.count = read->count;
    memcpy(g.items, read->items, (size_t)read->count * sizeof read->items[0]);
    g.file_size = read->file_size, g.file_written = read->file_written;
    free(read);
    g.loaded = true;
    g.unread = false;
    if (write && !g_markers_tell) markers_write_locked();
}

// Writes markers.tsv whole, through a temp file, unless it couldn't be read. Called with the lock held.
static void markers_write_locked()
{
    if (g_markers.unread) return;
    Path file = path_join(g_app.paths.local_dir, L"markers.tsv");
    FILE *f = file_new(file);
    if (!f) return;
    char line[1024];
    for (i32 i = 0; i < g_markers.count; i++) {
        i32 n = marker_line(g_markers.items[i], line, sizeof line);
        if (n > 0 && n < (i32)sizeof line) fwrite(line, 1, (size_t)n, f);
    }
    file_new_done(f, file);
}

// A change made: written (the recorder), or told to the recorder as "marker <op> <m's line>" (main). Lock held.
static void markers_changed_locked(const char *op, const Marker &m)
{
    if (!g_markers_tell) {
        markers_write_locked();
        return;
    }
    char line[1100];
    i32 n = snprintf(line, sizeof line, "marker %s ", op);
    i32 len = marker_line(m, line + n, (i32)sizeof line - n);
    if (len <= 0 || n + len >= (i32)sizeof line) return;
    line[n + len - 1] = 0; // its newline
    g_markers_tell(line);
}

// A new marker, with its detail if it has one. Returns its time, which is how it is named afterwards; 0 when
// recording was off at t_us and nothing is kept (keep.cpp).
static i64 markers_add(i64 t_us, u8 colour, const char *note, const char *detail = 0)
{
    if (!keep_at(t_us)) return 0;
    Marker m = {};
    m.t_us = t_us;
    m.colour = colour < COUNT(MARKER_COLOURS) ? colour : 0;
    marker_note_set(m.note, note);
    marker_detail_set(m.detail, detail);
    AcquireSRWLockExclusive(&g_markers.lock);
    markers_load_locked();
    m.t_us = markers_insert(&g_markers, m);
    markers_changed_locked("add", m);
    ReleaseSRWLockExclusive(&g_markers.lock);
    return m.t_us;
}

// Makes a change (markers_change) to the list, and writes or tells it. With the file unread, one to a marker that may
// be in it is kept until it is read.
static void markers_change_now(const char *op, const Marker &to)
{
    Markers &g = g_markers;
    AcquireSRWLockExclusive(&g.lock);
    markers_load_locked();
    bool changed, found = markers_change(&g, op, to, &changed);
    if (!found && g.unread && buf_grow(g.later, g.later_cap, g.later_count + 1)) {
        MarkerChange &l = g.later[g.later_count++];
        str_set(l.op, op);
        l.m = to;
        changed = true;
    }
    if (changed) markers_changed_locked(op, to);
    ReleaseSRWLockExclusive(&g.lock);
}

// Gives the marker made at t_us a colour and a note.
static void markers_set(i64 t_us, u8 colour, const char *note)
{
    Marker to = {};
    to.t_us = t_us;
    to.colour = colour < COUNT(MARKER_COLOURS) ? colour : 0;
    marker_note_set(to.note, note);
    markers_change_now("set", to);
}

// Adds key=value to the detail of the marker made at t_us, unless it has that key already. Any thread.
static void markers_detail_put(i64 t_us, const char *key, const char *value)
{
    Marker to = {};
    to.t_us = t_us;
    marker_detail_add(to.detail, key, value);
    markers_change_now("detail", to);
}

// Gives the marker made at t_us a colour. Any thread.
static void markers_colour_set(i64 t_us, u8 colour)
{
    Marker to = {};
    to.t_us = t_us, to.colour = colour < COUNT(MARKER_COLOURS) ? colour : 0;
    markers_change_now("colour", to);
}

// The recorder: an unread markers.tsv is tried again, once a second, and as it ends until it's read or for `wait_ms`,
// also when the tries were over.
static void markers_retry(u32 wait_ms = 0)
{
    for (u64 until = GetTickCount64() + wait_ms;; Sleep(50)) {
        bool last = GetTickCount64() >= until;
        AcquireSRWLockExclusive(&g_markers.lock);
        if (g_markers.unread) {
            if (wait_ms) g_markers.try_ms = 0, g_markers.tries = {};
            markers_load_locked();
        }
        i32 lost = g_markers.unread ? g_markers.count : -1;
        ReleaseSRWLockExclusive(&g_markers.lock);
        if (lost < 0) return;
        if (!last) continue;
        if (wait_ms) log_line("markers: markers.tsv still can't be read: %d new markers aren't kept", lost);
        return;
    }
}

// A marker made after its moment (from a game's replay, read once the match is over): on the timeline, and in the
// layers file of each clip or session saved over it, since the save's chapters are already written. Main thread.
static void markers_add_late(i64 t_us, u8 colour, const char *note, const char *detail = 0)
{
    if (!markers_add(t_us, colour, note, detail)) return;
    Saving &sv = g_app.saving;
    saved_load();
    for (i32 i = 0; i < sv.saved_count; i++) {
        const SavedRange &r = sv.saved[i];
        if (t_us < r.from_us || t_us >= r.to_us) continue;
        Path video = {};
        utf8_to_wide(r.path, video.s, COUNT(video.s));
        if (layers_mark_add(layers_video_path(g_app.config.save_dir, video), t_us, colour, note, detail))
            log_line("markers: one found late added to %s", log_tag(r.path).s);
    }
}

// The markers in [from, to], oldest first, for the timeline and for a save's chapters. Any thread.
static i32 markers_in(i64 from, i64 to, Marker *out, i32 cap)
{
    AcquireSRWLockExclusive(&g_markers.lock);
    markers_load_locked();
    i32 n = markers_range(&g_markers, from, to, out, cap);
    ReleaseSRWLockExclusive(&g_markers.lock);
    return n;
}

// A change main told (markers_changed_locked), made here: "<op> <marker's line>". The recorder's link thread.
static void markers_apply(char *text)
{
    char *line = strchr(text, ' ');
    Marker m;
    if (!line || !marker_from_line(line + 1, &m)) return;
    *line = 0;
    if (!strcmp(text, "add")) {
        AcquireSRWLockExclusive(&g_markers.lock);
        markers_load_locked();
        markers_insert(&g_markers, m);
        markers_write_locked();
        ReleaseSRWLockExclusive(&g_markers.lock);
    } else if (!strcmp(text, "set")) {
        markers_set(m.t_us, m.colour, m.note);
    } else if (!strcmp(text, "colour")) {
        markers_colour_set(m.t_us, m.colour);
    } else if (!strcmp(text, "detail")) {
        char k[64], v[256];
        for (const char *at = m.detail; marker_detail_next(&at, k, sizeof k, v, sizeof v);)
            markers_detail_put(m.t_us, k, v);
    }
}

// Main: markers.tsv read again when the recorder has written it since. Its copy changes, and the UI is woken, only
// when what it holds differs. Not while a change of main's own is on its way: the file may not have it yet. Main
// thread, once a second.
static void markers_pickup()
{
    if (!g_markers_tell) return;
    if (InterlockedCompareExchange(&g_markers_unsent, 0, 0) ||
        GetTickCount64() < (u64)InterlockedCompareExchange64(&g_markers_settle_ms, 0, 0))
        return;
    i64 size;
    FILETIME written;
    markers_file_stat(&size, &written);
    AcquireSRWLockShared(&g_markers.lock);
    bool same = g_markers.loaded && (g_markers.tries.over ||
                (size == g_markers.file_size && !CompareFileTime(&written, &g_markers.file_written)));
    ReleaseSRWLockShared(&g_markers.lock);
    if (same) return;
    AcquireSRWLockExclusive(&g_markers.lock);
    bool was_unread = g_markers.unread;
    if (was_unread) markers_load_locked();
    bool now_read = was_unread && g_markers.loaded;
    ReleaseSRWLockExclusive(&g_markers.lock);
    if (now_read) ui_wake();
    if (was_unread) return;
    Markers *read = (Markers *)calloc(1, sizeof *read);
    if (!read) return;
    bool got = markers_read(read);
    AcquireSRWLockExclusive(&g_markers.lock);
    if (!got) { // the list stays as it is, and the next look tries again, until the tries are over
        read_tries_failed(&g_markers.tries, "markers: markers.tsv");
        ReleaseSRWLockExclusive(&g_markers.lock);
        free(read);
        return;
    }
    if (g_markers.unread) { // another thread's first read failed meanwhile: the next look adds the file to what it has
        ReleaseSRWLockExclusive(&g_markers.lock);
        free(read);
        return;
    }
    g_markers.loaded = true;
    g_markers.tries = {};
    bool differs = read->count != g_markers.count;
    for (i32 i = 0; i < read->count && !differs; i++) {
        const Marker &x = read->items[i], &y = g_markers.items[i];
        differs = x.t_us != y.t_us || x.colour != y.colour || strcmp(x.note, y.note) || strcmp(x.detail, y.detail);
    }
    if (differs) {
        g_markers.count = read->count;
        memcpy(g_markers.items, read->items, (size_t)read->count * sizeof read->items[0]);
    }
    g_markers.file_size = read->file_size, g_markers.file_written = read->file_written;
    ReleaseSRWLockExclusive(&g_markers.lock);
    free(read);
    if (differs) ui_wake();
}

static void toast_marker(i64 t_us); // toast.cpp

// The `mark` command. The recorder's thread.
static void marker_command(const char *arg)
{
    i64 t = now_us();
    if (!keep_on()) {
        log_line("markers: not kept, recording is off");
        return;
    }
    sound_event(SOUND_MARKER);
    if (!strcmp(arg, "ask")) {
        toast_marker(markers_add(t, 0, ""));
        log_line("markers: asking for a colour and a note");
    } else {
        u8 colour;
        char note[256];
        marker_args(arg, &colour, note);
        markers_add(t, colour, note);
        log_line("markers: %s%s", MARKER_COLOURS[colour].name, note[0] ? ", with a note" : "");
    }
    ui_wake();
}
