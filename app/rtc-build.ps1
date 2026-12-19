# Builds libdatachannel (WebRTC data channels, for Share raw file) and the Mbed TLS it uses into app\deps\rtc:
# include\ and lib\, static, for the /MT runtime. Each source is the tag pinned below, checked against its commit.
# libdatachannel is built for data channels only (NO_MEDIA, NO_WEBSOCKET) and Mbed TLS with DTLS-SRTP on, which
# libdatachannel's DTLS needs. libdatachannel's C API is given two fields, rtcConfiguration's certificatePem and
# keyPem, so a connection can use a certificate Rekodr made (its C++ API takes them already). Sources and build
# files are kept in %LOCALAPPDATA%\rekodr-build\rtc. Source paths the libraries log (__FILE__) are cut to below that
# folder (/d1trimfile), so no build machine's user folder ends up in rekodr.exe. Nothing is built while deps\rtc
# already holds this pair, built this way.
# A new version or change here goes into licences\SOURCE.txt, and the new version's licence texts beside it.
# Needs git and CMake with Visual Studio.
$ErrorActionPreference = 'Stop'
$Sources = @(
    @{ Name = 'libdatachannel'; Url = 'https://github.com/paullouisageneau/libdatachannel.git'; Tag = 'v0.24.9';
       Commit = 'bdd115e4f8f303591cb8d1932efed4375036a112' },
    @{ Name = 'mbedtls'; Url = 'https://github.com/Mbed-TLS/mbedtls.git'; Tag = 'v3.6.8';
       Commit = '82e69999f91126589a28b70dd75b69fbcabe2711' }
)
$want = (($Sources | ForEach-Object { "$($_.Name) $($_.Commit)" }) + 'certificate pem' + 'trimmed paths') -join "`n"

$dest = Join-Path $PSScriptRoot 'deps\rtc'
$stamp = Join-Path $dest 'built.txt'
if ((Test-Path $stamp) -and (Get-Content $stamp -Raw).Trim() -eq $want) { exit 0 }

$work = Join-Path $env:LOCALAPPDATA 'rekodr-build\rtc'
New-Item -ItemType Directory -Force $work | Out-Null
foreach ($s in $Sources) {
    $dir = Join-Path $work $s.Name
    if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
    Write-Host "rtc: fetching $($s.Name) $($s.Tag)"
    git clone -q --depth 1 --branch $s.Tag --recurse-submodules --shallow-submodules $s.Url $dir
    if ($LASTEXITCODE) { throw "rtc: couldn't fetch $($s.Name)" }
    $got = (git -C $dir rev-parse HEAD).Trim()
    if ($got -ne $s.Commit) { throw "rtc: $($s.Name) $($s.Tag) is $got, not $($s.Commit)" }
}

$config = Join-Path $work 'mbedtls\include\mbedtls\mbedtls_config.h'
$text = Get-Content $config -Raw
if (-not $text.Contains('//#define MBEDTLS_SSL_DTLS_SRTP')) { throw "rtc: no DTLS-SRTP switch in $config" }
$text = $text.Replace('//#define MBEDTLS_SSL_DTLS_SRTP', '#define MBEDTLS_SSL_DTLS_SRTP')
Set-Content -NoNewline -Path $config -Value $text

# The certificate and key as PEM text in the C API: Configuration takes either a file or the PEM itself
function Edit-Source($file, $from, $to) {
    $text = (Get-Content $file -Raw).Replace("`r`n", "`n")
    if (-not $text.Contains($from)) { throw "rtc: $file isn't as expected" }
    Set-Content -NoNewline -Path $file -Value $text.Replace($from, $to)
}
Edit-Source (Join-Path $work 'libdatachannel\include\rtc\rtc.h') `
    "`tint maxMessageSize;      // <= 0 means default`n} rtcConfiguration;" `
    ("`tint maxMessageSize;      // <= 0 means default`n`tconst char *certificatePem; // NULL for a generated one`n" +
     "`tconst char *keyPem;`n} rtcConfiguration;")
Edit-Source (Join-Path $work 'libdatachannel\src\capi.cpp') `
    "`t`t`tc.maxMessageSize = size_t(config->maxMessageSize);`n`n`t`treturn emplacePeerConnection(" `
    ("`t`t`tc.maxMessageSize = size_t(config->maxMessageSize);`n`n" +
     "`t`tif (config->certificatePem && config->keyPem) {`n" +
     "`t`t`tc.certificatePemFile = string(config->certificatePem);`n`t`t`tc.keyPemFile = string(config->keyPem);`n" +
     "`t`t}`n`n`t`treturn emplacePeerConnection(")

$out = Join-Path $work 'out'
if (Test-Path $out) { Remove-Item -Recurse -Force $out }
$trim = "/d1trimfile:$work"
$common = @('-A', 'x64', '-DCMAKE_POLICY_DEFAULT_CMP0091=NEW', '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded',
            "-DCMAKE_INSTALL_PREFIX=$out", "-DCMAKE_C_FLAGS_INIT=$trim", "-DCMAKE_CXX_FLAGS_INIT=$trim")
function Build-One($name, $flags) {
    $b = Join-Path $work "build-$name"
    if (Test-Path $b) { Remove-Item -Recurse -Force $b }
    Write-Host "rtc: building $name"
    cmake -S (Join-Path $work $name) -B $b @common @flags | Out-Null
    if ($LASTEXITCODE) { throw "rtc: couldn't set up $name" }
    cmake --build $b --config Release --target install -- -m | Out-Null
    if ($LASTEXITCODE) { throw "rtc: couldn't build $name (see $b)" }
}
Build-One 'mbedtls' @('-DENABLE_TESTING=OFF', '-DENABLE_PROGRAMS=OFF', '-DUSE_SHARED_MBEDTLS_LIBRARY=OFF')
Build-One 'libdatachannel' @('-DBUILD_SHARED_LIBS=OFF', '-DUSE_MBEDTLS=ON', '-DNO_WEBSOCKET=ON', '-DNO_MEDIA=ON',
                             '-DNO_EXAMPLES=ON', '-DNO_TESTS=ON', "-DCMAKE_PREFIX_PATH=$out")

if (Test-Path $dest) { Remove-Item -Recurse -Force $dest }
New-Item -ItemType Directory -Force (Join-Path $dest 'lib') | Out-Null
Copy-Item -Recurse (Join-Path $out 'include') $dest
Get-ChildItem (Join-Path $out 'lib') -Filter *.lib | Copy-Item -Destination (Join-Path $dest 'lib')
Set-Content -Encoding ascii -NoNewline -Path $stamp -Value $want
Write-Host "rtc: libdatachannel $($Sources[0].Tag) and Mbed TLS $($Sources[1].Tag) in deps\rtc"
