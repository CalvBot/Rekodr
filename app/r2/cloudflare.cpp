// Links, included by rekodr.cpp after r2.cpp, which says how they work.

// ---------------------------------------------------------------------------------------------------------------
// Cloudflare's API (api.cloudflare.com) and sign-in (dash.cloudflare.com)

// Sign in with Cloudflare: an OAuth public client with PKCE (S256), answered on a fixed loopback port. The
// redirect address and scopes are the ones the client is registered with (Account Settings Read, Workers R2 Storage
// Write, Account Analytics Read, API Tokens Write, Workers Scripts Edit). The bucket's own token is a user API token,
// made with user-api-tokens.write; it deploys the clip pages' Worker, which the grant allows with
// workers-scripts.edit.
static const char CF_OAUTH_CLIENT_ID[] = "0e0024986eb482790af86a04235cebbd";
enum { CF_OAUTH_PORT = 8977 };
static const char CF_OAUTH_REDIRECT[] = "http://127.0.0.1:8977/oauth/callback";
static const char CF_OAUTH_SCOPES[] =
    "account-settings.read workers-r2.write account-analytics.read user-api-tokens.write workers-scripts.edit";
// A first sign-in asks for this one alone: it joins the account's Worker when Rekodr is there already (r2_join_signin)
// and changes nothing in the account. The full scopes set up when it can't.
static const char CF_OAUTH_JOIN_SCOPE[] = "account-settings.read";
// The sign-in for the Worker's changes (r2_run_wjobs) asks for these alone: a deploy keeps the Worker's secrets and
// the bucket's keys, and a new name is the workers.dev subdomain's.
static const char CF_OAUTH_UPDATE_SCOPE[] = "account-settings.read workers-scripts.edit";
static const wchar_t CF_DASH_HOST[] = L"dash.cloudflare.com";
static const i64 CF_SIGNIN_WAIT_US = 10ll * 60 * 1000000; // how long the browser has to come back
static const i64 CF_SIGNIN_HINT_US = 60ll * 1000000;       // when the wait says Cloudflare's page may show an error

// Permission groups (looked up by name, the id if that fails). The Worker's cron token (CF_READ, r2_worker_watch)
// only reads the account's analytics and billing (its usage watch and charge stop): it can't change Workers or
// alerts and has no right in R2. No PC keeps it. The budget alert is set and deleted with a token made for that
// step alone (r2_alert_token).
static const struct { const char *name, *id; } CF_PERM_ACCOUNT[] = {
    {"Account Analytics Read", "b89a480218d04ceb98b4fe57ca29dc1f"},
    {"Billing Read", "7cf72faf220841aabcfdfab81c43c4f6"},
};
static const struct { const char *name, *id; } CF_PERM_ALERT[] = {
    {"Notifications Write", "c3c847c5802d4ce3ba00e3e97b3c8555"},
    {"Billing Read", "7cf72faf220841aabcfdfab81c43c4f6"},
};

// R2's error codes in Cloudflare's answers
enum { CF_NO_SUCH_BUCKET = 10006, CF_BUCKET_EXISTS = 10073, CF_R2_OFF = 10042 };

// Dollars for a month with this much stored and these requests, past the free allowances.
static f64 r2_month_cost(i64 bytes, i64 class_a, i64 class_b)
{
    f64 a = (f64)class_a - R2_FREE_A, b = (f64)class_b - R2_FREE_B;
    return r2_cost_for(bytes) + (a > 0 ? a / 1e6 * R2_PRICE_A : 0) + (b > 0 ? b / 1e6 * R2_PRICE_B : 0);
}

// R2's rule for bucket names: 3 to 63 lower-case letters, digits and hyphens, a letter or digit at each end.
static bool r2_bucket_name_ok(const char *s)
{
    i32 n = (i32)strlen(s);
    if (n < 3 || n > 63 || s[0] == '-' || s[n - 1] == '-') return false;
    for (i32 i = 0; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-')) return false;
    return true;
}

// The first error in an answer: its code (0 if none) and message.
static i32 r2_cf_error(const char *resp, char *msg, i32 cap)
{
    char code[16];
    msg[0] = 0;
    i64 len = (i64)strlen(resp);
    json_path(resp, len, "errors[0].message", msg, cap);
    return json_path(resp, len, "errors[0].code", code, sizeof code) ? atoi(code) : 0;
}

// /user/tokens/verify, /accounts/<id>/tokens/verify or /user/tokens/<id>: the token's id, while it's active.
static bool r2_parse_verify(const char *resp, char *id, i32 cap)
{
    char status[32];
    i64 len = (i64)strlen(resp);
    return json_path(resp, len, "result.status", status, sizeof status) && !strcmp(status, "active") &&
           json_path(resp, len, "result.id", id, cap);
}

// GET /accounts: their ids and names. Returns how many.
static i32 r2_parse_accounts(const char *resp, char (*ids)[40], char (*names)[128], i32 max)
{
    i64 len = (i64)strlen(resp);
    i32 n = 0;
    for (; n < max; n++) {
        char path[48];
        snprintf(path, sizeof path, "result[%d].id", n);
        if (!json_path(resp, len, path, ids[n], 40)) break;
        snprintf(path, sizeof path, "result[%d].name", n);
        json_path(resp, len, path, names[n], 128);
    }
    return n;
}

// The id of the permission group named `name` in a list of them.
static bool r2_parse_perm_group(const char *resp, const char *name, char *id, i32 cap)
{
    i64 len = (i64)strlen(resp);
    char path[48], n[128];
    for (i32 i = 0; i < 2000; i++) {
        snprintf(path, sizeof path, "result[%d].name", i);
        if (!json_path(resp, len, path, n, sizeof n)) break;
        snprintf(path, sizeof path, "result[%d].id", i);
        if (!strcmp(n, name)) return json_path(resp, len, path, id, cap);
    }
    return false;
}

// The body that makes Rekodr's own token: `acct` (CF_PERM_ACCOUNT's ids, in order) on the account, named for the
// bucket.
static void r2_token_body(char *out, i32 cap, const char *account, const char *bucket, const char (*acct)[40])
{
    i32 k = snprintf(out, cap,
                     "{\"name\":\"" APP_NAME " (%s)\",\"policies\":[{\"effect\":\"allow\",\"resources\":"
                     "{\"com.cloudflare.api.account.%s\":\"*\"},\"permission_groups\":[", bucket, account);
    for (i32 i = 0; i < (i32)COUNT(CF_PERM_ACCOUNT); i++)
        k += snprintf(out + k, cap - k, "%s{\"id\":\"%s\"}", i ? "," : "", acct[i]);
    snprintf(out + k, cap - k, "]}]}");
}

// The body that makes the budget alert's token: `perm` (CF_PERM_ALERT's ids, in order) on the account.
static void r2_alert_token_body(char *out, i32 cap, const char *account, const char (*perm)[40])
{
    i32 k = snprintf(out, cap,
                     "{\"name\":\"" APP_NAME " budget alert\",\"policies\":[{\"effect\":\"allow\",\"resources\":"
                     "{\"com.cloudflare.api.account.%s\":\"*\"},\"permission_groups\":[", account);
    for (i32 i = 0; i < (i32)COUNT(CF_PERM_ALERT); i++)
        k += snprintf(out + k, cap - k, "%s{\"id\":\"%s\"}", i ? "," : "", perm[i]);
    snprintf(out + k, cap - k, "]}]}");
}

// The budget alert a sign-in offers, found again by its name
static const char R2_ALERT_NAME[] = APP_NAME ": any charge";
static const char R2_ALERT_DESC[] = "Set by " APP_NAME " at sign-in. It only emails; it stops nothing.";

// Whether a list of the account's notification policies has the budget alert.
static bool r2_has_alert(const char *resp)
{
    i64 len = (i64)strlen(resp);
    char path[48], v[128];
    for (i32 i = 0; i < 1000; i++) {
        snprintf(path, sizeof path, "result[%d].name", i);
        if (!json_path(resp, len, path, v, sizeof v)) break;
        if (!strcmp(v, R2_ALERT_NAME)) return true;
    }
    return false;
}

// The budget alert: Cloudflare emails `email` once the account's spend reaches a cent.
static void r2_alert_body(char *out, i32 cap, const char *email)
{
    char esc[512];
    json_escape(email, esc, sizeof esc);
    snprintf(out, cap,
             "{\"name\":\"%s\",\"description\":\"%s\",\"enabled\":true,\"alert_type\":\"billing_budget_alert\","
             "\"filters\":{\"total_spend_dollars\":[\"0.01\"]},\"mechanisms\":{\"email\":[{\"id\":\"%s\"}]}}",
             R2_ALERT_NAME, R2_ALERT_DESC, esc);
}

// A token just made: its id and value.
static bool r2_parse_new_token(const char *resp, char *id, i32 id_cap, char *value, i32 value_cap)
{
    i64 len = (i64)strlen(resp);
    return json_path(resp, len, "result.id", id, id_cap) && json_path(resp, len, "result.value", value, value_cap);
}

struct R2OAuth {
    char access[2048], refresh[1024];
    i64  expires_in; // seconds
    char error[64];  // "invalid_grant" and the like
    char scope[512]; // what the player allowed, space separated
};

// Whether a space-separated scope list holds `name`.
static bool r2_scope_has(const char *scope, const char *name)
{
    size_t n = strlen(name);
    for (const char *p = scope; *p;) {
        while (*p == ' ') p++;
        const char *e = p;
        while (*e && *e != ' ') e++;
        if ((size_t)(e - p) == n && !strncmp(p, name, n)) return true;
        p = e;
    }
    return false;
}

// Cloudflare's sign-in page lists API Tokens Write as a sensitive scope, off until the player turns it on.
#define R2_NEED_TOKENS_WRITE \
    "On Cloudflare's sign-in page, turn on \"API Tokens Write\" and sign in again: " APP_NAME " needs it to make a " \
    "key for the bucket"

// The sign-in's token answer, to the code or a refresh.
static bool r2_parse_oauth(const char *resp, R2OAuth *o)
{
    char n[24];
    i64 len = (i64)strlen(resp);
    *o = {};
    json_path(resp, len, "error", o->error, sizeof o->error);
    json_path(resp, len, "refresh_token", o->refresh, sizeof o->refresh);
    json_path(resp, len, "scope", o->scope, sizeof o->scope);
    o->expires_in = json_path(resp, len, "expires_in", n, sizeof n) ? _atoi64(n) : 0;
    return json_path(resp, len, "access_token", o->access, sizeof o->access);
}

// The Worker's /_status (clips/worker.js statusOf), read into `out`: what the bucket holds and the Worker's writes
// this month, and from its cron's read the account's reads, writes, storage and Workers requests; how old that read
// and its billing read are (ms, -1 none), why it stops sharing (`stop`, "" it doesn't) with the amount billed and
// what for, and its Workers plan (1 paid, 0 free, -1 not known). False when it isn't the Worker's answer.
struct R2StatusRead {
    R2Fetched f;
    i64  seen_age, bill_age;
    char stop[16];
    f64  amount;
    char items[200];
    i32  paid;
};
static bool r2_parse_status(const char *resp, R2StatusRead *out)
{
    i64 len = (i64)strlen(resp);
    char v[64];
    *out = {};
    auto num = [&](const char *path, i64 none) -> i64 {
        return json_path(resp, len, path, v, sizeof v) ? _atoi64(v) : none;
    };
    if (num("api[0]", -1) < 0) return false;
    R2Fetched &f = out->f;
    f.bytes = num("stored", -1);
    f.class_a = num("writes", -1);
    f.account_reads = f.class_b = num("reads", -1);
    f.account_writes = num("accountWrites", -1);
    f.account_bytes = num("accountBytes", -1);
    f.worker_requests = num("requests", -1);
    f.rekodr_requests = num("rekodrRequests", -1);
    out->seen_age = num("seenAge", -1);
    out->bill_age = num("billAge", -1);
    out->paid = (i32)num("paid", -1);
    json_path(resp, len, "stop.why", out->stop, sizeof out->stop);
    if (out->stop[0] && json_path(resp, len, "stop.amount", v, sizeof v)) out->amount = atof(v);
    i32 n = 0;
    for (i32 i = 0; out->stop[0] && i < 8; i++) {
        char path[48], what[64];
        snprintf(path, sizeof path, "stop.items[%d].what", i);
        if (!json_path(resp, len, path, what, sizeof what)) break;
        snprintf(path, sizeof path, "stop.items[%d].cost", i);
        f64 cost = json_path(resp, len, path, v, sizeof v) ? atof(v) : 0;
        for (char *p = what; *p; p++)
            if (*p < 32 || *p > 126) *p = '?';
        n += snprintf(out->items + n, sizeof out->items - n, "%s%s $%.2f", n ? ", " : "", what, cost);
        if (n >= (i32)sizeof out->items) {
            out->items[sizeof out->items - 1] = 0;
            break;
        }
    }
    return true;
}

// The plays in a /_status answer: the i-th file's name (rekodr/<id>/...) and its GET requests this month, this UTC
// day and in the last 24 hours. False past the last.
static bool r2_status_play(const char *resp, i32 i, char *key, i32 cap, i64 counts[3])
{
    i64 len = (i64)strlen(resp);
    char path[48], v[32];
    snprintf(path, sizeof path, "plays[%d].k", i);
    if (!json_path(resp, len, path, key, cap)) return false;
    static const char *n[] = {"m", "t", "d"};
    for (i32 k = 0; k < 3; k++) {
        snprintf(path, sizeof path, "plays[%d].%s", i, n[k]);
        counts[k] = json_path(resp, len, path, v, sizeof v) ? _atoi64(v) : 0;
    }
    return true;
}

// PKCE's S256 challenge for a verifier.
static void r2_pkce_challenge(const char *verifier, char out[44])
{
    u8 h[32];
    if (sha256(verifier, strlen(verifier), h)) base64(h, 32, out, true);
    else out[0] = 0;
}

// Undoes percent-encoding and '+' for a space.
static void r2_url_decode(const char *s, i32 n, char *out, i32 cap)
{
    i32 o = 0;
    for (i32 i = 0; i < n && o < cap - 1; i++) {
        if (s[i] == '+') out[o++] = ' ';
        else if (s[i] == '%' && i + 2 < n && isxdigit((u8)s[i + 1]) && isxdigit((u8)s[i + 2])) {
            char hex[3] = {s[i + 1], s[i + 2], 0};
            out[o++] = (char)strtol(hex, 0, 16);
            i += 2;
        } else out[o++] = s[i];
    }
    out[o] = 0;
}

// A query parameter's value, decoded. False when it isn't there.
static bool r2_query_param(const char *query, const char *name, char *out, i32 cap)
{
    out[0] = 0;
    size_t nl = strlen(name);
    for (const char *p = query; p && *p;) {
        const char *end = p + strcspn(p, "& ");
        if (!strncmp(p, name, nl) && p[nl] == '=') {
            r2_url_decode(p + nl + 1, (i32)(end - p - nl - 1), out, cap);
            return true;
        }
        if (*end != '&') break;
        p = end + 1;
    }
    return false;
}

enum R2Callback : u8 { R2_CB_OTHER, R2_CB_CODE, R2_CB_REFUSED, R2_CB_CANCELLED };

// What the browser sent to the loopback port: the sign-in's answer, or something else (a favicon). `request` is
// the request's first line, "GET /oauth/callback?code=...&state=... HTTP/1.1". A refusal leaves Cloudflare's
// reason in `code`.
static R2Callback r2_callback_parse(const char *request, char *code, i32 code_cap, char *state, i32 state_cap)
{
    code[0] = state[0] = 0;
    const char *p = "GET /oauth/callback?";
    if (strncmp(request, p, strlen(p))) return R2_CB_OTHER;
    const char *q = request + strlen(p);
    r2_query_param(q, "state", state, state_cap);
    char err[64];
    if (r2_query_param(q, "error", err, sizeof err)) {
        if (!r2_query_param(q, "error_description", code, code_cap)) snprintf(code, code_cap, "%s", err);
        return !strcmp(err, "access_denied") ? R2_CB_CANCELLED : R2_CB_REFUSED;
    }
    return r2_query_param(q, "code", code, code_cap) && code[0] ? R2_CB_CODE : R2_CB_OTHER;
}

// The browser's answer when the sign-in comes back: signed in, cancelled, or failed with Cloudflare's reason (made
// safe and ASCII). A request that isn't the sign-in's gets an empty 404.
static void r2_done_page(R2Callback cb, const char *reason, char *out, i32 cap)
{
    if (cb == R2_CB_OTHER) {
        snprintf(out, cap, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
    i32 len = snprintf(out, cap,
                       "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\n"
                       "Connection: close\r\n\r\n<!doctype html><title>" APP_NAME "</title>"
                       "<p style=\"font:16px sans-serif;margin:40px\">");
    if (cb == R2_CB_CODE)
        len += snprintf(out + len, cap - len, "Signed in. You can close this tab and go back to " APP_NAME ".");
    else if (cb == R2_CB_CANCELLED)
        len += snprintf(out + len, cap - len, "The sign-in was cancelled. You can close this tab.");
    else {
        len += snprintf(out + len, cap - len, "The sign-in failed. Cloudflare said: ");
        r2_html_text(reason, out, cap - 120, &len);
        len += snprintf(out + len, cap - len, "<br>You can close this tab and try again in " APP_NAME ".");
    }
    snprintf(out + len, cap - len, "</p>");
}

// One HTTPS request with the body in memory; `headers` are "Name: value" lines joined by \r\n. Returns the status,
// 0 = no answer; the answer's body (cut at cap) goes to resp.
// Tests stand in for Cloudflare's API and sign-in here: `where` is the host and path ("api.cloudflare.com/client/v4/
// accounts/..."); g_r2_fake_rename says whether the call sent allow-rename.
static u32 (*r2_api_fake)(const char *method, const char *where, const char *body, char *resp, i32 cap);
static bool g_r2_fake_rename;
// Set on the R2 thread for the sign-outs it revokes at quit: each request then gives up after 3 s a step.
static bool g_r2_quick;

static u32 r2_https(const wchar_t *host, const char *method, const char *path, const char *headers, const char *body,
                    char *resp, i32 cap)
{
    resp[0] = 0;
    if (r2_api_fake) {
        g_r2_fake_rename = headers && strstr(headers,"\r\nallow-rename: 1") != 0;
        char where[1200];
        snprintf(where, sizeof where, "%ls%s", host, path);
        return r2_api_fake(method, where, body, resp, cap);
    }
    wchar_t wmethod[16], wpath[1024], whdrs[4096];
    utf8_to_wide(method, wmethod, COUNT(wmethod));
    utf8_to_wide(path, wpath, COUNT(wpath));
    utf8_to_wide(headers, whdrs, COUNT(whdrs));
    HttpText text = {resp, cap};
    HttpRequest q = {};
    q.host = host;
    q.method = wmethod;
    q.path = wpath;
    q.headers = whdrs;
    if (body) q.body[0] = {body, 0, 0, (i64)strlen(body)};
    q.timeouts[0] = q.timeouts[1] = 15000, q.timeouts[2] = 30000, q.timeouts[3] = 60000;
    if (g_r2_quick) q.timeouts[0] = q.timeouts[1] = q.timeouts[2] = q.timeouts[3] = 3000;
    q.take = http_take_text;
    q.ctx = &text;
    u32 status = http_request(q);
    if (!status) log_line("r2: %s %ls%s: no answer (error %d)", method, host, path, (int)q.error);
    SecureZeroMemory(whdrs, sizeof whdrs);
    return status;
}

// A request to Cloudflare's API with a token: `path` after /client/v4, `body` JSON or null.
static u32 r2_cf(const char *method, const char *path, const char *bearer, const char *body, char *resp, i32 cap,
                 const char *more = 0)
{
    char full[512], hdrs[2300];
    snprintf(full, sizeof full, "/client/v4%s", path);
    snprintf(hdrs, sizeof hdrs, "Authorization: Bearer %s%s%s%s", bearer,
             body ? "\r\nContent-Type: application/json" : "", more ? "\r\n" : "", more ? more : "");
    u32 s = r2_https(L"api.cloudflare.com", method, full, hdrs, body, resp, cap);
    SecureZeroMemory(hdrs, sizeof hdrs);
    if (!r2_ok(s)) log_line("r2: %s %s: %u", method, path, s);
    return s;
}

// The custom domains on the clip pages' Worker (R2_WORKER_NAME), up to `max`: their ids and hostnames, and with
// `zones` their zones' ids. -1 when they couldn't be read (`status`, Cloudflare's answer in `resp`).
static i32 r2_worker_domains(const R2Conf &c, const char *token, char (*ids)[72], char (*hosts)[256], i32 max,
                             u32 *status, char *resp, i32 cap, char (*zones)[72] = 0)
{
    char path[200];
    snprintf(path, sizeof path, "/accounts/%s/workers/domains?service=%s", c.account, R2_WORKER_NAME);
    *status = r2_cf("GET", path, token, 0, resp, cap);
    if (!r2_ok(*status)) return -1;
    i64 len = (i64)strlen(resp);
    i32 n = 0;
    for (i32 i = 0; i < 100 && n < max; i++) {
        char p[48], service[64];
        snprintf(p, sizeof p, "result[%d].id", i);
        if (!json_path(resp, len, p, ids[n], sizeof ids[n])) break;
        snprintf(p, sizeof p, "result[%d].hostname", i);
        if (!json_path(resp, len, p, hosts[n], sizeof hosts[n])) hosts[n][0] = 0;
        snprintf(p, sizeof p, "result[%d].zone_id", i);
        if (zones && !json_path(resp, len, p, zones[n], sizeof zones[n])) zones[n][0] = 0;
        snprintf(p, sizeof p, "result[%d].service", i);
        if (json_path(resp, len, p, service, sizeof service) && !strcmp(service, R2_WORKER_NAME)) n++;
    }
    return n;
}

// Gives the account's workers.dev subdomain `name`: makes it, or moves the one it has, with every Worker on it. A move
// needs allow-rename (as wrangler sends it); without it Cloudflare answers 409.
static u32 r2_subdomain_put(const char *account, const char *bearer, const char *name, char *resp, i32 cap)
{
    char path[160], body[128];
    snprintf(path, sizeof path, "/accounts/%s/workers/subdomain", account);
    snprintf(body, sizeof body, "{\"subdomain\":\"%s\"}", name);
    return r2_cf("PUT", path, bearer, body, resp, cap, "allow-rename: 1");
}

// A form post to the sign-in's /oauth2/<what>.
static u32 r2_oauth_post(const char *what, const char *form, char *resp, i32 cap)
{
    char path[64];
    snprintf(path, sizeof path, "/oauth2/%s", what);
    return r2_https(CF_DASH_HOST, "POST", path, "Content-Type: application/x-www-form-urlencoded", form, resp, cap);
}

// ---------------------------------------------------------------------------------------------------------------
// The clip pages' Worker on the player's account, "rekodr" at https://rekodr.<their subdomain>.workers.dev

static const char R2_WORKER_DATE[] = "2026-11-01"; // its compatibility date
static const char R2_WORKER_TAG[] = "api1";       // its migration tag: Worker API 1, with DayCount's and Gate's classes
enum { R2_WORKER_RES = 72 };                       // clips/worker.js in the exe (rekodr.rc)

// One module of the Worker: its name, its type and its code.
struct R2WorkerPart {
    const char *name, *type, *data;
    i32 len;
};

// The Worker's settings for an upload: its main module, the bucket bound as BUCKET, the account and bucket names,
// CAP_BYTES (Rekodr's space, r2_space, which the Worker never lets the bucket pass), the Gate (the Durable Object
// class Gate, which every write asks first) as GATE, and with `count` its day count (the class DayCount) as COUNT.
// With `keys`, no secrets; without, the secrets on it stay. `tag` is the Worker's
// migration tag on the account ("" none). Any but R2_WORKER_TAG, and the upload moves it on from that tag to
// R2_WORKER_TAG, making the classes it hasn't: earlier builds' "v1" made DayCount's, "v2" DayCount's and Gate's, and
// none or any other tag is taken as neither. Returns the length, 0 if it didn't fit.
static i32 r2_worker_meta(const R2Conf &c, const char *main, bool keys, bool count, const char *tag, i64 cap_bytes,
                          char *out, i32 cap)
{
    i32 n = snprintf(out, cap,
                     "{\"main_module\":\"%s\",\"compatibility_date\":\"%s\",\"bindings\":["
                     "{\"type\":\"r2_bucket\",\"name\":\"BUCKET\",\"bucket_name\":\"%s\"},"
                     "{\"type\":\"plain_text\",\"name\":\"ACCOUNT\",\"text\":\"%s\"},"
                     "{\"type\":\"plain_text\",\"name\":\"BUCKET_NAME\",\"text\":\"%s\"},"
                     "{\"type\":\"plain_text\",\"name\":\"CAP_BYTES\",\"text\":\"%lld\"},"
                     "{\"type\":\"durable_object_namespace\",\"name\":\"GATE\",\"class_name\":\"Gate\"}%s",
                     main, R2_WORKER_DATE, c.bucket, c.account, c.bucket, (long long)cap_bytes,
                     count ? ",{\"type\":\"durable_object_namespace\",\"name\":\"COUNT\","
                             "\"class_name\":\"DayCount\"}" : "");
    if (n > 0 && n < cap) {
        if (keys) n += snprintf(out + n, cap - n, "]");
        else n += snprintf(out + n, cap - n, "],\"keep_bindings\":[\"secret_text\"]");
    }
    if (n > 0 && n < cap && strcmp(tag, R2_WORKER_TAG)) {
        bool plain = tag[0] && strspn(tag, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.") ==
                                   strlen(tag); // what can go in the JSON as it is
        // what's left to make; with nothing (v2) the step only moves the tag
        const char *make = !strcmp(tag, "v1") ? ",\"new_sqlite_classes\":[\"Gate\"]" : !strcmp(tag, "v2") ? "" :
                           ",\"new_sqlite_classes\":[\"DayCount\",\"Gate\"]";
        n += snprintf(out + n, cap - n, ",\"migrations\":{%s%s%s\"new_tag\":\"%s\"%s}", plain ? "\"old_tag\":\"" : "",
                      plain ? tag : "", plain ? "\"," : "", R2_WORKER_TAG, make);
    }
    if (n > 0 && n < cap) n += snprintf(out + n, cap - n, "}");
    return n > 0 && n < cap ? n : 0;
}

// The Worker's migration tag in the account's Worker list: true with `tag` ("" for none) when the list has it, false
// when it doesn't.
static bool r2_parse_worker_tag(const char *resp, char *tag, i32 cap)
{
    i64 len = (i64)strlen(resp);
    char path[64], id[128];
    tag[0] = 0;
    for (i32 i = 0; i < 100000; i++) {
        snprintf(path, sizeof path, "result[%d].id", i);
        if (!json_path(resp, len, path, id, sizeof id)) return false;
        if (strcmp(id, R2_WORKER_NAME)) continue;
        snprintf(path, sizeof path, "result[%d].migration_tag", i);
        if (!json_path(resp, len, path, tag, cap)) tag[0] = 0;
        return true;
    }
    return false;
}

// The Worker's migration tag on the account ("" when there's no Worker or it has none); false when the list
// couldn't be read.
static bool r2_worker_tag(const R2Conf &c, const char *token, char *tag, i32 tag_cap)
{
    tag[0] = 0;
    i32 cap = 1 << 20;
    char *resp = (char *)malloc((size_t)cap), path[160];
    if (!resp) return false;
    snprintf(path, sizeof path, "/accounts/%s/workers/scripts", c.account);
    u32 s = r2_cf("GET", path, token, 0, resp, cap);
    bool ok = r2_ok(s);
    if (ok && !r2_parse_worker_tag(resp, tag, tag_cap)) tag[0] = 0;
    free(resp);
    return ok;
}

// Uploads `parts` (the first is the main module) as the Worker. Returns the HTTP status; `resp` holds the answer.
// Whether the account's subscriptions (/subscriptions) include a paid Workers plan: a rate plan named "workers..."
// that isn't a free one.
static bool r2_parse_workers_paid(const char *resp)
{
    i64 len = (i64)strlen(resp);
    char path[64], id[96];
    for (i32 i = 0; i < 1000; i++) {
        snprintf(path, sizeof path, "result[%d].rate_plan.id", i);
        if (!json_path(resp, len, path, id, sizeof id)) break;
        if (!strncmp(id, "workers", 7) && !strstr(id, "free")) return true;
    }
    return false;
}

// The account's Workers plan from its subscriptions: 1 Workers Paid (r2_parse_workers_paid), 0 the free plan, -1
// they couldn't be read.
static i32 r2_workers_plan(const R2Conf &c, const char *token)
{
    i32 cap = 1 << 18;
    char *resp = (char *)malloc((size_t)cap), path[160], msg[200] = "";
    if (!resp) return -1;
    snprintf(path, sizeof path, "/accounts/%s/subscriptions", c.account);
    u32 s = r2_cf("GET", path, token, 0, resp, cap);
    i32 out = r2_ok(s) ? (r2_parse_workers_paid(resp) ? 1 : 0) : -1;
    if (out < 0) {
        if (s) r2_cf_error(resp, msg, sizeof msg);
        log_line("r2: couldn't read the account's subscriptions (%u): %s", s, msg);
    }
    free(resp);
    return out;
}

// <config_dir>\count.txt: "<account>/<bucket>\t1\n" when the Worker deployed there has its day count, "...\t0\n"
// when it went up without.
static void r2_count_line(const R2Conf &c, bool count, char *out, i32 cap)
{
    snprintf(out, cap, "%s/%s\t%d\n", c.account, c.bucket, count ? 1 : 0);
}
static void r2_count_mark(const R2Conf &c, bool count)
{
    char line[160];
    r2_count_line(c, count, line, sizeof line);
    if (!write_whole_file(path_join(g_app.paths.config_dir, L"count.txt").s, line))
        log_line("r2: couldn't write count.txt");
}

// Whether the Worker deployed to `c`'s bucket has its day count: 1 yes, 0 no, -1 not noted.
static i32 r2_count_deployed(const R2Conf &c)
{
    char line[160];
    Path file = path_join(g_app.paths.config_dir, L"count.txt");
    r2_count_line(c, true, line, sizeof line);
    if (r2_file_holds(file, line)) return 1;
    r2_count_line(c, false, line, sizeof line);
    return r2_file_holds(file, line) ? 0 : -1;
}

// The Worker's CAP_BYTES: Rekodr's space, or while the account's other buckets aren't read yet, the space it has
// with any of them (R2_CAP_SHARED_GB). Rekodr itself keeps to its own, smaller, space until it reads them.
static i64 r2_worker_cap()
{
    i64 others = r2_others_now();
    return others < 0 ? (i64)(R2_CAP_SHARED_GB * (f64)R2_GB) : r2_space(others);
}

static u32 r2_worker_put(const R2Conf &c, const char *token, const R2WorkerPart *parts, i32 n, bool keys,
                         bool count, const char *tag, char *resp, i32 cap)
{
    resp[0] = 0;
    if (n < 1) return 0;
    i64 size = 2048;
    for (i32 i = 0; i < n; i++) size += parts[i].len + 256;
    char *body = (char *)malloc((size_t)size);
    if (!body) return 0;
    char boundary[40] = "rekodr-", meta[2048], path[160], hdrs[2300];
    r2_random(boundary + 7, 24);
    if (!r2_worker_meta(c, parts[0].name, keys, count, tag, r2_worker_cap(), meta, sizeof meta)) {
        free(body);
        return 0;
    }
    i64 k = snprintf(body, (size_t)size, "--%s\r\nContent-Disposition: form-data; name=\"metadata\"\r\n"
                     "Content-Type: application/json\r\n\r\n%s\r\n", boundary, meta);
    SecureZeroMemory(meta, sizeof meta);
    for (i32 i = 0; i < n; i++) {
        k += snprintf(body + k, (size_t)(size - k), "--%s\r\nContent-Disposition: form-data; name=\"%s\"; "
                      "filename=\"%s\"\r\nContent-Type: %s\r\n\r\n", boundary, parts[i].name, parts[i].name, parts[i].type);
        memcpy(body + k, parts[i].data, parts[i].len);
        k += parts[i].len;
        k += snprintf(body + k, (size_t)(size - k), "\r\n");
    }
    snprintf(body + k, (size_t)(size - k), "--%s--\r\n", boundary);
    snprintf(path, sizeof path, "/client/v4/accounts/%s/workers/scripts/%s", c.account, R2_WORKER_NAME);
    snprintf(hdrs, sizeof hdrs, "Authorization: Bearer %s\r\nContent-Type: multipart/form-data; boundary=%s", token,
             boundary);
    u32 s = r2_https(L"api.cloudflare.com", "PUT", path, hdrs, body, resp, cap);
    SecureZeroMemory(hdrs, sizeof hdrs);
    SecureZeroMemory(body, (size_t)size);
    free(body);
    return s;
}

// Gives the clip pages' Worker its cron's read-only token `cron` (the secret CF_READ) and its schedule, every 5
// minutes (clips/worker.js watch), with `token`, the sign-in's. False when Cloudflare refuses either.
static const char R2_WATCH_CRON[] = "*/5 * * * *";
static bool r2_worker_watch(const R2Conf &c, const char *token, const char *cron)
{
    static char body[1024], esc[512], resp[4096];
    char path[256];
    json_escape(cron, esc, sizeof esc);
    snprintf(path, sizeof path, "/accounts/%s/workers/scripts/%s/secrets", c.account, R2_WORKER_NAME);
    snprintf(body, sizeof body, "{\"name\":\"CF_READ\",\"text\":\"%s\",\"type\":\"secret_text\"}", esc);
    u32 s = r2_cf("PUT", path, token, body, resp, sizeof resp);
    SecureZeroMemory(body, sizeof body);
    SecureZeroMemory(esc, sizeof esc);
    if (!r2_ok(s)) return false;
    snprintf(path, sizeof path, "/accounts/%s/workers/scripts/%s/schedules", c.account, R2_WORKER_NAME);
    snprintf(body, sizeof body, "[{\"cron\":\"%s\"}]", R2_WATCH_CRON);
    return r2_ok(r2_cf("PUT", path, token, body, resp, sizeof resp));
}

// Deploys `parts` (the first is the main module, "worker.js") as the player's Worker with `token`, the sign-in's
// access token, and the settings in `c` (r2_conf). With `keys`, it gets no secrets; without, the ones it has
// stay. The code can be any build of clips/worker.js: the app's own
// (r2_worker_bundled) or another; it must export DayCount and Gate. The Gate is bound on every plan; the day count
// only on Workers' free plan (r2_workers_plan, read with `token`): there,
// going past its free requests costs nothing, where on Workers Paid each count would be a billed request; a plan
// that can't be read counts as paid. A Worker without R2_WORKER_TAG (r2_worker_tag) is moved on to it
// (r2_worker_meta); when the account's Worker list couldn't be read and that was refused, the upload is tried again
// as a Worker that has it. Which way it went is noted (r2_count_deployed). False with `why` when Cloudflare didn't
// take it. Blocking: any thread but the UI's; it takes no lock.
static bool r2_worker_deploy(const R2Conf &c, const char *token, const R2WorkerPart *parts, i32 n, bool keys, char *why,
                             i32 why_cap)
{
    static thread_local char resp[16384];
    i32 plan = r2_workers_plan(c, token);
    bool count = plan == 0;
    char tag[64];
    bool known = r2_worker_tag(c, token, tag, sizeof tag);
    u32 s = r2_worker_put(c, token, parts, n, keys, count, tag, resp, sizeof resp);
    if (!known && s >= 400 && s < 500 && s != 401 && s != 403) // an unread list: perhaps it has the classes
        s = r2_worker_put(c, token, parts, n, keys, count, R2_WORKER_TAG, resp, sizeof resp);
    why[0] = 0;
    if (r2_ok(s)) {
        r2_count_mark(c, count);
        if (plan > 0) log_line("r2: the Worker went up without its day count: the account is on Workers Paid");
        else if (plan < 0) log_line("r2: the Worker went up without its day count: the account's plan couldn't be read");
        return true;
    }
    char msg[200] = "";
    if (s) r2_cf_error(resp, msg, sizeof msg);
    if (!s) snprintf(why, why_cap, "Couldn't reach Cloudflare");
    else snprintf(why, why_cap, "Cloudflare answered %u%s%s", s, msg[0] ? ": " : "", msg);
    log_line("r2: the Worker didn't deploy: %s", why);
    return false;
}

// The app's own Worker: clips/worker.js from the exe and the player (r2_player_js). False if either is missing.
static bool r2_worker_bundled(R2WorkerPart out[2])
{
    static SRWLOCK lock = SRWLOCK_INIT;
    static const char *js;
    static char *player;
    static i32 jn, pn;
    AcquireSRWLockExclusive(&lock);
    if (!js) {
        HRSRC res = FindResourceW(0, MAKEINTRESOURCEW(R2_WORKER_RES), MAKEINTRESOURCEW(10)); // RT_RCDATA
        HGLOBAL mem = res ? LoadResource(0, res) : 0;
        js = mem ? (const char *)LockResource(mem) : 0;
        jn = js ? (i32)SizeofResource(0, res) : 0;
    }
    if (!player && (player = (char *)malloc(R2_PLAYER_CAP)) != 0 && (pn = r2_player_js(player, R2_PLAYER_CAP)) <= 0) {
        free(player);
        player = 0;
    }
    bool ok = js && jn > 0 && player;
    ReleaseSRWLockExclusive(&lock);
    if (!ok) return false;
    out[0] = {"worker.js", "application/javascript+module", js, jn};
    out[1] = {"player.txt", "text/plain", player, pn};
    return true;
}

// The line <config_dir>\worker.txt keeps for the Worker deployed to `c`'s bucket: "<account>/<bucket>\t<SHA-256 of
// the parts' SHA-256s>\n". False if hashing failed.
static bool r2_worker_line(const R2Conf &c, const R2WorkerPart *parts, i32 n, char *out, i32 cap)
{
    u8 all[32 * 8], h[32];
    if (n < 1 || n > 8) return false;
    for (i32 i = 0; i < n; i++)
        if (!sha256(parts[i].data, parts[i].len, all + 32 * i)) return false;
    if (!sha256(all, 32 * n, h)) return false;
    char hex[65];
    hex_of(h, 32, hex);
    snprintf(out, cap, "%s/%s\t%s\n", c.account, c.bucket, hex);
    return true;
}

// Notes `parts` as the code deployed to `c`'s Worker, so the app's own isn't put back over it at start
// (r2_run_worker) while it's the same.
static void r2_worker_mark(const R2Conf &c, const R2WorkerPart *parts, i32 n)
{
    if (g_r2_stub) return;
    char line[256];
    Path file = path_join(g_app.paths.config_dir, L"worker.txt");
    if (!r2_worker_line(c, parts, n, line, sizeof line) || !write_whole_file(file.s, line))
        log_line("r2: couldn't write worker.txt");
}
