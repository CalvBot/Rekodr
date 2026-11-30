# Writes dist\rekodr-<version>.msix, the Store package: the built exe, the pinned ffmpeg build (the one ffget.cpp
# fetches, checked against its sha256) in ffmpeg\, the logos drawn from assets\icons\rekodr.png, and
# store\AppxManifest.xml with its $...$ values filled. -Name, -Publisher and -PublisherName are the package
# identity Partner Center gives. The Store signs the package; -Cert signs it with a .pfx for sideloading in a test VM.
param([Parameter(Mandatory)] [string]$Name, [Parameter(Mandatory)] [string]$Publisher,
      [Parameter(Mandatory)] [string]$PublisherName, [string]$Build = "$PSScriptRoot\build",
      [string]$Dist = "$PSScriptRoot\..\dist", [string]$Cert = "", [string]$CertPassword = "")
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

$version = [regex]::Match((Get-Content "$PSScriptRoot\version.h" -Raw), 'REKODR_VERSION "([^"]+)"').Groups[1].Value
if (-not $version) { throw "version.h has no REKODR_VERSION" }
$ffget = Get-Content "$PSScriptRoot\ffget.cpp" -Raw
$ffpath = [regex]::Match($ffget, 'FFGET_PATH\[\] =\s*L"([^"]+)"').Groups[1].Value
$ffsha = [regex]::Match($ffget, 'FFGET_SHA256\[\] = "([0-9a-f]{64})"').Groups[1].Value
if (-not $ffpath -or -not $ffsha) { throw "ffget.cpp has no FFGET_PATH or FFGET_SHA256" }

$sdk = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\10.*\x64\makeappx.exe" |
       Sort-Object { [version]$_.Directory.Parent.Name } | Select-Object -Last 1
if (-not $sdk) { throw "no makeappx.exe in the Windows SDK" }

$work = Join-Path ([IO.Path]::GetTempPath()) "rekodr-msix-$PID"
$layout = Join-Path $work "layout"
try {
    New-Item -ItemType Directory -Force "$layout\images", "$layout\ffmpeg" | Out-Null
    Copy-Item "$Build\rekodr.exe" $layout

    $zip = Join-Path $work "ffmpeg.zip"
    Invoke-WebRequest "https://github.com$ffpath" -OutFile $zip
    $got = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
    if ($got -ne $ffsha) { throw "ffmpeg download: sha256 $got, ffget.cpp pins $ffsha" }
    Expand-Archive $zip "$layout\ffmpeg"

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

    $esc = { param($s) [Security.SecurityElement]::Escape($s) }
    $manifest = (Get-Content "$PSScriptRoot\store\AppxManifest.xml" -Raw).
        Replace('$NAME$', (& $esc $Name)).Replace('$PUBLISHER_NAME$', (& $esc $PublisherName)).
        Replace('$PUBLISHER$', (& $esc $Publisher)).Replace('$VERSION$', "$version.0")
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
