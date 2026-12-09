// HTTP requests on WinHttp: every call to another site goes through http_request.

// A piece of a request's body: `len` bytes from memory, or from a file at `offset`.
struct HttpPiece {
    const void *mem;
    HANDLE      file;
    i64         offset, len;
};

struct HttpRequest {
    const wchar_t *host;         // a host name, or "127.0.0.1" with `plain`
    u16            port;         // 0: the scheme's own
    bool           plain;        // http, not https: only to a test service on this PC
    const wchar_t *method, *path;
    const wchar_t *headers;      // "Name: value" lines joined by \r\n, or 0
    HttpPiece      body[3];      // sent one after another; a piece with no len is skipped
    DWORD          timeouts[4];  // resolve, connect, send, receive in ms; 0 for WinHttp's own
    bool           unzip;        // ask for gzip/deflate and undo it
    const wchar_t *agent;        // 0: "rekodr"
    // After each piece of a file sent (`n` bytes); false stops the request.
    bool (*sent)(HttpRequest &q, i64 n);
    // Each piece of the answer, with `status` set; false stops reading and makes the request no answer.
    bool (*take)(HttpRequest &q, const void *data, DWORD n);
    void          *ctx;          // for sent and take
    const volatile LONG *stop;   // read between pieces: non-zero stops the request
    char          *etag;         // the answer's ETag, if etag_cap
    i32            etag_cap;
    u32            status;       // out: the status, 0 for no answer
    DWORD          error;        // out: GetLastError when there was no answer
};

static bool http_stopped(const HttpRequest &q) { return q.stop && *q.stop != 0; }

// Sends the request and reads the answer to `take`. Returns q.status: the status, or 0 when there was no answer,
// the body couldn't be sent or read whole, `sent`/`take` said stop, or `stop` was set.
static u32 http_request(HttpRequest &q)
{
    q.status = 0;
    q.error = 0;
    if (q.etag_cap) q.etag[0] = 0;
    i64 total = 0;
    for (const HttpPiece &p : q.body) total += p.len;
    HINTERNET session = WinHttpOpen(q.agent ? q.agent : L"rekodr",
                                    q.plain ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, 0, 0, 0);
    HINTERNET conn = session ? WinHttpConnect(session, q.host, q.port ? q.port : q.plain ? 80 : 443, 0) : 0;
    HINTERNET req = conn ? WinHttpOpenRequest(conn, q.method, q.path, 0, 0, 0, q.plain ? 0 : WINHTTP_FLAG_SECURE) : 0;
    bool ok = req != 0;
    if (ok) {
        if (q.unzip) {
            DWORD unzip = WINHTTP_DECOMPRESSION_FLAG_ALL;
            WinHttpSetOption(req, WINHTTP_OPTION_DECOMPRESSION, &unzip, sizeof unzip);
        }
        if (q.timeouts[0] || q.timeouts[1] || q.timeouts[2] || q.timeouts[3])
            WinHttpSetTimeouts(req, q.timeouts[0], q.timeouts[1], q.timeouts[2], q.timeouts[3]);
        bool hdrs = q.headers && q.headers[0];
        // A body that is one piece of memory goes with the request; anything else is written after it
        bool one = q.body[0].mem && q.body[0].len == total;
        ok = WinHttpSendRequest(req, hdrs ? q.headers : 0, hdrs ? (DWORD)-1L : 0,
                                one ? (void *)q.body[0].mem : 0, one ? (DWORD)total : 0, (DWORD)total, 0) != 0;
        static thread_local u8 *buf;
        for (i32 i = 0; ok && !one && i < COUNT(q.body); i++) {
            const HttpPiece &p = q.body[i];
            DWORD wrote = 0;
            if (!p.len) continue;
            if (p.mem) {
                ok = WinHttpWriteData(req, p.mem, (DWORD)p.len, &wrote) && wrote == (DWORD)p.len;
                continue;
            }
            if (!buf) buf = (u8 *)malloc(1 << 20);
            LARGE_INTEGER at;
            at.QuadPart = p.offset;
            ok = buf && SetFilePointerEx(p.file, at, 0, FILE_BEGIN);
            for (i64 left = p.len; ok && left > 0;) {
                DWORD want = (DWORD)(left < (1 << 20) ? left : (1 << 20)), got = 0;
                ok = ReadFile(p.file, buf, want, &got, 0) && got == want && WinHttpWriteData(req, buf, got, &wrote) &&
                     wrote == got;
                left -= got;
                if (ok && q.sent) ok = q.sent(q, got);
                if (http_stopped(q)) ok = false;
            }
        }
        DWORD code = 0, len = sizeof code;
        ok = ok && WinHttpReceiveResponse(req, 0) &&
             WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, 0, &code, &len, 0);
        if (ok) q.status = code;
        if (ok && q.etag_cap) {
            wchar_t w[128];
            DWORD wl = sizeof w;
            if (WinHttpQueryHeaders(req, WINHTTP_QUERY_ETAG, 0, w, &wl, 0)) wide_to_utf8(w, q.etag, q.etag_cap);
        }
        if (ok && !buf) buf = (u8 *)malloc(1 << 20);
        while (ok && q.take) {
            DWORD got = 0;
            ok = buf && WinHttpReadData(req, buf, 1 << 20, &got);
            if (!ok || !got) break;
            ok = q.take(q, buf, got) && !http_stopped(q);
        }
    }
    if (!ok) {
        q.error = GetLastError();
        q.status = 0;
    }
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (session) WinHttpCloseHandle(session);
    return q.status;
}

// An answer into a fixed buffer, 0-terminated and cut at its size (the rest is read and dropped).
struct HttpText {
    char *out;
    i32   cap, len;
};

static bool http_take_text(HttpRequest &q, const void *data, DWORD n)
{
    HttpText &t = *(HttpText *)q.ctx;
    i32 take = (i32)n < t.cap - 1 - t.len ? (i32)n : t.cap - 1 - t.len;
    if (take > 0) memcpy(t.out + t.len, data, take), t.len += take;
    if (t.cap) t.out[t.len] = 0;
    return true;
}

// An answer into a malloc'd, 0-terminated buffer; one bigger than `max` bytes is refused.
struct HttpMem {
    char *p;
    i64   len, cap, max;
};

static bool http_take_mem(HttpRequest &q, const void *data, DWORD n)
{
    HttpMem &m = *(HttpMem *)q.ctx;
    if (m.len + n > m.max) return false;
    if (m.len + n + 1 > m.cap) {
        i64 cap = (m.len + n + 1) * 2;
        char *p = (char *)realloc(m.p, (size_t)cap);
        if (!p) return false;
        m.p = p, m.cap = cap;
    }
    memcpy(m.p + m.len, data, n);
    m.len += n;
    m.p[m.len] = 0;
    return true;
}

// An https address split into the request's host, port and path (with its query). Plain http is taken only for
// this PC (127.0.0.1 or localhost, with a port). False for anything else.
static bool http_url_split(const char *url, HttpRequest &q, wchar_t *host, i32 host_cap, wchar_t *path, i32 path_cap)
{
    wchar_t w[2048];
    utf8_to_wide(url, w, COUNT(w));
    URL_COMPONENTS uc = {sizeof uc};
    wchar_t extra[1024] = L"";
    uc.lpszHostName = host;
    uc.dwHostNameLength = host_cap;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = path_cap;
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = COUNT(extra);
    if (!w[0] || !WinHttpCrackUrl(w, 0, 0, &uc)) return false;
    if (!path[0]) wcscpy_s(path, path_cap, L"/");
    if (wcscat_s(path, path_cap, extra)) return false;
    q.host = host;
    q.path = path;
    q.port = uc.nPort;
    q.plain = uc.nScheme != INTERNET_SCHEME_HTTPS;
    if (!q.plain) return true;
    bool here = !wcscmp(host, L"127.0.0.1") || !wcscmp(host, L"localhost");
    if (uc.nScheme != INTERNET_SCHEME_HTTP || !here || uc.nPort == INTERNET_DEFAULT_HTTP_PORT) return false;
    wcscpy_s(host, host_cap, L"127.0.0.1");
    return true;
}
