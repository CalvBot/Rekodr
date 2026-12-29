# Privacy policy

Rekodr records on your own PC and keeps your clips there, or in the folders you pick. Your videos, the paths of your folders and your accounts never go to Rekodr's service. Your clips' names don't either, except those of files you send with Share raw file. Rekodr sends nothing by itself before the first-run setup is finished or skipped.

## What is recorded

While recording is on, Rekodr records:
- the monitor you picked with everything on it, or a game's own window if you choose that;
- the sound of your apps, so also the people you hear in a voice chat;
- your microphone, until you turn it off, and your webcam, only if you turn it on;
- which program is in front and which game you play, for the Timeline.

This goes into the replay buffer, on your PC unless you pick a folder elsewhere. Its oldest footage is deleted once it reaches the limits in Options. A clip or session that is saved stays until you delete it.

Each new clip and session file holds a random number of its own and the version of Rekodr that saved it. The number is made on your PC and says nothing about you or the PC. Files and links made by Share don't carry it, and Share raw file leaves it out. It is in the original file itself, so also in one you copy or send as it is.

## While recording is off

Recording is off when you turn it off (the switch at the top of the window, or the tray's Stop recording), and in Games only (Options > Recording > What is recorded) while no game is in front. If you have Rekodr record a game's own window (Capture game windows), recording in Games only also goes on while that window is open and not minimised, even when you're in another program: the window, the sound of your apps, your microphone, your webcam (if it's on) and which program is in front. While recording is off, Rekodr keeps and sends nothing about what you do. It writes nothing about which app or window is in front or what is running: no timeline lines, sessions, new apps in Options, markers or play time, and no log line that names an app. No games are looked up. It still notices the game in front, in memory only, to use that game's own settings. When recording comes back on, it starts fresh from that moment. Only a session that was open goes on, if the break was shorter than the session gap in Options, and it keeps how long the break was.

## While the PC is locked or the monitor is off

While the PC is locked, or another Windows account is on screen, Rekodr doesn't record the microphone, the webcam or the sound of apps. The lock screen isn't recorded either. Recording starts again by itself when you're back.

While only the monitor is off and the PC isn't locked, there is no picture, but the microphone, the webcam (when it's on) and the sound of apps are still recorded.

## What is sent

Four switches decide what Rekodr tells its service by itself about your games and how it runs. The setup asks whether to use our game detection, and about the next two. All four are in Options > General > Privacy, where they can be changed at any time. The checks Rekodr makes by itself, such as for updates, are under Automatic checks.

Each section says how long the service keeps what it is sent. Deleted data can stay in the service's backups for up to ten months, until those backups are deleted too.

To stop floods, the service also counts reports, feedback, shared logs and new raw file links per network. The network is kept only as part of a hash, apart from what was sent, and deleted after about two days.

## Look up games online

What it does: gives your games their names, icons and art.

What is sent:
- each game's exe and folder names, its store id, and the description inside its exe file;
- for a program that several games share, such as Java, which of a few known words its command line contains, never the command line;
- for Minecraft, the launcher, the Minecraft version and mod loader, the modpack's ids and its own name, version and author, and the mods: each one's project or file name and its fingerprints (a SHA-1 and CurseForge's fingerprint, worked out from the file);
- what you search for, and the game you pick for a program with the one it was shown as before;
- and the name of a game Rekodr knows only by name, also one you typed, when it looks for its art.

Never a path. Only programs that are games are asked about: one sorted as a Game, one Discord's game list knows, or one a store installed. There is one exception: if you move a clip or session made in a browser to a game, the browser's exe name and that game are sent.

When: when a game starts while recording is on, when you search for or pick a game, and when Rekodr needs a game's art, such as to show it in the Library. An answer is kept on your PC and asked for again after a day.

Where it goes: Rekodr's own service, which runs on Cloudflare Workers. The service answers from Discord, SteamGridDB and IGDB. Your PC then downloads the pictures straight from the sites that host them, listed under Other services; the covers in Options > Auto markers come from SteamGridDB the same way. It also downloads Discord's public game list from Discord, at a start when its copy is more than a day old. With the service off (No thanks on the setup's "Use our game detection?" page, or Options > General > Games > "Use Rekodr's service"), nothing is reported either. Names then come from that list, and art from Discord or from SteamGridDB with your own key.

How long it is kept: the service doesn't log requests and never stores your IP address. Each lookup counts the network it came from (the first three parts of the address), kept only as part of a hash, so that games are named better when many people pick the same one. These counts are deleted after 30 days; how many there were each day is kept. The install clues are also added up per game with no network attached; those totals are kept. A program the service couldn't name is kept with its exe and folder names and install clues, and deleted 90 days after it was last asked about. So is what was sent about a modpack it couldn't name, with a hash of the network.

How to turn it off: Options > General > Privacy > "Look up games online". Off, usage stats, crash reports, graphics reports and clip page update reports stop at once, and from the next start games are named only from what is already on your PC.

## Send usage stats

What is sent: once a day, Rekodr's version, your Windows build, the encoder, fps and height, counts of clips, saves, shares, links and slow-PC warnings, and per game the play time while recording (to the nearest 15 minutes) and clips. With Cloudflare set up, also which version your clip pages run. With it, how Rekodr runs on your PC, as numbers and fixed choices only:
- your PC: the CPU's model, cores and threads, RAM, the graphics card's model, maker, driver version and memory, each monitor's size, refresh rate, HDR and colour depth, and whether the buffer is on an NVMe, SSD or hard drive with how much free space (as a range like 100-500 GB);
- recording: how it captures (Windows Graphics Capture or Desktop Duplication), the encoder, whether it fell back to the CPU, and the GPU encoder's and CPU's load and the frames lost, sampled every 5 minutes while recording;
- speed: start to first frame, the Timeline's Play to its first frame, how long saves (by length) and Shares took, each as a middle and a slow (95th percentile) time, and the upload speed as a range;
- problems: crashes, freezes, failed saves and Shares;
- use: saves made with a hotkey or from Rekodr's window, editor opens, Shares as files or links, your Max size setting, the usual clip length as a range, and the buffer's length.
Never names, paths, window titles, games' or clips' names, accounts or links. Your settings when they change, at most weekly: values only. For folders, keys, hotkeys, sounds, names and anything else you typed, only whether you set or changed it, or how many there are. No paths or files.

With sharing set up, the same switch sends one report when Cloudflare charges your account or one of Rekodr's limits stops sharing: what was charged and for what, your clip pages' counters, limits and last decisions, and Rekodr's sharing log lines from the 15 minutes before. Your bucket, links, clip names, files, keys and IP addresses are taken out, and the account id goes only as a scrambled code that can't be turned back into it. At most once per stop, two a day and eight a month. While sharing is stopped, Options > Integrations > Storage > Cloudflare says whether one was sent. It is kept 30 days, then deleted.

Where it goes: Rekodr's service.

How long it is kept: each report is added into totals per day (settings per week) and is not kept by itself, so no row is one person's. The day's totals are deleted after 90 days. The "how Rekodr runs" part is kept as one row per report, with no address, account or id that ties it to you or to your other reports, and deleted after 90 days. The per-game totals of play time and clips for each day, and the weekly settings totals, are kept.

How to turn it off: No thanks on the setup's "Help development?" page, or Options > General > Privacy > "Send usage stats".

After an update from a version that didn't ask, the window shows that page once. Until you answer it, no usage stats, crash, graphics or charge reports are sent; closing it without an answer counts as no.

## Send crash reports

What is sent: after a crash or freeze, the next start sends where it stopped, the error code, how long Rekodr had run, its version, your Windows build and the log's last lines, without your folder names, window titles or links. Account ids are taken out too. The log can name the games and programs that were running. A small memory dump of the moment goes with it: the call stacks, without the folders programs run from. At most one crash report a day.

The same switch sends a graphics report, without a crash, when the PC has more than one graphics card or a video encoder failed: the graphics cards, their drivers and monitors, the encoder and why one failed, how the screen is captured, the fps, lost frames and seconds of play measured, whether the first save opens, Rekodr's version and your Windows build. At most one each time Rekodr runs.

Where it goes: Rekodr's service.

How long it is kept: 30 days, then deleted.

How to turn it on or off: it is off until you turn it on, with "Send crash reports" on the setup's "Help development?" page or in Options > General > Privacy. While it is off, crash reports are kept only on your PC, and graphics reports only as a line in its log. Turning it on also sends the reports kept until then, at most one a day.

## Report clip page update failures

What is sent: when an update to your clip pages fails its checks and is put back, the update's version, the version put back, Rekodr's version, which check failed and its HTTP status. No clips, links, bucket or account names.

Where it goes: Rekodr's service.

How long it is kept: your IP address isn't kept. A hash of your network (the first three parts of the address) is kept with the report, so that failures can be counted per network and a bad update stopped. Reports are deleted after 30 days.

How to turn it on or off: it is off until you turn it on, in Options > About > "Report clip page update failures".

## Your Cloudflare account

Sharing by link with your own Cloudflare account (Options > Integrations > Storage > Cloudflare) works inside that account:

- Signing in puts a bucket for your clips and a Worker named rekodr on the account. The Worker is code that shows your clip pages. Rekodr gets it from Rekodr's service, signed so your PC can check it is Rekodr's, and puts it there while you are signed in. With Options > General > Games > "Use Rekodr's service" off, clip pages can't be set up, joined or updated. The key it keeps can't change the Worker, so an update asks you to sign in again. The PC that set up sharing also keeps the Cloudflare sign-in until you sign out. It could change other buckets and Workers on the account, and make keys with other rights there. Rekodr leaves your other buckets and Workers as they are, but picking a name for your links changes the workers.dev address of every Worker on the account.
- For each PC that shares, the Worker keeps the PC's name and a scrambled form of its upload key. It also has a key that can only read your usage and charges, and it checks usage every few minutes and charges every hour, by itself.
- Setting up sharing also sets a Cloudflare budget alert: Cloudflare emails your billing address if a charge appears.
- A shared clip stays in your bucket until you delete it or its link runs out. If you edit a clip whose link still plays, Rekodr uploads the new version to the same link by itself. If that fails, it tries again later, also after a restart. A paused link plays again only once it has the new version. A link lasts forever unless you pick a time. When the free space is full, the oldest links are deleted first.
- Rekodr reads the account's storage, request and charge counts and its Workers plan from Cloudflare, to keep your sharing inside the free tier and stop links if a charge appears.
- Rekodr asks its service for the newest clip page code 2 minutes after start and every 4 hours. With "Clip pages" (Options > About) on Automatic it asks you to sign in, and then installs it; on Only with app updates it shows a notice when there is a fix. Either way it installs only code whose Rekodr signature checks out. The request says nothing about your account, only which page format this Rekodr makes. With the service off, nothing is asked, and clip pages can't be set up, as their code comes from it.
- Your bucket, its keys and these counts stay between your PC, that Worker and Cloudflare. The one exception is the report about a charge or a stop under "Send usage stats" above, which has the counts but never the bucket or its keys.

## Only when you ask

- Feedback goes to Rekodr's service when you press Send in Options > General > Feedback: what you write and Rekodr's version. A game art report sends the game, the name shown for it and your note. Both are deleted after 90 days.
- Every crash, graphics, charge, feedback and game art report carries a short ID such as 0.4.0-7F3K2Q. Rekodr shows it when the report is sent, except for a graphics or charge report, and lists the last few in Options > General > Troubleshooting > Recent reports. Give it when you ask for help, so the report can be found; it says nothing about you.
- Share logs (Options > General > Troubleshooting, or the question after a crash) first shows you all of what it would send: Rekodr's version, your Windows build, your settings with the games you have settings for, graphics cards, drivers, encoders, monitors, the recording's state, mics and audio outputs, how your Cloudflare sharing stands, your recent report IDs and the end of the log. Keys, account ids, links, link names, clip titles, file names, addresses and your Windows user name are taken out first. The names of your other folders stay. Nothing goes until you press Send; you then get a code to give when you ask for help. It is kept under that code for 14 days, then deleted, and only Rekodr's developer can read it. The Setup code beside it is your settings, with the names of your games, as one line that you copy and paste yourself; it isn't sent anywhere.
- Sharing a clip by link uploads it to the host you set up, such as your own Cloudflare R2 bucket.
- Backup is off until you turn it on in Options > Storage. It copies your clips with their edits, and your sessions if you pick that, to the folder you choose. If that is a NAS or a cloud folder such as OneDrive, Google Drive or Dropbox, they are there too. A clip you delete in Rekodr goes from there at the first backup after 30 days, or sooner when its room is needed, and a session when its room is needed. Rekodr deletes only copies it knows it made: any other file there stays until you delete it.
- Share raw file sends the original of a clip or session straight from your PC to the other player's, without your edits: what you cut out or muted is still in it. It is off until you turn it on, on the setup's "Use our game detection?" page or in Options > Integrations > Sharing > "Share raw file", and it works whether game detection is on or off. Rekodr's service gets the files' names and sizes, how long the link lasts and a scrambled form of the PIN. It keeps them until the link ends, then deletes them. The PIN the other player types goes to the service to be checked and isn't kept. They see the names only after the right PIN, or after pressing Download on a link without one. The service then passes both PCs' connection details between them, so the two PCs can reach each other, and doesn't keep those. To find your PC's public address, Rekodr asks a Cloudflare and a Google server (STUN) when a link is made or used. The clip itself never goes through the service.
- A link to your Cloudflare bucket plays through a small Worker that Rekodr puts on your own Cloudflare account, on your workers.dev address or your own domain. Rekodr's service isn't part of it and doesn't see which clips are shared or watched. A clip you pause or remove stops playing at once; its page can show for up to 2 minutes more. For 10 minutes after a clip uploads, the Worker notes in your bucket when Discord fetches its page and files and whether they were there yet; Rekodr reads that into its own log on your PC, then deletes it.

## Automatic checks

"Look up games online" doesn't turn these off:

- Updates: with "Download updates by itself" on, Rekodr asks for the newest release a minute after start and then once a day (an hour later when it is refused or can't be reached), and downloads it from GitHub (after the game, while one is played). With "Use Rekodr's service" on it asks Rekodr's service, and GitHub when the service has no answer; with it off it asks GitHub itself. The request says nothing about you, and Rekodr installs only a release its signature checks out on. It installs only when you press Update. Options > About turns it off.
- Steam achievement markers: when you unlock an achievement while recording is on, Rekodr asks Steam how rare it is, by the game's id only. Options > Auto markers turns them off.
- Clip page updates, only with sharing set up: see Your Cloudflare account.

## Other services

These services see your IP address when Rekodr reaches them, under their own policies:

- Cloudflare, which runs Rekodr's service and one of the servers that find your address for Share raw file: https://www.cloudflare.com/privacypolicy/
- Discord, for its game list and images: https://discord.com/privacy
- SteamGridDB, for pictures, and for searches with your own key: https://www.steamgriddb.com/privacy
- IGDB, for pictures (part of Twitch): https://www.twitch.tv/p/legal/privacy-notice/
- Modrinth, for modpack pictures: https://modrinth.com/legal/privacy
- CurseForge, for modpack pictures (part of Overwolf): https://www.overwolf.com/legal/privacy/
- Feed The Beast and modpacks.ch, for modpack pictures: https://www.feed-the-beast.com
- Google, for one of the servers that find your address for Share raw file: https://policies.google.com/privacy
- Steam, for pictures and achievements: https://store.steampowered.com/privacy_agreement/
- GitHub, for updates: https://docs.github.com/site-policy/privacy-policies/github-general-privacy-statement

The other player opens a Share raw file link on rekodr.app. Their browser asks the same Cloudflare and Google servers for its own address.

## Questions

Ask in Rekodr's Discord or open an issue at https://github.com/CalvBot/Rekodr.
