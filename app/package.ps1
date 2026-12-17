# Writes dist\rekodr-<version>.msix, the Store package: the built exe, FFmpeg's DLLs, rekodr_df.dll with
# DeepFilterNet's licences (deepfilter\), the Stream Deck plugin, the logos
# drawn from assets\icons\rekodr.png, and store\AppxManifest.xml with its version filled. The Store signs the package; -Cert signs it with a .pfx for
# sideloading in a test VM, which needs the manifest's Publisher as its subject.
param([string]$Build = "$PSScriptRoot\build",
      [string]$Dist = "$PSScriptRoot\..\dist", [string]$Cert = "", [string]$CertPassword = "")
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

$version = [regex]::Match((Get-Content "$PSScriptRoot\version.h" -Raw), 'REKODR_VERSION "([^"]+)"').Groups[1].Value
if (-not $version) { throw "version.h has no REKODR_VERSION" }

$sdk = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\10.*\x64\makeappx.exe" |
       Sort-Object { [version]$_.Directory.Parent.Name } | Select-Object -Last 1
if (-not $sdk) { throw "no makeappx.exe in the Windows SDK" }

$work = Join-Path ([IO.Path]::GetTempPath()) "rekodr-msix-$PID"
$layout = Join-Path $work "layout"
try {
    New-Item -ItemType Directory -Force "$layout\images" | Out-Null
    Copy-Item "$Build\rekodr.exe" $layout
    # FFmpeg's DLLs and the Stream Deck plugin beside the exe, where a package's exe finds them
    $ffmpeg = if ($env:REKODR_FFMPEG) { $env:REKODR_FFMPEG } else { "$PSScriptRoot\deps\ffmpeg" }
    $dlls = @(Get-ChildItem "$ffmpeg\bin" -Filter *.dll)
    if (-not $dlls) { throw "no FFmpeg DLLs in $ffmpeg\bin" }
    $dlls | Copy-Item -Destination $layout
    $df = if ($env:REKODR_DEEPFILTER) { $env:REKODR_DEEPFILTER } else { "$PSScriptRoot\deps\deepfilter" }
    Copy-Item "$df\bin\rekodr_df.dll" $layout
    New-Item -ItemType Directory -Force "$layout\deepfilter" | Out-Null
    Copy-Item -Recurse "$df\licences", "$df\crates.txt", "$df\BUILD.txt" "$layout\deepfilter"
    New-Item -ItemType Directory -Force "$layout\streamdeck" | Out-Null
    Copy-Item -Recurse "$PSScriptRoot\..\streamdeck\dev.calvbot.rekodr.sdPlugin" "$layout\streamdeck"

    $src = [Drawing.Image]::FromFile("$PSScriptRoot\..\assets\icons\rekodr.png")
    try {
        foreach ($l in @(@("StoreLogo", 50), @("Square44x44Logo", 44), @("Square150x150Logo", 150))) {
            $bmp = New-Object Drawing.Bitmap $l[1], $l[1]
            $g = [Drawing.Graphics]::FromImage($bmp)
            $g.InterpolationMode = [Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
            $g.DrawImage($src, 0, 0, $l[1], $l[1])
            $g.Dispose()
            $bmp.Save("$layout\images\$($l[0]).png", [Drawing.Imaging.ImageFormat]::Png)
            $bmp.Dispose()
        }
    } finally { $src.Dispose() }

    $manifest = (Get-Content "$PSScriptRoot\store\AppxManifest.xml" -Raw).Replace('$VERSION$', "$version.0")
    [IO.File]::WriteAllText("$layout\AppxManifest.xml", $manifest)

    New-Item -ItemType Directory -Force $Dist | Out-Null
    $msix = Join-Path (Resolve-Path $Dist) "rekodr-$version.msix"
    & $sdk.FullName pack /o /d $layout /p $msix
    if ($LASTEXITCODE) { throw "makeappx failed" }
    if ($Cert) {
        & (Join-Path $sdk.DirectoryName "signtool.exe") sign /fd SHA256 /f $Cert /p $CertPassword $msix
        if ($LASTEXITCODE) { throw "signtool failed" }
    }
    $msix
} finally { Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue }
