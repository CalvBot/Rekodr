@echo off
rem Builds app\build\tests.exe from tests.cpp (the whole program plus its tests) and runs it.
setlocal
cd /d "%~dp0"
call "%~dp0env.bat" || exit /b 1
if not exist build\tests mkdir build\tests

set FLAGS=%FLAGS% /FC /Od /MT
call "%~dp0vendor.bat" build\tests\vendor.obj || exit /b 1
rem Tests never call the service, so they sign with a made-up key.
set FLAGS=%FLAGS% /DREKODR_SERVICE_KEY=\"test-key\"

rem With the app's resources: the tests read the clip pages' Worker from them
rc /nologo /fo build\tests\rekodr.res rekodr.rc || exit /b 1
cl %FLAGS% tests.cpp build\tests\vendor.obj build\tests\rekodr.res /Fobuild\tests\ /Fdbuild\tests\ /Febuild\tests.exe /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO %LIBS% || exit /b 1
xcopy /d /y /q "%REKODR_FFMPEG%\bin\*.dll" build\ >nul || exit /b 1
xcopy /d /y /q "%REKODR_DEEPFILTER%\bin\rekodr_df.dll" build\ >nul || exit /b 1
build\tests.exe || exit /b 1
rem The clip pages' Worker, when Node.js is here; with REKODR_NO_SKIP (the release build) it has to be
where node >nul 2>nul && goto have_node
echo clip pages' Worker checks: no Node.js, skipped
if defined REKODR_NO_SKIP exit /b 1
exit /b 0
:have_node
node clips\test.mjs
