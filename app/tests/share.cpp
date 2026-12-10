// Included by tests.cpp, after rekodr.cpp and the shared helpers above the include: cancelling a share, and what a
// share says when it ends.

// Cancelling a link: the upload stops and nothing it made is left, on this PC or on the host.
TEST(test_share_cancel)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    swprintf(g_app.paths.config_dir.s, MAX_PATH, L"%srekodr-tests-cancel-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.config_dir.s, 0);
    g_r2.count = 0;
    g_r2.loaded = false;
    r2_net_fake = net_fake;
    R2Conf conf = {"acct", "key", "secret", "bucket", "https://clips.example"};
    // The account read, with no other buckets: 9.5 GB, far above these files, so uploads here never clear room
    R2Fetched keep_fetched = g_r2.fetched;
    i64 keep_usage = g_r2.usage_us;
    g_r2.fetched = {};
    g_r2.fetched.account_bytes = 0;
    g_r2.usage_us = 1;
    Path file = path_join(g_app.paths.config_dir, L"copy.mp4");
    auto make = [&](i64 bytes) { // sized without writing it all
        HANDLE h = CreateFileW(file.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
        LARGE_INTEGER at;
        at.QuadPart = bytes;
        SetFilePointerEx(h, at, 0, FILE_BEGIN);
        SetEndOfFile(h);
        CloseHandle(h);
    };
    auto job = [&](i32 *slot) {
        *slot = r2_new_job();
        g_net = {};
        g_net.job = g_r2.jobs[*slot].id;
        return g_net.job;
    };
    i32 slot;
    char err[256];

    // In parts: cancelled during the first, the rest never go and the upload is aborted, its parts dropped
    u32 id = job(&slot);
    make(R2_SINGLE_MAX + R2_PART);
    g_net.cancel_on = "PUT";
    T(!r2_put_file(conf, "rekodr/k/clip.mp4", file, id, err, sizeof err) && !strcmp(err, "Cancelled"));
    T(net_count("PUT ") == 1 && net_count("DELETE rekodr/k/clip.mp4?uploadId=u1") == 1);
    T(net_count("POST rekodr/k/clip.mp4?uploadId=") == 0); // never completed

    // To the bucket, cancelled as the file went up: it's deleted there, the copy here, and no link is kept
    R2Task t = {};
    t.kind = R2_T_UPLOAD;
    t.conf = conf;
    t.file = file;
    t.slot = slot;
    id = job(&slot);
    t.slot = slot;
    make(1000);
    g_net.cancel_on = "PUT";
    r2_run_upload(t);
    R2Job r = r2_job(id);
    T(r.state == R2_FAILED && !strcmp(r.error, "Cancelled") && !r.url[0]);
    T(!path_exists(file.s) && g_r2.count == 0);
    T(net_count("PUT rekodr/") == 1 && net_count("DELETE rekodr/") == 1);

    // Cancelled while waiting its turn: nothing is sent and the copy goes, with its small copy
    id = job(&slot);
    t.slot = slot;
    make(1000);
    t.social = path_join(g_app.paths.config_dir, L"social.mp4");
    CloseHandle(CreateFileW(t.social.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0));
    g_r2.cancel[slot] = 1;
    r2_run_upload(t);
    T(g_net.n == 0 && !path_exists(file.s) && !path_exists(t.social.s) && r2_job(id).state == R2_FAILED);
    t.social = {};

    // A share's set: the clip, its small copy, the picture and the page's data
    g_net = {};
    T(r2_delete_share(conf, "rekodr/k/clip.mp4", "rekodr/k/clip.mp4", true, true));
    T(net_count("DELETE rekodr/k/clip.mp4") == 1 && net_count("DELETE rekodr/k/social.mp4") == 1);
    T(net_count("DELETE rekodr/k/thumb.jpg") == 1 && net_count("DELETE rekodr/k/page.json") == 1);
    T(net_count("DELETE rekodr/k") == 4);

    // A custom uploader with a DeletionURL, cancelled as it answered: what went up is deleted there
    Path dir = path_join(g_app.paths.config_dir, L"uploaders"), sxcu = path_join(dir, L"mine.sxcu");
    CreateDirectoryW(dir.s, 0);
    FILE *f = _wfopen(sxcu.s, L"wb");
    fputs("{\"Name\":\"mine\",\"RequestMethod\":\"POST\",\"RequestURL\":\"https://up.example/upload\","
          "\"Body\":\"MultipartFormData\",\"FileFormName\":\"file\",\"URL\":\"{json:url}\","
          "\"DeletionURL\":\"{json:del}\"}", f);
    fclose(f);
    t.kind = R2_T_UPLOADER;
    str_set(t.hosts, "mine");
    id = job(&slot);
    t.slot = slot;
    make(1000);
    g_net.cancel_on = "POST";
    r2_run_uploader(t);
    r = r2_job(id);
    T(r.state == R2_FAILED && !strcmp(r.error, "Cancelled") && !path_exists(file.s) && g_r2.count == 0);
    T(net_count("GET https://up.example/del/1") == 1);

    // Quiet retries: a server error or no answer goes again, up to three more times; a refusal doesn't
    g_net.cancel_on = 0;
    g_net.n = 0;
    g_net.fail = 2;
    g_net.fail_status = 503;
    T(r2_put_bytes(conf, "rekodr/r/thumb.jpg", "x", 1, "image/jpeg") && net_count("PUT rekodr/r/thumb.jpg") == 3);
    g_net.n = 0;
    g_net.fail = 4;
    g_net.fail_status = 0;
    T(!r2_put_bytes(conf, "rekodr/r/thumb.jpg", "x", 1, "image/jpeg") && net_count("PUT rekodr/r/thumb.jpg") == 4);
    g_net.n = 0;
    g_net.fail = 1;
    g_net.fail_status = 403;
    T(!r2_put_bytes(conf, "rekodr/r/thumb.jpg", "x", 1, "image/jpeg") && net_count("PUT rekodr/r/thumb.jpg") == 1);
    id = job(&slot);
    g_net.fail = 2;
    g_net.fail_status = 502;
    t.slot = slot;
    make(1000);
    r2_run_uploader(t);
    T(r2_job(id).state == R2_DONE && net_count("POST https://up.example/upload") == 3);
    g_net.fail = 0;
    g_r2.count = 0;

    // Done just before the cancel: the job hands over what to delete and ends as cancelled
    id = job(&slot);
    T(r2_job_end(id, true, "https://x/1", "", "rekodr/abc", ""));
    T(r2_job(id).state == R2_DONE && !strcmp(r2_job(id).key, "rekodr/abc"));
    id = job(&slot);
    g_r2.cancel[slot] = 1;
    T(!r2_job_end(id, true, "https://x/2", "", "rekodr/def", "") && r2_job(id).state == R2_FAILED &&
      !r2_job(id).key[0]);

    // Cleanup over a 3 GB link: with the space unknown and none saved nothing is listed or removed; a saved space
    // or a known total clears it as before
    auto old_link = [&]() {
        g_r2.count = 1;
        g_r2.shares[0] = {};
        str_set(g_r2.shares[0].key, "rekodr/old/clip.mp4");
        g_r2.shares[0].host = HOST_R2;
        g_r2.shares[0].bytes = 3 * R2_GB;
        g_r2.shares[0].uploaded_us = 1;
        g_net = {};
        g_net.list = "<ListBucketResult><Contents><Key>rekodr/old/clip.mp4</Key><Size>3000000000</Size></Contents>"
                     "</ListBucketResult>";
    };
    R2Task ct = {};
    ct.kind = R2_T_CLEANUP;
    ct.conf = conf;
    old_link();
    g_r2.usage_us = 0;
    r2_run_cleanup(ct);
    T(g_net.n == 0 && !g_r2.shares[0].removed && g_r2.cleanup_waiting);
    old_link();
    g_r2.usage_us = 1; // no other buckets: 9.5 GB holds the 3 GB link
    r2_run_cleanup(ct);
    T(net_count("DELETE rekodr/old/clip.mp4") == 0 && !g_r2.shares[0].removed && !g_r2.cleanup_waiting);
    old_link();
    g_r2.usage_us = 1;
    g_r2.fetched = {};
    g_r2.fetched.bytes = 3 * R2_GB;
    g_r2.fetched.account_bytes = 12500000000ll; // 9.5 GB in other buckets: no room for Rekodr
    r2_run_cleanup(ct);
    T(net_count("DELETE rekodr/old/clip.mp4") == 1 && g_r2.shares[0].removed);

    // New objects name the Standard storage class (the free tier's); parts, completes, lists and deletes don't
    T(r2_writes_object("PUT", "") && r2_writes_object("POST", "uploads="));
    T(!r2_writes_object("PUT", "partNumber=1&uploadId=u1") && !r2_writes_object("POST", "uploadId=u1"));
    T(!r2_writes_object("GET", "") && !r2_writes_object("DELETE", ""));

    // The whole bucket is listed, not only Rekodr's folder: what else is in it counts against the space
    g_net = {};
    T(r2_bucket_bytes(conf) == 0 && net_count("GET ?list-type=2") == 1 && !strstr(g_net.log[0], "prefix"));

    // Unfinished uploads: one begun 7 hours ago is aborted, one begun an hour ago (another PC's, maybe) is left
    {
        i64 now = r2_iso_us("2026-12-01T17:00:00.000Z");
        T(r2_iso_us("2026-12-01T10:22:56.000Z") == 1796120576000000ll && !r2_iso_us("soon"));
        g_net = {};
        g_net.uploads = "<ListMultipartUploadsResult>"
                        "<Upload><Key>rekodr/a/clip.mp4</Key><UploadId>old1</UploadId>"
                        "<Initiated>2026-12-01T10:00:00.000Z</Initiated></Upload>"
                        "<Upload><Key>rekodr/b/clip.mp4</Key><UploadId>new1</UploadId>"
                        "<Initiated>2026-12-01T16:00:00.000Z</Initiated></Upload>"
                        "</ListMultipartUploadsResult>";
        T(r2_abort_stale(conf, now) == 1);
        T(net_count("DELETE rekodr/a/clip.mp4?uploadId=old1") == 1 && net_count("DELETE rekodr/b/") == 0);
        g_net.fail_on = "GET";
        g_net.fail_status = 403;
        T(r2_abort_stale(conf, now) == -1);
        g_net = {};
    }
    // Interrupted in parts: a part that keeps failing aborts the upload, its parts dropped, and it's never completed
    {
        u32 jid = job(&slot);
        make(R2_SINGLE_MAX + R2_PART);
        g_net.job = jid;
        g_net.fail_on = "PUT";
        g_net.fail_status = 500;
        T(!r2_put_file(conf, "rekodr/m/clip.mp4", file, jid, err, sizeof err));
        T(net_count("DELETE rekodr/m/clip.mp4?uploadId=u1") == 1 && net_count("POST rekodr/m/clip.mp4?uploadId=") == 0);
        g_net = {};
    }
    // The bucket's lifecycle rule: put over none or Cloudflare's default only, never over the player's own rules
    T(strstr(R2_LIFECYCLE, "\"abortMultipartUploadsTransition\"") && strstr(R2_LIFECYCLE, "\"maxAge\":86400"));
    T(r2_lifecycle_put("{\"result\":{\"rules\":[]}}"));
    T(r2_lifecycle_put("{\"result\":{\"rules\":[{\"id\":\"Default Multipart Abort Rule\",\"enabled\":true,"
                       "\"conditions\":{},\"abortMultipartUploadsTransition\":{\"condition\":{\"type\":\"Age\","
                       "\"maxAge\":604800}}}]}}"));
    T(!r2_lifecycle_put("{\"result\":{\"rules\":[{\"id\":\"Rekodr unfinished uploads\"}]}}"));
    T(!r2_lifecycle_put("{\"result\":{\"rules\":[{\"id\":\"expire-logs\"}]}}"));
    T(!r2_lifecycle_put("{\"result\":{\"rules\":[{\"id\":\"Default Multipart Abort Rule\"},{\"id\":\"mine\"}]}}"));
    // Infrequent Access, which has no free tier, refused at sign-in: as the bucket's default class, or in a rule that
    // moves files there. Rekodr's own rule never names it.
    T(r2_names_ia("{\"result\":{\"name\":\"rekodr\",\"storage_class\":\"InfrequentAccess\"}}"));
    T(!r2_names_ia("{\"result\":{\"name\":\"rekodr\",\"storage_class\":\"Standard\"}}"));
    T(r2_names_ia("{\"result\":{\"rules\":[{\"id\":\"cold\",\"enabled\":true,\"conditions\":{\"prefix\":\"\"},"
                  "\"storageClassTransitions\":[{\"condition\":{\"type\":\"Age\",\"maxAge\":2592000},"
                  "\"storageClass\":\"InfrequentAccess\"}]}]}}"));
    T(!r2_names_ia(R2_LIFECYCLE) && !r2_names_ia("{\"result\":{\"rules\":[]}}"));

    // Room before an upload, never after: a full bucket's oldest link is deleted, the bucket listed again, and only
    // then does the clip go up. The 3 GB link and a 6 GB other bucket leave 2 GB for a 1000-byte clip: it must go.
    auto upload = [&](i64 size) {
        const char *after = g_net.list_after_delete;
        const char *fail_on = g_net.fail_on;
        u32 fail_status = g_net.fail_status;
        const char *lock = g_net.lock;
        bool lost = g_net.lock_lost;
        id = job(&slot);
        t = {};
        t.kind = R2_T_UPLOAD;
        t.conf = conf;
        t.file = file;
        t.slot = slot;
        make(size);
        old_link();
        g_net.list_after_delete = after;
        g_net.fail_on = fail_on;
        g_net.fail_status = fail_status;
        g_net.lock = lock;
        g_net.lock_lost = lost;
        g_net.job = id;
        r2_run_upload(t);
        return r2_job(id);
    };
    g_r2.fetched = {};
    g_r2.fetched.bytes = 3 * R2_GB;
    g_r2.fetched.account_bytes = 10500000000ll; // others 7.5 GB: Rekodr may hold 2 GB
    g_r2.usage_us = 1;
    g_net.list_after_delete = "<ListBucketResult></ListBucketResult>";
    r = upload(1000);
    T(r.state == R2_DONE && g_r2.shares[0].removed);
    T(g_net.n >= 5 && starts_with(g_net.log[0], "GET ?uploads=") && starts_with(g_net.log[1], "GET ?list-type"));
    T(starts_with(g_net.log[2], "DELETE rekodr/old/clip.mp4") && starts_with(g_net.log[3], "GET ?list-type"));
    T(starts_with(g_net.log[4], "PUT rekodr/") && net_count("PUT rekodr/") == 1);
    T(g_net.lock_puts == 1 && g_net.lock_deletes == 1 && !g_net.lock_mine); // taken once, let go
    // The deletes answered, but the bucket still lists full: nothing goes up
    g_net.list_after_delete = "<ListBucketResult><Contents><Key>x</Key><Size>3000000000</Size></Contents></ListBucketResult>";
    r = upload(1000);
    T(r.state == R2_FAILED && !strcmp(r.error, "The bucket is still too full: try again") && net_count("PUT ") == 0);
    // A delete that fails: nothing goes up, and the link stays as it was
    g_net.fail_on = "DELETE";
    g_net.fail_status = 500;
    r = upload(1000);
    T(r.state == R2_FAILED && !strcmp(r.error, "Couldn't make room in the bucket: try again"));
    T(net_count("PUT ") == 0 && !g_r2.shares[0].removed && !g_net.lock_mine);
    // The network dropping mid-delete: the same, and the lock let go
    g_net.fail_status = 0;
    r = upload(1000);
    T(r.state == R2_FAILED && net_count("PUT ") == 0 && !g_r2.shares[0].removed && !g_net.lock_mine);
    g_net.fail_on = 0;
    g_net.fail_status = 0;
    // An upload bigger than all the space there is: refused before anything is deleted or sent
    g_r2.fetched.account_bytes = 12 * R2_GB; // others 9 GB: 0.5 GB for Rekodr
    r = upload(R2_GB);
    T(r.state == R2_FAILED && !strcmp(r.error, "The clip is bigger than the free space on your Cloudflare"));
    T(net_count("DELETE ") == 0 && net_count("PUT ") == 0 && !g_r2.shares[0].removed);
    // The account's space not known yet: nothing is deleted or sent
    g_r2.usage_us = 0;
    r = upload(1000);
    T(r.state == R2_FAILED && !strcmp(r.error, "Couldn't read your Cloudflare account's space yet: try again soon"));
    T(net_count("DELETE ") == 0 && net_count("PUT ") == 0);
    // The bucket's upload lock, with the account read and room for the clip
    g_r2.usage_us = 1;
    g_r2.fetched = {};
    g_r2.fetched.bytes = 3 * R2_GB;
    g_r2.fetched.account_bytes = 3 * R2_GB; // no other buckets
    g_net = {};
    u32 keep_wait = g_r2_lock_wait_ms;
    g_r2_lock_wait_ms = 0;
    static char lock_body[96];
    i64 now_s = now_us() / 1000000;
    // Held by another Rekodr, its lease going: after every try, nothing listed, deleted or sent, its lock left
    snprintf(lock_body, sizeof lock_body, "rekodr other %lld\n", now_s + 300);
    g_net.lock = lock_body;
    r = upload(1000);
    T(r.state == R2_FAILED && strstr(r.error, "Another Rekodr is sharing"));
    T(g_net.n == 0 && g_net.lock_puts == R2_LOCK_TRIES && g_net.lock_deletes == 0 && g_net.lock == lock_body);
    // Left by a Rekodr that stopped mid-upload, its lease over: taken over, the clip goes up, then let go
    snprintf(lock_body, sizeof lock_body, "rekodr other %lld\n", now_s - R2_LEASE_S);
    g_net.lock = lock_body;
    r = upload(1000);
    T(r.state == R2_DONE && net_count("PUT rekodr/") == 1 && g_net.lock_puts == 2 && g_net.lock_deletes == 1);
    T(!g_net.lock && !g_net.lock_mine);
    // Only just past its lease: PC clocks differ, so it still counts as held
    snprintf(lock_body, sizeof lock_body, "rekodr other %lld\n", now_s - 10);
    g_net.lock = lock_body;
    r = upload(1000);
    T(r.state == R2_FAILED && g_net.n == 0);
    g_net.lock = 0;
    // Taken over while uploading in parts: the upload stops, its parts aborted, never completed
    g_r2_renew_s = 0;
    g_net.lock_lost = true;
    r = upload(R2_SINGLE_MAX + R2_PART);
    T(r.state == R2_FAILED && strstr(r.error, "took over"));
    T(net_count("POST rekodr/") == 1 && net_count("DELETE rekodr/") == 1 && net_count("PUT rekodr/") == 0);
    T(g_net.lock_deletes == 0); // the lock is the other's now
    g_net.lock_lost = false;
    // Renewed before each part: three parts, three renewals past the take, and let go
    r = upload(R2_SINGLE_MAX + R2_PART);
    T(r.state == R2_DONE && g_net.lock_puts == 4 && g_net.lock_deletes == 1);
    g_r2_renew_s = 60;
    // The bucket at 1 MB under the cap, then a 500 MB clip: the oldest link goes first, and only then the clip
    g_r2.fetched.account_bytes = 9500000000ll - (1 << 20); // others: 6.5 GB less 1 MB; the 3 GB link fills the rest
    g_net.list_after_delete = "<ListBucketResult></ListBucketResult>";
    r = upload(500 << 20);
    T(r.state == R2_DONE && g_r2.shares[0].removed && r2_fits(500 << 20, 0, r2_cap_now()));
    T(starts_with(g_net.log[2], "DELETE rekodr/old/") && net_count("POST rekodr/") == 2 && !g_net.lock_mine);
    g_net = {};
    g_r2_lock_wait_ms = keep_wait;

    // Near the month's reads: a link the cap paused isn't brought back, by hand or by sharing it again
    i64 keep_billing = g_r2.billing_us;
    g_r2.usage_us = g_r2.billing_us = now_us();
    g_r2.fetched = {};
    g_r2.fetched.account_reads = 9000000;
    old_link();
    g_r2.shares[0].paused = 3;
    str_set(g_r2.shares[0].hidden, "rekodr/old/hidden.mp4");
    r2_resume("rekodr/old/clip.mp4");
    T(!g_r2.shares[0].moving && g_r2.shares[0].paused == 3 && g_net.n == 0);
    // Nor while Cloudflare's billing shows R2 charges of a cent or more, with the reads far from the cap
    g_r2.fetched.account_reads = 0;
    g_r2.charged = true;
    r2_resume("rekodr/old/clip.mp4");
    T(!g_r2.shares[0].moving && g_r2.shares[0].paused == 3 && g_net.n == 0);
    g_r2.charged = false;
    g_r2.fetched = keep_fetched;
    g_r2.usage_us = keep_usage;
    g_r2.billing_us = keep_billing;
    g_r2.count = 0;

    r2_net_fake = 0;
    DeleteFileW(sxcu.s);
    RemoveDirectoryW(dir.s);
    DeleteFileW(path_join(g_app.paths.config_dir, L"shares.tsv").s);
    RemoveDirectoryW(g_app.paths.config_dir.s);
    T(GetFileAttributesW(g_app.paths.config_dir.s) == INVALID_FILE_ATTRIBUTES); // nothing else was left in it
    g_r2.count = 0;
    g_r2.loaded = false;
    g_app.paths = keep;
}

// A Share's own copy says Share ready, never Clip saved; saved clips, sessions' clips and Keep still say Clip saved.
// The share toast (no file) has only Cancel; Clip saved keeps Edit.
TEST(test_share_says_ready)
{
    T(save_announced(SAVE_CLIP) && save_announced(SAVE_KEEP));
    T(!save_announced(SAVE_SHARE) && !save_announced(SAVE_LINK) && !save_announced(SAVE_PREVIEW));
    Toast t = {TOAST_SAVED};
    T(!toast_has_second(t));
    str_set(t.path, "C:\Clips\a.mp4");
    T(toast_has_second(t));
    Toast s = {TOAST_SESSION};
    T(toast_has_second(s));
}
