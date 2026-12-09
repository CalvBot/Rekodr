// Rekodr keys for Stream Deck: save the last so long, pause and resume recording, open the window.
//
// No dependencies: Stream Deck's bundled Node 24 has WebSocket built in, and this file speaks Stream Deck's
// plugin protocol directly. It talks to Rekodr over its named pipe (app\pipe.cpp): commands go in as lines
// ("save 30s"), and Rekodr sends its state and the result of each save back, so the keys show what happened.
// While Rekodr isn't running, every key shows it's offline, and a press starts Rekodr.
import fs from "node:fs";
import net from "node:net";
import path from "node:path";
import { spawn, execFileSync } from "node:child_process";
import { C, card, saveKey, tick, cross, film, track, sliders, dot, bars, ring, offlineKey } from "./render.mjs";

const argv = process.argv.slice(2);
const arg = k => argv[argv.indexOf(k) + 1];
const PORT = arg("-port"), UUID = arg("-pluginUUID"), REGISTER = arg("-registerEvent");
const PREFIX = "dev.calvbot.rekodr.";

// ---------- Stream Deck connection ----------
const sd = new WebSocket(`ws://127.0.0.1:${PORT}`);
const send = o => sd.readyState === 1 && sd.send(JSON.stringify(o));
const log = msg => send({ event: "logMessage", payload: { message: "[rekodr] " + msg } });
sd.onopen = () => {
  send({ event: REGISTER, uuid: UUID });
  send({ event: "getGlobalSettings", context: UUID });
  rekodr.connect();
};
sd.onclose = () => process.exit(0);
sd.onmessage = m => {
  try { onEvent(JSON.parse(m.data)); } catch (e) { log(e.stack); }
};

// ---------- Rekodr ----------
// The exe to start when Rekodr isn't running, the first that exists of: REKODR_EXE; the exe Rekodr last said
// it runs from (its state line's exe, kept in Stream Deck's global settings); the installed Rekodr (its Apps
// entry); and, for a plugin folder linked into the Rekodr repo, the build two folders up.
function exePath() {
  if (process.env.REKODR_EXE) return process.env.REKODR_EXE;
  const places = [rekodr.exe, installedExe()];
  let dir = import.meta.dirname;
  try { dir = fs.realpathSync(dir); } catch {}
  places.push(path.resolve(dir, "..", "..", "app", "build", "rekodr.exe"));
  return places.find(p => p && fs.existsSync(p)) || places.at(-1);
}

function installedExe() {
  try {
    const out = execFileSync("reg", ["query", String.raw`HKCU\Software\Microsoft\Windows\CurrentVersion\Uninstall\rekodr`,
      "/v", "InstallLocation"], { encoding: "utf8", windowsHide: true });
    const m = out.match(/InstallLocation\s+REG_SZ\s+(.+)/);
    return m ? path.join(m[1].trim(), "rekodr.exe") : "";
  } catch { return ""; }
}

const rekodr = {
  // waiting: Save keys whose save hasn't finished. accent: the app's accent colour, kept while Rekodr is away
  // exe: where Rekodr runs from. starting: a key started Rekodr and it hasn't connected yet
  pipe: null, connected: false, state: null, buffer: "", waiting: [], accent: C.accent, exe: "", starting: false,
  connect() {
    clearTimeout(this.retry);
    // REKODR_PIPE: a test copy's pipe (\\.\pipe\rekodr-test-<hash of its home>), for testing the plugin
    const pipe = this.pipe = net.connect(process.env.REKODR_PIPE || String.raw`\\.\pipe\rekodr`);
    pipe.setEncoding("utf8");
    pipe.on("connect", () => {
      this.connected = true;
      this.starting = false;
      clearTimeout(this.startTimer);
      pipe.write("hello streamdeck\n");
      if (this.then) pipe.write(this.then + "\n"); // the screen a key started Rekodr for
      this.then = "";
      renderAll();
    });
    pipe.on("data", d => {
      this.buffer += d;
      let nl;
      while ((nl = this.buffer.indexOf("\n")) >= 0) {
        const line = this.buffer.slice(0, nl);
        this.buffer = this.buffer.slice(nl + 1);
        try { this.onMessage(JSON.parse(line)); } catch (e) { log("bad line from rekodr: " + line); }
      }
    });
    pipe.on("error", () => {}); // not running: "close" follows
    pipe.on("close", () => {
      if (this.pipe !== pipe) return;
      const was = this.connected;
      this.connected = false;
      this.state = null;
      this.buffer = "";
      this.waiting.splice(0).forEach(k => k.finished(false));
      if (was) renderAll();
      this.retry = setTimeout(() => this.connect(), 2000);
    });
  },
  onMessage(m) {
    if (m.type === "state") {
      this.state = m;
      if (/^#[0-9a-f]{6}$/i.test(m.accent)) this.accent = m.accent;
      if (m.exe && m.exe !== this.exe) {
        this.exe = m.exe;
        send({ event: "setGlobalSettings", context: UUID, payload: { exe: m.exe } });
      }
      renderAll();
    }
    else if (m.type === "saved" && m.kind === "clip") {
      if (!m.ok) log("save failed: " + m.error);
      this.waiting.shift()?.finished(m.ok);
    }
  },
  // Sends a command to the running Rekodr, or starts Rekodr. Returns false if neither worked. Rekodr starts
  // only plainly or with `open` (any other command makes a copy that isn't running quit), so a key that opens a
  // screen starts it with `open` and sends its screen once the pipe connects; any other key starts it plainly,
  // which starts recording.
  command(text) {
    if (this.connected) { this.pipe.write(text + "\n"); return true; }
    const exe = exePath();
    if (!fs.existsSync(exe)) { log("Rekodr isn't running and " + exe + " doesn't exist"); return false; }
    const screen = ["open", "timeline", "options"].includes(text);
    this.then = screen && text !== "open" ? text : "";
    spawn(exe, screen ? ["open"] : [], { detached: true, stdio: "ignore" }).unref();
    this.starting = true;
    clearTimeout(this.startTimer);
    this.startTimer = setTimeout(() => { this.starting = false; renderAll(); }, 30000);
    renderAll();
    return true;
  },
};

// "23h", "45m", "now": how much footage the buffer holds.
function bufferLength() {
  const oldest = rekodr.state?.oldest_us;
  if (!oldest) return "";
  const mins = Math.floor((Date.now() * 1000 - oldest) / 60e6);
  if (mins < 1) return "";
  return mins < 60 ? mins + "m" : Math.floor(mins / 60) + "h";
}

// ---------- keys ----------
const keys = new Map();
const renderAll = () => keys.forEach(k => k.render());
setInterval(renderAll, 60000); // the buffer length on the Record key

function onEvent(e) {
  const k = keys.get(e.context);
  switch (e.event) {
    case "willAppear": {
      const Kind = KINDS[e.action?.slice(PREFIX.length)];
      if (!Kind) return;
      const key = new Kind(e.context, e.payload.settings || {});
      keys.set(e.context, key);
      key.render();
      break;
    }
    case "willDisappear": if (k) { k.gone = true; keys.delete(e.context); } break;
    case "didReceiveSettings": if (k) { k.settings = { ...k.defaults(), ...e.payload.settings }; k.render(); } break;
    case "keyDown": k?.down(); break;
    case "didReceiveGlobalSettings": if (!rekodr.exe && e.payload?.settings?.exe) rekodr.exe = e.payload.settings.exe; break;
    case "getConfigurationContext": configurationContext(e); break;
    case "invokeMethod": invokeMethod(e); break;
  }
}

// ---------- Stream Deck's assistant ----------
// Stream Deck's AI assistant asks how to set up a key (getConfigurationContext) and can call the methods
// listed there (invokeMethod). The settings schemas are the manifest's assistant/*.json files.
const METHODS = {
  get_rekodr_status: {
    description: "Reports whether Rekodr is running, recording or paused, and how much footage its replay buffer holds.",
    outputSchema: {
      type: "object",
      properties: {
        running: { type: "boolean" }, recording: { type: "boolean" }, paused: { type: "boolean" },
        buffer: { type: "string", description: "Footage held, such as 45m or 3h; empty when under a minute" },
      },
    },
    handler: () => ({
      running: rekodr.connected, recording: !!rekodr.state?.recording, paused: !!rekodr.state?.paused,
      buffer: bufferLength(),
    }),
  },
};

function configurationContext(e) {
  const name = e.action?.slice(PREFIX.length);
  let settingsSchema;
  try { settingsSchema = JSON.parse(fs.readFileSync(path.join(import.meta.dirname, "assistant", name + ".json"), "utf8")); }
  catch { return send({ event: "didReceiveConfigurationContext", id: e.id, payload: { error: { code: -32602, message: "Unknown action." } } }); }
  const methods = Object.entries(METHODS).map(([n, m]) => ({ name: n, description: m.description, outputSchema: m.outputSchema }));
  send({ event: "didReceiveConfigurationContext", id: e.id, payload: { result: { status: "configure", settingsSchema, methods } } });
}

async function invokeMethod(e) {
  const m = METHODS[e.payload?.name];
  let payload;
  if (!m) payload = { error: { code: -32601, message: "Unknown method." } };
  else {
    try { payload = { result: await m.handler(e.payload.arguments || {}) }; }
    catch (err) { payload = { error: { code: -32603, message: String(err?.message || err) } }; }
  }
  send({ event: "didInvokeMethod", id: e.id, payload });
}

class Key {
  constructor(ctx, settings) {
    this.ctx = ctx;
    this.settings = { ...this.defaults(), ...settings };
    this.lastImage = "";
    // Fill in defaults so the property inspector shows them.
    if (Object.keys(this.defaults()).some(k => !(k in settings)))
      send({ event: "setSettings", context: ctx, payload: this.settings });
  }
  defaults() { return {}; }
  image(svg) {
    if (svg === this.lastImage || this.gone) return;
    this.lastImage = svg;
    send({ event: "setImage", context: this.ctx, payload: { image: "data:image/svg+xml;base64," + Buffer.from(svg).toString("base64"), target: 0 } });
  }
  alert() { send({ event: "showAlert", context: this.ctx }); }
  down() {}
  render() {}
}

// Save: the last `length` of the buffer ("30s", "2m", "1h") as a clip. The key shows SAVING until Rekodr says
// the file is written, then a tick (or a cross) for a moment.
class Save extends Key {
  defaults() { return { length: "30s" }; }
  down() {
    const length = String(this.settings.length).trim() || "30s";
    const running = rekodr.connected;
    if (!rekodr.command("save " + length)) return this.alert();
    if (!running) return; // Rekodr is starting; it wasn't recording, so there's nothing to save yet
    clearTimeout(this.timer);
    this.phase = "saving";
    rekodr.waiting.push(this);
    this.timer = setTimeout(() => { // no answer: stop waiting
      rekodr.waiting = rekodr.waiting.filter(k => k !== this);
      this.finished(false);
    }, 10 * 60000);
    this.render();
  }
  finished(ok) {
    clearTimeout(this.timer);
    this.phase = ok ? "saved" : "failed";
    if (!ok) this.alert();
    this.timer = setTimeout(() => { this.phase = ""; this.render(); }, ok ? 2500 : 4000);
    this.render();
  }
  render() {
    const length = String(this.settings.length).trim() || "30s";
    if (this.phase === "saved") return this.image(card({ accent: C.green, label: "SAVED", body: tick(C.green) }));
    if (this.phase === "failed") return this.image(card({ accent: C.red, label: "FAILED", body: cross(C.red) }));
    if (this.phase === "saving") return this.image(saveKey(length, "SAVING", C.amber));
    if (!rekodr.connected) return this.image(offlineKey(rekodr.starting, rekodr.accent));
    if (rekodr.state?.paused) return this.image(saveKey(length, "PAUSED", C.amber));
    this.image(saveKey(length, "SAVE CLIP", rekodr.accent));
  }
}

// Record: shows whether Rekodr is recording and how much the buffer holds; a press pauses or resumes.
class Record extends Key {
  down() { if (!rekodr.command(rekodr.connected ? "toggle" : "resume")) this.alert(); }
  render() {
    const s = rekodr.state;
    if (!rekodr.connected) return this.image(offlineKey(rekodr.starting, rekodr.accent));
    if (!s) return this.image(card({ accent: C.grey, label: "STARTING", body: ring(C.grey) }));
    if (s.paused) return this.image(card({ accent: C.amber, label: "PAUSED", body: bars(C.amber) }));
    if (!s.recording) {
      return s.error
        ? this.image(card({ accent: C.red, label: "NO VIDEO", body: cross(C.red) }))
        : this.image(card({ accent: C.grey, label: "STARTING", body: ring(C.grey) }));
    }
    // Still recording, so the red dot stays; the frame and label say what needs a look
    if (s.strain) return this.image(card({ accent: C.amber, label: "SLOW PC", body: dot(C.red) }));
    if (s.backup === "failed") return this.image(card({ accent: C.amber, label: "BACKUP FAILED", body: dot(C.red) }));
    const held = bufferLength();
    this.image(card({ accent: rekodr.accent, label: held ? "REC  " + held : "REC", body: dot(C.red) }));
  }
}

// Open: the Rekodr window on one of its screens.
const SCREENS = {
  library: { command: "open", label: "CLIPS", icon: film },
  timeline: { command: "timeline", label: "TIMELINE", icon: track },
  options: { command: "options", label: "OPTIONS", icon: sliders },
};
class Open extends Key {
  defaults() { return { screen: "library" }; }
  screen() { return SCREENS[String(this.settings.screen).trim().toLowerCase()] || SCREENS.library; }
  down() { if (!rekodr.command(this.screen().command)) this.alert(); }
  render() {
    if (!rekodr.connected) return this.image(offlineKey(rekodr.starting, rekodr.accent));
    const s = this.screen();
    this.image(card({ accent: rekodr.accent, label: s.label, body: s.icon(rekodr.accent) }));
  }
}

const KINDS = { save: Save, record: Record, open: Open };
