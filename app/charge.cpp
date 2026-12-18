// Charge reports: when the player's Cloudflare account is charged (the clip pages' Worker stops sharing at the
// first cent) or a cap stops sharing, one report goes to the service's /v1/crash as kind "charge", while "Send usage
// stats" is on. It carries the Worker's /_status (what was charged, its counters and caps, why it paused and the
// Gate's last decisions) and the app's r2: and share log lines from CHARGE_BEFORE_S before the event to the send,
// all through scrub_text. The account goes only as a salted hash. Each event is sent once, and at most
// CHARGE_A_DAY a day and CHARGE_A_MONTH a month; <local_dir>\charge.txt keeps the salt and what was sent.

static const i32 CHARGE_LOG_MAX = 24 * 1024 - 512; // the service keeps 24 KB of a report's log
static const i32 CHARGE_STATUS_MAX = 16 * 1024;    // of that, the Worker's part at most
static const i64 CHARGE_BEFORE_S = 15 * 60;        // the log lines from this long before the stop
static const i32 CHARGE_A_DAY = 2, CHARGE_A_MONTH = 8;

// The Worker's /_status as JSON again, with every string through scrub_text and each "removed" list (the links a
// decision deleted) and the "plays" list (each file's plays) as its count. Cut at cap; its length.
static i32 charge_json(Json *j, const ScrubKnown &k, char *out, i32 cap, i32 w = 0)
{
    auto put = [&](const char *s, i32 n) {
        for (i32 i = 0; i < n && w < cap - 1; i++) out[w++] = s[i];
        out[w] = 0;
    };
    static thread_local char str[2048], clean[2048], esc[4200];
    j_ws(j);
    if (j->p >= j->end) return w;
    if (*j->p == '"') {
        j_string(j, str, sizeof str);
        scrub_text(str, k, clean, sizeof clean);
        json_escape(clean, esc, sizeof esc);
        put("\"", 1);
        put(esc, (i32)strlen(esc));
        put("\"", 1);
        return w;
    }
    if (*j->p == '{' || *j->p == '[') {
        char open = *j->p, close = open == '{' ? '}' : ']';
        j->p++;
        put(&open, 1);
        bool first = true;
        while (j->p < j->end && !j_eat(j, close)) {
            if (!first) put(",", 1);
            first = false;
            bool removed = false;
            if (open == '{') {
                char key[128], ek[260];
                if (!j_string(j, key, sizeof key)) break;
                j_eat(j, ':');
                removed = !strcmp(key, "removed") || !strcmp(key, "plays");
                scrub_text(key, k, clean, sizeof clean);
                json_escape(clean, ek, sizeof ek);
                put("\"", 1);
                put(ek, (i32)strlen(ek));
                put("\":", 2);
            }
            j_ws(j);
            if (removed && j->p < j->end && *j->p == '[') { // how many, not which
                j->p++;
                i32 count = 0;
                while (j->p < j->end && !j_eat(j, ']')) {
                    j_skip(j);
                    count++;
                    j_eat(j, ',');
                }
                char num[16];
                put(num, snprintf(num, sizeof num, "%d", count));
            } else w = charge_json(j, k, out, cap, w);
            j_eat(j, ',');
        }
        put(&close, 1);
        return w;
    }
    const char *s = j->p; // a number, true, false or null
    while (j->p < j->end && strchr("-+.0123456789eEtruefalsn", *j->p)) j->p++;
    if (j->p == s) j->p++; // not JSON: skipped
    put(s, (i32)(j->p - s));
    return w;
}

// The app's r2: and share lines of the log `tail` stamped at `since` ("yyyy-mm-dd hh:mm:ss", local) or later, as
// "hh:mm:ss.mmm <scrubbed line>", the newest that fit in cap. Their length.
static i32 charge_lines(const char *tail, const char *since, const ScrubKnown &k, char *out, i32 cap)
{
    i32 w = 0;
    out[0] = 0;
    static thread_local char line[2200], clean[2400];
    for (const char *s = tail; *s;) {
        const char *e = strchr(s, '\n');
        i32 len = e ? (i32)(e - s) : (i32)strlen(s);
        const char *next = e ? e + 1 : s + len;
        const char *close = s[0] == '[' ? (const char *)memchr(s, ']', len) : 0;
        if (!close || len < 25 || strncmp(s + 1, since, 19) < 0) {
            s = next;
            continue;
        }
        const char *text = close + 1 + (close[1] == ' ');
        if (strncmp(text, "r2:", 3) && strncmp(text, "share", 5)) {
            s = next;
            continue;
        }
        i32 tl = (i32)(s + len - text);
        if (tl > (i32)sizeof line - 1) tl = sizeof line - 1;
        memcpy(line, text, tl);
        line[tl] = 0;
        scrub_text(line, k, clean, sizeof clean);
        i32 need = 13 + (i32)strlen(clean) + 1;
        while (w && w + need >= cap) { // full: the oldest line goes
            char *nl = strchr(out, '\n');
            i32 cut = nl ? (i32)(nl + 1 - out) : w;
            memmove(out, out + cut, w - cut + 1);
            w -= cut;
        }
        if (need < cap) w += snprintf(out + w, cap - w, "%.12s %s\n", s + 12, clean);
        s = next;
    }
    return w;
}

// The account's hash: the first 16 hex digits of SHA-256 over the salt and the ID. Reports from one account match;
// the ID can't be had back from it.
static void charge_account_hash(const char *salt, const char *account, char out[17])
{
    const void *parts[2] = {salt, account};
    const size_t lens[2] = {strlen(salt), strlen(account)};
    u8 h[32];
    char hex[65];
    if (!sha256_parts(parts, lens, 2, h)) memset(h, 0, sizeof h);
    hex_of(h, 32, hex);
    memcpy(out, hex, 16);
    out[16] = 0;
}

// The body for /v1/crash: the report's ID, Rekodr's version, the Windows build, kind "charge", the uptime, and as
// its log the reason, the account's hash, the Worker's /_status (scrubbed) and the app's lines. malloc'd.
static char *charge_body(const char *id, const char *reason, const char *status, i64 status_len, const char *tail,
                         const char *since, const ScrubKnown &k, const char *account_hash, const char *win, i64 uptime)
{
    static char log[CHARGE_LOG_MAX + 1], worker[CHARGE_STATUS_MAX + 1], clean[128];
    Json j = {status, status + status_len};
    i32 wn = status_len > 0 ? charge_json(&j, k, worker, sizeof worker) : 0;
    worker[wn] = 0;
    scrub_text(reason, k, clean, sizeof clean);
    i32 n = snprintf(log, sizeof log, "reason %s\naccount %s\nworker %s\napp\n", clean, account_hash,
                     wn ? worker : "(no answer)");
    if (n >= (i32)sizeof log) n = sizeof log - 1;
    charge_lines(tail, since, k, log + n, (i32)sizeof log - n);
    i64 cap = 2 * (i64)sizeof log * 3 + 512; // json_escape: at most 6 bytes for one
    char *out = (char *)malloc(cap);
    if (!out) return 0;
    char ewin[64];
    json_escape(win, ewin, sizeof ewin);
    i32 k0 = snprintf(out, cap,
                      "{\"id\":\"%s\",\"version\":\"%s\",\"windows\":\"%s\",\"kind\":\"charge\",\"uptime\":%lld,"
                      "\"log\":\"", id, REKODR_VERSION, ewin, uptime);
    json_escape(log, out + k0, (i32)(cap - k0 - 4));
    strcat_s(out, cap, "\"}");
    return out;
}

// Sending: the stop's /_status kept by the r2 thread (charge_keep) until the main thread sends it (charge_event),
// and what was sent for the stop shown in Options (charge_said).
static struct {
    SRWLOCK lock;
    char   *status; // malloc'd, 0 none waiting
    char    why[16];
    i64     at;      // the stop's time on the Worker (ms), which names the event
    volatile LONG busy;
    i64     said_at; // the stop the last report was for, and its ID ("" none went)
    char    said_id[REPORT_ID_MAX];
} g_charge = {SRWLOCK_INIT};

static Path charge_file() { return path_join(g_app.paths.local_dir, L"charge.txt"); }

// charge.txt: "salt = <hex>", then "sent = <stop's ms> <unix seconds>" for each report that went
struct ChargeFile {
    char salt[33];
    i64  stops[64], sent[64];
    i32  n;
};
static void charge_file_read(ChargeFile *f)
{
    *f = {};
    if (FILE *fp = _wfopen(charge_file().s, L"rb")) {
        char line[128];
        long long a, b;
        while (fgets(line, sizeof line, fp)) {
            if (sscanf(line, "salt = %32s", f->salt) == 1) continue;
            if (sscanf(line, "sent = %lld %lld", &a, &b) == 2 && f->n < COUNT(f->stops)) {
                f->stops[f->n] = a;
                f->sent[f->n++] = b;
            }
        }
        fclose(fp);
    }
    if (!f->salt[0]) {
        u8 r[16];
        BCryptGenRandom(0, r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        hex_of(r, 16, f->salt);
    }
}
static void charge_file_write(const ChargeFile &f)
{
    Path file = charge_file();
    if (FILE *fp = file_new(file)) {
        fprintf(fp, "salt = %s\n", f.salt);
        for (i32 i = 0; i < f.n; i++) fprintf(fp, "sent = %lld %lld\n", f.stops[i], f.sent[i]);
        file_new_done(fp, file);
    }
}

// Whether a report may go for the stop at `at` (ms) at `now` (unix seconds): not sent for it yet, and fewer than
// CHARGE_A_DAY in the last day and CHARGE_A_MONTH in the last 30 days.
static bool charge_may(const ChargeFile &f, i64 at, i64 now)
{
    i32 day = 0, month = 0;
    for (i32 i = 0; i < f.n; i++) {
        if (f.stops[i] == at) return false;
        day += now - f.sent[i] < 24 * 3600;
        month += now - f.sent[i] < 30 * 24 * 3600;
    }
    return day < CHARGE_A_DAY && month < CHARGE_A_MONTH;
}

// The r2 thread, when the Worker has just stopped sharing (r2_run_usage): its /_status answer, kept for charge_event
static void charge_keep(const char *resp, const char *why)
{
    i64 len = (i64)strlen(resp);
    char v[32];
    i64 at = json_path(resp, len, "stop.at", v, sizeof v) ? _atoi64(v) : 0;
    char *copy = (char *)malloc((size_t)len + 1);
    if (!copy) return;
    memcpy(copy, resp, (size_t)len + 1);
    AcquireSRWLockExclusive(&g_charge.lock);
    free(g_charge.status);
    g_charge.status = copy;
    str_set(g_charge.why, why);
    g_charge.at = at;
    ReleaseSRWLockExclusive(&g_charge.lock);
}

struct ChargeJob {
    char      id[REPORT_ID_MAX];
    char     *body;
    i64       at;
    ChargeFile file;
};

static DWORD WINAPI charge_thread(void *arg)
{
    ChargeJob *j = (ChargeJob *)arg;
    u32 status = tel_post("/v1/crash", j->body);
    log_line("charge report %s: the service answered %u", j->id, status);
    if (status == 200) {
        if (j->file.n == COUNT(j->file.stops)) { // the oldest goes
            memmove(j->file.stops, j->file.stops + 1, sizeof j->file.stops - sizeof j->file.stops[0]);
            memmove(j->file.sent, j->file.sent + 1, sizeof j->file.sent - sizeof j->file.sent[0]);
            j->file.n--;
        }
        j->file.stops[j->file.n] = j->at;
        j->file.sent[j->file.n++] = tel_unix_now();
        charge_file_write(j->file);
        report_recent_add(j->id, "Charge report", false);
        AcquireSRWLockExclusive(&g_charge.lock);
        g_charge.said_at = j->at;
        str_set(g_charge.said_id, j->id);
        ReleaseSRWLockExclusive(&g_charge.lock);
        ui_wake(1);
    }
    free(j->body);
    free(j);
    InterlockedExchange(&g_charge.busy, 0);
    return 0;
}

// The main thread, after the Worker stopped sharing (R2_EV_USAGE): sends the kept /_status as a charge report when
// "Send usage stats" may send and charge_may allows it. Dropped otherwise.
static void charge_event()
{
    AcquireSRWLockExclusive(&g_charge.lock);
    char *status = g_charge.status;
    g_charge.status = 0;
    i64 at = g_charge.at;
    char why[16];
    str_set(why, g_charge.why);
    ReleaseSRWLockExclusive(&g_charge.lock);
    const Config &c = g_app.config;
    if (!status || is_test_copy() || !c.setup_done || !c.send_stats || !c.game_lookup || !g_gamedb.service[0] ||
        InterlockedCompareExchange(&g_charge.busy, 1, 0)) {
        free(status);
        return;
    }
    ChargeJob *j = (ChargeJob *)calloc(1, sizeof *j);
    charge_file_read(&j->file);
    i64 now = tel_unix_now();
    if (!charge_may(j->file, at, now)) {
        log_line("charge report: not sent for this stop (sent already, or enough today or this month)");
        free(j);
        free(status);
        InterlockedExchange(&g_charge.busy, 0);
        return;
    }
    static ScrubKnown k;
    memset(&k, 0, sizeof k);
    logs_known(c, &k);
    char hash[17];
    str_set(k.account, c.r2_account);
    charge_account_hash(j->file.salt, c.r2_account, hash);
    char *tail = log_tail(64 * 1024);
    FILETIME ft, lft; // the log's stamps are local time
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u = {{ft.dwLowDateTime, ft.dwHighDateTime}};
    u.QuadPart -= (u64)CHARGE_BEFORE_S * 10000000;
    ft = {u.LowPart, u.HighPart};
    SYSTEMTIME lt = {};
    FileTimeToLocalFileTime(&ft, &lft);
    FileTimeToSystemTime(&lft, &lt);
    char since[24], win[32];
    snprintf(since, sizeof since, "%04d-%02d-%02d %02d:%02d:%02d", lt.wYear, lt.wMonth, lt.wDay, lt.wHour, lt.wMinute,
             lt.wSecond);
    windows_build(win, sizeof win);
    report_id_make(j->id, sizeof j->id);
    j->at = at;
    j->body = charge_body(j->id, why, status, (i64)strlen(status), tail ? tail : "", since, k, hash, win,
                          (i64)(GetTickCount64() / 1000));
    free(tail);
    free(status);
    HANDLE h = j->body ? thread_start(charge_thread, j) : 0;
    if (!h) {
        free(j->body);
        free(j);
        InterlockedExchange(&g_charge.busy, 0);
        return;
    }
    CloseHandle(h);
}

// For Options' stopped row: whether a report went for the current stop, as a sentence ("" when the switch is off)
static void charge_said(char *out, i32 cap)
{
    out[0] = 0;
    AcquireSRWLockShared(&g_charge.lock);
    bool sent = g_charge.said_id[0] && g_charge.said_at == g_charge.at;
    if (sent) snprintf(out, cap, "A report went to " APP_NAME " (ID %s)", g_charge.said_id);
    ReleaseSRWLockShared(&g_charge.lock);
    if (!sent && !g_app.config.send_stats) snprintf(out, cap, "No report was sent: usage stats are off");
}
