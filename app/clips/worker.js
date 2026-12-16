// Rekodr's clip pages, on the player's own Cloudflare account: the app deploys this Worker as "rekodr" with the
// player's private bucket bound as BUCKET, so links are https://rekodr.<their subdomain>.workers.dev/<id> (or their
// own domain). /<id> is a clip's page, which the Worker builds itself from the clip's data (rekodr/<id>/page.json,
// the app's r2_page_data), with Rekodr's player (/player.js, the module player.txt the app uploads from
// r2_player_js). No page or script from the bucket is ever passed on: every field of the data is checked and
// escaped, and the page allows only this Worker's scripts. The clip, its small copy and its picture
// (/<id>/clip.mp4, social.mp4, thumb.jpg) answer with a redirect to a signed link to rekodr/<id>/ in the bucket, so
// a view is one request here and the files come straight from the bucket; ?dl=1 makes the clip a download. While
// the clip is still uploading (the data's `coming`, its small copy up first), the page plays the small copy, says
// so, and is kept nowhere; the player asks /<id>/state until the clip is there and switches to it where the viewer
// is. When the clip didn't finish uploading (`lost`), the page plays the small copy and says that. Nothing
// else in the bucket is reachable. The links are signed with the bucket's S3 keys (S3_ID and S3_SECRET, secrets the
// app sets, with ACCOUNT and BUCKET_NAME). /_check names this code: its version and the formats it reads.
// On Workers' free plan, each request but /_check is counted for its UTC day in a Durable Object (DayCount, bound as
// COUNT; the app binds it only there, as each count is a request); past DAY_CAP in a day, the Worker answers them
// with a short "resting" reply until the next UTC day and doesn't read the bucket. The one other thing stored is
// Discord's fetches of a clip in its first WATCH seconds (noteDiscord), which the app reads back and deletes.

import PLAYER from './player.txt';

const WORKER_VERSION = '1.2.2';     // this code's version (x.y.z, as the update feed's), for /_check
const FORMAT = 1;                   // page.json's format: this one and the one before are read in full, others as
                                    // a plain page with the video and its title
const DATA_HOLD = 120;              // seconds a page's data is kept, so a renamed or paused clip's page shows it soon
const SIGNED_FOR = 6 * 3600;        // seconds a signed link works; signed on the hour, so it has 5 to 6 hours left
const REDIRECT_HOLD = 3000;         // seconds a browser may keep a redirect, well inside the link's time
const DATA_MAX = 256 * 1024;        // the largest page data read
const CARD_MAX = 3000;              // Discord's limit on a card's JSON
const ACCENT_DEFAULT = 0x00897b;
const LOGO_EMOJI = '<:rekodr:1575548227070201897>';
const HOME_URL = 'https://github.com/CalvBot/Rekodr';
const DAY_CAP = 90000;              // requests in a UTC day before the Worker rests: under Workers' free 100,000 a
                                    // day, which every Worker on the account shares (the app turns the address off
                                    // at 80,000 for the whole account, when it runs)
const COUNT_SAVE = 25;              // the day's count is saved every this many requests
const WATCH = 600;                  // seconds after a clip's upload that Discord's fetches of it are noted
const NOTE_MAX = 8;                 // notes a file takes, and the most one copy of the Worker writes per file

const PAGE = /^\/([A-Za-z0-9]{16})(?:\/(clip\.mp4|social\.mp4|thumb\.jpg|state))?$/;
const TEST = /^\/(test-[A-Za-z0-9]{1,64}\.txt)$/; // setup's check, never kept

// The page's one inline script shows the plain page if the player never loads; the policy allows it by its hash.
// Video and pictures come from the bucket's own address, where the redirects lead; the player asks this Worker for
// /<id>/state.
const SHOW = "setTimeout(function(){document.documentElement.classList.remove('rk')},3000)";
const policy = (env, full) => "default-src 'none'; " +
  (full ? "script-src 'self' 'sha256-IyhiAUmWUnbRHtAm1/KCGIzW8HH0tqHqNfXns1k6nnQ='; font-src data:; " +
          "connect-src 'self'; " : '') +
  `style-src 'unsafe-inline'; img-src 'self' https://${bucketHost(env)}${full ? ' data: https://cdn.discordapp.com' : ''}; ` +
  `media-src 'self' https://${bucketHost(env)}; base-uri 'none'; form-action 'none'; frame-ancestors 'none'`;
const bucketHost = env => `${env.ACCOUNT}.r2.cloudflarestorage.com`;

export default {
  async fetch(request, env, ctx) {
    if (request.method !== 'GET' && request.method !== 'HEAD')
      return new Response(null, { status: 405, headers: { Allow: 'GET, HEAD' } });
    const url = new URL(request.url);
    const cache = url.hostname.endsWith('.workers.dev') ? null : caches.default;
    if (url.pathname === '/_check')
      return reply(request, new Response(JSON.stringify({ rekodr: 'clips', version: WORKER_VERSION,
                                                          formats: [FORMAT - 1, FORMAT] }), { headers: {
        'Content-Type': 'application/json', 'Cache-Control': 'no-store', 'X-Content-Type-Options': 'nosniff' } }));
    if (await resting(env)) return rest(request);
    if (url.pathname === '/player.js')
      return reply(request, new Response(PLAYER, { headers: {
        'Content-Type': 'text/javascript; charset=utf-8', 'Cache-Control': 'public, max-age=300',
        'X-Content-Type-Options': 'nosniff' } }));
    const test = TEST.exec(url.pathname);
    if (test) return reply(request, await file(env, `rekodr/${test[1]}`, 'text/plain; charset=utf-8'));
    const m = PAGE.exec(url.pathname);
    if (!m) return new Response(null, { status: 404 });
    const [, id, name] = m;
    const base = `${url.origin}/${id}`;
    const discord = /Discordbot/i.test(request.headers.get('User-Agent') || '');
    const asked = Date.now();
    if (!name) {
      const res = await page(env, cache, ctx, `rekodr/${id}/page.json`, base);
      if (discord) ctx.waitUntil(noteDiscord(env, id, 'page', String(res.status), asked).catch(() => {}));
      return reply(request, res);
    }
    if (name === 'state') return reply(request, await state(env, id));
    if (discord) ctx.waitUntil(noteDiscord(env, id, name, '', asked).catch(() => {}));
    if (!env.S3_ID || !env.S3_SECRET || !env.ACCOUNT || !env.BUCKET_NAME) return new Response(null, { status: 503 });
    const dl = { 'response-content-disposition': 'attachment; filename="clip.mp4"' };
    const extra = url.searchParams.has('dl') && name !== 'thumb.jpg' ? dl : {};
    const to = await presign({ host: bucketHost(env), path: `/${env.BUCKET_NAME}/rekodr/${id}/${name}`, region: 'auto',
                               id: env.S3_ID, secret: env.S3_SECRET, time: Math.floor(Date.now() / 3600000) * 3600000,
                               expires: SIGNED_FOR, query: extra });
    return new Response(null, { status: 302, headers: {
      Location: to, 'Cache-Control': `private, max-age=${REDIRECT_HOLD}`, 'Referrer-Policy': 'no-referrer' } });
  },
};

// Whether this request is past the day's cap: it counts it in DayCount. Once past, this copy of the Worker answers
// the rest of the day without asking. Counting that fails lets the request through: Workers' own limit still holds.
let rested = { count: null, day: '' };
async function resting(env) {
  if (!env.COUNT) return false;
  const day = new Date().toISOString().slice(0, 10);
  if (rested.count === env.COUNT && rested.day === day) return true;
  let n = 0;
  try {
    const r = await env.COUNT.get(env.COUNT.idFromName('day')).fetch(`https://count/${day}`);
    n = parseInt(await r.text(), 10) || 0;
  } catch {
    return false;
  }
  if (n <= DAY_CAP) return false;
  rested = { count: env.COUNT, day };
  return true;
}

// The reply past the cap: 503 until the next UTC day.
function rest(request) {
  const now = Date.now(), next = (Math.floor(now / 86400000) + 1) * 86400000;
  return reply(request, new Response('Clip pages are resting until 00:00 UTC.\n', { status: 503, headers: {
    'Content-Type': 'text/plain; charset=utf-8', 'Retry-After': String(Math.ceil((next - now) / 1000)),
    'Cache-Control': 'no-store', 'X-Content-Type-Options': 'nosniff' } }));
}

// The day's request count, one object for the Worker: each request to https://count/<UTC day> adds one and answers
// the day's count so far. It's kept in memory and saved every COUNT_SAVE, so a restart loses fewer than that.
export class DayCount {
  constructor(state) {
    this.state = state;
    this.day = '';
    this.n = 0;
  }

  async fetch(request) {
    const day = new URL(request.url).pathname.slice(1);
    if (day !== this.day) {
      const kept = await this.state.storage.get('day');
      this.day = day;
      this.n = kept && kept.day === day ? kept.n : 0;
    }
    this.n++;
    if (this.n % COUNT_SAVE === 0) await this.state.storage.put('day', { day, n: this.n });
    return new Response(String(this.n));
  }
}

// A file from the bucket at `path`, whole, through the binding.
async function file(env, path, type) {
  const obj = await env.BUCKET.get(path);
  if (!obj) return new Response(null, { status: 404, headers: { 'Cache-Control': 'no-store' } });
  return new Response(obj.body, { headers: {
    'Content-Type': type, 'Content-Length': String(obj.size), ETag: obj.httpEtag, 'Cache-Control': 'no-store',
    'X-Content-Type-Options': 'nosniff' } });
}

// Discord's fetches of a clip just uploaded, for the app to see whether its card could load: each one adds a line
// "<unix ms> <what it found>" to rekodr/<id>/discord-<page|clip|social|thumb>.txt, the page's HTTP status, or a
// file's "there <bytes>" or "missing" as the bucket had it then. Only Discordbot's requests, only while the clip
// (rekodr/<id>/clip.mp4) is under WATCH seconds old, and at most NOTE_MAX lines a file: once it has them, it isn't
// written again, whichever copy of the Worker answers, so requests that only claim to be Discord's cost at most
// NOTE_MAX writes a file. Each copy also stops asking after NOTE_MAX. Notes are written as Standard storage, the
// only class with R2's free tier, whatever the bucket's default is. The app reads and deletes them
// (r2_run_discord).
const noted = new Map();
async function noteDiscord(env, id, what, status, at) {
  const k = `${id}/${what}`, n = noted.get(k) || 0;
  if (n >= NOTE_MAX) return;
  if (noted.size > 1000) noted.clear();
  noted.set(k, n + 1);
  const clip = await env.BUCKET.head(`rekodr/${id}/clip.mp4`);
  if (!clip || at - clip.uploaded.getTime() > WATCH * 1000) return;
  if (!status) {
    const f = what === 'clip.mp4' ? clip : await env.BUCKET.head(`rekodr/${id}/${what}`);
    status = f ? `there ${f.size}` : 'missing';
  }
  const key = `rekodr/${id}/discord-${what.replace(/\..*/, '')}.txt`;
  const old = await env.BUCKET.get(key);
  const lines = (old ? await old.text() : '').split('\n').filter(Boolean);
  if (lines.length >= NOTE_MAX) return;
  lines.push(`${at} ${status}`);
  await env.BUCKET.put(key, lines.join('\n') + '\n', { storageClass: 'Standard' });
}

// S3's encoding of a URL part: everything but letters, digits and -._~ as %XX.
const s3enc = t => encodeURIComponent(t).replace(/[!'()*]/g, c => '%' + c.charCodeAt(0).toString(16).toUpperCase());
const hex = b => [...new Uint8Array(b)].map(x => x.toString(16).padStart(2, '0')).join('');
const te = new TextEncoder();
async function hmac(key, text) {
  const k = await crypto.subtle.importKey('raw', typeof key === 'string' ? te.encode(key) : key,
                                          { name: 'HMAC', hash: 'SHA-256' }, false, ['sign']);
  return crypto.subtle.sign('HMAC', k, te.encode(text));
}

// A signed GET link (AWS Signature Version 4, in the query) to `path` on `host`, made at `time` (ms) and working for
// `expires` seconds, with `query`'s parameters too.
async function presign({ host, path, region, id, secret, time, expires, query = {} }) {
  const at = new Date(time).toISOString().replace(/[-:]|\.\d{3}/g, '');
  const scope = `${at.slice(0, 8)}/${region}/s3/aws4_request`;
  const params = { ...query, 'X-Amz-Algorithm': 'AWS4-HMAC-SHA256', 'X-Amz-Credential': `${id}/${scope}`,
                   'X-Amz-Date': at, 'X-Amz-Expires': String(expires), 'X-Amz-SignedHeaders': 'host' };
  const q = Object.keys(params).sort().map(k => `${s3enc(k)}=${s3enc(params[k])}`).join('&');
  const uri = path.split('/').map(s3enc).join('/');
  const request = `GET\n${uri}\n${q}\nhost:${host}\n\nhost\nUNSIGNED-PAYLOAD`;
  const toSign = `AWS4-HMAC-SHA256\n${at}\n${scope}\n${hex(await crypto.subtle.digest('SHA-256', te.encode(request)))}`;
  let key = await hmac('AWS4' + secret, at.slice(0, 8));
  for (const part of [region, 's3', 'aws4_request']) key = await hmac(key, part);
  return `https://${host}${uri}?${q}&X-Amz-Signature=${hex(await hmac(key, toSign))}`;
}

function reply(request, res) {
  if (request.method !== 'HEAD') return res;
  if (res.body) res.body.cancel();
  return new Response(null, { status: res.status, headers: res.headers });
}

// A clip's page at `base`, built from its data at `path` (kept DATA_HOLD seconds in `cache` when there is one, but
// not while its clip is coming).
async function page(env, cache, ctx, path, base) {
  const key = `${base}/page.json`;
  let text = '';
  const hit = cache && await cache.match(new Request(key));
  if (hit) text = await hit.text();
  else {
    const obj = await env.BUCKET.get(path);
    if (!obj) return new Response(null, { status: 404, headers: { 'Cache-Control': 'no-store' } });
    if (obj.size > DATA_MAX) {
      obj.body.cancel();
      return new Response(null, { status: 502 });
    }
    text = await obj.text();
  }
  let raw;
  try {
    raw = JSON.parse(text);
  } catch {
    return new Response(null, { status: 502 });
  }
  const d = data(raw);
  if (!d) return new Response(null, { status: 502 });
  if (cache && !hit && !d.coming)
    ctx.waitUntil(cache.put(key, new Response(text, { headers: { 'Content-Type': 'application/json',
                                                                 'Cache-Control': `public, max-age=${DATA_HOLD}` } })));
  const full = d.format === FORMAT || d.format === FORMAT - 1;
  return new Response(full ? pageHtml(d, base) : plainHtml(d, base), { headers: {
    'Content-Type': 'text/html; charset=utf-8',
    'Cache-Control': cache && !d.coming ? 'public, max-age=60' : 'no-store',
    'Content-Security-Policy': policy(env, full),
    'X-Content-Type-Options': 'nosniff',
    'Referrer-Policy': 'no-referrer',
  } });
}

// Whether a clip's file is still uploading (`coming`) or didn't finish (`lost`), from its data, never kept: what the
// player of a page whose clip is coming asks until the clip is there.
async function state(env, id) {
  const obj = await env.BUCKET.get(`rekodr/${id}/page.json`);
  if (!obj) return new Response(null, { status: 404, headers: { 'Cache-Control': 'no-store' } });
  let d = 0;
  if (obj.size <= DATA_MAX) {
    try {
      d = data(JSON.parse(await obj.text()));
    } catch {}
  } else obj.body.cancel();
  if (!d) return new Response(null, { status: 502, headers: { 'Cache-Control': 'no-store' } });
  return new Response(JSON.stringify({ coming: d.coming, lost: d.lost }), { headers: {
    'Content-Type': 'application/json', 'Cache-Control': 'no-store', 'X-Content-Type-Options': 'nosniff' } });
}

// The page for data in a format this Worker doesn't read in full: the clip and its title, or that it's paused.
function plainHtml(d, base) {
  const q = d.version > 1 ? `?v=${d.version}` : '';
  const T = html(d.title);
  let o = '<!doctype html>\n<html lang="en"><head><meta charset="utf-8">\n' +
    '<meta name="viewport" content="width=device-width,initial-scale=1">\n' +
    `<meta name="robots" content="noindex">\n<title>${T}</title>\n` +
    '<style>html{background:#0a0a0a;color:#f2f2f2;font:14px/1.5 system-ui,sans-serif}body{margin:0;padding:24px}' +
    'video{display:block;max-width:100%;height:auto}</style>\n</head><body>\n';
  if (!d.paused) o += `<video src="${html(`${base}/clip.mp4${q}`)}" controls playsinline preload="metadata"></video>\n`;
  o += `<h1>${T}</h1>\n`;
  if (d.paused) o += "<p>This clip isn't playing right now.</p>\n";
  return o + '</body></html>\n';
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
    format: int(raw.format, 0, 999999, 0),
    version: int(raw.version, 1, 999999, 1),
    social: int(raw.social, -1, 1, -1),
    paused: raw.paused === true,
    coming: raw.coming === true,
    lost: raw.lost === true && raw.coming !== true,
    len: num(raw.len, 1e6),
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
// and doesn't play it. While the clip is coming, or when it didn't finish uploading, it plays the small copy, with a
// line saying so; the player's data says which (u, lo) and, for a small copy shorter than the clip, the clip's
// length (c).
function pageHtml(d, base) {
  const q = d.version > 1 ? `?v=${d.version}` : '';
  const u = { page: base + q, video: `${base}/clip.mp4${q}`, image: `${base}/thumb.jpg${q}` };
  u.embed = d.social === 1 ? `${base}/social.mp4${q}` : d.social === 0 ? u.video : '';
  const small = (d.coming || d.lost) && d.social === 1;
  const play = small ? u.embed : u.video;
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
  else if (small && d.coming) p += `,"u":1${d.preview > 0 && d.len > d.preview ? `,"c":${d.len}` : ''}`;
  else if (small) p += ',"lo":1';
  if (!d.paused) p += `,"pv":${d.preview},"m":[` +
            d.marks.map(m => `[${m[0]},"${json(m[1], false)}","${m[2]}"]`).join(',') + ']';
  o += `<script id="rk-data" type="application/json">${p}}</script>\n</head><body>\n`;
  const sized = d.w > 0 && d.h > 0;
  o += `<main id="rk" style="--w:${sized ? d.w : 16};--h:${sized ? d.h : 9}">\n`;
  if (!d.paused)
    o += `<video src="${html(play)}" poster="${I}" width="${d.w}" height="${d.h}" controls playsinline ` +
         'preload="metadata"></video>\n';
  o += `<h1>${html(heading)}</h1>\n`;
  if (d.paused) o += "<p>This clip isn't playing right now.</p>\n";
  o += '</main>\n';
  if (small && !d.paused)
    o += `<p style="opacity:.7;text-align:center">A smaller copy: the full clip ${d.coming ? 'is still uploading'
         : "didn't finish uploading"}.</p>\n`;
  return o + '</body></html>\n';
}
