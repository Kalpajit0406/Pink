<#
.SYNOPSIS
Supervises probe processes: 1-3 attempts, 10-300 s per child.
(Cluster E, round 3; tools/pink-recover.ps1.)

.DESCRIPTION
Fork evidence: tools/vn03e-recover.ps1 (supervises probe processes, 1-3
attempts, 10-300 s per child; success = zero exit + SR readback + FG PASS +
orderly shutdown).

Pink's probes are commands, not a fixed binary: the default probe is the
self-check (scripts/pink-check.py --json), which names the missing file
instead of failing silently. Success = zero exit + orderly shutdown
(the child exited by itself before the timeout) + the success pattern in
its output. A child that times out is killed and retried; a child that
fails all attempts leaves its per-attempt logs in -LogDir.

    .\tools\pink-recover.ps1 -Command 'python -I scripts/pink-check.py --json'
    .\tools\pink-recover.ps1 -Command '.\scripts\bench.ps1 -Name probe -Seconds 60' -MaxAttempts 3 -TimeoutSeconds 300
#>
param(
    [Parameter(Mandatory = $true)][string]$Command,
    [ValidateRange(1, 3)][int]$MaxAttempts = 2,
    [ValidateRange(10, 300)][int]$TimeoutSeconds = 120,
    [string]$SuccessPattern = 'pink-check passed',
    [string]$LogDir = './pink-recovery-logs'
)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force -Path $LogDir | Out-Null
for ($attempt = 1; $attempt -le $MaxAttempts; $attempt++) {
    $info = New-Object Diagnostics.ProcessStartInfo
    $info.FileName = 'powershell.exe'
    $info.Arguments = "-NoProfile -Command $Command"
    $info.UseShellExecute = $false
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true
    $child = New-Object Diagnostics.Process
    $child.StartInfo = $info
    try {
        if (-not $child.Start()) { throw 'Child launch failed' }
        $out = $child.StandardOutput.ReadToEndAsync()
        $err = $child.StandardError.ReadToEndAsync()
        $finished = $child.WaitForExit($TimeoutSeconds * 1000)
        if (-not $finished) { $child.Kill(); $child.WaitForExit() }
        $text = $out.GetAwaiter().GetResult() + $err.GetAwaiter().GetResult()
        [IO.File]::WriteAllText((Join-Path (Resolve-Path $LogDir) "attempt-$attempt.log"), $text)
        $valid = $finished -and $child.ExitCode -eq 0 -and $text.Contains($SuccessPattern)
        Write-Output "ATTEMPT=$attempt PID=$($child.Id) EXIT=$($child.ExitCode) VALID=$valid TIMEOUT=$(!$finished)"
        if ($valid) { Write-Output 'PROCESS_RECOVERY=PASS'; exit 0 }
    } finally {
        if ($child.Id -and -not $child.HasExited) { $child.Kill(); $child.WaitForExit() }
        $child.Dispose()
    }
}
Write-Output 'PROCESS_RECOVERY=FAIL'
exit 1
