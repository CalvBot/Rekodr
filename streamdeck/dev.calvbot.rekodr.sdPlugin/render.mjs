// Key art for the Rekodr keys: 144x144 SVGs, a flat dark card with a coloured bar along the bottom. Stream Deck
// draws SVG with a basic renderer, so this sticks to shapes, text and transforms (no filters, masks or CSS).

// accent is the app's default; the keys use the player's own from the pipe's state line once Rekodr has sent it.
// Red is for recording and failures whatever the accent, as in the app.
export const C = {
  bg: "#121419", text: "#e8eaee", dim: "#6b7280", accent: "#00897b",
  red: "#ff4b5c", amber: "#ffb938", green: "#4ade80", grey: "#9aa3b2",
};

const FONT = "Bahnschrift, Segoe UI, sans-serif";

export const esc = s => String(s).replace(/[&<>"]/g, c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" })[c]);

export function text(x, y, s, size, fill, extra = "") {
  return `<text x="${x}" y="${y}" text-anchor="middle" font-family="${FONT}" font-size="${size}" fill="${fill}" ${extra}>${esc(s)}</text>`;
}

export function card({ accent = C.grey, body = "", label = "", bar = 1 }) {
  return `<svg xmlns="http://www.w3.org/2000/svg" width="144" height="144" viewBox="0 0 144 144">` +
    `<rect width="144" height="144" fill="${C.bg}"/>` +
    body +
    (label ? text(72, 118, label, label.length > 9 ? 15 : 18, C.text) : "") +
    `<rect y="138" width="144" height="6" fill="${accent}" fill-opacity="${bar}"/>` +
    `</svg>`;
}

// A clock inside an arrow that turns back: "the last so long".
export function history(color, cx = 72, cy = 26, r = 12) {
  const p = a => [cx + r * Math.cos(a), cy + r * Math.sin(a)].map(v => v.toFixed(1)).join(" ");
  const from = p(Math.PI * 1.15), to = p(Math.PI * 0.85); // an open circle with its gap on the left
  const [fx, fy] = from.split(" ").map(Number);
  return `<g fill="none" stroke="${color}" stroke-width="3.2" stroke-linecap="round" stroke-linejoin="round">` +
    `<path d="M ${from} A ${r} ${r} 0 1 1 ${to}"/>` +
    `<path d="M ${(fx - 4.5).toFixed(1)} ${(fy - 6.5).toFixed(1)} L ${fx} ${fy} L ${(fx + 7).toFixed(1)} ${(fy - 1.5).toFixed(1)}"/>` +
    `<path d="M ${cx} ${cy - r * 0.55} L ${cx} ${cy} L ${cx + r * 0.42} ${cy + r * 0.3}"/></g>`;
}

export function tick(color, cx = 72, cy = 52) {
  return `<path d="M ${cx - 20} ${cy + 1} L ${cx - 6} ${cy + 15} L ${cx + 21} ${cy - 14}" fill="none" stroke="${color}" ` +
    `stroke-width="8" stroke-linecap="round" stroke-linejoin="round"/>`;
}

export function cross(color, cx = 72, cy = 52) {
  return `<path d="M ${cx - 16} ${cy - 16} L ${cx + 16} ${cy + 16} M ${cx + 16} ${cy - 16} L ${cx - 16} ${cy + 16}" fill="none" ` +
    `stroke="${color}" stroke-width="8" stroke-linecap="round"/>`;
}

// A strip of film: the clips window.
export function film(color, cx = 72, cy = 52) {
  return `<g fill="none" stroke="${color}" stroke-width="4.5">` +
    `<rect x="${cx - 23}" y="${cy - 23}" width="46" height="46" rx="10"/>` +
    `<g stroke-width="4" stroke-linecap="round" stroke-dasharray="3.5 6.5">` +
    `<path d="M ${cx - 12} ${cy - 14} L ${cx - 12} ${cy + 16}"/><path d="M ${cx + 12} ${cy - 14} L ${cx + 12} ${cy + 16}"/></g></g>`;
}

// The timeline: a track with a playhead.
export function track(color, cx = 72, cy = 52) {
  return `<g fill="none" stroke="${color}" stroke-width="4.5" stroke-linecap="round">` +
    `<path d="M ${cx - 26} ${cy - 10} L ${cx + 26} ${cy - 10}"/><path d="M ${cx - 26} ${cy + 4} L ${cx + 8} ${cy + 4}"/>` +
    `<path d="M ${cx - 26} ${cy + 18} L ${cx + 18} ${cy + 18}"/><path d="M ${cx + 2} ${cy - 22} L ${cx + 2} ${cy + 26}" stroke="${C.text}"/></g>`;
}

// Options: three sliders.
export function sliders(color, cx = 72, cy = 52) {
  const row = (y, knob) => `<path d="M ${cx - 24} ${y} L ${cx + 24} ${y}"/><circle cx="${cx + knob}" cy="${y}" r="6" fill="${C.bg}"/>`;
  return `<g fill="none" stroke="${color}" stroke-width="4.5" stroke-linecap="round">${row(cy - 16, -8)}${row(cy, 10)}${row(cy + 16, -2)}</g>`;
}

// Recording: a filled dot in a ring. Paused: two bars. Off: an empty ring.
export function dot(color, cx = 72, cy = 52) {
  return `<circle cx="${cx}" cy="${cy}" r="26" fill="none" stroke="${color}" stroke-width="4" stroke-opacity="0.45"/>` +
    `<circle cx="${cx}" cy="${cy}" r="15" fill="${color}"/>`;
}
export function bars(color, cx = 72, cy = 52) {
  return `<g fill="${color}"><rect x="${cx - 17}" y="${cy - 22}" width="12" height="44" rx="3"/>` +
    `<rect x="${cx + 5}" y="${cy - 22}" width="12" height="44" rx="3"/></g>`;
}
export function ring(color, cx = 72, cy = 52) {
  return `<circle cx="${cx}" cy="${cy}" r="24" fill="none" stroke="${color}" stroke-width="4.5"/>`;
}

// The Save key: the history arrow, the length in big type, and a line under it.
export function saveKey(length, label, accent) {
  const size = length.length > 3 ? 44 : 56;
  return card({
    accent, label,
    body: history(accent) + text(72, 84, length, size, "#ffffff", `font-weight="600"`),
  });
}

// Rekodr's logo (assets\icons\rekodr-logo.svg, 607 units square), size wide and centred on cx, cy.
export function logo(color, cx = 72, cy = 52, size = 60) {
  const k = size / 607.03;
  return `<g transform="translate(${cx - size / 2} ${cy - size / 2}) scale(${k.toFixed(5)})" fill="${color}">` +
    `<circle cx="303.52" cy="303.52" r="119.23"/>` +
    `<path d="M130,271.71c0-78.26,63.45-141.71,141.71-141.71h67.41c6.83,0,13.27-3.17,17.43-8.58l66.16-86.01C433.85,20.94,423.53,0,405.28,0h-131.79C201,0,131.09,28.18,79.78,79.38,28.34,130.72,0,199.04,0,271.71v133.57c0,18.25,20.94,28.56,35.41,17.43l86.01-66.16c5.41-4.16,8.58-10.61,8.58-17.43v-67.41Z"/>` +
    `<path d="M477.03,267.91v67.41c0,78.26-63.45,141.71-141.71,141.71h-67.41c-6.83,0-13.27,3.17-17.43,8.58l-66.16,86.01c-11.13,14.46-.81,35.41,17.43,35.41h133.57c72.58,0,140.81-28.26,192.13-79.58,51.32-51.32,79.58-119.55,79.58-192.13v-133.57c0-18.25-20.94-28.56-35.41-17.43l-86.01,66.16c-5.41,4.16-8.58,10.61-8.58,17.43Z"/></g>`;
}

// Any Rekodr key while Rekodr isn't running: the logo greyed out; a press starts Rekodr. starting: it was
// pressed and Rekodr is on its way, so the logo takes the accent.
export function offlineKey(starting = false, accent = C.accent) {
  return card({ accent: starting ? accent : C.dim, label: starting ? "STARTING" : "OFFLINE", body: logo(starting ? accent : C.dim) });
}
