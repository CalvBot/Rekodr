// Links, included by rekodr.cpp after r2.cpp, which says how they work.

// ---------------------------------------------------------------------------------------------------------------
// History: <config_dir>\shares.tsv, one share a line, oldest first:
//   key  version  state  bytes  uploaded_us  lib_key  host  paused  pause_us  page_w  page_h  url
//   title  game  path  social  social_w  social_h  seconds  preview  marks
// state: 0 plays, 1 removed, 2 lost (R2Share.lost); for one not removed, 4 more when the clip was edited since
// (R2Share.edited), and 8 more when it's to play again once it has that (R2Share.bring by hand).
// A row as 0.3.1 wrote it is read too: it has `pinned` and `removed` (0 or 1 each) for `state`, and `hidden` after
// `paused`. A line that can't be read stays in the file as it is (g_r2.unread), after the rows.

static void r2_tsv_field(FILE *f, const char *s, bool last)
{
    for (; *s; s++) fputc(*s == '\t' || *s == '\n' || *s == '\r' ? ' ' : *s, f);
    fputc(last ? '\n' : '\t', f);
}

static bool r2_history_write(const Path &file, const R2Share *s, i32 n, const char *unread = 0)
{
    Path part = file;
    wcsncat(part.s, L".part", MAX_PATH - wcslen(part.s) - 1);
    FILE *f = _wfopen(part.s, L"wb");
    if (!f) return false;
    for (i32 i = 0; i < n; i++) {
        i32 state = s[i].removed ? 1 : (s[i].lost ? 2 : 0) + (s[i].edited ? 4 : 0) + (s[i].bring == 2 ? 8 : 0);
        fprintf(f, "%s\t%d\t%d\t%lld\t%lld\t%llu\t%d\t%d\t%lld\t%d\t%d\t", s[i].key, s[i].version, state, s[i].bytes,
                s[i].uploaded_us, s[i].lib_key, (int)s[i].host, (int)s[i].paused, s[i].pause_us, s[i].page_w,
                s[i].page_h);
        r2_tsv_field(f, s[i].url, false);
        r2_tsv_field(f, s[i].title, false);
        r2_tsv_field(f, s[i].game, false);
        r2_tsv_field(f, s[i].path, false);
        fprintf(f, "%d\t%d\t%d\t%.3f\t%.3f\t%lld\t", (int)s[i].social, s[i].social_w, s[i].social_h, s[i].seconds,
                s[i].preview, s[i].expires_us);
        r2_tsv_field(f, s[i].marks, true);
    }
    if (unread) fputs(unread, f);
    bool failed = ferror(f) != 0;
    if (fclose(f) || failed) {
        DeleteFileW(part.s);
        return false;
    }
    return replace_file(part.s, file.s);
}

// 0.3.1 paused a link by moving its files to another random name in the bucket (`hidden`), where they still are. The
// share goes by that name from here on, so it can end, be deleted and play again; its address changes with it, as the
// files aren't at the old one.
static void r2_history_unhide(R2Share *s, const char *hidden)
{
    char was[R2_KEY_MAX], now[R2_KEY_MAX]; // the random part of "rekodr/<16 random>/clip.mp4"
    str_set(was, s->key);
    str_set(now, hidden);
    str_set(s->key, hidden);
    if (!starts_with(was, "rekodr/") || !starts_with(now, "rekodr/")) return;
    char *a = was + 7, *b = now + 7;
    if (char *e = strchr(a, '/')) *e = 0;
    if (char *e = strchr(b, '/')) *e = 0;
    char *at = a[0] ? strstr(s->url, a) : 0;
    if (at && strlen(a) == strlen(b)) memcpy(at, b, strlen(b));
}

// `unread`, when given, gets the lines that couldn't be read, whole, from malloc; 0 when there are none. `err` is
// read_file's: why the file, which is there, can't be read.
static i32 r2_history_read(const Path &file, R2Share *out, i32 max, char **unread = 0, DWORD *err = 0)
{
    if (unread) *unread = 0;
    char *text = read_file(file.s, 0, err);
    if (!text) return 0;
    char *rest = (char *)malloc(strlen(text) + 2); // each line, taken back once it's read
    size_t rest_n = 0;
    i32 n = 0;
    for (char *line = text, *next; line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        if (!line[0] || !strcmp(line, "\r")) continue;
        size_t rest_was = rest_n, len = strlen(line);
        if (rest) {
            memcpy(rest + rest_n, line, len);
            rest_n += len;
            rest[rest_n++] = '\n';
        }
        char *f[25] = {}; // a row has 22 fields, 0.3.1's 24: one with another number is refused, never read shifted
        i32 count = 0;
        for (char *p = line; count < 25;) {
            f[count++] = p;
            char *tab = strchr(p, '\t');
            if (!tab) break;
            *tab = 0;
            p = tab + 1;
        }
        const char *hidden = "";
        bool old = count == 24;
        if (old) {
            f[2] = f[3]; // removed, 0 or 1: the same as a state
            hidden = f[9];
            memmove(f + 3, f + 4, 5 * sizeof f[0]);   // bytes to paused
            memmove(f + 8, f + 10, 14 * sizeof f[0]); // pause_us to marks
            count = 22;
        }
        if (n < max && count == 22 && strlen(f[0]) < R2_KEY_MAX && strlen(hidden) < R2_KEY_MAX &&
            atoi(f[6]) >= 0 && atoi(f[6]) < HOST_COUNT) {
            rest_n = rest_was;
            R2Share &s = out[n++];
            s = {};
            str_set(s.key, f[0]);
            s.version = atoi(f[1]);
            i32 state = atoi(f[2]);
            s.removed = (state & 3) == 1;
            s.lost = (state & 3) == 2;
            s.edited = (state & 4) != 0;
            s.bring = state & 8 ? 2 : 0;
            s.bytes = _atoi64(f[3]);
            s.uploaded_us = _atoi64(f[4]);
            s.lib_key = _strtoui64(f[5], 0, 10);
            s.host = (LinkHost)atoi(f[6]);
            s.paused = (u8)atoi(f[7]);
            s.pause_us = _atoi64(f[8]);
            if (s.paused > 3) s.paused = 0;
            s.page_w = atoi(f[9]);
            s.page_h = atoi(f[10]);
            if (s.page_w <= 0 || s.page_h <= 0) s.page_w = s.page_h = 0;
            str_set(s.url, f[11]);
            str_set(s.title, f[12]);
            str_set(s.game, f[13]);
            str_set(s.path, f[14]);
            s.social = (i8)atoi(f[15]);
            s.social_w = atoi(f[16]);
            s.social_h = atoi(f[17]);
            s.seconds = (f32)atof(f[18]);
            s.preview = (f32)atof(f[19]);
            s.expires_us = _atoi64(f[20]);
            if (s.expires_us < 0) s.expires_us = 0;
            char *cr = strchr(f[21], '\r');
            if (cr) *cr = 0;
            str_set(s.marks, f[21]);
            if (s.social < -1 || s.social > 1 || (s.social == 1 && (s.social_w <= 0 || s.social_h <= 0))) s.social = 0;
            s.plays_today = s.plays_month = s.plays_24h = s.views_month = -1;
            if (old && s.paused) {
                if (hidden[0] && !s.removed) r2_history_unhide(&s, hidden);
                else s.paused = 0; // its file never moved
            }
        }
    }
    free(text);
    if (rest && rest_n && unread) {
        rest[rest_n] = 0;
        *unread = rest;
    } else free(rest);
    return n;
}

static Path r2_history_file() { return path_join(g_app.paths.config_dir, L"shares.tsv"); }

// Going back to the version before an update puts its shares.tsv back, which hasn't the links made since. Their rows
// wait in shares.tsv.aside, beside it, until this version or a newer one reads the history again (r2_aside_merge).
static const wchar_t R2_ASIDE[] = L"shares.tsv.aside";
enum { R2_MAX_ASIDE = 2 * R2_MAX_SHARES };

// A shares.tsv that couldn't be put back then (held by another program) waits whole in <local_dir>\shares.tsv.kept1,
// the next one in kept2 and so on, and goes into the history the same way.
enum { R2_KEPT_MAX = 9 };
static Path r2_kept_path(const Path &local, i32 n)
{
    wchar_t name[32];
    swprintf(name, COUNT(name), L"shares.tsv.kept%d", n);
    return path_join(local, name);
}

struct R2List {
    R2Share *s; // malloc'd, as is unread
    i32      n;
    char    *unread;
    bool     ok; // read, or not there
};

static R2List r2_list_read(const Path &file, i32 max)
{
    R2List l = {};
    l.s = (R2Share *)malloc(max * sizeof *l.s);
    if (!l.s) return l;
    char *text = read_file(file.s, 0);
    l.ok = text || !path_exists(file.s);
    free(text);
    if (l.ok) l.n = r2_history_read(file, l.s, max, &l.unread);
    return l;
}

static void r2_list_free(R2List &l) { free(l.s), free(l.unread); }

static bool r2_list_has(const R2Share *s, i32 n, const char *key)
{
    for (i32 i = 0; i < n; i++)
        if (!strcmp(s[i].key, key)) return true;
    return false;
}

// Adds the rows of `now` that `old`, the history about to take its place, hasn't to `aside`, with those waiting there
// from an earlier time. False, with `aside` as it was, when one can't be read or it can't be written.
static bool r2_shares_aside(const Path &now, const Path &old, const Path &aside)
{
    R2List n = r2_list_read(now, R2_MAX_SHARES), o = r2_list_read(old, R2_MAX_SHARES),
           a = r2_list_read(aside, R2_MAX_ASIDE);
    bool ok = n.ok && o.ok && a.ok;
    i32 added = 0;
    for (i32 i = 0; ok && i < n.n; i++) {
        if (r2_list_has(o.s, o.n, n.s[i].key) || r2_list_has(a.s, a.n, n.s[i].key)) continue;
        if (a.n == R2_MAX_ASIDE) ok = false;
        else a.s[a.n++] = n.s[i], added++;
    }
    if (ok && added) ok = r2_history_write(aside, a.s, a.n, a.unread);
    r2_list_free(n), r2_list_free(o), r2_list_free(a);
    return ok;
}

// The rows waiting in `aside` that the history hasn't, into it by the time they were uploaded. `aside` goes once
// `file` has them; what there is no room for stays in it.
static void r2_aside_merge_locked(const Path &file, const Path &aside)
{
    if (!path_exists(aside.s)) return;
    R2List now = r2_list_read(file, R2_MAX_SHARES), a = r2_list_read(aside, R2_MAX_ASIDE);
    bool ok = now.ok && a.ok;
    i32 added = 0, left = 0;
    for (i32 i = 0; ok && i < a.n; i++) {
        if (r2_list_has(now.s, now.n, a.s[i].key)) continue;
        if (now.n == R2_MAX_SHARES) {
            if (left != i) a.s[left] = a.s[i];
            left++;
            continue;
        }
        i32 at = now.n++;
        for (; at > 0 && now.s[at - 1].uploaded_us > a.s[i].uploaded_us; at--) now.s[at] = now.s[at - 1];
        now.s[at] = a.s[i];
        added++;
    }
    if (ok && added) ok = r2_history_write(file, now.s, now.n, now.unread);
    if (ok) {
        memcpy(g_r2.shares, now.s, now.n * sizeof now.s[0]);
        g_r2.count = now.n;
        ok = left || a.unread ? r2_history_write(aside, a.s, left, a.unread) : delete_file(aside.s);
    }
    if (added || !ok)
        log_line("r2: %d links from before the version went back%s", added,
                 ok ? " are in the list again" : " couldn't all be put in the list: tried again at the next start");
    r2_list_free(now), r2_list_free(a);
}

// Under the lock.
static Path r2_deleting_file();
static i32 r2_keys_list(const Path &file, char (*keys)[R2_KEY_MAX], i32 max);
static i32 r2_find_locked(const char *key);
static void r2_deleting_note(const char *key, bool add);
static bool r2_room_locked();
static void r2_save_locked();

// The tries at a shares.tsv that can't be read: until one works it isn't written, the keys in links-deleting.txt stay,
// and the links made meanwhile are in memory, to go into it then. Under the lock.
static ReadTries g_r2_tries;

static void r2_load_locked()
{
    if (g_r2.loaded || g_r2_tries.over) return;
    i32 made_n = g_r2_tries.first_ms ? g_r2.count : 0; // since the first try
    R2Share *made = made_n ? (R2Share *)malloc(made_n * sizeof *made) : 0;
    if (made_n && !made) return;
    if (made) memcpy(made, g_r2.shares, made_n * sizeof *made);
    char *unread;
    DWORD err;
    i32 n = r2_history_read(r2_history_file(), g_r2.shares, R2_MAX_SHARES, &unread, &err);
    if (err && err != ERROR_PATH_NOT_FOUND) {
        if (!g_r2_tries.first_ms) {
            g_r2.count = 0;
            log_line("r2: shares.tsv can't be read (%lu): it's left as it is and tried again", err);
        }
        read_tries_failed(&g_r2_tries, "r2: shares.tsv");
        free(made);
        return;
    }
    g_r2_tries = {};
    g_r2.loaded = true;
    free(g_r2.unread);
    g_r2.unread = unread;
    g_r2.count = n;
    if (g_r2.unread) log_line("r2: shares.tsv has lines that can't be read: they stay in it as they are");
    r2_aside_merge_locked(r2_history_file(), path_join(g_app.paths.config_dir, R2_ASIDE));
    for (i32 k = 1; k <= R2_KEPT_MAX; k++)
        r2_aside_merge_locked(r2_history_file(), r2_kept_path(g_app.paths.local_dir, k));
    static char keys[R2_MAX_SHARES][R2_KEY_MAX];
    i32 key_n = r2_keys_list(r2_deleting_file(), keys, R2_MAX_SHARES);
    for (i32 k = 0; k < key_n; k++) {
        i32 i = r2_find_locked(keys[k]);
        if (i >= 0) g_r2.shares[i].deleting = true; // tried again at the next r2_tick
        else r2_deleting_note(keys[k], false); // its entry went as it was deleted
    }
    for (i32 i = 0; i < made_n; i++) {
        i32 at = r2_find_locked(made[i].key);
        if (at < 0 && !r2_room_locked()) break;
        g_r2.shares[at < 0 ? g_r2.count++ : at] = made[i];
    }
    free(made);
    if (made_n) r2_save_locked();
}

static void r2_save_locked()
{
    g_r2.gen++;
    if (g_r2_tries.first_ms) return; // unread: written once it has been read (r2_load_locked)
    if (!r2_history_write(r2_history_file(), g_r2.shares, g_r2.count, g_r2.unread)) log_line("r2: couldn't write shares.tsv");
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

// Lists of keys in the settings folder, one key a line:
// - links-coming.txt: links whose clip is still to go up after their small copy and page (r2_upload_first). A key
//   still listed at the start was cut off by a quit, a crash or a kill (tl_coming_poll).
// - links-deleting.txt: links asked to be deleted whose files aren't all out of the bucket yet (r2_delete). Their
//   entries stay in shares.tsv, hidden, and r2_tick tries again until every file has gone.
static SRWLOCK g_r2_keys_lock = SRWLOCK_INIT;

static Path r2_coming_file() { return path_join(g_app.paths.config_dir, L"links-coming.txt"); }
static Path r2_deleting_file() { return path_join(g_app.paths.config_dir, L"links-deleting.txt"); }

// The keys `file` lists, at most `max`; returns how many.
static i32 r2_keys_list(const Path &file, char (*keys)[R2_KEY_MAX], i32 max)
{
    AcquireSRWLockShared(&g_r2_keys_lock);
    i64 len = 0;
    char *text = read_file(file.s, &len);
    ReleaseSRWLockShared(&g_r2_keys_lock);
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

// Lists `key` in `file` (add) or takes it off; the file goes when nothing is left in it.
static void r2_keys_note(const Path &file, const char *key, bool add)
{
    if (!key || !key[0]) return;
    static char keys[R2_MAX_SHARES][R2_KEY_MAX];
    AcquireSRWLockExclusive(&g_r2_keys_lock);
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
        if (!n) delete_file(file.s);
        else {
            Path tmp = file;
            wcscat_s(tmp.s, MAX_PATH, L".tmp");
            FILE *f = _wfopen(tmp.s, L"wb");
            bool ok = f != 0;
            for (i32 i = 0; f && i < n; i++) ok = fprintf(f, "%s\n", keys[i]) > 0 && ok;
            if (f && fclose(f)) ok = false;
            if (!ok || !replace_file(tmp.s, file.s)) {
                DeleteFileW(tmp.s);
                log_line("r2: couldn't note %s in %ls", key, wcsrchr(file.s, L'\\') + 1);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_r2_keys_lock);
}

static i32 r2_coming_list(char (*keys)[R2_KEY_MAX], i32 max) { return r2_keys_list(r2_coming_file(), keys, max); }
static void r2_coming_note(const char *key, bool add) { r2_keys_note(r2_coming_file(), key, add); }
static void r2_deleting_note(const char *key, bool add) { r2_keys_note(r2_deleting_file(), key, add); }

// The share a name in the bucket belongs to: its file, its pause mark (r2_paused_key), and with a page, the page and
// picture.
static i32 r2_find_object_locked(const char *name)
{
    for (i32 i = 0; i < g_r2.count; i++) {
        const R2Share &s = g_r2.shares[i];
        if (!strcmp(s.key, name)) return i;
        char k[R2_KEY_MAX];
        r2_paused_key(s.key, k);
        if (!strcmp(k, name)) return i;
        if (s.social == 1) {
            r2_social_key(s.key, k);
            if (!strcmp(k, name)) return i;
        }
        if (!s.page_w) continue;
        r2_data_key(s.key, k);
        if (!strcmp(k, name)) return i;
        r2_thumb_key(s.key, k);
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

// Whether an entry stays in a full history: its link plays, or its files are still in the bucket (paused, or its delete
// is to be tried again). Without its entry a link couldn't be paused or deleted any more.
static bool r2_keeps_entry(const R2Share &s) { return r2_share_live(s) || r2_in_bucket(s); }

static const char R2_LIST_FULL[] = "Your list of links is full: delete old ones first, in Options > Sharing";

// Room in the history for one more: when it's full, the oldest entry that needn't stay goes. False when all must.
static bool r2_room_locked()
{
    if (g_r2.count < R2_MAX_SHARES) return true;
    for (i32 i = 0; i < g_r2.count; i++)
        if (!r2_keeps_entry(g_r2.shares[i])) {
            r2_drop_locked(i);
            return true;
        }
    return false;
}

// Why job `slot` can't make a new link: the history has no room for it beside the links the other jobs are making.
// 0 when it can.
static const char *r2_list_full(i32 slot)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 stay = 0;
    for (i32 i = 0; i < g_r2.count; i++) stay += r2_keeps_entry(g_r2.shares[i]);
    for (i32 i = 0; i < COUNT(g_r2.jobs); i++)
        stay += i != slot && g_r2.jobs[i].id && g_r2.jobs[i].state < R2_DONE && !g_r2.work[i].keep &&
                !g_r2.work[i].key[0]; // once it has a key, its link is in the history
    ReleaseSRWLockExclusive(&g_r2.lock);
    return stay < R2_MAX_SHARES ? 0 : R2_LIST_FULL;
}
