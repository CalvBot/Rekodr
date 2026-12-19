// Rekodr's clip pages, on the player's own Cloudflare account: the app deploys this Worker as "rekodr" with the
// player's private bucket bound as BUCKET, so links are https://rekodr.<their subdomain>.workers.dev/<id> (or their
// own domain). /<id> is a clip's page, which the Worker builds itself from the clip's data (rekodr/<id>/page.json,
// the app's r2_page_data), with Rekodr's player (/player.js, the module player.txt the app uploads from
// r2_player_js). No page or script from the bucket is ever passed on: every field of the data is checked and
// escaped, and the page allows only this Worker's scripts. The clip, its small copy and its picture
// (/<id>/clip.mp4, social.mp4, thumb.jpg) are streamed from rekodr/<id>/ in the bucket through the binding, one
// byte range at a time when the player seeks, so no bucket key exists anywhere and every read is a request here;
// ?dl=1 makes the clip a download. A paused clip (the app leaves rekodr/<id>/paused beside its files) answers 404
// for them instead, and its page doesn't play it. While the clip is still uploading (the data's `coming`, its small
// copy up first), the page plays the small copy, says so, and is kept nowhere; the player asks /<id>/state until the
// clip is there and switches to it where the viewer is. When the clip didn't finish uploading (`lost`), the page
// plays the small copy and says that. Nothing else in the bucket is reachable. /_check names this code: its version
// and the formats it reads.
// On Workers' free plan, each request but /_check is counted for its UTC day in a Durable Object (DayCount, bound as
// COUNT; the app binds it only there, as each count is a request); past DAY_CAP in a day, the Worker answers them
// with a short "resting" reply until the next UTC day and doesn't read the bucket. The one other thing stored is
// Discord's fetches of a clip in its first WATCH seconds (noteDiscord), which the app reads back and deletes.
// The app writes the bucket only through this Worker (/_s3/, at the end), which keeps it under the free tier.
// Every WATCH_EVERY minutes a Cron Trigger (watch) reads the account's R2 and Workers numbers and its billing with
// CF_READ, a read-only token kept as a secret, and hands them to the Gate. The Gate stops uploads and views at the
// first new charge (until the app resumes it), near the month's free reads or past today's share of them, and
// /_status tells the app all of it, with the Gate's last decisions. While views are stopped, nothing of a clip is
// read: its page, its state and setup's test file answer with a short 503 (closed), its files with 404.

import PLAYER from './player.txt';

const WORKER_VERSION = '1.3.0';     // this code's version (x.y.z, as the update feed's), for /_check
const FORMAT = 1;                   // page.json's format: this one and the one before are read in full, others as
                                    // a plain page with the video and its title
const DATA_HOLD = 120;              // seconds a page's data is kept, so a renamed or paused clip's page shows it soon
const MEDIA_HOLD = 60;              // seconds a browser may keep a clip's file, so a pause shows soon
const DATA_MAX = 256 * 1024;        // the largest page data read
const CARD_MAX = 3000;              // Discord's limit on a card's JSON
const ACCENT_DEFAULT = 0x00897b;
const LOGO_EMOJI = '<:rekodr:1575548227070201897>';
const HOME_URL = 'https://github.com/CalvBot/Rekodr';
const DAY_CAP = 90000;              // requests in a UTC day before the Worker rests: under Workers' free 100,000 a
                                    // day, which every Worker on the account shares
const PAUSED_HOLD = 60;             // seconds a copy of the Worker keeps what it read of a clip's pause
const COUNT_SAVE = 25;              // the day's count is saved every this many requests
const WATCH = 600;                  // seconds after a clip's upload that Discord's fetches of it are noted
const NOTE_MAX = 8;                 // notes a file takes, and the most one copy of the Worker writes per file

const PAGE = /^\/([A-Za-z0-9]{16})(?:\/(clip\.mp4|social\.mp4|thumb\.jpg|state))?$/;
const TEST = /^\/(test-[A-Za-z0-9]{1,64}\.txt)$/; // setup's check, never kept

// The page's one inline script shows the plain page if the player never loads; the policy allows it by its hash.
// Video and pictures come from this Worker too, and the player asks it for /<id>/state.
const SHOW = "setTimeout(function(){document.documentElement.classList.remove('rk')},3000)";
const policy = (env, full) => "default-src 'none'; " +
  (full ? "script-src 'self' 'sha256-IyhiAUmWUnbRHtAm1/KCGIzW8HH0tqHqNfXns1k6nnQ='; font-src data:; " +
          "connect-src 'self'; " : '') +
  `style-src 'unsafe-inline'; img-src 'self'${full ? ' data: https://cdn.discordapp.com' : ''}; ` +
  "media-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'";

export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    if (url.pathname.startsWith('/_s3/')) return (await resting(env)) ? rest(request) : s3(request, env, url);
    if (url.pathname === '/_join') return (await resting(env)) ? rest(request) : join(request, env);
    const keysAt = KEYS_PATH.exec(url.pathname);
    if (keysAt) return (await resting(env)) ? rest(request) : keys(request, env, keysAt[1]);
    if (url.pathname === '/_status') return (await resting(env)) ? rest(request) : status(request, env, url);
    if (request.method !== 'GET' && request.method !== 'HEAD')
      return new Response(null, { status: 405, headers: { Allow: 'GET, HEAD' } });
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
    const test = TEST.exec(url.pathname), m = PAGE.exec(url.pathname);
    if (!test && !m) return new Response(null, { status: 404 });
    // Asked before anything below reads the bucket
    if (await stopped(env))
      return m && m[2] && m[2] !== 'state'
        ? new Response(null, { status: 404, headers: { 'Cache-Control': 'no-store' } }) : closed(request);
    if (test) return reply(request, await file(env, `rekodr/${test[1]}`, 'text/plain; charset=utf-8'));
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
    if (await paused(env, id))
      return new Response(null, { status: 404, headers: { 'Cache-Control': 'no-store' } });
    return media(request, env, `rekodr/${id}/${name}`, url.searchParams.has('dl') && name !== 'thumb.jpg');
  },

  async scheduled(event, env, ctx) {
    ctx.waitUntil(watch(env).catch(() => {}));
  },
};

// Whether a clip is paused: rekodr/<id>/paused is in the bucket. Each copy of the Worker keeps the answer
// PAUSED_HOLD seconds, so a pause or resume shows within that.
const pausedSeen = new Map();
async function paused(env, id) {
  const now = Date.now(), seen = pausedSeen.get(id);
  if (seen && now - seen.at < PAUSED_HOLD * 1000) return seen.on;
  const on = !!(await env.BUCKET.head(`rekodr/${id}/paused`));
  if (pausedSeen.size > 1000) pausedSeen.clear();
  pausedSeen.set(id, { on, at: now });
  return on;
}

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

// The reply while views are stopped (stopped): 503, so a clip isn't taken as gone.
function closed(request) {
  return reply(request, new Response("Clip pages are stopped for now.\n", { status: 503, headers: {
    'Content-Type': 'text/plain; charset=utf-8', 'Cache-Control': 'no-store', 'X-Content-Type-Options': 'nosniff' } }));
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

const te = new TextEncoder();

// A clip's file at `key`, streamed from the bucket: the byte range a Range header asks for (206), else the whole
// file. `dl` makes it a download.
async function media(request, env, key, dl) {
  const range = request.headers.has('Range');
  const obj = request.method === 'HEAD' ? await env.BUCKET.head(key)
    : await env.BUCKET.get(key, range ? { range: request.headers } : {});
  if (!obj) return new Response(null, { status: 404, headers: { 'Cache-Control': 'no-store' } });
  const headers = {
    'Content-Type': key.endsWith('.jpg') ? 'image/jpeg' : 'video/mp4', 'Accept-Ranges': 'bytes', ETag: obj.httpEtag,
    'Cache-Control': `private, max-age=${MEDIA_HOLD}`, 'X-Content-Type-Options': 'nosniff' };
  if (dl) headers['Content-Disposition'] = 'attachment; filename="clip.mp4"';
  const part = obj.range && obj.body ? obj.range : null;
  if (part && (part.offset !== undefined || part.suffix !== undefined)) {
    const start = part.suffix !== undefined ? Math.max(0, obj.size - part.suffix) : part.offset;
    const length = part.suffix !== undefined ? obj.size - start
      : part.length !== undefined ? part.length : obj.size - start;
    headers['Content-Range'] = `bytes ${start}-${start + length - 1}/${obj.size}`;
    headers['Content-Length'] = String(length);
    return new Response(obj.body, { status: 206, headers });
  }
  headers['Content-Length'] = String(obj.size);
  return new Response(obj.body || null, { headers });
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

// The app's way into the bucket. The Worker is the only thing that writes it: the app holds no bucket key, only
// its PC's upload key, and sends each change here as /_s3/<key> with that key as a bearer (Authorization: Bearer
// <key>), and Rekodr-Api: <its API version>. The requests are the few S3 calls the app makes, answered in S3's
// shapes: GET ?list-type=2 lists the bucket, GET ?uploads= its unfinished uploads, GET/PUT/DELETE a file, POST
// ?uploads= starts an upload in parts (with x-rekodr-size, the file's whole size), PUT ?partNumber=&uploadId=
// sends a part, POST ?uploadId= finishes one and DELETE ?uploadId= drops it. Every file is written as Standard
// storage, the only class with R2's free tier. Only keys under rekodr/ and the app's upload lock are reachable.
// A request without a key the Gate holds, or any other, gets an empty 404, like any unknown address; an app whose
// API version is below API's gets 426 with the S3 error RekodrUpdate.
//
// Each PC has its own upload key, which the Gate keeps as its SHA-256 (keys, at most KEYS_MAX). A PC gets one from
// POST /_join, sent with a Cloudflare sign-in's access token as the bearer and {name, old} as its body: the Worker
// asks Cloudflare for its own account (GET /accounts/<ACCOUNT>) with that token, and only when Cloudflare shows it
// answers {key, id} with a new random key; the key with SHA-256 `old` (the PC's key before) goes. GET /_keys
// lists the keys ({keys: [{id, name, at, used, me}]}, `used` the last UTC day one was used) and DELETE
// /_keys/<id> drops one, /_keys/me the caller's own, both with an upload key as the bearer. Their refusals are
// those of /_s3/, with JSON {"update":"Rekodr"} for 426. A key not used for KEY_IDLE days goes, so a PC that
// went without dropping its key (uninstalled offline) doesn't keep one.
//
// Each write first asks the Gate (a Durable Object, bound as GATE) for room. The Gate keeps what the bucket holds
// (listed whole when it doesn't know, and again each UTC day), the unfinished uploads with the size each was
// started with, and the month's write calls. A write that would take the bucket past CAP_BYTES
// (set by the app from what the account's other buckets hold, never above HARD_CAP) first makes room: the oldest
// links (rekodr/<id>/, aged by their clip) are deleted whole until it fits, never the link being written or one
// with an upload going on, and none at all when that still wouldn't be enough. Only links the Gate wrote itself
// can go: it keeps their ids, and anything else in the bucket stays whatever room it takes. The links deleted
// are named in the answer (<RekodrRemoved>id,id</RekodrRemoved>), so the app marks them removed. A write past the
// month's WRITES_CAP, past the day's share of it (dayAllowed), or one there's no room for, is refused. Room is
// taken before the bytes are sent, so two uploads at once, from two PCs too, can't together pass the cap, and a
// part can't carry more than its upload was started with.

const HARD_CAP = 9.9e9;             // bytes: R2's free 10 GB (taken as 10^9, the smaller reading), less 0.1 GB for
                                    // object metadata and anything written since the Gate last listed the bucket
const WRITES_CAP = 900000;          // write calls (R2's Class A) in a UTC month: 90% of the free million
// The day's share of a month's allowance `line`, `start` of it used when the UTC day began, at time `now` (ms): what
// is left spread over the days left in the UTC month, this one included. A month on or under an even pace may use
// up to 3 days' shares today. Returns the most that may be used by the end of today, never above `line`.
export function dayAllowed(line, start, now) {
  const d = new Date(now), mday = d.getUTCDate();
  const mdays = new Date(Date.UTC(d.getUTCFullYear(), d.getUTCMonth() + 1, 0)).getUTCDate();
  const left = line - start;
  if (left <= 0) return line;
  const share = left / (mdays - mday + 1);
  const even = line * (mday - 1) / mdays;
  return Math.min(line, start + Math.floor(start <= even ? 3 * share : share));
}

const PART_MAX = 96 * 1048576;      // the largest part or single file: under Workers' 100 MB request body
const STALE = 6 * 3600 * 1000;      // ms after which an unfinished upload is dropped and its room given back
const LOCK_KEY = '.rekodr-lock';
const LINK = /^rekodr\/([A-Za-z0-9]{16})\//; // a link's files: rekodr/<id>/...
const S3_PATH = /^\/_s3\/((?:rekodr\/(?!.*\.\.)[A-Za-z0-9._\/-]{1,200})|\.rekodr-lock)?$/;

const xml = s => s.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
const s3err = (status, code) => new Response(`<?xml version="1.0" encoding="UTF-8"?><Error><Code>${code}</Code>` +
                                              '</Error>', { status, headers: { 'Content-Type': 'application/xml' } });
const XML = body => new Response('<?xml version="1.0" encoding="UTF-8"?>' + body,
                                 { headers: { 'Content-Type': 'application/xml' } });

const INNER = new Set(['join', 'watch', 'state']); // Gate steps that come with no upload key
const LOGGED = new Set(['join', 'drop', 'put', 'start', 'finished', 'delete', 'resume']); // kept in the Gate's log
const API = [1];                    // the app API versions this Worker takes (the last 3 at most)
const KEYS_MAX = 16;                // upload keys, one a PC
const KEY_IDLE = 90;                // days after which a key not used since is dropped (a PC gone without a word)
const KEYS_PATH = /^\/_keys(?:\/([0-9a-f]{16}|me))?$/;

const hexOf = b => [...new Uint8Array(b)].map(x => x.toString(16).padStart(2, '0')).join('');
const sha = async t => hexOf(await crypto.subtle.digest('SHA-256', te.encode(t)));

// Who is asking: the SHA-256 of the upload key in `request`'s bearer ('' when it carries none) and its app's API
// version (Rekodr-Api). The Gate says whether it takes them.
async function caller(request) {
  const got = /^Bearer ([0-9a-f]{64})$/.exec(request.headers.get('Authorization') || '');
  return { kh: got ? await sha(got[1]) : '', api: Number(request.headers.get('Rekodr-Api')) };
}

// Asks the Gate for `who` (caller): `op` and its fields; answers its JSON ({ ok } or { ok: false, why }).
async function gate(env, op, fields, who) {
  const r = await env.GATE.get(env.GATE.idFromName('gate')).fetch('https://gate/', {
    method: 'POST', body: JSON.stringify({ op, ...fields, kh: who.kh, api: who.api }) });
  return r.json();
}

// Why the Gate said no, as an S3 error the app shows (r2_why): an unknown key is an empty 404.
const refused = g => g.why === 'key' ? new Response(null, { status: 404 }) : g.why === 'update' ?
  s3err(426, 'RekodrUpdate') : s3err(g.why === 'busy' ? 503 : 507, { room: 'RekodrBucketFull',
                                                                     writes: 'RekodrWritesFull',
                                                                     today: 'RekodrDayShare', size: 'RekodrTooBig',
                                                                     charged: 'RekodrCharged',
                                                                     reads: 'RekodrReadsFull',
                                                                     readsToday: 'RekodrDayShare',
                                                                     busy: 'SlowDown' }[g.why] || 'RekodrRefused');

const jsonReply = (body, status = 200) => new Response(JSON.stringify(body), { status, headers: {
  'Content-Type': 'application/json', 'Cache-Control': 'no-store', 'X-Content-Type-Options': 'nosniff' } });
// The Gate's refusals for /_join and /_keys
const keyRefused = g => g.why === 'key' ? new Response(null, { status: 404 }) :
  g.why === 'update' ? jsonReply({ update: 'Rekodr' }, 426) : jsonReply({ why: g.why || 'busy' }, 503);

// POST /_join: a new upload key for a PC whose sign-in reaches this Worker's account.
async function join(request, env) {
  const none = new Response(null, { status: 404 });
  const auth = request.headers.get('Authorization') || '';
  if (request.method !== 'POST' || !env.GATE || !env.ACCOUNT || !/^Bearer [!-~]{20,4096}$/.test(auth) ||
      Number(request.headers.get('Content-Length')) > 4096) return none;
  let body;
  try {
    body = JSON.parse(await request.text());
  } catch {
    return none;
  }
  let mine = false;
  try {
    const r = await fetch(`https://api.cloudflare.com/client/v4/accounts/${env.ACCOUNT}`,
                          { headers: { Authorization: auth } });
    mine = r.ok && (await r.json()).success === true;
  } catch {}
  if (!mine) return none;
  const api = Number(request.headers.get('Rekodr-Api'));
  if (!(api >= API[0])) return jsonReply({ update: 'Rekodr' }, 426);
  const name = (typeof body?.name === 'string' ? body.name : '').replace(/[\u0000-\u001f\u007f]/g, '').slice(0, 64);
  const old = typeof body?.old === 'string' && /^[0-9a-f]{64}$/.test(body.old) ? body.old : '';
  const key = hexOf(crypto.getRandomValues(new Uint8Array(32)));
  const kh = await sha(key);
  const g = await gate(env, 'join', { name, old }, { kh, api });
  return g.ok ? jsonReply({ key, id: kh.slice(0, 16), bucket: env.BUCKET_NAME || '' }) : jsonReply({ why: g.why }, 507);
}

// GET /_keys lists the upload keys; DELETE /_keys/<id|me> drops one.
async function keys(request, env, which) {
  if (!env.GATE) return new Response(null, { status: 404 });
  const who = await caller(request);
  if (!who.kh) return new Response(null, { status: 404 });
  if (request.method === 'GET' && !which) {
    const g = await gate(env, 'keys', {}, who);
    return g.ok ? jsonReply({ keys: g.keys }) : keyRefused(g);
  }
  if (request.method === 'DELETE' && which) {
    const g = await gate(env, 'drop', { id: which }, who);
    return g.ok ? new Response(null, { status: 204 }) : keyRefused(g);
  }
  return new Response(null, { status: 404 });
}

// GET /_status: what the Gate knows, for the app's Options and its sharing (statusOf); ?reads=<n> sets the
// player's monthly reads limit. While the cron hasn't read anything yet (a Worker just set up), it reads once now.
// POST /_status {"resume":true} lifts a stop on charges, re-armed at today's amount.
async function status(request, env, url) {
  if (!env.GATE) return new Response(null, { status: 404 });
  const who = await caller(request);
  if (!who.kh) return new Response(null, { status: 404 });
  let g;
  const reads = Number(url.searchParams.get('reads')) || 0;
  if (request.method === 'GET') {
    g = await gate(env, 'status', { reads }, who);
    if (g.ok && env.CF_READ && !g.status.seenAt) {
      await watch(env).catch(() => {});
      g = await gate(env, 'status', { reads }, who);
    }
  }
  else if (request.method === 'POST') {
    let body;
    try {
      body = await request.json();
    } catch {}
    if (body?.resume !== true) return new Response(null, { status: 404 });
    g = await gate(env, 'resume', {}, who);
  } else return new Response(null, { status: 404 });
  return g.ok ? jsonReply(g.status) : keyRefused(g);
}

// Whether views are stopped (the Gate's stop). Each copy of the Worker keeps the answer PAUSED_HOLD seconds and then
// asks once, while other requests go by the last answer, so visits don't each cost a request to the Gate. A Gate that
// can't be asked leaves the last answer; with none yet, views go on.
let stopSeen = { on: false, at: 0, gate: null };
async function stopped(env) {
  if (!env.GATE) return false;
  if (stopSeen.gate === env.GATE && Date.now() - stopSeen.at < PAUSED_HOLD * 1000) return stopSeen.on;
  let on = false;
  if (stopSeen.gate === env.GATE) {
    on = stopSeen.on;
    stopSeen.at = Date.now();
  }
  try {
    on = !!(await gate(env, 'state', {}, {})).stop;
  } catch {}
  stopSeen = { on, at: Date.now(), gate: env.GATE };
  return on;
}

const WATCH_EVERY = 5;              // minutes between the cron's reads (the schedule the app sets: */5 * * * *)
const BILL_EVERY = 3600 * 1000;     // ms between billing reads: Cloudflare makes it once a day
const PLAN_EVERY = 86400 * 1000;    // ms between reads of the account's Workers plan
const CHARGE_STOP = 0.01;           // dollars: a new charge this size stops sharing
const READS_CAP = 9000000;          // the most the player's monthly reads limit may be: 90% of R2's free 10 million
const READS_DEFAULT = 8000000;
const LOG_MAX = 200;                // the Gate's decisions kept for /_status
const CLASS_A = new Set(['ListBuckets', 'PutBucket', 'ListObjects', 'PutObject', 'CopyObject',
  'CompleteMultipartUpload', 'CreateMultipartUpload', 'LifecycleStorageTierTransition', 'ListMultipartUploads',
  'UploadPart', 'UploadPartCopy', 'ListParts', 'PutBucketEncryption', 'PutBucketCors',
  'PutBucketLifecycleConfiguration']);
const CLASS_B = new Set(['HeadBucket', 'HeadObject', 'GetObject', 'UsageSummary', 'GetBucketEncryption',
  'GetBucketLocation', 'GetBucketCors', 'GetBucketLifecycleConfiguration']);
const PLAYS_MAX = 500;              // files whose plays /_status gives

// Cloudflare's API with the read-only token: the answer's JSON, or null.
async function cfRead(env, method, path, body) {
  const r = await fetch(`https://api.cloudflare.com/client/v4${path}`, { method, headers: {
    Authorization: `Bearer ${env.CF_READ}`, ...(body ? { 'Content-Type': 'application/json' } : {}) },
    body: body ? JSON.stringify(body) : undefined });
  return r.ok ? r.json() : null;
}

const WATCH_QUERY = 'query($a:string!,$b:string,$month:Time,$now:Time,$day:Time,$since:Time){viewer{accounts(' +
  'filter:{accountTag:$a}){' +
  'ops:r2OperationsAdaptiveGroups(limit:1000,filter:{datetime_geq:$month,datetime_leq:$now}){sum{requests} ' +
  'dimensions{actionType}} ' +
  'total:r2StorageAdaptiveGroups(limit:1000,filter:{datetime_geq:$month,datetime_leq:$now},orderBy:[datetime_DESC])' +
  '{max{payloadSize metadataSize} dimensions{bucketName}} ' +
  'workers:workersInvocationsAdaptive(limit:1000,filter:{datetime_geq:$day,datetime_leq:$now}){sum{requests} ' +
  'dimensions{scriptName}} ' +
  'month:r2OperationsAdaptiveGroups(limit:10000,filter:{datetime_geq:$month,datetime_leq:$now,bucketName:$b,' +
  'actionType:"GetObject"}){sum{requests} dimensions{objectName}} ' +
  'today:r2OperationsAdaptiveGroups(limit:10000,filter:{datetime_geq:$day,datetime_leq:$now,bucketName:$b,' +
  'actionType:"GetObject"}){sum{requests} dimensions{objectName}} ' +
  'day:r2OperationsAdaptiveGroups(limit:10000,filter:{datetime_geq:$since,datetime_leq:$now,bucketName:$b,' +
  'actionType:"GetObject"}){sum{requests} dimensions{objectName}}}}}';

// The analytics answer to WATCH_QUERY: the account's R2 reads and writes this month, what all its buckets hold
// (each bucket's newest count), the Workers' requests this UTC day (all, and this Worker's), and each of the
// bucket's files' plays (this month, this UTC day, the last 24 hours). Null when it has no data.
export function usageOf(j) {
  const a = j?.data?.viewer?.accounts?.[0];
  if (!a) return null;
  const u = { reads: 0, writes: 0, bytes: 0, requests: 0, rekodr: 0, plays: {} };
  for (const o of a.ops || []) {
    const n = o.sum?.requests || 0, t = o.dimensions?.actionType;
    if (CLASS_A.has(t)) u.writes += n;
    else if (CLASS_B.has(t)) u.reads += n;
  }
  const buckets = new Set();
  for (const t of a.total || []) {
    const b = t.dimensions?.bucketName;
    if (buckets.has(b)) continue;
    buckets.add(b);
    u.bytes += (t.max?.payloadSize || 0) + (t.max?.metadataSize || 0);
  }
  for (const w of a.workers || []) {
    u.requests += w.sum?.requests || 0;
    if (w.dimensions?.scriptName === 'rekodr') u.rekodr += w.sum?.requests || 0;
  }
  ['month', 'today', 'day'].forEach((list, i) => {
    for (const p of a[list] || []) {
      const k = p.dimensions?.objectName;
      if (!LINK.test(k || '') || (!u.plays[k] && Object.keys(u.plays).length >= PLAYS_MAX)) continue;
      (u.plays[k] ||= [0, 0, 0])[i] += p.sum?.requests || 0;
    }
  });
  return u;
}

// Billable Usage rows: what was charged, summed, and by product (ServiceName, else ServiceFamilyName), largest
// first. A row's BilledCost, its EffectiveCost when it has none.
export function chargesOf(j) {
  if (!Array.isArray(j?.result)) return null;
  const items = {};
  let amount = 0;
  for (const r of j.result) {
    const cost = Number(r.BilledCost ?? r.EffectiveCost) || 0;
    if (cost <= 0) continue;
    const what = String(r.ServiceName || r.ServiceFamilyName || 'Other').slice(0, 60);
    items[what] = (items[what] || 0) + cost;
    amount += cost;
  }
  return { amount, items: Object.entries(items).map(([what, cost]) => ({ what, cost })).sort((x, y) => y.cost - x.cost)
    .slice(0, 8) };
}

// The cron's read: analytics every run; billing every BILL_EVERY and the Workers plan every PLAN_EVERY, when the
// Gate says they're due. All of it goes to the Gate, which applies the stops.
export async function watch(env) {
  if (!env.GATE || !env.CF_READ || !env.ACCOUNT) return;
  const now = new Date(), iso = now.toISOString();
  const due = await gate(env, 'state', {}, {});
  const seen = usageOf(await cfRead(env, 'POST', '/graphql', { query: WATCH_QUERY, variables: {
    a: env.ACCOUNT, b: env.BUCKET_NAME || '', month: `${iso.slice(0, 7)}-01T00:00:00Z`, now: iso,
    day: `${iso.slice(0, 10)}T00:00:00Z`, since: new Date(now - 86400000).toISOString() } }).catch(() => null));
  let bill = null, paid = null;
  if (Date.now() - (due.billAt || 0) >= BILL_EVERY) {
    const from = new Date(now - 30 * 86400000).toISOString().slice(0, 10), to = iso.slice(0, 10);
    bill = chargesOf(await cfRead(env, 'GET', `/accounts/${env.ACCOUNT}/billable-usage?from=${from}&to=${to}`)
      .catch(() => null));
  }
  if (Date.now() - (due.planAt || 0) >= PLAN_EVERY) {
    const subs = await cfRead(env, 'GET', `/accounts/${env.ACCOUNT}/subscriptions`).catch(() => null);
    if (Array.isArray(subs?.result))
      paid = subs.result.some(s => /^workers/.test(s.rate_plan?.id || '') && !/free/.test(s.rate_plan.id));
  }
  await gate(env, 'watch', { seen, bill, paid }, {});
}

const httpMeta = request => {
  const m = {};
  const type = request.headers.get('Content-Type'), disp = request.headers.get('Content-Disposition');
  if (type) m.contentType = type;
  if (disp) m.contentDisposition = disp;
  return m;
};

async function s3(request, env, url) {
  const m = S3_PATH.exec(url.pathname);
  const who = await caller(request);
  if (!m || !env.GATE || !who.kh) return new Response(null, { status: 404 });
  const key = m[1] || '', q = url.searchParams, method = request.method;
  if (!key) {
    if (method === 'GET' && q.get('list-type') === '2') return list(env, q.get('continuation-token') || '', who);
    if (method === 'GET' && q.has('uploads')) return uploads(env, who);
    return new Response(null, { status: 404 });
  }
  const id = q.get('uploadId');
  if (method === 'GET' && !id) {
    const g = await gate(env, 'read', {}, who);
    if (!g.ok) return refused(g);
    const obj = await env.BUCKET.get(key);
    if (!obj) return s3err(404, 'NoSuchKey');
    return new Response(obj.body, { headers: { 'Content-Length': String(obj.size), ETag: obj.httpEtag,
                                               'Content-Type': 'application/octet-stream' } });
  }
  if (method === 'DELETE' && !id) {
    const g = await gate(env, 'delete', { key }, who);
    if (!g.ok) return refused(g);
    return new Response(null, { status: 204 });
  }
  if (method === 'DELETE') {
    const g = await gate(env, 'abort', { key, id }, who);
    return g.ok ? new Response(null, { status: 204 }) : refused(g);
  }
  if (method === 'PUT' && !id) return putFile(request, env, key, who);
  if (method === 'POST' && q.has('uploads')) {
    const size = Number(request.headers.get('x-rekodr-size'));
    if (!Number.isSafeInteger(size) || size <= 0) return s3err(400, 'RekodrNoSize');
    const g = await gate(env, 'start', { key, size, http: httpMeta(request) }, who);
    if (!g.ok) return refused(g);
    return XML(`<InitiateMultipartUploadResult><Key>${xml(key)}</Key><UploadId>${xml(g.id)}</UploadId>` +
               `${removedXml(g)}</InitiateMultipartUploadResult>`);
  }
  if (method === 'PUT' && q.has('partNumber')) {
    const part = Number(q.get('partNumber')), n = Number(request.headers.get('Content-Length'));
    if (!Number.isInteger(part) || part < 1 || part > 10000) return s3err(400, 'InvalidArgument');
    if (!Number.isSafeInteger(n) || n <= 0 || n > PART_MAX || !request.body) return s3err(400, 'RekodrTooBig');
    const g = await gate(env, 'part', { key, id, part, n }, who);
    if (!g.ok) return refused(g);
    let done;
    try {
      done = await env.BUCKET.resumeMultipartUpload(key, id).uploadPart(part, counted(request.body, n));
    } catch {
      await gate(env, 'part-failed', { key, id, part }, who);
      return s3err(500, 'InternalError');
    }
    return new Response(null, { headers: { ETag: `"${done.etag}"` } });
  }
  if (method === 'POST' && id) {
    const text = await request.text();
    if (text.length > 1e6) return s3err(400, 'MalformedXML');
    const PART = /<Part>\s*<PartNumber>(\d+)<\/PartNumber>\s*<ETag>"?([^<"]*)"?<\/ETag>\s*<\/Part>/g;
    const parts = [...text.matchAll(PART)]
      .map(p => ({ partNumber: Number(p[1]), etag: p[2] }));
    const g = await gate(env, 'finish', { key, id, parts: parts.map(p => p.partNumber) }, who);
    if (!g.ok) return refused(g);
    try {
      const obj = await env.BUCKET.resumeMultipartUpload(key, id).complete(parts);
      await gate(env, 'finished', { key, id, size: obj.size }, who);
    } catch {
      await gate(env, 'finished', { key, id, size: -1 }, who);
      return s3err(400, 'InvalidPart');
    }
    return XML(`<CompleteMultipartUploadResult><Key>${xml(key)}</Key></CompleteMultipartUploadResult>`);
  }
  return new Response(null, { status: 404 });
}

// The links the Gate deleted to make room, for the app: "" when none.
const removedXml = g => (g.removed?.length ? `<RekodrRemoved>${g.removed.join(',')}</RekodrRemoved>` : '');

// A body that must be exactly `n` bytes: more or fewer fails the stream, so the part isn't stored.
function counted(body, n) {
  let seen = 0;
  return body.pipeThrough(new TransformStream({
    transform(chunk, c) {
      seen += chunk.byteLength;
      if (seen > n) c.error(new Error('too long'));
      else c.enqueue(chunk);
    },
    flush(c) {
      if (seen !== n) c.error(new Error('too short'));
    },
  }));
}

// A whole file at `key`, with its Content-Length; If-None-Match: * and If-Match: <etag> as S3 takes them (the
// upload lock).
async function putFile(request, env, key, who) {
  const n = Number(request.headers.get('Content-Length'));
  if (!Number.isSafeInteger(n) || n < 0 || n > PART_MAX) return s3err(400, 'RekodrTooBig');
  const g = await gate(env, 'put', { key, n }, who);
  if (!g.ok) return refused(g);
  const opts = { storageClass: 'Standard', httpMetadata: httpMeta(request) };
  const cond = new Headers();
  for (const h of ['If-None-Match', 'If-Match']) if (request.headers.has(h)) cond.set(h, request.headers.get(h));
  if ([...cond.keys()].length) opts.onlyIf = cond;
  let obj = null;
  try {
    obj = await env.BUCKET.put(key, n ? counted(request.body, n) : '', opts);
  } catch {
    obj = undefined;
  }
  await gate(env, 'put-done', { key, rid: g.rid, size: obj ? obj.size : -1 }, who);
  if (obj === undefined) return s3err(500, 'InternalError');
  if (!obj || !('etag' in obj)) return s3err(412, 'PreconditionFailed');
  if (!g.removed?.length) return new Response(null, { headers: { ETag: `"${obj.etag}"` } });
  return new Response(`<?xml version="1.0" encoding="UTF-8"?><PutObjectResult>${removedXml(g)}</PutObjectResult>`,
                      { headers: { ETag: `"${obj.etag}"`, 'Content-Type': 'application/xml' } });
}

// One page of the bucket's files as ListObjectsV2 answers it.
async function list(env, cursor, who) {
  const g = await gate(env, 'list', {}, who);
  if (!g.ok) return refused(g);
  const r = await env.BUCKET.list({ limit: 1000, cursor: cursor || undefined });
  let o = '<ListBucketResult>';
  for (const obj of r.objects)
    o += `<Contents><Key>${xml(obj.key)}</Key><Size>${obj.size}</Size>` +
         `<LastModified>${obj.uploaded.toISOString()}</LastModified></Contents>`;
  o += `<IsTruncated>${r.truncated}</IsTruncated>`;
  if (r.truncated) o += `<NextContinuationToken>${xml(r.cursor)}</NextContinuationToken>`;
  return XML(o + '</ListBucketResult>');
}

// The unfinished uploads, as ListMultipartUploads answers them, from the Gate (the binding can't list them).
async function uploads(env, who) {
  const g = await gate(env, 'uploads', {}, who);
  if (!g.ok) return refused(g);
  let o = '<ListMultipartUploadsResult>';
  for (const u of g.uploads || [])
    o += `<Upload><Key>${xml(u.key)}</Key><UploadId>${xml(u.id)}</UploadId>` +
         `<Initiated>${new Date(u.at).toISOString()}</Initiated></Upload>`;
  return XML(o + '<IsTruncated>false</IsTruncated></ListMultipartUploadsResult>');
}

// The bucket's room, one object for the account: every write asks it first. Its state is saved after each change.
export class Gate {
  constructor(state, env) {
    this.state = state;
    this.env = env;
    this.s = null;
    this.rid = 0;
    this.held = new Map(); // room held for a whole file being written: rid -> { key, n, old }
  }

  cap() {
    const c = Number(this.env.CAP_BYTES);
    return Number.isFinite(c) && c > 0 ? Math.min(c, HARD_CAP) : 0;
  }

  // The kept state, brought to this month and day. With `bucket`, uploads left unfinished are dropped and the bucket is
  // listed once a day.
  async load(bucket) {
    if (!this.s) this.s = { stored: -1, listed: '', open: {}, day: '', month: '', writes: 0, dayStart: 0, mine: {},
                            keys: {}, seen: null, readsDay: '', readsStart: -1, readCap: READS_DEFAULT, bill: null,
                            billAt: 0, paid: null, planAt: 0, stop: null, log: [],
                            ...(await this.state.storage.get('s')) };
    const now = new Date().toISOString();
    if (this.s.month !== now.slice(0, 7)) Object.assign(this.s, { month: now.slice(0, 7), writes: 0 });
    if (this.s.day !== now.slice(0, 10)) {
      Object.assign(this.s, { day: now.slice(0, 10), dayStart: this.s.writes });
      for (const [kh, k] of Object.entries(this.s.keys))
        if (Date.parse(this.s.day) - Date.parse(k.used) > KEY_IDLE * 86400000) delete this.s.keys[kh];
    }
    if (!bucket) return;
    for (const [id, u] of Object.entries(this.s.open))
      if (Date.now() - u.at > STALE) {
        delete this.s.open[id];
        this.writes(1);
        try { await this.env.BUCKET.resumeMultipartUpload(u.key, id).abort(); } catch {}
      }
    if (this.s.listed !== this.s.day || this.s.stored < 0) await this.relist();
  }

  // What the bucket holds, listed whole (each page a write call). Links of the Gate's that are gone are forgotten.
  async relist() {
    let total = 0, cursor;
    const seen = new Set();
    do {
      const r = await this.env.BUCKET.list({ limit: 1000, cursor });
      this.writes(1);
      for (const o of r.objects) {
        total += o.size;
        seen.add(LINK.exec(o.key)?.[1]);
      }
      cursor = r.truncated ? r.cursor : undefined;
    } while (cursor);
    this.s.stored = total;
    this.s.listed = this.s.day;
    for (const id of Object.keys(this.s.mine)) if (!seen.has(id)) delete this.s.mine[id];
  }

  // A file the Gate wrote: its link is one the Gate may delete for room.
  own(key) {
    const id = LINK.exec(key)?.[1];
    if (id) this.s.mine[id] = 1;
  }

  save() { return this.state.storage.put('s', this.s); }

  writes(n) { this.s.writes += n; }

  // Why `calls` more write calls can't be made: 'writes' past the month's WRITES_CAP, 'today' past the day's share
  // of it (dayAllowed); '' when they can.
  over(calls) {
    if (this.s.stop) return this.s.stop.why;
    const n = this.s.writes + calls;
    if (n > WRITES_CAP) return 'writes';
    return n > dayAllowed(WRITES_CAP, this.s.dayStart, Date.now()) ? 'today' : '';
  }

  // Bytes the bucket holds or has promised: its files, the unfinished uploads' sizes and the files being written.
  used() {
    let n = this.s.stored;
    for (const u of Object.values(this.s.open)) n += u.size;
    for (const h of this.held.values()) n += h.n;
    return n;
  }

  // Room for `n` more bytes at `key` (in `calls` write calls), replacing `old`: { why } when they can't go in, with
  // `removed`, the links deleted to make room.
  async room(key, n, old, calls) {
    const why = this.over(calls);
    if (why) return { why, removed: [] };
    const over = this.used() - old + n - this.cap();
    if (over <= 0) return { why: '', removed: [] };
    const removed = await this.clear(over, key);
    return { why: removed ? '' : 'room', removed: removed || [] };
  }

  // Deletes the oldest links the Gate wrote (own), whole, until `over` bytes are free: never the link `key` is in,
  // nor one with an upload going on. The bucket is listed for it, which also counts it again. Returns the links'
  // ids, or null (and deletes nothing) when the rest can't free that much.
  async clear(over, key) {
    const busy = new Set([key, ...Object.values(this.s.open).map(u => u.key),
                          ...[...this.held.values()].map(h => h.key)].map(k => LINK.exec(k)?.[1]).filter(Boolean));
    const links = new Map();
    let total = 0, cursor;
    do {
      const r = await this.env.BUCKET.list({ limit: 1000, cursor });
      this.writes(1);
      for (const o of r.objects) {
        total += o.size;
        const id = LINK.exec(o.key)?.[1];
        if (!id || busy.has(id) || !this.s.mine[id]) continue;
        const l = links.get(id) || { keys: [], bytes: 0, at: Infinity, clip: 0 };
        l.keys.push(o.key);
        l.bytes += o.size;
        const t = o.uploaded.getTime();
        if (o.key.endsWith('/clip.mp4')) l.clip = t;
        l.at = Math.min(l.at, t);
        links.set(id, l);
      }
      cursor = r.truncated ? r.cursor : undefined;
    } while (cursor);
    over += total - this.s.stored; // what the count missed
    this.s.stored = total;
    this.s.listed = this.s.day;
    if (over <= 0) return [];
    const oldest = [...links].sort((x, y) => (x[1].clip || x[1].at) - (y[1].clip || y[1].at));
    const go = [];
    let freed = 0;
    for (const [id, l] of oldest) {
      if (freed >= over) break;
      go.push([id, l]);
      freed += l.bytes;
    }
    if (freed < over) return null;
    for (const [id, l] of go) {
      await this.env.BUCKET.delete(l.keys);
      delete this.s.mine[id];
    }
    this.s.stored -= freed;
    return go.map(([id]) => id);
  }

  async fetch(request) {
    const a = await request.json();
    const out = await this.state.blockConcurrencyWhile(() => this.run(a));
    return new Response(JSON.stringify(out));
  }

  // Why sharing stops now: 'charged', billing shows a charge of CHARGE_STOP or more past what it showed at the last
  // resume; 'reads', the account's reads this month are at 90% of the player's limit; 'readsToday', past today's
  // share of that (dayAllowed); 'writes', the account's writes (all its buckets) at WRITES_CAP. Logged when it
  // changes.
  restop() {
    const s = this.s, line = s.readCap - Math.floor(s.readCap / 10);
    let why = '';
    if (s.bill && s.bill.amount >= s.bill.base + CHARGE_STOP - 1e-9) why = 'charged';
    else if (s.seen && s.seen.reads >= line) why = 'reads';
    else if (s.seen && s.readsDay === s.day && s.readsStart >= 0 &&
             s.seen.reads >= dayAllowed(line, s.readsStart, Date.now())) why = 'readsToday';
    else if (s.seen && s.seen.writes >= WRITES_CAP) why = 'writes';
    if (why === (s.stop?.why || '')) return;
    s.stop = why ? { why, at: Date.now(), amount: s.bill?.amount || 0, items: s.bill?.items || [] } : null;
    this.log('stop', 0, !why, why || 'lifted');
  }

  log(op, n, ok, why) {
    this.s.log.push({ t: Date.now(), op, n, ok, why });
    if (this.s.log.length > LOG_MAX) this.s.log.splice(0, this.s.log.length - LOG_MAX);
  }

  // What /_status answers (status)
  statusOf() {
    const s = this.s, line = s.readCap - Math.floor(s.readCap / 10), now = Date.now(), u = s.seen;
    return { api: API, version: WORKER_VERSION, watching: !!this.env.CF_READ, stored: s.stored, cap: this.cap(),
             writes: s.writes, writesCap: WRITES_CAP, writesToday: dayAllowed(WRITES_CAP, s.dayStart, now),
             reads: u ? u.reads : -1, readCap: s.readCap, readsLine: line,
             readsToday: u && s.readsDay === s.day && s.readsStart >= 0 ? dayAllowed(line, s.readsStart, now) : -1,
             accountWrites: u ? u.writes : -1, accountBytes: u ? u.bytes : -1, requests: u ? u.requests : -1,
             rekodrRequests: u ? u.rekodr : -1, dayCap: DAY_CAP, seenAt: u ? u.at : 0, seenAge: u ? now - u.at : -1,
             paid: s.paid === null ? -1 : s.paid ? 1 : 0, bill: s.bill, billAge: s.bill ? now - s.bill.at : -1,
             stop: s.stop,
             plays: Object.entries(u?.plays || {}).map(([k, [m, t, d]]) => ({ k, m, t, d })), log: s.log };
  }

  // Runs `a` (step), and logs it when it changes something or is refused
  async run(a) {
    const out = await this.step(a);
    if (LOGGED.has(a.op) || (!out.ok && out.why !== 'key')) {
      this.log(a.op, a.size ?? a.n ?? 0, out.ok, out.why || '');
      await this.save();
    }
    return out;
  }

  async step(a) {
    await this.load(a.op !== 'state'); // a visitor can cause 'state', so it never uses the bucket
    const s = this.s, B = this.env.BUCKET;
    let out = { ok: true };
    if (!INNER.has(a.op)) {
      const k = s.keys[a.kh];
      if (!k) return { ok: false, why: 'key' };
      if (!(a.api >= API[0])) return { ok: false, why: 'update' };
      k.used = s.day;
    }
    switch (a.op) {
      case 'state':
        return { ok: true, stop: s.stop?.why || '', billAt: s.billAt, planAt: s.planAt };
      case 'watch':
        if (a.seen) {
          s.seen = { ...a.seen, at: Date.now() };
          if (s.readsDay !== s.day) Object.assign(s, { readsDay: s.day, readsStart: a.seen.reads });
        }
        if (a.bill) {
          s.billAt = Date.now();
          s.bill = { ...a.bill, at: s.billAt, base: s.bill ? Math.min(s.bill.base, a.bill.amount) : 0 };
        }
        if (a.paid !== null && a.paid !== undefined) Object.assign(s, { paid: a.paid, planAt: Date.now() });
        this.restop();
        break;
      case 'status':
        if (a.reads > 0) s.readCap = Math.max(1000000, Math.min(READS_CAP, Math.floor(a.reads)));
        this.restop();
        out = { ok: true, status: this.statusOf() };
        break;
      case 'resume':
        if (s.stop?.why === 'charged') s.bill.base = s.bill.amount;
        this.restop();
        out = { ok: true, status: this.statusOf() };
        break;
      case 'join':
        if (Object.keys(s.keys).length - (s.keys[a.old] ? 1 : 0) >= KEYS_MAX) return { ok: false, why: 'keys' };
        delete s.keys[a.old];
        s.keys[a.kh] = { name: a.name, at: Date.now(), used: s.day };
        break;
      case 'keys':
        out = { ok: true, keys: Object.entries(s.keys).map(([kh, k]) => ({ id: kh.slice(0, 16), name: k.name, at: k.at,
                                                                           used: k.used, me: kh === a.kh })) };
        break;
      case 'drop':
        for (const kh of Object.keys(s.keys))
          if (a.id === 'me' ? kh === a.kh : kh.startsWith(a.id)) delete s.keys[kh];
        break;
      case 'read': case 'list':
        if (a.op === 'list') this.writes(1);
        if (s.writes > WRITES_CAP) out = { ok: false, why: 'writes' };
        break;
      case 'uploads':
        out = { ok: true, uploads: Object.entries(s.open).map(([id, u]) => ({ id, key: u.key, at: u.at })) };
        break;
      case 'put': {
        const old = (await B.head(a.key))?.size || 0;
        const { why, removed } = await this.room(a.key, a.n, old, 1);
        if (why) {
          await this.save();
          return { ok: false, why };
        }
        const rid = ++this.rid;
        this.held.set(rid, { key: a.key, n: a.n, old });
        this.writes(1);
        out = { ok: true, rid, removed };
        break;
      }
      case 'put-done': {
        const h = this.held.get(a.rid);
        if (!h) break;
        this.held.delete(a.rid);
        if (a.size >= 0) {
          s.stored += a.size - h.old;
          this.own(h.key);
        }
        break;
      }
      case 'delete': {
        const old = await B.head(a.key);
        await B.delete(a.key);
        if (old) s.stored -= old.size;
        break;
      }
      case 'start': {
        if (a.size > 10000 * PART_MAX) return { ok: false, why: 'size' };
        const old = (await B.head(a.key))?.size || 0;
        const { why, removed } = await this.room(a.key, a.size, old, Math.ceil(a.size / PART_MAX) + 2);
        if (why) {
          await this.save();
          return { ok: false, why };
        }
        const u = await B.createMultipartUpload(a.key, { storageClass: 'Standard', httpMetadata: a.http });
        this.writes(1);
        s.open[u.uploadId] = { key: a.key, size: a.size, old, at: Date.now(), parts: {} };
        out = { ok: true, id: u.uploadId, removed };
        break;
      }
      case 'part': {
        const u = s.open[a.id];
        if (!u || u.key !== a.key) return { ok: false, why: 'size' };
        const sent = Object.entries(u.parts).reduce((t, [p, n]) => t + (Number(p) === a.part ? 0 : n), 0);
        if (sent + a.n > u.size) return { ok: false, why: 'size' };
        const why = this.over(1);
        if (why) return { ok: false, why };
        u.parts[a.part] = a.n;
        this.writes(1);
        break;
      }
      case 'part-failed': {
        const u = s.open[a.id];
        if (u) delete u.parts[a.part];
        break;
      }
      case 'finish': {
        const u = s.open[a.id];
        if (!u || u.key !== a.key) return { ok: false, why: 'size' };
        const why = this.over(1);
        if (why) return { ok: false, why };
        this.writes(1);
        break;
      }
      case 'finished': {
        const u = s.open[a.id];
        if (!u) break;
        delete s.open[a.id];
        if (a.size >= 0) {
          s.stored += a.size - u.old;
          this.own(u.key);
        } else try { await B.resumeMultipartUpload(u.key, a.id).abort(); } catch {}
        break;
      }
      case 'abort': {
        const u = s.open[a.id];
        if (!u || u.key !== a.key) break;
        delete s.open[a.id];
        try { await B.resumeMultipartUpload(u.key, a.id).abort(); } catch {}
        break;
      }
      default:
        return { ok: false, why: 'busy' };
    }
    await this.save();
    return out;
  }
}
