// Links, included by rekodr.cpp after r2.cpp, which says how they work.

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
    json_path(text, len, "Name", u->name, sizeof u->name);
    if (!json_path(text, len, "RequestMethod", u->method, sizeof u->method) &&
        !json_path(text, len, "RequestType", u->method, sizeof u->method))
        str_set(u->method, "POST");
    json_path(text, len, "RequestURL", u->url, sizeof u->url);
    json_path(text, len, "Body", body, sizeof body);
    json_path(text, len, "FileFormName", u->form_name, sizeof u->form_name);
    json_path(text, len, "URL", u->result, sizeof u->result);
    json_path(text, len, "DeletionURL", u->deletion, sizeof u->deletion);
    json_path(text, len, "DestinationType", reqtype, sizeof reqtype);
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
    HttpRequest r = {};
    wchar_t host[256], path[2048];
    if (!http_url_split(q.url, r, host, COUNT(host), path, COUNT(path)) || r.plain) return 0;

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

    R2Http h = {{resp, cap}, prog, 0};
    r.method = method;
    r.headers = hdrs;
    r.body[0] = {pre, 0, 0, len};
    r.body[1] = {0, f, 0, size};
    r.body[2] = {post, 0, 0, post_len};
    // the host answers once the whole file is in
    r.timeouts[0] = r.timeouts[1] = 15000, r.timeouts[2] = 120000, r.timeouts[3] = 300000;
    r.sent = r2_http_sent;
    r.take = r2_http_take;
    r.ctx = &h;
    r.stop = &g_r2.stop;
    u32 status = http_request(r);
    if (!status) log_line("r2: %ls: no answer (error %d)", host, (int)r.error);
    return status;
}

// Fetches `url` (a custom uploader's DeletionURL), the answer dropped. Whether it answered 2xx.
static bool up_get(const char *url)
{
    char resp[1024];
    if (r2_net_fake) return r2_ok(r2_net_fake("GET", url, "", 0, 0, resp, sizeof resp, 0, 0));
    HttpRequest q = {};
    wchar_t host[256], path[2048];
    if (!http_url_split(url, q, host, COUNT(host), path, COUNT(path)) || q.plain) return false;
    q.method = L"GET";
    q.timeouts[0] = q.timeouts[1] = 15000, q.timeouts[2] = q.timeouts[3] = 30000;
    u32 code = http_request(q);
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
            // The answer is the server's own text: it is a link, and its deletion address is fetched, only when it
            // is an https:// address (https_url)
            if (status >= 200 && status < 300 && uploader_result(u.result, resp, link, sizeof link) &&
                https_url(link)) {
                str_set(url, link);
                snprintf(used_name, sizeof used_name, "%s", nm);
                if (!u.deletion[0] || !uploader_result(u.deletion, resp, undo, sizeof undo) || !https_url(undo))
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
    if (!r2_room_locked()) { // filled up since the job began (r2_list_full)
        ReleaseSRWLockExclusive(&g_r2.lock);
        if (undo[0]) up_get(undo);
        r2_job_end(job, false, "", R2_LIST_FULL);
        return;
    }
    R2Share &s = g_r2.shares[g_r2.count++];
    s = {};
    char rnd[17];
    r2_random(rnd, 16);
    snprintf(s.key, sizeof s.key, "%.30s/%s", used_name, rnd); // the uploader, and a name of its own
    s.host = HOST_CUSTOM;
    s.version = 1;
    s.bytes = size.QuadPart;
    s.uploaded_us = now_us();
    s.lib_key = g_r2.work[t.slot].lib_key; // as known now (r2_source_known)
    s.edited = g_r2.work[t.slot].edited;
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

// Deletes a share: its files from the bucket, then its entry. One whose files don't all go stays listed in
// links-deleting.txt, hidden, and is tried again later (r2_tick); its first failure is said (R2_EV_UNDELETED).
static void r2_run_delete(const R2Task &t)
{
    if (t.undo[0]) up_get(t.undo);
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 i = r2_find_locked(t.key);
    bool remote = i >= 0 && r2_in_bucket(g_r2.shares[i]);
    bool page = i >= 0 && g_r2.shares[i].page_w > 0, social = i >= 0 && g_r2.shares[i].social == 1;
    bool paused = i >= 0 && g_r2.shares[i].paused != 0;
    bool listed = i >= 0 && g_r2.shares[i].deleting;
    if (i >= 0) g_r2.shares[i].deleting = true;
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (i < 0) return;
    if (!listed) r2_deleting_note(t.key, true);
    if (remote && !r2_delete_share(t.conf, t.key, page, social, paused)) {
        static const i64 wait_s[] = {60, 300, 900, 3600};
        bool first = false;
        AcquireSRWLockExclusive(&g_r2.lock);
        i = r2_find_locked(t.key);
        if (i >= 0) {
            R2Share &s = g_r2.shares[i];
            first = !s.delete_tries;
            if (s.delete_tries < 255) s.delete_tries++;
            s.delete_next_us = now_us() + wait_s[ImMin((i32)s.delete_tries, (i32)COUNT(wait_s)) - 1] * 1000000;
        }
        ReleaseSRWLockExclusive(&g_r2.lock);
        log_line("r2: %s not all deleted from the bucket; tried again later", t.key);
        if (first) r2_post(R2_EV_UNDELETED, 0);
        return;
    }
    AcquireSRWLockExclusive(&g_r2.lock);
    i = r2_find_locked(t.key);
    if (i >= 0) r2_drop_locked(i);
    r2_save_locked();
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_deleting_note(t.key, false);
    r2_post(R2_EV_HISTORY, 0);
}
