// Sounds: an event's sound played when it happens, and any sound played for Options' Play. Each event has Rekodr's
// own sound, an .mp3 in the exe (rekodr.rc, named <EVENT>). With Custom sound effects on (Config.custom_sounds), an
// event with an uploaded sound plays that instead: a .wav, .mp3 or .ogg of at most SOUND_OWN_MAX_BYTES and
// SOUND_OWN_MAX_S seconds, copied into <local_dir>\sounds\<event key>. FFmpeg decodes each into a .wav in memory,
// its samples scaled to the event's volume times All sounds (Windows' own volume is never touched), which PlaySound
// plays on its own thread, so a new sound cuts off the one before.

static const i64 SOUND_OWN_MAX_BYTES = 2 * 1024 * 1024;
static const i32 SOUND_OWN_MAX_S = 5;
static const i32 SOUND_RATE = 48000; // the decoded .wav: 16-bit stereo at this rate

// The uploaded sound event e plays: "" when it plays Rekodr's (Custom sound effects off, or none uploaded)
static Path sound_own_for(const Config &c, SoundEvent e) { return c.custom_sounds ? c.sounds[e].own : Path{}; }

// What event e's sound is played at: its volume times All sounds, 0-1
static f32 sound_gain(const Config &c, SoundEvent e)
{
    auto part = [](i32 v) { return (v < 0 ? 0 : v > 100 ? 100 : v) / 100.f; };
    return part(c.sounds[e].volume) * part(c.sound_volume);
}

// A .wav from sound_decode (16-bit samples after its 44-byte head) played at `gain` (0-1)
static void sound_scale(u8 *wav, u32 len, f32 gain)
{
    if (gain >= 1 || len <= 44) return;
    i16 *s = (i16 *)(wav + 44);
    for (u32 i = 0, n = (len - 44) / 2; i < n; i++) s[i] = (i16)lrintf(s[i] * gain);
}

// Rekodr's .mp3 for event e, in the exe (resource "CLIP_SAVED"); 0 when it isn't there
static const u8 *sound_res(SoundEvent e, u32 *len)
{
    wchar_t name[64];
    swprintf(name, COUNT(name), L"%hs", SOUND_EVENTS[e].key);
    for (wchar_t *p = name; *p; p++) *p = towupper(*p);
    HRSRC res = FindResourceW(0, name, MAKEINTRESOURCEW(10)); // RT_RCDATA
    HGLOBAL mem = res ? LoadResource(0, res) : 0;
    *len = res ? SizeofResource(0, res) : 0;
    return mem ? (const u8 *)LockResource(mem) : 0;
}

struct SoundMem {
    const u8 *b;
    i64 n, at;
};

static int sound_mem_read(void *o, u8 *buf, int size)
{
    SoundMem *m = (SoundMem *)o;
    i64 left = m->n - m->at;
    if (left <= 0) return AVERROR_EOF;
    i32 n = (i32)(left < size ? left : size);
    memcpy(buf, m->b + m->at, n);
    m->at += n;
    return n;
}

static i64 sound_mem_seek(void *o, i64 off, int whence)
{
    SoundMem *m = (SoundMem *)o;
    if (whence & AVSEEK_SIZE) return m->n;
    i64 at = (whence & 3) == SEEK_CUR ? m->at + off : (whence & 3) == SEEK_END ? m->n + off : off;
    if (at < 0 || at > m->n) return -1;
    return m->at = at;
}

// A sound file (a .wav, .mp3, .ogg, whole in memory) as a 16-bit stereo .wav at SOUND_RATE, for free(); *len is its
// length and *secs the sound's, counted up to a second past SOUND_OWN_MAX_S (where decoding stops). 0 when FFmpeg
// finds no sound in it.
static u8 *sound_decode(const u8 *b, u32 n, u32 *len, f64 *secs)
{
    *len = 0;
    *secs = 0;
    SoundMem mem = {b, n, 0};
    const i32 io_size = 4096;
    u8 *io_buf = (u8 *)av_malloc(io_size);
    AVIOContext *io = io_buf ? avio_alloc_context(io_buf, io_size, 0, &mem, sound_mem_read, 0, sound_mem_seek) : 0;
    AVFormatContext *f = io ? avformat_alloc_context() : 0;
    AVCodecContext *dec = 0;
    SwrContext *swr = 0;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    const i64 most = (i64)(SOUND_OWN_MAX_S + 1) * SOUND_RATE; // stereo frames
    u8 *wav = (u8 *)malloc(44 + (size_t)most * 4);
    i64 got = 0;
    i32 as = -1;
    bool ok = false;
    if (f) {
        f->pb = io;
        f->flags |= AVFMT_FLAG_CUSTOM_IO;
        if (avformat_open_input(&f, 0, 0, 0) < 0) f = 0; // freed by the failed open
    }
    const AVCodec *c = 0;
    if (f && wav && pkt && fr && avformat_find_stream_info(f, 0) >= 0 &&
        (as = av_find_best_stream(f, AVMEDIA_TYPE_AUDIO, -1, -1, 0, 0)) >= 0 &&
        (c = avcodec_find_decoder(f->streams[as]->codecpar->codec_id)) && (dec = avcodec_alloc_context3(c)) &&
        avcodec_parameters_to_context(dec, f->streams[as]->codecpar) >= 0) {
        dec->thread_count = 1;
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        ok = avcodec_open2(dec, c, 0) >= 0 &&
             swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_S16, SOUND_RATE, &dec->ch_layout, dec->sample_fmt,
                                 dec->sample_rate, 0, 0) >= 0 &&
             swr_init(swr) >= 0;
    }
    // Frames out of the decoder through swr into the .wav's data, until the file ends or `most` is reached
    auto drain = [&]() {
        while (got < most && avcodec_receive_frame(dec, fr) >= 0) {
            u8 *out = wav + 44 + got * 4;
            i32 k = swr_convert(swr, &out, (i32)(most - got), (const u8 **)fr->extended_data, fr->nb_samples);
            if (k > 0) got += k;
            av_frame_unref(fr);
        }
    };
    while (ok && got < most && av_read_frame(f, pkt) >= 0) {
        if (pkt->stream_index == as && avcodec_send_packet(dec, pkt) >= 0) drain();
        av_packet_unref(pkt);
    }
    if (ok && got < most) {
        avcodec_send_packet(dec, 0);
        drain();
        u8 *out = wav + 44 + got * 4;
        i32 k = swr_convert(swr, &out, (i32)(most - got), 0, 0);
        if (k > 0) got += k;
    }
    swr_free(&swr);
    avcodec_free_context(&dec);
    av_frame_free(&fr);
    av_packet_free(&pkt);
    if (f) avformat_close_input(&f);
    if (io) av_freep(&io->buffer);
    else av_free(io_buf);
    avio_context_free(&io);
    if (!ok || got <= 0) {
        free(wav);
        return 0;
    }
    u32 data = (u32)(got * 4), v;
    memcpy(wav, "RIFF", 4), v = 36 + data, memcpy(wav + 4, &v, 4), memcpy(wav + 8, "WAVEfmt ", 8);
    v = 16, memcpy(wav + 16, &v, 4);
    u16 fmt[2] = {1, 2}; // PCM, stereo
    memcpy(wav + 20, fmt, 4);
    v = SOUND_RATE, memcpy(wav + 24, &v, 4), v = SOUND_RATE * 4, memcpy(wav + 28, &v, 4);
    fmt[0] = 4, fmt[1] = 16; // block align, bits
    memcpy(wav + 32, fmt, 4), memcpy(wav + 36, "data", 4), memcpy(wav + 40, &data, 4);
    *len = 44 + data;
    *secs = (f64)got / SOUND_RATE;
    return wav;
}

// An own sound's file read and decoded (sound_decode), for free(). 0 with a one-line reason in `why` when it isn't a
// .wav, .mp3 or .ogg, is too big or has no sound FFmpeg can read.
static u8 *sound_own_load(const Path &own, u32 *len, f64 *secs, char *why, size_t why_size)
{
    const wchar_t *ext = wcsrchr(own.s, L'.');
    if (!ext || (_wcsicmp(ext, L".wav") && _wcsicmp(ext, L".mp3") && _wcsicmp(ext, L".ogg"))) {
        snprintf(why, why_size, "Only .wav, .mp3 or .ogg");
        return 0;
    }
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(own.s, GetFileExInfoStandard, &a)) {
        snprintf(why, why_size, "Can't be read");
        return 0;
    }
    if (a.nFileSizeHigh || a.nFileSizeLow > SOUND_OWN_MAX_BYTES) {
        snprintf(why, why_size, "Too big: up to %d MB", (i32)(SOUND_OWN_MAX_BYTES >> 20));
        return 0;
    }
    i64 n = 0;
    char *b = read_file(own.s, &n);
    if (!b) {
        snprintf(why, why_size, "Can't be read");
        return 0;
    }
    u8 *wav = sound_decode((const u8 *)b, (u32)n, len, secs);
    free(b);
    if (!wav) snprintf(why, why_size, "No sound Rekodr can play in it");
    return wav;
}

// Whether a file can be an own sound: a .wav, .mp3 or .ogg of at most SOUND_OWN_MAX_BYTES and SOUND_OWN_MAX_S
// seconds. The reason in `why` when not.
static bool sound_own_check(const Path &file, char *why, size_t why_size)
{
    u32 len;
    f64 secs;
    u8 *b = sound_own_load(file, &len, &secs, why, why_size);
    if (!b) return false;
    free(b);
    if (secs > SOUND_OWN_MAX_S + 0.05) {
        snprintf(why, why_size, "Too long: up to %d s", SOUND_OWN_MAX_S);
        return false;
    }
    return true;
}

// Where event e's uploaded sound is kept: <local_dir>\sounds\<event>
static Path sound_own_dir(SoundEvent e)
{
    wchar_t name[32];
    swprintf(name, COUNT(name), L"%hs", SOUND_EVENTS[e].key);
    return path_join(path_join(g_app.paths.local_dir, L"sounds"), name);
}

// Whether `file` lies in event e's folder, however either is written: the folder it is in and that one are the same
// on the disk. False when that can't be told, and when the folder, or `sounds`, is a link to another place.
static bool sound_own_is_ours(const Path &file, SoundEvent e)
{
    Path dir = sound_own_dir(e), in = file;
    const Path links[] = {path_join(g_app.paths.local_dir, L"sounds"), dir};
    for (const Path &p : links) {
        DWORD a = GetFileAttributesW(p.s);
        if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    }
    for (wchar_t *p = in.s; *p; p++)
        if (*p == L'/') *p = L'\\';
    wchar_t *slash = wcsrchr(in.s, L'\\');
    if (!slash) return false;
    *slash = 0;
    FILE_ID_INFO id[2] = {};
    const Path *both[] = {&in, &dir};
    for (i32 i = 0; i < 2; i++) {
        HANDLE h = CreateFileW(both[i]->s, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS, 0);
        if (h == INVALID_HANDLE_VALUE) return false;
        bool ok = GetFileInformationByHandleEx(h, FileIdInfo, &id[i], sizeof id[i]) != 0;
        CloseHandle(h);
        if (!ok) return false;
    }
    return id[0].VolumeSerialNumber == id[1].VolumeSerialNumber &&
           !memcmp(&id[0].FileId, &id[1].FileId, sizeof id[0].FileId);
}

// Deletes event e's uploaded sound, only Rekodr's copy of it: the settings can name the player's own file instead,
// and that one stays.
static void sound_own_delete(const Path &own, SoundEvent e)
{
    if (!own.s[0] || !sound_own_is_ours(own, e)) return;
    SetFileAttributesW(own.s, FILE_ATTRIBUTE_NORMAL);
    DeleteFileW(own.s);
}

// Copies an own sound into event e's folder, its name kept, and then deletes the one there before. The copy into *out;
// false when it couldn't be copied, with the one before still there. The copy itself picked again stays as it is.
static bool sound_own_copy(const Path &file, SoundEvent e, Path *out)
{
    Path dir = sound_own_dir(e), part = path_join(dir, L"upload.part");
    SHCreateDirectoryExW(0, dir.s, 0);
    if (!sound_own_is_ours(part, e)) { // not there, or a link to a folder that may be the player's
        SetLastError(ERROR_CANT_ACCESS_FILE);
        return false;
    }
    // Its name as its folder lists it: `file` may be written another way (a short name, a dot at the end)
    WIN32_FIND_DATAW fd, real;
    HANDLE h = FindFirstFileW(file.s, &real);
    if (h == INVALID_HANDLE_VALUE) return false;
    FindClose(h);
    const wchar_t *name = real.cFileName;
    *out = path_join(dir, name);
    if (!sound_own_is_ours(file, e)) {
        bool ok = CopyFileW(file.s, part.s, FALSE) != 0;
        DWORD err = GetLastError();
        SetFileAttributesW(part.s, FILE_ATTRIBUTE_NORMAL); // the copy has the file's: read-only couldn't be replaced
        if (ok) {
            if (path_exists(out->s)) SetFileAttributesW(out->s, FILE_ATTRIBUTE_NORMAL);
            ok = replace_file(part.s, out->s);
            err = GetLastError();
        }
        if (!ok) {
            DeleteFileW(part.s);
            SetLastError(err);
            return false;
        }
    }
    h = FindFirstFileW(path_join(dir, L"*").s, &fd);
    if (h == INVALID_HANDLE_VALUE) return true;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && _wcsicmp(fd.cFileName, name))
            sound_own_delete(path_join(dir, fd.cFileName), e);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return true;
}

// The sound playing (PlaySound reads it from memory as it plays), replaced under the lock: events come from more
// than one thread.
static SRWLOCK g_sound_lock = SRWLOCK_INIT;
static u8 *g_sound_playing;

// Whether a sound may be heard: in a test copy only one the user asked for just now (`user` and sound_by_user);
// the rest are logged instead
static bool sound_heard(const char *what, bool user = false)
{
    if (!is_test_copy() || (user && sound_by_user())) return true;
    log_line("sounds: test copy, not played: %s", what);
    return false;
}

// Plays event e's sound: `own` (an uploaded file), or Rekodr's when `own` is empty or can't be played. `wait`
// returns once it has played. `user`: the user asked to hear it (Options). False when nothing played: neither could
// be, or a test copy didn't let it (sound_heard).
static bool sound_play(SoundEvent e, const Path &own, bool wait = false, bool user = false)
{
    u8 *wav = 0;
    u32 len = 0;
    f64 secs;
    char what[300];
    if (own.s[0]) {
        snprintf(what, sizeof what, "own sound %ls", own.s);
        if (!sound_heard(what, user)) return false;
        char why[96];
        wav = sound_own_load(own, &len, &secs, why, sizeof why);
        if (!wav) log_line("sounds: own sound not played, Rekodr's instead: %s", why);
    }
    if (!wav) {
        u32 n;
        const u8 *mp3 = sound_res(e, &n);
        if (!mp3) return false;
        snprintf(what, sizeof what, "%s", SOUND_EVENTS[e].key);
        if (!own.s[0] && !sound_heard(what, user)) return false;
        wav = sound_decode(mp3, n, &len, &secs);
        if (!wav) log_line("sounds: %s not played: it doesn't decode", what);
    }
    if (!wav) return false;
    sound_scale(wav, len, sound_gain(g_app.config, e));
    AcquireSRWLockExclusive(&g_sound_lock);
    PlaySoundW(0, 0, 0); // stops the one playing before its memory goes
    free(g_sound_playing);
    g_sound_playing = wav;
    bool played = PlaySoundW((LPCWSTR)wav, 0, SND_MEMORY | SND_NODEFAULT | (wait ? SND_SYNC : SND_ASYNC)) != 0;
    ReleaseSRWLockExclusive(&g_sound_lock);
    return played;
}

// An event happened: its sound, when its switch is on. `wait` returns once it has played.
static void sound_event(SoundEvent e, bool wait = false)
{
    const Config &c = g_app.config;
    if (c.sounds[e].on) sound_play(e, sound_own_for(c, e), wait);
}
