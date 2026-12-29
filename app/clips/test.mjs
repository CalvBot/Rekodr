// Tests for the clip pages' Worker (worker.js) against a made-up bucket, run by test.ps1 with Node.js. Prints
// "N worker checks, M failed" and exits 1 if any failed.
import { readFileSync, writeFileSync, mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, dirname } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const src = readFileSync(join(here, 'worker.js'), 'utf8');
const dir = mkdtempSync(join(tmpdir(), 'rekodr-worker-'));
writeFileSync(join(dir, 'worker.mjs'), src.replace("import PLAYER from './player.txt';", "const PLAYER = 'player';"));
const FORMAT = +/const FORMAT = (\d+);/.exec(src)[1];
// R2 takes a stream only when its length is known: here, the readable half of a FixedLengthStream, which fails a body
// of more or fewer bytes than it was made for, as the Workers runtime's does
const sized = new WeakSet();
globalThis.FixedLengthStream = class extends TransformStream {
  constructor(n) {
    let seen = 0;
    super({
      transform(chunk, c) {
        seen += chunk.byteLength;
        if (seen > n) c.error(new TypeError('too long'));
        else c.enqueue(chunk);
      },
      flush(c) {
        if (seen !== n) c.error(new TypeError('too short'));
      },
    });
    sized.add(this.readable);
  }
};
function knownLength(v) {
  if (v instanceof ReadableStream && !sized.has(v)) throw new TypeError('Provided readable stream must have a known length');
}
const { default: worker, DayCount, Gate, dayAllowed, usageOf, chargesOf, watch } =
  await import(pathToFileURL(join(dir, 'worker.mjs')).href);
rmSync(dir, { recursive: true, force: true });

let checks = 0, failed = 0;
function T(ok, what) {
  checks++;
  if (!ok) {
    failed++;
    console.log(`worker test failed: ${what}`);
  }
}

// R2's binding as the Worker uses it: get (whole, or the byte range a Range header asks for), and the object's size,
// etag, range, body and text. Each put is counted in files.puts, with its storage class.
function bucket(files) {
  return {
    async get(key, opts) {
      const bytes = files[key];
      if (!bytes) return null;
      let range, part = bytes;
      const m = /^bytes=(\d*)-(\d*)$/.exec(opts?.range?.get('Range') || '');
      if (m && m[1] === '') {
        range = { suffix: +m[2] };
        part = bytes.slice(bytes.length - range.suffix);
      } else if (m) {
        const end = m[2] === '' ? bytes.length : Math.min(+m[2] + 1, bytes.length);
        range = { offset: +m[1], length: end - +m[1] };
        part = bytes.slice(range.offset, end);
      }
      return { key, size: bytes.length, httpEtag: `"${key.length}"`, range, body: new Blob([part]).stream(),
               text: async () => new TextDecoder().decode(part) };
    },
    async head(key) {
      const bytes = files[key];
      return bytes ? { key, size: bytes.length, uploaded: new Date(files.uploaded?.[key] ?? Date.now()) } : null;
    },
    async put(key, text, opts) {
      knownLength(text);
      files[key] = enc(text);
      (files.puts ??= []).push({ key, storageClass: opts?.storageClass });
    },
  };
}

const enc = s => new TextEncoder().encode(s);
const id = 'AbCdEfGh12345678';
const pageData = extra => enc(JSON.stringify({ format: FORMAT, version: 1, social: 1, paused: false, buttons: false,
  title: 'Big <win>', name: 'Big win', line: 'Rust', tag: '', at: 0, emoji: '', icon: '', art: '', w: 1920, h: 1080,
  ew: 640, eh: 360, tw: 1280, th: 720, accent: 0, preview: 0, marks: [[1.5, 'Kill', 'kill']], ...extra }));
const files = {
  [`rekodr/${id}/page.json`]: pageData({}),
  'rekodr/OldFormat0000000/page.json': enc(JSON.stringify({ version: 2, title: 'Old', social: 0 })),
  'rekodr/NewFormat0000000/page.json': enc(JSON.stringify({ format: 9, version: 1, title: 'Future <b>' })),
  'rekodr/OlderFormat00000/page.json': enc(JSON.stringify({ format: Math.max(FORMAT - 2, 0), title: 'x' })),
  'rekodr/Paused0000000000/page.json': pageData({ paused: true }),
  'rekodr/Coming0000000000/page.json': pageData({ coming: true }),
  'rekodr/ComingShort00000/page.json': pageData({ coming: true, preview: 60, len: 900 }),
  'rekodr/Lost000000000000/page.json': pageData({ lost: true, preview: 60, len: 900 }),
  // A Japanese name with emoji, and text whose cap falls in the middle of an emoji
  'rekodr/Japanese00000000/page.json': pageData({ title: '\u30BC\u30EB\u30C0\u306E\u4F1D\u8AAC \u{1F3AE}',
    line: '\u539F\u795E \u{1F31F} \uD55C\uAD6D\uC5B4', name: '\u52DD'.repeat(199) + '\u{1F3AE}' }),
  'rekodr/Stream0000000000/clip.mp4': enc('0123456789'),
  'rekodr/Stream0000000000/social.mp4': enc('small'),
  'rekodr/Stream0000000000/thumb.jpg': enc('jpg'),
  'rekodr/test-abc.txt': enc('rekodr setup test'),
  'other/secret.txt': enc('not served'),
};
const env = { BUCKET: bucket(files) };
const ctx = { waitUntil() {} };
const host = 'https://rekodr.player.workers.dev';
const get = (path, headers = {}, method = 'GET') => worker.fetch(new Request(host + path, { method, headers }), env, ctx);

// A clip's page: built from its data, with the card's tags, the player and the policy; nothing kept on workers.dev
let r = await get(`/${id}`);
let body = await r.text();
T(r.status === 200 && r.headers.get('Content-Type') === 'text/html; charset=utf-8', 'page answers');
T(r.headers.get('Cache-Control') === 'no-store', 'no cache on workers.dev');
T(r.headers.get('Content-Security-Policy').includes("script-src 'self' 'sha256-") &&
  r.headers.get('Content-Security-Policy').includes("media-src 'self';") &&
  r.headers.get('Content-Security-Policy').includes("img-src 'self' data:"),
  'page policy: its scripts, video and pictures from this Worker');
T(body.includes('<title>Big &lt;win&gt;</title>') && !body.includes('<win>'), 'title escaped');
T(body.includes(`<meta property="og:video" content="${host}/${id}/social.mp4">`), 'card plays the small copy');
T(body.includes(`<video src="${host}/${id}/clip.mp4"`) && body.includes('<script src="/player.js" defer>'), 'video');
T(body.includes('"m":[[1.5,"Kill","kill"]]'), 'markers');

// A clip still uploading: the page plays its small copy and says so; the card is the same
r = await get('/Coming0000000000');
body = await r.text();
T(r.status === 200 && body.includes(`<video src="${host}/Coming0000000000/social.mp4"`) &&
  body.includes('the full clip is still uploading') && r.headers.get('Cache-Control') === 'no-store' &&
  body.includes(`<meta property="og:video" content="${host}/Coming0000000000/social.mp4">`), 'clip coming');
T(!(await (await get(`/${id}`)).text()).includes('still uploading'), 'no line once the clip is there');
T(body.includes(',"u":1,') && !body.includes('"c":'), 'player told the whole clip plays while it comes');
T(r.headers.get('Content-Security-Policy').includes("connect-src 'self';"), 'the player may ask for the state');
r = await get('/ComingShort00000');
body = await r.text();
T(body.includes(',"u":1,"c":900,'), 'player told the clip is longer than its small copy');
T(!body.includes('"c":') || !(await (await get(`/${id}`)).text()).includes('"c":'), 'no length once it is there');
r = await get('/Lost000000000000');
body = await r.text();
T(r.status === 200 && body.includes(`<video src="${host}/Lost000000000000/social.mp4"`) &&
  body.includes("the full clip didn't finish uploading") && body.includes(',"lo":1,') && !body.includes('"u":1'),
  "clip that didn't finish: the small copy, said so");
// The state the player asks for while the clip is coming: never kept
for (const [clip, want] of [['Coming0000000000', '{"coming":true,"lost":false}'],
                            [id, '{"coming":false,"lost":false}'],
                            ['Lost000000000000', '{"coming":false,"lost":true}']]) {
  r = await get(`/${clip}/state`);
  T(r.status === 200 && await r.text() === want && r.headers.get('Cache-Control') === 'no-store', `state of ${clip}`);
}
T((await get('/Nothing000000000/state')).status === 404, 'no state for a clip that is not there');

// Data with no format number is the format before this one: read in full
r = await get('/OldFormat0000000');
body = await r.text();
T(r.status === 200 && body.includes('<script src="/player.js"') && body.includes(`/OldFormat0000000/clip.mp4?v=2"`),
  'previous format read in full');
// Any other format: a plain page with the video and its title, and no scripts
for (const old of FORMAT >= 2 ? ['NewFormat0000000', 'OlderFormat00000'] : ['NewFormat0000000']) {
  r = await get(`/${old}`);
  body = await r.text();
  T(r.status === 200 && !body.includes('<script') && body.includes(`<video src="${host}/${old}/clip.mp4"`) &&
    !r.headers.get('Content-Security-Policy').includes('script-src') &&
    r.headers.get('Content-Security-Policy').includes("media-src 'self';"),
    `plain page for ${old}`);
}
T((await (await get('/NewFormat0000000')).text()).includes('<h1>Future &lt;b&gt;</h1>'), 'plain title escaped');
r = await get('/Paused0000000000');
body = await r.text();
T(r.status === 200 && !body.includes('<video') && body.includes("isn't playing"), 'paused page');

// Video and the picture stream from the bucket: whole, or the byte range asked for; a download says so
const sid = 'Stream0000000000';
for (const [name, type, bytes] of [['clip.mp4', 'video/mp4', '0123456789'], ['social.mp4', 'video/mp4', 'small'],
                                   ['thumb.jpg', 'image/jpeg', 'jpg']]) {
  r = await get(`/${sid}/${name}?v=2`);
  T(r.status === 200 && await r.text() === bytes && r.headers.get('Content-Type') === type &&
    r.headers.get('Content-Length') === String(bytes.length) && r.headers.get('Accept-Ranges') === 'bytes' &&
    r.headers.get('Cache-Control') === 'private, max-age=60' && !r.headers.get('Content-Disposition') &&
    !r.headers.get('Location'), `${name} streams whole`);
}
r = await get(`/${sid}/clip.mp4`, { Range: 'bytes=2-5' });
T(r.status === 206 && await r.text() === '2345' && r.headers.get('Content-Range') === 'bytes 2-5/10' &&
  r.headers.get('Content-Length') === '4', 'a byte range');
r = await get(`/${sid}/clip.mp4`, { Range: 'bytes=7-' });
T(r.status === 206 && await r.text() === '789' && r.headers.get('Content-Range') === 'bytes 7-9/10', 'an open range');
r = await get(`/${sid}/clip.mp4`, { Range: 'bytes=-2' });
T(r.status === 206 && await r.text() === '89' && r.headers.get('Content-Range') === 'bytes 8-9/10', 'the last bytes');
r = await get(`/${sid}/clip.mp4`, {}, 'HEAD');
T(r.status === 200 && r.body === null && r.headers.get('Content-Length') === '10', 'HEAD');
r = await get(`/${sid}/clip.mp4?dl=1`);
T(r.headers.get('Content-Disposition') === 'attachment; filename="clip.mp4"', 'a download');
r = await get(`/${sid}/thumb.jpg?dl=1`);
T(!r.headers.get('Content-Disposition'), 'a picture is no download');
r = await get(`/${id}/clip.mp4`);
T(r.status === 404 && r.headers.get('Cache-Control') === 'no-store', 'a missing file');

// A paused clip's files answer 404, not a link, while rekodr/<id>/paused is there
files['rekodr/Paused0000000000/paused'] = enc('');
for (const name of ['clip.mp4', 'social.mp4', 'thumb.jpg']) {
  r = await get(`/Paused0000000000/${name}`);
  T(r.status === 404 && r.headers.get('Cache-Control') === 'no-store',
    `a paused clip's ${name} is refused`);
}

// Setup's check, through the binding
r = await get('/test-abc.txt');
T(r.status === 200 && await r.text() === 'rekodr setup test' && r.headers.get('Cache-Control') === 'no-store',
  "setup's check");
r = await get('/test-abc.txt', {}, 'HEAD');
T(r.status === 200 && r.body === null && r.headers.get('Content-Length') === '17', 'HEAD');

// Only a clip's own files: not its data, nothing else in the bucket, nothing missing
for (const p of [`/${id}/page.json`, '/other/secret.txt', '/rekodr/test-abc.txt', `/${id}/other.mp4`, '/short',
                 '/AbCdEfGh1234567!', `/${id}/clip.mp4/x`])
  T((await get(p)).status === 404, `404 for ${p}`);
T((await get('/ZZZZZZZZZZZZZZZZ')).status === 404 && (await get('/test-zzz.txt')).status === 404, 'missing files');
T((await get(`/${id}`, {}, 'POST')).status === 405, 'POST refused');
r = await get('/player.js');
T(r.status === 200 && await r.text() === 'player' && r.headers.get('Content-Type').startsWith('text/javascript'),
  'player');

r = await worker.fetch(new Request(`${host}/_check`), {}, ctx);
T(r.status === 200 && r.headers.get('Cache-Control') === 'no-store' &&
  JSON.stringify(await r.json()) === `{"rekodr":"clips","version":"${/const WORKER_VERSION = '([^']+)'/.exec(src)[1]}",` +
  `"formats":[${FORMAT - 1},${FORMAT}]}`, 'the check names the code, with no bucket');

// The day's cap: DayCount counts per UTC day and keeps its count across a restart, to the last COUNT_SAVE
const store = new Map();
const state = { storage: { get: async k => store.get(k), put: async (k, v) => void store.set(k, v) } };
let dc = new DayCount(state);
for (let i = 0; i < 30; i++) await dc.fetch(new Request('https://count/2026-12-02'));
T(await (await dc.fetch(new Request('https://count/2026-12-02'))).text() === '31', 'the count adds up');
dc = new DayCount(state);
T(await (await dc.fetch(new Request('https://count/2026-12-02'))).text() === '26', 'a restart keeps the saved count');
T(await (await dc.fetch(new Request('https://count/2026-12-03'))).text() === '1', 'a new day starts at 1');
// Past it, every request but the check rests without the bucket; a count that fails lets requests through
const DAY_CAP = +/const DAY_CAP = (\d+);/.exec(src)[1];
const counter = n => ({ idFromName: () => 'day', get: () => ({ fetch: async () => (n === null ? Promise.reject(
  new Error('down')) : new Response(String(n))) }) });
const at = (count, path) => worker.fetch(new Request(host + path), { ...env, COUNT: count }, ctx);
r = await at(counter(DAY_CAP), `/${id}`);
T(r.status === 200, 'at the cap still serves');
r = await at(counter(null), `/${id}`);
T(r.status === 200, 'a failed count serves');
const over = counter(DAY_CAP + 1);
for (const p of [`/${id}`, `/${id}/clip.mp4`, '/player.js', '/test-abc.txt']) {
  r = await at(over, p);
  T(r.status === 503 && +r.headers.get('Retry-After') > 0 && +r.headers.get('Retry-After') <= 86400 &&
    (await r.text()).includes('resting'), `past the cap rests: ${p}`);
}
T((await at(over, '/_check')).status === 200, 'the check answers past the cap');
T((await at({ idFromName() { throw new Error('asked again'); } }, `/${id}`)).status === 200 &&
  (await at(over, `/${id}`)).status === 503, 'resting is kept for the day, per counter');

// CJK and emoji: whole characters as entities in the page and as escapes in Discord's card, never half an emoji
r = await get('/Japanese00000000');
body = await r.text();
T(body.includes('<title>&#12476;&#12523;&#12480;&#12398;&#20253;&#35500; &#127918;</title>') &&
  body.includes('\\u539f\\u795e \\ud83c\\udf1f \\ud55c\\uad6d\\uc5b4'), 'Japanese, Korean and emoji shown whole');
T(![...body.matchAll(/&#(\d+);/g)].some(m => +m[1] >= 0xD800 && +m[1] <= 0xDFFF) &&
  !/\\ud[89ab][0-9a-f]{2}(?!\\ud[c-f])/i.test(body), 'a cap never splits an emoji');

// Discord's fetches of a new clip are noted beside it: the page's status, a file there or missing; not other
// readers, not an old clip, and at most NOTE_MAX lines a file
const waits = [];
const dctx = { waitUntil(p) { waits.push(p); } };
const bot = { 'User-Agent': 'Mozilla/5.0 (compatible; Discordbot/2.0; +https://discordapp.com)' };
const noteOf = async (path, headers) => {
  await worker.fetch(new Request(host + path, { headers }), env, dctx);
  await Promise.all(waits.splice(0));
};
files[`rekodr/${id}/clip.mp4`] = enc('clip');
await noteOf(`/${id}`, bot);
await noteOf(`/${id}/social.mp4`, bot);
await noteOf(`/${id}/clip.mp4`, bot);
await noteOf(`/${id}/thumb.jpg`, {});
const note = what => new TextDecoder().decode(files[`rekodr/${id}/discord-${what}.txt`] || new Uint8Array());
T(/^\d+ 200\n$/.test(note('page')) && /^\d+ missing\n$/.test(note('social')) &&
  /^\d+ there 4\n$/.test(note('clip')) && note('thumb') === '', "Discord's fetches noted");
files[`rekodr/${id}/social.mp4`] = enc('small');
await noteOf(`/${id}/social.mp4`, bot);
T(/^\d+ missing\n\d+ there 5\n$/.test(note('social')), 'a later fetch adds a line');
const NOTE_MAX = +/const NOTE_MAX = (\d+);/.exec(src)[1];
for (let i = 0; i < NOTE_MAX + 3; i++) await noteOf(`/${id}/social.mp4`, bot);
T(note('social').split('\n').length - 1 === NOTE_MAX, 'notes are capped');
T(files.puts.length && files.puts.every(p => p.storageClass === 'Standard'), 'notes are written as Standard');
// A file with NOTE_MAX lines isn't written again, whichever copy of the Worker answers (this one hasn't noted it)
const full = Array.from({ length: NOTE_MAX }, (_, i) => `${i} there 4`).join('\n') + '\n';
files[`rekodr/${id}/discord-thumb.txt`] = enc(full);
const puts = files.puts.length;
await noteOf(`/${id}/thumb.jpg`, bot);
T(files.puts.length === puts && note('thumb') === full, 'a full note file is never written again');
files.uploaded = { 'rekodr/Japanese00000000/clip.mp4': Date.now() - 3600000 };
files['rekodr/Japanese00000000/clip.mp4'] = enc('old');
await noteOf('/Japanese00000000', bot);
await noteOf('/OldFormat0000000', bot);
T(!files['rekodr/Japanese00000000/discord-page.txt'] && !files['rekodr/OldFormat0000000/discord-page.txt'],
  'an old clip or none is never noted');

// The app's writes, through /_s3/ with its upload key: a made-up bucket with uploads in parts, and the Gate as a
// Durable Object with its own storage. Every file goes in as Standard; the Gate says no before the bytes are sent.
const wfiles = new Map(), wparts = new Map(), classes = [];
let wn = 0;
const wtimes = new Map(); // when each file went in
let wclock = Date.UTC(2026, 11, 1);
const wobj = (k, b) => ({ key: k, size: b.length, etag: `e${b.length}`, httpEtag: `"e${b.length}"`,
                          uploaded: new Date(wtimes.get(k) ?? 0), body: new Blob([b]).stream(),
                          text: async () => new TextDecoder().decode(b) });
const wbytes = async v => (typeof v === 'string' ? enc(v) : new Uint8Array(await new Response(v).arrayBuffer()));
const wbucket = {
  async head(k) { return wfiles.has(k) ? wobj(k, wfiles.get(k)) : null; },
  async get(k) { return wfiles.has(k) ? wobj(k, wfiles.get(k)) : null; },
  async put(k, v, o) {
    classes.push(o?.storageClass);
    const h = o?.onlyIf instanceof Headers ? o.onlyIf : new Headers();
    if (h.get('If-None-Match') === '*' && wfiles.has(k)) return null;
    if (h.has('If-Match') && (!wfiles.has(k) || `"e${wfiles.get(k).length}"` !== h.get('If-Match'))) return null;
    knownLength(v);
    const b = await wbytes(v);
    wfiles.set(k, b);
    wtimes.set(k, wclock += 1000);
    return wobj(k, b);
  },
  async delete(k) { for (const x of [k].flat()) wfiles.delete(x); },
  async list() { return { objects: [...wfiles].map(([k, b]) => wobj(k, b)), truncated: false }; },
  async createMultipartUpload(k, o) {
    classes.push(o?.storageClass);
    const id = `u${++wn}`;
    wparts.set(id, { k, parts: {} });
    return { uploadId: id };
  },
  resumeMultipartUpload(k, id) {
    return {
      async uploadPart(p, body) {
        knownLength(body);
        wparts.get(id).parts[p] = await wbytes(body);
        return { partNumber: p, etag: `p${p}` };
      },
      async complete(parts) {
        const u = wparts.get(id), all = parts.map(p => u.parts[p.partNumber]);
        const b = new Uint8Array(all.reduce((t, x) => t + x.length, 0));
        let at = 0;
        for (const x of all) b.set(x, (at += x.length) - x.length);
        wfiles.set(k, b);
        wtimes.set(k, wclock += 1000);
        wparts.delete(id);
        return wobj(k, b);
      },
      async abort() { wparts.delete(id); },
    };
  },
};
const gstore = new Map();
const gstate = { storage: { get: async k => gstore.get(k),
                            put: async (k, v) => void gstore.set(k, structuredClone(v)) },
                 blockConcurrencyWhile: f => f() };
const hexOf = b => [...new Uint8Array(b)].map(x => x.toString(16).padStart(2, '0')).join('');
const sha = async t => hexOf(await crypto.subtle.digest('SHA-256', enc(t)));
// A PC's upload key, already joined: the Gate's state starts with it (seed)
const KEY = 'a'.repeat(64), KH = await sha(KEY);
const seed = () => {
  gstore.clear();
  gstore.set('s', { stored: -1, listed: '', open: {}, day: '', month: '', writes: 0, dayStart: 0, mine: {},
                    keys: { [KH]: { name: 'PC one', at: 0, used: '' } } });
};
seed();
const wenv = { ...env, BUCKET: wbucket, CAP_BYTES: '1000', ACCOUNT: 'acct', BUCKET_NAME: 'clips' };
let gate = new Gate(gstate, wenv);
wenv.GATE = { idFromName: () => 'gate', get: () => ({ fetch: (u, i) => gate.fetch(new Request(u, i)) }) };
const w = (method, path, headers = {}, body, key = KEY) => worker.fetch(new Request(host + path, {
  method, body, duplex: 'half', headers: { ...(key ? { Authorization: `Bearer ${key}` } : {}), 'Rekodr-Api': '1',
                                           ...headers } }), wenv, ctx);
const put = (path, n, extra = {}) => w('PUT', path, { 'Content-Length': String(n), ...extra }, 'x'.repeat(n));

// Without the key, or with another, or outside rekodr/: an empty 404, and nothing written
for (const [what, r] of [['no key', await put('/_s3/rekodr/a.txt', 1, { Authorization: '' })],
                         ['wrong key', await w('PUT', '/_s3/rekodr/a.txt', { 'Content-Length': '1' }, 'x',
                                               'b'.repeat(64))],
                         ['not a key', await w('PUT', '/_s3/rekodr/a.txt', { 'Content-Length': '1' }, 'x',
                                               'j'.repeat(64))],
                         ['outside rekodr/', await put('/_s3/other/a.txt', 1)],
                         ['up a folder', await put('/_s3/rekodr/../a.txt', 1)]])
  T(r.status === 404 && (await r.text()) === '', `upload refused: ${what}`);
T(wfiles.size === 0 && classes.length === 0, 'nothing written without the key');

// A whole file: in, as Standard, while it fits; one that would pass the cap is refused before it's written
let wr = await put('/_s3/rekodr/a.txt', 600);
T(wr.status === 200 && wr.headers.get('ETag') === '"e600"' && wfiles.get('rekodr/a.txt').length === 600, 'a file');
wr = await put('/_s3/rekodr/b.txt', 401);
T(wr.status === 507 && (await wr.text()).includes('<Code>RekodrBucketFull</Code>') && !wfiles.has('rekodr/b.txt'),
  'past the cap: refused, nothing written');
T((await put('/_s3/rekodr/a.txt', 1000)).status === 200, 'a file replaced counts its old size out');
T((await put('/_s3/rekodr/a.txt', 1001)).status === 507, 'never past the cap');
// A body that isn't its Content-Length isn't kept
wr = await w('PUT', '/_s3/rekodr/c.txt', { 'Content-Length': '5' }, 'x'.repeat(4));
T(wr.status >= 400 && !wfiles.has('rekodr/c.txt'), 'a short body is dropped');
T((await w('DELETE', '/_s3/rekodr/a.txt')).status === 204 && !wfiles.has('rekodr/a.txt') && gate.s.stored === 0,
  'a delete gives its room back');

// The upload lock: If-None-Match: * once, If-Match on its ETag
T((await put('/_s3/.rekodr-lock', 3, { 'If-None-Match': '*' })).status === 200, 'lock taken');
T((await put('/_s3/.rekodr-lock', 3, { 'If-None-Match': '*' })).status === 412, 'lock held');
T((await put('/_s3/.rekodr-lock', 3, { 'If-Match': '"e9"' })).status === 412 &&
  (await put('/_s3/.rekodr-lock', 3, { 'If-Match': '"e3"' })).status === 200, 'lock renewed on its ETag');
wr = await w('GET', '/_s3/.rekodr-lock');
T(wr.status === 200 && (await wr.text()) === 'xxx' && wr.headers.get('ETag') === '"e3"', 'lock read');

// In parts: the whole size is asked for first, held as room, and no part may carry more than it
wr = await w('POST', '/_s3/rekodr/v.mp4?uploads=', {});
T(wr.status === 400, 'an upload in parts needs its size');
wr = await w('POST', '/_s3/rekodr/v.mp4?uploads=', { 'x-rekodr-size': '998' });
T(wr.status === 507, 'an upload in parts past the cap is refused at its start');
wr = await w('POST', '/_s3/rekodr/v.mp4?uploads=', { 'x-rekodr-size': '600', 'Content-Type': 'video/mp4' });
const up = /<UploadId>([^<]+)<\/UploadId>/.exec(await wr.text())?.[1];
T(wr.status === 200 && up, 'an upload in parts begins');
T((await w('POST', '/_s3/rekodr/w.mp4?uploads=', { 'x-rekodr-size': '500' })).status === 507,
  "a second upload can't take room the first holds");
const part = (n, len) => w('PUT', `/_s3/rekodr/v.mp4?partNumber=${n}&uploadId=${up}`,
                           { 'Content-Length': String(len) }, 'v'.repeat(len));
wr = await w('PUT', `/_s3/rekodr/v.mp4?partNumber=1&uploadId=${up}`, { 'Content-Length': '10' }, 'v'.repeat(5));
T(wr.status === 500 && !wparts.get(up).parts[1] && !gate.s.open[up].parts[1], 'a short part is dropped');
T((await part(1, 400)).headers.get('ETag') === '"p1"', 'a part');
T((await part(2, 201)).status === 507, 'a part past the size it began with is refused');
T((await part(2, 200)).status === 200, 'the last part');
wr = await w('GET', '/_s3/?uploads=');
T((await wr.text()).includes(`<UploadId>${up}</UploadId>`), 'unfinished uploads listed');
wr = await w('POST', `/_s3/rekodr/v.mp4?uploadId=${up}`, {}, '<CompleteMultipartUpload><Part><PartNumber>1' +
             '</PartNumber><ETag>"p1"</ETag></Part><Part><PartNumber>2</PartNumber><ETag>"p2"</ETag></Part>' +
             '</CompleteMultipartUpload>');
T(wr.status === 200 && wfiles.get('rekodr/v.mp4').length === 600 && gate.s.stored === 603 &&
  !Object.keys(gate.s.open).length, 'finished: counted at its real size');
wr = await w('POST', '/_s3/rekodr/x.mp4?uploads=', { 'x-rekodr-size': '10' });
const up2 = /<UploadId>([^<]+)<\/UploadId>/.exec(await wr.text())[1];
T((await w('DELETE', `/_s3/rekodr/x.mp4?uploadId=${up2}`)).status === 204 && !wparts.has(up2) &&
  !gate.s.open[up2], 'an abort drops the parts and the room');
T(classes.length && classes.every(c => c === 'Standard'), 'everything written as Standard');

// The bucket's list, in ListObjectsV2's shape
wr = await w('GET', '/_s3/?list-type=2');
const listed = await wr.text();
T(listed.includes('<Key>rekodr/v.mp4</Key><Size>600</Size>') && listed.includes('<IsTruncated>false</IsTruncated>'),
  'the bucket listed');

// Kept across a restart; the month's writes have a cap of their own
gate = new Gate(gstate, wenv);
T((await put('/_s3/rekodr/d.txt', 397)).status === 200 && (await put('/_s3/rekodr/e.txt', 1)).status === 507,
  'the count survives a restart');
const s0 = gstore.get('s');
gstore.set('s', { ...s0, writes: +/const WRITES_CAP = (\d+);/.exec(src)[1] });
gate = new Gate(gstate, wenv);
T((await put('/_s3/rekodr/d.txt', 1)).status === 507, "the month's writes cap");
gstore.set('s', s0);
gate = new Gate(gstate, { ...wenv, CAP_BYTES: '20000000000' });
T(gate.cap() === 9.9e9 && new Gate(gstate, { ...wenv, CAP_BYTES: '' }).cap() === 0, 'the cap is never above 9.9 GB');

// Room made by the Worker: past the cap, the oldest links go whole (by their clip's age) until the write fits, and
// they're named in the answer. Never the link being written, one with an upload going on, or other files; nothing
// goes when even that wouldn't be enough.
wfiles.clear();
seed();
gate = new Gate(gstate, wenv);
const L = n => `Link${String(n).padStart(12, '0')}`;
const link = async (n, bytes) => {
  T((await put(`/_s3/rekodr/${L(n)}/clip.mp4`, bytes)).status === 200, `link ${n} in`);
  T((await put(`/_s3/rekodr/${L(n)}/page.json`, 10)).status === 200, `link ${n} page in`);
};
await link(1, 290);
await link(2, 290);
await link(3, 290);
T((await put('/_s3/rekodr/.made-by-rekodr', 20)).status === 200, 'a file of its own'); // 920 of 1000
wr = await put(`/_s3/rekodr/${L(4)}/clip.mp4`, 300);
T(wr.status === 200 && (await wr.text()).includes(`<RekodrRemoved>${L(1)}</RekodrRemoved>`) &&
  ![...wfiles.keys()].some(k => k.includes(L(1))) && wfiles.has(`rekodr/${L(2)}/clip.mp4`) &&
  wfiles.has('rekodr/.made-by-rekodr') && gate.s.stored === 920, 'the oldest link goes, whole, and is named');
// An upload going on keeps its link; the next oldest goes instead
wr = await w('POST', `/_s3/rekodr/${L(2)}/social.mp4?uploads=`, { 'x-rekodr-size': '10' });
const up3 = /<UploadId>([^<]+)<\/UploadId>/.exec(await wr.text())[1];
wr = await w('POST', `/_s3/rekodr/${L(5)}/clip.mp4?uploads=`, { 'x-rekodr-size': '300' });
const body5 = await wr.text();
T(wr.status === 200 && body5.includes(`<RekodrRemoved>${L(3)}</RekodrRemoved>`) &&
  wfiles.has(`rekodr/${L(2)}/clip.mp4`) && !wfiles.has(`rekodr/${L(3)}/clip.mp4`),
  'a link with an upload going on stays; the next oldest goes');
await w('DELETE', `/_s3/rekodr/${L(2)}/social.mp4?uploadId=${up3}`);
// The link being written keeps its own files: a new clip in place of its old one
wr = await put(`/_s3/rekodr/${L(4)}/clip.mp4`, 400);
T(wr.status === 200 && wfiles.get(`rekodr/${L(4)}/clip.mp4`).length === 400 && !wfiles.has(`rekodr/${L(2)}/clip.mp4`),
  "a link's own old clip isn't counted twice, and it's never the one that goes");
// More than can be freed: nothing goes and it's refused
const before = wfiles.size;
wr = await put(`/_s3/rekodr/${L(6)}/clip.mp4`, 990);
T(wr.status === 507 && (await wr.text()).includes('RekodrBucketFull') && wfiles.size === before,
  'no room even after every link: nothing deleted, refused');
// The month's writes cap refuses, and deletes nothing
const s1 = gstore.get('s');
gstore.set('s', { ...s1, writes: +/const WRITES_CAP = (\d+);/.exec(src)[1] });
gate = new Gate(gstate, wenv);
wr = await put(`/_s3/rekodr/${L(7)}/clip.mp4`, 900);
T(wr.status === 507 && (await wr.text()).includes('RekodrWritesFull') && wfiles.size === before,
  'writes cap: nothing goes');
// The day's share of the month's writes: what's left over the days left, up to 3 shares on or under an even pace
const may = d => Date.UTC(2027, 4, d, 12);
T(dayAllowed(900000, 0, may(1)) === 87096, 'the 1st of a 31-day month: 3 shares of 900,000 / 31');
T(dayAllowed(900000, 100000, may(11)) === 214285, 'a quiet month: 3 shares of what is left over 21 days');
T(dayAllowed(900000, 400000, may(11)) === 423809, 'a busy month: one share of what is left over 21 days');
T(dayAllowed(900000, 880000, may(31)) === 900000 && dayAllowed(900000, 900000, may(5)) === 900000,
  'the last day may use the rest; never past the month');
// Past today's share: refused as the day's, and nothing deleted
const now = new Date().toISOString(), start = 899000, allowed = dayAllowed(900000, start, Date.now());
gstore.set('s', { ...s1, month: now.slice(0, 7), day: now.slice(0, 10), writes: allowed, dayStart: start });
gate = new Gate(gstate, wenv);
wr = await put(`/_s3/rekodr/${L(7)}/clip.mp4`, 900);
T(wr.status === 507 && (await wr.text()).includes(allowed < 900000 ? 'RekodrDayShare' : 'RekodrWritesFull') &&
  wfiles.size === before, "past the day's share: nothing goes");
// A new UTC day starts its share from the month's writes so far
gstore.set('s', { ...s1, month: now.slice(0, 7), day: '2000-01-01', writes: 5000, dayStart: 0 });
gate = new Gate(gstate, wenv);
await gate.load();
T(gate.s.dayStart === 5000 && gate.s.day === now.slice(0, 10), "a new day's share starts from the month so far");
gstore.set('s', s1);
gate = new Gate(gstate, wenv);

// Only links the Gate wrote go for room: a link already in the bucket (an older Worker's) stays, and the write that
// needs its room is refused
wfiles.clear();
gstore.clear();
wtimes.clear();
seed();
wfiles.set('rekodr/OlderLink000001/clip.mp4', new Uint8Array(600));
gate = new Gate(gstate, wenv);
wr = await put(`/_s3/rekodr/${L(8)}/clip.mp4`, 500);
T(wr.status === 507 && (await wr.text()).includes('RekodrBucketFull') &&
  wfiles.has('rekodr/OlderLink000001/clip.mp4'), "a link the Gate didn't write is never deleted");
T((await put(`/_s3/rekodr/${L(8)}/clip.mp4`, 300)).status === 200 && gate.s.mine[L(8)] === 1,
  'a link the Gate wrote is its own');
wr = await put(`/_s3/rekodr/${L(9)}/clip.mp4`, 300);
T(wr.status === 200 && (await wr.text()).includes(`<RekodrRemoved>${L(8)}</RekodrRemoved>`) &&
  wfiles.has('rekodr/OlderLink000001/clip.mp4') && !gate.s.mine[L(8)], 'its own goes for room; the older one stays');
// The day's listing forgets links that are gone
wfiles.delete(`rekodr/${L(9)}/clip.mp4`);
await gate.relist();
T(!gate.s.mine[L(9)], 'a gone link is forgotten');

// An app below the Worker's API: 426, once its key is known; an unknown key is still an empty 404
wr = await w('GET', '/_s3/?list-type=2', { 'Rekodr-Api': '0' });
T(wr.status === 426 && (await wr.text()).includes('<Code>RekodrUpdate</Code>'), 'an old app is told to update');
wr = await w('GET', '/_s3/?list-type=2', { 'Rekodr-Api': '' });
T(wr.status === 426, 'no API version is an old app');
wr = await w('GET', '/_s3/?list-type=2', { 'Rekodr-Api': '0' }, undefined, 'b'.repeat(64));
T(wr.status === 404 && (await wr.text()) === '', 'an unknown key with an old API: still 404');

// Joining: a sign-in Cloudflare shows reaches the account gets a new key; any other, an empty 404
const asked = [];
const realFetch = globalThis.fetch;
globalThis.fetch = async (u, i) => {
  asked.push(String(u));
  const ok = new Headers(i?.headers).get('Authorization') === 'Bearer good-signin-token-000';
  return new Response(JSON.stringify({ success: ok }), { status: ok ? 200 : 403 });
};
const joinAs = (token, body, api = '1') => worker.fetch(new Request(`${host}/_join`, { method: 'POST',
  headers: { Authorization: `Bearer ${token}`, 'Rekodr-Api': api }, body: JSON.stringify(body) }), wenv, ctx);
wr = await joinAs('bad-signin-token-0000', { name: 'PC two' });
T(wr.status === 404 && (await wr.text()) === '' && Object.keys(gate.s.keys).length === 1, 'a foreign sign-in: 404');
T(asked[0] === 'https://api.cloudflare.com/client/v4/accounts/acct', "the sign-in is checked on the Worker's account");
wr = await worker.fetch(new Request(`${host}/_join`, { method: 'GET' }), wenv, ctx);
T(wr.status === 404, 'join is a POST');
wr = await joinAs('good-signin-token-000', { name: 'PC two' }, '0');
T(wr.status === 426 && (await wr.json()).update === 'Rekodr', 'an old app joining is told to update');
wr = await joinAs('good-signin-token-000', { name: 'PC\u0007 two' });
const two = await wr.json();
T(wr.status === 200 && /^[0-9a-f]{64}$/.test(two.key) && two.id === (await sha(two.key)).slice(0, 16) &&
  gate.s.keys[await sha(two.key)]?.name === 'PC two' && two.bucket === 'clips',
  'joined: a new key, its name cleaned, the bucket named');
T((await w('GET', '/_s3/?list-type=2', {}, undefined, two.key)).status === 200, 'the new key works');
wr = await w('GET', '/_keys', {}, undefined, two.key);
const listedKeys = (await wr.json()).keys;
T(wr.status === 200 && listedKeys.length === 2 && listedKeys.find(k => k.me)?.id === two.id &&
  listedKeys.some(k => k.name === 'PC one' && !k.me), 'the keys listed, the caller marked');
// Joining again with the key before: that one goes
wr = await joinAs('good-signin-token-000', { name: 'PC two', old: await sha(two.key) });
const two2 = await wr.json();
T(wr.status === 200 && (await w('GET', '/_s3/?list-type=2', {}, undefined, two.key)).status === 404 &&
  Object.keys(gate.s.keys).length === 2, "a PC's key before goes when it joins again");
// Dropping: its own, or another PC's by id
T((await w('DELETE', '/_keys/me', {}, undefined, two2.key)).status === 204 &&
  (await w('GET', '/_keys', {}, undefined, two2.key)).status === 404, 'a PC drops its own key');
const three = await (await joinAs('good-signin-token-000', { name: 'PC three' })).json();
T((await w('DELETE', `/_keys/${KH.slice(0, 16)}`, {}, undefined, three.key)).status === 204 &&
  (await w('GET', '/_s3/?list-type=2')).status === 404 && Object.keys(gate.s.keys).length === 1,
  "another PC's key dropped by its id");
T((await w('GET', '/_keys', {}, undefined, '')).status === 404, 'keys listed only with a key');
// At most KEYS_MAX keys
const max = +/const KEYS_MAX = (\d+);/.exec(src)[1];
for (let i = 1; i < max; i++) await joinAs('good-signin-token-000', { name: `PC ${i}` });
wr = await joinAs('good-signin-token-000', { name: 'one too many' });
T(wr.status === 507 && Object.keys(gate.s.keys).length === max, 'no more than KEYS_MAX keys');
globalThis.fetch = realFetch;
// A key not used for KEY_IDLE days goes at the next UTC day; one used inside them stays
const idle = +/const KEY_IDLE = (\d+);/.exec(src)[1], dayAgo = n => new Date(Date.now() - n * 86400000)
  .toISOString().slice(0, 10);
gstore.set('s', { stored: -1, listed: '', open: {}, day: dayAgo(1), month: '', writes: 0, dayStart: 0, mine: {},
                  keys: { [KH]: { name: 'PC one', at: 0, used: dayAgo(idle - 1) },
                          ['c'.repeat(64)]: { name: 'gone PC', at: 0, used: dayAgo(idle + 2) } } });
gate = new Gate(gstate, wenv);
T((await w('GET', '/_keys')).status === 200 && gate.s.keys[KH] && !gate.s.keys['c'.repeat(64)],
  'a key unused for KEY_IDLE days is dropped; a recent one stays');
gstore.clear();
gate = new Gate(gstate, wenv);

// The cron's read (watch): the account's numbers and billing go to the Gate, which stops at a new charge
T(usageOf({ data: { viewer: { accounts: [{ ops: [{ sum: { requests: 5 }, dimensions: { actionType: 'GetObject' } },
  { sum: { requests: 2 }, dimensions: { actionType: 'PutObject' } }, { sum: { requests: 9 },
  dimensions: { actionType: 'DeleteObject' } }], total: [{ max: { payloadSize: 10, metadataSize: 1 },
  dimensions: { bucketName: 'clips' } }, { max: { payloadSize: 99, metadataSize: 0 }, dimensions: { bucketName:
  'clips' } }], workers: [{ sum: { requests: 7 }, dimensions: { scriptName: 'rekodr' } }, { sum: { requests: 3 },
  dimensions: { scriptName: 'other' } }], month: [{ sum: { requests: 4 }, dimensions: { objectName:
  'rekodr/Stream0000000000/clip.mp4' } }, { sum: { requests: 1 }, dimensions: { objectName: 'elsewhere.txt' } }],
  today: [], day: [] }] } } })?.plays['rekodr/Stream0000000000/clip.mp4'][0] === 4, 'plays read by file');
const u = usageOf({ data: { viewer: { accounts: [{ ops: [{ sum: { requests: 5 }, dimensions: { actionType:
  'GetObject' } }, { sum: { requests: 2 }, dimensions: { actionType: 'PutObject' } }], total: [], workers: [{ sum:
  { requests: 7 }, dimensions: { scriptName: 'rekodr' } }, { sum: { requests: 3 }, dimensions: { scriptName: 'x' } }]
  }] } } });
T(u.reads === 5 && u.writes === 2 && u.requests === 10 && u.rekodr === 7 && usageOf({}) === null,
  'the account usage read: reads, writes, requests');
const ch = chargesOf({ result: [{ ServiceFamilyName: 'R2', ServiceName: 'R2 Storage', BilledCost: '0.02' },
  { ServiceFamilyName: 'Workers', EffectiveCost: 0.5 }, { ServiceFamilyName: 'R2', BilledCost: 0 }] });
T(Math.abs(ch.amount - 0.52) < 1e-9 && ch.items[0].what === 'Workers' && ch.items[1].cost === 0.02 &&
  chargesOf({}) === null, 'charges summed by product');
seed();
gate = new Gate(gstate, wenv);
let cf = { reads: 1000, amount: 0 };
globalThis.fetch = async (u2, i) => {
  const s = String(u2);
  if (new Headers(i?.headers).get('Authorization') !== 'Bearer read-only') return new Response('{}', { status: 403 });
  if (s.endsWith('/graphql')) return Response.json({ data: { viewer: { accounts: [{ ops: [{ sum: { requests:
    cf.reads }, dimensions: { actionType: 'GetObject' } }], total: [], workers: [], month: [], today: [], day: [] }]
  } } });
  if (s.includes('/billable-usage?')) return Response.json({ result: cf.amount ? [{ ServiceFamilyName: 'R2',
    BilledCost: cf.amount }] : [] });
  if (s.endsWith('/subscriptions')) return Response.json({ result: [{ rate_plan: { id: 'workers_free' } }] });
  return new Response('{}', { status: 404 });
};
const status = async () => (await w('GET', '/_status')).json();
await watch(wenv);
T(!gate.s?.seen, 'no read-only token: the cron reads nothing');
wenv.CF_READ = 'read-only';
let st = await status();
T(st.reads === 1000 && st.seenAge >= 0 && st.billAge >= 0, "no read yet: /_status reads once itself");
await watch(wenv);
st = await status();
T(st.reads === 1000 && st.readCap === 8000000 && st.paid === 0 && st.bill.amount === 0 && !st.stop &&
  st.api[0] === 1 && st.watching, 'the cron read reaches /_status');
T((await w('GET', '/_status', {}, undefined, '')).status === 404, '/_status only with a key');
st = await (await w('GET', '/_status?reads=2000000')).json();
T(st.readCap === 2000000 && st.readsLine === 1800000, "the player's reads limit is set from the app");
gate.s.billAt = 0;
cf.amount = 0.03;
await watch(wenv);
st = await status();
T(st.stop?.why === 'charged' && Math.abs(st.stop.amount - 0.03) < 1e-9 && st.log.some(l => l.op === 'stop' &&
  l.why === 'charged'), 'a charge stops sharing, and the log says so');
T((await put('/_s3/rekodr/Charged000000000/a.txt', 1)).status === 507, 'stopped: no uploads');
wenv.GATE = { ...wenv.GATE };
await wbucket.put('rekodr/Charged000000000/clip.mp4', 'x');
T((await worker.fetch(new Request(`${host}/Charged000000000/clip.mp4`), wenv, ctx)).status === 404,
  'stopped: no views');
T((await w('POST', '/_status', {}, '{"resume":false}')).status === 404, 'resume needs resume: true');
st = await (await w('POST', '/_status', {}, '{"resume":true}')).json();
T(!st.stop && Math.abs(st.bill.base - 0.03) < 1e-9 && st.log.some(l => l.op === 'resume'),
  'resumed: re-armed at what billing shows');
await watch(wenv);
T(!(await status()).stop, 'the same charge again: no stop');
gate.s.billAt = 0;
cf.amount = 0.05;
await watch(wenv);
T((await status()).stop?.why === 'charged', 'a new charge after the resume stops again');
gate.s.bill.base = 0.05;
cf.reads = 1900000;
await watch(wenv);
T((await status()).stop?.why === 'reads', "near the player's monthly reads: stopped");
cf.reads = 1000;
await watch(wenv);
T(!(await status()).stop && gate.s.log.length <= +/const LOG_MAX = (\d+);/.exec(src)[1],
  'the reads fall back: the stop lifts');
globalThis.fetch = realFetch;
delete wenv.CF_READ;

// While sharing is stopped, a visit makes no bucket call at all, whatever it asks for; and the Gate is asked once for
// many visits. Each request here comes to a copy of the Worker that hasn't asked yet, and a Gate just started on a day
// it hasn't listed the bucket, with an unfinished upload that's due to be dropped.
const calls = { bucket: 0, gate: 0 };
const countCalls = o => new Proxy(o, { get: (t, k) => typeof t[k] !== 'function' ? t[k] : (...a) => {
  calls.bucket++;
  return t[k](...a);
} });
const visit = { ...wenv, BUCKET: countCalls(wbucket) };
const V = 'Visited000000000';
await wbucket.put(`rekodr/${V}/page.json`, files[`rekodr/${id}/page.json`]);
for (const f of ['clip.mp4', 'social.mp4', 'thumb.jpg']) await wbucket.put(`rekodr/${V}/${f}`, 'x');
await wbucket.put('rekodr/test-visit.txt', 'x');
const gateWith = stop => {
  gstore.set('s', { ...structuredClone(gstore.get('s')), day: '2020-01-01', listed: '2020-01-01', stored: 0,
                    stop: stop ? { why: 'charged', at: 1, amount: 1, items: [] } : null,
                    open: { old: { key: 'rekodr/x.mp4', size: 1, old: 0, at: 0, parts: {} } } });
  const g = new Gate(gstate, visit);
  visit.GATE = { idFromName: () => 'gate', get: () => ({ fetch: (u, i) => {
    calls.gate++;
    return g.fetch(new Request(u, i));
  } }) };
  calls.bucket = calls.gate = 0;
};
const later = [];
const go = (path, o = {}) => worker.fetch(new Request(host + path, o), visit, { waitUntil: p => later.push(p) });
for (const [what, path, open, off] of [['a page', `/${V}`, 200, 503], ['its state', `/${V}/state`, 200, 503],
                                       ['a clip', `/${V}/clip.mp4`, 200, 404],
                                       ['a picture', `/${V}/thumb.jpg`, 200, 404],
                                       ['a test file', '/test-visit.txt', 200, 503],
                                       ['an unknown id', '/Unknown000000000', 404, 503],
                                       ["an unknown id's clip", '/Unknown000000001/clip.mp4', 404, 404]])
  for (const o of [{}, { method: 'HEAD' }, { headers: bot }]) {
    const how = `${what}${o.method ? ' (HEAD)' : o.headers ? ' (Discord)' : ''}`;
    gateWith(false);
    let r = await go(path, o);
    await Promise.all(later.splice(0));
    T(r.status === open && calls.bucket > 0, `not stopped: ${how} reads the bucket (${r.status}, ${calls.bucket})`);
    gateWith(true);
    r = await go(path, o);
    await Promise.all(later.splice(0));
    T(r.status === off && r.headers.get('Cache-Control') === 'no-store', `stopped: ${how} answers ${r.status}`);
    T(calls.bucket === 0, `stopped: ${how} makes no bucket call (${calls.bucket})`);
  }
for (const stop of [false, true]) {
  gateWith(stop);
  for (let i = 0; i < 50; i++) await go(`/${V}${['', '/state', '/clip.mp4'][i % 3]}`);
  T(calls.gate === 1 && (calls.bucket === 0) === stop, `50 visits ask the Gate once (${calls.gate})`);
}
// A minute later one visit asks again while others go by the last answer, and a Gate that fails keeps it
const realNow = Date.now;
try {
  Date.now = () => realNow() + 61000;
  calls.gate = 0;
  const many = await Promise.all(Array.from({ length: 20 }, () => go(`/${V}`)));
  T(calls.gate === 1 && calls.bucket === 0 && many.every(r => r.status === 503), 'the answer renewed by one visit');
  const fine = visit.GATE.get;
  visit.GATE.get = () => { throw new Error('busy'); };
  Date.now = () => realNow() + 122000;
  T((await go(`/${V}`)).status === 503 && calls.bucket === 0, "a Gate that can't be asked leaves it stopped");
  visit.GATE.get = fine;
  // The app sees the stop and lifts it, and the pages are back within PAUSED_HOLD
  const app = (method, body) => go('/_status', { method, body, headers: { Authorization: `Bearer ${KEY}`,
                                                                           'Rekodr-Api': '1' } });
  // A stop on charges, as billing left it
  gateWith(true);
  const kept = gstore.get('s');
  kept.bill = { amount: 1, base: 0, items: [], at: 1 };
  kept.seen = null;
  T((await go(`/${V}`)).status === 503, 'stopped before the app asks');
  T((await (await app('GET')).json()).stop?.why === 'charged', 'the app sees the stop');
  T(!(await (await app('POST', '{"resume":true}')).json()).stop, 'the app lifts the stop');
  Date.now = () => realNow() + 183000;
  T((await go(`/${V}`)).status === 200, 'then the page is back');
} finally {
  Date.now = realNow;
}
gstore.clear();
gate = new Gate(gstate, wenv);

console.log(`${checks} worker checks, ${failed} failed`);
process.exit(failed ? 1 : 0);
