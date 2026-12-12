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
# -Buffer copies the newest -Minutes (20) of the real buffer (G:\Videos\Rekodr\buffer) into <home>\Rekodr\buffer,
# where the copy records, and points the copy's buffer_dir there (Copy-LookBuffer in looklib.ps1: the real buffer is
# only read); without it the copy's buffer setting is its default, in its home. The run says how many streams and sessions the copy has.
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
. "$PSScriptRoot\looklib.ps1"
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

$lookBuf = $null
if ($Buffer) { $lookBuf = Copy-LookBuffer $lookHome $Minutes }
else { Remove-Item -Recurse -Force (Join-Path $lookHome "buffer") -ErrorAction SilentlyContinue }
Set-LookSettings $lookHome $lookBuf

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
if ($Buffer) { Show-LookCounts $lookHome }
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
    Invoke-ReadySound
    Write-Host ("{0} open in {1:n1} s" -f $Page, ((Get-Date) - $start).TotalSeconds)
}
