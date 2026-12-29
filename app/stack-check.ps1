# Warns about each function in build\tests.exe (the tests and the app's code) whose stack frame is over 512 KB. The main thread's stack is 1 MB, so
# a test that big, with what it calls, can run out of it, and a stack overflow ends the whole run with no totals.
# Big locals in the tests are static, zeroed with tzero (an `x = {}` puts another x on the stack). The frame is the
# size a function hands __chkstk, read from dumpbin's disassembly (Visual Studio's, found as build.ps1 finds it).
#requires -Version 7.3
param([string]$Exe = "$PSScriptRoot\build\tests.exe", [int]$Max = 512KB)
$dumpbin = (Get-Command dumpbin -ErrorAction SilentlyContinue).Source
if (-not $dumpbin) { # Visual Studio's, as build.ps1 finds it
    $pf86 = [Environment]::GetEnvironmentVariable('ProgramFiles(x86)')
    if (-not $pf86) { $pf86 = "$env:SystemDrive\Program Files (x86)" }
    $vswhere = "$pf86\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = if (Test-Path $vswhere) {
        & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    }
    if ($vs) {
        $dumpbin = Get-ChildItem "$vs\VC\Tools\MSVC\*\bin\Hostx64\x64\dumpbin.exe" -ErrorAction SilentlyContinue |
            Sort-Object FullName | Select-Object -Last 1 -ExpandProperty FullName
    }
}
if (-not $dumpbin) {
    Write-Host "stack check: no dumpbin, skipped"
    exit 0
}
$fn = ''
$size = 0
$over = 0
foreach ($line in (& $dumpbin /nologo /disasm:nobytes $Exe)) {
    if ($line -match '^\S.*:\s*$') {
        $fn = $line.Trim().TrimEnd(':')
        $size = 0
    } elseif ($line -match '\bmov\s+eax,([0-9A-F]+)h') {
        $size = [Convert]::ToInt64($Matches[1], 16)
    } elseif ($line -match '\bcall\s+__chkstk') {
        if ($size -gt $Max -and $size -lt 64MB) { # the C runtime's own probes pass bigger numbers, not frames
            Write-Host "WARNING: $fn has a stack frame of $size bytes, over $($Max / 1KB) KB: make its big locals static"
            $over++
        }
    } elseif ($line -match '^\s+[0-9A-F]+:') {
        $size = 0 # only the mov right before the call counts
    }
}
if (-not $over) { Write-Host "stack check: no function's frame is over $($Max / 1KB) KB" }
exit 0
