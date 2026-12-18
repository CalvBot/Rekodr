@echo off
rem Builds app\build\rekodr.exe from the single translation unit rekodr.cpp and vendor.obj (vendor.bat). `build debug`
rem for a debug build, `build release` for an optimised build plus the setup, dist\rekodr-setup.exe (pack.ps1), and
rem its update signature (release.ps1).
setlocal
cd /d "%~dp0"
call "%~dp0env.bat" || exit /b 1
rem /pathmap writes source paths as .\... and /PDBALTPATH names the .pdb without its folder, so the exe holds no
rem path from this PC. /pathmap needs /experimental:deterministic, which warns (5048) on __DATE__ and __TIME__.
set FLAGS=%FLAGS% /wd5048 /experimental:deterministic /pathmap:"%CD%"=.
if "%1"=="debug" (set FLAGS=%FLAGS% /Od /MTd /DDEBUG) else (set FLAGS=%FLAGS% /O2 /MT)
if "%1"=="debug" (set VENDOR=build\vendor-debug.obj) else (set VENDOR=build\vendor.obj)
call "%~dp0vendor.bat" %VENDOR% || exit /b 1
rem The service's signing key: REKODR_SERVICE_KEY, or the file ~\.secrets\rekodr-service-key. It is never in the repo.
if "%REKODR_SERVICE_KEY%"=="" if exist "%USERPROFILE%\.secrets\rekodr-service-key" set /p REKODR_SERVICE_KEY=<"%USERPROFILE%\.secrets\rekodr-service-key"
if "%REKODR_SERVICE_KEY%"=="" (echo error: no service key: set REKODR_SERVICE_KEY or write ~\.secrets\rekodr-service-key& exit /b 1)
set FLAGS=%FLAGS% /DREKODR_SERVICE_KEY=\"%REKODR_SERVICE_KEY%\"
rem release.yml sets REKODR_RELEASE=1: only that build updates itself. Every other build is a dev build.
if "%REKODR_RELEASE%"=="1" set FLAGS=%FLAGS% /DREKODR_RELEASE
rem REKODR_SCRUB_BENCH=1: the scrub benchmark's build, with the Timeline's scrub source switch (app.h).
if "%REKODR_SCRUB_BENCH%"=="1" set FLAGS=%FLAGS% /DREKODR_SCRUB_BENCH
rem The short commit, which a dev build's window title names (ui_window_title); empty when git can't say.
set COMMIT=
for /f %%c in ('git rev-parse --short HEAD 2^>nul') do set COMMIT=%%c
set FLAGS=%FLAGS% /DREKODR_COMMIT=\"%COMMIT%\"
rem Delay-loaded, so the setup starts without them and the exe finds them in its version folder (install.cpp).
set LIBS=%LIBS% delayimp.lib /ignore:4199
for %%f in ("%REKODR_FFMPEG%\bin\*.dll") do call set "LIBS=%%LIBS%% /DELAYLOAD:%%~nxf"

rem ASCII only: no byte above 127 in the sources, and no non-ASCII text written as hex escapes in strings either
rem (a middle dot as C2 B7, say). Icon font glyphs (private use area, escapes starting EE or EF) are pictures, not
rem text, and are allowed.
powershell -NoProfile -Command "$bad = 0; Get-ChildItem *.cpp,*.h,*.rc,*.bat,tests\*.cpp,r2\*.cpp | ForEach-Object { $n = 0; foreach ($l in [IO.File]::ReadAllLines($_.FullName, [Text.Encoding]::GetEncoding(28591))) { $n++; if ($l -match '[^\x00-\x7F]' -or $l -match '\\x([cd][0-9a-f]|e[0-9a-d]|f[0-4])') { Write-Host ('{0}({1}): error: non-ASCII text: {2}' -f $_.Name, $n, $l.Trim()); $bad++ } } }; exit [int]($bad -gt 0)" || exit /b 1

rem No names of programs Rekodr's ideas came from, or of the tools that helped write it: the check and its list are in
rem the maintainers' private rekodr-dev repo, REKODR_DEV or rekodr-dev next to the main checkout. With it, this git
rem worktree (only this one: its own config, not the shared one) is also pointed at its hooks, so commits and pushes
rem are checked the same way. Without it, it is skipped.
set DEV=%REKODR_DEV%
if not defined DEV for /f "delims=" %%d in ('git rev-parse --path-format^=absolute --git-common-dir 2^>nul') do set "DEV=%%d\..\..\rekodr-dev"
if defined DEV for %%d in ("%DEV%") do set "DEV=%%~fd"
if defined DEV if exist "%DEV%\tools\check-names.ps1" goto names
echo names check skipped: no rekodr-dev checkout
goto names_done
:names
git rev-parse --git-dir >nul 2>&1 && git config extensions.worktreeConfig true
git rev-parse --git-dir >nul 2>&1 && git config --worktree core.hooksPath "%DEV:\=/%/tools/hooks"
pwsh -NoProfile -ExecutionPolicy Bypass -File "%DEV%\tools\check-names.ps1" <nul || exit /b 1
:names_done

rc /nologo /fo build\rekodr.res rekodr.rc || exit /b 1
cl %FLAGS% rekodr.cpp %VENDOR% build\rekodr.res /Fobuild\ /Fdbuild\ /Febuild\rekodr.exe /link /SUBSYSTEM:WINDOWS /MANIFEST:NO /INCREMENTAL:NO /PDBALTPATH:%%_PDB%% %LIBS% || exit /b 1
xcopy /d /y /q "%REKODR_FFMPEG%\bin\*.dll" build\ >nul || (echo error: couldn't copy the FFmpeg DLLs into build& exit /b 1)
xcopy /d /y /q "%REKODR_DEEPFILTER%\bin\rekodr_df.dll" build\ >nul || (echo error: no rekodr_df.dll in build& exit /b 1)
if "%1"=="release" pwsh -NoProfile -ExecutionPolicy Bypass -File pack.ps1 || exit /b 1
if "%1"=="release" pwsh -NoProfile -ExecutionPolicy Bypass -File release.ps1 || exit /b 1
