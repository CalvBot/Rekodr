// Playable copies of edited clips, so Clips\<year> always holds something that plays anywhere as it was meant.
//
// An unedited clip stays as it is, and so does another app's video (LibItem.dir), edited or not. An edited clip's
// Clips\<year>\<name>.mp4 is its edit rendered as Keep makes it (save.cpp: at the recording's quality, every track
// kept with the Mix rebuilt, a single trim stream-copied), and the untouched original is
// Clips\<year>\Source\<name>.mp4. The library lists the clip by its original (LibItem.rendered): its edit,
// pictures, records and the editor all keep to that file.
//
// A render is made on the save worker at low priority into Data\Rendering, then swapped in with ReplaceFile,
// which puts the render in Clips and moves the original into Source in one step on the same drive: Clips never
// lacks the file, and a render that fails changes nothing. Data\<name>.render.txt notes the edit it was made
// from. One render runs at a time, only with no other save waiting and no game being played: a save or a game
// stops it, and it's made again later. An edit is rendered once the editor is off the clip; while the editor is on
// a clip already rendered, 30 s after its last change, and a first render finished meanwhile waits to be swapped in
// until the editor is off it. A changed edit is rendered again. An edit reset to nothing, or
// render_edits off, puts the original back over the render.
//
// A clip kept at a lower height (EditRecord.height: picked in the editor, or its game's save height for a clip saved
// from the buffer, render_saved_clip) is rendered the same way, and with render_edits off too: the player asked for
// the smaller file. A height at or over the clip's own changes nothing.

static const i64 RENDER_SETTLE_US = 30ll * 1000000;
static const u64 RENDER_EVERY_MS = 10000; // how often the clips are looked over
// A finished render that can't go in is tried once a second; every this many tries the scrub workers let go first
static const i32 RENDER_LET_GO_EVERY = 30;

struct RenderNote {
    i64 edit_mtime_us; // the edit file's time when the render was made or last found the same
    u64 edit_hash;     // its bytes
};

struct RenderState {
    u32     job;        // the render on the save worker, 0 = none
    LibItem item;       // the clip it's for
    i64     edit_mtime_us;
    u64     edit_hash;
    Path    made;       // a finished render still to be swapped in ("" = none)
    i32     swap_tries;
    u64     next_ms;    // the next look over the clips
    bool    cleaned;    // leftovers in Data\Rendering cleared since start
    struct { u64 key, hash; } failed[32]; // renders that failed, not tried again until the edit changes
    i32     failed_at;
    u64     restore_logged; // the key whose original couldn't go back, logged once
    u64     waiting[LIB_MAX_ITEMS]; // clips the last look found needing a render, not yet started (keys)
    i32     waiting_count;
};
static RenderState g_render;

// What a clip's rendered copies come to: how many, and their bytes into `bytes`. Turning render_edits off frees
// that much.
static i32 render_copies_in(const LibItem *items, i32 n, i64 *bytes)
{
    i32 count = 0;
    i64 sum = 0;
    for (i32 i = 0; i < n; i++)
        if (items[i].rendered && items[i].render_size) {
            count++;
            sum += (i64)items[i].render_size;
        }
    if (bytes) *bytes = sum;
    return count;
}

// The library's rendered copies now (render_copies_in): for Options' storage and the render_edits switch.
static i32 render_copies(i64 *bytes)
{
    const Library &lib = g_app.library;
    return render_copies_in(lib.items, lib.item_count, bytes);
}

// How far the render of the clip `key` has got, 0..1, or -1 when none is running for it: the library card's mark.
static f32 render_progress(u64 key)
{
    if (!g_render.job || g_render.item.key != key) return -1;
    SaveJobView *v = save_view(g_render.job);
    return v && v->state == SAVE_RUNNING ? v->progress : 0;
}

// Whether a clip's edit waits to be rendered: found needing it on the last look over the clips (every
// RENDER_EVERY_MS), and not the one rendering now (render_progress).
static bool render_waiting(u64 key)
{
    if (g_render.job && g_render.item.key == key) return false;
    for (i32 i = 0; i < g_render.waiting_count; i++)
        if (g_render.waiting[i] == key) return true;
    return false;
}

// Whether an edit makes the clip's picture smaller than `m`'s (EditRecord.height).
static bool edit_shrinks(const EditRecord &e, const MediaInfo &m) { return e.height && e.height < m.height; }

// Whether an edit changes the clip of `m`: anything besides a height that it is at or under already.
static bool edit_makes_copy(const EditRecord &e, const MediaInfo &m)
{
    EditRecord rest = e;
    rest.height = 0;
    return !edit_is_default(rest) || edit_shrinks(e, m);
}

// What a clip needs: put the original back (no edit, or rendering off), render it (an edit not rendered as it is
// now), or nothing. `has_edit` is a non-empty edit, `same` the render note matches it.
enum RenderNeed : u8 { RENDER_NOTHING, RENDER_RESTORE, RENDER_MAKE };
static RenderNeed render_need(bool on, bool rendered, bool has_edit, bool same)
{
    if (!on || !has_edit) return rendered ? RENDER_RESTORE : RENDER_NOTHING;
    return rendered && same ? RENDER_NOTHING : RENDER_MAKE;
}

// Whether a render may start for a clip whose edit changed at `edit_mtime_us`: the editor is off it, or the clip is
// rendered already (the editor holds the original in Source, which a new render doesn't move) and the edit has
// been left alone RENDER_SETTLE_US.
static bool render_settled(bool editor_on_it, bool rendered, i64 edit_mtime_us, i64 now)
{
    return !editor_on_it || (rendered && now - edit_mtime_us >= RENDER_SETTLE_US);
}

static bool render_note_read(const LibItem &it, RenderNote *n)
{
    *n = {};
    FILE *f = _wfopen(lib_render_note_path(it).s, L"rb");
    if (!f) return false;
    bool ok = fscanf(f, "edit_time = %lld\nedit_hash = %llx", &n->edit_mtime_us, &n->edit_hash) == 2;
    fclose(f);
    return ok;
}

static void render_note_write(const LibItem &it, const RenderNote &n)
{
    Path p = lib_render_note_path(it);
    FILE *f = file_new(p);
    if (!f) return;
    fprintf(f, "edit_time = %lld\nedit_hash = %llx\n", n.edit_mtime_us, n.edit_hash);
    file_new_done(f, p);
}

// The edit file's time and the hash of its bytes; false when there's none.
static bool render_edit_stamp(const LibItem &it, i64 *mtime_us, u64 *hash)
{
    Path ef = lib_edit_path(it);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(ef.s, GetFileExInfoStandard, &fa)) return false;
    *mtime_us = filetime_to_us(fa.ftLastWriteTime);
    if (!hash) return true;
    // Only the edit's lines: a note written to the same file (a comment, a tag) leaves the copy as it is
    i64 size = 0;
    char *text = read_file(ef.s, &size);
    if (!text) return false;
    char *edit = (char *)malloc((size_t)size + 2);
    bool ok = edit && clipfile_part(text, false, edit, (i32)size + 2);
    if (ok) *hash = fnv64(edit, strlen(edit), fnv64("", 0));
    free(edit);
    free(text);
    return ok;
}

// Whether a clip's playable copy is its edit as the edit is now: rendered from an edit with the same lines.
static bool render_current(const LibItem &it)
{
    RenderNote n;
    i64 mtime;
    u64 hash;
    return it.rendered && render_note_read(it, &n) && render_edit_stamp(it, &mtime, &hash) && n.edit_hash == hash;
}

// Where a render is made before it's swapped in: <save_dir>\Data\Rendering
static Path render_dir() { return path_join(save_data_dir(g_app.config.save_dir), L"Rendering"); }

// Puts a clip's original back in Clips over its render. True when it went (or there was nothing to put back).
static bool render_restore(const LibItem &it)
{
    Path src = lib_item_path(it), clip = lib_playable_path(it);
    if (!path_exists(src.s)) return true;
    if (!MoveFileExW(src.s, clip.s, MOVEFILE_REPLACE_EXISTING)) {
        if (g_render.restore_logged != it.key)
            log_line("render: couldn't put %s's original back (%d); trying again", log_tag(it.name).s,
                     (int)GetLastError());
        g_render.restore_logged = it.key;
        return false;
    }
    DeleteFileW(lib_render_note_path(it).s);
    projects_media_moved(src, clip);
    log_line("render: %s is its original again", log_tag(it.name).s);
    return true;
}

// Swaps a finished render in for the clip: the original into Source in the same step if it's still in Clips.
// False when it couldn't (the file's open somewhere), with the move's own error in *err: it's tried again.
static bool render_swap(const LibItem &it, const Path &made, DWORD *err)
{
    Path clip = lib_playable_path(it);
    LibItem orig = it;
    orig.rendered = true;
    Path src = lib_item_path(orig);
    bool ok;
    if (!it.rendered) {
        Path dir = src;
        *wcsrchr(dir.s, L'\\') = 0;
        SHCreateDirectoryExW(0, dir.s, 0);
        // Left by a swap that got only halfway: the original is in Source, and the render takes the empty place
        if (path_exists(src.s) && !path_exists(clip.s)) {
            ok = MoveFileExW(made.s, clip.s, 0) != 0;
            *err = ok ? 0 : GetLastError();
            if (ok) projects_media_moved(clip, src);
            return ok;
        }
        if (path_exists(src.s)) {
            log_line("render: %s has an original in Source already; left as it is", log_tag(it.name).s);
            *err = ERROR_ALREADY_EXISTS;
            return false;
        }
        ok = ReplaceFileW(clip.s, made.s, src.s, REPLACEFILE_IGNORE_MERGE_ERRORS, 0, 0) != 0;
        *err = ok ? 0 : GetLastError();
        // The original went to Source but the render couldn't take its place: in it goes now, or the original back.
        // Another program that has both open, as a virus scanner does, is waited for half a second.
        if (*err == ERROR_UNABLE_TO_MOVE_REPLACEMENT_2)
            for (i32 i = 0; i < 20 && !path_exists(clip.s); i++) {
                if (i) Sleep(25);
                if (!MoveFileExW(made.s, clip.s, 0)) MoveFileExW(src.s, clip.s, 0);
            }
        ok = ok || (path_exists(clip.s) && path_exists(src.s) && !path_exists(made.s));
    } else {
        ok = MoveFileExW(made.s, clip.s, path_exists(clip.s) ? MOVEFILE_REPLACE_EXISTING : 0) != 0;
        *err = ok ? 0 : GetLastError();
    }
    if (ok) *err = 0;
    if (ok && !it.rendered) projects_media_moved(clip, src); // exports go on pointing at the original
    return ok;
}

static bool render_failed_before(u64 key, u64 hash)
{
    for (auto &f : g_render.failed)
        if (f.key == key && f.hash == hash) return true;
    return false;
}

// Queues the render of `it` with its edit `rec`. False when it couldn't be queued.
static bool render_start(const LibItem &it, const EditRecord &rec, i64 edit_mtime_us, u64 hash)
{
    static EditJob j;
    j = {};
    j.src = lib_item_path(it);
    j.out_dir = render_dir();
    j.info = it.info;
    j.edit = rec;
    str_set(j.stem, it.name);
    wchar_t stem[256];
    utf8_to_wide(it.name, stem, COUNT(stem));
    Path old = {};
    swprintf(old.s, MAX_PATH, L"%s\\%s.mp4", j.out_dir.s, stem);
    DeleteFileW(old.s);
    wcscat_s(old.s, L".part");
    DeleteFileW(old.s);
    u32 id = save_queue(SAVE_RENDER, 0, 0, j.stem, &j);
    if (!id) return false;
    g_render.job = id;
    g_render.item = it;
    g_render.edit_mtime_us = edit_mtime_us;
    g_render.edit_hash = hash;
    log_line("render: %s queued (save %u)", log_tag(it.name).s, id);
    return true;
}

// The finished render in place: noted, and the library sees the clip as rendered.
static void render_finish()
{
    RenderNote note = {g_render.edit_mtime_us, g_render.edit_hash};
    LibItem it = g_render.item;
    it.rendered = true;
    render_note_write(it, note);
    log_line("render: %s is its edit now, the original in Clips\\Source", log_tag(it.name).s);
    g_render.made = {};
    library_rescan();
}

// Swaps the finished render in (render_swap) and finishes it. A scrub worker keeps a big file it read open: on a
// render's first refusal, and every RENDER_LET_GO_EVERY after it (a clip being scrubbed opens it again), they let go
// and it's tried again at once. Each of those refusals is logged with its error.
static bool render_swap_in()
{
    RenderState &r = g_render;
    DWORD err = 0;
    bool swapped = render_swap(r.item, r.made, &err);
    if (!swapped && r.swap_tries % RENDER_LET_GO_EVERY == 0) {
        scrub_links_let_go();
        swapped = render_swap(r.item, r.made, &err);
        if (!swapped) log_line("render: couldn't put %s's render in place (%d); trying again",
                               log_tag(r.item.name).s, (int)err);
    }
    if (swapped) {
        render_finish();
        return true;
    }
    ++r.swap_tries;
    return false;
}

// The editor is on the clip (it plays the original, which a first render's swap moves).
static bool render_editor_on(const LibItem &it) { return g_app.editor.open && g_app.editor.item.key == it.key; }

// The save worker finished, failed or stopped a render.
static void render_on_save(u32 id, i64 what, const char *text)
{
    RenderState &r = g_render;
    if (id != r.job) return;
    r.job = 0;
    if (what == SAVE_EV_DONE) {
        utf8_to_wide(text, r.made.s, MAX_PATH);
        r.swap_tries = 0;
        if (!(!r.item.rendered && render_editor_on(r.item))) render_swap_in();
    } else if (what == SAVE_EV_FAILED) {
        auto &f = r.failed[r.failed_at++ % COUNT(r.failed)];
        f.key = r.item.key;
        f.hash = r.edit_hash;
    }
    r.next_ms = 0; // the next clip, if any
}

// The edit file of a clip Rekodr saved, by the settings of its save
static Path render_clip_edit(const SaveSettings &c, const Path &clip)
{
    wchar_t stem[256];
    const wchar_t *name = wcsrchr(clip.s, L'\\');
    swprintf(stem, COUNT(stem), L"%s", name ? name + 1 : clip.s);
    if (wchar_t *dot = wcsrchr(stem, L'.')) *dot = 0;
    Path edit = {};
    swprintf(edit.s, MAX_PATH, L"%s\\%s.rkdr", save_data_dir(c.save_dir).s, stem);
    return edit;
}

// A clip made from the buffer, of `game_exe`, about to get its name `clip`: when its game's clips are kept at a lower
// height (save_h_for), its edit says so, and the smaller file is rendered once no game is played. Its height isn't
// known yet: a clip at or under it is left as it is. Called by the save's worker. An edit that can't be read or written
// leaves the file as it was, and the clip is kept as recorded.
static SavedEdit render_saved_clip(const SaveSettings &c, const Path &clip, const char *game_exe)
{
    i32 h = save_h_for(c.apps, c.app_count, c.save_h, game_exe);
    if (!h || !c.save_dir.s[0]) return {};
    Path edit = render_clip_edit(c, clip);
    SavedEdit e = {true, path_exists(edit.s), 0};
    static EditRecord rec; // one save of a clip at a time
    if (!edit_read(edit, &rec)) {
        log_line("render: a clip stays as recorded, not %dp: its edit couldn't be read", h);
        return {};
    }
    e.height = rec.height;
    rec.height = h;
    e.wrote = edit_write(edit, rec);
    if (e.wrote) log_line("render: %s is kept at %dp", log_tag(clip.s).s, h);
    else log_line("render: %s stays as recorded, not %dp: its edit couldn't be written", log_tag(clip.s).s, h);
    return e;
}

// The clip didn't get its name: its edit file is as it was before render_saved_clip
static void render_saved_undo(const SaveSettings &c, const Path &clip, const SavedEdit &e)
{
    if (!e.wrote) return;
    Path edit = render_clip_edit(c, clip);
    if (!e.there) {
        DeleteFileW(edit.s);
        return;
    }
    static EditRecord rec;
    if (!edit_read(edit, &rec)) return; // it keeps the height it was given
    rec.height = e.height;
    edit_write(edit, rec);
}

// Clears what a render left in Data\Rendering when the app stopped in the middle.
static void render_clean_leftovers()
{
    Path dir = render_dir();
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW(path_join(dir, L"*").s, &f);
    if (h == INVALID_HANDLE_VALUE) return;
    do
        if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(path_join(dir, f.cFileName).s);
    while (FindNextFileW(h, &f));
    FindClose(h);
}

// The look over the clips reads every clip's edit file and render note in the save folder's Data: on a worker
// thread, so a slow or sleeping drive never holds up the window. The main thread hands it the clips (a copy) and
// later acts on what it found: starting a render (reading that one edit), putting an original back, or noting one
// that waits.
enum : LONG { RENDER_LOOK_IDLE, RENDER_LOOK_ASKED, RENDER_LOOK_DONE };
struct RenderFound {
    i32        item; // in the clips looked at
    RenderNeed need; // RENDER_RESTORE or RENDER_MAKE
    i64        mtime; // RENDER_MAKE: the edit file's time and bytes
    u64        hash;
};
static struct {
    volatile LONG state;  // RENDER_LOOK_*: the worker has the lists while ASKED, the main thread otherwise
    HANDLE        thread, wake;
    u64           asked_ms;
    bool          all;     // render_edits as it was asked
    bool          clean;   // leftovers in Data\Rendering cleared first
    LibItem       *items;  // the clips to look at, newest first
    i32           item_count;
    RenderFound   *found;
    i32           found_count;
} g_render_look;

// Looks over `items` as render_tick asks: each clip that needs its original put back or a render made, newest first,
// into `found`. A render note whose edit was only written again, the same bytes, gets the new time.
static i32 render_look(const LibItem *items, i32 n, bool all, RenderFound *found)
{
    i32 count = 0;
    for (i32 i = 0; i < n; i++) {
        const LibItem &it = items[i];
        i64 mtime = 0;
        bool has_edit = render_edit_stamp(it, &mtime, 0);
        // A smaller picture is made with playable copies off too: the player asked for a smaller file
        bool on = all, read = false;
        EditRecord rec;
        if (has_edit && !all) {
            if (!edit_read(lib_edit_path(it), &rec)) continue; // not known now: the next look sees
            read = true;
            on = edit_shrinks(rec, it.info);
        }
        RenderNote note = {};
        bool noted = it.rendered && render_note_read(it, &note);
        RenderNeed need;
        u64 hash = 0;
        if (has_edit && on && !(noted && note.edit_mtime_us == mtime)) {
            // The edit's time moved: it may be the same edit written again, or reset to nothing
            if (!read && !edit_read(lib_edit_path(it), &rec)) continue;
            has_edit = edit_makes_copy(rec, it.info) && render_edit_stamp(it, &mtime, &hash);
            if (has_edit && noted && note.edit_hash == hash) {
                note.edit_mtime_us = mtime;
                render_note_write(it, note);
            }
            need = render_need(on, it.rendered, has_edit, noted && note.edit_hash == hash);
        } else {
            need = render_need(on, it.rendered, has_edit, true) == RENDER_RESTORE ? RENDER_RESTORE : RENDER_NOTHING;
        }
        if (need == RENDER_NOTHING) continue;
        found[count++] = {i, need, mtime, hash};
    }
    return count;
}

static DWORD WINAPI render_look_thread(void *)
{
    for (;;) {
        WaitForSingleObject(g_render_look.wake, INFINITE);
        if (g_render_look.state != RENDER_LOOK_ASKED) continue;
        if (g_render_look.clean) render_clean_leftovers();
        g_render_look.found_count =
            render_look(g_render_look.items, g_render_look.item_count, g_render_look.all, g_render_look.found);
        InterlockedExchange(&g_render_look.state, RENDER_LOOK_DONE);
    }
}

// Hands the library's clips to the look (render_look_thread): our own clips in the save folder, probed
static void render_look_ask()
{
    if (!g_render_look.items) {
        g_render_look.items = (LibItem *)malloc(LIB_MAX_ITEMS * sizeof(LibItem));
        g_render_look.found = (RenderFound *)malloc(LIB_MAX_ITEMS * sizeof(RenderFound));
        g_render_look.wake = CreateEventW(0, FALSE, FALSE, 0);
        if (!g_render_look.items || !g_render_look.found || !g_render_look.wake) return;
        g_render_look.thread = CreateThread(0, 0, render_look_thread, 0, 0, 0);
    }
    if (!g_render_look.thread) return;
    const Library &lib = g_app.library;
    i32 n = 0;
    for (i32 i = 0; i < lib.item_count && n < LIB_MAX_ITEMS; i++) {
        const LibItem &it = lib.items[i];
        if (it.kind != LIB_CLIPS || it.dir || _stricmp(it.ext, ".mp4") || !it.probed) continue; // not another app's
        g_render_look.items[n++] = it;
    }
    g_render_look.item_count = n;
    g_render_look.asked_ms = GetTickCount64();
    g_render_look.all = g_app.config.render_edits;
    g_render_look.clean = !g_render.cleaned;
    g_render.cleaned = true;
    InterlockedExchange(&g_render_look.state, RENDER_LOOK_ASKED);
    SetEvent(g_render_look.wake);
}

// The clip `key` in the library now, as it was when the look was asked (the same file, rendered or not); 0 if it
// changed or went meanwhile
static const LibItem *render_look_still(const LibItem &was)
{
    const Library &lib = g_app.library;
    for (i32 i = 0; i < lib.item_count; i++)
        if (lib.items[i].key == was.key)
            return lib.items[i].rendered == was.rendered && !strcmp(lib.items[i].name, was.name) ? &lib.items[i] : 0;
    return 0;
}

// Acts on the look's findings: puts originals back, starts the newest render that may start, and notes the rest as
// waiting (render_waiting). Findings from before render_edits changed, or kept past a render's swap, go unused.
static void render_look_act(bool game)
{
    RenderState &r = g_render;
    u64 age_ms = GetTickCount64() - g_render_look.asked_ms;
    if (g_render_look.all != g_app.config.render_edits || age_ms > 2 * RENDER_EVERY_MS) {
        r.next_ms = 0;
        return;
    }
    bool busy = game || g_app.saving.jobs_running > 0, started = false;
    i64 now = now_us();
    r.waiting_count = 0;
    for (i32 i = 0; i < g_render_look.found_count; i++) {
        const RenderFound &f = g_render_look.found[i];
        const LibItem *it = render_look_still(g_render_look.items[f.item]);
        if (!it) continue;
        if (f.need == RENDER_RESTORE) {
            if (render_restore(*it)) library_rescan();
            continue;
        }
        if (render_failed_before(it->key, f.hash)) continue;
        if (!started && !busy && render_settled(render_editor_on(*it), it->rendered, f.mtime, now)) {
            static EditRecord rec;
            if (edit_read(lib_edit_path(*it), &rec) && render_start(*it, rec, f.mtime, f.hash)) {
                started = true;
                continue;
            }
        }
        r.waiting[r.waiting_count++] = it->key;
    }
}

// Once a second on the main thread: stops a render when a game is played, swaps in a finished one, and every
// RENDER_EVERY_MS has the clips looked over (render_look_thread) for one to render or put back.
static void render_tick()
{
    RenderState &r = g_render;
    bool game = g_app.audio.game.s[0] != 0;
    if (r.job) {
        const SaveJobView *v = save_view(r.job);
        if (!v || v->state >= SAVE_DONE) r.job = 0; // cancelled before it ran
        else if (game) {
            log_line("render: a game is being played; %s waits", log_tag(r.item.name).s);
            save_cancel(r.job);
            r.job = 0;
        }
        return;
    }
    if (r.made.s[0]) {
        if (!r.item.rendered && render_editor_on(r.item)) return;
        if (render_swap_in()) return;
        if (r.swap_tries >= 300) { // five minutes of it held open somewhere
            DeleteFileW(r.made.s);
            r.made = {};
        }
        return;
    }
    // The look's findings, once it's done: acted on for the clips still in the library as they were
    if (InterlockedCompareExchange(&g_render_look.state, RENDER_LOOK_IDLE, RENDER_LOOK_DONE) == RENDER_LOOK_DONE) {
        render_look_act(game);
        return;
    }
    u64 now_ms = GetTickCount64();
    if (now_ms < r.next_ms || g_app.library.scanning || g_render_look.state != RENDER_LOOK_IDLE) return;
    r.next_ms = now_ms + RENDER_EVERY_MS;
    if (!g_app.config.save_dir.s[0]) return;
    render_look_ask();
}
