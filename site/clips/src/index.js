// Rekodr's clip links. https://c.rekodr.app/<bucket>/<path> plays rekodr/<path> from https://pub-<bucket>.r2.dev,
// the public address of a player's own R2 bucket, through Cloudflare's cache: a clip watched many times is read from
// the bucket about once per data centre every HOLD seconds, so views barely touch the player's free reads. Only the
// files Rekodr puts there are served (PATH, TYPES), each with its own type. Nothing is logged or stored here.

const HOLD = 600;                   // seconds a clip, picture or page is kept in the cache
const MISSING = 60;                 // seconds a missing file (a paused or removed link) is kept
const WAIT_MAX = 64 * 1024 * 1024;  // a first view asking for part of a file up to this size waits for it to be kept
const KEEP_MAX = 512 * 1024 * 1024; // the cache's largest file; bigger ones are read from the bucket each time

const TYPES = {
  '': 'text/html; charset=utf-8', // a clip's page, rekodr/<id>
  mp4: 'video/mp4',
  jpg: 'image/jpeg',
  js: 'text/javascript; charset=utf-8',
  txt: 'text/plain; charset=utf-8', // setup's check, rekodr/test-<random>.txt
};
const PATH = /^\/([0-9a-f]{32})\/((?:[A-Za-z0-9_-]+\/)*[A-Za-z0-9_-]+(?:\.(mp4|jpg|js|txt))?)$/;

export default {
  async fetch(request, env, ctx) {
    if (request.method !== 'GET' && request.method !== 'HEAD')
      return new Response(null, { status: 405, headers: { Allow: 'GET, HEAD' } });
    const url = new URL(request.url);
    const m = PATH.exec(url.pathname);
    if (!m || (m[3] === 'txt') !== m[2].startsWith('test-')) return new Response(null, { status: 404 });
    const [, bucket, path, ext = ''] = m;
    const v = url.searchParams.get('v');
    const key = `https://${url.host}/${bucket}/${path}` + (v && /^\d{1,6}$/.test(v) ? `?v=${v}` : '');
    const origin = `https://pub-${bucket}.r2.dev/rekodr/${path}`;
    const keep = ext !== 'txt'; // setup's check is never kept: it must see the bucket as it is
    const range = request.headers.get('Range');
    const cache = caches.default;
    const ranged = () => new Request(key, { headers: range ? { Range: range } : {} });

    if (keep) {
      const hit = await cache.match(ranged());
      if (hit) return reply(request, hit);
    }
    const res = await fetch(origin);
    if (res.status !== 200) {
      const status = res.status === 404 ? 404 : 502;
      const out = new Response(null, { status, headers: { 'Cache-Control': `public, max-age=${MISSING}` } });
      if (keep && status === 404) ctx.waitUntil(cache.put(key, out.clone()));
      return out;
    }

    const size = Number(res.headers.get('Content-Length') || 0);
    const headers = new Headers({
      'Content-Type': TYPES[ext],
      'Cache-Control': keep ? `public, max-age=${HOLD}` : 'no-store',
      'X-Content-Type-Options': 'nosniff',
      'Accept-Ranges': 'bytes',
    });
    const etag = res.headers.get('ETag');
    if (etag) headers.set('ETag', etag);
    if (size) headers.set('Content-Length', String(size));
    const whole = new Response(res.body, { status: 200, headers });
    if (!keep || !size || size > KEEP_MAX) {
      if (!range) return reply(request, whole);
      whole.body.cancel();
      return reply(request, await part(origin, range, headers));
    }
    if (range && size <= WAIT_MAX) {
      await cache.put(key, whole);
      return reply(request, (await cache.match(ranged())) || (await part(origin, range, headers)));
    }
    const [mine, kept] = whole.body.tee();
    ctx.waitUntil(cache.put(key, new Response(kept, { status: 200, headers })));
    if (!range || /^bytes=0-$/.test(range)) return reply(request, new Response(mine, { status: 200, headers }));
    mine.cancel();
    return reply(request, await part(origin, range, headers));
  },
};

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
