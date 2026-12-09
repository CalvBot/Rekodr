// Links: a clip shared as a plain https link that Discord plays in place. Where it goes:
//   R2          the player's own Cloudflare R2 bucket, kept private, as rekodr/<random folder>/clip.mp4, so a link
//               names no player, game or date and can't be guessed. Links are on the player's own Worker
//               (clips/worker.js, put on their account at sign-in as "rekodr" on their workers.dev address): it
//               builds each clip's page from the clip's data (page.json) and sends its files to signed links to
//               the bucket.
//   uploaders   without a bucket, one of the player's own upload servers that's on (ShareX .sxcu files,
//               link_uploaders), or one picked in Share's menu.
//
// A share runs in three steps:
//   preparing  save_link (save.cpp) makes an H.264 copy with the Mix only, played from the start while it loads
//   uploading  the copy goes to the bucket over R2's S3 API (signed with AWS Signature V4), in parts when large,
//              or to an uploader as its .sxcu says; the copy is deleted after
//   cleanup    R2 only: while the bucket holds more than the player's limit (its real total, everything in it,
//              listed before and after each upload), the oldest clips that aren't pinned are deleted from it; their
//              history entries stay, marked removed, and can be shared again under the same name. Unfinished
//              uploads in parts are aborted (r2_abort_stale, and the bucket's lifecycle rule after a day).
//
// The account, the token's id (the S3 access key), the bucket and the Worker's address are in settings.txt; the
// tokens only in Windows' Credential Manager. Setup takes a sign-in with Cloudflare.
// History is <config_dir>\shares.tsv. Network work runs on one worker thread; the main thread owns the jobs'
// steps and is told by EV_R2. This file never touches the clipboard: the UI copies the link.

#include <winsock2.h>
#include "fonts/onest_latin.h"
#pragma comment(lib, "ws2_32.lib")
#include <windns.h>
#pragma comment(lib, "dnsapi.lib")

static void open_url(const char *url); // setup.cpp
static void evi_key_of_marker(const char *detail, char *out, i32 cap); // evicons.cpp
static i32 evi_svg(const char *key, char *out, i32 cap);                // evicons.cpp
static bool evi_key_at(i32 i, char *out, i32 cap);                    // evicons.cpp
static void lib_shown_name(const char *name, char *out, i32 cap);     // library.cpp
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
    char    url[512]; // once done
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
    bool pinned;      // never removed to make room
    bool removed;     // deleted from the bucket to make room; the entry stays so it can be shared again
    i32  version;     // 1, then one more each time it's shared again; links past the first end in ?v=<version>
    u64  lib_key;     // the library item it was made from, 0 for an editor render
    LinkHost host;
    u8   paused;      // R2: 0 plays, 1 paused by hand, 2 too many reads in a day (r2_read_rate), 3 the account
                      // near its month's reads (r2_read_cap)
    char hidden[R2_KEY_MAX]; // while paused: where the file is in the bucket instead, a new random name
    i64  pause_us;    // when it was paused for its reads, or resumed by hand (UTC us); 0 = never
    i32  page_w, page_h; // R2 with a preview page (share_link_page): the video's size; 0 = the link is the .mp4
    i8   social;      // what chat apps' cards play: 1 a small copy, "<the file's folder>/social.mp4" (r2_social_key);
                      // 0 the clip itself; -1 nothing, the clip is too long for a small copy and cards show the picture
    i32  social_w, social_h; // the small copy's size
    f32  seconds;     // how long the clip plays, for the page's title
    f32  preview;     // the small copy is the clip's first this many seconds (save_social_copy), 0 = all of it
    i64  expires_us;  // R2: when the link ends and cleanup deletes it from the bucket, pinned or not; 0 = never
    char marks[1024]; // the clip's markers for its page: r2_mark_entry each, split by R2_MARK_SEP (r2_probe_marks)
    // Not kept in the history:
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
    bool capped;                 // those are near r2_read_cap: R2 links are paused until the month ends
    bool charged;                // Billable Usage shows R2 charges of R2_CHARGE_STOP or more: R2 links are stopped
    i64 worker_requests;         // requests to every Worker of the account this UTC day, -1 until fetched
    bool pages_off;              // the Worker's address is off for those (r2_pages_pause) until the UTC day ends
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
static const i64 R2_SINGLE_MAX = 100ll << 20; // larger files go up in parts

enum R2EventKind : u8 { R2_EV_PROBED, R2_EV_JOB, R2_EV_STATUS, R2_EV_SETUP, R2_EV_HISTORY, R2_EV_USAGE,
                         R2_EV_REMOVED, R2_EV_ADDRESS, R2_EV_QUIET };
// R2_EV_QUIET's id: what a background setup did; NAME_TAKEN, the name picked in setup was taken and another was used
enum { R2_QUIET_START, R2_QUIET_DONE, R2_QUIET_FAILED, R2_QUIET_NAME_REFUSED };

// What a network task needs of the settings, copied when the task is queued.
struct R2Conf {
    char account[40], access[72], secret[96], bucket[64], public_url[256]; // public_url: the Worker's address
};

enum R2TaskKind : u8 { R2_T_PROBE, R2_T_UPLOAD, R2_T_UPLOADER, R2_T_DELETE, R2_T_SETUP, R2_T_SIGNIN, R2_T_USAGE,
                        R2_T_SIGNOUT, R2_T_PAUSE, R2_T_RESUME, R2_T_CLEANUP, R2_T_REPAGE,
                        R2_T_WORKER, R2_T_REMARK, R2_T_RETITLE, R2_T_REEMOJI, R2_T_REMOVE, R2_T_ADDRESS,
                        R2_T_R2CHECK, R2_T_WARM };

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
    i32        days;    // upload: how long the link lasts (share_link_days), 0 = forever
    char       game[128]; // emoji: the game whose emoji changed, by name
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
enum R2RemoveStep : u8 { R2_RM_SAVE, R2_RM_WORKER, R2_RM_FILES, R2_RM_BUCKET, R2_RM_ALERT, R2_RM_KEYS, R2_RM_STEPS };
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
    u8         phase;      // 1 the copy's save, a small copy to come after; 2 the small copy's save; 0 the one save
    Path       full;       // while the small copy is made: the copy, made already
    i32        social_h;   // the small copy's height (r2_social_height)
    f64        preview;    // the small copy's preview length (save_social_copy), 0 = the whole clip
    i32        days;       // how long the link lasts (share_link_days), 0 = forever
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
    i64      billing_us; // when Billable Usage was last read, 0 = never
    bool     charged;    // it showed R2 charges of R2_CHARGE_STOP or more
    bool     workers_paid; // the subscriptions read with it show Workers Paid (r2_parse_workers_paid)
    i8       pages;      // the Worker's address: 1 on, -1 turned off for the day's requests (r2_pages_guard), 0 not
                         // known since the start or the last setup
    i8       has_token; // 0 unknown, 1 yes, -1 no
    i8       signed_in; // the same for the sign-in's refresh token
    char     lost[120];  // "<account>/<bucket>\n" that needs a new sign-in (r2_lose), "" none
    bool     lost_read;  // `lost` has been read from signin.txt
    char     access[2048]; // worker: the sign-in's access token, until access_until_us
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
    bool      r2_off_alert; // R2_SETUP_R2_OFF: the sign-in's alerts choice, for r2_off_check
    bool      background;   // setup's Sharing page moved on: the running setup ends in toasts (r2_setup_end)
    bool      retry;        // FAILED at the Worker: the quiet check sets up once more (r2_quiet_check)
    struct {
        i64 next_us, until_us; // STARTING: the next check, and when the checks stop until Options opens
        i32 wait_s;            // the last wait, twice the one before
        bool running;          // a check is queued or running (R2_T_WARM)
    } warm;
} g_r2;

// A test copy's stand-in Cloudflare (r2_off_fake_on) is on: what its setups make stays in memory, so nothing it makes
// up (a key, an account, a Worker) is kept in the home or Windows' credentials for a later start to use.
static bool g_r2_stub;

// ---------------------------------------------------------------------------------------------------------------
// Prices and limits

// The free storage is the account's, shared with its other buckets. What Rekodr may store, in bytes: 9.5 of the free
// 10 GB less what the other buckets hold (`others`, bytes); never paid space. R2 bills storage as the month's average
// of each day's peak, rounded up to a whole GB past the free 10, so a day over doesn't bill by itself; the 0.5 GB
// spare covers the other buckets' growth the analytics haven't shown yet and a page bigger than its room. While the account's total isn't known (`others` < 0) shares
// are sized for 2 GB, but nothing uploads (r2_run_upload). Before each upload the whole bucket is listed for its real
// size and the oldest links are deleted, and the deletes confirmed by listing again, until the upload fits.
static const f64 R2_CAP_GB = 9.5, R2_UNREAD_GB = 2;
static i64 r2_space(i64 others)
{
    if (others < 0) return (i64)(R2_UNREAD_GB * (f64)R2_GB);
    i64 room = (i64)(R2_CAP_GB * (f64)R2_GB) - others;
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
// more (`charged`) or hasn't been read (`billed`, r2_billing_fresh), the month's reads aren't known (`fresh`,
// r2_usage_fresh), its account is near them (r2_read_cap), or the clip pages' address is off for the day's Worker
// requests (`pages_off`, r2_pages_pause), or Cloudflare turned the key away or the bucket is gone (`lost`, r2_lose).
// 0 when it can. Such a link fails with the reason; it never goes to an uploader instead.
static const char R2_SIGN_IN_AGAIN[] = "Sign in to Cloudflare again in Options: Rekodr's key or bucket stopped working";
static const char *r2_refuses(bool keys, bool capped, bool fresh, bool billed, bool charged, bool pages_off = false,
                              bool lost = false)
{
    if (!keys) return "Your Cloudflare keys can't be read: set up again in Options";
    if (lost) return R2_SIGN_IN_AGAIN;
    if (charged) return "Links are stopped: Cloudflare shows R2 charges of $0.01 or more in the last 31 days. See Billing";
    if (!billed) return "Links wait until Rekodr has read your Cloudflare billing: if this stays, set up again in Options";
    if (!fresh) return "Links wait until Rekodr has read your Cloudflare usage: try again in a minute";
    if (capped) return "Links wait until the 1st: your Cloudflare account has nearly used the month's free reads";
    if (pages_off)
        return "Links wait until 00:00 UTC: your Cloudflare Workers have nearly used the day's free requests";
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

// Where the share's file is in the bucket: its own name, or the hidden one while paused.
static const char *r2_object_key(const R2Share &s) { return s.paused ? s.hidden : s.key; }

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

// Workers' free requests are 100,000 a UTC day for every Worker of the account together; past them, every Worker
// fails until the day ends. The clip pages' address is turned off at R2_PAGES_PAUSE (analytics trail by minutes), so
// the player's other Workers keep working; the Worker also rests on its own past its DAY_CAP (clips/worker.js).
static constexpr i64 R2_PAGES_PAUSE = 80000;
static const char R2_WORKER_NAME[] = "rekodr"; // the clip pages' Worker (r2_worker_deploy)
static bool r2_pages_pause(i64 requests) { return requests >= R2_PAGES_PAUSE; }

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
// pinned, removed or at index `keep`. `incoming` also carries what's in the bucket that the history doesn't know
// of. Writes their indexes to out and returns how many, or -1 when the pinned shares, `keep`
// and `incoming` alone are over the limit.
static i32 r2_plan_cleanup(const R2Share *s, i32 n, i64 limit, i64 incoming, i32 keep, i32 *out, i32 cap)
{
    i64 used = incoming, fixed = incoming;
    for (i32 i = 0; i < n; i++) {
        if (!r2_in_bucket(s[i])) continue;
        used += s[i].bytes;
        if (s[i].pinned || i == keep) fixed += s[i].bytes;
    }
    if (fixed > limit) return -1;
    i32 count = 0;
    while (used > limit && count < cap) {
        i32 oldest = -1;
        for (i32 i = 0; i < n; i++) {
            if (!r2_in_bucket(s[i]) || s[i].pinned || i == keep) continue;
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

// The end of a link that lasts `days` from `from_us`: 0 (never) for 0 days.
static i64 r2_expiry(i64 from_us, i32 days) { return days > 0 ? from_us + days * 86400ll * 1000000 : 0; }

// The bucket's links as the Space bar shows them, oldest first, into `out`, with goes[i] = 1 for those
// r2_plan_cleanup clears to fit `limit` with `incoming` more bytes and what the folder holds that the history
// doesn't know of (`untracked`). None go when the pinned links alone are over. Returns how many.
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

// ---------------------------------------------------------------------------------------------------------------
// Preview pages: a link can be a small page that shows the clip, so chat apps show a card with its picture and play
// it. The Worker builds the page at <address>/<id> from "rekodr/<id>/page.json"; its picture is
// "<the file's folder>/thumb.jpg": a frame a third of the way in, at most 1280 wide.

// The page's name for a share's key, its folder: "rekodr/<id>/clip.mp4" -> "rekodr/<id>".
static void r2_page_key(const char *key, char out[R2_KEY_MAX])
{
    const char *slash = strrchr(key, '/');
    i32 n = slash ? (i32)(slash - key) : (i32)strlen(key);
    snprintf(out, R2_KEY_MAX, "%.*s", n, key);
}

// The picture beside a file in the bucket: "rekodr/<id>/clip.mp4" -> "rekodr/<id>/thumb.jpg".
static void r2_thumb_key(const char *key, char out[R2_KEY_MAX])
{
    char dir[R2_KEY_MAX];
    r2_page_key(key, dir);
    snprintf(out, R2_KEY_MAX, "%s/thumb.jpg", dir);
}

// Chat apps play the video a page names only when their proxy can fetch all of it; Discord's has played 1 GB.
// A page names a social copy of the clip, beside it in the bucket, when the clip is bigger than r2_social_bytes()
// (social_copy_mb, Options' Card video size, 8 MB to SOCIAL_COPY_MAX_MB), over 1080p or 1920 wide, or over
// SOCIAL_MAX_KBPS; the page itself plays the clip.
#define SOCIAL_COPY_MAX_MB 1024.0f

static f32 social_copy_clamp(f32 mb) { return mb < 8 ? 8 : mb > SOCIAL_COPY_MAX_MB ? SOCIAL_COPY_MAX_MB : mb; }

static i64 r2_social_bytes() { return (i64)((f64)social_copy_clamp(g_app.config.social_copy_mb) * 1000 * 1000); }

// The small copy beside a file in the bucket: "rekodr/<id>/clip.mp4" -> "rekodr/<id>/social.mp4".
static void r2_social_key(const char *key, char out[R2_KEY_MAX])
{
    char dir[R2_KEY_MAX];
    r2_page_key(key, dir);
    snprintf(out, R2_KEY_MAX, "%s/social.mp4", dir);
}

// A page's data for the clip links (r2_page_data): "rekodr/<id>/clip.mp4" -> "rekodr/<id>/page.json".
static void r2_data_key(const char *key, char out[R2_KEY_MAX])
{
    char dir[R2_KEY_MAX];
    r2_page_key(key, dir);
    snprintf(out, R2_KEY_MAX, "%s/page.json", dir);
}

// What cards play for a link with a page, its copy `bytes` big, w x h at `fps`, `seconds` long: 0 the copy itself
// (within `budget`, 1080p and 1920 wide, at most SOCIAL_MAX_KBPS of video); else SOCIAL_H, a social copy of the
// whole clip when it fits `budget` at social_kbps' floor; -1 when it doesn't: the social copy is a preview of the
// clip's start (save_social_copy), or there's none and cards show the picture.
static i32 r2_social_height(f64 seconds, i32 w, i32 h, f64 fps, bool audio, i64 bytes, i64 budget)
{
    f64 s = seconds > 0.1 ? seconds : 0.1, target, least;
    f64 video_kbps = bytes * 8 / 1000.0 / s - (audio ? SHARE_AUDIO_KBPS : 0);
    if (bytes <= budget && w <= 1920 && h <= 1080 && video_kbps <= (f64)SOCIAL_MAX_KBPS) return 0;
    social_kbps(w, h, fps, &target, &least);
    return social_whole_fits(s, audio, budget, least) ? SOCIAL_H : -1;
}

// A clip's name that's only its game and when it was saved, as clips are named unless the player names them.
static bool r2_default_name(const char *title, const char *game)
{
    size_t gl = strlen(game);
    if (!title[0]) return true;
    if (!gl || _strnicmp(title, game, gl)) return false;
    for (const char *p = title + gl; *p; p++)
        if (!strchr(" 0123456789-:.()_", *p)) return false;
    return true;
}

// A clip's name as it's shown: one it was saved with as when it was saved, "27 Nov 2026 14:32" (lib_shown_name),
// one of its own as it is. "" for a saved name that can't be read, which the game stands in for.
static void r2_clip_name(const char *title, const char *game, char *out, i32 cap)
{
    out[0] = 0;
    if (!title || !title[0]) return;
    lib_shown_name(title, out, cap);
    if (!strcmp(out, title) && r2_default_name(title, game ? game : "")) out[0] = 0;
}

// The page's title: the clip's name, its game and how long it plays, as "27 Nov 2026 14:32 - Overwatch, 2 minutes".
// Without a name, the game alone: "Overwatch, 2 minutes".
static void r2_page_title(const char *title, const char *game, f64 seconds, char *out, i32 cap)
{
    char len[48] = "";
    i64 s = (i64)(seconds + 0.5);
    if (s <= 0) len[0] = 0;
    else if (s < 60) snprintf(len, sizeof len, "%lld second%s", s, s == 1 ? "" : "s");
    else if (s < 3570) {
        i64 m = (s + 30) / 60;
        snprintf(len, sizeof len, "%lld minute%s", m, m == 1 ? "" : "s");
    } else {
        i64 m = (s + 30) / 60, h = m / 60;
        m %= 60;
        i32 n = snprintf(len, sizeof len, "%lld hour%s", h, h == 1 ? "" : "s");
        if (m) snprintf(len + n, sizeof len - n, " %lld minute%s", m, m == 1 ? "" : "s");
    }
    size_t gl = strlen(game);
    char name[300];
    r2_clip_name(title, game, name, sizeof name);
    const char *sep = len[0] ? ", " : "";
    if (!name[0]) snprintf(out, cap, "%s%s%s", gl ? game : "Clip", sep, len);
    else if (gl) snprintf(out, cap, "%s - %s%s%s", name, game, sep, len);
    else snprintf(out, cap, "%s%s%s", name, sep, len);
}

// The picture's size for a video of w x h: at most 1280 wide, both even.
static void r2_thumb_size(i32 w, i32 h, i32 *tw, i32 *th)
{
    *tw = *th = 0;
    if (w <= 0 || h <= 0) return;
    i32 x = w < 1280 ? w : 1280;
    x &= ~1;
    i32 y = (i32)((i64)h * x / w + 1) & ~1;
    if (x < 2 || y < 2) return;
    *tw = x;
    *th = y;
}

// Appends `s` to out, made safe for an HTML attribute or text and ASCII only: & < > " ' as entities, anything past
// ASCII (UTF-8) as a numeric entity, control characters left out.
// The character after a UTF-8 lead byte c (read already) at *p, moving *p past it; 0 for a broken one or a
// control or no-break character under 0xa0.
static u32 r2_utf8_rest(u32 c, const u8 **p)
{
    i32 more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : -1;
    if (more < 0) return 0;
    c &= 0x3f >> more;
    for (i32 k = 0; k < more; k++) {
        if ((**p & 0xc0) != 0x80) return 0;
        c = c << 6 | (*(*p)++ & 0x3f);
    }
    return c >= 0xa0 && c <= 0x10ffff && (c < 0xd800 || c > 0xdfff) ? c : 0;
}

static void r2_html_text(const char *s, char *out, i32 cap, i32 *len)
{
    const u8 *p = (const u8 *)s;
    while (*p && *len < cap - 12) {
        u32 c = *p++;
        if (c >= 0x80) {
            if ((c = r2_utf8_rest(c, &p))) *len += snprintf(out + *len, cap - *len, "&#%u;", c);
            continue;
        }
        const char *e = c == '&' ? "&amp;" : c == '<' ? "&lt;" : c == '>' ? "&gt;" : c == '"' ? "&quot;"
                      : c == '\'' ? "&#39;" : 0;
        if (e) *len += snprintf(out + *len, cap - *len, "%s", e);
        else if (c >= 0x20 && c != 0x7f) out[(*len)++] = (char)c;
    }
    out[*len] = 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Discord's card for a link (a component embed), which the Worker writes from the page's data: one Container with
// the title in bold, a line with the game, the video (or the picture when nothing small enough plays), and a small
// grey line with Rekodr's emoji and name, a link. Other apps read the page's Open Graph tags instead.

#define R2_HOME_URL "https://github.com/CalvBot/Rekodr"

struct EmbedInput {
    const char *title, *game;           // the clip's name and its game
    f64  seconds;                       // how long it plays
    f64  preview;                       // the card's video is the first this many seconds, 0 = all of it
    i64  date_us;                       // when it was shared
    bool video;                         // something small enough to play in the card; false = the picture
    u32  accent;                        // the edge colour, 0xRRGGBB (config.accent), 0 = none
    bool session;                       // a session (path_is_session): Watch and Download buttons
};

// What a card shows, as the UI draws its preview and the page's data carries it.
struct EmbedCard {
    char title[200];
    char line[200]; // "game - name" and the like, "" = none
    bool icon;      // the game's emoji at the start of `line`
    u32  accent;    // 0 = none
    char tag[64];   // "Preview, first 3:30 of 25:00" after `line`, "" = none
    i32  tag_at;    // the tag links to the page from there (#t=, seconds), where the preview stops
    bool via;       // the Rekodr line at the bottom
    bool player;    // false = a card with the picture
    bool buttons;   // "Watch" (the page) and "Download" (the whole file) under the video, for a session
};

// A card style: which parts it shows (config.embed_style). The first is the one settings start with.
struct EmbedStyle {
    const char *id, *name; // saved in settings; its label
    bool line;             // the game under the title
    bool icon;             // the game's emoji at the start of that line
};
static const EmbedStyle EMBED_STYLES[] = {
    {"rekodr", "Rekodr", true, true},
};

static i32 embed_style_count() { return COUNT(EMBED_STYLES); }
// The style at that index; the first for one out of range.
static const EmbedStyle &embed_style(i32 style)
{
    return EMBED_STYLES[style >= 0 && style < COUNT(EMBED_STYLES) ? style : 0];
}
static const char *embed_style_id(i32 style) { return embed_style(style).id; }
static const char *embed_style_name(i32 style) { return embed_style(style).name; }

// The style with that id, -1 for none.
static i32 embed_style_find(const char *id)
{
    for (i32 i = 0; i < COUNT(EMBED_STYLES); i++)
        if (!strcmp(EMBED_STYLES[i].id, id)) return i;
    return -1;
}

// A length as a clock: "0:42", "12:05", "1:02:03".
static void r2_clock(f64 seconds, char *out, i32 cap)
{
    i64 s = (i64)(seconds + 0.5);
    if (s >= 3600) snprintf(out, cap, "%lld:%02lld:%02lld", s / 3600, s / 60 % 60, s % 60);
    else snprintf(out, cap, "%lld:%02lld", s / 60, s % 60);
}

// What a preview plays, for the card and the page: "Preview, first 3:30 of 25:00".
static void r2_preview_text(f64 preview, f64 seconds, char *out, i32 cap)
{
    char a[32], b[32];
    r2_clock(preview, a, sizeof a);
    r2_clock(seconds, b, sizeof b);
    snprintf(out, cap, "Preview, first %s of %s", a, b);
}

// The card for `in` in `style` (-1: the player's, config.embed_style): its name in bold (r2_clip_name, else the
// game's, else "Clip"), then what the style adds. A preview says how much of the clip it plays;
// with nothing small enough to play, the card shows the picture.
static void embed_card(const EmbedInput &in, EmbedCard *out, i32 style = -1)
{
    const EmbedStyle &st = embed_style(style < 0 ? g_app.config.embed_style : style);
    *out = {};
    const char *game = in.game ? in.game : "";
    r2_clip_name(in.title, game, out->title, sizeof out->title);
    if (!out->title[0]) str_set(out->title, game[0] ? game : "Clip");
    if (st.line) {
        str_set(out->line, game);
    }
    if (in.video && in.preview > 0 && in.seconds > in.preview) {
        r2_preview_text(in.preview, in.seconds, out->tag, sizeof out->tag);
        out->tag_at = (i32)in.preview;
    }
    out->icon = st.icon;
    out->accent = in.accent & 0xffffff;
    out->via = true;
    out->player = in.video;
    out->buttons = in.session;
}

// Adds `s` as JSON string text, ASCII only: quotes, backslashes and controls escaped, other characters as \u (two
// for one past 0xffff), and < > & as \u too so the script tag can't be closed early. With `md`, Discord's markdown
// characters are escaped so a name shows as typed.
static void r2_json_text(const char *s, bool md, char *out, i32 cap, i32 *len)
{
    const u8 *p = (const u8 *)s;
    while (*p && *len < cap - 16) {
        u32 c = *p++;
        if (c >= 0x80 && !(c = r2_utf8_rest(c, &p))) continue;
        if (md && c < 0x80 && strchr("\\*_~`|>#[]()-", (char)c)) *len += snprintf(out + *len, cap - *len, "\\\\");
        if (c == '"' || c == '\\') *len += snprintf(out + *len, cap - *len, "\\%c", (char)c);
        else if (c < 0x20 || c == 0x7f) continue;
        else if (c < 0x80 && !strchr("<>&", (char)c)) out[(*len)++] = (char)c;
        else if (c < 0x10000) *len += snprintf(out + *len, cap - *len, "\\u%04x", c);
        else {
            c -= 0x10000;
            *len += snprintf(out + *len, cap - *len, "\\u%04x\\u%04x", 0xd800 + (c >> 10), 0xdc00 + (c & 0x3ff));
        }
    }
    out[*len] = 0;
}

// Splits the markers in R2PageParts.marks and R2Share.marks.
#define R2_MARK_SEP '\x1f'

// A page's parts for its data: its title, the clip's size, what cards play's ("" for none: cards show the picture)
// and the picture's.
struct R2PageParts {
    const char *title;
    i32 w, h, ew, eh, tw, th;
    const char *emoji;   // the game's Discord emoji ("<:name:id>", emoji_ok); "" or 0 = none
    f64 preview;         // cards play the clip's first this many seconds; 0 = all of it
    const char *marks;   // the clip's markers: r2_mark_entry each, split by R2_MARK_SEP; "" or 0 = none
    const char *icon;    // the game's icon before the game line, as a data: address (r2_icon_data); "" or 0 = none
    u32 accent;          // the page's accent, 0xRRGGBB (config.accent); 0 = the default
    const char *art;     // the game's art for behind the page, as a data: address (r2_icon_data); "" or 0 = the
                         // clip's picture
};

// A page marker's parts (r2_mark_entry): its time, its icon (`key`, "" for none or one that isn't a plain name) and
// its label. False when it isn't one.
static bool r2_mark_split(const char *m, size_t n, f64 *at, char *key, i32 key_cap, char *label, i32 label_cap)
{
    char one[400];
    snprintf(one, sizeof one, "%.*s", (int)(n < sizeof one ? n : sizeof one - 1), m);
    char *k = strchr(one, ' ');
    if (!k) return false;
    *k++ = 0;
    char *l = strchr(k, ' ');
    if (l) *l++ = 0;
    *at = atof(one);
    bool plain = *k != 0;
    for (const char *c = k; *c; c++) plain = plain && ((*c >= 'a' && *c <= 'z') || *c == '-');
    snprintf(key, key_cap, "%s", plain && strcmp(k, "-") ? k : "");
    snprintf(label, label_cap, "%s", l ? l : "");
    return true;
}

// The player every page loads (the Worker's /player.js, sent with the Worker): the look, the controls and their
// script. A page is a shell of tags for link cards, its data and a plain <video>; the player builds the page around
// that video from the data.
enum { R2_PLAYER_CAP = 1 << 17 };

// The app's surfaces, radii and type; Onest is in the player itself, so a page asks nothing of anyone else. The
// page's accent and its ink are the page's own.
static const char R2_PLAYER_FONT[] = "@font-face{font-family:Onest;font-weight:400 700;font-display:swap;"
                                     "src:url(data:font/woff2;base64,";
// Room the page keeps above and below the picture: its padding, the controls, the title and game line, the Rekodr
// line. The player is as wide as the screen's height leaves room for, at the clip's shape.
static const char R2_PLAYER_CSS[] =
    ") format(\"woff2\")}"
    ":root{--fg:#f2f2f2;--dim:#969696;--line:#363636;--panel:#161616;--raised:#1f1f1f;--hover:#262626;"
    "--scrim:#000000c0;--mark:#fff;--prev:#4cc985;--room:236px;--hot:color-mix(in srgb,var(--accent) 85%,#fff);"
    "color-scheme:dark}"
    "html{background:#0a0a0a}body{margin:0;min-height:100vh;min-height:100svh;color:var(--fg);"
    "font:14px/1.5 Onest,\"Segoe UI\",system-ui,sans-serif;-webkit-font-smoothing:antialiased}"
    "body{display:grid;grid-template-columns:minmax(0,1fr);place-items:center;padding:24px;box-sizing:border-box;"
    "overflow-x:hidden}"
    // The app's ground: the game's art in grey, its light and dark masses only, strongest on the right and faded
    // out to the plain ground halfway across (the app's art_fade); a plain grey there when there is no art
    ".bg{position:fixed;inset:-2vw;background:#555 center/cover no-repeat;filter:grayscale(1) contrast(1.6) blur(1vw);"
    "opacity:.26;z-index:-1;-webkit-mask-image:var(--fade);mask-image:var(--fade);"
    "--fade:linear-gradient(90deg,#0000 50%,#00000028 62.5%,#00000080 75%,#000000d8 87.5%,#000)}"
    "#ei{position:absolute;width:0;height:0}"
    // The grain over it, as the app's over its art: still grey noise, faint
    "body::after{content:\"\";position:fixed;inset:0;z-index:-1;pointer-events:none;opacity:.06;"
    "background:url(\"data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='256' height='256'>"
    "<filter id='g'><feTurbulence type='fractalNoise' baseFrequency='.85' numOctaves='3' stitchTiles='stitch'/>"
    "<feColorMatrix values='0 0 0 0 1 0 0 0 0 1 0 0 0 0 1 .5 .5 .5 0 -.25'/></filter>"
    "<rect width='256' height='256' filter='url(%23g)'/></svg>\")}"
    "main{width:min(100%,1600px,max(640px,calc((100vh - var(--room)) * var(--w) / var(--h))));"
    "width:min(100%,1600px,max(640px,calc((100svh - var(--room)) * var(--w) / var(--h))));"
    "display:grid;gap:12px}main:not(:has(.player)){width:min(100%,640px)}"
    ".info{display:flex;align-items:flex-start;justify-content:space-between;gap:12px 24px;flex-wrap:wrap}"
    ".info>:first-child{min-width:0;flex:1 1 320px;display:grid;gap:2px}"
    "h1{font-size:18px;line-height:1.3;font-weight:700;letter-spacing:-.01em;margin:0;overflow-wrap:anywhere}"
    ".game{display:flex;gap:6px;align-items:center;color:var(--dim);font-size:13px}"
    ".game img{width:16px;height:16px}.game .icon{border-radius:4px}.via svg{width:14px;height:14px}"
    // The play button on the picture until the clip first plays, as Discord draws it
    ".big{position:absolute;left:50%;top:50%;width:clamp(44px,12%,64px);aspect-ratio:1;border-radius:50%;"
    "transform:translate(-50%,-50%);background:#0009;display:grid;place-items:center;pointer-events:none}"
    ".big[hidden]{display:none}.big svg{width:42%;height:42%;fill:#fff;margin-left:8%;overflow:visible}"
    ".player{border-radius:10px;overflow:hidden;background:var(--panel);outline:none}"
    ".player:focus-visible{outline:2px solid var(--accent);outline-offset:2px}"
    ".view{position:relative;overflow:hidden;background:#000;max-height:calc(100vh - var(--room));"
    "max-height:calc(100svh - var(--room));margin:auto;cursor:zoom-in;touch-action:none}"
    ".view.z{cursor:grab}.view.d{cursor:grabbing}"
    "video{display:block;width:100%;height:100%;max-width:none;object-fit:contain;transform-origin:0 0;"
    "background:#000}"
    // The picture's menu (a right-click on it)
    ".menu{position:fixed;z-index:5;min-width:150px;padding:4px;background:var(--raised);border-radius:8px;"
    "box-shadow:0 6px 24px #0009;display:grid}.menu[hidden]{display:none}"
    ".menu button{all:unset;padding:6px 12px;border-radius:6px;cursor:pointer;font-size:13px;font-weight:600}"
    ".menu button:hover,.menu button:focus-visible{background:var(--hover)}.menu button[hidden]{display:none}"
    ".ctrl{display:grid;grid-template-columns:minmax(0,1fr);gap:2px;padding:4px 10px 8px}"
    ".scrub{position:relative;height:20px;cursor:pointer;touch-action:none}"
    ".scrub>*{position:absolute;pointer-events:none}"
    ".rail,.done{left:0;top:8px;height:4px;border-radius:2px;transition:height .1s,top .1s}"
    ".rail{right:0;background:var(--hover)}.done{background:var(--accent)}"
    ".scrub:hover .rail,.scrub:hover .done{top:7.5px;height:5px}"
    ".head{top:4px;width:12px;height:12px;margin-left:-6px;border-radius:50%;background:#fff}"
    ".scrub:hover .head{top:3px;width:14px;height:14px;margin-left:-7px}"
    "#tk{inset:0}.tick{position:absolute;top:5px;width:2px;height:10px;margin-left:-1px;background:var(--mark)}"
    ".tick.pv{background:var(--prev);top:2px;height:16px}.tick.on{background:var(--accent)}"
    // The markers' strip: each event icon over its tick, its name beside it in plain text
    ".lane{position:relative;height:16px;margin-top:2px}"
    ".ev{position:absolute;top:0;width:16px;height:16px;margin-left:-8px;border:0;border-radius:4px;padding:0;"
    "background:none;color:var(--dim);cursor:pointer;display:grid;place-items:center}"
    ".ev svg{width:12px;height:12px}.ev:hover,.ev.on{color:var(--accent)}.ev.un{visibility:hidden}"
    "#ei .h{fill:var(--panel)}#ei .hs{stroke:var(--panel)}"
    ".lbl{position:absolute;top:0;height:16px;line-height:16px;color:var(--fg);font-size:12px;font-weight:600;"
    "white-space:nowrap;pointer-events:none;z-index:1}"
    ".row{display:flex;align-items:center;gap:2px;font-size:13px;color:var(--dim);"
    "font-variant-numeric:tabular-nums}"
    ".ic{flex:none;width:32px;height:32px;border:0;border-radius:999px;background:none;color:var(--fg);"
    "cursor:pointer;display:grid;place-items:center;padding:0}"
    ".ic:hover{background:var(--hover)}svg{width:18px;height:18px;fill:currentColor}"
    ".vol{display:flex;align-items:center;gap:2px}"
    ".vol input{flex:none;width:96px;height:20px;margin:0 6px 0 2px;background:none;cursor:pointer;"
    "-webkit-appearance:none;appearance:none;--f:100%}"
    ".vol input::-webkit-slider-runnable-track{height:4px;border-radius:2px;"
    "background:linear-gradient(90deg,var(--accent) var(--f),var(--hover) var(--f))}"
    ".vol input::-moz-range-track{height:4px;border-radius:2px;"
    "background:linear-gradient(90deg,var(--accent) var(--f),var(--hover) var(--f))}"
    ".vol input::-webkit-slider-thumb{-webkit-appearance:none;width:12px;height:12px;margin-top:-4px;"
    "border:0;border-radius:50%;background:#fff}"
    ".vol input::-moz-range-thumb{width:12px;height:12px;border:0;border-radius:50%;background:#fff}"
    ".vol input:hover::-webkit-slider-thumb{width:14px;height:14px;margin-top:-5px}"
    ".time{margin:0 8px;white-space:nowrap}"
    ".chip{font:inherit;font-size:12.5px;font-weight:600;color:var(--fg);background:var(--raised);border:0;"
    "border-radius:999px;height:24px;min-width:46px;padding:0 10px;margin:0 4px 0 auto;cursor:pointer}"
    ".chip:hover{background:var(--hover)}"
    ".pill{font:inherit;font-size:12.5px;font-weight:600;color:var(--fg);background:none;white-space:nowrap;"
    "border:1px solid var(--prev);border-radius:999px;height:24px;padding:0 10px;cursor:pointer}"
    ".via{display:flex;gap:6px;align-items:center;font-size:12.5px;color:var(--dim);text-decoration:none;"
    "justify-self:start}"
    ".via b{color:var(--fg);font-weight:600}.via:hover b{color:var(--accent)}"
    ".acts{display:flex;gap:6px}"
    ".btn{font:inherit;font-size:14px;font-weight:600;color:var(--fg);background:var(--raised);border:0;"
    "border-radius:999px;height:32px;padding:0 14px;box-sizing:border-box;cursor:pointer;display:inline-flex;"
    "gap:6px;align-items:center;text-decoration:none;white-space:nowrap}"
    ".btn:hover{background:var(--hover)}.btn.p{background:var(--accent);color:var(--ink)}"
    ".btn.p:hover{background:var(--hot)}.btn svg{width:16px;height:16px}"
    ".btn.ib{width:32px;padding:0;justify-content:center;position:relative}.btn.ib svg{width:18px;height:18px}"
    ".said{position:absolute;bottom:calc(100% + 6px);right:0;background:var(--raised);color:var(--fg);"
    "font-size:12.5px;padding:3px 10px;border-radius:999px;white-space:nowrap;pointer-events:none}"
    "button:focus-visible,a:focus-visible,input:focus-visible{outline:2px solid var(--accent);outline-offset:2px}"
    "p{margin:0;color:var(--dim)}"
    "@media(pointer:coarse){.lane{height:22px}.ev{top:0;width:22px;height:22px;margin-left:-11px}"
    ".ev svg{width:14px;height:14px}.lbl{height:22px;line-height:22px}.scrub{height:28px}"
    ".rail,.done{top:12px}.scrub:hover .rail,.scrub:hover .done{top:11.5px}.head,.scrub:hover .head{top:7px;"
    "width:14px;height:14px;margin-left:-7px}.tick{top:9px}.tick.pv{top:6px}.view{touch-action:pan-y}}"
    "@media(max-width:600px){body{padding:0 0 20px;place-items:start center}main{width:100%;gap:12px}"
    ".player{border-radius:0}.info{padding:0 16px;gap:12px}.via{margin-left:16px}h1{font-size:17px}"
    ".ctrl{padding:2px 8px 6px}#fb,#ff,.vol input{display:none}"
    ".ic{width:40px;height:40px}.time{margin:0 0 0 4px;font-size:12.5px}"
    ".pill{min-width:0;overflow:hidden;text-overflow:ellipsis;margin-left:6px}"
    ".info{flex-wrap:nowrap}.info>:first-child{flex:1 1 0}}"
    // A short screen (a phone on its side): the video leaves room for the controls only, the rest scrolls
    "@media(max-height:500px){:root{--room:130px}body{padding-top:0}.player{border-radius:0 0 10px 10px}}"
    // Full screen: the video takes what the controls leave
    ".player.full{display:flex;flex-direction:column;width:100%;height:100%;border-radius:0}"
    ".player.full .view{flex:1;min-height:0;max-height:none;width:100%;aspect-ratio:auto!important}";

// The page around the video: the player (the video goes first in its view), the name and game line with Download
// and Copy link, then Rekodr's mono logo (assets/icons/rekodr-logo.svg) in the text's colour and its name.
static const char R2_PLAYER_HTML[] =
    "<div class=\"player\" id=\"pl\" tabindex=\"0\"><div class=\"view\" id=\"vw\"><i class=\"big\" id=\"bp\">"
    "<svg viewBox=\"0 0 24 24\" aria-hidden=\"true\"><path d=\"M6 3.5v17L20 12z\" stroke=\"#fff\" "
    "stroke-width=\"2.5\" stroke-linejoin=\"round\"/></svg></i></div>"
    "<div class=\"menu\" id=\"mn\" role=\"menu\" hidden><button id=\"mf\" type=\"button\" role=\"menuitem\">"
    "Copy frame</button><button id=\"mz\" type=\"button\" role=\"menuitem\">Reset zoom</button></div>"
    "<div class=\"ctrl\" id=\"ct\"><div class=\"lane\" id=\"ln\"><span class=\"lbl\" id=\"lb\" hidden></span></div>"
    "<div class=\"scrub\" id=\"sc\"><i class=\"rail\"></i>"
    "<i class=\"done\" id=\"dn\"></i><span id=\"tk\"></span><i class=\"head\" id=\"hd\"></i></div>"
    "<div class=\"row\">"
    "<button class=\"ic\" id=\"pb\" aria-label=\"Play\"><svg viewBox=\"0 0 24 24\"><path id=\"pi\" "
    "d=\"M7 4l13 8-13 8z\"/></svg></button>"
    "<button class=\"ic\" id=\"fb\" aria-label=\"Back one frame (,)\"><svg viewBox=\"0 0 24 24\">"
    "<path d=\"M6 5h2v14H6zM20 5 9 12l11 7z\"/></svg></button>"
    "<button class=\"ic\" id=\"ff\" aria-label=\"Forward one frame (.)\"><svg viewBox=\"0 0 24 24\">"
    "<path d=\"M16 5h2v14h-2zM4 5l11 7-11 7z\"/></svg></button>"
    "<span class=\"vol\"><button class=\"ic\" id=\"mu\" aria-label=\"Sound (m)\"><svg viewBox=\"0 0 24 24\">"
    "<path id=\"mi\" d=\"M4 9h4l5-4v14l-5-4H4z\"/></svg></button>"
    "<input id=\"vl\" type=\"range\" min=\"0\" max=\"1\" step=\"0.01\" value=\"1\" aria-label=\"Volume\"></span>"
    "<span class=\"time\" id=\"tm\">0:00</span>"
    "<button class=\"pill\" id=\"kw\" type=\"button\" hidden></button>"
    "<button class=\"chip\" id=\"sp\" type=\"button\" aria-label=\"Speed ([ and ])\">1x</button>"
    "<button class=\"ic\" id=\"fs\" aria-label=\"Full screen\"><svg viewBox=\"0 0 24 24\">"
    "<path d=\"M4 4h6v2H6v4H4zM14 4h6v6h-2V6h-4zM4 14h2v4h4v2H4zM18 14h2v6h-6v-2h4z\"/></svg></button>"
    "</div></div></div>"
    "<div class=\"info\"><div><h1 id=\"ti\"></h1><div class=\"game\" id=\"gm\"></div>"
    "<p id=\"ps\" hidden>This clip isn't playing right now.</p></div><div class=\"acts\" id=\"ac\">"
    "<a class=\"btn p ib\" id=\"dl\" download aria-label=\"Download\"><svg viewBox=\"0 0 24 24\" "
    "aria-hidden=\"true\"><path d=\"M11 3h2v10l4-4 1.4 1.4L12 16.8 5.6 10.4 7 9l4 4zM4 19h16v2H4z\"/></svg></a>"
    "<button class=\"btn ib\" id=\"cp\" type=\"button\" aria-label=\"Copy link\"><svg viewBox=\"0 0 24 24\" "
    "aria-hidden=\"true\"><path d=\"M10.6 "
    "13.4a1 1 0 0 1 0-1.4l3.5-3.5a1 1 0 1 1 1.4 1.4L12 13.4a1 1 0 0 1-1.4 0zM7.1 20.5a4 4 0 0 "
    "1-2.8-6.8l2.8-2.8 1.4 1.4-2.8 2.8a2 2 0 1 0 2.8 2.8l2.8-2.8 1.4 1.4-2.8 2.8a4 4 0 0 1-2.8 "
    "1.2zM16.9 13.1l-1.4-1.4 2.8-2.8a2 2 0 1 0-2.8-2.8l-2.8 2.8-1.4-1.4 2.8-2.8a4 4 0 0 1 5.6 "
    "5.6z\"/></svg><span class=\"said\" id=\"cl\" role=\"status\" hidden></span></button></div></div>"
    "<a class=\"via\" href=\"" R2_HOME_URL "\"><svg viewBox=\"0 0 607 607\" aria-hidden=\"true\">"
    "<circle cx=\"303.5\" cy=\"303.5\" r=\"119.2\"/><path d=\"M130 271.7c0-78.3 63.5-141.7 141.7-141.7h67.4"
    "c6.8 0 13.3-3.2 17.4-8.6l66.2-86C433.9 20.9 423.5 0 405.3 0H273.5C201 0 131.1 28.2 79.8 79.4 28.3 130.7 0 "
    "199 0 271.7v133.6c0 18.2 20.9 28.6 35.4 17.4l86-66.2c5.4-4.2 8.6-10.6 8.6-17.4z\"/><path d=\"M477 267.9v67.4"
    "c0 78.3-63.5 141.7-141.7 141.7h-67.4c-6.8 0-13.3 3.2-17.4 8.6l-66.2 86c-11.1 14.5-.8 35.4 17.4 35.4h133.6"
    "c72.6 0 140.8-28.3 192.1-79.6 51.3-51.3 79.6-119.6 79.6-192.1V201.7c0-18.2-20.9-28.6-35.4-17.4l-86 66.2"
    "c-5.4 4.2-8.6 10.6-8.6 17.4z\"/></svg><b>" APP_NAME "</b></a>";

// The player's script, after its strings (R2CSS, R2HTML, R2ICONS). It reads the page's data (the Worker's page), puts
// in the look, builds the page around the page's video and runs the controls: a click on the picture plays or
// pauses it, a scroll zooms into it around the cursor (1x to 8x) and a drag moves it there, , and . step a frame,
// [ and ] or Shift with , and . change the speed, a right-click offers Copy frame (the whole frame at its own size)
// and Reset zoom, and markers and the end of the cards' preview jump there. Paused, or after a step or a seek, the
// address ends in the time, #t=12.345 (without a new history entry); playing, it doesn't. A #t= in the address
// (seconds, m:ss or h:mm:ss) opens the clip paused there. A paused link shows the name and says so.
// Each marker's icon comes from the player's sheet, a dot for one the sheet doesn't have. The volume and mute are
// kept in the browser under one key, so every clip on the host opens at the last level.
static const char R2_PLAYER_JS1[] =
    "var d=document,$=function(i){return d.getElementById(i)},D,main=$('rk');"
    "function done(){d.documentElement.classList.remove('rk')}"
    "try{D=JSON.parse($('rk-data').textContent)}catch(e){}"
    "if(!D||!main){done();return}"
    "var st=d.createElement('style');st.textContent=R2CSS;d.head.appendChild(st);"
    "var v=main.querySelector('video');main.innerHTML=R2HTML;"
    "d.body.insertAdjacentHTML('afterbegin','<svg id=\"ei\" aria-hidden=\"true\">'+R2ICONS+'</svg>"
    "<div class=\"bg\" id=\"bg\"></div>');"
    "var bg=D.bg||D.p;if(bg)$('bg').style.backgroundImage='url(\"'+bg+'\")';"
    "$('ti').textContent=D.t||'Clip';var gm=$('gm');"
    "if(D.l){if(D.ic||D.em){var im=d.createElement('img');im.alt='';im.src=D.ic||D.em;if(D.ic)im.className='icon';"
    "gm.appendChild(im)}gm.appendChild(d.createTextNode(D.l))}else gm.remove();"
    "if(!v||D.x){$('pl').remove();$('ac').remove();$('ps').hidden=!D.x;done();return}"
    "var pl=$('pl'),vw=$('vw'),sc=$('sc'),ln=$('ln'),lb=$('lb'),S=[.1,.25,.5,1,1.5,2],si=3,fps=60,z=1,x=0,y=0,"
    "lastMT=-1,best=0,ticks=[],evs=[],quiet=0;"
    "vw.insertBefore(v,vw.firstChild);v.addEventListener('play',function(){$('bp').hidden=true},{once:true});"
    "vw.style.aspectRatio=(v.getAttribute('width')||16)+'/'+(v.getAttribute('height')||9);"
    "$('dl').href=v.src+(v.src.indexOf('?')<0?'?':'&')+'dl=1';"
    "var CB={pv:+D.pv||0,m:(D.m||[]).map(function(m){return[m[0],m[1],$('ei-'+m[2])?m[2]:'dot']})};"
    "if(!CB.m.length){ln.remove();ln=lb=null}"
    "function clock(s){s=Math.max(0,Math.floor(s));var h=Math.floor(s/3600),m=Math.floor(s/60)%60,r=s%60;"
    "return(h?h+':'+(m<10?'0':''):'')+m+':'+(r<10?'0':'')+r}"
    "v.controls=false;"
    "function D2(){return isFinite(v.duration)&&v.duration>0?v.duration:0}"
    "function ui(){var d=D2(),f=d?v.currentTime/d*100:0;$('dn').style.width=f+'%';$('hd').style.left=f+'%';"
    "$('tm').textContent=clock(v.currentTime)+' / '+clock(d);"
    "$('pi').setAttribute('d',v.paused?'M7 4l13 8-13 8z':'M6 4h4v16H6zM14 4h4v16h-4z');"
    "$('pb').setAttribute('aria-label',v.paused?'Play':'Pause');"
    "var vol=v.muted?0:v.volume,vl=$('vl');if(document.activeElement!==vl)vl.value=vol;"
    "vl.style.setProperty('--f',vol*100+'%');"
    "$('mi').setAttribute('d',!vol?'M4 9h4l5-4v14l-5-4H4zM16 9l5 6M21 9l-5 6':vol<.5?'M4 9h4l5-4v14l-5-4H4zM16 "
    "9.5a3.5 3.5 0 0 1 0 5':'M4 9h4l5-4v14l-5-4H4zM16 9.5a3.5 3.5 0 0 1 0 5M18.5 7a7 7 0 0 1 0 10')}"
    "function marks(){var d=D2(),tk=$('tk');if(!d||tk.childNodes.length)return;"
    "function add(t,pv){if(t<0||t>d)return;var i=document.createElement('i');"
    "i.className='tick'+(pv?' pv':'');i.style.left=t/d*100+'%';tk.appendChild(i);ticks.push(t);return i}"
    "if(CB.pv>0&&CB.pv<d){add(CB.pv,1);var k=$('kw');k.hidden=false;"
    "k.textContent='Keep watching from '+clock(CB.pv);k.onclick=function(){go(CB.pv);v.play()}}"
    "CB.m.forEach(function(m){var i=add(m[0]);if(!i||!ln)return;var b=document.createElement('button'),"
    "e={t:m[0],b:b,i:i,l:m[1],x:0};b.className='ev';b.type='button';b.setAttribute('aria-label',m[1]);"
    "b.innerHTML='<svg viewBox=\"0 0 14 14\"><use href=\"#ei-'+m[2]+'\"/></svg>';"
    "b.onclick=function(){go(e.t);say(e,1)};b.onpointerenter=function(){say(e)};"
    "b.onpointerleave=function(p){if(p.pointerType=='mouse')hush()};ln.appendChild(b);evs.push(e)});"
    "evs.sort(function(a,b){return a.t-b.t});lay()}"
    // Each icon over its moment on the bar, nudged apart where they would overlap, and kept inside the bar
    "function lay(){if(!evs.length)return;var W=ln.clientWidth,g=evs[0].b.offsetWidth+2,h=g/2,d=D2(),i;"
    "for(i=0;i<evs.length;i++){var e=evs[i];e.x=Math.max(h,e.t/d*W,i?evs[i-1].x+g:0)}"
    "for(i=evs.length-1;i>=0;i--)evs[i].x=Math.max(h,Math.min(evs[i].x,W-h,i<evs.length-1?evs[i+1].x-g:W));"
    "evs.forEach(function(e){e.b.style.left=e.x+'px'})}"
    // The label beside its icon: to its right, or to its left where the bar ends; the icons it covers hidden
    "function say(e,tap){hush();lb.textContent=e.l;lb.hidden=false;e.b.classList.add('on');"
    "e.i.classList.add('on');var w=lb.offsetWidth,W=ln.clientWidth,g=e.b.offsetWidth/2+4,"
    "l=e.x+g+w<=W?e.x+g:Math.max(0,e.x-g-w);lb.style.left=l+'px';evs.forEach(function(o){var r=o.b.offsetWidth/2;"
    "if(o!=e&&o.x+r>l&&o.x-r<l+w)o.b.classList.add('un')});if(tap)quiet=setTimeout(hush,2500)}"
    "function hush(){clearTimeout(quiet);if(lb)lb.hidden=true;evs.forEach(function(e){"
    "e.b.classList.remove('on','un');e.i.classList.remove('on')})}"
    "function go(t){v.currentTime=Math.min(D2()||t,Math.max(0,t));ui()}"
    "function step(n){v.pause();go(Math.round(v.currentTime*fps+n)/fps)}"
    "function speed(n){si=Math.min(S.length-1,Math.max(0,si+n));v.playbackRate=S[si];"
    "$('sp').textContent=S[si]+'x'}"
    "function toggle(){if(v.paused)v.play();else v.pause()}"
    "function where(){var u=location.href.split('#')[0],t=v.currentTime;"
    "if(v.paused&&t>0)u+='#t='+t.toFixed(3);if(u!=location.href)try{history.replaceState(history.state,'',u)}"
    "catch(e){}}";
static const char R2_PLAYER_JS2[] =
    "function frame(n,meta){if(lastMT>=0){var dt=meta.mediaTime-lastMT;"
    "if(dt>0.004&&dt<0.1&&(!best||dt<best)){best=dt;fps=Math.round(1/dt)}}lastMT=meta.mediaTime;"
    "v.requestVideoFrameCallback(frame)}"
    "if(v.requestVideoFrameCallback)v.requestVideoFrameCallback(frame);"
    "try{var sv=JSON.parse(localStorage.getItem('rekodr-volume'));if(sv){var n=+sv.v;if(n>=0&&n<=1)v.volume=n;"
    "v.muted=!!sv.m}}catch(e){}"
    "v.addEventListener('volumechange',function(){try{localStorage.setItem('rekodr-volume',"
    "JSON.stringify({v:v.volume,m:v.muted}))}catch(e){}});"
    "['play','pause','timeupdate','seeked','volumechange'].forEach(function(e){v.addEventListener(e,ui)});"
    "['play','pause','seeked'].forEach(function(e){v.addEventListener(e,where)});"
    "v.addEventListener('loadedmetadata',function(){marks();ui();"
    "var h=/[#&]t=([0-9:.]+)/.exec(location.hash),t=0;if(h){h[1].split(':').forEach(function(p){"
    "t=t*60+(+p||0)});go(t)}});"
    "if(v.readyState>0)v.dispatchEvent(new Event('loadedmetadata'));"
    "(function tick(){if(!v.paused)ui();requestAnimationFrame(tick)})();"
    "var drag=0;function at(e){var r=sc.getBoundingClientRect(),d=D2(),t=(e.clientX-r.left)/r.width*d;"
    "ticks.forEach(function(k){if(Math.abs(k-t)/d*r.width<6)t=k});go(t)}"
    "sc.onpointerdown=function(e){drag=1;sc.setPointerCapture(e.pointerId);at(e)};"
    "sc.onpointermove=function(e){if(drag)at(e)};sc.onpointerup=function(){drag=0};"
    "function zoom(){var r=vw.getBoundingClientRect();x=Math.min(0,Math.max(r.width*(1-z),x));"
    "y=Math.min(0,Math.max(r.height*(1-z),y));v.style.transform=z>1?'translate('+x+'px,'+y+'px) scale('+z+')':'';"
    "vw.classList.toggle('z',z>1)}"
    "function unzoom(){z=1;x=y=0;zoom()}"
    "vw.addEventListener('wheel',function(e){e.preventDefault();var r=vw.getBoundingClientRect(),"
    "cx=e.clientX-r.left,cy=e.clientY-r.top,n=Math.min(8,Math.max(1,z*(e.deltaY<0?1.25:1/1.25)));"
    "x=cx-(cx-x)*n/z;y=cy-(cy-y)*n/z;z=n;zoom()},{passive:false});"
    "var pan=null;vw.onpointerdown=function(e){if(e.button)return;"
    "pan={x:e.clientX,y:e.clientY,ox:x,oy:y,m:0};vw.setPointerCapture(e.pointerId)};"
    "vw.onpointermove=function(e){if(!pan)return;var dx=e.clientX-pan.x,dy=e.clientY-pan.y;"
    "if(Math.abs(dx)+Math.abs(dy)>4)pan.m=1;if(pan.m&&z>1){vw.classList.add('d');x=pan.ox+dx;y=pan.oy+dy;zoom()}};"
    "vw.onpointerup=function(){if(pan&&!pan.m)toggle();pan=null;vw.classList.remove('d')};"
    "vw.onpointercancel=function(){pan=null;vw.classList.remove('d')};"
    "vw.ondblclick=unzoom;window.addEventListener('resize',function(){zoom();lay();shut()});"
    "var mn=$('mn');function shut(){mn.hidden=true}"
    "vw.oncontextmenu=function(e){e.preventDefault();$('mz').hidden=z<=1;mn.hidden=false;"
    "var w=mn.offsetWidth,h=mn.offsetHeight;mn.style.left=Math.max(4,Math.min(e.clientX,innerWidth-w-4))+'px';"
    "mn.style.top=Math.max(4,Math.min(e.clientY,innerHeight-h-4))+'px';$('mf').focus({preventScroll:true})};"
    "document.addEventListener('pointerdown',function(e){if(!mn.contains(e.target))shut()},true);"
    "window.addEventListener('scroll',shut,true);window.addEventListener('blur',shut);"
    "$('mz').onclick=function(){shut();unzoom()};"
    "$('mf').onclick=function(){shut();var c=d.createElement('canvas');c.width=v.videoWidth;c.height=v.videoHeight;"
    "function no(){said('Couldn\\'t copy the frame')}"
    "if(!c.width||!navigator.clipboard||!window.ClipboardItem)return no();"
    "try{c.getContext('2d').drawImage(v,0,0);navigator.clipboard.write([new ClipboardItem({'image/png':"
    "new Promise(function(ok,bad){c.toBlob(function(b){b?ok(b):bad()},'image/png')})})])"
    ".then(function(){said('Frame copied')},no)}catch(e){no()}};"
    "$('pb').onclick=toggle;$('fb').onclick=function(){step(-1)};$('ff').onclick=function(){step(1)};"
    "$('sp').onclick=function(){speed(si<S.length-1?1:-si)};"
    "function mute(){if(v.muted||!v.volume){v.muted=false;if(!v.volume)v.volume=1}else v.muted=true}"
    "$('mu').onclick=mute;$('vl').oninput=function(){v.volume=+this.value;v.muted=!v.volume;ui()};"
    "$('fs').onclick=function(){if(document.fullscreenElement)document.exitFullscreen();"
    "else if(pl.requestFullscreen)pl.requestFullscreen();else if(v.webkitEnterFullscreen)v.webkitEnterFullscreen()};"
    "document.addEventListener('fullscreenchange',function(){pl.classList.toggle('full',"
    "document.fullscreenElement==pl);zoom();lay()});"
    "function said(s){var c=$('cl');c.textContent=s;c.hidden=false;clearTimeout(c.q);"
    "c.q=setTimeout(function(){c.hidden=true},1500)}"
    "$('cp').onclick=function(){var u=location.href.split('#')[0],t=v.currentTime;"
    "if(t>0)u+='#t='+(v.paused?t.toFixed(3):Math.floor(t));"
    "if(navigator.clipboard)navigator.clipboard.writeText(u).then(function(){said(t>=1?'Copied at '+clock(t):"
    "'Copied')},function(){prompt('Link',u)});else prompt('Link',u)};"
    "document.addEventListener('keydown',function(e){var k=e.key,b=e.target.tagName=='BUTTON';"
    "if(e.ctrlKey||e.metaKey||e.altKey||e.target.tagName=='INPUT')return;"
    "if(!mn.hidden){if(k=='Escape'){shut();e.preventDefault()}return}"
    "var c=e.code=='Comma'?-1:e.code=='Period'?1:0;"
    "if(c&&e.shiftKey||k=='<'||k=='>')speed(c||(k=='<'?-1:1));else if(c||k==','||k=='.')step(c||(k==','?-1:1));"
    "else if(k=='[')speed(-1);else if(k==']')speed(1);"
    "else if((k==' '&&!b)||k=='k')toggle();else if(k=='ArrowLeft')go(v.currentTime-5);"
    "else if(k=='ArrowRight')go(v.currentTime+5);else if(k=='m')mute();"
    "else if(k=='f')$('fs').onclick();else if(k=='0'||k=='Escape'&&z>1)unzoom();else return;"
    "e.preventDefault()});ui();done()";

// `s` as the inside of a JavaScript string in double quotes.
static void r2_js_text(const char *s, char *out, i32 cap, i32 *len)
{
    for (; *s && *len < cap - 2; s++) {
        if (*s == '"' || *s == '\\') out[(*len)++] = '\\';
        out[(*len)++] = *s;
    }
    out[*len] = 0;
}

// The shared player: its strings (the CSS with Onest in it, the page's markup, every event icon from the app's own
// (evi_svg) and a dot for a marker with none), then its script. Returns the length, 0 if it didn't fit.
static i32 r2_player_js(char *out, i32 cap)
{
    i32 len = 0;
    auto put = [&](const char *s) {
        i32 n = (i32)strlen(s);
        if (len + n < cap) memcpy(out + len, s, n + 1), len += n;
        else len = cap;
    };
    put("(function(){var R2CSS=\"");
    r2_js_text(R2_PLAYER_FONT, out, cap, &len);
    r2_js_text(ONEST_LATIN_WOFF2, out, cap, &len);
    r2_js_text(R2_PLAYER_CSS, out, cap, &len);
    put("\",R2HTML=\"");
    r2_js_text(R2_PLAYER_HTML, out, cap, &len);
    put("\",R2ICONS=\"");
    char key[32];
    for (i32 i = 1; evi_key_at(i, key, sizeof key) && len < cap; i++) {
        char svg[2048], sym[2200];
        if (!evi_svg(key, svg, sizeof svg)) continue;
        snprintf(sym, sizeof sym, "<symbol id=\"ei-%s\" viewBox=\"0 0 14 14\">%s</symbol>", key, svg);
        r2_js_text(sym, out, cap, &len);
    }
    r2_js_text("<symbol id=\"ei-dot\" viewBox=\"0 0 14 14\"><circle cx=\"7\" cy=\"7\" r=\"3\"/></symbol>", out, cap, &len);
    put("\";");
    put(R2_PLAYER_JS1);
    put(R2_PLAYER_JS2);
    put("})()\n");
    return len < cap - 1 ? len : 0;
}

// page.json's format. The clip pages' Worker (clips/worker.js, whose FORMAT is this) reads its own format and the one
// before in full, and any other as a plain page with the video and its title.
static const i32 R2_PAGE_FORMAT = 1;

// A page's data for the clip pages' Worker, which builds the page and Discord's card from it (clips/worker.js reads
// each field and makes the links from the page's address): its `format`, the clip's
// `version`, `social` (R2Share.social: what cards play), whether it's `paused`, the page's parts and the card's. All
// ASCII. Returns the length, 0 if it didn't fit.
static i32 r2_page_data(const R2PageParts &p, const EmbedCard &card, i32 version, i32 social, bool paused, char *out,
                        i32 cap)
{
    i32 len = 0;
    out[0] = 0;
    auto put = [&](const char *fmt, auto... a) {
        if (len < cap) len += snprintf(out + len, cap - len, fmt, a...);
    };
    auto text = [&](const char *name, const char *s) {
        put("\"%s\":\"", name);
        if (len < cap) r2_json_text(s ? s : "", false, out, cap, &len);
        put("\",");
    };
    put("{\"format\":%d,\"version\":%d,\"social\":%d,\"paused\":%s,\"buttons\":%s,", R2_PAGE_FORMAT, version, social,
        paused ? "true" : "false", card.buttons ? "true" : "false");
    text("title", p.title && p.title[0] ? p.title : "Clip");
    text("name", card.title);
    text("line", card.line);
    text("tag", card.tag);
    put("\"at\":%d,", card.tag_at);
    text("emoji", card.icon && emoji_ok(p.emoji) ? p.emoji : "");
    text("icon", p.icon);
    text("art", p.art);
    put("\"w\":%d,\"h\":%d,\"ew\":%d,\"eh\":%d,\"tw\":%d,\"th\":%d,\"accent\":%u,\"preview\":%.3f,\"marks\":[",
        p.w, p.h, p.ew, p.eh, p.tw, p.th, p.accent & 0xffffff, p.preview);
    bool first = true;
    for (const char *m = p.marks ? p.marks : ""; *m && len + 32 < cap;) {
        const char *end = strchr(m, R2_MARK_SEP);
        size_t n = end ? (size_t)(end - m) : strlen(m);
        f64 at;
        char key[32], label[300];
        if (r2_mark_split(m, n, &at, key, sizeof key, label, sizeof label)) {
            put("%s[%.3f,\"", first ? "" : ",", at);
            if (len < cap) r2_json_text(label, false, out, cap, &len);
            put("\",\"%s\"]", key[0] ? key : "dot");
            first = false;
        }
        m += n;
        if (*m) m++;
    }
    put("]}");
    return len < cap - 1 ? len : 0;
}

// ---------------------------------------------------------------------------------------------------------------
// The API token and the sign-in's refresh token, in Windows' Credential Manager. A test copy (REKODR_HOME) keeps
// its own. The API token is the one Rekodr made for the bucket at sign-in. The bucket's S3
// keys come from it: the access key is the token's id, the secret the SHA-256 of the token (r2_token_secret).

static void r2_cred_target(wchar_t *out, i32 cap, bool signin)
{
    u32 h = test_home_hash();
    const wchar_t *what = signin ? L"r2-signin" : L"r2";
    if (h) swprintf(out, cap, L"rekodr-%08x/%ls", h, what);
    else swprintf(out, cap, L"rekodr/%ls", what);
}

static bool r2_token_get(char *out, i32 cap, bool signin = false)
{
    out[0] = 0;
    wchar_t target[64];
    r2_cred_target(target, COUNT(target), signin);
    CREDENTIALW *cred = 0;
    if (!CredReadW(target, CRED_TYPE_GENERIC, 0, &cred)) return false;
    i32 n = (i32)cred->CredentialBlobSize;
    if (n >= cap) n = cap - 1;
    memcpy(out, cred->CredentialBlob, n);
    out[n] = 0;
    CredFree(cred);
    return out[0] != 0;
}

// Stores the token; "" removes it.
static void r2_token_store(const char *s, bool signin = false)
{
    wchar_t target[64];
    r2_cred_target(target, COUNT(target), signin);
    i8 &cache = signin ? g_r2.signed_in : g_r2.has_token;
    if (g_r2_stub) {
        cache = s && s[0] ? 1 : -1;
        return;
    }
    if (!s || !s[0]) {
        CredDeleteW(target, CRED_TYPE_GENERIC, 0);
        cache = -1;
        return;
    }
    CREDENTIALW cred = {};
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = target;
    cred.CredentialBlobSize = (DWORD)strlen(s);
    cred.CredentialBlob = (LPBYTE)s;
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
    cred.UserName = (wchar_t *)L"rekodr";
    if (CredWriteW(&cred, 0)) cache = 1;
    else log_line("r2: couldn't store the %s (%d)", signin ? "sign-in" : "API token", (int)GetLastError());
}

static bool r2_has_token()
{
    if (!g_r2.has_token) {
        char s[256];
        g_r2.has_token = r2_token_get(s, sizeof s) ? 1 : -1;
        SecureZeroMemory(s, sizeof s);
    }
    return g_r2.has_token > 0;
}

// Signed in with Cloudflare (a refresh token is kept).
static bool r2_signed_in()
{
    if (!g_r2.signed_in) {
        char s[1024];
        g_r2.signed_in = r2_token_get(s, sizeof s, true) ? 1 : -1;
        SecureZeroMemory(s, sizeof s);
    }
    return g_r2.signed_in > 0;
}

static bool r2_ready()
{
    const Config &c = g_app.config;
    return c.r2_account[0] && c.r2_access_key[0] && c.r2_bucket[0] && c.r2_public_url[0] && r2_has_token();
}

// The bucket has been set up: Share's rule sends links there.
static bool r2_set_up()
{
    const Config &c = g_app.config;
    return c.r2_account[0] && c.r2_access_key[0];
}

// ---------------------------------------------------------------------------------------------------------------
// AWS Signature V4, which R2's S3 API takes (region "auto", service "s3").

static bool r2_sha256(const void *data, size_t n, u8 out[32], const void *key = 0, size_t key_len = 0)
{
    BCRYPT_ALG_HANDLE alg = 0;
    BCRYPT_HASH_HANDLE h = 0;
    bool ok = BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, 0,
                                                         key ? BCRYPT_ALG_HANDLE_HMAC_FLAG : 0)) &&
              BCRYPT_SUCCESS(BCryptCreateHash(alg, &h, 0, 0, (PUCHAR)key, (ULONG)key_len, 0)) &&
              BCRYPT_SUCCESS(BCryptHashData(h, (PUCHAR)data, (ULONG)n, 0)) &&
              BCRYPT_SUCCESS(BCryptFinishHash(h, out, 32, 0));
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

static void r2_hex(const u8 *b, i32 n, char *out)
{
    for (i32 i = 0; i < n; i++) snprintf(out + i * 2, 3, "%02x", b[i]);
}

// The bucket's S3 secret key for an API token: the token's SHA-256 in lower-case hex
static void r2_token_secret(const char *token, char out[65])
{
    u8 h[32];
    out[0] = 0;
    if (r2_sha256(token, strlen(token), h)) r2_hex(h, 32, out);
    SecureZeroMemory(h, sizeof h);
}

// Rekodr's space (r2_space), with the lock held
static i64 r2_cap_locked() { return r2_space(r2_others_locked()); }

static bool r2_may_clear_locked() { return r2_may_clear(r2_others_locked()); }

static i64 r2_cap_now()
{
    AcquireSRWLockExclusive(&g_r2.lock);
    i64 n = r2_cap_locked();
    ReleaseSRWLockExclusive(&g_r2.lock);
    return n;
}

// What the account's other buckets hold, for Options; -1 when not known.
static i64 r2_others_now()
{
    AcquireSRWLockShared(&g_r2.lock);
    i64 n = r2_others_locked();
    ReleaseSRWLockShared(&g_r2.lock);
    return n;
}

static bool r2_conf(R2Conf *out)
{
    const Config &c = g_app.config;
    *out = {};
    str_set(out->account, c.r2_account);
    str_set(out->access, c.r2_access_key);
    str_set(out->bucket, c.r2_bucket);
    str_set(out->public_url, c.r2_public_url);
    char token[256];
    if (r2_token_get(token, sizeof token)) r2_token_secret(token, out->secret);
    SecureZeroMemory(token, sizeof token);
    return out->account[0] && out->access[0] && out->secret[0] && out->bucket[0] && out->public_url[0];
}

struct SigHeader {
    const char *name, *value; // name in lower case; given sorted by name
};

// The Authorization header's value for a request. `uri` and `query` are as sent (already encoded, the query's
// parameters sorted); `amz_date` is "YYYYMMDDTHHMMSSZ".
static void sigv4_auth(const char *method, const char *uri, const char *query, const SigHeader *h, i32 n,
                       const char *payload_hash, const char *access, const char *secret, const char *amz_date,
                       const char *region, const char *service, char *out, i32 cap)
{
    static thread_local char canon[4096], to_sign[1024];
    char signed_names[256] = "";
    i32 len = snprintf(canon, sizeof canon, "%s\n%s\n%s\n", method, uri, query);
    for (i32 i = 0; i < n; i++) {
        len += snprintf(canon + len, sizeof canon - len, "%s:%s\n", h[i].name, h[i].value);
        if (i) strncat(signed_names, ";", sizeof signed_names - strlen(signed_names) - 1);
        strncat(signed_names, h[i].name, sizeof signed_names - strlen(signed_names) - 1);
    }
    snprintf(canon + len, sizeof canon - len, "\n%s\n%s", signed_names, payload_hash);

    u8 hash[32];
    char hash_hex[65];
    r2_sha256(canon, strlen(canon), hash);
    r2_hex(hash, 32, hash_hex);
    char day[9], scope[128];
    snprintf(day, sizeof day, "%.8s", amz_date);
    snprintf(scope, sizeof scope, "%s/%s/%s/aws4_request", day, region, service);
    snprintf(to_sign, sizeof to_sign, "AWS4-HMAC-SHA256\n%s\n%s\n%s", amz_date, scope, hash_hex);

    char first[128];
    snprintf(first, sizeof first, "AWS4%s", secret);
    u8 k[32];
    r2_sha256(day, strlen(day), k, first, strlen(first));
    r2_sha256(region, strlen(region), k, k, 32);
    r2_sha256(service, strlen(service), k, k, 32);
    r2_sha256("aws4_request", 12, k, k, 32);
    u8 sig[32];
    char sig_hex[65];
    r2_sha256(to_sign, strlen(to_sign), sig, k, 32);
    r2_hex(sig, 32, sig_hex);
    SecureZeroMemory(first, sizeof first);
    SecureZeroMemory(k, sizeof k);
    snprintf(out, cap, "AWS4-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, Signature=%s", access, scope,
             signed_names, sig_hex);
}

// Percent-encodes everything but A-Z a-z 0-9 - _ . ~ (S3's rule for query values).
static void r2_uri_encode(const char *s, char *out, i32 cap)
{
    i32 n = 0;
    for (; *s && n < cap - 4; s++) {
        u8 c = (u8)*s;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out[n++] = (char)c;
        else n += snprintf(out + n, cap - n, "%%%02X", c);
    }
    out[n] = 0;
}

// The text of the first <tag>...</tag> in an XML answer.
static bool r2_xml(const char *xml, const char *tag, char *out, i32 cap)
{
    out[0] = 0;
    char open[64], close[64];
    snprintf(open, sizeof open, "<%s>", tag);
    snprintf(close, sizeof close, "</%s>", tag);
    const char *a = xml ? strstr(xml, open) : 0;
    const char *b = a ? strstr(a, close) : 0;
    if (!b) return false;
    a += strlen(open);
    snprintf(out, cap, "%.*s", (int)(b - a), a);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Requests to the bucket (worker thread)

struct R2Body {
    const char *mem; // or
    HANDLE      file;
    i64         offset, len;
};

struct R2Progress {
    u32 job;
    i64 done, total;
};

// Tests stand in for the network here: while set, every request to the bucket and to the hosts goes to it instead.
// `where` is the key (the bucket) or the address (a host).
static u32 (*r2_net_fake)(const char *method, const char *where, const char *query, const char *cond, R2Progress *prog, char *resp,
                          i32 cap, char *etag, i32 etag_cap);

// Whether job `job` was cancelled (r2_cancel). Any thread.
static bool r2_cancelled(u32 job)
{
    bool c = false;
    AcquireSRWLockShared(&g_r2.lock);
    for (i32 i = 0; i < COUNT(g_r2.jobs); i++)
        if (job && g_r2.jobs[i].id == job) c = g_r2.cancel[i] != 0;
    ReleaseSRWLockShared(&g_r2.lock);
    return c;
}

static void r2_set_progress(u32 job, f32 p)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    for (i32 i = 0; i < COUNT(g_r2.jobs); i++)
        if (job && g_r2.jobs[i].id == job) g_r2.jobs[i].progress = p;
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// One signed request to <account>.r2.cloudflarestorage.com/<bucket>/<key>?<query>. Returns the status (0 = no
// answer); the answer's body (cut at resp_cap) goes to resp and its ETag to etag.
// Whether a request writes a new object (PutObject, CopyObject, CreateMultipartUpload): those name the Standard
// storage class, the only one with R2's free tier, whatever the bucket's default is.
static bool r2_writes_object(const char *method, const char *query)
{
    return (!strcmp(method, "PUT") && !query[0]) || (!strcmp(method, "POST") && !strcmp(query, "uploads="));
}

static void r2_s3_check(const R2Conf &c, u32 status, const char *resp);
static bool r2_ok(u32 status) { return status >= 200 && status < 300; }

static u32 r2_send(const R2Conf &c, const char *method, const char *key, const char *query, const R2Body &body,
                   const char *content_type, char *resp, i32 resp_cap, char *etag = 0, i32 etag_cap = 0,
                   R2Progress *prog = 0, const char *copy_from = 0, const char *cond = 0, HANDLE sink = 0)
{
    if (resp_cap) resp[0] = 0;
    if (etag_cap) etag[0] = 0;
    if (r2_net_fake) {
        static thread_local char got[4096];
        u32 s = r2_net_fake(method, key, query, cond, prog, sink ? got : resp, sink ? sizeof got : resp_cap, etag,
                            etag_cap);
        if (resp_cap) r2_s3_check(c, s, resp);
        if (sink && r2_ok(s)) {
            DWORD wrote = 0, n = (DWORD)strlen(got);
            if (!WriteFile(sink, got, n, &wrote, 0) || wrote != n) s = 0;
        }
        return s;
    }
    char host[128], uri[256], date[20], auth[512], hdrs[1024];
    snprintf(host, sizeof host, "%s.r2.cloudflarestorage.com", c.account);
    snprintf(uri, sizeof uri, "/%s/%s", c.bucket, key);
    SYSTEMTIME t;
    GetSystemTime(&t);
    snprintf(date, sizeof date, "%04d%02d%02dT%02d%02d%02dZ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
             t.wSecond);
    // CopyObject names its source in x-amz-copy-source, and a new object its storage class, signed with the rest
    // (in name order)
    char source[160] = "";
    if (copy_from) snprintf(source, sizeof source, "/%s/%s", c.bucket, copy_from);
    bool standard = r2_writes_object(method, query);
    SigHeader h[5];
    i32 nh = 0;
    h[nh++] = {"host", host};
    h[nh++] = {"x-amz-content-sha256", "UNSIGNED-PAYLOAD"};
    if (copy_from) h[nh++] = {"x-amz-copy-source", source};
    h[nh++] = {"x-amz-date", date};
    if (standard) h[nh++] = {"x-amz-storage-class", "STANDARD"};
    sigv4_auth(method, uri, query, h, nh, "UNSIGNED-PAYLOAD", c.access, c.secret, date, "auto", "s3", auth,
               sizeof auth);
    snprintf(hdrs, sizeof hdrs,
             "x-amz-content-sha256: UNSIGNED-PAYLOAD\r\nx-amz-date: %s\r\nAuthorization: %s%s%s%s%s%s%s%s", date, auth,
             content_type ? "\r\nContent-Type: " : "", content_type ? content_type : "",
             copy_from ? "\r\nx-amz-copy-source: " : "", source,
             standard ? "\r\nx-amz-storage-class: STANDARD" : "", cond ? "\r\n" : "", cond ? cond : "");

    wchar_t whost[128], wmethod[16], wpath[1024], whdrs[1024];
    char path[1024];
    snprintf(path, sizeof path, "%s%s%s", uri, query[0] ? "?" : "", query);
    utf8_to_wide(host, whost, COUNT(whost));
    utf8_to_wide(method, wmethod, COUNT(wmethod));
    utf8_to_wide(path, wpath, COUNT(wpath));
    utf8_to_wide(hdrs, whdrs, COUNT(whdrs));

    u32 status = 0;
    HINTERNET session = WinHttpOpen(L"rekodr", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, 0, 0, 0);
    HINTERNET conn = session ? WinHttpConnect(session, whost, INTERNET_DEFAULT_HTTPS_PORT, 0) : 0;
    HINTERNET req = conn ? WinHttpOpenRequest(conn, wmethod, wpath, 0, 0, 0, WINHTTP_FLAG_SECURE) : 0;
    if (req) {
        WinHttpSetTimeouts(req, 15000, 15000, 60000, 120000);
        DWORD total = (DWORD)body.len;
        bool sent = WinHttpSendRequest(req, whdrs, (DWORD)-1L, body.mem ? (void *)body.mem : 0,
                                       body.mem ? total : 0, total, 0) != 0;
        if (sent && body.file) {
            static thread_local u8 *buf;
            if (!buf) buf = (u8 *)malloc(1 << 20);
            LARGE_INTEGER at;
            at.QuadPart = body.offset;
            sent = SetFilePointerEx(body.file, at, 0, FILE_BEGIN) != 0;
            i64 left = body.len;
            while (sent && left > 0) {
                DWORD want = (DWORD)(left < (1 << 20) ? left : (1 << 20)), got = 0, wrote = 0;
                if (!ReadFile(body.file, buf, want, &got, 0) || got != want) { sent = false; break; }
                if (!WinHttpWriteData(req, buf, got, &wrote) || wrote != got) { sent = false; break; }
                left -= got;
                if (prog) {
                    prog->done += got;
                    r2_set_progress(prog->job, (f32)((f64)prog->done / (f64)prog->total));
                }
                if (g_r2.stop || (prog && r2_cancelled(prog->job))) sent = false; // dropped: R2 keeps none of it
            }
        }
        DWORD code = 0, len = sizeof code;
        if (sent && WinHttpReceiveResponse(req, 0) &&
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, 0, &code, &len, 0))
            status = code;
        if (status && etag_cap) {
            wchar_t w[128];
            DWORD wlen = sizeof w;
            if (WinHttpQueryHeaders(req, WINHTTP_QUERY_ETAG, 0, w, &wlen, 0)) wide_to_utf8(w, etag, etag_cap);
        }
        i32 have = 0;
        while (status && resp_cap) {
            char chunk[4096];
            DWORD got = 0;
            if (!WinHttpReadData(req, chunk, sizeof chunk, &got) || !got) break;
            i32 take = (i32)got < resp_cap - 1 - have ? (i32)got : resp_cap - 1 - have;
            memcpy(resp + have, chunk, take);
            have += take;
            resp[have] = 0;
        }
        // A sink takes a good answer's body, the whole of it; one it couldn't take is no answer
        while (status && sink && r2_ok(status)) {
            static thread_local u8 *chunk;
            if (!chunk) chunk = (u8 *)malloc(1 << 20);
            DWORD got = 0, wrote = 0;
            if (!WinHttpReadData(req, chunk, 1 << 20, &got)) status = 0;
            if (!got) break;
            if (!WriteFile(sink, chunk, got, &wrote, 0) || wrote != got) status = 0;
            if (g_r2.stop) status = 0;
        }
        if (!status) DEV_LOG("r2: %s %s: no answer (error %d)", method, path, (int)GetLastError());
    }
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (session) WinHttpCloseHandle(session);
    if (resp_cap) r2_s3_check(c, status, resp);
    return status;
}

// Why the bucket said no, for the player: R2's error code, or the status.
static void r2_why(u32 status, const char *resp, const R2Conf &c, char *out, i32 cap)
{
    char code[64];
    r2_xml(resp, "Code", code, sizeof code);
    if (!status) snprintf(out, cap, "Couldn't reach %s.r2.cloudflarestorage.com: check the account ID", c.account);
    else if (!strcmp(code, "NoSuchBucket")) snprintf(out, cap, "There's no bucket named %s", c.bucket);
    else if (!strcmp(code, "InvalidAccessKeyId") || !strcmp(code, "SignatureDoesNotMatch"))
        snprintf(out, cap, "The bucket didn't take the keys: check the access key and secret");
    else if (status == 401 || status == 403)
        snprintf(out, cap, "The keys can't write to %s: give the token Object Read & Write", c.bucket);
    else snprintf(out, cap, "The bucket answered %u%s%s", status, code[0] ? " " : "", code);
}

static void r2_load_locked();
static void r2_save_locked();
static void r2_post(R2EventKind kind, i64 b);
static void toast_notice(const char *title, const char *text, bool failed); // toast.cpp
static void toast_notice_action(const char *title, const char *text, bool failed, const char *action,
                                const char *url); // toast.cpp

// Sign in again: Cloudflare turned the bucket's key away, or the bucket is gone. config_dir\signin.txt holds the
// "<account>/<bucket>" it happened to, kept over restarts until a setup works (r2_set_status with R2_SETUP_OK).
// Until then links are refused (R2_SIGN_IN_AGAIN), and the background reads, page rewrites, Worker deploys and
// pauses wait (r2_background), so nothing is tried again and the log gets one line.
static Path r2_lost_file() { return path_join(g_app.paths.config_dir, L"signin.txt"); }

// Whether the bucket `bucket` in `account` needs a new sign-in. Takes the lock.
static bool r2_lost(const char *account, const char *bucket)
{
    char line[120];
    snprintf(line, sizeof line, "%s/%s\n", account, bucket);
    AcquireSRWLockExclusive(&g_r2.lock);
    if (!g_r2.lost_read) {
        g_r2.lost_read = true;
        i64 n = 0;
        char *text = read_file(r2_lost_file().s, &n);
        snprintf(g_r2.lost, sizeof g_r2.lost, "%s", text ? text : "");
        free(text);
    }
    bool lost = account[0] && !strcmp(g_r2.lost, line);
    ReleaseSRWLockExclusive(&g_r2.lock);
    return lost;
}

// Marks the bucket in `c` as needing a new sign-in; `why` goes in the log, once.
static void r2_lose(const R2Conf &c, const char *why)
{
    if (!c.account[0] || r2_lost(c.account, c.bucket)) return;
    char line[120];
    snprintf(line, sizeof line, "%s/%s\n", c.account, c.bucket);
    AcquireSRWLockExclusive(&g_r2.lock);
    str_set(g_r2.lost, line);
    g_r2.gen++;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!write_whole_file(r2_lost_file().s, line)) log_line("r2: couldn't write signin.txt");
    log_line("r2: %s: links and the bucket's background work wait for a new sign-in", why);
    r2_post(R2_EV_USAGE, 0);
}

// A setup worked: whatever needed a new sign-in doesn't any more.
static void r2_found_again()
{
    AcquireSRWLockExclusive(&g_r2.lock);
    bool had = g_r2.lost[0] || !g_r2.lost_read;
    g_r2.lost[0] = 0;
    g_r2.lost_read = true;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (had) DeleteFileW(r2_lost_file().s);
}

// The bucket's answer to a request: one saying the bucket is gone or doesn't know the key marks it (r2_lose).
static void r2_s3_check(const R2Conf &c, u32 status, const char *resp)
{
    if (status != 403 && status != 404) return;
    char code[64];
    r2_xml(resp, "Code", code, sizeof code);
    if (!strcmp(code, "NoSuchBucket")) r2_lose(c, "the bucket is gone");
    else if (!strcmp(code, "InvalidAccessKeyId")) r2_lose(c, "the bucket doesn't know Rekodr's key any more");
}

static int r2_cmp_u64(const void *x, const void *y)
{
    u64 a = *(const u64 *)x, b = *(const u64 *)y;
    return a < b ? -1 : a > b;
}

// A link whose file isn't in the bucket any more: removed, so it shows as gone and can be shared again.
static void r2_mark_gone(R2Share &s)
{
    s.removed = true;
    s.paused = 0;
    s.hidden[0] = 0;
}

// Whether a copy inside the bucket failed because its source isn't there (S3's NoSuchKey).
static bool r2_source_gone(u32 status, const char *resp)
{
    return status == 404 && strstr(resp, "<Code>NoSuchKey</Code>");
}

// Marks removed each share the bucket should hold but a full listing didn't have: deleted outside Rekodr (the
// dashboard, a lifecycle rule, another bucket picked). `listed` is the fnv64 of every listed key, sorted. Shares put
// up after the listing began (`listed_from`) are left alone. Returns how many were marked.
static i32 r2_mark_missing(R2Share *shares, i32 count, const u64 *listed, i32 n, i64 listed_from)
{
    i32 marked = 0;
    for (i32 i = 0; i < count; i++) {
        R2Share &s = shares[i];
        if (!r2_in_bucket(s) || s.moving || s.uploaded_us >= listed_from) continue;
        const char *k = r2_object_key(s);
        u64 h = fnv64(k, strlen(k));
        if (bsearch(&h, listed, n, sizeof h, r2_cmp_u64)) continue;
        r2_mark_gone(s);
        marked++;
    }
    return marked;
}

// The total size of everything in the bucket (ListObjectsV2), Rekodr's or not, -1 if it couldn't be listed. A full
// listing also marks removed the links whose file isn't there any more (r2_mark_missing).
static i64 r2_bucket_bytes(const R2Conf &c)
{
    const i32 cap = 1 << 20;
    char *resp = (char *)malloc(cap);
    char token[1024] = "";
    i64 total = 0, from = now_us();
    i32 nkeys = 0, kcap = 4096;
    u64 *keys = (u64 *)malloc(kcap * sizeof(u64));
    bool full = false;
    for (i32 page = 0; page < 1000 && total >= 0; page++) {
        char query[2200], enc[2048];
        r2_uri_encode(token, enc, sizeof enc);
        if (token[0]) snprintf(query, sizeof query, "continuation-token=%s&list-type=2", enc);
        else snprintf(query, sizeof query, "list-type=2");
        u32 status = r2_send(c, "GET", "", query, R2Body{}, 0, resp, cap);
        if (!r2_ok(status)) {
            log_line("r2: couldn't list the bucket (%u)", status);
            total = -1;
            break;
        }
        for (const char *p = strstr(resp, "<Size>"); p; p = strstr(p + 6, "<Size>")) total += _atoi64(p + 6);
        for (const char *p = strstr(resp, "<Key>"); p; p = strstr(p + 5, "<Key>")) {
            const char *e = strstr(p + 5, "</Key>");
            if (!e) break;
            if (nkeys == kcap) keys = (u64 *)realloc(keys, (kcap *= 2) * sizeof(u64));
            keys[nkeys++] = fnv64(p + 5, e - (p + 5));
        }
        if (!strstr(resp, "<IsTruncated>true</IsTruncated>")) {
            full = true;
            break;
        }
        if (!r2_xml(resp, "NextContinuationToken", token, sizeof token)) break;
    }
    free(resp);
    if (total >= 0) {
        if (full) qsort(keys, nkeys, sizeof(u64), r2_cmp_u64);
        AcquireSRWLockExclusive(&g_r2.lock);
        g_r2.bucket_bytes = total;
        i32 gone = 0;
        if (full) {
            r2_load_locked();
            gone = r2_mark_missing(g_r2.shares, g_r2.count, keys, nkeys, from);
            if (gone) r2_save_locked();
        }
        ReleaseSRWLockExclusive(&g_r2.lock);
        if (gone) {
            log_line("r2: %d link%s gone from the bucket, marked removed", gone, gone > 1 ? "s" : "");
            r2_post(R2_EV_HISTORY, 0);
        }
    }
    free(keys);
    return total;
}

// What's in the bucket that the history doesn't count (under the lock): `listed` less the live shares, 0 when the
// bucket couldn't be listed.
static i64 r2_untracked_locked(i64 listed)
{
    if (listed < 0) return 0;
    for (i32 i = 0; i < g_r2.count; i++)
        if (r2_in_bucket(g_r2.shares[i])) listed -= g_r2.shares[i].bytes;
    return listed > 0 ? listed : 0;
}

static bool r2_delete_object(const R2Conf &c, const char *key)
{
    char resp[1024];
    u32 status = r2_send(c, "DELETE", key, "", R2Body{}, 0, resp, sizeof resp);
    if (!r2_ok(status) && status != 404) log_line("r2: couldn't delete %s (%u)", key, status);
    return r2_ok(status) || status == 404;
}

// A time in UTC as S3 writes it ("2026-12-01T10:22:56.000Z"), in microseconds since 1970; 0 if it isn't one.
static i64 r2_iso_us(const char *s)
{
    i32 y, mo, d, h, mi, se;
    if (sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) return 0;
    SYSTEMTIME t = {};
    t.wYear = (WORD)y, t.wMonth = (WORD)mo, t.wDay = (WORD)d, t.wHour = (WORD)h, t.wMinute = (WORD)mi;
    t.wSecond = (WORD)se;
    FILETIME ft;
    if (!SystemTimeToFileTime(&t, &ft)) return 0;
    return ((((i64)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - 116444736000000000ll) / 10;
}

// Unfinished uploads in parts take space that counts against the free storage, and no listing of the files shows
// them. One begun more than R2_STALE_UPLOAD_US before `now` is left from a crash or a lost network (another PC's
// may still be going in the hours before) and is aborted. The bucket's lifecycle rule (r2_setup_steps) aborts them
// after a day too. Removing from Cloudflare aborts every one under rekodr/ (`min_age` 0, `prefix`). Returns how many
// went, -1 when they couldn't be listed.
static const i64 R2_STALE_UPLOAD_US = 6 * 3600ll * 1000000;
static i32 r2_abort_stale(const R2Conf &c, i64 now, i64 min_age = R2_STALE_UPLOAD_US, const char *prefix = "")
{
    static char resp[1 << 18];
    u32 status = r2_send(c, "GET", "", "uploads=", R2Body{}, 0, resp, sizeof resp);
    if (!r2_ok(status)) {
        log_line("r2: couldn't list the bucket's unfinished uploads (%u)", status);
        return -1;
    }
    i32 n = 0;
    for (const char *p = strstr(resp, "<Upload>"); p; p = strstr(p + 8, "<Upload>")) {
        const char *e = strstr(p, "</Upload>");
        if (!e) break;
        char one[4096], key[1100], id[512], when[40];
        snprintf(one, sizeof one, "%.*s", (int)(e - p), p);
        if (!r2_xml(one, "Key", key, sizeof key) || !r2_xml(one, "UploadId", id, sizeof id) ||
            !r2_xml(one, "Initiated", when, sizeof when))
            continue;
        i64 at = r2_iso_us(when);
        if (!at || now - at < min_age || !starts_with(key, prefix)) continue;
        if (strchr(key, '&')) { // an XML-escaped name, not sent as it is; the lifecycle rule takes it
            log_line("r2: an unfinished upload with an unusual name is left to the bucket's rule");
            continue;
        }
        char enc[1024], query[1100], ans[1024];
        r2_uri_encode(id, enc, sizeof enc);
        snprintf(query, sizeof query, "uploadId=%s", enc);
        u32 s = r2_send(c, "DELETE", key, query, R2Body{}, 0, ans, sizeof ans);
        if (r2_ok(s) || s == 404) {
            n++;
            log_line("r2: aborted an unfinished upload of %s from %s", key, when);
        } else log_line("r2: couldn't abort an unfinished upload of %s (%u)", key, s);
    }
    return n;
}

// The file setup puts in a bucket it makes: Remove from Cloudflare deletes only a bucket that has it.
static const char R2_MARKER_KEY[] = "rekodr/.made-by-rekodr";
static const char R2_MARKER_TEXT[] = APP_NAME " made this bucket. Removing " APP_NAME " from Cloudflare deletes it, "
                                     "unless it holds other files.\n";

// config_dir\made-bucket.txt: "<account> <bucket>" of a bucket setup made, kept until the marker is in it. A setup
// that stopped after making the bucket, or couldn't write the marker, still knows the bucket is Rekodr's: the next
// setup marks it, and Remove deletes it.
static Path r2_made_file() { return path_join(g_app.paths.config_dir, L"made-bucket.txt"); }

static bool r2_made_here(const char *account, const char *bucket)
{
    i64 n = 0;
    char *text = read_file(r2_made_file().s, &n), want[128];
    snprintf(want, sizeof want, "%s %s\n", account, bucket);
    bool same = text && !strcmp(text, want);
    free(text);
    return same;
}

static void r2_made_set(const char *account, const char *bucket)
{
    if (g_r2_stub) return;
    char line[128];
    snprintf(line, sizeof line, "%s %s\n", account, bucket);
    if (!write_whole_file(r2_made_file().s, line)) log_line("r2: couldn't write made-bucket.txt");
}

// Puts the marker in a bucket setup made; once it's there the made-bucket file goes.
static bool r2_mark_bucket(const R2Conf &c)
{
    char resp[1024];
    u32 s = r2_send(c, "PUT", R2_MARKER_KEY, "", R2Body{R2_MARKER_TEXT, 0, 0, (i64)strlen(R2_MARKER_TEXT)},
                    "text/plain", resp, sizeof resp);
    if (!r2_ok(s)) {
        log_line("r2: couldn't mark the bucket %s as Rekodr's (%u)", c.bucket, s);
        return false;
    }
    log_line("r2: marked the bucket %s as Rekodr's", c.bucket);
    DeleteFileW(r2_made_file().s);
    return true;
}

// The bucket's lifecycle rule: unfinished uploads in parts are aborted after a day (86400 s); Cloudflare's own
// default rule waits a week.
#define R2_RULE_ID "Rekodr unfinished uploads"
static const char R2_LIFECYCLE[] =
    "{\"rules\":[{\"id\":\"" R2_RULE_ID "\",\"enabled\":true,\"conditions\":{\"prefix\":\"\"},"
    "\"abortMultipartUploadsTransition\":{\"condition\":{\"type\":\"Age\",\"maxAge\":86400}}}]}";

// Whether Cloudflare's answer about a bucket (the bucket, or its lifecycle rules) names Infrequent Access: its
// default storage class, or a rule that moves files there. Infrequent Access has no free tier, and R2 bills
// operations by the million, so one write there costs dollars.
static bool r2_names_ia(const char *resp) { return strstr(resp, "\"InfrequentAccess\"") != 0; }

// Whether to put R2_LIFECYCLE on the bucket, from its rules (Cloudflare's answer to GET .../lifecycle). A PUT
// replaces them all, so only when there are none or just Cloudflare's default; never over the player's own rules,
// and not again once Rekodr's is there.
static bool r2_lifecycle_put(const char *rules)
{
    if (strstr(rules, R2_RULE_ID)) return false;
    i32 ids = 0;
    for (const char *p = strstr(rules, "\"id\""); p; p = strstr(p + 4, "\"id\"")) ids++;
    return ids == 0 || (ids == 1 && strstr(rules, "Default Multipart Abort Rule"));
}

// Sends a file to `key`: in one request, or in parts when large. On failure, says why in err. The job's progress
// counts `sent` bytes sent already and `still` bytes to come after.
// Quiet retries: an upload that gets no answer, a timeout (408), too many requests (429) or a server error (5xx)
// goes again after R2_RETRY_MS[i], up to R2_RETRIES more times, with only a log line; the job fails, and says so,
// only when the last one does.
enum { R2_RETRIES = 3 };
static const i32 R2_RETRY_MS[R2_RETRIES] = {2000, 8000, 30000};

static bool r2_retryable(u32 status) { return !status || status == 408 || status == 429 || status >= 500; }

// Waits before retry `attempt` (from 0) of `what`; false when there's none left or the job (0: none) was stopped or
// cancelled meanwhile. With the network faked (tests) it doesn't wait.
static bool r2_retry_wait(u32 job, i32 attempt, const char *what, u32 status)
{
    if (attempt >= R2_RETRIES || !r2_retryable(status)) return false;
    i32 ms = r2_net_fake ? 0 : R2_RETRY_MS[attempt];
    log_line("r2: %s didn't go up (%u), again in %d s", what, status, ms / 1000);
    for (i32 waited = 0; waited < ms && !g_r2.stop && !(job && r2_cancelled(job)); waited += 250) Sleep(250);
    return !g_r2.stop && !(job && r2_cancelled(job));
}

// The Content-Type an upload sends, with `name` ("" = none) a Content-Disposition too, so a browser opening the
// file saves it as "<name>.mp4" (ASCII letters, digits, spaces, - and _ kept) rather than playing it; a <video>
// still plays it.
static void r2_download_type(const char *name, char *out, i32 cap)
{
    char safe[128];
    i32 n = 0;
    for (const char *p = name ? name : ""; *p && n < (i32)sizeof safe - 1; p++)
        if (isalnum((u8)*p) || *p == ' ' || *p == '-' || *p == '_') safe[n++] = *p;
    while (n && safe[n - 1] == ' ') n--;
    safe[n] = 0;
    if (!name || !name[0]) snprintf(out, cap, "video/mp4");
    else snprintf(out, cap, "video/mp4\r\nContent-Disposition: attachment; filename=\"%s.mp4\"", n ? safe : "clip");
}

// One uploader per bucket, across PCs: R2 has no storage quota, so two Rekodrs on one account each counting the
// same room could together pass the cap. An uploader holds R2_LOCK_KEY, made with If-None-Match: * (only when it
// isn't there) and holding "rekodr <owner> <until>" (unix seconds). The lease runs R2_LEASE_S and is renewed with
// If-Match on its ETag before each request that sends a file (r2_lock_keep); one that can't be renewed stops the
// upload, its parts aborted. A lock left by a Rekodr that stopped is taken over with If-Match on its ETag once
// R2_LEASE_SKEW_S past its end (PC clocks differ a little), so two can't both take it.
#define R2_LOCK_KEY ".rekodr-lock"
static const i64 R2_LEASE_S = 15 * 60, R2_LEASE_SKEW_S = 120;
static i64 g_r2_renew_s = 60;        // a lease renews when older than this
static u32 g_r2_lock_wait_ms = 30000; // between tries while another uploader holds it
static const i32 R2_LOCK_TRIES = 20;
struct R2Lock {
    char etag[128];
    i64  renewed_s; // when the lease last began (this PC's unix seconds)
    bool held;
};
static R2Lock *g_r2_held; // the worker thread's lock while it uploads, 0 otherwise

// Writes the lock with `cond`; true when it's ours (its new ETag kept).
static bool r2_lock_put(const R2Conf &c, R2Lock *l, const char *cond, i64 now_s)
{
    static char owner[24];
    if (!owner[0]) snprintf(owner, sizeof owner, "%08lx%08llx", GetCurrentProcessId(), (u64)now_us() & 0xffffffff);
    char body[96], resp[1024], tag[128];
    i32 len = snprintf(body, sizeof body, "rekodr %s %lld\n", owner, now_s + R2_LEASE_S);
    u32 s = r2_send(c, "PUT", R2_LOCK_KEY, "", R2Body{body, 0, 0, len}, "text/plain", resp, sizeof resp, tag,
                    sizeof tag, 0, 0, cond);
    if (!r2_ok(s) || !tag[0]) {
        if (s != 412) log_line("r2: couldn't write the bucket's upload lock (%u)", s);
        return false;
    }
    str_set(l->etag, tag);
    l->renewed_s = now_s;
    l->held = true;
    return true;
}

// One try at the lock: free, or left past its lease. 1 taken, 0 held by another uploader, -1 the bucket didn't
// answer.
static i32 r2_lock_try(const R2Conf &c, R2Lock *l, i64 now_s)
{
    if (r2_lock_put(c, l, "If-None-Match: *", now_s)) return 1;
    char other[256], tag[128], cond[160];
    u32 s = r2_send(c, "GET", R2_LOCK_KEY, "", R2Body{}, 0, other, sizeof other, tag, sizeof tag);
    if (s == 404) return 0; // let go in between: the next try takes it
    if (!r2_ok(s) || !tag[0]) return -1;
    long long until = 0;
    if (sscanf(other, "rekodr %*s %lld", &until) == 1 && now_s <= until + R2_LEASE_SKEW_S) return 0;
    snprintf(cond, sizeof cond, "If-Match: %s", tag);
    if (!r2_lock_put(c, l, cond, now_s)) return 0;
    log_line("r2: took over an upload lock left at %s", other);
    return 1;
}

// Waits for the lock while another uploader holds it; 0 once taken, else why not.
static const char *r2_lock_take(const R2Conf &c, R2Lock *l, u32 job)
{
    for (i32 n = 0; n < R2_LOCK_TRIES; n++) {
        i32 got = r2_lock_try(c, l, now_us() / 1000000);
        if (got > 0) return 0;
        if (got < 0) return "Couldn't reach the bucket: try again";
        for (u32 waited = 0; waited < g_r2_lock_wait_ms && !g_r2.stop && !r2_cancelled(job); waited += 250) Sleep(250);
        if (g_r2.stop || r2_cancelled(job)) return "Cancelled";
    }
    return "Another Rekodr is sharing to this bucket: try again in a few minutes";
}

// Keeps the held lock's lease going before a file is sent; false once it's lost (taken over or unreachable).
static bool r2_lock_keep(const R2Conf &c)
{
    R2Lock *l = g_r2_held;
    if (!l) return true;
    if (!l->held) return false;
    i64 now_s = now_us() / 1000000;
    if (now_s - l->renewed_s < g_r2_renew_s) return true;
    char cond[160];
    snprintf(cond, sizeof cond, "If-Match: %s", l->etag);
    if (r2_lock_put(c, l, cond, now_s)) return true;
    l->held = false;
    log_line("r2: lost the bucket's upload lock: the upload stops");
    return false;
}

// Lets the lock go, unless its lease already ran out (another uploader may hold it now).
static void r2_lock_release(const R2Conf &c, R2Lock *l)
{
    if (!l->held || now_us() / 1000000 - l->renewed_s >= R2_LEASE_S) return;
    char resp[512];
    u32 s = r2_send(c, "DELETE", R2_LOCK_KEY, "", R2Body{}, 0, resp, sizeof resp);
    if (!r2_ok(s) && s != 404) log_line("r2: couldn't let go of the bucket's upload lock (%u): it ends with its lease", s);
    l->held = false;
}

// Uploads `file` as `key`; `download` ("" = none) makes it a download (r2_download_type).
static bool r2_put_file(const R2Conf &c, const char *key, const Path &file, u32 job, char *err, i32 cap,
                        i64 sent = 0, i64 still = 0, const char *download = "")
{
    err[0] = 0;
    char type[256];
    r2_download_type(download, type, sizeof type);
    HANDLE f = CreateFileW(file.s, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, 0);
    if (f == INVALID_HANDLE_VALUE) {
        snprintf(err, cap, "Couldn't open the copy to upload");
        return false;
    }
    LARGE_INTEGER size = {};
    GetFileSizeEx(f, &size);
    R2Progress prog = {job, sent, sent + size.QuadPart + still > 0 ? sent + size.QuadPart + still : 1};
    static thread_local char resp[8192];
    bool ok = false;
    if (size.QuadPart <= R2_SINGLE_MAX && !r2_lock_keep(c)) {
        snprintf(err, cap, "Another Rekodr took over the bucket: try again");
        CloseHandle(f);
        return false;
    }
    if (size.QuadPart <= R2_SINGLE_MAX) {
        u32 status = 0;
        for (i32 attempt = 0;; attempt++) {
            prog.done = sent;
            status = r2_send(c, "PUT", key, "", R2Body{0, f, 0, size.QuadPart}, type, resp, sizeof resp, 0, 0, &prog);
            if (r2_ok(status) || !r2_retry_wait(job, attempt, key, status)) break;
        }
        ok = r2_ok(status);
        if (!ok) r2_why(status, resp, c, err, cap);
    } else {
        u32 status = 0;
        for (i32 attempt = 0;; attempt++) {
            status = r2_send(c, "POST", key, "uploads=", R2Body{}, type, resp, sizeof resp);
            if (r2_ok(status) || !r2_retry_wait(job, attempt, key, status)) break;
        }
        char id[512], id_enc[1024];
        if (!r2_ok(status) || !r2_xml(resp, "UploadId", id, sizeof id)) {
            r2_why(status, resp, c, err, cap);
            CloseHandle(f);
            return false;
        }
        r2_uri_encode(id, id_enc, sizeof id_enc);
        i32 parts = (i32)((size.QuadPart + R2_PART - 1) / R2_PART);
        i64 done_cap = (i64)parts * 128 + 256;
        char *done = (char *)malloc((size_t)done_cap);
        i32 len = snprintf(done, (size_t)done_cap, "<CompleteMultipartUpload>");
        ok = true;
        for (i32 p = 1; p <= parts && ok; p++) {
            if (r2_cancelled(job)) {
                ok = false;
                break;
            }
            if (!r2_lock_keep(c)) {
                snprintf(err, cap, "Another Rekodr took over the bucket: try again");
                ok = false;
                break;
            }
            i64 at = (i64)(p - 1) * R2_PART, n = size.QuadPart - at < R2_PART ? size.QuadPart - at : R2_PART;
            char query[1200], tag[128];
            snprintf(query, sizeof query, "partNumber=%d&uploadId=%s", p, id_enc);
            i64 before = prog.done;
            status = 0;
            for (i32 attempt = 0;; attempt++) {
                prog.done = before;
                status = r2_send(c, "PUT", key, query, R2Body{0, f, at, n}, 0, resp, sizeof resp, tag, sizeof tag,
                                 &prog);
                if (r2_ok(status) || !r2_retry_wait(job, attempt, key, status)) break;
            }
            ok = r2_ok(status) && tag[0];
            if (!ok) r2_why(status, resp, c, err, cap);
            else len += snprintf(done + len, (size_t)(done_cap - len),
                                 "<Part><PartNumber>%d</PartNumber><ETag>%s</ETag></Part>", p, tag);
        }
        snprintf(done + len, (size_t)(done_cap - len), "</CompleteMultipartUpload>");
        char query[1100];
        snprintf(query, sizeof query, "uploadId=%s", id_enc);
        if (ok && r2_cancelled(job)) ok = false;
        if (ok) {
            // A 200 can still carry an error for a complete; that's tried again too.
            for (i32 attempt = 0;; attempt++) {
                status = r2_send(c, "POST", key, query, R2Body{done, 0, 0, (i64)strlen(done)}, "application/xml",
                                 resp, sizeof resp);
                ok = r2_ok(status) && !strstr(resp, "<Error>");
                if (ok || !r2_retry_wait(job, attempt, key, r2_ok(status) ? 500 : status)) break;
            }
            if (!ok) r2_why(status, resp, c, err, cap);
        }
        if (!ok) r2_send(c, "DELETE", key, query, R2Body{}, 0, resp, sizeof resp); // abort: drop the parts
        free(done);
    }
    CloseHandle(f);
    if (!ok && g_r2.stop) snprintf(err, cap, "Stopped");
    else if (!ok && r2_cancelled(job)) snprintf(err, cap, "Cancelled");
    return ok;
}

// ---------------------------------------------------------------------------------------------------------------
// History: <config_dir>\shares.tsv, one share a line, oldest first:
//   key  version  pinned  removed  bytes  uploaded_us  lib_key  host  paused  hidden  pause_us  page_w  page_h  url
//   title  game  path  social  social_w  social_h  seconds  preview  marks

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
        fprintf(f, "%s\t%d\t%d\t%d\t%lld\t%lld\t%llu\t%d\t%d\t%s\t%lld\t%d\t%d\t", s[i].key, s[i].version,
                s[i].pinned ? 1 : 0, s[i].removed ? 1 : 0, s[i].bytes, s[i].uploaded_us, s[i].lib_key, (int)s[i].host,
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
        char *f[24] = {};
        i32 count = 0;
        for (char *p = line; count < 24;) {
            f[count++] = p;
            char *tab = strchr(p, '\t');
            if (!tab) break;
            *tab = 0;
            p = tab + 1;
        }
        if (count == 24 && strlen(f[0]) < R2_KEY_MAX && strlen(f[9]) < R2_KEY_MAX &&
            atoi(f[7]) >= 0 && atoi(f[7]) < HOST_COUNT) {
            R2Share &s = out[n++];
            s = {};
            str_set(s.key, f[0]);
            s.version = atoi(f[1]);
            s.pinned = f[2][0] == '1';
            s.removed = f[3][0] == '1';
            s.bytes = _atoi64(f[4]);
            s.uploaded_us = _atoi64(f[5]);
            s.lib_key = _strtoui64(f[6], 0, 10);
            s.host = (LinkHost)atoi(f[7]);
            s.paused = (u8)atoi(f[8]);
            str_set(s.hidden, f[9]);
            s.pause_us = _atoi64(f[10]);
            if (s.paused > 3 || (s.paused && !s.hidden[0])) s.paused = 0;
            s.page_w = atoi(f[11]);
            s.page_h = atoi(f[12]);
            if (s.page_w <= 0 || s.page_h <= 0) s.page_w = s.page_h = 0;
            str_set(s.url, f[13]);
            str_set(s.title, f[14]);
            str_set(s.game, f[15]);
            str_set(s.path, f[16]);
            s.social = (i8)atoi(f[17]);
            s.social_w = atoi(f[18]);
            s.social_h = atoi(f[19]);
            s.seconds = (f32)atof(f[20]);
            s.preview = (f32)atof(f[21]);
            s.expires_us = _atoi64(f[22]);
            if (s.expires_us < 0) s.expires_us = 0;
            char *cr = strchr(f[23], '\r');
            if (cr) *cr = 0;
            str_set(s.marks, f[23]);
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

static i32 r2_find_locked(const char *key)
{
    for (i32 i = 0; i < g_r2.count; i++)
        if (!strcmp(g_r2.shares[i].key, key)) return i;
    return -1;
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

// ---------------------------------------------------------------------------------------------------------------
// The worker

static void r2_post(R2EventKind kind, i64 b)
{
    Event e = {};
    e.kind = EV_R2;
    e.a = kind;
    e.b = b;
    event_post(e);
}

// Ends a job with its link (`key` the share it made, `undo` a DeletionURL for it) or why not. A job cancelled
// first ends as cancelled instead, and false says so: what it made is the caller's to delete.
static bool r2_job_end(u32 id, bool ok, const char *url, const char *error, const char *key = "",
                       const char *undo = "")
{
    bool kept = true;
    AcquireSRWLockExclusive(&g_r2.lock);
    for (i32 i = 0; i < COUNT(g_r2.jobs); i++) {
        R2Job &j = g_r2.jobs[i];
        if (!id || j.id != id) continue;
        if (ok && g_r2.cancel[i]) ok = kept = false, url = "", error = "Cancelled";
        j.state = ok ? R2_DONE : R2_FAILED;
        j.progress = 1;
        str_set(j.url, url);
        str_set(j.error, error);
        str_set(j.key, ok ? key : "");
        str_set(j.undo, ok ? undo : "");
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!ok) log_line("r2: job %u failed: %s", id, error);
    else DEV_LOG("r2: job %u: %s", id, url);
    r2_post(R2_EV_JOB, id);
    return kept;
}

// A job's file to send, when the job was cancelled before it went: deleted, and the job ends. True if so.
static bool r2_cancelled_before(u32 job, const Path &file)
{
    if (!r2_cancelled(job)) return false;
    DeleteFileW(file.s);
    r2_job_end(job, false, "", "Cancelled");
    return true;
}

static void r2_run_delete(const R2Task &t);

// Deletes a share a cancelled job made after all: from the bucket, at its DeletionURL, and from the history.
static void r2_undo(const R2Conf &c, const char *key, const char *undo)
{
    static R2Task d;
    d = {};
    d.kind = R2_T_DELETE;
    d.conf = c;
    str_set(d.key, key);
    str_set(d.undo, undo);
    r2_run_delete(d);
    log_line("r2: %s deleted: its share was cancelled", key);
}

static bool lib_probe(const Path &file, MediaInfo *m, char *tagged, i32 tagged_cap);

static bool r2_put_bytes(const R2Conf &c, const char *key, const char *data, i64 len, const char *type)
{
    char resp[2048];
    u32 status = 0;
    if (!r2_lock_keep(c)) return false;
    for (i32 attempt = 0;; attempt++) {
        status = r2_send(c, "PUT", key, "", R2Body{data, 0, 0, len}, type, resp, sizeof resp);
        if (r2_ok(status) || !r2_retry_wait(0, attempt, key, status)) break;
    }
    if (!r2_ok(status)) log_line("r2: couldn't write %s (%u)", key, status);
    return r2_ok(status);
}

// The side of the game's icon on a page, in pixels: three times what it shows at, for sharp screens. The game's art
// behind the page is blurred, so a small grey copy is plenty.
enum { R2_ICON_PX = 64, R2_ART_PX = 96 };

// A picture as a data: address for a page: `png` (or a JPEG) scaled to fit `px` square and made a PNG, in grey
// when `grey`, in base64. The page carries it in its own text, so it costs no file in the bucket and no request of
// its own. False (and "") if it can't be read or doesn't fit `cap`; g_r2_icon_why then says which step failed and
// how, and the log has it too.
static char g_r2_icon_why[96];
static bool r2_icon_data(const Path &png, char *out, i32 cap, i32 px = R2_ICON_PX, bool grey = false)
{
    out[0] = 0;
    g_r2_icon_why[0] = 0;
    bool com = SUCCEEDED(CoInitializeEx(0, COINIT_MULTITHREADED));
    IWICImagingFactory *wic = 0;
    IWICBitmapDecoder *dec = 0;
    IWICBitmapFrameDecode *frame = 0;
    IWICBitmapScaler *scaler = 0;
    IWICFormatConverter *conv = 0;
    IStream *mem = 0;
    IWICBitmapEncoder *enc = 0;
    IWICBitmapFrameEncode *fenc = 0;
    UINT w = 0, h = 0, sw = 0, sh = 0;
    HGLOBAL hg = 0;
    STATSTG st = {};
    WICPixelFormatGUID fmt = grey ? GUID_WICPixelFormat8bppGray : GUID_WICPixelFormat32bppBGRA;
    static const char head[] = "data:image/png;base64,";
    const char *step = "";
    HRESULT hr = S_OK;
    bool ok = false;
    i64 n = 0;
    const u8 *b = 0;
#define R2_TRY(what, call) do { step = what; if (FAILED(hr = (call))) goto done; } while (0)
    R2_TRY("factory", CoCreateInstance(CLSID_WICImagingFactory, 0, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)));
    R2_TRY("open", wic->CreateDecoderFromFilename(png.s, 0, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec));
    R2_TRY("frame", dec->GetFrame(0, &frame));
    R2_TRY("size", frame->GetSize(&w, &h));
    step = "empty";
    if (!w || !h) goto done;
    {
        f64 k = fmin(1.0, (f64)px / (w > h ? w : h));
        sw = (UINT)fmax(1, floor(w * k + 0.5)), sh = (UINT)fmax(1, floor(h * k + 0.5));
    }
    R2_TRY("scaler", wic->CreateBitmapScaler(&scaler));
    R2_TRY("scale", scaler->Initialize(frame, sw, sh, WICBitmapInterpolationModeHighQualityCubic));
    R2_TRY("converter", wic->CreateFormatConverter(&conv));
    R2_TRY("convert", conv->Initialize(scaler, fmt, WICBitmapDitherTypeNone, 0, 0, WICBitmapPaletteTypeCustom));
    R2_TRY("stream", CreateStreamOnHGlobal(0, TRUE, &mem));
    R2_TRY("encoder", wic->CreateEncoder(GUID_ContainerFormatPng, 0, &enc));
    R2_TRY("encode", enc->Initialize(mem, WICBitmapEncoderNoCache));
    R2_TRY("encode", enc->CreateNewFrame(&fenc, 0));
    R2_TRY("encode", fenc->Initialize(0));
    R2_TRY("encode", fenc->SetSize(sw, sh));
    R2_TRY("encode", fenc->SetPixelFormat(&fmt));
    R2_TRY("write", fenc->WriteSource(conv, 0));
    R2_TRY("write", fenc->Commit());
    R2_TRY("write", enc->Commit());
    R2_TRY("read back", mem->Stat(&st, STATFLAG_NONAME));
    R2_TRY("read back", GetHGlobalFromStream(mem, &hg));
#undef R2_TRY
    n = (i64)st.cbSize.QuadPart;
    step = "too big";
    if (n <= 0 || (i64)sizeof head + (n + 2) / 3 * 4 >= cap) goto done;
    step = "lock";
    b = (const u8 *)GlobalLock(hg);
    if (!b) goto done;
    {
        static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        i32 len = snprintf(out, cap, "%s", head);
        for (i64 i = 0; i < n; i += 3) {
            u32 v = (u32)b[i] << 16 | (i + 1 < n ? (u32)b[i + 1] << 8 : 0) | (i + 2 < n ? b[i + 2] : 0);
            out[len++] = digits[v >> 18 & 63];
            out[len++] = digits[v >> 12 & 63];
            out[len++] = i + 1 < n ? digits[v >> 6 & 63] : '=';
            out[len++] = i + 2 < n ? digits[v & 63] : '=';
        }
        out[len] = 0;
    }
    GlobalUnlock(hg);
    ok = true;
done:
    if (!ok) {
        snprintf(g_r2_icon_why, sizeof g_r2_icon_why, "%s (0x%08lx)", step, (unsigned long)hr);
        log_line("r2: picture %ls not made: %s", png.s, g_r2_icon_why);
    }
    if (fenc) fenc->Release();
    if (enc) enc->Release();
    if (mem) mem->Release();
    if (conv) conv->Release();
    if (scaler) scaler->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    if (wic) wic->Release();
    if (com) CoUninitialize();
    return ok;
}

// Whether `file` holds just `want`.
static bool r2_file_holds(const Path &file, const char *want)
{
    i64 got_len = 0;
    char *got = read_file(file.s, &got_len);
    bool same = got && got_len == (i64)strlen(want) && !memcmp(got, want, (size_t)got_len);
    free(got);
    return same;
}

// What a page's data is sent as
#define R2_DATA_TYPE "application/json"

// Writes a share's page data (under the lock's copy `s`), playing or paused: the Worker builds its page from it.
static bool r2_put_page(const R2Conf &c, const R2Share &s, bool paused)
{
    char title[400];
    i32 tw, th;
    r2_thumb_size(s.page_w, s.page_h, &tw, &th);
    r2_page_title(s.title, s.game, s.seconds, title, sizeof title);
    bool copy = s.social == 1;
    wchar_t src[1040];
    utf8_to_wide(s.path, src, COUNT(src));
    bool session = path_is_session(src);
    EmbedInput in = {s.title,       s.game,                             s.seconds,           s.preview,
                     s.uploaded_us, s.social == 0 || s.social == 1, g_app.config.accent, session};
    EmbedCard card;
    embed_card(in, &card);
    char emoji[64];
    gamedb_emoji(s.game, emoji, sizeof emoji);
    // The game line's icon: SteamGridDB's, in the page itself (the emoji when there is none)
    enum { ICON_CAP = 32768 };
    char *icon = (char *)malloc(ICON_CAP);
    Path icon_file;
    if (icon && (!card.line[0] || !gamedb_sgdb_icon(s.game, &icon_file) || !r2_icon_data(icon_file, icon, ICON_CAP)))
        icon[0] = 0;
    // Behind the page: the game's art (its hero, else its cover), small and grey
    char *art = (char *)malloc(ICON_CAP);
    GameInfo g;
    Path art_file;
    if (art && (!s.game[0] || !gamedb_for_art(s.game, &g) || !gamedb_art(g, ART_HERO, &art_file) ||
                !r2_icon_data(art_file, art, ICON_CAP, R2_ART_PX, true)))
        art[0] = 0;
    R2PageParts p = {title, s.page_w, s.page_h, copy ? s.social_w : s.page_w, copy ? s.social_h : s.page_h, tw, th,
                     emoji, copy && s.preview > 0 && s.seconds > s.preview ? s.preview : 0, s.marks, icon,
                     g_app.config.accent, art};
    static thread_local char data[262144];
    i32 n = r2_page_data(p, card, s.version, s.social, paused, data, sizeof data);
    free(icon);
    free(art);
    char data_key[R2_KEY_MAX];
    r2_data_key(s.key, data_key);
    return n > 0 && r2_put_bytes(c, data_key, data, n, R2_DATA_TYPE);
}

// One of a page's markers: "<seconds> <icon> <label>", the icon the marker's evi_key ("-" for none), the label its
// note ("Marker" for none), led by the weapon when its detail names one the note doesn't ("MP-133 kill").
static void r2_mark_entry(f64 at, const char *note, const char *detail, char *out, i32 cap)
{
    char key[32], weapon[64];
    evi_key_of_marker(detail ? detail : "", key, sizeof key);
    const char *label = note && note[0] ? note : "Marker";
    bool armed = detail && marker_detail_get(detail, "weapon", weapon, sizeof weapon) && weapon[0] && !strstr(label, weapon);
    if (armed)
        snprintf(out, cap, "%.3f %s %s %c%s", at, key[0] ? key : "-", weapon, (char)tolower((u8)label[0]), label + 1);
    else snprintf(out, cap, "%.3f %s %s", at, key[0] ? key : "-", label);
    for (char *c = out; *c; c++)
        if ((u8)*c < 0x20) *c = ' ';
}

// The clip's markers for its page, r2_mark_entry each, split by R2_MARK_SEP: its chapters (save.cpp writes one per
// marker, and in a session one where each game starts), then the markers that came after a Rekodr video was saved
// (its layers file) that a render doesn't have already. A marker's icon and weapon come from its detail: the
// markers in the clip's time, found through its layers file. A chapter at the very start is left out: it is only
// the lead-in. "" when there are none or the file can't be read.
static void r2_probe_marks(const Path &file, char *out, i32 cap)
{
    out[0] = 0;
    static thread_local MediaProbe p;
    char err[256];
    if (!export_probe(file, &p, err, sizeof err)) return;
    // The markers in the clip, in its time, with their details; and the late ones
    static thread_local Marker known[512], late[256], found[256];
    static thread_local Piece pieces[512];
    i32 nk = 0, nl = 0, nf = 0;
    const Path &save_dir = g_app.config.save_dir;
    size_t root = wcslen(save_dir.s);
    if (root && !_wcsnicmp(file.s, save_dir.s, root) && file.s[root] == L'\\') {
        Path layers = layers_video_path(save_dir, file);
        i32 np = 0, unused = 0;
        if (layers_file_marks(layers, pieces, COUNT(pieces), &np, late, COUNT(late), &unused))
            for (i32 k = 0; k < np && nk < COUNT(known); k++) {
                i32 got = markers_in(pieces[k].start_us, pieces[k].end_us, known + nk, COUNT(known) - nk);
                for (i32 i = 0; i < got; i++) known[nk + i].t_us = file_time(pieces, np, known[nk + i].t_us);
                nk += got;
            }
        nl = layers_marks_read(layers, late, COUNT(late));
    }
    auto same = [](const Marker &m, f64 at, const char *note) {
        return fabs(m.t_us / 1e6 - at) < 0.1 && !strcmp(m.note[0] ? m.note : "Marker", note);
    };
    for (i32 c = 0; c < p.chapter_count && nf < COUNT(found); c++) {
        f64 start = p.chapters[c].start;
        if (start < 0.05 || !p.chapters[c].title[0]) continue;
        Marker &m = found[nf++];
        m = {};
        m.t_us = (i64)llround(start * 1e6);
        str_set(m.note, p.chapters[c].title);
        for (i32 i = 0; i < nk; i++)
            if (same(known[i], start, m.note)) str_set(m.detail, known[i].detail);
    }
    for (i32 i = 0; i < nl && nf < COUNT(found); i++) {
        bool have = false;
        for (i32 j = 0; j < nf && !have; j++) have = same(found[j], late[i].t_us / 1e6, late[i].note[0] ? late[i].note : "Marker");
        if (late[i].t_us >= 50000 && !marker_local(late[i].detail) && !have) found[nf++] = late[i];
    }
    i32 len = 0;
    for (i32 i = 0; i < nf; i++) {
        char one[400];
        r2_mark_entry(found[i].t_us / 1e6, found[i].note, found[i].detail, one, sizeof one);
        i32 n = (i32)strlen(one) + (len ? 1 : 0);
        if (len + n < cap) len += snprintf(out + len, cap - len, "%s%s", len ? "\x1f" : "", one);
    }
}

// The preview page's picture from the copy: of the frames a fifth, a third, half and two thirds of the way in, the
// one that makes the biggest JPEG, which is the one with the most detail (a loading screen, a fade or a blurred frame
// makes a small one). Fills the video's size; false (and nothing made) when it can't be read.
static bool r2_make_thumb(const Path &file, const Path &jpg, i32 *w, i32 *h)
{
    MediaInfo m = {};
    char tagged[256];
    i32 tw, th;
    if (!lib_probe(file, &m, tagged, sizeof tagged)) return false;
    r2_thumb_size(m.width, m.height, &tw, &th);
    if (!tw) return false;
    static const f64 at_part[] = {0.2, 1.0 / 3, 0.5, 2.0 / 3};
    Path tried = jpg;
    wcscat_s(tried.s, MAX_PATH, L".try");
    i64 best = -1;
    for (f64 part : at_part) {
        char scale[64];
        snprintf(scale, sizeof scale, "scale=%d:%d", tw, th);
        i64 at = m.duration > 0 ? (i64)(m.duration * part * 1e6) : 0;
        WIN32_FILE_ATTRIBUTE_DATA fa = {};
        i64 size = export_jpeg(file, at, 2000000, false, scale, 3, 30000, tried) &&
                           GetFileAttributesExW(tried.s, GetFileExInfoStandard, &fa)
                       ? ((i64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow : -1;
        if (size > best && MoveFileExW(tried.s, jpg.s, MOVEFILE_REPLACE_EXISTING)) best = size;
        DeleteFileW(tried.s);
        if (m.duration <= 0) break; // one frame there is
    }
    if (best < 0) {
        DeleteFileW(jpg.s);
        return false;
    }
    *w = m.width;
    *h = m.height;
    return true;
}

// Deletes what a share has in the bucket: the file at `at` (where it is now), its small copy beside it with
// `social`, and with a page the picture beside it and the page's data. Only the file's delete decides;
// the rest are tried once.
static bool r2_delete_share(const R2Conf &c, const char *key, const char *at, bool page, bool social)
{
    if (!r2_delete_object(c, at)) return false;
    if (social) {
        char k[R2_KEY_MAX];
        r2_social_key(at, k);
        r2_delete_object(c, k);
    }
    if (page) {
        char k[R2_KEY_MAX];
        r2_thumb_key(at, k);
        r2_delete_object(c, k);
        r2_data_key(key, k);
        r2_delete_object(c, k);
    }
    return true;
}

// Clears the shares at `plan` (indexes, under the lock when it was made) from the bucket, keeping their entries so
// they can be shared again. `why` is for the log. Returns whether all of them went.
static bool r2_remove_planned(const R2Conf &c, const i32 *plan, i32 n, const char *why = "to stay under the limit")
{
    static char gone[R2_MAX_SHARES][R2_KEY_MAX];
    static char gone_at[R2_MAX_SHARES][R2_KEY_MAX]; // where each is in the bucket
    static bool gone_page[R2_MAX_SHARES], gone_social[R2_MAX_SHARES];
    AcquireSRWLockShared(&g_r2.lock);
    for (i32 i = 0; i < n; i++) {
        str_set(gone[i], g_r2.shares[plan[i]].key);
        str_set(gone_at[i], r2_object_key(g_r2.shares[plan[i]]));
        gone_page[i] = g_r2.shares[plan[i]].page_w > 0;
        gone_social[i] = g_r2.shares[plan[i]].social == 1;
    }
    ReleaseSRWLockShared(&g_r2.lock);
    bool all = true;
    for (i32 i = 0; i < n; i++) {
        if (!r2_delete_share(c, gone[i], gone_at[i], gone_page[i], gone_social[i])) {
            all = false;
            continue;
        }
        AcquireSRWLockExclusive(&g_r2.lock);
        i32 k = r2_find_locked(gone[i]);
        if (k >= 0) {
            g_r2.shares[k].removed = true;
            g_r2.shares[k].paused = 0;
            g_r2.shares[k].hidden[0] = 0;
        }
        r2_save_locked();
        ReleaseSRWLockExclusive(&g_r2.lock);
        log_line("r2: removed %s %s", gone[i], why);
    }
    if (n > 0) r2_post(R2_EV_HISTORY, 0);
    return all;
}

// The upload step of a job, then the cleanup, while holding the bucket's upload lock.
static void r2_upload_held(const R2Task &t)
{
    u32 job = 0;
    R2Work w = {};
    AcquireSRWLockExclusive(&g_r2.lock);
    job = g_r2.jobs[t.slot].id;
    g_r2.jobs[t.slot].state = R2_UPLOADING;
    g_r2.jobs[t.slot].progress = 0;
    str_set(w.title, g_r2.work[t.slot].title);
    str_set(w.game, g_r2.work[t.slot].game);
    w.src = g_r2.work[t.slot].src;
    w.lib_key = g_r2.work[t.slot].lib_key;
    ReleaseSRWLockExclusive(&g_r2.lock);

    if (t.social.s[0] && r2_cancelled(job)) DeleteFileW(t.social.s);
    if (r2_cancelled_before(job, t.file)) return;
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    i64 bytes = GetFileAttributesExW(t.file.s, GetFileExInfoStandard, &fa)
                    ? ((i64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow : 0;
    i64 social_bytes = t.social.s[0] && GetFileAttributesExW(t.social.s, GetFileExInfoStandard, &fa)
                           ? ((i64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow : 0;
    char key[R2_KEY_MAX], err[256] = "";
    i32 plan[R2_MAX_SHARES];

    // Room first, from the bucket's real size: the oldest unpinned links go until this one, its small copy, page and
    // picture fit, and the bucket is listed again to see that they did. Nothing goes up while the space isn't known
    // or a delete failed. Uploads run one at a time on this thread, so two can't both count the same room.
    r2_abort_stale(t.conf, now_us());
    i64 folder = r2_bucket_bytes(t.conf);
    i64 incoming = bytes + social_bytes + (t.page ? R2_PAGE_ROOM : 0);
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 reuse = t.key[0] ? r2_find_locked(t.key) : -1;
    i64 cap = r2_cap_locked();
    i32 clear = folder < 0 ? 0 : r2_plan_cleanup(g_r2.shares, g_r2.count, cap,
                                                incoming + r2_untracked_locked(folder), reuse, plan, COUNT(plan));
    if (!r2_may_clear_locked()) str_set(err, "Couldn't read your Cloudflare account's space yet: try again soon");
    else if (folder < 0) str_set(err, "Couldn't read how full the bucket is: try again");
    else if (clear < 0)
        str_set(err, incoming > cap ? "The clip is bigger than the free space on your Cloudflare"
                                    : "Pinned clips fill the free space: unpin some");
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!err[0] && clear > 0) {
        if (!r2_remove_planned(t.conf, plan, clear)) str_set(err, "Couldn't make room in the bucket: try again");
        else if (!r2_fits(r2_bucket_bytes(t.conf), incoming, cap))
            str_set(err, "The bucket is still too full: try again");
    }
    if (reuse >= 0) str_set(key, t.key);
    else r2_new_key(key);

    // A session goes to editors: its file downloads when opened, named as the share is.
    bool session = path_is_session(w.src.s);
    if (!err[0]) r2_put_file(t.conf, key, t.file, job, err, sizeof err, 0, social_bytes, session ? w.title : "");
    // The preview page's picture; without one the link is the file itself.
    i32 page_w = 0, page_h = 0;
    i64 extra = 0;
    char marks[sizeof(R2Share::marks)] = "";
    if (!err[0] && t.page) {
        Path jpg = t.file;
        wcscat_s(jpg.s, MAX_PATH, L".jpg");
        char *pic = 0;
        i64 pic_len = 0;
        if (r2_make_thumb(t.file, jpg, &page_w, &page_h)) pic = read_file(jpg.s, &pic_len);
        r2_probe_marks(t.file, marks, sizeof marks);
        DeleteFileW(jpg.s);
        char thumb_key[R2_KEY_MAX];
        r2_thumb_key(key, thumb_key);
        if (!pic || !r2_put_bytes(t.conf, thumb_key, pic, pic_len, "image/jpeg")) page_w = page_h = 0;
        else extra = pic_len + 4096;
        free(pic);
        if (!page_w) log_line("r2: no preview page for %s: its picture couldn't be made", key);
    }
    // What cards play: the small copy beside the file, the file itself, or (-1) nothing and the picture.
    i8 social = t.social_h > 0 ? -1 : (i8)t.social_h;
    if (!err[0] && page_w && social_bytes && !r2_cancelled(job)) {
        char social_key[R2_KEY_MAX], why[256] = "";
        r2_social_key(key, social_key);
        if (r2_put_file(t.conf, social_key, t.social, job, why, sizeof why, bytes)) {
            social = 1;
            extra += social_bytes;
        } else if (!r2_cancelled(job)) { // a card without it would be cached as it is: no link instead
            log_line("r2: the small copy of %s didn't go up (%s): no link", key, why);
            r2_delete_share(t.conf, key, key, true, false);
            snprintf(err, sizeof err, "The card's copy didn't upload: %s", why[0] ? why : "try again");
        }
    }
    if (!err[0] && r2_cancelled(job)) { // in the bucket, but cancelled: it goes again, with what's beside it
        r2_delete_share(t.conf, key, key, page_w > 0, social == 1);
        str_set(err, "Cancelled");
    }
    DeleteFileW(t.file.s);
    if (t.social.s[0]) DeleteFileW(t.social.s);
    if (err[0]) {
        r2_job_end(job, false, "", err);
        return;
    }

    char url[512];
    AcquireSRWLockExclusive(&g_r2.lock);
    if (strcmp(t.replace, key)) r2_replace_locked(t.replace);
    i32 at = r2_find_locked(key);
    if (at < 0) {
        r2_room_locked();
        at = g_r2.count++;
        g_r2.shares[at] = {};
        str_set(g_r2.shares[at].key, key);
    } else { // shared again: moves to the end, as the newest
        R2Share s = g_r2.shares[at];
        r2_drop_locked(at);
        at = g_r2.count++;
        g_r2.shares[at] = s;
    }
    R2Share &s = g_r2.shares[at];
    s.version++;
    s.removed = false;
    s.paused = 0;
    s.hidden[0] = 0;
    s.host = HOST_R2;
    s.bytes = bytes + extra;
    s.uploaded_us = now_us();
    s.lib_key = w.lib_key;
    str_set(s.title, g_r2.work[t.slot].title); // as named now, by a name typed while it uploaded too (r2_retitle)
    str_set(s.game, w.game);
    wide_to_utf8(g_r2.work[t.slot].src.s, s.path, sizeof s.path);
    s.page_w = page_w;
    s.page_h = page_h;
    s.social = page_w ? social : 0;
    s.social_w = s.social_h = 0;
    if (s.social == 1) {
        link_fit_size(page_w, page_h, t.social_h, &s.social_w, &s.social_h);
        if (!s.social_w) s.social_w = page_w, s.social_h = page_h;
    }
    s.seconds = t.seconds;
    s.preview = s.social == 1 ? t.preview : 0;
    s.expires_us = r2_expiry(s.uploaded_us, t.days);
    str_set(s.marks, marks);
    R2Share page = s;
    if (page_w) {
        char page_key[R2_KEY_MAX];
        r2_page_key(key, page_key);
        r2_make_url(t.conf.public_url, page_key, s.version, s.url, sizeof s.url);
    } else r2_make_url(t.conf.public_url, key, s.version, s.url, sizeof s.url);
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (page_w && !r2_put_page(t.conf, page, false)) { // no page, no link: a card without it would be cached
        r2_undo(t.conf, key, "");
        r2_job_end(job, false, "", "The link's page didn't upload: try again");
        return;
    }
    folder = r2_bucket_bytes(t.conf); // the real total, with this clip in it
    AcquireSRWLockExclusive(&g_r2.lock);
    at = r2_find_locked(key);
    if (at < 0) { // gone while unlocked (deleted): nothing to hand out
        ReleaseSRWLockExclusive(&g_r2.lock);
        r2_job_end(job, false, "", "The link was deleted");
        return;
    }
    str_set(url, g_r2.shares[at].url);
    // The page or picture came out bigger than their room: the oldest others go now.
    i32 n = folder < 0 || !r2_may_clear_locked()
                ? 0 : r2_plan_cleanup(g_r2.shares, g_r2.count, r2_cap_locked(), r2_untracked_locked(folder), at, plan,
                                      COUNT(plan));
    r2_save_locked();
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!r2_job_end(job, true, url, "", key)) {
        r2_undo(t.conf, key, "");
        return;
    }
    if (n > 0) r2_remove_planned(t.conf, plan, n);
}

// An upload: the bucket's lock first (R2_LOCK_KEY), so no other Rekodr counts the same room, then the upload.
static void r2_run_upload(const R2Task &t)
{
    AcquireSRWLockShared(&g_r2.lock);
    u32 job = g_r2.jobs[t.slot].id;
    ReleaseSRWLockShared(&g_r2.lock);
    static R2Lock l;
    l = {};
    if (const char *no = r2_lock_take(t.conf, &l, job)) {
        DeleteFileW(t.file.s);
        if (t.social.s[0]) DeleteFileW(t.social.s);
        r2_job_end(job, false, "", no);
        return;
    }
    g_r2_held = &l;
    r2_upload_held(t);
    g_r2_held = 0;
    r2_lock_release(t.conf, &l);
}

// Expired links go from the bucket. Then the oldest unpinned links go until the bucket, at its real size, fits
// Rekodr's space (less when other buckets grew). While the space isn't known none go for it; that part waits for the next
// usage answer (r2_event).
static void r2_run_cleanup(const R2Task &t)
{
    static i32 plan[R2_MAX_SHARES];
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 expired = r2_plan_expired(g_r2.shares, g_r2.count, now_us(), plan, COUNT(plan));
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (expired > 0) r2_remove_planned(t.conf, plan, expired, "as it expired");
    AcquireSRWLockExclusive(&g_r2.lock);
    bool may_clear = r2_may_clear_locked();
    g_r2.cleanup_waiting = !may_clear;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!may_clear) {
        log_line("r2: the account's space isn't known yet: cleanup waits for its usage");
        return;
    }
    r2_abort_stale(t.conf, now_us());
    i64 folder = r2_bucket_bytes(t.conf);
    if (folder < 0) {
        log_line("r2: couldn't read how full the bucket is to fit its space");
        return;
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 n = r2_plan_cleanup(g_r2.shares, g_r2.count, r2_cap_locked(), r2_untracked_locked(folder), -1, plan,
                            COUNT(plan));
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (n < 0) log_line("r2: pinned links alone are over the space: nothing removed");
    else if (n > 0) r2_remove_planned(t.conf, plan, n);
}

// ---------------------------------------------------------------------------------------------------------------
// Custom uploaders: ShareX's .sxcu files in <config_dir>\uploaders, named (link_uploaders) by file name without
// ".sxcu". What's taken of one: RequestMethod (POST, PUT or PATCH), RequestURL (https only), Parameters, Headers,
// Body (MultipartFormData with Arguments and FileFormName, or Binary) and URL, the link made from the answer:
// {response} / $response$ for all of it, {json:a.b[0].c} / $json:a.b[0].c$ for a value in it. {filename} in a
// value is "clip.mp4".

// An uploader may have up to UP_PAIRS headers and arguments, each name and value under 256 bytes, its header lines
// ("name: value\r\n") at most UP_HEADER_BYTES in all and its arguments' names and values UP_ARG_BYTES; one with
// more is refused when it's read.
enum { UP_PAIRS = 12, UP_HEADER_BYTES = 2048, UP_ARG_BYTES = 4096 };

struct Uploader {
    char name[64];
    char method[8];
    char url[1024];      // RequestURL with Parameters added
    char form_name[64];  // "" = Binary: the file is the whole body
    char result[512];    // URL
    char deletion[512];  // DeletionURL, made from the answer as URL is; "" = none
    char pairs[2][UP_PAIRS][2][256]; // [0] Headers, [1] Arguments: name, value
    i32  count[2];
};

// After a key in the object at j->p. False if there's none.
static bool j_key(Json *j, const char *k, size_t kl)
{
    if (!j_eat(j, '{')) return false;
    while (!j_eat(j, '}') && j->p < j->end) {
        char name[128];
        if (!j_string(j, name, sizeof name)) return false;
        j_eat(j, ':');
        if (strlen(name) == kl && !strncmp(name, k, kl)) { j_ws(j); return true; }
        j_skip(j);
        j_eat(j, ',');
    }
    return false;
}

// A string or number at a path with array indexes ("files[0].url", "[0].link"), as text.
static bool json_path(const char *text, i64 len, const char *path, char *out, i32 cap)
{
    Json j = {text, text + len};
    out[0] = 0;
    for (const char *p = path; *p;) {
        if (*p == '.') { p++; continue; }
        if (*p == '[') {
            i32 n = atoi(p + 1);
            const char *close = strchr(p, ']');
            if (!close || !j_eat(&j, '[')) return false;
            for (i32 i = 0; i < n; i++) {
                j_skip(&j);
                if (!j_eat(&j, ',')) return false;
            }
            j_ws(&j);
            p = close + 1;
            continue;
        }
        size_t kl = strcspn(p, ".[");
        if (!j_key(&j, p, kl)) return false;
        p += kl;
    }
    j_ws(&j);
    if (j.p >= j.end) return false;
    if (*j.p == '"') return j_string(&j, out, cap) && out[0];
    if (*j.p == '{' || *j.p == '[') return false;
    i32 n = 0;
    while (j.p < j.end && *j.p != ',' && *j.p != '}' && *j.p != ']' && (u8)*j.p > ' ' && n < cap - 1) out[n++] = *j.p++;
    out[n] = 0;
    return n > 0 && strcmp(out, "null");
}

// The link from an uploader's URL template and the host's answer. False when a {json:...} isn't in the answer.
static bool uploader_result(const char *tmpl, const char *resp, char *out, i32 cap)
{
    i32 n = 0;
    out[0] = 0;
    char *body = (char *)resp;
    while (*body && (u8)*body <= ' ') body++;
    i32 blen = (i32)strlen(body);
    while (blen > 0 && (u8)body[blen - 1] <= ' ') blen--;
    if (!tmpl[0]) return snprintf(out, cap, "%.*s", blen, body) < cap && blen > 0;
    for (const char *p = tmpl; *p && n < cap - 1;) {
        bool dollar = *p == '$';
        if ((*p == '{' || dollar) && (starts_with(p + 1, "json:") || starts_with(p + 1, "response"))) {
            const char *end = strchr(p + 1, dollar ? '$' : '}');
            if (!end) return false;
            char val[1024] = "";
            if (starts_with(p + 1, "response")) snprintf(val, sizeof val, "%.*s", blen, body);
            else {
                char path[256];
                snprintf(path, sizeof path, "%.*s", (int)(end - p - 6), p + 6);
                if (!json_path(resp, (i64)strlen(resp), path, val, sizeof val)) return false;
            }
            n += snprintf(out + n, cap - n, "%s", val);
            if (n >= cap) n = cap - 1;
            p = end + 1;
        } else out[n++] = *p++;
    }
    out[n] = 0;
    return n > 0;
}

// `{filename}` in a value becomes "clip.mp4".
static void uploader_fill(const char *in, char *out, i32 cap)
{
    i32 n = 0;
    for (const char *p = in; *p && n < cap - 1;) {
        if (starts_with(p, "{filename}")) {
            n += snprintf(out + n, cap - n, "clip.mp4");
            if (n >= cap) n = cap - 1;
            p += 10;
        } else out[n++] = *p++;
    }
    out[n] = 0;
}

// The pairs of a top-level object ("Headers"), string values only. Returns how many, -1 when there are more than
// max or a name or value is 256 bytes or longer.
static i32 uploader_pairs(const char *text, i64 len, const char *key, char (*out)[2][256], i32 max)
{
    Json j = {text, text + len};
    if (!j_key(&j, key, strlen(key)) || !j_eat(&j, '{')) return 0;
    i32 n = 0;
    while (!j_eat(&j, '}') && j.p < j.end) {
        char k[512], v[512];
        if (!j_string(&j, k, sizeof k)) break;
        j_eat(&j, ':');
        j_ws(&j);
        if (j.p < j.end && *j.p == '"' && j_string(&j, v, sizeof v)) {
            if (n == max || strlen(k) > 255 || strlen(v) > 255) return -1;
            uploader_fill(k, out[n][0], 256);
            uploader_fill(v, out[n][1], 256);
            n++;
        } else j_skip(&j);
        j_eat(&j, ',');
    }
    return n;
}

// Reads an .sxcu file's text. False, with why, when Rekodr can't use it.
static bool uploader_parse(const char *text, i64 len, Uploader *u, char *why, i32 cap)
{
    *u = {};
    why[0] = 0;
    char body[32] = "", reqtype[32] = "";
    j_get(text, len, "Name", u->name, sizeof u->name);
    if (!j_get(text, len, "RequestMethod", u->method, sizeof u->method) &&
        !j_get(text, len, "RequestType", u->method, sizeof u->method))
        str_set(u->method, "POST");
    j_get(text, len, "RequestURL", u->url, sizeof u->url);
    j_get(text, len, "Body", body, sizeof body);
    j_get(text, len, "FileFormName", u->form_name, sizeof u->form_name);
    j_get(text, len, "URL", u->result, sizeof u->result);
    j_get(text, len, "DeletionURL", u->deletion, sizeof u->deletion);
    j_get(text, len, "DestinationType", reqtype, sizeof reqtype);
    for (char *c = u->method; *c; c++) *c = (char)toupper((u8)*c);
    u->count[0] = uploader_pairs(text, len, "Headers", u->pairs[0], UP_PAIRS);
    u->count[1] = uploader_pairs(text, len, "Arguments", u->pairs[1], UP_PAIRS);
    char params[UP_PAIRS][2][256];
    i32 np = uploader_pairs(text, len, "Parameters", params, UP_PAIRS);
    // Header lines and form fields go out as they are: no control bytes, and no ':' or '"' in a name
    i32 header_bytes = 0, arg_bytes = 0;
    bool bad_pair = false;
    for (i32 t = 0; t < 2; t++)
        for (i32 i = 0; i < u->count[t]; i++) {
            const char *k = u->pairs[t][i][0], *v = u->pairs[t][i][1];
            if (!k[0] || strpbrk(k, ":\"")) bad_pair = true;
            for (const char *c = k; *c; c++) bad_pair |= (u8)*c < ' ' || *c == 127;
            for (const char *c = v; *c; c++) bad_pair |= (u8)*c < ' ' || *c == 127;
            (t ? arg_bytes : header_bytes) += (i32)(strlen(k) + strlen(v)) + (t ? 0 : 4);
        }
    for (i32 i = 0; i < np; i++) {
        char k[768], v[768];
        r2_uri_encode(params[i][0], k, sizeof k);
        r2_uri_encode(params[i][1], v, sizeof v);
        i32 at = (i32)strlen(u->url);
        snprintf(u->url + at, sizeof u->url - at, "%s%s=%s", strchr(u->url, '?') ? "&" : "?", k, v);
    }
    if (!body[0]) str_set(body, u->form_name[0] ? "MultipartFormData" : "Binary");
    if (u->count[0] < 0 || u->count[1] < 0 || np < 0)
        snprintf(why, cap, "It has more than %d headers, arguments or parameters, or one 256 characters or longer",
                 UP_PAIRS);
    else if (header_bytes > UP_HEADER_BYTES || arg_bytes > UP_ARG_BYTES)
        snprintf(why, cap, "Its headers or arguments are too long");
    else if (bad_pair) snprintf(why, cap, "A header or argument has a character that can't be sent");
    else if (!starts_with(u->url, "https://")) snprintf(why, cap, "It must send to an https:// address");
    else if (strcmp(u->method, "POST") && strcmp(u->method, "PUT") && strcmp(u->method, "PATCH"))
        snprintf(why, cap, "It sends with %s: only POST, PUT and PATCH upload", u->method);
    else if (!strcmp(body, "MultipartFormData") && !u->form_name[0])
        snprintf(why, cap, "It has no FileFormName for the file");
    else if (strcmp(body, "MultipartFormData") && strcmp(body, "Binary"))
        snprintf(why, cap, "It sends its body as %s: only MultipartFormData and Binary carry a clip", body);
    else if (strstr(u->result, "{regex:") || strstr(u->result, "$regex:") || strstr(u->result, "{xml:") ||
             strstr(u->result, "$xml:"))
        snprintf(why, cap, "Its URL reads the answer with regex or xml: only {response} and {json:...} work");
    if (!strcmp(body, "Binary")) u->form_name[0] = 0;
    if (!u->name[0]) str_set(u->name, "Custom uploader");
    return !why[0];
}

static Path uploader_dir() { return path_join(g_app.paths.config_dir, L"uploaders"); }

// Loads <config_dir>\uploaders\<stem>.sxcu. False, with why, when it's missing or unusable.
static bool uploader_load(const char *stem, Uploader *u, char *why, i32 cap)
{
    wchar_t w[128], name[160];
    utf8_to_wide(stem, w, COUNT(w));
    swprintf(name, COUNT(name), L"%s.sxcu", w);
    i64 len = 0;
    char *text = wcspbrk(w, L"\\/:") ? 0 : read_file(path_join(uploader_dir(), name).s, &len);
    if (!text) {
        snprintf(why, cap, "There's no uploader named %s", stem);
        return false;
    }
    bool ok = uploader_parse(text, len, u, why, cap);
    free(text);
    return ok;
}

// The uploaders in the folder, by file name without .sxcu, sorted. Returns how many.
static i32 uploader_list(char (*stems)[64], i32 max)
{
    Path pattern = path_join(uploader_dir(), L"*.sxcu");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern.s, &fd);
    i32 n = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        char s[MAX_PATH];
        wide_to_utf8(fd.cFileName, s, sizeof s);
        char *dot = strrchr(s, '.');
        if (dot) *dot = 0;
        if (n < max && s[0] && strlen(s) < 64 && !strchr(s, ',')) str_set(stems[n++], s);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    qsort(stems, n, sizeof stems[0], [](const void *a, const void *b) { return _stricmp((const char *)a, (const char *)b); });
    return n;
}

// Copies an .sxcu file into the uploaders folder after checking it. Returns the name for link_uploaders, "" with
// why when it can't be used.
static bool uploader_add(const wchar_t *file, char *stem, i32 stem_cap, char *why, i32 cap)
{
    stem[0] = 0;
    i64 len = 0;
    char *text = read_file(file, &len);
    if (!text) {
        snprintf(why, cap, "Couldn't read the file");
        return false;
    }
    Uploader u;
    bool ok = uploader_parse(text, len, &u, why, cap);
    free(text);
    if (!ok) return false;
    const wchar_t *base = wcsrchr(file, L'\\');
    base = base ? base + 1 : file;
    char name[MAX_PATH];
    wide_to_utf8(base, name, sizeof name);
    char *dot = strrchr(name, '.');
    if (dot) *dot = 0;
    for (char *c = name; *c; c++)
        if (*c == ',' || *c == '/' || *c == '\\' || *c == ':') *c = '-';
    snprintf(stem, stem_cap, "%.60s", name);
    Path dir = uploader_dir();
    CreateDirectoryW(dir.s, 0);
    wchar_t w[128], target[160];
    utf8_to_wide(stem, w, COUNT(w));
    swprintf(target, COUNT(target), L"%s.sxcu", w);
    if (!CopyFileW(file, path_join(dir, target).s, FALSE)) {
        snprintf(why, cap, "Couldn't copy it to the uploaders folder");
        stem[0] = 0;
        return false;
    }
    return true;
}

// Deletes <config_dir>\uploaders\<stem>.sxcu. False when it isn't there or can't be deleted.
static bool uploader_remove(const char *stem)
{
    wchar_t w[128], name[160];
    utf8_to_wide(stem, w, COUNT(w));
    if (!w[0] || wcspbrk(w, L"\\/:")) return false;
    swprintf(name, COUNT(name), L"%s.sxcu", w);
    return DeleteFileW(path_join(uploader_dir(), name).s) != 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Uploads to custom uploaders

// One upload request: a form with the file in `form_name` ("clip.mp4", video/mp4) after `fields`, or with no
// form_name the file as the whole body.
struct UpRequest {
    const char *method, *url;   // https://host[:port]/path?query
    const char *headers;        // "Name: value\r\n..." or ""
    const char *(*fields)[2];
    i32         nfields;
    const char *form_name;
};

// Sends the request with the file, the answer read into resp. Returns the status, 0 if the host couldn't be
// reached.
static u32 up_send(const UpRequest &q, HANDLE f, i64 size, R2Progress *prog, char *resp, i32 cap)
{
    resp[0] = 0;
    if (r2_net_fake) return r2_net_fake(q.method, q.url, "", 0, prog, resp, cap, 0, 0);
    wchar_t wurl[1024], host[256], path[1024];
    utf8_to_wide(q.url, wurl, COUNT(wurl));
    URL_COMPONENTS uc = {sizeof uc};
    uc.lpszHostName = host;
    uc.dwHostNameLength = COUNT(host);
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = COUNT(path);
    wchar_t extra[1024] = L"";
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = COUNT(extra);
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) return 0;
    wcsncat(path, extra, COUNT(path) - wcslen(path) - 1);

    char boundary[48], pre[8192], post[64];
    i32 len = 0, post_len = 0;
    wchar_t hdrs[2600];
    char rnd[25];
    r2_random(rnd, 24);
    snprintf(boundary, sizeof boundary, "rekodr%s", rnd);
    if (q.form_name && q.form_name[0]) {
        for (i32 i = 0; i < q.nfields && len < (i32)sizeof pre; i++)
            len += snprintf(pre + len, sizeof pre - len,
                            "--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n%s\r\n", boundary,
                            q.fields[i][0], q.fields[i][1]);
        if (len >= (i32)sizeof pre) return 0;
        len += snprintf(pre + len, sizeof pre - len,
                        "--%s\r\nContent-Disposition: form-data; name=\"%s\"; filename=\"clip.mp4\"\r\n"
                        "Content-Type: video/mp4\r\n\r\n",
                        boundary, q.form_name);
        if (len >= (i32)sizeof pre) return 0;
        post_len = snprintf(post, sizeof post, "\r\n--%s--\r\n", boundary);
        swprintf(hdrs, COUNT(hdrs), L"%hsContent-Type: multipart/form-data; boundary=%hs", q.headers, boundary);
    } else swprintf(hdrs, COUNT(hdrs), L"%hsContent-Type: video/mp4", q.headers);
    wchar_t method[8];
    utf8_to_wide(q.method, method, COUNT(method));

    u32 status = 0;
    HINTERNET session = WinHttpOpen(L"rekodr", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, 0, 0, 0);
    HINTERNET conn = session ? WinHttpConnect(session, host, uc.nPort, 0) : 0;
    HINTERNET req = conn ? WinHttpOpenRequest(conn, method, path, 0, 0, 0, WINHTTP_FLAG_SECURE) : 0;
    if (req) {
        WinHttpSetTimeouts(req, 15000, 15000, 120000, 300000); // the host answers once the whole file is in
        DWORD total = (DWORD)(len + size + post_len), wrote = 0;
        LARGE_INTEGER zero = {};
        bool sent = SetFilePointerEx(f, zero, 0, FILE_BEGIN) &&
                    WinHttpSendRequest(req, hdrs, (DWORD)-1L, 0, 0, total, 0) &&
                    (!len || (WinHttpWriteData(req, pre, len, &wrote) && wrote == (DWORD)len));
        static thread_local u8 *buf;
        if (!buf) buf = (u8 *)malloc(1 << 20);
        for (i64 left = size; sent && left > 0;) {
            DWORD want = (DWORD)(left < (1 << 20) ? left : (1 << 20)), got = 0;
            if (!ReadFile(f, buf, want, &got, 0) || got != want) { sent = false; break; }
            if (!WinHttpWriteData(req, buf, got, &wrote) || wrote != got) { sent = false; break; }
            left -= got;
            prog->done += got;
            r2_set_progress(prog->job, (f32)((f64)prog->done / (f64)prog->total));
            if (g_r2.stop || r2_cancelled(prog->job)) sent = false; // dropped mid-way: the host keeps nothing
        }
        sent = sent && (!post_len || (WinHttpWriteData(req, post, post_len, &wrote) && wrote == (DWORD)post_len));
        DWORD code = 0, clen = sizeof code;
        if (sent && WinHttpReceiveResponse(req, 0) &&
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, 0, &code, &clen, 0))
            status = code;
        i32 have = 0;
        while (status) {
            DWORD got = 0;
            if (have >= cap - 1 || !WinHttpReadData(req, resp + have, cap - 1 - have, &got) || !got) break;
            have += (i32)got;
            resp[have] = 0;
        }
        if (!status) DEV_LOG("r2: %ls: no answer (error %d)", host, (int)GetLastError());
    }
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (session) WinHttpCloseHandle(session);
    return status;
}

// Fetches `url` (a custom uploader's DeletionURL), the answer dropped. Whether it answered 2xx.
static bool up_get(const char *url)
{
    char resp[1024];
    if (r2_net_fake) return r2_ok(r2_net_fake("GET", url, "", 0, 0, resp, sizeof resp, 0, 0));
    wchar_t wurl[1024], host[256], path[1024], extra[1024] = L"";
    utf8_to_wide(url, wurl, COUNT(wurl));
    URL_COMPONENTS uc = {sizeof uc};
    uc.lpszHostName = host;
    uc.dwHostNameLength = COUNT(host);
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = COUNT(path);
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = COUNT(extra);
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) return false;
    wcsncat(path, extra, COUNT(path) - wcslen(path) - 1);
    DWORD code = 0, len = sizeof code;
    HINTERNET session = WinHttpOpen(L"rekodr", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, 0, 0, 0);
    HINTERNET conn = session ? WinHttpConnect(session, host, uc.nPort, 0) : 0;
    HINTERNET req = conn ? WinHttpOpenRequest(conn, L"GET", path, 0, 0, 0, WINHTTP_FLAG_SECURE) : 0;
    if (req) {
        WinHttpSetTimeouts(req, 15000, 15000, 30000, 30000);
        if (!WinHttpSendRequest(req, 0, 0, 0, 0, 0, 0) || !WinHttpReceiveResponse(req, 0) ||
            !WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, 0, &code, &len, 0))
            code = 0;
    }
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (session) WinHttpCloseHandle(session);
    if (!r2_ok(code)) log_line("r2: the uploader's delete link answered %u", (unsigned)code);
    return r2_ok(code);
}

// The upload step of a job with no R2: the uploaders Share chose, by name, each tried in turn until one gives a link.
static void r2_run_uploader(const R2Task &t)
{
    u32 job = 0;
    R2Work w = {};
    AcquireSRWLockExclusive(&g_r2.lock);
    job = g_r2.jobs[t.slot].id;
    g_r2.jobs[t.slot].state = R2_UPLOADING;
    g_r2.jobs[t.slot].progress = 0;
    str_set(w.title, g_r2.work[t.slot].title);
    str_set(w.game, g_r2.work[t.slot].game);
    w.src = g_r2.work[t.slot].src;
    w.lib_key = g_r2.work[t.slot].lib_key;
    ReleaseSRWLockExclusive(&g_r2.lock);

    if (r2_cancelled_before(job, t.file)) return;
    char err[256] = "", url[512] = "", used_name[64] = "", undo[512] = "";
    HANDLE f = CreateFileW(t.file.s, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, 0);
    LARGE_INTEGER size = {};
    if (f == INVALID_HANDLE_VALUE) str_set(err, "Couldn't open the copy to upload");
    else GetFileSizeEx(f, &size);
    i32 named = 0;
    static thread_local char resp[16384];
    static thread_local Uploader u;
    for (const char *p = t.hosts; *p && !err[0] && !url[0] && !g_r2.stop && !r2_cancelled(job);) {
        const char *end = strchr(p, ',');
        char name[64];
        snprintf(name, sizeof name, "%.*s", end ? (int)(end - p) : (int)strlen(p), p);
        p = end ? end + 1 : p + strlen(p);
        char *nm = trim(name);
        if (!nm[0]) continue;
        named++;
        R2Progress prog = {job, 0, size.QuadPart > 0 ? size.QuadPart : 1};
        char why[256] = "";
        if (uploader_load(nm, &u, why, sizeof why)) {
            char headers[UP_HEADER_BYTES + 1] = "";
            i32 hl = 0;
            for (i32 i = 0; i < u.count[0] && hl < (i32)sizeof headers; i++)
                hl += snprintf(headers + hl, sizeof headers - hl, "%s: %s\r\n", u.pairs[0][i][0], u.pairs[0][i][1]);
            const char *fields[UP_PAIRS][2];
            for (i32 i = 0; i < u.count[1]; i++) {
                fields[i][0] = u.pairs[1][i][0];
                fields[i][1] = u.pairs[1][i][1];
            }
            UpRequest q = {u.method, u.url, headers, fields, u.count[1], u.form_name};
            u32 status = 0;
            for (i32 attempt = 0;; attempt++) {
                prog.done = 0;
                r2_set_progress(job, 0);
                status = up_send(q, f, size.QuadPart, &prog, resp, sizeof resp);
                if (r2_ok(status) || !r2_retry_wait(job, attempt, u.name, status)) break;
            }
            char link[512];
            if (status >= 200 && status < 300 && uploader_result(u.result, resp, link, sizeof link) &&
                starts_with(link, "http") && !strpbrk(link, " \r\n<\"")) {
                str_set(url, link);
                snprintf(used_name, sizeof used_name, "%s", nm);
                if (!u.deletion[0] || !uploader_result(u.deletion, resp, undo, sizeof undo) ||
                    !starts_with(undo, "http") || strpbrk(undo, " \r\n<\""))
                    undo[0] = 0;
            } else if (!status) snprintf(why, sizeof why, "Couldn't reach %s", u.name);
            else if (status >= 200 && status < 300) snprintf(why, sizeof why, "%s answered without a link", u.name);
            else snprintf(why, sizeof why, "%s answered %u: %.80s", u.name, status, trim(resp));
        }
        if (!url[0] && why[0]) {
            log_line("r2: %s", why);
            str_set(err, why);
            if (*p) err[0] = 0; // the next uploader gets the clip
        }
    }
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    DeleteFileW(t.file.s);
    if (r2_cancelled(job)) { // what went up is deleted where the uploader allows it
        if (url[0] && undo[0]) up_get(undo);
        url[0] = 0;
        str_set(err, "Cancelled");
    }
    if (!url[0] && !err[0]) {
        if (!named) str_set(err, SHARE_NO_BUCKET);
        else str_set(err, g_r2.stop ? "Stopped" : "No uploader took the clip");
    }
    if (!url[0]) {
        r2_job_end(job, false, "", err);
        return;
    }

    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    r2_replace_locked(t.replace);
    r2_room_locked();
    R2Share &s = g_r2.shares[g_r2.count++];
    s = {};
    char rnd[17];
    r2_random(rnd, 16);
    snprintf(s.key, sizeof s.key, "%.30s/%s", used_name, rnd); // the uploader, and a name of its own
    s.host = HOST_CUSTOM;
    s.version = 1;
    s.bytes = size.QuadPart;
    s.uploaded_us = now_us();
    s.lib_key = w.lib_key;
    s.seconds = t.seconds;
    s.preview = t.preview;
    str_set(s.url, url);
    str_set(s.title, w.title);
    str_set(s.game, w.game);
    wide_to_utf8(w.src.s, s.path, sizeof s.path);
    char key[R2_KEY_MAX];
    str_set(key, s.key);
    r2_save_locked();
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!r2_job_end(job, true, url, "", key, undo)) r2_undo(t.conf, key, undo);
    r2_post(R2_EV_HISTORY, 0);
}

static void r2_run_delete(const R2Task &t)
{
    if (t.undo[0]) up_get(t.undo);
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 i = r2_find_locked(t.key);
    bool remote = i >= 0 && r2_in_bucket(g_r2.shares[i]);
    bool page = i >= 0 && g_r2.shares[i].page_w > 0, social = i >= 0 && g_r2.shares[i].social == 1;
    char at[R2_KEY_MAX] = "";
    if (i >= 0) str_set(at, r2_object_key(g_r2.shares[i]));
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (i < 0) return;
    if (remote && !r2_delete_share(t.conf, t.key, at, page, social)) {
        event_post_text(EV_LOG, "Couldn't delete the clip from the bucket");
        return;
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    i = r2_find_locked(t.key);
    if (i >= 0) r2_drop_locked(i);
    r2_save_locked();
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_post(R2_EV_HISTORY, 0);
}

// ---------------------------------------------------------------------------------------------------------------
// Cloudflare's API (api.cloudflare.com) and sign-in (dash.cloudflare.com)

// Sign in with Cloudflare: an OAuth public client with PKCE (S256), answered on a fixed loopback port. The
// redirect address and scopes are the ones the client is registered with (Account Settings Read, Workers R2 Storage
// Write, Account Analytics Read, API Tokens Write, Workers Scripts Edit). The bucket's own token is a user API token,
// made with user-api-tokens.write; it deploys the clip pages' Worker, which the grant allows with
// workers-scripts.edit.
static const char CF_OAUTH_CLIENT_ID[] = "0e0024986eb482790af86a04235cebbd";
enum { CF_OAUTH_PORT = 8977 };
static const char CF_OAUTH_REDIRECT[] = "http://127.0.0.1:8977/oauth/callback";
static const char CF_OAUTH_SCOPES[] =
    "account-settings.read workers-r2.write account-analytics.read user-api-tokens.write workers-scripts.edit";
static const wchar_t CF_DASH_HOST[] = L"dash.cloudflare.com";
static const i64 CF_SIGNIN_WAIT_US = 10ll * 60 * 1000000; // how long the browser has to come back
static const i64 CF_SIGNIN_HINT_US = 60ll * 1000000;       // when the wait says Cloudflare's page may show an error

// Permission groups: what the bucket's own token gets (looked up by name, the id if that fails). It writes that one
// bucket's files and, on the account, reads its analytics and billing (the read guard and the charge stop), sets the
// budget alert and deploys the clip pages' Worker.
static const struct { const char *name, *id; } CF_PERM_BUCKET_ITEMS = {"Workers R2 Storage Bucket Item Write",
                                                                       "2efd5506f9c8494dacb1fa10a3e7d5b6"};
static const struct { const char *name, *id; } CF_PERM_ACCOUNT[] = {
    {"Account Analytics Read", "b89a480218d04ceb98b4fe57ca29dc1f"},
    {"Billing Read", "7cf72faf220841aabcfdfab81c43c4f6"},
    {"Notifications Write", "c3c847c5802d4ce3ba00e3e97b3c8555"},
    {"Workers Scripts Write", "e086da7e2179491d91ee5f35b3ca210a"},
};

// R2's error codes in Cloudflare's answers
enum { CF_NO_SUCH_BUCKET = 10006, CF_BUCKET_EXISTS = 10073, CF_R2_OFF = 10042 };

// The request classes Cloudflare bills R2 operations by: 'A', 'B', or 0 for free ones.
static char r2_op_class(const char *action)
{
    static const char *A[] = {"ListBuckets", "PutBucket", "ListObjects", "PutObject", "CopyObject",
                              "CompleteMultipartUpload", "CreateMultipartUpload", "LifecycleStorageTierTransition",
                              "ListMultipartUploads", "UploadPart", "UploadPartCopy", "ListParts",
                              "PutBucketEncryption", "PutBucketCors", "PutBucketLifecycleConfiguration"};
    static const char *B[] = {"HeadBucket", "HeadObject", "GetObject", "UsageSummary", "GetBucketEncryption",
                              "GetBucketLocation", "GetBucketCors", "GetBucketLifecycleConfiguration"};
    for (const char *a : A)
        if (!strcmp(action, a)) return 'A';
    for (const char *b : B)
        if (!strcmp(action, b)) return 'B';
    return 0;
}

// Dollars for a month with this much stored and these requests, past the free allowances.
static f64 r2_month_cost(i64 bytes, i64 class_a, i64 class_b)
{
    f64 a = (f64)class_a - R2_FREE_A, b = (f64)class_b - R2_FREE_B;
    return r2_cost_for(bytes) + (a > 0 ? a / 1e6 * R2_PRICE_A : 0) + (b > 0 ? b / 1e6 * R2_PRICE_B : 0);
}

// R2's rule for bucket names: 3 to 63 lower-case letters, digits and hyphens, a letter or digit at each end.
static bool r2_bucket_name_ok(const char *s)
{
    i32 n = (i32)strlen(s);
    if (n < 3 || n > 63 || s[0] == '-' || s[n - 1] == '-') return false;
    for (i32 i = 0; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-')) return false;
    return true;
}

// The first error in an answer: its code (0 if none) and message.
static i32 r2_cf_error(const char *resp, char *msg, i32 cap)
{
    char code[16];
    msg[0] = 0;
    i64 len = (i64)strlen(resp);
    json_path(resp, len, "errors[0].message", msg, cap);
    return json_path(resp, len, "errors[0].code", code, sizeof code) ? atoi(code) : 0;
}

// Whether Cloudflare's API turned the bucket's key away: 401, or 403 with "Authentication error" (code 10000), which
// a deleted or expired key, or one without the permission asked for, gets.
static bool r2_api_rejected(u32 status, const char *resp)
{
    if (status == 401) return true;
    if (status != 403) return false;
    char msg[200];
    return r2_cf_error(resp, msg, sizeof msg) == 10000 || !strcmp(msg, "Authentication error");
}

// /user/tokens/verify or /accounts/<id>/tokens/verify: the token's id, while it's active.
static bool r2_parse_verify(const char *resp, char *id, i32 cap)
{
    char status[32];
    i64 len = (i64)strlen(resp);
    return json_path(resp, len, "result.status", status, sizeof status) && !strcmp(status, "active") &&
           json_path(resp, len, "result.id", id, cap);
}

// GET /accounts: their ids and names. Returns how many.
static i32 r2_parse_accounts(const char *resp, char (*ids)[40], char (*names)[128], i32 max)
{
    i64 len = (i64)strlen(resp);
    i32 n = 0;
    for (; n < max; n++) {
        char path[48];
        snprintf(path, sizeof path, "result[%d].id", n);
        if (!json_path(resp, len, path, ids[n], 40)) break;
        snprintf(path, sizeof path, "result[%d].name", n);
        json_path(resp, len, path, names[n], 128);
    }
    return n;
}

// The id of the permission group named `name` in a list of them.
static bool r2_parse_perm_group(const char *resp, const char *name, char *id, i32 cap)
{
    i64 len = (i64)strlen(resp);
    char path[48], n[128];
    for (i32 i = 0; i < 2000; i++) {
        snprintf(path, sizeof path, "result[%d].name", i);
        if (!json_path(resp, len, path, n, sizeof n)) break;
        snprintf(path, sizeof path, "result[%d].id", i);
        if (!strcmp(n, name)) return json_path(resp, len, path, id, cap);
    }
    return false;
}

// The body that makes the bucket's own token: `items` (the bucket's files) on that bucket, `acct` (CF_PERM_ACCOUNT's
// ids, in order) on the account.
static void r2_token_body(char *out, i32 cap, const char *account, const char *bucket, const char *items,
                          const char (*acct)[40])
{
    i32 k = snprintf(out, cap,
                     "{\"name\":\"" APP_NAME " (%s)\",\"policies\":[{\"effect\":\"allow\",\"resources\":"
                     "{\"com.cloudflare.edge.r2.bucket.%s_default_%s\":\"*\"},\"permission_groups\":[{\"id\":\"%s\"}]},"
                     "{\"effect\":\"allow\",\"resources\":{\"com.cloudflare.api.account.%s\":\"*\"},\"permission_groups\":[",
                     bucket, account, bucket, items, account);
    for (i32 i = 0; i < (i32)COUNT(CF_PERM_ACCOUNT); i++)
        k += snprintf(out + k, cap - k, "%s{\"id\":\"%s\"}", i ? "," : "", acct[i]);
    snprintf(out + k, cap - k, "]}]}");
}

// The budget alert a sign-in offers, found again by its name
static const char R2_ALERT_NAME[] = APP_NAME ": any charge";
static const char R2_ALERT_DESC[] = "Set by " APP_NAME " at sign-in. It only emails; it stops nothing.";

// Whether a list of the account's notification policies has the budget alert.
static bool r2_has_alert(const char *resp)
{
    i64 len = (i64)strlen(resp);
    char path[48], v[128];
    for (i32 i = 0; i < 1000; i++) {
        snprintf(path, sizeof path, "result[%d].name", i);
        if (!json_path(resp, len, path, v, sizeof v)) break;
        if (!strcmp(v, R2_ALERT_NAME)) return true;
    }
    return false;
}

// The budget alert: Cloudflare emails `email` once the account's spend reaches a cent.
static void r2_alert_body(char *out, i32 cap, const char *email)
{
    char esc[512];
    json_escape(email, esc, sizeof esc);
    snprintf(out, cap,
             "{\"name\":\"%s\",\"description\":\"%s\",\"enabled\":true,\"alert_type\":\"billing_budget_alert\","
             "\"filters\":{\"total_spend_dollars\":[\"0.01\"]},\"mechanisms\":{\"email\":[{\"id\":\"%s\"}]}}",
             R2_ALERT_NAME, R2_ALERT_DESC, esc);
}

// R2 charges that stop links: a cent, summed over the window read (smaller charges don't stop them)
static constexpr f64 R2_CHARGE_STOP = 0.01;

// The R2 charges in Cloudflare's Billable Usage rows, in dollars: each R2 row's BilledCost (its EffectiveCost when
// it has none), summed.
static f64 r2_parse_charges(const char *resp)
{
    i64 len = (i64)strlen(resp);
    char path[64], v[64];
    f64 sum = 0;
    for (i32 i = 0; i < 100000; i++) {
        snprintf(path, sizeof path, "result[%d].ServiceFamilyName", i);
        if (!json_path(resp, len, path, v, sizeof v)) break;
        if (strcmp(v, "R2")) continue;
        snprintf(path, sizeof path, "result[%d].BilledCost", i);
        bool billed = json_path(resp, len, path, v, sizeof v);
        snprintf(path, sizeof path, "result[%d].EffectiveCost", i);
        if (billed || json_path(resp, len, path, v, sizeof v)) sum += atof(v);
    }
    return sum;
}

// Whether the charges stop links; a hair under a cent counts, for the sum's rounding.
static bool r2_charges_stop(f64 dollars) { return dollars >= R2_CHARGE_STOP - 1e-9; }

// A token just made: its id and value.
static bool r2_parse_new_token(const char *resp, char *id, i32 id_cap, char *value, i32 value_cap)
{
    i64 len = (i64)strlen(resp);
    return json_path(resp, len, "result.id", id, id_cap) && json_path(resp, len, "result.value", value, value_cap);
}

struct R2OAuth {
    char access[2048], refresh[1024];
    i64  expires_in; // seconds
    char error[64];  // "invalid_grant" and the like
    char scope[512]; // what the player allowed, space separated
};

// Whether a space-separated scope list holds `name`.
static bool r2_scope_has(const char *scope, const char *name)
{
    size_t n = strlen(name);
    for (const char *p = scope; *p;) {
        while (*p == ' ') p++;
        const char *e = p;
        while (*e && *e != ' ') e++;
        if ((size_t)(e - p) == n && !strncmp(p, name, n)) return true;
        p = e;
    }
    return false;
}

// Cloudflare's sign-in page lists API Tokens Write as a sensitive scope, off until the player turns it on.
#define R2_NEED_TOKENS_WRITE \
    "On Cloudflare's sign-in page, turn on \"API Tokens Write\" and sign in again: " APP_NAME " needs it to make a " \
    "key for the bucket"

// The sign-in's token answer, to the code or a refresh.
static bool r2_parse_oauth(const char *resp, R2OAuth *o)
{
    char n[24];
    i64 len = (i64)strlen(resp);
    *o = {};
    json_path(resp, len, "error", o->error, sizeof o->error);
    json_path(resp, len, "refresh_token", o->refresh, sizeof o->refresh);
    json_path(resp, len, "scope", o->scope, sizeof o->scope);
    o->expires_in = json_path(resp, len, "expires_in", n, sizeof n) ? _atoi64(n) : 0;
    return json_path(resp, len, "access_token", o->access, sizeof o->access);
}

// The GraphQL answer to r2_usage_query: what the bucket holds (its last count this month), the requests by class,
// and what the whole account holds: each bucket's newest count, added up.
static bool r2_parse_usage(const char *resp, R2Fetched *out)
{
    i64 len = (i64)strlen(resp);
    char v[32], action[64];
    *out = {};
    const char *acc = "data.viewer.accounts[0].";
    char path[96];
    snprintf(path, sizeof path, "%sstorage[0].max.payloadSize", acc);
    bool any = json_path(resp, len, path, v, sizeof v);
    out->bytes = any ? _atoi64(v) : 0;
    snprintf(path, sizeof path, "%sstorage[0].max.metadataSize", acc);
    if (json_path(resp, len, path, v, sizeof v)) out->bytes += _atoi64(v);
    bool has_ops = false;
    for (i32 i = 0; i < 1000; i++) {
        snprintf(path, sizeof path, "%sops[%d].dimensions.actionType", acc, i);
        if (!json_path(resp, len, path, action, sizeof action)) break;
        snprintf(path, sizeof path, "%sops[%d].sum.requests", acc, i);
        i64 n = json_path(resp, len, path, v, sizeof v) ? _atoi64(v) : 0;
        char cls = r2_op_class(action);
        if (cls == 'A') out->class_a += n;
        else if (cls == 'B') out->class_b += n;
        has_ops = true;
    }
    for (i32 i = 0; i < 1000; i++) {
        snprintf(path, sizeof path, "%saccount[%d].dimensions.actionType", acc, i);
        if (!json_path(resp, len, path, action, sizeof action)) break;
        snprintf(path, sizeof path, "%saccount[%d].sum.requests", acc, i);
        if (!json_path(resp, len, path, v, sizeof v)) continue;
        char cls = r2_op_class(action);
        if (cls == 'B') out->account_reads += _atoi64(v);
        else if (cls == 'A') out->account_writes += _atoi64(v);
    }
    out->account_bytes = strstr(resp, "\"total\":[") ? 0 : -1;
    static char seen[64][64];
    i32 buckets = 0;
    char name[64];
    for (i32 i = 0; out->account_bytes >= 0 && i < 1000; i++) {
        snprintf(path, sizeof path, "%stotal[%d].dimensions.bucketName", acc, i);
        if (!json_path(resp, len, path, name, sizeof name)) break;
        bool dup = false;
        for (i32 k = 0; k < buckets && !dup; k++) dup = !strcmp(seen[k], name);
        if (dup) continue; // an older count of a bucket already added: rows come newest first
        if (buckets == (i32)COUNT(seen)) break;
        str_set(seen[buckets++], name);
        snprintf(path, sizeof path, "%stotal[%d].max.payloadSize", acc, i);
        if (json_path(resp, len, path, v, sizeof v)) out->account_bytes += _atoi64(v);
        snprintf(path, sizeof path, "%stotal[%d].max.metadataSize", acc, i);
        if (json_path(resp, len, path, v, sizeof v)) out->account_bytes += _atoi64(v);
    }
    // The Workers' requests this UTC day, by Worker
    out->worker_requests = out->rekodr_requests = strstr(resp, "\"workers\":[") ? 0 : -1;
    for (i32 i = 0; out->worker_requests >= 0 && i < 1000; i++) {
        snprintf(path, sizeof path, "%sworkers[%d].sum.requests", acc, i);
        if (!json_path(resp, len, path, v, sizeof v)) break;
        i64 n = _atoi64(v);
        out->worker_requests += n;
        snprintf(path, sizeof path, "%sworkers[%d].dimensions.scriptName", acc, i);
        if (json_path(resp, len, path, name, sizeof name) && !strcmp(name, R2_WORKER_NAME)) out->rekodr_requests += n;
    }
    // An empty month has empty lists; an error has no data at all
    return any || has_ops || strstr(resp, "\"storage\":[]") != 0;
}

// The GraphQL request for a bucket from `start` to `end` (ISO 8601, UTC): its storage, its requests by type, the
// GET requests for each file (plays) over that time, since `day` (local midnight, in UTC) and since `since` (24
// hours ago), the requests by type to every bucket of the account, every bucket's storage newest first, and each
// Worker's requests since `utc_day` (the UTC day's start).
static void r2_usage_query(const char *account, const char *bucket, const char *start, const char *end,
                           const char *day, const char *since, const char *utc_day, char *out, i32 cap)
{
    snprintf(out, cap,
             "{\"query\":\"query($accountTag:string!,$bucketName:string,$startDate:Time,$endDate:Time,$dayStart:Time,"
             "$since:Time,$utcDay:Time,$get:string){viewer{accounts(filter:{accountTag:$accountTag}){"
             "storage:r2StorageAdaptiveGroups(limit:1,filter:{datetime_geq:$startDate,datetime_leq:$endDate,"
             "bucketName:$bucketName},orderBy:[datetime_DESC]){max{payloadSize metadataSize} dimensions{datetime}} "
             "ops:r2OperationsAdaptiveGroups(limit:1000,filter:{datetime_geq:$startDate,datetime_leq:$endDate,"
             "bucketName:$bucketName}){sum{requests} dimensions{actionType}} "
             "month:r2OperationsAdaptiveGroups(limit:10000,filter:{datetime_geq:$startDate,datetime_leq:$endDate,"
             "bucketName:$bucketName,actionType:$get}){sum{requests} dimensions{objectName}} "
             "today:r2OperationsAdaptiveGroups(limit:10000,filter:{datetime_geq:$dayStart,datetime_leq:$endDate,"
             "bucketName:$bucketName,actionType:$get}){sum{requests} dimensions{objectName}} "
             "day:r2OperationsAdaptiveGroups(limit:10000,filter:{datetime_geq:$since,datetime_leq:$endDate,"
             "bucketName:$bucketName,actionType:$get}){sum{requests} dimensions{objectName}} "
             "account:r2OperationsAdaptiveGroups(limit:1000,filter:{datetime_geq:$startDate,datetime_leq:$endDate})"
             "{sum{requests} dimensions{actionType}} "
             "total:r2StorageAdaptiveGroups(limit:1000,filter:{datetime_geq:$startDate,datetime_leq:$endDate},"
             "orderBy:[datetime_DESC]){max{payloadSize metadataSize} dimensions{datetime bucketName}} "
             "workers:workersInvocationsAdaptive(limit:1000,filter:{datetime_geq:$utcDay,datetime_leq:$endDate})"
             "{sum{requests} dimensions{scriptName}}}}}\","
             "\"variables\":{\"accountTag\":\"%s\",\"bucketName\":\"%s\",\"startDate\":\"%s\",\"endDate\":\"%s\","
             "\"dayStart\":\"%s\",\"since\":\"%s\",\"utcDay\":\"%s\",\"get\":\"GetObject\"}}",
             account, bucket, start, end, day, since, utc_day);
}

// One list of per-file plays in the usage answer ("month", "today" or "day"): each file's name and count. Returns how
// many.
static i32 r2_parse_plays(const char *resp, const char *list, char (*keys)[R2_KEY_MAX], i64 *counts, i32 max)
{
    i64 len = (i64)strlen(resp);
    char path[96], v[32];
    i32 n = 0;
    for (i32 i = 0; n < max && i < 10000; i++) {
        snprintf(path, sizeof path, "data.viewer.accounts[0].%s[%d].dimensions.objectName", list, i);
        char key[256];
        if (!json_path(resp, len, path, key, sizeof key)) break;
        if (strlen(key) >= R2_KEY_MAX) continue;
        snprintf(path, sizeof path, "data.viewer.accounts[0].%s[%d].sum.requests", list, i);
        str_set(keys[n], key);
        counts[n++] = json_path(resp, len, path, v, sizeof v) ? _atoi64(v) : 0;
    }
    return n;
}

// base64url without padding, as PKCE uses.
static void r2_b64url(const u8 *b, i32 n, char *out)
{
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    i32 o = 0;
    for (i32 i = 0; i < n; i += 3) {
        u32 v = (u32)b[i] << 16 | (i + 1 < n ? (u32)b[i + 1] << 8 : 0) | (i + 2 < n ? b[i + 2] : 0);
        out[o++] = T[v >> 18 & 63];
        out[o++] = T[v >> 12 & 63];
        if (i + 1 < n) out[o++] = T[v >> 6 & 63];
        if (i + 2 < n) out[o++] = T[v & 63];
    }
    out[o] = 0;
}

// PKCE's S256 challenge for a verifier.
static void r2_pkce_challenge(const char *verifier, char out[44])
{
    u8 h[32];
    if (r2_sha256(verifier, strlen(verifier), h)) r2_b64url(h, 32, out);
    else out[0] = 0;
}

// Undoes percent-encoding and '+' for a space.
static void r2_url_decode(const char *s, i32 n, char *out, i32 cap)
{
    i32 o = 0;
    for (i32 i = 0; i < n && o < cap - 1; i++) {
        if (s[i] == '+') out[o++] = ' ';
        else if (s[i] == '%' && i + 2 < n && isxdigit((u8)s[i + 1]) && isxdigit((u8)s[i + 2])) {
            char hex[3] = {s[i + 1], s[i + 2], 0};
            out[o++] = (char)strtol(hex, 0, 16);
            i += 2;
        } else out[o++] = s[i];
    }
    out[o] = 0;
}

// A query parameter's value, decoded. False when it isn't there.
static bool r2_query_param(const char *query, const char *name, char *out, i32 cap)
{
    out[0] = 0;
    size_t nl = strlen(name);
    for (const char *p = query; p && *p;) {
        const char *end = p + strcspn(p, "& ");
        if (!strncmp(p, name, nl) && p[nl] == '=') {
            r2_url_decode(p + nl + 1, (i32)(end - p - nl - 1), out, cap);
            return true;
        }
        if (*end != '&') break;
        p = end + 1;
    }
    return false;
}

enum R2Callback : u8 { R2_CB_OTHER, R2_CB_CODE, R2_CB_REFUSED, R2_CB_CANCELLED };

// What the browser sent to the loopback port: the sign-in's answer, or something else (a favicon). `request` is
// the request's first line, "GET /oauth/callback?code=...&state=... HTTP/1.1". A refusal leaves Cloudflare's
// reason in `code`.
static R2Callback r2_callback_parse(const char *request, char *code, i32 code_cap, char *state, i32 state_cap)
{
    code[0] = state[0] = 0;
    const char *p = "GET /oauth/callback?";
    if (strncmp(request, p, strlen(p))) return R2_CB_OTHER;
    const char *q = request + strlen(p);
    r2_query_param(q, "state", state, state_cap);
    char err[64];
    if (r2_query_param(q, "error", err, sizeof err)) {
        if (!r2_query_param(q, "error_description", code, code_cap)) snprintf(code, code_cap, "%s", err);
        return !strcmp(err, "access_denied") ? R2_CB_CANCELLED : R2_CB_REFUSED;
    }
    return r2_query_param(q, "code", code, code_cap) && code[0] ? R2_CB_CODE : R2_CB_OTHER;
}

// The browser's answer when the sign-in comes back: signed in, cancelled, or failed with Cloudflare's reason (made
// safe and ASCII). A request that isn't the sign-in's gets an empty 404.
static void r2_done_page(R2Callback cb, const char *reason, char *out, i32 cap)
{
    if (cb == R2_CB_OTHER) {
        snprintf(out, cap, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
    i32 len = snprintf(out, cap,
                       "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\n"
                       "Connection: close\r\n\r\n<!doctype html><title>" APP_NAME "</title>"
                       "<p style=\"font:16px sans-serif;margin:40px\">");
    if (cb == R2_CB_CODE)
        len += snprintf(out + len, cap - len, "Signed in. You can close this tab and go back to " APP_NAME ".");
    else if (cb == R2_CB_CANCELLED)
        len += snprintf(out + len, cap - len, "The sign-in was cancelled. You can close this tab.");
    else {
        len += snprintf(out + len, cap - len, "The sign-in failed. Cloudflare said: ");
        r2_html_text(reason, out, cap - 120, &len);
        len += snprintf(out + len, cap - len, "<br>You can close this tab and try again in " APP_NAME ".");
    }
    snprintf(out + len, cap - len, "</p>");
}

// One HTTPS request with the body in memory; `headers` are "Name: value" lines joined by \r\n. Returns the status,
// 0 = no answer; the answer's body (cut at cap) goes to resp.
// Tests stand in for Cloudflare's API and sign-in here: `where` is the host and path ("api.cloudflare.com/client/v4/
// accounts/..."); g_r2_fake_rename says whether the call sent allow-rename.
static u32 (*r2_api_fake)(const char *method, const char *where, const char *body, char *resp, i32 cap);
static bool g_r2_fake_rename;

static u32 r2_https(const wchar_t *host, const char *method, const char *path, const char *headers, const char *body,
                    char *resp, i32 cap)
{
    resp[0] = 0;
    if (r2_api_fake) {
        g_r2_fake_rename = headers && strstr(headers,"\r\nallow-rename: 1") != 0;
        char where[1200];
        snprintf(where, sizeof where, "%ls%s", host, path);
        return r2_api_fake(method, where, body, resp, cap);
    }
    wchar_t wmethod[16], wpath[1024], whdrs[4096];
    utf8_to_wide(method, wmethod, COUNT(wmethod));
    utf8_to_wide(path, wpath, COUNT(wpath));
    utf8_to_wide(headers, whdrs, COUNT(whdrs));
    DWORD blen = body ? (DWORD)strlen(body) : 0;
    u32 status = 0;
    HINTERNET session = WinHttpOpen(L"rekodr", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, 0, 0, 0);
    HINTERNET conn = session ? WinHttpConnect(session, host, INTERNET_DEFAULT_HTTPS_PORT, 0) : 0;
    HINTERNET req = conn ? WinHttpOpenRequest(conn, wmethod, wpath, 0, 0, 0, WINHTTP_FLAG_SECURE) : 0;
    if (req) {
        WinHttpSetTimeouts(req, 15000, 15000, 30000, 60000);
        DWORD code = 0, len = sizeof code;
        if (WinHttpSendRequest(req, whdrs, (DWORD)-1L, (void *)body, blen, blen, 0) &&
            WinHttpReceiveResponse(req, 0) &&
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, 0, &code, &len, 0))
            status = code;
        i32 have = 0;
        while (status && cap) {
            char chunk[4096];
            DWORD got = 0;
            if (!WinHttpReadData(req, chunk, sizeof chunk, &got) || !got) break;
            i32 take = (i32)got < cap - 1 - have ? (i32)got : cap - 1 - have;
            memcpy(resp + have, chunk, take);
            have += take;
            resp[have] = 0;
        }
        if (!status) log_line("r2: %s %ls%s: no answer (error %d)", method, host, path, (int)GetLastError());
    }
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (session) WinHttpCloseHandle(session);
    SecureZeroMemory(whdrs, sizeof whdrs);
    return status;
}

// A request to Cloudflare's API with a token: `path` after /client/v4, `body` JSON or null.
static u32 r2_cf(const char *method, const char *path, const char *bearer, const char *body, char *resp, i32 cap,
                 const char *more = 0)
{
    char full[512], hdrs[2300];
    snprintf(full, sizeof full, "/client/v4%s", path);
    snprintf(hdrs, sizeof hdrs, "Authorization: Bearer %s%s%s%s", bearer,
             body ? "\r\nContent-Type: application/json" : "", more ? "\r\n" : "", more ? more : "");
    u32 s = r2_https(L"api.cloudflare.com", method, full, hdrs, body, resp, cap);
    SecureZeroMemory(hdrs, sizeof hdrs);
    if (!r2_ok(s)) DEV_LOG("r2: %s %s: %u", method, path, s);
    return s;
}

// Gives the account's workers.dev subdomain `name`: makes it, or moves the one it has, with every Worker on it. A move
// needs allow-rename (as wrangler sends it); without it Cloudflare answers 409.
static u32 r2_subdomain_put(const char *account, const char *bearer, const char *name, char *resp, i32 cap)
{
    char path[160], body[128];
    snprintf(path, sizeof path, "/accounts/%s/workers/subdomain", account);
    snprintf(body, sizeof body, "{\"subdomain\":\"%s\"}", name);
    return r2_cf("PUT", path, bearer, body, resp, cap, "allow-rename: 1");
}

// A form post to the sign-in's /oauth2/<what>.
static u32 r2_oauth_post(const char *what, const char *form, char *resp, i32 cap)
{
    char path[64];
    snprintf(path, sizeof path, "/oauth2/%s", what);
    return r2_https(CF_DASH_HOST, "POST", path, "Content-Type: application/x-www-form-urlencoded", form, resp, cap);
}

// ---------------------------------------------------------------------------------------------------------------
// The clip pages' Worker on the player's account, "rekodr" at https://rekodr.<their subdomain>.workers.dev

static const char R2_WORKER_DATE[] = "2026-11-01"; // its compatibility date
static const char R2_WORKER_TAG[] = "v1";          // its migration tag once its Durable Object class is made
enum { R2_WORKER_RES = 72 };                       // clips/worker.js in the exe (rekodr.rc)

// One module of the Worker: its name, its type and its code.
struct R2WorkerPart {
    const char *name, *type, *data;
    i32 len;
};

// The Worker's settings for an upload: its main module, the bucket bound as BUCKET, the account and bucket names,
// with `count` its day count (the Durable Object class DayCount) as COUNT, and with `keys` the bucket's S3 keys
// (c.access, c.secret) as secrets; without, the secrets on it stay. With `count` and `migrate`, the upload makes
// DayCount's class (R2_WORKER_TAG), which a Worker that has it mustn't get again. Returns the length, 0 if it didn't
// fit.
static i32 r2_worker_meta(const R2Conf &c, const char *main, bool keys, bool count, bool migrate, char *out, i32 cap)
{
    i32 n = snprintf(out, cap,
                     "{\"main_module\":\"%s\",\"compatibility_date\":\"%s\",\"bindings\":["
                     "{\"type\":\"r2_bucket\",\"name\":\"BUCKET\",\"bucket_name\":\"%s\"},"
                     "{\"type\":\"plain_text\",\"name\":\"ACCOUNT\",\"text\":\"%s\"},"
                     "{\"type\":\"plain_text\",\"name\":\"BUCKET_NAME\",\"text\":\"%s\"}%s",
                     main, R2_WORKER_DATE, c.bucket, c.account, c.bucket,
                     count ? ",{\"type\":\"durable_object_namespace\",\"name\":\"COUNT\","
                             "\"class_name\":\"DayCount\"}" : "");
    if (n > 0 && n < cap) {
        if (keys)
            n += snprintf(out + n, cap - n, ",{\"type\":\"secret_text\",\"name\":\"S3_ID\",\"text\":\"%s\"},"
                          "{\"type\":\"secret_text\",\"name\":\"S3_SECRET\",\"text\":\"%s\"}]", c.access, c.secret);
        else n += snprintf(out + n, cap - n, "],\"keep_bindings\":[\"secret_text\"]");
    }
    if (n > 0 && n < cap && count && migrate)
        n += snprintf(out + n, cap - n, ",\"migrations\":{\"new_tag\":\"%s\",\"new_sqlite_classes\":[\"DayCount\"]}",
                      R2_WORKER_TAG);
    if (n > 0 && n < cap) n += snprintf(out + n, cap - n, "}");
    return n > 0 && n < cap ? n : 0;
}

// The Worker's migration tag in the account's Worker list: true with `tag` ("" for none) when the list has it, false
// when it doesn't.
static bool r2_parse_worker_tag(const char *resp, char *tag, i32 cap)
{
    i64 len = (i64)strlen(resp);
    char path[64], id[128];
    tag[0] = 0;
    for (i32 i = 0; i < 100000; i++) {
        snprintf(path, sizeof path, "result[%d].id", i);
        if (!json_path(resp, len, path, id, sizeof id)) return false;
        if (strcmp(id, R2_WORKER_NAME)) continue;
        snprintf(path, sizeof path, "result[%d].migration_tag", i);
        if (!json_path(resp, len, path, tag, cap)) tag[0] = 0;
        return true;
    }
    return false;
}

// Whether an upload must make DayCount's class: 1 yes (no Worker yet, or one without it), 0 no, -1 the list
// couldn't be read.
static i32 r2_worker_migrate(const R2Conf &c, const char *token)
{
    i32 cap = 1 << 20;
    char *resp = (char *)malloc((size_t)cap), path[160], tag[64];
    if (!resp) return -1;
    snprintf(path, sizeof path, "/accounts/%s/workers/scripts", c.account);
    u32 s = r2_cf("GET", path, token, 0, resp, cap);
    i32 out = !r2_ok(s) ? -1 : r2_parse_worker_tag(resp, tag, sizeof tag) && !strcmp(tag, R2_WORKER_TAG) ? 0 : 1;
    free(resp);
    return out;
}

// Uploads `parts` (the first is the main module) as the Worker. Returns the HTTP status; `resp` holds the answer.
// Whether the account's subscriptions (/subscriptions) include a paid Workers plan: a rate plan named "workers..."
// that isn't a free one.
static bool r2_parse_workers_paid(const char *resp)
{
    i64 len = (i64)strlen(resp);
    char path[64], id[96];
    for (i32 i = 0; i < 1000; i++) {
        snprintf(path, sizeof path, "result[%d].rate_plan.id", i);
        if (!json_path(resp, len, path, id, sizeof id)) break;
        if (!strncmp(id, "workers", 7) && !strstr(id, "free")) return true;
    }
    return false;
}

// The account's Workers plan from its subscriptions: 1 Workers Paid (r2_parse_workers_paid), 0 the free plan, -1
// they couldn't be read.
static i32 r2_workers_plan(const R2Conf &c, const char *token)
{
    i32 cap = 1 << 18;
    char *resp = (char *)malloc((size_t)cap), path[160], msg[200] = "";
    if (!resp) return -1;
    snprintf(path, sizeof path, "/accounts/%s/subscriptions", c.account);
    u32 s = r2_cf("GET", path, token, 0, resp, cap);
    i32 out = r2_ok(s) ? (r2_parse_workers_paid(resp) ? 1 : 0) : -1;
    if (out < 0) {
        if (s) r2_cf_error(resp, msg, sizeof msg);
        log_line("r2: couldn't read the account's subscriptions (%u): %s", s, msg);
    }
    free(resp);
    return out;
}

// <config_dir>\count.txt: "<account>/<bucket>\t1\n" when the Worker deployed there has its day count, "...\t0\n"
// when it went up without.
static void r2_count_line(const R2Conf &c, bool count, char *out, i32 cap)
{
    snprintf(out, cap, "%s/%s\t%d\n", c.account, c.bucket, count ? 1 : 0);
}
static void r2_count_mark(const R2Conf &c, bool count)
{
    char line[160];
    r2_count_line(c, count, line, sizeof line);
    if (!write_whole_file(path_join(g_app.paths.config_dir, L"count.txt").s, line))
        log_line("r2: couldn't write count.txt");
}

// Whether the Worker deployed to `c`'s bucket has its day count: 1 yes, 0 no, -1 not noted.
static i32 r2_count_deployed(const R2Conf &c)
{
    char line[160];
    Path file = path_join(g_app.paths.config_dir, L"count.txt");
    r2_count_line(c, true, line, sizeof line);
    if (r2_file_holds(file, line)) return 1;
    r2_count_line(c, false, line, sizeof line);
    return r2_file_holds(file, line) ? 0 : -1;
}

static u32 r2_worker_put(const R2Conf &c, const char *token, const R2WorkerPart *parts, i32 n, bool keys,
                         bool count, bool migrate, char *resp, i32 cap)
{
    resp[0] = 0;
    if (n < 1) return 0;
    i64 size = 2048;
    for (i32 i = 0; i < n; i++) size += parts[i].len + 256;
    char *body = (char *)malloc((size_t)size);
    if (!body) return 0;
    char boundary[40] = "rekodr-", meta[1024], path[160], hdrs[2300];
    r2_random(boundary + 7, 24);
    if (!r2_worker_meta(c, parts[0].name, keys, count, migrate, meta, sizeof meta)) {
        free(body);
        return 0;
    }
    i64 k = snprintf(body, (size_t)size, "--%s\r\nContent-Disposition: form-data; name=\"metadata\"\r\n"
                     "Content-Type: application/json\r\n\r\n%s\r\n", boundary, meta);
    SecureZeroMemory(meta, sizeof meta);
    for (i32 i = 0; i < n; i++) {
        k += snprintf(body + k, (size_t)(size - k), "--%s\r\nContent-Disposition: form-data; name=\"%s\"; "
                      "filename=\"%s\"\r\nContent-Type: %s\r\n\r\n", boundary, parts[i].name, parts[i].name, parts[i].type);
        memcpy(body + k, parts[i].data, parts[i].len);
        k += parts[i].len;
        k += snprintf(body + k, (size_t)(size - k), "\r\n");
    }
    snprintf(body + k, (size_t)(size - k), "--%s--\r\n", boundary);
    snprintf(path, sizeof path, "/client/v4/accounts/%s/workers/scripts/%s", c.account, R2_WORKER_NAME);
    snprintf(hdrs, sizeof hdrs, "Authorization: Bearer %s\r\nContent-Type: multipart/form-data; boundary=%s", token,
             boundary);
    u32 s = r2_https(L"api.cloudflare.com", "PUT", path, hdrs, body, resp, cap);
    SecureZeroMemory(hdrs, sizeof hdrs);
    SecureZeroMemory(body, (size_t)size);
    free(body);
    return s;
}

// Deploys `parts` (the first is the main module, "worker.js") as the player's Worker with the bucket's token
// (r2_token_get) and the settings in `c` (r2_conf). With `keys`, the bucket's S3 keys go to it as secrets; without,
// the ones it has stay. The code can be any build of clips/worker.js: the app's own (r2_worker_bundled) or another;
// it must export DayCount. The day count is bound only on Workers' free plan (r2_workers_plan): there, going past its
// free requests costs nothing, where on Workers Paid each count would be a billed request; a plan that can't be read
// counts as paid. The upload makes DayCount's class when the Worker doesn't have it (r2_worker_migrate); when the
// account's Worker list couldn't be read, the other guess is tried after a refusal. Which way it went is noted
// (r2_count_deployed). False with `why` when Cloudflare didn't take it. Blocking: any thread but the UI's; it takes
// no lock.
static bool r2_worker_deploy(const R2Conf &c, const char *token, const R2WorkerPart *parts, i32 n, bool keys, char *why,
                             i32 why_cap)
{
    static thread_local char resp[16384];
    bool count = r2_workers_plan(c, token) == 0;
    i32 migrate = count ? r2_worker_migrate(c, token) : 0;
    u32 s = r2_worker_put(c, token, parts, n, keys, count, migrate != 0, resp, sizeof resp);
    if (migrate < 0 && s >= 400 && s < 500 && s != 401 && s != 403)
        s = r2_worker_put(c, token, parts, n, keys, count, false, resp, sizeof resp);
    why[0] = 0;
    if (r2_ok(s)) {
        r2_count_mark(c, count);
        if (!count) log_line("r2: the Worker went up without its day count: the account isn't on Workers' free plan");
        return true;
    }
    char msg[200] = "";
    if (s) r2_cf_error(resp, msg, sizeof msg);
    if (!s) snprintf(why, why_cap, "Couldn't reach Cloudflare");
    else snprintf(why, why_cap, "Cloudflare answered %u%s%s", s, msg[0] ? ": " : "", msg);
    log_line("r2: the Worker didn't deploy: %s", why);
    return false;
}

// The app's own Worker: clips/worker.js from the exe and the player (r2_player_js). False if either is missing.
static bool r2_worker_bundled(R2WorkerPart out[2])
{
    static SRWLOCK lock = SRWLOCK_INIT;
    static const char *js;
    static char *player;
    static i32 jn, pn;
    AcquireSRWLockExclusive(&lock);
    if (!js) {
        HRSRC res = FindResourceW(0, MAKEINTRESOURCEW(R2_WORKER_RES), MAKEINTRESOURCEW(10)); // RT_RCDATA
        HGLOBAL mem = res ? LoadResource(0, res) : 0;
        js = mem ? (const char *)LockResource(mem) : 0;
        jn = js ? (i32)SizeofResource(0, res) : 0;
    }
    if (!player && (player = (char *)malloc(R2_PLAYER_CAP)) != 0 && (pn = r2_player_js(player, R2_PLAYER_CAP)) <= 0) {
        free(player);
        player = 0;
    }
    bool ok = js && jn > 0 && player;
    ReleaseSRWLockExclusive(&lock);
    if (!ok) return false;
    out[0] = {"worker.js", "application/javascript+module", js, jn};
    out[1] = {"player.txt", "text/plain", player, pn};
    return true;
}

// The line <config_dir>\worker.txt keeps for the Worker deployed to `c`'s bucket: "<account>/<bucket>\t<SHA-256 of
// the parts' SHA-256s>\n". False if hashing failed.
static bool r2_worker_line(const R2Conf &c, const R2WorkerPart *parts, i32 n, char *out, i32 cap)
{
    u8 all[32 * 8], h[32];
    if (n < 1 || n > 8) return false;
    for (i32 i = 0; i < n; i++)
        if (!r2_sha256(parts[i].data, parts[i].len, all + 32 * i)) return false;
    if (!r2_sha256(all, 32 * n, h)) return false;
    char hex[65];
    r2_hex(h, 32, hex);
    snprintf(out, cap, "%s/%s\t%s\n", c.account, c.bucket, hex);
    return true;
}

// Notes `parts` as the code deployed to `c`'s Worker, so the app's own isn't put back over it at start
// (r2_run_worker) while it's the same.
static void r2_worker_mark(const R2Conf &c, const R2WorkerPart *parts, i32 n)
{
    if (g_r2_stub) return;
    char line[256];
    Path file = path_join(g_app.paths.config_dir, L"worker.txt");
    if (!r2_worker_line(c, parts, n, line, sizeof line) || !write_whole_file(file.s, line))
        log_line("r2: couldn't write worker.txt");
}

// ---------------------------------------------------------------------------------------------------------------
// Setup, sign-in and usage (worker thread)

static bool r2_queue(const R2Task &t);
static R2Status r2_status();

static void r2_set_status(R2SetupState state, const char *fmt, ...)
{
    char text[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    AcquireSRWLockExclusive(&g_r2.lock);
    bool dropped = g_r2.address.dropped && state == R2_SETUP_BUSY; // the page is back as it was (r2_address_drop)
    if (dropped) {
        ReleaseSRWLockExclusive(&g_r2.lock);
        DEV_LOG("r2: setup (cancelled): %s", text);
        return;
    }
    g_r2.status.state = state;
    str_set(g_r2.status.text, text);
    g_r2.status.fix[0] = 0;
    g_r2.status.r2_on = g_r2.status.r2_on && state == R2_SETUP_BUSY;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (state == R2_SETUP_FAILED || state == R2_SETUP_NO_TOKEN_SCOPE) log_line("r2: setup: %s", text);
    else DEV_LOG("r2: setup: %s", text);
    if (state == R2_SETUP_OK) r2_found_again();
    r2_post(R2_EV_STATUS, state);
}

static void r2_set_who(const char *who, const char *account = 0)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    str_set(g_r2.status.who, who);
    if (account) str_set(g_r2.status.account, account);
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// Uploads a small file, fetches it through the Worker the way a link would (r2_make_url), deletes it. A Worker or
// token just made can take a while to answer, so with `fresh` a refusal is tried again for a while.
// Whether the Worker's address is still starting up (r2_warm_later), kept for the next start as page-starting.txt in
// the config folder. Off ends the checks.
static void r2_warm_mark(bool on)
{
    if (g_r2_stub) return;
    Path file = path_join(g_app.paths.config_dir, L"page-starting.txt");
    if (on) {
        write_whole_file(file.s, "");
        return;
    }
    DeleteFileW(file.s);
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.warm.next_us = g_r2.warm.until_us = 0;
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// The probe's upload worked but the Worker's address didn't answer at all: a new workers.dev address can take minutes
// before its name resolves, and Windows keeps a failed lookup for a while. Not a failure: the status says the page is
// starting up and the probe runs again later (r2_warm_poll), 15 s after the first time, each wait twice the last up
// to 5 minutes, for 30 minutes; then again when Options opens or Rekodr starts.
static void r2_warm_later()
{
    r2_set_status(R2_SETUP_STARTING, "Starting up your clip page...");
    i64 now = now_us();
    AcquireSRWLockExclusive(&g_r2.lock);
    if (!g_r2.warm.until_us) {
        g_r2.warm.until_us = now + 30ll * 60 * 1000000;
        g_r2.warm.wait_s = 15;
    } else g_r2.warm.wait_s = g_r2.warm.wait_s * 2 > 300 ? 300 : g_r2.warm.wait_s * 2;
    g_r2.warm.next_us = now < g_r2.warm.until_us ? now + g_r2.warm.wait_s * 1000000ll : 0;
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_warm_mark(true);
}

static void r2_run_probe(const R2Conf &c, bool fresh)
{
    bool silent = false; // the Worker's address gave no answer at all
    char key[17], body[64], resp[2048], why[256];
    r2_random(key, 16);
    snprintf(body, sizeof body, "rekodr %s", key);
    char name[64];
    snprintf(name, sizeof name, "rekodr/test-%s.txt", key);
    u32 status = 0;
    for (i32 tries = fresh ? 10 : 1; tries > 0 && !g_r2.stop; tries--) {
        status = r2_send(c, "PUT", name, "", R2Body{body, 0, 0, (i64)strlen(body)}, "text/plain", resp, sizeof resp);
        if (status != 401 && status != 403) break;
        if (tries > 1) Sleep(3000);
    }
    if (!r2_ok(status)) {
        r2_why(status, resp, c, why, sizeof why);
        r2_set_status(R2_SETUP_FAILED, "%s", why);
        return;
    }
    // Fetched through the Worker, the way a viewer would
    char url[512], fail[256] = "";
    r2_make_url(c.public_url, name, 1, url, sizeof url);
    wchar_t wurl[512], whost[256] = {}, wpath[512] = {};
    utf8_to_wide(url, wurl, COUNT(wurl));
    URL_COMPONENTSW parts = {};
    parts.dwStructSize = sizeof parts;
    parts.lpszHostName = whost;
    parts.dwHostNameLength = COUNT(whost);
    parts.lpszUrlPath = wpath;
    parts.dwUrlPathLength = COUNT(wpath);
    if (!starts_with(c.public_url, "https://") || !WinHttpCrackUrl(wurl, 0, 0, &parts)) {
        snprintf(fail, sizeof fail, "The Worker's address should start with https://");
    } else {
        // A new Worker or workers.dev address can take a while to answer
        for (i32 tries = fresh ? 10 : 1; tries > 0 && !g_r2.stop; tries--) {
            char *got = 0;
            u32 answer = http_get(whost, wpath, L"", 0, &got, 0);
            bool same = answer == 200 && got && !strcmp(got, body);
            free(got);
            if (same) { fail[0] = 0; break; }
            silent = !answer;
            snprintf(fail, sizeof fail, "Uploaded, but the Worker at %ls answered %u", whost, answer);
            if (tries > 1) Sleep(3000);
        }
    }
    bool deleted = r2_delete_object(c, name);
    if (fail[0] && silent) r2_warm_later();
    else if (fail[0]) r2_set_status(R2_SETUP_FAILED, "%s", fail);
    else if (!deleted) r2_set_status(R2_SETUP_FAILED, "Works, but the token can't delete from %s", c.bucket);
    else r2_set_status(R2_SETUP_OK, "Works: bucket %s, played from %ls", c.bucket, whost);
    if (!fail[0] || !silent) r2_warm_mark(false);
}

// A failed API answer, for the player.
static void r2_cf_fail(u32 status, const char *resp, const char *what)
{
    char msg[200];
    i32 code = r2_cf_error(resp, msg, sizeof msg);
    if (!status) r2_set_status(R2_SETUP_FAILED, "Couldn't reach Cloudflare");
    else if (code == CF_R2_OFF) {
        r2_set_status(R2_SETUP_R2_OFF, "R2 isn't activated on your account yet");
    } else if (status == 401 || status == 403)
        r2_set_status(R2_SETUP_FAILED, "Cloudflare didn't allow %s%s%s", what, msg[0] ? ": " : "", msg);
    else r2_set_status(R2_SETUP_FAILED, "Couldn't %s: %s", what, msg[0] ? msg : "Cloudflare said no");
}

static void r2_oauth_keep(const R2OAuth &o)
{
    str_set(g_r2.access, o.access);
    g_r2.access_until_us = now_us() + (o.expires_in > 0 ? o.expires_in : 3600) * 1000000;
    if (o.refresh[0]) r2_token_store(o.refresh, true); // they're used once: keep each new one at once
}

static bool r2_oauth_refresh(const char *refresh, R2OAuth *o)
{
    static char form[2048], enc[1536], resp[16384];
    r2_uri_encode(refresh, enc, sizeof enc);
    snprintf(form, sizeof form, "grant_type=refresh_token&refresh_token=%s&client_id=%s", enc, CF_OAUTH_CLIENT_ID);
    u32 s = r2_oauth_post("token", form, resp, sizeof resp);
    bool ok = r2_parse_oauth(resp, o) && r2_ok(s);
    SecureZeroMemory(form, sizeof form);
    SecureZeroMemory(enc, sizeof enc);
    SecureZeroMemory(resp, sizeof resp);
    if (!ok) log_line("r2: couldn't refresh the sign-in (%u %s)", s, o->error);
    return ok;
}

// The sign-in's access token, refreshed when it's about to run out. False when there's no sign-in or Cloudflare
// ended it (then the sign-in is forgotten).
static bool r2_oauth_access(char *out, i32 cap)
{
    out[0] = 0;
    if (!g_r2.access[0] || now_us() > g_r2.access_until_us - 60ll * 1000000) {
        char refresh[1024];
        if (!r2_token_get(refresh, sizeof refresh, true)) return false;
        static R2OAuth o;
        bool ok = r2_oauth_refresh(refresh, &o);
        if (ok) r2_oauth_keep(o);
        else if (!strcmp(o.error, "invalid_grant")) r2_token_store("", true);
        SecureZeroMemory(refresh, sizeof refresh);
        SecureZeroMemory(&o, sizeof o);
        if (!ok) return false;
    }
    snprintf(out, cap, "%s", g_r2.access);
    return true;
}

// How many Workers in a /workers/scripts list aren't Rekodr's.
static i32 r2_parse_other_workers(const char *resp)
{
    i64 len = (i64)strlen(resp);
    char path[64], id[128];
    i32 n = 0;
    for (i32 i = 0; i < 100000; i++) {
        snprintf(path, sizeof path, "result[%d].id", i);
        if (!json_path(resp, len, path, id, sizeof id)) break;
        if (strcmp(id, R2_WORKER_NAME)) n++;
    }
    return n;
}

// Whether `s` can be a workers.dev subdomain: 1 to 63 lower-case letters, digits and dashes, no dash at either end.
static bool r2_subdomain_valid(const char *s)
{
    i32 n = (i32)strlen(s);
    if (n < 1 || n > 63 || s[0] == '-' || s[n - 1] == '-') return false;
    for (i32 i = 0; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-')) return false;
    return true;
}

// A workers.dev subdomain for an account that has none: 10 lower-case letters and digits, a letter first and a digit
// last.
static void r2_new_subdomain(char out[11])
{
    r2_random(out, 10);
    for (i32 i = 0; i < 10; i++) out[i] = (char)tolower((u8)out[i]);
    if (out[0] >= '0' && out[0] <= '9') out[0] = (char)('a' + (out[0] - '0'));
    out[9] = (char)('0' + (u8)out[9] % 10);
}

// The subdomain in a links' address "https://rekodr.<name>.workers.dev", "" for another address.
static const char *r2_link_name(const char *url)
{
    static char sub[64];
    char head[32];
    snprintf(head, sizeof head, "https://%s.", R2_WORKER_NAME);
    const char *end = strstr(url, ".workers.dev");
    i32 n = (i32)strlen(head);
    sub[0] = 0;
    if (starts_with(url, head) && end && end - url > n && !end[12])
        snprintf(sub, sizeof sub, "%.*s", (i32)(end - url - n), url + n);
    return sub;
}

// Whether `s` is a name r2_new_subdomain made up, not one the player picked: 10 lower-case letters and digits, a
// letter first, with a digit somewhere.
static bool r2_subdomain_random(const char *s)
{
    if (strlen(s) != 10 || s[0] < 'a' || s[0] > 'z') return false;
    bool digit = false;
    for (i32 i = 1; i < 10; i++) {
        if (s[i] >= '0' && s[i] <= '9') digit = true;
        else if (s[i] < 'a' || s[i] > 'z') return false;
    }
    return digit;
}

// Whether workers.dev `name` is free: an account's name has its DNS name, so one that doesn't exist is free (Cloudflare
// has no API to ask). 1 free, 0 taken, -1 couldn't tell. Names Cloudflare keeps back also have none: renaming says so.
static i32 r2_name_free(const char *name)
{
    if (is_test_copy()) { // looks nothing up: a plain word is taken, a name with a digit or a dash is free
        Sleep(600);
        return strpbrk(name, "0123456789-") ? 1 : 0;
    }
    char host[96];
    snprintf(host, sizeof host, "%s.workers.dev", name);
    PDNS_RECORDA rec = 0;
    DNS_STATUS s = DnsQuery_A(host, DNS_TYPE_A, DNS_QUERY_BYPASS_CACHE, 0, (PDNS_RECORD *)&rec, 0);
    if (rec) DnsRecordListFree((PDNS_RECORD)rec, DnsFreeRecordList);
    if (s == DNS_ERROR_RCODE_NAME_ERROR) return 1;
    if (s == 0 || s == DNS_INFO_NO_RECORDS) return 0;
    return -1;
}

// Names like `name` to try when it's taken, n at most, each a valid subdomain: name-clips, nameclips, name-gg,
// name-tv, name-plays, then name-<2 and 3 digits>. Returns how many.
static i32 r2_name_ideas(const char *name, char out[][64], i32 n, u32 seed)
{
    static const char *const ends[] = {"-clips", "clips", "-gg", "-tv", "-plays"};
    i32 k = 0;
    char d[2][8];
    snprintf(d[0], sizeof d[0], "-%02u", seed % 100);
    snprintf(d[1], sizeof d[1], "-%03u", (seed / 100) % 1000);
    const char *all[] = {ends[0], ends[1], ends[2], ends[3], ends[4], d[0], d[1]};
    for (const char *e : all) {
        if (k >= n) break;
        if (strlen(name) + strlen(e) > 63) continue;
        snprintf(out[k], 64, "%s%s", name, e);
        if (r2_subdomain_valid(out[k])) k++;
    }
    return k;
}

// The address window's check of the typed name, on its own thread so typing stays smooth: the newest name asked
// (r2_name_ask) is looked up, and when it's taken up to 5 free names like it (r2_name_ideas, each looked up too).
enum R2NameState : u8 { R2_NAME_NONE, R2_NAME_CHECKING, R2_NAME_FREE, R2_NAME_TAKEN, R2_NAME_UNKNOWN };
struct R2NameCheck {
    char        name[64];  // the name this is about
    R2NameState state;
    char        ideas[5][64]; // TAKEN: free names like it
    i32         idea_count;
    i64         at_us; // when it was found
};
static struct {
    SRWLOCK     lock;
    HANDLE      wake;
    char        asked[64]; // the newest name to look up, "" none
    R2NameCheck got;
} g_r2_name = {SRWLOCK_INIT};

static DWORD WINAPI r2_name_thread(void *)
{
    for (;;) {
        WaitForSingleObject(g_r2_name.wake, INFINITE);
        char name[64];
        AcquireSRWLockShared(&g_r2_name.lock);
        str_set(name, g_r2_name.asked);
        ReleaseSRWLockShared(&g_r2_name.lock);
        if (!name[0]) continue;
        R2NameCheck c = {};
        str_set(c.name, name);
        i32 f = r2_name_free(name);
        c.state = f > 0 ? R2_NAME_FREE : f == 0 ? R2_NAME_TAKEN : R2_NAME_UNKNOWN;
        c.at_us = now_us();
        if (f == 0) {
            char ideas[7][64];
            i32 n = r2_name_ideas(name, ideas, 7, (u32)GetTickCount());
            for (i32 i = 0; i < n && c.idea_count < 5; i++) {
                AcquireSRWLockShared(&g_r2_name.lock);
                bool still = !strcmp(g_r2_name.asked, name);
                ReleaseSRWLockShared(&g_r2_name.lock);
                if (!still) break;
                if (r2_name_free(ideas[i]) > 0) str_set(c.ideas[c.idea_count++], ideas[i]);
            }
        }
        AcquireSRWLockExclusive(&g_r2_name.lock);
        if (!strcmp(g_r2_name.asked, name)) g_r2_name.got = c;
        ReleaseSRWLockExclusive(&g_r2_name.lock);
        r2_post(R2_EV_STATUS, 0); // wakes the window
    }
}

// Looks `name` up (r2_name_thread) unless that's the name already looked up or being looked up; "" stops.
static void r2_name_ask(const char *name)
{
    AcquireSRWLockExclusive(&g_r2_name.lock);
    bool same = !strcmp(g_r2_name.asked, name);
    if (!same) {
        str_set(g_r2_name.asked, name);
        g_r2_name.got = {};
        str_set(g_r2_name.got.name, name);
        g_r2_name.got.state = name[0] ? R2_NAME_CHECKING : R2_NAME_NONE;
    }
    if (!g_r2_name.wake) {
        g_r2_name.wake = CreateEventW(0, FALSE, FALSE, 0);
        HANDLE th = CreateThread(0, 0, r2_name_thread, 0, 0, 0);
        if (th) CloseHandle(th);
    }
    ReleaseSRWLockExclusive(&g_r2_name.lock);
    if (!same && name[0]) SetEvent(g_r2_name.wake);
}

// Looks the name asked last up once more: the check couldn't tell (R2_NAME_UNKNOWN).
static void r2_name_again()
{
    AcquireSRWLockExclusive(&g_r2_name.lock);
    char name[64];
    str_set(name, g_r2_name.asked);
    g_r2_name.asked[0] = 0;
    ReleaseSRWLockExclusive(&g_r2_name.lock);
    r2_name_ask(name);
}

// A test copy only, for screenshots: the check says `state` about `name` (TAKEN with free names like it) without
// looking it up; any other name typed is looked up as usual.
static char g_r2_name_fake[64];
static void r2_name_fake(const char *name, R2NameState state)
{
    AcquireSRWLockExclusive(&g_r2_name.lock);
    g_r2_name.got = {};
    str_set(g_r2_name.got.name, name);
    g_r2_name.got.state = state;
    if (state == R2_NAME_TAKEN) g_r2_name.got.idea_count = r2_name_ideas(name, g_r2_name.got.ideas, 4, 2742);
    ReleaseSRWLockExclusive(&g_r2_name.lock);
    str_set(g_r2_name_fake, name);
}
static bool r2_name_faked(const char *name) { return g_r2_name_fake[0] && !strcmp(g_r2_name_fake, name); }

// What the check found about `name`: NONE when it hasn't been asked about.
static R2NameCheck r2_name_check(const char *name)
{
    AcquireSRWLockShared(&g_r2_name.lock);
    R2NameCheck c = g_r2_name.got;
    ReleaseSRWLockShared(&g_r2_name.lock);
    if (strcmp(c.name, name)) c = {};
    return c;
}

// The Worker step failed: the status says why, and the quiet check sets up once more (r2_quiet_check). Without the
// account's workers.dev address it says to open Workers in the dashboard, which makes one, and links there.
static void r2_worker_failed(const R2Conf &c, bool no_subdomain, const char *fmt, ...)
{
    char text[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (no_subdomain)
        r2_set_status(R2_SETUP_FAILED, "Open Workers in Cloudflare once to make your workers.dev address");
    else r2_set_status(R2_SETUP_FAILED, "%s", text);
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.retry = true;
    if (no_subdomain)
        snprintf(g_r2.status.fix, sizeof g_r2.status.fix, "https://dash.cloudflare.com/%s/workers-and-pages",
                 c.account);
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (no_subdomain) log_line("r2: no workers.dev address: %s", text);
}

// Whether Cloudflare's answer is about the account having no workers.dev subdomain.
static bool r2_names_subdomain(const char *text)
{
    char low[400];
    i32 i = 0;
    for (; text[i] && i < (i32)sizeof low - 1; i++) low[i] = (char)tolower((u8)text[i]);
    low[i] = 0;
    return strstr(low, "subdomain") != 0;
}

static bool r2_address_why(u32 status, const char *resp, char *out, i32 cap);

// The name picked in setup's name window, refused: the setup carries on under the account's own name, and the name
// window asks again, as Options' Change link name with that name in it and why it couldn't be used, wherever it
// shows next; a toast says so too.
static void r2_pick_refused(u32 status, const char *resp, const char *want, const char *sub)
{
    log_line("r2: the name picked for the workers.dev subdomain was refused (%u)", status);
    AcquireSRWLockExclusive(&g_r2.lock);
    R2Address &a = g_r2.address;
    a.retry = r2_address_why(status, resp, a.why, sizeof a.why);
    a.state = R2_ADDR_FAILED;
    a.ask = a.change = true;
    a.pick = false;
    str_set(a.want, want);
    if (sub[0]) str_set(a.sub, sub);
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_post(R2_EV_QUIET, R2_QUIET_NAME_REFUSED);
}

// Gives the account its workers.dev subdomain when it has none, then puts the app's own Worker on it with the bucket's
// keys and turns on the Worker's address: Cloudflare takes no Worker on an account without a subdomain. Sets
// c->public_url; false once the status says what went wrong. A key made a moment ago can take a few seconds before
// Cloudflare takes it (`fresh`): it gets a few tries, each wait twice the last.
static bool r2_worker_setup(R2Conf *c, const char *token, bool fresh)
{
    static char resp[16384];
    char path[256], why[300] = "";
    R2WorkerPart parts[2];
    r2_set_status(R2_SETUP_BUSY, "Putting up the clip pages' Worker...");
    if (!r2_worker_bundled(parts)) {
        r2_set_status(R2_SETUP_FAILED, APP_NAME " is missing the clip pages' Worker: reinstall it");
        return false;
    }
    // While setup's name window is up, the name it picks is waited for, up to 15 minutes
    char want[64] = "";
    for (i64 until = now_us() + 15ll * 60 * 1000000; !g_r2.stop && now_us() < until; Sleep(250)) {
        AcquireSRWLockShared(&g_r2.lock);
        bool asking = g_r2.address.ask && g_r2.address.pick && !g_r2.address.want[0] && g_app.ui.setup_open;
        str_set(want, g_r2.address.want);
        ReleaseSRWLockShared(&g_r2.lock);
        if (!asking) break;
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.address.want[0] = 0;
    g_r2.address.pick = false;
    bool dropped = g_r2.address.dropped;
    g_r2.address.dropped = false;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (dropped) {
        log_line("r2: setup stopped: its name window was cancelled");
        r2_set_status(R2_SETUP_IDLE, "");
        return false;
    }
    const i32 TRIES = fresh ? 4 : 1;
    char sub[64] = "";
    snprintf(path, sizeof path, "/accounts/%s/workers/subdomain", c->account);
    u32 s = 0;
    for (i32 i = 0, wait = 2000; i < TRIES && !g_r2.stop; i++, wait *= 2) {
        if (i) Sleep((DWORD)wait);
        s = r2_cf("GET", path, token, 0, resp, sizeof resp);
        if (s != 401 && s != 403) break;
    }
    bool have = r2_ok(s) && json_path(resp, (i64)strlen(resp), "result.subdomain", sub, sizeof sub) && sub[0];
    if (have && want[0] && strcmp(want, sub)) { // the account's name, renamed to the one picked
        char got[64] = "";
        u32 r = r2_subdomain_put(c->account, token, want, resp, sizeof resp);
        if (r2_ok(r) && json_path(resp, (i64)strlen(resp), "result.subdomain", got, sizeof got) && got[0]) {
            str_set(sub, got);
            log_line("r2: renamed the workers.dev subdomain to the name picked");
        } else r2_pick_refused(r, resp, want, sub);
    }
    if (!have) {
        bool none = r2_ok(s) || s == 404; // Cloudflare said there's none, rather than refusing to say
        char name[64];
        if (want[0]) {
            s = r2_subdomain_put(c->account, token, want, resp, sizeof resp);
            if (!r2_ok(s) || !json_path(resp, (i64)strlen(resp), "result.subdomain", sub, sizeof sub) || !sub[0]) {
                r2_pick_refused(s, resp, want, "");
                sub[0] = 0;
            }
        }
        if (!sub[0]) {
            r2_new_subdomain(name);
            s = r2_subdomain_put(c->account, token, name, resp, sizeof resp);
        }
        if (!sub[0] &&
            (!r2_ok(s) || !json_path(resp, (i64)strlen(resp), "result.subdomain", sub, sizeof sub) || !sub[0])) {
            char msg[200] = "";
            if (s) r2_cf_error(resp, msg, sizeof msg);
            if (!s) r2_set_status(R2_SETUP_FAILED, "Couldn't reach Cloudflare");
            else r2_worker_failed(*c, none || r2_names_subdomain(msg), "Couldn't make the account's workers.dev "
                                  "address: Cloudflare answered %u%s%s", s, msg[0] ? ": " : "", msg);
            return false;
        }
        log_line("r2: made the workers.dev subdomain");
    }
    bool ok = false;
    for (i32 i = 0, wait = 2000; i < TRIES && !g_r2.stop; i++, wait *= 2) {
        if (i) Sleep((DWORD)wait);
        ok = r2_worker_deploy(*c, token, parts, 2, true, why, sizeof why);
        if (ok || r2_names_subdomain(why) || (!strstr(why, " 401") && !strstr(why, " 403"))) break;
    }
    if (!ok) {
        r2_worker_failed(*c, r2_names_subdomain(why), "Couldn't put up the clip pages' Worker: %s", why);
        return false;
    }
    r2_worker_mark(*c, parts, 2);
    // For the address window: the subdomain, and the account's other Workers it also names
    i32 others = -1, cap = 1 << 20;
    char *list = (char *)malloc((size_t)cap);
    snprintf(path, sizeof path, "/accounts/%s/workers/scripts", c->account);
    if (list && r2_ok(r2_cf("GET", path, token, 0, list, cap))) others = r2_parse_other_workers(list);
    free(list);
    AcquireSRWLockExclusive(&g_r2.lock);
    str_set(g_r2.address.sub, sub);
    g_r2.address.others = others;
    ReleaseSRWLockExclusive(&g_r2.lock);
    snprintf(path, sizeof path, "/accounts/%s/workers/scripts/%s/subdomain", c->account, R2_WORKER_NAME);
    s = r2_cf("POST", path, token, "{\"enabled\":true,\"previews_enabled\":false}", resp, sizeof resp);
    if (!r2_ok(s)) {
        r2_cf_fail(s, resp, "turning on the Worker's address");
        return false;
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.pages = 0; // on now, whatever the day's requests: the next usage read decides
    ReleaseSRWLockExclusive(&g_r2.lock);
    snprintf(c->public_url, sizeof c->public_url, "https://%s.%s.workers.dev", R2_WORKER_NAME, sub);
    return true;
}

// The steps before the probe: the account, the bucket kept private, the bucket's own token and the clip pages'
// Worker. Fills `c` (with its secret) and `token`; false once the status says what went wrong, with `refused` when
// Cloudflare wouldn't make the bucket's token.
static bool r2_setup_steps(const R2Task &t, const char *bearer, R2Conf *c, char *token, i32 token_cap, bool *fresh,
                           bool *refused, bool *made)
{
    static char resp[1 << 18];
    char path[256], body[1024];
    *fresh = *refused = *made = false;
    r2_set_status(R2_SETUP_BUSY, "Checking your account...");
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.retry = false;
    ReleaseSRWLockExclusive(&g_r2.lock);
    u32 s = r2_cf("GET", "/accounts?per_page=50", bearer, 0, resp, sizeof resp);
    char ids[8][40], names[8][128];
    i32 n = r2_ok(s) ? r2_parse_accounts(resp, ids, names, 8) : 0;
    if (!n) {
        if (r2_ok(s)) r2_set_status(R2_SETUP_FAILED, "The sign-in can't see any Cloudflare account");
        else r2_cf_fail(s, resp, "the sign-in");
        return false;
    }
    i32 pick = 0; // the account set up before, else the first
    for (i32 i = 0; i < n; i++)
        if (!strcmp(ids[i], t.conf.account)) pick = i;
    if (n > 1) log_line("r2: the sign-in reaches %d accounts; using %s", n, names[pick]);
    str_set(c->account, ids[pick]);
    r2_set_who(names[pick], ids[pick]);

    str_set(c->bucket, t.conf.bucket);
    if (!r2_bucket_name_ok(c->bucket)) {
        r2_set_status(R2_SETUP_FAILED, "%s can't be a bucket name: use 3 to 63 lower-case letters, digits and hyphens",
                      c->bucket);
        return false;
    }
    r2_set_status(R2_SETUP_BUSY, "Finding the bucket %s...", c->bucket);
    snprintf(path, sizeof path, "/accounts/%s/r2/buckets/%s", c->account, c->bucket);
    s = r2_cf("GET", path, bearer, 0, resp, sizeof resp);
    if (r2_ok(s) && r2_names_ia(resp)) {
        r2_set_status(R2_SETUP_FAILED, "The bucket %s stores as Infrequent Access, which has no free tier: pick another",
                      c->bucket);
        return false;
    }
    *made = r2_ok(s) && r2_made_here(c->account, c->bucket);
    char why[200];
    bool none = !r2_ok(s) && (s == 404 || r2_cf_error(resp, why, sizeof why) == CF_NO_SUCH_BUCKET);
    if (!r2_ok(s) && !none) {
        r2_cf_fail(s, resp, "reading the bucket");
        return false;
    }

    // R2 is on: setup's Sharing page asks for the links' name now (r2_address_popup), with the account's name in the
    // box when it has one, and goes into the app once it's picked; the rest goes on in the background and the Worker
    // step waits for the name
    char sub[64] = "";
    snprintf(path, sizeof path, "/accounts/%s/workers/subdomain", c->account);
    if (g_app.ui.setup_open && r2_ok(r2_cf("GET", path, bearer, 0, resp, sizeof resp)))
        json_path(resp, (i64)strlen(resp), "result.subdomain", sub, sizeof sub);
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.status.r2_on = true;
    if (g_app.ui.setup_open && !g_r2.background) {
        R2Address &a = g_r2.address;
        str_set(a.sub, sub);
        a.ask = a.pick = true;
        a.change = a.picked = a.dropped = false;
        a.want[0] = 0;
        a.state = R2_ADDR_IDLE;
        a.others = -1;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_post(R2_EV_STATUS, R2_SETUP_BUSY);

    if (none) {
        r2_set_status(R2_SETUP_BUSY, "Making the bucket %s...", c->bucket);
        snprintf(path, sizeof path, "/accounts/%s/r2/buckets", c->account);
        snprintf(body, sizeof body, "{\"name\":\"%s\",\"storageClass\":\"Standard\"}", c->bucket);
        s = r2_cf("POST", path, bearer, body, resp, sizeof resp);
        if (!r2_ok(s) && r2_cf_error(resp, why, sizeof why) != CF_BUCKET_EXISTS) {
            r2_cf_fail(s, resp, "making the bucket");
            return false;
        }
        *made = r2_ok(s);
        if (*made) {
            log_line("r2: made the bucket %s", c->bucket);
            r2_made_set(c->account, c->bucket);
        }
    }

    // Unfinished uploads aborted after a day (R2_LIFECYCLE), unless the player has rules of their own on it
    snprintf(path, sizeof path, "/accounts/%s/r2/buckets/%s/lifecycle", c->account, c->bucket);
    s = r2_cf("GET", path, bearer, 0, resp, sizeof resp);
    if (r2_ok(s) && r2_names_ia(resp)) {
        r2_set_status(R2_SETUP_FAILED, "The bucket %s has a rule that moves files to Infrequent Access, which has no "
                      "free tier: remove it or pick another", c->bucket);
        return false;
    }
    if (r2_ok(s) && r2_lifecycle_put(resp)) s = r2_cf("PUT", path, bearer, R2_LIFECYCLE, resp, sizeof resp);
    if (!r2_ok(s)) log_line("r2: couldn't set the bucket's rule for unfinished uploads (%u)", s);

    // The bucket stays private: its files are only reached through the Worker's signed links
    snprintf(path, sizeof path, "/accounts/%s/r2/buckets/%s/domains/managed", c->account, c->bucket);
    s = r2_cf("PUT", path, bearer, "{\"enabled\":false}", resp, sizeof resp);
    if (!r2_ok(s)) {
        r2_cf_fail(s, resp, "turning off the bucket's r2.dev address");
        return false;
    }

    // The bucket's token made before, while it still works and can read the account's billing and its Workers
    char token_id[72] = "";
    if (t.token[0] && t.conf.access[0]) {
        char id[72];
        s = r2_cf("GET", "/user/tokens/verify", t.token, 0, resp, sizeof resp);
        bool same = r2_ok(s) && r2_parse_verify(resp, id, sizeof id) && !strcmp(id, t.conf.access);
        snprintf(path, sizeof path, "/accounts/%s/billable-usage/info", c->account);
        same = same && r2_ok(r2_cf("GET", path, t.token, 0, resp, sizeof resp));
        snprintf(path, sizeof path, "/accounts/%s/workers/subdomain", c->account);
        s = same ? r2_cf("GET", path, t.token, 0, resp, sizeof resp) : 0;
        if (same && (r2_ok(s) || s == 404)) {
            snprintf(token, token_cap, "%s", t.token);
            str_set(token_id, id);
        }
    }
    if (!token[0]) {
        r2_set_status(R2_SETUP_BUSY, "Making a key for the bucket...");
        if (t.conf.access[0]) {
            snprintf(path, sizeof path, "/user/tokens/%s", t.conf.access);
            r2_cf("DELETE", path, bearer, 0, resp, sizeof resp);
        }
        char group[40] = "", acct[COUNT(CF_PERM_ACCOUNT)][40];
        s = r2_cf("GET", "/user/tokens/permission_groups", bearer, 0, resp, sizeof resp);
        if (!r2_ok(s) || !r2_parse_perm_group(resp, CF_PERM_BUCKET_ITEMS.name, group, sizeof group))
            str_set(group, CF_PERM_BUCKET_ITEMS.id);
        for (i32 i = 0; i < (i32)COUNT(CF_PERM_ACCOUNT); i++)
            if (!r2_ok(s) || !r2_parse_perm_group(resp, CF_PERM_ACCOUNT[i].name, acct[i], sizeof acct[i]))
                str_set(acct[i], CF_PERM_ACCOUNT[i].id);
        r2_token_body(body, sizeof body, c->account, c->bucket, group, acct);
        s = r2_cf("POST", "/user/tokens", bearer, body, resp, sizeof resp);
        if (!r2_ok(s) || !r2_parse_new_token(resp, token_id, sizeof token_id, token, token_cap)) {
            char msg[200];
            r2_cf_error(resp, msg, sizeof msg);
            SecureZeroMemory(resp, sizeof resp);
            *refused = true;
            if (s == 401 || s == 403) r2_set_status(R2_SETUP_NO_TOKEN_SCOPE, R2_NEED_TOKENS_WRITE);
            else
                r2_set_status(R2_SETUP_FAILED, "Cloudflare didn't let " APP_NAME " make a key for the bucket%s%s",
                              msg[0] ? ": " : "", msg);
            return false;
        }
        SecureZeroMemory(resp, sizeof resp);
        r2_token_store(token);
        *fresh = true;
    }
    str_set(c->access, token_id);
    r2_token_secret(token, c->secret);
    return r2_worker_setup(c, token, *fresh);
}

static volatile LONG g_r2_off_checking; // an R2 check (r2_run_r2_check) is queued or running
enum { R2_OFF_CHECK_S = 5 };              // seconds between R2 checks while setup's Sharing page shows R2 off
static struct { i32 frame; i64 last_us; bool focused; } g_r2_off_watch; // the last frame that watched (r2_off_watch)
static void r2_off_poll(i64 now);
static void r2_warm_poll(i64 now, bool resume);

// Revokes a sign-in: the bucket's token Rekodr made (`token_id`), then the refresh token.
static void r2_revoke(const char *refresh, const char *token_id)
{
    char bearer[2048] = "";
    static R2OAuth o;
    if (g_r2.access[0] && now_us() < g_r2.access_until_us) str_set(bearer, g_r2.access);
    else if (refresh[0] && r2_oauth_refresh(refresh, &o)) {
        str_set(bearer, o.access);
        refresh = o.refresh[0] ? o.refresh : refresh;
    }
    char path[128], resp[4096];
    if (bearer[0] && token_id[0]) {
        snprintf(path, sizeof path, "/user/tokens/%s", token_id);
        u32 s = r2_cf("DELETE", path, bearer, 0, resp, sizeof resp);
        if (!r2_ok(s)) log_line("r2: couldn't delete the bucket's token (%u)", s);
    }
    if (refresh[0]) {
        static char form[2048], enc[1536];
        r2_uri_encode(refresh, enc, sizeof enc);
        snprintf(form, sizeof form, "token=%s&token_type_hint=refresh_token&client_id=%s", enc, CF_OAUTH_CLIENT_ID);
        u32 s = r2_oauth_post("revoke", form, resp, sizeof resp);
        if (!r2_ok(s)) log_line("r2: couldn't revoke the sign-in (%u)", s);
        SecureZeroMemory(form, sizeof form);
        SecureZeroMemory(enc, sizeof enc);
    }
    SecureZeroMemory(bearer, sizeof bearer);
    SecureZeroMemory(&o, sizeof o);
    SecureZeroMemory(g_r2.access, sizeof g_r2.access);
    g_r2.access_until_us = 0;
}

// Sets the account's budget alert with the bucket's token (Notifications Write, Billing Read), unless it's there:
// Cloudflare emails the account's billing address if any charge appears. It stops nothing.
static void r2_budget_alert(const char *account, const char *token)
{
    static char resp[1 << 17];
    char path[160], email[256] = "", body[1024];
    snprintf(path, sizeof path, "/accounts/%s/alerting/v3/policies", account);
    u32 s = r2_cf("GET", path, token, 0, resp, sizeof resp);
    if (r2_ok(s) && r2_has_alert(resp)) return;
    if (!r2_ok(s)) {
        log_line("r2: couldn't list the account's alerts (%u)", s);
        return;
    }
    snprintf(path, sizeof path, "/accounts/%s/billing/profile", account);
    s = r2_cf("GET", path, token, 0, resp, sizeof resp);
    if (!r2_ok(s) || !json_path(resp, (i64)strlen(resp), "result.billing_email", email, sizeof email) || !email[0]) {
        log_line("r2: no billing email for the budget alert (%u)", s);
        return;
    }
    r2_alert_body(body, sizeof body, email);
    SecureZeroMemory(email, sizeof email);
    snprintf(path, sizeof path, "/accounts/%s/alerting/v3/policies", account);
    s = r2_cf("POST", path, token, body, resp, sizeof resp);
    SecureZeroMemory(body, sizeof body);
    char msg[200] = "";
    if (!r2_ok(s)) r2_cf_error(resp, msg, sizeof msg);
    log_line(r2_ok(s) ? "r2: budget alert set" : "r2: couldn't set the budget alert (%u): %s", s, msg);
}

// Setup, then the probe. When Cloudflare won't make the bucket's token, the sign-in is no use and is revoked. A
// bucket Rekodr made (r2_made_here) gets R2_MARKER_KEY after the probe, whatever the probe found.
static void r2_run_setup(const R2Task &t, const char *bearer)
{
    static R2Conf c;
    char token[256] = "";
    bool fresh = false, refused = false, made = false;
    c = {};
    if (r2_setup_steps(t, bearer, &c, token, sizeof token, &fresh, &refused, &made)) {
        AcquireSRWLockExclusive(&g_r2.lock);
        g_r2.found = c;
        SecureZeroMemory(g_r2.found.secret, sizeof g_r2.found.secret);
        ReleaseSRWLockExclusive(&g_r2.lock);
        r2_post(R2_EV_SETUP, 0);
        if (t.alert) r2_budget_alert(c.account, token);
        r2_set_status(R2_SETUP_BUSY, "Testing...");
        r2_run_probe(c, fresh);
        if (made) r2_mark_bucket(c);
    } else if (r2_status().state == R2_SETUP_R2_OFF) {
        AcquireSRWLockExclusive(&g_r2.lock);
        g_r2.r2_off_alert = t.alert;
        ReleaseSRWLockExclusive(&g_r2.lock);
    } else if (refused) {
        char refresh[1024];
        if (r2_token_get(refresh, sizeof refresh, true)) r2_revoke(refresh, "");
        r2_token_store("", true);
        SecureZeroMemory(refresh, sizeof refresh);
    }
    SecureZeroMemory(token, sizeof token);
    SecureZeroMemory(&c, sizeof c);
}

// How a sign-in's setup ends: in toasts when it ran in the background (`quiet`, or setup's Sharing page moved on
// without it: r2_setup_background), else the address window (r2_address_popup) when it worked.
static void r2_setup_end(bool quiet)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    quiet = quiet || g_r2.background;
    g_r2.background = false;
    g_r2.address.dropped = false;
    ReleaseSRWLockExclusive(&g_r2.lock);
    R2SetupState now = r2_status().state;
    bool ok = now == R2_SETUP_OK;
    if (now == R2_SETUP_STARTING) return; // its check says when it's ready (r2_run_warm)
    if (quiet) {
        r2_post(R2_EV_QUIET, ok ? R2_QUIET_DONE : R2_QUIET_FAILED);
        return;
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    if (!ok) {
        if (g_r2.address.pick) g_r2.address.ask = g_r2.address.pick = false; // the page says what went wrong
        ReleaseSRWLockExclusive(&g_r2.lock);
        r2_post(R2_EV_STATUS, 0);
        return;
    }
    if (g_r2.address.state != R2_ADDR_FAILED) { // a picked name refused asks again (r2_pick_refused)
        g_r2.address.ask = g_r2.address.sub[0] != 0;
        g_r2.address.change = g_r2.address.pick = false;
        g_r2.address.state = R2_ADDR_IDLE;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_post(R2_EV_STATUS, 0);
}

// Setup's Sharing page moves on while a sign-in's setup it started is past R2 (R2Status.r2_on): the rest goes on in
// the background and ends in toasts. False when that setup has ended already, so the page shows how.
static bool r2_setup_background()
{
    AcquireSRWLockExclusive(&g_r2.lock);
    bool busy = g_r2.status.state == R2_SETUP_BUSY && g_r2.status.r2_on;
    if (busy) g_r2.background = true;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (busy) r2_post(R2_EV_QUIET, R2_QUIET_START);
    return busy;
}

// Whether R2 is on yet: the account's buckets, one at most, with the sign-in's access token. Once that answers, the
// sign-in carries on (r2_run_setup) from "R2 is on"; while R2 is still off nothing changes. The quiet check
// (r2_quiet_check) finds the account first when this run of Rekodr hasn't, and finding R2 off only sets the status;
// it also sets up once more after a failed Worker step (g_r2.retry). Its setup says what it did in toasts
// (R2_EV_QUIET) and never opens the address window.
static void r2_run_r2_check(const R2Task &t)
{
    static char bearer[2048], resp[8192];
    R2Status st = r2_status();
    u32 s = 0;
    AcquireSRWLockShared(&g_r2.lock);
    bool retry = t.quiet && st.state == R2_SETUP_FAILED && g_r2.retry;
    ReleaseSRWLockShared(&g_r2.lock);
    bool off = st.state == R2_SETUP_R2_OFF, fresh = t.quiet && (st.state == R2_SETUP_IDLE || off || retry);
    if ((off || fresh) && r2_oauth_access(bearer, sizeof bearer)) {
        char account[40];
        str_set(account, st.account);
        if (!account[0] && t.quiet) {
            static char list[1 << 16];
            char ids[8][40], names[8][128];
            u32 a = r2_cf("GET", "/accounts?per_page=50", bearer, 0, list, sizeof list);
            if (r2_ok(a) && r2_parse_accounts(list, ids, names, 8)) {
                str_set(account, ids[0]);
                r2_set_who(names[0], ids[0]);
            }
        }
        if (account[0]) {
            char path[160];
            snprintf(path, sizeof path, "/accounts/%s/r2/buckets?per_page=1", account);
            s = r2_cf("GET", path, bearer, 0, resp, sizeof resp);
        }
    }
    R2SetupState now = r2_status().state;
    bool again = now == R2_SETUP_IDLE || (retry && now == R2_SETUP_FAILED);
    if (r2_ok(s) && (now == R2_SETUP_R2_OFF || (fresh && again))) {
        log_line("r2: R2 is on now");
        if (t.quiet) r2_post(R2_EV_QUIET, R2_QUIET_START);
        r2_set_status(R2_SETUP_BUSY, "R2 is on");
        r2_run_setup(t, bearer);
        r2_setup_end(t.quiet);
    } else if (s && !r2_ok(s)) {
        char msg[200];
        if (r2_cf_error(resp, msg, sizeof msg) != CF_R2_OFF) DEV_LOG("r2: R2 check: %u %s", s, msg);
        else if (fresh && now != R2_SETUP_R2_OFF)
            r2_set_status(R2_SETUP_R2_OFF, "R2 isn't activated on your account yet");
    }
    SecureZeroMemory(bearer, sizeof bearer);
    InterlockedExchange(&g_r2_off_checking, 0);
}

// A STARTING setup's probe again (r2_warm_later): once the Worker answers, the ready toast; a wrong answer is the
// failure toast.
static void r2_run_warm(const R2Task &t)
{
    if (r2_status().state == R2_SETUP_STARTING) {
        r2_run_probe(t.conf, false);
        R2SetupState now = r2_status().state;
        if (now == R2_SETUP_OK) r2_post(R2_EV_QUIET, R2_QUIET_DONE);
        else if (now == R2_SETUP_FAILED) r2_post(R2_EV_QUIET, R2_QUIET_FAILED);
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.warm.running = false;
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// Trades the browser's code for the sign-in's tokens, then sets up.
static void r2_run_signin(const R2Task &t)
{
    r2_set_status(R2_SETUP_BUSY, "Signing in...");
    static char form[3072], code[1536], redirect[128], resp[16384];
    static R2OAuth o;
    r2_uri_encode(t.code, code, sizeof code);
    r2_uri_encode(CF_OAUTH_REDIRECT, redirect, sizeof redirect);
    snprintf(form, sizeof form,
             "grant_type=authorization_code&code=%s&redirect_uri=%s&client_id=%s&code_verifier=%s", code, redirect,
             CF_OAUTH_CLIENT_ID, t.verifier);
    u32 s = r2_oauth_post("token", form, resp, sizeof resp);
    bool ok = r2_parse_oauth(resp, &o) && r2_ok(s);
    SecureZeroMemory(form, sizeof form);
    SecureZeroMemory(code, sizeof code);
    SecureZeroMemory(resp, sizeof resp);
    if (!ok) {
        if (!s) r2_set_status(R2_SETUP_FAILED, "Couldn't reach Cloudflare");
        else r2_set_status(R2_SETUP_FAILED, "Cloudflare didn't finish the sign-in%s%s", o.error[0] ? ": " : "",
                           o.error);
    } else if (o.scope[0] && !r2_scope_has(o.scope, "user-api-tokens.write")) {
        log_line("r2: the sign-in came without user-api-tokens.write (%s)", o.scope);
        r2_set_status(R2_SETUP_NO_TOKEN_SCOPE, R2_NEED_TOKENS_WRITE);
    } else {
        if (!o.refresh[0]) log_line("r2: the sign-in came without a refresh token");
        r2_oauth_keep(o);
        R2Task setup = t;
        setup.oauth = true;
        r2_run_setup(setup, o.access);
        SecureZeroMemory(&setup, sizeof setup);
        r2_setup_end(false);
    }
    SecureZeroMemory(&o, sizeof o);
}

// Cloudflare's answer to a refused new subdomain, in plain words for the player; Cloudflare's own words go to the log.
// False for a taken name.
static bool r2_address_why(u32 status, const char *resp, char *out, i32 cap)
{
    char msg[200], low[200];
    i32 code = r2_cf_error(resp, msg, sizeof msg), i = 0;
    for (; msg[i] && i < (i32)sizeof low - 1; i++) low[i] = (char)tolower((u8)msg[i]);
    low[i] = 0;
    if (status) log_line("r2: Cloudflare refused the new subdomain (%u, code %d): %s", status, code, msg);
    // A name someone has is code 10031 (as wrangler reads it); a 409 alone is a move refused, not a taken name
    bool taken = status && (code == 10031 || strstr(low, "taken") || strstr(low, "not available") ||
                            strstr(low, "unavailable") || strstr(low, "in use"));
    snprintf(out, cap, "%s", !status ? "Couldn't reach Cloudflare. Try again."
                             : taken ? "That name is taken. Try another."
                                     : "Couldn't save the name. Try again.");
    return !taken;
}

// Renames the account's workers.dev subdomain to t.key with the bucket's token, then turns the Worker's address on
// again under it.
static void r2_run_address(const R2Task &t)
{
    static char resp[16384];
    char path[160], sub[64] = "";
    u32 s = r2_subdomain_put(t.conf.account, t.token, t.key, resp, sizeof resp);
    bool ok = r2_ok(s) && json_path(resp, (i64)strlen(resp), "result.subdomain", sub, sizeof sub) && sub[0];
    if (ok) {
        snprintf(path, sizeof path, "/accounts/%s/workers/scripts/%s/subdomain", t.conf.account, R2_WORKER_NAME);
        u32 on = r2_cf("POST", path, t.token, "{\"enabled\":true,\"previews_enabled\":false}", resp, sizeof resp);
        if (!r2_ok(on)) log_line("r2: couldn't turn the Worker's address on under the new name (%u)", on);
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    R2Address &a = g_r2.address;
    if (ok) {
        str_set(a.sub, sub);
        a.state = R2_ADDR_IDLE;
        a.why[0] = a.want[0] = 0;
        a.ask = false;
    } else {
        a.state = R2_ADDR_FAILED;
        a.retry = r2_address_why(s, resp, a.why, sizeof a.why);
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (ok) log_line("r2: the workers.dev subdomain is now %s", sub);
    else log_line("r2: couldn't rename the workers.dev subdomain (%u)", s);
    r2_post(ok ? R2_EV_ADDRESS : R2_EV_STATUS, 0);
}

// ---------------------------------------------------------------------------------------------------------------
// Remove Rekodr from Cloudflare

// Takes off the player's account what Rekodr put there, and nothing else, step by step (R2RemoveStep): the clips with
// no file on this PC saved first, when asked; the Worker "rekodr" when it is bound to Rekodr's bucket, with the custom
// domains on it; every file under rekodr/, Rekodr's upload lock and the unfinished uploads under rekodr/; the bucket
// when it holds R2_MARKER_KEY and nothing else, else only Rekodr's lifecycle rule; the budget alert when its name and
// description are Rekodr's; Rekodr's keys for the bucket; then the sign-in. The Worker goes first, so no one opens a
// page whose files are half gone; the keys and the sign-in go last, as the steps before need them. Each step takes
// "already gone" as done. config_dir\removing.txt holds "<step> <save> <marked>", the step to go on from, so a
// stopped removal goes on there (Retry, also after a restart); `marked`: the bucket had the marker, which goes before
// the bucket.
static Path r2_removing_file() { return path_join(g_app.paths.config_dir, L"removing.txt"); }

// The step a stopped removal goes on from, -1 when none is waiting.
static i32 r2_removing_step(bool *save, bool *marked)
{
    i64 n = 0;
    char *text = read_file(r2_removing_file().s, &n);
    i32 step = -1, s = 0, m = 0;
    if (!text || sscanf(text, "%d %d %d", &step, &s, &m) != 3 || step < 0 || step >= R2_RM_STEPS) step = -1;
    free(text);
    if (save) *save = step >= 0 && s;
    if (marked) *marked = step >= 0 && m;
    return step;
}

static void r2_removing_mark(i32 step, bool save, bool marked)
{
    char line[24];
    snprintf(line, sizeof line, "%d %d %d\n", step, save ? 1 : 0, marked ? 1 : 0);
    if (!write_whole_file(r2_removing_file().s, line)) log_line("r2: couldn't write removing.txt");
}

// Under the lock: a removal left stopped by an earlier run shows as stopped at its step.
static void r2_removal_load_locked()
{
    if (g_r2.removal_read) return;
    g_r2.removal_read = true;
    i32 step = r2_removing_step(0, 0);
    if (step < 0 || g_r2.removal.state != R2_RM_NONE) return;
    g_r2.removal.state = R2_RM_STOPPED;
    g_r2.removal.step = (u8)step;
    str_set(g_r2.removal.why, "It stopped before it finished");
}

// Whether a removal is running or waiting to go on: the bucket takes no links and its background work waits.
static bool r2_removing()
{
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_removal_load_locked();
    bool on = g_r2.removal.state == R2_RM_RUNNING || g_r2.removal.state == R2_RM_STOPPED;
    ReleaseSRWLockExclusive(&g_r2.lock);
    return on;
}

static void r2_rm_at(u8 step, i32 done, i32 total)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.removal.state = R2_RM_RUNNING;
    g_r2.removal.step = step;
    g_r2.removal.done = done;
    g_r2.removal.total = total;
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_post(R2_EV_STATUS, 0);
}

// A line for what stays on the account.
static void r2_rm_left(const char *fmt, ...)
{
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    log_line("r2: removing leaves %s", line);
    AcquireSRWLockExclusive(&g_r2.lock);
    i32 n = (i32)strlen(g_r2.removal.left);
    snprintf(g_r2.removal.left + n, sizeof g_r2.removal.left - n, "%s\n", line);
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// Stops the removal at its step with `why`. False, for the step to return.
static bool r2_rm_fail(const char *why)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.removal.state = R2_RM_STOPPED;
    str_set(g_r2.removal.why, why);
    ReleaseSRWLockExclusive(&g_r2.lock);
    log_line("r2: removing stopped: %s", why);
    r2_post(R2_EV_STATUS, 0);
    return false;
}

// The same for an answer that wasn't good: `what` was being done.
static bool r2_rm_stop(u32 status, const char *resp, const char *what)
{
    char msg[200] = "", why[256];
    if (resp && resp[0] == '{') r2_cf_error(resp, msg, sizeof msg);
    if (!status) snprintf(why, sizeof why, "Couldn't reach Cloudflare while %s", what);
    else snprintf(why, sizeof why, "Cloudflare answered %u while %s%s%s", status, what, msg[0] ? ": " : "", msg);
    return r2_rm_fail(why);
}

// A saved clip's file name: its title without what Windows doesn't take in names, and when it went up.
static void r2_rm_name(const char *title, i64 uploaded_us, wchar_t *out, i32 cap)
{
    char clean[160];
    i32 n = 0;
    for (const char *p = title; *p && n < (i32)sizeof clean - 1; p++)
        if ((u8)*p >= 32 && !strchr("<>:\"/\\|?*", *p)) clean[n++] = *p;
    while (n && ((u8)clean[n - 1] & 0xC0) == 0x80) n--; // a letter cut short
    while (n && ((u8)clean[n - 1] & 0xC0) == 0xC0) n--;
    while (n && (clean[n - 1] == ' ' || clean[n - 1] == '.')) n--;
    clean[n] = 0;
    SYSTEMTIME t = local_time(uploaded_us);
    char name[220];
    snprintf(name, sizeof name, "%s %04d-%02d-%02d %02d%02d%02d.mp4", n ? clean : "Clip", t.wYear, t.wMonth, t.wDay,
             t.wHour, t.wMinute, t.wSecond);
    utf8_to_wide(name, out, cap);
}

// Whether a file (UTF-8) is on this PC.
static bool r2_rm_here(const char *path)
{
    wchar_t w[1040];
    utf8_to_wide(path, w, COUNT(w));
    return path[0] && GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES;
}

// What the confirm says: the links in the bucket, their bytes, and whether any has no file on this PC.
static void r2_remove_preview(i32 *links, i64 *bytes, bool *unsaved)
{
    static char paths[R2_MAX_SHARES][1040];
    i32 n = 0;
    *links = 0;
    *bytes = 0;
    *unsaved = false;
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    for (i32 i = 0; i < g_r2.count; i++) {
        const R2Share &s = g_r2.shares[i];
        if (!r2_in_bucket(s)) continue;
        (*links)++;
        *bytes += s.bytes;
        str_set(paths[n++], s.path);
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    for (i32 i = 0; i < n && !*unsaved; i++) *unsaved = !r2_rm_here(paths[i]);
}

// Saves the bucket's clips that have no file on this PC into `dir`. One saved already is skipped, so a retry goes on
// where it stopped.
static bool r2_rm_save(const R2Conf &c, const Path &dir)
{
    struct Want {
        char key[R2_KEY_MAX], path[1040], title[256];
        i64  up;
    };
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    Want *w = (Want *)malloc(sizeof(Want) * (g_r2.count + 1));
    i32 n = 0;
    for (i32 i = 0; i < g_r2.count; i++) {
        const R2Share &s = g_r2.shares[i];
        if (!r2_in_bucket(s)) continue;
        str_set(w[n].key, r2_object_key(s));
        str_set(w[n].path, s.path);
        str_set(w[n].title, s.title);
        w[n++].up = s.uploaded_us;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    i32 m = 0;
    for (i32 i = 0; i < n; i++)
        if (!r2_rm_here(w[i].path)) w[m++] = w[i];
    bool ok = true;
    if (m && !CreateDirectoryW(dir.s, 0) && GetLastError() != ERROR_ALREADY_EXISTS) {
        char why[400];
        snprintf(why, sizeof why, "Couldn't make the folder %ls", dir.s);
        ok = r2_rm_fail(why);
    }
    for (i32 i = 0; i < m && ok && !g_r2.stop; i++) {
        r2_rm_at(R2_RM_SAVE, i, m);
        wchar_t name[220];
        r2_rm_name(w[i].title, w[i].up, name, COUNT(name));
        Path to = path_join(dir, name), part = to;
        wcscat_s(part.s, COUNT(part.s), L".part");
        if (GetFileAttributesW(to.s) != INVALID_FILE_ATTRIBUTES) continue;
        HANDLE f = CreateFileW(part.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
        if (f == INVALID_HANDLE_VALUE) {
            char why[400];
            snprintf(why, sizeof why, "Couldn't write in %ls", dir.s);
            ok = r2_rm_fail(why);
            break;
        }
        u32 s = r2_send(c, "GET", w[i].key, "", R2Body{}, 0, 0, 0, 0, 0, 0, 0, 0, f);
        CloseHandle(f);
        if (r2_ok(s) && MoveFileExW(part.s, to.s, MOVEFILE_REPLACE_EXISTING)) continue;
        DeleteFileW(part.s);
        if (s != 404) ok = r2_rm_stop(s, 0, "saving the clips"); // 404: gone from the bucket, nothing to save
    }
    free(w);
    return ok && !g_r2.stop;
}

// Whether a Worker's settings (Cloudflare's answer) bind `bucket` as BUCKET, as Rekodr's Worker does (r2_worker_meta).
static bool r2_worker_ours(const char *resp, const char *bucket)
{
    i64 len = (i64)strlen(resp);
    for (i32 i = 0; i < 64; i++) {
        char p[64], type[32], name[64], b[64];
        snprintf(p, sizeof p, "result.bindings[%d].type", i);
        if (!json_path(resp, len, p, type, sizeof type)) break;
        snprintf(p, sizeof p, "result.bindings[%d].name", i);
        if (!json_path(resp, len, p, name, sizeof name)) name[0] = 0;
        snprintf(p, sizeof p, "result.bindings[%d].bucket_name", i);
        if (!json_path(resp, len, p, b, sizeof b)) b[0] = 0;
        if (!strcmp(type, "r2_bucket") && !strcmp(name, "BUCKET") && !strcmp(b, bucket)) return true;
    }
    return false;
}

// The Worker and the custom domains on it. A Worker of that name that isn't bound to the bucket is the player's.
static bool r2_rm_worker(const R2Conf &c, const char *token)
{
    static char resp[1 << 17];
    char path[256], ans[2048];
    snprintf(path, sizeof path, "/accounts/%s/workers/scripts/%s/settings", c.account, R2_WORKER_NAME);
    u32 s = r2_cf("GET", path, token, 0, resp, sizeof resp);
    if (s == 404) return true;
    if (!r2_ok(s)) return r2_rm_stop(s, resp, "reading the Worker");
    if (!r2_worker_ours(resp, c.bucket)) {
        r2_rm_left("The Worker %s: it isn't bound to the bucket %s", R2_WORKER_NAME, c.bucket);
        return true;
    }
    snprintf(path, sizeof path, "/accounts/%s/workers/domains?service=%s", c.account, R2_WORKER_NAME);
    s = r2_cf("GET", path, token, 0, resp, sizeof resp);
    if (!r2_ok(s)) return r2_rm_stop(s, resp, "reading the Worker's domains");
    i64 len = (i64)strlen(resp);
    for (i32 i = 0; i < 100; i++) {
        char p[48], id[72], host[256], service[64];
        snprintf(p, sizeof p, "result[%d].id", i);
        if (!json_path(resp, len, p, id, sizeof id)) break;
        snprintf(p, sizeof p, "result[%d].hostname", i);
        if (!json_path(resp, len, p, host, sizeof host)) host[0] = 0;
        snprintf(p, sizeof p, "result[%d].service", i);
        if (!json_path(resp, len, p, service, sizeof service) || strcmp(service, R2_WORKER_NAME)) continue;
        snprintf(path, sizeof path, "/accounts/%s/workers/domains/%s", c.account, id);
        u32 d = r2_cf("DELETE", path, token, 0, ans, sizeof ans);
        if (r2_ok(d) || d == 404) log_line("r2: removed the domain %s from the Worker", host);
        else r2_rm_left("The domain %s on the Worker: Cloudflare answered %u", host, d);
    }
    snprintf(path, sizeof path, "/accounts/%s/workers/scripts/%s?force=true", c.account, R2_WORKER_NAME);
    s = r2_cf("DELETE", path, token, 0, ans, sizeof ans);
    return r2_ok(s) || s == 404 || r2_rm_stop(s, ans, "deleting the Worker");
}

// Up to `max` names in the bucket that start with `prefix`; -1 when it couldn't be listed (`status`).
static i32 r2_rm_list(const R2Conf &c, const char *prefix, char (*keys)[1024], i32 max, u32 *status)
{
    static char resp[1 << 20];
    char query[200], enc[128];
    r2_uri_encode(prefix, enc, sizeof enc);
    snprintf(query, sizeof query, "list-type=2&max-keys=%d&prefix=%s", max, enc);
    *status = r2_send(c, "GET", "", query, R2Body{}, 0, resp, sizeof resp);
    if (!r2_ok(*status)) return -1;
    i32 n = 0;
    for (const char *p = strstr(resp, "<Key>"); p && n < max; p = strstr(p + 5, "<Key>")) {
        const char *e = strstr(p + 5, "</Key>");
        if (!e) break;
        char *k = keys[n++];
        i32 m = 0;
        for (const char *q = p + 5; q < e && m < 1023;) { // XML's escapes undone
            static const struct { const char *esc; char ch; } X[] = {
                {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}};
            bool hit = false;
            for (const auto &x : X)
                if (!strncmp(q, x.esc, strlen(x.esc))) {
                    k[m++] = x.ch;
                    q += strlen(x.esc);
                    hit = true;
                    break;
                }
            if (!hit) k[m++] = *q++;
        }
        k[m] = 0;
    }
    return n;
}

// Every file under rekodr/ but the marker, Rekodr's upload lock, and the unfinished uploads under rekodr/. Lists
// again from the start after each page's deletes, until nothing is left.
static bool r2_rm_files(const R2Conf &c)
{
    static char keys[1000][1024];
    char ans[1024];
    i32 gone = 0;
    for (i32 round = 0; !g_r2.stop; round++) {
        u32 s = 0;
        i32 n = r2_rm_list(c, "rekodr/", keys, 1000, &s);
        if (n < 0) return s == 404 || r2_rm_stop(s, 0, "listing the bucket");
        i32 todo = 0;
        for (i32 i = 0; i < n; i++) todo += strcmp(keys[i], R2_MARKER_KEY) != 0;
        if (!todo) break;
        if (round == 100) return r2_rm_fail("Files in the bucket keep coming back");
        for (i32 i = 0; i < n && !g_r2.stop; i++) {
            if (!strcmp(keys[i], R2_MARKER_KEY)) continue;
            r2_rm_at(R2_RM_FILES, gone, gone + todo);
            u32 d = r2_send(c, "DELETE", keys[i], "", R2Body{}, 0, ans, sizeof ans);
            if (!r2_ok(d) && d != 404) return r2_rm_stop(d, 0, "deleting the clips");
            gone++;
            todo--;
        }
    }
    if (g_r2.stop) return false;
    u32 d = r2_send(c, "DELETE", R2_LOCK_KEY, "", R2Body{}, 0, ans, sizeof ans);
    if (!r2_ok(d) && d != 404) return r2_rm_stop(d, 0, "deleting the upload lock");
    if (r2_abort_stale(c, now_us(), 0, "rekodr/") < 0) return r2_rm_fail("Couldn't list the unfinished uploads");
    return true;
}

// The end of the JSON object or array that starts at `p`.
static const char *r2_json_end(const char *p)
{
    i32 depth = 0;
    bool str = false;
    for (; *p; p++) {
        if (str) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') str = false;
        } else if (*p == '"') str = true;
        else if (*p == '{' || *p == '[') depth++;
        else if ((*p == '}' || *p == ']') && --depth == 0) return p + 1;
    }
    return p;
}

// The bucket's lifecycle rules (Cloudflare's answer) as a PUT's body without Rekodr's rule (R2_RULE_ID). False when
// Rekodr's rule isn't among them or the rest don't fit.
static bool r2_rules_without_ours(const char *resp, char *out, i32 cap)
{
    const char *a = strstr(resp, "\"rules\"");
    a = a ? strchr(a, '[') : 0;
    if (!a) return false;
    i32 n = snprintf(out, cap, "{\"rules\":[");
    bool found = false, first = true;
    for (const char *p = a + 1;;) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',') p++;
        if (*p != '{') break;
        const char *e = r2_json_end(p);
        char id[128] = "";
        json_path(p, e - p, "id", id, sizeof id);
        if (!strcmp(id, R2_RULE_ID)) found = true;
        else if (n < cap) {
            n += snprintf(out + n, cap - n, "%s%.*s", first ? "" : ",", (int)(e - p), p);
            first = false;
        }
        p = e;
    }
    if (n < cap) n += snprintf(out + n, cap - n, "]}");
    return found && n < cap;
}

// The bucket, when Rekodr made it (the marker, now or before a retry: `marked`, or r2_made_here) and nothing else is
// in it; else the marker and Rekodr's lifecycle rule only.
static bool r2_rm_bucket(const R2Conf &c, const char *bearer, bool save, bool *marked)
{
    static char keys[2][1024], resp[1 << 17], body[1 << 17];
    char path[256], ans[1024];
    u32 s = 0;
    i32 n = r2_rm_list(c, "", keys, 2, &s);
    if (n < 0) return s == 404 || r2_rm_stop(s, 0, "listing the bucket");
    if ((n == 1 && !strcmp(keys[0], R2_MARKER_KEY)) || (!*marked && r2_made_here(c.account, c.bucket))) {
        *marked = true;
        r2_removing_mark(R2_RM_BUCKET, save, true);
    }
    bool ours = *marked && (!n || (n == 1 && !strcmp(keys[0], R2_MARKER_KEY)));
    s = r2_send(c, "DELETE", R2_MARKER_KEY, "", R2Body{}, 0, ans, sizeof ans);
    if (!r2_ok(s) && s != 404) return r2_rm_stop(s, 0, "deleting the bucket's marker");
    snprintf(path, sizeof path, "/accounts/%s/r2/buckets/%s", c.account, c.bucket);
    if (ours) {
        s = r2_cf("DELETE", path, bearer, 0, resp, sizeof resp);
        return r2_ok(s) || s == 404 || r2_rm_stop(s, resp, "deleting the bucket");
    }
    r2_rm_left("The bucket %s: %s", c.bucket, n ? "it holds files that aren't Rekodr's" : "Rekodr didn't make it");
    snprintf(path, sizeof path, "/accounts/%s/r2/buckets/%s/lifecycle", c.account, c.bucket);
    s = r2_cf("GET", path, bearer, 0, resp, sizeof resp);
    if (s == 404) return true;
    if (!r2_ok(s)) return r2_rm_stop(s, resp, "reading the bucket's rules");
    if (r2_rules_without_ours(resp, body, sizeof body)) {
        s = r2_cf("PUT", path, bearer, body, resp, sizeof resp);
        if (!r2_ok(s)) return r2_rm_stop(s, resp, "taking Rekodr's rule off the bucket");
    }
    return true;
}

// The budget alert, found by its name and description both.
static bool r2_rm_alert(const R2Conf &c, const char *token)
{
    static char resp[1 << 17];
    char path[200], ans[2048];
    snprintf(path, sizeof path, "/accounts/%s/alerting/v3/policies", c.account);
    u32 s = r2_cf("GET", path, token, 0, resp, sizeof resp);
    if (!r2_ok(s)) return r2_rm_stop(s, resp, "reading the account's alerts");
    i64 len = (i64)strlen(resp);
    for (i32 i = 0; i < 1000; i++) {
        char p[48], id[72], name[128], desc[256];
        snprintf(p, sizeof p, "result[%d].id", i);
        if (!json_path(resp, len, p, id, sizeof id)) break;
        snprintf(p, sizeof p, "result[%d].name", i);
        if (!json_path(resp, len, p, name, sizeof name)) name[0] = 0;
        snprintf(p, sizeof p, "result[%d].description", i);
        if (!json_path(resp, len, p, desc, sizeof desc)) desc[0] = 0;
        if (strcmp(name, R2_ALERT_NAME) || strcmp(desc, R2_ALERT_DESC)) continue;
        snprintf(path, sizeof path, "/accounts/%s/alerting/v3/policies/%s", c.account, id);
        s = r2_cf("DELETE", path, token, 0, ans, sizeof ans);
        if (!r2_ok(s) && s != 404) return r2_rm_stop(s, ans, "deleting the budget alert");
    }
    return true;
}

// Rekodr's keys: the one in use (c.access), and any other with the name Rekodr gives the bucket's key
// (r2_token_body), left by an earlier sign-in.
static bool r2_rm_keys(const R2Conf &c, const char *bearer)
{
    static char resp[1 << 18];
    char path[128], ans[2048], ours[128];
    if (c.access[0]) {
        snprintf(path, sizeof path, "/user/tokens/%s", c.access);
        u32 s = r2_cf("DELETE", path, bearer, 0, ans, sizeof ans);
        if (!r2_ok(s) && s != 404) return r2_rm_stop(s, ans, "deleting Rekodr's key");
    }
    snprintf(ours, sizeof ours, APP_NAME " (%s)", c.bucket);
    u32 s = r2_cf("GET", "/user/tokens?per_page=100", bearer, 0, resp, sizeof resp);
    if (!r2_ok(s)) {
        log_line("r2: couldn't list the account's keys (%u)", s);
        return true;
    }
    i64 len = (i64)strlen(resp);
    for (i32 i = 0; i < 100; i++) {
        char p[48], id[72], name[128];
        snprintf(p, sizeof p, "result[%d].id", i);
        if (!json_path(resp, len, p, id, sizeof id)) break;
        snprintf(p, sizeof p, "result[%d].name", i);
        if (!json_path(resp, len, p, name, sizeof name) || strcmp(name, ours) || !strcmp(id, c.access)) continue;
        snprintf(path, sizeof path, "/user/tokens/%s", id);
        s = r2_cf("DELETE", path, bearer, 0, ans, sizeof ans);
        if (!r2_ok(s) && s != 404) return r2_rm_stop(s, ans, "deleting an older key of Rekodr's");
    }
    return true;
}

static const char R2_RM_SIGN_IN[] = "Sign in to Cloudflare again, then Remove again: it needs Rekodr's key";

// Runs the removal from the step removing.txt holds. Any thread; the uninstall runs it on its own.
static bool r2_run_remove(const R2Task &t)
{
    bool save = false, marked = false;
    i32 from = r2_removing_step(&save, &marked);
    if (from < 0) return r2_rm_fail("There's nothing to remove");
    R2Conf c = t.conf;
    char token[256];
    static char bearer[2048];
    str_set(token, t.token);
    r2_token_secret(token, c.secret);
    bool ok = true;
    r2_rm_at((u8)from, 0, 0);
    log_line("r2: removing from Cloudflare from step %d (account %s, bucket %s)", from, c.account, c.bucket);
    if (from < R2_RM_KEYS) {
        char resp[2048], id[72];
        u32 s = token[0] ? r2_cf("GET", "/user/tokens/verify", token, 0, resp, sizeof resp) : 401;
        if (s == 401 || s == 403 || (r2_ok(s) && (!r2_parse_verify(resp, id, sizeof id) || strcmp(id, c.access))))
            ok = r2_rm_fail(R2_RM_SIGN_IN);
        else if (!r2_ok(s)) ok = r2_rm_stop(s, resp, "checking Rekodr's key");
    }
    if (ok && !r2_oauth_access(bearer, sizeof bearer)) ok = r2_rm_fail(R2_RM_SIGN_IN);
    for (i32 step = from; ok && step < R2_RM_STEPS && !g_r2.stop; step++) {
        r2_removing_mark(step, save, marked);
        r2_rm_at((u8)step, 0, 0);
        switch (step) {
        case R2_RM_SAVE: ok = !save || r2_rm_save(c, t.file); break;
        case R2_RM_WORKER: ok = r2_rm_worker(c, token); break;
        case R2_RM_FILES: ok = r2_rm_files(c); break;
        case R2_RM_BUCKET: ok = r2_rm_bucket(c, bearer, save, &marked); break;
        case R2_RM_ALERT: ok = r2_rm_alert(c, token); break;
        case R2_RM_KEYS: ok = r2_rm_keys(c, bearer); break;
        }
    }
    ok = ok && !g_r2.stop;
    if (ok) {
        char refresh[1024];
        if (r2_token_get(refresh, sizeof refresh, true)) r2_revoke(refresh, "");
        SecureZeroMemory(refresh, sizeof refresh);
        DeleteFileW(r2_removing_file().s);
        DeleteFileW(r2_made_file().s);
        AcquireSRWLockExclusive(&g_r2.lock);
        g_r2.removal.state = R2_RM_DONE;
        ReleaseSRWLockExclusive(&g_r2.lock);
        log_line("r2: removed from Cloudflare");
        r2_post(R2_EV_REMOVED, 0);
    }
    SecureZeroMemory(token, sizeof token);
    SecureZeroMemory(bearer, sizeof bearer);
    SecureZeroMemory(&c, sizeof c);
    return ok;
}

// Turns the Worker's address off while every Worker of the account together has made R2_PAGES_PAUSE requests this
// UTC day (`requests`, -1 not known), and on again once a new day's count is below it. Cloudflare is asked only when
// that differs from what was last set, and once after the start or a setup.
static void r2_pages_guard(const R2Task &t, i64 requests, i64 ours)
{
    if (requests < 0) return;
    bool off = r2_pages_pause(requests);
    AcquireSRWLockShared(&g_r2.lock);
    i8 was = g_r2.pages;
    ReleaseSRWLockShared(&g_r2.lock);
    if (was == (off ? -1 : 1)) return;
    char path[160], resp[2048];
    snprintf(path, sizeof path, "/accounts/%s/workers/scripts/%s/subdomain", t.conf.account, R2_WORKER_NAME);
    u32 s = r2_cf("POST", path, t.token, off ? "{\"enabled\":false,\"previews_enabled\":false}" :
                  "{\"enabled\":true,\"previews_enabled\":false}", resp, sizeof resp);
    if (!r2_ok(s)) {
        char msg[200] = "";
        if (s) r2_cf_error(resp, msg, sizeof msg);
        log_line("r2: couldn't turn the clip pages' address %s (%u): %s", off ? "off" : "on", s, msg);
        // A failed turn-off, or turn-on after one, is tried again with the next usage read. A first turn-on that
        // fails isn't: the address is on since the Worker went up, unless the Worker never did.
        if (!off && was == 0) {
            AcquireSRWLockExclusive(&g_r2.lock);
            g_r2.pages = 1;
            ReleaseSRWLockExclusive(&g_r2.lock);
        }
        return;
    }
    if (off || was < 0)
        log_line("r2: the account's Workers made %lld requests today (UTC), %lld of them Rekodr's: clip pages %s",
                 requests, ours, off ? "are off until 00:00 UTC" : "are back on");
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.pages = off ? -1 : 1;
    g_r2.gen++;
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_post(R2_EV_USAGE, 0);
}

static bool worker_release_installed();                                                    // workerupd.cpp
static bool worker_release_redeploy(const R2Conf &c, const char *token, char *why, i32 cap); // workerupd.cpp

// Deploys the code running on the Worker again, so its day count follows the account's plan (r2_worker_deploy
// decides): the installed release (worker_release_installed) or the app's own.
static void r2_worker_recount(const R2Conf &c)
{
    static char token[1024];
    char why[300] = APP_NAME " has no key for the bucket";
    R2WorkerPart parts[2];
    bool ok = false;
    if (r2_token_get(token, sizeof token)) {
        if (worker_release_installed()) ok = worker_release_redeploy(c, token, why, sizeof why);
        else if (r2_worker_bundled(parts)) ok = r2_worker_deploy(c, token, parts, 2, false, why, sizeof why);
    }
    SecureZeroMemory(token, sizeof token);
    if (ok) log_line("r2: the clip pages' Worker deployed again for the account's plan");
    else log_line("r2: couldn't deploy the clip pages' Worker again for the account's plan: %s", why);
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
        r2_pages_guard(t, f.worker_requests, f.rekodr_requests);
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
        if (r2_count_deployed(t.conf) != (plan == 0 ? 1 : 0)) r2_worker_recount(t.conf);
    }

    // The account's name, asked once a run, with the sign-in when there is one: a bucket's own token may not be
    // allowed to read it
    char bearer[2048];
    if (!t.oauth || !r2_oauth_access(bearer, sizeof bearer)) str_set(bearer, t.token);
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

// Pauses or resumes a share by moving its file in the bucket: a server-side copy to the other name, then a delete
// of the first. Paused, the file is under a new random name, so the link stops answering; a preview page's picture
// moves with it, and the page is written again without the clip (paused) or with it. A file that isn't in the bucket
// (deleted outside Rekodr, or a bucket set up again) marks the link removed, with no error.
static void r2_run_move(const R2Task &t)
{
    bool pause = t.kind == R2_T_PAUSE;
    char from[R2_KEY_MAX] = "", to[R2_KEY_MAX] = "";
    R2Share share = {};
    AcquireSRWLockExclusive(&g_r2.lock);
    i32 i = r2_find_locked(t.key);
    bool go = i >= 0 && r2_in_bucket(g_r2.shares[i]) && (g_r2.shares[i].paused != 0) != pause;
    if (go) share = g_r2.shares[i];
    if (go && pause) {
        str_set(from, g_r2.shares[i].key);
        r2_new_key(to);
    } else if (go) {
        str_set(from, g_r2.shares[i].hidden);
        str_set(to, g_r2.shares[i].key);
    }
    if (i >= 0 && !go) g_r2.shares[i].moving = false;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!go) {
        r2_post(R2_EV_HISTORY, 0);
        return;
    }
    char resp[2048], why[256] = "";
    u32 status = r2_send(t.conf, "PUT", to, "", R2Body{}, 0, resp, sizeof resp, 0, 0, 0, from);
    bool ok = r2_ok(status) && !strstr(resp, "<Error>"); // a copy can fail with a 200 and an error body
    bool gone = !ok && r2_source_gone(status, resp);
    if (ok && !r2_delete_object(t.conf, from)) {
        r2_delete_object(t.conf, to); // the first is still there: as it was
        ok = false;
        snprintf(why, sizeof why, "the token can't delete from %s", t.conf.bucket);
    } else if (!ok) r2_why(status, resp, t.conf, why, sizeof why);
    if (ok && share.social == 1) { // the small copy goes with the file
        char from_s[R2_KEY_MAX], to_s[R2_KEY_MAX];
        r2_social_key(from, from_s);
        r2_social_key(to, to_s);
        status = r2_send(t.conf, "PUT", to_s, "", R2Body{}, 0, resp, sizeof resp, 0, 0, 0, from_s);
        if (r2_ok(status) && !strstr(resp, "<Error>")) r2_delete_object(t.conf, from_s);
        else log_line("r2: couldn't move the small copy of %s (%u)", t.key, status);
    }
    if (ok && share.page_w) { // the picture goes with the file; the page stops or starts playing it
        char pic_from[R2_KEY_MAX], pic_to[R2_KEY_MAX];
        r2_thumb_key(from, pic_from);
        r2_thumb_key(to, pic_to);
        status = r2_send(t.conf, "PUT", pic_to, "", R2Body{}, 0, resp, sizeof resp, 0, 0, 0, pic_from);
        if (r2_ok(status) && !strstr(resp, "<Error>")) r2_delete_object(t.conf, pic_from);
        if (!r2_put_page(t.conf, share, pause)) log_line("r2: couldn't rewrite the page of %s", t.key);
    }

    AcquireSRWLockExclusive(&g_r2.lock);
    i = r2_find_locked(t.key);
    if (i >= 0) {
        R2Share &sh = g_r2.shares[i];
        sh.moving = false;
        if (gone) r2_mark_gone(sh);
        if (ok) {
            sh.paused = pause ? t.pause : 0;
            str_set(sh.hidden, pause ? to : "");
            if (t.pause == 2 || (!pause && t.pause == 1)) sh.pause_us = now_us();
        }
        r2_save_locked();
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (gone) log_line("r2: %s isn't in the bucket, marked removed", t.key);
    else if (ok)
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
// with a new Rekodr whose data differs, a new name template or a new accent.
static bool r2_pages_stamp(char out[65])
{
    char name[256], title[400], data[4096];
    save_name_expand(g_app.config.name_template, "Game", 0, name, sizeof name);
    r2_page_title(name, "Game", 16, title, sizeof title);
    EmbedInput in = {name, "Game", 16, 0, 0, true, g_app.config.accent, false};
    EmbedCard card;
    embed_card(in, &card);
    R2PageParts p = {title, 1920, 1080, 1920, 1080, 1280, 720, "", 0, "", "", g_app.config.accent, ""};
    i32 n = r2_page_data(p, card, 1, 1, false, data, sizeof data);
    u8 h[32];
    bool ok = n > 0 && r2_sha256(data, n, h);
    if (ok) r2_hex(h, 32, out);
    return ok;
}

// At start: the Worker made this copy's when the code deployed there is another (r2_worker_mark) and no release
// from the feed stands in its place (worker_release_installed), keeping its secrets; and when the pages' data is
// made another way than it was last written (r2_pages_stamp, kept in
// <config_dir>\pages.txt beside the bucket's name), every page's data written again, once.
static void r2_run_worker(const R2Task &t)
{
    R2WorkerPart parts[2];
    char line[256];
    Path wfile = path_join(g_app.paths.config_dir, L"worker.txt");
    if (!worker_release_installed() && r2_worker_bundled(parts) &&
        r2_worker_line(t.conf, parts, 2, line, sizeof line) && !r2_file_holds(wfile, line)) {
        static char token[256];
        char why[300] = APP_NAME " has no key for the bucket";
        if (r2_token_get(token, sizeof token) && r2_worker_deploy(t.conf, token, parts, 2, false, why, sizeof why)) {
            r2_worker_mark(t.conf, parts, 2);
            log_line("r2: the clip pages' Worker updated");
        } else log_line("r2: couldn't update the clip pages' Worker: %s", why);
        SecureZeroMemory(token, sizeof token);
    }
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
        r2_set_status(R2_SETUP_FAILED, "Another program is using port %d: close it and sign in again", CF_OAUTH_PORT);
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
            r2_set_status(R2_SETUP_FAILED, "The sign-in took too long: try again");
            break;
        }
        // Cloudflare shows its own error page for a sign-in it refuses before asking (a private client), and the
        // browser never comes back
        if (!hinted && now_us() - start > CF_SIGNIN_HINT_US && r2_status().state == R2_SETUP_WAITING) {
            hinted = true;
            r2_set_status(R2_SETUP_WAITING, "No answer yet: Cloudflare's page may show an error");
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
        if (cb == R2_CB_REFUSED) r2_set_status(R2_SETUP_FAILED, "Cloudflare didn't sign in: %s", code);
        else if (cb == R2_CB_CANCELLED) r2_set_status(R2_SETUP_FAILED, "The sign-in was cancelled");
        else {
            static R2Task t;
            t = g_r2.signin.task;
            str_set(t.code, code);
            r2_set_status(R2_SETUP_BUSY, "Signing in...");
            if (!r2_queue(t)) r2_set_status(R2_SETUP_FAILED, "Busy: try again in a moment");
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
           kind == R2_T_REMARK || kind == R2_T_RETITLE || kind == R2_T_REEMOJI;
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
        case R2_T_SIGNOUT: r2_revoke(t.token, t.conf.access); break;
        case R2_T_PAUSE:
        case R2_T_RESUME: r2_run_move(t); break;
        case R2_T_CLEANUP: r2_run_cleanup(t); break;
        case R2_T_REPAGE: r2_run_repage(t); break;
        case R2_T_WORKER: r2_run_worker(t); break;
        case R2_T_REMARK: r2_run_remark(t); break;
        case R2_T_RETITLE: r2_run_retitle(t); break;
        case R2_T_REEMOJI: r2_run_reemoji(t); break;
        case R2_T_REMOVE: r2_run_remove(t); break;
        case R2_T_ADDRESS: r2_run_address(t); break;
        case R2_T_R2CHECK: r2_run_r2_check(t); break;
        case R2_T_WARM: r2_run_warm(t); break;
        }
        SecureZeroMemory(t.conf.secret, sizeof t.conf.secret);
        SecureZeroMemory(t.token, sizeof t.token);
        SecureZeroMemory(t.code, sizeof t.code);
    }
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
    if (WaitForSingleObject(g_r2.thread, 3000) != WAIT_OBJECT_0) return;
    for (i32 i = 0; i < g_r2.task_count; i++)
        if (g_r2.tasks[i].kind == R2_T_SIGNOUT) r2_revoke(g_r2.tasks[i].token, g_r2.tasks[i].conf.access);
    SecureZeroMemory(g_r2.tasks, sizeof g_r2.tasks);
    g_r2.task_count = 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Main thread

// r2_refuses with the keys and reads as they are now.
static const char *r2_bucket_refuses()
{
    R2Conf c;
    bool keys = r2_conf(&c);
    SecureZeroMemory(&c, sizeof c);
    AcquireSRWLockShared(&g_r2.lock);
    i64 now = now_us();
    bool capped = g_r2.usage_us && r2_capped(g_r2.fetched.account_reads, g_app.config.r2_read_cap);
    bool fresh = r2_usage_fresh(g_r2.usage_us, now), billed = r2_billing_fresh(g_r2.billing_us, now);
    bool charged = g_r2.charged, pages_off = g_r2.pages < 0;
    ReleaseSRWLockShared(&g_r2.lock);
    if (r2_removing()) return "Rekodr is being removed from your Cloudflare";
    return r2_refuses(keys, capped, fresh, billed, charged, pages_off,
                      r2_lost(g_app.config.r2_account, g_app.config.r2_bucket));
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
    return id;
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
    w.phase = page && (session || r2_social_height(secs, w.info.width, w.info.height, w.info.fps,
                                                   w.info.track_count > 0, w.aim, r2_social_bytes()))
                  ? 1 : 0;
    w.preview = 0;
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
// that host (any host when none is named) is given again. A bucket link lasts `days` (share_link_days when < 0);
// one given again with `days` named lasts that long from now. Follow the job with r2_job(id); EV_R2 says when it
// moves on. Returns the job id, 0 if every job slot is busy.
static u32 r2_share_file(const wchar_t *path, const char *title, const char *game, u64 lib_key,
                         const MediaInfo *info = 0, const EditRecord *edit = 0, const char *hosts = 0, i64 aim = 0,
                         i64 limit = 0, i32 days = -1)
{
    i32 slot = r2_new_job();
    if (slot < 0) return 0;
    R2Work &w = g_r2.work[slot];
    w.days = days < 0 ? g_app.config.share_link_days : days;
    if (lib_key && !edit) {
        AcquireSRWLockExclusive(&g_r2.lock);
        r2_load_locked();
        i32 found = -1;
        for (i32 i = g_r2.count - 1; i >= 0 && found < 0; i--)
            if (g_r2.shares[i].lib_key == lib_key && r2_share_on(g_r2.shares[i], hosts)) found = i;
        char url[512] = "", resume[R2_KEY_MAX] = "";
        if (found >= 0 && r2_share_live(g_r2.shares[found])) {
            str_set(url, g_r2.shares[found].url);
            R2Share &s = g_r2.shares[found];
            if (days >= 0 && s.host == HOST_R2) {
                s.expires_us = r2_expiry(now_us(), days);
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

// Shares a clip again whose link no longer plays: under the same name when it was in R2, else as a new link.
static u32 r2_reshare(const char *key)
{
    char path[1040] = "", title[256] = "", game[64] = "";
    u64 lib_key = 0;
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 i = r2_find_locked(key);
    if (i >= 0) {
        str_set(path, g_r2.shares[i].path);
        str_set(title, g_r2.shares[i].title);
        str_set(game, g_r2.shares[i].game);
        lib_key = g_r2.shares[i].lib_key;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    wchar_t wpath[MAX_PATH];
    utf8_to_wide(path, wpath, MAX_PATH);
    u32 id = r2_share_file(wpath, title, game, 0);
    for (i32 s = 0; s < COUNT(g_r2.jobs); s++)
        if (id && g_r2.jobs[s].id == id) {
            str_set(g_r2.work[s].reuse, key);
            g_r2.work[s].lib_key = lib_key;
        }
    return id;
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
    return out;
}

// Stops a link at once and deletes what it made: the copy being made or sent, the parts of an upload in pieces,
// what is already in the bucket with its page and picture, a custom uploader's file at its DeletionURL. An
// uploader's upload stopped mid-way leaves nothing; one that finished with no DeletionURL stays there, only no
// longer given out.
static void r2_cancel(u32 id)
{
    for (i32 i = 0; i < COUNT(g_r2.jobs); i++) {
        if (!id || g_r2.jobs[i].id != id) continue;
        if (g_r2.work[i].save) save_cancel(g_r2.work[i].save);
        static R2Task t;
        t = {};
        AcquireSRWLockExclusive(&g_r2.lock);
        g_r2.cancel[i] = 1;
        R2Job &j = g_r2.jobs[i];
        if (j.state == R2_DONE && j.key[0]) { // done just before: it goes
            str_set(t.key, j.key);
            str_set(t.undo, j.undo);
            j.state = R2_FAILED;
            j.url[0] = j.key[0] = j.undo[0] = 0;
            str_set(j.error, "Cancelled");
        }
        ReleaseSRWLockExclusive(&g_r2.lock);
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
        st = r2_share_live(s, now) ? R2_URL_LIVE : s.paused && !s.removed ? R2_URL_PAUSED : R2_URL_GONE;
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    return st;
}

static bool r2_holds_save(u32 id)
{
    for (i32 i = 0; i < COUNT(g_r2.work); i++)
        if (id && g_r2.work[i].save == id) return true;
    return false;
}

static void share_poll();                                            // share.cpp
static f64 share_seconds(const MediaInfo &m, const EditRecord *edit); // share.cpp

static void r2_on_save_event(const Event &e)
{
    share_poll(); // Share's files are saves too
    u32 id = (u32)(e.b & 0xffffffff);
    i32 slot = -1;
    for (i32 i = 0; i < COUNT(g_r2.work); i++)
        if (id && g_r2.work[i].save == id) slot = i;
    const SaveJobView *v = save_view(id);
    if (slot < 0 || !v || v->state < SAVE_DONE) return;
    R2Work &w = g_r2.work[slot];
    w.save = 0;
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
    t.days = w.days;
    str_set(t.replace, w.reuse);
    AcquireSRWLockShared(&g_r2.lock);
    i32 old = w.reuse[0] ? r2_find_locked(w.reuse) : -1;
    if (t.kind == R2_T_UPLOAD && old >= 0 && g_r2.shares[old].host == HOST_R2) str_set(t.key, w.reuse);
    ReleaseSRWLockShared(&g_r2.lock);
    str_set(t.hosts, w.hosts);
    t.page = to_r2 && g_app.config.share_link_page;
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

static void r2_removed_here();

// The links' address on the new subdomain `sub`, when it is a workers.dev one.
static void r2_address_apply(Config &c, const char *sub)
{
    i32 n = (i32)strlen(c.r2_public_url), m = (i32)strlen(".workers.dev");
    if (n < m || strcmp(c.r2_public_url + n - m, ".workers.dev")) return;
    snprintf(c.r2_public_url, sizeof c.r2_public_url, "https://%s.%s.workers.dev", R2_WORKER_NAME, sub);
}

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
        return;
    }
    if (e.a == R2_EV_REMOVED) {
        r2_removed_here();
        return;
    }
    if (e.a == R2_EV_QUIET) {
        const char *title = "Cloudflare sharing";
        if (e.b == R2_QUIET_START) toast_notice(title, "R2 detected, setting up Cloudflare sharing", false);
        else if (e.b == R2_QUIET_DONE) toast_notice(title, "Cloudflare sharing is set up and ready", false);
        else if (e.b == R2_QUIET_NAME_REFUSED)
            toast_notice("Couldn't use your link name", "Pick it again in Options > Cloudflare", true);
        else {
            R2Status st = r2_status();
            toast_notice_action("Couldn't set up Cloudflare sharing", st.text, true, st.fix[0] ? "Open Workers" : 0,
                                st.fix);
        }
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
// automatic). Nothing resumes while the account is near the month's reads (r2_capped), Cloudflare's billing shows
// R2 charges of a cent or more, or either isn't known.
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
    bool capped = !r2_usage_fresh(g_r2.usage_us, now) || !r2_billing_fresh(g_r2.billing_us, now) || g_r2.charged ||
                  r2_capped(g_r2.fetched.account_reads, g_app.config.r2_read_cap);
    bool go = i >= 0 && r2_in_bucket(g_r2.shares[i]) && !g_r2.shares[i].moving &&
              (g_r2.shares[i].paused != 0) != pause && (pause || !capped);
    if (!pause && capped) log_line("r2: %s stays paused: the month's reads or the billing say no, or aren't known", key);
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

// Pauses an R2 link: it stops answering until resumed. The file stays in the bucket (and in its space).
static void r2_pause(const char *key) { r2_move(key, true, 1); }

static void r2_resume(const char *key) { r2_move(key, false, 1); }

// After new reads came: pauses links read too often and, near the month's cap or with R2 charges that stop
// links, every link, busiest first; brings back the ones whose reason has passed. What doesn't fit the task
// queue is done at the next read.
static void r2_auto_pause()
{
    struct Act { char key[R2_KEY_MAX]; i32 a; i64 month; };
    static Act acts[R2_MAX_SHARES];
    const Config &c = g_app.config;
    if (r2_lost(c.r2_account, c.r2_bucket)) return;
    i32 n = 0;
    i64 today = r2_day(now_us());
    AcquireSRWLockShared(&g_r2.lock);
    bool capped = (g_r2.usage_us && r2_capped(g_r2.fetched.account_reads, c.r2_read_cap)) || g_r2.charged;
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
static void r2_tick()
{
    static i64 next, next_check, next_expiry;
    i64 now = now_us();
    r2_off_poll(now);
    if (!next_check) next_check = now + 120ll * 1000000;
    if (now < next) return;
    next = now + 60ll * 1000000;
    if (!r2_ready()) return;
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
    if ((s.state == R2_SETUP_IDLE || s.state == R2_SETUP_OK) &&
        r2_lost(g_app.config.r2_account, g_app.config.r2_bucket)) {
        s.state = R2_SETUP_LOST;
        str_set(s.text, "Sign in to Cloudflare again: Rekodr's key or bucket stopped working");
    }
    return s;
}

// A setup task with the settings as they are now and the API token kept.
static void r2_setup_task(R2Task *t, R2TaskKind kind)
{
    *t = {};
    t->kind = kind;
    r2_conf(&t->conf);
    SecureZeroMemory(t->conf.secret, sizeof t->conf.secret);
    r2_token_get(t->token, sizeof t->token);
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
    if (!r2_conf(&t.conf) || !r2_queue(t)) {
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
// the budget alert once signed in.
static void r2_sign_in(bool alert)
{
    r2_sign_in_cancel();
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.address.dropped = false;
    ReleaseSRWLockExclusive(&g_r2.lock);
    u8 raw[32];
    BCryptGenRandom(0, raw, sizeof raw, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    r2_setup_task(&g_r2.signin.task, R2_T_SIGNIN);
    g_r2.signin.task.alert = alert;
    r2_b64url(raw, 32, g_r2.signin.task.verifier);
    SecureZeroMemory(raw, sizeof raw);
    r2_random(g_r2.signin.state, 32);
    char challenge[44], redirect[128], scopes[256];
    r2_pkce_challenge(g_r2.signin.task.verifier, challenge);
    r2_uri_encode(CF_OAUTH_REDIRECT, redirect, sizeof redirect);
    r2_uri_encode(CF_OAUTH_SCOPES, scopes, sizeof scopes);
    snprintf(g_r2.signin.url, sizeof g_r2.signin.url,
             "https://dash.cloudflare.com/oauth2/auth?response_type=code&client_id=%s&redirect_uri=%s&scope=%s"
             "&state=%s&code_challenge=%s&code_challenge_method=S256",
             CF_OAUTH_CLIENT_ID, redirect, scopes, g_r2.signin.state, challenge);
    InterlockedExchange(&g_r2.signin.cancel, 0);
    r2_status_set_now(R2_SETUP_WAITING, "Waiting for Cloudflare in the browser...");
    log_line("r2: signing in with Cloudflare");
    g_r2.signin.thread = thread_start(r2_signin_thread, 0);
}

// Forgets the setup: the settings it made, the tokens, and the usage read. A sign-in is revoked at Cloudflare, with
// the bucket's token Rekodr made, so the Worker's links stop until the next sign-in gives it a new one: with the
// refresh token, or the access token while it lasts.
static void r2_forget(bool revoke)
{
    r2_sign_in_cancel();
    Config &c = g_app.config;
    static R2Task t;
    t = {};
    bool refresh = revoke && r2_token_get(t.token, sizeof t.token, true);
    if (refresh || (revoke && c.r2_access_key[0] && now_us() < g_r2.access_until_us)) {
        t.kind = R2_T_SIGNOUT;
        str_set(t.conf.account, c.r2_account);
        str_set(t.conf.access, c.r2_access_key);
        if (!r2_queue(t)) log_line("r2: too many tasks waiting; the sign-in wasn't revoked");
    }
    SecureZeroMemory(&t, sizeof t);
    r2_token_store("", true);
    r2_token_store("");
    c.r2_account[0] = c.r2_access_key[0] = 0;
    c.r2_public_url[0] = 0;
    config_save(c, g_app.paths);
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.fetched = {};
    g_r2.usage_us = g_r2.usage_asked_us = 0;
    g_r2.status = {};
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// Signs out of Cloudflare.
static void r2_sign_out()
{
    log_line("r2: signed out");
    r2_forget(true);
}

// After a removal: the settings and keys forgotten, and the links in the bucket out of the history. Main thread, or
// the uninstall's.
static void r2_removed_here()
{
    r2_forget(false);
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 n = 0;
    for (i32 i = 0; i < g_r2.count; i++)
        if (g_r2.shares[i].host != HOST_R2) g_r2.shares[n++] = g_r2.shares[i];
    bool dropped = n != g_r2.count;
    g_r2.count = n;
    if (dropped) r2_save_locked();
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_found_again();
    r2_post(R2_EV_HISTORY, 0);
}

// Starts removing Rekodr from Cloudflare (r2_run_remove), or goes on with a removal that stopped. `save` saves the
// clips with no file on this PC into <save_dir>\Cloudflare first; a removal going on keeps its own choice.
static void r2_remove(bool save)
{
    AcquireSRWLockShared(&g_r2.lock);
    bool running = g_r2.removal.state == R2_RM_RUNNING;
    ReleaseSRWLockShared(&g_r2.lock);
    if (running) return;
    if (r2_removing_step(0, 0) < 0) {
        log_line("r2: removing from Cloudflare%s", save ? ", saving the clips first" : "");
        r2_removing_mark(save ? R2_RM_SAVE : R2_RM_WORKER, save, false);
    }
    r2_sign_in_cancel();
    static R2Task t;
    r2_setup_task(&t, R2_T_REMOVE);
    t.file = path_join(g_app.config.save_dir, L"Cloudflare");
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.removal_read = true;
    u8 step = g_r2.removal.step;
    g_r2.removal = {};
    g_r2.removal.state = R2_RM_RUNNING;
    g_r2.removal.step = step;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!r2_queue(t)) r2_rm_fail("Busy: try again in a moment");
    SecureZeroMemory(&t, sizeof t);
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

// Renames the account's workers.dev subdomain (r2_run_address).
static void r2_address_change(const char *name)
{
    static R2Task t;
    r2_setup_task(&t, R2_T_ADDRESS);
    str_set(t.key, name);
    if (!t.token[0]) { // no key kept: nothing to rename with
        log_line("r2: can't rename the workers.dev subdomain: no API token kept");
        r2_address_failed_now("Couldn't save the name. Try again.");
        return;
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    g_r2.address.state = R2_ADDR_SAVING;
    g_r2.address.why[0] = 0;
    ReleaseSRWLockExclusive(&g_r2.lock);
    log_line("r2: renaming the workers.dev subdomain to %s", name);
    if (!r2_queue(t)) {
        AcquireSRWLockExclusive(&g_r2.lock);
        g_r2.address.state = R2_ADDR_FAILED;
        str_set(g_r2.address.why, "Busy: try again in a moment");
        g_r2.address.retry = true;
        ReleaseSRWLockExclusive(&g_r2.lock);
    }
    SecureZeroMemory(&t, sizeof t);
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

// Where a removal is.
static R2Removal r2_removal()
{
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_removal_load_locked();
    R2Removal r = g_r2.removal;
    ReleaseSRWLockExclusive(&g_r2.lock);
    return r;
}

// Done with a finished removal's panel.
static void r2_removal_close()
{
    AcquireSRWLockExclusive(&g_r2.lock);
    if (g_r2.removal.state == R2_RM_DONE) g_r2.removal = {};
    ReleaseSRWLockExclusive(&g_r2.lock);
}

static bool r2_link_for(u64 lib_key, char *url, i32 cap)
{
    url[0] = 0;
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    for (i32 i = g_r2.count - 1; i >= 0 && lib_key; i--)
        if (g_r2.shares[i].lib_key == lib_key && r2_share_live(g_r2.shares[i])) {
            snprintf(url, cap, "%s", g_r2.shares[i].url);
            break;
        }
    ReleaseSRWLockExclusive(&g_r2.lock);
    return url[0] != 0;
}

// The shares, newest first. Returns how many were written.
static i32 r2_history(R2Share *out, i32 max)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 n = 0;
    for (i32 i = g_r2.count - 1; i >= 0 && n < max; i--) out[n++] = g_r2.shares[i];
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

static void r2_pin(const char *key, bool on)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 i = r2_find_locked(key);
    if (i >= 0 && g_r2.shares[i].pinned != on) {
        g_r2.shares[i].pinned = on;
        r2_save_locked();
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// Drops a share from the history, deleting it from the bucket first when it's there. An uploader's copy stays
// there.
static void r2_delete(const char *key)
{
    R2Task t = {};
    t.kind = R2_T_DELETE;
    str_set(t.key, key);
    r2_conf(&t.conf);
    if (!r2_queue(t)) log_line("r2: too many tasks waiting; %s not deleted", key);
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
    u.capped = r2_capped(u.account_reads, g_app.config.r2_read_cap);
    u.charged = g_r2.charged;
    u.worker_requests = u.usage_us ? g_r2.fetched.worker_requests : -1;
    u.pages_off = g_r2.pages < 0;
    u.workers_paid = g_r2.workers_paid;
    u.limit_bytes = r2_cap_locked();
    u.other_bytes = r2_others_locked();
    i64 every = r2_usage_every(u.account_reads, g_app.config.r2_read_cap, g_r2.read_rate);
    if (r2_ready() && (!g_r2.usage_asked_us || now - g_r2.usage_asked_us > every)) {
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
        SecureZeroMemory(t.conf.secret, sizeof t.conf.secret);
        t.oauth = r2_signed_in();
        r2_token_get(t.token, sizeof t.token);
        r2_queue(t);
        SecureZeroMemory(&t, sizeof t);
    }
    return u;
}
