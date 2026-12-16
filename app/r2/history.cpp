// Links, included by rekodr.cpp after r2.cpp, which says how they work.

// ---------------------------------------------------------------------------------------------------------------
// History: <config_dir>\shares.tsv, one share a line, oldest first:
//   key  version  state  bytes  uploaded_us  lib_key  host  paused  hidden  pause_us  page_w  page_h  url
//   title  game  path  social  social_w  social_h  seconds  preview  marks
// state: 0 plays, 1 removed, 2 lost (R2Share.lost).

static void r2_tsv_field(FILE *f, const char *s, bool last)
{
    for (; *s; s++) fputc(*s == '\t' || *s == '\n' || *s == '\r' ? ' ' : *s, f);
    fputc(last ? '\n' : '\t', f);
}

static bool r2_history_write(const Path &file, const R2Share *s, i32 n)
{
    Path part = file;
    wcsncat(part.s, L".part", MAX_PATH - wcslen(part.s) - 1);
    FILE *f = _wfopen(part.s, L"wb");
    if (!f) return false;
    for (i32 i = 0; i < n; i++) {
        fprintf(f, "%s\t%d\t%d\t%lld\t%lld\t%llu\t%d\t%d\t%s\t%lld\t%d\t%d\t", s[i].key, s[i].version,
                s[i].removed ? 1 : s[i].lost ? 2 : 0, s[i].bytes, s[i].uploaded_us, s[i].lib_key, (int)s[i].host,
                (int)s[i].paused, s[i].hidden, s[i].pause_us, s[i].page_w, s[i].page_h);
        r2_tsv_field(f, s[i].url, false);
        r2_tsv_field(f, s[i].title, false);
        r2_tsv_field(f, s[i].game, false);
        r2_tsv_field(f, s[i].path, false);
        fprintf(f, "%d\t%d\t%d\t%.3f\t%.3f\t%lld\t", (int)s[i].social, s[i].social_w, s[i].social_h, s[i].seconds,
                s[i].preview, s[i].expires_us);
        r2_tsv_field(f, s[i].marks, true);
    }
    bool ok = fclose(f) == 0;
    return ok && MoveFileExW(part.s, file.s, MOVEFILE_REPLACE_EXISTING);
}

static i32 r2_history_read(const Path &file, R2Share *out, i32 max)
{
    char *text = read_file(file.s, 0);
    if (!text) return 0;
    i32 n = 0;
    for (char *line = text; line && *line && n < max;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *f[24] = {}; // a row has 23 fields: one with more or fewer is refused, never read shifted
        i32 count = 0;
        for (char *p = line; count < 24;) {
            f[count++] = p;
            char *tab = strchr(p, '\t');
            if (!tab) break;
            *tab = 0;
            p = tab + 1;
        }
        if (count == 23 && strlen(f[0]) < R2_KEY_MAX && strlen(f[8]) < R2_KEY_MAX &&
            atoi(f[6]) >= 0 && atoi(f[6]) < HOST_COUNT) {
            R2Share &s = out[n++];
            s = {};
            str_set(s.key, f[0]);
            s.version = atoi(f[1]);
            s.removed = f[2][0] == '1';
            s.lost = f[2][0] == '2';
            s.bytes = _atoi64(f[3]);
            s.uploaded_us = _atoi64(f[4]);
            s.lib_key = _strtoui64(f[5], 0, 10);
            s.host = (LinkHost)atoi(f[6]);
            s.paused = (u8)atoi(f[7]);
            str_set(s.hidden, f[8]);
            s.pause_us = _atoi64(f[9]);
            if (s.paused > 3 || (s.paused && !s.hidden[0])) s.paused = 0;
            s.page_w = atoi(f[10]);
            s.page_h = atoi(f[11]);
            if (s.page_w <= 0 || s.page_h <= 0) s.page_w = s.page_h = 0;
            str_set(s.url, f[12]);
            str_set(s.title, f[13]);
            str_set(s.game, f[14]);
            str_set(s.path, f[15]);
            s.social = (i8)atoi(f[16]);
            s.social_w = atoi(f[17]);
            s.social_h = atoi(f[18]);
            s.seconds = (f32)atof(f[19]);
            s.preview = (f32)atof(f[20]);
            s.expires_us = _atoi64(f[21]);
            if (s.expires_us < 0) s.expires_us = 0;
            char *cr = strchr(f[22], '\r');
            if (cr) *cr = 0;
            str_set(s.marks, f[22]);
            if (s.social < -1 || s.social > 1 || (s.social == 1 && (s.social_w <= 0 || s.social_h <= 0))) s.social = 0;
            s.plays_today = s.plays_month = s.plays_24h = s.views_month = -1;
        }
        line = next;
    }
    free(text);
    return n;
}

static Path r2_history_file() { return path_join(g_app.paths.config_dir, L"shares.tsv"); }

// Under the lock.
static void r2_load_locked()
{
    if (g_r2.loaded) return;
    g_r2.loaded = true;
    g_r2.count = r2_history_read(r2_history_file(), g_r2.shares, R2_MAX_SHARES);
}

static void r2_save_locked()
{
    g_r2.gen++;
    if (!r2_history_write(r2_history_file(), g_r2.shares, g_r2.count)) log_line("r2: couldn't write shares.tsv");
}

// Whether `host` (its first `n` characters) is this app's Worker on a workers.dev address: rekodr.<name>.workers.dev
static bool r2_dev_host(const char *host, i32 n)
{
    static const char dev[] = ".workers.dev";
    i32 head = (i32)strlen(R2_WORKER_NAME), tail = (i32)strlen(dev);
    return n > head + 1 + tail && !strncmp(host, R2_WORKER_NAME, head) && host[head] == '.' &&
           !strncmp(host + n - tail, dev, tail);
}

// A link of this app's Worker on another workers.dev name than `base`'s (the links' address now, https://rekodr.
// <name>.workers.dev) is moved onto `base`: https://rekodr.<old>.workers.dev/<rest> becomes <base>/<rest>, as the
// Worker answers on the new name alone. The clip stays where it is in the bucket. False when `url` isn't such a link
// or is on `base` already.
static bool r2_url_rebase(char *url, i32 cap, const char *base)
{
    if (!starts_with(url, "https://") || !starts_with(base, "https://")) return false;
    i32 blen = (i32)strlen(base);
    while (blen > 0 && base[blen - 1] == '/') blen--;
    const char *host = url + 8, *rest = strchr(host, '/');
    i32 hlen = rest ? (i32)(rest - host) : (i32)strlen(host);
    if (!r2_dev_host(host, hlen) || !r2_dev_host(base + 8, blen - 8)) return false;
    if (hlen == blen - 8 && !strncmp(host, base + 8, hlen)) return false;
    char out[1024];
    i32 n = snprintf(out, sizeof out, "%.*s%s", blen, base, rest ? rest : "");
    if (n < 0 || n >= cap || n >= (i32)sizeof out) return false;
    memcpy(url, out, n + 1);
    return true;
}

static i32 r2_find_locked(const char *key)
{
    for (i32 i = 0; i < g_r2.count; i++)
        if (!strcmp(g_r2.shares[i].key, key)) return i;
    return -1;
}

// Links whose clip is still to go up after their small copy and page (r2_upload_first): <config_dir>\links-coming.txt,
// one key a line. A key still listed at the start was cut off by a crash or a kill (tl_coming_poll).
static SRWLOCK g_r2_coming_lock = SRWLOCK_INIT;

static Path r2_coming_file() { return path_join(g_app.paths.config_dir, L"links-coming.txt"); }

// The keys listed, at most `max`; returns how many.
static i32 r2_coming_list(char (*keys)[R2_KEY_MAX], i32 max)
{
    AcquireSRWLockShared(&g_r2_coming_lock);
    i64 len = 0;
    char *text = read_file(r2_coming_file().s, &len);
    ReleaseSRWLockShared(&g_r2_coming_lock);
    i32 n = 0;
    for (char *line = text, *next; line && *line && n < max; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *cr = strchr(line, '\r');
        if (cr) *cr = 0;
        if (line[0] && strlen(line) < R2_KEY_MAX) str_set(keys[n++], line);
    }
    free(text);
    return n;
}

// Lists `key` (add) or takes it off; the file goes when nothing is left in it.
static void r2_coming_note(const char *key, bool add)
{
    if (!key || !key[0]) return;
    static char keys[R2_MAX_SHARES][R2_KEY_MAX];
    AcquireSRWLockExclusive(&g_r2_coming_lock);
    Path file = r2_coming_file();
    i64 len = 0;
    char *text = read_file(file.s, &len);
    i32 n = 0;
    bool had = false;
    for (char *line = text, *next; line && *line && n < R2_MAX_SHARES - 1; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *cr = strchr(line, '\r');
        if (cr) *cr = 0;
        if (!line[0] || strlen(line) >= R2_KEY_MAX) continue;
        if (!strcmp(line, key)) {
            had = true;
            continue;
        }
        str_set(keys[n++], line);
    }
    free(text);
    if (add) str_set(keys[n++], key);
    if (add || had) {
        if (!n) DeleteFileW(file.s);
        else {
            Path tmp = file;
            wcscat_s(tmp.s, MAX_PATH, L".tmp");
            FILE *f = _wfopen(tmp.s, L"wb");
            bool ok = f != 0;
            for (i32 i = 0; f && i < n; i++) ok = fprintf(f, "%s\n", keys[i]) > 0 && ok;
            if (f && fclose(f)) ok = false;
            if (!ok || !MoveFileExW(tmp.s, file.s, MOVEFILE_REPLACE_EXISTING)) {
                DeleteFileW(tmp.s);
                log_line("r2: couldn't note %s in links-coming.txt", key);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_r2_coming_lock);
}

// The share a name in the bucket belongs to: its file (where it is now), and with a page, the page and picture.
static i32 r2_find_object_locked(const char *name)
{
    for (i32 i = 0; i < g_r2.count; i++) {
        const R2Share &s = g_r2.shares[i];
        if (!strcmp(s.key, name) || (s.paused && !strcmp(s.hidden, name))) return i;
        char k[R2_KEY_MAX];
        if (s.social == 1) {
            r2_social_key(r2_object_key(s), k);
            if (!strcmp(k, name)) return i;
        }
        if (!s.page_w) continue;
        r2_data_key(s.key, k);
        if (!strcmp(k, name)) return i;
        r2_thumb_key(r2_object_key(s), k);
        if (!strcmp(k, name)) return i;
    }
    return -1;
}

static void r2_drop_locked(i32 i)
{
    g_r2.count--;
    memmove(g_r2.shares + i, g_r2.shares + i + 1, (g_r2.count - i) * sizeof g_r2.shares[0]);
}

// Drops the entry `key` names, if any (the share a new one takes the place of).
static void r2_replace_locked(const char *key)
{
    i32 i = key[0] ? r2_find_locked(key) : -1;
    if (i >= 0) r2_drop_locked(i);
}

// A full history makes room for one more: the oldest entry whose link no longer plays, else the oldest.
static void r2_room_locked()
{
    if (g_r2.count < R2_MAX_SHARES) return;
    i32 drop = 0;
    for (i32 i = 0; i < g_r2.count; i++)
        if (!r2_share_live(g_r2.shares[i]) && !r2_in_bucket(g_r2.shares[i])) { drop = i; break; }
    r2_drop_locked(drop);
}
