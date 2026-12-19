// Tests for what the Stream Deck plugin's Record key shows and does (record.mjs), and what a press does while Rekodr
// isn't connected (start.mjs), run by app\test.ps1 with Node.js.
// Prints "N key checks, M failed" and exits 1 if any failed.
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
presses("a Save key", ["save 30s"], "rekodr.exe", "");
presses("a Save key pressed again while it starts", ["save 30s", "save 30s", "save 2m"], "rekodr.exe", "");
presses("Open's Library", ["open"], "rekodr.exe open", "");
presses("Open's Timeline", ["timeline"], "rekodr.exe open", "timeline");
presses("Timeline, then Save", ["timeline", "save 30s"], "rekodr.exe open", "timeline");
presses("Save, then Options", ["save 30s", "options"], "rekodr.exe", "options");
presses("Save, then the Library", ["save 30s", "open"], "rekodr.exe", "open");
presses("Timeline, then the Library", ["timeline", "open"], "rekodr.exe open", "open");

console.log(`${checks} key checks, ${failed} failed`);
process.exit(failed ? 1 : 0);
