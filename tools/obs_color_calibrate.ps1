<#
.SYNOPSIS
  Auto-Calibrate OBS Studio Repeater Capture Cards from a dvbt-cam Calibration JSON
.DESCRIPTION
  Reads a repeater_color_cal_*.json file exported by dvbt-cam (containing 65-patch
  measured-vs-expected BT.709 color & contrast captures tagged for Upper MS2109 and/or
  Lower MS2130 HDMI capture inputs), mathematically solves:
    1. Per-channel Fritsch-Carlson Monotone PCHIP inverse tone curves (R, G, B)
       from all 27 neutral / PLUGE black-floor / highlight-clip patches — eliminating
       black lift (e.g. MS2130 haze), black crush, gamma drift, and greyscale cast.
    2. Neutral-preserving (row-sum=1) ridge-regularized 3x3 linear-light color matrix
       from all 24 ColorChecker + 75%/100% primary patches — eliminating hardware
       yellow-green cast (e.g. MS2109), hue rotation, and saturation errors without
       disturbing neutral grey balance.
    3. 33x33x33 Adobe .cube GPU 3D LUT(s) attached to the matching OBS Studio
       dshow_input source(s) as 0% CPU "Apply LUT" (clut_filter) filters.

  Always creates a byte-for-byte timestamped backup of the active OBS scene collection
  under %APPDATA%\obs-studio\color_cal_backups\<timestamp>\ so -Revert restores the
  exact prior configuration in one command.
.EXAMPLE
  # Preview latest calibration JSON automatically (searches current dir, script dir, ..\logs, .\logs, Downloads):
  powershell -ExecutionPolicy Bypass -File .\obs_color_calibrate.ps1 -DryRun

  # Apply latest calibration automatically (prompts to restart OBS, composes on active LUT):
  powershell -ExecutionPolicy Bypass -File .\obs_color_calibrate.ps1

  # Apply latest calibration automatically and restart OBS:
  powershell -ExecutionPolicy Bypass -File .\obs_color_calibrate.ps1 -RestartOBS

  # Apply from a fresh capture taken with existing LUT disabled in OBS:
  powershell -ExecutionPolicy Bypass -File .\obs_color_calibrate.ps1 -Fresh -RestartOBS

  # Apply a specific JSON file or only one input ('lower' or 'upper'):
  powershell -ExecutionPolicy Bypass -File .\obs_color_calibrate.ps1 -JsonPath .\repeater_color_cal_20261130.json -InputFilter lower -RestartOBS

  # Revert to exact pre-calibration OBS scene collection & prior LUTs:
  powershell -ExecutionPolicy Bypass -File .\obs_color_calibrate.ps1 -Revert
#>
param(
    [string]$JsonPath = "",
    [ValidateSet("all", "upper", "lower")]
    [string]$InputFilter = "all",
    [double]$Amount = 1.0,
    [double]$MatrixStrength = 1.0,
    [switch]$Fresh,
    [switch]$DryRun,
    [switch]$Revert,
    [switch]$RestartOBS,
    [string]$BackupDir = ""
)

$ErrorActionPreference = "Stop"
if ($Amount -lt 0.0) { $Amount = 0.0 }
if ($Amount -gt 1.0) { $Amount = 1.0 }
if ($MatrixStrength -lt 0.0) { $MatrixStrength = 0.0 }
if ($MatrixStrength -gt 1.0) { $MatrixStrength = 1.0 }

function Read-Utf8([string]$Path) {
    return [System.IO.File]::ReadAllText($Path, [System.Text.Encoding]::UTF8)
}
function Write-Utf8NoBom([string]$Path, [string]$Text) {
    $enc = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($Path, $Text, $enc)
}

# --- Locate OBS Studio config root ---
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
$backupsRoot = Join-Path $obsRoot "color_cal_backups"
$latestPtr   = Join-Path $backupsRoot "latest.txt"

function Ensure-ObsClosed([ref]$WasRunning, [ref]$ExePath) {
    $procs = @(Get-Process -Name "obs64", "obs32" -ErrorAction SilentlyContinue)
    if ($procs.Count -eq 0) { return $true }
    $WasRunning.Value = $true
    if (-not $ExePath.Value) { try { $ExePath.Value = $procs[0].Path } catch {} }
    if (-not $RestartOBS) {
        Write-Host ""
        Write-Host "[!] OBS Studio is currently running (PID $($procs[0].Id))." -ForegroundColor Yellow
        Write-Host "    OBS must be closed before editing its scene JSON so OBS does not overwrite it on exit." -ForegroundColor Yellow
        $ans = Read-Host "Close OBS cleanly now, apply calibration LUTs, and relaunch OBS automatically? [Y/N]"
        if ($ans -notmatch '^(?i)y(es)?$') {
            Write-Host "[!] Cancelled - no files were modified." -ForegroundColor Cyan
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
            Write-Host "[ERROR] No calibration backup found at $latestPtr" -ForegroundColor Red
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
    Write-Host "[revert] Restoring pre-calibration OBS backup from: $BackupDir (created $($manifest.created))" -ForegroundColor Cyan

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
    Write-Host "[revert] Complete! Pre-calibration OBS scene collection restored." -ForegroundColor Green
    exit 0
}

# ============================================================================
# LOCATE CALIBRATION JSON FILE (AUTO-DETECTS LATEST IF -JsonPath OMITTED OR A FOLDER)
# ============================================================================
if (-not [string]::IsNullOrWhiteSpace($JsonPath) -and (Test-Path -LiteralPath $JsonPath -PathType Container)) {
    $hitInDir = Get-ChildItem -LiteralPath $JsonPath -Filter "repeater_color_cal_*.json" -File -ErrorAction SilentlyContinue |
                Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if ($hitInDir) {
        $JsonPath = $hitInDir.FullName
        Write-Host "[*] Auto-selected latest calibration JSON in folder: $JsonPath" -ForegroundColor Cyan
    } else {
        Write-Host "[ERROR] No repeater_color_cal_*.json files found in folder: $JsonPath" -ForegroundColor Red
        exit 1
    }
}

if ([string]::IsNullOrWhiteSpace($JsonPath)) {
    $cwd = (Get-Location).Path
    $candDirs = @($cwd, $PSScriptRoot)
    if ($cwd) {
        $candDirs += (Join-Path $cwd "logs")
        $cwdParent = Split-Path $cwd -Parent
        if ($cwdParent) { $candDirs += (Join-Path $cwdParent "logs") }
    }
    if ($PSScriptRoot) {
        $candDirs += (Join-Path $PSScriptRoot "logs")
        $scrParent = Split-Path $PSScriptRoot -Parent
        if ($scrParent) { $candDirs += (Join-Path $scrParent "logs") }
    }
    if ($env:USERPROFILE) {
        $candDirs += (Join-Path $env:USERPROFILE "Downloads")
        $candDirs += (Join-Path $env:USERPROFILE "Desktop")
    }
    $searchDirs = $candDirs | Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Container) } | Select-Object -Unique
    $allHits = @()
    foreach ($sd in $searchDirs) {
        $hits = Get-ChildItem -LiteralPath $sd -Filter "repeater_color_cal_*.json" -File -ErrorAction SilentlyContinue
        if ($hits) { $allHits += $hits }
    }
    $newest = $allHits | Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if ($newest) {
        $JsonPath = $newest.FullName
        Write-Host "[*] Auto-selected latest calibration JSON: $JsonPath ($($newest.LastWriteTime.ToString('yyyy-MM-dd HH:mm:ss')))" -ForegroundColor Cyan
    } else {
        try {
            Add-Type -AssemblyName System.Windows.Forms
            $dlg = New-Object System.Windows.Forms.OpenFileDialog
            $dlg.Title = "Select dvbt-cam Repeater Calibration JSON"
            $dlg.Filter = "Calibration JSON (repeater_color_cal_*.json;*.json)|*.json|All Files (*.*)|*.*"
            if ($dlg.ShowDialog() -eq [System.Windows.Forms.DialogResult]::OK) {
                $JsonPath = $dlg.FileName
            }
        } catch {}
    }
}

if ([string]::IsNullOrWhiteSpace($JsonPath) -or -not (Test-Path -LiteralPath $JsonPath)) {
    Write-Host "[ERROR] Calibration JSON file not found. Pass -JsonPath <path\to\repeater_color_cal_*.json>" -ForegroundColor Red
    exit 1
}

$calDoc = Read-Utf8 $JsonPath | ConvertFrom-Json
if (-not $calDoc -or -not $calDoc.inputs) {
    Write-Host "[ERROR] Invalid calibration JSON (missing 'inputs' object): $JsonPath" -ForegroundColor Red
    exit 1
}

Write-Host "[*] Loaded calibration file: $JsonPath (schema: $($calDoc.schema), created: $($calDoc.created_utc))" -ForegroundColor Cyan

# ============================================================================
# COMPILED C# SOLVER: MONOTONE PCHIP 1D CURVES + NEUTRAL-PRESERVING 3x3 MATRIX + 33^3 .CUBE
# ============================================================================
$solverCode = @"
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Text;

public class CalPatch {
    public string Group;
    public double ExpR, ExpG, ExpB;
    public double MeasR, MeasG, MeasB;
}

public class CalSummary {
    public double BeforeBlk, AfterBlk;
    public double BeforeWht, AfterWht;
    public double BeforeNeutMae, AfterNeutMae;
    public double BeforeColorMae, AfterColorMae;
    public string MatrixSummary;
}

public class PchipCurve {
    private readonly double[] xs;
    private readonly double[] ys;
    private readonly double[] ds;

    public PchipCurve(double[] xIn, double[] yIn) {
        int n = xIn.Length;
        xs = (double[])xIn.Clone();
        ys = (double[])yIn.Clone();
        ds = new double[n];
        if (n < 2) return;
        double[] h = new double[n - 1];
        double[] delta = new double[n - 1];
        for (int i = 0; i < n - 1; i++) {
            h[i] = Math.Max(1e-6, xs[i + 1] - xs[i]);
            delta[i] = (ys[i + 1] - ys[i]) / h[i];
        }
        if (n == 2) {
            ds[0] = delta[0];
            ds[1] = delta[0];
            return;
        }
        for (int i = 1; i < n - 1; i++) {
            if (delta[i - 1] * delta[i] <= 0.0) {
                ds[i] = 0.0;
            } else {
                double w1 = 2.0 * h[i] + h[i - 1];
                double w2 = h[i] + 2.0 * h[i - 1];
                ds[i] = (w1 + w2) / (w1 / delta[i - 1] + w2 / delta[i]);
            }
        }
        ds[0] = EndSlope(h[0], h[1], delta[0], delta[1]);
        ds[n - 1] = EndSlope(h[n - 2], h[n - 3], delta[n - 2], delta[n - 3]);
    }

    private static double EndSlope(double h0, double h1, double del0, double del1) {
        double d = ((2.0 * h0 + h1) * del0 - h0 * del1) / (h0 + h1);
        if (Math.Sign(d) != Math.Sign(del0)) return 0.0;
        if (Math.Sign(del0) != Math.Sign(del1) && Math.Abs(d) > Math.Abs(3.0 * del0)) return 3.0 * del0;
        return d;
    }

    public double Eval(double x) {
        int n = xs.Length;
        if (n == 0) return Clamp01(x);
        if (x <= xs[0]) return Clamp01(ys[0]);
        if (x >= xs[n - 1]) return Clamp01(ys[n - 1]);
        int lo = 0, hi = n - 2;
        while (lo <= hi) {
            int mid = (lo + hi) >> 1;
            if (x < xs[mid]) hi = mid - 1;
            else if (x > xs[mid + 1]) lo = mid + 1;
            else { lo = mid; break; }
        }
        int i = Math.Max(0, Math.Min(n - 2, lo));
        double h = Math.Max(1e-6, xs[i + 1] - xs[i]);
        double t = (x - xs[i]) / h;
        double t2 = t * t, t3 = t2 * t;
        double h00 = 2.0 * t3 - 3.0 * t2 + 1.0;
        double h10 = t3 - 2.0 * t2 + t;
        double h01 = -2.0 * t3 + 3.0 * t2;
        double h11 = t3 - t2;
        return Clamp01(h00 * ys[i] + h10 * h * ds[i] + h01 * ys[i + 1] + h11 * h * ds[i + 1]);
    }

    private static double Clamp01(double v) {
        if (v < 0.0) return 0.0;
        if (v > 1.0) return 1.0;
        return v;
    }
}

public class CubeLut3D {
    public int Size;
    public double[] R, G, B;
    public double Amount = 1.0;

    public static CubeLut3D Load(string path, double amount) {
        if (string.IsNullOrEmpty(path) || !File.Exists(path)) return null;
        int n = 0;
        var rs = new List<double>();
        var gs = new List<double>();
        var bs = new List<double>();
        var inv = CultureInfo.InvariantCulture;
        foreach (string raw in File.ReadAllLines(path)) {
            string line = raw.Trim();
            if (line.Length == 0 || line.StartsWith("#")) continue;
            if (line.StartsWith("LUT_3D_SIZE")) {
                var tok = line.Split(new[] { ' ', '\t' }, StringSplitOptions.RemoveEmptyEntries);
                if (tok.Length >= 2) int.TryParse(tok[1], out n);
                continue;
            }
            if (line.StartsWith("TITLE") || line.StartsWith("DOMAIN_")) continue;
            var parts = line.Split(new[] { ' ', '\t' }, StringSplitOptions.RemoveEmptyEntries);
            if (parts.Length >= 3) {
                double rv, gv, bv;
                if (double.TryParse(parts[0], NumberStyles.Float, inv, out rv) &&
                    double.TryParse(parts[1], NumberStyles.Float, inv, out gv) &&
                    double.TryParse(parts[2], NumberStyles.Float, inv, out bv)) {
                    rs.Add(rv); gs.Add(gv); bs.Add(bv);
                }
            }
        }
        if (n < 2 || rs.Count != n * n * n) return null;
        return new CubeLut3D {
            Size = n,
            R = rs.ToArray(),
            G = gs.ToArray(),
            B = bs.ToArray(),
            Amount = Math.Max(0.0, Math.Min(1.0, amount))
        };
    }

    public void Eval(double r, double g, double b, out double ro, out double go, out double bo) {
        double sr = Math.Max(0.0, Math.Min(1.0, r)) * (Size - 1);
        double sg = Math.Max(0.0, Math.Min(1.0, g)) * (Size - 1);
        double sb = Math.Max(0.0, Math.Min(1.0, b)) * (Size - 1);
        int r0 = Math.Min(Size - 2, (int)Math.Floor(sr));
        int g0 = Math.Min(Size - 2, (int)Math.Floor(sg));
        int b0 = Math.Min(Size - 2, (int)Math.Floor(sb));
        int r1 = r0 + 1, g1 = g0 + 1, b1 = b0 + 1;
        double fr = sr - r0, fg = sg - g0, fb = sb - b0;
        int n = Size, nn = n * n;
        int i000 = b0 * nn + g0 * n + r0;
        int i100 = b0 * nn + g0 * n + r1;
        int i010 = b0 * nn + g1 * n + r0;
        int i110 = b0 * nn + g1 * n + r1;
        int i001 = b1 * nn + g0 * n + r0;
        int i101 = b1 * nn + g0 * n + r1;
        int i011 = b1 * nn + g1 * n + r0;
        int i111 = b1 * nn + g1 * n + r1;
        double w000 = (1 - fr) * (1 - fg) * (1 - fb);
        double w100 = fr * (1 - fg) * (1 - fb);
        double w010 = (1 - fr) * fg * (1 - fb);
        double w110 = fr * fg * (1 - fb);
        double w001 = (1 - fr) * (1 - fg) * fb;
        double w101 = fr * (1 - fg) * fb;
        double w011 = (1 - fr) * fg * fb;
        double w111 = fr * fg * fb;
        double lr = w000*R[i000] + w100*R[i100] + w010*R[i010] + w110*R[i110] + w001*R[i001] + w101*R[i101] + w011*R[i011] + w111*R[i111];
        double lg = w000*G[i000] + w100*G[i100] + w010*G[i010] + w110*G[i110] + w001*G[i001] + w101*G[i101] + w011*G[i011] + w111*G[i111];
        double lb = w000*B[i000] + w100*B[i100] + w010*B[i010] + w110*B[i110] + w001*B[i001] + w101*B[i101] + w011*B[i011] + w111*B[i111];
        ro = r + (lr - r) * Amount;
        go = g + (lg - g) * Amount;
        bo = b + (lb - b) * Amount;
    }
}

public class TezukaColorCalibrator {
    private static double Clamp01(double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); }
    private static double ToLin(double s) { return Math.Pow(Clamp01(s), 2.2); }
    private static double FromLin(double l) { return Math.Pow(Clamp01(l), 1.0 / 2.2); }

    private static PchipCurve FitChannelInverse(List<CalPatch> neutralPatches, int ch) {
        // Group measured values by expected level (0..255)
        var byExp = new SortedDictionary<int, List<double>>();
        foreach (var p in neutralPatches) {
            double ev = ch == 0 ? p.ExpR : (ch == 1 ? p.ExpG : p.ExpB);
            double mv = ch == 0 ? p.MeasR : (ch == 1 ? p.MeasG : p.MeasB);
            int key = (int)Math.Round(ev);
            if (!byExp.ContainsKey(key)) byExp[key] = new List<double>();
            byExp[key].Add(Clamp01(mv / 255.0));
        }

        var expList = new List<double>();
        var measList = new List<double>();
        foreach (var kv in byExp) {
            double sum = 0.0;
            foreach (double v in kv.Value) sum += v;
            expList.Add(Clamp01(kv.Key / 255.0));
            measList.Add(sum / kv.Value.Count);
        }

        // Pool Adjacent Violators (PAVA) isotonic regression on measured x(y) so inversion is strictly monotone
        int m = measList.Count;
        double[] xIso = new double[m];
        double[] wIso = new double[m];
        int[] startIdx = new int[m];
        int top = 0;
        for (int i = 0; i < m; i++) {
            xIso[top] = measList[i];
            wIso[top] = 1.0;
            startIdx[top] = i;
            top++;
            while (top >= 2 && xIso[top - 2] > xIso[top - 1]) {
                double nw = wIso[top - 2] + wIso[top - 1];
                xIso[top - 2] = (xIso[top - 2] * wIso[top - 2] + xIso[top - 1] * wIso[top - 1]) / nw;
                wIso[top - 2] = nw;
                top--;
            }
        }
        double[] measMono = new double[m];
        for (int b = 0; b < top; b++) {
            int s0 = startIdx[b];
            int s1 = (b + 1 < top) ? startIdx[b + 1] : m;
            for (int k = s0; k < s1; k++) measMono[k] = xIso[b];
        }

        // Merge knots with nearly-identical measured x (prevents steep vertical jumps on clipped/crushed tails)
        var fx = new List<double>();
        var fy = new List<double>();
        int idx = 0;
        while (idx < m) {
            double gxSum = measMono[idx];
            double gySum = expList[idx];
            int cnt = 1;
            int j = idx + 1;
            while (j < m && (measMono[j] - measMono[idx]) < 0.008) {
                gxSum += measMono[j];
                gySum += expList[j];
                cnt++;
                j++;
            }
            double mx = gxSum / cnt;
            double my = gySum / cnt;
            // Preserve exact black floor (y=0) and white ceiling (y=1) endpoints
            if (idx == 0 && expList[0] < 0.005) my = 0.0;
            if (j == m && expList[m - 1] > 0.995) my = 1.0;
            fx.Add(Clamp01(mx));
            fy.Add(Clamp01(my));
            idx = j;
        }

        // Ensure strict x separation for PCHIP
        for (int i = 1; i < fx.Count; i++) {
            if (fx[i] <= fx[i - 1] + 0.002) fx[i] = Math.Min(1.0, fx[i - 1] + 0.002);
        }
        if (fx.Count == 0 || fx[0] > 0.001) {
            fx.Insert(0, 0.0);
            fy.Insert(0, 0.0);
        }
        if (fx[fx.Count - 1] < 0.999) {
            fx.Add(1.0);
            fy.Add(1.0);
        }
        return new PchipCurve(fx.ToArray(), fy.ToArray());
    }

    // Solve neutral-preserving (row-sum = 1) ridge-regularized 3x3 matrix in GAMMA-encoded RGB space
    // (matching HDMI/YCbCr capture card color physics and preventing linear-light pow(1/2.2) pastel wash-out)
    private static double[,] FitColorMatrix(List<CalPatch> patches, PchipCurve rC, PchipCurve gC, PchipCurve bC, double strength) {
        double[,] M = new double[3, 3] { {1,0,0}, {0,1,0}, {0,0,1} };
        if (strength <= 1e-6) return M;

        const double lambda = 0.08;
        for (int c = 0; c < 3; c++) {
            int a = (c + 1) % 3;
            int b = (c + 2) % 3;
            double sAA = lambda, sAB = 0.0, sBB = lambda, sAY = 0.0, sBY = 0.0;
            foreach (var p in patches) {
                double w = 0.0;
                if (p.Group == "colorchecker") w = 1.8;
                else if (p.Group == "primary_100") w = 1.2;
                else if (p.Group == "primary_75") w = 0.7;
                else continue;

                double[] x = {
                    rC.Eval(p.MeasR / 255.0),
                    gC.Eval(p.MeasG / 255.0),
                    bC.Eval(p.MeasB / 255.0)
                };
                double[] t = {
                    Clamp01(p.ExpR / 255.0),
                    Clamp01(p.ExpG / 255.0),
                    Clamp01(p.ExpB / 255.0)
                };
                double da = x[a] - x[c];
                double db = x[b] - x[c];
                double dy = t[c] - x[c];
                sAA += w * da * da;
                sAB += w * da * db;
                sBB += w * db * db;
                sAY += w * da * dy;
                sBY += w * db * dy;
            }
            double det = sAA * sBB - sAB * sAB;
            double ma = 0.0, mb = 0.0;
            if (Math.Abs(det) > 1e-9) {
                ma = (sBB * sAY - sAB * sBY) / det;
                mb = (-sAB * sAY + sAA * sBY) / det;
            }
            // Allow stronger saturation recovery (negative off-diagonals) while preventing pastel wash-out (positive off-diagonals)
            ma = Math.Max(-0.30, Math.Min(0.18, ma)) * strength;
            mb = Math.Max(-0.30, Math.Min(0.18, mb)) * strength;
            M[c, a] = ma;
            M[c, b] = mb;
            M[c, c] = 1.0 - ma - mb;
        }
        return M;
    }

    private static void ApplyTransform(
        double r, double g, double b,
        PchipCurve rC, PchipCurve gC, PchipCurve bC, double[,] M,
        out double ro, out double go, out double bo
    ) {
        double r1 = rC.Eval(r);
        double g1 = gC.Eval(g);
        double b1 = bC.Eval(b);
        ro = Clamp01(M[0, 0] * r1 + M[0, 1] * g1 + M[0, 2] * b1);
        go = Clamp01(M[1, 0] * r1 + M[1, 1] * g1 + M[1, 2] * b1);
        bo = Clamp01(M[2, 0] * r1 + M[2, 1] * g1 + M[2, 2] * b1);
    }

    public static CalSummary BuildAndWriteCube(CalPatch[] patchesArr, string title, string cubePath, double matrixStrength, bool writeFile, string composePrevPath, double composePrevAmount) {
        var all = new List<CalPatch>(patchesArr);
        var neutral = new List<CalPatch>();
        foreach (var p in all) {
            if (p.Group == "greyscale" || p.Group == "pluge_black" || p.Group == "clip_white") {
                neutral.Add(p);
            }
        }
        var rC = FitChannelInverse(neutral, 0);
        var gC = FitChannelInverse(neutral, 1);
        var bC = FitChannelInverse(neutral, 2);
        var M  = FitColorMatrix(all, rC, gC, bC, matrixStrength);

        var sum = new CalSummary();
        double bn = 0, an = 0, bc = 0, ac = 0;
        int nn = 0, nc = 0;
        foreach (var p in all) {
            double ro, go, bo;
            ApplyTransform(p.MeasR / 255.0, p.MeasG / 255.0, p.MeasB / 255.0, rC, gC, bC, M, out ro, out go, out bo);
            double rA = ro * 255.0, gA = go * 255.0, bA = bo * 255.0;
            double eBefore = (Math.Abs(p.MeasR - p.ExpR) + Math.Abs(p.MeasG - p.ExpG) + Math.Abs(p.MeasB - p.ExpB)) / 3.0;
            double eAfter  = (Math.Abs(rA - p.ExpR) + Math.Abs(gA - p.ExpG) + Math.Abs(bA - p.ExpB)) / 3.0;
            if (p.Group == "greyscale") {
                bn += eBefore; an += eAfter; nn++;
                if (p.ExpR < 1.0) {
                    sum.BeforeBlk = (p.MeasR + p.MeasG + p.MeasB) / 3.0;
                    sum.AfterBlk  = (rA + gA + bA) / 3.0;
                } else if (p.ExpR > 254.0) {
                    sum.BeforeWht = (p.MeasR + p.MeasG + p.MeasB) / 3.0;
                    sum.AfterWht  = (rA + gA + bA) / 3.0;
                }
            } else if (p.Group == "colorchecker" || p.Group == "primary_75") {
                bc += eBefore; ac += eAfter; nc++;
            }
        }
        sum.BeforeNeutMae = nn > 0 ? bn / nn : 0.0;
        sum.AfterNeutMae  = nn > 0 ? an / nn : 0.0;
        sum.BeforeColorMae = nc > 0 ? bc / nc : 0.0;
        sum.AfterColorMae  = nc > 0 ? ac / nc : 0.0;
        var inv = CultureInfo.InvariantCulture;
        sum.MatrixSummary = string.Format(inv,
            "R=[{0:F3},{1:F3},{2:F3}] G=[{3:F3},{4:F3},{5:F3}] B=[{6:F3},{7:F3},{8:F3}]",
            M[0,0], M[0,1], M[0,2], M[1,0], M[1,1], M[1,2], M[2,0], M[2,1], M[2,2]);

        if (writeFile) {
            CubeLut3D prevLut = (!string.IsNullOrEmpty(composePrevPath))
                ? CubeLut3D.Load(composePrevPath, composePrevAmount)
                : null;
            const int N = 65;
            var sb = new StringBuilder(N * N * N * 30);
            sb.AppendFormat(inv, "TITLE \"{0}\"\n", title.Replace("\"", ""));
            sb.Append("LUT_3D_SIZE 65\n");
            sb.Append("DOMAIN_MIN 0.0 0.0 0.0\n");
            sb.Append("DOMAIN_MAX 1.0 1.0 1.0\n");
            for (int b = 0; b < N; b++) {
                double bv = (double)b / (N - 1);
                for (int g = 0; g < N; g++) {
                    double gv = (double)g / (N - 1);
                    for (int r = 0; r < N; r++) {
                        double rv = (double)r / (N - 1);
                        double ri = rv, gi = gv, bi = bv;
                        if (prevLut != null) {
                            prevLut.Eval(rv, gv, bv, out ri, out gi, out bi);
                        }
                        double ro, go, bo;
                        ApplyTransform(ri, gi, bi, rC, gC, bC, M, out ro, out go, out bo);
                        sb.AppendFormat(inv, "{0:F6} {1:F6} {2:F6}\n", ro, go, bo);
                    }
                }
            }
            File.WriteAllText(cubePath, sb.ToString(), new UTF8Encoding(false));
        }
        return sum;
    }
}
"@
Add-Type -TypeDefinition $solverCode -Language CSharp -ErrorAction Stop

# ============================================================================
# LOCATE ACTIVE OBS SCENE COLLECTION & MATCH INPUTS FROM JSON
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
    Write-Host "[ERROR] Active OBS scene JSON not found: $scenePath" -ForegroundColor Red
    exit 1
}
$sjPreview = Read-Utf8 $scenePath | ConvertFrom-Json

$inputKeys = @()
foreach ($prop in $calDoc.inputs.PSObject.Properties) {
    $k = $prop.Name.ToLowerInvariant()
    if ($InputFilter -ne "all" -and $k -ne $InputFilter) { continue }
    $inputKeys += $prop.Name
}
if ($inputKeys.Count -eq 0) {
    Write-Host "[ERROR] No matching inputs (filter='$InputFilter') found in calibration JSON." -ForegroundColor Red
    exit 1
}

$jobs = @()
foreach ($k in $inputKeys) {
    $entry = $calDoc.inputs.$k
    if (-not $entry -or -not $entry.patches -or @($entry.patches).Count -lt 11) {
        Write-Host "[WARN] Skipping input '$k' - missing calibration patches." -ForegroundColor Yellow
        continue
    }
    $meta = $entry.target
    $tKey = if ($meta -and $meta.target_key) { "$($meta.target_key)".ToLowerInvariant() } else { $k.ToLowerInvariant() }
    $vidPat = if ($meta -and $meta.usb_vid_pid) { [regex]::Escape("$($meta.usb_vid_pid)") } else { "" }
    $nameRx = if ($meta -and $meta.obs_match_regex) { "$($meta.obs_match_regex)" } else { "(?i)$tKey" }
    $filterName = if ($meta -and $meta.filter_name) { "$($meta.filter_name)" } else { "DVB-T $($tKey.ToUpper()) Calibrated LUT" }
    $lutFile = if ($meta -and $meta.lut_filename) { "$($meta.lut_filename)" } else { "dvbt_${tKey}_calibrated.cube" }
    $label = if ($meta -and $meta.label) { "$($meta.label)" } else { $tKey.ToUpper() }

    # Match OBS dshow_input source
    $matchedObj = $null
    foreach ($src in @($sjPreview.sources)) {
        if ($src.id -ne "dshow_input") { continue }
        $vid = if ($src.settings -and $src.settings.PSObject.Properties["video_device_id"]) { "$($src.settings.video_device_id)" } else { "" }
        if ($vidPat -and ($vid -match "(?i)$vidPat")) { $matchedObj = $src; break }
    }
    if (-not $matchedObj) {
        foreach ($src in @($sjPreview.sources)) {
            if ($src.id -ne "dshow_input") { continue }
            $vid = if ($src.settings -and $src.settings.PSObject.Properties["video_device_id"]) { "$($src.settings.video_device_id)" } else { "" }
            if ($vid -match '(?i)logitech') { continue }
            if ($src.name -match $nameRx) { $matchedObj = $src; break }
        }
    }
    if (-not $matchedObj) {
        Write-Host "[WARN] No OBS dshow_input source matched JSON input '$k' ($label) in $scenePath" -ForegroundColor Yellow
        continue
    }
    $matchedSrc = $matchedObj.name

    # Check if an enabled clut_filter .cube LUT is ALREADY active on this source (if so, compose L_new = L_delta(L_old) unless -Fresh!)
    $prevLutPath = ""
    $prevLutAmt  = 1.0
    if (-not $Fresh -and $matchedObj.PSObject.Properties["filters"] -and $null -ne $matchedObj.filters) {
        foreach ($f in @($matchedObj.filters)) {
            if ($f.id -eq "clut_filter" -and $f.enabled -eq $true -and $f.settings -and $f.settings.PSObject.Properties["image_path"]) {
                $candPath = "$($f.settings.image_path)" -replace '/', '\'
                if ($candPath -and (Test-Path -LiteralPath $candPath)) {
                    $prevLutPath = $candPath
                    if ($f.settings.PSObject.Properties["clut_amount"] -and $null -ne $f.settings.clut_amount) {
                        $prevLutAmt = [double]$f.settings.clut_amount
                    }
                    break
                }
            }
        }
    }
    $obsRange = if ($matchedObj.settings -and $matchedObj.settings.PSObject.Properties["color_range"]) { "$($matchedObj.settings.color_range)" } else { "default" }

    # Build C# CalPatch array
    $patchList = New-Object System.Collections.Generic.List[CalPatch]
    foreach ($p in @($entry.patches)) {
        $cp = New-Object CalPatch
        $cp.Group = "$($p.group)"
        $cp.ExpR = [double]$p.expected_rgb[0]; $cp.ExpG = [double]$p.expected_rgb[1]; $cp.ExpB = [double]$p.expected_rgb[2]
        $cp.MeasR = [double]$p.measured_rgb[0]; $cp.MeasG = [double]$p.measured_rgb[1]; $cp.MeasB = [double]$p.measured_rgb[2]
        $patchList.Add($cp)
    }

    $cubeWin = Join-Path $lutsDir $lutFile
    $cubeObs = $cubeWin -replace '\\', '/'
    $summary = [TezukaColorCalibrator]::BuildAndWriteCube($patchList.ToArray(), "DVB-T $label Auto-Calibrated", $cubeWin, $MatrixStrength, $false, $prevLutPath, $prevLutAmt)

    $jobs += [ordered]@{
        key           = $k
        label         = $label
        source_name   = $matchedSrc
        filter_name   = $filterName
        cube_win      = $cubeWin
        cube_obs      = $cubeObs
        prev_lut_path = $prevLutPath
        prev_lut_amt  = $prevLutAmt
        obs_range     = $obsRange
        patches       = $patchList.ToArray()
        summary       = $summary
    }
}

if ($jobs.Count -eq 0) {
    Write-Host "[ERROR] No OBS capture sources could be matched from $JsonPath" -ForegroundColor Red
    exit 1
}

Write-Host ""
Write-Host "[2/4] Computed Auto-Calibration (65x65x65 GPU 3D LUT, Amount=$Amount, Matrix=$MatrixStrength):" -ForegroundColor Yellow
foreach ($j in $jobs) {
    $s = $j.summary
    $modeTag = if ($j.prev_lut_path) { "COMPOSE on top of active LUT ($(Split-Path $j.prev_lut_path -Leaf), amt=$($j.prev_lut_amt))" } else { "FRESH (no active LUT)" }
    Write-Host "  * [$($j.key.ToUpper())] Source: '$($j.source_name)' -> Filter: '$($j.filter_name)'" -ForegroundColor Yellow
    Write-Host "      Mode:                $modeTag" -ForegroundColor Magenta
    if ($j.obs_range -ne "partial") {
        Write-Host "      OBS color_range:     '$($j.obs_range)' (HDMI is normally 'partial' 16-235; LUT compensates automatically)" -ForegroundColor DarkYellow
    }
    Write-Host ("      Black Floor (0%):    {0,5:F1} -> {1,5:F1}  (target 0.0)" -f $s.BeforeBlk, $s.AfterBlk) -ForegroundColor Cyan
    Write-Host ("      White Ceil (100%):   {0,5:F1} -> {1,5:F1}  (target 255.0)" -f $s.BeforeWht, $s.AfterWht) -ForegroundColor Cyan
    Write-Host ("      Neutral Grey MAE:    {0,5:F2} -> {1,5:F2}  RGB" -f $s.BeforeNeutMae, $s.AfterNeutMae) -ForegroundColor Green
    Write-Host ("      ColorChecker MAE:    {0,5:F2} -> {1,5:F2}  RGB" -f $s.BeforeColorMae, $s.AfterColorMae) -ForegroundColor Green
    Write-Host ("      Color Matrix:        {0}" -f $s.MatrixSummary) -ForegroundColor Gray
    Write-Host ("      LUT Path:            {0}" -f $j.cube_obs) -ForegroundColor Gray
}

if ($DryRun) {
    Write-Host ""
    Write-Host "[DRY-RUN] Preview complete - no files modified." -ForegroundColor Yellow
    exit 0
}

$wasRunning = $false
if (-not (Ensure-ObsClosed ([ref]$wasRunning) ([ref]$obsExe))) { exit 1 }

# ============================================================================
# BACKUP OBS SCENE COLLECTION + PRIOR .CUBE LUTS + WRITE NEW .CUBE LUTS
# ============================================================================
$stamp = Get-Date -Format "yyyyMMdd_HHmmss"
$bkDir = Join-Path $backupsRoot $stamp
New-Item -ItemType Directory -Path $bkDir -Force | Out-Null
New-Item -ItemType Directory -Path $lutsDir -Force | Out-Null

$sceneBk = "scene_$activeSceneFile.json"
Copy-Item -Path $scenePath -Destination (Join-Path $bkDir $sceneBk) -Force
Copy-Item -Path $JsonPath -Destination (Join-Path $bkDir "source_calibration.json") -Force
$backupFiles = @([ordered]@{ original_path = $scenePath; backup_name = $sceneBk })
foreach ($j in $jobs) {
    if ($j.prev_lut_path -and (Test-Path -LiteralPath $j.prev_lut_path)) {
        $prevLeaf = "prev_$($j.key)_" + (Split-Path $j.prev_lut_path -Leaf)
        $prevBkPath = Join-Path $bkDir $prevLeaf
        Copy-Item -Path $j.prev_lut_path -Destination $prevBkPath -Force
        $j.prev_lut_backup = $prevBkPath
        $backupFiles += [ordered]@{ original_path = $j.prev_lut_path; backup_name = $prevLeaf }
    } else {
        $j.prev_lut_backup = ""
    }
}
$manifest = [ordered]@{
    created        = (Get-Date).ToString("o")
    obs_root       = $obsRoot
    scene_file     = $activeSceneFile
    source_json    = $JsonPath
    files          = $backupFiles
}
Write-Utf8NoBom (Join-Path $bkDir "backup_manifest.json") ($manifest | ConvertTo-Json -Depth 6)
Write-Utf8NoBom $latestPtr $bkDir
Write-Host "[3/4] Backup saved (scene + prior LUTs): $bkDir" -ForegroundColor Green

foreach ($j in $jobs) {
    $composeSrc = if ($j.prev_lut_backup) { $j.prev_lut_backup } else { $j.prev_lut_path }
    $null = [TezukaColorCalibrator]::BuildAndWriteCube($j.patches, "DVB-T $($j.label) Auto-Calibrated", $j.cube_win, $MatrixStrength, $true, $composeSrc, $j.prev_lut_amt)
    Write-Host "  [lut] Wrote 65x65x65 $($j.cube_win)" -ForegroundColor Green
}

Write-Host "[4/4] Installing GPU Apply LUT (clut_filter) filters in OBS scene collection..." -ForegroundColor Cyan
$sj = Read-Utf8 $scenePath | ConvertFrom-Json
foreach ($j in $jobs) {
    $src = @($sj.sources) | Where-Object { $_.name -eq $j.source_name -and $_.id -eq "dshow_input" } | Select-Object -First 1
    if (-not $src) { continue }
    $existingFilters = @()
    if ($src.PSObject.Properties["filters"] -and $null -ne $src.filters) {
        $existingFilters = @($src.filters)
    }
    $hit = $existingFilters | Where-Object { $_.name -eq $j.filter_name -or ($_.id -eq "clut_filter" -and $_.settings.image_path -eq $j.cube_obs) } | Select-Object -First 1
    if ($hit) {
        $hit.name = $j.filter_name
        $hit.enabled = $true
        $hit.settings.image_path = $j.cube_obs
        $hit.settings.clut_amount = $Amount
        Write-Host "  [updated] '$($j.source_name)' -> '$($j.filter_name)'" -ForegroundColor Green
    } else {
        $newFilter = [PSCustomObject]@{
            prev_ver     = 503316480
            name         = $j.filter_name
            uuid         = [guid]::NewGuid().ToString()
            id           = "clut_filter"
            versioned_id = "clut_filter"
            settings     = [PSCustomObject]@{
                image_path  = $j.cube_obs
                clut_amount = $Amount
            }
            mixers       = 0
            sync         = 0
            flags        = 0
            volume       = 1.0
            balance      = 0.5
            enabled      = $true
            muted        = $false
            "push-to-mute"       = $false
            "push-to-mute-delay" = 0
            "push-to-talk"       = $false
            "push-to-talk-delay" = 0
            hotkeys      = [PSCustomObject]@{}
            deinterlace_mode        = 0
            deinterlace_field_order = 0
            monitoring_type         = 0
            private_settings        = [PSCustomObject]@{}
        }
        $updated = @($existingFilters) + @($newFilter)
        if ($src.PSObject.Properties["filters"]) {
            $src.filters = $updated
        } else {
            $src | Add-Member -NotePropertyName "filters" -NotePropertyValue $updated -Force
        }
        Write-Host "  [added]   '$($j.source_name)' -> '$($j.filter_name)'" -ForegroundColor Green
    }
}

Write-Utf8NoBom $scenePath ($sj | ConvertTo-Json -Depth 100)
Relaunch-Obs $wasRunning $obsExe

Write-Host ""
Write-Host "Done! Auto-calibrated GPU 3D LUT filter(s) installed in OBS (0% CPU)." -ForegroundColor Green
Write-Host "  * Toggle live in OBS: Right-click source -> Filters -> click eyeball icon or adjust Amount." -ForegroundColor Gray
Write-Host "  * Full rollback:      powershell -ExecutionPolicy Bypass -File .\obs_color_calibrate.ps1 -Revert" -ForegroundColor White
