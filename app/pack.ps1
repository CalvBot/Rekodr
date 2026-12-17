# Writes the setup, dist\rekodr-setup.exe: the built rekodr.exe with its payload appended: FFmpeg's DLLs, with its
# licences and source pointer in ffmpeg\, rekodr_df.dll (DeepFilterNet) with its licences in deepfilter\, and the
# Stream Deck plugin (streamdeck\dev.calvbot.rekodr.sdPlugin). The
# format is in install.cpp ("The setup's payload"); each file is compressed with LZMS through Windows' Compression
# API, as rekodr.exe unpacks it.
# A release signs the setup after this (release.yml), then release.ps1 signs it for the update check.
param([string]$Build = "$PSScriptRoot\build", [string]$Ffmpeg = $env:REKODR_FFMPEG,
      [string]$DeepFilter = $env:REKODR_DEEPFILTER, [string]$Out = "$PSScriptRoot\..\dist\rekodr-setup.exe")
$ErrorActionPreference = "Stop"
if (-not $Ffmpeg) { $Ffmpeg = "$PSScriptRoot\deps\ffmpeg" }
if (-not $DeepFilter) { $DeepFilter = "$PSScriptRoot\deps\deepfilter" }

Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
public static class SetupLzms {
    [DllImport("cabinet.dll", SetLastError = true)] static extern bool CreateCompressor(uint alg, IntPtr routines, out IntPtr h);
    [DllImport("cabinet.dll", SetLastError = true)] static extern bool Compress(IntPtr h, byte[] data, UIntPtr n, byte[] outBuf, UIntPtr outN, out UIntPtr size);
    [DllImport("cabinet.dll")] static extern bool CloseCompressor(IntPtr h);
    // The data compressed, or null when that doesn't make it smaller.
    public static byte[] Pack(byte[] data) {
        IntPtr h;
        if (!CreateCompressor(5 /* COMPRESS_ALGORITHM_LZMS */, IntPtr.Zero, out h)) throw new Exception("no LZMS compressor: " + Marshal.GetLastWin32Error());
        try {
            byte[] o = new byte[data.Length + 65536];
            UIntPtr size;
            if (!Compress(h, data, (UIntPtr)data.Length, o, (UIntPtr)o.Length, out size)) return null;
            if ((long)size >= data.Length) return null;
            Array.Resize(ref o, (int)size);
            return o;
        } finally { CloseCompressor(h); }
    }
}
'@

$exe = Join-Path $Build "rekodr.exe"
$dlls = @(Get-ChildItem (Join-Path $Ffmpeg "bin") -Filter *.dll)
if (-not $dlls) { throw "no FFmpeg DLLs in $Ffmpeg\bin" }
$plugin = Resolve-Path "$PSScriptRoot\..\streamdeck\dev.calvbot.rekodr.sdPlugin"
$files = @($dlls | ForEach-Object { @{ Name = $_.Name; Path = $_.FullName } })
$files += @(Get-ChildItem $plugin -Recurse -File | ForEach-Object {
    @{ Name = "streamdeck\dev.calvbot.rekodr.sdPlugin\" + $_.FullName.Substring($plugin.Path.Length + 1); Path = $_.FullName } })
# FFmpeg's licence texts and BUILD.txt go in ffmpeg\ beside its DLLs, with SOURCE.txt: where the source of FFmpeg
# and of every library built into it is (the bundle's GitHub release)
$licenses = @(Get-ChildItem (Join-Path $Ffmpeg "licenses") -Filter *.txt -ErrorAction SilentlyContinue)
if (-not $licenses) { throw "no FFmpeg licences in $Ffmpeg\licenses" }
$files += @($licenses | ForEach-Object { @{ Name = "ffmpeg\licenses\" + $_.Name; Path = $_.FullName } })
$files += @{ Name = "ffmpeg\BUILD.txt"; Path = Join-Path $Ffmpeg "BUILD.txt" }
$tag = ((Get-Content (Join-Path $Ffmpeg "BUILD.txt") -TotalCount 1) -split ':')[0]
$release = "https://github.com/CalvBot/rekodr-deps/releases"
$files += @{ Name = "ffmpeg\SOURCE.txt"; Data = [Text.Encoding]::ASCII.GetBytes((@(
    "Rekodr uses FFmpeg ($tag), licensed under the GPL; the licences of FFmpeg and of every library built into it"
    "are in licenses\. Their complete source code:"
    "$release/download/$tag/$tag-sources.zip"
    "The release it comes from, with the FFmpeg bundle itself: $release/tag/$tag"
) -join "`r`n") + "`r`n") }

# DeepFilterNet's DLL beside FFmpeg's; the licences of it and of every crate built in, with their list, in deepfilter\
$files += @{ Name = "rekodr_df.dll"; Path = Join-Path $DeepFilter "bin\rekodr_df.dll" }
$files += @(Get-ChildItem (Join-Path $DeepFilter "licences") -File | ForEach-Object {
    @{ Name = "deepfilter\licences\" + $_.Name; Path = $_.FullName } })
$files += @{ Name = "deepfilter\crates.txt"; Path = Join-Path $DeepFilter "crates.txt" }
$files += @{ Name = "deepfilter\BUILD.txt"; Path = Join-Path $DeepFilter "BUILD.txt" }

New-Item -ItemType Directory -Force (Split-Path $Out) | Out-Null
$tmp = "$Out.part"
$s = [IO.File]::Create($tmp)
try {
    $w = New-Object IO.BinaryWriter $s
    $image = [IO.File]::ReadAllBytes($exe)
    $w.Write($image)
    $start = [long]$s.Position
    foreach ($f in $files) {
        $data = $f.Data
        if ($null -eq $data) { $data = [IO.File]::ReadAllBytes($f.Path) }
        $packed = [SetupLzms]::Pack($data)
        if (-not $packed) { $packed = $data }
        $name = [Text.Encoding]::UTF8.GetBytes($f.Name)
        $w.Write([uint32]$name.Length); $w.Write($name)
        $w.Write([long]$data.Length); $w.Write([long]$packed.Length); $w.Write($packed)
    }
    $bytes = [long]$s.Position - $start
    while (($s.Position + 24) % 8) { $w.Write([byte]0) }
    $w.Write($start); $w.Write($bytes); $w.Write([Text.Encoding]::ASCII.GetBytes("RKSETUP1"))
    $w.Flush()
} finally { $s.Dispose() }
Move-Item -Force $tmp $Out
Write-Host "$Out ($((Get-Item $Out).Length) bytes): rekodr.exe and $($files.Count) files"
