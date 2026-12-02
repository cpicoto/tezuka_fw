#include "cam_ctrl.h"
#include "platform.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#ifdef __linux__
  #include <fcntl.h>
  #include <linux/usb/video.h>
  #include <linux/uvcvideo.h>
  #include <linux/videodev2.h>
  #include <sys/ioctl.h>
  #include <unistd.h>
#elif defined(_WIN32)
  #include <objbase.h>
  #include <oleauto.h>
#endif

namespace camctrl {

namespace {

constexpr uint8_t XU_UNIT              = 0x02;
constexpr uint8_t XU_VENDOR_SELECTOR   = 0x02;
constexpr uint8_t XU_SETTINGS_SELECTOR = 0x06;
constexpr size_t  XU_FRAME_LEN         = 60;

std::atomic<uint16_t> g_xu_seq{0};
std::atomic<uint32_t> g_visca_seq{0};

int clamp_i(int v, int lo, int hi) {
    return std::max(lo, std::min(hi, v));
}

std::string to_lower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

uint16_t crc16_usb(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1) ? static_cast<uint16_t>((crc >> 1) ^ 0xA001) : static_cast<uint16_t>(crc >> 1);
        }
    }
    return static_cast<uint16_t>(crc ^ 0xFFFF);
}

void put_le16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

std::vector<uint8_t> build_v3_frame(uint16_t cmd, uint8_t receiver, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> frame(XU_FRAME_LEN, 0);
    uint16_t seq = static_cast<uint16_t>((++g_xu_seq) ? g_xu_seq.load() : ++g_xu_seq);
    frame[0] = 0xAA;
    frame[1] = 0x25;
    put_le16(&frame[2], seq);
    put_le16(&frame[4], 12);
    frame[8] = 0x0A;
    frame[9] = receiver;
    put_le16(&frame[10], cmd);
    if (!payload.empty() && 16 + payload.size() <= XU_FRAME_LEN) {
        put_le16(&frame[12], static_cast<uint16_t>(payload.size()));
        std::memcpy(&frame[16], payload.data(), payload.size());
        std::vector<uint8_t> seg(frame.begin() + 12, frame.begin() + 16 + payload.size());
        seg[2] = 0; seg[3] = 0;
        put_le16(&frame[14], crc16_usb(seg.data(), seg.size()));
    }
    uint8_t head[12];
    std::memcpy(head, frame.data(), 12);
    head[6] = 0; head[7] = 0;
    put_le16(&frame[6], crc16_usb(head, 12));
    return frame;
}

std::vector<uint8_t> settings_buf(uint8_t tag, uint8_t val) {
    std::vector<uint8_t> buf(XU_FRAME_LEN, 0);
    buf[0] = tag;
    buf[1] = 0x01;
    buf[2] = val;
    return buf;
}

struct CtrlRange {
    bool supported = false;
    int min_v = 0;
    int max_v = 0;
    int step  = 1;
    int def_v = 0;
    int cur_v = 0;
    bool is_auto = false;
};

struct UvcState {
    bool ok = false;
    bool has_ptz = false;
    CtrlRange pan, tilt, zoom;
    CtrlRange wb_temp, brightness, backlight, exposure, gain, focus;
    bool wb_auto = true;
    bool exp_auto = true;
    bool focus_auto = true;
};

// =========================================================================
// LINUX BACKEND: Direct V4L2 ioctl + UVCIOC_CTRL_QUERY (zero subprocesses!)
// =========================================================================
#ifdef __linux__

bool xu_transfer(const std::string& video_dev, uint8_t selector, std::vector<uint8_t>& buf, bool is_set) {
    if (video_dev.empty()) return false;
    int fd = open(video_dev.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    uvc_xu_control_query q{};
    q.unit = XU_UNIT;
    q.selector = selector;
    q.query = is_set ? UVC_SET_CUR : UVC_GET_CUR;
    q.size = static_cast<uint16_t>(buf.size());
    q.data = buf.data();
    int rc = ioctl(fd, UVCIOC_CTRL_QUERY, &q);
    close(fd);
    return rc == 0;
}

bool linux_query_ctrl(int fd, uint32_t id, CtrlRange& out) {
    v4l2_queryctrl qc{};
    qc.id = id;
    if (ioctl(fd, VIDIOC_QUERYCTRL, &qc) != 0) return false;
    if (qc.flags & V4L2_CTRL_FLAG_DISABLED) return false;
    out.supported = true;
    out.min_v = qc.minimum;
    out.max_v = qc.maximum;
    out.step  = qc.step > 0 ? qc.step : 1;
    out.def_v = qc.default_value;
    v4l2_control c{};
    c.id = id;
    if (ioctl(fd, VIDIOC_G_CTRL, &c) == 0) out.cur_v = c.value;
    else out.cur_v = out.def_v;
    return true;
}

bool linux_set_ctrl(const std::string& video_dev, uint32_t id, int val) {
    int fd = open(video_dev.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    v4l2_control c{};
    c.id = id;
    c.value = val;
    int rc = ioctl(fd, VIDIOC_S_CTRL, &c);
    close(fd);
    return rc == 0;
}

bool linux_get_ctrl(const std::string& video_dev, uint32_t id, CtrlRange& out) {
    int fd = open(video_dev.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = linux_query_ctrl(fd, id, out);
    close(fd);
    return ok;
}

UvcState read_uvc_state(const std::string& video_dev) {
    UvcState st;
    if (video_dev.empty()) return st;
    int fd = open(video_dev.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return st;
    st.ok = true;
    linux_query_ctrl(fd, V4L2_CID_PAN_ABSOLUTE, st.pan);
    linux_query_ctrl(fd, V4L2_CID_TILT_ABSOLUTE, st.tilt);
    linux_query_ctrl(fd, V4L2_CID_ZOOM_ABSOLUTE, st.zoom);
    st.has_ptz = st.pan.supported || st.tilt.supported || st.zoom.supported;

    CtrlRange r_wba{}, r_expa{}, r_foca{};
    if (linux_query_ctrl(fd, V4L2_CID_AUTO_WHITE_BALANCE, r_wba)) st.wb_auto = (r_wba.cur_v != 0);
    linux_query_ctrl(fd, V4L2_CID_WHITE_BALANCE_TEMPERATURE, st.wb_temp);
    if (linux_query_ctrl(fd, V4L2_CID_EXPOSURE_AUTO, r_expa)) st.exp_auto = (r_expa.cur_v != V4L2_EXPOSURE_MANUAL);
    linux_query_ctrl(fd, V4L2_CID_BRIGHTNESS, st.brightness);
    linux_query_ctrl(fd, V4L2_CID_BACKLIGHT_COMPENSATION, st.backlight);
    linux_query_ctrl(fd, V4L2_CID_EXPOSURE_ABSOLUTE, st.exposure);
    linux_query_ctrl(fd, V4L2_CID_GAIN, st.gain);
    if (linux_query_ctrl(fd, V4L2_CID_FOCUS_AUTO, r_foca)) st.focus_auto = (r_foca.cur_v != 0);
    linux_query_ctrl(fd, V4L2_CID_FOCUS_ABSOLUTE, st.focus);
    close(fd);
    return st;
}

bool apply_uvc_action(const std::string& video_dev, const std::string& action, const Json& val) {
    auto nudge = [&](uint32_t id, int dir) {
        CtrlRange r;
        if (!linux_get_ctrl(video_dev, id, r) || !r.supported) return false;
        int span = std::max(1, r.max_v - r.min_v);
        int delta = std::max(r.step, (span / 24 / r.step) * r.step);
        if (delta < r.step) delta = r.step;
        return linux_set_ctrl(video_dev, id, clamp_i(r.cur_v + dir * delta, r.min_v, r.max_v));
    };
    auto set_clamped = [&](uint32_t id, int v) {
        CtrlRange r;
        if (linux_get_ctrl(video_dev, id, r) && r.supported) v = clamp_i(v, r.min_v, r.max_v);
        return linux_set_ctrl(video_dev, id, v);
    };
    auto set_exp_auto = [&](bool on) {
        if (!on) return linux_set_ctrl(video_dev, V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL);
        // OBSBOT uses V4L2_EXPOSURE_AUTO (0); Logitech/other UVC cams use APERTURE_PRIORITY (3)
        if (linux_set_ctrl(video_dev, V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_AUTO)) return true;
        return linux_set_ctrl(video_dev, V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_APERTURE_PRIORITY);
    };

    if (action == "pan_left")  return nudge(V4L2_CID_PAN_ABSOLUTE, -1);
    if (action == "pan_right") return nudge(V4L2_CID_PAN_ABSOLUTE, +1);
    if (action == "tilt_up")   return nudge(V4L2_CID_TILT_ABSOLUTE, +1);
    if (action == "tilt_down") return nudge(V4L2_CID_TILT_ABSOLUTE, -1);
    if (action == "ptz_center") {
        CtrlRange r;
        for (uint32_t id : { uint32_t(V4L2_CID_PAN_ABSOLUTE), uint32_t(V4L2_CID_TILT_ABSOLUTE), uint32_t(V4L2_CID_ZOOM_ABSOLUTE) }) {
            if (linux_get_ctrl(video_dev, id, r) && r.supported) linux_set_ctrl(video_dev, id, r.def_v);
        }
        return true;
    }
    if (action == "zoom") return set_clamped(V4L2_CID_ZOOM_ABSOLUTE, val.as_int(0));
    if (action == "wb_auto") return linux_set_ctrl(video_dev, V4L2_CID_AUTO_WHITE_BALANCE, val.as_bool() ? 1 : 0);
    if (action == "wb_rebalance") {
        linux_set_ctrl(video_dev, V4L2_CID_AUTO_WHITE_BALANCE, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        return linux_set_ctrl(video_dev, V4L2_CID_AUTO_WHITE_BALANCE, 1);
    }
    if (action == "wb_temp") {
        linux_set_ctrl(video_dev, V4L2_CID_AUTO_WHITE_BALANCE, 0);
        return set_clamped(V4L2_CID_WHITE_BALANCE_TEMPERATURE, val.as_int(4800));
    }
    if (action == "exp_auto") return set_exp_auto(val.as_bool());
    if (action == "exp_rebalance") {
        set_exp_auto(false);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        return set_exp_auto(true);
    }
    if (action == "brightness") return set_clamped(V4L2_CID_BRIGHTNESS, val.as_int(50));
    if (action == "backlight")  return set_clamped(V4L2_CID_BACKLIGHT_COMPENSATION, val.as_int(9));
    if (action == "bright_reset") {
        CtrlRange rb, rbl;
        if (linux_get_ctrl(video_dev, V4L2_CID_BRIGHTNESS, rb)) linux_set_ctrl(video_dev, V4L2_CID_BRIGHTNESS, rb.def_v);
        if (linux_get_ctrl(video_dev, V4L2_CID_BACKLIGHT_COMPENSATION, rbl)) linux_set_ctrl(video_dev, V4L2_CID_BACKLIGHT_COMPENSATION, rbl.def_v);
        return true;
    }
    if (action == "exposure") {
        set_exp_auto(false);
        return set_clamped(V4L2_CID_EXPOSURE_ABSOLUTE, val.as_int(330));
    }
    if (action == "gain") {
        set_exp_auto(false);
        return set_clamped(V4L2_CID_GAIN, val.as_int(6));
    }
    if (action == "exp_reset") {
        for (uint32_t id : { uint32_t(V4L2_CID_BRIGHTNESS), uint32_t(V4L2_CID_BACKLIGHT_COMPENSATION),
                             uint32_t(V4L2_CID_EXPOSURE_ABSOLUTE), uint32_t(V4L2_CID_GAIN) }) {
            CtrlRange r;
            if (linux_get_ctrl(video_dev, id, r) && r.supported) linux_set_ctrl(video_dev, id, r.def_v);
        }
        return true;
    }
    if (action == "focus_auto") return linux_set_ctrl(video_dev, V4L2_CID_FOCUS_AUTO, val.as_bool() ? 1 : 0);
    if (action == "focus_refocus") {
        linux_set_ctrl(video_dev, V4L2_CID_FOCUS_AUTO, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        return linux_set_ctrl(video_dev, V4L2_CID_FOCUS_AUTO, 1);
    }
    if (action == "focus_abs") {
        linux_set_ctrl(video_dev, V4L2_CID_FOCUS_AUTO, 0);
        return set_clamped(V4L2_CID_FOCUS_ABSOLUTE, val.as_int(50));
    }
    return false;
}

// =========================================================================
// WINDOWS BACKEND: Direct COM IKsControl + IAMCameraControl + IAMVideoProcAmp
// (100% pure Win32 inbox DLLs — zero external DirectShow SDK headers needed!)
// =========================================================================
#elif defined(_WIN32)

struct KSP_NODE_WIN {
    GUID  Set;
    ULONG Id;
    ULONG Flags;
    ULONG NodeId;
    ULONG Reserved;
};

static const GUID kCLSID_SystemDeviceEnum = { 0x62be5d10, 0x60eb, 0x11d0, {0xbd,0x3b,0x00,0xa0,0xc9,0x11,0xce,0x86} };
static const GUID kIID_ICreateDevEnum     = { 0x29840822, 0x5b84, 0x11d0, {0xbd,0x3b,0x00,0xa0,0xc9,0x11,0xce,0x86} };
static const GUID kCLSID_VideoInputCat    = { 0x860bb310, 0x5d01, 0x11d0, {0xbd,0x3b,0x00,0xa0,0xc9,0x11,0xce,0x86} };
static const GUID kIID_IPropertyBag       = { 0x55272a00, 0x42cb, 0x11ce, {0x81,0x35,0x00,0xaa,0x00,0x4b,0xb8,0x51} };
static const GUID kIID_IBaseFilter        = { 0x56a86895, 0x0ad4, 0x11ce, {0xb0,0x3a,0x00,0x20,0xaf,0x0b,0xa7,0x70} };
static const GUID kIID_IKsControl         = { 0x28f54685, 0x06fd, 0x11d2, {0xb2,0x7a,0x00,0xa0,0xc9,0x22,0x31,0x96} };
static const GUID kIID_IAMCameraControl   = { 0xc6e13370, 0x30ac, 0x11d0, {0xa1,0x8c,0x00,0xa0,0xc9,0x11,0x89,0x56} };
static const GUID kIID_IAMVideoProcAmp    = { 0xc6e13360, 0x30ac, 0x11d0, {0xa1,0x8c,0x00,0xa0,0xc9,0x11,0x89,0x56} };
static const GUID kGUID_OBSBOT_XU         = { 0x9a1e7291, 0x6843, 0x4683, {0x6d,0x92,0x39,0xbc,0x79,0x06,0xee,0x49} };

std::mutex g_win_cache_mu;
std::map<std::string, ULONG> g_win_xu_node_cache;

// Minimal COM vtable dispatch helpers (avoids strmif.h/ksproxy.h MinGW drift)
template<typename Fn>
Fn com_vtbl(void* obj, size_t slot) {
    void** vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<Fn>(vt[slot]);
}

void com_release(void*& p) {
    if (p) {
        using RelFn = ULONG (STDMETHODCALLTYPE*)(void*);
        com_vtbl<RelFn>(p, 2)(p);
        p = nullptr;
    }
}

HRESULT com_qi(void* obj, const GUID& iid, void** out) {
    using QIFn = HRESULT (STDMETHODCALLTYPE*)(void*, const GUID*, void**);
    return com_vtbl<QIFn>(obj, 0)(obj, &iid, out);
}

struct ComInitGuard {
    bool need_uninit = false;
    ComInitGuard() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        need_uninit = (hr == S_OK || hr == S_FALSE);
    }
    ~ComInitGuard() {
        if (need_uninit) CoUninitialize();
    }
};

// Calls fn(IBaseFilter*) for each matching capture filter; stops early if fn returns true.
template<typename Fn>
bool with_win_capture_filter(const std::string& video_dev, Fn&& fn) {
    ComInitGuard com;
    void* pDevEnum = nullptr;
    HRESULT hr = CoCreateInstance(kCLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER, kIID_ICreateDevEnum, &pDevEnum);
    if (FAILED(hr) || !pDevEnum) return false;

    void* pEnum = nullptr;
    using CreateEnumFn = HRESULT (STDMETHODCALLTYPE*)(void*, const GUID*, void**, DWORD);
    hr = com_vtbl<CreateEnumFn>(pDevEnum, 3)(pDevEnum, &kCLSID_VideoInputCat, &pEnum, 0);
    if (hr != S_OK || !pEnum) {
        com_release(pDevEnum);
        return false;
    }

    std::string target = to_lower(video_dev);
    bool handled = false;
    using NextFn = HRESULT (STDMETHODCALLTYPE*)(void*, ULONG, void**, ULONG*);
    using BindStorageFn = HRESULT (STDMETHODCALLTYPE*)(void*, void*, void*, const GUID*, void**);
    using BindObjFn     = HRESULT (STDMETHODCALLTYPE*)(void*, void*, void*, const GUID*, void**);
    using BagReadFn     = HRESULT (STDMETHODCALLTYPE*)(void*, LPCOLESTR, VARIANT*, void*);

    for (;;) {
        void* pMon = nullptr;
        ULONG fetched = 0;
        if (com_vtbl<NextFn>(pEnum, 3)(pEnum, 1, &pMon, &fetched) != S_OK || fetched == 0) break;

        std::string fname;
        void* pBag = nullptr;
        if (com_vtbl<BindStorageFn>(pMon, 9)(pMon, nullptr, nullptr, &kIID_IPropertyBag, &pBag) == S_OK && pBag) {
            VARIANT var;
            VariantInit(&var);
            if (com_vtbl<BagReadFn>(pBag, 3)(pBag, L"FriendlyName", &var, nullptr) == S_OK) {
                if (var.vt == VT_BSTR && var.bstrVal) {
                    int n = WideCharToMultiByte(CP_UTF8, 0, var.bstrVal, -1, nullptr, 0, nullptr, nullptr);
                    if (n > 1) {
                        fname.resize(n - 1);
                        WideCharToMultiByte(CP_UTF8, 0, var.bstrVal, -1, fname.data(), n, nullptr, nullptr);
                    }
                }
                VariantClear(&var);
            }
            com_release(pBag);
        }

        std::string fl = to_lower(fname);
        bool match = (!target.empty() && (fl == target || fl.find(target) != std::string::npos));
        if (match) {
            void* pFlt = nullptr;
            if (SUCCEEDED(com_vtbl<BindObjFn>(pMon, 8)(pMon, nullptr, nullptr, &kIID_IBaseFilter, &pFlt)) && pFlt) {
                bool done = fn(pFlt);
                com_release(pFlt);
                if (done) {
                    com_release(pMon);
                    handled = true;
                    break;
                }
            }
        }
        com_release(pMon);
    }

    com_release(pEnum);
    com_release(pDevEnum);
    return handled;
}

bool xu_transfer(const std::string& video_dev, uint8_t selector, std::vector<uint8_t>& buf, bool is_set) {
    std::string key = to_lower(video_dev);
    std::vector<ULONG> nodes;
    {
        std::lock_guard<std::mutex> lk(g_win_cache_mu);
        auto it = g_win_xu_node_cache.find(key);
        if (it != g_win_xu_node_cache.end()) nodes.push_back(it->second);
    }
    for (ULONG n = 0; n < 16; ++n) {
        if (std::find(nodes.begin(), nodes.end(), n) == nodes.end()) nodes.push_back(n);
    }

    const ULONG flags = (is_set ? 0x00000002UL : 0x00000001UL) | 0x10000000UL;
    return with_win_capture_filter(video_dev, [&](void* pFlt) -> bool {
        void* pKs = nullptr;
        if (FAILED(com_qi(pFlt, kIID_IKsControl, &pKs)) || !pKs) return false;
        using KsPropFn = HRESULT (STDMETHODCALLTYPE*)(void*, void*, ULONG, void*, ULONG, ULONG*);
        bool ok = false;
        for (ULONG node_id : nodes) {
            KSP_NODE_WIN ksp{ kGUID_OBSBOT_XU, selector, flags, node_id, 0 };
            ULONG ret_bytes = 0;
            HRESULT hr = com_vtbl<KsPropFn>(pKs, 3)(pKs, &ksp, sizeof(ksp), buf.data(), static_cast<ULONG>(buf.size()), &ret_bytes);
            if (SUCCEEDED(hr)) {
                std::lock_guard<std::mutex> lk(g_win_cache_mu);
                g_win_xu_node_cache[key] = node_id;
                ok = true;
                break;
            }
        }
        com_release(pKs);
        return ok;
    });
}

// IAMCameraControl / IAMVideoProcAmp share the exact same 3 vtable methods (GetRange=3, Set=4, Get=5)!
using DsGetRangeFn = HRESULT (STDMETHODCALLTYPE*)(void*, long, long*, long*, long*, long*, long*);
using DsSetFn      = HRESULT (STDMETHODCALLTYPE*)(void*, long, long, long);
using DsGetFn      = HRESULT (STDMETHODCALLTYPE*)(void*, long, long*, long*);

bool ds_read_prop(void* iface, long prop, CtrlRange& out) {
    if (!iface) return false;
    long mn = 0, mx = 0, step = 1, def = 0, caps = 0;
    if (FAILED(com_vtbl<DsGetRangeFn>(iface, 3)(iface, prop, &mn, &mx, &step, &def, &caps))) return false;
    out.supported = true;
    out.min_v = static_cast<int>(mn);
    out.max_v = static_cast<int>(mx);
    out.step  = step > 0 ? static_cast<int>(step) : 1;
    out.def_v = static_cast<int>(def);
    long cur = def, fl = 0;
    if (SUCCEEDED(com_vtbl<DsGetFn>(iface, 5)(iface, prop, &cur, &fl))) {
        out.cur_v = static_cast<int>(cur);
        out.is_auto = ((fl & 1) != 0);
    } else {
        out.cur_v = out.def_v;
    }
    return true;
}

UvcState read_uvc_state(const std::string& video_dev) {
    UvcState st;
    with_win_capture_filter(video_dev, [&](void* pFlt) -> bool {
        void* pCam = nullptr;
        void* pAmp = nullptr;
        com_qi(pFlt, kIID_IAMCameraControl, &pCam);
        com_qi(pFlt, kIID_IAMVideoProcAmp, &pAmp);
        if (pCam) {
            st.ok = true;
            ds_read_prop(pCam, 0, st.pan);      // CameraControl_Pan
            ds_read_prop(pCam, 1, st.tilt);     // CameraControl_Tilt
            ds_read_prop(pCam, 3, st.zoom);     // CameraControl_Zoom
            if (ds_read_prop(pCam, 4, st.exposure)) st.exp_auto = st.exposure.is_auto;
            if (ds_read_prop(pCam, 6, st.focus))    st.focus_auto = st.focus.is_auto;
            st.has_ptz = st.pan.supported || st.tilt.supported || st.zoom.supported;
        }
        if (pAmp) {
            st.ok = true;
            ds_read_prop(pAmp, 0, st.brightness); // VideoProcAmp_Brightness
            if (ds_read_prop(pAmp, 4, st.wb_temp)) st.wb_auto = st.wb_temp.is_auto;
            ds_read_prop(pAmp, 8, st.backlight);  // VideoProcAmp_BacklightCompensation
            ds_read_prop(pAmp, 9, st.gain);       // VideoProcAmp_Gain
        }
        com_release(pCam);
        com_release(pAmp);
        return true;
    });
    return st;
}

bool apply_uvc_action(const std::string& video_dev, const std::string& action, const Json& val) {
    bool ok = false;
    with_win_capture_filter(video_dev, [&](void* pFlt) -> bool {
        void* pCam = nullptr;
        void* pAmp = nullptr;
        com_qi(pFlt, kIID_IAMCameraControl, &pCam);
        com_qi(pFlt, kIID_IAMVideoProcAmp, &pAmp);

        auto nudge = [&](void* iface, long prop, int dir) -> bool {
            CtrlRange r;
            if (!ds_read_prop(iface, prop, r)) return false;
            int span = std::max(1, r.max_v - r.min_v);
            int delta = std::max(r.step, (span / 24 / r.step) * r.step);
            if (delta < r.step) delta = r.step;
            return SUCCEEDED(com_vtbl<DsSetFn>(iface, 4)(iface, prop, clamp_i(r.cur_v + dir * delta, r.min_v, r.max_v), 2));
        };
        auto set_prop = [&](void* iface, long prop, int v, long flags) -> bool {
            if (!iface) return false;
            CtrlRange r;
            if (ds_read_prop(iface, prop, r)) v = clamp_i(v, r.min_v, r.max_v);
            return SUCCEEDED(com_vtbl<DsSetFn>(iface, 4)(iface, prop, v, flags));
        };

        if (action == "pan_left")        ok = nudge(pCam, 0, -1);
        else if (action == "pan_right")  ok = nudge(pCam, 0, +1);
        else if (action == "tilt_up")    ok = nudge(pCam, 1, +1);
        else if (action == "tilt_down")  ok = nudge(pCam, 1, -1);
        else if (action == "ptz_center") {
            CtrlRange r;
            for (long p : {0L, 1L, 3L}) {
                if (ds_read_prop(pCam, p, r)) com_vtbl<DsSetFn>(pCam, 4)(pCam, p, r.def_v, 2);
            }
            ok = true;
        }
        else if (action == "zoom")          ok = set_prop(pCam, 3, val.as_int(0), 2);
        else if (action == "focus_auto") {
            CtrlRange r; ds_read_prop(pCam, 6, r);
            ok = set_prop(pCam, 6, r.cur_v, val.as_bool() ? 1 : 2);
        }
        else if (action == "focus_refocus") {
            CtrlRange r; ds_read_prop(pCam, 6, r);
            set_prop(pCam, 6, r.cur_v, 2);
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            ok = set_prop(pCam, 6, r.cur_v, 1);
        }
        else if (action == "focus_abs")     ok = set_prop(pCam, 6, val.as_int(50), 2);
        else if (action == "exp_auto") {
            CtrlRange r; ds_read_prop(pCam, 4, r);
            ok = set_prop(pCam, 4, r.cur_v, val.as_bool() ? 1 : 2);
        }
        else if (action == "exp_rebalance") {
            CtrlRange r; ds_read_prop(pCam, 4, r);
            set_prop(pCam, 4, r.cur_v, 2);
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            ok = set_prop(pCam, 4, r.cur_v, 1);
        }
        else if (action == "exposure")      ok = set_prop(pCam, 4, val.as_int(-5), 2);
        else if (action == "wb_auto") {
            CtrlRange r; ds_read_prop(pAmp, 4, r);
            ok = set_prop(pAmp, 4, r.cur_v, val.as_bool() ? 1 : 2);
        }
        else if (action == "wb_rebalance") {
            CtrlRange r; ds_read_prop(pAmp, 4, r);
            set_prop(pAmp, 4, r.cur_v, 2);
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            ok = set_prop(pAmp, 4, r.cur_v, 1);
        }
        else if (action == "wb_temp")       ok = set_prop(pAmp, 4, val.as_int(4800), 2);
        else if (action == "brightness")    ok = set_prop(pAmp, 0, val.as_int(50), 2);
        else if (action == "backlight")     ok = set_prop(pAmp, 8, val.as_int(0), 2);
        else if (action == "gain")          ok = set_prop(pAmp, 9, val.as_int(0), 2);
        else if (action == "bright_reset") {
            CtrlRange r;
            if (ds_read_prop(pAmp, 0, r)) set_prop(pAmp, 0, r.def_v, 2);
            if (ds_read_prop(pAmp, 8, r)) set_prop(pAmp, 8, r.def_v, 2);
            ok = true;
        }
        else if (action == "exp_reset") {
            CtrlRange r;
            if (ds_read_prop(pAmp, 0, r)) set_prop(pAmp, 0, r.def_v, 2);
            if (ds_read_prop(pAmp, 8, r)) set_prop(pAmp, 8, r.def_v, 2);
            if (ds_read_prop(pAmp, 9, r)) set_prop(pAmp, 9, r.def_v, 2);
            if (ds_read_prop(pCam, 4, r)) set_prop(pCam, 4, r.def_v, 1);
            ok = true;
        }

        com_release(pCam);
        com_release(pAmp);
        return true;
    });
    return ok;
}

#else
bool xu_transfer(const std::string&, uint8_t, std::vector<uint8_t>&, bool) { return false; }
UvcState read_uvc_state(const std::string&) { return {}; }
bool apply_uvc_action(const std::string&, const std::string&, const Json&) { return false; }
#endif

// =========================================================================
// VISCA-over-IP Network PTZ (UDP :52381 / TCP :5678) — works on all OSes!
// =========================================================================
bool send_visca(const ViscaCfg& cfg, const std::vector<uint8_t>& payload) {
    if (!cfg.enabled || cfg.host.empty()) return false;
    int port = cfg.port > 0 ? cfg.port : (cfg.proto == "tcp" ? 5678 : 52381);
    if (cfg.proto == "tcp") {
        sock_t s = plat::tcp_connect(cfg.host, port, 1500);
        if (s == INVALID_SOCK) return false;
        bool ok = plat::send_all(s, payload.data(), payload.size());
        plat::close_sock(s);
        return ok;
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    std::string pstr = std::to_string(port);
    if (getaddrinfo(cfg.host.c_str(), pstr.c_str(), &hints, &res) != 0 || !res) return false;
    sock_t s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == INVALID_SOCK) { freeaddrinfo(res); return false; }
    uint32_t seq = ++g_visca_seq;
    std::vector<uint8_t> pkt(8 + payload.size());
    pkt[0] = 0x01; pkt[1] = 0x00;
    pkt[2] = static_cast<uint8_t>((payload.size() >> 8) & 0xFF);
    pkt[3] = static_cast<uint8_t>(payload.size() & 0xFF);
    pkt[4] = static_cast<uint8_t>((seq >> 24) & 0xFF);
    pkt[5] = static_cast<uint8_t>((seq >> 16) & 0xFF);
    pkt[6] = static_cast<uint8_t>((seq >> 8) & 0xFF);
    pkt[7] = static_cast<uint8_t>(seq & 0xFF);
    std::memcpy(pkt.data() + 8, payload.data(), payload.size());
    int n = static_cast<int>(sendto(s, reinterpret_cast<const char*>(pkt.data()),
                                    static_cast<int>(pkt.size()), 0, res->ai_addr,
                                    static_cast<int>(res->ai_addrlen)));
    plat::close_sock(s);
    freeaddrinfo(res);
    return n == static_cast<int>(pkt.size());
}

bool apply_visca_action(const ViscaCfg& cfg, const std::string& action, const Json& val) {
    const std::vector<uint8_t> stop_pt{ 0x81, 0x01, 0x06, 0x01, 0x06, 0x06, 0x03, 0x03, 0xFF };
    const std::vector<uint8_t> stop_zm{ 0x81, 0x01, 0x04, 0x07, 0x00, 0xFF };
    auto nudge = [&](const std::vector<uint8_t>& go, const std::vector<uint8_t>& stop) {
        if (!send_visca(cfg, go)) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(180));
        return send_visca(cfg, stop);
    };
    if (action == "pan_left")   return nudge({0x81,0x01,0x06,0x01,0x06,0x06,0x01,0x03,0xFF}, stop_pt);
    if (action == "pan_right")  return nudge({0x81,0x01,0x06,0x01,0x06,0x06,0x02,0x03,0xFF}, stop_pt);
    if (action == "tilt_up")    return nudge({0x81,0x01,0x06,0x01,0x06,0x06,0x03,0x01,0xFF}, stop_pt);
    if (action == "tilt_down")  return nudge({0x81,0x01,0x06,0x01,0x06,0x06,0x03,0x02,0xFF}, stop_pt);
    if (action == "ptz_center") {
        send_visca(cfg, {0x81,0x01,0x06,0x04,0xFF});
        return send_visca(cfg, {0x81,0x01,0x04,0x47,0x00,0x00,0x00,0x00,0xFF});
    }
    if (action == "zoom") {
        int z = clamp_i(val.as_int(0), 0, 12);
        uint16_t zv = static_cast<uint16_t>((z * 0x4000) / 12);
        return send_visca(cfg, {0x81,0x01,0x04,0x47,
                                static_cast<uint8_t>((zv>>12)&0xF), static_cast<uint8_t>((zv>>8)&0xF),
                                static_cast<uint8_t>((zv>>4)&0xF), static_cast<uint8_t>(zv&0xF), 0xFF});
    }
    if (action == "zoom_in")  return nudge({0x81,0x01,0x04,0x07,0x24,0xFF}, stop_zm);
    if (action == "zoom_out") return nudge({0x81,0x01,0x04,0x07,0x34,0xFF}, stop_zm);
    if (action == "focus_auto")    return send_visca(cfg, {0x81,0x01,0x04,0x38, static_cast<uint8_t>(val.as_bool() ? 0x02 : 0x03), 0xFF});
    if (action == "focus_refocus") return send_visca(cfg, {0x81,0x01,0x04,0x18,0x01,0xFF});
    if (action == "wb_auto")       return send_visca(cfg, {0x81,0x01,0x04,0x35, static_cast<uint8_t>(val.as_bool() ? 0x00 : 0x05), 0xFF});
    if (action == "wb_rebalance")  return send_visca(cfg, {0x81,0x01,0x04,0x10,0x05,0xFF});
    if (action == "preset_recall") return send_visca(cfg, {0x81,0x01,0x04,0x3F,0x02, static_cast<uint8_t>(clamp_i(val.as_int(0),0,15)), 0xFF});
    if (action == "preset_set")    return send_visca(cfg, {0x81,0x01,0x04,0x3F,0x01, static_cast<uint8_t>(clamp_i(val.as_int(0),0,15)), 0xFF});
    if (action == "wake")          return send_visca(cfg, {0x81,0x01,0x04,0x00,0x02,0xFF});
    if (action == "sleep")         return send_visca(cfg, {0x81,0x01,0x04,0x00,0x03,0xFF});
    return false;
}

Json get_xu_status(const std::string& video_dev) {
    Json j = Json::object();
    j["xu_ok"] = false;
    j["awake"] = true;
    j["hdr"] = false;
    j["face_ae"] = false;
    j["fov"] = "wide";
    j["sport_speed"] = false;

    std::vector<uint8_t> b(XU_FRAME_LEN, 0);
    if (!xu_transfer(video_dev, XU_SETTINGS_SELECTOR, b, false)) return j;
    j["xu_ok"] = true;
    j["awake"] = (b[0x02] == 0);
    j["hdr"]   = (b[0x06] != 0);
    j["face_ae"] = (b[0x07] == 1);
    const char* fovs[4] = { "wide", "medium", "narrow", "custom" };
    j["fov"] = (b[0x11] < 4) ? fovs[b[0x11]] : "wide";
    j["sport_speed"] = (b[0x24] == 2);
    return j;
}

bool set_xu_sleep(const std::string& video_dev, bool sleep_on) {
    auto frame = build_v3_frame(0xA0C2, 0x02, { static_cast<uint8_t>(sleep_on ? 1 : 0), 0, 0, 0 });
    return xu_transfer(video_dev, XU_VENDOR_SELECTOR, frame, true);
}

bool apply_xu_action(const std::string& video_dev, const std::string& action, const Json& val) {
    if (action == "wake")  return set_xu_sleep(video_dev, false);
    if (action == "sleep") return set_xu_sleep(video_dev, true);
    if (action == "ai_mode") {
        static const std::map<std::string, std::array<uint8_t, 4>> kModes = {
            {"stop",       {0x16,0x02,0x00,0x00}},
            {"group",      {0x16,0x02,0x01,0x00}},
            {"normal",     {0x16,0x02,0x02,0x00}},
            {"upperbody",  {0x16,0x02,0x02,0x01}},
            {"closeup",    {0x16,0x02,0x02,0x02}},
            {"headless",   {0x16,0x02,0x02,0x03}},
            {"lowerbody",  {0x16,0x02,0x02,0x04}},
            {"hand",       {0x16,0x02,0x03,0x00}},
            {"whiteboard", {0x16,0x02,0x04,0x00}},
            {"desk",       {0x16,0x02,0x05,0x00}},
        };
        auto it = kModes.find(val.as_str());
        if (it == kModes.end()) return false;
        std::vector<uint8_t> b(XU_FRAME_LEN, 0);
        std::memcpy(b.data(), it->second.data(), 4);
        bool ok = xu_transfer(video_dev, XU_SETTINGS_SELECTOR, b, true);
        if (ok) std::this_thread::sleep_for(std::chrono::milliseconds(150));
        return ok;
    }
    if (action == "hdr") {
        auto b = settings_buf(0x01, val.as_bool() ? 1 : 0);
        return xu_transfer(video_dev, XU_SETTINGS_SELECTOR, b, true);
    }
    if (action == "face_ae") {
        auto b = settings_buf(0x03, val.as_bool() ? 1 : 0);
        return xu_transfer(video_dev, XU_SETTINGS_SELECTOR, b, true);
    }
    if (action == "fov") {
        std::string f = val.as_str();
        uint8_t fv = (f == "medium") ? 1 : (f == "narrow" ? 2 : 0);
        auto b = settings_buf(0x04, fv);
        return xu_transfer(video_dev, XU_SETTINGS_SELECTOR, b, true);
    }
    if (action == "track_sport") {
        auto frame = build_v3_frame(0x0CC4, 0x04, { static_cast<uint8_t>(val.as_bool() ? 2 : 0) });
        return xu_transfer(video_dev, XU_VENDOR_SELECTOR, frame, true);
    }
    if (action == "face_focus") {
        uint8_t on = val.as_bool() ? 1 : 0;
        auto frame = build_v3_frame(0x3602, 0x02, { on, 0, 0, 0 });
        return xu_transfer(video_dev, XU_VENDOR_SELECTOR, frame, true);
    }
    return false;
}

} // namespace

bool is_obsbot_device(const std::string& video_dev) {
    if (video_dev.empty()) return false;
    if (to_lower(video_dev).find("obsbot") != std::string::npos) return true;
#ifdef __linux__
    int fd = open(video_dev.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    v4l2_capability cap{};
    bool yes = false;
    if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
        std::string card(reinterpret_cast<const char*>(cap.card));
        yes = (to_lower(card).find("obsbot") != std::string::npos);
    }
    close(fd);
    return yes;
#else
    return false;
#endif
}

bool ensure_awake(const std::string& video_dev) {
    if (!is_obsbot_device(video_dev)) return false;
    Json xu = get_xu_status(video_dev);
    if (!xu.get("xu_ok").as_bool() || !xu.get("awake").as_bool()) {
        if (set_xu_sleep(video_dev, false)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            return true;
        }
    }
    return false;
}

bool sleep_if_obsbot(const std::string& video_dev) {
    if (!is_obsbot_device(video_dev)) return false;
    return set_xu_sleep(video_dev, true);
}

Json get_camera_state(const std::string& video_dev, const ViscaCfg& visca) {
    bool obsbot = is_obsbot_device(video_dev);
    UvcState uvc = read_uvc_state(video_dev);
    Json xu = obsbot ? get_xu_status(video_dev) : Json::object();
    if (!obsbot) {
        xu["xu_ok"] = false; xu["awake"] = true; xu["hdr"] = false;
        xu["face_ae"] = false; xu["fov"] = "wide"; xu["sport_speed"] = false;
    }

    auto rng_json = [](const CtrlRange& r, int dmin, int dmax) {
        Json o = Json::object();
        o["supported"] = r.supported;
        o["min"] = r.supported ? r.min_v : dmin;
        o["max"] = r.supported ? r.max_v : dmax;
        o["step"] = r.supported ? r.step : 1;
        return o;
    };

    Json st = Json::object();
    st["ok"]         = true;
    st["video_dev"]  = video_dev;
    st["v4l2_ok"]    = uvc.ok || (visca.enabled && !visca.host.empty());
    st["has_ptz"]    = uvc.has_ptz || (visca.enabled && !visca.host.empty());
    st["is_obsbot"]  = obsbot;
    st["xu"]         = xu;
#ifdef _WIN32
    st["ctrl_tag"]   = obsbot ? (uvc.ok ? "OBSBOT XU + DirectShow" : "OBSBOT XU (Win)")
                              : (visca.enabled && !visca.host.empty() ? "VISCA-over-IP" : "UVC PTZ (Win)");
#elif defined(__linux__)
    st["ctrl_tag"]   = obsbot ? "OBSBOT XU + V4L2"
                              : (visca.enabled && !visca.host.empty() ? "VISCA-over-IP" : "UVC PTZ (V4L2)");
#else
    st["ctrl_tag"]   = (visca.enabled && !visca.host.empty()) ? "VISCA-over-IP" : "Camera";
#endif
    st["wb_auto"]    = uvc.wb_auto;
    st["wb_temp"]    = uvc.wb_temp.supported ? uvc.wb_temp.cur_v : 4800;
    st["exp_auto"]   = uvc.exp_auto;
    st["brightness"] = uvc.brightness.supported ? uvc.brightness.cur_v : 50;
    st["backlight"]  = uvc.backlight.supported ? uvc.backlight.cur_v : 9;
    st["exposure"]   = uvc.exposure.supported ? uvc.exposure.cur_v : 330;
    st["gain"]       = uvc.gain.supported ? uvc.gain.cur_v : 6;
    st["focus_auto"] = uvc.focus_auto;
    st["focus_abs"]  = uvc.focus.supported ? uvc.focus.cur_v : 50;
    st["zoom"]       = uvc.zoom.supported ? uvc.zoom.cur_v : 0;

    Json ranges = Json::object();
    ranges["zoom"]       = rng_json(uvc.zoom, 0, 12);
    ranges["wb_temp"]    = rng_json(uvc.wb_temp, 2000, 10000);
    ranges["brightness"] = rng_json(uvc.brightness, 0, 100);
    ranges["backlight"]  = rng_json(uvc.backlight, 0, 18);
    ranges["exposure"]   = rng_json(uvc.exposure, 1, 2500);
    ranges["gain"]       = rng_json(uvc.gain, 1, 128);
    ranges["focus_abs"]  = rng_json(uvc.focus, 0, 100);
    st["ranges"] = ranges;

    Json vj = Json::object();
    vj["enabled"] = visca.enabled;
    vj["host"]    = visca.host;
    vj["port"]    = visca.port;
    vj["proto"]   = visca.proto;
    st["visca"] = vj;
    return st;
}

Json apply_camera_action(const std::string& video_dev, const ViscaCfg& visca,
                         const std::string& action, const Json& value) {
    bool is_xu = (action == "wake" || action == "sleep" || action == "ai_mode" ||
                  action == "track_sport" || action == "fov" || action == "hdr" ||
                  action == "face_ae" || action == "face_focus");
    bool is_visca_only = (action == "preset_recall" || action == "preset_set" ||
                          action == "zoom_in" || action == "zoom_out");

    bool ok = false;
    if (is_visca_only) {
        ok = apply_visca_action(visca, action, value);
    } else if (visca.enabled && !visca.host.empty() && !is_obsbot_device(video_dev)) {
        ok = apply_visca_action(visca, action, value);
        if (!ok && !is_xu) ok = apply_uvc_action(video_dev, action, value);
    } else if (is_xu) {
        ok = apply_xu_action(video_dev, action, value);
        if (!ok && visca.enabled && !visca.host.empty()) ok = apply_visca_action(visca, action, value);
    } else {
        ok = apply_uvc_action(video_dev, action, value);
        if (!ok && visca.enabled && !visca.host.empty()) ok = apply_visca_action(visca, action, value);
    }

    Json res = get_camera_state(video_dev, visca);
    if (!ok) {
        res["ok"] = false;
        res["error"] = "Camera action '" + action + "' was rejected or unsupported by device";
    }
    return res;
}

} // namespace camctrl
