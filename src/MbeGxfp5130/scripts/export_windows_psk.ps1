# SPDX-License-Identifier: MIT
# export_windows_psk.ps1 - Export Huawei MateBook E 2023 Goodix GXFP5130 TLS-PSK
# (psk_raw32.bin) from Windows DPAPI Goodix_Cache.bin + copy official gfspi.dll
# for exact ChicagoT (0x2510) sensor config verification.
# Zero Python / zero third-party dependencies (uses built-in Windows .NET DPAPI).

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Security

function HexToBytes([string]$hex) {
    $len = $hex.Length / 2
    $bytes = New-Object byte[] $len
    for ($i = 0; $i -lt $len; $i++) {
        $bytes[$i] = [Convert]::ToByte($hex.Substring($i * 2, 2), 16)
    }
    return $bytes
}

function Sha256Bytes([byte[]]$data) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try { return $sha.ComputeHash($data) } finally { $sha.Dispose() }
}

$outDir = Split-Path -Parent $MyInvocation.MyCommand.Path
Write-Host "=== Huawei MateBook E 2023 Goodix GXFP5130 PSK Export ===" -ForegroundColor Cyan
Write-Host "Output directory: $outDir"

# 1. Locate Goodix_Cache.bin
$cacheCandidates = @(
    "C:\ProgramData\Goodix\Goodix_Cache.bin",
    (Join-Path $env:ProgramData "Goodix\Goodix_Cache.bin")
)
$cachePath = $null
foreach ($c in $cacheCandidates) {
    if ($c -and (Test-Path -LiteralPath $c)) {
        $cachePath = $c
        break
    }
}
if (-not $cachePath) {
    $found = Get-ChildItem -Path $env:ProgramData -Filter "Goodix_Cache.bin" -Recurse -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if ($found) { $cachePath = $found.FullName }
}
if (-not $cachePath) {
    Write-Host "ERROR: Goodix_Cache.bin not found under C:\ProgramData" -ForegroundColor Red
    exit 1
}
Write-Host "Found cache: $cachePath"

# 2. Derive Goodix DPAPI entropy from last 8 bytes (seed8)
$cacheBytes = [System.IO.File]::ReadAllBytes($cachePath)
if ($cacheBytes.Length -le 8) {
    Write-Host "ERROR: Goodix_Cache.bin too small ($($cacheBytes.Length) bytes)" -ForegroundColor Red
    exit 1
}
$blobLen = $cacheBytes.Length - 8
$blob = New-Object byte[] $blobLen
$seed8 = New-Object byte[] 8
[Array]::Copy($cacheBytes, 0, $blob, 0, $blobLen)
[Array]::Copy($cacheBytes, $blobLen, $seed8, 0, 8)

$c1 = HexToBytes "9d7992b38402b66c81d1f555218942a9"
$c2 = HexToBytes "1848d71550d270d219c80632ab4f8bb3"
$c3 = HexToBytes "e47c8938db5250f0205617ee17da4eb4"
$rootKey = New-Object byte[] 16
for ($i = 0; $i -lt 8; $i++) {
    $rootKey[$i] = [byte]($c1[$i] -bxor $c2[$i] -bxor $c1[$i + 8])
}
for ($i = 8; $i -lt 16; $i++) {
    $rootKey[$i] = [byte]($c2[$i] -bxor $c3[$i] -bxor $c3[$i - 8])
}

$seedHash = Sha256Bytes $seed8
$skInput = New-Object byte[] 32
[Array]::Copy($seedHash, 0, $skInput, 0, 16)
[Array]::Copy($rootKey, 0, $skInput, 16, 16)
$sessionKey = Sha256Bytes $skInput

$entropy = New-Object byte[] 48
[Array]::Copy($seedHash, 16, $entropy, 0, 16)
[Array]::Copy($sessionKey, 0, $entropy, 16, 32)

# 3. Unprotect via Windows DPAPI (try LocalMachine & CurrentUser)
$psk = $null
foreach ($scope in @(
    [System.Security.Cryptography.DataProtectionScope]::LocalMachine,
    [System.Security.Cryptography.DataProtectionScope]::CurrentUser
)) {
    try {
        $cand = [System.Security.Cryptography.ProtectedData]::Unprotect($blob, $entropy, $scope)
        if ($cand -and $cand.Length -eq 32) {
            $psk = $cand
            Write-Host "DPAPI unseal succeeded (scope=$scope, length=32 bytes)" -ForegroundColor Green
            break
        }
    } catch {
        # Try next scope
    }
}

if (-not $psk) {
    Write-Host "ERROR: DPAPI Unprotect failed. Please right-click the .bat and 'Run as Administrator'!" -ForegroundColor Red
    exit 1
}

$pskOut = Join-Path $outDir "psk_raw32.bin"
[System.IO.File]::WriteAllBytes($pskOut, $psk)
Write-Host "Saved 32-byte PSK -> $pskOut" -ForegroundColor Green

# 4. Also copy uncompressed official gfspi.dll & AlgoChicagoT.dll for exact ChicagoT (0x2510) config table
$driverDirs = Get-ChildItem -Path "C:\Windows\System32\DriverStore\FileRepository" -Directory -Filter "gfspi.inf_amd64_*" -ErrorAction SilentlyContinue
foreach ($d in $driverDirs) {
    foreach ($fn in @("gfspi.dll", "AlgoChicagoT.dll", "gfspi.inf")) {
        $src = Join-Path $d.FullName $fn
        if (Test-Path -LiteralPath $src) {
            Copy-Item -LiteralPath $src -Destination (Join-Path $outDir $fn) -Force
            Write-Host "Copied $fn -> $outDir\$fn" -ForegroundColor Green
        }
    }
}

Write-Host ""
Write-Host "ALL DONE! You can now reboot back into macOS." -ForegroundColor Cyan
