// Editor: trim, zoom and colour keyframes and track volumes for one saved clip or session, then Keep or Share.
//
// An edit never touches the original. It's a small text file, Data\<name>.rkdr, written whenever a
// change settles (a slider let go, a key pressed), so it's there next time the file is opened. Keep and Share go
// through the save queue (save.cpp, edit_run); a finished Share is put on the clipboard as a file.
//
// The preview plays the clip with each audio track at its own volume (player.cpp), so mutes and volumes are heard
// as they're set.

// The tracks that can be edited: in Rekodr's files the first track is a Mix of the others, so it's left out
// (Keep and Share rebuild it), and so are a mic's raw track and the extra mics, which Keep writes as they are.
static i32 ed_tracks(const MediaInfo &m, i32 *out, i32 cap)
{
    i32 n = 0;
    for (i32 t = edit_has_mix(m) ? 1 : 0; t < m.track_count && t < MEDIA_MAX_TRACKS && n < cap; t++)
        if (!track_is_spare(m, t)) out[n++] = t;
    return n;
}

// Advanced editing lives in adv_editor.cpp; these are called from the shared editor code before it.
static bool adv_on() { return g_app.editor.edit.mode == EDIT_ADVANCED; }
static void adv_seek(f64 u);
static void adv_toggle();
static void adv_apply_volumes();
static void adv_resync();
static void adv_cam_close();
static bool adv_selected(u16 id);

static bool edit_is_default(const EditRecord &e)
{
    if (e.mode == EDIT_ADVANCED) return false;
    if (e.piece_count || e.key_count || e.fade_in > 0 || e.fade_out > 0) return false;
    for (i32 t = 0; t <= EDIT_MASTER; t++)
        if (e.muted[t] || e.boost[t] != 0 || e.vol_count[t]) return false;
    for (i32 c = 0; c < EDIT_COLORS; c++)
        if (e.color_count[c]) return false;
    return !e.layer_on_count && !e.height;
}

// The layers switched on, a line each: layer = <name>
static void edit_write_layers(FILE *f, const EditRecord &e)
{
    for (i32 i = 0; i < e.layer_on_count; i++) fprintf(f, "layer = %s\n", e.layer_on[i]);
}

// An edit is kept in the clip's file (clipfile.cpp), plain text: its first line names the format and its version,
// EDIT_FORMAT, then a "key = value" line for each piece, key, volume and item (edit_write), beside the notes.
static const char *const EDIT_FORMAT = CLIP_FORMAT;

// Reads `file` into e. A file whose first line isn't EDIT_FORMAT gives an empty edit, unless `bare` (a file from
// before the format had a name, which edit_files_migrate reads once). False when the file couldn't be opened or read
// to its end.
static bool edit_parse(const Path &file, EditRecord *e, bool bare)
{
    *e = {};
    FILE *f = _wfopen(file.s, L"rb");
    if (!f) return false;
    static thread_local char line[16 * 1024]; // a note's line (a comment) can be long
    if (!bare) {
        if (!fgets(line, sizeof line, f) || strcmp(trim(line), EDIT_FORMAT)) {
            log_line("editor: an edit file isn't %s: left as it is", EDIT_FORMAT);
            bool read = !ferror(f);
            fclose(f);
            return read;
        }
    }
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = trim(line), *v = trim(eq + 1);
        if (clipfile_note_key(k, strlen(k))) continue; // the notes' (clipfile.cpp)
        if (!strcmp(k, "height")) {
            e->height = save_h_valid(atoi(v));
        } else if (!strcmp(k, "mode")) {
            e->mode = !strcmp(v, "advanced") ? EDIT_ADVANCED : EDIT_SIMPLE;
        } else if (!strcmp(k, "layer")) {
            if (e->layer_on_count < LAYER_MAX && layer_name_ok(v) && !layer_switched_on(e->layer_on, e->layer_on_count, v))
                str_set(e->layer_on[e->layer_on_count++], v);
        } else if (!strcmp(k, "item") && e->item_count < EDIT_MAX_ITEMS) {
            // id track start from to link, then fade in, fade out and crossfade, then the webcam's x y and width
            EditItem it = {};
            i32 id = 0, track = 0, link = 0;
            if (sscanf_s(v, "%d %d %lf %lf %lf %d %f %f %f %f %f %f", &id, &track, &it.start, &it.from, &it.to, &link,
                         &it.fade_in, &it.fade_out, &it.cross, &it.cam_x, &it.cam_y, &it.cam_w) < 6 ||
                id <= 0 || id > 65535 || track < 0 || track > EDIT_CAM_TRACK || link < 0 || link > 65535 ||
                it.to <= it.from)
                continue;
            it.id = (u16)id, it.track = (u8)track, it.link = (u16)link;
            it.fade_in = ImMax(it.fade_in, 0.f), it.fade_out = ImMax(it.fade_out, 0.f), it.cross = ImMax(it.cross, 0.f);
            if (it.track == EDIT_CAM_TRACK) {
                it.cam_w = ImClamp(it.cam_w, CAM_MIN_W, 1.f);
                it.cam_x = ImClamp(it.cam_x, 0.f, 1.f), it.cam_y = ImClamp(it.cam_y, 0.f, 1.f);
            } else it.cam_x = it.cam_y = it.cam_w = 0;
            e->items[e->item_count++] = it;
        } else if (!strcmp(k, "ikey")) {
            // item, then z time zoom x y ease, or b, c, s or v (a colour or the volume) time value ease
            ItemKey q = {};
            i32 id = 0, ease = EASE_LINEAR;
            char what = 0;
            i32 got = sscanf_s(v, "%d %c %lf %lf", &id, &what, 1, &q.t, &q.v);
            const char *kinds = "zbcsv", *at = what ? strchr(kinds, what) : 0;
            if (got < 4 || !at || id <= 0 || id > 65535) continue;
            q.item = (u16)id, q.what = (u8)(at - kinds);
            const char *rest = v;
            for (i32 skip = 0; skip < 4 && *rest; skip++) { // past the four read
                while (*rest && *rest != ' ') rest++;
                while (*rest == ' ') rest++;
            }
            if (q.what == IKEY_ZOOM) {
                if (sscanf_s(rest, "%lf %lf %d", &q.x, &q.y, &ease) < 2) continue;
                q.v = q.v < 1 ? 1 : q.v > 4 ? 4 : q.v;
            } else {
                sscanf_s(rest, "%d", &ease);
                q.v = q.v < 0 ? 0 : q.v > 2 ? 2 : q.v;
            }
            q.ease = (u8)(ease >= 0 && ease < EASE_COUNT ? ease : EASE_LINEAR);
            ikey_add(e, q);
        } else if (!strcmp(k, "piece") && e->piece_count < EDIT_MAX_PIECES) { // from to, then f or x and a length
            EditPiece p = {};
            char kind = 0;
            if (sscanf_s(v, "%lf %lf %c %f", &p.from, &p.to, &kind, 1, &p.trans_len) < 2 || p.to <= p.from) continue;
            p.trans = (u8)(kind == 'f' ? TRANS_FADE : kind == 'x' ? TRANS_CROSS : TRANS_CUT);
            if (p.trans == TRANS_CUT || p.trans_len <= 0) p.trans = TRANS_CUT, p.trans_len = 0;
            e->pieces[e->piece_count++] = p;
        } else if (!strcmp(k, "fade")) { // in out
            sscanf_s(v, "%f %f", &e->fade_in, &e->fade_out);
            e->fade_in = e->fade_in > 0 ? e->fade_in : 0;
            e->fade_out = e->fade_out > 0 ? e->fade_out : 0;
        } else if (!strcmp(k, "key") && e->key_count < EDIT_MAX_KEYS) {
            ZoomKey z = {};
            i32 ease = EASE_SMOOTH;
            if (sscanf_s(v, "%lf %lf %lf %lf %d", &z.t, &z.z, &z.x, &z.y, &ease) == 5) {
                z.ease = (u8)(ease >= 0 && ease < EASE_COUNT ? ease : EASE_SMOOTH);
                e->keys[e->key_count++] = z;
            }
        } else if (!strcmp(k, "ckey")) { // b, c or s, then time value ease
            i32 c = *v == 'b' ? COLOR_BRIGHTNESS : *v == 'c' ? COLOR_CONTRAST : *v == 's' ? COLOR_SATURATION : -1;
            VolKey ck = {};
            i32 ease = EASE_LINEAR;
            if (c < 0 || e->color_count[c] >= EDIT_MAX_VOL_KEYS || sscanf_s(v + 1, "%lf %f %d", &ck.t, &ck.v, &ease) < 2) continue;
            ck.v = ck.v < 0 ? 0 : ck.v > 2 ? 2 : ck.v;
            ck.ease = (u8)(ease >= 0 && ease < EASE_COUNT ? ease : EASE_LINEAR);
            i32 n = e->color_count[c], at = n;
            while (at > 0 && e->color[c][at - 1].t > ck.t) at--;
            memmove(e->color[c] + at + 1, e->color[c] + at, (n - at) * sizeof ck);
            e->color[c][at] = ck;
            e->color_count[c] = n + 1;
        } else if (!strcmp(k, "volume") || !strcmp(k, "vkey")) {
            // The track's number, or "m" for the whole mix.
            i32 t = *v == 'm' ? EDIT_MASTER : atoi(v);
            while (*v && *v != ' ') v++;
            if (t < 0 || t > EDIT_MASTER) continue;
            if (!strcmp(k, "volume")) {
                i32 muted = 0;
                f32 vol = 1;
                if (sscanf_s(v, "%f %d", &vol, &muted) >= 1) {
                    e->boost[t] = vol - 1;
                    e->muted[t] = muted != 0;
                }
            } else if (e->vol_count[t] < EDIT_MAX_VOL_KEYS) {
                VolKey vk = {};
                i32 ease = EASE_LINEAR;
                if (sscanf_s(v, "%lf %f %d", &vk.t, &vk.v, &ease) >= 2) {
                    vk.v = vk.v < 0 ? 0 : vk.v > 2 ? 2 : vk.v;
                    vk.ease = (u8)(ease >= 0 && ease < EASE_COUNT ? ease : EASE_LINEAR);
                    i32 n = e->vol_count[t], at = n;
                    while (at > 0 && e->vol[t][at - 1].t > vk.t) at--; // kept sorted whatever the file's order
                    memmove(e->vol[t] + at + 1, e->vol[t] + at, (n - at) * sizeof vk);
                    e->vol[t][at] = vk;
                    e->vol_count[t] = n + 1;
                }
            }
        }
    }
    bool read = !ferror(f);
    fclose(f);
    return read;
}

// The edit in `file`, an empty one when there is no file. False, with an empty one, when the file is there but couldn't
// be read to its end: it must not be written over then.
static bool edit_read(const Path &file, EditRecord *e)
{
    if (!(g_read_fail && g_read_fail(file.s, 0)) && edit_parse(file, e, false)) return true;
    bool missing = clipfile_missing(file);
    *e = {};
    return missing;
}

// Writes the edit into the clip's file, its notes kept as they are (clipfile.cpp). A default edit leaves the notes
// alone, and no file when there are none. False when it couldn't be written: the file is then as it was.
static bool edit_write_body(const Path &file, const EditRecord &e);
static bool edit_write(const Path &file, const EditRecord &e)
{
    AcquireSRWLockExclusive(&g_clipfile_lock);
    bool ok = edit_write_body(file, e);
    ReleaseSRWLockExclusive(&g_clipfile_lock);
    return ok;
}

static bool edit_write_body(const Path &file, const EditRecord &e)
{
    static char notes[64 * 1024];
    if (!clipfile_read_part(file, true, notes, sizeof notes)) {
        log_line("editor: the clip's file couldn't be read, or its notes are too long to keep: the edit isn't written");
        return false;
    }
    if (edit_is_default(e)) return clipfile_write(file, notes, ""); // nothing to remember but the notes
    Path dir = file;
    wchar_t *slash = wcsrchr(dir.s, L'\\');
    if (slash) *slash = 0;
    SHCreateDirectoryExW(0, dir.s, 0);
    FILE *f = file_new(file);
    if (!f) return false;
    fprintf(f, "%s\n%s", EDIT_FORMAT, notes);
    if (e.mode == EDIT_ADVANCED) {
        fprintf(f, "mode = advanced\n"
                   "# Rekodr edit, Advanced: items (id track start from to link, then fade in, fade out and crossfade\n"
                   "# from the item before, seconds, then the webcam's centre x y and width as parts of the picture;\n"
                   "# track 0 the picture, 1 + n audio track n, 33 the webcam; start on the sequence,\n"
                   "# from and to in the video), item keys (item z time zoom x y ease, or item b, c, s or v for\n"
                   "# brightness, contrast, saturation or volume, then time value ease; times in the video),\n"
                   "# muted tracks (volume = track 1 1); eases 0 linear 1 smooth 2 in 3 out 4 hold\n");
        for (i32 i = 0; i < e.item_count; i++) {
            const EditItem &it = e.items[i];
            fprintf(f, "item = %d %d %.3f %.3f %.3f %d %.3f %.3f %.3f %.4f %.4f %.4f\n", it.id, it.track, it.start, it.from,
                    it.to, it.link, it.fade_in, it.fade_out, it.cross, it.cam_x, it.cam_y, it.cam_w);
        }
        for (i32 k = 0; k < e.ikey_count; k++) {
            const ItemKey &q = e.ikeys[k];
            if (q.what == IKEY_ZOOM)
                fprintf(f, "ikey = %d z %.3f %.3f %.4f %.4f %d\n", q.item, q.t, q.v, q.x, q.y, q.ease);
            else fprintf(f, "ikey = %d %c %.3f %.3f %d\n", q.item, "zbcsv"[q.what], q.t, q.v, q.ease);
        }
        for (i32 t = 0; t < MEDIA_MAX_TRACKS; t++)
            if (e.muted[t]) fprintf(f, "volume = %d 1 1\n", t);
        edit_write_layers(f, e);
        if (e.height) fprintf(f, "height = %d\n", e.height);
        return file_new_done(f, file);
    }
    fprintf(f, "# Rekodr edit: pieces kept in the order they play (from to, seconds; then f fade or x crossfade and\n"
               "# its length when the piece before goes into it that way), fades from and to black (in out, seconds),\n"
               "# zoom keys (time zoom x y ease), volumes (track volume muted), volume keys (track time volume ease);\n"
               "# track m is the whole mix;\n"
               "# colour keys (b brightness, c contrast or s saturation, time value ease; 1 = as recorded);\n"
               "# eases 0 linear 1 smooth 2 in 3 out 4 hold\n");
    for (i32 i = 0; i < e.piece_count; i++) {
        const EditPiece &p = e.pieces[i];
        if (i && p.trans != TRANS_CUT) fprintf(f, "piece = %.3f %.3f %c %.3f\n", p.from, p.to, p.trans == TRANS_FADE ? 'f' : 'x', p.trans_len);
        else fprintf(f, "piece = %.3f %.3f\n", p.from, p.to);
    }
    if (e.fade_in > 0 || e.fade_out > 0) fprintf(f, "fade = %.3f %.3f\n", e.fade_in, e.fade_out);
    for (i32 k = 0; k < e.key_count; k++)
        fprintf(f, "key = %.3f %.3f %.4f %.4f %d\n", e.keys[k].t, e.keys[k].z, e.keys[k].x, e.keys[k].y, e.keys[k].ease);
    for (i32 t = 0; t <= EDIT_MASTER; t++) {
        char id[8];
        if (t == EDIT_MASTER) str_set(id, "m");
        else snprintf(id, sizeof id, "%d", t);
        if (e.muted[t] || e.boost[t] != 0) fprintf(f, "volume = %s %.3f %d\n", id, 1 + e.boost[t], e.muted[t] ? 1 : 0);
        for (i32 k = 0; k < e.vol_count[t]; k++)
            fprintf(f, "vkey = %s %.3f %.3f %d\n", id, e.vol[t][k].t, e.vol[t][k].v, e.vol[t][k].ease);
    }
    for (i32 c = 0; c < EDIT_COLORS; c++)
        for (i32 k = 0; k < e.color_count[c]; k++)
            fprintf(f, "ckey = %c %.3f %.3f %d\n", "bcs"[c], e.color[c][k].t, e.color[c][k].v, e.color[c][k].ease);
    edit_write_layers(f, e);
    if (e.height) fprintf(f, "height = %d\n", e.height);
    return file_new_done(f, file);
}

// Whether `a` was written after `b`; false when either isn't there
static bool file_newer(const Path &a, const Path &b)
{
    WIN32_FILE_ATTRIBUTE_DATA fa, fb;
    return GetFileAttributesExW(a.s, GetFileExInfoStandard, &fa) &&
           GetFileAttributesExW(b.s, GetFileExInfoStandard, &fb) &&
           CompareFileTime(&fa.ftLastWriteTime, &fb.ftLastWriteTime) > 0;
}

// Each <name>.edit.txt in the Data folder `data` rewritten as <name>.rkdr, and the old file deleted once it was
// read whole and the .rkdr is there (or the edit was empty). One that couldn't be read or written stays, for the next
// try. The library runs it before each scan, so everything that looks for an edit finds the .rkdr. Where both are
// there, the old file's edit goes into the .rkdr when that has none or is the older of the two (an edit made in an
// older version since), the notes kept; else the .rkdr's edit stays. How many old files went.
static i32 edit_files_migrate(const Path &data)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(data, L"*.edit.txt").s, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    i32 n = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        Path old = path_join(data, fd.cFileName), to = old;
        wcscpy(to.s + wcslen(to.s) - 9, L".rkdr"); // over ".edit.txt"
        static EditRecord e;
        static char have[256 * 1024];
        bool done = false, there = path_is_file(to.s);
        if (!there || (clipfile_read_part(to, false, have, sizeof have) && (!have[0] || file_newer(old, to))))
            done = edit_parse(old, &e, true) && (edit_is_default(e) || edit_write(to, e));
        else done = have[0] != 0; // a .rkdr that couldn't be read leaves the old file for the next try
        if (!done) log_line("editor: couldn't rewrite an edit file as .rkdr: it stays for the next try");
        else if (delete_file(old.s)) n++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (n) log_line("editor: %d edit files are .rkdr now", n);
    return n;
}

// The zoom at `t`: eased between keys with smoothstep, the same curve the render uses.
// In Advanced, the zoom of the picture item at the playhead (none over a gap); `t` is in the file either way.
static void zoom_at(const EditRecord &e, f64 t, f64 *z, f64 *x, f64 *y)
{
    if (e.mode == EDIT_ADVANCED) {
        i32 v = item_at(e, 0, g_app.editor.adv_u);
        if (v >= 0) item_zoom_at(e, e.items[v].id, t, z, x, y);
        else *z = 1, *x = *y = 0.5;
        return;
    }
    zoom_keys_at(e.keys, e.key_count, t, z, x, y);
}

static void zoom_uv(const EditRecord &e, f64 t, ImVec2 *uv0, ImVec2 *uv1)
{
    f64 z, cx, cy;
    zoom_at(e, t, &z, &cx, &cy);
    f64 w = 1 / z;
    f64 ox = cx - w / 2, oy = cy - w / 2;
    ox = ox < 0 ? 0 : ox > 1 - w ? 1 - w : ox;
    oy = oy < 0 ? 0 : oy > 1 - w ? 1 - w : oy;
    *uv0 = ImVec2((f32)ox, (f32)oy);
    *uv1 = ImVec2((f32)(ox + w), (f32)(oy + w));
}

// Lanes: the zoom keys (lane 0), each volume slot's keys (lane 1 + slot) and each colour's (ED_COLOR + colour) read
// and written alike, so the timeline's selecting, dragging, eases, copy and paste work the same on all of them.
// Values are a zoom (1..4), or a volume or a colour (0..2, 1 = as recorded).
struct LaneKey {
    f64 t, v, x, y; // x, y: a zoom key's aim
    u8  ease;
};

static bool ln_is_volume(i32 l) { return l >= 1 && l <= 1 + EDIT_MASTER; }
static const char *const COLOR_NAMES[EDIT_COLORS] = {"Brightness", "Contrast", "Saturation"};
// A volume or colour lane's keys and their count (l != 0).
static VolKey *ln_levels(EditRecord &e, i32 l) { return l >= ED_COLOR ? e.color[l - ED_COLOR] : e.vol[l - 1]; }
static const VolKey *ln_levels(const EditRecord &e, i32 l) { return l >= ED_COLOR ? e.color[l - ED_COLOR] : e.vol[l - 1]; }
static i32 &ln_level_count(EditRecord &e, i32 l) { return l >= ED_COLOR ? e.color_count[l - ED_COLOR] : e.vol_count[l - 1]; }
static i32 ln_count(const EditRecord &e, i32 l)
{
    return !l ? e.key_count : l >= ED_COLOR ? e.color_count[l - ED_COLOR] : e.vol_count[l - 1];
}
static i32 ln_cap(i32 l) { return l ? EDIT_MAX_VOL_KEYS : EDIT_MAX_KEYS; }
static f64 ln_lo(i32 l) { return l ? 0 : 1; }
static f64 ln_hi(i32 l) { return l ? 2 : 4; }

static LaneKey ln_get(const EditRecord &e, i32 l, i32 k)
{
    LaneKey q = {};
    if (l) {
        const VolKey &v = ln_levels(e, l)[k];
        q.t = v.t;
        q.v = v.v;
        q.x = q.y = 0.5;
        q.ease = v.ease;
    } else {
        const ZoomKey &z = e.keys[k];
        q.t = z.t;
        q.v = z.z;
        q.x = z.x;
        q.y = z.y;
        q.ease = z.ease;
    }
    return q;
}

static void ln_put(EditRecord &e, i32 l, i32 k, const LaneKey &q)
{
    if (l) {
        VolKey &v = ln_levels(e, l)[k];
        v.t = q.t;
        v.v = (f32)q.v;
        v.ease = q.ease;
    } else {
        ZoomKey &z = e.keys[k];
        z.t = q.t;
        z.z = q.v;
        z.x = q.x;
        z.y = q.y;
        z.ease = q.ease;
    }
}

static f64 ln_value_at(const EditRecord &e, i32 l, f64 t)
{
    if (l >= ED_COLOR) return color_at(e, l - ED_COLOR, t);
    if (l) return vol_at(e, l - 1, t);
    f64 z, x, y;
    zoom_at(e, t, &z, &x, &y);
    return z;
}

// A selection is a bit per key; these keep it on the same keys as one is put in or taken out at i.
static u64 bits_insert(u64 m, i32 i)
{
    u64 low = m & ((1ull << i) - 1);
    return low | ((m & ~low) << 1);
}

static u64 bits_erase(u64 m, i32 i)
{
    u64 low = m & ((1ull << i) - 1);
    return low | (i < 63 ? (m >> (i + 1)) << i : 0);
}

static u64 bits_all(i32 n) { return n >= 64 ? ~0ull : (1ull << n) - 1; }

// Puts a key in its place by time (after any at the same time). Returns where, or -1 when the lane is full.
static i32 ln_insert(EditRecord &e, i32 l, const LaneKey &q, u64 *sel)
{
    i32 n = ln_count(e, l);
    if (n >= ln_cap(l)) return -1;
    i32 at = n;
    while (at > 0 && ln_get(e, l, at - 1).t > q.t) at--;
    if (l) {
        memmove(ln_levels(e, l) + at + 1, ln_levels(e, l) + at, (n - at) * sizeof(VolKey));
        ln_level_count(e, l)++;
    } else {
        memmove(e.keys + at + 1, e.keys + at, (n - at) * sizeof(ZoomKey));
        e.key_count++;
    }
    ln_put(e, l, at, q);
    if (sel) *sel = bits_insert(*sel, at);
    return at;
}

static void ln_erase(EditRecord &e, i32 l, i32 k, u64 *sel)
{
    i32 n = ln_count(e, l);
    if (k < 0 || k >= n) return;
    if (l) {
        memmove(ln_levels(e, l) + k, ln_levels(e, l) + k + 1, (n - k - 1) * sizeof(VolKey));
        ln_level_count(e, l)--;
    } else {
        memmove(e.keys + k, e.keys + k + 1, (n - k - 1) * sizeof(ZoomKey));
        e.key_count--;
    }
    if (sel) *sel = bits_erase(*sel, k);
}

// Back in time order after keys were moved, the selection going with them.
static void ln_sort(EditRecord &e, i32 l, u64 *sel)
{
    i32 n = ln_count(e, l);
    for (i32 i = 1; i < n; i++) {
        LaneKey q = ln_get(e, l, i);
        u64 bit = (*sel >> i) & 1;
        i32 j = i;
        for (; j > 0; j--) {
            LaneKey b = ln_get(e, l, j - 1);
            if (b.t <= q.t) break;
            ln_put(e, l, j, b);
            *sel = (*sel & ~(1ull << j)) | (((*sel >> (j - 1)) & 1) << j);
        }
        ln_put(e, l, j, q);
        *sel = (*sel & ~(1ull << j)) | (bit << j);
    }
}

static f64 ed_duration()
{
    Editor &ed = g_app.editor;
    return ed.player.duration > 0 ? ed.player.duration : ed.item.info.duration;
}

// Opens the editor's player on the clip at `at`
static void ed_player_open(Player *p, f64 at) { player_open(p, g_app.editor.path, at, false); }

// The trim in and out: the first piece's start and end.
static f64 ed_in()
{
    EditPiece p[EDIT_MAX_PIECES];
    pieces_of(g_app.editor.edit, ed_duration(), p);
    return p[0].from;
}

static f64 ed_out()
{
    EditPiece p[EDIT_MAX_PIECES];
    pieces_of(g_app.editor.edit, ed_duration(), p);
    return p[0].to;
}

static void ed_set_trim(f64 a, f64 z)
{
    Editor &ed = g_app.editor;
    EditPiece p = {a < 0 ? 0 : a, z};
    pieces_store(&ed.edit, &p, 1, ed_duration());
    ed.dirty = true;
}

static void ed_clear_trim()
{
    Editor &ed = g_app.editor;
    ed.edit.piece_count = 0;
    ed.dirty = true;
}

static f64 ed_frame()
{
    f64 fps = g_app.editor.item.info.fps;
    return 1 / (fps > 1 ? fps : 60);
}

// Shared by the Simple and Advanced editors.
// How near a key must be to a time to be the key there: half a frame and a bit
static f64 ed_key_tol() { return ed_frame() / 2 + 0.01; }

// A key dragged to `t`: onto a frame, and with `catches` (Shift) caught by the playhead `at` within 8 px
static f64 ed_key_time(f64 t, f64 at, f32 px_per_s, bool catches)
{
    f64 fr = ed_frame(), nt = floor(t / fr + 0.5) * fr;
    return catches && fabs(nt - at) * px_per_s < kit_px(8) ? at : nt;
}

// Track t's volume as last handed to its engine, kept when it changed: false when it hasn't, which is most frames
// The next stop for a jump: `u` in place of *best when it's nearer `at` going `dir`, more than `eps` past it
static void ed_stop_take(f64 *best, f64 u, f64 at, i32 dir, f64 eps)
{
    if (u >= 0 && (dir > 0 ? u > at + eps && u < *best : u < at - eps && u > *best)) *best = u;
}

// The timeline's axis. With more than one piece it's the pieces joined in the order they play ("output time", u);
// otherwise it's the file's own time. Keys and pieces are kept in the file's time (t).
static bool ed_joined() { return g_app.editor.edit.piece_count > 1; }

static f64 ed_axis_len()
{
    if (adv_on()) return ImMax(adv_len(g_app.editor.edit), ed_duration());
    return ed_joined() ? pieces_len(g_app.editor.edit, ed_duration()) : ed_duration();
}

// A moment in the file on the axis; -1 when it's cut out.
static f64 ed_u(f64 t)
{
    if (!ed_joined()) return t;
    f64 u;
    return piece_out(g_app.editor.edit, ed_duration(), t, &u) ? u : -1;
}

// A place on the axis as a moment in the file.
static f64 ed_s(f64 u) { return ed_joined() ? piece_src(g_app.editor.edit, ed_duration(), u) : u; }

// The playhead on the axis, in the piece it's playing: a piece's end that's also another one's start stays where
// it was reached.
static f64 ed_play_u()
{
    Editor &ed = g_app.editor;
    if (adv_on()) return ed.adv_u;
    f64 pos = ed.player.pos;
    if (!ed_joined()) return pos;
    EditPiece pc[EDIT_MAX_PIECES];
    i32 np = pieces_of(ed.edit, ed_duration(), pc), i = ed.play_piece;
    if (i >= 0 && i < np && pos >= pc[i].from - 0.001 && pos <= pc[i].to + 0.001) {
        f64 d = pos - pc[i].from, len = pc[i].to - pc[i].from;
        return piece_start(ed.edit, ed_duration(), i) + (d < 0 ? 0 : d > len ? len : d);
    }
    f64 u = ed_u(pos);
    return u >= 0 ? u : 0;
}

// Moves the playhead to a place on the axis.
static void ed_seek_u(f64 u)
{
    Editor &ed = g_app.editor;
    if (adv_on()) return adv_seek(u);
    if (ed_joined()) player_seek(&ed.player, piece_src(ed.edit, ed_duration(), u, &ed.play_piece));
    else player_seek(&ed.player, u);
}

// The key on lane l at t (within half a frame), or -1.
static i32 ln_key_at(const EditRecord &e, i32 l, f64 t)
{
    f64 tol = ed_key_tol();
    for (i32 k = 0; k < ln_count(e, l); k++) {
        f64 kt = ln_get(e, l, k).t;
        if (kt > t - tol && kt < t + tol) return k;
    }
    return -1;
}

static i32 ed_key_at(f64 t) { return ln_key_at(g_app.editor.edit, 0, t); }

// A key on lane l at t with value v (a zoom key aims where the zoom aims there now). Returns its index, or -1 if
// the lane is full.
static i32 ed_put_key(i32 l, f64 t, f64 v)
{
    Editor &ed = g_app.editor;
    LaneKey q = {};
    q.t = t;
    q.v = v;
    q.x = q.y = 0.5;
    q.ease = l ? EASE_LINEAR : EASE_SMOOTH;
    if (!l) {
        f64 z;
        zoom_at(ed.edit, t, &z, &q.x, &q.y);
    }
    i32 k = ln_insert(ed.edit, l, q, &ed.sel[l]);
    if (k >= 0) ed.dirty = true;
    return k;
}

// A zoom key at `t` holding the zoom as it is there now. Returns its index, or -1 if there's no room.
static i32 ed_add_key(f64 t)
{
    Editor &ed = g_app.editor;
    i32 k = ed_key_at(t);
    if (k >= 0) return k;
    return ed_put_key(0, t, ln_value_at(ed.edit, 0, t));
}

static void ed_delete_key(i32 k)
{
    Editor &ed = g_app.editor;
    if (k < 0 || k >= ed.edit.key_count) return;
    ln_erase(ed.edit, 0, k, &ed.sel[0]);
    ed.dirty = true;
}

// The piece the playhead is in.
static i32 ed_play_piece() { return ed_joined() ? g_app.editor.play_piece : 0; }

static void ed_apply_volumes()
{
    Editor &ed = g_app.editor;
    Player &p = ed.player;
    if (!p.loaded) return;
    if (adv_on()) return adv_apply_volumes();
    i32 tracks[MEDIA_MAX_TRACKS];
    i32 n = ed_tracks(ed.item.info, tracks, MEDIA_MAX_TRACKS);
    // At the playhead: each track's volume times the whole mix's; the tracks not in the edit (the Mix beside its
    // parts) silent
    f64 master = vol_heard(ed.edit, EDIT_MASTER, p.pos) * fade_gain(ed.edit, ed_duration(), ed_play_piece(), p.pos);
    f32 g[MEDIA_MAX_TRACKS] = {};
    for (i32 i = 0; i < n; i++) {
        i32 t = tracks[i];
        g[t] = (f32)(vol_heard(ed.edit, t, p.pos) * master) * play_volume(); // the playback volume: listening only
        if (ed.solo >= 0 && t != ed.solo) g[t] = 0;
    }
    for (i32 t = 0; t < p.audio_count; t++) player_gain(&p, t, g[t]);
}

static void toast_notice(const char *title, const char *text, bool failed); // toast.cpp

// Writes the edit when it changed. One that can't be written stays unsaved, and the player is told once; it's tried
// again at the next change, at a button that saves, when the clip is closed, when one is opened and as Rekodr quits,
// one try each. Once the clip is closed, only while its footage is still there (it may have been renamed or deleted).
static void ed_save_record()
{
    Editor &ed = g_app.editor;
    if (!ed.dirty || !ed.item.name[0]) return;
    if (!ed.open && !path_is_file(ed.path.s)) return;
    if (edit_write(lib_edit_path(ed.item), ed.edit)) {
        if (ed.save_told) log_line("editor: the edit of %s is saved now", log_tag(ed.item.name).s);
        ed.dirty = ed.save_wait = ed.save_told = false;
        r2_clip_edited(ed.item.key); // its links play the old cut until they get this one (oldlinks.cpp)
        return;
    }
    ed.save_wait = true;
    if (ed.save_told) return;
    ed.save_told = true;
    log_line("editor: the edit of %s couldn't be saved: it's kept to try again", log_tag(ed.item.name).s);
    if (!g_app.quitting) toast_notice("Edit not saved", "The save drive is full or can't be written to", true);
}

static void ed_update_link();
static const u32 ED_READ_MS = 300; // how long what the player asked for tries to read an edit

// edit_read, tried again for up to `ms` while the file is there but can't be read
static bool edit_read_wait(const Path &file, EditRecord *e, u32 ms)
{
    for (u64 until = GetTickCount64() + ms; !edit_read(file, e); Sleep(25))
        if (GetTickCount64() >= until) return false;
    return true;
}

// The edit kept in `file` as it is now: the editor's, when it has changes of that clip not saved yet, else
// edit_read_wait's
static bool edit_now(const Path &file, EditRecord *e, u32 ms)
{
    const Editor &ed = g_app.editor;
    if (!ed.dirty || !ed.item.name[0] || _wcsicmp(lib_edit_path(ed.item).s, file.s)) return edit_read_wait(file, e, ms);
    *e = ed.edit;
    return true;
}

// The edit of `item`, about to be opened, into ed.edit: the one still unsaved when it's the clip that was open last,
// else its file's. False, with nothing changed, when that file is there but can't be read, after a few tries: an
// empty edit would be saved over it at the first change. The clip being left has its link updated first.
static bool ed_load_edit(const LibItem &item)
{
    Editor &ed = g_app.editor;
    Path file = lib_edit_path(item);
    bool unsaved = ed.dirty && ed.item.key == item.key && !_wcsicmp(lib_edit_path(ed.item).s, file.s);
    static EditRecord e;
    if (!unsaved && !edit_read_wait(file, &e, ED_READ_MS)) return false;
    ed_update_link();
    if (unsaved) return true;
    ed.edit = e;
    ed.dirty = ed.save_wait = ed.save_told = false;
    return true;
}

// Recent shares: the cache's Share copies, last shared first. Copies not shared for share_keep_days are cleared;
// copying one again counts as sharing it (ed_share_touch).
static void editor_refresh_shares()
{
    Editor &ed = g_app.editor;
    ed.share_count = 0;
    Path dir = cache_path(CACHE_SHARES);
    i64 keep_us = (i64)(g_app.config.share_keep_days * 86400.0 * 1e6), now = now_us();
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW(path_join(dir, L"*.mp4").s, &f);
    if (h == INVALID_HANDLE_VALUE) return;
    i32 cleared = 0;
    do {
        if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        i64 mt = filetime_to_us(f.ftLastWriteTime);
        if (keep_us > 0 && now - mt > keep_us) {
            if (DeleteFileW(path_join(dir, f.cFileName).s)) cleared++;
            continue;
        }
        ShareFile s = {};
        wide_to_utf8(f.cFileName, s.name, sizeof s.name);
        s.mtime_us = mt;
        s.size = ((u64)f.nFileSizeHigh << 32) | f.nFileSizeLow;
        // Newest first, keeping the newest 64.
        i32 at = 0;
        while (at < ed.share_count && ed.shares[at].mtime_us >= mt) at++;
        if (at >= COUNT(ed.shares)) continue;
        i32 n = ed.share_count < COUNT(ed.shares) ? ed.share_count : COUNT(ed.shares) - 1;
        memmove(ed.shares + at + 1, ed.shares + at, (n - at) * sizeof s);
        ed.shares[at] = s;
        ed.share_count = n + 1;
    } while (FindNextFileW(h, &f));
    FindClose(h);
    if (cleared) log_line("editor: cleared %d share copies older than %g days", cleared, g_app.config.share_keep_days);
}

// A share copy copied again was shared just now: its time is moved up, so it stays share_keep_days from today.
static void ed_share_touch(const wchar_t *path)
{
    Path dir = cache_path(CACHE_SHARES), file = {};
    size_t n = wcslen(dir.s);
    if (_wcsnicmp(path, dir.s, n) || path[n] != L'\\') return;
    swprintf(file.s, MAX_PATH, L"%s", path);
    cache_touch(file);
    editor_refresh_shares();
}

static MediaInfo ed_share_info();

// What a link of the clip is called: the name typed for it, else the one the clip goes by
static const char *ed_link_title()
{
    const Editor &ed = g_app.editor;
    return ed.out_name[0] && strcmp(ed.out_name, ed.item.name) ? ed.out_name : lib_own_name(ed.item);
}

// The clip being left was edited: a bucket link of it that plays gets the new cut (share_update_link).
static void ed_update_link()
{
    Editor &ed = g_app.editor;
    if (!ed.open || !ed.item.name[0] || !memcmp(&ed.at_open, &ed.edit, sizeof ed.edit)) return;
    const char *title = ed_link_title();
    if (share_update_link(ed.path.s, ed_share_info(), &ed.edit, title, ed.item.info.game, ed.item.key))
        log_line("editor: %s was edited: its link gets the new cut", log_tag(ed.item.name).s);
}

// A marker as an export carries it: where it is in the video and how long it runs (0 for a moment), its colour (an
// index into MARKER_COLOURS), its name, and as the Timeline draws it, its icon (an EvIcon, 0 for a plain diamond) and
// how much it matters in a crowd (tl_mark_rank). One from the buffer also keeps when it was (t_us, 0 for a chapter
// or a span) and its detail, for its note.
struct ClipMark {
    f64  at, len;
    u8   colour;
    char name[256];
    u8   icon, rank;
    i64  t_us;
    char detail[256];
    bool in_xmp; // the MP4 carries it as XMP too, which Premiere shows on the clip itself
};

static i32 clip_marks(const Path &video, ClipMark *out, i32 cap);
static u8   evi_marker_icon(const char *detail); // evicons.cpp
// timeline.cpp: a marker as its ruler draws it, and its crowds
static f32  mark_icon_r(f32 s);
static f32  mark_room(f32 s);
static void mark_draw(ImDrawList *dl, f32 x, f32 base, u8 icon, u32 rgb, i32 stack, bool hot, bool picked, bool plate,
                      f32 s);
static void mark_band(ImDrawList *dl, f32 xa, f32 xb, f32 base, u32 rgb, f32 s);
static i32  tl_mark_rank(const char *detail);
static void tl_marker_crowds(const i32 *ranks, i32 n, const f32 *x, f32 room, i16 *lead);
static void tl_pin_flip(); // timeline.cpp: Pin active on or off, for the Timeline and the Simple editor
// timeline.cpp: a lane's colour when it doesn't play, and its ground, as the Timeline's sound lanes have them
static u32  tl_lane_grey(u32 c);
static void tl_lane_ground(ImDrawList *dl, f32 xa, f32 xb, f32 y, f32 shows, u32 rgb, f32 s);
// timeline.cpp: the alternating bands behind its tracks, which the editors draw behind theirs (ed_bands)
static void tl_draw_bands(ImDrawList *dl, f32 x0, f32 x1, i64 start, f64 px_per_us, i64 off, f32 y0, f32 y1, f32 s);

// The Timeline's bands behind an editor's track from y0 to y1, x0 to x1 showing the axis from `from` for `span`
// seconds, stepping on the clip's own time
static void ed_bands(ImDrawList *dl, f32 x0, f32 x1, f64 from, f64 span, f32 y0, f32 y1)
{
    if (span <= 0 || x1 <= x0) return;
    tl_draw_bands(dl, x0, x1, (i64)(from * 1e6), (f64)(x1 - x0) / (span * 1e6), 0, y0, y1, kit_px(1));
}
// The open clip's markers (clip_marks), read when it opens: both timelines show them on the footage's blocks
static ClipMark g_ed_marks[256];
static i32      g_ed_mark_n;
static i32      g_ed_mark_pick = -1; // the one clicked last, outlined as the Timeline's picked marker is

// The open clip's markers on one block of its footage, the file's `from` to `to`, drawn from x `xa` (axis time `ua`)
// at `pps` pixels a second between y0 and y1. Each marker inside the block is drawn at its moment as the Timeline's
// ruler draws it (mark_draw), crowds and all, standing at the top of the block on a plate so it shows over any
// picture; a ranged one has its band (mark_band), and the one clicked last is picked (g_ed_mark_pick). One trimmed
// out of the block isn't drawn. The one the mouse is on (mx, my, when `over`), in the band the icons stand in and as
// near as on the Timeline, is hot: its line goes down the block, and its index and axis
// time go in *hot and *hot_u, left as they are when none is. A uitest finds each as "Editor marker <its name>".
static void ed_marks_block(ImDrawList *dl, f64 from, f64 to, f32 xa, f64 ua, f64 pps, f32 y0, f32 y1, f32 mx, f32 my,
                           bool over, i32 *hot, f64 *hot_u)
{
    f32 s = kit_px(1), base = y0 + 2 * mark_icon_r(s) + 3 * s;
    auto x_at = [&](f64 t) { return floorf(xa + (f32)((t - from) * pps)) + 0.5f; };
    auto rgb_of = [](const ClipMark &m) { return MARKER_COLOURS[m.colour < COUNT(MARKER_COLOURS) ? m.colour : 0].rgb; };
    for (i32 i = 0; i < g_ed_mark_n; i++) {
        const ClipMark &mk = g_ed_marks[i];
        f64 a = ImMax(mk.at, from), z = ImMin(mk.at + mk.len, to);
        if (mk.len > 0 && z > a) mark_band(dl, x_at(a), x_at(z), base, rgb_of(mk), s);
    }
    // those in the block, in order (clip_marks sorts them), and their crowds as the Timeline makes them
    static i32 idx[COUNT(g_ed_marks)], ranks[COUNT(g_ed_marks)];
    static f32 xs[COUNT(g_ed_marks)];
    static i16 lead[COUNT(g_ed_marks)], crowd[COUNT(g_ed_marks)];
    i32 n = 0;
    for (i32 i = 0; i < g_ed_mark_n; i++) {
        const ClipMark &mk = g_ed_marks[i];
        if (mk.at < from || mk.at > to) continue;
        idx[n] = i, xs[n] = x_at(mk.at), ranks[n] = mk.rank, crowd[n] = 0;
        n++;
    }
    tl_marker_crowds(ranks, n, xs, mark_room(s), lead);
    for (i32 k = 0; k < n; k++)
        if (lead[k] >= 0) crowd[lead[k]]++;
    i32 here = -1;
    if (over && my >= y0 && my < ImMin(base + 2 * s, y1)) { // on the band the icons stand in, as on the ruler
        f32 best = 8 * s;
        for (i32 k = 0; k < n; k++) {
            if (lead[k] >= 0 && lead[k] != k) continue; // a crowd is hit at its icon
            f32 d = fabsf(mx - xs[k]);
            if (d <= best) best = d, here = k;
        }
    }
    for (i32 k = 0; k < n; k++) {
        const ClipMark &mk = g_ed_marks[idx[k]];
        if (g_uit.on) { // its own shape: the icon, or the diamond
            char name[48];
            f32 r = mk.icon ? mark_icon_r(s) : 4.5f * s;
            snprintf(name, sizeof name, "Editor marker %s", mk.name);
            uit_target(name, ImVec2(xs[k] - r, base - 1 * s - 2 * r), ImVec2(xs[k] + r, base - 1 * s));
        }
        if (lead[k] >= 0 && lead[k] != k) continue; // shown by its crowd's lead
        u32 rgb = rgb_of(mk);
        u8 icon = lead[k] == k ? mk.icon : 0;
        if (k == here) dl->AddLine(ImVec2(xs[k], base), ImVec2(xs[k], y1), col32(rgb, 0.8f), s);
        bool picked = idx[k] == g_ed_mark_pick;
        mark_draw(dl, xs[k], base, icon, rgb, icon ? ImClamp(crowd[k] - 1, 0, 2) : 0, k == here, picked, true, s);
    }
    if (here >= 0) *hot = idx[here], *hot_u = ua + (g_ed_marks[idx[here]].at - from);
}

// For uitest editor-marks: the open clip's markers made a game's, Kill a kill and the rest objectives, in their
// events' colours
static void ed_marks_as_game()
{
    for (i32 i = 0; i < g_ed_mark_n; i++) {
        ClipMark &m = g_ed_marks[i];
        bool kill = !strcmp(m.name, "Kill");
        const char *detail = kill ? "event=kill" : "event=objective";
        m.icon = evi_marker_icon(detail), m.rank = (u8)tl_mark_rank(detail);
        m.colour = AM_EVENT_COLOURS[kill ? 0 : 5];
    }
}

// A click on the marker the mouse is on (ed_marks_block's hot, at axis time u) puts the playhead there with `seek`
// and picks it, as on the Timeline; a right click on one from the buffer opens its note, the Timeline's own
// (tl_marker_note). Called every frame, after the markers are drawn, for the note to show.
static void tl_marker_note(const Marker &m, ImVec2 *show_at, f32 s, f32 fh); // timeline.cpp
static void ed_mark_clicks(i32 hot, f64 u, void (*seek)(f64))
{
    static Marker open;
    static ImVec2 show_at; // (0, 0): at the mouse
    ImGuiIO &io = ImGui::GetIO();
    f32 still = kit_px(3);
    if (hot >= 0 && hot < g_ed_mark_n && ImGui::IsMouseReleased(ImGuiMouseButton_Left) &&
        io.MouseDragMaxDistanceSqr[ImGuiMouseButton_Left] < still * still) {
        seek(u);
        g_ed_mark_pick = hot;
        log_line("editor: playhead to marker %d", hot + 1);
    }
    if (hot >= 0 && hot < g_ed_mark_n && g_ed_marks[hot].t_us && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
        const ClipMark &mk = g_ed_marks[hot];
        open = {};
        open.t_us = mk.t_us, open.colour = mk.colour;
        str_set(open.note, mk.name);
        str_set(open.detail, mk.detail);
        ImGui::OpenPopup("##marknote");
    }
    tl_marker_note(open, &show_at, kit_px(1), ImGui::GetFrameHeight());
}

// The time pill on an editor's ruler: the time `u` on the axis, and with a marker hot (ed_marks_block), its name after
// it, as the Timeline's ruler shows it. A uitest reads the last one (ed_pill_text).
static char g_ed_pill[300];
static const char *ed_pill_text() { return g_ed_pill; }
static void ed_time_pill(ImDrawList *dl, f64 u, i32 mark, f32 x, f32 y, f32 lo, f32 hi)
{
    char when[300];
    fmt_time(u, when, sizeof when, true);
    if (mark >= 0 && mark < g_ed_mark_n) {
        size_t l = strlen(when);
        snprintf(when + l, sizeof when - l, "   %s", g_ed_marks[mark].name);
    }
    if (g_uit.on) str_set(g_ed_pill, when);
    ImGui::PushFont(g_font_small);
    wa_pill(dl, x, y, lo, hi, when, col32(COL_HOVER), col32(COL_TEXT));
    ImGui::PopFont();
}

static void editor_open(const LibItem &item)
{
    Editor &ed = g_app.editor;
    ed_save_record();
    ed.pending[0] = 0;
    ed.pending_job = 0;
    if (!ed_load_edit(item)) {
        log_line("editor: a clip isn't opened, as its edit can't be read");
        toast_notice("Clip not opened", "Its edit can't be read right now. Try again in a moment", true);
        return;
    }
    player_close(&ed.player);
    adv_cam_close();
    perf_count(PERF_EDITOR);
    ed.open = true;
    ed.item = item;
    ed.path = lib_item_path(item);
    g_ed_mark_n = clip_marks(ed.path, g_ed_marks, COUNT(g_ed_marks));
    g_ed_mark_pick = -1;
    ed.at_open = ed.edit;
    ed.tracks_ready = false;
    ed.lane_drag = 0;
    ed.lane_scroll = 0;
    ed.solo = -1;
    ed.view_from = ed.view_span = 0;
    memset(ed.sel, 0, sizeof ed.sel);
    ed.play_piece = -1;
    ed.settled = ed.edit;
    ed.undo_count = ed.redo_count = 0;
    ed.aiming = false;
    ed.adv_u = 0;
    ed.adv_playing = false;
    ed.adv_sel_count = 0;
    ed.adv_drag = 0;
    ed.adv_ask_simple = false;
    ed.adv_key = -1;
    adv_resync();
    ed.result[0] = 0;
    ed.result_path[0] = ed.result_url[0] = 0;
    ed.result_error = false;
    ed.range_to = 0;
    str_set(ed.out_name, ed.item.name);
    ed.player.id = 1;
    ed_player_open(&ed.player, ed_in());
    editor_refresh_shares();
    // The waveforms of the tracks the timeline shows, read from the clip's .wave or measured into it in the background.
    wave_close(&ed.wave);
    i32 tracks[MEDIA_MAX_TRACKS];
    i32 n = ed_tracks(item.info, tracks, MEDIA_MAX_TRACKS);
    ed.wave = wave_open(ed.path, lib_wave_path(item), item.info.duration, item.info.track_count, tracks, n,
                        g_app.config.wave_ms);
    g_app.ui.screen = SCREEN_EDITOR;
    log_line("editor: %s, %d markers", log_tag(item.name).s, g_ed_mark_n);
    ui_wake();
}

// Opens a file by its path (UTF-8), for screens that just saved one: it opens once the library's scan has found
// and probed it, since the editor needs its tracks and length.
static void editor_open_file(const char *path)
{
    Editor &ed = g_app.editor;
    str_set(ed.pending, path);
    ed.pending_since = GetTickCount64();
    library_rescan();
    g_app.ui.screen = SCREEN_EDITOR;
    log_line("editor: waiting for the library to have %s", log_tag(path).s);
    ui_wake();
}

// Shows the editor, which opens the file save job `job` writes once it's done; the save goes on.
static void editor_open_job(u32 job)
{
    Editor &ed = g_app.editor;
    ed.pending[0] = 0;
    ed.pending_job = job;
    ui_show(SCREEN_EDITOR);
    ui_wake();
}

static bool tl_ren_later_has(u32 job);

// The pending file, if the library has it now. A pending save's file is pending once the save is done (and named,
// when a name was typed for it: the Timeline opens it then); a save that failed or was cancelled opens nothing.
static void ed_check_pending()
{
    Editor &ed = g_app.editor;
    if (ed.pending_job) {
        const SaveJobView *v = save_view(ed.pending_job);
        if (v && v->state < SAVE_DONE) return;
        if (v && v->state == SAVE_DONE && tl_ren_later_has(ed.pending_job)) return;
        bool saved = v && v->state == SAVE_DONE;
        log_line("editor: save %u %s", ed.pending_job, saved ? "done, opening it" : "ended unsaved");
        ed.pending_job = 0;
        if (saved) editor_open_file(v->path);
    }
    if (!ed.pending[0]) return;
    Library &lib = g_app.library;
    i32 i = lib_find_file(ed.pending); // by its original or its rendered copy
    if (i >= 0) {
        if (!lib.items[i].probed) return; // found, not probed yet
        ed.pending[0] = 0;
        editor_open(lib.items[i]);
        return;
    }
    if (GetTickCount64() - ed.pending_since > 15000 && !lib.scanning) {
        log_line("editor: %s never turned up in the library", log_tag(ed.pending).s);
        ed.pending[0] = 0;
    }
}

static void editor_close()
{
    Editor &ed = g_app.editor;
    ed_save_record();
    ed_update_link();
    player_close(&ed.player);
    adv_cam_close();
    wave_close(&ed.wave);
    ed.open = false;
}

// From ui_frame: a player whose screen isn't shown is closed (the library's stops when you leave the Library).
static void screens_left_behind()
{
    Screen s = g_app.ui.screen;
    if (s != SCREEN_EDITOR && g_app.editor.open) editor_close();
    if (s != SCREEN_LIBRARY && g_app.library.player.open) library_close_player();
}

static void editor_on_save_event(const Event &e)
{
    Editor &ed = g_app.editor;
    u32 id = (u32)(e.b & 0xffffffff);
    const SaveJobView *job = save_view(id);
    if (e.a == SAVE_EV_DONE && !(job && job->kind == SAVE_LINK))
        library_rescan(); // a new clip, session or Keep
    if (!id || id != ed.keep_job) return;
    const char *name = strrchr(e.text, '\\');
    name = name ? name + 1 : e.text;
    ed.result_path[0] = ed.result_url[0] = 0;
    if (e.a == SAVE_EV_DONE) {
        str_set(ed.result_path, e.text);
        snprintf(ed.result, sizeof ed.result, "Kept as %s", name);
        ed.result_error = false;
    } else if (e.a == SAVE_EV_FAILED) {
        snprintf(ed.result, sizeof ed.result, "Keep failed: %s", e.text);
        ed.result_error = true;
    } else if (e.a == SAVE_EV_CANCELLED) {
        str_set(ed.result, "Keep cancelled");
        ed.result_error = false;
    }
}

static bool ed_job_busy(u32 id)
{
    SaveJobView *v = save_view(id);
    return v && v->state < SAVE_DONE;
}

// The file as the editor plays it, for share_decide: its length the player's when known
static MediaInfo ed_share_info()
{
    MediaInfo m = g_app.editor.item.info;
    if (g_app.editor.player.duration > 0) m.duration = g_app.editor.player.duration;
    return m;
}

// Keeps the clip at height `h` (0 = as recorded): its edit says so, so Keep, Share and its playable copy (render.cpp)
// are made at it, and its game's clips saved from now on are too (save_h_for).
static void ed_settle();
static void ed_keep_height(i32 h)
{
    Editor &ed = g_app.editor;
    ed.edit.height = h;
    ed.dirty = true;
    ed_settle();
    ed_save_record();
    Config &c = g_app.config;
    for (i32 i = 0; ed.item.info.game[0] && i < c.app_count; i++) {
        AppInfo &a = c.apps[i];
        char name[96];
        audio_display_name(c, a.exe.s, name, sizeof name);
        if (a.category != CAT_GAME || _stricmp(name, ed.item.info.game)) continue;
        a.save_h = (i16)(h == c.save_h ? 0 : h ? h : -1);
        config_save(c, g_app.paths);
        log_line("editor: %s's clips kept at %d (0 = as recorded)", a.exe.s, h);
        break;
    }
    log_line("editor: %s kept at %d (0 = as recorded)", log_tag(ed.item.name).s, h);
}

// Keep, or with small a Keep at the size Share would make its file (share_decide): a smaller clip kept in Clips for
// good, not a share copy.
static void ed_start(bool small_keep = false)
{
    Editor &ed = g_app.editor;
    ed_save_record();
    static EditJob j;
    j = {};
    j.src = ed.path;
    j.info = ed_share_info();
    j.edit = ed.edit;
    j.out_dir = save_clips_dir(g_app.config.save_dir, ed.item.year);
    // Kept beside clips that may hold the original: its own name, or the original's with " edit" (" small")
    if (ed.out_name[0] && strcmp(ed.out_name, ed.item.name)) snprintf(j.stem, sizeof j.stem, "%s", ed.out_name);
    else snprintf(j.stem, sizeof j.stem, "%s %s", ed.item.name, small_keep ? "small" : "edit");
    SaveKind kind = SAVE_KEEP;
    if (small_keep) { // made as Share's file is, into Clips
        ShareDecision d = share_decide(j.info, &ed.edit);
        kind = SAVE_SHARE;
        j.aim_bytes = d.file_squeezed ? d.max_bytes : d.reco_bytes;
        j.limit_bytes = d.max_bytes;
    }
    clean_name(j.stem); // the name is typed: drop what a file name can't hold
    if (!j.stem[0]) snprintf(j.stem, sizeof j.stem, "%s", ed.item.name);
    ed.keep_job = save_edit(kind, j);
    ed.result_url[0] = 0;
    if (!ed.keep_job) {
        str_set(ed.result, "Too many saves are waiting; try again in a moment.");
        ed.result_error = true;
    } else {
        ed.result[0] = 0;
    }
}

// Share for the edit as `kind` (share.cpp), a link on `host` when one is picked (0: Share's rule): the file or link
// goes on the clipboard when it's made (ed_share_poll).
static void ed_share(ShareKind kind, const char *host)
{
    Editor &ed = g_app.editor;
    if (!lib_shares(ed.item)) return;
    ed_save_record();
    const char *title = ed_link_title();
    ed.share_job = share_start(kind, ed.path.s, ed_share_info(), &ed.edit, title, ed.item.info.game, ed.item.key, host,
                               false, "editor");
    ed.result_path[0] = ed.result_url[0] = 0;
    if (!ed.share_job) {
        str_set(ed.result, "Share is busy: try again in a moment.");
        ed.result_error = true;
    } else {
        ed.result[0] = 0;
    }
}

// Share as `kind` (a link on `host` when one is picked); a link with no host says why at once
static void ed_share_ask(ShareKind kind, const char *host = 0)
{
    if (kind == SHARE_LINK && !links_any_host()) {
        str_set(g_app.editor.result, share_link_why_none());
        g_app.editor.result_error = true;
        return;
    }
    ed_share(kind, host);
}

// One-click Share as `d` says; too big for a file with no host for a link, the ways out under the button
static void ed_share_rule(const ShareDecision &d)
{
    Editor &ed = g_app.editor;
    if (d.too_big) share_too_big_ask(0, share_too_big(ed_share_info(), &ed.edit), share_trim_can(&ed.edit));
    else ed_share_ask(d.kind);
}

// A way out picked in Share's too-big menu (share_too_big_draw) for the editor's clip: the trim cut to the first
// `t.trim_s` seconds from its start, or the clip shared at the lower size, or its file at its size
static void ed_too_big_pick(u8 pick, const ShareTooBig &t)
{
    Editor &ed = g_app.editor;
    if (!ed.open) return;
    if (pick == TOO_BIG_TRIM && share_trim_can(&ed.edit)) {
        f64 a = ed_in();
        ed_set_trim(a, a + t.trim_s);
        ed_settle();
        log_line("editor: trimmed to %d s to fit a file", t.trim_s);
    } else if (pick == TOO_BIG_LOWER) {
        static EditRecord lower;
        lower = ed.edit;
        lower.height = t.lower_h;
        ed_save_record();
        const char *title = ed_link_title();
        ed.share_job = share_start(SHARE_AS_IS, ed.path.s, ed_share_info(), &lower, title, ed.item.info.game,
                                   ed.item.key, 0, false, "editor");
        if (!ed.share_job) {
            str_set(ed.result, "Share is busy: try again in a moment.");
            ed.result_error = true;
        }
    } else if (pick == TOO_BIG_ANYWAY) ed_share(SHARE_FILE, 0);
}

static bool ed_share_busy()
{
    Editor &ed = g_app.editor;
    if (!ed.share_job) return false;
    ShareJobView j = share_job(ed.share_job);
    return j.id && j.state < SHARE_DONE;
}

// Follows the Share under way, on whichever tab: once it's done, the result line says what went on the clipboard; a
// failure says why. The job id stays, so its tile can say "Copied".
static void ed_share_poll()
{
    Editor &ed = g_app.editor;
    static u32 seen; // the job whose end was taken
    if (!ed.share_job || seen == ed.share_job) return;
    ShareJobView j = share_job(ed.share_job);
    if (j.id && j.state < SHARE_DONE) {
        ui_wake();
        return;
    }
    seen = ed.share_job;
    ed.result_path[0] = ed.result_url[0] = 0;
    if (j.state == SHARE_DONE && j.kind == SHARE_LINK) {
        str_set(ed.result_url, j.url);
        if (j.error[0]) str_set(ed.result, j.error);
        else str_set(ed.result, "Link copied, ready to paste.");
        ed.result_error = j.error[0] != 0;
    } else if (j.state == SHARE_DONE) {
        str_set(ed.result_path, j.path);
        str_set(ed.result, j.error[0] ? j.error : "Copied, ready to paste.");
        ed.result_error = j.error[0] != 0;
        editor_refresh_shares();
        ed.share_page = 0;
    } else {
        snprintf(ed.result, sizeof ed.result, "Share failed: %s", j.id ? j.error : "it was lost");
        ed.result_error = true;
    }
}

// ---- The selection, copy and paste, undo ----

// A lane the timeline shows for this file (copied keys aren't pasted onto a track it doesn't have).
static bool ed_lane_shown(i32 l)
{
    if (l == 0 || l == 1 + EDIT_MASTER || l >= ED_COLOR) return true;
    i32 tracks[MEDIA_MAX_TRACKS];
    i32 n = ed_tracks(g_app.editor.item.info, tracks, MEDIA_MAX_TRACKS);
    for (i32 i = 0; i < n; i++)
        if (tracks[i] == l - 1) return true;
    return false;
}

static void ed_sel_clear()
{
    memset(g_app.editor.sel, 0, sizeof g_app.editor.sel);
}

static i32 ed_sel_count()
{
    i32 n = 0;
    for (i32 l = 0; l < ED_LANES; l++)
        for (u64 m = g_app.editor.sel[l]; m; m &= m - 1) n++;
    return n;
}

static void ed_select_all()
{
    Editor &ed = g_app.editor;
    for (i32 l = 0; l < ED_LANES; l++) ed.sel[l] = ed_lane_shown(l) ? bits_all(ln_count(ed.edit, l)) : 0;
}

// The selected keys' ease if they share one, else -1.
static i32 ed_sel_ease()
{
    Editor &ed = g_app.editor;
    i32 ease = -1;
    for (i32 l = 0; l < ED_LANES; l++)
        for (i32 k = 0; k < ln_count(ed.edit, l); k++) {
            if (!((ed.sel[l] >> k) & 1)) continue;
            i32 e = ln_get(ed.edit, l, k).ease;
            if (ease == -1) ease = e;
            else if (ease != e) return -1;
        }
    return ease;
}

static void ed_set_ease(i32 ease)
{
    Editor &ed = g_app.editor;
    for (i32 l = 0; l < ED_LANES; l++)
        for (i32 k = 0; k < ln_count(ed.edit, l); k++) {
            if (!((ed.sel[l] >> k) & 1)) continue;
            LaneKey q = ln_get(ed.edit, l, k);
            q.ease = (u8)ease;
            ln_put(ed.edit, l, k, q);
            ed.dirty = true;
        }
}

static void ed_delete_selected()
{
    Editor &ed = g_app.editor;
    for (i32 l = 0; l < ED_LANES; l++)
        for (i32 k = ln_count(ed.edit, l) - 1; k >= 0; k--)
            if ((ed.sel[l] >> k) & 1) {
                ln_erase(ed.edit, l, k, &ed.sel[l]);
                ed.dirty = true;
            }
}

static void ed_copy()
{
    Editor &ed = g_app.editor;
    f64 first = 1e300;
    for (i32 l = 0; l < ED_LANES; l++)
        for (i32 k = 0; k < ln_count(ed.edit, l); k++)
            if ((ed.sel[l] >> k) & 1 && ln_get(ed.edit, l, k).t < first) first = ln_get(ed.edit, l, k).t;
    if (first > 1e299) return;
    ed.clip_count = 0;
    for (i32 l = 0; l < ED_LANES; l++)
        for (i32 k = 0; k < ln_count(ed.edit, l) && ed.clip_count < COUNT(ed.clip); k++) {
            if (!((ed.sel[l] >> k) & 1)) continue;
            LaneKey q = ln_get(ed.edit, l, k);
            auto &c = ed.clip[ed.clip_count++];
            c.lane = l;
            c.t = q.t - first;
            c.v = q.v;
            c.x = q.x;
            c.y = q.y;
            c.ease = q.ease;
        }
}

// The copied keys, the first at `at`; they become the selection.
static void ed_paste(f64 at)
{
    Editor &ed = g_app.editor;
    if (!ed.clip_count) return;
    ed_sel_clear();
    f64 dur = ed_duration();
    for (i32 i = 0; i < ed.clip_count; i++) {
        const auto &c = ed.clip[i];
        if (!ed_lane_shown(c.lane) || at + c.t > dur + 1e-6) continue;
        LaneKey q = {};
        q.t = at + c.t;
        q.v = c.v;
        q.x = c.x;
        q.y = c.y;
        q.ease = c.ease;
        i32 k = ln_insert(ed.edit, c.lane, q, &ed.sel[c.lane]);
        if (k >= 0) {
            ed.sel[c.lane] |= 1ull << k;
            ed.dirty = true;
        }
    }
}

static void ed_push(EditRecord *stack, i32 *count, i32 cap, const EditRecord &r)
{
    if (*count == cap) {
        memmove(stack, stack + 1, (cap - 1) * sizeof r);
        (*count)--;
    }
    stack[(*count)++] = r;
}

// A change has settled (nothing held): what it was before goes on the undo list.
static void ed_settle()
{
    Editor &ed = g_app.editor;
    if (!memcmp(&ed.edit, &ed.settled, sizeof ed.edit)) return;
    ed_push(ed.undo, &ed.undo_count, COUNT(ed.undo), ed.settled);
    ed.redo_count = 0;
    ed.settled = ed.edit;
    ed.save_wait = false;
}

// Each frame with nothing held: a change settles and is written
static void ed_autosave()
{
    ed_settle();
    if (g_app.editor.dirty && !g_app.editor.save_wait) ed_save_record();
}

static void ed_undo(bool redo)
{
    Editor &ed = g_app.editor;
    ed_settle();
    EditRecord *from = redo ? ed.redo : ed.undo, *to = redo ? ed.undo : ed.redo;
    i32 *from_n = redo ? &ed.redo_count : &ed.undo_count, *to_n = redo ? &ed.undo_count : &ed.redo_count;
    if (!*from_n) return;
    ed_push(to, to_n, COUNT(ed.undo), ed.edit);
    bool was_adv = adv_on();
    ed.edit = from[--*from_n];
    ed.settled = ed.edit;
    ed.dirty = true;
    ed.save_wait = false;
    ed.play_piece = -1;
    ed_sel_clear();
    if (was_adv != adv_on()) { // Undo went back across Simple / Advanced
        f64 u = was_adv ? ed.adv_u : ed.player.pos;
        ed.tracks_ready = false;
        ed.adv_playing = false;
        ed.adv_sel_count = 0;
        player_pause(&ed.player);
        ed_seek_u(u);
    }
    if (adv_on()) {
        f64 len = adv_len(ed.edit);
        if (ed.adv_u > len) ed.adv_u = len;
        ed.adv_key = -1;
        adv_resync();
    }
}

// ---- Pieces: playing them one after another ----

// Play or pause. On the joined pieces, Play from the end or from a cut starts again at the first piece.
static void ed_toggle()
{
    Editor &ed = g_app.editor;
    Player &p = ed.player;
    if (adv_on()) return adv_toggle();
    f64 u;
    if (p.paused && ed_joined() &&
        (!piece_out(ed.edit, ed_duration(), p.pos, &u) || ed_play_u() >= ed_axis_len() - 0.05))
        ed_seek_u(0);
    player_toggle(&p);
}

// Shift+Space (Simple): the in to the out, from the playhead when it's inside them, else from the in, pausing at the
// out, as the Timeline's In to Out. Playing, it pauses. With no in and out, or with pieces (which play in their order
// already), it is Space.
static void ed_play_range()
{
    Editor &ed = g_app.editor;
    Player &p = ed.player;
    if (!p.paused || adv_on() || ed.edit.piece_count != 1) return ed_toggle();
    f64 a = ed_in(), z = ed_out();
    if (p.pos < a || p.pos >= z - 0.02) player_seek(&p, a);
    ed.range_to = z;
    p.pulse_us = now_us();
    player_play(&p);
    log_line("editor: plays the in to the out");
}

// While the in to the out plays: a pause at the out. Paused another way, it's over.
static void ed_follow_range()
{
    Editor &ed = g_app.editor;
    Player &p = ed.player;
    if (ed.range_to <= 0) return;
    if (p.paused || adv_on()) {
        ed.range_to = 0;
        return;
    }
    if (!p.seeking && p.pos >= ed.range_to - 0.02) {
        player_pause(&p);
        player_seek(&p, ed.range_to);
        ed.range_to = 0;
    }
}

// While the joined pieces play: at a piece's end, on to the next one's start (no seek when it carries straight on
// in the file), and a pause at the last one's end.
static void ed_follow_pieces()
{
    Editor &ed = g_app.editor;
    Player &p = ed.player;
    if (adv_on() || !ed_joined() || !p.loaded) {
        ed.play_piece = -1;
        return;
    }
    EditPiece pc[EDIT_MAX_PIECES];
    f64 dur = ed_duration(), pos = p.pos, u;
    i32 np = pieces_of(ed.edit, dur, pc), cur = ed.play_piece;
    if (cur >= np) cur = -1;
    bool playing = !p.paused && !p.scrubbing && !p.seeking;
    if (playing && cur >= 0 && pos >= pc[cur].to - 0.02 && pos < pc[cur].to + 0.25) {
        if (cur + 1 < np) {
            if (fabs(pc[cur + 1].from - pc[cur].to) > 0.02) player_seek(&p, pc[cur + 1].from);
            cur++;
        } else {
            player_pause(&p);
            player_seek(&p, pc[cur].to);
        }
    } else if (cur < 0 || pos < pc[cur].from - 0.02 || pos > pc[cur].to + 0.02) {
        i32 at = -1;
        if (piece_out(ed.edit, dur, pos, &u, &at)) {
            cur = at;
        } else if (playing) { // in a cut: on to the piece that starts next in the file, or stop
            i32 next = -1;
            for (i32 k = 0; k < np; k++)
                if (pc[k].from > pos && (next < 0 || pc[k].from < pc[next].from)) next = k;
            if (next >= 0) {
                player_seek(&p, pc[next].from);
                cur = next;
            } else {
                cur = np - 1;
                player_pause(&p);
                player_seek(&p, pc[cur].to);
            }
        }
    }
    ed.play_piece = cur;
}

// ---- The view: which stretch of the axis the lanes show ----

static void ed_view_clamp()
{
    Editor &ed = g_app.editor;
    f64 dur = ed_axis_len();
    if (dur <= 0) {
        ed.view_from = 0;
        ed.view_span = 1;
        return;
    }
    f64 least = dur < 0.5 ? dur : 0.5;
    if (ed.view_span <= 0 || ed.view_span > dur) ed.view_span = dur;
    if (ed.view_span < least) ed.view_span = least;
    if (ed.view_from > dur - ed.view_span) ed.view_from = dur - ed.view_span;
    if (ed.view_from < 0) ed.view_from = 0;
}

// The view's glide: a zoom, a wheel's pan or a zoom key eases the view to where it sends it, with the Timeline's own
// ease (tl_ease_view, tl_ease_k): a fast ease-out, the span changing by even ratios around the time that stays put.
// Wheel ticks move where it goes, so they stack. Any other change to the view on the way (a drag) stops it there.
static struct {
    bool on;
    f64  from, span;          // where it goes
    f64  at_from, at_span;    // the view it set last, to see whether something else moved it
} g_ed_glide;

static bool tl_ease_view(i64 *end, i64 *span, i64 to_end, i64 to_span, f64 k, f64 w); // timeline.cpp
static f64  tl_ease_k(f32 dt);                                                         // timeline.cpp

// Where the view is going: the glide's end while it moves, else the view
static void ed_view_goal(f64 *from, f64 *span)
{
    const Editor &ed = g_app.editor;
    bool gliding = g_ed_glide.on && ed.view_from == g_ed_glide.at_from && ed.view_span == g_ed_glide.at_span;
    *from = gliding ? g_ed_glide.from : ed.view_from;
    *span = gliding ? g_ed_glide.span : ed.view_span;
}

// Glides the view to `from` and `span`, kept in the clip
static void ed_view_go(f64 from, f64 span)
{
    Editor &ed = g_app.editor;
    f64 f0 = ed.view_from, s0 = ed.view_span;
    ed.view_from = from, ed.view_span = span;
    ed_view_clamp();
    g_ed_glide = {true, ed.view_from, ed.view_span, f0, s0};
    ed.view_from = f0, ed.view_span = s0;
    ui_wake();
}

// Zooms the view by `factor` around time `at`, from where it's going
static void ed_view_zoom(f64 factor, f64 at)
{
    Editor &ed = g_app.editor;
    f64 f0 = ed.view_from, s0 = ed.view_span;
    ed_view_goal(&ed.view_from, &ed.view_span);
    f64 frac = zoom_keep_frac(at, ed.view_from, ed.view_span);
    ed.view_span *= factor;
    ed_view_clamp();
    ed.view_from = at - frac * ed.view_span;
    ed_view_clamp();
    f64 from = ed.view_from, span = ed.view_span;
    ed.view_from = f0, ed.view_span = s0;
    ed_view_go(from, span);
}

// Zooms by `factor` around the middle of where the view is going: the zoom keys and buttons
static void ed_view_zoom_mid(f64 factor)
{
    f64 from, span;
    ed_view_goal(&from, &span);
    ed_view_zoom(factor, from + span / 2);
}

// Pans where the view is going by `by` seconds
static void ed_view_pan(f64 by)
{
    f64 from, span;
    ed_view_goal(&from, &span);
    ed_view_go(from + by, span);
}

// The glide's step for a frame `dt` s after the last; `land` puts the view where it goes at once.
static void ed_glide_step(f32 dt, bool land = false)
{
    Editor &ed = g_app.editor;
    auto &g = g_ed_glide;
    if (!g.on) return;
    if (ed.view_from != g.at_from || ed.view_span != g.at_span) { // moved another way
        g.on = false;
        return;
    }
    auto us = [](f64 v) { return (i64)llround(v * 1e6); };
    i64 end = us(ed.view_from + ed.view_span), span = us(ed.view_span);
    // lands when under half a pixel off on a screen 10000 px across
    bool moving = !land && tl_ease_view(&end, &span, us(g.from + g.span), us(g.span), tl_ease_k(dt), 10000);
    f64 a = g.from, s = g.span;
    if (moving) {
        s = span / 1e6, a = end / 1e6 - s;
        ui_wake(2);
    } else {
        g.on = false;
    }
    ed.view_from = g.at_from = a;
    ed.view_span = g.at_span = s;
}

// The \ key: the whole clip, and pressed again the view it left, as it was. Ctrl+\: the in and out with a margin, as
// the Timeline's, and pressed again back the same way; in Advanced the selected items. Nothing with no in and out
// (several pieces) or nothing selected. Any other zoom or pan in between forgets that view, so the next press zooms
// again.
// Shift+\: ED_CLOSE_S around the playhead, as close as the Timeline's. Each glides there.
static const f64 ED_CLOSE_S = 15;

static struct {
    bool back;                // the next press of `key` goes back to `from` and `span`
    i32  key;                 // 1 for \, 3 for Ctrl+\ (the key it zoomed with)
    f64  from, span;          // the view before
    f64  fit_from, fit_span;  // the view it zoomed to, to see whether it was left
} g_ed_fit_back;

static void ed_zoom_key(i32 k)
{
    Editor &ed = g_app.editor;
    auto &f = g_ed_fit_back;
    f64 from, span;
    ed_view_goal(&from, &span);
    if (k == 2) {
        ed_view_go(ed_play_u() - ED_CLOSE_S / 2, ED_CLOSE_S);
        f.back = false;
        log_line("editor: zoom key: close around the playhead");
        return;
    }
    if (f.back && f.key == k && fabs(from - f.fit_from) < 1e-6 && fabs(span - f.fit_span) < 1e-6) {
        ed_view_go(f.from, f.span);
        f.back = false;
        log_line("editor: zoom key: back to the view before");
        return;
    }
    if (k == 3) {
        // In to out; in Advanced, the selected items
        f64 a = 1e300, z = -1e300;
        if (adv_on()) {
            for (i32 i = 0; i < ed.edit.item_count; i++) {
                const EditItem &it = ed.edit.items[i];
                if (!adv_selected(it.id)) continue;
                a = fmin(a, it.start);
                z = fmax(z, it.start + (it.to - it.from));
            }
        } else if (ed.edit.piece_count == 1) {
            a = ed_in(), z = ed_out();
        }
        if (z <= a) {
            log_line("editor: zoom key: Ctrl+\\ with %s", adv_on() ? "no item selected" : "no in and out");
            return;
        }
        f64 w = (z - a) * 100 / 84; // 8% of the view free before In and after Out
        ed_view_go(a - (w - (z - a)) / 2, w);
        log_line("editor: zoom key: %s", adv_on() ? "the selected items" : "in to out");
    } else {
        ed_view_go(0, ed_axis_len());
        log_line("editor: zoom key: the whole clip");
    }
    f = {true, k, from, span, g_ed_glide.from, g_ed_glide.span};
}

static f32 ed_lane_h()
{
    i32 v = g_app.config.editor_lane;
    if (v <= 0) v = 56;
    v = v < 36 ? 36 : v > 160 ? 160 : v;
    return kit_px((f32)v);
}

// ---- Drawing and reading a lane ----

static f32 ln_pad() { return kit_px(8); }

static f32 ln_y(i32 l, f64 v, f32 y0, f32 y1)
{
    f64 f = (ln_hi(l) - v) / (ln_hi(l) - ln_lo(l));
    return y0 + ln_pad() + (f32)f * (y1 - y0 - 2 * ln_pad());
}

static f64 ln_v_of(i32 l, f32 y, f32 y0, f32 y1)
{
    f64 f = (y - y0 - ln_pad()) / (f64)(y1 - y0 - 2 * ln_pad());
    return ln_hi(l) - f * (ln_hi(l) - ln_lo(l));
}

// Kept in range and caught by 100% (or a whole zoom) within a few pixels; vh is the lane's value height.
static f64 ln_snap(i32 l, f64 v, f32 vh)
{
    f64 lo = ln_lo(l), hi = ln_hi(l);
    v = v < lo ? lo : v > hi ? hi : v;
    f64 tol = vh > 0 ? kit_px(5) / vh * (hi - lo) : 0;
    f64 r = l ? 1 : floor(v + 0.5);
    if (fabs(v - r) < tol) v = r;
    return v;
}

static void diamond(ImDrawList *dl, ImVec2 c, f32 r, u32 col)
{
    dl->AddQuadFilled(ImVec2(c.x, c.y - r), ImVec2(c.x + r, c.y), ImVec2(c.x, c.y + r), ImVec2(c.x - r, c.y), col);
}

// A key drawn by its ease: a point where the value moves at full speed, round where it moves slowly (an ease in is
// round on the side it arrives from, an ease out on the side it leaves by), a square for a hold.
static void key_shape(ImDrawList *dl, ImVec2 c, f32 r, u8 ease, u32 col)
{
    f32 tip = r * 1.25f;
    switch (ease) {
    case EASE_LINEAR: diamond(dl, c, tip, col); break;
    case EASE_SMOOTH: dl->AddCircleFilled(c, r, col, 16); break;
    case EASE_HOLD: dl->AddRectFilled(ImVec2(c.x - r * 0.9f, c.y - r * 0.9f), ImVec2(c.x + r * 0.9f, c.y + r * 0.9f), col); break;
    default:
        dl->PathClear();
        if (ease == EASE_IN) {
            dl->PathArcTo(c, r, IM_PI * 0.5f, IM_PI * 1.5f, 10);
            dl->PathLineTo(ImVec2(c.x + tip, c.y));
        } else {
            dl->PathArcTo(c, r, -IM_PI * 0.5f, IM_PI * 0.5f, 10);
            dl->PathLineTo(ImVec2(c.x - tip, c.y));
        }
        dl->PathFillConvex(col);
        break;
    }
}

enum {
    ED_DRAG_NONE, ED_DRAG_IN, ED_DRAG_OUT, ED_DRAG_RANGE, ED_DRAG_NEW, ED_DRAG_MENU, ED_DRAG_SEEK, ED_DRAG_KEYS,
    ED_DRAG_LEVEL, ED_DRAG_STRETCH, ED_DRAG_PAN, ED_DRAG_BAR
};

// The selected keys moved by the drag so far (dt on the axis), from where they were when it began. The grabbed key
// lands on a frame (or the playhead, with Shift) and its value snaps; the rest keep their places relative to it.
static void ed_drag_keys(f64 dt, f64 dfrac, f32 px_per_s, f32 vh, bool time_only, bool value_only)
{
    Editor &ed = g_app.editor;
    f64 dur = ed_duration();
    ed.edit = ed.drag_from;
    memcpy(ed.sel, ed.drag_sel, sizeof ed.sel);
    LaneKey g = ln_get(ed.drag_from, ed.drag_lane, ed.drag_key);
    if (value_only) dt = 0;
    if (time_only) dfrac = 0;
    f64 nt = ed_key_time(ed_joined() ? ed_s(ed_u(g.t) + dt) : g.t + dt, ed.player.pos, px_per_s, time_only);
    if (value_only) nt = g.t;
    dt = nt - g.t;
    f64 tmin = 1e300, tmax = -1e300;
    for (i32 l = 0; l < ED_LANES; l++)
        for (i32 k = 0; k < ln_count(ed.edit, l); k++) {
            if (!((ed.sel[l] >> k) & 1)) continue;
            f64 t = ln_get(ed.edit, l, k).t;
            tmin = t < tmin ? t : tmin;
            tmax = t > tmax ? t : tmax;
        }
    if (tmin > tmax) return;
    if (tmin + dt < 0) dt = -tmin;
    if (tmax + dt > dur) dt = dur - tmax;
    f64 range = ln_hi(ed.drag_lane) - ln_lo(ed.drag_lane);
    f64 df = (ln_snap(ed.drag_lane, g.v + dfrac * range, vh) - g.v) / range;
    for (i32 l = 0; l < ED_LANES; l++) {
        if (!ed.sel[l]) continue;
        for (i32 k = 0; k < ln_count(ed.edit, l); k++) {
            if (!((ed.sel[l] >> k) & 1)) continue;
            LaneKey q = ln_get(ed.edit, l, k);
            q.t += dt;
            q.v += df * (ln_hi(l) - ln_lo(l));
            q.v = q.v < ln_lo(l) ? ln_lo(l) : q.v > ln_hi(l) ? ln_hi(l) : q.v;
            ln_put(ed.edit, l, k, q);
        }
        ln_sort(ed.edit, l, &ed.sel[l]);
    }
    ed.dirty = true;
}

// A sound lane's kind, as its file says (MediaInfo.kinds): the mic, a game, chat, an app or the Mix; the master is
// the mix. A track the file doesn't say is an app's.
static TrackKind ed_track_kind(const MediaInfo &m, i32 slot)
{
    if (slot == EDIT_MASTER) return KIND_MIX;
    switch (media_kind(m, slot)) {
    case 'x': return KIND_MIX;
    case 'm': case 'e': case 'r': return KIND_MIC;
    case 'g': return KIND_GAME;
    case 'c': return KIND_CHAT;
    default: return KIND_APP;
    }
}

static u32 ed_rgba(u32 rgb, i32 alpha) { return IM_COL32((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255, alpha); }

struct EdRow {
    i32         lane;  // 0 zoom, 1 + slot, ED_COLOR + colour
    i32         wave;  // the waveform's track, -1 none
    i32         slot;  // the volume slot, -1 for the zoom and the colour
    f32         y0, y1;
    bool        scrolls; // one of the sound tracks, in the scrolled area
    const char *name;
};

// The timeline: a bar for the view, a ruler, the video with the trim or the pieces, the zoom's lane, a lane for each sound track
// (its waveform and its volume) and one for the whole mix. Lanes have their name and buttons on the left.
// Measures the waveforms again, from the video rather than its .wave
static void ed_refresh_wave()
{
    Editor &ed = g_app.editor;
    wave_close(&ed.wave);
    i32 tracks[MEDIA_MAX_TRACKS];
    i32 n = ed_tracks(ed.item.info, tracks, MEDIA_MAX_TRACKS);
    ed.wave = wave_open(ed.path, lib_wave_path(ed.item), ed.item.info.duration, ed.item.info.track_count, tracks, n,
                        g_app.config.wave_ms, WAVE_AGAIN);
    log_line("editor: audio preview measured again for %s", log_tag(ed.item.name).s);
}

// The preview's colour: the picture drawn again with a pixel shader in place of ImGui's, doing the sums of ffmpeg's eq
// filter (save.cpp, color_filter). eq works on the coded, limited-range luma around its middle (0.5 coded is 0.509 of
// the full range) and adds brightness in coded units (255/219 of the full range); it scales the chroma.
static ID3D11PixelShader *g_color_ps;
static ID3D11Buffer *g_color_cb;
static bool g_color_failed;

static bool color_shader_ready()
{
    if (g_color_ps && g_color_cb) return true;
    if (g_color_failed || !g_gpu.device) return false;
    static const char *const src =
        "cbuffer C : register(b0) { float4 eqv; };\n"
        "struct PS_INPUT { float4 pos : SV_POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; };\n"
        "sampler sampler0;\n"
        "Texture2D texture0;\n"
        "float4 main(PS_INPUT i) : SV_Target {\n"
        "  float4 c = i.col * texture0.Sample(sampler0, i.uv);\n"
        "  float y = dot(c.rgb, float3(0.2126, 0.7152, 0.0722));\n"
        "  float3 ch = c.rgb - y;\n"
        "  y = eqv.y * (y - 0.509) + 0.509 + eqv.x * 1.164;\n"
        "  return float4(saturate(y + ch * eqv.z), c.a);\n"
        "}\n";
    ID3DBlob *blob = 0, *err = 0;
    HRESULT hr = D3DCompile(src, strlen(src), 0, 0, 0, "main", "ps_4_0", 0, 0, &blob, &err);
    if (FAILED(hr) && err) log_line("editor: colour shader: %s", (const char *)err->GetBufferPointer());
    if (err) err->Release();
    if (SUCCEEDED(hr)) hr = g_gpu.device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), 0, &g_color_ps);
    if (blob) blob->Release();
    D3D11_BUFFER_DESC d = {};
    d.ByteWidth = 16;
    d.Usage = D3D11_USAGE_DYNAMIC;
    d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (SUCCEEDED(hr)) hr = g_gpu.device->CreateBuffer(&d, 0, &g_color_cb);
    if (FAILED(hr)) {
        log_line("editor: no colour preview (0x%08lx)", (unsigned long)hr);
        g_color_failed = true;
        return false;
    }
    return true;
}

// Runs while ImGui draws: the next draw (the picture) goes through the colour shader with the values given.
static void color_shader_on(const ImDrawList *, const ImDrawCmd *cmd)
{
    ID3D11DeviceContext *ctx = g_gpu.context;
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->Map(g_color_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, cmd->UserCallbackData, 16);
        ctx->Unmap(g_color_cb, 0);
    }
    ctx->PSSetShader(g_color_ps, 0, 0);
    ctx->PSSetConstantBuffers(0, 1, &g_color_cb);
}

// The picture from a to b, with the colour at the playhead.
static void ed_draw_picture(const Player &p, ImVec2 a, ImVec2 b)
{
    Editor &ed = g_app.editor;
    const EditRecord &e = ed.edit;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    i32 pic = adv_on() ? item_at(e, 0, ed.adv_u) : -1;
    if (adv_on() && pic < 0) { // a gap: black
        dl->AddRectFilled(a, b, IM_COL32(0, 0, 0, 255));
        return;
    }
    player_draw(p, a, b);
    f32 eqv[4] = {};
    bool any = false;
    for (i32 c = 0; c < EDIT_COLORS; c++) {
        f64 v = pic >= 0 ? item_level_at(e, e.items[pic].id, IKEY_COLOR + c, p.pos) : color_at(e, c, p.pos);
        if (fabs(v - 1) > 0.001) any = true;
        eqv[c] = (f32)color_eq(c, v);
    }
    ID3D11ShaderResourceView *shown = player_picture(p);
    if (any && shown && color_shader_ready()) {
        dl->AddCallback(color_shader_on, eqv, sizeof eqv);
        dl->AddImage((ImTextureID)(intptr_t)shown, a, b);
        dl->AddCallback(ImDrawCallback_ResetRenderState, 0);
    }
    // Fades to black over it (a crossfade shows as a cut: one video plays at a time)
    f64 g = pic >= 0 ? item_fade_gain(e, ed_duration(), pic, p.pos) : fade_gain(e, ed_duration(), ed_play_piece(), p.pos);
    if (g < 0.999) dl->AddRectFilled(a, b, IM_COL32(0, 0, 0, (i32)((1 - g) * 255)));
}

// The wheel and the middle button over an editor's work area. The wheel pans; with Alt it zooms around the mouse,
// with Alt and Shift around the playhead. Shift alone sets the rows' height, and over the track names (left of bx0,
// between area0 and area1) the wheel scrolls them when they don't all fit. The middle button pans wherever it's
// pressed, when `idle` (no drag is held).
static void ed_view_input(bool over, bool idle, f32 bx0, f32 bx1, f32 area0, f32 area1, f32 lane_h, f32 max_scroll,
                          f64 play_u)
{
    Editor &ed = g_app.editor;
    ImGuiIO &io = ImGui::GetIO();
    f32 mx = io.MousePos.x, my = io.MousePos.y, bw = bx1 - bx0;
    f64 span = ed.view_span, alen = ed_axis_len();
    if (over && (io.MouseWheel != 0 || io.MouseWheelH != 0)) {
        f32 wh = io.MouseWheel;
        if (wh && io.KeyAlt) {
            f64 u = ed.view_from + (f64)(mx - bx0) / bw * span;
            u = u < 0 ? 0 : u > alen ? alen : u;
            ed_view_zoom(pow(0.75, wh), !io.KeyShift && mx >= bx0 && mx < bx1 ? u : play_u);
        } else if (wh && io.KeyShift) {
            Config &cfg = g_app.config;
            i32 v = (i32)(lane_h / kit_px(1) + 0.5f) + (wh > 0 ? 6 : -6);
            cfg.editor_lane = v < 36 ? 36 : v > 160 ? 160 : v;
            config_save(cfg, g_app.paths);
        } else if (wh && my >= area0 && my < area1 && mx < bx0 && max_scroll > 0) {
            ed.lane_scroll -= wh * lane_h * 0.6f;
        } else {
            ed_view_pan(-(wh + io.MouseWheelH) * span * 0.15);
        }
    }
    if (over && idle && ImGui::IsMouseClicked(ImGuiMouseButton_Middle)) {
        ed.lane_drag = ED_DRAG_PAN;
        ed.drag_mx = mx;
        ed.drag_t = ed.view_from;
    }
    if (ed.lane_drag == ED_DRAG_PAN) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Middle)) {
            ed.view_from = ed.drag_t - (mx - ed.drag_mx) / bw * span;
            ed_view_clamp();
        } else {
            ed.lane_drag = ED_DRAG_NONE;
        }
    }
    ed.lane_scroll = ed.lane_scroll < 0 ? 0 : ed.lane_scroll > max_scroll ? max_scroll : ed.lane_scroll;
}

// An editor's view bar: the whole axis, with a window on the work area (the part shown), as the Timeline's
// (wa_view_bar). With `shift_zoom`, Shift on an end zooms around the playhead. `mark_a`..`mark_z`: the stretch the
// bar marks (the clip kept).
static void ed_view_bar(const char *id, ImDrawList *dl, f32 bx0, f32 bx1, f32 bar_y, f32 bar_h, f64 play_u,
                        f64 mark_a, f64 mark_z, bool shift_zoom)
{
    Editor &ed = g_app.editor;
    static WaBarHold hold;
    f64 alen = ed_axis_len(), from = ed.view_from, to = ed.view_from + ed.view_span;
    WaBarIo io = wa_view_bar(id, &hold, bx0, bx1, bar_y, bar_h, 0, alen, alen < 0.5 ? alen : 0.5, play_u, shift_zoom,
                             &from, &to);
    if (io.moved) {
        ed.view_from = from;
        ed.view_span = to - from;
        ed_view_clamp();
    }
    ed.lane_drag = ImGui::IsItemActive() ? ED_DRAG_BAR : ed.lane_drag == ED_DRAG_BAR ? ED_DRAG_NONE : ed.lane_drag;
    if (io.all) {
        ed.view_from = 0;
        ed.view_span = alen;
    }
    auto bx = [&](f64 t) { return bx0 + (f32)(t / alen) * (bx1 - bx0); };
    wa_draw_viewbar(dl, bx0, bx1, bar_y, bx(ed.view_from), bx(ed.view_from + ed.view_span), io.hot, bx(mark_a),
                    bx(mark_z), bx(play_u));
}

// The axis time between frames on an editor's picture strip, for frames at least `least` apart: the first of a
// few round steps, so the frames sit on a fixed grid that a pan moves with the footage, as the Timeline's
// (tl_thumb_step).
static f64 ed_strip_step(f64 least)
{
    static const f64 steps[] = {0.1, 0.25, 0.5, 1, 2, 4, 10, 20, 30, 60, 120, 300, 600, 1800, 3600};
    for (f64 st : steps)
        if (st >= least) return st;
    return least;
}

static void ed_timeline(ImVec2 o, f32 w, f32 h)
{
    Editor &ed = g_app.editor;
    Library &lib = g_app.library;
    Player &p = ed.player;
    ImGuiIO &io = ImGui::GetIO();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 fh = ImGui::GetFrameHeight();
    f64 dur = ed_duration();
    if (dur <= 0) return;
    // The axis (u) is the joined pieces' or the file's (ed_joined); keys and pieces are in the file's time (t).
    bool joined = ed_joined();
    f64 alen = ed_axis_len(), play_u = ed_play_u();
    EditPiece pc[EDIT_MAX_PIECES];
    f64 pstart[EDIT_MAX_PIECES + 1] = {}; // where each piece starts on the axis
    i32 np = 0;
    auto read_pieces = [&]() {
        np = pieces_of(ed.edit, dur, pc);
        for (i32 i = 0; i < np; i++) pstart[i + 1] = pstart[i] + pc[i].to - pc[i].from;
        alen = ed_axis_len();
    };
    read_pieces();
    ed_view_clamp();
    if (!p.paused && ed.lane_drag == ED_DRAG_NONE && (play_u < ed.view_from || play_u > ed.view_from + ed.view_span)) {
        ed.view_from = play_u - ed.view_span * 0.05; // follow the playhead a page at a time
        ed_view_clamp();
    }
    f64 from = ed.view_from, span = ed.view_span;

    f32 gut = kit_px(176), gap = kit_px(3), round = kit_px(6);
    f32 bx0 = o.x + gut, bx1 = o.x + w, bw = bx1 - bx0;
    if (bw < kit_px(40)) return;
    f32 bar_h = wa_viewbar_h(), ruler_h = wa_ruler_h(), video_h = kit_px(46), lane_h = ed_lane_h(), vh = lane_h - 2 * ln_pad();
    auto xu_of = [&](f64 u) { return bx0 + (f32)((u - from) / span) * bw; };
    auto u_of = [&](f32 x) {
        f64 u = from + (f64)(x - bx0) / bw * span;
        return u < 0 ? 0 : u > alen ? alen : u;
    };
    // A moment in the file on screen (far off it when it's cut out), and the moment under x.
    auto x_of = [&](f64 t) {
        f64 u = ed_u(t);
        return u < 0 ? -1e7f : xu_of(u);
    };
    auto t_of = [&](f32 x) { return ed_s(u_of(x)); };
    f32 mx = io.MousePos.x, my = io.MousePos.y;
    bool over = ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(o, ImVec2(o.x + w, o.y + h), false);

    i32 tracks[MEDIA_MAX_TRACKS];
    i32 nt = ed_tracks(ed.item.info, tracks, MEDIA_MAX_TRACKS);
    // Pin active, the Timeline's switch (wa_pin_order): only the sound tracks with sound in the view have a lane, in
    // their order; one not measured yet counts as having sound. The lanes come and go easing (wa_lanes_ease).
    static WaLanes lanes_drawn;
    static i8 pin_pos[MEDIA_MAX_TRACKS];
    i32 shown = 0;
    {
        bool loud[MEDIA_MAX_TRACKS];
        f32 px = kit_px(8);
        for (i32 i = 0; i < nt; i++) {
            loud[i] = !g_app.config.timeline_pin || !ed.wave;
            for (f32 x = bx0; x < bx1 && !loud[i]; x += px) {
                f64 t0 = t_of(x), t1 = t_of(x + px);
                f32 pk = 0;
                loud[i] = !wave_peak(ed.wave, i, ImMin(t0, t1), ImMax(t0, t1), &pk) || pk >= WA_PIN_LEVEL;
            }
        }
        shown = wa_pin_order(loud, nt, pin_pos);
        static char keys[MEDIA_MAX_TRACKS][8]; // a track's lane goes with its number
        for (i32 i = 0; i < nt; i++) snprintf(keys[i], sizeof keys[i], "%d", tracks[i]);
        wa_lanes_ease(lanes_drawn, pin_pos, nt, false, lane_h + gap, false,
                      [&](i32 k) { return (const char *)keys[k]; });
    }
    f32 bar_y = o.y, ruler_y = bar_y + bar_h + kit_px(6), video_y = ruler_y + ruler_h;
    f32 zoom_y = video_y + video_h + gap, color_y = zoom_y + lane_h + gap, mix_y = color_y + lane_h + gap;
    f32 area0 = nt ? mix_y + lane_h + gap : mix_y;
    f32 content = shown * (lane_h + gap);
    f32 area1 = o.y + h;
    if (area1 > area0 + content) area1 = area0 + content;
    if (area1 < area0) area1 = area0;
    f32 max_scroll = content - (area1 - area0) > 0 ? content - (area1 - area0) : 0;
    f32 lanes_y1 = nt ? area1 : color_y + lane_h;

    ed_view_input(over, ed.lane_drag == ED_DRAG_NONE, bx0, bx1, area0, area1, lane_h, max_scroll, play_u);
    ed_view_bar("##view", dl, bx0, bx1, bar_y, bar_h, play_u, joined ? 0 : ed_in(), joined ? alen : ed_out(),
                true);
    from = ed.view_from;
    span = ed.view_span;

    // Shift and a drag on the ruler or the picture's strip draws a new in and out, as on the Timeline. On the ruler
    // their ends and the band between are taken hold of; everywhere else a press moves the playhead. Shift on an end
    // lands it on the clip's start or end or the playhead when close; the band lands on the playhead when close.
    // Dragging an end or the band shows its frame, and the playhead goes back once it's let go. On joined pieces
    // there's no in and out; in Advanced the strip holds the pieces: a click selects one (Shift or Ctrl adds more),
    // an edge drags to trim it (Shift catches the playhead and the other pieces' edges), and the body drags it to
    // another place in the order.
    ImGui::SetCursorScreenPos(ImVec2(bx0, ruler_y));
    ImGui::InvisibleButton("##scrub", ImVec2(bw, ruler_h + video_h), ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
    uit_item("editor scrub");
    bool scrub_hot = ImGui::IsItemHovered();
    uit_target("Editor video", ImVec2(bx0, video_y), ImVec2(bx0 + bw, video_y + video_h), t_of(bx0), t_of(bx0 + bw));
    uit_target("Editor axis", ImVec2(bx0, video_y), ImVec2(bx1, video_y + video_h), from, from + span);
    f64 mouse_t = t_of(mx);
    bool on_ruler = my >= ruler_y && my < video_y;
    f32 grab = wa_grab();
    bool near_in = !joined && on_ruler && fabsf(mx - x_of(ed_in())) <= grab;
    bool near_out = !joined && on_ruler && !near_in && fabsf(mx - x_of(ed_out())) <= grab;
    bool on_band = !joined && on_ruler && !near_in && !near_out && mouse_t > ed_in() && mouse_t < ed_out();
    {
        const f64 least = 0.2;
        static f64 grab_play, grab_in, grab_out, grab_off;
        auto near_play = [&](f64 t) { return fabsf(x_of(t) - x_of(grab_play)) <= grab; };
        // With Shift, an end catches the nearest edge that comes close on screen: the clip's start or end, or the
        // playhead (where it was when the drag began)
        auto snap_edge = [&](f64 t) {
            f32 best = kit_px(10);
            f64 to = t;
            const f64 edges[] = {0.0, dur, grab_play};
            for (i32 i = 0; i < COUNT(edges); i++) {
                f32 d = fabsf(x_of(edges[i]) - x_of(t));
                if (d <= best) { best = d; to = edges[i]; }
            }
            return to;
        };
        auto set = [&](f64 a, f64 z) { ed_set_trim(a, z); };
        if (ImGui::IsItemActivated()) {
            ed.drag_mx = mx;
            ed.drag_moved = false;
            grab_play = p.pos;
            grab_in = ed_in();
            grab_out = ed_out();
            grab_off = mouse_t - grab_in;
            ed.drag_t = mouse_t;
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) ed.lane_drag = ED_DRAG_MENU;
            else if (near_in) ed.lane_drag = ED_DRAG_IN;
            else if (near_out) ed.lane_drag = ED_DRAG_OUT;
            else if (io.KeyShift && !joined) ed.lane_drag = ED_DRAG_NEW;
            else if (on_band) ed.lane_drag = ED_DRAG_RANGE;
            else {
                ed.lane_drag = ED_DRAG_SEEK;
                p.scrubbing = true;
                player_seek(&p, mouse_t);
            }
        }
        if (ImGui::IsItemActive() && ImGui::IsMousePosValid()) {
            if (fabsf(mx - ed.drag_mx) > kit_px(4)) ed.drag_moved = true;
            bool keep = io.KeyShift;
            f64 show = -1; // the frame to show while dragging
            if (ed.lane_drag == ED_DRAG_SEEK) {
                if (mouse_t < p.pos - 0.02 || mouse_t > p.pos + 0.02) ed_seek_u(u_of(mx));
            } else if (ed.lane_drag == ED_DRAG_NEW && ed.drag_moved) {
                f64 a = ImMin(ed.drag_t, mouse_t), z = ImMax(ed.drag_t, mouse_t);
                if (z - a < least) z = ImMin(a + least, dur);
                set(a, z);
            } else if (ed.lane_drag == ED_DRAG_RANGE && ed.drag_moved) {
                f64 len = grab_out - grab_in, to = mouse_t - grab_off;
                if (near_play(to)) to = grab_play;
                else if (near_play(to + len)) to = grab_play - len;
                to = to + len > dur ? dur - len : to < 0 ? 0 : to;
                set(to, to + len);
                show = to;
            } else if (ed.lane_drag == ED_DRAG_IN || ed.lane_drag == ED_DRAG_OUT) {
                f64 t = keep ? snap_edge(mouse_t) : mouse_t;
                if (ed.lane_drag == ED_DRAG_IN) {
                    set(ImMin(t, ed_out() - least), ed_out());
                    show = ed_in();
                } else {
                    set(ed_in(), ImMax(t, ed_in() + least));
                    show = ed_out();
                }
            }
            if (show >= 0) {
                p.scrubbing = true;
                player_seek(&p, show);
            } else if (ed.lane_drag != ED_DRAG_SEEK && p.scrubbing) {
                p.scrubbing = false;
                player_seek(&p, grab_play);
            }
        }
        if (ImGui::IsItemDeactivated()) {
            bool moved_ends = ed.lane_drag == ED_DRAG_IN || ed.lane_drag == ED_DRAG_OUT || ed.lane_drag == ED_DRAG_RANGE;
            if (ed.lane_drag == ED_DRAG_MENU && !ed.drag_moved && !joined && on_ruler && mouse_t >= ed_in() &&
                mouse_t <= ed_out())
                ImGui::OpenPopup("##inout_menu"); // a right click on the in and out
            if (p.scrubbing || moved_ends) {
                p.scrubbing = false;
                player_seek(&p, moved_ends ? grab_play : p.pos);
            }
            ed.lane_drag = ED_DRAG_NONE;
        }
        if (ed.lane_drag == ED_DRAG_IN || ed.lane_drag == ED_DRAG_OUT || (scrub_hot && ed.lane_drag == ED_DRAG_NONE && (near_in || near_out)))
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        else if (ed.lane_drag == ED_DRAG_RANGE || (scrub_hot && ed.lane_drag == ED_DRAG_NONE && on_band))
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    }
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("##inout_menu")) {
        if (kit_menu_item(ICON_CLOSE, "Clear in and out")) ed_clear_trim();
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
    read_pieces(); // as the drags and the menu left them
    f32 in_x = x_of(ed_in()), out_x = x_of(ed_out());

    // The ruler: a label every 70 px or more, small ticks between.
    dl->AddRectFilled(ImVec2(bx0, ruler_y), ImVec2(bx1, ruler_y + ruler_h), col32(COL_PANEL), round, ImDrawFlags_RoundCornersTop);
    {
        static const f64 steps[] = {0.1, 0.2, 0.5, 1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600, 7200, 14400};
        f64 step = steps[COUNT(steps) - 1];
        for (i32 i = 0; i < COUNT(steps); i++)
            if (steps[i] / span * bw >= kit_px(70)) { step = steps[i]; break; }
        f64 minor = step / 5;
        dl->PushClipRect(ImVec2(bx0, ruler_y), ImVec2(bx1, ruler_y + ruler_h), true);
        ImGui::PushFont(g_font_small);
        for (i64 i = (i64)floor(from / minor), last = (i64)ceil((from + span) / minor); i <= last; i++) {
            f32 x = floorf(xu_of(i * minor));
            bool major = i % 5 == 0;
            f32 th = major ? ruler_h * 0.42f : ruler_h * 0.2f;
            dl->AddRectFilled(ImVec2(x, ruler_y + ruler_h - th), ImVec2(x + kit_px(1), ruler_y + ruler_h), col32(major ? COL_DIM : COL_FAINT));
            if (major) {
                char lt[32];
                fmt_time(i * minor, lt, sizeof lt, step < 1);
                dl->AddText(ImVec2(x + kit_px(4), ruler_y + kit_px(2)), col32(COL_DIM), lt);
            }
        }
        ImGui::PopFont();
        dl->PopClipRect();
    }

    // The video: frames from the file's strip at the picture's shape, one at each step of a fixed grid on the axis
    // (ed_strip_step) and cut off where the footage ends, as on the Timeline's video row.
    {
        f32 y0 = video_y, y1 = video_y + video_h;
        dl->AddRectFilled(ImVec2(bx0, y0), ImVec2(bx1, y1), col32(COL_PANEL2));
        dl->PushClipRect(ImVec2(bx0, y0), ImVec2(bx1, y1), true);
        if (lib_want_strip(ed.item) && lib.strip_frames > 0) {
            f32 aspect = ed.item.info.height > 0 ? (f32)ed.item.info.width / ed.item.info.height : 16.f / 9;
            f32 tile = floorf(video_h * (aspect > 0.3f ? aspect : 1.f));
            f64 step = ed_strip_step(tile / bw * span);
            for (f64 u = floor(from / step) * step; u < from + span && u < alen; u += step) {
                f32 xa = floorf(xu_of(u)), xb = ImMin(floorf(xu_of(alen)), xa + tile);
                i32 f = (i32)(ed_s(u) / dur * lib.strip_frames);
                f = f < 0 ? 0 : f >= lib.strip_frames ? lib.strip_frames - 1 : f;
                f32 u0 = (f32)f / lib.strip_frames, u1 = (f32)(f + 1) / lib.strip_frames;
                dl->PushClipRect(ImVec2(xa, y0), ImVec2(xb, y1), true);
                dl->AddImage((ImTextureID)(intptr_t)lib.strip, ImVec2(xa, y0), ImVec2(xa + tile, y1), ImVec2(u0, 0),
                             ImVec2(u1, 1));
                dl->PopClipRect();
                dl->AddLine(ImVec2(xa + 0.5f, y0), ImVec2(xa + 0.5f, y1), col32(COL_BG, 0.8f));
            }
        }
        // The transitions: black shading over the fades, a light band over each crossfade
        {
            Transitions tr = transitions_of(ed.edit, pc, np, dur);
            f64 a0 = joined ? 0 : pc[0].from, a1 = joined ? alen : pc[0].to;
            u32 dark = IM_COL32(0, 0, 0, 200), clear = IM_COL32(0, 0, 0, 0);
            auto shade = [&](f64 u0, f64 u1, bool dark_left) {
                f32 x0 = xu_of(u0), x1 = xu_of(u1);
                if (x1 - x0 >= 1)
                    dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y1), dark_left ? dark : clear, dark_left ? clear : dark,
                                                dark_left ? clear : dark, dark_left ? dark : clear);
            };
            if (tr.fade_in > 0) shade(a0, a0 + tr.fade_in, true);
            if (tr.fade_out > 0) shade(a1 - tr.fade_out, a1, false);
            for (i32 i = 1; joined && i < np; i++) {
                f64 half = tr.len[i] / 2;
                if (tr.into[i] == TRANS_FADE) {
                    shade(pstart[i] - half, pstart[i], false);
                    shade(pstart[i], pstart[i] + half, true);
                } else if (tr.into[i] == TRANS_CROSS) {
                    dl->AddRectFilled(ImVec2(xu_of(pstart[i] - half), y0), ImVec2(xu_of(pstart[i] + half), y1), col32(COL_TEXT, 0.25f));
                }
            }
        }
        // The pieces: a gap at each cut
        if (joined) {
            f32 gw = kit_px(4);
            for (i32 i = 1; i < np; i++) {
                f32 x = xu_of(pstart[i]);
                dl->AddRectFilled(ImVec2(x - gw / 2, y0), ImVec2(x + gw / 2, y1), col32(COL_BG));
            }
        }
        dl->PopClipRect();
    }

    // The lanes, top to bottom: the zoom, the colour (the value picked in its gutter), the mix, the sound tracks
    // (scrolled).
    EdRow rows[MEDIA_MAX_TRACKS + 3];
    i32 nr = 0;
    rows[nr++] = {0, -1, -1, zoom_y, zoom_y + lane_h, false, "Zoom"};
    ed.color_pick = ed.color_pick < 0 || ed.color_pick >= EDIT_COLORS ? 0 : ed.color_pick;
    rows[nr++] = {ED_COLOR + ed.color_pick, -1, -1, color_y, color_y + lane_h, false, COLOR_NAMES[ed.color_pick]};
    if (nt) rows[nr++] = {1 + EDIT_MASTER, -1, EDIT_MASTER, mix_y, mix_y + lane_h, false, "Mix"};
    for (i32 i = 0; i < nt; i++) { // each in its place as drawn (wa_lanes_ease), as much of it as has opened
        if (pin_pos[i] < 0) continue;
        f32 ry = area0 + lanes_drawn.place[i] * lanes_drawn.h - ed.lane_scroll;
        rows[nr++] = {1 + tracks[i], i, tracks[i], ry, ry + lane_h * lanes_drawn.open[i], true,
                      ed.item.info.tracks[tracks[i]]};
    }

    auto row_at = [&](f32 y) -> i32 {
        for (i32 r = 0; r < nr; r++) {
            if (rows[r].scrolls && (y < area0 || y >= area1)) continue;
            if (y >= rows[r].y0 && y < rows[r].y1) return r;
        }
        return -1;
    };
    auto key_at = [&](i32 r, f32 x, f32 y) -> i32 {
        i32 l = rows[r].lane, best = -1;
        f32 bd = kit_px(8) * kit_px(8);
        for (i32 k = 0; k < ln_count(ed.edit, l); k++) {
            LaneKey q = ln_get(ed.edit, l, k);
            f32 dx = x - x_of(q.t), dy = y - ln_y(l, q.v, rows[r].y0, rows[r].y1);
            if (dx * dx + dy * dy < bd) {
                bd = dx * dx + dy * dy;
                best = k;
            }
        }
        return best;
    };

    // Pressing a lane: on a key, select it (Shift adds or takes it away) and drag the selection; Ctrl or a double-click
    // off a key adds one; on a flat stretch between two keys, drag its level; on a track with no keys, drag its whole
    // volume; anywhere else, move the playhead.
    ImGui::SetCursorScreenPos(ImVec2(bx0, zoom_y));
    ImGui::InvisibleButton("##lanes", ImVec2(bw, lanes_y1 - zoom_y > 1 ? lanes_y1 - zoom_y : 1));
    bool lanes_hot = ImGui::IsItemHovered();
    static bool keep_sel; // the press chose the selection, so letting go without moving leaves it
    if (ImGui::IsItemActivated()) {
        i32 r = row_at(my);
        ed.drag_mx = mx;
        ed.drag_my = my;
        ed.drag_moved = false;
        ed.lane_drag = ED_DRAG_NONE;
        keep_sel = false;
        if (r >= 0) {
            const EdRow &row = rows[r];
            i32 l = row.lane, k = key_at(r, mx, my);
            f64 mt = t_of(mx);
            bool dbl = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
            if (k < 0 && (dbl || io.KeyCtrl)) {
                f64 v = dbl ? ln_snap(l, ln_v_of(l, my, row.y0, row.y1), vh) : ln_value_at(ed.edit, l, mt);
                ed_sel_clear();
                k = ed_put_key(l, floor(mt / ed_frame() + 0.5) * ed_frame(), v);
                if (k >= 0) ed.sel[l] |= 1ull << k;
                keep_sel = true;
            } else if (k >= 0 && io.KeyShift) {
                ed.sel[l] ^= 1ull << k;
                keep_sel = true;
                if (!((ed.sel[l] >> k) & 1)) k = -2; // taken away: nothing to drag
            } else if (k >= 0 && !((ed.sel[l] >> k) & 1)) {
                ed_sel_clear();
                ed.sel[l] |= 1ull << k;
                keep_sel = true;
            }
            if (k >= 0) {
                ed.lane_drag = ED_DRAG_KEYS;
                ed.drag_lane = l;
                ed.drag_key = k;
                ed.drag_from = ed.edit;
                memcpy(ed.drag_sel, ed.sel, sizeof ed.sel);
            } else if (k == -1) {
                i32 seg = -1, n = ln_count(ed.edit, l);
                for (i32 i = 0; l && i + 1 < n; i++) {
                    LaneKey a = ln_get(ed.edit, l, i), b = ln_get(ed.edit, l, i + 1);
                    if (a.t <= mt && mt <= b.t && fabs(a.v - b.v) < 1e-4 && a.ease != EASE_HOLD &&
                        fabsf(my - ln_y(l, a.v, row.y0, row.y1)) < kit_px(6)) {
                        seg = i;
                        break;
                    }
                }
                ed.drag_lane = l;
                if (seg >= 0) {
                    ed.lane_drag = ED_DRAG_STRETCH;
                    ed.drag_key = seg;
                    ed.drag_t = ln_get(ed.edit, l, seg).v;
                } else if (ln_is_volume(l) && !n) {
                    ed.lane_drag = ED_DRAG_LEVEL;
                    ed.drag_t = 1 + ed.edit.boost[l - 1];
                } else {
                    if (!io.KeyShift) ed_sel_clear();
                    ed.lane_drag = ED_DRAG_SEEK;
                    p.scrubbing = true;
                    player_seek(&p, mt);
                }
            }
        }
    }
    if (ImGui::IsItemActive()) {
        if (fabsf(mx - ed.drag_mx) > kit_px(3) || fabsf(my - ed.drag_my) > kit_px(3)) ed.drag_moved = true;
        f64 dfrac = -(f64)(my - ed.drag_my) / vh, mt = t_of(mx);
        i32 l = ed.drag_lane;
        if (ed.lane_drag == ED_DRAG_KEYS && ed.drag_moved) {
            ed_drag_keys((mx - ed.drag_mx) / bw * span, dfrac, (f32)(bw / span), vh, io.KeyShift, io.KeyCtrl);
        } else if (ed.lane_drag == ED_DRAG_LEVEL && ed.drag_moved && ln_is_volume(l)) {
            ed.edit.boost[l - 1] = (f32)(ln_snap(l, ed.drag_t + dfrac * 2, vh) - 1);
            ed.dirty = true;
        } else if (ed.lane_drag == ED_DRAG_STRETCH && ed.drag_moved && l > 0 && ed.drag_key + 1 < ln_count(ed.edit, l)) {
            f32 v = (f32)ln_snap(l, ed.drag_t + dfrac * 2, vh);
            ln_levels(ed.edit, l)[ed.drag_key].v = ln_levels(ed.edit, l)[ed.drag_key + 1].v = v;
            ed.dirty = true;
        } else if (ed.lane_drag == ED_DRAG_SEEK) {
            if (mt < p.pos - 0.02 || mt > p.pos + 0.02) player_seek(&p, mt);
        }
    } else if (ImGui::IsItemDeactivated()) {
        if (ed.lane_drag == ED_DRAG_KEYS && !ed.drag_moved) {
            if (!keep_sel) {
                ed_sel_clear();
                ed.sel[ed.drag_lane] |= 1ull << ed.drag_key;
            }
            if (ed.drag_key < ln_count(ed.edit, ed.drag_lane)) player_seek(&p, ln_get(ed.edit, ed.drag_lane, ed.drag_key).t);
        } else if ((ed.lane_drag == ED_DRAG_LEVEL || ed.lane_drag == ED_DRAG_STRETCH) && !ed.drag_moved) {
            ed_sel_clear();
            player_seek(&p, t_of(ed.drag_mx));
        } else if (ed.lane_drag == ED_DRAG_SEEK) {
            p.scrubbing = false;
            player_seek(&p, p.pos);
        }
        if (ed.lane_drag != ED_DRAG_PAN) ed.lane_drag = ED_DRAG_NONE;
    }
    if (lanes_hot && ed.lane_drag == ED_DRAG_NONE) {
        i32 r = row_at(my);
        if (r >= 0 && key_at(r, mx, my) >= 0) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }

    // Right-click: the keys' eases, copy and delete; off a key, add one, paste, select or reset the lane.
    if (lanes_hot && ImGui::IsMouseClicked(ImGuiMouseButton_Right) && ed.lane_drag == ED_DRAG_NONE) {
        i32 r = row_at(my);
        if (r >= 0) {
            i32 l = rows[r].lane, k = key_at(r, mx, my);
            ed.menu_lane = l;
            ed.menu_key = k;
            ed.menu_t = floor(t_of(mx) / ed_frame() + 0.5) * ed_frame();
            ed.menu_v = ln_snap(l, ln_v_of(l, my, rows[r].y0, rows[r].y1), vh);
            if (k >= 0 && !((ed.sel[l] >> k) & 1)) {
                ed_sel_clear();
                ed.sel[l] |= 1ull << k;
            }
            ImGui::OpenPopup("lane_menu");
        }
    }
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("lane_menu")) {
        i32 l = ed.menu_lane;
        if (ed.menu_key >= 0 && ed_sel_count()) {
            static const char *const eases[EASE_COUNT] = {"Linear", "Smooth", "Ease in", "Ease out", "Hold"};
            i32 common = ed_sel_ease();
            for (i32 i = 0; i < EASE_COUNT; i++)
                if (kit_menu_item(common == i ? ICON_CHECK : "", eases[i])) ed_set_ease(i);
            ImGui::Separator();
            if (kit_menu_item(ICON_COPY, "Copy")) ed_copy();
            if (kit_menu_item(ICON_DELETE, "Delete", true)) ed_delete_selected();
        } else {
            if (ln_count(ed.edit, l) < ln_cap(l) && kit_menu_item(ICON_ADD, "Add a key here")) {
                ed_sel_clear();
                i32 k = ed_put_key(l, ed.menu_t, ed.menu_v);
                if (k >= 0) ed.sel[l] |= 1ull << k;
            }
            if (ed.clip_count && kit_menu_item(ICON_PASTE, "Paste at the playhead")) ed_paste(p.pos);
            if (ln_count(ed.edit, l) && kit_menu_item(ICON_SELECT_ALL, "Select the lane's keys")) {
                ed_sel_clear();
                ed.sel[l] = bits_all(ln_count(ed.edit, l));
            }
            ImGui::Separator();
            static const char *const resets[EDIT_COLORS] = {"Reset the brightness", "Reset the contrast", "Reset the saturation"};
            const char *reset = !l ? "Reset the zoom" : l >= ED_COLOR ? resets[l - ED_COLOR] : "Reset the volume";
            if (kit_menu_item(ICON_UNDO, reset, true)) {
                if (l) ln_level_count(ed.edit, l) = 0;
                else ed.edit.key_count = 0;
                if (ln_is_volume(l)) ed.edit.boost[l - 1] = 0;
                ed.sel[l] = 0;
                ed.dirty = true;
            }
            if (ln_is_volume(l) && kit_menu_item(ICON_REFRESH, "Refresh the audio preview")) ed_refresh_wave();
        }
        ImGui::EndPopup();
    }
    kit_popup_style_pop();

    // Each lane: its gutter (mute, solo, a key at the playhead, the name and the value there), then its body.
    f64 in_s = ed_in(), out_s = ed_out();
    static ImVec2 pts[4096];
    for (i32 r = 0; r < nr; r++) {
        const EdRow &row = rows[r];
        if (row.scrolls && (row.y1 <= area0 || row.y0 >= area1)) continue;
        i32 l = row.lane, s = row.slot;
        f32 y0 = row.y0, y1 = row.y1;
        if (row.scrolls) ImGui::PushClipRect(ImVec2(o.x, area0), ImVec2(bx1, area1), true);
        bool muted = s >= 0 && ed.edit.muted[s];
        dl->AddRectFilled(ImVec2(o.x, y0), ImVec2(bx0 - gap, y1), col32(COL_PANEL), round, ImDrawFlags_RoundCornersLeft);
        dl->AddRectFilled(ImVec2(bx0, y0), ImVec2(bx1, y1), col32(COL_PANEL), round, ImDrawFlags_RoundCornersRight);
        ed_bands(dl, bx0, bx1 - round, from, span, y0, y1);
        // A track's colour is its kind's, grey when it isn't heard (muted, or another soloed) as on the Timeline
        bool heard = !muted && (s == EDIT_MASTER || ed.solo < 0 || ed.solo == s);
        u32 kind_col = s >= 0 ? kind_rgb(ed_track_kind(ed.item.info, s)) : 0;
        if (s >= 0 && !heard) kind_col = tl_lane_grey(kind_col);
        if (s >= 0) { // the kind of track, as a strip down the gutter's left edge, and the Timeline's ground
            dl->AddRectFilled(ImVec2(o.x, y0), ImVec2(o.x + kit_px(3), y1), ed_rgba(kind_col, 220), round,
                              ImDrawFlags_RoundCornersLeft);
            dl->PushClipRect(ImVec2(bx0, y0), ImVec2(bx1, y1), true);
            tl_lane_ground(dl, xu_of(0), xu_of(alen), y0, y1 - y0, kind_col, kit_px(1));
            dl->PopClipRect();
        }

        ImGui::PushID(l);
        f32 gx = o.x + kit_px(6), by = floorf((y0 + y1 - fh) / 2);
        if (s >= 0) {
            ImGui::SetCursorScreenPos(ImVec2(gx, by));
            kit_next_tip(muted ? "Unmute this track" : "Mute this track");
            if (kit_icon_button(muted ? ICON_MUTE : ICON_VOLUME, "##mute", KIT_GHOST, true, muted)) {
                ed.edit.muted[s] = !muted;
                ed.dirty = true;
                muted = !muted;
            }
            bool solo = ed.solo == s;
            ImGui::SetCursorScreenPos(ImVec2(gx + fh + kit_px(2), by));
            kit_next_tip(solo ? "Hear every track" : "Hear only this track");
            if (kit_icon_button(ICON_SOLO, "##solo", KIT_GHOST, true, solo)) {
                ed.solo = solo ? -1 : s;
                log_line("editor: solo %d", ed.solo);
            }
        } else if (l >= ED_COLOR) {
            ImGui::SetCursorScreenPos(ImVec2(gx, by));
            kit_next_tip("Which colour this lane shows");
            if (kit_icon_button(ICON_COLOR, "##pick", KIT_GHOST)) ImGui::OpenPopup("color_pick");
            kit_popup_style_push(6);
            if (ImGui::BeginPopup("color_pick")) {
                for (i32 c = 0; c < EDIT_COLORS; c++)
                    if (kit_menu_item(c == ed.color_pick ? ICON_CHECK : "", COLOR_NAMES[c])) ed.color_pick = c;
                ImGui::EndPopup();
            }
            kit_popup_style_pop();
        }
        i32 here = ln_key_at(ed.edit, l, p.pos);
        ImGui::SetCursorScreenPos(ImVec2(gx + 2 * (fh + kit_px(2)), by));
        kit_next_tip(here >= 0 ? "Delete this key" : "Add a key at the playhead", here >= 0 ? "Del or Backspace" : "K");
        if (kit_icon_button(here >= 0 ? ICON_DELETE : ICON_ADD, "##key", KIT_GHOST, here >= 0 || ln_count(ed.edit, l) < ln_cap(l))) {
            if (here >= 0) {
                ln_erase(ed.edit, l, here, &ed.sel[l]);
                ed.dirty = true;
            } else {
                ed_sel_clear();
                i32 k = ed_put_key(l, p.pos, ln_value_at(ed.edit, l, p.pos));
                if (k >= 0) ed.sel[l] |= 1ull << k;
            }
        }
        ImGui::PopID();
        {
            f32 nx = gx + 3 * fh + kit_px(12), nw = bx0 - gap - nx - kit_px(6);
            bool unheard = muted || (s >= 0 && ed.solo >= 0 && ed.solo != s);
            f32 lh = ImGui::GetTextLineHeight(), sh = g_font_small->FontSize;
            f32 ty = floorf((y0 + y1 - lh - sh - kit_px(2)) / 2);
            text_clipped(dl, ImVec2(nx, ty), nw, col32(unheard ? COL_FAINT : COL_TEXT), row.name);
            char vt[24];
            f64 v = ln_value_at(ed.edit, l, p.pos);
            if (muted) str_set(vt, "Muted");
            else if (l) snprintf(vt, sizeof vt, "%.0f%%", v * 100);
            else snprintf(vt, sizeof vt, "%.1fx", v);
            ImGui::PushFont(g_font_small);
            text_clipped(dl, ImVec2(nx, ty + lh + kit_px(2)), nw, col32(COL_DIM), vt);
            ImGui::PopFont();
        }

        dl->PushClipRect(ImVec2(bx0, y0), ImVec2(bx1, y1), true);
        // The waveform, from the bottom, at the volume it's heard at: a track's own, the mix's the loudest of the
        // tracks as they're mixed. Not yet measured: a faint stub.
        if (s >= 0 && ed.wave) {
            f32 step = floorf(kit_px(2)) > 1 ? floorf(kit_px(2)) : 1, reach = y1 - y0 - kit_px(3);
            f32 end_x = xu_of(alen);
            for (f32 x = bx0; x < bx1 && x < end_x; x += step) {
                f64 t0 = t_of(x), t1 = t0 + step * span / bw, tm = (t0 + t1) / 2;
                f32 pk = 0;
                bool got = false;
                if (s == EDIT_MASTER) {
                    for (i32 i = 0; i < nt; i++) {
                        f32 q;
                        if (!wave_peak(ed.wave, i, t0, t1, &q)) continue;
                        got = true;
                        q *= (f32)vol_heard(ed.edit, tracks[i], tm);
                        pk = q > pk ? q : pk;
                    }
                } else {
                    got = wave_peak(ed.wave, row.wave, t0, t1, &pk);
                }
                bool kept = joined || (t1 > in_s && t0 < out_s);
                if (!got) {
                    dl->AddRectFilled(ImVec2(x, y1 - kit_px(2)), ImVec2(x + step, y1), IM_COL32(142, 147, 156, 40));
                    continue;
                }
                f32 g = (f32)vol_heard(ed.edit, s, tm), e = pk * g / 2;
                f32 hh = sqrtf(e < 1 ? e : 1) * reach;
                if (hh < 0.5f) continue;
                // the Timeline's wave in the track's colour; trimmed off, as faint as its recorded body
                f32 wa = s == EDIT_MASTER ? (kept ? 0.25f : 0.1f) : kept ? ROW_WAVE_ALPHA : ROW_BODY_ALPHA;
                u32 col = col32(kind_col, wa);
                dl->AddRectFilled(ImVec2(x, y1 - hh), ImVec2(x + step, y1), col);
            }
        }
        // 100% (or no zoom), then the value's line as the render will move it.
        f32 rest = ln_y(l, 1, y0, y1);
        dl->AddRectFilled(ImVec2(bx0, rest), ImVec2(bx1, rest + kit_px(1)), col32(COL_LINE));
        {
            i32 npt = 0;
            f32 lstep = kit_px(3);
            for (f32 x = bx0; npt < COUNT(pts) - 1; x += lstep) {
                if (x > bx1) x = bx1;
                pts[npt++] = ImVec2(x, ln_y(l, ln_value_at(ed.edit, l, t_of(x)), y0, y1));
                if (x >= bx1) break;
            }
            u32 lc = !l ? col32(COL_BLUE) : l >= ED_COLOR ? col32(COL_WARN) : muted ? col32(COL_FAINT) : col32(COL_TEXT);
            dl->AddPolyline(pts, npt, lc, ImDrawFlags_None, kit_px(1.5f));
        }
        // The keys.
        for (i32 k = 0; k < ln_count(ed.edit, l); k++) {
            LaneKey q = ln_get(ed.edit, l, k);
            f32 kx = x_of(q.t), r0 = kit_px(5);
            if (kx < bx0 - 2 * r0 || kx > bx1 + 2 * r0) continue;
            ImVec2 c(kx, ln_y(l, q.v, y0, y1));
            bool on = (ed.sel[l] >> k) & 1;
            key_shape(dl, c, r0 + kit_px(2), q.ease, on ? IM_COL32_WHITE : IM_COL32(0, 0, 0, 170));
            key_shape(dl, c, r0, q.ease, col32(on ? COL_ACCENT : !l ? COL_BLUE : l >= ED_COLOR ? COL_WARN : muted ? COL_FAINT : 0xd6d6d6));
        }
        dl->PopClipRect();
        if (row.scrolls) ImGui::PopClipRect();
    }

    // The in and out (or the cuts, faint across the lanes, and where a dragged piece goes), the playhead, and the
    // time under the mouse (or at the end being dragged) on the ruler
    dl->PushClipRect(ImVec2(bx0 - kit_px(6), ruler_y), ImVec2(bx1 + kit_px(6), lanes_y1), true);
    bool idle = scrub_hot && ed.lane_drag == ED_DRAG_NONE;
    if (!joined)
        wa_draw_inout(dl, in_x, out_x, ruler_y, video_y, lanes_y1, ed.lane_drag == ED_DRAG_IN || (idle && near_in),
                      ed.lane_drag == ED_DRAG_OUT || (idle && near_out));
    else {
        for (i32 i = 1; i < np; i++) {
            f32 x = floorf(xu_of(pstart[i]));
            dl->AddRectFilled(ImVec2(x, video_y + video_h), ImVec2(x + kit_px(1), lanes_y1), col32(COL_TEXT, 0.12f));
        }
    }
    // The clip's markers on its footage (ed_marks_block): on the in to the out, or on each joined piece where its
    // part of the file is, so they move with a trim or a move and one trimmed out isn't shown
    i32 mark_hot = -1;
    f64 mark_u = 0;
    {
        f32 y1 = video_y + video_h;
        f64 pps = bw / span;
        dl->PushClipRect(ImVec2(bx0, video_y), ImVec2(bx1, y1), true);
        if (joined)
            for (i32 i = 0; i < np; i++)
                ed_marks_block(dl, pc[i].from, pc[i].to, xu_of(pstart[i]), pstart[i], pps, video_y, y1, mx, my, over,
                               &mark_hot, &mark_u);
        else
            ed_marks_block(dl, ed_in(), ed_out(), xu_of(ed_in()), ed_in(), pps, video_y, y1, mx, my, over, &mark_hot,
                           &mark_u);
        dl->PopClipRect();
        ed_mark_clicks(mark_hot, mark_u, ed_seek_u);
    }
    play_u = ed_play_u();
    f32 px = xu_of(play_u);
    if (px >= bx0 - 1 && px <= bx1 + 1) { // Play's glow around it first, as on the Timeline
        wa_draw_playhead_pulse(dl, px, video_y, lanes_y1, play_pulse(ed.player.pulse_us));
        wa_draw_playhead(dl, px, video_y, lanes_y1);
    }
    f64 pill_u = -1;
    if (idle) pill_u = u_of(mx);
    else if (ed.lane_drag == ED_DRAG_IN || ed.lane_drag == ED_DRAG_RANGE) pill_u = ed_in();
    else if (ed.lane_drag == ED_DRAG_OUT) pill_u = ed_out();
    else if (ed.lane_drag == ED_DRAG_SEEK) pill_u = play_u;
    else if (ed.lane_drag == ED_DRAG_NEW && ed.drag_moved) pill_u = u_of(mx);
    if (pill_u >= 0) {
        f32 x = xu_of(pill_u);
        if (idle) dl->AddLine(ImVec2(x, video_y), ImVec2(x, lanes_y1), col32(COL_TEXT, 0.3f));
        if (idle && mark_hot >= 0) ed_time_pill(dl, mark_u, mark_hot, xu_of(mark_u), ruler_y + kit_px(2), bx0, bx1);
        else ed_time_pill(dl, pill_u, -1, x, ruler_y + kit_px(2), bx0, bx1);
    }
    dl->PopClipRect();
}

// A group's caption on the left and its page controls on the right, on one row.
static void ed_group_head(const char *label, const char *id, i32 *page, i32 pages, f32 w)
{
    ImVec2 a = ImGui::GetCursorScreenPos();
    f32 fh = ImGui::GetFrameHeight();
    ImGui::PushFont(g_font_small);
    ImVec2 ts = ImGui::CalcTextSize(label);
    ImGui::GetWindowDrawList()->AddText(ImVec2(a.x, floorf(a.y + (fh - ts.y) / 2)), col32(COL_FAINT), label);
    ImGui::PopFont();
    ImGui::SetCursorScreenPos(ImVec2(a.x + w - kit_pager_w(), a.y));
    kit_pager(id, page, pages);
}

// A plain caption row the same height as ed_group_head, for groups with no pages.
static void ed_caption(const char *label)
{
    ImGui::PushFont(g_font_small);
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddText(a, col32(COL_FAINT), label);
    ImGui::Dummy(ImVec2(1, g_font_small->FontSize));
    ImGui::PopFont();
}

// Recent shares' Raw files: each raw file link (rawshare.cpp) with its downloads and time left, Copy link and Stop
// sharing. One being made says what step it's on; one that ended says why, with Clear.
static void ed_raw_shares(const RawView *v, i32 n, f32 w)
{
    const ImGuiStyle &st = ImGui::GetStyle();
    f32 fh = ImGui::GetFrameHeight(), gap = kit_px(2);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImGui::Dummy(ImVec2(1, kit_px(8)));
    ImVec2 h = ImGui::GetCursorScreenPos();
    ImGui::PushFont(g_font_small);
    ImVec2 ts = ImGui::CalcTextSize("RAW FILES");
    dl->AddText(ImVec2(h.x, floorf(h.y + (fh - ts.y) / 2)), col32(COL_FAINT), "RAW FILES");
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(w, fh));
    i64 now = _time64(0);
    for (i32 i = 0; i < n; i++) {
        const RawView &x = v[i];
        ImGui::PushID((int)x.id);
        ImVec2 at = ImGui::GetCursorScreenPos();
        char line[96];
        bool ended = x.state == RAW_ENDED;
        if (ended) str_set(line, raw_end_text(x.why, true));
        else if (x.state != RAW_LIVE) str_set(line, x.state == RAW_SAVING ? "saving" : "making the link");
        else {
            i64 left = x.expires - now;
            char when[24];
            if (!x.expires) str_set(when, "no end date");
            else if (left < 3600) snprintf(when, sizeof when, "%lldm left", ImMax(left / 60, 1ll));
            else if (left < 2 * 86400) snprintf(when, sizeof when, "%lldh left", left / 3600);
            else snprintf(when, sizeof when, "%lldd left", left / 86400);
            if (x.sending) snprintf(line, sizeof line, "sending - %s", when);
            else snprintf(line, sizeof line, "%d download%s - %s", x.done, x.done == 1 ? "" : "s", when);
        }
        f32 text_w = w - 2 * fh - gap - kit_px(12);
        ImVec2 ls = ImGui::CalcTextSize(line);
        f32 ry = floorf(at.y + (fh - ls.y) / 2);
        text_clipped(dl, ImVec2(at.x, ry), text_w - ls.x - kit_px(8), col32(COL_TEXT), x.name);
        dl->AddText(ImVec2(at.x + text_w - ls.x, ry), col32(ended ? COL_WARN : COL_DIM), line);
        ImGui::SetCursorScreenPos(ImVec2(at.x + w - 2 * fh - gap, at.y));
        kit_next_tip("Copy the link");
        if (kit_icon_button(ICON_COPY, "##rawcopy", KIT_GHOST, !ended && x.url[0] != 0)) {
            ImGui::SetClipboardText(x.url);
            str_set(g_app.editor.result, x.pin[0] ? "Link copied. Send the PIN with it."
                                                  : "Link copied, ready to paste.");
            g_app.editor.result_error = false;
        }
        ImGui::SameLine(0, gap);
        kit_next_tip(ended ? "Clear" : "Stop sharing");
        if (kit_icon_button(ICON_CLOSE, "##rawstop", KIT_GHOST)) {
            if (ended) raw_share_forget(x.id);
            else raw_share_stop(x.id);
        }
        ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + fh + st.ItemSpacing.y));
        ImGui::PopID();
    }
}

#include "adv_editor.cpp"

// The edit as files other editors open as an editable timeline, both written from the same sequence (ExportSeq):
// a Final Cut Pro 7 XML (xmeml, <video name>.xml), which Premiere Pro and DaVinci Resolve import (Export XML, and
// Open in for Resolve), and an OpenTimelineIO timeline (<video name>.otio), which both import too.
// The rate is the file's: a whole timebase, marked NTSC when the file runs at timebase * 1000/1001 (59.94 is 60),
// frames counted at the file's real rate. The sequence starts at 00:00:00:00 and mixes to stereo.
// A Simple edit is its pieces one after another, each a clip on every track; an Advanced edit is its items, each a
// clip on its own track where it was put. The picture has the zoom as keys, and each recorded track (the Mix left
// out) its volume as keys (a Simple edit's times the whole mix's); muted tracks are turned off. Each of Rekodr's keys
// is one key there (xml_keys), eased or straight as the move from it is, with one more at each end of a clip. Key
// times count frames from the start of the file, which is referred to whole, so a clip can be trimmed out past its
// in and out. The clips of one piece, or of one Advanced link, are linked.
// Each sound track is one track of its own, a stereo one a single two-channel clip, named as its Timeline row is and
// coloured as its kind (track_look). The clip's markers (clip_marks) are on each video clip they fall in, at their
// frame of the file, a ranged one with its length.

// The markers an MP4 carries as chapters: each chapter but the clip's own at 0 (its title, chapters_text's lead), as
// a moment in the first colour, since chapters keep no colour. A marker at the very start is taken for that one. Read
// from the file's header only (media_chapters), as the editor opens on the main thread.
static i32 chapter_marks(const Path &video, ClipMark *out, i32 cap)
{
    static MediaChapter ch[MEDIA_PROBE_CHAPTERS];
    i32 nc = media_chapters(video, ch, COUNT(ch)), n = 0;
    for (i32 i = 0; i < nc && n < cap; i++) {
        if (i == 0 && ch[i].start <= 0) continue;
        ClipMark &m = out[n++];
        m = {ch[i].start, 0, 0};
        str_set(m.name, ch[i].title[0] ? ch[i].title : "Marker");
    }
    return n;
}

// A clip's markers in the video's time, in order: the buffer's markers in it and those added after it was saved,
// placed by its layers file's pieces, the stretches of its Spans layers (the Front window's left out) as ranged
// markers, and the markers its MP4 was saved with (its chapters: all that's left of them once the buffer has moved
// past), one on the same millisecond as another kept once. Markers kept on this PC only are left out. Those the
// MP4's XMP carries too are marked in_xmp. How many.
static i32 clip_marks(const Path &video, ClipMark *out, i32 cap)
{
    Path file = layers_video_path(g_app.config.save_dir, video);
    static Piece pieces[512];
    static Marker marks[1024];
    i32 np = 0, nm = 0, n = 0;
    bool layered = layers_file_marks(file, pieces, COUNT(pieces), &np, marks, COUNT(marks), &nm);
    for (i32 p = 0; p < np && nm < COUNT(marks); p++)
        nm += markers_in(pieces[p].start_us, pieces[p].end_us, marks + nm, COUNT(marks) - nm);
    for (i32 i = 0; i < nm && n < cap; i++) {
        i64 t = file_time(pieces, np, marks[i].t_us);
        bool twice = false;
        for (i32 j = 0; j < i; j++) twice |= marks[j].t_us == marks[i].t_us;
        if (t < 0 || twice || marker_local(marks[i].detail)) continue;
        ClipMark &m = out[n++];
        m = {t / 1e6, 0, marks[i].colour};
        str_set(m.name, marks[i].note[0] ? marks[i].note : "Marker");
        m.icon = evi_marker_icon(marks[i].detail);
        m.rank = (u8)tl_mark_rank(marks[i].detail);
        m.t_us = marks[i].t_us;
        str_set(m.detail, marks[i].detail);
    }
    static LayerSet set;
    if (layered && layers_read(file, &set)) {
        for (i32 k = 0; k < set.count; k++) {
            const Layer &l = set.layers[k];
            if (l.kind != LAYER_SPANS || !strcmp(l.name, "Front window")) continue;
            for (i32 i = 0; i < l.count && n < cap; i++) {
                const LayerSample &s = l.s[i];
                if (!s.text || !s.text[0] || s.end_us <= s.t_us) continue;
                ClipMark &m = out[n++];
                m = {s.t_us / 1e6, (s.end_us - s.t_us) / 1e6, 0};
                str_set(m.name, s.text);
            }
        }
        layer_set_free(&set);
    }
    auto same_ms = [](f64 a, f64 b) { return fabs(a - b) < 0.0015; };
    static ClipMark ch[256];
    i32 nc = chapter_marks(video, ch, COUNT(ch));
    for (i32 i = 0; i < nc && n < cap; i++) {
        bool had = false;
        for (i32 j = 0; j < n && !had; j++) had = out[j].len == 0 && same_ms(out[j].at, ch[i].at);
        if (!had) out[n++] = ch[i];
    }
    static i64 xmp[256];
    i32 nx = xmp_marker_ms(video, xmp, COUNT(xmp));
    for (i32 i = 0; i < n; i++)
        for (i32 k = 0; k < nx && !out[i].in_xmp; k++)
            out[i].in_xmp = out[i].len == 0 && same_ms(out[i].at, xmp[k] / 1e3);
    for (i32 i = 1; i < n; i++)
        for (i32 j = i; j > 0 && out[j - 1].at > out[j].at; j--) {
            ClipMark m = out[j];
            out[j] = out[j - 1], out[j - 1] = m;
        }
    return n;
}

// A sound track as an export shows it: the name its Timeline row has, its kind's colour (Options' row colours) and
// the nearest of the label colours an FCP 7 XML names
static void track_look(const MediaInfo &m, i32 t, char *name, i32 cap, u32 *rgb, const char **label)
{
    TrackKind kind = ed_track_kind(m, t);
    *rgb = kind_rgb(kind);
    *label = kind == KIND_MIC ? "Rose" : kind == KIND_GAME ? "Forest" : kind == KIND_CHAT ? "Violet" : "Cerulean";
    snprintf(name, cap, "%s", m.tracks[t]);
}

static void xml_text(FILE *f, const char *s)
{
    for (; *s; s++) {
        if (*s == '&') fputs("&amp;", f);
        else if (*s == '<') fputs("&lt;", f);
        else if (*s == '>') fputs("&gt;", f);
        else if (*s == '"') fputs("&quot;", f);
        else if ((u8)*s < 0x20 && *s != '\t' && *s != '\n' && *s != '\r') fputc(' ', f); // not allowed in XML
        else fputc(*s, f);
    }
}

// A key of a curve as the XML has it: when, and whether the move from it to the next is eased (FCPCurve) or straight
// (FCPLinear)
struct XmlKey {
    f64  t;
    bool curve;
};
// Keys at times t[0..n) with eases e[0..n), in order: one source of a curve (a track's volume, the zoom)
struct XmlKeySrc {
    const f64 *t;
    const u8  *e;
    i32        n;
    i32        stride; // bytes from one key to the next, the same for t and e
};
static f64 xks_t(const XmlKeySrc &s, i32 i) { return *(const f64 *)((const u8 *)s.t + (size_t)i * s.stride); }
static u8 xks_e(const XmlKeySrc &s, i32 i) { return *((const u8 *)s.e + (size_t)i * s.stride); }

// Whether the move under way at `t` in source s is eased: false before the first key, after the last and on a hold
static bool xml_eased_at(const XmlKeySrc &s, f64 t)
{
    for (i32 i = 0; i + 1 < s.n; i++)
        if (t >= xks_t(s, i) && t < xks_t(s, i + 1)) {
            u8 from = xks_e(s, i), to = xks_e(s, i + 1);
            return from != EASE_HOLD && (ease_slow_leaving(from) || ease_slow_arriving(to));
        }
    return false;
}

// The keys a clip's curve is written as, from source time `from` to `to`: one at each end and one at each key of the
// sources between them, so each of Rekodr's keys is one key there and the editor eases between them as Rekodr does.
// A hold also gets a key one frame (1/rate) before the key it holds until. Returns how many.
static i32 xml_keys(const XmlKeySrc *src, i32 ns, f64 from, f64 to, f64 rate, XmlKey *out, i32 cap)
{
    f64 frame = 1 / rate;
    f64 at[512];
    i32 n = 0;
    at[n++] = from;
    for (i32 s = 0; s < ns; s++)
        for (i32 i = 0; i < src[s].n && n < COUNT(at) - 2; i++) {
            f64 t = xks_t(src[s], i);
            if (t > from && t < to) at[n++] = t;
            if (i && xks_e(src[s], i - 1) == EASE_HOLD && t - frame > from && t - frame < to) at[n++] = t - frame;
        }
    at[n++] = to;
    qsort(at, n, sizeof at[0], [](const void *a, const void *b) {
        f64 d = *(const f64 *)a - *(const f64 *)b;
        return d < 0 ? -1 : d > 0 ? 1 : 0;
    });
    i32 k = 0;
    for (i32 i = 0; i < n && k < cap; i++) {
        if (k && at[i] - out[k - 1].t < frame / 2) continue; // the same frame
        bool curve = false;
        for (i32 s = 0; s < ns; s++) curve |= xml_eased_at(src[s], at[i]);
        out[k++] = {at[i], curve};
    }
    return k;
}

// A key's interpolation, and its Bezier handles where the move into or out of it is eased: flat, a third of the move
// long, in frames
static void xml_interp(FILE *f, const XmlKey *k, i32 n, i32 q, f64 rate)
{
    fprintf(f, "<interpolation><name>%s</name></interpolation>", k[q].curve ? "FCPCurve" : "FCPLinear");
    if (q && k[q - 1].curve)
        fprintf(f, "<inbez><horiz>%.3f</horiz><vert>0</vert></inbez>", (k[q].t - k[q - 1].t) * rate / 3);
    if (q + 1 < n && k[q].curve)
        fprintf(f, "<outbez><horiz>%.3f</horiz><vert>0</vert></outbez>", (k[q + 1].t - k[q].t) * rate / 3);
}

static void xml_rate(FILE *f, i32 fps, bool ntsc)
{
    fprintf(f, "<rate><timebase>%d</timebase><ntsc>%s</ntsc></rate>", fps, ntsc ? "TRUE" : "FALSE");
}

// One clip on a track of the sequence: where it is (start, end) and what of the file it plays (in, out), in frames;
// its fades and the half of the crossfade into it, in frames; the source seconds it plays; the piece or item it is.
struct XmlClip {
    i64 start, end, in, out, fade_in, fade_out, cross_half;
    f64 from, to;
    i32 src;
};
enum { XML_MAX_CLIPS = EDIT_MAX_ITEMS > EDIT_MAX_PIECES ? EDIT_MAX_ITEMS : EDIT_MAX_PIECES, EXPORT_MAX_MARKS = 256 };

// The sequence both exports write: its clips ([0] the picture, [1 + t] sound track t), the sound tracks written, in
// order, and the clip's markers
struct ExportSeq {
    const LibItem    *item;
    const EditRecord *e;
    Path              src;
    bool              adv, ntsc;
    i32               fps;
    f64               rate;
    XmlClip           clips[1 + MEDIA_MAX_TRACKS][XML_MAX_CLIPS];
    i32               nc[1 + MEDIA_MAX_TRACKS];
    i64               seq_len;
    i32               tracks[MEDIA_MAX_TRACKS], nt;
    ClipMark          marks[EXPORT_MAX_MARKS];
    i32               nm;
};

static i64 xs_fr(const ExportSeq &s, f64 t) { return (i64)(t * s.rate + 0.5); }

static void export_seq(ExportSeq *s, const LibItem &item, const Path &path, const EditRecord &e, f64 duration)
{
    const MediaInfo &m = item.info;
    s->item = &item, s->e = &e, s->src = path;
    s->adv = e.mode == EDIT_ADVANCED;
    s->fps = m.fps > 1 ? (i32)(m.fps + 0.5) : 60;
    s->ntsc = m.fps > 1 && fabs(m.fps - s->fps * 1000.0 / 1001) < fabs(m.fps - s->fps);
    s->rate = s->ntsc ? s->fps * 1000.0 / 1001 : s->fps;
    memset(s->nc, 0, sizeof s->nc);
    s->seq_len = 0;
    auto clip = [&](i64 start, f64 from, f64 to, i32 src) {
        XmlClip c = {};
        c.start = start, c.in = xs_fr(*s, from), c.out = xs_fr(*s, to), c.end = start + c.out - c.in;
        c.from = from, c.to = to, c.src = src;
        return c;
    };
    if (!s->adv) {
        EditPiece pc[EDIT_MAX_PIECES];
        i32 np = pieces_of(e, duration, pc);
        Transitions tr = transitions_of(e, pc, np, duration);
        for (i32 i = 0; i < np; i++) {
            XmlClip &c = s->clips[0][i];
            c = clip(s->seq_len, pc[i].from, pc[i].to, i);
            s->seq_len = c.end;
            if (!i) c.fade_in = xs_fr(*s, tr.fade_in);
            if (i && tr.into[i] == TRANS_CROSS) c.cross_half = xs_fr(*s, tr.len[i] / 2);
            if (i && tr.into[i] == TRANS_FADE) c.fade_in = s->clips[0][i - 1].fade_out = xs_fr(*s, tr.len[i] / 2);
        }
        if (np) s->clips[0][np - 1].fade_out = xs_fr(*s, tr.fade_out);
        for (i32 t = 0; t <= m.track_count && t <= MEDIA_MAX_TRACKS; t++) {
            s->nc[t] = np;
            if (t) memcpy(s->clips[t], s->clips[0], np * sizeof **s->clips);
        }
    } else {
        for (i32 tk = 0; tk <= m.track_count && tk <= MEDIA_MAX_TRACKS; tk++) {
            i32 idx[EDIT_MAX_ITEMS], n = track_items(e, tk, idx);
            ItemFades fd[EDIT_MAX_ITEMS];
            track_fades(e, duration, idx, n, fd);
            for (i32 k = 0; k < n; k++) {
                const EditItem &it = e.items[idx[k]];
                XmlClip &c = s->clips[tk][k];
                c = clip(xs_fr(*s, it.start), it.from, it.to, idx[k]);
                c.fade_in = xs_fr(*s, fd[k].in), c.fade_out = xs_fr(*s, fd[k].out);
                c.cross_half = xs_fr(*s, fd[k].cross / 2);
                s->seq_len = ImMax(s->seq_len, c.end);
            }
            s->nc[tk] = n;
        }
    }
    s->nt = ed_tracks(m, s->tracks, MEDIA_MAX_TRACKS);
    s->nm = clip_marks(path, s->marks, EXPORT_MAX_MARKS);
}

// What links a clip to others: its piece in a Simple edit, its link (or itself alone) in an Advanced one
static i32 xs_group(const ExportSeq &s, const XmlClip &c)
{
    if (!s.adv) return 1 + c.src;
    const EditItem &it = s.e->items[c.src];
    return it.link ? it.link : 0x10000 + it.id;
}

// A marker on a picture clip, in the file's frames, as the markers go on the footage and move with its trims: its
// first frame and its end (a moment's end is its first frame), the part of a ranged one the clip plays. False when
// the clip doesn't play it.
static bool xs_mark_on(const ExportSeq &s, const ClipMark &mk, const XmlClip &c, i64 *a, i64 *z)
{
    *a = xs_fr(s, mk.at);
    if (mk.len <= 0) {
        *z = *a;
        return *a >= c.in && *a < c.out;
    }
    *z = ImMin(xs_fr(s, mk.at + mk.len), c.out);
    *a = ImMax(*a, c.in);
    return *z > *a;
}

// Whether a clip has keys of its own for the zoom, or for track t's volume
static bool xs_zoomed(const ExportSeq &s, const XmlClip &c)
{
    i32 first;
    return s.adv ? ikey_range(*s.e, s.e->items[c.src].id, IKEY_ZOOM, &first) > 0 : s.e->key_count > 0;
}
static bool xs_levelled(const ExportSeq &s, const XmlClip &c, i32 t)
{
    i32 first;
    return s.adv ? ikey_range(*s.e, s.e->items[c.src].id, IKEY_VOLUME, &first) > 0
                 : s.e->vol_count[t] || s.e->vol_count[EDIT_MASTER];
}
static void xs_zoom(const ExportSeq &s, const XmlClip &c, f64 t, f64 *z, f64 *x, f64 *y)
{
    if (s.adv) item_zoom_at(*s.e, s.e->items[c.src].id, t, z, x, y);
    else zoom_at(*s.e, t, z, x, y);
}
static f64 xs_level(const ExportSeq &s, const XmlClip &c, i32 t, f64 at)
{
    const EditRecord &e = *s.e;
    return s.adv ? item_level_at(e, e.items[c.src].id, IKEY_VOLUME, at) : vol_at(e, t, at) * vol_at(e, EDIT_MASTER, at);
}
// The keys a clip's zoom, or track t's volume, is written with (xml_keys)
static i32 xs_zoom_keys(const ExportSeq &s, const XmlClip &c, XmlKey *out, i32 cap)
{
    static ZoomKey zk[EDIT_MAX_ITEM_KEYS];
    const EditRecord &e = *s.e;
    XmlKeySrc z = {&e.keys[0].t, &e.keys[0].ease, e.key_count, (i32)sizeof e.keys[0]};
    if (s.adv) z = {&zk[0].t, &zk[0].ease, item_zooms(e, e.items[c.src].id, zk), (i32)sizeof zk[0]};
    return xml_keys(&z, 1, c.from, c.to, s.rate, out, cap);
}
static i32 xs_level_keys(const ExportSeq &s, const XmlClip &c, i32 t, XmlKey *out, i32 cap)
{
    static VolKey vk[EDIT_MAX_ITEM_KEYS];
    const EditRecord &e = *s.e;
    XmlKeySrc v[2] = {{&e.vol[t][0].t, &e.vol[t][0].ease, e.vol_count[t], (i32)sizeof e.vol[t][0]},
                      {&e.vol[EDIT_MASTER][0].t, &e.vol[EDIT_MASTER][0].ease, e.vol_count[EDIT_MASTER],
                       (i32)sizeof e.vol[EDIT_MASTER][0]}};
    if (s.adv) v[0] = {&vk[0].t, &vk[0].ease, item_levels(e, e.items[c.src].id, IKEY_VOLUME, vk), (i32)sizeof vk[0]};
    return xml_keys(v, s.adv ? 1 : 2, c.from, c.to, s.rate, out, cap);
}
// The kept part of the frame at a zoom, as the picture shows it: the scale, and how far the picture's middle moves,
// in fractions of the frame from the middle
static void xs_motion(f64 z, f64 x, f64 y, f64 *cx, f64 *cy)
{
    f32 w = (f32)(1 / z), ox = (f32)(x - w / 2), oy = (f32)(y - w / 2);
    ox = ox < 0 ? 0 : ox > 1 - w ? 1 - w : ox;
    oy = oy < 0 ? 0 : oy > 1 - w ? 1 - w : oy;
    f64 sc = w > 0.001f ? 1.0 / w : 1;
    *cx = (0.5 - (ox + (ox + w)) / 2) * sc, *cy = (0.5 - (oy + (oy + w)) / 2) * sc;
}

// Writes <video name>.xml in the video's Projects folder (project_export_path): the FCP 7 XML.
// Transitions are transitionitems on each track: a crossfade a Cross Dissolve (Cross Fade on the sound) centred on
// its cut; a fade dissolves to or from black (end-black, start-black). The zoom is Basic Motion's scale and center,
// a volume Audio Levels' level; eased keys are FCPCurve with flat handles (xml_interp). Markers are on the video
// clips, with Apple's <color> and Premiere's <pproColor>, all but those the MP4's XMP carries, which Premiere shows on
// the clip already.
// A Simple edit's trim is also the sequence's In and Out.
// The sound is laid out as Resolve writes it, the one form both Resolve and Premiere bring in online: the file has one
// <audio> with every stream's channels and a <timecode> (without it Resolve finds no file for the sound), each sound
// clip is named after the file, and its sourcetrack is its stream's number. So the tracks carry no names, labels or
// stereo marks here; the OTIO has them.
static bool edit_export_xml(const LibItem &item, const Path &path, const EditRecord &e, f64 duration, Path *out)
{
    static ExportSeq s;
    export_seq(&s, item, path, e, duration);
    const MediaInfo &m = item.info;
    i32 fps = s.fps;
    bool ntsc = s.ntsc;
    if (!project_export_path(item, path, L".xml", out)) return false;
    FILE *f = _wfopen(out->s, L"wb");
    if (!f) return false;
    char src[MAX_PATH * 3], file_name[MAX_PATH * 3];
    wide_to_utf8(path.s, src, sizeof src);
    const char *slash = strrchr(src, '\\');
    str_set(file_name, slash ? slash + 1 : src);
    i64 file_len = xs_fr(s, m.duration);
    static XmlKey xk[600];
    // A transition from `a` to `b` frames on the sequence, as a dissolve aligned `align`.
    auto trans_item = [&](i64 a, i64 b, const char *align, bool audio) {
        if (b <= a) return;
        fputs("<transitionitem>", f);
        xml_rate(f, fps, ntsc);
        fprintf(f, "<start>%lld</start><end>%lld</end><alignment>%s</alignment>", a, b, align);
        if (audio)
            fputs("<effect><name>Cross Fade (+3dB)</name><effectid>KGAudioTransCrossFade3dB</effectid>"
                  "<effecttype>transition</effecttype><mediatype>audio</mediatype></effect>", f);
        else
            fputs("<effect><name>Cross Dissolve</name><effectid>Cross Dissolve</effectid><effectcategory>Dissolve</effectcategory>"
                  "<effecttype>transition</effecttype><mediatype>video</mediatype></effect>", f);
        fputs("</transitionitem>\n", f);
    };
    // The transitions on a track between clip k - 1 and clip k (before the first with k 0, after the last with k n).
    auto trans_before = [&](const XmlClip *cs, i32 n, i32 k, bool audio) {
        if (k > 0) trans_item(cs[k - 1].end - cs[k - 1].fade_out, cs[k - 1].end, "end-black", audio);
        if (k < n) {
            trans_item(cs[k].start - cs[k].cross_half, cs[k].start + cs[k].cross_half, "center", audio);
            trans_item(cs[k].start, cs[k].start + cs[k].fade_in, "start-black", audio);
        }
    };

    fputs(PROJECT_XML_HEAD, f);
    xml_text(f, item.name);
    fprintf(f, "</name>\n<duration>%lld</duration>", s.seq_len);
    if (!s.adv && e.piece_count) fprintf(f, "<in>0</in><out>%lld</out>", s.seq_len); // a Simple trim: its In and Out
    xml_rate(f, fps, ntsc);
    fputs("<timecode>", f);
    xml_rate(f, fps, ntsc);
    fputs("<string>00:00:00:00</string><frame>0</frame><displayformat>NDF</displayformat></timecode>\n", f);
    fputs("<media>\n<video>\n<format><samplecharacteristics>", f);
    xml_rate(f, fps, ntsc);
    fprintf(f, "<width>%d</width><height>%d</height><pixelaspectratio>square</pixelaspectratio></samplecharacteristics></format>\n",
            m.width, m.height);

    // Clip ids: the picture's first, then each sound track's in turn (base)
    i32 base[MEDIA_MAX_TRACKS + 1];
    base[0] = 1 + s.nc[0];
    for (i32 ti = 0; ti < s.nt; ti++) base[ti + 1] = base[ti] + s.nc[1 + s.tracks[ti]];
    // The links of a clip: every clip of its group, itself too, when there are others
    auto links = [&](const XmlClip &c) {
        i32 g = xs_group(s, c), n = 0;
        for (i32 pass = 0; pass < 2; pass++)
            for (i32 tr = -1; tr < s.nt; tr++) {
                const XmlClip *cs = s.clips[tr < 0 ? 0 : 1 + s.tracks[tr]];
                i32 nc = s.nc[tr < 0 ? 0 : 1 + s.tracks[tr]];
                for (i32 k = 0; k < nc; k++) {
                    if (xs_group(s, cs[k]) != g) continue;
                    if (!pass) {
                        n++;
                        continue;
                    }
                    if (n < 2) return;
                    fprintf(f, "<link><linkclipref>clipitem-%d</linkclipref><mediatype>%s</mediatype><trackindex>%d"
                            "</trackindex><clipindex>%d</clipindex></link>\n", tr < 0 ? 1 + k : base[tr] + k,
                            tr < 0 ? "video" : "audio", tr < 0 ? 1 : tr + 1, k + 1);
                }
            }
    };
    // The file is written in full in the first clip, then referred to by its id
    bool file_done = false;
    auto clip_head = [&](i32 id, const XmlClip &c, bool enabled) {
        fprintf(f, "<clipitem id=\"clipitem-%d\">\n<name>", id);
        xml_text(f, file_name);
        fprintf(f, "</name><enabled>%s</enabled><duration>%lld</duration>", enabled ? "TRUE" : "FALSE", file_len);
        xml_rate(f, fps, ntsc);
        fprintf(f, "<start>%lld</start><end>%lld</end><in>%lld</in><out>%lld</out>\n", c.start, c.end, c.in, c.out);
        if (file_done) {
            fputs("<file id=\"file-1\"/>\n", f);
            return;
        }
        file_done = true;
        fputs("<file id=\"file-1\"><name>", f);
        xml_text(f, file_name);
        fputs("</name><pathurl>", f);
        char url[MAX_PATH * 9];
        media_url(src, MU_FCP7, url, sizeof url);
        fputs(url, f);
        fputs("</pathurl><timecode><string>00:00:00:00</string><displayformat>NDF</displayformat>", f);
        xml_rate(f, fps, ntsc);
        fputs("</timecode>", f);
        xml_rate(f, fps, ntsc);
        fprintf(f, "<duration>%lld</duration>\n<media><video><samplecharacteristics>", file_len);
        xml_rate(f, fps, ntsc);
        fprintf(f, "<width>%d</width><height>%d</height></samplecharacteristics></video>", m.width, m.height);
        i32 all = 0;
        for (i32 t = 0; t < m.track_count; t++) all += m.channels[t] > 0 ? m.channels[t] : 2;
        fprintf(f, "<audio><channelcount>%d</channelcount></audio></media></file>\n", all);
    };

    // The video
    fputs("<track>\n", f);
    for (i32 k = 0; k < s.nc[0]; k++) {
        const XmlClip &c = s.clips[0][k];
        trans_before(s.clips[0], s.nc[0], k, false);
        clip_head(1 + k, c, true);
        links(c);
        // Its markers (xs_mark_on), a moment's out -1. Those the MP4's XMP carries are left to it: Premiere shows
        // them on the clip already.
        for (i32 i = 0; i < s.nm; i++) {
            const ClipMark &mk = s.marks[i];
            i64 a, z;
            if (mk.in_xmp || !xs_mark_on(s, mk, c, &a, &z)) continue;
            fputs("<marker><name>", f);
            xml_text(f, mk.name);
            fprintf(f, "</name><comment></comment><in>%lld</in><out>%lld</out>", a, mk.len > 0 ? z : -1);
            if (mk.colour) {
                u32 rgb = MARKER_COLOURS[mk.colour].rgb;
                fprintf(f, "<color><red>%u</red><green>%u</green><blue>%u</blue><alpha>255</alpha></color>"
                        "<pproColor>%u</pproColor>",
                        (rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255, ppro_colour(rgb));
            }
            fputs("</marker>\n", f);
        }
        if (xs_zoomed(s, c)) {
            // Scale in percent; Center moves the picture's middle, in fractions of the frame from the middle
            i32 na = xs_zoom_keys(s, c, xk, COUNT(xk));
            fputs("<filter><effect><name>Basic Motion</name><effectid>basic</effectid><effectcategory>motion</effectcategory>"
                  "<effecttype>motion</effecttype><mediatype>video</mediatype>\n"
                  "<parameter><parameterid>scale</parameterid><name>Scale</name><valuemin>0</valuemin><valuemax>1000</valuemax>"
                  "<value>100</value>\n", f);
            for (i32 q = 0; q < na; q++) {
                f64 z, x, y;
                xs_zoom(s, c, xk[q].t, &z, &x, &y);
                fprintf(f, "<keyframe><when>%lld</when><value>%.2f</value>", xs_fr(s, xk[q].t), z * 100);
                xml_interp(f, xk, na, q, s.rate);
                fputs("</keyframe>\n", f);
            }
            fputs("</parameter>\n<parameter><parameterid>center</parameterid><name>Center</name>"
                  "<value><horiz>0</horiz><vert>0</vert></value>\n", f);
            for (i32 q = 0; q < na; q++) {
                f64 z, x, y, cx, cy;
                xs_zoom(s, c, xk[q].t, &z, &x, &y);
                xs_motion(z, x, y, &cx, &cy);
                fprintf(f, "<keyframe><when>%lld</when><value><horiz>%.4f</horiz><vert>%.4f</vert></value>",
                        xs_fr(s, xk[q].t), cx, cy);
                xml_interp(f, xk, na, q, s.rate);
                fputs("</keyframe>\n", f);
            }
            fputs("</parameter></effect></filter>\n", f);
        }
        fputs("</clipitem>\n", f);
    }
    trans_before(s.clips[0], s.nc[0], s.nc[0], false);
    fputs("</track>\n</video>\n<audio>\n", f);
    fputs("<numOutputChannels>2</numOutputChannels><format><samplecharacteristics><depth>16</depth><samplerate>48000"
          "</samplerate></samplecharacteristics></format>\n<outputs><group><index>1</index><numchannels>2</numchannels>"
          "<downmix>0</downmix><channel><index>1</index></channel><channel><index>2</index></channel></group></outputs>\n",
          f);

    // The audio: each recorded track a track of its own, from the same file
    for (i32 ti = 0; ti < s.nt; ti++) {
        i32 t = s.tracks[ti];
        const XmlClip *cs = s.clips[1 + t];
        i32 ncs = s.nc[1 + t];
        fputs("<track>\n", f);
        for (i32 k = 0; k < ncs; k++) {
            const XmlClip &c = cs[k];
            trans_before(cs, ncs, k, true);
            bool on = !e.muted[t] && !e.muted[EDIT_MASTER];
            clip_head(base[ti] + k, c, on);
            fprintf(f, "<sourcetrack><mediatype>audio</mediatype><trackindex>%d</trackindex></sourcetrack>\n",
                    t + 1);
            links(c);
            fputs("<filter><effect><name>Audio Levels</name><effectid>audiolevels</effectid><effectcategory>audiolevels"
                  "</effectcategory><effecttype>audiolevels</effecttype><mediatype>audio</mediatype>\n<parameter>"
                  "<parameterid>level</parameterid><name>Level</name><valuemin>0</valuemin>"
                  "<valuemax>3.98109</valuemax>", f);
            fprintf(f, "<value>%.4f</value>\n", xs_level(s, c, t, c.from));
            if (xs_levelled(s, c, t)) {
                i32 na = xs_level_keys(s, c, t, xk, COUNT(xk));
                for (i32 q = 0; q < na; q++) {
                    fprintf(f, "<keyframe><when>%lld</when><value>%.4f</value>", xs_fr(s, xk[q].t),
                            xs_level(s, c, t, xk[q].t));
                    xml_interp(f, xk, na, q, s.rate);
                    fputs("</keyframe>\n", f);
                }
            }
            fputs("</parameter></effect></filter>\n</clipitem>\n", f);
        }
        trans_before(cs, ncs, ncs, true);
        fputs("</track>\n", f);
    }
    fputs("</audio>\n</media>\n</sequence>\n</xmeml>\n", f);
    bool ok = !ferror(f);
    if (fclose(f)) ok = false; // the last of it is written here
    return ok;
}

// A JSON string: quoted, with quotes, backslashes and control characters escaped
static void json_text(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') fprintf(f, "\\%c", *s);
        else if ((u8)*s < 0x20) fprintf(f, "\\u%04x", (u8)*s);
        else fputc(*s, f);
    }
    fputc('"', f);
}

// OTIO's marker colour for one of MARKER_COLOURS: its name in capitals, and a marker with none white
static const char *otio_colour(u8 colour)
{
    static const char *const names[] = {"WHITE", "RED", "ORANGE", "YELLOW", "GREEN", "BLUE", "PURPLE"};
    static_assert(COUNT(names) == COUNT(MARKER_COLOURS), "a name for each marker colour");
    return names[colour < COUNT(names) ? colour : 0];
}

// Writes <video name>.otio in the video's Projects folder: the same sequence as an OpenTimelineIO timeline (JSON). Its
// stack has the picture's track, its clips with the markers in them (a ranged one with its length, each with its
// colour), then each sound track, a gap before each clip that starts later than the last ended, and a dissolve
// over each crossfade. Every clip refers to the whole video by a file:/// URL with the path as it is (spaces left
// as they are, as Resolve wants them).
// OTIO has no keys, so the zoom and the volume aren't carried; a muted track's clips are turned off.
static bool edit_export_otio(const LibItem &item, const Path &path, const EditRecord &e, f64 duration, Path *out)
{
    static ExportSeq s;
    export_seq(&s, item, path, e, duration);
    const MediaInfo &m = item.info;
    if (!project_export_path(item, path, L".otio", out)) return false;
    FILE *f = _wfopen(out->s, L"wb");
    if (!f) return false;
    char src[MAX_PATH * 3], url[MAX_PATH * 3 + 8], stem[MAX_PATH * 3];
    wide_to_utf8(path.s, src, sizeof src);
    media_url(src, MU_OTIO, url, sizeof url);
    const char *slash = strrchr(src, '\\');
    str_set(stem, slash ? slash + 1 : src);
    if (strrchr(stem, '.')) *strrchr(stem, '.') = 0;
    auto rt = [&](i64 frames) {
        fprintf(f, "{\"OTIO_SCHEMA\": \"RationalTime.1\", \"rate\": %.6f, \"value\": %lld}", s.rate, frames);
    };
    auto range = [&](i64 start, i64 len) {
        fputs("{\"OTIO_SCHEMA\": \"TimeRange.1\", \"start_time\": ", f);
        rt(start);
        fputs(", \"duration\": ", f);
        rt(len);
        fputc('}', f);
    };
    // A track and its clips, all called `name` (the picture's track "Video"). A sound track's clips name their stream
    // (`stream`, 1 the Mix) and each of its `chans` channels, as Resolve's own OTIO does, so it comes in mono or stereo
    auto track = [&](const char *name, const char *kind, const XmlClip *cs, i32 n, bool on, i32 stream, i32 chans) {
        bool video = !strcmp(kind, "Video");
        if (!video) fputs(",\n", f);
        fputs("{\"OTIO_SCHEMA\": \"Track.1\", \"name\": ", f);
        json_text(f, video ? "Video" : name);
        fprintf(f, ", \"kind\": \"%s\", \"metadata\": {}, \"source_range\": null, \"effects\": [], \"markers\": [], "
                   "\"enabled\": true, \"children\": [",
                kind);
        i64 at = 0;
        for (i32 k = 0; k < n; k++) {
            const XmlClip &c = cs[k];
            if (k) fputs(", ", f);
            if (c.start > at) {
                fputs("\n {\"OTIO_SCHEMA\": \"Gap.1\", \"name\": \"\", \"metadata\": {}, \"effects\": [], "
                      "\"markers\": [], \"enabled\": true, \"source_range\": ", f);
                range(0, c.start - at);
                fputs("}, ", f);
            } else if (k && c.cross_half > 0) {
                fputs("\n {\"OTIO_SCHEMA\": \"Transition.1\", \"name\": \"\", \"metadata\": {}, "
                      "\"transition_type\": \"SMPTE_Dissolve\", \"in_offset\": ", f);
                rt(c.cross_half);
                fputs(", \"out_offset\": ", f);
                rt(c.cross_half);
                fputs("}, ", f);
            }
            fputs("\n {\"OTIO_SCHEMA\": \"Clip.2\", \"name\": ", f);
            json_text(f, name);
            fputs(", \"metadata\": {", f);
            if (stream > 0) {
                fputs("\"Resolve_OTIO\": {\"Channels\": [", f);
                for (i32 ch = 0; ch < chans; ch++)
                    fprintf(f, "%s{\"Source Channel ID\": %d, \"Source Track ID\": %d}", ch ? ", " : "", ch, stream);
                fputs("]}", f);
            }
            fputs("}, \"effects\": [], \"markers\": [", f);
            // The picture's clips carry the markers (xs_mark_on), all of them: Resolve reads no XMP
            for (i32 i = 0, first = 1; video && i < s.nm; i++) {
                const ClipMark &mk = s.marks[i];
                i64 a, z;
                if (!xs_mark_on(s, mk, c, &a, &z)) continue;
                fputs(first ? "\n  " : ",\n  ", f);
                first = 0;
                fputs("{\"OTIO_SCHEMA\": \"Marker.2\", \"name\": ", f);
                json_text(f, mk.name);
                fprintf(f, ", \"metadata\": {}, \"comment\": \"\", \"color\": \"%s\", \"marked_range\": ",
                        otio_colour(mk.colour));
                range(a, z - a);
                fputc('}', f);
            }
            fputs("], \"enabled\": ", f);
            fputs(on ? "true" : "false", f);
            fputs(", \"source_range\": ", f);
            range(c.in, c.out - c.in);
            fputs(", \"active_media_reference_key\": \"DEFAULT_MEDIA\", \"media_references\": {\"DEFAULT_MEDIA\": "
                  "{\"OTIO_SCHEMA\": \"ExternalReference.1\", \"name\": ", f);
            json_text(f, stem);
            fputs(", \"metadata\": {}, \"available_range\": ", f);
            range(0, xs_fr(s, m.duration));
            fputs(", \"target_url\": ", f);
            json_text(f, url);
            fputs("}}}", f);
            at = c.end;
        }
        fputs("]}", f);
    };

    fputs(PROJECT_OTIO_HEAD, f);
    json_text(f, stem);
    fputs(", \"metadata\": {}, \"global_start_time\": ", f);
    rt(0);
    fputs(",\n\"tracks\": {\"OTIO_SCHEMA\": \"Stack.1\", \"name\": \"tracks\", \"metadata\": {}, "
          "\"source_range\": null, \"effects\": [], \"enabled\": true, \"markers\": [],\n\"children\": [\n", f);
    track(slash ? slash + 1 : src, "Video", s.clips[0], s.nc[0], true, 0, 0);
    for (i32 ti = 0; ti < s.nt; ti++) {
        i32 t = s.tracks[ti];
        char name[128];
        u32 rgb;
        const char *label;
        track_look(m, t, name, sizeof name, &rgb, &label);
        track(name, "Audio", s.clips[1 + t], s.nc[1 + t], !e.muted[t] && !e.muted[EDIT_MASTER], t + 1,
              m.channels[t] ? m.channels[t] : 2);
    }
    fputs("]}}\n", f);
    bool ok = !ferror(f);
    if (fclose(f)) ok = false; // the last of it is written here
    return ok;
}

// The editor's edit as the FCP 7 XML (edit_export_xml)
static bool ed_export_xml(Path *out)
{
    Editor &ed = g_app.editor;
    return edit_export_xml(ed.item, ed.path, ed.edit, ed_duration(), out);
}

// The editor's edit as OTIO (edit_export_otio)
static bool ed_export_otio(Path *out)
{
    Editor &ed = g_app.editor;
    return edit_export_otio(ed.item, ed.path, ed.edit, ed_duration(), out);
}

// The formats Export writes. Premiere Pro and DaVinci Resolve import both: OTIO has the sound tracks' names and every
// marker, the FCP 7 XML the zoom and the volume.
enum ExportFormat { EXPORT_OTIO, EXPORT_FCP7, EXPORT_FORMATS };

// Export: writes the edit as `fmt` into the video's Projects folder and shows it selected in Explorer. False with the
// result saying so when it can't be written.
static bool ed_export_out(ExportFormat fmt, Path *file, const char **name)
{
    Editor &ed = g_app.editor;
    ed_save_record();
    if (!(fmt == EXPORT_OTIO ? ed_export_otio(file) : ed_export_xml(file))) {
        str_set(ed.result, fmt == EXPORT_OTIO ? "Couldn't write the OTIO" : "Couldn't write the XML");
        ed.result_error = true;
        return false;
    }
    static char x8[MAX_PATH * 3];
    wide_to_utf8(file->s, x8, sizeof x8);
    *name = strrchr(x8, '\\') ? strrchr(x8, '\\') + 1 : x8;
    ed.result_path[0] = ed.result_url[0] = 0;
    log_line("editor: wrote %s's %s", log_tag(x8).s, fmt == EXPORT_OTIO ? "OTIO" : "XML");
    reveal_file(*file);
    return true;
}

static void ed_export_show(ExportFormat fmt)
{
    Editor &ed = g_app.editor;
    Path file;
    const char *name;
    if (!ed_export_out(fmt, &file, &name)) return;
    snprintf(ed.result, sizeof ed.result,
             "Saved %s. Premiere Pro: File > Import. DaVinci Resolve: File > Import > Timeline.", name);
    ed.result_error = false;
}

// Open in for an editor that takes an export rather than the clip: DaVinci Resolve gets the OTIO, an editor the
// player set to take the XML gets that. Neither takes it on its command line, so it starts bare and the file is
// shown in Explorer, with where to import it.
static void ed_open_in(i32 i)
{
    Editor &ed = g_app.editor;
    const OpenWith &o = g_open_with[i];
    Path xml;
    const char *name;
    if (!ed_export_out(o.resolve ? EXPORT_OTIO : EXPORT_FCP7, &xml, &name)) return;
    if (shell_execute(o.exe.s, 0, 0, SW_SHOWNORMAL) <= 32) {
        snprintf(ed.result, sizeof ed.result, "Saved %s, but %s didn't start", name, o.name);
        ed.result_error = true;
        return;
    }
    log_line("editor: started %s for %s", o.name, log_tag(name).s);
    snprintf(ed.result, sizeof ed.result, "Saved %s. In %s: File > Import > Timeline, then pick it.", name, o.name);
    ed.result_error = false;
}

// Simple's controls: zoom, colour and transitions at the playhead, and the selected keys.
static void ed_simple_panel(f32 w)
{
    Editor &ed = g_app.editor;
    Player &p = ed.player;
    f32 fh = ImGui::GetFrameHeight(), sp = ImGui::GetStyle().ItemSpacing.x;
    ImDrawList *dl = ImGui::GetWindowDrawList();

    // Zoom at the playhead: a slider with its value on the right.
    ed_caption("ZOOM");
    f64 z, cx, cy;
    zoom_at(ed.edit, p.pos, &z, &cx, &cy);
    f32 zf = (f32)z, val_w = kit_px(44);
    if (kit_slider("##zoom", &zf, 1.f, 4.f, w - val_w, fh)) {
        i32 k = ed_add_key(p.pos);
        if (k >= 0) {
            ed.edit.keys[k].z = zf;
            ed.dirty = true;
        }
    }
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        i32 k = ed_key_at(p.pos);
        if (k >= 0) { ed.edit.keys[k].z = 1; ed.dirty = true; }
    }
    ImGui::SameLine(0, 0);
    char zt[16];
    snprintf(zt, sizeof zt, "%.1fx", zf);
    ImVec2 zp = ImGui::GetCursorScreenPos(), zs = ImGui::CalcTextSize(zt);
    dl->AddText(ImVec2(zp.x + val_w - zs.x, floorf(zp.y + (fh - zs.y) / 2)), col32(COL_TEXT), zt);
    ImGui::Dummy(ImVec2(val_w, fh));
    // How the picture shows it; the result is the same either way.
    static const char *const views[] = {"Crop", "Footage"};
    if (kit_segmented("##zoom_view", views, 2, &g_app.config.editor_zoom_view, (w - kit_px(6)) / 2))
        config_save(g_app.config, g_app.paths);
    kit_dim(g_app.config.editor_zoom_view ? "Drag the footage to aim" : "Drag the frame to aim");
    ImGui::Dummy(ImVec2(1, kit_px(8)));

    // Colour at the playhead: a slider for each value that keys it there (double-click puts it back to 100%); the
    // one last moved is the one the timeline's Colour lane shows.
    ed_caption("COLOUR");
    f32 cname_w = kit_px(84), lh = ImGui::GetTextLineHeight();
    for (i32 c = 0; c < EDIT_COLORS; c++) {
        ImGui::PushID(c);
        i32 l = ED_COLOR + c;
        f32 cv = (f32)color_at(ed.edit, c, p.pos);
        ImVec2 cp = ImGui::GetCursorScreenPos();
        dl->AddText(ImVec2(cp.x, floorf(cp.y + (fh - lh) / 2)), col32(c == ed.color_pick ? COL_TEXT : COL_DIM), COLOR_NAMES[c]);
        ImGui::Dummy(ImVec2(cname_w, fh));
        ImGui::SameLine(0, 0);
        bool reset = false;
        if (kit_slider("##color", &cv, 0.f, 2.f, w - cname_w - val_w, fh)) {
            if (cv > 0.97f && cv < 1.03f) cv = 1; // caught by 100%
            ed.color_pick = c;
            reset = true;
        }
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            cv = 1;
            reset = true;
        }
        if (reset) {
            i32 k = ln_key_at(ed.edit, l, p.pos);
            if (k < 0) k = ed_put_key(l, p.pos, cv);
            if (k >= 0) {
                ed.edit.color[c][k].v = cv;
                ed.dirty = true;
            }
        }
        ImGui::SameLine(0, 0);
        char ct[16];
        snprintf(ct, sizeof ct, "%.0f%%", cv * 100);
        ImVec2 vp = ImGui::GetCursorScreenPos(), vs = ImGui::CalcTextSize(ct);
        dl->AddText(ImVec2(vp.x + val_w - vs.x, floorf(vp.y + (fh - vs.y) / 2)), col32(COL_TEXT), ct);
        ImGui::Dummy(ImVec2(val_w, fh));
        ImGui::PopID();
    }
    ImGui::Dummy(ImVec2(1, kit_px(8)));

    // Transitions: fades from black at the start and to black at the end, then how the cut nearest the playhead
    // goes from one piece into the next. Lengths in seconds, 0 being none.
    ed_caption("TRANSITIONS");
    {
        EditPiece pc[EDIT_MAX_PIECES];
        i32 np = pieces_of(ed.edit, ed_duration(), pc);
        auto length_row = [&](const char *name, const char *id, f32 *len, bool on) {
            ImVec2 cp = ImGui::GetCursorScreenPos();
            dl->AddText(ImVec2(cp.x, floorf(cp.y + (fh - lh) / 2)), col32(on ? COL_TEXT : COL_FAINT), name);
            ImGui::Dummy(ImVec2(cname_w, fh));
            ImGui::SameLine(0, 0);
            ImGui::BeginDisabled(!on);
            f32 v = *len;
            if (kit_slider(id, &v, 0.f, 3.f, w - cname_w - val_w, fh)) {
                *len = v < TRANS_LEAST ? 0 : floorf(v * 20 + 0.5f) / 20; // in twentieths of a second
                ed.dirty = true;
            }
            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                *len = 0;
                ed.dirty = true;
            }
            ImGui::EndDisabled();
            ImGui::SameLine(0, 0);
            char lt[16];
            if (*len > 0) snprintf(lt, sizeof lt, "%.2f s", *len);
            else str_set(lt, "Off");
            ImVec2 vp = ImGui::GetCursorScreenPos(), vs = ImGui::CalcTextSize(lt);
            dl->AddText(ImVec2(vp.x + val_w - vs.x, floorf(vp.y + (fh - vs.y) / 2)), col32(on ? COL_TEXT : COL_FAINT), lt);
            ImGui::Dummy(ImVec2(val_w, fh));
        };
        length_row("Fade in", "##fade_in", &ed.edit.fade_in, true);
        length_row("Fade out", "##fade_out", &ed.edit.fade_out, true);
        // The cut nearest the playhead (none with one piece)
        i32 cut = -1;
        f64 best = 0, u = ed_play_u();
        for (i32 i = 1; i < np; i++) {
            f64 d = fabs(piece_start(ed.edit, ed_duration(), i) - u);
            if (cut < 0 || d < best) cut = i, best = d;
        }
        static const char *const kinds[TRANS_COUNT] = {"Cut", "Fade", "Crossfade"};
        static f32 no_len;
        i32 kind = cut > 0 ? ed.edit.pieces[cut].trans : -1;
        ImGui::BeginDisabled(cut < 0);
        if (kit_segmented("##trans", kinds, TRANS_COUNT, &kind, (w - kit_px(6)) / (f32)TRANS_COUNT) && cut > 0) {
            EditPiece &q = ed.edit.pieces[cut];
            q.trans = (u8)kind;
            if (kind == TRANS_CUT) q.trans_len = 0;
            else if (q.trans_len <= 0) q.trans_len = 0.5f;
            ed.dirty = true;
        }
        ImGui::EndDisabled();
        bool len_on = cut > 0 && ed.edit.pieces[cut].trans != TRANS_CUT;
        length_row("Length", "##trans_len", len_on ? &ed.edit.pieces[cut].trans_len : &no_len, len_on);
        if (len_on && ed.edit.pieces[cut].trans_len <= 0) ed.edit.pieces[cut].trans = TRANS_CUT;
        kit_dim(cut > 0 ? "At the cut nearest the playhead" : "Cuts get a transition here");
    }
    ImGui::Dummy(ImVec2(1, kit_px(8)));

    // The selected keys: how they ease into and out of the next, then copy and delete.
    i32 n = ed_sel_count();
    char cap[48];
    if (n) snprintf(cap, sizeof cap, "%d KEY%s SELECTED", n, n > 1 ? "S" : "");
    else str_set(cap, "KEYS");
    ed_caption(cap);
    static const char *const eases[EASE_COUNT] = {"Linear", "Smooth", "In", "Out", "Hold"};
    i32 common = n ? ed_sel_ease() : -1, pick = common;
    ImGui::BeginDisabled(!n);
    if (kit_segmented("##ease", eases, EASE_COUNT, &pick, (w - kit_px(6)) / (f32)EASE_COUNT) && pick >= 0) ed_set_ease(pick);
    f32 bw = (w - sp) / 2;
    if (kit_button(ICON_COPY "  Copy", KIT_GHOST, ImVec2(bw, 0), n > 0)) ed_copy();
    ImGui::SameLine();
    if (kit_button(ICON_DELETE "  Delete", KIT_GHOST, ImVec2(bw, 0), n > 0)) ed_delete_selected();
    ImGui::EndDisabled();
    ImGui::Dummy(ImVec2(1, kit_px(8)));
}

static bool g_ed_show_open_in; // "show open-in": the Edit tab scrolled to OPEN IN

// Export's square, the size of an editor's: a page icon over "Export". A click opens its formats under it, each row
// with the icons of the editors that import it and, under the mouse, what it carries (kit_tip, so the Tooltips switch
// decides). A row writes that file (ed_export_show).
static void ed_export_tile(f32 size)
{
    ImVec2 a = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton("##export", ImVec2(size, size));
    kit_tip("Export the edit for another editor");
    bool hot = ImGui::IsItemHovered(), held = hot && ImGui::IsItemActive();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, ImVec2(a.x + size, a.y + size), col32(hot ? COL_HOVER : COL_PANEL2, held ? 0.8f : 1), kit_px(6));
    ImGui::PushFont(g_font_small);
    f32 lh = ImGui::GetTextLineHeight();
    ImVec2 ls = ImGui::CalcTextSize("Export");
    ImGui::PopFont();
    ImGui::PushFont(g_font_icon);
    ImVec2 is = ImGui::CalcTextSize(ICON_FILE);
    ImGui::PopFont();
    f32 top = floorf(a.y + (size - is.y - lh) / 2);
    dl->AddText(g_font_icon, g_font_icon->FontSize, ImVec2(floorf(a.x + (size - is.x) / 2), top), col32(COL_TEXT), ICON_FILE);
    dl->AddText(g_font_small, g_font_small->FontSize, ImVec2(floorf(a.x + (size - ls.x) / 2), top + is.y), col32(COL_DIM),
                "Export");
    if (clicked) {
        dev_click("button", "Export");
        ImGui::OpenPopup("export_menu");
    }
    struct Row {
        ExportFormat fmt;
        const char  *label, *tip;
    };
    static const Row rows[] = {
        {EXPORT_OTIO, "OTIO", "The cut, the sound tracks by name and the markers in their colours. No zoom or volume "
                              "changes. Premiere turns purple markers green and may play the same sound on every track."},
        {EXPORT_FCP7, "Final Cut XML, older", "The cut, markers without their colours, and in Premiere the zoom. "
                                              "Premiere may put sound tracks on the wrong channels. Resolve may miss "
                                              "the markers saved in the clip: use OTIO for those."},
    };
    static_assert(COUNT(rows) == EXPORT_FORMATS, "a row for each format");
    kit_menu_under(a, ImVec2(a.x + size, a.y + size), "export_menu");
    kit_popup_style_push(6);
    if (ImGui::BeginPopup("export_menu")) {
        // A menu's width, or more where a label and its icons need it
        f32 isz = kit_px(18), icons = EXPORT_EDITORS * isz + (EXPORT_EDITORS - 1) * kit_px(4), w = kit_px(216);
        for (const Row &r : rows)
            w = ImMax(w, ceilf(kit_px(36) + ImGui::CalcTextSize(r.label).x + kit_px(12) + icons + kit_px(8)));
        kit_menu_caption("EXPORT AS", w);
        for (const Row &r : rows) {
            bool pick = kit_menu_item(ICON_FILE, r.label, false, w);
            kit_tip(r.tip);
            ImVec2 r0 = ImGui::GetItemRectMin(), r1 = ImGui::GetItemRectMax();
            for (i32 e = 0; e < EXPORT_EDITORS; e++)
                export_editor_draw(ImGui::GetWindowDrawList(), e,
                                   ImVec2(floorf(r1.x - kit_px(8) - (EXPORT_EDITORS - e) * isz -
                                                 (EXPORT_EDITORS - 1 - e) * kit_px(4)),
                                          floorf((r0.y + r1.y - isz) / 2)), isz);
            if (pick) ed_export_show(r.fmt);
        }
        ImGui::EndPopup();
    }
    kit_popup_style_pop();
}

static void ed_edit_tab(f32 w)
{
    Editor &ed = g_app.editor;
    const ImGuiStyle &st = ImGui::GetStyle();
    f32 sp = st.ItemSpacing.x;

    // The game it's filed under: the library's picker (lib_game_field)
    ed_caption("GAME");
    if (lib_game_field("##game", ed.item, w)) {
        snprintf(ed.result, sizeof ed.result, "Filed under %s", ed.item.info.game);
        ed.result_error = false;
    }
    ImGui::Dummy(ImVec2(1, kit_px(8)));

    if (adv_on()) adv_edit_panel(w);
    else ed_simple_panel(w);

    // Undo and redo, as buttons too.
    f32 bw = (w - sp) / 2;
    ed_caption("CHANGES");
    if (kit_button(ICON_UNDO "  Undo", KIT_GHOST, ImVec2(bw, 0), ed.undo_count > 0 || memcmp(&ed.edit, &ed.settled, sizeof ed.edit)))
        ed_undo(false);
    ImGui::SameLine();
    if (kit_button(ICON_RIGHT "  Redo", KIT_GHOST, ImVec2(bw, 0), ed.redo_count > 0)) ed_undo(true);
    ImGui::Dummy(ImVec2(1, kit_px(8)));

    // Export first, then the video editors found, each as its icon: Resolve gets the edit as OTIO, the rest the
    // clip (editors.cpp)
    ed_caption("OPEN IN");
    if (g_ed_show_open_in) { // `show open-in`
        ImGui::SetScrollHereY(0.3f);
        g_ed_show_open_in = false;
    }
    i32 nw = open_with_count();
    f32 sq = kit_px(40);
    i32 per_row = ImMax(1, (i32)((w + sp) / (sq + sp)));
    ed_export_tile(sq);
    for (i32 i = 0; i < nw; i++) {
        if ((i + 1) % per_row) ImGui::SameLine(0, sp);
        if (!open_with_button(i, sq)) continue;
        if (g_open_with[i].resolve) ed_open_in(i);
        else {
            ed_save_record();
            ed.result_error = !open_with(i, ed.item, ed.result, sizeof ed.result);
        }
    }
    ImGui::Dummy(ImVec2(1, kit_px(8)));

    // Its comment (the same as the card's), saved when the box is left.
    ed_caption("COMMENT");
    static char comment[LIB_COMMENT_MAX + 1];
    static u64 comment_key;
    if (comment_key != ed.item.key) {
        comment_key = ed.item.key;
        str_set(comment, lib_comment(ed.item.key));
    }
    f32 box_h = 5 * ImGui::GetTextLineHeight() + 2 * st.FramePadding.y;
    if (lib_comment_box("##comment", comment, sizeof comment, w, box_h)) library_set_comment(ed.item.key, comment, ed.item.name);
    if (ed.result[0]) {
        ImGui::PushStyleColor(ImGuiCol_Text, rgb(ed.result_error ? 0xff8a92 : COL_DIM));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + w);
        ImGui::TextUnformatted(ed.result);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
}

// A file the tab made or lists: Copy (to paste anywhere), Play, Show in folder. Right-aligned at the cursor's row.
static void ed_file_actions(const char *path, f32 right, f32 y)
{
    Editor &ed = g_app.editor;
    f32 fh = ImGui::GetFrameHeight(), gap = kit_px(2);
    wchar_t w[MAX_PATH];
    utf8_to_wide(path, w, MAX_PATH);
    const char *name = strrchr(path, '\\');
    name = name ? name + 1 : path;
    ImGui::SetCursorScreenPos(ImVec2(right - 3 * fh - 2 * gap, y));
    kit_next_tip("Copy the file");
    if (kit_icon_button(ICON_COPY, "##copy", KIT_GHOST)) {
        bool ok = clipboard_copy_file(w);
        if (ok) ed_share_touch(w);
        snprintf(ed.result, sizeof ed.result, ok ? "Copied %s" : "Couldn't copy %s", name);
        ed.result_error = !ok;
        str_set(ed.result_path, path);
    }
    ImGui::SameLine(0, gap);
    kit_next_tip("Play");
    if (kit_icon_button(ICON_PLAY, "##play", KIT_GHOST)) shell_execute(w, 0, 0, SW_SHOWNORMAL);
    ImGui::SameLine(0, gap);
    kit_next_tip("Show in folder");
    if (kit_icon_button(ICON_FOLDER, "##show", KIT_GHOST)) {
        Path p;
        wcsncpy(p.s, w, MAX_PATH - 1);
        p.s[MAX_PATH - 1] = 0;
        reveal_file(p);
    }
}

// A link's actions, right-aligned at `right` on the row at y: copy it, open it in the browser.
static void ed_link_actions(const char *url, f32 right, f32 y)
{
    Editor &ed = g_app.editor;
    f32 fh = ImGui::GetFrameHeight(), gap = kit_px(2);
    ImGui::SetCursorScreenPos(ImVec2(right - 2 * fh - gap, y));
    kit_next_tip("Copy the link");
    if (kit_icon_button(ICON_COPY, "##copy_link", KIT_GHOST)) {
        ImGui::SetClipboardText(url);
        str_set(ed.result, "Link copied, ready to paste.");
        ed.result_error = false;
    }
    ImGui::SameLine(0, gap);
    kit_next_tip("Open the link");
    if (kit_icon_button(ICON_LINK, "##open_link", KIT_GHOST)) {
        wchar_t w[512];
        utf8_to_wide(url, w, COUNT(w));
        shell_execute(w, 0, 0, SW_SHOWNORMAL);
    }
}

// The height of a card's title row
static f32 ed_card_head_h() { return ImGui::GetTextLineHeight() + kit_px(2) + g_font_small->FontSize; }

// A card's title row: icon, title, one dim line under it, kept to width w (its button goes to the right of it)
static void ed_card_head(const char *icon, const char *title, const char *line, f32 w, u32 line_col = 0)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 a = ImGui::GetCursorScreenPos();
    f32 lh = ImGui::GetTextLineHeight();
    dl->AddText(a, col32(COL_ACCENT), icon);
    f32 tx = a.x + lh + kit_px(8);
    text_clipped(dl, ImVec2(tx, a.y), a.x + w - tx, col32(COL_TEXT), title);
    ImGui::PushFont(g_font_small);
    text_clipped(dl, ImVec2(tx, a.y + lh + kit_px(2)), a.x + w - tx, line_col ? line_col : col32(COL_DIM), line);
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(1, ed_card_head_h()));
}

// Keep and Share. Keep makes a full-quality copy of the trim in Clips, at the height picked under it. Share does what share_decide picks for the
// edit; under it the same three tiles as the library's Share menu, File (a copy with the edit and one mixed sound
// track), Original (the source file, in its folder) and Link, each starting its own kind, the running one showing its
// step and percent. None touches the original.
static void ed_share_tab(f32 w)
{
    Editor &ed = g_app.editor;
    const ImGuiStyle &st = ImGui::GetStyle();
    f32 fh = ImGui::GetFrameHeight();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    bool keeping = ed_job_busy(ed.keep_job), sharing = ed_share_busy();
    f32 iw = w;

    // The name both use
    if (!ed.out_name[0]) str_set(ed.out_name, ed.item.name);
    ImGui::SetNextItemWidth(w);
    ImGui::InputTextWithHint("##outname", "Name", ed.out_name, sizeof ed.out_name);
    ImGui::Dummy(ImVec2(1, kit_px(2)));

    // How long the trim is, and what Share would do with it
    f64 len = pieces_len(ed.edit, ed_duration());
    char len_s[32];
    fmt_time(len, len_s, sizeof len_s);
    ShareDecision d = share_decide(ed_share_info(), &ed.edit);
    char max_s[24];
    share_size_text(d.max_bytes, max_s, sizeof max_s);

    // Keep: the title row with its buttons beside it. Keep small makes Share's file into Clips, kept for good.
    f32 head_h = ed_card_head_h(), gap = kit_px(12);
    f32 keep_row = head_h > fh ? head_h : fh;
    i32 clip_h = ed.item.info.height;
    {
        char line[96], at[16] = "Full quality";
        if (ed.edit.height && ed.edit.height < clip_h) snprintf(at, sizeof at, "%dp", ed.edit.height);
        snprintf(line, sizeof line, "%s, %s", at, len_s);
        f32 kw = kit_px(92);
        ImVec2 top = ImGui::GetCursorScreenPos();
        ImGui::SetCursorScreenPos(ImVec2(top.x, top.y + (keep_row - head_h) / 2));
        ed_card_head(ICON_SAVE, "Keep", line, iw - 2 * kw - gap - kit_px(8));
        ImGui::SetCursorScreenPos(ImVec2(top.x + iw - 2 * kw - kit_px(8), top.y + (keep_row - fh) / 2));
        char small_tip[96];
        snprintf(small_tip, sizeof small_tip, d.file_ok ? "A copy under %s, kept in Clips for good" :
                                                          "Too big for %s even squeezed: trim it shorter", max_s);
        kit_next_tip(small_tip);
        if (kit_button("Keep small", KIT_SECONDARY, ImVec2(kw, 0), !keeping && d.file_ok)) ed_start(true);
        ImGui::SameLine(0, kit_px(8));
        kit_next_tip("Full quality, saved in Clips");
        if (kit_button(keeping ? "Keeping..." : "Keep", KIT_SECONDARY, ImVec2(kw, 0), !keeping)) ed_start();
        ImGui::SetCursorScreenPos(ImVec2(top.x, top.y + keep_row + st.ItemSpacing.y));
    }
    // The height the clip is kept at: Source, or a lower one. One at or over the clip's own stays in its place, fainter:
    // it would keep the clip as it is, which is Source.
    {
        static const char *const labels[] = {"Source", "1080p", "720p", "480p"};
        f32 pad = kit_px(14);
        i32 kept = ed.edit.height && clip_h && ed.edit.height >= clip_h ? 0 : ed.edit.height;
        for (i32 i = 0; i < COUNT(labels); i++) {
            i32 h = i ? SAVE_HEIGHTS[i - 1] : 0;
            if (i) ImGui::SameLine(0, kit_px(6));
            char id[32];
            snprintf(id, sizeof id, "%s##keeph%d", labels[i], i);
            bool can = !h || !clip_h || h < clip_h;
            if (kit_chip(id, kept == h, 0, ImGui::CalcTextSize(labels[i]).x + 2 * pad, can) && ed.edit.height != h)
                ed_keep_height(h);
        }
    }
    ImGui::Dummy(ImVec2(1, kit_px(4)));

    // Share: the title row says what one click does, with the button beside it. A session has none.
    if (lib_shares(ed.item)) {
        bool can = (d.kind == SHARE_LINK ? d.link_ok : d.file_ok) || d.too_big;
        ImVec2 top = ImGui::GetCursorScreenPos();
        ImGui::SetCursorScreenPos(ImVec2(top.x, top.y + (keep_row - head_h) / 2));
        ed_card_head(ICON_SHARE, "Share", can ? d.why : d.link_why, iw - fh - gap, can ? 0 : col32(0xff8a92));
        // The Share button (share_square): a click shares as the rule picks, a right-click opens the Share menu.
        // A running Share turns it into its Cancel, the X in a ring filled to the percent.
        ImVec2 s0(top.x + iw - fh, top.y + (keep_row - fh) / 2), s1(s0.x + fh, s0.y + fh);
        ShareJobView j = ed.share_job ? share_job(ed.share_job) : ShareJobView{};
        ShareMenuState js = share_menu_state(j);
        ClipShareState cs = share_clip_state(ed.item.key, ed.path.s, ed_share_info(), &ed.edit);
        bool off = !js.running && (sharing || !(can || cs.link_ready));
        KitKind kind = js.running || off ? KIT_SECONDARY : share_ready_kind(cs, KIT_SECONDARY);
        i32 sb = share_square("##edshare", s0, s1, share_ready_icon(cs), kind, off, js.running ? js.progress : -1,
                              js.running ? "Cancel the share" : share_ready_tip(cs));
        if (off && sb == 1) sb = 0;
        if (sb == 1 && js.running) {
            log_line("editor: share %u cancelled", ed.share_job);
            share_cancel(ed.share_job);
        } else if (sb == 1) ed_share_rule(d);
        else if (sb == 2) ImGui::OpenPopup("ed_share_menu");
        kit_popup_style_push(8);
        if (ImGui::BeginPopup("ed_share_menu")) {
            char pick[64];
            i32 r = share_menu_body(d, ed_share_info(), &ed.edit, js, ed.item.key, ed.path.s, pick);
            if (r == SHARE_MENU_SHARE) ed_share_rule(d);
            else if (r == SHARE_MENU_HOST) ed_share_ask(SHARE_LINK, pick);
            else if (r == SHARE_MENU_CANCEL) share_cancel(ed.share_job);
            ImGui::EndPopup();
        }
        kit_popup_style_pop();
        ImGui::SetCursorScreenPos(ImVec2(top.x, top.y + keep_row + st.ItemSpacing.y));
    }
    ImGui::Dummy(ImVec2(1, kit_px(4)));

    // Keep's progress, or the last result with its file's actions: always one row, in its place.
    SaveJobView *v = save_view(keeping ? ed.keep_job : 0);
    ImVec2 a = ImGui::GetCursorScreenPos();
    f32 line_h = ImGui::GetTextLineHeight(), bar_h = kit_px(4);
    f32 ty = floorf(a.y + (fh - line_h) / 2);
    if (v) {
        char label[64], pc[16];
        f32 frac = v->progress;
        snprintf(label, sizeof label, "Keeping%s", v->state == SAVE_QUEUED ? ", waiting" : "");
        snprintf(pc, sizeof pc, "%.0f%%", frac * 100);
        dl->AddText(ImVec2(a.x, a.y), col32(COL_DIM), label);
        dl->AddText(ImVec2(a.x + w - ImGui::CalcTextSize(pc).x, a.y), col32(COL_DIM), pc);
        f32 by = a.y + line_h + kit_px(4);
        dl->AddRectFilled(ImVec2(a.x, by), ImVec2(a.x + w, by + bar_h), col32(COL_PANEL2), bar_h);
        if (frac > 0) dl->AddRectFilled(ImVec2(a.x, by), ImVec2(a.x + w * (frac > 1 ? 1 : frac), by + bar_h), col32(COL_ACCENT), bar_h);
        ImGui::Dummy(ImVec2(w, fh));
    } else if (ed.result[0]) {
        bool file = ed.result_path[0] && !ed.result_error, url = ed.result_url[0] && !ed.result_error;
        f32 text_w = file ? w - 3 * fh - kit_px(12) : url ? w - 2 * fh - kit_px(12) : w;
        text_clipped(dl, ImVec2(a.x, ty), text_w, col32(ed.result_error ? 0xff8a92 : COL_OK), ed.result);
        ImGui::PushID("result");
        if (file) ed_file_actions(ed.result_path, a.x + w, a.y);
        else if (url) ed_link_actions(ed.result_url, a.x + w, a.y);
        else ImGui::Dummy(ImVec2(w, fh));
        ImGui::PopID();
        ImGui::SetCursorScreenPos(ImVec2(a.x, a.y + fh + st.ItemSpacing.y));
    } else {
        ImGui::Dummy(ImVec2(w, fh));
    }
    ImGui::Dummy(ImVec2(1, kit_px(4)));

    // Recent shares, as many to a page as fit: name, age and size, then the file's actions. Raw file links, when
    // there are any, go under them (ed_raw_shares) and take their room first.
    f32 row_step = fh + st.ItemSpacing.y;
    static RawView raws[RAW_VIEWS_MAX];
    i32 raw_n = 0, ended_n = 0, made = raw_views(raws, RAW_VIEWS_MAX);
    for (i32 i = 0; i < made; i++) // the live ones, then the 3 that ended last
        if (raws[i].state != RAW_FAILED && (raws[i].state != RAW_ENDED || ended_n++ < 3)) raws[raw_n++] = raws[i];
    f32 raw_h = raw_n ? row_step * (raw_n + 1) + kit_px(8) : 0;
    i32 rows = (i32)((ImGui::GetContentRegionAvail().y - raw_h - row_step - kit_px(4)) / row_step);
    rows = rows < 1 ? 1 : rows > 8 ? 8 : rows;
    if (ed.share_page * rows >= ed.share_count && ed.share_page > 0) ed.share_page = (ed.share_count - 1) / rows;
    i32 pages = ed.share_count ? (ed.share_count + rows - 1) / rows : 1;
    ed_group_head("RECENT SHARES", "shares", &ed.share_page, pages, w);
    for (i32 r = 0; r < rows; r++) {
        i32 i = ed.share_page * rows + r;
        ImGui::PushID(200 + r);
        ImVec2 at = ImGui::GetCursorScreenPos();
        if (i < ed.share_count) {
            const ShareFile &f = ed.shares[i];
            char age[48], size[24], line[96];
            i64 mins = (now_us() - f.mtime_us) / 60000000;
            if (mins < 1) str_set(age, "now");
            else if (mins < 60) snprintf(age, sizeof age, "%lldm", mins);
            else if (mins < 48 * 60) snprintf(age, sizeof age, "%lldh", mins / 60);
            else snprintf(age, sizeof age, "%lldd", mins / 1440);
            fmt_size(f.size, size, sizeof size);
            snprintf(line, sizeof line, "%s - %s", size, age);
            f32 text_w = w - 3 * fh - kit_px(12);
            ImVec2 ls = ImGui::CalcTextSize(line);
            f32 ry = floorf(at.y + (fh - ls.y) / 2);
            text_clipped(dl, ImVec2(at.x, ry), text_w - ls.x - kit_px(8), col32(COL_TEXT), f.name);
            dl->AddText(ImVec2(at.x + text_w - ls.x, ry), col32(COL_DIM), line);
            wchar_t name[200];
            utf8_to_wide(f.name, name, COUNT(name));
            Path pth = path_join(cache_path(CACHE_SHARES), name);
            char u[MAX_PATH * 2];
            wide_to_utf8(pth.s, u, sizeof u);
            ed_file_actions(u, at.x + w, at.y);
            ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + fh + st.ItemSpacing.y));
        } else {
            if (i == 0) {
                char none[64];
                snprintf(none, sizeof none, "Nothing shared in the last %g days", g_app.config.share_keep_days);
                ImVec2 ts = ImGui::CalcTextSize(none);
                dl->AddText(ImVec2(at.x, floorf(at.y + (fh - ts.y) / 2)), col32(COL_FAINT), none);
            }
            ImGui::Dummy(ImVec2(w, fh));
        }
        ImGui::PopID();
    }
    if (raw_n) ed_raw_shares(raws, raw_n, w);
}

// Where Left or Right goes from `at` on the axis: the nearest key on a lane shown, end of the trim or start of a
// piece, that way.
static f64 ed_next_stop(f64 at, i32 dir)
{
    Editor &ed = g_app.editor;
    f64 best = dir > 0 ? ed_axis_len() : 0, eps = ed_frame() * 0.5;
    auto take = [&](f64 u) { ed_stop_take(&best, u, at, dir, eps); };
    if (ed_joined()) {
        EditPiece pc[EDIT_MAX_PIECES];
        i32 np = pieces_of(ed.edit, ed_duration(), pc);
        for (i32 i = 1; i < np; i++) take(piece_start(ed.edit, ed_duration(), i));
    } else {
        take(ed_in());
        take(ed_out());
    }
    for (i32 l = 0; l < ED_LANES; l++) {
        if (!ed_lane_shown(l)) continue;
        for (i32 k = 0; k < ln_count(ed.edit, l); k++) take(ed_u(ln_get(ed.edit, l, k).t));
    }
    return best;
}

static void screen_editor()
{
    Editor &ed = g_app.editor;
    Player &p = ed.player;
    ImGuiIO &io = ImGui::GetIO();
    ed_check_pending();
    ed_share_poll();
    if (ed.pending_job) {
        kit_dim("It opens here once it's saved");
        ui_wake(10);
        return;
    }
    if (!ed.open && ed.pending[0]) {
        kit_dim("Opening the saved file...");
        ui_wake(10); // look again soon: the scan posts its results, but probing can lag them
        return;
    }
    if (!ed.open) {
        g_app.ui.screen = SCREEN_LIBRARY;
        return;
    }
    if (!p.open) { // closed while the window was hidden
        p.id = 1;
        ed.tracks_ready = false;
        ed_player_open(&p, ed_in());
    }
    // Simple plays the file; Advanced its sequence, made on the next adv_update
    if (p.loaded && !ed.tracks_ready) {
        if (!adv_on()) player_sequence(&p, 0, 0);
        adv_resync();
        ed_apply_volumes();
        ed.tracks_ready = true;
    }
    // One piece plays from the in to the out; joined pieces play one after another (ed_follow_pieces).
    bool joined = ed_joined();
    if (adv_on()) {
        player_update(&p);
        adv_update();
        adv_cam_update();
    } else {
        if (!ed.cam.paused) player_pause(&ed.cam);
        p.loop_from = joined ? ed_s(0) : ed_in();
        p.stop_at = joined ? 0 : ed_out();
        player_update(&p);
        ed_follow_pieces();
        ed_follow_range();
    }
    if (ed.tracks_ready) ed_apply_volumes();
    // While the waveforms are measured, what's on screen goes first (each chunk measured wakes the window).
    if (ed.wave && !ed.wave->state && !adv_on()) {
        f64 wa = ed_s(ed.view_from), wz = ed_s(ed.view_from + ed.view_span);
        wave_view(ed.wave, wa < wz ? wa : wz, wa < wz ? wz : wa);
    }

    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 fh = ImGui::GetFrameHeight();
    ImVec2 avail = ImGui::GetContentRegionAvail();
    Config &cfg = g_app.config;

    // Header: back, the name, and the game and when under it; the Simple / Advanced switch on the right.
    ImVec2 h0 = ImGui::GetCursorScreenPos();
    f32 head_h = fmaxf(fh, g_font_big->FontSize + g_font_small->FontSize + kit_px(4));
    ImGui::SetCursorScreenPos(ImVec2(h0.x, h0.y + (head_h - fh) / 2));
    kit_next_tip("Back to the library", "Esc");
    bool back = kit_icon_button(ICON_BACK, "##back", KIT_GHOST);
    f32 mode_w = kit_px(196);
    {
        static const char *const modes[] = {ICON_SIMPLE "  Simple", ICON_ADVANCED "  Advanced"};
        ImGui::SetCursorScreenPos(ImVec2(h0.x + avail.x - mode_w, h0.y + (head_h - fh) / 2));
        if (kit_switch("##mode", modes, mode_w, fh, adv_on(), COL_PANEL2, COL_HOVER, COL_OFF)) adv_set_mode(!adv_on(), false);
        adv_ask_dialog();
    }
    f32 tx = h0.x + fh + kit_px(14), tw = avail.x - (tx - h0.x) - mode_w - kit_px(14);
    f32 ty = h0.y + (head_h - g_font_big->FontSize - g_font_small->FontSize - kit_px(4)) / 2;
    ImGui::PushFont(g_font_big);
    text_clipped(dl, ImVec2(tx, ty), tw, col32(COL_TEXT), lib_own_name(ed.item));
    ImGui::PopFont();
    char when[48], sub[160];
    fmt_when(ed.item.mtime_us, when, sizeof when);
    if (ed.item.info.game[0]) snprintf(sub, sizeof sub, "Editing  -  %s  -  %s", ed.item.info.game, when);
    else snprintf(sub, sizeof sub, "Editing  -  %s", when);
    ImGui::PushFont(g_font_small);
    text_clipped(dl, ImVec2(tx, ty + g_font_big->FontSize + kit_px(4)), tw, col32(COL_DIM), sub);
    ImGui::PopFont();

    // Body: the picture with its transport bar and the side panel on top; the timeline across the bottom. The
    // edge between them is dragged (double-click puts it back).
    f32 body_y = h0.y + head_h + kit_px(14), body_h = h0.y + avail.y - body_y;
    f32 split = kit_px(14);
    auto top_height = [&]() {
        f32 t = body_h * (cfg.editor_top > 0 ? cfg.editor_top : 0.56f);
        f32 lo = kit_px(240), hi = body_h - split - kit_px(200);
        if (t > hi) t = hi;
        if (t < lo) t = lo;
        if (t > body_h - split) t = body_h - split;
        return t > 1 ? t : 1;
    };
    f32 top_h = top_height();
    // The side panel's width: the edge between it and the picture is dragged too (double-click puts it back).
    f32 gap = kit_px(20);
    auto side_width = [&]() {
        f32 sw = cfg.editor_side > 0 ? kit_px(cfg.editor_side) : kit_px(372);
        f32 lo = kit_px(300), hi = avail.x - gap - kit_px(420);
        if (sw > hi) sw = hi;
        if (sw < lo) sw = lo;
        return sw;
    };
    f32 side_w = side_width(), main_w = avail.x - side_w - gap;
    f32 bar_h = fh + kit_px(16);
    f32 video_h = top_h - bar_h - kit_px(10);
    if (video_h < 1) video_h = 1;

    // The picture with the zoom at the playhead, on black, in one of two views (editor_zoom_view):
    //   Crop: the whole footage stays put and the frame that's kept moves and scales over it, the rest dimmed;
    //   Footage: the frame stays put (a little inside the panel) and the footage moves and scales behind it, what
    //   falls outside dimmed. Dragging aims either way: the frame or the footage follows the mouse.
    bool footage_view = cfg.editor_zoom_view == 1;
    ImVec2 pos(h0.x, body_y), pos1(pos.x + main_w, pos.y + video_h), a, b;
    dl->AddRectFilled(pos, pos1, IM_COL32(0, 0, 0, 255), kit_px(10));
    if (adv_on()) adv_cam_drag(); // before the picture, so a press on the webcam is the webcam's
    if (footage_view) {
        ImVec2 m(main_w * 0.1f, video_h * 0.1f);
        player_fit(p, ImVec2(pos.x + m.x, pos.y + m.y), ImVec2(main_w - 2 * m.x, video_h - 2 * m.y), &a, &b);
        ImGui::SetCursorScreenPos(pos);
        ImGui::InvisibleButton("picture", ImVec2(main_w > 1 ? main_w : 1, video_h > 1 ? video_h : 1));
    } else {
        player_fit(p, pos, ImVec2(main_w, video_h), &a, &b);
        ImGui::SetCursorScreenPos(a);
        ImGui::InvisibleButton("picture", ImVec2(b.x - a.x > 1 ? b.x - a.x : 1, b.y - a.y > 1 ? b.y - a.y : 1));
    }
    f64 z, cx, cy;
    zoom_at(ed.edit, p.pos, &z, &cx, &cy);
    i32 pic = adv_on() ? adv_picture_item() : -1;
    if (ImGui::IsItemActivated()) {
        ed.aiming = z > 1.001;
        if (ed.aiming) {
            ed.aim_key = adv_on() ? (pic >= 0 ? adv_key_at(ed.edit, pic, IKEY_ZOOM, p.pos) : -1) : ed_add_key(p.pos);
            ed.aim_mx = io.MousePos.x;
            ed.aim_my = io.MousePos.y;
            ed.aim_kx = cx;
            ed.aim_ky = cy;
            if (ed.aim_key < 0) ed.aiming = false;
        }
    }
    bool adv_aim = adv_on() && ed.aim_key < ed.edit.ikey_count && ed.edit.ikeys[ed.aim_key].what == IKEY_ZOOM;
    if (ImGui::IsItemActive() && ed.aiming && (adv_aim || (!adv_on() && ed.aim_key < ed.edit.key_count))) {
        f64 *kz = adv_on() ? &ed.edit.ikeys[ed.aim_key].v : &ed.edit.keys[ed.aim_key].z;
        f64 *kx = adv_on() ? &ed.edit.ikeys[ed.aim_key].x : &ed.edit.keys[ed.aim_key].x;
        f64 *ky = adv_on() ? &ed.edit.ikeys[ed.aim_key].y : &ed.edit.keys[ed.aim_key].y;
        // The footage follows the mouse at the zoom's scale; the frame follows it over the unzoomed footage
        f64 s = footage_view ? -1 / *kz : 1;
        f64 nx = ed.aim_kx + (io.MousePos.x - ed.aim_mx) / (b.x - a.x) * s;
        f64 ny = ed.aim_ky + (io.MousePos.y - ed.aim_my) / (b.y - a.y) * s;
        *kx = nx < 0 ? 0 : nx > 1 ? 1 : nx;
        *ky = ny < 0 ? 0 : ny > 1 ? 1 : ny;
        ed.dirty = true;
    } else if (ImGui::IsItemDeactivated()) {
        if (!ed.aiming) ed_toggle();
        ed.aiming = false;
    }
    ImVec2 uv0, uv1;
    zoom_uv(ed.edit, p.pos, &uv0, &uv1);
    // The kept frame (k0..k1) and the whole footage (f0..f1) on screen
    ImVec2 k0, k1, f0, f1;
    if (footage_view) {
        k0 = a, k1 = b;
        f32 sx = (b.x - a.x) / (uv1.x - uv0.x), sy = (b.y - a.y) / (uv1.y - uv0.y);
        f0 = ImVec2(a.x - uv0.x * sx, a.y - uv0.y * sy);
        f1 = ImVec2(f0.x + sx, f0.y + sy);
    } else {
        f0 = a, f1 = b;
        k0 = ImVec2(a.x + uv0.x * (b.x - a.x), a.y + uv0.y * (b.y - a.y));
        k1 = ImVec2(a.x + uv1.x * (b.x - a.x), a.y + uv1.y * (b.y - a.y));
    }
    dl->PushClipRect(pos, pos1, true);
    ed_draw_picture(p, f0, f1);
    if (adv_on()) adv_cam_draw(k0, k1);
    ImU32 shade = IM_COL32(0, 0, 0, 150);
    ImVec2 c0(f0.x > pos.x ? f0.x : pos.x, f0.y > pos.y ? f0.y : pos.y);
    ImVec2 c1(f1.x < pos1.x ? f1.x : pos1.x, f1.y < pos1.y ? f1.y : pos1.y);
    dl->AddRectFilled(c0, ImVec2(c1.x, k0.y), shade);
    dl->AddRectFilled(ImVec2(c0.x, k1.y), c1, shade);
    dl->AddRectFilled(ImVec2(c0.x, k0.y), ImVec2(k0.x, k1.y), shade);
    dl->AddRectFilled(ImVec2(k1.x, k0.y), ImVec2(c1.x, k1.y), shade);
    if (z > 1.001 || footage_view) dl->AddRect(k0, k1, IM_COL32(255, 255, 255, 200), 0, 0, kit_px(1.5f));
    dl->PopClipRect();
    if (z > 1.001) {
        char zt[32];
        snprintf(zt, sizeof zt, "%.1fx", z);
        badge(dl, ImVec2(a.x + kit_px(10), a.y + kit_px(10)), false, false, zt);
    }

    // The transport bar, as the Timeline's: Play and the playhead's time, zoom, then the in and out and their
    // length on the right with a button to clear them (with pieces: how many and their length, and in Advanced
    // Split and Delete). Fixed places, so nothing moves. What fits is decided by the bar's width and the file's
    // length alone, never by the times shown: in a narrow window the zoom buttons go first (- and + still zoom), then
    // the in and out, leaving their length, then that too.
    ImVec2 r0(pos.x, pos.y + video_h + kit_px(10));
    dl->AddRectFilled(r0, ImVec2(r0.x + main_w, r0.y + bar_h), col32(COL_PANEL), kit_px(10));
    f32 pad = kit_px(8), y = r0.y + (bar_h - fh) / 2;
    ImGui::SetCursorScreenPos(ImVec2(r0.x + pad, y));
    bool stopped = adv_on() ? !ed.adv_playing : p.paused;
    kit_next_tip(stopped ? "Play\nStep a frame\nTo the next key or cut" : "Pause\nStep a frame\nTo the next key or cut",
                 "Space\n, or .\nLeft or Right");
    if (kit_icon_button(stopped ? ICON_PLAY : ICON_PAUSE, "##play", KIT_PRIMARY)) ed_toggle();
    f64 dur = ed_duration(), alen = ed_axis_len();
    char t1[32];
    fmt_time(ed_play_u(), t1, sizeof t1, true);
    f32 x = r0.x + pad + fh + kit_px(12);
    ImGui::PushFont(g_font_bold);
    dl->AddText(ImVec2(x, floorf(y + (fh - ImGui::GetFontSize()) / 2)), col32(COL_TEXT), t1);
    fmt_time(dur, t1, sizeof t1, true); // the file's length holds the place in either mode, so nothing moves
    x += ImGui::CalcTextSize(t1).x + kit_px(18);
    ImGui::PopFont();
    f32 x_clear = r0.x + main_w - pad - fh, zoom_r = x + fh * 3 + kit_px(4);
    bool zoom_fits = zoom_r + kit_px(6) <= x_clear;
    if (zoom_fits) {
        ImGui::SetCursorScreenPos(ImVec2(x, y));
        kit_next_tip("Zoom out\nWhole clip, again: back\nZoom to in and out\nClose around the playhead"
                     "\nZoom around the mouse\nZoom around the playhead",
                     "-\n\\\nCtrl+\\\nShift+\\\nAlt+Wheel\nAlt+Shift+Wheel");
        if (kit_icon_button(ICON_ZOOM_OUT, "##view_out", KIT_GHOST, ed.view_span < alen)) ed_view_zoom_mid(2);
        ImGui::SameLine(0, kit_px(2));
        kit_next_tip("Zoom in\nWhole clip, again: back\nZoom to in and out\nClose around the playhead"
                     "\nZoom around the mouse\nZoom around the playhead",
                     "+\n\\\nCtrl+\\\nShift+\\\nAlt+Wheel\nAlt+Shift+Wheel");
        if (kit_icon_button(ICON_ZOOM_IN, "##view_in", KIT_GHOST, ed.view_span > 0.51)) ed_view_zoom_mid(0.5);
        // Pin active, the Timeline's own switch: in Simple only the tracks with sound in the view have a lane
        ImGui::SameLine(0, kit_px(2));
        bool pin = g_app.config.timeline_pin;
        kit_next_tip(pin ? "Pin active: only tracks with sound here" : "Pin active: off");
        if (kit_icon_button(ICON_PIN, "##pin", KIT_GHOST, !adv_on(), pin)) tl_pin_flip();
    }
    {
        bool lit = ed.edit.piece_count > 0 && !adv_on();
        f32 text_r = x_clear;
        // The room for the in and out: from the zoom buttons (or the playhead's time) to the clear button. The
        // widest each form can be is measured with the file's length in place of every time.
        f32 room = text_r - kit_px(6) - ((zoom_fits ? zoom_r : x - kit_px(18)) + kit_px(12));
        char wide[112], dt[32];
        fmt_time(dur, dt, sizeof dt, true);
        snprintf(wide, sizeof wide, "%s - %s   %s", dt, dt, dt); // or "99 pieces   <len>", whichever is wider
        f32 ww = ImGui::CalcTextSize(wide).x;
        snprintf(wide, sizeof wide, "99 pieces   %s", dt);
        ww = ImMax(ww, ImGui::CalcTextSize(wide).x);
        i32 form = ww <= room ? 2 : ImGui::CalcTextSize(dt).x <= room ? 1 : 0;
        char ta[32], tz[32], len[32], sel[112];
        ImGui::SetCursorScreenPos(ImVec2(x_clear, y));
        kit_next_tip("Clear in and out");
        if (kit_icon_button(ICON_CLOSE, "##clear_inout", KIT_GHOST, lit)) ed_clear_trim();
        if (adv_on()) {
            fmt_time(adv_len(ed.edit), len, sizeof len, true);
            snprintf(sel, sizeof sel, "%d item%s   %s", ed.edit.item_count, ed.edit.item_count == 1 ? "" : "s", len);
            lit = true;
        } else if (!joined) {
            fmt_time(ed_in(), ta, sizeof ta, true);
            fmt_time(ed_out(), tz, sizeof tz, true);
            fmt_time(ed_out() - ed_in(), len, sizeof len, true);
            snprintf(sel, sizeof sel, "%s - %s   %s", ta, tz, len);
        } else {
            EditPiece pc[EDIT_MAX_PIECES];
            i32 np = pieces_of(ed.edit, dur, pc);
            fmt_time(alen, len, sizeof len, true);
            snprintf(sel, sizeof sel, "%d piece%s   %s", np, np == 1 ? "" : "s", len);
        }
        if (form == 1) str_set(sel, len);
        if (form) {
            ImVec2 ks = ImGui::CalcTextSize(sel);
            f32 kx = text_r - kit_px(6) - ks.x;
            dl->AddText(ImVec2(kx, floorf(y + (fh - ks.y) / 2)), col32(lit ? COL_TEXT : COL_DIM), sel);
        }
    }

    // The side panel: Edit, or Keep & share.
    ImGui::SetCursorScreenPos(ImVec2(pos.x + main_w + gap, body_y));
    if (kit_card_begin("ed_side", ImVec2(side_w, top_h))) {
        f32 cw = ImGui::GetContentRegionAvail().x;
        static const char *const tabs[] = {"Edit", "Keep & share"};
        kit_segmented("##tab", tabs, 2, &ed.tab, (cw - kit_px(6)) / 2);
        ImGui::Dummy(ImVec2(1, kit_px(6)));
        // The tab scrolls when it's taller than the panel: a thin bar out in the card's right margin, so the
        // controls keep their width whether it shows or not.
        f32 bar = kit_px(10);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, bar);
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, kit_px(3));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, rgb(COL_PANEL, 0));
        ImGui::BeginChild("##ed_tab_body", ImVec2(cw + bar, ImGui::GetContentRegionAvail().y));
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(3);
        if (ed.tab == 0) ed_edit_tab(cw);
        else ed_share_tab(cw);
        kit_scroll_fade_window(COL_PANEL);
        ImGui::EndChild();
    }
    kit_card_end();

    // The edge between the picture and the side panel, in the gap between them.
    {
        static f32 grab_dx;
        f32 sx = pos.x + main_w;
        ImGui::SetCursorScreenPos(ImVec2(sx, body_y));
        ImGui::InvisibleButton("##split_side", ImVec2(gap, top_h));
        uit_item("##split_side");
        bool hot = ImGui::IsItemHovered() || ImGui::IsItemActive();
        if (ImGui::IsItemActivated()) grab_dx = io.MousePos.x - sx;
        if (ImGui::IsItemActive() && ImGui::IsMousePosValid()) {
            cfg.editor_side = (h0.x + avail.x - (io.MousePos.x - grab_dx) - gap) / kit_px(1);
            if (cfg.editor_side < 1) cfg.editor_side = 1;
            cfg.editor_side = side_width() / kit_px(1); // where it stopped, so a drag past the end comes straight back
        }
        if (hot && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) cfg.editor_side = 0;
        if (ImGui::IsItemDeactivated()) config_save(cfg, g_app.paths);
        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        f32 s = kit_px(1), cx2 = floorf(sx + gap / 2), mid = body_y + top_h / 2;
        dl->AddRectFilled(ImVec2(cx2 - 1.5f * s, mid - 22 * s), ImVec2(cx2 + 1.5f * s, mid + 22 * s), col32(hot ? COL_DIM : COL_PANEL2), 2 * s);
    }

    // The edge between the top and the timeline.
    {
        static f32 grab_dy;
        f32 sy = body_y + top_h;
        ImGui::SetCursorScreenPos(ImVec2(h0.x, sy));
        ImGui::InvisibleButton("##split_editor", ImVec2(avail.x, split));
        uit_item("##split_editor");
        bool hot = ImGui::IsItemHovered() || ImGui::IsItemActive();
        if (ImGui::IsItemActivated()) grab_dy = io.MousePos.y - sy;
        if (ImGui::IsItemActive() && ImGui::IsMousePosValid() && body_h > 0) {
            cfg.editor_top = (io.MousePos.y - grab_dy - body_y) / body_h;
            if (cfg.editor_top < 0.01f) cfg.editor_top = 0.01f;
            top_h = top_height();
            cfg.editor_top = top_h / body_h; // where it stopped, so a drag past the end comes straight back
        }
        if (hot && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) cfg.editor_top = 0;
        if (ImGui::IsItemDeactivated()) config_save(cfg, g_app.paths);
        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        f32 s = kit_px(1), mid = h0.x + avail.x / 2, cy2 = floorf(sy + split / 2);
        dl->AddRectFilled(ImVec2(mid - 22 * s, cy2 - 1.5f * s), ImVec2(mid + 22 * s, cy2 + 1.5f * s), col32(hot ? COL_DIM : COL_PANEL2), 2 * s);
    }

    // The timeline, across the whole width.
    ed_glide_step(io.DeltaTime);
    f32 tl_y = body_y + top_h + split;
    if (adv_on()) adv_timeline(ImVec2(h0.x, tl_y), avail.x, body_y + body_h - tl_y);
    else ed_timeline(ImVec2(h0.x, tl_y), avail.x, body_y + body_h - tl_y);

    // Keys (never while typing or with a menu open).
    bool keys_free = !io.WantTextInput && !ImGui::IsPopupOpen((const char *)0, ImGuiPopupFlags_AnyPopupId);
    i32 backslash = g_tl_backslash; // taken each frame, so a press while typing or in a popup is dropped
    g_tl_backslash = 0;
    if (backslash && keys_free) ed_zoom_key(backslash);
    if (keys_free && adv_on()) {
        adv_keys(&back);
    } else if (keys_free) {
        bool ctrl = io.KeyCtrl;
        joined = ed_joined();
        if (wa_key(WA_KEY_PLAY_RANGE)) ed_play_range();
        if (wa_key(WA_KEY_PLAY)) ed_toggle();
        if (!joined && wa_key(WA_KEY_IN) && p.pos < ed_out() - 0.2) ed_set_trim(p.pos, ed_out());
        if (!joined && wa_key(WA_KEY_OUT) && p.pos > ed_in() + 0.2) ed_set_trim(ed_in(), p.pos);
        if (wa_key(WA_KEY_MUTE)) play_mute_toggle();
        if (wa_key(WA_KEY_HOME)) ed_seek_u(0);
        if (!ctrl && ImGui::IsKeyPressed(ImGuiKey_K, false)) ed_add_key(p.pos);
        if (ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false)) {
            if (ed_sel_count()) ed_delete_selected();
            else ed_delete_key(ed_key_at(p.pos));
        }
        for (i32 i = 0; i < EASE_COUNT; i++)
            if (!ctrl && ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_1 + i), false) && ed_sel_count()) ed_set_ease(i);
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_A, false)) ed_select_all();
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_C, false)) ed_copy();
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_V, false)) ed_paste(p.pos);
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_Z, false)) ed_undo(io.KeyShift);
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_Y, false)) ed_undo(true);
        if (!ctrl && (ImGui::IsKeyPressed(ImGuiKey_Equal) || ImGui::IsKeyPressed(ImGuiKey_KeypadAdd))) ed_view_zoom_mid(0.5);
        if (!ctrl && (ImGui::IsKeyPressed(ImGuiKey_Minus) || ImGui::IsKeyPressed(ImGuiKey_KeypadSubtract))) ed_view_zoom_mid(2);
        // Left and Right jump between keys, the trim's ends and the pieces (a second with Shift); comma and period
        // step a frame. All on the axis, so cuts are stepped over.
        for (i32 dir = -1; dir <= 1; dir += 2) {
            f64 u = ed_play_u(), axis = ed_axis_len();
            auto in_axis = [&](f64 v) { return v < 0 ? 0 : v > axis ? axis : v; };
            if (ImGui::IsKeyPressed(dir < 0 ? ImGuiKey_LeftArrow : ImGuiKey_RightArrow)) {
                player_pause(&p);
                ed_seek_u(io.KeyShift ? in_axis(u + dir) : ed_next_stop(u, dir));
            }
            if (!ctrl && ImGui::IsKeyPressed(dir < 0 ? ImGuiKey_Comma : ImGuiKey_Period)) {
                player_pause(&p);
                ed_seek_u(in_axis(u + dir * ed_frame()));
            }
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            if (ed_sel_count()) ed_sel_clear();
            else back = true;
        }
    }
    // A change settles once nothing is held: it goes on the undo list and the record is written.
    if (!ImGui::IsAnyItemActive() && ed.lane_drag == ED_DRAG_NONE && !ed.adv_drag) ed_autosave();
    if (back) {
        editor_close();
        g_app.ui.screen = SCREEN_LIBRARY;
    }
}
