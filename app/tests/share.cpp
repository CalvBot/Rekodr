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
    r2_job_end(id, false, "", err); // r2_put_file leaves that to its caller; a queued job takes a place in the list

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
    T(r2_delete_share(conf, "rekodr/k/clip.mp4", true, true));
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

    // Requests go to the Worker with the upload key, the app's API version, the file's type and the upload's whole
    // size or condition
    {
        char hd[512];
        r2_worker_headers("upkey", "video/mp4", "x-rekodr-size: 1000", hd, sizeof hd);
        T(!strcmp(hd, "Authorization: Bearer upkey\r\nRekodr-Api: 1\r\nContent-Type: video/mp4\r\n"
                      "x-rekodr-size: 1000"));
        r2_worker_headers("upkey", 0, 0, hd, sizeof hd);
        T(!strcmp(hd, "Authorization: Bearer upkey\r\nRekodr-Api: 1"));
        wchar_t host[256];
        T(r2_worker_host("https://rekodr.player.workers.dev", host, COUNT(host)) &&
          !wcscmp(host, L"rekodr.player.workers.dev"));
        T(r2_worker_host("https://clips.example/", host, COUNT(host)) && !wcscmp(host, L"clips.example"));
        T(!r2_worker_host("http://clips.example", host, COUNT(host)) && !r2_worker_host("", host, COUNT(host)));
    }

    // Links the Worker deleted to make room are marked removed; the others, and an answer naming none, change nothing
    {
        bool keep_loaded = g_r2.loaded;
        g_r2.loaded = true;
        g_r2.count = 2;
        g_r2.shares[0] = {};
        g_r2.shares[1] = {};
        str_set(g_r2.shares[0].key, "rekodr/AAAAAAAAAAAAAAAA/clip.mp4");
        str_set(g_r2.shares[1].key, "rekodr/BBBBBBBBBBBBBBBB/clip.mp4");
        g_r2.shares[0].host = g_r2.shares[1].host = HOST_R2;
        r2_worker_removed("<PutObjectResult></PutObjectResult>");
        T(!g_r2.shares[0].removed && !g_r2.shares[1].removed);
        r2_worker_removed("<PutObjectResult><RekodrRemoved>AAAAAAAAAAAAAAAA,CCCCCCCCCCCCCCCC</RekodrRemoved>"
                          "</PutObjectResult>");
        T(g_r2.shares[0].removed && !g_r2.shares[1].removed);
        g_r2.count = 0;
        g_r2.loaded = keep_loaded;
    }

    // The whole bucket is listed, not only Rekodr's folder: what else is in it counts against the space
    g_net = {};
    T(r2_bucket_bytes(conf) == 0 && net_count("GET ?list-type=2") == 1 && !strstr(g_net.log[0], "prefix"));

    // A link paused by hand without its mark in the bucket (0.3.1's) gets it, once; one with it, one paused by itself,
    // one playing and one whose clip is gone get none
    {
        bool keep_loaded = g_r2.loaded;
        g_r2.loaded = true;
        const char *ids[] = {"AAAAAAAAAAAAAAAA", "BBBBBBBBBBBBBBBB", "CCCCCCCCCCCCCCCC", "DDDDDDDDDDDDDDDD",
                             "EEEEEEEEEEEEEEEE"};
        const u8 paused[] = {1, 1, 2, 0, 1};
        auto setup = [&] {
            g_r2.count = COUNT(ids);
            for (i32 i = 0; i < COUNT(ids); i++) {
                R2Share &s = g_r2.shares[i];
                s = {};
                snprintf(s.key, sizeof s.key, "rekodr/%s/clip.mp4", ids[i]);
                s.host = HOST_R2;
                s.paused = paused[i];
                s.uploaded_us = 1;
            }
        };
        static const char LIST[] = "<ListBucketResult><Contents><Key>rekodr/AAAAAAAAAAAAAAAA/clip.mp4</Key><Size>1</Size>"
                                   "</Contents><Contents><Key>rekodr/BBBBBBBBBBBBBBBB/clip.mp4</Key><Size>1</Size></Contents>"
                                   "<Contents><Key>rekodr/BBBBBBBBBBBBBBBB/paused</Key><Size>0</Size></Contents>"
                                   "<Contents><Key>rekodr/CCCCCCCCCCCCCCCC/clip.mp4</Key><Size>1</Size></Contents>"
                                   "<Contents><Key>rekodr/DDDDDDDDDDDDDDDD/clip.mp4</Key><Size>1</Size></Contents>";
        char list[1200];
        setup();
        g_net = {};
        snprintf(list, sizeof list, "%s</ListBucketResult>", LIST);
        g_net.list = list;
        T(r2_bucket_bytes(conf) == 4 && g_net.n == 2 && net_count("PUT rekodr/AAAAAAAAAAAAAAAA/paused") == 1);
        T(g_r2.shares[0].paused == 1 && g_r2.shares[4].removed);
        // Not taken: tried again at the next listing
        g_net.n = 0;
        g_net.fail_on = "PUT";
        g_net.fail_status = 403;
        r2_bucket_bytes(conf);
        T(net_count("PUT rekodr/AAAAAAAAAAAAAAAA/paused") == 1);
        g_net.fail_on = 0;
        // There now: nothing is written
        g_net.n = 0;
        snprintf(list, sizeof list, "%s<Contents><Key>rekodr/AAAAAAAAAAAAAAAA/paused</Key><Size>0</Size></Contents>"
                                    "</ListBucketResult>", LIST);
        r2_bucket_bytes(conf);
        T(g_net.n == 1 && !net_count("PUT"));
        // A listing cut short says nothing about what's missing
        g_net.n = 0;
        snprintf(list, sizeof list, "%s<IsTruncated>true</IsTruncated></ListBucketResult>", LIST);
        r2_bucket_bytes(conf);
        T(!net_count("PUT"));
        DeleteFileW(r2_history_file().s); // written as the gone one was marked
        g_net = {};
        g_r2.count = 0;
        g_r2.loaded = keep_loaded;
    }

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
        r2_job_end(jid, false, "", err);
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
        u32 refuse = g_net.lock_refuse;
        const char *refuse_body = g_net.lock_refuse_body;
        i32 refuse_times = g_net.lock_refuse_times;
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
        g_net.lock_refuse = refuse;
        g_net.lock_refuse_body = refuse_body;
        g_net.lock_refuse_times = refuse_times;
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
    // A bucket that refuses the lock's write isn't another uploader: after one more try for a blip, the Share fails
    // with the bucket's answer
    g_net.lock_refuse = 503;
    r = upload(1000);
    T(r.state == R2_FAILED && !strcmp(r.error, "The bucket answered 503") && g_net.lock_puts == 2 && g_net.n == 0);
    // One blip: the second try takes the lock and the clip goes up
    g_net = {};
    g_net.lock_refuse = 503;
    g_net.lock_refuse_times = 1;
    r = upload(1000);
    T(r.state == R2_DONE && g_net.lock_puts == 2 && net_count("PUT rekodr/") == 1);
    // A refusal that isn't a blip gets no second try
    g_net = {};
    g_net.lock_refuse = 403;
    g_net.lock_refuse_body = "<Error><Code>RekodrWritesFull</Code></Error>";
    r = upload(1000);
    T(r.state == R2_FAILED && !strcmp(r.error, "This month's free writes are used up") && g_net.lock_puts == 1);
    g_net = {};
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
    r = upload(R2_SINGLE_MAX + R2_PART + 1);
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

    // While the Worker stops sharing near the month's reads, a paused link isn't brought back, by hand or by sharing
    // it again; nor while it stops for a charge
    i64 keep_billing = g_r2.billing_us;
    g_r2.usage_us = g_r2.billing_us = now_us();
    g_r2.fetched = {};
    str_set(g_r2.stop_why, "reads");
    old_link();
    g_r2.shares[0].paused = 3;
    r2_resume("rekodr/old/clip.mp4");
    T(!g_r2.shares[0].moving && g_r2.shares[0].paused == 3 && g_net.n == 0);
    str_set(g_r2.stop_why, "charged");
    r2_resume("rekodr/old/clip.mp4");
    T(!g_r2.shares[0].moving && g_r2.shares[0].paused == 3 && g_net.n == 0);
    g_r2.stop_why[0] = 0;

    // A pause leaves the file where it is and puts its mark beside it; a resume deletes the mark. Nothing is copied.
    g_r2.fetched.account_reads = 0;
    old_link();
    R2Task mt = {};
    mt.conf = conf;
    mt.kind = R2_T_PAUSE;
    mt.pause = 1;
    str_set(mt.key, "rekodr/old/clip.mp4");
    g_r2.shares[0].moving = true;
    r2_run_move(mt);
    T(net_count("PUT rekodr/old/paused") == 1 && g_net.n == 1 && g_r2.shares[0].paused == 1);
    T(!g_r2.shares[0].moving && !strcmp(g_r2.shares[0].key, "rekodr/old/clip.mp4"));
    g_net = {};
    mt.kind = R2_T_RESUME;
    g_r2.shares[0].moving = true;
    r2_run_move(mt);
    T(net_count("DELETE rekodr/old/paused") == 1 && g_net.n == 1 && !g_r2.shares[0].paused);
    g_r2.fetched = keep_fetched;
    g_r2.usage_us = keep_usage;
    g_r2.billing_us = keep_billing;
    g_r2.count = 0;

    r2_net_fake = 0;
    DeleteFileW(sxcu.s);
    RemoveDirectoryW(dir.s);
    DeleteFileW(path_join(g_app.paths.config_dir, L"shares.tsv").s);
    DeleteFileW(path_join(g_app.paths.config_dir, L"perf.txt").s); // the Shares' times
    T(test_dir_removed(g_app.paths.config_dir)); // nothing else was left in it
    g_r2.count = 0;
    g_r2.loaded = false;
    g_app.paths = keep;
}

// A Share's own copy says Share ready, never Clip saved; saved clips, sessions' clips and Keep still say Clip saved.
// The share toast (no file) has only Cancel; Clip saved keeps Edit.
TEST(test_share_says_ready)
{
    T(save_announced(SAVE_CLIP) && save_announced(SAVE_KEEP));
    T(!save_announced(SAVE_SHARE) && !save_announced(SAVE_LINK));
    Toast t = {TOAST_SAVED};
    T(!toast_has_second(t));
    str_set(t.path, "C:\Clips\a.mp4");
    T(toast_has_second(t));
    Toast s = {TOAST_SESSION};
    T(toast_has_second(s));
}

// A new bucket link's small copy is queued first, made in one fast pass, and the clip's copy after it: the link
// goes out once the small copy and the page are up (r2_upload_first), the clip into it after (r2_upload_rest). No
// worker runs: the requests are only read.
TEST(test_share_card_first)
{
    save_stop();
    static Saving keep_saving;
    keep_saving = g_app.saving;
    g_share_q.thread = GetCurrentThread(); // a pseudo handle: save_queue starts no worker
    g_share_q.count = 0;
    f32 keep_mb = g_app.config.social_copy_mb;
    g_app.config.social_copy_mb = 200;
    i32 slot = r2_new_job();
    T(slot >= 0);
    R2Work &w = g_r2.work[slot];
    wcscpy(w.src.s, L"C:\\Clips\\a.mp4");
    w.info.width = 1920, w.info.height = 1080, w.info.fps = 60, w.info.duration = 120, w.info.track_count = 1;
    w.aim = w.limit = 2 * r2_social_bytes();
    i32 small_h = r2_social_height(120, 1920, 1080, 60, true, w.aim, r2_social_bytes());
    T(small_h == SOCIAL_H && r2_card_first(slot, "a", small_h, false));
    T(w.phase == 3 && w.social_h == small_h && g_share_q.count == 2 && w.save == g_share_q.items[0].id &&
      w.full_save == g_share_q.items[1].id);
    T(g_share_q.items[0].edit.fast && !g_share_q.items[1].edit.fast && g_share_q.items[1].edit.aim_bytes == w.aim);
    g_share_q.count = 0;
    g_share_q.thread = 0;
    g_app.saving = keep_saving;
    g_app.config.social_copy_mb = keep_mb;
    g_r2.jobs[slot] = {};
    tzero(g_r2.work[slot]);
}

// The Worker's notes of Discord's fetches are read once their time comes, logged and deleted
static u32 discord_fake(const char *method, const char *where, const char *, const char *, R2Progress *, char *resp,
                        i32 cap, char *, i32)
{
    if (g_net.n < COUNT(g_net.log)) snprintf(g_net.log[g_net.n++], sizeof g_net.log[0], "%s %s", method, where);
    if (cap) resp[0] = 0;
    if (strcmp(method, "GET")) return 204;
    if (!strcmp(where, "rekodr/AbCdEfGh12345678/discord-page.txt")) snprintf(resp, cap, "1700000000000 200\n");
    else if (!strcmp(where, "rekodr/AbCdEfGh12345678/discord-social.txt"))
        snprintf(resp, cap, "1700000000100 missing\n1700000001000 there 5\n");
    else { // an empty 404 would say the key isn't taken (r2_s3_check)
        snprintf(resp, cap, "<Error><Code>NoSuchKey</Code></Error>");
        return 404;
    }
    return 200;
}

TEST(test_share_discord_notes)
{
    auto keep_fake = r2_net_fake;
    r2_net_fake = discord_fake;
    g_net = {};
    R2Conf conf = {"acct", "key", "secret", "bucket", "https://clips.example"};
    R2Task t = {};
    t.kind = R2_T_DISCORD;
    t.conf = conf;
    g_r2.discord_count = 0;
    // An upload that ended now waits; one that ended long ago is read
    r2_upload_log(7, "rekodr/AbCdEfGh12345678/clip.mp4", 1000, now_us() - 1000000);
    T(g_r2.discord_count == 1 && !strcmp(g_r2.discord[0].key, "rekodr/AbCdEfGh12345678/clip.mp4"));
    r2_run_discord(t);
    T(g_net.n == 0 && g_r2.discord_count == 1);
    g_r2.discord[0].end_us -= (R2_DISCORD_AFTER_S + 1) * 1000000;
    r2_run_discord(t);
    T(g_r2.discord_count == 0 && net_count("GET rekodr/AbCdEfGh12345678/discord-") == 4);
    T(net_count("DELETE rekodr/AbCdEfGh12345678/discord-page.txt") == 1 &&
      net_count("DELETE rekodr/AbCdEfGh12345678/discord-social.txt") == 1 && net_count("DELETE ") == 2);
    // The list keeps the newest few
    for (i32 i = 0; i < COUNT(g_r2.discord) + 3; i++) {
        char key[R2_KEY_MAX];
        snprintf(key, sizeof key, "rekodr/k%d/clip.mp4", i);
        r2_upload_log(7, key, 1000, now_us());
    }
    T(g_r2.discord_count == COUNT(g_r2.discord) && !strcmp(g_r2.discord[0].key, "rekodr/k3/clip.mp4"));
    g_r2.discord_count = 0;
    g_net = {};
    r2_net_fake = keep_fake;
}

// A clip edited or replaced puts its new cut into its bucket link that plays: the same link, its time kept. A
// failed or refused update leaves the link as it was, and nothing of it is deleted.
TEST(test_share_link_update)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    swprintf(g_app.paths.config_dir.s, MAX_PATH, L"%srekodr-tests-update-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.config_dir.s, 0);
    g_app.paths.local_dir = g_app.paths.config_dir;
    static R2Share keep_shares[R2_MAX_SHARES];
    memcpy(keep_shares, g_r2.shares, sizeof keep_shares);
    i32 keep_count = g_r2.count;
    bool keep_loaded = g_r2.loaded;
    R2Fetched keep_fetched = g_r2.fetched;
    i64 keep_usage = g_r2.usage_us;
    g_r2.fetched = {};
    g_r2.usage_us = 1; // 9.5 GB free: no room is cleared
    g_r2.loaded = true;
    r2_net_fake = net_fake;
    R2Conf conf = {"acct", "key", "secret", "bucket", "https://clips.example"};
    Path file = path_join(g_app.paths.config_dir, L"copy.mp4");
    auto make = [&]() {
        FILE *f = _wfopen(file.s, L"wb");
        for (i32 i = 0; f && i < 1000; i++) fputc('x', f);
        if (f) fclose(f);
    };
    i64 expires = now_us() + 86400ll * 1000000;
    auto link = [&]() { // one link of clip 5 that plays, as first shared
        g_r2.count = 1;
        R2Share &s = g_r2.shares[0];
        s = {};
        str_set(s.key, "rekodr/k/clip.mp4");
        str_set(s.url, "https://clips.example/rekodr/k/clip.mp4");
        s.host = HOST_R2;
        s.version = 1;
        s.lib_key = 5;
        s.uploaded_us = now_us() - 1000000;
        s.expires_us = expires;
        s.bytes = 500;
    };
    bool edited_again = false; // while its copy is on its way
    auto update = [&]() { // the edited clip's copy goes into it
        i32 slot = r2_new_job();
        u32 id = g_r2.jobs[slot].id;
        g_r2.work[slot].lib_key = 5;
        if (edited_again) r2_clip_edited(5);
        str_set(g_r2.work[slot].title, "clip");
        g_r2.work[slot].src = file;
        g_net.job = id;
        R2Task t = {};
        t.kind = R2_T_UPLOAD;
        t.conf = conf;
        t.slot = slot;
        t.file = file;
        str_set(t.key, "rekodr/k/clip.mp4");
        str_set(t.replace, "rekodr/k/clip.mp4");
        t.keep = true;
        t.hours = -1;
        make();
        r2_run_upload(t);
        return r2_job(id);
    };

    // In place: the same name in the bucket, one more version, its time kept, nothing deleted
    link();
    g_net = {};
    R2Job r = update();
    T(g_r2.count == 1 && !strcmp(g_r2.shares[0].key, "rekodr/k/clip.mp4") && g_r2.shares[0].version == 2);
    T(g_r2.shares[0].expires_us == expires && g_r2.shares[0].lib_key == 5 && g_r2.shares[0].bytes == 1000);
    T(net_count("PUT rekodr/k/clip.mp4") == 1 && net_count("DELETE") == 0 && !path_exists(file.s));

    // The upload fails: the link stays as it was
    link();
    g_net = {};
    g_net.fail_on = "PUT";
    g_net.fail_status = 500;
    r = update();
    T(r.state == R2_FAILED && g_r2.count == 1 && g_r2.shares[0].version == 1 && g_r2.shares[0].bytes == 500);
    T(!strcmp(g_r2.shares[0].url, "https://clips.example/rekodr/k/clip.mp4") && net_count("DELETE") == 0);

    // Cancelled as the clip went up: what went up stays, nothing of the link is deleted
    link();
    g_net = {};
    g_net.cancel_on = "PUT";
    r = update();
    T(r.state == R2_FAILED && g_r2.count == 1 && net_count("DELETE") == 0);

    // A page's link whose picture can't be made isn't touched
    link();
    g_r2.shares[0].page_w = 1280, g_r2.shares[0].page_h = 720;
    g_net = {};
    r = update();

    // Only a link that plays: a paused or expired one isn't put back up
    link();
    g_r2.shares[0].paused = 1;
    g_net = {};
    r = update();
    T(r.state == R2_FAILED && !strcmp(r.error, "The link doesn't play any more") && g_net.n == 0);
    link();
    g_r2.shares[0].expires_us = 1;
    g_net = {};
    r = update();
    T(r.state == R2_FAILED && g_net.n == 0 && g_r2.shares[0].version == 1);

    // An edited clip's link is marked until it has the clip as it is now: not when the upload fails, nor when the clip
    // was edited again meanwhile
    static const char *const IN_BUCKET = // the bucket's listing after the upload has the clip
        "<ListBucketResult><Contents><Key>rekodr/k/clip.mp4</Key><Size>1000</Size></Contents></ListBucketResult>";
    link();
    r2_clip_edited(9);
    T(!g_r2.shares[0].edited);
    r2_clip_edited(5);
    T(g_r2.shares[0].edited);
    g_net = {};
    g_net.list = IN_BUCKET;
    r = update();
    T(r.state == R2_DONE && !g_r2.shares[0].edited);
    edited_again = true;
    g_net = {};
    g_net.list = IN_BUCKET;
    r = update();
    T(r.state == R2_DONE && g_r2.shares[0].edited);
    edited_again = false;
    g_net = {};
    g_net.list = IN_BUCKET;
    g_net.fail_on = "PUT";
    g_net.fail_status = 500;
    r = update();
    T(r.state == R2_FAILED && g_r2.shares[0].edited);

    // A paused one asked to play again plays from its new version on, its pause's mark deleted. It stays paused while
    // that mark can't be deleted, and isn't brought back once removed or past its time
    auto paused = [&]() {
        link();
        R2Share &s = g_r2.shares[0];
        s.paused = 1, s.edited = true, s.bring = 2;
        g_net = {};
        g_net.list = IN_BUCKET;
    };
    paused();
    r = update();
    T(r.state == R2_DONE && g_r2.shares[0].version == 2 && !g_r2.shares[0].paused && !g_r2.shares[0].bring);
    T(!g_r2.shares[0].edited && g_r2.shares[0].pause_us && net_count("DELETE") == 1);
    paused();
    g_net.fail_on = "DELETE";
    g_net.fail_status = 500;
    r = update();
    T(r.state == R2_FAILED && g_r2.shares[0].paused == 1 && g_r2.shares[0].edited && g_r2.shares[0].bring == 2);
    paused();
    g_r2.shares[0].removed = true;
    r = update();
    T(r.state == R2_FAILED && g_net.n == 0);
    paused();
    g_r2.shares[0].expires_us = 1;
    r = update();
    T(r.state == R2_FAILED && g_net.n == 0 && g_r2.shares[0].paused == 1);

    // The playing link of a clip: a paused one isn't
    link();
    g_r2.count = 2;
    g_r2.shares[1] = g_r2.shares[0];
    str_set(g_r2.shares[1].key, "rekodr/p/clip.mp4");
    g_r2.shares[1].paused = 1;
    char key[R2_KEY_MAX];
    T(r2_playing_link(5, key, sizeof key) && !strcmp(key, "rekodr/k/clip.mp4") && !r2_playing_link(9, key, sizeof key));
    g_r2.shares[0].lib_key = 9; // the link that plays is clip.mp4's below

    // Share of a clip whose link plays gives that link, after its update under way; an edit's quiet update doesn't
    // take a Share's own over, and a Share of the clip as edited since stops the old update and starts its own
    tzero(g_made);
    g_made.loaded = true;
    Path clip = path_join(g_app.paths.config_dir, L"clip.mp4");
    FILE *cf = _wfopen(clip.s, L"wb");
    if (cf) fputs("x", cf), fclose(cf);
    MediaInfo m = {};
    m.duration = 10, m.width = 1280, m.height = 720, m.fps = 30, m.track_count = 1;
    static EditRecord cut;
    tzero(cut);
    cut.piece_count = 1, cut.pieces[0].from = 1, cut.pieces[0].to = 8;
    ShareJob *u = share_new_job();
    *u = {};
    u->v.id = ++g_share.next_id;
    u->v.kind = SHARE_LINK;
    u->v.state = SHARE_UPLOADING;
    u->update = u->quiet = true;
    u->lib_key = 9;
    u->source = share_source_hash(clip.s, 0);
    u32 uid = u->v.id;
    T(share_start(SHARE_LINK, clip.s, m, 0, "clip", "", 9, 0) == uid && !u->quiet);
    T(share_start(SHARE_LINK, clip.s, m, &cut, "clip", "", 9, 0, true) == uid && !u->cancelled);
    u->quiet = true;
    u32 nid = share_start(SHARE_LINK, clip.s, m, &cut, "clip", "", 9, 0);
    T(nid && nid != uid && u->cancelled && u->v.state == SHARE_FAILED);
    bool started = false;
    for (const ShareJob &j : g_share.jobs)
        if (j.v.id == nid) started = j.update && j.lib_key == 9;
    T(started);
    // With no link that plays, an edit updates nothing and a Share makes its own link; its press is logged with the
    // clip's tag, never its name (logs can be shared)
    T(!share_start(SHARE_LINK, clip.s, m, &cut, "clip", "", 77, 0, true));
    wchar_t log_path[MAX_PATH];
    GetTempPathW(MAX_PATH, log_path);
    size_t at = wcslen(log_path);
    swprintf(log_path + at, MAX_PATH - at, L"rekodr-tests-share-name-%lu.log", GetCurrentProcessId());
    DeleteFileW(log_path);
    wcscpy_s(g_log_path, log_path);
    nid = share_start(SHARE_LINK, clip.s, m, &cut, "Zebra, the violet clip", "", 77, 0);
    log_flush();
    g_log_path[0] = 0;
    char *log = read_file(log_path, 0);
    DeleteFileW(log_path);
    char tagged[48];
    snprintf(tagged, sizeof tagged, ": %s (edited), ", log_tag("Zebra, the violet clip").s);
    T(log && strstr(log, "pressed in") && strstr(log, tagged) && !strstr(log, "iolet"));
    free(log);
    for (const ShareJob &j : g_share.jobs)
        if (j.v.id == nid) {
            T(!j.update);
        }

    for (ShareJob &j : g_share.jobs) j = {};
    tzero(g_made);
    DeleteFileW(clip.s);
    DeleteFileW(share_made_path().s);
    r2_net_fake = 0;
    g_net = {};
    DeleteFileW(path_join(g_app.paths.config_dir, L"shares.tsv").s);
    DeleteFileW(path_join(g_app.paths.config_dir, L"perf.txt").s); // the Shares' times
    T(test_dir_removed(g_app.paths.config_dir)); // nothing else was left in it
    memcpy(g_r2.shares, keep_shares, sizeof keep_shares);
    g_r2.count = keep_count;
    g_r2.loaded = keep_loaded;
    g_r2.fetched = keep_fetched;
    g_r2.usage_us = keep_usage;
    g_app.paths = keep;
}

// A Share whose link is out, its clip still uploading, runs on when another Share is pressed: the link may be posted.
// A Share of the same clip gives that link again and starts no other; the clip cut since goes into the link after it.
// One whose link was deleted meanwhile isn't given. A Share with no link yet is replaced as ever.
TEST(test_share_press_link_out)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    swprintf(g_app.paths.config_dir.s, MAX_PATH, L"%srekodr-tests-out-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.config_dir.s, 0);
    g_app.paths.local_dir = g_app.paths.config_dir;
    static R2Share keep_shares[R2_MAX_SHARES];
    memcpy(keep_shares, g_r2.shares, sizeof keep_shares);
    i32 keep_count = g_r2.count;
    bool keep_loaded = g_r2.loaded;
    static Config keep_config;
    keep_config = g_app.config;
    for (auto &s : g_app.config.sounds) s.on = false;
    ImGuiContext *had = ImGui::GetCurrentContext(), *ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    static char copied[512];
    copied[0] = 0;
    ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext *, const char *s) { str_set(copied, s); };
    for (ShareJob &j : g_share.jobs) j = {};
    tzero(g_made);
    g_made.loaded = true;
    Path clip = path_join(g_app.paths.config_dir, L"clip.mp4");
    FILE *f = _wfopen(clip.s, L"wb");
    if (f) fputs("x", f), fclose(f);
    MediaInfo m = {};
    m.duration = 10, m.width = 1280, m.height = 720, m.fps = 30, m.track_count = 1;

    static const char url[] = "https://clips.example/AAAAAAAAAAAAAAAA";
    g_r2.loaded = true;
    g_r2.count = 1;
    R2Share &s = g_r2.shares[0];
    s = {};
    str_set(s.key, "rekodr/AAAAAAAAAAAAAAAA/clip.mp4");
    str_set(s.url, url);
    s.host = HOST_R2;
    s.version = 1;
    s.lib_key = 9;
    s.uploaded_us = now_us();
    s.coming = true;
    i32 slot = r2_new_job();
    g_r2.jobs[slot].state = R2_UPLOADING;
    g_r2.jobs[slot].early = true;
    str_set(g_r2.jobs[slot].url, url);
    ShareJob &a = g_share.jobs[0], &b = g_share.jobs[1];
    a.v.id = ++g_share.next_id, a.v.kind = SHARE_LINK, a.v.state = SHARE_UPLOADING;
    a.press = 11, a.lib_key = 9, a.source = share_source_hash(clip.s, 0), a.r2 = g_r2.jobs[slot].id;
    a.started_ms = GetTickCount64();
    b.v.id = ++g_share.next_id, b.v.kind = SHARE_LINK, b.v.state = SHARE_MAKING, b.press = 22;
    b.started_ms = GetTickCount64();
    share_poll();
    T(a.handed && !strcmp(copied, url));
    u32 aid = a.v.id;
    auto runs = [&]() { return a.v.id == aid && a.v.state == SHARE_UPLOADING && !a.cancelled && !g_r2.cancel[slot]; };

    // Another Share: the link out stays, the Share with none is replaced
    T(share_press(33) == 0 && runs() && !a.v.replaced);
    T(b.cancelled && b.v.replaced && b.v.state == SHARE_FAILED);
    // The same press, and the same clip shared another way: the same link, no other job
    u32 last = g_share.next_id;
    copied[0] = 0;
    T(share_press(11) == aid && !strcmp(copied, url));
    copied[0] = 0;
    T(share_start(SHARE_LINK, clip.s, m, 0, "clip", "", 9, 0) == aid && !strcmp(copied, url));
    copied[0] = 0;
    T(share_start(SHARE_LINK, clip.s, m, 0, "clip", "", 9, "bucket") == aid && !strcmp(copied, url));
    T(g_share.next_id == last && runs());
    // Cut since: its new cut goes into the link, and what uploads now isn't stopped
    static EditRecord cut;
    tzero(cut);
    cut.piece_count = 1, cut.pieces[0].from = 1, cut.pieces[0].to = 8;
    copied[0] = 0;
    u32 id = share_start(SHARE_LINK, clip.s, m, &cut, "clip", "", 9, 0);
    bool update = false;
    for (const ShareJob &j : g_share.jobs) update |= j.v.id == id && j.update;
    T(id != aid && update && runs() && !copied[0]);
    // The link deleted while the clip uploads: not given again
    s.deleting = true;
    T(share_press(11) == 0 && runs() && !copied[0]);
    s.deleting = false;

    // The clips of two Shares of the Timeline, saving side by side, are both followed until their saves end
    Timeline &tl = g_app.timeline;
    u32 keep_clip = tl.share_clip, keep_of = tl.share_clip_of;
    tl.share_clip = 900001, tl.share_clip_of = 1;
    tl_share_clip_set(900002, 2);
    T(tl.share_clip == 900002 && tl.share_clip_of == 2 && tl.share_left[0][0] == 900001 && tl.share_left[0][1] == 1);
    tl_share_clip_poll(); // no such saves: neither is waited for
    T(!tl.share_clip && !tl.share_left[0][0]);
    tl.share_clip = keep_clip, tl.share_clip_of = keep_of;

    for (ShareJob &j : g_share.jobs) j = {};
    tzero(g_made);
    g_r2.jobs[slot] = {};
    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(had);
    g_app.config = keep_config;
    DeleteFileW(clip.s);
    DeleteFileW(share_made_path().s);
    DeleteFileW(path_join(g_app.paths.config_dir, L"shares.tsv").s);
    DeleteFileW(path_join(g_app.paths.config_dir, L"perf.txt").s);
    T(test_dir_removed(g_app.paths.config_dir)); // nothing else was left in it
    memcpy(g_r2.shares, keep_shares, sizeof keep_shares);
    g_r2.count = keep_count;
    g_r2.loaded = keep_loaded;
    g_app.paths = keep;
}

// A link is listed as still to finish from its small copy's page until part 2 ends, however part 2 ends, so a start
// after a crash finds only links cut off between the two (tl_coming_poll)
TEST(test_share_link_coming)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    swprintf(g_app.paths.config_dir.s, MAX_PATH, L"%srekodr-tests-coming-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.config_dir.s, 0);
    g_app.paths.local_dir = g_app.paths.config_dir;
    static R2Share keep_shares[R2_MAX_SHARES];
    memcpy(keep_shares, g_r2.shares, sizeof keep_shares);
    i32 keep_count = g_r2.count;
    bool keep_loaded = g_r2.loaded;
    g_r2.loaded = true;
    g_r2.count = 0;

    static char keys[4][R2_KEY_MAX];
    T(r2_coming_list(keys, 4) == 0);
    r2_coming_note("rekodr/a/clip.mp4", true);
    r2_coming_note("rekodr/b/clip.mp4", true);
    r2_coming_note("rekodr/a/clip.mp4", true); // listed once
    T(r2_coming_list(keys, 4) == 2 && !strcmp(keys[0], "rekodr/b/clip.mp4") && !strcmp(keys[1], "rekodr/a/clip.mp4"));
    r2_coming_note("rekodr/b/clip.mp4", false);
    T(r2_coming_list(keys, 4) == 1 && !strcmp(keys[0], "rekodr/a/clip.mp4"));

    // What a start finds of it: playing, not playing, or gone from the history
    g_r2.count = 1;
    R2Share &s = g_r2.shares[0];
    s = {};
    str_set(s.key, "rekodr/a/clip.mp4");
    s.host = HOST_R2;
    s.version = 1;
    s.uploaded_us = now_us();
    s.expires_us = now_us() + 86400ll * 1000000;
    static R2Share got;
    T(r2_coming_state("rekodr/a/clip.mp4", &got) == 2 && !strcmp(got.key, "rekodr/a/clip.mp4"));
    s.paused = 1;
    T(r2_coming_state("rekodr/a/clip.mp4", &got) == 1);
    s.paused = 0;
    T(r2_coming_state("rekodr/z/clip.mp4", &got) == 0);

    // Part 2 puts the clip in: the link is off the list, and the list's file is gone
    auto run_rest = [&](i32 fail) { // 1 the clip's PUT fails, 2 it's cancelled
        r2_coming_note("rekodr/a/clip.mp4", true);
        Path file = path_join(g_app.paths.config_dir, L"copy.mp4");
        FILE *f = _wfopen(file.s, L"wb");
        for (i32 i = 0; f && i < 1000; i++) fputc('x', f);
        if (f) fclose(f);
        i32 slot = r2_new_job();
        u32 id = g_r2.jobs[slot].id;
        g_r2.jobs[slot].state = R2_UPLOADING;
        str_set(g_r2.work[slot].key, "rekodr/a/clip.mp4");
        str_set(g_r2.work[slot].title, "clip");
        g_r2.work[slot].src = file;
        R2Task t = {};
        t.kind = R2_T_UPLOAD;
        t.part = 2;
        t.conf = {"acct", "key", "secret", "bucket", "https://clips.example"};
        t.slot = slot;
        t.file = file;
        g_net = {};
        g_net.job = id;
        if (fail == 1) {
            g_net.fail_on = "PUT";
            g_net.fail_status = 500;
        } else if (fail == 2) g_net.cancel_on = "PUT";
        r2_net_fake = net_fake;
        r2_run_upload(t);
        return r2_job(id).state;
    };
    T(run_rest(0) == R2_DONE && r2_coming_list(keys, 4) == 0);
    T(GetFileAttributesW(path_join(g_app.paths.config_dir, L"links-coming.txt").s) == INVALID_FILE_ATTRIBUTES);
    // and so does a part 2 that fails: the link stays on its small copy, its page says the clip didn't finish
    g_r2.count = 1;
    s.coming = true;
    s.lost = false;
    T(run_rest(1) == R2_FAILED && r2_coming_list(keys, 4) == 0);
    T(g_r2.count == 1 && s.lost && !s.coming && !s.removed && !g_net.deleted);
    bool paged = false;
    for (i32 i = 0; i < g_net.n; i++) paged |= starts_with(g_net.log[i], "PUT ") && strstr(g_net.log[i], "page.json");
    T(paged);
    // a cancelled part 2 takes the link away
    s.coming = true;
    s.lost = false;
    T(run_rest(2) == R2_FAILED && g_net.deleted && !s.lost);
    s.lost = false;

    r2_net_fake = 0;
    g_net = {};
    g_r2.discord_count = 0;
    DeleteFileW(path_join(g_app.paths.config_dir, L"shares.tsv").s);
    DeleteFileW(path_join(g_app.paths.config_dir, L"perf.txt").s);
    T(test_dir_removed(g_app.paths.config_dir)); // nothing else was left in it
    memcpy(g_r2.shares, keep_shares, sizeof keep_shares);
    g_r2.count = keep_count;
    g_r2.loaded = keep_loaded;
    g_app.paths = keep;
}

// A bucket that holds what is put in it: the names of its files, listed and deleted as R2 does. The upload's lock and
// the rest are net_fake's.
static struct {
    char keys[16][R2_KEY_MAX];
    i32  n;
    bool no_clip; // a clip's PUT fails
    bool quit;    // Rekodr quits as a clip's PUT goes
    bool cancel;  // and the job running is cancelled just before
    u32  clip_by[8]; // the job of each clip put in, in order
    i32  clips;
    i32  deletes;    // files deleted
} g_held;

static u32 held_fake(const char *method, const char *where, const char *query, const char *cond, R2Progress *p,
                     char *resp, i32 cap, char *etag, i32 etag_cap)
{
    if (!starts_with(where, "rekodr/") && !strstr(query, "list-type"))
        return net_fake(method, where, query, cond, p, resp, cap, etag, etag_cap);
    i32 at = 0;
    while (at < g_held.n && strcmp(g_held.keys[at], where)) at++;
    if (cap) resp[0] = 0;
    if (!strcmp(method, "PUT")) {
        if (g_held.no_clip && strstr(where, "/clip.mp4")) return 403;
        if (g_held.quit && strstr(where, "/clip.mp4")) {
            for (i32 i = 0; i < COUNT(g_r2.jobs) && g_held.cancel; i++)
                if (g_r2.jobs[i].state == R2_UPLOADING) g_r2.cancel[i] = 1;
            InterlockedExchange(&g_r2.stop, 1);
            return 0;
        }
        if (at == COUNT(g_held.keys)) return 500;
        if (at == g_held.n) str_set(g_held.keys[g_held.n++], where);
        if (p && strstr(where, "/clip.mp4") && g_held.clips < COUNT(g_held.clip_by))
            g_held.clip_by[g_held.clips++] = p->job;
    } else if (!strcmp(method, "DELETE")) {
        g_held.deletes++;
        if (at < g_held.n && at != --g_held.n) str_set(g_held.keys[at], g_held.keys[g_held.n]);
        return 204;
    } else if (strstr(query, "list-type")) {
        i32 len = snprintf(resp, cap, "<ListBucketResult>");
        for (i32 i = 0; i < g_held.n; i++)
            len += snprintf(resp + len, cap - len, "<Contents><Key>%s</Key><Size>1000</Size></Contents>",
                            g_held.keys[i]);
        snprintf(resp + len, cap - len, "</ListBucketResult>");
    }
    return 200;
}

static bool held_small_copy(const char *key) // whether the small copy of link `key` is in it
{
    char small_key[R2_KEY_MAX];
    r2_social_key(key, small_key);
    for (i32 i = 0; i < g_held.n; i++)
        if (!strcmp(g_held.keys[i], small_key)) return true;
    return false;
}

// One two-part link against that bucket, in a config folder of its own: its parts' uploads and its delete, run here as
// the worker runs them. `ok` is false with no ffmpeg to make the clip.
struct HeldLink {
    Paths     keep = g_app.paths;
    R2Share  *keep_shares = (R2Share *)malloc(sizeof g_r2.shares);
    i32       keep_count = g_r2.count;
    bool      keep_loaded = g_r2.loaded;
    R2Fetched keep_fetched = g_r2.fetched;
    i64       keep_usage = g_r2.usage_us;
    decltype(r2_net_fake) keep_fake = r2_net_fake;
    Path      made = {}; // the clip, and its small copy
    R2Task    t = {};
    u32       id = 0;
    bool      ok = false;

    HeldLink(const wchar_t *name)
    {
        wchar_t temp[MAX_PATH];
        GetTempPathW(MAX_PATH, temp);
        swprintf(g_app.paths.config_dir.s, MAX_PATH, L"%srekodr-tests-%s-%lu", temp, name, GetCurrentProcessId());
        CreateDirectoryW(g_app.paths.config_dir.s, 0);
        g_app.paths.local_dir = g_app.paths.config_dir;
        memcpy(keep_shares, g_r2.shares, sizeof g_r2.shares);
        g_r2.fetched = {};
        g_r2.usage_us = 1; // 9.5 GB free: no room is cleared
        g_r2.loaded = true;
        g_r2.count = 0;
        r2_net_fake = held_fake;
        g_net = {};
        g_held = {};
        t.conf = {"acct", "key", "secret", "bucket", "https://clips.example"};
        t.seconds = 2;
        Path ffmpeg = {};
        if (!test_ffmpeg(&ffmpeg)) return;
        made = path_join(g_app.paths.config_dir, L"made.mp4");
        wchar_t args[2048] = {};
        static const char *const gen[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-y", "-f", "lavfi", "-i",
                                          "testsrc=size=320x180:rate=30:duration=2", "-pix_fmt", "yuv420p"};
        arg_list(args, COUNT(args), gen, COUNT(gen));
        cmd_arg(args, COUNT(args), made.s);
        ok = proc_run(ffmpeg.s, args, 60000, 0, 0) == 0;
        T(ok);
    }
    ~HeldLink()
    {
        r2_net_fake = keep_fake;
        g_net = {};
        g_held = {};
        g_r2.discord_count = 0;
        DeleteFileW(made.s);
        DeleteFileW(path_join(g_app.paths.config_dir, L"shares.tsv").s);
        DeleteFileW(path_join(g_app.paths.config_dir, L"perf.txt").s);
        T(test_dir_removed(g_app.paths.config_dir)); // nothing else was left in it
        memcpy(g_r2.shares, keep_shares, sizeof g_r2.shares);
        free(keep_shares);
        g_r2.count = keep_count;
        g_r2.loaded = keep_loaded;
        g_r2.fetched = keep_fetched;
        g_r2.usage_us = keep_usage;
        g_app.paths = keep;
    }

    Path copy_of_made(const wchar_t *name)
    {
        Path p = path_join(g_app.paths.config_dir, name);
        T(CopyFileW(made.s, p.s, FALSE));
        return p;
    }
    void job()
    {
        t.kind = R2_T_UPLOAD;
        t.slot = r2_new_job();
        id = g_r2.jobs[t.slot].id;
        str_set(g_r2.work[t.slot].title, "clip");
        g_r2.work[t.slot].src = made;
    }
    void small_copy() // part 1: the small copy and the page; the link goes out
    {
        job();
        t.part = 1;
        t.coming = 1000;
        t.hours = 24;
        t.file = {};
        t.social = copy_of_made(L"social.mp4");
        r2_run_upload(t);
        T(g_r2.count == 1 && g_r2.shares[0].coming && r2_job(id).early && g_held.n == 3);
    }
    R2State clip() // part 2: the clip into it
    {
        t.part = 2;
        t.social = {};
        t.file = copy_of_made(L"copy.mp4");
        r2_run_upload(t);
        return r2_job(id).state;
    }
    void delete_link() // as Delete: the bucket is empty of it and it's gone from the history
    {
        R2Task d = {};
        d.kind = R2_T_DELETE;
        d.conf = t.conf;
        str_set(d.key, g_r2.shares[0].key);
        r2_run_delete(d);
        T(g_r2.count == 0 && g_held.n == 0);
        g_r2.count = g_held.n = 0;
    }
    void restart() // the history read again, as a start does
    {
        g_r2.loaded = false;
        g_r2.count = 0;
        AcquireSRWLockExclusive(&g_r2.lock);
        r2_load_locked();
        ReleaseSRWLockExclusive(&g_r2.lock);
    }
};

// The bucket listed while a link's clip is still coming, after a restart too, or after it didn't finish uploading:
// the link isn't taken for one deleted outside Rekodr, so it stays listed as playing and Delete empties the bucket of
// it. One whose small copy is gone too is marked removed.
TEST(test_share_listed_while_coming)
{
    HeldLink h(L"listed");
    if (!h.ok) {
        test_skip("test_share_listed_while_coming", "no ffmpeg");
        return;
    }
    const R2Conf &conf = h.t.conf;
    const R2Share &s = g_r2.shares[0];

    // Listed between the two parts
    h.small_copy();
    T(r2_bucket_bytes(conf) == 3000 && r2_share_live(s));
    T(h.clip() == R2_DONE && g_held.n == 4 && r2_share_live(s));
    T(r2_bucket_bytes(conf) == 4000 && r2_share_live(s));
    h.delete_link();

    // Listed after a restart between them: the history doesn't say that the clip was coming
    h.small_copy();
    h.restart();
    T(r2_bucket_bytes(conf) == 3000 && g_r2.count == 1 && !s.coming && r2_share_live(s));
    r2_coming_note(s.key, false);
    h.delete_link();

    // Listed after the clip didn't go up
    h.small_copy();
    g_held.no_clip = true;
    T(h.clip() == R2_FAILED && s.lost && g_held.n == 3);
    T(r2_bucket_bytes(conf) == 3000 && r2_share_live(s));
    h.delete_link();

    // Its files deleted outside Rekodr
    h.small_copy();
    T(h.clip() == R2_FAILED && s.lost);
    g_held.n = 0;
    T(r2_bucket_bytes(conf) == 0 && s.removed);
}

// Quitting while a link's clip uploads leaves the link one still to finish, which a later start does, also when that
// start quits too. A link cancelled or deleted is never finished: it leaves the list, and the bucket, for good.
TEST(test_share_quit_while_coming)
{
    HeldLink h(L"quit");
    if (!h.ok) {
        test_skip("test_share_quit_while_coming", "no ffmpeg");
        return;
    }
    static char keys[4][R2_KEY_MAX];
    const R2Share &s = g_r2.shares[0];
    auto quitting = [&](auto upload) { // Rekodr quits as `upload` puts the clip up
        g_held.quit = true;
        R2State st = upload();
        T(g_r2.stop);
        InterlockedExchange(&g_r2.stop, 0);
        g_held.quit = false;
        return st;
    };
    auto clip = [&]() { return h.clip(); };
    // What a start puts into it, in place (share_update_link): the clip, and a small copy when cards can't play the
    // clip itself
    auto finish = [&](bool small_copy) {
        h.job();
        h.t.part = 0;
        h.t.keep = true;
        h.t.hours = -1;
        h.t.social = {};
        if (small_copy) h.t.social = h.copy_of_made(L"social.mp4");
        h.t.file = h.copy_of_made(L"copy.mp4");
        str_set(h.t.key, s.key);
        str_set(h.t.replace, s.key);
        r2_run_upload(h.t);
        h.t.keep = false;
        h.t.key[0] = h.t.replace[0] = 0;
        return r2_job(h.id).state;
    };

    h.small_copy();
    T(quitting(clip) == R2_FAILED && g_r2.count == 1 && s.coming && !s.lost && r2_share_live(s) && g_held.n == 3);
    T(r2_coming_list(keys, 4) == 1 && !strcmp(keys[0], s.key));
    h.restart();
    T(g_r2.count == 1 && r2_share_live(s));
    T(quitting([&]() { return finish(true); }) == R2_FAILED && r2_share_live(s) && r2_coming_list(keys, 4) == 1);
    h.restart();
    i32 deletes = g_held.deletes;
    T(finish(true) == R2_DONE && r2_share_live(s) && r2_coming_list(keys, 4) == 0);
    T(s.social == 1 && g_held.n == 4 && held_small_copy(s.key) && g_held.deletes == deletes);
    T(finish(false) == R2_DONE && r2_share_live(s)); // cards play the clip: the small copy goes
    T(s.social == 0 && g_held.n == 3 && !held_small_copy(s.key) && g_held.deletes == deletes + 1);
    h.delete_link();

    // Cancelled as Rekodr quits: deleted
    h.small_copy();
    g_held.cancel = true;
    T(quitting(clip) == R2_FAILED);
    g_held.cancel = false;
    T(g_r2.count == 0 && g_held.n == 0 && r2_coming_list(keys, 4) == 0);

    // Deleted while the clip uploads, then a quit: not one to finish
    h.small_copy();
    g_r2.shares[0].deleting = true;
    T(quitting(clip) == R2_FAILED && r2_coming_list(keys, 4) == 0);
    g_r2.shares[0].deleting = false;
    h.delete_link();

    // Cancelled before part 2 gets its turn: deleted from then on, whatever comes first, the delete or a quit. With
    // the clip's copy still waiting to be made there is no part 2, and the job ends at once, also just before its link
    // goes out.
    T(!g_r2.thread);
    for (i32 waiting = 0; waiting < 3 && !g_r2.thread; waiting++) {
        h.small_copy();
        if (waiting == 2) g_r2.jobs[h.t.slot].early = false;
        SaveJobView &v = g_app.saving.jobs[0], keep_view = v;
        if (waiting) {
            v = {};
            v.id = g_r2.work[h.t.slot].save = 900001;
            v.state = SAVE_CANCELLED;
        }
        i32 tasks = g_r2.task_count;
        g_r2.thread = (HANDLE)(intptr_t)-2; // the worker counts as started, so none starts
        r2_cancel(h.id);
        g_r2.thread = 0;
        v = keep_view;
        T(g_r2.task_count == tasks + 1 && g_r2.tasks[tasks].kind == R2_T_DELETE);
        T(!strcmp(g_r2.tasks[tasks].key, s.key) && s.deleting && r2_coming_list(keys, 4) == 0);
        T((r2_job(h.id).state == R2_FAILED) == (waiting > 0));
        g_r2.task_count = tasks;
        h.restart();
        T(g_r2.count == 1 && s.deleting && !r2_share_live(s)); // a quit here: the next start deletes it
        h.delete_link();
    }
}

// A clip shared, cut while it still uploads into its link, and shared again: the cut goes into the same link after the
// first upload, so the link ends on it. Only the first one's small copy is deleted, as cards play the cut itself. The
// copies go through Share's own queue and the uploads through the worker's, each in the order it was asked for, with
// every copy made before any upload ends.
TEST(test_share_cut_while_coming)
{
    HeldLink h(L"cut");
    T(!g_r2.thread);
    if (!h.ok || g_r2.thread) {
        test_skip("test_share_cut_while_coming", "no ffmpeg");
        return;
    }
    save_stop();
    static Saving keep_saving;
    keep_saving = g_app.saving;
    static Config keep_config;
    keep_config = g_app.config;
    i64 keep_billing = g_r2.billing_us;
    i32 keep_tasks = g_r2.task_count;
    g_share_q.thread = GetCurrentThread(); // a pseudo handle: save_queue starts no worker
    g_share_q.count = 0;
    g_r2.thread = (HANDLE)(intptr_t)-2; // nor does r2_queue
    g_r2.task_count = 0;
    Config &c = g_app.config;
    str_set(c.r2_account, "acct");
    str_set(c.r2_bucket, "bucket");
    str_set(c.r2_public_url, "https://clips.example");
    c.share_link_page = true;
    c.social_copy_mb = 20;
    for (auto &e : c.sounds) e.on = false;
    r2_key_store("k");
    g_r2.usage_us = g_r2.billing_us = now_us();
    ImGuiContext *had = ImGui::GetCurrentContext(), *ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    static char copied[512];
    copied[0] = 0;
    ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext *, const char *u) { str_set(copied, u); };
    for (ShareJob &j : g_share.jobs) j = {};
    tzero(g_made);
    g_made.loaded = true;
    MediaInfo m = {};
    m.duration = 120, m.width = 1920, m.height = 1080, m.fps = 60, m.track_count = 1;

    i32 made = 0;
    auto make = [&]() { // the next copy in Share's queue is made
        u32 id = g_share_q.items[0].id;
        g_share_q.count--;
        memmove(g_share_q.items, g_share_q.items + 1, g_share_q.count * sizeof g_share_q.items[0]);
        wchar_t name[32];
        swprintf(name, COUNT(name), L"copy%d.mp4", made++);
        SaveJobView *v = save_view(id);
        T(v);
        if (!v) return;
        wide_to_utf8(h.copy_of_made(name).s, v->path, sizeof v->path);
        v->state = SAVE_DONE;
        Event e = {};
        e.kind = EV_SAVE;
        e.b = id;
        r2_on_save_event(e);
    };
    auto upload = [&]() { // the worker's next upload
        static R2Task t;
        t = g_r2.tasks[0];
        g_r2.task_count--;
        memmove(g_r2.tasks, g_r2.tasks + 1, g_r2.task_count * sizeof g_r2.tasks[0]);
        T(t.kind == R2_T_UPLOAD);
        if (t.kind == R2_T_UPLOAD) r2_run_upload(t);
        share_poll();
    };
    auto r2_of = [&](u32 id) {
        for (const ShareJob &j : g_share.jobs)
            if (id && j.v.id == id) return j.r2;
        return 0u;
    };

    // Shared: the small copy is up and the link is out, the clip's copy still waiting
    u32 first = share_start(SHARE_LINK, h.made.s, m, 0, "clip", "", 9, 0);
    T(g_share_q.count == 2);
    if (g_share_q.count == 2) make();
    T(g_r2.task_count == 1);
    if (g_r2.task_count) upload();
    const R2Share &s = g_r2.shares[0];
    T(g_r2.count == 1 && s.coming && share_job(first).early && copied[0] && !strcmp(copied, s.url));
    char key[R2_KEY_MAX];
    str_set(key, s.key);

    // Cut and shared again, then every copy is made, and only then the uploads go
    static EditRecord cut;
    tzero(cut);
    cut.piece_count = 1, cut.pieces[0].from = 1, cut.pieces[0].to = 100;
    u32 second = share_start(SHARE_LINK, h.made.s, m, &cut, "clip", "", 9, 0);
    u32 job1 = r2_of(first), job2 = r2_of(second);
    T(second && second != first && job1 && job2 && job1 != job2 && share_job(first).state < SHARE_DONE);
    for (i32 i = 0; i < 8 && g_share_q.count; i++) make();
    T(g_r2.task_count == 2);
    for (i32 i = 0; i < 8 && g_r2.task_count; i++) upload();

    T(g_held.clips == 2 && g_held.clip_by[0] == job1 && g_held.clip_by[1] == job2); // the cut last
    T(g_r2.count == 1 && !strcmp(s.key, key) && s.version == 2 && s.lib_key == 9 && r2_share_live(s) && !s.coming);
    T(fabs(s.seconds - 99) < 0.01);
    T(s.social == 0 && g_held.n == 3 && !held_small_copy(s.key) && g_held.deletes == 1);
    T(share_job(first).state == SHARE_DONE && share_job(second).state == SHARE_DONE && !strcmp(copied, s.url));

    for (ShareJob &j : g_share.jobs) j = {};
    tzero(g_made);
    for (R2Job &j : g_r2.jobs)
        if (j.id == job1 || j.id == job2) j = {};
    DeleteFileW(share_made_path().s);
    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(had);
    r2_key_store("");
    g_r2.thread = 0;
    g_r2.task_count = keep_tasks;
    g_r2.billing_us = keep_billing;
    g_share_q.thread = 0;
    g_share_q.count = 0;
    g_app.saving = keep_saving;
    g_app.config = keep_config;
}

static char g_held_copied[512]; // what Share put on the clipboard

// Clips shared, in a config folder of its own: the bucket set up, Share's queue and the link worker
// held, so nothing is copied or uploaded, and nothing reaches the clipboard (g_held_copied).
struct HeldShares {
    Paths     keep = g_app.paths;
    R2Share  *keep_shares = (R2Share *)malloc(sizeof g_r2.shares);
    Saving   *keep_saving = (Saving *)malloc(sizeof(Saving));
    Config   *keep_config = (Config *)malloc(sizeof(Config));
    i32       keep_count = g_r2.count, keep_tasks = g_r2.task_count;
    bool      keep_loaded = g_r2.loaded;
    i64       keep_usage = g_r2.usage_us, keep_billing = g_r2.billing_us;
    i8        keep_has = g_r2.has_key;
    u32       from = g_r2.next_id;
    ImGuiContext *had = ImGui::GetCurrentContext(), *ctx = ImGui::CreateContext();
    MediaInfo m = {};

    HeldShares(const wchar_t *name)
    {
        T(!g_r2.thread);
        wchar_t temp[MAX_PATH];
        GetTempPathW(MAX_PATH, temp);
        swprintf(g_app.paths.config_dir.s, MAX_PATH, L"%srekodr-tests-%s-%lu", temp, name, GetCurrentProcessId());
        CreateDirectoryW(g_app.paths.config_dir.s, 0);
        g_app.paths.local_dir = g_app.paths.config_dir;
        g_app.paths.settings = path_join(g_app.paths.config_dir, L"settings.ini");
        save_stop();
        memcpy(keep_shares, g_r2.shares, sizeof g_r2.shares);
        *keep_saving = g_app.saving;
        *keep_config = g_app.config;
        g_share_q.thread = GetCurrentThread(); // a pseudo handle: save_queue starts no worker
        g_share_q.count = 0;
        g_r2.thread = (HANDLE)(intptr_t)-2; // nor does r2_queue
        g_r2.task_count = 0;
        g_r2.loaded = true;
        g_r2.count = 0;
        g_r2.usage_us = g_r2.billing_us = now_us();
        r2_key_store("k");
        Config &c = g_app.config;
        str_set(c.r2_account, "acct");
        str_set(c.r2_bucket, "bucket");
        str_set(c.r2_public_url, "https://clips.example");
        c.save_dir = g_app.paths.config_dir;
        c.share_link_page = true;
        c.share_link_hours = 24;
        for (auto &e : c.sounds) e.on = false;
        ImGui::SetCurrentContext(ctx);
        g_held_copied[0] = 0;
        ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext *, const char *u) {
            str_set(g_held_copied, u);
        };
        for (ShareJob &j : g_share.jobs) j = {};
        tzero(g_made);
        g_made.loaded = true;
        g_share_link_hours = -1;
        m.duration = 10, m.width = 1280, m.height = 720, m.fps = 30, m.track_count = 1;
    }
    ~HeldShares()
    {
        for (ShareJob &j : g_share.jobs) j = {};
        tzero(g_made);
        g_share_link_hours = -1;
        for (i32 i = 0; i < COUNT(g_r2.jobs); i++)
            if (g_r2.jobs[i].id > from) g_r2.jobs[i] = {}, g_r2.work[i] = {}, g_r2.cancel[i] = 0;
        ImGui::SetCurrentContext(had);
        ImGui::DestroyContext(ctx);
        r2_key_store("");
        g_r2.has_key = keep_has;
        g_r2.thread = 0;
        SecureZeroMemory(g_r2.tasks, sizeof g_r2.tasks);
        g_r2.task_count = keep_tasks;
        g_r2.usage_us = keep_usage;
        g_r2.billing_us = keep_billing;
        g_share_q.thread = 0;
        g_share_q.count = 0;
        install_delete_now(g_app.paths.config_dir.s);
        memcpy(g_r2.shares, keep_shares, sizeof g_r2.shares);
        g_app.saving = *keep_saving;
        g_app.config = *keep_config;
        free(keep_shares);
        free(keep_saving);
        free(keep_config);
        g_r2.count = keep_count;
        g_r2.loaded = keep_loaded;
        g_app.paths = keep;
    }

    Path file(const wchar_t *name, const char *text)
    {
        Path p = path_join(g_app.paths.config_dir, name);
        FILE *f = _wfopen(p.s, L"wb");
        T(f);
        if (f) fputs(text, f), fclose(f);
        return p;
    }
    ShareJob *job(u32 id)
    {
        for (ShareJob &j : g_share.jobs)
            if (id && j.v.id == id) return &j;
        return 0;
    }
    R2Work *work(u32 id) // the link job of Share `id`
    {
        ShareJob *j = job(id);
        for (i32 i = 0; j && j->r2 && i < COUNT(g_r2.jobs); i++)
            if (g_r2.jobs[i].id == j->r2) return &g_r2.work[i];
        return 0;
    }
    R2Share &link(const char *id, const wchar_t *path) // a bucket link in the history that plays
    {
        R2Share &s = g_r2.shares[g_r2.count++];
        s = {};
        snprintf(s.key, sizeof s.key, "rekodr/%s/clip.mp4", id);
        snprintf(s.url, sizeof s.url, "https://clips.example/%s", id);
        wide_to_utf8(path, s.path, sizeof s.path);
        s.host = HOST_R2;
        s.version = 1;
        s.uploaded_us = now_us();
        return s;
    }
};

// What's shared from the Timeline, the Clip saved popup and the pipe, none of which know the clip's card, counts as the
// clip's: deleting the clip counts its links, stops those on their way and deletes the rest. A file outside the save
// folder has no card.
TEST(test_share_clip_card)
{
    HeldShares h(L"card");
    Path clip = h.file(L"clip.mp4", "one"), copy = h.file(L"copy.mp4", "a copy"), small_copy = h.file(L"small.mp4", "two 2");
    u64 card = lib_file_key_w(clip.s), other = lib_file_key_w(small_copy.s);
    T(card && other && card != other);

    // The clip's file shared: its link is on its way
    u32 id = share_clip(clip.s, h.m, "", 0, "bucket", 0, SHARE_AS_IS, "test");
    ShareJob *j = h.job(id);
    R2Work *w = h.work(id);
    T(j && w && j->v.state < SHARE_DONE && j->lib_key == card && w->lib_key == card);
    share_clip_delete(card);
    T(j && j->cancelled && j->v.state == SHARE_FAILED);

    // A Share of the buffer, the link up before its clip is saved
    static const char url[] = "https://clips.example/AAAAAAAAAAAAAAAA";
    g_r2.task_count = 0;
    h.link("AAAAAAAAAAAAAAAA", copy.s);
    SaveJobView &save = g_app.saving.jobs[0];
    save = {};
    save.id = 900001;
    save.state = SAVE_DONE;
    wide_to_utf8(copy.s, save.path, sizeof save.path);
    ShareJob &b = g_share.jobs[COUNT(g_share.jobs) - 1];
    b = {};
    b.v.id = ++g_share.next_id, b.v.kind = SHARE_LINK, b.v.state = SHARE_DONE;
    b.copy = save.id;
    str_set(b.v.url, url);
    share_range_saved(b.v.id, clip.s, h.m);
    T(g_r2.shares[0].lib_key == card && g_made.count == 1 && g_made.items[0].lib_key == card);

    // Another, its small copy and the link out, its clip's copy still being made
    R2Share &s = h.link("BBBBBBBBBBBBBBBB", L"");
    s.coming = true;
    i32 slot = r2_new_job();
    g_r2.jobs[slot].state = R2_UPLOADING;
    str_set(g_r2.work[slot].key, s.key);
    save.state = SAVE_RUNNING;
    save.path[0] = 0;
    b.v.id = ++g_share.next_id, b.v.state = SHARE_UPLOADING;
    b.handed = true;
    b.r2 = g_r2.jobs[slot].id;
    share_range_saved(b.v.id, small_copy.s, h.m);
    char path[MAX_PATH * 3];
    wide_to_utf8(small_copy.s, path, sizeof path);
    T(s.lib_key == other && !strcmp(s.path, path) && g_r2.work[slot].lib_key == other && b.lib_key == other);

    // Each clip deleted takes its own link
    char cant[128];
    T(share_clip_delete_preview(card, cant, sizeof cant) == 1 && !cant[0]);
    T(share_clip_delete_preview(other, cant, sizeof cant) == 1);
    share_clip_delete(card);
    T(g_r2.shares[0].deleting && !s.deleting && g_made.count == 0 && b.v.state == SHARE_UPLOADING);
    share_clip_delete(other);
    T(s.deleting && b.cancelled && g_r2.cancel[slot]);

    // Not in the save folder
    g_app.config.save_dir = path_join(g_app.paths.config_dir, L"clips");
    g_r2.task_count = 0;
    j = h.job(share_clip(clip.s, h.m, "", 0, "bucket", 0, SHARE_AS_IS, "test"));
    T(j && j->v.state < SHARE_DONE && !j->lib_key);
}

// The Clip saved popup and the pipe's "share" know a clip by its file, and share it as its card's Share does: with its
// edit, the editor's unsaved changes included, from the original of one that's rendered, and not at all while the edit
// can't be read. A file that's no clip of the library has no edit.
TEST(test_share_clip_by_file)
{
    char had_mon[16] = {};
    bool set_mon = GetEnvironmentVariableA("REKODR_MONITOR", had_mon, sizeof had_mon) != 0;
    bool set_test = GetEnvironmentVariableW(L"REKODR_TEST", 0, 0) != 0;
    SetEnvironmentVariableA("REKODR_MONITOR", "off"); // the notice's window
    if (!set_test) SetEnvironmentVariableW(L"REKODR_TEST", L"1");
    HeldShares h(L"byfile");
    g_app.config.share_max_mb = 0.01; // links, which the held worker keeps
    Path save = g_app.config.save_dir = path_join(g_app.paths.config_dir, L"save");
    Path source = save_source_dir(save, 2026), clips = save_clips_dir(save, 2026);
    SHCreateDirectoryExW(0, source.s, 0);
    h.file(L"save\\Clips\\2026\\One.mp4", "one");
    h.file(L"save\\Clips\\2026\\Two.mp4", "two, rendered");
    h.file(L"save\\Clips\\2026\\Source\\Two.mp4", "two, as it was saved");
    Path one = path_join(clips, L"One.mp4"), two = path_join(clips, L"Two.mp4"), orig = path_join(source, L"Two.mp4");
    Path other = h.file(L"One.mp4", "no clip of Rekodr's");

    Library &lib = g_app.library;
    Editor &ed = g_app.editor;
    static LibItem had_item, had_ed_item, card;
    static EditRecord had_edit, cut;
    had_item = lib.items[0], had_ed_item = ed.item, had_edit = ed.edit;
    i32 had_items = lib.item_count;
    bool had_dirty = ed.dirty;
    ed.dirty = false;
    lib.item_count = 0;
    memset(&card, 0, sizeof card);
    str_set(card.name, "One"), str_set(card.ext, ".mp4");
    card.year = 2026, card.key = 77, card.probed = true, card.info = h.m;
    tzero(cut);
    cut.piece_count = 1, cut.pieces[0].from = 1, cut.pieces[0].to = 4;
    Path edit = lib_edit_path(card);
    T(edit_write(edit, cut));
    T(edit_write(path_join(save_data_dir(save), L"Two.rkdr"), cut));
    static EditRecord kept; // as it reads back
    T(edit_read(edit, &kept) && kept.piece_count == 1);

    auto share = [&](const Path &file, bool *unread) {
        for (ShareJob &j : g_share.jobs) j = {};
        return h.job(lib_share_file(file.s, h.m, "", "test", unread, 0, 0));
    };
    auto made_of = [&](const Path &file, const Path &from, const EditRecord *e) {
        bool unread = true;
        ShareJob *j = share(file, &unread);
        return !unread && j && j->source == share_source_hash(from.s, e);
    };
    T(made_of(one, one, &kept)); // in the save folder, not listed yet
    T(!wcscmp(lib_share_source(two.s).s, orig.s) && made_of(two, orig, &kept)); // rendered
    T(made_of(other, other, 0));
    lib.items[0] = card;
    lib.item_count = 1;
    bool unread = true;
    ShareJob *j = share(one, &unread);
    T(!unread && j && j->lib_key == 77 && j->source == share_source_hash(one.s, &kept));

    ed.item = card, ed.edit = kept, ed.dirty = true;
    ed.edit.pieces[0].to = 3;
    T(made_of(one, one, &ed.edit)); // not saved yet
    ed.dirty = false;

    // The popup's button, then with the edit held
    Toast &t = g_toast_saved;
    auto press = [&] {
        for (ShareJob &x : g_share.jobs) x = {};
        toast_notice("Clip saved", "", false);
        t.failed = false;
        wide_to_utf8(one.s, t.path, sizeof t.path);
        toast_share(t);
        return h.job(t.share);
    };
    j = press();
    T(t.sharing == TSH_RUNNING && j && j->source == share_source_hash(one.s, &kept));
    HANDLE held = CreateFileW(edit.s, GENERIC_READ, 0, 0, OPEN_EXISTING, 0, 0);
    T(held != INVALID_HANDLE_VALUE);
    j = press();
    T(!j && t.sharing == TSH_NONE && t.failed && !wcscmp(t.title, L"Clip not shared"));
    unread = false;
    T(!share(one, &unread) && unread);

    // Share raw file's window says that the edit isn't in the file: for an original with one, also while it can't be
    // read, and not for the rendered copy, which has it, nor for a clip without one
    RawUi had_raw = g_rawui;
    auto raw_says = [](const Path &file) {
        raw_ui_open_file(file.s);
        return g_rawui.edited;
    };
    T(raw_says(one));
    CloseHandle(held);
    T(raw_says(one) && !raw_says(other));
    str_set(lib.items[0].name, "Two"), lib.items[0].rendered = true;
    T(raw_says(orig) && !raw_says(two));
    static EditRecord kept_height; // as its game's clips are kept, not edited
    tzero(kept_height);
    kept_height.height = 480;
    T(edit_write(lib_edit_path(lib.items[0]), kept_height) && !raw_says(orig));
    T(DeleteFileW(lib_edit_path(lib.items[0]).s) && !raw_says(orig));
    g_rawui = had_raw;

    toast_hide(t);
    t.path[0] = 0, t.share = 0;
    ed.item = had_ed_item, ed.edit = had_edit, ed.dirty = had_dirty;
    lib.items[0] = had_item, lib.item_count = had_items;
    SetEnvironmentVariableA("REKODR_MONITOR", set_mon ? had_mon : 0);
    if (!set_test) SetEnvironmentVariableW(L"REKODR_TEST", 0);
}

// A link whose clip was edited since gets the clip as it is now: one at a time, not over a game, a save, the editor or
// an edit that can't be read, nor while the bucket takes nothing. One that fails is tried again later and later, and
// told once. A paused one gets it first when it's asked to play again.
TEST(test_old_links)
{
    char had_mon[16] = {};
    bool set_mon = GetEnvironmentVariableA("REKODR_MONITOR", had_mon, sizeof had_mon) != 0;
    bool set_test = GetEnvironmentVariableW(L"REKODR_TEST", 0, 0) != 0;
    SetEnvironmentVariableA("REKODR_MONITOR", "off"); // the notice's window
    if (!set_test) SetEnvironmentVariableW(L"REKODR_TEST", L"1");
    HeldShares h(L"old");
    Path save = g_app.config.save_dir = path_join(g_app.paths.config_dir, L"save");
    SHCreateDirectoryExW(0, save_clips_dir(save, 2026).s, 0);
    Path one = h.file(L"save\\Clips\\2026\\One.mp4", "one");

    Library &lib = g_app.library;
    Editor &ed = g_app.editor;
    static LibItem had_item, had_ed_item;
    static EditRecord had_edit, cut, kept;
    had_item = lib.items[0], had_ed_item = ed.item, had_edit = ed.edit;
    Path had_path = ed.path;
    i32 had_items = lib.item_count;
    bool had_dirty = ed.dirty, had_open = ed.open, had_scan = lib.scanning;
    Str64 had_game = g_app.audio.game;
    auto had_old = g_old_links;
    g_old_links = {};
    g_app.audio.game.s[0] = 0;
    ed.dirty = ed.open = lib.scanning = false;
    LibItem &card = lib.items[0];
    memset(&card, 0, sizeof card);
    str_set(card.name, "One"), str_set(card.ext, ".mp4");
    card.year = 2026, card.key = 77, card.probed = true, card.info = h.m;
    lib.item_count = 1;
    tzero(cut);
    cut.piece_count = 1, cut.pieces[0].from = 1, cut.pieces[0].to = 4;
    Path edit = lib_edit_path(card);
    T(edit_write(edit, cut) && edit_read(edit, &kept));

    R2Share &s = h.link("AAAAAAAAAAAAAAAA", one.s);
    s.lib_key = 77;
    str_set(s.title, "One");
    auto look = [&](bool saving = false) { // the job it started, 0 for none
        g_share_q.count = 0; // the updates before left theirs
        for (SaveJobView &v : g_app.saving.jobs) v = {};
        g_app.saving.jobs_running = saving;
        g_old_links.next_us = 1;
        old_links_tick();
        return g_old_links.job;
    };
    auto into = [&](u32 id, const R2Share &to) { // whether job `id` updates link `to`
        R2Work *w = h.work(id);
        return w && w->keep && !strcmp(w->reuse, to.key);
    };
    auto fail = [&](u32 id) {
        ShareJob *j = h.job(id);
        T(j && j->r2);
        if (j) r2_job_end(j->r2, false, "", "No answer");
        old_links_tick();
        return !g_old_links.job;
    };
    auto told = [&] { // whether a notice came since the last look
        bool is = g_toast_saved.open;
        if (is) toast_hide(g_toast_saved);
        return is;
    };
    told();

    // The editor's save marks it
    T(!look());
    ed.item = card, ed.edit = kept, ed.path = one, ed.open = ed.dirty = true;
    ed_save_record();
    T(!ed.dirty && s.edited);
    T(!look()); // still open in the editor
    ed.open = false;

    // What it waits for, none of it a try
    str_set(g_app.audio.game.s, "game.exe");
    T(!look());
    g_app.audio.game.s[0] = 0;
    T(!look(true));
    g_r2.usage_us = 0;
    T(!look());
    g_r2.usage_us = now_us();
    HANDLE held = CreateFileW(edit.s, GENERIC_READ, 0, 0, OPEN_EXISTING, 0, 0);
    T(held != INVALID_HANDLE_VALUE && !look());
    CloseHandle(held);
    T(!s.update_tries && s.edited && !told() && !look()); // looked at again a little later
    s.update_next_us = 0;

    // Its tries, each later than the one before, and told once
    const i64 minute = 60ll * 1000000;
    u32 id = look();
    T(id && into(id, s) && fail(id) && told());
    T(s.update_tries == 1 && s.edited && s.update_next_us > now_us() + 9 * minute && !look());
    s.update_next_us = 0;
    id = look();
    T(id && fail(id) && !told() && s.update_tries == 2 && s.update_next_us > now_us() + 59 * minute);
    for (i32 i = 0; i < 2; i++) {
        s.update_next_us = 0;
        id = look();
        T(id && fail(id) && s.update_next_us > now_us() + 359 * minute && s.update_next_us < now_us() + 361 * minute);
    }
    T(!told());

    // Paused: left alone until it's asked to play again, then it gets its new version first, at once by hand
    s.paused = 2;
    s.update_next_us = 0;
    T(!look());
    i32 tasks = g_r2.task_count;
    r2_move(s.key, false, 0);
    T(s.bring == 1 && s.paused == 2 && g_r2.task_count == tasks);
    s.update_next_us = now_us() + minute;
    T(!look());
    r2_resume(s.key);
    T(s.bring == 2 && s.paused == 2 && !s.update_tries && g_r2.task_count == tasks);
    static R2Share read[4];
    T(r2_history_read(r2_history_file(), read, 4) == 1 && read[0].edited && read[0].bring == 2);
    id = look();
    T(id && into(id, s) && fail(id) && told() && s.paused == 2);

    // Its clip isn't in the Library: told what it takes, once, and it gets the new version when the clip is back
    card.key = 78;
    s.update_tries = 0, s.update_next_us = 0;
    T(!look() && s.update_tries == 1 && s.paused == 2 && s.bring == 2);
    T(!wcscmp(g_toast_saved.title, L"Link won't play again"));
    T(!wcscmp(g_toast_saved.line, L"Unless its clip comes back to the Library: One") && told());
    s.update_next_us = 0;
    T(!look() && s.update_tries == 2 && !told());
    s.paused = s.bring = 0, s.update_tries = 0, s.update_next_us = 0;
    T(!look() && !wcscmp(g_toast_saved.title, L"Link keeps the old version") && told());
    card.key = 77, s.paused = s.bring = 2, s.update_next_us = 0;
    id = look();
    T(id && into(id, s) && fail(id));
    told();

    // With a newer link of the clip that plays: still when it was asked for, not otherwise
    R2Share &newer = h.link("BBBBBBBBBBBBBBBB", one.s);
    newer.lib_key = 77;
    s.update_next_us = 0;
    id = look();
    T(id && into(id, s) && fail(id));
    told();
    s.paused = s.bring = 0, s.update_next_us = 0;
    T(!look());
    g_r2.count = 1;

    // One removed isn't brought back, and one that has the clip as it is now isn't uploaded again
    s.removed = true;
    T(!look());
    s.removed = false;
    share_made_add(1, 77, share_source_hash(one.s, &kept), s.url);
    T(!look() && !s.edited);

    told();
    g_old_links = had_old;
    g_app.audio.game = had_game;
    lib.items[0] = had_item, lib.item_count = had_items, lib.scanning = had_scan;
    ed.item = had_ed_item, ed.edit = had_edit, ed.path = had_path, ed.dirty = had_dirty, ed.open = had_open;
    SetEnvironmentVariableA("REKODR_MONITOR", set_mon ? had_mon : 0);
    if (!set_test) SetEnvironmentVariableW(L"REKODR_TEST", 0);
}

// A link length picked in the Share menu counts for a link that was there already, from now: one made from the clip as
// it is, with and without its host picked, one whose clip still uploads, one an update is under way for, and one still
// being made when Share is pressed again. With none picked a link keeps its end.
TEST(test_share_length_again)
{
    HeldShares h(L"length");
    Path clip = h.file(L"clip.mp4", "one"), next = h.file(L"next.mp4", "two 2");
    u64 card = lib_file_key_w(clip.s), source = share_source_hash(clip.s, 0);
    const i64 hour = 3600ll * 1000000, end = now_us() + 5 * hour;
    R2Share &s = h.link("AAAAAAAAAAAAAAAA", clip.s);
    s.lib_key = card;
    s.expires_us = end;
    auto lasts = [&](const R2Share &x, i32 hours) {
        i64 left = x.expires_us - now_us() - hours * hour;
        return left <= 0 && left > -hour / 60;
    };
    auto share = [&](i32 pick, const char *host) {
        g_share_link_hours = pick;
        g_held_copied[0] = 0;
        u32 id = share_start(SHARE_LINK, clip.s, h.m, 0, "clip", "", card, host);
        T(g_share_link_hours == -1 && id);
        return id;
    };

    // Ready: given again
    share_made_add(share_aims(true, clip.s, h.m, 0).hash, card, source, s.url);
    share(-1, 0);
    T(!strcmp(g_held_copied, s.url) && s.expires_us == end);
    share(168, 0);
    T(!strcmp(g_held_copied, s.url) && lasts(s, 168));
    share(0, 0);
    T(!s.expires_us); // forever

    // With the bucket picked: found by what was made
    g_made.count = 0;
    share_made_add(share_aims(true, clip.s, h.m, 0, "bucket").hash, 0, source, s.url);
    s.lib_key = 0;
    s.expires_us = end;
    share(-1, "bucket");
    T(!strcmp(g_held_copied, s.url) && s.expires_us == end);
    share(48, "bucket");
    T(!strcmp(g_held_copied, s.url) && lasts(s, 48));
    s.lib_key = card;
    g_made.count = 0;

    // Out, its clip still uploading
    for (ShareJob &j : g_share.jobs) j = {};
    ShareJob &a = g_share.jobs[0];
    a.v.id = ++g_share.next_id, a.v.kind = SHARE_LINK, a.v.state = SHARE_UPLOADING;
    a.source = source, a.lib_key = card, a.handed = true;
    str_set(a.v.url, s.url);
    s.expires_us = end;
    T(share(-1, 0) == a.v.id && s.expires_us == end);
    T(share(72, 0) == a.v.id && !strcmp(g_held_copied, s.url) && lasts(s, 72));
    s.expires_us = end; // its clip is up: the upload sets the end it started with (r2_upload_held)
    share_end(a, true, s.url, "");
    T(lasts(s, 72));

    // An edit's update of it under way: the Share waits on that
    a.v.state = SHARE_UPLOADING, a.handed = a.picked = false, a.update = a.quiet = true;
    a.v.url[0] = 0;
    s.expires_us = end;
    T(share(96, 0) == a.v.id);
    share_end(a, true, s.url, "");
    T(lasts(s, 96) && !strcmp(g_held_copied, s.url));

    // Another clip's, pressed again with a length while its link is being made
    g_made.count = 0;
    auto press = [&](i32 pick) {
        g_share_link_hours = pick;
        u32 id = share_start(SHARE_LINK, next.s, h.m, 0, "next", "", 0, "bucket");
        T(g_share_link_hours == -1);
        return id;
    };
    u32 id = press(-1);
    ShareJob *j = h.job(id);
    T(j && j->v.state < SHARE_DONE && press(24) == id);
    R2Share &made = h.link("BBBBBBBBBBBBBBBB", next.s);
    made.expires_us = end;
    if (j) share_end(*j, true, made.url, "");
    T(lasts(made, 24) && lasts(s, 96));
}

// A bucket that stores or moves files as Infrequent Access (no free tier: a single write bills) stops an upload
// after the room check and before anything is written to it; one whose class can't be read stops it too. A
// Standard one lets it go.
static i32 g_class_mode; // 0 Standard, 1 the bucket on IA, 2 an IA rule, 3 the bucket can't be read
TEST(test_share_class_stop)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    swprintf(g_app.paths.config_dir.s, MAX_PATH, L"%srekodr-tests-class-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.config_dir.s, 0);
    g_r2.count = 0;
    g_r2.loaded = false;
    R2Fetched keep_fetched = g_r2.fetched;
    i64 keep_usage = g_r2.usage_us;
    i8 keep_signed = g_r2.signed_in;
    char keep_access[sizeof g_r2.access];
    memcpy(keep_access, g_r2.access, sizeof keep_access);
    i64 keep_until = g_r2.access_until_us;
    bool keep_ia = g_r2.ia;
    g_r2.fetched = {};
    g_r2.fetched.account_bytes = 0;
    g_r2.usage_us = 1;
    g_r2.signed_in = 1;
    str_set(g_r2.access, "test-access");
    g_r2.access_until_us = now_us() + 3600ll * 1000000;
    r2_net_fake = net_fake;
    r2_api_fake = [](const char *method, const char *where, const char *, char *resp, i32 cap) -> u32 {
        const char *v4 = strstr(where, "/client/v4");
        const char *path = v4 ? v4 + 10 : where;
        if (!strcmp(method, "GET") && !strcmp(path, "/accounts/acct/r2/buckets/bucket/lifecycle"))
            return snprintf(resp, cap, "{\"result\":{\"rules\":[%s]}}", g_class_mode == 2 ?
                            "{\"id\":\"cold\",\"storageClassTransitions\":[{\"storageClass\":"
                            "\"InfrequentAccess\"}]}" : ""), 200;
        if (!strcmp(method, "GET") && !strcmp(path, "/accounts/acct/r2/buckets/bucket") && g_class_mode != 3)
            return snprintf(resp, cap, "{\"result\":{\"name\":\"bucket\",\"storage_class\":\"%s\"}}",
                            g_class_mode == 1 ? "InfrequentAccess" : "Standard"), 200;
        snprintf(resp, cap, "{\"success\":false,\"errors\":[{\"code\":7003,\"message\":\"no route\"}]}");
        return 404;
    };
    R2Conf conf = {"acct", "key", "secret", "bucket", "https://clips.example"};
    Path file = path_join(g_app.paths.config_dir, L"copy.mp4");
    for (i32 mode = 1; mode <= 4; mode++) {
        g_class_mode = mode == 4 ? 0 : mode;
        g_r2.ia = false;
        HANDLE h = CreateFileW(file.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
        DWORD wrote = 0;
        WriteFile(h, "clip", 4, &wrote, 0);
        CloseHandle(h);
        R2Task t = {};
        t.kind = R2_T_UPLOAD;
        t.conf = conf;
        t.file = file;
        t.slot = r2_new_job();
        u32 id = g_r2.jobs[t.slot].id;
        g_net = {};
        r2_run_upload(t);
        R2Job r = r2_job(id);
        if (mode == 4) { // Standard: the clip goes up
            T(r.state == R2_DONE && net_count("PUT rekodr/") >= 1 && !g_r2.ia);
            continue;
        }
        T(r.state == R2_FAILED && !r.url[0]);
        T(mode == 3 ? strstr(r.error, "storage class") != 0 : !strcmp(r.error, R2_IA_STOP));
        T(g_r2.ia == (mode != 3));
        T(net_count("PUT rekodr/") == 0 && net_count("POST rekodr/") == 0); // nothing was written
        T(!path_exists(file.s));
    }

    r2_net_fake = 0;
    r2_api_fake = 0;
    g_class_mode = 0;
    g_r2.ia = keep_ia;
    g_r2.signed_in = keep_signed;
    memcpy(g_r2.access, keep_access, sizeof keep_access);
    g_r2.access_until_us = keep_until;
    g_r2.fetched = keep_fetched;
    g_r2.usage_us = keep_usage;
    DeleteFileW(file.s);
    DeleteFileW(path_join(g_app.paths.config_dir, L"shares.tsv").s);
    DeleteFileW(path_join(g_app.paths.config_dir, L"perf.txt").s);
    T(test_dir_removed(g_app.paths.config_dir)); // nothing else was left in it
    g_r2.count = 0;
    g_r2.loaded = false;
    g_app.paths = keep;
}

// A link given out before its clip was up ends quietly, saying the clip is up; one given out at the end says copied
TEST(test_share_link_done_line)
{
    ShareJobView j = {};
    j.kind = SHARE_LINK;
    T(!strcmp(share_clip_done(j), "Link copied"));
    j.early = true;
    T(!strcmp(share_clip_done(j), "Full quality is up"));
}

// A link name change moves every saved link onto the new name: the links' history and the made list, so Share gives
// the link on the new name with nothing uploaded again. Links elsewhere (another host, a file) stay as they are. A
// change the saved links missed is caught at the start the same way.
TEST(test_share_links_rebase)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    swprintf(g_app.paths.config_dir.s, MAX_PATH, L"%srekodr-tests-rebase-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.config_dir.s, 0);
    g_app.paths.local_dir = g_app.paths.config_dir;
    g_app.paths.settings = path_join(g_app.paths.config_dir, L"settings.txt"); // the name change saves the settings
    static R2Share keep_shares[R2_MAX_SHARES];
    memcpy(keep_shares, g_r2.shares, sizeof keep_shares);
    i32 keep_count = g_r2.count;
    bool keep_loaded = g_r2.loaded;
    R2Address keep_address = g_r2.address;
    char keep_url[sizeof g_app.config.r2_public_url];
    str_set(keep_url, g_app.config.r2_public_url);

    // Our own url test first: only rekodr.<name>.workers.dev links move, and only onto such an address
    char u[512];
    str_set(u, "https://rekodr.old.workers.dev/AbCd1234AbCd1234?v=2");
    T(r2_url_rebase(u, sizeof u, "https://rekodr.calvbot.workers.dev/") &&
      !strcmp(u, "https://rekodr.calvbot.workers.dev/AbCd1234AbCd1234?v=2"));
    T(!r2_url_rebase(u, sizeof u, "https://rekodr.calvbot.workers.dev"));
    str_set(u, "https://files.catbox.moe/abc.mp4");
    T(!r2_url_rebase(u, sizeof u, "https://rekodr.calvbot.workers.dev"));
    str_set(u, "https://other.old.workers.dev/x");
    T(!r2_url_rebase(u, sizeof u, "https://rekodr.calvbot.workers.dev"));
    str_set(u, "https://rekodr.old.workers.dev/x");
    T(!r2_url_rebase(u, sizeof u, "https://clips.example") && !strcmp(u, "https://rekodr.old.workers.dev/x"));

    auto setup = [&]() {
        g_r2.loaded = true;
        g_r2.count = 2;
        R2Share &a = g_r2.shares[0];
        a = {};
        str_set(a.key, "rekodr/AbCd1234AbCd1234/clip.mp4");
        str_set(a.url, "https://rekodr.old.workers.dev/AbCd1234AbCd1234");
        a.host = HOST_R2;
        a.version = 1;
        a.lib_key = 5;
        a.uploaded_us = now_us() - 1000000;
        R2Share &b = g_r2.shares[1];
        b = a;
        str_set(b.key, "other/abc.mp4");
        str_set(b.url, "https://files.catbox.moe/abc.mp4");
        b.host = HOST_CUSTOM;
        tzero(g_made);
        g_made.loaded = true;
        share_made_add(11, 5, 7, "https://rekodr.old.workers.dev/AbCd1234AbCd1234");
        share_made_add(12, 5, 7, "C:\\Clips\\Share\\clip.mp4");
        tzero(g_made); // read back from the file, as at a start
    };
    auto check = [&]() {
        T(!strcmp(g_r2.shares[0].url, "https://rekodr.calvbot.workers.dev/AbCd1234AbCd1234"));
        T(!strcmp(g_r2.shares[1].url, "https://files.catbox.moe/abc.mp4"));
        static R2Share back[4];
        T(r2_history_read(r2_history_file(), back, 4) == 2 &&
          !strcmp(back[0].url, "https://rekodr.calvbot.workers.dev/AbCd1234AbCd1234"));
        T(r2_url_state("https://rekodr.calvbot.workers.dev/AbCd1234AbCd1234") == R2_URL_LIVE);
        tzero(g_made); // the made list as saved: the link moved, the file as it was
        share_made_read();
        T(g_made.count == 2 && !strcmp(g_made.items[0].what, "https://rekodr.calvbot.workers.dev/AbCd1234AbCd1234") &&
          !strcmp(g_made.items[1].what, "C:\\Clips\\Share\\clip.mp4"));
        char out[512] = "";
        T(share_made_find(11, out, sizeof out) && !strcmp(out, "https://rekodr.calvbot.workers.dev/AbCd1234AbCd1234"));
    };

    // The name change itself
    setup();
    str_set(g_app.config.r2_public_url, "https://rekodr.old.workers.dev");
    str_set(g_r2.address.sub, "calvbot");
    Event e = {};
    e.kind = EV_R2;
    e.a = R2_EV_ADDRESS;
    r2_on_event(e);
    T(!strcmp(g_app.config.r2_public_url, "https://rekodr.calvbot.workers.dev"));
    check();

    // At a start, after a change the saved links missed; a second run moves nothing
    setup();
    T(r2_links_rebase() == 2);
    check();
    T(r2_links_rebase() == 0);

    tzero(g_made);
    DeleteFileW(share_made_path().s);
    DeleteFileW(r2_history_file().s);
    DeleteFileW(path_join(g_app.paths.config_dir, L"settings.txt").s);
    T(test_dir_removed(g_app.paths.config_dir)); // nothing else was left in it
    memcpy(g_r2.shares, keep_shares, sizeof keep_shares);
    g_r2.count = keep_count;
    g_r2.loaded = keep_loaded;
    g_r2.address = keep_address;
    str_set(g_app.config.r2_public_url, keep_url);
    g_app.paths = keep;
}

// A link's delete: each of its files is tried, and the link is gone only once all of them have. One that didn't all
// go stays hidden from the history, listed in links-deleting.txt to be tried again, through a restart too. A clip
// deleted while a link of it is being made has that job stopped, so its link never goes out (r2_cancel_clip).
static struct {
    const char *fail; // a DELETE whose key holds this answers 500
    i32         deletes;
} g_delf;

static u32 del_fake(const char *method, const char *where, const char *, const char *, R2Progress *, char *resp,
                    i32 cap, char *etag, i32 etag_cap)
{
    if (cap) resp[0] = 0;
    if (etag_cap) etag[0] = 0;
    if (strcmp(method, "DELETE")) return 500;
    g_delf.deletes++;
    return g_delf.fail && strstr(where, g_delf.fail) ? 500 : 204;
}

TEST(test_r2_delete_pending)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    swprintf(g_app.paths.config_dir.s, MAX_PATH, L"%srekodr-tests-deleting-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.config_dir.s, 0);
    g_app.paths.local_dir = g_app.paths.config_dir;
    static R2Share keep_shares[R2_MAX_SHARES];
    memcpy(keep_shares, g_r2.shares, sizeof keep_shares);
    i32 keep_count = g_r2.count;
    bool keep_loaded = g_r2.loaded;
    g_r2.loaded = true;
    g_r2.count = 1;
    R2Share &s = g_r2.shares[0];
    s = {};
    str_set(s.key, "rekodr/a/clip.mp4");
    s.host = HOST_R2;
    s.version = 1;
    s.uploaded_us = now_us();
    s.page_w = 1280, s.page_h = 720;
    s.social = 1;
    s.social_w = 640, s.social_h = 360;
    s.lib_key = 7;
    str_set(s.url, "https://clips.example/a");
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_save_locked();
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_net_fake = del_fake;
    R2Task t = {};
    t.kind = R2_T_DELETE;
    str_set(t.key, "rekodr/a/clip.mp4");
    t.conf = {"acct", "key", "secret", "bucket", "https://clips.example"};
    static R2Share list[4];
    static char keys[4][R2_KEY_MAX];

    // The small copy won't go: the clip, the picture and the page data are each tried, and the link stays, hidden
    g_delf = {};
    g_delf.fail = "social";
    r2_run_delete(t);
    T(g_delf.deletes == 4);
    T(g_r2.count == 1 && g_r2.shares[0].deleting && g_r2.shares[0].delete_tries == 1);
    T(g_r2.shares[0].delete_next_us > now_us());
    T(r2_history(list, COUNT(list)) == 0);
    T(r2_keys_list(r2_deleting_file(), keys, 4) == 1 && !strcmp(keys[0], "rekodr/a/clip.mp4"));
    // and it's never given out again, nor brought back by the automatic pause, nor dropped first for room
    char key[R2_KEY_MAX];
    T(!r2_playing_link(7, key, sizeof key) && r2_url_state("https://clips.example/a") == R2_URL_GONE);
    g_r2.shares[0].paused = 2;
    T(r2_url_state("https://clips.example/a") == R2_URL_GONE && !r2_auto_action(g_r2.shares[0], 0, false, 0));
    g_r2.shares[0].paused = 0;
    T(!r2_auto_action(g_r2.shares[0], 0, true, 0));
    {
        static R2Share keep_all[R2_MAX_SHARES];
        memcpy(keep_all, g_r2.shares, sizeof keep_all);
        for (i32 i = 1; i < R2_MAX_SHARES; i++) {
            g_r2.shares[i] = {};
            snprintf(g_r2.shares[i].key, sizeof g_r2.shares[i].key, "rekodr/f%d/clip.mp4", i);
            g_r2.shares[i].host = HOST_R2;
            g_r2.shares[i].uploaded_us = now_us();
        }
        g_r2.count = R2_MAX_SHARES;
        auto room = [] {
            AcquireSRWLockExclusive(&g_r2.lock);
            bool ok = r2_room_locked();
            ReleaseSRWLockExclusive(&g_r2.lock);
            return ok;
        };
        // All of them play, are paused or are still to be deleted: none goes, and a Share says the list is full
        g_r2.shares[3].paused = 1;
        T(!room() && g_r2.count == R2_MAX_SHARES && r2_list_full(-1) && strlen(R2_LIST_FULL) < sizeof(R2Job::error));
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(0, exe, MAX_PATH);
        static const MediaInfo none = {};
        u32 refused = r2_share_copy(1, none, "someone", 0, 0);
        T(refused && r2_job(refused).state == R2_FAILED && !strcmp(r2_job(refused).error, R2_LIST_FULL));
        refused = r2_share_file(exe, "x", "", 0, &none, 0, "someone", 1, 1);
        T(refused && r2_job(refused).state == R2_FAILED && !strcmp(r2_job(refused).error, R2_LIST_FULL));
        // The oldest whose link is gone makes room, and only that one; a job under way needs room of its own
        g_r2.shares[5].removed = g_r2.shares[9].removed = true;
        T(!r2_list_full(-1));
        i32 busy = r2_new_job();
        T(busy >= 0 && !r2_list_full(-1));
        T(room() && g_r2.count == R2_MAX_SHARES - 1 && g_r2.shares[0].deleting);
        T(!strcmp(g_r2.shares[1].key, "rekodr/f1/clip.mp4") && !strcmp(g_r2.shares[5].key, "rekodr/f6/clip.mp4"));
        g_r2.shares[8].removed = false; // f9: one place left, which the job under way takes
        T(r2_list_full(-1) && !r2_list_full(busy));
        g_r2.jobs[busy] = {};
        memcpy(g_r2.shares, keep_all, sizeof keep_all);
        g_r2.count = 1;
    }

    // A restart reads it as still to delete
    g_r2.loaded = false;
    g_r2.count = 0;
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    ReleaseSRWLockExclusive(&g_r2.lock);
    T(g_r2.count == 1 && g_r2.shares[0].deleting);

    // Tried again with the bucket answering: everything goes, the entry and the list with it
    g_delf = {};
    r2_run_delete(t);
    T(g_delf.deletes == 4);
    T(g_r2.count == 0);
    T(r2_keys_list(r2_deleting_file(), keys, 4) == 0);
    T(GetFileAttributesW(r2_deleting_file().s) == INVALID_FILE_ATTRIBUTES);

    // A listed key whose entry has gone comes off the list at the next load
    r2_deleting_note("rekodr/z/clip.mp4", true);
    g_r2.loaded = false;
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    ReleaseSRWLockExclusive(&g_r2.lock);
    T(r2_keys_list(r2_deleting_file(), keys, 4) == 0);

    // A clip deleted while a link of it is being made: the job is stopped and its link isn't kept
    i32 slot = r2_new_job();
    T(slot >= 0);
    u32 id = g_r2.jobs[slot].id;
    g_r2.jobs[slot].state = R2_UPLOADING;
    g_r2.work[slot].lib_key = 7;
    r2_cancel_clip(8); // another clip's: nothing
    T(!g_r2.cancel[slot]);
    r2_cancel_clip(7);
    T(g_r2.cancel[slot] == 1);
    T(!r2_job_end(id, true, "https://clips.example/b", "", "rekodr/b/clip.mp4"));
    T(r2_job(id).state == R2_FAILED);
    g_r2.jobs[slot] = {};
    tzero(g_r2.work[slot]);
    g_r2.cancel[slot] = 0;

    r2_net_fake = 0;
    DeleteFileW(r2_history_file().s);
    T(test_dir_removed(g_app.paths.config_dir)); // nothing else was left in it
    memcpy(g_r2.shares, keep_shares, sizeof keep_shares);
    g_r2.count = keep_count;
    g_r2.loaded = keep_loaded;
    g_app.paths = keep;
}

// A share copy deleted with its clip while in use stays listed, out of reach, and goes once it's free; the made
// list at its cap deletes the file it drops, unless another entry gives the same file.
TEST(test_share_copy_delete)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    f32 keep_days = g_app.config.share_keep_days;
    g_app.config.share_keep_days = 7;
    swprintf(g_app.paths.local_dir.s, MAX_PATH, L"%srekodr-tests-copydel-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.local_dir.s, 0);
    bool keep_loaded = g_r2.loaded;
    i32 keep_count = g_r2.count;
    g_r2.loaded = true;
    g_r2.count = 0;
    tzero(g_made);
    g_made.loaded = true;
    Path a = path_join(g_app.paths.local_dir, L"a.mp4"), b = path_join(g_app.paths.local_dir, L"b.mp4");
    Path c = path_join(g_app.paths.local_dir, L"c.mp4"), e = path_join(g_app.paths.local_dir, L"e.mp4");
    const Path *files[] = {&a, &b, &c, &e};
    char u8[4][MAX_PATH * 3];
    for (i32 i = 0; i < 4; i++) {
        FILE *f = _wfopen(files[i]->s, L"wb");
        if (f) fputs("x", f), fclose(f);
        wide_to_utf8(files[i]->s, u8[i], sizeof u8[i]);
    }
    share_made_add(1, 5, 7, u8[0]);
    share_made_add(2, 5, 7, u8[1]);
    HANDLE busy = CreateFileW(b.s, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    T(busy != INVALID_HANDLE_VALUE);
    share_clip_delete(5);
    T(GetFileAttributesW(a.s) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(b.s) != INVALID_FILE_ATTRIBUTES);
    T(g_made.count == 1 && g_made.items[0].lib_key == SHARE_MADE_GONE && !g_made.items[0].hash);
    char out[MAX_PATH * 3];
    T(!share_made_find(2, out, sizeof out));
    tzero(g_made); // read back, as at a start
    share_made_load();
    T(g_made.count == 1 && g_made.items[0].lib_key == SHARE_MADE_GONE);
    CloseHandle(busy);
    share_made_load(); // tried just now: waits SHARE_MADE_AGAIN_US
    T(g_made.count == 1 && GetFileAttributesW(b.s) != INVALID_FILE_ATTRIBUTES);
    g_made.tried_us -= SHARE_MADE_AGAIN_US;
    share_made_load();
    T(g_made.count == 0 && GetFileAttributesW(b.s) == INVALID_FILE_ATTRIBUTES);

    share_made_add(3, 6, 7, u8[2]);
    share_made_add(4, 6, 7, u8[3]);
    for (i32 i = 2; i < COUNT(g_made.items); i++) share_made_add(10 + i, 6, 7, u8[3]);
    T(g_made.count == COUNT(g_made.items) && GetFileAttributesW(c.s) != INVALID_FILE_ATTRIBUTES);
    share_made_add(500, 6, 7, u8[3]); // c's entry drops at the cap, and its file goes
    T(g_made.count == COUNT(g_made.items) && GetFileAttributesW(c.s) == INVALID_FILE_ATTRIBUTES);
    share_made_add(501, 6, 7, u8[0]); // an e entry drops; the others give e, so it stays
    T(GetFileAttributesW(e.s) != INVALID_FILE_ATTRIBUTES);
    // A copy given out again moves last, so the cap takes another
    FILE *cf = _wfopen(c.s, L"wb");
    if (cf) fputs("x", cf), fclose(cf);
    g_made.items[0].hash = 7777;
    str_set(g_made.items[0].what, u8[2]);
    T(share_made_find(7777, out, sizeof out) && g_made.items[g_made.count - 1].hash == 7777);
    share_made_add(502, 6, 7, u8[3]);
    T(GetFileAttributesW(c.s) != INVALID_FILE_ATTRIBUTES && g_made.items[g_made.count - 2].hash == 7777);
    // A deleted clip's copy whose name another entry gives now is dropped, the file left to that entry
    g_made.items[0].lib_key = SHARE_MADE_GONE;
    g_made.items[0].hash = 0;
    g_made.tried_us = 0;
    share_made_load();
    T(g_made.count == COUNT(g_made.items) - 1 && GetFileAttributesW(e.s) != INVALID_FILE_ATTRIBUTES);

    // A new copy made under a deleted clip's held copy's name, before its own entry is listed, stays
    tzero(g_made);
    g_made.loaded = true;
    FILE *af = _wfopen(a.s, L"wb");
    if (af) fputs("x", af), fclose(af);
    share_made_add(900, 8, 7, u8[0]);
    busy = CreateFileW(a.s, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    share_clip_delete(8);
    T(g_made.count == 1 && g_made.items[0].lib_key == SHARE_MADE_GONE);
    CloseHandle(busy);
    DeleteFileW(a.s);
    Sleep(20);
    af = _wfopen(a.s, L"wb");
    if (af) fputs("new", af), fclose(af);
    g_made.tried_us = 0;
    share_made_add(901, 9, 7, u8[0]);
    T(GetFileAttributesW(a.s) != INVALID_FILE_ATTRIBUTES && g_made.count == 1 && g_made.items[0].hash == 901);

    tzero(g_made);
    g_r2.loaded = keep_loaded;
    g_r2.count = keep_count;
    remove_tree(g_app.paths.local_dir);
    g_app.paths = keep;
    g_app.config.share_keep_days = keep_days;
}
