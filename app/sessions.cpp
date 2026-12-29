// Sessions (docs/SPEC.md, "1. Whole sessions"): finding game sessions as they happen, asking whether to save one that
// ended (the session toast, toast.cpp), the unsaved sessions, and sessions made by hand.
//
// Detection runs on the main thread, from the game being played (audio.cpp's watcher calls sessions_on_game when
// it changes) and the 1 s tick. A session starts when a game whose session mode isn't Never becomes the game being
// played. It ends once that game has been gone longer than the session gap, so a crash and relaunch stay one
// session. One shorter than the minimum length is dropped. The player turning recording off doesn't end it at once: on
// again within the gap, it carries on with a hole, which its length leaves out, as its video does (a save has only what
// was recorded).
//
// On disk:
//   <local_dir>\sessions.txt                     open sessions and ones still in the buffer, rewritten whole, so a
//                                                restart of Rekodr carries on where it was; each names the buffer
//                                                folder its footage is in
//   <save_dir>\Data\<name>.session.txt           the record of a saved or hand-made session (docs/SPEC.md, "Folders")
// At start, sessions.txt is read and activity.tsv is replayed to add what the file doesn't know (it may be lost,
// or out of date after a crash).


static volatile i64 g_ses_rec_since_us; // when the recorder main connected to started (record.cpp), 0 until known
static bool g_ses_wait_recorder;        // main runs a recorder: the first load waits to know it (sessions_tick)

static i64 sessions_gap_us()
{
    f32 m = g_app.config.session_gap_min;
    return (i64)((m > 0 ? m : 0) * 60e6);
}

static i64 sessions_min_us()
{
    f32 m = g_app.config.session_min_length_min;
    return (i64)((m > 0 ? m : 0) * 60e6);
}

static const AppInfo *sessions_app(const char *exe)
{
    const Config &c = g_app.config;
    for (i32 i = 0; i < c.app_count; i++)
        if (!strcmp(c.apps[i].exe.s, exe)) return &c.apps[i];
    return 0;
}

// A game that gets sessions: sorted as a game and not set to Never.
static bool sessions_game_ok(const char *exe)
{
    const AppInfo *a = exe[0] ? sessions_app(exe) : 0;
    // A java that isn't one of the games (a launcher's Java check, a tool) has no game name: not a game's session
    if (a && is_java_exe(exe) && !a->desc.s[0]) return false;
    return a && app_category(g_app.config, *a) == CAT_GAME && a->session_mode != SESSION_NEVER;
}

static void sessions_game_name(const char *exe, char (&out)[128])
{
    audio_display_name(g_app.config, exe, out, sizeof out);
    clean_name(out); // it names the file
}

static Session *session_find(u32 id)
{
    Sessions &ss = g_app.sessions;
    for (i32 i = 0; i < COUNT(ss.items); i++)
        if (id && ss.items[i].state != SES_FREE && ss.items[i].id == id) return &ss.items[i];
    return 0;
}

// The session that ended last, or is on now; 0 for none
static const Session *session_newest()
{
    const Sessions &ss = g_app.sessions;
    const Session *newest = 0;
    for (const Session &s : ss.items)
        if (s.state != SES_FREE && (!newest || s.end_us > newest->end_us)) newest = &s;
    return newest;
}

// A zeroed slot. When the table is full, the oldest saved or dismissed one makes room: those are only kept so
// they aren't found again in activity.tsv.
static Session *session_slot()
{
    Sessions &ss = g_app.sessions;
    Session *old = 0;
    for (i32 i = 0; i < COUNT(ss.items); i++) {
        Session *s = &ss.items[i];
        if (s->state == SES_FREE) { *s = {}; return s; }
        if (s->state == SES_SAVED && (!old || s->end_us < old->end_us)) old = s;
    }
    if (!old) {
        log_line("sessions: all %d slots hold sessions not saved yet; a new one is lost", COUNT(ss.items));
        return 0;
    }
    *old = {};
    return old;
}

static Session *session_new(const char *exe, const char *name, i64 start_us, i64 end_us)
{
    Session *s = session_slot();
    if (!s) return 0;
    s->id = ++g_app.sessions.next_id;
    s->state = SES_OPEN;
    str_set(s->exe, exe);
    str_set(s->name, name);
    s->custom = !exe[0];
    s->start_us = start_us;
    s->end_us = end_us;
    s->buffer = g_app.config.buffer_dir;
    g_app.sessions.dirty = true;
    return s;
}

// How long it was recorded, or would have been: without the time the player had recording off.
static i64 session_length(const Session &s)
{
    i64 us = s.end_us - s.start_us - s.off_us;
    return us > 0 ? us : 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Text

// "40 s", "25 min", "2 h 14 min"
static void fmt_length(i64 us, char *out, i32 cap)
{
    i64 s = us > 0 ? us / 1000000 : 0;
    if (s < 60) snprintf(out, cap, "%lld s", (long long)s);
    else if (s < 3600) snprintf(out, cap, "%lld min", (long long)(s / 60));
    else if ((s / 60) % 60 == 0) snprintf(out, cap, "%lld h", (long long)(s / 3600));
    else snprintf(out, cap, "%lld h %lld min", (long long)(s / 3600), (long long)((s / 60) % 60));
}

// "19:02", or "14 Nov 19:02" on another day than today (or 7:02 pm, by the clock setting)
static void fmt_clock(i64 us, char *out, i32 cap)
{
    SYSTEMTIME t = local_time(us), today = local_time(now_us());
    char hm[16];
    fmt_hm(t, hm, sizeof hm);
    if (t.wYear == today.wYear && t.wMonth == today.wMonth && t.wDay == today.wDay) snprintf(out, cap, "%s", hm);
    else snprintf(out, cap, "%d %.3s %s", t.wDay, month_name(t.wMonth), hm);
}

static void fmt_stamp(i64 us, char *out, i32 cap)
{
    SYSTEMTIME t = local_time(us);
    snprintf(out, cap, "%04d-%02d-%02d %02d:%02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
}

// ---------------------------------------------------------------------------------------------------------------
// The Data record: name, game or custom, the real start and end, and which part has footage (docs/SPEC.md, "Folders").
// Named after the video once there is one, else after the name and start the way a session video would be.

static void session_write_record(Session *s)
{
    // Footage in another folder than the buffer isn't trimmed, so the recorder's oldest only clips the buffer's own
    i64 oldest = _wcsicmp(s->buffer.s, g_app.config.buffer_dir.s) ? 0 : g_app.recorder.oldest_us;
    i64 foot_from = s->start_us, foot_to = s->end_us;
    if (oldest && foot_from < oldest) foot_from = oldest;
    if (foot_to <= foot_from) foot_from = foot_to = 0; // none of it is in the buffer: only declared

    char stem[320];
    if (s->video[0]) {
        str_set(stem, s->video);
        size_t n = strlen(stem);
        if (n > 4 && !_stricmp(stem + n - 4, ".mp4")) stem[n - 4] = 0;
    } else {
        save_name_expand(g_app.config.session_names, s->name, s->start_us, stem, sizeof stem);
    }
    char rel[256];
    snprintf(rel, sizeof rel, "Data\\%s.session.txt", stem);

    wchar_t wrel[256];
    utf8_to_wide(rel, wrel, COUNT(wrel));
    Path file = path_join(g_app.config.save_dir, wrel), dir = file;
    *wcsrchr(dir.s, L'\\') = 0;
    SHCreateDirectoryExW(0, dir.s, 0);
    FILE *f = file_new(file);
    if (!f) {
        log_line("session %u: couldn't write its record (%d)", s->id, (int)GetLastError());
        return;
    }
    fprintf(f, "# Rekodr session record. Its video, if saved, has the same name with .mp4 in Sessions. Times are UTC\n"
               "# microseconds since 1970.\n");
    fprintf(f, "name = %s\nkind = %s\ngame = %s\n", s->name, s->custom ? "custom" : "game", s->exe);
    fprintf(f, "start_us = %lld\nend_us = %lld\n", (long long)s->start_us, (long long)s->end_us);
    fprintf(f, "footage_start_us = %lld\nfootage_end_us = %lld\n", (long long)foot_from, (long long)foot_to);
    fprintf(f, "video = %s\n", s->video);
    bool ok = file_new_done(f, file);
    if (!ok) {
        log_line("session %u: couldn't write its record (%d)", s->id, (int)GetLastError());
        return;
    }
    if (s->record[0] && strcmp(s->record, rel)) { // renamed (saved, or changed): the old one goes
        wchar_t old[256];
        utf8_to_wide(s->record, old, COUNT(old));
        DeleteFileW(path_join(g_app.config.save_dir, old).s);
    }
    str_set(s->record, rel);
    g_app.sessions.dirty = true;
}

// ---------------------------------------------------------------------------------------------------------------
// Saving

static bool session_save(Session *s)
{
    // Its folder's start clips it. Its exe goes with its name, so a game renamed since keeps its own choices; one
    // changed by hand (Change game) is another game, found by its name.
    // It keeps every track, its Mix takes every kind of sound, and its mics go in as Clip audio says (raw or not).
    ClipAudio all = {MIX_ALL, g_app.config.clip_audio.mic_raw, false};
    u32 job = save_range(s->start_us, s->end_us, SAVE_SESSION, s->name, &s->buffer, &all, false, s->stem,
                         s->picked ? "" : s->exe);
    if (!job) {
        log_line("session %u: couldn't queue the save", s->id);
        if (s->state == SES_ASKING) s->state = SES_NOT_SAVED;
        g_app.sessions.dirty = true;
        return false;
    }
    log_line("session %u: saving as job %u", s->id, job);
    s->job = job;
    s->state = SES_SAVING;
    g_app.sessions.dirty = true;
    ui_wake();
    return true;
}

static bool library_set_display_name(u64 key, const char *text, const char *name, const wchar_t *path); // library.cpp

// A saved session's video renamed in the Library, its record moved along by it: the session takes the new names,
// and the record's video line says the new one.
static void sessions_video_renamed(const char *from, const char *to)
{
    char stem[256], rel[300];
    str_set(stem, to);
    if (char *dot = strrchr(stem, '.')) *dot = 0;
    snprintf(rel, sizeof rel, "Data\\%s.session.txt", stem);
    Sessions &ss = g_app.sessions;
    for (i32 i = 0; i < COUNT(ss.items); i++) {
        Session *s = &ss.items[i];
        if (s->state == SES_FREE || _stricmp(s->video, from)) continue;
        str_set(s->video, to);
        str_set(s->record, rel);
        ss.dirty = true;
    }
    wchar_t wrel[300];
    utf8_to_wide(rel, wrel, COUNT(wrel));
    Path file = path_join(g_app.config.save_dir, wrel);
    char *text = read_file(file.s, 0);
    if (!text) return;
    FILE *f = file_new(file);
    if (f) {
        for (char *line = text; *line;) {
            char *end = strchr(line, '\n');
            size_t len = end ? (size_t)(end - line + 1) : strlen(line);
            if (!strncmp(line, "video = ", 8)) fprintf(f, "video = %s\n", to);
            else fwrite(line, 1, len, f);
            line += len;
        }
        file_new_done(f, file);
    }
    free(text);
}

// Follows the save jobs of sessions being saved.
static void sessions_check_saves()
{
    Sessions &ss = g_app.sessions;
    for (i32 i = 0; i < COUNT(ss.items); i++) {
        Session *s = &ss.items[i];
        if (s->state != SES_SAVING) continue;
        const SaveJobView *v = save_view(s->job);
        if (v && v->state < SAVE_DONE) continue;
        if (v && v->state == SAVE_DONE) {
            s->state = SES_SAVED;
            const char *base = strrchr(v->path, '\\');
            str_set(s->video, base ? base + 1 : v->path);
            session_write_record(s);
            log_line("session %u: saved", s->id);
            // Its display name goes with the file, keyed as the Library keys it (its size and time): the clip's .rkdr
            // file is its home from now on, so the session lets it go.
            wchar_t wp[MAX_PATH];
            WIN32_FILE_ATTRIBUTE_DATA fa;
            utf8_to_wide(v->path, wp, COUNT(wp));
            if (s->display_name[0] && GetFileAttributesExW(wp, GetFileExInfoStandard, &fa)) {
                u64 size = ((u64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
                i64 mt = filetime_to_us(fa.ftLastWriteTime);
                char stem[256];
                str_set(stem, s->video);
                if (char *dot = strrchr(stem, '.')) *dot = 0;
                u64 key = fnv64(&mt, sizeof mt, fnv64(&size, sizeof size));
                if (library_set_display_name(key, s->display_name, stem, wp)) s->display_name[0] = 0;
            }
        } else {
            s->state = SES_NOT_SAVED;
            log_line("session %u: the save %s; it's under unsaved sessions", s->id,
                     !v ? "was lost" : v->state == SAVE_FAILED ? "failed" : "was cancelled");
        }
        s->job = 0;
        ss.dirty = true;
        ui_wake();
    }
}

// Drops sessions whose footage has all left the buffer (open ones end first, so they never get here early). Only
// sessions in the recorder's own buffer folder are measured; those in another folder are sessions_away_take's.
static void sessions_expire()
{
    Sessions &ss = g_app.sessions;
    i64 oldest = g_app.recorder.oldest_us;
    if (!oldest) return; // not known yet
    for (i32 i = 0; i < COUNT(ss.items); i++) {
        Session *s = &ss.items[i];
        if (s->state == SES_FREE || s->state == SES_OPEN || s->state == SES_SAVING || s->end_us >= oldest ||
            _wcsicmp(s->buffer.s, g_app.config.buffer_dir.s))
            continue;
        if (s->state == SES_ASKING || s->state == SES_NOT_SAVED)
            log_line("session %u: not saved, and now gone from the buffer", s->id);
        *s = {};
        ss.dirty = true;
        ui_wake();
    }
}

static bool sessions_load();

// How far back the layers are kept: the buffer's oldest footage, or the start of a session in another folder, whose
// footage nothing trims. 0, which keeps them all, while sessions.txt can't be read. Main thread.
static i64 sessions_layers_from(i64 oldest)
{
    Sessions &ss = g_app.sessions;
    if (!ss.loaded && !sessions_load()) return 0;
    for (const Session &s : ss.items)
        if (s.state != SES_FREE && s.start_us < oldest && _wcsicmp(s.buffer.s, g_app.config.buffer_dir.s))
            oldest = s.start_us;
    return oldest;
}

// The next line of sessions.txt's text from *at, cut off there without its line end; 0 at the end.
static char *sessions_line(char **at)
{
    char *line = *at;
    if (!line || !*line) return 0;
    size_t len = strcspn(line, "\n");
    *at = line + len + (line[len] ? 1 : 0);
    while (len && line[len - 1] == '\r') len--;
    line[len] = 0;
    return line;
}

// sessions.txt's text, to free, 0 when there's none. False when it's there but can't be read: another program has it.
static bool sessions_text(char **text, DWORD *err)
{
    *text = read_file(path_join(g_app.paths.local_dir, L"sessions.txt").s, 0, err);
    return !*err || *err == ERROR_PATH_NOT_FOUND;
}

// The recorder's sessions_layers_from: main writes sessions.txt, so the recorder reads it, again only when it was
// written since, and takes the starts of the sessions in another folder than the buffer. While it can't be read, 0:
// every layer is kept, and the next call tries again, until the tries are over. The recorder's thread.
static ReadTries g_ses_file_tries;
static i64 sessions_file_layers_from(i64 oldest)
{
    if (g_ses_file_tries.over) return 0;
    static i64 size = -1, from_file = INT64_MAX;
    static FILETIME written;
    static char was_buffer[MAX_PATH * 3];
    Path file = path_join(g_app.paths.local_dir, L"sessions.txt");
    WIN32_FILE_ATTRIBUTE_DATA a = {};
    i64 now_size = GetFileAttributesExW(file.s, GetFileExInfoStandard, &a) ? (i64)a.nFileSizeHigh << 32 | a.nFileSizeLow
                                                                          : -2;
    char buffer[MAX_PATH * 3];
    wide_to_utf8(g_app.config.buffer_dir.s, buffer, sizeof buffer);
    if (now_size != size || CompareFileTime(&a.ftLastWriteTime, &written) || strcmp(buffer, was_buffer)) {
        DWORD err;
        char *text;
        if (!sessions_text(&text, &err)) {
            read_tries_failed(&g_ses_file_tries, "sessions: sessions.txt, for the layers,");
            return 0;
        }
        g_ses_file_tries = {};
        size = now_size, written = a.ftLastWriteTime, from_file = INT64_MAX;
        str_set(was_buffer, buffer);
        char *at = text;
        while (char *line = sessions_line(&at)) {
            char *fl[16];
            i32 n = split_tabs(line, fl, COUNT(fl));
            if ((n != 14 && n != 16) || strcmp(fl[0], "session") || !_stricmp(fl[13], buffer)) continue;
            i64 start = strtoll(fl[4], 0, 10);
            if (start > 0 && start < from_file) from_file = start;
        }
        free(text);
    }
    return from_file < oldest ? from_file : oldest;
}

// Sessions whose footage is in a folder that isn't the buffer (the buffer setting changed without it). Nothing trims
// such a folder, so a session there is dropped only when none of its footage is left, on a drive that is there; on a
// drive that isn't, it waits for the drive. Nor is one dropped when a run's list can't be read: its footage isn't known
// to be gone, and the next start looks again. At start a thread reads each folder's index (one can take seconds) and
// says which sessions have no footage; the main thread drops them (sessions_away_take). The indexes are kept, for
// Review and the Library's previews of those sessions (sessions_away_index).
enum { SES_AWAY_DIRS = 8 };
static struct {
    HANDLE        thread;
    volatile LONG done;    // the thread has finished: what follows is the main thread's to read
    bool          taken;   // sessions_away_take has dropped what it found
    bool          again;   // the buffer setting changed while it ran: check again once it's done
    i32           dir_count;
    Path          dirs[SES_AWAY_DIRS];
    BufferIdx    *idx[SES_AWAY_DIRS]; // heap; 0 when its drive isn't there
    i32           count;
    struct { u32 id; i64 from_us, to_us; i32 dir; bool gone; } items[COUNT(((Sessions *)0)->items)];
} g_ses_away;

static DWORD WINAPI sessions_away_main(void *)
{
    for (i32 d = 0; d < g_ses_away.dir_count; d++) {
        if (!buffer_drive_present(g_ses_away.dirs[d])) continue;
        BufferIdx *b = (BufferIdx *)calloc(1, sizeof(BufferIdx));
        if (!b) continue;
        if (!buffer_read(g_ses_away.dirs[d], b)) {
            buffer_idx_free(b);
            free(b);
            continue;
        }
        g_ses_away.idx[d] = b;
        for (i32 i = 0; i < g_ses_away.count; i++) {
            auto &it = g_ses_away.items[i];
            if (it.dir != d) continue;
            bool there = false;
            for (i32 k = 0; k < b->seg_count && !there; k++)
                there = b->segs[k].start_us < it.to_us && b->segs[k].end_us > it.from_us;
            it.gone = !there && !b->unread;
        }
    }
    InterlockedExchange(&g_ses_away.done, 1);
    ui_wake();
    return 0;
}

// Waits for the check thread and lets go of what it read.
static void sessions_away_reset()
{
    if (g_ses_away.thread) {
        WaitForSingleObject(g_ses_away.thread, INFINITE);
        CloseHandle(g_ses_away.thread);
    }
    for (i32 d = 0; d < g_ses_away.dir_count; d++) {
        if (!g_ses_away.idx[d]) continue;
        buffer_idx_free(g_ses_away.idx[d]);
        free(g_ses_away.idx[d]);
    }
    memset(&g_ses_away, 0, sizeof g_ses_away);
}

// At load: starts the check of the folders that aren't the buffer, if any session's footage is in one.
static void sessions_away_start()
{
    Sessions &ss = g_app.sessions;
    sessions_away_reset();
    for (const Session &s : ss.items) {
        if (s.state == SES_FREE || !_wcsicmp(s.buffer.s, g_app.config.buffer_dir.s)) continue;
        i32 d = 0;
        while (d < g_ses_away.dir_count && _wcsicmp(g_ses_away.dirs[d].s, s.buffer.s)) d++;
        if (d == SES_AWAY_DIRS) continue; // more folders than that: those sessions just stay
        if (d == g_ses_away.dir_count) g_ses_away.dirs[g_ses_away.dir_count++] = s.buffer;
        auto &it = g_ses_away.items[g_ses_away.count++];
        it.id = s.id;
        it.from_us = s.start_us;
        it.to_us = s.end_us;
        it.dir = d;
    }
    if (!g_ses_away.dir_count) {
        g_ses_away.done = 1;
        return;
    }
    g_ses_away.thread = CreateThread(0, 0, sessions_away_main, 0, 0, 0);
    if (!g_ses_away.thread) g_ses_away.done = 1; // nothing found gone: the sessions stay
}

// Main thread, once the check thread is done: drops the sessions it found without footage, if they're still in that
// folder and not being saved.
static void sessions_away_start();

static void sessions_away_take()
{
    if (!g_ses_away.done) return;
    if (g_ses_away.again) { // what it read is of the folders before the change
        sessions_away_start();
        return;
    }
    if (g_ses_away.taken) return;
    g_ses_away.taken = true;
    for (i32 d = 0; d < g_ses_away.dir_count; d++) {
        char a[MAX_PATH * 3];
        wide_to_utf8(g_ses_away.dirs[d].s, a, sizeof a);
        if (!g_ses_away.idx[d]) {
            log_line("sessions: %s isn't there; its sessions wait for it", a);
            continue;
        }
        i32 kept = 0;
        for (i32 i = 0; i < g_ses_away.count; i++) {
            const auto &it = g_ses_away.items[i];
            if (it.dir != d) continue;
            Session *s = session_find(it.id);
            if (!s || _wcsicmp(s->buffer.s, g_ses_away.dirs[d].s)) continue; // gone since, or moved
            if (!it.gone || s->state == SES_SAVING || s->state == SES_OPEN) {
                kept++;
                continue;
            }
            if (s->state == SES_ASKING || s->state == SES_NOT_SAVED)
                log_line("session %u: not saved, and its footage is gone from %s", s->id, a);
            *s = {};
            g_app.sessions.dirty = true;
            ui_wake();
        }
        if (kept) log_line("sessions: %d with their footage in %s, which isn't the buffer", kept, a);
    }
}

// The buffer setting changed: the folders that aren't the buffer are checked again, once a check under way is done.
static void sessions_away_restart()
{
    if (g_ses_away.thread && !g_ses_away.done) g_ses_away.again = true;
    else if (g_app.sessions.loaded) sessions_away_start();
}

// The buffer is another folder now, with nothing moved: its oldest footage isn't known until the recorder has looked
// there (within 30 s), so no session is dropped by the oldest of the folder left.
static void sessions_folder_changed()
{
    g_app.recorder.oldest_us = 0;
    sessions_away_restart();
}

// Unsaved sessions (not saved, or asking) whose footage is in `dir`.
static i32 sessions_unsaved_in(const Path &dir)
{
    i32 n = 0;
    for (const Session &s : g_app.sessions.items)
        if ((s.state == SES_NOT_SAVED || s.state == SES_ASKING) && !_wcsicmp(s.buffer.s, dir.s)) n++;
    return n;
}

static bool sessions_saving_in(const Path &dir)
{
    for (const Session &s : g_app.sessions.items)
        if (s.state == SES_SAVING && !_wcsicmp(s.buffer.s, dir.s)) return true;
    return false;
}

// The footage in `dir` was deleted (an old buffer, oldbuf.cpp): its sessions go. Returns how many unsaved ones went.
static i32 sessions_drop_in(const Path &dir)
{
    Sessions &ss = g_app.sessions;
    i32 lost = 0;
    for (Session &s : ss.items) {
        if (s.state == SES_FREE || s.state == SES_SAVING || _wcsicmp(s.buffer.s, dir.s)) continue;
        if (s.state == SES_NOT_SAVED || s.state == SES_ASKING) {
            log_line("session %u: not saved, and its old buffer was deleted", s.id);
            lost++;
        }
        s = {};
        ss.dirty = true;
    }
    ui_wake();
    return lost;
}

// The index of `dir`, a folder that isn't the buffer, as the start-up check read it. Null for the buffer, a folder no
// session is in, one whose drive isn't there, or before the check is done.
static const BufferIdx *sessions_away_index(const Path &dir)
{
    if (!g_ses_away.done) return 0;
    for (i32 d = 0; d < g_ses_away.dir_count; d++)
        if (!_wcsicmp(g_ses_away.dirs[d].s, dir.s)) return g_ses_away.idx[d];
    return 0;
}

// The buffer folder setting changed from `from` to `to`. Sessions whose footage was in `from` follow it: a move took
// the footage along, or there was none to take. With `only_open` the footage stayed in `from`: the sessions that ended
// stay with it, and an open one goes along, as it is recorded into `to` from now on. Sessions in another folder stay
// there.
static void sessions_buffer_moved(const Path &from, const Path &to, bool only_open)
{
    for (Session &s : g_app.sessions.items) {
        if (s.state == SES_FREE || _wcsicmp(s.buffer.s, from.s) || (only_open && s.state != SES_OPEN)) continue;
        s.buffer = to;
        g_app.sessions.dirty = true;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Detection

static void session_end(Session *s)
{
    Sessions &ss = g_app.sessions;
    char len[32];
    fmt_length(session_length(*s), len, sizeof len);
    ss.dirty = true;
    s->stopped_us = s->hole_us = 0;
    if (session_length(*s) < sessions_min_us()) {
        log_line("session %u: ended after %s, shorter than the minimum; dropped", s->id, len);
        *s = {};
        return;
    }
    const AppInfo *a = sessions_app(s->exe);
    SessionMode mode = a ? a->session_mode : SESSION_ASK;
    log_line("session %u: ended after %s", s->id, len);
    if (mode == SESSION_NEVER) { // changed to Never while it ran
        *s = {};
    } else if (mode == SESSION_ALWAYS) {
        session_save(s);
    } else {
        s->state = SES_ASKING;
        s->asked = false;
        ui_wake();
    }
}

// The game being played at `now` (empty on the desktop) and its process (0 = not known). Extends its session or
// starts one, and ends sessions whose game has been gone longer than the gap. For an exe several games share
// (javaw.exe) a new process is a new game started: the open session ends where it was and one starts for it.
static void sessions_observe(i64 now, const char *game, u32 pid = 0)
{
    Sessions &ss = g_app.sessions;
    bool found = false, shared = is_java_exe(game);
    for (i32 i = 0; i < COUNT(ss.items); i++) {
        Session *s = &ss.items[i];
        if (s->state != SES_OPEN || s->custom || !game[0] || strcmp(s->exe, game)) continue;
        if (shared && pid && s->pid && s->pid != pid) {
            log_line("session %u: %s is a new process; a new session starts", s->id, game);
            session_end(s);
            continue;
        }
        if (shared && pid) s->pid = pid;
        s->off_us += s->hole_us;
        s->hole_us = 0;
        s->end_us = now;
        found = true;
    }
    i64 gap = sessions_gap_us();
    for (i32 i = 0; i < COUNT(ss.items); i++) {
        Session *s = &ss.items[i];
        if (s->state == SES_OPEN && now - s->end_us > gap) session_end(s);
    }
    if (!found && sessions_game_ok(game)) {
        char name[128];
        sessions_game_name(game, name);
        Session *s = session_new(game, name, now, now);
        if (s) {
            if (shared) s->pid = pid;
            log_line("session %u: started, %s", s->id, game);
        }
    }
}

static const char *STATE_NAMES[] = {"free", "open", "asking", "not_saved", "saving", "saved"};

// sessions.txt is written by a thread of its own, so a slow disk never holds up the window. The main thread
// formats the file into a buffer and hands it over; a newer one replaces one not written yet.
static struct {
    SRWLOCK lock;
    HANDLE  wake, thread;
    char   *pending; // malloc'd text the thread hasn't taken yet; 0 = none
    i32     pending_len;
    bool    stop;
    Path    file;
} g_ses_writer = {SRWLOCK_INIT};

static DWORD WINAPI sessions_writer_main(void *)
{
    for (;;) {
        WaitForSingleObject(g_ses_writer.wake, INFINITE);
        AcquireSRWLockExclusive(&g_ses_writer.lock);
        char *text = g_ses_writer.pending;
        i32 len = g_ses_writer.pending_len;
        bool stop = g_ses_writer.stop;
        g_ses_writer.pending = 0;
        ReleaseSRWLockExclusive(&g_ses_writer.lock);
        if (text) {
            Path tmp = g_ses_writer.file;
            wcscat_s(tmp.s, L".tmp");
            FILE *f = _wfopen(tmp.s, L"wb");
            bool ok = f && fwrite(text, 1, len, f) == (size_t)len;
            if (f) ok = fclose(f) == 0 && ok;
            ok = ok && replace_file(tmp.s, g_ses_writer.file.s);
            if (!ok) log_line("sessions: couldn't save sessions.txt (%d)", (int)GetLastError());
            free(text);
        }
        if (stop) return 0;
    }
}

static void sessions_write()
{
    Sessions &ss = g_app.sessions;
    i32 cap = 512 + COUNT(ss.items) * MAX_PATH * 3 + COUNT(ss.items) * (64 + (i32)sizeof(Session)), len = 0;
    char *text = (char *)malloc(cap);
    if (!text) return;
    i64 now = now_us();
    len += snprintf(text + len, cap - len, "# Rekodr's open sessions and the ones still in the buffer. Rewritten by Rekodr.\n");
    len += snprintf(text + len, cap - len, "written_us\t%lld\nnext_id\t%u\n", (long long)now, ss.next_id);
    len += snprintf(text + len, cap - len, "# session  id  state  custom  start_us  end_us  exe  name  video  record  "
                                           "display_name  seen  picked  buffer, and once recording was off in it: "
                                           "off_us  stopped_us\n");
    for (i32 i = 0; i < COUNT(ss.items); i++) {
        const Session &s = ss.items[i];
        if (s.state == SES_FREE) continue;
        // A save in progress dies with rekodr: it comes back as not saved.
        SessionState st = s.state == SES_SAVING ? SES_NOT_SAVED : s.state;
        char buffer[MAX_PATH * 3];
        wide_to_utf8(s.buffer.s, buffer, sizeof buffer);
        len += snprintf(text + len, cap - len, "session\t%u\t%s\t%d\t%lld\t%lld\t%s\t%s\t%s\t%s\t%s\t%d\t%d\t%s",
                        s.id, STATE_NAMES[st], s.custom ? 1 : 0, (long long)s.start_us, (long long)s.end_us, s.exe,
                        s.name, s.video, s.record, s.display_name, s.seen ? 1 : 0, s.picked ? 1 : 0, buffer);
        if (s.off_us || s.stopped_us)
            len += snprintf(text + len, cap - len, "\t%lld\t%lld", (long long)s.off_us, (long long)s.stopped_us);
        len += snprintf(text + len, cap - len, "\n");
    }
    CHECK(len < cap, "sessions.txt fits its buffer; %d of %d", len, cap);

    if (!g_ses_writer.thread) {
        g_ses_writer.file = path_join(g_app.paths.local_dir, L"sessions.txt");
        g_ses_writer.wake = CreateEventW(0, FALSE, FALSE, 0);
        g_ses_writer.thread = CreateThread(0, 0, sessions_writer_main, 0, 0, 0);
    }
    AcquireSRWLockExclusive(&g_ses_writer.lock);
    free(g_ses_writer.pending); // never written: this one is newer
    g_ses_writer.pending = text;
    g_ses_writer.pending_len = len;
    ReleaseSRWLockExclusive(&g_ses_writer.lock);
    SetEvent(g_ses_writer.wake);
    ss.dirty = false;
    ss.written_us = now;
}

// On quit: writes what changed since the last write and waits for the file to be on disk.
static void sessions_stop()
{
    if (g_app.sessions.loaded && g_app.sessions.dirty) sessions_write();
    if (!g_ses_writer.thread) return;
    AcquireSRWLockExclusive(&g_ses_writer.lock);
    g_ses_writer.stop = true;
    ReleaseSRWLockExclusive(&g_ses_writer.lock);
    SetEvent(g_ses_writer.wake);
    if (WaitForSingleObject(g_ses_writer.thread, 5000) != WAIT_OBJECT_0) log_line("sessions: sessions.txt still writing at quit");
    CloseHandle(g_ses_writer.thread);
    g_ses_writer.thread = 0;
}

// What activity.tsv says happened before this run, worked out with the same rules as live detection.
struct SessionGuess { char exe[64]; i64 start_us, end_us; bool open; };
static SessionGuess g_guess[256];

static void sessions_replay(i64 alive_until)
{
    Sessions &ss = g_app.sessions;
    const i64 main_seen_until = alive_until; // sessions.txt's last write: a main decided what ended before it
    // This run's own lines are watched live.
    FILETIME created, x, k, u;
    GetProcessTimes(GetCurrentProcess(), &created, &x, &k, &u);
    i64 cutoff = filetime_to_us(created);
    // Rekodr (and the recorder with it) ran at least until the last video it wrote. A recorder that started before
    // this main and still runs watched from its start until now.
    i64 video_end = 0, written = 0;
    if (buffer_video_newest_end(g_app.config.buffer_dir, &video_end, &written) && video_end < cutoff &&
        video_end > alive_until)
        alive_until = video_end;
    i64 rec_since = InterlockedCompareExchange64(&g_ses_rec_since_us, 0, 0);
    if (rec_since && rec_since < cutoff && alive_until < cutoff) alive_until = cutoff;

    i64 gap = sessions_gap_us(), min = sessions_min_us();
    i32 n = 0;
    char prev[64] = {};
    i64 last_t = 0;
    AcquireSRWLockShared(&g_activity_lock);
    FILE *f = _wfopen(path_join(g_app.config.buffer_dir, L"activity.tsv").s, L"rb");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            char *tab = strchr(line, '\t');
            if (!tab) continue;
            *tab = 0;
            char *end = 0;
            i64 t = strtoll(line, &end, 10);
            if (end == line) continue;
            if (t >= cutoff) break;
            const char *game = trim(tab + 1);
            bool found = false;
            for (i32 i = 0; i < n; i++) {
                SessionGuess &g = g_guess[i];
                if (!g.open) continue;
                if (!strcmp(g.exe, prev)) g.end_us = t; // played until this change
                if (t - g.end_us > gap) g.open = false;
                else if (game[0] && !strcmp(g.exe, game)) found = true;
            }
            if (!found && sessions_game_ok(game)) {
                if (n == COUNT(g_guess)) { // only the recent past matters
                    memmove(g_guess, g_guess + 1, (n - 1) * sizeof g_guess[0]);
                    n--;
                }
                SessionGuess &g = g_guess[n++];
                str_set(g.exe, game);
                g.start_us = g.end_us = t;
                g.open = true;
            }
            str_set(prev, game);
            last_t = t;
        }
        fclose(f);
    }
    ReleaseSRWLockShared(&g_activity_lock);
    if (alive_until < last_t) alive_until = last_t;

    i64 now = now_us();
    i32 added = 0, asked = 0;
    for (i32 i = 0; i < n; i++) {
        SessionGuess &g = g_guess[i];
        if (g.open && prev[0] && !strcmp(g.exe, prev)) g.end_us = alive_until; // still on when Rekodr stopped
        bool still_open = g.open && now - g.end_us <= gap;
        // The recorder watched it end while main was down: it ended as it would have with main there
        bool ended_watched =
            !still_open && rec_since && rec_since <= g.end_us + gap && g.end_us + gap > main_seen_until;
        if (!still_open && g.end_us - g.start_us < min) continue;
        Session *known = 0;
        for (i32 j = 0; j < COUNT(ss.items) && !known; j++) {
            Session *s = &ss.items[j];
            if (s->state != SES_FREE && !s->custom && !strcmp(s->exe, g.exe) && s->start_us <= g.end_us + gap &&
                s->end_us + gap >= g.start_us)
                known = s;
        }
        if (known) {
            // An open session carries on to when its game was last seen; ended ones are already settled.
            // One recording was turned off in was last seen before that.
            if (known->state == SES_OPEN && !known->stopped_us && g.end_us > known->end_us) {
                known->end_us = g.end_us;
                if (g.start_us < known->start_us) known->start_us = g.start_us;
            }
            continue;
        }
        char name[128];
        sessions_game_name(g.exe, name);
        Session *s = session_new(g.exe, name, g.start_us, g.end_us);
        if (!s) break;
        added++;
        if (still_open) continue;
        // One that ended while nothing watched isn't asked about now; it waits under unsaved sessions. One the
        // recorder watched end is asked about, or saved, as if main had seen it: once, as sessions.txt keeps it.
        s->state = SES_NOT_SAVED;
        if (!ended_watched) continue;
        log_line("session %u: ended while main was down", s->id);
        session_end(s);
        asked++;
    }
    if (added) log_line("sessions: %d found in activity.tsv, %d of them ended while main was down", added, asked);
}

// The open sessions the player turned recording off in, at `now`: one whose game was last seen longer ago than the gap
// ends there. With `on` recording is on again, and the others carry on.
static void sessions_stopped(i64 now, bool on)
{
    for (Session &s : g_app.sessions.items) {
        if (s.state != SES_OPEN || !s.stopped_us) continue;
        if (now - s.end_us > sessions_gap_us()) {
            session_end(&s);
        } else if (on) {
            s.hole_us += now - s.stopped_us;
            s.stopped_us = 0;
            g_app.sessions.dirty = true;
        }
    }
}

// False while sessions.txt is there but can't be read (another program has it): nothing is loaded, and as only loaded
// sessions are written, the file stays as it is until a later call reads it. Sessions made by hand meanwhile stay.
// Once the tries are over it's false without a read.
static ReadTries g_ses_tries;
static bool sessions_load()
{
    Sessions &ss = g_app.sessions;
    if (g_ses_tries.over) return false;
    DWORD err;
    char *text;
    if (!sessions_text(&text, &err)) {
        if (!g_ses_tries.first_ms)
            log_line("sessions: sessions.txt can't be read (%lu): it's left as it is and tried again", err);
        read_tries_failed(&g_ses_tries, "sessions: sessions.txt");
        return false;
    }
    if (g_ses_tries.first_ms) log_line("sessions: sessions.txt can be read again");
    g_ses_tries = {};
    ss.loaded = true;
    i64 alive_until = 0; // Rekodr was watching at least until then
    i32 loaded = 0;
    if (text) {
        char *at = text;
        while (char *line = sessions_line(&at)) {
            char *fl[16];
            i32 n = split_tabs(line, fl, COUNT(fl));
            if (n == 2 && !strcmp(fl[0], "written_us")) {
                alive_until = strtoll(fl[1], 0, 10);
            } else if (n == 2 && !strcmp(fl[0], "next_id")) {
                u32 next = (u32)strtoul(fl[1], 0, 10);
                if (next > ss.next_id) ss.next_id = next;
            } else if ((n == 16 || n == 14 || n == 12) && !strcmp(fl[0], "session")) {
                // 12: 0.3.1's, with no picked or buffer
                SessionState st = SES_FREE;
                for (i32 i = 1; i < COUNT(STATE_NAMES); i++)
                    if (!strcmp(fl[2], STATE_NAMES[i])) st = (SessionState)i;
                if (st == SES_FREE || st == SES_SAVING) continue;
                u32 id = (u32)strtoul(fl[1], 0, 10);
                if (id > ss.next_id) ss.next_id = id;
                if (session_find(id)) id = ++ss.next_id; // one made by hand before the file could be read has it
                Session *s = session_slot();
                if (!s) break;
                s->id = id;
                s->state = st;
                s->custom = atoi(fl[3]) != 0;
                s->start_us = strtoll(fl[4], 0, 10);
                s->end_us = strtoll(fl[5], 0, 10);
                str_set(s->exe, fl[6]);
                str_set(s->name, fl[7]);
                str_set(s->video, fl[8]);
                str_set(s->record, fl[9]);
                str_set(s->display_name, fl[10]);
                s->seen = atoi(fl[11]) != 0;
                if (n >= 14) {
                    s->picked = atoi(fl[12]) != 0;
                    utf8_to_wide(fl[13], s->buffer.s, MAX_PATH);
                    if (n == 16) s->off_us = strtoll(fl[14], 0, 10), s->stopped_us = strtoll(fl[15], 0, 10);
                } else s->buffer = g_app.config.buffer_dir; // 0.3.1 had the one buffer
                loaded++;
            }
        }
        free(text);
    }
    if (loaded) log_line("sessions: %d carried over from the last run", loaded);
    sessions_away_start();
    sessions_replay(alive_until);
    // Recording off since the last run, or on again by this start
    for (Session &s : ss.items)
        if (keep_paused() && s.state == SES_OPEN && !s.custom && !s.stopped_us) s.stopped_us = s.end_us;
    sessions_stopped(now_us(), !keep_paused());
    // Neither the process nor the name of a shared exe survives a restart: its open session waits for the exe to
    // be named again, and ends where it was if that is another game.
    for (i32 i = 0; i < COUNT(ss.items); i++) {
        Session *s = &ss.items[i];
        if (s->state == SES_OPEN && !s->custom && is_java_exe(s->exe)) s->carried_us = s->end_us ? s->end_us : 1;
    }
    ss.dirty = true;
    return true;
}

// Is the window in front a game's, by the Games category recording goes by? Its exe (lower case) in `exe`, else "".
// A test copy with REKODR_TEST_GAME_FRONT=1 acts as if one is, and =0 as if none is, for measuring either way
// whatever is in front.
static bool game_window_in_front(char *exe = 0, i32 exe_cap = 0)
{
    if (exe && exe_cap) exe[0] = 0;
    char v[4] = {};
    if (is_test_copy() && GetEnvironmentVariableA("REKODR_TEST_GAME_FRONT", v, sizeof v)) return v[0] == '1';
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId()) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t path[MAX_PATH];
    DWORD len = MAX_PATH;
    bool game = false;
    if (QueryFullProcessImageNameW(h, 0, path, &len)) {
        wchar_t *base = wcsrchr(path, L'\\');
        base = base ? base + 1 : path;
        CharLowerBuffW(base, (DWORD)wcslen(base));
        char name[MAX_PATH * 3];
        wide_to_utf8(base, name, sizeof name);
        const AppInfo *a = sessions_app(name);
        game = a && app_category(g_app.config, *a) == CAT_GAME;
        if (game && exe && exe_cap) snprintf(exe, exe_cap, "%s", name);
    }
    CloseHandle(h);
    return game;
}

// Is a game (or anything else filling its monitor, such as an unsorted game or a video) in front? The popup waits
// until it isn't, so it never pulls the focus away mid-game. A game Rekodr knows has its exe (lower case) put in
// `exe`, else "".
static bool sessions_game_in_front(char *exe = 0, i32 exe_cap = 0)
{
    if (game_window_in_front(exe, exe_cap)) return true;
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId()) return false;
    if (fg == GetShellWindow() || fg == GetDesktopWindow()) return false;
    wchar_t cls[64] = {};
    GetClassNameW(fg, cls, COUNT(cls));
    if (!wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Progman")) return false; // the desktop
    RECT r;
    MONITORINFO mi = {sizeof mi};
    if (!GetWindowRect(fg, &r) || !GetMonitorInfoW(MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST), &mi)) return false;
    return r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top && r.right >= mi.rcMonitor.right &&
           r.bottom >= mi.rcMonitor.bottom;
}

static bool toast_session(const Session &s, i32 more); // toast.cpp

// Sessions the toast asked about and got no answer for (closed, ignored, or another button): unsaved, in the
// Library's Unsaved row.
static void sessions_not_now()
{
    Sessions &ss = g_app.sessions;
    for (i32 i = 0; i < COUNT(ss.items); i++) {
        Session *s = &ss.items[i];
        if (s->state != SES_ASKING || !s->asked) continue;
        s->state = SES_NOT_SAVED;
        ss.dirty = true;
        log_line("session %u: not now; unsaved", s->id);
    }
}

// The session toast, for the newest session that ended, once no game is in front. Sessions that end while it's
// up join it ("+N more").
static void sessions_prompt()
{
    Sessions &ss = g_app.sessions;
    Session *newest = 0;
    i32 n = 0;
    bool fresh = false;
    for (i32 i = 0; i < COUNT(ss.items); i++) {
        Session *s = &ss.items[i];
        if (s->state != SES_ASKING) continue;
        n++;
        fresh |= !s->asked;
        if (!newest || s->end_us > newest->end_us) newest = s;
    }
    if (!fresh) return;
    if (sessions_game_in_front()) {
        if (ss.waiting_logged != newest->id)
            log_line("session %u: the toast waits until no game is in front", newest->id);
        ss.waiting_logged = newest->id;
        return;
    }
    for (i32 i = 0; i < COUNT(ss.items); i++)
        if (ss.items[i].state == SES_ASKING) ss.items[i].asked = true;
    log_line("session %u: asking%s", newest->id, n > 1 ? ", with others waiting" : "");
    if (!toast_session(*newest, n - 1)) sessions_not_now();
}

// ---------------------------------------------------------------------------------------------------------------
// Main-thread entry points

static void sessions_tick()
{
    Sessions &ss = g_app.sessions;
    // The first load waits (10 s at most) for the recorder to be known: whether it watched while main was down
    static u64 first;
    if (!first) first = GetTickCount64();
    if (!ss.loaded && g_ses_wait_recorder && !InterlockedCompareExchange64(&g_ses_rec_since_us, 0, 0) &&
        GetTickCount64() - first < 10000)
        return;
    if (!ss.loaded && !sessions_load()) return; // the next tick tries again
    i64 now = now_us();
    // While recording is off nothing is played (keep.cpp): turned off by the player or in Games only, the open sessions
    // end once the gap has passed with no game.
    // Until the watcher has spoken (2 s after start) every game looks gone, and a carried-over session would end.
    if (keep_paused()) sessions_stopped(now, false);
    else if (ss.game_known) sessions_observe(now, keep_on() ? g_app.audio.game.s : "", g_app.audio.game_pid);
    sessions_check_saves();
    sessions_away_take();
    sessions_expire();
    sessions_prompt();
    bool open = false;
    for (i32 i = 0; i < COUNT(ss.items) && !open; i++) open = ss.items[i].state == SES_OPEN;
    if (ss.dirty || (open && now - ss.written_us > 10000000)) sessions_write(); // keeps the last-seen time fresh
    // The unsaved sessions' countdowns are in minutes: one redraw a minute keeps them right without drawing every second.
    if (g_app.ui.shown && now / 60000000 != ss.woke_minute) {
        ss.woke_minute = now / 60000000;
        ui_wake();
    }
}

// A game's name was found out after its session began (a modpack's window came up, or it was renamed by hand): the
// open session takes it. With `other_game` the exe is now a different game (one java, then another): the open
// session ends where it was, and the next look at what's played starts one for the new game.
static void sessions_game_renamed(const char *exe, bool other_game)
{
    // No name and no description: only its file name is known (a java not yet told apart). Its sessions keep theirs.
    const AppInfo *a = sessions_app(exe);
    if (a && !app_given_name(*a)[0] && !a->desc.s[0]) return;
    Sessions &ss = g_app.sessions;
    for (i32 i = 0; i < COUNT(ss.items); i++) {
        Session *s = &ss.items[i];
        if (s->state != SES_OPEN || s->custom || s->picked || strcmp(s->exe, exe)) continue;
        char name[128];
        sessions_game_name(exe, name);
        if (s->carried_us) {
            // Its window names Minecraft before the service names the modpack: that isn't the answer yet.
            if (!strcmp(name, "Minecraft") && strcmp(s->name, "Minecraft")) continue;
            if (strcmp(name, s->name)) {
                log_line("session %u: %s is another game after the restart; a new session starts", s->id, exe);
                s->end_us = s->carried_us;
                session_end(s);
                ss.dirty = true;
            }
            s->carried_us = 0;
            continue;
        }
        if (!strcmp(name, s->name)) continue;
        if (other_game) {
            log_line("session %u: %s is another game now; a new session starts", s->id, exe);
            session_end(s);
        } else {
            log_line("session %u: %s has its game's name", s->id, exe);
            str_set(s->name, name);
        }
        ss.dirty = true;
    }
}

// The player is turning recording off: the open sessions (not ones made by hand) stop there. They end there too, unless
// recording is on again within the gap.
static void sessions_pause(i64 now)
{
    Sessions &ss = g_app.sessions;
    if (!ss.loaded && !sessions_load()) return; // the load that works goes by whether recording is off
    for (Session &s : ss.items) {
        if (s.state != SES_OPEN || s.custom || s.stopped_us) continue;
        s.stopped_us = now;
        ss.dirty = true;
    }
}

// The player is turning recording on again.
static void sessions_resume(i64 now)
{
    if (!g_app.sessions.loaded && !sessions_load()) return;
    sessions_stopped(now, true);
}

static void sessions_on_game(const char *exe)
{
    Sessions &ss = g_app.sessions;
    ss.game_known = true;
    if (!ss.loaded && !sessions_load()) return; // the tick after the load sees the game
    if (keep_on()) sessions_observe(now_us(), exe, g_app.audio.game_pid);
}

// Saves a session from the list or the library.
static void sessions_save(u32 id)
{
    Session *s = session_find(id);
    if (s && s->state != SES_OPEN && s->state != SES_SAVING) session_save(s);
}

// Picks a game by its exe or shown name, for sessions made by hand.
static const AppInfo *sessions_game_named(const char *name)
{
    const Config &c = g_app.config;
    for (i32 i = 0; i < c.app_count; i++) {
        const AppInfo &a = c.apps[i];
        if (app_category(c, a) != CAT_GAME) continue;
        char shown[128];
        sessions_game_name(a.exe.s, shown);
        if (!_stricmp(a.exe.s, name) || !_stricmp(shown, name)) return &a;
    }
    return 0;
}

// A session made by hand (timeline or library): in and out points and a game or a typed name. Its record goes to
// Data straight away, so it exists before or without its video, and one longer than the buffer keeps its real
// start and end. If any of it is still in the buffer it's also listed as unsaved, to save from there (or
// with sessions_save). Returns its id, or 0 if it's only a record (none of it is in the buffer). `buffer` is the
// folder its footage is in, by default the buffer (the Timeline passes the folder it shows).
static u32 sessions_add_manual(i64 from_us, i64 to_us, const char *name, const Path *buffer = 0)
{
    if (to_us <= from_us) return 0;
    const AppInfo *game = sessions_game_named(name);
    char shown[128];
    if (game) {
        sessions_game_name(game->exe.s, shown);
    } else {
        str_set(shown, name);
        clean_name(shown);
        if (!shown[0]) str_set(shown, "Session");
    }
    Session *s = session_new(game ? game->exe.s : "", shown, from_us, to_us);
    if (!s) return 0;
    s->state = SES_NOT_SAVED;
    if (buffer) s->buffer = *buffer;
    session_write_record(s);
    char a[32], b[32];
    fmt_stamp(from_us, a, sizeof a);
    fmt_stamp(to_us, b, sizeof b);
    i64 oldest = g_app.recorder.oldest_us;
    if (oldest && to_us <= oldest && !_wcsicmp(s->buffer.s, g_app.config.buffer_dir.s)) {
        log_line("session %u: made by hand, %s to %s; none of it is in the buffer, so it's only a record", s->id, a, b);
        *s = {};
        g_app.sessions.dirty = true;
        return 0;
    }
    log_line("session %u: made by hand, %s to %s", s->id, a, b);
    ui_wake();
    return s->id;
}

// The Timeline's Save session: a session made by hand from `idx` and saved. It gets its record in Data
// and shows under unsaved sessions if the save fails. It is filed under `game`, the game picked; none picked: the
// game played most in the range, as an automatic session would be. `exe` is the picked game's, when known. A `stem`
// names its file instead of the name template. The save's job, 0 if it isn't saving.
static u32 sessions_save_range(const BufferIdx &idx, i64 from_us, i64 to_us, const char *game, const Path *buffer,
                               const char *stem = 0, const char *exe = 0)
{
    char name[128];
    str_set(name, game);
    const char *n = trim(name);
    GameTime top[1];
    if (!n[0] && games_in(idx, from_us, to_us, top, 1)) n = top[0].exe;
    u32 sid = sessions_add_manual(from_us, to_us, n, buffer);
    if (!sid) return 0;
    if (Session *made = session_find(sid)) {
        if (stem) str_set(made->stem, stem);
        if (exe && exe[0]) str_set(made->exe, exe);
    }
    sessions_save(sid);
    const Session *ses = session_find(sid);
    return ses && ses->state == SES_SAVING ? ses->job : 0;
}

// Change game on an unsaved session (one not saved or being saved): it is filed under `game`, and so is what is saved
// from it; detection doesn't rename it again. The service is told, as for a clip, with the clues of the session's
// own run when its exe is shared (gamedb_pick). True when the game changed.
static bool sessions_set_game(u32 id, const char *game)
{
    Session *s = session_find(id);
    if (!s || s->state == SES_SAVING || s->state == SES_SAVED || !game[0]) return false;
    char name[128];
    str_set(name, game);
    clean_name(name);
    if (!strcmp(name, s->name)) return false;
    char was[128];
    str_set(was, s->name);
    str_set(s->name, name);
    s->picked = true;
    if (s->record[0]) session_write_record(s);
    g_app.sessions.dirty = true;
    log_line("session %u: its game changed by hand", s->id);
    const AppInfo *a = s->exe[0] ? sessions_app(s->exe) : 0;
    AppCategory cat = a ? app_category(g_app.config, *a) : CAT_NONE;
    if (a && (cat == CAT_GAME || cat == CAT_NONE)) gamedb_pick(*a, was, game, s->pid);
    ui_wake();
    return true;
}

// The process of a shared exe's session covering from_us..to_us, while it is known (it isn't kept across a
// restart), else 0.
static u32 sessions_run_pid(const char *exe, i64 from_us, i64 to_us)
{
    for (const Session &s : g_app.sessions.items)
        if (s.state != SES_FREE && s.pid && !strcmp(s.exe, exe) && s.start_us <= to_us && s.end_us >= from_us)
            return s.pid;
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Unsaved sessions, shown as a row at the top of the Library's Sessions. Its rows are taken when it comes on
// screen (or a new session joins), so Save and Dismiss change a tile in place instead of closing up the row
// under the pointer.

static bool session_listed(const Session &s)
{
    return s.state == SES_ASKING || s.state == SES_NOT_SAVED || s.state == SES_SAVING;
}

static void sessions_rows_rebuild()
{
    Sessions &ss = g_app.sessions;
    ss.row_count = 0;
    for (i32 i = 0; i < COUNT(ss.items); i++)
        if (session_listed(ss.items[i])) ss.rows[ss.row_count++] = ss.items[i].id;
    // Newest first
    for (i32 i = 1; i < ss.row_count; i++) {
        u32 id = ss.rows[i];
        i64 end = session_find(id)->end_us;
        i32 j = i;
        while (j > 0 && session_find(ss.rows[j - 1])->end_us < end) {
            ss.rows[j] = ss.rows[j - 1];
            j--;
        }
        ss.rows[j] = id;
    }
}

// How long a session stays whole in the buffer, or how long the rest stays once its start has gone. One whose
// footage is in a folder the buffer left isn't trimmed: it says which drive that is.
static void session_time_left(const Session &s, char *out, i32 cap)
{
    if (_wcsicmp(s.buffer.s, g_app.config.buffer_dir.s)) {
        if (s.buffer.s[0] && s.buffer.s[1] == L':') snprintf(out, cap, "On %c:", (char)towupper(s.buffer.s[0]));
        else snprintf(out, cap, "In another folder");
        return;
    }
    i64 now = now_us(), oldest = g_app.recorder.oldest_us;
    // By length the buffer keeps buffer_hours; by size, about as long as it holds now.
    i64 keep = (i64)((g_app.config.buffer_hours > 0 ? g_app.config.buffer_hours : 24) * 3600e6);
    if (g_app.config.buffer_by_size) keep = oldest ? now - oldest : keep;
    bool start_gone = oldest && s.start_us < oldest;
    i64 us = (start_gone ? s.end_us : s.start_us) + keep - now;
    char left[32];
    if (us < 60000000) str_set(left, "under a minute");
    else if (us >= 48 * 3600e6) snprintf(left, sizeof left, "%d days", (i32)(us / (i64)(24 * 3600e6))); // "96 h" reads as minutes
    else fmt_length(us, left, sizeof left);
    if (start_gone) snprintf(out, cap, "Partly gone, %s left", left);
    else snprintf(out, cap, "%s left", left);
}

// The player has looked at session `id`: its row was drawn on the Sessions page, or Review was pressed on its
// toast. Dismissing the toast, or letting it time out, isn't looking.
static void session_seen(u32 id)
{
    Session *s = session_find(id);
    if (!s || s->seen) return;
    s->seen = true;
    g_app.sessions.dirty = true;
}

// How many unsaved sessions haven't been looked at yet (session_seen), for the Sessions header's badge.
static i32 sessions_unseen_count()
{
    i32 n = 0;
    for (const Session &s : g_app.sessions.items)
        if (session_listed(s) && !s.seen) n++;
    return n;
}

// Takes the rows again when the list comes on screen or a session joins it. The Library draws them.
static void sessions_unsaved_take()
{
    Sessions &ss = g_app.sessions;
    i32 frame = ImGui::GetFrameCount();
    bool rebuild = ss.drawn_frame != frame - 1;
    for (i32 i = 0; i < COUNT(ss.items) && !rebuild; i++) {
        if (!session_listed(ss.items[i])) continue;
        bool in = false;
        for (i32 r = 0; r < ss.row_count && !in; r++) in = ss.rows[r] == ss.items[i].id;
        rebuild = !in;
    }
    ss.drawn_frame = frame;
    if (rebuild) sessions_rows_rebuild();
}
