// Library: the saved clips and sessions, found under <save_dir>\{Clips,Sessions}\<year>, and the player.
//
// Two worker threads do the slow parts: the scan (listing the folders, probing files not seen before) and the
// thumbnails (ffmpeg makes a strip of 24 frames per file, kept in the cache's Thumbnails, decoded with WIC), and the
// unsaved sessions' posters (one frame of the buffer each, kept in Thumbnails\posters). They
// share only LibShared below, under its lock, and post EV_LIBRARY events; the main thread copies their results
// into g_app.library and turns pixels into textures. The cache is keyed by a file's size and time, so a rename
// keeps its thumbnail.
//
// Everything on screen is fixed-size: a paged grid that fits the window (the wheel turns pages), paged game chips,
// and a pager row whose controls never move.

static void editor_open(const LibItem &item); // editor.cpp

// Development log: how long after a switch between Clips and Sessions every card and tile on screen has its picture.
static i64 g_lib_switch_us;
static i32 g_lib_missing; // pictures on screen still missing this frame
static i64 g_lib_first_us; // the first frame drawn after the switch

enum LibTaskKind : u8 { LT_SCAN, LT_THUMB, LT_STRIP, LT_POSTER };
enum { LIB_STRIP_FRAMES = 24 };

struct LibTask {
    LibTaskKind kind;
    u64         key;
    f64         duration;
    Path        path;   // LT_POSTER: the buffer segment, empty when its poster is on disk
    i32         poster; // which frame of the strip a card shows
};

struct LibResult {
    u64  key;
    bool strip, poster, failed; // poster: an unsaved session's, keyed by its buffer segment's start
    i32  w, h, frames; // w and h of the whole image
    u32 *pixels;       // BGRA, HeapAlloc'd by the worker, freed by the main thread
};

// The name templates in Options, for the time and the game a file's name says
struct LibNames {
    char clips[128], sessions[128];
};

struct LibShared {
    SRWLOCK            lock;
    CONDITION_VARIABLE wake;
    LibTask            tasks[256];
    i32                task_count;
    bool               scan_running, scan_queued;
    Path               save_dir, cache_dir; // copied with every scan request
    Path               buffer_dir, watch[WATCH_MAX + 1]; // and discord_dir
    i32                watch_count;
    LibNames           names;
    LibItem            items[LIB_MAX_ITEMS];        // the newest scan's published list
    i32                item_count;
    i32                older[2];                    // the clips and sessions it read that aren't in it, and their bytes
    u64                older_bytes;                 // in the save folder
    u32                items_gen;
    u32                scans;                       // scans started; the running one's number
    struct {
        u64     key;
        LibView kind;
        u32     scan; // scans up to this one may have listed the folder before the rename
        char    from[256], to[256];
    } renamed[16];                                  // renames done in the app, put on lists from scans before them
    i32                renamed_count;
    LibResult          results[64];
    i32                result_count;
    HANDLE             threads[2];
    u64                drawing[2]; // the file each thread is making a picture of, 0 for none
};

static LibShared g_lib;
static i32       g_lib_shown_max = LIB_MAX_ITEMS; // how many the Library lists; tests list fewer

// The scan's own list (one scan runs at a time): every clip and session there is, also those the Library has no room
// for, as each owns its clip file in Data, its place in the cache and its key.
struct LibScanList {
    LibItem *items;
    i32      n, cap;
    u64     *seen;   // the keys given out (lib_key_unique), `slots` of them, 0 = empty
    i32      slots;
    bool     missed; // memory ran out: some files aren't in it
};
static LibScanList g_scan;

// The library's cache: probes, card pictures, strips and previews (c-<key>.*), session posters (posters\)
static Path lib_cache_dir() { return cache_path(CACHE_THUMBS); }

static Path lib_cache_file(const Path &cache, u64 key, const wchar_t *ext)
{
    wchar_t name[64];
    swprintf(name, COUNT(name), L"c-%016llx%s", key, ext);
    return path_join(cache, name);
}

static int lib_u64_cmp(const void *a, const void *b)
{
    u64 x = *(const u64 *)a, y = *(const u64 *)b;
    return x < y ? -1 : x > y;
}

// A key from a file's size and time, as the scan makes it before lib_key_unique mixes in a name
static u64 lib_size_time_key(u64 size, i64 mtime_us)
{
    return fnv64(&mtime_us, sizeof mtime_us, fnv64(&size, sizeof size));
}

// The key of the file at `path` from its size and time; 0 when it can't be read
static u64 lib_file_key_w(const wchar_t *path)
{
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fa)) return 0;
    return lib_size_time_key(((u64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow, filetime_to_us(fa.ftLastWriteTime));
}

// The cache's files of one key (c-<key>.*): its probe, card picture, strip, preview, marks and leftovers. Returns
// how many went.
static i32 lib_cache_drop(const Path &cache, u64 key)
{
    wchar_t pat[32];
    swprintf(pat, COUNT(pat), L"c-%016llx.*", key);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(cache, pat).s, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    i32 n = 0;
    do n += DeleteFileW(path_join(cache, fd.cFileName).s) != 0;
    while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

// Deletes the cache's files (c-<key>.*) whose key isn't in `keep` (sorted), other than those written at or after
// `since` (a FILETIME's 100 ns ticks): a clip saved while the keys were gathered has them. Returns how many went.
static i32 lib_cache_sweep(const Path &cache, const u64 *keep, i32 n, u64 since)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(cache, L"c-*").s, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    i32 gone = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        wchar_t *end = 0;
        u64 key = wcstoull(fd.cFileName + 2, &end, 16);
        if (end != fd.cFileName + 18 || *end != L'.') continue;
        u64 t = ((u64)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
        if (t >= since || bsearch(&key, keep, n, sizeof key, lib_u64_cmp)) continue;
        gone += DeleteFileW(path_join(cache, fd.cFileName).s) != 0;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return gone;
}

static void game_from_name(const char *tmpl, const char *name, char *out, i32 cap);

// ---------------------------------------------------------------------------------------------------------------
// Workers

// A clip Discord saved names its audio tracks by who they are: "0:all" (the mix, always the first), "<user id>:voice"
// for each person, "<id or 0>:application" for the shared app, and often "0:all_copy" (the mix again, always the
// last). As the library keeps them: "0:all" is the Mix, each voice the person (the name from VoiceStreams, else
// the id) as chat, the app "Application", and the copy of the mix is left out, so nothing plays twice.
static void lib_discord_tracks(MediaInfo *m)
{
    if (m->track_count < 2 || strcmp(m->tracks[0], "0:all")) return;
    str_set(m->tracks[0], "Mix");
    m->kinds[0] = 'x';
    for (i32 t = 1; t < m->track_count; t++) {
        char *title = m->tracks[t], *colon = strchr(title, ':');
        m->kinds[t] = 'a';
        if (!colon) continue;
        if (!strcmp(colon, ":all_copy")) {
            if (t == m->track_count - 1) m->track_count--;
            else snprintf(title, 32, "Mix (copy)");
        } else if (!strcmp(colon, ":application")) snprintf(title, 32, "Application");
        else if (!strcmp(colon, ":voice")) {
            char id[24], name[64];
            snprintf(id, sizeof id, "%.*s", (int)(colon - title), title);
            if (!voicestreams_user_name(id, name, sizeof name)) str_set(name, id);
            snprintf(title, 32, "%.31s", name);
            m->kinds[t] = 'c';
        }
    }
    m->kinds[m->track_count] = 0;
}

// A Rekodr clip whose comment has no kinds= says them in its track titles: the Mix, then "Mic", a mic as recorded
// "<mic> (raw)", "<name> (chat)" and "<name> (game)". Its kinds come from those, and the " (chat)" and " (game)"
// ends come off the names, so it lists as a clip with kinds= does.
static void lib_titled_kinds(MediaInfo *m)
{
    if (m->kinds[0] || !edit_has_mix(*m) || strcmp(m->tracks[1], "Mic")) return;
    static const struct { const char *end; char kind; bool cut; } ENDS[] = {
        {" (chat)", 'c', true}, {" (game)", 'g', true}, {MIC_RAW_SUFFIX, 'r', false}};
    m->kinds[0] = 'x';
    for (i32 t = 1; t < m->track_count; t++) {
        char *title = m->tracks[t];
        size_t n = strlen(title);
        m->kinds[t] = !strcmp(title, "Mic") ? 'm' : 'a';
        for (const auto &e : ENDS) {
            size_t k = strlen(e.end);
            if (n <= k || strcmp(title + n - k, e.end)) continue;
            m->kinds[t] = e.kind;
            if (e.cut) title[n - k] = 0;
            break;
        }
    }
    m->kinds[m->track_count] = 0;
}

// The probe cache: key = value lines next to the strip.
static bool lib_cache_read(const Path &cache, u64 key, MediaInfo *m, char *tagged, i32 tagged_cap)
{
    FILE *f = _wfopen(lib_cache_file(cache, key, L".txt").s, L"rb");
    if (!f) return false;
    *m = {};
    tagged[0] = 0;
    char line[512];
    bool ok = false, bad = false, cam = false;
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = trim(line), *v = trim(eq + 1);
        if (!strcmp(k, "width")) m->width = atoi(v);
        else if (!strcmp(k, "height")) m->height = atoi(v);
        else if (!strcmp(k, "fps")) m->fps = atof(v);
        else if (!strcmp(k, "tagged")) snprintf(tagged, tagged_cap, "%s", v);
        else if (!strcmp(k, "track") && m->track_count < MEDIA_MAX_TRACKS) { // track = <channels> <title>
            char *title = 0;
            i32 ch = (i32)strtol(v, &title, 10);
            if (ch < 1 || ch > 8 || *title != ' ') bad = true; // not this layout: probed again
            m->channels[m->track_count] = (u8)ch;
            str_set(m->tracks[m->track_count++], title + (*title == ' '));
        }
        else if (!strcmp(k, "kinds")) snprintf(m->kinds, sizeof m->kinds, "%s", v);
        else if (!strcmp(k, "ids")) media_ids_read(v, m);
        else if (!strcmp(k, "cam")) cam = sscanf_s(v, "%d %d", &m->cam_w, &m->cam_h) == 2;
        else if (!strcmp(k, "duration")) { m->duration = atof(v); ok = true; }
    }
    fclose(f);
    if (!(ok && cam && !bad && m->duration > 0)) return false;
    lib_titled_kinds(m);
    lib_discord_tracks(m);
    return true;
}

static void lib_cache_write(const Path &cache, u64 key, const MediaInfo &m, const char *tagged)
{
    Path file = lib_cache_file(cache, key, L".txt");
    FILE *f = file_new(file);
    if (!f) return;
    fprintf(f, "duration = %.3f\nwidth = %d\nheight = %d\nfps = %.3f\ntagged = %s\n", m.duration, m.width, m.height,
            m.fps, tagged);
    for (i32 t = 0; t < m.track_count; t++) fprintf(f, "track = %d %s\n", m.channels[t], m.tracks[t]);
    fprintf(f, "kinds = %s\ncam = %d %d\n", m.kinds, m.cam_w, m.cam_h);
    char ids[MEDIA_MAX_TRACKS * 9 + 8];
    if (media_ids_text(m, ids, sizeof ids)) fprintf(f, "ids = %s\n", ids);
    file_new_done(f, file);
}

// A probe's view as the library keeps it: length, size, frame rate, the audio track titles, the webcam's size and
// our tags. The picture is the first video stream that isn't the webcam or a cover.
static bool lib_probe_info(const MediaProbe &p, MediaInfo *m, char *tagged, i32 tagged_cap)
{
    *m = {};
    tagged[0] = 0;
    m->duration = p.duration;
    bool have_video = false;
    for (i32 i = 0; i < p.stream_count; i++) {
        const MediaStreamInfo &s = p.streams[i];
        if (s.type == 'a' && m->track_count < MEDIA_MAX_TRACKS) {
            char *t = m->tracks[m->track_count];
            if (s.title[0] && _stricmp(s.title, "SoundHandler")) snprintf(t, 32, "%s", s.title);
            else snprintf(t, 32, "Track %d", m->track_count + 1);
            m->channels[m->track_count++] = (u8)(s.channels >= 1 && s.channels <= 8 ? s.channels : 2);
        } else if (s.type == 'v' && !s.cover) {
            if (!strcmp(s.title, CAM_STREAM_TITLE)) {
                if (!m->cam_w) m->cam_w = s.width, m->cam_h = s.height;
            } else if (!have_video) {
                m->width = s.width, m->height = s.height, m->fps = s.fps;
                have_video = true;
            }
        }
    }
    if (starts_with(p.comment, "rekodr") && p.genre[0]) snprintf(tagged, tagged_cap, "%s", p.genre);
    if (const char *k = starts_with(p.comment, "rekodr") ? strstr(p.comment, "; kinds=") : 0) {
        k += 8;
        i32 n = 0;
        while (n < MEDIA_MAX_TRACKS && k[n] >= 'a' && k[n] <= 'z') n++;
        if (n == m->track_count) snprintf(m->kinds, sizeof m->kinds, "%.*s", n, k); // else it isn't this file's
    }
    if (const char *k = starts_with(p.comment, "rekodr") ? strstr(p.comment, "; ids=") : 0) media_ids_read(k + 6, m);
    if (starts_with(p.comment, "rekodr")) lib_titled_kinds(m);
    lib_discord_tracks(m);
    return m->duration > 0;
}

// A file as the library keeps it (lib_probe_info), read by an export worker. False if it can't be read.
static bool lib_probe(const Path &file, MediaInfo *m, char *tagged, i32 tagged_cap)
{
    static thread_local MediaProbe p;
    char err[256];
    *m = {};
    tagged[0] = 0;
    return export_probe(file, &p, err, sizeof err) && lib_probe_info(p, m, tagged, tagged_cap);
}

// Newest first, then those the Library doesn't show
static int lib_item_newer(const void *a, const void *b)
{
    const LibItem &p = *(const LibItem *)a, &q = *(const LibItem *)b;
    if (p.older != q.older) return p.older ? 1 : -1;
    i64 x = p.when_us, y = q.when_us;
    return x > y ? -1 : x < y ? 1 : 0;
}

// A file renamed in the app gets its new name in a list (under g_lib.lock): from[] to to[], matched by key and kind.
// A clip's display name goes with it, also where the list has the new file name with the old note.
static void lib_apply_renames(LibItem *items, i32 n)
{
    for (i32 r = 0; r < g_lib.renamed_count; r++) {
        const auto &rn = g_lib.renamed[r];
        for (i32 i = 0; i < n; i++)
            if (items[i].key == rn.key && items[i].kind == rn.kind && !items[i].dir &&
                (!strcmp(items[i].name, rn.from) || !strcmp(items[i].name, rn.to))) {
                str_set(items[i].name, rn.to);
                if (rn.kind != LIB_SESSIONS) items[i].display_name[0] = 0;
            }
    }
}

// Scan number `scan` has ended (under g_lib.lock). It started after the renames recorded with a lower number, so it
// listed their new names itself, and those records go.
static void lib_renames_listed(u32 scan)
{
    i32 kept = 0;
    for (i32 r = 0; r < g_lib.renamed_count; r++)
        if (g_lib.renamed[r].scan >= scan) g_lib.renamed[kept++] = g_lib.renamed[r];
    g_lib.renamed_count = kept;
}

static void lib_publish(const LibItem *items, i32 n)
{
    AcquireSRWLockExclusive(&g_lib.lock);
    memcpy(g_lib.items, items, n * sizeof items[0]);
    g_lib.item_count = n;
    lib_apply_renames(g_lib.items, n);
    u32 gen = ++g_lib.items_gen;
    ReleaseSRWLockExclusive(&g_lib.lock);
    Event e = {};
    e.kind = EV_LIBRARY;
    e.a = LIB_EV_SCANNED;
    e.b = gen;
    event_post(e);
}

// Games given by hand, for files that carry no tag of their own (renamed ones, or videos Rekodr didn't make): each
// clip's file says it ("game = ", clipfile.cpp). Read at every scan into this list, by the scan's thread
// (lib_notes_scan).
struct GameOverride {
    u64  key;
    char game[64];
};
static GameOverride *g_game_overrides;
static i32           g_game_override_count, g_game_override_cap;

// Display names, "name = " in the clips' and sessions' files, read as the games are.
struct NameNote {
    u64  key;
    char text[128];
};
static NameNote *g_names;
static i32       g_name_count, g_name_cap;

// The display name in an item's file. A session's is typed in its menu; a clip's shows until the clip is renamed.
static void lib_set_display_name(LibItem *it)
{
    for (i32 i = 0; i < g_name_count; i++)
        if (g_names[i].key == it->key) {
            str_set(it->display_name, g_names[i].text);
            return;
        }
}

// The name a clip goes by, which its rename starts from: its display name, else its file name. A session's is its
// file name, as its display name is typed apart.
static const char *lib_own_name(const LibItem &it)
{
    return it.kind != LIB_SESSIONS && it.display_name[0] ? it.display_name : it.name;
}

// Comments on clips and sessions, "comment = " in their files (clipfile.cpp). Kept here by key for the UI thread,
// filled from each scan (lib_notes_apply) and only read there.
enum { LIB_COMMENT_MAX = CLIP_COMMENT_MAX };
struct ClipComment {
    u64   key;
    char  name[256];
    char *text; // malloc'd
};
static ClipComment *g_clip_comments;
static i32          g_clip_comment_count, g_clip_comment_cap;

// A file's comment, or "".
static const char *lib_comment(u64 key)
{
    for (i32 i = 0; i < g_clip_comment_count; i++)
        if (g_clip_comments[i].key == key) return g_clip_comments[i].text;
    return "";
}

// Sets (or, with an empty text, takes off) a file's comment in memory.
static void lib_comment_put(u64 key, const char *name, const char *text)
{
    i32 i = 0;
    while (i < g_clip_comment_count && g_clip_comments[i].key != key) i++;
    if (!*text) {
        if (i == g_clip_comment_count) return;
        free(g_clip_comments[i].text);
        g_clip_comments[i] = g_clip_comments[--g_clip_comment_count];
        return;
    }
    if (i == g_clip_comment_count) {
        if (g_clip_comment_count == g_clip_comment_cap) {
            g_clip_comment_cap = g_clip_comment_cap ? 2 * g_clip_comment_cap : 64;
            g_clip_comments = (ClipComment *)realloc(g_clip_comments, g_clip_comment_cap * sizeof *g_clip_comments);
        }
        g_clip_comments[g_clip_comment_count++] = {key, "", 0};
    }
    ClipComment &cc = g_clip_comments[i];
    str_set(cc.name, name);
    free(cc.text);
    cc.text = _strdup(text);
}

// Tags on clips and sessions ("ace", "funny"), found by search: "tags = ace,funny" in their files, kept here as the
// comments are. A tag is lower case and holds no comma or '|'.
enum { LIB_TAGS_MAX = 256, LIB_TAG_MAX = 32 };
struct ClipTags {
    u64  key;
    char name[256];
    char tags[LIB_TAGS_MAX]; // comma-separated
};
static ClipTags *g_clip_tags;
static i32       g_clip_tag_count, g_clip_tag_cap;

// A file's tags, comma-separated, or "".
static const char *lib_tags(u64 key)
{
    for (i32 i = 0; i < g_clip_tag_count; i++)
        if (g_clip_tags[i].key == key) return g_clip_tags[i].tags;
    return "";
}

// Is tag one of tags (a comma-separated list)? An empty tag matches any file with a tag.
static bool lib_tag_has(const char *tags, const char *tag)
{
    if (!*tag) return *tags != 0;
    size_t n = strlen(tag);
    for (const char *s = tags; *s;) {
        const char *e = strchr(s, ',');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        if (len == n && !_strnicmp(s, tag, n)) return true;
        if (!e) break;
        s = e + 1;
    }
    return false;
}

// Sets (or, with no tags, takes off) a file's tags in memory.
static void lib_tags_put(u64 key, const char *name, const char *tags)
{
    i32 i = 0;
    while (i < g_clip_tag_count && g_clip_tags[i].key != key) i++;
    if (!*tags) {
        if (i < g_clip_tag_count) g_clip_tags[i] = g_clip_tags[--g_clip_tag_count];
        return;
    }
    if (i == g_clip_tag_count) {
        if (g_clip_tag_count == g_clip_tag_cap) {
            g_clip_tag_cap = g_clip_tag_cap ? 2 * g_clip_tag_cap : 64;
            g_clip_tags = (ClipTags *)realloc(g_clip_tags, g_clip_tag_cap * sizeof *g_clip_tags);
        }
        g_clip_tags[g_clip_tag_count++] = {key};
    }
    str_set(g_clip_tags[i].name, name);
    str_set(g_clip_tags[i].tags, tags);
}

// ---------------------------------------------------------------------------------------------------------------
// The notes in the clips' own files (clipfile.cpp). Each scan reads every clip's file (lib_notes_scan): the games
// and display names into the lists above for the scan's own use, and the comments, tags and folders into a set the
// UI thread takes when the scan is published (lib_notes_apply). A clip whose file isn't at its name gets the one
// left by its footage's old name (a rename outside Rekodr), else the one in the Recycle Bin from where its file was,
// else a new one. The notes still in the lists Rekodr kept before (<config_dir>\games.txt, names.txt, comments.txt,
// tags.txt, folders.txt) move into the clips' files the first time each clip is seen.

static Path lib_item_path(const LibItem &it);
static Path lib_edit_path(const LibItem &it);
static void library_rescan();

// A card's notes for the UI thread, from a scan
struct LibNoteSnap {
    u64   key;
    char  tags[256];
    char *comment; // malloc'd, 0 = none
    char *folders; // malloc'd: "clips | <folder>" lines, each ending in \n; 0 = none
};
static struct {
    LibNoteSnap *list; // the newest scan's, under g_lib.lock
    i32          count;
    u32          gen;    // a new list
    LONG         writes; // g_lib_note_writes when its scan began
    Path         save_dir; // the save folder it's of
} g_lib_notes;
static volatile LONG g_lib_note_writes; // notes written by the UI thread, so a list from a scan begun before isn't taken

static void lib_note_snaps_free(LibNoteSnap *list, i32 n)
{
    for (i32 i = 0; i < n; i++) free(list[i].comment), free(list[i].folders);
    free(list);
}

// The file name of a card's footage, as the media line says it
static void lib_media_name(const LibItem &it, char *out, i32 cap)
{
    Path p = lib_item_path(it);
    const wchar_t *slash = wcsrchr(p.s, L'\\');
    wide_to_utf8(slash ? slash + 1 : p.s, out, cap);
}

// The clip file of the card with `key` (named `name`; `file` its footage when it isn't listed yet, as a session just
// saved), and the lines a new one starts with in `base`
static Path lib_note_file(u64 key, const char *name, const wchar_t *file, char *base, i32 cap)
{
    const Library &lib = g_app.library;
    char media[256];
    for (i32 i = 0; i < lib.item_count; i++) {
        const LibItem &it = lib.items[i];
        if (it.key != key) continue;
        lib_media_name(it, media, sizeof media);
        clipfile_base(key, media, it.probed ? &it.info : 0, base, cap);
        return lib_edit_path(it);
    }
    LibItem it = {};
    str_set(it.name, name);
    const wchar_t *slash = file ? wcsrchr(file, L'\\') : 0;
    if (slash) wide_to_utf8(slash + 1, media, sizeof media);
    else snprintf(media, sizeof media, "%s.mp4", name);
    clipfile_base(key, media, 0, base, cap);
    return lib_edit_path(it);
}

// Sets a note (`field`, n values) in the clip file of the card with `key`; see lib_note_file
static bool lib_note_set(u64 key, const char *name, const wchar_t *file, const char *field, const char *const *values,
                         i32 n)
{
    char base[512];
    Path f = lib_note_file(key, name, file, base, sizeof base);
    InterlockedIncrement(&g_lib_note_writes);
    return clipfile_set(f, field, values, n, base);
}

// One value for `field` on n cards ("" takes it off)
static bool lib_notes_set(const u64 *keys, const char *const *names, i32 n, const char *field, const char *value)
{
    bool ok = true;
    for (i32 i = 0; i < n; i++) ok &= lib_note_set(keys[i], names[i], 0, field, &value, *value ? 1 : 0);
    return ok;
}

// A card's comment as its file keeps it
static bool lib_comment_store(u64 key, const char *name)
{
    static char esc[2 * LIB_COMMENT_MAX + 8];
    clipfile_escape(lib_comment(key), esc, sizeof esc);
    const char *v = esc;
    return lib_note_set(key, name, 0, "comment", &v, esc[0] ? 1 : 0);
}

static bool lib_tags_store(u64 key, const char *name)
{
    const char *v = lib_tags(key);
    return lib_note_set(key, name, 0, "tags", &v, v[0] ? 1 : 0);
}

// Whether `text` has `line` as a whole line
static bool lib_has_line(const char *text, const char *line)
{
    size_t n = strlen(line);
    for (const char *at = strstr(text, line); at; at = strstr(at + 1, line))
        if ((at == text || at[-1] == '\n') && (!at[n] || at[n] == '\r' || at[n] == '\n')) return true;
    return false;
}

// Data\folders.txt and Data\favourites.txt from the settings folder's, when they are still there (the folder lines
// of folders.txt; its card lines go into the clips' files)
static void lib_lists_to_data(const Path &save_dir)
{
    Path data = save_data_dir(save_dir);
    AcquireSRWLockExclusive(&g_clipfile_lock);
    Path fav = path_join(g_app.paths.config_dir, L"favourites.txt"), fav_to = path_join(data, L"favourites.txt");
    if (path_exists(fav.s)) {
        SHCreateDirectoryExW(0, data.s, 0);
        if (!path_exists(fav_to.s)) {
            FileChange change;
            if (change.ok && MoveFileExW(fav.s, fav_to.s, MOVEFILE_COPY_ALLOWED)) DeleteFileW(fav.s);
        } else if (char *old = read_file(fav.s, 0)) { // both: Data's, with the settings folder's lines it hasn't
            char *have = read_file(fav_to.s, 0);
            bool ok = false;
            if (have) {
                if (FILE *f = file_new(fav_to)) {
                    size_t hl = strlen(have);
                    fputs(have, f);
                    if (hl && have[hl - 1] != '\n') fputs("\r\n", f);
                    for (char *line = strtok(old, "\r\n"); line; line = strtok(0, "\r\n"))
                        if (!lib_has_line(have, line)) fprintf(f, "%s\r\n", line);
                    ok = file_new_done(f, fav_to);
                }
                free(have);
            }
            free(old);
            if (ok) delete_file(fav.s);
        }
    }
    Path fo = path_join(g_app.paths.config_dir, L"folders.txt"), fo_to = path_join(data, L"folders.txt");
    if (!path_exists(fo_to.s))
        if (char *text = read_file(fo.s, 0)) {
            SHCreateDirectoryExW(0, data.s, 0);
            if (FILE *f = file_new(fo_to)) {
                for (char *line = strtok(text, "\r\n"); line; line = strtok(0, "\r\n"))
                    if (starts_with(line, "folder")) fprintf(f, "%s\r\n", line);
                file_new_done(f, fo_to);
            }
            free(text);
        }
    ReleaseSRWLockExclusive(&g_clipfile_lock);
}

// The lists Rekodr kept the notes in before: each line's key and its two fields after it, for lib_notes_scan to move
struct LibOldLine {
    u64   key;   // 0 = not a card's line (a folder's own, or one that can't be read): `a` is the whole line
    char *a, *b;
    bool  moved;
    bool  taken; // the clips' files had it before the version before an update came back (lib_lists_back)
};
struct LibOldList {
    const wchar_t *file;
    char          *text; // read_file's, its lines cut; 0 when it isn't there
    LibOldLine    *lines;
    i32            count;
    bool           back; // it has a .back file
};
enum { OLD_GAMES, OLD_NAMES, OLD_COMMENTS, OLD_TAGS, OLD_FOLDERS, OLD_COUNT };
static LibOldList g_old_lists[OLD_COUNT] = {{L"games.txt"}, {L"names.txt"}, {L"comments.txt"}, {L"tags.txt"}, {L"folders.txt"}};

static void lib_old_list_read(LibOldList &l, const Path &file)
{
    l.text = read_file(file.s, 0);
    l.lines = 0, l.count = 0;
    if (!l.text) return;
    i32 cap = 1;
    for (const char *c = l.text; *c; c++) cap += *c == '\n';
    l.lines = (LibOldLine *)calloc(cap, sizeof *l.lines);
    for (char *line = l.text; line && *line;) {
        char *end = strchr(line, '\n');
        if (end) *end = 0;
        for (char *e = line + strlen(line); e > line && e[-1] == '\r';) *--e = 0;
        char *bar1 = strchr(line, '|'), *bar2 = bar1 ? strchr(bar1 + 1, '|') : 0;
        // The key is the whole first field: a folder's own line ("folder | ...") starts with a hex letter too
        unsigned long long key = 0;
        int used = 0;
        const char *text = line;
        while (*text == ' ' || *text == '\t') text++;
        const char *after = line;
        if (bar2 && sscanf(line, "%llx%n", &key, &used) == 1)
            for (after = line + used; *after == ' ' || *after == '\t';) after++;
        if (bar2 && key && after == bar1) {
            *bar1 = *bar2 = 0;
            char *rest = bar2 + 1;
            if (*rest == ' ') rest++; // a comment keeps its own spaces
            l.lines[l.count++] = {key, trim(bar1 + 1), rest};
        } else if (*text) l.lines[l.count++] = {0, line};
        line = end ? end + 1 : 0;
    }
}

static void lib_old_list_free(LibOldList &l)
{
    free(l.text), free(l.lines);
    l.text = 0, l.lines = 0, l.count = 0;
}

// The note a card's line in list `li` holds. games and names: key | value | file; comments and tags: key | file |
// value; folders: key | view | folder | file, made "clips | <folder>" in `folder`.
static const char *lib_old_value(i32 li, const LibOldLine &x, char (&folder)[80])
{
    if (li == OLD_GAMES || li == OLD_NAMES) return x.a;
    if (li != OLD_FOLDERS) return trim(x.b);
    char name[64];
    snprintf(name, sizeof name, "%s", x.b);
    if (char *bar = strchr(name, '|')) *bar = 0;
    snprintf(folder, sizeof folder, "%s | %s", x.a, trim(name));
    return folder;
}

// Whether `l` holds the same note for the same card as `x`, whatever file name is beside it
static bool lib_old_list_has(i32 li, const LibOldList &l, const LibOldLine &x)
{
    char f1[80], f2[80];
    for (i32 i = 0; i < l.count; i++)
        if (l.lines[i].key == x.key && !strcmp(lib_old_value(li, l.lines[i], f1), lib_old_value(li, x, f2))) return true;
    return false;
}

static Path lib_old_back(const Path &config, const wchar_t *file)
{
    Path p = path_join(config, file);
    wcscat_s(p.s, L".back");
    return p;
}

// From going back to the version before an update, whose lists in `kept` are about to take the place of those in
// `config`: the lines whose notes are in the clips' files by now are noted in <list>.back. The next update then leaves
// them, as the notes may have changed there since, and takes only what the version before changed. Lines are compared,
// not dates: that version writes a whole list again for each change. False when one couldn't be noted.
static bool lib_lists_back(const Path &config, const Path &kept)
{
    bool ok = true;
    for (i32 li = 0; li < OLD_COUNT; li++) {
        const wchar_t *file = g_old_lists[li].file;
        Path to = lib_old_back(config, file);
        LibOldList old = {}, now = {}, back = {};
        lib_old_list_read(old, path_join(kept, file));
        lib_old_list_read(now, path_join(config, file));
        lib_old_list_read(back, to);
        i32 n = 0;
        if (old.text && (now.text || !path_exists(path_join(config, file).s))) {
            FILE *f = file_new(to);
            for (i32 i = 0; f && i < old.count; i++) {
                const LibOldLine &x = old.lines[i];
                if (!x.key || (lib_old_list_has(li, now, x) && !lib_old_list_has(li, back, x))) continue;
                fprintf(f, "%llx | %s | %s\r\n", (unsigned long long)x.key, x.a, x.b);
                n++;
            }
            ok &= f && file_new_done(f, to);
        }
        if (!n && path_exists(to.s)) ok &= delete_file(to.s);
        lib_old_list_free(old), lib_old_list_free(now), lib_old_list_free(back);
    }
    return ok;
}

static void lib_old_lists_read()
{
    for (i32 li = 0; li < OLD_COUNT; li++) {
        LibOldList &l = g_old_lists[li], back = {};
        Path file = path_join(g_app.paths.config_dir, l.file), noted = lib_old_back(g_app.paths.config_dir, l.file);
        lib_old_list_read(l, file);
        l.back = path_exists(noted.s);
        if (!l.back) continue;
        if (!path_exists(file.s)) {
            delete_file(noted.s);
            continue;
        }
        lib_old_list_read(back, noted);
        for (i32 i = 0; i < l.count; i++) l.lines[i].taken = l.lines[i].key && lib_old_list_has(li, back, l.lines[i]);
        lib_old_list_free(back);
    }
}

// The notes of the card `it` still in the old lists, into its file `f`; `had`: the file was there before this scan
static void lib_old_lists_move(const LibItem &it, const Path &f, const char *base, bool had)
{
    static const char *const FIELDS[] = {"game", "name", "comment", "tags", "folder"};
    static char folder[CLIP_MAX_FOLDERS][80];
    for (i32 li = 0; li < COUNT(g_old_lists); li++) {
        LibOldList &l = g_old_lists[li];
        const char *values[CLIP_MAX_FOLDERS];
        i32 lines[CLIP_MAX_FOLDERS];
        i32 n = 0;
        for (i32 i = 0; i < l.count && n < COUNT(values); i++) {
            LibOldLine &x = l.lines[i];
            if (!x.key || x.key != it.key) continue;
            if (x.taken && had) {
                x.moved = true;
                continue;
            }
            lines[n] = i;
            values[n] = lib_old_value(li, x, folder[n]);
            n++;
        }
        if (!n) continue;
        i32 all = li == OLD_FOLDERS ? n : 1;
        if (li == OLD_FOLDERS && l.back && had) { // the folders the clip has got since stay
            static ClipNotes c;
            clipfile_read(f, &c);
            for (i32 k = 0; k < c.folder_count && all < COUNT(values); k++) {
                bool in = false;
                for (i32 v = 0; v < n; v++) in |= !strcmp(values[v], c.folders[k]);
                if (!in) values[all++] = c.folders[k];
            }
        }
        // A line stays in its old list until its clip's file has it: a write that fails leaves it for the next scan
        if (clipfile_set(f, FIELDS[li], values, all, base))
            for (i32 k = 0; k < n; k++) l.lines[lines[k]].moved = true;
    }
}

// The old lists keep the lines of cards no scan has found and those that can't be read, and go when they have none.
// A folder's own line goes once Data\folders.txt has it.
static void lib_old_lists_done(const Path &save_dir)
{
    char *folders = read_file(path_join(save_data_dir(save_dir), L"folders.txt").s, 0);
    for (LibOldList &l : g_old_lists) {
        if (!l.text) continue;
        Path p = path_join(g_app.paths.config_dir, l.file);
        i32 left = 0, moved = 0;
        for (i32 i = 0; i < l.count; i++) {
            LibOldLine &x = l.lines[i];
            if (!x.key && folders && !wcscmp(l.file, L"folders.txt")) x.moved = lib_has_line(folders, x.a);
            left += !x.moved, moved += x.moved;
        }
        if (!left) {
            if (delete_file(p.s) && l.back) delete_file(lib_old_back(g_app.paths.config_dir, l.file).s);
        }
        else if (moved)
            if (FILE *f = file_new(p)) {
                for (i32 i = 0; i < l.count; i++) {
                    const LibOldLine &x = l.lines[i];
                    if (x.moved) continue;
                    if (x.key) fprintf(f, "%llx | %s | %s\r\n", (unsigned long long)x.key, x.a, x.b);
                    else fprintf(f, "%s\r\n", x.a);
                }
                file_new_done(f, p);
            }
        if (moved) log_line("library: %d lines of %ls moved to the save folder's Data, %d left", moved, l.file, left);
        lib_old_list_free(l);
    }
    free(folders);
}

// The clip files in Data with the key each says, for a clip whose file isn't at its name: read once a scan, when
// first wanted. Only those no listed clip goes by: a copy of a clip has the same key, and must not take its file.
struct LibStray {
    u64  match;
    Path file;
    bool taken;
};
static LibStray *g_lib_strays;
static i32       g_lib_stray_count;
static bool      g_lib_strays_read;

// A file name's hash for g_lib_owned, case left out
static u64 lib_name_hash(const wchar_t *path)
{
    const wchar_t *name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    u64 h = fnv64("", 0);
    for (; *name; name++) {
        wchar_t c = towlower(*name);
        h = fnv64(&c, sizeof c, h);
    }
    return h;
}
static u64 *g_lib_owned; // the names of the listed clips' files this scan, sorted
static i32  g_lib_owned_count;

static void lib_strays_read(const Path &data)
{
    g_lib_strays_read = true;
    g_lib_stray_count = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(data, L"*.rkdr").s, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    static i32 cap;
    static ClipNotes c;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        u64 key = lib_name_hash(fd.cFileName);
        if (bsearch(&key, g_lib_owned, g_lib_owned_count, sizeof key, [](const void *a, const void *b) {
                u64 x = *(const u64 *)a, y = *(const u64 *)b;
                return x < y ? -1 : x > y;
            }))
            continue;
        Path f = path_join(data, fd.cFileName);
        clipfile_read(f, &c);
        if (!c.match) continue;
        if (g_lib_stray_count == cap) {
            cap = cap ? 2 * cap : 256;
            g_lib_strays = (LibStray *)realloc(g_lib_strays, cap * sizeof *g_lib_strays);
        }
        g_lib_strays[g_lib_stray_count++] = {c.match, f, false};
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// `p` with what follows its last '.' replaced by `ext` (".wave" over ".rkdr"). False, and `p` empty, when it has no
// '.' or the new name wouldn't fit.
static bool lib_ext_swap(Path *p, const wchar_t *ext)
{
    wchar_t *dot = wcsrchr(p->s, L'.');
    size_t at = dot ? (size_t)(dot - p->s) : 0;
    if (!dot || at + wcslen(ext) >= COUNT(p->s)) {
        p->s[0] = 0;
        return false;
    }
    wcscpy_s(dot, COUNT(p->s) - at, ext);
    return true;
}

// The files beside a clip file that go by its name (render note, layers, session record), moved from the
// name of `from` to that of `to`, or (`to` 0) put back from the Recycle Bin with it
static void lib_note_siblings_move(const Path &from, const Path *to)
{
    static const wchar_t *const EXTS[] = {L".render.txt", L".layers.txt", L".session.txt"};
    for (const wchar_t *ext : EXTS) {
        Path a = from, b = to ? *to : from;
        if (!lib_ext_swap(&a, ext) || !lib_ext_swap(&b, ext)) continue; // a name too long for it
        if (!to) recycle_restore(a.s, 0);
        else if (path_exists(a.s) && !path_exists(b.s)) MoveFileW(a.s, b.s);
    }
}

// The cards' notes from their files (see above), and the UI thread's new set. `writes`: g_lib_note_writes when the
// scan began.
// Cards of one name in the save folder (Clips\2025\ace.mp4 and Clips\2026\ace.mp4) can't share Data\ace.rkdr: the
// card that file's match names keeps it, else the first listed, and the others go by their path (own_name).
// A card keeps its own <name>.<hash>.rkdr when Data\<name>.rkdr is another clip's (one of a pair whose footage went
// outside Rekodr), so it never takes the dead clip's notes and edit.
static void lib_name_clashes(LibItem *items, i32 n)
{
    struct NameAt { u64 h; i32 i; };
    NameAt *at = (NameAt *)malloc((n ? n : 1) * sizeof *at);
    if (!at) return;
    i32 m = 0;
    for (i32 i = 0; i < n; i++) {
        items[i].own_name = false;
        if (items[i].dir) continue;
        wchar_t name[256];
        utf8_to_wide(items[i].name, name, COUNT(name));
        at[m++] = {lib_name_hash(name), i};
    }
    qsort(at, m, sizeof *at, [](const void *a, const void *b) {
        const NameAt &x = *(const NameAt *)a, &y = *(const NameAt *)b;
        return x.h != y.h ? (x.h < y.h ? -1 : 1) : x.i - y.i;
    });
    static ClipNotes c, own;
    for (i32 a = 0, b; a < m; a = b) {
        for (b = a + 1; b < m && at[b].h == at[a].h;) b++;
        i32 owner = at[a].i;
        if (b - a > 1) {
            clipfile_read(lib_edit_path(items[owner]), &c);
            for (i32 k = a; k < b && c.there; k++)
                if (items[at[k].i].key == c.match) owner = at[k].i;
            for (i32 k = a; k < b; k++) items[at[k].i].own_name = at[k].i != owner;
        }
        LibItem &o = items[owner];
        o.own_name = true;
        Path mine = lib_edit_path(o);
        o.own_name = false;
        if (!path_exists(mine.s)) continue; // the usual case: one stat, no read
        clipfile_read(lib_edit_path(o), &c);
        if (!c.there || !c.match || c.match == o.key) continue;
        clipfile_read(mine, &own);
        o.own_name = own.there && own.match == o.key;
    }
    free(at);
}

static void lib_notes_scan(const Path &save_dir, LibItem *items, i32 n, LONG writes)
{
    g_game_override_count = g_name_count = 0;
    g_lib_strays_read = false;
    lib_lists_to_data(save_dir);
    lib_old_lists_read();
    Path data = save_data_dir(save_dir);
    LibNoteSnap *snaps = (LibNoteSnap *)calloc(n ? n : 1, sizeof *snaps);
    i32 sn = 0, made = 0, found = 0, restored = 0;
    lib_name_clashes(items, n);
    g_lib_owned = (u64 *)realloc(g_lib_owned, (n ? n : 1) * sizeof *g_lib_owned);
    g_lib_owned_count = 0;
    for (i32 i = 0; i < n; i++)
        if (!items[i].dir) g_lib_owned[g_lib_owned_count++] = lib_name_hash(lib_edit_path(items[i]).s);
    qsort(g_lib_owned, g_lib_owned_count, sizeof *g_lib_owned, [](const void *a, const void *b) {
        u64 x = *(const u64 *)a, y = *(const u64 *)b;
        return x < y ? -1 : x > y;
    });
    static ClipNotes c;
    for (i32 i = 0; i < n; i++) {
        const LibItem &it = items[i];
        Path f = lib_edit_path(it);
        char base[512], media[256];
        lib_media_name(it, media, sizeof media);
        clipfile_base(it.key, media, it.probed ? &it.info : 0, base, sizeof base);
        clipfile_read(f, &c);
        // A clip deleted since the scan listed it has no file to make: its own is in the Recycle Bin, for Ctrl+Z
        bool footage = path_exists(lib_item_path(it).s), back_again = false;
        if (!c.there && !it.dir && footage) {
            if (!g_lib_strays_read) lib_strays_read(data);
            for (i32 s = 0; s < g_lib_stray_count && !c.there; s++) {
                LibStray &x = g_lib_strays[s];
                if (x.taken || x.match != it.key) continue;
                x.taken = true;
                if (path_exists(x.file.s) && MoveFileW(x.file.s, f.s)) {
                    lib_note_siblings_move(x.file, &f);
                    found++;
                    clipfile_read(f, &c);
                }
            }
            if (!c.there && recycle_restore(f.s, it.key)) {
                lib_note_siblings_move(f, 0);
                restored++;
                back_again = true;
            }
            else if (!c.there && clipfile_make(f, base)) made++;
        }
        if (footage) lib_old_lists_move(it, f, base, c.there || back_again);
        clipfile_read(f, &c);
        if (c.there && !c.match) { // an edit made before the notes were kept here: its match and media go in
            char line[32];
            snprintf(line, sizeof line, "%llx", (unsigned long long)it.key);
            const char *v = line;
            clipfile_set(f, "match", &v, 1, base);
            clipfile_read(f, &c);
        }
        // The footage renamed, or probed since: its media line follows, once the footage is probed. A file of several
        // pieces is left as it is.
        char want[300];
        const char *m = strstr(base, "media = ");
        snprintf(want, sizeof want, "%s", m ? m + 8 : "");
        if (char *nl = strchr(want, '\n')) *nl = 0;
        if (c.there && it.probed && c.media_count == 1 && strcmp(c.media, want)) {
            const char *v = want;
            clipfile_set(f, "media", &v, 1, base);
        }
        if (c.game[0] && buf_grow(g_game_overrides, g_game_override_cap, g_game_override_count + 1)) {
            GameOverride &o = g_game_overrides[g_game_override_count++];
            o.key = it.key;
            str_set(o.game, c.game);
        }
        if (c.name[0] && buf_grow(g_names, g_name_cap, g_name_count + 1)) {
            NameNote &o = g_names[g_name_count++];
            o.key = it.key;
            str_set(o.text, c.name);
        }
        if (!it.older && (c.comment[0] || c.tags[0] || c.folder_count)) { // the window's lists are the shown cards'
            LibNoteSnap &s = snaps[sn++];
            s.key = it.key;
            str_set(s.tags, c.tags);
            s.comment = c.comment[0] ? _strdup(c.comment) : 0;
            if (c.folder_count) {
                size_t len = 1;
                for (i32 k = 0; k < c.folder_count; k++) len += strlen(c.folders[k]) + 1;
                s.folders = (char *)malloc(len);
                s.folders[0] = 0;
                for (i32 k = 0; k < c.folder_count; k++) strcat(strcat(s.folders, c.folders[k]), "\n");
            }
        }
    }
    lib_old_lists_done(save_dir);
    if (made || found || restored)
        log_line("library: clip files: %d new, %d found again after a rename, %d back from the Recycle Bin", made,
                 found, restored);
    AcquireSRWLockExclusive(&g_lib.lock);
    LibNoteSnap *old = g_lib_notes.list;
    i32 old_n = g_lib_notes.count;
    g_lib_notes.list = snaps;
    g_lib_notes.count = sn;
    g_lib_notes.writes = writes;
    g_lib_notes.save_dir = save_dir;
    g_lib_notes.gen++;
    ReleaseSRWLockExclusive(&g_lib.lock);
    lib_note_snaps_free(old, old_n);
}

// A file's game: the one given by hand, else its own tag, else what its name says, else for a video Rekodr didn't
// save the game its name starts with, when that is sure (game_guess).
static bool game_guess(const char *name, bool (*known)(const char *, char *, i32), char *out, i32 cap);
static bool game_known(const char *name, char *out, i32 cap);
// The folders of other apps' videos the scans have found (Config.watch_dirs and a folder down from each, as ShadowPlay
// keeps a folder per game): LibItem.dir is an index into it, plus one. Only ever added to, by the scan's thread, so
// an item's folder stays put for the run; `live` says the newest scan went through it. `game` is the name of a
// folder below a watched one, which names its videos' game when nothing else does.
struct LibDir {
    Path path;
    char game[64];
    bool live;
};
static LibDir        g_lib_dirs[255];
static volatile LONG g_lib_dir_count;

// Folder `path`'s place in g_lib_dirs, plus one; 0 when it's full
static u8 lib_dir_add(const Path &path, const char *game)
{
    i32 n = (i32)g_lib_dir_count;
    for (i32 i = 0; i < n; i++)
        if (!_wcsicmp(g_lib_dirs[i].path.s, path.s)) {
            g_lib_dirs[i].live = true;
            return (u8)(i + 1);
        }
    if (n == COUNT(g_lib_dirs)) return 0;
    g_lib_dirs[n].path = path;
    str_set(g_lib_dirs[n].game, game);
    g_lib_dirs[n].live = true;
    InterlockedIncrement(&g_lib_dir_count);
    return (u8)(n + 1);
}

// The change watch on g_lib_dirs, on a thread of its own, as opening one on a network path can take seconds. After
// each scan (`sync`) it closes the watches of folders the scan didn't go through and opens those missing, which
// retries any that failed; every 2 s it looks at those it holds and sets `fired` when one saw a file or folder
// added, renamed or deleted. lib_watch_poll reads `fired` while the library shows.
struct LibWatch {
    HANDLE        thread, wake;
    volatile LONG sync, fired, quit;
};
static LibWatch g_lib_watch;

static DWORD WINAPI lib_watch_thread(void *)
{
    static HANDLE change[COUNT(g_lib_dirs)];
    while (!g_lib_watch.quit) {
        bool sync = InterlockedExchange(&g_lib_watch.sync, 0) != 0;
        i32 n = (i32)g_lib_dir_count;
        for (i32 i = 0; i < n && !g_lib_watch.quit; i++) {
            HANDLE &h = change[i];
            if (sync && !g_lib_dirs[i].live && h) {
                FindCloseChangeNotification(h);
                h = 0;
            } else if (sync && g_lib_dirs[i].live && !h) {
                h = FindFirstChangeNotificationW(g_lib_dirs[i].path.s, FALSE,
                                                 FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME);
                if (h == INVALID_HANDLE_VALUE) h = 0;
            } else if (h && WaitForSingleObject(h, 0) == WAIT_OBJECT_0) {
                InterlockedExchange(&g_lib_watch.fired, 1);
                if (!FindNextChangeNotification(h)) { // the folder went: opened again after the scan this sets off
                    FindCloseChangeNotification(h);
                    h = 0;
                }
            }
        }
        WaitForSingleObject(g_lib_watch.wake, 2000);
    }
    for (HANDLE &h : change)
        if (h) FindCloseChangeNotification(h), h = 0;
    return 0;
}

// Ends the watch thread and closes its watches. At quit.
static void library_stop()
{
    if (!g_lib_watch.thread) return;
    InterlockedExchange(&g_lib_watch.quit, 1);
    SetEvent(g_lib_watch.wake);
    WaitForSingleObject(g_lib_watch.thread, 3000); // one stuck opening a network folder is left to the exit
    CloseHandle(g_lib_watch.thread);
    g_lib_watch.thread = 0;
}

static bool lib_set_game(LibItem *it, const char *tagged, const LibNames &names)
{
    for (i32 i = 0; i < g_game_override_count; i++) {
        if (g_game_overrides[i].key != it->key) continue;
        str_set(it->info.game, g_game_overrides[i].game);
        return true;
    }
    if (tagged[0]) str_set(it->info.game, tagged);
    else game_from_name(it->kind == LIB_SESSIONS ? names.sessions : names.clips, it->name, it->info.game,
                        sizeof it->info.game);
    if (!tagged[0] && it->dir && g_lib_dirs[it->dir - 1].game[0]) str_set(it->info.game, g_lib_dirs[it->dir - 1].game);
    char guess[64];
    if (!strcmp(it->info.game, GAME_NOT_OURS) && game_guess(it->name, game_known, guess, sizeof guess)) str_set(it->info.game, guess);
    return false;
}

// A card's original file: Clips\<year>\<name> or Sessions\<year>\<name>, or Clips\<year>\Source\<name> when it's
// rendered; one of another app's is in its folder.
static Path lib_file_path(const Path &save_dir, const LibItem &it)
{
    wchar_t name[256], ext[8], file[272];
    utf8_to_wide(it.name, name, COUNT(name));
    utf8_to_wide(it.ext, ext, COUNT(ext));
    swprintf(file, COUNT(file), L"%s%s", name, ext);
    if (it.dir) return path_join(g_lib_dirs[it.dir - 1].path, file);
    return path_join(it.kind ? save_sessions_dir(save_dir, it.year)
                     : it.rendered ? save_source_dir(save_dir, it.year) : save_clips_dir(save_dir, it.year), file);
}

// The file that plays anywhere: Clips\<year>\<name> or Sessions\<year>\<name>, the rendered edit for a rendered
// clip.
static Path lib_playable_file(const Path &save_dir, const LibItem &it)
{
    LibItem plain = it;
    plain.rendered = false;
    return lib_file_path(save_dir, plain);
}

// The probing part of a scan, shared by its probers. Each takes the next unprobed item, probes a copy of it without
// the lock (the probe is the slow part) and puts it back under the lock, which the scan holds while it publishes.
enum { LIB_PROBERS = 4 };
struct LibProbeRun {
    SRWLOCK       lock;
    LibItem      *items;
    i32           n;
    volatile LONG next;
    i32           probed;
    Path          save_dir, cache;
    const LibNames *names; // for the game in a name
};

static DWORD WINAPI lib_prober(void *param)
{
    LibProbeRun &run = *(LibProbeRun *)param;
    for (;;) {
        i32 i = (i32)InterlockedIncrement(&run.next) - 1;
        if (i >= run.n) return 0;
        LibItem it = run.items[i];
        if (it.probed) continue;
        char tagged[64];
        if (lib_probe(lib_file_path(run.save_dir, it), &it.info, tagged, sizeof tagged)) {
            lib_cache_write(run.cache, it.key, it.info, tagged);
        } else {
            log_line("library: couldn't probe %s (%s)", log_tag(it.name).s, it.ext);
            it.info.duration = 0; // shown without a length rather than asked again and again this scan
        }
        it.probed = true;
        lib_set_game(&it, tagged, *run.names);
        AcquireSRWLockExclusive(&run.lock);
        run.items[i] = it;
        run.probed++;
        ReleaseSRWLockExclusive(&run.lock);
    }
}

static i64 lib_name_us(const char *tmpl, const char *name, i64 mtime_us);

// A file's key is its size and time, so a renamed file keeps its comment, folders and pictures. A copy has the same
// size and time, though, and would share all of that and a tick box with it: so each file whose key is already in
// `seen` (a table of `slots` keys, 0 = empty, never full) gets its name mixed in until it isn't. Returns the key used.
static u64 lib_key_unique(u64 *seen, i32 slots, u64 key, const char *name)
{
    for (;;) {
        if (!key) key = 1;
        i32 i = (i32)(key % (u64)slots);
        while (seen[i] && seen[i] != key) i = (i + 1) % slots;
        if (!seen[i]) {
            seen[i] = key;
            return key;
        }
        key = fnv64(name, strlen(name), key);
    }
}

// A new item at the end of the scan's list, with room in `seen` for its key. 0 when memory runs out.
static LibItem *lib_scan_add(LibScanList *s)
{
    if (2 * (s->n + 1) > s->slots) {
        i32 slots = s->slots ? 2 * s->slots : 2 * LIB_MAX_ITEMS;
        u64 *seen = (u64 *)calloc(slots, sizeof *seen);
        if (!seen) {
            s->missed = true;
            return 0;
        }
        for (i32 i = 0; i < s->slots; i++)
            if (s->seen[i]) lib_key_unique(seen, slots, s->seen[i], "");
        free(s->seen);
        s->seen = seen;
        s->slots = slots;
    }
    if (!buf_grow(s->items, s->cap, s->n + 1)) {
        s->missed = true;
        return 0;
    }
    LibItem *it = &s->items[s->n++];
    *it = {};
    return it;
}

// Marks the items past the newest `max`, clips, sessions and other apps' videos alike (LibItem.older). Returns how many
// are left to show.
static i32 lib_scan_split(LibItem *items, i32 n, i32 max)
{
    for (i32 i = 0; i < n; i++) items[i].older = false;
    if (n <= max) return n;
    i64 *when = (i64 *)malloc(n * sizeof *when);
    if (!when) { // no order then: as they were listed
        for (i32 i = max; i < n; i++) items[i].older = true;
        return max;
    }
    for (i32 i = 0; i < n; i++) when[i] = items[i].when_us;
    qsort(when, n, sizeof *when, [](const void *a, const void *b) {
        i64 x = *(const i64 *)a, y = *(const i64 *)b;
        return x > y ? -1 : x < y ? 1 : 0;
    });
    i64 last = when[max - 1];
    i32 ties = 0; // of the last one's time, how many still fit
    for (i32 i = max - 1; i >= 0 && when[i] == last; i--) ties++;
    free(when);
    for (i32 i = 0; i < n; i++)
        items[i].older = items[i].when_us < last || (items[i].when_us == last && ties-- <= 0);
    return max;
}

// Whether `dir` is `top` or inside it
static bool path_within(const wchar_t *dir, const wchar_t *top)
{
    size_t n = wcslen(top);
    while (n && top[n - 1] == L'\\') n--;
    return n && !_wcsnicmp(dir, top, n) && (!dir[n] || dir[n] == L'\\');
}

// Another app's videos: those in each watched folder and in the folders right under it, other than Rekodr's own
// (the save and buffer folders, which can sit in Videos with them) and another watched folder. Each is added to
// `list` as a clip of the year of its time.
static void lib_scan_watched(const Path &save_dir, const Path &buffer_dir, const Path *watch, i32 watch_count,
                             const Path &cache, LibScanList *list, const LibNames &names)
{
    for (i32 i = 0; i < (i32)g_lib_dir_count; i++) g_lib_dirs[i].live = false;
    for (i32 w = 0; w < watch_count; w++) {
        const Path &top = watch[w];
        bool again = false;
        for (i32 k = 0; k < w; k++) again |= !_wcsicmp(watch[k].s, top.s);
        if (again || path_within(top.s, save_dir.s) || path_within(top.s, buffer_dir.s)) continue;
        Path dirs[65];
        char games[65][64] = {};
        i32 dir_count = 1;
        dirs[0] = top;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(path_join(top, L"*").s, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.' ||
                (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) || dir_count == COUNT(dirs))
                continue;
            Path sub = path_join(top, fd.cFileName);
            bool skip = path_within(save_dir.s, sub.s) || path_within(sub.s, save_dir.s) ||
                        path_within(buffer_dir.s, sub.s);
            for (i32 k = 0; k < watch_count && !skip; k++) skip = k != w && !_wcsicmp(watch[k].s, sub.s);
            if (skip) continue;
            dirs[dir_count] = sub;
            wide_to_utf8(fd.cFileName, games[dir_count], sizeof games[0]);
            dir_count++;
        } while (FindNextFileW(h, &fd));
        FindClose(h);

        for (i32 d = 0; d < dir_count; d++) {
            u8 dir = lib_dir_add(dirs[d], games[d]); // even while it's empty, for lib_watch_thread
            if (!dir) break;
            WIN32_FIND_DATAW f;
            HANDLE fh = FindFirstFileW(path_join(dirs[d], L"*").s, &f);
            if (fh == INVALID_HANDLE_VALUE) continue;
            do {
                if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                wchar_t *dot = wcsrchr(f.cFileName, L'.');
                if (!dot || (_wcsicmp(dot, L".mp4") && _wcsicmp(dot, L".mkv") && _wcsicmp(dot, L".mov"))) continue;
                LibItem *it = lib_scan_add(list);
                if (!it) break;
                wide_to_utf8(dot, it->ext, sizeof it->ext);
                *dot = 0;
                wide_to_utf8(f.cFileName, it->name, sizeof it->name);
                it->dir = dir;
                it->kind = LIB_CLIPS;
                it->size = ((u64)f.nFileSizeHigh << 32) | f.nFileSizeLow;
                it->mtime_us = filetime_to_us(f.ftLastWriteTime);
                FILETIME local;
                SYSTEMTIME st;
                FileTimeToLocalFileTime(&f.ftLastWriteTime, &local);
                FileTimeToSystemTime(&local, &st);
                it->year = (i16)st.wYear;
                it->when_us = lib_name_us(names.clips, it->name, it->mtime_us);
                it->key = lib_key_unique(list->seen, list->slots, lib_size_time_key(it->size, it->mtime_us), it->name);
                char tagged[64];
                it->probed = lib_cache_read(cache, it->key, &it->info, tagged, sizeof tagged);
                str_set(it->info.game, it->probed ? tagged : ""); // its game once the notes are read (lib_scan)
            } while (FindNextFileW(fh, &f));
            FindClose(fh);
        }
    }
}

static i32 edit_files_migrate(const Path &data); // editor.cpp
static bool update_edits_kept(const Path &data); // update.cpp

// Whether a folder the library lists from was read in full: it's there, or it's gone from a drive that is (a drive
// or share that isn't there may come back with its files).
static bool lib_dir_answered(const Path &dir)
{
    if (path_exists(dir.s)) return true;
    wchar_t root[MAX_PATH];
    return GetVolumePathNameW(dir.s, root, COUNT(root)) && path_exists(root);
}

// Once a run, after a scan that saw every folder: the cache's files of keys no card has go (a clip deleted outside
// the app, or before its pictures were dropped with it). A card's keys: its own, and its original's and playable
// copy's (the previews'). Not when the list is empty or `missed` some, as files that are there aren't in it. The probe
// and preview of a video the editor opened from outside the library go too; they are made again when it's opened.
static void lib_cache_sweep_once(const LibItem *items, i32 n, bool missed, const Path &cache, const Path &save_dir,
                                 const Path *watch, i32 watch_count, u64 since)
{
    static bool swept;
    if (swept || n == 0 || missed || !lib_dir_answered(save_dir)) return;
    for (i32 w = 0; w < watch_count; w++)
        if (!lib_dir_answered(watch[w])) return;
    swept = true;
    u64 *keep = (u64 *)malloc((size_t)n * 3 * sizeof *keep);
    if (!keep) return;
    i32 kn = 0;
    for (i32 i = 0; i < n; i++) {
        const LibItem &it = items[i];
        keep[kn++] = it.key;
        keep[kn++] = lib_size_time_key(it.size, it.mtime_us);
        if (it.rendered) keep[kn++] = lib_file_key_w(lib_playable_file(save_dir, it).s);
    }
    qsort(keep, kn, sizeof keep[0], lib_u64_cmp);
    i32 gone = lib_cache_sweep(cache, keep, kn, since);
    free(keep);
    if (gone) log_line("library: %d cached files of clips no longer here went", gone);
}

static void lib_scan(const Path &save_dir, const Path &cache, const LibNames &names,
                     const Path &buffer_dir, const Path *watch, i32 watch_count)
{
    LibScanList &list = g_scan;
    list.n = 0;
    list.missed = false;
    if (list.seen) memset(list.seen, 0, list.slots * sizeof *list.seen);
    i32 by_hand = 0;
    FILETIME scan_start;
    GetSystemTimeAsFileTime(&scan_start);
    LONG writes = InterlockedCompareExchange(&g_lib_note_writes, 0, 0);
    if (update_edits_kept(save_data_dir(save_dir))) edit_files_migrate(save_data_dir(save_dir));
    // The year folders of Clips, then of Sessions
    for (i32 top = 0; top < 2; top++) {
        WIN32_FIND_DATAW fd;
        HANDLE years = FindFirstFileW(path_join(path_join(save_dir, top ? L"Sessions" : L"Clips"), L"*").s, &fd);
        if (years == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || wcslen(fd.cFileName) != 4 || !iswdigit(fd.cFileName[0]))
                continue;
            i16 year = (i16)_wtoi(fd.cFileName);
            Path clips = save_clips_dir(save_dir, year), source = save_source_dir(save_dir, year);
            // 0: Clips, 1: Sessions, 2: Clips\<year>\Source, for originals whose render isn't in Clips (render.cpp
            // puts them back or renders them again)
            for (i32 kind = top ? 1 : 0; kind < 3; kind += top ? 3 : 2) {
                Path dir = kind == 1 ? save_sessions_dir(save_dir, year) : kind == 2 ? source : clips;
                WIN32_FIND_DATAW f;
                HANDLE h = FindFirstFileW(path_join(dir, L"*").s, &f);
                if (h == INVALID_HANDLE_VALUE) continue;
                do {
                    if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                    wchar_t *dot = wcsrchr(f.cFileName, L'.');
                    if (!dot || (_wcsicmp(dot, L".mp4") && _wcsicmp(dot, L".mkv") && _wcsicmp(dot, L".mov"))) continue;
                    // A clip with its original in Source is that original, rendered; one in Source with its clip
                    // there was listed already
                    WIN32_FILE_ATTRIBUTE_DATA orig = {};
                    bool rendered = kind == 0 && GetFileAttributesExW(path_join(source, f.cFileName).s,
                                                                      GetFileExInfoStandard, &orig);
                    if (kind == 2 && path_exists(path_join(clips, f.cFileName).s)) continue;
                    LibItem *it = lib_scan_add(&list);
                    if (!it) break;
                    wide_to_utf8(dot, it->ext, sizeof it->ext);
                    *dot = 0;
                    wide_to_utf8(f.cFileName, it->name, sizeof it->name);
                    it->year = year;
                    it->kind = kind == 1 ? LIB_SESSIONS : LIB_CLIPS;
                    it->size = ((u64)f.nFileSizeHigh << 32) | f.nFileSizeLow;
                    it->mtime_us = filetime_to_us(f.ftLastWriteTime);
                    it->rendered = rendered || kind == 2;
                    if (rendered) {
                        it->render_size = it->size;
                        it->size = ((u64)orig.nFileSizeHigh << 32) | orig.nFileSizeLow;
                        it->mtime_us = filetime_to_us(orig.ftLastWriteTime);
                    }
                    it->when_us = lib_name_us(it->kind == LIB_SESSIONS ? names.sessions : names.clips, it->name,
                                              it->mtime_us);
                    it->key = lib_key_unique(list.seen, list.slots, lib_size_time_key(it->size, it->mtime_us),
                                             it->name);
                    char tagged[64];
                    it->probed = lib_cache_read(cache, it->key, &it->info, tagged, sizeof tagged);
                    str_set(it->info.game, it->probed ? tagged : ""); // its game once the notes are read
                } while (FindNextFileW(h, &f));
                FindClose(h);
            }
        } while (FindNextFileW(years, &fd));
        FindClose(years);
    }
    lib_scan_watched(save_dir, buffer_dir, watch, watch_count, cache, &list, names);
    LibItem *items = list.items;
    i32 n = list.n, shown = lib_scan_split(items, n, g_lib_shown_max), older[2] = {};
    u64 older_bytes = 0;
    for (i32 i = 0; i < n; i++)
        if (items[i].older) {
            older[items[i].kind]++;
            if (!items[i].dir) older_bytes += items[i].size + items[i].render_size;
        }
    // The notes, then each card's game (its tag held in info.game till now) and display name
    lib_notes_scan(save_dir, items, n, writes);
    for (i32 i = 0; i < n; i++) {
        char tagged[64];
        str_set(tagged, items[i].info.game);
        by_hand += lib_set_game(&items[i], tagged, names);
        lib_set_display_name(&items[i]);
    }
    if (n) qsort(items, n, sizeof items[0], lib_item_newer);
    AcquireSRWLockExclusive(&g_lib.lock);
    bool told = !memcmp(g_lib.older, older, sizeof older);
    memcpy(g_lib.older, older, sizeof older);
    g_lib.older_bytes = older_bytes;
    ReleaseSRWLockExclusive(&g_lib.lock);
    if (!told) log_line("library: %d files; %d older clips and %d older sessions aren't shown", n, older[0], older[1]);
    lib_publish(items, shown);
    lib_cache_sweep_once(items, n, list.missed, cache, save_dir, watch, watch_count,
                         ((u64)scan_start.dwHighDateTime << 32) | scan_start.dwLowDateTime);
    if (by_hand) DEV_LOG("library: %d files have a game given by hand", by_hand);

    // Files not seen before: probe them, LIB_PROBERS at once, newest first, showing them as they come.
    LibProbeRun run = {};
    run.items = items;
    run.n = shown;
    run.save_dir = save_dir;
    run.cache = cache;
    run.names = &names;
    i32 todo = 0;
    for (i32 i = 0; i < shown; i++) todo += !items[i].probed;
    if (!todo) return;
    HANDLE threads[LIB_PROBERS];
    i32 started = 0;
    for (i32 i = 0; i < LIB_PROBERS && i < todo; i++)
        if ((threads[started] = CreateThread(0, 0, lib_prober, &run, 0, 0))) started++;
    if (!started) lib_prober(&run);
    while (started && WaitForMultipleObjects(started, threads, TRUE, 400) == WAIT_TIMEOUT) {
        AcquireSRWLockShared(&run.lock);
        lib_publish(items, shown);
        ReleaseSRWLockShared(&run.lock);
    }
    for (i32 i = 0; i < started; i++) CloseHandle(threads[i]);
    lib_publish(items, shown);
    log_line("library: %d files, %d probed", n, run.probed);
}

// Decodes a picture to BGRA with WIC. A file with several frames (an .ico) gives its largest. Returns HeapAlloc'd
// pixels, or 0.
static u32 *wic_load(IWICImagingFactory *wic, const wchar_t *path, i32 *w, i32 *h)
{
    IWICBitmapDecoder *dec = 0;
    IWICBitmapFrameDecode *frame = 0;
    IWICFormatConverter *conv = 0;
    u32 *pixels = 0;
    UINT fw = 0, fh = 0, frames = 0, best = 0;
    u64 best_area = 0;
    if (FAILED(wic->CreateDecoderFromFilename(path, 0, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) goto done;
    if (FAILED(dec->GetFrameCount(&frames))) frames = 1;
    for (UINT i = 0; i < frames && frames > 1; i++) {
        IWICBitmapFrameDecode *f = 0;
        UINT iw = 0, ih = 0;
        if (SUCCEEDED(dec->GetFrame(i, &f)) && SUCCEEDED(f->GetSize(&iw, &ih)) && (u64)iw * ih > best_area) {
            best_area = (u64)iw * ih;
            best = i;
        }
        if (f) f->Release();
    }
    if (FAILED(dec->GetFrame(best, &frame))) goto done;
    if (FAILED(wic->CreateFormatConverter(&conv))) goto done;
    if (FAILED(conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, 0, 0, WICBitmapPaletteTypeCustom)))
        goto done;
    conv->GetSize(&fw, &fh);
    if (!fw || !fh || fw > 16384 || fh > 4096) goto done;
    pixels = (u32 *)HeapAlloc(GetProcessHeap(), 0, (size_t)fw * fh * 4);
    if (pixels && FAILED(conv->CopyPixels(0, fw * 4, fw * fh * 4, (BYTE *)pixels))) {
        HeapFree(GetProcessHeap(), 0, pixels);
        pixels = 0;
    }
    *w = (i32)fw;
    *h = (i32)fh;
done:
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    return pixels;
}

// Writes w x h BGRA pixels to `path` as a JPEG of WIC's `quality` (0 to 1). False, and no file, if it fails.
static bool wic_save_jpeg(IWICImagingFactory *wic, const u32 *px, i32 w, i32 h, f32 quality, const wchar_t *path)
{
    IWICBitmap *bmp = 0;
    IWICFormatConverter *conv = 0;
    IWICStream *stream = 0;
    IWICBitmapEncoder *enc = 0;
    IWICBitmapFrameEncode *frame = 0;
    IPropertyBag2 *props = 0;
    bool ok = false;
    if (FAILED(wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGRA, w * 4, w * h * 4, (BYTE *)px, &bmp)))
        goto done;
    if (FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(bmp, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, 0, 0,
                                WICBitmapPaletteTypeCustom)))
        goto done;
    if (FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path, GENERIC_WRITE))) goto done;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, 0, &enc)) ||
        FAILED(enc->Initialize(stream, WICBitmapEncoderNoCache)) || FAILED(enc->CreateNewFrame(&frame, &props)))
        goto done;
    {
        PROPBAG2 opt = {};
        opt.pstrName = (LPOLESTR)L"ImageQuality";
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_R4;
        v.fltVal = quality;
        props->Write(1, &opt, &v);
    }
    ok = SUCCEEDED(frame->Initialize(props)) && SUCCEEDED(frame->SetSize(w, h)) &&
         SUCCEEDED(frame->WriteSource(conv, 0)) && SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
done:
    if (props) props->Release();
    if (frame) frame->Release();
    if (enc) enc->Release();
    if (stream) stream->Release();
    if (conv) conv->Release();
    if (bmp) bmp->Release();
    if (!ok) DeleteFileW(path);
    return ok;
}

static void lib_mark_failed(const Path &p)
{
    HANDLE f = CreateFileW(p.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
}

// The strip for a file: 24 frames across its length, 320 wide each. Made once, then read from the cache. A file
// that couldn't give one is marked (<strip>.failed beside it) and isn't tried again.
static bool lib_make_strip(const Path &src, f64 duration, const Path &jpg)
{
    if (path_exists(jpg.s)) return true;
    if (duration <= 0) return false;
    Path tmp = {}, failed = {};
    swprintf(tmp.s, MAX_PATH, L"%s.%lu.tmp.jpg", jpg.s, GetCurrentThreadId()); // its own, whoever else is at it
    swprintf(failed.s, MAX_PATH, L"%s.failed", jpg.s);
    if (path_exists(failed.s)) return false;
    // Past a few minutes: a seek to each frame's place, reading keyframes alone for up to 10 s after it, a few
    // seconds in all. Reading the whole of an hours-long session would take minutes.
    if (duration > 180) {
        bool ok = export_strip(src, (i64)(duration * 1e6), LIB_STRIP_FRAMES, 320, 10000000, 120000, tmp) &&
                  replace_file(tmp.s, jpg.s);
        DeleteFileW(tmp.s);
        if (!ok && path_exists(jpg.s)) return true;
        if (!ok) lib_mark_failed(failed);
        return ok;
    }
    char vf[256];
    snprintf(vf, sizeof vf, "tpad=stop_mode=clone:stop_duration=3,fps=%d/%.3f,scale=320:-2:flags=bilinear,tile=%dx1",
             (int)LIB_STRIP_FRAMES, duration, (int)LIB_STRIP_FRAMES);
    // Keyframes only is much faster on long files; some files have too few, so it's retried without.
    for (i32 attempt = duration > 12 ? 0 : 1; attempt < 2; attempt++) {
        if (export_jpeg(src, MEDIA_NONE, 0, attempt == 0, vf, 6, 120000, tmp) &&
            replace_file(tmp.s, jpg.s))
            return true;
        DeleteFileW(tmp.s);
    }
    if (path_exists(jpg.s)) return true;
    lib_mark_failed(failed);
    return false;
}

// Near black on average (a fade in, a loading screen), looking at every 8th pixel of a w by h part of a picture
// `stride` pixels wide.
static bool lib_dark(const u32 *px, i32 w, i32 h, i32 stride)
{
    u64 sum = 0, n = 0;
    for (i32 y = 0; y < h; y += 8)
        for (i32 x = 0; x < w; x += 8) {
            u32 c = px[(size_t)y * stride + x];
            sum += ((c >> 16) & 255) + ((c >> 8) & 255) + (c & 255);
            n += 3;
        }
    return !n || sum / n <= 14;
}

// A card's picture while its file has no strip yet: one frame, at the strip's frame `poster` or the next of them
// that isn't near black (a loading screen at the start), else the middle one, 320 wide, read straight from the file
// by `link`'s scrub worker (a fraction of a second a frame, where a strip takes seconds) and kept as
// <key>.card.jpg. A clip that doesn't start dark reads one frame. The strip itself is made when something needs it
// (hover-scrub, the editors).
static u32 *lib_card_frame(IWICImagingFactory *wic, ScrubLink *link, const LibTask &t, const Path &cache, i32 *w,
                           i32 *h)
{
    Path card = lib_cache_file(cache, t.key, L".card.jpg");
    if (path_exists(card.s)) return wic_load(wic, card.s, w, h);
    if (t.duration <= 0) return 0;
    u32 *px = 0, *mid = 0; // mid: the middle frame, kept for a file dark all through
    i32 mw = 0, mh = 0;
    for (i32 k = 0; k < LIB_STRIP_FRAMES; k++) {
        i32 f = (t.poster + k) % LIB_STRIP_FRAMES;
        ScrubAsk a = {};
        a.file = t.path;
        a.at = t.duration * f / (f64)LIB_STRIP_FRAMES;
        a.max_w = 320;
        a.max_h = 320 * 4;
        ScrubAnswer ans;
        u8 *got = 0;
        if (!scrub_ask(link, a, &ans, &got)) {
            log_line("library: no card picture from %s: %s", log_tag(t.path.s).s, ans.err);
            free(got);
            break;
        }
        if (px && px != mid) HeapFree(GetProcessHeap(), 0, px);
        size_t n = (size_t)ans.w * ans.h * 4;
        px = (u32 *)HeapAlloc(GetProcessHeap(), 0, n);
        if (px) memcpy(px, got, n);
        free(got);
        *w = ans.w;
        *h = ans.h;
        if (!px || !lib_dark(px, *w, *h, *w)) break;
        if (f == LIB_STRIP_FRAMES / 2 || !mid) {
            if (mid) HeapFree(GetProcessHeap(), 0, mid);
            mid = px;
            mw = *w;
            mh = *h;
        }
    }
    if (mid && mid != px) { // dark all through, or a frame couldn't be read: the middle frame (else the first seen)
        bool bright = px && !lib_dark(px, *w, *h, *w);
        if (bright) HeapFree(GetProcessHeap(), 0, mid);
        else {
            if (px) HeapFree(GetProcessHeap(), 0, px);
            px = mid;
            *w = mw;
            *h = mh;
        }
    }
    if (px) {
        Path tmp = {};
        swprintf(tmp.s, MAX_PATH, L"%s.%lu.tmp.jpg", card.s, GetCurrentThreadId());
        if (!(wic_save_jpeg(wic, px, *w, *h, 0.85f, tmp.s) && replace_file(tmp.s, card.s)))
            DeleteFileW(tmp.s);
    }
    return px;
}

// An unsaved session's poster on disk: Thumbnails\posters\p-<its buffer segment's start, hex>.jpg
static Path lib_poster_file(const Path &cache, u64 key)
{
    wchar_t name[64];
    swprintf(name, COUNT(name), L"p-%016llx.jpg", key);
    return path_join(path_join(cache, L"posters"), name);
}

static void lib_add_result(const LibResult &r)
{
    for (;;) {
        AcquireSRWLockExclusive(&g_lib.lock);
        bool room = g_lib.result_count < COUNT(g_lib.results);
        if (room) g_lib.results[g_lib.result_count++] = r;
        ReleaseSRWLockExclusive(&g_lib.lock);
        if (room) break;
        Sleep(20); // the main thread takes them on its next event
    }
    Event e = {};
    e.kind = EV_LIBRARY;
    e.a = LIB_EV_RESULTS;
    event_post(e);
}

static void lib_picture(IWICImagingFactory *wic, ScrubLink *link, const LibTask &t, const Path &cache)
{
    LibResult r = {};
    r.key = t.key;
    r.strip = t.kind == LT_STRIP;
    r.frames = LIB_STRIP_FRAMES;
    Path jpg = lib_cache_file(cache, t.key, L".jpg");
    i32 w = 0, h = 0;
    u32 *px = 0;
    if (!r.strip && !path_exists(jpg.s)) {
        px = wic ? lib_card_frame(wic, link, t, cache, &w, &h) : 0;
        if (px) cache_touch(lib_cache_file(cache, t.key, L".card.jpg"));
        r.pixels = px;
        r.w = w;
        r.h = h;
        r.failed = !px;
        lib_add_result(r);
        return;
    }
    if (lib_make_strip(t.path, t.duration, jpg) && wic) px = wic_load(wic, jpg.s, &w, &h);
    if (px) cache_touch(jpg); // shown: the cache's trim keeps it longest
    if (!px) {
        r.failed = true;
        lib_add_result(r);
        return;
    }
    if (r.strip) {
        r.pixels = px;
        r.w = w;
        r.h = h;
    } else {
        // The poster: one frame of the strip, the asked-for one or the next that isn't near black (a fade in, a
        // loading screen), so a card never shows an empty picture when the file has something to show; the middle
        // one when all are dark.
        i32 fw = w / LIB_STRIP_FRAMES;
        if (fw <= 0) fw = w;
        i32 frames = w / fw, pick = frames / 2;
        for (i32 k = 0; k < frames; k++) {
            i32 f = (t.poster + k) % frames;
            if (!lib_dark(px + f * fw, fw, h, w)) {
                pick = f;
                break;
            }
        }
        i32 x0 = fw * pick;
        r.pixels = (u32 *)HeapAlloc(GetProcessHeap(), 0, (size_t)fw * h * 4);
        if (r.pixels)
            for (i32 y = 0; y < h; y++) memcpy(r.pixels + (size_t)y * fw, px + (size_t)y * w + x0, fw * 4);
        HeapFree(GetProcessHeap(), 0, px);
        r.w = fw;
        r.h = h;
        r.failed = !r.pixels;
    }
    lib_add_result(r);
}

// A poster: the segment's first frame, read once into its file, then from the file.
static void lib_poster_read(IWICImagingFactory *wic, const LibTask &t, const Path &cache)
{
    LibResult r = {};
    r.key = t.key;
    r.poster = true;
    Path jpg = lib_poster_file(cache, t.key);
    if (!path_exists(jpg.s) && t.path.s[0]) {
        Path tmp = {};
        swprintf(tmp.s, MAX_PATH, L"%s.%lu.tmp.jpg", jpg.s, GetCurrentThreadId());
        if (!(export_jpeg(t.path, MEDIA_NONE, 2000000, false, "scale=320:-2:flags=bilinear", 6, 30000, tmp) &&
              replace_file(tmp.s, jpg.s)))
            DeleteFileW(tmp.s);
    }
    i32 w = 0, h = 0;
    if (wic && path_exists(jpg.s)) r.pixels = wic_load(wic, jpg.s, &w, &h);
    r.w = w;
    r.h = h;
    r.failed = !r.pixels;
    lib_add_result(r);
}

// Each library thread's own scrub worker, for card pictures
static ScrubLink g_lib_scrub[COUNT(g_lib.threads)];

static DWORD WINAPI lib_thread(void *arg)
{
    i32 me = (i32)(intptr_t)arg;
    CoInitializeEx(0, COINIT_MULTITHREADED);
    IWICImagingFactory *wic = 0;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, 0, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        log_line("library: WIC isn't available; no thumbnails");
        wic = 0;
    }
    for (;;) {
        AcquireSRWLockExclusive(&g_lib.lock);
        while (!g_lib.task_count) SleepConditionVariableSRW(&g_lib.wake, &g_lib.lock, INFINITE, 0);
        // One scan at a time: the other thread leaves a scan at the front while one runs, and takes what's behind.
        // A picture of the file the other thread is drawing waits for it, and is then read from what it made.
        i32 pick = 0;
        auto later = [&](const LibTask &q) {
            if (q.kind == LT_SCAN) return g_lib.scan_running;
            return (q.kind == LT_THUMB || q.kind == LT_STRIP) && q.key == g_lib.drawing[1 - me];
        };
        while (pick < g_lib.task_count && later(g_lib.tasks[pick])) pick++;
        if (pick == g_lib.task_count) {
            ReleaseSRWLockExclusive(&g_lib.lock);
            Sleep(50);
            continue;
        }
        LibTask t = g_lib.tasks[pick];
        g_lib.task_count--;
        memmove(g_lib.tasks + pick, g_lib.tasks + pick + 1, (g_lib.task_count - pick) * sizeof g_lib.tasks[0]);
        Path save_dir = g_lib.save_dir, cache = g_lib.cache_dir, buffer_dir = g_lib.buffer_dir;
        Path watch[WATCH_MAX + 1];
        i32 watch_count = g_lib.watch_count;
        memcpy(watch, g_lib.watch, sizeof watch);
        LibNames names = g_lib.names;
        u32 scan = 0;
        if (t.kind == LT_THUMB || t.kind == LT_STRIP) g_lib.drawing[me] = t.key;
        if (t.kind == LT_SCAN) {
            g_lib.scan_queued = false;
            g_lib.scan_running = true;
            scan = ++g_lib.scans;
        }
        ReleaseSRWLockExclusive(&g_lib.lock);

        if (t.kind == LT_SCAN) {
            u64 started = GetTickCount64();
            lib_scan(save_dir, cache, names, buffer_dir, watch, watch_count);
            AcquireSRWLockExclusive(&g_lib.lock);
            g_lib.scan_running = false;
            lib_renames_listed(scan);
            ReleaseSRWLockExclusive(&g_lib.lock);
            InterlockedExchange(&g_lib_watch.sync, 1);
            SetEvent(g_lib_watch.wake);
            Event e = {};
            e.kind = EV_LIBRARY;
            e.a = LIB_EV_SCANNED; // once more, so the main thread sees the scan has ended
            event_post(e);
            if (GetTickCount64() - started > 2000) log_line("library: scan took %.1f s", (GetTickCount64() - started) / 1000.0);
        } else if (t.kind == LT_POSTER) {
            lib_poster_read(wic, t, cache);
        } else {
            lib_picture(wic, &g_lib_scrub[me], t, cache);
            AcquireSRWLockExclusive(&g_lib.lock);
            g_lib.drawing[me] = 0;
            ReleaseSRWLockExclusive(&g_lib.lock);
        }
    }
}

static void lib_init()
{
    if (g_lib.threads[0]) return;
    InitializeSRWLock(&g_lib.lock);
    InitializeConditionVariable(&g_lib.wake);
    for (i32 i = 0; i < COUNT(g_lib.threads); i++) g_lib.threads[i] = thread_start(lib_thread, (void *)(intptr_t)i);
    g_lib_watch.wake = CreateEventW(0, FALSE, FALSE, 0);
    g_lib_watch.thread = thread_start(lib_watch_thread, 0);
}

static void lib_push(const LibTask &t, bool front)
{
    lib_init();
    AcquireSRWLockExclusive(&g_lib.lock);
    // A picture asked for again while it waits: it keeps its one place, or moves to the front
    for (i32 i = 0; t.kind != LT_SCAN && i < g_lib.task_count; i++) {
        if (g_lib.tasks[i].kind != t.kind || g_lib.tasks[i].key != t.key) continue;
        if (!front) {
            ReleaseSRWLockExclusive(&g_lib.lock);
            return;
        }
        g_lib.task_count--;
        memmove(g_lib.tasks + i, g_lib.tasks + i + 1, (g_lib.task_count - i) * sizeof g_lib.tasks[0]);
        break;
    }
    if (g_lib.task_count == COUNT(g_lib.tasks)) g_lib.task_count--; // the request at the back goes
    if (front) {
        memmove(g_lib.tasks + 1, g_lib.tasks, g_lib.task_count * sizeof g_lib.tasks[0]);
        g_lib.tasks[0] = t;
    } else {
        g_lib.tasks[g_lib.task_count] = t;
    }
    g_lib.task_count++;
    WakeAllConditionVariable(&g_lib.wake);
    ReleaseSRWLockExclusive(&g_lib.lock);
}

// ---------------------------------------------------------------------------------------------------------------
// Main thread

static void library_rescan()
{
    lib_init();
    Path cache = lib_cache_dir();
    SHCreateDirectoryExW(0, path_join(cache, L"posters").s, 0);
    AcquireSRWLockExclusive(&g_lib.lock);
    bool queued = g_lib.scan_queued;
    g_lib.save_dir = g_app.config.save_dir;
    g_lib.buffer_dir = g_app.config.buffer_dir;
    g_lib.watch_count = g_app.config.watch_count;
    memcpy(g_lib.watch, g_app.config.watch_dirs, sizeof g_app.config.watch_dirs);
    if (g_app.config.discord_dir.s[0]) g_lib.watch[g_lib.watch_count++] = g_app.config.discord_dir;
    str_set(g_lib.names.clips, g_app.config.clip_names);
    str_set(g_lib.names.sessions, g_app.config.session_names);
    g_lib.cache_dir = cache;
    g_lib.scan_queued = true;
    ReleaseSRWLockExclusive(&g_lib.lock);
    if (!queued) {
        LibTask t = {};
        t.kind = LT_SCAN;
        lib_push(t, true);
    }
    g_app.library.scanning = true;
}

// A card's original (the one its edit, pictures and records are of) and the file that plays anywhere: the same
// file unless the clip is rendered (render.cpp). Show in folder points at the playable one, the editor and Share's
// Original at the original.
static Path lib_item_path(const LibItem &it) { return lib_file_path(g_app.config.save_dir, it); }

// The newest clip the Library lists that the editor can open (its tracks and length known), 0 for none
static const LibItem *lib_newest_clip()
{
    const Library &lib = g_app.library;
    const LibItem *newest = 0;
    for (i32 i = 0; i < lib.item_count; i++) {
        const LibItem &it = lib.items[i];
        if (it.kind == LIB_CLIPS && it.probed && (!newest || it.when_us > newest->when_us)) newest = &it;
    }
    return newest;
}
static Path lib_playable_path(const LibItem &it) { return lib_playable_file(g_app.config.save_dir, it); }

// Where an item's edit is kept: <save_dir>\Data\<name>.rkdr, or <name>.<hash>.rkdr for another app's clip,
// the hash of its full path in lower case, so two of those with one name, or one with the name of a Rekodr clip,
// each have their own.
static Path lib_edit_path(const LibItem &it)
{
    Path p = {};
    wchar_t name[256];
    utf8_to_wide(it.name, name, COUNT(name));
    Path data = save_data_dir(g_app.config.save_dir);
    if (!it.dir && !it.own_name) {
        swprintf(p.s, MAX_PATH, L"%s\\%s.rkdr", data.s, name);
        return p;
    }
    Path file = lib_item_path(it);
    for (wchar_t *c = file.s; *c; c++) *c = towlower(*c);
    u64 h = fnv64(file.s, wcslen(file.s) * sizeof(wchar_t));
    swprintf(p.s, MAX_PATH, L"%s\\%s.%016llx.rkdr", data.s, name, (unsigned long long)h);
    return p;
}

// Where a rendered clip notes what its render was made from: <save_dir>\Data\<name>.render.txt
static Path lib_render_note_path(const LibItem &it)
{
    Path p = lib_edit_path(it);
    lib_ext_swap(&p, L".render.txt"); // empty when it wouldn't fit
    return p;
}

// Where an item's waveform is kept (wave.cpp): the cache's Waveforms\<name>.wave, named as its edit is
static Path lib_wave_path(const LibItem &it)
{
    Path edit = lib_edit_path(it);
    const wchar_t *base = wcsrchr(edit.s, L'\\');
    Path p = path_join(cache_path(CACHE_WAVES), base ? base + 1 : edit.s);
    lib_ext_swap(&p, L".wave"); // over ".rkdr"; empty when it wouldn't fit
    return p;
}

// Where a Rekodr clip's layers are kept: <save_dir>\Data\<name>.layers.txt. Another app's clip has none.
static Path lib_layers_path(const LibItem &it)
{
    if (it.dir) return {};
    wchar_t name[256];
    utf8_to_wide(it.name, name, COUNT(name));
    return layers_clip_path(g_app.config.save_dir, name);
}

// A clip's layers, into a set of their own (layer_set_free). False when it has none.
static bool lib_layers_read(const LibItem &it, LayerSet *set)
{
    Path p = lib_layers_path(it);
    if (!p.s[0]) { *set = {}; return false; }
    return layers_read(p, set);
}

// Where a saved session's record is (sessions.cpp): <save_dir>\Data\<name>.session.txt. A clip has none.
static Path lib_session_record_path(const LibItem &it)
{
    if (it.dir || it.kind != LIB_SESSIONS) return {};
    wchar_t name[256];
    utf8_to_wide(it.name, name, COUNT(name));
    Path p = {};
    swprintf(p.s, MAX_PATH, L"%s\\%s.session.txt", save_data_dir(g_app.config.save_dir).s, name);
    return p;
}

enum { LIB_ITEM_FILES = 6 };

// A card's files that are there: its original, its rendered copy, its edit, its render note, its layers and a
// session's record (its waveform is in the cache, which isn't sent to the bin). Returns how many.
static i32 lib_item_files(const LibItem &it, Path *out)
{
    i32 n = 0;
    out[n++] = lib_item_path(it);
    Path more[] = {it.rendered ? lib_playable_path(it) : Path{}, lib_edit_path(it), lib_render_note_path(it),
                   lib_layers_path(it), lib_session_record_path(it)};
    for (const Path &p : more)
        if (p.s[0] && path_exists(p.s)) out[n++] = p;
    return n;
}

enum { LIB_ITEM_KEYS = 3 };

// The keys of a card's files in the cache (lib_cache_drop): its own, and its original's and playable copy's (the
// previews'), read before the files go. One another listed card also goes by is left out. Returns how many.
static i32 lib_item_cache_keys(const LibItem &it, u64 *out)
{
    const Library &lib = g_app.library;
    u64 keys[LIB_ITEM_KEYS] = {it.key, lib_file_key_w(lib_item_path(it).s),
                               it.rendered ? lib_file_key_w(lib_playable_path(it).s) : 0};
    i32 n = 0;
    for (u64 k : keys) {
        bool keep = !k;
        for (i32 i = 0; i < n && !keep; i++) keep = out[i] == k;
        for (i32 i = 0; i < lib.item_count && !keep; i++) {
            const LibItem &o = lib.items[i];
            keep = o.key != it.key && (o.key == k || lib_size_time_key(o.size, o.mtime_us) == k);
        }
        if (!keep) out[n++] = k;
    }
    return n;
}

static bool lib_matches(const char *hay, const char *needle)
{
    if (!*needle) return true;
    size_t n = strlen(needle);
    for (const char *h = hay; *h; h++)
        if (!_strnicmp(h, needle, n)) return true;
    return false;
}

// Does a file's tags answer the search? "#ace" asks for the tag ace itself ("#" for any tag); other text is looked
// for in them as it is in names.
static bool lib_tags_match(const char *tags, const char *search)
{
    return search[0] == '#' ? lib_tag_has(tags, search + 1) : lib_matches(tags, search);
}

enum LibRange : i32 { RANGE_ALL, RANGE_TODAY, RANGE_WEEK, RANGE_MONTH, RANGE_CUSTOM };
enum LibSort : i32 { SORT_NEWEST, SORT_OLDEST, SORT_LONGEST, SORT_BIGGEST, SORT_GAME, SORT_COUNT };

static i64 local_day(i64 us, SYSTEMTIME *out);
static void lib_shown_name(const char *name, bool session, char *out, i32 cap);

// A file name matches a search by itself or by the name it's shown with ("Desktop" for a clip of no game)
static bool lib_name_matches(const char *name, bool session, const char *needle)
{
    if (lib_matches(name, needle)) return true;
    char shown[300];
    lib_shown_name(name, session, shown, sizeof shown);
    return lib_matches(shown, needle);
}

// Whether a file's time is in the chosen range, by local days. 1601-01-01 (day 0) was a Monday, so a week
// starts on a day that's a multiple of 7.
static bool lib_in_range(i64 us)
{
    const Library &lib = g_app.library;
    if (lib.range == RANGE_ALL) return true;
    SYSTEMTIME t;
    i64 today = local_day(now_us(), &t), day = local_day(us, 0);
    switch (lib.range) {
    case RANGE_TODAY: return day == today;
    case RANGE_WEEK: return day >= today - today % 7;
    case RANGE_MONTH: return day >= today - (t.wDay - 1);
    case RANGE_CUSTOM: return day >= lib.range_from && day <= lib.range_to;
    default: return true;
    }
}

static int lib_sort_cmp(const void *pa, const void *pb)
{
    const Library &lib = g_app.library;
    const LibItem &a = lib.items[*(const i32 *)pa], &b = lib.items[*(const i32 *)pb];
    switch (lib.sort) {
    case SORT_OLDEST: if (a.when_us != b.when_us) return a.when_us < b.when_us ? -1 : 1; break;
    case SORT_LONGEST: if (a.info.duration != b.info.duration) return a.info.duration > b.info.duration ? -1 : 1; break;
    case SORT_BIGGEST: if (a.size != b.size) return a.size > b.size ? -1 : 1; break;
    case SORT_GAME: { // by game, A to Z, with no game last; newest first within each
        bool an = game_is_none(a.info.game), bn = game_is_none(b.info.game);
        if (an != bn) return an ? 1 : -1;
        int c = _stricmp(a.info.game, b.info.game);
        if (c) return c;
        break;
    }
    default: break;
    }
    return a.when_us > b.when_us ? -1 : a.when_us < b.when_us ? 1 : 0;
}

// Folders: groups of clips, and of sessions, made by hand (each view has its own). A card can be in several. The
// folders are listed in Data\folders.txt (lib_lists_load), and each card's file says the ones it is in.

static void lib_message(bool error, const char *fmt, ...);
static void lib_refilter();
static void lib_favourites_parse(char *text);
static const char *lib_noun(i32 n);

static const char *lib_view_word(LibView v) { return v == LIB_SESSIONS ? "sessions" : "clips"; }

static i32 lib_folder_find(LibView v, const char *name)
{
    Library &lib = g_app.library;
    for (i32 i = 0; i < lib.folder_count; i++)
        if (lib.folders[i].view == v && !strcmp(lib.folders[i].name, name)) return i;
    return -1;
}

// Where `key` is in lib.filed, or where it would go.
static i32 lib_filed_at(u64 key)
{
    Library &lib = g_app.library;
    i32 lo = 0, hi = lib.filed_count;
    while (lo < hi) {
        i32 mid = (lo + hi) / 2;
        if (lib.filed[mid].key < key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static u64 lib_folder_mask(u64 key)
{
    Library &lib = g_app.library;
    i32 i = lib_filed_at(key);
    return i < lib.filed_count && lib.filed[i].key == key ? lib.filed[i].folders : 0;
}

static void lib_folder_mask_set(u64 key, u64 mask)
{
    Library &lib = g_app.library;
    i32 i = lib_filed_at(key);
    bool has = i < lib.filed_count && lib.filed[i].key == key;
    if (mask) {
        if (!has) {
            if (lib.filed_count == LIB_MAX_ITEMS) return;
            memmove(&lib.filed[i + 1], &lib.filed[i], (lib.filed_count - i) * sizeof lib.filed[0]);
            lib.filed_count++;
            lib.filed[i].key = key;
        }
        lib.filed[i].folders = mask;
    } else if (has) {
        memmove(&lib.filed[i], &lib.filed[i + 1], (lib.filed_count - i - 1) * sizeof lib.filed[0]);
        lib.filed_count--;
    }
}

// The folders of each view: <save_dir>\Data\folders.txt, a line "folder | <clips or sessions> | <name>" each. The cards
// in them are in the cards' own files ("folder = ", clipfile.cpp), taken from each scan (lib_notes_apply).
static Path lib_folders_file() { return path_join(save_data_dir(g_app.config.save_dir), L"folders.txt"); }
static Path lib_favourites_file() { return path_join(save_data_dir(g_app.config.save_dir), L"favourites.txt"); }

static void lib_notes_apply(bool force);

// A list in Data, whole, into `text` (malloc'd, 0 when there's no such file). False when it can't be read: it's there
// but held, or its drive doesn't answer.
static bool lib_list_read(const Path &file, char **text)
{
    const Path &save = g_app.config.save_dir;
    DWORD err = 0;
    *text = read_file(file.s, 0, &err);
    return !err || (err == ERROR_PATH_NOT_FOUND && (!save.s[0] || lib_dir_answered(save))); // no Data folder yet
}

static void lib_folders_parse(char *text)
{
    Library &lib = g_app.library;
    lib.folder_count = 0;
    for (char *line = text, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        char first[32] = "", view[16] = "", name[64] = "";
        if (sscanf(line, "%31[^|]| %15[^| \r\n] | %63[^|\r\n]", first, view, name) != 3) continue;
        LibView v = !strcmp(view, "sessions") ? LIB_SESSIONS : LIB_CLIPS;
        char *n = trim(name);
        if (strcmp(trim(first), "folder") || !*n || lib.folder_count == LIB_MAX_FOLDERS || lib_folder_find(v, n) >= 0)
            continue;
        str_set(lib.folders[lib.folder_count].name, n);
        lib.folders[lib.folder_count++].view = v;
    }
}

enum { LIB_LISTS_RETRY_MS = 2000 };
static u64 g_lib_lists_try_ms; // GetTickCount64 from which unread lists are tried again
static ReadTries g_lib_lists_tries;
static Path g_lib_lists_dir;   // the save folder the lists are of
static bool g_lib_filed_known; // which cards are in the folders was taken from a scan since the lists were loaded

// The folders a card was in as last written to its file: a hash of its folder lines, by key, so lib_folders_save
// writes only the cards that changed
struct LibFiledSaved { u64 key, hash; };
static LibFiledSaved g_lib_filed_saved[LIB_MAX_ITEMS];
static i32           g_lib_filed_saved_count;

// Lets go of the lists when they are another save folder's than the one set now. True when it did.
static bool lib_lists_moved()
{
    Library &lib = g_app.library;
    if (!lib.folders_loaded && !lib.folders_unread) return false;
    if (!_wcsicmp(g_lib_lists_dir.s, g_app.config.save_dir.s)) return false;
    lib.folders_loaded = lib.folders_unread = g_lib_filed_known = false;
    g_lib_lists_tries = {};
    lib.folder_count = lib.favourite_count = lib.filed_count = g_lib_filed_saved_count = 0;
    lib.folder_renaming = 0;
    return true;
}

// Reads the folders and the favourites, both or neither, as a folder's rename and delete change both. While one can't
// be read nothing is taken from them and nothing written to them (lib_lists_ready), and they are tried again every
// LIB_LISTS_RETRY_MS while the Library shows, until the tries are over (a drive that is away counts for none). True
// once they are loaded.
static bool lib_lists_load()
{
    Library &lib = g_app.library;
    lib_lists_moved();
    if (lib.folders_loaded) return true;
    if (lib.folders_unread && (g_lib_lists_tries.over || GetTickCount64() < g_lib_lists_try_ms)) return false;
    lib_lists_to_data(g_app.config.save_dir);
    char *folders = 0, *favourites = 0;
    bool ok = lib_list_read(lib_folders_file(), &folders) && lib_list_read(lib_favourites_file(), &favourites);
    bool first = !lib.folders_unread;
    g_lib_lists_dir = g_app.config.save_dir;
    g_lib_filed_known = false;
    if (ok) {
        lib_folders_parse(folders);
        lib_favourites_parse(favourites);
    }
    free(folders);
    free(favourites);
    lib.folders_loaded = ok;
    lib.folders_unread = !ok;
    if (ok || first) lib_notes_apply(true); // the comments and tags show without the folders too
    if (ok) log_line("library: %d folders, %d cards in them", lib.folder_count, lib.filed_count);
    else if (first) log_line("library: the folders or favourites can't be read: they stay as they are until they can");
    if (ok) g_lib_lists_tries = {};
    else if (lib_dir_answered(g_app.config.save_dir))
        read_tries_failed(&g_lib_lists_tries, "library: the folders or favourites");
    else g_lib_lists_tries = {}; // its drive is away: they are read when it's back, however long that takes
    g_lib_lists_try_ms = GetTickCount64() + LIB_LISTS_RETRY_MS;
    return ok;
}

// Whether the folders and favourites may be changed. While they can't be read the player is told that nothing was, as
// writing them would leave only the change.
static bool lib_lists_ready()
{
    if (lib_lists_load()) return true;
    lib_message(true, "Folders and favourites can't be read right now: nothing changed. Try again in a moment");
    return false;
}

// Whether cards may be put in folders or taken out, and folders renamed or deleted: each card's file is written with
// all the folders it is in, so those have to be known first.
static bool lib_filing_ready()
{
    if (!lib_lists_ready()) return false;
    if (g_lib_filed_known) return true;
    lib_message(true, "The folders are still being read: nothing changed. Try again in a moment");
    return false;
}

// A card's folder lines ("clips | <folder>") as its file keeps them, and their hash (0 for none)
static u64 lib_folder_lines(u64 mask, char (*lines)[80], i32 *n)
{
    const Library &lib = g_app.library;
    *n = 0;
    u64 h = 0;
    for (i32 i = 0; i < lib.folder_count && *n < CLIP_MAX_FOLDERS; i++)
        if (mask >> i & 1) {
            snprintf(lines[*n], 80, "%s | %s", lib_view_word(lib.folders[i].view), lib.folders[i].name);
            h = fnv64(lines[*n], strlen(lines[*n]), h ? h : 1);
            (*n)++;
        }
    return h;
}

static u64 lib_filed_saved(u64 key)
{
    for (i32 i = 0; i < g_lib_filed_saved_count; i++)
        if (g_lib_filed_saved[i].key == key) return g_lib_filed_saved[i].hash;
    return 0;
}

static void lib_filed_saved_set(u64 key, u64 hash)
{
    i32 i = 0;
    while (i < g_lib_filed_saved_count && g_lib_filed_saved[i].key != key) i++;
    if (!hash) {
        if (i < g_lib_filed_saved_count) g_lib_filed_saved[i] = g_lib_filed_saved[--g_lib_filed_saved_count];
        return;
    }
    if (i == g_lib_filed_saved_count) {
        if (i == LIB_MAX_ITEMS) return;
        g_lib_filed_saved_count++;
    }
    g_lib_filed_saved[i] = {key, hash};
}

// Writes the folders, and the folder lines of each card whose folders changed since they were last written
static void lib_folders_save()
{
    Library &lib = g_app.library;
    Path path = lib_folders_file();
    SHCreateDirectoryExW(0, save_data_dir(g_app.config.save_dir).s, 0);
    FILE *f = file_new(path);
    bool ok = f != 0;
    if (f) {
        for (i32 i = 0; i < lib.folder_count; i++)
            fprintf(f, "folder | %s | %s\r\n", lib_view_word(lib.folders[i].view), lib.folders[i].name);
        ok = file_new_done(f, path);
    }
    static char lines[CLIP_MAX_FOLDERS][80];
    for (i32 k = 0; k < lib.item_count; k++) {
        const LibItem &it = lib.items[k];
        i32 n;
        u64 h = lib_folder_lines(lib_folder_mask(it.key), lines, &n);
        if (h == lib_filed_saved(it.key)) continue;
        const char *values[CLIP_MAX_FOLDERS];
        for (i32 i = 0; i < n; i++) values[i] = lines[i];
        if (lib_note_set(it.key, it.name, 0, "folder", values, n)) lib_filed_saved_set(it.key, h);
        else ok = false;
    }
    if (!ok) lib_message(true, "Couldn't save the folders");
}

// The newest scan's comments, tags and folders as the cards' notes, when it is of the save folder set now and no note
// was written since it began (else a scan is asked for). `force`: whatever list was taken last.
static void lib_notes_apply(bool force)
{
    Library &lib = g_app.library;
    static u32 applied;
    AcquireSRWLockShared(&g_lib.lock);
    bool take = g_lib_notes.list && (force || g_lib_notes.gen != applied) &&
                !_wcsicmp(g_lib_notes.save_dir.s, g_app.config.save_dir.s);
    bool stale = take && g_lib_notes.writes != InterlockedCompareExchange(&g_lib_note_writes, 0, 0);
    if (take && !stale) {
        applied = g_lib_notes.gen;
        g_lib_filed_known = lib.folders_loaded;
        for (i32 i = 0; i < g_clip_comment_count; i++) free(g_clip_comments[i].text);
        g_clip_comment_count = g_clip_tag_count = lib.filed_count = g_lib_filed_saved_count = 0;
        for (i32 i = 0; i < g_lib_notes.count; i++) {
            const LibNoteSnap &s = g_lib_notes.list[i];
            if (s.comment) lib_comment_put(s.key, "", s.comment);
            if (s.tags[0]) lib_tags_put(s.key, "", s.tags);
            u64 mask = 0;
            for (const char *line = s.folders; line && *line;) {
                const char *end = strchr(line, '\n');
                char text[80];
                snprintf(text, sizeof text, "%.*s", (int)(end - line), line);
                char *bar = strchr(text, '|');
                if (bar) {
                    *bar = 0;
                    i32 fi = lib_folder_find(!strcmp(trim(text), "sessions") ? LIB_SESSIONS : LIB_CLIPS, trim(bar + 1));
                    if (fi >= 0) mask |= 1ull << fi;
                }
                line = end + 1;
            }
            if (mask) lib_folder_mask_set(s.key, mask);
            char lines[CLIP_MAX_FOLDERS][80];
            i32 n;
            lib_filed_saved_set(s.key, mask ? lib_folder_lines(mask, lines, &n) : 0);
        }
    }
    ReleaseSRWLockShared(&g_lib.lock);
    if (stale) library_rescan();
}

// Favourites, the rows at the top of the list on the left: <save_dir>\Data\favourites.txt holds a line "<games, clips
// or sessions> | <name>" for each, in the order they were added. clips and sessions are folders of those views.
static i32 lib_favourite_find(const char *list, const char *name)
{
    Library &lib = g_app.library;
    for (i32 i = 0; i < lib.favourite_count; i++)
        if (!strcmp(lib.favourites[i].list, list) && !strcmp(lib.favourites[i].name, name)) return i;
    return -1;
}

static void lib_favourites_parse(char *text)
{
    Library &lib = g_app.library;
    lib.favourite_count = 0;
    for (char *line = text, *next; line && *line && lib.favourite_count < LIB_MAX_FAVOURITES; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        LibFavourite p = {};
        char list[16] = "", name[64] = "";
        if (sscanf(line, "%15[^| ] | %63[^|\r\n]", list, name) != 2) continue;
        char *n = trim(name);
        if (!*n || lib_favourite_find(list, n) >= 0) continue;
        str_set(p.list, list);
        str_set(p.name, n);
        lib.favourites[lib.favourite_count++] = p;
    }
}

static void lib_favourites_save()
{
    Library &lib = g_app.library;
    Path path = lib_favourites_file();
    FILE *f = file_new(path);
    if (!f) {
        lib_message(true, "Couldn't save the favourites");
        return;
    }
    for (i32 i = 0; i < lib.favourite_count; i++) fprintf(f, "%s | %s\r\n", lib.favourites[i].list, lib.favourites[i].name);
    if (!file_new_done(f, path)) lib_message(true, "Couldn't save the favourites");
}

// Makes a row a favourite (below the ones already there) or not.
static void lib_favourite_set(const char *list, const char *name, bool on)
{
    Library &lib = g_app.library;
    if (!lib_lists_ready()) return;
    i32 i = lib_favourite_find(list, name);
    if (on == (i >= 0)) return;
    if (on) {
        if (lib.favourite_count == LIB_MAX_FAVOURITES) {
            lib_message(true, "That's as many favourites as there can be");
            return;
        }
        LibFavourite &p = lib.favourites[lib.favourite_count++];
        str_set(p.list, list);
        str_set(p.name, name);
    } else {
        memmove(&lib.favourites[i], &lib.favourites[i + 1], (lib.favourite_count - i - 1) * sizeof lib.favourites[0]);
        lib.favourite_count--;
    }
    log_line("library: one of the %s %s", list, on ? "favourited" : "unfavourited");
    lib_favourites_save();
}

// The order of a list's rows: its favourites in the order they were added, then the rest as they come. names(i) is row i's name,
// or null for a row that isn't shown.
template <typename F> static i32 lib_favourite_order(const char *list, i32 count, F names, i32 *order)
{
    Library &lib = g_app.library;
    i32 n = 0;
    for (i32 p = 0; p < lib.favourite_count; p++) {
        if (strcmp(lib.favourites[p].list, list)) continue;
        for (i32 i = 0; i < count; i++)
            if (names(i) && !strcmp(names(i), lib.favourites[p].name)) {
                order[n++] = i;
                break;
            }
    }
    for (i32 i = 0; i < count; i++)
        if (names(i) && lib_favourite_find(list, names(i)) < 0) order[n++] = i;
    return n;
}

// A folder name as it can be kept: one line, no '|', trimmed.
static void lib_folder_clean(char (&out)[64], const char *in)
{
    char v[64];
    str_set(v, in);
    for (char *c = v; *c; c++)
        if (*c == '|' || *c == '\t' || *c == '\r' || *c == '\n') *c = *c == '|' ? '/' : ' ';
    str_set(out, trim(v));
}

// Makes a folder in this view called `base`, or "base 2", "base 3"... when that's taken. Its index, or -1.
static i32 lib_folder_new(const char *base)
{
    Library &lib = g_app.library;
    if (!lib_lists_ready()) return -1;
    if (lib.folder_count == LIB_MAX_FOLDERS) {
        lib_message(true, "That's as many folders as there can be");
        return -1;
    }
    char name[64];
    str_set(name, base);
    for (i32 n = 2; lib_folder_find(lib.view, name) >= 0; n++) snprintf(name, sizeof name, "%s %d", base, n);
    i32 i = lib.folder_count++;
    str_set(lib.folders[i].name, name);
    lib.folders[i].view = lib.view;
    log_line("library: a folder made in %s", lib_view_word(lib.view));
    lib_folders_save();
    lib_refilter();
    return i;
}

static void lib_folder_rename(i32 i, const char *to)
{
    Library &lib = g_app.library;
    LibFolder &fo = lib.folders[i];
    char n[64];
    lib_folder_clean(n, to);
    if (!*n || !strcmp(n, fo.name) || !lib_filing_ready()) return;
    if (lib_folder_find(fo.view, n) >= 0) {
        lib_message(true, "There's already a folder called %s", n);
        return;
    }
    if (fo.view == lib.view && !strcmp(lib.folder, fo.name)) str_set(lib.folder, n);
    log_line("library: a folder renamed");
    i32 fav = lib_favourite_find(lib_view_word(fo.view), fo.name);
    str_set(fo.name, n);
    if (fav >= 0) {
        str_set(lib.favourites[fav].name, n);
        lib_favourites_save();
    }
    lib_folders_save();
    lib_refilter();
}

// Deletes a folder; its cards stay where they are.
static void lib_folder_delete(i32 i)
{
    Library &lib = g_app.library;
    LibFolder &fo = lib.folders[i];
    if (!lib_filing_ready()) return;
    if (fo.view == lib.view && !strcmp(lib.folder, fo.name)) lib.folder[0] = 0;
    lib_message(false, "Deleted the folder %s", fo.name);
    lib_favourite_set(lib_view_word(fo.view), fo.name, false);
    memmove(&lib.folders[i], &lib.folders[i + 1], (lib.folder_count - i - 1) * sizeof lib.folders[0]);
    lib.folder_count--;
    u64 low = (1ull << i) - 1;
    for (i32 j = lib.filed_count - 1; j >= 0; j--) {
        u64 m = lib.filed[j].folders;
        lib_folder_mask_set(lib.filed[j].key, (m & low) | (m >> 1 & ~low));
    }
    lib_folders_save();
    lib_refilter();
}

// Puts a card in folder i, or takes it out.
static void lib_folder_put(const LibItem &it, i32 i, bool in)
{
    Library &lib = g_app.library;
    if (!lib_filing_ready()) return;
    u64 m = lib_folder_mask(it.key), b = 1ull << i;
    if (((m & b) != 0) == in) return;
    lib_folder_mask_set(it.key, in ? m | b : m & ~b);
    if (in) lib_message(false, "Added %s to %s", it.name, lib.folders[i].name);
    else lib_message(false, "Took %s out of %s", it.name, lib.folders[i].name);
    lib_folders_save();
    lib_refilter();
}

// The view's game chips and the cards that match the date range, the chip and the search, in the chosen order.
// Which clips show by where they're from: all, Rekodr's own, or other apps' (LibItem.dir). The pill that picks it
// is there while the view holds any of other apps' (g_lib_others).
enum { LIB_FROM_ALL, LIB_FROM_OURS, LIB_FROM_OTHERS, LIB_FROM_COUNT };
static i32 g_lib_from, g_lib_others;

static void lib_refilter()
{
    Library &lib = g_app.library;
    g_lib_others = 0;
    for (i32 i = 0; i < lib.item_count; i++) g_lib_others += lib.items[i].kind == lib.view && lib.items[i].dir;
    if (!g_lib_others) g_lib_from = LIB_FROM_ALL;
    lib.game_count = 0;
    lib.view_count = 0;
    lib.range_count = 0;
    lib.shown_count = 0;
    i32 desktop = 0, other = 0;
    for (i32 f = 0; f < lib.folder_count; f++) lib.folder_items[f] = 0;
    i32 in_folder = lib.folder[0] ? lib_folder_find(lib.view, lib.folder) : -1;
    if (in_folder < 0) lib.folder[0] = 0;
    bool by_folder = g_app.config.side_folders;
    for (i32 i = 0; i < lib.item_count; i++) {
        const LibItem &it = lib.items[i];
        if (it.kind != lib.view) continue;
        lib.view_count++;
        if (!lib_in_range(it.when_us)) continue;
        lib.range_count++;
        u64 fm = lib_folder_mask(it.key);
        for (i32 f = 0; f < LIB_MAX_FOLDERS && fm >> f; f++)
            if (fm >> f & 1) lib.folder_items[f]++;
        const char *g = it.info.game;
        if (!strcmp(g, GAME_DESKTOP)) desktop++;
        else if (!strcmp(g, GAME_NOT_OURS)) other++;
        else {
            i32 k = 0;
            while (k < lib.game_count && strcmp(lib.games[k], g)) k++;
            if (k == lib.game_count && k < LIB_MAX_GAMES - 2) {
                str_set(lib.games[k], g);
                lib.game_items[k] = 0;
                lib.game_count++;
            }
            if (k < lib.game_count) lib.game_items[k]++;
        }
        // The list on the left picks by folder or by game, whichever it shows.
        if (by_folder ? in_folder >= 0 && !(fm >> in_folder & 1) : lib.game[0] && strcmp(lib.game, g)) continue;
        if (g_lib_from != LIB_FROM_ALL && (it.dir != 0) != (g_lib_from == LIB_FROM_OTHERS)) continue;
        if (!lib_name_matches(it.name, it.kind == LIB_SESSIONS, lib.search) &&
            !lib_matches(it.display_name, lib.search) && !lib_matches(g, lib.search) &&
            !lib_matches(lib_comment(it.key), lib.search) &&
            !lib_tags_match(lib_tags(it.key), lib.search))
            continue;
        lib.shown[lib.shown_count++] = i;
    }
    // Games most recent first, then Desktop, then files not ours.
    if (desktop) { str_set(lib.games[lib.game_count], GAME_DESKTOP); lib.game_items[lib.game_count++] = desktop; }
    if (other) { str_set(lib.games[lib.game_count], GAME_NOT_OURS); lib.game_items[lib.game_count++] = other; }
    if (lib.sort != SORT_NEWEST) qsort(lib.shown, lib.shown_count, sizeof lib.shown[0], lib_sort_cmp);
}

static void lib_free_textures()
{
    Library &lib = g_app.library;
    for (i32 i = 0; i < LIB_THUMBS; i++) {
        gpu_release(lib.thumbs[i].srv);
        lib.thumbs[i] = {};
    }
    gpu_release(lib.strip);
    lib.strip = 0;
    lib.strip_key = lib.strip_want = 0;
}

// The slot holding `key`; with `make`, a free one or the least recently shown is given to it.
static LibThumb *lib_thumb_slot(u64 key, bool make)
{
    Library &lib = g_app.library;
    LibThumb *pick = 0;
    for (i32 i = 0; i < LIB_THUMBS; i++) {
        LibThumb *t = &lib.thumbs[i];
        if (t->key == key) return t;
        if (!make || t->pending) continue;
        if (!t->key) { if (!pick || pick->key) pick = t; continue; }
        if (!pick || (pick->key && t->used < pick->used)) pick = t;
    }
    if (!pick) return 0;
    gpu_release(pick->srv);
    *pick = {};
    pick->key = key;
    return pick;
}

static void lib_poster_landed(const LibResult &r); // below

static void lib_take_results()
{
    Library &lib = g_app.library;
    static LibResult got[64];
    AcquireSRWLockExclusive(&g_lib.lock);
    i32 n = g_lib.result_count;
    memcpy(got, g_lib.results, n * sizeof got[0]);
    g_lib.result_count = 0;
    ReleaseSRWLockExclusive(&g_lib.lock);
    for (i32 i = 0; i < n; i++) {
        LibResult &r = got[i];
        if (r.poster) lib_poster_landed(r);
        else if (r.strip) {
            if (!r.failed && r.key == lib.strip_want && g_app.ui.shown) {
                if (lib.strip) lib.strip->Release();
                lib.strip = gpu_texture(r.pixels, r.w, r.h);
                lib.strip_key = r.key;
                lib.strip_frames = r.frames;
            }
        } else if (g_app.ui.shown) {
            LibThumb *t = lib_thumb_slot(r.key, true);
            if (t) {
                t->pending = false;
                t->failed = r.failed;
                if (!r.failed) t->srv = gpu_texture(r.pixels, r.w, r.h);
                t->w = r.w;
                t->h = r.h;
                t->used = ++lib.thumb_clock;
            }
        }
        if (r.pixels) HeapFree(GetProcessHeap(), 0, r.pixels);
    }
}

// The thumbnail for a card, asked for if it isn't there yet. Null until it's ready.
static LibThumb *lib_thumb(const LibItem &it)
{
    Library &lib = g_app.library;
    LibThumb *t = lib_thumb_slot(it.key, false);
    if (t) {
        t->used = ++lib.thumb_clock;
        return t;
    }
    if (!it.probed || it.info.duration <= 0) return 0;
    t = lib_thumb_slot(it.key, true);
    if (!t) return 0;
    t->pending = true;
    t->used = ++lib.thumb_clock;
    LibTask task = {};
    task.kind = LT_THUMB;
    task.key = it.key;
    task.duration = it.info.duration;
    task.path = lib_item_path(it);
    // A clip starts on the moment; a session often starts on a menu or the desktop, so it shows its middle.
    task.poster = it.kind == LIB_SESSIONS ? LIB_STRIP_FRAMES / 2 : 0;
    lib_push(task, false);
    return t;
}

// Asks for an item's whole strip (hover-scrub, the editor's timeline). True once it's the one loaded.
static bool lib_want_strip(const LibItem &it)
{
    Library &lib = g_app.library;
    if (lib.strip_key == it.key && lib.strip) return true;
    if (lib.strip_want != it.key && it.probed && it.info.duration > 0) {
        lib.strip_want = it.key;
        LibTask task = {};
        task.kind = LT_STRIP;
        task.key = it.key;
        task.duration = it.info.duration;
        task.path = lib_item_path(it);
        lib_push(task, true);
    }
    return false;
}

// A page change: thumbnails asked for but not started are dropped, so the new page's come first.
static void lib_drop_queued_thumbs()
{
    if (!g_lib.threads[0]) return;
    AcquireSRWLockExclusive(&g_lib.lock);
    i32 w = 0;
    for (i32 i = 0; i < g_lib.task_count; i++) {
        if (g_lib.tasks[i].kind == LT_THUMB) {
            LibThumb *t = lib_thumb_slot(g_lib.tasks[i].key, false);
            if (t && t->pending) *t = {};
            continue;
        }
        g_lib.tasks[w++] = g_lib.tasks[i];
    }
    g_lib.task_count = w;
    ReleaseSRWLockExclusive(&g_lib.lock);
}

static void lib_message(bool error, const char *fmt, ...);
static void library_rescan();

// Sets `field` to `value` in n cards' files (lib_notes_set), then a rescan shows it
static bool lib_notes_write(const u64 *keys, const char *const *names, i32 n, const char *field, const char *value)
{
    bool ok = lib_notes_set(keys, names, n, field, value);
    if (!ok) lib_message(true, "Couldn't save that for %s", n == 1 ? names[0] : "them");
    library_rescan();
    return ok;
}

// Gives a clip or session a game by hand.
static bool library_set_game(const LibItem &it, const char *game)
{
    char g[64];
    str_set(g, game);
    char *t = trim(g);
    if (!*t || strchr(t, '|')) return false;
    log_line("library: %s is now %s", log_tag(it.name).s, t);
    const char *name = it.name;
    return lib_notes_write(&it.key, &name, 1, "game", t);
}

// A display name for the file `name` at `path` (empty takes it off). Its links show it, or the file's name without it.
static bool library_set_display_name(u64 key, const char *text, const char *name, const wchar_t *path)
{
    log_line("library: display name on %s %s", log_tag(name).s, text[0] ? "set" : "removed");
    char t[128];
    str_set(t, text);
    char *shown = trim(t);
    for (char *c = shown; *c; c++)
        if (*c == '\r' || *c == '\n') *c = ' ';
    const char *v = shown;
    bool ok = lib_note_set(key, name, path, "name", &v, *shown ? 1 : 0);
    library_rescan();
    if (!ok) {
        lib_message(true, "Couldn't save that for %s", name);
        return false;
    }
    r2_retitle(path, path, *shown ? shown : name);
    return true;
}

// A message for the player, for the log: without what is filled in, which can be a clip's, a folder's or a link's name.
// One that is only "%s" is a sentence of Rekodr's own.
static void lib_log_said(const char *fmt, const char *text)
{
    if (!strcmp(fmt, "%s")) return log_line("library: %s", text);
    char said[300];
    i32 n = 0;
    for (const char *p = fmt; *p && n < (i32)sizeof said - 4;) {
        if (*p != '%') {
            said[n++] = *p++;
            continue;
        }
        p += 1 + strcspn(p + 1, "sdu%"); // the program's own formats: %s, %d, %u
        p += *p != 0;
        n += snprintf(said + n, sizeof said - n, "...");
    }
    said[n] = 0;
    log_line("library: %s", said);
}

// What an action did, in the log. A failure (`error`) also shows in the pager row, until the next action succeeds;
// a success only clears it.
static void lib_message(bool error, const char *fmt, ...)
{
    Library &lib = g_app.library;
    char text[sizeof lib.message];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    str_set(lib.message, error ? text : "");
    lib_log_said(fmt, text);
}

static void toast_notice(const char *title, const char *text, bool failed); // toast.cpp
static FILEOP_FLAGS lib_undo_flag();

// A delete went through: a short toast with what went, and how to bring it back when Ctrl+Z can (`undo`)
static void lib_bin_text(i32 gone, i32 in_bin, const char *noun, char *out, i32 cap);
static void lib_stay_text(i32 stay, char *out, i32 cap);

static void lib_deleted(const char *what, bool undo)
{
    lib_message(false, "deleted: %s", what);
    toast_notice(undo ? "Deleted, Ctrl+Z to undo" : "Deleted", what, false);
}

static bool g_lib_title_edit; // the player's title is being renamed in place (lib.rename_key is the clip's)

static void library_close_player()
{
    Library &lib = g_app.library;
    if (g_lib_title_edit) lib.rename_key = 0;
    g_lib_title_edit = false;
    player_close(&lib.player);
    lib.playing = {};
}

static void library_window_shown(bool shown)
{
    if (shown) {
        library_rescan();
        return;
    }
    library_close_player();
    player_close(&g_app.library.hover);
    player_close(&g_app.editor.player); // the editor opens it again when it's next shown
    player_close(&g_app.editor.cam);
    lib_free_textures();
}

// What the clips and sessions hold together, originals and their rendered copies, as of the last scan
static u64 g_lib_folder_bytes;
static void bytes_text(i64 bytes, char *out, i32 cap); // options.cpp

// The selection's delete (lib_items_delete) under way: each video's files go on a thread of their own; on
// LIB_EV_DELETED the share copies and links of those that went go too, and the job is freed.
struct LibDeleteJob {
    Path *files; // LIB_ITEM_FILES a video: lib_item_files, empty paths after
    u64  *keys;  // each video's library key
    bool *went;  // each video's files went (set by lib_delete_thread)
    bool  stopped; // the player answered No to one: it and those after it stay
    u64  *cache_keys; // LIB_ITEM_KEYS a video: lib_item_cache_keys, 0 after
    i32   count; // videos
    Path  cache;
    i64   started_us; // for Ctrl+Z (recycle.cpp)
};
static LibDeleteJob *g_lib_delete_job; // the one running

// The cards a delete took, drawn dimmed (lib_card): all of them while it runs, then those that went until the scan
// after it drops them. Those that couldn't go show as before at once.
static u64 g_lib_dim[LIB_MAX_ITEMS];
static i32 g_lib_dim_count;

static bool lib_dimmed(u64 key)
{
    for (i32 i = 0; i < g_lib_dim_count; i++)
        if (g_lib_dim[i] == key) return true;
    return false;
}

// Files deleted in the app: their notes went to the Recycle Bin in their files, and go from the lists here
static void lib_notes_drop(const u64 *keys, i32 n)
{
    for (i32 i = 0; i < n; i++) {
        lib_comment_put(keys[i], "", "");
        lib_tags_put(keys[i], "", "");
        lib_folder_mask_set(keys[i], 0);
        lib_filed_saved_set(keys[i], 0);
    }
}

// The cards of `job` whose files are in the Recycle Bin, and those files into `sent` for Ctrl+Z. A card's first file
// says whether its files are there (`in_bin`).
static i32 lib_delete_binned(const LibDeleteJob &job, bool (*in_bin)(const wchar_t *, i64), Path *sent, i32 *sent_n)
{
    i32 cards = 0;
    for (i32 i = 0; i < job.count; i++) {
        const Path *files = job.files + LIB_ITEM_FILES * i, *first = 0;
        for (i32 k = 0; k < LIB_ITEM_FILES && !first; k++)
            if (files[k].s[0]) first = &files[k];
        if (!job.went[i] || !first || !in_bin(first->s, job.started_us)) continue;
        cards++;
        for (i32 k = 0; k < LIB_ITEM_FILES; k++)
            if (files[k].s[0]) sent[(*sent_n)++] = files[k];
    }
    return cards;
}

static void lib_delete_job_free(LibDeleteJob *job)
{
    free(job->files);
    free(job->keys);
    free(job->went);
    free(job->cache_keys);
    free(job);
}

// The cache's unused sweep (cache.cpp), once the library has been read and the games list is there: the art and
// lookups of every game with clips or sessions shown are kept.
static void lib_unused_sweep()
{
    const Library &lib = g_app.library;
    AcquireSRWLockShared(&g_gamedb.lock);
    bool loaded = g_gamedb.index != 0;
    ReleaseSRWLockShared(&g_gamedb.lock);
    if (!lib.scanned || lib.scanning || !loaded) return;
    static char keep[LIB_MAX_ITEMS][48];
    static char names[LIB_MAX_ITEMS][64];
    i32 n = 0, named = 0;
    for (i32 i = 0; i < lib.item_count; i++) {
        const char *g = lib.items[i].info.game;
        if (!g[0] || !strcmp(g, GAME_DESKTOP) || !strcmp(g, GAME_NOT_OURS)) continue;
        bool seen = false;
        for (i32 k = 0; k < named && !seen; k++) seen = !strcmp(names[k], g);
        if (seen) continue;
        str_set(names[named++], g);
        GameInfo info;
        if (gamedb_for_art(g, &info) && info.id[0]) str_set(keep[n++], info.id);
    }
    cache_sweep(keep, n);
}

static void library_on_event(const Event &e)
{
    Library &lib = g_app.library;
    switch (e.a) {
    case LIB_EV_SCANNED: {
        AcquireSRWLockShared(&g_lib.lock);
        lib.item_count = g_lib.item_count;
        memcpy(lib.items, g_lib.items, lib.item_count * sizeof lib.items[0]);
        memcpy(lib.older, g_lib.older, sizeof lib.older);
        g_lib_folder_bytes = g_lib.older_bytes;
        for (i32 i = 0; i < lib.item_count; i++)
            if (!lib.items[i].dir) g_lib_folder_bytes += lib.items[i].size + lib.items[i].render_size;
        bool running = g_lib.scan_running || g_lib.scan_queued;
        ReleaseSRWLockShared(&g_lib.lock);
        if (!lib.deleting && !running) g_lib_dim_count = 0; // those that went are out of the list now
        lib.scanned = true;
        lib.scanning = running;
        if (lib.folders_loaded || lib.folders_unread) lib_notes_apply(false);
        lib_refilter();
        lib_unused_sweep();
        break;
    }
    case LIB_EV_RESULTS: lib_take_results(); break;
    case LIB_EV_WAKE: ui_wake(); break;
    case LIB_EV_DELETED: {
        i32 all = (i32)(e.b >> 32), gone = (i32)(e.b & 0xffffffff);
        lib.deleting = false;
        bool stopped = false;
        i32 in_bin = 0;
        if (LibDeleteJob *job = g_lib_delete_job) { // the share copies, links and notes of those that went go too
            g_lib_delete_job = 0;
            g_lib_dim_count = 0;
            Path *sent = (Path *)malloc(job->count * LIB_ITEM_FILES * sizeof(Path));
            i32 sent_n = 0;
            for (i32 i = 0; i < job->count; i++)
                if (job->went[i]) {
                    share_clip_delete(job->keys[i]);
                    g_lib_dim[g_lib_dim_count++] = job->keys[i];
                }
            if (lib_undo_flag()) in_bin = lib_delete_binned(*job, recycle_went, sent, &sent_n);
            if (in_bin) recycle_undo_push(sent, sent_n, in_bin, job->started_us);
            stopped = job->stopped;
            free(sent);
            lib_notes_drop(g_lib_dim, g_lib_dim_count);
            lib_delete_job_free(job);
        }
        if (gone == all || stopped) {
            char what[96];
            lib_bin_text(gone, in_bin, lib_noun(gone), what, sizeof what);
            if (stopped) lib_stay_text(all - gone, what, sizeof what);
            if (gone) lib_deleted(what, in_bin > 0);
            else lib_message(false, "Nothing deleted, %d %s %s", all, lib_noun(all), all == 1 ? "stays" : "stay");
        }
        else lib_message(true, "%d of %d %s couldn't be deleted", all - gone, all, lib_noun(all));
        library_rescan();
        break;
    }
    }
}

// The clipboard holds the file itself, so it pastes into Discord, Explorer or a chat as a file. A test copy never
// touches the clipboard, and goes on as if it had.
static bool clipboard_copy_file(const wchar_t *path)
{
    if (is_test_copy()) return log_line("library: a test copy doesn't copy %s", log_tag(path).s), true;
    size_t n = wcslen(path);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + (n + 2) * sizeof(wchar_t));
    if (!mem) return false;
    DROPFILES *df = (DROPFILES *)GlobalLock(mem);
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    memcpy((u8 *)df + sizeof(DROPFILES), path, n * sizeof(wchar_t)); // then two nulls, from GMEM_ZEROINIT
    GlobalUnlock(mem);
    if (!OpenClipboard(g_app.ui.hwnd)) {
        GlobalFree(mem);
        return false;
    }
    EmptyClipboard();
    bool ok = SetClipboardData(CF_HDROP, mem) != 0;
    CloseClipboard();
    if (!ok) GlobalFree(mem);
    return ok;
}

// Opens Explorer on the file's folder with the file picked, on a thread of its own: SHOpenFolderAndSelectItems can
// take 20 s to return, and the window would hang that long.
static DWORD WINAPI show_in_folder_thread(void *arg)
{
    wchar_t *path = (wchar_t *)arg;
    CoInitializeEx(0, COINIT_APARTMENTTHREADED);
    PIDLIST_ABSOLUTE pidl = 0;
    if (SUCCEEDED(SHParseDisplayName(path, 0, &pidl, 0, 0))) {
        SHOpenFolderAndSelectItems(pidl, 0, 0, 0);
        CoTaskMemFree(pidl);
    }
    CoUninitialize();
    free(path);
    return 0;
}

static void show_in_folder(const wchar_t *path)
{
    if (off_screen()) {
        log_line("off screen: not showing %s in Explorer", log_tag(path).s);
        return;
    }
    wchar_t *copy = _wcsdup(path);
    if (!copy) return;
    HANDLE t = CreateThread(0, 0, show_in_folder_thread, copy, 0, 0);
    if (t) CloseHandle(t);
    else free(copy);
}

// ---------------------------------------------------------------------------------------------------------------
// Drawing

static void fmt_size(u64 bytes, char *out, i32 cap)
{
    if (bytes >= (1ull << 30)) snprintf(out, cap, "%.1f GB", bytes / 1073741824.0);
    else if (bytes >= (1ull << 20)) snprintf(out, cap, "%.0f MB", bytes / 1048576.0);
    else snprintf(out, cap, "%.0f KB", bytes / 1024.0);
}

// Days since 1601 in local time, for "today" and the Library's periods.
static i64 local_day(i64 us, SYSTEMTIME *out)
{
    SYSTEMTIME t = local_time(us);
    if (out) *out = t;
    FILETIME ft;
    SystemTimeToFileTime(&t, &ft);
    return (i64)((((u64)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 864000000000ull);
}

// The Library's heading for a time, the period it falls in: "Today", "Yesterday", "This week", "Last week",
// "This month", "Last month", then the month ("September", "May 2024" when not this year). A week starts on Monday
// (1601-01-01, day 0, was one). Returns the period's key: cards next to each other with the same key share a
// heading. `out` may be null.
static i64 lib_period(i64 us, char *out, i32 cap)
{
    SYSTEMTIME t, now;
    i64 day = local_day(us, &t), today = local_day(now_us(), &now), week = today - today % 7;
    i64 month = now.wYear * 12 + now.wMonth - 1, its = t.wYear * 12 + t.wMonth - 1;
    const char *name = 0;
    i64 key = its;
    if (day >= today) name = "Today", key = -1;
    else if (day == today - 1) name = "Yesterday", key = -2;
    else if (day >= week) name = "This week", key = -3;
    else if (day >= week - 7) name = "Last week", key = -4;
    else if (its == month) name = "This month", key = -5;
    else if (its == month - 1) name = "Last month", key = -6;
    if (!out) return key;
    if (name) snprintf(out, cap, "%s", name);
    else if (t.wYear == now.wYear) snprintf(out, cap, "%s", month_name(t.wMonth));
    else snprintf(out, cap, "%s %d", month_name(t.wMonth), t.wYear);
    return key;
}

// A clip's own date and time: "7 Oct 5:32 pm", with the year when it isn't this one (or 17:32, by the clock setting)
static void fmt_when(i64 us, char *out, i32 cap)
{
    SYSTEMTIME t, now;
    local_day(us, &t);
    local_day(now_us(), &now);
    char hm[16];
    fmt_hm(t, hm, sizeof hm);
    if (t.wYear == now.wYear) snprintf(out, cap, "%d %.3s %s", t.wDay, month_name(t.wMonth), hm);
    else snprintf(out, cap, "%d %.3s %d %s", t.wDay, month_name(t.wMonth), t.wYear, hm);
}

// What a name from the template in Options holds, read back with that template: {game}, and the date and time.
struct NameParts {
    const char *game;
    i32         game_len, year, month, day, hour, minute;
};

// Whether s matches the template from tmpl on. A template's characters a file name can't hold were dropped when
// it was named, so they're skipped here too; {game} takes as little as lets the rest match.
static bool name_match(const char *tmpl, const char *s, NameParts *p)
{
    static const char *const tokens[] = {"{game}", "{YYYY}", "{YY}", "{MM}", "{DD}", "{hh}", "{mm}", "{ss}"};
    while (*tmpl) {
        i32 k = 0;
        while (k < COUNT(tokens) && strncmp(tmpl, tokens[k], strlen(tokens[k]))) k++;
        if (k == COUNT(tokens)) {
            if (strchr("<>:\"/\\|?*", *tmpl) || (u8)*tmpl < 32) { tmpl++; continue; }
            if (*s != *tmpl) {
                if (*s) return false;
                for (; *tmpl; tmpl++) // the end of a name was trimmed of spaces and dots
                    if (*tmpl != ' ' && *tmpl != '.' && !strchr("<>:\"/\\|?*", *tmpl)) return false;
                return true;
            }
            tmpl++, s++;
            continue;
        }
        const char *rest = tmpl + strlen(tokens[k]);
        if (k == 0) {
            for (i32 n = 1; s[n - 1]; n++) {
                p->game = s;
                p->game_len = n;
                if (name_match(rest, s + n, p)) return true;
            }
            return false;
        }
        i32 digits = k == 1 ? 4 : 2, v = 0;
        for (i32 i = 0; i < digits; i++) {
            if (!isdigit((u8)s[i])) return false;
            v = v * 10 + s[i] - '0';
        }
        if (k == 1) p->year = v;
        else if (k == 2) p->year = 2000 + v;
        else if (k == 3) p->month = v;
        else if (k == 4) p->day = v;
        else if (k == 5) p->hour = v;
        else if (k == 6) p->minute = v;
        s += digits;
        tmpl = rest;
    }
    return !*s;
}

// Names in this form are read whatever the template: Calvin's clips saved before the default left out the year
// carry it.
static const char SAVE_NAME_DMY[] = "{game} {hh}-{mm} {DD}-{MM}-{YYYY}";

// Reads a name with the template, else as SAVE_NAME_DMY: false unless it holds a valid date. t gets the local date
// and time, copy a " (2)" ending kept off it. A name with no year (as the default makes) is from the last year in
// which its day isn't after `near_us` (the file's time; 0 = now).
static bool lib_name_read(const char *tmpl, const char *name, NameParts &p, SYSTEMTIME &t, char (&copy)[16],
                          i64 near_us = 0)
{
    char stem[300]; // " (2)": a second file of the same name
    const char *forms[] = {tmpl, SAVE_NAME_DMY};
    bool read = false;
    for (i32 f = 0; f < COUNT(forms) && !read; f++) {
        copy[0] = 0;
        str_set(stem, name);
        size_t n = strlen(stem);
        if (n && stem[n - 1] == ')') {
            size_t i = n - 1;
            while (i && isdigit((u8)stem[i - 1])) i--;
            if (i >= 2 && i < n - 1 && stem[i - 1] == '(' && stem[i - 2] == ' ') {
                str_set(copy, stem + i - 2);
                stem[i - 2] = 0;
            }
        }
        p = {0, 0, 0, 0, 0, -1, 0};
        read = name_match(forms[f], stem, &p);
        if (!read && copy[0]) {
            str_set(stem, name); // the " (n)" may belong to the name itself
            copy[0] = 0;
            p = {0, 0, 0, 0, 0, -1, 0};
            read = name_match(forms[f], stem, &p);
        }
    }
    if (!read) return false;
    if (!p.year && p.month) {
        SYSTEMTIME at;
        local_day(near_us ? near_us : now_us(), &at);
        p.year = at.wYear - (p.month * 32 + p.day > at.wMonth * 32 + at.wDay + 1 ? 1 : 0); // a day's slack for zones
    }
    if (!p.year || p.month < 1 || p.month > 12 || p.day < 1 || p.day > 31 || p.hour > 23 || p.minute > 59) return false;
    if (p.game) p.game = name + (p.game - stem); // stem is a copy of the start of name
    t = {};
    t.wYear = (WORD)p.year, t.wMonth = (WORD)p.month, t.wDay = (WORD)p.day;
    t.wHour = (WORD)(p.hour < 0 ? 0 : p.hour), t.wMinute = (WORD)p.minute;
    FILETIME ft;
    return SystemTimeToFileTime(&t, &ft) != 0;
}

// When a clip or session is from: the time in its name (by the template), else `mtime_us`
static i64 lib_name_us(const char *tmpl, const char *name, i64 mtime_us)
{
    NameParts p;
    SYSTEMTIME local, utc;
    char copy[16];
    if (!lib_name_read(tmpl, name, p, local, copy, mtime_us) || !TzSpecificLocalTimeToSystemTime(0, &local, &utc))
        return mtime_us;
    FILETIME ft;
    SystemTimeToFileTime(&utc, &ft);
    return ((((i64)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - 116444736000000000LL) / 10;
}

// A read name's {game}, where "Clip" or none is the desktop
static void lib_name_game(const NameParts &p, char *out, i32 cap)
{
    char g[256] = "";
    if (p.game) snprintf(g, sizeof g, "%.*s", (int)p.game_len, p.game);
    char *s = trim(g);
    snprintf(out, cap, "%s", !*s || !_stricmp(s, "Clip") ? GAME_DESKTOP : s);
}

// The game in a file name from the save template `tmpl`: its {game}, where "Clip" or none is the desktop. A name
// the template doesn't read isn't one of ours.
static void game_from_name(const char *tmpl, const char *name, char *out, i32 cap)
{
    NameParts p;
    SYSTEMTIME t;
    char copy[16];
    if (!lib_name_read(tmpl, name, p, t, copy)) {
        snprintf(out, cap, "%s", GAME_NOT_OURS);
        return;
    }
    lib_name_game(p, out, cap);
}

// The game in the name of a video Rekodr didn't save, when it is sure: the name starts with a game `known` knows
// and the rest is only numbers (a date and time) and words other recorders add, as in ShadowPlay's "Overwatch 2
// 2024.01.15 - 20.14.03.02.DVR" or the Game Bar's "Minecraft 2024-01-15 20-14-03". The longest such start wins.
// Discord's clips end in "_<uuid>" instead ("Overwatch_13f42b6b-cc7a-4451-a7ad-d0e082dfde9e"): the whole start
// before it, its '_' as spaces, is the game when `known` knows it ("Screen_1" and typed titles give none).
// `known` puts a game's own name in its out and says whether it is one.
static bool game_guess(const char *name, bool (*known)(const char *, char *, i32), char *out, i32 cap)
{
    size_t whole = strlen(name);
    if (whole > 37 && name[whole - 37] == '_') {
        const char *u = name + whole - 36;
        bool uuid = true;
        for (i32 i = 0; i < 36; i++)
            uuid = uuid && (i == 8 || i == 13 || i == 18 || i == 23 ? u[i] == '-' : isxdigit((u8)u[i]) != 0);
        if (uuid) {
            char start[128];
            snprintf(start, sizeof start, "%.*s", (int)(whole - 37), name);
            for (char *c = start; *c; c++)
                if (*c == '_') *c = ' ';
            char *s = trim(start);
            return *s && known(s, out, cap);
        }
    }
    static const char *const extra[] = {"dvr", "clip", "replay", "am", "pm"};
    enum { MAX_WORDS = 24 };
    i32 at[MAX_WORDS], len[MAX_WORDS], n = 0;
    for (const char *s = name; *s && n < MAX_WORDS;) {
        while (*s == ' ' || *s == '_' || *s == '-' || *s == '.') s++;
        if (!*s) break;
        const char *w = s;
        while (*s && *s != ' ' && *s != '_' && *s != '-' && *s != '.') s++;
        at[n] = (i32)(w - name), len[n++] = (i32)(s - w);
    }
    // The first word from which the rest is plain: every word numbers or one of the extra ones, with a number of
    // two or more digits among them
    i32 plain = n;
    bool number = false;
    for (i32 i = n - 1; i > 0; i--) {
        const char *w = name + at[i];
        bool digits = true;
        for (i32 c = 0; c < len[i]; c++) digits = digits && isdigit((u8)w[c]);
        bool word = false;
        for (const char *e : extra) word = word || ((i32)strlen(e) == len[i] && !_strnicmp(w, e, len[i]));
        if (!digits && !word) break;
        if (digits && len[i] >= 2) number = true;
        if (number) plain = i;
    }
    if (plain == n) return false;
    for (i32 k = n - 1; k >= 1; k--) { // the start: words 0 to k-1, then plain words to the end
        if (k < plain) break;
        char start[128];
        snprintf(start, sizeof start, "%.*s", at[k - 1] + len[k - 1], name);
        bool letter = false;
        for (const char *c = start; *c; c++) letter = letter || isalpha((u8)*c);
        if (letter && known(start, out, cap)) return true;
    }
    return false;
}

// A game in the games list, by its name (gamedb_by_name), for game_guess.
static bool game_known(const char *name, char *out, i32 cap)
{
    GameInfo g;
    if (!gamedb_by_name(name, &g)) return false;
    snprintf(out, cap, "%s", g.name);
    return true;
}

// The name a clip or session is shown with. A name from the template in Options shows when it is from, as
// "27 Nov 2026 14:32" (the clock as Options sets it; "27 Nov 2026 14:32 (2)" for a second file of that name), and
// the line under it says the game. Any other name is shown as it is.
static void lib_shown_name(const char *name, bool session, char *out, i32 cap)
{
    snprintf(out, cap, "%s", name);
    NameParts p;
    SYSTEMTIME t;
    char copy[16], hm[16] = "";
    if (!lib_name_read(session ? g_app.config.session_names : g_app.config.clip_names, name, p, t, copy)) return;
    if (p.hour >= 0) {
        hm[0] = ' ';
        fmt_hm(t, hm + 1, sizeof hm - 1);
    }
    snprintf(out, cap, "%d %.3s %d%s%s", t.wDay, month_name(t.wMonth), t.wYear, hm, copy);
}

// Whether a name is shown as its date and time (lib_shown_name), so a line under it needn't say when it is from.
static bool lib_name_dated(const char *name, bool session)
{
    NameParts p;
    SYSTEMTIME t;
    char copy[16];
    return lib_name_read(session ? g_app.config.session_names : g_app.config.clip_names, name, p, t, copy);
}

// A small label on a dark pill over a picture: a clip's length, its track count, the zoom. Returns its width.
static f32 badge(ImDrawList *dl, ImVec2 corner, bool right, bool bottom, const char *text)
{
    ImGui::PushFont(g_font_small);
    f32 px = kit_px(6), py = kit_px(2);
    ImVec2 ts = ImGui::CalcTextSize(text);
    f32 w = ts.x + 2 * px, h = ts.y + 2 * py;
    ImVec2 a(floorf(right ? corner.x - w : corner.x), floorf(bottom ? corner.y - h : corner.y));
    dl->AddRectFilled(a, ImVec2(a.x + w, a.y + h), IM_COL32(0, 0, 0, 192), h / 2);
    dl->AddText(ImVec2(a.x + px, a.y + py), IM_COL32(240, 240, 240, 255), text);
    ImGui::PopFont();
    return w;
}

// ---------------------------------------------------------------------------------------------------------------
// Controls the library, the player and the editor share. Generic enough to move to the kit in ui.cpp.

// A play triangle on a dark disc.
static void lib_play_mark(ImDrawList *dl, ImVec2 c, f32 r)
{
    dl->AddCircleFilled(c, r, IM_COL32(0, 0, 0, 150));
    f32 t = r * 0.40f;
    dl->AddTriangleFilled(ImVec2(c.x - t * 0.7f, c.y - t), ImVec2(c.x - t * 0.7f, c.y + t), ImVec2(c.x + t * 1.1f, c.y),
                          IM_COL32_WHITE);
}

// A menu row with a program's own icon in place of a glyph.
static bool lib_menu_item_app(ID3D11ShaderResourceView *icon, const char *label)
{
    f32 h = kit_px(28), w = kit_px(216), is = kit_px(18);
    ImVec2 a = ImGui::GetCursorScreenPos();
    char id[96];
    snprintf(id, sizeof id, "##%s", label);
    bool clicked = ImGui::Selectable(id, false, 0, ImVec2(w, h));
    uit_item(label);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + kit_px(2));
    if (clicked) dev_click("menu", label);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 iy = floorf(a.y + (h - is) / 2);
    if (icon) dl->AddImage((ImTextureID)(intptr_t)icon, ImVec2(a.x + kit_px(9), iy), ImVec2(a.x + kit_px(9) + is, iy + is));
    ImVec2 ts = ImGui::CalcTextSize(label);
    dl->AddText(ImVec2(a.x + kit_px(36), floorf(a.y + (h - ts.y) / 2)), col32(COL_TEXT), label);
    return clicked;
}

// A row of the games list: the game's icon (a tile with its first letter when it has none), its name, and how
// many it has on the right, with a star left of that when it's a favourite. The picked one is lit.
// Collapsed, only the icon, where it was.
static bool lib_game_item(const char *game, const char *label, i32 count, bool active, f32 w, bool collapsed,
                          const char *glyph = 0, bool favourite = false)
{
    f32 h = kit_px(30), is = kit_px(20);
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::PushID(label); // rows that share an ID stack (All, the folders, New folder) differ by their label
    bool clicked = ImGui::InvisibleButton("##game", ImVec2(w, h));
    ImGui::PopID();
    uit_item(label);
    bool hot = ImGui::IsItemHovered();
    if (collapsed) kit_tip(label);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + kit_px(2)); // rows 2 apart
    if (clicked) dev_click("menu", label);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    // Lit a little inside the row, so the rows above and below stay apart
    if (active || hot)
        dl->AddRectFilled(ImVec2(a.x + kit_px(2), a.y + kit_px(2)), ImVec2(a.x + w - kit_px(2), a.y + h - kit_px(2)),
                          col32(active ? COL_HOVER : COL_PANEL2), kit_px(6));
    ImVec2 i0(a.x + kit_px(8), floorf(a.y + (h - is) / 2)), i1(i0.x + is, i0.y + is);
    ID3D11ShaderResourceView *icon = game ? game_icon(game) : 0;
    if (icon) {
        dl->AddImageRounded((ImTextureID)icon, i0, i1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, kit_px(5));
    } else if (game) {
        dl->AddRectFilled(i0, i1, col32(COL_HOVER), kit_px(5));
        char letter[8];
        ui_first_letter(game, letter);
        ImVec2 ls = g_font_bold->CalcTextSizeA(g_font_bold->FontSize, FLT_MAX, 0, letter);
        dl->AddText(g_font_bold, g_font_bold->FontSize, ImVec2(floorf(i0.x + (is - ls.x) / 2), floorf(i0.y + (is - ls.y) / 2)),
                    col32(COL_DIM), letter);
    } else {
        ImGui::PushFont(g_font_icon);
        const char *ic = glyph ? glyph : ICON_APPS;
        ImVec2 gs = ImGui::CalcTextSize(ic);
        dl->AddText(ImVec2(floorf(i0.x + (is - gs.x) / 2), floorf(i0.y + (is - gs.y) / 2)), col32(COL_DIM), ic);
        ImGui::PopFont();
    }
    if (collapsed) return clicked;
    char n[16] = "";
    if (count >= 0) snprintf(n, sizeof n, "%d", count);
    ImVec2 ts = ImGui::CalcTextSize(label), ns = ImGui::CalcTextSize(n);
    f32 ty = floorf(a.y + (h - ts.y) / 2), nx = a.x + w - kit_px(10) - ns.x, text_end = nx - kit_px(10);
    if (favourite) { // at the same spot on every favourite row, clear of a count up to four digits
        f32 psz = kit_px(12), slot = ImGui::CalcTextSize("0000").x;
        ImVec2 ps = g_font_icon->CalcTextSizeA(psz, FLT_MAX, 0, ICON_STAR_FILL);
        f32 px = floorf(a.x + w - kit_px(10) - slot - kit_px(6) - ps.x);
        dl->AddText(g_font_icon, psz, ImVec2(px, floorf(a.y + (h - ps.y) / 2)), col32(COL_TEXT), ICON_STAR_FILL);
        text_end = ImMin(text_end, px - kit_px(6));
    }
    dl->PushClipRect(ImVec2(a.x, a.y), ImVec2(text_end, a.y + h), true);
    dl->AddText(ImVec2(i1.x + kit_px(10), ty), col32(active ? COL_WHITE : COL_TEXT), label);
    dl->PopClipRect();
    dl->AddText(ImVec2(nx, ty), col32(COL_DIM), n);
    return clicked;
}

// A pill of the Library's header that drops a list: an optional picture, its label from the left and an arrow on
// the right, outlined in white when `on`: when what it is set to narrows what is shown.
static bool lib_pill(const char *id, const char *label, f32 w, bool on, ID3D11ShaderResourceView *picture = 0)
{
    f32 h = ImGui::GetFrameHeight(), round = h / 2;
    ImVec2 a = ImGui::GetCursorScreenPos(), z(a.x + w, a.y + h);
    bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h)) && !kit_closed_here(ImGui::GetItemID());
    uit_item(id);
    if (clicked) dev_click("pill", label);
    bool hot = ImGui::IsItemHovered();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    kit_lift(dl, a, z, round);
    dl->AddRectFilled(a, z, col32(hot ? COL_HOVER : COL_PANEL2), round);
    f32 ty = floorf(a.y + (h - g_font->FontSize) / 2);
    if (on) dl->AddRect(a, z, col32(COL_WHITE, 0.7f), round, 0, kit_px(1));
    f32 x = a.x + kit_px(12), is = kit_px(20);
    if (picture) {
        ImVec2 i0(x - kit_px(3), floorf(a.y + (h - is) / 2));
        dl->AddImageRounded((ImTextureID)picture, i0, ImVec2(i0.x + is, i0.y + is), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, kit_px(3));
        x = i0.x + is + kit_px(8);
    }
    f32 cw = g_font_small->CalcTextSizeA(g_font_small->FontSize, FLT_MAX, 0, ICON_DOWN).x, cx = z.x - kit_px(12) - cw;
    dl->AddText(g_font_small, g_font_small->FontSize, ImVec2(cx, floorf(a.y + (h - g_font_small->FontSize) / 2)), col32(COL_DIM), ICON_DOWN);
    dl->PushClipRect(ImVec2(x, a.y), ImVec2(cx - kit_px(6), z.y), true);
    dl->AddText(g_font, g_font->FontSize, ImVec2(x, ty), col32(COL_TEXT), label);
    dl->PopClipRect();
    return clicked;
}

// ---------------------------------------------------------------------------------------------------------------
// The Library screen

// Opens a clip in the player, from its start: pointing at a card only previews it.
static void library_play(const LibItem &it)
{
    Library &lib = g_app.library;
    player_close(&lib.hover);
    if (g_lib_title_edit) lib.rename_key = 0;
    g_lib_title_edit = false;
    lib.playing = it;
    lib.player.id = 0;
    player_open(&lib.player, lib_item_path(it), 0, true);
}

// The item before (dir -1) or after (1) the one playing in the Library's list as it's shown, with its filter and
// sort; -1 at either end or when the one playing isn't in the list.
static i32 lib_playing_next(i32 dir)
{
    Library &lib = g_app.library;
    for (i32 s = 0; s < lib.shown_count; s++)
        if (lib.items[lib.shown[s]].key == lib.playing.key)
            return s + dir >= 0 && s + dir < lib.shown_count ? lib.shown[s + dir] : -1;
    return -1;
}

static void lib_view_reset();

// Plays the clip before or after the one playing, from its start, unzoomed.
static void lib_play_next(i32 dir)
{
    i32 i = lib_playing_next(dir);
    if (i < 0) return;
    lib_view_reset();
    library_play(g_app.library.items[i]);
}

static void lib_rename_start(const LibItem &it, bool display_name = false);
static void lib_folder_rename_start(i32 i);

// After the screen is drawn: the card preview stops once no card has the mouse.
static void library_hover_end_frame()
{
    Library &lib = g_app.library;
    if (lib.hover_frame != ImGui::GetFrameCount()) {
        lib.hover_key = 0;
        player_close(&lib.hover);
    }
}

static char g_game_pick_typed[64]; // what the picker opens with
static bool g_game_pick_show;      // `show game`: the editor's picker opens

// A row of the game picker: a game in the library, one from the games list (gamedb_find_local), one from the art
// service, or the name as typed (a custom game).
enum GamePickKind : u8 { PICK_LIBRARY, PICK_LIST, PICK_ONLINE, PICK_TYPED };
struct GamePickRow {
    char name[64];
    i32  year;
    u8   kind; // GamePickKind
};

// The picker's rows for what's typed, at most `max`: a library or list game that is exactly what's typed first, then
// the library's games (`games`, n_games of them) that match, then the games list's (`local`, n_local), then the art
// service's (`online`, n_online), and last, with something typed and `typed_ok`, the name as typed unless a row has it
// already. A name is one row, however it's written. The art service's answer only adds rows below the others.
static i32 game_pick_rows(const char *typed, const char (*games)[64], i32 n_games, const char (*local)[128], i32 n_local,
                          const char (*online)[128], const i32 *online_years, i32 n_online, GamePickRow *rows, i32 max,
                          bool typed_ok = true)
{
    char q[64], want[128], letters[128];
    str_set(q, typed);
    char *tq = trim(q);
    gdb_letters(tq, want, sizeof want);
    typed_ok = typed_ok && *tq;
    i32 n = 0, cap = typed_ok ? max - 1 : max; // the last row is kept for the name as typed
    auto add = [&](const char *name, i32 year, u8 kind) {
        if (n >= cap || !name[0]) return;
        gdb_letters(name, letters, sizeof letters);
        for (i32 d = 0; d < n; d++) {
            char seen[128];
            gdb_letters(rows[d].name, seen, sizeof seen);
            if (!strcmp(seen, letters)) return;
        }
        str_set(rows[n].name, name);
        rows[n].year = year;
        rows[n++].kind = kind;
    };
    for (i32 pass = 0; pass < 2; pass++) { // 0: what's typed, exactly; 1: the rest
        for (i32 i = 0; i < n_games; i++) {
            const char *g = games[i];
            if (!strcmp(g, GAME_NOT_OURS) || (*tq && !lib_matches(g, tq))) continue;
            gdb_letters(g, letters, sizeof letters);
            if (pass == 1 || (*tq && !strcmp(letters, want))) add(g, 0, PICK_LIBRARY);
        }
        for (i32 i = 0; i < n_local; i++) {
            gdb_letters(local[i], letters, sizeof letters);
            if (pass == 1 || !strcmp(letters, want)) add(local[i], 0, PICK_LIST);
        }
    }
    for (i32 i = 0; i < n_online; i++) add(online[i], online_years[i], PICK_ONLINE);
    if (typed_ok) {
        cap = max;
        add(tq, 0, PICK_TYPED);
    }
    return n;
}

// Whether a pick is a game the art service may be told of: one from the games list or the art service, or a real
// game in the library.
static bool game_pick_known(const GamePickRow &r)
{
    return r.kind == PICK_LIST || r.kind == PICK_ONLINE ||
           (r.kind == PICK_LIBRARY && !game_is_none(r.name) && !game_is_custom(r.name));
}

// A pick has been filed: one typed is a custom game from now on, and one from the games list or the art service isn't
// (and keeps its key, gamedb_game_picked).
static void game_pick_filed(const GamePickRow &r)
{
    if (r.kind == PICK_TYPED) game_set_custom(r.name, true);
    else if (r.kind == PICK_LIST || r.kind == PICK_ONLINE) {
        game_set_custom(r.name, false);
        gamedb_game_picked(r.name);
    }
}

// "Change game": a search box over the games (game_pick_rows). The library's games and the games list answer each
// key at once; the art service is asked once the text stays the same a moment, and its answer shows only while it
// is for the text in the box. One row is lit: the first, or the one the arrow keys or the mouse moved to, and it
// stays lit when rows come in under it. Enter picks the row lit as it was last drawn, never one still to come. The
// rows and the line under them keep their place. `current` is the game whose name is in the accent colour. `games`
// are the first rows (the library's when not given), and `typed_ok` offers the name as typed as a new game. The
// popup `id` is opened by the caller; returns the row picked, else null.
static const GamePickRow *lib_game_pick(const char *id, const char *current, const char (*games)[64] = 0,
                                        i32 n_games = 0, bool typed_ok = true)
{
    Library &lib = g_app.library;
    bool lib_rows = !games;
    if (lib_rows) {
        games = lib.games;
        n_games = lib.game_count;
    }
    const i32 ROWS = 7;
    static char typed[64];
    static f64 changed_at;
    static GamePickRow rows[ROWS], drawn[ROWS], picked;
    static i32 lit, drawn_n;
    ImGui::SetNextWindowSize(ImVec2(kit_px(360), 0));
    kit_popup_style_push(10);
    bool open = ImGui::BeginPopup(id);
    kit_popup_style_pop();
    if (!open) return 0;
    if (ImGui::IsWindowAppearing()) {
        str_set(typed, g_game_pick_typed);
        g_game_pick_typed[0] = 0;
        changed_at = ImGui::GetTime();
        lit = drawn_n = 0;
        ImGui::SetKeyboardFocusHere();
    }
    // The search box: framed like the inputs in Options' popups
    ImGui::PushStyleColor(ImGuiCol_FrameBg, rgb(COL_HOVER));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(kit_px(12), kit_px(10)));
    ImGui::SetNextItemWidth(-1);
    bool enter = ImGui::InputTextWithHint("##game_q", "Search for a game", typed, sizeof typed,
                                          ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    bool edited = ImGui::IsItemEdited();
    if (edited) {
        changed_at = ImGui::GetTime();
        lit = 0;
    }
    const GamePickRow *got = 0;
    if (enter && lit < drawn_n) {
        picked = drawn[lit];
        got = &picked;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) lit = ImMin(lit + 1, ImMax(drawn_n - 1, 0));
    if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) lit = ImMax(lit - 1, 0);
    char sq[64];
    str_set(sq, typed);
    char *ts = trim(sq);
    static char local[ROWS][128], online[8][128];
    static i32 online_years[8];
    i32 nl = gamedb_find_local(ts, local, ROWS);
    // The art service is asked once the text has stayed the same a moment, not for each key
    bool settled = ImGui::GetTime() - changed_at > 0.2;
    if (*ts && !settled) ui_wake(); // drawn on until it settles, so the search goes out then
    i32 no = *ts && settled ? gamedb_find_online(ts, online, online_years, 8) : *ts ? -1 : 0;
    i32 n = game_pick_rows(typed, games, n_games, local, nl, online, online_years, ImMax(no, 0), rows, ROWS, typed_ok);
    // New rows come in under the lit one; should it move all the same, the light goes with it
    if (!edited && lit < drawn_n && (lit >= n || strcmp(rows[lit].name, drawn[lit].name) || rows[lit].kind != drawn[lit].kind))
        for (i32 i = 0; i < n; i++)
            if (!strcmp(rows[i].name, drawn[lit].name) && rows[i].kind == drawn[lit].kind) lit = i;
    lit = ImMin(lit, ImMax(n - 1, 0));

    f32 w = ImGui::GetContentRegionAvail().x, rh = kit_px(38), is = kit_px(26);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 l0 = ImGui::GetCursorScreenPos();
    l0.y += kit_px(4);
    bool moved = ImGui::GetIO().MouseDelta.x != 0 || ImGui::GetIO().MouseDelta.y != 0;
    for (i32 i = 0; i < n; i++) {
        const GamePickRow &r = rows[i];
        ImVec2 r0(l0.x, l0.y + i * rh);
        ImGui::SetCursorScreenPos(r0);
        ImGui::PushID(i);
        if (ImGui::Selectable("##game_row", i == lit, 0, ImVec2(w, rh - kit_px(2))) && !got) {
            picked = r;
            got = &picked;
        }
        char row_name[48];
        snprintf(row_name, sizeof row_name, "row %s", r.name);
        uit_target(row_name, ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
        if (moved && ImGui::IsItemHovered()) lit = i;
        ImGui::PopID();
        // The icon: the game's, else a glyph (a controller for a custom game, the monitor for Desktop) or a tile
        ImVec2 i0(r0.x + kit_px(6), floorf(r0.y + (rh - kit_px(2) - is) / 2));
        bool custom = r.kind == PICK_TYPED || (r.kind == PICK_LIBRARY && game_is_custom(r.name));
        // A library game's as on its card; the others' fetched once typing stops
        ID3D11ShaderResourceView *icon = custom ? 0 : r.kind == PICK_LIBRARY ? game_icon(r.name) : game_db_icon(r.name, settled);
        const char *glyph = custom ? ICON_GAME : !strcmp(r.name, GAME_DESKTOP) ? ICON_MONITOR : 0;
        if (icon) dl->AddImageRounded((ImTextureID)icon, i0, ImVec2(i0.x + is, i0.y + is), ImVec2(0, 0), ImVec2(1, 1),
                                      IM_COL32_WHITE, kit_px(5));
        else if (glyph) {
            ImGui::PushFont(g_font_icon);
            ImVec2 gs = ImGui::CalcTextSize(glyph);
            dl->AddText(ImVec2(floorf(i0.x + (is - gs.x) / 2), floorf(i0.y + (is - gs.y) / 2)), col32(COL_DIM), glyph);
            ImGui::PopFont();
        } else game_initials_tile(dl, r.name, i0, is, kit_px(5));
        char note[16] = "", label[96];
        if (r.kind == PICK_LIBRARY && lib_rows) str_set(note, "In the library");
        else if (r.year) snprintf(note, sizeof note, "%d", r.year);
        if (r.kind == PICK_TYPED) snprintf(label, sizeof label, "Use \"%s\" as a new game", r.name);
        else str_set(label, r.name);
        f32 right = r0.x + w - kit_px(8);
        if (note[0]) {
            f32 nw = g_font_small->CalcTextSizeA(g_font_small->FontSize, FLT_MAX, 0, note).x;
            right -= nw;
            dl->AddText(g_font_small, g_font_small->FontSize,
                        ImVec2(right, floorf(r0.y + (rh - kit_px(2) - g_font_small->FontSize) / 2)), col32(COL_FAINT), note);
            right -= kit_px(10);
        }
        text_clipped(dl, ImVec2(i0.x + is + kit_px(10), floorf(r0.y + (rh - kit_px(2) - ImGui::GetFontSize()) / 2)),
                     right - (i0.x + is + kit_px(10)), col32(!strcmp(r.name, current) ? COL_WHITE : COL_DIM), label);
    }
    memcpy(drawn, rows, n * sizeof rows[0]);
    drawn_n = n;
    ImGui::SetCursorScreenPos(ImVec2(l0.x, l0.y + ROWS * rh));
    kit_dim(no < 0 ? "Searching..." : n ? " " : "Type the game's name");
    if (got) ImGui::CloseCurrentPopup();
    else if (ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    return got;
}

// The picker for one card: a pick files `it` under the game, and a known one is told to the art service
// (gamedb_clip_game). True when the game changed.
static bool lib_game_picker(const char *id, LibItem &it)
{
    const GamePickRow *r = lib_game_pick(id, it.info.game);
    if (!r || !strcmp(r->name, it.info.game) || !library_set_game(it, r->name)) return false;
    bool known = game_pick_known(*r);
    game_pick_filed(*r);
    char was[sizeof it.info.game];
    str_set(was, it.info.game);
    str_set(it.info.game, r->name);
    if (known) gamedb_clip_game(it, was, r->name);
    return true;
}

// A game field (the editor's): the game with its icon, or "None", on a button `w` wide that opens the picker under it.
// True when the game changed.
static bool lib_game_field(const char *id, LibItem &it, f32 w)
{
    ImGui::PushID(id);
    ImVec2 a = ImGui::GetCursorScreenPos();
    f32 fh = ImGui::GetFrameHeight();
    bool hit = ImGui::InvisibleButton("##field", ImVec2(w, fh));
    bool hot = ImGui::IsItemHovered();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, ImVec2(a.x + w, a.y + fh), col32(hot ? COL_HOVER : COL_PANEL2), ImGui::GetStyle().FrameRounding);
    f32 pad = ImGui::GetStyle().FramePadding.x, ty = floorf(a.y + (fh - ImGui::GetFontSize()) / 2);
    ImGui::PushFont(g_font_icon);
    ImVec2 cs = ImGui::CalcTextSize(ICON_DOWN);
    dl->AddText(ImVec2(a.x + w - pad - cs.x, floorf(a.y + (fh - cs.y) / 2)), col32(COL_DIM), ICON_DOWN);
    ImGui::PopFont();
    f32 is = kit_px(20), tx = a.x + pad + is + kit_px(10);
    game_icon_tile(dl, it.info.game, ImVec2(a.x + pad, a.y + (fh - is) / 2), is, kit_px(4));
    text_clipped(dl, ImVec2(tx, ty), a.x + w - 2 * pad - cs.x - tx, col32(it.info.game[0] ? COL_TEXT : COL_DIM),
                 it.info.game[0] ? it.info.game : "None");
    if (hit || g_game_pick_show) ImGui::OpenPopup("game_pick");
    g_game_pick_show = false;
    ImGui::SetNextWindowPos(ImVec2(a.x, a.y + fh + kit_px(4)), ImGuiCond_Appearing);
    bool changed = lib_game_picker("game_pick", it);
    ImGui::PopID();
    return changed;
}

// The Comment dialog: the card's name, a box for the comment (several lines) and Cancel / Save. lib_comment_open asks for it; lib_comment_dialog draws it, where the card menu and the player are.
static LibItem g_comment_item;
static char    g_comment_buf[LIB_COMMENT_MAX + 1];
static bool    g_comment_ask, g_comment_focus;

static void lib_comment_open(const LibItem &it)
{
    g_comment_item = it;
    str_set(g_comment_buf, lib_comment(it.key));
    g_comment_ask = g_comment_focus = true;
}

// Saves a file's comment (empty takes it off).
static bool library_set_comment(u64 key, const char *text, const char *name)
{
    char t[LIB_COMMENT_MAX + 1];
    str_set(t, text);
    char *s = trim(t);
    if (!strcmp(s, lib_comment(key))) return true;
    lib_comment_put(key, name, s);
    log_line("library: comment on %s %s", log_tag(name).s, *s ? "set" : "removed");
    lib_refilter();
    if (lib_comment_store(key, name)) return true;
    lib_message(true, "Couldn't save the comment on %s", name);
    return false;
}

// A box for a comment, w x h, with a dim hint while it's empty. True when it's left after a change.
static bool lib_comment_box(const char *id, char *buf, i32 cap, f32 w, f32 h)
{
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::InputTextMultiline(id, buf, cap, ImVec2(w, h), ImGuiInputTextFlags_NoHorizontalScroll);
    bool done = ImGui::IsItemDeactivatedAfterEdit();
    if (!buf[0] && !ImGui::IsItemActive()) {
        ImVec2 pad = ImGui::GetStyle().FramePadding;
        ImGui::GetWindowDrawList()->AddText(ImVec2(a.x + pad.x, a.y + pad.y), col32(COL_FAINT), "Add a comment");
    }
    return done;
}

static void lib_comment_dialog()
{
    if (g_comment_ask) ImGui::OpenPopup("Comment");
    g_comment_ask = false;
    if (!kit_dialog_begin("Comment")) return;
    f32 w = kit_px(460);
    ImGui::PushFont(g_font_title);
    ImGui::TextUnformatted("Comment");
    ImGui::PopFont();
    char shown[300];
    const LibItem &it = g_comment_item;
    if (it.display_name[0]) str_set(shown, it.display_name);
    else lib_shown_name(it.name, it.kind == LIB_SESSIONS, shown, sizeof shown);
    ImVec2 n = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(w, ImGui::GetTextLineHeight()));
    text_clipped(ImGui::GetWindowDrawList(), n, w, col32(COL_DIM), shown);
    ImGui::Dummy(ImVec2(1, kit_px(4)));
    if (g_comment_focus) {
        ImGui::SetKeyboardFocusHere();
        g_comment_focus = false;
    }
    lib_comment_box("##comment", g_comment_buf, sizeof g_comment_buf, w, 7 * ImGui::GetTextLineHeight() + 2 * ImGui::GetStyle().FramePadding.y);
    ImGui::Dummy(ImVec2(1, kit_px(8)));
    i32 b = kit_dialog_pair(ICON_SAVE "  Save", KIT_PRIMARY, n.x + w);
    if (b == 1) library_set_comment(it.key, g_comment_buf, it.name);
    if (b) ImGui::CloseCurrentPopup();
    else if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
    kit_dialog_end();
}

// The Details dialog: a clip's or session's file and, for a rendered clip, the original it was made from; what
// Share made from it; and its links, the newest first. All from what is kept on this PC: no service is asked, so
// whether a link works is what the history says. lib_details_open asks for it; lib_details_dialog draws it. The
// files are probed on a thread of their own, so the dialog opens at once and fills in.
static LibItem g_details_item;
static bool    g_details_ask;
static struct {
    SRWLOCK    lock;
    u32        id;                  // the dialog's opening; a probe for an older one is dropped
    bool       done[2], ok[2];      // the file's probe, the original's
    MediaProbe probe[2];
} g_details;

struct LibDetailsJob {
    u32  id;
    Path path[2]; // "" = none
};

static DWORD WINAPI lib_details_probe(void *param)
{
    LibDetailsJob *job = (LibDetailsJob *)param;
    static MediaProbe p;
    for (i32 i = 0; i < 2; i++) {
        char err[256];
        bool ok = job->path[i].s[0] && export_probe(job->path[i], &p, err, sizeof err);
        AcquireSRWLockExclusive(&g_details.lock);
        if (g_details.id == job->id) {
            g_details.ok[i] = ok;
            if (ok) g_details.probe[i] = p;
            g_details.done[i] = true;
        }
        ReleaseSRWLockExclusive(&g_details.lock);
    }
    delete job;
    ui_wake();
    return 0;
}

static void lib_details_open(const LibItem &it)
{
    g_details_item = it;
    g_details_ask = true;
    LibDetailsJob *job = new LibDetailsJob{};
    AcquireSRWLockExclusive(&g_details.lock);
    job->id = ++g_details.id;
    g_details.done[0] = g_details.done[1] = g_details.ok[0] = g_details.ok[1] = false;
    ReleaseSRWLockExclusive(&g_details.lock);
    job->path[0] = lib_playable_path(it);
    if (it.rendered) job->path[1] = lib_item_path(it);
    HANDLE t = CreateThread(0, 0, lib_details_probe, job, 0, 0);
    if (t) CloseHandle(t);
    else delete job;
}

static void lib_details_dialog()
{
    if (g_details_ask) ImGui::OpenPopup("Details");
    g_details_ask = false;
    if (!kit_dialog_begin("Details")) return;
    const LibItem &it = g_details_item;
    f32 w = kit_px(560), key_w = kit_px(130), row_h = ImGui::GetTextLineHeightWithSpacing();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImGui::PushFont(g_font_title);
    ImGui::TextUnformatted("Details");
    ImGui::PopFont();
    char shown[300];
    if (it.display_name[0]) str_set(shown, it.display_name);
    else lib_shown_name(it.name, it.kind == LIB_SESSIONS, shown, sizeof shown);
    ImVec2 n = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(w, ImGui::GetTextLineHeight()));
    text_clipped(dl, n, w, col32(COL_DIM), shown);
    ImGui::Dummy(ImVec2(1, kit_px(6)));

    MediaProbe probe[2];
    bool done[2], ok[2];
    AcquireSRWLockShared(&g_details.lock);
    for (i32 i = 0; i < 2; i++) done[i] = g_details.done[i], ok[i] = g_details.ok[i], probe[i] = g_details.probe[i];
    ReleaseSRWLockShared(&g_details.lock);

    ImGui::BeginChild("##details", ImVec2(w, kit_px(440)), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    dl = ImGui::GetWindowDrawList();
    f32 cw = ImGui::GetContentRegionAvail().x;
    auto heading = [&](const char *text) {
        ImGui::Dummy(ImVec2(1, kit_px(6)));
        ImGui::PushFont(g_font_small);
        ImGui::PushStyleColor(ImGuiCol_Text, col32(COL_FAINT));
        ImGui::TextUnformatted(text);
        ImGui::PopStyleColor();
        ImGui::PopFont();
    };
    // A row: its name on the left, dim, and what it is beside it, cut to fit
    auto row = [&](const char *key, const char *value) {
        ImVec2 a = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(cw, row_h));
        dl->AddText(a, col32(COL_DIM), key);
        text_clipped(dl, ImVec2(a.x + key_w, a.y), cw - key_w, col32(COL_TEXT), value);
        if (ImGui::IsItemHovered() && ImGui::CalcTextSize(value).x > cw - key_w) kit_tip(value);
    };
    // A file: what it is, from its probe, and where it is
    auto file_rows = [&](i32 k, const Path &path, u64 size) {
        char v[1100];
        if (!done[k]) row("", "Reading the file...");
        else if (!ok[k]) row("", "The file couldn't be read");
        else {
            const MediaProbe &p = probe[k];
            fmt_time(p.duration, v, sizeof v);
            row("Length", v);
            const MediaStreamInfo *video = 0;
            i32 audio = 0;
            for (i32 i = 0; i < p.stream_count; i++) {
                if (p.streams[i].type == 'v' && !p.streams[i].cover && !video) video = &p.streams[i];
                if (p.streams[i].type == 'a') audio++;
            }
            if (video) {
                snprintf(v, sizeof v, "%d x %d", video->width, video->height);
                row("Resolution", v);
                snprintf(v, sizeof v, "%.4g fps", video->fps);
                row("Frame rate", v);
                row("Video codec", video->codec);
            }
            snprintf(v, sizeof v, "%d", audio);
            row("Audio tracks", v);
        }
        fmt_size(size, v, sizeof v);
        row("Size", v);
        wide_to_utf8(path.s, v, sizeof v);
        row("Path", v);
    };

    char v[600];
    heading(it.kind == LIB_SESSIONS ? "SESSION" : "CLIP");
    row("Game", it.info.game[0] ? it.info.game : GAME_DESKTOP);
    fmt_when(it.when_us, v, sizeof v);
    row("Recorded", v);
    file_rows(0, lib_playable_path(it), it.rendered && it.render_size ? it.render_size : it.size);
    if (it.rendered) {
        heading("ORIGINAL");
        file_rows(1, lib_item_path(it), it.size);
    }

    // What Share made from it: the files kept (each a file while it's there), and each link's small copy, the
    // one chat apps' cards play
    static R2Share links[R2_MAX_SHARES];
    i32 link_n = r2_history(links, COUNT(links)), mine = 0;
    share_made_load();
    heading("MADE FROM IT");
    i32 made = 0;
    for (i32 i = g_made.count - 1; i >= 0; i--) {
        const ShareMade &m = g_made.items[i];
        if (m.lib_key != it.key || share_is_link(m.what)) continue;
        wchar_t wp[MAX_PATH];
        utf8_to_wide(m.what, wp, COUNT(wp));
        WIN32_FILE_ATTRIBUTE_DATA fa = {};
        if (!GetFileAttributesExW(wp, GetFileExInfoStandard, &fa)) continue;
        char size[32], when[64];
        fmt_size(((u64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow, size, sizeof size);
        fmt_when(m.made_us, when, sizeof when);
        const char *file = strrchr(m.what, '\\');
        snprintf(v, sizeof v, "%s, %s - %s", size, when, file ? file + 1 : m.what);
        row("Share copy", v);
        made++;
    }
    for (i32 i = 0; i < link_n; i++) {
        const R2Share &s = links[i];
        if (s.lib_key != it.key) continue;
        mine++;
        if (s.social != 1) continue;
        char when[64];
        fmt_when(s.uploaded_us / 1000 * 1000, when, sizeof when);
        snprintf(v, sizeof v, "%d x %d, %s", s.social_w, s.social_h, when);
        row("Discord preview", v);
        made++;
    }
    if (!made) row("", "Nothing yet");

    // Its links: the newest that plays or is paused first, to copy, then the others
    heading("LINKS");
    if (!mine) row("", "None yet");
    bool current = true;
    for (i32 i = 0; i < link_n; i++) {
        const R2Share &s = links[i];
        if (s.lib_key != it.key) continue;
        bool live = r2_share_live(s);
        const char *state = live ? (s.edited ? "Old version" : "Works")
                                 : s.paused && !s.removed ? "Paused" : s.removed ? "Removed" : "Ended";
        char when[64];
        fmt_when(s.uploaded_us, when, sizeof when);
        snprintf(v, sizeof v, "%s - %s", state, when);
        ImGui::PushID(i);
        if (current && (live || (s.paused && !s.removed))) {
            current = false;
            row("Current link", v);
            ImVec2 a = ImGui::GetCursorScreenPos();
            f32 bs = ImGui::GetFrameHeight();
            ImGui::Dummy(ImVec2(cw, bs));
            text_clipped(dl, ImVec2(a.x + key_w, a.y + floorf((bs - ImGui::GetTextLineHeight()) / 2)),
                         cw - key_w - bs - kit_px(6), col32(COL_TEXT), s.url);
            ImGui::SetCursorScreenPos(ImVec2(a.x + cw - bs, a.y));
            kit_next_tip("Copy the link");
            if (kit_icon_button(ICON_COPY, "##copy")) {
                ImGui::SetClipboardText(s.url);
                lib_message(false, "Link copied");
            }
            ImGui::SetCursorScreenPos(ImVec2(a.x, a.y + bs + ImGui::GetStyle().ItemSpacing.y));
        } else {
            row("Earlier link", v);
            row("", s.url);
        }
        ImGui::PopID();
    }
    ImGui::EndChild();

    ImGui::Dummy(ImVec2(1, kit_px(8)));
    f32 bw = kit_dialog_button_w("Close", "Close");
    ImGui::SetCursorScreenPos(ImVec2(n.x + w - bw, ImGui::GetCursorScreenPos().y));
    if (kit_dialog_button("Close", COL_PANEL2, COL_HOVER, COL_TEXT, bw) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        ImGui::CloseCurrentPopup();
    kit_dialog_end();
}

// The Tags dialog: the card's name, a chip for every tag in the library (lit when the card has it, a click puts it on
// or takes it off), a box that adds a new one on Enter, and Cancel / Save. The chips sit in a box of a set height so
// nothing below them moves as tags are added. lib_tags_open asks for it; lib_tags_dialog draws it.
static LibItem g_tags_item;
static char    g_tags_buf[LIB_TAGS_MAX], g_tags_new[LIB_TAG_MAX];
static bool    g_tags_ask, g_tags_focus;

static void lib_tags_open(const LibItem &it)
{
    g_tags_item = it;
    str_set(g_tags_buf, lib_tags(it.key));
    g_tags_new[0] = 0;
    g_tags_ask = g_tags_focus = true;
}

// A tag as typed made into one: lower case, no '#' in front, no comma or '|', no spaces at either end.
static void lib_tag_clean(const char *in, char *out, i32 cap)
{
    i32 n = 0;
    while (*in == ' ' || *in == '#') in++;
    for (; *in && n < cap - 1; in++)
        if (*in != ',' && *in != '|') out[n++] = (char)tolower((unsigned char)*in);
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
}

// Puts tag on or takes it off a comma-separated list. False when the list has no room for it.
static bool lib_tag_set(char *tags, i32 cap, const char *tag, bool on)
{
    if (!*tag || lib_tag_has(tags, tag) == on) return true;
    if (on) {
        i32 n = (i32)strlen(tags), k = (i32)strlen(tag);
        if (n + (n ? 1 : 0) + k >= cap) return false;
        snprintf(tags + n, cap - n, "%s%s", n ? "," : "", tag);
        return true;
    }
    char out[LIB_TAGS_MAX] = "";
    i32 o = 0;
    size_t len = strlen(tag);
    for (const char *s = tags; *s;) {
        const char *e = strchr(s, ',');
        size_t l = e ? (size_t)(e - s) : strlen(s);
        if (!(l == len && !_strnicmp(s, tag, len)) && o + (i32)l + 1 < (i32)sizeof out)
            o += snprintf(out + o, sizeof out - o, "%s%.*s", o ? "," : "", (int)l, s);
        if (!e) break;
        s = e + 1;
    }
    snprintf(tags, cap, "%s", out);
    return true;
}

// Saves a file's tags (empty takes them off).
static bool library_set_tags(u64 key, const char *tags, const char *name)
{
    if (!strcmp(tags, lib_tags(key))) return true;
    lib_tags_put(key, name, tags);
    log_line("library: tags on %s %s", log_tag(name).s, *tags ? "set" : "removed");
    lib_refilter();
    if (lib_tags_store(key, name)) return true;
    lib_message(true, "Couldn't save the tags on %s", name);
    return false;
}

static int lib_tag_cmp(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

// Every tag in the library and in list, each once, in A-Z order. The count.
static i32 lib_tag_names(const char *list, char (*out)[LIB_TAG_MAX], i32 max)
{
    i32 n = 0;
    for (i32 i = -1; i < g_clip_tag_count; i++) {
        const char *tags = i < 0 ? list : g_clip_tags[i].tags;
        for (const char *s = tags; *s && n < max;) {
            const char *e = strchr(s, ',');
            i32 l = e ? (i32)(e - s) : (i32)strlen(s);
            char t[LIB_TAG_MAX];
            snprintf(t, sizeof t, "%.*s", l, s);
            i32 k = 0;
            while (k < n && strcmp(out[k], t)) k++;
            if (k == n && t[0]) snprintf(out[n++], LIB_TAG_MAX, "%s", t);
            if (!e) break;
            s = e + 1;
        }
    }
    qsort(out, n, sizeof out[0], lib_tag_cmp);
    return n;
}

static void lib_tags_dialog()
{
    if (g_tags_ask) ImGui::OpenPopup("Tags");
    g_tags_ask = false;
    if (!kit_dialog_begin("Tags")) return;
    f32 w = kit_px(460);
    ImGui::PushFont(g_font_title);
    ImGui::TextUnformatted("Tags");
    ImGui::PopFont();
    char shown[300];
    const LibItem &it = g_tags_item;
    if (it.display_name[0]) str_set(shown, it.display_name);
    else lib_shown_name(it.name, it.kind == LIB_SESSIONS, shown, sizeof shown);
    ImVec2 n = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(w, ImGui::GetTextLineHeight()));
    text_clipped(ImGui::GetWindowDrawList(), n, w, col32(COL_DIM), shown);
    ImGui::Dummy(ImVec2(1, kit_px(4)));

    // The chips, wrapped, in a box three rows high that scrolls past that
    static char names[128][LIB_TAG_MAX];
    i32 count = lib_tag_names(g_tags_buf, names, COUNT(names));
    f32 fh = ImGui::GetFrameHeight(), gap = kit_px(6);
    ImGui::BeginChild("##tag_chips", ImVec2(w, 3 * fh + 2 * gap), ImGuiChildFlags_None);
    if (!count) ImGui::TextColored(rgb(COL_FAINT), "No tags yet. Type one below");
    f32 x0 = ImGui::GetCursorScreenPos().x, right = x0 + w - ImGui::GetStyle().ScrollbarSize;
    for (i32 i = 0; i < count; i++) {
        char label[LIB_TAG_MAX + 8];
        snprintf(label, sizeof label, "%s##tag%d", names[i], i);
        f32 cw = kit_chip_w(names[i]);
        if (i) {
            ImGui::SameLine(0, gap);
            if (ImGui::GetCursorScreenPos().x + cw > right) ImGui::SetCursorScreenPos(ImVec2(x0, ImGui::GetCursorScreenPos().y + fh + gap));
        }
        bool on = lib_tag_has(g_tags_buf, names[i]);
        if (kit_chip(label, on)) lib_tag_set(g_tags_buf, sizeof g_tags_buf, names[i], !on);
    }
    kit_scroll_fade_window(COL_PANEL2);
    ImGui::EndChild();
    ImGui::Dummy(ImVec2(1, kit_px(2)));

    // A new tag: Enter puts it on and keeps the box for the next
    if (g_tags_focus) {
        ImGui::SetKeyboardFocusHere();
        g_tags_focus = false;
    }
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::SetNextItemWidth(w);
    if (ImGui::InputText("##new_tag", g_tags_new, sizeof g_tags_new, ImGuiInputTextFlags_EnterReturnsTrue)) {
        char t[LIB_TAG_MAX];
        lib_tag_clean(g_tags_new, t, sizeof t);
        if (lib_tag_set(g_tags_buf, sizeof g_tags_buf, t, true)) g_tags_new[0] = 0;
        ImGui::SetKeyboardFocusHere(-1);
    }
    if (!g_tags_new[0] && !ImGui::IsItemActive()) {
        ImVec2 pad = ImGui::GetStyle().FramePadding;
        ImGui::GetWindowDrawList()->AddText(ImVec2(a.x + pad.x, a.y + pad.y), col32(COL_FAINT), "Add a tag");
    }
    ImGui::Dummy(ImVec2(1, kit_px(8)));
    i32 b = kit_dialog_pair(ICON_SAVE "  Save", KIT_PRIMARY, n.x + w);
    if (b == 1) library_set_tags(it.key, g_tags_buf, it.name);
    if (b) ImGui::CloseCurrentPopup();
    else if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
    kit_dialog_end();
}

// ---------------------------------------------------------------------------------------------------------------
// Share (share.cpp) and links (r2.cpp): Share makes a file or a link and puts it on the clipboard; Share again in the
// Shared list uploads a removed link's file again. The jobs under way, then what they did or why one failed, show in
// a note at the bottom of the window.

enum { LIB_UPLOADS_MAX = 8 };
struct LibUpload {
    u32  id;
    bool share; // a share_start job, else an r2 one (Share again)
    bool handed; // the r2 job's link went out before its upload ended (R2Job.early)
    char name[128];
};
static LibUpload g_lib_uploads[LIB_UPLOADS_MAX]; // oldest first
static i32 g_lib_upload_count;
static char g_lib_note[200];
static bool g_lib_note_error;
static bool g_lib_note_link; // the note is about a link: it shows the link glyph, else the share glyph
static i64 g_lib_note_us;  // when the note was set; it shows for a few seconds

static void lib_note(bool error, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vsnprintf(g_lib_note, sizeof g_lib_note, fmt, args);
    va_end(args);
    g_lib_note_error = error;
    g_lib_note_link = false;
    g_lib_note_us = now_us();
    lib_log_said(fmt, g_lib_note);
    ui_wake();
}

// The note for a link that went on the clipboard
static void lib_note_link(const char *name)
{
    lib_note(false, "Link copied: %s", name);
    g_lib_note_link = true;
}

// What an upload is doing; its progress starts again at each step.
static const char *lib_upload_verb(R2State s)
{
    return s == R2_QUEUED ? "Waiting to upload" : s == R2_PREPARING ? "Compressing for upload" : "Uploading";
}

// A size as Cloudflare counts it, in thousands: "3.2 GB", "10 GB", "640 MB".
static void lib_r2_size(i64 bytes, char *out, i32 cap)
{
    f64 gb = (f64)bytes / R2_GB;
    if (gb >= 100 || (gb >= 1 && gb == (f64)(i64)gb)) snprintf(out, cap, "%.0f GB", gb);
    else if (gb >= 1) snprintf(out, cap, "%.1f GB", gb);
    else snprintf(out, cap, "%.0f MB", (f64)bytes / 1e6);
}

static void lib_upload_add(u32 id, const char *name, bool share = false)
{
    for (i32 i = 0; i < g_lib_upload_count; i++)
        if (g_lib_uploads[i].share == share && g_lib_uploads[i].id == id) return; // a Share given again
    LibUpload &u = g_lib_uploads[g_lib_upload_count++];
    u.id = id;
    u.share = share;
    u.handed = false;
    snprintf(u.name, sizeof u.name, "%s", name);
    ui_wake();
}

// A job in that list as the note and the Shared list show it.
struct LibJobNow {
    bool link;     // it ends in a link
    bool waiting;  // not started yet: no percent
    f32  progress; // 0..1 in the current step
    char verb[32]; // "Compressing", "Uploading"
};

static LibJobNow lib_job_now(const LibUpload &u)
{
    LibJobNow n = {};
    if (u.share) {
        ShareJobView j = share_job(u.id);
        n.link = j.kind == SHARE_LINK;
        n.progress = j.progress;
        str_set(n.verb, j.verb[0] ? j.verb : "Sharing");
    } else {
        R2Job j = r2_job(u.id);
        n.link = true;
        n.waiting = j.state == R2_QUEUED;
        n.progress = n.waiting ? 0 : j.progress;
        str_set(n.verb, lib_upload_verb(j.state));
    }
    return n;
}

// Options, on the page with Sharing.
static void lib_open_sharing()
{
    g_app.options.tab = OPT_INTEGRATIONS;
    ui_show(SCREEN_OPTIONS);
}

// The hosts a link can go to without R2: the player's uploaders (.sxcu), each by its name (link_uploaders) and the
// one shown. Read again every few seconds, and at once after an uploader is added.
struct LinkHostName {
    char name[64], label[64];
};
static LinkHostName g_link_names[16];
static i32 g_link_name_count = -1;
static f64 g_link_names_at;

static i32 link_host_names()
{
    f64 t = ImGui::GetTime();
    if (g_link_name_count >= 0 && t - g_link_names_at < 3) return g_link_name_count;
    g_link_names_at = t;
    i32 n = 0;
    static char stems[16][64];
    static Uploader u;
    i32 m = uploader_list(stems, COUNT(stems));
    for (i32 i = 0; i < m && n < (i32)COUNT(g_link_names); i++, n++) {
        char why[160];
        str_set(g_link_names[n].name, stems[i]);
        str_set(g_link_names[n].label, uploader_load(stems[i], &u, why, sizeof why) && u.name[0] ? u.name : stems[i]);
    }
    return g_link_name_count = n;
}

// Where `name` is in a comma-separated list (link_uploaders), -1 when it isn't.
static i32 hosts_find(const char *hosts, const char *name)
{
    i32 at = 0;
    size_t nl = strlen(name);
    for (const char *p = hosts; *p; at++) {
        const char *end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == nl && !_strnicmp(p, name, len)) return at;
        if (!end) break;
        p = end + 1;
    }
    return -1;
}

// Takes `name` out of a comma-separated list (link_uploaders), or puts it on the end when it isn't there.
static void hosts_toggle(char *hosts, i32 cap, const char *name)
{
    char out[256] = "";
    bool had = false;
    for (const char *p = hosts; *p;) {
        const char *end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p), l = strlen(out);
        if (len == strlen(name) && !_strnicmp(p, name, len)) had = true;
        else if (len) snprintf(out + l, sizeof out - l, "%s%.*s", l ? "," : "", (int)len, p);
        if (!end) break;
        p = end + 1;
    }
    if (!had) {
        size_t l = strlen(out);
        snprintf(out + l, sizeof out - l, "%s%s", l ? "," : "", name);
    }
    snprintf(hosts, cap, "%s", out);
}

// A size in MiB as a chip shows it: "50 MB", "1 GB", "1.5 GB"
static void share_size_label(f32 mb, char *out, i32 cap)
{
    if (mb >= 1024) snprintf(out, cap, "%g GB", floorf(mb / 1024 * 10 + 0.5f) / 10);
    else snprintf(out, cap, "%.0f MB", mb);
}

// Whether links may go to the uploader named `name`.
static bool link_host_on(const char *name)
{
    return hosts_find(g_app.config.link_uploaders, name) >= 0;
}

// Switches the uploader `stem` on or off for links (link_uploaders). The caller saves the settings.
static void link_uploader_set(const char *stem, bool on)
{
    Config &c = g_app.config;
    if ((hosts_find(c.link_uploaders, stem) >= 0) != on) hosts_toggle(c.link_uploaders, sizeof c.link_uploaders, stem);
}

// Options' Add uploader...: copies the .sxcu file in (uploader_add) and switches it on. `stem` gets its name, or
// `why` says why it can't be used. The caller saves the settings.
static bool link_uploader_add(const wchar_t *file, char *stem, i32 stem_cap, char *why, i32 why_cap)
{
    if (!uploader_add(file, stem, stem_cap, why, why_cap)) return false;
    link_uploader_set(stem, true);
    g_link_name_count = -1;
    return true;
}

// Options' remove: deletes the uploader's file and switches it off. The caller saves the settings.
static bool link_uploader_remove(const char *stem)
{
    link_uploader_set(stem, false);
    g_link_name_count = -1;
    return uploader_remove(stem);
}

// A link can be made: R2 is set up, or an uploader that's on is there to take it.
static bool links_any_host()
{
    if (r2_ready()) return true;
    i32 n = link_host_names();
    for (i32 i = 0; i < n; i++)
        if (link_host_on(g_link_names[i].name)) return true;
    return false;
}

// The host a share went to as shown: an uploader's name, "" for R2.
static void share_host_label(const R2Share &s, char *out, i32 cap)
{
    out[0] = 0;
    if (s.host == HOST_CUSTOM) {
        const char *slash = strchr(s.key, '/');
        snprintf(out, cap, "%.*s", (int)(slash ? slash - s.key : (i64)strlen(s.key)), s.key);
        i32 n = link_host_names();
        for (i32 i = 0; i < n; i++)
            if (!_stricmp(g_link_names[i].name, out)) snprintf(out, cap, "%s", g_link_names[i].label);
    }
}

static void ed_share(ShareKind kind, const char *host = 0); // editor.cpp
static bool edit_now(const Path &file, EditRecord *e, u32 ms); // editor.cpp
static bool edit_is_default(const EditRecord &e);        // editor.cpp
static void editor_refresh_shares(); // editor.cpp

enum LibEdit { LIB_EDIT_NONE, LIB_EDIT_HAS, LIB_EDIT_UNREAD };

// A card's edit, in `rec`, the editor's unsaved changes included: none (the whole file is shared), one, or one that is
// there but can't be read, tried for up to `wait_ms`. With that one nothing is shared: what the player cut out would go
// along.
static LibEdit lib_item_edit(const LibItem &it, EditRecord *rec, u32 wait_ms = 0)
{
    if (!edit_now(lib_edit_path(it), rec, wait_ms)) return LIB_EDIT_UNREAD;
    return edit_is_default(*rec) ? LIB_EDIT_NONE : LIB_EDIT_HAS;
}

// A card's edit for Share, made `height` tall at most when that's lower than the card and its edit (0: as it is):
// `rec` filled, or 0 when it's shared whole and as it is. *unread: lib_item_edit's LIB_EDIT_UNREAD.
static const EditRecord *lib_share_edit(const LibItem &it, i32 height, EditRecord *rec, bool *unread, u32 wait_ms = 0)
{
    LibEdit has = lib_item_edit(it, rec, wait_ms);
    *unread = has == LIB_EDIT_UNREAD;
    if (*unread) return 0;
    bool edited = has == LIB_EDIT_HAS;
    if (height > 0 && height < it.info.height && (!edited || !rec->height || height < rec->height)) {
        if (!edited) *rec = {};
        rec->height = height;
        edited = true;
    }
    return edited ? rec : 0;
}

static const u32 LIB_SHARE_READ_MS = 300; // how long a Share tries to read the edit

// A Share that doesn't start, as the card's edit can't be read
static void lib_share_unread()
{
    log_line("library: a clip isn't shared, as its edit can't be read");
    toast_notice("Clip not shared", "Its edit can't be read right now. Try again in a moment", true);
}

// What a card has ready to share (share_clip_state), for its marks. Asked again at most every 2 s per card, which
// is when its edit is read. None while that can't be read.
static ClipShareState lib_clip_state(const LibItem &it)
{
    struct Seen { u64 key; f64 at; ClipShareState st; };
    static Seen seen[256];
    static EditRecord rec;
    Seen &s = seen[it.key % COUNT(seen)];
    f64 now = ImGui::GetTime();
    if (s.key != it.key || now - s.at >= 2) {
        LibEdit has = lib_item_edit(it, &rec);
        s.key = it.key;
        s.at = now;
        s.st = {};
        if (has != LIB_EDIT_UNREAD)
            s.st = share_clip_state(it.key, lib_item_path(it).s, it.info, has == LIB_EDIT_HAS ? &rec : 0);
    }
    return s.st;
}

// How a Share button looks for what one click gives, at the same size and place whatever it is: tinted in the accent
// when a share is ready (share_ready_icon says which), else `plain`.
static KitKind share_ready_kind(const ClipShareState &cs, KitKind plain)
{
    return cs.link_ready || cs.file ? KIT_TINT : plain;
}
// The Share button's glyph: a link for a link that plays (Share copies it), a file for a copy ready on disk (Share
// copies the file), else the share arrow.
static const char *share_ready_icon(const ClipShareState &cs)
{
    return cs.link_ready ? ICON_LINK : cs.file ? ICON_FILE : ICON_SHARE;
}

// The Share button's tip: what a click does, then the options a right-click opens, beside SHARE_TIP_KEYS
static const char *const SHARE_TIP_KEYS = "Click\nRight-click";
static const char *share_ready_tip(const ClipShareState &cs)
{
    return cs.link_ready ? "Copy the link\nShare options"
           : cs.file     ? "Copy the file\nShare options"
                         : "Share\nShare options";
}

// What deleting cards takes with it, as the Delete dialog's line: their share copies and links, and the links that
// stay up. "" when they have none.
static void lib_delete_note(const u64 *keys, i32 n, char *out, i32 cap)
{
    i32 gone = 0, stay = 0;
    bool link = false;
    char cant[160] = "", one[160];
    for (i32 i = 0; i < n; i++) {
        R2Share ls;
        link = link || share_clip_link(keys[i], &ls);
        gone += share_clip_delete_preview(keys[i], one, sizeof one);
        if (one[0]) {
            stay++;
            str_set(cant, one);
        }
    }
    out[0] = 0;
    if (gone) snprintf(out, cap, "%s %d share %s deleted too.", gone == 1 ? "Its" : "Their", gone, gone == 1 ? "copy or link is" : "copies and links are");
    if (stay) {
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%s%s.", l ? " " : "", stay == 1 ? cant : "Some uploader links can't be removed and stay up");
    }
    if (link) { // a posted link's preview is the chat app's own copy
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%sDiscord may keep showing a posted link for a while.", l ? " " : "");
    }
}

// The last Share started from the library, followed by its tile in the Share menu
static u32 g_lib_share_job;
static u64 g_lib_share_job_key;

// Only clips are shared: a session has no Share anywhere, and a Share asked for one doesn't start.
static bool lib_shares(const LibItem &it) { return it.kind != LIB_SESSIONS; }

// Starts Share for a card as `kind`, with its edit, `height` tall at most (0: as it is); `host` (a ShareHostChoice's
// name) picks a link's host, 0 lets Share's rule pick. The job joins the list the note follows. Returns it, 0 when
// it couldn't start, or the edit can't be read.
static u32 lib_share_now(const LibItem &it, ShareKind kind, const char *host = 0, i32 height = 0)
{
    const char *name = it.display_name[0] ? it.display_name : it.name;
    if (!lib_shares(it)) return 0;
    if (g_lib_upload_count >= LIB_UPLOADS_MAX) {
        lib_note(true, "Wait for a share to finish");
        return 0;
    }
    static EditRecord rec;
    bool unread;
    const EditRecord *e = lib_share_edit(it, height, &rec, &unread, LIB_SHARE_READ_MS);
    if (unread) {
        lib_share_unread();
        return 0;
    }
    Path path = lib_item_path(it);
    u32 id = share_start(kind, path.s, it.info, e, name, it.info.game, it.key, host, false,
                         g_app.ui.screen == SCREEN_TIMELINE ? "timeline" : "library");
    if (!id) {
        lib_note(true, "Share is busy: try again in a moment");
        return 0;
    }
    lib_upload_add(id, name, true);
    g_lib_share_job = id;
    g_lib_share_job_key = it.key;
    return id;
}

// A session goes to editors as it is, never squeezed: none of the hosts on taking its size refuses its Share.
static bool lib_share_too_big(const LibItem &it)
{
    return it.kind == LIB_SESSIONS && !share_host_fits((i64)it.size);
}
// Says so when it is, for any Share of `it`: greyed buttons still take the click so the reason shows without tips.
static bool lib_share_refused(const LibItem &it)
{
    if (!lib_share_too_big(it)) return false;
    lib_note(true, "Too big for your connected hosts: %s", it.display_name[0] ? it.display_name : it.name);
    return true;
}

// Why a link can't be shared when there's no host for one: Cloudflare not signed in, or R2 not turned on yet
static const char *share_link_why_none()
{
    return r2_signed_in() && !r2_set_up() ? "R2 isn't turned on yet: turn it on to share links"
                                          : "Sign in to Cloudflare to share links";
}

// Share on a card or in the player as `kind`, a link on `host` when one is picked. A link with no host says why at
// once (share_link_why_none). `height` as lib_share_now.
static void lib_share_item(const LibItem &it, ShareKind kind, const char *host = 0, i32 height = 0)
{
    if (lib_share_refused(it)) return;
    if (kind == SHARE_LINK && !links_any_host()) {
        lib_note(true, "%s", share_link_why_none());
        return;
    }
    lib_share_now(it, kind, host, height);
}

static void share_too_big_ask(const LibItem *it, const ShareTooBig &t, bool can_trim);

// Whether Trim can cut `edit` (0: none) down from its start: a Simple edit of one piece
static bool share_trim_can(const EditRecord *edit)
{
    return !edit || (edit->mode != EDIT_ADVANCED && edit->piece_count <= 1);
}

// One-click Share: what share_decide picks, `height` tall at most (0: as it is). Too big for a file with no host
// for a link, it offers the ways out under the button just pressed.
static void lib_share_decided(const LibItem &it, i32 height = 0)
{
    if (lib_share_refused(it)) return;
    static EditRecord rec;
    bool unread;
    const EditRecord *e = lib_share_edit(it, height, &rec, &unread, LIB_SHARE_READ_MS);
    if (unread) return lib_share_unread();
    ShareDecision d = share_decide(it.info, e);
    if (d.too_big) {
        share_too_big_ask(&it, share_too_big(it.info, e), share_trim_can(e));
    } else if (d.kind == SHARE_LINK && !d.link_ok && links_any_host())
        lib_note(true, "Couldn't share %s: %s", it.name, d.link_why);
    else lib_share_item(it, d.kind, 0, height);
}

// Follows the jobs: a finished one says what went on the clipboard, a failed one why. Each frame of the library, and
// on EV_R2 and EV_SAVE wherever the window is.
static void lib_uploads_poll()
{
    for (i32 i = 0; i < g_lib_upload_count;) {
        LibUpload &u = g_lib_uploads[i];
        if (u.share) {
            ShareJobView j = share_job(u.id);
            if (!j.id) lib_note(true, "Couldn't share %s", u.name);
            else if (j.state == SHARE_FAILED && j.replaced) {} // a newer Share took over: it says how that went
            else if (j.state == SHARE_FAILED) lib_note(true, "Couldn't share %s: %s", u.name, j.error);
            else if (j.state == SHARE_DONE && j.error[0]) lib_note(true, "%s: %s", u.name, j.error);
            else if (j.state == SHARE_DONE && j.kind == SHARE_LINK) lib_note_link(u.name);
            else if (j.state == SHARE_DONE) {
                lib_note(false, "Copied %s, ready to paste", u.name);
                editor_refresh_shares();
            } else {
                i++;
                continue;
            }
        } else {
            R2Job j = r2_job(u.id);
            if (j.state == R2_UPLOADING && j.early && !u.handed) { // ready to paste: the card is up, the clip to come
                u.handed = true;
                ImGui::SetClipboardText(j.url);
                sound_event(SOUND_SHARE_READY);
                lib_note_link(u.name);
            }
            if (j.state == R2_DONE) {
                if (!u.handed) {
                    ImGui::SetClipboardText(j.url);
                    sound_event(SOUND_SHARE_READY);
                    lib_note_link(u.name);
                }
            } else if (j.state == R2_FAILED) {
                sound_event(SOUND_FAILED);
                lib_note(true, "Couldn't share %s: %s", u.name, j.error);
            }
            else {
                i++;
                continue;
            }
        }
        memmove(&g_lib_uploads[i], &g_lib_uploads[i + 1], (g_lib_upload_count - i - 1) * sizeof *g_lib_uploads);
        g_lib_upload_count--;
    }
    if (g_lib_upload_count) ui_wake();
}

// The note at the bottom of the window, a fixed size: the oldest upload under way with how far it is, else the
// last word for a few seconds.
static bool         g_lib_share_ask;          // the player's Share menu opens next frame

static void share_cancel_ring(ImDrawList *dl, ImVec2 c, f32 r, f32 progress, u32 ink);

// Cancels the upload the note shows: the oldest under way. The ones after it stay queued.
static void lib_upload_cancel(const LibUpload &u)
{
    log_line("library: %s %u cancelled from the note", u.share ? "share" : "upload", u.id);
    if (u.share) share_cancel(u.id);
    else r2_cancel(u.id);
    lib_uploads_poll();
}

// The note, and with `uploads` the uploads under way in its place (the Library's; the Timeline's rows show their own)
static void lib_note_draw(bool uploads = true)
{
    bool busy = uploads && g_lib_upload_count > 0;
    if (!busy && (!g_lib_note[0] || now_us() - g_lib_note_us > 4000000)) return;
    ui_wake(); // until it goes
    char text[256], pct[16] = "";
    f32 progress = -1;
    const char *icon = g_lib_note_link ? ICON_LINK : ICON_SHARE;
    u32 ink = COL_ACCENT;
    if (busy) {
        LibJobNow n = lib_job_now(g_lib_uploads[0]);
        progress = n.progress;
        icon = n.link ? ICON_LINK : ICON_SHARE;
        if (g_lib_upload_count > 1)
            snprintf(text, sizeof text, "%s %s, %d more after it", n.verb, g_lib_uploads[0].name, g_lib_upload_count - 1);
        else snprintf(text, sizeof text, "%s %s", n.verb, g_lib_uploads[0].name);
        if (!n.waiting) snprintf(pct, sizeof pct, "%d%%", (i32)(progress * 100 + 0.5f));
    } else {
        snprintf(text, sizeof text, "%s", g_lib_note);
        if (g_lib_note_error) {
            icon = ICON_WARNING;
            ink = 0xff8a92;
        }
    }
    ImGuiViewport *vp = ImGui::GetMainViewport();
    ImDrawList *dl = ImGui::GetForegroundDrawList(vp);
    f32 w = kit_px(420), h = kit_px(44), r = kit_px(10);
    ImVec2 a(floorf(vp->Pos.x + (vp->Size.x - w) / 2), floorf(vp->Pos.y + vp->Size.y - h - kit_px(56)));
    ImVec2 b(a.x + w, a.y + h);
    kit_frost(dl, a, b, r);
    dl->AddRect(a, b, col32(COL_LINE), r, 0, kit_px(1));
    f32 fs = g_font_icon->FontSize;
    ImVec2 gs = g_font_icon->CalcTextSizeA(fs, FLT_MAX, 0, icon);
    dl->AddText(g_font_icon, fs, ImVec2(a.x + kit_px(14), floorf(a.y + (h - gs.y) / 2)), col32(ink), icon);
    f32 tx = a.x + kit_px(14) + gs.x + kit_px(10), right = b.x - kit_px(14);
    if (busy) { // Cancel, the same X in a ring as the Share button's, at the right end
        f32 rr = kit_px(11);
        ImVec2 c(floorf(right - rr), floorf(a.y + h / 2));
        ImGui::SetNextWindowPos(ImVec2(c.x - rr - kit_px(4), c.y - rr - kit_px(4)));
        ImGui::SetNextWindowSize(ImVec2(2 * rr + kit_px(8), 2 * rr + kit_px(8)));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
        ImGui::Begin("##lib_note_cancel", 0, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground |
                                                ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
        ImGui::PopStyleVar(2);
        bool clicked = ImGui::InvisibleButton("##cancel", ImGui::GetContentRegionAvail());
        bool hot = ImGui::IsItemHovered();
        kit_tip("Cancel the share");
        ImGui::End();
        if (hot) dl->AddCircleFilled(c, rr + kit_px(3), col32(COL_HOVER), 32);
        share_cancel_ring(dl, c, rr, progress < 0 ? 0 : progress, COL_TEXT);
        right -= 2 * rr + kit_px(12);
        if (clicked) {
            dev_click("note", "Cancel");
            lib_upload_cancel(g_lib_uploads[0]);
        }
    }
    if (pct[0]) {
        f32 pw = ImGui::CalcTextSize(pct).x;
        dl->AddText(ImVec2(right - pw, floorf(a.y + (h - ImGui::GetTextLineHeight()) / 2)), col32(COL_DIM), pct);
        right -= kit_px(44);
    }
    text_clipped(dl, ImVec2(tx, floorf(a.y + (h - ImGui::GetTextLineHeight()) / 2)), right - tx, col32(COL_TEXT), text);
    if (progress >= 0) {
        f32 y = b.y - kit_px(5), x0 = a.x + kit_px(14), x1 = b.x - kit_px(14);
        dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y + kit_px(2)), col32(COL_HOVER), kit_px(1));
        dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + (x1 - x0) * progress, y + kit_px(2)), col32(COL_ACCENT), kit_px(1));
    }
}

static void library_r2_event() { lib_uploads_poll(); }

// A save finished: a Share making a file may be done.
static void library_on_save_event(const Event &) { lib_uploads_poll(); }

// The Share menu's state of a Share: running with its step and percent, or just finished (for 4 s) with how it went.
struct ShareMenuState {
    bool running;
    f32  progress;  // 0..1 while running, < 0 for no bar
    char line[96];  // while running: "Uploading 40%"; after: "Copied", "Link copied", "Not shared"
    i32  done;      // 1 shared, -1 failed, 0 neither
    char error[256];
};

// The menu's state of a share job (ShareJobView), done for 4 s after it ends.
static ShareMenuState share_menu_state(const ShareJobView &j)
{
    static u32 done_id;
    static u64 done_ms;
    ShareMenuState st = {};
    st.progress = -1;
    if (!j.id) return st;
    u64 now = GetTickCount64();
    if (j.state < SHARE_DONE) {
        st.running = true;
        st.progress = j.progress;
        snprintf(st.line, sizeof st.line, "%s %d%%", j.verb[0] ? j.verb : "Sharing", (i32)(j.progress * 100 + 0.5f));
        ui_wake();
        return st;
    }
    if (done_id != j.id) done_id = j.id, done_ms = now;
    if (now - done_ms >= 4000) return st;
    bool ok = j.state == SHARE_DONE && !j.error[0];
    st.done = ok ? 1 : -1;
    str_set(st.line, ok ? (j.kind == SHARE_LINK ? "Link copied" : "Copied") : "Not shared");
    str_set(st.error, j.error);
    ui_wake();
    return st;
}

// A bar `w` wide of `frac` in `ink` over a dim track.
static void share_bar(ImDrawList *dl, ImVec2 a, f32 w, f32 frac, u32 ink)
{
    f32 h = kit_px(5), r = h / 2;
    dl->AddRectFilled(a, ImVec2(a.x + w, a.y + h), col32(COL_FAINT, 0.45f), r);
    if (frac <= 0) return;
    f32 fw = w * (frac > 1 ? 1 : frac);
    dl->AddRectFilled(a, ImVec2(a.x + (fw < h ? h : fw), a.y + h), col32(ink), r);
}

// Cancel for a running Share: an X in a ring of radius r round `c`, the ring filled to `progress` in the accent
// clockwise from the top over a dim track.
static void share_cancel_ring(ImDrawList *dl, ImVec2 c, f32 r, f32 progress, u32 ink)
{
    f32 th = kit_px(2);
    dl->AddCircle(c, r, col32(COL_FAINT, 0.6f), 32, th);
    if (progress > 0) {
        f32 a0 = -3.14159265f / 2;
        dl->PathArcTo(c, r, a0, a0 + 2 * 3.14159265f * fminf(progress, 1), 32);
        dl->PathStroke(col32(COL_ACCENT), 0, th);
    }
    f32 x = floorf(r * 0.42f);
    dl->AddLine(ImVec2(c.x - x, c.y - x), ImVec2(c.x + x, c.y + x), col32(ink), kit_px(1.5f));
    dl->AddLine(ImVec2(c.x - x, c.y + x), ImVec2(c.x + x, c.y - x), col32(ink), kit_px(1.5f));
}

// The most a host takes, 0 for no cap.
static ID3D11ShaderResourceView *resource_texture(i32 id, i32 *w, i32 *h); // setup.cpp

// A host's own icon, as its site shows it (built into the exe): Cloudflare R2's; 0 for the player's servers.
// Loaded once.
static ImTextureID host_logo(LinkHost host)
{
    static ID3D11ShaderResourceView *tex;
    static bool tried;
    if (host != HOST_R2) return 0;
    if (!tried) {
        tried = true;
        i32 w = 0, h = 0;
        tex = resource_texture(21, &w, &h);
    }
    return (ImTextureID)(intptr_t)tex;
}

// The host's icon in the sz square at `a`, as it is (only faded by `alpha`); false when it has none.
static bool host_logo_draw(ImDrawList *dl, LinkHost host, ImVec2 a, f32 sz, f32 alpha = 1)
{
    ImTextureID t = host_logo(host);
    if (!t) return false;
    dl->AddImage(t, a, ImVec2(a.x + sz, a.y + sz), ImVec2(0, 0), ImVec2(1, 1), col32(0xffffff, alpha));
    return true;
}

static i64 share_host_cap(LinkHost host)
{
    if (host == HOST_R2) return r2_cap_now();
    return 0;
}

// A square icon button in the menu, `ink` its icon's colour; true when clicked.
// The confirm a link's delete opens (ImGui::OpenPopup(popup)), from the Share menu's link row and the Space bar in
// Options: "Delete it from the bucket", or for an uploader's link "Remove from the list" (the file stays there), and
// "Keep it". True on the frame the delete is queued (r2_delete).
static bool lib_link_delete_menu(const char *popup, const R2Share &s)
{
    char host[64];
    share_host_label(s, host, sizeof host);
    bool gone = false;
    kit_popup_style_push(6);
    if (ImGui::BeginPopup(popup)) {
        ImGui::PushFont(g_font_small);
        if (host[0]) kit_dim("  The file stays on %s", host);
        else kit_dim("  Discord may keep showing it for a while");
        ImGui::PopFont();
        if (kit_menu_item(ICON_DELETE, host[0] ? "Remove from the list" : "Delete it from the bucket", true, kit_px(240))) {
            log_line("library: link %s %s", s.key, host[0] ? "taken off the list" : "deleted");
            r2_delete(s.key);
            gone = true;
        }
        kit_menu_item(ICON_CLOSE, "Keep it", false, kit_px(240));
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
    return gone;
}

static bool share_menu_icon(const char *icon, const char *id, u32 ink, f32 sz, bool enabled = true)
{
    ImVec2 a = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton(id, ImVec2(sz, sz)) && enabled;
    bool hot = enabled && ImGui::IsItemHovered();
    if (!enabled) ink = COL_FAINT;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (hot) dl->AddRectFilled(a, ImVec2(a.x + sz, a.y + sz), col32(COL_HOVER), kit_px(6));
    f32 fs = g_font_icon->FontSize;
    ImVec2 gs = g_font_icon->CalcTextSizeA(fs, FLT_MAX, 0, icon);
    dl->AddText(g_font_icon, fs, ImVec2(floorf(a.x + (sz - gs.x) / 2), floorf(a.y + (sz - gs.y) / 2)), col32(ink), icon);
    return clicked;
}

static void open_url(const char *url); // setup.cpp
static i32 render_copies(i64 *bytes);  // render.cpp
static f32 render_progress(u64 key);   // render.cpp
static bool render_waiting(u64 key);   // render.cpp
static bool g_card_share_open; // a card's Share was right-clicked: its Share menu opens under it
static ImVec2 g_card_share_at[2]; // that Share button's corners

enum ShareMenuPick { SHARE_MENU_NONE, SHARE_MENU_SHARE, SHARE_MENU_HOST, SHARE_MENU_EDIT, SHARE_MENU_CANCEL };

// A host's label for the menu: its name with a capital ("your bucket" -> "Your bucket").
static void share_label_name(const char *label, char *name, i32 name_cap)
{
    snprintf(name, name_cap, "%s", label);
    if (name[0] >= 'a' && name[0] <= 'z') name[0] -= 32;
}

// The Share row: what one click does, "Recommended: Your bucket" (or File) over its size; while a Share runs the
// line is its step over a progress bar, the share's one bar, and the button a plain Cancel, then "Copied". Sets `result` to
// SHARE_MENU_SHARE or SHARE_MENU_CANCEL on a click. Returns the y under it.
static f32 share_menu_share(ImVec2 o, f32 y, f32 W, const ShareDecision &d, const ShareMenuState &st, i32 *result)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 gap = kit_px(4);
    f32 sfs = g_font_small->FontSize;
    bool any_host = links_any_host();
    f32 h = kit_px(48), pad = kit_px(10), pill_w = kit_px(80), pill_h = kit_px(28);
    bool link = d.kind == SHARE_LINK, can = (link ? d.link_ok : d.file_ok) || !any_host;
    ImVec2 a(o.x, y), b(o.x + W, y + h);
    ImGui::SetCursorScreenPos(a);
    bool clicked = ImGui::InvisibleButton("##smshare", ImVec2(W, h));
    bool hot = (can || st.running) && ImGui::IsItemHovered();
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    kit_tip(st.done < 0 && st.error[0] ? st.error
            : st.running               ? "Cancel the share"
            : link                     ? "Upload it and copy the link"
                                       : "Copy the file to paste anywhere");
    if (clicked && st.running) *result = SHARE_MENU_CANCEL;
    else if (clicked && can) *result = SHARE_MENU_SHARE;
    f32 r = kit_px(7);
    dl->AddRectFilled(a, b, col32(COL_WHITE, hot ? 0.14f : 0.08f), r);
    // The pill, drawn as a button
    ImVec2 p0(b.x - pad - pill_w, floorf(a.y + (h - pill_h) / 2)), p1(b.x - pad, p0.y + pill_h);
    if (st.running) { // Cancel, its progress on the bar under the line
        dl->AddRectFilled(p0, p1, col32(hot ? COL_HOVER : COL_PANEL2), pill_h / 2);
        ImGui::PushFont(g_font_bold);
        ImVec2 ts = ImGui::CalcTextSize("Cancel");
        dl->AddText(ImVec2(floorf(p0.x + (pill_w - ts.x) / 2), floorf(p0.y + (pill_h - ts.y) / 2)), col32(COL_TEXT),
                    "Cancel");
        ImGui::PopFont();
    } else {
        dl->AddRectFilled(p0, p1, col32(can ? (hot ? 0xe6e6e6 : COL_WHITE) : COL_PANEL2), pill_h / 2);
        f32 fs = g_font_icon->FontSize;
        ImVec2 gs = g_font_icon->CalcTextSizeA(fs, FLT_MAX, 0, ICON_SHARE);
        ImGui::PushFont(g_font_bold);
        ImVec2 ts = ImGui::CalcTextSize("Share");
        f32 tx = floorf(p0.x + (pill_w - gs.x - kit_px(6) - ts.x) / 2);
        u32 ink = can ? COL_BG : COL_FAINT;
        dl->AddText(g_font_icon, fs, ImVec2(tx, floorf(p0.y + (pill_h - gs.y) / 2)), col32(ink), ICON_SHARE);
        dl->AddText(ImVec2(tx + gs.x + kit_px(6), floorf(p0.y + (pill_h - ts.y) / 2)), col32(ink), "Share");
        ImGui::PopFont();
    }
    // The line and what's under it: the size, or the Share's progress
    char label[128], sub[128] = "", size_s[24];
    f32 progress = -1;
    u32 ink = COL_TEXT;
    if (st.running || st.done) {
        str_set(label, st.line);
        if (st.running) progress = st.progress;
        if (st.done < 0) ink = COL_WARN, str_set(sub, st.error);
    } else if (d.too_big) {
        str_set(label, "Too big to share as a file");
        str_set(sub, d.why);
        ink = COL_DIM;
    } else if (link && !d.link_ok) {
        str_set(label, "No host takes it");
        str_set(sub, d.link_why);
        ink = COL_DIM;
    } else if (link) {
        char name[48];
        share_label_name(d.host_label, name, sizeof name);
        snprintf(label, sizeof label, "Recommended: %s", name);
        str_set(sub, d.why);
    } else {
        str_set(label, "Recommended: File");
        share_size_text(d.file_squeezed ? d.max_bytes : d.file_bytes, size_s, sizeof size_s);
        if (d.file_squeezed) snprintf(sub, sizeof sub, "Lowered to %s", size_s);
        else str_set(sub, size_s);
        if (!d.file_ok) ink = COL_DIM;
    }
    f32 tx = a.x + pad, tw = p0.x - kit_px(10) - tx, bh = g_font_bold->FontSize;
    f32 ty = floorf(a.y + (h - bh - kit_px(3) - sfs) / 2);
    ImGui::PushFont(g_font_bold);
    text_clipped(dl, ImVec2(tx, ty), tw, col32(ink), label);
    ImGui::PopFont();
    f32 sy = ty + bh + kit_px(3);
    if (progress >= 0) share_bar(dl, ImVec2(tx, floorf(sy + (sfs - kit_px(5)) / 2)), tw, progress, COL_ACCENT);
    else if (sub[0]) {
        ImGui::PushFont(g_font_small);
        text_clipped(dl, ImVec2(tx, sy), tw, col32(COL_DIM), sub);
        ImGui::PopFont();
    }
    y = b.y + gap;
    return y;
}

// The clip's link (link_key's, when it has one): the address, then Copy, Open, Pause (the bucket's) and Delete.
// Returns the y under it.
static f32 share_menu_link(ImVec2 o, f32 y, f32 W, u64 link_key)
{
    R2Share s;
    if (!link_key || !share_clip_link(link_key, &s)) return y;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 gap = kit_px(4);
    f32 sfs = g_font_small->FontSize;
    f32 line_h = ImGui::GetTextLineHeight();
    f32 h = kit_px(34), pad = kit_px(10), isz = kit_px(26), igap = kit_px(2);
    ImVec2 a(o.x, y), b(o.x + W, y + h);
    dl->AddRectFilled(a, b, col32(COL_PANEL2), kit_px(7));
    dl->AddRect(a, b, col32(COL_LINE), kit_px(7), 0, kit_px(1));
    bool r2 = s.host == HOST_R2, paused = r2 && s.paused;
    i32 icons = r2 ? 4 : 3;
    f32 dr = kit_px(4);
    dl->AddCircleFilled(ImVec2(a.x + pad + dr, a.y + h / 2), dr, col32(paused ? COL_WARN : COL_OK));
    const char *url = s.url;
    if (!strncmp(url, "https://", 8)) url += 8;
    else if (!strncmp(url, "http://", 7)) url += 7;
    f32 bx = b.x - kit_px(4) - icons * isz - (icons - 1) * igap, tx = a.x + pad + 2 * dr + kit_px(8);
    f32 ux = bx; // where the address ends: before the views, when they're known
    if (r2 && s.views_month >= 0) {
        char n[24];
        snprintf(n, sizeof n, "%lld", s.views_month);
        ImGui::PushFont(g_font_small);
        f32 nw = ImGui::CalcTextSize(n).x, es = floorf(sfs * 1.1f);
        ImVec2 ns = g_font_icon->CalcTextSizeA(es, FLT_MAX, 0, ICON_VIEW);
        ux = bx - kit_px(6) - nw - kit_px(4) - ns.x;
        dl->AddText(g_font_icon, es, ImVec2(ux, floorf(a.y + (h - ns.y) / 2)), col32(COL_DIM), ICON_VIEW);
        dl->AddText(ImVec2(ux + ns.x + kit_px(4), floorf(a.y + (h - sfs) / 2)), col32(COL_DIM), n);
        ImGui::PopFont();
        kit_tip_rect(ImVec2(ux, a.y), ImVec2(bx - kit_px(6), b.y), "Times the link was opened this month");
    }
    text_clipped(dl, ImVec2(tx, floorf(a.y + (h - line_h) / 2)), ux - kit_px(8) - tx, col32(COL_TEXT), url);
    f32 by = floorf(a.y + (h - isz) / 2);
    ImGui::SetCursorScreenPos(ImVec2(bx, by));
    if (share_menu_icon(ICON_COPY, "##smcopy", COL_TEXT, isz)) {
        ImGui::SetClipboardText(s.url);
        lib_note_link(s.title);
    }
    kit_tip(paused ? "Copy link: it plays once resumed" : "Copy link");
    ImGui::SetCursorScreenPos(ImVec2(bx + isz + igap, by));
    if (share_menu_icon(ICON_OPEN, "##smopen", COL_TEXT, isz)) open_url(s.url);
    kit_tip("Open in browser");
    if (r2) {
        ImGui::SetCursorScreenPos(ImVec2(bx + 2 * (isz + igap), by));
        bool coming = s.bring && !s.update_tries; // after a try that failed, a click tries at once
        if (share_menu_icon(paused ? ICON_PLAY : ICON_PAUSE, "##smpause", COL_TEXT, isz, !s.moving && !coming)) {
            if (s.paused) r2_resume(s.key);
            else r2_pause(s.key);
            log_line("library: link %s %s", s.key, s.paused ? "resumed" : "paused");
            lib_note(false, !s.paused ? "Link paused: %s" : s.edited ? "Link plays again once it has your edit: %s"
                                                                     : "Link playing again: %s", s.title);
            g_lib_note_link = true;
        }
        kit_tip(coming   ? "Plays again once it has your edit"
                : s.moving ? (s.paused ? "Resuming..." : "Pausing...")
                : s.paused == 2 ? "Paused until tomorrow: click to let it play again"
                : s.paused ? "Paused: click to let it play again" : "Pause: nobody can play it until resumed");
    }
    char host[64];
    share_host_label(s, host, sizeof host);
    ImGui::SetCursorScreenPos(ImVec2(bx + (icons - 1) * (isz + igap), by));
    if (share_menu_icon(ICON_DELETE, "##smdelete", 0xff8a92, isz)) ImGui::OpenPopup("link_delete");
    kit_tip(host[0] ? "Remove from the list" : "Delete the link");
    lib_link_delete_menu("link_delete", s);
    y = b.y + gap;
    return y;
}

// How long a link to the bucket lasts, right-aligned in `W` on the line at `y`, `ph` high: Forever, 1 week and 1 day,
// and left of them a field for any other length, typed as a number and a unit letter (link_length_parse). Under them
// a line, always there so nothing moves: when the link would end, or how to type a length the field can't read.
// Drawn in the small font. Returns the height taken.
static f32 share_menu_link_hours(ImVec2 o, f32 y, f32 W, f32 ph)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 sfs = g_font_small->FontSize;
    static const char *names[] = {"Forever", "1 week", "1 day"};
    static const i32 hours[] = {0, 168, 24};
    i32 cur = g_share_link_hours >= 0 ? g_share_link_hours : g_app.config.share_link_hours;
    f32 x = o.x + W, padx = kit_px(8);
    for (i32 i = 0; i < 3; i++) {
        f32 w = ImGui::CalcTextSize(names[i]).x + 2 * padx;
        x -= w;
        ImVec2 a(x, y), b(x + w, y + ph);
        ImGui::SetCursorScreenPos(a);
        ImGui::PushID(names[i]);
        bool clicked = ImGui::InvisibleButton("##life", ImVec2(w, ph));
        ImGui::PopID();
        bool hot = ImGui::IsItemHovered(), on = cur == hours[i];
        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        kit_tip("How long a link to your bucket lasts");
        if (clicked) {
            share_pick_link_hours(hours[i]);
            dev_click("chip", names[i]);
        }
        dl->AddRectFilled(a, b, col32(COL_WHITE, on ? 1 : hot ? 0.14f : 0.06f), ph / 2);
        dl->AddText(ImVec2(a.x + padx, floorf(a.y + (ph - sfs) / 2)), col32(on ? COL_BG : COL_DIM), names[i]);
        x -= kit_px(4);
    }
    // The field: a box with a border, lit when the length is none of those; it shows that length, short ("3d")
    static char typed[16];
    static bool editing;
    bool custom = cur != 0 && cur != 24 && cur != 168;
    if (!editing) {
        if (custom) link_hours_text(cur, typed, sizeof typed, true);
        else typed[0] = 0;
    }
    // As wide as fits left of the chips, from 48 px up to 112 px
    f32 left = o.x + kit_px(4);
    f32 bw = ImClamp(x - left, kit_px(48), kit_px(112));
    x -= bw;
    ImGui::SetCursorScreenPos(ImVec2(x, y));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(padx, (ph - sfs) / 2));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ph / 2);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, col32(COL_WHITE, 0.04f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, col32(COL_WHITE, 0.08f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, col32(COL_WHITE, 0.08f));
    ImGui::PushStyleColor(ImGuiCol_Border, col32(COL_WHITE, editing || custom ? 0.9f : 0.28f));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, col32(COL_DIM));
    ImGui::SetNextItemWidth(bw);
    bool enter = ImGui::InputTextWithHint("##lifelen", "2h, 3d, 1w", typed, sizeof typed,
                                          ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_EnterReturnsTrue);
    kit_tip("Type a number and a letter: h hours, d days, w weeks, m months, y years. Minimum 1h. e.g. 2h, 3d, 1w, "
            "6m, 1y");
    editing = ImGui::IsItemActive();
    i32 want = link_length_parse(typed);
    if ((enter || ImGui::IsItemDeactivated()) && want) {
        share_pick_link_hours(want);
        dev_click("chip", "custom length");
    }
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(3);

    // The line under them: the end of the length being typed, or of the one picked; the hint for text it can't read
    char line[64];
    bool hint = editing && typed[0] && !want;
    if (hint) snprintf(line, sizeof line, "e.g. 2h, 3d, 1w, 6m, 1y. From 1h up to 10y");
    else link_expiry_text(now_us(), editing && want ? want : cur, line, sizeof line);
    f32 ly = y + ph + kit_px(3);
    dl->AddText(ImVec2(o.x + W - ImGui::CalcTextSize(line).x, ly), col32(COL_DIM), line);
    return ph + kit_px(3) + sfs;
}

// Link to: a row per host with the clip's size against the host's cap ("35 MB of 10 GB" over a bar), greyed when it
// can't, under the bucket link's length (share_menu_link_hours). A host's click puts its name in `pick` and sets
// `result` to SHARE_MENU_HOST. Returns the y under it.
static f32 share_menu_hosts(ImVec2 o, f32 y, f32 W, const ShareDecision &d, const MediaInfo &m, const EditRecord *edit,
                            const ShareMenuState &st, char (&pick)[64], i32 *result)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 gap = kit_px(4);
    f32 sfs = g_font_small->FontSize;
    f32 line_h = ImGui::GetTextLineHeight();
    static ShareHostChoice c[24];
    i32 n = share_host_choices(m, edit, c, COUNT(c));
    bool bucket = false;
    for (i32 i = 0; i < n; i++) bucket |= c[i].host == HOST_R2;
    if (ImGui::IsWindowAppearing()) g_share_link_hours = -1;
    ImGui::PushFont(g_font_small);
    f32 ph = bucket ? sfs + kit_px(8) : sfs + kit_px(4);
    if (!bucket) // over the hosts; with a bucket, its link's length row stands there alone
        dl->AddText(ImVec2(o.x + kit_px(4), floorf(y + (ph - sfs) / 2) + kit_px(2)), col32(COL_DIM), "LINK TO");
    f32 used = bucket ? share_menu_link_hours(o, y, W, ph) : ph;
    ImGui::PopFont();
    y += used + kit_px(4);
    f32 h = kit_px(32), pad = kit_px(8), tile = kit_px(16), bar_w = kit_px(96), bar_h = kit_px(3);
    if (!n) {
        ImGui::SetCursorScreenPos(ImVec2(o.x, y));
        if (kit_menu_item(ICON_SETTINGS, "Sign in with Cloudflare...", false, W)) lib_open_sharing();
        y = ImGui::GetCursorScreenPos().y;
    }
    for (i32 i = 0; i < n; i++) {
        const ShareHostChoice &x = c[i];
        bool ok = x.fits;
        ImGui::PushID(i);
        ImVec2 a(o.x, y), b(o.x + W, y + h);
        ImGui::SetCursorScreenPos(a);
        bool clicked = ImGui::InvisibleButton("##host", ImVec2(W, h));
        bool hot = ok && ImGui::IsItemHovered();
        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        char name[48], tip[128] = "";
        share_label_name(x.label, name, sizeof name);
        if (!ok) str_set(tip, x.why);
        else if (x.host == HOST_R2) str_set(tip, "Your bucket");
        if (tip[0]) kit_tip(tip);
        if (clicked && ok && !st.running) {
            str_set(pick, x.name);
            dev_click("menu", x.name);
            *result = SHARE_MENU_HOST;
        }
        if (hot) dl->AddRectFilled(a, b, col32(COL_HOVER), kit_px(6));
        f32 alpha = ok ? 1.f : 0.4f;
        // The host's own icon; the player's servers a server glyph
        ImVec2 t0(a.x + pad, floorf(a.y + (h - tile) / 2)), t1(t0.x + tile, t0.y + tile);
        if (!host_logo_draw(dl, x.host, t0, tile, alpha)) {
            dl->AddRectFilled(t0, t1, col32(0x6e6e6e, alpha), kit_px(4));
            f32 fs = floorf(tile * 0.7f);
            ImVec2 gs = g_font_icon->CalcTextSizeA(fs, FLT_MAX, 0, ICON_SERVER);
            dl->AddText(g_font_icon, fs, ImVec2(floorf(t0.x + (tile - gs.x) / 2), floorf(t0.y + (tile - gs.y) / 2)),
                        col32(0xffffff, alpha), ICON_SERVER);
        }
        // The clip's size against the host's cap, over a bar of it
        f32 bx = b.x - pad - bar_w;
        i64 cap = share_host_cap(x.host), bytes = ok && x.bytes > 0 ? x.bytes : d.reco_bytes;
        char size_s[24], cap_s[24], fit[64];
        share_size_text(bytes, size_s, sizeof size_s);
        if (!ok) str_set(fit, "Too big");
        else if (cap > 0) {
            share_size_text(cap, cap_s, sizeof cap_s);
            snprintf(fit, sizeof fit, "%s of %s", size_s, cap_s);
        } else str_set(fit, size_s);
        f32 frac = !ok ? 1 : cap > 0 ? (f32)((f64)bytes / cap) : 0;
        f32 fy = floorf(a.y + (h - sfs - kit_px(3) - bar_h) / 2);
        ImGui::PushFont(g_font_small);
        f32 fw = ImGui::CalcTextSize(fit).x;
        dl->AddText(ImVec2(b.x - pad - fw, fy), col32(ok ? COL_DIM : COL_FAINT), fit);
        ImGui::PopFont();
        ImVec2 q0(bx, fy + sfs + kit_px(3));
        dl->AddRectFilled(q0, ImVec2(bx + bar_w, q0.y + bar_h), col32(COL_FAINT, 0.45f), bar_h / 2);
        u32 bar_ink = ok ? COL_OK : COL_FAINT;
        if (frac > 0)
            dl->AddRectFilled(q0, ImVec2(bx + fmaxf(bar_h, bar_w * fminf(frac, 1)), q0.y + bar_h), col32(bar_ink),
                              bar_h / 2);
        // The name
        f32 nx = t1.x + kit_px(10), name_end = fminf(bx, b.x - pad - fw) - kit_px(10);
        f32 ny = floorf(a.y + (h - line_h) / 2);
        text_clipped(dl, ImVec2(nx, ny), name_end - nx, col32(ok ? COL_TEXT : COL_FAINT), name);
        ImGui::PopID();
        y = b.y;
    }
    y += gap;
    return y;
}

// Original (shows `original` in its folder; greyed with none) and Edit (greyed unless `can_edit`; sets `result` to
// SHARE_MENU_EDIT). Returns the y under them.
static f32 share_menu_original_edit(ImVec2 o, f32 y, f32 W, const wchar_t *original, bool can_edit, i32 *result)
{
    f32 gap = kit_px(4);
    f32 cw = floorf((W - gap) / 2);
    ImGui::SetCursorScreenPos(ImVec2(o.x, y));
    bool orig_clicked = kit_button(ICON_FOLDER "  Original", KIT_SECONDARY, ImVec2(cw, 0), original != 0);
    kit_tip(original ? "Show the unedited file in its folder" : "Save it first to have an original");
    if (orig_clicked) {
        show_in_folder(original);
        ImGui::CloseCurrentPopup();
    }
    ImGui::SetCursorScreenPos(ImVec2(o.x + W - cw, y));
    bool edit_clicked = kit_button(ICON_EDIT "  Edit", KIT_SECONDARY, ImVec2(cw, 0), can_edit);
    if (!can_edit) kit_tip("Edit it from the Library");
    if (edit_clicked) {
        *result = SHARE_MENU_EDIT;
        ImGui::CloseCurrentPopup();
    }
    y += ImGui::GetFrameHeight();
    return y;
}

// Share raw file: the file as it is on disk, straight from this PC (rawui.cpp). Greyed with no file, with its switch
// off in Options, or where no service is set (a test copy). When the file's last raw file link ended, a line under it
// says why.
static f32 share_menu_raw(ImVec2 o, f32 y, f32 W, const wchar_t *original)
{
    y += kit_px(4);
    ImGui::SetCursorScreenPos(ImVec2(o.x, y));
    bool on = original && raw_can_share();
    if (kit_button(ICON_UPLOAD "  Share raw file", KIT_SECONDARY, ImVec2(W, 0), on)) {
        raw_ui_open_file(original);
        ImGui::CloseCurrentPopup();
    }
    kit_tip(on                       ? "A link to the file as it is, from this PC"
            : !g_app.config.raw_share ? "Turn on Share raw file in Options"
                                      : "Needs Rekodr's service");
    y += ImGui::GetFrameHeight();
    RawEnd why = raw_ended_for(original);
    if (why) {
        char line[96];
        snprintf(line, sizeof line, "Raw file link ended: %s", raw_end_text(why, true));
        ImGui::PushFont(g_font_small);
        y += kit_px(4);
        text_clipped(ImGui::GetWindowDrawList(), ImVec2(o.x, y), W, col32(COL_WARN), line);
        y += g_font_small->FontSize;
        ImGui::PopFont();
    }
    return y;
}

// The Share menu, the same wherever it opens (a card's Share, the player's, the editor's and the Timeline's arrow),
// drawn inside the caller's popup:
// - Share: what one click does, "Recommended: Your bucket" (or File) over its size; while a Share runs the line is its
//   step over a progress bar and the button its Cancel, then "Copied".
// - The clip's link (link_key's, when it has one): the address, then Copy, Open, Pause (the bucket's) and Delete.
// - Link to: a row per host with the clip's size against the host's cap ("35 MB of 10 GB" over a bar); greyed when
//   it can't.
// - Original (shows `original` in its folder; greyed with none) and Edit (greyed unless `can_edit`).
// - Share raw file (rawui.cpp), for `original`.
// Its size follows only the clip: whether it has a link and how many hosts. Returns SHARE_MENU_SHARE for the
// one-click Share, SHARE_MENU_HOST for a host (its name in `pick`), SHARE_MENU_EDIT for Edit, SHARE_MENU_CANCEL
// for Cancel.
static i32 share_menu_body(const ShareDecision &d, const MediaInfo &m, const EditRecord *edit, const ShareMenuState &st,
                           u64 link_key, const wchar_t *original, char (&pick)[64], bool can_edit = false)
{
    f32 W = kit_px(300);
    ImVec2 o = ImGui::GetCursorScreenPos();
    i32 result = SHARE_MENU_NONE;
    f32 y = share_menu_share(o, o.y, W, d, st, &result);
    y = share_menu_link(o, y, W, link_key);
    y = share_menu_hosts(o, y, W, d, m, edit, st, pick, &result);
    y = share_menu_original_edit(o, y, W, original, can_edit, &result);
    y = share_menu_raw(o, y, W, original);
    ImGui::SetCursorScreenPos(ImVec2(o.x, y));
    ImGui::Dummy(ImVec2(W, 0));
    return result;
}

// The Share menu for one card (share_menu_body). The edit is read as the menu opens, until it can be. Opened with
// ImGui::OpenPopup(id) where it's drawn.
static void lib_share_menu(const char *id, const LibItem &it)
{
    static u64 key;
    static ShareDecision d;
    static EditRecord rec;
    static bool edited;
    kit_popup_style_push(8);
    if (!ImGui::BeginPopup(id)) {
        kit_popup_style_pop();
        return;
    }
    if (ImGui::IsWindowAppearing() || key != it.key) {
        bool unread;
        edited = lib_share_edit(it, 0, &rec, &unread) != 0;
        d = share_decide(it.info, edited ? &rec : 0);
        key = unread ? 0 : it.key;
    }
    ShareJobView j = {};
    if (g_lib_share_job && g_lib_share_job_key == it.key) j = share_job(g_lib_share_job);
    char pick[64];
    i32 r = share_menu_body(d, it.info, edited ? &rec : 0, share_menu_state(j), it.key, lib_item_path(it).s, pick, true);
    if (r == SHARE_MENU_SHARE) lib_share_decided(it);
    else if (r == SHARE_MENU_HOST) lib_share_item(it, SHARE_LINK, pick);
    else if (r == SHARE_MENU_EDIT) editor_open(it);
    else if (r == SHARE_MENU_CANCEL) {
        log_line("library: share %u cancelled", g_lib_share_job);
        share_cancel(g_lib_share_job);
    }
    ImGui::EndPopup();
    kit_popup_style_pop();
}

// The Share size picked in the Share menu, kept for the next Share and the next run (config.share_height)
static void share_pick_height(i32 height)
{
    if (g_app.config.share_height == height) return;
    g_app.config.share_height = height;
    log_line("share: Share size %dp", height);
    config_save(g_app.config, g_app.paths);
}

// The Share size for a clip `src_h` tall: the one picked, or 0 (Source) when it isn't lower than the clip
static i32 share_height_for(i32 src_h)
{
    i32 h = g_app.config.share_height;
    return h > 0 && (src_h <= 0 || h < src_h) ? h : 0;
}

// A Share as row: kit_menu_item, with the host's own icon (host_logo_draw) where its icon goes when it has one
// (`icon` when it's none, or when `plain`)
static bool share_pick_row(LinkHost host, const char *label, f32 w, const char *icon = ICON_SERVER, bool plain = false)
{
    ImVec2 a = ImGui::GetCursorScreenPos();
    f32 h = kit_px(28), sz = kit_px(16);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    bool logo = !plain && host_logo(host) != 0;
    bool clicked = kit_menu_item(logo ? "" : icon, label, false, w);
    if (logo) host_logo_draw(dl, host, ImVec2(a.x + kit_px(10), floorf(a.y + (h - sz) / 2)), sz);
    return clicked;
}

// The Share split's menu, drawn inside the caller's popup (the timeline's selection, and the clips and sessions
// listed under it):
// - Share size: Source, 1080p, 720p, 480p, the pick kept (share_pick_height); one at or over the clip's height
//   stays in its place, fainter.
// - Share as: Link (to Share's host for it, with the bucket's Cloudflare logo), the other hosts that are on under
//   it, File (a file at the recommended size, even over the max) and Original file (the clip's own file).
// - How long a bucket link lasts, and the clip's link (link_key's) when it has one: copy, open, pause, delete.
// `m` and `edit` are the clip at the Share size. Returns what's picked, SHARE_PICK_RULE for nothing; a host under
// Link puts its name in `host` ("" for Link itself).
static u8 share_pick_menu(const MediaInfo &m, const EditRecord *edit, i32 src_h, u64 link_key, char (&host)[64])
{
    f32 W = kit_px(260);
    u8 pick = SHARE_PICK_RULE;
    host[0] = 0;
    kit_menu_caption("SHARE SIZE", W);
    static const char *const labels[] = {"Source", "1080p", "720p", "480p"};
    i32 cur = share_height_for(src_h);
    ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x + kit_px(6), ImGui::GetCursorScreenPos().y));
    for (i32 i = 0; i < COUNT(labels); i++) {
        i32 h = i ? SAVE_HEIGHTS[i - 1] : 0;
        if (i) ImGui::SameLine(0, kit_px(6));
        char id[32];
        snprintf(id, sizeof id, "%s##shareh%d", labels[i], i);
        if (kit_chip(id, cur == h, 0, ImGui::CalcTextSize(labels[i]).x + 2 * kit_px(12), !h || src_h <= 0 || h < src_h))
            share_pick_height(h);
    }
    ImGui::Dummy(ImVec2(W, kit_px(4)));
    kit_menu_caption("SHARE AS", W);
    ShareDecision d = share_decide(m, edit);
    static ShareHostChoice c[24];
    i32 n = share_host_choices(m, edit, c, COUNT(c));
    // Link: Share's host for it; with none signed in it opens where Cloudflare signs in, and with hosts that can't
    // take it it's greyed with why
    bool any = links_any_host();
    ImGui::BeginDisabled(any && !d.link_ok);
    if (share_pick_row(d.host, "Link", W, ICON_LINK, !any)) pick = SHARE_PICK_LINK;
    ImGui::EndDisabled();
    if (!any) kit_tip(SHARE_NO_BUCKET);
    else if (!d.link_ok) kit_tip(d.link_why);
    bool bucket = false;
    for (i32 i = 0; i < n; i++) {
        bucket |= c[i].host == HOST_R2;
        if (c[i].host == d.host && !strcmp(c[i].label, d.host_label)) continue; // Link's own
        char name[48];
        share_label_name(c[i].label, name, sizeof name);
        ImGui::PushID(i);
        ImGui::BeginDisabled(!c[i].fits);
        if (share_pick_row(c[i].host, name, W)) {
            pick = SHARE_PICK_LINK;
            str_set(host, c[i].name);
        }
        ImGui::EndDisabled();
        if (!c[i].fits) kit_tip(c[i].why);
        ImGui::PopID();
    }
    if (kit_menu_item(ICON_FILE, "File", false, W)) pick = SHARE_PICK_FILE;
    if (kit_menu_item(ICON_VIDEO, "Original file", false, W)) pick = SHARE_PICK_ORIGINAL;
    ImVec2 o = ImGui::GetCursorScreenPos();
    f32 y = o.y + kit_px(4);
    if (bucket) {
        ImGui::PushFont(g_font_small);
        f32 ph = ImGui::GetFontSize() + kit_px(8);
        f32 used = share_menu_link_hours(o, y, W, ph);
        ImGui::PopFont();
        y += used + kit_px(6);
    }
    y = share_menu_link(o, y, W, link_key);
    ImGui::SetCursorScreenPos(ImVec2(o.x, y));
    ImGui::Dummy(ImVec2(W, 0));
    return pick;
}

// ---------------------------------------------------------------------------------------------------------------
// Too big to share as a file, with no host for a link (ShareDecision.too_big): Share opens a menu under its button
// with the ways out instead of a link: trim it to what fits, share it at a lower size that fits, edit it, copy the
// file anyway at its size, or get a link (Cloudflare's setup in Options, the one place it asks to sign in).

enum { TOO_BIG_NONE, TOO_BIG_TRIM, TOO_BIG_LOWER, TOO_BIG_EDIT, TOO_BIG_ANYWAY, TOO_BIG_LINK };
static struct {
    bool        ask;      // open the menu next frame
    bool        editor;   // for the editor's clip, else for `it`
    LibItem     it;
    ShareTooBig t;
    bool        can_trim;
    ImVec2      at;       // its top right: under the Share button's right edge
} g_too_big;

static void ed_too_big_pick(u8 pick, const ShareTooBig &t); // editor.cpp
static bool tl_trim_saved(const char *path, i32 secs);    // timeline.cpp

// Opens the menu for `it` (0: the editor's clip) under the item just drawn, the Share button pressed
static void share_too_big_ask(const LibItem *it, const ShareTooBig &t, bool can_trim)
{
    g_too_big.ask = true;
    g_too_big.editor = !it;
    if (it) g_too_big.it = *it;
    g_too_big.t = t;
    g_too_big.can_trim = can_trim && t.trim_s > 0;
    g_too_big.at = ImVec2(ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y + kit_px(4));
    char size[24], max[24];
    share_size_text(t.bytes, size, sizeof size);
    share_size_text(t.max_bytes, max, sizeof max);
    log_line("share: %s is too big for a file (%s, max %s) with no host for a link: its ways out",
             it ? log_tag(it->name).s : "the editor's clip", size, max);
}

// A row of the menu: kit_menu_item with `right` (a size) dim at its right end
static bool share_too_big_row(const char *icon, const char *label, const char *right, f32 w)
{
    bool clicked = kit_menu_item(icon, label, false, w);
    if (right && right[0]) {
        ImVec2 z = ImGui::GetItemRectMax();
        f32 tw = ImGui::CalcTextSize(right).x;
        f32 y = floorf(z.y - (kit_px(28) + ImGui::GetTextLineHeight()) / 2);
        ImGui::GetWindowDrawList()->AddText(ImVec2(z.x - kit_px(10) - tw, y), col32(COL_DIM), right);
    }
    return clicked;
}

// The menu itself: what's picked, TOO_BIG_NONE for nothing
static u8 share_too_big_menu(const ShareTooBig &t, bool can_trim, bool can_edit)
{
    f32 W = kit_px(280);
    u8 pick = TOO_BIG_NONE;
    char size[24], max[24], line[96], label[64], right[24];
    share_size_text(t.bytes, size, sizeof size);
    share_size_text(t.max_bytes, max, sizeof max);
    ImVec2 o = ImGui::GetCursorScreenPos();
    ImGui::PushFont(g_font_bold);
    f32 th = ImGui::GetFontSize();
    ImGui::GetWindowDrawList()->AddText(ImVec2(o.x + kit_px(10), floorf(o.y + kit_px(4))), col32(COL_TEXT),
                                        "Too big to share as a file");
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(W, th + kit_px(4)));
    char at[16] = "Source";
    if (t.height) snprintf(at, sizeof at, "%dp", t.height);
    snprintf(line, sizeof line, "~%s at %s  Discord limit %s", size, at, max);
    kit_menu_caption(line, W);
    if (can_trim) {
        char len[16];
        fmt_time(t.trim_s, len, sizeof len);
        snprintf(label, sizeof label, "Trim to %s", len);
        if (share_too_big_row(ICON_SIMPLE, label, "", W)) pick = TOO_BIG_TRIM;
    }
    if (t.lower_h) {
        snprintf(label, sizeof label, "Share at %dp", t.lower_h);
        share_size_text(t.lower_bytes, right + 1, sizeof right - 1);
        right[0] = '~';
        if (share_too_big_row(ICON_ZOOM_OUT, label, right, W)) pick = TOO_BIG_LOWER;
    }
    if (can_edit && share_too_big_row(ICON_EDIT, "Edit to shorten", "", W)) pick = TOO_BIG_EDIT;
    if (share_too_big_row(ICON_FILE, "Copy the file anyway", size, W)) pick = TOO_BIG_ANYWAY;
    kit_menu_separator(W);
    if (share_pick_row(HOST_R2, "Get a link instead", W, ICON_LINK)) pick = TOO_BIG_LINK;
    return pick;
}

// Each frame, over the screen: the menu once asked for, and what's picked done
static void share_too_big_draw()
{
    if (g_too_big.ask) {
        ImGui::OpenPopup("##share_too_big");
        g_too_big.ask = false;
    }
    ImGui::SetNextWindowPos(g_too_big.at, ImGuiCond_Appearing, ImVec2(1, 0));
    kit_popup_style_push(8);
    if (!ImGui::BeginPopup("##share_too_big")) {
        kit_popup_style_pop();
        return;
    }
    const ShareTooBig t = g_too_big.t;
    u8 pick = share_too_big_menu(t, g_too_big.can_trim, !g_too_big.editor);
    if (pick) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    kit_popup_style_pop();
    if (!pick) return;
    static const char *const names[] = {"", "trim", "lower size", "edit", "file anyway", "link"};
    log_line("share: too big: %s", names[pick]);
    if (pick == TOO_BIG_LINK) return lib_open_sharing();
    if (g_too_big.editor) return ed_too_big_pick(pick, t);
    const LibItem &it = g_too_big.it;
    if (pick == TOO_BIG_TRIM) {
        char path[MAX_PATH * 3];
        wide_to_utf8(lib_item_path(it).s, path, sizeof path);
        if (g_app.ui.screen == SCREEN_TIMELINE && tl_trim_saved(path, t.trim_s)) return;
        editor_open(it);
        ed_too_big_pick(pick, t);
    } else if (pick == TOO_BIG_LOWER) lib_share_decided(it, t.lower_h);
    else if (pick == TOO_BIG_EDIT) editor_open(it);
    else if (pick == TOO_BIG_ANYWAY) lib_share_now(it, SHARE_FILE, 0, t.height);
}

static bool g_card_pick_game; // "Pick a game" on a card was clicked: the picker opens for lib.target

// A clip's or session's right-click menu, the same wherever it's opened: lib_item_menu_open asks for it, and
// lib_item_menu, drawn each frame in the window that asked, opens and draws it with its dialogs. Rename and the
// display name are typed where the name shows: `rename` starts that, the card's own field when it's 0.
typedef void LibRenameFn(const LibItem &it, bool display_name);

static void lib_item_menu_open(const LibItem &it, bool away = false)
{
    Library &lib = g_app.library;
    lib.target = it;
    lib.open_menu = true;
    lib.menu_away = away;
}

static void delete_modal();

static void lib_item_menu(LibRenameFn *rename_start = 0)
{
    Library &lib = g_app.library;
    if (!rename_start) rename_start = lib_rename_start;
    static bool away;
    if (lib.open_menu) {
        ImGui::OpenPopup("card_menu");
        away = lib.menu_away;
    }
    lib.open_menu = lib.menu_away = false;
    bool rename = false, display_name = false, del = false, folders = false, game = false, comment = false;
    bool tags = false, details = false;
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("card_menu")) {
        const LibItem &it = lib.target;
        Path path = lib_playable_path(it);
        if (away) {
            if (kit_menu_item(ICON_PLAY, "Open in player")) library_play_key(it.key);
            if (kit_menu_item(ICON_LIBRARY, "Show in Library")) library_reveal(it.key);
            ImGui::Separator();
        }
        if (kit_menu_item(ICON_EDIT, "Edit")) editor_open(it);
        if (kit_menu_item(ICON_VIDEO, "Open in the default player")) shell_open(path.s);
        for (i32 i = 0; i < open_with_count(); i++) { // the video editors that take a clip (editors.cpp)
            if (g_open_with[i].resolve) continue;
            char label[96], msg[160];
            snprintf(label, sizeof label, "Open in %s", g_open_with[i].name);
            if (!lib_menu_item_app(open_with_icon(g_open_with[i]), label)) continue;
            bool ok = open_with(i, it, msg, sizeof msg);
            lib_note(!ok, "%s", msg);
        }
        if (lib_shares(it)) {
                if (kit_menu_item(ICON_LINK, "Copy link")) lib_share_item(it, SHARE_LINK);
        }
        if (it.kind == LIB_SESSIONS && raw_can_share() && kit_menu_item(ICON_UPLOAD, "Share raw file"))
            raw_ui_open_file(lib_item_path(it).s);
        if (kit_menu_item(ICON_FOLDER, "Show in folder")) show_in_folder(path.s);
        ImGui::Separator();
        if (kit_menu_item(ICON_NEW_FOLDER, "Add to a folder")) folders = true;
        if (kit_menu_item(ICON_GAME, "Change game")) game = true;
        if (!it.dir && kit_menu_item(ICON_RENAME, "Rename")) rename = true;
        if (it.kind == LIB_SESSIONS &&
            kit_menu_item(ICON_FONT, it.display_name[0] ? "Change the display name" : "Add a display name"))
            display_name = true;
        if (kit_menu_item(ICON_TAG, "Tags...")) tags = true;
        if (kit_menu_item(ICON_INFO, "Details")) details = true;
        if (kit_menu_item(ICON_COMMENT, "Comment...")) comment = true;
        if (kit_menu_item(ICON_DELETE, "Delete...", true)) del = true;
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
    if (rename) rename_start(lib.target, false);
    if (display_name) rename_start(lib.target, true);
    if (comment) lib_comment_open(lib.target);
    lib_comment_dialog();
    if (tags) lib_tags_open(lib.target);
    lib_tags_dialog();
    if (details) lib_details_open(lib.target);
    lib_details_dialog();
    if (g_card_share_open) ImGui::OpenPopup("card_share");
    g_card_share_open = false;
    kit_menu_under(g_card_share_at[0], g_card_share_at[1], "card_share");
    lib_share_menu("card_share", lib.target);
    if (del) ImGui::OpenPopup("Delete");
    delete_modal();
    if (game || g_card_pick_game) ImGui::OpenPopup("card_game");
    g_card_pick_game = false;
    if (lib_game_picker("card_game", lib.target)) lib_message(false, "%s is filed under %s", lib.target.name, lib.target.info.game);
    // The card's folders, ticked when it's in one: a click puts it in or takes it out. New folder makes one with
    // it in and names it in the list.
    if (folders) ImGui::OpenPopup("card_folders");
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("card_folders")) {
        const LibItem &it = lib.target;
        u64 m = lib_folder_mask(it.key);
        i32 n = 0;
        for (i32 i = 0; i < lib.folder_count; i++) {
            if (lib.folders[i].view != it.kind) continue;
            n++;
            bool in = m >> i & 1;
            ImGui::PushID(i);
            if (kit_menu_item(in ? ICON_CHECK : "", lib.folders[i].name)) lib_folder_put(it, i, !in);
            ImGui::PopID();
        }
        if (n) ImGui::Separator();
        if (kit_menu_item(ICON_NEW_FOLDER, "New folder")) {
            i32 i = lib_filing_ready() ? lib_folder_new("New folder") : -1;
            if (i >= 0) {
                lib_folder_put(it, i, true);
                lib_folder_rename_start(i);
            }
        }
        kit_scroll_fade_window(COL_PANEL2);
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
}

// The confirm dialogs (Delete, Delete folder) share one layout, only as big as what's in it: the question in large
// bold type, what it's about under it, then one row: a tick box on the left when there is one, and Cancel and the
// action on the right, two narrow buttons of one width. `show delete` and `show delete-folder [ticked]` open them.
static i32 g_show_dialog; // 1 Delete (the first card), 2 Delete folder (the first folder), 3 the same, ticked

// A card whose file was renamed takes its new name at once, on screen and in every list a scan publishes until one
// started after the rename ends, so playing, previewing or filing it finds the file. A scan can take minutes while
// pictures are made, and one already running listed the old name.
static void lib_item_renamed(const LibItem &it, const char *name)
{
    Library &lib = g_app.library;
    AcquireSRWLockExclusive(&g_lib.lock);
    if (g_lib.renamed_count == COUNT(g_lib.renamed)) {
        g_lib.renamed_count--; // the oldest goes
        memmove(g_lib.renamed, g_lib.renamed + 1, g_lib.renamed_count * sizeof g_lib.renamed[0]);
    }
    auto &rn = g_lib.renamed[g_lib.renamed_count++];
    rn.key = it.key;
    rn.kind = it.kind;
    rn.scan = g_lib.scans;
    str_set(rn.from, it.name);
    str_set(rn.to, name);
    lib_apply_renames(g_lib.items, g_lib.item_count);
    lib_apply_renames(lib.items, lib.item_count);
    ReleaseSRWLockExclusive(&g_lib.lock);
    if (it.kind != LIB_SESSIONS && lib.playing.key == it.key) lib.playing.display_name[0] = 0;
    lib_refilter();
}

// Moves `from` to `to`. A scrub worker keeps the last file it read open and the player's engine closes its file on a
// pool thread (play_free_later), so the workers let go first and a move refused as in use is tried again for 2 s.
// False with *err when it can't be moved.
static bool lib_move_held(const Path &from, const Path &to, DWORD *err)
{
    for (i32 i = 0; i < 100; i++) {
        scrub_links_let_go();
        if (MoveFileW(from.s, to.s)) return true;
        *err = GetLastError();
        if (*err != ERROR_SHARING_VIOLATION && *err != ERROR_ACCESS_DENIED) return false;
        Sleep(20);
    }
    return false;
}

// Takes a renamed clip's display name out of its file, so the name just typed is its only one
static void lib_rename_drop_name(const LibItem &it)
{
    if (it.kind == LIB_SESSIONS || !it.display_name[0]) return;
    const char *none = "";
    InterlockedIncrement(&g_lib_note_writes);
    if (!clipfile_set(lib_edit_path(it), "name", &none, 0))
        lib_message(true, "Couldn't take the old name off %s", it.name);
}

static bool save_name_taken(const Path &file); // save.cpp

// Renames lib.target to what's in lib.rename_buf, with its edit. True when done (renamed, or the name didn't
// change); false with lib.rename_error set when it can't be: then every file keeps its old name.
static bool lib_rename_apply()
{
    Library &lib = g_app.library;
    if (lib.rename_display_name) {
        if (strcmp(lib.rename_buf, lib.target.display_name))
            library_set_display_name(lib.target.key, lib.rename_buf, lib.target.name, lib_item_path(lib.target).s);
        return true;
    }
    char name[256], cleaned[256];
    str_set(name, lib.rename_buf);
    char *t = trim(name);
    str_set(cleaned, t);
    clean_name(cleaned);
    const char *refused = lib.rename_error; // for the log
    if (!*t) str_set(lib.rename_error, "The name can't be empty");
    else if (!strcmp(t, lib_own_name(lib.target))) return true;
    else if (strcmp(cleaned, t)) str_set(lib.rename_error, "A name can't hold < > : \" / \\ | ? * or end in a dot");
    else if (!strcmp(t, lib.target.name)) { // a clip goes by its file name from now on
        Path path = lib_item_path(lib.target);
        lib_rename_drop_name(lib.target);
        r2_retitle(path.s, path.s, t);
        lib_item_renamed(lib.target, t);
        library_rescan();
        return true;
    } else {
        LibItem renamed = lib.target;
        str_set(renamed.name, t);
        Path from = lib_item_path(lib.target), to = lib_item_path(renamed);
        // The rendered copy, the edit, the render note, the layers, the waveform and a session's record go with it.
        // If one of them can't, those moved go back and so does the clip, so its files never have two names.
        Path copy = lib.target.rendered ? lib_playable_path(lib.target) : Path{};
        Path pairs[][2] = {{from, to},
                           {copy, lib_playable_path(renamed)},
                           {lib_edit_path(lib.target), lib_edit_path(renamed)},
                           {lib_render_note_path(lib.target), lib_render_note_path(renamed)},
                           {lib_layers_path(lib.target), lib_layers_path(renamed)},
                           {lib_wave_path(lib.target), lib_wave_path(renamed)},
                           {lib_session_record_path(lib.target), lib_session_record_path(renamed)}};
        bool taken = save_name_taken(lib_playable_path(renamed));
        for (auto &p : pairs) taken |= p[1].s[0] && path_exists(p[1].s);
        if (taken) str_set(lib.rename_error, "There's already a file with that name");
        else {
            // The player lets go of the clip or its copy and opens it again where the file is, where it was
            Path was = lib.player.path;
            i32 played = -1;
            for (i32 i = 0; i < 2 && lib.player.open; i++)
                if (pairs[i][0].s[0] && !wcscmp(was.s, pairs[i][0].s)) played = i;
            bool playing = !lib.player.paused;
            f64 at = lib.player.pos;
            if (played >= 0) library_close_player();
            if (lib.hover.open && (!wcscmp(lib.hover.path.s, from.s) || !wcscmp(lib.hover.path.s, copy.s)))
                player_close(&lib.hover);
            bool moved[COUNT(pairs)] = {}, ok = true, stuck = false; // stuck: one couldn't go back
            DWORD err = 0, back_err = 0;
            i32 failed = -1; // the pair that couldn't move
            for (i32 i = 0; i < COUNT(pairs) && ok; i++)
                if (pairs[i][0].s[0] && (i == 0 || path_exists(pairs[i][0].s)) &&
                    !(moved[i] = lib_move_held(pairs[i][0], pairs[i][1], &err)))
                    ok = false, failed = i;
            if (!ok)
                for (i32 i = COUNT(pairs) - 1; i >= 0; i--)
                    if (moved[i] && lib_move_held(pairs[i][1], pairs[i][0], &back_err)) moved[i] = false;
                    else if (moved[i]) {
                        stuck = true;
                        log_line("library: rename: couldn't move a file back (error %lu)", back_err);
                    }
            bool clip_new = moved[0]; // where the clip is now: renamed, or still under its old name
            if (played >= 0) {
                lib.playing = clip_new ? renamed : lib.target;
                lib.player.id = 0;
                player_open(&lib.player, pairs[played][moved[played] ? 1 : 0], at, playing);
            }
            if (clip_new) {
                lib_rename_drop_name(renamed);
                bool named = lib.target.kind == LIB_SESSIONS && lib.target.display_name[0];
                r2_retitle(from.s, to.s, named ? lib.target.display_name : t);
                saved_renamed(from.s, to.s);
                projects_media_moved(from, to);
                if (lib.target.kind == LIB_SESSIONS) {
                    char old_file[300], new_file[300];
                    snprintf(old_file, sizeof old_file, "%s%s", lib.target.name, lib.target.ext);
                    snprintf(new_file, sizeof new_file, "%s%s", t, lib.target.ext);
                    sessions_video_renamed(old_file, new_file);
                }
                lib_item_renamed(lib.target, t);
                library_rescan();
            }
            if (ok) {
                lib_message(false, "Renamed to %s", t);
                return true;
            }
            const char *why = stuck ? "Some of its files kept the new name: %s"
                              : failed > 0 ? "Couldn't rename its edit or copy (error %d)"
                                           : "Couldn't rename it (error %d). Is it open somewhere?";
            if (stuck) snprintf(lib.rename_error, sizeof lib.rename_error, why, t);
            else snprintf(lib.rename_error, sizeof lib.rename_error, why, (int)err);
            if (stuck) refused = "some of its files kept the new name";
        }
    }
    log_line("library: rename refused: %s", refused);
    return false;
}

// Starts editing a card's name where it's shown: the name it goes by, or a session's display name. Another app's clip
// keeps its file name, so it isn't renamed.
static void lib_rename_start(const LibItem &it, bool display_name)
{
    Library &lib = g_app.library;
    if (it.dir) return;
    lib.target = it;
    lib.rename_display_name = display_name;
    str_set(lib.rename_buf, display_name ? it.display_name : lib_own_name(it));
    lib.rename_error[0] = 0;
    lib.rename_key = it.key;
    lib.rename_focus = true;
}

// A list of paths ending in two nulls, as SHFileOperation wants, from `n` paths (empty ones left out).
struct LibPathList { wchar_t s[LIB_ITEM_FILES * MAX_PATH + 4]; };
static const wchar_t *lib_path_list(const Path *paths, i32 n, LibPathList *out)
{
    wchar_t *list = out->s;
    memset(list, 0, sizeof out->s);
    wchar_t *at = list;
    for (i32 i = 0; i < n; i++) {
        size_t len = wcslen(paths[i].s);
        if (!len) continue;
        memcpy(at, paths[i].s, len * sizeof(wchar_t));
        at += len + 1;
    }
    return list;
}

// A test copy deletes its files outright: they were made for the test, and the Recycle Bin is the PC's own.
static FILEOP_FLAGS lib_undo_flag()
{
    return is_test_copy() && GetEnvironmentVariableW(L"REKODR_TEST", 0, 0) ? 0 : FOF_ALLOWUNDO;
}

// How a card's files are deleted, alone or in a selection: without the shell's own "are you sure", but it asks before
// one too big for the Recycle Bin, or with the bin off, goes for good. Off screen (`off`) there's no box at all.
static FILEOP_FLAGS lib_recycle_flags(bool off)
{
    return (FILEOP_FLAGS)(lib_undo_flag() | FOF_NOCONFIRMATION | FOF_SILENT |
                          (off ? FOF_NOERRORUI : FOF_WANTNUKEWARNING));
}

// lib_recycle_files' answer when the player said No (or Cancel) to the shell's question
enum { LIB_RECYCLE_NO = -1 };

// Sends `files` (n, empty ones left out) to the Recycle Bin with `flags`; 0 when they went, LIB_RECYCLE_NO, else
// SHFileOperation's answer. As with a rename, the scrub workers let go first, and for up to 2 s it waits until each
// file can be opened to be deleted. Then it is one SHFileOperation with `flags` as given, so its boxes
// (one too big for the Recycle Bin is deleted for good only when asked) are as they always are.
static int lib_recycle_files(Path *files, i32 n, HWND hwnd, FILEOP_FLAGS flags)
{
    for (i32 i = 0; i < 40; i++) {
        scrub_links_let_go();
        bool unheld = true;
        for (i32 k = 0; k < n && unheld; k++) {
            if (!files[k].s[0]) continue;
            HANDLE h = CreateFileW(files[k].s, DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0,
                                   OPEN_EXISTING, 0, 0);
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            else unheld = GetLastError() != ERROR_SHARING_VIOLATION && GetLastError() != ERROR_ACCESS_DENIED;
        }
        if (unheld) break;
        Sleep(50);
    }
    for (i32 k = 0; k < n; k++)
        if (files[k].s[0] && !path_exists(files[k].s)) files[k].s[0] = 0;
    LibPathList list;
    SHFILEOPSTRUCTW op = {};
    op.hwnd = hwnd;
    op.wFunc = FO_DELETE;
    op.pFrom = lib_path_list(files, n, &list);
    op.fFlags = flags;
    if (!op.pFrom[0]) return 0;
    int r;
    if (flags & FOF_NOERRORUI) {
        r = SHFileOperationW(&op);
    } else { // on screen the shell may ask (too big for the Recycle Bin): waiting on the player, not stuck
        DiagModal modal;
        r = SHFileOperationW(&op);
    }
    if (r == ERROR_CANCELLED || r == 0x75) return LIB_RECYCLE_NO; // 0x75: the shell's own "cancelled"
    return r ? r : op.fAnyOperationsAborted ? LIB_RECYCLE_NO : 0;
}

// What a delete of `gone` cards says, `in_bin` of them in the Recycle Bin
static void lib_bin_text(i32 gone, i32 in_bin, const char *noun, char *out, i32 cap)
{
    if (in_bin == gone) snprintf(out, cap, "%d %s went to the Recycle Bin", gone, noun);
    else if (!in_bin) snprintf(out, cap, "%d %s deleted", gone, noun);
    else snprintf(out, cap, "%d of %d %s went to the Recycle Bin", in_bin, gone, noun);
}

// Adds how many cards stay, as the player said No
static void lib_stay_text(i32 stay, char *out, i32 cap)
{
    size_t n = strlen(out);
    snprintf(out + n, cap - n, ", %d %s", stay, stay == 1 ? "stays" : "stay");
}

// What the log says a card's delete did: SHFileOperation's answer `r`, whether its files are in the Recycle Bin, and
// whether they were sent there (a test copy deletes outright)
static const char *lib_recycle_said(int r, bool in_bin, bool to_bin)
{
    if (r) return "didn't go to the Recycle Bin";
    if (in_bin) return "went to the Recycle Bin";
    return to_bin ? "was deleted: its drive has no Recycle Bin" : "was deleted (a test copy deletes outright)";
}

// Sends a card's files to the Recycle Bin. *undo: they are there, and an undo entry was pushed, unless `sent` is
// given: then the files sent are added to it (*sent_n), *undo says only whether they are there, and the caller
// pushes one entry for all.
static bool lib_recycle(const LibItem &it, bool *undo, Path *sent = 0, i32 *sent_n = 0)
{
    Library &lib = g_app.library;
    Path files[LIB_ITEM_FILES];
    i32 count = lib_item_files(it, files);
    u64 keys[LIB_ITEM_KEYS];
    i32 key_count = lib_item_cache_keys(it, keys);
    player_close(&lib.hover);
    for (i32 i = 0; i < count; i++)
        if (lib.player.open && !wcscmp(lib.player.path.s, files[i].s)) library_close_player();
    Path went[LIB_ITEM_FILES]; // lib_recycle_files empties those already gone
    memcpy(went, files, sizeof went);
    i64 when = now_us();
    int r = lib_recycle_files(files, count, g_app.ui.hwnd, lib_recycle_flags(off_screen()));
    // A drive with no Recycle Bin (a network share, some USB drives) deletes for good: no Ctrl+Z then
    const wchar_t *first = 0; // lib_recycle_files left only those it sent
    for (i32 i = 0; i < count && !first; i++)
        if (files[i].s[0]) first = files[i].s;
    bool in_bin = r == 0 && lib_undo_flag() && first && recycle_went(first, when);
    log_line("library: %s %s (%d)", log_tag(it.name).s, lib_recycle_said(r, in_bin, lib_undo_flag() != 0), r);
    if (r) return false;
    *undo = in_bin;
    if (sent) {
        for (i32 i = 0; i < count; i++)
            if (files[i].s[0]) sent[(*sent_n)++] = files[i];
    } else if (in_bin) recycle_undo_push(files, count, 1, when);
    for (i32 i = 0; i < count; i++) raw_file_deleted(went[i].s); // its raw file links end
    share_clip_delete(it.key); // its share copies and links
    lib_notes_drop(&it.key, 1);
    for (i32 i = 0; i < key_count; i++) lib_cache_drop(lib_cache_dir(), keys[i]);
    return true;
}

static const char *lib_noun(i32 n);

// Ctrl+Z: the newest delete of this run comes back from the Recycle Bin, its notes with it (in its file)
static void lib_undo_delete()
{
    i32 back = recycle_undo();
    if (back < 0) return;
    if (!back) lib_message(true, "That delete is no longer in the Recycle Bin");
    else lib_message(false, "%d %s back from the Recycle Bin", back, lib_noun(back));
    library_rescan();
}

static void delete_modal()
{
    Library &lib = g_app.library;
    if (!kit_dialog_begin("Delete")) return;
    static char note[256];
    if (ImGui::IsWindowAppearing()) lib_delete_note(&lib.target.key, 1, note, sizeof note);
    i32 b = kit_confirm("Delete?", lib_own_name(lib.target), note[0] ? note : 0, 0, 0, false, ICON_DELETE "  Delete",
                        KIT_DANGER);
    bool cancel = b == -1 || ImGui::IsKeyPressed(ImGuiKey_Escape);
    if (b == 1) {
        bool undo = false;
        if (lib_recycle(lib.target, &undo)) lib_deleted(lib.target.name, undo);
        else lib_message(true, "Couldn't delete %s", lib.target.name);
        library_rescan();
        cancel = true;
    }
    if (cancel) ImGui::CloseCurrentPopup();
    kit_dialog_end();
}

// ---------------------------------------------------------------------------------------------------------------
// Selecting several cards to act on together: their keys, kept in order so a card finds itself quickly. Only the
// view's shown cards count; the selection clears when the view or a filter changes (lib_sel_track).

static i32 lib_sel_slot(u64 key) // where key is or would go in lib.selected
{
    const Library &lib = g_app.library;
    i32 lo = 0, hi = lib.selected_count;
    while (lo < hi) {
        i32 mid = (lo + hi) / 2;
        if (lib.selected[mid] < key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static bool lib_selected(u64 key)
{
    const Library &lib = g_app.library;
    i32 i = lib_sel_slot(key);
    return i < lib.selected_count && lib.selected[i] == key;
}

static void lib_sel_set(u64 key, bool on)
{
    Library &lib = g_app.library;
    i32 i = lib_sel_slot(key);
    bool in = i < lib.selected_count && lib.selected[i] == key;
    if (on == in) return;
    if (on) {
        memmove(&lib.selected[i + 1], &lib.selected[i], (lib.selected_count - i) * sizeof lib.selected[0]);
        lib.selected[i] = key;
        lib.selected_count++;
    } else {
        memmove(&lib.selected[i], &lib.selected[i + 1], (lib.selected_count - i - 1) * sizeof lib.selected[0]);
        lib.selected_count--;
    }
}

static void lib_sel_clear()
{
    Library &lib = g_app.library;
    lib.selected_count = 0;
    lib.select_anchor = 0;
}

// Every card shown; with no anchor, the first becomes it.
static void lib_sel_all()
{
    Library &lib = g_app.library;
    if (!lib.select_anchor && lib.shown_count) lib.select_anchor = lib.items[lib.shown[0]].key;
    for (i32 s = 0; s < lib.shown_count; s++) lib_sel_set(lib.items[lib.shown[s]].key, true);
}

// Shift + click's range in n keys (the grid's order): from `anchor` to `to`, both included, as positions
// [*lo, *hi]. An anchor not among them gives `to` alone. False when `to` isn't among them.
static bool lib_range_bounds(const u64 *keys, i32 n, u64 anchor, u64 to, i32 *lo, i32 *hi)
{
    i32 from_at = -1, to_at = -1;
    for (i32 s = 0; s < n; s++) {
        if (keys[s] == anchor) from_at = s;
        if (keys[s] == to) to_at = s;
    }
    if (to_at < 0) return false;
    if (from_at < 0) from_at = to_at;
    *lo = ImMin(from_at, to_at);
    *hi = ImMax(from_at, to_at);
    return true;
}

// Shift + click: every card from the anchor to this one, in the grid's order, takes the opposite of this card's state
// (ticked when it's unticked, unticked when it's ticked), and this card becomes the anchor. With nothing selected,
// that's this card alone.
static void lib_sel_range(u64 to)
{
    Library &lib = g_app.library;
    if (lib.selected_count == 0) lib.select_anchor = to;
    static u64 keys[LIB_MAX_ITEMS];
    for (i32 s = 0; s < lib.shown_count; s++) keys[s] = lib.items[lib.shown[s]].key;
    i32 lo, hi;
    if (!lib_range_bounds(keys, lib.shown_count, lib.select_anchor, to, &lo, &hi)) return;
    bool on = !lib_selected(to);
    for (i32 s = lo; s <= hi; s++) lib_sel_set(keys[s], on);
    lib.select_anchor = to;
}

// A left click on card `key` (on its tick box when `on_box`). Shift + click, on the box or not, ticks or unticks the
// range from the anchor (lib_sel_range). A click on the box, Ctrl + click, or any click while cards are selected ticks or
// unticks the card, and it becomes the anchor. False when the click plays the card instead.
static bool lib_card_click(u64 key, bool shift, bool ctrl, bool on_box)
{
    Library &lib = g_app.library;
    if (shift) lib_sel_range(key);
    else if (on_box || ctrl || lib.selected_count > 0) {
        lib_sel_set(key, !lib_selected(key));
        lib.select_anchor = key;
    } else return false;
    return true;
}

// The selected cards that are shown, as indices into lib.items in the grid's order; how many.
static i32 lib_sel_indices(i32 *out)
{
    const Library &lib = g_app.library;
    i32 n = 0;
    if (lib.selected_count == 0) return 0;
    for (i32 s = 0; s < lib.shown_count; s++)
        if (lib_selected(lib.items[lib.shown[s]].key)) out[n++] = lib.shown[s];
    return n;
}

// Once a frame: the selection clears when the view or a filter changes, and drops cards no longer shown (once a
// scan has settled, so cards coming back from a rescan stay ticked).
static void lib_sel_track()
{
    Library &lib = g_app.library;
    u64 h = fnv64(&lib.view, sizeof lib.view);
    h = fnv64(&lib.range, sizeof lib.range, h);
    h = fnv64(&lib.range_from, sizeof lib.range_from, h);
    h = fnv64(&lib.range_to, sizeof lib.range_to, h);
    h = fnv64(&lib.sort, sizeof lib.sort, h);
    h = fnv64(lib.search, strlen(lib.search), h);
    h = fnv64(lib.game, strlen(lib.game), h);
    h = fnv64(lib.folder, strlen(lib.folder), h);
    h = fnv64(&g_app.config.side_folders, sizeof g_app.config.side_folders, h);
    if (h != lib.select_filter) {
        lib.select_filter = h;
        lib_sel_clear();
    }
    if (lib.scanning || lib.selected_count == 0) return;
    static i32 idx[LIB_MAX_ITEMS];
    i32 n = lib_sel_indices(idx);
    if (n == lib.selected_count) return;
    lib.selected_count = 0;
    for (i32 i = 0; i < n; i++) lib_sel_set(lib.items[idx[i]].key, true);
}

static const char *lib_noun(i32 n)
{
    return g_app.library.view == LIB_CLIPS ? (n == 1 ? "clip" : "clips") : (n == 1 ? "session" : "sessions");
}

// Puts the selected cards in folder fi, or takes them out of it: one save, one message.
static void lib_sel_folder_put(i32 fi, bool in)
{
    Library &lib = g_app.library;
    if (!lib_filing_ready()) return;
    static i32 idx[LIB_MAX_ITEMS];
    i32 n = lib_sel_indices(idx);
    u64 b = 1ull << fi;
    for (i32 i = 0; i < n; i++) {
        u64 key = lib.items[idx[i]].key, m = lib_folder_mask(key);
        if (((m & b) != 0) != in) lib_folder_mask_set(key, in ? m | b : m & ~b);
    }
    if (in) lib_message(false, "Added %d %s to %s", n, lib_noun(n), lib.folders[fi].name);
    else lib_message(false, "Took %d %s out of %s", n, lib_noun(n), lib.folders[fi].name);
    log_line("library: %d %s %s a folder", n, lib_noun(n), in ? "put in" : "taken out of");
    lib_folders_save();
    lib_refilter();
}

// Files the selected cards under one game and tells the art service about each.
static void lib_sel_set_game(const GamePickRow &r)
{
    const char *game = r.name;
    bool known = game_pick_known(r);
    Library &lib = g_app.library;
    static i32 idx[LIB_MAX_ITEMS];
    static u64 keys[LIB_MAX_ITEMS];
    static const char *names[LIB_MAX_ITEMS];
    static LibItem items[LIB_MAX_ITEMS / 8]; // copies told to the art service; a rescan rewrites lib.items
    i32 n = lib_sel_indices(idx), m = 0;
    for (i32 i = 0; i < n; i++) {
        const LibItem &it = lib.items[idx[i]];
        if (!strcmp(it.info.game, game)) continue;
        keys[m] = it.key;
        names[m++] = it.name;
    }
    if (m == 0) return;
    for (i32 i = 0, told = 0; i < n && told < COUNT(items); i++)
        if (strcmp(lib.items[idx[i]].info.game, game)) items[told++] = lib.items[idx[i]];
    if (!lib_notes_write(keys, names, m, "game", game)) return;
    log_line("library: %d %s are now %s", m, lib_noun(m), game);
    game_pick_filed(r);
    for (i32 i = 0; i < m && i < COUNT(items); i++) {
        char was[sizeof items[i].info.game];
        str_set(was, items[i].info.game);
        str_set(items[i].info.game, game);
        if (known) gamedb_clip_game(items[i], was, game);
    }
    lib_message(false, "%d %s filed under %s", m, lib_noun(m), game);
}

// Deleting the selection: each file (and its edit) goes to the Recycle Bin on a thread of its own, then the grid
// is scanned again once (LibDeleteJob).

// Deletes the job's cards with `del` (lib_recycle_files' answers), one after the other. A card that can't go is passed
// by; at the player's first No it stops. Returns how many went.
static i32 lib_delete_run(LibDeleteJob *job, int (*del)(Path *files))
{
    i32 gone = 0;
    for (i32 i = 0; i < job->count; i++) {
        Path went[LIB_ITEM_FILES]; // lib_recycle_files empties those already gone
        memcpy(went, job->files + LIB_ITEM_FILES * i, sizeof went);
        int r = del(job->files + LIB_ITEM_FILES * i);
        job->went[i] = r == 0;
        job->stopped = r == LIB_RECYCLE_NO;
        if (job->stopped) {
            log_line("library: the player said No: %d of %d stay", job->count - i, job->count);
            break;
        }
        if (!job->went[i]) {
            log_line("library: a file didn't go to the Recycle Bin (%d)", r);
            continue;
        }
        gone++;
        for (const Path &p : went)
            if (p.s[0]) raw_file_deleted(p.s); // its raw file links end
        for (i32 k = 0; k < LIB_ITEM_KEYS; k++)
            if (u64 key = job->cache_keys[LIB_ITEM_KEYS * i + k]) lib_cache_drop(job->cache, key);
    }
    return gone;
}

static DWORD WINAPI lib_delete_thread(void *arg)
{
    LibDeleteJob *job = (LibDeleteJob *)arg;
    CoInitializeEx(0, COINIT_APARTMENTTHREADED);
    i32 gone = lib_delete_run(job, [](Path *files) {
        return lib_recycle_files(files, LIB_ITEM_FILES, g_app.ui.hwnd, lib_recycle_flags(off_screen()));
    });
    CoUninitialize();
    Event e = {};
    e.kind = EV_LIBRARY;
    e.a = LIB_EV_DELETED;
    e.b = ((i64)job->count << 32) | gone;
    event_post(e);
    return 0;
}

// Sends the cards at `idx` (lib.items' indices) to the Recycle Bin with their files. False when another delete runs.
static bool lib_items_delete(const i32 *idx, i32 n)
{
    Library &lib = g_app.library;
    if (n == 0 || lib.deleting) return false;
    LibDeleteJob *job = (LibDeleteJob *)calloc(1, sizeof *job);
    job->files = (Path *)calloc(LIB_ITEM_FILES * n, sizeof(Path));
    job->keys = (u64 *)calloc(n, sizeof(u64));
    job->went = (bool *)calloc(n, sizeof(bool));
    job->cache_keys = (u64 *)calloc(LIB_ITEM_KEYS * n, sizeof(u64));
    job->count = n;
    job->cache = lib_cache_dir();
    job->started_us = now_us();
    player_close(&lib.hover);
    for (i32 i = 0; i < n; i++) {
        const LibItem &it = lib.items[idx[i]];
        Path *files = job->files + LIB_ITEM_FILES * i;
        for (i32 k = 0, count = lib_item_files(it, files); k < count; k++)
            if (lib.player.open && !wcscmp(lib.player.path.s, files[k].s)) library_close_player();
        job->keys[i] = it.key; // its share copies and links go once it has (LIB_EV_DELETED)
        lib_item_cache_keys(it, job->cache_keys + LIB_ITEM_KEYS * i);
    }
    log_line("library: deleting %d %s", n, lib_noun(n));
    memcpy(g_lib_dim, job->keys, n * sizeof *g_lib_dim);
    g_lib_dim_count = n;
    lib.deleting = true;
    g_lib_delete_job = job;
    HANDLE t = CreateThread(0, 0, lib_delete_thread, job, 0, 0);
    if (t) {
        CloseHandle(t);
        return true;
    }
    lib.deleting = false;
    g_lib_delete_job = 0;
    g_lib_dim_count = 0;
    lib_delete_job_free(job);
    lib_message(true, "Couldn't delete them");
    return false;
}

static void lib_sel_delete()
{
    static i32 idx[LIB_MAX_ITEMS];
    if (lib_items_delete(idx, lib_sel_indices(idx))) lib_sel_clear();
}

// The listed item whose clip or playable copy is at `path` (UTF-8), -1 for none.
static i32 lib_find_file(const char *path)
{
    const Library &lib = g_app.library;
    wchar_t w[MAX_PATH * 2];
    utf8_to_wide(path, w, COUNT(w));
    for (i32 i = 0; i < lib.item_count; i++) {
        const LibItem &it = lib.items[i];
        if (!_wcsicmp(lib_item_path(it).s, w) || (it.rendered && !_wcsicmp(lib_playable_path(it).s, w))) return i;
    }
    return -1;
}

// The card of the file at `file`: the listed item's, else for a file in the save folder (a clip just saved, not listed
// yet) the one it will get (lib_file_key_w). 0 for any other file.
static u64 lib_card_key(const wchar_t *file)
{
    char path[MAX_PATH * 3];
    wide_to_utf8(file, path, sizeof path);
    i32 i = lib_find_file(path);
    if (i >= 0) return g_app.library.items[i].key;
    return path_within(file, g_app.config.save_dir.s) ? lib_file_key_w(file) : 0;
}

// The file a Share of the clip at `file` is made from: the original its edit is of, for a clip that's rendered too
// (render.cpp), listed yet or not; else the file itself.
static Path lib_share_source(const wchar_t *file)
{
    Path p = {};
    DWORD n = GetFullPathNameW(file, MAX_PATH, p.s, 0); // "/" and ".." too
    if (!n || n >= MAX_PATH) wcsncpy(p.s, file, MAX_PATH - 1);
    char path[MAX_PATH * 3];
    wide_to_utf8(p.s, path, sizeof path);
    i32 i = lib_find_file(path);
    if (i >= 0) p = lib_item_path(g_app.library.items[i]);
    const wchar_t *slash = wcsrchr(p.s, L'\\');
    if (!slash || !path_within(p.s, g_app.config.save_dir.s)) return p;
    Path dir = p;
    dir.s[slash - p.s] = 0;
    Path source = path_join(path_join(dir, L"Source"), slash + 1);
    return path_is_file(source.s) ? source : p;
}

// Shares a clip known by its file, read as `m` from lib_share_source, as its card's Share does: with its edit, also
// when it's in the save folder and not listed yet. Another file has none. The job's id, 0 when Share is busy, or with
// *unread when the edit can't be read, which a notice says. `over`: share_clip_over's line for it.
static u32 lib_share_file(const wchar_t *file, const MediaInfo &m, const char *game, const char *from, bool *unread,
                          char *over, i32 over_cap)
{
    Path src = lib_share_source(file);
    char path[MAX_PATH * 3];
    wide_to_utf8(src.s, path, sizeof path);
    i32 i = lib_find_file(path);
    static LibItem it;
    static EditRecord rec;
    it = {};
    LibEdit has = LIB_EDIT_NONE;
    if (i >= 0) it = g_app.library.items[i];
    else {
        const char *slash = strrchr(path, '\\');
        str_set(it.name, slash ? slash + 1 : path);
        if (char *dot = strrchr(it.name, '.')) *dot = 0;
    }
    if (i >= 0 || path_within(src.s, g_app.config.save_dir.s)) has = lib_item_edit(it, &rec, LIB_SHARE_READ_MS);
    *unread = has == LIB_EDIT_UNREAD;
    if (*unread) {
        lib_share_unread();
        return 0;
    }
    const EditRecord *e = has == LIB_EDIT_HAS ? &rec : 0;
    if (over) share_clip_over(m, e, over, over_cap);
    const char *name = it.display_name[0] ? it.display_name : it.name;
    return share_start(share_clip_kind(m, 0, e, SHARE_AS_IS), src.s, m, e, name, game, it.key, 0, false, from);
}

// The selection's Delete dialog: "Delete 3 clips?" over the first names.
static void lib_sel_delete_modal()
{
    Library &lib = g_app.library;
    if (!kit_dialog_begin("Delete selected")) return;
    static i32 idx[LIB_MAX_ITEMS];
    i32 n = lib_sel_indices(idx);
    char title[64], names[300] = "";
    snprintf(title, sizeof title, "Delete %d %s?", n, lib_noun(n));
    i32 len = 0, listed = 0;
    for (; listed < n && listed < 3; listed++) {
        const LibItem &it = lib.items[idx[listed]];
        len += snprintf(names + len, sizeof names - len, "%s%s", listed ? ", " : "", it.display_name[0] ? it.display_name : it.name);
        if (len >= (i32)sizeof names - 1) break;
    }
    if (n > listed && len < (i32)sizeof names - 1) snprintf(names + len, sizeof names - len, " and %d more", n - listed);
    static char note[256];
    if (ImGui::IsWindowAppearing()) {
        static u64 keys[LIB_MAX_ITEMS];
        for (i32 i = 0; i < n; i++) keys[i] = lib.items[idx[i]].key;
        lib_delete_note(keys, n, note, sizeof note);
    }
    i32 b = kit_confirm(title, names, note[0] ? note : 0, 0, 0, false, ICON_DELETE "  Delete", KIT_DANGER);
    if (b == 1) lib_sel_delete();
    if (b != 0 || n == 0 || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
    kit_dialog_end();
}

// A button of the selection bar: an icon and a word on a quiet fill, red for Delete. True when clicked.
static bool lib_bar_button(const char *id, const char *icon, const char *label, bool danger = false)
{
    f32 h = ImGui::GetFrameHeight(), pad = kit_px(12), gap = kit_px(8), round = ImGui::GetStyle().FrameRounding;
    f32 isz = g_font->FontSize;
    ImVec2 is = g_font_icon->CalcTextSizeA(isz, FLT_MAX, 0, icon), ts = ImGui::CalcTextSize(label);
    f32 w = pad + is.x + gap + ts.x + pad;
    ImVec2 a = ImGui::GetCursorScreenPos();
    bool hit = ImGui::InvisibleButton(id, ImVec2(w, h)) && !kit_closed_here(ImGui::GetItemID());
    if (hit) dev_click("button", label);
    bool hot = ImGui::IsItemHovered();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    u32 fill = hot ? COL_HOVER : COL_PANEL2;
    u32 ink = danger ? COL_RED : COL_TEXT;
    dl->AddRectFilled(a, ImVec2(a.x + w, a.y + h), col32(fill), round);
    dl->AddText(g_font_icon, isz, ImVec2(a.x + pad, floorf(a.y + (h - is.y) / 2)), col32(danger ? ink : COL_DIM), icon);
    dl->AddText(ImVec2(a.x + pad + is.x + gap, floorf(a.y + (h - ts.y) / 2)), col32(ink), label);
    ImGui::SameLine(0, kit_px(6));
    return hit;
}

// The selection bar, in place of the date, order and search on the header's row from `at` to `right` (screen x):
// how many are selected, then what can be done to them all, and Clear at the far right.
static void lib_sel_bar(ImVec2 at, f32 right, i32 n)
{
    Library &lib = g_app.library;
    f32 fh = ImGui::GetFrameHeight();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    char count[32];
    snprintf(count, sizeof count, "%d selected", n);
    f32 slot = g_font_bold->CalcTextSizeA(g_font_bold->FontSize, FLT_MAX, 0, "0000 selected").x;
    dl->AddText(g_font_bold, g_font_bold->FontSize, ImVec2(at.x + kit_px(4), floorf(at.y + (fh - g_font_bold->FontSize) / 2)),
                col32(COL_TEXT), count);
    ImGui::SetCursorScreenPos(ImVec2(at.x + kit_px(4) + slot + kit_px(12), at.y));
    bool in_folder = g_app.config.side_folders && lib.folder[0];
    if (lib_bar_button("##sel_all", ICON_SELECT_ALL, "Select all")) lib_sel_all();
    ImVec2 game_at = ImGui::GetCursorScreenPos();
    if (lib_bar_button("##sel_game", ICON_GAME, "Change game")) ImGui::OpenPopup("sel_game");
    ImVec2 folder_at = ImGui::GetCursorScreenPos();
    if (lib_bar_button("##sel_folder", ICON_FOLDER, "Move to folder")) ImGui::OpenPopup("sel_folders");
    if (in_folder && lib_bar_button("##sel_out", ICON_CLOSE, "Remove from folder")) {
        i32 fi = lib_folder_find(lib.view, lib.folder);
        if (fi >= 0) lib_sel_folder_put(fi, false);
    }
    if (lib_bar_button("##sel_delete", ICON_DELETE, "Delete", true)) ImGui::OpenPopup("Delete selected");
    ImGui::SetCursorScreenPos(ImVec2(right - fh, at.y));
    if (kit_icon_button(ICON_CLOSE, "##sel_clear")) lib_sel_clear();

    ImGui::SetNextWindowPos(ImVec2(game_at.x, at.y + fh + kit_px(6)), ImGuiCond_Appearing);
    if (const GamePickRow *r = lib_game_pick("sel_game", "")) lib_sel_set_game(*r);
    ImGui::SetNextWindowPos(ImVec2(folder_at.x, at.y + fh + kit_px(6)));
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("sel_folders")) {
        i32 shown = 0;
        for (i32 i = 0; i < lib.folder_count; i++) {
            if (lib.folders[i].view != lib.view) continue;
            shown++;
            ImGui::PushID(i);
            if (kit_menu_item(ICON_FOLDER, lib.folders[i].name, false, kit_px(200))) lib_sel_folder_put(i, true);
            ImGui::PopID();
        }
        if (shown) ImGui::Separator();
        if (kit_menu_item(ICON_NEW_FOLDER, "New folder", false, kit_px(200))) {
            i32 i = lib_filing_ready() ? lib_folder_new("New folder") : -1;
            if (i >= 0) {
                lib_sel_folder_put(i, true);
                lib_folder_rename_start(i);
            }
        }
        kit_scroll_fade_window(COL_PANEL2);
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
}

// The name and the line under a card's picture.
static f32 lib_meta_h() { return kit_px(8) + g_font_bold->FontSize + kit_px(2) + g_font_small->FontSize + kit_px(2); }

// The drag of a card (inside its BeginDragDropSource): its picture and name; dragging a selected card carries the
// whole selection, and the picture gets a badge with how many.
static void lib_card_drag(const LibItem &it, LibThumb *th, bool sel, const char *shown)
{
    Library &lib = g_app.library;
    ImGui::SetDragDropPayload("LIB_CARD", &it.key, sizeof it.key);
    ImVec2 p0 = ImGui::GetCursorScreenPos(), ps(kit_px(112), kit_px(63));
    if (th && th->srv) ImGui::Image((ImTextureID)(intptr_t)th->srv, ps);
    else ImGui::Dummy(ps);
    if (sel && lib.selected_count > 1) {
        char many[16];
        snprintf(many, sizeof many, "%d", lib.selected_count);
        badge(ImGui::GetWindowDrawList(), ImVec2(p0.x + ps.x - kit_px(6), p0.y + kit_px(6)), true, false, many);
    }
    ImGui::TextUnformatted(it.display_name[0] ? it.display_name : shown);
    ImGui::EndDragDropSource();
}

// A card's picture from t0 to t1: its thumbnail, or under the mouse (`over`) the frame the mouse points at, and after
// half a second resting there its video, muted, from that point; with the play mark, where a click starts
// playing and the time. The length (or "Can't be played") in the corner otherwise.
static void lib_card_picture(const LibItem &it, ImVec2 t0, ImVec2 t1, LibThumb *th, bool over, bool renaming,
                             bool picking)
{
    Library &lib = g_app.library;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 w = t1.x - t0.x, round = kit_px(4);
    f32 frac = -1;
    if (over) {
        frac = (ImGui::GetIO().MousePos.x - t0.x) / w;
        frac = frac < 0 ? 0 : frac > 0.999f ? 0.999f : frac;
    }
    // Resting on the card: after half a second its video plays there, muted, from the mouse's point, until the
    // mouse moves or leaves.
    Player &hp = lib.hover;
    bool live = false;
    if (over) {
        ImVec2 m = ImGui::GetIO().MousePos;
        f64 now = ImGui::GetTime();
        if (lib.hover_key != it.key || fabsf(m.x - lib.hover_mx) > 2 || fabsf(m.y - lib.hover_my) > 2) {
            player_close(&hp);
            lib.hover_key = it.key;
            lib.hover_mx = m.x;
            lib.hover_my = m.y;
            lib.hover_since = now;
        }
        lib.hover_frame = ImGui::GetFrameCount();
        if (!hp.open && !renaming && it.info.duration > 0) {
            if (now - lib.hover_since >= 0.5) {
                hp.id = 3;
                player_open(&hp, lib_item_path(it), frac * it.info.duration, true, false);
            } else ui_wake(2);
        }
        // Its next frame before it's drawn: the picture drawn is then the one held from its decoder while the window
        // draws (play_render_begin), not one the decoder may already be writing the next frame into
        if (hp.open) player_update(&hp);
        live = hp.open && hp.loaded && hp.frame_ready && hp.srv && !hp.paused && !hp.seeking;
        g_uit_seen.card_over = true;
    }
    bool scrub = over && !live && lib_want_strip(it);
    if (live) {
        dl->AddImageRounded((ImTextureID)(intptr_t)hp.srv, t0, t1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, round);
        g_uit_seen.card_live = true;
        g_uit_seen.card_a = t0, g_uit_seen.card_z = t1;
        g_uit_seen.card_srv = hp.srv;
        g_uit_seen.card_frames = hp.frames;
        g_uit_seen.card_pos = hp.pos;
    } else if (scrub) {
        i32 f = (i32)(frac * lib.strip_frames);
        f32 u0 = (f32)f / lib.strip_frames, u1 = (f32)(f + 1) / lib.strip_frames;
        dl->AddImageRounded((ImTextureID)(intptr_t)lib.strip, t0, t1, ImVec2(u0, 0), ImVec2(u1, 1), IM_COL32_WHITE, round);
    } else if (th && th->srv) {
        dl->AddImageRounded((ImTextureID)(intptr_t)th->srv, t0, t1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, round);
    } else {
        dl->AddRectFilled(t0, t1, col32(COL_PANEL), round);
        ImGui::PushFont(g_font_icon);
        ImVec2 is = ImGui::CalcTextSize(ICON_VIDEO);
        dl->AddText(ImVec2(floorf((t0.x + t1.x - is.x) / 2), floorf((t0.y + t1.y - is.y) / 2)),
                    col32(th && th->failed ? COL_FAINT : COL_HOVER), ICON_VIDEO);
        ImGui::PopFont();
    }
    char text[64];
    if (over) {
        if (live) frac = it.info.duration > 0 ? (f32)(hp.pos / it.info.duration) : 0;
        frac = frac < 0 ? 0 : frac > 0.999f ? 0.999f : frac;
        if (!live) {
            dl->AddRectFilled(t0, t1, IM_COL32(0, 0, 0, 50), round);
            if (!picking) lib_play_mark(dl, ImVec2((t0.x + t1.x) / 2, (t0.y + t1.y) / 2), kit_px(24));
        }
        // Where a click starts playing: a bar the whole width of the picture's bottom edge (the picture's own
        // rounded shape, clipped to a strip, so it follows the corners), and the time.
        f32 in = kit_px(10), bh = kit_px(4), by = t1.y - bh;
        if (!picking) {
            dl->PushClipRect(ImVec2(t0.x, by), t1, true);
            dl->AddRectFilled(t0, t1, IM_COL32(255, 255, 255, 70), round);
            dl->PopClipRect();
            dl->PushClipRect(ImVec2(t0.x, by), ImVec2(t0.x + frac * w, t1.y), true);
            dl->AddRectFilled(t0, t1, col32(COL_ACCENT), round);
            dl->PopClipRect();
        }
        f32 time_w = 0;
        if (it.info.duration > 0) {
            fmt_time(frac * it.info.duration, text, sizeof text);
            time_w = badge(dl, ImVec2(t1.x - in, by - kit_px(6)), true, true, text) + kit_px(6);
        }
        if (it.info.track_count > 1) { // left of the time
            snprintf(text, sizeof text, "%d tracks", it.info.track_count);
            badge(dl, ImVec2(t1.x - in - time_w, by - kit_px(6)), true, true, text);
        }
    } else if (it.info.duration > 0) {
        fmt_time(it.info.duration, text, sizeof text);
        badge(dl, ImVec2(t1.x - kit_px(8), t1.y - kit_px(8)), true, true, text);
    } else if (it.probed) { // the file couldn't be read (lib_prober): in the length's place
        badge(dl, ImVec2(t1.x - kit_px(8), t1.y - kit_px(8)), true, true, "Can't be played");
    }
}

// The card's marks while its playable copy is being made (render.cpp).
static void lib_card_render_marks(const LibItem &it, ImVec2 t0, ImVec2 t1)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 w = t1.x - t0.x, round = kit_px(4);
    // Bottom left, where nothing else goes: a round badge while its playable copy is being made (render.cpp): an
    // accent arc turning while it renders, a still faint ring while it waits its turn.
    f32 bx = t0.x + kit_px(8);
    f32 rf = render_progress(it.key);
    bool rendering = rf >= 0;
    if (!rendering && render_waiting(it.key)) rf = 0;
    if (rf >= 0) {
        f32 br = (g_font_small->FontSize + kit_px(4)) / 2, ar = br - kit_px(4);
        ImVec2 bc(floorf(bx + br), floorf(t1.y - kit_px(10) - br));
        dl->AddCircleFilled(bc, br, IM_COL32(0, 0, 0, 192), 24);
        dl->AddCircle(bc, ar, col32(0xffffff, rendering ? 0.2f : 0.45f), 24, kit_px(1.5f));
        if (rendering) {
            f32 a0 = (f32)fmod(ImGui::GetTime() * 2.5, 2 * IM_PI);
            dl->PathArcTo(bc, ar, a0, a0 + IM_PI * 0.7f, 16);
            dl->PathStroke(col32(COL_ACCENT), 0, kit_px(1.5f));
        }
    }
    // Along the top edge while its playable copy is being made: a thin bar of how far it's got. Waiting its turn, the
    // empty track alone.
    if (rf >= 0) {
        f32 eh = kit_px(3);
        dl->PushClipRect(t0, ImVec2(t1.x, t0.y + eh), true);
        dl->AddRectFilled(t0, t1, col32(0xffffff, 0.25f), round);
        dl->PopClipRect();
        dl->PushClipRect(t0, ImVec2(t0.x + w * (rf > 1 ? 1 : rf), t0.y + eh), true);
        dl->AddRectFilled(t0, t1, col32(COL_ACCENT), round);
        dl->PopClipRect();
        if (render_progress(it.key) >= 0) ui_wake(); // waiting, it changes only with the look every 10 s
    }
}

// Top right, where nothing else goes: an amber pause mark while the clip's link is paused, which its Share
// button doesn't show. What Share gives at once is on the button itself (share_ready_kind).
static void lib_card_paused_mark(const LibItem &it, ImVec2 t0, ImVec2 t1)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ClipShareState cs = lib_clip_state(it);
    if (cs.link && cs.link_paused && !cs.link_ready) {
        f32 mark_r = kit_px(11), msz = kit_px(12);
        ImVec2 mark_c(t1.x - kit_px(8) - mark_r, t0.y + kit_px(8) + mark_r);
        dl->AddCircleFilled(mark_c, mark_r, IM_COL32(0, 0, 0, 170));
        ImVec2 gs = g_font_icon->CalcTextSizeA(msz, FLT_MAX, 0, ICON_PAUSE);
        dl->AddText(g_font_icon, msz, ImVec2(floorf(mark_c.x - gs.x / 2), floorf(mark_c.y - gs.y / 2)), col32(COL_WARN),
                    ICON_PAUSE);
    }
}

// Selected: an accent ring just outside the picture (t0 to t1). The tick box from b0 to b1: filled with a tick
// when selected, else a ring, which out of select mode shows only faintly while the card is under the mouse
// (`over`), and in full under the mouse itself.
static void lib_card_tick(ImVec2 t0, ImVec2 t1, ImVec2 b0, ImVec2 b1, bool sel, bool over, bool picking)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 box = b1.x - b0.x, round = kit_px(4);
    if (sel) {
        f32 out = kit_px(4); // 2 px wide, 3 px off the picture
        dl->AddRect(ImVec2(t0.x - out, t0.y - out), ImVec2(t1.x + out, t1.y + out), col32(COL_ACCENT), round + out, 0,
                    kit_px(2));
    }
    if (sel || over || picking) {
        ImVec2 cm = ImGui::GetIO().MousePos;
        bool box_hot = over && cm.x >= b0.x - kit_px(4) && cm.x < b1.x + kit_px(4) && cm.y >= b0.y - kit_px(4) &&
                       cm.y < b1.y + kit_px(4);
        if (over) kit_tip_rect(ImVec2(b0.x - kit_px(4), b0.y - kit_px(4)), ImVec2(b1.x + kit_px(4), b1.y + kit_px(4)),
                               sel ? "Unselect" : "Select");
        if (sel) {
            dl->AddRectFilled(b0, b1, col32(box_hot ? COL_ACCENT_HOVER : COL_ACCENT), kit_px(4));
            ImVec2 cs = g_font_icon->CalcTextSizeA(box * 0.6f, FLT_MAX, 0, ICON_CHECK);
            dl->AddText(g_font_icon, box * 0.6f, ImVec2(floorf(b0.x + (box - cs.x) / 2), floorf(b0.y + (box - cs.y) / 2)),
                        col32(COL_ACCENT_INK), ICON_CHECK);
        } else {
            bool faint = !picking && !box_hot;
            // Dark under the ring, so it reads over bright pictures
            dl->AddRectFilled(b0, b1, IM_COL32(10, 10, 10, box_hot ? 235 : faint ? 90 : 220), kit_px(4));
            dl->AddRect(b0, b1, IM_COL32(255, 255, 255, box_hot ? 255 : faint ? 80 : 220), kit_px(4), 0, kit_px(1.5f));
        }
    }
}

// The game's icon at `p`, `isz` square. No game (GAME_DESKTOP, GAME_NOT_OURS) and a custom game get a plain glyph,
// never an icon looked up by name.
static void lib_card_game_icon(const LibItem &it, ImVec2 p, f32 isz)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    bool desktop = !strcmp(it.info.game, GAME_DESKTOP), no_game = game_is_none(it.info.game);
    bool custom = !no_game && it.info.game[0] && game_is_custom(it.info.game);
    ID3D11ShaderResourceView *icon = it.info.game[0] && !no_game && !custom ? game_icon(it.info.game) : 0;
    const char *glyph = custom ? ICON_GAME : desktop ? ICON_MONITOR : ICON_VIDEO;
    if (icon) dl->AddImageRounded((ImTextureID)icon, p, ImVec2(p.x + isz, p.y + isz), ImVec2(0, 0), ImVec2(1, 1),
                                  IM_COL32_WHITE, kit_px(3));
    else {
        dl->AddRectFilled(p, ImVec2(p.x + isz, p.y + isz), col32(COL_PANEL), kit_px(3));
        ImGui::PushFont(g_font_icon);
        ImVec2 is = ImGui::CalcTextSize(glyph);
        dl->AddText(ImVec2(floorf(p.x + (isz - is.x) / 2), floorf(p.y + (isz - is.y) / 2)), col32(COL_FAINT), glyph);
        ImGui::PopFont();
    }
}

// The card's name as a field while it is renamed, at (tx, y), `tw` wide: Enter or clicking away renames (or keeps
// editing, with why it can't be), Escape leaves it as it was.
static void lib_card_rename(const LibItem &it, f32 tx, f32 y, f32 tw)
{
    Library &lib = g_app.library;
    ImGui::PushID((const void *)(uintptr_t)it.key);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(kit_px(4), kit_px(1)));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, kit_px(4));
    ImGui::SetCursorScreenPos(ImVec2(tx - kit_px(4), y - kit_px(1)));
    ImGui::SetNextItemWidth(tw + kit_px(4));
    if (lib.rename_focus) {
        ImGui::SetKeyboardFocusHere();
        lib.rename_focus = false;
    }
    i32 cap = lib.rename_display_name ? (i32)sizeof it.display_name : (i32)sizeof lib.rename_buf;
    const char *hint = lib.rename_display_name ? "Add a display name" : "";
    bool enter = ImGui::InputTextWithHint("##rename", hint, lib.rename_buf, cap,
                                          ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
    bool left = ImGui::IsItemDeactivated(), esc = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    ImGui::PopStyleVar(2);
    ImGui::PopID();
    if (esc) lib.rename_key = 0; // Esc: as it was
    else if (enter || left) { // Enter or clicking away: rename (or keep editing, with why it can't be)
        if (lib_rename_apply()) lib.rename_key = 0;
        else lib.rename_focus = true;
    }
}

// The dim line under a card's name at (tx, y), `tw` wide: the game, when and the size; the rename's error while it
// has one; a note mark at its right end when the clip has a comment. A video with no game says "Pick a game" in
// its place, and a click on those words opens the game picker: returns whether it does, with the words' place
// in p0 to p1.
static bool lib_card_line(const LibItem &it, f32 tx, f32 y, f32 tw, bool picking, bool over, ImVec2 *p0, ImVec2 *p1)
{
    Library &lib = g_app.library;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    bool renaming = lib.rename_key == it.key;
    char when[48], size[24], line[300];
    fmt_when(it.when_us, when, sizeof when);
    fmt_size(it.size, size, sizeof size);
    bool err = renaming && lib.rename_error[0];
    if (err) str_set(line, lib.rename_error);
    else if (it.display_name[0] || (renaming && lib.rename_display_name))
        snprintf(line, sizeof line, "%s  -  %s", it.name, size);
    else if (lib_name_dated(it.name, it.kind == LIB_SESSIONS))
        snprintf(line, sizeof line, "%s  -  %s", it.info.game, size);
    else snprintf(line, sizeof line, "%s  -  %s  -  %s", it.info.game, when, size);
    ImGui::PushFont(g_font_small);
    f32 line_w = tw;
    if (lib_comment(it.key)[0] && !err) { // a note at the line's right end, the same spot on every card
        f32 gsz = g_font_small->FontSize;
        ImVec2 gs = g_font_icon->CalcTextSizeA(gsz, FLT_MAX, 0, ICON_COMMENT);
        dl->AddText(g_font_icon, gsz, ImVec2(floorf(tx + tw - gs.x), floorf(y + (gsz - gs.y) / 2 + kit_px(1))), col32(COL_DIM),
                    ICON_COMMENT);
        line_w = tw - gs.x - kit_px(8);
    }
    RawEnd raw_why = err ? RAW_END_NONE : raw_ended_for(lib_item_path(it).s);
    if (raw_why) { // its raw file link ended: an amber mark left of the note, and why under the mouse
        f32 gsz = g_font_small->FontSize;
        ImVec2 gs = g_font_icon->CalcTextSizeA(gsz, FLT_MAX, 0, ICON_UPLOAD);
        ImVec2 g0(floorf(tx + line_w - gs.x), floorf(y + (gsz - gs.y) / 2 + kit_px(1)));
        dl->AddText(g_font_icon, gsz, g0, col32(COL_WARN), ICON_UPLOAD);
        char tip[96];
        snprintf(tip, sizeof tip, "Raw file link ended: %s", raw_end_text(raw_why, true));
        if (over) kit_tip_rect(g0, ImVec2(g0.x + gs.x, g0.y + gsz), tip);
        line_w -= gs.x + kit_px(8);
    }
    // A video with no game says "Pick a game" in its place, and a click on those words opens the game picker
    bool pick = !err && !it.display_name[0] && !renaming && !picking && !strcmp(it.info.game, GAME_NOT_OURS);
    if (pick) {
        const char *ask = "Pick a game";
        f32 aw = ImMin(ImGui::CalcTextSize(ask).x, line_w);
        *p0 = ImVec2(tx, y), *p1 = ImVec2(tx + aw, y + ImGui::GetFontSize());
        bool hot = ImGui::IsMouseHoveringRect(*p0, *p1) && over;
        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        text_clipped(dl, *p0, line_w, col32(hot ? COL_WHITE : COL_TEXT), ask);
        const char *rest = line + strlen(GAME_NOT_OURS); // "  -  <when>  -  <size>"
        f32 rx = tx + ImGui::CalcTextSize(ask).x;
        if (rx < tx + line_w) text_clipped(dl, ImVec2(rx, y), tx + line_w - rx, col32(COL_DIM), rest);
    } else text_clipped(dl, ImVec2(tx, y), line_w, col32(err ? COL_RED : COL_DIM), line);
    ImGui::PopFont();
    return pick;
}

// The Share button, the same wherever there is one (cards, the player, the editor, the Timeline's saves): a grey
// square from s0 to s1, lighter under the mouse, with `icon`, tinted as KIT_TINT (share_ready_kind) or faint when
// `greyed`. `ring` 0..1 draws the Cancel ring at that progress in place of the icon. `tip` is two lines, a click's
// and a right-click's (SHARE_TIP_KEYS), or one line without keys. A click shares, a right-click opens the Share
// options; there is no arrow. Returns 1 for a click, 2 for a right-click.
static i32 share_square(const char *id, ImVec2 s0, ImVec2 s1, const char *icon, KitKind kind, bool greyed, f32 ring,
                        const char *tip)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImGui::SetCursorScreenPos(s0);
    bool click = ImGui::InvisibleButton(id, ImVec2(s1.x - s0.x, s1.y - s0.y));
    bool hot = ImGui::IsItemHovered(), held = hot && ImGui::IsItemActive();
    bool menu = hot && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    if (tip) kit_tip(tip, strchr(tip, '\n') ? SHARE_TIP_KEYS : 0);
    f32 round = ImGui::GetStyle().FrameRounding;
    dl->AddRectFilled(s0, s1, col32(hot && !greyed ? COL_HOVER : COL_PANEL2, held ? 0.8f : 1.f), round);
    if (kind == KIT_TINT) dl->AddRectFilled(s0, s1, col32(COL_ACCENT, hot ? 0.3f : 0.2f), round);
    ImVec2 c((s0.x + s1.x) / 2, (s0.y + s1.y) / 2);
    if (ring >= 0) {
        share_cancel_ring(dl, ImVec2(floorf(c.x), floorf(c.y)), kit_px(8), ring, COL_TEXT);
        ui_wake();
    } else kit_icon_at(dl, c, col32(greyed ? COL_FAINT : kind == KIT_TINT ? COL_ACCENT_HOVER : COL_TEXT), icon);
    return click ? 1 : menu ? 2 : 0;
}

// The Share button of `it` from s0 to s1 (share_square): a click shares as the one-click rule picks; true for a
// right-click, where the caller opens its Share menu. While its share runs the button is its Cancel with the ring.
static bool lib_card_share(const LibItem &it, ImVec2 s0, ImVec2 s1)
{
    ShareJobView sj = g_lib_share_job && g_lib_share_job_key == it.key ? share_job(g_lib_share_job) : ShareJobView{};
    bool running = sj.id && sj.state < SHARE_DONE;
    bool big = !running && lib_share_too_big(it); // greyed, its click says why
    ClipShareState cs = lib_clip_state(it);
    KitKind kind = running || big ? KIT_SECONDARY : share_ready_kind(cs, KIT_SECONDARY);
    const char *tip = running ? "Cancel the share" : big ? "Too big for your connected hosts" : share_ready_tip(cs);
    ImGui::PushID((const void *)(uintptr_t)it.key);
    i32 b = share_square("##cardshare", s0, s1, big ? ICON_SHARE : share_ready_icon(cs), kind,
                         big, running ? sj.progress : -1, tip);
    ImGui::PopID();
    if (running) {
        if (b == 1) {
            log_line("library: share %u cancelled", sj.id);
            share_cancel(sj.id);
        }
    } else if (b == 1) {
        dev_click("library", "card share");
        lib_share_decided(it);
    } else if (b == 2 && !lib_share_refused(it)) {
        dev_click("library", "card share menu");
        return true;
    }
    return false;
}

// lib_card_share on a card, its right-click opening the card's Share menu (lib_item_menu draws it)
static void lib_card_share_menu(const LibItem &it, ImVec2 s0, ImVec2 s1)
{
    if (!lib_card_share(it, s0, s1)) return;
    g_app.library.target = it;
    g_card_share_open = true;
    g_card_share_at[0] = s0, g_card_share_at[1] = s1;
}

// One card: its period above it (on the first card of one, lib_period), the picture, the name and one dim line.
// Under the mouse the picture scrubs through the file (a click plays from there); a right-click opens its menu.
// A tick box in the picture's top left corner, under the mouse or while any card is selected, selects it; while
// any is, a click on a card ticks it too (Ctrl + click always, Shift + click a range on or off).
static void lib_card(const LibItem &it, ImVec2 a, f32 w, f32 thumb_h, f32 day_h, bool show_day)
{
    Library &lib = g_app.library;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 meta_h = lib_meta_h();
    if (show_day && (lib.sort == SORT_NEWEST || lib.sort == SORT_OLDEST || lib.sort == SORT_GAME)) {
        char day[64];
        if (lib.sort == SORT_GAME) str_set(day, it.info.game);
        else lib_period(it.when_us, day, sizeof day);
        ImGui::PushFont(g_font_bold);
        dl->AddText(ImVec2(a.x, a.y + day_h - ImGui::GetFontSize() - kit_px(7)), col32(COL_DIM), day);
        ImGui::PopFont();
    }
    ImVec2 t0(a.x, a.y + day_h), t1(a.x + w, a.y + day_h + thumb_h);
    ImGui::SetCursorScreenPos(t0);
    ImGui::PushID((const void *)(uintptr_t)it.key);
    bool renaming = lib.rename_key == it.key;
    char shown[300];
    lib_shown_name(it.name, it.kind == LIB_SESSIONS, shown, sizeof shown);
    ImGui::SetNextItemAllowOverlap(); // the Share button sits on it
    bool pressed = ImGui::InvisibleButton("card", ImVec2(w, renaming ? thumb_h : thumb_h + meta_h));
    uit_card(ImGui::GetItemRectMin(), ImVec2(ImGui::GetItemRectMax().x, t1.y));
    if (ImGui::IsItemHovered() && ImGui::IsKeyPressed(ImGuiKey_F2, false) && !renaming) lib_rename_start(it);
    // A click plays it; a drag carries it to a folder in the list on the left.
    ImGuiIO &io = ImGui::GetIO();
    bool clicked = pressed && io.MouseDragMaxDistanceSqr[0] < io.MouseDragThreshold * io.MouseDragThreshold;
    // The Share button's place in the caption: a right-click there is the button's, never the card's menu
    f32 sh = kit_px(28), sw = sh, isz = g_font_bold->FontSize + kit_px(2) + g_font_small->FontSize;
    ImVec2 s0(a.x + w - sw, floorf(t1.y + kit_px(8) + (isz - sh) / 2)), s1(s0.x + sw, s0.y + sh);
    bool menu = ImGui::IsItemClicked(ImGuiMouseButton_Right) && !ImGui::IsMouseHoveringRect(s0, s1);
    bool over = ImGui::IsWindowHovered() && !ImGui::GetDragDropPayload() &&
                ImGui::IsMouseHoveringRect(t0, ImVec2(t1.x, t1.y + meta_h));
    LibThumb *th = lib_thumb(it);
    if (!(th && (th->srv || th->failed)) && it.probed && it.info.duration > 0) g_lib_missing++;
    bool sel = lib_selected(it.key), picking = lib.selected_count > 0;
    if (!renaming && ImGui::BeginDragDropSource()) lib_card_drag(it, th, sel, shown);
    lib_card_picture(it, t0, t1, th, over, renaming, picking);
    lib_card_render_marks(it, t0, t1);
    lib_card_paused_mark(it, t0, t1);
    f32 box = kit_px(17);
    ImVec2 b0(t0.x + kit_px(10), t0.y + kit_px(10)), b1(b0.x + box, b0.y + box);
    lib_card_tick(t0, t1, b0, b1, sel, over, picking);
    ImGui::PopID();
    if (menu) { // opened outside the card's ID, where lib_item_menu() looks for it
        lib.target = it;
        lib.open_menu = true;
    }
    // The caption: the game's icon, then the name and one dim line, and the Share button on the right, in the same
    // place on every card. Renaming edits the name right there.
    f32 y = t1.y + kit_px(8);
    f32 tx = a.x + isz + kit_px(10), tw = a.x + w - sw - kit_px(10) - tx;
    lib_card_game_icon(it, ImVec2(a.x, y), isz);
    ImGui::PushFont(g_font_bold);
    if (renaming) lib_card_rename(it, tx, y, tw);
    else text_clipped(dl, ImVec2(tx, y), tw, col32(sel ? COL_ACCENT : COL_TEXT),
                      it.display_name[0] ? it.display_name : shown);
    y += ImGui::GetFontSize() + kit_px(2);
    ImGui::PopFont();
    ImVec2 p0, p1;
    bool pick = lib_card_line(it, tx, y, tw, picking, over, &p0, &p1);
    if (pick) uit_target("Pick a game", p0, p1);
    if (lib_shares(it)) lib_card_share_menu(it, s0, s1); // a session's slot stays empty
    if (lib_dimmed(it.key)) // being deleted: the page's colour over the card, picture and caption
        dl->AddRectFilled(t0, ImVec2(t1.x, t1.y + meta_h), col32(COL_BG, 0.6f));
    if (clicked) {
        ImVec2 c = io.MouseClickedPos[0];
        bool on_box = c.x >= b0.x - kit_px(4) && c.x < b1.x + kit_px(4) && c.y >= b0.y - kit_px(4) && c.y < b1.y + kit_px(4);
        bool on_pick = pick && c.x >= p0.x && c.x < p1.x && c.y >= p0.y - kit_px(2) && c.y < p1.y + kit_px(2);
        if (on_pick) {
            lib.target = it;
            g_card_pick_game = true;
        } else if (!lib_card_click(it.key, io.KeyShift, io.KeyCtrl, on_box)) library_play(it);
    }
}

// The playback volume as last given to the player (play_volume), and the player gen it was given to
static f32 g_lib_volume_heard = -1;
static u32 g_lib_volume_gen = 0xffffffff;
static u32 g_lib_sound_gen = 0xffffffff;  // the player gen its tracks were last picked for
static bool g_lib_sound_show;              // `show sound`: the sound menu opens

// The picture's zoom in the player: z 1 (all of it) to 8; cx, cy the middle of what shows, in the frame's 0..1.
// Back to all of it for each clip opened.
static f32 g_lib_view_z = 1, g_lib_view_cx = 0.5f, g_lib_view_cy = 0.5f;
static u32 g_lib_view_gen = 0xffffffff; // the player gen it's for
static bool g_lib_view_pan;             // the press on the picture has moved: a pan, not a click
static bool g_lib_frame_ask;            // `show frame-menu`: once there's a frame, zoomed 2x and the picture's menu open

static void lib_view_clamp()
{
    g_lib_view_z = g_lib_view_z < 1 ? 1 : g_lib_view_z > 8 ? 8 : g_lib_view_z;
    f32 hs = 0.5f / g_lib_view_z;
    g_lib_view_cx = g_lib_view_cx < hs ? hs : g_lib_view_cx > 1 - hs ? 1 - hs : g_lib_view_cx;
    g_lib_view_cy = g_lib_view_cy < hs ? hs : g_lib_view_cy > 1 - hs ? 1 - hs : g_lib_view_cy;
}

static void lib_view_reset()
{
    g_lib_view_z = 1;
    g_lib_view_cx = g_lib_view_cy = 0.5f;
}

// The zoom as drawn, easing to the real one (g_lib_view_*) as the Timeline's view does
static f32 g_lib_shown_z = 1, g_lib_shown_cx = 0.5f, g_lib_shown_cy = 0.5f;

static void lib_view_snap()
{
    g_lib_shown_z = g_lib_view_z;
    g_lib_shown_cx = g_lib_view_cx;
    g_lib_shown_cy = g_lib_view_cy;
}

// One frame's step of the zoom drawn toward the real one, a fast ease-out (about 75 ms to 95%). The part shown keeps
// the point it zooms around in its place and changes size by even ratios; it lands when under half a pixel off, the
// picture pw x ph pixels. Wheel ticks move the real zoom, so they stack.
static bool lib_view_easing()
{
    return g_lib_shown_z != g_lib_view_z || g_lib_shown_cx != g_lib_view_cx || g_lib_shown_cy != g_lib_view_cy;
}

static void lib_view_ease(f32 pw, f32 ph)
{
    f32 dt = ImGui::GetIO().DeltaTime;
    if (dt > 1 / 50.f) dt = 1 / 50.f; // the first frame after a quiet wait eases from where it was
    f64 k = 1 - exp(-(f64)dt / 0.025);
    f64 s0 = 1.0 / g_lib_shown_z, s1 = 1.0 / g_lib_view_z; // how much of the frame shows across
    f64 a0[2] = {g_lib_shown_cx - s0 / 2, g_lib_shown_cy - s0 / 2};
    f64 a1[2] = {g_lib_view_cx - s1 / 2, g_lib_view_cy - s1 / 2};
    f64 px[2] = {pw > 1 ? pw : 1, ph > 1 ? ph : 1};
    bool landed = fabs(s1 - s0) / s1 * fmax(px[0], px[1]) < 0.5;
    for (i32 i = 0; i < 2; i++)
        if (fabs(a1[i] - a0[i]) / s1 * px[i] >= 0.5) landed = false;
    if (landed) {
        lib_view_snap();
        return;
    }
    // where the still point sits across the part shown, on each axis; a move with it far outside goes evenly
    f64 f[2];
    bool still = s0 != s1;
    for (i32 i = 0; i < 2; i++) {
        f[i] = still ? (a1[i] - a0[i]) / (s0 - s1) : 0;
        if (fabs(f[i] - 0.5) > 1.5) still = false;
    }
    f64 sz = still ? exp(log(s0) + (log(s1) - log(s0)) * k) : s0 + (s1 - s0) * k, a[2];
    for (i32 i = 0; i < 2; i++) a[i] = still ? a0[i] + f[i] * s0 - f[i] * sz : a0[i] + (a1[i] - a0[i]) * k;
    g_lib_shown_z = (f32)(1 / sz);
    g_lib_shown_cx = (f32)(a[0] + sz / 2);
    g_lib_shown_cy = (f32)(a[1] + sz / 2);
    ui_wake(2);
}

static TrackKind ed_track_kind(const MediaInfo &m, i32 slot); // editor.cpp

// What plays for the ticked tracks in `mask` (one bit per audio track; 0 = as it opens: all ticked but those in
// `off`, the tracks no Mix holds, a raw mic). The file's own tracks come after its Mix when it has one: with just
// the tracks the Mix holds ticked the Mix plays (-1), else the ticked ones go in `out` and their count comes back.
static i32 lib_sound_plan(bool has_mix, i32 tracks, u32 mask, u32 off, i32 *out)
{
    i32 n = 0;
    bool mix = has_mix;
    for (i32 t = has_mix ? 1 : 0; t < tracks && t < MEDIA_MAX_TRACKS; t++) {
        bool held = !(off >> t & 1), on = mask ? (mask >> t & 1) != 0 : held;
        if (on) out[n++] = t;
        if (on != held) mix = false;
    }
    return mix ? -1 : n;
}

// Whether a saved track's title is app `a`'s: the name it is shown by, the one Options gives it, its File
// description, its exe's name without ".exe", or a VoiceStreams person's name. Any case, as a name may have been
// typed or described otherwise when the clip was saved.
static bool lib_track_is_app(const char *title, const AppInfo &a)
{
    char dn[128], stem[64], who[64];
    display_name_of(&a, a.exe.s, dn, sizeof dn);
    snprintf(stem, sizeof stem, "%s", a.exe.s);
    size_t n = strlen(stem);
    if (n > 4 && !_stricmp(stem + n - 4, ".exe")) stem[n - 4] = 0;
    return !_stricmp(dn, title) || (a.name.s[0] && !_stricmp(a.name.s, title)) ||
           (a.desc.s[0] && !_stricmp(a.desc.s, title)) || !_stricmp(stem, title) ||
           (voicestreams_name(a.exe.s, who, sizeof who) && !_stricmp(who, title));
}

// A saved track's picture: a game's art, else the icon of the app it was saved from (lib_track_is_app, else a
// VoiceStreams person's exe by their name), a Discord person's being their picture (their VoiceStreams exe's icon).
// 0 when there's none, for the kind's symbol.
static ID3D11ShaderResourceView *lib_track_icon(const char *title, TrackKind kind)
{
    if (kind == KIND_MIC || kind == KIND_MIX) return 0;
    if (kind == KIND_GAME)
        if (ID3D11ShaderResourceView *srv = game_db_icon(title)) return srv;
    const Config &c = g_app.config;
    for (i32 i = 0; i < c.app_count; i++)
        if (lib_track_is_app(title, c.apps[i])) return app_icon(c.apps[i].exe.s);
    // No app in the settings by that name: a Discord person VoiceStreams has an exe for, looked for once a name
    if (kind == KIND_GAME) return 0;
    static struct { char title[32], exe[96], path[MAX_PATH * 3]; } seen[32];
    static i32 seen_count;
    for (i32 i = 0; i < seen_count; i++)
        if (!strcmp(seen[i].title, title)) return seen[i].exe[0] ? app_icon(seen[i].exe, 0, seen[i].path) : 0;
    if (seen_count == COUNT(seen)) return 0;
    auto &s = seen[seen_count++];
    snprintf(s.title, sizeof s.title, "%s", title);
    if (!voicestreams_exe_named(title, s.exe, sizeof s.exe, s.path, sizeof s.path)) s.exe[0] = 0;
    return s.exe[0] ? app_icon(s.exe, 0, s.path) : 0;
}

// A row of the sound menu: a tick box, the track's icon and its name, and a thin bar down the row's left edge in its
// kind's colour (kind_rgb, the Timeline's row colours). True when clicked; the menu stays open.
static bool lib_track_row(i32 t, const char *title, TrackKind kind, bool ticked, f32 w)
{
    f32 h = kit_px(34), box = kit_px(16), is = kit_px(20);
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::PushID(t);
    bool clicked = ImGui::Selectable("##track", false, ImGuiSelectableFlags_NoAutoClosePopups, ImVec2(w, h));
    bool hot = ImGui::IsItemHovered();
    ImGui::PopID();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + kit_px(2)); // rows 2 apart
    if (clicked) dev_click("track", title);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 b0(a.x + kit_px(10), floorf(a.y + (h - box) / 2)), b1(b0.x + box, b0.y + box);
    if (ticked) {
        dl->AddRectFilled(b0, b1, col32(hot ? COL_ACCENT_HOVER : COL_ACCENT), kit_px(4));
        ImVec2 cs = g_font_icon->CalcTextSizeA(box * 0.6f, FLT_MAX, 0, ICON_CHECK);
        dl->AddText(g_font_icon, box * 0.6f, ImVec2(floorf(b0.x + (box - cs.x) / 2), floorf(b0.y + (box - cs.y) / 2)),
                    col32(COL_ACCENT_INK), ICON_CHECK);
    } else {
        dl->AddRectFilled(b0, b1, col32(COL_BG), kit_px(4));
        dl->AddRect(b0, b1, col32(hot ? COL_DIM : COL_FAINT), kit_px(4), 0, kit_px(1.5f));
    }
    f32 ix = b1.x + kit_px(12), iy = floorf(a.y + (h - is) / 2);
    u32 kc = col32(kind_rgb(kind));
    dl->AddRectFilled(ImVec2(a.x + kit_px(2), a.y + kit_px(6)), ImVec2(a.x + kit_px(5), a.y + h - kit_px(6)), kc,
                      kit_px(1.5f));
    if (ID3D11ShaderResourceView *srv = lib_track_icon(title, kind)) {
        dl->AddImageRounded((ImTextureID)srv, ImVec2(ix, iy), ImVec2(ix + is, iy + is), ImVec2(0, 0), ImVec2(1, 1),
                            IM_COL32_WHITE, kit_px(4));
    } else {
        const char *g = KIND_LOOK[kind].icon;
        ImVec2 gs = g_font_icon->CalcTextSizeA(g_font_icon->FontSize, FLT_MAX, 0, g);
        dl->AddText(g_font_icon, g_font_icon->FontSize, ImVec2(floorf(ix + (is - gs.x) / 2), floorf(a.y + (h - gs.y) / 2)),
                    kc, g);
    }
    f32 tx = ix + is + kit_px(10);
    text_clipped(dl, ImVec2(tx, floorf(a.y + (h - ImGui::GetTextLineHeight()) / 2)), a.x + w - kit_px(10) - tx,
                 col32(ticked ? COL_TEXT : COL_DIM), title);
    return clicked;
}

// The clip's name in the header. A double-click on the name edits it there, the same rename as the card's: Enter
// saves, Escape leaves it as it was. The player stays on the clip, at the same place, under its new name. Returns
// whether it is being edited.
static bool lib_player_title(f32 tx, f32 ty, f32 tw)
{
    Library &lib = g_app.library;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImGui::PushFont(g_font_big);
    char shown[300];
    const char *own = lib_own_name(lib.playing);
    if (own != lib.playing.name) str_set(shown, own);
    else lib_shown_name(own, lib.playing.kind == LIB_SESSIONS, shown, sizeof shown);
    bool editing = g_lib_title_edit && lib.rename_key == lib.playing.key;
    if (editing) {
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(kit_px(4), kit_px(1)));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, kit_px(4));
        ImGui::SetCursorScreenPos(ImVec2(tx - kit_px(4), ty - kit_px(1)));
        ImGui::SetNextItemWidth(tw + kit_px(4));
        if (lib.rename_focus) {
            ImGui::SetKeyboardFocusHere();
            lib.rename_focus = false;
        }
        i32 cap = lib.rename_display_name ? (i32)sizeof lib.playing.display_name : (i32)sizeof lib.rename_buf;
        bool enter = ImGui::InputTextWithHint("##player_rename", lib.rename_display_name ? "Add a display name" : "",
                                              lib.rename_buf, cap, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
        bool left = ImGui::IsItemDeactivated(), esc = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        ImGui::PopStyleVar(2);
        if (esc) {
            lib.rename_key = 0;
            g_lib_title_edit = false;
        } else if (enter || left) {
            bool display = lib.rename_display_name;
            if (lib_rename_apply()) {
                lib.rename_key = 0;
                g_lib_title_edit = false;
                if (display) str_set(lib.playing.display_name, lib.rename_buf);
            } else {
                lib.rename_focus = true;
                g_lib_title_edit = true; // a refused rename keeps the title open for another try
                lib.rename_key = lib.playing.key;
            }
        }
    } else {
        text_clipped(dl, ImVec2(tx, ty), tw, col32(COL_TEXT), shown);
        f32 nw = ImMin(ImGui::CalcTextSize(shown).x, tw);
        uit_target("player title", ImVec2(tx, ty), ImVec2(tx + nw, ty + g_font_big->FontSize));
        if (ImGui::IsMouseHoveringRect(ImVec2(tx, ty), ImVec2(tx + nw, ty + g_font_big->FontSize)) &&
            ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            dev_click("library", "player rename");
            lib_rename_start(lib.playing);
            g_lib_title_edit = true;
        }
    }
    ImGui::PopFont();
    return editing;
}

// The dim line under the name: game, when and size (or the rename's error), then the tags and the comment, each
// opening its dialog
static void lib_player_line(f32 tx, f32 tw, f32 my, bool editing)
{
    Library &lib = g_app.library;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 fs = g_font_small->FontSize;
    char when[48], size[24], line[200];
    fmt_when(lib.playing.when_us, when, sizeof when);
    fmt_size(lib.playing.size, size, sizeof size);
    bool err = editing && lib.rename_error[0];
    if (err) str_set(line, lib.rename_error);
    else if (lib_name_dated(lib_own_name(lib.playing), lib.playing.kind == LIB_SESSIONS))
        snprintf(line, sizeof line, "%s  -  %s", lib.playing.info.game, size);
    else snprintf(line, sizeof line, "%s  -  %s  -  %s", lib.playing.info.game, when, size);
    ImGui::PushFont(g_font_small);
    // The game's icon before the line, as on the Library's cards: looked up by the game's name, a tile while it
    // comes. No game or a custom one has none.
    const char *game = lib.playing.info.game;
    f32 lx = tx;
    if (!err && game[0] && !game_is_none(game) && !game_is_custom(game)) {
        f32 isz = fs + kit_px(2);
        game_icon_tile(dl, game, ImVec2(tx, my + (fs - isz) / 2), isz, kit_px(3));
        lx += isz + kit_px(6);
    }
    f32 lw = ImMin(ImGui::CalcTextSize(line).x, tx + tw - lx) + (lx - tx);
    text_clipped(dl, ImVec2(lx, my), tx + tw - lx, col32(err ? COL_RED : COL_DIM), line);
    {
        const char *cm = lib_comment(lib.playing.key);
        char one[LIB_COMMENT_MAX + 1];
        i32 k = 0;
        for (const char *s = cm; *s && k < LIB_COMMENT_MAX - 2; s++) {
            if (*s == '\n') { one[k++] = ' '; one[k++] = ' '; }
            else one[k++] = *s;
        }
        one[k] = 0;
        f32 cx = tx + lw + kit_px(18), room = tx + tw - cx;
        // Its tags ("#ace #funny"), when it has any: a click opens Tags
        const char *tg = lib_tags(lib.playing.key);
        if (tg[0] && room > kit_px(40)) {
            char hash[LIB_TAGS_MAX * 2];
            i32 k2 = 0;
            hash[k2++] = '#';
            for (const char *s = tg; *s && k2 < (i32)sizeof hash - 3; s++) {
                if (*s == ',') { hash[k2++] = ' '; hash[k2++] = '#'; }
                else hash[k2++] = *s;
            }
            hash[k2] = 0;
            ImVec2 gs = g_font_icon->CalcTextSizeA(fs, FLT_MAX, 0, ICON_TAG);
            f32 gw = ImMin(gs.x + kit_px(6) + ImGui::CalcTextSize(hash).x, room);
            ImVec2 save = ImGui::GetCursorScreenPos();
            ImGui::SetCursorScreenPos(ImVec2(cx, my));
            bool hit = ImGui::InvisibleButton("##player_tags", ImVec2(ImMax(gw, 1.f), fs));
            bool hot = ImGui::IsItemHovered();
            if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            dl->AddText(g_font_icon, fs, ImVec2(cx, floorf(my + (fs - gs.y) / 2 + kit_px(1))), col32(hot ? COL_TEXT : COL_DIM), ICON_TAG);
            f32 tx2 = cx + gs.x + kit_px(6);
            text_clipped(dl, ImVec2(tx2, my), cx + room - tx2, col32(hot ? COL_ACCENT : COL_TEXT), hash);
            if (hit) lib_tags_open(lib.playing);
            ImGui::SetCursorScreenPos(save);
            cx += gw + kit_px(18);
            room = tx + tw - cx;
        }
        if (room > kit_px(40)) {
            const char *shown_c = one[0] ? one : "Add a comment";
            ImVec2 gs = g_font_icon->CalcTextSizeA(fs, FLT_MAX, 0, ICON_COMMENT);
            f32 cw = ImMin(gs.x + kit_px(6) + ImGui::CalcTextSize(shown_c).x, room);
            ImVec2 save = ImGui::GetCursorScreenPos();
            ImGui::SetCursorScreenPos(ImVec2(cx, my));
            bool hit = ImGui::InvisibleButton("##player_comment", ImVec2(ImMax(cw, 1.f), fs));
            bool hot = ImGui::IsItemHovered();
            if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            dl->AddText(g_font_icon, fs, ImVec2(cx, floorf(my + (fs - gs.y) / 2 + kit_px(1))), col32(hot ? COL_TEXT : COL_DIM),
                        ICON_COMMENT);
            f32 tx2 = cx + gs.x + kit_px(6);
            text_clipped(dl, ImVec2(tx2, my), cx + room - tx2,
                         col32(one[0] ? (hot ? COL_ACCENT : COL_TEXT) : (hot ? COL_DIM : COL_FAINT)), shown_c);
            if (hit) lib_comment_open(lib.playing);
            ImGui::SetCursorScreenPos(save);
        }
    }
    ImGui::PopFont();
    lib_comment_dialog();
    lib_tags_dialog();
}

// The header's icons on the right: Share and its menu, Edit and Show in folder. Returns whether Edit was clicked.
static bool lib_player_actions(ImVec2 h0, f32 full_w, f32 fh, f32 head_h, f32 acts_w, f32 gap)
{
    Library &lib = g_app.library;
    ImGui::SetCursorScreenPos(ImVec2(h0.x + full_w - acts_w, h0.y + (head_h - fh) / 2));
    // Share, the cards' button (lib_card_share): its right-click opens the Share menu (lib_share_menu) under it
    // (kit_menu_under). A session's place stays empty.
    ImVec2 share_at = ImGui::GetCursorScreenPos();
    if (lib_shares(lib.playing)) {
        bool menu = lib_card_share(lib.playing, share_at, ImVec2(share_at.x + fh, share_at.y + fh));
        if (menu || (g_lib_share_ask && !lib_share_refused(lib.playing))) ImGui::OpenPopup("share_menu");
        ImGui::SetCursorScreenPos(share_at);
    }
    ImGui::Dummy(ImVec2(fh, fh));
    g_lib_share_ask = false;
    ImGui::SameLine(0, gap);
    kit_next_tip("Edit");
    bool edit = kit_icon_button(ICON_EDIT, "##edit", KIT_GHOST);
    ImGui::SameLine(0, gap);
    kit_next_tip("Show in folder");
    if (kit_icon_button(ICON_FOLDER, "##folder", KIT_GHOST)) show_in_folder(lib_playable_path(lib.playing).s);
    kit_menu_under(share_at, ImVec2(share_at.x + fh, share_at.y + fh), "share_menu");
    lib_share_menu("share_menu", lib.playing);
    return edit;
}

// The player's previous and next arrows: shown while the mouse moves over the picture, faded out once it has been
// still this long (s), over LIB_NAV_FADE_S
static const f64 LIB_NAV_IDLE_S = 2, LIB_NAV_FADE_S = 0.3;
static i64 g_lib_nav_moved_us; // now_us() when the mouse last moved over the picture

// The arrows' opacity this frame, 0 to 1; asks for the frames the fade needs. `over`: the mouse is over the picture.
static f32 lib_nav_alpha(bool over)
{
    i64 now = now_us();
    ImVec2 d = ImGui::GetIO().MouseDelta;
    if (over && (d.x != 0 || d.y != 0)) g_lib_nav_moved_us = now;
    if (!g_lib_nav_moved_us) return 0;
    f64 still = (now - g_lib_nav_moved_us) / 1e6;
    if (still < LIB_NAV_IDLE_S) { // the next frame comes when the fade starts
        i64 due = g_lib_nav_moved_us + (i64)(LIB_NAV_IDLE_S * 1e6);
        if (!g_app.ui.frame_due || due < g_app.ui.frame_due) g_app.ui.frame_due = due;
        return 1;
    }
    if (still >= LIB_NAV_IDLE_S + LIB_NAV_FADE_S) return 0;
    ui_wake(2);
    return (f32)(1 - (still - LIB_NAV_IDLE_S) / LIB_NAV_FADE_S);
}

// The seek bar's hover picture: the moment under the mouse (`t`), small, over the bar's `bar` top edge at that
// point and inside the bar's ends (x0 to x0 + w), with its time on it.
static void lib_seek_preview(Player &p, f64 t, f32 x0, f32 w, f32 bar)
{
    if (t < 0 || !(p.duration > 0)) return;
    f64 shown_at = 0;
    ID3D11ShaderResourceView *pic = player_hover_picture(&p, t, &shown_at);
    f32 aspect = p.width && p.height ? (f32)p.width / (f32)p.height : 16.f / 9.f;
    f32 tw = kit_px(192), th = floorf(tw / aspect);
    if (th > kit_px(192)) th = kit_px(192), tw = floorf(th * aspect);
    f32 x = floorf(x0 + (f32)(t / p.duration) * w - tw / 2);
    x = x < x0 ? x0 : x > x0 + w - tw ? x0 + w - tw : x;
    ImVec2 ta(x, floorf(bar - kit_px(6) - th)), tz(x + tw, ta.y + th);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    f32 round = kit_px(6);
    dl->AddRectFilled(ta, tz, IM_COL32(0, 0, 0, 255), round);
    if (pic) dl->AddImageRounded((ImTextureID)(intptr_t)pic, ta, tz, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, round);
    dl->AddRect(ta, tz, col32(COL_HOVER), round);
    char tm[32];
    fmt_time(t, tm, sizeof tm);
    badge(dl, ImVec2(ta.x + kit_px(6), tz.y - kit_px(6)), false, true, tm);
    g_uit_seen.hover = true;
    g_uit_seen.hover_t = t;
    g_uit_seen.hover_at = pic ? shown_at : -1;
    uit_target("seek preview", ta, tz);
}

// Play and pause act before the player's picture is fetched (lib_player_toggle_early), so Play's first picture is in
// the frame of the click: the picture's button and Play's as drawn last frame, and whether that ran this frame
static ImGuiID g_lib_toggle_id[2];
static ImRect  g_lib_toggle_rect[2];
static bool    g_lib_toggled_early;

static void lib_toggle_target(i32 i)
{
    g_lib_toggle_id[i] = ImGui::GetItemID();
    g_lib_toggle_rect[i] = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
}

// A click on the picture (not a pan) or on Play let go this frame over where it was drawn, or Space: plays or pauses
static bool lib_player_toggle_early()
{
    ImGuiIO &io = ImGui::GetIO();
    if (!io.WantTextInput && !ImGui::IsPopupOpen((const char *)0, ImGuiPopupFlags_AnyPopupId) &&
        ImGui::IsKeyPressed(ImGuiKey_Space, false))
        return true;
    if (!ImGui::IsMouseReleased(ImGuiMouseButton_Left)) return false;
    ImGuiID active = ImGui::GetActiveID();
    for (i32 i = 0; i < 2; i++)
        if (active && active == g_lib_toggle_id[i] && !kit_closed_here(active) &&
            g_lib_toggle_rect[i].Contains(io.MousePos) && !(i == 0 && g_lib_view_pan))
            return true;
    return false;
}

// The picture in `area` at `pos`, as big as fits, on black. A click plays or pauses; the wheel zooms round the
// mouse, and a drag pans what's zoomed; a right-click has Copy frame.
static void lib_player_picture(ImVec2 pos, ImVec2 area)
{
    Library &lib = g_app.library;
    Player &p = lib.player;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, ImVec2(pos.x + area.x, pos.y + area.y), IM_COL32(0, 0, 0, 255), kit_px(10));
    ImVec2 a, b;
    player_fit(p, pos, area, &a, &b);
    ImGuiIO &vio = ImGui::GetIO();
    if (g_lib_view_gen != p.gen) {
        lib_view_reset();
        lib_view_snap();
        g_lib_view_gen = p.gen;
    }
    f32 pw = b.x - a.x, ph = b.y - a.y;
    // Previous and next: a tall strip down each side of the area, before the picture's own button so it takes the
    // clicks there; the middle plays and pauses. Only where there is one to go to, and not while zoomed in (the
    // whole picture is the zoom's). Their arrows sit near the area's left and right edges.
    bool zoomed = g_lib_view_z > 1 || g_lib_shown_z > 1;
    i32 to_clip[2] = {zoomed ? -1 : lib_playing_next(-1), zoomed ? -1 : lib_playing_next(1)};
    f32 nav_r = kit_px(22), nav_in = kit_px(16) + nav_r; // an arrow's radius, and its middle in from the edge
    f32 strip_w = fmaxf(floorf(area.x * 0.15f), nav_in + nav_r + kit_px(8));
    i32 side_hot = -1, side_click = -1;
    bool side_held = false;
    for (i32 side = 0; side < 2; side++) {
        if (to_clip[side] < 0) continue;
        ImGui::SetCursorScreenPos(ImVec2(side ? pos.x + area.x - strip_w : pos.x, pos.y));
        ImGui::InvisibleButton(side ? "##nextside" : "##prevside", ImVec2(strip_w, area.y));
        uit_item(side ? "##nextside" : "##prevside");
        if (ImGui::IsItemHovered()) side_hot = side;
        if (ImGui::IsItemActive()) side_held = true;
        if (ImGui::IsItemDeactivated() && !g_lib_view_pan && ImGui::IsItemHovered()) side_click = side;
        if (ImGui::IsItemDeactivated()) g_lib_view_pan = false;
        kit_tip(side ? "Next clip" : "Previous clip", side ? "Page Down" : "Page Up");
    }
    ImGui::SetCursorScreenPos(pos);
    ImGui::InvisibleButton("video", area);
    uit_item("video");
    lib_toggle_target(0);
    bool over_pic = ImGui::IsItemHovered() || side_hot >= 0;
    bool active = ImGui::IsItemActive() || side_held;
    if (over_pic && vio.MouseWheel != 0 && pw > 0 && ph > 0) {
        f32 hs = 0.5f / g_lib_view_z;
        f32 mx = ImClamp((vio.MousePos.x - a.x) / pw, 0.f, 1.f), vy = ImClamp((vio.MousePos.y - a.y) / ph, 0.f, 1.f);
        f32 fx = g_lib_view_cx - hs + mx * 2 * hs, fy = g_lib_view_cy - hs + vy * 2 * hs; // stays under the mouse
        g_lib_view_z *= powf(1.25f, vio.MouseWheel);
        lib_view_clamp();
        hs = 0.5f / g_lib_view_z;
        g_lib_view_cx = fx + hs - mx * 2 * hs;
        g_lib_view_cy = fy + hs - vy * 2 * hs;
        lib_view_clamp();
    }
    if (active && ImGui::IsMouseDragging(ImGuiMouseButton_Left, kit_px(4))) {
        if (!g_lib_view_pan) { // a pan takes the zoom from where it's drawn and moves it 1:1
            g_lib_view_z = g_lib_shown_z;
            g_lib_view_cx = g_lib_shown_cx;
            g_lib_view_cy = g_lib_shown_cy;
        }
        g_lib_view_pan = true;
        if (g_lib_view_z > 1 && pw > 0 && ph > 0) {
            f32 hs = 0.5f / g_lib_view_z;
            g_lib_view_cx -= vio.MouseDelta.x / pw * 2 * hs;
            g_lib_view_cy -= vio.MouseDelta.y / ph * 2 * hs;
            lib_view_clamp();
            lib_view_snap();
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
        }
    }
    if (ImGui::IsItemDeactivated()) {
        if (!g_lib_view_pan && over_pic && !g_lib_toggled_early) player_toggle(&p);
        g_lib_view_pan = false;
    }
    lib_view_ease(pw, ph);
    f32 vhs = 0.5f / g_lib_shown_z;
    ImVec2 uv0(g_lib_shown_cx - vhs, g_lib_shown_cy - vhs), uv1(g_lib_shown_cx + vhs, g_lib_shown_cy + vhs);
    player_draw(p, a, b, uv0, uv1);
    // The arrows: modest, faint, clearer over their strip, half way down near the area's edges. They show while
    // the mouse moves over the player and fade out once it has been still for LIB_NAV_IDLE_S.
    f32 nav_a = lib_nav_alpha(over_pic);
    for (i32 side = 0; side < 2; side++) {
        if (to_clip[side] < 0) continue;
        f32 cx = side ? pos.x + area.x - nav_in : pos.x + nav_in, cy = pos.y + area.y / 2;
        bool hot = side_hot == side;
        uit_target(side ? "next arrow" : "prev arrow", ImVec2(cx - nav_r, cy - nav_r), ImVec2(cx + nav_r, cy + nav_r));
        if (nav_a <= 0) continue;
        dl->AddCircleFilled(ImVec2(cx, cy), nav_r, IM_COL32(0, 0, 0, (int)((hot ? 150 : 70) * nav_a)));
        kit_icon_at(dl, ImVec2(cx, cy), IM_COL32(255, 255, 255, (int)((hot ? 235 : 90) * nav_a)),
                    side ? ICON_RIGHT : ICON_LEFT);
    }
    uit_target("picture area", pos, ImVec2(pos.x + area.x, pos.y + area.y));
    g_uit_seen.nav_alpha = to_clip[0] >= 0 || to_clip[1] >= 0 ? nav_a : 0;
    g_uit_seen.zoomed = zoomed;
    if (side_click >= 0) lib_play_next(side_click ? 1 : -1);
    if (g_lib_frame_ask && p.frame_ready) {
        g_lib_frame_ask = false;
        g_lib_view_z = 2;
        player_pause(&p);
        ImGui::OpenPopup("frame_menu");
    } else if (over_pic && ImGui::IsMouseClicked(ImGuiMouseButton_Right) && p.frame_ready) ImGui::OpenPopup("frame_menu");
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("frame_menu")) {
        if (kit_menu_item(ICON_COPY, "Copy frame")) {
            if (player_copy_frame(p)) lib_note(false, "Frame copied, ready to paste");
            else lib_note(true, "The clipboard was busy: copy it again");
        }
        if (g_lib_view_z > 1 && kit_menu_item(ICON_ZOOM_OUT, "Reset zoom")) lib_view_reset();
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
}

// The controls' left end: back, play, forward, the speed and the time. Returns whether the speed
// chip was clicked.
static bool lib_player_controls(ImVec2 r0, f32 fh)
{
    Library &lib = g_app.library;
    Player &p = lib.player;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 pad = 0, y = r0.y;
    ImGui::SetCursorScreenPos(ImVec2(r0.x + pad, y));
    kit_next_tip("Back 10 s\nBack 5 s", "Shift+Left\nLeft");
    if (kit_icon_button(ICON_BACK10, "##back10", KIT_GHOST)) player_seek(&p, p.pos - 10);
    ImGui::SameLine(0, kit_px(2));
    bool play_hit = kit_icon_button(p.paused ? ICON_PLAY : ICON_PAUSE, "##play", KIT_GHOST);
    lib_toggle_target(1);
    if (play_hit && !g_lib_toggled_early) player_toggle(&p);
    kit_tip(p.paused ? "Play\nStep a frame" : "Pause\nStep a frame", "Space\n, or .");
    ImGui::SameLine(0, kit_px(2));
    kit_next_tip("Forward 30 s\nForward 5 s", "Shift+Right\nRight");
    if (kit_icon_button(ICON_FWD30, "##fwd30", KIT_GHOST)) player_seek(&p, p.pos + 30);
    // Speed: one chip that steps through the speeds.
    f32 rate = p.rate > 0 ? p.rate : 1;
    char rl[16];
    snprintf(rl, sizeof rl, "%gx##rate", rate);
    ImGui::SameLine(0, kit_px(2));
    bool step_rate = kit_button(rl, KIT_GHOST, ImVec2(kit_px(46), 0));
    kit_tip("Speed", "Shift+. or Shift+,");
    char t1[32], t2[32], tm[80];
    fmt_time(p.pos, t1, sizeof t1);
    fmt_time(p.duration > 0 ? p.duration : lib.playing.info.duration, t2, sizeof t2);
    snprintf(tm, sizeof tm, "%s / %s", t1, t2);
    f32 time_x = r0.x + pad + 3 * fh + kit_px(46) + 3 * kit_px(2) + kit_px(10);
    ImVec2 ts = ImGui::CalcTextSize(tm);
    dl->AddText(ImVec2(time_x, floorf(y + (fh - ts.y) / 2)), col32(COL_DIM), tm);
    return step_rate;
}

// The controls' right end: which tracks are heard, and the volume, applied to the engines when they change
static void lib_player_sound(f32 x0, f32 y, f32 full_w, f32 fh)
{
    Library &lib = g_app.library;
    Player &p = lib.player;
    const MediaInfo &mi = lib.playing.info;
    // the library's tracks: a stream it leaves out (a Discord clip's copy of its mix) isn't offered or played
    i32 tracks = p.audio_count && (!mi.track_count || p.audio_count < mi.track_count) ? p.audio_count : mi.track_count;
    bool has_mix = edit_has_mix(mi) && tracks >= 2;
    i32 first_real = has_mix ? 1 : 0, real = tracks - first_real;
    f32 vol_w = kit_px(96), sound_w = real > 1 ? kit_px(180) : 0;
    f32 right_w = sound_w + (sound_w > 0 ? kit_px(12) : 0) + fh + vol_w;
    f32 x = x0 + full_w - right_w;
    bool tracks_changed = false;
    // A raw mic is in no Mix: listed, off until it's ticked
    u32 off = 0;
    for (i32 t = first_real; t < tracks && t < MEDIA_MAX_TRACKS; t++)
        if (has_mix && media_kind(mi, t) == 'r') off |= 1u << t;
    if (real > 1) { // which of the file's tracks are heard: as it opens (all but a raw mic) is its Mix
        ImGui::SetCursorScreenPos(ImVec2(x, y));
        u32 all = 0;
        i32 on = 0, one = -1;
        for (i32 t = first_real; t < tracks && t < MEDIA_MAX_TRACKS; t++) all |= 1u << t;
        u32 shown = p.sound_mask ? p.sound_mask : all & ~off;
        for (i32 t = first_real; t < tracks && t < MEDIA_MAX_TRACKS; t++)
            if (shown >> t & 1) {
                on++;
                one = t;
            }
        char cur[64];
        if (!p.sound_mask || on >= real) snprintf(cur, sizeof cur, "All tracks");
        else if (on > 1) snprintf(cur, sizeof cur, "%d tracks", on);
        else if (one >= 0 && one < mi.track_count) snprintf(cur, sizeof cur, "%s", mi.tracks[one]);
        else snprintf(cur, sizeof cur, "Track %d", one + 1);
        if (lib_pill("##sound", cur, sound_w, p.sound_mask && on < real) || g_lib_sound_show) ImGui::OpenPopup("sound");
        g_lib_sound_show = false;
        ImGui::SetNextWindowPos(ImVec2(x + sound_w, y - kit_px(6)), 0, ImVec2(1, 1)); // above it, right-aligned
        kit_popup_style_push(8);
        bool sound_open = ImGui::BeginPopup("sound");
        kit_popup_style_pop();
        if (sound_open) {
            for (i32 t = first_real; t < tracks && t < MEDIA_MAX_TRACKS; t++) {
                char name[48];
                if (t < mi.track_count) snprintf(name, sizeof name, "%s", mi.tracks[t]);
                else snprintf(name, sizeof name, "Track %d", t + 1);
                u32 m = p.sound_mask ? p.sound_mask : all & ~off;
                if (!lib_track_row(t, name, ed_track_kind(mi, t), m >> t & 1, kit_px(240))) continue;
                m ^= 1u << t;
                if (m & all) { // at least one stays on
                    p.sound_mask = (m & all) == (all & ~off) ? 0 : m & all;
                    tracks_changed = true;
                }
            }
            ImGui::EndPopup();
        }
        x += sound_w + kit_px(12);
    }
    ImGui::SetCursorScreenPos(ImVec2(x, y));
    // The playback volume every player shares (play_volume_control): changed on the Timeline, heard here at once
    play_volume_control("lib", vol_w, fh);
    bool vol_changed = g_lib_volume_heard != play_volume();
    if (p.loaded && (tracks_changed || vol_changed || g_lib_sound_gen != p.gen || g_lib_volume_gen != p.gen)) {
        // The Mix, or the tracks picked, each at the volume
        i32 list[MEDIA_MAX_TRACKS];
        i32 n = lib_sound_plan(has_mix, tracks, p.sound_mask, off, list);
        if (n <= 0) list[0] = 0, n = 1;
        f32 v = play_volume(), g[MEDIA_MAX_TRACKS] = {};
        g_lib_volume_heard = v;
        for (i32 i = 0; i < n; i++) g[list[i]] = v;
        for (i32 t = 0; t < p.audio_count; t++) player_gain(&p, t, g[t]);
        g_lib_sound_gen = g_lib_volume_gen = p.gen;
    }
}

// The player's keys, and the speed chip's click. Returns whether Escape asked to close it.
static bool lib_player_keys(bool step_rate)
{
    Library &lib = g_app.library;
    Player &p = lib.player;
    static const f32 rates[] = {0.5f, 1, 1.5f, 2};
    f32 rate = p.rate > 0 ? p.rate : 1;
    bool close = false;
    bool keys = !ImGui::GetIO().WantTextInput && !ImGui::IsPopupOpen((const char *)0, ImGuiPopupFlags_AnyPopupId);
    i32 ri = 0;
    while (ri < 3 && rates[ri] != rate) ri++;
    i32 to = step_rate ? (ri + 1) % 4 : ri; // the chip goes round
    bool shift = ImGui::GetIO().KeyShift;
    if (keys && shift && ImGui::IsKeyPressed(ImGuiKey_Period, false) && ri < 3) to = ri + 1;
    if (keys && shift && ImGui::IsKeyPressed(ImGuiKey_Comma, false) && ri > 0) to = ri - 1;
    if (to != ri) player_set_rate(&p, rates[to]);
    // Comma and period pause and step a frame; held, they keep stepping.
    for (i32 dir = -1; dir <= 1 && keys && !shift; dir += 2)
        if (ImGui::IsKeyPressed(dir < 0 ? ImGuiKey_Comma : ImGuiKey_Period)) player_step(&p, dir, lib.playing.info.fps);

    if (!ImGui::GetIO().WantTextInput && !ImGui::IsPopupOpen((const char *)0, ImGuiPopupFlags_AnyPopupId)) {
        if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) player_seek(&p, p.pos - (ImGui::GetIO().KeyShift ? 10 : 5));
        if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) player_seek(&p, p.pos + (ImGui::GetIO().KeyShift ? 30 : 5));
        if (ImGui::IsKeyPressed(ImGuiKey_PageUp, false)) lib_play_next(-1);
        if (ImGui::IsKeyPressed(ImGuiKey_PageDown, false)) lib_play_next(1);
        if (ImGui::IsKeyPressed(ImGuiKey_M, false)) play_mute_toggle(); // applied next frame
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) close = true;
    }
    return close;
}

static void lib_player_view()
{
    Library &lib = g_app.library;
    Player &p = lib.player;
    g_lib_toggled_early = lib_player_toggle_early();
    if (g_lib_toggled_early) player_toggle(&p);
    player_update(&p);
    f32 fh = ImGui::GetFrameHeight(), full_w = ImGui::GetContentRegionAvail().x;

    // Header, one block: back, the name over a dim line (game, when, size, then its comment on one line or a faint
    // "Add a comment"; a click opens it whole), and the actions as icons on the right.
    ImVec2 h0 = ImGui::GetCursorScreenPos();
    f32 fs = g_font_small->FontSize, text_h = g_font_big->FontSize + kit_px(3) + fs;
    f32 head_h = fmaxf(fh, text_h), gap = kit_px(2), acts_w = 3 * fh + 2 * gap;
    ImGui::SetCursorScreenPos(ImVec2(h0.x, h0.y + (head_h - fh) / 2));
    bool close = kit_icon_button(ICON_BACK, "##back", KIT_GHOST);
    kit_tip("Back to the library", "Esc");
    f32 tx = h0.x + fh + kit_px(12), tw = h0.x + full_w - acts_w - kit_px(24) - tx;
    f32 ty = h0.y + (head_h - text_h) / 2, my = ty + g_font_big->FontSize + kit_px(3);
    bool editing = lib_player_title(tx, ty, tw);
    lib_player_line(tx, tw, my, editing);
    if (lib_player_actions(h0, full_w, fh, head_h, acts_w, gap)) {
        LibItem it = lib.playing;
        library_close_player();
        editor_open(it);
        return;
    }

    // The picture, as big as fits, on black.
    // Under it the controls, then the seek bar along the bottom as wide as the picture's area; fixed heights.
    ImGui::SetCursorScreenPos(ImVec2(h0.x, h0.y + head_h + kit_px(10)));
    f32 ctl_gap = kit_px(10), seek_gap = kit_px(6), seek_h = kit_px(20);
    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImVec2 area(full_w, ImGui::GetContentRegionAvail().y - ctl_gap - fh - seek_gap - seek_h);
    if (area.y < 1) area.y = 1;
    lib_player_picture(pos, area);

    // The controls: back, play, forward, the speed and the time on the left; the sound and the volume on the right.
    // Fixed widths, lined up with the picture's area.
    ImVec2 r0(pos.x, pos.y + area.y + ctl_gap);
    f32 y = r0.y;
    bool step_rate = lib_player_controls(r0, fh);
    // The seek bar, edge to edge under the controls, with the moment under the mouse over it; a click jumps there
    ImGui::SetCursorScreenPos(ImVec2(pos.x, y + fh + seek_gap));
    f64 hover_t = -1;
    scrub_bar("##seek", &p, full_w, seek_h, 0, &hover_t);
    uit_item("##seek");
    lib_seek_preview(p, hover_t, pos.x, full_w, y + fh + seek_gap);
    lib_player_sound(r0.x, y, full_w, fh);
    if (lib_player_keys(step_rate)) close = true;
    if (close) library_close_player();
}

static void lib_set_view(LibView v)
{
    Library &lib = g_app.library;
    if (lib.view == v) return;
    g_lib_switch_us = now_us();
    g_lib_first_us = 0;
    lib.view = v;
    lib.game[0] = 0;
    lib.folder[0] = 0;
    lib.folder_renaming = 0;
    lib.scroll = lib.scroll_to = 0;
    lib_refilter();
}

// The library's item with this key, -1 for none.
static i32 lib_item_index(u64 key)
{
    const Library &lib = g_app.library;
    for (i32 i = 0; key && i < lib.item_count; i++)
        if (lib.items[i].key == key) return i;
    return -1;
}

static bool library_play_key(u64 key)
{
    i32 i = lib_item_index(key);
    if (i < 0) return false;
    ui_show(SCREEN_LIBRARY);
    library_play(g_app.library.items[i]);
    return true;
}

// The card is waited for by lib_grid, which scrolls it into the middle and selects it alone.
static u64 g_lib_reveal;

static bool library_reveal(u64 key)
{
    Library &lib = g_app.library;
    i32 i = lib_item_index(key);
    if (i < 0) return false;
    library_close_player();
    lib_set_view(lib.items[i].kind);
    bool shown = false;
    for (i32 s = 0; s < lib.shown_count && !shown; s++) shown = lib.shown[s] == i;
    if (!shown) { // what hides it goes: the game or folder picked, the date range, the search, where it's from
        lib.game[0] = 0;
        lib.folder[0] = 0;
        lib.range = RANGE_ALL;
        lib.search[0] = 0;
        g_lib_from = LIB_FROM_ALL;
        lib_refilter();
    }
    g_lib_reveal = key;
    ui_show(SCREEN_LIBRARY);
    return true;
}

// A local day number (local_day's) for a date.
static i64 day_number(i32 y, i32 m, i32 d)
{
    SYSTEMTIME t = {};
    t.wYear = (WORD)y;
    t.wMonth = (WORD)m;
    t.wDay = (WORD)d;
    FILETIME ft;
    SystemTimeToFileTime(&t, &ft);
    return (i64)((((u64)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 864000000000ull);
}

// "3 Nov", from a day number.
static void fmt_day_short(i64 day, char *out, i32 cap)
{
    u64 v = (u64)day * 864000000000ull;
    FILETIME ft = {(DWORD)v, (DWORD)(v >> 32)};
    SYSTEMTIME t;
    FileTimeToSystemTime(&ft, &t);
    snprintf(out, cap, "%d %.3s", t.wDay, month_name(t.wMonth));
}

// Custom range: a month calendar. The first click picks the first day, the second the last.
static void lib_calendar()
{
    Library &lib = g_app.library;
    kit_popup_style_push(14);
    bool open = ImGui::BeginPopup("calendar");
    kit_popup_style_pop();
    if (!open) return;
    SYSTEMTIME now;
    i64 today = local_day(now_us(), &now);
    if (lib.cal_month <= 0) lib.cal_month = now.wYear * 12 + now.wMonth - 1;
    i32 y = lib.cal_month / 12, m = lib.cal_month % 12 + 1;
    f32 cell = kit_px(36), w = 7 * cell, fh = ImGui::GetFrameHeight();

    // <  November 2026  >
    ImVec2 a = ImGui::GetCursorScreenPos();
    kit_next_tip("Previous month");
    if (kit_icon_button(ICON_LEFT, "##prevm")) lib.cal_month--;
    char title[32];
    snprintf(title, sizeof title, "%s %d", month_name(m), y);
    ImGui::PushFont(g_font_bold);
    ImVec2 ts = ImGui::CalcTextSize(title);
    ImGui::GetWindowDrawList()->AddText(ImVec2(floorf(a.x + (w - ts.x) / 2), floorf(a.y + (fh - ts.y) / 2)), col32(COL_TEXT), title);
    ImGui::PopFont();
    ImGui::SetCursorScreenPos(ImVec2(a.x + w - fh, a.y));
    kit_next_tip("Next month");
    if (kit_icon_button(ICON_RIGHT, "##nextm")) lib.cal_month++;

    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 y0 = a.y + fh + kit_px(8);
    static const char *wd[] = {"Mo", "Tu", "We", "Th", "Fr", "Sa", "Su"};
    ImGui::PushFont(g_font_small);
    for (i32 c = 0; c < 7; c++) {
        ImVec2 ws = ImGui::CalcTextSize(wd[c]);
        dl->AddText(ImVec2(floorf(a.x + c * cell + (cell - ws.x) / 2), y0), col32(COL_FAINT), wd[c]);
    }
    ImGui::PopFont();
    y0 += g_font_small->FontSize + kit_px(6);
    i64 first = day_number(y, m, 1);
    i32 ny = m == 12 ? y + 1 : y, nm = m == 12 ? 1 : m + 1;
    i32 days = (i32)(day_number(ny, nm, 1) - first), lead = (i32)(first % 7);
    for (i32 k = 0; k < 42; k++) { // always six weeks, so the popup keeps its size
        i32 d = k - lead + 1;
        ImVec2 p(a.x + (k % 7) * cell, y0 + (k / 7) * cell);
        if (d < 1 || d > days) continue;
        i64 day = first + d - 1;
        ImGui::SetCursorScreenPos(p);
        ImGui::PushID(k);
        bool clicked = ImGui::InvisibleButton("##d", ImVec2(cell, cell));
        bool hot = ImGui::IsItemHovered();
        ImGui::PopID();
        bool set = lib.range == RANGE_CUSTOM || lib.cal_picking;
        bool end = set && (day == lib.range_from || (!lib.cal_picking && day == lib.range_to));
        bool inside = set && !lib.cal_picking && day > lib.range_from && day < lib.range_to;
        ImVec2 c(p.x + cell / 2, p.y + cell / 2);
        if (inside) dl->AddRectFilled(ImVec2(p.x, p.y + kit_px(3)), ImVec2(p.x + cell, p.y + cell - kit_px(3)), col32(COL_ACCENT_SOFT));
        if (end) dl->AddCircleFilled(c, cell / 2 - kit_px(3), col32(COL_ACCENT));
        else if (hot) dl->AddCircleFilled(c, cell / 2 - kit_px(3), col32(COL_HOVER));
        if (day == today && !end) dl->AddCircle(c, cell / 2 - kit_px(3), col32(COL_DIM), 0, kit_px(1));
        char n[4];
        snprintf(n, sizeof n, "%d", d);
        ImVec2 ns = ImGui::CalcTextSize(n);
        dl->AddText(ImVec2(floorf(c.x - ns.x / 2), floorf(c.y - ns.y / 2)), col32(end ? 0xffffff : day > today ? COL_FAINT : COL_TEXT), n);
        if (clicked) {
            if (!lib.cal_picking) {
                lib.range_from = lib.range_to = day;
                lib.cal_picking = true;
            } else {
                if (day < lib.range_from) {
                    lib.range_to = lib.range_from;
                    lib.range_from = day;
                } else lib.range_to = day;
                lib.cal_picking = false;
                lib.range = RANGE_CUSTOM;
                lib.scroll = lib.scroll_to = 0;
                lib_refilter();
                ImGui::CloseCurrentPopup();
            }
        }
    }
    ImGui::SetCursorScreenPos(ImVec2(a.x, y0 + 6 * cell + kit_px(4)));
    ImGui::PushFont(g_font_small);
    kit_dim("%s", lib.cal_picking ? "Now pick the last day" : "Pick the first day");
    ImGui::PopFont();
    ImGui::EndPopup();
}

// ---------------------------------------------------------------------------------------------------------------
// Unsaved sessions: a row of tiles at the top of Sessions that slides sideways when there are more than fit.

static ID3D11ShaderResourceView *timeline_keyframe(i64 t, bool ask, const Path &dir); // timeline.cpp
static const BufferIdx *tl_index_of(const Path &dir);                                // timeline.cpp

static i32 tl_seg_at(const BufferIdx &b, i64 t);    // timeline.cpp
static i32 tl_seg_after(const BufferIdx &b, i64 t); // timeline.cpp

// Each unsaved session's poster: the first frame of the buffer segment at its middle. The library's workers read it
// once into Thumbnails\posters (lib_poster_read), named by the segment's start, so after a relaunch it comes
// from the file without the buffer's index or ffmpeg. The textures of the ones shown lately are kept here. While
// Clips is shown, the first ones are read ahead, so Sessions has them at once. A poster goes, its file too, once no
// unsaved session shows it: its session saved, or its footage pruned from the buffer.
struct UnsavedPoster {
    u64                       key; // its segment's start; 0 = a free slot
    ID3D11ShaderResourceView *srv;
    bool                      pending, failed;
    u32                       used;
};
static UnsavedPoster g_posters[64];
static u32           g_poster_clock;
static u64           g_poster_disk[1024]; // the keys of the files there, sorted
static i32           g_poster_disk_n = -1; // -1 = not listed yet
static u64           g_poster_swept;       // GetTickCount64 of the last sweep


static void lib_poster_disk_list()
{
    if (g_poster_disk_n >= 0) return;
    g_poster_disk_n = 0;
    Path pattern = path_join(path_join(lib_cache_dir(), L"posters"), L"p-*.jpg");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern.s, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        u64 key = 0;
        if (swscanf(fd.cFileName, L"p-%16llx.jpg", &key) == 1 && key && g_poster_disk_n < COUNT(g_poster_disk))
            g_poster_disk[g_poster_disk_n++] = key;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    qsort(g_poster_disk, g_poster_disk_n, sizeof g_poster_disk[0], lib_u64_cmp);
}

static bool lib_poster_on_disk(u64 key)
{
    lib_poster_disk_list();
    return bsearch(&key, g_poster_disk, g_poster_disk_n, sizeof key, lib_u64_cmp) != 0;
}

// The cache was cleared or moved (cache.cpp): the posters are listed again, and the thumbnails made again as
// they're shown.
static void library_cache_cleared()
{
    g_poster_disk_n = -1;
    library_rescan();
}

static void lib_poster_disk_add(u64 key)
{
    if (lib_poster_on_disk(key) || g_poster_disk_n == COUNT(g_poster_disk)) return;
    i32 i = g_poster_disk_n++;
    while (i > 0 && g_poster_disk[i - 1] > key) {
        g_poster_disk[i] = g_poster_disk[i - 1];
        i--;
    }
    g_poster_disk[i] = key;
}

// The poster's key for a session: from its folder's index once it's read, else the file nearest before its middle
// (segments are a few seconds long). One that recording was off for in part may have none near its middle: the last
// one before that.
static u64 lib_poster_key(const Session &s)
{
    i64 mid = s.start_us + (s.end_us - s.start_us) / 2;
    if (const BufferIdx *bp = tl_index_of(s.buffer)) {
        const BufferIdx &b = *bp;
        i32 k = tl_seg_at(b, mid);
        if (k < 0) k = tl_seg_after(b, mid);
        return k < b.seg_count ? (u64)b.segs[k].start_us : 0;
    }
    lib_poster_disk_list();
    for (i32 i = g_poster_disk_n - 1; i >= 0; i--) {
        if (g_poster_disk[i] > (u64)mid) continue;
        bool in_session = s.off_us && g_poster_disk[i] >= (u64)s.start_us;
        return in_session || (u64)mid - g_poster_disk[i] < 10000000ull ? g_poster_disk[i] : 0;
    }
    return 0;
}

// A session's poster, null until it's read. It's asked for when it isn't there: `soon` puts it first in the queue.
static ID3D11ShaderResourceView *lib_poster(const Session &s, bool soon)
{
    u64 key = lib_poster_key(s);
    if (!key) return 0;
    UnsavedPoster *slot = 0;
    for (UnsavedPoster &p : g_posters) {
        if (p.key == key) {
            p.used = ++g_poster_clock;
            return p.srv;
        }
        if (p.pending) continue;
        if (!slot || (slot->key && (!p.key || p.used < slot->used))) slot = &p;
    }
    if (!slot) return 0;
    LibTask t = {};
    t.kind = LT_POSTER;
    t.key = key;
    if (!lib_poster_on_disk(key)) {
        const BufferIdx *bp = tl_index_of(s.buffer);
        if (!bp) return 0; // which file it's in waits for the index
        const BufferIdx &b = *bp;
        i32 k = tl_seg_at(b, (i64)key);
        if (k < 0) return 0;
        const VideoSeg &seg = b.segs[k];
        wchar_t run[64], name[32];
        utf8_to_wide(b.runs[seg.run].name, run, COUNT(run));
        utf8_to_wide(seg.name, name, COUNT(name));
        t.path = path_join(path_join(path_join(s.buffer, L"video"), run), name);
    }
    gpu_release(slot->srv);
    *slot = {};
    slot->key = key;
    slot->pending = true;
    slot->used = ++g_poster_clock;
    lib_push(t, soon);
    return 0;
}

static void lib_poster_landed(const LibResult &r)
{
    for (UnsavedPoster &p : g_posters) {
        if (p.key != r.key || !p.pending) continue;
        p.pending = false;
        if (!r.failed && g_app.ui.shown) p.srv = gpu_texture(r.pixels, r.w, r.h);
        p.failed = !p.srv;
        if (!g_app.ui.shown) p = {}; // asked again when it's shown
        break;
    }
    if (!r.failed) lib_poster_disk_add(r.key);
}

// Every few seconds: the posters no tile shows go from memory, and those of no unsaved session from disk. Only once
// the sessions and the buffer's index are read, so a poster isn't lost for want of knowing.
static void lib_posters_sweep()
{
    const Sessions &ss = g_app.sessions;
    const Timeline &tl = g_app.timeline;
    if (!ss.loaded || !tl.idx || !tl.loaded || !tl.idx->seg_count) return;
    u64 now = GetTickCount64();
    if (g_poster_swept && now - g_poster_swept < 5000) return;
    g_poster_swept = now;
    static u64 keep[COUNT(ss.rows)], shown[COUNT(ss.rows)];
    i32 kn = 0, sn = 0;
    for (i32 r = 0; r < ss.row_count; r++) {
        const Session *s = session_find(ss.rows[r]);
        if (!s) continue;
        shown[sn++] = lib_poster_key(*s);
        if (s->state != SES_SAVED) keep[kn++] = shown[sn - 1];
    }
    qsort(keep, kn, sizeof keep[0], lib_u64_cmp);
    qsort(shown, sn, sizeof shown[0], lib_u64_cmp);
    for (UnsavedPoster &p : g_posters) {
        if (!p.key || p.pending || bsearch(&p.key, shown, sn, sizeof p.key, lib_u64_cmp)) continue;
        gpu_release(p.srv);
        p = {};
    }
    lib_poster_disk_list();
    Path cache = lib_cache_dir();
    i32 w = 0, gone = 0;
    for (i32 i = 0; i < g_poster_disk_n; i++) {
        u64 key = g_poster_disk[i];
        if (bsearch(&key, keep, kn, sizeof key, lib_u64_cmp)) {
            g_poster_disk[w++] = key;
            continue;
        }
        DeleteFileW(lib_poster_file(cache, key).s);
        gone++;
    }
    g_poster_disk_n = w;
    if (gone) DEV_LOG("library: %d session posters no longer shown went from disk", gone);
}

// While Clips is shown, the posters of the first unsaved sessions are read ahead.
static void lib_posters_ahead()
{
    sessions_unsaved_take();
    lib_posters_sweep();
    const Sessions &ss = g_app.sessions;
    for (i32 r = 0; r < ss.row_count && r < 12; r++) {
        const Session *s = session_find(ss.rows[r]);
        if (s && s->state != SES_SAVED) lib_poster(*s, false);
    }
}
static void timeline_review(i64 from_us, i64 to_us, const char *name, const Path &folder); // timeline.cpp

// An unsaved session, drawn like a clip's card: its picture from the buffer (pointing scrubs through it, a click
// looks at it on the timeline), then its icon, the file name it gets when saved, and its length and times. Save sits
// on the right of the caption and asks for a title first. `ask` lets this one read a frame it hasn't got: the tile
// under the mouse, as it scrubs. Otherwise it shows its poster.
// New sessions: those not seen yet (Session.seen), and those first seen on this visit to the page, which keep
// their dot until the page is left.
static u32 g_unsaved_new[COUNT(((Sessions *)0)->rows)];
static i32 g_unsaved_new_n, g_unsaved_new_frame = -100;
static bool lib_unsaved_new(const Session &s)
{
    if (!s.seen) return true;
    for (i32 i = 0; i < g_unsaved_new_n; i++)
        if (g_unsaved_new[i] == s.id) return true;
    return false;
}

static void lib_unsaved_tile(u32 id, ImVec2 a, f32 w, f32 thumb_h, bool ask)
{
    Sessions &ss = g_app.sessions;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 fh = ImGui::GetFrameHeight(), round = kit_px(4);
    Session *s = session_find(id);
    ImGui::PushID((i32)id);
    ImVec2 t0 = a, t1(a.x + w, a.y + thumb_h);
    dl->AddRectFilled(t0, t1, col32(COL_PANEL), round);
    if (!s) {
        dl->AddText(ImVec2(a.x + kit_px(14), floorf(a.y + (thumb_h - ImGui::GetFontSize()) / 2)), col32(COL_FAINT),
                    "Gone from the buffer");
        ImGui::PopID();
        return;
    }
    bool saved = s->state == SES_SAVED, saving = s->state == SES_SAVING;

    // The picture
    ImGui::SetCursorScreenPos(t0);
    ImGui::InvisibleButton("pic", ImVec2(w, thumb_h));
    bool hover = ImGui::IsItemHovered();
    f32 frac = 0.5f;
    if (hover) {
        frac = (ImGui::GetIO().MousePos.x - t0.x) / w;
        frac = frac < 0 ? 0 : frac > 1 ? 1 : frac;
    }
    i64 len = s->end_us - s->start_us;
    i64 t = s->start_us + (i64)(frac * (f64)len);
    // Scrubbing keeps the last frame it showed until the next one is read; the poster before there's one
    static u32 shown_id;
    static i64 shown_t;
    ID3D11ShaderResourceView *pic = hover ? timeline_keyframe(t, ask, s->buffer) : 0;
    if (pic) {
        shown_id = id;
        shown_t = t;
    } else if (hover && shown_id == id) pic = timeline_keyframe(shown_t, false, s->buffer);
    if (!pic) pic = lib_poster(*s, true);
    if (!pic) g_lib_missing++;
    if (pic) dl->AddImageRounded((ImTextureID)pic, t0, t1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, round);
    else {
        i32 cw = 0, ch = 0;
        ID3D11ShaderResourceView *blur = 0;
        if (game_db_cover(s->name, &cw, &ch, &blur) && blur && cw > 0 && ch > 0) {
            f32 want = w / thumb_h, have = (f32)cw / ch, u = 0, v = 0;
            if (have > want) u = (1 - want / have) / 2;
            else v = (1 - have / want) / 2;
            dl->AddImageRounded((ImTextureID)blur, t0, t1, ImVec2(u, v), ImVec2(1 - u, 1 - v), IM_COL32_WHITE, round);
        }
    }
    if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && !saved) {
        timeline_review(s->start_us, s->end_us, s->name, s->buffer);
        ImGui::PopID();
        return;
    }
    // A right click: Change game, which files it, and what is saved from it, under another game; Share raw file,
    // which saves it first
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right) && !saved && !saving) ImGui::OpenPopup("unsaved_menu");
    bool pick_game = false;
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("unsaved_menu")) {
        if (kit_menu_item(ICON_GAME, "Change game")) pick_game = true;
        if (raw_can_share() && kit_menu_item(ICON_UPLOAD, "Share raw file")) raw_ui_open_session(s->id);
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
    if (pick_game) ImGui::OpenPopup("unsaved_game");
    if (const GamePickRow *r = lib_game_pick("unsaved_game", s->name)) {
        game_pick_filed(*r);
        if (sessions_set_game(s->id, r->name)) lib_message(false, "The session is filed under %s", s->name);
    }
    char text[64], len_s[32];
    fmt_length(session_length(*s), len_s, sizeof len_s);
    f32 in = kit_px(10);
    if (hover) { // where it is: a bar along the bottom edge and the clock time
        f32 bh = kit_px(4), by = t1.y - bh;
        dl->PushClipRect(ImVec2(t0.x, by), t1, true);
        dl->AddRectFilled(t0, t1, IM_COL32(255, 255, 255, 70), round);
        dl->PopClipRect();
        dl->PushClipRect(ImVec2(t0.x, by), ImVec2(t0.x + frac * w, t1.y), true);
        dl->AddRectFilled(t0, t1, col32(COL_ACCENT), round);
        dl->PopClipRect();
        fmt_clock(t, text, sizeof text);
        badge(dl, ImVec2(t1.x - in, by - kit_px(6)), true, true, text);
    } else badge(dl, ImVec2(t1.x - in, t1.y - in), true, true, len_s);
    // What happens to it: time left in the buffer, saving, saved
    if (saved) str_set(text, "Saved");
    else if (s->state == SES_ASKING) str_set(text, "Asking");
    else if (saving) {
        const SaveJobView *v = save_view(s->job);
        if (v && v->state == SAVE_RUNNING) snprintf(text, sizeof text, "Saving %d%%", (int)(v->progress * 100));
        else str_set(text, "Waiting to save");
        f32 p = v ? v->progress : 0;
        dl->PushClipRect(ImVec2(t0.x, t1.y - kit_px(4)), ImVec2(t0.x + p * w, t1.y), true);
        dl->AddRectFilled(t0, t1, col32(COL_ACCENT), round);
        dl->PopClipRect();
    } else session_time_left(*s, text, sizeof text);
    badge(dl, ImVec2(t0.x + in, t0.y + in), false, false, text);
    if (lib_unsaved_new(*s)) { // new: a white dot in the top right
        f32 r = kit_px(5);
        ImVec2 c(t1.x - in - r, t0.y + in + r);
        dl->AddCircleFilled(c, r + kit_px(2), IM_COL32(0, 0, 0, 110));
        dl->AddCircleFilled(c, r, col32(COL_WHITE));
    }

    // The caption: icon, then the file name it gets and a dim line; Save on the right
    f32 y = t1.y + kit_px(8), isz = g_font_bold->FontSize + kit_px(2) + g_font_small->FontSize;
    ID3D11ShaderResourceView *icon = game_db_icon(s->name);
    if (!icon && s->exe[0]) icon = app_icon(s->exe);
    if (icon) dl->AddImageRounded((ImTextureID)icon, ImVec2(a.x, y), ImVec2(a.x + isz, y + isz), ImVec2(0, 0), ImVec2(1, 1),
                                  IM_COL32_WHITE, kit_px(3));
    else {
        dl->AddRectFilled(ImVec2(a.x, y), ImVec2(a.x + isz, y + isz), col32(COL_PANEL), kit_px(3));
        ImGui::PushFont(g_font_icon);
        ImVec2 gs = ImGui::CalcTextSize(ICON_GAME);
        dl->AddText(ImVec2(floorf(a.x + (isz - gs.x) / 2), floorf(y + (isz - gs.y) / 2)), col32(COL_FAINT), ICON_GAME);
        ImGui::PopFont();
    }
    f32 by = floorf(y + (isz - fh) / 2), bx = a.x + w - fh;
    ImGui::SetCursorScreenPos(ImVec2(bx, by));
    kit_next_tip(saved ? "Saved" : "Save the session");
    if (kit_icon_button(saved ? ICON_CHECK : ICON_SAVE, "##save", saved ? KIT_GHOST : KIT_PRIMARY, !saving && !saved)) {
        ss.name_buf[0] = 0;
        ss.name_focus = true;
        ImGui::OpenPopup("##savename");
    }
    // The save prompt, under the button: a display name for its card (the file keeps its name). Enter saves, with the
    // display name or, left empty, none; Esc or a click away doesn't save.
    f32 pw = kit_px(300);
    ImGui::SetNextWindowPos(ImVec2(ImMax(bx + fh - pw - 2 * kit_px(14), kit_px(8)), by + fh + kit_px(6)));
    kit_popup_style_push(14);
    bool prompt = ImGui::BeginPopup("##savename");
    kit_popup_style_pop();
    if (prompt) {
        kit_label("DISPLAY NAME");
        ImGui::SetNextItemWidth(pw);
        if (ss.name_focus) {
            ImGui::SetKeyboardFocusHere();
            ss.name_focus = false;
        }
        bool enter = ImGui::InputTextWithHint("##dname", "Optional", ss.name_buf, sizeof ss.name_buf,
                                              ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::Dummy(ImVec2(0, kit_px(2)));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + pw - kit_px(96));
        bool go = kit_button("Save", KIT_PRIMARY, ImVec2(kit_px(96), 0));
        if (enter || go) {
            for (char *c = ss.name_buf; *c; c++)
                if (*c == '\t' || *c == '|') *c = ' ';
            str_set(s->display_name, trim(ss.name_buf));
            ss.dirty = true;
            log_line("session %u: saving%s", s->id, s->display_name[0] ? " with a display name" : "");
            session_save(s);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    f32 tx = a.x + isz + kit_px(10), tw = bx - kit_px(8) - tx;
    char file[300];
    save_file_name(s->exe, s->name, s->start_us, true, file, sizeof file); // as session_save names it
    ImGui::PushFont(g_font_bold);
    char shown[300];
    lib_shown_name(file, true, shown, sizeof shown);
    text_clipped(dl, ImVec2(tx, y), tw, col32(COL_TEXT), shown);
    ImGui::PopFont();
    y += g_font_bold->FontSize + kit_px(2);
    char from[32], to[32], line[200];
    fmt_clock(s->start_us, from, sizeof from);
    fmt_clock(s->end_us, to, sizeof to);
    snprintf(line, sizeof line, "%s  -  %s - %s", len_s, from, to);
    ImGui::PushFont(g_font_small);
    text_clipped(dl, ImVec2(tx, y), tw, col32(COL_DIM), line);
    ImGui::PopFont();
    ImGui::PopID();
}

// Whether an unsaved session passes the grid's filters, judged as the card it becomes when saved: its game, its
// end in the date range, the search. None is in a folder.
static bool lib_unsaved_shown(u32 id)
{
    const Library &lib = g_app.library;
    if (g_app.config.side_folders && lib.folder[0]) return false;
    const Session *s = session_find(id);
    if (!s) return true; // "Gone from the buffer" stays until the row is next taken
    if (!lib_in_range(s->end_us)) return false;
    if (!lib.game[0] && !lib.search[0]) return true;
    char file[300], game[128];
    save_file_name(s->exe, s->name, s->start_us, true, file, sizeof file);
    // The game its file is tagged with: the exe's shown name; a session named by hand, what its file name says
    if (s->exe[0]) audio_display_name(g_app.config, s->exe, game, sizeof game);
    else game_from_name(g_app.config.session_names, file, game, sizeof game);
    if (!g_app.config.side_folders && lib.game[0] && strcmp(lib.game, game)) return false;
    return lib_name_matches(file, true, lib.search) || lib_matches(game, lib.search);
}

// The row, drawn from the cursor; returns false (and draws nothing) when none pass the grid's filters. A click on
// the heading (a chevron, then the words) folds it to the heading alone (kept in the settings). The tiles slide
// sideways (kit_strip_*): the arrows on the right a row's width at a time, Shift + wheel or a sideways wheel over
// them, or the bar under them. lib_unsaved_over says the mouse is on the tiles, where the plain wheel scrolls the grid.
static bool lib_unsaved_over;
static bool lib_unsaved_row(f32 full_w)
{
    Sessions &ss = g_app.sessions;
    ImGuiIO &io = ImGui::GetIO();
    sessions_unsaved_take();
    lib_posters_sweep();
    static u32 rows[COUNT(ss.rows)];
    i32 row_count = 0;
    for (i32 r = 0; r < ss.row_count; r++)
        if (lib_unsaved_shown(ss.rows[r])) rows[row_count++] = ss.rows[r];
    if (row_count == 0) return false;
    i32 frame = ImGui::GetFrameCount();
    if (g_unsaved_new_frame != frame - 1) g_unsaved_new_n = 0; // a new visit
    g_unsaved_new_frame = frame;
    bool any_new = false;
    for (i32 r = 0; r < row_count && !any_new; r++) {
        const Session *s = session_find(rows[r]);
        any_new = s && lib_unsaved_new(*s);
    }
    f32 gap = kit_px(14), fh = ImGui::GetFrameHeight();
    i32 per = (i32)((full_w + gap) / (kit_px(280) + gap));
    if (per < 1) per = 1;
    f32 tile_w = floorf((full_w - (per - 1) * gap) / per), thumb_h = floorf(tile_w * 9 / 16), step = tile_w + gap;
    f32 max_scroll = row_count > per ? (row_count - per) * step : 0;

    ImVec2 a = ImGui::GetCursorScreenPos();
    bool &folded = g_app.config.unsaved_collapsed;
    char head[48];
    snprintf(head, sizeof head, "UNSAVED SESSIONS  %d", row_count);
    {
        ImFont *tf = g_font_small;
        const char *ic = folded ? ICON_RIGHT : ICON_DOWN;
        f32 isz = floorf(tf->FontSize * 0.8f), ty = floorf(a.y + (fh - tf->FontSize) / 2);
        ImVec2 is = g_font_icon->CalcTextSizeA(isz, FLT_MAX, 0, ic);
        f32 iw = kit_px(12), tw = tf->CalcTextSizeA(tf->FontSize, FLT_MAX, 0, head).x;
        ImGui::SetCursorScreenPos(a);
        bool hit = ImGui::InvisibleButton("##unsaved_fold", ImVec2(iw + kit_px(4) + tw, fh));
        bool hot = ImGui::IsItemHovered();
        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        u32 ink = col32(hot ? COL_DIM : COL_FAINT);
        ImDrawList *hdl = ImGui::GetWindowDrawList();
        hdl->AddText(g_font_icon, isz, ImVec2(floorf(a.x + (iw - is.x) / 2), floorf(a.y + (fh - is.y) / 2)), ink, ic);
        hdl->AddText(tf, tf->FontSize, ImVec2(a.x + iw + kit_px(4), ty), ink, head);
        if (any_new) { // "new" in a white pill after the count, past the fold's click area
            ImFont *nf = tf;
            ImVec2 ns = nf->CalcTextSizeA(nf->FontSize, FLT_MAX, 0, "new");
            f32 px = kit_px(7), ph = floorf(nf->FontSize + kit_px(4)), nx = a.x + iw + kit_px(4) + tw + kit_px(8);
            f32 py = floorf(a.y + (fh - ph) / 2);
            hdl->AddRectFilled(ImVec2(nx, py), ImVec2(nx + ns.x + 2 * px, py + ph), col32(COL_WHITE), ph / 2);
            hdl->AddText(nf, nf->FontSize, ImVec2(nx + px, floorf(py + (ph - nf->FontSize) / 2)), col32(COL_BG), "new");
        }
        if (hit) {
            folded = !folded;
            config_save(g_app.config, g_app.paths);
            log_line("library: unsaved sessions %s", folded ? "folded" : "shown");
        }
    }
    if (folded) {
        ImGui::SetCursorScreenPos(ImVec2(a.x, a.y + fh + kit_px(10)));
        return true;
    }
    KitStrip &st = ss.strip;
    if (max_scroll > 0) {
        ImGui::SetCursorScreenPos(ImVec2(a.x + full_w - 2 * fh - kit_px(2), a.y));
        kit_next_tip("Earlier ones");
        if (kit_icon_button(ICON_LEFT, "##unsaved_back", KIT_GHOST, st.to > 0.5f)) kit_strip_go(st, st.to - per * step, max_scroll);
        ImGui::SameLine(0, kit_px(2));
        kit_next_tip("Later ones");
        if (kit_icon_button(ICON_RIGHT, "##unsaved_on", KIT_GHOST, st.to < max_scroll - 0.5f))
            kit_strip_go(st, st.to + per * step, max_scroll);
    }
    f32 y = a.y + fh + kit_px(6), row_h = thumb_h + lib_meta_h();
    ImVec2 m = io.MousePos;
    bool over = m.x >= a.x && m.x < a.x + full_w && m.y >= y && m.y < y + row_h + kit_strip_bar_h() &&
                !ImGui::IsPopupOpen((const char *)0, ImGuiPopupFlags_AnyPopupId);
    lib_unsaved_over = over;
    kit_strip_wheel(st, over, step * 0.6f, max_scroll);
    kit_strip_bar("##unsaved_bar", st, ImVec2(a.x, y + row_h), full_w, max_scroll);
    kit_strip_glide(st, max_scroll);

    // The tile under the mouse reads the frames it scrubs through.
    i32 first = (i32)(st.pos / step), hovered = -1;
    for (i32 r = first; r < row_count && r <= first + per; r++) {
        f32 x = a.x + r * step - st.pos;
        if (m.x >= ImMax(x, a.x) && m.x < ImMin(x + tile_w, a.x + full_w) && m.y >= y && m.y < y + thumb_h) hovered = r;
    }
    ImGui::PushClipRect(ImVec2(a.x, y), ImVec2(a.x + full_w, y + row_h), true);
    // A tile wholly in view on a window that's showing is seen: its dot stays until the page is left
    bool showing = g_app.ui.shown && !IsIconic(g_app.ui.hwnd);
    for (i32 r = first; r < row_count && r <= first + per; r++) {
        f32 x = floorf(a.x + r * step - st.pos);
        lib_unsaved_tile(rows[r], ImVec2(x, y), tile_w, thumb_h, hovered == r);
        Session *s = session_find(rows[r]);
        if (showing && s && !s->seen && x >= a.x - 1 && x + tile_w <= a.x + full_w + 1) {
            if (g_unsaved_new_n < COUNT(g_unsaved_new)) g_unsaved_new[g_unsaved_new_n++] = s->id;
            session_seen(s->id);
        }
    }
    ImGui::PopClipRect();
    ImGui::SetCursorScreenPos(ImVec2(a.x, y + row_h + kit_strip_bar_h() + kit_px(8)));
    return true;
}

// The Games / Folders switch at the top of the list on the left (kit_switch), the same size as the Clips / Sessions
// one. Collapsed, it's one icon (what the list shows) where the rows' icons are; a click shows the other. True when
// it's flipped.
static bool lib_side_toggle(f32 w, bool collapsed)
{
    bool folders = g_app.config.side_folders, flip = false;
    f32 h = ImGui::GetFrameHeight(), is = kit_px(20);
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (collapsed) {
        flip = ImGui::InvisibleButton("##sidemode", ImVec2(w, h));
        bool hot = ImGui::IsItemHovered();
        kit_tip(folders ? "Show the games" : "Show the folders");
        dl->AddRectFilled(a, ImVec2(a.x + w, a.y + h), col32(hot ? COL_HOVER : COL_PANEL2),
                          ImGui::GetStyle().FrameRounding);
        const char *ic = folders ? ICON_FOLDER : ICON_GAME;
        ImGui::PushFont(g_font_icon);
        ImVec2 gs = ImGui::CalcTextSize(ic);
        dl->AddText(ImVec2(floorf(a.x + kit_px(8) + (is - gs.x) / 2), floorf(a.y + (h - gs.y) / 2)), col32(hot ? COL_TEXT : COL_DIM), ic);
        ImGui::PopFont();
    } else {
        static const char *const sides[] = {ICON_GAME "  Games", ICON_FOLDER "  Folders"};
        flip = kit_switch("##sidemode", sides, w, h, folders, COL_PANEL2, COL_HOVER, COL_OFF);
        kit_tip(folders ? "Show games" : "Show folders");
    }
    ImGui::SetCursorScreenPos(ImVec2(a.x, a.y + h + kit_px(6)));
    return flip;
}

// Starts editing folder i's name in the list (showing the folders, not collapsed).
static void lib_folder_rename_start(i32 i)
{
    Library &lib = g_app.library;
    Config &c = g_app.config;
    if (!c.side_folders || c.games_collapsed) {
        c.side_folders = true;
        c.games_collapsed = false;
        config_save(c, g_app.paths);
        lib_refilter();
    }
    lib.folder_renaming = i + 1;
    str_set(lib.folder_buf, lib.folders[i].name);
    lib.folder_focus = true;
}

// A folder's row while its name is edited: the icon, then the field. Enter or a click away keeps the name; Esc
// leaves it as it was.
static void lib_folder_name_field(i32 i, f32 w)
{
    Library &lib = g_app.library;
    f32 h = kit_px(30), is = kit_px(20);
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(a.x + kit_px(2), a.y + kit_px(2)), ImVec2(a.x + w - kit_px(2), a.y + h - kit_px(2)), col32(COL_HOVER), kit_px(6));
    ImGui::PushFont(g_font_icon);
    ImVec2 gs = ImGui::CalcTextSize(ICON_FOLDER);
    dl->AddText(ImVec2(floorf(a.x + kit_px(8) + (is - gs.x) / 2), floorf(a.y + (h - gs.y) / 2)), col32(COL_DIM), ICON_FOLDER);
    ImGui::PopFont();
    f32 tx = a.x + kit_px(8) + is + kit_px(6), fy = kit_px(3);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(kit_px(4), fy));
    ImGui::SetCursorScreenPos(ImVec2(tx, floorf(a.y + (h - ImGui::GetFontSize() - 2 * fy) / 2)));
    ImGui::SetNextItemWidth(a.x + w - kit_px(6) - tx);
    if (lib.folder_focus) {
        ImGui::SetKeyboardFocusHere();
        lib.folder_focus = false;
    }
    bool enter = ImGui::InputText("##foldername", lib.folder_buf, sizeof lib.folder_buf,
                                  ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
    bool gone = ImGui::IsItemDeactivated();
    ImGui::PopStyleVar();
    if (enter || gone) {
        lib.folder_renaming = 0;
        lib_folder_rename(i, lib.folder_buf);
    }
    ImGui::SetCursorScreenPos(ImVec2(a.x, a.y + h + kit_px(2)));
}

// The folders of this view: all its cards, then each folder with how many it has (the favourites first), then New
// folder. A card dropped on a folder goes into it; right-click favourites, renames or deletes one.
static void lib_folder_list(f32 w, bool collapsed)
{
    Library &lib = g_app.library;
    i32 pick = -2;
    bool menu = false, add = false;
    ImGui::PushID("folders");
    if (lib_game_item(0, lib.view == LIB_CLIPS ? "All clips" : "All sessions", lib.range_count, !lib.folder[0], w, collapsed))
        pick = -1;
    const char *list = lib_view_word(lib.view);
    i32 order[LIB_MAX_FOLDERS];
    i32 shown = lib_favourite_order(list, lib.folder_count, [&](i32 i) {
        return lib.folders[i].view == lib.view ? (const char *)lib.folders[i].name : (const char *)0;
    }, order);
    for (i32 o = 0; o < shown; o++) {
        i32 i = order[o];
        LibFolder &fo = lib.folders[i];
        ImGui::PushID(i);
        if (lib.folder_renaming == i + 1 && !collapsed) lib_folder_name_field(i, w);
        else {
            if (lib_game_item(0, fo.name, lib.folder_items[i], lib.folder[0] && !strcmp(lib.folder, fo.name), w, collapsed,
                              ICON_FOLDER, lib_favourite_find(list, fo.name) >= 0))
                pick = i;
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                lib.folder_target = i;
                menu = true;
            }
            if (ImGui::BeginDragDropTarget()) {
                const ImGuiPayload *pl = ImGui::AcceptDragDropPayload(
                    "LIB_CARD", ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect);
                if (pl) {
                    ImVec2 r0 = ImGui::GetItemRectMin(), r1 = ImGui::GetItemRectMax();
                    ImGui::GetWindowDrawList()->AddRect(ImVec2(r0.x + kit_px(2), r0.y + kit_px(2)), ImVec2(r1.x - kit_px(2), r1.y - kit_px(2)),
                                                        col32(COL_ACCENT), kit_px(6), 0, kit_px(1.5f));
                    if (pl->IsDelivery()) {
                        u64 key;
                        memcpy(&key, pl->Data, sizeof key);
                        if (lib_selected(key) && lib.selected_count > 1) lib_sel_folder_put(i, true);
                        else for (i32 k = 0; k < lib.item_count; k++)
                            if (lib.items[k].key == key) {
                                lib_folder_put(lib.items[k], i, true);
                                break;
                            }
                    }
                }
                ImGui::EndDragDropTarget();
            }
        }
        ImGui::PopID();
    }
    if (lib_game_item(0, "New folder", -1, false, w, collapsed, ICON_ADD)) add = true;
    if (add) {
        i32 i = lib_folder_new("New folder");
        if (i >= 0) lib_folder_rename_start(i);
    }
    if (menu) ImGui::OpenPopup("folder_menu");
    bool rename = false, del = false, fav_flip = false;
    bool favourite = lib.folder_target >= 0 && lib.folder_target < lib.folder_count &&
                  lib_favourite_find(list, lib.folders[lib.folder_target].name) >= 0;
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("folder_menu")) {
        if (kit_menu_item(favourite ? ICON_STAR : ICON_STAR_FILL, favourite ? "Unfavourite" : "Favourite")) fav_flip = true;
        if (kit_menu_item(ICON_RENAME, "Rename")) rename = true;
        if (kit_menu_item(ICON_DELETE, "Delete...", true)) del = true;
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
    if (fav_flip) lib_favourite_set(list, lib.folders[lib.folder_target].name, !favourite);
    if (rename) lib_folder_rename_start(lib.folder_target);
    // Deleting a folder: unticked, only the folder goes; ticked, everything in it goes to the Recycle Bin as a card's
    // Delete sends it, even what is in other folders too.
    static bool with_items;
    if (g_show_dialog >= 2) {
        for (i32 i = lib.folder_count - 1; i >= 0; i--)
            if (lib.folders[i].view == lib.view) lib.folder_target = i;
        del = lib.folder_target >= 0 && lib.folder_target < lib.folder_count;
    }
    if (del) {
        with_items = g_show_dialog == 3;
        ImGui::OpenPopup("Delete folder");
    }
    if (g_show_dialog >= 2) g_show_dialog = 0;
    if (kit_dialog_begin("Delete folder")) {
        i32 fi = lib.folder_target;
        u64 bit = 1ull << fi;
        i32 count = 0, shared = 0;
        for (i32 k = 0; k < lib.item_count; k++) {
            if (lib.items[k].kind != lib.view) continue;
            u64 m = lib_folder_mask(lib.items[k].key);
            if (!(m & bit)) continue;
            count++;
            if (m & ~bit) shared++;
        }
        const char *noun = lib.view == LIB_CLIPS ? (count == 1 ? "clip" : "clips") : (count == 1 ? "session" : "sessions");
        char box[64], note[96] = "";
        snprintf(box, sizeof box, "Also delete the %s in it",
                 lib.view == LIB_CLIPS ? "clips and bucket links" : "sessions");
        if (shared)
            snprintf(note, sizeof note, shared == 1 ? "%d of them is also in another folder; it's deleted too."
                                                    : "%d of them are also in other folders; they're deleted too.",
                     shared);
        i32 b = kit_confirm("Delete the folder?", lib.folders[fi].name, shared ? note : 0, box, &with_items, count > 0,
                            ICON_DELETE "  Delete", KIT_DANGER);
        bool go = with_items && count > 0;
        if (b == 1) {
            if (go) {
                // One undo entry for them all, offered when every card's files are in the bin
                i32 gone = 0, sent_n = 0, in_bin = 0;
                Path *sent = (Path *)malloc((size_t)count * LIB_ITEM_FILES * sizeof(Path));
                i64 when = now_us();
                for (i32 k = 0; k < lib.item_count && sent; k++) {
                    LibItem it = lib.items[k];
                    bool there = false;
                    if (it.kind == lib.view && (lib_folder_mask(it.key) & bit) && gone < count &&
                        lib_recycle(it, &there, sent, &sent_n))
                        gone++, in_bin += there;
                }
                bool undo = gone && in_bin == gone;
                if (undo) recycle_undo_push(sent, sent_n, gone, when);
                free(sent);
                if (gone == count) {
                    char what[160], bin[96];
                    lib_bin_text(gone, in_bin, noun, bin, sizeof bin);
                    if (undo) snprintf(what, sizeof what, "%s. The folder doesn't come back", bin);
                    else snprintf(what, sizeof what, "%s and %s", lib.folders[fi].name, bin);
                    lib_deleted(what, undo);
                }
                else lib_message(true, "%d of %d %s couldn't be deleted", count - gone, count, noun);
                library_rescan();
            }
            lib_folder_delete(fi);
        }
        if (b != 0 || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
        kit_dialog_end();
    }
    if (pick != -2) {
        if (pick == -1) lib.folder[0] = 0;
        else str_set(lib.folder, lib.folders[pick].name);
        lib.scroll = lib.scroll_to = 0;
        lib_refilter();
    }
    ImGui::PopID();
}

enum { LIB_PAD_Y = 16 }; // the screen's padding above and below, which the list on the left keeps too

// While the library shows, a file or folder added, renamed or deleted in another app's folder (lib_watch_thread)
// scans again, so an OBS or ShadowPlay save shows up. A file still being written shows with what it holds so far,
// and in full the next scan.
static void lib_watch_poll()
{
    if (InterlockedExchange(&g_lib_watch.fired, 0)) library_rescan(); // queued behind one that's running
}

// The list down the left, docked to the window's left edge from the top bar to the bottom: on the same ground as
// the top bar, with no line between it and the clips. A Games / Folders switch level with the Clips and
// Sessions one and coloured like it, then all of them and each game in this view with how many it has, most
// recent first, or this view's folders. The rows scroll on their own (the wheel, no bar) when there are more than
// fit; the switch above them stays put.
// The button at its foot, level with the footer, collapses it to a rail of icons, which stay where they were.
static void lib_side_list(f32 fh, f32 switch_w)
{
    Library &lib = g_app.library;
    bool &collapsed = g_app.config.games_collapsed;
    f32 icon_end = kit_px(6 + 8 + 20); // a row's icon ends this far in from the list's left
    f32 side_w = collapsed ? icon_end + kit_px(14) : switch_w + kit_px(12), side_h = ImGui::GetContentRegionAvail().y;
    f32 pad_y = kit_px(LIB_PAD_Y);
    ImVec2 s0 = ImGui::GetCursorScreenPos();
    s0.x += kit_px(8); // the list, its foot button and the clips after it sit this far in from the window's edge
    ImGui::SetCursorScreenPos(ImVec2(s0.x + kit_px(6), s0.y + pad_y));
    f32 foot = fh + kit_px(6);
    bool &by_folder = g_app.config.side_folders;
    if (lib_side_toggle(side_w - kit_px(12), collapsed)) {
        by_folder = !by_folder;
        lib.folder_renaming = 0;
        config_save(g_app.config, g_app.paths);
        lib.scroll = lib.scroll_to = 0;
        lib_refilter();
    }
    f32 rows_y = ImGui::GetCursorScreenPos().y; // the rows start under the switch
    ImGui::BeginChild("##gameside", ImVec2(side_w - kit_px(12), s0.y + side_h - pad_y - foot - rows_y), 0,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
    i32 pick = -1;
    static char game_target[64]; // the game a right-click menu is about
    bool game_menu = false;
    i32 order[LIB_MAX_GAMES + 1] = {0}; // All games, then the favourite games, then the rest
    i32 shown = by_folder ? 0 : 1 + lib_favourite_order("games", lib.game_count, [&](i32 i) { return (const char *)lib.games[i]; }, order + 1);
    for (i32 o = 1; o < shown; o++) order[o]++;
    if (by_folder) lib_folder_list(side_w - kit_px(12), collapsed);
    else for (i32 o = 0; o < shown; o++) {
        i32 c = order[o];
        const char *name = c == 0 ? "All games" : lib.games[c - 1];
        bool active = c == 0 ? !lib.game[0] : !strcmp(lib.game, name);
        ImGui::PushID(c);
        // No game gets a built-in glyph: a monitor for Desktop, a video for files not ours; a custom game a
        // controller
        bool none = c > 0 && game_is_none(name), custom = c > 0 && !none && game_is_custom(name);
        const char *glyph = custom ? ICON_GAME : !none ? 0 : !strcmp(name, GAME_DESKTOP) ? ICON_MONITOR : ICON_VIDEO;
        if (lib_game_item(c == 0 || none || custom ? 0 : name, name, c == 0 ? lib.range_count : lib.game_items[c - 1], active,
                          side_w - kit_px(12), collapsed, glyph, c > 0 && lib_favourite_find("games", name) >= 0))
            pick = c;
        if (g_uit.on) { // the rows by place too: "game 0" is All games
            char row[16];
            snprintf(row, sizeof row, "game %d", o);
            uit_target(row, ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
        }
        if (c > 0 && ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
            str_set(game_target, name);
            game_menu = true;
        }
        ImGui::PopID();
    }
    if (game_menu) ImGui::OpenPopup("game_menu");
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("game_menu")) {
        bool favourite = lib_favourite_find("games", game_target) >= 0;
        if (kit_menu_item(favourite ? ICON_STAR : ICON_STAR_FILL, favourite ? "Unfavourite" : "Favourite"))
            lib_favourite_set("games", game_target, !favourite);
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
    kit_scroll_fade_window();
    ImGui::EndChild();
    // The collapse button at the list's foot: in its bottom left corner, in the middle of the rail it collapses to,
    // so it's in the same place either way and only its arrow turns.
    f32 rail_w = icon_end + kit_px(14);
    ImGui::SetCursorScreenPos(ImVec2(floorf(s0.x + (rail_w - fh) / 2), s0.y + side_h - pad_y - fh));
    kit_next_tip(collapsed ? "Show the list" : "Collapse the list");
    if (kit_icon_button(collapsed ? ICON_RIGHT : ICON_LEFT, "##games_collapse")) {
        collapsed = !collapsed;
        config_save(g_app.config, g_app.paths);
        log_line("library: the list on the left %s", collapsed ? "collapsed" : "shown");
    }
    if (pick >= 0) {
        if (pick == 0) lib.game[0] = 0;
        else str_set(lib.game, lib.games[pick - 1]);
        lib.scroll = lib.scroll_to = 0;
        lib_refilter();
    }
    ImGui::SetCursorScreenPos(ImVec2(s0.x + side_w - kit_px(14), s0.y)); // the clips start 16 px past the list's rows
}

// Header, all of one height: the Clips / Sessions switch, then pills that each drop a list (the date range, the
// order), and the search on the right. A list that is narrowing what's shown is outlined.
static void lib_header(f32 full_w, f32 fh, f32 switch_w)
{
    Library &lib = g_app.library;
    ImGuiIO &io = ImGui::GetIO();
    ImVec2 h0 = ImGui::GetCursorScreenPos();
    static const char *const views[] = {ICON_VIDEO "  Clips", ICON_GAME "  Sessions"};
    static const char *const ranges[] = {"All time", "Today", "This week", "This month", "Custom"};
    static const char *const sorts[SORT_COUNT] = {"Newest", "Oldest", "Longest", "Biggest", "Game"};
    f32 hgap = kit_px(8), drop_w = kit_px(112);
    ImGui::SetCursorScreenPos(h0);
    bool flip_view = kit_switch("##view", views, switch_w, fh, lib.view == LIB_SESSIONS, COL_PANEL2, COL_HOVER,
                                COL_OFF);
    kit_tip(lib.view == LIB_SESSIONS ? "Show clips" : "Show sessions");
    if (flip_view) lib_set_view(lib.view == LIB_SESSIONS ? LIB_CLIPS : LIB_SESSIONS);

    // While cards are selected, the selection bar takes the rest of the row (lib_sel_bar).
    lib_sel_track();
    static i32 sel_idx[LIB_MAX_ITEMS];
    i32 sel_n = lib_sel_indices(sel_idx);
    bool typing = io.WantTextInput, popup_open = ImGui::IsPopupOpen((const char *)0, ImGuiPopupFlags_AnyPopupId);
    if (!typing && !popup_open && io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_A, false)) {
        lib_sel_all();
        sel_n = lib_sel_indices(sel_idx);
    }
    if (!typing && !popup_open && !lib.deleting && io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Z, false)) lib_undo_delete();
    if (sel_n > 0 && !typing && !popup_open && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        lib_sel_clear();
        sel_n = 0;
    }

    // The date range; Custom opens the calendar
    i32 step;
    ImVec2 range_at(h0.x + switch_w + kit_px(16), h0.y);
    if (sel_n > 0) lib_sel_bar(range_at, h0.x + full_w, sel_n);
    else {
    ImGui::SetCursorScreenPos(range_at);
    if (lib_pill("##range", ranges[lib.range], drop_w, lib.range != 0)) ImGui::OpenPopup("range");
    step = lib.range;
    if (kit_wheel_step(&step, RANGE_CUSTOM)) { // every range but Custom, which needs its calendar
        lib.range = step;
        lib.scroll = lib.scroll_to = 0;
        lib_refilter();
    }
    ImGui::SetNextWindowPos(ImVec2(range_at.x, range_at.y + fh + kit_px(6)));
    kit_popup_style_push(8);
    bool range_open = ImGui::BeginPopup("range");
    kit_popup_style_pop();
    bool open_calendar = false;
    if (range_open) {
        for (i32 i = 0; i < 5; i++) {
            if (!kit_menu_item(lib.range == i ? ICON_CHECK : "", ranges[i], false, kit_px(132))) continue;
            if (i == RANGE_CUSTOM) {
                open_calendar = true;
            } else if (lib.range != i) {
                lib.range = i;
                lib.scroll = lib.scroll_to = 0;
                lib_refilter();
            }
        }
        ImGui::EndPopup();
    }
    if (open_calendar) {
        lib.cal_picking = false;
        ImGui::OpenPopup("calendar");
    }
    ImGui::SetNextWindowPos(ImVec2(range_at.x, range_at.y + fh + kit_px(6)));
    lib_calendar();

    // The order, then the search, which takes what the row has left between a narrowest and a widest
    ImVec2 sort_at(range_at.x + drop_w + hgap, h0.y), from_at(sort_at.x + drop_w + hgap, h0.y);
    f32 search_w = full_w - ((g_lib_others ? from_at.x : sort_at.x) - h0.x) - drop_w - kit_px(12);
    search_w = search_w < kit_px(100) ? kit_px(100) : search_w > kit_px(240) ? kit_px(240) : search_w;
    ImGui::SetCursorScreenPos(sort_at);
    if (lib_pill("##sort", sorts[lib.sort], drop_w, false)) ImGui::OpenPopup("sort");
    step = lib.sort;
    if (kit_wheel_step(&step, SORT_COUNT)) {
        lib.sort = step;
        lib.scroll = lib.scroll_to = 0;
        lib_refilter();
    }
    ImGui::SetNextWindowPos(ImVec2(sort_at.x, sort_at.y + fh + kit_px(6)));
    kit_popup_style_push(8);
    bool sort_open = ImGui::BeginPopup("sort");
    kit_popup_style_pop();
    if (sort_open) {
        for (i32 i = 0; i < SORT_COUNT; i++)
            if (kit_menu_item(lib.sort == i ? ICON_CHECK : "", sorts[i], false, kit_px(132)) && lib.sort != i) {
                lib.sort = i;
                lib.scroll = lib.scroll_to = 0;
                lib_refilter();
            }
        ImGui::EndPopup();
    }
    // Where the clips are from, while other apps' are among them
    if (g_lib_others) {
        static const char *const froms[LIB_FROM_COUNT] = {"All apps", APP_NAME, "Other apps"};
        ImGui::SetCursorScreenPos(from_at);
        if (lib_pill("##from", froms[g_lib_from], drop_w, g_lib_from != LIB_FROM_ALL)) ImGui::OpenPopup("from");
        step = g_lib_from;
        if (kit_wheel_step(&step, LIB_FROM_COUNT)) {
            g_lib_from = step;
            lib.scroll = lib.scroll_to = 0;
            lib_refilter();
        }
        ImGui::SetNextWindowPos(ImVec2(from_at.x, from_at.y + fh + kit_px(6)));
        kit_popup_style_push(8);
        bool from_open = ImGui::BeginPopup("from");
        kit_popup_style_pop();
        if (from_open) {
            for (i32 i = 0; i < LIB_FROM_COUNT; i++)
                if (kit_menu_item(g_lib_from == i ? ICON_CHECK : "", froms[i], false, kit_px(132)) && g_lib_from != i) {
                    g_lib_from = i;
                    lib.scroll = lib.scroll_to = 0;
                    lib_refilter();
                }
            ImGui::EndPopup();
        }
    }
    ImGui::SetCursorScreenPos(ImVec2(h0.x + full_w - search_w, h0.y));
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_F, false) && !ImGui::IsPopupOpen("game")) ImGui::SetKeyboardFocusHere();
    ImVec2 s0 = ImGui::GetCursorScreenPos(), s1(s0.x + search_w, s0.y + fh);
    kit_lift(ImGui::GetWindowDrawList(), s0, s1, ImGui::GetStyle().FrameRounding);
    if (kit_search("##search", lib.search, sizeof lib.search, "Search", search_w)) {
        lib.scroll = lib.scroll_to = 0;
        lib_refilter();
    }
    }
    ImGui::SetCursorScreenPos(ImVec2(h0.x, h0.y + fh + kit_px(16)));
}

// The grid fills what's left above the footer and scrolls: the wheel, Page Up / Page Down, Home / End, or the
// bar on its right. Returns its height.
static f32 lib_grid(f32 full_w, f32 fh)
{
    Library &lib = g_app.library;
    ImGuiIO &io = ImGui::GetIO();
    f32 foot_h = fh;
    ImVec2 g0 = ImGui::GetCursorScreenPos();
    f32 grid_h = ImGui::GetContentRegionAvail().y - foot_h - kit_px(8);
    if (grid_h < 1) grid_h = 1;
    // As many columns as bring the cards nearest the width asked for; Ctrl + wheel asks for one column fewer or
    // more (never cards under 140 wide), keeping the row that was at the top there.
    const f32 narrowest = kit_px(140);
    f32 gap = kit_px(14), day_h = kit_px(30);
    i32 &want_w = g_app.config.card_width;
    if (want_w < 140) want_w = 140;
    i32 cols = (i32)((full_w + gap) / (kit_px((f32)want_w) + gap) + 0.5f);
    i32 most = (i32)((full_w + gap) / (narrowest + gap));
    if (most < 1) most = 1;
    cols = cols < 1 ? 1 : cols > most ? most : cols;
    bool over_grid = ImGui::IsMouseHoveringRect(g0, ImVec2(g0.x + full_w, g0.y + grid_h)), ctrl = io.KeyCtrl;
    if (ctrl && io.MouseWheel != 0 && over_grid && !ImGui::IsPopupOpen((const char *)0, ImGuiPopupFlags_AnyPopupId)) {
        i32 to = cols + (io.MouseWheel > 0 ? -1 : 1);
        if (to >= 1 && to <= most) {
            f32 old_h = day_h + floorf(floorf((full_w - (cols - 1) * gap) / cols) * 9 / 16) + lib_meta_h();
            i32 first = (i32)(lib.scroll / old_h) * cols; // the first card of the top row
            cols = to;
            f32 w = floorf((full_w - (cols - 1) * gap) / cols);
            want_w = (i32)(w / g_dpi_scale + 0.5f);
            lib.scroll = lib.scroll_to = (first / cols) * (day_h + floorf(w * 9 / 16) + lib_meta_h());
            config_save(g_app.config, g_app.paths);
        }
    }
    f32 card_w = floorf((full_w - (cols - 1) * gap) / cols), thumb_h = floorf(card_w * 9 / 16);
    f32 card_h = day_h + thumb_h + lib_meta_h();
    i32 rows = (lib.shown_count + cols - 1) / cols;
    f32 content_h = rows * card_h, max_scroll = content_h > grid_h ? content_h - grid_h : 0;
    if (g_lib_reveal) { // Show in Library: its card in the middle, selected alone
        for (i32 s = 0; s < lib.shown_count; s++) {
            if (lib.items[lib.shown[s]].key != g_lib_reveal) continue;
            f32 to = (s / cols) * card_h - (grid_h - card_h) / 2;
            lib.scroll_to = to < 0 ? 0 : to > max_scroll ? max_scroll : to;
            lib_sel_track();
            lib_sel_clear();
            lib_sel_set(g_lib_reveal, true);
            lib.select_anchor = g_lib_reveal;
            log_line("library: shown from another page, card %d of %d", s + 1, lib.shown_count);
            break;
        }
        g_lib_reveal = 0;
    }

    bool popup = ImGui::IsPopupOpen((const char *)0, ImGuiPopupFlags_AnyPopupId);
    f32 bar_w = kit_px(14), edge = kit_px(4); // edge: room left of the first column for a selected card's outline
    ImGui::SetCursorScreenPos(ImVec2(g0.x - edge, g0.y));
    ImGui::BeginChild("##grid", ImVec2(edge + full_w + bar_w, grid_h), 0,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground);
    ImVec2 grid_at = ImGui::GetWindowPos();
    uit_target("grid", grid_at, ImVec2(grid_at.x + edge + full_w, grid_at.y + grid_h));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (!popup && !ctrl && io.MouseWheel != 0 &&
        (ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) || (lib_unsaved_over && !io.KeyShift)))
        lib.scroll_to -= io.MouseWheel * floorf(card_h * 0.6f);
    if (!popup && !io.WantTextInput) {
        if (ImGui::IsKeyPressed(ImGuiKey_PageDown)) lib.scroll_to += floorf(grid_h * 0.9f);
        if (ImGui::IsKeyPressed(ImGuiKey_PageUp)) lib.scroll_to -= floorf(grid_h * 0.9f);
        if (ImGui::IsKeyPressed(ImGuiKey_Home)) lib.scroll_to = 0;
        if (ImGui::IsKeyPressed(ImGuiKey_End)) lib.scroll_to = max_scroll;
    }

    // The bar: drag its thumb, or click the track to go there.
    static f32 grab; // where in the thumb the drag took hold
    if (max_scroll > 0) {
        f32 thumb = floorf(grid_h * grid_h / content_h);
        if (thumb < kit_px(36)) thumb = kit_px(36);
        f32 travel = grid_h - thumb, ty = g0.y + (lib.scroll / max_scroll) * travel;
        ImGui::SetCursorScreenPos(ImVec2(g0.x + full_w + kit_px(2), g0.y));
        ImGui::InvisibleButton("##bar", ImVec2(bar_w - kit_px(2), grid_h));
        bool hot = ImGui::IsItemHovered(), held = ImGui::IsItemActive();
        if (ImGui::IsItemActivated()) grab = io.MousePos.y >= ty && io.MousePos.y <= ty + thumb ? io.MousePos.y - ty : thumb / 2;
        if (held && travel > 0) lib.scroll = lib.scroll_to = (io.MousePos.y - grab - g0.y) / travel * max_scroll;
        f32 bx = g0.x + full_w + kit_px(6);
        dl->AddRectFilled(ImVec2(bx, ty), ImVec2(bx + kit_px(6), ty + thumb), col32(held ? COL_DIM : hot ? COL_FAINT : COL_HOVER), kit_px(3));
    }

    // Glide to where it was sent
    if (lib.scroll_to < 0) lib.scroll_to = 0;
    if (lib.scroll_to > max_scroll) lib.scroll_to = max_scroll;
    f32 away = lib.scroll_to - lib.scroll;
    if (fabsf(away) < 0.5f) {
        lib.scroll = lib.scroll_to;
    } else {
        lib.scroll += away * (1 - expf(-io.DeltaTime * 16));
        ui_wake();
    }
    if (lib.scroll < 0) lib.scroll = 0;
    if (lib.scroll > max_scroll) lib.scroll = max_scroll;
    // Scrolled well past what was asked for: thumbnails not started are dropped, so the ones in view come first
    static f32 dropped_at;
    if (fabsf(lib.scroll - dropped_at) > grid_h) {
        lib_drop_queued_thumbs();
        dropped_at = lib.scroll;
    }

    if (lib.shown_count == 0) {
        const char *msg = !lib.scanned ? "Looking for saved files..."
                          : lib.view_count == 0 && lib.older[lib.view] ? "Only older ones, which aren't shown"
                          : lib.view_count == 0 ? (lib.view == LIB_CLIPS ? "No clips yet" : "No sessions yet")
                          : lib.range_count == 0 ? "Nothing in this time"
                          : g_app.config.side_folders && lib.folder[0] && !lib.search[0] ? "Nothing in this folder"
                                                 : "Nothing matches";
        f32 cy = floorf(g0.y + grid_h * 0.38f);
        ImGui::PushFont(g_font_title);
        ImVec2 is = ImGui::CalcTextSize(ICON_VIDEO);
        dl->AddText(ImVec2(floorf(g0.x + (full_w - is.x) / 2), cy - is.y), col32(COL_FAINT), ICON_VIDEO);
        ImGui::PopFont();
        ImGui::PushFont(g_font_big);
        ImVec2 ts = ImGui::CalcTextSize(msg);
        dl->AddText(ImVec2(floorf(g0.x + (full_w - ts.x) / 2), cy + kit_px(8)), col32(COL_DIM), msg);
        ImGui::PopFont();
    }
    // Only the rows in view are drawn (and ask for their thumbnails)
    f32 top = floorf(lib.scroll);
    i32 r0 = (i32)(top / card_h), r1 = (i32)((top + grid_h) / card_h);
    // A period's (or game's) heading goes over its first card only, so its rows read as one section
    auto group = [&](i32 idx) {
        const LibItem &it = lib.items[lib.shown[idx]];
        return lib.sort == SORT_GAME ? (i64)fnv64(it.info.game, strlen(it.info.game)) : lib_period(it.when_us, 0, 0);
    };
    for (i32 r = r0; r <= r1 && r < rows; r++) {
        for (i32 c = 0; c < cols; c++) {
            i32 idx = r * cols + c;
            if (idx >= lib.shown_count) break;
            const LibItem &it = lib.items[lib.shown[idx]];
            bool show_day = idx == 0 || group(idx) != group(idx - 1);
            lib_card(it, ImVec2(g0.x + c * (card_w + gap), g0.y + r * card_h - top), card_w, thumb_h, day_h, show_day);
        }
    }
    kit_scroll_fade(g0, ImVec2(g0.x + full_w, g0.y + grid_h), lib.scroll, max_scroll - lib.scroll);
    ImGui::SetCursorScreenPos(g0); // the cards above and below the view don't count as this window's content
    ImGui::EndChild();
    lib_item_menu();
    if (g_show_dialog == 1 && lib.shown_count > 0) {
        lib.target = lib.items[lib.shown[0]];
        ImGui::OpenPopup("Delete");
    }
    if (g_show_dialog == 1) g_show_dialog = 0;
    lib_sel_delete_modal();
    if (g_lib_switch_us && !g_lib_first_us) g_lib_first_us = now_us();
    if (g_lib_switch_us && lib.scanned && !g_lib_missing) {
        DEV_LOG("library: %s drawn %.0f ms after the switch, with all its pictures %.0f ms after that",
                lib.view == LIB_CLIPS ? "clips" : "sessions", (g_lib_first_us - g_lib_switch_us) / 1000.0,
                (now_us() - g_lib_first_us) / 1000.0);
        g_lib_switch_us = 0;
    }
    return grid_h;
}

// How many of a view's items are past what the Library shows: ", 904 older aren't shown"; empty for none.
static void lib_older_text(i32 older, char *out, i32 cap)
{
    if (older) snprintf(out, cap, ", %d older %s shown", older, older == 1 ? "isn't" : "aren't");
    else out[0] = 0;
}

// Footer: how many, and the last message.
static void lib_footer(ImVec2 g0, f32 grid_h, f32 full_w, f32 fh)
{
    Library &lib = g_app.library;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImGui::SetCursorScreenPos(ImVec2(g0.x, g0.y + grid_h + kit_px(8)));
    ImVec2 f0 = ImGui::GetCursorScreenPos();
    char count[160], span[48] = "", older[48];
    lib_older_text(lib.older[lib.view], older, sizeof older);
    if (lib.range == RANGE_CUSTOM) {
        char d0[16], d1[16];
        fmt_day_short(lib.range_from, d0, sizeof d0);
        fmt_day_short(lib.range_to, d1, sizeof d1);
        if (lib.range_from == lib.range_to) snprintf(span, sizeof span, " on %s", d0);
        else snprintf(span, sizeof span, " from %s to %s", d0, d1);
    }
    snprintf(count, sizeof count, "%d %s%s%s%s", lib.shown_count,
             lib.view == LIB_CLIPS ? (lib.shown_count == 1 ? "clip" : "clips") : (lib.shown_count == 1 ? "session" : "sessions"),
             span, older, lib.scanning ? ", looking for more" : "");
    f32 ty = floorf(f0.y + (fh - ImGui::GetFontSize()) / 2);
    dl->AddText(ImVec2(f0.x, ty), col32(COL_DIM), count);
    f32 msg_x = f0.x + fmaxf(kit_px(320), ImGui::CalcTextSize(count).x + kit_px(24)), msg_end = f0.x + full_w;
    // At the right end, once the clips and sessions pass Options' size: an amber warning with how much they hold.
    // A click opens Options at that setting. Nothing is ever deleted for it.
    f32 warn_gb = g_app.config.folder_warn_gb;
    if (warn_gb > 0 && (f64)g_lib_folder_bytes > (f64)warn_gb * 1e9) {
        char held[32], warn[96];
        bytes_text((i64)g_lib_folder_bytes, held, sizeof held);
        snprintf(warn, sizeof warn, "%s of clips, over %g GB", held, warn_gb);
        f32 gsz = g_font_icon->FontSize;
        ImVec2 gs = g_font_icon->CalcTextSizeA(gsz, FLT_MAX, 0, ICON_WARNING);
        f32 ww = gs.x + kit_px(6) + ImGui::CalcTextSize(warn).x, wx = f0.x + full_w - ww;
        ImVec2 w0(wx, f0.y), w1(f0.x + full_w, f0.y + fh);
        ImGui::SetCursorScreenPos(w0);
        if (ImGui::InvisibleButton("##folderwarn", ImVec2(ww, fh))) {
            dev_click("library", "folder warning");
            g_app.options.tab = OPT_STORAGE;
            ui_show(SCREEN_OPTIONS);
        }
        bool hot = ImGui::IsItemHovered();
        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        kit_tip_rect(w0, w1, "Change the warning in Options");
        dl->AddText(g_font_icon, gsz, ImVec2(wx, floorf(f0.y + (fh - gs.y) / 2)), col32(COL_WARN), ICON_WARNING);
        dl->AddText(ImVec2(wx + gs.x + kit_px(6), ty), col32(hot ? COL_WHITE : COL_WARN), warn);
        msg_end = wx - kit_px(16);
    }
    text_clipped(dl, ImVec2(msg_x, ty), msg_end - msg_x, col32(0xff8a92), lib.message);
    ImGui::SetCursorScreenPos(ImVec2(f0.x, f0.y + fh));
}

static void screen_library()
{
    Library &lib = g_app.library;
    if (!lib.scanned && !lib.scanning) library_rescan();
    lib_watch_poll();
    bool moved = lib_lists_moved();
    if ((!lib.folders_loaded && lib_lists_load()) || moved) lib_refilter();
    if (lib.folders_loaded && !g_lib_filed_known && !lib.scanning) library_rescan(); // the last was of another
    f32 fh = ImGui::GetFrameHeight(), switch_w = kit_px(2 * 104 + 4); // both switches are switch_w by fh
    if (!lib.player.open) lib_side_list(fh, switch_w);

    // Everything else, the player too, right of the list in the screen's usual padding (the Library's screen has
    // none of its own, so the list reaches the window's edges)
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(kit_px(UI_GUTTER), kit_px(LIB_PAD_Y)));
    ImGui::BeginChild("##libmain", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar();
    lib_uploads_poll();
    lib_note_draw();
    if (lib.player.open) {
        lib_player_view();
        ImGui::EndChild();
        return;
    }
    f32 full_w = ImGui::GetContentRegionAvail().x;
    lib_header(full_w, fh, switch_w);

    g_lib_missing = 0;
    lib_unsaved_over = false;
    if (lib.view == LIB_SESSIONS) lib_unsaved_row(full_w);
    else lib_posters_ahead();
    ImVec2 g0 = ImGui::GetCursorScreenPos();
    f32 grid_h = lib_grid(full_w, fh);
    lib_footer(g0, grid_h, full_w, fh);
    ImGui::EndChild();
}

