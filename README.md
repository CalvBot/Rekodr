![Rekodr: Always on. Don't miss anything.](docs/images/banner.png)

# Rekodr

A replay recorder for Windows. It records your screen all the time, so when something happens you press a key
and keep it.

Rekodr is in beta: things may change between versions. Bugs, ideas and clips go to
[Rekodr's Discord](https://discord.gg/Usjkpcv2tK).

[<img src="docs/images/support-me-on-kofi.png" alt="Support me on Ko-fi" height="36">](https://ko-fi.com/calvbot)
[<img src="https://discord.com/api/guilds/1575899783829262406/widget.png?style=shield" alt="Discord">](https://discord.gg/Usjkpcv2tK)

## What it does
- **Hours of replay.** Because the buffer is kept on disk rather than in memory, it holds hours, not minutes.
- **Every app's sound on its own track.** Game, voice chat and music stay separate, to mix or mute later.
- **Clips and sessions.** Alt+F6 (or a Stream Deck key) saves the last stretch as a clip, and whole game
  sessions are kept to look back through.
- **Editor.** Quick cuts, or an advanced editor with tracks. Edits never change the original. Another video editor
  can open a clip with the edit, or take the edit as XML with its markers.
- **Share.** One click gives a file sized to fit, or a link to a clip page on your own free Cloudflare account,
  or to a ShareX uploader. Share raw file sends a clip or session as it is, straight from your PC to another
  player, with a PIN.
- **Auto markers.** Kills and other moments in Counter-Strike 2, Dota 2, League of Legends, Rocket League and more
  are marked as they happen.
- **Clean mic.** Clean cuts low rumble from your voice, then DeepFilterNet removes the background noise.
- **Free.** Every feature, for everyone.

Game names and art come from Rekodr's own service. With it turned off, names come from Discord's public list of
games and art from SteamGridDB with your own key.

## Install
Run `rekodr-setup.exe`. It installs for your Windows account only, with no admin prompt, and starts with
Windows. The installer isn't signed yet, so Windows SmartScreen may warn: click **More info**, then **Run anyway**.

Rekodr updates itself. It checks each new version's signature and asks before restarting into it, and if a new
version crashes in its first minute, it goes back to the one before. Uninstall it from Windows Settings > Apps.

It needs Windows 10 or 11. FFmpeg's libraries (GPL) come with it.

## Clean reinstall
**Options > General > Startup > Reset all settings** clears the settings, the app list, saved keys and caches. If
Rekodr was running, it starts again at its first-run setup. Clips, sessions, footage, the replay buffer and your privacy
choices (Send crash reports, Send usage stats) stay.

To start from nothing, uninstall Rekodr and tick **Also remove my settings**. That clears the same things, the
privacy choices too, and also removes the Stream Deck plugin. The uninstaller never deletes clips, sessions or
footage. It deletes the replay buffer and old buffer folders unless you tick **Keep the replay buffer**. Then run
`rekodr-setup.exe` again.

On Cloudflare, both only drop this PC's upload key: your bucket, its clips and the clip pages' Worker stay there.
**Options > Integrations > Storage > Cloudflare > Advanced > Remove Rekodr from Cloudflare** removes them; do it
before a reset or uninstall.

## Building
You need:
- Windows 10 or 11, x64
- Visual Studio 2022, Community or the Build Tools alone, with the C++ desktop workload: the MSVC v143 x64/x86
  build tools and a Windows 11 SDK (Rekodr is built with 10.0.26100)

Nothing else: no CMake, no package manager. Dear ImGui and the Zstandard decoder are vendored in `app\vendor`. From any prompt:
```
app\build.bat           # optimised build: app\build\rekodr.exe
app\build.bat debug     # debug build, same place
app\test.bat            # builds app\build\tests.exe and runs the tests
```
`build.bat` finds Visual Studio by itself with vswhere. `build.bat release` also writes the installer and
its update signature to `dist\`; it needs the maintainer's release key.

Rekodr records and saves with FFmpeg's libraries, as DLLs beside the exe. The build fetches the pinned bundle
(`app\ffmpeg-fetch.ps1`, built in CalvBot/rekodr-deps) into `app\deps\ffmpeg`. Some tests also run an ffmpeg.exe from
the PATH or winget to make their footage, and are skipped without one.

The whole program is one translation unit, `app\rekodr.cpp`, which includes every other file in `app\`. Dear ImGui
and Zstandard are built apart, once, into `vendor.obj` (`app\vendor.cpp`), which builds keep until a vendor file or
build script changes. With `REKODR_HOME` set to a folder, Rekodr runs as a separate copy that keeps everything under
that folder, which is handy for trying a build next to the installed one. [docs/SPEC.md](docs/SPEC.md) describes
what Rekodr does and how it is built.

## Commands and Stream Deck
`rekodr.exe <command>` passes a command (`save 30s`, `mark`, `toggle`, `open`, `quit`) to the running copy.
Programs on the same PC can send the same commands over a named pipe.
[docs/SCRIPTING.md](docs/SCRIPTING.md) lists them.

`streamdeck\dev.calvbot.rekodr.sdPlugin` is a Stream Deck plugin with keys that save a clip, turn recording on
and off, and open the window. `node streamdeck\pack.mjs` builds it.

## Files
Settings are kept in `%APPDATA%\Rekodr`. The log, crash dumps and the game art cache are in
`%LOCALAPPDATA%\Rekodr`. Clips and sessions are saved in `<Videos>\Rekodr` unless Options says otherwise.

## Privacy
Rekodr sends only what its Privacy switches allow, and the setup asks about each of them.
[PRIVACY.md](PRIVACY.md) says what is sent, where, how long it is kept and how to turn it off. The setup shows the same
text.

## Code signing policy
Free code signing provided by [SignPath.io](https://about.signpath.io), certificate by
[SignPath Foundation](https://signpath.org).

- Committers and reviewers: Calvin
- Approvers: Calvin

Releases are built by GitHub Actions from this repository ([release.yml](.github/workflows/release.yml)), from a
`v*` tag. Only those builds may be signed, each signing approved by hand; releases aren't signed yet.
The privacy policy is [PRIVACY.md](PRIVACY.md).

## Licence
Rekodr is free software under the GNU General Public License, version 3 ([LICENSE](LICENSE)). Dear ImGui (MIT),
zstd (BSD) and the Onest typeface (SIL OFL 1.1) are included under their own licences, which are kept beside them.
DeepFilterNet (MIT or Apache-2.0), which cleans the mic, and the Rust crates built into it come with their licences in
the install's `deepfilter\` folder.
