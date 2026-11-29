# Fetches the AMD files FSR 3 frame generation needs from AMD's own GitHub into
# amd-sdk\FidelityFX\bin\x64 here (git-ignored), where the FG loader looks for them. They are
# AMD's, under AMD's licences (saved beside them: read them); this repository does not and may
# not carry them, so each person gets them from AMD directly. get-fidelityfx-sdk.cmd in this folder
# runs this. Nothing of AMD's is needed to build the runtime: the files are loaded when the game runs.
#
# What is fetched: FidelityFX SDK 2.4.0 ("Redstone", tag v2.4.0, pinned commit
# 7539ae8b6568ad29ed78a753404351daf3b5cca7), the three signed Vulkan effect DLLs, downloaded raw
# from Kits/FidelityFX/signedbin/ in the repo (about 73 MB total). The loader DLL resolves the
# frame-generation DLL (and the upscaler DLL, for the FSR upscaler behind FG when DLSS is not
# the upscaler). Each DLL is checked two ways before it is kept: an Authenticode signature from
# AMD, and a SHA-256 against the pinned hashes below. The hashes were MEASURED from the pinned
# commit's raw download on 2026-11-29 (see docs/fsr_fg.md section 1) -- AMD publishes no hashes
# for these files, so the Authenticode signature is the authenticity check and the SHA-256 is
# the exact-version check. If AMD re-ships the tag (or the commit moves), the hashes will
# mismatch and the fetch will refuse the files rather than silently accept different bytes:
# update the pins from a fresh measured download and record the date, or bump $SdkTag.
#
# Distribution note: NO AMD statement requires the end user to fetch the DLLs -- shipping the
# pre-built, signed AMD DLLs is the documented path ("Use of pre-built, signed AMD FSR API
# DLLs is required", GPUOpen). Pink still does NOT vendor them in the repo: the fetcher is how
# a person gets them, and at runtime they live beside the exe (copy the three DLLs there from
# amd-sdk\FidelityFX\bin\x64 when packaging a run). Never committed.
#
# The first run asks before downloading (pass -Accept to skip the ask, e.g. from a script).
param(
    [string]$SdkTag = 'v2.4.0',
    [string]$SdkCommit = '7539ae8b6568ad29ed78a753404351daf3b5cca7',
    # Another folder for them than amd-sdk here.
    [string]$To = '',
    # Skip the prompt below (only for scripts; a person running this by hand is asked first).
    [switch]$Accept,
    # Skip the signature check below (only if AMD's files fail it for a reason you have looked into).
    [switch]$SkipSignatureCheck,
    # Re-fetch even when the DLLs are already there (re-verifies them).
    [switch]$Force
)
$ProgressPreference = 'SilentlyContinue'   # Invoke-WebRequest's progress bar makes it many times slower
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
$sdk = if ($To) { $To } else { Join-Path (Resolve-Path (Join-Path $PSScriptRoot '..')).Path 'amd-sdk' }
$ffx = Join-Path $sdk 'FidelityFX'
$bin = Join-Path $ffx 'bin\x64'
# What is loaded when the game runs: the loader, the frame-generation effect, the upscaler effect.
$dlls = 'amd_fidelityfx_loader_vk.dll', 'amd_fidelityfx_framegeneration_vk.dll', 'amd_fidelityfx_upscaler_vk.dll'
# SHA-256 of each DLL at the pinned commit, measured 2026-11-29. NOT vendor-published: see the
# header comment. A mismatch deletes the file and fails the fetch.
$sha256 = @{
    'amd_fidelityfx_loader_vk.dll'          = '38a56a01fb3565c0757d9f5c1e4e69de4b65e5f2e5769b323b200dc1f142bab9'
    'amd_fidelityfx_framegeneration_vk.dll' = 'd002dabff8c5e71eaa715fc99438cd4dc81230262a7897b16bc402efec3498b4'
    'amd_fidelityfx_upscaler_vk.dll'        = '4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7'
}

# One file from a URL, with curl's progress line where Windows has curl (it has since Windows 10 1803).
function Get-File([string]$Url, [string]$To) {
    New-Item -ItemType Directory -Force (Split-Path $To) | Out-Null
    $part = "$To.part"
    if (Get-Command curl.exe -ErrorAction SilentlyContinue) {
        & curl.exe --location --fail --silent --show-error --progress-bar --output $part $Url
        if ($LASTEXITCODE -ne 0) { Remove-Item $part -ErrorAction SilentlyContinue; throw "could not get $Url" }
    } else {
        Invoke-WebRequest -Uri $Url -OutFile $part -UseBasicParsing -ErrorAction Stop
    }
    Move-Item $part $To -Force
}

# These DLLs are loaded into the game's process, so each one must carry a valid Authenticode signature
# from AMD before it is kept. A file that fails is deleted, so a bad download is never used by accident.
function Assert-AmdSigned([string[]]$Names) {
    if ($SkipSignatureCheck) { Write-Host '  signature check skipped (-SkipSignatureCheck)'; return }
    $bad = @()
    foreach ($n in $Names) {
        $f = Join-Path $bin $n
        if (-not (Test-Path $f)) { continue }
        $sig = Get-AuthenticodeSignature -FilePath $f
        $who = if ($sig.SignerCertificate) { $sig.SignerCertificate.Subject } else { '' }
        if ($sig.Status -ne 'Valid' -or $who -notmatch 'Advanced Micro Devices') {
            $bad += "$n ($($sig.Status)$(if ($who) { ', ' + $who }))"
            Remove-Item $f -Force -ErrorAction SilentlyContinue
        }
    }
    if ($bad) { throw "Not signed by AMD, removed: $($bad -join '; '). Run again, or see -SkipSignatureCheck." }
    Write-Host '  signatures: all valid, signed by AMD'
}

# Each DLL must also hash to the pinned SHA-256 for the pinned commit (see the header comment).
# A file that mismatches is deleted, so a different build is never used by accident.
function Assert-Sha256([string[]]$Names) {
    $bad = @()
    foreach ($n in $Names) {
        $f = Join-Path $bin $n
        if (-not (Test-Path $f)) { continue }
        $want = $sha256[$n]
        if (-not $want) { throw "No pinned SHA-256 for $n -- add one before trusting it." }
        $got = (Get-FileHash -Path $f -Algorithm SHA256).Hash
        if ($got -ne $want) {
            $bad += "$n (got $got, want $want)"
            Remove-Item $f -Force -ErrorAction SilentlyContinue
        }
    }
    if ($bad) { throw "SHA-256 mismatch, removed: $($bad -join '; '). The commit may have moved; see docs/fsr_fg.md section 1." }
    Write-Host '  SHA-256: all match the pinned hashes for this commit'
}

Write-Host "AMD FidelityFX SDK $SdkTag with FSR 3 frame generation (Vulkan), from github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK (about 73 MB):"
$missing = @($dlls | Where-Object { -not (Test-Path (Join-Path $bin $_)) })
if (-not $missing -and -not $Force) {
    Write-Host "  all there already: $bin"
} else {
    if (-not $Accept) {
        Write-Host '  This downloads about 73 MB of AMD DLLs'
        Write-Host "  from github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK into $bin (git-ignored, outside the repo)."
        try {
            $answer = Read-Host '  Download them now? [Y]es / [N]o (Enter = yes)'
        } catch {
            throw 'No answer (stdin is not a console). Re-run with -Accept to download without asking.'
        }
        if ($answer -match '^[nN]') { throw 'Declined. Run again with -Accept when you want the SDK.' }
    }
    $base = "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/$SdkCommit/Kits/FidelityFX/signedbin"
    foreach ($n in $dlls) {
        Get-File "$base/$n" (Join-Path $bin $n)
        Write-Host ("  {0}  {1:N1} MB" -f $n, ((Get-Item (Join-Path $bin $n)).Length / 1MB))
    }
    # The licence, beside the DLLs. Best effort: the fetch fails only on the DLLs.
    try { Get-File "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/$SdkCommit/LICENSE.md" (Join-Path $ffx 'LICENSE.md') }
    catch { Write-Host '  (LICENSE.md not fetched; read it at github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK)' }
}
Assert-AmdSigned $dlls
Assert-Sha256 $dlls
$still = @($dlls | Where-Object { -not (Test-Path (Join-Path $bin $_)) })
if ($still) { throw "Not there after all: $($still -join ', ')" }
Write-Host "  licence: $(Join-Path $ffx 'LICENSE.md') (FidelityFX SDK, MIT)"
Write-Host ''
Write-Host 'Done. Copy the three DLLs beside the exe when packaging a run; they are used from the next start.'
