# Low-spec baseline (cluster E, round 3): pinned-SHA detached worktree, runs
# the checks that must pass on the low-spec target before a run is trusted.
#
# Fork evidence: scripts/lowspec-baseline.ps1 (pinned-SHA detached worktree,
# runs fmt/clippy/test/build). Pink has no fmt/clippy; the Pink equivalents
# are: Python compileall + the stdlib unit tests (tests/test_*.py via
# python -I), the translator semantic suite slice, and the portable runtime
# CMake build + ctest. Adapted to those commands. The worktree is detached
# at the given SHA so the baseline is reproducible, not "whatever HEAD is".
#
#   .\scripts\lowspec-baseline.ps1 -Sha fadcd8cde6fa
#   .\scripts\lowspec-baseline.ps1 -Sha HEAD -WorkDir C:\leonida-baseline
# Windows PowerShell 5.1 or PowerShell 7. ASCII only.
[CmdletBinding()]
param(
    [string]$Sha = 'HEAD',
    [string]$WorkDir = (Join-Path $env:TEMP 'leonida-baseline'),
    [string]$Python = 'python'
)
$ErrorActionPreference = 'Stop'
$RepoRoot = Split-Path $PSScriptRoot -Parent
if (Test-Path -LiteralPath $WorkDir) { Remove-Item -LiteralPath $WorkDir -Recurse -Force }
& git -C $RepoRoot worktree add --detach $WorkDir $Sha
try {
    Push-Location $WorkDir
    try {
        Write-Output "== python compileall (make_game.py, tools, tests) =="
        & $Python -m compileall -q make_game.py tools tests
        Write-Output "== stdlib unit tests (tests/test_*.py) =="
        Get-ChildItem -Path tests -Filter 'test_*.py' | ForEach-Object {
            Write-Output "-- $($_.Name)"
            & $Python -I $_.FullName
        }
        Write-Output "== cluster E python tests =="
        & $Python -I tests/test_cluster_e.py
        Write-Output "== policy + game-data checks =="
        & $Python -I scripts/policy_check.py
        & $Python -I scripts/check_no_game_data.py
        Write-Output "== portable runtime build + ctest =="
        & cmake -S runtime -B runtime/build -DLEONIDA_VULKAN_HEADERS_FETCH=ON
        & cmake --build runtime/build --config RelWithDebInfo
        & ctest --test-dir runtime/build -C RelWithDebInfo --output-on-failure
    } finally { Pop-Location }
    Write-Output "lowspec baseline PASSED at $Sha in $WorkDir"
} finally {
    & git -C $RepoRoot worktree remove --force $WorkDir
}
