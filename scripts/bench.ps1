<#
.SYNOPSIS
Runs the title unattended with the diagnostics build and summarises frame
times, so runs on different machines or with different switches can be
compared. (Cluster E, round 3.)

.DESCRIPTION
Fork evidence: scripts/bench.ps1 (unattended run with diagnostics build,
drives menus into the world, per-run folder with log, frames, samples.csv,
summary.md/summary.json with medians).

Each run gets a folder of its own (default: <runs>\bench\<time>-<label>)
holding the log, the load sampled every -SampleEvery seconds (samples.csv),
the summary.md and summary.json (medians from scripts/summarize-frame-log.py
— medians, not means). The run is driven by boot.ps1 with scripted input
(LEONIDA_KEYS / LEONIDA_KEYS_FILE) instead of hand-driven menus; with
-FirstBoot the run starts with no saves. The shader and pipeline caches are
shared: the first run of a build translates and compiles, later runs measure.

Needs the diagnostics build (scripted keys, frame capture):
    cmake -S runtime -B runtime/build; cmake --build runtime/build --config RelWithDebInfo

    .\scripts\bench.ps1 -Name run134 -Seconds 300 -Keys '15:Enter,20:W,25:W'
    .\scripts\bench.ps1 -Name run134-ab -Seconds 600 -AB '60,LEONIDA_TEXTURE_NO_WAIT'
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Name,
    [int]$Seconds = 300,
    [string]$Label = '',
    [string]$Keys = '',
    [string]$KeysFile = '',
    [string]$AB = '',
    [string]$GameDir = '',
    [string]$Shaders = '',
    [string]$RunsDir = '',
    [int]$SampleEvery = 5,
    [switch]$FirstBoot,
    [string]$Python = 'python'
)
$ErrorActionPreference = 'Stop'
$RepoRoot = Split-Path $PSScriptRoot -Parent
$runs = if ($RunsDir) { $RunsDir } elseif ($env:LEONIDA_RUNS) { $env:LEONIDA_RUNS } else { Join-Path $HOME 'leonida-runs' }
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$folderName = if ($Label) { "$stamp-$Label" } else { "$stamp-$Name" }
$folder = Join-Path (Join-Path $runs 'bench') $folderName
New-Item -ItemType Directory -Force -Path $folder | Out-Null
$bootArgs = @('-Name', $Name, '-Seconds', $Seconds, '-OutDir', $folder)
if ($GameDir) { $bootArgs += @('-GameDir', $GameDir) }
if ($Shaders) { $bootArgs += @('-Shaders', $Shaders) }
$envPairs = @()
if ($Keys) { $envPairs += "LEONIDA_KEYS=$Keys" }
if ($KeysFile) { $envPairs += "LEONIDA_KEYS_FILE=$KeysFile" }
if ($AB) { $envPairs += "LEONIDA_AB=$AB" }
# The bench run is a measurement run: scripted input + A/B go through env
# pairs so boot.ps1 passes them to the runtime unchanged.
foreach ($pair in $envPairs) { $bootArgs += $pair }
if ($FirstBoot) { Write-Warning 'FirstBoot: Pink has no save-seed mechanism yet; the run starts with the current saves (see the report).' }
$allArgs = @('-NoProfile', '-File', (Join-Path $RepoRoot 'scripts\windows-boot\boot.ps1')) + $bootArgs
$boot = Start-Process -FilePath 'powershell' -ArgumentList $allArgs -PassThru -NoNewWindow
$samples = @()
while (-not $boot.HasExited) {
    $game = Get-Process -Name gta6rt -ErrorAction SilentlyContinue | Select-Object -First 1
    $mem = Get-CimInstance Win32_PerfFormattedData_PerfOS_Memory
    $samples += [pscustomobject]@{
        utc = (Get-Date).ToUniversalTime().ToString('o')
        freeCommitMB = [math]::Round(($mem.CommitLimit - $mem.CommittedBytes) / 1MB)
        gamePrivateMB = if ($game) { [math]::Round($game.PrivateMemorySize64 / 1MB) } else { $null }
    }
    Start-Sleep -Seconds $SampleEvery
}
$boot.WaitForExit()
$samples | Export-Csv -NoTypeInformation -Encoding UTF8 (Join-Path $folder 'samples.csv')
$log = Join-Path $folder "$Name.log"
$summary = $null
if (Test-Path -LiteralPath $log) {
    $py = Get-Command $Python -ErrorAction SilentlyContinue
    if (-not $py) { Write-Warning "python not found ($Python): summary.md/json not written" }
    $summaryText = & $Python -I (Join-Path $RepoRoot 'scripts\summarize-frame-log.py') $log 2>&1 | Out-String
    $summaryText | Out-File -Encoding UTF8 (Join-Path $folder 'summary.md')
    $summaryJson = & $Python -I (Join-Path $RepoRoot 'scripts\summarize-frame-log.py') $log --json 2>&1 | Out-String
    $summaryJson | Out-File -Encoding UTF8 (Join-Path $folder 'summary.json')
    $summary = $summaryText
}
$meta = [ordered]@{
    name = $Name; seconds = $Seconds; keys = $Keys; keysFile = $KeysFile; ab = $AB
    exitCode = $boot.ExitCode; folder = $folder
    commitMinFreeMB = if ($samples) { ($samples | Measure-Object -Property freeCommitMB -Minimum).Minimum } else { $null }
}
$meta | ConvertTo-Json -Depth 4 | Out-File -Encoding UTF8 (Join-Path $folder 'run.json')
Write-Output "bench done: $folder (exit $($boot.ExitCode))"
if ($summary) { Write-Output $summary }
exit $boot.ExitCode
