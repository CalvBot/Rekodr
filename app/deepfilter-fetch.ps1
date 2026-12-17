# Puts the DeepFilterNet bundle (deepfilter\build.ps1 in CalvBot/rekodr-deps) in app\deps\deepfilter: bin\rekodr_df.dll,
# licences\ and crates.txt. The zip is the one pinned below, checked against its sha256. It comes from
# REKODR_DEEPFILTER_ZIP if set, else from the download cache (%LOCALAPPDATA%\rekodr-build), else from its GitHub
# release into that cache. Nothing is fetched while deps\deepfilter already holds the pinned bundle.
$ErrorActionPreference = 'Stop'
$Tag = 'deepfilter-v0.5.6-r2'
$Sha256 = '1ecc2f36c7b88d5cda82f938425c871ab817e46c4de63233ced45f74fafd179c'

$dest = Join-Path $PSScriptRoot 'deps\deepfilter'
$stamp = Join-Path $dest 'bundle.sha256'
if ((Test-Path $stamp) -and (Get-Content $stamp -Raw).Trim() -eq $Sha256) { exit 0 }

$cache = Join-Path $env:LOCALAPPDATA 'rekodr-build'
$zip = $env:REKODR_DEEPFILTER_ZIP
if (-not $zip) {
    $zip = Join-Path $cache "$Tag.zip"
    if (-not (Test-Path $zip) -or (Get-FileHash -Algorithm SHA256 $zip).Hash -ne $Sha256) {
        New-Item -ItemType Directory -Force $cache | Out-Null
        $url = "https://github.com/CalvBot/rekodr-deps/releases/download/$Tag/$Tag.zip"
        Write-Host "deepfilter: downloading $url"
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
Write-Host "deepfilter: $Tag in deps\deepfilter"
