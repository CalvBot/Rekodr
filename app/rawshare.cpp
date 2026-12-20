// Share raw file: the player's links that hand a clip or session, as it is on disk, straight from this PC to the
// receiver's browser (p2p.cpp does the connections, rawui.cpp is the window).
//
// A share is made in steps, each on the main thread's raw_tick but the network check: an unsaved session is saved
// first (its save job), then the network check runs on a thread of its own (p2p_nat_check), then the share's line
// to the signaller opens and the link is live once the signaller has given its code. One thread (raw_thread) steps
// every live share: the signaller's messages, a connection per receiver, the bytes, the pings.
//
// Live links are kept in <local_dir>\rawshares.bin, encrypted for this Windows user (DPAPI), as each holds its PIN
// and its certificate's private key: a restart of Rekodr comes back to the same links. A link ends when it expires,
// when the player stops it, when the signaller says it is over, or when its footage goes: deleted from the Library,
// or found missing or a different size at a start and every hour after (raw_check_files_locked). Footage that goes
// ends the link at the signaller too, so its page says it is over. An ended link stays in the list for
// RAW_ENDED_DAYS with why it ended, for Recent shares, the Share menu and the Library card.
//
// The upload limit (Options > Sharing): Auto sends at full speed for the first 10 s of sending, then caps at 80% of
// what went, or 50% while a game is being recorded; it measures again every 30 min of sending. A step (5 to 100
// Mbps) caps at that; none sends as fast as the receivers take it.

static const i32 RAW_UPLOAD_STEPS[] = {5, 10, 25, 50, 100};
static void raw_ui_open_file(const wchar_t *path); // rawui.cpp: the window, for a saved file
static void raw_ui_open_session(u32 id);           // or for an unsaved session
enum { RAW_MAX = 8, RAW_ENDED_MAX = 16, RAW_VIEWS_MAX = RAW_MAX + RAW_ENDED_MAX, RAW_ENDED_DAYS = 7 };

enum RawState : u8 {
    RAW_FREE,
    RAW_SAVING,   // the session is being saved first
    RAW_CHECKING, // the network check is running
    RAW_OPENING,  // the line is opening: no code yet
    RAW_LIVE,     // the link works
    RAW_FAILED,   // it couldn't be made; `error` says why
    RAW_ENDED,    // a view only: a link that ended, and why (RawEnd)
};

// Why a link ended, for the ones kept to show (raw_end_text)
enum RawEnd : u8 {
    RAW_END_NONE,    // stopped by the player: not kept
    RAW_END_EXPIRED,
    RAW_END_OVER,    // the signaller ended it
    RAW_END_DELETED, // its footage was deleted from the Library
    RAW_END_GONE,    // its footage isn't where it was
    RAW_END_CHANGED, // its footage is a different size
    RAW_END_PINS,    // the signaller ended it after too many wrong PINs
};

// What the player sees of why, in full and short (Recent shares' rows)
static const char *raw_end_text(RawEnd why, bool brief)
{
    switch (why) {
    case RAW_END_EXPIRED: return brief ? "expired" : "It expired";
    case RAW_END_DELETED: return brief ? "footage deleted" : "Its footage was deleted";
    case RAW_END_GONE: return brief ? "footage moved or deleted" : "Its footage was moved or deleted";
    case RAW_END_CHANGED: return brief ? "footage changed" : "Its footage changed";
    case RAW_END_PINS: return brief ? "too many wrong PINs" : "Too many wrong PINs were tried";
    default: return brief ? "ended" : "Rekodr's service ended it";
    }
}

struct RawEnded {
    u32    id;
    char   name[256];
    Path   path; // its (first) file
    RawEnd why;
    i64    at;   // Unix seconds
};

struct RawShare {
    u32      id;       // 1, 2, ... while Rekodr runs; 0 for a free slot
    RawState state;
    char     name[256]; // what Recent shares shows: the file's name
    P2pFile  files[P2P_FILES_MAX];
    i32      file_count;
    i64      size;
    bool     pin;
    i32      days;
    u32      save_job;  // RAW_SAVING: the session's save
    u64      opening_ms; // when RAW_OPENING began (GetTickCount64)
    P2pNat   nat;       // what the network check found
    char     error[160];
    // From RAW_OPENING on, the thread's alone (under g_raw.lock): the link, its line, its receivers
    P2pShare share;
    P2pLine  line;
    bool     line_on;
    i32      done_logged; // downloads the log has been told of
    RawEnd   ending;      // its footage went: the link ends, at the signaller too, once it answered the make
    bool     stopping;    // the player stopped it: the signaller hears stop on each connection until it says over
    bool     closing;     // raw_thread is closing its line without g_raw.lock: nothing else touches it
    i64      sent;        // bytes sent, receivers that downloaded it and those downloading now, as raw_thread last
    i32      done, sending; // saw them: the receivers are its own (the window reads these)
};
enum { RAW_REFUSED_MAX = 5 }; // makes refused in a row on coming back to a link before it ends

// What the window shows of a share, copied out by the thread so drawing never waits on it
struct RawView {
    u32      id;
    RawState state;
    char     name[256], url[160], pin[8], error[160];
    Path     path;      // its (first) file
    RawEnd   why;       // RAW_ENDED: why
    i64      size, expires, sent; // expires: 0 for Forever, or the time a RAW_ENDED link ended
    i32      done, sending;
    bool     unreached; // the link has waited a while for the service: it keeps trying
    P2pNat   nat;
    f32      save_progress;
};

struct RawShares {
    SRWLOCK       lock;      // the shares, between the main thread and raw_thread
    RawShare      items[RAW_MAX];
    RawEnded      ended[RAW_ENDED_MAX]; // newest first
    i32           ended_count;
    u64           checked_ms; // the footage was last checked (GetTickCount64), 0 not yet
    u32           next_id;
    HANDLE        thread;
    volatile LONG stop;
    bool          dirty;     // rawshares.bin is out of date (written by raw_tick)
    bool          loaded;
    ReadTries     tries;     // at rawshares.bin: while first_ms is set it's unread, and not written
    SRWLOCK       view_lock;
    RawView       views[RAW_VIEWS_MAX];
    i32           view_count;
    P2pRate       rate;      // the thread's
    i64           measured;  // Auto: bytes a second measured, 0 not yet
    u64           measure_from_ms;
    i64           measure_from_bytes;
    u64           measured_at_ms;
    volatile LONG recording_game; // set by raw_tick: Auto halves
    volatile LONG upload;         // config.raw_upload, as raw_tick last saw it
};
static RawShares g_raw;

static Path raw_store_path() { return path_join(g_app.paths.local_dir, L"rawshares.bin"); }

// --- Keeping the links --------------------------------------------------------------------------------------------
// One line per link the signaller gave a code, tab-separated: code, expires, days, PIN ("-" for none), salt (hex),
// owner (hex), what the signaller is still to hear ("-" nothing, "s" stop, else why its footage went), name, the
// files as path|name|size joined by "*", then the certificate and its key with each newline as "~"; then one per
// ended link: "!", why, when, name, path. The whole file is encrypted with CryptProtectData for this user. A link
// still to hear stop is kept until it has, even when Rekodr closes before it could reach the signaller.

static void raw_pem_flat(const char *in, char *out, i32 cap)
{
    i32 n = 0;
    for (; *in && n < cap - 1; in++)
        if (*in != '\r') out[n++] = *in == '\n' ? '~' : *in;
    out[n] = 0;
}

static void raw_pem_unflat(char *s)
{
    for (; *s; s++)
        if (*s == '~') *s = '\n';
}

// Writes every link with a code, and the ended ones, unless the file couldn't be read; the caller holds g_raw.lock
static void raw_save_locked()
{
    if (g_raw.tries.first_ms) return;
    size_t cap = RAW_MAX * 8192 + RAW_ENDED_MAX * 1200 + 64, n = 0;
    char *text = (char *)calloc(1, cap);
    if (!text) return;
    for (RawShare &r : g_raw.items) {
        if (r.state < RAW_OPENING || r.state > RAW_LIVE || r.closing) continue;
        const P2pLink &l = r.share.link;
        char code[40];
        AcquireSRWLockShared(&r.share.lock); // the code and expiry come in while raw_thread steps it
        str_set(code, l.code);
        i64 expires = l.expires;
        ReleaseSRWLockShared(&r.share.lock);
        if (!code[0]) continue;
        char salt[33], owner[65], end[8], cert[1100], key[600], files[P2P_FILES_MAX * 800] = "";
        hex_of(l.salt, 16, salt);
        hex_of(l.owner, 32, owner);
        if (r.stopping) str_set(end, "s");
        else if (r.ending) snprintf(end, sizeof end, "%d", (int)r.ending);
        else str_set(end, "-");
        raw_pem_flat(l.cert.cert, cert, sizeof cert);
        raw_pem_flat(l.cert.key, key, sizeof key);
        for (i32 i = 0, k = 0; i < r.file_count; i++) {
            char path[MAX_PATH * 3];
            wide_to_utf8(r.files[i].path.s, path, sizeof path);
            k += snprintf(files + k, sizeof files - k, "%s%s|%s|%lld", i ? "*" : "", path, r.files[i].name,
                          r.files[i].size);
        }
        n += snprintf(text + n, cap - n, "%s\t%lld\t%d\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n", code, expires,
                      l.days, l.pin[0] ? l.pin : "-", salt, owner, end, r.name, files, cert, key);
        SecureZeroMemory(owner, sizeof owner);
    }
    for (i32 i = 0; i < g_raw.ended_count; i++) {
        const RawEnded &e = g_raw.ended[i];
        char path[MAX_PATH * 3];
        wide_to_utf8(e.path.s, path, sizeof path);
        n += snprintf(text + n, cap - n, "!\t%d\t%lld\t%s\t%s\n", (int)e.why, e.at, e.name, path);
    }
    Path p = raw_store_path();
    if (!n) {
        delete_file(p.s);
        free(text);
        return;
    }
    DATA_BLOB in = {(DWORD)n, (BYTE *)text}, out = {};
    if (CryptProtectData(&in, L"rekodr raw shares", 0, 0, 0, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        Path tmp = p;
        wcsncat(tmp.s, L".new", MAX_PATH - wcslen(tmp.s) - 1);
        FILE *f = _wfopen(tmp.s, L"wb");
        bool ok = f && fwrite(out.pbData, 1, out.cbData, f) == out.cbData;
        if (f) ok = fclose(f) == 0 && ok;
        if (!ok || !replace_file(tmp.s, p.s)) {
            DeleteFileW(tmp.s);
            log_line("raw: couldn't write the links");
        }
        LocalFree(out.pbData);
    }
    SecureZeroMemory(text, cap);
    free(text);
}

static void raw_end_locked(RawShare &r, RawEnd why);

// Reads the links kept, as live shares whose lines open once the thread runs, beside those made since a try before
// that failed; the caller holds g_raw.lock
static void raw_load_locked()
{
    i64 len;
    DWORD err;
    BYTE *raw = (BYTE *)read_file(raw_store_path().s, &len, &err);
    if (err && err != ERROR_PATH_NOT_FOUND) {
        if (!g_raw.tries.first_ms)
            log_line("raw: the kept links can't be read (%lu): they're left as they are and tried again", err);
        read_tries_failed(&g_raw.tries, "raw: rawshares.bin");
        return;
    }
    if (g_raw.tries.first_ms) g_raw.dirty = true; // what was made meanwhile goes into it
    g_raw.tries = {};
    if (!raw) return;
    bool got = len > 0 && len < (1 << 20);
    DATA_BLOB in = {(DWORD)len, raw}, out = {};
    if (!got || !CryptUnprotectData(&in, 0, 0, 0, 0, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        free(raw);
        log_line("raw: the kept links couldn't be read");
        return;
    }
    free(raw);
    char *text = (char *)calloc(1, out.cbData + 1);
    memcpy(text, out.pbData, out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    i64 now = _time64(0);
    char *next = 0;
    for (char *line = strtok_s(text, "\n", &next); line; line = strtok_s(0, "\n", &next)) {
        char *col[11] = {};
        i32 nc = 0;
        for (char *c = line; nc < 11;) {
            col[nc++] = c;
            char *tab = strchr(c, '\t');
            if (!tab) break;
            *tab = 0;
            c = tab + 1;
        }
        if (!strcmp(col[0], "!")) { // an ended link
            if (nc < 5 || g_raw.ended_count >= RAW_ENDED_MAX) continue;
            if (_atoi64(col[2]) < now - RAW_ENDED_DAYS * 86400) continue;
            RawEnded &e = g_raw.ended[g_raw.ended_count++];
            e = {};
            e.id = ++g_raw.next_id;
            e.why = (RawEnd)atoi(col[1]);
            e.at = _atoi64(col[2]);
            str_set(e.name, col[3]);
            utf8_to_wide(col[4], e.path.s, MAX_PATH);
            continue;
        }
        if (nc < 11) continue;
        RawShare *r = 0;
        for (RawShare &x : g_raw.items)
            if (!r && x.state == RAW_FREE) r = &x;
        if (!r) break;
        *r = {};
        r->id = ++g_raw.next_id;
        str_set(r->name, col[7]);
        char *fnext = 0;
        for (char *fl = strtok_s(col[8], "*", &fnext); fl && r->file_count < P2P_FILES_MAX;
             fl = strtok_s(0, "*", &fnext)) {
            char *a = strchr(fl, '|'), *b = a ? strchr(a + 1, '|') : 0;
            if (!b) continue;
            *a = *b = 0;
            P2pFile &pf = r->files[r->file_count++];
            utf8_to_wide(fl, pf.path.s, MAX_PATH);
            str_set(pf.name, a + 1);
            pf.size = _atoi64(b + 1);
            r->size += pf.size;
        }
        P2pLink &l = r->share.link;
        str_set(l.code, col[0]);
        l.expires = _atoi64(col[1]);
        l.days = r->days = atoi(col[2]);
        if (strcmp(col[3], "-")) str_set(l.pin, col[3]);
        r->pin = l.pin[0] != 0;
        unhex(col[4], l.salt, 16);
        unhex(col[5], l.owner, 32);
        if (!strcmp(col[6], "s")) r->stopping = true;
        else if (strcmp(col[6], "-")) r->ending = (RawEnd)atoi(col[6]);
        raw_pem_unflat(col[9]);
        raw_pem_unflat(col[10]);
        str_set(l.cert.cert, col[9]);
        str_set(l.cert.key, col[10]);
        // one that expired while Rekodr was closed is kept as ended; one that can't be read is dropped
        bool told = r->stopping || r->ending; // still to tell the signaller: its line comes back for that
        if (r->file_count && l.expires && l.expires <= now)
            raw_end_locked(*r, told ? r->ending : RAW_END_EXPIRED);
        else if (r->file_count && p2p_cert_load(&l.cert)) r->state = RAW_OPENING;
        else SecureZeroMemory(r, sizeof *r);
    }
    SecureZeroMemory(text, out.cbData);
    free(text);
}

// --- The thread -----------------------------------------------------------------------------------------------------

// The upload limit now, in bytes a second (0: none), from the setting and Auto's measure. Called on the thread.
static i64 raw_rate_now(i64 sent_total, bool sending)
{
    i32 up = (i32)g_raw.upload;
    if (up < 0) return 0;
    if (up > 0) return (i64)up * 1000000 / 8;
    u64 now = GetTickCount64();
    if (!sending) {
        g_raw.measure_from_ms = 0;
        return g_raw.measured ? g_raw.measured * (g_raw.recording_game ? 50 : 80) / 100 : 0;
    }
    bool stale = !g_raw.measured || now - g_raw.measured_at_ms > 30 * 60 * 1000;
    if (stale) { // full speed for 10 s of sending, then what went is the measure
        if (!g_raw.measure_from_ms) {
            g_raw.measure_from_ms = now;
            g_raw.measure_from_bytes = sent_total;
        } else if (now - g_raw.measure_from_ms >= 10000) {
            i64 got = (sent_total - g_raw.measure_from_bytes) * 1000 / (i64)(now - g_raw.measure_from_ms);
            if (got > 0) {
                g_raw.measured = got;
                log_line("raw: upload measured at %.1f Mbps", got * 8 / 1e6);
            }
            g_raw.measured_at_ms = now;
            g_raw.measure_from_ms = 0;
        }
        if (g_raw.measure_from_ms) return 0;
    }
    return g_raw.measured * (g_raw.recording_game ? 50 : 80) / 100;
}

static void raw_view_publish_locked()
{
    static RawView v[RAW_VIEWS_MAX];
    i32 n = 0;
    for (RawShare &r : g_raw.items) {
        if (r.state == RAW_FREE || r.stopping || r.closing) continue; // a stopped one is gone for the player
        RawView &x = v[n++];
        x = {};
        x.id = r.id;
        x.state = r.state;
        str_set(x.name, r.name);
        str_set(x.error, r.error);
        x.size = r.size;
        x.path = r.files[0].path;
        x.nat = r.nat;
        if (r.state == RAW_SAVING) {
            const SaveJobView *sv = save_view(r.save_job);
            x.save_progress = sv ? sv->progress : 0;
        }
        if (r.state >= RAW_OPENING && r.state <= RAW_LIVE) {
            AcquireSRWLockShared(&r.share.lock); // the code and expiry come in while raw_thread steps it
            p2p_link_url(r.share.link, x.url, sizeof x.url);
            x.expires = r.share.link.expires;
            ReleaseSRWLockShared(&r.share.lock);
            str_set(x.pin, r.share.link.pin);
            x.sent = r.sent;
            x.done = r.done;
            x.sending = r.sending;
            x.unreached = r.state == RAW_OPENING && r.opening_ms && GetTickCount64() - r.opening_ms > 15000;
        }
        if (r.ending) { // ended already for the player, while the signaller is still to hear it
            x.state = RAW_ENDED;
            x.why = r.ending;
            x.url[0] = 0;
        }
    }
    for (i32 i = 0; i < g_raw.ended_count; i++) {
        const RawEnded &e = g_raw.ended[i];
        RawView &x = v[n++];
        x = {};
        x.id = e.id;
        x.state = RAW_ENDED;
        str_set(x.name, e.name);
        x.path = e.path;
        x.why = e.why;
        x.expires = e.at;
    }
    AcquireSRWLockExclusive(&g_raw.view_lock);
    memcpy(g_raw.views, v, n * sizeof *v);
    g_raw.view_count = n;
    ReleaseSRWLockExclusive(&g_raw.view_lock);
}

// Ends a share's link and frees its slot, keeping it as ended with `why` unless the player stopped it (none); the
// caller holds g_raw.lock, and its line has ended
static void raw_end_locked(RawShare &r, RawEnd why)
{
    if (why != RAW_END_NONE && r.file_count) {
        i32 keep = ImMin(g_raw.ended_count, (i32)RAW_ENDED_MAX - 1);
        memmove(g_raw.ended + 1, g_raw.ended, keep * sizeof *g_raw.ended);
        g_raw.ended_count = keep + 1;
        RawEnded &e = g_raw.ended[0];
        e = {};
        e.id = r.id;
        str_set(e.name, r.name);
        e.path = r.files[0].path;
        e.why = why;
        e.at = _time64(0);
        log_line("raw: link %u ended: %s", r.id, raw_end_text(why, true));
    }
    p2p_share_free(&r.share);
    SecureZeroMemory(&r, sizeof r);
    g_raw.dirty = true;
}

static bool raw_stun();

// A link raw_thread ends: its line closes without g_raw.lock, as that waits on the line's thread
struct RawEnding {
    RawShare *r;
    RawEnd    why;
};

static DWORD WINAPI raw_thread(void *)
{
    while (!g_raw.stop) {
        bool busy = false;
        RawEnding ends[RAW_MAX];
        i32 end_count = 0;
        auto end = [&](RawShare &r, RawEnd why) {
            r.closing = true;
            ends[end_count++] = {&r, why};
        };
        RawShare *steps[RAW_MAX];
        i32 step_count = 0;
        i64 sent_total = 0;
        bool sending = false;
        AcquireSRWLockExclusive(&g_raw.lock);
        for (RawShare &r : g_raw.items) {
            if (r.closing) continue;
            bool told = r.stopping || r.ending; // the player is done with it; only the signaller is still to hear
            if (told && !r.share.link.code[0]) { // the signaller never gave it a code: nothing there to stop
                end(r, r.stopping ? RAW_END_NONE : r.ending);
                continue;
            }
            if (r.state == RAW_OPENING && !r.line_on) {
                r.opening_ms = GetTickCount64();
                if (!r.share.make) { // a link kept from before: its make message again
                    P2pLink link = r.share.link;
                    p2p_share_on(&r.share, link, r.files, r.file_count, raw_stun(), 0, 0);
                    SecureZeroMemory(&link, sizeof link);
                }
                r.share.rate = &g_raw.rate;
                if (r.share.make && p2p_line_start(&r.line, &r.share, g_gamedb.raw_service, g_gamedb.raw_service_key))
                    r.line_on = true;
                else {
                    str_set(r.error, "The link couldn't be made");
                    r.state = RAW_FAILED;
                }
            }
            if (r.line_on) steps[step_count++] = &r;
        }
        ReleaseSRWLockExclusive(&g_raw.lock);
        // The sending, without g_raw.lock: it reads the footage and talks to the receivers, and the window must
        // never wait on that. What the main thread does to these shares meanwhile is set flags only.
        for (i32 k = 0; k < step_count; k++) {
            RawShare &r = *steps[k];
            if (r.stopping || r.ending) { // nobody gets its footage any more, from now: not even those downloading
                r.share.closing = true;
                for (i32 i = 0; i < P2P_RECEIVERS_MAX; i++)
                    if (r.share.rx[i]) p2p_rx_free(r.share.rx[i]), r.share.rx[i] = 0;
                if (r.share.made && !r.share.stop_said) p2p_share_say_stop(&r.share); // again until it says over
            }
            p2p_share_step(&r.share);
            p2p_line_tick(&r.line);
        }
        AcquireSRWLockExclusive(&g_raw.lock);
        for (i32 k = 0; k < step_count; k++) {
            RawShare &r = *steps[k];
            bool told = r.stopping || r.ending;
            r.sent = p2p_share_sent(&r.share); // for the window, which can't read the receivers
            r.done = r.share.done;
            r.sending = r.share.sending;
            if (r.state == RAW_OPENING && r.share.made && !told) { // the signaller has it: kept ones too
                r.state = RAW_LIVE;
                g_raw.dirty = true;
                log_line("raw: link %u is live", r.id);
                if (is_test_copy()) { // the end-to-end runs read it from the log
                    char url[160];
                    p2p_link_url(r.share.link, url, sizeof url);
                    log_line("raw: test link %s pin %s", url, r.share.link.pin);
                }
            }
            if (r.share.done != r.done_logged) {
                r.done_logged = r.share.done;
                log_line("raw: link %u downloaded %d time%s", r.id, r.done_logged, r.done_logged == 1 ? "" : "s");
            }
            if (r.share.bad && r.state == RAW_OPENING && !r.share.link.code[0]) {
                log_line("raw: the signaller refused link %u", r.id);
                end(r, RAW_END_NONE);
                continue;
            }
            if (r.share.bad >= RAW_REFUSED_MAX) { // coming back: the next lines try, a few times
                log_line("raw: the signaller refused coming back to link %u %d times", r.id, r.share.bad);
                end(r, told ? (r.stopping ? RAW_END_NONE : r.ending) : RAW_END_OVER);
                continue;
            }
            bool expired = r.share.link.expires && _time64(0) >= r.share.link.expires;
            if (r.share.over || expired) {
                log_line("raw: link %u is over", r.id);
                RawEnd why = expired ? RAW_END_EXPIRED : r.share.over_pins ? RAW_END_PINS : RAW_END_OVER;
                end(r, told ? (r.stopping ? RAW_END_NONE : r.ending) : why);
                continue;
            }
            sent_total += r.sent;
            if (r.sending) sending = busy = true;
        }
        p2p_rate_set(&g_raw.rate, raw_rate_now(sent_total, sending));
        raw_view_publish_locked();
        ReleaseSRWLockExclusive(&g_raw.lock);
        for (i32 i = 0; i < end_count; i++) {
            RawShare &r = *ends[i].r;
            if (r.line_on) p2p_line_end(&r.line);
            r.line_on = false;
        }
        if (end_count) {
            AcquireSRWLockExclusive(&g_raw.lock);
            for (i32 i = 0; i < end_count; i++) raw_end_locked(*ends[i].r, ends[i].why);
            raw_view_publish_locked();
            ReleaseSRWLockExclusive(&g_raw.lock);
        }
        Sleep(busy ? 2 : 50);
    }
    return 0;
}

// --- The main thread ---------------------------------------------------------------------------------------------

// Whether links reach the STUN servers: not a test copy's on a test signaller on this PC, whose receivers are here
static bool raw_stun()
{
    wchar_t host[128];
    utf8_to_wide(g_gamedb.raw_service, host, COUNT(host));
    return !(is_test_copy() && loopback_port(host));
}

static DWORD WINAPI raw_nat_thread(void *ctx)
{
    u32 id = (u32)(uintptr_t)ctx;
    bool stun = raw_stun();
    P2pNat nat = stun ? p2p_nat_check(P2P_STUN, COUNT(P2P_STUN), 3000) : P2P_NAT_EASY;
    AcquireSRWLockExclusive(&g_raw.lock);
    for (RawShare &r : g_raw.items) {
        if (r.id != id || r.state != RAW_CHECKING) continue;
        r.nat = nat;
        if (nat == P2P_NAT_BLOCKED) {
            str_set(r.error, "Your network blocks direct connections, so nobody could download this");
            r.state = RAW_FAILED;
        } else if (!p2p_share_start(&r.share, r.files, r.file_count, r.pin, r.days, stun, 0, 0)) {
            str_set(r.error, "The link couldn't be made");
            r.state = RAW_FAILED;
        } else {
            r.state = RAW_OPENING;
        }
    }
    raw_view_publish_locked();
    ReleaseSRWLockExclusive(&g_raw.lock);
    return 0;
}

static void raw_start()
{
    if (g_raw.thread) return;
    InitializeSRWLock(&g_raw.lock);
    InitializeSRWLock(&g_raw.view_lock);
    AcquireSRWLockExclusive(&g_raw.lock);
    raw_load_locked();
    g_raw.loaded = true;
    raw_view_publish_locked();
    ReleaseSRWLockExclusive(&g_raw.lock);
    g_raw.thread = CreateThread(0, 0, raw_thread, 0, 0, 0);
}

// Whether Share raw file's service is set (test copies have none)
static bool raw_has_service() { return g_gamedb.raw_service[0] && g_gamedb.raw_service_key[0]; }

// Whether a raw file link can be made at all: Share raw file's own switch is on and its service is set. Game
// detection's switch plays no part.
static bool raw_can_share() { return g_app.config.raw_share && raw_has_service(); }

// Whether links kept from before are there to take up: with the switch off too, as their stop is still to be said
static bool raw_to_start()
{
    return !g_raw.thread && raw_has_service() && GetFileAttributesW(raw_store_path().s) != INVALID_FILE_ATTRIBUTES;
}

// A new share of `path` (a saved file), or of the session whose save job is `save_job` (path then comes from it),
// lasting `days` (0 Forever). Returns its id, 0 when there's no room.
static u32 raw_share_new(const wchar_t *path, u32 save_job, bool pin, i32 days)
{
    raw_start();
    AcquireSRWLockExclusive(&g_raw.lock);
    RawShare *r = 0;
    for (RawShare &x : g_raw.items)
        if (!r && x.state == RAW_FREE) r = &x;
    u32 id = 0;
    if (r) {
        *r = {};
        r->id = id = ++g_raw.next_id;
        r->pin = pin;
        r->days = days;
        if (save_job) {
            r->save_job = save_job;
            r->state = RAW_SAVING;
            str_set(r->name, "Saving the session");
        } else {
            r->files[0].path = {};
            wcsncpy_s(r->files[0].path.s, path, _TRUNCATE);
            r->state = RAW_CHECKING;
        }
    }
    raw_view_publish_locked();
    ReleaseSRWLockExclusive(&g_raw.lock);
    return id;
}

// The link of `r` ends now, for everyone; the caller holds g_raw.lock
static void raw_stop_locked(RawShare &r)
{
    log_line("raw: link %u stopped", r.id);
    if (r.state >= RAW_OPENING && r.state <= RAW_LIVE) { // raw_thread ends it, and the signaller hears stop
        r.stopping = true;
        g_raw.dirty = true;
    } else {
        raw_end_locked(r, RAW_END_NONE);
    }
}

// Stop sharing
static void raw_share_stop(u32 id)
{
    AcquireSRWLockExclusive(&g_raw.lock);
    for (RawShare &r : g_raw.items)
        if (r.id == id && r.state != RAW_FREE && !r.closing) raw_stop_locked(r);
    raw_view_publish_locked();
    ReleaseSRWLockExclusive(&g_raw.lock);
}

// Checks each link's footage: one whose file is `deleted` (a path, or 0), missing or a different size ends; the caller
// holds g_raw.lock
static void raw_check_files_locked(const wchar_t *deleted)
{
    for (RawShare &r : g_raw.items) {
        if (r.state < RAW_OPENING || r.state > RAW_LIVE || r.ending || r.stopping || r.closing) continue;
        for (i32 i = 0; i < r.file_count && !r.ending; i++) {
            WIN32_FILE_ATTRIBUTE_DATA fa;
            const P2pFile &f = r.files[i];
            if (deleted && !_wcsicmp(f.path.s, deleted)) r.ending = RAW_END_DELETED;
            else if (!GetFileAttributesExW(f.path.s, GetFileExInfoStandard, &fa)) r.ending = RAW_END_GONE;
            else if ((((i64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow) != f.size) r.ending = RAW_END_CHANGED;
        }
        if (r.ending) log_line("raw: link %u's footage %s", r.id, raw_end_text(r.ending, true));
    }
}

// The Library is deleting `path`: its links end
static void raw_file_deleted(const wchar_t *path)
{
    if (!g_raw.thread) return;
    AcquireSRWLockExclusive(&g_raw.lock);
    raw_check_files_locked(path);
    ReleaseSRWLockExclusive(&g_raw.lock);
}

// The shares as the window shows them; returns how many
static i32 raw_views(RawView *out, i32 cap)
{
    if (!g_raw.thread) return 0;
    AcquireSRWLockShared(&g_raw.view_lock);
    i32 n = ImMin(cap, g_raw.view_count);
    memcpy(out, g_raw.views, n * sizeof *out);
    ReleaseSRWLockShared(&g_raw.view_lock);
    return n;
}

// Why the last raw file link of `path` ended, or none while it has a live one or never had one that ended
static RawEnd raw_ended_for(const wchar_t *path)
{
    if (!g_raw.thread || !path || !path[0]) return RAW_END_NONE;
    RawEnd why = RAW_END_NONE;
    AcquireSRWLockShared(&g_raw.view_lock);
    for (i32 i = 0; i < g_raw.view_count; i++) {
        const RawView &x = g_raw.views[i];
        if (_wcsicmp(x.path.s, path)) continue;
        if (x.state != RAW_ENDED) { // a link made since
            why = RAW_END_NONE;
            break;
        }
        if (!why) why = x.why; // the newest ended one comes first
    }
    ReleaseSRWLockShared(&g_raw.view_lock);
    return why;
}

// The file for a share once its path is known: its name, size and the one file it is
static bool raw_file_ready(RawShare &r)
{
    WIN32_FILE_ATTRIBUTE_DATA fa;
    P2pFile &f = r.files[0];
    if (!GetFileAttributesExW(f.path.s, GetFileExInfoStandard, &fa)) return false;
    f.size = ((i64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    const wchar_t *base = wcsrchr(f.path.s, L'\\');
    wide_to_utf8(base ? base + 1 : f.path.s, f.name, sizeof f.name);
    str_set(r.name, f.name);
    r.file_count = 1;
    r.size = f.size;
    return true;
}

// Every second (main.cpp's tick): with Share raw file off, every link stopped; saves finishing, network checks to
// start, the upload limit's inputs, the file
static void raw_tick()
{
    if (raw_to_start()) raw_start(); // links kept from before come back
    if (!g_raw.thread) return;
    InterlockedExchange(&g_raw.upload, g_app.config.raw_upload);
    InterlockedExchange(&g_raw.recording_game, g_app.recorder.recording && g_app.audio.game.s[0]);
    AcquireSRWLockExclusive(&g_raw.lock);
    if (g_raw.tries.first_ms && !g_raw.tries.over) raw_load_locked();
    if (!g_app.config.raw_share)
        for (RawShare &r : g_raw.items)
            if (r.state != RAW_FREE && r.state != RAW_FAILED && !r.ending && !r.stopping && !r.closing)
                raw_stop_locked(r);
    u64 now = GetTickCount64();
    if (!g_raw.checked_ms || now - g_raw.checked_ms >= 3600 * 1000) { // at the start, then hourly
        g_raw.checked_ms = now;
        raw_check_files_locked(0);
        i64 old = _time64(0) - RAW_ENDED_DAYS * 86400;
        while (g_raw.ended_count && g_raw.ended[g_raw.ended_count - 1].at < old) {
            g_raw.ended_count--;
            g_raw.dirty = true;
        }
    }
    for (RawShare &r : g_raw.items) {
        if (r.state == RAW_SAVING) {
            const SaveJobView *v = save_view(r.save_job);
            if (v && v->state < SAVE_DONE) continue;
            if (!v || v->state != SAVE_DONE) {
                str_set(r.error, "The session couldn't be saved");
                r.state = RAW_FAILED;
                continue;
            }
            utf8_to_wide(v->path, r.files[0].path.s, MAX_PATH);
            r.state = RAW_CHECKING;
        }
        if (r.state == RAW_CHECKING && !r.file_count) {
            if (!raw_file_ready(r)) {
                str_set(r.error, "The file isn't there any more");
                r.state = RAW_FAILED;
                continue;
            }
            HANDLE t = CreateThread(0, 0, raw_nat_thread, (void *)(uintptr_t)r.id, 0, 0);
            if (t) CloseHandle(t);
        }
    }
    if (g_raw.dirty) {
        g_raw.dirty = false;
        raw_save_locked();
    }
    raw_view_publish_locked();
    ReleaseSRWLockExclusive(&g_raw.lock);
}

// A failed share's slot, once the window has said why, or an ended link the player cleared
static void raw_share_forget(u32 id)
{
    AcquireSRWLockExclusive(&g_raw.lock);
    for (RawShare &r : g_raw.items) {
        if (r.id == id && r.state == RAW_FAILED) r = {};
        if (r.id == id && r.ending && !r.closing) { // cleared before the signaller heard it: it still will
            r.ending = RAW_END_NONE;
            r.stopping = true;
            g_raw.dirty = true;
        }
    }
    for (i32 i = 0; i < g_raw.ended_count; i++)
        if (g_raw.ended[i].id == id) {
            memmove(g_raw.ended + i, g_raw.ended + i + 1, (g_raw.ended_count - i - 1) * sizeof *g_raw.ended);
            g_raw.ended_count--;
            g_raw.dirty = true;
            break;
        }
    raw_view_publish_locked();
    ReleaseSRWLockExclusive(&g_raw.lock);
}

// Rekodr is closing: the lines close (the links stay, and work again when it's back)
static void raw_quit()
{
    if (!g_raw.thread) return;
    InterlockedExchange(&g_raw.stop, 1);
    if (WaitForSingleObject(g_raw.thread, 30000) != WAIT_OBJECT_0) { // its lines are its own until it ends
        log_line("raw: the links' thread didn't end; the links stay as last saved");
        return;
    }
    CloseHandle(g_raw.thread);
    g_raw.thread = 0;
    AcquireSRWLockExclusive(&g_raw.lock);
    raw_save_locked();
    for (RawShare &r : g_raw.items)
        if (r.line_on) {
            p2p_line_end(&r.line);
            r.line_on = false;
            for (i32 i = 0; i < P2P_RECEIVERS_MAX; i++)
                if (r.share.rx[i]) p2p_rx_free(r.share.rx[i]), r.share.rx[i] = 0;
            free(r.share.make);
            r.share.make = 0;
        }
    ReleaseSRWLockExclusive(&g_raw.lock);
}
