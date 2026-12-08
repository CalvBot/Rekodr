# Quick look: builds rekodr.exe from this worktree and opens one page of it, left open without taking focus: on the
# rightmost monitor, or with -ForCalvin centred on the primary monitor for Calvin to look at.
#
#   pwsh -File app\quicklook.ps1 setup-folder -ForCalvin  build, then open the footage page for Calvin
#   pwsh -File app\quicklook.ps1 cloudflare -NoBuild      open Options' Cloudflare rows from the last build
#
# <page> is anything `rekodr.exe show` takes: setup, setup-folder, setup-detection, setup-development,
# setup-sharing, setup-sharing-r2-off, setup-sharing-r2-waiting, cloudflare, ...
#
# The copy runs from build\look\ with its home in build\look-home\ (both git-ignored), one per worktree. It is a
# test copy (REKODR_HOME, and REKODR_TEST so it never starts without its home): it opens on the rightmost monitor
# without taking focus, records nothing (with test_record = false a test copy's recorder writes no buffer, and a
# test copy never captures the screen, a window, a camera or any sound), and leaves the hotkeys and Windows' Run
# list alone. Its settings turn the art service, stats and the mic off. A copy from the last run is quit the way
# `rekodr.exe quit` does, so each page opens fresh.
param([Parameter(Mandatory)][string]$Page, [switch]$NoBuild, [switch]$ForCalvin)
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

# The test copy's settings: no art service, no stats, no mic, no recording
$settings = Join-Path $env:REKODR_HOME "config\settings.txt"
$want = [ordered]@{ art_service = ""; send_stats = "false"; mic = "false"; mic_raw = "false"; test_record = "false" }
$lines = if (Test-Path $settings) { @(Get-Content $settings) } else { @() }
$lines = @($lines | Where-Object { -not $want.Contains(($_ -split " = ", 2)[0]) })
foreach ($k in $want.Keys) { $lines += "$k = $($want[$k])" }
Set-Content $settings $lines

# `show` reaches only a running copy: wait for the copy's window first
$app = Start-Process $exe -PassThru
for ($i = 0; $i -lt 100 -and $app.MainWindowHandle -eq [IntPtr]::Zero -and -not $app.HasExited; $i++) {
    Start-Sleep -Milliseconds 100
    $app.Refresh()
}
# A test copy opens on the rightmost monitor; for Calvin it moves to the middle of the primary one's work area, without
# being activated or raised, so the window in front (a game) keeps the focus
if ($ForCalvin -and $app.MainWindowHandle -ne [IntPtr]::Zero) {
    Add-Type -TypeDefinition @"
using System; using System.Runtime.InteropServices;
public static class QuickLookPlace {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
    [StructLayout(LayoutKind.Sequential)] struct POINT { public int X, Y; }
    [StructLayout(LayoutKind.Sequential)] struct MONITORINFO { public int cb; public RECT mon, work; public uint flags; }
    [DllImport("user32.dll")] static extern IntPtr MonitorFromPoint(POINT p, uint flags);
    [DllImport("user32.dll")] static extern bool GetMonitorInfo(IntPtr m, ref MONITORINFO i);
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int w, int hh, uint f);
    const uint NOSIZE = 0x1, NOZORDER = 0x4, NOACTIVATE = 0x10;
    public static void Centre(IntPtr h) {
        MONITORINFO mi = new MONITORINFO(); mi.cb = Marshal.SizeOf(mi);
        GetMonitorInfo(MonitorFromPoint(new POINT(), 1 /* MONITOR_DEFAULTTOPRIMARY */), ref mi);
        // twice: moving between monitors of different scale resizes the window, and the new size is centred
        for (int i = 0; i < 2; i++) {
            RECT r; GetWindowRect(h, out r);
            int w = r.R - r.L, hh = r.B - r.T;
            SetWindowPos(h, IntPtr.Zero, mi.work.L + (mi.work.R - mi.work.L - w) / 2,
                         mi.work.T + (mi.work.B - mi.work.T - hh) / 2, 0, 0, NOSIZE | NOZORDER | NOACTIVATE);
        }
    }
}
"@
    [QuickLookPlace]::Centre($app.MainWindowHandle)
}
& $exe show $Page
Write-Host ("{0} open in {1:n1} s" -f $Page, ((Get-Date) - $start).TotalSeconds)
