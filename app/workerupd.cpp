// Clip page updates: the clip pages' Worker (clips/worker.js and the player, deployed by r2.cpp to the player's own
// Cloudflare account) kept up to date from the service, without an app release.
//
// The app carries no Worker: every one it puts up comes from the service. GET /v1/worker/latest?format=N on the
// service art_service names (signed like the other calls) answers the newest release whose formats include N, the
// page format this app writes (R2_PAGE_FORMAT), and 404 when there is none, so an app keeps getting the releases
// that still read its pages after newer formats come:
//   {"version":"1.4.0","formats":[2,3],"fix":false,"stage":5,"note":"one line","key":"main",
//    "code":{"worker.js":"<base64>","player.txt":"<base64>"},"sig":"<128 hex digits>"}
// sig is an ECDSA P-256 signature (r then s) over the SHA-256 of these lines, each ending in a LF:
//   version 1.4.0
//   formats 2,3
//   fix 0
//   stage 5
//   note one line
//   sha256 worker.js <64 hex digits, of the decoded file>
//   sha256 player.txt <64 hex digits>
// checked against the public key `key` names: "main", or "backup", whose private half is kept offline for when the
// main one is lost (WORKER_KEYS; both private halves stay with the maintainer). A release is
// installed only when it is signed, newer than the Worker running, reads the page format this app writes
// (R2_PAGE_FORMAT), hasn't failed on this PC, and is out to this PC's stage: `stage` is the share of players it is
// for, in percent, and this PC's place is its install id (local_dir\install.txt, random, never sent) mod 100.
// With the service off (art_service "") nothing is asked or sent.
//
// Setup puts up the newest release for this app's format whatever its stage (worker_setup_release): with none, the
// app is too old (R2_TOO_OLD), with the service out of reach setup stops (R2_NO_SERVICE), and with it off clip pages
// can't be set up (R2_NEEDS_SERVICE): the service decides which releases anyone can get, and can pull one.
//
// "Clip page updates" (clip_updates): CLIP_UPDATES_AUTO checks 2 minutes after start and every 4 hours, installs
// a release that passes, and shows its note in the top bar. CLIP_UPDATES_WITH_APP installs only a release flagged
// as a fix, which shows "A fix for your clip pages is available" with an Update button that installs it. A feed
// with no release for this app's format puts R2_TOO_OLD in the top bar.
//
// Rekodr's own token can't deploy a Worker, so an install waits for a sign-in, which the app asks for at once
// (r2_wjob_ask, R2_WJ_RELEASE); the sign-in fetches the release again and installs it (worker_release_install).
// Installing deploys the release as the Worker (r2_worker_deploy, the bucket's keys kept) and checks it: /_check
// answers with the release's version, and one playing clip page, when there is one, loads and looks like a clip
// page. On a failure the last version that passed goes back (local_dir\worker\good.json, the release as it came,
// checked again before it is used; with none, the failed one stays up), and the failed version goes in
// local_dir\worker\failed.txt and is never installed here again. local_dir\worker\installed.txt holds the release
// running, "<version> <formats>" (worker_release_installed).
//
// page.json needs no rewrite after an install: every page is in R2_PAGE_FORMAT, which an installed release reads,
// since r2_run_worker writes every page again whenever the way pages are made changes.
//
// With worker_reports on (off unless the player turns it on) and game_lookup on, a failure sends POST /v1/workerreport:
//   {"worker":"1.4.0","back_to":"1.3.2","app":"0.9.1","check":"route|page|deploy","status":502}
// and nothing else: no clip ids, bucket, subdomain or links.
//
// For tests, a test copy (REKODR_HOME) may set REKODR_WORKER_FEED (an http or https URL answering like
// /v1/worker/latest, asked with ?format=N added) and REKODR_WORKER_KEY (a public key, 128 hex digits, X then Y,
// used for both names); the unit tests answer for the feed with wu_fetch_fake.

// The Worker release keys' public halves (P-256), X then Y: main, then backup.
static const u8 WORKER_KEYS[2][64] = {
    {
        0x7a, 0xe2, 0x23, 0x66, 0x57, 0x07, 0x65, 0xf3, 0x6b, 0x94, 0x07, 0x6c, 0x31, 0xc5, 0x31, 0xa2,
        0x2d, 0xa8, 0xe9, 0x2b, 0x68, 0xba, 0x72, 0xfb, 0x99, 0xac, 0xe2, 0xed, 0xbb, 0xca, 0xde, 0x0f,
        0x9b, 0x5d, 0x5b, 0x42, 0x7d, 0x2f, 0xe9, 0xe7, 0x04, 0xc5, 0x6a, 0xdf, 0x4e, 0x66, 0xe1, 0x75,
        0x14, 0xf3, 0x78, 0xcc, 0x17, 0x50, 0xe5, 0x08, 0xbb, 0x9a, 0x17, 0x4b, 0x68, 0x54, 0x97, 0xe5,
    },
    {
        0x20, 0xd1, 0x37, 0x7a, 0x0b, 0x60, 0x98, 0x82, 0xc3, 0xae, 0x75, 0x23, 0xcb, 0x5c, 0x0c, 0x2f,
        0xaa, 0x07, 0x22, 0x33, 0xe1, 0xce, 0xf2, 0x23, 0xb4, 0x69, 0x82, 0x31, 0x67, 0xca, 0xa0, 0x96,
        0x98, 0xba, 0xa2, 0xfe, 0x36, 0xca, 0xef, 0x25, 0x2b, 0x80, 0x31, 0x88, 0x85, 0xf6, 0x41, 0x64,
        0x03, 0x23, 0x9b, 0x79, 0x6a, 0x35, 0x6d, 0x82, 0xb4, 0xf3, 0x0e, 0x47, 0xef, 0x1a, 0x79, 0x87,
    },
};
static const char *const WORKER_KEY_NAMES[2] = {"main", "backup"};
static const i32 WORKER_CODE_MAX = 512 * 1024; // the most either module may be, decoded

enum { CLIP_UPDATES_AUTO = 0, CLIP_UPDATES_WITH_APP = 1 };

struct WorkerRelease {
    char version[32];
    i32  formats[8], format_count;
    bool fix;
    i32  stage;      // percent of players
    char note[128];
    char *js, *player; // decoded, malloc'd, 0-terminated
    i32  js_len, player_len;
};

struct WorkerUpd {
    HANDLE thread, wake;
    volatile LONG stop;
    SRWLOCK lock;          // note and fix
    char note[200];        // the top bar's line after an install, until clicked away
    char fix[32];          // with app updates: a fix release's version, waiting for Update
    char ready[32];        // the release waiting for a sign-in to go up (r2_wjob_ask), and its note
    char ready_note[128];
};
static WorkerUpd g_wu;

static void wu_release_free(WorkerRelease *r)
{
    free(r->js);
    free(r->player);
    *r = {};
}

// "1.4.0": digits, a dot, digits, a dot, digits
static bool wu_version_ok(const char *v)
{
    for (i32 part = 0; part < 3; part++) {
        if (!isdigit((u8)*v)) return false;
        while (isdigit((u8)*v)) v++;
        if (part < 2 && *v++ != '.') return false;
    }
    return !*v;
}

// The text a release's signature is over
static void wu_signed_text(const WorkerRelease &r, char *out, i32 cap)
{
    char formats[64] = "", hj[65], hp[65];
    u8 h[32];
    for (i32 i = 0; i < r.format_count; i++)
        snprintf(formats + strlen(formats), sizeof formats - strlen(formats), "%s%d", i ? "," : "", r.formats[i]);
    sha256(r.js, (size_t)r.js_len, h);
    hex_of(h, 32, hj);
    sha256(r.player, (size_t)r.player_len, h);
    hex_of(h, 32, hp);
    snprintf(out, cap, "version %s\nformats %s\nfix %d\nstage %d\nnote %s\nsha256 worker.js %s\nsha256 player.txt %s\n",
             r.version, formats, r.fix ? 1 : 0, r.stage, r.note, hj, hp);
}

// A release from the feed's JSON, its fields checked and its signature checked against the key it names, from
// `keys` (main, backup). On false, `why`.
static bool wu_parse(const char *json, i64 len, const u8 keys[2][64], WorkerRelease *r, char *why, i32 cap)
{
    *r = {};
    char fix[8], stage[8], sig[132], key_name[16];
    i32 key = -1;
    if (json_path(json, len, "key", key_name, sizeof key_name))
        for (i32 i = 0; i < 2; i++)
            if (!strcmp(key_name, WORKER_KEY_NAMES[i])) key = i;
    u8 zero[64] = {};
    if (key < 0 || !memcmp(keys[key], zero, 64)) return snprintf(why, cap, "it names no key this app has"), false;
    if (!json_path(json, len, "version", r->version, sizeof r->version) || !wu_version_ok(r->version))
        return snprintf(why, cap, "no version"), false;
    if (!json_path(json, len, "fix", fix, sizeof fix) || (strcmp(fix, "true") && strcmp(fix, "false")) ||
        !json_path(json, len, "stage", stage, sizeof stage) || !json_path(json, len, "sig", sig, sizeof sig))
        return snprintf(why, cap, "%s has no fix, stage or signature", r->version), false;
    r->fix = !strcmp(fix, "true");
    r->stage = atoi(stage);
    if (r->stage < 1 || r->stage > 100) return snprintf(why, cap, "%s has stage %s", r->version, stage), false;
    json_path(json, len, "note", r->note, sizeof r->note);
    for (const char *c = r->note; *c; c++)
        if ((u8)*c < ' ' || (u8)*c > '~') return snprintf(why, cap, "%s's note isn't plain text", r->version), false;
    Json j = {json, json + len};
    if (!j_find(&j, "formats") || !j_eat(&j, '[')) return snprintf(why, cap, "%s has no formats", r->version), false;
    while (!j_eat(&j, ']') && j.p < j.end) {
        char *end = 0;
        long f = strtol(j.p, &end, 10);
        if (end == j.p || f < 1 || r->format_count == COUNT(r->formats) ||
            (r->format_count && f <= r->formats[r->format_count - 1]))
            return snprintf(why, cap, "%s's formats aren't rising numbers", r->version), false;
        r->formats[r->format_count++] = (i32)f;
        j.p = end;
        j_eat(&j, ',');
    }
    j = {json, json + len};
    if (!j_find(&j, "code") || !j_eat(&j, '{')) return snprintf(why, cap, "%s has no code", r->version), false;
    while (!j_eat(&j, '}') && j.p < j.end) {
        char name[32];
        if (!j_string(&j, name, sizeof name) || !j_eat(&j, ':') || !j_eat(&j, '"')) break;
        const char *start = j.p, *end = (const char *)memchr(start, '"', (size_t)(j.end - start));
        if (!end) break;
        j.p = end + 1;
        j_eat(&j, ',');
        char **out = !strcmp(name, "worker.js") ? &r->js : !strcmp(name, "player.txt") ? &r->player : 0;
        i32 *out_len = out == &r->js ? &r->js_len : &r->player_len;
        if (out && (*out || !unbase64(start, (i32)(end - start), WORKER_CODE_MAX, out, out_len))) {
            wu_release_free(r);
            return snprintf(why, cap, "the release's %s isn't base64 of at most %d bytes", name, WORKER_CODE_MAX), false;
        }
    }
    if (!r->js || !r->player) {
        char v[32];
        str_set(v, r->version);
        wu_release_free(r);
        return snprintf(why, cap, "%s lacks worker.js or player.txt", v), false;
    }
    static char text[512];
    wu_signed_text(*r, text, sizeof text);
    u8 sig_bytes[64];
    if (!unhex(sig, sig_bytes, 64) || !p256_verify(text, sig_bytes, keys[key])) {
        char v[32];
        str_set(v, r->version);
        wu_release_free(r);
        return snprintf(why, cap, "%s isn't signed with the %s key", v, WORKER_KEY_NAMES[key]), false;
    }
    return true;
}

static bool wu_reads(const i32 *formats, i32 n, i32 format)
{
    for (i32 i = 0; i < n; i++)
        if (formats[i] == format) return true;
    return false;
}

// This PC's place in a staged rollout, 0 to 99, from its install id (made the first time)
static i32 wu_stage_place()
{
    Path file = path_join(g_app.paths.local_dir, L"install.txt");
    char id[40] = {};
    if (!read_small(file, id, sizeof id) || strlen(id) < 16) {
        u8 b[8];
        BCryptGenRandom(0, b, sizeof b, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        for (i32 i = 0; i < 8; i++) snprintf(id + i * 2, 3, "%02x", b[i]);
        write_whole_file(file.s, id);
    }
    return (i32)(strtoull(id, 0, 16) % 100);
}

static Path wu_dir() { return path_join(g_app.paths.local_dir, L"worker"); }

// Whether `version` failed its checks on this PC
static bool wu_failed(const char *version)
{
    i64 n = 0;
    char *text = read_file(path_join(wu_dir(), L"failed.txt").s, &n);
    bool found = false;
    for (char *line = text, *next; line && *line && !found; line = next) {
        next = line + strcspn(line, "\n");
        if (*next) *next++ = 0;
        line[strcspn(line, "\r")] = 0;
        found = !strcmp(line, version);
    }
    free(text);
    return found;
}

static void wu_mark_failed(const char *version)
{
    SHCreateDirectoryExW(0, wu_dir().s, 0);
    if (FILE *f = _wfopen(path_join(wu_dir(), L"failed.txt").s, L"a")) {
        fprintf(f, "%s\n", version);
        fclose(f);
    }
}

// The release installed.txt names, the formats it reads, and worker.txt's line for it (r2_worker_line). False with
// none.
static bool wu_installed(char version[32], i32 *formats, i32 *n, char *line = 0, i32 line_cap = 0)
{
    char text[512] = {};
    *n = 0;
    if (!read_small(path_join(wu_dir(), L"installed.txt"), text, sizeof text)) return false;
    char *nl = strchr(text, '\n'), *sp = strchr(text, ' ');
    if (!nl || !sp || sp > nl) return false;
    if (line) snprintf(line, line_cap, "%s", nl + 1);
    *nl = *sp = 0;
    snprintf(version, 32, "%s", text);
    for (char *p = sp + 1; *n < 8;) {
        char *end = 0;
        long f = strtol(p, &end, 10);
        if (end == p) break;
        formats[(*n)++] = (i32)f;
        p = *end == ',' ? end + 1 : end;
    }
    return wu_version_ok(version) && *n > 0;
}

// The version a Worker's code names (const WORKER_VERSION = '1.4.0'), "" if none
static void wu_code_version(const char *js, i32 len, char out[32])
{
    out[0] = 0;
    static const char name[] = "WORKER_VERSION";
    const i32 nl = (i32)sizeof name - 1;
    i32 i = 0;
    while (js && i + nl <= len && memcmp(js + i, name, nl)) i++;
    if (!js || i + nl > len) return;
    for (i += nl; i < len && js[i] != '\'' && js[i] != '"' && js[i] != '\n'; i++) {}
    if (i >= len || js[i] == '\n') return;
    char quote = js[i++];
    i32 n = 0;
    while (i + n < len && js[i + n] != quote && js[i + n] != '\n') n++;
    if (i + n < len && js[i + n] == quote && n < 32) snprintf(out, 32, "%.*s", n, js + i);
}

// Whether the release installed.txt names is the Worker running: it is the code deployed (worker.txt) and reads this
// app's page format.
static bool worker_release_installed()
{
    char version[32], line[300];
    i32 formats[8], n;
    return wu_installed(version, formats, &n, line, sizeof line) && wu_reads(formats, n, R2_PAGE_FORMAT) &&
           r2_file_holds(path_join(g_app.paths.config_dir, L"worker.txt"), line);
}

// The version of the Worker running, the installed release's; "" when it isn't known (none installed here)
static void wu_running(char out[32])
{
    i32 formats[8], n;
    if (!worker_release_installed() || !wu_installed(out, formats, &n)) out[0] = 0;
}

static const u8 *wu_keys_fake; // the unit tests' key, 64 bytes, for both names

static void wu_keys(u8 keys[2][64])
{
    memcpy(keys, WORKER_KEYS, sizeof WORKER_KEYS);
    if (wu_keys_fake) {
        memcpy(keys[0], wu_keys_fake, 64);
        memcpy(keys[1], wu_keys_fake, 64);
    }
    wchar_t test_key[160];
    if (update_test_copy_override(L"REKODR_WORKER_KEY", test_key, COUNT(test_key))) {
        char k[160];
        wide_to_utf8(test_key, k, sizeof k);
        if (!unhex(k, keys[0], 64)) memset(keys[0], 0, 64);
        memcpy(keys[1], keys[0], 64);
    }
}

// A GET of a full URL (http only to a test service on this PC, see http_get). Returns the status.
static u32 wu_get_url(const char *url, char **body, i64 *len)
{
    const char *rest = starts_with(url, "https://") ? url + 8 : 0;
    char host[300];
    const char *path;
    if (rest) {
        path = rest + strcspn(rest, "/");
        snprintf(host, sizeof host, "%.*s", (i32)(path - rest), rest);
    } else if (starts_with(url, "http://")) {
        path = url + 7 + strcspn(url + 7, "/");
        snprintf(host, sizeof host, "%.*s", (i32)(path - url), url);
    } else return 0;
    wchar_t whost[300], wpath[1024];
    utf8_to_wide(host, whost, COUNT(whost));
    utf8_to_wide(*path ? path : "/", wpath, COUNT(wpath));
    return http_get(whost, wpath, L"Cache-Control: no-cache\r\n", 0, body, len);
}

static char *(*wu_fetch_fake)(i64 *len, u32 *status); // the unit tests' feed

// The feed's newest release for this app's page format as JSON (malloc'd), or 0; `status` is the answer's (0 for
// none, 404 when no release reads the format)
static char *wu_fetch(i64 *len, u32 *status)
{
    wchar_t test[600];
    char *body = 0, path[64];
    *len = 0;
    snprintf(path, sizeof path, "/v1/worker/latest?format=%d", R2_PAGE_FORMAT);
    if (wu_fetch_fake) {
        body = wu_fetch_fake(len, status);
    } else if (update_test_copy_override(L"REKODR_WORKER_FEED", test, COUNT(test))) {
        char url[700];
        wide_to_utf8(test, url, sizeof url);
        snprintf(url + strlen(url), sizeof url - strlen(url), "%cformat=%d", strchr(url, '?') ? '&' : '?',
                 R2_PAGE_FORMAT);
        *status = wu_get_url(url, &body, len);
    } else if (!is_test_copy() && g_gamedb.service[0]) {
        *status = art_service_get(path, &body, len, 0, false);
    } else *status = 0;
    if (*status != 200) {
        free(body);
        return 0;
    }
    return body;
}

// The Worker's address, without a / at the end
static void wu_base(const R2Conf &c, char *out, i32 cap)
{
    i32 n = (i32)strlen(c.public_url);
    while (n > 0 && c.public_url[n - 1] == '/') n--;
    snprintf(out, cap, "%.*s", n, c.public_url);
}

// The checks after a deploy: /_check names `version`, then a playing clip's page loads as one. Returns the check
// that failed ("route" or "page") with its status, or 0 when both pass. A new Worker takes a few seconds to reach
// every place, so a check that sees the old one asks again.
static const char *wu_check(const R2Conf &c, const char *version, u32 *status)
{
    char base[300], url[400], want[64];
    wu_base(c, base, sizeof base);
    snprintf(url, sizeof url, "%s/_check", base);
    snprintf(want, sizeof want, "\"version\":\"%s\"", version);
    bool route = false;
    for (i32 attempt = 0; attempt < 8 && !route && !g_wu.stop; attempt++) {
        if (attempt && !wait_unless(&g_wu.stop, 4000)) break;
        char *body = 0;
        i64 len = 0;
        *status = wu_get_url(url, &body, &len);
        route = *status == 200 && body && strstr(body, "\"rekodr\":\"clips\"") && strstr(body, want);
        free(body);
    }
    if (!route) return "route";
    char id[R2_KEY_MAX] = "";
    AcquireSRWLockShared(&g_r2.lock);
    for (i32 i = 0; i < g_r2.count && !id[0]; i++) {
        const R2Share &s = g_r2.shares[i];
        if (r2_share_live(s) && s.page_w && !s.paused && !s.moving && starts_with(s.key, "rekodr/"))
            snprintf(id, sizeof id, "%.*s", (i32)strcspn(s.key + 7, "/"), s.key + 7);
    }
    ReleaseSRWLockShared(&g_r2.lock);
    *status = 200;
    if (!id[0]) return 0;
    snprintf(url, sizeof url, "%s/%s", base, id);
    char *body = 0;
    i64 len = 0;
    *status = wu_get_url(url, &body, &len);
    bool page = *status == 200 && body && strstr(body, "<video") && strstr(body, "og:title") && strstr(body, "</html>");
    free(body);
    return page ? 0 : "page";
}

// Whether the player allows a failure's report: its own switch on, and "Look up games online", which holds every
// report off
static bool wu_report_allowed(const Config &c) { return c.worker_reports && c.game_lookup; }

static void wu_report(const char *worker, const char *back_to, const char *check, u32 status)
{
    if (!wu_report_allowed(g_app.config) || is_test_copy() || !g_gamedb.service[0]) return;
    char json[200];
    snprintf(json, sizeof json, "{\"worker\":\"%s\",\"back_to\":\"%s\",\"app\":\"%s\",\"check\":\"%s\",\"status\":%u}",
             worker, back_to, REKODR_VERSION, check, (unsigned)status);
    u32 answer = tel_post("/v1/workerreport", json);
    log_line("worker: the report of %s's failed %s check sent (%u)", worker, check, (unsigned)answer);
}

static bool wu_deploy(const R2Conf &c, const char *token, const R2WorkerPart *parts, char *why, i32 cap)
{
    if (r2_status().state == R2_SETUP_BUSY) return snprintf(why, cap, "sharing is being set up"), false;
    AcquireSRWLockShared(&g_r2.lock);
    i32 plan = g_r2.workers_paid > 0 ? 1 : g_r2.workers_paid < 0 ? 0 : -1; // as the Worker's cron last read it
    ReleaseSRWLockShared(&g_r2.lock);
    if (plan < 0) plan = r2_count_deployed(c) == 1 ? 0 : -1; // not read yet: the day count stays as it is
    return r2_worker_deploy(c, token, parts, 2, false, plan, why, cap);
}

static void wu_parts(const WorkerRelease &r, R2WorkerPart parts[2])
{
    parts[0] = {"worker.js", "application/javascript+module", r.js, r.js_len};
    parts[1] = {"player.txt", "text/plain", r.player, r.player_len};
}

// installed.txt for a release deployed to `c` and checked: "<version> <formats>\n" and worker.txt's line for it
static void wu_write_installed(const R2Conf &c, const WorkerRelease &r)
{
    char text[512];
    R2WorkerPart parts[2];
    wu_parts(r, parts);
    i32 n = snprintf(text, sizeof text, "%s ", r.version);
    for (i32 i = 0; i < r.format_count; i++) n += snprintf(text + n, sizeof text - n, "%s%d", i ? "," : "", r.formats[i]);
    n += snprintf(text + n, sizeof text - n, "\n");
    if (!r2_worker_line(c, parts, 2, text + n, sizeof text - n)) return;
    SHCreateDirectoryExW(0, wu_dir().s, 0);
    write_whole_file(path_join(wu_dir(), L"installed.txt").s, text);
}

// Puts the last version that passed back after `failed` did: good.json's release when it still qualifies. With none,
// the failed one stays up. Writes the version it went back to in `back_to` ("" if none went back).
static void wu_roll_back(const R2Conf &c, const char *token, const char *failed, char back_to[32])
{
    back_to[0] = 0;
    u8 keys[2][64];
    wu_keys(keys);
    char why[300];
    i64 len = 0;
    char *json = read_file(path_join(wu_dir(), L"good.json").s, &len);
    WorkerRelease good = {};
    bool have = json && wu_parse(json, len, keys, &good, why, sizeof why) && strcmp(good.version, failed) &&
                wu_reads(good.formats, good.format_count, R2_PAGE_FORMAT);
    free(json);
    if (!have) {
        log_line("worker: no version that passed is kept here, so %s stays up", failed);
        return;
    }
    R2WorkerPart parts[2];
    wu_parts(good, parts);
    const char *version = good.version;
    u32 status = 0;
    if (!wu_deploy(c, token, parts, why, sizeof why)) {
        log_line("worker: couldn't put %s back: %s", version, why);
    } else if (const char *check = wu_check(c, version, &status)) {
        log_line("worker: %s, put back, failed its %s check too (%u)", version, check, (unsigned)status);
    } else {
        snprintf(back_to, 32, "%s", version);
        r2_worker_mark(c, parts, 2);
        wu_write_installed(c, good);
        log_line("worker: back to %s", version);
    }
    wu_release_free(&good);
}

// Deploys and checks a release with `token`, the sign-in's access token; on a failure puts the last good version
// back, never tries this one again here and reports it. The feed's `json` is kept as good.json when it passes.
// False with `why` when it didn't go up or failed its check.
static bool wu_install(const WorkerRelease &r, const char *json, const char *token, char *why, i32 cap)
{
    R2Conf c;
    char running[32];
    if (!r2_ready() || !r2_conf(&c) || !c.public_url[0])
        return snprintf(why, cap, "Cloudflare sharing isn't set up"), false;
    wu_running(running);
    R2WorkerPart parts[2];
    wu_parts(r, parts);
    log_line("worker: installing %s over %s", r.version, running);
    bool ok = false;
    if (!wu_deploy(c, token, parts, why, cap)) {
        // Nothing changed on the account: the Worker running stays, and the next sign-in tries again
        log_line("worker: couldn't deploy %s: %s", r.version, why);
        wu_report(r.version, running, "deploy", 0);
    } else {
        u32 status = 0;
        const char *check = wu_check(c, r.version, &status);
        if (!check) {
            ok = true;
            SHCreateDirectoryExW(0, wu_dir().s, 0);
            write_whole_file(path_join(wu_dir(), L"good.json").s, json);
            wu_write_installed(c, r);
            r2_worker_mark(c, parts, 2);
            AcquireSRWLockExclusive(&g_wu.lock);
            snprintf(g_wu.note, sizeof g_wu.note, "Clip pages updated%s%s", r.note[0] ? ": " : "", r.note);
            g_wu.fix[0] = 0;
            ReleaseSRWLockExclusive(&g_wu.lock);
            log_line("worker: %s installed and checked", r.version);
        } else {
            log_line("worker: %s failed its %s check (%u), putting the last good version back", r.version, check,
                     (unsigned)status);
            wu_mark_failed(r.version);
            char back_to[32];
            wu_roll_back(c, token, r.version, back_to);
            wu_report(r.version, back_to, check, status);
            snprintf(why, cap, "the new version failed its check, so %s went back", back_to[0] ? back_to : "nothing");
        }
    }
    return ok;
}

static void worker_setup_free();

static struct {
    WorkerRelease r;
    char *json; // the release as the feed gave it
} g_wu_setup; // the release setup puts up, from worker_setup_release to worker_setup_free

// The release setup puts up (r2_worker_setup), in `parts`: the feed's newest for this app's page format, whatever its
// stage, so a setup starts on the newest Worker there is. 1 with it, 0 when the feed has none for this format (the
// app is too old) and -1 when the feed can't be read or its release is refused. worker_setup_keep marks it installed
// once it's up; worker_setup_free ends it.
static i32 worker_setup_release(R2WorkerPart parts[2])
{
    worker_setup_free();
    wchar_t test[600];
    if (!wu_fetch_fake && !update_test_copy_override(L"REKODR_WORKER_FEED", test, COUNT(test)) && !g_gamedb.service[0]) {
        log_line("worker: setup has no Worker: " APP_NAME "'s service is off");
        return -2;
    }
    i64 len = 0;
    u32 status = 0;
    char *json = wu_fetch(&len, &status);
    if (!json) {
        log_line("worker: setup has no Worker: the feed %s", status == 404 ? "has none for this app's page format"
                                                             : status   ? "answered with an error"
                                                                        : "couldn't be reached");
        if (status) log_line("worker: the feed answered %u", (unsigned)status);
        return status == 404 ? 0 : -1;
    }
    u8 keys[2][64];
    wu_keys(keys);
    char why[300];
    WorkerRelease r;
    if (!wu_parse(json, len, keys, &r, why, sizeof why)) {
        log_line("worker: setup has no Worker: the feed's release is refused: %s", why);
        free(json);
        return -1;
    }
    if (!wu_reads(r.formats, r.format_count, R2_PAGE_FORMAT)) {
        log_line("worker: setup has no Worker: the feed's %s doesn't read page format %d", r.version, R2_PAGE_FORMAT);
        wu_release_free(&r);
        free(json);
        return 0;
    }
    g_wu_setup.r = r;
    g_wu_setup.json = json;
    wu_parts(r, parts);
    log_line("worker: setup puts up %s, the feed's newest for page format %d", r.version, R2_PAGE_FORMAT);
    return 1;
}

// The release setup put up to `c`, kept as the one installed here (good.json, installed.txt)
static void worker_setup_keep(const R2Conf &c)
{
    if (!g_wu_setup.json) return;
    SHCreateDirectoryExW(0, wu_dir().s, 0);
    write_whole_file(path_join(wu_dir(), L"good.json").s, g_wu_setup.json);
    wu_write_installed(c, g_wu_setup.r);
}

static void worker_setup_free()
{
    wu_release_free(&g_wu_setup.r);
    free(g_wu_setup.json);
    g_wu_setup = {};
}

static void r2_wjob_ask(u8 job); // r2/tasks.cpp
static void r2_wjob_sign_in();   // r2/mainthread.cpp

// One check of the feed. A release to install waits for a sign-in (r2_wjob_ask) unless `bearer`, the sign-in's
// access token, is given: then it's installed. `install`: the Update button asked for the fix release. False with
// `why` only when a release was to be installed with `bearer` and didn't go up or failed its check.
static bool wu_check_once(bool install, const char *bearer, char *why, i32 cap)
{
    i64 len = 0;
    u32 status = 0;
    char *json = wu_fetch(&len, &status);
    if (!json) {
        if (status == 404) {
            log_line("worker: the feed has no release for page format %d", R2_PAGE_FORMAT);
            AcquireSRWLockExclusive(&g_wu.lock);
            str_set(g_wu.note, R2_TOO_OLD);
            ReleaseSRWLockExclusive(&g_wu.lock);
        } else if (status) log_line("worker: the release feed answered %u", (unsigned)status);
        if (bearer && status == 404) snprintf(why, cap, "%s", R2_TOO_OLD);
        else if (bearer) snprintf(why, cap, "Couldn't read the new version (%u): try again", (unsigned)status);
        return !bearer;
    }
    u8 keys[2][64];
    wu_keys(keys);
    char running[32], refused[300];
    bool ok = true;
    WorkerRelease r;
    if (!wu_parse(json, len, keys, &r, refused, sizeof refused))
        log_line("worker: the release is refused: %s", refused);
    else {
        wu_running(running);
        bool auto_on = g_app.config.clip_updates == CLIP_UPDATES_AUTO;
        if (update_compare(r.version, running) <= 0) {
            AcquireSRWLockExclusive(&g_wu.lock);
            g_wu.fix[0] = 0;
            ReleaseSRWLockExclusive(&g_wu.lock);
        } else if (!wu_reads(r.formats, r.format_count, R2_PAGE_FORMAT)) {
            log_line("worker: %s doesn't read page format %d", r.version, R2_PAGE_FORMAT);
        } else if (wu_failed(r.version)) {
            log_line("worker: %s failed here before, so it isn't installed", r.version);
        } else if (auto_on && wu_stage_place() >= r.stage) {
            log_line("worker: %s is out to %d%% of players, not yet this PC", r.version, r.stage);
        } else if ((auto_on || install) && bearer) {
            ok = wu_install(r, json, bearer, why, cap);
        } else if (auto_on || install) {
            AcquireSRWLockExclusive(&g_wu.lock);
            str_set(g_wu.ready, r.version);
            str_set(g_wu.ready_note, r.note);
            ReleaseSRWLockExclusive(&g_wu.lock);
            r2_wjob_ask(R2_WJ_RELEASE);
        } else if (r.fix) {
            AcquireSRWLockExclusive(&g_wu.lock);
            str_set(g_wu.fix, r.version);
            str_set(g_wu.ready, r.version);
            str_set(g_wu.ready_note, r.note);
            ReleaseSRWLockExclusive(&g_wu.lock);
        }
        wu_release_free(&r);
    }
    free(json);
    return ok;
}

static DWORD WINAPI wu_thread(void *)
{
    DWORD wait = 2 * 60 * 1000;
    while (!g_wu.stop) {
        WaitForSingleObject(g_wu.wake, wait);
        if (g_wu.stop) break;
        if (!g_app.config.setup_done) continue; // nothing is asked until the first-run setup is finished or skipped
        char why[300];
        if (r2_ready()) wu_check_once(false, 0, why, sizeof why);
        wait = 4 * 3600 * 1000;
    }
    return 0;
}

// From main at start. Each check asks the service as art_service names it then (none, nothing is asked); a test
// copy asks only its REKODR_WORKER_FEED.
static void workerupd_start()
{
    wchar_t test[600];
    if (g_wu.thread || (is_test_copy() && !update_test_copy_override(L"REKODR_WORKER_FEED", test, COUNT(test)))) return;
    InitializeSRWLock(&g_wu.lock);
    g_wu.wake = CreateEventW(0, FALSE, FALSE, 0);
    g_wu.thread = CreateThread(0, 0, wu_thread, 0, 0, 0);
}

static void workerupd_stop()
{
    if (!g_wu.thread) return;
    InterlockedExchange(&g_wu.stop, 1);
    SetEvent(g_wu.wake);
    if (WaitForSingleObject(g_wu.thread, 5000) != WAIT_OBJECT_0) return;
    CloseHandle(g_wu.thread);
    CloseHandle(g_wu.wake);
    g_wu.thread = g_wu.wake = 0;
}

// The top bar's line after an install, and whether a fix release waits for Update. UI thread.
static bool workerupd_note(char *out, i32 cap)
{
    if (!g_wu.thread) return false;
    AcquireSRWLockShared(&g_wu.lock);
    snprintf(out, cap, "%s", g_wu.note);
    ReleaseSRWLockShared(&g_wu.lock);
    return out[0] != 0;
}

static void workerupd_note_seen()
{
    AcquireSRWLockExclusive(&g_wu.lock);
    g_wu.note[0] = 0;
    ReleaseSRWLockExclusive(&g_wu.lock);
}

static bool workerupd_fix_waiting()
{
    if (!g_wu.thread) return false;
    AcquireSRWLockShared(&g_wu.lock);
    bool waiting = g_wu.fix[0] != 0;
    ReleaseSRWLockShared(&g_wu.lock);
    return waiting;
}

// The release waiting for a sign-in, in a line for the player: "Worker update ready: <version>, <note>". False
// when none is known.
static bool workerupd_ready(char *out, i32 cap)
{
    AcquireSRWLockShared(&g_wu.lock);
    bool known = g_wu.ready[0] != 0;
    if (known && g_wu.ready_note[0]) snprintf(out, cap, "Worker update ready: %s, %s", g_wu.ready, g_wu.ready_note);
    else if (known) snprintf(out, cap, "Worker update ready: %s", g_wu.ready);
    ReleaseSRWLockShared(&g_wu.lock);
    return known;
}

// The Update button: a sign-in, which fetches the fix release again and installs it (worker_release_install). UI
// thread.
static void workerupd_install_fix()
{
    AcquireSRWLockExclusive(&g_wu.lock);
    g_wu.fix[0] = 0;
    ReleaseSRWLockExclusive(&g_wu.lock);
    r2_wjob_ask(R2_WJ_RELEASE);
    r2_wjob_sign_in();
}

// For the sign-in of the Worker's changes (r2_run_wjobs): the feed read again and the newest release that qualifies
// installed with `bearer`, the sign-in's access token. True when it went up or there was none to install.
static bool worker_release_install(const char *bearer, char *why, i32 cap)
{
    why[0] = 0;
    return wu_check_once(true, bearer, why, cap);
}

// Deploys the installed release (good.json's, the version installed.txt names) again with `bearer`, the sign-in's
// access token, for r2.cpp when the Worker's day count must follow a change of the account's plan
// (r2_worker_recount). False with `why` when it isn't kept or didn't deploy.
static bool worker_release_redeploy(const R2Conf &c, const char *bearer, char *why, i32 cap)
{
    why[0] = 0;
    u8 keys[2][64];
    wu_keys(keys);
    char version[32];
    i32 formats[8], n;
    i64 len = 0;
    char *json = read_file(path_join(wu_dir(), L"good.json").s, &len);
    WorkerRelease r = {};
    bool ok = json && wu_installed(version, formats, &n) && wu_parse(json, len, keys, &r, why, cap) &&
              !strcmp(r.version, version);
    free(json);
    if (!ok && !why[0]) snprintf(why, cap, "the installed release isn't kept");
    if (ok) {
        R2WorkerPart parts[2];
        wu_parts(r, parts);
        ok = wu_deploy(c, bearer, parts, why, cap);
    }
    wu_release_free(&r);
    return ok;
}
