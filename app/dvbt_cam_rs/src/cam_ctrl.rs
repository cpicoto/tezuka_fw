use crate::json::Json;
#[cfg(unix)]
use std::fs::OpenOptions;
use std::io::Write;
use std::net::{TcpStream, ToSocketAddrs, UdpSocket};
#[cfg(unix)]
use std::os::unix::io::AsRawFd;
use std::sync::atomic::{AtomicU16, AtomicU32, Ordering};
use std::thread;
use std::time::Duration;

#[derive(Clone, Debug)]
pub struct ViscaCfg {
    pub enabled: bool,
    pub host: String,
    pub port: i32,
    pub proto: String,
}

impl Default for ViscaCfg {
    fn default() -> Self {
        Self {
            enabled: false,
            host: String::new(),
            port: 52381,
            proto: "udp".to_string(),
        }
    }
}

#[cfg(unix)]
const XU_UNIT: u8 = 0x02;
const XU_VENDOR_SELECTOR: u8 = 0x02;
const XU_SETTINGS_SELECTOR: u8 = 0x06;
const XU_FRAME_LEN: usize = 60;

#[cfg(unix)]
pub const VIDIOC_QUERYCAP: u64 = 0x80685600;
#[cfg(unix)]
pub const VIDIOC_ENUM_FMT: u64 = 0xc0405602;
#[cfg(unix)]
const VIDIOC_QUERYCTRL: u64 = 0xc0445624;
#[cfg(unix)]
const VIDIOC_G_CTRL: u64 = 0xc008561b;
#[cfg(unix)]
const VIDIOC_S_CTRL: u64 = 0xc008561c;
#[cfg(unix)]
const UVCIOC_CTRL_QUERY: u64 = 0xc0107521;

#[cfg(unix)]
const UVC_SET_CUR: u8 = 0x01;
#[cfg(unix)]
const UVC_GET_CUR: u8 = 0x81;

#[cfg(unix)]
pub const V4L2_CAP_VIDEO_CAPTURE: u32 = 0x00000001;
#[cfg(unix)]
pub const V4L2_CAP_DEVICE_CAPS: u32 = 0x80000000;
#[cfg(unix)]
pub const V4L2_PIX_FMT_MJPEG: u32 = 0x47504a4d;
#[cfg(unix)]
const V4L2_CTRL_FLAG_DISABLED: u32 = 0x0001;

#[cfg(unix)]
const V4L2_CID_PAN_ABSOLUTE: u32 = 0x009a0908;
#[cfg(unix)]
const V4L2_CID_TILT_ABSOLUTE: u32 = 0x009a0909;
#[cfg(unix)]
const V4L2_CID_ZOOM_ABSOLUTE: u32 = 0x009a090d;
#[cfg(unix)]
const V4L2_CID_AUTO_WHITE_BALANCE: u32 = 0x0098090c;
#[cfg(unix)]
const V4L2_CID_WHITE_BALANCE_TEMPERATURE: u32 = 0x0098091a;
#[cfg(unix)]
const V4L2_CID_EXPOSURE_AUTO: u32 = 0x009a0901;
#[cfg(unix)]
const V4L2_CID_BRIGHTNESS: u32 = 0x00980900;
#[cfg(unix)]
const V4L2_CID_BACKLIGHT_COMPENSATION: u32 = 0x0098091c;
#[cfg(unix)]
const V4L2_CID_EXPOSURE_ABSOLUTE: u32 = 0x009a0902;
#[cfg(unix)]
const V4L2_CID_GAIN: u32 = 0x00980913;
#[cfg(unix)]
const V4L2_CID_FOCUS_AUTO: u32 = 0x009a090c;
#[cfg(unix)]
const V4L2_CID_FOCUS_ABSOLUTE: u32 = 0x009a090a;

#[cfg(unix)]
const V4L2_EXPOSURE_AUTO: i32 = 0;
#[cfg(unix)]
const V4L2_EXPOSURE_MANUAL: i32 = 1;
#[cfg(unix)]
const V4L2_EXPOSURE_APERTURE_PRIORITY: i32 = 3;

static G_XU_SEQ: AtomicU16 = AtomicU16::new(0);
static G_VISCA_SEQ: AtomicU32 = AtomicU32::new(0);

#[cfg(unix)]
extern "C" {
    pub fn ioctl(fd: i32, request: u64, ...) -> i32;
}

#[cfg(unix)]
#[repr(C)]
struct UvcXuControlQuery {
    unit: u8,
    selector: u8,
    query: u8,
    _pad0: u8,
    size: u16,
    _pad1: u16,
    data: *mut u8,
}

#[cfg(unix)]
#[repr(C)]
struct V4l2Control {
    id: u32,
    value: i32,
}

#[derive(Default, Clone, Copy)]
struct CtrlRange {
    supported: bool,
    min_v: i32,
    max_v: i32,
    step: i32,
    def_v: i32,
    cur_v: i32,
    #[cfg(windows)]
    is_auto: bool,
}

struct UvcState {
    ok: bool,
    has_ptz: bool,
    pan: CtrlRange,
    tilt: CtrlRange,
    zoom: CtrlRange,
    wb_temp: CtrlRange,
    brightness: CtrlRange,
    backlight: CtrlRange,
    exposure: CtrlRange,
    gain: CtrlRange,
    focus: CtrlRange,
    wb_auto: bool,
    exp_auto: bool,
    focus_auto: bool,
}

impl Default for UvcState {
    fn default() -> Self {
        Self {
            ok: false,
            has_ptz: false,
            pan: CtrlRange::default(),
            tilt: CtrlRange::default(),
            zoom: CtrlRange::default(),
            wb_temp: CtrlRange::default(),
            brightness: CtrlRange::default(),
            backlight: CtrlRange::default(),
            exposure: CtrlRange::default(),
            gain: CtrlRange::default(),
            focus: CtrlRange::default(),
            wb_auto: true,
            exp_auto: true,
            focus_auto: true,
        }
    }
}

fn clamp_i32(v: i32, lo: i32, hi: i32) -> i32 {
    v.max(lo).min(hi)
}

#[cfg(unix)]
fn read_u32_le(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
}
#[cfg(unix)]
fn read_i32_le(b: &[u8], off: usize) -> i32 {
    i32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
}

#[cfg(unix)]
pub fn c_str_from_bytes(b: &[u8]) -> String {
    let end = b.iter().position(|&c| c == 0).unwrap_or(b.len());
    String::from_utf8_lossy(&b[..end]).to_string()
}

fn crc16_usb(data: &[u8]) -> u16 {
    let mut crc: u16 = 0xFFFF;
    for &b in data {
        crc ^= b as u16;
        for _ in 0..8 {
            if (crc & 1) != 0 {
                crc = (crc >> 1) ^ 0xA001;
            } else {
                crc >>= 1;
            }
        }
    }
    crc ^ 0xFFFF
}

fn build_v3_frame(cmd: u16, receiver: u8, payload: &[u8]) -> Vec<u8> {
    let mut frame = vec![0u8; XU_FRAME_LEN];
    let mut seq = G_XU_SEQ.fetch_add(1, Ordering::Relaxed).wrapping_add(1);
    if seq == 0 {
        seq = G_XU_SEQ.fetch_add(1, Ordering::Relaxed).wrapping_add(1);
    }
    frame[0] = 0xAA;
    frame[1] = 0x25;
    frame[2..4].copy_from_slice(&seq.to_le_bytes());
    frame[4..6].copy_from_slice(&12u16.to_le_bytes());
    frame[8] = 0x0A;
    frame[9] = receiver;
    frame[10..12].copy_from_slice(&cmd.to_le_bytes());
    if !payload.is_empty() && 16 + payload.len() <= XU_FRAME_LEN {
        frame[12..14].copy_from_slice(&(payload.len() as u16).to_le_bytes());
        frame[16..16 + payload.len()].copy_from_slice(payload);
        let mut seg = frame[12..16 + payload.len()].to_vec();
        seg[2] = 0;
        seg[3] = 0;
        frame[14..16].copy_from_slice(&crc16_usb(&seg).to_le_bytes());
    }
    let mut head = [0u8; 12];
    head.copy_from_slice(&frame[..12]);
    head[6] = 0;
    head[7] = 0;
    frame[6..8].copy_from_slice(&crc16_usb(&head).to_le_bytes());
    frame
}

fn settings_buf(tag: u8, val: u8) -> Vec<u8> {
    let mut b = vec![0u8; XU_FRAME_LEN];
    b[0] = tag;
    b[1] = 0x01;
    b[2] = val;
    b
}

#[cfg(unix)]
fn xu_transfer(video_dev: &str, selector: u8, buf: &mut [u8], is_set: bool) -> bool {
    if video_dev.is_empty() || buf.is_empty() {
        return false;
    }
    let f = match OpenOptions::new().read(true).write(true).open(video_dev) {
        Ok(f) => f,
        Err(_) => return false,
    };
    let mut q = UvcXuControlQuery {
        unit: XU_UNIT,
        selector,
        query: if is_set { UVC_SET_CUR } else { UVC_GET_CUR },
        _pad0: 0,
        size: buf.len() as u16,
        _pad1: 0,
        data: buf.as_mut_ptr(),
    };
    unsafe { ioctl(f.as_raw_fd(), UVCIOC_CTRL_QUERY, &mut q as *mut UvcXuControlQuery) == 0 }
}

#[cfg(unix)]
fn linux_query_ctrl(fd: i32, id: u32) -> Option<CtrlRange> {
    let mut qc = [0u8; 68];
    qc[0..4].copy_from_slice(&id.to_le_bytes());
    if unsafe { ioctl(fd, VIDIOC_QUERYCTRL, qc.as_mut_ptr()) } != 0 {
        return None;
    }
    let flags = read_u32_le(&qc, 56);
    if (flags & V4L2_CTRL_FLAG_DISABLED) != 0 {
        return None;
    }
    let step = read_i32_le(&qc, 48).max(1);
    let def_v = read_i32_le(&qc, 52);
    let mut c = V4l2Control { id, value: 0 };
    let cur_v = if unsafe { ioctl(fd, VIDIOC_G_CTRL, &mut c as *mut V4l2Control) } == 0 {
        c.value
    } else {
        def_v
    };
    Some(CtrlRange {
        supported: true,
        min_v: read_i32_le(&qc, 40),
        max_v: read_i32_le(&qc, 44),
        step,
        def_v,
        cur_v,
    })
}

#[cfg(unix)]
fn linux_get_ctrl(video_dev: &str, id: u32) -> Option<CtrlRange> {
    let f = OpenOptions::new().read(true).write(true).open(video_dev).ok()?;
    linux_query_ctrl(f.as_raw_fd(), id)
}

#[cfg(unix)]
fn linux_set_ctrl(video_dev: &str, id: u32, val: i32) -> bool {
    let f = match OpenOptions::new().read(true).write(true).open(video_dev) {
        Ok(f) => f,
        Err(_) => return false,
    };
    let mut c = V4l2Control { id, value: val };
    unsafe { ioctl(f.as_raw_fd(), VIDIOC_S_CTRL, &mut c as *mut V4l2Control) == 0 }
}

#[cfg(unix)]
fn read_uvc_state(video_dev: &str) -> UvcState {
    let mut st = UvcState::default();
    if video_dev.is_empty() {
        return st;
    }
    let f = match OpenOptions::new().read(true).write(true).open(video_dev) {
        Ok(f) => f,
        Err(_) => return st,
    };
    let fd = f.as_raw_fd();
    st.ok = true;
    if let Some(r) = linux_query_ctrl(fd, V4L2_CID_PAN_ABSOLUTE) { st.pan = r; }
    if let Some(r) = linux_query_ctrl(fd, V4L2_CID_TILT_ABSOLUTE) { st.tilt = r; }
    if let Some(r) = linux_query_ctrl(fd, V4L2_CID_ZOOM_ABSOLUTE) { st.zoom = r; }
    st.has_ptz = st.pan.supported || st.tilt.supported || st.zoom.supported;

    if let Some(r) = linux_query_ctrl(fd, V4L2_CID_AUTO_WHITE_BALANCE) { st.wb_auto = r.cur_v != 0; }
    if let Some(r) = linux_query_ctrl(fd, V4L2_CID_WHITE_BALANCE_TEMPERATURE) { st.wb_temp = r; }
    if let Some(r) = linux_query_ctrl(fd, V4L2_CID_EXPOSURE_AUTO) { st.exp_auto = r.cur_v != V4L2_EXPOSURE_MANUAL; }
    if let Some(r) = linux_query_ctrl(fd, V4L2_CID_BRIGHTNESS) { st.brightness = r; }
    if let Some(r) = linux_query_ctrl(fd, V4L2_CID_BACKLIGHT_COMPENSATION) { st.backlight = r; }
    if let Some(r) = linux_query_ctrl(fd, V4L2_CID_EXPOSURE_ABSOLUTE) { st.exposure = r; }
    if let Some(r) = linux_query_ctrl(fd, V4L2_CID_GAIN) { st.gain = r; }
    if let Some(r) = linux_query_ctrl(fd, V4L2_CID_FOCUS_AUTO) { st.focus_auto = r.cur_v != 0; }
    if let Some(r) = linux_query_ctrl(fd, V4L2_CID_FOCUS_ABSOLUTE) { st.focus = r; }
    st
}

#[cfg(unix)]
fn apply_uvc_action(video_dev: &str, action: &str, val: &Json) -> bool {
    let nudge = |id: u32, dir: i32| -> bool {
        let r = match linux_get_ctrl(video_dev, id) {
            Some(r) if r.supported => r,
            _ => return false,
        };
        let span = (r.max_v - r.min_v).max(1);
        let delta = ((span / 24 / r.step) * r.step).max(r.step);
        linux_set_ctrl(video_dev, id, clamp_i32(r.cur_v + dir * delta, r.min_v, r.max_v))
    };
    let set_clamped = |id: u32, mut v: i32| -> bool {
        if let Some(r) = linux_get_ctrl(video_dev, id) {
            if r.supported {
                v = clamp_i32(v, r.min_v, r.max_v);
            }
        }
        linux_set_ctrl(video_dev, id, v)
    };
    let set_exp_auto = |on: bool| -> bool {
        if !on {
            return linux_set_ctrl(video_dev, V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL);
        }
        if linux_set_ctrl(video_dev, V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_AUTO) {
            return true;
        }
        linux_set_ctrl(video_dev, V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_APERTURE_PRIORITY)
    };

    match action {
        "pan_left" => nudge(V4L2_CID_PAN_ABSOLUTE, -1),
        "pan_right" => nudge(V4L2_CID_PAN_ABSOLUTE, 1),
        "tilt_up" => nudge(V4L2_CID_TILT_ABSOLUTE, 1),
        "tilt_down" => nudge(V4L2_CID_TILT_ABSOLUTE, -1),
        "ptz_center" => {
            for id in [V4L2_CID_PAN_ABSOLUTE, V4L2_CID_TILT_ABSOLUTE, V4L2_CID_ZOOM_ABSOLUTE] {
                if let Some(r) = linux_get_ctrl(video_dev, id) {
                    if r.supported {
                        linux_set_ctrl(video_dev, id, r.def_v);
                    }
                }
            }
            true
        }
        "zoom" => set_clamped(V4L2_CID_ZOOM_ABSOLUTE, val.as_int(0) as i32),
        "wb_auto" => linux_set_ctrl(video_dev, V4L2_CID_AUTO_WHITE_BALANCE, if val.as_bool(false) { 1 } else { 0 }),
        "wb_rebalance" => {
            linux_set_ctrl(video_dev, V4L2_CID_AUTO_WHITE_BALANCE, 0);
            thread::sleep(Duration::from_millis(150));
            linux_set_ctrl(video_dev, V4L2_CID_AUTO_WHITE_BALANCE, 1)
        }
        "wb_temp" => {
            linux_set_ctrl(video_dev, V4L2_CID_AUTO_WHITE_BALANCE, 0);
            set_clamped(V4L2_CID_WHITE_BALANCE_TEMPERATURE, val.as_int(4800) as i32)
        }
        "exp_auto" => set_exp_auto(val.as_bool(false)),
        "exp_rebalance" => {
            set_exp_auto(false);
            thread::sleep(Duration::from_millis(150));
            set_exp_auto(true)
        }
        "brightness" => set_clamped(V4L2_CID_BRIGHTNESS, val.as_int(50) as i32),
        "backlight" => set_clamped(V4L2_CID_BACKLIGHT_COMPENSATION, val.as_int(9) as i32),
        "bright_reset" => {
            if let Some(r) = linux_get_ctrl(video_dev, V4L2_CID_BRIGHTNESS) {
                linux_set_ctrl(video_dev, V4L2_CID_BRIGHTNESS, r.def_v);
            }
            if let Some(r) = linux_get_ctrl(video_dev, V4L2_CID_BACKLIGHT_COMPENSATION) {
                linux_set_ctrl(video_dev, V4L2_CID_BACKLIGHT_COMPENSATION, r.def_v);
            }
            true
        }
        "exposure" => {
            set_exp_auto(false);
            set_clamped(V4L2_CID_EXPOSURE_ABSOLUTE, val.as_int(330) as i32)
        }
        "gain" => {
            set_exp_auto(false);
            set_clamped(V4L2_CID_GAIN, val.as_int(6) as i32)
        }
        "exp_reset" => {
            for id in [V4L2_CID_BRIGHTNESS, V4L2_CID_BACKLIGHT_COMPENSATION, V4L2_CID_EXPOSURE_ABSOLUTE, V4L2_CID_GAIN] {
                if let Some(r) = linux_get_ctrl(video_dev, id) {
                    if r.supported {
                        linux_set_ctrl(video_dev, id, r.def_v);
                    }
                }
            }
            true
        }
        "focus_auto" => linux_set_ctrl(video_dev, V4L2_CID_FOCUS_AUTO, if val.as_bool(false) { 1 } else { 0 }),
        "focus_refocus" => {
            linux_set_ctrl(video_dev, V4L2_CID_FOCUS_AUTO, 0);
            thread::sleep(Duration::from_millis(150));
            linux_set_ctrl(video_dev, V4L2_CID_FOCUS_AUTO, 1)
        }
        "focus_abs" => {
            linux_set_ctrl(video_dev, V4L2_CID_FOCUS_AUTO, 0);
            set_clamped(V4L2_CID_FOCUS_ABSOLUTE, val.as_int(50) as i32)
        }
        _ => false,
    }
}

#[cfg(windows)]
mod win_cam {
    use super::{clamp_i32, CtrlRange, UvcState};
    use crate::json::Json;
    use std::collections::BTreeMap;
    use std::ffi::c_void;
    use std::ptr;
    use std::sync::{Mutex, OnceLock};
    use std::thread;
    use std::time::Duration;

    #[repr(C)]
    #[derive(Clone, Copy)]
    struct Guid {
        data1: u32,
        data2: u16,
        data3: u16,
        data4: [u8; 8],
    }

    #[repr(C)]
    struct KspNode {
        set: Guid,
        id: u32,
        flags: u32,
        node_id: u32,
        reserved: u32,
    }

    // 64-bit VARIANT is 24 bytes (vt: u16 at offset 0, bstrVal: *const u16 at offset 8)
    #[repr(C)]
    struct Variant {
        vt: u16,
        _res: [u16; 3],
        val_ptr: *mut c_void,
        _pad: usize,
    }

    const CLSID_SYSTEM_DEVICE_ENUM: Guid = Guid { data1: 0x62be5d10, data2: 0x60eb, data3: 0x11d0, data4: [0xbd, 0x3b, 0x00, 0xa0, 0xc9, 0x11, 0xce, 0x86] };
    const IID_ICREATE_DEV_ENUM: Guid     = Guid { data1: 0x29840822, data2: 0x5b84, data3: 0x11d0, data4: [0xbd, 0x3b, 0x00, 0xa0, 0xc9, 0x11, 0xce, 0x86] };
    const CLSID_VIDEO_INPUT_CAT: Guid    = Guid { data1: 0x860bb310, data2: 0x5d01, data3: 0x11d0, data4: [0xbd, 0x3b, 0x00, 0xa0, 0xc9, 0x11, 0xce, 0x86] };
    const IID_IPROPERTY_BAG: Guid        = Guid { data1: 0x55272a00, data2: 0x42cb, data3: 0x11ce, data4: [0x81, 0x35, 0x00, 0xaa, 0x00, 0x4b, 0xb8, 0x51] };
    const IID_IBASE_FILTER: Guid         = Guid { data1: 0x56a86895, data2: 0x0ad4, data3: 0x11ce, data4: [0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70] };
    const IID_IKS_CONTROL: Guid          = Guid { data1: 0x28f54685, data2: 0x06fd, data3: 0x11d2, data4: [0xb2, 0x7a, 0x00, 0xa0, 0xc9, 0x22, 0x31, 0x96] };
    const IID_IAM_CAMERA_CONTROL: Guid   = Guid { data1: 0xc6e13370, data2: 0x30ac, data3: 0x11d0, data4: [0xa1, 0x8c, 0x00, 0xa0, 0xc9, 0x11, 0x89, 0x56] };
    const IID_IAM_VIDEO_PROC_AMP: Guid   = Guid { data1: 0xc6e13360, data2: 0x30ac, data3: 0x11d0, data4: [0xa1, 0x8c, 0x00, 0xa0, 0xc9, 0x11, 0x89, 0x56] };
    const GUID_OBSBOT_XU: Guid           = Guid { data1: 0x9a1e7291, data2: 0x6843, data3: 0x4683, data4: [0x6d, 0x92, 0x39, 0xbc, 0x79, 0x06, 0xee, 0x49] };

    #[link(name = "ole32")]
    extern "system" {
        fn CoInitializeEx(pv_reserved: *mut c_void, dw_co_init: u32) -> i32;
        fn CoUninitialize();
        fn CoCreateInstance(
            rclsid: *const Guid,
            p_unk_outer: *mut c_void,
            dw_cls_context: u32,
            riid: *const Guid,
            ppv: *mut *mut c_void,
        ) -> i32;
    }

    #[link(name = "oleaut32")]
    extern "system" {
        fn VariantInit(pvarg: *mut Variant);
        fn VariantClear(pvarg: *mut Variant) -> i32;
    }

    fn xu_cache() -> &'static Mutex<BTreeMap<String, u32>> {
        static CACHE: OnceLock<Mutex<BTreeMap<String, u32>>> = OnceLock::new();
        CACHE.get_or_init(|| Mutex::new(BTreeMap::new()))
    }

    #[inline]
    unsafe fn vtbl_slot(obj: *mut c_void, slot: usize) -> *const c_void {
        let vt = *(obj as *const *const *const c_void);
        *vt.add(slot)
    }

    unsafe fn com_release(p: &mut *mut c_void) {
        if !p.is_null() {
            let f: extern "system" fn(*mut c_void) -> u32 = std::mem::transmute(vtbl_slot(*p, 2));
            f(*p);
            *p = ptr::null_mut();
        }
    }

    unsafe fn com_qi(obj: *mut c_void, iid: &Guid, out: &mut *mut c_void) -> i32 {
        let f: extern "system" fn(*mut c_void, *const Guid, *mut *mut c_void) -> i32 =
            std::mem::transmute(vtbl_slot(obj, 0));
        f(obj, iid as *const Guid, out as *mut *mut c_void)
    }

    struct ComGuard(bool);
    impl ComGuard {
        fn new() -> Self {
            let hr = unsafe { CoInitializeEx(ptr::null_mut(), 2 /* COINIT_APARTMENTTHREADED */) };
            Self(hr == 0 || hr == 1)
        }
    }
    impl Drop for ComGuard {
        fn drop(&mut self) {
            if self.0 {
                unsafe { CoUninitialize(); }
            }
        }
    }

    unsafe fn utf16_ptr_to_string(p: *const u16) -> String {
        if p.is_null() {
            return String::new();
        }
        let mut len = 0usize;
        while *p.add(len) != 0 && len < 1024 {
            len += 1;
        }
        String::from_utf16_lossy(std::slice::from_raw_parts(p, len))
    }

    fn with_capture_filter<F: FnMut(*mut c_void) -> bool>(video_dev: &str, mut f: F) -> bool {
        let _com = ComGuard::new();
        let target = video_dev.to_ascii_lowercase();
        if target.is_empty() {
            return false;
        }
        unsafe {
            let mut p_dev_enum: *mut c_void = ptr::null_mut();
            let hr = CoCreateInstance(
                &CLSID_SYSTEM_DEVICE_ENUM,
                ptr::null_mut(),
                1, // CLSCTX_INPROC_SERVER
                &IID_ICREATE_DEV_ENUM,
                &mut p_dev_enum,
            );
            if hr < 0 || p_dev_enum.is_null() {
                return false;
            }
            let mut p_enum: *mut c_void = ptr::null_mut();
            let create_enum: extern "system" fn(*mut c_void, *const Guid, *mut *mut c_void, u32) -> i32 =
                std::mem::transmute(vtbl_slot(p_dev_enum, 3));
            if create_enum(p_dev_enum, &CLSID_VIDEO_INPUT_CAT, &mut p_enum, 0) != 0 || p_enum.is_null() {
                com_release(&mut p_dev_enum);
                return false;
            }

            let next_fn: extern "system" fn(*mut c_void, u32, *mut *mut c_void, *mut u32) -> i32 =
                std::mem::transmute(vtbl_slot(p_enum, 3));
            let friendly_w: Vec<u16> = "FriendlyName\0".encode_utf16().collect();
            let mut handled = false;

            loop {
                let mut p_mon: *mut c_void = ptr::null_mut();
                let mut fetched: u32 = 0;
                if next_fn(p_enum, 1, &mut p_mon, &mut fetched) != 0 || fetched == 0 || p_mon.is_null() {
                    break;
                }
                let mut fname = String::new();
                let mut p_bag: *mut c_void = ptr::null_mut();
                let bind_storage: extern "system" fn(*mut c_void, *mut c_void, *mut c_void, *const Guid, *mut *mut c_void) -> i32 =
                    std::mem::transmute(vtbl_slot(p_mon, 9));
                if bind_storage(p_mon, ptr::null_mut(), ptr::null_mut(), &IID_IPROPERTY_BAG, &mut p_bag) == 0 && !p_bag.is_null() {
                    let mut var = Variant { vt: 0, _res: [0; 3], val_ptr: ptr::null_mut(), _pad: 0 };
                    VariantInit(&mut var);
                    let bag_read: extern "system" fn(*mut c_void, *const u16, *mut Variant, *mut c_void) -> i32 =
                        std::mem::transmute(vtbl_slot(p_bag, 3));
                    if bag_read(p_bag, friendly_w.as_ptr(), &mut var, ptr::null_mut()) == 0 {
                        if var.vt == 8 /* VT_BSTR */ && !var.val_ptr.is_null() {
                            fname = utf16_ptr_to_string(var.val_ptr as *const u16);
                        }
                        VariantClear(&mut var);
                    }
                    com_release(&mut p_bag);
                }

                let fl = fname.to_ascii_lowercase();
                if fl == target || fl.contains(&target) {
                    let mut p_flt: *mut c_void = ptr::null_mut();
                    let bind_obj: extern "system" fn(*mut c_void, *mut c_void, *mut c_void, *const Guid, *mut *mut c_void) -> i32 =
                        std::mem::transmute(vtbl_slot(p_mon, 8));
                    if bind_obj(p_mon, ptr::null_mut(), ptr::null_mut(), &IID_IBASE_FILTER, &mut p_flt) >= 0 && !p_flt.is_null() {
                        let done = f(p_flt);
                        com_release(&mut p_flt);
                        if done {
                            com_release(&mut p_mon);
                            handled = true;
                            break;
                        }
                    }
                }
                com_release(&mut p_mon);
            }

            com_release(&mut p_enum);
            com_release(&mut p_dev_enum);
            handled
        }
    }

    pub fn xu_transfer(video_dev: &str, selector: u8, buf: &mut [u8], is_set: bool) -> bool {
        if video_dev.is_empty() || buf.is_empty() {
            return false;
        }
        let key = video_dev.to_ascii_lowercase();
        let mut nodes: Vec<u32> = Vec::with_capacity(17);
        if let Ok(m) = xu_cache().lock() {
            if let Some(&n) = m.get(&key) {
                nodes.push(n);
            }
        }
        for n in 0..16u32 {
            if !nodes.contains(&n) {
                nodes.push(n);
            }
        }
        let flags: u32 = (if is_set { 0x0000_0002 } else { 0x0000_0001 }) | 0x1000_0000;
        with_capture_filter(video_dev, |p_flt| unsafe {
            let mut p_ks: *mut c_void = ptr::null_mut();
            if com_qi(p_flt, &IID_IKS_CONTROL, &mut p_ks) < 0 || p_ks.is_null() {
                return false;
            }
            let ks_prop: extern "system" fn(*mut c_void, *mut c_void, u32, *mut c_void, u32, *mut u32) -> i32 =
                std::mem::transmute(vtbl_slot(p_ks, 3));
            let mut ok = false;
            for &node_id in &nodes {
                let mut ksp = KspNode {
                    set: GUID_OBSBOT_XU,
                    id: selector as u32,
                    flags,
                    node_id,
                    reserved: 0,
                };
                let mut ret_bytes: u32 = 0;
                let hr = ks_prop(
                    p_ks,
                    &mut ksp as *mut KspNode as *mut c_void,
                    std::mem::size_of::<KspNode>() as u32,
                    buf.as_mut_ptr() as *mut c_void,
                    buf.len() as u32,
                    &mut ret_bytes,
                );
                if hr >= 0 {
                    if let Ok(mut m) = xu_cache().lock() {
                        m.insert(key.clone(), node_id);
                    }
                    ok = true;
                    break;
                }
            }
            com_release(&mut p_ks);
            ok
        })
    }

    unsafe fn ds_read_prop(iface: *mut c_void, prop: i32, out: &mut CtrlRange) -> bool {
        if iface.is_null() {
            return false;
        }
        let get_range: extern "system" fn(*mut c_void, i32, *mut i32, *mut i32, *mut i32, *mut i32, *mut i32) -> i32 =
            std::mem::transmute(vtbl_slot(iface, 3));
        let (mut mn, mut mx, mut step, mut def, mut caps) = (0i32, 0i32, 1i32, 0i32, 0i32);
        if get_range(iface, prop, &mut mn, &mut mx, &mut step, &mut def, &mut caps) < 0 {
            return false;
        }
        out.supported = true;
        out.min_v = mn;
        out.max_v = mx;
        out.step = step.max(1);
        out.def_v = def;
        let get_val: extern "system" fn(*mut c_void, i32, *mut i32, *mut i32) -> i32 =
            std::mem::transmute(vtbl_slot(iface, 5));
        let (mut cur, mut fl) = (def, 0i32);
        if get_val(iface, prop, &mut cur, &mut fl) >= 0 {
            out.cur_v = cur;
            out.is_auto = (fl & 1) != 0;
        } else {
            out.cur_v = def;
        }
        true
    }

    unsafe fn ds_set_prop(iface: *mut c_void, prop: i32, mut v: i32, flags: i32) -> bool {
        if iface.is_null() {
            return false;
        }
        let mut r = CtrlRange::default();
        if ds_read_prop(iface, prop, &mut r) {
            v = clamp_i32(v, r.min_v, r.max_v);
        }
        let set_val: extern "system" fn(*mut c_void, i32, i32, i32) -> i32 =
            std::mem::transmute(vtbl_slot(iface, 4));
        set_val(iface, prop, v, flags) >= 0
    }

    pub fn read_uvc_state(video_dev: &str) -> UvcState {
        let mut st = UvcState::default();
        with_capture_filter(video_dev, |p_flt| unsafe {
            let mut p_cam: *mut c_void = ptr::null_mut();
            let mut p_amp: *mut c_void = ptr::null_mut();
            let _ = com_qi(p_flt, &IID_IAM_CAMERA_CONTROL, &mut p_cam);
            let _ = com_qi(p_flt, &IID_IAM_VIDEO_PROC_AMP, &mut p_amp);
            if !p_cam.is_null() {
                st.ok = true;
                ds_read_prop(p_cam, 0, &mut st.pan);
                ds_read_prop(p_cam, 1, &mut st.tilt);
                ds_read_prop(p_cam, 3, &mut st.zoom);
                if ds_read_prop(p_cam, 4, &mut st.exposure) { st.exp_auto = st.exposure.is_auto; }
                if ds_read_prop(p_cam, 6, &mut st.focus) { st.focus_auto = st.focus.is_auto; }
                st.has_ptz = st.pan.supported || st.tilt.supported || st.zoom.supported;
            }
            if !p_amp.is_null() {
                st.ok = true;
                ds_read_prop(p_amp, 0, &mut st.brightness);
                if ds_read_prop(p_amp, 4, &mut st.wb_temp) { st.wb_auto = st.wb_temp.is_auto; }
                ds_read_prop(p_amp, 8, &mut st.backlight);
                ds_read_prop(p_amp, 9, &mut st.gain);
            }
            com_release(&mut p_cam);
            com_release(&mut p_amp);
            true
        });
        st
    }

    pub fn apply_uvc_action(video_dev: &str, action: &str, val: &Json) -> bool {
        let mut ok = false;
        with_capture_filter(video_dev, |p_flt| unsafe {
            let mut p_cam: *mut c_void = ptr::null_mut();
            let mut p_amp: *mut c_void = ptr::null_mut();
            let _ = com_qi(p_flt, &IID_IAM_CAMERA_CONTROL, &mut p_cam);
            let _ = com_qi(p_flt, &IID_IAM_VIDEO_PROC_AMP, &mut p_amp);

            let nudge = |iface: *mut c_void, prop: i32, dir: i32| -> bool {
                let mut r = CtrlRange::default();
                if !ds_read_prop(iface, prop, &mut r) { return false; }
                let span = (r.max_v - r.min_v).max(1);
                let delta = ((span / 24 / r.step) * r.step).max(r.step);
                ds_set_prop(iface, prop, r.cur_v + dir * delta, 2)
            };

            ok = match action {
                "pan_left" => nudge(p_cam, 0, -1),
                "pan_right" => nudge(p_cam, 0, 1),
                "tilt_up" => nudge(p_cam, 1, 1),
                "tilt_down" => nudge(p_cam, 1, -1),
                "ptz_center" => {
                    for prop in [0, 1, 3] {
                        let mut r = CtrlRange::default();
                        if ds_read_prop(p_cam, prop, &mut r) {
                            ds_set_prop(p_cam, prop, r.def_v, 2);
                        }
                    }
                    true
                }
                "zoom" => ds_set_prop(p_cam, 3, val.as_int(0) as i32, 2),
                "focus_auto" => {
                    let mut r = CtrlRange::default();
                    ds_read_prop(p_cam, 6, &mut r);
                    ds_set_prop(p_cam, 6, r.cur_v, if val.as_bool(false) { 1 } else { 2 })
                }
                "focus_refocus" => {
                    let mut r = CtrlRange::default();
                    ds_read_prop(p_cam, 6, &mut r);
                    ds_set_prop(p_cam, 6, r.cur_v, 2);
                    thread::sleep(Duration::from_millis(150));
                    ds_set_prop(p_cam, 6, r.cur_v, 1)
                }
                "focus_abs" => ds_set_prop(p_cam, 6, val.as_int(50) as i32, 2),
                "exp_auto" => {
                    let mut r = CtrlRange::default();
                    ds_read_prop(p_cam, 4, &mut r);
                    ds_set_prop(p_cam, 4, r.cur_v, if val.as_bool(false) { 1 } else { 2 })
                }
                "exp_rebalance" => {
                    let mut r = CtrlRange::default();
                    ds_read_prop(p_cam, 4, &mut r);
                    ds_set_prop(p_cam, 4, r.cur_v, 2);
                    thread::sleep(Duration::from_millis(150));
                    ds_set_prop(p_cam, 4, r.cur_v, 1)
                }
                "exposure" => ds_set_prop(p_cam, 4, val.as_int(-5) as i32, 2),
                "wb_auto" => {
                    let mut r = CtrlRange::default();
                    ds_read_prop(p_amp, 4, &mut r);
                    ds_set_prop(p_amp, 4, r.cur_v, if val.as_bool(false) { 1 } else { 2 })
                }
                "wb_rebalance" => {
                    let mut r = CtrlRange::default();
                    ds_read_prop(p_amp, 4, &mut r);
                    ds_set_prop(p_amp, 4, r.cur_v, 2);
                    thread::sleep(Duration::from_millis(150));
                    ds_set_prop(p_amp, 4, r.cur_v, 1)
                }
                "wb_temp" => ds_set_prop(p_amp, 4, val.as_int(4800) as i32, 2),
                "brightness" => ds_set_prop(p_amp, 0, val.as_int(50) as i32, 2),
                "backlight" => ds_set_prop(p_amp, 8, val.as_int(0) as i32, 2),
                "gain" => ds_set_prop(p_amp, 9, val.as_int(0) as i32, 2),
                "bright_reset" => {
                    let mut r = CtrlRange::default();
                    if ds_read_prop(p_amp, 0, &mut r) { ds_set_prop(p_amp, 0, r.def_v, 2); }
                    if ds_read_prop(p_amp, 8, &mut r) { ds_set_prop(p_amp, 8, r.def_v, 2); }
                    true
                }
                "exp_reset" => {
                    for (iface, prop) in [(p_amp, 0), (p_amp, 8), (p_cam, 4), (p_amp, 9)] {
                        let mut r = CtrlRange::default();
                        if ds_read_prop(iface, prop, &mut r) {
                            ds_set_prop(iface, prop, r.def_v, 2);
                        }
                    }
                    true
                }
                _ => false,
            };

            com_release(&mut p_cam);
            com_release(&mut p_amp);
            true
        });
        ok
    }
}

#[cfg(windows)]
use win_cam::{apply_uvc_action, read_uvc_state, xu_transfer};

fn send_visca(cfg: &ViscaCfg, payload: &[u8]) -> bool {
    if !cfg.enabled || cfg.host.is_empty() {
        return false;
    }
    let port = if cfg.port > 0 {
        cfg.port
    } else if cfg.proto == "tcp" {
        5678
    } else {
        52381
    };
    let addr_str = format!("{}:{}", cfg.host, port);
    let addr = match addr_str.to_socket_addrs().ok().and_then(|mut it| it.next()) {
        Some(a) => a,
        None => return false,
    };
    if cfg.proto == "tcp" {
        if let Ok(mut s) = TcpStream::connect_timeout(&addr, Duration::from_millis(1500)) {
            let _ = s.set_write_timeout(Some(Duration::from_millis(1500)));
            return s.write_all(payload).is_ok();
        }
        return false;
    }
    let sock = match UdpSocket::bind("0.0.0.0:0") {
        Ok(s) => s,
        Err(_) => return false,
    };
    let seq = G_VISCA_SEQ.fetch_add(1, Ordering::Relaxed).wrapping_add(1);
    let mut pkt = Vec::with_capacity(8 + payload.len());
    pkt.push(0x01);
    pkt.push(0x00);
    pkt.extend_from_slice(&(payload.len() as u16).to_be_bytes());
    pkt.extend_from_slice(&seq.to_be_bytes());
    pkt.extend_from_slice(payload);
    sock.send_to(&pkt, addr).map(|n| n == pkt.len()).unwrap_or(false)
}

fn apply_visca_action(cfg: &ViscaCfg, action: &str, val: &Json) -> bool {
    let stop_pt = [0x81, 0x01, 0x06, 0x01, 0x06, 0x06, 0x03, 0x03, 0xFF];
    let stop_zm = [0x81, 0x01, 0x04, 0x07, 0x00, 0xFF];
    let nudge = |go: &[u8], stop: &[u8]| -> bool {
        if !send_visca(cfg, go) {
            return false;
        }
        thread::sleep(Duration::from_millis(180));
        send_visca(cfg, stop)
    };
    match action {
        "pan_left" => nudge(&[0x81, 0x01, 0x06, 0x01, 0x06, 0x06, 0x01, 0x03, 0xFF], &stop_pt),
        "pan_right" => nudge(&[0x81, 0x01, 0x06, 0x01, 0x06, 0x06, 0x02, 0x03, 0xFF], &stop_pt),
        "tilt_up" => nudge(&[0x81, 0x01, 0x06, 0x01, 0x06, 0x06, 0x03, 0x01, 0xFF], &stop_pt),
        "tilt_down" => nudge(&[0x81, 0x01, 0x06, 0x01, 0x06, 0x06, 0x03, 0x02, 0xFF], &stop_pt),
        "ptz_center" => {
            send_visca(cfg, &[0x81, 0x01, 0x06, 0x04, 0xFF]);
            send_visca(cfg, &[0x81, 0x01, 0x04, 0x47, 0x00, 0x00, 0x00, 0x00, 0xFF])
        }
        "zoom" => {
            let z = clamp_i32(val.as_int(0) as i32, 0, 12);
            let zv = ((z * 0x4000) / 12) as u16;
            send_visca(cfg, &[
                0x81, 0x01, 0x04, 0x47,
                ((zv >> 12) & 0xF) as u8, ((zv >> 8) & 0xF) as u8,
                ((zv >> 4) & 0xF) as u8, (zv & 0xF) as u8, 0xFF,
            ])
        }
        "zoom_in" => nudge(&[0x81, 0x01, 0x04, 0x07, 0x24, 0xFF], &stop_zm),
        "zoom_out" => nudge(&[0x81, 0x01, 0x04, 0x07, 0x34, 0xFF], &stop_zm),
        "focus_auto" => send_visca(cfg, &[0x81, 0x01, 0x04, 0x38, if val.as_bool(false) { 0x02 } else { 0x03 }, 0xFF]),
        "focus_refocus" => send_visca(cfg, &[0x81, 0x01, 0x04, 0x18, 0x01, 0xFF]),
        "wb_auto" => send_visca(cfg, &[0x81, 0x01, 0x04, 0x35, if val.as_bool(false) { 0x00 } else { 0x05 }, 0xFF]),
        "wb_rebalance" => send_visca(cfg, &[0x81, 0x01, 0x04, 0x10, 0x05, 0xFF]),
        "preset_recall" => send_visca(cfg, &[0x81, 0x01, 0x04, 0x3F, 0x02, clamp_i32(val.as_int(0) as i32, 0, 15) as u8, 0xFF]),
        "preset_set" => send_visca(cfg, &[0x81, 0x01, 0x04, 0x3F, 0x01, clamp_i32(val.as_int(0) as i32, 0, 15) as u8, 0xFF]),
        "wake" => send_visca(cfg, &[0x81, 0x01, 0x04, 0x00, 0x02, 0xFF]),
        "sleep" => send_visca(cfg, &[0x81, 0x01, 0x04, 0x00, 0x03, 0xFF]),
        _ => false,
    }
}

fn get_xu_status(video_dev: &str) -> Json {
    let mut j = Json::object();
    j.set("xu_ok", false);
    j.set("awake", true);
    j.set("hdr", false);
    j.set("face_ae", false);
    j.set("fov", "wide");
    j.set("sport_speed", false);
    let mut b = vec![0u8; XU_FRAME_LEN];
    if !xu_transfer(video_dev, XU_SETTINGS_SELECTOR, &mut b, false) {
        return j;
    }
    j.set("xu_ok", true);
    j.set("awake", b[0x02] == 0);
    j.set("hdr", b[0x06] != 0);
    j.set("face_ae", b[0x07] == 1);
    let fovs = ["wide", "medium", "narrow", "custom"];
    let fi = b[0x11] as usize;
    j.set("fov", if fi < fovs.len() { fovs[fi] } else { "wide" });
    j.set("sport_speed", b[0x24] == 2);
    j
}

fn set_xu_sleep(video_dev: &str, sleep_on: bool) -> bool {
    let mut frame = build_v3_frame(0xA0C2, 0x02, &[if sleep_on { 1 } else { 0 }, 0, 0, 0]);
    xu_transfer(video_dev, XU_VENDOR_SELECTOR, &mut frame, true)
}

fn apply_xu_action(video_dev: &str, action: &str, val: &Json) -> bool {
    match action {
        "wake" => set_xu_sleep(video_dev, false),
        "sleep" => set_xu_sleep(video_dev, true),
        "ai_mode" => {
            let bytes: [u8; 4] = match val.as_str("").as_str() {
                "stop" => [0x16, 0x02, 0x00, 0x00],
                "group" => [0x16, 0x02, 0x01, 0x00],
                "normal" => [0x16, 0x02, 0x02, 0x00],
                "upperbody" => [0x16, 0x02, 0x02, 0x01],
                "closeup" => [0x16, 0x02, 0x02, 0x02],
                "headless" => [0x16, 0x02, 0x02, 0x03],
                "lowerbody" => [0x16, 0x02, 0x02, 0x04],
                "hand" => [0x16, 0x02, 0x03, 0x00],
                "whiteboard" => [0x16, 0x02, 0x04, 0x00],
                "desk" => [0x16, 0x02, 0x05, 0x00],
                _ => return false,
            };
            let mut b = vec![0u8; XU_FRAME_LEN];
            b[..4].copy_from_slice(&bytes);
            if xu_transfer(video_dev, XU_SETTINGS_SELECTOR, &mut b, true) {
                thread::sleep(Duration::from_millis(150));
                true
            } else {
                false
            }
        }
        "hdr" => {
            let mut b = settings_buf(0x01, if val.as_bool(false) { 1 } else { 0 });
            xu_transfer(video_dev, XU_SETTINGS_SELECTOR, &mut b, true)
        }
        "face_ae" => {
            let mut b = settings_buf(0x03, if val.as_bool(false) { 1 } else { 0 });
            xu_transfer(video_dev, XU_SETTINGS_SELECTOR, &mut b, true)
        }
        "fov" => {
            let f = val.as_str("wide");
            let fv = if f == "medium" { 1 } else if f == "narrow" { 2 } else { 0 };
            let mut b = settings_buf(0x04, fv);
            xu_transfer(video_dev, XU_SETTINGS_SELECTOR, &mut b, true)
        }
        "track_sport" => {
            let mut frame = build_v3_frame(0x0CC4, 0x04, &[if val.as_bool(false) { 2 } else { 0 }]);
            xu_transfer(video_dev, XU_VENDOR_SELECTOR, &mut frame, true)
        }
        "face_focus" => {
            let mut frame = build_v3_frame(0x3602, 0x02, &[if val.as_bool(false) { 1 } else { 0 }, 0, 0, 0]);
            xu_transfer(video_dev, XU_VENDOR_SELECTOR, &mut frame, true)
        }
        _ => false,
    }
}

pub fn is_obsbot_device(video_dev: &str) -> bool {
    if video_dev.is_empty() {
        return false;
    }
    if video_dev.to_ascii_lowercase().contains("obsbot") {
        return true;
    }
    #[cfg(unix)]
    {
        let f = match OpenOptions::new().read(true).write(true).open(video_dev) {
            Ok(f) => f,
            Err(_) => return false,
        };
        let mut cap = [0u8; 104];
        if unsafe { ioctl(f.as_raw_fd(), VIDIOC_QUERYCAP, cap.as_mut_ptr()) } == 0 {
            return c_str_from_bytes(&cap[16..48]).to_ascii_lowercase().contains("obsbot");
        }
    }
    false
}

pub fn ensure_awake(video_dev: &str) -> bool {
    if !is_obsbot_device(video_dev) {
        return false;
    }
    let xu = get_xu_status(video_dev);
    if !xu.get("xu_ok").as_bool(false) || !xu.get("awake").as_bool(true) {
        if set_xu_sleep(video_dev, false) {
            thread::sleep(Duration::from_millis(250));
            return true;
        }
    }
    false
}

pub fn sleep_if_obsbot(video_dev: &str) -> bool {
    if !is_obsbot_device(video_dev) {
        return false;
    }
    set_xu_sleep(video_dev, true)
}

pub fn get_camera_state(video_dev: &str, visca: &ViscaCfg) -> Json {
    let obsbot = is_obsbot_device(video_dev);
    let uvc = read_uvc_state(video_dev);
    let xu = if obsbot {
        get_xu_status(video_dev)
    } else {
        let mut x = Json::object();
        x.set("xu_ok", false);
        x.set("awake", true);
        x.set("hdr", false);
        x.set("face_ae", false);
        x.set("fov", "wide");
        x.set("sport_speed", false);
        x
    };

    let rng_json = |r: CtrlRange, dmin: i32, dmax: i32| -> Json {
        let mut o = Json::object();
        o.set("supported", r.supported);
        o.set("min", if r.supported { r.min_v } else { dmin });
        o.set("max", if r.supported { r.max_v } else { dmax });
        o.set("step", if r.supported { r.step } else { 1 });
        o
    };

    let mut st = Json::object();
    st.set("ok", true);
    st.set("video_dev", video_dev);
    st.set("v4l2_ok", uvc.ok || (visca.enabled && !visca.host.is_empty()));
    st.set("has_ptz", uvc.has_ptz || (visca.enabled && !visca.host.is_empty()));
    st.set("is_obsbot", obsbot);
    st.set("xu", xu);
    let ctrl_tag = if obsbot {
        if cfg!(windows) { "OBSBOT XU + DirectShow" } else { "OBSBOT XU + V4L2" }
    } else if visca.enabled && !visca.host.is_empty() {
        "VISCA-over-IP"
    } else if cfg!(windows) {
        "UVC PTZ (DirectShow)"
    } else {
        "UVC PTZ (V4L2)"
    };
    st.set("ctrl_tag", ctrl_tag);
    st.set("wb_auto", uvc.wb_auto);
    st.set("wb_temp", if uvc.wb_temp.supported { uvc.wb_temp.cur_v } else { 4800 });
    st.set("exp_auto", uvc.exp_auto);
    st.set("brightness", if uvc.brightness.supported { uvc.brightness.cur_v } else { 50 });
    st.set("backlight", if uvc.backlight.supported { uvc.backlight.cur_v } else { 9 });
    st.set("exposure", if uvc.exposure.supported { uvc.exposure.cur_v } else { 330 });
    st.set("gain", if uvc.gain.supported { uvc.gain.cur_v } else { 6 });
    st.set("focus_auto", uvc.focus_auto);
    st.set("focus_abs", if uvc.focus.supported { uvc.focus.cur_v } else { 50 });
    st.set("zoom", if uvc.zoom.supported { uvc.zoom.cur_v } else { 0 });

    let mut ranges = Json::object();
    ranges.set("zoom", rng_json(uvc.zoom, 0, 12));
    ranges.set("wb_temp", rng_json(uvc.wb_temp, 2000, 10000));
    ranges.set("brightness", rng_json(uvc.brightness, 0, 100));
    ranges.set("backlight", rng_json(uvc.backlight, 0, 18));
    ranges.set("exposure", rng_json(uvc.exposure, 1, 2500));
    ranges.set("gain", rng_json(uvc.gain, 1, 128));
    ranges.set("focus_abs", rng_json(uvc.focus, 0, 100));
    st.set("ranges", ranges);

    let mut vj = Json::object();
    vj.set("enabled", visca.enabled);
    vj.set("host", visca.host.as_str());
    vj.set("port", visca.port);
    vj.set("proto", visca.proto.as_str());
    st.set("visca", vj);
    st
}

pub fn apply_camera_action(video_dev: &str, visca: &ViscaCfg, action: &str, value: &Json) -> Json {
    let is_xu = matches!(
        action,
        "wake" | "sleep" | "ai_mode" | "track_sport" | "fov" | "hdr" | "face_ae" | "face_focus"
    );
    let is_visca_only = matches!(action, "preset_recall" | "preset_set" | "zoom_in" | "zoom_out");

    let ok = if is_visca_only {
        apply_visca_action(visca, action, value)
    } else if visca.enabled && !visca.host.is_empty() && !is_obsbot_device(video_dev) {
        apply_visca_action(visca, action, value) || (!is_xu && apply_uvc_action(video_dev, action, value))
    } else if is_xu {
        apply_xu_action(video_dev, action, value) || (visca.enabled && !visca.host.is_empty() && apply_visca_action(visca, action, value))
    } else {
        apply_uvc_action(video_dev, action, value) || (visca.enabled && !visca.host.is_empty() && apply_visca_action(visca, action, value))
    };

    let mut res = get_camera_state(video_dev, visca);
    if !ok {
        res.set("ok", false);
        res.set("error", format!("Camera action '{}' was rejected or unsupported by device", action));
    }
    res
}
