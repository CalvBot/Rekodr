# `build release` runs this after pack.ps1. It takes dist\rekodr-setup.exe (pack.ps1's setup, signed by then in a
# release: run, it installs, and an installed copy updates itself from it) and writes
# rekodr-<version>.pdb (for reading crash dumps from that version) and rekodr-sig.txt, the update signature for the
# release notes:
#   <!-- rekodr-sig <hex> -->
# Releases are GitHub Releases of CalvBot/Rekodr, tagged v<version>, with rekodr-setup.exe their one file; the .pdb
# stays here. release-notes.ps1 puts the signature on the last line of the release's notes, where the update check
# (update.cpp) finds it. It is an ECDSA P-256 signature with the release key (~\.secrets\rekodr-release-key.pem),
# r then s as 128 hex digits, over the SHA-256 of these lines, each ending in a LF:
#   version <version>
#   url <the release's rekodr-setup.exe, its browser_download_url; -Url for a local test>
#   size <bytes>
#   sha256 <hex>
# Needs PowerShell 7 (pwsh) for the key.
param([string]$Build = "$PSScriptRoot\build", [string]$Dist = "$PSScriptRoot\..\dist",
      [string]$Key = "$HOME\.secrets\rekodr-release-key.pem", [string]$Url = "")
$ErrorActionPreference = "Stop"

$releases = "https://github.com/CalvBot/Rekodr/releases"
$version = [regex]::Match((Get-Content "$PSScriptRoot\version.h" -Raw), 'REKODR_VERSION "([^"]+)"').Groups[1].Value
if (-not $version) { throw "version.h has no REKODR_VERSION" }
$exe = Join-Path $Dist "rekodr-setup.exe"
$built = (Get-Item $exe).VersionInfo.ProductVersion
if ($built -notlike "$version*") { throw "$exe says $built, version.h says $version" }
if (-not (Select-String -Path "$PSScriptRoot\whatsnew.txt" -Pattern "^# $([regex]::Escape($version))\s*$" -Quiet)) {
    throw "whatsnew.txt has no '# $version' notes"
}
# The update check takes no setup over 64 MB (update.cpp UPDATE_MAX_EXE), in 0.3.1 and every version since: a larger one
# would leave all of them without updates, and say nothing.
$max = 64MB
if ((Get-Item $exe).Length -gt $max) {
    throw "$exe is $((Get-Item $exe).Length) bytes; installed copies take no update over $max, so it can't be released"
}
if (-not (Test-Path $Key)) { throw "no release key at $Key" }
if (-not $Url) { $Url = "$releases/download/v$version/rekodr-setup.exe" }

Copy-Item "$Build\rekodr.pdb" (Join-Path $Dist "rekodr-$version.pdb")
$size = (Get-Item $exe).Length
$sha = (Get-FileHash $exe -Algorithm SHA256).Hash.ToLower()
# LF line ends: the signature covers these exact bytes
$text = "version $version`nurl $Url`nsize $size`nsha256 $sha`n"
$ecdsa = [System.Security.Cryptography.ECDsa]::Create()
$ecdsa.ImportFromPem((Get-Content $Key -Raw))
$sig = $ecdsa.SignData([Text.Encoding]::ASCII.GetBytes($text), [System.Security.Cryptography.HashAlgorithmName]::SHA256,
                       [System.Security.Cryptography.DSASignatureFormat]::IeeeP1363FixedFieldConcatenation)
$ecdsa.Dispose()
$hex = ($sig | ForEach-Object { $_.ToString("x2") }) -join ""
[IO.File]::WriteAllText((Join-Path $Dist "rekodr-sig.txt"), "<!-- rekodr-sig $hex -->`n")
Write-Host "$exe ($size bytes) and its signature in rekodr-sig.txt, for a release tagged v$version"
