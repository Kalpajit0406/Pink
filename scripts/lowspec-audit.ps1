# Low-spec audit (cluster E, round 3): hardware capture + resource sampling
# into a timestamped folder, so a Dell run report carries hardware + resource
# profile in one folder instead of hand-copied numbers.
#
# Fork evidence: scripts/lowspec-audit.ps1 (hardware capture: CPU/GPU/
# nvidia-smi/storage/power scheme/page files + N-second memory/perf sampling).
# Pink's target IS a low-spec machine (24 GB RAM / 6 GB VRAM), so the audit
# is run on the Dell, not the build VM. Adapted: gta6rt process instead of
# victory.exe, leonida-runs instead of %LOCALAPPDATA%\victory, pipeline
# cache + shader library paths, and the commit-limit math the pre-flight
# uses (boot.ps1).
#
#   .\scripts\lowspec-audit.ps1 -Seconds 60
#   .\scripts\lowspec-audit.ps1 -Seconds 120 -ProcessId 1234
# Windows PowerShell 5.1 or PowerShell 7. ASCII only.
[CmdletBinding()]
param(
    [int]$ProcessId = 0,
    [ValidateRange(1, 3600)][int]$Seconds = 60,
    [string]$OutputDir = (Join-Path $env:LOCALAPPDATA ('leonida\lowspec-audit-' + (Get-Date -Format 'yyyyMMdd-HHmmss')))
)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force -Path $OutputDir | Out-Null
$cpu = @(Get-CimInstance Win32_Processor | Select-Object Name, NumberOfCores, NumberOfLogicalProcessors, MaxClockSpeed)
$gpu = @(Get-CimInstance Win32_VideoController | Select-Object Name, DriverVersion, PNPDeviceID)
$os = Get-CimInstance Win32_OperatingSystem
$computer = Get-CimInstance Win32_ComputerSystem
$nvsmi = Get-Command nvidia-smi -ErrorAction SilentlyContinue
$nvidia = if ($nvsmi) {
    & $nvsmi.Source --query-gpu=name,driver_version,memory.total,memory.used,utilization.gpu,temperature.gpu,power.draw,pci.bus_id,pcie.link.gen.max,pcie.link.width.max --format=csv 2>&1 | Out-String
} else { 'BLOCKED: nvidia-smi unavailable' }
$storage = try { @(Get-PhysicalDisk | Select-Object MediaType, BusType, Size, HealthStatus) } catch { @() }
$power = & powercfg /getactivescheme 2>&1 | Out-String
$revision = if (Get-Command git -ErrorAction SilentlyContinue) { & git -C (Split-Path $PSScriptRoot -Parent) rev-parse HEAD 2>$null }
$mem = Get-CimInstance Win32_OperatingSystem
[ordered]@{
    utc = (Get-Date).ToUniversalTime().ToString('o'); revision = $revision
    cpu = $cpu; gpu = $gpu; nvidia = $nvidia; storage = $storage; powerScheme = $power
    os = $os.Caption; build = $os.BuildNumber; physicalMB = [math]::Round($computer.TotalPhysicalMemory / 1MB)
    pagefiles = @(Get-CimInstance Win32_PageFileUsage | Select-Object Name, AllocatedBaseSize, CurrentUsage, PeakUsage)
    commitLimitMB = [math]::Round((Get-CimInstance Win32_PerfFormattedData_PerfOS_Memory).CommitLimit / 1KB)
    game = 'gta6rt.exe (Pink); run this audit while a run is going to sample the game process'
} | ConvertTo-Json -Depth 6 | Set-Content -Encoding UTF8 (Join-Path $OutputDir 'hardware.json')
$rows = for ($i = 0; $i -lt $Seconds; $i++) {
    $m = Get-CimInstance Win32_PerfFormattedData_PerfOS_Memory
    $p = if ($ProcessId) { Get-Process -Id $ProcessId -ErrorAction SilentlyContinue }
    $sys = Get-CimInstance Win32_PerfFormattedData_PerfOS_Processor -Filter "Name='_Total'"
    [pscustomobject]@{
        utc = (Get-Date).ToUniversalTime().ToString('o')
        availableMB = [math]::Round($m.AvailableBytes / 1MB); committedMB = [math]::Round($m.CommittedBytes / 1MB)
        commitLimitMB = [math]::Round($m.CommitLimit / 1MB)
        systemPageReadsPerSec = $m.PageReadsPersec; systemPagesInputPerSec = $m.PagesInputPersec
        workingSetMB = if ($p) { [math]::Round($p.WorkingSet64 / 1MB) }
        privateMB = if ($p) { [math]::Round($p.PrivateMemorySize64 / 1MB) }
        processId = if ($p) { $p.Id }; cpuPercent = $sys.PercentProcessorTime
    }
    Start-Sleep -Seconds 1
}
$rows | Export-Csv -NoTypeInformation -Encoding UTF8 (Join-Path $OutputDir 'samples.csv')
$minAvail = ($rows | Measure-Object -Property availableMB -Minimum).Minimum
$maxCommit = ($rows | Measure-Object -Property committedMB -Maximum).Maximum
"lowspec audit: $Seconds s sampled into $OutputDir (min available ${minAvail} MB, max committed ${maxCommit} MB)" | Out-File -Encoding UTF8 (Join-Path $OutputDir 'summary.txt')
Write-Output "lowspec audit done: $OutputDir"
