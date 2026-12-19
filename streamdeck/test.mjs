// Tests for what the Stream Deck plugin's Record key shows and does (record.mjs), run by app\test.ps1 with Node.js.
// Prints "N key checks, M failed" and exits 1 if any failed.
import { recordKey } from "./dev.calvbot.rekodr.sdPlugin/record.mjs";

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

console.log(`${checks} key checks, ${failed} failed`);
process.exit(failed ? 1 : 0);
