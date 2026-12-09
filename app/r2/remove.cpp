// Links, included by rekodr.cpp after r2.cpp, which says how they work.

// ---------------------------------------------------------------------------------------------------------------
// Remove Rekodr from Cloudflare

// Takes off the player's account what Rekodr put there, and nothing else, step by step (R2RemoveStep): the clips with
// no file on this PC saved first, when asked; the Worker "rekodr" when it is bound to Rekodr's bucket, with the custom
// domains on it; every file under rekodr/, Rekodr's upload lock and the unfinished uploads under rekodr/; the bucket
// when it holds R2_MARKER_KEY and nothing else, else only Rekodr's lifecycle rule; the budget alert when its name and
// description are Rekodr's; Rekodr's keys for the bucket; then the sign-in. The Worker goes first, so no one opens a
// page whose files are half gone; the keys and the sign-in go last, as the steps before need them. Each step takes
// "already gone" as done. config_dir\removing.txt holds "<step> <save> <marked>", the step to go on from, so a
// stopped removal goes on there (Retry, also after a restart); `marked`: the bucket had the marker, which goes before
// the bucket.
static Path r2_removing_file() { return path_join(g_app.paths.config_dir, L"removing.txt"); }

// The step a stopped removal goes on from, -1 when none is waiting.
static i32 r2_removing_step(bool *save, bool *marked)
{
    i64 n = 0;
    char *text = read_file(r2_removing_file().s, &n);
    i32 step = -1, s = 0, m = 0;
    if (!text || sscanf(text, "%d %d %d", &step, &s, &m) != 3 || step < 0 || step >= R2_RM_STEPS) step = -1;
    free(text);
    if (save) *save = step >= 0 && s;
    if (marked) *marked = step >= 0 && m;
    return step;
}

static void r2_removing_mark(i32 step, bool save, bool marked)
{
    char line[24];
    snprintf(line, sizeof line, "%d %d %d\n", step, save ? 1 : 0, marked ? 1 : 0);
    if (!write_whole_file(r2_removing_file().s, line)) log_line("r2: couldn't write removing.txt");
}

// Under the lock: a removal left stopped by an earlier run shows as stopped at its step.
static void r2_removal_load_locked()
{
    if (g_r2.removal_read) return;
    g_r2.removal_read = true;
    i32 step = r2_removing_step(0, 0);
    if (step < 0 || g_r2.removal.state != R2_RM_NONE) return;
    g_r2.removal.state = R2_RM_STOPPED;
    g_r2.removal.step = (u8)step;
    str_set(g_r2.removal.why, "It stopped before it finished");
}

// Whether a removal is running or waiting to go on: the bucket takes no links and its background work waits.
static bool r2_removing()
{
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_removal_load_locked();
    bool on = g_r2.removal.state == R2_RM_RUNNING || g_r2.removal.state == R2_RM_STOPPED;
    ReleaseSRWLockExclusive(&g_r2.lock);
    return on;
}

static void r2_rm_at(u8 step, i32 done, i32 total)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.removal.state = R2_RM_RUNNING;
    g_r2.removal.step = step;
    g_r2.removal.done = done;
    g_r2.removal.total = total;
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_post(R2_EV_STATUS, 0);
}

// A line for what stays on the account.
static void r2_rm_left(const char *fmt, ...)
{
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    log_line("r2: removing leaves %s", line);
    AcquireSRWLockExclusive(&g_r2.lock);
    i32 n = (i32)strlen(g_r2.removal.left);
    snprintf(g_r2.removal.left + n, sizeof g_r2.removal.left - n, "%s\n", line);
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// Stops the removal at its step with `why`. False, for the step to return.
static bool r2_rm_fail(const char *why)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.removal.state = R2_RM_STOPPED;
    str_set(g_r2.removal.why, why);
    ReleaseSRWLockExclusive(&g_r2.lock);
    log_line("r2: removing stopped: %s", why);
    r2_post(R2_EV_STATUS, 0);
    return false;
}

// The same for an answer that wasn't good: `what` was being done.
static bool r2_rm_stop(u32 status, const char *resp, const char *what)
{
    char msg[200] = "", why[256];
    if (resp && resp[0] == '{') r2_cf_error(resp, msg, sizeof msg);
    if (!status) snprintf(why, sizeof why, "Couldn't reach Cloudflare while %s", what);
    else snprintf(why, sizeof why, "Cloudflare answered %u while %s%s%s", status, what, msg[0] ? ": " : "", msg);
    return r2_rm_fail(why);
}

// A saved clip's file name: its title without what Windows doesn't take in names, and when it went up.
static void r2_rm_name(const char *title, i64 uploaded_us, wchar_t *out, i32 cap)
{
    char clean[160];
    i32 n = 0;
    for (const char *p = title; *p && n < (i32)sizeof clean - 1; p++)
        if ((u8)*p >= 32 && !strchr("<>:\"/\\|?*", *p)) clean[n++] = *p;
    while (n && ((u8)clean[n - 1] & 0xC0) == 0x80) n--; // a letter cut short
    while (n && ((u8)clean[n - 1] & 0xC0) == 0xC0) n--;
    while (n && (clean[n - 1] == ' ' || clean[n - 1] == '.')) n--;
    clean[n] = 0;
    SYSTEMTIME t = local_time(uploaded_us);
    char name[220];
    snprintf(name, sizeof name, "%s %04d-%02d-%02d %02d%02d%02d.mp4", n ? clean : "Clip", t.wYear, t.wMonth, t.wDay,
             t.wHour, t.wMinute, t.wSecond);
    utf8_to_wide(name, out, cap);
}

// Whether a file (UTF-8) is on this PC.
static bool r2_rm_here(const char *path)
{
    wchar_t w[1040];
    utf8_to_wide(path, w, COUNT(w));
    return path[0] && GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES;
}

// What the confirm says: the links in the bucket, their bytes, and whether any has no file on this PC.
static void r2_remove_preview(i32 *links, i64 *bytes, bool *unsaved)
{
    static char paths[R2_MAX_SHARES][1040];
    i32 n = 0;
    *links = 0;
    *bytes = 0;
    *unsaved = false;
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    for (i32 i = 0; i < g_r2.count; i++) {
        const R2Share &s = g_r2.shares[i];
        if (!r2_in_bucket(s)) continue;
        (*links)++;
        *bytes += s.bytes;
        str_set(paths[n++], s.path);
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    for (i32 i = 0; i < n && !*unsaved; i++) *unsaved = !r2_rm_here(paths[i]);
}

// Saves the bucket's clips that have no file on this PC into `dir`. One saved already is skipped, so a retry goes on
// where it stopped.
static bool r2_rm_save(const R2Conf &c, const Path &dir)
{
    struct Want {
        char key[R2_KEY_MAX], path[1040], title[256];
        i64  up;
    };
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    Want *w = (Want *)malloc(sizeof(Want) * (g_r2.count + 1));
    i32 n = 0;
    for (i32 i = 0; i < g_r2.count; i++) {
        const R2Share &s = g_r2.shares[i];
        if (!r2_in_bucket(s)) continue;
        str_set(w[n].key, r2_object_key(s));
        str_set(w[n].path, s.path);
        str_set(w[n].title, s.title);
        w[n++].up = s.uploaded_us;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    i32 m = 0;
    for (i32 i = 0; i < n; i++)
        if (!r2_rm_here(w[i].path)) w[m++] = w[i];
    bool ok = true;
    if (m && !CreateDirectoryW(dir.s, 0) && GetLastError() != ERROR_ALREADY_EXISTS) {
        char why[400];
        snprintf(why, sizeof why, "Couldn't make the folder %ls", dir.s);
        ok = r2_rm_fail(why);
    }
    for (i32 i = 0; i < m && ok && !g_r2.stop; i++) {
        r2_rm_at(R2_RM_SAVE, i, m);
        wchar_t name[220];
        r2_rm_name(w[i].title, w[i].up, name, COUNT(name));
        Path to = path_join(dir, name), part = to;
        wcscat_s(part.s, COUNT(part.s), L".part");
        if (GetFileAttributesW(to.s) != INVALID_FILE_ATTRIBUTES) continue;
        HANDLE f = CreateFileW(part.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
        if (f == INVALID_HANDLE_VALUE) {
            char why[400];
            snprintf(why, sizeof why, "Couldn't write in %ls", dir.s);
            ok = r2_rm_fail(why);
            break;
        }
        u32 s = r2_send(c, "GET", w[i].key, "", R2Body{}, 0, 0, 0, 0, 0, 0, 0, 0, f);
        CloseHandle(f);
        if (r2_ok(s) && MoveFileExW(part.s, to.s, MOVEFILE_REPLACE_EXISTING)) continue;
        DeleteFileW(part.s);
        if (s != 404) ok = r2_rm_stop(s, 0, "saving the clips"); // 404: gone from the bucket, nothing to save
    }
    free(w);
    return ok && !g_r2.stop;
}

// Whether a Worker's settings (Cloudflare's answer) bind `bucket` as BUCKET, as Rekodr's Worker does (r2_worker_meta).
static bool r2_worker_ours(const char *resp, const char *bucket)
{
    i64 len = (i64)strlen(resp);
    for (i32 i = 0; i < 64; i++) {
        char p[64], type[32], name[64], b[64];
        snprintf(p, sizeof p, "result.bindings[%d].type", i);
        if (!json_path(resp, len, p, type, sizeof type)) break;
        snprintf(p, sizeof p, "result.bindings[%d].name", i);
        if (!json_path(resp, len, p, name, sizeof name)) name[0] = 0;
        snprintf(p, sizeof p, "result.bindings[%d].bucket_name", i);
        if (!json_path(resp, len, p, b, sizeof b)) b[0] = 0;
        if (!strcmp(type, "r2_bucket") && !strcmp(name, "BUCKET") && !strcmp(b, bucket)) return true;
    }
    return false;
}

// The Worker and the custom domains on it. A Worker of that name that isn't bound to the bucket is the player's.
static bool r2_rm_worker(const R2Conf &c, const char *token)
{
    static char resp[1 << 17];
    char path[256], ans[2048];
    snprintf(path, sizeof path, "/accounts/%s/workers/scripts/%s/settings", c.account, R2_WORKER_NAME);
    u32 s = r2_cf("GET", path, token, 0, resp, sizeof resp);
    if (s == 404) return true;
    if (!r2_ok(s)) return r2_rm_stop(s, resp, "reading the Worker");
    if (!r2_worker_ours(resp, c.bucket)) {
        r2_rm_left("The Worker %s: it isn't bound to the bucket %s", R2_WORKER_NAME, c.bucket);
        return true;
    }
    snprintf(path, sizeof path, "/accounts/%s/workers/domains?service=%s", c.account, R2_WORKER_NAME);
    s = r2_cf("GET", path, token, 0, resp, sizeof resp);
    if (!r2_ok(s)) return r2_rm_stop(s, resp, "reading the Worker's domains");
    i64 len = (i64)strlen(resp);
    for (i32 i = 0; i < 100; i++) {
        char p[48], id[72], host[256], service[64];
        snprintf(p, sizeof p, "result[%d].id", i);
        if (!json_path(resp, len, p, id, sizeof id)) break;
        snprintf(p, sizeof p, "result[%d].hostname", i);
        if (!json_path(resp, len, p, host, sizeof host)) host[0] = 0;
        snprintf(p, sizeof p, "result[%d].service", i);
        if (!json_path(resp, len, p, service, sizeof service) || strcmp(service, R2_WORKER_NAME)) continue;
        snprintf(path, sizeof path, "/accounts/%s/workers/domains/%s", c.account, id);
        u32 d = r2_cf("DELETE", path, token, 0, ans, sizeof ans);
        if (r2_ok(d) || d == 404) log_line("r2: removed the domain %s from the Worker", host);
        else r2_rm_left("The domain %s on the Worker: Cloudflare answered %u", host, d);
    }
    snprintf(path, sizeof path, "/accounts/%s/workers/scripts/%s?force=true", c.account, R2_WORKER_NAME);
    s = r2_cf("DELETE", path, token, 0, ans, sizeof ans);
    return r2_ok(s) || s == 404 || r2_rm_stop(s, ans, "deleting the Worker");
}

// Up to `max` names in the bucket that start with `prefix`; -1 when it couldn't be listed (`status`).
static i32 r2_rm_list(const R2Conf &c, const char *prefix, char (*keys)[1024], i32 max, u32 *status)
{
    static char resp[1 << 20];
    char query[200], enc[128];
    r2_uri_encode(prefix, enc, sizeof enc);
    snprintf(query, sizeof query, "list-type=2&max-keys=%d&prefix=%s", max, enc);
    *status = r2_send(c, "GET", "", query, R2Body{}, 0, resp, sizeof resp);
    if (!r2_ok(*status)) return -1;
    i32 n = 0;
    for (const char *p = strstr(resp, "<Key>"); p && n < max; p = strstr(p + 5, "<Key>")) {
        const char *e = strstr(p + 5, "</Key>");
        if (!e) break;
        char *k = keys[n++];
        i32 m = 0;
        for (const char *q = p + 5; q < e && m < 1023;) { // XML's escapes undone
            static const struct { const char *esc; char ch; } X[] = {
                {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}};
            bool hit = false;
            for (const auto &x : X)
                if (!strncmp(q, x.esc, strlen(x.esc))) {
                    k[m++] = x.ch;
                    q += strlen(x.esc);
                    hit = true;
                    break;
                }
            if (!hit) k[m++] = *q++;
        }
        k[m] = 0;
    }
    return n;
}

// Every file under rekodr/ but the marker, Rekodr's upload lock, and the unfinished uploads under rekodr/. Lists
// again from the start after each page's deletes, until nothing is left.
static bool r2_rm_files(const R2Conf &c)
{
    static char keys[1000][1024];
    char ans[1024];
    i32 gone = 0;
    for (i32 round = 0; !g_r2.stop; round++) {
        u32 s = 0;
        i32 n = r2_rm_list(c, "rekodr/", keys, 1000, &s);
        if (n < 0) return s == 404 || r2_rm_stop(s, 0, "listing the bucket");
        i32 todo = 0;
        for (i32 i = 0; i < n; i++) todo += strcmp(keys[i], R2_MARKER_KEY) != 0;
        if (!todo) break;
        if (round == 100) return r2_rm_fail("Files in the bucket keep coming back");
        for (i32 i = 0; i < n && !g_r2.stop; i++) {
            if (!strcmp(keys[i], R2_MARKER_KEY)) continue;
            r2_rm_at(R2_RM_FILES, gone, gone + todo);
            u32 d = r2_send(c, "DELETE", keys[i], "", R2Body{}, 0, ans, sizeof ans);
            if (!r2_ok(d) && d != 404) return r2_rm_stop(d, 0, "deleting the clips");
            gone++;
            todo--;
        }
    }
    if (g_r2.stop) return false;
    u32 d = r2_send(c, "DELETE", R2_LOCK_KEY, "", R2Body{}, 0, ans, sizeof ans);
    if (!r2_ok(d) && d != 404) return r2_rm_stop(d, 0, "deleting the upload lock");
    if (r2_abort_stale(c, now_us(), 0, "rekodr/") < 0) return r2_rm_fail("Couldn't list the unfinished uploads");
    return true;
}

// The end of the JSON object or array that starts at `p`.
static const char *r2_json_end(const char *p)
{
    i32 depth = 0;
    bool str = false;
    for (; *p; p++) {
        if (str) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') str = false;
        } else if (*p == '"') str = true;
        else if (*p == '{' || *p == '[') depth++;
        else if ((*p == '}' || *p == ']') && --depth == 0) return p + 1;
    }
    return p;
}

// The bucket's lifecycle rules (Cloudflare's answer) as a PUT's body without Rekodr's rule (R2_RULE_ID). False when
// Rekodr's rule isn't among them or the rest don't fit.
static bool r2_rules_without_ours(const char *resp, char *out, i32 cap)
{
    const char *a = strstr(resp, "\"rules\"");
    a = a ? strchr(a, '[') : 0;
    if (!a) return false;
    i32 n = snprintf(out, cap, "{\"rules\":[");
    bool found = false, first = true;
    for (const char *p = a + 1;;) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',') p++;
        if (*p != '{') break;
        const char *e = r2_json_end(p);
        char id[128] = "";
        json_path(p, e - p, "id", id, sizeof id);
        if (!strcmp(id, R2_RULE_ID)) found = true;
        else if (n < cap) {
            n += snprintf(out + n, cap - n, "%s%.*s", first ? "" : ",", (int)(e - p), p);
            first = false;
        }
        p = e;
    }
    if (n < cap) n += snprintf(out + n, cap - n, "]}");
    return found && n < cap;
}

// The bucket, when Rekodr made it (the marker, now or before a retry: `marked`, or r2_made_here) and nothing else is
// in it; else the marker and Rekodr's lifecycle rule only.
static bool r2_rm_bucket(const R2Conf &c, const char *bearer, bool save, bool *marked)
{
    static char keys[2][1024], resp[1 << 17], body[1 << 17];
    char path[256], ans[1024];
    u32 s = 0;
    i32 n = r2_rm_list(c, "", keys, 2, &s);
    if (n < 0) return s == 404 || r2_rm_stop(s, 0, "listing the bucket");
    if ((n == 1 && !strcmp(keys[0], R2_MARKER_KEY)) || (!*marked && r2_made_here(c.account, c.bucket))) {
        *marked = true;
        r2_removing_mark(R2_RM_BUCKET, save, true);
    }
    bool ours = *marked && (!n || (n == 1 && !strcmp(keys[0], R2_MARKER_KEY)));
    s = r2_send(c, "DELETE", R2_MARKER_KEY, "", R2Body{}, 0, ans, sizeof ans);
    if (!r2_ok(s) && s != 404) return r2_rm_stop(s, 0, "deleting the bucket's marker");
    snprintf(path, sizeof path, "/accounts/%s/r2/buckets/%s", c.account, c.bucket);
    if (ours) {
        s = r2_cf("DELETE", path, bearer, 0, resp, sizeof resp);
        return r2_ok(s) || s == 404 || r2_rm_stop(s, resp, "deleting the bucket");
    }
    r2_rm_left("The bucket %s: %s", c.bucket, n ? "it holds files that aren't Rekodr's" : "Rekodr didn't make it");
    snprintf(path, sizeof path, "/accounts/%s/r2/buckets/%s/lifecycle", c.account, c.bucket);
    s = r2_cf("GET", path, bearer, 0, resp, sizeof resp);
    if (s == 404) return true;
    if (!r2_ok(s)) return r2_rm_stop(s, resp, "reading the bucket's rules");
    if (r2_rules_without_ours(resp, body, sizeof body)) {
        s = r2_cf("PUT", path, bearer, body, resp, sizeof resp);
        if (!r2_ok(s)) return r2_rm_stop(s, resp, "taking Rekodr's rule off the bucket");
    }
    return true;
}

// The budget alert, found by its name and description both.
static bool r2_rm_alert(const R2Conf &c, const char *token)
{
    static char resp[1 << 17];
    char path[200], ans[2048];
    snprintf(path, sizeof path, "/accounts/%s/alerting/v3/policies", c.account);
    u32 s = r2_cf("GET", path, token, 0, resp, sizeof resp);
    if (!r2_ok(s)) return r2_rm_stop(s, resp, "reading the account's alerts");
    i64 len = (i64)strlen(resp);
    for (i32 i = 0; i < 1000; i++) {
        char p[48], id[72], name[128], desc[256];
        snprintf(p, sizeof p, "result[%d].id", i);
        if (!json_path(resp, len, p, id, sizeof id)) break;
        snprintf(p, sizeof p, "result[%d].name", i);
        if (!json_path(resp, len, p, name, sizeof name)) name[0] = 0;
        snprintf(p, sizeof p, "result[%d].description", i);
        if (!json_path(resp, len, p, desc, sizeof desc)) desc[0] = 0;
        if (strcmp(name, R2_ALERT_NAME) || strcmp(desc, R2_ALERT_DESC)) continue;
        snprintf(path, sizeof path, "/accounts/%s/alerting/v3/policies/%s", c.account, id);
        s = r2_cf("DELETE", path, token, 0, ans, sizeof ans);
        if (!r2_ok(s) && s != 404) return r2_rm_stop(s, ans, "deleting the budget alert");
    }
    return true;
}

// Rekodr's keys: the one in use (c.access), and any other with the name Rekodr gives the bucket's key
// (r2_token_body), left by an earlier sign-in.
static bool r2_rm_keys(const R2Conf &c, const char *bearer)
{
    static char resp[1 << 18];
    char path[128], ans[2048], ours[128];
    if (c.access[0]) {
        snprintf(path, sizeof path, "/user/tokens/%s", c.access);
        u32 s = r2_cf("DELETE", path, bearer, 0, ans, sizeof ans);
        if (!r2_ok(s) && s != 404) return r2_rm_stop(s, ans, "deleting Rekodr's key");
    }
    snprintf(ours, sizeof ours, APP_NAME " (%s)", c.bucket);
    u32 s = r2_cf("GET", "/user/tokens?per_page=100", bearer, 0, resp, sizeof resp);
    if (!r2_ok(s)) {
        log_line("r2: couldn't list the account's keys (%u)", s);
        return true;
    }
    i64 len = (i64)strlen(resp);
    for (i32 i = 0; i < 100; i++) {
        char p[48], id[72], name[128];
        snprintf(p, sizeof p, "result[%d].id", i);
        if (!json_path(resp, len, p, id, sizeof id)) break;
        snprintf(p, sizeof p, "result[%d].name", i);
        if (!json_path(resp, len, p, name, sizeof name) || strcmp(name, ours) || !strcmp(id, c.access)) continue;
        snprintf(path, sizeof path, "/user/tokens/%s", id);
        s = r2_cf("DELETE", path, bearer, 0, ans, sizeof ans);
        if (!r2_ok(s) && s != 404) return r2_rm_stop(s, ans, "deleting an older key of Rekodr's");
    }
    return true;
}

static const char R2_RM_SIGN_IN[] = "Sign in to Cloudflare again, then Remove again: it needs Rekodr's key";

// Runs the removal from the step removing.txt holds. Any thread; the uninstall runs it on its own.
static bool r2_run_remove(const R2Task &t)
{
    bool save = false, marked = false;
    i32 from = r2_removing_step(&save, &marked);
    if (from < 0) return r2_rm_fail("There's nothing to remove");
    R2Conf c = t.conf;
    char token[256];
    static char bearer[2048];
    str_set(token, t.token);
    r2_token_secret(token, c.secret);
    bool ok = true;
    r2_rm_at((u8)from, 0, 0);
    log_line("r2: removing from Cloudflare from step %d (account %s, bucket %s)", from, c.account, c.bucket);
    if (from < R2_RM_KEYS) {
        char resp[2048], id[72];
        u32 s = token[0] ? r2_cf("GET", "/user/tokens/verify", token, 0, resp, sizeof resp) : 401;
        if (s == 401 || s == 403 || (r2_ok(s) && (!r2_parse_verify(resp, id, sizeof id) || strcmp(id, c.access))))
            ok = r2_rm_fail(R2_RM_SIGN_IN);
        else if (!r2_ok(s)) ok = r2_rm_stop(s, resp, "checking Rekodr's key");
    }
    if (ok && !r2_oauth_access(bearer, sizeof bearer)) ok = r2_rm_fail(R2_RM_SIGN_IN);
    for (i32 step = from; ok && step < R2_RM_STEPS && !g_r2.stop; step++) {
        r2_removing_mark(step, save, marked);
        r2_rm_at((u8)step, 0, 0);
        switch (step) {
        case R2_RM_SAVE: ok = !save || r2_rm_save(c, t.file); break;
        case R2_RM_WORKER: ok = r2_rm_worker(c, token); break;
        case R2_RM_FILES: ok = r2_rm_files(c); break;
        case R2_RM_BUCKET: ok = r2_rm_bucket(c, bearer, save, &marked); break;
        case R2_RM_ALERT: ok = r2_rm_alert(c, token); break;
        case R2_RM_KEYS: ok = r2_rm_keys(c, bearer); break;
        }
    }
    ok = ok && !g_r2.stop;
    if (ok) {
        char refresh[1024];
        if (r2_token_get(refresh, sizeof refresh, true)) r2_revoke(refresh, "");
        SecureZeroMemory(refresh, sizeof refresh);
        DeleteFileW(r2_removing_file().s);
        DeleteFileW(r2_made_file().s);
        AcquireSRWLockExclusive(&g_r2.lock);
        g_r2.removal.state = R2_RM_DONE;
        ReleaseSRWLockExclusive(&g_r2.lock);
        log_line("r2: removed from Cloudflare");
        r2_post(R2_EV_REMOVED, 0);
    }
    SecureZeroMemory(token, sizeof token);
    SecureZeroMemory(bearer, sizeof bearer);
    SecureZeroMemory(&c, sizeof c);
    return ok;
}
