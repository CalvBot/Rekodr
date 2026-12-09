rem What build.bat and test.bat share, called from app\ inside their setlocal: Visual Studio's compiler, the flags
rem and libraries both use (FLAGS, LIBS) and FFmpeg (REKODR_FFMPEG, its headers, import libraries and tag).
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

set FLAGS=/nologo /std:c++20 /utf-8 /W4 /wd4100 /wd4505 /GR- /EHs-c- /D_HAS_EXCEPTIONS=0 /Zi /FS
set LIBS=user32.lib gdi32.lib shell32.lib ole32.lib advapi32.lib d3d11.lib dxgi.lib dwmapi.lib dbghelp.lib imm32.lib mmdevapi.lib mfplat.lib mfuuid.lib windowscodecs.lib oleaut32.lib winhttp.lib bcrypt.lib shcore.lib

rem FFmpeg's headers, import libraries and DLLs: the pinned bundle unpacked in deps\ffmpeg by ffmpeg-fetch.ps1, or
rem the unpacked bundle REKODR_FFMPEG names. The DLLs go next to the exe.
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
exit /b 0
