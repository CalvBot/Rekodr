// Links: a clip shared as a plain https link that Discord plays in place. Where it goes:
//   R2          the player's own Cloudflare R2 bucket, kept private, as rekodr/<random folder>/clip.mp4, so a link
//               names no player, game or date and can't be guessed. Links are on the player's own Worker
//               (clips/worker.js, put on their account at sign-in as "rekodr" on their workers.dev address): it
//               builds each clip's page from the clip's data (page.json) and streams its files from the bucket.
//   uploaders   without a bucket, one of the player's own upload servers that's on (ShareX .sxcu files,
//               link_uploaders), or one picked in Share's menu.
//
// A share runs in three steps:
//   preparing  save_link (save.cpp) makes an H.264 copy with the Mix only, played from the start while it loads
//   uploading  the copy goes to the bucket through the clip pages' Worker, with the upload key, in parts when
//              large, or to an uploader as its .sxcu says; the copy is deleted after
//   cleanup    R2 only: while the bucket holds more than the player's limit (its real total, everything in it,
//              listed before and after each upload), the oldest clips are deleted from it; their
//              history entries stay, marked removed, and can be shared again under the same name. Unfinished
//              uploads in parts are aborted (r2_abort_stale, and the bucket's lifecycle rule after a day).
//
// The account, the token's id, the bucket and the Worker's address are in settings.txt; the
// tokens only in Windows' Credential Manager. Setup takes a sign-in with Cloudflare.
// History is <config_dir>\shares.tsv. Network work runs on one worker thread; the main thread owns the jobs'
// steps and is told by EV_R2. Nothing here touches the clipboard: the UI copies the link.
//
// This file has the types, prices and limits, names and links; the rest is in r2\, included after it in this
// order: pages.cpp (the preview pages and Discord's card), s3.cpp (the keys, request signing and the bucket's
// requests), history.cpp (shares.tsv), jobs.cpp (the worker thread's link jobs), uploaders.cpp (ShareX
// uploaders), cloudflare.cpp (Cloudflare's API, the sign-in and the clip pages' Worker), account.cpp (setup,
// sign-in), remove.cpp (removing Rekodr from Cloudflare), tasks.cpp (the worker thread, its queue and its other
// tasks) and mainthread.cpp (the main thread's side).

#include <winsock2.h>
#include "fonts/onest_latin.h"
#pragma comment(lib, "ws2_32.lib")
#include <windns.h>
#pragma comment(lib, "dnsapi.lib")

static void open_url(const char *url); // setup.cpp
static void evi_key_of_marker(const char *detail, char *out, i32 cap); // evicons.cpp
static i32 evi_svg(const char *key, char *out, i32 cap);                // evicons.cpp
static bool evi_key_at(i32 i, char *out, i32 cap);                    // evicons.cpp
static void lib_shown_name(const char *name, bool session, char *out, i32 cap); // library.cpp
static bool marker_detail_get(const char *d, const char *key, char *out, i32 cap); // markers.cpp
static void r2_resume(const char *key);
static void r2_auto_pause();
struct R2Usage;
static R2Usage r2_usage();

enum R2State : u8 { R2_QUEUED, R2_PREPARING, R2_UPLOADING, R2_DONE, R2_FAILED };
// R2_SETUP_NO_TOKEN_SCOPE: signed in, but without API Tokens Write; the text says to turn it on and sign in again.
// R2_SETUP_LOST: Cloudflare turned the bucket's key away, or the bucket is gone (r2_lose): sign in again.
// R2_SETUP_R2_OFF: the account hasn't turned R2 on; while setup's Sharing page shows it (r2_off_watch), R2 is checked
// every few seconds and the same sign-in carries on once it's on.
enum R2SetupState : u8 {
    R2_SETUP_IDLE,
    R2_SETUP_WAITING,
    R2_SETUP_BUSY,
    R2_SETUP_OK,
    R2_SETUP_FAILED,
    R2_SETUP_NO_TOKEN_SCOPE,
    R2_SETUP_LOST,
    R2_SETUP_R2_OFF,
    R2_SETUP_STARTING // set up, but the Worker's new address doesn't answer yet: it's tried again (r2_warm_poll)
};

enum { R2_MAX_SHARES = 1024, R2_KEY_MAX = 48 };

struct R2Job {
    u32     id; // 0 = no such job
    R2State state;
    f32     progress; // 0..1 within the current step
    char    url[512]; // once done, or once `early`
    bool    early;    // the link went out before the clip was up (r2_upload_first): url holds it, UPLOADING still
    char    error[256];
    char    key[R2_KEY_MAX]; // the share it made (its history entry), "" when it gave an old link back
    char    undo[512];       // a custom uploader's DeletionURL for what it made, "" = none
};

// The setup's state: waiting for the browser's sign-in, busy with a step, or how it ended
struct R2Status {
    R2SetupState state;
    char         text[256]; // ready to show
    char         who[128];  // the Cloudflare account's name, once known
    char         account[40]; // the Cloudflare account's id, once known
    bool         r2_on;       // a sign-in's setup got past the bucket, so R2 is on: setup's Sharing page moves on
    char         fix[160];    // FAILED: the Cloudflare dashboard page that fixes it, "" for none
};

struct R2Share {
    char key[R2_KEY_MAX]; // R2: object name in the bucket, "rekodr/<16 random letters and digits>/clip.mp4"
                          // (with a preview page, the page is "rekodr/<id>" and its picture
                          // "rekodr/<id>/thumb.jpg");
                          // a custom uploader: "<its name>/<16 random>"
    char url[512];    // the link as given out
    char title[256];
    char game[64];
    char path[1040];  // the file it was made from (UTF-8), for sharing it again
    i64  bytes;       // size in the bucket
    i64  uploaded_us;
    bool removed;     // deleted from the bucket to make room; the entry stays so it can be shared again
    bool lost;        // R2: the clip didn't finish uploading after its small copy (r2_upload_rest): the page plays
                      // the small copy and says so
    i32  version;     // 1, then one more each time it's shared again; links past the first end in ?v=<version>
    u64  lib_key;     // the library item it was made from, 0 for an editor render
    LinkHost host;
    u8   paused;      // R2: 0 plays, 1 paused by hand, 2 too many reads in a day (r2_read_rate), 3 the account
                      // near its month's reads (r2_read_cap)
    i64  pause_us;    // when it was paused for its reads, or resumed by hand (UTC us); 0 = never
    i32  page_w, page_h; // R2 with a preview page (share_link_page): the video's size; 0 = the link is the .mp4
    i8   social;      // what chat apps' cards play: 1 a small copy, "<the file's folder>/social.mp4" (r2_social_key);
                      // 0 the clip itself; -1 nothing, the clip is too long for a small copy and cards show the picture
    i32  social_w, social_h; // the small copy's size
    f32  seconds;     // how long the clip plays, for the page's title
    f32  preview;     // the small copy is the clip's first this many seconds (save_social_copy), 0 = all of it
    i64  expires_us;  // R2: when the link ends and cleanup deletes it from the bucket; 0 = never
    char marks[1024]; // the clip's markers for its page: r2_mark_entry each, split by R2_MARK_SEP (r2_probe_marks)
    // Not kept in the history:
    bool coming;      // the clip is still uploading (r2_upload_first): its page plays the small copy
    bool moving;      // a pause or resume is running
    i64  plays_today, plays_month, plays_24h; // GET requests for the file (local day, this month, the last 24
                                              // hours), -1 until fetched
    i64  views_month; // GET requests for the link's page this month: one per visit; -1 until fetched or with no page
};

struct R2Usage {
    i64 used_bytes, limit_bytes; // what the links take up (the history), and the cap (r2_space)
    i64 other_bytes;             // what the account's other buckets hold, -1 when not known
    f64 cost_per_gb_month, free_gb;
    i64 bucket_bytes;            // Cloudflare's count of what the bucket holds, -1 until fetched
    i64 class_a, class_b;        // requests to the bucket this month (UTC), -1 until fetched
    i64 usage_us;                // when those were fetched, 0 = never
    f64 month_cost;              // dollars this month at this rate, past the free allowances
    i64 account_reads;           // Class B requests to every bucket of the account this month, -1 until fetched
    bool capped;                 // those are near r2_read_cap or past today's share of it: R2 links are paused
    bool today;                  // by today's share (r2_day_allowed): until 00:00 UTC, not the month's end
    bool charged;                // Billable Usage shows R2 charges of R2_CHARGE_STOP or more: R2 links are stopped
    i64 worker_requests;         // requests to Rekodr's Worker this UTC day, -1 until fetched
    bool workers_paid;           // the account has Workers Paid: Workers' requests past its allowance are billed
};

// What Cloudflare's analytics say about the bucket, the account's reads and storage (account_bytes, every bucket's),
// and the requests this UTC day to every Worker of the account and to Rekodr's (-1 when the answer didn't have them)
struct R2Fetched {
    i64 bytes, class_a, class_b, account_reads, account_writes, account_bytes;
    i64 worker_requests, rekodr_requests;
};

// Cloudflare's R2 prices: storage per GB-month, and per million Class A (writes, lists) and Class B (reads)
// requests, each with a free amount a month
static const f64 R2_FREE_GB = 10;
static const f64 R2_FREE_A = 1e6, R2_PRICE_A = 4.50, R2_FREE_B = 1e7, R2_PRICE_B = 0.36;
static const i64 R2_USAGE_EVERY_US = 900ll * 1000000;   // how often the analytics are asked
static const i64 R2_USAGE_STALE_US = 3ll * 3600 * 1000000; // analytics older than this are as good as none

// Whether the analytics read at `usage_us` (0 = never) still say how the month's reads stand at `now`.
static bool r2_usage_fresh(i64 usage_us, i64 now) { return usage_us && now - usage_us <= R2_USAGE_STALE_US; }

// Cloudflare's Billable Usage is read once a day (it trails by a day or two); a read older than 3 days, or none, is
// as good as none.
static const i64 R2_BILLING_EVERY_US = 24ll * 3600 * 1000000;
static const i64 R2_BILLING_STALE_US = 3 * R2_BILLING_EVERY_US;
static bool r2_billing_fresh(i64 billing_us, i64 now) { return billing_us && now - billing_us <= R2_BILLING_STALE_US; }
static const i64 R2_GB = 1000000000;
static const i64 R2_PART = 64ll << 20;       // multipart part size
static const i64 R2_SINGLE_MAX = 64ll << 20;  // larger files go up in parts (the Worker takes 96 MB at most)

enum R2EventKind : u8 { R2_EV_PROBED, R2_EV_JOB, R2_EV_STATUS, R2_EV_SETUP, R2_EV_HISTORY, R2_EV_USAGE,
                         R2_EV_REMOVED, R2_EV_ADDRESS, R2_EV_QUIET, R2_EV_WJOB,
                         R2_EV_SIGNIN };
// R2_EV_SIGNIN: the join sign-in found no Worker to join; a full sign-in follows (id: its budget alert)
// R2_EV_QUIET's id: what a background setup did; NAME_TAKEN, the name picked in setup was taken and another was used
enum { R2_QUIET_START, R2_QUIET_DONE, R2_QUIET_FAILED, R2_QUIET_NAME_REFUSED };

// Changes to the clip pages' Worker wait for a sign-in: Rekodr's own token can't deploy a Worker or rename the
// account's address, as a token that could would be able to write the bucket through a Worker of its own. Each
// change waiting is a bit in g_r2.wjobs (r2_wjob_ask), and the app asks for the sign-in at once, with why (a toast
// and a chip in the top bar, R2_EV_WJOB). That sign-in makes these changes with its access token and revokes it
// (r2_run_wjobs). APP: the app's own Worker over a different one; RELEASE: a release from the feed
// (workerupd.cpp); RECOUNT: the Worker again for the account's plan (r2_count_deployed); RENAME: the address to
// g_r2.wname.
enum : u8 { R2_WJ_APP = 1, R2_WJ_RELEASE = 2, R2_WJ_RECOUNT = 4, R2_WJ_RENAME = 8 };
// R2_EV_WJOB's id: a change waits for the sign-in, or the sign-in's changes were made or failed (g_r2.wwhy)
enum { R2_WJE_ASKED, R2_WJE_DONE, R2_WJE_FAILED };

// What a network task needs of the settings, copied when the task is queued.
// A PC whose upload key the clip pages' Worker holds (GET /_keys): its key's id, its name, the UTC day its key was
// last used, and whether it is this PC
struct R2Pc {
    char id[17], name[65], used[11];
    bool me;
};
enum { R2_PCS_MAX = 16 };

struct R2Conf {
    char account[40], access[72], secret[96], bucket[64], public_url[256]; // public_url: the Worker's address
};

enum R2TaskKind : u8 { R2_T_PROBE, R2_T_UPLOAD, R2_T_UPLOADER, R2_T_DELETE, R2_T_SETUP, R2_T_SIGNIN, R2_T_USAGE,
                        R2_T_SIGNOUT, R2_T_PAUSE, R2_T_RESUME, R2_T_CLEANUP, R2_T_REPAGE,
                        R2_T_WORKER, R2_T_REMARK, R2_T_RETITLE, R2_T_REEMOJI, R2_T_REMOVE, R2_T_ADDRESS,
                        R2_T_R2CHECK, R2_T_WARM, R2_T_DISCORD, R2_T_KEYS };

struct R2Task {
    R2TaskKind kind;
    i32        slot;    // the job's slot (probe, upload, uploader)
    char       key[R2_KEY_MAX]; // delete: the share; upload: the name to reuse ("" = a new one); address: the
                                // account's new workers.dev subdomain
    char       replace[R2_KEY_MAX]; // upload, uploader: the history entry this share takes the place of
    char       hosts[256]; // uploader: the uploader Share chose, by name
    Path       file;    // probe: the file; upload: the copy to send (deleted after); remove: where clips are saved
    R2Conf     conf;
    bool       oauth;   // setup, usage: signed in with Cloudflare
    bool       alert;   // sign-in: set the account's budget alert (r2_budget_alert)
    bool       reinstall; // sign-in, setup: put the Worker up again (Reinstall Worker, r2_reinstall_clear)
    bool       join;    // sign-in: the narrow one, Account Settings Read alone (r2_join_signin)
    bool       resume;  // setup, R2 check: carries on a sign-in that stopped at R2_SETUP_R2_OFF (r2_off_check)
    bool       quiet;   // R2 check: the one at start or on opening Options (r2_quiet_check), which says only what
                        // it set up
    char       token[1024]; // setup, sign-in, usage: the bucket's own API token;
                            // sign-out: the sign-in's refresh token
    char       code[1024];  // sign-in: the code the browser brought back
    char       verifier[64]; // sign-in: PKCE's verifier
    u8         pause;   // pause: 1 by hand, 2 past the day's plays; resume: 1 by hand
    bool       page;    // upload: with a preview page (share_link_page)
    char       undo[512]; // delete: a custom uploader's DeletionURL, fetched first
    Path       social;  // upload with a page: the small copy to send beside the file (deleted after), "" = none
    i32        social_h; // upload: the small copy's height bound, 0 none needed, -1 none made
    f32        seconds; // upload: how long the clip plays
    f32        preview; // upload: the small copy is the clip's first this many seconds, 0 = all of it
    i32        hours;   // upload: how long the link lasts (share_link_hours), 0 = forever
    bool       keep;    // upload: puts a new cut in the playing link `key` in place; the link and its time stay
    u8         part;    // upload: 1 the small copy and the page first (r2_upload_first), 2 then the clip into that
                        // link (r2_upload_rest; no `file` when its copy failed); 0 all at once
    i64        coming;  // upload part 1: the bytes the clip will take, for the room
    char       error[256]; // upload part 2 with no `file`: why the clip's copy wasn't made
    char       game[128]; // emoji: the game whose emoji changed, by name
    u8         wjobs;   // sign-in: the Worker changes it's for (R2_WJ_*); 0 a setup's sign-in
};

// The clip links' address after a sign-in: rekodr.<subdomain>.workers.dev, which the player may rename
// (r2_address_change). The subdomain is the whole account's, and Cloudflare may have made it from their email.
enum R2AddrState : u8 { R2_ADDR_IDLE, R2_ADDR_SAVING, R2_ADDR_FAILED };
struct R2Address {
    bool        ask;    // a sign-in's setup just finished: the address window shows
    R2AddrState state;
    char        sub[64]; // the account's workers.dev subdomain, "" not known
    i32         others; // the account's other Workers, whose addresses move with it; -1 not known
    i32         links;  // links in the bucket, which a new name stops (r2_address fills it)
    char        why[160]; // failed: what went wrong, for the player
    bool        retry;    // and trying again may work (it wasn't a taken name)
    bool        change;   // opened from Options' Change link name: it can be cancelled and says what a new name breaks
    bool        pick;     // opened by setup's Sharing page; its sign-in's setup waits for the name (r2_worker_setup)
    char        want[64]; // the name picked there, for the setup to give the account; "" none yet
    bool        picked;   // and setup's page is to move on (r2_address_picked)
    bool        dropped;  // setup's name window was cancelled: its setup stops at the name (r2_address_drop)
};

// Removing Rekodr from Cloudflare (r2_remove): its steps in order, and where it is.
// The files go before the Worker: they're deleted through it.
enum R2RemoveStep : u8 { R2_RM_SAVE, R2_RM_FILES, R2_RM_WORKER, R2_RM_BUCKET, R2_RM_ALERT, R2_RM_KEYS, R2_RM_STEPS };
enum R2RemoveState : u8 { R2_RM_NONE, R2_RM_RUNNING, R2_RM_STOPPED, R2_RM_DONE };
struct R2Removal {
    R2RemoveState state;
    u8   step;        // the step running, or stopped at
    i32  done, total; // the step's files so far, 0 of 0 when it counts none
    char why[256];    // stopped: what went wrong
    char left[512];   // done: what stayed on the account, a line each ("" for nothing)
};

// One link job's own data (main thread, except `info`, which the probe fills under the lock).
struct R2Work {
    u32        save;  // the save_link job while preparing
    Path       src;
    MediaInfo  info;
    bool       has_info;
    EditRecord edit;
    char       title[256], game[64];
    u64        lib_key;
    char       reuse[R2_KEY_MAX]; // the removed share it brings back
    char       hosts[64]; // where the link goes by Share's rule: "r2" or an uploader's name
    i64        aim, limit; // the copy's size, as save_link takes them
    u8         phase;      // 1 the copy's save, a small copy to come after; 2 the small copy's save; 0 the one save;
                           // 3 a buffer copy's small copy's save (r2_share_copy), its full copy's (full_save) after;
                           // 4 that full copy's save, the link out already (R2Task.part)
    u32        full_save;  // phase 3: the full copy's save
    char       key[R2_KEY_MAX]; // phase 4: the link the small copy went up as (r2_upload_first)
    i64        out_us;     // phase 4: when that link went out
    Path       full;       // while the small copy is made: the copy, made already
    i32        social_h;   // the small copy's height (r2_social_height)
    f64        preview;    // the small copy's preview length (save_social_copy), 0 = the whole clip
    i32        hours;      // how long the link lasts (share_link_hours), 0 = forever
    bool       keep;       // `reuse` is a playing link that gets this cut in place (r2_share_file's `update`)
};

static struct {
    SRWLOCK lock;
    R2Share shares[R2_MAX_SHARES]; // oldest first
    i32     count;
    bool    loaded;
    u32     gen;
    R2Job   jobs[16];
    R2Work  work[16];
    LONG    cancel[16]; // per job slot (under the lock): r2_cancel asked it to stop
    u32     next_id;
    R2Status status;
    R2Conf   found;      // what the setup found (account, token id as access key, bucket, public address)
    R2Fetched fetched;
    i64      usage_us;   // when `fetched` came, 0 = never
    i64      usage_asked_us;
    f64      read_rate;  // the account's reads a second between the last two analytics reads, 0 unknown
    i32      budget_day; // the UTC day (r2_utc_day) reads_start and writes_start are for, 0 none
    i64      reads_start, writes_start; // the account's reads and writes this month at the day's first usage read
    i64      billing_us; // when Billable Usage was last read, 0 = never
    bool     charged;    // it showed R2 charges of R2_CHARGE_STOP or more
    bool     ia;         // the bucket stores or moves files as Infrequent Access (r2_bucket_ia): links stop
    bool     workers_paid; // the subscriptions read with it show Workers Paid (r2_parse_workers_paid)
    i8       has_token; // 0 unknown, 1 yes, -1 no
    i8       has_key;   // the same for this PC's upload key
    i8       signed_in; // the same for the sign-in's refresh token
    char     lost[120];  // "<account>/<bucket>\n" that needs a new sign-in (r2_lose), "" none
    bool     lost_read;  // `lost` has been read from signin.txt
    char     access[2048]; // worker: the sign-in's access token, until access_until_us
    char     key_old[65];  // worker: setup's SHA-256 of this PC's upload key before, which its join drops
    R2Pc     pcs[R2_PCS_MAX]; // the PCs sharing (r2_run_keys), pc_count of them
    i32      pc_count;
    i8       pcs_state;    // 0 not read, 1 reading, 2 read, -1 couldn't be read
    i64      access_until_us;
    bool     cleanup_waiting; // a cleanup found the space unknown (r2_may_clear_locked): it runs after the next usage
    i64      bucket_bytes; // everything in the bucket when last listed, 0 before
    struct {
        HANDLE        thread; // listens on CF_OAUTH_PORT for the browser
        volatile LONG cancel;
        char          state[48];
        char          url[1024]; // Cloudflare's sign-in page, opened by the thread once it listens
        R2Task        task; // the sign-in task, the code still to come
    } signin;
    R2Task  tasks[32];
    i32     task_count;
    HANDLE  thread, wake;
    volatile LONG stop;
    volatile LONG repage_queued; // an R2_T_REPAGE is waiting (r2_repage_all)
    R2Removal removal;
    bool      removal_read; // removal has been read from removing.txt (r2_removal_load_locked)
    R2Address address;
    u8        wjobs;        // the Worker changes waiting for a sign-in (R2_WJ_*)
    bool      wsigning;     // a sign-in for them is waiting on the browser or running
    char      wwhy[200];    // why the last one failed, "" when it didn't
    char      wname[64];    // R2_WJ_RENAME: the new subdomain
    bool      r2_off_alert; // R2_SETUP_R2_OFF: the sign-in's alerts choice, for r2_off_check
    bool      background;   // setup's Sharing page moved on: the running setup ends in toasts (r2_setup_end)
    bool      retry;        // FAILED at the Worker: the quiet check sets up once more (r2_quiet_check)
    struct {
        i64 next_us, until_us; // STARTING: the next check, and when the checks stop until Options opens
        i32 wait_s;            // the last wait, twice the one before
        bool running;          // a check is queued or running (R2_T_WARM)
    } warm;
    // Links just made, whose Discord fetches the Worker notes (clips/worker.js, noteDiscord): read back and logged
    // by R2_T_DISCORD once R2_DISCORD_AFTER_S past the upload's end
    struct {
        char key[R2_KEY_MAX];
        i64  out_us, end_us; // when the link went out, and when its upload ended
    } discord[8];
    i32 discord_count;
} g_r2;

// A test copy's stand-in Cloudflare (r2_off_fake_on) is on: what its setups make stays in memory, so nothing it makes
// up (a key, an account, a Worker) is kept in the home or Windows' credentials for a later start to use.
static bool g_r2_stub;

// ---------------------------------------------------------------------------------------------------------------
// Prices and limits

// The free storage is the account's, shared with its other buckets. What Rekodr may store, in bytes, never paid
// space: 9.9 of the free 10 GB while the account's other buckets hold nothing, else 9.5 GB less what they hold
// (`others`, bytes), the spare 0.5 GB for their growth the analytics haven't shown yet. GB is 10^9 bytes here, the
// smaller reading of Cloudflare's GB. R2 bills the month's average of each day's peak, so the bucket never goes over
// even for a moment: before each upload the whole bucket is listed for its real size and the oldest links are
// deleted, and the deletes confirmed by listing again, until the new file, its small copy, page and picture fit (a
// link shared again counts its old file too, which stays until the new one is up). The 0.1 GB left covers the
// objects' metadata, which listing doesn't show (at most 8 KB each), and a bucket made since the analytics were read.
// While the account's total isn't known (`others` < 0) shares are sized for 2 GB, but nothing uploads
// (r2_run_upload).
static const f64 R2_CAP_ALONE_GB = 9.9, R2_CAP_SHARED_GB = 9.5, R2_UNREAD_GB = 2;
static i64 r2_space(i64 others)
{
    if (others < 0) return (i64)(R2_UNREAD_GB * (f64)R2_GB);
    if (others == 0) return (i64)(R2_CAP_ALONE_GB * (f64)R2_GB);
    i64 room = (i64)(R2_CAP_SHARED_GB * (f64)R2_GB) - others;
    return room > 0 ? room : 0;
}

// Whether `incoming` more bytes fit `cap` in a bucket that lists `listed` bytes (-1: couldn't be listed).
static bool r2_fits(i64 listed, i64 incoming, i64 cap) { return listed >= 0 && listed + incoming <= cap; }

// What the account's other buckets hold, from the last usage answer; -1 when not known.
static i64 r2_others_locked()
{
    if (!g_r2.usage_us || g_r2.fetched.account_bytes < 0) return -1;
    i64 n = g_r2.fetched.account_bytes - g_r2.fetched.bytes;
    return n > 0 ? n : 0;
}

// Whether the space is known: links may be removed to fit it, and uploads go. Never for the 2 GB that stands in
// while it isn't.
static bool r2_may_clear(i64 others) { return others >= 0; }

// Room kept for a preview page and its picture while a link's room is made; the entry counts what they really take.
static const i64 R2_PAGE_ROOM = 1 << 20;

// Storage per GB-month in a given year: $0.0185 from 1 January 2027, $0.015 before
static f64 r2_price_gb_in(int year) { return year >= 2027 ? 0.0185 : 0.015; }
static f64 r2_price_gb()
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    return r2_price_gb_in(t.wYear);
}

static f64 r2_cost_for(i64 bytes)
{
    f64 gb = (f64)bytes / (f64)R2_GB - R2_FREE_GB;
    return gb > 0 ? gb * r2_price_gb() : 0;
}

// Why the bucket can't take a link now: its keys can't be read, Cloudflare's billing shows R2 charges of a cent or
// more (`charged`) or hasn't been read (`billed`, r2_billing_fresh), the bucket stores or moves files as Infrequent
// Access (`ia`, r2_bucket_ia), the month's reads aren't known (`fresh`, r2_usage_fresh), its account is near them
// (r2_read_cap) or near the month's free writes (`writes`, r2_writes_capped), past today's share of either (`today`,
// r2_day_allowed), or Cloudflare turned the key away or the bucket is gone (`lost`, r2_lose). 0 when it can. Such a
// link fails with the reason; it never goes to an uploader instead.
static const char R2_SIGN_IN_AGAIN[] = "Sign in to Cloudflare again in Options: Rekodr's key or bucket stopped working";
static const char R2_IA_STOP[] =
    "Links are stopped: your bucket stores or moves files as Infrequent Access, which has no free tier. Change that "
    "in Cloudflare";
// The Worker API this app speaks, sent as Rekodr-Api on every call to the clip pages' Worker; a Worker past it
// answers 426, and sharing says R2_UPDATE.
static const i32 R2_API = 1;
static const char R2_UPDATE[] = "Update " APP_NAME " to keep sharing";
static const char R2_DAY_SHARE[] =
    "Sharing paused until 00:00 UTC to stay inside Cloudflare's free monthly allowance";
static const char *r2_refuses(bool keys, bool capped, bool fresh, bool billed, bool charged, bool lost = false,
                              bool ia = false, bool writes = false, bool today = false)
{
    if (!keys) return "Your Cloudflare keys can't be read: set up again in Options";
    if (lost) return R2_SIGN_IN_AGAIN;
    if (charged) return "Links are stopped: Cloudflare shows R2 charges of $0.01 or more in the last 31 days. See Billing";
    if (ia) return R2_IA_STOP;
    if (!billed) return "Links wait until Rekodr has read your Cloudflare billing: if this stays, set up again in Options";
    if (!fresh) return "Links wait until Rekodr has read your Cloudflare usage: try again in a minute";
    if (capped) return "Links wait until the 1st: your Cloudflare account has nearly used the month's free reads";
    if (writes) return "Links wait until the 1st: your Cloudflare account has nearly used the month's free writes";
    if (today) return R2_DAY_SHARE;
    return 0;
}

// In the bucket now: an R2 share that cleanup hasn't removed.
static bool r2_in_bucket(const R2Share &s) { return s.host == HOST_R2 && !s.removed; }

// Whether an R2 link has reached its end (expires_us) at `now`.
static bool r2_expired(const R2Share &s, i64 now) { return s.host == HOST_R2 && s.expires_us && now >= s.expires_us; }

// The link still plays: not removed, paused or expired. Rekodr can't see what an uploader keeps, so an uploader link
// counts as playing only for share_keep_days after it went up.
static bool r2_share_live(const R2Share &s, i64 now)
{
    if (s.removed || s.paused || r2_expired(s, now)) return false;
    return s.host == HOST_R2 || now - s.uploaded_us < (i64)(g_app.config.share_keep_days * 86400.0 * 1e6);
}
static bool r2_share_live(const R2Share &s) { return r2_share_live(s, now_us()); }

// The PC's local day a time falls on (days since 1601), for "the same day"; -1 for none.
static i64 r2_day(i64 us)
{
    if (!us) return -1;
    SYSTEMTIME t = local_time(us);
    t.wHour = t.wMinute = t.wSecond = t.wMilliseconds = 0;
    FILETIME ft;
    if (!SystemTimeToFileTime(&t, &ft)) return -1;
    return (i64)((((u64)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 864000000000ull);
}

// Whether the account's reads this month are near `cap` (r2_read_cap, at most 9 of R2's free 10 million). R2's
// free reads are counted per account and per UTC month. Links pause at 90% of the cap: Cloudflare's analytics trail
// by some minutes, and a busy link keeps being read until the next read of them (r2_usage_every).
static bool r2_capped(i64 reads, i64 cap) { return reads >= 0 && reads >= cap - cap / 10; }

// Whether the account's writes (Class A) this month are at 90% of R2's free million: uploads wait for the next
// month. Links already up keep playing, as reads.
static bool r2_writes_capped(i64 writes) { return writes >= 0 && writes >= (i64)(R2_FREE_A * 0.9); }

// The UTC day `us` (now_us's time) falls on, as yyyymmdd, with its day of the month and the month's days.
static i32 r2_utc_day(i64 us, i32 *mday = 0, i32 *mdays = 0)
{
    i64 t = us * 10 + 116444736000000000LL;
    FILETIME ft = {(DWORD)t, (DWORD)(t >> 32)};
    SYSTEMTIME u = {};
    FileTimeToSystemTime(&ft, &u);
    static const i32 days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (u.wYear % 4 == 0 && u.wYear % 100 != 0) || u.wYear % 400 == 0;
    if (mday) *mday = u.wDay;
    if (mdays) *mdays = days[(u.wMonth + 11) % 12] + (u.wMonth == 2 && leap);
    return u.wYear * 10000 + u.wMonth * 100 + u.wDay;
}

// The day's share of a month's allowance `line`, as the Worker's dayAllowed (clips/worker.js): `start` of it used
// when the UTC day began, at `us`. What is left is spread over the days left in the UTC month, this one included; a
// month on or under an even pace may use up to 3 days' shares today. The most that may be used by the end of today,
// never above `line`: quiet days leave more for later, and the month can't run out early.
static i64 r2_day_allowed(i64 line, i64 start, i64 us)
{
    i32 mday, mdays;
    r2_utc_day(us, &mday, &mdays);
    i64 left = line - start;
    if (left <= 0) return line;
    f64 share = (f64)left / (mdays - mday + 1), even = (f64)line * (mday - 1) / mdays;
    i64 n = start + (i64)floor((f64)start <= even ? 3 * share : share);
    return n < line ? n : line;
}

// Whether today's share of `line` is used: `used` this month, `start` of it when the day began (-1 unknown).
static bool r2_day_out(i64 used, i64 start, i64 line, i64 us)
{
    return used >= 0 && start >= 0 && used >= r2_day_allowed(line, start, us);
}

// Today's share of the account's reads (of r2_capped's line) or writes (of r2_writes_capped's) is used, from the
// analytics: the day's start is the first usage read the app made that UTC day. Under g_r2.lock.
static bool r2_reads_day_out_locked(i64 now)
{
    i64 cap = g_app.config.r2_read_cap;
    return g_r2.usage_us && g_r2.budget_day == r2_utc_day(now) &&
           r2_day_out(g_r2.fetched.account_reads, g_r2.reads_start, cap - cap / 10, now);
}
static bool r2_writes_day_out_locked(i64 now)
{
    return g_r2.usage_us && g_r2.budget_day == r2_utc_day(now) &&
           r2_day_out(g_r2.fetched.account_writes, g_r2.writes_start, (i64)(R2_FREE_A * 0.9), now);
}

// How often the analytics are asked: every R2_USAGE_EVERY_US, every R2_USAGE_NEAR_US once the month's reads are past
// half of `cap`, and sooner while they climb fast: at a third of the time the last `rate` (reads a second) takes to
// reach the pause line, never more often than R2_USAGE_MIN_US. With analytics 15 minutes behind, a link read 2500
// times a second is paused before the account's free 10 million at the default cap (tests.cpp's viral link).
static const i64 R2_USAGE_NEAR_US = 120ll * 1000000;
static const i64 R2_USAGE_MIN_US = 60ll * 1000000;
static i64 r2_usage_every(i64 reads, i64 cap, f64 rate)
{
    i64 every = reads >= 0 && reads >= cap / 2 ? R2_USAGE_NEAR_US : R2_USAGE_EVERY_US;
    if (reads >= 0 && rate > 0) {
        f64 soon = (f64)(cap - cap / 10 - reads) / rate * 1e6 / 3;
        if (soon < (f64)every) every = soon < (f64)R2_USAGE_MIN_US ? R2_USAGE_MIN_US : (i64)soon;
    }
    return every;
}

// The requests in a UTC day past which the clip pages' Worker rests until the day ends: its DAY_CAP
// (clips/worker.js), under Workers' free 100,000 a day for every Worker of the account together.
static constexpr i64 R2_WORKER_DAY_CAP = 90000;
static const char R2_WORKER_NAME[] = "rekodr"; // the clip pages' Worker (r2_worker_deploy)

// What the automatic pause does to a share: 0 nothing, -1 resume, 2 pause for its reads in the last 24 hours past
// `rate` (0 = no limit), 3 pause while the account is `capped`. A link paused for its rate comes back the next day,
// one paused for the cap when the month's reads are under it again (the 1st). One resumed by hand keeps playing for
// the rest of that day unless the account is capped; a link paused by hand stays paused.
static i32 r2_auto_action(const R2Share &s, i32 rate, bool capped, i64 today)
{
    if (s.host != HOST_R2 || s.removed || s.moving || s.paused == 1) return 0;
    if (s.paused == 3) return capped ? 0 : -1;
    if (s.paused == 2) return r2_day(s.pause_us) != today && !capped ? -1 : 0;
    if (capped) return 3;
    if (r2_day(s.pause_us) == today) return 0;
    return rate > 0 && s.plays_24h >= rate ? 2 : 0;
}

// A count of reads for a short status: "950", "12 K", "1.2 M", "10 M".
static void r2_fmt_reads(i64 n, char *out, i32 cap)
{
    if (n < 1000) snprintf(out, cap, "%lld", n);
    else if (n < 1000000) snprintf(out, cap, "%lld K", n / 1000);
    else if (n % 1000000 < 50000 || n >= 100000000) snprintf(out, cap, "%lld M", (n + 500000) / 1000000);
    else snprintf(out, cap, "%.1f M", (f64)n / 1e6);
}

// Which shares to delete so the bucket fits `limit` once `incoming` more bytes are in it: the oldest that aren't
// removed or at index `keep`. `incoming` also carries what's in the bucket that the history doesn't know of. Writes
// their indexes to out and returns how many, or -1 when `keep` and `incoming` alone are over the limit.
static i32 r2_plan_cleanup(const R2Share *s, i32 n, i64 limit, i64 incoming, i32 keep, i32 *out, i32 cap)
{
    i64 used = incoming, fixed = incoming;
    for (i32 i = 0; i < n; i++) {
        if (!r2_in_bucket(s[i])) continue;
        used += s[i].bytes;
        if (i == keep) fixed += s[i].bytes;
    }
    if (fixed > limit) return -1;
    i32 count = 0;
    while (used > limit && count < cap) {
        i32 oldest = -1;
        for (i32 i = 0; i < n; i++) {
            if (!r2_in_bucket(s[i]) || i == keep) continue;
            bool taken = false;
            for (i32 k = 0; k < count; k++) taken |= out[k] == i;
            if (!taken && (oldest < 0 || s[i].uploaded_us < s[oldest].uploaded_us)) oldest = i;
        }
        if (oldest < 0) break;
        out[count++] = oldest;
        used -= s[oldest].bytes;
    }
    return count;
}

// Which links in the bucket have expired at `now`: their indexes into out, how many returned.
static i32 r2_plan_expired(const R2Share *s, i32 n, i64 now, i32 *out, i32 cap)
{
    i32 count = 0;
    for (i32 i = 0; i < n && count < cap; i++)
        if (r2_in_bucket(s[i]) && r2_expired(s[i], now)) out[count++] = i;
    return count;
}

// The end of a link that lasts `hours` from `from_us`: 0 (never) for 0 hours.
static i64 r2_expiry(i64 from_us, i32 hours) { return hours > 0 ? from_us + hours * 3600ll * 1000000 : 0; }

// The bucket's links as the Space bar shows them, oldest first, into `out`, with goes[i] = 1 for those
// r2_plan_cleanup clears to fit `limit` with `incoming` more bytes and what the folder holds that the history
// doesn't know of (`untracked`). None go when `incoming` and `untracked` alone are over. Returns how many.
static i32 r2_evict_plan(const R2Share *s, i32 n, i64 limit, i64 incoming, i64 untracked, u8 *goes, R2Share *out,
                         i32 max)
{
    static i32 plan[R2_MAX_SHARES];
    i32 gone = r2_plan_cleanup(s, n, limit, incoming + untracked, -1, plan, COUNT(plan));
    i32 count = 0;
    for (i32 i = 0; i < n && count < max; i++) { // the history is oldest first
        if (!r2_in_bucket(s[i])) continue;
        out[count] = s[i];
        goes[count] = 0;
        for (i32 k = 0; k < gone; k++) goes[count] |= plan[k] == i;
        count++;
    }
    return count;
}

// ---------------------------------------------------------------------------------------------------------------
// Names and links

// `n` random letters and digits (16 is about 95 bits).
static void r2_random(char *out, i32 n)
{
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    i32 have = 0;
    while (have < n) {
        u8 b[32];
        BCryptGenRandom(0, b, sizeof b, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        for (i32 i = 0; i < 32 && have < n; i++)
            if (b[i] < 248) out[have++] = abc[b[i] % 62]; // 248 = 4 * 62: no letter more likely than another
    }
    out[n] = 0;
}

// A new clip's name in the bucket: rekodr/<16 random>/clip.mp4.
static void r2_new_key(char out[R2_KEY_MAX])
{
    char folder[17];
    r2_random(folder, 16);
    snprintf(out, R2_KEY_MAX, "rekodr/%s/clip.mp4", folder);
}

// A file's link on the player's Worker: `public_url` and `key` without its "rekodr/", the folder the Worker serves;
// ?v=<version> past the first.
static void r2_make_url(const char *public_url, const char *key, i32 version, char *out, i32 cap)
{
    i32 len = (i32)strlen(public_url);
    while (len > 0 && public_url[len - 1] == '/') len--;
    if (starts_with(key, "rekodr/")) key += 7;
    if (version > 1) snprintf(out, cap, "%.*s/%s?v=%d", len, public_url, key, version);
    else snprintf(out, cap, "%.*s/%s", len, public_url, key);
}
