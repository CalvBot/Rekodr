![Rekodr: Always on. Don't miss anything.](docs/images/banner.png)

# Rekodr

A replay recorder for Windows. It records your screen while you play, or all the time, so when something
happens you press a key and keep it.

Rekodr is in beta: things may change between versions. Bugs, ideas and clips go to
[Rekodr's Discord](https://discord.gg/Usjkpcv2tK).

[![Ko-fi: support me](https://img.shields.io/badge/Ko--fi-Support%20me-FF5E5B?style=for-the-badge&logo=kofi&logoColor=white)](https://ko-fi.com/calvbot)
[![Discord](https://img.shields.io/discord/1575899783829262406?style=for-the-badge&logo=discord&logoColor=white&label=Discord&color=5865F2)](https://discord.gg/Usjkpcv2tK)

## What it does
- **Hours of replay.** The buffer is kept on disk, so it holds hours, not minutes.
- **Each app's sound on its own track.** Game, voice chat and music stay separate.
- **Clips and sessions.** Alt+F6 saves the last 30 seconds as a clip. When you stop playing a game, Rekodr offers to
  save the whole session to look back through.
- **Editor.** Quick cuts, or an advanced editor with tracks. The original is never changed.
- **Share.** A file sized to fit, a link on your own free Cloudflare account or a ShareX uploader, or the raw file
  straight from your PC, with a PIN unless you turn it off.
- **Auto markers.** Kills and other moments in Counter-Strike 2, Dota 2, League of Legends, Rocket League and more.
- **Clean mic.** Background noise is taken out of your voice with DeepFilterNet.
- **Free.** Every feature, for everyone.

## Install
Run `rekodr-setup.exe`. It installs for your Windows account only, with no admin prompt, and starts with
Windows unless you turn that off in the setup.
Run over an installed Rekodr, it updates that one where it is.
The installer isn't signed, so Windows SmartScreen may warn: click **More info**, then **Run anyway**.

Rekodr updates itself. If a new version crashes in its first minute or can't record, it goes back to the one before.
It needs 64-bit Windows 11, or an up-to-date 64-bit Windows 10.

To go back to the first settings, use **Options > General > Reset all settings**. It also removes your sign-ins, plugins
and added upload servers. Your buffer, save and backup folders and your privacy choices stay as they are.

To remove Rekodr, uninstall it from Windows Settings > Apps. Your settings are kept unless you tick
**Also remove my settings**. The replay buffer, with any session you haven't saved, is deleted unless you tick
**Keep the replay buffer**.

Neither deletes clips, saved sessions, or the Library's names, folders, markers and tags. Your Cloudflare bucket and
clip pages stay too: to take them down, delete the bucket, the Worker named `rekodr` and the API token named Rekodr in
Cloudflare's dashboard.

## Stream Deck
**Options > Integrations > Stream Deck > Install keys** adds three keys to Stream Deck:

| Key | Press | Setting |
|---|---|---|
| Save clip | Saves the last stretch of the buffer. The key shows SAVING, then a tick or a cross. | Length: `30s`, `2m`, `1h` |
| Recording | Pauses or resumes recording. The key shows REC and how much the buffer holds, or WAITING (Games only, with no game in front), PAUSED, SLOW PC, BACKUP FAILED or NO VIDEO. | |
| Open Rekodr | Opens the window. | Screen: Clips, Timeline or Options |

While Rekodr isn't running the keys show OFFLINE, and a press starts it. When the installed keys are older than Rekodr,
the same place has **Update the keys**. Keys already on your deck keep their place and settings.

## Commands
`rekodr.exe <command>` sends a command to the running Rekodr. `rekodr.exe` alone, or `rekodr.exe open`, also
starts it when it isn't running; other commands need it running. Hotkeys (Options > Hotkeys) and the Stream Deck
keys use the same commands.

| Command | What it does |
|---|---|
| `save [<length>]` | Saves the last `<length>` as a clip: `30s`, `2m`, `1h`, or seconds. 30 s if left out. |
| `save <from> <to>` | Saves an exact stretch as a clip. Times are Unix seconds. |
| `session <from> <to>` | Saves an exact stretch as a session. |
| `session-save <id>` | Saves an unsaved session. Its id is in the log. |
| `pause`, `resume`, `toggle` | Stops, starts or switches recording. |
| `mark [<colour>] [<note>]` | Puts a marker at this moment. Colours: red, orange, yellow, green, blue, purple. |
| `mark ask` | Puts a marker and asks for its colour and note. |
| `share <path>` | Shares a file as the Share button would. |
| `link [<host>] <path>` | Shares a file as a link: to `bucket` (your Cloudflare bucket), to an uploader by name, or where Share would send it. |
| `open` | Shows the clips. |
| `timeline` | Shows the timeline. |
| `quick` | Shows the timeline with the last 30 s picked. |
| `options` | Shows Options. |
| `show <page>` | Shows a page: `clips`, `sessions`, `player`, `timeline`, `help`, `news`, `privacy`, or an Options tab (`apps`, `recording`, `hotkeys`, `integrations`, `auto-markers`, `storage`, `general`). |
| `edit <path>` | Opens a file in the editor. |
| `open-in <name>` | Opens the editor's clip in another video editor, by the start of its name. |
| `folder` | Opens this year's clips folder. |
| `streamdeck-install` | Installs the Stream Deck keys. |
| `gsi-dump` | For ten minutes, keeps the game data that auto markers read, in `gsi-dump.txt`. |
| `dev [off]` | Turns the development log on or off. |
| `sign-out` | Signs out of Cloudflare and deletes the upload key Rekodr made there. Links keep playing. |
| `quit` | Quits Rekodr. |

Other programs on the same PC can send these commands over the named pipe `\\.\pipe\rekodr` and get Rekodr's
state and each save's result back. [docs/SCRIPTING.md](docs/SCRIPTING.md) explains how.

## Files
Settings are kept in `%APPDATA%\Rekodr`, and the log and crash dumps in `%LOCALAPPDATA%\Rekodr`. Clips and
sessions are saved in `<Videos>\Rekodr` unless Options says otherwise. In the same folder, `Data` holds
your edits, layers and render notes, and `Projects` the edits you export for other editors.

The cache folder, `%LOCALAPPDATA%\Rekodr\cache` unless Options moves it, holds what Rekodr can make again:
thumbnails, waveforms, Timeline colours, game art and lookups, webcam copies, a downloaded update and Share's
small copies. It is safe to delete; **Options > Storage > Cache** clears it too, but for Share copies from the
last hour. Rekodr empties only a cache folder it made itself.

## Privacy
Reports about your games and how Rekodr runs go only as its Privacy switches allow, and the setup asks about the main
ones. A few checks, such as for updates, have switches of their own. [PRIVACY.md](PRIVACY.md) says what is recorded
and sent, where, how long it is kept and how to turn it off.

## Building
You need Windows 10 or 11 (x64) and Visual Studio 2022 (Community or the Build Tools) with the C++ desktop
workload and a Windows 11 SDK, git and CMake. Dear ImGui and Zstandard are in `app\vendor`. The build fetches
FFmpeg's libraries and DeepFilterNet, and fetches and builds libdatachannel and Mbed TLS. From PowerShell 7:
```
app\build.ps1           # app\build\rekodr.exe
app\build.ps1 debug     # debug build
app\test.ps1            # builds and runs the tests
```
With `REKODR_HOME` set to a folder, Rekodr runs as a separate copy that keeps everything in that folder.
`node streamdeck\pack.mjs` builds the Stream Deck plugin. [docs/SPEC.md](docs/SPEC.md) describes how Rekodr works.

## Licence
Rekodr is free software under the GNU General Public License, version 3 ([LICENSE](LICENSE)). The parts it is built
with have their own licences: FFmpeg's libraries (GPL), DeepFilterNet (MIT or Apache-2.0), libdatachannel and its
libjuice (MPL 2.0), usrsctp (BSD) and plog (MIT), Mbed TLS (Apache-2.0 or GPL 2.0 or later), Dear ImGui (MIT),
Zstandard (BSD) and the Onest typeface (SIL OFL 1.1). The setup puts their texts in the version's folder beside
`rekodr.exe`: `licences`, `ffmpeg\licenses` and `deepfilter\licences`.
