// Tests for the clip pages' Worker (worker.js) against a made-up bucket, run by test.bat with Node.js. Prints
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
const worker = (await import(pathToFileURL(join(dir, 'worker.mjs')).href)).default;
rmSync(dir, { recursive: true, force: true });

let checks = 0, failed = 0;
function T(ok, what) {
  checks++;
  if (!ok) {
    failed++;
    console.log(`worker test failed: ${what}`);
  }
}

// R2's binding as the Worker uses it: get with a Range header, head, the object's size, range, body and text.
function bucket(files) {
  const obj = (key, bytes, range) => ({
    key, size: bytes.length, httpEtag: `"${key.length}"`, range,
    body: new Blob([range ? bytes.slice(range.start, range.end) : bytes]).stream(),
    text: async () => new TextDecoder().decode(bytes),
  });
  return {
    async head(key) { return files[key] ? { size: files[key].length } : null; },
    async get(key, opts = {}) {
      const bytes = files[key];
      if (!bytes) return null;
      const h = opts.range && opts.range.get('Range');
      if (!h) return obj(key, bytes);
      let m = /^bytes=(\d+)-(\d*)$/.exec(h), s = /^bytes=-(\d+)$/.exec(h);
      if (m) {
        const start = +m[1], end = m[2] ? Math.min(+m[2] + 1, bytes.length) : bytes.length;
        if (start >= bytes.length) throw new Error('range');
        return obj(key, bytes, { start, end, ...(m[2] ? { offset: start, length: end - start } : { offset: start }) });
      }
      if (s) return obj(key, bytes, { start: bytes.length - +s[1], end: bytes.length, suffix: +s[1] });
      throw new Error('range');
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
  [`rekodr/${id}/clip.mp4`]: enc('0123456789'),
  'rekodr/OldFormat0000000/page.json': enc(JSON.stringify({ version: 2, title: 'Old', social: 0 })),
  'rekodr/NewFormat0000000/page.json': enc(JSON.stringify({ format: 9, version: 1, title: 'Future <b>' })),
  'rekodr/OlderFormat00000/page.json': enc(JSON.stringify({ format: Math.max(FORMAT - 2, 0), title: 'x' })),
  'rekodr/Paused0000000000/page.json': pageData({ paused: true }),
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
T(r.headers.get('Content-Security-Policy').includes("script-src 'self' 'sha256-"), 'page policy');
T(body.includes('<title>Big &lt;win&gt;</title>') && !body.includes('<win>'), 'title escaped');
T(body.includes(`<meta property="og:video" content="${host}/${id}/social.mp4">`), 'card plays the small copy');
T(body.includes(`<video src="${host}/${id}/clip.mp4"`) && body.includes('<script src="/player.js" defer>'), 'video');
T(body.includes('"m":[[1.5,"Kill","kill"]]'), 'markers');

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
    !r.headers.get('Content-Security-Policy').includes('script-src'), `plain page for ${old}`);
}
T((await (await get('/NewFormat0000000')).text()).includes('<h1>Future &lt;b&gt;</h1>'), 'plain title escaped');
r = await get('/Paused0000000000');
body = await r.text();
T(r.status === 200 && !body.includes('<video') && body.includes("isn't playing"), 'paused page');

// Files: whole, a part, the end, past the end; HEAD with no body
r = await get(`/${id}/clip.mp4`);
T(r.status === 200 && await r.text() === '0123456789' && r.headers.get('Content-Length') === '10' &&
  r.headers.get('Content-Type') === 'video/mp4' && r.headers.get('Accept-Ranges') === 'bytes', 'whole file');
r = await get(`/${id}/clip.mp4`, { Range: 'bytes=2-5' });
T(r.status === 206 && await r.text() === '2345' && r.headers.get('Content-Range') === 'bytes 2-5/10' &&
  r.headers.get('Content-Length') === '4', 'a part');
r = await get(`/${id}/clip.mp4`, { Range: 'bytes=7-' });
T(r.status === 206 && await r.text() === '789' && r.headers.get('Content-Range') === 'bytes 7-9/10', 'from a point');
r = await get(`/${id}/clip.mp4`, { Range: 'bytes=-3' });
T(r.status === 206 && await r.text() === '789' && r.headers.get('Content-Range') === 'bytes 7-9/10', 'the end');
r = await get(`/${id}/clip.mp4`, { Range: 'bytes=50-' });
T(r.status === 416, 'past the end');
r = await get(`/${id}/clip.mp4`, {}, 'HEAD');
T(r.status === 200 && r.body === null && r.headers.get('Content-Length') === '10', 'HEAD');

// Only a clip's own files: not its data, nothing else in the bucket, nothing missing
for (const p of [`/${id}/page.json`, '/other/secret.txt', '/rekodr/test-abc.txt', `/${id}/other.mp4`, '/short',
                 '/AbCdEfGh1234567!', `/${id}/clip.mp4/x`])
  T((await get(p)).status === 404, `404 for ${p}`);
T((await get('/ZZZZZZZZZZZZZZZZ')).status === 404 && (await get('/ZZZZZZZZZZZZZZZZ/thumb.jpg')).status === 404,
  'a missing clip');
T((await get('/test-abc.txt')).status === 200, "setup's check");
T((await get(`/${id}`, {}, 'POST')).status === 405, 'POST refused');
r = await get('/player.js');
T(r.status === 200 && await r.text() === 'player' && r.headers.get('Content-Type').startsWith('text/javascript'),
  'player');

console.log(`${checks} worker checks, ${failed} failed`);
process.exit(failed ? 1 : 0);
