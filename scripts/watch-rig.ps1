# Live run watch for a Pink run, in a window of its own (cluster E, round 3).
#
# Fork evidence: scripts/watch-rig.ps1 (read-only live watch: newest play
# log, Windows commit, game processes, nvidia-smi; alerts on low commit /
# OOM / log errors / stalls / GPU heat).
#
#   .\scripts\watch-rig.ps1
#   .\scripts\watch-rig.ps1 -ReportEvery 30
#   .\scripts\watch-rig.ps1 -MaxMinutes 29 -StateFile x.json
#
# Nothing it does touches the game: it reads files and counters, at
# below-normal priority, every 5 s. Thresholds are the fork's, which match
# Pink's run132 shape (free commit ~4.6 GB at t=120 s, so the 5 GB alert
# would have fired — correctly): commit free under 5 GB, memory-pressure and
# out-of-memory lines, errors in the log, 15 s under 10 fps (from PresentX
# counts), GPU 84 C, a 60 s log stall, or a 15 s not-responding window.
# Windows PowerShell 5.1 or PowerShell 7. ASCII only.
param([string]$StateFile = '', [int]$ReportEvery = 60, [int]$MaxMinutes = 0,
      [string]$RunsDir = '')
$ErrorActionPreference = 'SilentlyContinue'
try { (Get-Process -Id $PID).PriorityClass = 'BelowNormal' } catch { }
$runs = if ($RunsDir) { $RunsDir } elseif ($env:LEONIDA_RUNS) { $env:LEONIDA_RUNS } else { Join-Path $HOME 'leonida-runs' }
$inv = [Globalization.CultureInfo]::InvariantCulture
function Emit([string]$s) {
    $line = '{0:HH:mm:ss} {1}' -f (Get-Date), $s
    if ([Console]::IsOutputRedirected) { [Console]::Out.WriteLine($line); [Console]::Out.Flush() }
    elseif ($s -like 'ALERT*') { Write-Host $line -ForegroundColor Yellow }
    elseif ($s -like 'GAME ENDED*') { Write-Host $line -ForegroundColor Cyan }
    else { Write-Host $line }
}
$s = $null
if ($StateFile -and (Test-Path -LiteralPath $StateFile)) { try { $s = Get-Content -LiteralPath $StateFile -Raw | ConvertFrom-Json } catch { } }
$fresh = -not $s
if ($fresh) {
    $s = [pscustomobject]@{ Since = (Get-Date).AddMinutes(-2).ToString('o'); Log = ''; Offset = 0; Fps = @(); Stalls = 0; MinCommitMB = 999999
        PeakVramMB = 0; PeakGameMB = 0; MaxTempC = 0; Errors = 0; Oom = 0; Pressure = 0; GameSeen = $false; Suspended = $false; Logs = 0 }
}
$fps = New-Object System.Collections.Generic.List[double]; foreach ($v in @($s.Fps)) { if ($null -ne $v) { $fps.Add([double]$v) } }
$since = [datetime]::Parse($s.Since, $inv, [Globalization.DateTimeStyles]::RoundtripKind)
$lastAlert = @{}
function Alert([string]$kind, [string]$text, [int]$every = 120) {
    $now = Get-Date
    if (-not $lastAlert.ContainsKey($kind) -or ($now - $lastAlert[$kind]).TotalSeconds -ge $every) { $lastAlert[$kind] = $now; Emit "ALERT $text" }
}
$started = Get-Date
$lastReport = Get-Date
$lastLogWrite = Get-Date
$lastPresentCount = 0; $lastPresentAt = Get-Date
while ($true) {
    if ($MaxMinutes -gt 0 -and ((Get-Date) - $started).TotalMinutes -ge $MaxMinutes) { break }
    $game = Get-Process -Name gta6rt -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($game) { $s.GameSeen = $true }
    $mem = Get-CimInstance Win32_PerfFormattedData_PerfOS_Memory
    $freeCommitMB = [math]::Round(($mem.CommitLimit - $mem.CommittedBytes) / 1MB)
    if ($freeCommitMB -lt $s.MinCommitMB) { $s.MinCommitMB = $freeCommitMB }
    if ($freeCommitMB -lt 5000) { Alert 'commit' ("free commit ${freeCommitMB} MB (< 5 GB)") }
    $nvsmi = Get-Command nvidia-smi -ErrorAction SilentlyContinue
    if ($nvsmi) {
        $csv = & $nvsmi.Source --query-gpu=memory.used,utilization.gpu,temperature.gpu --format=csv,noheader 2>$null
        if ($csv) {
            $parts = $csv.Split(',')
            $usedMB = [int]($parts[0].Trim() -replace ' MiB', '')
            $temp = [int]($parts[2].Trim() -replace ' C', '')
            if ($usedMB -gt $s.PeakVramMB) { $s.PeakVramMB = $usedMB }
            if ($temp -gt $s.MaxTempC) { $s.MaxTempC = $temp }
            if ($temp -ge 84) { Alert 'heat' ("GPU ${temp} C (>= 84 C)") }
        }
    }
    if ($game) {
        if ($game.WorkingSet64 / 1MB -gt $s.PeakGameMB) { $s.PeakGameMB = [math]::Round($game.WorkingSet64 / 1MB) }
        if ($game.Responding -eq $false) { Alert 'responding' 'gta6rt not responding' 15 }
    }
    # Newest play log in the runs dir.
    $log = Get-ChildItem -Path $runs -Filter '*.log' -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if ($log) {
        if ($s.Log -ne $log.FullName) { $s.Log = $log.FullName; $s.Offset = 0; $lastLogWrite = $log.LastWriteTime }
        if ($log.LastWriteTime -gt $lastLogWrite) { $lastLogWrite = $log.LastWriteTime }
        $fs = [System.IO.File]::Open($log.FullName, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
        $sr = New-Object System.IO.StreamReader($fs, [System.Text.Encoding]::UTF8)
        try {
            $fs.Seek($s.Offset, [System.IO.SeekOrigin]::Begin) | Out-Null
            $presents = 0
            while (($line = $sr.ReadLine()) -ne $null) {
                if ($line -match 'VK_ERROR_DEVICE_LOST|out of memory|OUTOFMEMORY') { $s.Oom++; Alert 'oom' ("log: $($line.Trim())") 60 }
                elseif ($line -match 'memory pressure|host memory pressure') { $s.Pressure++; Alert 'pressure' ("log: $($line.Trim())") 60 }
                elseif ($line -match '\[rt\] (device-fault|.*error.*):' -and $line -notmatch 'device-fault: enabled') { $s.Errors++ }
                if ($line.Contains('XboxPresentation::PresentX') -and $line.EndsWith(' ok')) { $presents++ }
            }
            $s.Offset = $fs.Position
            if ($presents -gt 0) { $lastPresentCount += $presents; $lastPresentAt = Get-Date; $fps.Add($presents / 5.0) }
        } finally { $sr.Dispose(); $fs.Dispose() }
        if (((Get-Date) - $lastLogWrite).TotalSeconds -gt 60 -and $s.GameSeen) { Alert 'stall' 'log stalled 60 s' 60 }
        if ($s.GameSeen -and ((Get-Date) - $lastPresentAt).TotalSeconds -gt 15 -and $fps.Count -gt 0 -and ($fps[$fps.Count - 1] -lt 10)) { $s.Stalls++; Alert 'fps' 'under 10 fps for 15 s' 60 }
    }
    if (((Get-Date) - $lastReport).TotalSeconds -ge $ReportEvery) {
        $lastReport = Get-Date
        $medFps = if ($fps.Count) { $sorted = $fps | Sort-Object; $sorted[[int]($sorted.Count / 2)] } else { 0 }
        Emit ("report: game seen=$($s.GameSeen) median fps (5 s windows) $medFps, min free commit $($s.MinCommitMB) MB, peak game $($s.PeakGameMB) MB, peak VRAM $($s.PeakVramMB) MB, max GPU temp $($s.MaxTempC) C, log errors $($s.Errors), oom $($s.Oom), pressure $($s.Pressure)")
        if ($StateFile) {
            $s.Fps = @($fps); $s.Since = $since.ToString('o')
            $s | ConvertTo-Json -Depth 4 | Set-Content -Encoding UTF8 $StateFile
        }
    }
    if (-not $game -and $s.GameSeen) { Emit 'GAME ENDED'; break }
    Start-Sleep -Seconds 5
}
if ($StateFile) { $s.Fps = @($fps); $s | ConvertTo-Json -Depth 4 | Set-Content -Encoding UTF8 $StateFile }
Emit ("watch done: min free commit $($s.MinCommitMB) MB, peak VRAM $($s.PeakVramMB) MB, max GPU temp $($s.MaxTempC) C, errors $($s.Errors)")
