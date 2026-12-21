// Audio: a WASAPI capture stream for each app playing sound (process loopback of its whole process tree), plus
// Windows' default input and any other inputs turned on in Options, each encoded to Opus in 10 s segments in the
// buffer. Also which game is being played (activity.tsv).
//
// Threads:
// - The watcher (one): every second it lists processes and the PIDs with an active audio session, starts a stream
//   for each app that isn't ignored and closes streams whose app went quiet for 30 s or exited. Every 2 s it works
//   out the game being played. It owns g_aw's workers and its own copy of the settings.
// - One worker per stream: WASAPI -> Opus (AudioEnc, FFmpeg's libraries). It owns its client and encoder; it only
//   shares its stop and finished flags with the watcher.
// Neither touches g_app: they post EV_AUDIO events, applied by audio_on_event on the main thread.
// While the PC is locked or another account is on screen (keep.cpp, away_mics) every stream ends, and new ones start
// after it.
//
// On disk:
//   <buffer>\audio\<yyyymmdd_hhmmss_mmm>_<exe>_<pid>\a_00000.mka ...  Opus in Matroska, 10 s segments
//                                                    list.csv        written by FFmpeg's segment muxer
//                                                    meta.json       {"kind","exe","path","device","pid","start_us"}
//                                                    w_00000.wave    its waveform, 10 minutes a file (wavefile.cpp)
//   <buffer>\activity.tsv   "<us>\t<exe>" each time the game being played changes (empty exe = the desktop)
//   <buffer>\focus.tsv      "<us>\t<exe>" each time the program in front changes, whatever it is (empty = none)
// Both only while recording is on (keep.cpp): turning it off writes an empty line to each, and nothing more until
// it is on again.
// start_us is the wall-clock time of the first sample, from WASAPI's QPC packet times; gaps are padded with silence
// and late audio is trimmed, so sample n of a stream is at start_us + n / 48000 s and lines up with the video.
// The waveform is measured as the audio is written, at the Waveform detail the stream started with: value n is the
// loudest sample from start_us + n * wave_ms. It's written a second at a time into the chunk being written, and a
// chunk's levels above go in when the next one starts.

#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <audioclientactivationparams.h>
#include <tlhelp32.h>

#define AUDIO_RATE        48000
#define AUDIO_FRAME_BYTES 8 // stereo f32

static const i64 AUDIO_LINGER_US = 30000000; // a stream closes once its app has been quiet this long
static const i64 AUDIO_GAP_US    = 20000;    // pad gaps longer than this with silence...
static const i64 AUDIO_LATE_US   = 40000;    // ...and trim audio arriving later than this, keeping the stream on time
static const i64 AUDIO_JUMP_US   = 5000000;  // a gap longer than this (a sleep, the clock catching up) ends the file
static const i64 AUDIO_BACK_US   = 1000000;  // ...and so does a packet this much before the end of what's written
static const i64 AUDIO_KEEP_MS   = 3000;     // Windows keeps this much of a stream's sound while a write waits for the drive
static const u64 AUDIO_END_MS    = 500;      // a stream that ends writes what waits from before its end for this long

enum AudioEventKind : u8 {
    AE_NONE,
    AE_STARTED, // b = stream id | kind << 32, text = "exe	path"
    AE_STOPPED, // b = stream id
    AE_HEARD,   // b = us, text = "exe	path": an app played sound (added to Config.apps as new if it isn't known)
    AE_GAME,    // text = "exe	path" of the game being played, empty on the desktop
    AE_WINDOW,  // b = the game window to record (an HWND), 0 = the monitor
    AE_FRONT,   // b = us, text = the display name of the app in front, empty for none or Rekodr itself (the
                // recorder's own: audio_front_on)
    AE_RESET,   // main lost or made again its link to the recorder: the streams it knew of are gone
};

// ---------------------------------------------------------------------------------------------------------------
// Helpers that only read their inputs (safe on any thread)

// An app's category: its own, else its folder rule's by `path` (where the process runs from), else new. Without a
// path, where the app was last heard from.
static AppCategory audio_category_at(const Config &c, const char *exe, const char *path)
{
    return app_category_in(c.apps, c.app_count, c.folders, c.folder_count, exe, path);
}

// Splits an event's "exe	path".
static void split_exe_path(const char *text, Str64 *exe, char *path, i32 cap)
{
    const char *tab = strchr(text, '	');
    i32 n = tab ? (i32)(tab - text) : (i32)strlen(text);
    if (n >= (i32)sizeof exe->s) n = (i32)sizeof exe->s - 1;
    memcpy(exe->s, text, n);
    exe->s[n] = 0;
    path[0] = 0;
    if (tab) snprintf(path, cap, "%s", tab + 1);
}

// A process's exe path in UTF-8; "" when it can't be opened (elevated, or gone).
static void proc_image_path(u32 pid, char *out, i32 cap)
{
    out[0] = 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return;
    wchar_t w[MAX_PATH];
    DWORD len = MAX_PATH;
    if (QueryFullProcessImageNameW(h, 0, w, &len)) wide_to_utf8(w, out, cap);
    CloseHandle(h);
}

// Exe paths of processes that played sound, so each is opened once rather than every tick.
struct SeenProc {
    u32   pid;
    Str64 exe;
    i64   heard_us; // last AE_HEARD posted for it while ignored
    char  path[MAX_PATH];
};
static SeenProc g_seen[32];
static i32 g_seen_next;

static SeenProc *seen_proc(u32 pid, const char *exe)
{
    for (i32 i = 0; i < COUNT(g_seen); i++)
        if (g_seen[i].pid == pid && str_eq(g_seen[i].exe.s, exe)) return &g_seen[i];
    SeenProc *s = &g_seen[g_seen_next];
    g_seen_next = (g_seen_next + 1) % COUNT(g_seen);
    *s = {};
    s->pid = pid;
    str_set(s->exe.s, exe);
    proc_image_path(pid, s->path, sizeof s->path);
    return s;
}

static AudioTrack audio_track(const Config &c, AudioKind kind, const char *exe, const char *path)
{
    if (kind == AUDIO_MIC) return TRACK_MIC;
    switch (audio_category_at(c, exe, path)) {
    case CAT_COMMUNICATION: return TRACK_COMMUNICATION;
    case CAT_GAME: return TRACK_GAME;
    default: return TRACK_APP;
    }
}

// The name given to an app in Options. A java has none that counts: one java runs many games (vanilla Minecraft and
// every modpack), so each run is named by what was found out about it (its description), never by the exe's name.
static const char *app_given_name(const AppInfo &a) { return is_java_exe(a.exe.s) ? "" : a.name.s; }

// "Overwatch" for overwatch.exe, unless the app has a name in the settings. A java is never shown by its exe's name:
// one not named yet is Minecraft when it is sorted as a game (the Java game players run most), else Java. A person
// in a Discord call through VoiceStreams goes by their username or user id (voicestreams_name).
static void audio_display_name(const Config &c, const char *exe, char *out, i32 cap)
{
    bool java_game = false, listed = false;
    for (i32 i = 0; i < c.app_count; i++) {
        // A name given in Options, else the exe's File description, else the games list's name, else the exe name
        const AppInfo &a = c.apps[i];
        if (strcmp(a.exe.s, exe)) continue;
        listed = true;
        const char *given = app_given_name(a);
        if (given[0] || a.desc.s[0]) {
            snprintf(out, cap, "%s", given[0] ? given : a.desc.s);
            return;
        }
        java_game = app_category(c, a) == CAT_GAME;
    }
    if (voicestreams_name(exe, out, cap)) return;
    if (is_java_exe(exe)) {
        snprintf(out, cap, "%s", java_game ? "Minecraft" : "Java");
        return;
    }
    // An exe that hasn't run since the settings were made (cs2.exe): the games list knows it by its file name
    GameInfo g;
    if (!listed && gamedb_by_exe(exe, "", "", "", &g) && g.name[0]) {
        snprintf(out, cap, "%s", g.name);
        return;
    }
    snprintf(out, cap, "%s", exe);
    size_t n = strlen(out);
    if (n > 4 && !strcmp(out + n - 4, ".exe")) out[n - 4] = 0;
    out[0] = (char)toupper((u8)out[0]);
}

// The performance counter in 100 ns units: the clock WASAPI stamps packets with.
static i64 qpc_100ns()
{
    LARGE_INTEGER count, freq;
    QueryPerformanceCounter(&count);
    QueryPerformanceFrequency(&freq);
    if (!freq.QuadPart) return 0;
    i64 secs = count.QuadPart / freq.QuadPart, rest = count.QuadPart % freq.QuadPart;
    return secs * 10000000 + rest * 10000000 / freq.QuadPart; // split so it can't overflow
}

static i64 qpc_to_wall_us(u64 qpc)
{
    i64 now = now_us(), q = qpc_100ns();
    return now - (q - (i64)qpc) / 10;
}

// The stream folder's name part for an exe: "discord" from discord.exe, anything odd as '_', at most 40 chars.
static void audio_file_safe(const char *exe, wchar_t *out, i32 cap)
{
    wchar_t w[MAX_PATH];
    utf8_to_wide(exe, w, COUNT(w));
    size_t n = wcslen(w);
    while (n >= 4 && !wcscmp(w + n - 4, L".exe")) w[n -= 4] = 0;
    i32 o = 0;
    for (size_t i = 0; i < n && o < 40 && o + 1 < cap; i++) {
        wchar_t c = w[i];
        out[o++] = (iswalnum(c) || c == L'-' || c == L'_') ? c : L'_';
    }
    out[o] = 0;
}

// How a stream's sound is stored: one libopus stream (128 kbit/s, 20 ms packets) cut into 10 s Matroska files by
// FFmpeg's segment muxer, which lists them in list.csv. The encoder starts with OPUS_LEAD samples of priming, and
// every file carries that as its codec delay, which a decoder skips at the start of each file it opens. Saves decode
// with skip_manual so nothing is skipped (save.cpp). Small clusters, flushed, so a clip can read the segment still
// being written.
static const i64 OPUS_LEAD = 312;           // samples, at 48 kHz
static const i64 OPUS_PACKET_US = 20000;

struct AudioEnc {
    AVFormatContext *oc;
    AVCodecContext  *cc;
    AVFrame         *frame;   // the packet being filled
    AVPacket        *pkt;
    i64              pts;     // samples sent to the encoder
    i32              held;    // samples in `frame` so far
    bool             started; // the header is written
};

static bool audio_enc_fail(const char *what, int err)
{
    char b[AV_ERROR_MAX_STRING_SIZE];
    log_line("audio: %s: %s", what, media_err(err, b));
    return false;
}

// Writes out what the encoder has made
static bool audio_enc_drain(AudioEnc *e)
{
    for (;;) {
        int r = avcodec_receive_packet(e->cc, e->pkt);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return true;
        if (r < 0) return audio_enc_fail("encoding", r);
        av_packet_rescale_ts(e->pkt, e->cc->time_base, e->oc->streams[0]->time_base);
        e->pkt->stream_index = 0;
        r = av_interleaved_write_frame(e->oc, e->pkt);
        if (r < 0) return audio_enc_fail("writing", r);
    }
}

// Encodes the samples held in `frame`: a whole packet, or the last one, shorter.
static bool audio_enc_send(AudioEnc *e)
{
    e->frame->nb_samples = e->held;
    e->frame->pts = e->pts;
    int r = avcodec_send_frame(e->cc, e->frame);
    if (r < 0) return audio_enc_fail("encoding", r);
    e->pts += e->held;
    e->held = 0;
    return audio_enc_drain(e);
}

static bool audio_enc_close(AudioEnc *e);

// Starts a stream's files in `dir`: list.csv and a_00000.mka on.
static bool audio_enc_open(AudioEnc *e, const Path &dir)
{
    *e = {};
    media_init();
    char list[MAX_PATH * 3], pattern[MAX_PATH * 3];
    wide_to_utf8(path_join(dir, L"list.csv").s, list, sizeof list);
    wide_to_utf8(path_join(dir, L"a_%05d.mka").s, pattern, sizeof pattern);
    const AVCodec *codec = avcodec_find_encoder_by_name("libopus");
    if (!codec) {
        log_line("audio: FFmpeg's libraries have no libopus");
        return false;
    }
    e->cc = avcodec_alloc_context3(codec);
    e->frame = av_frame_alloc();
    e->pkt = av_packet_alloc();
    int r = avformat_alloc_output_context2(&e->oc, 0, "segment", pattern);
    if (!e->cc || !e->frame || !e->pkt || r < 0 || !e->oc) {
        audio_enc_close(e);
        return audio_enc_fail("starting the encoder", r < 0 ? r : AVERROR(ENOMEM));
    }
    e->cc->sample_rate = AUDIO_RATE;
    e->cc->sample_fmt = AV_SAMPLE_FMT_FLT;
    av_channel_layout_default(&e->cc->ch_layout, 2);
    e->cc->bit_rate = 128000;
    e->cc->time_base = {1, AUDIO_RATE};
    if (e->oc->oformat->flags & AVFMT_GLOBALHEADER) e->cc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    AVDictionary *copts = 0;
    av_dict_set(&copts, "application", "audio", 0);
    av_dict_set(&copts, "frame_duration", "20", 0);
    r = avcodec_open2(e->cc, codec, &copts);
    av_dict_free(&copts);
    AVStream *st = r < 0 ? 0 : avformat_new_stream(e->oc, 0);
    if (st) {
        r = avcodec_parameters_from_context(st->codecpar, e->cc);
        st->time_base = e->cc->time_base;
    }
    e->frame->format = AV_SAMPLE_FMT_FLT;
    e->frame->sample_rate = AUDIO_RATE;
    e->frame->nb_samples = e->cc->frame_size;
    if (r >= 0 && st) r = av_channel_layout_copy(&e->frame->ch_layout, &e->cc->ch_layout);
    if (r >= 0 && st) r = av_frame_get_buffer(e->frame, 0);
    if (r < 0 || !st) {
        audio_enc_close(e);
        return audio_enc_fail("starting the encoder", r < 0 ? r : AVERROR(ENOMEM));
    }
    r = seg_write_header(e->oc, 10, list, true);
    if (r < 0) {
        audio_enc_close(e);
        return audio_enc_fail("starting the files", r);
    }
    e->started = true;
    return true;
}

// Interleaved stereo f32 samples, at AUDIO_RATE.
static bool audio_enc_write(AudioEnc *e, const f32 *s, i64 frames)
{
    i32 size = e->cc->frame_size;
    while (frames > 0) {
        if (!e->held) {
            e->frame->nb_samples = size;
            int r = av_frame_make_writable(e->frame); // the encoder may still hold the last packet's samples
            if (r < 0) return audio_enc_fail("encoding", r);
        }
        i64 take = frames < size - e->held ? frames : size - e->held;
        memcpy((f32 *)e->frame->data[0] + (i64)e->held * 2, s, (size_t)take * AUDIO_FRAME_BYTES);
        e->held += (i32)take;
        s += take * 2;
        frames -= take;
        if (e->held == size && !audio_enc_send(e)) return false;
    }
    return true;
}

// Encodes what's left and finishes the last file. False if any of that failed; everything is freed either way.
static bool audio_enc_close(AudioEnc *e)
{
    bool ok = true;
    if (e->started) {
        if (e->held) ok = audio_enc_send(e);
        if (ok) {
            int r = avcodec_send_frame(e->cc, 0);
            ok = r >= 0 ? audio_enc_drain(e) : audio_enc_fail("encoding", r);
        }
        int r = av_write_trailer(e->oc);
        if (r < 0) ok = audio_enc_fail("finishing the files", r);
    }
    avcodec_free_context(&e->cc);
    av_frame_free(&e->frame);
    av_packet_free(&e->pkt);
    avformat_free_context(e->oc);
    *e = {};
    return ok;
}

// ---------------------------------------------------------------------------------------------------------------
// Writer: one stream's PCM into its encoder, kept on the wall clock

struct AudioWriter {
    bool     open;
    AudioEnc enc;
    Path     dir;
    i32      wave_ms;    // a waveform value's span
    HANDLE   wave;       // the waveform chunk being written...
    i64      wave_chunk; // ...and which, -1 before the first
    i64    start_us; // wall clock of sample 0
    i64    frames;   // written so far
    f32    peak;     // the loudest so far of the value being measured
    u8     pending[1000];  // up to a second of values
    i32    pending_count;
};

static void writer_wave_flush(AudioWriter *w)
{
    DWORD written;
    if (w->wave != INVALID_HANDLE_VALUE && w->pending_count)
        WriteFile(w->wave, w->pending, w->pending_count, &written, 0);
    w->pending_count = 0;
}

// Finishes the waveform chunk being written, if there is one
static void writer_wave_close(AudioWriter *w)
{
    writer_wave_flush(w);
    if (w->wave == INVALID_HANDLE_VALUE) return;
    wave_chunk_close(w->wave);
    CloseHandle(w->wave);
    w->wave = INVALID_HANDLE_VALUE;
}

// Starts waveform chunk n, finishing the one before. Shared for writing too: Delete footage zeroes stretches of it
// (erase.cpp).
static void writer_wave_chunk(AudioWriter *w, i64 n)
{
    writer_wave_close(w);
    w->wave_chunk = n;
    w->wave = CreateFileW(wave_chunk_path(w->dir, n).s, GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, CREATE_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, 0);
    if (w->wave == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER at = {};
    at.QuadPart = sizeof(WaveHead);
    if (!wave_head_write(w->wave, w->wave_ms, 1, 1, w->start_us + n * WAVE_BUF_CHUNK_US, 0) ||
        !SetFilePointerEx(w->wave, at, 0, FILE_BEGIN)) {
        CloseHandle(w->wave);
        w->wave = INVALID_HANDLE_VALUE;
    }
}

// Measures what's written into the waveform
static void writer_peaks(AudioWriter *w, const u8 *bytes, u32 n)
{
    const f32 *s = (const f32 *)bytes;
    i64 frames = n / AUDIO_FRAME_BYTES, at = w->frames;
    i64 per = AUDIO_RATE / 1000 * w->wave_ms, chunk = wave_buf_values(w->wave_ms); // frames a value, values a chunk
    for (i64 i = 0; i < frames; i++) {
        f32 l = fabsf(s[2 * i]), r = fabsf(s[2 * i + 1]), m = l > r ? l : r;
        if (m > w->peak) w->peak = m;
        if ((at + i + 1) % per) continue;
        i64 value = (at + i + 1) / per - 1;
        if (value / chunk != w->wave_chunk) writer_wave_chunk(w, value / chunk);
        f32 v = w->peak > 1 ? 1 : w->peak;
        w->peak = 0;
        if (w->wave == INVALID_HANDLE_VALUE) continue;
        w->pending[w->pending_count++] = (u8)(sqrtf(v) * 255 + 0.5f);
        // A twentieth of a second at a time, so the Timeline's live edge shows the sound as it comes (TL_GROW_READ_MS)
        if (w->pending_count >= ImMax(1, 50 / w->wave_ms)) writer_wave_flush(w);
    }
}

static i64 writer_expected_us(const AudioWriter *w)
{
    return w->start_us + w->frames * 1000000 / AUDIO_RATE;
}

static bool writer_write(AudioWriter *w, const u8 *bytes, u32 n)
{
    if (!audio_enc_write(&w->enc, (const f32 *)bytes, n / AUDIO_FRAME_BYTES)) return false;
    writer_peaks(w, bytes, n);
    w->frames += n / AUDIO_FRAME_BYTES;
    return true;
}

static bool writer_silence(AudioWriter *w, i64 frames)
{
    static const u8 zeros[8192 * AUDIO_FRAME_BYTES] = {};
    while (frames > 0) {
        i64 chunk = frames < 8192 ? frames : 8192;
        if (!writer_write(w, zeros, (u32)(chunk * AUDIO_FRAME_BYTES))) return false;
        frames -= chunk;
    }
    return true;
}

// Adds a packet that started at `t_us`: pads the gap before it, or trims it if it overlaps what's written.
static bool writer_place(AudioWriter *w, const u8 *bytes, u32 n, i64 t_us)
{
    i64 diff = t_us - writer_expected_us(w);
    if (diff > AUDIO_GAP_US) {
        if (!writer_silence(w, diff * AUDIO_RATE / 1000000)) return false;
    } else if (diff < -AUDIO_LATE_US) {
        i64 drop = (-diff * AUDIO_RATE / 1000000) * AUDIO_FRAME_BYTES;
        if (drop > n) drop = n;
        bytes += drop;
        n -= (u32)drop;
    }
    return writer_write(w, bytes, n);
}

// Whether a packet at `t_us` comes after a jump (a sleep, the clock catching up) rather than a quiet stretch:
// writer_idle keeps a quiet stream within a fraction of a second of now. Hours of silence aren't padded in: the
// file ends, and the next packet starts a new one.
static bool writer_jumped(const AudioWriter *w, i64 t_us) { return t_us - writer_expected_us(w) > AUDIO_JUMP_US; }

// Whether a packet at `t_us` comes after the clock went back (a run's new anchor, once the system clock was set back
// or the clock had drifted ahead of it). Trimmed, the sound would be silent for that long and then go on in the old
// file: the file ends, and the packet starts a new one, as the picture starts a new run. Packets come in order, so
// one read late never gets here; a smaller step loses that much sound (writer_place).
static bool writer_went_back(const AudioWriter *w, i64 t_us) { return writer_expected_us(w) - t_us > AUDIO_BACK_US; }

// Nothing arrived for a while (the app is quiet): fill with silence up to shortly before now.
static bool writer_idle(AudioWriter *w)
{
    i64 behind = now_us() - 150000 - writer_expected_us(w);
    if (behind > AUDIO_JUMP_US) return true; // the capture loop ends the file (writer_jumped)
    if (behind > 300000) return writer_silence(w, behind * AUDIO_RATE / 1000000);
    return true;
}

// `device`: a mic's endpoint id, the default one's too, so a save gives it that device's sound.
static bool writer_open(AudioWriter *w, AudioKind kind, const char *exe, const char *exe_path, const char *device, u32 pid,
                        const Path &buffer_dir, i64 start_us, i32 wave_ms)
{
    *w = {};
    w->wave = INVALID_HANDLE_VALUE;
    w->wave_chunk = -1;
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t safe[48];
    audio_file_safe(exe, safe, COUNT(safe));
    Path dir = {};
    swprintf(dir.s, MAX_PATH, L"%s\\audio\\%04d%02d%02d_%02d%02d%02d_%03d_%s_%u", buffer_dir.s, t.wYear, t.wMonth,
             t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, safe, pid);
    int made = SHCreateDirectoryExW(0, dir.s, 0);
    if (made != ERROR_SUCCESS && made != ERROR_ALREADY_EXISTS) {
        log_line("%s: couldn't create the audio folder %ls (%d)", exe, dir.s, made);
        return false;
    }

    auto escape = [](const char *in, char *out, i32 cap) {
        i32 e = 0;
        for (const char *c = in; *c && e < cap - 8; c++) {
            if (*c == '"' || *c == '\\') { out[e++] = '\\'; out[e++] = *c; }
            else if ((u8)*c < 0x20) e += snprintf(out + e, cap - e, "\\u%04x", (u8)*c);
            else out[e++] = *c;
        }
        out[e] = 0;
    };
    char escaped[256], escaped_path[MAX_PATH * 2], escaped_device[320];
    escape(exe, escaped, sizeof escaped);
    escape(exe_path, escaped_path, sizeof escaped_path);
    escape(device, escaped_device, sizeof escaped_device);
    char meta[1400];
    snprintf(meta, sizeof meta,
             "{\"kind\":\"%s\",\"exe\":\"%s\",\"path\":\"%s\",\"device\":\"%s\",\"pid\":%u,\"start_us\":%lld}",
             kind == AUDIO_MIC ? "mic" : "app", escaped, escaped_path, escaped_device, pid, (long long)start_us);
    if (!write_whole_file(path_join(dir, L"meta.json").s, meta)) {
        log_line("%s: couldn't write meta.json (%d)", exe, (int)GetLastError());
        return false;
    }

    if (!audio_enc_open(&w->enc, dir)) {
        *w = {};
        w->wave = INVALID_HANDLE_VALUE;
        w->wave_chunk = -1;
        return false;
    }
    w->dir = dir;
    w->wave_ms = wave_ms_valid(wave_ms);
    w->open = true;
    w->start_us = start_us;
    char name[MAX_PATH * 3];
    wide_to_utf8(wcsrchr(dir.s, L'\\') + 1, name, sizeof name);
    log_line("audio: stream %s started", name);
    return true;
}

// Encodes what's left and finishes the last segment.
static void writer_finish(AudioWriter *w, const char *exe)
{
    if (!w->open) return;
    if (!audio_enc_close(&w->enc)) log_line("%s: the audio's last segment couldn't be finished", exe);
    writer_wave_close(w);
    *w = {};
    w->wave = INVALID_HANDLE_VALUE;
    w->wave_chunk = -1;
}

// ---------------------------------------------------------------------------------------------------------------
// WASAPI

// ActivateAudioInterfaceAsync wants a completion handler object. It only signals an event; the caller waits on it.
// A plain struct laid out like a COM object (vtable pointer first), on the heap because the system may release it
// after the caller has moved on.
struct ActivateHandler;
struct ActivateHandlerVtbl {
    HRESULT(STDMETHODCALLTYPE *QueryInterface)(ActivateHandler *, REFIID, void **);
    ULONG(STDMETHODCALLTYPE *AddRef)(ActivateHandler *);
    ULONG(STDMETHODCALLTYPE *Release)(ActivateHandler *);
    HRESULT(STDMETHODCALLTYPE *ActivateCompleted)(ActivateHandler *, IActivateAudioInterfaceAsyncOperation *);
};
struct ActivateHandler {
    const ActivateHandlerVtbl *vtbl;
    LONG   refs;
    HANDLE done;
};

static ULONG STDMETHODCALLTYPE ah_add_ref(ActivateHandler *h) { return (ULONG)InterlockedIncrement(&h->refs); }

static ULONG STDMETHODCALLTYPE ah_release(ActivateHandler *h)
{
    LONG left = InterlockedDecrement(&h->refs);
    if (left == 0) {
        CloseHandle(h->done);
        HeapFree(GetProcessHeap(), 0, h);
    }
    return (ULONG)left;
}

static HRESULT STDMETHODCALLTYPE ah_query_interface(ActivateHandler *h, REFIID iid, void **out)
{
    // Agile, so the system can call it from any thread.
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IActivateAudioInterfaceCompletionHandler) ||
        iid == __uuidof(IAgileObject)) {
        ah_add_ref(h);
        *out = h;
        return S_OK;
    }
    *out = 0;
    return E_NOINTERFACE;
}

static HRESULT STDMETHODCALLTYPE ah_completed(ActivateHandler *h, IActivateAudioInterfaceAsyncOperation *)
{
    SetEvent(h->done);
    return S_OK;
}

static const ActivateHandlerVtbl g_activate_handler_vtbl = {ah_query_interface, ah_add_ref, ah_release, ah_completed};

// An audio client capturing `pid` and its child processes.
static HRESULT activate_process_loopback_now(u32 pid, IAudioClient **out)
{
    *out = 0;
    AUDIOCLIENT_ACTIVATION_PARAMS params = {};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = pid;
    params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT pv = {};
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof params;
    pv.blob.pBlobData = (BYTE *)&params;

    ActivateHandler *h = (ActivateHandler *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *h);
    CHECK(h, "out of memory for an activation handler");
    h->vtbl = &g_activate_handler_vtbl;
    h->refs = 1;
    h->done = CreateEventW(0, TRUE, FALSE, 0);
    IActivateAudioInterfaceAsyncOperation *op = 0;
    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv,
                                             (IActivateAudioInterfaceCompletionHandler *)h, &op);
    if (SUCCEEDED(hr)) {
        if (WaitForSingleObject(h->done, 5000) != WAIT_OBJECT_0) {
            hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        } else {
            HRESULT activated = E_FAIL;
            IUnknown *unk = 0;
            hr = op->GetActivateResult(&activated, &unk);
            if (SUCCEEDED(hr)) hr = activated;
            if (SUCCEEDED(hr) && unk) hr = unk->QueryInterface(__uuidof(IAudioClient), (void **)out);
            if (unk) unk->Release();
        }
    }
    if (op) op->Release();
    ah_release(h);
    return hr;
}

// Every audio capture client is opened here: an app's or Discord's sound (process loopback, `pid`) or a mic or other
// input (`dev`), for recording or the mic test. A test copy (REKODR_HOME) opens none, whatever its settings say:
// trying a copy never records the PC's sound or anyone's voice. One started to record sound may be held to a
// few processes (test_sound_pids).
static volatile LONG g_audio_clients; // opened since start
static HRESULT audio_client_open(IMMDevice *dev, u32 pid, IAudioClient **out)
{
    *out = 0;
    if (is_test_copy() && !test_sound()) return E_ACCESSDENIED;
    u32 only[8];
    i32 held = test_sound_pids(only, COUNT(only));
    if (held && (dev || !pid_listed(only, held, pid))) return E_ACCESSDENIED;
    HRESULT hr = dev ? dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, 0, (void **)out)
                     : activate_process_loopback_now(pid, out);
    if (SUCCEEDED(hr)) InterlockedIncrement(&g_audio_clients);
    return hr;
}

static IMMDeviceEnumerator *device_enumerator()
{
    IMMDeviceEnumerator *en = 0;
    CoCreateInstance(__uuidof(MMDeviceEnumerator), 0, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void **)&en);
    return en;
}

// The default mic's endpoint id, empty if there's none.
static void default_mic_id(wchar_t *out, i32 cap)
{
    out[0] = 0;
    IMMDeviceEnumerator *en = device_enumerator();
    if (!en) return;
    IMMDevice *dev = 0;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eCapture, eConsole, &dev))) {
        wchar_t *id = 0;
        if (SUCCEEDED(dev->GetId(&id))) {
            wcsncpy_s(out, cap, id, _TRUNCATE);
            CoTaskMemFree(id);
        }
        dev->Release();
    }
    en->Release();
}

static void device_name(IMMDevice *dev, char *out, i32 cap)
{
    // PKEY_Device_FriendlyName, spelled out so no header has to define the key's storage.
    static const PROPERTYKEY friendly = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
    snprintf(out, cap, "default device");
    IPropertyStore *props = 0;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &props))) return;
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(props->GetValue(friendly, &v)) && v.vt == VT_LPWSTR) wide_to_utf8(v.pwszVal, out, cap);
    PropVariantClear(&v);
    props->Release();
}

static void device_id_utf8(IMMDevice *dev, char *out, i32 cap)
{
    out[0] = 0;
    wchar_t *id = 0;
    if (SUCCEEDED(dev->GetId(&id))) {
        wide_to_utf8(id, out, cap);
        CoTaskMemFree(id);
    }
}

// The inputs plugged in now, and which is Windows' default. For Options (main thread) and the watcher.
static i32 audio_list_inputs(InputDevice *out, i32 cap, char *default_id, i32 default_cap)
{
    i32 n = 0;
    default_id[0] = 0;
    IMMDeviceEnumerator *en = device_enumerator();
    if (!en) return 0;
    IMMDevice *def = 0;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eCapture, eConsole, &def))) {
        device_id_utf8(def, default_id, default_cap);
        def->Release();
    }
    IMMDeviceCollection *devices = 0;
    UINT count = 0;
    if (SUCCEEDED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &devices))) devices->GetCount(&count);
    for (UINT i = 0; i < count && n < cap; i++) {
        IMMDevice *dev = 0;
        if (FAILED(devices->Item(i, &dev))) continue;
        InputDevice *d = &out[n++];
        *d = {};
        device_id_utf8(dev, d->id, sizeof d->id);
        device_name(dev, d->name, sizeof d->name);
        dev->Release();
    }
    if (devices) devices->Release();
    en->Release();
    return n;
}

// ---------------------------------------------------------------------------------------------------------------
// Workers: one thread per stream

// The buffer folder of the settings last handed over (audio_watch_config). A stream under way goes on there.
static struct { SRWLOCK lock; Path dir; } g_audio_folder;

struct AudioWorker {
    // Set by the watcher before the thread starts, read-only after.
    bool      used;
    u32       id;
    AudioKind kind;
    Str64     exe;
    char      path[MAX_PATH]; // its exe's full path (UTF-8): folder rules decide by it
    u32       pid; // the process tree's root (0 for an input)
    i32       wave_ms; // the Waveform detail it started with
    LONG      away_count; // g_away_count as it started
    // Shared between the watcher and the worker.
    volatile LONG stop;
    volatile i64  stop_at; // when (qpc_100ns), set before `stop`
    volatile LONG finished;
    HANDLE        thread;
    // The watcher's own.
    i64 last_playing_us;
    i64 last_heard_us; // last AE_HEARD posted
    // The worker's own, buffer_dir set by the watcher before it starts.
    Path buffer_dir; // where its files go (writer_follow)
    u32  last_fail;  // the last failure logged, so a mic that keeps failing the same way is logged once
};

enum CaptureEnd { CAPTURE_STOP, CAPTURE_RESTART, CAPTURE_ERROR };

// Whether a capture failure is new: not the one logged last time (0 once a capture started).
static bool audio_fail_new(u32 *last, u32 hr)
{
    bool fresh = *last != hr;
    *last = hr;
    return fresh;
}

#define AUDIO_PACKET_CAP (AUDIO_RATE * AUDIO_FRAME_BYTES) // one second, far more than one packet ever holds

// Follows the buffer folder: in another one than w's, the file being written ends and the next packet starts one
// there. The capture runs on meanwhile, so no sound is lost between the two. True when the folder changed.
static bool writer_follow(AudioWriter *writer, AudioWorker *w)
{
    AcquireSRWLockShared(&g_audio_folder.lock);
    bool other = g_audio_folder.dir.s[0] && _wcsicmp(g_audio_folder.dir.s, w->buffer_dir.s);
    if (other) w->buffer_dir = g_audio_folder.dir;
    ReleaseSRWLockShared(&g_audio_folder.lock);
    if (other && writer->open) {
        log_line("%s: the buffer folder changed: a new file there", w->exe.s);
        writer_finish(writer, w->exe.s);
    }
    return other;
}

// Adds a packet of w's sound that started at `t_us`, starting a file when none is open, after a jump either way, and
// in a buffer folder that changed. `device`: the input's endpoint id. 0, or what failed.
static const char *writer_take(AudioWriter *writer, AudioWorker *w, const char *device, const u8 *packet, u32 bytes,
                               i64 t_us)
{
    writer_follow(writer, w);
    if (writer->open && writer_jumped(writer, t_us)) {
        log_line("%s: the audio jumped %.1f s ahead (a sleep, or the clock catching up): a new file", w->exe.s,
                 (t_us - writer_expected_us(writer)) / 1e6);
        writer_finish(writer, w->exe.s);
    } else if (writer->open && writer_went_back(writer, t_us)) {
        log_line("%s: the clock went back %.1f s: a new file", w->exe.s, (writer_expected_us(writer) - t_us) / 1e6);
        writer_finish(writer, w->exe.s);
    }
    if (!writer->open &&
        !writer_open(writer, w->kind, w->exe.s, w->path, device, w->pid, w->buffer_dir, t_us, w->wave_ms))
        return "starting the encoder";
    return writer_place(writer, packet, bytes, t_us) ? 0 : "writing to the encoder (it stopped)";
}

static bool worker_away(const AudioWorker *w);

// The moment (qpc_100ns) from which a stream's sound isn't written, INT64_MAX while it goes on. `away`: because of a
// lock, not only a stop. A lock that came and went during one slow write ends the stream too.
static i64 worker_cut(const AudioWorker *w, bool *away)
{
    i64 cut = INT64_MAX;
    *away = false;
    if (w->kind == AUDIO_MIC || AWAY_STOPS_APPS) {
        LONG n = g_away_count;
        i64 at = g_away_at;
        *away = n != w->away_count || worker_away(w);
        // More than one, or one as the stream started: the first one's moment isn't known, so nothing more is written
        if (*away) cut = n - w->away_count == 1 && g_away_count == n ? at : 0;
    }
    if (w->stop && w->stop_at < cut) cut = w->stop_at;
    return cut;
}

static bool worker_ending(const AudioWorker *w)
{
    bool away;
    return worker_cut(w, &away) != INT64_MAX;
}

// How many frames of a packet are written: all while the stream goes on, then those from before its end. `timed`: `at`
// is its first frame's time (qpc_100ns). One without a time is kept on a stop and dropped on a lock. `over`: nothing
// after it is written either, as it reaches past the end or AUDIO_END_MS are gone since the end was first seen
// (`end_by`, 0 before), so a slow drive holds up a stop by that and one write at most.
static u32 worker_takes(const AudioWorker *w, bool timed, i64 at, u32 frames, u64 now_ms, u64 *end_by, bool *over)
{
    bool away;
    i64 cut = worker_cut(w, &away);
    *over = false;
    if (cut == INT64_MAX) return frames;
    if (!*end_by) *end_by = now_ms + AUDIO_END_MS;
    *over = now_ms >= *end_by;
    if (*over) return 0;
    if (!timed) return away ? 0 : frames;
    i64 n = at < cut ? (cut - at) * AUDIO_RATE / 10000000 : 0;
    *over = n < frames;
    return *over ? (u32)n : frames;
}

// Captures until told to stop, the source fails, or (mic) the default device changes. Each call is one stream
// folder, opened on the first packet so start_us is the first sample's time.
static CaptureEnd audio_capture(AudioWorker *w, u8 *packet)
{
    IMMDeviceEnumerator *en = 0;
    IMMDevice *dev = 0;
    IAudioClient *client = 0;
    IAudioCaptureClient *capture = 0;
    HANDLE ready = 0;
    AudioWriter writer = {};
    wchar_t mic_id[256] = {};
    char device[128] = ""; // mic_id in UTF-8
    CaptureEnd end = CAPTURE_ERROR;
    const char *what = "";
    HRESULT hr = S_OK;
    u64 mic_checked = GetTickCount64();
    bool warned_big = false;
    UINT32 kept = 0; // the sound Windows keeps until it's read, in frames
    bool over = false; // the stream has ended and nothing more is written...
    u64 end_by = 0;    // ...and the latest that happens (worker_takes)
    WAVEFORMATEX fmt = {};
    DWORD flags = 0;

    if (w->kind == AUDIO_MIC) {
        what = "opening the mic";
        en = device_enumerator();
        if (!en) { hr = E_FAIL; goto done; }
        if (w->path[0]) { // another input, by its endpoint id
            wchar_t want[256];
            utf8_to_wide(w->path, want, COUNT(want));
            hr = en->GetDevice(want, &dev);
        } else {
            hr = en->GetDefaultAudioEndpoint(eCapture, eConsole, &dev);
        }
        if (FAILED(hr)) goto done;
        wchar_t *id = 0;
        if (SUCCEEDED(dev->GetId(&id))) {
            wcsncpy_s(mic_id, id, _TRUNCATE);
            CoTaskMemFree(id);
        }
        wide_to_utf8(mic_id, device, sizeof device);
        char name[256];
        device_name(dev, name, sizeof name);
        if (!w->last_fail) log_named(w->path[0] ? "input: %s" : "mic: %s", name);
        hr = audio_client_open(dev, 0, &client);
    } else {
        what = "starting process loopback";
        hr = audio_client_open(0, w->pid, &client);
    }
    if (FAILED(hr)) goto done;

    // Always 48 kHz stereo float; WASAPI converts from whatever the device or app uses.
    fmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    fmt.nChannels = 2;
    fmt.nSamplesPerSec = AUDIO_RATE;
    fmt.wBitsPerSample = 32;
    fmt.nBlockAlign = AUDIO_FRAME_BYTES;
    fmt.nAvgBytesPerSec = AUDIO_RATE * AUDIO_FRAME_BYTES;
    flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
            AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (w->kind == AUDIO_APP) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
    what = "initializing the capture";
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, AUDIO_KEEP_MS * 10000, 0, &fmt, 0);
    if (FAILED(hr)) { // that much may be refused: 200 ms then, on a new client, as a failed one can't be used again
        client->Release();
        client = 0;
        hr = audio_client_open(dev, w->pid, &client);
        if (SUCCEEDED(hr)) hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 2000000, 0, &fmt, 0);
    }
    if (FAILED(hr)) goto done;
    ready = CreateEventW(0, FALSE, FALSE, 0);
    hr = client->SetEventHandle(ready);
    if (FAILED(hr)) goto done;
    hr = client->GetService(__uuidof(IAudioCaptureClient), (void **)&capture);
    if (FAILED(hr)) goto done;
    what = "starting the capture";
    hr = client->Start();
    if (FAILED(hr)) goto done;

    what = "capturing";
    if (w->last_fail) log_line("%s: audio capture works again", w->exe.s);
    w->last_fail = 0;
    if (SUCCEEDED(client->GetBufferSize(&kept)))
        log_line("%s: Windows keeps %.2f s of its sound", w->exe.s, kept / (f64)AUDIO_RATE);
    else
        log_line("%s: Windows doesn't say how much of its sound it keeps", w->exe.s);
    for (;;) {
        bool ending = worker_ending(w); // what waits is read once more then
        if (!ending && w->kind == AUDIO_MIC && !w->path[0] && GetTickCount64() - mic_checked >= 3000) {
            mic_checked = GetTickCount64();
            wchar_t now[256];
            default_mic_id(now, COUNT(now));
            if (now[0] && wcscmp(now, mic_id)) {
                log_line("audio: the default mic changed; switching");
                end = CAPTURE_RESTART;
                goto done;
            }
        }
        bool got_event = WaitForSingleObject(ready, ending ? 0 : 200) == WAIT_OBJECT_0;
        bool any = false;
        while (!over) {
            UINT32 next = 0;
            hr = capture->GetNextPacketSize(&next);
            if (FAILED(hr)) goto done;
            if (!next) break;
            BYTE *data = 0;
            UINT32 frames = 0;
            DWORD buf_flags = 0;
            UINT64 qpc = 0;
            hr = capture->GetBuffer(&data, &frames, &buf_flags, 0, &qpc);
            if (FAILED(hr)) goto done;
            u32 bytes = frames * AUDIO_FRAME_BYTES;
            if (bytes > AUDIO_PACKET_CAP) {
                if (!warned_big) log_line("%s: a %u-frame audio packet was cut to 1 s", w->exe.s, frames);
                warned_big = true;
                bytes = AUDIO_PACKET_CAP;
            }
            if (buf_flags & AUDCLNT_BUFFERFLAGS_SILENT) memset(packet, 0, bytes);
            else memcpy(packet, data, bytes);
            capture->ReleaseBuffer(frames);

            bool timed = qpc > 0 && !(buf_flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR);
            i64 t_us = timed ? qpc_to_wall_us(qpc)
                             : now_us() - (i64)(bytes / AUDIO_FRAME_BYTES) * 1000000 / AUDIO_RATE;
            bytes = AUDIO_FRAME_BYTES *
                    worker_takes(w, timed, (i64)qpc, bytes / AUDIO_FRAME_BYTES, GetTickCount64(), &end_by, &over);
            if (!bytes) continue;
            if (const char *failed = writer_take(&writer, w, device, packet, bytes, t_us)) {
                what = failed;
                hr = E_FAIL;
                goto done;
            }
            any = true;
        }
        if (ending || over) break;
        if (!any && !got_event) writer_follow(&writer, w);
        if (!any && !got_event && writer.open && !writer_idle(&writer)) {
            what = "writing to the encoder (it stopped)";
            hr = E_FAIL;
            goto done;
        }
    }
    end = CAPTURE_STOP;

done:
    if (end == CAPTURE_ERROR && audio_fail_new(&w->last_fail, (u32)hr))
        log_line("%s: audio capture stopped while %s (0x%08x)%s", w->exe.s, what, (u32)hr,
                 w->kind == AUDIO_MIC ? "; trying again every 5 s, logged again when that changes" : "");
    if (client) client->Stop();
    writer_finish(&writer, w->exe.s);
    if (capture) capture->Release();
    if (client) client->Release();
    if (ready) CloseHandle(ready);
    if (dev) dev->Release();
    if (en) en->Release();
    return end;
}

// Nobody of this account at the PC (keep.cpp): this stream ends at once, and the watcher starts another after it
static bool worker_away(const AudioWorker *w) { return w->kind == AUDIO_MIC ? away_mics() : away_apps(); }

static DWORD WINAPI audio_worker_thread(void *arg)
{
    AudioWorker *w = (AudioWorker *)arg;
    CoInitializeEx(0, COINIT_MULTITHREADED);
    u8 *packet = (u8 *)VirtualAlloc(0, AUDIO_PACKET_CAP, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(packet, "couldn't allocate an audio packet buffer (%d)", (int)GetLastError());
    while (!worker_ending(w)) {
        CaptureEnd end = audio_capture(w, packet);
        if (end == CAPTURE_STOP) break;
        if (end == CAPTURE_RESTART) continue;
        // An app's stream just ends; the watcher starts a new one if the app plays again. The mic retries every
        // 5 s (a headset unplugged with no other mic, say).
        if (w->kind == AUDIO_APP) break;
        for (i32 i = 0; i < 50 && !worker_ending(w); i++) Sleep(100);
    }
    VirtualFree(packet, 0, MEM_RELEASE);
    CoUninitialize();
    InterlockedExchange(&w->finished, 1);
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// The watcher

struct AudioProc {
    u32   pid, parent;
    Str64 exe; // lower case
};

struct AudioProcList {
    AudioProc items[8192];
    i32       count;
};

struct AudioWatch {
    // Handed over by the main thread (audio_config_changed).
    SRWLOCK       lock;
    Config        pending;
    volatile LONG pending_set;
    HANDLE        stop_event;
    HANDLE        wake; // auto-reset: the watcher looks at once (audio_wake)
    HANDLE        thread;

    // The watcher thread's own.
    Config        config;
    AudioProcList procs;
    AudioWorker   workers[COUNT(((Audio *)0)->streams)]; // as many as the UI can list
    u32           next_id;
    bool          activity_started;
    bool          kept;          // recording was on when last looked (keep.cpp)
    bool          run_unkept;    // the game started in a new process while recording was off
    Str64         game;
    Path          activity_file;
    Str64         focus;         // the program in front, as last written to focus.tsv
    Path          focus_file;
    HWND          window;        // the game window being recorded, 0 = the monitor
    Str64         window_exe;    // whose it is
    char          window_path[MAX_PATH];
    struct { Str64 exe; u32 pid; } runs[8]; // the process each game was last played in
    i32           run_next;
};

static AudioWatch g_aw;

static void procs_snapshot(AudioProcList *list)
{
    list->count = 0;
    process_each([&](const ProcEntry &e) {
        AudioProc *p = &list->items[list->count++];
        p->pid = e.pid;
        p->parent = e.parent;
        wchar_t lower[MAX_PATH];
        wcscpy_s(lower, e.exe);
        CharLowerBuffW(lower, (DWORD)wcslen(lower));
        char exe[MAX_PATH * 3];
        wide_to_utf8(lower, exe, sizeof exe);
        str_set(p->exe.s, exe);
        return list->count < COUNT(list->items);
    });
}

static const AudioProc *procs_find(const AudioProcList &list, u32 pid)
{
    for (i32 i = 0; i < list.count; i++)
        if (list.items[i].pid == pid) return &list.items[i];
    return 0;
}

// Whether a running process counts as its game being played. Every exe does, except a java that isn't a game
// (java_counts): a pack's crash helper left running after the game is killed keeps no session open. A java's
// answer is worked out once per process, from its command line and window; a no is asked again after a few
// seconds, as the window that names a game comes up after the process. Watcher thread.
static bool proc_counts(const AudioProcList &list, const AudioProc &p)
{
    if (!is_java_exe(p.exe.s)) return true;
    static struct { u32 pid; bool counts; u64 at; } seen[64];
    static i32 next;
    u64 now = GetTickCount64();
    i32 slot = -1;
    for (i32 i = 0; i < COUNT(seen) && slot < 0; i++)
        if (seen[i].pid == p.pid) {
            if (seen[i].counts || now - seen[i].at < 5000) return seen[i].counts;
            slot = i;
        }
    static char cmd[32768], image[MAX_PATH * 2], title[256];
    image[0] = 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.pid);
    process_cmdline(h, cmd, sizeof cmd);
    if (h) {
        wchar_t full[MAX_PATH * 2];
        DWORD n = COUNT(full);
        if (QueryFullProcessImageNameW(h, 0, full, &n)) wide_to_utf8(full, image, sizeof image);
        CloseHandle(h);
    }
    process_title(p.pid, title, sizeof title);
    const AudioProc *parent = procs_find(list, p.parent);
    bool counts = java_counts(image, parent ? parent->exe.s : "", cmd, title);
    if (!counts && slot < 0) log_named("%s %u is no game (a helper or a launcher); not counted as played", p.exe.s, p.pid);
    if (slot < 0) {
        slot = next;
        next = (next + 1) % COUNT(seen);
    }
    seen[slot] = {p.pid, counts, now};
    return counts;
}

// Browsers and launchers play sound from a child process. Process loopback captures a whole tree, so climb to the
// topmost ancestor that is still the same program.
static u32 procs_root_of(const AudioProcList &list, u32 pid)
{
    const AudioProc *p = procs_find(list, pid);
    if (!p) return pid;
    u32 root = pid;
    for (i32 i = 0; i < 32; i++) {
        const AudioProc *parent = procs_find(list, p->parent);
        if (!parent || parent->pid == root || strcmp(parent->exe.s, p->exe.s)) break;
        root = parent->pid;
        p = parent;
    }
    return root;
}

// PIDs with an audio session playing right now, on any output device.
static i32 audio_playing_pids(u32 *out, i32 cap)
{
    i32 n = 0;
    IMMDeviceEnumerator *en = device_enumerator();
    if (!en) return 0;
    IMMDeviceCollection *devices = 0;
    UINT device_count = 0;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices))) devices->GetCount(&device_count);
    for (UINT i = 0; i < device_count; i++) {
        IMMDevice *dev = 0;
        IAudioSessionManager2 *manager = 0;
        IAudioSessionEnumerator *sessions = 0;
        int session_count = 0;
        if (FAILED(devices->Item(i, &dev))) continue;
        if (SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, 0, (void **)&manager)) &&
            SUCCEEDED(manager->GetSessionEnumerator(&sessions)))
            sessions->GetCount(&session_count);
        for (int j = 0; j < session_count; j++) {
            IAudioSessionControl *control = 0;
            if (FAILED(sessions->GetSession(j, &control))) continue;
            AudioSessionState state = AudioSessionStateInactive;
            IAudioSessionControl2 *control2 = 0;
            if (SUCCEEDED(control->GetState(&state)) && state == AudioSessionStateActive &&
                SUCCEEDED(control->QueryInterface(__uuidof(IAudioSessionControl2), (void **)&control2))) {
                DWORD pid = 0;
                // A session shared by several processes still names one of them (AUDCLNT_S_NO_SINGLE_PROCESS).
                if (SUCCEEDED(control2->GetProcessId(&pid))) {
                    bool seen = false;
                    for (i32 k = 0; k < n; k++) seen |= out[k] == pid;
                    if (!seen && n < cap) out[n++] = pid;
                }
                control2->Release();
            }
            control->Release();
        }
        if (sessions) sessions->Release();
        if (manager) manager->Release();
        dev->Release();
    }
    if (devices) devices->Release();
    en->Release();
    return n;
}

static AudioWorker *worker_start(AudioKind kind, const char *exe, const char *path, u32 pid)
{
    AudioWorker *w = 0;
    for (i32 i = 0; i < COUNT(g_aw.workers) && !w; i++)
        if (!g_aw.workers[i].used) w = &g_aw.workers[i];
    if (!w) {
        log_line("audio: already %d streams; %s isn't recorded", COUNT(g_aw.workers), exe);
        return 0;
    }
    *w = {};
    w->used = true;
    w->id = ++g_aw.next_id;
    w->kind = kind;
    str_set(w->exe.s, exe);
    str_set(w->path, path);
    w->pid = pid;
    w->buffer_dir = g_aw.config.buffer_dir;
    w->wave_ms = g_aw.config.wave_ms;
    w->last_playing_us = now_us();
    w->away_count = g_away_count;
    w->thread = thread_start(audio_worker_thread, w);

    Event e = {};
    e.kind = EV_AUDIO;
    e.a = AE_STARTED;
    e.b = (i64)w->id | ((i64)kind << 32);
    snprintf(e.text, sizeof e.text, "%s	%s", exe, path);
    event_post(e);
    return w;
}

// Stopping is two steps so several streams can finish their last segment at the same time.
static void worker_stop_begin(AudioWorker *w)
{
    if (w->stop) return;
    InterlockedExchange64(&w->stop_at, qpc_100ns());
    InterlockedExchange(&w->stop, 1);
}

static void worker_join(AudioWorker *w)
{
    WaitForSingleObject(w->thread, INFINITE);
    CloseHandle(w->thread);
    Event e = {};
    e.kind = EV_AUDIO;
    e.a = AE_STOPPED;
    e.b = w->id;
    event_post(e);
    *w = {};
}

static void workers_stop_all()
{
    for (i32 i = 0; i < COUNT(g_aw.workers); i++)
        if (g_aw.workers[i].used) worker_stop_begin(&g_aw.workers[i]);
    for (i32 i = 0; i < COUNT(g_aw.workers); i++)
        if (g_aw.workers[i].used) worker_join(&g_aw.workers[i]);
}

// text = "exe\tpath"
static void post_heard(const char *exe, const char *path, i64 us)
{
    Event e = {};
    e.kind = EV_AUDIO;
    e.a = AE_HEARD;
    e.b = us;
    snprintf(e.text, sizeof e.text, "%s\t%s", exe, path);
    event_post(e);
}

// One second's work: start streams for apps playing sound, close the ones gone quiet.
static void audio_tick_streams()
{
    const Config &cfg = g_aw.config;
    i64 now = now_us();

    AudioWorker *mic = 0;
    for (i32 i = 0; i < COUNT(g_aw.workers); i++)
        if (g_aw.workers[i].used && g_aw.workers[i].kind == AUDIO_MIC && !g_aw.workers[i].path[0]) mic = &g_aw.workers[i];
    bool mics = !away_mics();
    bool mic_on = mics && mic_for(cfg, g_aw.game.s); // a game can have the Mic on or off over it
    if (mic && (!mic_on || mic->finished)) {
        worker_stop_begin(mic);
        worker_join(mic);
        mic = 0;
    }
    if (mic_on && !mic) worker_start(AUDIO_MIC, "mic", "", 0);

    // Other inputs turned on, while plugged in. One that is Windows' default is already on the Mic track, so it
    // waits until it no longer is.
    InputDevice live[32];
    char default_id[128];
    i32 live_count = cfg.input_count ? audio_list_inputs(live, COUNT(live), default_id, sizeof default_id) : 0;
    auto wanted = [&](const char *id) {
        const InputDevice *d = config_input(cfg.inputs, cfg.input_count, id);
        if (!mics || !d || !d->on || (mic_on && !_stricmp(id, default_id))) return (const InputDevice *)0;
        for (i32 i = 0; i < live_count; i++)
            if (!_stricmp(live[i].id, id)) return d;
        return (const InputDevice *)0;
    };
    for (i32 i = 0; i < COUNT(g_aw.workers); i++) {
        AudioWorker *w = &g_aw.workers[i];
        if (!w->used || w->kind != AUDIO_MIC || !w->path[0] || (wanted(w->path) && !w->finished)) continue;
        log_line("audio: input %s closed", w->exe.s);
        worker_stop_begin(w);
        worker_join(w);
    }
    for (i32 i = 0; i < cfg.input_count; i++) {
        const InputDevice *d = wanted(cfg.inputs[i].id);
        if (!d) continue;
        bool running = false;
        for (i32 k = 0; k < COUNT(g_aw.workers) && !running; k++)
            running = g_aw.workers[k].used && g_aw.workers[k].kind == AUDIO_MIC && !_stricmp(g_aw.workers[k].path, d->id);
        if (!running) worker_start(AUDIO_MIC, d->name, d->id, 0);
    }

    // Close streams whose app exited, is now ignored, failed, or has been quiet too long.
    bool closing[COUNT(g_aw.workers)] = {};
    for (i32 i = 0; i < COUNT(g_aw.workers); i++) {
        AudioWorker *w = &g_aw.workers[i];
        if (!w->used || w->kind != AUDIO_APP) continue;
        const AudioProc *p = procs_find(g_aw.procs, w->pid);
        bool alive = p && !strcmp(p->exe.s, w->exe.s);
        bool keep = alive && audio_category_at(cfg, w->exe.s, w->path) != CAT_IGNORED && !w->finished &&
                    now - w->last_playing_us < AUDIO_LINGER_US;
        if (!keep) {
            log_line("audio: %s audio stream closed", w->exe.s);
            worker_stop_begin(w);
            closing[i] = true;
        }
    }
    for (i32 i = 0; i < COUNT(g_aw.workers); i++)
        if (closing[i]) worker_join(&g_aw.workers[i]);

    u32 playing[256];
    i32 playing_count = audio_playing_pids(playing, COUNT(playing));
    u32 own_pid = GetCurrentProcessId(), only[8];
    i32 held = test_sound_pids(only, COUNT(only));
    for (i32 i = 0; i < playing_count; i++) {
        u32 pid = playing[i];
        if (pid == 0 || pid == own_pid) continue; // 0 is "system sounds"
        const AudioProc *p = procs_find(g_aw.procs, pid);
        if (!p || !p->exe.s[0]) continue;
        // Rekodr's own processes never: its window plays clips back. Nor ffmpeg's tools, ffplay playing a file. A test
        // copy held to a few processes hears only those, even ones named rekodr-*: so a running Rekodr never records
        // the test's players.
        u32 root = procs_root_of(g_aw.procs, pid);
        if (held ? !pid_listed(only, held, root) : starts_with(p->exe.s, "rekodr") || exe_is_ffmpeg_tool(p->exe.s))
            continue;
        AudioWorker *running = 0;
        for (i32 k = 0; k < COUNT(g_aw.workers) && !running; k++) {
            AudioWorker *w = &g_aw.workers[k];
            if (w->used && w->kind == AUDIO_APP && w->pid == root) running = w;
        }
        if (!running) {
            // Decided by where it runs from, before anything of it is kept: an ignored folder's app is never opened.
            SeenProc *seen = seen_proc(pid, p->exe.s);
            if (audio_category_at(cfg, p->exe.s, seen->path) == CAT_IGNORED) {
                // Not recorded, but still listed in Options with where it runs from
                if (!seen->heard_us || now - seen->heard_us > 60000000) {
                    seen->heard_us = now;
                    post_heard(p->exe.s, seen->path, now);
                }
                continue;
            }
            log_line("audio: recording %s audio (pid %u)", p->exe.s, root);
            running = worker_start(AUDIO_APP, p->exe.s, seen->path, root);
            if (!running) continue;
        }
        running->last_playing_us = now;
        // "Last heard" for Options (and new apps for it to list), at most once a minute per stream.
        if (!running->last_heard_us || now - running->last_heard_us > 60000000) {
            running->last_heard_us = now;
            post_heard(running->exe.s, running->path, now);
        }
    }
}

static bool rec_takes_window(const Config &c); // record.cpp

// Whether a game's window is recorded instead of the monitor: its own setting, else Config.window_capture, and only
// with a capture that can record a window.
static bool window_capture_for(const Config &cfg, const char *exe, const char *path)
{
    if (!rec_takes_window(cfg)) return false;
    if (audio_category_at(cfg, exe, path) != CAT_GAME) return false;
    for (i32 i = 0; i < cfg.app_count; i++)
        if (!strcmp(cfg.apps[i].exe.s, exe) && cfg.apps[i].rec.window) return cfg.apps[i].rec.window > 0;
    return cfg.window_capture;
}

// "<us>\t<text>\n" added to a log in the buffer folder (activity.tsv, focus.tsv).
static void buffer_log_append(const Path &file, const char *text)
{
    AcquireSRWLockExclusive(&g_activity_lock);
    HANDLE f = CreateFileW(file.s, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, 0);
    if (f != INVALID_HANDLE_VALUE) {
        char line[128];
        int n = snprintf(line, sizeof line, "%lld\t%s\n", (long long)now_us(), text);
        DWORD written;
        WriteFile(f, line, (DWORD)n, &written, 0);
        CloseHandle(f);
    } else {
        log_line("audio: couldn't write %ls (%d)", file.s, (int)GetLastError());
    }
    ReleaseSRWLockExclusive(&g_activity_lock);
}

// Games only, with no game in front and no game's window recorded: nothing is captured or kept.
static bool audio_waiting(const Config &cfg, bool game_front, bool game_window)
{
    return cfg.record_mode == RECORD_GAMES && !game_front && !game_window;
}

// Every 2 s: the game whose window is in front, else the last one played if it's still running, else any running
// game (the first by name), else the desktop. Changes are appended to activity.tsv. What is in front, whatever it
// is, goes to focus.tsv the same way, and to main as AE_FRONT for the Front window layer. And the window to record
// is kept up: the last game in front that has "capture window" on, for as long as that window is there and not
// minimised. While recording is off (keep.cpp) the game and the window are still worked out, for its settings and
// hotkeys, but nothing is written or logged; when it comes on, both files get a fresh line and the recorder's
// thread hears of the game afresh.
static void audio_tick_activity()
{
    const Config &cfg = g_aw.config;
    Str64 game = {};

    DWORD fg_pid = 0;
    HWND fg = GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &fg_pid);
    if (const char *stand_in = test_front_exe()) { // a test copy's stand-in for the program in front
        fg = 0, fg_pid = 0;
        for (i32 i = 0; i < g_aw.procs.count && !fg_pid; i++)
            if (!_stricmp(g_aw.procs.items[i].exe.s, stand_in)) fg_pid = g_aw.procs.items[i].pid;
    }
    const AudioProc *front = fg_pid ? procs_find(g_aw.procs, fg_pid) : 0;
    char front_path[MAX_PATH] = "";
    if (fg_pid) proc_image_path(fg_pid, front_path, sizeof front_path);

    // The window to record
    bool window_changed = false;
    {
        HWND want = g_aw.window;
        if (front && fg && window_capture_for(cfg, front->exe.s, front_path)) {
            want = fg;
            g_aw.window_exe = front->exe;
            str_set(g_aw.window_path, front_path);
        } else if (want && (!IsWindow(want) || IsIconic(want) || !window_capture_for(cfg, g_aw.window_exe.s, g_aw.window_path))) {
            want = 0; // gone, minimised, or not recorded any more (window_capture_for): the monitor again
        }
        if (want != g_aw.window) {
            g_aw.window = want;
            window_changed = true;
            Event e = {};
            e.kind = EV_AUDIO;
            e.a = AE_WINDOW;
            e.b = (i64)(intptr_t)want;
            event_post(e);
        }
    }

    // Recording on or off: Games only waits while no game is in front and no game's window is recorded
    bool game_front = front && audio_category_at(cfg, front->exe.s, front_path) == CAT_GAME && proc_counts(g_aw.procs, *front);
    keep_set(KEEP_WAITING, audio_waiting(cfg, game_front, g_aw.window != 0));
    bool kept = keep_on(), fresh = kept && !g_aw.kept, went_off = !kept && g_aw.kept;
    g_aw.kept = kept;
    if (window_changed && !g_aw.window) log_line("audio: recording the monitor");
    else if (window_changed) log_named("recording the window of %s", g_aw.window_exe.s);

    // focus.tsv: a line when the program in front changes (and a fresh one on start, when recording comes on, or
    // when the buffer moves)
    {
        Str64 focus = {};
        const char *name = strrchr(front_path, '\\');
        str_set(focus.s, name ? name + 1 : front_path);
        for (char *p = focus.s; *p; p++) *p = (char)tolower((u8)*p);
        Path file = path_join(cfg.buffer_dir, L"focus.tsv");
        if (went_off) {
            buffer_log_append(file, ""); // what was in front ends here
        } else if (kept && (fresh || !str_eq(focus.s, g_aw.focus.s) || wcscmp(file.s, g_aw.focus_file.s))) {
            SHCreateDirectoryExW(0, cfg.buffer_dir.s, 0);
            buffer_log_append(file, focus.s);
            g_aw.focus = focus;
            g_aw.focus_file = file;
            // For main's Front window layer: the app's display name, never its window title; Rekodr itself and
            // nothing in front are a gap
            Event e = {};
            e.kind = EV_AUDIO;
            e.a = AE_FRONT;
            e.b = now_us();
            if (focus.s[0] && !starts_with(focus.s, "rekodr")) audio_display_name(cfg, focus.s, e.text, sizeof e.text);
            event_post(e);
        }
    }

    const char *game_path = "";
    if (front && audio_category_at(cfg, front->exe.s, front_path) == CAT_GAME && proc_counts(g_aw.procs, *front)) {
        game = front->exe;
        game_path = front_path;
    } else {
        bool prev_running = false;
        const char *first = 0;
        for (i32 i = 0; i < cfg.app_count; i++) {
            const AppInfo &a = cfg.apps[i];
            if (app_category_in(cfg.apps, cfg.app_count, cfg.folders, cfg.folder_count, a.exe.s, a.path) != CAT_GAME) continue;
            bool running = false;
            for (i32 k = 0; k < g_aw.procs.count && !running; k++)
                running = !strcmp(g_aw.procs.items[k].exe.s, a.exe.s) && proc_counts(g_aw.procs, g_aw.procs.items[k]);
            if (!running) continue;
            if (str_eq(g_aw.game.s, a.exe.s)) prev_running = true;
            if (!first || strcmp(a.exe.s, first) < 0) first = a.exe.s;
        }
        if (prev_running) game = g_aw.game;
        else if (first) str_set(game.s, first);
        for (i32 i = 0; game.s[0] && i < cfg.app_count; i++)
            if (str_eq(cfg.apps[i].exe.s, game.s)) game_path = cfg.apps[i].path;
    }

    // Whether it is played in another process than last time (the one before ended, or only a helper of the same
    // exe is left): for an exe several games share, maybe another game. Asked before the early return below, so a
    // java that ends and another that starts between two looks are still told apart.
    bool new_run = false;
    u32 pid = 0;
    if (game.s[0]) {
        pid = front && str_eq(front->exe.s, game.s) && proc_counts(g_aw.procs, *front) ? front->pid : 0;
        for (i32 k = 0; k < g_aw.procs.count && !pid; k++)
            if (str_eq(g_aw.procs.items[k].exe.s, game.s) && proc_counts(g_aw.procs, g_aw.procs.items[k]))
                pid = g_aw.procs.items[k].pid;
        i32 r = -1;
        for (i32 i = 0; i < COUNT(g_aw.runs) && r < 0; i++)
            if (str_eq(g_aw.runs[i].exe.s, game.s)) r = i;
        const AudioProc *last = r >= 0 ? procs_find(g_aw.procs, g_aw.runs[r].pid) : 0;
        new_run = r < 0 || (pid && (!last || !str_eq(last->exe.s, game.s) || !proc_counts(g_aw.procs, *last)));
        if (new_run) {
            if (r < 0) r = g_aw.run_next, g_aw.run_next = (g_aw.run_next + 1) % COUNT(g_aw.runs);
            g_aw.runs[r].exe = game;
            g_aw.runs[r].pid = pid;
        } else {
            pid = g_aw.runs[r].pid;
        }
    }

    // A new process while recording was off is told when it comes on, so a shared exe's name is found afresh
    if (!kept && new_run) g_aw.run_unkept = true;
    if (fresh && g_aw.run_unkept) new_run = true, g_aw.run_unkept = false;

    Path file = path_join(cfg.buffer_dir, L"activity.tsv");
    if (went_off) buffer_log_append(file, ""); // the game played ends here
    // A fresh line on start, when recording comes on (and when the buffer moves) so the file always says what was on
    if (g_aw.activity_started && !fresh && !new_run && str_eq(game.s, g_aw.game.s) && !wcscmp(file.s, g_aw.activity_file.s))
        return;

    if (kept) {
        SHCreateDirectoryExW(0, cfg.buffer_dir.s, 0);
        buffer_log_append(file, game.s);
        if (g_aw.activity_started) {
            if (game.s[0]) {
                char name[128];
                audio_display_name(cfg, game.s, name, sizeof name);
                log_line("audio: playing %s", name);
            } else {
                log_line("audio: on the desktop");
            }
        }
    }
    g_aw.activity_started = true;
    g_aw.game = game;
    g_aw.activity_file = file;

    Event e = {};
    e.kind = EV_AUDIO;
    e.a = AE_GAME;
    // its process, whether that is a new one, and whether recording was on (what is known of it may be kept)
    e.b = (i64)pid | (new_run ? 1ll << 32 : 0) | (kept ? 1ll << 33 : 0);
    if (game.s[0]) snprintf(e.text, sizeof e.text, "%s	%s", game.s, game_path);
    event_post(e);
}

// The buffer folder moving (bufmove.cpp): the hold's number once every writer has stopped for it
static volatile LONG g_aw_held;

static DWORD WINAPI audio_watch_thread(void *)
{
    CoInitializeEx(0, COINIT_MULTITHREADED);
    bool was_paused = false;
    for (u64 tick = 0;; tick++) {
        if (g_aw.pending_set) {
            AcquireSRWLockExclusive(&g_aw.lock);
            memcpy(&g_aw.config, &g_aw.pending, sizeof g_aw.config);
            InterlockedExchange(&g_aw.pending_set, 0);
            ReleaseSRWLockExclusive(&g_aw.lock);
        }
        procs_snapshot(&g_aw.procs);
        // The buffer moving holds every writer: no streams and no activity or focus lines until it switched
        LONG hold = InterlockedCompareExchange(&g_buffer_hold, 0, 0);
        if (tick % 2 == 0 && !hold) audio_tick_activity();
        bool paused = !keep_on() || hold || away_apps(); // recording off, or nobody at the PC: no app audio, no mic
        if (paused && !was_paused) workers_stop_all();
        if (hold) InterlockedExchange(&g_aw_held, hold);
        // None after quitting, nor in a test copy unless it was started to record sound
        if (!paused && (!is_test_copy() || test_sound()) && WaitForSingleObject(g_aw.stop_event, 0) == WAIT_TIMEOUT)
            audio_tick_streams();
        was_paused = paused;
        HANDLE waits[2] = {g_aw.stop_event, g_aw.wake};
        if (WaitForMultipleObjects(2, waits, FALSE, hold ? 100 : 1000) == WAIT_OBJECT_0) break;
    }
    workers_stop_all();
    CoUninitialize();
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// The recorder's thread: the watcher runs in the recorder (record.cpp), which hands its events on to main.

// Hands the watcher a copy of the settings, and the streams under way the buffer folder.
static void audio_watch_config(const Config &config)
{
    AcquireSRWLockExclusive(&g_audio_folder.lock); // first: a stream the new settings start is in it
    g_audio_folder.dir = config.buffer_dir;
    ReleaseSRWLockExclusive(&g_audio_folder.lock);
    AcquireSRWLockExclusive(&g_aw.lock);
    memcpy(&g_aw.pending, &config, sizeof g_aw.pending);
    InterlockedExchange(&g_aw.pending_set, 1);
    ReleaseSRWLockExclusive(&g_aw.lock);
}

static void audio_start()
{
    InitializeSRWLock(&g_aw.lock);
    audio_watch_config(g_app.config);
    g_aw.stop_event = CreateEventW(0, TRUE, FALSE, 0);
    g_aw.wake = CreateEventW(0, FALSE, FALSE, 0);
    CHECK(g_aw.stop_event && g_aw.wake, "CreateEvent failed (%d)", (int)GetLastError());
    g_aw.thread = thread_start(audio_watch_thread, 0);
}

// The watcher looks now, not within the second
static void audio_wake()
{
    if (g_aw.thread) SetEvent(g_aw.wake);
}

// Stops every stream, letting each finish its last segment.
static void audio_stop()
{
    if (!g_aw.thread) return;
    SetEvent(g_aw.stop_event);
    WaitForSingleObject(g_aw.thread, INFINITE);
    CloseHandle(g_aw.thread);
    CloseHandle(g_aw.stop_event);
    CloseHandle(g_aw.wake);
    g_aw.thread = 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Main thread: Config changed

static void recorder_config_changed(); // record.cpp

// Call whenever Config changes and was saved (Options does; so does a new app heard): the streams' tracks follow it
// and the recorder's watcher reads config.ini again.
static void audio_config_changed()
{
    Audio &a = g_app.audio;
    for (i32 i = 0; i < a.stream_count; i++)
        a.streams[i].track = audio_track(g_app.config, a.streams[i].kind, a.streams[i].exe.s, a.streams[i].path);
    recorder_config_changed();
}

// ---------------------------------------------------------------------------------------------------------------
// The recorder's thread: the layer store (layers.cpp) is written here

// The Front window layer, held from the watcher's AE_FRONT
static const i64 AUDIO_STALL_US = 10000000; // the tick not run for this long: the PC slept or Rekodr stalled
struct AudioFront {
    i32  layer;      // the layer's id + 1, 0 until registered
    LONG closed;     // layers_closed() when its line was last held
    LONG offs;       // keep_offs() then
    bool told;       // the watcher has told a label
    bool held;       // its line was held, and stays held until layers_closed() or keep_offs() moves
    char label[64];  // the app in front, as last told
    i64  looked_us;  // the last tick
    i64  seen_us;    // layers_seen last written
};
static AudioFront g_front;

static void audio_front_hold(i64 at)
{
    if (!g_app.config.front_window || !keep_on()) return;
    if (!g_front.layer) g_front.layer = layer_register("Front window", LAYER_SPANS, 0, 0, 0, 0) + 1;
    g_front.closed = layers_closed();
    g_front.offs = keep_offs();
    g_front.held = layer_hold(g_front.layer - 1, at, g_front.label);
}

// Once a second: not run for a while (the PC slept, or Rekodr stalled), what was held ends where
// it was last seen; every 2 s the layers are told they are watched (layers_seen); a Front window line that was
// ended (layers_closed) while recording stayed on is held afresh. One ended by recording going off is held again
// by the watcher's AE_FRONT when it comes on.
static void audio_front_tick()
{
    i64 now = now_us();
    if (g_front.looked_us && now - g_front.looked_us > AUDIO_STALL_US) layers_close_held(g_front.looked_us);
    g_front.looked_us = now;
    if (now - g_front.seen_us >= 2000000) {
        layers_seen(now);
        g_front.seen_us = now;
    }
    if (g_front.told && layers_closed() != g_front.closed && keep_offs() == g_front.offs) audio_front_hold(now);
}

// The watcher's AE_FRONT: the app in front's line, unless it is the line held already.
static void audio_front_on(const Event &e)
{
    if (g_front.held && !strcmp(g_front.label, e.text) && layers_closed() == g_front.closed &&
        keep_offs() == g_front.offs)
        return;
    str_set(g_front.label, e.text);
    g_front.told = true;
    audio_front_hold(e.b);
}

// ---------------------------------------------------------------------------------------------------------------
// Main thread: what the recorder's watcher tells

// Whether a program is part of Windows: under the Windows folder (System32, SystemApps, ImmersiveControlPanel and
// the rest), in one of Windows' own packages in WindowsApps (published by Microsoft Windows: "_cw5n1h2txyewy"), or
// the WebView2 runtime (msedgewebview2.exe, wherever it is installed: apps' web pages play sound through it).
// Store apps by Microsoft Corporation, such as Xbox or PowerShell, are not.
static bool windows_own_exe(const char *path, const char *windir)
{
    // Both lower case, with back slashes
    char low[MAX_PATH], win[MAX_PATH];
    auto fold = [](const char *from, char *to) {
        size_t i = 0;
        for (; from[i] && i + 1 < MAX_PATH; i++) to[i] = from[i] == '/' ? '\\' : (char)tolower((unsigned char)from[i]);
        to[i] = 0;
        return i;
    };
    fold(path, low);
    size_t n = fold(windir, win);
    if (n && !strncmp(low, win, n) && low[n] == '\\') return true;
    const char *name = strrchr(low, '\\');
    if (!strcmp(name ? name + 1 : low, "msedgewebview2.exe")) return true;
    const char *apps = strstr(low, "\\windowsapps\\");
    return apps && strstr(apps, "_cw5n1h2txyewy\\");
}

// windows_own_exe for this PC's Windows folder.
static bool windows_own_exe(const char *path)
{
    static char windir[MAX_PATH];
    if (!windir[0] && !GetWindowsDirectoryA(windir, sizeof windir)) windir[0] = 0;
    return path[0] && windows_own_exe(path, windir);
}

static void audio_on_event(const Event &e)
{
    Audio &a = g_app.audio;
    switch ((AudioEventKind)e.a) {
    case AE_STARTED: {
        // There are as many workers as slots here, so this only fails if events were dropped.
        if (a.stream_count == COUNT(a.streams)) break;
        AudioLive *s = &a.streams[a.stream_count++];
        *s = {};
        s->id = (u32)(e.b & 0xffffffff);
        s->kind = (AudioKind)(e.b >> 32);
        split_exe_path(e.text, &s->exe, s->path, sizeof s->path);
        s->track = audio_track(g_app.config, s->kind, s->exe.s, s->path);
        break;
    }
    case AE_STOPPED:
        for (i32 i = 0; i < a.stream_count; i++) {
            if (a.streams[i].id != (u32)e.b) continue;
            memmove(&a.streams[i], &a.streams[i + 1], (a.stream_count - i - 1) * sizeof a.streams[0]);
            a.stream_count--;
            break;
        }
        break;
    case AE_HEARD: {
        if (!keep_on()) break; // nothing about apps is kept while recording is off
        Str64 exe;
        char path[MAX_PATH];
        split_exe_path(e.text, &exe, path, sizeof path);
        // Windows' own programs (the taskbar's search, the touch keyboard, Explorer) never join the list: never
        // in New, never looked up
        bool known = false;
        for (i32 i = 0; i < g_app.config.app_count && !known; i++) known = str_eq(g_app.config.apps[i].exe.s, exe.s);
        if (!known && windows_own_exe(path)) break;
        i32 before = g_app.config.app_count;
        AppInfo *app = config_app(&g_app.config, exe.s); // a new one is CAT_NONE: shown as new in Options
        if (!app) break; // the table is full
        app->last_heard_us = e.b;
        bool moved = path[0] && strcmp(app->path, path);
        if (moved && is_java_exe(exe.s) && app->desc.s[0]) { // a game's name, unless it is the old Java's own
            char own[128];
            exe_description(app->path, own, sizeof own);
            if (strcmp(app->desc.s, own)) gamedb_untold_put(exe.s, app->desc.s);
        }
        if (path[0]) str_set(app->path, path);
        if (moved || (path[0] && g_app.config.app_count != before)) // its name can differ where it runs from now
            exe_description(app->path, app->desc.s, sizeof app->desc.s);
        // A launcher or chat app: sorted by FIRST_APPS. Else a known game: its name, and sorted.
        bool named = (g_app.config.app_count != before && first_app_sort(app)) ||
                     ((moved || g_app.config.app_count != before) && gamedb_name_app(app));
        bool added = g_app.config.app_count != before;
        if (added) log_line("audio: new app heard: %s", exe.s);
        if (!added && !moved && !named) break;
        config_save(g_app.config, g_app.paths); // folder rules decide by where it runs from, so keep it
        audio_config_changed();                 // the watcher detects games by it
        break;
    }
    case AE_GAME: {
        Str64 exe;
        char path[MAX_PATH];
        split_exe_path(e.text, &exe, path, sizeof path);
        a.game = exe;
        a.game_pid = (u32)(e.b & 0xffffffff);
        // Recording on when the watcher looked and still: the game may be listed, named and get a session. Off,
        // only its settings and hotkeys follow it.
        bool kept = ((e.b >> 33) & 1) && keep_on();
        bool listed = false;
        for (i32 i = 0; exe.s[0] && i < g_app.config.app_count && !listed; i++) listed = str_eq(g_app.config.apps[i].exe.s, exe.s);
        if (kept && exe.s[0] && !listed && path[0] && !windows_own_exe(path)) {
            // A game by its folder that has made no sound yet: listed now, so it is named and gets a session
            AppInfo *app = config_app(&g_app.config, exe.s);
            if (app) {
                str_set(app->path, path);
                exe_description(app->path, app->desc.s, sizeof app->desc.s);
                if (!first_app_sort(app)) gamedb_name_app(app);
                log_line("audio: new app in front: %s", exe.s);
                config_save(g_app.config, g_app.paths);
                audio_config_changed();
            }
        } else if (kept) {
            // An exe several games share (javaw.exe) is whichever one is running now, so ask while it is. In a new
            // process its last game's name is put away first: it may be another game.
            for (i32 i = 0; exe.s[0] && i < g_app.config.app_count; i++) {
                AppInfo *app = &g_app.config.apps[i];
                if (!str_eq(app->exe.s, exe.s)) continue;
                if ((e.b >> 32) & 1) gamedb_new_run(app);
                if (gamedb_name_app(app)) {
                    config_save(g_app.config, g_app.paths);
                    audio_config_changed();
                }
            }
        }
        recorder_settings_changed(); // a game can have its own recording settings
        sessions_on_game(kept ? exe.s : "");
        break;
    }
    case AE_WINDOW:
        a.window = (u64)e.b;
        recorder_settings_changed(); // a new capture, of that window or of the monitor
        break;
    case AE_RESET: a.stream_count = 0; break;
    default: break;
    }
}
