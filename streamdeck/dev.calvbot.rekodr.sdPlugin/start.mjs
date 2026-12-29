// What a press does while Rekodr isn't connected, from the key's command. `starting`: a key started Rekodr and it
// hasn't connected yet; `then`: the screen that waits for it.
//   run: what Rekodr is started with, null to start nothing
//   then: the screen to ask for once it has connected, "" for none
// Rekodr starts only with `open`, `tray` or nothing (any other command makes a copy that isn't running quit), so a key
// that opens a screen starts it with `open` and its screen follows; any other key starts it with `tray`, which starts
// recording without a window.
// While it is starting nothing is started: a second copy only tells the first to open its window. The last Open key
// pressed says the screen, and a Save key leaves it.
export function startPress(starting, then, text) {
  const screen = ["open", "timeline", "options"].includes(text);
  if (starting) return { run: null, then: screen ? text : then };
  return { run: screen ? ["open"] : ["tray"], then: screen && text !== "open" ? text : "" };
}
