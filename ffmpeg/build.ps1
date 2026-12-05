# Builds Rekodr's FFmpeg bundle: <Tag>.zip with bin\ (the FFmpeg DLLs), include\, lib\ (import libraries),
# licenses\ (one text per library built in) and source\ (this script and its triplet), and <Tag>-sources.zip with
# the source archives every library was built from (the GPL source offer). FFmpeg and its libraries come from vcpkg
# at the commit below, built with MSVC on the static CRT; each library is linked into the FFmpeg DLLs, so bin\ holds
# only avcodec, avdevice, avfilter, avformat, avutil, swresample and swscale.
#   pwsh ffmpeg\build.ps1 -Tag ffmpeg-n9.1-r1 [-Work <folder>] [-Out <folder>]
# Needs Visual Studio 2022 with the C++ tools and git. -Work keeps vcpkg and its build trees (several GB).
param(
    [Parameter(Mandatory)] [string] $Tag,
    [string] $Work = (Join-Path $env:TEMP 'rekodr-ffmpeg'),
    [string] $Out = (Join-Path $PSScriptRoot '..\dist')
)
$ErrorActionPreference = 'Stop'

$VcpkgCommit = '917aa2532a5b0cbdd369000f884c62a74c41b683'
$Triplet = 'x64-windows-rekodr'
$Features = @(
    'core', 'avcodec', 'avdevice', 'avfilter', 'avformat', 'swresample', 'swscale', 'gpl',
    'x264', 'x265', 'vpx', 'svt-av1', 'dav1d', 'webp', 'freetype', 'drawtext', 'opus', 'mp3lame',
    'nvcodec', 'amf', 'qsv', 'zlib'
)
$Headers = 'libavcodec', 'libavdevice', 'libavfilter', 'libavformat', 'libavutil', 'libswresample', 'libswscale'

if ($Tag -notmatch '^ffmpeg-n[0-9.]+-r[0-9]+$') { throw "tag '$Tag' isn't like ffmpeg-n9.1-r1" }

# vcpkg at its pinned commit
$vcpkg = Join-Path $Work 'vcpkg'
if (-not (Test-Path (Join-Path $vcpkg '.git'))) {
    New-Item -ItemType Directory -Force $Work | Out-Null
    git clone --quiet https://github.com/microsoft/vcpkg.git $vcpkg
    if ($LASTEXITCODE) { throw 'git clone failed' }
}
git -C $vcpkg fetch --quiet origin $VcpkgCommit
git -C $vcpkg checkout --quiet --force $VcpkgCommit
if ($LASTEXITCODE) { throw "vcpkg commit $VcpkgCommit not found" }
$exe = Join-Path $vcpkg 'vcpkg.exe'
if (-not (Test-Path $exe)) {
    & (Join-Path $vcpkg 'bootstrap-vcpkg.bat') -disableMetrics
    if ($LASTEXITCODE) { throw 'vcpkg bootstrap failed' }
}

$installed = Join-Path $Work 'installed'
$downloads = Join-Path $Work 'downloads'
$spec = "ffmpeg[$($Features -join ',')]:$Triplet"
$triplets = Join-Path $PSScriptRoot 'triplets'
$buildtrees = Join-Path $Work 'buildtrees'
$packages = Join-Path $Work 'packages'
& $exe install $spec --classic --disable-metrics "--overlay-triplets=$triplets" "--x-install-root=$installed" `
    "--x-buildtrees-root=$buildtrees" "--x-packages-root=$packages" "--downloads-root=$downloads"
if ($LASTEXITCODE) { throw 'vcpkg install failed' }

# The bundle
$root = Join-Path $installed $Triplet
$stage = Join-Path $Work "stage\$Tag"
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
foreach ($d in 'bin', 'include', 'lib', 'licenses', 'source') { New-Item -ItemType Directory -Force (Join-Path $stage $d) | Out-Null }
Copy-Item (Join-Path $root 'bin\*.dll') (Join-Path $stage 'bin')
$extra = Get-ChildItem (Join-Path $stage 'bin') | Where-Object { $_.BaseName -notmatch '^(avcodec|avdevice|avfilter|avformat|avutil|swresample|swscale)-[0-9]+$' }
if ($extra) { throw "DLLs other than FFmpeg's: $($extra.Name -join ', ')" }
foreach ($h in $Headers) { Copy-Item -Recurse (Join-Path $root "include\$h") (Join-Path $stage 'include') }
foreach ($l in $Headers) {
    $name = $l -replace '^lib', ''
    Copy-Item (Join-Path $root "lib\$name.lib") (Join-Path $stage 'lib')
}
# The licence of every port built in, as <port>.txt
$ports = & $exe list --classic "--x-install-root=$installed" | ForEach-Object { ($_ -split '[:\s]')[0] } | Where-Object { $_ -and $_ -notmatch '\[|^vcpkg-|^pkgconf$|^ffmpeg-bin2c$' } | Sort-Object -Unique
foreach ($p in $ports) {
    $c = Join-Path $root "share\$p\copyright"
    if (Test-Path $c) { Copy-Item $c (Join-Path $stage "licenses\$p.txt") }
}
Copy-Item $PSCommandPath (Join-Path $stage 'source')
Copy-Item -Recurse (Join-Path $PSScriptRoot 'triplets') (Join-Path $stage 'source')
$version = (Get-Content (Join-Path $root 'share\ffmpeg\vcpkg.spdx.json') -Raw | ConvertFrom-Json).packages |
    Where-Object { $_.name -eq 'ffmpeg' } | Select-Object -First 1 -ExpandProperty versionInfo
@(
    "${Tag}: FFmpeg $version, GPL, shared, x64, static CRT"
    "vcpkg $VcpkgCommit, triplet $Triplet"
    "features: $($Features -join ' ')"
    "libraries built in: $($ports -join ' ')"
    "Source: $Tag-sources.zip in the same GitHub release, and https://ffmpeg.org/download.html"
) | Set-Content -Encoding ascii (Join-Path $stage 'BUILD.txt')

# The source archives of every library built in (no build tools)
$src = Join-Path $Work "stage\$Tag-sources"
if (Test-Path $src) { Remove-Item -Recurse -Force $src }
New-Item -ItemType Directory -Force $src | Out-Null
Get-ChildItem $downloads -File | Where-Object { $_.Name -notmatch '\.(exe|msi)$|^(msys2|nasm|cmake|ninja|perl|7z|pkgconf|python)' } |
    Copy-Item -Destination $src

New-Item -ItemType Directory -Force $Out | Out-Null
$zip = Join-Path $Out "$Tag.zip"
$srczip = Join-Path $Out "$Tag-sources.zip"
foreach ($z in $zip, $srczip) { if (Test-Path $z) { Remove-Item $z } }
Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zip -CompressionLevel Optimal
Compress-Archive -Path (Join-Path $src '*') -DestinationPath $srczip -CompressionLevel Optimal
foreach ($z in $zip, $srczip) {
    '{0}  {1}' -f (Get-FileHash -Algorithm SHA256 $z).Hash.ToLower(), (Split-Path -Leaf $z)
}
