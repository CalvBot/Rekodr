// Tests for the clip pages' Worker (worker.js) against a made-up bucket, run by test.bat with Node.js. Prints
// "N worker checks, M failed" and exits 1 if any failed.
import { readFileSync, writeFileSync, mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, dirname } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const src = readFileSync(join(here, 'worker.js'), 'utf8');
const dir = mkdtempSync(join(tmpdir(), 'rekodr-worker-'));
writeFileSync(join(dir, 'worker.mjs'), src.replace("import PLAYER from './player.txt';", "const PLAYER = 'player';") +
              '\nexport { presign };\n');
const FORMAT = +/const FORMAT = (\d+);/.exec(src)[1];
const { default: worker, presign, DayCount } = await import(pathToFileURL(join(dir, 'worker.mjs')).href);
rmSync(dir, { recursive: true, force: true });

let checks = 0, failed = 0;
function T(ok, what) {
  checks++;
  if (!ok) {
    failed++;
    console.log(`worker test failed: ${what}`);
  }
}

// R2's binding as the Worker uses it: get, and the object's size, etag, body and text. Each put is counted in
// files.puts, with its storage class.
function bucket(files) {
  return {
    async get(key) {
      const bytes = files[key];
      return bytes ? { key, size: bytes.length, httpEtag: `"${key.length}"`, body: new Blob([bytes]).stream(),
                       text: async () => new TextDecoder().decode(bytes) } : null;
    },
    async head(key) {
      const bytes = files[key];
      return bytes ? { key, size: bytes.length, uploaded: new Date(files.uploaded?.[key] ?? Date.now()) } : null;
    },
    async put(key, text, opts) {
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
  'rekodr/test-abc.txt': enc('rekodr setup test'),
  'other/secret.txt': enc('not served'),
};
const env = { BUCKET: bucket(files), ACCOUNT: 'acct', BUCKET_NAME: 'rekodr', S3_ID: 'key-id', S3_SECRET: 'secret' };
const ctx = { waitUntil() {} };
const host = 'https://rekodr.player.workers.dev';
const get = (path, headers = {}, method = 'GET') => worker.fetch(new Request(host + path, { method, headers }), env, ctx);

// A clip's page: built from its data, with the card's tags, the player and the policy; nothing kept on workers.dev
let r = await get(`/${id}`);
let body = await r.text();
T(r.status === 200 && r.headers.get('Content-Type') === 'text/html; charset=utf-8', 'page answers');
T(r.headers.get('Cache-Control') === 'no-store', 'no cache on workers.dev');
T(r.headers.get('Content-Security-Policy').includes("script-src 'self' 'sha256-") &&
  r.headers.get('Content-Security-Policy').includes("media-src 'self' https://acct.r2.cloudflarestorage.com;") &&
  r.headers.get('Content-Security-Policy').includes("img-src 'self' https://acct.r2.cloudflarestorage.com data:"),
  'page policy: its scripts, video and pictures from the bucket');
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
    r.headers.get('Content-Security-Policy').includes('media-src \'self\' https://acct.r2.cloudflarestorage.com'),
    `plain page for ${old}`);
}
T((await (await get('/NewFormat0000000')).text()).includes('<h1>Future &lt;b&gt;</h1>'), 'plain title escaped');
r = await get('/Paused0000000000');
body = await r.text();
T(r.status === 200 && !body.includes('<video') && body.includes("isn't playing"), 'paused page');

// Signing as AWS's own example of a signed link does
T(await presign({ host: 'examplebucket.s3.amazonaws.com', path: '/test.txt', region: 'us-east-1',
                  id: 'AKIAIOSFODNN7EXAMPLE', secret: 'wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY',
                  time: Date.UTC(2013, 4, 24), expires: 86400 }) ===
  'https://examplebucket.s3.amazonaws.com/test.txt?X-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Credential=' +
  'AKIAIOSFODNN7EXAMPLE%2F20130524%2Fus-east-1%2Fs3%2Faws4_request&X-Amz-Date=20130524T000000Z&X-Amz-Expires=86400' +
  '&X-Amz-SignedHeaders=host&X-Amz-Signature=aeeed9bbccd4d02ee5c0109b86d86835f995330da4c265957d157751f604d404',
  "AWS's signed link");

// Video and the picture: a redirect to a signed link to the bucket, made on the hour; a download asks for one
const hour = new Date(Math.floor(Date.now() / 3600000) * 3600000).toISOString().replace(/[-:]|\.\d{3}/g, '');
for (const [name, method] of [['clip.mp4', 'GET'], ['social.mp4', 'GET'], ['thumb.jpg', 'GET'], ['clip.mp4', 'HEAD']]) {
  r = await get(`/${id}/${name}?v=2`, {}, method);
  const to = new URL(r.headers.get('Location') || 'x:');
  T(r.status === 302 && r.body === null && to.origin === 'https://acct.r2.cloudflarestorage.com' &&
    to.pathname === `/rekodr/rekodr/${id}/${name}` && to.searchParams.get('X-Amz-Date') === hour &&
    to.searchParams.get('X-Amz-Expires') === '21600' && to.searchParams.get('X-Amz-Credential').startsWith('key-id/') &&
    /^[0-9a-f]{64}$/.test(to.searchParams.get('X-Amz-Signature')) &&
    !to.searchParams.has('response-content-disposition') &&
    r.headers.get('Cache-Control') === 'private, max-age=3000', `${method} ${name} redirects to a signed link`);
}
r = await get(`/${id}/clip.mp4?dl=1`);
T(new URL(r.headers.get('Location')).searchParams.get('response-content-disposition') ===
  'attachment; filename="clip.mp4"', 'a download');
r = await worker.fetch(new Request(`${host}/${id}/clip.mp4`), { BUCKET: env.BUCKET }, ctx);
T(r.status === 503 && !r.headers.get('Location'), 'no key, no link');
r = await get(`/${id}/thumb.jpg?dl=1`);
T(!new URL(r.headers.get('Location')).searchParams.has('response-content-disposition'), 'a picture is no download');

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

console.log(`${checks} worker checks, ${failed} failed`);
process.exit(failed ? 1 : 0);
