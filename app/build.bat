@echo off
rem Builds app\build\rekodr.exe from the single translation unit rekodr.cpp. `build debug` for a debug build,
rem `build release` for an optimised build plus the setup, dist\rekodr-setup.exe (pack.ps1), and its update signature
rem (release.ps1).
setlocal
cd /d "%~dp0"
if not exist build mkdir build

rem Find Visual Studio's compiler unless it's already set up.
where cl >nul 2>nul
if not errorlevel 1 goto have_cl
rem Shells like Git Bash drop variables with brackets in their names, such as ProgramFiles(x86).
set "PF86=%ProgramFiles(x86)%"
if "%PF86%"=="" set "PF86=%SystemDrive%\Program Files (x86)"
"%PF86%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath > build\vs.txt
set /p VS=<build\vs.txt
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
:have_cl

rem /pathmap writes source paths as .\... and /PDBALTPATH names the .pdb without its folder, so the exe holds no
rem path from this PC. /pathmap needs /experimental:deterministic, which warns (5048) on __DATE__ and __TIME__.
set FLAGS=/nologo /std:c++20 /utf-8 /W4 /wd4100 /wd4505 /wd5048 /GR- /EHs-c- /D_HAS_EXCEPTIONS=0 /Zi /FS /experimental:deterministic /pathmap:"%CD%"=.
if "%1"=="debug" (set FLAGS=%FLAGS% /Od /MTd /DDEBUG) else (set FLAGS=%FLAGS% /O2 /MT)
rem The service's signing key: REKODR_SERVICE_KEY, or the file ~\.secrets\rekodr-service-key. It is never in the repo.
if "%REKODR_SERVICE_KEY%"=="" if exist "%USERPROFILE%\.secrets\rekodr-service-key" set /p REKODR_SERVICE_KEY=<"%USERPROFILE%\.secrets\rekodr-service-key"
if "%REKODR_SERVICE_KEY%"=="" (echo error: no service key: set REKODR_SERVICE_KEY or write ~\.secrets\rekodr-service-key& exit /b 1)
set FLAGS=%FLAGS% /DREKODR_SERVICE_KEY=\"%REKODR_SERVICE_KEY%\"
rem release.yml sets REKODR_RELEASE=1: only that build updates itself. Every other build is a dev build.
if "%REKODR_RELEASE%"=="1" set FLAGS=%FLAGS% /DREKODR_RELEASE
set LIBS=user32.lib gdi32.lib shell32.lib ole32.lib advapi32.lib d3d11.lib dxgi.lib dwmapi.lib dbghelp.lib imm32.lib mmdevapi.lib mfplat.lib mfuuid.lib windowscodecs.lib oleaut32.lib winhttp.lib bcrypt.lib shcore.lib
rem FFmpeg's headers, import libraries and DLLs: the pinned bundle unpacked in deps\ffmpeg by ffmpeg-fetch.ps1, or
rem the unpacked bundle REKODR_FFMPEG names. The DLLs go next to rekodr.exe.
if not "%REKODR_FFMPEG%"=="" goto have_ffmpeg
pwsh -NoProfile -ExecutionPolicy Bypass -File ffmpeg-fetch.ps1 || exit /b 1
set "REKODR_FFMPEG=%CD%\deps\ffmpeg"
:have_ffmpeg
if not exist "%REKODR_FFMPEG%\include\libavcodec\avcodec.h" (echo error: no FFmpeg bundle in %REKODR_FFMPEG%& exit /b 1)
set FLAGS=%FLAGS% /I"%REKODR_FFMPEG%\include"
rem The bundle's release tag (BUILD.txt's first word), for the About page's link to its source
for /f "usebackq tokens=1 delims=:" %%t in ("%REKODR_FFMPEG%\BUILD.txt") do if not defined FFMPEG_TAG set "FFMPEG_TAG=%%t"
set FLAGS=%FLAGS% /DFFMPEG_TAG=\"%FFMPEG_TAG%\"
set LIBS=%LIBS% /LIBPATH:"%REKODR_FFMPEG%\lib" avcodec.lib avformat.lib avfilter.lib avutil.lib swscale.lib swresample.lib avdevice.lib
rem Delay-loaded, so the setup starts without them and the exe finds them in its version folder (install.cpp).
set LIBS=%LIBS% delayimp.lib /ignore:4199
for %%f in ("%REKODR_FFMPEG%\bin\*.dll") do call set "LIBS=%%LIBS%% /DELAYLOAD:%%~nxf"

rem ASCII only: no byte above 127 in the sources, and no non-ASCII text written as hex escapes in strings either
rem (a middle dot as C2 B7, say). Icon font glyphs (private use area, escapes starting EE or EF) are pictures, not
rem text, and are allowed.
powershell -NoProfile -Command "$bad = 0; Get-ChildItem *.cpp,*.h,*.rc,*.bat | ForEach-Object { $n = 0; foreach ($l in [IO.File]::ReadAllLines($_.FullName, [Text.Encoding]::GetEncoding(28591))) { $n++; if ($l -match '[^\x00-\x7F]' -or $l -match '\\x([cd][0-9a-f]|e[0-9a-d]|f[0-4])') { Write-Host ('{0}({1}): error: non-ASCII text: {2}' -f $_.Name, $n, $l.Trim()); $bad++ } } }; exit [int]($bad -gt 0)" || exit /b 1

rc /nologo /fo build\rekodr.res rekodr.rc || exit /b 1
cl %FLAGS% rekodr.cpp build\rekodr.res /Fobuild\ /Fdbuild\ /Febuild\rekodr.exe /link /SUBSYSTEM:WINDOWS /MANIFEST:NO /INCREMENTAL:NO /PDBALTPATH:%%_PDB%% %LIBS% || exit /b 1
xcopy /d /y /q "%REKODR_FFMPEG%\bin\*.dll" build\ >nul || (echo error: couldn't copy the FFmpeg DLLs into build& exit /b 1)
if "%1"=="release" pwsh -NoProfile -ExecutionPolicy Bypass -File pack.ps1 || exit /b 1
if "%1"=="release" pwsh -NoProfile -ExecutionPolicy Bypass -File release.ps1 || exit /b 1
