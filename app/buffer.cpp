// Reading the buffer's index from disk into a BufferIdx, for saves and the timeline.
//
// The format:
//
//   buffer\video\<run>\v_00000.mkv ...  one folder per capture (a new one after the lock screen etc.)
//                      list.csv       "v_00000.mkv,0.000000,2.000000" per finished segment (the segment muxer's)
//                      anchor.txt     wall-clock us of the run's first frame, and the run's fps: "<us> <fps>"
//   buffer\audio\<stream>\a_00000.mka one folder per app audio stream (or the mic), Opus, 10 s segments
//                      list.csv       as above, seconds from the stream's start
//                      meta.json      {"kind":"app","exe":"spotify.exe","pid":1,"start_us":...}
//   buffer\activity.tsv               "us<TAB>exe" per change of the game being played (empty exe = desktop)
//   buffer\focus.tsv                  "us<TAB>exe" per change of the program in front, whatever it is
//
// Every time is wall-clock us, so video and every audio stream line up. Files are only read here: the recorder may be
// writing them right now. The pruner (recorder.cpp) and Delete footage (erase.cpp) change them.

struct ScratchFile { u32 num; u64 size; i64 written_us; char name[20]; };
struct ScratchDir  { char name[128]; };

// buffer_read's working memory, on the heap and grown as needed; buffer_read may run on two threads at once.
struct BufferScratch {
    ScratchFile *files;
    i32          file_count, file_cap;
    ListLine    *lines;
    i32          line_count, line_cap;
    ScratchDir  *dirs;
    i32          dir_count, dir_cap;
};

static int cmp_file(const void *a, const void *b)
{
    u32 x = ((const ScratchFile *)a)->num, y = ((const ScratchFile *)b)->num;
    return x < y ? -1 : x > y;
}
static int cmp_dir(const void *a, const void *b)
{
    return strcmp(((const ScratchDir *)a)->name, ((const ScratchDir *)b)->name);
}

// The sub-folders of `dir`, sorted by name (run and stream folders are named by start time).
static void list_dirs(const Path &dir, BufferScratch *s)
{
    s->dir_count = 0;
    Path pattern = path_join(dir, L"*");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pattern.s, FindExInfoBasic, &fd, FindExSearchNameMatch, 0, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        if (!buf_grow(s->dirs, s->dir_cap, s->dir_count + 1)) break;
        wide_to_utf8(fd.cFileName, s->dirs[s->dir_count].name, COUNT(s->dirs[0].name));
        s->dir_count++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    qsort(s->dirs, s->dir_count, sizeof s->dirs[0], cmp_dir);
}

static volatile LONG g_buf_listed; // files list_media has listed, for the tests

// The numbered media files (`ext` like L"*.mkv") in `dir`, sorted by number.
static void list_media(const Path &dir, const wchar_t *ext, BufferScratch *s)
{
    s->file_count = 0;
    Path pattern = path_join(dir, ext);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pattern.s, FindExInfoBasic, &fd, FindExSearchNameMatch, 0, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!buf_grow(s->files, s->file_cap, s->file_count + 1)) break;
        ScratchFile *f = &s->files[s->file_count];
        wide_to_utf8(fd.cFileName, f->name, COUNT(f->name));
        if (!seg_number(f->name, &f->num)) continue;
        f->size = ((u64)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        i64 t = ((i64)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
        f->written_us = (t - 116444736000000000LL) / 10;
        s->file_count++;
        InterlockedIncrement(&g_buf_listed);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    qsort(s->files, s->file_count, sizeof s->files[0], cmp_file);
}

static const ScratchFile *find_file(const BufferScratch *s, u32 num)
{
    ScratchFile key = {num};
    return (const ScratchFile *)bsearch(&key, s->files, s->file_count, sizeof key, cmp_file);
}

static const ListLine *find_line(const BufferScratch *s, u32 num)
{
    ListLine key = {num};
    return (const ListLine *)bsearch(&key, s->lines, s->line_count, sizeof key, list_line_cmp);
}

// Reads a small text file whole into `buf` (cut to fit). Returns false if it isn't there.
static bool read_small(const Path &p, char *buf, i32 cap)
{
    buf[0] = 0;
    FILE *f = _wfopen(p.s, L"rb");
    if (!f) return false;
    size_t n = fread(buf, 1, cap - 1, f);
    buf[n] = 0;
    fclose(f);
    return true;
}

// The value after "key": in a flat JSON object, as text (strings without their quotes). Enough for meta.json,
// which Rekodr writes itself.
static bool json_field(const char *json, const char *key, char *out, i32 cap)
{
    char pat[80];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *k = strstr(json, pat);
    if (!k) return false;
    const char *v = strchr(k + strlen(pat), ':');
    if (!v) return false;
    v++;
    while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
    i32 n = 0;
    if (*v == '"') {
        for (v++; *v && *v != '"'; v++) {
            if (*v == '\\' && v[1]) v++;
            if (n + 1 < cap) out[n++] = *v;
        }
    } else {
        while (*v && *v != ',' && *v != '}' && *v != ' ' && *v != '\r' && *v != '\n' && n + 1 < cap) out[n++] = *v++;
    }
    out[n] = 0;
    return true;
}

static bool file_mtime_us(const Path &p, i64 *out)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(p.s, GetFileExInfoStandard, &a)) return false;
    *out = filetime_to_us(a.ftLastWriteTime);
    return true;
}

// When list.csv in `dir` was last written and how long it is; 0 and 0 when it isn't there.
static void list_stamp(const Path &dir, i64 *written_us, i64 *bytes)
{
    *written_us = *bytes = 0;
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(path_join(dir, L"list.csv").s, GetFileExInfoStandard, &a)) return;
    *written_us = filetime_to_us(a.ftLastWriteTime);
    *bytes = ((i64)a.nFileSizeHigh << 32) | a.nFileSizeLow;
}

static bool file_exists(const Path &dir, const char *name)
{
    wchar_t w[64];
    utf8_to_wide(name, w, COUNT(w));
    return path_exists(path_join(dir, w).s);
}

static Path sub_dir(const Path &dir, const char *name)
{
    wchar_t w[128];
    utf8_to_wide(name, w, COUNT(w));
    return path_join(dir, w);
}

static int cmp_run(const void *a, const void *b)
{
    i64 x = ((const VideoRun *)a)->anchor_us, y = ((const VideoRun *)b)->anchor_us;
    return x < y ? -1 : x > y;
}

// Reads run `i`'s segments (its list.csv lines whose files are there) onto the end of b->segs.
static void read_run(const Path &video_dir, BufferIdx *b, i32 i, BufferScratch *s)
{
    VideoRun *r = &b->runs[i];
    Path run_dir = sub_dir(video_dir, r->name);
    list_stamp(run_dir, &r->list_written_us, &r->list_bytes);
    list_media(run_dir, L"v_*.mkv", s); // the masters, not p_ files
    s->line_count = list_read(run_dir, s->lines, s->line_cap, &b->unread, 0, &r->list_used);
    if (r->list_written_us > b->video_written_us) b->video_written_us = r->list_written_us;
    r->first_seg = b->seg_count;
    for (i32 l = 0; l < s->line_count; l++) {
        const ListLine *line = &s->lines[l];
        const ScratchFile *file = find_file(s, line->num);
        if (!file) continue; // pruned, its line stays in list.csv
        if (!buf_grow(b->segs, b->seg_cap, b->seg_count + 1)) break;
        VideoSeg *v = &b->segs[b->seg_count++];
        v->start_us = r->anchor_us + secs_to_us(line->start);
        v->end_us = r->anchor_us + secs_to_us(line->end);
        v->inpoint = line->start;
        v->outpoint = line->end;
        v->size = file->size;
        v->run = i;
        str_set(v->name, file->name);
    }
    r->seg_count = b->seg_count - r->first_seg;
}

static void video_span(BufferIdx *b)
{
    if (!b->seg_count) return;
    b->oldest_us = b->segs[0].start_us;
    b->newest_us = b->segs[b->seg_count - 1].end_us;
}

// With no video at all, the span is the sound's, so a buffer of sound alone can be played. A segment still being
// written counts from its start.
static void sound_span(BufferIdx *b)
{
    if (b->seg_count) return;
    for (i32 i = 0; i < b->audio_seg_count; i++) {
        const AudioSeg &a = b->audio_segs[i];
        i64 end = a.end_us ? a.end_us : a.start_us;
        if (!b->oldest_us || a.start_us < b->oldest_us) b->oldest_us = a.start_us;
        if (end > b->newest_us) b->newest_us = end;
    }
}

static void read_video(const Path &video_dir, BufferIdx *b, BufferScratch *s)
{
    list_dirs(video_dir, s);
    for (i32 d = 0; d < s->dir_count && buf_grow(b->runs, b->run_cap, b->run_count + 1); d++) {
        wchar_t wname[128];
        utf8_to_wide(s->dirs[d].name, wname, COUNT(wname));
        i32 fps;
        i64 anchor = run_anchor(path_join(video_dir, wname), &fps);
        if (!anchor) {
            if (dir_file_unread(path_join(video_dir, wname), L"anchor.txt")) b->unread = true;
            continue;
        }
        VideoRun *r = &b->runs[b->run_count++];
        *r = {};
        str_set(r->name, s->dirs[d].name);
        r->anchor_us = anchor;
        r->fps = fps;
    }
    // In anchor order, runs' segments come out oldest first without a global sort. A run can start a moment before
    // the previous one ends (a recorder restart); saving trims that overlap.
    qsort(b->runs, b->run_count, sizeof b->runs[0], cmp_run);
    for (i32 i = 0; i < b->run_count; i++) read_run(video_dir, b, i, s);
    video_span(b);
}

// A read since the last one looks at the list.csv of every folder only each BUF_SWEEP_US; between those, only at the
// folders being recorded into: the newest video run, a sound stream with a segment being written, and any whose list
// changed in the last BUF_HOT_US. Of a list that grew, only the lines it gained are read, each file looked up by
// name, unless there are more than BUF_TAIL_MAX. On a network drive every look is a round trip, and a folder holds
// thousands of files.
static const i64 BUF_SWEEP_US = 60 * 1000000LL, BUF_HOT_US = 120 * 1000000LL;
enum { BUF_TAIL_MAX = 256 };

// Run i's segments its list.csv gained since list_used, onto the end of b->segs after the run's segments from the last
// read. False when there are too many to look up one by one: the caller reads the run whole.
static bool read_run_since(const Path &video_dir, BufferIdx *b, i32 i, BufferScratch *s)
{
    VideoRun *r = &b->runs[i];
    Path run_dir = sub_dir(video_dir, r->name);
    i64 used;
    s->line_count = list_read(run_dir, s->lines, s->line_cap, &b->unread, r->list_used, &used);
    if (used < 0 || s->line_count > BUF_TAIL_MAX) return false;
    u32 last = 0;
    bool any = r->seg_count > 0 && seg_number(b->segs[r->first_seg + r->seg_count - 1].name, &last);
    for (i32 l = 0; l < s->line_count; l++) {
        const ListLine *line = &s->lines[l];
        if (any && line->num <= last) continue;
        wchar_t w[32];
        utf8_to_wide(line->name, w, COUNT(w));
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (!GetFileAttributesExW(path_join(run_dir, w).s, GetFileExInfoStandard, &a)) continue; // pruned already
        if (!buf_grow(b->segs, b->seg_cap, b->seg_count + 1)) return false;
        VideoSeg *v = &b->segs[b->seg_count++];
        v->start_us = r->anchor_us + secs_to_us(line->start);
        v->end_us = r->anchor_us + secs_to_us(line->end);
        v->inpoint = line->start;
        v->outpoint = line->end;
        v->size = ((u64)a.nFileSizeHigh << 32) | a.nFileSizeLow;
        v->run = i;
        str_set(v->name, line->name);
        r->seg_count++;
        last = line->num, any = true;
    }
    r->list_used = used;
    return true;
}

// Fills the index from `prev`, re-reading only the runs whose list.csv changed and the new ones. Pruned segments and
// run folders that are gone are left out. False when it couldn't (no memory, or more pruned than is worth checking
// one by one), and a full read is needed.
static bool read_video_since(const Path &video_dir, const BufferIdx &prev, BufferIdx *b, BufferScratch *s, bool sweep)
{
    // The pruner deletes the oldest footage first, and its lines stay in list.csv: prev's segments before the first
    // whose file is still there are gone.
    i32 gone = 0;
    while (gone < prev.seg_count &&
           !file_exists(sub_dir(video_dir, prev.runs[prev.segs[gone].run].name), prev.segs[gone].name))
        if (++gone == 4096) return false;
    list_dirs(video_dir, s);
    for (i32 d = 0; d < s->dir_count; d++) {
        if (!buf_grow(b->runs, b->run_cap, b->run_count + 1)) return false;
        i32 p = 0;
        while (p < prev.run_count && strcmp(prev.runs[p].name, s->dirs[d].name)) p++;
        VideoRun *r = &b->runs[b->run_count];
        if (p < prev.run_count) *r = prev.runs[p];
        else {
            i32 fps;
            i64 anchor = run_anchor(sub_dir(video_dir, s->dirs[d].name), &fps);
            if (!anchor) continue;
            *r = {};
            str_set(r->name, s->dirs[d].name);
            r->anchor_us = anchor;
            r->fps = fps;
            r->first_seg = -1; // nothing to take from prev
        }
        b->run_count++;
    }
    qsort(b->runs, b->run_count, sizeof b->runs[0], cmp_run);
    i64 now = now_us();
    for (i32 i = 0; i < b->run_count; i++) {
        VideoRun *r = &b->runs[i];
        // Only the run being recorded grows: the newest, or one whose list changed lately. The others lose only their
        // oldest segments, to the pruner, which `gone` has.
        i64 written = r->list_written_us, bytes = r->list_bytes;
        if (r->first_seg < 0 || sweep || i == b->run_count - 1 || now - r->changed_us < BUF_HOT_US)
            list_stamp(sub_dir(video_dir, r->name), &written, &bytes);
        bool grew = written != r->list_written_us || bytes != r->list_bytes;
        if (r->first_seg < 0 || (grew && bytes <= r->list_bytes)) { // new, or its list written anew
            read_run(video_dir, b, i, s);
            r->changed_us = now;
            if (r->list_written_us > b->video_written_us) b->video_written_us = r->list_written_us;
            continue;
        }
        if (r->first_seg < gone) {
            i32 cut = gone - r->first_seg < r->seg_count ? gone - r->first_seg : r->seg_count;
            r->first_seg += cut;
            r->seg_count -= cut;
        }
        if (!buf_grow(b->segs, b->seg_cap, b->seg_count + r->seg_count)) return false;
        memcpy(&b->segs[b->seg_count], &prev.segs[r->first_seg], r->seg_count * sizeof(VideoSeg));
        for (i32 k = 0; k < r->seg_count; k++) b->segs[b->seg_count + k].run = i;
        r->first_seg = b->seg_count;
        b->seg_count += r->seg_count;
        if (grew) {
            r->list_written_us = written, r->list_bytes = bytes, r->changed_us = now;
            if (!read_run_since(video_dir, b, i, s)) {
                b->seg_count = r->first_seg;
                read_run(video_dir, b, i, s);
            }
        }
        if (r->list_written_us > b->video_written_us) b->video_written_us = r->list_written_us;
    }
    video_span(b);
    return true;
}

// Reads the segments of the stream at b->streams[b->stream_count], in `dir`, onto the end of b->audio_segs.
static void read_stream(const Path &dir, BufferIdx *b, BufferScratch *s)
{
    AudioStreamInfo *st = &b->streams[b->stream_count];
    list_stamp(dir, &st->list_written_us, &st->list_bytes);
    list_media(dir, L"*.mka", s);
    s->line_count = list_read(dir, s->lines, s->line_cap, 0, 0, &st->list_used);
    st->first_seg = b->audio_seg_count;
    i64 next_start = 0; // offset from the stream start
    for (i32 f = 0; f < s->file_count; f++) {
        if (!buf_grow(b->audio_segs, b->audio_seg_cap, b->audio_seg_count + 1)) break;
        const ScratchFile *file = &s->files[f];
        const ListLine *line = find_line(s, file->num);
        // Unlisted and not written for a minute: left by an ffmpeg that was killed (a live one flushes every
        // second and starts a new file every 10 s). It's often empty, and ffmpeg can't open it.
        if (!line && now_us() - file->written_us > 60 * 1000000LL) continue;
        AudioSeg *a = &b->audio_segs[b->audio_seg_count++];
        *a = {};
        str_set(a->name, file->name);
        a->size = file->size;
        if (line) {
            a->start_us = st->start_us + secs_to_us(line->start);
            a->end_us = st->start_us + secs_to_us(line->end);
            next_start = secs_to_us(line->end);
        } else {
            a->start_us = st->start_us + next_start; // not listed yet: the one being written
            a->open = true;
        }
    }
    // An unlisted file before the last one means ffmpeg died mid-segment: keep only the segments after it,
    // which run on contiguously to the end.
    i32 last_open = -1;
    for (i32 k = st->first_seg; k < b->audio_seg_count; k++) if (b->audio_segs[k].open) last_open = k;
    if (last_open >= 0 && last_open + 1 != b->audio_seg_count) {
        i32 keep = b->audio_seg_count - (last_open + 1);
        memmove(&b->audio_segs[st->first_seg], &b->audio_segs[last_open + 1], keep * sizeof(AudioSeg));
        b->audio_seg_count = st->first_seg + keep;
    }
    st->seg_count = b->audio_seg_count - st->first_seg;
}

// Reads the stream in folder `name` (meta.json and its segments) onto the end of the index; one that isn't
// readable is left out. False when the index has no room for another stream.
static bool read_stream_new(const Path &audio_dir, const char *name, BufferIdx *b, BufferScratch *s)
{
    if (!buf_grow(b->streams, b->stream_cap, b->stream_count + 1)) return false;
    Path dir = sub_dir(audio_dir, name);
    char json[2048], kind[32], exe[64], num[32];
    if (!read_small(path_join(dir, L"meta.json"), json, sizeof json)) return true;
    if (!json_field(json, "kind", kind, sizeof kind) || !json_field(json, "exe", exe, sizeof exe) ||
        !json_field(json, "start_us", num, sizeof num))
        return true;
    AudioStreamInfo *st = &b->streams[b->stream_count];
    *st = {};
    str_set(st->dir, name);
    for (char *c = exe; *c; c++) *c = (char)tolower((u8)*c);
    str_set(st->exe, exe);
    st->mic = !strcmp(kind, "mic");
    st->start_us = strtoll(num, 0, 10);
    if (json_field(json, "pid", num, sizeof num)) st->pid = (u32)strtoul(num, 0, 10);
    json_field(json, "path", st->path, sizeof st->path);
    json_field(json, "device", st->device, sizeof st->device);
    read_stream(dir, b, s);
    b->stream_count++;
    return true;
}

static void read_audio(const Path &audio_dir, BufferIdx *b, BufferScratch *s)
{
    list_dirs(audio_dir, s);
    for (i32 d = 0; d < s->dir_count; d++)
        if (!read_stream_new(audio_dir, s->dirs[d].name, b, s)) break;
}

// The segments the stream at b->streams[b->stream_count] gained since list_used, its list.csv now `written` and
// `bytes`, onto the end of b->audio_segs after its segments from the last read; then the one being written, the next
// file, which `open` was before if it's given. False when that isn't the way to read it (more lines than are worth
// looking up one by one, or files that don't follow on): the caller reads the stream whole.
static bool read_stream_since(const Path &dir, BufferIdx *b, BufferScratch *s, const AudioSeg *open, i64 written,
                              i64 bytes)
{
    AudioStreamInfo *st = &b->streams[b->stream_count];
    i64 used;
    s->line_count = list_read(dir, s->lines, s->line_cap, 0, st->list_used, &used);
    if (used < 0 || s->line_count > BUF_TAIL_MAX) return false;
    u32 next = 0;
    bool known = false; // what the next one's number is
    i64 next_start = 0; // offset from the stream start
    if (st->seg_count) {
        const AudioSeg &last = b->audio_segs[st->first_seg + st->seg_count - 1];
        known = seg_number(last.name, &next);
        next++;
        next_start = last.end_us - st->start_us;
    }
    if (open) known = seg_number(open->name, &next);
    i64 now = now_us();
    for (i32 l = 0; l < s->line_count; l++) {
        const ListLine *line = &s->lines[l];
        if (known && line->num != next) return false;
        wchar_t w[32];
        utf8_to_wide(line->name, w, COUNT(w));
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (!GetFileAttributesExW(path_join(dir, w).s, GetFileExInfoStandard, &a)) return false;
        if (!buf_grow(b->audio_segs, b->audio_seg_cap, b->audio_seg_count + 1)) return false;
        AudioSeg *seg = &b->audio_segs[b->audio_seg_count++];
        *seg = {};
        str_set(seg->name, line->name);
        seg->size = ((u64)a.nFileSizeHigh << 32) | a.nFileSizeLow;
        seg->start_us = st->start_us + secs_to_us(line->start);
        seg->end_us = st->start_us + secs_to_us(line->end);
        next = line->num + 1, known = true;
        next_start = secs_to_us(line->end);
    }
    // The one being written, as read_stream takes it: unlisted, and written in the last minute
    if (known) {
        wchar_t w[32];
        WIN32_FILE_ATTRIBUTE_DATA a;
        swprintf(w, COUNT(w), L"a_%05u.mka", next);
        if (GetFileAttributesExW(path_join(dir, w).s, GetFileExInfoStandard, &a)) {
            swprintf(w, COUNT(w), L"a_%05u.mka", next + 1);
            if (path_exists(path_join(dir, w).s)) return false; // an unlisted one before the last
            if (now - filetime_to_us(a.ftLastWriteTime) <= 60 * 1000000LL) {
                if (!buf_grow(b->audio_segs, b->audio_seg_cap, b->audio_seg_count + 1)) return false;
                AudioSeg *seg = &b->audio_segs[b->audio_seg_count++];
                *seg = {};
                snprintf(seg->name, sizeof seg->name, "a_%05u.mka", next);
                seg->size = ((u64)a.nFileSizeHigh << 32) | a.nFileSizeLow;
                seg->start_us = st->start_us + next_start;
                seg->open = true;
            }
        }
    }
    st->list_used = used;
    st->list_written_us = written, st->list_bytes = bytes, st->changed_us = now;
    st->seg_count = b->audio_seg_count - st->first_seg;
    return true;
}

// Fills the index from `prev`, re-reading only the streams whose list.csv changed or that were being written, and
// the new ones. Pruned segments and stream folders that are gone are left out. False only without memory. b's video
// is read.
static bool read_audio_since(const Path &audio_dir, const BufferIdx &prev, BufferIdx *b, BufferScratch *s, bool sweep)
{
    // The pruner deletes the oldest files first, video and sound alike: no segment that ends after the oldest video
    // still there is gone. With no video, every stream's are looked at.
    i64 kept_after = b->seg_count ? b->segs[0].end_us : INT64_MAX, now = now_us();
    list_dirs(audio_dir, s);
    i32 j = 0; // prev's streams are in folder order too
    for (i32 d = 0; d < s->dir_count; d++) {
        const char *name = s->dirs[d].name;
        while (j < prev.stream_count && strcmp(prev.streams[j].dir, name) < 0) j++; // its folder is gone
        if (j == prev.stream_count || strcmp(prev.streams[j].dir, name)) {
            i32 had = b->stream_count;
            if (!read_stream_new(audio_dir, name, b, s)) break;
            if (b->stream_count > had) b->streams[had].changed_us = now;
            continue;
        }
        const AudioStreamInfo &ps = prev.streams[j++];
        if (!buf_grow(b->streams, b->stream_cap, b->stream_count + 1)) return false;
        Path dir = sub_dir(audio_dir, name);
        AudioStreamInfo *st = &b->streams[b->stream_count];
        *st = ps;
        const AudioSeg *old = &prev.audio_segs[ps.first_seg];
        const AudioSeg *open = ps.seg_count && old[ps.seg_count - 1].open ? &old[ps.seg_count - 1] : 0;
        i64 written = ps.list_written_us, bytes = ps.list_bytes;
        if (open || sweep || now - ps.changed_us < BUF_HOT_US) list_stamp(dir, &written, &bytes);
        bool grew = written != ps.list_written_us || bytes != ps.list_bytes;
        if (grew && bytes <= ps.list_bytes) { // written anew
            read_stream(dir, b, s);
            st->changed_us = now;
            b->stream_count++;
            continue;
        }
        // Pruned oldest first, its lines staying in list.csv
        i32 gone = 0;
        if (sweep || (ps.seg_count && old[0].end_us <= kept_after))
            while (gone < ps.seg_count && !file_exists(dir, old[gone].name)) gone++;
        // The one being written: taken again from the list once it's in it; else kept while it's still written
        i32 n = ps.seg_count - gone - (open && gone < ps.seg_count ? 1 : 0);
        if (!buf_grow(b->audio_segs, b->audio_seg_cap, b->audio_seg_count + n + 1)) return false;
        memcpy(&b->audio_segs[b->audio_seg_count], &old[gone], n * sizeof(AudioSeg));
        st->first_seg = b->audio_seg_count;
        st->seg_count = n;
        b->audio_seg_count += n;
        if (grew) {
            if (!read_stream_since(dir, b, s, open, written, bytes)) {
                b->audio_seg_count = st->first_seg;
                read_stream(dir, b, s);
                st->changed_us = now;
            }
        } else if (open && gone < ps.seg_count) {
            wchar_t w[32];
            utf8_to_wide(open->name, w, COUNT(w));
            WIN32_FILE_ATTRIBUTE_DATA a;
            if (GetFileAttributesExW(path_join(dir, w).s, GetFileExInfoStandard, &a) &&
                now - filetime_to_us(a.ftLastWriteTime) <= 60 * 1000000LL) {
                AudioSeg *seg = &b->audio_segs[b->audio_seg_count++];
                *seg = *open;
                seg->size = ((u64)a.nFileSizeHigh << 32) | a.nFileSizeLow;
                st->seg_count++;
            }
        }
        b->stream_count++;
    }
    return true;
}

static void read_activity(const Path &buffer_dir, BufferIdx *b)
{
    FILE *f = _wfopen(path_join(buffer_dir, L"activity.tsv").s, L"rb");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        char *end = 0;
        i64 us = strtoll(line, &end, 10);
        if (end == line) continue;
        if (b->activity_count == COUNT(b->activity)) {
            // Only the recent past matters for saves: drop the older half.
            i32 half = COUNT(b->activity) / 2;
            memmove(b->activity, b->activity + half, (COUNT(b->activity) - half) * sizeof b->activity[0]);
            b->activity_count -= half;
        }
        ActivityEntry *e = &b->activity[b->activity_count++];
        e->us = us;
        str_set(e->exe, trim(tab + 1));
    }
    fclose(f);
}

// Zeroing only the counts and header: the arrays are big and every entry used is written whole.
static void idx_clear(BufferIdx *b)
{
    b->run_count = b->seg_count = b->stream_count = b->audio_seg_count = b->activity_count = 0;
    b->oldest_us = b->newest_us = b->video_written_us = 0;
    b->unread = false;
}

// Fills `b` from the buffer folder. With `prev`, an index of the same folder read before, only what changed since is
// read (a full read when something was pruned or a folder went away); *full says which it was. Returns false only if
// the working memory couldn't be had; an empty or missing buffer is just an empty index.
static bool buffer_read(const Path &buffer_dir, BufferIdx *b, const BufferIdx *prev = 0, bool *full = 0)
{
    idx_clear(b);
    BufferScratch scratch = {}, *s = &scratch;
    Path video = path_join(buffer_dir, L"video"), audio = path_join(buffer_dir, L"audio");
    i64 now = now_us();
    bool sweep = prev && (now - prev->swept_us >= BUF_SWEEP_US || now < prev->swept_us);
    bool whole = !prev || !read_video_since(video, *prev, b, s, sweep) || !read_audio_since(audio, *prev, b, s, sweep);
    if (!whole) b->swept_us = sweep ? now : prev->swept_us;
    if (whole) {
        idx_clear(b);
        b->swept_us = now;
        read_video(video, b, s);
        read_audio(audio, b, s);
    }
    sound_span(b);
    read_activity(buffer_dir, b);
    free(s->files);
    free(s->lines);
    free(s->dirs);
    if (full) *full = whole;
    return true;
}

// Fills `b` with the webcam's footage (<buffer>\cam, in the video's format): runs and segments only.
static void buffer_read_cam(const Path &buffer_dir, BufferIdx *b)
{
    idx_clear(b);
    BufferScratch scratch = {}, *s = &scratch;
    read_video(path_join(buffer_dir, L"cam"), b, s);
    free(s->files);
    free(s->lines);
    free(s->dirs);
}

// Lets go of an index's arrays, leaving it empty.
static void buffer_idx_free(BufferIdx *b)
{
    free(b->runs);
    free(b->segs);
    free(b->streams);
    free(b->audio_segs);
    b->runs = 0;
    b->segs = 0;
    b->streams = 0;
    b->audio_segs = 0;
    b->run_cap = b->seg_cap = b->stream_cap = b->audio_seg_cap = 0;
    idx_clear(b);
}

// Copies the entries `src` uses into `dst`, growing its arrays as needed (left empty if memory runs out).
static void buffer_idx_copy(BufferIdx *dst, const BufferIdx *src)
{
    if (!buf_grow(dst->runs, dst->run_cap, src->run_count) || !buf_grow(dst->segs, dst->seg_cap, src->seg_count) ||
        !buf_grow(dst->streams, dst->stream_cap, src->stream_count) ||
        !buf_grow(dst->audio_segs, dst->audio_seg_cap, src->audio_seg_count)) {
        idx_clear(dst);
        return;
    }
    memcpy(dst->runs, src->runs, src->run_count * sizeof src->runs[0]);
    memcpy(dst->segs, src->segs, src->seg_count * sizeof src->segs[0]);
    memcpy(dst->streams, src->streams, src->stream_count * sizeof src->streams[0]);
    memcpy(dst->audio_segs, src->audio_segs, src->audio_seg_count * sizeof src->audio_segs[0]);
    memcpy(dst->activity, src->activity, src->activity_count * sizeof src->activity[0]);
    dst->run_count = src->run_count;
    dst->seg_count = src->seg_count;
    dst->stream_count = src->stream_count;
    dst->audio_seg_count = src->audio_seg_count;
    dst->activity_count = src->activity_count;
    dst->oldest_us = src->oldest_us;
    dst->newest_us = src->newest_us;
    dst->video_written_us = src->video_written_us;
    dst->swept_us = src->swept_us;
}

// One source's streams never sound at once: an app or an input is recorded by one worker. Two that cover the same
// moments are from before and after the clock went back (writer_went_back), and played together they'd be heard twice,
// one of them against the wrong picture. The one that starts later is heard, as the later video run is seen
// (segs_tidy), and only as far as it reaches: past its end the other goes on, so footage from before the clock went
// back keeps its sound until it's recorded over.
//
// Writes to `out` the stretches of stream s that are to be heard, oldest first; returns how many. Nearly always it's
// all of it, from INT64_MIN to INT64_MAX.
struct SoundPart { i64 from, to; };
static i32 sound_parts(const BufferIdx &b, i32 s, SoundPart *out, i32 cap)
{
    const AudioStreamInfo &me = b.streams[s];
    if (!me.seg_count || cap < 1) return 0;
    // A segment being written has no end yet: it's 10 s at most, and listed a moment later
    auto end_of = [&](const AudioStreamInfo &st) {
        const AudioSeg &last = b.audio_segs[st.first_seg + st.seg_count - 1];
        return last.open ? last.start_us + 12 * 1000000LL : last.end_us;
    };
    const i64 end = end_of(me);
    out[0] = {INT64_MIN, INT64_MAX};
    i32 n = 1;
    for (i32 o = 0; o < b.stream_count; o++) {
        const AudioStreamInfo &st = b.streams[o];
        // One that starts as this one ends (a worker that began again) isn't over it
        if (st.start_us <= me.start_us || st.start_us > end - 50000 || !st.seg_count) continue;
        if (st.pid != me.pid || st.mic != me.mic || strcmp(st.exe, me.exe) || strcmp(st.path, me.path)) continue;
        const i64 a = b.audio_segs[st.first_seg].start_us, z = end_of(st);
        for (i32 i = 0; i < n; i++) {
            SoundPart p = out[i];
            if (a >= p.to || z <= p.from) continue;
            bool before = a > p.from, after = z < p.to;
            if (before && after && n < cap) {
                memmove(&out[i + 2], &out[i + 1], (n - i - 1) * sizeof *out);
                out[i] = {p.from, a}, out[i + 1] = {z, p.to};
                n++, i++;
            } else if (before) {
                out[i].to = a;
            } else if (after) {
                out[i].from = z;
            } else {
                memmove(&out[i], &out[i + 1], (n - i - 1) * sizeof *out);
                n--, i--;
            }
        }
    }
    return n;
}

// The last index buffer_read_cached read, shared by the Timeline, saves, kill lists and the keeper so each read takes
// only what changed since, and the Timeline opens on it at once (buffer_cache_peek). `forget` makes the next read a
// whole one (footage deleted mid-run, erase.cpp). A read holds `reading` throughout, so there's one at a time, and
// `lock` only while it copies its index in: a peek waits on that copy, not on the read. `at` is the tick the read
// that made the index began.
static struct {
    SRWLOCK       reading, lock;
    BufferIdx     idx;
    Path          dir;
    bool          have;
    volatile LONG forget;
    u64           at;
} g_buf_cache;

// buffer_read from the last read of the same folder, which `b` then replaces. One at a time: a second caller waits.
static bool buffer_read_cached(const Path &buffer_dir, BufferIdx *b, bool *full = 0)
{
    AcquireSRWLockExclusive(&g_buf_cache.reading);
    u64 began = GetTickCount64();
    bool forget = InterlockedExchange(&g_buf_cache.forget, 0) != 0;
    // Only the reader changes the cache, so it reads the last index without `lock`
    bool same = g_buf_cache.have && !forget && !_wcsicmp(buffer_dir.s, g_buf_cache.dir.s);
    bool ok = buffer_read(buffer_dir, b, same ? &g_buf_cache.idx : 0, full);
    if (ok) {
        AcquireSRWLockExclusive(&g_buf_cache.lock);
        buffer_idx_copy(&g_buf_cache.idx, b);
        g_buf_cache.dir = buffer_dir;
        g_buf_cache.have = g_buf_cache.idx.seg_count == b->seg_count && g_buf_cache.idx.audio_seg_count == b->audio_seg_count;
        g_buf_cache.at = began;
        ReleaseSRWLockExclusive(&g_buf_cache.lock);
    }
    ReleaseSRWLockExclusive(&g_buf_cache.reading);
    return ok;
}

static void buffer_read_forget() { InterlockedExchange(&g_buf_cache.forget, 1); }

// The last read's index of `buffer_dir` copied into `b`, and in `at` the tick that read began, without reading the
// folder. False when there's none of that folder.
static bool buffer_cache_peek(const Path &buffer_dir, BufferIdx *b, u64 *at)
{
    AcquireSRWLockShared(&g_buf_cache.lock);
    bool ok = g_buf_cache.have && !g_buf_cache.forget && !_wcsicmp(buffer_dir.s, g_buf_cache.dir.s);
    if (ok) {
        buffer_idx_copy(b, &g_buf_cache.idx);
        ok = b->seg_count == g_buf_cache.idx.seg_count && b->audio_seg_count == g_buf_cache.idx.audio_seg_count;
        *at = g_buf_cache.at;
    }
    ReleaseSRWLockShared(&g_buf_cache.lock);
    return ok;
}

// The keeper keeps the cache of the buffer folder read while Rekodr runs, every BUF_KEEP_MS unless another read just
// did, so the index of what's recorded is in memory when the Timeline opens. Between its reads it holds no index of
// its own.
enum { BUF_KEEP_MS = 5000 };
static struct {
    SRWLOCK lock;
    Path    dir;
    HANDLE  thread;
} g_buf_keep;

static DWORD WINAPI buffer_keep_thread(void *)
{
    static BufferIdx own;
    for (;;) {
        AcquireSRWLockShared(&g_buf_keep.lock);
        Path dir = g_buf_keep.dir;
        ReleaseSRWLockShared(&g_buf_keep.lock);
        AcquireSRWLockShared(&g_buf_cache.lock);
        bool fresh = g_buf_cache.have && GetTickCount64() - g_buf_cache.at < BUF_KEEP_MS &&
                     !_wcsicmp(dir.s, g_buf_cache.dir.s);
        ReleaseSRWLockShared(&g_buf_cache.lock);
        if (dir.s[0] && !fresh) {
            buffer_read_cached(dir, &own);
            buffer_idx_free(&own);
        }
        Sleep(BUF_KEEP_MS);
    }
}

// Main thread, once a second: the folder the keeper keeps read. Starts it the first time.
static void buffer_keep(const Path &dir)
{
    AcquireSRWLockExclusive(&g_buf_keep.lock);
    g_buf_keep.dir = dir;
    ReleaseSRWLockExclusive(&g_buf_keep.lock);
    if (!g_buf_keep.thread) g_buf_keep.thread = thread_start(buffer_keep_thread, 0);
}

// The end of the newest finished video segment, read cheaply (only the newest run's list.csv tail), and when that
// list was last written. For waiting on the segment being written without re-reading the whole index.
static bool buffer_video_newest_end(const Path &buffer_dir, i64 *end_us, i64 *written_us)
{
    *end_us = *written_us = 0;
    Path video_dir = path_join(buffer_dir, L"video");
    // Run folders are named by their start time, so the newest is the greatest name.
    wchar_t newest[MAX_PATH] = {};
    Path pattern = path_join(video_dir, L"*");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pattern.s, FindExInfoBasic, &fd, FindExSearchNameMatch, 0, 0);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.' && wcscmp(fd.cFileName, newest) > 0)
            wcscpy_s(newest, fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (!newest[0]) return false;
    Path run_dir = path_join(video_dir, newest);
    i64 anchor = run_anchor(run_dir);
    file_mtime_us(path_join(run_dir, L"list.csv"), written_us);
    ListLine last;
    if (!anchor || !list_last(run_dir, &last)) return false;
    *end_us = anchor + secs_to_us(last.end);
    return true;
}

// Seconds spent on each game within [from, to], most first (desktop time isn't counted). Returns how many.
struct GameTime { char exe[64]; i64 us; };

static i32 games_in(const BufferIdx &b, i64 from, i64 to, GameTime *out, i32 cap)
{
    i32 n = 0;
    for (i32 i = 0; i < b.activity_count; i++) {
        const ActivityEntry &e = b.activity[i];
        i64 end = i + 1 < b.activity_count ? b.activity[i + 1].us : INT64_MAX;
        i64 overlap = (end < to ? end : to) - (e.us > from ? e.us : from);
        if (!e.exe[0] || overlap <= 0) continue;
        i32 k = 0;
        while (k < n && strcmp(out[k].exe, e.exe)) k++;
        if (k == n) {
            if (n == cap) continue;
            str_set(out[n].exe, e.exe);
            out[n].us = 0;
            n++;
        }
        out[k].us += overlap;
    }
    // Most time first, then by name, so the order is the same every time.
    for (i32 i = 1; i < n; i++) {
        GameTime g = out[i];
        i32 j = i;
        while (j > 0 && (out[j - 1].us < g.us || (out[j - 1].us == g.us && strcmp(out[j - 1].exe, g.exe) > 0))) {
            out[j] = out[j - 1];
            j--;
        }
        out[j] = g;
    }
    return n;
}
