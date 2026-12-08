# Puts this PC's Rekodr back to a first install, for testing setup the way a new player sees it.
#
# Signs out of Cloudflare in Rekodr, quits it, uninstalls the program (folder, Start menu entry, autostart, Apps
# entry) and clears the settings, the app list, the player file, the old sign-in records and per-game binds.
# Kept: clips and their library entries (names, comments, favourites, folders, pages, shares), sessions, markers,
# edits and all buffer footage. The Stream Deck plugin stays, so its keys keep their settings.
#
#   pwsh app\reset-first-run.ps1            does it
#   pwsh app\reset-first-run.ps1 -WhatIf    lists what it would do
#
# Then run a fresh rekodr-setup.exe.

[CmdletBinding(SupportsShouldProcess)]
param()
$ErrorActionPreference = 'Stop'

if ($env:REKODR_HOME) { throw 'REKODR_HOME is set: this resets the real profile only. Clear it first.' }

$config = Join-Path $env:APPDATA 'Rekodr'
$local = Join-Path $env:LOCALAPPDATA 'Rekodr'
$program = Join-Path $env:LOCALAPPDATA 'Programs\Rekodr'
$exe = Join-Path $program 'rekodr.exe'

# Sign out in Rekodr while it runs: deletes Rekodr's token on Cloudflare and revokes the sign-in. A sign-out still
# queued when quit comes runs before Rekodr exits.
$running = Get-Process rekodr -ErrorAction SilentlyContinue
if ($running -and (Test-Path $exe) -and $PSCmdlet.ShouldProcess('Rekodr', 'sign out of Cloudflare')) {
    & $exe sign-out | Out-Null
}

# Quit every rekodr.exe (main, recorder, export worker).
if ($running -and $PSCmdlet.ShouldProcess('Rekodr', 'quit')) {
    if (Test-Path $exe) { & $exe quit | Out-Null }
    $running | ForEach-Object { if (-not $_.WaitForExit(15000)) { $_.Kill(); $_.WaitForExit(5000) | Out-Null } }
}
if (-not $WhatIfPreference -and (Get-Process rekodr -ErrorAction SilentlyContinue)) { throw 'Rekodr is still running.' }

# The installed program and what the install added.
if ((Test-Path $program) -and $PSCmdlet.ShouldProcess($program, 'delete')) { Remove-Item $program -Recurse -Force }
$shortcut = Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs\Rekodr.lnk'
if ((Test-Path $shortcut) -and $PSCmdlet.ShouldProcess($shortcut, 'delete')) { Remove-Item $shortcut -Force }
$run = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
if ((Get-ItemProperty $run -Name rekodr -ErrorAction SilentlyContinue) -and $PSCmdlet.ShouldProcess("$run\rekodr", 'delete')) {
    Remove-ItemProperty $run -Name rekodr
}
$apps = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\rekodr'
if ((Test-Path $apps) -and $PSCmdlet.ShouldProcess($apps, 'delete')) { Remove-Item $apps -Recurse -Force }

# Settings and first-run state. Clips, library entries, sessions and footage are not in this list.
$state = @(
    (Join-Path $config 'settings.txt'),
    (Join-Path $config 'games.txt'),
    (Join-Path $config 'player.txt'),
    (Join-Path $config 'Plugins'),
    (Join-Path $config 'made-bucket.txt'),
    (Join-Path $local 'rust-binds.txt')
)
foreach ($f in $state) {
    if ((Test-Path $f) -and $PSCmdlet.ShouldProcess($f, 'delete')) { Remove-Item $f -Recurse -Force }
}

# The saved Cloudflare sign-in (left behind only if sign-out couldn't run).
foreach ($target in 'rekodr/r2', 'rekodr/r2-signin') {
    if ((cmdkey /list | Select-String -SimpleMatch "target=$target") -and $PSCmdlet.ShouldProcess($target, 'delete credential')) {
        cmdkey /delete:$target | Out-Null
    }
}

Write-Host 'Rekodr is reset to a first install. Run a fresh rekodr-setup.exe.'
