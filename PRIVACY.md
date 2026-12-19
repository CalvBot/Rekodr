# Privacy policy

Rekodr records and keeps your clips on your own PC. Your videos, their names, your folders and your accounts never go to Rekodr's service. Nothing is sent before the first-run setup is finished or skipped.

## While recording is off

Recording is off when you turn it off (the switch at the top of the window, or the tray's Stop recording), and in Games only (Options > Recording > What is recorded) while no game is in front. While it is off, Rekodr keeps and sends nothing about what you do. It writes nothing about which app or window is in front or what is running: no timeline lines, sessions, new apps in Options, markers or play time, and no log line that names an app. No games are looked up. It still notices the game in front, in memory only, to use that game's own settings. When recording comes back on, it starts fresh from that moment.

## What is sent

Four switches decide what Rekodr sends by itself. The setup asks about the first three, and all four are in Options > General > Privacy, where they can be changed at any time.

## Look up games online

What it does: gives your games their names, icons and art.

What is sent: each game's exe and folder names, store id and other install clues, such as which mods it uses: each mod file's name and its fingerprints (a SHA-1 and CurseForge's fingerprint, worked out from the file), plus what you search for and pick. Never a path. Only programs that are games are asked about: one sorted as a Game, one Discord's game list knows, or one a store installed.

When: when a game starts while recording is on, and when you search for or pick a game. An answer is kept on your PC and asked for again after a day.

Where it goes: Rekodr's own service, which runs on Cloudflare Workers. The service answers from Discord, SteamGridDB and IGDB; your PC talks only to the service. With the service off (No thanks on the setup's "Use our game detection?" page, or Options > General > Games > "Art from Rekodr's service"), names come from Discord's public game list instead, and art from Discord or from SteamGridDB with your own key.

How long it is kept: the service doesn't log requests and never stores your IP address. Each lookup counts the network it came from (the first three parts of the address), kept only as part of a hash, so that games are named better when many people pick the same one. These counts are deleted after 30 days. The install clues are also added up per game with no network attached; those totals are kept. A program the service couldn't name is kept with its exe and folder names and install clues, and deleted 90 days after it was last asked about.

How to turn it off: Options > General > Privacy > "Look up games online". Off, Rekodr uses only what is already on your PC, and sends no usage stats or crash reports either.

## Send usage stats

What is sent: once a day, Rekodr's version, your Windows build, the encoder, fps and height, counts of clips, saves, shares, links and slow-PC warnings, and per game the play time while recording (to the nearest 15 minutes) and clips. With it, how Rekodr runs on your PC, as numbers and fixed choices only:
- your PC: the CPU's model, cores and threads, RAM, the graphics card's model, maker, driver version and memory, each monitor's size, refresh rate, HDR and colour depth, and whether the buffer is on an NVMe, SSD or hard drive with how much free space (as a range like 100-500 GB);
- recording: how it captures (Windows Graphics Capture or Desktop Duplication), the encoder, whether it fell back to the CPU, and the GPU encoder's and CPU's load and the frames lost, sampled every 5 minutes while recording;
- speed: start to first frame, the Timeline's Play to its first frame, how long saves (by length) and Shares took, each as a middle and a slow (95th percentile) time, and the upload speed as a range;
- problems: crashes, freezes, failed saves and Shares;
- use: saves made with a hotkey or from Rekodr's window, editor opens, Shares as files or links, your Max size setting, the usual clip length as a range, and the buffer's length.
Never names, paths, window titles, games' or clips' names, accounts or links. Your settings when they change, at most weekly: values only, and for folders, keys and hotkeys only whether you changed them. No paths or files.

With sharing set up, the same switch sends one report when Cloudflare charges your account or one of Rekodr's limits stops sharing: what was charged and for what, your clip pages' counters, limits and last decisions, and Rekodr's sharing log lines from the 15 minutes before. Your bucket, links, clip names, files, keys and IP addresses are taken out, and the account id goes only as a scrambled code that can't be turned back into it. At most once per stop, two a day and eight a month. Options > Integrations > Cloudflare says whether one was sent. It is kept 30 days, then deleted.

Where it goes: Rekodr's service.

How long it is kept: each report is added into totals per day (settings per week) and is not kept by itself, so no row is one person's. The day's totals are deleted after 90 days. The "how Rekodr runs" part is kept as one row per report, with no address, account or id that ties it to you or to your other reports, and deleted after 90 days. The per-game totals of play time and clips for each day, and the weekly settings totals, are kept.

How to turn it off: No thanks on the setup's "Help development?" page, or Options > General > Privacy > "Send usage stats".

## Send crash reports

What is sent: after a crash or freeze, the next start sends where it stopped, the error code, how long Rekodr had run, its version, your Windows build and the log's last lines, without your folder names, window titles or links. Account ids are taken out too. A small memory dump of the moment goes with it: the call stacks, without the folders programs run from. At most one report a day.

Where it goes: Rekodr's service.

How long it is kept: 30 days, then deleted.

How to turn it off: Keep them here on the setup's "Help development?" page, or Options > General > Privacy > "Send crash reports". Reports are then kept only on your PC.

## Report clip page update failures

What is sent: when an update to your clip pages fails its checks and is put back, the update's version, the version put back, Rekodr's version, which check failed and its HTTP status. No clips, links, bucket or account names.

Where it goes: Rekodr's service.

How long it is kept: your IP address isn't kept. A hash of your network (the first three parts of the address) is kept with the report, so that failures can be counted per network and a bad update stopped. Reports are deleted after 30 days.

How to turn it on or off: it is off until you turn it on, in Options > General > Privacy > "Report clip page update failures".

## Your Cloudflare account

Sharing by link with your own Cloudflare account (Options > Integrations > Storage > Cloudflare) works inside that account:

- Signing in puts a bucket for your clips and a Worker named rekodr on the account. The Worker is code from Rekodr that shows your clip pages. Rekodr deploys it with the key it makes at sign-in and keeps it up to date.
- Rekodr reads the account's storage, request and charge counts and its Workers plan from Cloudflare, to keep your sharing inside the free tier and stop links if a charge appears.
- Rekodr asks its service for the newest clip page code 2 minutes after start and every 4 hours. With "Clip page updates" on Automatic it installs it; on Only with app updates it shows a notice when there is a fix. Either way it installs only code whose Rekodr signature checks out. The request says nothing about your account. With the service off, nothing is asked.
- Your bucket, its keys and these counts stay between your PC, that Worker and Cloudflare. The one exception is the report about a charge or a stop under "Send usage stats" above, which has the counts but never the bucket or its keys.

## Only when you ask

- Feedback goes to Rekodr's service when you press Send in Options > General > Feedback: what you write and Rekodr's version. A game art report sends the game, the name shown for it and your note. Both are deleted after 90 days.
- Every report Rekodr sends (a crash report, feedback, a game art report) carries a short ID such as 0.4.0-7F3K2Q. Rekodr shows it when the report is sent and lists the last few in Options > General > Troubleshooting > Recent reports. Give it when you ask for help, so the report can be found; it says nothing about you.
- Share logs (Options > General > Troubleshooting, or the question after a crash) first shows you all of what it would send: Rekodr's version, your settings, graphics cards, drivers, encoders, monitors, the recording's state, mics and audio outputs, how your Cloudflare sharing stands, your recent report IDs and the end of the log. Keys, account ids, links, link names, clip titles, file names, addresses and your Windows user name are taken out first. Nothing goes until you press Send; you then get a code to give when you ask for help. It is kept under that code for 14 days, then deleted, and only Rekodr's developer can read it. The Setup code beside it is your settings as one line that you copy and paste yourself; it isn't sent anywhere.
- Sharing a clip by link uploads it to the host you set up, such as your own Cloudflare R2 bucket.
- Share raw file sends a clip or session straight from your PC to the other player's. It is off until you turn it on, on the setup's "Use our game detection?" page or in Options > Integrations > Sharing > "Share raw file", and it works whether game detection is on or off. Rekodr's service gets only a link code and the PIN check, and once the PIN is right both PCs' connection details, so the two PCs can reach each other. The clip itself never goes through the service.
- A link to your Cloudflare bucket plays through a small Worker that Rekodr puts on your own Cloudflare account, on your workers.dev address or your own domain. Rekodr's service isn't part of it and doesn't see which clips are shared or watched. A clip you pause or remove stops playing at once; its page can show for up to 2 minutes more. For 10 minutes after a clip uploads, the Worker notes in your bucket when Discord fetches its page and files and whether they were there yet; Rekodr reads that into its own log on your PC, then deletes it.
- Updates: with "Update by itself" on, Rekodr asks GitHub for the newest release, once in a while. Options > General > About turns it off.
- Steam achievement markers ask Steam how rare an achievement is, by the game's id only. Options > Auto markers turns them off.

## Other services

These services see your IP address when Rekodr reaches them, under their own policies:

- Cloudflare, which runs Rekodr's service: https://www.cloudflare.com/privacypolicy/
- Discord, for its game list and images: https://discord.com/privacy
- SteamGridDB, with your own key: https://www.steamgriddb.com/privacy
- Steam: https://store.steampowered.com/privacy_agreement/
- GitHub, for updates: https://docs.github.com/site-policy/privacy-policies/github-general-privacy-statement

## Questions

Ask in Rekodr's Discord or open an issue at https://github.com/CalvBot/Rekodr.
