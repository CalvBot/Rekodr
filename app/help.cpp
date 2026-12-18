// Help codes (Options > General > Troubleshooting, Get help code): on a click only, a snapshot of this PC's setup
// goes to Rekodr's service (POST /v1/help), which keeps it 30 days under a report ID (report_id_make). The ID is
// copied for the player to paste in Discord and listed in Recent reports. The snapshot is plain text, every line
// through the scrubber (scrub.cpp), so it has no keys, tokens, signed links, link names, clip titles, file names,
// addresses or the Windows user name:
//   the version line: the app, its build and the clip page Worker
//   the setup code (setupcode.cpp), which tools/codeview.py reads
//   every setting but the keys and accounts (setup_secret), the names SETUP_NAMES lists as <set>
//   GPUs, drivers, encoders, monitors, the buffer and recording (setup_state_text)
//   mics and audio outputs, a name before 's taken out
//   Cloudflare's state, and what stopped links if anything did
//   the last HELP_LOG_LINES lines of the log
//   the recent report IDs
// What's included shows this text as it would go. With no service, or when sending fails, Copy as text copies it.

enum { HELP_LOG_LINES = 200, HELP_MAX = 60000 };

// An audio device's name with any "<word>'s" (Sam's AirPods) taken out, then scrubbed; ASCII
static void help_device_name(const char *name, const ScrubKnown &k, char *out, i32 cap)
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

// The names a snapshot must not carry: setup_known's, and the shares' links, titles, files and keys, newest first
// while there's room
static void help_known(const Config &c, ScrubKnown *k)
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

// The snapshot's text into out (see the top of the file); its length
static i32 help_snapshot(const Config &c, const char *log_text, char *out, i32 cap)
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
    static ScrubKnown k;
    help_known(c, &k);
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
            help_device_name(name, k, shown, sizeof shown);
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
    add("\n[log, the last %d lines]\n", HELP_LOG_LINES);
    if (log_text) {
        const char *from = log_text + strlen(log_text);
        for (i32 lines = 0; from > log_text && lines <= HELP_LOG_LINES;)
            if (*--from == '\n') lines++;
        if (*from == '\n') from++;
        for (const char *s = from; *s;) {
            i32 len = (i32)strcspn(s, "\r\n");
            snprintf(line, sizeof line, "%.*s", len, s);
            if (len) add_clean("", line);
            s += len;
            while (*s == '\r' || *s == '\n') s++;
        }
    }
    add("\n[recent reports]\n");
    ReportRecent r[REPORT_RECENT];
    i32 rn = report_recent(r, REPORT_RECENT);
    for (i32 i = 0; i < rn; i++) add("%s %s\n", r[i].id, r[i].kind);
    if (!rn) add("none\n");
    return w;
}

// The log's last 64 KB, read from its file (enough for 200 lines); free it. 0 when it can't be read.
static char *help_log_tail()
{
    char *log = 0;
    if (g_log_path[0]) {
        HANDLE f = CreateFileW(g_log_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0,
                               OPEN_EXISTING, 0, 0);
        if (f != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER size = {};
            GetFileSizeEx(f, &size);
            i64 want = size.QuadPart < 64 * 1024 ? size.QuadPart : 64 * 1024;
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

// This PC's snapshot now, the log read from its file; free it
static char *help_snapshot_now()
{
    char *text = (char *)malloc(HELP_MAX);
    if (!text) return 0;
    char *log = help_log_tail();
    help_snapshot(g_app.config, log, text, HELP_MAX);
    free(log);
    return text;
}

// Sending one: 0 nothing yet, 1 going, 2 sent (the window copies its ID), 3 it couldn't go
static struct {
    volatile LONG state;
    char          id[REPORT_ID_MAX];
} g_help;

struct HelpJob { char *body; char id[REPORT_ID_MAX]; };

static DWORD WINAPI help_thread(void *arg)
{
    HelpJob *j = (HelpJob *)arg;
    u32 status = tel_post("/v1/help", j->body);
    log_line("help code %s: the service answered %u", j->id, status);
    if (status == 200) report_recent_add(j->id, "Help code", true);
    free(j->body);
    free(j);
    InterlockedExchange(&g_help.state, status == 200 ? 2 : 3);
    return 0;
}

// Sends this PC's snapshot (help_snapshot_now) with a new ID. False when it can't start: no service, or one going.
static bool help_send()
{
    if (!g_gamedb.service[0] || g_help.state == 1) return false;
    char *text = help_snapshot_now();
    if (!text) return false;
    HelpJob *j = (HelpJob *)calloc(1, sizeof *j);
    report_id_make(j->id, sizeof j->id);
    str_set(g_help.id, j->id);
    char win[32];
    windows_build(win, sizeof win);
    size_t cap = strlen(text) * 6 + 256;
    char *esc = (char *)malloc(cap);
    j->body = (char *)malloc(cap + 256);
    if (!esc || !j->body) {
        free(esc);
        free(j->body);
        free(j);
        free(text);
        return false;
    }
    json_escape(text, esc, (i32)cap);
    snprintf(j->body, cap + 256, "{\"id\":\"%s\",\"version\":\"%s\",\"windows\":\"%s\",\"text\":\"%s\"}", j->id,
             REKODR_VERSION, win, esc);
    free(esc);
    free(text);
    InterlockedExchange(&g_help.state, 1);
    HANDLE h = thread_start(help_thread, j);
    if (!h) {
        free(j->body);
        free(j);
        InterlockedExchange(&g_help.state, 3);
        return false;
    }
    CloseHandle(h);
    return true;
}
