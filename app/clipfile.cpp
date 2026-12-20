// A clip's or session's own file, <save_dir>\Data\<name>.rkdr (library.cpp lib_edit_path): the footage it is made of,
// its notes and its edit. Plain text: the format line (CLIP_FORMAT), then "key = value" lines. The notes:
//   match = <hex>              the footage's size-and-time key (LibItem.key): the file is found again by it after the
//                              footage is renamed outside Rekodr
//   media = <ids> | <file>     a piece of footage: its tracks' source IDs ("0,<hex>,...", "-" when the file doesn't
//                              say) and its file name, in the clip's own folder. A clip has one; the format takes
//                              several, of any video.
//   game = <game>              given by hand
//   name = <name>              a session's display name
//   comment = <text>           its line breaks written \n and its backslashes \\
//   tags = <tag>,<tag>
//   folder = <clips or sessions> | <folder>    one line a folder it's in
//   id = <hex>                 the clip's ID (save.cpp ClipBlock). Rekodr only keeps the line
// Every other line is the edit's (editor.cpp edit_write), which keeps the notes as they are, as the notes keep it.
// A Delete sends the file to the Recycle Bin with the footage, so a clip comes back with its notes.

static const char CLIP_FORMAT[] = "rkdr 1"; // the first line, also an edit's (editor.cpp EDIT_FORMAT)

static const char *const CLIP_NOTE_KEYS[] = {"match", "media", "game", "name", "comment", "tags", "folder", "id"};

static SRWLOCK g_clipfile_lock = SRWLOCK_INIT; // one change to a clip's file at a time: the library's and the editor's

static bool clipfile_note_key(const char *k, size_t n)
{
    for (const char *key : CLIP_NOTE_KEYS)
        if (strlen(key) == n && !strncmp(key, k, n)) return true;
    return false;
}

// A line's key: the text before " = " (or "="), trimmed; false for a line with none
static bool clipfile_line_key(const char *line, const char *end, const char **k, size_t *n)
{
    const char *eq = (const char *)memchr(line, '=', end - line);
    if (!eq) return false;
    const char *a = line, *b = eq;
    while (a < b && (*a == ' ' || *a == '\t')) a++;
    while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
    *k = a;
    *n = (size_t)(b - a);
    return b > a;
}

// The lines of `text` that belong to the notes (`notes`) or to the edit, each ending in \n, into `out`. The format
// line and comments ("#") are left out. False when they don't fit.
static bool clipfile_part(const char *text, bool notes, char *out, i32 cap)
{
    i32 n = 0;
    out[0] = 0;
    for (const char *line = text; line && *line;) {
        const char *end = strchr(line, '\n');
        const char *stop = end ? end : line + strlen(line);
        const char *s = stop;
        while (s > line && s[-1] == '\r') s--;
        const char *k;
        size_t kn;
        if (line < s && *line != '#' && clipfile_line_key(line, s, &k, &kn) && clipfile_note_key(k, kn) == notes) {
            i32 len = (i32)(s - line);
            if (n + len + 2 > cap) return false;
            memcpy(out + n, line, len);
            n += len;
            out[n++] = '\n';
            out[n] = 0;
        }
        line = end ? end + 1 : 0;
    }
    return true;
}

// Whether `file` isn't there, as against there but not readable (held by another program, no access)
static bool clipfile_missing(const Path &file)
{
    if (GetFileAttributesW(file.s) != INVALID_FILE_ATTRIBUTES) return false;
    DWORD e = GetLastError();
    return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
}

// The note lines of the file (as clipfile_part), "" when it has none or isn't there. False when they don't fit, or
// the file is there but couldn't be read: a write then would drop what it holds.
static bool clipfile_read_part(const Path &file, bool notes, char *out, i32 cap)
{
    out[0] = 0;
    char *text = read_file(file.s, 0);
    if (!text) return clipfile_missing(file);
    bool ok = clipfile_part(text, notes, out, cap);
    free(text);
    return ok;
}

// Writes `file` as the format line, then `notes` and `edit` (lines ending in \n), through a .tmp. With neither,
// the file goes.
static bool clipfile_write(const Path &file, const char *notes, const char *edit)
{
    if (!notes[0] && !edit[0]) {
        DeleteFileW(file.s);
        return true;
    }
    Path dir = file;
    if (wchar_t *slash = wcsrchr(dir.s, L'\\')) *slash = 0;
    SHCreateDirectoryExW(0, dir.s, 0);
    FILE *f = file_new(file);
    if (!f) return false;
    fprintf(f, "%s\n%s%s", CLIP_FORMAT, notes, edit);
    return file_new_done(f, file);
}

// Sets the note lines of `key` in `file` to `values` (n of them; none takes the key off), keeping every other line.
// A file that isn't there is made, starting with `base` (its match and media lines) when that isn't 0.
static bool clipfile_set(const Path &file, const char *key, const char *const *values, i32 n, const char *base = 0)
{
    static char notes[64 * 1024], keep[64 * 1024], edit[256 * 1024];
    AcquireSRWLockExclusive(&g_clipfile_lock);
    bool ok = clipfile_read_part(file, true, notes, sizeof notes) && clipfile_read_part(file, false, edit, sizeof edit);
    if (ok && !notes[0] && base) str_set(notes, base);
    i32 k = 0;
    keep[0] = 0;
    size_t key_n = strlen(key);
    for (const char *line = notes; ok && *line;) {
        const char *end = strchr(line, '\n');
        const char *kk;
        size_t kn;
        bool ours = clipfile_line_key(line, end, &kk, &kn) && kn == key_n && !strncmp(kk, key, kn);
        i32 len = (i32)(end - line + 1);
        if (!ours) memcpy(keep + k, line, len), k += len, keep[k] = 0;
        line = end + 1;
    }
    for (i32 i = 0; ok && i < n; i++) {
        i32 len = snprintf(keep + k, sizeof keep - k, "%s = %s\n", key, values[i]);
        ok = len > 0 && k + len < (i32)sizeof keep;
        k += ok ? len : 0;
    }
    if (ok) ok = clipfile_write(file, keep, edit);
    ReleaseSRWLockExclusive(&g_clipfile_lock);
    if (!ok) log_line("library: couldn't write a clip's notes (%s)", key);
    return ok;
}

// Makes `file` with the lines `base` when it isn't there
static bool clipfile_make(const Path &file, const char *base)
{
    AcquireSRWLockExclusive(&g_clipfile_lock);
    bool ok = path_exists(file.s) || clipfile_write(file, base, "");
    ReleaseSRWLockExclusive(&g_clipfile_lock);
    return ok;
}

// A comment as its line in the file: line breaks \n, backslashes \\, no CR
static void clipfile_escape(const char *in, char *out, i32 cap)
{
    i32 n = 0;
    for (const char *s = in; *s && n < cap - 2; s++) {
        if (*s == '\n') out[n++] = '\\', out[n++] = 'n';
        else if (*s == '\\') out[n++] = '\\', out[n++] = '\\';
        else if (*s != '\r') out[n++] = *s;
    }
    out[n] = 0;
}

static void clipfile_unescape(const char *in, char *out, i32 cap)
{
    i32 n = 0;
    for (const char *s = in; *s && n < cap - 1; s++) {
        if (*s == '\\' && s[1] == 'n') out[n++] = '\n', s++;
        else if (*s == '\\' && s[1] == '\\') out[n++] = '\\', s++;
        else out[n++] = *s;
    }
    out[n] = 0;
}

// A Rekodr file's source IDs, "0,<hex>,...", into m->ids; left all 0 unless there is one a track
static void media_ids_read(const char *text, MediaInfo *m)
{
    u32 ids[MEDIA_MAX_TRACKS] = {};
    i32 n = 0;
    for (const char *s = text; n < MEDIA_MAX_TRACKS && isxdigit((u8)*s);) {
        char *end;
        ids[n++] = (u32)strtoul(s, &end, 16);
        s = end;
        if (*s != ',') break;
        s++;
    }
    if (n == m->track_count) memcpy(m->ids, ids, sizeof ids);
}

// m's source IDs as the comment and the probe cache write them; false when it has none
static bool media_ids_text(const MediaInfo &m, char *out, i32 cap)
{
    bool any = false;
    for (i32 t = 0; t < m.track_count; t++) any |= m.ids[t] != 0;
    i32 k = 0;
    out[0] = 0;
    for (i32 t = 0; any && t < m.track_count && k < cap; t++) k += snprintf(out + k, cap - k, "%s%x", t ? "," : "", m.ids[t]);
    return any;
}

// What a clip's file says about it (clipfile_read)
enum { CLIP_COMMENT_MAX = 4000, CLIP_MAX_FOLDERS = 64 };
struct ClipNotes {
    bool there;   // the file is there
    u64  match;   // 0 = none
    i32  media_count;
    char media[160];  // the first piece's line, as written
    char game[64];
    char name[128];
    char comment[CLIP_COMMENT_MAX + 1];
    char tags[256];
    i32  folder_count;
    char folders[CLIP_MAX_FOLDERS][80]; // "clips | <name>"
};

static void clipfile_notes_parse(const char *notes, ClipNotes *c)
{
    for (const char *line = notes; *line;) {
        const char *end = strchr(line, '\n');
        const char *k;
        size_t kn;
        char key[16] = "", value[2 * CLIP_COMMENT_MAX + 8] = "";
        if (clipfile_line_key(line, end, &k, &kn) && kn < sizeof key) {
            memcpy(key, k, kn);
            const char *v = (const char *)memchr(line, '=', end - line) + 1;
            while (v < end && *v == ' ') v++;
            snprintf(value, sizeof value, "%.*s", (int)(end - v), v);
        }
        char *v = trim(value);
        if (!strcmp(key, "match")) c->match = strtoull(v, 0, 16);
        else if (!strcmp(key, "media")) {
            if (!c->media_count++) str_set(c->media, v);
        } else if (!strcmp(key, "game")) str_set(c->game, v);
        else if (!strcmp(key, "name")) str_set(c->name, v);
        else if (!strcmp(key, "comment")) clipfile_unescape(v, c->comment, sizeof c->comment);
        else if (!strcmp(key, "tags")) str_set(c->tags, v);
        else if (!strcmp(key, "folder") && c->folder_count < CLIP_MAX_FOLDERS) str_set(c->folders[c->folder_count++], v);
        line = end + 1;
    }
}

// The notes in `file`; c->there false when it isn't there
static void clipfile_read(const Path &file, ClipNotes *c)
{
    static thread_local char notes[64 * 1024];
    *c = {};
    char *text = read_file(file.s, 0);
    if (!text) return;
    c->there = true;
    clipfile_part(text, true, notes, sizeof notes);
    free(text);
    clipfile_notes_parse(notes, c);
}

// The match and media lines a clip's new file starts with: its key, and its footage with the source IDs the probe
// found (`m`, 0 when not probed yet)
static void clipfile_base(u64 key, const char *file_name, const MediaInfo *m, char *out, i32 cap)
{
    char ids[MEDIA_MAX_TRACKS * 9 + 8] = "-";
    if (m && !media_ids_text(*m, ids, sizeof ids)) str_set(ids, "-");
    snprintf(out, cap, "match = %llx\nmedia = %s | %s\n", (unsigned long long)key, ids, file_name);
}
