// Builds marks.ttf, the brand marks the top bar's link buttons show (ui.cpp top_links) and Rekodr's own, from the
// SVGs in assets\marks: Simple Icons 16.37.0 (simple-icons on npm, CC0), Rekodr's mono logo
// (assets\icons\rekodr-logo.svg as one path), and Rekodr's own question mark for Help, drawn with the Ko-fi cup's
// stroke so it weighs the same as the marks beside it. Discord, GitHub and Ko-fi are their owners' trademarks, used
// as links to them under each brand's guidelines (github.com/logos, discord.com/branding, more.ko-fi.com/brand-assets).
//
// Each mark is one glyph filling the em square, at the code points ui.cpp's ICON_MARK_* name. The atlas merges the
// font into the icon font, so the marks are rasterized like every other icon, at the window's size. Curves become
// TrueType's quadratic ones, each within one font unit of the SVG's.
//
//   node app\fonts\marks.mjs
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const HERE = dirname(fileURLToPath(import.meta.url));
const MARKS = join(HERE, '..', '..', 'assets', 'marks');
const UPM = 2400; // each SVG's square view box fills the em
const GLYPHS = [['discord', 0xE000], ['github', 0xE001], ['kofi', 0xE002], ['rekodr', 0xE003], ['help', 0xE004]];
const MAX_ERR = 1; // font units a quadratic may stray from its cubic

// An SVG path's d as contours of segments, every curve a cubic: [{start, segs: [[c1, c2, end] or [end]]}]
function parsePath(d) {
    // Read as characters: an arc's two flags may be written with nothing between them and the next number ("00.5")
    let i = 0, cmd = '';
    const skip = () => { while (i < d.length && /[\s,]/.test(d[i])) i++; };
    const num = () => {
        skip();
        const m = /^[-+]?(?:\d*\.\d+|\d+\.?)(?:[eE][-+]?\d+)?/.exec(d.slice(i));
        if (!m) throw new Error(`number expected at ${i}`);
        i += m[0].length;
        return parseFloat(m[0]);
    };
    const flag = () => { skip(); return d[i++] === '1' ? 1 : 0; };
    const contours = [];
    let cur = null, x = 0, y = 0, sx = 0, sy = 0, lastC = null, lastQ = null;
    const lineTo = (nx, ny) => { cur.segs.push([[nx, ny]]); x = nx; y = ny; };
    const cubicTo = (c1, c2, e) => { cur.segs.push([c1, c2, e]); x = e[0]; y = e[1]; };
    for (skip(); i < d.length; skip()) {
        if (/[A-Za-z]/.test(d[i])) cmd = d[i++];
        const rel = cmd === cmd.toLowerCase();
        const ox = rel ? x : 0, oy = rel ? y : 0;
        let c = null, q = null;
        switch (cmd.toUpperCase()) {
        case 'M':
            x = ox + num(); y = oy + num(); sx = x; sy = y;
            cur = { start: [x, y], segs: [] };
            contours.push(cur);
            cmd = rel ? 'l' : 'L'; // pairs after a moveto are linetos
            break;
        case 'L': lineTo(ox + num(), oy + num()); break;
        case 'H': lineTo(ox + num(), y); break;
        case 'V': lineTo(x, oy + num()); break;
        case 'C': {
            const c1 = [ox + num(), oy + num()], c2 = [ox + num(), oy + num()], e = [ox + num(), oy + num()];
            cubicTo(c1, c2, e); c = c2;
            break;
        }
        case 'S': {
            const c1 = lastC ? [2 * x - lastC[0], 2 * y - lastC[1]] : [x, y];
            const c2 = [ox + num(), oy + num()], e = [ox + num(), oy + num()];
            cubicTo(c1, c2, e); c = c2;
            break;
        }
        case 'Q': case 'T': {
            const p = cmd.toUpperCase() === 'Q' ? [ox + num(), oy + num()]
                : (lastQ ? [2 * x - lastQ[0], 2 * y - lastQ[1]] : [x, y]);
            const e = [ox + num(), oy + num()];
            cubicTo([x + 2 / 3 * (p[0] - x), y + 2 / 3 * (p[1] - y)],
                [e[0] + 2 / 3 * (p[0] - e[0]), e[1] + 2 / 3 * (p[1] - e[1])], e);
            q = p;
            break;
        }
        case 'A': {
            const rx = num(), ry = num(), rot = num(), large = flag(), sweep = flag();
            const e = [ox + num(), oy + num()];
            for (const s of arcToCubics([x, y], rx, ry, rot, large, sweep, e)) cubicTo(...s);
            break;
        }
        case 'Z':
            if (x !== sx || y !== sy) lineTo(sx, sy);
            x = sx; y = sy;
            break;
        default: throw new Error(`path command ${cmd}`);
        }
        lastC = c; lastQ = q;
    }
    return contours;
}

// An SVG arc as cubics of at most 90 degrees each (the SVG spec's endpoint to centre conversion, F.6.5)
function arcToCubics(p0, rx, ry, rotDeg, large, sweep, p1) {
    if (p0[0] === p1[0] && p0[1] === p1[1]) return [];
    rx = Math.abs(rx); ry = Math.abs(ry);
    if (!rx || !ry) return [[p0, p1, p1]];
    const phi = rotDeg * Math.PI / 180, cos = Math.cos(phi), sin = Math.sin(phi);
    const dx = (p0[0] - p1[0]) / 2, dy = (p0[1] - p1[1]) / 2;
    const x1 = cos * dx + sin * dy, y1 = -sin * dx + cos * dy;
    const lambda = x1 * x1 / (rx * rx) + y1 * y1 / (ry * ry);
    if (lambda > 1) { rx *= Math.sqrt(lambda); ry *= Math.sqrt(lambda); }
    const num = rx * rx * ry * ry - rx * rx * y1 * y1 - ry * ry * x1 * x1;
    let k = Math.sqrt(Math.max(0, num / (rx * rx * y1 * y1 + ry * ry * x1 * x1)));
    if (!!large === !!sweep) k = -k;
    const cx1 = k * rx * y1 / ry, cy1 = -k * ry * x1 / rx;
    const cx = cos * cx1 - sin * cy1 + (p0[0] + p1[0]) / 2, cy = sin * cx1 + cos * cy1 + (p0[1] + p1[1]) / 2;
    const ang = (ux, uy, vx, vy) => Math.atan2(ux * vy - uy * vx, ux * vx + uy * vy);
    const t0 = ang(1, 0, (x1 - cx1) / rx, (y1 - cy1) / ry);
    let dt = ang((x1 - cx1) / rx, (y1 - cy1) / ry, (-x1 - cx1) / rx, (-y1 - cy1) / ry);
    if (!sweep && dt > 0) dt -= 2 * Math.PI;
    if (sweep && dt < 0) dt += 2 * Math.PI;
    const n = Math.ceil(Math.abs(dt) / (Math.PI / 2) - 1e-9);
    const step = dt / n, h = 4 / 3 * Math.tan(step / 4);
    const pt = (t) => [cx + rx * Math.cos(t) * cos - ry * Math.sin(t) * sin,
        cy + rx * Math.cos(t) * sin + ry * Math.sin(t) * cos];
    const der = (t) => [-rx * Math.sin(t) * cos - ry * Math.cos(t) * sin,
        -rx * Math.sin(t) * sin + ry * Math.cos(t) * cos];
    const out = [];
    for (let j = 0; j < n; j++) {
        const a = t0 + j * step, b = a + step;
        const pa = pt(a), pb = j === n - 1 ? p1 : pt(b), da = der(a), db = der(b);
        out.push([[pa[0] + h * da[0], pa[1] + h * da[1]], [pb[0] - h * db[0], pb[1] - h * db[1]], pb]);
    }
    return out;
}

// A cubic as quadratics: split into n equal pieces, each one quadratic, with n the fewest that stay within MAX_ERR
function cubicToQuads(p0, c1, c2, p3) {
    const at = (t) => {
        const u = 1 - t;
        return [0, 1].map((k) => u * u * u * p0[k] + 3 * u * u * t * c1[k] + 3 * u * t * t * c2[k] + t * t * t * p3[k]);
    };
    // One piece's error is at most sqrt(3)/36 of |p3 - 3 c2 + 3 c1 - p0|, which shrinks by n^3 when split n ways
    const d = Math.hypot(p3[0] - 3 * c2[0] + 3 * c1[0] - p0[0], p3[1] - 3 * c2[1] + 3 * c1[1] - p0[1]);
    let n = 1;
    while (Math.sqrt(3) / 36 * d / (n * n * n) > MAX_ERR) n++;
    const out = [];
    for (let j = 0; j < n; j++) {
        const t0 = j / n, t1 = (j + 1) / n, s = t1 - t0;
        const a = at(t0), b = at(t1);
        // the piece's own control points, from the derivative at each end
        const dA = deriv(p0, c1, c2, p3, t0), dB = deriv(p0, c1, c2, p3, t1);
        const q1 = [a[0] + dA[0] * s / 3, a[1] + dA[1] * s / 3], q2 = [b[0] - dB[0] * s / 3, b[1] - dB[1] * s / 3];
        out.push([[(3 * (q1[0] + q2[0]) - a[0] - b[0]) / 4, (3 * (q1[1] + q2[1]) - a[1] - b[1]) / 4], b]);
    }
    return out;
}
function deriv(p0, c1, c2, p3, t) {
    const u = 1 - t;
    return [0, 1].map((k) => 3 * u * u * (c1[k] - p0[k]) + 6 * u * t * (c2[k] - c1[k]) + 3 * t * t * (p3[k] - c2[k]));
}

// A mark's contours as TrueType points ({x, y, on}), in font units with y up, each contour's direction reversed
function glyphContours(svg) {
    const k = UPM / parseFloat(svg.match(/viewBox="0 0 ([0-9.]+)/)[1]);
    const tf = (p) => [p[0] * k, UPM - p[1] * k]; // SVG's y runs down, a font's up
    const out = [];
    for (const c of parsePath(svg.match(/ d="([^"]+)"/)[1])) {
        const pts = [{ p: tf(c.start), on: true }];
        let last = pts[0].p;
        for (const s of c.segs.map((s) => s.map(tf))) {
            if (s.length === 1) pts.push({ p: s[0], on: true });
            else for (const [q, e] of cubicToQuads(last, ...s)) pts.push({ p: q, on: false }, { p: e, on: true });
            last = s[s.length - 1];
        }
        let ip = pts.map((x) => ({ xy: x.p.map(Math.round), on: x.on }));
        const same = (a, b) => a.xy[0] === b.xy[0] && a.xy[1] === b.xy[1];
        // the closing point is the start again; and points that rounded onto their neighbour go
        if (ip.length > 1 && same(ip[0], ip[ip.length - 1])) ip.pop();
        ip = ip.filter((x, j) => !(x.on && j > 0 && ip[j - 1].on && same(x, ip[j - 1])));
        if (ip.length < 3) continue;
        out.push([ip[0], ...ip.slice(1).reverse()]);
    }
    return out;
}

function glyf(contours) {
    if (!contours.length) return { data: Buffer.alloc(0), xMin: 0, yMin: 0, xMax: 0, yMax: 0, points: 0 };
    const all = contours.flat();
    const xs = all.map((p) => p.xy[0]), ys = all.map((p) => p.xy[1]);
    const box = { xMin: Math.min(...xs), yMin: Math.min(...ys), xMax: Math.max(...xs), yMax: Math.max(...ys) };
    const n = all.length;
    const b = Buffer.alloc(10 + 2 * contours.length + 2 + n + 4 * n + 4);
    let o = 0;
    o = b.writeInt16BE(contours.length, o);
    for (const v of [box.xMin, box.yMin, box.xMax, box.yMax]) o = b.writeInt16BE(v, o);
    let end = -1;
    for (const c of contours) { end += c.length; o = b.writeUInt16BE(end, o); }
    o = b.writeUInt16BE(0, o); // no instructions
    for (const p of all) o = b.writeUInt8(p.on ? 1 : 0, o); // coordinates as 16-bit deltas
    let px = 0;
    for (const p of all) { o = b.writeInt16BE(p.xy[0] - px, o); px = p.xy[0]; }
    let py = 0;
    for (const p of all) { o = b.writeInt16BE(p.xy[1] - py, o); py = p.xy[1]; }
    return { data: b.subarray(0, o + ((4 - o % 4) % 4)), ...box, points: n };
}

// Big-endian 16 and 32-bit fields; negative 16-bit ones as two's complement
function u16(...v) {
    const b = Buffer.alloc(2 * v.length);
    v.forEach((x, j) => b.writeUInt16BE(x & 0xFFFF, 2 * j));
    return b;
}
function u32(...v) {
    const b = Buffer.alloc(4 * v.length);
    v.forEach((x, j) => b.writeUInt32BE(x >>> 0, 4 * j));
    return b;
}
const cat = (...bs) => Buffer.concat(bs);

const names = ['.notdef', ...GLYPHS.map(([n]) => n)];
const glyphs = [glyf([]), ...GLYPHS.map(([n]) => glyf(glyphContours(readFileSync(join(MARKS, n + '.svg'), 'ascii'))))];
const loca = [0];
for (const g of glyphs) loca.push(loca[loca.length - 1] + g.data.length);
const inked = glyphs.filter((g) => g.points);
const bbox = ['xMin', 'yMin', 'xMax', 'yMax'].map((k, j) => (j < 2 ? Math.min : Math.max)(...inked.map((g) => g[k])));
const first = GLYPHS[0][1], last = GLYPHS[GLYPHS.length - 1][1];
GLYPHS.forEach(([, cp], j) => { if (cp !== first + j) throw new Error('code points must run in order'); });

const nameRecs = [[1, 'Rekodr Marks'], [2, 'Regular'], [3, 'Rekodr Marks Regular'], [4, 'Rekodr Marks Regular'],
    [6, 'RekodrMarks-Regular']];
const nameStrs = nameRecs.map(([, s]) => Buffer.from(s, 'utf16le').swap16());
let nameOff = 0;
const tables = {
    head: cat(u32(0x00010000, 0x00010000, 0, 0x5F0F3CF5), u16(0x000B, UPM), u32(0, 0, 0, 0),
        u16(...bbox, 0, 8, 2, 1, 0)),
    hhea: cat(u32(0x00010000), u16(UPM, 0, 0, UPM, Math.min(...inked.map((g) => g.xMin)),
        Math.min(...inked.map((g) => UPM - g.xMax)), Math.max(...inked.map((g) => g.xMax)), 1, 0, 0, 0, 0, 0, 0, 0,
        glyphs.length)),
    maxp: cat(u32(0x00010000), u16(glyphs.length, Math.max(...glyphs.map((g) => g.points)),
        Math.max(...glyphs.map((g) => g.data.length ? g.data.readInt16BE(0) : 0)), 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0)),
    'OS/2': cat(u16(4, UPM, 400, 5, 0), u16(...Array(11).fill(0)), Buffer.alloc(10), u32(0, 0, 0, 0),
        Buffer.from('NONE'), u16(0x40, first, last, UPM, 0, 0, UPM, 0), u32(0, 0), u16(0, 0, 0, 32, 0)),
    hmtx: cat(...glyphs.map((g) => u16(UPM, g.xMin))),
    cmap: cat(u16(0, 1, 3, 1), u32(12),
        u16(4, 32, 0, 4, 4, 1, 0, last, 0xFFFF, 0, first, 0xFFFF, (1 - first) & 0xFFFF, 1, 0, 0)),
    loca: u32(...loca),
    glyf: cat(...glyphs.map((g) => g.data)),
    name: cat(u16(0, nameRecs.length, 6 + 12 * nameRecs.length),
        ...nameRecs.map(([id], j) => {
            const r = u16(3, 1, 0x409, id, nameStrs[j].length, nameOff);
            nameOff += nameStrs[j].length;
            return r;
        }),
        ...nameStrs),
    post: cat(u32(0x00030000, 0), u16(0, 0), u32(0, 0, 0, 0, 0)),
};

function checksum(b) {
    const p = cat(b, Buffer.alloc((4 - b.length % 4) % 4));
    let s = 0;
    for (let j = 0; j < p.length; j += 4) s = (s + p.readUInt32BE(j)) >>> 0;
    return s;
}
const tags = Object.keys(tables).sort();
const pow = 2 ** Math.floor(Math.log2(tags.length));
let offset = 12 + 16 * tags.length;
const dir = [u32(0x00010000), u16(tags.length, pow * 16, Math.log2(pow), (tags.length - pow) * 16)];
const body = [];
for (const t of tags) {
    const b = tables[t];
    dir.push(Buffer.from(t.padEnd(4)), u32(checksum(b), offset, b.length));
    const padded = cat(b, Buffer.alloc((4 - b.length % 4) % 4));
    body.push(padded);
    offset += padded.length;
}
const font = cat(...dir, ...body);
// head's checkSumAdjustment makes the whole font sum to 0xB1B0AFBA
const headAt = 12 + 16 * tags.length + tags.slice(0, tags.indexOf('head')).reduce((s, t) =>
    s + tables[t].length + (4 - tables[t].length % 4) % 4, 0);
font.writeUInt32BE((0xB1B0AFBA - checksum(font)) >>> 0, headAt + 8);
writeFileSync(join(HERE, 'marks.ttf'), font);
console.log(`marks.ttf: ${names.length} glyphs, ${font.length} bytes`);
