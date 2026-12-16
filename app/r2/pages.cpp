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

// The player every page loads (the Worker's /player.js, sent with the Worker): the look, the controls and their
// script. A page is a shell of tags for link cards, its data and a plain <video>; the player builds the page around
// that video from the data.
enum { R2_PLAYER_CAP = 1 << 17 };

// The app's surfaces, radii and type; Onest is in the player itself, so a page asks nothing of anyone else. The
// page's accent and its ink are the page's own.
static const char R2_PLAYER_FONT[] = "@font-face{font-family:Onest;font-weight:400 700;font-display:swap;"
                                     "src:url(data:font/woff2;base64,";
// Room the page keeps above and below the picture: its padding, the controls, the title and game line, the Rekodr
// line. The player is as wide as the screen's height leaves room for, at the clip's shape.
static const char R2_PLAYER_CSS[] =
    ") format(\"woff2\")}"
    ":root{--fg:#f2f2f2;--dim:#969696;--line:#363636;--panel:#161616;--raised:#1f1f1f;--hover:#262626;"
    "--scrim:#000000c0;--mark:#fff;--prev:#4cc985;--room:236px;--hot:color-mix(in srgb,var(--accent) 85%,#fff);"
    "color-scheme:dark}"
    "html{background:#0a0a0a}body{margin:0;min-height:100vh;min-height:100svh;color:var(--fg);"
    "font:14px/1.5 Onest,\"Segoe UI\",system-ui,sans-serif;-webkit-font-smoothing:antialiased}"
    "body{display:grid;grid-template-columns:minmax(0,1fr);place-items:center;padding:24px;box-sizing:border-box;"
    "overflow-x:hidden}"
    // The app's ground: the game's art in grey, its light and dark masses only, strongest on the right and faded
    // out to the plain ground halfway across (the app's art_fade); a plain grey there when there is no art
    ".bg{position:fixed;inset:-2vw;background:#555 center/cover no-repeat;filter:grayscale(1) contrast(1.6) blur(1vw);"
    "opacity:.26;z-index:-1;-webkit-mask-image:var(--fade);mask-image:var(--fade);"
    "--fade:linear-gradient(90deg,#0000 50%,#00000028 62.5%,#00000080 75%,#000000d8 87.5%,#000)}"
    "#ei{position:absolute;width:0;height:0}"
    // The grain over it, as the app's over its art: still grey noise, faint
    "body::after{content:\"\";position:fixed;inset:0;z-index:-1;pointer-events:none;opacity:.06;"
    "background:url(\"data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='256' height='256'>"
    "<filter id='g'><feTurbulence type='fractalNoise' baseFrequency='.85' numOctaves='3' stitchTiles='stitch'/>"
    "<feColorMatrix values='0 0 0 0 1 0 0 0 0 1 0 0 0 0 1 .5 .5 .5 0 -.25'/></filter>"
    "<rect width='256' height='256' filter='url(%23g)'/></svg>\")}"
    "main{width:min(100%,1600px,max(640px,calc((100vh - var(--room)) * var(--w) / var(--h))));"
    "width:min(100%,1600px,max(640px,calc((100svh - var(--room)) * var(--w) / var(--h))));"
    "display:grid;gap:12px}main:not(:has(.player)){width:min(100%,640px)}"
    ".info{display:flex;align-items:flex-start;justify-content:space-between;gap:12px 24px;flex-wrap:wrap}"
    ".info>:first-child{min-width:0;flex:1 1 320px;display:grid;gap:2px}"
    "h1{font-size:18px;line-height:1.3;font-weight:700;letter-spacing:-.01em;margin:0;overflow-wrap:anywhere}"
    ".game{display:flex;gap:6px;align-items:center;color:var(--dim);font-size:13px}"
    ".game img{width:16px;height:16px}.game .icon{border-radius:4px}.via svg{width:14px;height:14px}"
    // The play button on the picture until the clip first plays, as Discord draws it
    ".big{position:absolute;left:50%;top:50%;width:clamp(44px,12%,64px);aspect-ratio:1;border-radius:50%;"
    "transform:translate(-50%,-50%);background:#0009;display:grid;place-items:center;pointer-events:none}"
    ".big[hidden]{display:none}.big svg{width:42%;height:42%;fill:#fff;margin-left:8%;overflow:visible}"
    ".player{border-radius:10px;overflow:hidden;background:var(--panel);outline:none}"
    ".player:focus-visible{outline:2px solid var(--accent);outline-offset:2px}"
    ".view{position:relative;overflow:hidden;background:#000;max-height:calc(100vh - var(--room));"
    "max-height:calc(100svh - var(--room));margin:auto;cursor:zoom-in;touch-action:none}"
    ".view.z{cursor:grab}.view.d{cursor:grabbing}"
    "video{display:block;width:100%;height:100%;max-width:none;object-fit:contain;transform-origin:0 0;"
    "background:#000}"
    // The frame held over the picture while the clip takes the small copy's place
    ".hold{position:absolute;left:0;top:0;width:100%;height:100%;object-fit:contain;transform-origin:0 0;"
    "pointer-events:none}#up{margin:0;color:var(--dim);font-size:13px}"
    // The picture's menu (a right-click on it)
    ".menu{position:fixed;z-index:5;min-width:150px;padding:4px;background:var(--raised);border-radius:8px;"
    "box-shadow:0 6px 24px #0009;display:grid}.menu[hidden]{display:none}"
    ".menu button{all:unset;padding:6px 12px;border-radius:6px;cursor:pointer;font-size:13px;font-weight:600}"
    ".menu button:hover,.menu button:focus-visible{background:var(--hover)}.menu button[hidden]{display:none}"
    ".ctrl{display:grid;grid-template-columns:minmax(0,1fr);gap:2px;padding:4px 10px 8px}"
    ".scrub{position:relative;height:20px;cursor:pointer;touch-action:none}"
    ".scrub>*{position:absolute;pointer-events:none}"
    ".rail,.done,.wait{left:0;top:8px;height:4px;border-radius:2px;transition:height .1s,top .1s}"
    ".rail{right:0;background:var(--hover)}.done{background:var(--accent)}"
    ".wait{right:0;background:repeating-linear-gradient(135deg,var(--line) 0 4px,var(--panel) 4px 8px)}"
    ".scrub:hover .rail,.scrub:hover .done,.scrub:hover .wait{top:7.5px;height:5px}"
    ".head{top:4px;width:12px;height:12px;margin-left:-6px;border-radius:50%;background:#fff}"
    ".scrub:hover .head{top:3px;width:14px;height:14px;margin-left:-7px}"
    "#tk{inset:0}.tick{position:absolute;top:5px;width:2px;height:10px;margin-left:-1px;background:var(--mark)}"
    ".tick.pv{background:var(--prev);top:2px;height:16px}.tick.on{background:var(--accent)}"
    // The markers' strip: each event icon over its tick, its name beside it in plain text
    ".lane{position:relative;height:16px;margin-top:2px}"
    ".ev{position:absolute;top:0;width:16px;height:16px;margin-left:-8px;border:0;border-radius:4px;padding:0;"
    "background:none;color:var(--dim);cursor:pointer;display:grid;place-items:center}"
    ".ev svg{width:12px;height:12px}.ev:hover,.ev.on{color:var(--accent)}.ev.un{visibility:hidden}"
    "#ei .h{fill:var(--panel)}#ei .hs{stroke:var(--panel)}"
    ".lbl{position:absolute;top:0;height:16px;line-height:16px;color:var(--fg);font-size:12px;font-weight:600;"
    "white-space:nowrap;pointer-events:none;z-index:1}"
    ".row{display:flex;align-items:center;gap:2px;font-size:13px;color:var(--dim);"
    "font-variant-numeric:tabular-nums}"
    ".ic{flex:none;width:32px;height:32px;border:0;border-radius:999px;background:none;color:var(--fg);"
    "cursor:pointer;display:grid;place-items:center;padding:0}"
    ".ic:hover{background:var(--hover)}svg{width:18px;height:18px;fill:currentColor}"
    ".vol{display:flex;align-items:center;gap:2px}"
    ".vol input{flex:none;width:96px;height:20px;margin:0 6px 0 2px;background:none;cursor:pointer;"
    "-webkit-appearance:none;appearance:none;--f:100%}"
    ".vol input::-webkit-slider-runnable-track{height:4px;border-radius:2px;"
    "background:linear-gradient(90deg,var(--accent) var(--f),var(--hover) var(--f))}"
    ".vol input::-moz-range-track{height:4px;border-radius:2px;"
    "background:linear-gradient(90deg,var(--accent) var(--f),var(--hover) var(--f))}"
    ".vol input::-webkit-slider-thumb{-webkit-appearance:none;width:12px;height:12px;margin-top:-4px;"
    "border:0;border-radius:50%;background:#fff}"
    ".vol input::-moz-range-thumb{width:12px;height:12px;border:0;border-radius:50%;background:#fff}"
    ".vol input:hover::-webkit-slider-thumb{width:14px;height:14px;margin-top:-5px}"
    ".time{margin:0 8px;white-space:nowrap}"
    ".chip{font:inherit;font-size:12.5px;font-weight:600;color:var(--fg);background:var(--raised);border:0;"
    "border-radius:999px;height:24px;min-width:46px;padding:0 10px;margin:0 4px 0 auto;cursor:pointer}"
    ".chip:hover{background:var(--hover)}"
    ".pill{font:inherit;font-size:12.5px;font-weight:600;color:var(--fg);background:none;white-space:nowrap;"
    "border:1px solid var(--prev);border-radius:999px;height:24px;padding:0 10px;cursor:pointer}"
    ".via{display:flex;gap:6px;align-items:center;font-size:12.5px;color:var(--dim);text-decoration:none;"
    "justify-self:start}"
    ".via b{color:var(--fg);font-weight:600}.via:hover b{color:var(--accent)}"
    ".acts{display:flex;gap:6px}"
    ".btn{font:inherit;font-size:14px;font-weight:600;color:var(--fg);background:var(--raised);border:0;"
    "border-radius:999px;height:32px;padding:0 14px;box-sizing:border-box;cursor:pointer;display:inline-flex;"
    "gap:6px;align-items:center;text-decoration:none;white-space:nowrap}"
    ".btn:hover{background:var(--hover)}.btn.p{background:var(--accent);color:var(--ink)}"
    ".btn.p:hover{background:var(--hot)}.btn svg{width:16px;height:16px}"
    ".btn.ib{width:32px;padding:0;justify-content:center;position:relative}.btn.ib svg{width:18px;height:18px}"
    ".said{position:absolute;bottom:calc(100% + 6px);right:0;background:var(--raised);color:var(--fg);"
    "font-size:12.5px;padding:3px 10px;border-radius:999px;white-space:nowrap;pointer-events:none}"
    "button:focus-visible,a:focus-visible,input:focus-visible{outline:2px solid var(--accent);outline-offset:2px}"
    "p{margin:0;color:var(--dim)}"
    "@media(pointer:coarse){.lane{height:22px}.ev{top:0;width:22px;height:22px;margin-left:-11px}"
    ".ev svg{width:14px;height:14px}.lbl{height:22px;line-height:22px}.scrub{height:28px}"
    ".rail,.done,.wait{top:12px}.scrub:hover .rail,.scrub:hover .done,.scrub:hover .wait{top:11.5px}"
    ".head,.scrub:hover .head{top:7px;"
    "width:14px;height:14px;margin-left:-7px}.tick{top:9px}.tick.pv{top:6px}.view{touch-action:pan-y}}"
    "@media(max-width:600px){body{padding:0 0 20px;place-items:start center}main{width:100%;gap:12px}"
    ".player{border-radius:0}.info{padding:0 16px;gap:12px}.via{margin-left:16px}h1{font-size:17px}"
    ".ctrl{padding:2px 8px 6px}#fb,#ff,.vol input{display:none}"
    ".ic{width:40px;height:40px}.time{margin:0 0 0 4px;font-size:12.5px}"
    ".pill{min-width:0;overflow:hidden;text-overflow:ellipsis;margin-left:6px}"
    ".info{flex-wrap:nowrap}.info>:first-child{flex:1 1 0}}"
    // A short screen (a phone on its side): the video leaves room for the controls only, the rest scrolls
    "@media(max-height:500px){:root{--room:130px}body{padding-top:0}.player{border-radius:0 0 10px 10px}}"
    // Full screen: the video takes what the controls leave
    ".player.full{display:flex;flex-direction:column;width:100%;height:100%;border-radius:0}"
    ".player.full .view{flex:1;min-height:0;max-height:none;width:100%;aspect-ratio:auto!important}";

// The page around the video: the player (the video goes first in its view), the name and game line with Download
// and Copy link, then Rekodr's mono logo (assets/icons/rekodr-logo.svg) in the text's colour and its name.
static const char R2_PLAYER_HTML[] =
    "<div class=\"player\" id=\"pl\" tabindex=\"0\"><div class=\"view\" id=\"vw\"><i class=\"big\" id=\"bp\">"
    "<svg viewBox=\"0 0 24 24\" aria-hidden=\"true\"><path d=\"M6 3.5v17L20 12z\" stroke=\"#fff\" "
    "stroke-width=\"2.5\" stroke-linejoin=\"round\"/></svg></i></div>"
    "<div class=\"menu\" id=\"mn\" role=\"menu\" hidden><button id=\"mf\" type=\"button\" role=\"menuitem\">"
    "Copy frame</button><button id=\"mz\" type=\"button\" role=\"menuitem\">Reset zoom</button></div>"
    "<div class=\"ctrl\" id=\"ct\"><div class=\"lane\" id=\"ln\"><span class=\"lbl\" id=\"lb\" hidden></span></div>"
    "<div class=\"scrub\" id=\"sc\"><i class=\"rail\"></i>"
    "<i class=\"done\" id=\"dn\"></i><i class=\"wait\" id=\"wt\" hidden></i><span id=\"tk\"></span>"
    "<i class=\"head\" id=\"hd\"></i></div>"
    "<div class=\"row\">"
    "<button class=\"ic\" id=\"pb\" aria-label=\"Play\"><svg viewBox=\"0 0 24 24\"><path id=\"pi\" "
    "d=\"M7 4l13 8-13 8z\"/></svg></button>"
    "<button class=\"ic\" id=\"fb\" aria-label=\"Back one frame (,)\"><svg viewBox=\"0 0 24 24\">"
    "<path d=\"M6 5h2v14H6zM20 5 9 12l11 7z\"/></svg></button>"
    "<button class=\"ic\" id=\"ff\" aria-label=\"Forward one frame (.)\"><svg viewBox=\"0 0 24 24\">"
    "<path d=\"M16 5h2v14h-2zM4 5l11 7-11 7z\"/></svg></button>"
    "<span class=\"vol\"><button class=\"ic\" id=\"mu\" aria-label=\"Sound (m)\"><svg viewBox=\"0 0 24 24\">"
    "<path id=\"mi\" d=\"M4 9h4l5-4v14l-5-4H4z\"/></svg></button>"
    "<input id=\"vl\" type=\"range\" min=\"0\" max=\"1\" step=\"0.01\" value=\"1\" aria-label=\"Volume\"></span>"
    "<span class=\"time\" id=\"tm\">0:00</span>"
    "<button class=\"pill\" id=\"kw\" type=\"button\" hidden></button>"
    "<button class=\"chip\" id=\"sp\" type=\"button\" aria-label=\"Speed ([ and ])\">1x</button>"
    "<button class=\"ic\" id=\"fs\" aria-label=\"Full screen\"><svg viewBox=\"0 0 24 24\">"
    "<path d=\"M4 4h6v2H6v4H4zM14 4h6v6h-2V6h-4zM4 14h2v4h4v2H4zM18 14h2v6h-6v-2h4z\"/></svg></button>"
    "</div></div></div>"
    "<div class=\"info\"><div><h1 id=\"ti\"></h1><div class=\"game\" id=\"gm\"></div>"
    "<p id=\"ps\" hidden>This clip isn't playing right now.</p><p id=\"up\" hidden></p></div>"
    "<div class=\"acts\" id=\"ac\">"
    "<a class=\"btn p ib\" id=\"dl\" download aria-label=\"Download\"><svg viewBox=\"0 0 24 24\" "
    "aria-hidden=\"true\"><path d=\"M11 3h2v10l4-4 1.4 1.4L12 16.8 5.6 10.4 7 9l4 4zM4 19h16v2H4z\"/></svg></a>"
    "<button class=\"btn ib\" id=\"cp\" type=\"button\" aria-label=\"Copy link\"><svg viewBox=\"0 0 24 24\" "
    "aria-hidden=\"true\"><path d=\"M10.6 "
    "13.4a1 1 0 0 1 0-1.4l3.5-3.5a1 1 0 1 1 1.4 1.4L12 13.4a1 1 0 0 1-1.4 0zM7.1 20.5a4 4 0 0 "
    "1-2.8-6.8l2.8-2.8 1.4 1.4-2.8 2.8a2 2 0 1 0 2.8 2.8l2.8-2.8 1.4 1.4-2.8 2.8a4 4 0 0 1-2.8 "
    "1.2zM16.9 13.1l-1.4-1.4 2.8-2.8a2 2 0 1 0-2.8-2.8l-2.8 2.8-1.4-1.4 2.8-2.8a4 4 0 0 1 5.6 "
    "5.6z\"/></svg><span class=\"said\" id=\"cl\" role=\"status\" hidden></span></button></div></div>"
    "<a class=\"via\" href=\"" R2_HOME_URL "\"><svg viewBox=\"0 0 607 607\" aria-hidden=\"true\">"
    "<circle cx=\"303.5\" cy=\"303.5\" r=\"119.2\"/><path d=\"M130 271.7c0-78.3 63.5-141.7 141.7-141.7h67.4"
    "c6.8 0 13.3-3.2 17.4-8.6l66.2-86C433.9 20.9 423.5 0 405.3 0H273.5C201 0 131.1 28.2 79.8 79.4 28.3 130.7 0 "
    "199 0 271.7v133.6c0 18.2 20.9 28.6 35.4 17.4l86-66.2c5.4-4.2 8.6-10.6 8.6-17.4z\"/><path d=\"M477 267.9v67.4"
    "c0 78.3-63.5 141.7-141.7 141.7h-67.4c-6.8 0-13.3 3.2-17.4 8.6l-66.2 86c-11.1 14.5-.8 35.4 17.4 35.4h133.6"
    "c72.6 0 140.8-28.3 192.1-79.6 51.3-51.3 79.6-119.6 79.6-192.1V201.7c0-18.2-20.9-28.6-35.4-17.4l-86 66.2"
    "c-5.4 4.2-8.6 10.6-8.6 17.4z\"/></svg><b>" APP_NAME "</b></a>";

// The player's script, after its strings (R2CSS, R2HTML, R2ICONS). It reads the page's data (the Worker's page), puts
// in the look, builds the page around the page's video and runs the controls: a click on the picture plays or
// pauses it, a scroll zooms into it around the cursor (1x to 8x) and a drag moves it there, , and . step a frame,
// [ and ] or Shift with , and . change the speed, a right-click offers Copy frame (the whole frame at its own size)
// and Reset zoom, and markers and the end of the cards' preview jump there. Paused, or after a step or a seek, the
// address ends in the time, #t=12.345 (without a new history entry); playing, it doesn't. A #t= in the address
// (seconds, m:ss or h:mm:ss) opens the clip paused there. A paused link shows the name and says so.
// While the clip is still uploading (u) the page plays its small copy and says so; one shorter than the clip has the
// rest of the bar striped, up to the clip's length (c). The player asks the Worker's /<id>/state every 15 s for 2
// minutes, then twice as long between each up to every 2 minutes, for 30 minutes and only while the page is shown,
// at most about 23 times (then it says to reload later); once the clip is up it plays it from the same
// moment: the frame is held over the picture until the clip has it, and playing, speed and sound stay as they were.
// A clip that didn't finish uploading (lo) plays its small copy and says so.
// Each marker's icon comes from the player's sheet, a dot for one the sheet doesn't have. The volume and mute are
// kept in the browser under one key, so every clip on the host opens at the last level.
static const char R2_PLAYER_JS1[] =
    "var d=document,$=function(i){return d.getElementById(i)},D,main=$('rk');"
    "function done(){d.documentElement.classList.remove('rk')}"
    "try{D=JSON.parse($('rk-data').textContent)}catch(e){}"
    "if(!D||!main){done();return}"
    "var st=d.createElement('style');st.textContent=R2CSS;d.head.appendChild(st);"
    "var v=main.querySelector('video');main.innerHTML=R2HTML;"
    "d.body.insertAdjacentHTML('afterbegin','<svg id=\"ei\" aria-hidden=\"true\">'+R2ICONS+'</svg>"
    "<div class=\"bg\" id=\"bg\"></div>');"
    "var bg=D.bg||D.p;if(bg)$('bg').style.backgroundImage='url(\"'+bg+'\")';"
    "$('ti').textContent=D.t||'Clip';var gm=$('gm');"
    "if(D.l){if(D.ic||D.em){var im=d.createElement('img');im.alt='';im.src=D.ic||D.em;if(D.ic)im.className='icon';"
    "gm.appendChild(im)}gm.appendChild(d.createTextNode(D.l))}else gm.remove();"
    "if(!v||D.x){$('pl').remove();$('ac').remove();$('ps').hidden=!D.x;done();return}"
    "var pl=$('pl'),vw=$('vw'),sc=$('sc'),ln=$('ln'),lb=$('lb'),S=[.1,.25,.5,1,1.5,2],si=3,fps=60,z=1,x=0,y=0,"
    "lastMT=-1,best=0,ticks=[],evs=[],quiet=0;"
    "vw.insertBefore(v,vw.firstChild);v.addEventListener('play',function(){$('bp').hidden=true},{once:true});"
    "vw.style.aspectRatio=(v.getAttribute('width')||16)+'/'+(v.getAttribute('height')||9);"
    "$('dl').href=v.src+(v.src.indexOf('?')<0?'?':'&')+'dl=1';"
    "var CB={pv:+D.pv||0,m:(D.m||[]).map(function(m){return[m[0],m[1],$('ei-'+m[2])?m[2]:'dot']})};"
    "var C=D.u&&+D.c||0,DL=0,held=0,first=1,up=$('up');"
    "function line(){up.hidden=!D.u&&!D.lo;up.textContent=D.lo?'The full clip didn\\'t finish uploading.':C?"
    "'The rest is still uploading: the page switches over by itself.':"
    "'Full quality is still uploading: the page switches over by itself.'}line();"
    "if(!CB.m.length){ln.remove();ln=lb=null}"
    "function clock(s){s=Math.max(0,Math.floor(s));var h=Math.floor(s/3600),m=Math.floor(s/60)%60,r=s%60;"
    "return(h?h+':'+(m<10?'0':''):'')+m+':'+(r<10?'0':'')+r}"
    "v.controls=false;"
    "function D2(){var d=isFinite(v.duration)&&v.duration>0?v.duration:0;if(d)DL=d;else d=DL;return C>d?C:d}"
    "function ui(){if(held)return;var d=D2(),f=d?v.currentTime/d*100:0;$('dn').style.width=f+'%';"
    "$('hd').style.left=f+'%';"
    "$('tm').textContent=clock(v.currentTime)+' / '+clock(d);"
    "$('pi').setAttribute('d',v.paused?'M7 4l13 8-13 8z':'M6 4h4v16H6zM14 4h4v16h-4z');"
    "$('pb').setAttribute('aria-label',v.paused?'Play':'Pause');"
    "var vol=v.muted?0:v.volume,vl=$('vl');if(document.activeElement!==vl)vl.value=vol;"
    "vl.style.setProperty('--f',vol*100+'%');"
    "$('mi').setAttribute('d',!vol?'M4 9h4l5-4v14l-5-4H4zM16 9l5 6M21 9l-5 6':vol<.5?'M4 9h4l5-4v14l-5-4H4zM16 "
    "9.5a3.5 3.5 0 0 1 0 5':'M4 9h4l5-4v14l-5-4H4zM16 9.5a3.5 3.5 0 0 1 0 5M18.5 7a7 7 0 0 1 0 10')}"
    "function marks(){var d=D2(),tk=$('tk');if(!d||tk.childNodes.length)return;"
    "function add(t,pv){if(t<0||t>d)return;var i=document.createElement('i');"
    "i.className='tick'+(pv?' pv':'');i.style.left=t/d*100+'%';tk.appendChild(i);ticks.push(t);return i}"
    "var wt=$('wt');wt.hidden=!C;if(C)wt.style.left=CB.pv/d*100+'%';"
    "if(CB.pv>0&&CB.pv<d&&!C){add(CB.pv,1);var k=$('kw');k.hidden=!!(D.u||D.lo);"
    "k.textContent='Keep watching from '+clock(CB.pv);k.onclick=function(){go(CB.pv);v.play()}}"
    "CB.m.forEach(function(m){var i=add(m[0]);if(!i||!ln)return;var b=document.createElement('button'),"
    "e={t:m[0],b:b,i:i,l:m[1],x:0};b.className='ev';b.type='button';b.setAttribute('aria-label',m[1]);"
    "b.innerHTML='<svg viewBox=\"0 0 14 14\"><use href=\"#ei-'+m[2]+'\"/></svg>';"
    "b.onclick=function(){go(e.t);say(e,1)};b.onpointerenter=function(){say(e)};"
    "b.onpointerleave=function(p){if(p.pointerType=='mouse')hush()};ln.appendChild(b);evs.push(e)});"
    "evs.sort(function(a,b){return a.t-b.t});lay()}"
    // Each icon over its moment on the bar, nudged apart where they would overlap, and kept inside the bar
    "function lay(){if(!evs.length)return;var W=ln.clientWidth,g=evs[0].b.offsetWidth+2,h=g/2,d=D2(),i;"
    "for(i=0;i<evs.length;i++){var e=evs[i];e.x=Math.max(h,e.t/d*W,i?evs[i-1].x+g:0)}"
    "for(i=evs.length-1;i>=0;i--)evs[i].x=Math.max(h,Math.min(evs[i].x,W-h,i<evs.length-1?evs[i+1].x-g:W));"
    "evs.forEach(function(e){e.b.style.left=e.x+'px'})}"
    // The label beside its icon: to its right, or to its left where the bar ends; the icons it covers hidden
    "function say(e,tap){hush();lb.textContent=e.l;lb.hidden=false;e.b.classList.add('on');"
    "e.i.classList.add('on');var w=lb.offsetWidth,W=ln.clientWidth,g=e.b.offsetWidth/2+4,"
    "l=e.x+g+w<=W?e.x+g:Math.max(0,e.x-g-w);lb.style.left=l+'px';evs.forEach(function(o){var r=o.b.offsetWidth/2;"
    "if(o!=e&&o.x+r>l&&o.x-r<l+w)o.b.classList.add('un')});if(tap)quiet=setTimeout(hush,2500)}"
    "function hush(){clearTimeout(quiet);if(lb)lb.hidden=true;evs.forEach(function(e){"
    "e.b.classList.remove('on','un');e.i.classList.remove('on')})}"
    "function go(t){v.currentTime=Math.min(C?CB.pv:D2()||t,Math.max(0,t));ui()}"
    // The markers and ticks again, for the clip once it plays
    "function remark(){$('tk').innerHTML='';ticks=[];evs.forEach(function(e){e.b.remove()});evs=[];marks();ui()}"
    "function step(n){v.pause();go(Math.round(v.currentTime*fps+n)/fps)}"
    "function speed(n){si=Math.min(S.length-1,Math.max(0,si+n));v.playbackRate=S[si];"
    "$('sp').textContent=S[si]+'x'}"
    "function toggle(){if(v.paused)v.play();else v.pause()}"
    "function where(){var u=location.href.split('#')[0],t=v.currentTime;"
    "if(v.paused&&t>0)u+='#t='+t.toFixed(3);if(u!=location.href)try{history.replaceState(history.state,'',u)}"
    "catch(e){}}";
static const char R2_PLAYER_JS2[] =
    "function frame(n,meta){if(lastMT>=0){var dt=meta.mediaTime-lastMT;"
    "if(dt>0.004&&dt<0.1&&(!best||dt<best)){best=dt;fps=Math.round(1/dt)}}lastMT=meta.mediaTime;"
    "v.requestVideoFrameCallback(frame)}"
    "if(v.requestVideoFrameCallback)v.requestVideoFrameCallback(frame);"
    "try{var sv=JSON.parse(localStorage.getItem('rekodr-volume'));if(sv){var n=+sv.v;if(n>=0&&n<=1)v.volume=n;"
    "v.muted=!!sv.m}}catch(e){}"
    "v.addEventListener('volumechange',function(){try{localStorage.setItem('rekodr-volume',"
    "JSON.stringify({v:v.volume,m:v.muted}))}catch(e){}});"
    "['play','pause','timeupdate','seeked','volumechange'].forEach(function(e){v.addEventListener(e,ui)});"
    "['play','pause','seeked'].forEach(function(e){v.addEventListener(e,where)});"
    "v.addEventListener('loadedmetadata',function(){marks();ui();"
    "var h=/[#&]t=([0-9:.]+)/.exec(location.hash),t=0;if(h&&first){h[1].split(':').forEach(function(p){"
    "t=t*60+(+p||0)});go(t)}first=0});"
    // The clip is up: it takes the small copy's place where the viewer is
    "function swap(){var t=v.currentTime,p=!v.paused,c=d.createElement('canvas');c.className='hold';"
    "c.width=v.videoWidth||16;c.height=v.videoHeight||9;try{c.getContext('2d').drawImage(v,0,0)}catch(e){}"
    "c.style.transform=v.style.transform;vw.insertBefore(c,v.nextSibling);D.u=C=0;held=1;line();"
    "v.addEventListener('loadedmetadata',function(){v.currentTime=t},{once:true});"
    "v.addEventListener('seeked',function(){held=0;remark();function gone(){c.remove()}"
    "if(p){v.addEventListener('playing',gone,{once:true});v.play()}else gone()},{once:true});"
    "v.src=v.src.replace('/social.mp4','/clip.mp4');$('dl').href=v.src+(v.src.indexOf('?')<0?'?':'&')+'dl=1'}"
    "function ask(){if(!D.u)return;if(Date.now()-asked>18e5){up.textContent="
    "'The full clip is taking a while: reload the page later to get it.';return}"
    "if(d.hidden)return setTimeout(ask,wait);"
    "fetch(location.pathname+'/state',{cache:'no-store'}).then(function(r){return r.ok?r.json():0})"
    ".then(function(s){if(s&&s.lost){D.u=C=0;D.lo=1;line();remark()}else if(s&&!s.coming)swap();else again()},"
    "again)}"
    "function again(){if(Date.now()-asked>12e4)wait=Math.min(wait*2,12e4);setTimeout(ask,wait)}"
    "var asked=Date.now(),wait=15e3;if(D.u)setTimeout(ask,wait);"
    "if(v.readyState>0)v.dispatchEvent(new Event('loadedmetadata'));"
    "(function tick(){if(!v.paused)ui();requestAnimationFrame(tick)})();"
    "var drag=0;function at(e){var r=sc.getBoundingClientRect(),d=D2(),t=(e.clientX-r.left)/r.width*d;"
    "ticks.forEach(function(k){if(Math.abs(k-t)/d*r.width<6)t=k});go(t)}"
    "sc.onpointerdown=function(e){drag=1;sc.setPointerCapture(e.pointerId);at(e)};"
    "sc.onpointermove=function(e){if(drag)at(e)};sc.onpointerup=function(){drag=0};"
    "function zoom(){var r=vw.getBoundingClientRect();x=Math.min(0,Math.max(r.width*(1-z),x));"
    "y=Math.min(0,Math.max(r.height*(1-z),y));v.style.transform=z>1?'translate('+x+'px,'+y+'px) scale('+z+')':'';"
    "vw.classList.toggle('z',z>1)}"
    "function unzoom(){z=1;x=y=0;zoom()}"
    "vw.addEventListener('wheel',function(e){e.preventDefault();var r=vw.getBoundingClientRect(),"
    "cx=e.clientX-r.left,cy=e.clientY-r.top,n=Math.min(8,Math.max(1,z*(e.deltaY<0?1.25:1/1.25)));"
    "x=cx-(cx-x)*n/z;y=cy-(cy-y)*n/z;z=n;zoom()},{passive:false});"
    "var pan=null;vw.onpointerdown=function(e){if(e.button)return;"
    "pan={x:e.clientX,y:e.clientY,ox:x,oy:y,m:0};vw.setPointerCapture(e.pointerId)};"
    "vw.onpointermove=function(e){if(!pan)return;var dx=e.clientX-pan.x,dy=e.clientY-pan.y;"
    "if(Math.abs(dx)+Math.abs(dy)>4)pan.m=1;if(pan.m&&z>1){vw.classList.add('d');x=pan.ox+dx;y=pan.oy+dy;zoom()}};"
    "vw.onpointerup=function(){if(pan&&!pan.m)toggle();pan=null;vw.classList.remove('d')};"
    "vw.onpointercancel=function(){pan=null;vw.classList.remove('d')};"
    "vw.ondblclick=unzoom;window.addEventListener('resize',function(){zoom();lay();shut()});"
    "var mn=$('mn');function shut(){mn.hidden=true}"
    "vw.oncontextmenu=function(e){e.preventDefault();$('mz').hidden=z<=1;mn.hidden=false;"
    "var w=mn.offsetWidth,h=mn.offsetHeight;mn.style.left=Math.max(4,Math.min(e.clientX,innerWidth-w-4))+'px';"
    "mn.style.top=Math.max(4,Math.min(e.clientY,innerHeight-h-4))+'px';$('mf').focus({preventScroll:true})};"
    "document.addEventListener('pointerdown',function(e){if(!mn.contains(e.target))shut()},true);"
    "window.addEventListener('scroll',shut,true);window.addEventListener('blur',shut);"
    "$('mz').onclick=function(){shut();unzoom()};"
    "$('mf').onclick=function(){shut();var c=d.createElement('canvas');c.width=v.videoWidth;c.height=v.videoHeight;"
    "function no(){said('Couldn\\'t copy the frame')}"
    "if(!c.width||!navigator.clipboard||!window.ClipboardItem)return no();"
    "try{c.getContext('2d').drawImage(v,0,0);navigator.clipboard.write([new ClipboardItem({'image/png':"
    "new Promise(function(ok,bad){c.toBlob(function(b){b?ok(b):bad()},'image/png')})})])"
    ".then(function(){said('Frame copied')},no)}catch(e){no()}};"
    "$('pb').onclick=toggle;$('fb').onclick=function(){step(-1)};$('ff').onclick=function(){step(1)};"
    "$('sp').onclick=function(){speed(si<S.length-1?1:-si)};"
    "function mute(){if(v.muted||!v.volume){v.muted=false;if(!v.volume)v.volume=1}else v.muted=true}"
    "$('mu').onclick=mute;$('vl').oninput=function(){v.volume=+this.value;v.muted=!v.volume;ui()};"
    "$('fs').onclick=function(){if(document.fullscreenElement)document.exitFullscreen();"
    "else if(pl.requestFullscreen)pl.requestFullscreen();else if(v.webkitEnterFullscreen)v.webkitEnterFullscreen()};"
    "document.addEventListener('fullscreenchange',function(){pl.classList.toggle('full',"
    "document.fullscreenElement==pl);zoom();lay()});"
    "function said(s){var c=$('cl');c.textContent=s;c.hidden=false;clearTimeout(c.q);"
    "c.q=setTimeout(function(){c.hidden=true},1500)}"
    "$('cp').onclick=function(){var u=location.href.split('#')[0],t=v.currentTime;"
    "if(t>0)u+='#t='+(v.paused?t.toFixed(3):Math.floor(t));"
    "if(navigator.clipboard)navigator.clipboard.writeText(u).then(function(){said(t>=1?'Copied at '+clock(t):"
    "'Copied')},function(){prompt('Link',u)});else prompt('Link',u)};"
    "document.addEventListener('keydown',function(e){var k=e.key,b=e.target.tagName=='BUTTON';"
    "if(e.ctrlKey||e.metaKey||e.altKey||e.target.tagName=='INPUT')return;"
    "if(!mn.hidden){if(k=='Escape'){shut();e.preventDefault()}return}"
    "var c=e.code=='Comma'?-1:e.code=='Period'?1:0;"
    "if(c&&e.shiftKey||k=='<'||k=='>')speed(c||(k=='<'?-1:1));else if(c||k==','||k=='.')step(c||(k==','?-1:1));"
    "else if(k=='[')speed(-1);else if(k==']')speed(1);"
    "else if((k==' '&&!b)||k=='k')toggle();else if(k=='ArrowLeft')go(v.currentTime-5);"
    "else if(k=='ArrowRight')go(v.currentTime+5);else if(k=='m')mute();"
    "else if(k=='f')$('fs').onclick();else if(k=='0'||k=='Escape'&&z>1)unzoom();else return;"
    "e.preventDefault()});ui();done()";

// `s` as the inside of a JavaScript string in double quotes, added at *len. Too little room sets *len to `cap`.
static void r2_js_text(const char *s, char *out, i32 cap, i32 *len)
{
    if (*len >= cap) return;
    json_escape(s, out + *len, cap - *len);
    i32 n = (i32)strlen(out + *len);
    *len = *len + n + 7 < cap ? *len + n : cap;
}

// The shared player: its strings (the CSS with Onest in it, the page's markup, every event icon from the app's own
// (evi_svg) and a dot for a marker with none), then its script. Returns the length, 0 if it didn't fit.
static i32 r2_player_js(char *out, i32 cap)
{
    i32 len = 0;
    auto put = [&](const char *s) {
        i32 n = (i32)strlen(s);
        if (len + n < cap) memcpy(out + len, s, n + 1), len += n;
        else len = cap;
    };
    put("(function(){var R2CSS=\"");
    r2_js_text(R2_PLAYER_FONT, out, cap, &len);
    r2_js_text(ONEST_LATIN_WOFF2, out, cap, &len);
    r2_js_text(R2_PLAYER_CSS, out, cap, &len);
    put("\",R2HTML=\"");
    r2_js_text(R2_PLAYER_HTML, out, cap, &len);
    put("\",R2ICONS=\"");
    char key[32];
    for (i32 i = 1; evi_key_at(i, key, sizeof key) && len < cap; i++) {
        char svg[2048], sym[2200];
        if (!evi_svg(key, svg, sizeof svg)) continue;
        snprintf(sym, sizeof sym, "<symbol id=\"ei-%s\" viewBox=\"0 0 14 14\">%s</symbol>", key, svg);
        r2_js_text(sym, out, cap, &len);
    }
    r2_js_text("<symbol id=\"ei-dot\" viewBox=\"0 0 14 14\"><circle cx=\"7\" cy=\"7\" r=\"3\"/></symbol>", out, cap, &len);
    put("\";");
    put(R2_PLAYER_JS1);
    put(R2_PLAYER_JS2);
    put("})()\n");
    return len < cap - 1 ? len : 0;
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
