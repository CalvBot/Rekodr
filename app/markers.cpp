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

enum { MARKER_MAX = 2048 };
struct Markers {
    SRWLOCK  lock;
    bool     loaded;
    i32      count;
    Marker   items[MARKER_MAX]; // oldest first
    i64      file_size;         // markers.tsv as last read (main)
    FILETIME file_written;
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

// Reads markers.tsv into ms, noting its size and time first, so a write meanwhile is read again.
static void markers_read(Markers *ms)
{
    ms->count = 0;
    markers_file_stat(&ms->file_size, &ms->file_written);
    FILE *f = _wfopen(path_join(g_app.paths.local_dir, L"markers.tsv").s, L"rb");
    if (!f) return;
    char line[1024];
    Marker m;
    while (fgets(line, sizeof line, f))
        if (marker_from_line(line, &m)) markers_insert(ms, m);
    fclose(f);
}

static void markers_load_locked()
{
    if (g_markers.loaded) return;
    g_markers.loaded = true;
    markers_read(&g_markers);
}

// Writes markers.tsv whole, through a temp file. Called with the lock held.
static void markers_write_locked()
{
    Path file = path_join(g_app.paths.local_dir, L"markers.tsv"), tmp = file;
    wcscat_s(tmp.s, L".tmp");
    FILE *f = _wfopen(tmp.s, L"wb");
    if (!f) { log_line("markers: couldn't write markers.tsv (%d)", (int)GetLastError()); return; }
    char line[1024];
    for (i32 i = 0; i < g_markers.count; i++) {
        i32 n = marker_line(g_markers.items[i], line, sizeof line);
        if (n > 0 && n < (i32)sizeof line) fwrite(line, 1, (size_t)n, f);
    }
    fclose(f);
    if (!MoveFileExW(tmp.s, file.s, MOVEFILE_REPLACE_EXISTING)) log_line("markers: couldn't replace markers.tsv (%d)", (int)GetLastError());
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

// Gives the marker made at t_us a colour and a note.
static void markers_set(i64 t_us, u8 colour, const char *note)
{
    AcquireSRWLockExclusive(&g_markers.lock);
    markers_load_locked();
    for (i32 i = 0; i < g_markers.count; i++) {
        Marker &m = g_markers.items[i];
        if (m.t_us != t_us) continue;
        m.colour = colour < COUNT(MARKER_COLOURS) ? colour : 0;
        marker_note_set(m.note, note);
        Marker told = m;
        told.detail[0] = 0;
        markers_changed_locked("set", told);
        break;
    }
    ReleaseSRWLockExclusive(&g_markers.lock);
}

// Adds key=value to the detail of the marker made at t_us, unless it has that key already. Any thread.
static void markers_detail_put(i64 t_us, const char *key, const char *value)
{
    char have[256];
    AcquireSRWLockExclusive(&g_markers.lock);
    markers_load_locked();
    for (i32 i = 0; i < g_markers.count; i++) {
        Marker &m = g_markers.items[i];
        if (m.t_us != t_us) continue;
        if (!marker_detail_get(m.detail, key, have, sizeof have)) {
            marker_detail_add(m.detail, key, value);
            Marker told = {};
            told.t_us = t_us;
            marker_detail_add(told.detail, key, value);
            markers_changed_locked("detail", told);
        }
        break;
    }
    ReleaseSRWLockExclusive(&g_markers.lock);
}

// Gives the marker made at t_us a colour. Any thread.
static void markers_colour_set(i64 t_us, u8 colour)
{
    AcquireSRWLockExclusive(&g_markers.lock);
    markers_load_locked();
    for (i32 i = 0; i < g_markers.count; i++) {
        Marker &m = g_markers.items[i];
        if (m.t_us != t_us) continue;
        u8 c = colour < COUNT(MARKER_COLOURS) ? colour : 0;
        if (m.colour != c) {
            m.colour = c;
            Marker told = {};
            told.t_us = t_us, told.colour = c;
            markers_changed_locked("colour", told);
        }
        break;
    }
    ReleaseSRWLockExclusive(&g_markers.lock);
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
            log_line("markers: \"%s\" added to %s", note, r.path);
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
    bool same = g_markers.loaded && size == g_markers.file_size && !CompareFileTime(&written, &g_markers.file_written);
    ReleaseSRWLockShared(&g_markers.lock);
    if (same) return;
    Markers *read = (Markers *)calloc(1, sizeof *read);
    if (!read) return;
    markers_read(read);
    AcquireSRWLockExclusive(&g_markers.lock);
    g_markers.loaded = true;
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
        log_line("markers: %s%s%s", MARKER_COLOURS[colour].name, colour && note[0] ? ", " : "",
                 note[0] ? note : colour ? "" : "plain");
    }
    ui_wake();
}
