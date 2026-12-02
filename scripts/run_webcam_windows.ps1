# Tezuka LibreSDR Windows Webcam Studio Setup & Launcher
# Works directly from a local folder OR a UNC network share (\\server\share\...).
param(
    [string]$SdrIp = "",
    [int]$Port = 8090,
    [switch]$NoBrowser
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot
$CamScript = Join-Path $RepoRoot "sw\dvbt_cam.py"

Write-Host "[DVBT] Repo: $RepoRoot" -ForegroundColor Cyan

# 1. Locate Python 3
$PyCmd = $null
foreach ($cand in @("py", "python", "python3")) {
    $found = Get-Command $cand -ErrorAction SilentlyContinue
    if ($found) {
        try {
            $ver = if ($cand -eq "py") { & py -3 --version 2>&1 } else { & $cand --version 2>&1 }
            if ($LASTEXITCODE -eq 0 -and "$ver" -match "Python 3\.") {
                $PyCmd = $cand
                Write-Host "[DVBT] Found $ver ($($found.Source))" -ForegroundColor Green
                break
            }
        } catch {}
    }
}
if (-not $PyCmd) {
    Write-Host "[DVBT] Python 3 not found. Installing via winget..." -ForegroundColor Yellow
    winget install -e --id Python.Python.3.12 --accept-package-agreements --accept-source-agreements
    Write-Host "[DVBT] Python installed. Close and reopen PowerShell, then run this script again." -ForegroundColor Yellow
    exit 1
}

# 2. Locate FFmpeg (refresh PATH from registry first in case it was just installed)
if (-not (Get-Command ffmpeg -ErrorAction SilentlyContinue)) {
    $env:Path = [System.Environment]::GetEnvironmentVariable("Path", "Machine") + ";" + [System.Environment]::GetEnvironmentVariable("Path", "User")
}
if (-not (Get-Command ffmpeg -ErrorAction SilentlyContinue)) {
    Write-Host "[DVBT] FFmpeg not found on PATH. Installing Gyan.FFmpeg via winget..." -ForegroundColor Yellow
    winget install -e --id Gyan.FFmpeg --accept-package-agreements --accept-source-agreements
    $env:Path = [System.Environment]::GetEnvironmentVariable("Path", "Machine") + ";" + [System.Environment]::GetEnvironmentVariable("Path", "User")
    if (-not (Get-Command ffmpeg -ErrorAction SilentlyContinue)) {
        Write-Host "[DVBT] FFmpeg installed! Close and reopen PowerShell so PATH refreshes, then re-run." -ForegroundColor Yellow
        exit 1
    }
}
$ffVer = (& ffmpeg -version 2>&1 | Select-Object -First 1)
Write-Host "[DVBT] Found $ffVer" -ForegroundColor Green

# 3. Launch Webcam Studio
$pyArgs = @()
if ($PyCmd -eq "py") { $pyArgs += "-3" }
$pyArgs += $CamScript
if ($SdrIp) { $pyArgs += $SdrIp }
$pyArgs += @("--port", "$Port")
if ($NoBrowser) { $pyArgs += "--no-browser" }

Write-Host "[DVBT] Starting Webcam Studio on http://127.0.0.1:$Port/ ..." -ForegroundColor Cyan
& $PyCmd @pyArgs
