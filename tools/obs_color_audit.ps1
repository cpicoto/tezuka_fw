<#
.SYNOPSIS
  Read-only OBS Studio & USB-HDMI Capture Color Pipeline Auditor (Windows)
.DESCRIPTION
  Inspects OBS Studio active profile, scene capture sources, color/LUT filters,
  latest OBS log negotiation lines, USB video capture hardware (VID/PID/driver),
  and DirectShow IAMVideoProcAmp registers (Brightness, Contrast, Hue, Saturation,
  White Balance, Gamma) without interrupting an active OBS broadcast.
  Every DirectShow probe runs with a strict timeout so busy/virtual cameras can
  never hang the script. Writes a sanitized JSON report (stream keys redacted).
.EXAMPLE
  powershell -ExecutionPolicy Bypass -File .\obs_color_audit.ps1
  powershell -ExecutionPolicy Bypass -File .\obs_color_audit.ps1 -OutDir "C:\logs"
  powershell -ExecutionPolicy Bypass -File .\obs_color_audit.ps1 -SkipDirectShow
#>
param(
    [string]$OutDir = "",
    [switch]$SkipDirectShow
)

$ErrorActionPreference = "SilentlyContinue"
$stamp = Get-Date -Format "yyyyMMdd_HHmmss"

if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $dl = Join-Path $env:USERPROFILE "Downloads"
    if (Test-Path $dl) { $OutDir = $dl } else { $OutDir = (Get-Location).Path }
}
if (-not (Test-Path $OutDir)) { New-Item -ItemType Directory -Force -Path $OutDir | Out-Null }
$outPath = Join-Path $OutDir "repeater_obs_color_audit_$stamp.json"

Write-Host "[audit] Starting read-only OBS + USB-HDMI color space audit..." -ForegroundColor Cyan

function Sanitize-Line([string]$s) {
    if (-not $s) { return "" }
    $r = $s -replace '(?i)(key|password|token|secret|auth)\s*[:=]\s*\S+', '$1=<redacted>'
    $r = $r -replace 'rtmp(s)?://\S+', 'rtmp://<redacted>'
    $r = $r -replace 'srt://\S+', 'srt://<redacted>'
    return $r
}

# 1. Detect OBS config directory (standard %APPDATA% + portable mode if obs64.exe is running)
Write-Host "[1/6] Locating OBS Studio configuration & running process..." -ForegroundColor Gray
$obsRoots = @()
$defaultObs = Join-Path $env:APPDATA "obs-studio"
if (Test-Path $defaultObs) { $obsRoots += $defaultObs }

$obsProcs = @()
try {
    $procs = @(Get-CimInstance Win32_Process -Filter "Name='obs64.exe' OR Name='obs32.exe'")
    foreach ($pr in $procs) {
        $obsProcs += [ordered]@{
            name = $pr.Name
            pid = $pr.ProcessId
            exe = $pr.ExecutablePath
            cmdline = (Sanitize-Line $pr.CommandLine)
        }
        if ($pr.ExecutablePath) {
            # Portable OBS stores config at <obs-install-root>\config\obs-studio
            $binDir = Split-Path $pr.ExecutablePath -Parent       # ...\bin\64bit
            $instRoot = Split-Path (Split-Path $binDir -Parent) -Parent
            $portCfg = Join-Path $instRoot "config\obs-studio"
            if ((Test-Path $portCfg) -and ($obsRoots -notcontains $portCfg)) {
                $obsRoots += $portCfg
            }
        }
    }
} catch {}

# 2. OBS Global Settings, Profiles, Encoders, Scenes & Latest Logs (fast file reads)
Write-Host "[2/6] Reading OBS profiles, active profile/scene, and encoder configs..." -ForegroundColor Gray
$obsActive = @()
$obsProfiles = @()
$obsSources = @()
$obsLogExcerpts = @()

foreach ($obsRoot in $obsRoots) {
    # global.ini tells us the currently active Profile & SceneCollection
    $gIni = Join-Path $obsRoot "global.ini"
    if (-not (Test-Path $gIni)) { $gIni = Join-Path $obsRoot "user.ini" }
    if (Test-Path $gIni) {
        $act = [ordered]@{ obs_root = $obsRoot }
        foreach ($raw in (Get-Content $gIni)) {
            $line = $raw.Trim()
            if ($line -match '^(Profile|ProfileDir|SceneCollection|SceneCollectionFile)=(.*)$') {
                $act[$Matches[1]] = $Matches[2].Trim()
            }
        }
        $obsActive += $act
    }

    # Profiles
    $profilesDir = Join-Path $obsRoot "basic\profiles"
    if (Test-Path $profilesDir) {
        foreach ($pdir in (Get-ChildItem $profilesDir -Directory)) {
            $iniPath = Join-Path $pdir.FullName "basic.ini"
            if (-not (Test-Path $iniPath)) { continue }
            $sec = ""
            $parsed = [ordered]@{
                obs_root = $obsRoot
                profile = $pdir.Name
                video = [ordered]@{}
                output = [ordered]@{}
                adv_out = [ordered]@{}
                encoder_jsons = [ordered]@{}
            }
            foreach ($raw in (Get-Content $iniPath)) {
                $line = $raw.Trim()
                if ($line -match '^\[(.+)\]$') { $sec = $Matches[1]; continue }
                if ($line -notmatch '^([^=]+)=(.*)$') { continue }
                $k = $Matches[1].Trim(); $v = $Matches[2].Trim()
                if ($k -match '(?i)key|pass|token|secret|url|path') { $v = "<redacted>" }
                if ($sec -eq "Video") { $parsed.video[$k] = $v }
                elseif ($sec -eq "Output" -or $sec -eq "SimpleOutput") { $parsed.output["$sec.$k"] = $v }
                elseif ($sec -eq "AdvOut") {
                    if ($k -match '(?i)Enc|FF|Rec|Track|Rescale|Bitrate|Color|Mux|Video|Rate|Preset|Profile|Tune|Opts|Mode') {
                        $parsed.adv_out[$k] = $v
                    }
                }
            }
            # Also read streamEncoder.json / recordEncoder.json if present (x264opts, NVENC settings, VUI flags)
            foreach ($ej in @("streamEncoder.json", "recordEncoder.json")) {
                $ejPath = Join-Path $pdir.FullName $ej
                if (Test-Path $ejPath) {
                    try {
                        $parsed.encoder_jsons[$ej] = (Get-Content $ejPath -Raw | ConvertFrom-Json)
                    } catch {}
                }
            }
            $obsProfiles += $parsed
        }
    }

    # Scenes
    Write-Host "[3/6] Reading OBS scene collections & capture source color settings..." -ForegroundColor Gray
    $scenesDir = Join-Path $obsRoot "basic\scenes"
    if (Test-Path $scenesDir) {
        foreach ($sf in (Get-ChildItem $scenesDir -Filter "*.json")) {
            try {
                $sj = Get-Content $sf.FullName -Raw | ConvertFrom-Json
                foreach ($src in @($sj.sources)) {
                    $isCap = ($src.id -in @("dshow_input", "ffmpeg_source", "ndi_source", "decklink-input", "vlc_source"))
                    $filters = @()
                    foreach ($fl in @($src.filters)) {
                        $filters += [ordered]@{
                            name = $fl.name
                            id = $fl.id
                            enabled = $fl.enabled
                            settings = $fl.settings
                        }
                    }
                    if ($isCap -or ($filters.Count -gt 0)) {
                        $st = [ordered]@{}
                        if ($src.settings) {
                            foreach ($prop in $src.settings.PSObject.Properties) {
                                $pn = $prop.Name
                                if ($pn -match '(?i)video_device_id|color_space|color_range|video_format|resolution|frame_interval|buffering|autorotation|flip|hw_decode|input_format|res_type|last_video_device_id|gamma|contrast|brightness|saturation|hue_shift|color_multiply|color_add|active|s_video') {
                                    $st[$pn] = $prop.Value
                                }
                            }
                        }
                        $obsSources += [ordered]@{
                            obs_root = $obsRoot
                            collection = $sf.BaseName
                            name = $src.name
                            id = $src.id
                            settings = $st
                            filters = $filters
                        }
                    }
                }
            } catch {}
        }
    }

    # Latest 2 OBS logs (non-locking ReadWrite open + bounded read so multi-week 24/7 logs never stall)
    Write-Host "[4/6] Scanning latest OBS logs for color/format negotiation..." -ForegroundColor Gray
    $logsDir = Join-Path $obsRoot "logs"
    if (Test-Path $logsDir) {
        $latestLogs = Get-ChildItem $logsDir -Filter "*.txt" | Sort-Object LastWriteTime -Descending | Select-Object -First 2
        foreach ($lf in $latestLogs) {
            $hits = @()
            try {
                $fs = New-Object System.IO.FileStream($lf.FullName, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
                $sr = New-Object System.IO.StreamReader($fs)
                $lineNum = 0
                while (-not $sr.EndOfStream -and $lineNum -lt 3000 -and $hits.Count -lt 150) {
                    $line = $sr.ReadLine()
                    $lineNum++
                    if ($line -match '(?i)OBS \d|video settings reset|format:|color space|color range|yuv|dshow|video device:|using video device|NVENC|x264|ffmpeg|bitrate|encoder|output.*start|resolution:|fps:|color_primaries|color_trc|colorspace') {
                        $hits += (Sanitize-Line $line)
                    }
                }
                $sr.Close(); $fs.Close()
            } catch {}
            $obsLogExcerpts += [ordered]@{
                obs_root = $obsRoot
                file = $lf.Name
                size_bytes = $lf.Length
                modified = $lf.LastWriteTime.ToString("yyyy-MM-dd HH:mm:ss")
                matched_lines = $hits
            }
        }
    }
}

# 5. Fast OS, GPU & USB Capture PnP Hardware Query (WQL-filtered)
Write-Host "[5/6] Querying OS, GPU & USB capture adapter hardware..." -ForegroundColor Gray
$osInfo = Get-CimInstance Win32_OperatingSystem | Select-Object Caption, Version, OSArchitecture
$gpus = @(Get-CimInstance Win32_VideoController | Select-Object Name, DriverVersion, DriverDate, CurrentHorizontalResolution, CurrentVerticalResolution)
$usbCaps = @(Get-CimInstance Win32_PnPEntity -Filter "PNPClass='Camera' OR PNPClass='Image' OR PNPClass='MEDIA'" |
    Select-Object Name, Manufacturer, PNPClass, DeviceID, Status)

# 6. DirectShow IAMVideoProcAmp Hardware Register Audit (per-device 2.5s timeout so busy devices never hang)
$dshowProbes = @()
if ($SkipDirectShow) {
    Write-Host "[6/6] Skipping DirectShow hardware register probe (-SkipDirectShow)." -ForegroundColor Gray
    $dshowProbes = @(@{ Skipped = $true })
} else {
    Write-Host "[6/6] Probing DirectShow IAMVideoProcAmp registers (2.5s timeout per device)..." -ForegroundColor Gray
    $comCode = @"
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Threading;

public class DsColorProbeV2 {
    static readonly Guid CLSID_SystemDeviceEnum = new Guid("62be5d10-60eb-11d0-bd3b-00a0c911ce86");
    static readonly Guid CLSID_VideoInputCat    = new Guid("860bb310-5d01-11d0-bd3b-00a0c911ce86");
    static readonly Guid IID_IPropertyBag       = new Guid("55272a00-42cb-11ce-8135-00aa004bb851");
    static readonly Guid IID_IBaseFilter        = new Guid("56a86895-0ad4-11ce-b03a-0020af0ba770");

    [ComImport, Guid("29840822-5b84-11d0-bd3b-00a0c911ce86"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface ICreateDevEnum {
        [PreserveSig] int CreateClassEnumerator([In] ref Guid pType, [Out] out IEnumMoniker ppEnum, [In] int dwFlags);
    }
    [ComImport, Guid("00000102-0000-0000-C000-000000000046"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IEnumMoniker {
        [PreserveSig] int Next([In] int celt, [Out, MarshalAs(UnmanagedType.LPArray, SizeParamIndex = 0)] IMoniker[] rgelt, [Out] out int pceltFetched);
        [PreserveSig] int Skip([In] int celt);
        [PreserveSig] int Reset();
        [PreserveSig] int Clone([Out] out IEnumMoniker ppenum);
    }
    [ComImport, Guid("0000000f-0000-0000-C000-000000000046"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IMoniker {
        [PreserveSig] int GetClassID(out Guid pClassID);
        [PreserveSig] int IsDirty();
        [PreserveSig] int Load(IntPtr pStm);
        [PreserveSig] int Save(IntPtr pStm, bool fClearDirty);
        [PreserveSig] int GetSizeMax(out long pcbSize);
        [PreserveSig] int BindToObject(IntPtr pbc, IntPtr pmkToLeft, [In] ref Guid riidResult, [Out, MarshalAs(UnmanagedType.IUnknown)] out object ppvResult);
        [PreserveSig] int BindToStorage(IntPtr pbc, IntPtr pmkToLeft, [In] ref Guid riid, [Out, MarshalAs(UnmanagedType.IUnknown)] out object ppvObj);
    }
    [ComImport, Guid("55272a00-42cb-11ce-8135-00aa004bb851"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IPropertyBag {
        [PreserveSig] int Read([In, MarshalAs(UnmanagedType.LPWStr)] string pszPropName, [In, Out] ref object pVar, IntPtr pErrorLog);
        [PreserveSig] int Write([In, MarshalAs(UnmanagedType.LPWStr)] string pszPropName, [In] ref object pVar);
    }
    [ComImport, Guid("c6e13360-30ac-11d0-a18c-00a0c9118956"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IAMVideoProcAmp {
        [PreserveSig] int GetRange(int Property, out int pMin, out int pMax, out int pSteppingDelta, out int pDefault, out int pCapsFlags);
        [PreserveSig] int Set(int Property, int lValue, int Flags);
        [PreserveSig] int Get(int Property, out int lValue, out int Flags);
    }

    public class PropInfo {
        public string Name;
        public int Current, Default, Min, Max, Step;
        public bool IsAuto;
        public bool DiffersFromDefault;
    }
    public class DevInfo {
        public string FriendlyName;
        public string DevicePath;
        public List<PropInfo> VideoProcAmp = new List<PropInfo>();
        public bool TimedOut;
        public string Note;
    }

    static readonly string[] PropNames = new string[] {
        "Brightness", "Contrast", "Hue", "Saturation", "Sharpness",
        "Gamma", "ColorEnable", "WhiteBalance", "BacklightCompensation", "Gain"
    };

    static List<string[]> EnumNamesWithTimeout(int timeoutMs) {
        var names = new List<string[]>();
        var th = new Thread(() => {
            try {
                Type t = Type.GetTypeFromCLSID(CLSID_SystemDeviceEnum);
                var devEnum = (ICreateDevEnum)Activator.CreateInstance(t);
                Guid cat = CLSID_VideoInputCat;
                IEnumMoniker enumMon;
                if (devEnum.CreateClassEnumerator(ref cat, out enumMon, 0) != 0 || enumMon == null) return;
                IMoniker[] mons = new IMoniker[1];
                int fetched;
                while (enumMon.Next(1, mons, out fetched) == 0 && fetched > 0 && mons[0] != null) {
                    string fn = "", dp = "";
                    try {
                        Guid iidBag = IID_IPropertyBag;
                        object bagObj;
                        if (mons[0].BindToStorage(IntPtr.Zero, IntPtr.Zero, ref iidBag, out bagObj) == 0 && bagObj != null) {
                            var bag = (IPropertyBag)bagObj;
                            object vName = null, vPath = null;
                            if (bag.Read("FriendlyName", ref vName, IntPtr.Zero) == 0 && vName != null) fn = vName.ToString();
                            if (bag.Read("DevicePath", ref vPath, IntPtr.Zero) == 0 && vPath != null) dp = vPath.ToString();
                            Marshal.ReleaseComObject(bagObj);
                        }
                    } catch {} finally { Marshal.ReleaseComObject(mons[0]); }
                    names.Add(new string[] { fn, dp });
                }
                Marshal.ReleaseComObject(enumMon);
                Marshal.ReleaseComObject(devEnum);
            } catch {}
        });
        th.IsBackground = true;
        th.SetApartmentState(ApartmentState.MTA);
        th.Start();
        th.Join(timeoutMs);
        return names;
    }

    static DevInfo ProbeIndexWithTimeout(int targetIdx, string fn, string dp, int timeoutMs) {
        var di = new DevInfo { FriendlyName = fn, DevicePath = dp };
        string lower = (fn ?? "").ToLowerInvariant();
        if (lower.Contains("virtual") || lower.Contains("obs-camera") || lower.Contains("ndi")) {
            di.Note = "Skipped virtual camera to avoid driver hang";
            return di;
        }
        var th = new Thread(() => {
            try {
                Type t = Type.GetTypeFromCLSID(CLSID_SystemDeviceEnum);
                var devEnum = (ICreateDevEnum)Activator.CreateInstance(t);
                Guid cat = CLSID_VideoInputCat;
                IEnumMoniker enumMon;
                if (devEnum.CreateClassEnumerator(ref cat, out enumMon, 0) != 0 || enumMon == null) return;
                IMoniker[] mons = new IMoniker[1];
                int fetched, idx = 0;
                while (enumMon.Next(1, mons, out fetched) == 0 && fetched > 0 && mons[0] != null) {
                    if (idx == targetIdx) {
                        try {
                            Guid iidFlt = IID_IBaseFilter;
                            object fltObj;
                            if (mons[0].BindToObject(IntPtr.Zero, IntPtr.Zero, ref iidFlt, out fltObj) == 0 && fltObj != null) {
                                var amp = fltObj as IAMVideoProcAmp;
                                if (amp != null) {
                                    for (int p = 0; p < PropNames.Length; p++) {
                                        int mn, mx, st, df, caps, cur, fl;
                                        if (amp.GetRange(p, out mn, out mx, out st, out df, out caps) == 0) {
                                            if (amp.Get(p, out cur, out fl) != 0) { cur = df; fl = 0; }
                                            di.VideoProcAmp.Add(new PropInfo {
                                                Name = PropNames[p],
                                                Current = cur, Default = df, Min = mn, Max = mx, Step = st,
                                                IsAuto = (fl & 1) != 0,
                                                DiffersFromDefault = (cur != df)
                                            });
                                        }
                                    }
                                } else {
                                    di.Note = "Device does not expose IAMVideoProcAmp";
                                }
                                Marshal.ReleaseComObject(fltObj);
                            } else {
                                di.Note = "BindToObject failed (device may be exclusively locked)";
                            }
                        } catch (Exception ex) {
                            di.Note = ex.Message;
                        } finally {
                            Marshal.ReleaseComObject(mons[0]);
                        }
                        break;
                    } else {
                        Marshal.ReleaseComObject(mons[0]);
                    }
                    idx++;
                }
                Marshal.ReleaseComObject(enumMon);
                Marshal.ReleaseComObject(devEnum);
            } catch (Exception ex) {
                di.Note = ex.Message;
            }
        });
        th.IsBackground = true;
        th.SetApartmentState(ApartmentState.MTA);
        th.Start();
        if (!th.Join(timeoutMs)) {
            di.TimedOut = true;
            di.Note = "Timed out after " + timeoutMs + " ms (likely busy in OBS)";
        }
        return di;
    }

    public static List<DevInfo> ProbeAll() {
        var list = new List<DevInfo>();
        var devs = EnumNamesWithTimeout(3000);
        for (int i = 0; i < devs.Count; i++) {
            list.Add(ProbeIndexWithTimeout(i, devs[i][0], devs[i][1], 2500));
        }
        return list;
    }
}
"@
    try {
        Add-Type -TypeDefinition $comCode -Language CSharp -ErrorAction Stop
        $dshowProbes = @([DsColorProbeV2]::ProbeAll())
    } catch {
        $dshowProbes = @(@{ Error = $_.Exception.Message })
    }
}

# 7. Quick Automated Findings Summary
$findings = @()
if ($obsRoots.Count -eq 0) {
    $findings += "No OBS config directory found under $env:APPDATA\obs-studio or running obs64.exe portable path."
}
foreach ($p in $obsProfiles) {
    $cs = $p.video["ColorSpace"]; $cr = $p.video["ColorRange"]; $cf = $p.video["ColorFormat"]
    if ($cs -and $cs -ne "709") { $findings += "OBS Profile '$($p.profile)' uses ColorSpace=$cs (expected 709 for 1080p HD)." }
    if ($cr -and $cr -ne "Partial") { $findings += "OBS Profile '$($p.profile)' uses ColorRange=$cr (expected Partial/Limited for broadcast DVB-T)." }
    if ($cf -and $cf -ne "NV12") { $findings += "OBS Profile '$($p.profile)' uses ColorFormat=$cf." }
}
foreach ($s in $obsSources) {
    if ($s.id -eq "dshow_input") {
        $scs = $s.settings["color_space"]; $scr = $s.settings["color_range"]; $svf = $s.settings["video_format"]
        if (-not $scs -or $scs -eq "default" -or $scs -eq "601") {
            $findings += "OBS Capture Source '$($s.name)' has color_space='$scs' (recommend explicit '709' for 1080p HDMI)."
        }
        if (-not $scr -or $scr -eq "default" -or $scr -eq "full") {
            $findings += "OBS Capture Source '$($s.name)' has color_range='$scr' (recommend explicit 'partial'/Limited for HDMI STB/IRD)."
        }
        if ($svf -eq 101 -or "$svf" -match "(?i)mjpeg") {
            $findings += "OBS Capture Source '$($s.name)' is using MJPEG video_format (switch to NV12 or YUY2 if capture dongle supports it at 1080p30)."
        }
    }
}
foreach ($d in $dshowProbes) {
    foreach ($vp in @($d.VideoProcAmp)) {
        if ($vp.DiffersFromDefault) {
            $findings += "Hardware DirectShow '$($d.FriendlyName)' $($vp.Name)=$($vp.Current) differs from factory default ($($vp.Default))!"
        }
    }
}

$report = [ordered]@{
    timestamp = (Get-Date -Format "yyyy-MM-dd HH:mm:ss")
    obs_roots = $obsRoots
    obs_processes = $obsProcs
    obs_active = $obsActive
    os = $osInfo
    gpus = $gpus
    usb_capture_hardware = $usbCaps
    directshow_videoprocamp = $dshowProbes
    obs_profiles = $obsProfiles
    obs_capture_sources = $obsSources
    obs_log_excerpts = $obsLogExcerpts
    auto_findings = $findings
}

$report | ConvertTo-Json -Depth 10 | Out-File -FilePath $outPath -Encoding utf8
Write-Host ""
Write-Host "[audit] Saved report to: $outPath" -ForegroundColor Green
if ($findings.Count -gt 0) {
    Write-Host "[audit] Key Findings:" -ForegroundColor Yellow
    foreach ($f in $findings) { Write-Host "  - $f" -ForegroundColor Yellow }
} else {
    Write-Host "[audit] No obvious config mismatches flagged — share the JSON for deeper analysis." -ForegroundColor Cyan
}
