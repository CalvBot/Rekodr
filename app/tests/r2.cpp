// Included by tests.cpp, after rekodr.cpp and the shared helpers above the include: the links (r2.cpp).

// Links (r2.cpp): request signing, names, the history file, limits and what cleanup removes
TEST(test_r2)
{
    { // connecting a bucket fills in its settings
        static Config c;
        c = {};
        R2Conf f = {"acct", "key", "", "bucket", "https://clips.example"};
        r2_connected(c, f);
        T(!strcmp(c.r2_account, "acct") && !strcmp(c.r2_bucket, "bucket"));
        T(!strcmp(c.r2_public_url, "https://clips.example"));
    }
    char enc[64];
    r2_uri_encode("a+b/c=d~e", enc, sizeof enc);
    T(!strcmp(enc, "a%2Bb%2Fc%3Dd~e"));
    char code[32];
    T(r2_xml("<Error><Code>NoSuchBucket</Code></Error>", "Code", code, sizeof code) && !strcmp(code, "NoSuchBucket"));

    // Names: rekodr/<16 letters and digits>/clip.mp4, never the same twice
    char a[R2_KEY_MAX], b[R2_KEY_MAX];
    r2_new_key(a);
    r2_new_key(b);
    T(strlen(a) == 32 && starts_with(a, "rekodr/") && !strcmp(a + 23, "/clip.mp4") && strcmp(a, b));
    bool plain = true;
    for (i32 i = 7; i < 23; i++) plain &= isalnum((u8)a[i]) != 0;
    T(plain);
    char url[128];
    // A link is on the Worker, the folder without its "rekodr/", ?v= past the first version
    r2_make_url("https://rekodr.ab12.workers.dev/", "rekodr/ab/clip.mp4", 2, url, sizeof url);
    T(!strcmp(url, "https://rekodr.ab12.workers.dev/ab/clip.mp4?v=2"));
    r2_make_url("https://rekodr.ab12.workers.dev", "rekodr/ab", 1, url, sizeof url);
    T(!strcmp(url, "https://rekodr.ab12.workers.dev/ab"));
    r2_make_url("https://rekodr.ab12.workers.dev//", "rekodr/test-x.txt", 3, url, sizeof url);
    T(!strcmp(url, "https://rekodr.ab12.workers.dev/test-x.txt?v=3"));

    // The Worker's settings: the bucket bound, the account and bucket named, its cap, the Gate, the day count on
    // the free plan, the keys as secrets or kept, and the classes it doesn't have yet made
    {
        R2Conf wc = {};
        str_set(wc.account, "acc1");
        str_set(wc.bucket, "clips");
        str_set(wc.access, "id1");
        str_set(wc.secret, "up1");
        str_set(wc.view_id, "vid1");
        str_set(wc.view_secret, "vsec1");
        char meta[2048];
        T(r2_worker_meta(wc, "worker.js", true, true, R2_WORKER_TAG, 9900000000ll, meta, sizeof meta) > 0);
        T(!strcmp(meta, "{\"main_module\":\"worker.js\",\"compatibility_date\":\"2026-11-01\",\"bindings\":["
                        "{\"type\":\"r2_bucket\",\"name\":\"BUCKET\",\"bucket_name\":\"clips\"},"
                        "{\"type\":\"plain_text\",\"name\":\"ACCOUNT\",\"text\":\"acc1\"},"
                        "{\"type\":\"plain_text\",\"name\":\"BUCKET_NAME\",\"text\":\"clips\"},"
                        "{\"type\":\"plain_text\",\"name\":\"CAP_BYTES\",\"text\":\"9900000000\"},"
                        "{\"type\":\"durable_object_namespace\",\"name\":\"GATE\",\"class_name\":\"Gate\"},"
                        "{\"type\":\"durable_object_namespace\",\"name\":\"COUNT\",\"class_name\":\"DayCount\"},"
                        "{\"type\":\"secret_text\",\"name\":\"S3_ID\",\"text\":\"vid1\"},"
                        "{\"type\":\"secret_text\",\"name\":\"S3_SECRET\",\"text\":\"vsec1\"},"
                        "{\"type\":\"secret_text\",\"name\":\"UPLOAD_KEY\",\"text\":\"up1\"}]}"));
        T(r2_worker_meta(wc, "worker.js", false, true, R2_WORKER_TAG, 1, meta, sizeof meta) > 0 &&
          !strstr(meta, "up1") && !strstr(meta, "vsec1") &&
          strstr(meta, "\"class_name\":\"DayCount\"}],\"keep_bindings\":[\"secret_text\"]}"));
        T(r2_worker_meta(wc, "worker.js", true, true, R2_WORKER_TAG, 1, meta, 64) == 0);
        // without the day count (not Workers' free plan): the Gate alone
        T(r2_worker_meta(wc, "worker.js", false, false, R2_WORKER_TAG, 1, meta, sizeof meta) > 0 &&
          !strstr(meta, "DayCount") && strstr(meta, "\"class_name\":\"Gate\"}],\"keep_bindings\""));
        // a Worker without Worker API 1's tag gets both classes; one with it, none
        T(r2_worker_meta(wc, "worker.js", false, false, "", 1, meta, sizeof meta) > 0 &&
          strstr(meta, "\"migrations\":{\"new_tag\":\"api1\",\"new_sqlite_classes\":[\"DayCount\",\"Gate\"]}}"));
        T(r2_worker_meta(wc, "worker.js", false, true, "api1", 1, meta, sizeof meta) > 0 && !strstr(meta, "migrations"));
        // the Worker's migration tag in the account's list; none, or no Worker
        char tag[64];
        T(r2_parse_worker_tag("{\"result\":[{\"id\":\"site\",\"migration_tag\":\"x\"},{\"id\":\"rekodr\","
                              "\"migration_tag\":\"api1\"}],\"success\":true}", tag, sizeof tag) &&
          !strcmp(tag, "api1"));
        T(r2_parse_worker_tag("{\"result\":[{\"id\":\"rekodr\"}]}", tag, sizeof tag) && !tag[0]);
        T(!r2_parse_worker_tag("{\"result\":[{\"id\":\"site\"}]}", tag, sizeof tag));
        T(!r2_parse_worker_tag("{\"result\":[]}", tag, sizeof tag));
        // the app's own Worker: the code from the exe and the player, the same every time
        R2WorkerPart wp[2];
        T(r2_worker_bundled(wp) && !strcmp(wp[0].name, "worker.js") && !strcmp(wp[1].name, "player.txt") &&
          wp[1].len > 1000);
        bool module = false;
        for (i32 i = 0; i + 14 <= wp[0].len && !module; i++) module = !memcmp(wp[0].data + i, "export default", 14);
        T(module);
        char l1[256], l2[256];
        T(r2_worker_line(wc, wp, 2, l1, sizeof l1) && r2_worker_line(wc, wp, 2, l2, sizeof l2) && !strcmp(l1, l2));
        T(starts_with(l1, "acc1/clips\t") && strlen(l1) == 11 + 64 + 1);
        // a new workers.dev name: lower-case letters and digits, a letter first
        char sub[11];
        for (i32 k = 0; k < 20; k++) {
            r2_new_subdomain(sub);
            bool ok = strlen(sub) == 10 && sub[0] >= 'a' && sub[0] <= 'z';
            for (i32 i = 0; i < 10; i++) ok &= (sub[i] >= 'a' && sub[i] <= 'z') || (sub[i] >= '0' && sub[i] <= '9');
            T(ok);
        }
    }

    // Space: 9.9 of the free 10 GB while the other buckets hold nothing, else 9.5 less what they hold; 2 GB when
    // the account's total can't be read; nothing when the others fill it. Never past 9.9 GB with theirs.
    T(r2_space(0) == 9900000000ll);
    T(r2_space(3 * R2_GB) == 6500000000ll);
    T(r2_space(-1) == 2 * R2_GB);
    T(r2_space(12 * R2_GB) == 0 && r2_space(9500000000ll) == 0 && r2_space(10 * R2_GB) == 0);
    T(r2_space(1) == 9500000000ll - 1 && r2_space(R2_GB / 2) == 9 * R2_GB);
    for (i64 others = 0; others < 12 * R2_GB; others += R2_GB / 3)
        T(!r2_space(others) || r2_space(others) + others <= (others ? 9500000000ll : 9900000000ll));
    T(r2_fits(R2_GB, R2_GB, 2 * R2_GB) && !r2_fits(R2_GB, R2_GB + 1, 2 * R2_GB) && !r2_fits(-1, 0, 8 * R2_GB));
    T(r2_price_gb_in(2026) == 0.015 && r2_price_gb_in(2027) == 0.0185);
    T(fabs(r2_cost_for(100 * R2_GB) - 90 * r2_price_gb()) < 1e-9 && r2_cost_for(5 * R2_GB) == 0);

    // Cleanup: oldest first, until it fits
    static R2Share s[4];
    for (i32 i = 0; i < 4; i++) {
        s[i] = {};
        s[i].bytes = 4 * R2_GB;
        s[i].uploaded_us = 100 - i; // the last is the oldest
    }
    i32 plan[4];
    T(r2_plan_cleanup(s, 4, 16 * R2_GB, 0, -1, plan, 4) == 0);
    i32 n = r2_plan_cleanup(s, 4, 10 * R2_GB, 0, 0, plan, 4); // 16 GB, keep 0: the two oldest go
    T(n == 2 && plan[0] == 3 && plan[1] == 2);
    s[2].removed = true;
    n = r2_plan_cleanup(s, 4, 12 * R2_GB, 4 * R2_GB, -1, plan, 4); // 12 + 4 incoming: the oldest, 3, goes
    T(n == 1 && plan[0] == 3);
    T(r2_plan_cleanup(s, 4, 6 * R2_GB, 4 * R2_GB, 0, plan, 4) == -1); // keep 4 + incoming 4 > 6
    s[1].host = HOST_CUSTOM; // an uploader's clip isn't in the bucket
    T(r2_plan_cleanup(s, 4, 8 * R2_GB, 0, -1, plan, 4) == 0);

    // Before an upload: the bucket full to the limit, a link of 3 GB clears the oldest until it fits; one that
    // exactly fills the limit fits; the link being shared again is never cleared; bigger than the limit, alone or
    // with the link kept, nothing is cleared and it's refused
    for (i32 i = 0; i < 4; i++) {
        s[i] = {};
        s[i].bytes = 2 * R2_GB;
        s[i].uploaded_us = 100 + i; // the first is the oldest
    }
    T(r2_plan_cleanup(s, 4, 8 * R2_GB, 0, -1, plan, 4) == 0);
    n = r2_plan_cleanup(s, 4, 8 * R2_GB, 3 * R2_GB, -1, plan, 4);
    T(n == 2 && plan[0] == 0 && plan[1] == 1);
    T(r2_plan_cleanup(s, 4, 10 * R2_GB, 2 * R2_GB, -1, plan, 4) == 0);
    n = r2_plan_cleanup(s, 4, 10 * R2_GB, 2 * R2_GB + 1, 0, plan, 4);
    T(n == 1 && plan[0] == 1);
    T(r2_plan_cleanup(s, 4, 8 * R2_GB, 9 * R2_GB, -1, plan, 4) == -1);
    T(r2_plan_cleanup(s, 4, 8 * R2_GB, 7 * R2_GB, 1, plan, 4) == -1); // keep 2 + 7
    n = r2_plan_cleanup(s, 4, 8 * R2_GB, 6 * R2_GB, 1, plan, 4); // keep 2 + 6: all three others go
    T(n == 3 && plan[0] == 0 && plan[1] == 2 && plan[2] == 3);

    // Expiry: a bucket link past its end goes; one with no end, a removed one or an uploader's stays
    {
        static R2Share e[4];
        for (i32 i = 0; i < 4; i++) {
            e[i] = {};
            e[i].host = HOST_R2;
        }
        i64 day = 86400ll * 1000000, t0 = 1700000000000000;
        e[0].expires_us = r2_expiry(t0, 24);
        e[1].expires_us = r2_expiry(t0, 7 * 24);
        e[2].expires_us = r2_expiry(t0, 24);
        e[2].removed = true;
        e[3].expires_us = r2_expiry(t0, 24);
        e[3].host = HOST_CUSTOM;
        T(r2_expiry(t0, 0) == 0 && e[0].expires_us == t0 + day && e[1].expires_us == t0 + 7 * day);
        T(r2_plan_expired(e, 4, t0 + day - 1, plan, 4) == 0 && r2_share_live(e[0], t0 + day - 1));
        n = r2_plan_expired(e, 4, t0 + day, plan, 4);
        T(n == 1 && plan[0] == 0 && !r2_share_live(e[0], t0 + day) && r2_share_live(e[1], t0 + day));
        n = r2_plan_expired(e, 4, t0 + 8 * day, plan, 4);
        T(n == 2 && plan[0] == 0 && plan[1] == 1);
    }

    // The Space bar: the bucket's links oldest first, an uploader's left out, and which go for a limit
    {
        static R2Share shown[4];
        u8 goes[4];
        s[3].host = HOST_CUSTOM;
        i32 m = r2_evict_plan(s, 4, 4 * R2_GB, 0, 0, goes, shown, 4);
        T(m == 3 && shown[0].uploaded_us == 100 && shown[1].uploaded_us == 101 && shown[2].uploaded_us == 102);
        T(goes[0] && !goes[1] && !goes[2]); // 2 + 2 + 2 over 4: the oldest goes
        m = r2_evict_plan(s, 4, 6 * R2_GB, 0, 0, goes, shown, 4);
        T(m == 3 && !goes[0] && !goes[1] && !goes[2]);
        m = r2_evict_plan(s, 4, 6 * R2_GB, 0, R2_GB, goes, shown, 4); // untracked files count too
        T(goes[0] && !goes[1] && !goes[2]);
        m = r2_evict_plan(s, 4, 6 * R2_GB, 4 * R2_GB, 0, goes, shown, 4); // and a link to come
        T(goes[0] && goes[1] && !goes[2]);
        m = r2_evict_plan(s, 4, R2_GB, 2 * R2_GB, 0, goes, shown, 4); // a link to come alone over: none go
        T(m == 3 && !goes[0] && !goes[1] && !goes[2]);
        T(r2_evict_plan(s, 4, R2_GB, 0, 0, goes, shown, 2) == 2);
        s[3].host = HOST_R2;
    }

    {
        // Uploaders switched on and off by name, once each
        char kept[256];
        str_set(kept, g_app.config.link_uploaders);
        g_app.config.link_uploaders[0] = 0;
        link_uploader_set("mine", true);
        link_uploader_set("other", true);
        link_uploader_set("mine", true);
        T(!strcmp(g_app.config.link_uploaders, "mine,other") && link_host_on("other") && !link_host_on("x"));
        link_uploader_set("mine", false);
        link_uploader_set("mine", false);
        T(!strcmp(g_app.config.link_uploaders, "other") && !link_host_on("mine"));
        T(!uploader_remove("") && !uploader_remove("../x"));
        str_set(g_app.config.link_uploaders, kept);
    }
    R2Share live = {};
    T(r2_share_live(live));
    live.paused = 1;
    T(!r2_share_live(live));

    // The month's cap: reached at 90%, never before the reads are known; the analytics asked more often past half of
    // it, and sooner while the reads climb fast
    T(!r2_capped(7199999, 8000000) && r2_capped(7200000, 8000000) && r2_capped(20000000, 8000000));
    T(!r2_capped(-1, 8000000));
    T(r2_usage_every(-1, 8000000, 0) == R2_USAGE_EVERY_US && r2_usage_every(3999999, 8000000, 0) == R2_USAGE_EVERY_US);
    T(r2_usage_every(4000000, 8000000, 0) == R2_USAGE_NEAR_US && R2_USAGE_NEAR_US < R2_USAGE_EVERY_US);
    T(r2_usage_every(1000000, 8000000, 1) == R2_USAGE_EVERY_US);           // slow: the usual 15 minutes
    T(r2_usage_every(1000000, 8000000, 4000) == 6200000ll * 1000000 / 4000 / 3); // 1550 s to the line: a third
    T(r2_usage_every(7000000, 8000000, 5000) == R2_USAGE_MIN_US);          // never more than once a minute
    T(r2_usage_every(-1, 8000000, 5000) == R2_USAGE_EVERY_US);             // no count: no hurry worked out

    // Stress: a link goes viral. It is read `rate` times a second from t = 0 on top of the account's `start` reads,
    // Cloudflare's analytics show it `lag` seconds late, and Rekodr reads them whenever r2_usage_every says, the first
    // time `phase` seconds in. Returns the account's real reads when the cap pauses every link. Reads of a paused
    // link (404s) aren't counted here: links served through Rekodr's cache stop reaching the bucket.
    auto viral = [](i64 start, i64 rate, i64 lag, i64 phase, i64 cap) -> i64 {
        i64 t = phase, prev_t = -1, prev_seen = 0;
        for (i32 i = 0; i < 1000000; i++) {
            i64 seen = start + rate * (t > lag ? t - lag : 0);
            if (r2_capped(seen, cap)) return start + rate * t;
            f64 r = prev_t >= 0 && t > prev_t ? (f64)(seen - prev_seen) / (f64)(t - prev_t) : 0;
            prev_t = t;
            prev_seen = seen;
            t += r2_usage_every(seen, cap, r) / 1000000;
        }
        return -1;
    };
    {
        // With the analytics 15 minutes late, from any count and any moment between reads: up to 2500 reads a second
        // (216 million a day) at the default cap, 1500 at the largest, paused inside the free 10 million
        i64 worst = 0;
        const i64 caps[] = {8000000, 9000000}, rates[] = {10, 100, 500, 1000, 1500, 2000, 2500};
        for (i64 cap : caps)
            for (i64 rate : rates) {
                const i64 starts[] = {0, 3000000, 3900000, 6000000, cap - cap / 10 - 1};
                for (i64 start : starts)
                    for (i64 phase = 0; phase < R2_USAGE_EVERY_US / 1000000; phase += 60) {
                        if (cap > 8000000 && rate > 1500) continue;
                        i64 got = viral(start, rate, 900, phase, cap);
                        if (got > worst) worst = got;
                        T(got > 0 && got < R2_FREE_B);
                    }
            }
        T(worst > 9000000); // the fastest links come close: the test means something
        // Past that, the lag alone outruns the room left: 4000 a second for 15 minutes is 3.6 million reads
        T(viral(6000000, 4000, 900, 0, 8000000) > R2_FREE_B);
        // With analytics 5 minutes late, 5000 a second is still paused in time at the default cap
        T(viral(3900000, 5000, 300, 0, 8000000) < R2_FREE_B);
    }

    // Stress: an account already at the cap (its other buckets' reads count too). Every live link pauses for it,
    // busiest or not; ones paused by hand or for their own reads stay as they are, and none comes back until the
    // month's reads are under it again.
    {
        R2Share links[6] = {};
        for (R2Share &s : links) s.host = HOST_R2;
        links[1].plays_24h = 1000000;
        links[2].paused = 1;
        links[3].paused = 2;
        links[3].pause_us = now_us();
        links[4].paused = 3;
        links[5].removed = true;
        i64 today = r2_day(now_us());
        bool capped = r2_capped(7200000, 8000000);
        T(r2_auto_action(links[0], 50, capped, today) == 3 && r2_auto_action(links[1], 50, capped, today) == 3);
        T(r2_auto_action(links[2], 50, capped, today) == 0 && r2_auto_action(links[3], 50, capped, today) == 0);
        T(r2_auto_action(links[4], 50, capped, today) == 0 && r2_auto_action(links[5], 50, capped, today) == 0);
        T(r2_auto_action(links[3], 50, capped, today + 1) == 0); // the next day, still under the cap's pause
        T(r2_auto_action(links[4], 50, false, today) == -1);   // the 1st: the cap's pauses come back
    }

    // A bucket that can't take a link says why; the link isn't passed to a free host
    T(!r2_refuses(true, false, true, true, false));
    T(strstr(r2_refuses(true, false, true, true, true), "R2 charges"));
    T(r2_refuses(false, false, true, true, false) && strstr(r2_refuses(false, false, true, true, false), "keys"));
    T(r2_refuses(true, true, true, true, false) && strstr(r2_refuses(true, true, true, true, false), "until the 1st"));
    T(r2_refuses(true, false, false, true, false) &&
      strstr(r2_refuses(true, false, false, true, false), "read your Cloudflare usage"));
    T(r2_refuses(true, false, true, false, false) &&
      strstr(r2_refuses(true, false, true, false, false), "read your Cloudflare billing"));
    // A bucket on Infrequent Access stops links, after charges; the month's writes near the free million wait
    T(r2_refuses(true, false, true, true, false, false, true) == R2_IA_STOP);
    T(strstr(r2_refuses(true, false, true, true, true, false, true), "R2 charges"));
    T(strstr(r2_refuses(true, false, true, true, false, false, false, true), "month's free writes"));
    T(!r2_writes_capped(-1) && !r2_writes_capped(899999) && r2_writes_capped(900000));
    // The day's share of a month's allowance, as the Worker's dayAllowed (clips/test.mjs has the same numbers): what's
    // left over the days left, up to 3 shares on or under an even pace, never past the month
    {
        auto may = [](i32 d) { return ((i64)1809172800 + (i64)(d - 1) * 86400) * 1000000; }; // 2027-05-<d> 12:00 UTC
        i32 mday = 0, mdays = 0;
        T(r2_utc_day(may(31), &mday, &mdays) == 20270531 && mday == 31 && mdays == 31);
        T(r2_utc_day(((i64)1835438400) * 1000000, &mday, &mdays) == 20280229 && mdays == 29); // a leap February
        T(r2_day_allowed(900000, 0, may(1)) == 87096);
        T(r2_day_allowed(900000, 100000, may(11)) == 214285);
        T(r2_day_allowed(900000, 400000, may(11)) == 423809);
        T(r2_day_allowed(900000, 880000, may(31)) == 900000 && r2_day_allowed(900000, 900000, may(5)) == 900000);
        T(!r2_day_out(423808, 400000, 900000, may(11)) && r2_day_out(423809, 400000, 900000, may(11)));
        T(!r2_day_out(-1, 400000, 900000, may(11)) && !r2_day_out(500000, -1, 900000, may(11)));
        // past it, links wait for the day with the plain words, after the month's own stops
        T(!strcmp(r2_refuses(true, false, true, true, false, false, false, false, true), R2_DAY_SHARE));
        T(strstr(r2_refuses(true, true, true, true, false, false, false, false, true), "until the 1st"));
    }
    // Infrequent Access from Cloudflare's answers about the bucket and its rules: either names it, or it's unknown
    // when one of them wasn't read
    const char *std_bucket = "{\"result\":{\"name\":\"clips\",\"storage_class\":\"Standard\"}}";
    const char *ia_bucket = "{\"result\":{\"name\":\"clips\",\"storage_class\":\"InfrequentAccess\"}}";
    const char *no_rules = "{\"result\":{\"rules\":[]}}";
    const char *ia_rules = "{\"result\":{\"rules\":[{\"id\":\"cold\",\"storageClassTransitions\":[{\"condition\":"
                           "{\"type\":\"Age\",\"maxAge\":2592000},\"storageClass\":\"InfrequentAccess\"}]}]}}";
    T(r2_ia_from(200, std_bucket, 200, no_rules) == 0);
    T(r2_ia_from(200, ia_bucket, 200, no_rules) == 1 && r2_ia_from(200, std_bucket, 200, ia_rules) == 1);
    T(r2_ia_from(200, std_bucket, 403, "") == -1 && r2_ia_from(0, "", 200, no_rules) == -1);
    T(r2_ia_from(403, "", 200, ia_rules) == 1);
    // A key Cloudflare turned away or a gone bucket: one action, ahead of billing, charges and reads
    T(r2_refuses(true, false, false, false, true, true) == R2_SIGN_IN_AGAIN);
    T(strstr(R2_SIGN_IN_AGAIN, "Sign in to Cloudflare again"));
    T(r2_api_rejected(401, "") &&
      r2_api_rejected(403, "{\"errors\":[{\"code\":10000,\"message\":\"Authentication error\"}]}"));
    T(!r2_api_rejected(403, "{\"errors\":[{\"code\":7003,\"message\":\"Could not route\"}]}"));
    T(!r2_api_rejected(500, "") && !r2_api_rejected(200, ""));
    T(r2_background(R2_T_USAGE) && r2_background(R2_T_WORKER) && r2_background(R2_T_REPAGE) &&
      r2_background(R2_T_CLEANUP));
    T(!r2_background(R2_T_UPLOAD) && !r2_background(R2_T_SETUP) && !r2_background(R2_T_SIGNIN) &&
      !r2_background(R2_T_PAUSE) && !r2_background(R2_T_DELETE));
    T(r2_refuses(true, false, true, true, true) && strstr(r2_refuses(true, false, true, true, true), "$0.01 or more"));
    T(strstr(r2_refuses(true, true, false, false, true), "R2 charges")); // charges say so over everything else
    // Billing is known for 3 days after it's read, never before the first read
    {
        i64 now = 1795000000000000;
        T(!r2_billing_fresh(0, now) && r2_billing_fresh(now - R2_BILLING_EVERY_US, now));
        T(r2_billing_fresh(now - R2_BILLING_STALE_US, now) && !r2_billing_fresh(now - R2_BILLING_STALE_US - 1, now));
    }
    // The budget alert: found by its name; a cent, by email, and the address escaped
    {
        T(r2_has_alert("{\"result\":[{\"name\":\"Other\"},{\"name\":\"" APP_NAME ": any charge\"}]}"));
        T(!r2_has_alert("{\"result\":[{\"name\":\"Other\"}]}") && !r2_has_alert("{\"result\":[]}"));
        char body[1024], v[64];
        r2_alert_body(body, sizeof body, "a\"b@example.com");
        i64 n = (i64)strlen(body);
        T(json_path(body, n, "alert_type", v, sizeof v) && !strcmp(v, "billing_budget_alert"));
        T(json_path(body, n, "filters.total_spend_dollars[0]", v, sizeof v) && !strcmp(v, "0.01"));
        T(json_path(body, n, "mechanisms.email[0].id", v, sizeof v) && !strcmp(v, "a\"b@example.com"));
    }
    // Billable Usage: the R2 rows' costs summed (rows as Cloudflare sends them); a cent or more stops links
    {
        const char *free_rows =
            "{\"result\":[{\"ServiceFamilyName\":\"R2\",\"ServiceName\":\"R2 Data Storage (First 10GB-Month included)\","
            "\"ConsumedQuantity\":0.0771698724,\"PricingQuantity\":0,\"CumulatedPricingQuantity\":0,\"ListCost\":0,"
            "\"EffectiveCost\":0,\"BilledCost\":0,\"ChargeClass\":null},{\"ServiceFamilyName\":\"Workers\","
            "\"PricingQuantity\":3,\"BilledCost\":0.3}],\"success\":true,\"errors\":[]}";
        T(r2_parse_charges(free_rows) == 0 && r2_parse_charges("{\"result\":[],\"success\":true}") == 0);
        // a fraction of a cent doesn't stop links; rows that reach a cent together do
        f64 tiny = r2_parse_charges("{\"result\":[{\"ServiceFamilyName\":\"R2\",\"PricingQuantity\":0.002,"
                                    "\"BilledCost\":0.000009}]}");
        T(fabs(tiny - 0.000009) < 1e-12 && !r2_charges_stop(tiny));
        f64 two = r2_parse_charges("{\"result\":[{\"ServiceFamilyName\":\"R2\",\"BilledCost\":0.00375},"
                                   "{\"ServiceFamilyName\":\"Workers\",\"BilledCost\":5},"
                                   "{\"ServiceFamilyName\":\"R2\",\"EffectiveCost\":0.00625}]}");
        T(fabs(two - 0.01) < 1e-12 && r2_charges_stop(two) && !r2_charges_stop(0.00375));
        T(r2_charges_stop(0.07) && !r2_charges_stop(0.0099));
    }
    // The month's reads are known for 3 hours after they're read, never before the first read
    {
        i64 now = 1795000000000000;
        T(!r2_usage_fresh(0, now) && r2_usage_fresh(now - 3600000000ll, now));
        T(r2_usage_fresh(now - R2_USAGE_STALE_US, now) && !r2_usage_fresh(now - R2_USAGE_STALE_US - 1, now));
    }

    // Automatic pause: a link read too often in 24 hours, every link near the cap; not one resumed by hand today
    i64 paused_at = 1795000000000000; // 2026-11-18
    i64 day = r2_day(paused_at), next = r2_day(paused_at + 86400000000LL);
    T(day > 0 && next == day + 1 && r2_day(0) == -1);
    R2Share ap = {};
    ap.host = HOST_R2;
    ap.plays_24h = 50;
    T(r2_auto_action(ap, 50, false, day) == 2 && r2_auto_action(ap, 51, false, day) == 0);
    T(r2_auto_action(ap, 0, false, day) == 0);
    T(r2_auto_action(ap, 0, true, day) == 3 && r2_auto_action(ap, 50, true, day) == 3);
    ap.pause_us = paused_at; // resumed by hand today: the rate waits until tomorrow, the cap doesn't
    T(r2_auto_action(ap, 50, false, day) == 0 && r2_auto_action(ap, 50, true, day) == 3);
    T(r2_auto_action(ap, 50, false, next) == 2);
    ap.paused = 2; // paused for its rate today: back tomorrow, unless the cap holds it
    T(r2_auto_action(ap, 50, false, day) == 0 && r2_auto_action(ap, 50, false, next) == -1);
    T(r2_auto_action(ap, 50, true, next) == 0);
    ap.paused = 3; // paused for the cap: back when the month's reads are under it
    T(r2_auto_action(ap, 50, true, next) == 0 && r2_auto_action(ap, 50, false, day) == -1);
    ap.paused = 1;
    T(r2_auto_action(ap, 50, false, next) == 0 && r2_auto_action(ap, 50, true, next) == 0); // by hand: stays
    ap.paused = 0;
    ap.moving = true;
    T(r2_auto_action(ap, 1, true, 1) == 0);
    ap.moving = false;
    ap.host = HOST_CUSTOM;
    T(r2_auto_action(ap, 1, true, 1) == 0);

    char rd[24];
    r2_fmt_reads(950, rd, sizeof rd);
    T(!strcmp(rd, "950"));
    r2_fmt_reads(12345, rd, sizeof rd);
    T(!strcmp(rd, "12 K"));
    r2_fmt_reads(1234567, rd, sizeof rd);
    T(!strcmp(rd, "1.2 M"));
    r2_fmt_reads(10000000, rd, sizeof rd);
    T(!strcmp(rd, "10 M"));

    // Custom uploaders (.sxcu): what's read, what's refused, and links made from answers
    const char *sx = "{\"Version\":\"16.0.1\",\"Name\":\"My host\",\"DestinationType\":\"ImageUploader, FileUploader\","
                     "\"RequestMethod\":\"POST\",\"RequestURL\":\"https://up.example.com/api\","
                     "\"Parameters\":{\"key\":\"a b\"},\"Headers\":{\"Authorization\":\"Bearer x\"},"
                     "\"Body\":\"MultipartFormData\",\"Arguments\":{\"name\":\"{filename}\",\"n\":5},"
                     "\"FileFormName\":\"file\",\"URL\":\"{json:files[1].url}\"}";
    static Uploader up;
    char why[256];
    T(uploader_parse(sx, (i64)strlen(sx), &up, why, sizeof why));
    T(!strcmp(up.name, "My host") && !strcmp(up.method, "POST") && !strcmp(up.form_name, "file"));
    T(!strcmp(up.url, "https://up.example.com/api?key=a%20b"));
    T(up.count[0] == 1 && !strcmp(up.pairs[0][0][0], "Authorization") && !strcmp(up.pairs[0][0][1], "Bearer x"));
    T(up.count[1] == 1 && !strcmp(up.pairs[1][0][1], "clip.mp4")); // the number isn't a string: left out
    const char *bin = "{\"RequestMethod\":\"PUT\",\"RequestURL\":\"https://x.example/{filename}\",\"Body\":\"Binary\"}";
    T(uploader_parse(bin, (i64)strlen(bin), &up, why, sizeof why) && !up.form_name[0] && !strcmp(up.method, "PUT"));
    const char *insecure = "{\"RequestURL\":\"http://x.example/\",\"FileFormName\":\"f\"}";
    T(!uploader_parse(insecure, (i64)strlen(insecure), &up, why, sizeof why) && strstr(why, "https"));
    const char *rx = "{\"RequestURL\":\"https://x.example/\",\"FileFormName\":\"f\",\"URL\":\"{regex:(.*)}\"}";
    T(!uploader_parse(rx, (i64)strlen(rx), &up, why, sizeof why));
    const char *js = "{\"Body\":\"JSON\",\"RequestURL\":\"https://x.example/\"}";
    T(!uploader_parse(js, (i64)strlen(js), &up, why, sizeof why));
    {
        // Headers that wouldn't fit what's sent are refused, as are too many, too long or with a line break
        static char hx[16384];
        i32 hn = snprintf(hx, sizeof hx, "{\"RequestURL\":\"https://x.example/\",\"Body\":\"Binary\",\"Headers\":{");
        for (i32 i = 0; i < 12; i++)
            hn += snprintf(hx + hn, sizeof hx - hn, "%s\"H%02d%0250d\":\"%0255d\"", i ? "," : "", i, 0, 0);
        snprintf(hx + hn, sizeof hx - hn, "}}");
        T(!uploader_parse(hx, (i64)strlen(hx), &up, why, sizeof why) && strstr(why, "too long"));
        hn = snprintf(hx, sizeof hx, "{\"RequestURL\":\"https://x.example/\",\"Body\":\"Binary\",\"Headers\":{");
        for (i32 i = 0; i < 13; i++) hn += snprintf(hx + hn, sizeof hx - hn, "%s\"H%d\":\"v\"", i ? "," : "", i);
        snprintf(hx + hn, sizeof hx - hn, "}}");
        T(!uploader_parse(hx, (i64)strlen(hx), &up, why, sizeof why) && strstr(why, "more than 12"));
        snprintf(hx, sizeof hx, "{\"RequestURL\":\"https://x.example/\",\"Body\":\"Binary\",\"Headers\":{\"H\":\"%0256d\"}}", 0);
        T(!uploader_parse(hx, (i64)strlen(hx), &up, why, sizeof why) && strstr(why, "256"));
        const char *crlf = "{\"RequestURL\":\"https://x.example/\",\"Body\":\"Binary\",\"Headers\":{\"H\":\"a\rX-Evil: 1\"}}";
        T(!uploader_parse(crlf, (i64)strlen(crlf), &up, why, sizeof why) && strstr(why, "character"));
        // Twelve headers that fit are kept
        hn = snprintf(hx, sizeof hx, "{\"RequestURL\":\"https://x.example/\",\"Body\":\"Binary\",\"Headers\":{");
        for (i32 i = 0; i < 12; i++)
            hn += snprintf(hx + hn, sizeof hx - hn, "%s\"H%02d%080d\":\"%080d\"", i ? "," : "", i, 0, 0);
        snprintf(hx + hn, sizeof hx - hn, "}}");
        T(uploader_parse(hx, (i64)strlen(hx), &up, why, sizeof why) && up.count[0] == 12);
    }

    char link[256];
    const char *ans = "{\"ok\":true,\"files\":[{\"url\":\"https://a/1\"},{\"url\":\"https://a/2.mp4\",\"n\":[1,2]}]}";
    T(uploader_result("{json:files[1].url}", ans, link, sizeof link) && !strcmp(link, "https://a/2.mp4"));
    T(uploader_result("$json:files[0].url$?x", ans, link, sizeof link) && !strcmp(link, "https://a/1?x"));
    T(!uploader_result("{json:files[2].url}", ans, link, sizeof link));
    T(uploader_result("", "  https://h/x.mp4\n", link, sizeof link) && !strcmp(link, "https://h/x.mp4"));
    T(uploader_result("https://h/{response}", "abc\n", link, sizeof link) && !strcmp(link, "https://h/abc"));
    T(json_path("[{\"link\":\"q\"}]", 15, "[0].link", link, sizeof link) && !strcmp(link, "q"));

    // History file round trip, a tab in a title made a space
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path file = {};
    swprintf(file.s, MAX_PATH, L"%srekodr-tests-%lu-shares.tsv", temp, GetCurrentProcessId());
    static R2Share w[2], r[4];
    w[0] = {};
    str_set(w[0].key, "rekodr/abcdefghijklmnop/clip.mp4");
    str_set(w[0].url, "https://x/abc.mp4?v=2");
    str_set(w[0].title, "ace\tround");
    str_set(w[0].game, "Valorant");
    str_set(w[0].path, "C:\\Clips\\ace round.mp4");
    w[0].bytes = 123456789012;
    w[0].uploaded_us = 1700000000000000;
    w[0].version = 2;
    w[0].lib_key = 18446744073709551615ull;
    w[1] = {};
    str_set(w[1].key, "def.mp4");
    w[1].removed = true;
    w[0].lost = true;
    w[1].version = 1;
    w[1].host = HOST_CUSTOM;
    w[0].paused = 2;
    w[0].pause_us = 1795000000000000;
    w[0].page_w = 1920;
    w[0].page_h = 1080;
    w[0].social = 1;
    w[0].social_w = 1280;
    w[0].social_h = 720;
    w[0].seconds = 125.5f;
    w[0].preview = 60;
    w[0].expires_us = 1700604800000000;
    snprintf(w[0].marks, sizeof w[0].marks, "12.400 First kill%c17.000 Ace", R2_MARK_SEP);
    w[1].social = -1;
    T(r2_history_write(file, w, 2));
    T(r2_history_read(file, r, 4) == 2);
    T(!strcmp(r[0].key, w[0].key) && !strcmp(r[0].url, w[0].url) && !strcmp(r[0].title, "ace round"));
    T(!strcmp(r[0].game, "Valorant") && !strcmp(r[0].path, w[0].path) && r[0].bytes == w[0].bytes);
    T(r[0].uploaded_us == w[0].uploaded_us && !r[0].removed && r[0].lost && !r[1].lost && r[0].version == 2);
    T(r[0].lib_key == w[0].lib_key && r[1].removed && !strcmp(r[1].key, "def.mp4"));
    T(r[0].host == HOST_R2 && r[1].host == HOST_CUSTOM);
    T(r[0].paused == 2 && r[0].pause_us == w[0].pause_us && !r[1].paused);
    T(r[0].plays_today == -1 && r[0].plays_month == -1 && r[0].plays_24h == -1);
    T(r[0].page_w == 1920 && r[0].page_h == 1080 && !r[1].page_w && !r[1].page_h);
    T(r[0].social == 1 && r[0].social_w == 1280 && r[0].social_h == 720 && r[0].seconds == 125.5f);
    T(r[0].preview == 60 && !strcmp(r[0].marks, w[0].marks) && !r[1].marks[0]);
    T(r[1].social == -1 && !r[1].social_w);
    T(r[0].expires_us == w[0].expires_us && !r[1].expires_us);
    // A row with a field more or less than the history has is refused, never read shifted
    {
        FILE *g = _wfopen(file.s, L"ab");
        fputs("k.mp4\t1\t0\t0\t5\t1\t0\t0\t0\t\t0\t0\t0\t\t\t\t\t0\t0\t0\t0\t3.5\t0\t\n", g); // 24
        fputs("k.mp4\t1\t0\n", g);
        fclose(g);
        T(r2_history_read(file, r, 4) == 2);
    }
    // The pages written again when a game's emoji changes: those in the bucket, paused ones too; not a link with no
    // page, one removed, one being paused, one of no game or an uploader's
    R2Share e = w[0];
    T(r2_emoji_page(e) && e.paused);
    e.moving = true;
    T(!r2_emoji_page(e));
    e = w[0], e.page_w = 0;
    T(!r2_emoji_page(e));
    e = w[0], e.removed = true;
    T(!r2_emoji_page(e));
    e = w[0], e.game[0] = 0;
    T(!r2_emoji_page(e));
    e = w[0], e.host = HOST_CUSTOM;
    T(!r2_emoji_page(e));
    // A refreshed answer against the one kept: another emoji, a first one or one taken away is a change; the same
    // one, other art with the same emoji and a game's first answer are not
    auto differs = [](const char *old, const char *now) {
        return art_emoji_differs(old, old ? (i64)strlen(old) : 0, now, (i64)strlen(now));
    };
    const char *e1 = "{\"v\":\"a\",\"art\":{\"icon\":\"x\"},\"emoji\":\"<:g_s5:11>\"}";
    const char *e2 = "{\"v\":\"b\",\"art\":{\"icon\":\"y\"},\"emoji\":\"<:g_s5:22>\"}";
    const char *e1b = "{\"v\":\"c\",\"art\":{\"icon\":\"z\"},\"emoji\":\"<:g_s5:11>\"}";
    const char *e0 = "{\"v\":\"d\",\"art\":{\"icon\":\"x\"},\"emoji\":null}";
    T(differs(e1, e2) && differs(e0, e1) && differs(e1, e0) && differs(e1, "{}"));
    T(!differs(e1, e1) && !differs(e1, e1b) && !differs(e0, "{}") && !differs(0, e1) && !differs(0, e0));
    T(!differs("{\"emoji\":\"not one\"}", e0) && differs("{\"emoji\":\"not one\"}", e2));
    DeleteFileW(file.s);

    // Preview pages: the page beside the clip's folder, the picture in it, at most 1280 wide and even
    char pkey[R2_KEY_MAX];
    r2_page_key("rekodr/abcdefghijklmnop/clip.mp4", pkey);
    T(!strcmp(pkey, "rekodr/abcdefghijklmnop"));
    r2_thumb_key("rekodr/qrstuvwxyzabcdef/clip.mp4", pkey);
    T(!strcmp(pkey, "rekodr/qrstuvwxyzabcdef/thumb.jpg"));
    i32 tw, th;
    r2_thumb_size(1920, 1080, &tw, &th);
    T(tw == 1280 && th == 720);
    r2_thumb_size(2560, 1440, &tw, &th);
    T(tw == 1280 && th == 720);
    r2_thumb_size(853, 480, &tw, &th);
    T(tw == 852 && th == 480);
    r2_thumb_size(0, 1080, &tw, &th);
    T(!tw && !th);

    static const u8 past_ascii[] = {'c', 'a', 'f', 0xc3, 0xa9, ' ', 0xf0, 0x9f, 0x8e, 0xae, 0x01, 0}; // e-acute, a pad, a control
    // The shared player: Onest in it, the look, the controls, the Rekodr line, and every event icon once in its sheet
    {
        static char js[R2_PLAYER_CAP];
        i32 jn = r2_player_js(js, sizeof js);
        T(jn > 0 && jn == (i32)strlen(js) && starts_with(js, "(function(){var R2CSS=\"@font-face{font-family:Onest;"));
        bool js_ascii = true;
        for (i32 i = 0; i < jn; i++) js_ascii = js_ascii && (u8)js[i] < 0x80 && (js[i] != '\n' || i == jn - 1);
        T(js_ascii && strstr(js, "src:url(data:font/woff2;base64,d09GMg") && !strstr(js, "fonts.g"));
        T(strstr(js, "font:14px/1.5 Onest,\\\"Segoe UI\\\",system-ui,sans-serif"));
        T(strstr(js, "calc((100svh - var(--room)) * var(--w) / var(--h))") && strstr(js, "v.volume=+this.value"));
        T(strstr(js, "/[#&]t=([0-9:.]+)/.exec(location.hash)") && strstr(js, "background:var(--accent)"));
        // The time goes in the address paused, without history; the picture's menu; no zoom readout on it
        T(strstr(js, "u+='#t='+t.toFixed(3)") && strstr(js, "history.replaceState(") && !strstr(js, "pushState"));
        T(strstr(js, ">Copy frame</button>") && strstr(js, ">Reset zoom</button>") && strstr(js, "1.25:1/1.25") &&
          !strstr(js, "id=\\\"zt\\\"") && !strstr(js, "class=\\\"tag\\\""));
        T(strstr(js, "<a class=\\\"via\\\" href=\\\"https://github.com/CalvBot/Rekodr\\\"><svg viewBox=\\\"0 0 607 607\\\"") &&
          strstr(js, "</svg><b>Rekodr</b></a>") && !strstr(js, ">via "));
        T(strstr(js, "<i class=\\\"big\\\" id=\\\"bp\\\">") && strstr(js, "$('bp').hidden=true},{once:true}"));
        T(strstr(js, "<input id=\\\"vl\\\" type=\\\"range\\\" min=\\\"0\\\" max=\\\"1\\\"") && strstr(js, "aria-label=\\\"Copy link\\\""));
        const char *kill = strstr(js, "<symbol id=\\\"ei-kill\\\" viewBox=\\\"0 0 14 14\\\"><circle stroke=\\\"currentColor\\\" "
                                      "fill=\\\"none\\\" cx=\\\"7\\\" cy=\\\"7\\\" r=\\\"4\\\" stroke-width=\\\"2\\\"/>");
        T(kill && !strstr(kill + 20, "id=\\\"ei-kill\\\"") && strstr(js, "<symbol id=\\\"ei-dot\\\""));
        T(strstr(js, "$('ei-'+m[2])?m[2]:'dot'") && strstr(js, "done()})()\n"));
        T(r2_player_js(js, 1024) == 0);
    }
    // A page marker: its icon from the detail (a kill by its weapon's class, a headshot), the weapon after the note
    char me[400];
    r2_mark_entry(9.862, "Kill", "event=kill;weapon=MP-133 12ga shotgun;name=Someone", me, sizeof me);
    T(!strcmp(me, "9.862 shotgun MP-133 12ga shotgun kill"));
    r2_mark_entry(1, "Headshot", "event=kill;area=head;weapon=ak47", me, sizeof me);
    T(!strcmp(me, "1.000 headshot ak47 headshot"));
    r2_mark_entry(1, "MPX kill on Scav", "event=kill;weapon=MPX;side=Scav", me, sizeof me);
    T(!strcmp(me, "1.000 smg MPX kill on Scav"));
    r2_mark_entry(2, "Kill (AK-74N)", "event=kill;weapon=AK-74N", me, sizeof me);
    T(!strcmp(me, "2.000 assault-rifle Kill (AK-74N)"));
    r2_mark_entry(3, "", "", me, sizeof me);
    T(!strcmp(me, "3.000 - Marker"));
    r2_mark_entry(4, "Raid start (Customs)", "event=raid_start;span=raid", me, sizeof me);
    T(!strcmp(me, "4.000 raid-start Raid start (Customs)"));
    // every icon has its SVG, and small; an unknown name has none
    for (i32 i = 1; i < EVI_COUNT; i++) {
        char key[32], svg[2048];
        evi_key((EvIcon)i, key, sizeof key);
        i32 sn = evi_svg(key, svg, sizeof svg);
        T(sn > 20 && sn < 1200 && sn == (i32)strlen(svg) && !strchr(svg, '\''));
    }
    char nosvg[64];
    T(!evi_svg("nope", nosvg, sizeof nosvg) && !evi_svg("", nosvg, sizeof nosvg) && !evi_svg("death", nosvg, 16));
    T(evi_key_at(1, nosvg, sizeof nosvg) && !evi_key_at(EVI_COUNT, nosvg, sizeof nosvg) && !evi_key_at(0, nosvg, 8));
    // an icon for the page: a PNG scaled to R2_ICON_PX, in base64
    {
        static char data[32768];
        Path png = test_repo_file(L"assets\\icons\\rekodr.png");
        bool made = r2_icon_data(png, data, sizeof data);
        if (!made) printf("  r2_icon_data %ls: %s\n", png.s, g_r2_icon_why);
        T(made && starts_with(data, "data:image/png;base64,iVBORw0KGgo"));
        T(strlen(data) < 24000 && !strchr(data, '"'));
        T(!r2_icon_data(png, data, 64) && !data[0]);
        // the art behind a page: small and grey
        made = r2_icon_data(png, data, sizeof data, R2_ART_PX, true);
        if (!made) printf("  r2_icon_data %ls grey: %s\n", png.s, g_r2_icon_why);
        T(made && starts_with(data, "data:image/png;base64,iVBORw0KGgo"));
        Path none = test_repo_file(L"assets\\icons\\none.png");
        T(!r2_icon_data(none, data, sizeof data));
    }
    // The accent's ink: white on the default and darker picks, the page's near-black on light ones
    T(ink_on(ACCENT_DEFAULT) == 0xffffff && ink_on(0x4f8cff) == 0xffffff && ink_on(0xf0434f) == 0xffffff);
    T(ink_on(0xffe066) == COL_BG && ink_on(0xffffff) == COL_BG && ink_on(0x7fffd4) == COL_BG);
    ui_apply_accent(0xffe066);
    T(COL_ACCENT == 0xffe066 && COL_ACCENT_INK == COL_BG && COL_ACCENT_HOVER != COL_ACCENT);
    ui_apply_accent(ACCENT_DEFAULT);
    T(COL_ACCENT == 0x00897b && COL_ACCENT_DOWN == 0x00574b && COL_ACCENT_INK == 0xffffff);
    // The clip links' page data: every part of the page and the card, escaped as JSON, markers as on the page
    {
        EmbedCard dc = {};
        str_set(dc.title, "ace <1>");
        str_set(dc.line, "Valorant");
        str_set(dc.tag, "Preview, first 0:10 of 0:42");
        dc.tag_at = 10;
        dc.icon = dc.buttons = true;
        R2PageParts dp = {"ace - Valorant", 1920, 1080, 640, 360, 1280, 720, "<:val:123>", 10,
                          "12.4 kill First kill\x1f" "17 - x", "data:image/png;base64,AAAA", 0x123456, ""};
        char data[1024];
        i32 dn = r2_page_data(dp, dc, 3, 1, false, data, sizeof data);
        T(dn > 0 && !strcmp(data, "{\"format\":1,\"version\":3,\"social\":1,\"paused\":false,\"buttons\":true,"
                                  "\"title\":\"ace - Valorant\",\"name\":\"ace \\u003c1\\u003e\",\"line\":\"Valorant\","
                                  "\"tag\":\"Preview, first 0:10 of 0:42\",\"at\":10,\"emoji\":\"\\u003c:val:123\\u003e\","
                                  "\"icon\":\"data:image/png;base64,AAAA\",\"art\":\"\",\"w\":1920,\"h\":1080,"
                                  "\"ew\":640,\"eh\":360,\"tw\":1280,\"th\":720,\"accent\":1193046,"
                                  "\"preview\":10.000,\"marks\":[[12.400,\"First kill\",\"kill\"],[17.000,\"x\",\"dot\"]]}"));
        dc.icon = false;
        dn = r2_page_data(dp, dc, 1, -1, true, data, sizeof data);
        T(dn > 0 && strstr(data, "\"emoji\":\"\",") && starts_with(data, "{\"format\":1,\"version\":1,\"social\":-1,\"paused\":true,"));
        T(r2_page_data(dp, dc, 3, 1, false, data, 64) == 0);
        // Coming with a small copy shorter than the clip: its length; one that didn't finish says so
        dp.coming = true;
        dp.len = 42;
        T(r2_page_data(dp, dc, 1, 1, false, data, sizeof data) > 0 && strstr(data, "\"coming\":true,\"len\":42.000,") &&
          !strstr(data, "lost"));
        dp.len = 0;
        T(r2_page_data(dp, dc, 1, 1, false, data, sizeof data) > 0 && !strstr(data, "\"len\""));
        dp.coming = false;
        dp.lost = true;
        T(r2_page_data(dp, dc, 1, 1, false, data, sizeof data) > 0 && strstr(data, "\"lost\":true,") &&
          !strstr(data, "coming"));
        dp.lost = false;
        // The Worker reads this format in full
        char fw[64];
        snprintf(fw, sizeof fw, "\nconst FORMAT = %d;", R2_PAGE_FORMAT);
        char *worker = read_file(L"clips\\worker.js", 0);
        T(worker && strstr(worker, fw));
        free(worker);
    }

    // Discord's card: its title and game line
    EmbedCard card;
    EmbedInput ein = {"ace <\"round\"> *1*", "Valorant", 42, 0, 0, true, 0};
    embed_card(ein, &card);
    T(!strcmp(card.title, ein.title) && !strcmp(card.line, "Valorant") && card.player && card.via
      && !card.accent && card.icon);
    ein.title = "Valorant 2026-11-24 21-04-33";
    embed_card(ein, &card);
    T(!strcmp(card.title, "Valorant") && !strcmp(card.line, "Valorant"));
    str_set(g_app.config.clip_names, SAVE_NAME_DEFAULT);
    g_app.config.clock_24h = true;
    ein.title = "Valorant 21-04 24-11-2026"; // a saved name: when it was saved
    embed_card(ein, &card);
    T(!strcmp(card.title, "24 Nov 2026 21:04") && !strcmp(card.line, "Valorant"));
    ein.title = "ace";
    ein.game = "";
    embed_card(ein, &card);
    T(!strcmp(card.title, "ace") && !card.line[0]);
    char named[64];
    snprintf(named, sizeof named, "ace <\"round\"> *1* %s", (const char *)past_ascii); // e-acute, a pad, a control
    ein = {named, "Valorant", 42, 0, 0, true, 0x112233}; // the accent is the card's edge
    embed_card(ein, &card);
    T(emoji_ok("<:rekodr:1575548227070201897>") && emoji_ok("<:a_1:9>") && emoji_ok("<a:spin:9>"));
    T(!emoji_ok("") && !emoji_ok(0) && !emoji_ok("<:a:1>") && !emoji_ok("<b:ab:1>") && !emoji_ok("<a:a:1>"));
    T(!emoji_ok("<:ab:>") && !emoji_ok("<:ab:1> ") && !emoji_ok("<:a b:1>") && !emoji_ok("<:ab:x1>"));
    T(!emoji_ok("<:abcdefghijabcdefghijabcdefghijabc:1>") && !emoji_ok("<:ab:123456789012345678901>"));

    // A game's emoji is the service's "emoji" for it: null, none or one that isn't an emoji is no emoji
    char eout[64];
    static const char eart[] = "{\"key\":\"d1\",\"art\":{\"icon\":null},\"emoji\":\"<:92127:1575822398433923205>\"}";
    T(art_emoji(eart, (i64)strlen(eart), eout, sizeof eout) && !strcmp(eout, "<:92127:1575822398433923205>"));
    T(!art_emoji("{\"key\":\"d1\",\"emoji\":null}", 25, eout, sizeof eout) && !eout[0]);
    T(!art_emoji("{\"key\":\"d1\",\"art\":{}}", 21, eout, sizeof eout) && !eout[0]);
    T(!art_emoji("{\"emoji\":\":nope:\"}", 18, eout, sizeof eout) && !eout[0]);
    // the style: found by its id, the first when the id is unknown; a preview tags the line
    T(embed_style_count() == 1 && !strcmp(embed_style_id(0), "rekodr") && embed_style_find("rekodr") == 0);
    T(embed_style_find("nope") == -1 && !strcmp(embed_style_name(5), "Rekodr"));
    ein = {"ace", "Valorant", 1500, 210, 0, true, 0};
    embed_card(ein, &card, 0);
    T(!strcmp(card.line, "Valorant") && !strcmp(card.tag, "Preview, first 3:30 of 25:00") && card.player);
    // the tag knows where the preview stops
    T(card.tag_at == 210);
    // a session has the Watch and Download buttons; the file downloads by its name
    ein.session = true;
    embed_card(ein, &card, 0);
    T(card.buttons);
    char dtype[256];
    r2_download_type("", dtype, sizeof dtype);
    T(!strcmp(dtype, "video/mp4"));
    r2_download_type("Overwatch \"late\" 2026-11-24 ", dtype, sizeof dtype);
    T(!strcmp(dtype, "video/mp4\r\nContent-Disposition: attachment; filename=\"Overwatch late 2026-11-24.mp4\""));

    // The page's title: the clip's name, the game and how long it plays; the game alone for a name it can't read
    char pt[128];
    r2_page_title("Overwatch 2026-11-24 21-04-33", "Overwatch", 125, pt, sizeof pt);
    T(!strcmp(pt, "Overwatch, 2 minutes"));
    g_app.config.clock_24h = true;
    r2_page_title("Overwatch 21-04 24-11-2026", "Overwatch", 125, pt, sizeof pt);
    T(!strcmp(pt, "24 Nov 2026 21:04 - Overwatch, 2 minutes"));
    r2_page_title("", "Overwatch", 1, pt, sizeof pt);
    T(!strcmp(pt, "Overwatch, 1 second"));
    r2_page_title("ace round", "Valorant", 42.4, pt, sizeof pt);
    T(!strcmp(pt, "ace round - Valorant, 42 seconds"));
    r2_page_title("ace round", "", 3900, pt, sizeof pt);
    T(!strcmp(pt, "ace round, 1 hour 5 minutes"));
    r2_page_title("", "", 0, pt, sizeof pt);
    T(!strcmp(pt, "Clip"));
    r2_page_title("", "", 7200, pt, sizeof pt);
    T(!strcmp(pt, "Clip, 2 hours"));

    // The social copy: none when the clip fits cards; else the whole clip at 1080p when it fits at the floor, or a
    // preview
    const i64 mb = 1000 * 1000;
    T(r2_social_height(30, 1920, 1080, 60, true, 50 * mb, 150 * mb) == 0);     // ~13 Mbps, under SOCIAL_MAX_KBPS
    T(r2_social_height(30, 1920, 1080, 60, true, 60 * mb, 150 * mb) == 1080);  // ~16 Mbps, over SOCIAL_MAX_KBPS
    T(r2_social_height(30, 2560, 1440, 60, true, 50 * mb, 150 * mb) == 1080);  // too big a picture
    T(r2_social_height(200, 1920, 1080, 60, true, 300 * mb, 150 * mb) == 1080); // ~5.5 Mbps fits
    T(r2_social_height(300, 1920, 1080, 60, true, 900 * mb, 150 * mb) == -1);  // ~3.6 Mbps, under the floor
    T(r2_social_height(300, 640, 360, 30, true, 900 * mb, 150 * mb) == 1080);  // a small picture's floor is lower
    f64 target, least;
    social_kbps(1920, 1080, 60, &target, &least);
    T(target == 12000 && least == 5000);
    social_kbps(2560, 1440, 60, &target, &least); // made at 1080p
    T(target == 12000 && least == 5000);
    social_kbps(1920, 1080, 120, &target, &least); // never over SOCIAL_KBPS
    T(target == 12000 && least == 5000);
    social_kbps(1920, 1080, 30, &target, &least);
    T(target == 8000 && least == 5000);
    social_kbps(640, 360, 30, &target, &least);
    T(target == 1000 && least == 1000);
    char sk[R2_KEY_MAX];
    r2_social_key("rekodr/abcdefghijklmnop/clip.mp4", sk);
    T(!strcmp(sk, "rekodr/abcdefghijklmnop/social.mp4"));

    // The bucket's S3 secret from an API token
    char secret[65];
    r2_token_secret("abc", secret);
    T(!strcmp(secret, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));

    // Cloudflare's answers
    char id[72], msg[128];
    T(r2_parse_verify("{\"result\":{\"id\":\"0123456789abcdef0123456789abcd01\",\"status\":\"active\"},\"success\":true,"
                      "\"errors\":[],\"messages\":[]}",
                      id, sizeof id));
    T(!strcmp(id, "0123456789abcdef0123456789abcd01"));
    T(!r2_parse_verify("{\"result\":{\"id\":\"f267\",\"status\":\"disabled\"}}", id, sizeof id));
    T(r2_cf_error("{\"success\":false,\"errors\":[{\"code\":10006,\"message\":\"The specified bucket does not exist.\"}]}",
                  msg, sizeof msg) == CF_NO_SUCH_BUCKET);
    T(!strcmp(msg, "The specified bucket does not exist."));
    T(r2_cf_error("{\"success\":true,\"errors\":[],\"result\":{}}", msg, sizeof msg) == 0 && !msg[0]);
    char ids[4][40], names[4][128];
    T(r2_parse_accounts("{\"result\":[{\"id\":\"a1\",\"name\":\"Main\",\"settings\":{\"x\":1}},{\"id\":\"b2\",\"name\":\"Other\"}],"
                        "\"success\":true}",
                        ids, names, 4) == 2);
    T(!strcmp(ids[0], "a1") && !strcmp(names[0], "Main") && !strcmp(ids[1], "b2") && !strcmp(names[1], "Other"));
    T(r2_parse_accounts("{\"result\":[],\"success\":true}", ids, names, 4) == 0);
    char value[128];
    T(r2_parse_new_token("{\"result\":{\"id\":\"0123456789abcdef0123456789abcd02\",\"name\":\"rekodr\","
                         "\"value\":\"test-token-value-00000000000000000000000\"},\"success\":true}",
                         id, sizeof id, value, sizeof value));
    T(!strcmp(id, "0123456789abcdef0123456789abcd02") && !strcmp(value, "test-token-value-00000000000000000000000"));
    char group[40];
    T(r2_parse_perm_group("{\"result\":[{\"id\":\"6a01\",\"name\":\"Workers R2 Storage Bucket Item Read\"},"
                          "{\"id\":\"2efd\",\"name\":\"Workers R2 Storage Bucket Item Write\",\"scopes\":[\"a\"]}]}",
                          CF_PERM_BUCKET_READ.name, group, sizeof group));
    T(!strcmp(group, "6a01"));
    T(!r2_parse_perm_group("{\"result\":[{\"id\":\"2efd\",\"name\":\"Other\"}]}", CF_PERM_BUCKET_READ.name, group,
                           sizeof group));
    // Rekodr's own token: reading analytics and billing on the account, nothing else: no Workers, alerts or R2
    {
        char body[1024], acct[COUNT(CF_PERM_ACCOUNT)][40] = {"an", "bi"};
        r2_token_body(body, sizeof body, "acc1", "clips", acct);
        T(!strcmp(body, "{\"name\":\"" APP_NAME " (clips)\",\"policies\":[{\"effect\":\"allow\",\"resources\":"
                        "{\"com.cloudflare.api.account.acc1\":\"*\"},\"permission_groups\":[{\"id\":\"an\"},"
                        "{\"id\":\"bi\"}]}]}"));
        T(!strstr(body, "r2.bucket") && COUNT(CF_PERM_ACCOUNT) == 2);
        for (auto &g : CF_PERM_ACCOUNT) T(!strstr(g.name, "Write"));
        // The budget alert's token, made for one step: notifications and billing on the account
        char perm[COUNT(CF_PERM_ALERT)][40] = {"no", "bi"};
        r2_alert_token_body(body, sizeof body, "acc1", perm);
        T(!strcmp(body, "{\"name\":\"" APP_NAME " budget alert\",\"policies\":[{\"effect\":\"allow\","
                        "\"resources\":{\"com.cloudflare.api.account.acc1\":\"*\"},\"permission_groups\":["
                        "{\"id\":\"no\"},{\"id\":\"bi\"}]}]}"));
        // The view links' token: reading the bucket's files, nothing else
        r2_view_token_body(body, sizeof body, "acc1", "clips", "6a01");
        T(!strcmp(body, "{\"name\":\"" APP_NAME " view links (clips)\",\"policies\":[{\"effect\":\"allow\","
                        "\"resources\":{\"com.cloudflare.edge.r2.bucket.acc1_default_clips\":\"*\"},"
                        "\"permission_groups\":[{\"id\":\"6a01\"}]}]}"));
    }

    // Usage: the latest storage count, and requests by class (DeleteObject is free)
    R2Fetched f;
    T(r2_parse_usage("{\"data\":{\"viewer\":{\"accounts\":[{\"storage\":[{\"max\":{\"payloadSize\":1000,\"metadataSize\":24}}],"
                     "\"ops\":[{\"sum\":{\"requests\":7},\"dimensions\":{\"actionType\":\"PutObject\"}},"
                     "{\"sum\":{\"requests\":3},\"dimensions\":{\"actionType\":\"ListObjects\"}},"
                     "{\"sum\":{\"requests\":40},\"dimensions\":{\"actionType\":\"GetObject\"}},"
                     "{\"sum\":{\"requests\":5},\"dimensions\":{\"actionType\":\"DeleteObject\"}}]}]}},\"errors\":null}",
                     &f));
    T(f.bytes == 1024 && f.class_a == 10 && f.class_b == 40);
    T(r2_parse_usage("{\"data\":{\"viewer\":{\"accounts\":[{\"storage\":[],\"ops\":[]}]}},\"errors\":null}", &f));
    T(f.bytes == 0 && f.class_a == 0 && f.class_b == 0 && f.worker_requests == -1 && f.rekodr_requests == -1);
    // The Workers' requests today: every Worker's, and Rekodr's
    T(r2_parse_usage("{\"data\":{\"viewer\":{\"accounts\":[{\"storage\":[],\"ops\":[],\"workers\":["
                     "{\"sum\":{\"requests\":500},\"dimensions\":{\"scriptName\":\"site\"}},"
                     "{\"sum\":{\"requests\":79000},\"dimensions\":{\"scriptName\":\"rekodr\"}}]}]}}}", &f));
    T(f.worker_requests == 79500 && f.rekodr_requests == 79000);
    T(r2_parse_usage("{\"data\":{\"viewer\":{\"accounts\":[{\"storage\":[],\"ops\":[],\"workers\":[]}]}}}", &f));
    T(f.worker_requests == 0 && f.rekodr_requests == 0);
    // Workers Paid in the subscriptions: a workers rate plan that isn't free; R2's own paid plan isn't it
    T(!r2_parse_workers_paid("{\"result\":[{\"rate_plan\":{\"id\":\"teams_free\"}},"
                             "{\"rate_plan\":{\"id\":\"r2_paid\"}},"
                             "{\"rate_plan\":{\"id\":\"free\",\"scope\":\"zone\"}}],\"success\":true}"));
    T(r2_parse_workers_paid("{\"result\":[{\"rate_plan\":{\"id\":\"r2_paid\"}},"
                            "{\"rate_plan\":{\"id\":\"workers_paid\"}}]}"));
    T(!r2_parse_workers_paid("{\"result\":[{\"rate_plan\":{\"id\":\"workers_free\"}}]}"));
    T(!r2_parse_workers_paid("{\"result\":[],\"success\":true}"));
    T(!r2_parse_usage("{\"data\":null,\"errors\":[{\"message\":\"not authorized\"}]}", &f));
    // The account's reads: Class B requests to every bucket
    T(r2_parse_usage("{\"data\":{\"viewer\":{\"accounts\":[{\"storage\":[],\"ops\":[],\"account\":["
                     "{\"sum\":{\"requests\":900},\"dimensions\":{\"actionType\":\"GetObject\"}},"
                     "{\"sum\":{\"requests\":100},\"dimensions\":{\"actionType\":\"HeadObject\"}},"
                     "{\"sum\":{\"requests\":7},\"dimensions\":{\"actionType\":\"PutObject\"}}]}]}}}",
                     &f));
    T(f.account_reads == 1000 && f.class_b == 0);
    // No "total" in the answer: the account's storage isn't known
    T(f.account_bytes == -1);
    // The account's storage: each bucket's newest count (rows come newest first), added up
    T(r2_parse_usage("{\"data\":{\"viewer\":{\"accounts\":[{\"storage\":[{\"max\":{\"payloadSize\":1000,\"metadataSize\":0}}],"
                     "\"ops\":[],\"total\":["
                     "{\"max\":{\"payloadSize\":1000,\"metadataSize\":0},\"dimensions\":{\"bucketName\":\"rekodr\"}},"
                     "{\"max\":{\"payloadSize\":3000,\"metadataSize\":5},\"dimensions\":{\"bucketName\":\"music\"}},"
                     "{\"max\":{\"payloadSize\":900,\"metadataSize\":0},\"dimensions\":{\"bucketName\":\"rekodr\"}},"
                     "{\"max\":{\"payloadSize\":2000,\"metadataSize\":0},\"dimensions\":{\"bucketName\":\"music\"}}]}]}}}",
                     &f));
    T(f.bytes == 1000 && f.account_bytes == 4005);
    T(r2_parse_usage("{\"data\":{\"viewer\":{\"accounts\":[{\"storage\":[],\"ops\":[],\"total\":[]}]}}}", &f));
    T(f.account_bytes == 0);
    // The cap in force uses the other buckets from the last answer: 4005 - 1000 of them here
    {
        R2Fetched keep_f = g_r2.fetched;
        i64 keep_us = g_r2.usage_us;
        g_r2.fetched = {};
        g_r2.fetched.bytes = 1000;
        g_r2.fetched.account_bytes = 4005;
        g_r2.usage_us = 1;
        T(r2_others_now() == 3005 && r2_cap_now() == r2_space(3005));
        g_r2.fetched.account_bytes = 800; // under the bucket's own count: no other buckets
        T(r2_others_now() == 0 && r2_cap_now() == r2_space(0));
        g_r2.fetched.account_bytes = -1;
        T(r2_others_now() == -1 && r2_cap_now() == 2 * R2_GB);
        g_r2.fetched.account_bytes = 4005;
        g_r2.usage_us = 0; // not asked yet
        T(r2_cap_now() == 2 * R2_GB);
        // Links are removed only for a space that comes from a known total, never the 2 GB stand-in
        T(!r2_may_clear(-1) && r2_may_clear(0) && r2_may_clear(5 * R2_GB));
        AcquireSRWLockExclusive(&g_r2.lock);
        T(!r2_may_clear_locked());
        g_r2.usage_us = 1;
        T(r2_may_clear_locked());
        g_r2.usage_us = 0;
        ReleaseSRWLockExclusive(&g_r2.lock);
        // A cleanup while the space isn't known lists nothing, removes nothing and waits for the usage
        {
            i32 keep_count = g_r2.count;
            g_r2.cleanup_waiting = false;
            R2Task ct = {};
            ct.kind = R2_T_CLEANUP;
            r2_run_cleanup(ct);
            T(g_r2.cleanup_waiting && g_r2.count == keep_count);
            g_r2.cleanup_waiting = false;
        }
        g_r2.fetched = keep_f;
        g_r2.usage_us = keep_us;
    }
    T(r2_op_class("UploadPart") == 'A' && r2_op_class("HeadObject") == 'B' && r2_op_class("DeleteObject") == 0);
    char q[4096];
    r2_usage_query("acc1", "rekodr", "2026-11-01T00:00:00Z", "2026-11-21T10:00:00Z", "2026-11-20T23:00:00Z",
                   "2026-11-20T10:00:00Z", "2026-11-21T00:00:00Z", q, sizeof q);
    // every Worker's requests since the UTC day began, by Worker
    T(strstr(q, "workers:workersInvocationsAdaptive(limit:1000,filter:{datetime_geq:$utcDay,datetime_leq:$endDate})"
                "{sum{requests} dimensions{scriptName}}") && strstr(q, "\"utcDay\":\"2026-11-21T00:00:00Z\""));
    T(strstr(q, "objectName") && strstr(q, "\"get\":\"GetObject\"") && strstr(q, "\"dayStart\":\"2026-11-20T23:00:00Z\""));
    T(strstr(q, "\"since\":\"2026-11-20T10:00:00Z\"") && strstr(q, "day:r2Op") &&
      strstr(q, "account:r2OperationsAdaptiveGroups(limit:1000,filter:{datetime_geq:$startDate,datetime_leq:$endDate})"));
    T(strstr(q, "\"accountTag\":\"acc1\"") && strstr(q, "\"bucketName\":\"rekodr\"") &&
      strstr(q, "r2OperationsAdaptiveGroups") && strstr(q, "\"startDate\":\"2026-11-01T00:00:00Z\""));
    // Cloudflare orders only by a field the query asks for
    T(strstr(q, "orderBy:[datetime_DESC]){max{payloadSize metadataSize} dimensions{datetime}}"));
    // The account's storage: every bucket, newest first, by bucket
    T(strstr(q, "total:r2StorageAdaptiveGroups(limit:1000,filter:{datetime_geq:$startDate,datetime_leq:$endDate},"
                "orderBy:[datetime_DESC]){max{payloadSize metadataSize} dimensions{datetime bucketName}}"));

    // Plays per file
    const char *pl = "{\"data\":{\"viewer\":{\"accounts\":[{\"month\":[{\"sum\":{\"requests\":12},\"dimensions\":"
                     "{\"objectName\":\"rekodr/a/x.mp4\"}},{\"sum\":{\"requests\":3},\"dimensions\":{\"objectName\":"
                     "\"b.mp4\"}}],\"today\":[{\"sum\":{\"requests\":4},\"dimensions\":{\"objectName\":\"b.mp4\"}}]}]}}}";
    static char pk[4][R2_KEY_MAX];
    i64 pc[4];
    T(r2_parse_plays(pl, "month", pk, pc, 4) == 2 && !strcmp(pk[0], "rekodr/a/x.mp4") && pc[0] == 12 && pc[1] == 3);
    T(r2_parse_plays(pl, "today", pk, pc, 4) == 1 && !strcmp(pk[0], "b.mp4") && pc[0] == 4);
    T(r2_parse_plays(pl, "month", pk, pc, 1) == 1);

    // A month's cost past the free allowances
    T(r2_month_cost(5 * R2_GB, 100, 100) == 0);
    T(fabs(r2_month_cost(20 * R2_GB, 3000000, 20000000) - (0.15 + 9.0 + 3.6)) < 1e-9);

    T(r2_bucket_name_ok("rekodr") && r2_bucket_name_ok("my-clips-2"));
    T(!r2_bucket_name_ok("ab") && !r2_bucket_name_ok("-clips") && !r2_bucket_name_ok("Clips") && !r2_bucket_name_ok("a_b"));

    // Sign-in: PKCE (RFC 7636's example), the browser's callback, and the token answer
    char challenge[44];
    r2_pkce_challenge("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk", challenge);
    T(!strcmp(challenge, "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM"));
    char cb_code[256], state[64];
    T(r2_callback_parse("GET /oauth/callback?code=ab%2Fc+d&scope=x&state=s123 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", cb_code,
                        sizeof cb_code, state, sizeof state) == R2_CB_CODE);
    T(!strcmp(cb_code, "ab/c d") && !strcmp(state, "s123"));
    T(r2_callback_parse("GET /oauth/callback?error=access_denied&error_description=The+user+said+no&state=s1 HTTP/1.1",
                        cb_code, sizeof cb_code, state, sizeof state) == R2_CB_CANCELLED);
    T(!strcmp(cb_code, "The user said no") && !strcmp(state, "s1"));
    T(r2_callback_parse("GET /favicon.ico HTTP/1.1", cb_code, sizeof cb_code, state, sizeof state) == R2_CB_OTHER);
    // Another error fails with Cloudflare's reason, on the page as text
    T(r2_callback_parse("GET /oauth/callback?error=invalid_scope&error_description=The+scope+%3Cx%3E+is+invalid&state=s1 "
                        "HTTP/1.1", cb_code, sizeof cb_code, state, sizeof state) == R2_CB_REFUSED);
    T(!strcmp(cb_code, "The scope <x> is invalid"));
    static char done[2048];
    r2_done_page(R2_CB_REFUSED, cb_code, done, sizeof done);
    T(strstr(done, "200 OK") && strstr(done, "The sign-in failed. Cloudflare said: The scope &lt;x&gt; is invalid<br>"));
    T(!strstr(done, "cancelled"));
    r2_done_page(R2_CB_CANCELLED, "The user said no", done, sizeof done);
    T(strstr(done, "The sign-in was cancelled.") && !strstr(done, "said no"));
    r2_done_page(R2_CB_CODE, "", done, sizeof done);
    T(strstr(done, "Signed in.") != 0);
    r2_done_page(R2_CB_OTHER, "", done, sizeof done);
    T(strstr(done, "404 Not Found") && strstr(done, "Content-Length: 0"));
    T(r2_callback_parse("GET /oauth/callback?state=s1 HTTP/1.1", cb_code, sizeof cb_code, state, sizeof state) == R2_CB_OTHER);
    static R2OAuth o;
    T(r2_parse_oauth("{\"access_token\":\"at1\",\"expires_in\":3599,\"refresh_token\":\"rt1\",\"scope\":\"account.read\","
                     "\"token_type\":\"bearer\"}",
                     &o));
    T(!strcmp(o.access, "at1") && !strcmp(o.refresh, "rt1") && o.expires_in == 3599 && !o.error[0]);
    T(!strcmp(o.scope, "account.read"));
    // The scopes the player allowed: whole words only
    T(r2_scope_has("account-settings.read workers-r2.write user-api-tokens.write", "user-api-tokens.write"));
    T(r2_scope_has("user-api-tokens.write", "user-api-tokens.write"));
    T(!r2_scope_has("account-settings.read workers-r2.write", "user-api-tokens.write"));
    T(!r2_scope_has("user-api-tokens.write2 xuser-api-tokens.write", "user-api-tokens.write"));
    T(!r2_scope_has("", "user-api-tokens.write"));
    T(!r2_parse_oauth("{\"error\":\"invalid_grant\",\"error_description\":\"expired\"}", &o));
    T(!strcmp(o.error, "invalid_grant"));
}

// The cost guards: Billable Usage with a cent of R2 charges stops links, and without them lets them go. A usage read
// never changes the Worker or its address: a Worker that doesn't count for the account's plan waits for a sign-in.
static i32 g_guard_calls, g_guard_ia, g_guard_dels; // g_guard_ia: 0 Standard, 1 the bucket IA, 2 an IA rule, -1 404
static u32 g_guard_status;
static char g_guard_body[128], g_guard_bill[512], g_guard_del[200];
TEST(test_r2_cost_guard)
{
    R2Task t = {};
    t.kind = R2_T_USAGE;
    str_set(t.conf.account, "0123abcd");
    str_set(t.conf.bucket, "clips");
    str_set(t.token, "test-token");
    r2_api_fake = [](const char *method, const char *where, const char *body, char *resp, i32 cap) -> u32 {
        if (strstr(where, "/workers/scripts/rekodr/subdomain") && !strcmp(method, "POST")) {
            g_guard_calls++;
            str_set(g_guard_body, body ? body : "");
            snprintf(resp, cap, g_guard_status == 200 ? "{\"success\":true}" :
                     "{\"success\":false,\"errors\":[{\"code\":10013,\"message\":\"busy\"}]}");
            return g_guard_status;
        }
        if (strstr(where, "/graphql"))
            return snprintf(resp, cap, "{\"data\":{\"viewer\":{\"accounts\":[{\"storage\":[],\"ops\":[],\"workers\":["
                            "{\"sum\":{\"requests\":80000},\"dimensions\":{\"scriptName\":\"rekodr\"}}]}]}}}"), 200;
        if (strstr(where, "/billable-usage?from=")) return snprintf(resp, cap, "%s", g_guard_bill), 200;
        if (strstr(where, "/subscriptions"))
            return snprintf(resp, cap, "{\"result\":[{\"rate_plan\":{\"id\":\"workers_paid\"}}]}"), 200;
        if (strstr(where, "/workers/domains?service=rekodr"))
            return snprintf(resp, cap, "{\"result\":[{\"id\":\"d1\",\"hostname\":\"clips.example\",\"service\":"
                            "\"rekodr\"},{\"id\":\"d2\",\"hostname\":\"shop.example\",\"service\":\"shop\"}]}"), 200;
        if (strstr(where, "/workers/domains/") && !strcmp(method, "DELETE")) {
            g_guard_dels++;
            str_set(g_guard_del, strstr(where, "/workers/domains/"));
            return snprintf(resp, cap, "{\"success\":true}"), 200;
        }
        if (g_guard_ia >= 0 && strstr(where, "/r2/buckets/clips/lifecycle"))
            return snprintf(resp, cap, "{\"result\":{\"rules\":[%s]}}", g_guard_ia == 2 ?
                            "{\"id\":\"cold\",\"storageClassTransitions\":[{\"storageClass\":\"InfrequentAccess\"}]}"
                            : ""), 200;
        if (g_guard_ia >= 0 && !strcmp(strstr(where, "/client/v4") ? strstr(where, "/client/v4") + 10 : where,
                                       "/accounts/0123abcd/r2/buckets/clips"))
            return snprintf(resp, cap, "{\"result\":{\"name\":\"clips\",\"storage_class\":\"%s\"}}",
                            g_guard_ia == 1 ? "InfrequentAccess" : "Standard"), 200;
        snprintf(resp, cap, "{\"success\":false,\"errors\":[{\"code\":7003,\"message\":\"no route\"}]}");
        return 404;
    };
    bool keep_charged = g_r2.charged, keep_paid = g_r2.workers_paid, keep_ia = g_r2.ia;
    i64 keep_billing = g_r2.billing_us;
    R2Fetched keep_fetched = g_r2.fetched;
    u8 keep_wjobs = g_r2.wjobs;
    i32 keep_budget = g_r2.budget_day;
    i64 keep_rs = g_r2.reads_start, keep_ws = g_r2.writes_start;

    // A usage read: Rekodr's Worker's requests are read, a cent of R2 charges stops links, and a Worker deployed with
    // its day count on an account with Workers Paid waits for a sign-in to deploy again
    r2_count_mark(t.conf, true);
    g_guard_calls = g_guard_dels = 0;
    g_guard_status = 200;
    g_r2.wjobs = 0;
    g_r2.budget_day = 0;
    g_r2.charged = false;
    g_r2.billing_us = 0;
    str_set(g_guard_bill, "{\"result\":[{\"ServiceFamilyName\":\"R2\",\"BilledCost\":0.00375},"
                          "{\"ServiceFamilyName\":\"R2\",\"EffectiveCost\":0.00625}],\"success\":true}");
    r2_run_usage(t);
    T(g_guard_calls == 0 && g_guard_dels == 0 && g_r2.fetched.rekodr_requests == 80000);
    T(g_r2.charged && g_r2.billing_us && g_r2.workers_paid && g_r2.wjobs == R2_WJ_RECOUNT);
    // the day's first read is where today's shares start
    T(g_r2.budget_day == r2_utc_day(now_us()) && g_r2.reads_start == g_r2.fetched.account_reads &&
      g_r2.writes_start == g_r2.fetched.account_writes);
    // Billing is read once a day: charges gone from it change nothing until then
    str_set(g_guard_bill, "{\"result\":[],\"success\":true}");
    r2_run_usage(t);
    T(g_r2.charged && g_guard_calls == 0);
    g_r2.billing_us = 0;
    r2_run_usage(t);
    T(!g_r2.charged);

    // The bucket's storage class and rules are read again with the billing: Infrequent Access stops links until it
    // goes; an answer that can't be read changes nothing
    g_r2.ia = false;
    const i32 classes[] = {1, 2, -1, 0};
    for (i32 ia : classes) {
        g_guard_ia = ia;
        g_r2.billing_us = 0;
        r2_run_usage(t);
        T(g_r2.ia == (ia != 0));
    }

    r2_api_fake = 0;
    DeleteFileW(path_join(g_app.paths.config_dir, L"count.txt").s);
    g_r2.wjobs = keep_wjobs;
    g_r2.budget_day = keep_budget;
    g_r2.reads_start = keep_rs;
    g_r2.writes_start = keep_ws;
    g_r2.charged = keep_charged;
    g_r2.workers_paid = keep_paid;
    g_r2.ia = keep_ia;
    g_guard_ia = 0;
    g_r2.billing_us = keep_billing;
    g_r2.fetched = keep_fetched;
}

// Reinstall Worker (r2_reinstall_clear, r2_reinstall_domains): a Worker on Worker API 1's tag is deployed over and
// keeps its Gate; one on another tag, bound to the bucket, is deleted and its custom domains put back; another
// Worker of that name is the player's and stops the reinstall.
static char g_re_tag[16];
static bool g_re_bound;
static char g_re_log[16][160];
static i32 g_re_calls;
static u32 re_api_fake(const char *method, const char *where, const char *body, char *resp, i32 cap)
{
    const char *path = strstr(where, "/client/v4");
    path = path ? path + 10 : where;
    if (g_re_calls < 16)
        snprintf(g_re_log[g_re_calls++], sizeof g_re_log[0], "%s %s %s", method, path, body ? body : "");
    auto is = [&](const char *m, const char *p) { return !strcmp(method, m) && !strcmp(path, p); };
    if (is("GET", "/accounts/acct/workers/scripts"))
        snprintf(resp, cap, "{\"result\":[{\"id\":\"rekodr\",\"migration_tag\":\"%s\"}],\"success\":true}", g_re_tag);
    else if (is("GET", "/accounts/acct/workers/scripts/rekodr/settings"))
        snprintf(resp, cap, "{\"result\":{\"bindings\":[{\"type\":\"r2_bucket\",\"name\":\"BUCKET\",\"bucket_name\":"
                 "\"%s\"}]}}", g_re_bound ? "bucket" : "theirs");
    else if (is("GET", "/accounts/acct/workers/domains?service=rekodr"))
        snprintf(resp, cap, "{\"result\":[{\"id\":\"d1\",\"hostname\":\"clips.example\",\"service\":\"rekodr\","
                 "\"zone_id\":\"z1\"}]}");
    else if (is("DELETE", "/accounts/acct/workers/scripts/rekodr?force=true") ||
             is("PUT", "/accounts/acct/workers/domains"))
        snprintf(resp, cap, "{\"success\":true}");
    else return 404;
    return 200;
}
static i32 re_find(const char *start)
{
    for (i32 i = 0; i < g_re_calls; i++)
        if (!strncmp(g_re_log[i], start, strlen(start))) return i;
    return -1;
}

TEST(test_r2_reinstall)
{
    R2Conf c = {};
    str_set(c.account, "acct");
    str_set(c.bucket, "bucket");
    r2_api_fake = re_api_fake;
    R2Status keep = r2_status();
    // On Worker API 1's tag: nothing deleted, the deploy goes over it
    str_set(g_re_tag, R2_WORKER_TAG);
    g_re_bound = true;
    g_re_calls = 0;
    R2Reinstall re = {};
    T(r2_reinstall_clear(c, "bearer", &re) && !re.deleted && g_re_calls == 1);
    // An older tag on Rekodr's Worker: deleted, its domain kept to put back
    str_set(g_re_tag, "v1");
    g_re_calls = 0;
    re = {};
    T(r2_reinstall_clear(c, "bearer", &re) && re.deleted && re.n == 1 && !strcmp(re.hosts[0], "clips.example") &&
      !strcmp(re.zones[0], "z1") && re_find("DELETE /accounts/acct/workers/scripts/rekodr?force=true") >= 0);
    g_re_calls = 0;
    r2_reinstall_domains(c, "bearer", re);
    T(g_re_calls == 1 && re_find("PUT /accounts/acct/workers/domains {\"hostname\":\"clips.example\",\"service\":"
                                 "\"rekodr\",\"zone_id\":\"z1\",\"environment\":\"production\"}") == 0);
    // A Worker of that name on another bucket: the player's, left as it is
    g_re_bound = false;
    g_re_calls = 0;
    re = {};
    T(!r2_reinstall_clear(c, "bearer", &re) && !re.deleted && re_find("DELETE") < 0 &&
      strstr(r2_status().text, "isn't bound"));
    r2_api_fake = 0;
    r2_set_status(keep.state, "%s", keep.text);
}
