# Builds app\build\rekodr.exe from the single translation unit rekodr.cpp and vendor.obj (vendor.cpp: Dear ImGui and
# Zstandard's decoder, rebuilt only when a vendor file or this script changes).
#   build.ps1           optimised build
#   build.ps1 debug     debug build, same place
#   build.ps1 release   optimised build plus the setup, dist\rekodr-setup.exe (pack.ps1), and its update signature
#                       (release.ps1)
#   build.ps1 tests     app\build\tests.exe, the whole program plus its tests (test.ps1 builds and runs it)
# Finds Visual Studio with vswhere. FFmpeg comes from the pinned bundle in deps\ffmpeg (ffmpeg-fetch.ps1) or the
# unpacked bundle REKODR_FFMPEG names, DeepFilterNet's rekodr_df.dll likewise (deepfilter-fetch.ps1,
# REKODR_DEEPFILTER), and libdatachannel from rtc-build.ps1. Their DLLs go next to the exe.
#requires -Version 7.3
param([ValidateSet('', 'debug', 'release', 'tests')][string]$Kind = '')
$ErrorActionPreference = 'Stop'

function Fail([string]$Message) { Write-Host "error: $Message"; exit 1 }
# Runs a program and ends the build with its exit code when it fails
function Run {
    $exe, $rest = $args
    & $exe @rest
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
}
function RunScript([string]$File) { Run pwsh -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot $File) }
# Copies the files that are missing from, or newer than, the ones in $To
function CopyNewer([string[]]$Files, [string]$To) {
    foreach ($f in Get-Item $Files) {
        $d = Join-Path $To $f.Name
        if (-not (Test-Path $d) -or $f.LastWriteTimeUtc -gt (Get-Item $d).LastWriteTimeUtc) { Copy-Item $f $d -Force }
    }
}

# The build runs in app\ and with Visual Studio's variables; the caller's folder and variables are put back after.
$envBefore = [Environment]::GetEnvironmentVariables()
Push-Location $PSScriptRoot
try {
    $tests = $Kind -eq 'tests'
    $out = if ($tests) { 'build\tests' } else { 'build' }
    New-Item -ItemType Directory -Force $out | Out-Null

    if (-not (Get-Command cl -ErrorAction SilentlyContinue)) {
        # Shells like Git Bash drop variables with brackets in their names, such as ProgramFiles(x86).
        $pf86 = [Environment]::GetEnvironmentVariable('ProgramFiles(x86)')
        if (-not $pf86) { $pf86 = "$env:SystemDrive\Program Files (x86)" }
        # Visual Studio's own scripts run vswhere too, from the PATH
        $env:PATH = "$pf86\Microsoft Visual Studio\Installer;$env:PATH"
        $vs = vswhere -latest -products * -requires `
            Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if (-not $vs) { Fail 'no Visual Studio with the C++ x64 build tools' }
        Import-Module "$vs\Common7\Tools\Microsoft.VisualStudio.DevShell.dll"
        $vsArgs = '-arch=x64 -host_arch=x64 -no_logo'
        Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments $vsArgs | Out-Null
    }

    $flags = @('/nologo', '/std:c++20', '/utf-8', '/W4', '/wd4100', '/wd4505', '/GR-', '/EHs-c-', '/D_HAS_EXCEPTIONS=0',
        '/Zi', '/FS')
    $libs = @('user32.lib', 'gdi32.lib', 'shell32.lib', 'ole32.lib', 'advapi32.lib', 'd3d11.lib', 'dxgi.lib',
        'dwmapi.lib', 'dbghelp.lib', 'imm32.lib', 'mmdevapi.lib', 'windowscodecs.lib', 'oleaut32.lib', 'winhttp.lib',
        'bcrypt.lib', 'shcore.lib',
        'crypt32.lib') # Share raw file keeps its links encrypted for the user (CryptProtectData)

    $ffmpeg = $env:REKODR_FFMPEG
    if (-not $ffmpeg) { RunScript ffmpeg-fetch.ps1; $ffmpeg = "$PSScriptRoot\deps\ffmpeg" }
    if (-not (Test-Path "$ffmpeg\include\libavcodec\avcodec.h")) { Fail "no FFmpeg bundle in $ffmpeg" }
    # The bundle's release tag (BUILD.txt's first word), for the About page's link to its source
    $ffmpegTag = (Get-Content "$ffmpeg\BUILD.txt" | Where-Object { $_ } | Select-Object -First 1).Split(':')[0]
    $flags += "/I$ffmpeg\include", "/DFFMPEG_TAG=`"$ffmpegTag`""
    $libs += "/LIBPATH:$ffmpeg\lib", 'avcodec.lib', 'avformat.lib', 'avfilter.lib', 'avutil.lib', 'swscale.lib',
        'swresample.lib', 'avdevice.lib'

    # DeepFilterNet's rekodr_df.dll, the mic's Clean, loaded when first used
    $deepfilter = $env:REKODR_DEEPFILTER
    if (-not $deepfilter) { RunScript deepfilter-fetch.ps1; $deepfilter = "$PSScriptRoot\deps\deepfilter" }
    if (-not (Test-Path "$deepfilter\bin\rekodr_df.dll")) { Fail "no DeepFilterNet in $deepfilter" }

    # libdatachannel and its Mbed TLS, static: Share raw file's direct connections
    RunScript rtc-build.ps1
    $flags += "/I$PSScriptRoot\deps\rtc\include", '/DRTC_STATIC'
    $libs += "/LIBPATH:$PSScriptRoot\deps\rtc\lib", 'datachannel.lib', 'juice.lib', 'usrsctp.lib', 'mbedtls.lib',
        'mbedx509.lib', 'mbedcrypto.lib', 'everest.lib', 'p256m.lib'

    if ($tests) {
        $flags += '/FC', '/Od', '/MT'
    } else {
        # /pathmap writes source paths as .\... and /PDBALTPATH names the .pdb without its folder, so the exe holds
        # no path from this PC. /pathmap needs /experimental:deterministic, which warns (5048) on __DATE__ and
        # __TIME__.
        $flags += '/wd5048', '/experimental:deterministic', "/pathmap:$PSScriptRoot=."
        $flags += if ($Kind -eq 'debug') { '/Od', '/MTd', '/DDEBUG' } else { '/O2', '/MT' }
    }

    # vendor.cpp into one .obj for each kind of build, unless it is newer than every vendor file and this script.
    # Its debug info goes inside the .obj (/Z7), so a kept .obj needs no compiler .pdb beside it.
    $vendor = if ($tests) { 'build\tests\vendor.obj' } elseif ($Kind -eq 'debug') { 'build\vendor-debug.obj' } `
        else { 'build\vendor.obj' }
    $obj = Get-Item $vendor -ErrorAction SilentlyContinue
    $inputs = @(Get-ChildItem vendor -Recurse -File) + @(Get-Item vendor.cpp, build.ps1)
    if (-not $obj -or @($inputs | Where-Object { $_.LastWriteTimeUtc -gt $obj.LastWriteTimeUtc }).Count) {
        Write-Host "vendor.cpp: building $vendor"
        Run cl @($flags -replace '^/Zi$', '/Z7') /c vendor.cpp "/Fo$vendor"
    }

    if ($tests) {
        # Tests never call the service, so they sign with a made-up key.
        $flags += '/DREKODR_SERVICE_KEY="test-key"'
        # With the app's resources: the tests read the clip pages' Worker from them
        Run rc /nologo /fo build\tests\rekodr.res rekodr.rc
        Run cl @flags tests.cpp $vendor build\tests\rekodr.res /Fobuild\tests\ /Fdbuild\tests\ /Febuild\tests.exe `
            /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO @libs
    } else {
        # The service's signing key: REKODR_SERVICE_KEY, or the file ~\.secrets\rekodr-service-key. It is never in
        # the repo.
        $key = $env:REKODR_SERVICE_KEY
        $keyFile = "$env:USERPROFILE\.secrets\rekodr-service-key"
        if (-not $key -and (Test-Path $keyFile)) { $key = (Get-Content $keyFile -TotalCount 1).Trim() }
        if (-not $key) { Fail 'no service key: set REKODR_SERVICE_KEY or write ~\.secrets\rekodr-service-key' }
        $flags += "/DREKODR_SERVICE_KEY=`"$key`""
        # release.yml sets REKODR_RELEASE=1: only that build updates itself. Every other build is a dev build.
        if ($env:REKODR_RELEASE -eq '1') { $flags += '/DREKODR_RELEASE' }
        # REKODR_SCRUB_BENCH=1: the scrub benchmark's build, with the Timeline's scrub source switch (app.h).
        if ($env:REKODR_SCRUB_BENCH -eq '1') { $flags += '/DREKODR_SCRUB_BENCH' }
        # The short commit, which a dev build's window title names (ui_window_title); empty when git can't say.
        $commit = git rev-parse --short HEAD 2>$null
        if ($LASTEXITCODE) { $commit = '' }
        $flags += "/DREKODR_COMMIT=`"$commit`""
        # Delay-loaded, so the setup starts without them and the exe finds them in its version folder (install.cpp).
        $libs += 'delayimp.lib', '/ignore:4199'
        $libs += Get-ChildItem "$ffmpeg\bin\*.dll" | ForEach-Object { "/DELAYLOAD:$($_.Name)" }

        # ASCII only: no byte above 127 in the sources, and no non-ASCII text written as hex escapes in strings
        # either (a middle dot as C2 B7, say). Icon font glyphs (private use area, escapes starting EE or EF) are
        # pictures, not text, and are allowed.
        $bad = 0
        foreach ($f in Get-ChildItem *.cpp, *.h, *.rc, *.ps1, tests\*.cpp, r2\*.cpp) {
            $n = 0
            foreach ($l in [IO.File]::ReadAllLines($f.FullName, [Text.Encoding]::GetEncoding(28591))) {
                $n++
                if ($l -match '[^\x00-\x7F]' -or $l -match '\\x([cd][0-9a-f]|e[0-9a-d]|f[0-4])') {
                    Write-Host ('{0}({1}): error: non-ASCII text: {2}' -f $f.Name, $n, $l.Trim())
                    $bad++
                }
            }
        }
        if ($bad) { exit 1 }

        # No names of programs Rekodr's ideas came from, or of the tools that helped write it: the check and its list
        # are in the maintainers' private rekodr-dev repo, REKODR_DEV_DIR or rekodr-dev next to the main checkout.
        # With it, this git worktree (only this one: its own config, not the shared one) is also pointed at its hooks,
        # so commits and pushes are checked the same way. Without it, it is skipped. (REKODR_DEV=1 is something else:
        # the app's development log.)
        $dev = $env:REKODR_DEV_DIR
        $common = git rev-parse --path-format=absolute --git-common-dir 2>$null
        $inGit = -not $LASTEXITCODE
        if (-not $dev -and $inGit) { $dev = Join-Path $common '..\..\rekodr-dev' }
        if ($dev -and (Test-Path "$dev\tools\check-names.ps1")) {
            $dev = (Resolve-Path $dev).Path
            if ($inGit) {
                Run git config extensions.worktreeConfig true
                Run git config --worktree core.hooksPath (($dev -replace '\\', '/') + '/tools/hooks')
            }
            # stdin closed: run from a shell that isn't a console, it would otherwise wait on this one's
            $null | pwsh -NoProfile -ExecutionPolicy Bypass -File "$dev\tools\check-names.ps1"
            if ($LASTEXITCODE) { exit $LASTEXITCODE }
        } else {
            Write-Host 'names check skipped: no rekodr-dev checkout'
        }

        Run rc /nologo /fo build\rekodr.res rekodr.rc
        Run cl @flags rekodr.cpp $vendor build\rekodr.res /Fobuild\ /Fdbuild\ /Febuild\rekodr.exe /link `
            /SUBSYSTEM:WINDOWS /MANIFEST:NO /INCREMENTAL:NO '/PDBALTPATH:%_PDB%' @libs
    }
    CopyNewer (Get-ChildItem "$ffmpeg\bin\*.dll").FullName build
    CopyNewer "$deepfilter\bin\rekodr_df.dll" build
    if ($Kind -eq 'release') {
        RunScript pack.ps1
        RunScript release.ps1
    }
} finally {
    Pop-Location
    foreach ($k in @([Environment]::GetEnvironmentVariables().Keys)) {
        [Environment]::SetEnvironmentVariable($k, $envBefore[$k])
    }
}
