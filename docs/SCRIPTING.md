# Driving Rekodr from scripts

Rekodr takes commands from the command line and from a named pipe. Both take the same commands. The Stream Deck
plugin and lifelog's voice commands use the pipe.

## Command line

```
rekodr.exe save 30s
```

If Rekodr is running, the command goes to it and `rekodr.exe` exits at once. Only `rekodr.exe` alone or
`rekodr.exe open` starts Rekodr when it isn't running. If only its recorder is running (the window's process
crashed), `save` still goes to the recorder and is saved.

The commands are listed in the [README](../README.md#commands).

## The pipe

The pipe is `\\.\pipe\rekodr`. Only programs on this PC can reach it; nothing listens on a network port. Up to 8
programs can be connected at once. The recorder serves it, so a connection stays up while the window's process is
down. Meanwhile saves still work; the other commands are dropped.

Send commands as lines of text, one per line, ending in `\n`. A program may first send `hello <name>`;
Options > Integrations then shows it as connected.

Rekodr sends back lines of JSON. A program that doesn't read them is disconnected.

A `state` line comes when a program connects and whenever any of it changes:

```json
{"type":"state","paused":false,"recording":true,"game":"Overwatch","oldest_us":1795000000000000,"saving":0,
 "error":"","strain":false,"backup":"ok","accent":"#00897b"}
```

- `game` is the game being played, or `""`.
- `oldest_us` is the oldest footage in the buffer, in microseconds since 1970 (0 = none).
- `saving` is how many saves are running.
- `strain` means the PC is struggling to keep up while recording.
- `accent` is the app's accent colour.

A `saved` line comes when a save finishes or can't be made:

```json
{"type":"saved","ok":true,"kind":"clip","file":"C:\\Clips\\Overwatch 2026-11-16 21-04-10.mp4",
 "from_us":1795000000000000,"to_us":1795000030000000,"trimmed":false}
{"type":"saved","ok":false,"kind":"clip","error":"..."}
```

- `kind` is `clip`, `session`, `keep` or `share`.
- A clip's line gives the stretch it saved, so a program can match it to what it asked for.
- `trimmed` means the buffer didn't reach back as far as was asked.

## Example (PowerShell)

Saves the last minute and waits for the file:

```powershell
$pipe = New-Object System.IO.Pipes.NamedPipeClientStream ".", "rekodr", "InOut"
$pipe.Connect(2000)
$r = New-Object System.IO.StreamReader $pipe
$w = New-Object System.IO.StreamWriter $pipe
$w.AutoFlush = $true
$w.WriteLine("hello my-script")
$w.WriteLine("save 1m")
while (($line = $r.ReadLine()) -ne $null) {
    $msg = $line | ConvertFrom-Json
    if ($msg.type -eq "saved") { $msg.file; break }
}
$pipe.Dispose()
```

More small examples are in [examples](examples): saving a clip, adding a marker and showing the window as .bat
files, and this one as [save-and-wait.ps1](examples/save-and-wait.ps1). The .bat files call Rekodr where the
installer puts it, `%LOCALAPPDATA%\Programs\Rekodr\rekodr.exe`.
