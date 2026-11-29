<#
.SYNOPSIS
    Boot the retail executable under gta6rt on native Windows, one game process at a time, and print a digest.

.DESCRIPTION
    The native counterpart of scripts/linux-boot/: sets the switches both machines boot with (see
    docs/re/howto-blank-to-story-load.md, section 1), runs `gta6rt --run` with --trace and --trace-d3d12 for
    -Seconds, stops it, runs tools/boot_trace.py and prints a short digest: exit, game/session state over time,
    PresentX count, device-fault lines, capture means. Paste numbers from the digest into a RESULT on the
    coordination board, never the logs: they can quote the game (AGENTS.md, "No game data").

    Only one game process runs at a time: the script holds a named mutex and also waits while any gta6rt.exe is
    running (another agent's boot, or one started by hand).

    Every default switch is used only when the variable is not already set in this shell; other LEONIDA_*
    variables of the shell pass through; -SetEnv overrides all of them. -DryRun lists the result. Outputs go to -OutDir (never inside the repository):
        <OutDir>\<Name>.log          stderr of gta6rt: [rt] diagnostics and [d3d12-trace] lines
        <OutDir>\<Name>.stdout.log   stdout of gta6rt
        <OutDir>\<Name>.jsonl        startup trace (--trace)
        <OutDir>\<Name>.summary.txt  tools/boot_trace.py report
        <OutDir>\<Name>.digest.txt   the digest printed at the end
        <OutDir>\cap_<Name>\         swapchain captures (PPM) and index.txt with mean RGB per frame

.PARAMETER Name
    Run name; output files are named after it. Default: boot-<yyyyMMdd-HHmmss>.

.PARAMETER Seconds
    How long the game runs before it is stopped. Default 180.

.PARAMETER GameDir
    Your package folder (MicrosoftGame.Config and the .rpf archives as plain files). Default: $env:LEONIDA_GAME_DIR,
    else game_path.txt beside gta6rt.exe (written by make_game.py's runtime stage).

.PARAMETER Exe
    game_scarlett_master.exe. Default: $env:LEONIDA_EXE, else <GameDir>\game_scarlett_master.exe.

.PARAMETER Runtime
    gta6rt.exe (gta6rt_tls_host.dll must sit beside it). Default: $env:GTA6RT, else
    <repo>\runtime\build\RelWithDebInfo\gta6rt.exe.

.PARAMETER Shaders
    The translated library, <work>\shaders\spirv. Default: $env:LEONIDA_SHADERS; when neither is given the
    runtime reads shader_path.txt beside gta6rt.exe.

.PARAMETER OutDir
    Folder for logs, traces and captures. Default: $env:LEONIDA_RUNS, else $HOME\leonida-runs.

.PARAMETER Overlay
    Writable folder for everything the title writes (saves, caches). Default <OutDir>\overlay.

.PARAMETER InputScript
    LEONIDA_INPUT_SCRIPT: timed pad presses, seconds since the pad's first poll (button@seconds, comma-separated;
    buttons a b x y start back lb rb up down left right). Sets LEONIDA_KEYBOARD_PAD=always. Builds older than
    main @ 8146ef690 ignore a script longer than 63 characters. Default 'a@45,a@60,a@75,a@90'.

.PARAMETER NoInput
    No input script (LEONIDA_KEYBOARD_PAD then stays as this shell has it: LEONIDA_KEYBOARD_PAD=1 to play by
    hand with the window focused).

.PARAMETER Stacks
    LEONIDA_STACKS: whole seconds at which every thread's call chain is printed to the log, e.g. '30,60'.

.PARAMETER SetEnv
    Extra or overriding environment variables as a hashtable, when called from a PowerShell prompt:
    & .\scripts\windows-boot\boot.ps1 -SetEnv @{ LEONIDA_PEEK_SECONDS = '2' }. A value of '' removes the variable.

.PARAMETER EnvPairs
    Any further arguments, each KEY=VALUE, as scripts/linux-boot/run-boot.sh takes them. These work with
    powershell -File too:  ... -Name x LEONIDA_PRESENT_PLANE1=0 "LEONIDA_PEEK=<rva>,<rva>".
    Applied after -SetEnv. KEY= removes the variable for this boot.

.PARAMETER NoCapture
    Do not set LEONIDA_CAPTURE.

.PARAMETER ExtraArgs
    More gta6rt arguments, appended after the standard ones.

.PARAMETER Python
    Python 3.12+ used for tools/boot_trace.py. Default: python, else py -3.

.PARAMETER SummaryLines
    How many lines of the boot_trace.py report to print. Default 40; 0 prints none.

.PARAMETER LockWaitSeconds
    How long to wait for another boot to finish. Default 3600.

.PARAMETER DryRun
    Print the environment and the command line, check the paths, launch nothing.

.PARAMETER DigestOnly
    Launch nothing; write the summary and digest again from an earlier run's files (-Name, -OutDir).

.PARAMETER BorderlessFullscreen
    15 s after the first presented frame, make the game window borderless
    fullscreen (round3 cluster E). Off by default: the switch is a watcher
    job in this script, not a runtime flag — there is no LEONIDA_ variable
    for it.

.EXAMPLE
    powershell -NoProfile -File scripts\windows-boot\boot.ps1 -DryRun -GameDir D:\GTA6pkg -Shaders E:\leonida-work\shaders\spirv

.EXAMPLE
    powershell -NoProfile -File scripts\windows-boot\boot.ps1 -Name first -Seconds 200 -GameDir D:\GTA6pkg -Shaders E:\leonida-work\shaders\spirv

.EXAMPLE
    powershell -NoProfile -File scripts\windows-boot\boot.ps1 -Name stall -Seconds 90 -Stacks 40,80 "LEONIDA_PEEK=<rva>,<rva>"

.EXAMPLE
    powershell -NoProfile -File scripts\windows-boot\boot.ps1 -DigestOnly -Name first
#>
[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$Name = "",
    [int]$Seconds = 180,
    [string]$GameDir = "",
    [string]$Exe = "",
    [string]$Runtime = "",
    [string]$Shaders = "",
    [string]$OutDir = "",
    [string]$Overlay = "",
    [string]$InputScript = "a@15,a@25,a@35,a@45,a@60,a@75,a@85,a@95,a@105,a@115,a@125,a@135,a@150,a@165,a@180,a@200,a@220,a@240,a@260,a@280,a@300,a@330,a@360,a@400,a@450,a@500,a@550,a@600,a@650",
    [string]$Stacks = "",
    [hashtable]$SetEnv = @{},
    [switch]$NoCapture,
    [switch]$NoInput,
    [switch]$NoD3D12Trace,
    [string[]]$ExtraArgs = @(),
    [string]$Python = "",
    [int]$SummaryLines = 40,
    [int]$LockWaitSeconds = 3600,
    [switch]$DryRun,
    [switch]$DigestOnly,
    [switch]$BorderlessFullscreen,
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]]$EnvPairs = @()
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = "Stop"

$RepoRoot = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "..\.."))
$ExeName = "game_scarlett_master.exe"

function Get-FirstValue {
    param([object[]]$Candidates)
    foreach ($c in $Candidates) { if ($c -and ([string]$c).Trim()) { return ([string]$c).Trim() } }
    return ""
}

function Read-SideFile {
    # One line from a text file make_game.py writes beside gta6rt.exe (game_path.txt, shader_path.txt).
    param([string]$Path)
    if (Test-Path -LiteralPath $Path -PathType Leaf) {
        $line = Get-Content -LiteralPath $Path -TotalCount 1
        if ($line) { return ([string]$line).Trim() }
    }
    return ""
}

function ConvertTo-ProcessArgument {
    # Quote one argument the way the MSVC CRT splits a command line (backslashes before a quote are doubled).
    param([string]$Value)
    if ($Value -ne "" -and $Value -notmatch '[\s"]') { return $Value }
    $sb = New-Object System.Text.StringBuilder
    [void]$sb.Append('"')
    $slashes = 0
    foreach ($ch in $Value.ToCharArray()) {
        if ($ch -eq '\') { $slashes++; continue }
        if ($ch -eq '"') { [void]$sb.Append('\', 2 * $slashes + 1) } elseif ($slashes) { [void]$sb.Append('\', $slashes) }
        $slashes = 0
        [void]$sb.Append($ch)
    }
    if ($slashes) { [void]$sb.Append('\', 2 * $slashes) }
    [void]$sb.Append('"')
    return $sb.ToString()
}

function Test-InsideFolder {
    param([string]$Path, [string]$Folder)
    $p = [System.IO.Path]::GetFullPath($Path).TrimEnd('\') + '\'
    $f = [System.IO.Path]::GetFullPath($Folder).TrimEnd('\') + '\'
    return $p.StartsWith($f, [System.StringComparison]::OrdinalIgnoreCase)
}

function Resolve-Python {
    param([string]$Requested)
    if ($Requested) { return @($Requested) }
    if (Get-Command python -ErrorAction SilentlyContinue) { return @("python") }
    if (Get-Command py -ErrorAction SilentlyContinue) { return @("py", "-3") }
    return @()
}

# ------------------------------------------------------------------------------------------------ paths

if (-not $Name) { $Name = "boot-" + (Get-Date -Format "yyyyMMdd-HHmmss") }
if ($NoInput) { $InputScript = "" }
if ($Name -notmatch '^[A-Za-z0-9._-]+$') { throw "-Name may hold letters, digits, '.', '_' and '-' only: $Name" }

$Runtime = Get-FirstValue @($Runtime, $env:GTA6RT, "E:\Leonida\gta6rt.exe", (Join-Path $RepoRoot "runtime\build_msvc\gta6rt.exe"), (Join-Path $RepoRoot "runtime\build\RelWithDebInfo\gta6rt.exe"))
$RuntimeDir = Split-Path -Parent $Runtime
$GameDir = Get-FirstValue @($GameDir, $env:LEONIDA_GAME_DIR, (Read-SideFile (Join-Path $RuntimeDir "game_path.txt")))
$Exe = Get-FirstValue @($Exe, $env:LEONIDA_EXE, $(if ($GameDir) { Join-Path $GameDir $ExeName } else { "" }))
$Shaders = Get-FirstValue @($Shaders, $env:LEONIDA_SHADERS)
$OutDir = Get-FirstValue @($OutDir, $env:LEONIDA_RUNS, (Join-Path $HOME "leonida-runs"))
$OutDir = [System.IO.Path]::GetFullPath($OutDir)
$Overlay = Get-FirstValue @($Overlay, (Join-Path $OutDir "overlay"))
$Capture = Join-Path $OutDir ("cap_" + $Name)
$LogFile = Join-Path $OutDir ($Name + ".log")
$StdoutFile = Join-Path $OutDir ($Name + ".stdout.log")
$TraceFile = Join-Path $OutDir ($Name + ".jsonl")
$SummaryFile = Join-Path $OutDir ($Name + ".summary.txt")
$DigestFile = Join-Path $OutDir ($Name + ".digest.txt")

$problems = New-Object System.Collections.Generic.List[string]
if (Test-InsideFolder $OutDir $RepoRoot) { $problems.Add("-OutDir $OutDir is inside the repository; logs and captures must stay outside it") }
if (-not (Test-Path -LiteralPath $Runtime -PathType Leaf)) { $problems.Add("no gta6rt.exe at $Runtime (build it, or pass -Runtime / set GTA6RT)") }
elseif (-not (Test-Path -LiteralPath (Join-Path $RuntimeDir "gta6rt_tls_host.dll") -PathType Leaf)) {
    $problems.Add("gta6rt_tls_host.dll is missing beside $Runtime (build the gta6rt target; without it the title exits at once)")
}
if (-not $GameDir) { $problems.Add("no game folder: pass -GameDir or set LEONIDA_GAME_DIR") }
elseif (-not (Test-Path -LiteralPath (Join-Path $GameDir "MicrosoftGame.Config") -PathType Leaf)) {
    $problems.Add("$GameDir has no MicrosoftGame.Config: -GameDir is the folder with it and the .rpf archives")
}
if (-not $Exe -or -not (Test-Path -LiteralPath $Exe -PathType Leaf)) { $problems.Add("no $ExeName at '$Exe' (pass -Exe)") }
if ($Shaders) {
    if (-not (Test-Path -LiteralPath (Join-Path $Shaders "index.json") -PathType Leaf)) {
        $problems.Add("$Shaders has no index.json: -Shaders is <work>\shaders\spirv after make_game.py --stages check,shaders")
    } elseif (-not (Test-Path -LiteralPath (Join-Path $Shaders "exe\index.json") -PathType Leaf)) {
        Write-Warning "$Shaders has no exe\index.json: the title's 10 embedded shaders are missing and frames cannot draw (JOIN.md, 'The executable trap')"
    }
} elseif (-not (Read-SideFile (Join-Path $RuntimeDir "shader_path.txt"))) {
    $problems.Add("no shader library: pass -Shaders <work>\shaders\spirv or set LEONIDA_SHADERS")
}

# ------------------------------------------------------------------------------------------ environment

# Defaults: used only when this shell has not set the variable. They match the Linux harness (scripts/linux-boot/).
$defaults = [ordered]@{
    LEONIDA_D3D12                     = "vulkan"
    LEONIDA_DEVICE_TYPE               = "6"            # Series S identity; the runtime answers the ConsoleMode registry read with it
    LEONIDA_ARENA_MB                  = "1024"         # 4080 starved the title's own windows: the arena held
                                                         # every default-heap buffer, descriptor heap and shader
                                                         # program at 78% of the 5,233 MB effective VRAM budget;
                                                         # 1024 leaves the room for title windows and console heaps
    LEONIDA_PIPELINE_CACHE_BYTES      = "4294967296"
    LEONIDA_STARTUP_CACHE_CHECKPOINTS = "1"
    LEONIDA_PIPELINE_CACHE_DIR        = $(if ($env:LEONIDA_PIPELINE_CACHE_DIR) { $env:LEONIDA_PIPELINE_CACHE_DIR } else { (Join-Path (Split-Path -Parent $OutDir) "pipeline-cache") })
    # LEONIDA_PEEK: the game-state and session-state RVAs (measured locally, not kept in the repository) when
    # LEONIDA_GAME_STATE_RVA and LEONIDA_SESSION_STATE_RVA name them; see below.
    LEONIDA_PEEK_SECONDS              = "5"
    LEONIDA_DEVICE_FAULT              = "1"            # device-loss report (VK_EXT_device_fault, checkpoints)
    LEONIDA_HANG_EXIT_S               = "120"          # a GPU hang (work pending, nothing retired for 120 s) ends
                                                         # the process with exit 0x47 instead of sitting to the
                                                         # run's time limit (src/vulkan_backend.h)
    LEONIDA_CAPTURE_EVERY             = "120"
    LEONIDA_CAPTURE_LIMIT             = "150"
    DISABLE_RTSS_LAYER                = "1"            # third-party Vulkan overlay layers off
    DISABLE_VULKAN_OBS_CAPTURE        = "1"
    LEONIDA_POOL_ZERO_PAGES           = "1"
    LEONIDA_FAST_PIPELINES            = "all"
    LEONIDA_COMPUTE_WARMUP            = "0"
    LEONIDA_COMPUTE_WARMUP_LIVE_MAX_BYTES = "65536"
    LEONIDA_STUB_PIPELINES            = "1"
    LEONIDA_COMPILE_GATE              = "auto"   # 0=off, 1=on, auto=on with a 5 s submit-wait cap (vulkan_device_fault.h)
    LEONIDA_SHADOW_GPU                = "1"
    LEONIDA_SHADOW_JOIN               = "1"
    LEONIDA_SHADOW_ALIAS_MS           = "5000"
    LEONIDA_ASYNC_PIPELINES           = "1"
    LEONIDA_ASYNC_GRAPHICS            = "1"            # restored: 0 moved sync pipeline builds onto the frame path
                                                         # (5 fps measured); the per-frame wait budget caps it (1.5)
    LEONIDA_COMPUTE_COMPILE_WORKERS   = "4"
    LEONIDA_GRAPHICS_COMPILE_WORKERS  = "8"
    LEONIDA_MAX_WIDTH                 = "1280"
    LEONIDA_MAX_HEIGHT                = "720"
    LEONIDA_MIN_WIDTH                 = "1280"
    LEONIDA_MIN_HEIGHT                = "720"
    LEONIDA_FSR                       = "1"
    # --- round3 cluster A ---
    # DLSS Super Resolution (docs/dlss.md). OFF by default: the route is
    # FSR4 until the typed Streamline call layer lands and the Dell run
    # proves it. LEONIDA_DLSS_MODE empty means auto -- the mode is picked
    # from the actual render size (slDLSSGetOptimalSettings); LEONIDA_DLSS_PRESET
    # "default" is the SDK default preset, "auto" resolves per mode
    # (M for performance, L for ultra performance, K otherwise);
    # LEONIDA_DLSS_RANGE "1" lets the driver-override range hold a scene
    # the optimal sizes do not cover; the jitter/MVEC pairs are the
    # multipliers applied to the title's jitter and motion vectors.
    # NOTE: the Streamline DLLs are NOT on PATH here. The fetcher
    # (scripts/get-streamline-sdk.ps1) puts them in nvidia-sdk\Streamline\bin\x64
    # and the DLSS loader resolves them by absolute path from there, so no
    # PATH prepend is needed at boot (see docs/dlss.md section 6).
    LEONIDA_DLSS                      = "0"
    LEONIDA_DLSS_MODE                 = ""
    LEONIDA_DLSS_PRESET               = "default"
    LEONIDA_DLSS_RANGE                = "1"
    LEONIDA_DLSS_JITTER               = "1,1"
    LEONIDA_DLSS_MVEC                 = "1,1"
    # --- end round3 cluster A ---
    LEONIDA_PRESENT_NO_TEAR           = "1"            # FIFO-only swapchain: a late frame waits for the vblank
                                                         # instead of tearing (ImmediateThresholdPercent then does
                                                         # nothing); tearing was by design for late frames
    LEONIDA_FRAME_PACING              = "1"            # device slots 78-81 answer from the device's own
                                                         # presentation pacer instead of the token counter
    LEONIDA_TITLE_MEMORY_MB           = "6144"
    LEONIDA_MAX_VRAM_MB               = "6144"
    LEONIDA_MAX_HOST_RAM_MB           = "16384"
    LEONIDA_CONSOLE_HEAP_GPU          = "1"
    LEONIDA_CONSOLE_HEAP_ARENA        = "1"
    LEONIDA_SLOT31_ASYNC              = "1"
    LEONIDA_DSTORAGE_RELAX_BCPACK     = "1"
    LEONIDA_MAP_READBACK              = "1"
    LEONIDA_MAP_READBACK_FLOOR        = "0.02"
    LEONIDA_REFRESH_PER_FRAME         = "2"
    LEONIDA_TEXTURE_REFRESH_ASYNC     = "1"
    LEONIDA_TITLE_TEXTURE_CHECK_KB    = "1024"
    LEONIDA_TITLE_EVERY_BUDGET_US     = "1500"
    LEONIDA_UPLOAD_SYSMEM             = "1"
    LEONIDA_TITLE_FILL_ASYNC          = "1"
    LEONIDA_GEOMETRY_ASYNC            = "1"            # restored with the async geometry worker (1.5)
    LEONIDA_GEOMETRY_HOST             = "1"
    LEONIDA_TITLE_WINDOWS_MB          = "256"
    LEONIDA_GATE_PAUSE_CAP_MS         = "250"
    LEONIDA_MIRROR_EXACT              = "1"
    LEONIDA_MEM_REPORT                = "5"
    LEONIDA_MEM_LAZY_COMMIT           = "1"
    LEONIDA_MEM_STAGE_MB              = "64"
    LEONIDA_MEM_RING_MB               = "128"
    LEONIDA_MEM_ALIAS_PLACED          = "1"
    LEONIDA_MEM_MIP_CAP               = "1"
    LEONIDA_MEM_MIP_MAX_DIM           = "512"
    LEONIDA_MEM_EVICT                 = "1"
    LEONIDA_MEM_TEXTURE_STAGE_MS      = "6"
    LEONIDA_MEM_HANDOFF               = "1"
    LEONIDA_CONSOLE_PROFILE           = "series-s"
    # --- round3 cluster B ---
    # Frame-generation state for the texture room line (docs/memory_admission.md):
    # FG on holds back 150 MiB (FSR3 FG at 720p, ~100-150 MB per the FSR 3.1.4
    # manual); ready-but-off holds back 75 MiB; off holds back nothing. These
    # are budget-rule inputs only -- they do not turn FG on (Cluster A owns
    # the FG runtime). FG is not shipped yet, so both stay "0" until it lands.
    LEONIDA_FRAMEGEN                  = "0"
    LEONIDA_FRAMEGEN_READY            = "0"
    # --- end round3 cluster B ---
    # --- round3 cluster C ---
    # GPU-side data paths (docs/gpu_data_paths.md). All default OFF except
    # the WC measurement (counters + a log line only). Indirect MODE 1
    # batching defaults OFF too until the replay wiring lands (the flag
    # currently only selects the mode the batcher would use).
    LEONIDA_CARD_BUFFERS         = "0"   # card-side buffers: OFF until a Dell run proves the compare path
    LEONIDA_CARD_BUFFERS_VERIFY  = "0"   # =1: cross-check the GPU compare against the CPU compare
    LEONIDA_GPU_RO_CHECK         = "0"   # =1: RO census (expect 0 warnings); clipping stays OFF
    LEONIDA_INDIRECT_BATCH       = "0"   # 0 = per-call clamp as today (default until the replay wiring lands); 1 = MODE 1 batching
    LEONIDA_INDIRECT_QUIET_WAITS = "0"   # =1: skip a full wait when nothing wrote since the last one
    LEONIDA_UPLOAD_AHEAD         = "0"   # =1: picker runs (log-only; transfer-queue submit not built yet)
    LEONIDA_TEXBACK_CENSUS       = "0"   # =1: GPU->CPU write-back flow census for the texback decision
    LEONIDA_WC_MEASURE           = "1"   # WC copy-back volume measurement (counters + log only)
    # --- end round3 cluster C ---
    # --- round3 cluster D ---
    # Pipeline scheduling, compile admission, skip-list, journal key audit,
    # DirectStorage WRR, offline warm (docs/pipelines_round3.md) and SDK
    # frame generation (docs/fsr_fg.md). FG stays OFF: the SDK integration is
    # scaffolding until the swapchain-context wiring and a Dell run prove it.
    # The skip-list stays OFF: the shipped list is EMPTY (the fork's blake3
    # hashes cannot be identified in Pink yet — see the census in
    # docs/pipelines_round3.md section 3). Admission stays ON (the gate
    # admits when it has no figures, so it cannot starve a compile).
    LEONIDA_FSR_FRAMEGEN                = "0"   # SDK FSR 3 FG: asked-for "1" only, off by default
    LEONIDA_PIPELINE_SKIP_LIST          = "0"   # runtime skip-list: empty list, off by default
    LEONIDA_COMPILE_MEMORY              = "1"   # compile memory admission gate (on unless "0")
    LEONIDA_COMPILE_MEMORY_FLOOR_MB     = "1024"  # free-physical floor, soft (one at a time under it)
    LEONIDA_COMPILE_COMMIT_FLOOR_MB     = "4096"  # commit floor, hard (nothing starts under it)
    # --- end round3 cluster D ---
}
$histCandidate = "E:\Leonida\work\bcpack\history.bcph"
if (Test-Path -LiteralPath $histCandidate -PathType Leaf) {
    $defaults["LEONIDA_DSTORAGE_HISTORY"] = $histCandidate
}
$defaults["LEONIDA_KEYBOARD_PAD"] = "always"
$gameStateRva = "$env:LEONIDA_GAME_STATE_RVA".ToLowerInvariant() -replace '^0x', ''
$sessionStateRva = "$env:LEONIDA_SESSION_STATE_RVA".ToLowerInvariant() -replace '^0x', ''
if ($gameStateRva -and $sessionStateRva) { $defaults["LEONIDA_PEEK"] = "0x$gameStateRva,0x$sessionStateRva" }
else {
    # The two RVAs were built in until they were taken out of the repository; say so rather than report "?" silently.
    Write-Warning ("LEONIDA_GAME_STATE_RVA and LEONIDA_SESSION_STATE_RVA are not both set: no LEONIDA_PEEK by default, " +
                   "so the RESULT game and session states read '?' (scripts/windows-boot/README.md)")
}
# Per-run values: always this script's (from its parameters), whatever the shell has.
$perRun = [ordered]@{
    LEONIDA_CAPTURE      = $(if ($NoCapture) { "" } else { $Capture })
    LEONIDA_INPUT_SCRIPT = $InputScript
}
if ($Shaders) { $perRun["LEONIDA_SHADERS"] = $Shaders }
if ($Stacks) { $perRun["LEONIDA_STACKS"] = $Stacks }

$bootEnv = [ordered]@{}
# --- round3 cluster E: settings file + worker scaling by free commit ---
# pink-settings.txt (repo root, scripts/pink-config.py): saved settings win
# over launcher defaults and over boot.ps1's built-in defaults, and lose
# only to explicit operator overrides (-SetEnv / KEY=VALUE, applied below).
# Precedence: -SetEnv/KEY=VALUE > pink-settings.txt > shell env (incl. the
# launcher_config.json profile, which the launcher exports into the shell)
# > boot.ps1 defaults. The in-game menu is deferred; this is the file
# pattern only (fork: apps/victory/src/play.rs:440-530, saved menu wins).
$settingsPath = Join-Path $RepoRoot "pink-settings.txt"
$settingsFile = [ordered]@{}
if (Test-Path -LiteralPath $settingsPath -PathType Leaf) {
    $lineno = 0
    foreach ($line in (Get-Content -LiteralPath $settingsPath)) {
        $lineno++
        $trimmed = $line.Trim()
        if (-not $trimmed -or $trimmed.StartsWith("#")) { continue }
        if ($trimmed -notmatch '^([A-Za-z_][A-Za-z0-9_]*)=(.*)$') {
            Write-Warning "pink-settings.txt:${lineno}: not KEY=VALUE, ignored: $line"
            continue
        }
        $settingsFile[$Matches[1]] = $Matches[2].Trim()
    }
    if ($settingsFile.Count) { Write-Output "[boot] settings file $settingsPath ($($settingsFile.Count) entries)" }
}
# Free commit, read once here and reused by the pre-flight below. The
# thresholds are RETUNED for 24 GB RAM / 6 GB VRAM (the fork's rig launcher
# was built for 32 GB / RTX 4080): run132 at t=120 s had commit_total
# 38,133 MB against a 42,745 MB limit (free ~4.6 GB) with phys_avail
# 1,418 MB, so free commit under 8 GB means something else is already
# holding the commit the run needs (refuse), and under 12 GB is a warning.
# Pipeline workers scale with free commit (fork: 4 under 32 GB free, 2
# under 26 GB — retuned: 4/8 at >=16 GB free, 3/6 at 12-16 GB, 2/4 below
# 12 GB), mapped onto LEONIDA_COMPUTE_COMPILE_WORKERS /
# LEONIDA_GRAPHICS_COMPILE_WORKERS. An operator-set value is never scaled.
$memPerf = Get-CimInstance Win32_PerfFormattedData_PerfOS_Memory
$freeCommitMB = [math]::Round(($memPerf.CommitLimit - $memPerf.CommittedBytes) / 1MB)
$commitLimitMB = [math]::Round($memPerf.CommitLimit / 1MB)
$ramMB = [math]::Round((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1MB)
if (-not [Environment]::GetEnvironmentVariable("LEONIDA_COMPUTE_COMPILE_WORKERS")) {
    if ($freeCommitMB -ge 16384) { $defaults["LEONIDA_COMPUTE_COMPILE_WORKERS"] = "4" }
    elseif ($freeCommitMB -ge 12288) { $defaults["LEONIDA_COMPUTE_COMPILE_WORKERS"] = "3" }
    else { $defaults["LEONIDA_COMPUTE_COMPILE_WORKERS"] = "2" }
}
if (-not [Environment]::GetEnvironmentVariable("LEONIDA_GRAPHICS_COMPILE_WORKERS")) {
    if ($freeCommitMB -ge 16384) { $defaults["LEONIDA_GRAPHICS_COMPILE_WORKERS"] = "8" }
    elseif ($freeCommitMB -ge 12288) { $defaults["LEONIDA_GRAPHICS_COMPILE_WORKERS"] = "6" }
    else { $defaults["LEONIDA_GRAPHICS_COMPILE_WORKERS"] = "4" }
}
Write-Output ("[boot] preflight: free commit {0} MB, commit limit {1} MB, RAM {2} MB; compile workers compute={3} graphics={4}" -f $freeCommitMB, $commitLimitMB, $ramMB, $defaults["LEONIDA_COMPUTE_COMPILE_WORKERS"], $defaults["LEONIDA_GRAPHICS_COMPILE_WORKERS"])
# --- end round3 cluster E ---
foreach ($k in $defaults.Keys) {
    $cur = [Environment]::GetEnvironmentVariable($k)
    # --- round3 cluster E: saved settings win over shell env and defaults ---
    if ($settingsFile.Contains($k)) { $bootEnv[$k] = $settingsFile[$k] }
    elseif ($cur) { $bootEnv[$k] = $cur } else { $bootEnv[$k] = $defaults[$k] }
    # --- end round3 cluster E ---
}
foreach ($k in $perRun.Keys) { $bootEnv[$k] = $perRun[$k] }
# Other LEONIDA_* switches already set in this shell are passed through as they are; they are listed below.
foreach ($item in (Get-ChildItem Env: | Where-Object { $_.Name -like "LEONIDA_*" })) {
    if (-not $bootEnv.Contains($item.Name)) { $bootEnv[$item.Name] = $item.Value }
}
# --- round3 cluster E: settings-file keys that are not boot.ps1 defaults ---
foreach ($k in $settingsFile.Keys) {
    if (-not $bootEnv.Contains($k)) { $bootEnv[$k] = $settingsFile[$k] }
}
# --- end round3 cluster E ---
foreach ($k in $SetEnv.Keys) { $bootEnv[[string]$k] = [string]$SetEnv[$k] }
foreach ($pair in $EnvPairs) {
    if ($pair -notmatch '^([A-Za-z_][A-Za-z0-9_]*)=(.*)$') { throw "not a parameter and not KEY=VALUE: '$pair' (Get-Help $PSCommandPath -Full)" }
    $bootEnv[$Matches[1]] = $Matches[2]
}
if ($bootEnv["LEONIDA_CAPTURE"]) { $Capture = $bootEnv["LEONIDA_CAPTURE"] }

$gameArgs = @("--run", $Exe, "--game-dir", $GameDir, "--overlay", $Overlay, "--trace", $TraceFile)
if (-not $NoD3D12Trace) { $gameArgs += "--trace-d3d12" }
$gameArgs += $ExtraArgs
$argLine = ($gameArgs | ForEach-Object { ConvertTo-ProcessArgument ([string]$_) }) -join " "

if (-not $DigestOnly) {
    Write-Output "[boot] $Name  ${Seconds}s  repo $RepoRoot"
    Write-Output "[boot] gta6rt  $Runtime"
    Write-Output "[boot] out     $OutDir"
    foreach ($k in $bootEnv.Keys) { if ($bootEnv[$k] -ne "") { Write-Output ("[boot] env     {0}={1}" -f $k, $bootEnv[$k]) } }
    Write-Output "[boot] command $(ConvertTo-ProcessArgument $Runtime) $argLine"
}

if ($DigestOnly) {
    if (-not (Test-Path -LiteralPath $LogFile)) { Write-Output "[boot] no $LogFile to digest"; exit 2 }
    $problems.Clear()
}
if ($problems.Count) {
    foreach ($p in $problems) { Write-Output "[boot] problem: $p" }
    if (-not $DryRun) { exit 2 }
}
if ($DryRun) { Write-Output "[boot] dry run: nothing launched"; exit $(if ($problems.Count) { 2 } else { 0 }) }

$verdict = "digest of an earlier run (-DigestOnly)"
$exitCode = 0
# --- round3 cluster E: rig-launcher pre-flight (retuned for 24 GB / 6 GB) ---
# Fork: Play-MyRig.cmd / docs/rig-launcher.md / scripts/watch-rig.ps1.
# Thresholds are RETUNED (fork: 32 GB RAM / RTX 4080; Pink: 24 GB / 6 GB,
# 5,233 MB effective). The math is in research/cluster_E_report.md §5.
if (-not $DigestOnly) {
    # Stale processes holding memory: refuse, do not wait. (The mutex lock
    # below still guards the race where a second boot starts at the same time.)
    $stale = Get-Process -Name gta6rt -ErrorAction SilentlyContinue
    if ($stale) {
        foreach ($p in $stale) {
            Write-Output ("[boot] preflight: refusing: gta6rt still running (PID {0}, started {1}) — end it first; a stale process holds memory the run needs" -f $p.Id, $p.StartTime)
        }
        exit 2
    }
    # Free commit (computed above, before the env merge).
    if ($freeCommitMB -lt 8192) {
        Write-Output ("[boot] preflight: refusing: free commit {0} MB (< 8 GB) — something else holds the commit this run needs; free it and retry" -f $freeCommitMB)
        exit 2
    } elseif ($freeCommitMB -lt 12288) {
        Write-Warning ("[boot] preflight: free commit {0} MB (< 12 GB) — tight for a 24 GB machine; the run may throttle uploads" -f $freeCommitMB)
    }
    # Page file: recommend a commit limit of RAM + 24 GB (48 GB on this
    # machine: run132 commit_total 38.1 GB + OS ~4 GB + world-load growth
    # ~6 GB). The fork recommends RAM + 32 GB (64 GB on a 32 GB machine);
    # run132's 62,393 MB commit-peak figure exceeds its own 42,745 MB limit
    # and is unexplained, so it is NOT sized to. Changing the page file is
    # the operator's call (sysdm.cpl, then a restart) — this only recommends.
    $wantedCommitMB = $ramMB + 24576
    if ($commitLimitMB -lt $wantedCommitMB) {
        Write-Warning ("[boot] preflight: commit limit {0} MB is below the recommended RAM + 24 GB ({1} MB on this machine); consider a page file that puts the commit limit there (sysdm.cpl, then restart)" -f $commitLimitMB, $wantedCommitMB)
    }
    # RPF magic: every .rpf must start with 9FPR (scripts/check_rpf_magic.py,
    # same rule as make_game.py intake). A zero-filled archive stops the
    # title's package mounts at +0x2237178/+0x2237320.
    if ($GameDir) {
        $py = @(Resolve-Python $Python)
        if ($py.Count) {
            $pyArgs = @()
            if ($py.Count -gt 1) { $pyArgs += $py[1..($py.Count - 1)] }
            $pyArgs += @("-I", (Join-Path $RepoRoot "scripts\check_rpf_magic.py"), $GameDir)
            & $py[0] @pyArgs
            if ($LASTEXITCODE -ne 0) {
                Write-Output "[boot] preflight: refusing: RPF-magic check failed (see above)"
                exit 2
            }
        } else {
            Write-Warning "[boot] preflight: no python found — RPF-magic check skipped (make_game.py intake still checks it)"
        }
    }
    # Shader preload, once per version+driver: the marker lives in the
    # pipeline cache dir and names the shader library + driver version. A
    # missing marker only warns — precompiling takes minutes and must not
    # block a game launch; run --precompile-pipelines once, then re-run.
    $cacheDir = $bootEnv["LEONIDA_PIPELINE_CACHE_DIR"]
    if ($cacheDir -and $Shaders) {
        $driver = ""
        $nvsmi = Get-Command nvidia-smi -ErrorAction SilentlyContinue
        if ($nvsmi) { $driver = (& $nvsmi.Source --query-gpu=driver_version --format=csv,noheader 2>$null | Select-Object -First 1).Trim() }
        $shaderLeaf = (Split-Path $Shaders -Leaf) -replace '[^A-Za-z0-9._-]', '_'
        $marker = Join-Path $cacheDir ("preload-{0}-{1}.txt" -f $shaderLeaf, ($driver -replace '[^A-Za-z0-9._-]', '_'))
        if (-not (Test-Path -LiteralPath $marker -PathType Leaf)) {
            Write-Warning "[boot] preflight: no shader preload marker for this version+driver ($marker) — run --precompile-pipelines once before a measurement run"
        }
    }
}
# --- end round3 cluster E ---
if (-not $DigestOnly) {

    # --------------------------------------------------------------------------------------------- the lock

    $mutex = New-Object System.Threading.Mutex($false, "Local\LeonidaGameBoot")
    $owned = $false
    $saved = @{}
    $exitCode = 0
    try {
        $deadline = (Get-Date).AddSeconds($LockWaitSeconds)
        $said = $false
        while (-not $owned) {
            try { $owned = $mutex.WaitOne(5000) } catch [System.Threading.AbandonedMutexException] { $owned = $true }
            if ($owned -and (Get-Process -Name gta6rt -ErrorAction SilentlyContinue | Where-Object { $_.Id -ne 7000 })) {
                # A game started by hand or by another script that does not take this lock: wait for it too.
                $mutex.ReleaseMutex(); $owned = $false; Start-Sleep -Seconds 5
            }
            if (-not $owned) {
                if (-not $said) { Write-Output "[boot] waiting: another game process is running (one at a time)"; $said = $true }
                if ((Get-Date) -gt $deadline) { Write-Output "[boot] gave up waiting after $LockWaitSeconds s"; exit 3 }
            }
        }

        foreach ($d in @($OutDir, $Overlay)) { New-Item -ItemType Directory -Force -Path $d | Out-Null }
        if ($bootEnv["LEONIDA_PIPELINE_CACHE_DIR"]) {
            New-Item -ItemType Directory -Force -Path $bootEnv["LEONIDA_PIPELINE_CACHE_DIR"] | Out-Null
        }
        if ($bootEnv["LEONIDA_CAPTURE"]) {
            # A capture folder reused by the same -Name: drop the earlier run's frames and index, nothing else.
            New-Item -ItemType Directory -Force -Path $Capture | Out-Null
            Get-ChildItem -LiteralPath $Capture -File | Where-Object { $_.Name -like "frame_*.ppm" -or $_.Name -like "*index.txt" } |
                Remove-Item -Force -Confirm:$false
        }
        foreach ($f in @($LogFile, $StdoutFile, $TraceFile, $SummaryFile, $DigestFile)) {
            if (Test-Path -LiteralPath $f) { Remove-Item -LiteralPath $f -Force -Confirm:$false }
        }

        foreach ($k in $bootEnv.Keys) {
            $saved[$k] = [Environment]::GetEnvironmentVariable($k)
            $v = $bootEnv[$k]; if ($v -eq "") { $v = $null }
            [Environment]::SetEnvironmentVariable($k, $v)
        }

        # ------------------------------------------------------------------------------------------- the boot
        $started = Get-Date
        $proc = Start-Process -FilePath $Runtime -ArgumentList $argLine -WorkingDirectory $RepoRoot -NoNewWindow -PassThru `
            -RedirectStandardError $LogFile -RedirectStandardOutput $StdoutFile
        $handle = $proc.Handle   # keeps the exit code readable after the process ends
        # --- round3 cluster E: borderless fullscreen 15 s after first present ---
        # Fork: borderless fullscreen 15 s after first presented frames. A
        # watcher job polls the log for the first "PresentX ... ok", waits
        # 15 s, then strips the window chrome (WS_CAPTION/WS_THICKFRAME) and
        # moves the window to the primary monitor's bounds. No runtime flag
        # exists for this; the job is the whole mechanism.
        $fsJob = $null
        if ($BorderlessFullscreen) {
            $fsJob = Start-Job -ArgumentList $proc.Id, $LogFile -ScriptBlock {
                param([int]$Pid, [string]$Log)
                $deadline = (Get-Date).AddMinutes(10)
                $presented = $false
                while (-not $presented -and (Get-Date) -lt $deadline) {
                    Start-Sleep -Seconds 2
                    if (Test-Path -LiteralPath $Log) {
                        $presented = Select-String -LiteralPath $Log -Pattern 'XboxPresentation::PresentX' -SimpleMatch -ErrorAction SilentlyContinue |
                            Where-Object { $_.Line.EndsWith(' ok') } | Select-Object -First 1
                    }
                    if (-not (Get-Process -Id $Pid -ErrorAction SilentlyContinue)) { return }
                }
                if (-not $presented) { return }
                Start-Sleep -Seconds 15
                $proc = Get-Process -Id $Pid -ErrorAction SilentlyContinue
                if (-not $proc -or -not $proc.MainWindowHandle) { return }
                Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class Win32Fs {
    [DllImport("user32.dll")] public static extern int GetWindowLong(IntPtr hWnd, int nIndex);
    [DllImport("user32.dll")] public static extern int SetWindowLong(IntPtr hWnd, int nIndex, int dwNewLong);
    [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr hWnd, IntPtr hWndInsertAfter, int X, int Y, int cx, int cy, uint uFlags);
    [DllImport("user32.dll")] public static extern bool GetMonitorInfo(IntPtr hMonitor, ref MONITORINFO lpmi);
    [DllImport("user32.dll")] public static extern IntPtr MonitorFromWindow(IntPtr hwnd, uint dwFlags);
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Auto)]
    public struct MONITORINFO { public int cbSize; public RECT rcMonitor; public RECT rcWork; public uint dwFlags; }
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left; public int Top; public int Right; public int Bottom; }
}
'@
                $hwnd = $proc.MainWindowHandle
                $style = [Win32Fs]::GetWindowLong($hwnd, -16)  # GWL_STYLE
                $style = $style -band (-bnot 0x00C00000) -band (-bnot 0x00040000)  # strip WS_CAPTION | WS_THICKFRAME
                [void][Win32Fs]::SetWindowLong($hwnd, -16, $style)
                $mi = New-Object Win32Fs+MONITORINFO; $mi.cbSize = [System.Runtime.InteropServices.Marshal]::SizeOf($mi)
                $mon = [Win32Fs]::MonitorFromWindow($hwnd, 1)
                if ([Win32Fs]::GetMonitorInfo($mon, [ref]$mi)) {
                    $r = $mi.rcMonitor
                    [void][Win32Fs]::SetWindowPos($hwnd, [IntPtr]::Zero, $r.Left, $r.Top, $r.Right - $r.Left, $r.Bottom - $r.Top, 0x0040)  # SWP_SHOWWINDOW
                }
            }
        }
        # --- end round3 cluster E ---
        $stopped = $false
        if (-not $proc.WaitForExit($Seconds * 1000)) {
            $stopped = $true
            try { Stop-Process -Id $proc.Id -Force -Confirm:$false } catch { }
            [void]$proc.WaitForExit(20000)
        }
        $ran = [int]((Get-Date) - $started).TotalSeconds
        $rc = $null
        try { $rc = $proc.ExitCode } catch { }
        if ($stopped) { $verdict = "ran its full time limit ($ran s), stopped"; $exitCode = 0 }
        elseif ($rc -eq $null) { $verdict = "exited by itself after $ran s, exit code unknown"; $exitCode = 1 }
        else { $verdict = ("exited by itself after {0} s, exit code {1} (0x{2:x8})" -f $ran, $rc, ([int64]$rc -band 0xffffffffL)); $exitCode = [int]$rc }
        # --- round3 cluster E: stop the fullscreen watcher with the run ---
        if ($fsJob) { try { Stop-Job $fsJob -ErrorAction SilentlyContinue; Remove-Job $fsJob -Force -ErrorAction SilentlyContinue } catch { } }
        # --- end round3 cluster E ---
    } finally {
        foreach ($k in $saved.Keys) { [Environment]::SetEnvironmentVariable($k, $saved[$k]) }
        if ($owned) { $mutex.ReleaseMutex() }
        $mutex.Dispose()
    }
}

# -------------------------------------------------------------------------------------------- the digest

$py = @(Resolve-Python $Python)
if ($py.Count) {
    $pyArgs = @()
    if ($py.Count -gt 1) { $pyArgs += $py[1..($py.Count - 1)] }
    $pyArgs += @("-I", (Join-Path $RepoRoot "tools\boot_trace.py"), $TraceFile, "--d3d12", $LogFile)
    # Windows PowerShell 5.1 turns a native program's stderr into error records; with "Stop" that would end the script.
    $ErrorActionPreference = "Continue"
    & $py[0] @pyArgs 2>&1 | ForEach-Object { "$_" } | Out-File -FilePath $SummaryFile -Encoding utf8
    $ErrorActionPreference = "Stop"
} else {
    "no python found for tools/boot_trace.py" | Out-File -FilePath $SummaryFile -Encoding utf8
}

$peekRx = [regex]'\[rt\] peek t=(\d+)s:(.*)$'
$valRx = [regex]'0x([0-9a-f]+)=([0-9a-f?]+)'
$states = New-Object System.Collections.Generic.List[string]
$lastPeek = ""; $prevPair = ""
$presentOk = 0; $presentFailed = 0; $presses = 0
$shaderLine = ""; $faults = New-Object System.Collections.Generic.List[string]
$wrapped = 0
function Get-SharedFileLines {
    param([string]$Path)
    $lines = New-Object System.Collections.Generic.List[string]
    if (Test-Path -LiteralPath $Path -PathType Leaf) {
        $fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
        $sr = New-Object System.IO.StreamReader($fs, [System.Text.Encoding]::UTF8)
        try {
            while (($l = $sr.ReadLine()) -ne $null) { $lines.Add($l) }
        } finally {
            $sr.Dispose()
            $fs.Dispose()
        }
    }
    return $lines
}

if (Test-Path -LiteralPath $LogFile) {
    foreach ($line in (Get-SharedFileLines $LogFile)) {
        if ($line.Contains("XboxPresentation::PresentX")) {
            if ($line.EndsWith(" ok")) { $presentOk++ } elseif ($line.EndsWith(" failed")) { $presentFailed++ }
            continue
        }
        if ($line.Contains("[rt] peek t=")) {
            $m = $peekRx.Match($line)
            if ($m.Success) {
                $lastPeek = $line.Substring($line.IndexOf("[rt] peek"))
                $game = "?"; $session = "?"
                foreach ($v in $valRx.Matches($m.Groups[2].Value)) {
                    $rva = $v.Groups[1].Value; $val = $v.Groups[2].Value
                    if ($gameStateRva -and $rva -eq $gameStateRva) { $game = $val }
                    elseif ($sessionStateRva -and $rva -eq $sessionStateRva -and $val -ne "?") {
                        $low = $val.PadLeft(16, '0').Substring(8).TrimStart('0')   # the session state is the low dword
                        $session = $(if ($low) { $low } else { "0" })
                    }
                }
                $pair = "game=$game session=$session"
                if ($pair -ne $prevPair) { $states.Add("t=$($m.Groups[1].Value)s $pair"); $prevPair = $pair }
            }
            continue
        }
        if ($line.Contains("[rt] gameinput: press ")) {
            # Buttons only: with the keyboard pad, mouse movement is logged as right-stick presses (rsup, rsdown...).
            if ($line -notmatch 'gameinput: press [lr]s') { $presses++ }
            continue
        }
        if ($line.Contains("[rt] device-fault:") -and -not $line.Contains("device-fault: enabled")) { if ($faults.Count -lt 8) { $faults.Add($line.Trim()) }; continue }
        if ($line.Contains("VK_ERROR_DEVICE_LOST") -and $faults.Count -lt 8) { $faults.Add($line.Trim()); continue }
        if (-not $shaderLine -and $line.Contains(" translated shaders (")) { $shaderLine = $line.Substring([Math]::Max(0, $line.IndexOf("[rt]"))).Trim() }
        if ($line.Contains("wrapped V#")) { $wrapped++ }
    }
}

$capText = "no captures"
$capIndex = Join-Path $Capture "index.txt"
if (Test-Path -LiteralPath $capIndex) {
    $frames = 0; $nonBlack = 0; $last = ""; $maxSum = -1.0; $maxText = ""
    $meanRx = [regex]'mean rgb ([0-9.]+) ([0-9.]+) ([0-9.]+)'
    foreach ($line in (Get-SharedFileLines $capIndex)) {
        $m = $meanRx.Match($line)
        if (-not $m.Success) { continue }
        $frames++
        $r = [double]::Parse($m.Groups[1].Value, [Globalization.CultureInfo]::InvariantCulture)
        $g = [double]::Parse($m.Groups[2].Value, [Globalization.CultureInfo]::InvariantCulture)
        $b = [double]::Parse($m.Groups[3].Value, [Globalization.CultureInfo]::InvariantCulture)
        $sum = $r + $g + $b
        if ($sum -gt 0) { $nonBlack++ }
        $last = "$($m.Groups[1].Value) $($m.Groups[2].Value) $($m.Groups[3].Value)"
        if ($sum -gt $maxSum) { $maxSum = $sum; $maxText = $last }
    }
    $capText = "$frames captured, $nonBlack non-black; last mean rgb $last; brightest $maxText"
}

$digest = New-Object System.Collections.Generic.List[string]
$digest.Add("== boot ${Name}: $verdict")
$digest.Add("shaders:  $(if ($shaderLine) { $shaderLine } else { 'no translated-shaders line (Vulkan device not reached?)' })")
$digest.Add("states:   $(if ($states.Count) { $states -join ' | ' } else { 'no peek lines' })")
$digest.Add("presents: PresentX ok $presentOk, failed $presentFailed")
$digest.Add("input:    $presses presses logged")
$digest.Add("faults:   $(if ($faults.Count) { $faults.Count.ToString() + ' device-fault lines' } else { 'none' })")
foreach ($f in $faults) { $digest.Add("          $f") }
if ($wrapped) { $digest.Add("wrapped:  $wrapped lines mention wrapped V#s") }
$digest.Add("frames:   $capText")
$digest.Add("files:    $LogFile, $TraceFile, $SummaryFile")
$digest | Out-File -FilePath $DigestFile -Encoding utf8
# --- round3 cluster E: per-run summary + pink-runs.csv ---
# One line per run, so setting changes are measured, not guessed: the
# settings hash covers the whole effective env (sorted KEY=VALUE, SHA-256,
# first 12 hex chars), so two runs with different settings never share a
# hash and two runs with the same settings do. scripts/compare-runs.py
# reads this file with --csv. The run is skipped for -DigestOnly (it would
# double-count the earlier run).
if (-not $DigestOnly) {
    $settingsText = (($bootEnv.Keys | Sort-Object) | ForEach-Object { "$_=$($bootEnv[$_])" }) -join ";"
    $sha = [System.Security.Cryptography.SHA256]::Create()
    $settingsHash = ([System.BitConverter]::ToString($sha.ComputeHash([System.Text.Encoding]::UTF8.GetBytes($settingsText))).Replace("-", "").ToLowerInvariant()).Substring(0, 12)
    $sha.Dispose()
    if ($null -eq $frames) { $frames = 0 }
    if ($null -eq $nonBlack) { $nonBlack = 0 }
    $runsCsv = Join-Path $OutDir "pink-runs.csv"
    if (-not (Test-Path -LiteralPath $runsCsv)) {
        "name,utc,seconds,exit_code,presents_ok,presents_failed,captured_frames,nonblack_frames,settings_hash,log" | Out-File -FilePath $runsCsv -Encoding utf8
    }
    $csvLine = ('"{0}","{1}",{2},{3},{4},{5},{6},{7},{8},"{9}"' -f $Name, (Get-Date).ToUniversalTime().ToString("o"), $ran, $exitCode, $presentOk, $presentFailed, $frames, $nonBlack, $settingsHash, $LogFile)
    Add-Content -LiteralPath $runsCsv -Value $csvLine -Encoding utf8
    Write-Output "[boot] run summary: $Name exit $exitCode, presents ok $presentOk failed $presentFailed, captures $frames ($nonBlack non-black), settings $settingsHash"
}
# --- end round3 cluster E ---
$digest
if ($SummaryLines -gt 0 -and (Test-Path -LiteralPath $SummaryFile)) {
    Write-Output "-- boot_trace.py (first $SummaryLines lines of $SummaryFile)"
    Get-Content -LiteralPath $SummaryFile -TotalCount $SummaryLines
}
exit $exitCode
