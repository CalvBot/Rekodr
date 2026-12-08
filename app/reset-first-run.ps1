# Puts this PC's Rekodr back to a first install, for testing setup the way a new player sees it.
#
# Quits Rekodr, resets its settings with the installed rekodr.exe (reset-settings: settings, app list, sign-ins,
# caches; clips, sessions, footage and the library's files stay) and uninstalls the program (folder, Start menu
# entry, autostart, Apps entry). The Stream Deck plugin stays, so its keys keep their settings.
#
#   pwsh app\reset-first-run.ps1            does it
#   pwsh app\reset-first-run.ps1 -WhatIf    lists what it would do
#
# Then run a fresh rekodr-setup.exe.

[CmdletBinding(SupportsShouldProcess)]
param()
$ErrorActionPreference = 'Stop'

if ($env:REKODR_HOME) { throw 'REKODR_HOME is set: this resets the real profile only. Clear it first.' }

$program = Join-Path $env:LOCALAPPDATA 'Programs\Rekodr'
$exe = Join-Path $program 'rekodr.exe'
if (-not (Test-Path $exe)) { throw "No installed rekodr.exe at $exe to reset the settings with." }

# Quit every rekodr.exe (main, recorder, export worker).
$running = Get-Process rekodr -ErrorAction SilentlyContinue
if ($running -and $PSCmdlet.ShouldProcess('Rekodr', 'quit')) {
    & $exe quit | Out-Null
    $running | ForEach-Object { if (-not $_.WaitForExit(15000)) { $_.Kill(); $_.WaitForExit(5000) | Out-Null } }
}
if (-not $WhatIfPreference -and (Get-Process rekodr -ErrorAction SilentlyContinue)) { throw 'Rekodr is still running.' }

# The settings, as Options' Reset all settings clears them. With no Rekodr running it doesn't start one.
if ($PSCmdlet.ShouldProcess('Rekodr', 'reset the settings')) { & $exe reset-settings | Out-Null }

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

Write-Host 'Rekodr is reset to a first install. Run a fresh rekodr-setup.exe.'
