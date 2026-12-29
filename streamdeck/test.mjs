// Tests for what the Stream Deck plugin's Record key shows and does (record.mjs), and what a press does while Rekodr
// isn't connected (start.mjs), and the Save key in the plugin itself, between a made-up Stream Deck and a made-up
// Rekodr. Run by app\test.ps1 with Node.js.
// Prints "N key checks, M failed" and exits 1 if any failed.
import http from "node:http";
import net from "node:net";
import path from "node:path";
import { createHash } from "node:crypto";
import { spawn } from "node:child_process";
import { recordKey } from "./dev.calvbot.rekodr.sdPlugin/record.mjs";
import { startPress } from "./dev.calvbot.rekodr.sdPlugin/start.mjs";

let checks = 0, failed = 0;
function key(what, connected, starting, state, show, press) {
  checks++;
  const k = recordKey(connected, starting, state);
  if (k.show === show && k.press === press) return;
  failed++;
  console.log(`key test failed: ${what}: shows ${k.show}, a press does "${k.press}"`);
}
const state = more => ({ type: "state", paused: false, recording: false, waiting: false, error: "", ...more });
const old = more => { const s = state(more); delete s.waiting; return s; }; // a Rekodr whose state has no `waiting`

key("not running", false, false, null, "offline", "start");
key("pressed, Rekodr not up yet", false, true, null, "starting", "");
key("connected, no state yet", true, false, null, "starting", "");
key("recording is about to start", true, false, state(), "starting", "");
key("recording", true, false, state({ recording: true }), "rec", "toggle");
key("turned off", true, false, state({ paused: true }), "paused", "toggle");
key("turned off, capture still ending", true, false, state({ paused: true, recording: true }), "paused", "toggle");
key("Games only, no game", true, false, state({ waiting: true }), "waiting", "toggle");
key("Games only, no game, main down", true, false, state({ waiting: true, paused: true }), "waiting", "toggle");
key("no encoder works", true, false, state({ error: "no encoder" }), "novideo", "toggle");

key("older Rekodr, starting or waiting", true, false, old(), "starting", "toggle");
key("older Rekodr, recording", true, false, old({ recording: true }), "rec", "toggle");
key("older Rekodr, turned off", true, false, old({ paused: true }), "paused", "toggle");
key("older Rekodr, an error", true, false, old({ error: "no encoder" }), "novideo", "toggle");

// Presses one after another while Rekodr isn't connected: how it was started, and the screen asked for at the end
function presses(what, texts, starts, then) {
  checks++;
  const ran = [];
  let starting = false, last = "";
  for (const t of texts) {
    const p = startPress(starting, last, t);
    if (p.run) { ran.push(["rekodr.exe", ...p.run].join(" ")); starting = true; }
    last = p.then;
  }
  if (ran.join() === starts && last === then) return;
  failed++;
  console.log(`key test failed: ${what}: started ${ran.join() || "nothing"}, then "${last}"`);
}
presses("a Save key", ["save 30s"], "rekodr.exe tray", "");
presses("a Save key pressed again while it starts", ["save 30s", "save 30s", "save 2m"], "rekodr.exe tray", "");
presses("Open's Library", ["open"], "rekodr.exe open", "");
presses("Open's Timeline", ["timeline"], "rekodr.exe open", "timeline");
presses("Timeline, then Save", ["timeline", "save 30s"], "rekodr.exe open", "timeline");
presses("Save, then Options", ["save 30s", "options"], "rekodr.exe tray", "options");
presses("Save, then the Library", ["save 30s", "open"], "rekodr.exe tray", "open");
presses("Timeline, then the Library", ["timeline", "open"], "rekodr.exe open", "open");

// The plugin runs with a pipe of the test's own and no rekodr.exe to start, so it never reaches the real ones. Its
// Stream Deck is a WebSocket server that hears what the keys are told to show.
const PIPE = String.raw`\\.\pipe\rekodr-test-keys-` + process.pid;
const commands = [], shown = {};
let deck, client, buffer = Buffer.alloc(0);

function deckSend(o) { // one unmasked text frame
  const data = Buffer.from(JSON.stringify(o)), head = [0x81];
  if (data.length < 126) head.push(data.length);
  else head.push(126, data.length >> 8, data.length & 255);
  deck.write(Buffer.concat([Buffer.from(head), data]));
}
function deckRead(chunk) { // the plugin's frames: masked, each whole
  buffer = Buffer.concat([buffer, chunk]);
  while (buffer.length >= 2) {
    let at = 2, n = buffer[1] & 127;
    if (n === 126) { if (buffer.length < 4) return; n = buffer.readUInt16BE(2); at = 4; }
    else if (n === 127) { if (buffer.length < 10) return; n = Number(buffer.readBigUInt64BE(2)); at = 10; }
    if (buffer.length < at + 4 + n) return;
    const mask = buffer.subarray(at, at + 4), data = Buffer.from(buffer.subarray(at + 4, at + 4 + n));
    const text = (buffer[0] & 15) === 1;
    buffer = buffer.subarray(at + 4 + n);
    if (!text) continue;
    for (let i = 0; i < n; i++) data[i] ^= mask[i & 3];
    const e = JSON.parse(data);
    const key = shown[e.context] ??= { labels: [], alerts: 0 };
    if (e.event === "setImage") {
      const svg = Buffer.from(e.payload.image.split(",")[1], "base64").toString();
      key.labels.push([...svg.matchAll(/>([^<>]+)<\/text>/g)].at(-1)?.[1]); // the label is the last text
    } else if (e.event === "showAlert") key.alerts++;
  }
}
async function until(what, ok) {
  checks++;
  for (const end = Date.now() + 10000; Date.now() < end; await new Promise(r => setTimeout(r, 10))) if (ok()) return;
  failed++;
  console.log(`key test failed: ${what}: the keys showed ${JSON.stringify(shown)}, ` +
    `Rekodr heard ${JSON.stringify(commands)}`);
}
const now = k => shown[k]?.labels.at(-1);

const rekodr = net.createServer(c => {
  client = c;
  c.on("error", () => {});
  c.on("data", d => commands.push(...d.toString().split("\n").filter(Boolean)));
  c.write(JSON.stringify(state({ recording: true })) + "\n");
});
const server = http.createServer();
server.on("upgrade", (req, socket) => {
  const accept = createHash("sha1").update(req.headers["sec-websocket-key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
  socket.write("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n" +
    `Sec-WebSocket-Accept: ${accept.digest("base64")}\r\n\r\n`);
  deck = socket;
  socket.on("error", () => {});
  socket.on("data", deckRead);
});
await new Promise(r => rekodr.listen(PIPE, r));
await new Promise(r => server.listen(0, "127.0.0.1", r));
const plugin = spawn(process.execPath, [path.join(import.meta.dirname, "dev.calvbot.rekodr.sdPlugin", "plugin.mjs"),
  "-port", server.address().port, "-pluginUUID", "test", "-registerEvent", "registerPlugin"],
  { env: { ...process.env, REKODR_PIPE: PIPE, REKODR_EXE: PIPE + "-none.exe" }, stdio: "ignore", windowsHide: true });
try {
  await until("the plugin connects", () => deck && commands.includes("hello streamdeck"));
  const save = (context, length) =>
    deckSend({ event: "willAppear", action: "dev.calvbot.rekodr.save", context, payload: { settings: { length } } });
  const press = context => deckSend({ event: "keyDown", context });
  const answer = o => client.write(JSON.stringify({ type: "saved", kind: "clip", ...o }) + "\n");
  if (deck && client) {
    save("bad", "5x");
    save("good", "2M");
    await until("ready", () => now("bad") === "SAVE CLIP" && now("good") === "SAVE CLIP");
    press("bad");
    await until("a press", () => now("bad") === "SAVING" && commands.at(-1) === "save 5x");
    answer({ ok: false, error: "that isn't a length (try 30s, 2m, 1h)" });
    await until("a length that isn't one", () => now("bad") === "FAILED" && shown.bad.alerts === 1);
    press("good");
    await until("a press of the other", () => now("good") === "SAVING" && commands.at(-1) === "save 2M");
    answer({ ok: true, file: "C:\\a.mp4" });
    await until("a save that worked", () => now("good") === "SAVED" && !shown.good.alerts);
    await until("the failed one is ready again", () => now("bad") === "SAVE CLIP");
  }
} finally {
  plugin.kill();
}

console.log(`${checks} key checks, ${failed} failed`);
process.exit(failed ? 1 : 0);
