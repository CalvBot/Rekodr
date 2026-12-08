// Updating itself. A background thread asks GitHub for the newest release a minute after start and then once a day.
// When it is a newer version, the thread downloads that setup into local_dir\update, checking its size and SHA-256,
// and unpacks its payload into its version folder beside this exe (install.cpp). The update is then ready:
// update_status() gives its version, and update_apply() swaps the setup in as rekodr.exe and restarts.
//
// The check reads GitHub's release API (UPDATE_API_URL). The version is tag_name without its "v"; the url, size and
// sha256 are the rekodr-setup.exe asset's browser_download_url, size and digest ("sha256:<hex>"). The release notes
// carry the signature in an HTML comment, <!-- rekodr-sig <128 hex digits> -->: an ECDSA P-256 signature (r then s)
// over the SHA-256 of these lines, each ending in a LF:
//   version 0.3.0
//   url https://github.com/CalvBot/Rekodr/releases/download/v0.3.0/rekodr-setup.exe
//   size 3502080
//   sha256 <64 hex digits>
// The public key is built in (UPDATE_PUBLIC_KEY), so a release only counts if release.ps1 signed it with the release
// key, and the exe only if it matches the signed size and hash. A check that fails (GitHub's 403 or 429 once an
// address has used its 60 requests an hour, no network, an unsigned release) is logged and waits for the next one.
//
// For tests, a test copy (REKODR_HOME) may set REKODR_UPDATE_API (an http or https URL answering like the API) and
// REKODR_UPDATE_KEY (the public key, 128 hex digits, X then Y). `rekodr.exe update-check` runs one check and
// download in the foreground, logs what happened and exits 0 when an update was made ready; `update-check apply`
// also swaps it in (a test copy doesn't start the new exe, which would open its window).

// The newest release of CalvBot/Rekodr. Its asset's browser_download_url redirects to GitHub's file host, which
// WinHTTP follows (https to https only).
static const wchar_t UPDATE_API_URL[] = L"https://api.github.com/repos/CalvBot/Rekodr/releases/latest";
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
    HANDLE thread, wake;
    volatile LONG stop;
};
static Update g_update;
static u64 g_update_started_ms;           // when this copy, started by an update, began; 0 otherwise
static const u32 UPDATE_TRIAL_MS = 60000; // a crash this soon after an update puts the old exe back

struct UpdateManifest {
    char version[32];
    char url[512];
    i64 size;
    char sha256[65];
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

// "0.12.3" against "0.9.0": -1, 0 or 1, part by part
static i32 update_compare(const char *a, const char *b)
{
    while (*a || *b) {
        long x = strtol(a, (char **)&a, 10), y = strtol(b, (char **)&b, 10);
        if (x != y) return x < y ? -1 : 1;
        if (*a == '.') a++;
        if (*b == '.') b++;
        if ((*a && !isdigit((u8)*a)) || (*b && !isdigit((u8)*b))) break;
    }
    return 0;
}

static bool update_unhex(const char *hex, u8 *out, i32 n)
{
    if ((i32)strlen(hex) != n * 2) return false;
    for (i32 i = 0; i < n; i++) {
        u32 v = 0;
        if (sscanf_s(hex + i * 2, "%2x", &v) != 1) return false;
        out[i] = (u8)v;
    }
    return true;
}

static bool update_test_copy_override(const wchar_t *name, wchar_t *out, i32 cap)
{
    out[0] = 0;
    return is_test_copy() && GetEnvironmentVariableW(name, out, cap) && out[0];
}

// GETs a URL, sending `headers` (CRLF-separated, or 0) as well. With `file` the body streams there (at most `max`
// bytes, hashed into `hash`); otherwise it goes into `body` (at most max - 1 bytes, 0-terminated). Returns the body's
// length, or -1 after update_fail.
static i64 update_get(const wchar_t *url, const wchar_t *headers, i64 max, char *body, FILE *file,
                      BCRYPT_HASH_HANDLE hash)
{
    URL_COMPONENTS uc = {sizeof uc};
    wchar_t host[256], path[2048], query[1024];
    uc.lpszHostName = host;
    uc.dwHostNameLength = COUNT(host);
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = COUNT(path);
    uc.lpszExtraInfo = query;
    uc.dwExtraInfoLength = COUNT(query);
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) return update_fail("a bad address: %ls", url), -1;
    if (wcscat_s(path, query)) return update_fail("too long an address: %ls", url), -1; // with its ?query
    if (uc.nScheme != INTERNET_SCHEME_HTTPS && !is_test_copy()) return update_fail("not https: %ls", url), -1;
    i64 total = -1;
    HINTERNET session = WinHttpOpen(L"Rekodr/" REKODR_VERSION, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, 0, 0, 0);
    HINTERNET conn = session ? WinHttpConnect(session, host, uc.nPort, 0) : 0;
    HINTERNET req = conn ? WinHttpOpenRequest(conn, L"GET", path, 0, 0, 0,
                                              uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : 0;
    DWORD status = 0, len = sizeof status;
    if (req) WinHttpSetTimeouts(req, 15000, 15000, 30000, 60000);
    if (!req || !WinHttpSendRequest(req, headers, headers ? (DWORD)-1 : 0, 0, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, 0) ||
        !WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, 0, &status, &len, 0)) {
        update_fail("couldn't reach %ls (error %d)", host, (int)GetLastError());
    } else if (status != 200) {
        update_fail("%ls answered %u", host, (unsigned)status);
    } else {
        static char buf[1 << 16];
        total = 0;
        for (;;) {
            DWORD got = 0;
            if (g_update.stop) { total = -1; break; }
            if (!WinHttpReadData(req, buf, sizeof buf, &got)) {
                update_fail("the download broke off (error %d)", (int)GetLastError());
                total = -1;
                break;
            }
            if (!got) break;
            if (total + got > (file ? max : max - 1)) {
                update_fail("%ls sent more than %lld bytes", host, (long long)max);
                total = -1;
                break;
            }
            if (file) {
                if (fwrite(buf, 1, got, file) != got) { update_fail("the disk is full"); total = -1; break; }
                BCryptHashData(hash, (PUCHAR)buf, got, 0);
            } else {
                memcpy(body + total, buf, got);
            }
            total += got;
        }
        if (body && total >= 0) body[total] = 0;
    }
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (session) WinHttpCloseHandle(session);
    return total;
}

// A SHA-256 digest as 64 lowercase hex digits
static void hex32(const u8 h[32], char out[65])
{
    static const char digits[] = "0123456789abcdef";
    for (i32 i = 0; i < 32; i++) {
        out[i * 2] = digits[h[i] >> 4];
        out[i * 2 + 1] = digits[h[i] & 15];
    }
    out[64] = 0;
}

static bool update_sha256(const void *data, size_t n, u8 out[32])
{
    BCRYPT_ALG_HANDLE alg = 0;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, 0, 0))) return false;
    bool ok = BCRYPT_SUCCESS(BCryptHash(alg, 0, 0, (PUCHAR)data, (ULONG)n, out, 32));
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

// The key releases are signed with: the built-in one, or a test copy's REKODR_UPDATE_KEY
static bool update_key(u8 key[64])
{
    memcpy(key, UPDATE_PUBLIC_KEY, 64);
    wchar_t test_key[160];
    if (update_test_copy_override(L"REKODR_UPDATE_KEY", test_key, COUNT(test_key))) {
        char k[160];
        wide_to_utf8(test_key, k, sizeof k);
        if (!update_unhex(k, key, 64)) return update_fail("REKODR_UPDATE_KEY isn't 128 hex digits");
    }
    u8 zero[64] = {};
    return memcmp(key, zero, 64) ? true : update_fail("no release key is built in");
}

// The signature (128 hex digits) over `text`, against `key`
static bool update_signed(const char *text, const char *sig_hex, const u8 key[64])
{
    u8 sig[64], digest[32];
    if (!update_unhex(sig_hex, sig, 64)) return update_fail("the release's signature isn't 128 hex digits");
    if (!update_sha256(text, strlen(text), digest)) return update_fail("SHA-256 isn't available");
    struct { BCRYPT_ECCKEY_BLOB head; u8 xy[64]; } blob = {{BCRYPT_ECDSA_PUBLIC_P256_MAGIC, 32}, {}};
    memcpy(blob.xy, key, 64);
    BCRYPT_ALG_HANDLE alg = 0;
    BCRYPT_KEY_HANDLE k = 0;
    bool ok = BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, 0, 0)) &&
              BCRYPT_SUCCESS(BCryptImportKeyPair(alg, 0, BCRYPT_ECCPUBLIC_BLOB, &k, (PUCHAR)&blob, sizeof blob, 0)) &&
              BCRYPT_SUCCESS(BCryptVerifySignature(k, 0, digest, 32, sig, 64, 0));
    if (k) BCryptDestroyKey(k);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok ? true : update_fail("the release's signature doesn't match the release key");
}

// The newest release, from the API's JSON (`len` bytes), its signature checked against `key`. False after
// update_fail.
static bool update_parse(const char *json, i64 len, const u8 key[64], UpdateManifest *m)
{
    *m = {};
    char tag[40];
    if (!j_get(json, len, "tag_name", tag, sizeof tag) || tag[0] != 'v' || !tag[1])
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
        if (!j_get(asset, n, "name", name, sizeof name) || strcmp(name, UPDATE_ASSET)) continue;
        if (!j_get(asset, n, "browser_download_url", m->url, sizeof m->url) ||
            !j_get(asset, n, "size", size, sizeof size) || !j_get(asset, n, "digest", digest, sizeof digest) ||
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
    char *at = j_get(json, len, "body", notes, sizeof notes) ? strstr(notes, mark) : 0;
    char sig[130] = {};
    if (!at || sscanf_s(at + strlen(mark), "%129[0-9a-fA-F]", sig, (unsigned)sizeof sig) != 1)
        return update_fail("the release isn't signed");
    char text[700];
    snprintf(text, sizeof text, "version %s\nurl %s\nsize %lld\nsha256 %s\n", m->version, m->url, (long long)m->size,
             m->sha256);
    return update_signed(text, sig, key);
}

// A file next to this exe
static Path update_beside(const wchar_t *name)
{
    Path p = {};
    GetModuleFileNameW(0, p.s, MAX_PATH);
    if (wchar_t *slash = wcsrchr(p.s, L'\\')) wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - p.s), name);
    return p;
}

// One check, and the download when there's a newer version. True when an update is ready.
static bool update_check_once()
{
    wchar_t url[600];
    if (!update_test_copy_override(L"REKODR_UPDATE_API", url, COUNT(url))) {
        if (!UPDATE_RELEASE_BUILD) return update_fail("a dev build doesn't update");
        wcscpy_s(url, UPDATE_API_URL);
    }
    if (!url[0]) return false;
    g_update.error[0] = 0;
    InterlockedExchange(&g_update.state, UPDATE_CHECKING);
    static char json[1 << 16];
    u8 key[64];
    UpdateManifest m;
    i64 n = update_get(url, L"Accept: application/vnd.github+json", sizeof json, json, 0, 0);
    if (n < 0 || !update_key(key) || !update_parse(json, n, key, &m)) {
        InterlockedExchange(&g_update.state, UPDATE_IDLE); // quiet: the next check tries again
        return false;
    }
    if (update_compare(m.version, REKODR_VERSION) <= 0) {
        log_line("update: %s is the newest (the release is %s)", REKODR_VERSION, m.version);
        InterlockedExchange(&g_update.state, UPDATE_IDLE);
        return false;
    }
    Path dir = path_join(g_app.paths.local_dir, L"update"), part = {}, exe = {};
    char skip[32] = {};
    if (FILE *f = _wfopen(path_join(dir, L"skip.txt").s, L"r")) {
        if (!fgets(skip, sizeof skip, f)) skip[0] = 0;
        fclose(f);
    }
    skip[strcspn(skip, "\r\n")] = 0;
    if (!strcmp(skip, m.version)) {
        log_line("update: %s crashed here after an update, so it isn't fetched again", m.version);
        InterlockedExchange(&g_update.state, UPDATE_IDLE);
        return false;
    }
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
    wchar_t wurl[512];
    utf8_to_wide(m.url, wurl, COUNT(wurl));
    FILE *f = _wfopen(part.s, L"wb");
    i64 got = f ? update_get(wurl, 0, m.size, 0, f, hash) : (update_fail("couldn't write %ls", part.s), -1);
    if (f) fclose(f);
    u8 h[32];
    char hex[65] = {};
    BCryptFinishHash(hash, h, 32, 0);
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    hex32(h, hex);
    bool ok = got >= 0;
    if (ok && got != m.size) ok = update_fail("got %lld bytes, the release says %lld", (long long)got, (long long)m.size);
    if (ok && _stricmp(hex, m.sha256)) ok = update_fail("the download's sha256 is %s, the release says %s", hex, m.sha256);
    if (ok && !MoveFileExW(part.s, exe.s, MOVEFILE_REPLACE_EXISTING)) ok = update_fail("couldn't rename %ls", part.s);
    if (!ok) {
        DeleteFileW(part.s);
        return false;
    }
    // Its FFmpeg and streamdeck\ go in their version folder beside this exe now; the exe swaps in on apply.
    Path here = update_beside(L"");
    here.s[wcslen(here.s) - 1] = 0; // no trailing backslash
    char why[512];
    if (!setup_unpack(exe.s, here.s, m.version, why, sizeof why)) return update_fail("%s", why);
    g_update.exe = exe;
    str_set(g_update.version, m.version);
    InterlockedExchange(&g_update.state, UPDATE_READY);
    log_line("update: %s is ready (%ls)", m.version, exe.s);
    return true;
}

static DWORD WINAPI update_thread(void *)
{
    DWORD wait = 60 * 1000;
    while (!g_update.stop) {
        WaitForSingleObject(g_update.wake, wait);
        if (g_update.stop || update_check_once()) break;
        wait = 24 * 3600 * 1000;
    }
    return 0;
}

// From main at start, and when "Update by itself" is turned on. Never packaged: Windows updates a package.
static void update_start()
{
    if (app_packaged()) return;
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

// From main at exit, and when "Update by itself" is turned off. A thread stuck in a download past 5 s keeps its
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

// Why the last check, download or apply failed, or 0
static const char *update_error()
{
    return g_update.state == UPDATE_FAILED ? g_update.error : 0;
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
    bool started = install_start(self, g_app.ui.shown ? L"open" : L"");
    SetEnvironmentVariableW(L"REKODR_AFTER_UPDATE", 0);
    if (!started) {
        MoveFileExW(aside.s, self, MOVEFILE_REPLACE_EXISTING); // the old one back; this copy carries on
        return update_fail("the new exe didn't start");
    }
    g_app.quitting = true;
    PostQuitMessage(0);
    return true;
}

// From main, before taking the single-instance mutex: a copy started by update_apply waits for the old one to go.
static void update_wait_for_old()
{
    wchar_t pid[16] = {};
    if (!GetEnvironmentVariableW(L"REKODR_AFTER_UPDATE", pid, COUNT(pid)) || !pid[0]) return;
    SetEnvironmentVariableW(L"REKODR_AFTER_UPDATE", 0);
    HANDLE old = OpenProcess(SYNCHRONIZE, FALSE, wcstoul(pid, 0, 10));
    if (old) {
        WaitForSingleObject(old, 15000);
        CloseHandle(old);
    }
    g_update_started_ms = GetTickCount64();
}

// From main at start, in place of install_cleanup: a copy an update started keeps rekodr.old.exe for its first
// minute, so update_rollback can put it back.
static void update_cleanup()
{
    if (!g_update_started_ms) {
        install_cleanup();
        return;
    }
    HANDLE t = CreateThread(0, 0, [](void *) -> DWORD { Sleep(UPDATE_TRIAL_MS); install_cleanup(); return 0; }, 0, 0, 0);
    if (t) CloseHandle(t);
}

// From the crash handler. A copy an update started that crashes within its first minute puts the exe it replaced
// back, and writes its own version to update\skip.txt so checks pass it by. True when the old exe is back.
static bool update_rollback()
{
    if (!g_update_started_ms || GetTickCount64() - g_update_started_ms >= UPDATE_TRIAL_MS) return false;
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(0, self, MAX_PATH);
    Path old = update_beside(L"rekodr.old.exe"), bad = update_beside(L"rekodr.bad.exe");
    if (GetFileAttributesW(old.s) == INVALID_FILE_ATTRIBUTES) return false;
    if (!install_swap(old.s, self, bad.s, true)) return false;
    MoveFileExW(bad.s, old.s, MOVEFILE_REPLACE_EXISTING); // the next start deletes it
    Path dir = path_join(g_app.paths.local_dir, L"update");
    SHCreateDirectoryExW(0, dir.s, 0);
    if (FILE *f = _wfopen(path_join(dir, L"skip.txt").s, L"w")) {
        fprintf(f, "%s\n", REKODR_VERSION);
        fclose(f);
    }
    log_line("update: %s crashed in its first minute; the exe it replaced is back", REKODR_VERSION);
    return true;
}

// For main: `update-check [apply]`, one check in the foreground for tests. True if it was that command.
static bool update_command(const char *command, i32 *code)
{
    if (!starts_with(command, "update-check")) return false;
    if (app_packaged()) {
        *code = 1; // Windows updates a package
        return true;
    }
    paths_init(&g_app.paths);
    bool ok = update_check_once();
    if (ok && strstr(command, "apply")) ok = update_apply(!is_test_copy());
    log_line("update-check: %s", ok ? "ready" : g_update.error[0] ? g_update.error : "nothing newer");
    *code = ok ? 0 : 1;
    return true;
}
