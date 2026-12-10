# Quick look: builds rekodr.exe from this worktree and opens one page of it, without taking focus.
#
#   pwsh -File app\quicklook.ps1 setup-folder -ForCalvin   build, then leave the footage page open for Calvin,
#                                                          centred on the primary monitor
#   pwsh -File app\quicklook.ps1 setup-folder -Shot a.png  build, open it on the rightmost monitor, save a.png,
#                                                          and quit
#   pwsh -File app\quicklook.ps1 cloudflare -NoBuild       open Options' Cloudflare rows from the last build,
#                                                          left open on the rightmost monitor
#   pwsh -File app\quicklook.ps1 timeline -Buffer -Main    build, copy the newest 20 minutes of the real buffer into
#                                                          the copy's own, and open the timeline centred on the
#                                                          primary monitor (-Minutes 45 copies 45)
#
# -Main centres the window on the primary monitor without taking focus, as -ForCalvin does, but as a plain look: no
# hand-off, quit by the next run like any other.
#
# -Buffer copies the newest -Minutes (20) of the real buffer (G:\Videos\Rekodr\buffer) into <home>\buffer and points
# the copy's buffer_dir there; without it the copy's buffer setting is its default, in its home. The real buffer is
# only read: each file is opened sharing read, write and delete, so the recorder and its pruner never wait on it, and
# a file being written or pruned meanwhile is left out. From each video run (and the webcam's) its anchor.txt and the
# segments ending in the range with their list.csv lines; from each audio stream its meta.json, peaks.bin, the
# segments in the range with their lines and the waveform chunks reaching into it; from activity.tsv and focus.tsv
# the lines in the range and the one before it, from gaps.tsv the gaps ending in it. Sessions come back from
# activity.tsv as the copy starts; the run says how many streams and sessions the copy has.
#
# <page> is anything `rekodr.exe show` takes: setup, setup-folder, setup-detection, setup-development,
# setup-sharing, setup-sharing-r2-off, setup-sharing-r2-waiting, cloudflare, ...
#
# Each worktree has two look copies, in git-ignored folders: build\look\ with its home in build\look-home\ (left
# open, -ForCalvin or not), and build\look-shot\ with build\look-shot-home\ (-Shot). A hand-off for Calvin has
# for-calvin.txt in its home. Which copies a run quits, of every worktree's look copies (test.bat's copies and the
# installed Rekodr are never touched):
#   -ForCalvin  all of them, older hand-offs too: Calvin sees the newest
#   otherwise   its own, and others only when they are no hand-off and older than 60 s (stuck); it waits for a
#               younger one to finish first. A hand-off from another worktree stays open beside it.
# A copy is quit as `rekodr.exe quit` with its home. A recorder whose copy was ended from outside (Task Manager) goes
# on alone with no window to send `quit` to: a copy of its home is started, takes it over, and is quit.
#
# A look copy is a test copy (REKODR_HOME, and REKODR_TEST so it never starts without its home): it opens on the
# rightmost monitor without taking focus, records nothing (with test_record = false a test copy's recorder writes no
# buffer, and a test copy never captures the screen, a window, a camera or any sound), and leaves the hotkeys and
# Windows' Run list alone. Its settings turn the art service, stats and the mic off.
param([Parameter(Mandatory)][string]$Page, [switch]$NoBuild, [switch]$ForCalvin, [string]$Shot, [switch]$Main,
      [switch]$Buffer, [int]$Minutes = 20)
$ErrorActionPreference = "Stop"
$start = Get-Date
$build = Join-Path $PSScriptRoot "build"
$dir = if ($Shot) { "look-shot" } else { "look" }
$look = Join-Path $build $dir
$exe = Join-Path $look "rekodr.exe"
$lookHome = Join-Path $build "$dir-home"
$env:REKODR_HOME = $lookHome
$env:REKODR_TEST = "1"

Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System; using System.Runtime.InteropServices;
public static class QuickLook {
    [StructLayout(LayoutKind.Sequential)] struct RECT { public int L, T, R, B; }
    [StructLayout(LayoutKind.Sequential)] struct POINT { public int X, Y; }
    [StructLayout(LayoutKind.Sequential)] struct MONITORINFO { public int cb; public RECT mon, work; public uint flags; }
    [DllImport("user32.dll")] static extern IntPtr MonitorFromPoint(POINT p, uint flags);
    [DllImport("user32.dll")] static extern bool GetMonitorInfo(IntPtr m, ref MONITORINFO i);
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int w, int hh, uint f);
    [DllImport("user32.dll")] static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
    [DllImport("user32.dll")] static extern IntPtr SetThreadDpiAwarenessContext(IntPtr c);
    static void PerMonitor() { SetThreadDpiAwarenessContext(new IntPtr(-4)); } // real pixels on every monitor

    // Moves the window to the middle of the primary monitor's work area, without activating or raising it
    public static void Centre(IntPtr h) {
        PerMonitor();
        MONITORINFO mi = new MONITORINFO(); mi.cb = Marshal.SizeOf(mi);
        GetMonitorInfo(MonitorFromPoint(new POINT(), 1 /* MONITOR_DEFAULTTOPRIMARY */), ref mi);
        // twice: moving between monitors of different scale resizes the window, and the new size is centred
        for (int i = 0; i < 2; i++) {
            RECT r; GetWindowRect(h, out r);
            int w = r.R - r.L, hh = r.B - r.T;
            SetWindowPos(h, IntPtr.Zero, mi.work.L + (mi.work.R - mi.work.L - w) / 2,
                         mi.work.T + (mi.work.B - mi.work.T - hh) / 2, 0, 0, 0x1 | 0x4 | 0x10); // NOSIZE NOZORDER NOACTIVATE
        }
    }

    // The window's size in real pixels, and the window as it draws itself (PrintWindow) into a device context
    public static int[] Size(IntPtr h) {
        PerMonitor();
        RECT r; GetWindowRect(h, out r);
        return new int[] { r.R - r.L, r.B - r.T };
    }
    public static void Print(IntPtr h, IntPtr dc) {
        PerMonitor();
        PrintWindow(h, dc, 2 /* PW_RENDERFULLCONTENT */);
    }
}
"@

# Every worktree's running look copies, one per exe: its home, whether it's a hand-off, its age, and whether only a
# recorder is left of it
function Get-LookCopies {
    $procs = @(Get-CimInstance Win32_Process -Filter "Name = 'rekodr.exe'" |
        Where-Object { $_.ExecutablePath -match '\\build\\look(-shot)?\\rekodr\.exe$' })
    foreach ($g in ($procs | Group-Object ExecutablePath)) {
        $dirOf = Split-Path $g.Name
        $h = Join-Path (Split-Path $dirOf) ((Split-Path $dirOf -Leaf) + "-home")
        $main = @($g.Group | Where-Object { $_.CommandLine -notmatch '"?\s+record\b' })
        $born = ($(if ($main) { $main } else { $g.Group }) | Measure-Object CreationDate -Minimum).Minimum
        [pscustomobject]@{
            Exe = $g.Name; Home = $h; HandOff = Test-Path (Join-Path $h "for-calvin.txt")
            Age = ((Get-Date) - $born).TotalSeconds; RecorderOnly = -not $main; Pids = @($g.Group.ProcessId)
        }
    }
}

# Quits one look copy the way `rekodr.exe quit` with its home does
function Stop-LookCopy($c) {
    $mine = $env:REKODR_HOME
    $env:REKODR_HOME = $c.Home
    try {
        if ($c.RecorderOnly) { # a copy of its home takes the recorder over, so its quit stops the recorder too
            $taker = Start-Process $c.Exe -ArgumentList open -PassThru
            for ($i = 0; $i -lt 100 -and $taker.MainWindowHandle -eq [IntPtr]::Zero -and -not $taker.HasExited; $i++) {
                Start-Sleep -Milliseconds 100
                $taker.Refresh()
            }
            Start-Sleep -Seconds 2
        }
        & $c.Exe quit
        foreach ($id in $c.Pids) { Wait-Process -Id $id -Timeout 20 -ErrorAction SilentlyContinue }
        Start-Sleep -Milliseconds 500
    } finally {
        $env:REKODR_HOME = $mine
    }
}

# Makes way for this run's copy by the rules at the top. Stops the script, copying nothing, if its own exe is
# still in use.
function Clear-LookCopies {
    $deadline = (Get-Date).AddSeconds(90)
    do {
        $waiting = $false
        foreach ($c in Get-LookCopies) {
            if ($ForCalvin -or $c.Exe -eq $exe) {
                if ($c.Exe -eq $exe -and $c.HandOff -and -not $ForCalvin) {
                    Write-Host "This worktree's copy at $($c.Exe) is open for Calvin; -ForCalvin replaces it."
                    exit 1
                }
                Stop-LookCopy $c
            } elseif ($c.HandOff) {
                Write-Host "Leaving Calvin's copy from $($c.Exe) open."
            } elseif ($c.Age -ge 60) {
                Write-Host "Quitting a look copy that's been open $([int]$c.Age) s: $($c.Exe)"
                Stop-LookCopy $c
            } else {
                Write-Host "Waiting for another look copy to finish: $($c.Exe)"
                $waiting = $true
            }
        }
        if ($waiting) { Start-Sleep -Seconds 2 }
    } while ($waiting -and (Get-Date) -lt $deadline)
    $left = @(Get-LookCopies | Where-Object { $_.Exe -eq $exe -or ($ForCalvin) -or (-not $_.HandOff) })
    if ($left) {
        $list = ($left | ForEach-Object { "  $($_.Exe), pids $($_.Pids -join ', ')" }) -join "`n"
        Write-Host "These look copies didn't quit, so nothing was copied or opened:`n$list"
        exit 1
    }
}

if (-not $NoBuild) {
    & "$PSScriptRoot\build.bat"
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
}

Clear-LookCopies
New-Item -ItemType Directory -Force $look, (Join-Path $lookHome "config") | Out-Null
Copy-Item (Join-Path $build "rekodr.exe") $exe
Get-ChildItem (Join-Path $build "*.dll") | ForEach-Object {
    $to = Join-Path $look $_.Name
    if (-not (Test-Path $to) -or (Get-Item $to).LastWriteTime -lt $_.LastWriteTime) { Copy-Item $_.FullName $to }
}
$marker = Join-Path $lookHome "for-calvin.txt"
if ($ForCalvin -and -not $Shot) { Set-Content $marker "Calvin's quick look: $Page" }
else { Remove-Item $marker -ErrorAction SilentlyContinue }

# A file of the real buffer opened sharing read, write and delete, or $null when it's gone or being written
function Open-Shared($path) {
    try { [IO.File]::Open($path, 'Open', 'Read', [IO.FileShare]'ReadWrite, Delete') } catch { $null }
}
function Read-Shared($path) {
    $in = Open-Shared $path
    if (-not $in) { return @() }
    try { @((New-Object IO.StreamReader $in).ReadToEnd() -split "`r?`n" | Where-Object { $_ }) }
    finally { $in.Dispose() }
}
# Bytes copied, 0 when the file couldn't be opened
function Copy-Shared($from, $to) {
    $in = Open-Shared $from
    if (-not $in) { return [int64]0 }
    try {
        $out = [IO.File]::Create($to)
        try { $in.CopyTo($out); [int64]$out.Length } finally { $out.Dispose() }
    } finally { $in.Dispose() }
}

$lookBuf = Join-Path $lookHome "buffer"
if (Test-Path $lookBuf) { Remove-Item -Recurse -Force $lookBuf }
if ($Buffer) {
    $realBuf = "G:\Videos\Rekodr\buffer"
    $from = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds() * 1000 - [int64]$Minutes * 60000000
    $got = @{ runs = 0; segs = 0; streams = 0; bytes = [int64]0 }
    New-Item -ItemType Directory $lookBuf | Out-Null
    Remove-Item (Join-Path $lookHome "local\sessions.txt") -ErrorAction SilentlyContinue

    # The list.csv lines ("name,start,end", seconds from $zero us) ending at or after $from, with their files; the
    # number of segments copied
    function Copy-Listed($src, $dst, [int64]$zero) {
        $kept = @()
        foreach ($l in Read-Shared (Join-Path $src "list.csv")) {
            $f = $l -split ","
            $end = 0.0
            if ($f.Count -lt 3 -or -not [double]::TryParse($f[2], [Globalization.NumberStyles]::Float,
                    [Globalization.CultureInfo]::InvariantCulture, [ref]$end)) { continue }
            if ($zero + $end * 1e6 -lt $from) { continue }
            New-Item -ItemType Directory -Force $dst | Out-Null
            $b = Copy-Shared (Join-Path $src $f[0]) (Join-Path $dst $f[0])
            if ($b) { $kept += $l; $got.bytes += $b }
        }
        if ($kept) { [IO.File]::WriteAllLines((Join-Path $dst "list.csv"), [string[]]$kept) }
        $kept.Count
    }

    foreach ($kind in "video", "cam") {
        foreach ($run in Get-ChildItem -Directory (Join-Path $realBuf $kind) -ErrorAction SilentlyContinue) {
            $anchor = (Read-Shared (Join-Path $run.FullName "anchor.txt")) | Select-Object -First 1
            if (-not $anchor) { continue }
            $dst = Join-Path $lookBuf "$kind\$($run.Name)"
            $n = Copy-Listed $run.FullName $dst ([int64]$anchor.Trim())
            if (-not $n) { continue }
            [IO.File]::WriteAllText((Join-Path $dst "anchor.txt"), $anchor)
            if ($kind -eq "video") { $got.runs++; $got.segs += $n }
        }
    }

    foreach ($st in Get-ChildItem -Directory (Join-Path $realBuf "audio") -ErrorAction SilentlyContinue) {
        $meta = (Read-Shared (Join-Path $st.FullName "meta.json")) -join "`n"
        if ($meta -notmatch '"start_us"\s*:\s*(\d+)') { continue }
        $zero = [int64]$Matches[1]
        $dst = Join-Path $lookBuf "audio\$($st.Name)"
        if (-not (Copy-Listed $st.FullName $dst $zero)) { continue }
        [IO.File]::WriteAllText((Join-Path $dst "meta.json"), $meta)
        $got.bytes += Copy-Shared (Join-Path $st.FullName "peaks.bin") (Join-Path $dst "peaks.bin")
        # w_NNNNN.wave holds the 10 minutes from start_us + N * 10 minutes
        foreach ($w in Get-ChildItem (Join-Path $st.FullName "w_*.wave") -ErrorAction SilentlyContinue) {
            if ($w.BaseName -notmatch '^w_(\d+)$') { continue }
            if ($zero + ([int64]$Matches[1] + 1) * 600000000 -lt $from) { continue }
            $got.bytes += Copy-Shared $w.FullName (Join-Path $dst $w.Name)
        }
        $got.streams++
    }

    # activity.tsv and focus.tsv ("us<TAB>exe"): the lines in range and the one before, which says what was on at
    # its start; gaps.tsv ("from<TAB>to<TAB>why"): the gaps ending in range
    foreach ($name in "activity.tsv", "focus.tsv", "gaps.tsv") {
        $lines = Read-Shared (Join-Path $realBuf $name)
        if (-not $lines) { continue }
        $col = if ($name -eq "gaps.tsv") { 1 } else { 0 }
        $keep = @()
        $before = $null
        foreach ($l in $lines) {
            $us = [int64]0
            if (-not [int64]::TryParse(($l -split "`t")[$col], [ref]$us)) { continue }
            if ($us -ge $from) { $keep += $l } elseif ($col -eq 0) { $before = $l }
        }
        if ($before) { $keep = @($before) + $keep }
        if ($keep) { [IO.File]::WriteAllLines((Join-Path $lookBuf $name), [string[]]$keep) }
    }
    Write-Host ("Buffer: the last {0} min, {1} video runs ({2} segments), {3} audio streams, {4:n0} MB" -f
        $Minutes, $got.runs, $got.segs, $got.streams, ($got.bytes / 1MB))
}

# The test copy's settings: no art service, no stats, no mic, no recording
$settings = Join-Path $lookHome "config\settings.txt"
$want = [ordered]@{ art_service = ""; send_stats = "false"; mic = "false"; mic_raw = "false"; test_record = "false" }
$lines = if (Test-Path $settings) { @(Get-Content $settings) } else { @() }
$lines = @($lines | Where-Object { -not $want.Contains(($_ -split " = ", 2)[0]) -and $_ -notmatch "^buffer_dir = " })
foreach ($k in $want.Keys) { $lines += "$k = $($want[$k])" }
if ($Buffer) { $lines += "buffer_dir = $lookBuf" }
Set-Content $settings $lines

# `show` reaches only a running copy: wait for the copy's window first. `open` shows the window even when the home's
# setup is done, where a plain start goes to the tray.
$app = Start-Process $exe -ArgumentList open -PassThru
for ($i = 0; $i -lt 100 -and $app.MainWindowHandle -eq [IntPtr]::Zero -and -not $app.HasExited; $i++) {
    Start-Sleep -Milliseconds 100
    $app.Refresh()
}
$own = { Get-LookCopies | Where-Object Exe -eq $exe }
if ($app.MainWindowHandle -eq [IntPtr]::Zero) {
    Write-Host "The copy's window didn't open"
    foreach ($c in & $own) { Stop-LookCopy $c }
    exit 1
}
if (($ForCalvin -or $Main) -and -not $Shot) { [QuickLook]::Centre($app.MainWindowHandle) }
& $exe show $Page
if ($Buffer) {
    # The copy rebuilds its sessions from activity.tsv as it starts
    $sessions = Join-Path $lookHome "local\sessions.txt"
    for ($i = 0; $i -lt 150 -and -not (Test-Path $sessions); $i++) { Start-Sleep -Milliseconds 100 }
    $count = @(Read-Shared $sessions | Where-Object { $_ -like "session`t*" }).Count
    $shown = @(Get-ChildItem -Directory (Join-Path $lookBuf "audio") -ErrorAction SilentlyContinue).Count
    Write-Host "The copy has $shown audio streams and $count sessions"
}
if ($Shot) {
    Start-Sleep -Milliseconds 1500 # the page settles: popups size themselves over a few frames
    $size = [QuickLook]::Size($app.MainWindowHandle)
    $bmp = New-Object System.Drawing.Bitmap $size[0], $size[1]
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $dc = $g.GetHdc()
    [QuickLook]::Print($app.MainWindowHandle, $dc)
    $g.ReleaseHdc($dc)
    $g.Dispose()
    $bmp.Save([IO.Path]::GetFullPath($Shot), [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
    foreach ($c in & $own) { Stop-LookCopy $c }
    Write-Host ("{0} saved in {1:n1} s; the copy has quit" -f $Shot, ((Get-Date) - $start).TotalSeconds)
} else {
    Write-Host ("{0} open in {1:n1} s" -f $Page, ((Get-Date) - $start).TotalSeconds)
}
