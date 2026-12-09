@echo off
rem Compiles vendor.cpp (Dear ImGui, Zstandard's decoder) with FLAGS into the .obj %1, unless %1 is newer than every
rem vendor file and build script. Called from app\ by build.bat and test.bat, one .obj for each kind of build. Its
rem debug info goes inside the .obj (/Z7), so a kept .obj needs no compiler .pdb beside it.
setlocal
powershell -NoProfile -Command "$o = Get-Item '%~1' -ErrorAction SilentlyContinue; if (-not $o) { exit 1 }; $in = @(Get-ChildItem vendor -Recurse -File) + @(Get-Item vendor.cpp, vendor.bat, env.bat, build.bat, test.bat); exit [int](@($in | Where-Object { $_.LastWriteTimeUtc -gt $o.LastWriteTimeUtc }).Count -gt 0)" && exit /b 0
echo vendor.cpp: building %~1
cl %FLAGS:/Zi=/Z7% /c vendor.cpp /Fo"%~1" || exit /b 1
