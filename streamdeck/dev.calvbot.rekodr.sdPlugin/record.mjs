// What the Record key shows and what a press does, from what is known of Rekodr. `state` is the last state line
// (app\pipe.cpp), null until one has come.
//   show: offline, starting, waiting, paused, novideo or rec
//   press: "start" (Rekodr), "toggle" (recording) or "" (nothing)
// While the key says STARTING a press does nothing: the first one is being answered, and a toggle would turn recording
// off. Nothing is sent that could turn on recording the player turned off. Waiting is Games only with no game in front.
// A state without `waiting` is from a Rekodr that can't tell it from starting: there a press toggles.
export function recordKey(connected, starting, state) {
  if (!connected) return starting ? { show: "starting", press: "" } : { show: "offline", press: "start" };
  if (!state) return { show: "starting", press: "" };
  if (state.recording && !state.paused) return { show: "rec", press: "toggle" };
  if (state.waiting) return { show: "waiting", press: "toggle" };
  if (state.paused) return { show: "paused", press: "toggle" };
  if (state.error) return { show: "novideo", press: "toggle" };
  return { show: "starting", press: "waiting" in state ? "" : "toggle" };
}
