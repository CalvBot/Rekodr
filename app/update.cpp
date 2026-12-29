// Updating itself. A background thread asks for the newest release a minute after start (on a first start, a
// minute after the setup is finished or skipped) and then once a day.
// When it is a newer version, the thread downloads that setup into the cache's Updates, checking its size and SHA-256,
// and unpacks its payload into its version folder beside this exe (install.cpp). The update is then ready:
// update_status() gives its version, and update_apply() swaps the setup in as rekodr.exe and restarts. A verified
// download keeps its release's signed lines beside it (rekodr-<version>.exe.sig), so every later start finds it ready
// at once, checked again, until it's swapped in (update_restore).
// It swaps in when Update is pressed, or with "Install updates while I'm away" on once nobody is at the PC
// (update_away_tick).
//
// The check reads the newest release from Rekodr's service (GET /v1/app/latest, GitHub's names for the fields below,
// loaded into the service when a release is published) while "Use Rekodr's service" is on, and from GitHub's release
// API (UPDATE_API_URL) while it is off or doesn't answer with a release, so the service never holds an update back.
// The download always comes from GitHub, and only a release the key signed counts, so the service can't hand out an
// update of its own. The version is tag_name without its "v"; the url, size and sha256 are the rekodr-setup.exe
// asset's browser_download_url, size and digest ("sha256:<hex>"). The release notes carry the signature in an HTML
// comment, <!-- rekodr-sig <128 hex digits> -->: an ECDSA P-256 signature (r then s) over the SHA-256 of these lines,
// each ending in a LF:
//   version 0.3.0
//   url https://github.com/CalvBot/Rekodr/releases/download/v0.3.0/rekodr-setup.exe
//   size 3502080
//   sha256 <64 hex digits>
// The public key is built in (UPDATE_PUBLIC_KEY), so a release only counts if release.ps1 signed it with the release
// key, and the exe only if it matches the signed size and hash. A check that fails (GitHub's 403 or 429 once an
// address has used its 60 requests an hour, no network, an unsigned release) is logged and waits for the next one.
//
// For tests, a test copy (REKODR_HOME) may set REKODR_UPDATE_API (an https URL, or http on this PC, answering
// like the API) and REKODR_UPDATE_KEY (the public key, 128 hex digits, X then Y). `rekodr.exe update-check` runs
// one check and download in the foreground, logs what happened and exits 0 when an update was made ready;
// `update-check apply` also swaps it in (a test copy doesn't start the new exe, which would open its window).

// The newest release of CalvBot/Rekodr. Its asset's browser_download_url redirects to GitHub's file host, which
// WinHTTP follows (https to https only).
static const wchar_t UPDATE_API_URL[] = L"https://api.github.com/repos/CalvBot/Rekodr/releases/latest";
static const char UPDATE_SERVICE_PATH[] = "/v1/app/latest";
static const char UPDATE_ASSET[] = "rekodr-setup.exe";
// The release key's public half, X then Y (the private half signs in release.ps1)
static const u8 UPDATE_PUBLIC_KEY[64] = {
    0xa7, 0x8f, 0xe3, 0x41, 0xe9, 0x06, 0xc5, 0xb1, 0x48, 0x1d, 0xac, 0x67, 0x02, 0xda, 0x3e, 0x4b,
    0xec, 0xf9, 0xc9, 0x16, 0x92, 0x5a, 0xd8, 0xe0, 0x8d, 0x80, 0xc0, 0x7c, 0xd3, 0x56, 0xb6, 0x9f,
    0xcf, 0xba, 0x09, 0x84, 0xfa, 0xcb, 0xc5, 0x76, 0xf0, 0x4c, 0xed, 0xc1, 0x93, 0xf8, 0xfe, 0x75,
    0x27, 0xd6, 0x5f, 0xaa, 0x43, 0x13, 0xe9, 0x76, 0x7e, 0xef, 0xda, 0x4c, 0x8d, 0x9d, 0x4b, 0x9e,
};
static const i64 UPDATE_MAX_EXE = 64ll << 20;

enum UpdateState : LONG { UPDATE_IDLE, UPDATE_CHECKING, UPDATE_DOWNLOADING, UPDATE_READY, UPDATE_FAILED };

struct Update {
    volatile LONG state;
    char version[32]; // the ready version, set before state turns UPDATE_READY
    Path exe;         // the downloaded exe
    char error[160];
    bool newest;      // the last check found this version is the newest
    bool held;        // the last check found a newer one and left its download until no game is played
    bool refused;     // the last check's feed or download got no answer, or one other than 200 (403, 429): update_get
    HANDLE thread, wake;
    volatile LONG stop;
};
static Update g_update;
static u64 g_update_started_ms;           // when this copy, started by an update, began; 0 otherwise
static const u32 UPDATE_TRIAL_MS = 60000; // on trial, a crash this soon after a start puts the old exe back

// A version an update started is on trial until it has run for a minute and recorded for 30 s on end; until then the
// version before it is kept. It goes back when main crashes in its first minute (update_rollback), or when its
// recorder keeps crashing (update_recorder_ended). A trial that can't tell (recording off or paused, no monitor, the
// setup not done, the buffer's drive missing, quit early) goes on at the next start (TRIAL_FILE), for a day: going
// back also takes the settings, the links' list and the sessions back to the day of the update.
// TRIAL_SWAP: one thread is putting the exe before back; TRIAL_BACK: it's there, and this version only ends.
enum UpdateTrial : LONG { TRIAL_NONE, TRIAL_OPEN, TRIAL_PASSED, TRIAL_SWAP, TRIAL_BACK };
static volatile LONG g_update_trial;
static volatile LONG g_update_works;     // the recorder has recorded for UPDATE_RECORDED_MS on end
static i64 g_update_since;               // when the update's first start was
static i32 g_update_crashes;             // the recorder's in a row (the supervisor's thread)
static i32 g_update_missing;             // and those for want of FFmpeg's files
static char g_update_back_why[160];      // why it goes back, set before TRIAL_BACK's quit
static u32 UPDATE_RECORDED_MS = 30000;   // tests shorten it
static const i64 UPDATE_TRIAL_MAX_US = 86400 * 1000000ll;
static const wchar_t TRIAL_FILE[] = L"trial.txt"; // in update_kept_dir: the version, g_update_since, the Data folder

struct UpdateManifest {
    char version[32];
    char url[512];
    i64 size;
    char sha256[65];
    char sig[130]; // the signature over the lines above, 128 hex digits
};

static bool update_fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_update.error, sizeof g_update.error, fmt, ap);
    va_end(ap);
    log_line("update: %s", g_update.error);
    InterlockedExchange(&g_update.state, UPDATE_FAILED);
    return false;
}

// "0.12.3" against "0.9.0": -1, 0 or 1, number by number. A pre-release ("0.5.0-beta.2") comes before its release
// and is ordered by its parts after the '-', a number below a word, each number by its value, a word by its letters,
// a shorter one first when the rest is the same. Anything from a '+' on is left out.
static i32 update_compare(const char *a, const char *b)
{
    while ((*a && *a != '-' && *a != '+') || (*b && *b != '-' && *b != '+')) {
        // a side already at its '-' counts as 0 here, never as a minus sign
        long x = isdigit((u8)*a) ? strtol(a, (char **)&a, 10) : 0, y = isdigit((u8)*b) ? strtol(b, (char **)&b, 10) : 0;
        if (x != y) return x < y ? -1 : 1;
        if (*a == '.') a++;
        if (*b == '.') b++;
        if ((*a && !isdigit((u8)*a) && *a != '-' && *a != '+') || (*b && !isdigit((u8)*b) && *b != '-' && *b != '+'))
            break;
    }
    bool pa = *a == '-', pb = *b == '-';
    if (pa != pb) return pa ? -1 : 1;
    if (!pa) return 0;
    a++, b++;
    for (;;) {
        bool ea = !*a || *a == '+', eb = !*b || *b == '+';
        if (ea || eb) return ea && eb ? 0 : ea ? -1 : 1;
        size_t la = strcspn(a, ".+"), lb = strcspn(b, ".+");
        bool na = la && strspn(a, "0123456789") >= la, nb = lb && strspn(b, "0123456789") >= lb;
        if (na != nb) return na ? -1 : 1;
        if (na) {
            long long x = _strtoi64(a, 0, 10), y = _strtoi64(b, 0, 10);
            if (x != y) return x < y ? -1 : 1;
        } else {
            i32 c = strncmp(a, b, la < lb ? la : lb);
            if (c) return c < 0 ? -1 : 1;
            if (la != lb) return la < lb ? -1 : 1;
        }
        a += la + (a[la] == '.');
        b += lb + (b[lb] == '.');
    }
}

static bool update_test_copy_override(const wchar_t *name, wchar_t *out, i32 cap)
{
    out[0] = 0;
    return is_test_copy() && GetEnvironmentVariableW(name, out, cap) && out[0];
}

// Where update_get puts a 200's body, and why it stopped taking it.
struct UpdateGot {
    i64                total, max;
    char              *body;
    FILE              *file;
    BCRYPT_HASH_HANDLE hash;
    const char        *why;
};

// A check the player didn't ask for downloads and unpacks only while no game is played: a game that starts or comes to
// the front meanwhile stops it (update_game_stop), and the check waits for the game to end (`held`).
static bool g_update_unasked;   // the check running now is the thread's, not Check for updates' or Update now's
static bool g_update_game_stop; // and a game stopped its download or unpack
static bool update_game_on() { return g_app.audio.game.s[0] != 0; }
static bool update_game_stop()
{
    if (g_update_unasked && update_game_on()) g_update_game_stop = true;
    return g_update_game_stop;
}

static bool update_take(HttpRequest &q, const void *data, DWORD n)
{
    UpdateGot &g = *(UpdateGot *)q.ctx;
    if (q.status != 200) return true;
    if (g.file && update_game_stop()) return false; // the download stops; its .part goes
    if (g.total + n > (g.file ? g.max : g.max - 1)) return g.why = "sent too much", false;
    if (g.file) {
        if (fwrite(data, 1, n, g.file) != n) return g.why = "the disk is full", false;
        BCryptHashData(g.hash, (PUCHAR)data, n, 0);
    } else {
        memcpy(g.body + g.total, data, n);
    }
    g.total += n;
    return true;
}

// Tests: update_get takes this test copy for the real Rekodr, which fetches only https addresses
static bool g_update_as_real;

// GETs a URL, sending `headers` (CRLF-separated, or 0) as well. With `file` the body streams there (at most `max`
// bytes, hashed into `hash`); otherwise it goes into `body` (at most max - 1 bytes, 0-terminated). Returns the body's
// length, or -1 after update_fail. No answer, or a status other than 200, also sets g_update.refused; a full disk or
// a body over `max` doesn't.
static i64 update_get(const char *url, const wchar_t *headers, i64 max, char *body, FILE *file,
                      BCRYPT_HASH_HANDLE hash)
{
    HttpRequest q = {};
    wchar_t host[256], path[3072];
    bool plain_ok = is_test_copy() && !g_update_as_real;
    if (!http_url_split(url, q, host, COUNT(host), path, COUNT(path)) || (q.plain && !plain_ok))
        return update_fail("not an https address: %s", url), -1;
    UpdateGot g = {0, max, body, file, hash, 0};
    q.method = L"GET";
    q.headers = headers;
    q.agent = L"Rekodr/" REKODR_VERSION;
    q.timeouts[0] = q.timeouts[1] = 15000, q.timeouts[2] = 30000, q.timeouts[3] = 60000;
    q.take = update_take;
    q.ctx = &g;
    q.stop = &g_update.stop;
    u32 status = http_request(q);
    if (g.why) return update_fail("%ls %s", host, g.why), -1;
    if (g_update.stop || g_update_game_stop) return -1;
    if (!status) return g_update.refused = true, update_fail("couldn't reach %ls (error %d)", host, (int)q.error), -1;
    if (status != 200) return g_update.refused = true, update_fail("%ls answered %u", host, (unsigned)status), -1;
    if (body) body[g.total] = 0;
    return g.total;
}

// The key releases are signed with: the built-in one, or a test copy's REKODR_UPDATE_KEY
static bool update_key(u8 key[64])
{
    memcpy(key, UPDATE_PUBLIC_KEY, 64);
    wchar_t test_key[160];
    if (update_test_copy_override(L"REKODR_UPDATE_KEY", test_key, COUNT(test_key))) {
        char k[160];
        wide_to_utf8(test_key, k, sizeof k);
        if (!unhex(k, key, 64)) return update_fail("REKODR_UPDATE_KEY isn't 128 hex digits");
    }
    u8 zero[64] = {};
    return memcmp(key, zero, 64) ? true : update_fail("no release key is built in");
}

// The signature (128 hex digits) over `text`, against `key`
static bool update_signed(const char *text, const char *sig_hex, const u8 key[64])
{
    u8 sig[64];
    if (!unhex(sig_hex, sig, 64)) return update_fail("the release's signature isn't 128 hex digits");
    return p256_verify(text, sig, key) ? true : update_fail("the release's signature doesn't match the release key");
}

// Whether `m`'s signature covers its version, url, size and sha256, against `key`. False after update_fail.
static bool update_manifest_signed(const UpdateManifest &m, const u8 key[64])
{
    char text[700];
    snprintf(text, sizeof text, "version %s\nurl %s\nsize %lld\nsha256 %s\n", m.version, m.url, (long long)m.size,
             m.sha256);
    return update_signed(text, m.sig, key);
}

// The newest release, from the API's JSON (`len` bytes), its signature checked against `key`. False after
// update_fail.
static bool update_parse(const char *json, i64 len, const u8 key[64], UpdateManifest *m)
{
    *m = {};
    char tag[40];
    if (!json_path(json, len, "tag_name", tag, sizeof tag) || tag[0] != 'v' || !tag[1])
        return update_fail("the release has no v<version> tag");
    str_set(m->version, tag + 1);
    Json j = {json, json + len};
    if (!j_find(&j, "assets") || !j_eat(&j, '[')) return update_fail("the release has no assets");
    while (!m->url[0] && j.p < j.end && !j_eat(&j, ']')) {
        j_ws(&j);
        const char *asset = j.p;
        j_skip(&j);
        if (j.p == asset) break;
        char name[64], size[24], digest[80];
        i64 n = j.p - asset;
        j_eat(&j, ',');
        if (!json_path(asset, n, "name", name, sizeof name) || strcmp(name, UPDATE_ASSET)) continue;
        if (!json_path(asset, n, "browser_download_url", m->url, sizeof m->url) ||
            !json_path(asset, n, "size", size, sizeof size) || !json_path(asset, n, "digest", digest, sizeof digest) ||
            !starts_with(digest, "sha256:") || strlen(digest) != 71)
            return update_fail("the release's %s has no url, size or sha256 digest", UPDATE_ASSET);
        m->size = _strtoi64(size, 0, 10);
        str_set(m->sha256, digest + 7);
    }
    if (!m->url[0]) return update_fail("the release has no %s", UPDATE_ASSET);
    if (m->size <= 0 || m->size > UPDATE_MAX_EXE)
        return update_fail("the release's %s is %lld bytes", UPDATE_ASSET, (long long)m->size);
    static char notes[1 << 16];
    const char *mark = "<!-- rekodr-sig ";
    char *at = json_path(json, len, "body", notes, sizeof notes) ? strstr(notes, mark) : 0;
    char sig[130] = {};
    if (!at || sscanf_s(at + strlen(mark), "%129[0-9a-fA-F]", sig, (unsigned)sizeof sig) != 1)
        return update_fail("the release isn't signed");
    str_set(m->sig, sig);
    return update_manifest_signed(*m, key);
}

// A file next to this exe
static Path update_beside(const wchar_t *name)
{
    Path p = {};
    GetModuleFileNameW(0, p.s, MAX_PATH);
    if (wchar_t *slash = wcsrchr(p.s, L'\\')) wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - p.s), name);
    return p;
}

// The version that crashed here after an update, which isn't fetched again: <local>\update-skip.txt, outside the
// cache so clearing it doesn't bring that version back
static Path update_skip_file() { return path_join(g_app.paths.local_dir, L"update-skip.txt"); }

// Whether `version` crashed here after an update (update_skip_file)
static bool update_skipped(const char *version)
{
    char skip[32] = {};
    if (FILE *f = _wfopen(update_skip_file().s, L"r")) {
        if (!fgets(skip, sizeof skip, f)) skip[0] = 0;
        fclose(f);
    }
    skip[strcspn(skip, "\r\n")] = 0;
    return skip[0] && !strcmp(skip, version);
}

// A verified download's record beside it in the cache's Updates, rekodr-<version>.exe.sig: the lines its release's
// signature covers, then "sig <128 hex>". With it a later start makes the download ready again without asking the
// feed (update_restore), and Clear cache keeps it with the download.
static Path update_record_path(const Path &exe)
{
    Path p = exe;
    wcscat_s(p.s, L".sig");
    return p;
}

static void update_record_write(const Path &exe, const UpdateManifest &m)
{
    FILE *f = _wfopen(update_record_path(exe).s, L"wb");
    bool ok = f && fprintf(f, "version %s\nurl %s\nsize %lld\nsha256 %s\nsig %s\n", m.version, m.url, (long long)m.size,
                           m.sha256, m.sig) > 0;
    if (f && fclose(f)) ok = false;
    if (!ok) log_line("update: couldn't write %ls", update_record_path(exe).s);
}

static bool update_record_read(const Path &file, UpdateManifest *m)
{
    *m = {};
    i64 n = 0;
    char *text = read_file(file.s, &n);
    if (!text) return false;
    bool ok = n < 2048;
    for (char *line = text, *nl; ok && (nl = strchr(line, '\n')) != 0; line = nl + 1) {
        *nl = 0;
        if (starts_with(line, "version ")) str_set(m->version, line + 8);
        else if (starts_with(line, "url ")) str_set(m->url, line + 4);
        else if (starts_with(line, "size ")) m->size = _strtoi64(line + 5, 0, 10);
        else if (starts_with(line, "sha256 ")) str_set(m->sha256, line + 7);
        else if (starts_with(line, "sig ")) str_set(m->sig, line + 4);
    }
    free(text);
    return ok && m->version[0] && m->url[0] && m->size > 0 && m->sha256[0] && m->sig[0];
}

// The SHA-256 of a file as 64 hex digits; false when it can't be read
static bool update_file_sha256(const Path &file, char hex[65])
{
    FILE *f = _wfopen(file.s, L"rb");
    if (!f) return false;
    BCRYPT_ALG_HANDLE alg = 0;
    BCRYPT_HASH_HANDLE hash = 0;
    const size_t CHUNK = 1 << 20;
    u8 *buf = (u8 *)malloc(CHUNK);
    bool ok = buf && BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, 0, 0)) &&
              BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, 0, 0, 0, 0, 0));
    for (size_t n; ok && (n = fread(buf, 1, CHUNK, f)) > 0;) ok = BCRYPT_SUCCESS(BCryptHashData(hash, buf, (ULONG)n, 0));
    if (ok && ferror(f)) ok = false;
    u8 h[32];
    if (ok) ok = BCRYPT_SUCCESS(BCryptFinishHash(hash, h, 32, 0));
    if (ok) hex_of(h, 32, hex);
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    free(buf);
    fclose(f);
    return ok;
}

// A check the player didn't ask for leaves `version`'s download or unpack while a game is played: the next one goes
// once the game ends (update_next_wait, update_thread). What it downloaded and checked stays.
static bool update_hold(const char *version)
{
    log_line("update: %s is out; its download waits until no game is played", version);
    g_update.held = true;
    InterlockedExchange(&g_update.state, UPDATE_IDLE);
    return false;
}

// Makes a download an earlier run verified ready again, without asking the feed: the newest record in the cache's
// Updates (only `want`'s with it) of a version newer than this one that didn't crash here, whose signature still checks
// out against the release key and whose download still has the size and SHA-256 it signs, unpacked beside this exe as
// a fresh download is. A record that doesn't check out goes, with its download. True when an update is ready.
static bool update_restore(const char *want = 0)
{
    Path dir = cache_path(CACHE_UPDATES);
    if (!dir.s[0]) return false;
    UpdateManifest m = {}, got;
    Path record = {};
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(dir, L"rekodr-*.exe.sig").s, &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        Path p = path_join(dir, fd.cFileName);
        if (!update_record_read(p, &got) || update_compare(got.version, REKODR_VERSION) <= 0) continue;
        if (want ? strcmp(got.version, want) : m.version[0] && update_compare(got.version, m.version) <= 0) continue;
        m = got;
        record = p;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (!record.s[0] || update_skipped(m.version)) return false;
    Path exe = {};
    swprintf(exe.s, MAX_PATH, L"%s\\rekodr-%hs.exe", dir.s, m.version);
    u8 key[64];
    char hex[65] = {};
    WIN32_FILE_ATTRIBUTE_DATA a;
    bool ok = !_wcsicmp(update_record_path(exe).s, record.s); // its name is its version's
    if (ok) ok = update_key(key) && update_manifest_signed(m, key);
    if (ok && (!GetFileAttributesExW(exe.s, GetFileExInfoStandard, &a) ||
               (((i64)a.nFileSizeHigh << 32) | a.nFileSizeLow) != m.size))
        ok = update_fail("the kept download of %s isn't the size its release signs", m.version);
    if (ok && (!update_file_sha256(exe, hex) || _stricmp(hex, m.sha256)))
        ok = update_fail("the kept download of %s isn't the one its release signs", m.version);
    if (!ok) {
        DeleteFileW(exe.s);
        DeleteFileW(record.s);
        InterlockedExchange(&g_update.state, UPDATE_IDLE); // quiet: the next check downloads it again
        return false;
    }
    Path here = update_beside(L"");
    here.s[wcslen(here.s) - 1] = 0; // no trailing backslash
    char why[512];
    // Only what its version folder lacks: one unpacked before stays as it is
    t_setup_stop = update_game_stop;
    bool unpacked = setup_unpack(exe.s, here.s, m.version, why, sizeof why, true);
    t_setup_stop = 0;
    if (!unpacked) return g_update_game_stop ? update_hold(m.version) : update_fail("%s", why);
    g_update.exe = exe;
    str_set(g_update.version, m.version);
    InterlockedExchange(&g_update.state, UPDATE_READY);
    log_line("update: %s is ready, downloaded before (%ls)", m.version, exe.s);
    ui_wake();
    return true;
}

// One check, and the download when there's a newer version. True when an update is ready. A check the player didn't
// ask for leaves the download and its unpack while a game is played, or stops them when one starts (`held`).
// Whether the check asks Rekodr's service rather than GitHub: the service is on, and this isn't a test copy or a
// check pointed at a stand-in (`test`)
static bool update_from_service(bool test) { return !test && !is_test_copy() && g_gamedb.service[0]; }

// The service's answer for the newest release into `json` (`cap` bytes): its length, or -1 (logged) when it gave
// none, and GitHub is asked instead
static i64 update_service_get(char *json, i64 cap)
{
    char *body = 0;
    i64 len = 0;
    u32 status = art_service_get(UPDATE_SERVICE_PATH, &body, &len, 0, false);
    i64 n = -1;
    if (status != 200)
        log_line("update: " APP_NAME "'s service answered %u for the newest release, asking GitHub", (unsigned)status);
    else if (!body || len <= 0 || len >= cap)
        log_line("update: " APP_NAME "'s service's release is %lld bytes, asking GitHub", (long long)len);
    else {
        memcpy(json, body, (size_t)len);
        json[len] = 0;
        n = len;
    }
    free(body);
    return n;
}

static bool update_check_once(bool asked)
{
    wchar_t url[600];
    bool test = update_test_copy_override(L"REKODR_UPDATE_API", url, COUNT(url));
    if (!test) {
        if (!UPDATE_RELEASE_BUILD) return update_fail("a dev build doesn't update");
        wcscpy_s(url, UPDATE_API_URL);
    }
    if (!url[0]) return false;
    g_update.error[0] = 0;
    g_update.newest = g_update.held = g_update.refused = false;
    g_update_unasked = !asked;
    g_update_game_stop = false;
    InterlockedExchange(&g_update.state, UPDATE_CHECKING);
    static char json[1 << 16];
    u8 key[64];
    UpdateManifest m;
    char url8[600];
    wide_to_utf8(url, url8, sizeof url8);
    i64 n = update_from_service(test) ? update_service_get(json, sizeof json) : -1;
    if (n < 0) n = update_get(url8, L"Accept: application/vnd.github+json", sizeof json, json, 0, 0);
    if (n < 0 || !update_key(key) || !update_parse(json, n, key, &m)) {
        InterlockedExchange(&g_update.state, UPDATE_IDLE); // quiet: the next check tries again
        return false;
    }
    if (update_compare(m.version, REKODR_VERSION) <= 0) {
        log_line("update: %s is the newest (the release is %s)", REKODR_VERSION, m.version);
        g_update.newest = true;
        InterlockedExchange(&g_update.state, UPDATE_IDLE);
        return false;
    }
    Path dir = cache_path(CACHE_UPDATES), part = {}, exe = {};
    if (update_skipped(m.version)) {
        log_line("update: %s crashed here after an update, so it isn't fetched again", m.version);
        g_update.newest = true;
        InterlockedExchange(&g_update.state, UPDATE_IDLE);
        return false;
    }
    if (update_restore(m.version)) return true; // downloaded and verified before
    if (g_update.held) return false;                // its unpack was stopped by a game
    if (!asked && update_game_on()) return update_hold(m.version);
    SHCreateDirectoryExW(0, dir.s, 0);
    swprintf(exe.s, MAX_PATH, L"%s\\rekodr-%hs.exe", dir.s, m.version);
    swprintf(part.s, MAX_PATH, L"%s.part", exe.s);
    log_line("update: %s is out, downloading it from %s", m.version, m.url);
    InterlockedExchange(&g_update.state, UPDATE_DOWNLOADING);
    BCRYPT_ALG_HANDLE alg = 0;
    BCRYPT_HASH_HANDLE hash = 0;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, 0, 0)) ||
        !BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, 0, 0, 0, 0, 0))) {
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
        return update_fail("SHA-256 isn't available");
    }
    FILE *f = _wfopen(part.s, L"wb");
    i64 got = f ? update_get(m.url, 0, m.size, 0, f, hash) : (update_fail("couldn't write %ls", part.s), -1);
    if (f) fclose(f);
    u8 h[32];
    char hex[65] = {};
    BCryptFinishHash(hash, h, 32, 0);
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    hex_of(h, 32, hex);
    bool ok = got >= 0;
    if (ok && got != m.size) ok = update_fail("got %lld bytes, the release says %lld", (long long)got, (long long)m.size);
    if (ok && _stricmp(hex, m.sha256)) ok = update_fail("the download's sha256 is %s, the release says %s", hex, m.sha256);
    if (ok && !MoveFileExW(part.s, exe.s, MOVEFILE_REPLACE_EXISTING)) ok = update_fail("couldn't rename %ls", part.s);
    if (!ok) {
        DeleteFileW(part.s);
        return g_update_game_stop ? update_hold(m.version) : false;
    }
    update_record_write(exe, m);
    // Its FFmpeg and streamdeck\ go in their version folder beside this exe now; the exe swaps in on apply.
    Path here = update_beside(L"");
    here.s[wcslen(here.s) - 1] = 0; // no trailing backslash
    char why[512];
    t_setup_stop = update_game_stop;
    bool unpacked = setup_unpack(exe.s, here.s, m.version, why, sizeof why);
    t_setup_stop = 0;
    // A game stopped the unpack: the checked download and its record stay, and the next check unpacks it
    if (!unpacked) return g_update_game_stop ? update_hold(m.version) : update_fail("%s", why);
    g_update.exe = exe;
    str_set(g_update.version, m.version);
    InterlockedExchange(&g_update.state, UPDATE_READY);
    log_line("update: %s is ready (%ls)", m.version, exe.s);
    return true;
}

// The update that's ready to swap in, which Clear cache leaves; empty when there's none.
static Path update_ready_file() { return g_update.state == UPDATE_READY ? g_update.exe : Path{}; }

// One check at a time, the thread's or Check for updates'
static volatile LONG g_update_running;

// How long the thread waits after a check: 15 s while a download waits for the game to end, an hour after the feed
// or download was refused or unreachable, else a day
static const DWORD UPDATE_DAY_MS = 24 * 3600 * 1000, UPDATE_RETRY_MS = 3600 * 1000, UPDATE_GAME_MS = 15 * 1000;
static DWORD update_next_wait()
{
    if (g_update.held) return UPDATE_GAME_MS;
    return g_update.refused ? UPDATE_RETRY_MS : UPDATE_DAY_MS;
}

static DWORD WINAPI update_thread(void *)
{
    // A download an earlier run verified is ready at once, with no wait and no download
    if (!InterlockedCompareExchange(&g_update_running, 1, 0)) {
        g_update_unasked = true; // a game in front stops an unpack it needs, as the checks below
        g_update_game_stop = false;
        bool ready = update_restore();
        InterlockedExchange(&g_update_running, 0);
        if (ready) return 0;
    }
    DWORD wait = 60 * 1000;
    while (!g_update.stop) {
        WaitForSingleObject(g_update.wake, wait);
        if (g_update.stop) break;
        if (g_update.state == UPDATE_READY) break; // Check for updates found one
        if (g_update.held && update_game_on()) { // the held download goes once the game ends
            wait = UPDATE_GAME_MS;
            continue;
        }
        if (InterlockedCompareExchange(&g_update_running, 1, 0)) continue; // Check for updates is checking
        bool ready = update_check_once(false);
        InterlockedExchange(&g_update_running, 0);
        if (ready) break;
        wait = update_next_wait();
    }
    return 0;
}

// Check for updates: one check now, on a thread of its own, and what it found. A check already running (the
// thread's) is waited for, and one of its own follows unless that one made an update ready; an update already ready
// is found at once. Its download goes ahead while a game is played.
static volatile LONG g_update_asked; // an UpdateAsked
static SYSTEMTIME g_update_asked_at; // when it answered

static DWORD WINAPI update_asked_thread(void *)
{
    if (g_update.state != UPDATE_READY) {
        while (InterlockedCompareExchange(&g_update_running, 1, 0)) Sleep(100);
        if (g_update.state != UPDATE_READY) update_check_once(true);
        InterlockedExchange(&g_update_running, 0);
    }
    LONG got = g_update.state == UPDATE_READY ? ASKED_FOUND : g_update.newest ? ASKED_NEWEST : ASKED_FAILED;
    if (got == ASKED_FAILED && !g_update.error[0]) str_set(g_update.error, "no answer");
    GetLocalTime(&g_update_asked_at);
    InterlockedExchange(&g_update_asked, got);
    ui_wake();
    return 0;
}

static void update_check_now()
{
    if (InterlockedExchange(&g_update_asked, ASKED_CHECKING) == ASKED_CHECKING) return;
    log_line("update: checking now, as asked");
    HANDLE t = CreateThread(0, 0, update_asked_thread, 0, 0, 0);
    if (t) CloseHandle(t);
    else {
        str_set(g_update.error, "couldn't start the check");
        InterlockedExchange(&g_update_asked, ASKED_FAILED);
    }
}

static LONG update_asked() { return g_update_asked; }

// Update on the About row: a save or share running would be cut off, so the swap waits for them
// (update_after_jobs_tick); a game in front doesn't stop it. A swap that fails says why on the row.
static bool g_update_after_jobs;

// False when the swap failed; the update stays ready while its download is still there, to be pressed again
static bool update_apply_now(bool start_new = true)
{
    if (update_apply(start_new)) return true;
    GetLocalTime(&g_update_asked_at);
    InterlockedExchange(&g_update_asked, ASKED_FAILED);
    if (GetFileAttributesW(g_update.exe.s) != INVALID_FILE_ATTRIBUTES) InterlockedExchange(&g_update.state, UPDATE_READY);
    return false;
}

// Update, on the top bar's chip or the About row. False when it was tried at once and failed: update_last_error says why.
static bool update_press()
{
    if (update_jobs_busy()) {
        g_update_after_jobs = true;
        return true;
    }
    return update_apply_now();
}

// Why the last check, download or swap failed, whatever the state now; "" before any did
static const char *update_last_error() { return g_update.error; }

static bool update_waits_for_jobs() { return g_update_after_jobs; }

// From main's tick: the pressed update once the saves and shares are done
static void update_after_jobs_tick()
{
    if (!g_update_after_jobs || update_jobs_busy()) return;
    g_update_after_jobs = false;
    if (g_update.state == UPDATE_READY) update_apply_now();
}

// The top bar's update chip: its words while a verified update is ready and the player shows the chip (Options >
// About), else false. A game or a save doesn't hide it; pressed during a save, it says it waits for it.
static bool update_chip_text(const Config &c, char *out, i32 cap)
{
    char ver[32];
    if (!c.auto_update || !c.update_chip || !update_status(ver, sizeof ver)) return false;
    if (g_update_after_jobs) snprintf(out, cap, APP_NAME " %s updates after the save", ver);
    else snprintf(out, cap, APP_NAME " %s is downloaded. Update to restart into it", ver);
    return true;
}

// "Install updates while I'm away" (with "Download updates by itself" on): a downloaded update swaps in by itself
// once nobody has touched the keyboard, mouse or a controller for UPDATE_AWAY_MS, no game is running or in front, and
// nothing is saving, sharing or uploading. The download is the update thread's as always; only the install waits for
// this. Each version is tried once a run: one whose swap failed waits for Update.
static const DWORD UPDATE_AWAY_MS = 15 * 60 * 1000;
static const u64 UPDATE_AWAY_EVERY_MS = 10000;
static char g_update_away_tried[32]; // the version update_away_try last let go

// How long since the last input: Windows' (keyboard and mouse) or a controller's at `pad_ms` (GetTickCount64, 0 for
// none seen), whichever is newer
static DWORD update_idle_ms(DWORD input_idle_ms, u64 pad_ms, u64 now)
{
    if (!pad_ms || pad_ms > now) return pad_ms ? 0 : input_idle_ms;
    u64 pad_idle = now - pad_ms;
    return pad_idle < input_idle_ms ? (DWORD)pad_idle : input_idle_ms;
}

// When a controller was last seen in use, by GetTickCount64, 0 for never: XInput's packet number moves with every
// button, trigger and stick, and a controller that comes or goes counts too. Windows' last input doesn't see them.
// Read every UPDATE_AWAY_EVERY_MS, so a change is seen to that much; the first read takes a controller there as used.
static u64 update_pad_seen(u64 now)
{
    static DWORD packet[XUSER_MAX_COUNT];
    static bool there[XUSER_MAX_COUNT];
    static u64 at;
    for (i32 s = 0; s < XUSER_MAX_COUNT; s++) {
        XINPUT_STATE st = {};
        bool on = XInputGetState((DWORD)s, &st) == ERROR_SUCCESS;
        if (on != there[s] || (on && st.dwPacketNumber != packet[s])) at = now;
        there[s] = on;
        packet[s] = on ? st.dwPacketNumber : 0;
    }
    return at;
}

static bool update_away_due(DWORD idle_ms, bool game, bool busy)
{
    return idle_ms >= UPDATE_AWAY_MS && !game && !busy;
}

// Whether the ready update goes now: away (update_away_due), and its version not tried before in this run
static bool update_away_try(DWORD idle_ms, bool game, bool busy)
{
    if (!update_away_due(idle_ms, game, busy) || !strcmp(g_update_away_tried, g_update.version)) return false;
    str_set(g_update_away_tried, g_update.version);
    return true;
}

// From main's tick, every UPDATE_AWAY_EVERY_MS
static void update_away_tick()
{
    static u64 last;
    u64 now = GetTickCount64();
    const Config &c = g_app.config;
    if (!c.update_when_away || !c.auto_update || g_update.state != UPDATE_READY || now - last < UPDATE_AWAY_EVERY_MS)
        return;
    last = now;
    LASTINPUTINFO li = {sizeof li};
    if (!GetLastInputInfo(&li)) return;
    DWORD idle = update_idle_ms(GetTickCount() - li.dwTime, update_pad_seen(now), now);
    bool game = g_app.audio.game.s[0] || sessions_game_in_front();
    bool busy = update_jobs_busy() || share_running() || g_update_after_jobs;
    if (!update_away_try(idle, game, busy)) return;
    log_line("update: installing %s, no input for %lu min", g_update.version, idle / 60000);
    update_apply_now(!is_test_copy()); // a test copy doesn't start the new exe
}

// Whether this copy can check: a release build, or a test copy with its own feed (as update_start)
static bool update_can_check()
{
    wchar_t url[600];
    bool test = update_test_copy_override(L"REKODR_UPDATE_API", url, COUNT(url));
    return is_test_copy() ? test : UPDATE_RELEASE_BUILD && UPDATE_API_URL[0];
}

// What Check for updates found, in a word or two; "" before it is pressed
static void update_asked_text(char *out, i32 cap)
{
    switch (g_update_asked) {
    case ASKED_CHECKING: snprintf(out, cap, "Checking..."); break;
    case ASKED_NEWEST:
        snprintf(out, cap, "Up to date. Checked at %02d:%02d", g_update_asked_at.wHour, g_update_asked_at.wMinute);
        break;
    case ASKED_FOUND: snprintf(out, cap, APP_NAME " %s is downloaded. Update to restart into it", g_update.version); break;
    case ASKED_FAILED: snprintf(out, cap, "%s", g_update.error); break;
    default: out[0] = 0;
    }
}

// Whether the update check may run: "Download updates by itself" is on, and the first-run setup was finished or skipped.
static bool update_may_check(const Config &c) { return c.setup_done && c.auto_update; }

// From online_begin (setup.cpp), and when "Download updates by itself" is turned on.
static void update_start()
{
    if (g_update.thread) {
        if (!g_update.stop || WaitForSingleObject(g_update.thread, 0) != WAIT_OBJECT_0) return; // running, or still stopping
        CloseHandle(g_update.thread);
        CloseHandle(g_update.wake);
        g_update.thread = g_update.wake = 0;
    }
    wchar_t test_url[600];
    bool test = update_test_copy_override(L"REKODR_UPDATE_API", test_url, COUNT(test_url));
    if (is_test_copy() ? !test : !UPDATE_RELEASE_BUILD || !UPDATE_API_URL[0]) return; // a test copy: only its own address
    InterlockedExchange(&g_update.stop, 0);
    g_update.wake = CreateEventW(0, FALSE, FALSE, 0);
    g_update.thread = CreateThread(0, 0, update_thread, 0, 0, 0);
}

// From main at exit, and when "Download updates by itself" is turned off. A thread stuck in a download past 5 s keeps its
// handles; update_start waits for it to go.
static void update_stop()
{
    if (!g_update.thread) return;
    InterlockedExchange(&g_update.stop, 1);
    SetEvent(g_update.wake);
    if (WaitForSingleObject(g_update.thread, 5000) != WAIT_OBJECT_0) return;
    CloseHandle(g_update.thread);
    CloseHandle(g_update.wake);
    g_update.thread = g_update.wake = 0;
}

// True once a verified update is ready to swap in, with its version in `ver`
static bool update_status(char *ver, i32 cap)
{
    if (g_update.state != UPDATE_READY) return false;
    snprintf(ver, cap, "%s", g_update.version);
    return true;
}

// Swaps the ready exe in for this one and starts it, then quits. The new copy waits for this one to go (it's told
// the pid in REKODR_AFTER_UPDATE), and deletes rekodr.old.exe once it can (install_cleanup). The ffmpeg children
// are in this process's kill-on-close job, so recording stops for the few seconds until the new copy starts its own.
static bool update_apply(bool start_new = true)
{
    if (g_update.state != UPDATE_READY) return false;
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(0, self, MAX_PATH);
    Path aside = {};
    wcscpy_s(aside.s, self);
    if (wchar_t *slash = wcsrchr(aside.s, L'\\')) wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - aside.s), L"rekodr.old.exe");
    if (!install_swap(g_update.exe.s, self, aside.s, true)) return update_fail("couldn't swap the new exe in");
    log_line("update: %s swapped in for %s", g_update.version, REKODR_VERSION);
    if (!start_new) return true;
    wchar_t pid[16];
    swprintf(pid, COUNT(pid), L"%lu", GetCurrentProcessId());
    SetEnvironmentVariableW(L"REKODR_AFTER_UPDATE", pid);
    keep_handover();
    bool started = install_start(self, g_app.ui.shown ? L"open" : L"");
    SetEnvironmentVariableW(L"REKODR_AFTER_UPDATE", 0);
    keep_handover_drop();
    if (!started) {
        MoveFileExW(aside.s, self, MOVEFILE_REPLACE_EXISTING); // the old one back; this copy carries on
        return update_fail("the new exe didn't start");
    }
    g_app.quitting = true;
    PostQuitMessage(0);
    return true;
}

// From main_old_pid: the copy that started this one by update_apply and is quitting, 0 when none did. Read once.
static DWORD update_old_pid()
{
    wchar_t pid[16] = {};
    if (!GetEnvironmentVariableW(L"REKODR_AFTER_UPDATE", pid, COUNT(pid)) || !pid[0]) return 0;
    SetEnvironmentVariableW(L"REKODR_AFTER_UPDATE", 0);
    g_update_started_ms = GetTickCount64(); // counted from update_files_ready, once the old one has gone
    return wcstoul(pid, 0, 10);
}

// The downloads in `dir` (the cache's Updates) that are done with: a setup of this version or an older one
// (rekodr-<version>.exe) with its record (.exe.sig), and a .part an interrupted download left. A newer setup and other
// files stay.
static void update_downloads_tidy(const Path &dir, const char *version)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(dir, L"rekodr-*").s, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char name[MAX_PATH * 3];
        wide_to_utf8(fd.cFileName, name, sizeof name);
        size_t n = strlen(name);
        bool part = n > 5 && !_stricmp(name + n - 5, ".part");
        if (n > 15 && !_stricmp(name + n - 8, ".exe.sig")) name[n -= 4] = 0; // a download's record goes with it
        bool exe = n > 11 && !_stricmp(name + n - 4, ".exe");
        if (exe) name[n - 4] = 0;
        if (!part && !(exe && update_compare(name + 7, version) <= 0)) continue;
        if (DeleteFileW(path_join(dir, fd.cFileName).s)) log_line("update: deleted the old download %ls", fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// ---------------------------------------------------------------------------------------------------------------
// What an update changes for good (the old lists and edits moved into the clips' files, the settings and lists
// written in the new version's form) is copied first, to <local>\before-update: the .txt, .tsv and .bin files of the
// settings folder (settings\) and the local folder (local\), gamedb\packs.txt (gamedb\) and the Data folder's edits
// (edits\, *.edit.txt). A rollback copies them back, so the old version finds everything as it left it; the copy goes
// once the trial is over.

struct UpdateKept { Path from, to; const wchar_t *pattern; };
static UpdateKept g_update_kept[8]; // set by update_kept_set, for update_kept_restore
static i32 g_update_kept_n;

static Path update_kept_dir(const Path &local) { return path_join(local, L"before-update"); }

// Copies a file over `to`, tried again until `until` (GetTickCount64) while another program holds one of them. 0, else
// the last try's error.
static DWORD update_copy_held(const Path &from, const Path &to, u64 until)
{
    for (;; Sleep(50)) {
        if (CopyFileW(from.s, to.s, FALSE)) return 0;
        DWORD e = GetLastError();
        bool held = e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION || e == ERROR_ACCESS_DENIED;
        if (!held || GetTickCount64() >= until) return e;
    }
}

// Copies the files `pattern` names from `from` to `to`, over what is there. How many couldn't be, with a listing that
// failed, at its start or part way, as one: no file that matches, or no such folder, isn't a failure. `full` is set when
// one didn't fit. One another program holds is tried again until `until` (GetTickCount64).
static i32 update_copy(const Path &from, const Path &to, const wchar_t *pattern, bool *full = 0, u64 until = 0)
{
    if (!from.s[0]) return 0;
    WIN32_FIND_DATAW fd = {};
    HANDLE h = INVALID_HANDLE_VALUE;
    i32 failed = 0;
    DWORD e = 0; // the listing's
    for (i32 entry = 0;; entry++) {
        e = g_read_fail ? g_read_fail(from.s, entry) : 0;
        if (e) break;
        if (!entry) h = FindFirstFileW(path_join(from, pattern).s, &fd);
        if (entry ? !FindNextFileW(h, &fd) : h == INVALID_HANDLE_VALUE) {
            e = GetLastError();
            break;
        }
        if (!entry) SHCreateDirectoryExW(0, to.s, 0);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        Path a = path_join(from, fd.cFileName), b = path_join(to, fd.cFileName);
        DWORD why = update_copy_held(a, b, until);
        if (!why) continue;
        if (full && (why == ERROR_DISK_FULL || why == ERROR_HANDLE_DISK_FULL)) *full = true;
        log_line("update: couldn't copy %ls to %ls (%lu)", a.s, b.s, why);
        failed++;
    }
    bool none = h == INVALID_HANDLE_VALUE && (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND);
    if (h != INVALID_HANDLE_VALUE) FindClose(h);
    if (none || e == ERROR_NO_MORE_FILES) return failed;
    log_line("update: couldn't list %ls in %ls (%lu)", pattern, from.s, e);
    return failed + 1;
}

// What is kept and where; `data` is the save folder's Data
static void update_kept_set(const Path &config, const Path &local, const Path &data)
{
    Path kept = update_kept_dir(local);
    Path settings = path_join(kept, L"settings"), lists = path_join(kept, L"local");
    const UpdateKept all[] = {
        {config, settings, L"*.txt"}, {config, settings, L"*.tsv"}, {config, settings, L"*.bin"},
        {local, lists, L"*.txt"},     {local, lists, L"*.tsv"},     {local, lists, L"*.bin"},
        {path_join(local, L"gamedb"), path_join(kept, L"gamedb"), L"packs.txt"},
        {data, path_join(kept, L"edits"), L"*.edit.txt"},
    };
    static_assert(COUNT(all) == COUNT(g_update_kept));
    memcpy(g_update_kept, all, sizeof all);
    g_update_kept_n = COUNT(all);
}

// Copies the Data folder's edits (`k`), all or none. False when they couldn't be.
static bool update_copy_edits(const UpdateKept &k, bool *full = 0)
{
    Path part = k.to;
    wcscat_s(part.s, L".part");
    install_delete_now(part.s); // one that a start before didn't finish
    bool ok = !update_copy(k.from, part, k.pattern, full) && (!path_exists(part.s) || MoveFileW(part.s, k.to.s));
    if (!ok) install_delete_now(part.s);
    return ok;
}

// Copies what an update changes. False when a file couldn't be copied, with `full` set when that's for want of space.
// A Data folder that isn't there (its drive is off) or can't be read is left out, as an update needn't wait for it: its
// edits are copied before anything rewrites them (update_edits_kept).
static bool update_keep(const Path &config, const Path &local, const Path &data, bool *full = 0)
{
    Path kept = update_kept_dir(local);
    install_delete_now(kept.s); // an earlier update's
    update_kept_set(config, local, data);
    i32 failed = 0;
    for (const UpdateKept &k : g_update_kept) {
        if (k.from.s[0] && !wcscmp(k.from.s, data.s)) {
            bool no_room = false;
            if (GetFileAttributesW(data.s) == INVALID_FILE_ATTRIBUTES)
                log_line("update: %ls isn't there (%lu): its edits are copied once it is", data.s, GetLastError());
            else if (!update_copy_edits(k, &no_room) && !no_room)
                log_line("update: the edits in %ls are copied before they're rewritten", data.s);
            if (no_room) failed++;
            if (no_room && full) *full = true;
            continue;
        }
        failed += update_copy(k.from, k.to, k.pattern, full);
    }
    if (!failed) return true;
    g_update_kept_n = 0;
    install_delete_now(kept.s);
    return false;
}

// In update_kept_dir while nothing is copied there yet: the trial's first start couldn't read the settings
static const wchar_t TRIAL_UNKEPT[] = L"not-copied.txt";

static bool update_trial();

// Before the library rewrites the old edits in the Data folder `data`: on trial, the ones update_keep couldn't reach are
// copied now, all or none. False when they couldn't be, so that they stay as they are until the next scan.
static bool update_edits_kept(const Path &data)
{
    if (!update_trial()) return true;
    for (i32 i = 0; i < g_update_kept_n; i++) {
        const UpdateKept &k = g_update_kept[i];
        if (_wcsicmp(k.from.s, data.s) || path_exists(k.to.s)) continue;
        if (going_back()) return false;
        if (!update_copy_edits(k)) return false;
    }
    return true;
}

static bool update_trial_write(const Path &local, const char *version, i64 since, const Path &data)
{
    char data8[MAX_PATH * 3];
    wide_to_utf8(data.s, data8, sizeof data8);
    SHCreateDirectoryExW(0, update_kept_dir(local).s, 0); // nothing to keep made none
    Path file = path_join(update_kept_dir(local), TRIAL_FILE);
    FILE *f = file_new(file);
    if (!f) return false;
    fprintf(f, "%s\n%lld\n%s\n", version, (long long)since, data8);
    return file_new_done(f, file);
}

// The trial an earlier start of `version` left open: when it began, and the Data folder then. False when there's none,
// it's another version's, or it has gone on for a day.
static bool update_trial_read(const Path &local, const char *version, i64 now, i64 *since, Path *data)
{
    char *text = read_file(path_join(update_kept_dir(local), TRIAL_FILE).s, 0);
    if (!text) return false;
    char *at = strchr(text, '\n'), *folder = at ? strchr(at + 1, '\n') : 0, *end = folder ? strchr(folder + 1, '\n') : 0;
    bool ok = end != 0;
    if (ok) {
        *at = *folder = *end = 0;
        *since = _strtoi64(at + 1, 0, 10);
        *data = {};
        utf8_to_wide(folder + 1, data->s, MAX_PATH);
        ok = !strcmp(text, version) && *since > 0 && _abs64(now - *since) <= UPDATE_TRIAL_MAX_US;
    }
    free(text);
    return ok;
}

// What was added since to the lists in the settings folder `config`, whose copies in `kept` are about to take their
// place, is set aside there for the next update. False when some couldn't be, or it crashed: the lists go back anyway.
static bool update_aside(const Path &config, const Path &kept)
{
    bool links = r2_shares_aside(path_join(config, L"shares.tsv"), path_join(kept, L"shares.tsv"),
                                 path_join(config, R2_ASIDE));
    return lib_lists_back(config, kept) && links;
}

static bool update_aside_safe(const Path &config, const Path &kept)
{
    __try {
        return update_aside(config, kept);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static const u32 UPDATE_HELD_MS = 3000; // how long a rollback tries to put held files back, in all

// The files update_keep copied, back where they were. False when one couldn't be. The version before can't read this
// one's shares.tsv and would write it anew without its links, so the copy of it waits in the local folder from before
// the first file goes back until it is in place (r2_kept_path): this version or a newer one lists its links again.
static bool update_kept_restore()
{
    if (g_update_kept_n && !update_aside_safe(g_update_kept[0].from, g_update_kept[0].to))
        log_line("update: links made or notes changed since the update may be lost at the next one: couldn't set them aside");
    Path links = {}, waits = {};
    bool waiting = false;
    if (g_update_kept_n) {
        Path local = g_update_kept[0].to; // <local>\before-update\settings
        for (i32 up = 0; up < 2; up++)
            if (wchar_t *slash = wcsrchr(local.s, L'\\')) *slash = 0;
        links = path_join(g_update_kept[0].to, L"shares.tsv");
        for (i32 n = 1; n <= R2_KEPT_MAX; n++) {
            waits = r2_kept_path(local, n);
            if (!path_exists(waits.s)) break;
        }
        waiting = path_exists(links.s) && CopyFileW(links.s, waits.s, TRUE);
    }
    i32 failed = 0;
    u64 until = GetTickCount64() + UPDATE_HELD_MS;
    for (i32 i = 0; i < g_update_kept_n; i++)
        failed += update_copy(g_update_kept[i].to, g_update_kept[i].from, g_update_kept[i].pattern, 0, until);
    if (links.s[0] && path_exists(links.s)) {
        Path list = path_join(g_update_kept[0].from, L"shares.tsv");
        if (!failed || CopyFileW(links.s, list.s, FALSE)) {
            if (waiting) DeleteFileW(waits.s);
        } else if (waiting || MoveFileW(links.s, waits.s)) { // moved when there was no room for the copy
            log_line("update: shares.tsv couldn't be put back: its links are listed again after the next update");
        } else {
            log_line("update: shares.tsv couldn't be put back, nor kept for the next update (%lu)", GetLastError());
        }
    }
    return !failed;
}

// Whether a trial is over, `ms` after this copy started: recorded (`works`), or given its day
static bool update_trial_done(u64 ms, bool works, i64 since, i64 now)
{
    return ms >= UPDATE_TRIAL_MS && (works || _abs64(now - since) > UPDATE_TRIAL_MAX_US);
}

// From main at start, in place of install_cleanup: a copy on trial keeps rekodr.old.exe and what the update changed
// (update_keep) until it has passed, so they can be put back.
static void update_cleanup()
{
    update_downloads_tidy(cache_path(CACHE_UPDATES), REKODR_VERSION);
    if (g_update_trial != TRIAL_OPEN) {
        install_delete_now(update_kept_dir(g_app.paths.local_dir).s);
        install_cleanup();
        return;
    }
    HANDLE t = CreateThread(0, 0, [](void *) -> DWORD {
        do {
            Sleep(1000);
            if (g_update_trial != TRIAL_OPEN || g_app.quitting) return 0; // going back, or the next start goes on
        } while (!update_trial_done(GetTickCount64() - g_update_started_ms, g_update_works, g_update_since, now_us()));
        if (InterlockedCompareExchange(&g_update_trial, TRIAL_PASSED, TRIAL_OPEN) != TRIAL_OPEN) return 0;
        log_line("update: %s %s: the version before it goes", REKODR_VERSION,
                 g_update_works ? "works" : "had its day and recorded nothing to tell by");
        install_delete_now(update_kept_dir(g_app.paths.local_dir).s);
        install_cleanup();
        return 0;
    }, 0, 0, 0);
    if (t) CloseHandle(t);
}

// `version` as the one checks pass by: in <local>\update-skip.txt, and in <local>\update\skip.txt, where an older
// exe an update's rollback puts back reads it. The old caches' done file goes, so the next good version that starts
// deletes them again (an older exe may have made them anew).
static void update_skip_write(const Path &local, const char *version)
{
    DeleteFileW(path_join(local, CACHE_OLD_DONE).s);
    Path old_dir = path_join(local, L"update");
    SHCreateDirectoryExW(0, old_dir.s, 0);
    Path skips[] = {path_join(local, L"update-skip.txt"), path_join(old_dir, L"skip.txt")};
    for (const Path &skip : skips)
        if (FILE *f = file_new(skip)) {
            fprintf(f, "%s\n", version);
            file_new_done(f, skip);
        }
}

static void sup_end(bool ask); // record.cpp

// Puts the exe an update replaced (rekodr.old.exe) back as `self`, beside it. False when there's none, or it can't.
static bool update_put_back(const Path &self)
{
    Path dir = self;
    if (wchar_t *slash = wcsrchr(dir.s, L'\\')) *slash = 0;
    Path old = path_join(dir, L"rekodr.old.exe"), bad = path_join(dir, L"rekodr.bad.exe");
    if (!path_is_file(old.s) || !install_swap(old.s, self.s, bad.s, true)) return false;
    MoveFileExW(bad.s, old.s, MOVEFILE_REPLACE_EXISTING); // the next start deletes it
    return true;
}

static Path g_update_self; // tests name a stand-in for this exe
static Path update_self()
{
    Path self = g_update_self;
    if (!self.s[0]) GetModuleFileNameW(0, self.s, MAX_PATH);
    return self;
}

// Whether this copy is on trial, so that the version before it may still come back
static bool update_trial()
{
    LONG t = g_update_trial;
    return t == TRIAL_OPEN || t == TRIAL_SWAP || t == TRIAL_BACK;
}

// Whether this exe's path may hold the version before by now, so no worker can be started from it
static bool update_exe_gone() { return g_update_trial == TRIAL_SWAP || g_update_trial == TRIAL_BACK; }

// The files an update changed, as the version before left them (update_keep), and this version where checks pass it
// by (update_skip_write). Other threads may still run, and the library's may be moving a list: from here they change
// nothing the version before needs.
static void update_undo()
{
    if (!going_back_start()) log_line("update: a file was still being changed when the rollback began");
    if (update_kept_restore()) install_delete_now(update_kept_dir(g_app.paths.local_dir).s);
    update_skip_write(g_app.paths.local_dir, REKODR_VERSION);
}

// From the crash handler. A copy on trial that crashes within its first minute puts the exe the update replaced back
// with the files it had, and ends its recorder, which would record on beside the old version's. So does one that
// crashes while it quits to go back (update_recorder_ended), whose exe is back already. True when the old exe is back.
static bool update_rollback()
{
    for (i32 i = 0; g_update_trial == TRIAL_SWAP && i < 200; i++) Sleep(10); // the supervisor is at it
    if (g_update_trial != TRIAL_BACK) {
        if (!g_update_started_ms || GetTickCount64() - g_update_started_ms >= UPDATE_TRIAL_MS) return false;
        if (InterlockedCompareExchange(&g_update_trial, TRIAL_SWAP, TRIAL_OPEN) != TRIAL_OPEN) return false;
        if (!going_back_start()) log_line("update: a file was still being changed when the rollback began");
        if (!update_put_back(update_self())) {
            InterlockedExchange(&g_going_back, 0);
            InterlockedExchange(&g_update_trial, TRIAL_OPEN);
            return false;
        }
        InterlockedExchange(&g_update_trial, TRIAL_BACK);
        log_line("update: %s crashed in its first minute; the exe it replaced is back", REKODR_VERSION);
    }
    if (recorder_pid()) sup_end(false);
    update_undo();
    return true;
}

// Whether it quits to go back to the version before
static bool update_going_back() { return g_update_trial == TRIAL_BACK && g_update_back_why[0]; }

// The recorder has recorded for UPDATE_RECORDED_MS on end: this version works (update_cleanup ends the trial)
static void update_recorder_works()
{
    if (g_update_trial != TRIAL_OPEN || InterlockedExchange(&g_update_works, 1)) return;
    log_line("update: %s records", REKODR_VERSION);
}

// Whether a recorder that ended by itself with `code` (0 when it hung) shows that this version can't record here.
// FFmpeg's files missing show it the second time; another crash, the third in a row on the last of the step-downs
// (`last`), as a crash in one encoder or capture method is got round by the next. Only a crash counts: being ended
// by another program, hanging on a slow drive or Windows shutting down isn't the update's doing.
static bool update_recorder_fails(u32 code, bool last)
{
    static const u32 NO_DLL = 0xc06d007e, NO_FUNCTION = 0xc06d007f, CTRL_C = 0xc000013a; // the first two: delayimp's
    if (code >> 30 != 3 || code == CTRL_C) {
        g_update_crashes = g_update_missing = 0;
        return false;
    }
    g_update_crashes++;
    g_update_missing = code == NO_DLL || code == NO_FUNCTION ? g_update_missing + 1 : 0;
    return g_update_missing >= 2 || (last && g_update_crashes >= 3);
}

// Puts the version before back in `self`'s place and quits; main's end puts the rest back, starts it and says why
// (update_back_finish). False when it can't: this version carries on.
static bool update_back_begin(const Path &self, const char *why)
{
    if (InterlockedCompareExchange(&g_update_trial, TRIAL_SWAP, TRIAL_OPEN) != TRIAL_OPEN) return false;
    if (!update_put_back(self)) {
        InterlockedExchange(&g_update_trial, TRIAL_OPEN);
        log_line("update: %s, and the version before it couldn't be put back", why);
        return false;
    }
    str_set(g_update_back_why, why);
    InterlockedExchange(&g_update_trial, TRIAL_BACK);
    log_line("update: %s: going back to the version before %s", why, REKODR_VERSION);
    g_app.quitting = true;
    PostMessageW(g_app.msg_hwnd, WM_NULL, 0, 0); // main may be asleep
    return true;
}

// From the supervisor, when a recorder ended: whether this version goes back for it, so no other recorder is started
static bool update_recorder_ended(u32 code, bool last)
{
    if (g_update_trial != TRIAL_OPEN || g_update_works || g_app.quitting || GetSystemMetrics(SM_SHUTTINGDOWN)) return false;
    if (!update_recorder_fails(code, last)) return false;
    char why[160];
    if (g_update_missing) snprintf(why, sizeof why, "its recorder couldn't load FFmpeg, which it records with (0x%08x)", code);
    else snprintf(why, sizeof why, "its recorder kept crashing, whatever it recorded with (0x%08x)", code);
    return update_back_begin(update_self(), why);
}

// What the player is told when this version can't run: `why`, and whether the version before it is back (`back`).
// `fixable` is for what the player can put right, as a full drive.
static void update_stuck_text(const char *why, bool back, bool fixable, char *out, i32 cap)
{
    if (back && !fixable)
        snprintf(out, cap, APP_NAME " %s can't run on this PC, so the version before it is back and starts now. Your "
                 "clips and settings are as they were before the update.\n\nWhy: %s.\n\n" APP_NAME " will offer the next "
                 "version when it's out.", REKODR_VERSION, why);
    else if (back)
        snprintf(out, cap, APP_NAME " %s couldn't be set up, so the version before it is back and starts now. Your "
                 "clips and settings are as they were.\n\nWhy: %s.\n\nOnce that's fixed, update again.", REKODR_VERSION, why);
    else
        snprintf(out, cap, APP_NAME " %s can't start, and nothing is being recorded: its files couldn't be set up. Your "
                 "clips and settings are as they were.\n\nWhy: %s.\n\nOnce that's fixed, start " APP_NAME " again, or "
                 "install it again with rekodr-setup.exe.", REKODR_VERSION, why);
}

static void update_back_text(const char *why, bool started, char *out, i32 cap)
{
    snprintf(out, cap, APP_NAME " %s couldn't record on this PC, so the version before it is back%s. Your clips are all "
             "there, and your settings are as they were before the update.\n\nWhy: %s.\n\n" APP_NAME " will offer the next "
             "version when it's out.", REKODR_VERSION,
             started ? " and starts now" : ". It didn't start: start " APP_NAME " yourself", why);
}

// From main's end, with everything stopped, when it quit to go back (update_back_begin): the old version's files as it
// left them, then it starts, and the player is told why. `single`, main's mutex, is let go first.
static void update_back_finish(HANDLE single)
{
    update_undo();
    ShowWindow(g_app.ui.hwnd, SW_HIDE);
    DestroyWindow(g_app.msg_hwnd); // commands go to the old version's
    CloseHandle(single);
    Path self = {};
    GetModuleFileNameW(0, self.s, MAX_PATH);
    keep_handover();
    bool started = install_start(self.s, g_app.ui.shown ? L"open" : L"");
    log_line("update: the exe this version replaced is back%s", started ? " and started" : ", but didn't start");
    log_flush();
    char text[1024];
    update_back_text(g_update_back_why, started, text, sizeof text);
    install_box(install_place(), text, MB_OK | MB_ICONERROR);
}

static bool g_update_no_ffmpeg; // why it can't run is update_ffmpeg_loads: checks pass this version by

// From main, when it can't run because of `why`: the version before comes back and starts with `command`, when an
// update left it. Either way the player is told and main ends (it never tries again by itself). `single`, main's
// mutex, is let go first, so the old version can start while the message is up.
static void update_stuck(const char *why, const char *command, HANDLE single)
{
    log_line("main: can't start: %s", why);
    Path self = {};
    GetModuleFileNameW(0, self.s, MAX_PATH);
    bool back = update_put_back(self);
    // A trial an earlier start left open has changed files
    if (back && g_update_kept_n && update_kept_restore()) install_delete_now(update_kept_dir(g_app.paths.local_dir).s);
    if (back && g_update_no_ffmpeg) update_skip_write(g_app.paths.local_dir, REKODR_VERSION);
    g_update_trial = TRIAL_NONE; // rolled back already, or there's nothing to go back to
    ReleaseMutex(single);
    CloseHandle(single);
    if (back) {
        wchar_t args[64];
        utf8_to_wide(command, args, COUNT(args));
        back = install_start(self.s, args);
        log_line("update: the exe this version replaced is back%s", back ? " and started" : ", but didn't start");
    }
    log_flush();
    char text[1024];
    update_stuck_text(why, back, !g_update_no_ffmpeg, text, sizeof text);
    install_box(install_place(), text, MB_OK | MB_ICONERROR);
}

// Whether every FFmpeg library loads: each is loaded at its first call, and one that can't be crashes there
static bool update_ffmpeg_loads()
{
    __try {
        return avutil_version() && avcodec_version() && avformat_version() && avfilter_version() && avdevice_version() &&
               swscale_version() && swresample_version();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// From main, before anything calls FFmpeg: this version's files are there, unpacked now if they weren't (the updater
// of 0.3.1 and before leaves that to this start), and on trial they load. The first minute counts from here: the
// unpack can take a while. A start that had to unpack with the replaced exe still there is an update's first, whoever
// started it; one that finds its trial open goes on with it.
static bool update_files_ready(char *why, i32 cap)
{
    bool old = path_is_file(update_beside(L"rekodr.old.exe").s), unpacked = false;
    Path data = {};
    bool open = !g_update_started_ms && old &&
                update_trial_read(g_app.paths.local_dir, REKODR_VERSION, now_us(), &g_update_since, &data);
    if (open) {
        if (!path_exists(path_join(update_kept_dir(g_app.paths.local_dir), TRIAL_UNKEPT).s))
            update_kept_set(g_app.paths.config_dir, g_app.paths.local_dir, data);
        log_line("update: %s is still on trial: the version before it is kept", REKODR_VERSION);
    }
    if (!setup_files_ready(&unpacked, why, cap)) return false;
    if (!g_update_started_ms && !open && !(unpacked && old)) return true;
    g_update_started_ms = GetTickCount64();
    g_update_trial = TRIAL_OPEN;
    if (update_ffmpeg_loads()) return true;
    g_update_no_ffmpeg = true;
    snprintf(why, cap, "FFmpeg, which it records and plays with, couldn't be loaded");
    return false;
}

// From main, with the settings read and nothing written yet: an update's first start copies what it changes
static bool update_keep_start(char *why, i32 cap)
{
    if (g_update_trial != TRIAL_OPEN || g_update_kept_n) return true; // none, or an earlier start did
    const Config &c = g_app.config;
    const Path &local = g_app.paths.local_dir;
    Path data = c.save_dir.s[0] ? save_data_dir(c.save_dir) : Path{};
    bool full = false;
    g_update_since = now_us();
    if (update_keep(g_app.paths.config_dir, local, data, &full) &&
        update_trial_write(local, REKODR_VERSION, g_update_since, data))
        return true;
    snprintf(why, cap, "your settings and lists couldn't be copied first: %s%.2ls",
             full ? "there isn't enough free space on drive " : "the log says which file, in Rekodr's folder on drive ",
             local.s);
    return false;
}

// From main, when it ends as the settings can't be read: an update's first start leaves its trial open with nothing
// copied, so the next start makes the copies and can still go back. It doesn't go back now: the version before would
// find the same file.
static void update_keep_later()
{
    if (g_update_trial != TRIAL_OPEN || g_update_kept_n) return;
    const Path &local = g_app.paths.local_dir;
    SHCreateDirectoryExW(0, update_kept_dir(local).s, 0);
    if (!write_whole_file(path_join(update_kept_dir(local), TRIAL_UNKEPT).s, "") ||
        !update_trial_write(local, REKODR_VERSION, now_us(), Path{}))
        log_line("update: couldn't note that %s is on trial", REKODR_VERSION);
}

// For main: `update-check [apply]`, one check in the foreground for tests. True if it was that command.
static bool update_command(const char *command, i32 *code)
{
    if (!starts_with(command, "update-check")) return false;
    paths_init(&g_app.paths);
    bool first;
    DWORD err = 0;
    if (!config_load_wait(&g_app.config, g_app.paths, CONFIG_WAIT_MS, &first, &err)) { // the cache's folder is in them
        log_line("update-check: settings.txt can't be read (%lu)", err);
        *code = 1;
        return true;
    }
    bool ok = update_check_once(true);
    if (ok && strstr(command, "apply")) ok = update_apply(!is_test_copy());
    log_line("update-check: %s", ok ? "ready" : g_update.error[0] ? g_update.error : "nothing newer");
    *code = ok ? 0 : 1;
    return true;
}
