# Fetches the NVIDIA files DLSS Super Resolution needs (about 70 MB) from NVIDIA's own GitHub into
# nvidia-sdk\Streamline\bin\x64 here (git-ignored), where the DLSS loader looks for them. They are
# NVIDIA's, under NVIDIA's licences (saved beside them: read them); this repository does not and may
# not carry them, so each person gets them from NVIDIA directly. get-streamline-sdk.cmd in this folder
# runs this. Nothing of NVIDIA's is needed to build the runtime: the files are loaded when the game runs.
#
# What is fetched: Streamline 2.14.16 (the latest release on 2026-11-29), range-extracted from the
# release zip so only the needed DLLs and licences come down (~70 MB, not the whole 263 MB zip).
# Each DLL is checked two ways before it is kept: an Authenticode signature from NVIDIA, and a SHA-256
# against the pinned hashes below. The hashes are SELF-MEASURED from the 2.14.16 release zip on
# 2026-11-29 (see docs/dlss.md section 6) -- NVIDIA publishes no hashes for these files, so the
# Authenticode signature is the authenticity check and the SHA-256 is the exact-version check. If
# NVIDIA ships a new 2.14.16 zip (or the tag moves), the hashes will mismatch and the fetch will
# refuse the files rather than silently accept different bytes: update the pins from a fresh
# measured download and record the date, or bump $StreamlineTag.
#
# The first run asks before downloading (pass -Accept to skip the ask, e.g. from a script).
param(
    [string]$StreamlineTag = 'v2.14.16',
    # Another folder for them than nvidia-sdk here.
    [string]$To = '',
    # Skip the prompt below (only for scripts; a person running this by hand is asked first).
    [switch]$Accept,
    # Skip the signature check below (only if NVIDIA's files fail it for a reason you have looked into).
    [switch]$SkipSignatureCheck,
    # Re-fetch even when the DLLs are already there (re-verifies them).
    [switch]$Force
)
$ProgressPreference = 'SilentlyContinue'   # Invoke-WebRequest's progress bar makes it many times slower
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
$sdk = if ($To) { $To } else { Join-Path (Resolve-Path (Join-Path $PSScriptRoot '..')).Path 'nvidia-sdk' }
$sl = Join-Path $sdk 'Streamline'
$bin = Join-Path $sl 'bin\x64'
# What is loaded when the game runs: Streamline's interposer and plugins, DLSS and the frame generation model.
$dlls = 'sl.interposer.dll', 'sl.common.dll', 'sl.dlss.dll', 'sl.dlss_g.dll', 'sl.reflex.dll', 'sl.pcl.dll', 'nvngx_dlss.dll', 'nvngx_dlssg.dll'
# SHA-256 of each DLL in the v2.14.16 release zip, measured 2026-11-29. NOT vendor-published: see the
# header comment. A mismatch deletes the file and fails the fetch.
$sha256 = @{
    'sl.interposer.dll' = 'b1d7395aebd7b9722841d64dcf7433680020b6a8e421f851c16d5ba0c2182edf'
    'sl.common.dll'     = '38eea3b4209afc455636ea372b5933d65fcc13becec6c84d101dcfc4d8648f75'
    'sl.dlss.dll'       = '18871eea87c90345da97d8109faa81ea7d5840e8d99b51b55b0e46cfa177f84e'
    'sl.dlss_g.dll'     = '3ed9538df724993bea8a050195a6a78b9c8c8a566d5b05ade477aab3c390e90f'
    'sl.reflex.dll'     = '443577e869352436ff7ec8f4d9c90418d3e95368436ce219261e0f4f07a38122'
    'sl.pcl.dll'        = '5698c38e722318681f215c9fe68e45b9bedd51378acc699d8eee26e961e57770'
    'nvngx_dlss.dll'    = 'd00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e'
    'nvngx_dlssg.dll'   = '8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7'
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

# Bytes first..last of a URL.
function Get-Range([string]$Url, [long]$First, [long]$Last) {
    $q = [Net.HttpWebRequest]::Create($Url)
    $q.UserAgent = 'get-streamline-sdk'
    $q.AddRange($First, $Last)
    $r = $q.GetResponse()
    try {
        if ([int]$r.StatusCode -ne 206) { throw 'the server does not give parts of the file' }
        $m = New-Object IO.MemoryStream
        $r.GetResponseStream().CopyTo($m)
        , $m.ToArray()
    } finally { $r.Close() }
}

# Takes the named files out of a zip on a server without downloading the whole zip: its directory is at
# its end, and each file in it can be asked for by its place. $Want: a regex on the paths in the zip.
# Each goes into $Into under the part of its path after the SDK's top folder.
function Get-FromZip([string]$Url, [string]$Want, [string]$Into) {
    # Where the file really is (the download address redirects), and how long it is.
    $h = [Net.HttpWebRequest]::Create($Url); $h.Method = 'HEAD'; $h.UserAgent = 'get-streamline-sdk'
    $r = $h.GetResponse(); $real = $r.ResponseUri.AbsoluteUri; $length = $r.ContentLength; $r.Close()
    $tailLen = [Math]::Min($length, 2MB)
    $tail = Get-Range $real ($length - $tailLen) ($length - 1)
    $end = -1
    for ($i = $tail.Length - 22; $i -ge 0; $i--) {
        if ($tail[$i] -eq 0x50 -and $tail[$i + 1] -eq 0x4b -and $tail[$i + 2] -eq 5 -and $tail[$i + 3] -eq 6) { $end = $i; break }
    }
    if ($end -lt 0) { throw 'no zip directory found' }
    $dirSize = [BitConverter]::ToUInt32($tail, $end + 12)
    $dirAt = [BitConverter]::ToUInt32($tail, $end + 16)
    if ($dirAt -eq [uint32]::MaxValue) { throw 'a zip64 archive' }
    $dir = if ($dirAt -ge $length - $tailLen) {
        $from = [int]($dirAt - ($length - $tailLen)); , $tail[$from..($from + $dirSize - 1)]
    } else { Get-Range $real $dirAt ($dirAt + $dirSize - 1) }
    $got = 0
    $at = 0
    while ($at + 46 -le $dir.Length -and [BitConverter]::ToUInt32($dir, $at) -eq 0x02014b50) {
        $method = [BitConverter]::ToUInt16($dir, $at + 10)
        $packed = [BitConverter]::ToUInt32($dir, $at + 20)
        $size = [BitConverter]::ToUInt32($dir, $at + 24)
        $nameLen = [BitConverter]::ToUInt16($dir, $at + 28)
        $extraLen = [BitConverter]::ToUInt16($dir, $at + 30)
        $noteLen = [BitConverter]::ToUInt16($dir, $at + 32)
        $headerAt = [BitConverter]::ToUInt32($dir, $at + 42)
        $name = [Text.Encoding]::UTF8.GetString($dir, $at + 46, $nameLen)
        $at += 46 + $nameLen + $extraLen + $noteLen
        if ($name -notmatch $Want) { continue }
        # The file's own header (its extra field may be longer than the directory's), then its bytes.
        $piece = Get-Range $real $headerAt ($headerAt + 30 + $nameLen + 2048 + $packed - 1)
        if ([BitConverter]::ToUInt32($piece, 0) -ne 0x04034b50) { throw "no file header for $name" }
        $dataAt = 30 + [BitConverter]::ToUInt16($piece, 26) + [BitConverter]::ToUInt16($piece, 28)
        if ($dataAt + $packed -gt $piece.Length) { throw "the header of $name is longer than expected" }
        $out = [IO.MemoryStream]::new()
        if ($method -eq 0) { $out.Write($piece, $dataAt, [int]$packed) }
        elseif ($method -eq 8) {
            $in = [IO.MemoryStream]::new($piece, $dataAt, [int]$packed)
            $z = [IO.Compression.DeflateStream]::new($in, [IO.Compression.CompressionMode]::Decompress)
            $z.CopyTo($out); $z.Close()
        } else { throw "$name is packed in a way this script does not know ($method)" }
        if ($out.Length -ne $size) { throw "$name came out $($out.Length) bytes long, not $size" }
        $rel = ($name -replace '^.*?(?=(bin/x64/|license\.txt$))', '') -replace '/', '\'
        $to = Join-Path $Into $rel
        New-Item -ItemType Directory -Force (Split-Path $to) | Out-Null
        [IO.File]::WriteAllBytes($to, $out.ToArray())
        Write-Host ("  {0}  {1:N1} MB" -f $rel, ($size / 1MB))
        $got++
    }
    $got
}

# These DLLs are loaded into the game's process, so each one must carry a valid Authenticode signature
# from NVIDIA before it is kept. A file that fails is deleted, so a bad download is never used by accident.
function Assert-NvidiaSigned([string[]]$Names) {
    if ($SkipSignatureCheck) { Write-Host '  signature check skipped (-SkipSignatureCheck)'; return }
    $bad = @()
    foreach ($n in $Names) {
        $f = Join-Path $bin $n
        if (-not (Test-Path $f)) { continue }
        $sig = Get-AuthenticodeSignature -FilePath $f
        $who = if ($sig.SignerCertificate) { $sig.SignerCertificate.Subject } else { '' }
        if ($sig.Status -ne 'Valid' -or $who -notmatch 'NVIDIA') {
            $bad += "$n ($($sig.Status)$(if ($who) { ', ' + $who }))"
            Remove-Item $f -Force -ErrorAction SilentlyContinue
        }
    }
    if ($bad) { throw "Not signed by NVIDIA, removed: $($bad -join '; '). Run again, or see -SkipSignatureCheck." }
    Write-Host '  signatures: all valid, signed by NVIDIA'
}

# Each DLL must also hash to the pinned SHA-256 for the tagged release (see the header comment).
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
    if ($bad) { throw "SHA-256 mismatch, removed: $($bad -join '; '). The release may have been re-shipped; see docs/dlss.md section 6." }
    Write-Host '  SHA-256: all match the pinned hashes for this tag'
}

Write-Host "NVIDIA Streamline $StreamlineTag with DLSS and frame generation, from github.com/NVIDIA-RTX/Streamline (about 70 MB):"
$missing = @($dlls | Where-Object { -not (Test-Path (Join-Path $bin $_)) })
if (-not $missing -and -not $Force) {
    Write-Host "  all there already: $bin"
} else {
    if (-not $Accept) {
        Write-Host '  This downloads about 70 MB of NVIDIA DLLs (263 MB if the range extraction fails)'
        Write-Host "  from github.com/NVIDIA-RTX/Streamline into $bin (git-ignored, outside the repo)."
        try {
            $answer = Read-Host '  Download them now? [Y]es / [N]o (Enter = yes)'
        } catch {
            throw 'No answer (stdin is not a console). Re-run with -Accept to download without asking.'
        }
        if ($answer -match '^[nN]') { throw 'Declined. Run again with -Accept when you want the SDK.' }
    }
    $url = "https://github.com/NVIDIA-RTX/Streamline/releases/download/$StreamlineTag/streamline-sdk-$StreamlineTag.zip"
    $names = ($dlls | ForEach-Object { [regex]::Escape($_) }) -join '|'
    $want = "(^|/)bin/x64/($names|[^/]*license[^/]*\.txt)$|^([^/]+/)?license\.txt$"
    try { [void](Get-FromZip $url $want $sl) }
    catch { Write-Host "  Taking the files out of the archive in place did not work ($($_.Exception.Message))." }
    if (@($dlls | Where-Object { -not (Test-Path (Join-Path $bin $_)) })) {
        # The whole archive then (263 MB).
        Write-Host '  Getting the whole archive instead (263 MB) ...'
        $zip = Join-Path $sdk "streamline-sdk-$StreamlineTag.zip"
        Get-File $url $zip
        $into = Join-Path $sdk 'streamline-unpacked'
        Expand-Archive -Path $zip -DestinationPath $into -Force -ErrorAction Stop
        $found = Get-ChildItem $into -Recurse -Filter 'sl.interposer.dll' |
            Where-Object { $_.FullName -match '\\bin\\x64\\sl\.interposer\.dll$' -and $_.FullName -notmatch '\\development\\' } |
            Select-Object -First 1
        if (-not $found) { throw 'The Streamline archive has no bin\x64\sl.interposer.dll.' }
        $top = Split-Path (Split-Path (Split-Path $found.FullName))
        New-Item -ItemType Directory -Force $bin | Out-Null
        Get-ChildItem (Join-Path $top 'bin\x64') -File |
            Where-Object { $dlls -contains $_.Name -or $_.Name -match 'license.*\.txt$' } |
            Copy-Item -Destination $bin -Force
        Copy-Item (Join-Path $top 'license.txt') $sl -Force -ErrorAction SilentlyContinue
        Remove-Item $into -Recurse -Force -ErrorAction SilentlyContinue
        Remove-Item $zip -Force
    }
}
Assert-NvidiaSigned $dlls
Assert-Sha256 $dlls
$still = @($dlls | Where-Object { -not (Test-Path (Join-Path $bin $_)) })
if ($still) { throw "Not there after all: $($still -join ', ')" }
Write-Host "  licences: $(Join-Path $sl 'license.txt') (Streamline) and the *.license.txt files in $bin (DLSS, Reflex)"
Write-Host ''
Write-Host 'Done. They are used from the next start.'
