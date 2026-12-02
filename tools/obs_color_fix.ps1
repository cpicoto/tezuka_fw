<#
.SYNOPSIS
  Apply or Revert Recommended OBS Studio + USB-HDMI Color Pipeline Settings (Windows)
.DESCRIPTION
  Safely backs up current OBS scene collection(s), profile basic.ini, and live
  DirectShow IAMVideoProcAmp hardware registers (Brightness, Contrast, Hue,
  Saturation), then applies recommended Rec. 709 / Limited-range color settings:
    1. OBS Video Profile (basic.ini): ensures ColorFormat=NV12, ColorSpace=709,
       ColorRange=Partial.
    2. OBS Active Scene Collection (dshow_input HDMI capture sources):
       - Sets color_space = "709" and color_range = "partial" (Limited 16-235).
       - Queries DirectShow IAMStreamConfig on each capture adapter: if the
         adapter supports uncompressed YUY2 (301) or NV12 (201) at 1920x1080
         >= 30 fps (e.g. MacroSilicon MS2130 on USB 3.0), switches video_format
         from MJPEG (400) to YUY2/NV12; otherwise keeps MJPEG (400) (e.g. MS2109
         on USB 2.0) so capture FPS never drops.
    3. DirectShow IAMVideoProcAmp hardware registers:
       - Resets off-default Brightness/Contrast/Hue/Saturation back to each
         adapter's true factory defaults (e.g. USB2 Video MS2130: Brightness
         61 -> 50, Contrast 46 -> 50).
  All previous OBS files and hardware register values are saved under
  %APPDATA%\obs-studio\color_fix_backups\<timestamp>\ so -Revert restores
  everything identically in one command.
.EXAMPLE
  # Preview changes without modifying anything:
  powershell -ExecutionPolicy Bypass -File .\obs_color_fix.ps1 -DryRun

  # Backup + apply recommended settings (prompts to close/relaunch OBS if running):
  powershell -ExecutionPolicy Bypass -File .\obs_color_fix.ps1

  # Backup + apply, automatically closing and relaunching OBS:
  powershell -ExecutionPolicy Bypass -File .\obs_color_fix.ps1 -RestartOBS

  # Revert to the most recent backup (restores OBS files + DirectShow registers):
  powershell -ExecutionPolicy Bypass -File .\obs_color_fix.ps1 -Revert

  # Revert from a specific backup folder:
  powershell -ExecutionPolicy Bypass -File .\obs_color_fix.ps1 -Revert -BackupDir "<path>"
#>
param(
    [switch]$DryRun,
    [switch]$Revert,
    [switch]$RestartOBS,
    [switch]$KeepMjpeg,
    [switch]$AllCollections,
    [string]$BackupDir = ""
)

$ErrorActionPreference = "Stop"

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

$backupsRoot = Join-Path $obsRoot "color_fix_backups"
$latestPtr   = Join-Path $backupsRoot "latest.txt"

# --- Inline C# DirectShow helper (IAMVideoProcAmp read/set + IAMStreamConfig 1080p30 check, with timeouts) ---
$comCode = @"
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Threading;

public class DsColorCtrl {
    static readonly Guid CLSID_SystemDeviceEnum = new Guid("62be5d10-60eb-11d0-bd3b-00a0c911ce86");
    static readonly Guid CLSID_VideoInputCat    = new Guid("860bb310-5d01-11d0-bd3b-00a0c911ce86");
    static readonly Guid IID_IPropertyBag       = new Guid("55272a00-42cb-11ce-8135-00aa004bb851");
    static readonly Guid IID_IBaseFilter        = new Guid("56a86895-0ad4-11ce-b03a-0020af0ba770");
    static readonly Guid MEDIASUBTYPE_YUY2      = new Guid("32595559-0000-0010-8000-00aa00389b71");
    static readonly Guid MEDIASUBTYPE_NV12      = new Guid("3231564e-0000-0010-8000-00aa00389b71");
    static readonly Guid MEDIASUBTYPE_MJPG      = new Guid("47504a4d-0000-0010-8000-00aa00389b71");
    static readonly Guid FORMAT_VideoInfo       = new Guid("05589f80-c356-11ce-bf01-00aa0055595a");
    static readonly Guid FORMAT_VideoInfo2      = new Guid("f72a76a0-eb0a-11d0-ace4-0000c0cc16ba");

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
    [ComImport, Guid("56a86895-0ad4-11ce-b03a-0020af0ba770"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IBaseFilter {
        [PreserveSig] int GetClassID(out Guid pClassID);
        [PreserveSig] int Stop();
        [PreserveSig] int Pause();
        [PreserveSig] int Run(long tStart);
        [PreserveSig] int GetState(int dwMilliSecsTimeout, out int State);
        [PreserveSig] int SetSyncSource(IntPtr pClock);
        [PreserveSig] int GetSyncSource(out IntPtr ppClock);
        [PreserveSig] int EnumPins(out IEnumPins ppEnum);
        [PreserveSig] int FindPin([MarshalAs(UnmanagedType.LPWStr)] string Id, out IntPtr ppPin);
        [PreserveSig] int QueryFilterInfo(IntPtr pInfo);
        [PreserveSig] int JoinFilterGraph(IntPtr pGraph, [MarshalAs(UnmanagedType.LPWStr)] string pName);
        [PreserveSig] int QueryVendorInfo(out IntPtr pVendorInfo);
    }
    [ComImport, Guid("56a86892-0ad4-11ce-b03a-0020af0ba770"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IEnumPins {
        [PreserveSig] int Next([In] int celt, [Out, MarshalAs(UnmanagedType.LPArray, SizeParamIndex = 0)] object[] ppPins, [Out] out int pceltFetched);
        [PreserveSig] int Skip([In] int celt);
        [PreserveSig] int Reset();
        [PreserveSig] int Clone(out IEnumPins ppEnum);
    }
    [ComImport, Guid("c6e13340-30ac-11d0-a18c-00a0c9118956"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IAMStreamConfig {
        [PreserveSig] int SetFormat(IntPtr pmt);
        [PreserveSig] int GetFormat(out IntPtr ppmt);
        [PreserveSig] int GetNumberOfCapabilities(out int piCount, out int piSize);
        [PreserveSig] int GetStreamCaps(int iIndex, out IntPtr ppmt, IntPtr pSCC);
    }
    [StructLayout(LayoutKind.Sequential)]
    struct AM_MEDIA_TYPE {
        public Guid majortype;
        public Guid subtype;
        public int bFixedSizeSamples;
        public int bTemporalCompression;
        public uint lSampleSize;
        public Guid formattype;
        public IntPtr pUnk;
        public uint cbFormat;
        public IntPtr pbFormat;
    }

    public class PropVal {
        public int PropId;
        public string Name;
        public int Current, Default, Min, Max, Flags;
        public bool DiffersFromDefault;
    }
    public class DevCaps {
        public string FriendlyName;
        public string DevicePath;
        public List<PropVal> VideoProcAmp = new List<PropVal>();
        public bool Supports1080p30YUY2;
        public bool Supports1080p30NV12;
        public bool Supports1080p30MJPEG;
        public List<string> Formats1080p = new List<string>();
        public string Note;
    }

    static readonly string[] PropNames = new string[] {
        "Brightness", "Contrast", "Hue", "Saturation", "Sharpness",
        "Gamma", "ColorEnable", "WhiteBalance", "BacklightCompensation", "Gain"
    };

    static bool IsVirtual(string fn) {
        string l = (fn ?? "").ToLowerInvariant();
        return l.Contains("virtual") || l.Contains("obs-camera") || l.Contains("ndi");
    }

    static void InspectStreamCaps(object fltObj, DevCaps dc) {
        var bf = fltObj as IBaseFilter;
        if (bf == null) return;
        IEnumPins ep;
        if (bf.EnumPins(out ep) != 0 || ep == null) return;
        try {
            object[] pins = new object[1];
            int fetched;
            while (ep.Next(1, pins, out fetched) == 0 && fetched > 0 && pins[0] != null) {
                try {
                    var sc = pins[0] as IAMStreamConfig;
                    if (sc != null) {
                        int count, size;
                        if (sc.GetNumberOfCapabilities(out count, out size) == 0 && count > 0 && size > 0) {
                            IntPtr scc = Marshal.AllocCoTaskMem(size);
                            try {
                                for (int i = 0; i < count; i++) {
                                    IntPtr pmt;
                                    if (sc.GetStreamCaps(i, out pmt, scc) == 0 && pmt != IntPtr.Zero) {
                                        try {
                                            var mt = (AM_MEDIA_TYPE)Marshal.PtrToStructure(pmt, typeof(AM_MEDIA_TYPE));
                                            if (mt.pbFormat != IntPtr.Zero) {
                                                int w = 0, h = 0; long atpf = 0;
                                                if (mt.formattype == FORMAT_VideoInfo && mt.cbFormat >= 88) {
                                                    atpf = Marshal.ReadInt64(mt.pbFormat, 40);
                                                    w    = Marshal.ReadInt32(mt.pbFormat, 52);
                                                    h    = Math.Abs(Marshal.ReadInt32(mt.pbFormat, 56));
                                                } else if (mt.formattype == FORMAT_VideoInfo2 && mt.cbFormat >= 112) {
                                                    atpf = Marshal.ReadInt64(mt.pbFormat, 40);
                                                    w    = Marshal.ReadInt32(mt.pbFormat, 76);
                                                    h    = Math.Abs(Marshal.ReadInt32(mt.pbFormat, 80));
                                                }
                                                if (w == 1920 && h == 1080) {
                                                    double fps = (atpf > 0) ? (10000000.0 / atpf) : 0;
                                                    string fmt = mt.subtype.ToString();
                                                    if (mt.subtype == MEDIASUBTYPE_YUY2) { fmt = "YUY2"; if (fps >= 29.0) dc.Supports1080p30YUY2 = true; }
                                                    else if (mt.subtype == MEDIASUBTYPE_NV12) { fmt = "NV12"; if (fps >= 29.0) dc.Supports1080p30NV12 = true; }
                                                    else if (mt.subtype == MEDIASUBTYPE_MJPG) { fmt = "MJPEG"; if (fps >= 29.0) dc.Supports1080p30MJPEG = true; }
                                                    string tag = fmt + "@" + Math.Round(fps, 1) + "fps";
                                                    if (!dc.Formats1080p.Contains(tag)) dc.Formats1080p.Add(tag);
                                                }
                                                Marshal.FreeCoTaskMem(mt.pbFormat);
                                            }
                                            if (mt.pUnk != IntPtr.Zero) Marshal.Release(mt.pUnk);
                                        } finally {
                                            Marshal.FreeCoTaskMem(pmt);
                                        }
                                    }
                                }
                            } finally {
                                Marshal.FreeCoTaskMem(scc);
                            }
                        }
                    }
                } finally {
                    Marshal.ReleaseComObject(pins[0]);
                }
            }
        } finally {
            Marshal.ReleaseComObject(ep);
        }
    }

    static List<string[]> EnumDevices(int timeoutMs) {
        var res = new List<string[]>();
        var th = new Thread(() => {
            try {
                Type t = Type.GetTypeFromCLSID(CLSID_SystemDeviceEnum);
                var devEnum = (ICreateDevEnum)Activator.CreateInstance(t);
                Guid cat = CLSID_VideoInputCat;
                IEnumMoniker em;
                if (devEnum.CreateClassEnumerator(ref cat, out em, 0) != 0 || em == null) return;
                IMoniker[] mons = new IMoniker[1]; int fetched;
                while (em.Next(1, mons, out fetched) == 0 && fetched > 0 && mons[0] != null) {
                    string fn = "", dp = "";
                    try {
                        Guid iidBag = IID_IPropertyBag; object bagObj;
                        if (mons[0].BindToStorage(IntPtr.Zero, IntPtr.Zero, ref iidBag, out bagObj) == 0 && bagObj != null) {
                            var bag = (IPropertyBag)bagObj;
                            object v1 = null, v2 = null;
                            if (bag.Read("FriendlyName", ref v1, IntPtr.Zero) == 0 && v1 != null) fn = v1.ToString();
                            if (bag.Read("DevicePath", ref v2, IntPtr.Zero) == 0 && v2 != null) dp = v2.ToString();
                            Marshal.ReleaseComObject(bagObj);
                        }
                    } catch {} finally { Marshal.ReleaseComObject(mons[0]); }
                    res.Add(new string[] { fn, dp });
                }
                Marshal.ReleaseComObject(em); Marshal.ReleaseComObject(devEnum);
            } catch {}
        });
        th.IsBackground = true; th.SetApartmentState(ApartmentState.MTA); th.Start(); th.Join(timeoutMs);
        return res;
    }

    public static List<DevCaps> ProbeAll() {
        var list = new List<DevCaps>();
        var devs = EnumDevices(3000);
        for (int i = 0; i < devs.Count; i++) {
            int idx = i; string fn = devs[i][0], dp = devs[i][1];
            var dc = new DevCaps { FriendlyName = fn, DevicePath = dp };
            if (IsVirtual(fn)) { dc.Note = "Skipped virtual camera"; list.Add(dc); continue; }
            var th = new Thread(() => {
                try {
                    Type t = Type.GetTypeFromCLSID(CLSID_SystemDeviceEnum);
                    var devEnum = (ICreateDevEnum)Activator.CreateInstance(t);
                    Guid cat = CLSID_VideoInputCat; IEnumMoniker em;
                    if (devEnum.CreateClassEnumerator(ref cat, out em, 0) != 0 || em == null) return;
                    IMoniker[] mons = new IMoniker[1]; int fetched, cur = 0;
                    while (em.Next(1, mons, out fetched) == 0 && fetched > 0 && mons[0] != null) {
                        if (cur == idx) {
                            try {
                                Guid iidFlt = IID_IBaseFilter; object fltObj;
                                if (mons[0].BindToObject(IntPtr.Zero, IntPtr.Zero, ref iidFlt, out fltObj) == 0 && fltObj != null) {
                                    var amp = fltObj as IAMVideoProcAmp;
                                    if (amp != null) {
                                        for (int p = 0; p < PropNames.Length; p++) {
                                            int mn, mx, st, df, caps, val, fl;
                                            if (amp.GetRange(p, out mn, out mx, out st, out df, out caps) == 0) {
                                                if (amp.Get(p, out val, out fl) != 0) { val = df; fl = 2; }
                                                dc.VideoProcAmp.Add(new PropVal {
                                                    PropId = p, Name = PropNames[p],
                                                    Current = val, Default = df, Min = mn, Max = mx, Flags = fl,
                                                    DiffersFromDefault = (val != df)
                                                });
                                            }
                                        }
                                    }
                                    InspectStreamCaps(fltObj, dc);
                                    Marshal.ReleaseComObject(fltObj);
                                }
                            } catch (Exception ex) { dc.Note = ex.Message; }
                            finally { Marshal.ReleaseComObject(mons[0]); }
                            break;
                        } else { Marshal.ReleaseComObject(mons[0]); }
                        cur++;
                    }
                    Marshal.ReleaseComObject(em); Marshal.ReleaseComObject(devEnum);
                } catch (Exception ex) { dc.Note = ex.Message; }
            });
            th.IsBackground = true; th.SetApartmentState(ApartmentState.MTA); th.Start();
            if (!th.Join(3000)) dc.Note = "Timed out after 3000 ms";
            list.Add(dc);
        }
        return list;
    }

    public static string SetProcAmp(string matchDevicePathOrName, int propId, int value, int flags) {
        string status = "device_not_found";
        var th = new Thread(() => {
            try {
                Type t = Type.GetTypeFromCLSID(CLSID_SystemDeviceEnum);
                var devEnum = (ICreateDevEnum)Activator.CreateInstance(t);
                Guid cat = CLSID_VideoInputCat; IEnumMoniker em;
                if (devEnum.CreateClassEnumerator(ref cat, out em, 0) != 0 || em == null) return;
                IMoniker[] mons = new IMoniker[1]; int fetched;
                while (em.Next(1, mons, out fetched) == 0 && fetched > 0 && mons[0] != null) {
                    string fn = "", dp = "";
                    try {
                        Guid iidBag = IID_IPropertyBag; object bagObj;
                        if (mons[0].BindToStorage(IntPtr.Zero, IntPtr.Zero, ref iidBag, out bagObj) == 0 && bagObj != null) {
                            var bag = (IPropertyBag)bagObj; object v1 = null, v2 = null;
                            if (bag.Read("FriendlyName", ref v1, IntPtr.Zero) == 0 && v1 != null) fn = v1.ToString();
                            if (bag.Read("DevicePath", ref v2, IntPtr.Zero) == 0 && v2 != null) dp = v2.ToString();
                            Marshal.ReleaseComObject(bagObj);
                        }
                        bool match = (!string.IsNullOrEmpty(dp) && dp.Equals(matchDevicePathOrName, StringComparison.OrdinalIgnoreCase)) ||
                                     (!string.IsNullOrEmpty(fn) && fn.Equals(matchDevicePathOrName, StringComparison.OrdinalIgnoreCase));
                        if (match) {
                            Guid iidFlt = IID_IBaseFilter; object fltObj;
                            if (mons[0].BindToObject(IntPtr.Zero, IntPtr.Zero, ref iidFlt, out fltObj) == 0 && fltObj != null) {
                                var amp = fltObj as IAMVideoProcAmp;
                                if (amp != null) {
                                    int hr = amp.Set(propId, value, flags);
                                    if (hr == 0) {
                                        int rbVal, rbFl;
                                        amp.Get(propId, out rbVal, out rbFl);
                                        status = "ok:" + rbVal;
                                    } else {
                                        status = "hr=0x" + hr.ToString("X8");
                                    }
                                } else { status = "no_procamp"; }
                                Marshal.ReleaseComObject(fltObj);
                            } else { status = "bind_failed"; }
                            Marshal.ReleaseComObject(mons[0]);
                            break;
                        }
                    } catch (Exception ex) { status = "ex:" + ex.Message; }
                    finally { try { Marshal.ReleaseComObject(mons[0]); } catch {} }
                }
                Marshal.ReleaseComObject(em); Marshal.ReleaseComObject(devEnum);
            } catch (Exception ex) { status = "ex:" + ex.Message; }
        });
        th.IsBackground = true; th.SetApartmentState(ApartmentState.MTA); th.Start();
        if (!th.Join(3000)) return "timeout";
        return status;
    }
}
"@
Add-Type -TypeDefinition $comCode -Language CSharp -ErrorAction Stop

function Read-Utf8([string]$Path) {
    return [System.IO.File]::ReadAllText($Path, [System.Text.Encoding]::UTF8)
}

function Write-Utf8NoBom([string]$Path, [string]$Text) {
    $enc = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($Path, $Text, $enc)
}

function Ensure-ObsClosedForEdit([ref]$WasRunning, [ref]$ExePath) {
    $procs = @(Get-Process -Name "obs64", "obs32" -ErrorAction SilentlyContinue)
    if ($procs.Count -eq 0) { return $true }
    $WasRunning.Value = $true
    if (-not $ExePath.Value) {
        try { $ExePath.Value = $procs[0].Path } catch {}
    }
    if (-not $RestartOBS) {
        Write-Host ""
        Write-Host "[!] OBS Studio is currently running (PID $($procs[0].Id))." -ForegroundColor Yellow
        Write-Host "    OBS overwrites scene JSON on exit, so OBS must be closed before editing its config." -ForegroundColor Yellow
        $ans = Read-Host "Close OBS cleanly now, apply changes, and relaunch OBS automatically? [Y/N]"
        if ($ans -notmatch '^(?i)y(es)?$') {
            Write-Host "[!] Cancelled — no files or hardware registers were modified." -ForegroundColor Cyan
            return $false
        }
    }
    Write-Host "[*] Closing OBS Studio gracefully so it flushes current state first..." -ForegroundColor Cyan
    foreach ($p in $procs) {
        try { $null = $p.CloseMainWindow() } catch {}
    }
    $deadline = (Get-Date).AddSeconds(15)
    while ((Get-Date) -lt $deadline) {
        if (-not (Get-Process -Name "obs64", "obs32" -ErrorAction SilentlyContinue)) { break }
        Start-Sleep -Milliseconds 300
    }
    $still = @(Get-Process -Name "obs64", "obs32" -ErrorAction SilentlyContinue)
    if ($still.Count -gt 0) {
        Write-Host "[!] OBS did not exit within 15s (maybe a dialog is open). Please close OBS manually and re-run." -ForegroundColor Red
        return $false
    }
    Start-Sleep -Milliseconds 500
    return $true
}

function Relaunch-ObsIfNeeded([bool]$WasRunning, [string]$ExePath) {
    if (-not $WasRunning) { return }
    if (-not $ExePath -or -not (Test-Path $ExePath)) {
        $cand = "C:\Program Files\obs-studio\bin\64bit\obs64.exe"
        if (Test-Path $cand) { $ExePath = $cand }
    }
    if ($ExePath -and (Test-Path $ExePath)) {
        Write-Host "[*] Relaunching OBS Studio: $ExePath" -ForegroundColor Cyan
        $wd = Split-Path $ExePath -Parent
        Start-Process -FilePath $ExePath -WorkingDirectory $wd
    }
}

# ============================================================================
# REVERT MODE
# ============================================================================
if ($Revert) {
    if ([string]::IsNullOrWhiteSpace($BackupDir)) {
        if (-not (Test-Path $latestPtr)) {
            Write-Host "[ERROR] No previous backup found at $latestPtr" -ForegroundColor Red
            exit 1
        }
        $BackupDir = (Get-Content $latestPtr -Raw).Trim()
    }
    if (-not (Test-Path $BackupDir)) {
        Write-Host "[ERROR] Backup directory does not exist: $BackupDir" -ForegroundColor Red
        exit 1
    }
    $manifestPath = Join-Path $BackupDir "backup_manifest.json"
    if (-not (Test-Path $manifestPath)) {
        Write-Host "[ERROR] backup_manifest.json missing in: $BackupDir" -ForegroundColor Red
        exit 1
    }
    $manifest = Read-Utf8 $manifestPath | ConvertFrom-Json
    Write-Host "[revert] Restoring backup from: $BackupDir (created $($manifest.created))" -ForegroundColor Cyan

    if ($DryRun) {
        Write-Host "[DRY-RUN] Would restore files:" -ForegroundColor Yellow
        foreach ($f in @($manifest.files)) { Write-Host "  - $($f.backup_name) -> $($f.original_path)" }
        Write-Host "[DRY-RUN] Would restore DirectShow IAMVideoProcAmp registers:" -ForegroundColor Yellow
        foreach ($d in @($manifest.videoprocamp)) {
            foreach ($p in @($d.VideoProcAmp)) {
                Write-Host "  - $($d.FriendlyName) $($p.Name) -> $($p.Current) (flags=$($p.Flags))"
            }
        }
        exit 0
    }

    $wasRunning = $false
    if (-not (Ensure-ObsClosedForEdit ([ref]$wasRunning) ([ref]$obsExe))) { exit 1 }

    foreach ($f in @($manifest.files)) {
        $src = Join-Path $BackupDir $f.backup_name
        if (Test-Path $src) {
            Copy-Item -Path $src -Destination $f.original_path -Force
            Write-Host "  [restored file] $($f.original_path)" -ForegroundColor Green
        }
    }
    foreach ($d in @($manifest.videoprocamp)) {
        $key = if ($d.DevicePath) { $d.DevicePath } else { $d.FriendlyName }
        foreach ($p in @($d.VideoProcAmp)) {
            $st = [DsColorCtrl]::SetProcAmp($key, [int]$p.PropId, [int]$p.Current, [int]$p.Flags)
            Write-Host "  [restored hw]   $($d.FriendlyName) $($p.Name) = $($p.Current) -> $st" -ForegroundColor Green
        }
    }

    Relaunch-ObsIfNeeded $wasRunning $obsExe
    Write-Host "[revert] Complete! All OBS settings and USB-HDMI hardware registers restored." -ForegroundColor Green
    exit 0
}

# ============================================================================
# APPLY MODE (Inspect -> Plan -> Backup -> Apply)
# ============================================================================
Write-Host "[1/5] Detecting active OBS profile and scene collection..." -ForegroundColor Cyan
$activeProfileDir = "Untitled"
$activeSceneFile  = "Untitled"
$gIni = Join-Path $obsRoot "global.ini"
if (-not (Test-Path $gIni)) { $gIni = Join-Path $obsRoot "user.ini" }
if (Test-Path $gIni) {
    foreach ($raw in (Get-Content $gIni)) {
        $line = $raw.Trim()
        if ($line -match '^ProfileDir=(.+)$')          { $activeProfileDir = $Matches[1].Trim() }
        if ($line -match '^SceneCollectionFile=(.+)$') { $activeSceneFile  = $Matches[1].Trim() }
    }
}
Write-Host "  Active profile:          $activeProfileDir"
Write-Host "  Active scene collection: $activeSceneFile"

Write-Host "[2/5] Probing USB-HDMI capture hardware capabilities & IAMVideoProcAmp registers..." -ForegroundColor Cyan
$hwDevices = @([DsColorCtrl]::ProbeAll())
$hwByVidPid = @{}
foreach ($d in $hwDevices) {
    $fmts = if ($d.Formats1080p.Count -gt 0) { ($d.Formats1080p -join ", ") } else { "(none/skipped)" }
    Write-Host "  Device: $($d.FriendlyName) | 1080p modes: $fmts" -ForegroundColor Gray
    if ($d.DevicePath -match '(?i)(vid_[0-9a-f]{4}&pid_[0-9a-f]{4})') {
        $hwByVidPid[$Matches[1].ToLower()] = $d
    }
}

# Target OBS files
$basicIniPath = Join-Path $obsRoot "basic\profiles\$activeProfileDir\basic.ini"
$sceneFiles = @()
if ($AllCollections) {
    $sceneFiles = @(Get-ChildItem (Join-Path $obsRoot "basic\scenes") -Filter "*.json" | Select-Object -ExpandProperty FullName)
} else {
    $candScene = Join-Path $obsRoot "basic\scenes\$activeSceneFile.json"
    if (Test-Path $candScene) { $sceneFiles += $candScene }
}

# Build change plan
Write-Host "[3/5] Computing recommended changes..." -ForegroundColor Cyan
$plannedChanges = @()

# Check basic.ini [Video]
if (Test-Path $basicIniPath) {
    $iniLines = Get-Content $basicIniPath
    $inVideo = $false
    $curCF = ""; $curCS = ""; $curCR = ""
    foreach ($l in $iniLines) {
        $t = $l.Trim()
        if ($t -match '^\[(.+)\]$') { $inVideo = ($Matches[1] -eq "Video"); continue }
        if ($inVideo -and $t -match '^ColorFormat=(.*)$') { $curCF = $Matches[1].Trim() }
        if ($inVideo -and $t -match '^ColorSpace=(.*)$')  { $curCS = $Matches[1].Trim() }
        if ($inVideo -and $t -match '^ColorRange=(.*)$')  { $curCR = $Matches[1].Trim() }
    }
    if ($curCF -ne "NV12")    { $plannedChanges += "OBS basic.ini [Video]: ColorFormat '$curCF' -> 'NV12'" }
    if ($curCS -ne "709")     { $plannedChanges += "OBS basic.ini [Video]: ColorSpace '$curCS' -> '709'" }
    if ($curCR -ne "Partial") { $plannedChanges += "OBS basic.ini [Video]: ColorRange '$curCR' -> 'Partial'" }
}

# Check scene JSON dshow_input sources
function Get-RecommendedVideoFormat($src, $hwByVidPid) {
    if ($KeepMjpeg) { return $null }
    $vid = ""
    if ($src.settings -and $src.settings.PSObject.Properties["video_device_id"]) {
        $vid = "$($src.settings.video_device_id)"
    }
    if ($vid -match '(?i)(vid_[0-9a-f]{4}&pid_[0-9a-f]{4})') {
        $vp = $Matches[1].ToLower()
        if ($hwByVidPid.ContainsKey($vp)) {
            $dev = $hwByVidPid[$vp]
            # OBS dshow_input video_format enum: 201=NV12, 301=YUY2, 400=MJPEG
            if ($dev.Supports1080p30YUY2) { return @{ code = 301; label = "YUY2 (uncompressed 4:2:2 1080p30)" } }
            if ($dev.Supports1080p30NV12) { return @{ code = 201; label = "NV12 (uncompressed 4:2:0 1080p30)" } }
        }
    }
    return $null
}

$scenePlans = @{}
foreach ($sf in $sceneFiles) {
    $sj = Read-Utf8 $sf | ConvertFrom-Json
    $mods = @()
    foreach ($src in @($sj.sources)) {
        if ($src.id -ne "dshow_input") { continue }
        # Only touch sources that have a configured HDMI/USB capture device (skip empty or Logitech webcam)
        $vid = if ($src.settings -and $src.settings.PSObject.Properties["video_device_id"]) { "$($src.settings.video_device_id)" } else { "" }
        if (-not $vid) { continue }
        if ($vid -match '(?i)logitech|brio|c920|c922') { continue }

        $curCS = if ($src.settings.PSObject.Properties["color_space"]) { "$($src.settings.color_space)" } else { "(unset)" }
        $curCR = if ($src.settings.PSObject.Properties["color_range"]) { "$($src.settings.color_range)" } else { "(unset)" }
        $curVF = if ($src.settings.PSObject.Properties["video_format"]) { [int]$src.settings.video_format } else { 0 }

        if ($curCS -ne "709") {
            $plannedChanges += "Scene '$(Split-Path $sf -Leaf)' -> '$($src.name)': color_space '$curCS' -> '709'"
            $mods += @{ source = $src.name; key = "color_space"; val = "709" }
        }
        if ($curCR -ne "partial") {
            $plannedChanges += "Scene '$(Split-Path $sf -Leaf)' -> '$($src.name)': color_range '$curCR' -> 'partial'"
            $mods += @{ source = $src.name; key = "color_range"; val = "partial" }
        }
        $recFmt = Get-RecommendedVideoFormat $src $hwByVidPid
        if ($recFmt -and $curVF -ne $recFmt.code) {
            $plannedChanges += "Scene '$(Split-Path $sf -Leaf)' -> '$($src.name)': video_format $curVF -> $($recFmt.code) [$($recFmt.label)]"
            $mods += @{ source = $src.name; key = "video_format"; val = [int]$recFmt.code }
        }
    }
    if ($mods.Count -gt 0) { $scenePlans[$sf] = $mods }
}

# Check DirectShow IAMVideoProcAmp registers off-default
$hwResetPlan = @()
foreach ($d in $hwDevices) {
    foreach ($p in @($d.VideoProcAmp)) {
        if ($p.DiffersFromDefault) {
            $plannedChanges += "Hardware DirectShow '$($d.FriendlyName)': $($p.Name) $($p.Current) -> $($p.Default) (factory default)"
            $hwResetPlan += @{
                device = $d.FriendlyName
                key = if ($d.DevicePath) { $d.DevicePath } else { $d.FriendlyName }
                propId = [int]$p.PropId
                name = $p.Name
                from = [int]$p.Current
                to = [int]$p.Default
                flags = [int]$p.Flags
            }
        }
    }
}

if ($plannedChanges.Count -eq 0) {
    Write-Host "[OK] All OBS color space/range, capture format, and USB-HDMI hardware registers already match recommended settings!" -ForegroundColor Green
    exit 0
}

Write-Host ""
Write-Host "Planned Changes:" -ForegroundColor Yellow
foreach ($c in $plannedChanges) { Write-Host "  * $c" -ForegroundColor Yellow }

if ($DryRun) {
    Write-Host ""
    Write-Host "[DRY-RUN] No files or hardware registers were modified. Re-run without -DryRun to backup and apply." -ForegroundColor Cyan
    exit 0
}

# Ensure OBS is closed before backing up & writing scene JSON
$wasRunning = $false
if (-not (Ensure-ObsClosedForEdit ([ref]$wasRunning) ([ref]$obsExe))) { exit 1 }

# Step 4: Save byte-for-byte backup + hardware register snapshot
$stamp = Get-Date -Format "yyyyMMdd_HHmmss"
$bkDir = Join-Path $backupsRoot $stamp
New-Item -ItemType Directory -Force -Path $bkDir | Out-Null
Write-Host "[4/5] Saving rollback backup to: $bkDir" -ForegroundColor Cyan

$backedFiles = @()
if (Test-Path $basicIniPath) {
    $bn = "profile_${activeProfileDir}_basic.ini"
    Copy-Item -Path $basicIniPath -Destination (Join-Path $bkDir $bn) -Force
    $backedFiles += [ordered]@{ backup_name = $bn; original_path = $basicIniPath }
}
foreach ($sf in $scenePlans.Keys) {
    $bn = "scene_" + (Split-Path $sf -Leaf)
    Copy-Item -Path $sf -Destination (Join-Path $bkDir $bn) -Force
    $backedFiles += [ordered]@{ backup_name = $bn; original_path = $sf }
}

$manifest = [ordered]@{
    created = (Get-Date -Format "yyyy-MM-dd HH:mm:ss")
    obs_root = $obsRoot
    files = $backedFiles
    videoprocamp = $hwDevices
    applied_changes = $plannedChanges
}
Write-Utf8NoBom (Join-Path $bkDir "backup_manifest.json") ($manifest | ConvertTo-Json -Depth 20)
Write-Utf8NoBom $latestPtr $bkDir

# Step 5: Apply changes cleanly
Write-Host "[5/5] Applying recommended settings..." -ForegroundColor Cyan

# 5a. Update basic.ini [Video] if needed
if (Test-Path $basicIniPath) {
    $rawLines = Get-Content $basicIniPath
    $outLines = New-Object System.Collections.Generic.List[string]
    $inVideo = $false
    $seenCF = $false; $seenCS = $false; $seenCR = $false
    $iniChanged = $false
    foreach ($l in $rawLines) {
        $t = $l.Trim()
        if ($t -match '^\[(.+)\]$') {
            if ($inVideo) {
                if (-not $seenCF) { $outLines.Add("ColorFormat=NV12"); $iniChanged = $true }
                if (-not $seenCS) { $outLines.Add("ColorSpace=709"); $iniChanged = $true }
                if (-not $seenCR) { $outLines.Add("ColorRange=Partial"); $iniChanged = $true }
            }
            $inVideo = ($Matches[1] -eq "Video")
            $outLines.Add($l)
            continue
        }
        if ($inVideo -and $t -match '^ColorFormat=(.*)$') {
            $seenCF = $true
            if ($Matches[1].Trim() -ne "NV12") { $outLines.Add("ColorFormat=NV12"); $iniChanged = $true } else { $outLines.Add($l) }
            continue
        }
        if ($inVideo -and $t -match '^ColorSpace=(.*)$') {
            $seenCS = $true
            if ($Matches[1].Trim() -ne "709") { $outLines.Add("ColorSpace=709"); $iniChanged = $true } else { $outLines.Add($l) }
            continue
        }
        if ($inVideo -and $t -match '^ColorRange=(.*)$') {
            $seenCR = $true
            if ($Matches[1].Trim() -ne "Partial") { $outLines.Add("ColorRange=Partial"); $iniChanged = $true } else { $outLines.Add($l) }
            continue
        }
        $outLines.Add($l)
    }
    if ($inVideo) {
        if (-not $seenCF) { $outLines.Add("ColorFormat=NV12"); $iniChanged = $true }
        if (-not $seenCS) { $outLines.Add("ColorSpace=709"); $iniChanged = $true }
        if (-not $seenCR) { $outLines.Add("ColorRange=Partial"); $iniChanged = $true }
    }
    if ($iniChanged) {
        Write-Utf8NoBom $basicIniPath ($outLines -join "`r`n")
        Write-Host "  [updated] $basicIniPath" -ForegroundColor Green
    }
}

# 5b. Update OBS Scene JSON(s) with full -Depth 100 + validation
foreach ($sf in $scenePlans.Keys) {
    $sj = Read-Utf8 $sf | ConvertFrom-Json
    $origSrcCount = @($sj.sources).Count
    foreach ($mod in $scenePlans[$sf]) {
        foreach ($src in @($sj.sources)) {
            if ($src.id -eq "dshow_input" -and $src.name -eq $mod.source) {
                if (-not $src.settings) {
                    $src | Add-Member -NotePropertyName "settings" -NotePropertyValue (New-Object PSObject) -Force
                }
                if ($src.settings.PSObject.Properties[$mod.key]) {
                    $src.settings.($mod.key) = $mod.val
                } else {
                    $src.settings | Add-Member -NotePropertyName $mod.key -NotePropertyValue $mod.val -Force
                }
            }
        }
    }
    $newJson = $sj | ConvertTo-Json -Depth 100
    # Sanity-check re-parse before overwriting real scene file
    $verify = $newJson | ConvertFrom-Json
    if (@($verify.sources).Count -ne $origSrcCount) {
        throw "Safety check failed for $sf (source count mismatch) — original file untouched!"
    }
    Write-Utf8NoBom $sf $newJson
    Write-Host "  [updated] $sf" -ForegroundColor Green
}

# 5c. Reset off-default DirectShow IAMVideoProcAmp registers
foreach ($hr in $hwResetPlan) {
    $st = [DsColorCtrl]::SetProcAmp($hr.key, $hr.propId, $hr.to, $hr.flags)
    Write-Host "  [updated hw] $($hr.device) $($hr.name): $($hr.from) -> $($hr.to) ($st)" -ForegroundColor Green
}

Relaunch-ObsIfNeeded $wasRunning $obsExe

Write-Host ""
Write-Host "[DONE] Recommended color settings applied!" -ForegroundColor Green
Write-Host "       Backup saved to: $bkDir" -ForegroundColor Cyan
Write-Host "       To revert everything anytime, run:" -ForegroundColor Cyan
Write-Host "         powershell -ExecutionPolicy Bypass -File .\obs_color_fix.ps1 -Revert" -ForegroundColor White
