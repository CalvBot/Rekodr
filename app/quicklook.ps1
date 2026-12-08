# Quick look: builds rekodr.exe from this worktree and opens one page of it, without taking focus.
#
#   pwsh -File app\quicklook.ps1 setup-folder -ForCalvin   build, then leave the footage page open for Calvin,
#                                                          centred on the primary monitor
#   pwsh -File app\quicklook.ps1 setup-folder -Shot a.png  build, open it on the rightmost monitor, save a.png,
#                                                          and quit
#   pwsh -File app\quicklook.ps1 cloudflare -NoBuild       open Options' Cloudflare rows from the last build,
#                                                          left open on the rightmost monitor
#
# <page> is anything `rekodr.exe show` takes: setup, setup-folder, setup-detection, setup-development,
# setup-sharing, setup-sharing-r2-off, setup-sharing-r2-waiting, cloudflare, ...
#
# Only one of our copies is ever open: before it starts one, every test copy on the PC (any worktree's, any home's) is
# sent `quit`, as `rekodr.exe quit` with its home would. The installed Rekodr is never touched: a test copy's message
# window is rekodr.msg.dev.<home hash>, the installed one's plain rekodr.msg.
#
# The copy runs from build\look\ with its home in build\look-home\ (both git-ignored), one per worktree. It is a
# test copy (REKODR_HOME, and REKODR_TEST so it never starts without its home): it opens on the rightmost monitor
# without taking focus, records nothing (with test_record = false a test copy's recorder writes no buffer, and a
# test copy never captures the screen, a window, a camera or any sound), and leaves the hotkeys and Windows' Run
# list alone. Its settings turn the art service, stats and the mic off.
param([Parameter(Mandatory)][string]$Page, [switch]$NoBuild, [switch]$ForCalvin, [string]$Shot)
$ErrorActionPreference = "Stop"
$start = Get-Date
$build = Join-Path $PSScriptRoot "build"
$look = Join-Path $build "look"
$exe = Join-Path $look "rekodr.exe"
$env:REKODR_HOME = Join-Path $build "look-home"
$env:REKODR_TEST = "1"

Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System; using System.Collections.Generic; using System.Runtime.InteropServices; using System.Text;
public static class QuickLook {
    [StructLayout(LayoutKind.Sequential)] struct RECT { public int L, T, R, B; }
    [StructLayout(LayoutKind.Sequential)] struct POINT { public int X, Y; }
    [StructLayout(LayoutKind.Sequential)] struct MONITORINFO { public int cb; public RECT mon, work; public uint flags; }
    [StructLayout(LayoutKind.Sequential)] struct COPYDATASTRUCT { public IntPtr dw; public int cb; public IntPtr data; }
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern IntPtr FindWindowExW(IntPtr parent, IntPtr after, string cls, string title);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] static extern IntPtr SendMessageTimeoutW(IntPtr h, uint msg, IntPtr wp, ref COPYDATASTRUCT lp, uint flags, uint ms, out IntPtr result);
    [DllImport("user32.dll")] static extern IntPtr MonitorFromPoint(POINT p, uint flags);
    [DllImport("user32.dll")] static extern bool GetMonitorInfo(IntPtr m, ref MONITORINFO i);
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int w, int hh, uint f);
    [DllImport("user32.dll")] static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
    [DllImport("user32.dll")] static extern IntPtr SetThreadDpiAwarenessContext(IntPtr c);
    static void PerMonitor() { SetThreadDpiAwarenessContext(new IntPtr(-4)); } // real pixels on every monitor

    // Sends `quit` to every running test copy (main.cpp's send_to_running) and returns their process ids
    public static uint[] QuitTestCopies() {
        var pids = new List<uint>();
        byte[] text = Encoding.ASCII.GetBytes("quit");
        IntPtr buf = Marshal.AllocHGlobal(text.Length);
        Marshal.Copy(text, 0, buf, text.Length);
        IntPtr msgOnly = new IntPtr(-3); // HWND_MESSAGE
        for (IntPtr h = FindWindowExW(msgOnly, IntPtr.Zero, null, null); h != IntPtr.Zero; h = FindWindowExW(msgOnly, h, null, null)) {
            var cls = new StringBuilder(64);
            GetClassNameW(h, cls, cls.Capacity);
            if (!cls.ToString().StartsWith("rekodr.msg.dev.")) continue;
            uint pid; GetWindowThreadProcessId(h, out pid);
            COPYDATASTRUCT cd = new COPYDATASTRUCT { dw = new IntPtr(0x4B424C43) /* COPYDATA_COMMAND */, cb = text.Length, data = buf };
            IntPtr result;
            SendMessageTimeoutW(h, 0x4A /* WM_COPYDATA */, IntPtr.Zero, ref cd, 2 /* SMTO_ABORTIFHUNG */, 5000, out result);
            pids.Add(pid);
        }
        Marshal.FreeHGlobal(buf);
        return pids.ToArray();
    }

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

function Stop-TestCopies {
    foreach ($id in [QuickLook]::QuitTestCopies()) { Wait-Process -Id $id -Timeout 20 -ErrorAction SilentlyContinue }
}

if (-not $NoBuild) {
    & "$PSScriptRoot\build.bat"
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
}

Stop-TestCopies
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
if ($app.MainWindowHandle -eq [IntPtr]::Zero) { Write-Host "The copy's window didn't open"; Stop-TestCopies; exit 1 }
if ($ForCalvin -and -not $Shot) { [QuickLook]::Centre($app.MainWindowHandle) }
& $exe show $Page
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
    Stop-TestCopies
    Write-Host ("{0} saved in {1:n1} s; the copy has quit" -f $Shot, ((Get-Date) - $start).TotalSeconds)
} else {
    Write-Host ("{0} open in {1:n1} s" -f $Page, ((Get-Date) - $start).TotalSeconds)
}
