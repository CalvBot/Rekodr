# Live edit: one dev Rekodr window that is rebuilt and restarted whenever a source file changes.
#
#   pwsh -File app\live.ps1                    watch this worktree: start the dev window, then rebuild and restart
#                                              it on every save (runs until -Stop; start it in the background)
#   pwsh -File app\live.ps1 -Worktree <path>   watch another worktree
#   pwsh -File app\live.ps1 -Minutes 45        the dev window's buffer: the newest 45 minutes of the real one (20)
#   pwsh -File app\live.ps1 -Stop              quit the dev window and the watcher, and delete the dev copy's folder
#
# The dev window is a test copy (REKODR_HOME, REKODR_TEST) in %TEMP%\rekodr-live: its exe in app\, its home in home\,
# with a copy of the newest minutes of the real buffer (Copy-LookBuffer in looklib.ps1) made as it first starts. It
# records nothing and never writes to the real folders. There is only ever one: a new watcher stops the old one and
# its window first. The window never takes focus and opens where it last was (livestate.cpp, REKODR_LIVE): on the
# primary monitor, or on the rightmost while a game is in front there (another program's window has the foreground
# and covers the whole primary monitor).
#
# The watcher looks at app\*.cpp, *.h, *.rc, app\tests\*.cpp and app\r2\*.cpp every 250 ms. A change runs build.bat
# (rekodr.exe only) once the saves have stopped for 300 ms. A failed build leaves the window as it is and prints the
# errors. A good one quits the window (which saves where it is), puts the new exe in its place and starts it again.
# Each restart's time from the file's save to the window being back is printed and logged in live.log.
param([string]$Worktree = (Split-Path $PSScriptRoot), [int]$Minutes = 20, [switch]$Stop)
$ErrorActionPreference = "Stop"
. "$PSScriptRoot\looklib.ps1"
$root = Join-Path $env:TEMP "rekodr-live"
$appDir = Join-Path $root "app"
$exe = Join-Path $appDir "rekodr.exe"
$liveHome = Join-Path $root "home"
$pidFile = Join-Path $root "watcher.pid"
$logFile = Join-Path $root "live.log"
$env:REKODR_HOME = $liveHome
$env:REKODR_TEST = "1"

Add-Type -TypeDefinition @"
using System; using System.Runtime.InteropServices; using System.Text;
public static class LiveWin {
    [StructLayout(LayoutKind.Sequential)] struct RECT { public int L, T, R, B; }
    [StructLayout(LayoutKind.Sequential)] struct MONITORINFO { public int cb; public RECT mon, work; public uint flags; }
    [DllImport("user32.dll")] static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] static extern IntPtr MonitorFromWindow(IntPtr h, uint flags);
    [DllImport("user32.dll")] static extern bool GetMonitorInfo(IntPtr m, ref MONITORINFO i);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    static extern int GetClassName(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")] static extern IntPtr SetThreadDpiAwarenessContext(IntPtr c);

    // The process whose window has the foreground and covers the whole primary monitor (a game), 0 = none
    public static uint FullScreenOnPrimary() {
        SetThreadDpiAwarenessContext(new IntPtr(-4)); // real pixels on every monitor
        IntPtr h = GetForegroundWindow();
        if (h == IntPtr.Zero || !IsWindowVisible(h)) return 0;
        StringBuilder cls = new StringBuilder(64);
        GetClassName(h, cls, cls.Capacity);
        string c = cls.ToString();
        if (c == "Progman" || c == "WorkerW" || c == "Shell_TrayWnd") return 0; // the desktop
        MONITORINFO mi = new MONITORINFO(); mi.cb = Marshal.SizeOf(mi);
        RECT r;
        if (!GetWindowRect(h, out r) || !GetMonitorInfo(MonitorFromWindow(h, 2 /* NEAREST */), ref mi)) return 0;
        if ((mi.flags & 1) == 0) return 0; // MONITORINFOF_PRIMARY
        if (r.L > mi.mon.L || r.T > mi.mon.T || r.R < mi.mon.R || r.B < mi.mon.B) return 0;
        uint pid; GetWindowThreadProcessId(h, out pid);
        return pid;
    }
}
"@

function Write-Live($text) {
    $line = "{0:HH:mm:ss} {1}" -f (Get-Date), $text
    Write-Host $line
    if (Test-Path $root) { Add-Content $logFile $line }
}

# The dev window's processes (the window's and any recorder of it)
function Get-LiveProcs {
    @(Get-CimInstance Win32_Process -Filter "Name = 'rekodr.exe'" | Where-Object { $_.ExecutablePath -eq $exe })
}

# Quits the dev window as `rekodr.exe quit` with its home, so it saves where it is; ended outright if it hasn't
# gone in 20 s
function Stop-LiveWindow {
    $procs = Get-LiveProcs
    if (-not $procs) { return }
    & $exe quit
    foreach ($p in $procs) { Wait-Process -Id $p.ProcessId -Timeout 20 -ErrorAction SilentlyContinue }
    foreach ($p in Get-LiveProcs) {
        Write-Live "the dev window didn't quit in 20 s: ended (pid $($p.ProcessId))"
        Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue
    }
}

# Starts the dev window on the monitor it goes on; the time it took until its window is there, or -1
function Start-LiveWindow {
    $env:REKODR_LIVE = if ([LiveWin]::FullScreenOnPrimary()) { "side" } else { "main" }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $app = Start-Process $exe -ArgumentList open -PassThru
    while ($app.MainWindowHandle -eq [IntPtr]::Zero -and -not $app.HasExited -and $sw.ElapsedMilliseconds -lt 20000) {
        Start-Sleep -Milliseconds 20
        $app.Refresh()
    }
    if ($app.MainWindowHandle -eq [IntPtr]::Zero) { Write-Live "the dev window didn't open"; return -1 }
    $sw.Elapsed.TotalSeconds
}

# The other watcher, if one runs
function Stop-Watcher {
    if (-not (Test-Path $pidFile)) { return }
    $old = [int](Get-Content $pidFile -ErrorAction SilentlyContinue)
    $p = if ($old -and $old -ne $PID) { Get-Process -Id $old -ErrorAction SilentlyContinue }
    if ($p -and $p.ProcessName -match '^pwsh|^powershell') {
        taskkill /T /F /PID $old | Out-Null # and its build, if one runs
        $p.WaitForExit(5000) | Out-Null
        Write-Host "Stopped the watcher (pid $old)"
    }
    Remove-Item $pidFile -ErrorAction SilentlyContinue
}

if ($Stop) {
    Stop-Watcher
    Stop-LiveWindow
    $left = Get-LiveProcs
    if ($left) { Write-Host "Still running: pids $($left.ProcessId -join ', ')"; exit 1 }
    if (Test-Path $root) { Remove-Item -Recurse -Force $root }
    Write-Host "The dev window and the watcher are stopped; $root is deleted"
    exit 0
}

$src = Join-Path (Resolve-Path $Worktree) "app"
$bat = Join-Path $src "build.bat"
if (-not (Test-Path $bat)) { Write-Host "No app\build.bat in $Worktree"; exit 1 }
Stop-Watcher
Stop-LiveWindow
New-Item -ItemType Directory -Force $appDir, $liveHome | Out-Null
Set-Content $pidFile $PID

# The sources build.bat compiles, newest first
function Get-Sources {
    $all = @(Get-ChildItem "$src\*" -File -Include *.cpp, *.h, *.rc) +
        @(Get-ChildItem "$src\tests\*.cpp", "$src\r2\*.cpp" -File)
    $all | Sort-Object LastWriteTimeUtc -Descending
}

# build.bat; true when it built. Its errors are printed when it fails.
function Invoke-Build {
    $out = cmd /c "`"$bat`"" 2>&1
    if ($LASTEXITCODE -eq 0) { return $true }
    $errors = @($out | Where-Object { "$_" -match '\berror\b|fatal' })
    if (-not $errors) { $errors = @($out | Select-Object -Last 20) }
    Write-Live "build failed; the window stays as it is:"
    $errors | ForEach-Object { Write-Host "  $_" }
    $false
}

# The new exe and any newer FFmpeg DLLs in the dev copy's folder
function Copy-Build {
    $build = Join-Path $src "build"
    Copy-Item (Join-Path $build "rekodr.exe") $exe -Force
    Get-ChildItem (Join-Path $build "*.dll") | ForEach-Object {
        $to = Join-Path $appDir $_.Name
        if (-not (Test-Path $to) -or (Get-Item $to).LastWriteTime -lt $_.LastWriteTime) { Copy-Item $_.FullName $to }
    }
}

# The first start: a build, the buffer copied, the settings
Write-Live "watching $src"
$seen = (Get-Sources | Select-Object -First 1).LastWriteTimeUtc
if (-not (Invoke-Build)) { Write-Live "waiting for a change that builds" }
else {
    Copy-Build
    $buf = Join-Path $liveHome "Rekodr\buffer"
    if (-not (Test-Path $buf)) { $buf = Copy-LookBuffer $liveHome $Minutes }
    Set-LookSettings $liveHome $buf @{ setup_done = "true" }
    $took = Start-LiveWindow
    if ($took -ge 0) {
        Invoke-ReadySound $logFile
        $where = if ($env:REKODR_LIVE -eq "side") { "rightmost" } else { "primary" }
        Write-Live ("dev window open in {0:n1} s, on the {1} monitor" -f $took, $where)
        if (-not (Test-Path (Join-Path $liveHome "local\live.txt"))) { Show-LookCounts $liveHome }
    }
}

while ($true) {
    Start-Sleep -Milliseconds 250
    $changed = @(Get-Sources | Where-Object { $_.LastWriteTimeUtc -gt $seen })
    if (-not $changed) { continue }
    # Saves of several files land together: wait until they stop
    do {
        $newest = $changed[0].LastWriteTimeUtc
        Start-Sleep -Milliseconds 300
        $changed = @(Get-Sources | Where-Object { $_.LastWriteTimeUtc -gt $seen })
    } while ($changed[0].LastWriteTimeUtc -gt $newest)
    $seen = $newest
    $names = ($changed | Select-Object -First 3 | ForEach-Object Name) -join ", "
    Write-Live "changed: $names"
    $sw = [Diagnostics.Stopwatch]::StartNew()
    if (-not (Invoke-Build)) { continue }
    $built = $sw.Elapsed.TotalSeconds
    $sw.Restart()
    Stop-LiveWindow
    $quit = $sw.Elapsed.TotalSeconds
    Copy-Build
    if (-not (Test-Path (Join-Path $liveHome "buffer"))) { # the first start's build failed
        Set-LookSettings $liveHome (Copy-LookBuffer $liveHome $Minutes) @{ setup_done = "true" }
    }
    $open = Start-LiveWindow
    if ($open -lt 0) { continue }
    Invoke-ReadySound $logFile
    $total = ([DateTime]::UtcNow - $newest).TotalSeconds
    Write-Live ("saved -> window back: {0:n1} s (build {1:n1} s, quit {2:n1} s, start {3:n1} s)" -f $total, $built,
        $quit, $open)
}
