# What quicklook.ps1 and live.ps1 share: a test copy's settings, and a copy of the newest minutes of the real buffer
# in its home. Dot-sourced: . "$PSScriptRoot\looklib.ps1"

# A file of the real buffer opened sharing read, write and delete, or $null when it's gone or being written
function Open-Shared($path) {
    try { [IO.File]::Open($path, 'Open', 'Read', [IO.FileShare]'ReadWrite, Delete') } catch { $null }
}
function Read-Shared($path) {
    $in = Open-Shared $path
    if (-not $in) { return @() }
    try { @((New-Object IO.StreamReader $in).ReadToEnd() -split "`r?`n" | Where-Object { $_ }) }
    finally { $in.Dispose() }
}
# Bytes copied, 0 when the file couldn't be opened
function Copy-Shared($from, $to) {
    $in = Open-Shared $from
    if (-not $in) { return [int64]0 }
    try {
        $out = [IO.File]::Create($to)
        try { $in.CopyTo($out); [int64]$out.Length } finally { $out.Dispose() }
    } finally { $in.Dispose() }
}

# A test copy's settings in <home>\config\settings.txt: no art service, no stats, no mic, no recording, and the
# buffer in $BufferDir (none: the copy's default, in its home). $Extra adds settings of its own.
function Set-LookSettings($TestHome, $BufferDir, $Extra = @{}) {
    $settings = Join-Path $TestHome "config\settings.txt"
    New-Item -ItemType Directory -Force (Split-Path $settings) | Out-Null
    $want = [ordered]@{ art_service = ""; send_stats = "false"; mic = "false"; mic_raw = "false"; test_record = "false" }
    foreach ($k in $Extra.Keys) { $want[$k] = $Extra[$k] }
    $lines = if (Test-Path $settings) { @(Get-Content $settings) } else { @() }
    $lines = @($lines | Where-Object { -not $want.Contains(($_ -split " = ", 2)[0]) -and $_ -notmatch "^buffer_dir = " })
    foreach ($k in $want.Keys) { $lines += "$k = $($want[$k])" }
    if ($BufferDir) { $lines += "buffer_dir = $BufferDir" }
    Set-Content $settings $lines
}

# Copies the newest $Minutes of the real buffer (G:\Videos\Rekodr\buffer) into <home>\Rekodr\buffer, where the copy
# records (a buffer is in its save folder, and a copy's is <home>\Rekodr), replacing what was there, and forgets the
# copy's sessions so they come back from the copied activity.tsv. The real buffer is only read: each file is opened sharing read, write and delete, so the recorder and its pruner never wait on it, and a
# file being written or pruned meanwhile is left out. From each video run (and the webcam's) its anchor.txt and the
# segments ending in the range with their list.csv lines; from each audio stream its meta.json, peaks.bin, the
# segments in the range with their lines and the waveform chunks reaching into it; from activity.tsv and focus.tsv
# the lines in the range and the one before it, from gaps.tsv the gaps ending in it. Returns the copy's folder.
function Copy-LookBuffer($TestHome, [int]$Minutes) {
    $realBuf = "G:\Videos\Rekodr\buffer"
    $lookBuf = Join-Path $TestHome "Rekodr\buffer"
    if (Test-Path $lookBuf) { Remove-Item -Recurse -Force $lookBuf }
    $from = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds() * 1000 - [int64]$Minutes * 60000000
    $got = @{ runs = 0; segs = 0; streams = 0; bytes = [int64]0 }
    New-Item -ItemType Directory -Force $lookBuf | Out-Null
    Remove-Item (Join-Path $TestHome "local\sessions.txt") -ErrorAction SilentlyContinue

    # The list.csv lines ("name,start,end", seconds from $zero us) ending at or after $from, with their files; the
    # number of segments copied
    function Copy-Listed($src, $dst, [int64]$zero) {
        $kept = @()
        foreach ($l in Read-Shared (Join-Path $src "list.csv")) {
            $f = $l -split ","
            $end = 0.0
            if ($f.Count -lt 3 -or -not [double]::TryParse($f[2], [Globalization.NumberStyles]::Float,
                    [Globalization.CultureInfo]::InvariantCulture, [ref]$end)) { continue }
            if ($zero + $end * 1e6 -lt $from) { continue }
            New-Item -ItemType Directory -Force $dst | Out-Null
            $b = Copy-Shared (Join-Path $src $f[0]) (Join-Path $dst $f[0])
            if ($b) { $kept += $l; $got.bytes += $b }
        }
        if ($kept) { [IO.File]::WriteAllLines((Join-Path $dst "list.csv"), [string[]]$kept) }
        $kept.Count
    }

    foreach ($kind in "video", "cam") {
        foreach ($run in Get-ChildItem -Directory (Join-Path $realBuf $kind) -ErrorAction SilentlyContinue) {
            $anchor = (Read-Shared (Join-Path $run.FullName "anchor.txt")) | Select-Object -First 1
            if (-not $anchor) { continue }
            $dst = Join-Path $lookBuf "$kind\$($run.Name)"
            $n = Copy-Listed $run.FullName $dst ([int64]($anchor.Trim() -split ' ')[0])
            if (-not $n) { continue }
            [IO.File]::WriteAllText((Join-Path $dst "anchor.txt"), $anchor)
            if ($kind -eq "video") { $got.runs++; $got.segs += $n }
        }
    }

    foreach ($st in Get-ChildItem -Directory (Join-Path $realBuf "audio") -ErrorAction SilentlyContinue) {
        $meta = (Read-Shared (Join-Path $st.FullName "meta.json")) -join "`n"
        if ($meta -notmatch '"start_us"\s*:\s*(\d+)') { continue }
        $zero = [int64]$Matches[1]
        $dst = Join-Path $lookBuf "audio\$($st.Name)"
        if (-not (Copy-Listed $st.FullName $dst $zero)) { continue }
        [IO.File]::WriteAllText((Join-Path $dst "meta.json"), $meta)
        $got.bytes += Copy-Shared (Join-Path $st.FullName "peaks.bin") (Join-Path $dst "peaks.bin")
        # w_NNNNN.wave holds the 10 minutes from start_us + N * 10 minutes
        foreach ($w in Get-ChildItem (Join-Path $st.FullName "w_*.wave") -ErrorAction SilentlyContinue) {
            if ($w.BaseName -notmatch '^w_(\d+)$') { continue }
            if ($zero + ([int64]$Matches[1] + 1) * 600000000 -lt $from) { continue }
            $got.bytes += Copy-Shared $w.FullName (Join-Path $dst $w.Name)
        }
        $got.streams++
    }

    # activity.tsv and focus.tsv ("us<TAB>exe"): the lines in range and the one before, which says what was on at
    # its start; gaps.tsv ("from<TAB>to<TAB>why"): the gaps ending in range
    foreach ($name in "activity.tsv", "focus.tsv", "gaps.tsv") {
        $lines = Read-Shared (Join-Path $realBuf $name)
        if (-not $lines) { continue }
        $col = if ($name -eq "gaps.tsv") { 1 } else { 0 }
        $keep = @()
        $before = $null
        foreach ($l in $lines) {
            $us = [int64]0
            if (-not [int64]::TryParse(($l -split "`t")[$col], [ref]$us)) { continue }
            if ($us -ge $from) { $keep += $l } elseif ($col -eq 0) { $before = $l }
        }
        if ($before) { $keep = @($before) + $keep }
        if ($keep) { [IO.File]::WriteAllLines((Join-Path $lookBuf $name), [string[]]$keep) }
    }
    Write-Host ("Buffer: the last {0} min, {1} video runs ({2} segments), {3} audio streams, {4:n0} MB" -f
        $Minutes, $got.runs, $got.segs, $got.streams, ($got.bytes / 1MB))
    $lookBuf
}

# Once a copy with a copied buffer has started: how many audio streams and sessions it has (it rebuilds its sessions
# from activity.tsv as it starts; waits up to 15 s for them)
function Show-LookCounts($TestHome) {
    $sessions = Join-Path $TestHome "local\sessions.txt"
    for ($i = 0; $i -lt 150 -and -not (Test-Path $sessions); $i++) { Start-Sleep -Milliseconds 100 }
    $count = @(Read-Shared $sessions | Where-Object { $_ -like "session`t*" }).Count
    $shown = @(Get-ChildItem -Directory (Join-Path $TestHome "buffer\audio") -ErrorAction SilentlyContinue).Count
    Write-Host "The copy has $shown audio streams and $count sessions"
}

# The "ready to test" sound, played when a window comes up with a new change. chord.wav: no event in the Windows
# sound scheme uses it. A hidden process plays it, so the caller doesn't wait and may exit straight away. With $Log,
# that process adds "chime played <time it started>" to the log once the sound has finished, or "chime failed".
function Invoke-ReadySound($Log) {
    $wav = Join-Path $env:WINDIR "Media\chord.wav"
    if (-not (Test-Path $wav)) { return }
    $play = "`$t = Get-Date -Format HH:mm:ss.fff; try { (New-Object Media.SoundPlayer '$wav').PlaySync(); " +
        "`$r = `"chime played `$t`" } catch { `$r = `"chime failed: `$_`" }"
    if ($Log) { $play += "; try { Add-Content '$Log' ((Get-Date -Format HH:mm:ss) + ' ' + `$r) } catch {}" }
    $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($play))
    Start-Process pwsh -WindowStyle Hidden -ArgumentList "-NoProfile", "-EncodedCommand", $encoded
}
