// Setup codes (Options > General, Setup code): the player's setup as one line of text to paste in Discord, made on
// the PC and sent nowhere. "<version>-<payload>": the version as report IDs start (setup_code_version), the payload
// base64url (no padding) of raw deflate (setup_deflate) of:
//   u8 SETUP_SCHEMA
//   each setting that differs from the default, in SETUP_KEYS' order: varint(its index + 1), varint(length), its
//   value as settings.txt has it (a setting on several lines: their values joined by \n); then varint 0
//   text lines: "x <key> = <value>" a setting SETUP_KEYS doesn't list (a plugin's), "a <exe>|<category>|<session
//   mode>|<bitrate>|<fps>|<rate control>|<cq>|<preset>|<height>|<window>|<clip saved>|<mic>|<save height>" a known
//   game or an app with settings of its own, "n <count>" how many apps are known, "s <name> <value>" the state
// The keys, tokens and accounts (setup_secret) aren't in it at all, not even as set; the names SETUP_NAMES lists
// only say <set>; every other value goes through scrub_text. ASCII only. codeview.py (in rekodr-dev) reads
// one, with SETUP_KEYS from this file; the app only makes them.

static const u8 SETUP_SCHEMA = 1;
static const i32 SETUP_CODE_FITS = 2000; // one Discord message

// The settings in the order the payload numbers them: config_write's, one entry per key. Kept in step with
// config_write by test_setup_code.
static const char *const SETUP_KEYS[] = {
    "save_dir", "buffer_dir", "cache_dir", "backup_on", "backup_dir", "backup_sessions", "clip_names", "session_names",
    "buffer_by_size", "buffer_size_own", "buffer_hours", "buffer_gb", "min_free_gb", "watch", "discord_dir",
    "record_mode", "output_idx", "fps", "height", "codec", "encoder", "bitrate_mbps", "desktop_bitrate_mbps",
    "draw_mouse", "scrub_cache_mb", "capture", "window_capture", "preset", "rate_control", "cq",
    "peak_factor", "spatial_aq", "encoder_args", "resolve", "open_with_vegas", "open_with_capcut", "open_with_added",
    "open_with_xml", "mic", "session_gap_min", "session_min_length_min", "share_keep_days",
    "wave_ms", "folder_warn_gb", "game_lookup", "steam_type_check", "raw_warned", "raw_upload", "raw_share",
    "timeline_pin", "send_stats", "send_crashes",
    "worker_reports", "clip_updates", "test_record", "dev_scrub_light", "dev_xmp_markers",
    "auto_update", "update_chip", "update_when_away", "tooltips",
    "seen_version", "flat_look", "setup_done", "setup_page", "sgdb_key", "art_service",
    "r2_account", "r2_access_key", "r2_bucket", "r2_public_url", "r2_read_cap", "r2_read_rate", "link_uploaders",
    "share_max_mb", "share_min_quality", "social_copy_mb", "share_kbps_360_30", "share_kbps_360_60",
    "share_kbps_480_30", "share_kbps_480_60", "share_kbps_720_30", "share_kbps_720_60", "share_kbps_1080_30",
    "share_kbps_1080_60", "share_kbps_1440_30", "share_kbps_1440_60", "share_kbps_2160_30", "share_kbps_2160_60",
    "share_kbps_custom", "share_link_page", "auto_marks", "auto_marks_cs2_on", "auto_marks_cs2", "auto_marks_dota2_on",
    "auto_marks_dota2", "auto_marks_lol_on", "auto_marks_lol", "auto_marks_minecraft_on", "auto_marks_minecraft",
    "auto_marks_poe_on", "auto_marks_poe", "auto_marks_poe2_on", "auto_marks_poe2", "auto_marks_tf2_on",
    "auto_marks_tf2", "auto_marks_f1_25_on", "auto_marks_f1_25", "auto_marks_iracing_on", "auto_marks_iracing",
    "auto_marks_acc_on", "auto_marks_acc", "auto_marks_fortnite_on", "auto_marks_fortnite", "auto_marks_siege_on",
    "auto_marks_siege", "auto_marks_rocket_league_on", "auto_marks_rocket_league", "auto_marks_hearthstone_on",
    "auto_marks_hearthstone", "auto_marks_war_thunder_on", "auto_marks_war_thunder", "auto_marks_tarkov_on",
    "auto_marks_tarkov", "auto_marks_rust_on", "auto_marks_rust", "auto_marks_star_citizen_on",
    "auto_marks_star_citizen", "war_thunder_name", "rust_binds", "ach_marks", "ach_rarer", "share_link_hours",
    "share_height", "embed_style", "render_edits", "save_height", "clock_24h", "timeline_live",
    "timeline_rows_by_time", "timeline_rows_in_view", "timeline_colours", "timeline_colour_brightness",
    "timeline_colour_vividness", "timeline_colour_darkest", "timeline_colour_blend", "popup_monitor", "popup_corner",
    "popup_monitor_game", "popup_corner_game", "toast_clip", "custom_sounds", "sound_volume", "sound_clip_saved",
    "sound_clip_saved_volume", "sound_share_ready", "sound_share_ready_volume", "sound_marker", "sound_marker_volume",
    "sound_recording_on", "sound_recording_on_volume", "sound_recording_off", "sound_recording_off_volume",
    "sound_session_saved", "sound_session_saved_volume", "sound_failed", "sound_failed_volume", "voice_mono",
    "cam_on",
    "cam_device", "mic_raw", "clip_mix", "clip_mix_mic", "clip_tracks", "primary_mic", "timeline_mic", "dev_log",
    "accent", "card_width", "games_collapsed", "row_colours", "unsaved_collapsed", "side_folders", "timeline_lane",
    "timeline_top", "timeline_names", "timeline_simple", "play_volume", "play_muted", "input_busy",
    "busy_step_ms", "timeline_show", "front_window", "plugins_off", "auto_marks_open", "editor_top", "editor_side",
    "editor_lane", "editor_zoom_view", "hotkeys", "hotkey"};

// Settings whose value is a key or names the player's Cloudflare account or bucket: never in a code or a help
// snapshot (setup_secret also takes any key, token, secret or password by its name).
static const char *const SETUP_SECRET[] = {"sgdb_key", "r2_account", "r2_access_key", "r2_bucket", "r2_public_url"};

// Settings whose value names the player or a device (a headset can carry a name): sent as <set> when not empty.
static const char *const SETUP_NAMES[] = {"link_uploaders", "war_thunder_name", "encoder_args", "cam_device",
                                          "primary_mic", "timeline_mic", "mic_device"};

// "0.4.0", "0.4.0d" for a dev build: what report IDs start with.
static void setup_code_version(char *out, i32 cap)
{
    snprintf(out, cap, "%s%s", REKODR_VERSION, UPDATE_RELEASE_BUILD ? "" : "d");
}

// ---------------------------------------------------------------------------------------------------------------
// Raw deflate (RFC 1951): one block with the fixed codes, matches found through hash chains.

struct BitOut {
    u8 *p;
    i32 cap, n;
    u32 acc;
    i32 bits;
    bool full;
};
static void bits_put(BitOut *o, u32 v, i32 n)
{
    o->acc |= v << o->bits;
    o->bits += n;
    while (o->bits >= 8) {
        if (o->n < o->cap) o->p[o->n++] = (u8)o->acc;
        else o->full = true;
        o->acc >>= 8;
        o->bits -= 8;
    }
}
// A Huffman code, first bit first
static void bits_code(BitOut *o, u32 code, i32 n)
{
    u32 r = 0;
    for (i32 i = 0; i < n; i++) r |= ((code >> i) & 1) << (n - 1 - i);
    bits_put(o, r, n);
}
static void deflate_lit(BitOut *o, i32 v)
{
    if (v < 144) bits_code(o, 0x30 + v, 8);
    else if (v < 256) bits_code(o, 0x190 + v - 144, 9);
    else if (v < 280) bits_code(o, v - 256, 7);
    else bits_code(o, 0xc0 + v - 280, 8);
}
static const u16 DEFLATE_LEN_BASE[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59,
                                         67, 83, 99, 115, 131, 163, 195, 227, 258};
static const u8 DEFLATE_LEN_EXTRA[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5,
                                         5, 5, 5, 0};
static const u16 DEFLATE_DIST_BASE[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513,
                                          769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const u8 DEFLATE_DIST_EXTRA[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10,
                                          11, 11, 12, 12, 13, 13};

// in (n bytes) deflated into out; its length, 0 if it doesn't fit. Any thread may call it.
static i32 setup_deflate(const u8 *in, i32 n, u8 *out, i32 cap)
{
    enum { HASH = 1 << 12, WINDOW = 32768, CHAIN = 128 };
    i32 *head = (i32 *)malloc(sizeof(i32) * (HASH + (size_t)(n ? n : 1)));
    if (!head) return 0;
    i32 *prev = head + HASH;
    for (i32 i = 0; i < HASH; i++) head[i] = -1;
    BitOut o = {out, cap};
    bits_put(&o, 1, 1); // the last block
    bits_put(&o, 1, 2); // fixed codes
    auto hash = [&](i32 i) { return (u32)(in[i] * 2654435761u ^ in[i + 1] * 40503u ^ in[i + 2]) & (HASH - 1); };
    auto insert = [&](i32 i) {
        if (i + 2 >= n) return;
        u32 h = hash(i);
        prev[i] = head[h];
        head[h] = i;
    };
    for (i32 i = 0; i < n;) {
        i32 best = 0, dist = 0;
        if (i + 2 < n) {
            i32 c = head[hash(i)];
            for (i32 tries = 0; c >= 0 && i - c <= WINDOW && tries < CHAIN; tries++, c = prev[c]) {
                i32 l = 0;
                while (l < 258 && i + l < n && in[c + l] == in[i + l]) l++;
                if (l > best) best = l, dist = i - c;
            }
        }
        if (best >= 3) {
            i32 li = 28;
            while (DEFLATE_LEN_BASE[li] > best) li--;
            deflate_lit(&o, 257 + li);
            bits_put(&o, (u32)(best - DEFLATE_LEN_BASE[li]), DEFLATE_LEN_EXTRA[li]);
            i32 di = 29;
            while (DEFLATE_DIST_BASE[di] > dist) di--;
            bits_code(&o, (u32)di, 5);
            bits_put(&o, (u32)(dist - DEFLATE_DIST_BASE[di]), DEFLATE_DIST_EXTRA[di]);
            for (i32 k = 0; k < best; k++) insert(i + k);
            i += best;
        } else {
            deflate_lit(&o, in[i]);
            insert(i);
            i++;
        }
    }
    deflate_lit(&o, 256);
    if (o.bits) bits_put(&o, 0, 8 - o.bits);
    free(head);
    return o.full ? 0 : o.n;
}

// ---------------------------------------------------------------------------------------------------------------
// The settings as text

// The settings as settings.txt has them, malloc'd (0 if it couldn't be written).
static char *config_text(const Config &c)
{
    wchar_t dir[MAX_PATH], name[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    swprintf(name, MAX_PATH, L"%lsrekodr-settings-%lu-%llu.txt", dir, GetCurrentProcessId(), GetTickCount64());
    FILE *f = _wfopen(name, L"w+bD"); // deleted on close
    if (!f) return 0;
    config_write(c, f);
    long len = ftell(f);
    char *text = len >= 0 ? (char *)malloc((size_t)len + 1) : 0;
    rewind(f);
    if (text) text[fread(text, 1, (size_t)len, f)] = 0;
    fclose(f);
    return text;
}

// A setting's value in a settings text: all its lines' values joined by \n. False if the text has none.
static bool setup_value_of(const char *text, const char *key, char *out, i32 cap)
{
    i32 kl = (i32)strlen(key), w = 0;
    bool found = false;
    out[0] = 0;
    for (const char *s = text; *s;) {
        const char *e = strchr(s, '\n');
        i32 len = e ? (i32)(e - s) : (i32)strlen(s);
        if (len > kl + 2 && !strncmp(s, key, kl) && s[kl] == ' ' && s[kl + 1] == '=') {
            const char *v = s + kl + 2;
            if (*v == ' ') v++;
            i32 vl = (i32)(s + len - v);
            while (vl && (v[vl - 1] == '\r' || v[vl - 1] == ' ')) vl--;
            if (found && w < cap - 1) out[w++] = '\n';
            for (i32 i = 0; i < vl && w < cap - 1; i++) out[w++] = v[i];
            found = true;
        }
        s = e ? e + 1 : s + len;
    }
    out[w] = 0;
    return found;
}

// A setting left out of codes and shared logs: SETUP_SECRET's, and any whose name ends in _key or _account or
// has token, secret or password in it.
static bool setup_secret(const char *key)
{
    for (const char *k : SETUP_SECRET)
        if (!strcmp(k, key)) return true;
    size_t n = strlen(key);
    auto ends = [&](const char *e) { return n >= strlen(e) && !strcmp(key + n - strlen(e), e); };
    return ends("_key") || ends("_account") || strstr(key, "token") || strstr(key, "secret") || strstr(key, "password");
}

static bool setup_name(const char *key)
{
    for (const char *k : SETUP_NAMES)
        if (!strcmp(k, key)) return true;
    return false;
}

// A value as the code carries it (never a secret one's: setup_secret): <set> for a name, else scrubbed line by
// line; ASCII only.
static void setup_value(const char *key, const char *raw, const ScrubKnown &k, char *out, i32 cap)
{
    if (setup_name(key)) {
        snprintf(out, cap, "%s", raw[0] ? "<set>" : "");
        return;
    }
    static char line[2200], clean[2400];
    i32 w = 0;
    out[0] = 0;
    for (const char *s = raw; *s;) {
        i32 len = (i32)strcspn(s, "\n");
        if (len > (i32)sizeof line - 1) len = sizeof line - 1;
        memcpy(line, s, len);
        line[len] = 0;
        scrub_text(line, k, clean, sizeof clean);
        w += snprintf(out + w, cap > w ? cap - w : 0, "%s%s", w ? "\n" : "", clean);
        if (w >= cap) w = cap - 1;
        s += len + (s[len] == '\n');
    }
    for (char *p = out; *p; p++)
        if ((u8)*p >= 0x80) *p = '?';
}

static void varint_put(BitOut *o, u32 v)
{
    for (; v >= 0x80; v >>= 7) bits_put(o, (v & 0x7f) | 0x80, 8);
    bits_put(o, v, 8);
}
static bool setup_known_key(const char *key)
{
    for (const char *k : SETUP_KEYS)
        if (!strcmp(k, key)) return true;
    return false;
}

// Line keys that aren't settings of their own: the apps, which have their own section.
static bool setup_not_setting(const char *key) { return !strcmp(key, "app"); }

// The code for settings c (whose defaults are d) and state lines `state` ("<name> <value>\n" each, made
// by setup_state_text), into out. Its length; 0 if it couldn't be made.
static i32 setup_code_make(const Config &c, const Config &d, const char *state, const ScrubKnown &k, char *out, i32 cap)
{
    char *text = config_text(c), *dtext = config_text(d);
    i32 bin_cap = 256 * 1024;
    u8 *bin = (u8 *)malloc(bin_cap);
    static char raw[32 * 1024], draw[32 * 1024], val[32 * 1024], line[4096];
    if (!text || !dtext || !bin) {
        free(text);
        free(dtext);
        free(bin);
        return 0;
    }
    BitOut o = {bin, bin_cap};
    bits_put(&o, SETUP_SCHEMA, 8);
    for (i32 i = 0; i < (i32)COUNT(SETUP_KEYS); i++) {
        if (setup_secret(SETUP_KEYS[i])) continue;
        bool has = setup_value_of(text, SETUP_KEYS[i], raw, sizeof raw);
        bool dhas = setup_value_of(dtext, SETUP_KEYS[i], draw, sizeof draw);
        if (!has || (dhas && !strcmp(raw, draw))) continue; // one not written isn't in use (setup_page once done)
        setup_value(SETUP_KEYS[i], raw, k, val, sizeof val);
        i32 vl = (i32)strlen(val);
        varint_put(&o, (u32)i + 1);
        varint_put(&o, (u32)vl);
        for (i32 q = 0; q < vl; q++) bits_put(&o, (u8)val[q], 8);
    }
    varint_put(&o, 0);
    auto put_text = [&](const char *s) {
        for (; *s; s++) bits_put(&o, (u8)*s, 8);
    };
    // The settings the table doesn't list, by name, each once
    static char seen[64][80];
    i32 seen_n = 0;
    for (const char *s = text; *s;) {
        const char *e = strchr(s, '\n');
        i32 len = e ? (i32)(e - s) : (i32)strlen(s);
        const char *eq = (const char *)memchr(s, '=', len);
        if (s[0] != '#' && eq && eq > s + 1 && eq[-1] == ' ') {
            char key[80];
            i32 kl = (i32)(eq - 1 - s);
            if (kl < (i32)sizeof key) {
                memcpy(key, s, kl);
                key[kl] = 0;
                bool word = strspn(key, "abcdefghijklmnopqrstuvwxyz0123456789_") == (size_t)kl;
                if (!setup_known_key(key) && !setup_not_setting(key) && !setup_secret(key) && word) {
                    setup_value_of(text, key, raw, sizeof raw);
                    bool dhas = setup_value_of(dtext, key, draw, sizeof draw);
                    bool first = true;
                    for (i32 q = 0; q < seen_n; q++) first &= strcmp(seen[q], key) != 0;
                    if (first && seen_n < (i32)COUNT(seen)) strcpy_s(seen[seen_n++], key);
                    if (first && (!dhas || strcmp(raw, draw))) {
                        setup_value(key, raw, k, val, sizeof val);
                        for (char *p = val; *p; p++)
                            if (*p == '\n') *p = '\x1f';
                        snprintf(line, sizeof line, "x %s = %s\n", key, val);
                        put_text(line);
                    }
                }
            }
        }
        s = e ? e + 1 : s + len;
    }
    // The apps with settings of their own, and the games
    i32 apps = 0;
    for (i32 i = 0; i < c.app_count; i++) {
        const AppInfo &a = c.apps[i];
        apps++;
        bool own = a.rec.bitrate_mbps > 0 || a.rec.fps || a.rec.height || a.rec.preset.s[0] ||
                   a.rec.rate_control.s[0] || a.rec.cq || a.rec.window || a.toast_clip != TOAST_CLIP_DEFAULT || a.mic ||
                   a.save_h ||
                   a.session_mode != SESSION_ASK;
        if (!own && a.category != CAT_GAME) continue;
        char exe[160];
        scrub_text(a.exe.s, k, exe, sizeof exe);
        snprintf(line, sizeof line, "a %s|%s|%s|%g|%d|%s|%d|%s|%d|%d|%s|%d|%d\n", exe, category_name(a.category),
                 session_mode_name(a.session_mode), a.rec.bitrate_mbps, a.rec.fps, a.rec.rate_control.s, a.rec.cq,
                 a.rec.preset.s, a.rec.height, a.rec.window, toast_clip_name(a.toast_clip), a.mic, a.save_h);
        for (char *p = line; *p; p++)
            if ((u8)*p >= 0x80) *p = '?';
        put_text(line);
    }
    snprintf(line, sizeof line, "n %d\n", apps);
    put_text(line);
    for (const char *s = state; *s;) { // the state, scrubbed
        i32 len = (i32)strcspn(s, "\n");
        char in[1024], clean[1200];
        snprintf(in, sizeof in, "%.*s", len, s);
        scrub_text(in, k, clean, sizeof clean);
        for (char *p = clean; *p; p++)
            if ((u8)*p >= 0x80) *p = '?';
        snprintf(line, sizeof line, "s %s\n", clean);
        if (clean[0]) put_text(line);
        s += len + (s[len] == '\n');
    }
    free(text);
    free(dtext);
    i32 n = o.full ? 0 : o.n;
    i32 zcap = n + n / 8 + 64;
    u8 *z = n ? (u8 *)malloc(zcap) : 0;
    i32 zn = z ? setup_deflate(bin, n, z, zcap) : 0;
    free(bin);
    char version[24];
    setup_code_version(version, sizeof version);
    i32 len = 0;
    if (zn && (i64)strlen(version) + 1 + 4 * ((zn + 2) / 3) + 1 <= cap) {
        len = snprintf(out, cap, "%s-", version);
        base64(z, zn, out + len, true);
        len += (i32)strlen(out + len);
    }
    free(z);
    return len;
}

// The state a setup code carries, as "<name> <value>" lines: each GPU with its driver and what it encodes (g_sysinfo,
// looked at first), the encoder, each monitor and the one recorded, the buffer, recording, Cloudflare and Windows.
static void setup_state_text(const Config &c, char *out, i32 cap)
{
    i32 w = 0;
    auto add = [&](const char *fmt, ...) {
        if (w >= cap - 1) return;
        va_list a;
        va_start(a, fmt);
        i32 n = vsnprintf(out + w, cap - w, fmt, a);
        va_end(a);
        w += n < 0 ? 0 : n >= cap - w ? cap - w - 1 : n;
    };
    for (const char *s = g_sysinfo.gpus; *s;) {
        i32 len = (i32)strcspn(s, "\n");
        const char *t = s;
        while (*t == ' ' && t < s + len) t++;
        add("gpu %.*s\n", (i32)(s + len - t), t);
        s += len + (s[len] == '\n');
    }
    const Recorder &r = g_app.recorder;
    char works[256] = "not tested yet";
    if (r.encoders_known) detect_summary(r.encoders_ok, works, sizeof works);
    add("encoders %s\n", works);
    add("encoder %s%s\n", r.recording ? r.encoder_used.s : "(not recording)",
        r.cpu_fallback.s[0] ? ", the CPU's after the GPU's failed" : "");
    if (r.recording) add("capture %s\n", r.wgc ? "Graphics Capture" : "Desktop Duplication");
    for (i32 i = 0; i < 8; i++) {
        i32 mw, mh, hz;
        u64 hmon;
        if (!monitor_mode(i, &mw, &mh, &hz, &hmon)) break;
        add("monitor %d %dx%d %d Hz%s\n", i, mw, mh, hz, i == c.output_idx ? ", recorded" : "");
    }
    i64 now = now_us();
    add("buffer %.0f min kept, %.1f GB, %.0f GB free\n", r.oldest_us ? (now - r.oldest_us) / 60e6 : 0.0,
        r.buffer_bytes / 1e9, r.free_bytes >= 0 ? r.free_bytes / 1e9 : -1.0);
    add("recording %s%s%s\n", r.paused ? "paused" : r.recording ? "on" : "off", r.last_error.s[0] ? ", " : "",
        r.last_error.s);
    add("cloudflare %s\n", r2_set_up() ? "set up" : "not set up");
    typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW *);
    OSVERSIONINFOW os = {sizeof os};
    RtlGetVersionFn get = (RtlGetVersionFn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    if (get) get(&os);
    add("windows %lu\n", os.dwBuildNumber);
}

// The player's names the code must not carry: the Windows user name, the account and the bucket's names.
static void setup_known(const Config &c, ScrubKnown *k)
{
    memset(k, 0, sizeof *k);
    scrub_known_user(k);
    snprintf(k->account, sizeof k->account, "%s", c.r2_account);
    if (strcmp(c.r2_bucket, "rekodr")) scrub_known_add(k, c.r2_bucket); // Rekodr's own name isn't the player's
    scrub_known_add(k, c.r2_access_key);
    if (c.r2_public_url[0]) scrub_known_url(k, c.r2_public_url);
    scrub_known_add(k, c.wt_name);
}

// The code for this PC's setup now, into out: its length, 0 if it couldn't be made. The GPUs are in it once
// sysinfo_start's look is done.
static i32 setup_code_now(char *out, i32 cap)
{
    static Config d;
    config_defaults(&d, g_app.paths);
    static ScrubKnown k;
    setup_known(g_app.config, &k);
    static char state[4096];
    setup_state_text(g_app.config, state, sizeof state);
    return setup_code_make(g_app.config, d, state, k, out, cap);
}

// Copies text: onto the clipboard, or in a test copy (which never touches it) into <config_dir>\<test_file>
static bool text_copy(const char *text, const wchar_t *test_file)
{
    if (!is_test_copy()) {
        ImGui::SetClipboardText(text);
        return true;
    }
    SHCreateDirectoryExW(0, g_app.paths.config_dir.s, 0);
    Path p = path_join(g_app.paths.config_dir, test_file);
    FILE *f = _wfopen(p.s, L"wb");
    if (!f) {
        log_line("copy: couldn't write %ls (%d)", p.s, errno);
        return false;
    }
    bool ok = fputs(text, f) >= 0;
    return fclose(f) == 0 && ok;
}

// Where a test copy puts a setup code the real Rekodr would copy
static Path setup_code_file() { return path_join(g_app.paths.config_dir, L"setup-code.txt"); }
static bool setup_code_copy(const char *code) { return text_copy(code, L"setup-code.txt"); }
