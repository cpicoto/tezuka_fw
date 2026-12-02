<#
.SYNOPSIS
  Install or Revert Calibrated GPU 3D LUT (.cube) Color Filters in OBS Studio (Windows)
.DESCRIPTION
  Generates two custom 33x33x33 Adobe .cube 3D LUTs calibrated directly from your
  matched preview-vs-repeater-RX RGB measurements and attaches them as GPU-accelerated
  OBS "Apply LUT" (clut_filter) filters (0% CPU):
    1. '2 - Upper HDMI Switch Capture - Output 2' (MacroSilicon MS2109):
       - Preserves already-accurate black/white contrast (y_p05 28->28, y_p95 215->216).
       - Removes MS2109's hardware yellow-green cast (R^0.959, G^0.999, B^0.935),
         restoring B/G 0.8927 -> 0.941 and R/G 1.0600 -> 1.088 with zero clipping.
    2. '1 - Lower HDMI Capture' (MacroSilicon MS2130):
       - Applies a smooth monotone cubic tone curve to remove the lifted black floor
         / washed-out haze (y_p05 50 -> 23, y_p95 226 -> 216, y_min 11 -> 3) without
         crushing dark detail, plus neutral white-balance trim (R^0.994, G^1.032, B^0.958).

  Always saves a byte-for-byte rollback backup of your OBS scene collection under
  %APPDATA%\obs-studio\color_lut_backups\<timestamp>\ so -Revert removes the filters
  and restores your exact prior config in one command.
  In OBS, you can also toggle each filter's eyeball icon ON/OFF live or adjust its
  Amount slider (0.00-1.00) in real time without restarting OBS.
.EXAMPLE
  # Preview what will be created & attached (touches nothing):
  powershell -ExecutionPolicy Bypass -File .\obs_color_lut.ps1 -DryRun

  # Back up, generate LUTs, attach GPU filters (prompts to close/relaunch OBS):
  powershell -ExecutionPolicy Bypass -File .\obs_color_lut.ps1

  # Automatically close OBS, install LUT filters, and relaunch OBS:
  powershell -ExecutionPolicy Bypass -File .\obs_color_lut.ps1 -RestartOBS

  # Revert to exact pre-LUT OBS scene collection:
  powershell -ExecutionPolicy Bypass -File .\obs_color_lut.ps1 -Revert
#>
param(
    [switch]$DryRun,
    [switch]$Revert,
    [switch]$RestartOBS,
    [double]$Amount = 1.0,
    [string]$BackupDir = ""
)

$ErrorActionPreference = "Stop"
if ($Amount -lt 0.0) { $Amount = 0.0 }
if ($Amount -gt 1.0) { $Amount = 1.0 }

# --- Locate OBS config root ---
$obsRoot = Join-Path $env:APPDATA "obs-studio"
$obsExe = $null
try {
    $obsProc = Get-CimInstance Win32_Process -Filter "Name='obs64.exe' OR Name='obs32.exe'" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($obsProc -and $obsProc.ExecutablePath) {
        $obsExe = $obsProc.ExecutablePath
        $binDir = Split-Path $obsExe -Parent
        $instRoot = Split-Path (Split-Path $binDir -Parent) -Parent
        $portCfg = Join-Path $instRoot "config\obs-studio"
        if (Test-Path $portCfg) { $obsRoot = $portCfg }
    }
} catch {}

if (-not (Test-Path $obsRoot)) {
    Write-Host "[ERROR] OBS Studio config folder not found at: $obsRoot" -ForegroundColor Red
    exit 1
}

$lutsDir     = Join-Path $obsRoot "color_luts"
$backupsRoot = Join-Path $obsRoot "color_lut_backups"
$latestPtr   = Join-Path $backupsRoot "latest.txt"

function Read-Utf8([string]$Path) {
    return [System.IO.File]::ReadAllText($Path, [System.Text.Encoding]::UTF8)
}
function Write-Utf8NoBom([string]$Path, [string]$Text) {
    $enc = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($Path, $Text, $enc)
}

function Ensure-ObsClosed([ref]$WasRunning, [ref]$ExePath) {
    $procs = @(Get-Process -Name "obs64", "obs32" -ErrorAction SilentlyContinue)
    if ($procs.Count -eq 0) { return $true }
    $WasRunning.Value = $true
    if (-not $ExePath.Value) { try { $ExePath.Value = $procs[0].Path } catch {} }
    if (-not $RestartOBS) {
        Write-Host ""
        Write-Host "[!] OBS Studio is currently running (PID $($procs[0].Id))." -ForegroundColor Yellow
        Write-Host "    OBS must be closed before editing its scene JSON so OBS does not overwrite it on exit." -ForegroundColor Yellow
        $ans = Read-Host "Close OBS cleanly now, apply changes, and relaunch OBS automatically? [Y/N]"
        if ($ans -notmatch '^(?i)y(es)?$') {
            Write-Host "[!] Cancelled — no files were modified." -ForegroundColor Cyan
            return $false
        }
    }
    Write-Host "[*] Closing OBS Studio gracefully..." -ForegroundColor Cyan
    foreach ($p in $procs) { try { $null = $p.CloseMainWindow() } catch {} }
    $deadline = (Get-Date).AddSeconds(15)
    while ((Get-Date) -lt $deadline) {
        if (-not (Get-Process -Name "obs64", "obs32" -ErrorAction SilentlyContinue)) { break }
        Start-Sleep -Milliseconds 300
    }
    if (Get-Process -Name "obs64", "obs32" -ErrorAction SilentlyContinue) {
        Write-Host "[!] OBS did not exit within 15s (a dialog may be open). Close OBS manually and re-run." -ForegroundColor Red
        return $false
    }
    Start-Sleep -Milliseconds 500
    return $true
}

function Relaunch-Obs([bool]$WasRunning, [string]$ExePath) {
    if (-not $WasRunning) { return }
    if (-not $ExePath -or -not (Test-Path $ExePath)) {
        $cand = "C:\Program Files\obs-studio\bin\64bit\obs64.exe"
        if (Test-Path $cand) { $ExePath = $cand }
    }
    if ($ExePath -and (Test-Path $ExePath)) {
        Write-Host "[*] Relaunching OBS Studio: $ExePath" -ForegroundColor Cyan
        Start-Process -FilePath $ExePath -WorkingDirectory (Split-Path $ExePath -Parent)
    }
}

# ============================================================================
# REVERT MODE
# ============================================================================
if ($Revert) {
    if ([string]::IsNullOrWhiteSpace($BackupDir)) {
        if (-not (Test-Path $latestPtr)) {
            Write-Host "[ERROR] No LUT backup found at $latestPtr" -ForegroundColor Red
            exit 1
        }
        $BackupDir = (Read-Utf8 $latestPtr).Trim()
    }
    $manifestPath = Join-Path $BackupDir "backup_manifest.json"
    if (-not (Test-Path $manifestPath)) {
        Write-Host "[ERROR] backup_manifest.json missing in: $BackupDir" -ForegroundColor Red
        exit 1
    }
    $manifest = Read-Utf8 $manifestPath | ConvertFrom-Json
    Write-Host "[revert] Restoring pre-LUT OBS scene backup from: $BackupDir (created $($manifest.created))" -ForegroundColor Cyan

    if ($DryRun) {
        foreach ($f in @($manifest.files)) { Write-Host "  [DRY-RUN] $($f.backup_name) -> $($f.original_path)" -ForegroundColor Yellow }
        exit 0
    }

    $wasRunning = $false
    if (-not (Ensure-ObsClosed ([ref]$wasRunning) ([ref]$obsExe))) { exit 1 }

    foreach ($f in @($manifest.files)) {
        $src = Join-Path $BackupDir $f.backup_name
        if (Test-Path $src) {
            Copy-Item -Path $src -Destination $f.original_path -Force
            Write-Host "  [restored] $($f.original_path)" -ForegroundColor Green
        }
    }

    Relaunch-Obs $wasRunning $obsExe
    Write-Host "[revert] Complete! LUT filters removed and original OBS scene collection restored." -ForegroundColor Green
    exit 0
}

# ============================================================================
# FAST C# .CUBE 3D LUT GENERATOR (InvariantCulture, 33x33x33 Adobe .cube)
# ============================================================================
$lutGenCode = @"
using System;
using System.Globalization;
using System.IO;
using System.Text;

public class DvbtLutGen {
    static double Clamp01(double v) {
        if (v < 0.0) return 0.0;
        if (v > 1.0) return 1.0;
        return v;
    }

    // Exact monotone PCHIP cubic spline calibrated from Lower MS2130 capture:
    // Maps y_min 11->3, y_p05 50->24, y_p50 148->135, y_p95 226->216, 0->0, 255->255
    static readonly double[] XS = { 0.0, 0.0431372549, 0.1960784314, 0.5803921569, 0.8862745098, 1.0 };
    static readonly double[,] C = {
        {  5.3824013172,  1.1230627376, 0.2142657343, 0.0000000000 },
        { -1.7633239313,  1.5594423561, 0.3412045061, 0.0117647059 },
        { -3.3114883057,  2.4128137104, 0.6944726547, 0.0941176471 },
        {  2.1399637412, -0.7960528113, 1.0817364484, 0.5294117647 },
        { -5.1326893728,  1.8975599231, 1.1954102257, 0.8470588235 }
    };

    static double EvalLowerTone(double x) {
        x = Clamp01(x);
        int seg = 4;
        for (int i = 0; i < 5; i++) {
            if (x <= XS[i + 1]) { seg = i; break; }
        }
        double dx = x - XS[seg];
        double y = ((C[seg, 0] * dx + C[seg, 1]) * dx + C[seg, 2]) * dx + C[seg, 3];
        return Clamp01(y);
    }

    public static void WriteUpperCube(string path) {
        // Upper MS2109: remove yellow-green hardware bias (R^0.959, G^0.999, B^0.935)
        const int N = 33;
        var sb = new StringBuilder(N * N * N * 28);
        sb.Append("TITLE \"DVB-T Upper MS2109 Calibration\"\n");
        sb.Append("LUT_3D_SIZE 33\n");
        sb.Append("DOMAIN_MIN 0.0 0.0 0.0\n");
        sb.Append("DOMAIN_MAX 1.0 1.0 1.0\n");
        var inv = CultureInfo.InvariantCulture;
        double[] rTbl = new double[N], gTbl = new double[N], bTbl = new double[N];
        for (int i = 0; i < N; i++) {
            double v = (double)i / (N - 1);
            rTbl[i] = Clamp01(Math.Pow(v, 0.9590));
            gTbl[i] = Clamp01(Math.Pow(v, 0.9989));
            bTbl[i] = Clamp01(Math.Pow(v, 0.9346));
        }
        for (int b = 0; b < N; b++) {
            for (int g = 0; g < N; g++) {
                for (int r = 0; r < N; r++) {
                    sb.AppendFormat(inv, "{0:F6} {1:F6} {2:F6}\n", rTbl[r], gTbl[g], bTbl[b]);
                }
            }
        }
        File.WriteAllText(path, sb.ToString(), new UTF8Encoding(false));
    }

    public static void WriteLowerCube(string path) {
        // Lower MS2130: smooth monotone shadow/washout recovery + neutral white balance
        const int N = 33;
        var sb = new StringBuilder(N * N * N * 28);
        sb.Append("TITLE \"DVB-T Lower MS2130 Calibration\"\n");
        sb.Append("LUT_3D_SIZE 33\n");
        sb.Append("DOMAIN_MIN 0.0 0.0 0.0\n");
        sb.Append("DOMAIN_MAX 1.0 1.0 1.0\n");
        var inv = CultureInfo.InvariantCulture;
        double[] rTbl = new double[N], gTbl = new double[N], bTbl = new double[N];
        for (int i = 0; i < N; i++) {
            double t = EvalLowerTone((double)i / (N - 1));
            rTbl[i] = Clamp01(Math.Pow(t, 0.9942));
            gTbl[i] = Clamp01(Math.Pow(t, 1.0323));
            bTbl[i] = Clamp01(Math.Pow(t, 0.9578));
        }
        for (int b = 0; b < N; b++) {
            for (int g = 0; g < N; g++) {
                for (int r = 0; r < N; r++) {
                    sb.AppendFormat(inv, "{0:F6} {1:F6} {2:F6}\n", rTbl[r], gTbl[g], bTbl[b]);
                }
            }
        }
        File.WriteAllText(path, sb.ToString(), new UTF8Encoding(false));
    }
}
"@
Add-Type -TypeDefinition $lutGenCode -Language CSharp -ErrorAction Stop

# ============================================================================
# APPLY MODE
# ============================================================================
Write-Host "[1/4] Locating active OBS scene collection..." -ForegroundColor Cyan
$activeSceneFile = "Untitled"
$gIni = Join-Path $obsRoot "global.ini"
if (-not (Test-Path $gIni)) { $gIni = Join-Path $obsRoot "user.ini" }
if (Test-Path $gIni) {
    foreach ($raw in (Get-Content $gIni)) {
        if ($raw.Trim() -match '^SceneCollectionFile=(.+)$') { $activeSceneFile = $Matches[1].Trim() }
    }
}
$scenePath = Join-Path $obsRoot "basic\scenes\$activeSceneFile.json"
if (-not (Test-Path $scenePath)) {
    Write-Host "[ERROR] Active scene JSON not found: $scenePath" -ForegroundColor Red
    exit 1
}

$upperCubeWin = Join-Path $lutsDir "dvbt_upper_ms2109.cube"
$lowerCubeWin = Join-Path $lutsDir "dvbt_lower_ms2130.cube"
$upperCubeObs = $upperCubeWin -replace '\\', '/'
$lowerCubeObs = $lowerCubeWin -replace '\\', '/'

# Identify matching dshow_input sources in active scene collection
$sjPreview = Read-Utf8 $scenePath | ConvertFrom-Json
$targets = @()
foreach ($src in @($sjPreview.sources)) {
    if ($src.id -ne "dshow_input") { continue }
    $vid = if ($src.settings -and $src.settings.PSObject.Properties["video_device_id"]) { "$($src.settings.video_device_id)" } else { "" }
    if ($vid -match '(?i)vid_534d&pid_2109' -or $src.name -match '(?i)upper') {
        $targets += [ordered]@{
            source_name = $src.name
            filter_name = "DVB-T Upper MS2109 Color LUT"
            cube_obs    = $upperCubeObs
            desc        = "Neutralize MS2109 yellow-green cast (R+2.7%, B+5.5%, B/G 0.893->0.941)"
        }
    } elseif ($vid -match '(?i)vid_345f&pid_2130' -or ($src.name -match '(?i)lower' -and $vid -notmatch '(?i)logitech')) {
        $targets += [ordered]@{
            source_name = $src.name
            filter_name = "DVB-T Lower MS2130 Color LUT"
            cube_obs    = $lowerCubeObs
            desc        = "Fix MS2130 washed-out black lift (y_p05 50->23, y_p95 226->216) + neutral WB"
        }
    }
}

if ($targets.Count -eq 0) {
    Write-Host "[ERROR] No MS2109/MS2130 HDMI capture sources found in $scenePath" -ForegroundColor Red
    exit 1
}

Write-Host ""
Write-Host "Planned GPU 3D LUT Filters (Amount = $Amount, 0% CPU):" -ForegroundColor Yellow
foreach ($t in $targets) {
    Write-Host "  * Source '$($t.source_name)' -> Filter '$($t.filter_name)'" -ForegroundColor Yellow
    Write-Host "      LUT:    $($t.cube_obs)" -ForegroundColor Gray
    Write-Host "      Effect: $($t.desc)" -ForegroundColor Gray
}

if ($DryRun) {
    Write-Host ""
    Write-Host "[DRY-RUN] No files were created or modified. Re-run without -DryRun to backup and install." -ForegroundColor Cyan
    exit 0
}

$wasRunning = $false
if (-not (Ensure-ObsClosed ([ref]$wasRunning) ([ref]$obsExe))) { exit 1 }

# Step 2: Generate both 33x33x33 .cube LUT files
Write-Host "[2/4] Generating calibrated 33x33x33 .cube 3D LUT files..." -ForegroundColor Cyan
New-Item -ItemType Directory -Force -Path $lutsDir | Out-Null
[DvbtLutGen]::WriteUpperCube($upperCubeWin)
[DvbtLutGen]::WriteLowerCube($lowerCubeWin)
Write-Host "  [created] $upperCubeWin" -ForegroundColor Green
Write-Host "  [created] $lowerCubeWin" -ForegroundColor Green

# Step 3: Save byte-for-byte backup of active scene JSON
$stamp = Get-Date -Format "yyyyMMdd_HHmmss"
$bkDir = Join-Path $backupsRoot $stamp
New-Item -ItemType Directory -Force -Path $bkDir | Out-Null
Write-Host "[3/4] Saving rollback backup to: $bkDir" -ForegroundColor Cyan

$bkName = "scene_" + (Split-Path $scenePath -Leaf)
Copy-Item -Path $scenePath -Destination (Join-Path $bkDir $bkName) -Force
$manifest = [ordered]@{
    created = (Get-Date -Format "yyyy-MM-dd HH:mm:ss")
    obs_root = $obsRoot
    files = @([ordered]@{ backup_name = $bkName; original_path = $scenePath })
    installed_luts = $targets
}
Write-Utf8NoBom (Join-Path $bkDir "backup_manifest.json") ($manifest | ConvertTo-Json -Depth 10)
Write-Utf8NoBom $latestPtr $bkDir

# Step 4: Attach (or update) Apply LUT filters in OBS scene JSON
Write-Host "[4/4] Attaching GPU Apply LUT filters to active OBS scene collection..." -ForegroundColor Cyan
$sj = Read-Utf8 $scenePath | ConvertFrom-Json
$origCount = @($sj.sources).Count

foreach ($t in $targets) {
    foreach ($src in @($sj.sources)) {
        if ($src.id -ne "dshow_input" -or $src.name -ne $t.source_name) { continue }
        $existingFilters = New-Object System.Collections.ArrayList
        if ($src.PSObject.Properties["filters"] -and $src.filters) {
            foreach ($fl in @($src.filters)) {
                if ($fl.name -ne $t.filter_name) { $null = $existingFilters.Add($fl) }
            }
        }
        $lutFilter = [ordered]@{
            prev_ver = 536870914
            name = $t.filter_name
            uuid = [guid]::NewGuid().ToString()
            id = "clut_filter"
            versioned_id = "clut_filter"
            settings = [ordered]@{
                image_path = $t.cube_obs
                clut_amount = [double]$Amount
            }
            mixers = 0
            sync = 0
            flags = 0
            volume = 1.0
            balance = 0.5
            enabled = $true
            private_settings = @{}
        }
        $null = $existingFilters.Add($lutFilter)
        $arr = $existingFilters.ToArray()
        if ($src.PSObject.Properties["filters"]) {
            $src.filters = $arr
        } else {
            $src | Add-Member -NotePropertyName "filters" -NotePropertyValue $arr -Force
        }
        Write-Host "  [attached] '$($t.filter_name)' -> '$($t.source_name)'" -ForegroundColor Green
    }
}

$newJson = $sj | ConvertTo-Json -Depth 100
$verify = $newJson | ConvertFrom-Json
if (@($verify.sources).Count -ne $origCount) {
    throw "Safety check failed (source count mismatch) — original scene file untouched!"
}
Write-Utf8NoBom $scenePath $newJson

Relaunch-Obs $wasRunning $obsExe

Write-Host ""
Write-Host "[DONE] Calibrated GPU 3D LUT filters installed!" -ForegroundColor Green
Write-Host "       Tip: Right-click either HDMI source in OBS -> Filters to toggle ON/OFF live or adjust Amount." -ForegroundColor Cyan
Write-Host "       Backup saved to: $bkDir" -ForegroundColor Cyan
Write-Host "       To revert completely anytime, run:" -ForegroundColor Cyan
Write-Host "         powershell -ExecutionPolicy Bypass -File .\obs_color_lut.ps1 -Revert" -ForegroundColor White
