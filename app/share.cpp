// share.cpp: Share (app.h). One click makes what the clip needs: a file at its recommended size, a file squeezed to
// the player's max size, or a link. save.cpp makes the files (share_rate) and r2.cpp the links; this file decides,
// follows the job, puts the result on the clipboard and gives the same result again for the same clip, edit and
// settings while the file is kept (share_keep_days).

static bool clipboard_copy_file(const wchar_t *path); // library.cpp
static void telemetry_shared();                        // telemetry.cpp

// The hosts a link can go to now.
struct ShareHosts {
    bool bucket;           // the player's own R2 bucket is set up
    char uploaders[256];   // the ShareX uploaders switched on (link_uploaders), "" = none
    i64  bucket_limit;     // Rekodr's space in the bucket (r2_space), 0 = not checked
};

// A size as Share's menu says it: "18 MB", "2 GB" (in MiB, as Discord counts).
static void share_size_text(i64 bytes, char *out, i32 cap)
{
    f64 mb = bytes / SHARE_MIB;
    if (mb >= 1000) snprintf(out, cap, "%g GB", floor(mb / 100 + 0.5) / 10);
    else if (mb >= 10) snprintf(out, cap, "%.0f MB", mb);
    else snprintf(out, cap, "%.1f MB", mb);
}

// The lowest quality a copy may be lowered to, as a fraction of the recommended bitrate: `min_quality` percent,
// kept to 50 to 100.
static f64 share_floor(i32 min_quality)
{
    return (min_quality < 50 ? 50 : min_quality > 100 ? 100 : min_quality) / 100.0;
}

// The decision for a clip of recommended size `reco`, with quality lowered to fit down to `floor` of it. A file: as
// is under the max, squeezed to it when `floor` of the clip fits. A link: the bucket as is, else the first uploader
// as is; with neither, no link, and the way to one.
static ShareDecision share_decide_for(i64 reco, f64 max_mb, f64 floor, const ShareHosts &h)
{
    ShareDecision d = {};
    d.reco_bytes = reco;
    d.max_bytes = (i64)(max_mb * SHARE_MIB);
    d.file_squeezed = reco > d.max_bytes;
    d.file_ok = reco * floor <= d.max_bytes;
    d.file_bytes = d.file_squeezed ? (i64)(d.max_bytes * (1 - SHARE_MARGIN)) : reco;

    d.link_ok = true;
    if (h.bucket) {
        d.host = HOST_R2;
        str_set(d.host_label, "your bucket");
    } else if (h.uploaders[0]) {
        d.host = HOST_CUSTOM;
        const char *end = strchr(h.uploaders, ',');
        snprintf(d.host_label, sizeof d.host_label, "%.*s", end ? (int)(end - h.uploaders) : (int)strlen(h.uploaders),
                 h.uploaders);
    } else {
        d.link_ok = false;
        str_set(d.link_why, SHARE_NO_BUCKET);
    }
    d.link_bytes = reco;
    d.too_big = !d.file_ok && !d.link_ok;

    char r[24], m[24];
    share_size_text(reco, r, sizeof r);
    share_size_text(d.max_bytes, m, sizeof m);
    if (!d.file_squeezed) {
        d.kind = SHARE_AS_IS;
        snprintf(d.why, sizeof d.why, "%s, as is", r);
    } else if (d.file_ok) {
        d.kind = SHARE_SQUEEZED;
        snprintf(d.why, sizeof d.why, "%s squeezed to %s", r, m);
    } else {
        d.kind = SHARE_LINK;
        if (d.link_ok) snprintf(d.why, sizeof d.why, "%s, too far over %s: a link, %s", r, m, d.host_label);
        else snprintf(d.why, sizeof d.why, "%s, too far over %s", r, m);
    }
    return d;
}

// The hosts on in `h` and whether a clip of `reco` fits each (share_host_choices): the bucket up to its limit, an
// uploader always.
static i32 share_hosts_for(i64 reco, const ShareHosts &h, ShareHostChoice *out, i32 max)
{
    i32 n = 0;
    auto add = [&](const char *name, const char *label, LinkHost host, i64 most) {
        if (n >= max) return;
        ShareHostChoice &c = out[n++];
        c = {};
        str_set(c.name, name);
        str_set(c.label, label);
        c.host = host;
        c.fits = most <= 0 || reco <= most;
        c.bytes = c.fits ? reco : 0;
        if (c.fits) return;
        char m[24];
        share_size_text(most, m, sizeof m);
        snprintf(c.why, sizeof c.why, "Bigger than your bucket's %s: raise it in Options", m);
    };
    if (h.bucket) add("bucket", "your bucket", HOST_R2, h.bucket_limit);
    for (const char *p = h.uploaders; *p;) {
        const char *end = strchr(p, ',');
        char name[64];
        snprintf(name, sizeof name, "%.*s", end ? (int)(end - p) : (int)strlen(p), p);
        if (name[0]) add(name, name, HOST_CUSTOM, 0);
        if (!end) break;
        p = end + 1;
    }
    return n;
}

// The decision when the player picks the link's host (a ShareHostChoice's name; "r2" is the bucket too): a link
// there as share_hosts_for says, or no link with why.
static ShareDecision share_decide_on(i64 reco, f64 max_mb, f64 floor, const ShareHosts &h, const char *host)
{
    ShareDecision d = share_decide_for(reco, max_mb, floor, h);
    d.kind = SHARE_LINK;
    d.link_ok = false;
    d.host = HOST_R2;
    d.link_bytes = 0;
    d.host_label[0] = d.link_why[0] = 0;
    static ShareHostChoice list[24];
    i32 n = share_hosts_for(reco, h, list, COUNT(list));
    const char *want = !_stricmp(host, "r2") ? "bucket" : host;
    const ShareHostChoice *c = 0;
    for (i32 i = 0; i < n && !c; i++)
        if (!_stricmp(list[i].name, want)) c = &list[i];
    char r[24];
    share_size_text(reco, r, sizeof r);
    if (!c) {
        if (!strcmp(want, "bucket")) str_set(d.link_why, SHARE_NO_BUCKET);
        else snprintf(d.link_why, sizeof d.link_why, "%s isn't switched on in Options", want);
    } else if (!c->fits) str_set(d.link_why, c->why);
    else {
        d.link_ok = true;
        d.host = c->host;
        d.link_bytes = c->bytes;
        str_set(d.host_label, c->label);
    }
    if (d.link_ok) snprintf(d.why, sizeof d.why, "%s: a link, %s", r, d.host_label);
    else snprintf(d.why, sizeof d.why, "%s: %s", r, d.link_why);
    return d;
}

// The hosts as the settings are now.
static ShareHosts share_hosts()
{
    const Config &c = g_app.config;
    ShareHosts h = {};
    h.bucket = r2_set_up();
    str_set(h.uploaders, c.link_uploaders);
    h.bucket_limit = h.bucket ? r2_cap_now() : 0;
    return h;
}

// Whether a link host that's on takes a file of `bytes` as it is: the bucket under its limit, a custom uploader (its
// limit isn't known) always.
static bool share_host_fits(i64 bytes)
{
    ShareHosts h = share_hosts();
    if (h.bucket && (!h.bucket_limit || bytes <= h.bucket_limit)) return true;
    for (const char *p = h.uploaders; *p; p++)
        if (*p != ',' && *p != ' ') return true;
    return false;
}

// How long a clip plays as `edit` (0: the whole file).
static f64 share_seconds(const MediaInfo &m, const EditRecord *edit)
{
    if (!edit) return m.duration;
    return edit->mode == EDIT_ADVANCED ? adv_len(*edit) : pieces_len(*edit, m.duration);
}

// The picture size of `m` made `edit`'s height when it's lower than the clip's
static void share_size_of(const MediaInfo &m, const EditRecord *edit, i32 *w, i32 *h)
{
    *w = m.width, *h = m.height;
    if (edit && edit->height > 0 && edit->height < m.height) {
        *w = (i32)((i64)m.width * edit->height / m.height) & ~1;
        *h = edit->height;
    }
}

// The recommended size of `m` played as `edit`, at the edit's height when it's lower than the clip's
static i64 share_reco(const MediaInfo &m, const EditRecord *edit)
{
    i32 w, h;
    share_size_of(m, edit, &w, &h);
    return share_reco_bytes(share_seconds(m, edit), w, h, m.fps, m.track_count > 0);
}

// share_too_big's numbers for a clip `seconds` long, w x h at the Share size, with sound or not. A file fits when
// `floor` of it is under the max (share_decide_for), and its size grows with its length, so the longest that fits
// is the length scaled by max / (size * floor).
static ShareTooBig share_too_big_for(f64 seconds, i32 w, i32 h, f64 fps, bool audio, f64 max_mb, f64 floor)
{
    ShareTooBig t = {};
    t.bytes = share_reco_bytes(seconds, w, h, fps, audio);
    t.max_bytes = (i64)(max_mb * SHARE_MIB);
    if (t.bytes > 0 && seconds > 0) {
        f64 fit = seconds * (f64)t.max_bytes / ((f64)t.bytes * floor);
        t.trim_s = (i32)(fit < seconds ? fit : seconds);
    }
    for (i32 sh : SAVE_HEIGHTS) {
        if (sh >= h) continue;
        i64 b = share_reco_bytes(seconds, (i32)((i64)w * sh / h) & ~1, sh, fps, audio);
        if (b * floor > t.max_bytes) continue;
        t.lower_h = sh;
        t.lower_bytes = b > t.max_bytes ? (i64)(t.max_bytes * (1 - SHARE_MARGIN)) : b;
        break;
    }
    return t;
}

static ShareTooBig share_too_big(const MediaInfo &m, const EditRecord *edit)
{
    const Config &c = g_app.config;
    i32 w, h;
    share_size_of(m, edit, &w, &h);
    f64 max_mb = c.share_max_mb > 0 ? c.share_max_mb : 20;
    ShareTooBig t = share_too_big_for(share_seconds(m, edit), w, h, m.fps, m.track_count > 0, max_mb,
                                      share_floor(c.share_min_quality));
    t.height = h < m.height ? h : 0;
    return t;
}

static ShareDecision share_decide(const MediaInfo &m, const EditRecord *edit)
{
    const Config &c = g_app.config;
    i64 reco = share_reco(m, edit);
    f64 max_mb = c.share_max_mb > 0 ? c.share_max_mb : 20;
    return share_decide_for(reco, max_mb, share_floor(c.share_min_quality), share_hosts());
}

// Share's decision with the link's host picked (share_decide_on).
static ShareDecision share_decide_host(const MediaInfo &m, const EditRecord *edit, const char *host)
{
    const Config &c = g_app.config;
    i64 reco = share_reco(m, edit);
    f64 max_mb = c.share_max_mb > 0 ? c.share_max_mb : 20;
    return share_decide_on(reco, max_mb, share_floor(c.share_min_quality), share_hosts(), host);
}

static i32 share_host_choices(const MediaInfo &m, const EditRecord *edit, ShareHostChoice *out, i32 max)
{
    i64 reco = share_reco(m, edit);
    return share_hosts_for(reco, share_hosts(), out, max);
}

// ---------------------------------------------------------------------------------------------------------------
// Made files and links, for giving the same one again and for deleting with their clip:
// <local_dir>\made-shares.tsv, a line per Share, "<hash>\t<library key>\t<made, us>\t<source>\t<file path or link>",
// where source is share_source_hash. Files older than share_keep_days are dropped, and links once r2_url_state
// says they're gone. A file whose clip was deleted but that couldn't be deleted yet (in use) stays listed under
// SHARE_MADE_GONE, its time the delete's, and share_made_load tries again. Kept in memory once read.

struct ShareMade {
    u64  hash;
    u64  lib_key;
    i64  made_us;
    u64  source; // share_source_hash: the clip and edit it was made from, whatever the size or host
    char what[MAX_PATH * 3];
};
static struct {
    ShareMade items[256]; // least lately made or given out first
    i32       count;
    bool      loaded;
    u32       gen;        // changes with the list
    i64       tried_us;   // when share_made_load last tried the SHARE_MADE_GONE files
} g_made;

static const u64 SHARE_MADE_GONE = ~0ull; // the library key of a file whose clip was deleted
static const i64 SHARE_MADE_AGAIN_US = 60ll * 1000000;

static Path share_made_path() { return path_join(g_app.paths.local_dir, L"made-shares.tsv"); }

static bool share_is_link(const char *what) { return starts_with(what, "http"); }

// The clip as it is now: the file (its path, size and time) and the edit.
static u64 share_source_hash(const wchar_t *path, const EditRecord *edit)
{
    u64 h = fnv64(path, wcslen(path) * sizeof(wchar_t));
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    if (GetFileAttributesExW(path, GetFileExInfoStandard, &fa)) {
        h = fnv64(&fa.nFileSizeLow, sizeof fa.nFileSizeLow, h);
        h = fnv64(&fa.nFileSizeHigh, sizeof fa.nFileSizeHigh, h);
        h = fnv64(&fa.ftLastWriteTime, sizeof fa.ftLastWriteTime, h);
    }
    static const EditRecord none = {};
    return fnv64(edit ? edit : &none, sizeof(EditRecord), h);
}

// What a Share makes depends on: the clip as it is (share_source_hash), file or link, and the size or host.
static u64 share_hash(const wchar_t *path, const EditRecord *edit, bool link, i64 aim, i64 limit, LinkHost host,
                      const char *uploader)
{
    u64 h = share_source_hash(path, edit);
    i64 v[] = {link, aim, limit, link ? host : 0};
    h = fnv64(v, sizeof v, h);
    if (link && host == HOST_CUSTOM) h = fnv64(uploader, strlen(uploader), h);
    return h;
}

static void share_made_save()
{
    Path p = share_made_path();
    FILE *f = file_new(p);
    if (!f) return;
    for (i32 i = 0; i < g_made.count; i++) {
        const ShareMade &m = g_made.items[i];
        fprintf(f, "%016llx\t%016llx\t%lld\t%016llx\t%s\n", m.hash, m.lib_key, m.made_us, m.source, m.what);
    }
    file_new_done(f, p);
}

static void share_made_drop(i32 i)
{
    memmove(&g_made.items[i], &g_made.items[i + 1], (g_made.count - i - 1) * sizeof g_made.items[0]);
    g_made.count--;
    g_made.gen++;
}

// Deletes the made file `what`. True when it's gone, also when it was gone already.
static bool share_made_delete_file(const char *what)
{
    wchar_t p[MAX_PATH];
    utf8_to_wide(what, p, MAX_PATH);
    if (DeleteFileW(p)) return true;
    DWORD e = GetLastError();
    return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
}

// Whether an entry other than `i` gives the same file or link.
static bool share_made_shared(i32 i)
{
    for (i32 k = 0; k < g_made.count; k++)
        if (k != i && !strcmp(g_made.items[k].what, g_made.items[i].what)) return true;
    return false;
}

// Tries again to delete the file of a deleted clip's entry `i` (SHARE_MADE_GONE). True when the entry can go: the
// file went or was gone, or the path is another copy's now: another entry gives it, or it was written after the
// delete (a new copy made under that name, its entry maybe not listed yet).
static bool share_made_gone_try(i32 i)
{
    const ShareMade &m = g_made.items[i];
    if (share_made_shared(i)) return true;
    wchar_t p[MAX_PATH];
    utf8_to_wide(m.what, p, MAX_PATH);
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    if (!GetFileAttributesExW(p, GetFileExInfoStandard, &fa)) return true;
    if (filetime_to_us(fa.ftLastWriteTime) > m.made_us) return true;
    return share_made_delete_file(m.what);
}

// Makes room for one more at the 256 cap: the one least lately made or given out goes, and its file with it when no
// other entry gives it.
static void share_made_room()
{
    if (g_made.count < COUNT(g_made.items)) return;
    const char *what = g_made.items[0].what;
    if (!share_is_link(what) && !share_made_shared(0) && !share_made_delete_file(what))
        log_line("share: couldn't delete a share copy (%d)", (int)GetLastError());
    share_made_drop(0);
}

// Reads the list once.
static void share_made_read()
{
    if (!g_made.loaded) {
        g_made.loaded = true;
        FILE *f = _wfopen(share_made_path().s, L"rb");
        static char line[MAX_PATH * 3 + 80];
        while (f && fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            char *a = strchr(line, '\t'), *b = a ? strchr(a + 1, '\t') : 0, *c = b ? strchr(b + 1, '\t') : 0;
            char *e = c ? strchr(c + 1, '\t') : 0;
            if (!e || !e[1]) continue;
            if (g_made.count == COUNT(g_made.items)) share_made_drop(0);
            ShareMade &m = g_made.items[g_made.count++];
            m.hash = _strtoui64(line, 0, 16);
            m.lib_key = _strtoui64(a + 1, 0, 16);
            m.made_us = _atoi64(b + 1);
            m.source = _strtoui64(c + 1, 0, 16);
            str_set(m.what, e + 1);
        }
        if (f) fclose(f);
        g_made.gen++;
    }
}

// Reads the list once, and drops files past share_keep_days and links that are gone. Files of deleted clips
// (SHARE_MADE_GONE) are deleted again, at most every SHARE_MADE_AGAIN_US, and dropped once they go.
static void share_made_load()
{
    share_made_read();
    i64 now = now_us(), oldest = now - (i64)(g_app.config.share_keep_days * 86400.0 * 1e6);
    bool again = !g_made.tried_us || now - g_made.tried_us >= SHARE_MADE_AGAIN_US, dropped = false;
    for (i32 i = g_made.count - 1; i >= 0; i--) {
        const ShareMade &m = g_made.items[i];
        if (m.lib_key == SHARE_MADE_GONE) {
            if (again && share_made_gone_try(i)) share_made_drop(i), dropped = true;
        } else if (share_is_link(m.what) ? r2_url_state(m.what) == R2_URL_GONE : m.made_us < oldest) {
            share_made_drop(i), dropped = true;
        }
    }
    if (again) g_made.tried_us = now;
    if (dropped) share_made_save();
}

// Moves the made links onto the links' address `base` (r2_url_rebase), before any is looked up: one left on the old
// name would read as gone. Returns how many moved.
static i32 share_made_rebase(const char *base)
{
    share_made_read();
    i32 n = 0;
    for (i32 i = 0; i < g_made.count; i++) {
        ShareMade &m = g_made.items[i];
        if (share_is_link(m.what) && r2_url_rebase(m.what, sizeof m.what, base)) n++;
    }
    if (n) {
        g_made.gen++;
        share_made_save();
    }
    return n;
}

// Whether what was made is still there: the file kept, the link still playing.
static bool share_made_there(const char *what)
{
    if (share_is_link(what)) return r2_url_state(what) == R2_URL_LIVE;
    wchar_t p[MAX_PATH];
    utf8_to_wide(what, p, MAX_PATH);
    return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

// The file or link made before for `hash`, still there. Its time moves up to now, so it's kept share_keep_days from
// today, and it moves to the list's end, last for share_made_room.
static bool share_made_find(u64 hash, char *out, i32 cap)
{
    share_made_load();
    for (i32 i = g_made.count - 1; i >= 0; i--) {
        ShareMade &m = g_made.items[i];
        if (m.hash != hash || !share_made_there(m.what)) continue;
        snprintf(out, cap, "%s", m.what);
        m.made_us = now_us();
        if (!share_is_link(m.what)) { // the share folder's cleanup goes by the file's time
            wchar_t p[MAX_PATH];
            utf8_to_wide(m.what, p, MAX_PATH);
            HANDLE fh = CreateFileW(p, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING,
                                    0, 0);
            if (fh != INVALID_HANDLE_VALUE) {
                FILETIME ft;
                GetSystemTimeAsFileTime(&ft);
                SetFileTime(fh, 0, 0, &ft);
                CloseHandle(fh);
            }
        }
        ShareMade used = m;
        share_made_drop(i);
        g_made.items[g_made.count++] = used;
        share_made_save();
        return true;
    }
    return false;
}

static void share_made_add(u64 hash, u64 lib_key, u64 source, const char *what)
{
    share_made_load();
    share_made_room();
    ShareMade &m = g_made.items[g_made.count++];
    m = {};
    m.hash = hash;
    m.lib_key = lib_key;
    m.made_us = now_us();
    m.source = source;
    str_set(m.what, what);
    g_made.gen++;
    share_made_save();
}

// What a Share of a link or a file makes for this clip now: the decision, the copy's aim and most (save_link's),
// the hosts for r2_share_file, and the hash it's kept under.
struct ShareAims {
    ShareDecision d;
    i64  aim, limit;
    bool squeezed;
    char hosts[64];
    u64  hash;
};
// A file `as_is` (SHARE_FILE) is made at the recommended size, whatever the max.
static ShareAims share_aims(bool link, const wchar_t *path, const MediaInfo &m, const EditRecord *edit,
                            const char *host = 0, bool as_is = false)
{
    ShareAims a = {};
    a.d = link && host ? share_decide_host(m, edit, host) : share_decide(m, edit);
    const ShareDecision &d = a.d;
    if (link) {
        a.aim = d.link_bytes;
        str_set(a.hosts, d.host == HOST_R2 ? "r2" : d.host_label);
    } else if (as_is) {
        a.aim = d.reco_bytes;
    } else {
        a.aim = d.file_squeezed ? d.max_bytes : d.reco_bytes;
        a.limit = d.max_bytes;
        a.squeezed = d.file_squeezed;
    }
    a.hash = share_hash(path, edit, link, a.aim, a.limit, d.host, d.host_label);
    return a;
}

// For r2.cpp, a link started before the clip was probed (the pipe's "link", sharing a link again): where it goes,
// on `host` when one is picked (0: Share's rule).
static bool share_link_plan(const wchar_t *path, const MediaInfo &m, const EditRecord *edit, const char *host,
                            char *hosts, i32 cap, i64 *aim, i64 *limit, char *why, i32 why_cap)
{
    ShareAims a = share_aims(true, path, m, edit, host);
    if (!a.d.link_ok) {
        snprintf(why, why_cap, "%s", a.d.link_why);
        return false;
    }
    snprintf(hosts, cap, "%s", a.hosts);
    *aim = a.aim;
    *limit = a.limit;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Jobs (main thread)

struct ShareJob {
    ShareJobView v;
    u32  save;      // the save making a file
    u32  r2;        // the r2 job making a link
    u64  hash, lib_key;
    u64  source;    // share_source_hash
    bool squeezed;  // the file or link copy is squeezed
    bool cancelled; // share_cancel ended it; `save` is followed until it stops, and its file deleted
    bool handed;    // the link went out before its upload ended (R2Job.early): on the clipboard, with its sound
    bool update;    // puts the clip as it is now into its playing bucket link (r2_share_file's `update`)
    bool quiet;     // started by an edit, not a Share: nothing on the clipboard, no sound, not on the toast
    bool picked;    // a link length was picked for a link that may not be new (share_lasts): it lasts `hours` once
    i32  hours;     // it's out
    char name[200];
    // A Share of the buffer (share_start_range): the copy's save, and what the clip saved after it is shared with
    u32  copy;
    i32  height;
    bool as_is; // a file picked as File (SHARE_FILE)
    char host[64];
    // For the log (share_log_end) and share_press
    u64  press;      // what was pressed: the clip or range, the kind and the host
    u64  started_ms; // GetTickCount64 at the press
    u64  out_ms;     // when it went on the clipboard (a link early, before its upload ended), 0 = not yet
    u32  saves_from; // the saves queued after it started are its copies (g_app.saving.next_id at the press)
};
static struct {
    ShareJob jobs[16];
    u32      next_id;
    u32      presses; // Shares pressed so far (share_press)
} g_share;

static bool share_holds_save(u32 id)
{
    for (const ShareJob &j : g_share.jobs)
        if (id && j.save == id && (j.v.state < SHARE_DONE || j.cancelled)) return true;
    return false;
}

// A slot for a new job: a free one, else the oldest finished.
static ShareJob *share_new_job()
{
    ShareJob *pick = 0;
    for (ShareJob &j : g_share.jobs) {
        if (!j.v.id) return &j;
        if (j.v.state >= SHARE_DONE && (!pick || j.v.id < pick->v.id)) pick = &j;
    }
    return pick;
}

static void share_log_end(const ShareJob &j);

// The length picked for the link of `j` (`hours`, below 0: none, so a link made before keeps its end) counts from now:
// at once when the link is out, else as it's given out. Kept while the job runs: a link out early has its end set again
// as its clip's upload ends, and share_end puts the picked one back.
static void share_lasts(ShareJob &j, i32 hours)
{
    if (hours < 0 || j.v.kind != SHARE_LINK) return;
    j.picked = true;
    j.hours = hours;
    if (j.v.url[0]) r2_link_lasts(j.v.url, hours);
}

// The link of `j` is `url`, with the length picked for it, if any
static void share_url(ShareJob &j, const char *url)
{
    str_set(j.v.url, url);
    if (j.picked) share_lasts(j, j.hours);
}

// Ends a job: the result goes on the clipboard, with the done sound, and is kept for next time.
static void share_end(ShareJob &j, bool ok, const char *what, const char *error)
{
    if (!j.quiet) perf_share_ended(j.v.id, j.v.kind, ok, j.cancelled);
    j.v.state = ok ? SHARE_DONE : SHARE_FAILED;
    j.v.verb[0] = 0;
    j.v.progress = ok ? 1.0f : 0;
    if (!ok) {
        str_set(j.v.error, error);
        share_log_end(j);
        if (!j.cancelled && !j.quiet) sound_event(SOUND_FAILED);
        return;
    }
    if (!j.out_ms) j.out_ms = GetTickCount64();
    if (j.v.kind == SHARE_LINK) {
        share_url(j, what);
        if (j.handed || j.quiet) { // on the clipboard already, or not for it
            if (!j.v.reused && j.hash) share_made_add(j.hash, j.lib_key, j.source, what);
            log_line("share %u: made %s (it went out early)", j.v.id, what);
            return;
        }
        ImGui::SetClipboardText(what);
    } else {
        str_set(j.v.path, what);
        wchar_t w[MAX_PATH];
        utf8_to_wide(what, w, MAX_PATH);
        if (!clipboard_copy_file(w)) str_set(j.v.error, "The clipboard was busy: copy it again");
    }
    sound_event(j.v.error[0] ? SOUND_FAILED : SOUND_SHARE_READY);
    if (!j.v.reused && j.hash) share_made_add(j.hash, j.lib_key, j.source, what); // a buffer's: once its clip is saved
    else if (j.v.kind != SHARE_LINK) telemetry_shared(); // a made file is counted as its save ends
    log_line("share %u: %s %s", j.v.id, j.v.reused ? "gave again" : "made",
             j.v.kind == SHARE_LINK ? what : log_tag(what).s);
    share_log_end(j);
}

// A test copy only (show share-demo): a made-up link Share, for screenshots of a running Share. share_poll steps
// it on a timer: compressing for 4 s, uploading for 8 s, then done with a made-up link. It saves nothing, uploads
// nothing and puts nothing on the clipboard; Cancel ends it as any Share's.
static struct {
    u32 id;
    u64 start_ms;
} g_share_demo;

static void share_demo_step(ShareJob &j)
{
    f32 s = (f32)(GetTickCount64() - g_share_demo.start_ms) / 1000;
    if (s < 4) {
        j.v.state = SHARE_MAKING;
        str_set(j.v.verb, "Compressing for upload");
        j.v.progress = s / 4;
    } else if (s < 12) {
        j.v.state = SHARE_UPLOADING;
        str_set(j.v.verb, "Uploading");
        j.v.progress = (s - 4) / 8;
    } else {
        j.v.state = SHARE_DONE;
        j.v.verb[0] = 0;
        j.v.progress = 1;
        str_set(j.v.url, "https://rekodr.demo.workers.dev/Demo0000Demo0000");
        j.out_ms = GetTickCount64();
    }
}

static u32 share_demo_start(const char *name, u64 lib_key)
{
    if (!is_test_copy()) return 0;
    ShareJob *jp = share_new_job();
    if (!jp) return 0;
    ShareJob &j = *jp;
    j = {};
    j.v.id = ++g_share.next_id;
    j.v.kind = SHARE_LINK;
    j.v.state = SHARE_MAKING;
    str_set(j.v.verb, "Compressing for upload");
    str_set(j.name, name && name[0] ? name : "clip");
    j.lib_key = lib_key;
    j.started_ms = GetTickCount64();
    g_share_demo.id = j.v.id;
    g_share_demo.start_ms = j.started_ms;
    log_line("share %u: share-demo started", j.v.id);
    return j.v.id;
}

// Follows the saves and links under way. On EV_SAVE and EV_R2, and whenever a job is looked at.
static void share_poll()
{
    for (ShareJob &j : g_share.jobs) {
        if (j.cancelled && j.save) { // a cancelled copy that finished anyway goes
            const SaveJobView *s = save_view(j.save);
            if (s && s->state == SAVE_DONE) {
                wchar_t w[MAX_PATH];
                utf8_to_wide(s->path, w, MAX_PATH);
                DeleteFileW(w);
                log_line("share %u: the copy finished as it was cancelled: deleted", j.v.id);
            }
            if (!s || s->state >= SAVE_DONE) j.save = 0;
        }
        if (!j.v.id || j.v.state >= SHARE_DONE) continue;
        if (j.save) {
            const SaveJobView *s = save_view(j.save);
            if (!s) share_end(j, false, "", "The copy was lost");
            else if (s->state == SAVE_DONE) share_end(j, true, s->path, "");
            else if (s->state == SAVE_FAILED) share_end(j, false, "", s->error);
            else if (s->state == SAVE_CANCELLED) share_end(j, false, "", "Cancelled");
            else j.v.progress = s->progress;
        } else if (j.v.id == g_share_demo.id) share_demo_step(j);
        else if (j.r2) {
            R2Job r = r2_job(j.r2);
            if (!r.id) share_end(j, false, "", "The link was lost");
            else if (r.state == R2_DONE) share_end(j, true, r.url, "");
            else if (r.state == R2_FAILED) share_end(j, false, "", r.error);
            else {
                if (r.early && !j.handed && !j.quiet) { // ready to paste: the card is up, the clip still to come
                    j.handed = j.v.early = true;
                    j.out_ms = GetTickCount64();
                    share_url(j, r.url); // the view shows the link as given
                    ImGui::SetClipboardText(r.url);
                    sound_event(SOUND_SHARE_READY);
                    log_line("share %u: the link went out early: %s", j.v.id, r.url);
                }
                bool up = r.state == R2_UPLOADING;
                j.v.state = up ? SHARE_UPLOADING : SHARE_MAKING;
                str_set(j.v.verb, up ? "Uploading" : "Compressing for upload");
                j.v.progress = r.progress;
            }
        }
    }
}

// The newest Share still under way (not cancelled), 0 for none: for the share toast (toast_share_watch)
static u32 share_running()
{
    u32 id = 0;
    for (const ShareJob &j : g_share.jobs)
        if (j.v.id > id && j.v.state < SHARE_DONE && !j.cancelled && !j.quiet) id = j.v.id;
    return id;
}

// The clip's newest link that plays and was made from the clip as it is now, at any size or host.
static bool share_ready_link(u64 lib_key, u64 source, char *url, i32 cap)
{
    if (!lib_key) return false;
    share_made_load();
    for (i32 i = g_made.count - 1; i >= 0; i--) {
        const ShareMade &m = g_made.items[i];
        if (m.lib_key != lib_key || m.source != source || !share_is_link(m.what) || !share_made_there(m.what))
            continue;
        snprintf(url, cap, "%s", m.what);
        return true;
    }
    return false;
}

// How long the next bucket link lasts, as the Share menu picked it (share_link_hours' values), -1 = not picked: the
// next share_start takes it and sets it back. A link given again with a length picked lasts that long from now.
static i32 g_share_link_hours = -1;

// The hours each unit letter of a typed link length stands for: h hours, d days, w weeks, m months (30 days), y years
// (365 days)
static i32 link_unit_hours(char u)
{
    switch (u | 0x20) {
    case 'h': return 1;
    case 'd': return 24;
    case 'w': return 168;
    case 'm': return 720;
    case 'y': return 8760;
    }
    return 0;
}

// A link length as typed in the Share menu: a whole number and a unit letter (link_unit_hours), any case, with spaces
// around or between them allowed: "2h", "3 D", "1y". Returns its hours, or 0 when it can't be read, is under an hour
// or over LINK_HOURS_MAX.
static i32 link_length_parse(const char *s)
{
    while (*s == ' ') s++;
    i64 n = 0;
    i32 digits = 0;
    for (; *s >= '0' && *s <= '9' && digits < 9; s++, digits++) n = n * 10 + (*s - '0');
    if (!digits) return 0;
    while (*s == ' ') s++;
    i32 unit = *s ? link_unit_hours(*s++) : 0;
    while (*s == ' ') s++;
    if (!unit || *s) return 0;
    i64 h = n * unit;
    return h >= 1 && h <= LINK_HOURS_MAX ? (i32)h : 0;
}

// A link length in its largest whole unit, short ("2h", "3d", "1w", "6m", "1y") or long ("2 hours", "1 week");
// "Forever" for 0
static void link_hours_text(i32 hours, char *s, i32 cap, bool short_form = false)
{
    static const char units[] = "ymwdh";
    static const char *const names[] = {"year", "month", "week", "day", "hour"};
    if (!hours) {
        snprintf(s, cap, "Forever");
        return;
    }
    i32 k = 0;
    while (hours % link_unit_hours(units[k])) k++;
    i32 n = hours / link_unit_hours(units[k]);
    if (short_form) snprintf(s, cap, "%d%c", n, units[k]);
    else snprintf(s, cap, "%d %s%s", n, names[k], n == 1 ? "" : "s");
}

// When a link made at `from_us` that lasts `hours` ends, for the Share menu: "Expires 18 Dec, 2:14 pm" (the year too
// when it isn't this one), or "Never expires"
static void link_expiry_text(i64 from_us, i32 hours, char *s, i32 cap)
{
    static const char *const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    if (!hours) {
        snprintf(s, cap, "Never expires");
        return;
    }
    SYSTEMTIME t = local_time(r2_expiry(from_us, hours)), now = local_time(from_us);
    char hm[24], year[8] = "";
    fmt_hm(t, hm, sizeof hm);
    if (t.wYear != now.wYear) snprintf(year, sizeof year, " %d", t.wYear);
    snprintf(s, cap, "Expires %d %s%s, %s", t.wDay, months[(t.wMonth + 11) % 12], year, hm);
}

// The Share menu picked how long a link lasts: for the next share, and kept as the default (share_link_hours).
static void share_pick_link_hours(i32 hours)
{
    g_share_link_hours = hours;
    if (g_app.config.share_link_hours == hours) return;
    g_app.config.share_link_hours = hours;
    char s[24];
    link_hours_text(hours, s, sizeof s);
    log_line("share: bucket links last %s", s);
    config_save(g_app.config, g_app.paths);
}

// Ends `j` when the decision has no way to share it, as a link or as a file: true when it ended.
static bool share_refused(ShareJob &j, const ShareDecision &d, bool link, bool as_is = false)
{
    if (link && !d.link_ok) {
        share_end(j, false, "", d.link_why);
        return true;
    }
    if (!link && !as_is && !d.file_ok) {
        char mb[24];
        share_size_text(d.max_bytes, mb, sizeof mb);
        char why[160];
        snprintf(why, sizeof why, "Too big for %s even squeezed: share a link", mb);
        share_end(j, false, "", why);
        return true;
    }
    return false;
}

// Whether `j` gave its link out, which still plays, and its clip is still uploading
static bool share_out(const ShareJob &j)
{
    return j.v.id && j.handed && j.v.state < SHARE_DONE && !j.cancelled && share_made_there(j.v.url);
}

// The length picked for the press being handled, -1 for none: it goes with this press.
static i32 share_take_hours()
{
    i32 hours = g_share_link_hours;
    g_share_link_hours = -1;
    return hours;
}

// The link of `j` (share_out) on the clipboard again, lasting `hours` from now when a length was picked. Its id.
static u32 share_give_again(ShareJob &j, i32 hours)
{
    share_lasts(j, hours);
    ImGui::SetClipboardText(j.v.url);
    sound_event(SOUND_SHARE_READY);
    log_line("share %u: gave its link again, the clip still uploading", j.v.id);
    return j.v.id;
}

// Share `id` pressed again while it runs: its link on the clipboard again when it's out, and a length picked counts
static void share_again(u32 id)
{
    i32 hours = share_take_hours();
    for (ShareJob &j : g_share.jobs) {
        if (!id || j.v.id != id) continue;
        if (share_out(j)) share_give_again(j, hours);
        else if (j.v.state < SHARE_DONE) share_lasts(j, hours);
    }
}

// A Share pressed, `press` saying what (the clip or range, the kind, the host): the newest press wins. A Share still
// running for the same press is that Share: its id, its link given again when it's out. Any other Share running (not
// an edit's quiet update) is cancelled at once, its copy and upload stopped and its files deleted, with nothing on
// the clipboard (ShareJobView.replaced); one whose link is out (`handed`) runs on, as the link may be posted. 0 when
// this press starts a new one. `hours` is the link length picked for it (share_lasts).
static u32 share_press(u64 press, i32 hours = -1)
{
    for (ShareJob &j : g_share.jobs) {
        if (!j.v.id || j.v.state >= SHARE_DONE || j.quiet || j.cancelled || j.press != press) continue;
        if (!j.handed) {
            share_lasts(j, hours);
            return j.v.id;
        }
        if (share_out(j)) return share_give_again(j, hours);
    }
    for (ShareJob &j : g_share.jobs) {
        if (!j.v.id || j.v.state >= SHARE_DONE || j.quiet || j.cancelled || j.handed) continue;
        log_line("share %u: replaced by a newer Share", j.v.id);
        j.v.replaced = true;
        share_cancel(j.v.id);
    }
    g_share.presses++;
    return 0;
}

// Shares pressed so far: a caller that waits before it starts its Share (the Timeline's, for a clip still saving)
// keeps it, and drops its Share if a newer one was pressed meanwhile.
static u32 share_presses() { return g_share.presses; }

// Share's first log line for a press: where, what, the settings in force and what it decided, and why.
static void share_log_press(const ShareJob &j, const char *from, const char *what, const MediaInfo &m, i64 bytes,
                            const EditRecord *edit, const ShareDecision &d, bool link, bool as_is, const char *host,
                            i32 hours)
{
    const Config &c = g_app.config;
    f64 secs = share_seconds(m, edit);
    i32 w, h;
    share_size_of(m, edit, &w, &h);
    char size[24] = "?", max[24], reco[24];
    if (bytes > 0) share_size_text(bytes, size, sizeof size);
    share_size_text(d.max_bytes, max, sizeof max);
    share_size_text(d.reco_bytes, reco, sizeof reco);
    i32 floor_pc = (i32)(share_floor(c.share_min_quality) * 100 + 0.5);
    char decided[160];
    if (host) snprintf(decided, sizeof decided, "a link to %s, as picked", d.host_label);
    else if (link && d.kind != SHARE_LINK) snprintf(decided, sizeof decided, "a link, as picked, %s", d.host_label);
    else if (as_is) snprintf(decided, sizeof decided, "a file at its recommended size, as picked");
    else if (d.kind == SHARE_AS_IS) snprintf(decided, sizeof decided, "under %s -> a file as is", max);
    else if (d.kind == SHARE_SQUEEZED)
        snprintf(decided, sizeof decided, "over %s, fits at the floor %d%% -> squeezed to %s", max, floor_pc, max);
    else if (d.link_ok) snprintf(decided, sizeof decided, "over %s even at the floor %d%% -> a link, %s", max, floor_pc,
                                 d.host_label);
    else snprintf(decided, sizeof decided, "over %s even at the floor %d%%, and no host for a link", max, floor_pc);
    char link_len[24];
    link_hours_text(hours >= 0 ? hours : c.share_link_hours, link_len, sizeof link_len);
    log_line("share %u: pressed in %s: %s, %.1f s, %dx%d %.0f fps, %.0f kbps, %s | max %.0f MB, floor %d%%, Share size "
             "%d, bucket %s, uploaders [%s], social copy %.0f MB, links last %s, %.0f kbps recommended | %s, "
             "recommended %s: %s",
             j.v.id, from && from[0] ? from : "?", what, secs, w, h, m.fps,
             bytes > 0 && secs > 0 ? bytes / 125.0 / secs : 0,
             size, c.share_max_mb, floor_pc, c.share_height, share_hosts().bucket ? "on" : "off", c.link_uploaders,
             c.social_copy_mb, link_len, share_reco_kbps(w, h, m.fps), link ? "link" : "file", reco, decided);
}

// Share's last log line for a job: how it ended, what it gave and its size, how long to the clipboard and to done,
// and what its copies did to the video (SaveJobView.method).
static void share_log_end(const ShareJob &j)
{
    u64 now = GetTickCount64();
    f64 took = j.started_ms ? (now - j.started_ms) / 1000.0 : 0;
    if (j.v.state == SHARE_FAILED) {
        const char *how = j.v.replaced ? "replaced" : j.cancelled ? "cancelled" : "failed";
        log_line("share %u: %s after %.1f s%s%s", j.v.id, how, took, j.cancelled ? "" : ": ",
                 j.cancelled ? "" : j.v.error);
        return;
    }
    char methods[400] = "";
    i32 n = 0;
    for (i32 i = 0; i < COUNT(g_app.saving.jobs); i++) {
        const SaveJobView &s = g_app.saving.jobs[i];
        if (!s.id || s.id <= j.saves_from || (s.kind != SAVE_SHARE && s.kind != SAVE_LINK) || !s.method[0]) continue;
        n += snprintf(methods + n, sizeof methods - n, "%ssave %u %s", n ? ", " : "", s.id, s.method);
        if (n >= (i32)sizeof methods) break;
    }
    i64 bytes = 0;
    if (j.v.kind != SHARE_LINK) {
        wchar_t w[MAX_PATH];
        utf8_to_wide(j.v.path, w, MAX_PATH);
        WIN32_FILE_ATTRIBUTE_DATA fa = {};
        if (GetFileAttributesExW(w, GetFileExInfoStandard, &fa))
            bytes = (i64)(((u64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow);
    }
    char size[24] = "";
    if (bytes) share_size_text(bytes, size, sizeof size);
    static const char *kinds[] = {"file as is", "file squeezed", "link", "file"};
    log_line("share %u: done: %s%s%s%s, on the clipboard after %.1f s, done after %.1f s; %s", j.v.id,
             j.v.reused ? "given again, " : "", j.v.kind < COUNT(kinds) ? kinds[j.v.kind] : "?", size[0] ? " " : "",
             size, j.out_ms && j.started_ms ? (j.out_ms - j.started_ms) / 1000.0 : took, took,
             methods[0] ? methods : j.v.reused ? "nothing made" : "no copy");
}

static u64 lib_card_key(const wchar_t *file); // library.cpp

// Starts a Share. A clip with a ready link (share_ready_link) gets that link on the clipboard at once, whatever the
// kind, unless a host is picked; so does one whose link is out with the clip still uploading, also with the bucket
// picked: its Share goes on and no other is started. A link Share of a clip whose bucket link plays but was made from
// it as it was before puts the clip as it is now into that link (one update at a time per clip; after the clip still
// uploading into it, as copies and uploads go in the order they were asked for) and gives that link. `quiet`
// (share_update_link) does only that update, with nothing on the clipboard; with no playing link it does nothing.
// `into` is the key of the link it updates, 0 for the clip's newest that plays.
// With no `lib_key` no link is looked up by card, but what's made still counts as its card's (lib_card_key).
static u32 share_start(ShareKind kind, const wchar_t *path, const MediaInfo &m, const EditRecord *edit,
                       const char *name, const char *game, u64 lib_key, const char *host, bool quiet, const char *from,
                       const char *into)
{
    if (host && !host[0]) host = 0;
    if (host) kind = SHARE_LINK;
    bool as_is = kind == SHARE_FILE;
    u64 source = share_source_hash(path, edit);
    u64 press = fnv64(&kind, sizeof kind, source);
    press = fnv64(host ? host : "", host ? strlen(host) : 0, press);
    i32 hours = quiet ? -1 : share_take_hours();
    if (!quiet)
        if (u32 same = share_press(press, hours)) return same;
    char playing[R2_KEY_MAX] = "";
    bool to_bucket = kind == SHARE_LINK && (!host || !_stricmp(host, "bucket") || !_stricmp(host, "r2"));
    if (!quiet && (!host || to_bucket))
        for (ShareJob &u : g_share.jobs)
            if (u.source == source && share_out(u)) return share_give_again(u, hours);
    char ready[512];
    bool is_ready = !host && share_ready_link(lib_key, source, ready, sizeof ready);
    if (quiet && is_ready) { // ready, when that's the link to update: another one doesn't help it
        static R2Share to;
        char key[R2_KEY_MAX] = "";
        if (into) str_set(key, into);
        else r2_playing_link(lib_key, key, sizeof key);
        is_ready = !key[0] || !r2_coming_state(key, &to) || !strcmp(to.url, ready);
        if (is_ready) return 0; // its link has it as it is already
    }
    if (into) str_set(playing, into);
    if (!is_ready && to_bucket && (into || r2_playing_link(lib_key, playing, sizeof playing))) {
        for (ShareJob &u : g_share.jobs) { // an update of this clip under way: this one if it's of the clip as it is
            if (!u.v.id || !u.update || u.lib_key != lib_key || u.v.state >= SHARE_DONE) continue;
            if (u.source == source || (quiet && !u.quiet)) { // a Share's own update stands
                if (!quiet) u.quiet = false; // a Share waits on it, and gets the link as it ends
                share_lasts(u, hours);
                return u.v.id;
            }
            share_cancel(u.v.id);
        }
    } else if (quiet) return 0;
    ShareJob *jp = share_new_job();
    if (!jp) return 0;
    ShareJob &j = *jp;
    j = {};
    j.v.id = ++g_share.next_id;
    perf_share_started(j.v.id);
    j.v.kind = kind == SHARE_LINK ? SHARE_LINK : SHARE_AS_IS;
    j.v.state = SHARE_MAKING;
    str_set(j.name, name && name[0] ? name : "clip");
    j.lib_key = lib_key ? lib_key : lib_card_key(path);
    j.source = source;
    j.quiet = quiet;
    j.press = press;
    j.started_ms = GetTickCount64();
    j.saves_from = g_app.saving.next_id;
    j.update = playing[0] != 0;
    if (j.update) host = "bucket";
    if (!quiet) {
        WIN32_FILE_ATTRIBUTE_DATA fa = {};
        i64 bytes = GetFileAttributesExW(path, GetFileExInfoStandard, &fa)
                        ? (i64)(((u64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow) : 0;
        char what[MAX_PATH * 3 + 32];
        snprintf(what, sizeof what, "%s%s", j.name, edit ? " (edited)" : "");
        share_log_press(j, from, what, m, bytes, edit, host ? share_decide_host(m, edit, host) : share_decide(m, edit),
                        kind == SHARE_LINK, as_is, host, hours);
    }
    if (is_ready) {
        j.v.kind = SHARE_LINK;
        j.v.reused = true;
        share_lasts(j, hours);
        share_end(j, true, ready, "");
        return j.v.id;
    }
    ShareDecision d = host ? share_decide_host(m, edit, host) : share_decide(m, edit);
    bool link = kind == SHARE_LINK;
    if (share_refused(j, d, link, as_is)) return j.v.id;
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        share_end(j, false, "", "The file isn't there any more");
        return j.v.id;
    }
    ShareAims a = share_aims(link, path, m, edit, host, as_is);
    j.squeezed = a.squeezed;
    if (!link && j.squeezed) j.v.kind = SHARE_SQUEEZED;
    j.hash = a.hash;
    char made[MAX_PATH * 3];
    if (!quiet && share_made_find(j.hash, made, sizeof made)) { // an update goes into its own link
        j.v.reused = true;
        share_lasts(j, hours);
        share_end(j, true, made, "");
        return j.v.id;
    }
    str_set(j.v.verb, link ? "Compressing for upload" : j.squeezed ? "Compressing" : "Making share copy");
    if (link) {
        j.r2 = r2_share_file(path, j.name, game, lib_key, &m, edit, a.hosts, a.aim, a.limit, hours,
                             j.update ? playing : 0);
        if (!j.r2) {
            share_end(j, false, "", "Too many links are under way: try again in a moment");
            return j.v.id;
        }
        if (!lib_key) r2_source_known(j.r2, path, j.name, j.lib_key);
    } else {
        static EditJob e;
        e = {};
        e.src.s[0] = 0;
        wcsncpy(e.src.s, path, MAX_PATH - 1);
        e.info = m;
        if (edit) e.edit = *edit;
        e.out_dir = cache_path(CACHE_SHARES);
        str_set(e.stem, j.name);
        clean_name(e.stem);
        if (!e.stem[0]) str_set(e.stem, "clip");
        e.aim_bytes = a.aim;
        e.limit_bytes = a.limit;
        e.quiet = true;
        j.save = save_edit(SAVE_SHARE, e);
        if (!j.save) {
            share_end(j, false, "", "Too many saves are waiting: try again in a moment");
            return j.v.id;
        }
    }
    log_line("share %u: %s of %s, %s (recommended %.1f MB, Max size setting %.1f MB)", j.v.id,
             j.update ? "new cut in its link" : link ? "link" : "file", log_tag(j.name).s,
             link ? d.host_label : j.squeezed ? "squeezed" : "as is", d.reco_bytes / SHARE_MIB,
             d.max_bytes / SHARE_MIB);
    share_poll();
    return j.v.id;
}

// The clip was edited or replaced: a bucket link of it that plays gets the clip as it is now, with nothing on the
// clipboard (share_start's `quiet` and `into`). The job's id, 0 when the clip has no such link or Share is busy.
static u32 share_update_link(const wchar_t *path, const MediaInfo &m, const EditRecord *edit, const char *name,
                             const char *game, u64 lib_key, const char *into = 0)
{
    return share_start(SHARE_LINK, path, m, edit, name, game, lib_key, 0, true, "", into);
}

// ---------------------------------------------------------------------------------------------------------------
// A Share of the buffer before its clip is saved (the timeline's): the file, or the link's copy, is made from the
// footage itself (save_range_copy) and goes out first; the clip is saved after it, as recorded, and once it's read
// (share_range_saved) what the Share made counts as made from it.

// The clip's `height` as an edit for Share (0, or as tall or taller than the clip: none)
static const EditRecord *share_sized(const MediaInfo &m, i32 height)
{
    static EditRecord sized;
    sized = {};
    sized.height = height > 0 && height < m.height ? height : 0;
    return sized.height ? &sized : 0;
}

// Whether a Share of a selection `m` is (to `host`, 0: Share's rule; made `height` tall at most; `kind` SHARE_LINK
// or SHARE_FILE as picked, else Share's rule) can be made from
// the buffer: anything but a link to an uploader that's given a smaller copy or a preview of the clip (r2_start_copy),
// which is made from the saved clip.
static bool share_range_takes(const MediaInfo &m, const char *host, i32 height, ShareKind kind)
{
    if (host && !host[0]) host = 0;
    if (host) kind = SHARE_LINK;
    const EditRecord *edit = share_sized(m, height);
    if (kind == SHARE_FILE) return true;
    if (kind != SHARE_LINK && share_decide(m, edit).kind != SHARE_LINK) return true;
    ShareAims a = share_aims(true, L"", m, edit, host);
    return !a.d.link_ok || !strcmp(a.hosts, "r2") || a.aim <= r2_social_bytes();
}

// Starts a Share of [from, to] of the buffer `buffer` (share_range_takes says it can be): a file or a link to `host`
// (0: Share's rule), at most `height` tall (0: as recorded); `kind` SHARE_LINK or SHARE_FILE as picked, else Share's
// rule. `m` is what the selection would be as a file (tl_share_guess). The job's id, 0 if Share is busy.
static u32 share_start_range(i64 from, i64 to, const Path &buffer, const MediaInfo &m, const char *host, i32 height,
                             ShareKind kind, const char *pressed_in = "timeline")
{
    if (host && !host[0]) host = 0;
    const EditRecord *edit = share_sized(m, height);
    bool as_is = !host && kind == SHARE_FILE;
    bool link = host || kind == SHARE_LINK || (!as_is && share_decide(m, edit).kind == SHARE_LINK);
    u64 press = fnv64(&from, sizeof from);
    press = fnv64(&to, sizeof to, press);
    press = fnv64(buffer.s, wcslen(buffer.s) * sizeof(wchar_t), press);
    press = fnv64(&height, sizeof height, press);
    press = fnv64(&kind, sizeof kind, press);
    press = fnv64(host ? host : "", host ? strlen(host) : 0, press);
    i32 hours = share_take_hours();
    if (u32 same = share_press(press, hours)) return same;
    ShareJob *jp = share_new_job();
    if (!jp) return 0;
    ShareJob &j = *jp;
    j = {};
    j.v.id = ++g_share.next_id;
    perf_share_started(j.v.id);
    j.v.kind = link ? SHARE_LINK : SHARE_AS_IS;
    j.v.state = SHARE_MAKING;
    str_set(j.name, "clip");
    j.height = height;
    j.as_is = as_is;
    str_set(j.host, host ? host : "");
    j.press = press;
    j.started_ms = GetTickCount64();
    j.saves_from = g_app.saving.next_id;
    ShareDecision d = host ? share_decide_host(m, edit, host) : share_decide(m, edit);
    share_log_press(j, pressed_in, "the footage (not saved yet)", m, 0, edit, d, link, as_is, host, hours);
    if (share_refused(j, d, link, as_is)) return j.v.id;
    ShareAims a = share_aims(link, L"", m, edit, host, as_is);
    j.squeezed = a.squeezed;
    if (!link && j.squeezed) j.v.kind = SHARE_SQUEEZED;
    static EditJob e;
    e = {};
    if (edit) e.edit = *edit;
    e.out_dir = link ? g_app.paths.link_dir : cache_path(CACHE_SHARES);
    e.aim_bytes = a.aim;
    e.limit_bytes = a.limit;
    e.quiet = true;
    // A bucket link's small copy, what cards play, is made first, so its page and the link go out before the clip
    u32 card = 0;
    i32 small_h = 0;
    f64 preview = 0;
    if (link && !strcmp(a.hosts, "r2") && g_app.config.share_link_page) {
        small_h = r2_social_height(m.duration, m.width, m.height, m.fps, m.track_count > 0, a.aim, r2_social_bytes());
        if (small_h) card = save_social_range(from, to, buffer, m, height, r2_social_bytes(), small_h, &preview);
    }
    j.copy = save_range_copy(link ? SAVE_LINK : SAVE_SHARE, from, to, e, &buffer);
    if (!j.copy) {
        if (card) save_cancel(card);
        share_end(j, false, "", "Too many saves are waiting: try again in a moment");
        return j.v.id;
    }
    if (link) {
        j.r2 = r2_share_copy(j.copy, m, a.hosts, a.aim, a.limit, hours, card, small_h, preview);
        if (!j.r2) {
            if (card) save_cancel(card);
            save_cancel(j.copy);
            share_end(j, false, "", "Too many links are under way: try again in a moment");
            return j.v.id;
        }
    } else j.save = j.copy;
    str_set(j.v.verb, link ? "Compressing for upload" : j.squeezed ? "Compressing" : "Making share copy");
    log_line("share %u: %s of the buffer, %.1f s, %s (recommended %.1f MB, Max size setting %.1f MB)", j.v.id,
             link ? "link" : "file", m.duration, link ? d.host_label : j.squeezed ? "squeezed" : "as is",
             d.reco_bytes / SHARE_MIB, d.max_bytes / SHARE_MIB);
    share_poll();
    return j.v.id;
}

// The clip Share `id` of the buffer came from is saved as `clip`, read as `m`: what the Share made counts as made from
// it (a Share of the clip gives it again, share_made_find) and as its library card's, so it goes with the clip
// (share_clip_delete), now or as the Share ends; and a link's copy hands its place as the link's source to the clip
// (r2_retitle).
static void share_range_saved(u32 id, const wchar_t *clip, const MediaInfo &m)
{
    for (ShareJob &j : g_share.jobs) {
        if (!id || j.v.id != id || !j.copy) continue;
        bool link = j.v.kind == SHARE_LINK;
        const EditRecord *edit = share_sized(m, j.height);
        j.source = share_source_hash(clip, edit);
        j.lib_key = lib_card_key(clip);
        j.hash = share_aims(link, clip, m, edit, j.host[0] ? j.host : 0, j.as_is).hash;
        if (j.v.state == SHARE_DONE && !j.v.reused)
            share_made_add(j.hash, j.lib_key, j.source, link ? j.v.url : j.v.path);
        const SaveJobView *v = save_view(j.copy);
        const wchar_t *name = wcsrchr(clip, L'\\');
        char title[256];
        wide_to_utf8(name ? name + 1 : clip, title, sizeof title);
        if (char *dot = strrchr(title, '.')) *dot = 0;
        if (link && v && v->path[0]) {
            wchar_t from[MAX_PATH];
            utf8_to_wide(v->path, from, MAX_PATH);
            r2_retitle(from, clip, title, j.lib_key);
        }
        if (link && j.r2) r2_source_known(j.r2, clip, title, j.lib_key); // the copy still being made
        log_line("share %u: its clip is saved: what it made counts as made from it", j.v.id);
    }
}

// A clip shared as a file of its own (the timeline's and Clip saved's Share). It is read by an export worker on a
// thread first; each caller keeps its own ShareProbe.
struct ShareProbe {
    Path          file;
    MediaInfo     m;
    char          game[64];
    volatile LONG state; // 0 idle, 1 reading, 2 read, 3 failed
};

static bool lib_probe(const Path &file, MediaInfo *m, char *tagged, i32 tagged_cap); // library.cpp
static void editor_refresh_shares();                                                // editor.cpp

static DWORD WINAPI share_probe_thread(void *param)
{
    ShareProbe *p = (ShareProbe *)param;
    bool ok = lib_probe(p->file, &p->m, p->game, sizeof p->game);
    InterlockedExchange(&p->state, ok ? 2 : 3);
    return 0;
}

// Starts reading `file` (not while p->state is 1). False if the thread can't start.
static bool share_probe_start(ShareProbe *p, const wchar_t *file)
{
    p->file = {};
    wcsncpy(p->file.s, file, MAX_PATH - 1);
    p->state = 1;
    HANDLE th = CreateThread(0, 0, share_probe_thread, p, 0, 0);
    if (!th) {
        p->state = 0;
        return false;
    }
    CloseHandle(th);
    return true;
}

// 1 once read (p->m, p->game), -1 if it couldn't be, 0 while it's read
static i32 share_probe_done(ShareProbe *p)
{
    LONG st = p->state;
    if (st < 2) return 0;
    p->state = 0;
    return st == 2 ? 1 : -1;
}

// Shares a clip file, named after it: what share_decide picks for the whole file, or a link to `host` (0: Share's
// rule), made `height` tall at most when it's lower than the clip's (0: as it is); `want` SHARE_LINK or SHARE_FILE as
// picked, else Share's rule. The job's id, 0 if Share is busy.
// How share_clip shares `m`: a link to `host`, `want` when it's SHARE_LINK or SHARE_FILE, else Share's rule for it
// with `edit` (0: as it is). Too big for a file with no host for a link (the Clip saved popup, the pipe's "share"),
// its file anyway, over the max: there's no menu of ways out there (share_too_big).
static ShareKind share_clip_kind(const MediaInfo &m, const char *host, const EditRecord *edit, ShareKind want)
{
    if (host && host[0]) return SHARE_LINK;
    if (want == SHARE_LINK || want == SHARE_FILE) return want;
    ShareDecision d = share_decide(m, edit);
    return d.too_big ? SHARE_FILE : d.kind;
}

// The line a Share of `m` with `edit` ends with when share_clip_kind copies its file over the max:
// "Copied, over the 20 MB limit"; "" when it doesn't.
static void share_clip_over(const MediaInfo &m, const EditRecord *edit, char *out, i32 cap)
{
    ShareDecision d = share_decide(m, edit);
    out[0] = 0;
    if (!d.too_big) return;
    char max[24];
    share_size_text(d.max_bytes, max, sizeof max);
    snprintf(out, cap, "Copied, over the %s limit", max);
}

static u32 share_clip(const wchar_t *file, const MediaInfo &m, const char *game, u64 lib_key, const char *host,
                      i32 height = 0, ShareKind want = SHARE_AS_IS, const char *from = "")
{
    const EditRecord *sized = share_sized(m, height);
    ShareKind kind = share_clip_kind(m, host, sized, want);
    char name[MAX_PATH * 3];
    wide_to_utf8(file, name, sizeof name);
    const char *slash = strrchr(name, '\\');
    if (slash) memmove(name, slash + 1, strlen(slash));
    if (char *dot = strrchr(name, '.')) *dot = 0;
    return share_start(kind, file, m, sized, name, game, lib_key, host, false, from);
}

// The line for a clip's Share that's done: a link given out early (its sound came then) says its clip is up. A
// file's Share also refreshes the editor's list of shares.
static const char *share_clip_done(const ShareJobView &j)
{
    if (j.kind == SHARE_LINK) return j.early ? "Full quality is up" : "Link copied";
    editor_refresh_shares();
    return "Copied, ready to paste";
}

static ShareJobView share_job(u32 id)
{
    share_poll();
    for (const ShareJob &j : g_share.jobs)
        if (id && j.v.id == id) return j.v;
    return {};
}

// Stops a Share at once and deletes what it made: a file being made (or made just now, not yet given out), and a
// link's copy and upload (r2_cancel). Nothing goes on the clipboard.
static void share_cancel(u32 id)
{
    for (ShareJob &j : g_share.jobs) {
        if (!id || j.v.id != id || j.v.state >= SHARE_DONE) continue;
        if (j.save) save_cancel(j.save);
        if (j.r2) r2_cancel(j.r2);
        j.cancelled = true;
        share_end(j, false, "", "Cancelled");
    }
    share_poll();
}

// ---------------------------------------------------------------------------------------------------------------
// Per clip (by library key)

// The clip's newest link that plays or is paused; links removed or past their time are left out. Its whole
// history entry, for the menu's link row: r2_pause, r2_resume and r2_delete take its key.
static bool share_clip_link(u64 lib_key, R2Share *out)
{
    static R2Share list[R2_MAX_SHARES];
    static i32 count = -1;
    static u32 gen;
    if (count < 0 || gen != r2_history_gen()) {
        gen = r2_history_gen();
        count = r2_history(list, COUNT(list)); // newest first
    }
    for (i32 i = 0; i < count && lib_key; i++) {
        const R2Share &s = list[i];
        if (s.lib_key != lib_key || !(r2_share_live(s) || (s.paused && !s.removed))) continue;
        if (out) *out = s;
        return true;
    }
    return false;
}

// What the clip has now: a share file made for its edit and the settings as they are, and a link. Cheap: looked up
// again when the edit, the made list or the links change, else once a second.
static ClipShareState share_clip_state(u64 lib_key, const wchar_t *path, const MediaInfo &m, const EditRecord *edit)
{
    struct Seen {
        u64 lib_key, edit_hash;
        u32 made_gen, r2_gen;
        i64 at_us;
        ClipShareState s;
    };
    static Seen seen[64];
    static i32 next;
    share_made_load();
    u64 eh = edit ? fnv64(edit, sizeof *edit) : 0;
    u32 rg = r2_history_gen();
    i64 now = now_us();
    for (const Seen &s : seen)
        if (lib_key && s.lib_key == lib_key && s.edit_hash == eh && s.made_gen == g_made.gen && s.r2_gen == rg &&
            now - s.at_us < 1000000)
            return s.s;
    ClipShareState st = {};
    u64 hash = share_aims(false, path, m, edit).hash;
    for (i32 i = g_made.count - 1; i >= 0 && !st.file; i--)
        if (g_made.items[i].hash == hash && share_made_there(g_made.items[i].what)) st.file = true;
    char url[512];
    st.link_ready = share_ready_link(lib_key, share_source_hash(path, edit), url, sizeof url);
    R2Share l;
    if (share_clip_link(lib_key, &l)) {
        st.link = true;
        st.link_paused = l.paused;
        st.host = l.host;
    }
    Seen *slot = 0;
    for (Seen &s : seen)
        if (s.lib_key == lib_key) slot = &s;
    if (!slot) slot = &seen[next++ % COUNT(seen)];
    *slot = {lib_key, eh, g_made.gen, rg, now, st};
    return st;
}

// What deleting the clip takes with it: its share files, and its links where they can be deleted (the bucket's).
// Uploader links can't be: `cant` says how many stay up ("" for none). Returns how many files and links go.
static i32 share_clip_delete_preview(u64 lib_key, char *cant, i32 cap)
{
    if (cap > 0) cant[0] = 0;
    if (!lib_key) return 0;
    share_made_load();
    i32 n = 0;
    for (i32 i = 0; i < g_made.count; i++)
        if (g_made.items[i].lib_key == lib_key && !share_is_link(g_made.items[i].what) &&
            share_made_there(g_made.items[i].what))
            n++;
    static R2Share list[R2_MAX_SHARES];
    i32 count = r2_history(list, COUNT(list)), stay = 0;
    for (i32 i = 0; i < count; i++) {
        const R2Share &s = list[i];
        if (s.lib_key != lib_key || s.removed) continue;
        if (s.host == HOST_R2) n++;
        else stay++;
    }
    if (stay && cap > 0)
        snprintf(cant, cap, "%d uploader link%s can't be removed and stay%s up", stay, stay > 1 ? "s" : "",
                 stay > 1 ? "" : "s");
    return n;
}

// Deletes the clip's share files and links (share_clip_delete_preview). Shares of it still under way stop first, so
// none puts a link out after (r2_cancel_clip). The clip itself is the caller's.
static void share_clip_delete(u64 lib_key)
{
    if (!lib_key) return;
    for (ShareJob &j : g_share.jobs)
        if (j.v.id && j.lib_key == lib_key && j.v.state < SHARE_DONE) share_cancel(j.v.id);
    r2_cancel_clip(lib_key);
    share_made_load();
    bool changed = false;
    for (i32 i = g_made.count - 1; i >= 0; i--) {
        ShareMade &m = g_made.items[i];
        if (m.lib_key != lib_key) continue;
        changed = true;
        if (share_is_link(m.what) || share_made_delete_file(m.what)) {
            share_made_drop(i);
            continue;
        }
        log_line("share: a share copy is in use; deleting it again later (%d)", (int)GetLastError());
        m.lib_key = SHARE_MADE_GONE; // never given out again (share_made_find), tried again by share_made_load
        m.hash = 0;
        FILETIME ft; // on the files' clock: a file written after this is another copy's (share_made_gone_try)
        GetSystemTimeAsFileTime(&ft);
        m.made_us = filetime_to_us(ft);
        g_made.gen++;
    }
    if (changed) share_made_save();
    static R2Share list[R2_MAX_SHARES];
    i32 count = r2_history(list, COUNT(list)), links = 0;
    for (i32 i = 0; i < count; i++)
        if (list[i].lib_key == lib_key) r2_delete(list[i].key), links++;
    log_line("share: deleted the share files and %d links of a clip", links);
}
