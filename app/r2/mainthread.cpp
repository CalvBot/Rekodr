// Links, included by rekodr.cpp after r2.cpp, which says how they work.

// ---------------------------------------------------------------------------------------------------------------
// Main thread

static void r2_keyless_sign_in();

// r2_refuses with the keys and reads as they are now.
static const char *r2_bucket_refuses()
{
    if (r2_keyless()) return R2_KEYLESS;
    R2Conf c;
    bool keys = r2_conf(&c);
    SecureZeroMemory(&c, sizeof c);
    AcquireSRWLockShared(&g_r2.lock);
    i64 now = now_us();
    bool capped = r2_stopped_locked("reads"), charged = r2_stopped_locked("charged");
    bool fresh = r2_usage_fresh(g_r2.usage_us, now), billed = r2_billing_fresh(g_r2.billing_us, now);
    bool ia = g_r2.ia, writes = r2_stopped_locked("writes"), today = r2_stopped_locked("readsToday");
    ReleaseSRWLockShared(&g_r2.lock);
    bool lost = r2_lost(g_app.config.r2_account, g_app.config.r2_bucket);
    return r2_refuses(keys, capped, fresh, billed, charged, lost, ia, writes, today);
}

// Share's host rule for a link with no host given (share.cpp): where it goes and the copy's sizes, else why not.
static bool share_link_plan(const wchar_t *path, const MediaInfo &m, const EditRecord *edit, const char *host,
                            char *hosts, i32 cap, i64 *aim, i64 *limit, char *why, i32 why_cap);

// A slot for a new job: a free one, else the oldest finished. -1 if all are busy.
static i32 r2_new_job()
{
    i32 slot = -1;
    AcquireSRWLockExclusive(&g_r2.lock);
    for (i32 i = 0; i < COUNT(g_r2.jobs); i++) {
        R2Job &j = g_r2.jobs[i];
        if (!j.id) { slot = i; break; }
        if (j.state >= R2_DONE && (slot < 0 || j.id < g_r2.jobs[slot].id)) slot = i;
    }
    if (slot >= 0) {
        g_r2.jobs[slot] = {};
        g_r2.jobs[slot].id = ++g_r2.next_id;
        g_r2.jobs[slot].state = R2_QUEUED;
        g_r2.cancel[slot] = 0;
        g_r2.work[slot] = {};
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    return slot;
}

static u32 r2_fail_now(i32 slot, const char *error)
{
    u32 id = g_r2.jobs[slot].id;
    r2_job_end(id, false, "", error);
    if (error == R2_KEYLESS)
        toast_notice_do("Sign in to Cloudflare again", "This PC has no key for your clip pages", true, "Sign in",
                        r2_keyless_sign_in, "Later");
    return id;
}

// A new bucket link with a card, `small_h` tall (r2_social_height): its small copy is queued first, then the clip's
// copy, `stem`, with every track when it's a `session`. The small copy and the page go up first and the link goes
// out then, the clip after (r2_copy_part), as r2_share_copy's `card` does. False when the small copy couldn't be
// queued: the link goes out with the clip. True when the job is under way or has failed.
static bool r2_card_first(i32 slot, const char *stem, i32 small_h, bool session)
{
    R2Work &w = g_r2.work[slot];
    f64 full_s = 0;
    u32 card = save_social_copy(w.src, w.info, w.edit, "social", r2_social_bytes(), small_h, &w.preview, &full_s);
    if (!card) {
        log_line("r2: no small copy could be made first: the link goes out with the clip");
        w.preview = 0;
        return false;
    }
    w.full_save = save_link(w.src, w.info, w.edit, stem, w.aim, w.limit, 0, 0, session);
    if (!w.full_save) {
        save_cancel(card);
        r2_fail_now(slot, "Too many saves are waiting");
        return true;
    }
    w.save = card;
    w.phase = 3;
    w.social_h = small_h;
    return true;
}

// Starts the copy for a job whose file has been probed.
static void r2_start_copy(i32 slot)
{
    R2Work &w = g_r2.work[slot];
    if (r2_cancelled(g_r2.jobs[slot].id)) {
        r2_fail_now(slot, "Cancelled");
        return;
    }
    char stem[256];
    if (w.title[0]) str_set(stem, w.title);
    else {
        const wchar_t *name = wcsrchr(w.src.s, L'\\');
        wide_to_utf8(name ? name + 1 : w.src.s, stem, sizeof stem);
        char *dot = strrchr(stem, '.');
        if (dot) *dot = 0;
    }
    char why[160];
    static const EditRecord none = {};
    const EditRecord *edit = memcmp(&w.edit, &none, sizeof none) ? &w.edit : 0;
    // No copy size yet: Share's rule decides, on the host picked if there is one
    if (!w.aim && !share_link_plan(w.src.s, w.info, edit, w.hosts[0] ? w.hosts : 0, w.hosts, sizeof w.hosts, &w.aim,
                                   &w.limit, why, sizeof why)) {
        r2_fail_now(slot, why);
        return;
    }
    if (!strcmp(w.hosts, "r2"))
        if (const char *no = r2_bucket_refuses()) {
            r2_fail_now(slot, no);
            return;
        }
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.jobs[slot].state = R2_PREPARING;
    ReleaseSRWLockExclusive(&g_r2.lock);
    // A session in the bucket keeps its tracks (for editors), so cards always get their own one-track copy
    bool page = !strcmp(w.hosts, "r2") && g_app.config.share_link_page, session = path_is_session(w.src.s);
    f64 secs = w.edit.mode == EDIT_ADVANCED ? adv_len(w.edit) : pieces_len(w.edit, w.info.duration);
    i32 small_h = page ? r2_social_height(secs, w.info.width, w.info.height, w.info.fps, w.info.track_count > 0,
                                          w.aim, r2_social_bytes())
                       : 0;
    w.phase = page && (session || small_h) ? 1 : 0;
    w.preview = 0;
    if (page && small_h && !w.keep && r2_card_first(slot, stem, small_h, session)) return;
    if (strcmp(w.hosts, "r2") && w.aim > r2_social_bytes()) {
        // An uploader gets what a card plays, never more than r2_social_bytes(): the clip at a smaller
        // height, or a preview of its start
        f64 full_s = 0;
        i32 h = r2_social_height(secs, w.info.width, w.info.height, w.info.fps,
                                 w.info.track_count > 0, w.aim, r2_social_bytes());
        w.save = save_social_copy(w.src, w.info, w.edit, stem, r2_social_bytes(), h, &w.preview, &full_s);
        if (w.preview > 0) log_line("r2: %s gets a preview, the first %.0f of %.0f s", w.hosts, w.preview, full_s);
    } else w.save = save_link(w.src, w.info, w.edit, stem, w.aim, w.limit, 0, 0, page && session);
    if (!w.save) r2_fail_now(slot, "Too many saves are waiting");
}

// Whether share `s` is on the host named `hosts` ("r2" or "bucket", an uploader's name); any host when none is
// named.
static bool r2_share_on(const R2Share &s, const char *hosts)
{
    if (!hosts || !hosts[0]) return true;
    if (!_stricmp(hosts, "r2") || !_stricmp(hosts, "bucket")) return s.host == HOST_R2;
    size_t n = strlen(hosts);
    return s.host == HOST_CUSTOM && !_strnicmp(s.key, hosts, n) && s.key[n] == '/';
}

// Shares a file as a link, to R2 when it's set up, else to an uploader: `info` and `edit` when the caller has them
// (an editor render passes its edit; with no info the file is probed first). A library item already shared gives
// back its link at once while that still plays; one removed to make room is shared again under its old name, one an
// uploader dropped gets a new link. `hosts` is where Share decided it goes, with the copy made for `aim` bytes and
// at most `limit` (save_link); with hosts and no aim (the pipe's "link bucket ...") the copy is made for that host,
// with no hosts Share's rule decides, once the file is probed. A link on the library card `lib_key` already made on
// that host (any host when none is named) is given again. A bucket link lasts `hours` (share_link_hours when < 0);
// one given again with `hours` named lasts that long from now. With `update`, the key of a bucket link that plays,
// the file goes into that link in place (r2_upload_held's `keep`): the same link, keeping its time unless `hours` is
// named. Follow the job with r2_job(id); EV_R2 says when it moves on. Returns the job id, 0 if every job slot is busy.
static u32 r2_share_file(const wchar_t *path, const char *title, const char *game, u64 lib_key,
                         const MediaInfo *info = 0, const EditRecord *edit = 0, const char *hosts = 0, i64 aim = 0,
                         i64 limit = 0, i32 hours = -1, const char *update = 0)
{
    i32 slot = r2_new_job();
    if (slot < 0) return 0;
    R2Work &w = g_r2.work[slot];
    w.hours = hours < 0 ? g_app.config.share_link_hours : hours;
    if (update) {
        str_set(w.reuse, update);
        w.keep = true;
        w.hours = hours;
        hosts = "r2";
    } else if (lib_key && !edit) {
        AcquireSRWLockExclusive(&g_r2.lock);
        r2_load_locked();
        i32 found = -1;
        for (i32 i = g_r2.count - 1; i >= 0 && found < 0; i--)
            if (g_r2.shares[i].lib_key == lib_key && !g_r2.shares[i].deleting && r2_share_on(g_r2.shares[i], hosts))
                found = i;
        char url[512] = "", resume[R2_KEY_MAX] = "";
        if (found >= 0 && r2_share_live(g_r2.shares[found])) {
            str_set(url, g_r2.shares[found].url);
            R2Share &s = g_r2.shares[found];
            if (hours >= 0 && s.host == HOST_R2) {
                s.expires_us = r2_expiry(now_us(), hours);
                r2_save_locked();
            }
        } else if (found >= 0 && g_r2.shares[found].paused && !g_r2.shares[found].removed &&
                   !r2_expired(g_r2.shares[found], now_us())) {
            str_set(url, g_r2.shares[found].url); // a paused one is brought back
            str_set(resume, g_r2.shares[found].key);
        } else if (found >= 0) str_set(w.reuse, g_r2.shares[found].key);
        ReleaseSRWLockExclusive(&g_r2.lock);
        if (resume[0]) r2_resume(resume);
        if (url[0]) {
            u32 id = g_r2.jobs[slot].id;
            r2_job_end(id, true, url, "");
            return id;
        }
    }
    if (hosts && !_stricmp(hosts, "bucket")) hosts = "r2";
    if (hosts && !strcmp(hosts, "r2"))
        if (const char *why = r2_bucket_refuses()) return r2_fail_now(slot, why);
    if (!w.reuse[0]) // an entry used again needs no room
        if (const char *why = r2_list_full(slot)) return r2_fail_now(slot, why);
    if (hosts) str_set(w.hosts, hosts);
    w.aim = aim;
    w.limit = limit;
    wcsncpy(w.src.s, path, MAX_PATH - 1);
    str_set(w.title, title);
    str_set(w.game, game);
    w.lib_key = lib_key;
    if (edit) w.edit = *edit;
    if (GetFileAttributesW(w.src.s) == INVALID_FILE_ATTRIBUTES) return r2_fail_now(slot, "The file isn't there any more");
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.jobs[slot].state = R2_PREPARING;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (info) {
        w.info = *info;
        w.has_info = true;
        r2_start_copy(slot);
    } else {
        R2Task t = {};
        t.kind = R2_T_PROBE;
        t.slot = slot;
        t.file = w.src;
        if (!r2_queue(t)) return r2_fail_now(slot, "Too many links are waiting");
    }
    return g_r2.jobs[slot].id;
}

// A link to the copy save `save` makes (save_range_copy: the timeline's Share of the buffer before its clip is
// saved): uploaded to `hosts` once the save is done, as made for `aim` and `limit`, and named after the copy, which
// stands as its source until the clip is saved (r2_retitle). `info` is what the copy will be. A bucket link lasts
// `hours` (share_link_hours when < 0). With `card`, the small copy's save made before it (save_social_range: `small_h`
// and `preview` as R2Work's social_h and preview), the small copy and the page go up first and the link goes out
// then, the clip after (R2Task.part). Returns the job id, 0 if every job slot is busy.
static u32 r2_share_copy(u32 save, const MediaInfo &info, const char *hosts, i64 aim, i64 limit, i32 hours = -1,
                         u32 card = 0, i32 small_h = 0, f64 preview = 0)
{
    i32 slot = r2_new_job();
    if (slot < 0) return 0;
    R2Work &w = g_r2.work[slot];
    w.hours = hours < 0 ? g_app.config.share_link_hours : hours;
    if (!strcmp(hosts, "r2"))
        if (const char *why = r2_bucket_refuses()) return r2_fail_now(slot, why);
    if (const char *why = r2_list_full(slot)) return r2_fail_now(slot, why);
    str_set(w.hosts, hosts);
    w.aim = aim;
    w.limit = limit;
    w.info = info;
    w.has_info = true;
    w.save = save;
    if (card) {
        w.save = card;
        w.full_save = save;
        w.phase = 3;
        w.social_h = small_h;
        w.preview = preview;
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.jobs[slot].state = R2_PREPARING;
    ReleaseSRWLockExclusive(&g_r2.lock);
    return g_r2.jobs[slot].id;
}

// The clip link job `job` is made from is `clip`, on the library card `lib_key`: the link counts as that card's, also
// one that is out already with its clip still to go up. While the copy of a Share of the buffer (r2_share_copy) is
// still being made, its link is named `title` after the clip and made from it, as r2_retitle does once the copy is
// done.
static void r2_source_known(u32 job, const wchar_t *clip, const char *title, u64 lib_key)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    for (i32 i = 0; i < COUNT(g_r2.work); i++) {
        R2Work &w = g_r2.work[i];
        if (!job || g_r2.jobs[i].id != job) continue;
        w.lib_key = lib_key;
        i32 at = w.key[0] ? r2_find_locked(w.key) : -1;
        if (at >= 0) {
            g_r2.shares[at].lib_key = lib_key;
            wide_to_utf8(clip, g_r2.shares[at].path, sizeof g_r2.shares[at].path);
            r2_save_locked();
        }
        if (w.src.s[0]) continue;
        str_set(w.title, title);
        wcsncpy(w.src.s, clip, COUNT(w.src.s) - 1);
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
}

static R2Job r2_job(u32 id)
{
    R2Job out = {};
    u32 save = 0;
    u8 phase = 0;
    AcquireSRWLockShared(&g_r2.lock);
    for (i32 i = 0; i < COUNT(g_r2.jobs); i++)
        if (id && g_r2.jobs[i].id == id) {
            out = g_r2.jobs[i];
            save = g_r2.work[i].save;
            phase = g_r2.work[i].phase;
        }
    ReleaseSRWLockShared(&g_r2.lock);
    if (out.state == R2_PREPARING && save) { // with a small copy, the two saves are a half each
        const SaveJobView *v = save_view(save);
        if (v) out.progress = phase == 1 ? v->progress / 2 : phase == 2 ? 0.5f + v->progress / 2 : v->progress;
    }
    if (phase == 4 && save) { // the link is out: the clip's copy is the first half, its upload (part 2) the second
        const SaveJobView *v = save_view(save);
        if (v && v->state < SAVE_DONE) out.progress = v->progress / 2;
    }
    return out;
}

// Stops a link at once and deletes what it made: the copy being made or sent, the parts of an upload in pieces,
// what is already in the bucket with its page and picture, a custom uploader's file at its DeletionURL. A link out
// before its clip counts as deleted from here on (r2_delete), so no later start finishes it. An uploader's upload
// stopped mid-way leaves nothing; one that finished with no DeletionURL stays there, only no longer given out.
static void r2_cancel(u32 id);
static void r2_delete(const char *key);

// Stops every link of the library item `lib_key` still being made or uploaded (r2_cancel): a clip deleted meanwhile
// never gets a link afterwards
static void r2_cancel_clip(u64 lib_key)
{
    if (!lib_key) return;
    u32 ids[COUNT(g_r2.jobs)];
    i32 n = 0;
    AcquireSRWLockShared(&g_r2.lock);
    for (i32 i = 0; i < COUNT(g_r2.jobs); i++)
        if (g_r2.jobs[i].id && g_r2.jobs[i].state < R2_DONE && g_r2.work[i].lib_key == lib_key)
            ids[n++] = g_r2.jobs[i].id;
    ReleaseSRWLockShared(&g_r2.lock);
    for (i32 i = 0; i < n; i++) r2_cancel(ids[i]);
    if (n) log_line("r2: %d links of a deleted clip stopped", n);
}

static void r2_cancel(u32 id)
{
    for (i32 i = 0; i < COUNT(g_r2.jobs); i++) {
        if (!id || g_r2.jobs[i].id != id) continue;
        if (g_r2.work[i].save) save_cancel(g_r2.work[i].save);
        if (g_r2.work[i].full_save) save_cancel(g_r2.work[i].full_save);
        static R2Task t;
        t = {};
        char out[R2_KEY_MAX] = ""; // a link out, its clip still to come
        const SaveJobView *v = save_view(g_r2.work[i].save);
        bool never = v && v->state == SAVE_CANCELLED; // its copy was still waiting: no part 2 comes to end the job
        AcquireSRWLockExclusive(&g_r2.lock);
        g_r2.cancel[i] = 1;
        R2Job &j = g_r2.jobs[i];
        if (j.state == R2_UPLOADING && g_r2.work[i].key[0]) {
            str_set(out, g_r2.work[i].key);
            if (never) {
                j.state = R2_FAILED;
                str_set(j.error, "Cancelled");
            }
        }
        if (j.state == R2_DONE && j.key[0] && !g_r2.work[i].keep) { // done just before: it goes
            str_set(t.key, j.key);
            str_set(t.undo, j.undo);
            j.state = R2_FAILED;
            j.url[0] = j.key[0] = j.undo[0] = 0;
            str_set(j.error, "Cancelled");
        }
        ReleaseSRWLockExclusive(&g_r2.lock);
        if (out[0]) {
            r2_delete(out);
            r2_coming_note(out, false);
        }
        if (!t.key[0]) continue;
        t.kind = R2_T_DELETE;
        r2_conf(&t.conf);
        if (!r2_queue(t)) log_line("r2: too many tasks waiting; %s not deleted", t.key);
    }
}

// Whether a link made here plays (r2_share_live), is paused, or is gone: removed, past its uploader's time, or not
// a link Rekodr knows.
enum R2UrlState : u8 { R2_URL_GONE, R2_URL_LIVE, R2_URL_PAUSED };
static R2UrlState r2_url_state(const char *url)
{
    R2UrlState st = R2_URL_GONE;
    i64 now = now_us();
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    for (i32 i = 0; i < g_r2.count; i++) {
        const R2Share &s = g_r2.shares[i];
        if (strcmp(s.url, url)) continue;
        st = r2_share_live(s, now)                     ? R2_URL_LIVE
             : s.paused && !s.removed && !s.deleting ? R2_URL_PAUSED
                                                     : R2_URL_GONE;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    return st;
}

// The bucket link `url` lasts `hours` from now (0: forever), as picked as it was given again. An uploader's link keeps
// its own time.
static void r2_link_lasts(const char *url, i32 hours)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    for (i32 i = 0; i < g_r2.count; i++) {
        R2Share &s = g_r2.shares[i];
        if (s.host != HOST_R2 || strcmp(s.url, url)) continue;
        s.expires_us = r2_expiry(now_us(), hours);
        r2_save_locked();
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// The newest bucket link made from the library card `lib_key` that plays, or plays again once it has the clip's new
// version (r2_takes_clip), its key in `key`. False for none.
static bool r2_playing_link(u64 lib_key, char *key, i32 cap)
{
    bool found = false;
    i64 now = now_us();
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    for (i32 i = g_r2.count - 1; i >= 0 && lib_key && !found; i--) {
        const R2Share &s = g_r2.shares[i];
        if (s.lib_key != lib_key || !r2_takes_clip(s, now)) continue;
        snprintf(key, cap, "%s", s.key);
        found = true;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    return found;
}

// The clip of library card `lib_key` was edited: its links play it as it was before, also one still on its way, which
// took it before the edit.
static void r2_clip_edited(u64 lib_key)
{
    if (!lib_key) return;
    bool any = false;
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    for (i32 i = 0; i < g_r2.count; i++) {
        R2Share &s = g_r2.shares[i];
        if (s.lib_key == lib_key && !s.removed && !s.edited) s.edited = any = true;
    }
    for (i32 i = 0; i < COUNT(g_r2.jobs); i++) {
        const R2Job &j = g_r2.jobs[i];
        if (j.id && j.state < R2_DONE && g_r2.work[i].lib_key == lib_key) g_r2.work[i].edited = true;
    }
    if (any) r2_save_locked();
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// A link to put its clip's new version in now (oldlinks.cpp): `edited`, its next try due, and either its card's newest
// that takes it or one that's to play again. None of the card `not_card`.
static bool r2_old_link(u64 not_card, i64 now, R2Share *out)
{
    bool found = false;
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    for (i32 i = g_r2.count - 1; i >= 0 && !found; i--) {
        const R2Share &s = g_r2.shares[i];
        if (!s.edited || !s.lib_key || s.lib_key == not_card || s.moving || s.coming || now < s.update_next_us ||
            !r2_takes_clip(s, now)) continue;
        found = true;
        for (i32 k = i + 1; k < g_r2.count && !s.bring; k++)
            if (g_r2.shares[k].lib_key == s.lib_key && r2_takes_clip(g_r2.shares[k], now)) found = false;
        if (found) *out = s;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    return found;
}

// How long after a failed try the next one comes, so that a link that can't be updated doesn't use up the month's
// requests
static const i64 R2_UPDATE_AGAIN_US[] = {600ll * 1000000, 3600ll * 1000000, 6 * 3600ll * 1000000};

// The link `key` didn't get its clip's new version: it's tried again later. How many tries have failed, 0 when it
// doesn't wait for one any more.
static i32 r2_update_failed(const char *key, i64 now)
{
    i32 tries = 0;
    AcquireSRWLockExclusive(&g_r2.lock);
    i32 i = r2_find_locked(key);
    if (i >= 0 && g_r2.shares[i].edited) {
        R2Share &s = g_r2.shares[i];
        if (s.update_tries < 255) s.update_tries++;
        tries = s.update_tries;
        s.update_next_us = now + R2_UPDATE_AGAIN_US[tries < COUNT(R2_UPDATE_AGAIN_US) ? tries - 1
                                                                                     : COUNT(R2_UPDATE_AGAIN_US) - 1];
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    return tries;
}

// The link `key` is looked at again for its update from `when` on, none of it a try: others go before it.
static void r2_update_later(const char *key, i64 when)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    i32 i = r2_find_locked(key);
    if (i >= 0) g_r2.shares[i].update_next_us = when;
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// The link `key`, which plays, has its clip as it is now after all (an edit changed back).
static void r2_link_current(const char *key)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    i32 i = r2_find_locked(key);
    if (i >= 0 && g_r2.shares[i].edited) {
        g_r2.shares[i].edited = false;
        r2_save_locked();
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// A link listed as still to finish (r2_coming_list): 0 not in the history, 1 there but not playing (paused, removed
// or past its time), 2 playing, with its share in *out.
static i32 r2_coming_state(const char *key, R2Share *out)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 at = r2_find_locked(key);
    i32 st = at < 0 ? 0 : g_r2.shares[at].host == HOST_R2 && r2_share_live(g_r2.shares[at]) ? 2 : 1;
    if (at >= 0) *out = g_r2.shares[at];
    ReleaseSRWLockExclusive(&g_r2.lock);
    return st;
}

static bool r2_holds_save(u32 id)
{
    for (i32 i = 0; i < COUNT(g_r2.work); i++)
        if (id && (g_r2.work[i].save == id || g_r2.work[i].full_save == id)) return true;
    return false;
}

static void share_poll();                                            // share.cpp
static f64 share_seconds(const MediaInfo &m, const EditRecord *edit); // share.cpp

static void r2_on_save_event(const Event &e);

// A save of a link whose small copy goes up first (r2_share_copy's `card`) ended as `v`: the small copy (phase 3),
// whose upload (part 1) gives the link out, or the clip (phase 4), which goes into that link (part 2). A small copy
// that failed leaves the link to be made as one with no small copy to come first.
static void r2_copy_part(i32 slot, const SaveJobView &v)
{
    R2Work &w = g_r2.work[slot];
    R2Task t = {};
    t.slot = slot;
    r2_conf(&t.conf);
    t.kind = R2_T_UPLOAD;
    if (w.phase == 3) {
        u32 full = w.full_save;
        w.full_save = 0;
        if (v.state == SAVE_CANCELLED) {
            save_cancel(full);
            r2_fail_now(slot, "Cancelled");
            return;
        }
        if (v.state != SAVE_DONE) {
            log_line("r2: the small copy couldn't be made first (%s): the link goes out with the clip", v.error);
            w.phase = 0;
            w.social_h = 0;
            w.preview = 0;
            w.save = full;
            const SaveJobView *f = save_view(full);
            if (f && f->state >= SAVE_DONE) { // done already: its event came while the small copy was made
                Event e = {};
                e.kind = EV_SAVE;
                e.b = full;
                r2_on_save_event(e);
            }
            return;
        }
        utf8_to_wide(v.path, t.social.s, MAX_PATH);
        if (r2_cancelled(g_r2.jobs[slot].id)) {
            DeleteFileW(t.social.s);
            save_cancel(full);
            r2_fail_now(slot, "Cancelled");
            return;
        }
        AcquireSRWLockExclusive(&g_r2.lock);
        if (!w.title[0]) save_file_name(v.game_exe, "", v.from_us, false, w.title, sizeof w.title);
        if (char *dot = strrchr(w.title, '.')) *dot = 0;
        if (!w.game[0]) str_set(w.game, v.game);
        ReleaseSRWLockExclusive(&g_r2.lock);
        t.part = 1;
        t.coming = w.limit > 0 ? w.limit : w.aim;
        t.social_h = w.social_h;
        t.preview = (f32)w.preview;
        static const EditRecord none = {};
        t.seconds = (f32)share_seconds(w.info, memcmp(&w.edit, &none, sizeof none) ? &w.edit : 0);
        t.hours = w.hours;
        t.page = true;
        w.phase = 4;
        w.save = full;
        if (!r2_queue(t)) {
            DeleteFileW(t.social.s);
            save_cancel(full);
            r2_fail_now(slot, "Too many links are waiting");
            return;
        }
        const SaveJobView *f = save_view(full);
        if (f && f->state >= SAVE_DONE) { // done already: it follows part 1
            Event e = {};
            e.kind = EV_SAVE;
            e.b = full;
            r2_on_save_event(e);
        }
        return;
    }
    t.part = 2;
    if (v.state == SAVE_DONE) utf8_to_wide(v.path, t.file.s, MAX_PATH);
    else snprintf(t.error, sizeof t.error, "%s", v.state == SAVE_CANCELLED ? "Cancelled" : v.error);
    AcquireSRWLockExclusive(&g_r2.lock);
    if (!w.src.s[0] && t.file.s[0]) w.src = t.file; // stands as its source until the clip is saved (r2_retitle)
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!r2_queue(t)) {
        if (t.file.s[0]) DeleteFileW(t.file.s);
        r2_fail_now(slot, "Too many links are waiting"); // part 1's link stays up, its page on the small copy
    }
}

static void r2_on_save_event(const Event &e)
{
    share_poll(); // Share's files are saves too
    u32 id = (u32)(e.b & 0xffffffff);
    i32 slot = -1;
    for (i32 i = 0; i < COUNT(g_r2.work); i++)
        if (id && (g_r2.work[i].save == id || g_r2.work[i].full_save == id)) slot = i;
    const SaveJobView *v = save_view(id);
    if (slot < 0 || !v || v->state < SAVE_DONE) return;
    R2Work &w = g_r2.work[slot];
    if (w.full_save == id) { // a full copy made before its small copy is done: it waits for it
        if (v->state == SAVE_DONE) return;
        w.full_save = 0;
        save_cancel(w.save);
        char why[256];
        snprintf(why, sizeof why, "Couldn't make the copy: %s", v->error);
        r2_fail_now(slot, v->state == SAVE_CANCELLED ? "Cancelled" : why);
        return;
    }
    w.save = 0;
    if (w.phase == 3 || w.phase == 4) return r2_copy_part(slot, *v);
    bool second = w.phase == 2; // the small copy's save, the copy made already
    if (v->state == SAVE_CANCELLED || (v->state == SAVE_FAILED && !second)) {
        if (second) DeleteFileW(w.full.s);
        char why[256];
        snprintf(why, sizeof why, "Couldn't make the copy: %s", v->error);
        r2_fail_now(slot, v->state == SAVE_CANCELLED ? "Cancelled" : why);
        return;
    }
    R2Task t = {};
    t.slot = slot;
    static const EditRecord none = {};
    t.seconds = (f32)share_seconds(w.info, memcmp(&w.edit, &none, sizeof none) ? &w.edit : 0);
    if (second) {
        t.file = w.full;
        t.social_h = w.preview > 0 ? SOCIAL_H : w.social_h;
        t.preview = (f32)w.preview;
        if (v->state == SAVE_DONE) utf8_to_wide(v->path, t.social.s, MAX_PATH);
        else {
            log_line("r2: the small copy couldn't be made (%s): cards show the picture", v->error);
            t.social_h = -1;
        }
    } else {
        utf8_to_wide(v->path, t.file.s, MAX_PATH);
        t.preview = (f32)w.preview; // an uploader's copy may be a preview
        if (!w.src.s[0]) { // a copy of the buffer (r2_share_copy): its source and its name, until its clip is saved
            AcquireSRWLockExclusive(&g_r2.lock);
            w.src = t.file;
            const wchar_t *name = wcsrchr(t.file.s, L'\\');
            wide_to_utf8(name ? name + 1 : t.file.s, w.title, sizeof w.title);
            if (char *dot = strrchr(w.title, '.')) *dot = 0;
            ReleaseSRWLockExclusive(&g_r2.lock);
        }
        AcquireSRWLockExclusive(&g_r2.lock);
        if (!w.game[0]) str_set(w.game, v->game);
        ReleaseSRWLockExclusive(&g_r2.lock);
    }
    if (t.social.s[0] && r2_cancelled(g_r2.jobs[slot].id)) DeleteFileW(t.social.s);
    if (r2_cancelled_before(g_r2.jobs[slot].id, t.file)) return;
    bool to_r2 = !strcmp(w.hosts, "r2");
    if (const char *why = to_r2 ? r2_bucket_refuses() : 0) {
        DeleteFileW(t.file.s);
        if (t.social.s[0]) DeleteFileW(t.social.s);
        r2_fail_now(slot, why);
        return;
    }
    r2_conf(&t.conf);
    t.kind = to_r2 ? R2_T_UPLOAD : R2_T_UPLOADER;
    t.hours = w.hours;
    t.keep = w.keep;
    str_set(t.replace, w.reuse);
    AcquireSRWLockShared(&g_r2.lock);
    i32 old = w.reuse[0] ? r2_find_locked(w.reuse) : -1;
    if (t.kind == R2_T_UPLOAD && old >= 0 && g_r2.shares[old].host == HOST_R2) str_set(t.key, w.reuse);
    bool old_page = old >= 0 && g_r2.shares[old].page_w > 0;
    ReleaseSRWLockShared(&g_r2.lock);
    str_set(t.hosts, w.hosts);
    t.page = to_r2 && (w.keep ? old_page : g_app.config.share_link_page); // a link kept stays a page or a file
    if (t.page && !second) { // cards that can't fetch the copy fast enough get a small copy of it
        WIN32_FILE_ATTRIBUTE_DATA fa = {};
        i64 bytes = GetFileAttributesExW(t.file.s, GetFileExInfoStandard, &fa)
                        ? ((i64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow : 0;
        t.social_h = r2_social_height(t.seconds, w.info.width, w.info.height, w.info.fps, w.info.track_count > 0, bytes,
                                      r2_social_bytes());
        if (t.social_h) { // the whole clip at that height, or (-1) a preview of its start
            f64 full_s = 0;
            w.full = t.file;
            w.social_h = t.social_h;
            w.preview = 0;
            w.phase = 2;
            w.save = save_social_copy(w.src, w.info, w.edit, "social", r2_social_bytes(), t.social_h, &w.preview,
                                      &full_s);
            if (w.save) return;
            log_line("r2: no small copy could be made: cards show the picture");
            w.full = {};
            w.phase = 0;
            t.social_h = -1;
        }
    }
    if (!r2_queue(t)) {
        DeleteFileW(t.file.s);
        if (t.social.s[0]) DeleteFileW(t.social.s);
        r2_fail_now(slot, "Too many links are waiting");
    }
}

// What the setup found goes to the settings.
static void r2_connected(Config &c, const R2Conf &f)
{
    str_set(c.r2_account, f.account);
    str_set(c.r2_access_key, f.access);
    str_set(c.r2_bucket, f.bucket);
    str_set(c.r2_public_url, f.public_url);
}

// The links' address on the new subdomain `sub`, when it is a workers.dev one.
static void r2_address_apply(Config &c, const char *sub)
{
    i32 n = (i32)strlen(c.r2_public_url), m = (i32)strlen(".workers.dev");
    if (n < m || strcmp(c.r2_public_url + n - m, ".workers.dev")) return;
    snprintf(c.r2_public_url, sizeof c.r2_public_url, "https://%s.%s.workers.dev", R2_WORKER_NAME, sub);
}

static i32 share_made_rebase(const char *base);

// Moves every saved link onto the links' address now (r2_url_rebase), when that is a workers.dev one: the links'
// history and the made list, so Share gives the link on the new name at once with nothing uploaded again. After a
// name change (R2_EV_ADDRESS), and once at the start for a change the saved links missed. Returns how many moved.
static i32 r2_links_rebase()
{
    const char *base = g_app.config.r2_public_url;
    i32 made = share_made_rebase(base), moved = 0;
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    for (i32 i = 0; i < g_r2.count; i++)
        if (r2_url_rebase(g_r2.shares[i].url, sizeof g_r2.shares[i].url, base)) moved++;
    if (moved) r2_save_locked();
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (moved || made) log_line("r2: %d link(s) and %d made link(s) moved to %s", moved, made, base);
    return moved + made;
}

static void r2_wjob_sign_in();
static void r2_sign_in(bool alert, u8 wjobs = 0, bool reinstall = false, bool full = false);

static void r2_on_event(const Event &e)
{
    share_poll();
    if (e.a == R2_EV_ADDRESS) {
        AcquireSRWLockShared(&g_r2.lock);
        char sub[64];
        str_set(sub, g_r2.address.sub);
        ReleaseSRWLockShared(&g_r2.lock);
        r2_address_apply(g_app.config, sub);
        config_save(g_app.config, g_app.paths);
        log_line("r2: links now at %s", g_app.config.r2_public_url);
        r2_links_rebase();
        return;
    }
    if (e.a == R2_EV_UNDELETED) {
        toast_notice("A link isn't deleted yet",
                     "Its clip couldn't be deleted from your Cloudflare bucket. " APP_NAME
                     " keeps trying until it goes.",
                     true);
        return;
    }
    if (e.a == R2_EV_WJOB) {
        bool signing;
        u8 jobs = r2_wjobs(&signing) & (u8)~R2_WJ_RENAME; // the address window speaks for a rename
        if (e.b == R2_WJE_DONE) toast_notice("Clip pages updated", "Your clip pages are up to date", false);
        else if (e.b == R2_WJE_FAILED && jobs) {
            char why[200];
            AcquireSRWLockShared(&g_r2.lock);
            str_set(why, g_r2.wwhy);
            ReleaseSRWLockShared(&g_r2.lock);
            toast_notice_do("Couldn't update your clip pages", why, true, "Try again", r2_wjob_sign_in);
        } else if (e.b == R2_WJE_ASKED && jobs && !signing) {
            char why[240];
            toast_notice_do("Your clip pages need an update", r2_wjob_reason(jobs, why, sizeof why), false, "Sign in",
                            r2_wjob_sign_in, "Later");
        }
        return;
    }
    if (e.a == R2_EV_QUIET) {
        const char *title = "Cloudflare sharing";
        if (e.b == R2_QUIET_START) toast_notice(title, "R2 detected, setting up Cloudflare sharing", false);
        else if (e.b == R2_QUIET_DONE) toast_notice(title, "Cloudflare sharing is set up and ready", false);
        else if (e.b == R2_QUIET_NAME_REFUSED)
            toast_notice("Couldn't use your link name", "Pick it again in Options > Integrations > Cloudflare", true);
        else {
            R2Status st = r2_status();
            toast_notice_action("Couldn't set up Cloudflare sharing", st.text, true, st.fix[0] ? "Open Workers" : 0,
                                st.fix);
        }
        return;
    }
    if (e.a == R2_EV_SIGNIN) {
        r2_sign_in(e.b != 0, 0, false, true);
        return;
    }
    if (e.a == R2_EV_SETUP) {
        AcquireSRWLockExclusive(&g_r2.lock);
        R2Conf f = g_r2.found;
        g_r2.fetched = {};
        g_r2.usage_us = g_r2.usage_asked_us = 0;
        ReleaseSRWLockExclusive(&g_r2.lock);
        Config &c = g_app.config;
        r2_connected(c, f);
        if (!g_r2_stub) config_save(c, g_app.paths);
        log_line("r2: set up: bucket %s at %s", f.bucket, f.public_url);
        return;
    }
    if (e.a == R2_EV_USAGE) {
        if (e.b) toast_notice("Cloudflare sharing stopped", r2_bucket_refuses() ? r2_bucket_refuses() : "", true);
        if (e.b) charge_event();
        r2_auto_pause();
        AcquireSRWLockExclusive(&g_r2.lock);
        bool run = g_r2.cleanup_waiting && r2_may_clear_locked();
        if (run) g_r2.cleanup_waiting = false;
        ReleaseSRWLockExclusive(&g_r2.lock);
        if (run) r2_queue_cleanup();
        return;
    }
    if (e.a != R2_EV_PROBED) return; // the rest only wake the UI
    i32 slot = (i32)e.b;
    if (slot < 0 || slot >= COUNT(g_r2.work)) return;
    if (!g_r2.work[slot].has_info) r2_fail_now(slot, "Couldn't read the file");
    else r2_start_copy(slot);
}

// Queues a pause (how: 1 by hand, 2 too many reads in a day, 3 the month's reads) or a resume (how: 1 by hand, 0
// automatic). A link whose clip was edited since gets the clip as it is now first, and plays again with that
// (R2Share.bring, oldlinks.cpp). Nothing resumes while the Worker stops sharing (r2_stopped_locked) or hasn't read the
// usage or the billing, or the bucket stores or moves files as Infrequent Access.
static void r2_move(const char *key, bool pause, u8 how)
{
    static R2Task t;
    t = {};
    t.kind = pause ? R2_T_PAUSE : R2_T_RESUME;
    t.pause = how;
    str_set(t.key, key);
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 i = r2_find_locked(key);
    i64 now = now_us();
    bool capped = !r2_usage_fresh(g_r2.usage_us, now) || !r2_billing_fresh(g_r2.billing_us, now) || g_r2.stop_why[0] ||
                  g_r2.ia;
    bool go = i >= 0 && r2_in_bucket(g_r2.shares[i]) && !g_r2.shares[i].moving &&
              (g_r2.shares[i].paused != 0) != pause && (pause || !capped);
    if (!pause && capped)
        log_line("r2: %s stays paused: the clip pages stop sharing, or haven't read the usage or billing", key);
    if (go && !pause && g_r2.shares[i].edited) {
        R2Share &s = g_r2.shares[i];
        if (!s.bring) log_line("r2: %s gets its clip's new version, then plays again", key);
        if (how == 1) s.bring = 2, s.update_tries = 0, s.update_next_us = 0;
        else if (!s.bring) s.bring = 1;
        if (how == 1) r2_save_locked();
        else g_r2.gen++;
        go = false;
    }
    if (go) {
        g_r2.shares[i].moving = true;
        g_r2.gen++;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!go) return;
    if (!r2_conf(&t.conf) || !r2_queue(t)) {
        AcquireSRWLockExclusive(&g_r2.lock);
        i = r2_find_locked(key);
        if (i >= 0) g_r2.shares[i].moving = false;
        ReleaseSRWLockExclusive(&g_r2.lock);
        log_line("r2: couldn't %s %s now", pause ? "pause" : "resume", key);
    }
    SecureZeroMemory(&t, sizeof t);
}

// Lifts the Worker's stop on a charge (POST /_status), re-armed at what billing shows now, and reads its status again.
static void r2_sharing_resume()
{
    static R2Task t;
    t = {};
    t.kind = R2_T_UNSTOP;
    if (!r2_conf(&t.conf) || !r2_queue(t)) log_line("r2: couldn't resume sharing now");
    else log_line("r2: resuming sharing");
    SecureZeroMemory(&t, sizeof t);
}

// Pauses an R2 link: it stops answering until resumed. The file stays in the bucket (and in its space).
static void r2_pause(const char *key) { r2_move(key, true, 1); }

static void r2_resume(const char *key) { r2_move(key, false, 1); }

// After new reads came: pauses links read too often and, with the bucket on Infrequent Access, every link, busiest
// first; brings back the ones whose reason has passed. The Worker's own stops need no pause here: it stops every
// view itself. What doesn't fit the task queue is done at the next read.
static void r2_auto_pause()
{
    struct Act { char key[R2_KEY_MAX]; i32 a; i64 month; };
    static Act acts[R2_MAX_SHARES];
    const Config &c = g_app.config;
    if (r2_lost(c.r2_account, c.r2_bucket)) return;
    i32 n = 0;
    i64 today = r2_day(now_us());
    AcquireSRWLockShared(&g_r2.lock);
    bool capped = g_r2.ia;
    for (i32 i = 0; i < g_r2.count; i++) {
        const R2Share &s = g_r2.shares[i];
        i32 a = r2_auto_action(s, c.r2_read_rate, capped, today);
        if (!a) continue;
        str_set(acts[n].key, s.key);
        acts[n].a = a;
        acts[n++].month = s.plays_month;
    }
    ReleaseSRWLockShared(&g_r2.lock);
    qsort(acts, n, sizeof acts[0], [](const void *x, const void *y) {
        i64 a = ((const Act *)x)->month, b = ((const Act *)y)->month;
        return a > b ? -1 : a < b ? 1 : 0;
    });
    for (i32 i = 0; i < n; i++) r2_move(acts[i].key, acts[i].a > 0, (u8)(acts[i].a > 0 ? acts[i].a : 0));
}

// Every second from the main loop: keeps the hourly read of the analytics going while no page asks for it, so the
// read limits work with the window closed. Two minutes after start and then every 6 hours, the bucket is listed
// (the cleanup task) so links whose file went from it outside Rekodr stop counting as live. A link that has expired
// starts the cleanup within the minute, then not again for 10 minutes if it's still there (its delete failed).
// A link made R2_DISCORD_AFTER_S ago has what the Worker noted of Discord's fetches read back (R2_T_DISCORD).
static void r2_deletes_again(i64 now);

static void r2_tick()
{
    static i64 next, next_check, next_expiry;
    i64 now = now_us();
    r2_off_poll(now);
    static bool rebased;
    if (!rebased) {
        rebased = true;
        r2_links_rebase();
    }
    if (!next_check) next_check = now + 120ll * 1000000;
    if (now < next) return;
    next = now + 60ll * 1000000;
    if (!r2_ready()) return;
    r2_deletes_again(now);
    r2_usage();
    static bool worker_asked;
    if (!worker_asked) {
        worker_asked = true;
        r2_queue_kind(R2_T_WORKER);
    }
    static i64 next_marks;
    if (now >= next_marks && r2_idle_seconds() >= 120 && !InterlockedCompareExchange(&g_r2_remark_queued, 1, 0)) {
        next_marks = now + 600ll * 1000000;
        r2_queue_kind(R2_T_REMARK);
    }
    static i32 plan[R2_MAX_SHARES];
    AcquireSRWLockShared(&g_r2.lock);
    bool discord = g_r2.discord_count && now >= g_r2.discord[0].end_us + R2_DISCORD_AFTER_S * 1000000;
    ReleaseSRWLockShared(&g_r2.lock);
    if (discord) r2_queue_kind(R2_T_DISCORD);
    AcquireSRWLockShared(&g_r2.lock);
    bool sized = g_r2.usage_us != 0; // the cleanup's cap needs the account's usage
    bool expired = g_r2.loaded && r2_plan_expired(g_r2.shares, g_r2.count, now, plan, COUNT(plan)) > 0;
    ReleaseSRWLockShared(&g_r2.lock);
    if (sized && now >= next_check) {
        next_check = now + 6 * 3600ll * 1000000;
        next_expiry = now + 600ll * 1000000;
        r2_queue_cleanup();
    } else if (expired && now >= next_expiry) {
        next_expiry = now + 600ll * 1000000;
        r2_queue_cleanup();
    }
}

static void r2_status_set_now(R2SetupState state, const char *text)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.status.state = state;
    str_set(g_r2.status.text, text);
    g_r2.status.fix[0] = 0;
    g_r2.status.r2_on = g_r2.status.r2_on && state == R2_SETUP_BUSY;
    ReleaseSRWLockExclusive(&g_r2.lock);
}

static R2Status r2_status()
{
    AcquireSRWLockShared(&g_r2.lock);
    R2Status s = g_r2.status;
    ReleaseSRWLockShared(&g_r2.lock);
    if ((s.state == R2_SETUP_IDLE || s.state == R2_SETUP_OK) && r2_keyless()) {
        s.state = R2_SETUP_LOST;
        str_set(s.text, R2_KEYLESS);
    } else if ((s.state == R2_SETUP_IDLE || s.state == R2_SETUP_OK) &&
               r2_lost(g_app.config.r2_account, g_app.config.r2_bucket)) {
        s.state = R2_SETUP_LOST;
        str_set(s.text, "Sign in to Cloudflare again: Rekodr's key or bucket stopped working");
    }
    return s;
}

// A setup task with the settings as they are now.
static void r2_setup_task(R2Task *t, R2TaskKind kind)
{
    *t = {};
    t->kind = kind;
    r2_conf(&t->conf);
    SecureZeroMemory(t->conf.secret, sizeof t->conf.secret);
    t->oauth = kind == R2_T_SIGNIN || r2_signed_in();
}

// Checks whether R2 is on yet (r2_run_r2_check), with the stopped sign-in's alerts choice to carry on with. One check
// at a time.
static void r2_off_check(bool quiet = false)
{
    if (InterlockedCompareExchange(&g_r2_off_checking, 1, 0)) return;
    g_r2_off_watch.last_us = now_us();
    static R2Task t;
    r2_setup_task(&t, R2_T_R2CHECK);
    t.oauth = t.resume = true;
    t.quiet = quiet;
    AcquireSRWLockShared(&g_r2.lock);
    t.alert = g_r2.r2_off_alert;
    ReleaseSRWLockShared(&g_r2.lock);
    if (!r2_queue(t)) InterlockedExchange(&g_r2_off_checking, 0);
    SecureZeroMemory(&t, sizeof t);
}

// Called by setup's Sharing page each frame it shows R2 off: checks R2 when the window gets the focus back (from
// Cloudflare's page in the browser, most likely). r2_off_poll checks every R2_OFF_CHECK_S while the page is the
// one shown.
static void r2_off_watch()
{
    i32 frame = ImGui::GetFrameCount();
    bool focused = GetForegroundWindow() == g_app.ui.hwnd, fresh = g_r2_off_watch.frame != frame - 1;
    if (fresh) g_r2_off_watch.last_us = now_us(); // R2 was found off just now
    else if (focused && !g_r2_off_watch.focused) r2_off_check();
    g_r2_off_watch.frame = frame;
    g_r2_off_watch.focused = focused;
}

// A test copy only, for screenshots: a made-up sign-in to an account whose R2 is off and is on at the first check
// (r2_off_check). The sign-in then carries on, a second a call, to the Worker step, where Cloudflare won't make the
// account's workers.dev address.
static u32 r2_off_fake_api(const char *method, const char *where, const char *, char *resp, i32 cap)
{
    if (!strcmp(method, "GET") && strstr(where, "/r2/buckets?per_page=1")) {
        snprintf(resp, cap, "{\"success\":true,\"result\":{\"buckets\":[]}}");
        return 200;
    }
    Sleep(1000);
    if (strstr(where, "/accounts?per_page=50")) {
        snprintf(resp, cap, "{\"success\":true,\"result\":[{\"id\":\"demo\",\"name\":\"Demo\"}]}");
        return 200;
    }
    if (strstr(where, "/workers/subdomain")) {
        bool get = !strcmp(method, "GET");
        snprintf(resp, cap, "{\"success\":false,\"errors\":[{\"code\":10000,\"message\":\"%s\"}]}",
                 get ? "Not found" : "You need a workers.dev subdomain in order to proceed");
        return get ? 404 : 403;
    }
    if (!strcmp(method, "POST") && strstr(where, "/user/tokens")) {
        snprintf(resp, cap, "{\"success\":true,\"result\":{\"id\":\"demo\",\"value\":\"demo\"}}");
        return 200;
    }
    snprintf(resp, cap, "{\"success\":true,\"result\":{}}");
    return 200;
}

// A test copy only, for screenshots: signed in, with no sign-in kept.
static void r2_signed_in_fake() { g_r2.signed_in = 1; }

static void r2_off_fake_on()
{
    r2_signed_in_fake();
    r2_api_fake = r2_off_fake_api;
    g_r2_stub = true;
    AcquireSRWLockExclusive(&g_r2.lock);
    str_set(g_r2.access, "demo");
    g_r2.access_until_us = now_us() + 3600ll * 1000000;
    str_set(g_r2.status.account, "demo");
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_status_set_now(R2_SETUP_R2_OFF, "R2 isn't activated on your account yet");
}

// A sign-in that stopped at R2 off (R2 not on yet, or not checked since Rekodr started) gets one R2 check, which
// carries on by itself once R2 is on: when Rekodr starts and each time Options opens. Nothing pops up.
static void r2_quiet_check()
{
    if (!r2_signed_in() || r2_set_up()) return;
    R2SetupState s = r2_status().state;
    AcquireSRWLockShared(&g_r2.lock);
    bool retry = s == R2_SETUP_FAILED && g_r2.retry;
    ReleaseSRWLockShared(&g_r2.lock);
    if (s == R2_SETUP_IDLE || s == R2_SETUP_R2_OFF || retry) r2_off_check(true);
}

// From the one-second tick: the quiet check at start and when Options opens, and an R2 check every R2_OFF_CHECK_S
// while the window shows setup's Sharing page with R2 off, which it does when r2_off_watch ran in the latest frame.
static void r2_off_poll(i64 now)
{
    static bool started, options_was;
    bool options = g_app.ui.shown && g_app.ui.screen == SCREEN_OPTIONS;
    bool resume = !started || (options && !options_was);
    if (resume) r2_quiet_check();
    r2_warm_poll(now, resume);
    started = true;
    options_was = options;
    if (!g_app.ui.shown || !ImGui::GetCurrentContext() || g_r2_off_watch.frame != ImGui::GetFrameCount()) return;
    if (now - g_r2_off_watch.last_us < R2_OFF_CHECK_S * 1000000ll || r2_status().state != R2_SETUP_R2_OFF) return;
    r2_off_check();
}

// From the one-second tick: a STARTING setup's next check when it's due (r2_warm_later). With `resume` (at start and
// when Options opens) the checks start over, for one that stopped or that Rekodr was closed during.
static void r2_warm_poll(i64 now, bool resume)
{
    R2SetupState s = r2_status().state;
    if (resume && r2_ready() &&
        (s == R2_SETUP_STARTING ||
         (s == R2_SETUP_IDLE &&
          GetFileAttributesW(path_join(g_app.paths.config_dir, L"page-starting.txt").s) != INVALID_FILE_ATTRIBUTES))) {
        if (s == R2_SETUP_IDLE) r2_status_set_now(R2_SETUP_STARTING, "Starting up your clip page...");
        s = R2_SETUP_STARTING;
        AcquireSRWLockExclusive(&g_r2.lock);
        g_r2.warm.until_us = now + 30ll * 60 * 1000000;
        g_r2.warm.wait_s = 15;
        if (!g_r2.warm.running) g_r2.warm.next_us = now;
        ReleaseSRWLockExclusive(&g_r2.lock);
    }
    if (s != R2_SETUP_STARTING) return;
    AcquireSRWLockExclusive(&g_r2.lock);
    bool due = !g_r2.warm.running && g_r2.warm.next_us && now >= g_r2.warm.next_us;
    if (due) {
        g_r2.warm.next_us = 0;
        g_r2.warm.running = true;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!due) return;
    static R2Task t;
    t = {};
    t.kind = R2_T_WARM;
    if (!r2_conf(&t.conf, false) || !r2_queue(t)) {
        AcquireSRWLockExclusive(&g_r2.lock);
        g_r2.warm.running = false;
        ReleaseSRWLockExclusive(&g_r2.lock);
    }
    SecureZeroMemory(&t, sizeof t);
}

// Sets up again with the sign-in: after the bucket changes.
static void r2_setup_again()
{
    static R2Task t;
    r2_setup_task(&t, R2_T_SETUP);
    if (!t.oauth) r2_status_set_now(R2_SETUP_IDLE, "");
    else {
        r2_status_set_now(R2_SETUP_BUSY, "Starting...");
        if (!r2_queue(t)) r2_status_set_now(R2_SETUP_FAILED, "Busy: try again in a moment");
    }
    SecureZeroMemory(&t, sizeof t);
}

// Stops waiting for the browser.
static void r2_sign_in_cancel()
{
    if (!g_r2.signin.thread) return;
    InterlockedExchange(&g_r2.signin.cancel, 1);
    WaitForSingleObject(g_r2.signin.thread, 2000);
    CloseHandle(g_r2.signin.thread);
    g_r2.signin.thread = 0;
    SecureZeroMemory(&g_r2.signin.task, sizeof g_r2.signin.task);
    if (r2_status().state == R2_SETUP_WAITING) r2_status_set_now(R2_SETUP_IDLE, "");
}

// Opens Cloudflare's sign-in page in the browser and waits for it to come back to CF_OAUTH_REDIRECT. `alert` sets
// the budget alert once signed in. With `wjobs` (R2_WJ_*) the sign-in is for the Worker's changes waiting
// (r2_run_wjobs) and leaves the setup's status as it is. With `reinstall` it sets up again and puts the Worker up
// again (Reinstall Worker); the bucket, its clips and the links stay. Any other asks for Account Settings Read
// and Workers Scripts Edit alone (CF_OAUTH_JOIN_SCOPE) and joins Rekodr's Worker when the account has one
// (r2_join_signin); `full`, the one after that found none, asks for all the scopes and sets up.
static void r2_sign_in(bool alert, u8 wjobs, bool reinstall, bool full)
{
    r2_sign_in_cancel();
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.address.dropped = false;
    ReleaseSRWLockExclusive(&g_r2.lock);
    u8 raw[32];
    BCryptGenRandom(0, raw, sizeof raw, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    r2_setup_task(&g_r2.signin.task, R2_T_SIGNIN);
    g_r2.signin.task.alert = alert;
    g_r2.signin.task.wjobs = wjobs;
    g_r2.signin.task.reinstall = reinstall;
    g_r2.signin.task.join = !wjobs && !reinstall && !full;
    base64(raw, 32, g_r2.signin.task.verifier, true);
    SecureZeroMemory(raw, sizeof raw);
    r2_random(g_r2.signin.state, 32);
    char challenge[44], redirect[128], scopes[256];
    r2_pkce_challenge(g_r2.signin.task.verifier, challenge);
    r2_uri_encode(CF_OAUTH_REDIRECT, redirect, sizeof redirect);
    r2_uri_encode(g_r2.signin.task.join ? CF_OAUTH_JOIN_SCOPE : wjobs ? CF_OAUTH_UPDATE_SCOPE : CF_OAUTH_SCOPES, scopes,
                  sizeof scopes);
    snprintf(g_r2.signin.url, sizeof g_r2.signin.url,
             "https://dash.cloudflare.com/oauth2/auth?response_type=code&client_id=%s&redirect_uri=%s&scope=%s"
             "&state=%s&code_challenge=%s&code_challenge_method=S256",
             CF_OAUTH_CLIENT_ID, redirect, scopes, g_r2.signin.state, challenge);
    InterlockedExchange(&g_r2.signin.cancel, 0);
    if (!wjobs) r2_status_set_now(R2_SETUP_WAITING, "Waiting for Cloudflare in the browser...");
    log_line("r2: signing in with Cloudflare%s",
             wjobs ? " for the clip pages' Worker" : reinstall ? " to reinstall the Worker" :
             g_r2.signin.task.join ? " to join" : "");
    g_r2.signin.thread = thread_start(r2_signin_thread, 0);
}

// Sets up again for a PC set up with no key (r2_keyless): one full sign-in, with no join first, as a PC that joined
// keeps no sign-in. Options' Sign in again and the failed link's toast.
static void r2_keyless_sign_in()
{
    if (r2_keyless()) r2_sign_in(true, 0, false, true);
    else r2_sign_in(true);
}

// Signs in for the Worker's changes waiting (r2_wjob_ask): the toast's and the top bar's Sign in. Not while a
// sign-in is already waiting or Rekodr isn't set up. UI thread.
static void r2_wjob_sign_in()
{
    bool signing;
    u8 jobs = r2_wjobs(&signing);
    if (!jobs || signing || !r2_ready()) return;
    if (g_r2.signin.thread && WaitForSingleObject(g_r2.signin.thread, 0) == WAIT_TIMEOUT) return;
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.wsigning = true;
    g_r2.wwhy[0] = 0;
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_sign_in(false, jobs);
}

// Forgets the setup: the settings it made, the sign-in, this PC's upload key and the usage read. The sign-in is
// revoked at Cloudflare, and the PC's upload key is dropped at the Worker. The links go on playing, so the Worker keeps
// its usage token (CF_READ): with it, it still stops them at a charge or the month's reads.
static void r2_forget()
{
    r2_sign_in_cancel();
    Config &c = g_app.config;
    static R2Task t;
    t = {};
    bool refresh = r2_token_get(t.token, sizeof t.token);
    bool key = r2_key_get(t.conf.secret, sizeof t.conf.secret);
    if (refresh || key) {
        t.kind = R2_T_SIGNOUT;
        str_set(t.conf.public_url, c.r2_public_url);
        if (!r2_queue(t)) log_line("r2: too many tasks waiting; the sign-in wasn't revoked");
    }
    SecureZeroMemory(&t, sizeof t);
    r2_token_store("");
    r2_key_store("");
    c.r2_account[0] = c.r2_access_key[0] = 0;
    c.r2_public_url[0] = 0;
    config_save(c, g_app.paths);
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.fetched = {};
    g_r2.usage_us = g_r2.usage_asked_us = 0;
    g_r2.stop_why[0] = 0;
    g_r2.status = {};
    g_r2.pc_count = g_r2.pcs_state = 0;
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// Reads the PCs sharing from the Worker (r2_run_keys); with `drop` (a key's id), that PC's key goes first. UI thread.
static void r2_pcs_read(const char *drop = "")
{
    static R2Task t;
    t = {};
    t.kind = R2_T_KEYS;
    str_set(t.key, drop);
    if (r2_conf(&t.conf)) {
        AcquireSRWLockExclusive(&g_r2.lock);
        g_r2.pcs_state = 1;
        ReleaseSRWLockExclusive(&g_r2.lock);
        if (!r2_queue(t)) {
            AcquireSRWLockExclusive(&g_r2.lock);
            g_r2.pcs_state = -1;
            ReleaseSRWLockExclusive(&g_r2.lock);
        }
    }
    SecureZeroMemory(&t, sizeof t);
}

// Signs out of Cloudflare.
static void r2_sign_out()
{
    log_line("r2: signed out");
    r2_forget();
}

// The address window's state, with the links a new name stops.
static R2Address r2_address()
{
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    R2Address a = g_r2.address;
    a.links = 0;
    for (i32 i = 0; i < g_r2.count; i++) a.links += r2_in_bucket(g_r2.shares[i]);
    ReleaseSRWLockExclusive(&g_r2.lock);
    return a;
}

static void r2_address_failed_now(const char *why);

// Renames the account's workers.dev subdomain (r2_run_address) after a sign-in (r2_wjob_sign_in): Rekodr's own
// token can't.
static void r2_address_change(const char *name)
{
    bool signing;
    r2_wjobs(&signing);
    if (signing) {
        r2_address_failed_now("A sign-in is waiting in your browser: finish it, then try again.");
        return;
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.address.state = R2_ADDR_SAVING;
    g_r2.address.why[0] = 0;
    str_set(g_r2.wname, name);
    g_r2.wjobs |= R2_WJ_RENAME;
    ReleaseSRWLockExclusive(&g_r2.lock);
    log_line("r2: renaming the workers.dev subdomain to %s, after a sign-in", name);
    r2_wjob_sign_in();
}

// Done with the address window; `ask` shows it again (`show setup-sharing-address`), with `sample` as the subdomain
// when none is known; `change` as Options' Change link name, `pick` as setup's.
static void r2_address_ask(bool ask, const char *sample = 0, bool change = false, bool pick = false)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.address.ask = ask;
    g_r2.address.change = ask && change;
    g_r2.address.pick = ask && pick;
    if (sample && !g_r2.address.sub[0]) {
        str_set(g_r2.address.sub, sample);
        g_r2.address.others = -1;
    }
    if (g_r2.address.state == R2_ADDR_FAILED) g_r2.address.state = R2_ADDR_IDLE;
    g_r2.address.why[0] = 0;
    if (!ask) g_r2.address.want[0] = 0;
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// The name window in setup (`pick`): the name picked goes to the setup waiting for it, and setup's page moves on.
static void r2_address_pick(const char *name)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    str_set(g_r2.address.want, name);
    g_r2.address.ask = false;
    g_r2.address.picked = true;
    ReleaseSRWLockExclusive(&g_r2.lock);
    log_line("r2: links' name picked");
}

// Setup's name window cancelled: it closes, the setup waiting for the name stops there (r2_worker_setup) and says
// nothing more, and setup's Sharing page is as it was before the sign-in.
static void r2_address_drop()
{
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.address.ask = g_r2.address.pick = false;
    g_r2.address.want[0] = 0;
    g_r2.address.dropped = true;
    g_r2.address.state = R2_ADDR_IDLE;
    g_r2.address.why[0] = 0;
    g_r2.status.state = R2_SETUP_IDLE;
    g_r2.status.text[0] = 0;
    ReleaseSRWLockExclusive(&g_r2.lock);
    log_line("r2: links' name window cancelled");
    r2_post(R2_EV_STATUS, R2_SETUP_IDLE);
}

// The name window as after a rename that failed with `why`.
static void r2_address_failed_now(const char *why)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.address.state = R2_ADDR_FAILED;
    str_set(g_r2.address.why, why);
    g_r2.address.retry = true;
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_post(R2_EV_STATUS, 0);
}

// Whether a name was picked in setup's name window since this was last asked.
static bool r2_address_picked()
{
    AcquireSRWLockExclusive(&g_r2.lock);
    bool p = g_r2.address.picked;
    g_r2.address.picked = false;
    ReleaseSRWLockExclusive(&g_r2.lock);
    return p;
}

// Options' Change link name: the address window as a change, with the name from the links' address when this run of
// Rekodr hasn't read the account's.
static void r2_address_change_open()
{
    r2_address_ask(true, r2_link_name(g_app.config.r2_public_url), true);
}

// The shares, newest first. Returns how many were written.
static i32 r2_history(R2Share *out, i32 max)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 n = 0;
    for (i32 i = g_r2.count - 1; i >= 0 && n < max; i--)
        if (!g_r2.shares[i].deleting) out[n++] = g_r2.shares[i];
    ReleaseSRWLockExclusive(&g_r2.lock);
    return n;
}

// Changes whenever the history does.
static u32 r2_history_gen()
{
    AcquireSRWLockShared(&g_r2.lock);
    u32 g = g_r2.gen;
    ReleaseSRWLockShared(&g_r2.lock);
    return g;
}

// Drops a share from the history, deleting it from the bucket first when it's there. An uploader's copy stays
// there. It's hidden at once and listed in links-deleting.txt until its files have gone: one that can't be deleted
// now (no network, signed out, a full queue) is tried again by r2_tick.
static void r2_delete(const char *key)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 i = r2_find_locked(key);
    bool listed = i >= 0 && g_r2.shares[i].deleting;
    if (i >= 0) {
        g_r2.shares[i].deleting = true;
        g_r2.shares[i].delete_next_us = now_us() + R2_DELETE_AGAIN_US;
        g_r2.gen++;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (i >= 0 && !listed) r2_deleting_note(key, true);
    R2Task t = {};
    t.kind = R2_T_DELETE;
    str_set(t.key, key);
    r2_conf(&t.conf); // without R2 set up its delete fails, and it's tried again once R2 is (r2_tick)
    if (!r2_queue(t)) log_line("r2: too many tasks waiting; %s deleted later", key);
}

// Shares asked to be deleted whose files didn't all go (r2_run_delete): each is tried again once its wait is over
static void r2_deletes_again(i64 now)
{
    static char keys[R2_MAX_SHARES][R2_KEY_MAX];
    i32 n = 0;
    AcquireSRWLockExclusive(&g_r2.lock);
    for (i32 i = 0; i < g_r2.count; i++) {
        R2Share &s = g_r2.shares[i];
        if (!s.deleting || now < s.delete_next_us) continue;
        s.delete_next_us = now + R2_DELETE_AGAIN_US; // r2_run_delete sets the wait after a failure
        str_set(keys[n++], s.key);
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    for (i32 i = 0; i < n; i++) {
        R2Task t = {};
        t.kind = R2_T_DELETE;
        str_set(t.key, keys[i]);
        if (!r2_conf(&t.conf) || !r2_queue(t)) break;
    }
}

// What the links take up and cost. With R2 set up, Cloudflare's own figures for this month are fetched at most
// hourly; until they come, those fields are -1.
static R2Usage r2_usage()
{
    R2Usage u = {};
    bool ask = false;
    i64 now = now_us();
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    for (i32 i = 0; i < g_r2.count; i++)
        if (r2_in_bucket(g_r2.shares[i])) u.used_bytes += g_r2.shares[i].bytes;
    u.usage_us = g_r2.usage_us;
    u.bucket_bytes = u.usage_us ? g_r2.fetched.bytes : -1;
    u.class_a = u.usage_us ? g_r2.fetched.class_a : -1;
    u.class_b = u.usage_us ? g_r2.fetched.class_b : -1;
    u.account_reads = u.usage_us ? g_r2.fetched.account_reads : -1;
    u.today = r2_stopped_locked("readsToday");
    u.capped = r2_stopped_locked("reads") || u.today;
    u.charged = r2_stopped_locked("charged");
    u.stop_amount = g_r2.stop_amount;
    str_set(u.stop_items, g_r2.stop_items);
    u.worker_requests = u.usage_us ? g_r2.fetched.rekodr_requests : -1;
    u.workers_paid = g_r2.workers_paid > 0;
    u.limit_bytes = r2_cap_locked();
    u.other_bytes = r2_others_locked();
    if (r2_ready() && (!g_r2.usage_asked_us || now - g_r2.usage_asked_us > R2_USAGE_EVERY_US)) {
        g_r2.usage_asked_us = now;
        ask = true;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    u.cost_per_gb_month = r2_price_gb();
    u.free_gb = R2_FREE_GB;
    u.month_cost = r2_month_cost(u.bucket_bytes >= 0 ? u.bucket_bytes : u.used_bytes, u.class_a > 0 ? u.class_a : 0,
                                 u.class_b > 0 ? u.class_b : 0);
    if (ask) {
        static R2Task t;
        t = {};
        t.kind = R2_T_USAGE;
        r2_conf(&t.conf);
        t.oauth = r2_signed_in();
        r2_queue(t);
        SecureZeroMemory(&t, sizeof t);
    }
    return u;
}
