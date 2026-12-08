@echo off
rem Builds app\build\tests.exe from tests.cpp (the whole program plus its tests) and runs it.
setlocal
cd /d "%~dp0"
if not exist build mkdir build
if not exist build\tests mkdir build\tests

where cl >nul 2>nul
if not errorlevel 1 goto have_cl
set "PF86=%ProgramFiles(x86)%"
if "%PF86%"=="" set "PF86=%SystemDrive%\Program Files (x86)"
"%PF86%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath > build\vs.txt
set /p VS=<build\vs.txt
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
:have_cl

set FLAGS=/nologo /FC /std:c++20 /utf-8 /W4 /wd4100 /wd4505 /GR- /EHs-c- /D_HAS_EXCEPTIONS=0 /Zi /FS /Od /MT
rem Tests never call the service, so they sign with a made-up key.
set FLAGS=%FLAGS% /DREKODR_SERVICE_KEY=\"test-key\"
set LIBS=user32.lib gdi32.lib shell32.lib ole32.lib advapi32.lib d3d11.lib dxgi.lib dwmapi.lib dbghelp.lib imm32.lib mmdevapi.lib mfplat.lib mfuuid.lib windowscodecs.lib oleaut32.lib winhttp.lib bcrypt.lib shcore.lib
rem FFmpeg as in build.bat
if not "%REKODR_FFMPEG%"=="" goto have_ffmpeg
pwsh -NoProfile -ExecutionPolicy Bypass -File ffmpeg-fetch.ps1 || exit /b 1
set "REKODR_FFMPEG=%CD%\deps\ffmpeg"
:have_ffmpeg
set FLAGS=%FLAGS% /I"%REKODR_FFMPEG%\include"
rem The bundle's release tag (BUILD.txt's first word), for the About page's link to its source
for /f "usebackq tokens=1 delims=:" %%t in ("%REKODR_FFMPEG%\BUILD.txt") do if not defined FFMPEG_TAG set "FFMPEG_TAG=%%t"
set FLAGS=%FLAGS% /DFFMPEG_TAG=\"%FFMPEG_TAG%\"
set LIBS=%LIBS% /LIBPATH:"%REKODR_FFMPEG%\lib" avcodec.lib avformat.lib avfilter.lib avutil.lib swscale.lib swresample.lib avdevice.lib

rem With the app's resources: the tests read the clip pages' Worker from them
rc /nologo /fo build\tests\rekodr.res rekodr.rc || exit /b 1
cl %FLAGS% tests.cpp build\tests\rekodr.res /Fobuild\tests\ /Fdbuild\tests\ /Febuild\tests.exe /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO %LIBS% || exit /b 1
xcopy /d /y /q "%REKODR_FFMPEG%\bin\*.dll" build\ >nul || exit /b 1
build\tests.exe || exit /b 1
rem The clip pages' Worker, when Node.js is here
where node >nul 2>nul || exit /b 0
node clips\test.mjs
