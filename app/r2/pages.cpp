// Links, included by rekodr.cpp after r2.cpp, which says how they work.

// ---------------------------------------------------------------------------------------------------------------
// Preview pages: a link can be a small page that shows the clip, so chat apps show a card with its picture and play
// it. The Worker builds the page at <address>/<id> from "rekodr/<id>/page.json"; its picture is
// "<the file's folder>/thumb.jpg": a frame a third of the way in, at most 1280 wide.

// The page's name for a share's key, its folder: "rekodr/<id>/clip.mp4" -> "rekodr/<id>".
static void r2_page_key(const char *key, char out[R2_KEY_MAX])
{
    const char *slash = strrchr(key, '/');
    i32 n = slash ? (i32)(slash - key) : (i32)strlen(key);
    snprintf(out, R2_KEY_MAX, "%.*s", n, key);
}

// The picture beside a file in the bucket: "rekodr/<id>/clip.mp4" -> "rekodr/<id>/thumb.jpg".
static void r2_thumb_key(const char *key, char out[R2_KEY_MAX])
{
    char dir[R2_KEY_MAX];
    r2_page_key(key, dir);
    snprintf(out, R2_KEY_MAX, "%s/thumb.jpg", dir);
}

// A paused share's mark beside its file: "rekodr/<id>/clip.mp4" -> "rekodr/<id>/paused". While it's there, the
// Worker answers 404 for the clip's files (clips/worker.js).
static void r2_paused_key(const char *key, char out[R2_KEY_MAX])
{
    char dir[R2_KEY_MAX];
    r2_page_key(key, dir);
    snprintf(out, R2_KEY_MAX, "%s/paused", dir);
}

// Chat apps play the video a page names only when their proxy can fetch all of it; Discord's has played 1 GB.
// A page names a social copy of the clip, beside it in the bucket, when the clip is bigger than r2_social_bytes()
// (social_copy_mb, Options' Card video size, 8 MB to SOCIAL_COPY_MAX_MB), over 1080p or 1920 wide, or over
// SOCIAL_MAX_KBPS; the page itself plays the clip.
#define SOCIAL_COPY_MAX_MB 1024.0f

static f32 social_copy_clamp(f32 mb) { return mb < 8 ? 8 : mb > SOCIAL_COPY_MAX_MB ? SOCIAL_COPY_MAX_MB : mb; }

static i64 r2_social_bytes() { return (i64)((f64)social_copy_clamp(g_app.config.social_copy_mb) * 1000 * 1000); }

// The small copy beside a file in the bucket: "rekodr/<id>/clip.mp4" -> "rekodr/<id>/social.mp4".
static void r2_social_key(const char *key, char out[R2_KEY_MAX])
{
    char dir[R2_KEY_MAX];
    r2_page_key(key, dir);
    snprintf(out, R2_KEY_MAX, "%s/social.mp4", dir);
}

// A page's data for the clip links (r2_page_data): "rekodr/<id>/clip.mp4" -> "rekodr/<id>/page.json".
static void r2_data_key(const char *key, char out[R2_KEY_MAX])
{
    char dir[R2_KEY_MAX];
    r2_page_key(key, dir);
    snprintf(out, R2_KEY_MAX, "%s/page.json", dir);
}

// What cards play for a link with a page, its copy `bytes` big, w x h at `fps`, `seconds` long: 0 the copy itself
// (within `budget`, 1080p and 1920 wide, at most SOCIAL_MAX_KBPS of video); else SOCIAL_H, a social copy of the
// whole clip when it fits `budget` at social_kbps' floor; -1 when it doesn't: the social copy is a preview of the
// clip's start (save_social_copy), or there's none and cards show the picture.
static i32 r2_social_height(f64 seconds, i32 w, i32 h, f64 fps, bool audio, i64 bytes, i64 budget)
{
    f64 s = seconds > 0.1 ? seconds : 0.1, target, least;
    f64 video_kbps = bytes * 8 / 1000.0 / s - (audio ? SHARE_AUDIO_KBPS : 0);
    if (bytes <= budget && w <= 1920 && h <= 1080 && video_kbps <= (f64)SOCIAL_MAX_KBPS) return 0;
    social_kbps(w, h, fps, &target, &least);
    return social_whole_fits(s, audio, budget, least) ? SOCIAL_H : -1;
}

// A clip's name that's only its game and when it was saved, as clips are named unless the player names them.
static bool r2_default_name(const char *title, const char *game)
{
    size_t gl = strlen(game);
    if (!title[0]) return true;
    if (!gl || _strnicmp(title, game, gl)) return false;
    for (const char *p = title + gl; *p; p++)
        if (!strchr(" 0123456789-:.()_", *p)) return false;
    return true;
}

// A clip's name as it's shown: one it was saved with as when it was saved, "27 Nov 2026 14:32" (lib_shown_name),
// one of its own as it is. "" for a saved name that can't be read, which the game stands in for.
static void r2_clip_name(const char *title, const char *game, char *out, i32 cap)
{
    out[0] = 0;
    if (!title || !title[0]) return;
    lib_shown_name(title, false, out, cap);
    if (!strcmp(out, title) && r2_default_name(title, game ? game : "")) out[0] = 0;
}

// The page's title: the clip's name, its game and how long it plays, as "27 Nov 2026 14:32 - Overwatch, 2 minutes".
// Without a name, the game alone: "Overwatch, 2 minutes".
static void r2_page_title(const char *title, const char *game, f64 seconds, char *out, i32 cap)
{
    char len[48] = "";
    i64 s = (i64)(seconds + 0.5);
    if (s <= 0) len[0] = 0;
    else if (s < 60) snprintf(len, sizeof len, "%lld second%s", s, s == 1 ? "" : "s");
    else if (s < 3570) {
        i64 m = (s + 30) / 60;
        snprintf(len, sizeof len, "%lld minute%s", m, m == 1 ? "" : "s");
    } else {
        i64 m = (s + 30) / 60, h = m / 60;
        m %= 60;
        i32 n = snprintf(len, sizeof len, "%lld hour%s", h, h == 1 ? "" : "s");
        if (m) snprintf(len + n, sizeof len - n, " %lld minute%s", m, m == 1 ? "" : "s");
    }
    size_t gl = strlen(game);
    char name[300];
    r2_clip_name(title, game, name, sizeof name);
    const char *sep = len[0] ? ", " : "";
    if (!name[0]) snprintf(out, cap, "%s%s%s", gl ? game : "Clip", sep, len);
    else if (gl) snprintf(out, cap, "%s - %s%s%s", name, game, sep, len);
    else snprintf(out, cap, "%s%s%s", name, sep, len);
}

// The picture's size for a video of w x h: at most 1280 wide, both even.
static void r2_thumb_size(i32 w, i32 h, i32 *tw, i32 *th)
{
    *tw = *th = 0;
    if (w <= 0 || h <= 0) return;
    i32 x = w < 1280 ? w : 1280;
    x &= ~1;
    i32 y = (i32)((i64)h * x / w + 1) & ~1;
    if (x < 2 || y < 2) return;
    *tw = x;
    *th = y;
}

// Appends `s` to out, made safe for an HTML attribute or text and ASCII only: & < > " ' as entities, anything past
// ASCII (UTF-8) as a numeric entity, control characters left out.
// The character after a UTF-8 lead byte c (read already) at *p, moving *p past it; 0 for a broken one or a
// control or no-break character under 0xa0.
static u32 r2_utf8_rest(u32 c, const u8 **p)
{
    i32 more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : -1;
    if (more < 0) return 0;
    c &= 0x3f >> more;
    for (i32 k = 0; k < more; k++) {
        if ((**p & 0xc0) != 0x80) return 0;
        c = c << 6 | (*(*p)++ & 0x3f);
    }
    return c >= 0xa0 && c <= 0x10ffff && (c < 0xd800 || c > 0xdfff) ? c : 0;
}

static void r2_html_text(const char *s, char *out, i32 cap, i32 *len)
{
    const u8 *p = (const u8 *)s;
    while (*p && *len < cap - 12) {
        u32 c = *p++;
        if (c >= 0x80) {
            if ((c = r2_utf8_rest(c, &p))) *len += snprintf(out + *len, cap - *len, "&#%u;", c);
            continue;
        }
        const char *e = c == '&' ? "&amp;" : c == '<' ? "&lt;" : c == '>' ? "&gt;" : c == '"' ? "&quot;"
                      : c == '\'' ? "&#39;" : 0;
        if (e) *len += snprintf(out + *len, cap - *len, "%s", e);
        else if (c >= 0x20 && c != 0x7f) out[(*len)++] = (char)c;
    }
    out[*len] = 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Discord's card for a link (a component embed), which the Worker writes from the page's data: one Container with
// the title in bold, a line with the game, the video (or the picture when nothing small enough plays), and a small
// grey line with Rekodr's emoji and name, a link. Other apps read the page's Open Graph tags instead.

#define R2_HOME_URL "https://github.com/CalvBot/Rekodr"

struct EmbedInput {
    const char *title, *game;           // the clip's name and its game
    f64  seconds;                       // how long it plays
    f64  preview;                       // the card's video is the first this many seconds, 0 = all of it
    i64  date_us;                       // when it was shared
    bool video;                         // something small enough to play in the card; false = the picture
    u32  accent;                        // the edge colour, 0xRRGGBB (config.accent), 0 = none
    bool session;                       // a session (path_is_session): Watch and Download buttons
};

// What a card shows, as the UI draws its preview and the page's data carries it.
struct EmbedCard {
    char title[200];
    char line[200]; // "game - name" and the like, "" = none
    bool icon;      // the game's emoji at the start of `line`
    u32  accent;    // 0 = none
    char tag[64];   // "Preview, first 3:30 of 25:00" after `line`, "" = none
    i32  tag_at;    // the tag links to the page from there (#t=, seconds), where the preview stops
    bool via;       // the Rekodr line at the bottom
    bool player;    // false = a card with the picture
    bool buttons;   // "Watch" (the page) and "Download" (the whole file) under the video, for a session
};

// A card style: which parts it shows (config.embed_style). The first is the one settings start with.
struct EmbedStyle {
    const char *id, *name; // saved in settings; its label
    bool line;             // the game under the title
    bool icon;             // the game's emoji at the start of that line
};
static const EmbedStyle EMBED_STYLES[] = {
    {"rekodr", "Rekodr", true, true},
};

static i32 embed_style_count() { return COUNT(EMBED_STYLES); }
// The style at that index; the first for one out of range.
static const EmbedStyle &embed_style(i32 style)
{
    return EMBED_STYLES[style >= 0 && style < COUNT(EMBED_STYLES) ? style : 0];
}
static const char *embed_style_id(i32 style) { return embed_style(style).id; }
static const char *embed_style_name(i32 style) { return embed_style(style).name; }

// The style with that id, -1 for none.
static i32 embed_style_find(const char *id)
{
    for (i32 i = 0; i < COUNT(EMBED_STYLES); i++)
        if (!strcmp(EMBED_STYLES[i].id, id)) return i;
    return -1;
}

// A length as a clock: "0:42", "12:05", "1:02:03".
static void r2_clock(f64 seconds, char *out, i32 cap)
{
    i64 s = (i64)(seconds + 0.5);
    if (s >= 3600) snprintf(out, cap, "%lld:%02lld:%02lld", s / 3600, s / 60 % 60, s % 60);
    else snprintf(out, cap, "%lld:%02lld", s / 60, s % 60);
}

// What a preview plays, for the card and the page: "Preview, first 3:30 of 25:00".
static void r2_preview_text(f64 preview, f64 seconds, char *out, i32 cap)
{
    char a[32], b[32];
    r2_clock(preview, a, sizeof a);
    r2_clock(seconds, b, sizeof b);
    snprintf(out, cap, "Preview, first %s of %s", a, b);
}

// The card for `in` in `style` (-1: the player's, config.embed_style): its name in bold (r2_clip_name, else the
// game's, else "Clip"), then what the style adds. A preview says how much of the clip it plays;
// with nothing small enough to play, the card shows the picture.
static void embed_card(const EmbedInput &in, EmbedCard *out, i32 style = -1)
{
    const EmbedStyle &st = embed_style(style < 0 ? g_app.config.embed_style : style);
    *out = {};
    const char *game = in.game ? in.game : "";
    r2_clip_name(in.title, game, out->title, sizeof out->title);
    if (!out->title[0]) str_set(out->title, game[0] ? game : "Clip");
    if (st.line) {
        str_set(out->line, game);
    }
    if (in.video && in.preview > 0 && in.seconds > in.preview) {
        r2_preview_text(in.preview, in.seconds, out->tag, sizeof out->tag);
        out->tag_at = (i32)in.preview;
    }
    out->icon = st.icon;
    out->accent = in.accent & 0xffffff;
    out->via = true;
    out->player = in.video;
    out->buttons = in.session;
}

// Adds `s` as JSON string text, ASCII only: quotes, backslashes and controls escaped, other characters as \u (two
// for one past 0xffff), and < > & as \u too so the script tag can't be closed early. With `md`, Discord's markdown
// characters are escaped so a name shows as typed.
static void r2_json_text(const char *s, bool md, char *out, i32 cap, i32 *len)
{
    const u8 *p = (const u8 *)s;
    while (*p && *len < cap - 16) {
        u32 c = *p++;
        if (c >= 0x80 && !(c = r2_utf8_rest(c, &p))) continue;
        if (md && c < 0x80 && strchr("\\*_~`|>#[]()-", (char)c)) *len += snprintf(out + *len, cap - *len, "\\\\");
        if (c == '"' || c == '\\') *len += snprintf(out + *len, cap - *len, "\\%c", (char)c);
        else if (c < 0x20 || c == 0x7f) continue;
        else if (c < 0x80 && !strchr("<>&", (char)c)) out[(*len)++] = (char)c;
        else if (c < 0x10000) *len += snprintf(out + *len, cap - *len, "\\u%04x", c);
        else {
            c -= 0x10000;
            *len += snprintf(out + *len, cap - *len, "\\u%04x\\u%04x", 0xd800 + (c >> 10), 0xdc00 + (c & 0x3ff));
        }
    }
    out[*len] = 0;
}

// Splits the markers in R2PageParts.marks and R2Share.marks.
#define R2_MARK_SEP '\x1f'

// A page's parts for its data: its title, the clip's size, what cards play's ("" for none: cards show the picture)
// and the picture's.
struct R2PageParts {
    const char *title;
    i32 w, h, ew, eh, tw, th;
    const char *emoji;   // the game's Discord emoji ("<:name:id>", emoji_ok); "" or 0 = none
    f64 preview;         // cards play the clip's first this many seconds; 0 = all of it
    const char *marks;   // the clip's markers: r2_mark_entry each, split by R2_MARK_SEP; "" or 0 = none
    const char *icon;    // the game's icon before the game line, as a data: address (r2_icon_data); "" or 0 = none
    u32 accent;          // the page's accent, 0xRRGGBB (config.accent); 0 = the default
    const char *art;     // the game's art for behind the page, as a data: address (r2_icon_data); "" or 0 = the
                         // clip's picture
    bool coming;         // the clip is still uploading: the page plays the small copy until it's there
    f64 len;             // while coming with a small copy shorter than the clip (`preview`): the clip's length
    bool lost;           // the clip didn't finish uploading: the page plays the small copy and says so
};

// A page marker's parts (r2_mark_entry): its time, its icon (`key`, "" for none or one that isn't a plain name) and
// its label. False when it isn't one.
static bool r2_mark_split(const char *m, size_t n, f64 *at, char *key, i32 key_cap, char *label, i32 label_cap)
{
    char one[400];
    snprintf(one, sizeof one, "%.*s", (int)(n < sizeof one ? n : sizeof one - 1), m);
    char *k = strchr(one, ' ');
    if (!k) return false;
    *k++ = 0;
    char *l = strchr(k, ' ');
    if (l) *l++ = 0;
    *at = atof(one);
    bool plain = *k != 0;
    for (const char *c = k; *c; c++) plain = plain && ((*c >= 'a' && *c <= 'z') || *c == '-');
    snprintf(key, key_cap, "%s", plain && strcmp(k, "-") ? k : "");
    snprintf(label, label_cap, "%s", l ? l : "");
    return true;
}

// page.json's format. The clip pages' Worker (clips/worker.js, whose FORMAT is this) reads its own format and the one
// before in full, and any other as a plain page with the video and its title.
static const i32 R2_PAGE_FORMAT = 1;

// A page's data for the clip pages' Worker, which builds the page and Discord's card from it (clips/worker.js reads
// each field and makes the links from the page's address): its `format`, the clip's
// `version`, `social` (R2Share.social: what cards play), whether it's `paused`, the page's parts (with `coming`
// while the clip uploads, and `len`, or `lost`) and the card's. All
// ASCII. Returns the length, 0 if it didn't fit.
static i32 r2_page_data(const R2PageParts &p, const EmbedCard &card, i32 version, i32 social, bool paused, char *out,
                        i32 cap)
{
    i32 len = 0;
    out[0] = 0;
    auto put = [&](const char *fmt, auto... a) {
        if (len < cap) len += snprintf(out + len, cap - len, fmt, a...);
    };
    auto text = [&](const char *name, const char *s) {
        put("\"%s\":\"", name);
        if (len < cap) r2_json_text(s ? s : "", false, out, cap, &len);
        put("\",");
    };
    put("{\"format\":%d,\"version\":%d,\"social\":%d,\"paused\":%s,\"buttons\":%s,", R2_PAGE_FORMAT, version, social,
        paused ? "true" : "false", card.buttons ? "true" : "false");
    if (p.coming) put("\"coming\":true,");
    if (p.coming && p.len > 0) put("\"len\":%.3f,", p.len);
    if (p.lost && !p.coming) put("\"lost\":true,");
    text("title", p.title && p.title[0] ? p.title : "Clip");
    text("name", card.title);
    text("line", card.line);
    text("tag", card.tag);
    put("\"at\":%d,", card.tag_at);
    text("emoji", card.icon && emoji_ok(p.emoji) ? p.emoji : "");
    text("icon", p.icon);
    text("art", p.art);
    put("\"w\":%d,\"h\":%d,\"ew\":%d,\"eh\":%d,\"tw\":%d,\"th\":%d,\"accent\":%u,\"preview\":%.3f,\"marks\":[",
        p.w, p.h, p.ew, p.eh, p.tw, p.th, p.accent & 0xffffff, p.preview);
    bool first = true;
    for (const char *m = p.marks ? p.marks : ""; *m && len + 32 < cap;) {
        const char *end = strchr(m, R2_MARK_SEP);
        size_t n = end ? (size_t)(end - m) : strlen(m);
        f64 at;
        char key[32], label[300];
        if (r2_mark_split(m, n, &at, key, sizeof key, label, sizeof label)) {
            put("%s[%.3f,\"", first ? "" : ",", at);
            if (len < cap) r2_json_text(label, false, out, cap, &len);
            put("\",\"%s\"]", key[0] ? key : "dot");
            first = false;
        }
        m += n;
        if (*m) m++;
    }
    put("]}");
    return len < cap - 1 ? len : 0;
}
