// Rekodr's clip links. https://c.rekodr.app/<bucket>/<id> is a clip's page, which this Worker builds itself from the
// clip's data in the player's own R2 bucket (rekodr/<id>/page.json, the app's r2_page_data), with Rekodr's player
// (/player.js: player.txt, which the app's tests write from r2_player_js). No page or script from a bucket is ever
// passed on: every field of the data is checked and escaped, and the page allows only this Worker's scripts.
// The clip, its picture and its small copy (/<bucket>/<id>/clip.mp4, thumb.jpg, social.mp4) play from
// https://pub-<bucket>.r2.dev/rekodr/<id>/, the bucket's public address, through Cloudflare's cache: a clip watched
// many times is read from the bucket about once per data centre every HOLD seconds, so views barely touch the
// player's free reads. Nothing is logged or stored here.

import PLAYER from './player.txt';

const HOLD = 600;                   // seconds a clip or picture is kept in the cache
const DATA_HOLD = 120;              // seconds a page's data is kept, so a renamed or paused clip's page shows it soon
const MISSING = 60;                 // seconds a missing file (a paused or removed link) is kept
const WAIT_MAX = 64 * 1024 * 1024;  // a first view asking for part of a file up to this size waits for it to be kept
const KEEP_MAX = 512 * 1024 * 1024; // the cache's largest file; bigger ones are read from the bucket each time
const DATA_MAX = 256 * 1024;        // the largest page data read
const CARD_MAX = 3000;              // Discord's limit on a card's JSON
const ACCENT_DEFAULT = 0x00897b;
const LOGO_EMOJI = '<:rekodr:1575548227070201897>';
const HOME_URL = 'https://github.com/CalvBot/Rekodr';

const FILES = { 'clip.mp4': 'video/mp4', 'social.mp4': 'video/mp4', 'thumb.jpg': 'image/jpeg' };
const PAGE = /^\/([0-9a-f]{32})\/([A-Za-z0-9]{16})(?:\/(clip\.mp4|social\.mp4|thumb\.jpg))?$/;
const TEST = /^\/([0-9a-f]{32})\/(test-[A-Za-z0-9]{1,64}\.txt)$/; // setup's check, never kept

// The page's one inline script shows the plain page if the player never loads; the policy allows it by its hash.
const SHOW = "setTimeout(function(){document.documentElement.classList.remove('rk')},3000)";
const POLICY = "default-src 'none'; script-src 'self' 'sha256-IyhiAUmWUnbRHtAm1/KCGIzW8HH0tqHqNfXns1k6nnQ='; " +
  "style-src 'unsafe-inline'; img-src 'self' data: https://cdn.discordapp.com; media-src 'self'; font-src data:; " +
  "base-uri 'none'; form-action 'none'; frame-ancestors 'none'";

export default {
  async fetch(request, env, ctx) {
    if (request.method !== 'GET' && request.method !== 'HEAD')
      return new Response(null, { status: 405, headers: { Allow: 'GET, HEAD' } });
    const url = new URL(request.url);
    if (url.pathname === '/player.js')
      return reply(request, new Response(PLAYER, { headers: {
        'Content-Type': 'text/javascript; charset=utf-8', 'Cache-Control': 'public, max-age=300',
        'X-Content-Type-Options': 'nosniff' } }));
    const test = TEST.exec(url.pathname);
    if (test) return reply(request, await file(request, ctx, `https://pub-${test[1]}.r2.dev/rekodr/${test[2]}`, '',
                                               'text/plain; charset=utf-8', false));
    const m = PAGE.exec(url.pathname);
    if (!m) return new Response(null, { status: 404 });
    const [, bucket, id, name] = m;
    const origin = `https://pub-${bucket}.r2.dev/rekodr/${id}`;
    const base = `${url.origin}/${bucket}/${id}`;
    if (!name) return reply(request, await page(ctx, origin, base));
    const v = url.searchParams.get('v');
    const key = `${base}/${name}` + (v && /^\d{1,6}$/.test(v) ? `?v=${v}` : '');
    return reply(request, await file(request, ctx, `${origin}/${name}`, key, FILES[name], true));
  },
};

// A file from the bucket, kept in the cache under `key` when `keep`.
async function file(request, ctx, origin, key, type, keep) {
  const range = request.headers.get('Range');
  const cache = caches.default;
  const ranged = () => new Request(key, { headers: range ? { Range: range } : {} });
  if (keep) {
    const hit = await cache.match(ranged());
    if (hit) return hit;
  }
  const res = await fetch(origin);
  if (res.status !== 200) return missing(ctx, res, keep ? key : '');

  const size = Number(res.headers.get('Content-Length') || 0);
  const headers = new Headers({
    'Content-Type': type,
    'Cache-Control': keep ? `public, max-age=${HOLD}` : 'no-store',
    'X-Content-Type-Options': 'nosniff',
    'Accept-Ranges': 'bytes',
  });
  const etag = res.headers.get('ETag');
  if (etag) headers.set('ETag', etag);
  if (size) headers.set('Content-Length', String(size));
  const whole = new Response(res.body, { status: 200, headers });
  if (!keep || !size || size > KEEP_MAX) {
    if (!range) return whole;
    whole.body.cancel();
    return part(origin, range, headers);
  }
  if (range && size <= WAIT_MAX) {
    await cache.put(key, whole);
    return (await cache.match(ranged())) || part(origin, range, headers);
  }
  const [mine, kept] = whole.body.tee();
  ctx.waitUntil(cache.put(key, new Response(kept, { status: 200, headers })));
  if (!range || /^bytes=0-$/.test(range)) return new Response(mine, { status: 200, headers });
  mine.cancel();
  return part(origin, range, headers);
}

// The bucket's answer when it has no file: a 404, kept a short while under `key`; anything else a 502.
function missing(ctx, res, key) {
  if (res.body) res.body.cancel();
  const status = res.status === 404 ? 404 : 502;
  const out = new Response(null, { status, headers: { 'Cache-Control': `public, max-age=${MISSING}` } });
  if (key && status === 404) ctx.waitUntil(caches.default.put(key, out.clone()));
  return out;
}

// Part of a file straight from the bucket, for a first view that asks for a part of a large one.
async function part(origin, range, headers) {
  const res = await fetch(origin, { headers: { Range: range } });
  if (res.status !== 206 && res.status !== 200) return new Response(null, { status: res.status === 416 ? 416 : 502 });
  const out = new Headers(headers);
  out.delete('Content-Length');
  for (const h of ['Content-Range', 'Content-Length']) if (res.headers.get(h)) out.set(h, res.headers.get(h));
  return new Response(res.body, { status: res.status, headers: out });
}

function reply(request, res) {
  if (request.method !== 'HEAD') return res;
  if (res.body) res.body.cancel();
  return new Response(null, { status: res.status, headers: res.headers });
}

// A clip's page at `base`, built from its data at `origin`/page.json (kept DATA_HOLD seconds).
async function page(ctx, origin, base) {
  const key = `${base}/page.json`;
  const cache = caches.default;
  let res = await cache.match(new Request(key));
  if (!res) {
    const got = await fetch(`${origin}/page.json`);
    if (got.status !== 200) return missing(ctx, got, key);
    if (Number(got.headers.get('Content-Length') || 0) > DATA_MAX) {
      got.body.cancel();
      return new Response(null, { status: 502 });
    }
    const text = await got.text();
    if (text.length > DATA_MAX) return new Response(null, { status: 502 });
    res = new Response(text, { headers: { 'Content-Type': 'application/json',
                                          'Cache-Control': `public, max-age=${DATA_HOLD}` } });
    ctx.waitUntil(cache.put(key, res.clone()));
  } else if (res.status !== 200) return res; // kept as missing
  let raw;
  try {
    raw = JSON.parse(await res.text());
  } catch {
    return new Response(null, { status: 502 });
  }
  const d = data(raw);
  if (!d) return new Response(null, { status: 502 });
  return new Response(pageHtml(d, base), { headers: {
    'Content-Type': 'text/html; charset=utf-8',
    'Cache-Control': 'public, max-age=60',
    'Content-Security-Policy': POLICY,
    'X-Content-Type-Options': 'nosniff',
    'Referrer-Policy': 'no-referrer',
  } });
}

// The page's data as the app writes it (r2_page_data), each field checked: text without control characters and
// capped (never in the middle of an emoji or other character outside the BMP), numbers in range, pictures only as
// data: images, the emoji only as a Discord emoji. 0 if it isn't data.
function data(raw) {
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return 0;
  const text = (s, max) => (typeof s === 'string' ? s.replace(/[\u0000-\u001f\u007f]/g, '').slice(0, max)
                                                     .replace(/[\uD800-\uDBFF]$/, '') : '');
  const int = (n, lo, hi, or) => (Number.isInteger(n) && n >= lo && n <= hi ? n : or);
  const num = (n, hi) => (typeof n === 'number' && n >= 0 && n <= hi ? n : 0);
  const picture = s => (typeof s === 'string' && s.length <= 65536 &&
                        /^data:image\/(png|jpeg|webp);base64,[A-Za-z0-9+/]+={0,2}$/.test(s) ? s : '');
  const emoji = typeof raw.emoji === 'string' && /^<a?:[A-Za-z0-9_]{2,32}:\d{1,20}>$/.test(raw.emoji) ? raw.emoji : '';
  const marks = (Array.isArray(raw.marks) ? raw.marks : []).slice(0, 500).flatMap(m =>
    Array.isArray(m) && typeof m[0] === 'number' && m[0] >= 0 && m[0] <= 1e6
      ? [[m[0], text(m[1], 300), typeof m[2] === 'string' && /^[a-z-]{1,31}$/.test(m[2]) ? m[2] : 'dot']] : []);
  return {
    version: int(raw.version, 1, 999999, 1),
    social: int(raw.social, -1, 1, -1),
    paused: raw.paused === true,
    buttons: raw.buttons === true,
    title: text(raw.title, 400) || 'Clip',
    name: text(raw.name, 200),
    line: text(raw.line, 200),
    tag: text(raw.tag, 64),
    at: int(raw.at, 0, 1e7, 0),
    emoji,
    icon: picture(raw.icon),
    art: picture(raw.art),
    w: int(raw.w, 0, 16384, 0), h: int(raw.h, 0, 16384, 0),
    ew: int(raw.ew, 0, 16384, 0), eh: int(raw.eh, 0, 16384, 0),
    tw: int(raw.tw, 0, 16384, 0), th: int(raw.th, 0, 16384, 0),
    accent: int(raw.accent, 0, 0xffffff, 0),
    preview: num(raw.preview, 1e6),
    marks,
  };
}

// Text for HTML: markup characters as entities, anything past ASCII as a character reference, controls dropped.
function html(s) {
  let out = '';
  for (const ch of s) {
    const c = ch.codePointAt(0);
    if (c >= 0x80) out += `&#${c};`;
    else if (ch === '&') out += '&amp;';
    else if (ch === '<') out += '&lt;';
    else if (ch === '>') out += '&gt;';
    else if (ch === '"') out += '&quot;';
    else if (ch === "'") out += '&#39;';
    else if (c >= 0x20 && c !== 0x7f) out += ch;
  }
  return out;
}

// Text inside a JSON string, ASCII only, with < > & as \u so a script tag can't be closed early (the app's
// r2_json_text). With `md`, Discord's markdown characters are escaped so a name shows as typed.
function json(s, md) {
  const hex = n => '\\u' + n.toString(16).padStart(4, '0');
  let out = '';
  for (const ch of s) {
    const c = ch.codePointAt(0);
    if (md && c < 0x80 && '\\*_~`|>#[]()-'.includes(ch)) out += '\\\\';
    if (ch === '"' || ch === '\\') out += '\\' + ch;
    else if (c < 0x20 || c === 0x7f) continue;
    else if (c < 0x80 && !'<>&'.includes(ch)) out += ch;
    else if (c < 0x10000) out += hex(c);
    else out += hex(0xd800 + ((c - 0x10000) >> 10)) + hex(0xdc00 + ((c - 0x10000) & 0x3ff));
  }
  return out;
}

// Whether text on the accent `c` is near-black rather than white, as in the app (r2_accent_ink).
function ink(c) {
  c = c ? c & 0xffffff : ACCENT_DEFAULT;
  const w = [0.2126, 0.7152, 0.0722];
  let l = 0;
  for (let i = 0; i < 3; i++) {
    const v = ((c >> (16 - 8 * i)) & 255) / 255;
    l += w[i] * (v <= 0.04045 ? v / 12.92 : ((v + 0.055) / 1.055) ** 2.4);
  }
  return 1.05 / (l + 0.05) < 3;
}

// Discord's card (the app's r2_card_json): the name in bold, the game line with its emoji and the preview's tag
// linking to the page, the video or the picture, Watch and Download for a session, the Rekodr line. '' past its limit.
function card(d, u) {
  const parts = [`{"type":10,"content":"**${json(d.name || d.title, true)}**"}`];
  if (d.line || d.tag) {
    let s = d.line && d.emoji ? json(d.emoji, false) + ' ' : '';
    s += json(d.line, true);
    if (d.line && d.tag) s += ' - ';
    s += d.tag ? `[${json(d.tag, true)}](${json(`<${u.page}#t=${d.at}>`, false)})` : '';
    parts.push(`{"type":10,"content":"${s}"}`);
  }
  const media = u.embed || u.image;
  parts.push(`{"type":12,"items":[{"media":{"url":"${json(media, false)}"}}]}`);
  if (d.buttons)
    parts.push(`{"type":1,"components":[{"type":2,"style":5,"label":"Watch","url":"${json(u.page, false)}"},` +
               `{"type":2,"style":5,"label":"Download","url":"${json(u.video, false)}"}]}`);
  parts.push(`{"type":10,"content":"-# ${json(`${LOGO_EMOJI} [Rekodr](<${HOME_URL}>)`, false)}"}`);
  const out = `{"component":{"type":17,${d.accent ? `"accent_color":${d.accent},` : ''}"components":[` +
              parts.join(',') + ']}}';
  return out.length <= CARD_MAX ? out : '';
}

// The page (the app's r2_page_html): tags chat apps read for a card, Discord's own card, the accent, the player's
// data and the clip in a plain <video> with the browser's controls while the player loads. Paused, it names the clip
// and doesn't play it.
function pageHtml(d, base) {
  const q = d.version > 1 ? `?v=${d.version}` : '';
  const u = { page: base + q, video: `${base}/clip.mp4${q}`, image: `${base}/thumb.jpg${q}` };
  u.embed = d.social === 1 ? `${base}/social.mp4${q}` : d.social === 0 ? u.video : '';
  const accent = (d.accent || ACCENT_DEFAULT).toString(16).padStart(6, '0');
  const heading = d.name || d.title;
  const T = html(d.title), P = html(u.page), I = html(u.image), E = html(u.embed);
  let o = '<!doctype html>\n<html lang="en" class="rk"><head><meta charset="utf-8">\n' +
    '<meta name="viewport" content="width=device-width,initial-scale=1">\n' +
    `<meta name="robots" content="noindex">\n<title>${T}</title>\n` +
    `<meta property="og:type" content="video.other">\n<meta property="og:title" content="${T}">\n` +
    `<meta property="og:site_name" content="Rekodr">\n<meta property="og:url" content="${P}">\n` +
    `<meta name="theme-color" content="#${accent}">\n`;
  if (!d.paused) {
    const c = card(d, u);
    if (c) o += `<script id="discord:component-embed" type="application/json">${c}</script>\n`;
    o += `<meta property="og:image" content="${I}">\n<meta property="og:image:width" content="${d.tw}">\n` +
         `<meta property="og:image:height" content="${d.th}">\n`;
    if (u.embed)
      o += `<meta property="og:video" content="${E}">\n<meta property="og:video:url" content="${E}">\n` +
           `<meta property="og:video:secure_url" content="${E}">\n<meta property="og:video:type" content="video/mp4">\n` +
           `<meta property="og:video:width" content="${d.ew}">\n<meta property="og:video:height" content="${d.eh}">\n` +
           `<meta name="twitter:card" content="player">\n<meta name="twitter:title" content="${T}">\n` +
           `<meta name="twitter:player" content="${E}">\n<meta name="twitter:player:width" content="${d.ew}">\n` +
           `<meta name="twitter:player:height" content="${d.eh}">\n<meta name="twitter:player:stream" content="${E}">\n` +
           '<meta name="twitter:player:stream:content_type" content="video/mp4">\n' +
           `<meta name="twitter:image" content="${I}">\n`;
    else
      o += '<meta name="twitter:card" content="summary_large_image">\n' +
           `<meta name="twitter:title" content="${T}">\n<meta name="twitter:image" content="${I}">\n`;
  }
  o += `<style>:root{--accent:#${accent};--ink:${ink(d.accent) ? '#0a0a0a' : '#fff'}}` +
       'html{background:#0a0a0a;color:#f2f2f2;font:14px/1.5 system-ui,sans-serif}body{margin:0;padding:24px}' +
       'main video{display:block;max-width:100%;height:auto}html.rk main{visibility:hidden}</style>\n' +
       `<script>${SHOW}</script>\n<script src="/player.js" defer></script>\n`;
  // The player's data: the name, the game line with its icon or emoji, the art behind it (else the clip's picture),
  // the cards' preview and the markers
  let p = `{"t":"${json(heading, false)}"`;
  if (d.line) {
    p += `,"l":"${json(d.line, false)}"`;
    if (d.icon) p += `,"ic":"${json(d.icon, false)}"`;
    else if (d.emoji) {
      const em = /^<(a?):\w+:(\d+)>$/.exec(d.emoji);
      p += `,"em":"https://cdn.discordapp.com/emojis/${em[2]}.${em[1] ? 'gif' : 'webp'}"`;
    }
  }
  if (d.art) p += `,"bg":"${json(d.art, false)}"`;
  else if (!d.paused) p += `,"p":"${json(u.image, false)}"`;
  if (d.paused) p += ',"x":1';
  else p += `,"pv":${d.preview},"m":[` +
            d.marks.map(m => `[${m[0]},"${json(m[1], false)}","${m[2]}"]`).join(',') + ']';
  o += `<script id="rk-data" type="application/json">${p}}</script>\n</head><body>\n`;
  const sized = d.w > 0 && d.h > 0;
  o += `<main id="rk" style="--w:${sized ? d.w : 16};--h:${sized ? d.h : 9}">\n`;
  if (!d.paused)
    o += `<video src="${html(u.video)}" poster="${I}" width="${d.w}" height="${d.h}" controls playsinline ` +
         'preload="metadata"></video>\n';
  o += `<h1>${html(heading)}</h1>\n`;
  if (d.paused) o += "<p>This clip isn't playing right now.</p>\n";
  return o + '</main>\n</body></html>\n';
}
