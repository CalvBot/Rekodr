// Share raw file's direct connections: a WebRTC data channel between this PC and the receiver's browser, through
// libdatachannel's C API (rtc.h; built by rtc-build.ps1). No relay of any kind: ICE finds a direct path with STUN's
// help or the connection fails. What the two sides say to find each other (the offer, the answer and the ICE
// candidates) goes through whatever P2pHooks::description and ::candidate hand it to: rekodr-api's signalling, or
// in the tests another peer in the same process.
//
// Every hook is called on one of libdatachannel's threads, never the main one, and must not call back into the
// peer it came from; a hook that needs to (the tests' signalling) queues it for another thread.

#include <rtc/rtc.h>
#include <ws2tcpip.h>
#include <mbedtls/pk.h>
#include <mbedtls/ecp.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

// The STUN servers ICE asks for this PC's public address: Cloudflare's first (free and unlimited), then Google's
static const char *const P2P_STUN[] = {"stun:stun.cloudflare.com:3478", "stun:stun.l.google.com:19302"};

// A data channel's messages are at most this big: every browser takes 64 KiB
enum { P2P_MESSAGE = 64 * 1024 };

// A link's own certificate: every connection for the link shows it, so the receiver's page can check the offer's
// fingerprint against the one in the link (after its #), which the signalling never sees
struct P2pCert {
    char cert[1024], key[512]; // PEM
    u8   sha256[32];           // of the certificate (DER): what the offer's a=fingerprint line gives
};

// Mbed TLS's random numbers, from Windows
static int p2p_random(void *, unsigned char *out, size_t n)
{
    return BCRYPT_SUCCESS(BCryptGenRandom(0, out, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG)) ? 0 : -1;
}

// A new self-signed ECDSA P-256 certificate. Browsers check only its fingerprint, not its name or dates.
static bool p2p_cert_make(P2pCert *out)
{
    *out = {};
    psa_crypto_init();
    mbedtls_pk_context key;
    mbedtls_x509write_cert w;
    mbedtls_x509_crt parsed;
    mbedtls_pk_init(&key);
    mbedtls_x509write_crt_init(&w);
    mbedtls_x509_crt_init(&parsed);
    u8 serial[16];
    p2p_random(0, serial, sizeof serial);
    serial[0] &= 0x7f; // positive
    bool ok = !mbedtls_pk_setup(&key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) &&
              !mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(key), p2p_random, 0);
    if (ok) {
        mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
        mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
        mbedtls_x509write_crt_set_subject_key(&w, &key);
        mbedtls_x509write_crt_set_issuer_key(&w, &key);
        ok = !mbedtls_x509write_crt_set_subject_name(&w, "CN=rekodr") &&
             !mbedtls_x509write_crt_set_issuer_name(&w, "CN=rekodr") &&
             !mbedtls_x509write_crt_set_serial_raw(&w, serial, sizeof serial) &&
             !mbedtls_x509write_crt_set_validity(&w, "20260101000000", "20460101000000") &&
             !mbedtls_x509write_crt_pem(&w, (u8 *)out->cert, sizeof out->cert, p2p_random, 0) &&
             !mbedtls_pk_write_key_pem(&key, (u8 *)out->key, sizeof out->key) &&
             !mbedtls_x509_crt_parse(&parsed, (const u8 *)out->cert, strlen(out->cert) + 1) &&
             sha256(parsed.raw.p, parsed.raw.len, out->sha256);
    }
    mbedtls_x509_crt_free(&parsed);
    mbedtls_x509write_crt_free(&w);
    mbedtls_pk_free(&key);
    if (!ok) SecureZeroMemory(out, sizeof *out);
    return ok;
}

// A certificate kept on disk (its PEMs): its fingerprint again. False if the PEMs aren't a certificate.
static bool p2p_cert_load(P2pCert *c)
{
    psa_crypto_init();
    mbedtls_x509_crt parsed;
    mbedtls_x509_crt_init(&parsed);
    bool ok = !mbedtls_x509_crt_parse(&parsed, (const u8 *)c->cert, strlen(c->cert) + 1) &&
              sha256(parsed.raw.p, parsed.raw.len, c->sha256);
    mbedtls_x509_crt_free(&parsed);
    return ok && strstr(c->key, "PRIVATE KEY");
}

// The fingerprint as an offer's a=fingerprint line gives it after "sha-256 ": AB:CD:...
static void p2p_cert_fingerprint(const P2pCert &c, char out[96])
{
    for (i32 i = 0; i < 32; i++) snprintf(out + 3 * i, 4, i < 31 ? "%02X:" : "%02X", c.sha256[i]);
}

struct P2pPeer;
struct P2pHooks {
    void *ctx;
    void (*description)(void *ctx, P2pPeer *p, const char *type, const char *sdp); // "offer" or "answer"
    void (*candidate)(void *ctx, P2pPeer *p, const char *cand, const char *mid);
    void (*open)(void *ctx, P2pPeer *p);                                        // the data channel can send
    void (*message)(void *ctx, P2pPeer *p, const u8 *data, i32 size);           // binary, or text with size < 0
    void (*drained)(void *ctx, P2pPeer *p); // what waited to be sent is down to P2P_MESSAGE * 4 again
    void (*closed)(void *ctx, P2pPeer *p);  // the channel or the connection ended, or ICE failed
};

struct P2pPeer {
    i32          pc, dc; // libdatachannel's ids; dc 0 until there is one (ids start at 1)
    P2pHooks     hooks;
    volatile LONG closed;
};

// Which ICE candidates go out and come in, so no address but IPv4 ever reaches the other side: ours only as a
// private or loopback IPv4 host, or the IPv4 a STUN server saw; theirs only as IPv4. An IPv6 address (a VPN on IPv4
// only would leave the PC's own one open) is never sent, and none of theirs is tried, which would show ours.
// `cand` is "candidate:<foundation> <component> <proto> <priority> <address> <port> typ <type> ...", with or
// without "a=" before it.
static bool p2p_candidate_ok(const char *cand, bool ours)
{
    if (!strncmp(cand, "a=", 2)) cand += 2;
    char addr[64] = "", type[16] = "";
    if (sscanf(cand, "candidate:%*s %*s %*s %*s %63s %*s typ %15s", addr, type) != 2) return false;
    u32 a, b, c, d;
    char end;
    if (sscanf(addr, "%u.%u.%u.%u%c", &a, &b, &c, &d, &end) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
        return false;
    if (!ours) return true;
    if (!strcmp(type, "srflx") || !strcmp(type, "prflx")) return true;
    if (strcmp(type, "host")) return false;
    return a == 10 || a == 127 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168);
}

// `sdp` without the candidate lines p2p_candidate_ok refuses; free it after
static char *p2p_sdp_filter(const char *sdp, bool ours)
{
    size_t len = strlen(sdp);
    char *out = (char *)malloc(len + 1);
    if (!out) return 0;
    size_t n = 0;
    for (const char *line = sdp; *line;) {
        const char *eol = strchr(line, '\n');
        size_t k = eol ? (size_t)(eol - line) + 1 : strlen(line);
        if (strncmp(line, "a=candidate:", 12) || p2p_candidate_ok(line, ours)) memcpy(out + n, line, k), n += k;
        line += k;
    }
    out[n] = 0;
    return out;
}

static void RTC_API p2p_on_description(int, const char *sdp, const char *type, void *ptr)
{
    P2pPeer *p = (P2pPeer *)ptr;
    char *ours = p2p_sdp_filter(sdp, true);
    if (ours && p->hooks.description) p->hooks.description(p->hooks.ctx, p, type, ours);
    free(ours);
}

static void RTC_API p2p_on_candidate(int, const char *cand, const char *mid, void *ptr)
{
    P2pPeer *p = (P2pPeer *)ptr;
    if (p->hooks.candidate && p2p_candidate_ok(cand, true)) p->hooks.candidate(p->hooks.ctx, p, cand, mid);
}

static void p2p_end(P2pPeer *p)
{
    if (InterlockedExchange(&p->closed, 1)) return;
    if (p->hooks.closed) p->hooks.closed(p->hooks.ctx, p);
}

static void RTC_API p2p_on_state(int, rtcState state, void *ptr)
{
    if (state == RTC_FAILED || state == RTC_CLOSED || state == RTC_DISCONNECTED) p2p_end((P2pPeer *)ptr);
}

static void RTC_API p2p_on_open(int, void *ptr)
{
    P2pPeer *p = (P2pPeer *)ptr;
    if (p->hooks.open) p->hooks.open(p->hooks.ctx, p);
}

static void RTC_API p2p_on_closed(int, void *ptr) { p2p_end((P2pPeer *)ptr); }

static void RTC_API p2p_on_message(int, const char *data, int size, void *ptr)
{
    P2pPeer *p = (P2pPeer *)ptr;
    if (p->hooks.message) p->hooks.message(p->hooks.ctx, p, (const u8 *)data, size);
}

static void RTC_API p2p_on_low(int, void *ptr)
{
    P2pPeer *p = (P2pPeer *)ptr;
    if (p->hooks.drained) p->hooks.drained(p->hooks.ctx, p);
}

static void p2p_channel_hooks(P2pPeer *p, i32 dc)
{
    p->dc = dc;
    rtcSetUserPointer(dc, p);
    rtcSetOpenCallback(dc, p2p_on_open);
    rtcSetClosedCallback(dc, p2p_on_closed);
    rtcSetMessageCallback(dc, p2p_on_message);
    rtcSetBufferedAmountLowThreshold(dc, P2P_MESSAGE * 4);
    rtcSetBufferedAmountLowCallback(dc, p2p_on_low);
}

static void RTC_API p2p_on_channel(int, int dc, void *ptr)
{
    P2pPeer *p = (P2pPeer *)ptr;
    if (p->dc) { // one channel a connection
        rtcDelete(dc);
        return;
    }
    p2p_channel_hooks(p, dc);
    if (rtcIsOpen(dc)) p2p_on_open(dc, p);
}

// A connection; with `label` it makes the offer and opens a data channel of that name, else it waits for an offer
// (p2p_remote). `stun` false: host candidates only, for the tests on this PC. With `cert` the connection shows it,
// else one libdatachannel makes. Null if libdatachannel refused.
static P2pPeer *p2p_new(const P2pHooks &hooks, const char *label, bool stun, const P2pCert *cert = 0)
{
    static bool logged;
    if (!logged) {
        rtcInitLogger(RTC_LOG_NONE, 0);
        logged = true;
    }
    rtcConfiguration cfg = {};
    cfg.iceServers = stun ? (const char **)P2P_STUN : 0;
    cfg.iceServersCount = stun ? COUNT(P2P_STUN) : 0;
    if (cert) cfg.certificatePem = cert->cert, cfg.keyPem = cert->key;
    P2pPeer *p = (P2pPeer *)calloc(1, sizeof *p);
    if (!p) return 0;
    p->hooks = hooks;
    p->pc = rtcCreatePeerConnection(&cfg);
    if (p->pc < 0) {
        free(p);
        return 0;
    }
    rtcSetUserPointer(p->pc, p);
    rtcSetLocalDescriptionCallback(p->pc, p2p_on_description);
    rtcSetLocalCandidateCallback(p->pc, p2p_on_candidate);
    rtcSetStateChangeCallback(p->pc, p2p_on_state);
    rtcSetDataChannelCallback(p->pc, p2p_on_channel);
    if (label) {
        i32 dc = rtcCreateDataChannel(p->pc, label); // the offer follows by itself
        if (dc < 0) {
            rtcDeletePeerConnection(p->pc);
            free(p);
            return 0;
        }
        p2p_channel_hooks(p, dc);
    }
    return p;
}

// The other side's offer or answer
static bool p2p_remote(P2pPeer *p, const char *type, const char *sdp)
{
    char *theirs = p2p_sdp_filter(sdp, false);
    bool ok = theirs && rtcSetRemoteDescription(p->pc, theirs, type) >= 0;
    free(theirs);
    return ok;
}

// One of the other side's ICE candidates
static bool p2p_remote_candidate(P2pPeer *p, const char *cand, const char *mid)
{
    return p2p_candidate_ok(cand, false) && rtcAddRemoteCandidate(p->pc, cand, mid) >= 0;
}

// Sends one binary message of at most P2P_MESSAGE bytes. False when the channel isn't open.
static bool p2p_send(P2pPeer *p, const void *data, i32 size)
{
    return p->dc && rtcSendMessage(p->dc, (const char *)data, size) >= 0;
}

// Sends text (a control message)
static bool p2p_send_text(P2pPeer *p, const char *text)
{
    return p->dc && rtcSendMessage(p->dc, text, -1) >= 0;
}

// Bytes given to p2p_send not yet on their way
static i32 p2p_waiting(P2pPeer *p) { return p->dc ? rtcGetBufferedAmount(p->dc) : 0; }

// Closes the connection and frees p. No hook is called once this returns.
static void p2p_free(P2pPeer *p)
{
    if (!p) return;
    InterlockedExchange(&p->closed, 1);
    if (p->dc) rtcDelete(p->dc);
    rtcDeletePeerConnection(p->pc); // returns once its callbacks have finished
    free(p);
}

// --- Sending files -------------------------------------------------------------------------------------------------
// What goes over the data channel, the receiver's browser on the other end. Text messages are one JSON object each:
//   sender:   {"t":"files","block":B,"files":[{"name":"...","size":N},...]}  once, when the channel opens
//   receiver: {"t":"get","file":F,"from":X,"credit":C}  send file F from byte X (a multiple of B), C bytes for now
//   receiver: {"t":"credit","n":C}                      C bytes more: what it has written away since
//   sender:   {"t":"from","file":F,"at":X}            the bytes after this are file F's from byte X (a get taken up)
//   sender:   {"t":"block","file":F,"at":K,"sha256":"..."}  after block K of the file (its last may be shorter)
//   sender:   {"t":"end","file":F}                       the file is all sent
// Between them the file's bytes go as binary messages of at most P2P_MESSAGE, in order. A block whose hash doesn't
// match is asked for again with a get from its start. Credit keeps the sender from running ahead of a receiver that
// writes slower than the network; the channel's own buffer is kept under P2P_SEND_AHEAD.

enum { P2P_FILES_MAX = 16 };
static i64 g_p2p_block = 64ll << 20;         // bytes each SHA-256 covers (smaller in the tests)
static const i32 P2P_SEND_AHEAD = 1 << 20;   // bytes left waiting in the channel before sending stops for a while

struct P2pFile {
    Path path;
    char name[256]; // UTF-8, as the receiver saves it
    i64  size;
};

// The upload limit: a token bucket shared by every receiver of every share, refilled at per_s bytes a second and
// holding a quarter second of it (at least 256 KiB). per_s 0: no limit. Used from the one thread that steps shares.
struct P2pRate {
    i64 per_s;
    f64 tokens;
    u64 at_ms;
};

static void p2p_rate_set(P2pRate *r, i64 per_s)
{
    r->per_s = per_s;
    r->tokens = ImMin(r->tokens, (f64)ImMax(per_s / 4, 256ll << 10));
}

// Whether n bytes may go now; if so they are spent
static bool p2p_rate_take(P2pRate *r, i32 n)
{
    if (!r || r->per_s <= 0) return true;
    u64 now = GetTickCount64();
    f64 most = (f64)ImMax(r->per_s / 4, 256ll << 10);
    if (r->at_ms) r->tokens = ImMin(r->tokens + (f64)(now - r->at_ms) * r->per_s / 1000, most);
    r->at_ms = now;
    if (r->tokens < n) return false;
    r->tokens -= n;
    return true;
}

struct P2pSend {
    P2pPeer *peer;
    P2pRate *rate;           // the upload limit, 0 for none
    P2pFile  files[P2P_FILES_MAX];
    i32      file_count;
    SRWLOCK  lock;           // what the hooks change: the asks below
    i32      ask_file;       // a get waiting to be taken up: the file, -1 none
    i64      ask_from, credit;
    // The sender's own, on the thread that calls p2p_send_step
    i32      cur;            // the file being sent, -1 none
    HANDLE   fh;
    i64      pos;            // the next byte of it to go
    i64      zeros;          // from here on it goes as zeros: the insides of its ClipBlock (p2p_block_zeros)
    BCRYPT_ALG_HANDLE  alg;
    BCRYPT_HASH_HANDLE hash; // over the current block so far
    bool     told;           // the files message went
    i64      sent;           // bytes sent in all, again-sent blocks too
    u32      ended;          // a bit for each file sent to its end
    u8       buf[P2P_MESSAGE];
};

static void p2p_send_close_file(P2pSend *x)
{
    if (x->hash) BCryptDestroyHash(x->hash), x->hash = 0;
    if (x->fh && x->fh != INVALID_HANDLE_VALUE) CloseHandle(x->fh);
    x->fh = 0;
    x->cur = -1;
}

// Where the insides of a file's clip block begin, its size when it has none: the receiver gets no clip ID
static i64 p2p_block_zeros(HANDLE fh, i64 size)
{
    u8 head[sizeof CLIP_BLOCK_HEAD];
    LARGE_INTEGER at;
    at.QuadPart = size - (i64)sizeof(ClipBlock);
    DWORD got = 0;
    if (at.QuadPart < 0 || !SetFilePointerEx(fh, at, 0, FILE_BEGIN) || !ReadFile(fh, head, sizeof head, &got, 0) ||
        got != sizeof head || memcmp(head, CLIP_BLOCK_HEAD, sizeof head))
        return size;
    return at.QuadPart + (i64)sizeof head;
}

// Ready to send `files` once `peer`'s channel is open. The files must stay as they are until it is done.
static bool p2p_send_init(P2pSend *x, P2pPeer *peer, const P2pFile *files, i32 n)
{
    *x = {};
    if (n < 1 || n > P2P_FILES_MAX) return false;
    x->peer = peer;
    memcpy(x->files, files, n * sizeof *files);
    x->file_count = n;
    InitializeSRWLock(&x->lock);
    x->ask_file = x->cur = -1;
    return BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&x->alg, BCRYPT_SHA256_ALGORITHM, 0, 0));
}

static void p2p_send_free(P2pSend *x)
{
    p2p_send_close_file(x);
    if (x->alg) BCryptCloseAlgorithmProvider(x->alg, 0);
    x->alg = 0;
}

// A text message from the receiver (P2pHooks::message, on libdatachannel's thread)
static void p2p_send_control(P2pSend *x, const char *text)
{
    char t[16], v[32];
    if (!json_field(text, "t", t, sizeof t)) return;
    AcquireSRWLockExclusive(&x->lock);
    if (!strcmp(t, "get") && json_field(text, "file", v, sizeof v)) {
        i32 f = atoi(v);
        i64 from = json_field(text, "from", v, sizeof v) ? _atoi64(v) : 0;
        if (f >= 0 && f < x->file_count && from >= 0 && from % g_p2p_block == 0 && from <= x->files[f].size) {
            x->ask_file = f;
            x->ask_from = from;
            x->credit = json_field(text, "credit", v, sizeof v) ? _atoi64(v) : 0;
        }
    } else if (!strcmp(t, "credit") && json_field(text, "n", v, sizeof v)) {
        x->credit += _atoi64(v);
    }
    ReleaseSRWLockExclusive(&x->lock);
}

// The hash of the block just finished, as a "block" message
static bool p2p_send_block_hash(P2pSend *x)
{
    u8 d[32];
    if (!BCRYPT_SUCCESS(BCryptFinishHash(x->hash, d, 32, 0))) return false;
    BCryptDestroyHash(x->hash);
    x->hash = 0;
    char hex[65], msg[160];
    for (i32 i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", d[i]);
    i64 k = (x->pos - 1) / g_p2p_block;
    snprintf(msg, sizeof msg, "{\"t\":\"block\",\"file\":%d,\"at\":%lld,\"sha256\":\"%s\"}", x->cur, k, hex);
    return p2p_send_text(x->peer, msg);
}

// Sends what it can now: the files message once, then the asked-for file's bytes while there is credit and the
// channel isn't too full. Call it when the channel opens or drains and when a message comes, from one thread.
// False when something failed (a file that can't be read, the channel gone).
static bool p2p_send_step(P2pSend *x)
{
    if (!x->told) {
        char msg[P2P_FILES_MAX * 600 + 64];
        i32 n = snprintf(msg, sizeof msg, "{\"t\":\"files\",\"block\":%lld,\"files\":[", g_p2p_block);
        for (i32 i = 0; i < x->file_count; i++) {
            char esc[520];
            json_escape(x->files[i].name, esc, sizeof esc);
            n += snprintf(msg + n, sizeof msg - n, "%s{\"name\":\"%s\",\"size\":%lld}", i ? "," : "", esc,
                          x->files[i].size);
        }
        snprintf(msg + n, sizeof msg - n, "]}");
        if (!p2p_send_text(x->peer, msg)) return false;
        x->told = true;
    }
    for (;;) {
        AcquireSRWLockExclusive(&x->lock);
        i32 ask = x->ask_file;
        i64 from = x->ask_from, credit = x->credit;
        x->ask_file = -1;
        ReleaseSRWLockExclusive(&x->lock);
        if (ask >= 0) { // a new get: that file from there
            p2p_send_close_file(x);
            x->fh = CreateFileW(x->files[ask].path.s, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
                                FILE_SHARE_DELETE, 0, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, 0);
            LARGE_INTEGER at;
            at.QuadPart = from;
            if (x->fh != INVALID_HANDLE_VALUE) x->zeros = p2p_block_zeros(x->fh, x->files[ask].size);
            if (x->fh == INVALID_HANDLE_VALUE || !SetFilePointerEx(x->fh, at, 0, FILE_BEGIN)) {
                p2p_send_close_file(x);
                return false;
            }
            x->cur = ask;
            x->pos = from;
            char msg[64];
            snprintf(msg, sizeof msg, "{\"t\":\"from\",\"file\":%d,\"at\":%lld}", ask, from);
            if (!p2p_send_text(x->peer, msg)) return false;
        }
        if (x->cur < 0) return true;
        const P2pFile &f = x->files[x->cur];
        if (x->pos >= f.size) { // all sent (an empty file has no blocks)
            char msg[48];
            snprintf(msg, sizeof msg, "{\"t\":\"end\",\"file\":%d}", x->cur);
            x->ended |= 1u << x->cur;
            p2p_send_close_file(x);
            return p2p_send_text(x->peer, msg);
        }
        if (credit <= 0 || p2p_waiting(x->peer) >= P2P_SEND_AHEAD) return true;
        i64 block_end = (x->pos / g_p2p_block + 1) * g_p2p_block;
        i32 n = (i32)ImMin((i64)P2P_MESSAGE, ImMin(f.size, block_end) - x->pos);
        n = (i32)ImMin((i64)n, credit);
        if (!p2p_rate_take(x->rate, n)) return true;
        DWORD got = 0;
        if (!ReadFile(x->fh, x->buf, n, &got, 0) || (i32)got != n) return false;
        i64 zeros = ImMax(x->zeros, x->pos);
        if (zeros < x->pos + n) memset(x->buf + (zeros - x->pos), 0, (size_t)(x->pos + n - zeros));
        if (!x->hash && !BCRYPT_SUCCESS(BCryptCreateHash(x->alg, &x->hash, 0, 0, 0, 0, 0))) return false;
        BCryptHashData(x->hash, x->buf, n, 0);
        if (!p2p_send(x->peer, x->buf, n)) return false;
        x->pos += n;
        x->sent += n;
        AcquireSRWLockExclusive(&x->lock);
        x->credit -= n;
        ReleaseSRWLockExclusive(&x->lock);
        if ((x->pos % g_p2p_block == 0 || x->pos == f.size) && !p2p_send_block_hash(x)) return false;
    }
}

// A JSON string's value in a flat object, its escapes undone (\uXXXX only below 0x80, which is all signalling has)
static bool p2p_json_text(const char *json, const char *key, char *out, i32 cap)
{
    char pat[40];
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    const char *v = strstr(json, pat);
    if (!v) return false;
    i32 n = 0;
    for (v += strlen(pat); *v && *v != '"'; v++) {
        char c = *v;
        if (c == '\\') {
            c = *++v;
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
            else if (c == 'u' && isxdigit((u8)v[1]) && isxdigit((u8)v[2]) && isxdigit((u8)v[3]) &&
                     isxdigit((u8)v[4])) {
                char hex[5] = {v[1], v[2], v[3], v[4], 0};
                c = (char)strtol(hex, 0, 16);
                v += 4;
            } else if (!c) {
                break;
            }
        }
        if (n + 1 >= cap) return false;
        out[n++] = c;
    }
    out[n] = 0;
    return *v == '"';
}

// --- A share's link --------------------------------------------------------------------------------------------------
// https://rekodr.app/get/<code>#<fingerprint>: the code names the share at the signaller, which makes it (16 random
// bytes and an 8-byte tag of its own, base64url); the fingerprint (base64url of the certificate's SHA-256) stays in
// the receiver's browser, which refuses an offer showing any other.
static const char P2P_PAGE[] = "https://rekodr.app/get/";
// How long a link may last, in days: 30 unless the sharer picks another; 0 is Forever, until it is stopped
static const i32 P2P_DAYS[] = {1, 7, 30, 0};

struct P2pLink {
    char    code[40]; // the signaller's, "" until it has answered the make message
    char    pin[8];   // 6 digits, "" for a link without a PIN
    u8      salt[16]; // for the PIN's hash
    i32     days;     // one of P2P_DAYS
    i64     expires;  // Unix seconds, as the signaller gave it; 0 for Forever, or before it answered
    u8      owner[32]; // this PC's proof that the link is its own: the first make gives its SHA-256, and coming
                       // back to the link gives it whole
    P2pCert cert;
};

// A new link: its certificate, how long it lasts (`days`, 0 Forever) and, with `pin`, a PIN. The code and the
// expiry come from the signaller.
static bool p2p_link_make(P2pLink *l, bool pin, i32 days)
{
    *l = {};
    p2p_random(0, l->salt, sizeof l->salt);
    if (pin) {
        u32 r;
        do p2p_random(0, (u8 *)&r, sizeof r);
        while (r >= 4294000000u); // a multiple of 10^6, so every PIN is as likely
        snprintf(l->pin, sizeof l->pin, "%06u", r % 1000000);
    }
    l->days = days;
    p2p_random(0, l->owner, sizeof l->owner);
    return p2p_cert_make(&l->cert);
}

// The link to send; "" while the signaller hasn't given its code
static void p2p_link_url(const P2pLink &l, char *out, i32 cap)
{
    if (!l.code[0]) {
        out[0] = 0;
        return;
    }
    char fp[48];
    base64(l.cert.sha256, 32, fp, true);
    snprintf(out, cap, "%s%s#%s", P2P_PAGE, l.code, fp);
}

// What the signaller keeps to check a PIN: SHA-256 of the salt and the PIN's digits, in hex
static void p2p_pin_hash(const u8 salt[16], const char *pin, char out[65])
{
    u8 in[16 + 8], d[32];
    size_t n = strlen(pin);
    if (n > 8) n = 8;
    memcpy(in, salt, 16);
    memcpy(in + 16, pin, n);
    sha256(in, 16 + n, d);
    for (i32 i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

// --- A share: its link, its signalling and a connection for each receiver ---------------------------------------
// What this PC and the signaller (the Durable Object for the link's code) say, one JSON object a message:
//   app: {"t":"make","owner":"<hex>","days":D,"salt":"<hex>","pin":"<hex>","files":[{"name":"...","size":N},...]}
//        on a new link, "owner" the SHA-256 of P2pLink::owner; coming back to one (?code=), "secret" in its place:
//        the owner bytes themselves, which the signaller checks against the first make's before it takes the line.
//        A make again changes nothing of the link.
//   sig: {"t":"made","code":"...","expires":E} the link's code and when it ends (Unix seconds, 0 for Forever: a make
//                                              again keeps the first); {"t":"bad"} when the make wasn't taken,
//                                              {"t":"busy"} when this line wasn't (it closes; the next one tries)
//   sig: {"t":"over"}                          the link expired or was stopped, or the signaller doesn't know it:
//                                              it can't be made again; "why":"pins" when too many wrong PINs ended it
//   sig: {"t":"join","r":R}                    receiver R pressed Download and gave the PIN: send it an offer
//   app: {"t":"offer","r":R,"sdp":"..."}
//   sig: {"t":"answer","r":R,"sdp":"..."}
//   both: {"t":"cand","r":R,"cand":"...","mid":"..."}
//   sig: {"t":"left","r":R}                    its page's line to the signaller closed
//   app: {"t":"stop"}                          Stop sharing: the link ends
// A link ends for good only on "over"; a refused line (an empty 404) is tried again later.
// "make" comes first, and again each time the connection to the signaller is made anew (p2p_share_hello); "pin" is
// p2p_pin_hash's, "" without a PIN. The signaller checks what a receiver types against it and says nothing about this
// PC to a receiver before it matches.
enum { P2P_RECEIVERS_MAX = 8, P2P_QUEUE = 256 };

struct P2pShare;
struct P2pReceiver {
    P2pShare     *share;
    i32           r; // the signaller's number for it
    P2pPeer      *peer;
    P2pSend       send;
    volatile LONG gone;    // its connection ended
    bool          counted; // it got every file, and P2pShare::done counts it
};

struct P2pShare {
    P2pLink      link;
    P2pFile      files[P2P_FILES_MAX];
    i32          file_count;
    bool         stun;
    void        *ctx;
    void       (*signal)(void *ctx, const char *text); // to the signaller, on the thread that calls p2p_share_step
    SRWLOCK      lock;                                 // the queues: hooks and the signaller's thread add to them
    char        *in[P2P_QUEUE], *out[P2P_QUEUE];
    i32          in_count, out_count;
    P2pReceiver *rx[P2P_RECEIVERS_MAX];
    i32          sending; // receivers connected
    P2pRate     *rate;    // the upload limit its receivers share, 0 for none
    i64          sent;    // bytes sent to receivers that have gone, for the speed (p2p_share_sent)
    i32          done;    // receivers that got every file to its end
    char        *make;    // the make message after its owner field, for each new connection to the signaller
    i32          bad;     // the signaller refused the make message: how many times since it last took one
    bool         closing; // the link is ending: no receiver joins any more
    volatile LONG made;   // the signaller answered this connection's make: what is sent now reaches it
    volatile LONG over;   // the link is over: it expired or was stopped (the signaller said "over")
    bool         stop_said; // stop went out on this connection (p2p_share_say_stop); a new "made" clears it
    bool         over_pins; // and it said why: too many wrong PINs
};

static void p2p_queue(P2pShare *s, bool out, char *text)
{
    if (!text) return;
    AcquireSRWLockExclusive(&s->lock);
    char **q = out ? s->out : s->in;
    i32 &n = out ? s->out_count : s->in_count;
    if (n < P2P_QUEUE) q[n++] = text;
    else free(text);
    ReleaseSRWLockExclusive(&s->lock);
}

// A message for the signaller about receiver r, with up to two string fields escaped
static void p2p_share_say(P2pShare *s, const char *t, i32 r, const char *k1, const char *v1, const char *k2 = 0,
                          const char *v2 = 0)
{
    size_t cap = 64 + (v1 ? strlen(v1) * 6 : 0) + (v2 ? strlen(v2) * 6 : 0);
    char *msg = (char *)malloc(cap);
    if (!msg) return;
    i32 n = snprintf(msg, cap, "{\"t\":\"%s\",\"r\":%d", t, r);
    for (i32 i = 0; i < 2; i++) {
        const char *k = i ? k2 : k1, *v = i ? v2 : v1;
        if (!k) continue;
        msg[n++] = ',', msg[n++] = '"';
        n += snprintf(msg + n, cap - n, "%s\":\"", k);
        json_escape(v, msg + n, (i32)(cap - n - 3));
        n += (i32)strlen(msg + n);
        msg[n++] = '"';
    }
    msg[n++] = '}', msg[n] = 0;
    p2p_queue(s, true, msg);
}

static void p2p_rx_description(void *c, P2pPeer *, const char *type, const char *sdp)
{
    P2pReceiver *x = (P2pReceiver *)c;
    if (!strcmp(type, "offer")) p2p_share_say(x->share, "offer", x->r, "sdp", sdp);
}

static void p2p_rx_candidate(void *c, P2pPeer *, const char *cand, const char *mid)
{
    P2pReceiver *x = (P2pReceiver *)c;
    p2p_share_say(x->share, "cand", x->r, "cand", cand, "mid", mid ? mid : "");
}

static void p2p_rx_message(void *c, P2pPeer *, const u8 *data, i32 size)
{
    if (size < 0) p2p_send_control(&((P2pReceiver *)c)->send, (const char *)data);
}

static void p2p_rx_closed(void *c, P2pPeer *) { InterlockedExchange(&((P2pReceiver *)c)->gone, 1); }

static void p2p_rx_free(P2pReceiver *x)
{
    x->share->sent += x->send.sent;
    p2p_free(x->peer); // no hook runs after this
    p2p_send_free(&x->send);
    free(x);
}

// A share of `files` (copied; the files must stay as they are while it lasts) on `link`, one just made or one kept
// from before (its code then set): makes its make message, which goes out with p2p_share_hello. `signal` takes what
// goes to the signaller.
static bool p2p_share_on(P2pShare *s, const P2pLink &link, const P2pFile *files, i32 n, bool stun, void *ctx,
                         void (*signal)(void *, const char *))
{
    *s = {};
    if (n < 1 || n > P2P_FILES_MAX) return false;
    s->link = link;
    bool pin = link.pin[0] != 0;
    memcpy(s->files, files, n * sizeof *files);
    s->file_count = n;
    s->stun = stun;
    s->ctx = ctx;
    s->signal = signal;
    InitializeSRWLock(&s->lock);
    char hash[65] = "", salt[33];
    if (pin) p2p_pin_hash(s->link.salt, s->link.pin, hash);
    for (i32 i = 0; i < 16; i++) snprintf(salt + 2 * i, 3, "%02x", s->link.salt[i]);
    size_t cap = P2P_FILES_MAX * 600 + 256;
    char *msg = (char *)malloc(cap);
    if (!msg) return false;
    i32 k = snprintf(msg, cap, "\"days\":%d,\"salt\":\"%s\",\"pin\":\"%s\",\"files\":[",
                     s->link.days, salt, hash);
    for (i32 i = 0; i < n; i++) {
        char esc[520];
        json_escape(files[i].name, esc, sizeof esc);
        k += snprintf(msg + k, cap - k, "%s{\"name\":\"%s\",\"size\":%lld}", i ? "," : "", esc, files[i].size);
    }
    snprintf(msg + k, cap - k, "]}");
    s->make = msg;
    return true;
}

// A new share of `files` on a new link: `pin` with a PIN, lasting `days` (0 Forever)
static bool p2p_share_start(P2pShare *s, const P2pFile *files, i32 n, bool pin, i32 days, bool stun, void *ctx,
                            void (*signal)(void *, const char *))
{
    P2pLink link;
    bool ok = p2p_link_make(&link, pin, days) && p2p_share_on(s, link, files, n, stun, ctx, signal);
    SecureZeroMemory(&link, sizeof link);
    return ok;
}

// The link's code, "" before the signaller gave it; any thread
static void p2p_share_code(P2pShare *s, char *out, i32 cap)
{
    AcquireSRWLockShared(&s->lock);
    snprintf(out, cap, "%s", s->link.code);
    ReleaseSRWLockShared(&s->lock);
}

// A connection to the signaller was made: it hears the make message, first and after every new connection. What
// the connection before said and wasn't handled yet is dropped, so its "made" doesn't count for this one.
static void p2p_share_hello(P2pShare *s)
{
    InterlockedExchange(&s->made, 0);
    AcquireSRWLockExclusive(&s->lock);
    char *msg = 0;
    if (s->make) {
        char owner[65];
        u8 d[32];
        bool code = s->link.code[0] != 0;
        if (code) memcpy(d, s->link.owner, 32);
        else sha256(s->link.owner, 32, d);
        hex_of(d, 32, owner);
        SecureZeroMemory(d, sizeof d);
        size_t cap = strlen(s->make) + 128;
        msg = (char *)malloc(cap);
        if (msg) snprintf(msg, cap, "{\"t\":\"make\",\"%s\":\"%s\",%s", code ? "secret" : "owner", owner, s->make);
        SecureZeroMemory(owner, sizeof owner);
    }
    for (i32 i = 0; i < s->in_count; i++) free(s->in[i]);
    s->in_count = 0;
    char **q = s->out;
    if (msg && s->out_count < P2P_QUEUE) q[s->out_count++] = msg, msg = 0;
    ReleaseSRWLockExclusive(&s->lock);
    free(msg);
}

// A message from the signaller, from any thread
static void p2p_share_heard(P2pShare *s, const char *text) { p2p_queue(s, false, _strdup(text)); }

static P2pReceiver *p2p_share_find(P2pShare *s, i32 r)
{
    for (i32 i = 0; i < P2P_RECEIVERS_MAX; i++)
        if (s->rx[i] && s->rx[i]->r == r) return s->rx[i];
    return 0;
}

// What the signaller said
static void p2p_share_handle(P2pShare *s, const char *text)
{
    char t[16], v[24];
    if (!json_field(text, "t", t, sizeof t)) return;
    if (!strcmp(t, "made")) {
        char code[40];
        char e[24];
        bool got = p2p_json_text(text, "code", code, sizeof code);
        i64 expires = json_field(text, "expires", e, sizeof e) ? _atoi64(e) : 0;
        AcquireSRWLockExclusive(&s->lock); // the line and the window read them (p2p_share_code)
        if (got) str_set(s->link.code, code);
        s->link.expires = expires;
        ReleaseSRWLockExclusive(&s->lock);
        s->bad = 0;
        s->stop_said = false;
        InterlockedExchange(&s->made, 1);
        return;
    }
    if (!strcmp(t, "bad")) { // "busy" (another line was taken first) needs nothing: the line comes back by itself
        s->bad++;
        return;
    }
    if (!strcmp(t, "over")) {
        char why[16];
        s->over_pins = json_field(text, "why", why, sizeof why) && !strcmp(why, "pins");
        InterlockedExchange(&s->over, 1);
        return;
    }
    if (!json_field(text, "r", v, sizeof v)) return;
    i32 r = atoi(v);
    P2pReceiver *x = p2p_share_find(s, r);
    if (!strcmp(t, "join")) {
        i32 slot = -1;
        for (i32 i = 0; i < P2P_RECEIVERS_MAX && slot < 0; i++)
            if (!s->rx[i]) slot = i;
        if (x || slot < 0 || s->closing) return; // already connecting, as many as there can be, or ending
        x = (P2pReceiver *)calloc(1, sizeof *x);
        if (!x) return;
        x->share = s;
        x->r = r;
        if (!p2p_send_init(&x->send, 0, s->files, s->file_count)) {
            p2p_send_free(&x->send);
            free(x);
            return;
        }
        x->send.rate = s->rate;
        P2pHooks h = {};
        h.ctx = x;
        h.description = p2p_rx_description;
        h.candidate = p2p_rx_candidate;
        h.message = p2p_rx_message;
        h.closed = p2p_rx_closed;
        s->rx[slot] = x; // before p2p_new: its hooks can run before it returns
        x->peer = x->send.peer = p2p_new(h, "files", s->stun, &s->link.cert);
        if (!x->peer) {
            s->rx[slot] = 0;
            p2p_rx_free(x);
        }
        return;
    }
    if (!x) return;
    if (!strcmp(t, "answer")) {
        char *sdp = (char *)malloc(strlen(text) + 1);
        if (sdp && p2p_json_text(text, "sdp", sdp, (i32)strlen(text) + 1)) p2p_remote(x->peer, "answer", sdp);
        free(sdp);
    } else if (!strcmp(t, "cand")) {
        char cand[512], mid[64];
        if (p2p_json_text(text, "cand", cand, sizeof cand) && p2p_json_text(text, "mid", mid, sizeof mid))
            p2p_remote_candidate(x->peer, cand, mid);
    } else if (!strcmp(t, "left")) { // its page's line to the signaller closed: an open channel goes on until it closes
        if (!x->peer->dc || !rtcIsOpen(x->peer->dc)) InterlockedExchange(&x->gone, 1);
    }
}

// Does what is waiting: the signaller's messages, a connection for each receiver that joined, the bytes they asked
// for, and what goes to the signaller. Call it often (every few ms while sending), always from the same thread.
static void p2p_share_step(P2pShare *s)
{
    AcquireSRWLockExclusive(&s->lock);
    static char *in[P2P_QUEUE];
    i32 n = s->in_count;
    memcpy(in, s->in, n * sizeof *in);
    s->in_count = 0;
    ReleaseSRWLockExclusive(&s->lock);
    for (i32 i = 0; i < n; i++) {
        p2p_share_handle(s, in[i]);
        free(in[i]);
    }
    s->sending = 0;
    for (i32 i = 0; i < P2P_RECEIVERS_MAX; i++) {
        P2pReceiver *x = s->rx[i];
        if (!x) continue;
        if (x->gone || (x->peer->dc && rtcIsOpen(x->peer->dc) && !p2p_send_step(&x->send))) {
            s->rx[i] = 0;
            p2p_rx_free(x);
            continue;
        }
        if (!x->counted && x->send.ended == (1u << s->file_count) - 1) x->counted = true, s->done++;
        s->sending++;
    }
    AcquireSRWLockExclusive(&s->lock);
    static char *out[P2P_QUEUE];
    n = s->out_count;
    memcpy(out, s->out, n * sizeof *out);
    s->out_count = 0;
    ReleaseSRWLockExclusive(&s->lock);
    for (i32 i = 0; i < n; i++) {
        if (s->signal) s->signal(s->ctx, out[i]);
        free(out[i]);
    }
}

// Bytes sent to every receiver so far
static i64 p2p_share_sent(const P2pShare *s)
{
    i64 n = s->sent;
    for (i32 i = 0; i < P2P_RECEIVERS_MAX; i++)
        if (s->rx[i]) n += s->rx[i]->send.sent;
    return n;
}

// Stop sharing: closes every connection and tells the signaller the link ends. The signaller answers "over" (and
// ignores stop on a connection whose make it hasn't answered), so the caller says it again on each new connection
// until then. The share stays as it is for its line; p2p_share_free after the line ended.
static void p2p_share_say_stop(P2pShare *s)
{
    s->closing = true;
    for (i32 i = 0; i < P2P_RECEIVERS_MAX; i++)
        if (s->rx[i]) p2p_rx_free(s->rx[i]), s->rx[i] = 0;
    AcquireSRWLockExclusive(&s->lock);
    for (i32 i = 0; i < s->out_count; i++) free(s->out[i]); // signalling for connections now closed
    s->out_count = 0;
    ReleaseSRWLockExclusive(&s->lock);
    s->stop_said = true;
    if (s->signal) s->signal(s->ctx, "{\"t\":\"stop\"}");
}

// Frees what the share holds and forgets its link; its line has ended (p2p_line_end), or it never had one
static void p2p_share_free(P2pShare *s)
{
    for (i32 i = 0; i < P2P_RECEIVERS_MAX; i++)
        if (s->rx[i]) p2p_rx_free(s->rx[i]), s->rx[i] = 0;
    AcquireSRWLockExclusive(&s->lock);
    for (i32 i = 0; i < s->in_count; i++) free(s->in[i]);
    for (i32 i = 0; i < s->out_count; i++) free(s->out[i]);
    s->in_count = s->out_count = 0;
    SecureZeroMemory(&s->link, sizeof s->link);
    free(s->make);
    s->make = 0;
    ReleaseSRWLockExclusive(&s->lock);
}

// --- How strict this PC's network is ---------------------------------------------------------------------------------
// Asked when a link is made: one UDP socket sends a STUN binding request to each server, and what each says it saw
// (the address and port the NAT gave this socket) tells the kind of NAT. Different mappings mean a NAT that maps per
// destination, so a receiver behind a NAT of their own will nearly always fail to connect; no answer at all means UDP
// is blocked. One server's answer is a snapshot of that moment, not a promise about every receiver.
enum P2pNat {
    P2P_NAT_BLOCKED, // neither server answered: nobody can download
    P2P_NAT_UNKNOWN, // only one answered: nothing to compare
    P2P_NAT_EASY,    // both saw the same address and port
    P2P_NAT_STRICT,  // they saw different ones: most receivers can't connect
};

enum { P2P_STUN_MAGIC = 0x2112A442 };

// A binding request with transaction id `id`
static void p2p_stun_request(u8 out[20], const u8 id[12])
{
    out[0] = 0x00, out[1] = 0x01, out[2] = out[3] = 0; // Binding, no attributes
    out[4] = 0x21, out[5] = 0x12, out[6] = 0xA4, out[7] = 0x42;
    memcpy(out + 8, id, 12);
}

// The address in a binding success response to request `id`, as "ip:port" (IPv6 in brackets). False for anything else.
static bool p2p_stun_mapped(const u8 *m, i32 n, const u8 id[12], char *out, i32 cap)
{
    if (n < 20 || m[0] != 0x01 || m[1] != 0x01 || memcmp(m + 4, "\x21\x12\xA4\x42", 4) || memcmp(m + 8, id, 12))
        return false;
    i32 len = (m[2] << 8) | m[3];
    if (20 + len > n) return false;
    bool found = false;
    for (i32 at = 20; at + 4 <= 20 + len;) {
        i32 type = (m[at] << 8) | m[at + 1], alen = (m[at + 2] << 8) | m[at + 3];
        const u8 *v = m + at + 4;
        if (at + 4 + alen > 20 + len) break;
        bool xored = type == 0x0020;
        if ((xored || (type == 0x0001 && !found)) && alen >= 8) { // XOR-MAPPED-ADDRESS wins over MAPPED-ADDRESS
            u8 key[16];
            memcpy(key, m + 4, 16); // the magic cookie, then the transaction id (for IPv6)
            u16 port = (u16)((v[2] << 8) | v[3]);
            if (xored) port ^= 0x2112;
            u8 a[16];
            i32 alen_ip = v[1] == 1 ? 4 : v[1] == 2 ? 16 : 0;
            if (!alen_ip || alen < 4 + alen_ip) break;
            for (i32 i = 0; i < alen_ip; i++) a[i] = v[4 + i] ^ (xored ? key[i] : 0);
            char ip[64];
            if (!inet_ntop(alen_ip == 4 ? AF_INET : AF_INET6, a, ip, sizeof ip)) break;
            snprintf(out, cap, alen_ip == 4 ? "%s:%u" : "[%s]:%u", ip, port);
            found = true;
            if (xored) break;
        }
        at += 4 + ((alen + 3) & ~3);
    }
    return found;
}

// Asks each of `servers` ("host:port", or the "stun:" form P2P_STUN uses) from one socket, resending every 500 ms
// until each has answered or `wait_ms` has gone. `seen` (optional) gets what each server saw, "" for no answer.
static P2pNat p2p_nat_check(const char *const *servers, i32 n, i32 wait_ms, char (*seen)[64] = 0)
{
    enum { MAX = 4 };
    n = ImMin(n, (i32)MAX);
    char got[MAX][64] = {};
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in to[MAX] = {};
    bool known[MAX] = {};
    u8 id[MAX][12];
    if (sock != INVALID_SOCKET) {
        sockaddr_in any = {};
        any.sin_family = AF_INET;
        bind(sock, (sockaddr *)&any, sizeof any);
        for (i32 i = 0; i < n; i++) {
            char host[256];
            const char *s = strncmp(servers[i], "stun:", 5) ? servers[i] : servers[i] + 5;
            str_set(host, s);
            char *colon = strrchr(host, ':');
            if (!colon) continue;
            *colon = 0;
            addrinfo hints = {}, *res = 0;
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            if (getaddrinfo(host, colon + 1, &hints, &res) || !res) continue;
            memcpy(&to[i], res->ai_addr, sizeof to[i]);
            freeaddrinfo(res);
            known[i] = true;
            p2p_random(0, id[i], 12);
        }
        u64 t0 = GetTickCount64(), last = 0;
        bool first = true;
        for (;;) {
            u64 now = GetTickCount64();
            i32 left = 0;
            for (i32 i = 0; i < n; i++) left += known[i] && !got[i][0];
            if (!left || now - t0 >= (u64)wait_ms) break;
            if (first || now - last >= 500) { // (re)send to every server that hasn't answered
                for (i32 i = 0; i < n; i++) {
                    if (!known[i] || got[i][0]) continue;
                    u8 req[20];
                    p2p_stun_request(req, id[i]);
                    sendto(sock, (const char *)req, sizeof req, 0, (sockaddr *)&to[i], sizeof to[i]);
                }
                first = false;
                last = now;
            }
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(sock, &rd);
            timeval tv = {0, 50 * 1000};
            if (select(0, &rd, 0, 0, &tv) <= 0) continue;
            u8 buf[576];
            i32 k = recv(sock, (char *)buf, sizeof buf, 0);
            for (i32 i = 0; i < n && k > 0; i++)
                if (known[i] && !got[i][0] && p2p_stun_mapped(buf, k, id[i], got[i], sizeof got[i])) break;
        }
        closesocket(sock);
    }
    WSACleanup();
    i32 answers = 0;
    bool same = true;
    for (i32 i = 0; i < n; i++) {
        if (seen) memcpy(seen[i], got[i], 64);
        if (!got[i][0]) continue;
        for (i32 j = 0; j < i; j++)
            if (got[j][0] && strcmp(got[i], got[j])) same = false;
        answers++;
    }
    return !answers ? P2P_NAT_BLOCKED : answers == 1 ? P2P_NAT_UNKNOWN : same ? P2P_NAT_EASY : P2P_NAT_STRICT;
}

// --- The line to the signaller ---------------------------------------------------------------------------------------
// One WebSocket per share to rekodr-api: GET /v1/p2p for a new link, /v1/p2p?code=<code> to come back to it, signed
// like every request (the signature covers that path and query; there is no body). Its own thread connects, hears
// what the signaller says (p2p_share_heard) and connects again after a drop, waiting longer each time up to a
// minute, until the link is over. What the share says goes out from the thread that steps it (p2p_line_say, the
// share's `signal`); while the line is down that is dropped, and the make message the next connection opens with
// puts the link back. The text "ping" every 30 s keeps it open; the signaller answers "pong" without waking.
struct P2pLine {
    P2pShare     *share;
    wchar_t       host[128];
    char          key[80];
    HANDLE        thread;
    volatile LONG stop;
    SRWLOCK       lock;     // ws: whoever sends holds it shared, whoever closes it holds it alone
    HINTERNET     ws;       // 0 while down
    HINTERNET     opening;  // the request of a connection being made, so p2p_line_end can cut it short
    volatile LONG up;       // connections made so far
    u64           pinged;   // GetTickCount64 of the last ping
};

static void p2p_line_say(void *ctx, const char *text)
{
    P2pLine *l = (P2pLine *)ctx;
    AcquireSRWLockShared(&l->lock);
    if (l->ws)
        WinHttpWebSocketSend(l->ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, (void *)text, (DWORD)strlen(text));
    ReleaseSRWLockShared(&l->lock);
}

// Opens the WebSocket; 0 when it couldn't (no answer, or anything but the upgrade)
static HINTERNET p2p_line_open(P2pLine *l, HINTERNET *session_out)
{
    char path[96], code[40];
    p2p_share_code(l->share, code, sizeof code);
    if (code[0]) snprintf(path, sizeof path, "/v1/p2p?code=%s", code);
    else str_set(path, "/v1/p2p");
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    i64 secs = (((i64)now.dwHighDateTime << 32 | now.dwLowDateTime) - 116444736000000000ll) / 10000000;
    char sig[128];
    art_service_sign(l->key, path, secs, sig, sizeof sig);
    wchar_t header[200], wpath[96];
    swprintf(header, COUNT(header), ART_SERVICE_SIG_HEADER L": %hs\r\n", sig);
    utf8_to_wide(path, wpath, COUNT(wpath));
    u16 port = loopback_port(l->host);
    bool plain = port != 0;
    if (!plain && wcsstr(l->host, L"://")) return 0;
    DWORD proxy = plain ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
    HINTERNET session = WinHttpOpen(L"rekodr", proxy, 0, 0, 0);
    HINTERNET conn = session ? WinHttpConnect(session, plain ? L"127.0.0.1" : l->host, port ? port : 443, 0) : 0;
    HINTERNET req = conn ? WinHttpOpenRequest(conn, L"GET", wpath, 0, 0, 0, plain ? 0 : WINHTTP_FLAG_SECURE) : 0;
    HINTERNET ws = 0;
    AcquireSRWLockExclusive(&l->lock);
    bool stopped = l->stop != 0;
    if (!stopped) l->opening = req;
    ReleaseSRWLockExclusive(&l->lock);
    if (req && !stopped) {
        WinHttpSetTimeouts(req, 10000, 10000, 10000, 10000);
        DWORD status = 0, size = sizeof status;
        if (WinHttpSetOption(req, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, 0, 0) &&
            WinHttpSendRequest(req, header, (DWORD)-1L, 0, 0, 0, 0) && WinHttpReceiveResponse(req, 0) &&
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, 0, &status, &size, 0) &&
            status == 101)
            ws = WinHttpWebSocketCompleteUpgrade(req, 0);
        if (!ws) log_line("p2p: the signaller didn't take the line (status %u, error %d)", status, (int)GetLastError());
    }
    AcquireSRWLockExclusive(&l->lock);
    bool cut = stopped || (req && !l->opening); // p2p_line_end closed the request already
    l->opening = 0;
    ReleaseSRWLockExclusive(&l->lock);
    if (req && (stopped || !cut)) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (cut) {
        if (ws) WinHttpCloseHandle(ws);
        if (session) WinHttpCloseHandle(session);
        return 0;
    }
    if (ws) *session_out = session;
    else if (session) WinHttpCloseHandle(session);
    return ws;
}

static DWORD WINAPI p2p_line_thread(void *ctx)
{
    P2pLine *l = (P2pLine *)ctx;
    i32 wait_s = 2;
    char *buf = (char *)malloc(65536);
    while (!l->stop && !l->share->over && buf) {
        HINTERNET session = 0, ws = p2p_line_open(l, &session);
        if (ws) {
            AcquireSRWLockExclusive(&l->lock);
            bool stopped = l->stop != 0; // p2p_line_end ran after the request was done: it found nothing to close
            if (!stopped) l->ws = ws;
            ReleaseSRWLockExclusive(&l->lock);
            if (stopped) {
                WinHttpCloseHandle(ws);
                WinHttpCloseHandle(session);
                break;
            }
            InterlockedIncrement(&l->up);
            p2p_share_hello(l->share);
            DWORD got = 0;
            for (;;) { // a message at a time, its fragments joined; one longer than the buffer is dropped
                DWORD n = 0;
                WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
                if (WinHttpWebSocketReceive(ws, buf + got, 65535 - got, &n, &type) != NO_ERROR) break;
                if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) break;
                got += n;
                if (type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE && got < 65535) continue;
                if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
                    buf[got] = 0;
                    if (strcmp(buf, "pong")) p2p_share_heard(l->share, buf);
                }
                got = 0;
            }
            AcquireSRWLockExclusive(&l->lock);
            HINTERNET mine = l->ws;
            l->ws = 0;
            ReleaseSRWLockExclusive(&l->lock);
            if (mine) WinHttpCloseHandle(mine);
            WinHttpCloseHandle(session);
            if (!l->stop) log_line("p2p: the line to the signaller dropped");
            if (l->share->made) wait_s = 2; // it was taken: a drop comes back soon; a refused one waits longer
        }
        for (i32 i = 0; i < wait_s * 10 && !l->stop; i++) Sleep(100);
        wait_s = ImMin(wait_s * 2, 60);
    }
    free(buf);
    return 0;
}

// Opens the line for `share` to `host` (a host name, or http://127.0.0.1:<port> for a test signaller), signed with
// `key`, and makes the share speak through it
static bool p2p_line_start(P2pLine *l, P2pShare *share, const char *host, const char *key)
{
    *l = {};
    l->share = share;
    utf8_to_wide(host, l->host, COUNT(l->host));
    str_set(l->key, key);
    InitializeSRWLock(&l->lock);
    share->ctx = l;
    share->signal = p2p_line_say;
    l->pinged = GetTickCount64();
    l->thread = CreateThread(0, 0, p2p_line_thread, l, 0, 0);
    return l->thread != 0;
}

// The ping, every 30 s; call it with p2p_share_step
static void p2p_line_tick(P2pLine *l)
{
    u64 now = GetTickCount64();
    if (now - l->pinged < 30000) return;
    l->pinged = now;
    p2p_line_say(l, "ping");
}

// Closes the line; the share says nothing more after this. A share that stops says so (p2p_share_say_stop) before.
static void p2p_line_end(P2pLine *l)
{
    InterlockedExchange(&l->stop, 1);
    AcquireSRWLockExclusive(&l->lock);
    HINTERNET ws = l->ws, opening = l->opening;
    l->ws = l->opening = 0;
    ReleaseSRWLockExclusive(&l->lock);
    if (opening) WinHttpCloseHandle(opening); // a connection being made gives up now
    if (ws) {
        WinHttpWebSocketClose(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, 0, 0);
        WinHttpCloseHandle(ws); // the thread's receive returns
    }
    if (l->thread) {
        WaitForSingleObject(l->thread, INFINITE);
        CloseHandle(l->thread);
    }
    l->thread = 0;
    if (l->share && l->share->ctx == l) l->share->signal = 0;
}
