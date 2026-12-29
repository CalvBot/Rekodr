// Links, included by rekodr.cpp after r2.cpp, which says how they work.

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

// An upload ended with its link: how long it took and, for a link given out at `out_us` before its clip was up
// (r2_upload_first), how long after the link, and the link goes on the list whose Discord fetches are read back
// (R2_T_DISCORD).
static void r2_upload_log(u32 job, const char *key, i64 bytes, i64 up_us, i64 out_us = 0)
{
    i64 end = now_us();
    f64 secs = (f64)(end - up_us) / 1e6;
    perf_upload(bytes, secs);
    if (out_us)
        log_line("r2: job %u: %lld bytes in %.1f s; the link went out %.2f s before the end", job, bytes, secs,
                 (f64)(end - out_us) / 1e6);
    else
        log_line("r2: job %u: %lld bytes in %.1f s (%.1f MB/s); the link went out at the end", job, bytes, secs,
                 secs > 0 ? (f64)bytes / secs / 1e6 : 0.0);
    AcquireSRWLockExclusive(&g_r2.lock);
    if (g_r2.discord_count == COUNT(g_r2.discord)) { // full: the oldest goes unread
        memmove(&g_r2.discord[0], &g_r2.discord[1], sizeof g_r2.discord[0] * (COUNT(g_r2.discord) - 1));
        g_r2.discord_count--;
    }
    auto &w = g_r2.discord[g_r2.discord_count++];
    str_set(w.key, key);
    w.out_us = out_us ? out_us : end;
    w.end_us = end;
    ReleaseSRWLockExclusive(&g_r2.lock);
}

// The job's link goes out before its upload ends (r2_upload_first): the job says so, still uploading.
static void r2_job_early(u32 id, const char *url)
{
    AcquireSRWLockExclusive(&g_r2.lock);
    for (R2Job &j : g_r2.jobs)
        if (id && j.id == id && j.state == R2_UPLOADING) {
            j.early = true;
            str_set(j.url, url);
        }
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_post(R2_EV_JOB, id);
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
    bool p_short = copy && s.preview > 0 && s.seconds > s.preview;
    R2PageParts p = {title, s.page_w, s.page_h, copy ? s.social_w : s.page_w, copy ? s.social_h : s.page_h, tw, th,
                     emoji, p_short ? s.preview : 0, s.marks, icon,
                     g_app.config.accent, art, s.coming, s.coming && p_short ? (f64)s.seconds : 0, s.lost};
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
        if (size > best && replace_file(tried.s, jpg.s)) best = size;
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

// Deletes what a share has in the bucket: the file at `key`, its small copy beside it with `social`, with a page
// the picture beside it and the page's data, and with `paused` its pause mark (r2_paused_key). Each is tried; true
// only when all of them have gone (one not there counts as gone), so a share is deleted again until nothing is left.
static bool r2_delete_share(const R2Conf &c, const char *key, bool page, bool social, bool paused = false)
{
    bool ok = r2_delete_object(c, key);
    char k[R2_KEY_MAX];
    if (social) {
        r2_social_key(key, k);
        ok = r2_delete_object(c, k) && ok;
    }
    if (page) {
        r2_thumb_key(key, k);
        ok = r2_delete_object(c, k) && ok;
        r2_data_key(key, k);
        ok = r2_delete_object(c, k) && ok;
    }
    if (paused) {
        r2_paused_key(key, k);
        ok = r2_delete_object(c, k) && ok;
    }
    return ok;
}

// Clears the shares at `plan` (indexes, under the lock when it was made) from the bucket, keeping their entries so
// they can be shared again. `why` is for the log. Returns whether all of them went.
static bool r2_remove_planned(const R2Conf &c, const i32 *plan, i32 n, const char *why = "to stay under the limit")
{
    static char gone[R2_MAX_SHARES][R2_KEY_MAX];
    static bool gone_page[R2_MAX_SHARES], gone_social[R2_MAX_SHARES], gone_paused[R2_MAX_SHARES];
    AcquireSRWLockShared(&g_r2.lock);
    for (i32 i = 0; i < n; i++) {
        str_set(gone[i], g_r2.shares[plan[i]].key);
        gone_page[i] = g_r2.shares[plan[i]].page_w > 0;
        gone_social[i] = g_r2.shares[plan[i]].social == 1;
        gone_paused[i] = g_r2.shares[plan[i]].paused != 0;
    }
    ReleaseSRWLockShared(&g_r2.lock);
    bool all = true;
    for (i32 i = 0; i < n; i++) {
        if (!r2_delete_share(c, gone[i], gone_page[i], gone_social[i], gone_paused[i])) {
            all = false;
            continue;
        }
        AcquireSRWLockExclusive(&g_r2.lock);
        i32 k = r2_find_locked(gone[i]);
        if (k >= 0) {
            g_r2.shares[k].removed = true;
            g_r2.shares[k].paused = 0;
        }
        r2_save_locked();
        ReleaseSRWLockExclusive(&g_r2.lock);
        log_line("r2: removed %s %s", gone[i], why);
    }
    if (n > 0) r2_post(R2_EV_HISTORY, 0);
    return all;
}

static bool r2_upload_class_ok(const R2Conf &c, char *err, i32 cap); // account.cpp: the bucket isn't on IA

// The upload step of a job, then the cleanup, while holding the bucket's upload lock. With `keep` the new cut goes
// into the playing link t.key in place: the clip first, so a failed upload leaves the link as it was, then its
// picture, small copy and page; nothing of the link is deleted on a failure or a late cancel. A paused link that waits
// for it (R2Share.bring) plays again from then on.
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
    ReleaseSRWLockExclusive(&g_r2.lock);

    if (t.social.s[0] && r2_cancelled(job)) DeleteFileW(t.social.s);
    if (r2_cancelled_before(job, t.file)) return;
    R2Share before = {}; // keep: the link as it was
    if (t.keep) {
        AcquireSRWLockExclusive(&g_r2.lock);
        r2_load_locked();
        i32 at = r2_find_locked(t.key);
        bool live = at >= 0 && r2_takes_clip(g_r2.shares[at], now_us());
        if (live) before = g_r2.shares[at];
        ReleaseSRWLockExclusive(&g_r2.lock);
        if (!live) { // paused, removed or past its time since: it isn't put back up for this
            DeleteFileW(t.file.s);
            if (t.social.s[0]) DeleteFileW(t.social.s);
            r2_job_end(job, false, "", "The link doesn't play any more");
            return;
        }
    }
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    i64 bytes = GetFileAttributesExW(t.file.s, GetFileExInfoStandard, &fa)
                    ? ((i64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow : 0;
    i64 social_bytes = t.social.s[0] && GetFileAttributesExW(t.social.s, GetFileExInfoStandard, &fa)
                           ? ((i64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow : 0;
    char key[R2_KEY_MAX], err[256] = "";
    i32 plan[R2_MAX_SHARES];

    // Room first, from the bucket's real size: the oldest links go until this one, its small copy, page and
    // picture fit, and the bucket is listed again to see that they did. Nothing goes up while the space isn't known,
    // a delete failed or the bucket is on Infrequent Access (r2_upload_class_ok). Uploads run one at a time on this
    // thread, so two can't both count the same room.
    r2_abort_stale(t.conf, now_us());
    i64 folder = r2_bucket_bytes(t.conf);
    bool with_page = t.keep ? before.page_w > 0 : t.page; // a link kept stays a page or a file
    i64 incoming = bytes + social_bytes + (with_page ? R2_PAGE_ROOM : 0);
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i32 reuse = t.key[0] ? r2_find_locked(t.key) : -1;
    i64 cap = r2_cap_locked();
    i32 clear = folder < 0 ? 0 : r2_plan_cleanup(g_r2.shares, g_r2.count, cap,
                                                incoming + r2_untracked_locked(folder), reuse, plan, COUNT(plan));
    if (!r2_may_clear_locked()) str_set(err, "Couldn't read your Cloudflare account's space yet: try again soon");
    else if (folder < 0) str_set(err, "Couldn't read how full the bucket is: try again");
    else if (clear < 0)
        str_set(err, "The clip is bigger than the free space on your Cloudflare");
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!err[0]) r2_upload_class_ok(t.conf, err, sizeof err);
    if (!err[0] && clear > 0) {
        if (!r2_remove_planned(t.conf, plan, clear)) str_set(err, "Couldn't make room in the bucket: try again");
        else if (!r2_fits(r2_bucket_bytes(t.conf), incoming, cap))
            str_set(err, "The bucket is still too full: try again");
    }
    if (reuse >= 0) str_set(key, t.key);
    else r2_new_key(key);

    // The preview page's picture; without one the link is the file itself. A kept link's goes after its clip.
    i32 page_w = 0, page_h = 0;
    i64 extra = 0;
    char marks[sizeof(R2Share::marks)] = "";
    char *pic = 0;
    i64 pic_len = 0;
    char thumb_key[R2_KEY_MAX];
    r2_thumb_key(key, thumb_key);
    if (!err[0] && with_page) {
        Path jpg = t.file;
        wcscat_s(jpg.s, MAX_PATH, L".jpg");
        if (r2_make_thumb(t.file, jpg, &page_w, &page_h)) pic = read_file(jpg.s, &pic_len);
        r2_probe_marks(t.file, marks, sizeof marks);
        DeleteFileW(jpg.s);
        if (!pic) page_w = page_h = 0;
        else if (t.keep) extra = pic_len + 4096;
        else if (!r2_put_bytes(t.conf, thumb_key, pic, pic_len, "image/jpeg")) page_w = page_h = 0;
        else extra = pic_len + 4096;
        if (t.keep && !page_w) str_set(err, "Couldn't make the link's picture");
        else if (!page_w) log_line("r2: no preview page for %s: its picture couldn't be made", key);
    }
    // The link goes out once its file, the card's small copy and the page are up: a card fetched before is cached
    // broken
    i64 up_us = now_us();
    // A session goes to editors: its file downloads when opened, named as the share is.
    bool session = path_is_session(w.src.s);
    if (!err[0]) r2_put_file(t.conf, key, t.file, job, err, sizeof err, 0, social_bytes, session ? w.title : "");
    bool file_up = !err[0];
    if (t.keep && file_up && page_w && !r2_put_bytes(t.conf, thumb_key, pic, pic_len, "image/jpeg"))
        log_line("r2: %s keeps its old picture: the new one didn't upload", key);
    free(pic);
    // What cards play: the small copy beside the file, the file itself, or (-1) nothing and the picture.
    i8 social = t.social_h > 0 ? -1 : (i8)t.social_h;
    if (!err[0] && page_w && social_bytes && !r2_cancelled(job)) {
        char social_key[R2_KEY_MAX], why[256] = "";
        r2_social_key(key, social_key);
        if (r2_put_file(t.conf, social_key, t.social, job, why, sizeof why, bytes)) {
            social = 1;
            extra += social_bytes;
        } else if (t.keep) { // the link stays, its cards show the picture
            log_line("r2: the small copy of %s didn't go up (%s): cards show the picture", key, why);
        } else if (!r2_cancelled(job)) { // a card without it would be cached as it is: no link instead
            log_line("r2: the small copy of %s didn't go up (%s): no link", key, why);
            r2_delete_share(t.conf, key, true, false);
            snprintf(err, sizeof err, "The card's copy didn't upload: %s", why[0] ? why : "try again");
        }
    }
    if (t.keep && !err[0] && before.social == 1 && social != 1) { // the old cut's small copy would play on cards
        char social_key[R2_KEY_MAX];
        r2_social_key(key, social_key);
        r2_delete_object(t.conf, social_key);
    }
    if (!err[0] && r2_cancelled(job) && !t.keep) { // in the bucket, but cancelled: it goes again, with what's beside it
        r2_delete_share(t.conf, key, page_w > 0, social == 1);
        str_set(err, "Cancelled");
    }
    if (!err[0] && before.paused) {
        char mark[R2_KEY_MAX];
        r2_paused_key(key, mark);
        if (!r2_delete_object(t.conf, mark)) str_set(err, "Couldn't let the link play again");
    }
    DeleteFileW(t.file.s);
    if (t.social.s[0]) DeleteFileW(t.social.s);
    if (err[0]) {
        if (!file_up && page_w && !t.keep) r2_delete_object(t.conf, thumb_key); // the picture went first
        r2_job_end(job, false, "", err);
        return;
    }

    char url[512];
    AcquireSRWLockExclusive(&g_r2.lock);
    if (strcmp(t.replace, key)) r2_replace_locked(t.replace);
    i32 at = r2_find_locked(key);
    if (at < 0) {
        if (!r2_room_locked()) { // filled up since the job began (r2_list_full)
            ReleaseSRWLockExclusive(&g_r2.lock);
            r2_delete_share(t.conf, key, page_w > 0, social == 1);
            r2_job_end(job, false, "", R2_LIST_FULL);
            return;
        }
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
    s.removed = s.lost = s.coming = false;
    s.edited = g_r2.work[t.slot].edited;
    s.update_tries = 0, s.update_next_us = 0;
    if (before.bring == 2) s.pause_us = now_us(); // as a resume by hand (r2_run_move)
    s.paused = s.bring = 0;
    s.host = HOST_R2;
    s.bytes = bytes + extra;
    s.uploaded_us = now_us();
    s.lib_key = g_r2.work[t.slot].lib_key; // as known now (r2_source_known)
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
    if (!t.keep || t.hours >= 0) s.expires_us = r2_expiry(s.uploaded_us, t.hours);
    str_set(s.marks, marks);
    R2Share page = s;
    if (page_w) {
        char page_key[R2_KEY_MAX];
        r2_page_key(key, page_key);
        r2_make_url(t.conf.public_url, page_key, s.version, s.url, sizeof s.url);
    } else r2_make_url(t.conf.public_url, key, s.version, s.url, sizeof s.url);
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (page_w && t.keep && !r2_put_page(t.conf, page, false)) { // the link plays the new clip on its old page
        AcquireSRWLockExclusive(&g_r2.lock);
        at = r2_find_locked(key);
        if (at >= 0) {
            g_r2.shares[at] = before;
            g_r2.shares[at].edited = true;
            g_r2.shares[at].paused = g_r2.shares[at].bring = 0; // its pause's mark is gone
            r2_save_locked();
        }
        ReleaseSRWLockExclusive(&g_r2.lock);
        r2_job_end(job, false, "", "The link's page didn't upload: try again");
        return;
    }
    if (page_w && !t.keep && !r2_put_page(t.conf, page, false)) { // no page, no link: a card would be cached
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
    r2_coming_note(key, false); // a link cut off before its clip went up has it now
    r2_upload_log(job, key, bytes + social_bytes, up_us);
    if (!r2_job_end(job, true, url, "", key)) {
        if (!t.keep) r2_undo(t.conf, key, "");
        return;
    }
    if (n > 0) r2_remove_planned(t.conf, plan, n);
}

// What the Worker noted of Discord's fetches of the links whose time came (R2_DISCORD_AFTER_S past the upload's
// end), each fetch a log line with its time from the upload's end, then the notes are deleted. A file Discord
// found missing, or a page that didn't answer 200, means the card failed; no note means Discord didn't ask in the
// Worker's WATCH (the link wasn't sent there, or it asked before the clip was in the bucket).
static const i64 R2_DISCORD_AFTER_S = 11 * 60;
static void r2_run_discord(const R2Task &t)
{
    static const char *const names[] = {"page", "clip", "social", "thumb"};
    for (;;) {
        char key[R2_KEY_MAX];
        i64 out_us = 0, end_us = 0;
        AcquireSRWLockExclusive(&g_r2.lock);
        bool have = g_r2.discord_count && now_us() >= g_r2.discord[0].end_us + R2_DISCORD_AFTER_S * 1000000;
        if (have) {
            str_set(key, g_r2.discord[0].key);
            out_us = g_r2.discord[0].out_us;
            end_us = g_r2.discord[0].end_us;
            memmove(&g_r2.discord[0], &g_r2.discord[1], sizeof g_r2.discord[0] * (COUNT(g_r2.discord) - 1));
            g_r2.discord_count--;
        }
        ReleaseSRWLockExclusive(&g_r2.lock);
        if (!have) return;
        char dir[R2_KEY_MAX];
        r2_page_key(key, dir);
        i32 seen = 0, failed = 0;
        for (const char *name : names) {
            char k[R2_KEY_MAX + 32], resp[1024];
            snprintf(k, sizeof k, "%s/discord-%s.txt", dir, name);
            if (r2_send(t.conf, "GET", k, "", R2Body{}, 0, resp, sizeof resp) != 200) continue;
            for (char *line = resp; *line;) {
                char *next = strchr(line, '\n');
                if (next) *next++ = 0;
                long long ms = 0;
                char what[64] = "";
                if (sscanf(line, "%lld %63[^\r]", &ms, what) == 2) {
                    seen++;
                    bool bad = !strcmp(what, "missing") || (!strcmp(name, "page") && strcmp(what, "200"));
                    failed += bad;
                    log_line("r2: %s: Discord asked for its %s %+.1f s from the upload's end (the link went out at "
                             "%+.1f s): %s", dir, name, (f64)(ms * 1000 - end_us) / 1e6,
                             (f64)(out_us - end_us) / 1e6, what);
                }
                line = next ? next : line + strlen(line);
            }
            r2_delete_object(t.conf, k);
        }
        if (!seen) log_line("r2: %s: no fetch by Discord noted", dir);
        else log_line("r2: %s: Discord's card %s", dir, failed ? "failed: a file wasn't there yet" : "loaded");
    }
}

// An upload: the bucket's lock first (R2_LOCK_KEY), so no other Rekodr counts the same room, then the upload.
// Part 1 of a link whose small copy is made before the clip (R2Task.part): room for both, then the small copy, its
// picture and the page, which plays the small copy until the clip is there (R2Share.coming). The link goes out
// (r2_job_early) and the job goes on, uploading, until part 2 (r2_upload_rest) puts the clip in.
static void r2_upload_first(const R2Task &t)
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
    if (r2_cancelled_before(job, t.social)) return;
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    i64 social_bytes = GetFileAttributesExW(t.social.s, GetFileExInfoStandard, &fa)
                           ? ((i64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow : 0;
    char key[R2_KEY_MAX], err[256] = "";
    i32 plan[R2_MAX_SHARES];

    // Room for the clip to come too, as r2_upload_held makes it, in a bucket that isn't on Infrequent Access
    r2_abort_stale(t.conf, now_us());
    i64 folder = r2_bucket_bytes(t.conf);
    i64 incoming = t.coming + social_bytes + R2_PAGE_ROOM;
    AcquireSRWLockExclusive(&g_r2.lock);
    r2_load_locked();
    i64 cap = r2_cap_locked();
    i32 clear = folder < 0 ? 0 : r2_plan_cleanup(g_r2.shares, g_r2.count, cap, incoming + r2_untracked_locked(folder),
                                                -1, plan, COUNT(plan));
    if (!r2_may_clear_locked()) str_set(err, "Couldn't read your Cloudflare account's space yet: try again soon");
    else if (folder < 0) str_set(err, "Couldn't read how full the bucket is: try again");
    else if (clear < 0) str_set(err, "The clip is bigger than the free space on your Cloudflare");
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (!err[0]) r2_upload_class_ok(t.conf, err, sizeof err);
    if (!err[0] && clear > 0) {
        if (!r2_remove_planned(t.conf, plan, clear)) str_set(err, "Couldn't make room in the bucket: try again");
        else if (!r2_fits(r2_bucket_bytes(t.conf), incoming, cap))
            str_set(err, "The bucket is still too full: try again");
    }
    r2_new_key(key);

    // The picture, from the small copy until the clip's replaces it
    i32 page_w = 0, page_h = 0;
    char *pic = 0;
    i64 pic_len = 0;
    char thumb_key[R2_KEY_MAX], social_key[R2_KEY_MAX], marks[sizeof(R2Share::marks)] = "";
    r2_thumb_key(key, thumb_key);
    r2_social_key(key, social_key);
    bool pic_up = false;
    if (!err[0]) {
        Path jpg = t.social;
        wcscat_s(jpg.s, MAX_PATH, L".jpg");
        if (r2_make_thumb(t.social, jpg, &page_w, &page_h)) pic = read_file(jpg.s, &pic_len);
        DeleteFileW(jpg.s);
        r2_probe_marks(t.social, marks, sizeof marks);
        pic_up = pic && r2_put_bytes(t.conf, thumb_key, pic, pic_len, "image/jpeg");
        if (!pic_up) str_set(err, "Couldn't make the link's picture");
    }
    free(pic);
    i64 up_us = now_us();
    if (!err[0]) r2_put_file(t.conf, social_key, t.social, job, err, sizeof err, 0, t.coming);
    DeleteFileW(t.social.s);
    if (!err[0] && r2_cancelled(job)) str_set(err, "Cancelled");
    if (err[0]) {
        if (pic_up) r2_delete_share(t.conf, key, true, true);
        r2_job_end(job, false, "", err);
        return;
    }

    char url[512];
    AcquireSRWLockExclusive(&g_r2.lock);
    if (!r2_room_locked()) { // filled up since the job began (r2_list_full)
        ReleaseSRWLockExclusive(&g_r2.lock);
        r2_delete_share(t.conf, key, true, true);
        r2_job_end(job, false, "", R2_LIST_FULL);
        return;
    }
    i32 at = g_r2.count++;
    R2Share &s = g_r2.shares[at];
    s = {};
    str_set(s.key, key);
    s.version = 1;
    s.host = HOST_R2;
    s.bytes = social_bytes + pic_len + 4096;
    s.uploaded_us = now_us();
    s.lib_key = g_r2.work[t.slot].lib_key; // as known now (r2_source_known)
    s.edited = g_r2.work[t.slot].edited;
    str_set(s.title, g_r2.work[t.slot].title);
    str_set(s.game, g_r2.work[t.slot].game);
    wide_to_utf8(g_r2.work[t.slot].src.s, s.path, sizeof s.path);
    s.page_w = s.social_w = page_w;
    s.page_h = s.social_h = page_h;
    s.social = 1;
    s.seconds = t.seconds;
    s.preview = t.preview;
    s.expires_us = r2_expiry(s.uploaded_us, t.hours);
    str_set(s.marks, marks);
    s.coming = true;
    char page_key[R2_KEY_MAX];
    r2_page_key(key, page_key);
    r2_make_url(t.conf.public_url, page_key, s.version, s.url, sizeof s.url);
    str_set(url, s.url);
    R2Share page = s;
    r2_save_locked();
    str_set(g_r2.work[t.slot].key, key);
    g_r2.work[t.slot].out_us = now_us();
    ReleaseSRWLockExclusive(&g_r2.lock);
    r2_coming_note(key, true); // until part 2 ends; a start that finds it listed finishes the link or removes it
    if (!r2_put_page(t.conf, page, false)) { // no page, no link: a card would be cached
        r2_undo(t.conf, key, "");
        r2_coming_note(key, false);
        r2_job_end(job, false, "", "The link's page didn't upload: try again");
        return;
    }
    if (r2_cancelled(job)) {
        r2_undo(t.conf, key, "");
        r2_coming_note(key, false);
        r2_job_end(job, false, "", "Cancelled");
        return;
    }
    log_line("r2: job %u: the small copy (%lld bytes) and the page are up in %.1f s: the link goes out, the clip "
             "still to come", job, social_bytes, (f64)(now_us() - up_us) / 1e6);
    r2_job_early(job, url);
}

// Part 2 (R2Task.part): the clip into the link part 1 made, its picture and the page's markers from it, and the
// page then plays it. Cancelled, the link goes; when the clip doesn't go up, the link stays on the small copy and its
// page says the clip didn't finish uploading (R2Share.lost). Stopped as Rekodr quits, the clip is still coming: the
// link stays listed as one to finish, which the next start does (tl_coming_poll).
static void r2_upload_rest(const R2Task &t)
{
    char key[R2_KEY_MAX], title[256];
    Path src;
    AcquireSRWLockShared(&g_r2.lock);
    u32 job = g_r2.jobs[t.slot].id;
    bool on = g_r2.jobs[t.slot].state == R2_UPLOADING;
    str_set(key, g_r2.work[t.slot].key);
    str_set(title, g_r2.work[t.slot].title);
    src = g_r2.work[t.slot].src;
    i64 out_us = g_r2.work[t.slot].out_us;
    bool there = r2_find_locked(key) >= 0;
    ReleaseSRWLockShared(&g_r2.lock);
    struct Ended { // however part 2 ends but by a quit, the link isn't one still to finish (r2_coming_note)
        const char *key;
        bool        quit;
        ~Ended() { if (!quit) r2_coming_note(key, false); }
    } ended = {key, false};
    if (!on) { // part 1 failed: the job has ended
        if (t.file.s[0]) DeleteFileW(t.file.s);
        return;
    }
    char err[256] = "";
    if (!there) str_set(err, "The link was deleted");
    else if (!t.file.s[0]) str_set(err, t.error[0] ? t.error : "Couldn't make the copy");
    else if (r2_cancelled(job)) str_set(err, "Cancelled");
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    i64 bytes = !err[0] && GetFileAttributesExW(t.file.s, GetFileExInfoStandard, &fa)
                    ? ((i64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow : 0;
    i64 up_us = now_us();
    if (!err[0])
        r2_put_file(t.conf, key, t.file, job, err, sizeof err, bytes, 0, path_is_session(src.s) ? title : "");
    i32 page_w = 0, page_h = 0;
    char marks[sizeof(R2Share::marks)] = "";
    i64 pic_len = 0;
    if (!err[0]) { // the clip's own picture, sharper than the small copy's
        Path jpg = t.file;
        wcscat_s(jpg.s, MAX_PATH, L".jpg");
        char *pic = r2_make_thumb(t.file, jpg, &page_w, &page_h) ? read_file(jpg.s, &pic_len) : 0;
        DeleteFileW(jpg.s);
        char thumb_key[R2_KEY_MAX];
        r2_thumb_key(key, thumb_key);
        if (!pic || !r2_put_bytes(t.conf, thumb_key, pic, pic_len, "image/jpeg")) page_w = page_h = pic_len = 0;
        free(pic);
        r2_probe_marks(t.file, marks, sizeof marks);
    }
    if (t.file.s[0]) DeleteFileW(t.file.s);
    if (r2_cancelled(job)) str_set(err, "Cancelled"); // by the player, a quit right after it too
    else if (err[0] && g_r2.stop) {
        AcquireSRWLockShared(&g_r2.lock);
        i32 at = r2_find_locked(key);
        ended.quit = at >= 0 && r2_in_bucket(g_r2.shares[at]) && !g_r2.shares[at].deleting;
        ReleaseSRWLockShared(&g_r2.lock);
        if (ended.quit) log_line("r2: job %u: the clip was still uploading: the next start finishes the link", job);
        r2_job_end(job, false, "", "Stopped");
        return;
    }
    if (err[0] && there && strcmp(err, "Cancelled")) {
        log_line("r2: job %u: the clip didn't go up (%s): the link stays on the small copy", job, err);
        R2Share kept = {};
        AcquireSRWLockExclusive(&g_r2.lock);
        i32 at = r2_find_locked(key);
        if (at >= 0) {
            g_r2.shares[at].coming = false;
            g_r2.shares[at].lost = true;
            kept = g_r2.shares[at];
            r2_save_locked();
        }
        ReleaseSRWLockExclusive(&g_r2.lock);
        if (at >= 0 && !r2_put_page(t.conf, kept, kept.paused != 0))
            log_line("r2: job %u: the page still says the clip is coming", job);
        r2_job_end(job, false, "", "The full clip didn't upload: the link plays the smaller copy");
        return;
    }
    if (err[0]) {
        if (there) r2_undo(t.conf, key, "");
        r2_job_end(job, false, "", err);
        return;
    }

    char url[512] = "";
    R2Share page = {};
    AcquireSRWLockExclusive(&g_r2.lock);
    i32 at = r2_find_locked(key);
    if (at >= 0) {
        R2Share &s = g_r2.shares[at];
        s.bytes += bytes + pic_len;
        if (page_w) s.page_w = page_w, s.page_h = page_h;
        str_set(s.marks, marks);
        str_set(s.title, g_r2.work[t.slot].title); // as named now (r2_retitle, r2_source_known)
        wide_to_utf8(g_r2.work[t.slot].src.s, s.path, sizeof s.path);
        s.coming = false;
        str_set(url, s.url);
        page = s;
        r2_save_locked();
    }
    ReleaseSRWLockExclusive(&g_r2.lock);
    if (at < 0) {
        r2_job_end(job, false, "", "The link was deleted");
        return;
    }
    bool paged = false;
    for (i32 i = 0; i < 3 && !paged; i++) paged = r2_put_page(t.conf, page, false);
    if (!paged) log_line("r2: job %u: the page didn't take the clip: it plays the small copy", job);
    ended.quit = !paged && g_r2.stop; // the next start puts the page right
    log_line("r2: job %u: the clip (%lld bytes) is up in %.1f s, %.1f s after its link went out", job, bytes,
             (f64)(now_us() - up_us) / 1e6, (f64)(now_us() - out_us) / 1e6);
    r2_upload_log(job, key, bytes, up_us, out_us);
    if (!r2_job_end(job, true, url, "", key)) r2_undo(t.conf, key, "");
}

static void r2_run_upload(const R2Task &t)
{
    AcquireSRWLockShared(&g_r2.lock);
    u32 job = g_r2.jobs[t.slot].id;
    ReleaseSRWLockShared(&g_r2.lock);
    static R2Lock l;
    l = {};
    char no[256];
    if (!r2_lock_take(t.conf, &l, job, no, sizeof no)) {
        DeleteFileW(t.file.s);
        if (t.social.s[0]) DeleteFileW(t.social.s);
        r2_job_end(job, false, "", no);
        return;
    }
    g_r2_held = &l;
    if (t.part == 1) r2_upload_first(t);
    else if (t.part == 2) r2_upload_rest(t);
    else r2_upload_held(t);
    g_r2_held = 0;
    r2_lock_release(t.conf, &l);
}

// Expired links go from the bucket. Then the oldest links go until the bucket, at its real size, fits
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
    if (n < 0) log_line("r2: files the history doesn't know of alone are over the space: nothing removed");
    else if (n > 0) r2_remove_planned(t.conf, plan, n);
}
