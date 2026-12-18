// Share logs (Options > General > Troubleshooting, and the question after a crash): on a click, Rekodr builds the
// text it would send and shows all of it; nothing goes until the player presses Send. Then the text goes gzip'd to
// Rekodr's service (POST /v1/logs), which keeps it 14 days and answers a code (a report ID, "0.4.0-7F3K2Q"). The
// window shows the code with a Copy button for the player to give in Discord; it is in Recent reports too. With no
// service, or when sending fails, Copy as text copies the text instead. The text is plain ASCII, every line through
// the scrubber (scrub.cpp), so it has no keys, tokens, signed links, link names, clip titles, file names, addresses
// or the Windows user name:
//   the version line: the app, its build and the clip page Worker
//   the setup code (setupcode.cpp), which codeview.py (in rekodr-dev) reads
//   every setting but the keys and accounts (setup_secret), the names SETUP_NAMES lists as <set>
//   GPUs, drivers, encoders, monitors, the buffer and recording (setup_state_text)
//   mics and audio outputs, a name before 's taken out
//   Cloudflare's state, and what stopped links if anything did
//   the recent report IDs
//   the end of the log: its last LOGS_READ bytes, from the first whole line, fewer lines when the whole text
//   would be more than LOGS_GZ_MAX gzip'd (the most the service takes)
// The part before the log is made on the main thread (it reads the settings, devices and Cloudflare's state); the
// log is read, scrubbed and packed on a thread of its own.

enum { LOGS_READ = 2 << 20, LOGS_GZ_MAX = 1 << 20, LOGS_HEAD_MAX = 64 * 1024, LOGS_DAYS = 14 };

// An audio device's name with any "<word>'s" (Sam's AirPods) taken out, then scrubbed; ASCII
static void logs_device_name(const char *name, const ScrubKnown &k, char *out, i32 cap)
{
    char t[256];
    i32 w = 0;
    for (const char *s = name; *s && w < (i32)sizeof t - 8;) {
        const char *e = s;
        while (*e && *e != ' ') e++;
        const char *b = s; // the word's start past a bracket or a quote
        while (b < e && !isalnum((u8)*b)) b++;
        // "Sam's", or with a curly apostrophe, whose last byte is above 127
        bool owner = e - b > 2 && e[-1] == 's' && (e[-2] == '\'' || (u8)e[-2] >= 0x80);
        if (owner) w += snprintf(t + w, sizeof t - w, "%.*s<name>'s", (i32)(b - s), s);
        else w += snprintf(t + w, sizeof t - w, "%.*s", (i32)(e - s), s);
        if (*e && w < (i32)sizeof t - 1) t[w++] = *e++;
        s = e;
    }
    t[w] = 0;
    scrub_text(t, k, out, cap);
    for (char *p = out; *p; p++)
        if ((u8)*p >= 0x80) *p = '?';
}

// The names shared logs must not carry: setup_known's, and the shares' links, titles, files and keys, newest first
// while there's room
static void logs_known(const Config &c, ScrubKnown *k)
{
    setup_known(c, k);
    AcquireSRWLockShared(&g_r2.lock);
    for (i32 i = g_r2.count - 1; i >= 0 && k->n < SCRUB_KNOWN - 6; i--) {
        const R2Share &s = g_r2.shares[i];
        scrub_known_url(k, s.url);
        scrub_known_add(k, s.title);
        scrub_known_path(k, s.path);
        scrub_known_key(k, s.key);
    }
    ReleaseSRWLockShared(&g_r2.lock);
}

// Everything but the log, into out (see the top of the file); its length. `k` is logs_known's.
static i32 logs_head(const Config &c, const ScrubKnown &k, char *out, i32 cap)
{
    i32 w = 0;
    auto add = [&](const char *fmt, ...) {
        if (w >= cap - 1) return;
        va_list a;
        va_start(a, fmt);
        i32 n = vsnprintf(out + w, cap - w, fmt, a);
        va_end(a);
        w += n < 0 ? 0 : n >= cap - w ? cap - w - 1 : n;
    };
    static char line[4096], clean[4096];
    auto add_clean = [&](const char *prefix, const char *s) { // one line, scrubbed and ASCII
        scrub_text(s, k, clean, sizeof clean);
        for (char *p = clean; *p; p++)
            if ((u8)*p >= 0x80) *p = '?';
        add("%s%s\n", prefix, clean);
    };
    char worker[32] = "";
    if (c.r2_account[0]) wu_running(worker);
    const char *commit = UPDATE_RELEASE_BUILD ? "" : REKODR_COMMIT;
    add("Rekodr %s%s%s%s, clip page Worker %s\n", REKODR_VERSION, UPDATE_RELEASE_BUILD ? "" : " dev build",
        commit[0] ? " " : "", commit, worker[0] ? worker : "none");
    static Config d;
    config_defaults(&d, g_app.paths);
    static char state[4096], code[16 * 1024];
    setup_state_text(c, state, sizeof state);
    i32 n = setup_code_make(c, d, state, k, code, sizeof code);
    add("\n[setup code]\n%s\n", n > 0 ? code : "(couldn't be made)");
    add("\n[settings]\n");
    char *text = config_text(c);
    for (const char *s = text ? text : ""; *s;) {
        i32 len = (i32)strcspn(s, "\n");
        const char *eq = (const char *)memchr(s, '=', len);
        char key[80] = "";
        if (s[0] != '#' && eq && eq > s + 1 && eq[-1] == ' ')
            snprintf(key, sizeof key, "%.*s", (i32)(eq - 1 - s), s);
        if (key[0] && !setup_secret(key)) {
            char raw[2048], val[2048];
            const char *v = eq + 1 + (eq[1] == ' ');
            snprintf(raw, sizeof raw, "%.*s", (i32)(s + len - v), v);
            setup_value(key, raw, k, val, sizeof val);
            for (char *p = val; *p; p++)
                if ((u8)*p >= 0x80) *p = '?';
            add("%s = %s\n", key, val);
        }
        s += len + (s[len] == '\n');
    }
    free(text);
    add("\n[pc]\n");
    for (const char *s = state; *s;) {
        i32 len = (i32)strcspn(s, "\n");
        snprintf(line, sizeof line, "%.*s", len, s);
        add_clean("", line);
        s += len + (s[len] == '\n');
    }
    add("\n[audio]\n");
    IMMDeviceEnumerator *en = device_enumerator();
    for (i32 flow = 0; en && flow < 2; flow++) {
        IMMDeviceCollection *devices = 0;
        UINT count = 0;
        if (SUCCEEDED(en->EnumAudioEndpoints(flow ? eRender : eCapture, DEVICE_STATE_ACTIVE, &devices)))
            devices->GetCount(&count);
        for (UINT i = 0; i < count; i++) {
            IMMDevice *dev = 0;
            if (FAILED(devices->Item(i, &dev))) continue;
            char name[256], shown[256];
            device_name(dev, name, sizeof name);
            dev->Release();
            logs_device_name(name, k, shown, sizeof shown);
            add("%s %s\n", flow ? "output" : "mic", shown);
        }
        if (devices) devices->Release();
    }
    if (en) en->Release();
    add("mic recording %s\n", c.mic ? "on" : "off");
    add("\n[cloudflare]\n");
    if (r2_set_up()) {
        R2Status st = r2_status();
        add_clean("", st.text[0] ? st.text : "set up");
        R2Usage u = r2_usage();
        if (u.charged) add("links stopped: Cloudflare shows R2 charges\n");
        if (u.capped) add("links paused: the account is near its month's reads\n");
    } else add("not set up\n");
    add("\n[recent reports]\n");
    ReportRecent r[REPORT_RECENT];
    i32 rn = report_recent(r, REPORT_RECENT);
    for (i32 i = 0; i < rn; i++) add("%s %s\n", r[i].id, r[i].kind);
    if (!rn) add("none\n");
    return w;
}

// The log's lines from `log` (from its first whole line when `partial`), each scrubbed and ASCII, into a new
// buffer (free it); *len its length. 0 when there's no memory.
static char *logs_lines(const char *log, bool partial, const ScrubKnown &k, i32 *len)
{
    i32 n = (i32)strlen(log), cap = n + n / 2 + 1024, w = 0;
    char *out = (char *)malloc(cap);
    if (!out) return 0;
    const char *s = log;
    if (partial) {
        const char *nl = strchr(s, '\n');
        s = nl ? nl + 1 : s + n;
    }
    char line[4096], clean[4096];
    while (*s) {
        i32 l = (i32)strcspn(s, "\r\n");
        snprintf(line, sizeof line, "%.*s", l, s);
        s += l;
        while (*s == '\r' || *s == '\n') s++;
        if (!l) continue;
        scrub_text(line, k, clean, sizeof clean);
        i32 cl = (i32)strlen(clean);
        if (w + cl + 2 > cap) break;
        for (i32 i = 0; i < cl; i++) out[w++] = (u8)clean[i] >= 0x80 ? '?' : clean[i];
        out[w++] = '\n';
    }
    out[w] = 0;
    *len = w;
    return out;
}

// The log's last `max` bytes, read from its file; free it. 0 when it can't be read. *partial: it starts part way.
static char *log_tail(i64 max, bool *partial = 0)
{
    char *log = 0;
    if (partial) *partial = false;
    if (g_log_path[0]) {
        HANDLE f = CreateFileW(g_log_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0,
                               OPEN_EXISTING, 0, 0);
        if (f != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER size = {};
            GetFileSizeEx(f, &size);
            i64 want = size.QuadPart < max ? size.QuadPart : max;
            if (partial) *partial = want < size.QuadPart;
            LARGE_INTEGER at;
            at.QuadPart = size.QuadPart - want;
            SetFilePointerEx(f, at, 0, FILE_BEGIN);
            log = (char *)malloc((size_t)want + 1);
            DWORD got = 0;
            if (log && ReadFile(f, log, (DWORD)want, &got, 0)) log[got] = 0;
            else if (log) log[0] = 0;
            CloseHandle(f);
        }
    }
    return log;
}

// CRC-32 (gzip's) of n bytes
static u32 logs_crc32(const u8 *p, i64 n)
{
    static u32 table[256];
    static volatile LONG made;
    if (!made) {
        for (u32 i = 0; i < 256; i++) {
            u32 c = i;
            for (i32 b = 0; b < 8; b++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        InterlockedExchange(&made, 1);
    }
    u32 c = 0xFFFFFFFFu;
    for (i64 i = 0; i < n; i++) c = table[(c ^ p[i]) & 255] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

// `text` (n bytes) as gzip (RFC 1952: a header, setup_deflate's block, the CRC and the length); free it. 0 if it
// couldn't be made. *out_len its length.
static u8 *logs_gzip(const char *text, i32 n, i32 *out_len)
{
    i32 cap = n + n / 8 + 1024;
    u8 *out = (u8 *)malloc(cap);
    if (!out) return 0;
    static const u8 HEAD[10] = {0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 0xff};
    memcpy(out, HEAD, 10);
    i32 z = setup_deflate((const u8 *)text, n, out + 10, cap - 18);
    if (!z) {
        free(out);
        return 0;
    }
    u32 crc = logs_crc32((const u8 *)text, n), size = (u32)n;
    memcpy(out + 10 + z, &crc, 4);
    memcpy(out + 14 + z, &size, 4);
    *out_len = z + 18;
    return out;
}

// The whole text: the head, then the log's lines from `from` on. Free it; *len its length.
static char *logs_join(const char *head, i32 head_len, const char *lines, i32 lines_len, i32 from, i32 *len)
{
    i32 shown = 0;
    for (const char *p = lines + from; p < lines + lines_len; p++) shown += *p == '\n';
    char title[64];
    i32 tl = snprintf(title, sizeof title, "\n[log, the last %d lines]\n", shown);
    *len = head_len + tl + lines_len - from;
    char *t = (char *)malloc((size_t)*len + 1);
    if (!t) return 0;
    memcpy(t, head, head_len);
    memcpy(t + head_len, title, tl);
    memcpy(t + head_len + tl, lines + from, lines_len - from);
    t[*len] = 0;
    return t;
}

// The text and its gzip from the head and the log's scrubbed lines: all of them if that packs into `most` bytes,
// else the latest lines that do, half as many each time. False when it can't be made.
static bool logs_pack(const char *head, i32 head_len, const char *lines, i32 lines_len, i32 most, char **text,
                       i32 *text_len, u8 **gz, i32 *gz_len)
{
    *text = 0, *gz = 0;
    for (i32 from = 0;;) {
        *text = logs_join(head, head_len, lines, lines_len, from, text_len);
        *gz = *text ? logs_gzip(*text, *text_len, gz_len) : 0;
        if (!*gz) break;
        if (*gz_len <= most) return true;
        free(*gz);
        free(*text);
        *gz = 0, *text = 0;
        if (from >= lines_len) break;
        const char *half = lines + from + (lines_len - from) / 2, *nl = (const char *)memchr(half, '\n', lines + lines_len - half);
        from = nl ? (i32)(nl + 1 - lines) : lines_len;
    }
    free(*text);
    *text = 0;
    return false;
}

// The code in the service's answer, {"code":"0.4.0-7F3K2Q"}; false when there's none.
static bool logs_code_of(const char *answer, char *code, i32 cap)
{
    code[0] = 0;
    const char *p = answer ? strstr(answer, "\"code\":\"") : 0;
    if (!p) return false;
    p += 8;
    i32 n = (i32)strcspn(p, "\"");
    if (n >= cap || n >= REPORT_ID_MAX) return false;
    snprintf(code, cap, "%.*s", n, p);
    if (report_id_valid(code)) return true;
    code[0] = 0;
    return false;
}

// Where it is: SL_NONE nothing yet; SL_LOOKING waiting for the look at each GPU (sysinfo, which setup_state_text
// reads); SL_BUILDING the thread making the text; SL_READY shown; SL_SENDING; SL_SENT the code is back; SL_FAILED
// it couldn't go (or there's no service), Copy as text is offered.
enum { SL_NONE, SL_LOOKING, SL_BUILDING, SL_READY, SL_SENDING, SL_SENT, SL_FAILED };
static struct {
    volatile LONG state;
    char         *text; // the text shown and sent, from SL_READY on
    i32           text_len;
    u8           *gz;
    i32           gz_len;
    char          code[REPORT_ID_MAX];
    bool          open;        // open the window at the next frame
    i32           drawn;       // the frame it was last drawn in
    bool          after_crash; // this copy was started after a crash: ask once whether to share
} g_logs;

struct LogsJob {
    ScrubKnown k;
    char      *head;
    i32        head_len;
};

static DWORD WINAPI logs_build_thread(void *arg)
{
    LogsJob *j = (LogsJob *)arg;
    bool partial = false;
    char *log = log_tail(LOGS_READ, &partial);
    i32 lines_len = 0;
    char *lines = logs_lines(log ? log : "", partial, j->k, &lines_len);
    free(log);
    char *text = 0;
    u8 *gz = 0;
    i32 text_len = 0, gz_len = 0;
    bool ok = lines && logs_pack(j->head, j->head_len, lines, lines_len, LOGS_GZ_MAX, &text, &text_len, &gz, &gz_len);
    free(lines);
    free(j->head);
    free(j);
    g_logs.text = text, g_logs.text_len = text_len, g_logs.gz = gz, g_logs.gz_len = gz_len;
    log_line("share logs: %d bytes of text, %d gzip'd%s", text_len, gz_len, ok ? "" : ", couldn't be made");
    InterlockedExchange(&g_logs.state, ok ? SL_READY : SL_FAILED);
    return 0;
}

// Starts the text being made, the look at each GPU done. False if it couldn't start.
static bool logs_build()
{
    LogsJob *j = (LogsJob *)calloc(1, sizeof *j);
    if (j) j->head = (char *)malloc(LOGS_HEAD_MAX);
    if (!j || !j->head) {
        if (j) free(j);
        return false;
    }
    logs_known(g_app.config, &j->k);
    j->head_len = logs_head(g_app.config, j->k, j->head, LOGS_HEAD_MAX);
    InterlockedExchange(&g_logs.state, SL_BUILDING);
    HANDLE h = thread_start(logs_build_thread, j);
    if (h) {
        CloseHandle(h);
        return true;
    }
    free(j->head);
    free(j);
    return false;
}

// The text (a new one) and the window, on Share logs. While one is being made or sent, only the window opens.
static void share_logs_start()
{
    g_logs.open = true;
    LONG st = g_logs.state;
    if (st == SL_LOOKING || st == SL_BUILDING || st == SL_SENDING) return;
    free(g_logs.text);
    free(g_logs.gz);
    g_logs.text = 0, g_logs.gz = 0, g_logs.text_len = g_logs.gz_len = 0;
    g_logs.code[0] = 0;
    InterlockedExchange(&g_logs.state, SL_LOOKING);
    sysinfo_start();
}

// Each frame: once the look at each GPU is done, the text is made. The look is left done, as Options' buttons
// leave the GPU report's, so they use it too; one that was let go meanwhile is started again.
static void share_logs_tick()
{
    if (g_logs.state != SL_LOOKING) return;
    LONG si = g_sysinfo.state;
    if (si == SYSINFO_IDLE) sysinfo_start();
    else if (si == SYSINFO_DONE && !logs_build()) InterlockedExchange(&g_logs.state, SL_FAILED);
}

// POST /v1/logs?version=<version, "d" after it from a dev build>&windows=<build>, the gzip as the body, signed over
// it as tel_post's are. The status (0 for no answer); the code from a 200's answer in `code`.
static u32 logs_post(const u8 *gz, i32 n, char *code, i32 cap)
{
    code[0] = 0;
    if (!g_gamedb.service[0]) return 0;
    char win[32], path[128];
    windows_build(win, sizeof win);
    snprintf(path, sizeof path, "/v1/logs?version=%s%s&windows=%s", REKODR_VERSION, UPDATE_RELEASE_BUILD ? "" : "d",
             win);
    char secs[24], mac[65], sig[96];
    i64 now = tel_unix_now();
    snprintf(secs, sizeof secs, "%lld\n", (long long)now);
    const void *parts[] = {secs, path, "\n", gz};
    size_t lens[] = {strlen(secs), strlen(path), 1, (size_t)n};
    u8 h[32];
    if (!sha256_parts(parts, lens, 4, h, g_gamedb.service_key, strlen(g_gamedb.service_key))) return 0;
    hex_of(h, 32, mac);
    snprintf(sig, sizeof sig, "%lld.%s", (long long)now, mac);
    wchar_t host[128], wpath[128], header[256];
    utf8_to_wide(g_gamedb.service, host, COUNT(host));
    utf8_to_wide(path, wpath, COUNT(wpath));
    swprintf(header, COUNT(header), ART_SERVICE_SIG_HEADER L": %hs\r\ncontent-type: application/gzip\r\n", sig);
    u16 port = loopback_port(host);
    if (!port && wcsstr(host, L"://")) return 0;
    HttpRequest q = {};
    q.host = port ? L"127.0.0.1" : host;
    q.port = port;
    q.plain = port != 0;
    q.method = L"POST";
    q.path = wpath;
    q.headers = header;
    q.body[0] = {gz, 0, 0, n};
    q.timeouts[3] = 60000;
    HttpMem m = {};
    m.max = 4096;
    q.take = http_take_mem;
    q.ctx = &m;
    u32 status = http_request(q);
    if (status == 200 && !logs_code_of(m.p, code, cap)) status = 0;
    free(m.p);
    return status;
}

static DWORD WINAPI logs_send_thread(void *)
{
    char code[REPORT_ID_MAX];
    u32 status = logs_post(g_logs.gz, g_logs.gz_len, code, sizeof code);
    log_line("share logs: the service answered %u%s%s", status, code[0] ? " with " : "", code);
    if (code[0]) {
        str_set(g_logs.code, code);
        report_recent_add(code, "Logs", false);
    }
    InterlockedExchange(&g_logs.state, code[0] ? SL_SENT : SL_FAILED);
    return 0;
}

// Send: the text that was shown goes. False when it can't start (not ready, or no service).
static bool share_logs_send()
{
    if (g_logs.state != SL_READY || !g_gamedb.service[0] || !g_logs.gz) return false;
    InterlockedExchange(&g_logs.state, SL_SENDING);
    HANDLE h = thread_start(logs_send_thread, 0);
    if (h) {
        CloseHandle(h);
        return true;
    }
    InterlockedExchange(&g_logs.state, SL_FAILED);
    return false;
}
