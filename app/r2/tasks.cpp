// Links, included by rekodr.cpp after r2.cpp, which says how they work.

// ---------------------------------------------------------------------------------------------------------------
// The worker thread and its tasks: the cost guard and usage, the Worker's changes after a sign-in, pausing, the
// pages' re-stamps (titles, emoji, markers), the sign-in's thread, the queue, and r2_stop

static bool worker_release_installed();                                                     // workerupd.cpp
static bool worker_release_redeploy(const R2Conf &c, const char *bearer, char *why, i32 cap); // workerupd.cpp
static bool worker_release_install(const char *bearer, char *why, i32 cap);                  // workerupd.cpp

// A change to the Worker waits for a sign-in (R2_WJ_*): noted, and asked for at once when it wasn't waiting yet.
static void r2_wjob_ask(u8 job)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    bool asked = (g_r2.wjobs & job) != 0;
    g_r2.wjobs |= job;
    if (!asked) g_r2.wwhy[0] = 0;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (asked) return;
    log_line("r2: the clip pages' Worker needs a sign-in (%s)", job == R2_WJ_APP       ? "the app's update"
                                                                : job == R2_WJ_RELEASE ? "a release"
                                                                : job == R2_WJ_RECOUNT ? "the account's plan"
                                                                                       : "a new name");
    r2_post(R2_EV_WJOB, R2_WJE_ASKED);
}

// Why the Worker's changes `jobs` need a sign-in, in a line for the player.
static const char *r2_wjob_reason(u8 jobs)
{
    if (jobs & R2_WJ_APP) return APP_NAME " was updated: sign in to Cloudflare once to update them too";
    if (jobs & R2_WJ_RELEASE) return "A new version is out: sign in to Cloudflare once to put it up";
    return "Your Cloudflare plan changed: sign in to Cloudflare once to set them up for it";
}

// The Worker changes waiting for a sign-in, and whether one is running for them.
static u8 r2_wjobs(bool *signing)
{
    AcquireSRWLockShared(&g_r2.lock);
    u8 jobs = g_r2.wjobs;
    if (signing) *signing = g_r2.wsigning;
    ReleaseSRWLockShared(&g_r2.lock);
    return jobs;
}

// The sign-in for the Worker's changes ended without making them: `why` for the player. A rename shows it in the
// address window.
static void r2_wjob_failed(const char *why)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.wsigning = false;
    str_set(g_r2.wwhy, why);
    bool rename = (g_r2.wjobs & R2_WJ_RENAME) != 0;
    if (rename) {
        g_r2.wjobs &= (u8)~R2_WJ_RENAME;
        g_r2.address.state = R2_ADDR_FAILED;
        str_set(g_r2.address.why, why);
        g_r2.address.retry = true;
    }
    bool others = g_r2.wjobs != 0;
    ReleaseSRWLockExclusive(&g_r2.lock);
    log_line("r2: the sign-in for the clip pages' Worker didn't make its changes: %s", why);
    r2_post(others ? R2_EV_WJOB : R2_EV_STATUS, R2_WJE_FAILED);
}

// Deploys the code running on the Worker again with `bearer`, so its day count follows the account's plan
// (r2_worker_deploy decides): the installed release (worker_release_installed) or the app's own.
static bool r2_worker_recount(const R2Conf &c, const char *bearer, char *why, i32 cap)
{
    R2WorkerPart parts[2];
    bool ok = false;
    if (worker_release_installed()) ok = worker_release_redeploy(c, bearer, why, cap);
    else if (r2_worker_bundled(parts)) ok = r2_worker_deploy(c, bearer, parts, 2, false, why, cap);
    else snprintf(why, cap, APP_NAME " is missing the clip pages' Worker: reinstall it");
    if (ok) log_line("r2: the clip pages' Worker deployed again for the account's plan");
    else log_line("r2: couldn't deploy the clip pages' Worker again for the account's plan: %s", why);
    return ok;
}

// The bucket's storage and requests this month, from Cloudflare's analytics, read with the bucket's token (made at
// sign-in), which lasts where the sign-in may not; and the account's name when it isn't known yet.
static void r2_run_usage(const R2Task &t)
{
    if (!t.token[0]) return;
    SYSTEMTIME st;
    GetSystemTime(&st);
    char start[32], end[32], day[32], since[32], utc_day[32], body[4096];
    snprintf(start, sizeof start, "%04d-%02d-01T00:00:00Z", st.wYear, st.wMonth);
    snprintf(end, sizeof end, "%04d-%02d-%02dT%02d:%02d:%02dZ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
             st.wSecond);
    snprintf(utc_day, sizeof utc_day, "%04d-%02d-%02dT00:00:00Z", st.wYear, st.wMonth, st.wDay);
    SYSTEMTIME local, midnight;
    GetLocalTime(&local);
    local.wHour = local.wMinute = local.wSecond = local.wMilliseconds = 0;
    if (!TzSpecificLocalTimeToSystemTime(0, &local, &midnight)) midnight = st;
    snprintf(day, sizeof day, "%04d-%02d-%02dT%02d:%02d:%02dZ", midnight.wYear, midnight.wMonth, midnight.wDay,
             midnight.wHour, midnight.wMinute, midnight.wSecond);
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER back = {{ft.dwLowDateTime, ft.dwHighDateTime}};
    back.QuadPart -= 24ull * 3600 * 10000000;
    ft = {back.LowPart, back.HighPart};
    SYSTEMTIME ago;
    FileTimeToSystemTime(&ft, &ago);
    snprintf(since, sizeof since, "%04d-%02d-%02dT%02d:%02d:%02dZ", ago.wYear, ago.wMonth, ago.wDay, ago.wHour,
             ago.wMinute, ago.wSecond);
    r2_usage_query(t.conf.account, t.conf.bucket, start, end, day, since, utc_day, body, sizeof body);
    static char resp[1 << 20];
    u32 s = r2_cf("POST", "/graphql", t.token, body, resp, sizeof resp);
    R2Fetched f;
    if (r2_ok(s) && r2_parse_usage(resp, &f)) {
        static char keys[R2_MAX_SHARES][R2_KEY_MAX];
        static i64 counts[R2_MAX_SHARES];
        AcquireSRWLockExclusive(&g_r2.lock);
        if (f.account_writes >= R2_FREE_A / 2 && g_r2.fetched.account_writes < R2_FREE_A / 2)
            log_line("r2: the account has made %lld of its free 1M writes (Class A) this month", f.account_writes);
        i64 was = g_r2.fetched.account_reads, then = g_r2.usage_us, now = now_us();
        g_r2.read_rate = then && was >= 0 && f.account_reads >= was && now > then
                             ? (f64)(f.account_reads - was) / ((f64)(now - then) / 1e6) : 0;
        g_r2.fetched = f;
        g_r2.usage_us = now;
        if (g_r2.budget_day != r2_utc_day(now)) { // the day's share starts from the month so far
            g_r2.budget_day = r2_utc_day(now);
            g_r2.reads_start = f.account_reads;
            g_r2.writes_start = f.account_writes;
        }
        r2_load_locked();
        for (i32 i = 0; i < g_r2.count; i++) {
            R2Share &sh = g_r2.shares[i];
            sh.plays_today = sh.plays_month = sh.plays_24h = sh.host == HOST_R2 ? 0 : -1;
            sh.views_month = sh.host == HOST_R2 && sh.page_w ? 0 : -1;
        }
        static const char *lists[] = {"month", "today", "day"};
        for (i32 pass = 0; pass < 3; pass++) {
            i32 n = r2_parse_plays(resp, lists[pass], keys, counts, R2_MAX_SHARES);
            for (i32 i = 0; i < n; i++) {
                i32 k = r2_find_object_locked(keys[i]);
                if (k < 0) continue;
                R2Share &sh = g_r2.shares[k];
                (pass == 0 ? sh.plays_month : pass == 1 ? sh.plays_today : sh.plays_24h) += counts[i];
                char page[R2_KEY_MAX];
                if (pass == 0 && sh.views_month >= 0 && (r2_data_key(sh.key, page), !strcmp(page, keys[i])))
                    sh.views_month += counts[i];
            }
        }
        g_r2.gen++;
        ReleaseSRWLockExclusive(&g_r2.lock);
        r2_post(R2_EV_USAGE, 0);
    } else if (r2_api_rejected(s, resp)) {
        r2_lose(t.conf, "Cloudflare turned the key away reading usage");
        return;
    } else {
        char msg[200] = "";
        if (s) r2_cf_error(resp, msg, sizeof msg);
        if (!msg[0]) json_path(resp, (i64)strlen(resp), "errors[0].message", msg, sizeof msg);
        log_line("r2: couldn't read the bucket's usage (%u): %s", s, msg);
    }

    // Once a day, Billable Usage for the last 31 days (always back past the billing cycle's start). R2 charges of a
    // cent or more in it, summed, stop new links and pauses every link (r2_auto_pause). Until it's read, no new links; a failed read is tried
    // again with the next usage.
    AcquireSRWLockShared(&g_r2.lock);
    bool bill = now_us() - g_r2.billing_us >= R2_BILLING_EVERY_US;
    ReleaseSRWLockShared(&g_r2.lock);
    if (bill) {
        char from[16], to[16], path[200];
        snprintf(to, sizeof to, "%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
        back.QuadPart -= 30ull * 24 * 3600 * 10000000;
        ft = {back.LowPart, back.HighPart};
        FileTimeToSystemTime(&ft, &ago);
        snprintf(from, sizeof from, "%04d-%02d-%02d", ago.wYear, ago.wMonth, ago.wDay);
        snprintf(path, sizeof path, "/accounts/%s/billable-usage?from=%s&to=%s", t.conf.account, from, to);
        u32 bs = r2_cf("GET", path, t.token, 0, resp, sizeof resp);
        if (r2_ok(bs)) {
            f64 dollars = r2_parse_charges(resp);
            bool charged = r2_charges_stop(dollars);
            AcquireSRWLockExclusive(&g_r2.lock);
            if (charged != g_r2.charged)
                log_line("r2: Cloudflare's billing shows %.0f cents of R2 charges in 31 days: links %s",
                         dollars * 100, charged ? "stop" : "go");
            g_r2.charged = charged;
            g_r2.billing_us = now_us();
            g_r2.gen++;
            ReleaseSRWLockExclusive(&g_r2.lock);
            r2_post(R2_EV_USAGE, 0);
        } else if (r2_api_rejected(bs, resp)) {
            r2_lose(t.conf, "Cloudflare turned the key away reading billing");
            return;
        } else {
            char msg[200] = "";
            if (bs) r2_cf_error(resp, msg, sizeof msg);
            log_line("r2: couldn't read the account's billing (%u): %s", bs, msg);
        }
        // With it, the account's Workers plan (r2_workers_plan), for Options' warning and the Worker's day count: a
        // Worker deployed with a count that doesn't follow the plan is deployed again now
        i32 plan = r2_workers_plan(t.conf, t.token);
        AcquireSRWLockExclusive(&g_r2.lock);
        if (plan >= 0 && (plan == 1) != g_r2.workers_paid)
            log_line("r2: the account %s Workers Paid: Workers' requests past its allowance are %s", plan ? "has" :
                     "doesn't have", plan ? "billed" : "refused");
        if (plan >= 0) g_r2.workers_paid = plan == 1;
        g_r2.gen++;
        ReleaseSRWLockExclusive(&g_r2.lock);
        r2_post(R2_EV_USAGE, 0);
        if (r2_count_deployed(t.conf) != (plan == 0 ? 1 : 0)) r2_wjob_ask(R2_WJ_RECOUNT);
    }

    // The bucket's storage class and rules with the billing (r2_bucket_ia), and the account's name, asked once a
    // run, with the sign-in when there is one: a bucket's own token may not be allowed to read them
    char bearer[2048];
    if (!t.oauth || !r2_oauth_access(bearer, sizeof bearer)) str_set(bearer, t.token);
    if (bill) r2_bucket_ia(t.conf, bearer);
    static bool name_asked;
    AcquireSRWLockShared(&g_r2.lock);
    bool named = g_r2.status.who[0] != 0;
    ReleaseSRWLockShared(&g_r2.lock);
    char path[96], name[128];
    snprintf(path, sizeof path, "/accounts/%s", t.conf.account);
    if (!named && !name_asked) {
        name_asked = true;
        if (r2_ok(r2_cf("GET", path, bearer, 0, resp, sizeof resp)) &&
            json_path(resp, (i64)strlen(resp), "result.name", name, sizeof name)) {
            r2_set_who(name);
            r2_post(R2_EV_STATUS, 0);
        }
    }
    SecureZeroMemory(bearer, sizeof bearer);
}

// Pauses or resumes a share. The file stays where it is: a pause puts its mark beside it (r2_paused_key), for which
// the Worker answers 404 for the clip's files, and a resume deletes the mark. A preview page is written again without
// the clip (paused) or with it.
static void r2_run_move(const R2Task &t)
{
    bool pause = t.kind == R2_T_PAUSE;
    R2Share share = {};
    AcquireSRWLockExclusive(&g_r2.lock);
    i32 i = r2_find_locked(t.key);
    bool go = i >= 0 && r2_in_bucket(g_r2.shares[i]) && (g_r2.shares[i].paused != 0) != pause;
    if (go) share = g_r2.shares[i];
    if (i >= 0 && !go) g_r2.shares[i].moving = false;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!go) {
        r2_post(R2_EV_HISTORY, 0);
        return;
    }
    char mark[R2_KEY_MAX], resp[2048], why[256] = "";
    r2_paused_key(share.key, mark);
    bool ok;
    if (pause) {
        u32 status = r2_send(t.conf, "PUT", mark, "", R2Body{}, "text/plain", resp, sizeof resp);
        ok = r2_ok(status);
        if (!ok) r2_why(status, resp, t.conf, why, sizeof why);
    } else {
        ok = r2_delete_object(t.conf, mark);
        if (!ok) snprintf(why, sizeof why, "the mark beside the clip wasn't deleted");
    }
    if (ok && share.page_w && !r2_put_page(t.conf, share, pause))
        log_line("r2: couldn't rewrite the page of %s", t.key);

    AcquireSRWLockExclusive(&g_r2.lock);
    i = r2_find_locked(t.key);
    if (i >= 0) {
        R2Share &sh = g_r2.shares[i];
        sh.moving = false;
        if (ok) {
            sh.paused = pause ? t.pause : 0;
            if (t.pause == 2 || (!pause && t.pause == 1)) sh.pause_us = now_us();
        }
        r2_save_locked();
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (ok)
        log_line("r2: %s %s%s", pause ? "paused" : "resumed", t.key,
                 !pause ? "" : t.pause == 2 ? " (too many reads in a day)" : t.pause == 3 ? " (the month's reads)" : "");
    else {
        log_line("r2: couldn't %s %s: %s", pause ? "pause" : "resume", t.key, why);
        char text[300];
        snprintf(text, sizeof text, "Couldn't %s the link: %s", pause ? "pause" : "resume", why);
        event_post_text(EV_LOG, text);
    }
    r2_post(R2_EV_HISTORY, 0);
}

// Writes every preview page in the bucket again, in the accent as it is now: playing, or paused without the clip.
static void r2_run_repage(const R2Task &t)
{
    InterlockedExchange(&g_r2.repage_queued, 0); // a change from here on queues another run
    i32 done = 0, failed = 0;
    for (i32 i = 0; !g_r2.stop; i++) {
        R2Share s = {};
        AcquireSRWLockShared(&g_r2.lock);
        bool more = i < g_r2.count;
        bool go = more && r2_in_bucket(g_r2.shares[i]) && g_r2.shares[i].page_w && !g_r2.shares[i].moving;
        if (go) s = g_r2.shares[i];
        ReleaseSRWLockShared(&g_r2.lock);
        if (!more) break;
        if (!go) continue;
        if (r2_put_page(t.conf, s, s.paused != 0)) done++;
        else {
            failed++;
            log_line("r2: couldn't rewrite the page of %s", s.key);
        }
    }
    log_line("r2: %d page(s) rewritten in the accent %06x, %d failed", done, g_app.config.accent & 0xffffff, failed);
}

// Whether a share's page plays from the bucket and shows markers kept with its clip.
static bool r2_marks_live(const R2Share &s)
{
    return r2_in_bucket(s) && s.page_w && !s.paused && !s.moving && s.path[0];
}

// How the pages' data is made, as a SHA-256: the data for a made-up clip with a saved name, in the accent. It changes
// with a new Rekodr whose data differs, a new clip name template or a new accent.
static bool r2_pages_stamp(char out[65])
{
    char name[256], title[400], data[4096];
    save_name_expand(g_app.config.clip_names, "Game", 0, name, sizeof name);
    r2_page_title(name, "Game", 16, title, sizeof title);
    EmbedInput in = {name, "Game", 16, 0, 0, true, g_app.config.accent, false};
    EmbedCard card;
    embed_card(in, &card);
    R2PageParts p = {title, 1920, 1080, 1920, 1080, 1280, 720, "", 0, "", "", g_app.config.accent, ""};
    i32 n = r2_page_data(p, card, 1, 1, false, data, sizeof data);
    u8 h[32];
    bool ok = n > 0 && sha256(data, n, h);
    if (ok) hex_of(h, 32, out);
    return ok;
}

// At start: a sign-in is asked for (r2_wjob_ask) when the code deployed on the Worker is another than this copy's
// (r2_worker_mark) and no release from the feed stands in its place (worker_release_installed); and when the pages'
// data is made another way than it was last written (r2_pages_stamp, kept in
// <config_dir>\pages.txt beside the bucket's name), every page's data written again, once.
static void r2_run_worker(const R2Task &t)
{
    R2WorkerPart parts[2];
    char line[256];
    Path wfile = path_join(g_app.paths.config_dir, L"worker.txt");
    if (!worker_release_installed() && r2_worker_bundled(parts) &&
        r2_worker_line(t.conf, parts, 2, line, sizeof line) && !r2_file_holds(wfile, line))
        r2_wjob_ask(R2_WJ_APP);
    bool pages = false;
    AcquireSRWLockShared(&g_r2.lock);
    for (i32 i = 0; i < g_r2.count && !pages; i++) pages = r2_in_bucket(g_r2.shares[i]) && g_r2.shares[i].page_w;
    ReleaseSRWLockShared(&g_r2.lock);
    char stamp[65], want[256];
    if (!pages || !r2_pages_stamp(stamp)) return;
    snprintf(want, sizeof want, "%s/%s\t%s\n", t.conf.account, t.conf.bucket, stamp);
    Path file = path_join(g_app.paths.config_dir, L"pages.txt");
    if (r2_file_holds(file, want)) return;
    i32 done = 0, failed = 0;
    for (i32 i = 0; !g_r2.stop; i++) {
        static R2Share s;
        AcquireSRWLockShared(&g_r2.lock);
        bool more = i < g_r2.count;
        bool go = more && r2_in_bucket(g_r2.shares[i]) && g_r2.shares[i].page_w && !g_r2.shares[i].moving;
        if (go) s = g_r2.shares[i];
        ReleaseSRWLockShared(&g_r2.lock);
        if (!more) break;
        if (!go) continue;
        if (r2_put_page(t.conf, s, s.paused != 0)) done++;
        else failed++;
    }
    if (!failed && !g_r2.stop && !write_whole_file(file.s, want)) log_line("r2: couldn't write pages.txt");
    log_line("r2: %d page(s) written again as pages are now made, %d failed", done, failed);
}

// The Worker's changes waiting for a sign-in (g_r2.wjobs), made with its access token `bearer`: a new name (the
// address window says how it went), a release from the feed, the app's own Worker, and the count for the account's
// plan. Each one made is cleared; one that failed stays, and its toast says why and can sign in again.
static void r2_run_wjobs(const R2Task &t, const char *bearer)
{
    AcquireSRWLockShared(&g_r2.lock);
    u8 jobs = g_r2.wjobs;
    char name[64];
    str_set(name, g_r2.wname);
    ReleaseSRWLockShared(&g_r2.lock);
    u8 done = 0;
    char why[300] = "";
    if (jobs & R2_WJ_RENAME) {
        static R2Task a;
        a = {};
        a.conf = t.conf;
        str_set(a.token, bearer);
        str_set(a.key, name);
        r2_run_address(a);
        SecureZeroMemory(&a, sizeof a);
        done |= R2_WJ_RENAME;
    }
    if ((jobs & R2_WJ_RELEASE) && worker_release_install(bearer, why, sizeof why)) done |= R2_WJ_RELEASE;
    if ((jobs & R2_WJ_APP) && !why[0]) {
        R2WorkerPart parts[2];
        if (worker_release_installed()) done |= R2_WJ_APP;
        else if (!r2_worker_bundled(parts)) snprintf(why, sizeof why, APP_NAME " is missing the clip pages' Worker");
        else if (r2_worker_deploy(t.conf, bearer, parts, 2, false, why, sizeof why)) {
            r2_worker_mark(t.conf, parts, 2);
            log_line("r2: the clip pages' Worker updated");
            done |= R2_WJ_APP | R2_WJ_RECOUNT; // the deploy counts for the plan as it is
        }
    }
    if ((jobs & R2_WJ_RECOUNT) && !(done & R2_WJ_RECOUNT) && !why[0] &&
        r2_worker_recount(t.conf, bearer, why, sizeof why))
        done |= R2_WJ_RECOUNT;
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.wjobs &= (u8)~done;
    g_r2.wsigning = false;
    str_set(g_r2.wwhy, why);
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (why[0]) r2_post(R2_EV_WJOB, R2_WJE_FAILED);
    else if (done & (u8)~R2_WJ_RENAME) r2_post(R2_EV_WJOB, R2_WJE_DONE);
    else r2_post(R2_EV_STATUS, 0);
}

// A clip renamed: its file moved from `from` to `to` (the same path for a new display name), and `title` the name its
// links show. Every link made from it and every share of it still on its way take them, and the pages of those
// links are written again on the worker (r2_run_retitle). UI thread.
static void r2_retitle(const wchar_t *from, const wchar_t *to, const char *title)
{
    char was[1040], now[1040];
    wide_to_utf8(from, was, sizeof was);
    wide_to_utf8(to, now, sizeof now);
    bool pages = false;
    AcquireSRWLockExclusive(&g_r2.lock);
    for (i32 i = 0; i < COUNT(g_r2.work); i++) {
        R2Work &w = g_r2.work[i];
        if (!g_r2.jobs[i].id || _wcsicmp(w.src.s, from)) continue;
        str_set(w.title, title);
        wcsncpy(w.src.s, to, COUNT(w.src.s) - 1);
    }
    bool changed = false;
    for (i32 i = 0; i < g_r2.count; i++) {
        R2Share &s = g_r2.shares[i];
        if (!s.path[0] || _stricmp(s.path, was)) continue;
        str_set(s.path, now);
        if (strcmp(s.title, title)) str_set(s.title, title), changed = true;
        pages |= r2_in_bucket(s) && s.page_w;
    }
    if (changed || strcmp(was, now)) r2_save_locked();
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!changed || !pages) return;
    static R2Task t;
    t = {};
    t.kind = R2_T_RETITLE;
    wcsncpy(t.file.s, to, COUNT(t.file.s) - 1);
    if (r2_conf(&t.conf)) r2_queue(t);
    SecureZeroMemory(&t, sizeof t);
    r2_post(R2_EV_HISTORY, 0);
}

// The pages of the links made from the clip at t.file, written again with the name it has now (r2_retitle).
static void r2_run_retitle(const R2Task &t)
{
    char path[1040];
    wide_to_utf8(t.file.s, path, sizeof path);
    i32 done = 0, failed = 0;
    for (i32 i = 0; !g_r2.stop; i++) {
        static R2Share s;
        AcquireSRWLockShared(&g_r2.lock);
        bool more = i < g_r2.count;
        bool go = more && r2_in_bucket(g_r2.shares[i]) && g_r2.shares[i].page_w && !g_r2.shares[i].moving &&
                  !_stricmp(g_r2.shares[i].path, path);
        if (go) s = g_r2.shares[i];
        ReleaseSRWLockShared(&g_r2.lock);
        if (!more) break;
        if (!go) continue;
        if (r2_put_page(t.conf, s, s.paused != 0)) done++;
        else failed++;
    }
    log_line("r2: %d page(s) written again with a new name, %d failed", done, failed);
}

// Whether a share has a page in the bucket that can be written again with its game's emoji.
static bool r2_emoji_page(const R2Share &s) { return r2_in_bucket(s) && s.page_w && !s.moving && s.game[0]; }

// A game has another emoji than it had (GAMEDB_EMOJI): when a link of that game has a page in the bucket, the
// game's pages are queued to be written again. Main thread.
static void r2_emoji_changed(const char *game)
{
    GameInfo want, g;
    bool known = gamedb_for_art(game, &want), any = false;
    AcquireSRWLockShared(&g_r2.lock);
    for (i32 i = 0; i < g_r2.count && !any; i++) {
        const R2Share &s = g_r2.shares[i];
        any = r2_emoji_page(s) &&
              (!_stricmp(s.game, game) || (known && gamedb_for_art(s.game, &g) && !strcmp(g.id, want.id)));
    }
    ReleaseSRWLockShared(&g_r2.lock);
    if (!any) return;
    static R2Task t;
    t = {};
    t.kind = R2_T_REEMOJI;
    str_set(t.game, game);
    if (r2_conf(&t.conf)) r2_queue(t);
    SecureZeroMemory(&t, sizeof t);
}

// The pages of the links of the game t.game, written again: a page and its card take the game's emoji as it is
// when they are written (r2_put_page).
static void r2_run_reemoji(const R2Task &t)
{
    GameInfo want, g;
    bool known = gamedb_for_art(t.game, &want);
    i32 done = 0, failed = 0;
    for (i32 i = 0; !g_r2.stop; i++) {
        static R2Share s;
        AcquireSRWLockShared(&g_r2.lock);
        bool more = i < g_r2.count, go = more && r2_emoji_page(g_r2.shares[i]);
        if (go) s = g_r2.shares[i];
        ReleaseSRWLockShared(&g_r2.lock);
        if (!more) break;
        if (!go) continue;
        if (_stricmp(s.game, t.game) && !(known && gamedb_for_art(s.game, &g) && !strcmp(g.id, want.id))) continue;
        if (r2_put_page(t.conf, s, s.paused != 0)) done++;
        else failed++;
    }
    log_line("r2: %d page(s) of %s written again with its emoji, %d failed", done, t.game, failed);
}

// When a file was last written (0 = none), for telling when a clip's markers may have changed.
static u64 r2_file_stamp(const wchar_t *file)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(file, GetFileExInfoStandard, &a)) return 0;
    return ((u64)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
}

// Markers that came late or changed: for each live page whose clip, its layers file or markers.tsv was written
// since the last look (every page on the first), the clip's markers are read again (r2_probe_marks) and, when they
// differ from the page's, the page is written again with them. Only for a link of the whole clip: a cut or an
// edit plays in its own time, so its page keeps the markers it was made with.
static volatile LONG g_r2_remark_queued;
static void r2_run_remark(const R2Task &t)
{
    InterlockedExchange(&g_r2_remark_queued, 0);
    static struct { char key[R2_KEY_MAX]; u64 stamp; } seen[R2_MAX_SHARES];
    static i32 nseen;
    u64 marks_file = r2_file_stamp(path_join(g_app.paths.local_dir, L"markers.tsv").s);
    i32 rewritten = 0;
    for (i32 i = 0; !g_r2.stop; i++) {
        static R2Share s;
        AcquireSRWLockShared(&g_r2.lock);
        bool more = i < g_r2.count, go = more && r2_marks_live(g_r2.shares[i]);
        if (go) s = g_r2.shares[i];
        ReleaseSRWLockShared(&g_r2.lock);
        if (!more) break;
        if (!go) continue;
        Path src;
        utf8_to_wide(s.path, src.s, COUNT(src.s));
        u64 stamp = r2_file_stamp(src.s);
        if (!stamp) continue; // the clip is gone: its page stays as it is
        if (marks_file > stamp) stamp = marks_file;
        const Path &save_dir = g_app.config.save_dir;
        size_t root = wcslen(save_dir.s);
        if (root && !_wcsnicmp(src.s, save_dir.s, root)) {
            u64 l = r2_file_stamp(layers_video_path(save_dir, src).s);
            if (l > stamp) stamp = l;
        }
        i32 k = 0;
        while (k < nseen && strcmp(seen[k].key, s.key)) k++;
        if (k < nseen && seen[k].stamp == stamp) continue;
        if (k == nseen && nseen < COUNT(seen)) str_set(seen[nseen++].key, s.key);
        if (k < nseen) seen[k].stamp = stamp;
        MediaInfo m = {};
        char tagged[256];
        if (!lib_probe(src, &m, tagged, sizeof tagged) || fabs(m.duration - s.seconds) > 0.25)
            continue;
        static char marks[sizeof s.marks];
        r2_probe_marks(src, marks, sizeof marks);
        if (!strcmp(marks, s.marks)) continue;
        AcquireSRWLockExclusive(&g_r2.lock);
        i32 at = r2_find_locked(s.key);
        bool still = at >= 0 && r2_marks_live(g_r2.shares[at]);
        if (still) {
            str_set(g_r2.shares[at].marks, marks);
            s = g_r2.shares[at];
            r2_save_locked();
        }
        ReleaseSRWLockExclusive(&g_r2.lock);
        if (!still) continue;
        if (r2_put_page(t.conf, s, false)) rewritten++;
        else log_line("r2: couldn't write the markers to the page of %s", s.key);
    }
    if (rewritten) {
        log_line("r2: %d page(s) written again with their clip's markers", rewritten);
        r2_post(R2_EV_HISTORY, 0);
    }
}

// How long since the PC had a key press or mouse move, in seconds.
static i64 r2_idle_seconds()
{
    LASTINPUTINFO in = {sizeof in};
    return GetLastInputInfo(&in) ? (i64)(DWORD)(GetTickCount() - in.dwTime) / 1000 : 0;
}

// One Worker or marker run on the worker thread (r2_run_worker, r2_run_remark).
static void r2_queue_kind(R2TaskKind kind)
{
    static R2Task t;
    t = {};
    t.kind = kind;
    if (!r2_conf(&t.conf) || !r2_queue(t)) {
        if (kind == R2_T_REMARK) InterlockedExchange(&g_r2_remark_queued, 0);
    }
    SecureZeroMemory(&t, sizeof t);
}

// The loopback listener: waits for the browser to come back from Cloudflare's sign-in page, answers it with a
// page that says it can be closed, and queues the sign-in task with the code.
// The sign-in thread's word on how it's going: the setup's status, or for the Worker's changes (R2Task.wjobs) only
// a failure (r2_wjob_failed).
static void r2_signin_say(R2SetupState state, const char *fmt, ...)
{
    char text[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (!g_r2.signin.task.wjobs) r2_set_status(state, "%s", text);
    else if (state == R2_SETUP_FAILED) r2_wjob_failed(text);
}

static DWORD WINAPI r2_signin_thread(void *)
{
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(CF_OAUTH_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    BOOL excl = TRUE;
    if (ls != INVALID_SOCKET) setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&excl, sizeof excl);
    if (ls == INVALID_SOCKET || bind(ls, (sockaddr *)&a, sizeof a) || listen(ls, 4)) {
        r2_signin_say(R2_SETUP_FAILED, "Another program is using port %d: close it and sign in again", CF_OAUTH_PORT);
        if (ls != INVALID_SOCKET) closesocket(ls);
        WSACleanup();
        return 0;
    }
    // Opened here, not on the UI thread, so the waiting state shows at once
    CoInitializeEx(0, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    open_url(g_r2.signin.url);
    CoUninitialize();
    i64 start = now_us(), deadline = start + CF_SIGNIN_WAIT_US;
    bool hinted = false;
    while (!g_r2.signin.cancel && !g_r2.stop) {
        if (now_us() > deadline) {
            r2_signin_say(R2_SETUP_FAILED, "The sign-in took too long: try again");
            break;
        }
        // Cloudflare shows its own error page for a sign-in it refuses before asking (a private client), and the
        // browser never comes back
        if (!hinted && now_us() - start > CF_SIGNIN_HINT_US && r2_status().state == R2_SETUP_WAITING) {
            hinted = true;
            r2_signin_say(R2_SETUP_WAITING, "No answer yet: Cloudflare's page may show an error");
        }
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(ls, &fds);
        timeval tv = {0, 250000};
        if (select(0, &fds, 0, 0, &tv) <= 0) continue;
        SOCKET s = accept(ls, 0, 0);
        if (s == INVALID_SOCKET) continue;
        DWORD wait_ms = 5000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&wait_ms, sizeof wait_ms);
        static char req[8192];
        i32 have = 0;
        req[0] = 0;
        while (have < (i32)sizeof req - 1) {
            int got = recv(s, req + have, (int)sizeof req - 1 - have, 0);
            if (got <= 0) break;
            have += got;
            req[have] = 0;
            if (strstr(req, "\r\n\r\n")) break;
        }
        char code[1024], state[64];
        R2Callback cb = r2_callback_parse(req, code, sizeof code, state, sizeof state);
        bool ours = cb != R2_CB_OTHER && !strcmp(state, g_r2.signin.state);
        char out[2048];
        r2_done_page(ours ? cb : R2_CB_OTHER, code, out, sizeof out);
        send(s, out, (int)strlen(out), 0);
        shutdown(s, SD_SEND);
        closesocket(s);
        SecureZeroMemory(req, sizeof req);
        if (!ours) continue;
        if (cb == R2_CB_REFUSED) r2_signin_say(R2_SETUP_FAILED, "Cloudflare didn't sign in: %s", code);
        else if (cb == R2_CB_CANCELLED) r2_signin_say(R2_SETUP_FAILED, "The sign-in was cancelled");
        else {
            static R2Task t;
            t = g_r2.signin.task;
            str_set(t.code, code);
            r2_signin_say(R2_SETUP_BUSY, "Signing in...");
            if (!r2_queue(t)) r2_signin_say(R2_SETUP_FAILED, "Busy: try again in a moment");
            SecureZeroMemory(&t, sizeof t);
        }
        SecureZeroMemory(code, sizeof code);
        break;
    }
    closesocket(ls);
    WSACleanup();
    return 0;
}

// The tasks Rekodr starts by itself on the bucket: they wait while it needs a new sign-in (r2_lost). What the
// player starts (a link, a delete, a pause, a setup) runs and says why it fails.
static bool r2_background(R2TaskKind kind)
{
    return kind == R2_T_USAGE || kind == R2_T_CLEANUP || kind == R2_T_REPAGE || kind == R2_T_WORKER ||
           kind == R2_T_REMARK || kind == R2_T_RETITLE || kind == R2_T_REEMOJI || kind == R2_T_DISCORD;
}

static DWORD WINAPI r2_thread(void *)
{
    while (!g_r2.stop) {
        static R2Task t;
        bool have = false;
        AcquireSRWLockExclusive(&g_r2.lock);
        if (g_r2.task_count) {
            t = g_r2.tasks[0];
            g_r2.task_count--;
            memmove(g_r2.tasks, g_r2.tasks + 1, g_r2.task_count * sizeof g_r2.tasks[0]);
            have = true;
        }
        ReleaseSRWLockExclusive(&g_r2.lock);
        if (!have) {
            WaitForSingleObject(g_r2.wake, INFINITE);
            continue;
        }
        bool waits = r2_background(t.kind) && (r2_lost(t.conf.account, t.conf.bucket) || r2_removing());
        if (!waits) switch (t.kind) {
        case R2_T_PROBE: {
            MediaInfo m;
            char tagged[256];
            bool ok = lib_probe(t.file, &m, tagged, sizeof tagged);
            AcquireSRWLockExclusive(&g_r2.lock);
            g_r2.work[t.slot].info = m;
            g_r2.work[t.slot].has_info = ok;
            ReleaseSRWLockExclusive(&g_r2.lock);
            r2_post(R2_EV_PROBED, t.slot);
        } break;
        case R2_T_UPLOAD: r2_run_upload(t); break;
        case R2_T_UPLOADER: r2_run_uploader(t); break;
        case R2_T_DELETE: r2_run_delete(t); break;
        case R2_T_SETUP: {
            static char bearer[2048];
            if (r2_oauth_access(bearer, sizeof bearer)) r2_run_setup(t, bearer);
            else r2_set_status(R2_SETUP_FAILED, "Cloudflare ended the sign-in: sign in again");
            SecureZeroMemory(bearer, sizeof bearer);
            if (t.resume) r2_setup_end(false);
        } break;
        case R2_T_SIGNIN: r2_run_signin(t); break;
        case R2_T_USAGE: r2_run_usage(t); break;
        case R2_T_SIGNOUT:
            r2_key_drop_at(t.conf.public_url, t.conf.secret);
            r2_revoke(t.token, t.conf.access);
            break;
        case R2_T_PAUSE:
        case R2_T_RESUME: r2_run_move(t); break;
        case R2_T_CLEANUP: r2_run_cleanup(t); break;
        case R2_T_REPAGE: r2_run_repage(t); break;
        case R2_T_WORKER: r2_run_worker(t); break;
        case R2_T_REMARK: r2_run_remark(t); break;
        case R2_T_RETITLE: r2_run_retitle(t); break;
        case R2_T_REEMOJI: r2_run_reemoji(t); break;
        case R2_T_REMOVE: r2_run_remove(t); break;
        case R2_T_R2CHECK: r2_run_r2_check(t); break;
        case R2_T_WARM: r2_run_warm(t); break;
        case R2_T_DISCORD: r2_run_discord(t); break;
        case R2_T_KEYS: r2_run_keys(t); break;
        }
        SecureZeroMemory(t.conf.secret, sizeof t.conf.secret);
        SecureZeroMemory(t.token, sizeof t.token);
        SecureZeroMemory(t.code, sizeof t.code);
    }
    // Quitting: the sign-outs still queued are revoked here, with short timeouts, while r2_stop waits for them.
    g_r2_quick = true;
    for (i32 i = 0;; i++) {
        static R2Task t;
        AcquireSRWLockExclusive(&g_r2.lock);
        bool have = i < g_r2.task_count;
        if (have) t = g_r2.tasks[i];
        ReleaseSRWLockExclusive(&g_r2.lock);
        if (!have) break;
        if (t.kind == R2_T_SIGNOUT) {
            r2_key_drop_at(t.conf.public_url, t.conf.secret);
            r2_revoke(t.token, t.conf.access);
        }
        SecureZeroMemory(&t, sizeof t);
    }
    g_r2_quick = false;
    return 0;
}

static bool r2_queue(const R2Task &t)
{
    if (!g_r2.thread) {
        g_r2.wake = CreateEventW(0, FALSE, FALSE, 0);
        g_r2.thread = thread_start(r2_thread, 0);
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    bool ok = g_r2.task_count < COUNT(g_r2.tasks);
    if (ok) g_r2.tasks[g_r2.task_count++] = t;
    ReleaseSRWLockExclusive(&g_r2.lock);
    SetEvent(g_r2.wake);
    return ok;
}

// The Space bar: the bucket's links oldest first, with goes[i] = 1 for those cleared to fit `limit` with
// `incoming` more bytes (r2_evict_plan). Returns how many.
static i32 r2_evict_preview(i64 limit, i64 incoming, u8 *goes, R2Share *out, i32 max)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 n = r2_evict_plan(g_r2.shares, g_r2.count, limit, incoming, r2_untracked_locked(g_r2.bucket_bytes), goes,
                          out, max);
    ReleaseSRWLockExclusive(&g_r2.lock);
    return n;
}

// What the bucket holds that no link counts, from its last listing (0 before one).
static i64 r2_untracked_bytes()
{
    AcquireSRWLockShared(&g_r2.lock);
    i64 n = r2_untracked_locked(g_r2.bucket_bytes);
    ReleaseSRWLockShared(&g_r2.lock);
    return n;
}

static void r2_queue_cleanup()
{
    if (!r2_ready()) return;
    static R2Task t;
    t = {};
    t.kind = R2_T_CLEANUP;
    if (r2_conf(&t.conf)) r2_queue(t);
    SecureZeroMemory(&t, sizeof t);
}

// The accent changed: the bucket's preview pages are written again in it on the worker (r2_run_repage). One run
// waits at a time, and it reads the accent as it goes.
static void r2_repage_all()
{
    if (!r2_ready() || InterlockedCompareExchange(&g_r2.repage_queued, 1, 0)) return;
    static R2Task t;
    t = {};
    t.kind = R2_T_REPAGE;
    if (!r2_conf(&t.conf) || !r2_queue(t)) InterlockedExchange(&g_r2.repage_queued, 0);
    SecureZeroMemory(&t, sizeof t);
}

// Stops the worker. A sign-out still waiting runs here, so quitting right after one still deletes the key at
// Cloudflare.
static void r2_stop()
{
    if (!g_r2.thread) return;
    InterlockedExchange(&g_r2.stop, 1);
    SetEvent(g_r2.wake);
    // The thread ends its task, then revokes the sign-outs still queued (r2_thread). Past 10 s Rekodr quits anyway.
    if (WaitForSingleObject(g_r2.thread, 10000) != WAIT_OBJECT_0) return;
    SecureZeroMemory(g_r2.tasks, sizeof g_r2.tasks);
    g_r2.task_count = 0;
}
