// Clip page links that play an old version of their clip: it was edited since (R2Share.edited), and the update as it left
// the editor didn't work, was cut off by a quit or a crash, or the link was paused. One at a time, each link gets the
// clip as it is now, at its own address (share_update_link), while no game is played and nothing else is saved. One
// that can't get it is tried again later (R2_UPDATE_AGAIN_US), and the first time the player is told. A paused link
// that's to play again (R2Share.bring) stays paused until it has it. A card's older links that play and those on an
// uploader stay as they are.

static const i64 OLD_LINKS_EVERY_US = 10ll * 1000000, OLD_LINKS_START_US = 60ll * 1000000;
static const i64 OLD_LINKS_UNREAD_US = 60ll * 1000000;

static struct {
    u32  job;      // the update's Share job, 0 = none runs
    i64  next_us;  // when to look again: not before the Library is read, OLD_LINKS_START_US after the start
    char key[R2_KEY_MAX], title[256];
    bool paused;
} g_old_links;

// `no_clip`: its clip isn't in the Library, and only its coming back helps (its drive connected again, say)
static void old_links_failed(const char *why, bool no_clip = false)
{
    const auto &o = g_old_links;
    i32 tries = r2_update_failed(o.key, now_us());
    if (!tries) return;
    log_line("links: %s didn't get its clip's new version (%d tries): %s", o.key, tries, why);
    if (tries > 1) return;
    char text[600];
    if (no_clip) {
        snprintf(text, sizeof text, "Unless its clip comes back to the Library: %s", o.title);
        toast_notice(o.paused ? "Link won't play again" : "Link keeps the old version", text, true);
        return;
    }
    snprintf(text, sizeof text, "%s: %s. Rekodr tries again later", o.title, why);
    toast_notice(o.paused ? "Link stays paused" : "Link plays the old version", text, true);
}

// Once a second on the main thread
static void old_links_tick()
{
    auto &o = g_old_links;
    if (o.job) {
        ShareJobView v = share_job(o.job);
        if (v.id && v.state < SHARE_DONE) return;
        o.job = 0;
        // Cancelled: the player shared the clip meanwhile, which updates the link
        if (v.state == SHARE_FAILED && strcmp(v.error, "Cancelled")) old_links_failed(v.error);
        return;
    }
    i64 now = now_us();
    if (!o.next_us) o.next_us = now + OLD_LINKS_START_US;
    if (now < o.next_us) return;
    o.next_us = now + OLD_LINKS_EVERY_US;
    const Library &lib = g_app.library;
    if (!r2_ready() || g_app.audio.game.s[0] || g_app.saving.jobs_running > 0 || lib.scanning || !lib.item_count) return;
    static R2Share s;
    if (!r2_old_link(g_app.editor.open ? g_app.editor.item.key : 0, now, &s) || r2_bucket_refuses()) return;
    str_set(o.key, s.key);
    str_set(o.title, s.title);
    o.paused = s.paused != 0;
    const LibItem *it = 0;
    for (i32 i = 0; i < lib.item_count && !it; i++)
        if (lib.items[i].key == s.lib_key) it = &lib.items[i];
    if (!it) {
        old_links_failed("its clip isn't in the Library", true);
        return;
    }
    static EditRecord rec;
    LibEdit has = it->probed ? lib_item_edit(*it, &rec) : LIB_EDIT_UNREAD;
    if (has == LIB_EDIT_UNREAD) { // an edit that can't be read isn't a changed one
        r2_update_later(s.key, now + OLD_LINKS_UNREAD_US);
        return;
    }
    const EditRecord *edit = has == LIB_EDIT_HAS ? &rec : 0;
    Path file = lib_item_path(*it);
    char ready[512];
    if (share_ready_link(s.lib_key, share_source_hash(file.s, edit), ready, sizeof ready) && !strcmp(ready, s.url)) {
        r2_link_current(s.key);
        return;
    }
    o.job = share_update_link(file.s, it->info, edit, s.title, it->info.game, s.lib_key, s.key);
    if (o.job) log_line("links: %s gets its clip's new version", s.key);
}
