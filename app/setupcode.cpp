// Setup codes (Options > General, Setup code): the player's setup as one line of text to paste in Discord, made on
// the PC and sent nowhere. "<version>-<payload>": the version as report IDs start (setup_code_version), the payload
// base64url (no padding) of raw deflate (setup_deflate) of:
//   u8 SETUP_SCHEMA
//   each setting that differs from the default, in SETUP_KEYS' order: varint(its index + 1), varint(length), its
//   value as settings.txt has it (a setting on several lines: their values joined by \n); then varint 0
//   text lines: "x <key> = <value>" a setting SETUP_KEYS doesn't list (a plugin's), "a <exe>|<category>|<session
//   mode>|<bitrate>|<fps>|<rate control>|<cq>|<preset>|<height>|<window>|<clip saved>|<mic>|<save height>" a known
//   game or an app with settings of its own, "n <count>" how many apps are known, "s <name> <value>" the state
// Every value goes through scrub_text; the keys, names and accounts SETUP_SECRET lists only say <set>. ASCII only.
// tools/codeview.py reads one too, with SETUP_KEYS from this file.
//
// A dev build reads one back (setup_code_read): each setting with its default, marked when it is out of range or
// conflicts with another, the apps and the state; and writes its settings into a new test copy (setup_code_load).

static const u8 SETUP_SCHEMA = 1;
static const i32 SETUP_CODE_FITS = 2000; // one Discord message

// The settings in the order the payload numbers them: config_write's, one entry per key. Kept in step with
// config_write by test_setup_code.
static const char *const SETUP_KEYS[] = {
    "save_dir", "buffer_dir", "play_dir", "backup_on", "backup_dir", "backup_sessions", "clip_names", "session_names",
    "buffer_by_size", "buffer_size_own", "buffer_hours", "buffer_gb", "min_free_gb", "watch", "discord_dir",
    "record_mode", "output_idx", "fps", "height", "codec", "encoder", "bitrate_mbps", "desktop_bitrate_mbps",
    "draw_mouse", "scrub_copy", "scrub_cache_mb", "capture", "window_capture", "preset", "rate_control", "cq",
    "peak_factor", "spatial_aq", "encoder_args", "resolve", "open_with_vegas", "open_with_capcut", "open_with_added",
    "open_with_xml", "mic", "session_gap_min", "session_min_length_min", "share_keep_days", "wave_keep_days",
    "wave_ms", "folder_warn_gb", "game_lookup", "steam_type_check", "raw_warned", "raw_upload", "raw_share",
    "timeline_pin", "send_stats", "send_crashes",
    "worker_reports", "clip_updates", "test_record", "dev_scrub_copies", "dev_scrub_light", "dev_xmp_markers",
    "auto_update", "tooltips",
    "start_with_windows", "seen_version", "flat_look", "setup_done", "setup_page", "sgdb_key", "art_service",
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
    "popup_monitor", "popup_corner", "popup_monitor_game", "popup_corner_game", "toast_clip", "sound_clip_saved",
    "sound_share_ready", "sound_marker", "sound_recording_on", "sound_recording_off", "sound_session_saved",
    "sound_failed", "voice_mono", "cam_on",
    "cam_device", "mic_raw", "clip_mix", "clip_mix_mic", "clip_tracks", "primary_mic", "timeline_mic", "dev_log",
    "accent", "card_width", "games_collapsed", "row_colours", "unsaved_collapsed", "side_folders", "timeline_lane",
    "timeline_top", "timeline_names", "timeline_simple", "play_volume", "play_muted", "input_busy",
    "busy_step_ms", "timeline_show", "front_window", "plugins_off", "auto_marks_open", "editor_top", "editor_side",
    "editor_lane", "editor_zoom_view", "hotkeys", "hotkey"};

// Settings whose value names the player, an account, a key or a device (a headset can carry a name): sent as
// <set> when not empty.
static const char *const SETUP_SECRET[] = {"sgdb_key", "r2_account", "r2_access_key", "r2_bucket", "r2_public_url",
                                           "link_uploaders", "war_thunder_name", "encoder_args",
                                           "cam_device", "primary_mic", "timeline_mic", "mic_device"};

// What Options lets the player pick for the number settings; the decoder marks a value outside it.
static const struct SetupRange { const char *key; f64 lo, hi; } SETUP_RANGES[] = {
    {"fps", 1, 240}, {"buffer_hours", 0.1, 24 * 14}, {"buffer_gb", 1, 100000}, {"bitrate_mbps", 1, 300},
    {"desktop_bitrate_mbps", 1, 300}, {"cq", 0, 51}, {"peak_factor", 1, 4}, {"min_free_gb", 0, 100000},
    {"session_gap_min", 0.5, 600}, {"session_min_length_min", 0, 1440}, {"folder_warn_gb", 0, 100000},
    {"share_keep_days", 0.1, 365}, {"wave_keep_days", 0, 3650}, {"share_min_quality", 50, 100}};

// "0.4.0", "0.4.0d" for a dev build: what report IDs start with.
static void setup_code_version(char *out, i32 cap)
{
    snprintf(out, cap, "%s%s", REKODR_VERSION, UPDATE_RELEASE_BUILD ? "" : "d");
}

// ---------------------------------------------------------------------------------------------------------------
// Raw deflate (RFC 1951): one block with the fixed codes, matches found through hash chains; and the reading of
// such a block, or a stored one. Enough for a code this file made.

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

// in (n bytes, at most 1 MB) deflated into out; its length, 0 if it doesn't fit.
static i32 setup_deflate(const u8 *in, i32 n, u8 *out, i32 cap)
{
    enum { HASH = 1 << 12, WINDOW = 32768, CHAIN = 128 };
    static i32 head[HASH];
    i32 *prev = (i32 *)malloc(sizeof(i32) * (size_t)(n ? n : 1));
    if (!prev) return 0;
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
    free(prev);
    return o.full ? 0 : o.n;
}

struct BitIn {
    const u8 *p;
    i32 n, at; // at: bits read
    bool bad;
};
static u32 bits_get(BitIn *b, i32 n)
{
    u32 v = 0;
    for (i32 i = 0; i < n; i++) {
        if (b->at >> 3 >= b->n) {
            b->bad = true;
            return 0;
        }
        v |= (u32)((b->p[b->at >> 3] >> (b->at & 7)) & 1) << i;
        b->at++;
    }
    return v;
}
// A fixed code's symbol, read first bit first
static i32 inflate_sym(BitIn *b)
{
    u32 c = 0;
    for (i32 i = 0; i < 7; i++) c = c << 1 | bits_get(b, 1);
    if (c <= 23) return 256 + (i32)c;
    c = c << 1 | bits_get(b, 1);
    if (c >= 0x30 && c <= 0xbf) return (i32)c - 0x30;
    if (c >= 0xc0 && c <= 0xc7) return 280 + (i32)c - 0xc0;
    c = c << 1 | bits_get(b, 1);
    return c >= 0x190 && c <= 0x1ff ? 144 + (i32)c - 0x190 : -1;
}
// A deflate stream of fixed or stored blocks into out; its length, -1 if it isn't one or doesn't fit.
static i32 setup_inflate(const u8 *in, i32 n, u8 *out, i32 cap)
{
    BitIn b = {in, n};
    i32 k = 0;
    for (bool last = false; !last;) {
        last = bits_get(&b, 1);
        u32 type = bits_get(&b, 2);
        if (b.bad) return -1;
        if (type == 0) {
            b.at = (b.at + 7) & ~7;
            u32 len = bits_get(&b, 16), nlen = bits_get(&b, 16);
            if (b.bad || (len ^ 0xffff) != nlen || k + (i32)len > cap || (b.at >> 3) + (i32)len > n) return -1;
            memcpy(out + k, in + (b.at >> 3), len);
            k += (i32)len;
            b.at += (i32)len * 8;
            continue;
        }
        if (type != 1) return -1;
        for (;;) {
            i32 s = inflate_sym(&b);
            if (s < 0 || b.bad) return -1;
            if (s < 256) {
                if (k >= cap) return -1;
                out[k++] = (u8)s;
                continue;
            }
            if (s == 256) break;
            s -= 257;
            if (s > 28) return -1;
            i32 len = DEFLATE_LEN_BASE[s] + (i32)bits_get(&b, DEFLATE_LEN_EXTRA[s]);
            u32 dc = 0;
            for (i32 i = 0; i < 5; i++) dc = dc << 1 | bits_get(&b, 1);
            if (dc > 29) return -1;
            i32 dist = DEFLATE_DIST_BASE[dc] + (i32)bits_get(&b, DEFLATE_DIST_EXTRA[dc]);
            if (b.bad || dist > k || k + len > cap) return -1;
            for (i32 i = 0; i < len; i++, k++) out[k] = out[k - dist];
        }
    }
    return k;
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

static bool setup_secret(const char *key)
{
    for (const char *k : SETUP_SECRET)
        if (!strcmp(k, key)) return true;
    return false;
}

// A value as the code carries it: <set> for a secret one, else scrubbed line by line; ASCII only.
static void setup_value(const char *key, const char *raw, const ScrubKnown &k, char *out, i32 cap)
{
    if (setup_secret(key)) {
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
static u32 varint_get(const u8 *b, i32 n, i32 *at, bool *bad)
{
    u32 v = 0;
    for (i32 shift = 0; shift < 35; shift += 7) {
        if (*at >= n) {
            *bad = true;
            return 0;
        }
        u8 c = b[(*at)++];
        v |= (u32)(c & 0x7f) << shift;
        if (!(c & 0x80)) return v;
    }
    *bad = true;
    return 0;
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
                if (!setup_known_key(key) && !setup_not_setting(key) && word) {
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

// ---------------------------------------------------------------------------------------------------------------
// Reading a code (dev builds)

struct SetupCode {
    char version[24];
    i32  schema;
    i32  count;           // settings in it
    i32  index[256];      // each one's place in SETUP_KEYS
    char *value[256];     // and its value, in `text`
    char *lines;          // the text section
    u8   buf[256 * 1024];
};

static i32 b64url_value(char c)
{
    if (c == '-') return 62;
    if (c == '_') return 63;
    i32 v = base64_value(c);
    return v < 62 ? v : -1;
}

// A pasted code into sc (big: keep it static). False if it isn't one.
static bool setup_code_parse(const char *code, SetupCode *sc)
{
    memset(sc, 0, offsetof(SetupCode, buf));
    while (*code == ' ' || *code == '`' || *code == '\r' || *code == '\n') code++;
    const char *dash = strchr(code, '-');
    if (!dash || dash - code >= (i32)sizeof sc->version) return false;
    snprintf(sc->version, sizeof sc->version, "%.*s", (i32)(dash - code), code);
    static u8 z[96 * 1024];
    i32 zn = 0;
    u32 acc = 0;
    i32 bits = 0;
    for (const char *s = dash + 1; *s && *s != ' ' && *s != '`' && *s != '\r' && *s != '\n'; s++) {
        i32 v = b64url_value(*s);
        if (v < 0 || zn >= (i32)sizeof z) return false;
        acc = acc << 6 | (u32)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            z[zn++] = (u8)(acc >> bits);
        }
    }
    i32 n = setup_inflate(z, zn, sc->buf, sizeof sc->buf - 1);
    if (n < 2) return false;
    sc->buf[n] = 0;
    sc->schema = sc->buf[0];
    if (sc->schema != SETUP_SCHEMA) return false;
    i32 at = 1;
    bool bad = false;
    static char values[256 * 1024];
    i32 vw = 0;
    for (;;) {
        u32 idx = varint_get(sc->buf, n, &at, &bad);
        if (bad) return false;
        if (!idx) break;
        u32 len = varint_get(sc->buf, n, &at, &bad);
        if (bad || idx > COUNT(SETUP_KEYS) || at + (i32)len > n || sc->count >= (i32)COUNT(sc->index) ||
            vw + (i32)len + 1 > (i32)sizeof values)
            return false;
        sc->index[sc->count] = (i32)idx - 1;
        sc->value[sc->count++] = values + vw;
        memcpy(values + vw, sc->buf + at, len);
        values[vw + len] = 0;
        vw += (i32)len + 1;
        at += (i32)len;
    }
    sc->lines = (char *)sc->buf + at;
    return true;
}

// What a value reads as in this version: set into a copy of the defaults and written back. "" if it couldn't be
// read back.
static void setup_read_back(const Config &d, const char *key, const char *value, char *out, i32 cap)
{
    static Config t;
    t = d;
    static char v[32 * 1024], line[32 * 1024];
    out[0] = 0;
    for (const char *s = value; *s;) {
        i32 len = (i32)strcspn(s, "\n");
        snprintf(v, sizeof v, "%.*s", len, s);
        config_set(&t, key, v);
        s += len + (s[len] == '\n');
    }
    char *text = config_text(t);
    if (text && setup_value_of(text, key, line, sizeof line)) snprintf(out, cap, "%s", line);
    free(text);
}

// A state line's value ("s <name> <value>"); "" if there is none.
static const char *setup_state(const SetupCode &sc, const char *name, char *out, i32 cap)
{
    out[0] = 0;
    i32 nl = (i32)strlen(name);
    for (const char *s = sc.lines; *s;) {
        i32 len = (i32)strcspn(s, "\n");
        if (s[0] == 's' && s[1] == ' ' && !strncmp(s + 2, name, nl) && s[2 + nl] == ' ')
            snprintf(out, cap, "%.*s", len - 3 - nl, s + 3 + nl);
        s += len + (s[len] == '\n');
    }
    return out;
}

// A read code as lines for the decoder: each starts with a flag, ' ' plain or '!' out of range or in conflict, then
// the text. Version, settings with their defaults, the other settings, the apps, the state. False if it isn't a code.
static bool setup_code_read(const char *code, const Config &d, char *out, i32 cap)
{
    static SetupCode sc;
    if (!setup_code_parse(code, &sc)) return false;
    char *dtext = config_text(d);
    if (!dtext) return false;
    i32 w = 0;
    auto add = [&](char flag, const char *fmt, ...) {
        if (w >= cap - 2) return;
        out[w++] = flag;
        va_list a;
        va_start(a, fmt);
        i32 n = vsnprintf(out + w, cap - w - 1, fmt, a);
        va_end(a);
        w += n < 0 ? 0 : n >= cap - w - 1 ? cap - w - 2 : n;
        out[w++] = '\n';
        out[w] = 0;
    };
    char here[24];
    setup_code_version(here, sizeof here);
    bool other = strcmp(here, sc.version) != 0;
    add(other ? '!' : ' ', "Version %s%s%s", sc.version, other ? ", read with " : "", other ? here : "");
    add(' ', "Settings not at their default: %d", sc.count);
    static char def[32 * 1024], back[32 * 1024], shown[32 * 1024];
    auto one_line = [](const char *v, char *o, i32 c) {
        snprintf(o, c, "%s", v);
        for (char *p = o; *p; p++)
            if (*p == '\n' || *p == '\x1f') *p = '|';
    };
    bool stats = false, lookup = true;
    char encoder[64] = "";
    for (i32 i = 0; i < sc.count; i++) {
        const char *key = SETUP_KEYS[sc.index[i]], *v = sc.value[i];
        setup_value_of(dtext, key, def, sizeof def);
        bool marked = strchr(v, '<') != 0;
        bool off = false;
        if (!marked) {
            setup_read_back(d, key, v, back, sizeof back);
            off = strcmp(back, v) != 0;
        }
        one_line(v, shown, sizeof shown);
        char dshown[256];
        one_line(def, dshown, sizeof dshown);
        const SetupRange *range = 0;
        for (const SetupRange &r : SETUP_RANGES)
            if (!strcmp(r.key, key) && (atof(v) < r.lo || atof(v) > r.hi)) range = &r;
        if (off) add('!', "%s = %s (reads as %s; default %s)", key, shown, back, dshown);
        else if (range) add('!', "%s = %s (out of range: Options allows %g to %g; default %s)", key, shown, range->lo,
                            range->hi, dshown);
        else add(' ', "%s = %s (default %s)", key, shown, dshown);
        if (!strcmp(key, "send_stats")) stats = !strcmp(v, "true");
        if (!strcmp(key, "game_lookup")) lookup = strcmp(v, "0") != 0;
        if (!strcmp(key, "encoder")) snprintf(encoder, sizeof encoder, "%s", v);
    }
    // Conflicts, each setting as the code has it or else its default
    auto in_code = [&](const char *key) {
        for (i32 i = 0; i < sc.count; i++)
            if (!strcmp(SETUP_KEYS[sc.index[i]], key)) return true;
        return false;
    };
    if (!in_code("send_stats")) stats = setup_value_of(dtext, "send_stats", def, sizeof def) && !strcmp(def, "true");
    if (!in_code("game_lookup")) lookup = !setup_value_of(dtext, "game_lookup", def, sizeof def) || strcmp(def, "0");
    if (!in_code("encoder") && setup_value_of(dtext, "encoder", def, sizeof def))
        snprintf(encoder, sizeof encoder, "%s", def);
    if (stats && !lookup) add('!', "send_stats is on but game_lookup is off: no usage stats are sent");
    char gpu[1024];
    setup_state(sc, "gpu", gpu, sizeof gpu);
    static const struct { const char *enc, *vendor; } fams[] = {{"nvenc", "NVIDIA"}, {"amf", "AMD"}, {"qsv", "Intel"}};
    for (auto &f : fams)
        if (strstr(encoder, f.enc) && gpu[0] && !strstr(gpu, f.vendor))
            add('!', "encoder %s needs an %s GPU, and none is listed", encoder, f.vendor);
    free(dtext);
    // The rest of the text section
    for (const char *s = sc.lines; *s;) {
        i32 len = (i32)strcspn(s, "\n");
        snprintf(shown, sizeof shown, "%.*s", len, s);
        for (char *p = shown; *p; p++)
            if (*p == '\x1f') *p = '|';
        if (shown[0] == 'x') add(' ', "other: %s", shown + 2);
        else if (shown[0] == 'a') add(' ', "app: %s", shown + 2);
        else if (shown[0] == 'n') add(' ', "apps known: %s", shown + 2);
        else if (shown[0] == 's') add(' ', "%s", shown + 2);
        s += len + (s[len] == '\n');
    }
    return true;
}

// A code's settings as a test copy's settings.txt, into out: its values that carry no mark (<user>, <set> and the
// like) but the folders, and its apps; the service, stats, crash reports, Share raw file, the mic, the webcam, sounds,
// updates, backup and Start with Windows off, and the setup done. False if it isn't a code or doesn't fit.
static bool setup_code_settings(const char *code, char *out, i32 cap)
{
    static SetupCode sc;
    if (!setup_code_parse(code, &sc)) return false;
    i32 w = snprintf(out, cap, "# from a setup code (%s)\n", sc.version);
    static const char *const forced[] = {"art_service", "send_stats", "send_crashes", "worker_reports", "mic",
                                         "raw_share", "setup_done", "game_lookup", "cam_on", "auto_update",
                                         "start_with_windows", "test_record", "backup_on"};
    for (i32 i = 0; i < sc.count && w < cap; i++) {
        const char *key = SETUP_KEYS[sc.index[i]];
        // Folders stay the test copy's own, in its home: a copy never writes where the player's Rekodr does
        size_t kl = strlen(key);
        bool skip = strchr(sc.value[i], '<') != 0 || !strncmp(key, "sound_", 6) || !strcmp(key, "watch") ||
                    (kl > 4 && !strcmp(key + kl - 4, "_dir"));
        for (const char *f : forced) skip |= !strcmp(f, key);
        if (skip) continue;
        for (const char *s = sc.value[i]; *s && w < cap;) {
            i32 len = (i32)strcspn(s, "\n");
            w += snprintf(out + w, cap - w, "%s = %.*s\n", key, len, s);
            s += len + (s[len] == '\n');
        }
    }
    for (const char *s = sc.lines; *s && w < cap;) {
        i32 len = (i32)strcspn(s, "\n");
        if (s[0] == 'a' && !memchr(s, '<', len)) { // exe|category|... -> app = exe | name | category | ...
            char f[13][72] = {};
            i32 n = 0;
            for (const char *p = s + 2; p < s + len && n < 13;) {
                i32 l = (i32)strcspn(p, "|\n");
                if (p + l > s + len) l = (i32)(s + len - p);
                snprintf(f[n++], sizeof f[0], "%.*s", l, p);
                p += l + 1;
            }
            if (n == 13)
                w += snprintf(out + w, cap - w,
                              "app = %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |  | %s | %s | %s | %s\n", f[0],
                              f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12]);
        }
        s += len + (s[len] == '\n');
    }
    if (w < cap)
        w += snprintf(out + w, cap - w, "art_service =\ngame_lookup = 0\nsend_stats = false\nsend_crashes = false\n"
                                        "worker_reports = false\nmic = false\nraw_share = false\ncam_on = false\n"
                                        "auto_update = false\n"
                                        "start_with_windows = false\nbackup_on = false\nwatch = none\n"
                                        "setup_done = true\n");
    for (i32 e = 0; e < SOUND_EVENT_COUNT && w < cap; e++) // silent
        w += snprintf(out + w, cap - w, "sound_%s = off\n", SOUND_EVENTS[e].key);
    return w < cap;
}

// A new test copy with a code's settings (setup_code_settings): its home %TEMP%\rekodr-code-<time>, and this exe
// started there with REKODR_HOME and REKODR_TEST in its own environment, never this process's. The home's path into
// home; false if the code can't be read or the copy didn't start.
static bool setup_code_load(const char *code, wchar_t *home, i32 cap)
{
    static char text[64 * 1024];
    if (!setup_code_settings(code, text, sizeof text)) return false;
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    SYSTEMTIME t;
    GetLocalTime(&t);
    swprintf(home, cap, L"%srekodr-code-%02d%02d%02d", temp, t.wHour, t.wMinute, t.wSecond);
    Path dir = {};
    swprintf(dir.s, COUNT(dir.s), L"%s\\config", home);
    SHCreateDirectoryExW(0, dir.s, 0);
    FILE *f = _wfopen(path_join(dir, L"settings.txt").s, L"wb");
    if (!f) return false;
    bool ok = fputs(text, f) >= 0;
    if (fclose(f) != 0 || !ok) return false;
    // This environment without any REKODR_HOME or REKODR_TEST, then the copy's
    wchar_t *mine = GetEnvironmentStringsW();
    size_t n = 0;
    for (const wchar_t *e = mine; *e; e += wcslen(e) + 1) n += wcslen(e) + 1;
    wchar_t *env = (wchar_t *)malloc((n + 2 * MAX_PATH + 64) * sizeof(wchar_t));
    size_t w = 0;
    for (const wchar_t *e = mine; *e; e += wcslen(e) + 1) {
        if (!_wcsnicmp(e, L"REKODR_HOME=", 12) || !_wcsnicmp(e, L"REKODR_TEST=", 12)) continue;
        wcscpy(env + w, e);
        w += wcslen(e) + 1;
    }
    FreeEnvironmentStringsW(mine);
    w += swprintf(env + w, 2 * MAX_PATH, L"REKODR_HOME=%s", home) + 1;
    w += swprintf(env + w, 32, L"REKODR_TEST=1") + 1;
    env[w] = 0;
    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 4];
    GetModuleFileNameW(0, exe, MAX_PATH);
    swprintf(cmd, COUNT(cmd), L"\"%s\"", exe);
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi = {};
    ok = CreateProcessW(exe, cmd, 0, 0, FALSE, CREATE_UNICODE_ENVIRONMENT, env, 0, &si, &pi) != 0;
    free(env);
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    log_line("setup code: loaded into a test copy at %ls%s", home, ok ? "" : ", which didn't start");
    return ok;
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
