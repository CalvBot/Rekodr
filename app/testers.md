## Testing on AMD or Intel graphics
1. Options > General > Troubleshooting > System info > Copy, and paste it at the top of your bug report.
2. Options > Recording > Encoder says "Automatic - AMD AMF" or "Automatic - Intel Quick Sync". "CPU" is a bug: report it.
3. Play a game for 5 minutes, then save a clip. It plays, its colours match the game, and the game didn't stutter.
4. Drag through the Timeline and through the clip in the editor. The picture follows with no black or green frames.
5. Save a plain clip, a trimmed one and one with a layer. Each plays in the Library and in a browser.
6. Set up sharing in Options > Integrations, the Storage section at the bottom, then share a clip. Its link plays
   in Discord with the right colours.
7. Record once in HEVC. AV1 is greyed out unless your graphics can record and play it.
8. Laptops with two GPUs: say which monitor you record, and Rekodr's choice in Windows' Graphics settings.

## Testing 0.4 on any PC
1. Scrub the Timeline, set In and Out, press Play, and save. The clip matches what you picked.
2. Share two clips, then delete one in the Library. Its link stops playing.
3. Uninstall. Nothing of Rekodr is left running, and the done page lists anything that stayed.
4. Right-click a session > Share raw file, and open its link on another PC or phone. With the PIN it downloads,
   and Stop sharing ends the link.
5. Delete a clip in the Library, then press Ctrl+Z. It comes back with its name, notes and folders.
6. Move the window to another monitor, maximise it and quit. Rekodr opens there again, maximised.
7. In the editor's Edit tab, open the Export drop-down and export an edit as OTIO and as Final Cut XML, older. Import
   both in Premiere or DaVinci Resolve. The video comes in, with what each row's tooltip says and nothing it rules out.
8. Put the PC to sleep with Rekodr's window open, then wake it. The window still responds, and a clip saves.
