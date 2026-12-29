// Links, included by rekodr.cpp after r2.cpp, which says how they work.

// ---------------------------------------------------------------------------------------------------------------
// The sign-in's refresh token and this PC's upload key, in Windows' Credential Manager. A test copy (REKODR_HOME)
// keeps its own. The API token Rekodr makes at setup reads the account's analytics and billing and can't write to R2;
// it goes to the Worker and is never kept here, only its id, settings' r2_access_key. The upload key is the one the
// clip pages' Worker gave this PC when it joined (r2_join); the Worker keeps only its SHA-256.

static void r2_cred_target(wchar_t *out, i32 cap, const wchar_t *what)
{
    u32 h = test_home_hash();
    if (h) swprintf(out, cap, L"rekodr-%08x/%ls", h, what);
    else swprintf(out, cap, L"rekodr/%ls", what);
}

static bool r2_cred_get(const wchar_t *what, char *out, i32 cap)
{
    out[0] = 0;
    wchar_t target[64];
    r2_cred_target(target, COUNT(target), what);
    CREDENTIALW *cred = 0;
    if (!CredReadW(target, CRED_TYPE_GENERIC, 0, &cred)) return false;
    i32 n = (i32)cred->CredentialBlobSize;
    if (n >= cap) n = cap - 1;
    memcpy(out, cred->CredentialBlob, n);
    out[n] = 0;
    CredFree(cred);
    return out[0] != 0;
}

// Stores `s` as `what`; "" removes it. False when it couldn't be stored.
static bool r2_cred_put(const wchar_t *what, const char *s)
{
    wchar_t target[64];
    r2_cred_target(target, COUNT(target), what);
    if (!s || !s[0]) {
        CredDeleteW(target, CRED_TYPE_GENERIC, 0);
        return true;
    }
    CREDENTIALW cred = {};
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = target;
    cred.CredentialBlobSize = (DWORD)strlen(s);
    cred.CredentialBlob = (LPBYTE)s;
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
    cred.UserName = (wchar_t *)L"rekodr";
    return CredWriteW(&cred, 0) != 0;
}

// Setup: an API token kept under `r2` has no use on this PC and goes.
static void r2_cred_tidy() { r2_cred_put(L"r2", ""); }

// The sign-in's refresh token
static bool r2_token_get(char *out, i32 cap) { return r2_cred_get(L"r2-signin", out, cap); }

// Stores the sign-in's refresh token; "" removes it.
static void r2_token_store(const char *s)
{
    if (g_r2_stub) {
        g_r2.signed_in = s && s[0] ? 1 : -1;
        return;
    }
    if (!r2_cred_put(L"r2-signin", s)) log_line("r2: couldn't store the sign-in (%d)", (int)GetLastError());
    else g_r2.signed_in = s && s[0] ? 1 : -1;
}

// This PC's upload key; "" removes it.
static bool r2_key_get(char *out, i32 cap) { return r2_cred_get(L"r2-key", out, cap); }
static void r2_key_store(const char *s)
{
    if (g_r2_stub) {
        g_r2.has_key = s && s[0] ? 1 : -1;
        return;
    }
    if (!r2_cred_put(L"r2-key", s)) log_line("r2: couldn't store the upload key (%d)", (int)GetLastError());
    else g_r2.has_key = s && s[0] ? 1 : -1;
}

static bool r2_has_key()
{
    if (!g_r2.has_key) {
        char s[96];
        g_r2.has_key = r2_key_get(s, sizeof s) ? 1 : -1;
        SecureZeroMemory(s, sizeof s);
    }
    return g_r2.has_key > 0;
}

// Signed in with Cloudflare (a refresh token is kept).
static bool r2_signed_in()
{
    if (!g_r2.signed_in) {
        char s[1024];
        g_r2.signed_in = r2_token_get(s, sizeof s) ? 1 : -1;
        SecureZeroMemory(s, sizeof s);
    }
    return g_r2.signed_in > 0;
}

static bool r2_ready()
{
    const Config &c = g_app.config;
    return c.r2_account[0] && c.r2_bucket[0] && c.r2_public_url[0] && r2_has_key();
}

// The bucket has been set up: Share's rule sends links there.
static bool r2_set_up()
{
    const Config &c = g_app.config;
    return c.r2_account[0] && (c.r2_access_key[0] || c.r2_public_url[0]);
}

// Set up here with a full sign-in, but with no upload key: setup runs again with a full sign-in, which gives the PC
// its key (r2_keyless_sign_in). Options' button reads Sign in again (R2_SETUP_LOST) and links say R2_KEYLESS.
static bool r2_keyless() { return r2_set_up() && r2_signed_in() && !r2_has_key(); }

// ---------------------------------------------------------------------------------------------------------------
// Rekodr's space.

// Rekodr's space (r2_space), with the lock held
static i64 r2_cap_locked() { return r2_space(r2_others_locked()); }

static bool r2_may_clear_locked() { return r2_may_clear(r2_others_locked()); }

static i64 r2_cap_now()
{
    AcquireSRWLockExclusive(&g_r2.lock);
    i64 n = r2_cap_locked();
    ReleaseSRWLockExclusive(&g_r2.lock);
    return n;
}

// What the account's other buckets hold, for Options; -1 when not known.
static i64 r2_others_now()
{
    AcquireSRWLockShared(&g_r2.lock);
    i64 n = r2_others_locked();
    ReleaseSRWLockShared(&g_r2.lock);
    return n;
}

// The settings for the bucket's calls, with this PC's upload key; false when one is missing (`key` false: all but the
// key).
static bool r2_conf(R2Conf *out, bool key = true)
{
    const Config &c = g_app.config;
    *out = {};
    str_set(out->account, c.r2_account);
    str_set(out->access, c.r2_access_key);
    str_set(out->bucket, c.r2_bucket);
    str_set(out->public_url, c.r2_public_url);
    r2_key_get(out->secret, sizeof out->secret);
    return out->account[0] && (out->secret[0] || !key) && out->bucket[0] && out->public_url[0];
}

// Percent-encodes everything but A-Z a-z 0-9 - _ . ~ (S3's rule for query values).
static void r2_uri_encode(const char *s, char *out, i32 cap)
{
    i32 n = 0;
    for (; *s && n < cap - 4; s++) {
        u8 c = (u8)*s;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out[n++] = (char)c;
        else n += snprintf(out + n, cap - n, "%%%02X", c);
    }
    out[n] = 0;
}

// The text of the first <tag>...</tag> in an XML answer.
static bool r2_xml(const char *xml, const char *tag, char *out, i32 cap)
{
    out[0] = 0;
    char open[64], close[64];
    snprintf(open, sizeof open, "<%s>", tag);
    snprintf(close, sizeof close, "</%s>", tag);
    const char *a = xml ? strstr(xml, open) : 0;
    const char *b = a ? strstr(a, close) : 0;
    if (!b) return false;
    a += strlen(open);
    snprintf(out, cap, "%.*s", (int)(b - a), a);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Requests to the bucket (worker thread)

struct R2Body {
    const char *mem; // or
    HANDLE      file;
    i64         offset, len;
};

struct R2Progress {
    u32 job;
    i64 done, total;
};

static bool r2_cancelled(u32 job);
static void r2_set_progress(u32 job, f32 p);

// A request's answer and upload progress: the body into `text` (cut at its size) and, for a 2xx, all of it to `sink`.
struct R2Http {
    HttpText    text;
    R2Progress *prog;
    HANDLE      sink;
};

static bool r2_http_sent(HttpRequest &q, i64 n)
{
    R2Progress *prog = ((R2Http *)q.ctx)->prog;
    if (!prog) return true;
    prog->done += n;
    r2_set_progress(prog->job, (f32)((f64)prog->done / (f64)prog->total));
    return !r2_cancelled(prog->job); // dropped mid-way: the host keeps none of it
}

static bool r2_http_take(HttpRequest &q, const void *data, DWORD n)
{
    R2Http &h = *(R2Http *)q.ctx;
    HttpRequest t = q;
    t.ctx = &h.text;
    if (h.text.cap) http_take_text(t, data, n);
    DWORD wrote = 0;
    return !h.sink || !(q.status >= 200 && q.status < 300) || (WriteFile(h.sink, data, n, &wrote, 0) && wrote == n);
}

// Tests stand in for the network here: while set, every request to the bucket and to the hosts goes to it instead.
// `where` is the key (the bucket) or the address (a host).
static u32 (*r2_net_fake)(const char *method, const char *where, const char *query, const char *cond, R2Progress *prog, char *resp,
                          i32 cap, char *etag, i32 etag_cap);

// Whether job `job` was cancelled (r2_cancel). Any thread.
static bool r2_cancelled(u32 job)
{
    bool c = false;
    AcquireSRWLockShared(&g_r2.lock);
    for (i32 i = 0; i < COUNT(g_r2.jobs); i++)
        if (job && g_r2.jobs[i].id == job) c = g_r2.cancel[i] != 0;
    ReleaseSRWLockShared(&g_r2.lock);
    return c;
}

static void r2_set_progress(u32 job, f32 p)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    for (i32 i = 0; i < COUNT(g_r2.jobs); i++)
        if (job && g_r2.jobs[i].id == job) g_r2.jobs[i].progress = p;
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// A request's headers for the clip pages' Worker (clips/worker.js, /_s3/): the upload key as a bearer, the file's
// type, and `more` (a condition, or an upload's whole size as x-rekodr-size).
static void r2_worker_headers(const char *key, const char *content_type, const char *more, char *hdrs, i32 cap)
{
    snprintf(hdrs, cap, "Authorization: Bearer %s\r\nRekodr-Api: %d%s%s%s%s", key, R2_API,
             content_type ? "\r\nContent-Type: " : "", content_type ? content_type : "", more ? "\r\n" : "",
             more ? more : "");
}

// The host of the Worker's address (https://<host>), false when it isn't one.
static bool r2_worker_host(const char *public_url, wchar_t *host, i32 cap)
{
    host[0] = 0;
    if (!starts_with(public_url, "https://")) return false;
    wchar_t url[256];
    utf8_to_wide(public_url, url, COUNT(url));
    URL_COMPONENTSW parts = {};
    parts.dwStructSize = sizeof parts;
    parts.lpszHostName = host;
    parts.dwHostNameLength = (DWORD)cap;
    return WinHttpCrackUrl(url, 0, 0, &parts) && host[0];
}

static void r2_s3_check(const R2Conf &c, u32 status, const char *resp);
static void r2_worker_removed(const char *resp);
static bool r2_ok(u32 status) { return status >= 200 && status < 300; }

// One request to the bucket, through the clip pages' Worker: <worker>/_s3/<key>?<query>, in S3's shapes. The Worker
// writes every file as Standard and keeps the bucket under its free tier (clips/worker.js). Returns the status (0 =
// no answer); the answer's body (cut at resp_cap) goes to resp and its ETag to etag.
static u32 r2_send(const R2Conf &c, const char *method, const char *key, const char *query, const R2Body &body,
                   const char *content_type, char *resp, i32 resp_cap, char *etag = 0, i32 etag_cap = 0,
                   R2Progress *prog = 0, const char *cond = 0, HANDLE sink = 0)
{
    if (resp_cap) resp[0] = 0;
    if (etag_cap) etag[0] = 0;
    if (r2_net_fake) {
        static thread_local char got[4096];
        u32 s = r2_net_fake(method, key, query, cond, prog, sink ? got : resp, sink ? sizeof got : resp_cap, etag,
                            etag_cap);
        if (resp_cap) r2_s3_check(c, s, resp);
        if (resp_cap && r2_ok(s)) r2_worker_removed(resp);
        if (sink && r2_ok(s)) {
            DWORD wrote = 0, n = (DWORD)strlen(got);
            if (!WriteFile(sink, got, n, &wrote, 0) || wrote != n) s = 0;
        }
        return s;
    }
    wchar_t whost[256], wmethod[16], wpath[1200], whdrs[1024];
    if (!r2_worker_host(c.public_url, whost, COUNT(whost))) {
        log_line("r2: the clip pages' address isn't https://");
        return 0;
    }
    char path[1200], hdrs[1024];
    snprintf(path, sizeof path, "/_s3/%s%s%s", key, query[0] ? "?" : "", query);
    r2_worker_headers(c.secret, content_type, cond, hdrs, sizeof hdrs);
    utf8_to_wide(method, wmethod, COUNT(wmethod));
    utf8_to_wide(path, wpath, COUNT(wpath));
    utf8_to_wide(hdrs, whdrs, COUNT(whdrs));
    SecureZeroMemory(hdrs, sizeof hdrs);

    R2Http got = {{resp, resp_cap}, prog, sink};
    HttpRequest q = {};
    q.host = whost;
    q.method = wmethod;
    q.path = wpath;
    q.headers = whdrs;
    q.body[0] = {body.mem, body.file, body.offset, body.len};
    q.timeouts[0] = q.timeouts[1] = 15000, q.timeouts[2] = 60000, q.timeouts[3] = 120000;
    q.sent = r2_http_sent;
    q.take = resp_cap || sink ? r2_http_take : 0;
    q.ctx = &got;
    q.stop = &g_r2.stop;
    q.etag = etag;
    q.etag_cap = etag_cap;
    u32 status = http_request(q);
    SecureZeroMemory(whdrs, sizeof whdrs);
    if (!status) log_line("r2: %s %s: no answer (error %d)", method, path, (int)q.error);
    if (resp_cap) r2_s3_check(c, status, resp);
    if (resp_cap && r2_ok(status)) r2_worker_removed(resp);
    return status;
}

// Why the bucket said no, for the player: the Worker's refusal, R2's error code, or the status.
static void r2_why(u32 status, const char *resp, const R2Conf &c, char *out, i32 cap)
{
    char code[64];
    r2_xml(resp, "Code", code, sizeof code);
    if (!status) snprintf(out, cap, "Couldn't reach your clip pages at %s", c.public_url);
    else if (!strcmp(code, "RekodrBucketFull"))
        snprintf(out, cap, "Too big for the free space, even with older links deleted");
    else if (!strcmp(code, "RekodrWritesFull")) snprintf(out, cap, "This month's free writes are used up");
    else if (!strcmp(code, "RekodrDayShare")) snprintf(out, cap, "%s", R2_DAY_SHARE);
    else if (!strcmp(code, "RekodrTooBig")) snprintf(out, cap, "The file is too big for your clip pages");
    else if (!strcmp(code, "RekodrUpdate")) snprintf(out, cap, "%s", R2_UPDATE);
    else if (!strcmp(code, "NoSuchBucket")) snprintf(out, cap, "There's no bucket named %s", c.bucket);
    else if (status == 404 && !code[0])
        snprintf(out, cap, "Your clip pages don't know " APP_NAME "'s key: sign in again");
    else snprintf(out, cap, "The bucket answered %u%s%s", status, code[0] ? " " : "", code);
}

static void r2_load_locked();
static void r2_save_locked();
static void r2_post(R2EventKind kind, i64 b);
static void toast_notice(const char *title, const char *text, bool failed); // toast.cpp
static void toast_notice_action(const char *title, const char *text, bool failed, const char *action,
                                const char *url); // toast.cpp
static void toast_notice_do(const char *title, const char *text, bool failed, const char *action,
                            void (*act)(), const char *second = 0); // toast.cpp

// Sign in again: Cloudflare turned the bucket's key away, or the bucket is gone. config_dir\signin.txt holds the
// "<account>/<bucket>" it happened to, kept over restarts until a setup works (r2_set_status with R2_SETUP_OK).
// Until then links are refused (R2_SIGN_IN_AGAIN), and the background reads, page rewrites, Worker deploys and
// pauses wait (r2_background), so nothing is tried again and the log gets one line.
static Path r2_lost_file() { return path_join(g_app.paths.config_dir, L"signin.txt"); }

// Whether the bucket `bucket` in `account` needs a new sign-in. Takes the lock.
static bool r2_lost(const char *account, const char *bucket)
{
    char line[120];
    snprintf(line, sizeof line, "%s/%s\n", account, bucket);
    AcquireSRWLockExclusive(&g_r2.lock);
    if (!g_r2.lost_read) {
        g_r2.lost_read = true;
        i64 n = 0;
        char *text = read_file(r2_lost_file().s, &n);
        snprintf(g_r2.lost, sizeof g_r2.lost, "%s", text ? text : "");
        free(text);
    }
    bool lost = account[0] && !strcmp(g_r2.lost, line);
    ReleaseSRWLockExclusive(&g_r2.lock);
    return lost;
}

// Marks the bucket in `c` as needing a new sign-in; `why` goes in the log, once.
static void r2_lose(const R2Conf &c, const char *why)
{
    if (!c.account[0] || r2_lost(c.account, c.bucket)) return;
    char line[120];
    snprintf(line, sizeof line, "%s/%s\n", c.account, c.bucket);
    AcquireSRWLockExclusive(&g_r2.lock);
    str_set(g_r2.lost, line);
    g_r2.gen++;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!write_whole_file(r2_lost_file().s, line)) log_line("r2: couldn't write signin.txt");
    log_line("r2: %s: links and the bucket's background work wait for a new sign-in", why);
    r2_post(R2_EV_USAGE, 0);
}

// A setup worked: whatever needed a new sign-in doesn't any more.
static void r2_found_again()
{
    AcquireSRWLockExclusive(&g_r2.lock);
    bool had = g_r2.lost[0] || !g_r2.lost_read;
    g_r2.lost[0] = 0;
    g_r2.lost_read = true;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (had) delete_file(r2_lost_file().s);
}

// The bucket's answer to a request: one saying the bucket is gone, or the Worker's empty 404 for a key it doesn't
// take, marks it (r2_lose).
static void r2_s3_check(const R2Conf &c, u32 status, const char *resp)
{
    if (status != 404) return;
    char code[64];
    r2_xml(resp, "Code", code, sizeof code);
    if (!strcmp(code, "NoSuchBucket")) r2_lose(c, "the bucket is gone");
    else if (!code[0]) r2_lose(c, "the clip pages don't take Rekodr's key");
}

static int r2_cmp_u64(const void *x, const void *y)
{
    u64 a = *(const u64 *)x, b = *(const u64 *)y;
    return a < b ? -1 : a > b;
}

// A link whose file isn't in the bucket any more: removed, so it shows as gone and can be shared again.
static void r2_mark_gone(R2Share &s)
{
    s.removed = true;
    s.paused = 0;
}

// Marks removed each share the bucket should hold but a full listing didn't have: deleted outside Rekodr (the
// dashboard, a lifecycle rule, another bucket picked). `listed` is the fnv64 of every listed key, sorted. Shares put
// up after the listing began (`listed_from`) are left alone, and so is a link whose small copy is listed without its
// clip: the clip is still to come or didn't finish uploading, and the link plays the small copy. Returns how many were
// marked.
static i32 r2_mark_missing(R2Share *shares, i32 count, const u64 *listed, i32 n, i64 listed_from)
{
    i32 marked = 0;
    for (i32 i = 0; i < count; i++) {
        R2Share &s = shares[i];
        if (!r2_in_bucket(s) || s.moving || s.uploaded_us >= listed_from) continue;
        u64 h = fnv64(s.key, strlen(s.key));
        if (bsearch(&h, listed, n, sizeof h, r2_cmp_u64)) continue;
        if (s.social == 1) {
            char reduced[R2_KEY_MAX];
            r2_social_key(s.key, reduced);
            h = fnv64(reduced, strlen(reduced));
            if (bsearch(&h, listed, n, sizeof h, r2_cmp_u64)) continue;
        }
        r2_mark_gone(s);
        marked++;
    }
    return marked;
}

// The links the Worker deleted to make room for a write (<RekodrRemoved>id,id</RekodrRemoved> in its answer,
// clips/worker.js): marked removed here, so the Library and cards show them gone, and logged.
static void r2_worker_removed(const char *resp)
{
    char ids[2048];
    if (!r2_xml(resp, "RekodrRemoved", ids, sizeof ids) || !ids[0]) return;
    i32 marked = 0;
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    for (char *id = ids; *id;) {
        char *next = strchr(id, ',');
        if (next) *next++ = 0;
        char dir[64];
        snprintf(dir, sizeof dir, "rekodr/%s/", id);
        for (i32 i = 0; i < g_r2.count; i++)
            if (r2_in_bucket(g_r2.shares[i]) && starts_with(g_r2.shares[i].key, dir)) {
                r2_mark_gone(g_r2.shares[i]);
                marked++;
            }
        log_line("r2: the clip pages deleted the link %s to make room", id);
        id = next ? next : id + strlen(id);
    }
    if (marked) r2_save_locked();
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (marked) r2_post(R2_EV_HISTORY, 0);
}

// Puts the pause mark (r2_paused_key) of each link paused by hand whose mark a full listing (as r2_mark_missing's)
// didn't have: without it the Worker plays the clip. 0.3.1 paused without marks (r2_history_unhide). The next listing
// has the mark, so it's put once. The worker thread, as the pauses and resumes are.
static void r2_put_marks(const R2Conf &c, const u64 *listed, i32 n)
{
    for (i32 i = 0; !g_r2.stop; i++) {
        char mark[R2_KEY_MAX] = "", resp[1024];
        AcquireSRWLockShared(&g_r2.lock);
        bool more = i < g_r2.count;
        if (more) {
            const R2Share &s = g_r2.shares[i];
            if (r2_in_bucket(s) && s.paused == 1 && !s.moving && !s.deleting) r2_paused_key(s.key, mark);
        }
        ReleaseSRWLockShared(&g_r2.lock);
        if (!more) break;
        u64 h = fnv64(mark, strlen(mark));
        if (!mark[0] || bsearch(&h, listed, n, sizeof h, r2_cmp_u64)) continue;
        u32 status = r2_send(c, "PUT", mark, "", R2Body{}, "text/plain", resp, sizeof resp);
        if (r2_ok(status)) log_line("r2: put the missing pause mark %s", mark);
        else log_line("r2: couldn't put the pause mark %s (%u): tried again at the next listing", mark, status);
    }
}

// The total size of everything in the bucket (ListObjectsV2), Rekodr's or not, -1 if it couldn't be listed. A full
// listing also marks removed the links whose file isn't there any more (r2_mark_missing) and puts the pause marks that
// are missing (r2_put_marks).
static i64 r2_bucket_bytes(const R2Conf &c)
{
    const i32 cap = 1 << 20;
    char *resp = (char *)malloc(cap);
    char token[1024] = "";
    i64 total = 0, from = now_us();
    i32 nkeys = 0, kcap = 4096;
    u64 *keys = (u64 *)malloc(kcap * sizeof(u64));
    bool full = false;
    for (i32 page = 0; page < 1000 && total >= 0; page++) {
        char query[2200], enc[2048];
        r2_uri_encode(token, enc, sizeof enc);
        if (token[0]) snprintf(query, sizeof query, "continuation-token=%s&list-type=2", enc);
        else snprintf(query, sizeof query, "list-type=2");
        u32 status = r2_send(c, "GET", "", query, R2Body{}, 0, resp, cap);
        if (!r2_ok(status)) {
            log_line("r2: couldn't list the bucket (%u)", status);
            total = -1;
            break;
        }
        for (const char *p = strstr(resp, "<Size>"); p; p = strstr(p + 6, "<Size>")) total += _atoi64(p + 6);
        for (const char *p = strstr(resp, "<Key>"); p; p = strstr(p + 5, "<Key>")) {
            const char *e = strstr(p + 5, "</Key>");
            if (!e) break;
            if (nkeys == kcap) keys = (u64 *)realloc(keys, (kcap *= 2) * sizeof(u64));
            keys[nkeys++] = fnv64(p + 5, e - (p + 5));
        }
        if (!strstr(resp, "<IsTruncated>true</IsTruncated>")) {
            full = true;
            break;
        }
        if (!r2_xml(resp, "NextContinuationToken", token, sizeof token)) break;
    }
    free(resp);
    if (total >= 0) {
        if (full) qsort(keys, nkeys, sizeof(u64), r2_cmp_u64);
        AcquireSRWLockExclusive(&g_r2.lock);
        g_r2.bucket_bytes = total;
        i32 gone = 0;
        if (full) {
            r2_load_locked();
            gone = r2_mark_missing(g_r2.shares, g_r2.count, keys, nkeys, from);
            if (gone) r2_save_locked();
        }
        ReleaseSRWLockExclusive(&g_r2.lock);
        if (gone) {
            log_line("r2: %d link%s gone from the bucket, marked removed", gone, gone > 1 ? "s" : "");
            r2_post(R2_EV_HISTORY, 0);
        }
        if (full) r2_put_marks(c, keys, nkeys);
    }
    free(keys);
    return total;
}

// What's in the bucket that the history doesn't count (under the lock): `listed` less the live shares, 0 when the
// bucket couldn't be listed.
static i64 r2_untracked_locked(i64 listed)
{
    if (listed < 0) return 0;
    for (i32 i = 0; i < g_r2.count; i++)
        if (r2_in_bucket(g_r2.shares[i])) listed -= g_r2.shares[i].bytes;
    return listed > 0 ? listed : 0;
}

static bool r2_delete_object(const R2Conf &c, const char *key)
{
    char resp[1024];
    u32 status = r2_send(c, "DELETE", key, "", R2Body{}, 0, resp, sizeof resp);
    if (!r2_ok(status) && status != 404) log_line("r2: couldn't delete %s (%u)", key, status);
    return r2_ok(status) || status == 404;
}

// A time in UTC as S3 writes it ("2026-12-01T10:22:56.000Z"), in microseconds since 1970; 0 if it isn't one.
static i64 r2_iso_us(const char *s)
{
    i32 y, mo, d, h, mi, se;
    if (sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) return 0;
    SYSTEMTIME t = {};
    t.wYear = (WORD)y, t.wMonth = (WORD)mo, t.wDay = (WORD)d, t.wHour = (WORD)h, t.wMinute = (WORD)mi;
    t.wSecond = (WORD)se;
    FILETIME ft;
    if (!SystemTimeToFileTime(&t, &ft)) return 0;
    return ((((i64)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - 116444736000000000ll) / 10;
}

// Unfinished uploads in parts take space that counts against the free storage, and no listing of the files shows
// them. One begun more than R2_STALE_UPLOAD_US before `now` is left from a crash or a lost network (another PC's
// may still be going in the hours before) and is aborted. The bucket's lifecycle rule (r2_setup_steps) aborts them
// after a day too. Returns how many went, -1 when they couldn't be listed.
static const i64 R2_STALE_UPLOAD_US = 6 * 3600ll * 1000000;
static i32 r2_abort_stale(const R2Conf &c, i64 now)
{
    static char resp[1 << 18];
    u32 status = r2_send(c, "GET", "", "uploads=", R2Body{}, 0, resp, sizeof resp);
    if (!r2_ok(status)) {
        log_line("r2: couldn't list the bucket's unfinished uploads (%u)", status);
        return -1;
    }
    i32 n = 0;
    for (const char *p = strstr(resp, "<Upload>"); p; p = strstr(p + 8, "<Upload>")) {
        const char *e = strstr(p, "</Upload>");
        if (!e) break;
        char one[4096], key[1100], id[512], when[40];
        snprintf(one, sizeof one, "%.*s", (int)(e - p), p);
        if (!r2_xml(one, "Key", key, sizeof key) || !r2_xml(one, "UploadId", id, sizeof id) ||
            !r2_xml(one, "Initiated", when, sizeof when))
            continue;
        i64 at = r2_iso_us(when);
        if (!at || now - at < R2_STALE_UPLOAD_US) continue;
        if (strchr(key, '&')) { // an XML-escaped name, not sent as it is; the lifecycle rule takes it
            log_line("r2: an unfinished upload with an unusual name is left to the bucket's rule");
            continue;
        }
        char enc[1024], query[1100], ans[1024];
        r2_uri_encode(id, enc, sizeof enc);
        snprintf(query, sizeof query, "uploadId=%s", enc);
        u32 s = r2_send(c, "DELETE", key, query, R2Body{}, 0, ans, sizeof ans);
        if (r2_ok(s) || s == 404) {
            n++;
            log_line("r2: aborted an unfinished upload of %s from %s", key, when);
        } else log_line("r2: couldn't abort an unfinished upload of %s (%u)", key, s);
    }
    return n;
}

// The file setup puts in a bucket it makes: it says the bucket is Rekodr's, and no file of the player's own.
static const char R2_MARKER_KEY[] = "rekodr/.made-by-rekodr";
static const char R2_MARKER_TEXT[] = APP_NAME " made this bucket for your clips.\n";

// config_dir\made-bucket.txt: "<account> <bucket>" of a bucket setup made, kept until the marker is in it. A setup
// that stopped after making the bucket, or couldn't write the marker, still knows the bucket is Rekodr's: the next
// setup marks it.
static Path r2_made_file() { return path_join(g_app.paths.config_dir, L"made-bucket.txt"); }

static bool r2_made_here(const char *account, const char *bucket)
{
    i64 n = 0;
    char *text = read_file(r2_made_file().s, &n), want[128];
    snprintf(want, sizeof want, "%s %s\n", account, bucket);
    bool same = text && !strcmp(text, want);
    free(text);
    return same;
}

static void r2_made_set(const char *account, const char *bucket)
{
    if (g_r2_stub) return;
    char line[128];
    snprintf(line, sizeof line, "%s %s\n", account, bucket);
    if (!write_whole_file(r2_made_file().s, line)) log_line("r2: couldn't write made-bucket.txt");
}

// Puts the marker in a bucket setup made; once it's there the made-bucket file goes.
static bool r2_mark_bucket(const R2Conf &c)
{
    char resp[1024];
    u32 s = r2_send(c, "PUT", R2_MARKER_KEY, "", R2Body{R2_MARKER_TEXT, 0, 0, (i64)strlen(R2_MARKER_TEXT)},
                    "text/plain", resp, sizeof resp);
    if (!r2_ok(s)) {
        log_line("r2: couldn't mark the bucket %s as Rekodr's (%u)", c.bucket, s);
        return false;
    }
    log_line("r2: marked the bucket %s as Rekodr's", c.bucket);
    delete_file(r2_made_file().s);
    return true;
}

// The bucket's lifecycle rule: unfinished uploads in parts are aborted after a day (86400 s); Cloudflare's own
// default rule waits a week.
#define R2_RULE_ID "Rekodr unfinished uploads"
static const char R2_LIFECYCLE[] =
    "{\"rules\":[{\"id\":\"" R2_RULE_ID "\",\"enabled\":true,\"conditions\":{\"prefix\":\"\"},"
    "\"abortMultipartUploadsTransition\":{\"condition\":{\"type\":\"Age\",\"maxAge\":86400}}}]}";

// Whether Cloudflare's answer about a bucket (the bucket, or its lifecycle rules) names Infrequent Access: its
// default storage class, or a rule that moves files there. Infrequent Access has no free tier, and R2 bills
// operations by the million, so one write there costs dollars.
static bool r2_names_ia(const char *resp) { return strstr(resp, "\"InfrequentAccess\"") != 0; }

// From Cloudflare's answers about the bucket (`bucket`, status `bs`) and its lifecycle rules (`rules`, `rs`): 1 the
// bucket stores or moves files as Infrequent Access, 0 it doesn't, -1 not known (one of them wasn't read).
static i32 r2_ia_from(u32 bs, const char *bucket, u32 rs, const char *rules)
{
    if ((r2_ok(bs) && r2_names_ia(bucket)) || (r2_ok(rs) && r2_names_ia(rules))) return 1;
    return r2_ok(bs) && r2_ok(rs) ? 0 : -1;
}

// Whether to put R2_LIFECYCLE on the bucket, from its rules (Cloudflare's answer to GET .../lifecycle). A PUT
// replaces them all, so only when there are none or just Cloudflare's default; never over the player's own rules,
// and not again once Rekodr's is there.
static bool r2_lifecycle_put(const char *rules)
{
    if (strstr(rules, R2_RULE_ID)) return false;
    i32 ids = 0;
    for (const char *p = strstr(rules, "\"id\""); p; p = strstr(p + 4, "\"id\"")) ids++;
    return ids == 0 || (ids == 1 && strstr(rules, "Default Multipart Abort Rule"));
}

// Sends a file to `key`: in one request, or in parts when large. On failure, says why in err. The job's progress
// counts `sent` bytes sent already and `still` bytes to come after.
// Quiet retries: an upload that gets no answer, a timeout (408), too many requests (429) or a server error (5xx)
// goes again after R2_RETRY_MS[i], up to R2_RETRIES more times, with only a log line; the job fails, and says so,
// only when the last one does.
enum { R2_RETRIES = 3 };
static const i32 R2_RETRY_MS[R2_RETRIES] = {2000, 8000, 30000};

static bool r2_retryable(u32 status) { return !status || status == 408 || status == 429 || status >= 500; }

// Waits before retry `attempt` (from 0) of `what`; false when there's none left or the job (0: none) was stopped or
// cancelled meanwhile. With the network faked (tests) it doesn't wait.
static bool r2_retry_wait(u32 job, i32 attempt, const char *what, u32 status)
{
    if (attempt >= R2_RETRIES || !r2_retryable(status)) return false;
    i32 ms = r2_net_fake ? 0 : R2_RETRY_MS[attempt];
    log_line("r2: %s didn't go up (%u), again in %d s", what, status, ms / 1000);
    for (i32 waited = 0; waited < ms && !g_r2.stop && !(job && r2_cancelled(job)); waited += 250) Sleep(250);
    return !g_r2.stop && !(job && r2_cancelled(job));
}

// The Content-Type an upload sends, with `name` ("" = none) a Content-Disposition too, so a browser opening the
// file saves it as "<name>.mp4" (ASCII letters, digits, spaces, - and _ kept) rather than playing it; a <video>
// still plays it.
static void r2_download_type(const char *name, char *out, i32 cap)
{
    char safe[128];
    i32 n = 0;
    for (const char *p = name ? name : ""; *p && n < (i32)sizeof safe - 1; p++)
        if (isalnum((u8)*p) || *p == ' ' || *p == '-' || *p == '_') safe[n++] = *p;
    while (n && safe[n - 1] == ' ') n--;
    safe[n] = 0;
    if (!name || !name[0]) snprintf(out, cap, "video/mp4");
    else snprintf(out, cap, "video/mp4\r\nContent-Disposition: attachment; filename=\"%s.mp4\"", n ? safe : "clip");
}

// One uploader per bucket, across PCs: R2 has no storage quota, so two Rekodrs on one account each counting the
// same room could together pass the cap. An uploader holds R2_LOCK_KEY, made with If-None-Match: * (only when it
// isn't there) and holding "rekodr <owner> <until>" (unix seconds). The lease runs R2_LEASE_S and is renewed with
// If-Match on its ETag before each request that sends a file (r2_lock_keep); one that can't be renewed stops the
// upload, its parts aborted. A lock left by a Rekodr that stopped is taken over with If-Match on its ETag once
// R2_LEASE_SKEW_S past its end (PC clocks differ a little), so two can't both take it.
#define R2_LOCK_KEY ".rekodr-lock"
static const i64 R2_LEASE_S = 15 * 60, R2_LEASE_SKEW_S = 120;
static i64 g_r2_renew_s = 60;        // a lease renews when older than this
static u32 g_r2_lock_wait_ms = 30000; // between tries while another uploader holds it
static const i32 R2_LOCK_TRIES = 20;
struct R2Lock {
    char etag[128];
    i64  renewed_s; // when the lease last began (this PC's unix seconds)
    bool held;
};
static R2Lock *g_r2_held; // the worker thread's lock while it uploads, 0 otherwise

// Writes the lock with `cond`; true when it's ours (its new ETag kept). Otherwise, when `why` is given and the bucket
// refused for any reason but the condition (412), why it said no, and `said` its answer (0: none).
static bool r2_lock_put(const R2Conf &c, R2Lock *l, const char *cond, i64 now_s, char *why = 0, i32 why_cap = 0,
                        u32 *said = 0)
{
    static char owner[24];
    if (!owner[0]) snprintf(owner, sizeof owner, "%08lx%08llx", GetCurrentProcessId(), (u64)now_us() & 0xffffffff);
    char body[96], resp[1024], tag[128];
    i32 len = snprintf(body, sizeof body, "rekodr %s %lld\n", owner, now_s + R2_LEASE_S);
    u32 s = r2_send(c, "PUT", R2_LOCK_KEY, "", R2Body{body, 0, 0, len}, "text/plain", resp, sizeof resp, tag,
                    sizeof tag, 0, cond);
    if (!r2_ok(s) || !tag[0]) {
        if (s != 412) {
            log_line("r2: couldn't write the bucket's upload lock (%u)", s);
            if (why) r2_why(s, resp, c, why, why_cap);
            if (said) *said = s;
        }
        return false;
    }
    str_set(l->etag, tag);
    l->renewed_s = now_s;
    l->held = true;
    return true;
}

// One try at the lock: free, or left past its lease. 1 taken, 0 held by another uploader, -1 the bucket refused
// or didn't answer (`why` says which, `said` the answer: 0 none).
static i32 r2_lock_try(const R2Conf &c, R2Lock *l, i64 now_s, char *why, i32 why_cap, u32 *said)
{
    why[0] = 0;
    if (r2_lock_put(c, l, "If-None-Match: *", now_s, why, why_cap, said)) return 1;
    if (why[0]) return -1;
    char other[256], tag[128], cond[160];
    u32 s = r2_send(c, "GET", R2_LOCK_KEY, "", R2Body{}, 0, other, sizeof other, tag, sizeof tag);
    if (s == 404) return 0; // let go in between: the next try takes it
    if (!r2_ok(s) || !tag[0]) {
        r2_why(s, other, c, why, why_cap);
        *said = s;
        return -1;
    }
    long long until = 0;
    if (sscanf(other, "rekodr %*s %lld", &until) == 1 && now_s <= until + R2_LEASE_SKEW_S) return 0;
    snprintf(cond, sizeof cond, "If-Match: %s", tag);
    if (!r2_lock_put(c, l, cond, now_s, why, why_cap, said)) return why[0] ? -1 : 0;
    log_line("r2: took over an upload lock left at %s", other);
    return 1;
}

// Waits for the lock while another uploader holds it; true once taken, else false with why not in `why`. A blip (no
// answer, a 5xx: r2_retryable) gets one more try after a short wait; a second, or any other refusal, ends it.
static bool r2_lock_take(const R2Conf &c, R2Lock *l, u32 job, char *why, i32 why_cap)
{
    bool retried = false;
    for (i32 n = 0; n < R2_LOCK_TRIES; n++) {
        u32 said = 0;
        i32 got = r2_lock_try(c, l, now_us() / 1000000, why, why_cap, &said);
        if (got > 0) return true;
        if (got < 0) {
            if (retried || !r2_retry_wait(job, 0, "the upload lock", said)) {
                if (g_r2.stop || r2_cancelled(job)) snprintf(why, why_cap, "Cancelled");
                return false;
            }
            retried = true;
            n--;
            continue;
        }
        for (u32 waited = 0; waited < g_r2_lock_wait_ms && !g_r2.stop && !r2_cancelled(job); waited += 250) Sleep(250);
        if (g_r2.stop || r2_cancelled(job)) {
            snprintf(why, why_cap, "Cancelled");
            return false;
        }
    }
    snprintf(why, why_cap, "Another Rekodr is sharing to this bucket: try again in a few minutes");
    return false;
}

// Keeps the held lock's lease going before a file is sent; false once it's lost (taken over or unreachable).
static bool r2_lock_keep(const R2Conf &c)
{
    R2Lock *l = g_r2_held;
    if (!l) return true;
    if (!l->held) return false;
    i64 now_s = now_us() / 1000000;
    if (now_s - l->renewed_s < g_r2_renew_s) return true;
    char cond[160];
    snprintf(cond, sizeof cond, "If-Match: %s", l->etag);
    if (r2_lock_put(c, l, cond, now_s)) return true;
    l->held = false;
    log_line("r2: lost the bucket's upload lock: the upload stops");
    return false;
}

// Lets the lock go, unless its lease already ran out (another uploader may hold it now).
static void r2_lock_release(const R2Conf &c, R2Lock *l)
{
    if (!l->held || now_us() / 1000000 - l->renewed_s >= R2_LEASE_S) return;
    char resp[512];
    u32 s = r2_send(c, "DELETE", R2_LOCK_KEY, "", R2Body{}, 0, resp, sizeof resp);
    if (!r2_ok(s) && s != 404) log_line("r2: couldn't let go of the bucket's upload lock (%u): it ends with its lease", s);
    l->held = false;
}

// Uploads `file` as `key`; `download` ("" = none) makes it a download (r2_download_type).
static bool r2_put_file(const R2Conf &c, const char *key, const Path &file, u32 job, char *err, i32 cap,
                        i64 sent = 0, i64 still = 0, const char *download = "")
{
    err[0] = 0;
    char type[256];
    r2_download_type(download, type, sizeof type);
    HANDLE f = CreateFileW(file.s, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, 0);
    if (f == INVALID_HANDLE_VALUE) {
        snprintf(err, cap, "Couldn't open the copy to upload");
        return false;
    }
    LARGE_INTEGER size = {};
    GetFileSizeEx(f, &size);
    R2Progress prog = {job, sent, sent + size.QuadPart + still > 0 ? sent + size.QuadPart + still : 1};
    static thread_local char resp[8192];
    bool ok = false;
    if (size.QuadPart <= R2_SINGLE_MAX && !r2_lock_keep(c)) {
        snprintf(err, cap, "Another Rekodr took over the bucket: try again");
        CloseHandle(f);
        return false;
    }
    if (size.QuadPart <= R2_SINGLE_MAX) {
        u32 status = 0;
        for (i32 attempt = 0;; attempt++) {
            prog.done = sent;
            status = r2_send(c, "PUT", key, "", R2Body{0, f, 0, size.QuadPart}, type, resp, sizeof resp, 0, 0, &prog);
            if (r2_ok(status) || !r2_retry_wait(job, attempt, key, status)) break;
        }
        ok = r2_ok(status);
        if (!ok) r2_why(status, resp, c, err, cap);
    } else {
        u32 status = 0;
        char whole[48];
        snprintf(whole, sizeof whole, "x-rekodr-size: %lld", (long long)size.QuadPart);
        for (i32 attempt = 0;; attempt++) {
            status = r2_send(c, "POST", key, "uploads=", R2Body{}, type, resp, sizeof resp, 0, 0, 0, whole);
            if (r2_ok(status) || !r2_retry_wait(job, attempt, key, status)) break;
        }
        char id[512], id_enc[1024];
        if (!r2_ok(status) || !r2_xml(resp, "UploadId", id, sizeof id)) {
            r2_why(status, resp, c, err, cap);
            CloseHandle(f);
            return false;
        }
        r2_uri_encode(id, id_enc, sizeof id_enc);
        i32 parts = (i32)((size.QuadPart + R2_PART - 1) / R2_PART);
        i64 done_cap = (i64)parts * 128 + 256;
        char *done = (char *)malloc((size_t)done_cap);
        i32 len = snprintf(done, (size_t)done_cap, "<CompleteMultipartUpload>");
        ok = true;
        for (i32 p = 1; p <= parts && ok; p++) {
            if (r2_cancelled(job)) {
                ok = false;
                break;
            }
            if (!r2_lock_keep(c)) {
                snprintf(err, cap, "Another Rekodr took over the bucket: try again");
                ok = false;
                break;
            }
            i64 at = (i64)(p - 1) * R2_PART, n = size.QuadPart - at < R2_PART ? size.QuadPart - at : R2_PART;
            char query[1200], tag[128];
            snprintf(query, sizeof query, "partNumber=%d&uploadId=%s", p, id_enc);
            i64 before = prog.done;
            status = 0;
            for (i32 attempt = 0;; attempt++) {
                prog.done = before;
                status = r2_send(c, "PUT", key, query, R2Body{0, f, at, n}, 0, resp, sizeof resp, tag, sizeof tag,
                                 &prog);
                if (r2_ok(status) || !r2_retry_wait(job, attempt, key, status)) break;
            }
            ok = r2_ok(status) && tag[0];
            if (!ok) r2_why(status, resp, c, err, cap);
            else len += snprintf(done + len, (size_t)(done_cap - len),
                                 "<Part><PartNumber>%d</PartNumber><ETag>%s</ETag></Part>", p, tag);
        }
        snprintf(done + len, (size_t)(done_cap - len), "</CompleteMultipartUpload>");
        char query[1100];
        snprintf(query, sizeof query, "uploadId=%s", id_enc);
        if (ok && r2_cancelled(job)) ok = false;
        if (ok) {
            // A 200 can still carry an error for a complete; that's tried again too.
            for (i32 attempt = 0;; attempt++) {
                status = r2_send(c, "POST", key, query, R2Body{done, 0, 0, (i64)strlen(done)}, "application/xml",
                                 resp, sizeof resp);
                ok = r2_ok(status) && !strstr(resp, "<Error>");
                if (ok || !r2_retry_wait(job, attempt, key, r2_ok(status) ? 500 : status)) break;
            }
            if (!ok) r2_why(status, resp, c, err, cap);
        }
        if (!ok) r2_send(c, "DELETE", key, query, R2Body{}, 0, resp, sizeof resp); // abort: drop the parts
        free(done);
    }
    CloseHandle(f);
    if (!ok && g_r2.stop) snprintf(err, cap, "Stopped");
    else if (!ok && r2_cancelled(job)) snprintf(err, cap, "Cancelled");
    return ok;
}
