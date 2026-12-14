// The buffer's index files, read in one place for the buffer index, the pruner and the recorder's supervisor. Each
// video run folder (buffer\video\<run>) and audio stream folder (buffer\audio\<stream>) has:
//   list.csv    "v_00000.mkv,0.000000,2.000000" per finished segment, written by FFmpeg's segment muxer: its name
//               (quoted when it needs to be), and its start and end in seconds from the folder's origin
//   anchor.txt  a video run's origin: the wall-clock us of its first frame, then a screen run's fps (an audio
//               stream's is in meta.json)
// The recorder may be writing either right now, so a list.csv line not yet ended by a newline isn't read.

static i64 filetime_to_us(FILETIME ft)
{
    i64 t = ((i64)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (t - 116444736000000000LL) / 10;
}

static i64 secs_to_us(f64 s) { return (i64)(s * 1e6 + (s >= 0 ? 0.5 : -0.5)); }

// ---------------------------------------------------------------------------------------------------------------
// Preview copies (preview.cpp): the Timeline and the editor show these, saving, exporting and sharing the masters.
// The hidden setting preview_master shows the masters instead.

// A buffer segment's preview copy, whether or not it's there yet: p_NNNNN.mkv beside v_NNNNN.mkv
static Path preview_path(const Path &seg)
{
    Path p = seg;
    wchar_t *name = wcsrchr(p.s, L'\\');
    name = name ? name + 1 : p.s;
    if (name[0] == L'v' && name[1] == L'_') name[0] = L'p';
    return p;
}

// The file to show for the buffer segment `seg`: its preview copy once there is one, else `seg`
static Path preview_for(const Path &seg, bool *is_preview = 0)
{
    Path p = preview_path(seg);
    bool got = !g_app.config.preview_master && wcscmp(p.s, seg.s) && path_exists(p.s);
    if (is_preview) *is_preview = got;
    return got ? p : seg;
}

// Makes room for `need` entries in a heap array, doubling it. False (logged once) when memory runs out; the
// entries that don't fit are left out.
template <typename T> static bool buf_grow(T *&p, i32 &cap, i32 need)
{
    if (need <= cap) return true;
    i32 n = cap ? cap : 256;
    while (n < need) n *= 2;
    T *q = (T *)realloc(p, (size_t)n * sizeof(T));
    if (!q) {
        static bool logged;
        if (!logged) log_line("buffer: out of memory for %d entries of %d bytes; the rest left out", n, (int)sizeof(T));
        logged = true;
        return false;
    }
    p = q;
    cap = n;
    return true;
}

// "v_00012.mkv" -> 12. Segment names sort by this number, which is also how they're matched to list.csv.
static bool seg_number(const char *name, u32 *out)
{
    const char *u = strchr(name, '_');
    if (!u || !isdigit((u8)u[1])) return false;
    *out = (u32)strtoul(u + 1, 0, 10);
    return true;
}

struct ListLine { u32 num; f64 start, end; char name[20]; };

static int list_line_cmp(const void *a, const void *b)
{
    u32 x = ((const ListLine *)a)->num, y = ((const ListLine *)b)->num;
    return x < y ? -1 : x > y;
}

// One list.csv line, without its newline; cut up in place. False if it isn't a segment's.
static bool list_line(char *line, ListLine *out)
{
    // Split from the right: the name could in theory hold a comma.
    char *c2 = strrchr(line, ',');
    if (!c2) return false;
    *c2 = 0;
    char *c1 = strrchr(line, ',');
    if (!c1) return false;
    *c1 = 0;
    char *end_s = trim(c2 + 1), *start_s = trim(c1 + 1), *name = trim(line);
    if (*name == '"') {
        name++;
        if (char *q = strchr(name, '"')) *q = 0;
    }
    char *e1 = 0, *e2 = 0;
    out->start = strtod(start_s, &e1);
    out->end = strtod(end_s, &e2);
    if (!*start_s || !*end_s || e1 == start_s || e2 == end_s || !seg_number(name, &out->num)) return false;
    str_set(out->name, name);
    return true;
}

// Every whole line of list.csv in `dir` into `lines` (grown with buf_grow), sorted by segment number. How many.
static i32 list_read(const Path &dir, ListLine *&lines, i32 &cap)
{
    char *text = read_file(path_join(dir, L"list.csv").s, 0);
    if (!text) return 0;
    i32 n = 0;
    for (char *line = text, *nl; (nl = strchr(line, '\n')) != 0; line = nl + 1) {
        *nl = 0;
        if (!buf_grow(lines, cap, n + 1)) break;
        if (list_line(line, &lines[n])) n++;
    }
    free(text);
    qsort(lines, n, sizeof lines[0], list_line_cmp);
    return n;
}

// The last whole line of list.csv in `dir`, read from the file's end only. False if there's none.
static bool list_last(const Path &dir, ListLine *out)
{
    FILE *f = _wfopen(path_join(dir, L"list.csv").s, L"rb");
    if (!f) return false;
    char tail[1024];
    _fseeki64(f, 0, SEEK_END);
    i64 size = _ftelli64(f);
    _fseeki64(f, size > (i64)sizeof tail - 1 ? size - (i64)sizeof tail + 1 : 0, SEEK_SET);
    size_t n = fread(tail, 1, sizeof tail - 1, f);
    tail[n] = 0;
    fclose(f);
    char *last_nl = strrchr(tail, '\n');
    if (!last_nl) return false;
    *last_nl = 0;
    char *line = strrchr(tail, '\n');
    return list_line(line ? line + 1 : tail, out);
}

// anchor.txt in `dir`: the wall-clock us of the run's first frame. 0 when it isn't there yet or isn't a time. A
// video run's frame rate follows it, put in `fps` (0 when there's none, as in a webcam run's).
static i64 run_anchor(const Path &dir, i32 *fps = 0)
{
    if (fps) *fps = 0;
    char text[64] = {};
    FILE *f = _wfopen(path_join(dir, L"anchor.txt").s, L"rb");
    if (!f) return 0;
    text[fread(text, 1, sizeof text - 1, f)] = 0;
    fclose(f);
    char *s = trim(text), *end = 0;
    i64 us = strtoll(s, &end, 10);
    if (end == s || us <= 0) return 0;
    if (fps) {
        long n = strtol(end, 0, 10);
        *fps = n > 0 && n <= 1000 ? (i32)n : 0;
    }
    return us;
}
