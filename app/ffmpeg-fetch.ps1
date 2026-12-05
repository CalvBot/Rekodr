# Puts the FFmpeg bundle (ffmpeg\build.ps1) in app\deps\ffmpeg: include\, lib\ and bin\. The zip is the one pinned
# below, checked against its sha256. It comes from REKODR_FFMPEG_ZIP if set, else from the download cache
# (%LOCALAPPDATA%\rekodr-build), else from its GitHub release into that cache. Nothing is fetched while deps\ffmpeg
# already holds the pinned bundle.
$ErrorActionPreference = 'Stop'
$Tag = 'ffmpeg-n9.1-r1'
$Sha256 = '293438e11914b478973c26c1dded730a6902116dbd8e4a73d29cd54a1b907a1b'

$dest = Join-Path $PSScriptRoot 'deps\ffmpeg'
$stamp = Join-Path $dest 'bundle.sha256'
if ((Test-Path $stamp) -and (Get-Content $stamp -Raw).Trim() -eq $Sha256) { exit 0 }

$cache = Join-Path $env:LOCALAPPDATA 'rekodr-build'
$zip = $env:REKODR_FFMPEG_ZIP
if (-not $zip) {
    $zip = Join-Path $cache "$Tag.zip"
    if (-not (Test-Path $zip) -or (Get-FileHash -Algorithm SHA256 $zip).Hash -ne $Sha256) {
        New-Item -ItemType Directory -Force $cache | Out-Null
        $url = "https://github.com/CalvBot/Rekodr/releases/download/$Tag/$Tag.zip"
        Write-Host "ffmpeg: downloading $url"
        $ProgressPreference = 'SilentlyContinue'
        Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile "$zip.part"
        Move-Item -Force "$zip.part" $zip
    }
}
$got = (Get-FileHash -Algorithm SHA256 $zip).Hash
if ($got -ne $Sha256) { Write-Host "error: $zip is not $Tag (sha256 $got)"; exit 1 }

if (Test-Path $dest) { Remove-Item -Recurse -Force $dest }
Expand-Archive -Path $zip -DestinationPath $dest
Set-Content -Encoding ascii -NoNewline -Path $stamp -Value $Sha256
Write-Host "ffmpeg: $Tag in deps\ffmpeg"
