# Quick look: builds rekodr.exe from this worktree and opens one page of it for Calvin, left open on the rightmost
# monitor without taking focus.
#
#   pwsh -File app\quicklook.ps1 setup-folder         build, then open the footage page
#   pwsh -File app\quicklook.ps1 cloudflare -NoBuild  open Options' Cloudflare rows from the last build
#
# <page> is anything `rekodr.exe show` takes: setup, setup-folder, setup-detection, setup-development,
# setup-sharing, setup-sharing-r2-off, setup-sharing-r2-waiting, cloudflare, ...
#
# The copy runs from build\look\ with its home in build\look-home\ (both git-ignored), one per worktree. It is a
# test copy (REKODR_HOME, and REKODR_TEST so it never starts without its home): it opens on the rightmost monitor
# without taking focus, records only a made-up test picture into its own home (never the screen, a window or a
# camera), opens no sound device and no app audio, and leaves the hotkeys and Windows' Run list alone. Its settings
# turn the art service, stats and the mic off. A copy from the last run is quit the way `rekodr.exe quit` does, so
# each page opens fresh.
param([Parameter(Mandatory)][string]$Page, [switch]$NoBuild)
$ErrorActionPreference = "Stop"
$start = Get-Date
$build = Join-Path $PSScriptRoot "build"
$look = Join-Path $build "look"
$exe = Join-Path $look "rekodr.exe"
$env:REKODR_HOME = Join-Path $build "look-home"
$env:REKODR_TEST = "1"

if (-not $NoBuild) {
    & "$PSScriptRoot\build.bat"
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
}

# The last copy quits, so its exe can be replaced
if (Test-Path $exe) {
    $running = @(Get-CimInstance Win32_Process -Filter "Name = 'rekodr.exe'" | Where-Object ExecutablePath -eq $exe)
    if ($running) {
        & $exe quit
        foreach ($p in $running) { Wait-Process -Id $p.ProcessId -Timeout 20 -ErrorAction SilentlyContinue }
    }
}
New-Item -ItemType Directory -Force $look, (Join-Path $env:REKODR_HOME "config") | Out-Null
Copy-Item (Join-Path $build "rekodr.exe") $exe
Get-ChildItem (Join-Path $build "*.dll") | ForEach-Object {
    $to = Join-Path $look $_.Name
    if (-not (Test-Path $to) -or (Get-Item $to).LastWriteTime -lt $_.LastWriteTime) { Copy-Item $_.FullName $to }
}

# The test copy's settings: no art service, no stats, no mic, no recording beyond the test picture
$settings = Join-Path $env:REKODR_HOME "config\settings.txt"
$want = [ordered]@{ art_service = ""; send_stats = "false"; mic = "false"; mic_raw = "false"; test_record = "false" }
$lines = if (Test-Path $settings) { @(Get-Content $settings) } else { @() }
$lines = @($lines | Where-Object { -not $want.Contains(($_ -split " = ", 2)[0]) })
foreach ($k in $want.Keys) { $lines += "$k = $($want[$k])" }
Set-Content $settings $lines

# `show` reaches only a running copy: wait for the copy's window first
$app = Start-Process $exe -PassThru
for ($i = 0; $i -lt 100 -and -not $app.MainWindowHandle -and -not $app.HasExited; $i++) {
    Start-Sleep -Milliseconds 100
    $app.Refresh()
}
& $exe show $Page
Write-Host ("{0} open in {1:n1} s" -f $Page, ((Get-Date) - $start).TotalSeconds)
