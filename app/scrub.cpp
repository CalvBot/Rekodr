// Scrubbing text that leaves the PC: log lines and settings in shared logs, setup codes and charge reports. What goes
// is the shape of the problem, never the player's names. Out:
// - the player's own names (ScrubKnown: the bucket, links' name, keys, each share's link, title and file) as <name>,
//   the Cloudflare account ID as <account>, the Windows user name as <user> (in paths too);
// - links as <url>; in a path, the user's folder name as <user> and a file's name as <file> (its extension stays);
// - anything quoted as "<text>"; hosts, e-mail addresses and keys or routes with a / as <name>; IPv4 and IPv6
//   addresses as <ip>; long digit or hex runs, base64 and words of letters and digits mixed as <id>.
// Counts, units (12.5MB, 1080p, 1920x1080), versions, error codes and plain words stay.

enum { SCRUB_KNOWN = 200, SCRUB_KNOWN_LEN = 260 };
struct ScrubKnown {
    char vals[SCRUB_KNOWN][SCRUB_KNOWN_LEN];
    i32  n;
    char account[40]; // the Cloudflare account ID
    char user[128];   // the Windows user name, as in C:\Users\<name> (UTF-8)
};

static void scrub_known_add(ScrubKnown *k, const char *s, i32 len = -1)
{
    if (len < 0) len = (i32)strlen(s);
    while (len > 0 && *s == ' ') s++, len--;
    while (len > 0 && s[len - 1] == ' ') len--;
    if (len < 3 || k->n >= SCRUB_KNOWN) return;
    if (len >= SCRUB_KNOWN_LEN) len = SCRUB_KNOWN_LEN - 1; // a long title's start; the rest is caught below
    for (i32 i = 0; i < k->n; i++)
        if ((i32)strlen(k->vals[i]) == len && !_strnicmp(k->vals[i], s, len)) return;
    memcpy(k->vals[k->n], s, len);
    k->vals[k->n++][len] = 0;
}

// A file's path: the path, its name and its name without the extension.
static void scrub_known_path(ScrubKnown *k, const char *path)
{
    scrub_known_add(k, path);
    const char *name = path;
    for (const char *p = path; *p; p++)
        if (*p == '\\' || *p == '/') name = p + 1;
    scrub_known_add(k, name);
    const char *dot = strrchr(name, '.');
    if (dot) scrub_known_add(k, name, (i32)(dot - name));
}

// A link: the link, its host, and a workers.dev host's subdomain (the links' name).
static void scrub_known_url(ScrubKnown *k, const char *url)
{
    scrub_known_add(k, url);
    const char *h = strstr(url, "://");
    if (!h) return;
    h += 3;
    i32 hl = (i32)strcspn(h, "/?#:");
    scrub_known_add(k, h, hl);
    const char *wd = strstr(h, ".workers.dev");
    if (!wd || wd - h > hl) return;
    const char *sub = h;
    for (const char *p = h; p < wd; p++)
        if (*p == '.') sub = p + 1;
    scrub_known_add(k, sub, (i32)(wd - sub));
}

// A bucket key: the key and each of its parts but the file's fixed name.
static void scrub_known_key(ScrubKnown *k, const char *key)
{
    scrub_known_add(k, key);
    for (const char *s = key; *s;) {
        i32 n = (i32)strcspn(s, "/");
        if (n >= 8) scrub_known_add(k, s, n);
        s += n + (s[n] == '/');
    }
}

// The user name from %USERPROFILE%'s last folder.
static void scrub_known_user(ScrubKnown *k)
{
    wchar_t wp[MAX_PATH];
    char p[MAX_PATH * 3];
    k->user[0] = 0;
    if (!GetEnvironmentVariableW(L"USERPROFILE", wp, MAX_PATH)) return;
    wide_to_utf8(wp, p, sizeof p);
    const char *name = strrchr(p, '\\');
    strcpy_s(k->user, name ? name + 1 : p);
}

static bool scrub_word(char c) { return isalnum((u8)c) || c == '_' || c == '-'; }

// The app's own files, kept by name.
static const char *const SCRUB_FILES[] = {"worker.txt", "count.txt", "shares.tsv", "links-coming.txt",
                                          "clip.mp4", "thumb.jpg", "worker.js", "good.json",
                                          "settings.txt", "rekodr-native.log", "record.log", "export.log"};

// A clip's file as the log names it (log_file): its tag and one of Rekodr's own extensions, as in "#8225.rkdr".
static bool scrub_log_file(const char *t, i32 n)
{
    static const char *const EXTS[] = {".rkdr", ".wave", ".txt"};
    if (n < 6 || t[0] != '#') return false;
    for (i32 i = 1; i < 5; i++)
        if (!isdigit((u8)t[i])) return false;
    for (const char *e : EXTS)
        if ((i32)strlen(e) == n - 5 && !_strnicmp(t + 5, e, n - 5)) return true;
    return false;
}

// What a word is sent as: 0 to keep it, or the mark that replaces it.
static const char *scrub_token(const char *t, i32 n)
{
    if (n >= 2 && t[0] == '<' && t[n - 1] == '>') return 0; // a mark already
    i32 digits = 0, letters = 0, upper_after = 0, dots = 0, colons = 0, slashes = 0, hexrun = 0, digitrun = 0;
    bool hexletter = false, at = false, dotted_name = false, odd = false;
    for (i32 i = 0, h = 0, d = 0; i < n; i++) {
        char c = t[i];
        if (isdigit((u8)c)) digits++;
        else if (isalpha((u8)c)) letters++;
        if (i && isupper((u8)c) && islower((u8)t[i - 1])) upper_after++;
        if (c == '.') {
            dots++;
            if (i && i + 1 < n && isalnum((u8)t[i - 1]) && isalpha((u8)t[i + 1])) dotted_name = true;
        }
        if (c == ':') colons++;
        if (c == '/') slashes++;
        if (c == '@') at = true;
        if (c == '+' || c == '=' || c == '%' || c == '~') odd = true;
        if (isxdigit((u8)c)) {
            if (isalpha((u8)c)) hexletter = true;
            if (++h > hexrun) hexrun = h;
        } else h = 0;
        if (isdigit((u8)c)) {
            if (++d > digitrun) digitrun = d;
        } else d = 0;
    }
    if (at) return "<name>";
    if (dots == 3 && !letters && colons <= 1 && digits + dots + colons == n) { // IPv4, maybe a port; else a version
        bool ip = true;
        for (const char *p = t; p < t + n && ip; p = strchr(p, '.') ? strchr(p, '.') + 1 : t + n)
            ip = atoi(p) <= 255;
        if (ip) return "<ip>";
    }
    static const char HEX[] = "0123456789abcdefABCDEF";
    if (n == 9 && t[4] == ':' && strspn(t, HEX) == 4 && strspn(t + 5, HEX) == 4)
        return 0; // a device's PCI id (10de:2782)
    if (colons >= 2 && (hexletter || strstr(t, "::"))) { // IPv6
        bool hex = true;
        for (i32 i = 0; i < n; i++)
            if (!isxdigit((u8)t[i]) && t[i] != ':' && t[i] != '.') hex = false;
        if (hex) return "<ip>";
    }
    if (slashes) { // a unit (MB/s) or a fraction stays; a key or a route doesn't
        bool unit = slashes == 1 && n <= 9 && !digits, frac = digits + slashes == n;
        return unit || frac ? 0 : "<name>";
    }
    if (scrub_log_file(t, n)) return 0;
    if (dotted_name) { // a host or a file; an exe or a dll is a program's name
        for (const char *f : SCRUB_FILES)
            if ((i32)strlen(f) == n && !_strnicmp(f, t, n)) return 0;
        if (n > 4 && (!_strnicmp(t + n - 4, ".exe", 4) || !_strnicmp(t + n - 4, ".dll", 4))) return 0;
        return "<name>";
    }
    if (digitrun >= 15 || hexrun >= 16 || n >= 24) return "<id>";
    // A name made of short lower-case words joined by _ (h264_nvenc, av1_amf, auto_marks) is a program's own
    bool ident = strchr(t, '_') != 0;
    for (i32 i = 0, part = 0; i < n && ident; i++) {
        part = t[i] == '_' ? 0 : part + 1;
        if (part > 8 || (!islower((u8)t[i]) && !isdigit((u8)t[i]) && t[i] != '_')) ident = false;
    }
    if (ident) return 0;
    static const char *const MODS[] = {"Ctrl+", "Alt+", "Shift+", "Win+"}; // a key with its modifiers
    for (const char *m : MODS)
        if (!_strnicmp(t, m, strlen(m))) return 0;
    if (odd && n >= 12) return "<id>"; // base64
    if (letters && digits && n >= 6) {
        // a number with its unit (1080p, 12.5MB, 100ms), a size (1920x1080) or a code (0xc0000005) stays
        i32 i = 0;
        if (t[0] == '+' || t[0] == '-') i++;
        while (i < n && (isdigit((u8)t[i]) || t[i] == '.' || t[i] == ',')) i++;
        bool unit = i > 0 && n - i <= 5;
        for (i32 q = i; q < n; q++)
            if (!isalpha((u8)t[q]) && t[q] != '%') unit = false;
        if (unit) return 0;
        const char *x = (const char *)memchr(t, 'x', n);
        if (x && x > t && x < t + n - 1) {
            bool size = true;
            for (i32 q = 0; q < n; q++)
                if (t + q != x && !isdigit((u8)t[q])) size = false;
            if (size) return 0;
        }
        if (n <= 10 && t[0] == '0' && t[1] == 'x' && hexrun == n - 2) return 0;
        return "<id>";
    }
    if (upper_after >= 3 && strncmp(t, "Rekodr", 6)) return "<id>"; // random letters
    return 0;
}

// Whether a path starts at `s` in the text `in`
static bool scrub_path_at(const char *in, const char *s)
{
    return (isalpha((u8)s[0]) && s[1] == ':' && s[2] == '\\' && (s == in || !scrub_word(s[-1]))) ||
           (s[0] == '\\' && s[1] == '\\');
}

// The end of the file extension that starts at the dot `d`, before `e`; 0 when that is none (a number's decimals)
static const char *scrub_ext_end(const char *d, const char *e)
{
    const char *x = d + 1;
    while (x < e && isalnum((u8)*x)) x++;
    return x - d >= 3 && x - d <= 6 && isalpha((u8)d[1]) ? x : 0;
}

// The end of the path at `s`, as far as it must be cleaned: a file's name can hold ", ", " (" or a quote mark, so it
// ends after the last extension before what surely isn't the path's (log_path_end, another path, a link, a later
// word with a / in it, which no name can hold). Without an extension it ends where a folder's name likely does: at
// ", ", " (", a quote mark or ")", or at a space after a dot and a few letters or digits.
static const char *scrub_path_end(const char *s)
{
    const char *end = log_path_end(s);
    for (const char *p = s + 3; p < end; p++) {
        if (*p != '\\' && !scrub_word(*p) && scrub_path_at(s, p + 1)) end = p;
        if (!strncmp(p, "://", 3)) {
            while (p > s + 3 && p[-1] != ' ') p--;
            end = p;
        }
        if (*p == '/') {
            const char *w = p;
            bool own = false; // right after the path's own text a / only parts two folders
            while (w > s + 3 && w[-1] != ' ') {
                w--;
                if (*w == '\\' || (*w == '.' && scrub_ext_end(w, p))) own = true;
            }
            if (!own && w > s + 3) end = w;
        }
    }
    const char *last = s + 2, *file = 0; // its last part, and where a file's name ends in it
    for (const char *p = last; p < end; p++)
        if (*p == '\\' || *p == '/') last = p + 1;
    for (const char *p = last; p < end; p++)
        if (*p == '.')
            if (const char *x = scrub_ext_end(p, end)) file = x;
    if (file) return file;
    const char *e = last;
    auto after_file = [&](const char *sp) {
        const char *x = sp;
        while (x > s && isalnum((u8)x[-1]) && sp - x <= 5) x--;
        return sp - x >= 2 && sp - x <= 5 && x - s > 1 && x[-1] == '.' && x[-2] != '\\' && x[-2] != '/';
    };
    while (e < end && *e != '\'' && *e != ')' && !(e[0] == ',' && e[1] == ' ') &&
           !(e[0] == ' ' && (e[1] == '(' || after_file(e))))
        e += !_strnicmp(e, "s (x86)", 7) ? 7 : 1; // Program Files (x86) goes on
    while (e > s && e[-1] == ' ') e--;
    return e;
}

// A path's text from s to e into put: the user's folder as <user>, also with words after it, a file's name as <file>
// with its extension, a folder that is one of the player's names as <name>. A part with an extension before more
// words or a / is a file and the text up to a later path ("cut.mp4 to Clips\Source"): all <file>.
template <typename Put> static void scrub_path(const char *s, const char *e, const ScrubKnown &k, Put put)
{
    i32 ul = (i32)strlen(k.user);
    while (s < e) {
        const char *sep = s;
        while (sep < e && *sep != '\\' && *sep != '/') sep++;
        i32 n = (i32)(sep - s);
        bool known = false;
        for (i32 i = 0; i < k.n && !known; i++)
            known = (i32)strlen(k.vals[i]) == n && !_strnicmp(k.vals[i], s, n);
        const char *dot = 0;
        for (const char *p = s; p < sep; p++)
            if (*p == '.') dot = p;
        bool file = sep == e && dot && dot > s && sep - dot >= 2 && sep - dot <= 6;
        bool program = file && (!_strnicmp(dot, ".exe", 4) || !_strnicmp(dot, ".dll", 4));
        for (const char *p = s; program && p < dot; p++) { // "my clip.mp4 in player.exe" is no program's name
            const char *x = *p == '.' ? scrub_ext_end(p, dot) : 0;
            if (x && *x != '.') program = false;
        }
        bool user = ul && n >= ul && !_strnicmp(s, k.user, ul), words = false;
        for (const char *p = s + 1; sep < e && p < sep; p++)
            if (*p == '.')
                if (const char *x = scrub_ext_end(p, sep)) words |= *x == ' ' || (x == sep && *sep == '/');
        if (user && n == ul) put("<user>", 6);
        else if (file && !program) {
            put("<file>", 6);
            put(dot, (i32)(sep - dot));
        } else if (words) put("<file>", 6);
        else if (known) put("<name>", 6);
        else if (user && s[ul] == ' ') {
            put("<user>", 6);
            put(s + ul, n - ul);
        } else put(s, n);
        if (sep < e) put(sep, 1);
        s = sep + (sep < e);
    }
}

// One line made fit to send, into out (see the top of the file).
static void scrub_text(const char *in, const ScrubKnown &k, char *out, i32 cap)
{
    i32 w = 0;
    auto put = [&](const char *s, i32 n) {
        for (i32 i = 0; i < n && w < cap - 1; i++) out[w++] = s[i];
    };
    i32 al = (i32)strlen(k.account), ul = (i32)strlen(k.user);
    for (const char *s = in; *s && *s != '\r' && *s != '\n';) {
        bool start = s == in || !scrub_word(s[-1]);
        if (!_strnicmp(s, "http://", 7) || !_strnicmp(s, "https://", 8)) {
            put("<url>", 5);
            while (*s && *s != ' ' && *s != '\r' && *s != '\n' && *s != '"' && *s != '\'' && *s != ')') s++;
            continue;
        }
        if (scrub_path_at(in, s)) {
            const char *e = scrub_path_end(s);
            scrub_path(s, e, k, put);
            s = e;
            continue;
        }
        if (start) { // the player's own names, the longest that fits
            if (al >= 8 && !_strnicmp(s, k.account, al) && !scrub_word(s[al])) {
                put("<account>", 9);
                s += al;
                continue;
            }
            if (ul >= 2 && !_strnicmp(s, k.user, ul) && !scrub_word(s[ul])) {
                put("<user>", 6);
                s += ul;
                continue;
            }
            i32 best = 0;
            for (i32 i = 0; i < k.n; i++) {
                i32 l = (i32)strlen(k.vals[i]);
                if (l > best && !_strnicmp(s, k.vals[i], l) && !scrub_word(s[l])) best = l;
            }
            if (best) {
                put("<name>", 6);
                s += best;
                continue;
            }
        }
        if (*s == '\'' && scrub_path_at(in, s + 1)) { // the path can hold one too
            put(s, 1);
            s++;
            continue;
        }
        if (log_quote_at(in, s)) {
            const char *e = log_quote_end(s);
            if (e) {
                put(s, 1);
                put("<text>", 6);
                put(e, 1);
                s = e + 1;
                continue;
            }
        }
        if (*s == ' ' || strchr(",;()[]{}|", *s)) {
            put(s, 1);
            s++;
            continue;
        }
        // A word, to a space or a bracket; a full stop, colon or the like at its end isn't part of it
        const char *e = s;
        while (*e && *e != ' ' && *e != '\r' && *e != '\n' && !strchr(",;()[]{}|\"", *e)) e++;
        const char *core = e;
        while (core > s && strchr(".:!?'", core[-1])) core--;
        const char *mark = scrub_token(s, (i32)(core - s));
        if (mark) put(mark, (i32)strlen(mark));
        else put(s, (i32)(core - s));
        put(core, (i32)(e - core));
        s = e;
    }
    out[w] = 0;
}
