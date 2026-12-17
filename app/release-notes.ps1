# The notes of a GitHub release: the version's section of whatsnew.txt, a blank line, testers.md (steps for testers,
# on GitHub only), a blank line, then the update signature (<!-- rekodr-sig <hex> -->, see release.ps1) as the last
# line, where the update check (update.cpp) reads it.
#   release-notes.ps1 -Version 0.3.0 -Out notes.md   from dist\rekodr-sig.txt (release.yml, after release.ps1)
#   release-notes.ps1 -Version 0.3.0 -Edit           rewrites the published release's notes from whatsnew.txt,
#                                                    keeping the signature its notes have (needs gh, signed in)
param([Parameter(Mandatory)][string]$Version, [string]$Out = "", [string]$Sig = "$PSScriptRoot\..\dist\rekodr-sig.txt",
      [switch]$Edit)
$ErrorActionPreference = "Stop"
if (-not $Edit -and -not $Out) { throw "give -Out, or -Edit" }

$lines = @(Get-Content "$PSScriptRoot\whatsnew.txt")
$start = [array]::IndexOf($lines, "# $Version")
if ($start -lt 0) { throw "whatsnew.txt has no '# $Version' notes" }
$end = $start + 1
while ($end -lt $lines.Count -and $lines[$end] -notmatch '^# ') { $end++ }
$notes = if ($end -gt $start + 1) { $lines[($start + 1)..($end - 1)] } else { @() }

$pattern = '<!-- rekodr-sig [0-9a-f]{128} -->'
if ($Edit) {
    $body = (gh release view "v$Version" --repo CalvBot/Rekodr --json body -q .body) -join "`n"
    if ($LASTEXITCODE) { throw "gh couldn't read release v$Version" }
    $comment = [regex]::Match($body, $pattern).Value
    if (-not $comment) { throw "release v$Version's notes have no rekodr-sig line" }
} else {
    $comment = [regex]::Match((Get-Content $Sig -Raw), $pattern).Value
    if (-not $comment) { throw "$Sig has no rekodr-sig line" }
}

$temp = -not $Out
if ($temp) { $Out = Join-Path ([IO.Path]::GetTempPath()) "rekodr-notes-$Version.md" }
$testers = @(Get-Content "$PSScriptRoot\testers.md")
[IO.File]::WriteAllText($Out, ((@($notes) + "" + $testers + "" + $comment) -join "`n") + "`n")
if ($Edit) {
    gh release edit "v$Version" --repo CalvBot/Rekodr --notes-file $Out
    if ($LASTEXITCODE) { throw "gh couldn't edit release v$Version" }
}
if ($temp) { Remove-Item $Out }
