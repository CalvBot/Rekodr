// Links, included by rekodr.cpp after r2.cpp, which says how they work.

// ---------------------------------------------------------------------------------------------------------------
// Setup, sign-in, the link name and the sign-out's revoke (worker thread)

static bool r2_queue(const R2Task &t);
static R2Status r2_status();

static void r2_set_status(R2SetupState state, const char *fmt, ...)
{
    char text[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    AcquireSRWLockExclusive(&g_r2.lock);
    bool dropped = g_r2.address.dropped && state == R2_SETUP_BUSY; // the page is back as it was (r2_address_drop)
    if (dropped) {
        ReleaseSRWLockExclusive(&g_r2.lock);
        DEV_LOG("r2: setup (cancelled): %s", text);
        return;
    }
    g_r2.status.state = state;
    str_set(g_r2.status.text, text);
    g_r2.status.fix[0] = 0;
    g_r2.status.r2_on = g_r2.status.r2_on && state == R2_SETUP_BUSY;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (state == R2_SETUP_FAILED || state == R2_SETUP_NO_TOKEN_SCOPE) log_line("r2: setup: %s", text);
    else DEV_LOG("r2: setup: %s", text);
    if (state == R2_SETUP_OK) r2_found_again();
    r2_post(R2_EV_STATUS, state);
}

static void r2_set_who(const char *who, const char *account = 0)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    str_set(g_r2.status.who, who);
    if (account) str_set(g_r2.status.account, account);
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// Uploads a small file, fetches it through the Worker the way a link would (r2_make_url), deletes it. A Worker or
// token just made can take a while to answer, so with `fresh` a refusal is tried again for a while.
// Whether the Worker's address is still starting up (r2_warm_later), kept for the next start as page-starting.txt in
// the config folder. Off ends the checks.
static void r2_warm_mark(bool on)
{
    if (g_r2_stub) return;
    Path file = path_join(g_app.paths.config_dir, L"page-starting.txt");
    if (on) {
        write_whole_file(file.s, "");
        return;
    }
    delete_file(file.s);
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.warm.next_us = g_r2.warm.until_us = 0;
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// The probe's upload worked but the Worker's address didn't answer at all: a new workers.dev address can take minutes
// before its name resolves, and Windows keeps a failed lookup for a while. Not a failure: the status says the page is
// starting up and the probe runs again later (r2_warm_poll), 15 s after the first time, each wait twice the last up
// to 5 minutes, for 30 minutes; then again when Options opens or Rekodr starts.
static void r2_warm_later()
{
    r2_set_status(R2_SETUP_STARTING, "Starting up your clip page...");
    i64 now = now_us();
    AcquireSRWLockExclusive(&g_r2.lock);
    if (!g_r2.warm.until_us) {
        g_r2.warm.until_us = now + 30ll * 60 * 1000000;
        g_r2.warm.wait_s = 15;
    } else g_r2.warm.wait_s = g_r2.warm.wait_s * 2 > 300 ? 300 : g_r2.warm.wait_s * 2;
    g_r2.warm.next_us = now < g_r2.warm.until_us ? now + g_r2.warm.wait_s * 1000000ll : 0;
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_warm_mark(true);
}

// ---------------------------------------------------------------------------------------------------------------
// This PC's upload key (clips/worker.js: /_join, /_keys)

static bool r2_oauth_access(char *out, i32 cap);

// The PC's name, as the Worker lists its key
static void r2_pc_name(char *out, i32 cap)
{
    wchar_t w[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD n = COUNT(w);
    if (!GetComputerNameW(w, &n)) n = 0;
    w[n] = 0;
    wide_to_utf8(w, out, cap);
    if (!out[0]) snprintf(out, cap, "PC");
}

// Joins the clip pages' Worker at c->public_url with `access`, else the sign-in's access token: the key it gives goes
// to c->secret and Credential Manager, the bucket it names to an empty c->bucket, and the Worker drops the PC's key
// before (g_r2.key_old). Returns the status (0 = no answer, 401 = no sign-in here); 200 only with a key.
static u32 r2_join(R2Conf *c, const char *access = 0)
{
    wchar_t host[256];
    if (!r2_worker_host(c->public_url, host, COUNT(host))) return 0;
    static char bearer[2048], hdrs[2300];
    if (access) str_set(bearer, access);
    else if (!r2_oauth_access(bearer, sizeof bearer)) return 401;
    char name[64], esc[160], body[320], resp[768], key[72] = "";
    r2_pc_name(name, sizeof name);
    json_escape(name, esc, sizeof esc);
    AcquireSRWLockShared(&g_r2.lock);
    snprintf(body, sizeof body, "{\"name\":\"%s\",\"old\":\"%s\"}", esc, g_r2.key_old);
    ReleaseSRWLockShared(&g_r2.lock);
    snprintf(hdrs, sizeof hdrs, "Authorization: Bearer %s\r\nRekodr-Api: %d\r\nContent-Type: application/json",
             bearer, R2_API);
    u32 s = r2_https(host, "POST", "/_join", hdrs, body, resp, sizeof resp);
    SecureZeroMemory(hdrs, sizeof hdrs);
    SecureZeroMemory(bearer, sizeof bearer);
    if (s == 200 && (!json_path(resp, (i64)strlen(resp), "key", key, sizeof key) || strlen(key) != 64)) s = 502;
    if (s == 200) {
        r2_key_store(key);
        str_set(c->secret, key);
        if (!c->bucket[0]) json_path(resp, (i64)strlen(resp), "bucket", c->bucket, sizeof c->bucket);
        AcquireSRWLockExclusive(&g_r2.lock);
        g_r2.key_old[0] = 0;
        g_r2.pcs_state = 0; // the PCs sharing are read again
        ReleaseSRWLockExclusive(&g_r2.lock);
        log_line("r2: joined the clip pages' Worker");
    } else log_line("r2: couldn't join the clip pages' Worker (%u)", s);
    SecureZeroMemory(resp, sizeof resp);
    SecureZeroMemory(key, sizeof key);
    return s;
}

// Drops the upload key `key` at the Worker at `public_url` (DELETE /_keys/me).
static void r2_key_drop_at(const char *public_url, const char *key)
{
    wchar_t host[256];
    if (!key[0] || !r2_worker_host(public_url, host, COUNT(host))) return;
    char hdrs[256], resp[256];
    snprintf(hdrs, sizeof hdrs, "Authorization: Bearer %s\r\nRekodr-Api: %d", key, R2_API);
    u32 s = r2_https(host, "DELETE", "/_keys/me", hdrs, 0, resp, sizeof resp);
    SecureZeroMemory(hdrs, sizeof hdrs);
    if (s != 204) log_line("r2: couldn't drop this PC's key at the clip pages' Worker (%u)", s);
}

// Drops this PC's upload key at the Worker at `public_url`, and here.
static void r2_key_drop(const char *public_url)
{
    char key[72];
    if (r2_key_get(key, sizeof key)) r2_key_drop_at(public_url, key);
    SecureZeroMemory(key, sizeof key);
    r2_key_store("");
}

// The PCs in a GET /_keys answer, up to `cap`; their count.
static i32 r2_parse_pcs(const char *resp, R2Pc *out, i32 cap)
{
    i64 len = (i64)strlen(resp);
    i32 n = 0;
    for (i32 i = 0; i < 64 && n < cap; i++) {
        char p[40], me[8];
        R2Pc pc = {};
        snprintf(p, sizeof p, "keys[%d].id", i);
        if (!json_path(resp, len, p, pc.id, sizeof pc.id)) break;
        snprintf(p, sizeof p, "keys[%d].name", i);
        if (!json_path(resp, len, p, pc.name, sizeof pc.name)) str_set(pc.name, "PC");
        snprintf(p, sizeof p, "keys[%d].used", i);
        json_path(resp, len, p, pc.used, sizeof pc.used);
        snprintf(p, sizeof p, "keys[%d].me", i);
        pc.me = json_path(resp, len, p, me, sizeof me) && !strcmp(me, "true");
        out[n++] = pc;
    }
    return n;
}

// The PCs sharing, read from the Worker into g_r2.pcs; with t.key (a key's id), that PC's key is dropped first.
static void r2_run_keys(const R2Task &t)
{
    wchar_t host[256];
    static char resp[16384];
    char hdrs[256], path[64];
    bool ok = t.conf.secret[0] && r2_worker_host(t.conf.public_url, host, COUNT(host));
    snprintf(hdrs, sizeof hdrs, "Authorization: Bearer %s\r\nRekodr-Api: %d", t.conf.secret, R2_API);
    if (ok && t.key[0]) {
        snprintf(path, sizeof path, "/_keys/%.16s", t.key);
        u32 s = r2_https(host, "DELETE", path, hdrs, 0, resp, sizeof resp);
        if (s == 204) log_line("r2: dropped the key of PC %.16s", t.key);
        else log_line("r2: couldn't drop the key of PC %.16s (%u)", t.key, s);
    }
    u32 s = ok ? r2_https(host, "GET", "/_keys", hdrs, 0, resp, sizeof resp) : 0;
    SecureZeroMemory(hdrs, sizeof hdrs);
    static R2Pc got[R2_PCS_MAX];
    i32 n = s == 200 ? r2_parse_pcs(resp, got, R2_PCS_MAX) : 0;
    if (s != 200) log_line("r2: couldn't read the PCs sharing (%u)", s);
    AcquireSRWLockExclusive(&g_r2.lock);
    memcpy(g_r2.pcs, got, sizeof got);
    g_r2.pc_count = n;
    g_r2.pcs_state = s == 200 ? 2 : -1;
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_post(R2_EV_STATUS, 0);
}

// Setup: this PC's key goes, and its join (r2_join) asks the Worker to drop it.
static void r2_key_renew()
{
    char key[72];
    u8 h[32];
    AcquireSRWLockExclusive(&g_r2.lock); // with no key here, the one kept from before stays
    if (r2_key_get(key, sizeof key) && sha256(key, strlen(key), h)) hex_of(h, 32, g_r2.key_old);
    ReleaseSRWLockExclusive(&g_r2.lock);
    SecureZeroMemory(key, sizeof key);
    r2_key_store("");
}

// Checks the setup: this PC joins the Worker when it has no key yet, then a test file goes up through the Worker
// and is fetched back from its address.
static void r2_run_probe(const R2Conf &conf, bool fresh)
{
    bool silent = false; // the Worker's address gave no answer at all
    R2Conf c = conf;
    char key[17], body[64], resp[2048], why[256];
    if (!c.secret[0]) {
        u32 j = 0;
        for (i32 tries = fresh ? 10 : 1; tries > 0 && !g_r2.stop; tries--) {
            j = r2_join(&c);
            if (j == 200 || j == 401 || j == 426 || j == 507) break;
            if (tries > 1 && !wait_unless(&g_r2.stop, 3000)) break;
        }
        if (!j) {
            r2_warm_later();
            return;
        }
        if (j != 200) {
            if (j == 426) r2_set_status(R2_SETUP_FAILED, "%s", R2_UPDATE);
            else if (j == 401) r2_set_status(R2_SETUP_FAILED, "Sign in to Cloudflare again to give this PC a key");
            else if (j == 507) r2_set_status(R2_SETUP_FAILED, "Your clip pages have a key for too many PCs: drop one");
            else r2_set_status(R2_SETUP_FAILED, "Your clip pages didn't give this PC a key (%u)", j);
            r2_warm_mark(false);
            return;
        }
    }
    r2_random(key, 16);
    snprintf(body, sizeof body, "rekodr %s", key);
    char name[64];
    snprintf(name, sizeof name, "rekodr/test-%s.txt", key);
    // Tried again 3 s apart: a 5xx from the bucket (R2 can answer 500 InternalError just after a key is made), and
    // 401 or 403 while fresh keys aren't active yet
    u32 status = 0;
    for (i32 tries = fresh ? 10 : 3; tries > 0 && !g_r2.stop; tries--) {
        status = r2_send(c, "PUT", name, "", R2Body{body, 0, 0, (i64)strlen(body)}, "text/plain", resp, sizeof resp);
        bool again = status >= 500 || (fresh && (status == 401 || status == 403));
        if (!again) break;
        if (tries > 1 && !wait_unless(&g_r2.stop, 3000)) break;
    }
    if (!r2_ok(status)) {
        r2_why(status, resp, c, why, sizeof why);
        r2_set_status(R2_SETUP_FAILED, "%s", why);
        return;
    }
    // Fetched through the Worker, the way a viewer would
    char url[512], fail[256] = "";
    r2_make_url(c.public_url, name, 1, url, sizeof url);
    wchar_t wurl[512], whost[256] = {}, wpath[512] = {};
    utf8_to_wide(url, wurl, COUNT(wurl));
    URL_COMPONENTSW parts = {};
    parts.dwStructSize = sizeof parts;
    parts.lpszHostName = whost;
    parts.dwHostNameLength = COUNT(whost);
    parts.lpszUrlPath = wpath;
    parts.dwUrlPathLength = COUNT(wpath);
    if (!starts_with(c.public_url, "https://") || !WinHttpCrackUrl(wurl, 0, 0, &parts)) {
        snprintf(fail, sizeof fail, "The Worker's address should start with https://");
    } else {
        // A new Worker or workers.dev address can take a while to answer
        for (i32 tries = fresh ? 10 : 1; tries > 0 && !g_r2.stop; tries--) {
            char *got = 0;
            u32 answer = http_get(whost, wpath, L"", 0, &got, 0);
            bool same = answer == 200 && got && !strcmp(got, body);
            free(got);
            if (same) { fail[0] = 0; break; }
            silent = !answer;
            snprintf(fail, sizeof fail, "Uploaded, but the Worker at %ls answered %u", whost, answer);
            if (tries > 1 && !wait_unless(&g_r2.stop, 3000)) break;
        }
    }
    bool deleted = r2_delete_object(c, name);
    if (fail[0] && silent) r2_warm_later();
    else if (fail[0]) r2_set_status(R2_SETUP_FAILED, "%s", fail);
    else if (!deleted) r2_set_status(R2_SETUP_FAILED, "Works, but the token can't delete from %s", c.bucket);
    else r2_set_status(R2_SETUP_OK, "Works: bucket %s, played from %ls", c.bucket, whost);
    if (!fail[0] || !silent) r2_warm_mark(false);
}

// A failed API answer, for the player.
static void r2_cf_fail(u32 status, const char *resp, const char *what)
{
    char msg[200];
    i32 code = r2_cf_error(resp, msg, sizeof msg);
    if (!status) r2_set_status(R2_SETUP_FAILED, "Couldn't reach Cloudflare");
    else if (code == CF_R2_OFF) {
        r2_set_status(R2_SETUP_R2_OFF, "R2 isn't activated on your account yet");
    } else if (status == 401 || status == 403)
        r2_set_status(R2_SETUP_FAILED, "Cloudflare didn't allow %s%s%s", what, msg[0] ? ": " : "", msg);
    else r2_set_status(R2_SETUP_FAILED, "Couldn't %s: %s", what, msg[0] ? msg : "Cloudflare said no");
}

static void r2_oauth_keep(const R2OAuth &o)
{
    str_set(g_r2.access, o.access);
    g_r2.access_until_us = now_us() + (o.expires_in > 0 ? o.expires_in : 3600) * 1000000;
    if (o.refresh[0]) r2_token_store(o.refresh); // they're used once: keep each new one at once
}

static bool r2_oauth_refresh(const char *refresh, R2OAuth *o)
{
    static char form[2048], enc[1536], resp[16384];
    r2_uri_encode(refresh, enc, sizeof enc);
    snprintf(form, sizeof form, "grant_type=refresh_token&refresh_token=%s&client_id=%s", enc, CF_OAUTH_CLIENT_ID);
    u32 s = r2_oauth_post("token", form, resp, sizeof resp);
    bool ok = r2_parse_oauth(resp, o) && r2_ok(s);
    SecureZeroMemory(form, sizeof form);
    SecureZeroMemory(enc, sizeof enc);
    SecureZeroMemory(resp, sizeof resp);
    if (!ok) log_line("r2: couldn't refresh the sign-in (%u %s)", s, o->error);
    return ok;
}

// The sign-in's access token, refreshed when it's about to run out. False when there's no sign-in or Cloudflare
// ended it (then the sign-in is forgotten).
static bool r2_oauth_access(char *out, i32 cap)
{
    out[0] = 0;
    if (!g_r2.access[0] || now_us() > g_r2.access_until_us - 60ll * 1000000) {
        char refresh[1024];
        if (!r2_token_get(refresh, sizeof refresh)) return false;
        static R2OAuth o;
        bool ok = r2_oauth_refresh(refresh, &o);
        if (ok) r2_oauth_keep(o);
        else if (!strcmp(o.error, "invalid_grant")) r2_token_store("");
        SecureZeroMemory(refresh, sizeof refresh);
        SecureZeroMemory(&o, sizeof o);
        if (!ok) return false;
    }
    snprintf(out, cap, "%s", g_r2.access);
    return true;
}

// How many Workers in a /workers/scripts list aren't Rekodr's.
static i32 r2_parse_other_workers(const char *resp)
{
    i64 len = (i64)strlen(resp);
    char path[64], id[128];
    i32 n = 0;
    for (i32 i = 0; i < 100000; i++) {
        snprintf(path, sizeof path, "result[%d].id", i);
        if (!json_path(resp, len, path, id, sizeof id)) break;
        if (strcmp(id, R2_WORKER_NAME)) n++;
    }
    return n;
}

// Whether `s` can be a workers.dev subdomain: 1 to 63 lower-case letters, digits and dashes, no dash at either end.
static bool r2_subdomain_valid(const char *s)
{
    i32 n = (i32)strlen(s);
    if (n < 1 || n > 63 || s[0] == '-' || s[n - 1] == '-') return false;
    for (i32 i = 0; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-')) return false;
    return true;
}

// A workers.dev subdomain for an account that has none: 10 lower-case letters and digits, a letter first and a digit
// last.
static void r2_new_subdomain(char out[11])
{
    r2_random(out, 10);
    for (i32 i = 0; i < 10; i++) out[i] = (char)tolower((u8)out[i]);
    if (out[0] >= '0' && out[0] <= '9') out[0] = (char)('a' + (out[0] - '0'));
    out[9] = (char)('0' + (u8)out[9] % 10);
}

// The subdomain in a links' address "https://rekodr.<name>.workers.dev", "" for another address.
static const char *r2_link_name(const char *url)
{
    static char sub[64];
    char head[32];
    snprintf(head, sizeof head, "https://%s.", R2_WORKER_NAME);
    const char *end = strstr(url, ".workers.dev");
    i32 n = (i32)strlen(head);
    sub[0] = 0;
    if (starts_with(url, head) && end && end - url > n && !end[12])
        snprintf(sub, sizeof sub, "%.*s", (i32)(end - url - n), url + n);
    return sub;
}

// Whether `s` is a name r2_new_subdomain made up, not one the player picked: 10 lower-case letters and digits, a
// letter first, with a digit somewhere.
static bool r2_subdomain_random(const char *s)
{
    if (strlen(s) != 10 || s[0] < 'a' || s[0] > 'z') return false;
    bool digit = false;
    for (i32 i = 1; i < 10; i++) {
        if (s[i] >= '0' && s[i] <= '9') digit = true;
        else if (s[i] < 'a' || s[i] > 'z') return false;
    }
    return digit;
}

// Whether workers.dev `name` is free: an account's name has its DNS name, so one that doesn't exist is free (Cloudflare
// has no API to ask). 1 free, 0 taken, -1 couldn't tell. Names Cloudflare keeps back also have none: renaming says so.
static i32 r2_name_free(const char *name)
{
    if (is_test_copy()) { // looks nothing up: a plain word is taken, a name with a digit or a dash is free
        Sleep(600);
        return strpbrk(name, "0123456789-") ? 1 : 0;
    }
    char host[96];
    snprintf(host, sizeof host, "%s.workers.dev", name);
    PDNS_RECORDA rec = 0;
    DNS_STATUS s = DnsQuery_A(host, DNS_TYPE_A, DNS_QUERY_BYPASS_CACHE, 0, (PDNS_RECORD *)&rec, 0);
    if (rec) DnsRecordListFree((PDNS_RECORD)rec, DnsFreeRecordList);
    if (s == DNS_ERROR_RCODE_NAME_ERROR) return 1;
    if (s == 0 || s == DNS_INFO_NO_RECORDS) return 0;
    return -1;
}

// Names like `name` to try when it's taken, n at most, each a valid subdomain: name-clips, nameclips, name-gg,
// name-tv, name-plays, then name-<2 and 3 digits>. Returns how many.
static i32 r2_name_ideas(const char *name, char out[][64], i32 n, u32 seed)
{
    static const char *const ends[] = {"-clips", "clips", "-gg", "-tv", "-plays"};
    i32 k = 0;
    char d[2][8];
    snprintf(d[0], sizeof d[0], "-%02u", seed % 100);
    snprintf(d[1], sizeof d[1], "-%03u", (seed / 100) % 1000);
    const char *all[] = {ends[0], ends[1], ends[2], ends[3], ends[4], d[0], d[1]};
    for (const char *e : all) {
        if (k >= n) break;
        if (strlen(name) + strlen(e) > 63) continue;
        snprintf(out[k], 64, "%s%s", name, e);
        if (r2_subdomain_valid(out[k])) k++;
    }
    return k;
}

// The address window's check of the typed name, on its own thread so typing stays smooth: the newest name asked
// (r2_name_ask) is looked up, and when it's taken up to 5 free names like it (r2_name_ideas, each looked up too).
enum R2NameState : u8 { R2_NAME_NONE, R2_NAME_CHECKING, R2_NAME_FREE, R2_NAME_TAKEN, R2_NAME_UNKNOWN };
struct R2NameCheck {
    char        name[64];  // the name this is about
    R2NameState state;
    char        ideas[5][64]; // TAKEN: free names like it
    i32         idea_count;
    i64         at_us; // when it was found
};
static struct {
    SRWLOCK     lock;
    HANDLE      wake;
    char        asked[64]; // the newest name to look up, "" none
    R2NameCheck got;
} g_r2_name = {SRWLOCK_INIT};

static DWORD WINAPI r2_name_thread(void *)
{
    for (;;) {
        WaitForSingleObject(g_r2_name.wake, INFINITE);
        char name[64];
        AcquireSRWLockShared(&g_r2_name.lock);
        str_set(name, g_r2_name.asked);
        ReleaseSRWLockShared(&g_r2_name.lock);
        if (!name[0]) continue;
        R2NameCheck c = {};
        str_set(c.name, name);
        i32 f = r2_name_free(name);
        c.state = f > 0 ? R2_NAME_FREE : f == 0 ? R2_NAME_TAKEN : R2_NAME_UNKNOWN;
        c.at_us = now_us();
        if (f == 0) {
            char ideas[7][64];
            i32 n = r2_name_ideas(name, ideas, 7, (u32)GetTickCount());
            for (i32 i = 0; i < n && c.idea_count < 5; i++) {
                AcquireSRWLockShared(&g_r2_name.lock);
                bool still = !strcmp(g_r2_name.asked, name);
                ReleaseSRWLockShared(&g_r2_name.lock);
                if (!still) break;
                if (r2_name_free(ideas[i]) > 0) str_set(c.ideas[c.idea_count++], ideas[i]);
            }
        }
        AcquireSRWLockExclusive(&g_r2_name.lock);
        if (!strcmp(g_r2_name.asked, name)) g_r2_name.got = c;
        ReleaseSRWLockExclusive(&g_r2_name.lock);
        r2_post(R2_EV_STATUS, 0); // wakes the window
    }
}

// Looks `name` up (r2_name_thread) unless that's the name already looked up or being looked up; "" stops.
static void r2_name_ask(const char *name)
{
    AcquireSRWLockExclusive(&g_r2_name.lock);
    bool same = !strcmp(g_r2_name.asked, name);
    if (!same) {
        str_set(g_r2_name.asked, name);
        g_r2_name.got = {};
        str_set(g_r2_name.got.name, name);
        g_r2_name.got.state = name[0] ? R2_NAME_CHECKING : R2_NAME_NONE;
    }
    if (!g_r2_name.wake) {
        g_r2_name.wake = CreateEventW(0, FALSE, FALSE, 0);
        HANDLE th = CreateThread(0, 0, r2_name_thread, 0, 0, 0);
        if (th) CloseHandle(th);
    }
    ReleaseSRWLockExclusive(&g_r2_name.lock);
    if (!same && name[0]) SetEvent(g_r2_name.wake);
}

// Looks the name asked last up once more: the check couldn't tell (R2_NAME_UNKNOWN).
static void r2_name_again()
{
    AcquireSRWLockExclusive(&g_r2_name.lock);
    char name[64];
    str_set(name, g_r2_name.asked);
    g_r2_name.asked[0] = 0;
    ReleaseSRWLockExclusive(&g_r2_name.lock);
    r2_name_ask(name);
}

// A test copy only, for screenshots: the check says `state` about `name` (TAKEN with free names like it) without
// looking it up; any other name typed is looked up as usual.
static char g_r2_name_fake[64];
static void r2_name_fake(const char *name, R2NameState state)
{
    AcquireSRWLockExclusive(&g_r2_name.lock);
    g_r2_name.got = {};
    str_set(g_r2_name.got.name, name);
    g_r2_name.got.state = state;
    if (state == R2_NAME_TAKEN) g_r2_name.got.idea_count = r2_name_ideas(name, g_r2_name.got.ideas, 4, 2742);
    ReleaseSRWLockExclusive(&g_r2_name.lock);
    str_set(g_r2_name_fake, name);
}
static bool r2_name_faked(const char *name) { return g_r2_name_fake[0] && !strcmp(g_r2_name_fake, name); }

// What the check found about `name`: NONE when it hasn't been asked about.
static R2NameCheck r2_name_check(const char *name)
{
    AcquireSRWLockShared(&g_r2_name.lock);
    R2NameCheck c = g_r2_name.got;
    ReleaseSRWLockShared(&g_r2_name.lock);
    if (strcmp(c.name, name)) c = {};
    return c;
}

// The Worker step failed: the status says why, and the quiet check sets up once more (r2_quiet_check). Without the
// account's workers.dev address it says to open Workers in the dashboard, which makes one, and links there.
static void r2_worker_failed(const R2Conf &c, bool no_subdomain, const char *fmt, ...)
{
    char text[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (no_subdomain)
        r2_set_status(R2_SETUP_FAILED, "Open Workers in Cloudflare once to make your workers.dev address");
    else r2_set_status(R2_SETUP_FAILED, "%s", text);
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.retry = true;
    if (no_subdomain)
        snprintf(g_r2.status.fix, sizeof g_r2.status.fix, "https://dash.cloudflare.com/%s/workers-and-pages",
                 c.account);
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (no_subdomain) log_line("r2: no workers.dev address: %s", text);
}

// Whether Cloudflare's answer is about the account having no workers.dev subdomain.
static bool r2_names_subdomain(const char *text)
{
    char low[400];
    i32 i = 0;
    for (; text[i] && i < (i32)sizeof low - 1; i++) low[i] = (char)tolower((u8)text[i]);
    low[i] = 0;
    return strstr(low, "subdomain") != 0;
}

static bool r2_address_why(u32 status, const char *resp, char *out, i32 cap);

// The name picked in setup's name window, refused: the setup carries on under the account's own name, and the name
// window asks again, as Options' Change link name with that name in it and why it couldn't be used, wherever it
// shows next; a toast says so too.
static void r2_pick_refused(u32 status, const char *resp, const char *want, const char *sub)
{
    log_line("r2: the name picked for the workers.dev subdomain was refused (%u)", status);
    AcquireSRWLockExclusive(&g_r2.lock);
    R2Address &a = g_r2.address;
    a.retry = r2_address_why(status, resp, a.why, sizeof a.why);
    a.state = R2_ADDR_FAILED;
    a.ask = a.change = true;
    a.pick = false;
    str_set(a.want, want);
    if (sub[0]) str_set(a.sub, sub);
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_post(R2_EV_QUIET, R2_QUIET_NAME_REFUSED);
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

// Reinstall Worker (setup with t.reinstall): the Worker goes up again over the old one, which keeps the Gate's
// counts. One without Worker API 1's migration tag (R2_WORKER_TAG) can't take the upload, so it is deleted first,
// its Gate with it (the new one lists the bucket), and its custom domains are put back after. A Worker of that name
// not bound to this bucket is the player's own and stays: the reinstall stops. False once the status says why.
struct R2Reinstall {
    bool deleted;
    i32  n;                          // custom domains the deleted Worker had
    char hosts[16][256], zones[16][72];
};
static bool r2_reinstall_clear(const R2Conf &c, const char *bearer, R2Reinstall *re)
{
    static char resp[1 << 17];
    char path[256], tag[64], ids[16][72];
    if (!r2_worker_tag(c, bearer, tag, sizeof tag)) {
        r2_set_status(R2_SETUP_FAILED, "Couldn't read your Workers: try again");
        return false;
    }
    if (!strcmp(tag, R2_WORKER_TAG)) return true;
    snprintf(path, sizeof path, "/accounts/%s/workers/scripts/%s/settings", c.account, R2_WORKER_NAME);
    u32 s = r2_cf("GET", path, bearer, 0, resp, sizeof resp);
    if (s == 404) return true;
    if (!r2_ok(s) || !r2_worker_ours(resp, c.bucket)) {
        r2_set_status(R2_SETUP_FAILED, r2_ok(s) ? "The Worker %s isn't bound to the bucket %s: it's left as it is"
                                                : "Couldn't read the Worker %s: try again", R2_WORKER_NAME, c.bucket);
        return false;
    }
    r2_set_status(R2_SETUP_BUSY, "Taking down the old clip pages' Worker...");
    re->n = r2_worker_domains(c, bearer, ids, re->hosts, 16, &s, resp, sizeof resp, re->zones);
    if (re->n < 0) {
        r2_set_status(R2_SETUP_FAILED, "Couldn't read the Worker's domains: try again");
        return false;
    }
    snprintf(path, sizeof path, "/accounts/%s/workers/scripts/%s?force=true", c.account, R2_WORKER_NAME);
    s = r2_cf("DELETE", path, bearer, 0, resp, sizeof resp);
    if (!r2_ok(s) && s != 404) {
        r2_set_status(R2_SETUP_FAILED, "Cloudflare didn't take down the old Worker (%u): try again", s);
        return false;
    }
    re->deleted = true;
    log_line("r2: reinstall: the Worker on tag \"%s\" is deleted, with %d custom domain%s to put back", tag, re->n,
             re->n == 1 ? "" : "s");
    return true;
}

// Puts the deleted Worker's custom domains (r2_reinstall_clear) back on the new one; one that won't go back is
// logged and named in the status.
static void r2_reinstall_domains(const R2Conf &c, const char *bearer, const R2Reinstall &re)
{
    char path[160], body[512], resp[2048];
    snprintf(path, sizeof path, "/accounts/%s/workers/domains", c.account);
    for (i32 i = 0; i < re.n; i++) {
        snprintf(body, sizeof body, "{\"hostname\":\"%s\",\"service\":\"%s\",\"zone_id\":\"%s\","
                 "\"environment\":\"production\"}", re.hosts[i], R2_WORKER_NAME, re.zones[i]);
        u32 s = r2_cf("PUT", path, bearer, body, resp, sizeof resp);
        if (r2_ok(s)) log_line("r2: reinstall: the domain %s is back on the Worker", re.hosts[i]);
        else {
            log_line("r2: reinstall: the domain %s didn't go back (%u)", re.hosts[i], s);
            r2_set_status(R2_SETUP_FAILED, "The Worker is back, but not on %s: add it again in Cloudflare",
                          re.hosts[i]);
        }
    }
}

static bool worker_release_installed();                                                     // workerupd.cpp
static bool worker_release_redeploy(const R2Conf &c, const char *bearer, char *why, i32 cap); // workerupd.cpp

// Gives the account its workers.dev subdomain when it has none, then puts the app's own Worker on it with the bucket's
// keys and turns on the Worker's address: Cloudflare takes no Worker on an account without a subdomain. Sets
// c->public_url; false once the status says what went wrong. `token` is the sign-in's access token: Rekodr's own
// can't change Workers. A refusal gets a few tries, each wait twice the last.
static bool r2_worker_setup(R2Conf *c, const char *token)
{
    static char resp[16384];
    char path[256], why[300] = "";
    R2WorkerPart parts[2];
    r2_set_status(R2_SETUP_BUSY, "Putting up the clip pages' Worker...");
    if (!r2_worker_bundled(parts)) {
        r2_set_status(R2_SETUP_FAILED, APP_NAME " is missing the clip pages' Worker: reinstall it");
        return false;
    }
    // While setup's name window is up, the name it picks is waited for, up to 15 minutes
    char want[64] = "";
    for (i64 until = now_us() + 15ll * 60 * 1000000; !g_r2.stop && now_us() < until; Sleep(250)) {
        AcquireSRWLockShared(&g_r2.lock);
        bool asking = g_r2.address.ask && g_r2.address.pick && !g_r2.address.want[0] && g_app.ui.setup_open;
        str_set(want, g_r2.address.want);
        ReleaseSRWLockShared(&g_r2.lock);
        if (!asking) break;
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.address.want[0] = 0;
    g_r2.address.pick = false;
    bool dropped = g_r2.address.dropped;
    g_r2.address.dropped = false;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (dropped) {
        log_line("r2: setup stopped: its name window was cancelled");
        r2_set_status(R2_SETUP_IDLE, "");
        return false;
    }
    const i32 TRIES = 4;
    char sub[64] = "";
    snprintf(path, sizeof path, "/accounts/%s/workers/subdomain", c->account);
    u32 s = 0;
    for (i32 i = 0, wait = 2000; i < TRIES && !g_r2.stop; i++, wait *= 2) {
        if (i && !wait_unless(&g_r2.stop, (u32)wait)) break;
        s = r2_cf("GET", path, token, 0, resp, sizeof resp);
        if (s != 401 && s != 403) break;
    }
    bool have = r2_ok(s) && json_path(resp, (i64)strlen(resp), "result.subdomain", sub, sizeof sub) && sub[0];
    if (have && want[0] && strcmp(want, sub)) { // the account's name, renamed to the one picked
        char got[64] = "";
        u32 r = r2_subdomain_put(c->account, token, want, resp, sizeof resp);
        if (r2_ok(r) && json_path(resp, (i64)strlen(resp), "result.subdomain", got, sizeof got) && got[0]) {
            str_set(sub, got);
            log_line("r2: renamed the workers.dev subdomain to the name picked");
        } else r2_pick_refused(r, resp, want, sub);
    }
    if (!have) {
        bool none = r2_ok(s) || s == 404; // Cloudflare said there's none, rather than refusing to say
        char name[64];
        if (want[0]) {
            s = r2_subdomain_put(c->account, token, want, resp, sizeof resp);
            if (!r2_ok(s) || !json_path(resp, (i64)strlen(resp), "result.subdomain", sub, sizeof sub) || !sub[0]) {
                r2_pick_refused(s, resp, want, "");
                sub[0] = 0;
            }
        }
        if (!sub[0]) {
            r2_new_subdomain(name);
            s = r2_subdomain_put(c->account, token, name, resp, sizeof resp);
        }
        if (!sub[0] &&
            (!r2_ok(s) || !json_path(resp, (i64)strlen(resp), "result.subdomain", sub, sizeof sub) || !sub[0])) {
            char msg[200] = "";
            if (s) r2_cf_error(resp, msg, sizeof msg);
            if (!s) r2_set_status(R2_SETUP_FAILED, "Couldn't reach Cloudflare");
            else r2_worker_failed(*c, none || r2_names_subdomain(msg), "Couldn't make the account's workers.dev "
                                  "address: Cloudflare answered %u%s%s", s, msg[0] ? ": " : "", msg);
            return false;
        }
        log_line("r2: made the workers.dev subdomain");
    }
    bool ok = false;
    for (i32 i = 0, wait = 2000; i < TRIES && !g_r2.stop; i++, wait *= 2) {
        if (i && !wait_unless(&g_r2.stop, (u32)wait)) break;
        ok = r2_worker_deploy(*c, token, parts, 2, true, why, sizeof why);
        if (ok || r2_names_subdomain(why) || (!strstr(why, " 401") && !strstr(why, " 403"))) break;
    }
    if (!ok) {
        r2_worker_failed(*c, r2_names_subdomain(why), "Couldn't put up the clip pages' Worker: %s", why);
        return false;
    }
    r2_worker_mark(*c, parts, 2);
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.wjobs &= (u8)~(R2_WJ_APP | R2_WJ_RECOUNT); // the app's own Worker is up, counting for the plan as it is
    ReleaseSRWLockExclusive(&g_r2.lock);
    // For the address window: the subdomain, and the account's other Workers it also names
    i32 others = -1, cap = 1 << 20;
    char *list = (char *)malloc((size_t)cap);
    snprintf(path, sizeof path, "/accounts/%s/workers/scripts", c->account);
    if (list && r2_ok(r2_cf("GET", path, token, 0, list, cap))) others = r2_parse_other_workers(list);
    free(list);
    AcquireSRWLockExclusive(&g_r2.lock);
    str_set(g_r2.address.sub, sub);
    g_r2.address.others = others;
    ReleaseSRWLockExclusive(&g_r2.lock);
    snprintf(path, sizeof path, "/accounts/%s/workers/scripts/%s/subdomain", c->account, R2_WORKER_NAME);
    s = r2_cf("POST", path, token, "{\"enabled\":true,\"previews_enabled\":false}", resp, sizeof resp);
    if (!r2_ok(s)) {
        r2_cf_fail(s, resp, "turning on the Worker's address");
        return false;
    }
    snprintf(c->public_url, sizeof c->public_url, "https://%s.%s.workers.dev", R2_WORKER_NAME, sub);
    return true;
}

// Deletes the sign-in's account's API tokens named `name`, but `keep` (an id); false when they couldn't be listed or
// one wouldn't go, with what Cloudflare answered in the log.
static bool r2_drop_tokens(const char *bearer, const char *name, const char *keep)
{
    static char resp[1 << 18];
    char path[128], ans[2048];
    u32 s = r2_cf("GET", "/user/tokens?per_page=100", bearer, 0, resp, sizeof resp);
    if (!r2_ok(s)) return false;
    i64 len = (i64)strlen(resp);
    bool all = true;
    for (i32 i = 0; i < 100; i++) {
        char p[48], id[72], n[128];
        snprintf(p, sizeof p, "result[%d].id", i);
        if (!json_path(resp, len, p, id, sizeof id)) break;
        snprintf(p, sizeof p, "result[%d].name", i);
        if (!json_path(resp, len, p, n, sizeof n) || strcmp(n, name) || !strcmp(id, keep)) continue;
        snprintf(path, sizeof path, "/user/tokens/%s", id);
        s = r2_cf("DELETE", path, bearer, 0, ans, sizeof ans);
        if (!r2_ok(s) && s != 404) all = false;
    }
    return all;
}

// The steps before the probe: the account, the bucket kept private, the bucket's own token and the clip pages'
// Worker. Fills `c` (with its secret) and `token`; false once the status says what went wrong, with `refused` when
// Cloudflare wouldn't make the bucket's token.
static bool r2_setup_steps(const R2Task &t, const char *bearer, R2Conf *c, char *token, i32 token_cap, bool *fresh,
                           bool *refused, bool *made)
{
    static char resp[1 << 18];
    char path[256], body[1024];
    *fresh = *refused = *made = false;
    r2_set_status(R2_SETUP_BUSY, "Checking your account...");
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.retry = false;
    ReleaseSRWLockExclusive(&g_r2.lock);
    u32 s = r2_cf("GET", "/accounts?per_page=50", bearer, 0, resp, sizeof resp);
    char ids[8][40], names[8][128];
    i32 n = r2_ok(s) ? r2_parse_accounts(resp, ids, names, 8) : 0;
    if (!n) {
        if (r2_ok(s)) r2_set_status(R2_SETUP_FAILED, "The sign-in can't see any Cloudflare account");
        else r2_cf_fail(s, resp, "the sign-in");
        return false;
    }
    i32 pick = 0; // the account set up before, else the first
    for (i32 i = 0; i < n; i++)
        if (!strcmp(ids[i], t.conf.account)) pick = i;
    if (n > 1) log_line("r2: the sign-in reaches %d accounts; using %s", n, names[pick]);
    str_set(c->account, ids[pick]);
    r2_set_who(names[pick], ids[pick]);

    str_set(c->bucket, t.conf.bucket);
    if (!r2_bucket_name_ok(c->bucket)) {
        r2_set_status(R2_SETUP_FAILED, "%s can't be a bucket name: use 3 to 63 lower-case letters, digits and hyphens",
                      c->bucket);
        return false;
    }
    r2_set_status(R2_SETUP_BUSY, "Finding the bucket %s...", c->bucket);
    snprintf(path, sizeof path, "/accounts/%s/r2/buckets/%s", c->account, c->bucket);
    s = r2_cf("GET", path, bearer, 0, resp, sizeof resp);
    if (r2_ok(s) && r2_names_ia(resp)) {
        r2_set_status(R2_SETUP_FAILED, "The bucket %s stores as Infrequent Access, which has no free tier: pick another",
                      c->bucket);
        return false;
    }
    *made = r2_ok(s) && r2_made_here(c->account, c->bucket);
    char why[200];
    bool none = !r2_ok(s) && (s == 404 || r2_cf_error(resp, why, sizeof why) == CF_NO_SUCH_BUCKET);
    if (!r2_ok(s) && !none) {
        r2_cf_fail(s, resp, "reading the bucket");
        return false;
    }

    // R2 is on: setup's Sharing page asks for the links' name now (r2_address_popup), with the account's name in the
    // box when it has one, and goes into the app once it's picked; the rest goes on in the background and the Worker
    // step waits for the name
    char sub[64] = "";
    snprintf(path, sizeof path, "/accounts/%s/workers/subdomain", c->account);
    if (g_app.ui.setup_open && r2_ok(r2_cf("GET", path, bearer, 0, resp, sizeof resp)))
        json_path(resp, (i64)strlen(resp), "result.subdomain", sub, sizeof sub);
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.status.r2_on = true;
    if (g_app.ui.setup_open && !g_r2.background) {
        R2Address &a = g_r2.address;
        str_set(a.sub, sub);
        a.ask = a.pick = true;
        a.change = a.picked = a.dropped = false;
        a.want[0] = 0;
        a.state = R2_ADDR_IDLE;
        a.others = -1;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_post(R2_EV_STATUS, R2_SETUP_BUSY);

    if (none) {
        r2_set_status(R2_SETUP_BUSY, "Making the bucket %s...", c->bucket);
        snprintf(path, sizeof path, "/accounts/%s/r2/buckets", c->account);
        snprintf(body, sizeof body, "{\"name\":\"%s\",\"storageClass\":\"Standard\"}", c->bucket);
        s = r2_cf("POST", path, bearer, body, resp, sizeof resp);
        if (!r2_ok(s) && r2_cf_error(resp, why, sizeof why) != CF_BUCKET_EXISTS) {
            r2_cf_fail(s, resp, "making the bucket");
            return false;
        }
        *made = r2_ok(s);
        if (*made) {
            log_line("r2: made the bucket %s", c->bucket);
            r2_made_set(c->account, c->bucket);
        }
    }

    // The bucket's rules: setup stops when they can't be read, as one could move files to Infrequent Access.
    // Unfinished uploads are aborted after a day (R2_LIFECYCLE), unless the player has rules of their own on it.
    snprintf(path, sizeof path, "/accounts/%s/r2/buckets/%s/lifecycle", c->account, c->bucket);
    s = r2_cf("GET", path, bearer, 0, resp, sizeof resp);
    if (!r2_ok(s)) {
        r2_cf_fail(s, resp, "reading the bucket's rules");
        return false;
    }
    if (r2_names_ia(resp)) {
        r2_set_status(R2_SETUP_FAILED, "The bucket %s has a rule that moves files to Infrequent Access, which has no "
                      "free tier: remove it or pick another", c->bucket);
        return false;
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.ia = false;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (r2_lifecycle_put(resp)) {
        s = r2_cf("PUT", path, bearer, R2_LIFECYCLE, resp, sizeof resp);
        if (!r2_ok(s)) log_line("r2: couldn't set the bucket's rule for unfinished uploads (%u)", s);
    }

    // The bucket stays private: its files are only reached through the Worker
    snprintf(path, sizeof path, "/accounts/%s/r2/buckets/%s/domains/managed", c->account, c->bucket);
    s = r2_cf("PUT", path, bearer, "{\"enabled\":false}", resp, sizeof resp);
    if (!r2_ok(s)) {
        r2_cf_fail(s, resp, "turning off the bucket's r2.dev address");
        return false;
    }

    // The Worker's cron token, made new at each setup (the one before goes): it reads the account's analytics and
    // billing, no more, and goes to the Worker as a secret (r2_worker_watch), never kept here.
    r2_set_status(R2_SETUP_BUSY, "Making " APP_NAME "'s keys...");
    if (t.conf.access[0]) {
        snprintf(path, sizeof path, "/user/tokens/%s", t.conf.access);
        r2_cf("DELETE", path, bearer, 0, resp, sizeof resp);
    }
    char own_name[128];
    snprintf(own_name, sizeof own_name, APP_NAME " (%s)", c->bucket);
    r2_drop_tokens(bearer, own_name, "");
    char token_id[72] = "", acct[COUNT(CF_PERM_ACCOUNT)][40];
    s = r2_cf("GET", "/user/tokens/permission_groups", bearer, 0, resp, sizeof resp);
    for (i32 i = 0; i < (i32)COUNT(CF_PERM_ACCOUNT); i++)
        if (!r2_ok(s) || !r2_parse_perm_group(resp, CF_PERM_ACCOUNT[i].name, acct[i], sizeof acct[i]))
            str_set(acct[i], CF_PERM_ACCOUNT[i].id);
    r2_token_body(body, sizeof body, c->account, c->bucket, acct);
    s = r2_cf("POST", "/user/tokens", bearer, body, resp, sizeof resp);
    if (!r2_ok(s) || !r2_parse_new_token(resp, token_id, sizeof token_id, token, token_cap)) {
        char msg[200];
        r2_cf_error(resp, msg, sizeof msg);
        SecureZeroMemory(resp, sizeof resp);
        *refused = true;
        if (s == 401 || s == 403) r2_set_status(R2_SETUP_NO_TOKEN_SCOPE, R2_NEED_TOKENS_WRITE);
        else
            r2_set_status(R2_SETUP_FAILED, "Cloudflare didn't let " APP_NAME " make its key%s%s", msg[0] ? ": " : "",
                          msg);
        return false;
    }
    SecureZeroMemory(resp, sizeof resp);
    *fresh = true;
    str_set(c->access, token_id);
    r2_key_renew();
    r2_cred_tidy();
    R2Reinstall re = {};
    if (t.reinstall && !r2_reinstall_clear(*c, bearer, &re)) return false;
    bool ok = r2_worker_setup(c, bearer);
    char rwhy[300];
    if (ok && t.reinstall && worker_release_installed() && !worker_release_redeploy(*c, bearer, rwhy, sizeof rwhy))
        log_line("r2: the installed release didn't go up again (%s), so this copy's Worker stays", rwhy);
    if (ok && !r2_worker_watch(*c, bearer, token)) {
        r2_set_status(R2_SETUP_FAILED, "Couldn't give the clip pages their usage watch: try again");
        ok = false;
    }
    if (ok && re.deleted) r2_reinstall_domains(*c, bearer, re);
    return ok;
}

static volatile LONG g_r2_off_checking; // an R2 check (r2_run_r2_check) is queued or running
enum { R2_OFF_CHECK_S = 5 };              // seconds between R2 checks while setup's Sharing page shows R2 off
static struct { i32 frame; i64 last_us; bool focused; } g_r2_off_watch; // the last frame that watched (r2_off_watch)
static void r2_off_poll(i64 now);
static void r2_warm_poll(i64 now, bool resume);

// Revokes a sign-in: the bucket's token Rekodr made (`token_id`), then the refresh token.
static void r2_revoke(const char *refresh, const char *token_id)
{
    char bearer[2048] = "";
    static R2OAuth o;
    if (g_r2.access[0] && now_us() < g_r2.access_until_us) str_set(bearer, g_r2.access);
    else if (refresh[0] && r2_oauth_refresh(refresh, &o)) {
        str_set(bearer, o.access);
        refresh = o.refresh[0] ? o.refresh : refresh;
    }
    char path[128], resp[4096];
    if (bearer[0] && token_id[0]) {
        snprintf(path, sizeof path, "/user/tokens/%s", token_id);
        u32 s = r2_cf("DELETE", path, bearer, 0, resp, sizeof resp);
        if (!r2_ok(s)) log_line("r2: couldn't delete the bucket's token (%u)", s);
    }
    if (refresh[0]) {
        static char form[2048], enc[1536];
        r2_uri_encode(refresh, enc, sizeof enc);
        snprintf(form, sizeof form, "token=%s&token_type_hint=refresh_token&client_id=%s", enc, CF_OAUTH_CLIENT_ID);
        u32 s = r2_oauth_post("revoke", form, resp, sizeof resp);
        if (!r2_ok(s)) log_line("r2: couldn't revoke the sign-in (%u)", s);
        SecureZeroMemory(form, sizeof form);
        SecureZeroMemory(enc, sizeof enc);
    }
    SecureZeroMemory(bearer, sizeof bearer);
    SecureZeroMemory(&o, sizeof o);
    SecureZeroMemory(g_r2.access, sizeof g_r2.access);
    g_r2.access_until_us = 0;
}

// Reads whether the bucket stores or moves files as Infrequent Access (r2_ia_from) with `bearer`, and keeps a known
// answer in g_r2.ia: links stop while it does and go again once it doesn't. The player can change either in
// Cloudflare at any time, so it's read at setup (there by r2_names_ia), with the daily billing read and before each
// upload.
static i32 r2_bucket_ia(const R2Conf &c, const char *bearer)
{
    static char bucket[8192], rules[1 << 15];
    char path[200];
    snprintf(path, sizeof path, "/accounts/%s/r2/buckets/%s", c.account, c.bucket);
    u32 bs = r2_cf("GET", path, bearer, 0, bucket, sizeof bucket);
    snprintf(path, sizeof path, "/accounts/%s/r2/buckets/%s/lifecycle", c.account, c.bucket);
    u32 rs = r2_cf("GET", path, bearer, 0, rules, sizeof rules);
    i32 ia = r2_ia_from(bs, bucket, rs, rules);
    if (ia < 0) {
        log_line("r2: couldn't read the bucket's storage class and rules (%u, %u)", bs, rs);
        return ia;
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    bool was = g_r2.ia;
    g_r2.ia = ia == 1;
    if (was != g_r2.ia) g_r2.gen++;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (was != (ia == 1)) {
        log_line("r2: the bucket %s %s Infrequent Access: links %s", c.bucket,
                 ia == 1 ? "stores or moves files as" : "doesn't use", ia == 1 ? "stop" : "go");
        r2_post(R2_EV_USAGE, 0);
    }
    return ia;
}

// Before an upload: the bucket read again for Infrequent Access (r2_bucket_ia) with the sign-in, which can read its
// settings where the bucket's own token can't. False, with why in `err`, when it does or the sign-in couldn't read
// it. Without a sign-in nothing is read here; the billing stop still holds.
static bool r2_upload_class_ok(const R2Conf &c, char *err, i32 cap)
{
    char bearer[2048];
    if (!r2_signed_in() || !r2_oauth_access(bearer, sizeof bearer)) return true;
    i32 ia = r2_bucket_ia(c, bearer);
    SecureZeroMemory(bearer, sizeof bearer);
    if (ia == 1) snprintf(err, cap, "%s", R2_IA_STOP);
    else if (ia < 0) snprintf(err, cap, "Couldn't check your bucket's storage class: try again");
    return ia == 0;
}

// A token for the account's alerts alone (CF_PERM_ALERT), made with the sign-in's `bearer` for one step and
// deleted after it (r2_alert_token_drop): Rekodr's own token can't change alerts. False when Cloudflare didn't make
// it, with its answer in the log.
static bool r2_alert_token(const char *bearer, const char *account, char id[72], char *token, i32 cap)
{
    static char resp[1 << 18];
    char body[1024], perm[COUNT(CF_PERM_ALERT)][40];
    u32 s = r2_cf("GET", "/user/tokens/permission_groups", bearer, 0, resp, sizeof resp);
    for (i32 i = 0; i < (i32)COUNT(CF_PERM_ALERT); i++)
        if (!r2_ok(s) || !r2_parse_perm_group(resp, CF_PERM_ALERT[i].name, perm[i], sizeof perm[i]))
            str_set(perm[i], CF_PERM_ALERT[i].id);
    r2_alert_token_body(body, sizeof body, account, perm);
    s = r2_cf("POST", "/user/tokens", bearer, body, resp, sizeof resp);
    bool ok = r2_ok(s) && r2_parse_new_token(resp, id, 72, token, cap);
    SecureZeroMemory(resp, sizeof resp);
    if (!ok) log_line("r2: Cloudflare didn't make the token for the budget alert (%u)", s);
    return ok;
}

static void r2_alert_token_drop(const char *bearer, const char *id)
{
    char path[128], resp[2048];
    snprintf(path, sizeof path, "/user/tokens/%s", id);
    u32 s = r2_cf("DELETE", path, bearer, 0, resp, sizeof resp);
    if (!r2_ok(s) && s != 404) log_line("r2: couldn't delete the token for the budget alert (%u)", s);
}

// Sets the account's budget alert, unless it's there, with a token made for it (r2_alert_token): Cloudflare emails
// the account's billing address if any charge appears. It stops nothing.
static void r2_budget_alert(const char *account, const char *bearer)
{
    static char resp[1 << 17];
    char path[160], email[256] = "", body[1024], id[72], token[256];
    if (!r2_alert_token(bearer, account, id, token, sizeof token)) return;
    snprintf(path, sizeof path, "/accounts/%s/alerting/v3/policies", account);
    u32 s = 0;
    for (i32 i = 0, wait = 2000; i < 4 && !g_r2.stop; i++, wait *= 2) { // a token just made can take a moment
        if (i && !wait_unless(&g_r2.stop, (u32)wait)) break;
        s = r2_cf("GET", path, token, 0, resp, sizeof resp);
        if (s != 401 && s != 403) break;
    }
    if (r2_ok(s) && r2_has_alert(resp)) {
        r2_alert_token_drop(bearer, id);
        SecureZeroMemory(token, sizeof token);
        return;
    }
    if (!r2_ok(s)) log_line("r2: couldn't list the account's alerts (%u)", s);
    else {
        snprintf(path, sizeof path, "/accounts/%s/billing/profile", account);
        s = r2_cf("GET", path, token, 0, resp, sizeof resp);
        if (!r2_ok(s) || !json_path(resp, (i64)strlen(resp), "result.billing_email", email, sizeof email) ||
            !email[0])
            log_line("r2: no billing email for the budget alert (%u)", s);
        else {
            r2_alert_body(body, sizeof body, email);
            SecureZeroMemory(email, sizeof email);
            snprintf(path, sizeof path, "/accounts/%s/alerting/v3/policies", account);
            s = r2_cf("POST", path, token, body, resp, sizeof resp);
            SecureZeroMemory(body, sizeof body);
            char msg[200] = "";
            if (!r2_ok(s)) r2_cf_error(resp, msg, sizeof msg);
            log_line(r2_ok(s) ? "r2: budget alert set" : "r2: couldn't set the budget alert (%u): %s", s, msg);
        }
    }
    r2_alert_token_drop(bearer, id);
    SecureZeroMemory(token, sizeof token);
}

// Setup, then the probe. When Cloudflare won't make the bucket's token, the sign-in is no use and is revoked. A
// bucket Rekodr made (r2_made_here) gets R2_MARKER_KEY after the probe, whatever the probe found.
static void r2_run_setup(const R2Task &t, const char *bearer)
{
    static R2Conf c;
    char token[256] = "";
    bool fresh = false, refused = false, made = false;
    c = {};
    if (r2_setup_steps(t, bearer, &c, token, sizeof token, &fresh, &refused, &made)) {
        AcquireSRWLockExclusive(&g_r2.lock);
        g_r2.found = c;
        SecureZeroMemory(g_r2.found.secret, sizeof g_r2.found.secret);
        ReleaseSRWLockExclusive(&g_r2.lock);
        r2_post(R2_EV_SETUP, 0);
        if (t.alert) r2_budget_alert(c.account, bearer);
        r2_set_status(R2_SETUP_BUSY, "Testing...");
        r2_run_probe(c, fresh);
        if (made) r2_mark_bucket(c);
    } else if (r2_status().state == R2_SETUP_R2_OFF) {
        AcquireSRWLockExclusive(&g_r2.lock);
        g_r2.r2_off_alert = t.alert;
        ReleaseSRWLockExclusive(&g_r2.lock);
    } else if (refused) {
        char refresh[1024];
        if (r2_token_get(refresh, sizeof refresh)) r2_revoke(refresh, "");
        r2_token_store("");
        SecureZeroMemory(refresh, sizeof refresh);
    }
    SecureZeroMemory(token, sizeof token);
    SecureZeroMemory(&c, sizeof c);
}

// How a sign-in's setup ends: in toasts when it ran in the background (`quiet`, or setup's Sharing page moved on
// without it: r2_setup_background), else the address window (r2_address_popup) when it worked.
static void r2_setup_end(bool quiet)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    quiet = quiet || g_r2.background;
    g_r2.background = false;
    g_r2.address.dropped = false;
    ReleaseSRWLockExclusive(&g_r2.lock);
    R2SetupState now = r2_status().state;
    bool ok = now == R2_SETUP_OK;
    if (now == R2_SETUP_STARTING) return; // its check says when it's ready (r2_run_warm)
    if (quiet) {
        r2_post(R2_EV_QUIET, ok ? R2_QUIET_DONE : R2_QUIET_FAILED);
        return;
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    if (!ok) {
        if (g_r2.address.pick) g_r2.address.ask = g_r2.address.pick = false; // the page says what went wrong
        ReleaseSRWLockExclusive(&g_r2.lock);
        r2_post(R2_EV_STATUS, 0);
        return;
    }
    if (g_r2.address.state != R2_ADDR_FAILED) { // a picked name refused asks again (r2_pick_refused)
        g_r2.address.ask = g_r2.address.sub[0] != 0;
        g_r2.address.change = g_r2.address.pick = false;
        g_r2.address.state = R2_ADDR_IDLE;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_post(R2_EV_STATUS, 0);
}

// Setup's Sharing page moves on while a sign-in's setup it started is past R2 (R2Status.r2_on): the rest goes on in
// the background and ends in toasts. False when that setup has ended already, so the page shows how.
static bool r2_setup_background()
{
    AcquireSRWLockExclusive(&g_r2.lock);
    bool busy = g_r2.status.state == R2_SETUP_BUSY && g_r2.status.r2_on;
    if (busy) g_r2.background = true;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (busy) r2_post(R2_EV_QUIET, R2_QUIET_START);
    return busy;
}

// Whether R2 is on yet: the account's buckets, one at most, with the sign-in's access token. Once that answers, the
// sign-in carries on (r2_run_setup) from "R2 is on"; while R2 is still off nothing changes. The quiet check
// (r2_quiet_check) finds the account first when this run of Rekodr hasn't, and finding R2 off only sets the status;
// it also sets up once more after a failed Worker step (g_r2.retry). Its setup says what it did in toasts
// (R2_EV_QUIET) and never opens the address window.
static void r2_run_r2_check(const R2Task &t)
{
    static char bearer[2048], resp[8192];
    R2Status st = r2_status();
    u32 s = 0;
    AcquireSRWLockShared(&g_r2.lock);
    bool retry = t.quiet && st.state == R2_SETUP_FAILED && g_r2.retry;
    ReleaseSRWLockShared(&g_r2.lock);
    bool off = st.state == R2_SETUP_R2_OFF, fresh = t.quiet && (st.state == R2_SETUP_IDLE || off || retry);
    if ((off || fresh) && r2_oauth_access(bearer, sizeof bearer)) {
        char account[40];
        str_set(account, st.account);
        if (!account[0] && t.quiet) {
            static char list[1 << 16];
            char ids[8][40], names[8][128];
            u32 a = r2_cf("GET", "/accounts?per_page=50", bearer, 0, list, sizeof list);
            if (r2_ok(a) && r2_parse_accounts(list, ids, names, 8)) {
                str_set(account, ids[0]);
                r2_set_who(names[0], ids[0]);
            }
        }
        if (account[0]) {
            char path[160];
            snprintf(path, sizeof path, "/accounts/%s/r2/buckets?per_page=1", account);
            s = r2_cf("GET", path, bearer, 0, resp, sizeof resp);
        }
    }
    R2SetupState now = r2_status().state;
    bool again = now == R2_SETUP_IDLE || (retry && now == R2_SETUP_FAILED);
    if (r2_ok(s) && (now == R2_SETUP_R2_OFF || (fresh && again))) {
        log_line("r2: R2 is on now");
        if (t.quiet) r2_post(R2_EV_QUIET, R2_QUIET_START);
        r2_set_status(R2_SETUP_BUSY, "R2 is on");
        r2_run_setup(t, bearer);
        r2_setup_end(t.quiet);
    } else if (s && !r2_ok(s)) {
        char msg[200];
        if (r2_cf_error(resp, msg, sizeof msg) != CF_R2_OFF) DEV_LOG("r2: R2 check: %u %s", s, msg);
        else if (fresh && now != R2_SETUP_R2_OFF)
            r2_set_status(R2_SETUP_R2_OFF, "R2 isn't activated on your account yet");
    }
    SecureZeroMemory(bearer, sizeof bearer);
    InterlockedExchange(&g_r2_off_checking, 0);
}

// A STARTING setup's probe again (r2_warm_later): once the Worker answers, the ready toast; a wrong answer is the
// failure toast.
static void r2_run_warm(const R2Task &t)
{
    if (r2_status().state == R2_SETUP_STARTING) {
        r2_run_probe(t.conf, false);
        R2SetupState now = r2_status().state;
        if (now == R2_SETUP_OK) r2_post(R2_EV_QUIET, R2_QUIET_DONE);
        else if (now == R2_SETUP_FAILED) r2_post(R2_EV_QUIET, R2_QUIET_FAILED);
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.warm.running = false;
    ReleaseSRWLockExclusive(&g_r2.lock);
}

static void r2_run_wjobs(const R2Task &t, const char *bearer); // tasks.cpp
static void r2_wjob_failed(const char *why);                   // tasks.cpp

static bool r2_subdomain_valid(const char *s);

// The join sign-in: with `access`, a token that reads account settings alone, finds Rekodr's Worker on the
// account's workers.dev address and joins it (/_join), then tests as setup does. Nothing in the account changes.
// False when no account the sign-in reaches has a Worker of Rekodr's to join, or the token can't read where it is:
// a full sign-in sets up then.
static bool r2_join_signin(const R2Task &t, const char *access)
{
    static char resp[1 << 16];
    r2_set_status(R2_SETUP_BUSY, "Checking your account...");
    u32 s = r2_cf("GET", "/accounts?per_page=50", access, 0, resp, sizeof resp);
    char ids[8][40], names[8][128];
    i32 n = r2_ok(s) ? r2_parse_accounts(resp, ids, names, 8) : 0;
    i32 order[8], m = 0; // the account set up before goes first
    for (i32 i = 0; i < n; i++)
        if (!strcmp(ids[i], t.conf.account)) order[m++] = i;
    for (i32 i = 0; i < n; i++)
        if (strcmp(ids[i], t.conf.account)) order[m++] = i;
    for (i32 k = 0; k < m; k++) {
        i32 i = order[k];
        char path[160], sub[64] = "";
        snprintf(path, sizeof path, "/accounts/%s/workers/subdomain", ids[i]);
        s = r2_cf("GET", path, access, 0, resp, sizeof resp);
        if (!r2_ok(s) || !json_path(resp, (i64)strlen(resp), "result.subdomain", sub, sizeof sub) ||
            !r2_subdomain_valid(sub))
            continue;
        static R2Conf c;
        c = {};
        str_set(c.account, ids[i]);
        snprintf(c.public_url, sizeof c.public_url, "https://%s.%s.workers.dev", R2_WORKER_NAME, sub);
        r2_key_renew();
        s = r2_join(&c, access);
        if (s == 200 && c.bucket[0]) {
            r2_set_who(names[i], ids[i]);
            AcquireSRWLockExclusive(&g_r2.lock);
            g_r2.found = c;
            SecureZeroMemory(g_r2.found.secret, sizeof g_r2.found.secret);
            ReleaseSRWLockExclusive(&g_r2.lock);
            r2_post(R2_EV_SETUP, 0);
            r2_set_status(R2_SETUP_BUSY, "Testing...");
            r2_run_probe(c, false);
            SecureZeroMemory(&c, sizeof c);
            return true;
        }
        SecureZeroMemory(&c, sizeof c);
        if (s == 426) {
            r2_set_status(R2_SETUP_FAILED, R2_UPDATE);
            return true;
        }
        if (s == 507) {
            r2_set_status(R2_SETUP_FAILED, "This account has %d PCs sharing already: drop one in Options > "
                          "Integrations > Cloudflare on another PC", R2_PCS_MAX);
            return true;
        }
    }
    log_line("r2: no Worker to join (%d accounts); signing in to set up", n);
    return false;
}

// Ends a sign-in made for one errand: its access token revoked at Cloudflare.
static void r2_oauth_end(const char *access)
{
    static char form[3072], enc[2560];
    char resp[2048];
    r2_uri_encode(access, enc, sizeof enc);
    snprintf(form, sizeof form, "token=%s&token_type_hint=access_token&client_id=%s", enc, CF_OAUTH_CLIENT_ID);
    u32 s = r2_oauth_post("revoke", form, resp, sizeof resp);
    if (!r2_ok(s)) log_line("r2: couldn't end the sign-in (%u)", s);
    SecureZeroMemory(form, sizeof form);
    SecureZeroMemory(enc, sizeof enc);
}

// Trades the browser's code for the sign-in's tokens, then sets up; or for the Worker's changes (t.wjobs), makes
// them (r2_run_wjobs) and ends the sign-in.
static void r2_run_signin(const R2Task &t)
{
    if (!t.wjobs) r2_set_status(R2_SETUP_BUSY, "Signing in...");
    static char form[3072], code[1536], redirect[128], resp[16384];
    static R2OAuth o;
    r2_uri_encode(t.code, code, sizeof code);
    r2_uri_encode(CF_OAUTH_REDIRECT, redirect, sizeof redirect);
    snprintf(form, sizeof form,
             "grant_type=authorization_code&code=%s&redirect_uri=%s&client_id=%s&code_verifier=%s", code, redirect,
             CF_OAUTH_CLIENT_ID, t.verifier);
    u32 s = r2_oauth_post("token", form, resp, sizeof resp);
    bool ok = r2_parse_oauth(resp, &o) && r2_ok(s);
    SecureZeroMemory(form, sizeof form);
    SecureZeroMemory(code, sizeof code);
    SecureZeroMemory(resp, sizeof resp);
    if (!ok && t.wjobs) {
        char why[300];
        if (!s) snprintf(why, sizeof why, "Couldn't reach Cloudflare");
        else snprintf(why, sizeof why, "Cloudflare didn't finish the sign-in%s%s", o.error[0] ? ": " : "", o.error);
        r2_wjob_failed(why);
    } else if (t.wjobs) {
        r2_run_wjobs(t, o.access);
        r2_oauth_end(o.access);
    } else if (ok && t.join) {
        bool joined = r2_join_signin(t, o.access);
        r2_oauth_end(o.access);
        if (joined) r2_setup_end(false);
        else {
            r2_set_status(R2_SETUP_BUSY, "Cloudflare asks once more, to set up sharing...");
            r2_post(R2_EV_SIGNIN, t.alert ? 1 : 0);
        }
    } else if (!ok) {
        if (!s) r2_set_status(R2_SETUP_FAILED, "Couldn't reach Cloudflare");
        else r2_set_status(R2_SETUP_FAILED, "Cloudflare didn't finish the sign-in%s%s", o.error[0] ? ": " : "",
                           o.error);
    } else if (o.scope[0] && !r2_scope_has(o.scope, "user-api-tokens.write")) {
        log_line("r2: the sign-in came without user-api-tokens.write (%s)", o.scope);
        r2_set_status(R2_SETUP_NO_TOKEN_SCOPE, R2_NEED_TOKENS_WRITE);
    } else {
        if (!o.refresh[0]) log_line("r2: the sign-in came without a refresh token");
        r2_oauth_keep(o);
        R2Task setup = t;
        setup.oauth = true;
        r2_run_setup(setup, o.access);
        SecureZeroMemory(&setup, sizeof setup);
        r2_setup_end(false);
    }
    SecureZeroMemory(&o, sizeof o);
}

// Cloudflare's answer to a refused new subdomain, in plain words for the player; Cloudflare's own words go to the log.
// False for a taken name.
static bool r2_address_why(u32 status, const char *resp, char *out, i32 cap)
{
    char msg[200], low[200];
    i32 code = r2_cf_error(resp, msg, sizeof msg), i = 0;
    for (; msg[i] && i < (i32)sizeof low - 1; i++) low[i] = (char)tolower((u8)msg[i]);
    low[i] = 0;
    if (status) log_line("r2: Cloudflare refused the new subdomain (%u, code %d): %s", status, code, msg);
    // A name someone has is code 10031 (as wrangler reads it); a 409 alone is a move refused, not a taken name
    bool taken = status && (code == 10031 || strstr(low, "taken") || strstr(low, "not available") ||
                            strstr(low, "unavailable") || strstr(low, "in use"));
    snprintf(out, cap, "%s", !status ? "Couldn't reach Cloudflare. Try again."
                             : taken ? "That name is taken. Try another."
                                     : "Couldn't save the name. Try again.");
    return !taken;
}

// Renames the account's workers.dev subdomain to t.key with t.token, the sign-in's access token, then turns the
// Worker's address on again under it.
static void r2_run_address(const R2Task &t)
{
    static char resp[16384];
    char path[160], sub[64] = "";
    u32 s = r2_subdomain_put(t.conf.account, t.token, t.key, resp, sizeof resp);
    bool ok = r2_ok(s) && json_path(resp, (i64)strlen(resp), "result.subdomain", sub, sizeof sub) && sub[0];
    if (ok) {
        snprintf(path, sizeof path, "/accounts/%s/workers/scripts/%s/subdomain", t.conf.account, R2_WORKER_NAME);
        u32 on = r2_cf("POST", path, t.token, "{\"enabled\":true,\"previews_enabled\":false}", resp, sizeof resp);
        if (!r2_ok(on)) log_line("r2: couldn't turn the Worker's address on under the new name (%u)", on);
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    R2Address &a = g_r2.address;
    if (ok) {
        str_set(a.sub, sub);
        a.state = R2_ADDR_IDLE;
        a.why[0] = a.want[0] = 0;
        a.ask = false;
    } else {
        a.state = R2_ADDR_FAILED;
        a.retry = r2_address_why(s, resp, a.why, sizeof a.why);
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (ok) log_line("r2: the workers.dev subdomain is now %s", sub);
    else log_line("r2: couldn't rename the workers.dev subdomain (%u)", s);
    r2_post(ok ? R2_EV_ADDRESS : R2_EV_STATUS, 0);
}
