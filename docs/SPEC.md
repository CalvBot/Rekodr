# Rekodr spec

Rekodr records the screen and every app's audio all the time into a long buffer on disk. Later it turns parts of
that buffer into files worth keeping or sharing. This spec describes it: one native C++ program plus
ffmpeg.

## Sessions, clips and the library

### 1. Whole sessions
Keep a whole session from start to finish.

- **A session** is a named stretch of time: a start, an end and what it was of. That can be a game ("Overwatch")
  or a custom name ("Stream with Sam", "Tax return"). Sessions are created two ways:
  - **Automatically, for games only.** A game session starts when the game becomes the game being played (see
    "Which game"). It ends when the game has been gone for longer than the **session gap** (setting, default
    5 min). If the same game comes back within the gap, for example after a crash or restart, it is still the
    same session. So is turning recording off and on again within the gap: the time off isn't in the session's length
    or its video. Off for longer than the gap ends the session where recording stopped.
  - **By hand,** from the timeline or the library: pick in and out points, then pick a game or type a name.
    A session's start, end and name can be changed later the same way, including an automatic one.
- When an automatic session ends and lasted at least the **minimum session length** (setting, default 15 min), a
  desktop toast asks, laid out like Clip saved: *Session ended*, `Overwatch - 2 h 14 min`, **Review** and **Save**.
  - It appears in the corner of the popups' monitor and never takes the keyboard focus. If a game is in front, it
    waits until it isn't. It goes after 5 s, counted down by a ring round its Dismiss X, unless the mouse is on it.
  - **Review** opens Rekodr on the session in the timeline. With several sessions waiting, the toast shows the
    newest with "+N more", and Review opens the Library's unsaved sessions instead.
  - Closing or ignoring it leaves the session in the Sessions screen under *Not saved*. It shows how long the
    session will stay in the buffer before it's gone, and it can still be saved from there.
  - Per game: *Ask* (default), *Always save* or *Never*.
- **Save** copies the buffer into one MP4 with every audio track. The video isn't re-encoded, so the only cost is
  the disk copy. It goes to `Sessions\<year>\Overwatch 2026-11-15 19-02.mp4` (see Folders) and runs as a
  background job with progress. Buffer segments being copied are not deleted until the copy is done.
- **Sessions longer than the buffer** can only keep what's still in the buffer. The session's
  record still holds its real start and end, which can be set by hand, so the library shows how long it really
  lasted, and which part has footage.

### 2. Clips from the buffer
- **Quick save:** a hotkey, Stream Deck key or tray item saves the last *N* (30 s, 2 min, 1 h, any length) into
  `Clips\<year>\`. The video is stream-copied, so a save takes seconds.
- **Timeline:** a hotkey, Stream Deck key (`Rekodr timeline`) or tray item opens the window on the buffer timeline:
  - It shows the last hour, and zooms out to the whole buffer.
  - **Rows:** thumbnails, a band per game played, and one row per audio stream showing when each app made sound.
  - Drag to select a range and play to check it. **Save** writes it to `Clips\<year>` with every audio track.
    **Share** saves it the same way, then shares the clip like the editor's Share; its arrow picks the host for a link.
    **Edit** opens the range in the editor without saving first. **Session** makes it a session (pick a game or
    type a name).
  - **Live:** the Live switch or Home puts the playhead, drawn red, on the newest footage, the view following it.
    Home again, or clicking or dragging the playhead, leaves it there.
    While live, the preview shows what's being recorded, about 30 times a second.
- Thumbnails come from each 2 s segment's first keyframe. They are made only when the timeline needs them, at the
  zoom level shown, and cached in the buffer so they are deleted with their footage.

### 3. Library, editing and sharing
- **Library:** clips and sessions, newest first, filtered by game or session name, with search. It's a fixed-size
  scrolling grid with hover-scrub and a player.
- **Other apps' clips:** the videos in other recorders' folders show among the clips too, in place: OBS's
  recording folders, ShadowPlay's and Game Bar's Captures, found on the PC and each switched on by default, plus any
  folder added in Options > Storage > Folders. Discord's clips show too once its folder is picked there (Discord
  keeps it in its own data, which Rekodr doesn't read); Videos\Discord or Documents\Discord is taken if there is
  one. A folder right under one (ShadowPlay's folder per game) is read too, and names the game of the videos in it
  that have none. They get no playable copies; the library rescans when a file is added there while it shows.
- **Edits never change the original.** An edit is a small record: the pieces of the video kept, in the order they
  play, plus zoom keyframes and per-track volume and mute. It's saved automatically in the year's `Data` folder and
  reopens with the clip.
- **Simple and Advanced:** a switch at the top right of the editor. Simple is one in and one out, set with the
  handles, I and O, and cleared with Clear. An edit with more than one piece is shown and played with the pieces
  joined, and keys stay on the moment of the video they were set on. Going back to Simple from Advanced is silent
  when nothing would be lost; otherwise it asks, and Undo takes it back either way.
- **Advanced edits:** an Advanced edit is a sequence of items on tracks: V1, the picture, and one audio track per
  recorded track (not the Mix, which is rebuilt). Each item is a span of the video placed at a time on the
  sequence, with its own fade in, fade out and crossfade from the item before, and its own keys: zoom and colour on
  the picture, volume on audio. Items made together are linked and move together. Empty time plays as black and
  silence. Turning a Simple edit Advanced makes each piece a linked set, splits the keys at the cuts, and puts each
  track's volume times the Mix's into its audio keys. Going back to Simple joins the items back into pieces; when
  that would lose something (a gap, an unlinked move, keys that differ per item) it asks first. The edit file
  (`Data\<name>.rkdr`, plain text whose first line is `rkdr 1`) then says `mode = advanced`. Keep, Share and Link
  render it with the same graph: each track's items cut out, keyed and faded, then joined with xfade or concat; Keep
  writes every track as edited and a mix of the unmuted ones.
- **Advanced editing:** the timeline has a row per track with its items. A click selects an item with the items
  linked to it (Alt: the one alone; Ctrl or Shift: add to the selection). An item's body drags to move it and its
  edges drag to trim it, linked items with it; Shift catches the playhead and other items' edges. S splits the
  selected items at the playhead (all items there when none is selected), Delete removes the selected ones, and the
  right-click menu and the side panel's Items buttons split, link, unlink and delete. The side panel's sliders key
  zoom and colour on the picture item at the playhead and volume on each track's item there; its Transitions set
  the fades of the selected items. Under the picture row, a Zoom lane and a Colour lane (its gutter picks which
  colour value) show each picture item's keys and the line they make; each sound item shows its volume line and
  keys over its waveform. A key drags in time and value (Shift: time only, catching the playhead; Ctrl: value only),
  a click on one moves the playhead there, a double-click off one adds one (Ctrl-click too on the two lanes), and
  its right-click menu sets its ease (keys 1 to 5 as well) or deletes it, as Delete does.
  Playback follows the sequence: over a gap the picture is black and the clock
  moves the playhead, and each track's sound plays from its own item, so a track moved apart is heard where it was
  put. Open In writes the items as clips where they were put, each with its own keys and fades.
- **Zoom views:** the picture shows the zoom in one of two views, chosen under Zoom; the result is the same.
  *Crop* keeps the whole footage still and moves and scales the kept frame over it. *Footage* keeps the frame
  still and moves and scales the footage behind it. Outside the frame is dimmed, and dragging aims.
- **Colour:** brightness, contrast and saturation, each 0 to 200% (100% is as recorded), set with sliders under
  Colour that key the value at the playhead. The timeline has one Colour lane that shows the value picked in its
  gutter; its keys work like volume keys. The preview shows the colour, and Keep and Share render it. It isn't in
  the DaVinci XML.
- **Transitions:** Fade in and Fade out (from and to black) at the start and end, and at each cut a Cut, Fade
  (through black) or Crossfade, each with a length, set under Transitions for the cut nearest the playhead. A
  transition sits on its cut, half on each side, so the length of the edit doesn't change; a crossfade uses the
  footage just past each side of the cut and is held to what the video has there. The timeline shades fades dark
  and crossfades light. The preview shows the fades; a crossfade previews as a cut. Keep, Share and Link render
  them, and the XML has them as transitions.
- **Two ways out of the editor:**
  - **Keep:** writes the edited result as a new clip in `Clips\<year>` at original quality. A single trim is stream-copied
    where possible. Cuts or a zoom force a re-encode, done at the recording's quality. Every track is kept, and the Mix
    track is rebuilt from the volumes. Sessions are cut into clips this way.
  - **Share:** the same in the library (a clip as its saved edit has it) and the editor. Share never changes the
    length, picture size or frame rate, only the bitrate. A clip's *recommended size* is what it needs to look right:
    video at the bitrate in Options' Quality table (`share_kbps_<height>_30` and `_60`), which starts at YouTube's
    recommended upload bitrates: 1 / 1.5, 2.5 / 4, 5 / 7.5, 8 / 12, 16 / 24 and 35 / 53 Mbit/s for 360p, 480p, 720p,
    1080p, 1440p and 2160p at 30 / 60 fps. Between rows it goes along the pixel count, below 360p and above 2160p
    in proportion to it; between 30 and 60 fps along the frame rate, above 60 in proportion to it. Sound adds
    128 kbit/s. Under the *Max size* (`share_max_mb`, in MiB as Discord counts; 20, 50, 100, 500, 1024 or a custom
    size, default 20) Share makes a file at the recommended size; when *Lower quality to fit* (`share_min_quality`,
    a percent from 50 to 100, default 67, 100 = off) of it fits the max, a file squeezed to the max; further over,
    a link. Every file is a new H.264 copy with the edit applied and one stereo mix, in
    the cache's `Share copies` and on the clipboard, ready to paste; share copies never go in the Clips folder. The
    original is the untouched clip, shown in its folder. A file or link made for the same clip, edit and settings
    is given again at once (`made-shares.tsv` in the local folder); a new edit or new settings make a new one.
    Share files are kept 7 days from their last use (`share_keep_days`). Deleting a clip deletes its share files and
    its bucket links; uploader links can't be deleted and stay up, which the delete asks about.
  - **Link:** the edit is made into a copy Discord plays (H.264, one stereo mix), uploaded, and its link goes on the
    clipboard. The copy goes as is. With the player's own R2 bucket set up in Options: the bucket; uploaders aren't used.
    Without one: the first uploader that's on; with none, Share says to sign in with Cloudflare (from the library
    and the editor it opens Options there).
    When the bucket can't take a link (its keys unreadable, or the month's reads near `r2_read_cap`)
    the link fails with the reason rather than going to an uploader. The bucket is `Rekodr` (`r2_bucket` in the
    config file). Its public address is its r2.dev address or a custom domain connected to it in Cloudflare,
    picked under Options' Advanced; r2.dev is rate-limited by Cloudflare.
    An R2 link is a small preview page (`share_link_page`, on; off gives the .mp4 itself): the clip full width on a
    dark page with a plain "Rekodr" under it, and the tags chat apps read for a card with its title and a frame
    from a third of the way in (at most 1280 wide) that plays it. When the clip is bigger than Card video size
    (`social_copy_mb`: 50 MB, 100 MB, 200 MB, 1 GB or custom, 8 MB to 1 GB; 200), over 1080p or 1920 wide, or over
    14 Mbps, the card plays a smaller H.264 copy kept beside it in the bucket, made about 5% under that size.
    Uploader links are the .mp4. Reads of
    the page and its picture count with the clip's. A paused link's page names the clip and doesn't play it.
    The bucket holds what's left of the account's free 10 GB: 10 GB less what its other buckets hold (from
    Cloudflare's analytics) less 5%, never paid space; 2 GB until the account's total is read. Before each
    upload it's listed for its real size, and if the link, its page and picture would pass that, the oldest
    unpinned links are cleared until they fit; their entries stay so they can be shared again. A clip bigger than
    the space, or one only pinned links leave no room for, is refused with nothing uploaded. Uploads to the
    bucket run one at a time. How long a link lasts is picked in the Share menu; the last pick is the default.
    An R2 link can be paused (its file moved to a hidden name). Links pause by themselves so R2 costs nothing
    unexpected: all of them until the 1st when the account's reads this month near `r2_read_cap` (10 M, R2's
    free amount), and one until the next day past `r2_read_rate` reads in 24 hours (1 M); 0 turns either off.
    A paused link can still play for a while from copies Discord or a custom domain's cache already holds.
- **Favourites:** games and folders can be favourites, marked with a star and kept at the top of the list on the
  left in the order they were added (`favourites.txt` in the config folder).
- **Display names:** a card can carry a name typed by hand, shown in place of its file name; the file keeps its
  name. They're kept in `names.txt` in the config folder, keyed by each file's size and time.
- **Comments:** a clip or session can carry a note, over several lines, separate from its
  display name. It's written from the card's menu (Comment...) or the editor's side panel, shown under the
  player's title and as a note mark on the card, and search finds it. Kept in `comments.txt` in the config folder.
- **Selecting:** cards can be selected to act on together, with the tick box in a card's corner, Ctrl + click,
  Shift + click for a range (ticked, or unticked when the clicked card is ticked), or Ctrl + A for every card shown;
  Esc clears it. While any is selected, a click on a card ticks it, and a bar in place of the filters changes their
  game, moves them to a folder or out of the open one, or deletes them. Dragging a selected card takes them all to a
  folder. The selection belongs to Clips or Sessions and clears when the view or a filter changes.
- **Playable copies:** with *Render edits* on (`render_edits`, default on), `Clips\<year>` always holds what plays
  anywhere as it was meant. An unedited clip stays as it is. An edited clip's `Clips\<name>.mp4` is its edit
  rendered as Keep makes it, and the untouched original is `Clips\<year>\Source\<name>.mp4`; the library lists the clip
  once, and its edit, pictures and records keep to the original. A render runs once the edit has settled (the
  editor off the clip; for a clip already rendered, also 30 s after the edit's last change), one at a time at low
  priority, never while a game is played or another save waits: those stop it and it's made again later. It's made
  in `Data\Rendering`, then swapped in with the original moved into `Source` in the same step, so `Clips` never
  lacks the file and a failed render changes nothing. `Data\<name>.render.txt` notes the edit it was made from; a
  changed edit is rendered again. An edit reset to nothing, or Render edits off, puts the original back over the
  render. Show in folder shows the playable copy; Share's Original is the original. Deleting or renaming a clip
  takes both files with it.
- Originals are only deleted when you delete them, and they go to the Recycle Bin.

## Folders

Everything Rekodr saves goes under one folder (setting, default `<Videos>\Rekodr`), videos in a folder per year:

```
<Videos>\Rekodr\Clips\2026\<Game> 2026-11-15 21-04-10.mp4    clips (quick saves, timeline saves, Keep)
<Videos>\Rekodr\Clips\2026\Source\                          edited clips' originals (Playable copies)
<Videos>\Rekodr\Sessions\2026\<Name> 2026-11-15 19-02.mp4    sessions
<Videos>\Rekodr\Data\                                       everything that isn't video
<buffer>\                                                      the rolling buffer (format below)
%APPDATA%\Rekodr\config                                      settings
%LOCALAPPDATA%\Rekodr\                                       log, crash dumps
%LOCALAPPDATA%\Rekodr\cache\                                 the cache: what Rekodr can make again (setting)
```

`Data` holds one small text file per clip or session, named after the video, for every year:
- **Edit records:** pieces, zoom keyframes, track volumes.
- **Render notes:** which edit a clip's playable copy was made from. `Data\Rendering` holds a render being made.
- **Session records:** name, whether it's a game or custom, the real start and end, and which part has footage.
  This includes sessions not saved yet, so a session can be defined before, or without, saving its video.

The year is the year the footage starts in.

Clips are named after the game played most in them, or `Desktop`. Sessions are named after the session. Files are tagged in the MP4:
- **Genre:** the game (Explorer can group by it).
- **Title:** `Overwatch - 15 Nov 2026 21:04`.
- **Description:** every game in the file.

The Library files a video under its tagged game, else the `{game}` its name holds by the file name template (`Clip` or
none is `Desktop`). A name the template doesn't read is listed as **Other**. `games.txt` overrides both.

A game typed in the game picker rather than picked from its rows is a custom game (`custom_games.txt`): it shows a
controller glyph, and no art is looked up for it or vote sent. Enter picks the row that is lit.

## Recording (always on)

- **What is recorded:** Games and desktop (default), or Games only: only while a recognised or player-marked game is
  in front or its window is recorded; otherwise there is no video, audio or mic, and the status says *Waiting for
  a game*. The video is the monitor picked in Options, also when the game is on another, or with Capture game
  windows on the game's window (never with Desktop Duplication, which only takes the monitor). While recording is off,
  by the player or waiting in Games only, nothing about what runs or is in front is kept, sent or logged
  (`app/keep.cpp`). When it comes on again, everything starts fresh, but for a session that was open and less than the
  session gap off.
- **Video:** Windows Graphics Capture (FFmpeg's `gfxcapture`), or Desktop Duplication (`ddagrab`) when that
  fails -> the GPU's encoder, no B-frames, a keyframe every 2 s -> 2 s `.mkv` segments in `buffer\video\<run>\`, with
  clusters of up to 1 s written out as they're made. All of it runs through FFmpeg's libraries on a thread of the
  recorder. A run is one capture; a new one starts after the lock screen, UAC prompts, a display change or a GPU
  driver reset, each on a new D3D11 device. When the screen changes and Graphics Capture sends no frame for
  10 s, the capture is built again in place and the run goes on. Switching between games, the mouse setting and
  the encoder's options (a game's own bitrate too) are taken in place as well, once they've held for 1.5 s: the new
  capture after its first frame, the new encoder at the next segment. Another codec, encoder, frame rate, picture
  size, capture method or buffer folder starts a new run. A run can hold several games: which game footage belongs
  to comes from `activity.tsv` by time. Each run records the shared clock's time of its first frame in
  `anchor.txt`, and the segment muxer lists finished segments in `list.csv`. The files are written on a thread of
  their own, behind a queue of 1,200 packets or 32 MB at most, so a drive that is slow for a few seconds costs no
  frames. With the queue full the capture waits and frames are lost: the log and the "Can't keep up" chip say so
  until the drive keeps up again. A stop waits up to a minute for such a drive, but
  5 s when the next run goes into another buffer folder, and the top bar doesn't say "Recording" meanwhile.
  A game's window is recorded or nothing is: one that closes records nothing until another is asked for, and one
  Graphics Capture can't record is recorded through its monitor only while it's in front. With capture on auto, such
  a game is remembered (`capture.tsv` in the local folder) and starts on its monitor next time; its window is tried
  again once a week and on a new Windows build, and a window recorded for 10 minutes is forgotten. Nothing after a stop is
  written, and a run stopped before its second frame is deleted.
- **Encoder:** at start each encoder gets a one-frame test encode on the capture GPU, in the order NVENC, AMF,
  QSV, CPU. The first that works is used, unless one is forced in settings. The options per vendor are in
  `app/recorder.cpp`.
- **Audio:** WASAPI process loopback per app (including its child processes), plus the mic. Each stream is encoded
  to Opus in 10 s segments in `buffer\audio\<stream>\`, timed to the wall clock from WASAPI packet timestamps.
  - A save decodes a stream's segments as one, skipping nothing at the joins, and places its sound by sample count.
  - A stream starts when an app plays sound and ends 30 s after it goes quiet or exits.
  - Excluded apps and Rekodr's own playback are never recorded.
  - While the PC is locked, or another account is on screen, the mics, the apps' sound and the webcam aren't recorded,
    and the mic and camera are let go. They start again by themselves after it.
- **Which game:** every 2 s, the game being played is the game whose window is in front. Failing that, it's the last
  one played if it's still running, then any running game, then the desktop. Changes are logged to
  `buffer\activity.tsv` while recording is on. This log drives file names, tags, sessions and per-game bitrate.
  Only this Windows account's programs count: with two accounts signed in at once, a game, an app's sound or a
  game's log in the other one is never recorded, marked or counted as played here.
- **Buffer length:** a limit by size or by hours (setting). By default it is by size: a quarter of the drive's free
  space, from 10 to 200 GB. Footage past the limit is deleted, oldest first, so a
  session longer than the buffer keeps only what is still in it; its real start and end can be set by hand (see
  Sessions). A disk-space floor (setting, default 50 GB free, or a fifth of the free space on a small drive) deletes
  the oldest footage early rather than fill the drive. 24 h at 20 Mbps is about 216 GB.
- **Buffer folder:** `buffer` in the save folder, or `%LOCALAPPDATA%\Rekodr\buffer` when the save folder is on no
  drive letter. When the setup changes the save folder, the buffer goes along, unless the player put it somewhere else
  in Options. Once it is there it is sized for the new drive's free space as on a first start, its own footage counting
  as free, unless the player set its size or the folder already held a buffer. Footage past the new size is deleted,
  oldest first. A save folder changed in Options > Storage leaves the buffer where it is. The Buffer folder setting in
  Options sets it anywhere: a folder picked or typed there gets a `Rekodr\buffer` folder inside it, unless it is
  named `buffer` or already holds a buffer and has nothing else in it. Only what Rekodr made in the buffer folder
  is ever moved, pruned or deleted (by an old buffer's Delete, or uninstall): its logs, and the run folders in
  `video`, `audio` and `cam` that have a segment, an `anchor.txt` or a `meta.json` of Rekodr's. Anything else in
  the folder stays. Whenever the folder changes, the footage moves with it, with its
  progress on the Buffer folder row: renamed at once on the same drive; on another drive copied while recording
  goes on, then switched in a pause of a moment, and only then deleted from the old folder. A drive without room
  for the footage and 2 GB more keeps the buffer where it was. Another folder picked in the setup during a move stops
  it: the copies made are deleted, and the buffer goes from where it was to the folder picked last. A move already past
  its switch is finished first. A move that was cut off goes on at the next start. While an update is on trial none
  starts by itself.
  A folder that already holds a buffer is recorded into as it is, under the same limits, and the footage in the old
  folder stays there. The timeline shows the footage all along. While its
  drive is missing (an unplugged USB drive), the buffer records to
  `%LOCALAPPDATA%\Rekodr\buffer` and goes back when the drive returns.
- **Track layout in every saved file:**
  1. Mix: every track below except the mics other than the main one (Options: Main mic) and the raw mic tracks
  2. Mic (Windows' default input), mono unless set otherwise
  3. One track per other input turned on in Options (mono or stereo, set for each)
  4. One track per chat app or person (Discord, each Discord person, Teams and the like), mono unless set otherwise
  5. One track per game
  6. One track per other app

  A mic that isn't the main one is titled "<name> (extra)": on its own track, in no Mix, written as it is by Keep.
  Tracks 1 and 2 are always present, silent if unused. A file has at most 32 tracks (what the editor reads); other
  apps past that share one last track, "Other".

## Architecture

**Roles of one exe, plus ffmpeg.** `rekodr.exe` is main: the window, tray and library. It starts `rekodr.exe
record`, the recorder, which runs the screen capture, the apps' sound and the mic, the webcam, the encoder
detection, the buffer's pruning, the hotkeys, the pipe, the layers (the Front window, Activity and the plugins), the
markers with their toast and Auto markers' listening to the games in a process of its own (`app/record.cpp`). The recorder keeps recording when main crashes, and main reattaches to
it when it starts again; main restarts a recorder that dies or stops responding, and notes the stretch without
video in the buffer's gaps.tsv. They talk over a named pipe and share the webcam's state and picture in a named
mapping; footage stays in the buffer's files, which both read.
Saves run FFmpeg's libraries inside main (`media.cpp`): one runner that demuxes, decodes, filters, encodes and
muxes, with the video copy and the sound mix on threads of their own, so a save takes about as long as its video
copy. A finished clip, session, Keep or render is written to its drive before it gets its name, which can take
seconds on a hard disk. A copy to share isn't waited for. The recorder captures the screen and encodes the sound with the
same libraries; each role ties its children to itself with a job object, so they die with it. Keep, Share, a link's
copy and a render run the same runner in an export worker,
`rekodr.exe export`: a short-lived child that reads its job on stdin, runs it below normal priority, one at a time,
and passes progress back on its stdout pipe. Probes, thumbnails, timeline frames, waveforms, the mic test's filters
and short copies run in one too, without waiting for the turn. Killing a worker fails only that export. An
export's re-encode is made on the CPU when the GPUs' video encoders are half busy or more (recording wins), and
again on the CPU when the GPU encoder fails.

**One state struct, one owner.** The main thread owns `App` and is the only thread that changes it. Worker threads
keep their own private data (WASAPI clients, ffmpeg pipes). They report events to the main thread through a queue,
which wakes it. The UI draws straight from `App`, and buttons change `App` directly. There is no API, no copies of
state, no polling and no optimistic updates.

```cpp
struct App {
    Config     config;        // live settings; Options edits these fields and they're saved on change
    Recorder   recorder;      // the recorder role, current run, encoder in use, paused, last error
    AudioState audio;         // live streams: app, kind, start time, last sound
    BufferIdx  buffer;        // video runs/segments and audio streams on disk, total size, oldest time
    Activity   activity;      // game-over-time (from activity.tsv) and the game being played now
    Session    sessions[256]; // name, game or custom, start, end, footage range,
                              // state: open / ended (asking) / saving / saved / expired
    Library    library;       // clips and sessions on disk, with probed info and game
    Job        jobs[32];      // kind, progress, ffmpeg child, result path or error
    AppInfo    apps[512];     // known apps: exe, category, icon, last heard
    Ui         ui;            // window shown, screen, selection, timeline view, editor state
};
```

**Threads:**
- **Main:** the message loop (tray, commands from a second launch and from the recorder, worker events), plus the
  window, which is drawn only while shown.
- **Recorder:** in the recorder role, starts a capture on a thread of its own and a new one when it ends, and
  watches its counters for a stall, a frozen picture or an encoder that can't keep up.
- **Audio:** one per stream, encoding its Opus in-process.
- **Jobs:** one per running save or encode. A save's media work adds a thread per input it reads, one for its
  filter graph and one per track it encodes.
- **Watcher:** every 2 s, the game being played and the apps playing sound.

**The window** is created hidden at startup and shown on demand, so it appears in well under 100 ms.
- Dear ImGui on D3D11.
- While hidden, it draws nothing and frees decoders and thumbnail textures.
- While shown, it redraws only on input, worker events or playback, never in a constant loop.

**Video playback** uses Media Foundation with hardware decoding into D3D11 textures on the UI's device, both for
clips and for buffer segments. Scrubbing uses thumbnail strips.

**Outside control:** `rekodr.exe <command>` (`save 90s`, `timeline`, `open`, `pause`, `quit`; [SCRIPTING.md](SCRIPTING.md) lists them all) finds the running
copy, hands it the command as a `WM_COPYDATA` message and exits. With no running copy, it starts Rekodr; a `save`
goes to the recorder's pipe instead while the recorder runs on its own. The recorder holds the hotkeys
(`RegisterHotKey`, a mouse hook and XInput for buttons) and serves the pipe. While main is up it hands their
commands to main; while main is down it runs the saves itself, and the other commands are dropped.

Programs that also show Rekodr's state use the named pipe `\\.\pipe\rekodr` (`app/pipe.cpp`): the same commands
go in, a line each, and Rekodr sends back its state (recording, paused, the game, how far back the buffer goes)
and the result of each save as lines of JSON. The Stream Deck plugin in `streamdeck/` uses it. A pipe is local to
the PC, so this is not a network API. Both this pipe and the recorder's can be opened only by programs run by
the Windows account Rekodr runs as. Rekodr never joins a pipe another program made under either name, and as a
client it uses one only when the program serving it runs as the same account. No line on the pipe names a program
to run: the Stream Deck plugin starts the installed Rekodr, found by its Apps entry.

`save <from> <to>` saves an exact stretch, given as two Unix times in seconds with an optional fraction, so a
program that asks late (lifelog's voice commands) still gets the moment it meant. One number is still a length. An
end in the future is cut to now; a start older than the buffer is moved up to its oldest footage; a stretch that has
left the buffer fails. Every clip's `saved` line carries `from_us`, `to_us` (what was saved) and `trimmed` (the start
was moved), and a range that can't be saved still gets a failed `saved` line.

**Crashes:**
- Asserts state what was expected and what was found, and go to the log.
- A crash writes a minidump and the log line.
- After a crash the app starts itself again (once, if the new copy also crashes within a minute).
- The recorder and export workers stop with Rekodr's job when it closes, so no orphan is left. The restarted
  copy records again within a few seconds, and the buffer on disk is kept. A self-update leaves the same short gap.

## Screens
One window with a header (status, pause, Help, links to Discord, GitHub and Ko-fi, Options):

- **Library:** Clips and Sessions, with date, game and order dropdowns, search, a scrolling grid and a player.
  Each card marks a share file and a link it has ready; its Share menu shares, and copies, pauses or deletes its link.
- **Sessions *Not saved* list:** sessions still in the buffer, with Save and how long until each is gone.
- **Timeline:** the buffer, a range selection, Save, Share and Edit.
- **Editor:** trim, zoom keyframes, track volumes, Keep and Share; *Recent shares*.
- **Options**, in six tabs:
  - Apps: apps and their categories (new apps first; right-click opens the file location) and folder rules
  - Recording: video, bitrate, encoder (showing only what the encoder in use supports), buffer, audio and webcam
  - Hotkeys
  - Integrations: sharing, the link card, Stream Deck, video editors and other programs on the pipe
  - Auto markers: games' own event feeds and rare Steam achievements
  - General: look, popups, sounds, sessions, folders, audio previews, privacy, games, backup, startup,
    troubleshooting (with the recent report IDs), feedback and about
- **Help (F1):** every shortcut and command. This is the only place shortcuts are explained.

**UI rules:**
- No tooltips and no inline key hints.
- Controls never move after a click; lists are fixed-size and paged (the Library grid scrolls instead).
- Labels explain themselves.
- Dark theme.
- No glow: no halo, outer glow or coloured shadow round anything, on hover, on focus or at rest, in the app or
  on the clip page. Hover and focus change a colour or a border. Plain dark drop shadows that give depth
  (popups, raised cards, a key cap's bottom edge) are fine.

## Targets
- Window hidden: about 0% CPU for Rekodr itself (ffmpeg aside), under 50 MB private memory, no GPU work.
- Window appears in under 100 ms.
- Quick saves and timeline saves finish in seconds, even for an hour.

## Code
- **Build:** C++, one unity build. `build.ps1` runs `cl` on a single `rekodr.cpp` that includes everything else,
  linked with `vendor.obj` (Dear ImGui and the Zstandard decoder, from `vendor.cpp`), which is kept between builds.
  No CMake or Ninja.
- **Style:** plain structs that are valid when zeroed (ZII), and functions that operate on them. No class
  hierarchies or RAII wrappers. Data-oriented: fixed arrays where the maximum is known.
- **Dependencies:** the Windows SDK (D3D11, DXGI, Media Foundation, WASAPI, Shell), Dear ImGui and the Zstandard
  decoder (vendored source), and FFmpeg's libraries as DLLs beside the exe (`app\deps\ffmpeg`, or the folder
  `REKODR_FFMPEG` names, when building). Rekodr runs no ffmpeg.exe.
- **Games database** (`gamedb.cpp`): which exe is which game, its proper name, its icon and cover. Nothing is
  shipped; Rekodr fetches Discord's public list of detectable games (about 25,000, with each game's exe names,
  the folders they sit in, and the command line that tells apart an exe several games share, such as `javaw.exe`)
  and keeps it in the cache's `Game lookups`, fetching it again after a week. Icons come from Discord's
  image server and covers from Steam's, each the first time something shows it. A known game is named properly and,
  if it hasn't been sorted, becomes a Game. An app the list can't place is named by hand: naming an app in
  Options searches the list as you type.
- **Web requests:** Options > General > Look up games online turns off the game list, icons and covers above,
  along with Rekodr's own service, which names games the
  list can't and hands out art from SteamGridDB and IGDB, the daily usage counts and feedback; the service and
  the counts also have their own switches. With the player's own SteamGridDB key, art comes from SteamGridDB
  directly. Apart from those, Rekodr fetches new versions from its GitHub releases (Download updates by itself), asking Rekodr's service which is newest while it is on, how rare a Steam achievement is from Steam's public API (Auto markers), and
  uploads to the player's own R2 bucket or uploaders when a clip is shared as a link.
- **lifelog:** no code link. Shared data (the game list, app categories, and lifelog's view of what's playing if
  wanted) goes through plain files that both read. Rekodr has its own small process watcher, icon extraction and
  clipboard code.

## What Rekodr doesn't do
- An HTTP API.
- Web or Edge pages.
- A separate UI process.
- Recording more than one monitor at once.
- Accounts or logging in to Rekodr.
- Joining several clips into one video (montages).
- Cropping to vertical for Shorts or TikTok.
- Play-time stats per game.
- Posting straight to YouTube, TikTok or X.
- Sending an edit to DaVinci directly: the XML export covers it.
