# Builds app\build\tests.exe (build.ps1 tests), warns about stack frames over 512 KB in it (stack-check.ps1), and
# runs it, then the clip pages' Worker checks and the
# Stream Deck key's when Node.js is here; with REKODR_NO_SKIP (the release build) Node.js has to be.
#requires -Version 7.3
$ErrorActionPreference = 'Stop'
& "$PSScriptRoot\build.ps1" tests
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& "$PSScriptRoot\stack-check.ps1"
Push-Location $PSScriptRoot
try {
    & build\tests.exe
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
    if (-not (Get-Command node -ErrorAction SilentlyContinue)) {
        Write-Host "clip pages' Worker and Stream Deck key checks: no Node.js, skipped"
        if ($env:REKODR_NO_SKIP) { exit 1 }
        exit 0
    }
    node clips\test.mjs
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
    node ..\streamdeck\test.mjs
    exit $LASTEXITCODE
} finally {
    Pop-Location
}
