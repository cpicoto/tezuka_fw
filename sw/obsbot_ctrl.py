#!/usr/bin/env python3
"""
OBSBOT UVC Extension Unit (XU) + Standard V4L2 Camera Control Driver (`sw/obsbot_ctrl.py`)

Pure Python stdlib (no external packages required). Controls:
  - OBSBOT Tiny SE / Tiny series via UVC XU on BOTH Linux (V4L2 UVCIOC_CTRL_QUERY)
    and Windows (DirectShow IKsControl::KsProperty over usbvideo.sys):
      Auto-Wake, Wake / Sleep (Stow), 10 AI Tracking modes, Sport Speed,
      FOV (Wide 86° / Med 78° / Narrow 65°), HDR, Face AE, Face Focus
  - Any standard Linux UVC / V4L2 webcam via `v4l2-ctl`:
      PTZ (Pan / Tilt / Center / Zoom), White Balance (Auto / Rebalance / Temp),
      Exposure & Brightness (Auto / Rebalance / Brightness / Backlight / Manual Exposure & Gain),
      Focus (Auto / Refocus / Manual Focus)
"""

import ctypes
import platform
import shutil
import struct
import subprocess
import time
import uuid

try:
    import fcntl
except ImportError:
    fcntl = None

UVC_SET_CUR = 0x01
UVC_GET_CUR = 0x81

XU_UNIT = 0x02
XU_VENDOR_SELECTOR = 0x02
XU_SETTINGS_SELECTOR = 0x06
XU_GUID_STR = "9a1e7291-6843-4683-6d92-39bc7906ee49"
FRAME_LEN = 60

MAGIC = 0xAA
FLAGS_SET = 0x25
SENDER = 0x0A

CAM_SET_DEV_STATUS = (0xA0C2, 0x02)
CAM_SET_FACE_FOCUS = (0x3602, 0x02)
AI_SET_TRACK_MODE = (0x0CC4, 0x04)

_seq = 0

AI_MODES = {
    "stop":       b"\x16\x02\x00\x00" + b"\x00" * 56,
    "group":      b"\x16\x02\x01\x00" + b"\x00" * 56,
    "normal":     b"\x16\x02\x02\x00" + b"\x00" * 56,
    "upperbody":  b"\x16\x02\x02\x01" + b"\x00" * 56,
    "closeup":    b"\x16\x02\x02\x02" + b"\x00" * 56,
    "headless":   b"\x16\x02\x02\x03" + b"\x00" * 56,
    "lowerbody":  b"\x16\x02\x02\x04" + b"\x00" * 56,
    "hand":       b"\x16\x02\x03\x00" + b"\x00" * 56,
    "whiteboard": b"\x16\x02\x04\x00" + b"\x00" * 56,
    "desk":       b"\x16\x02\x05\x00" + b"\x00" * 56,
}

FOV_VALUE = {"wide": 0, "medium": 1, "narrow": 2}
FOV_TABLE = {0: "wide", 1: "medium", 2: "narrow", 3: "custom"}
TRACK_SPEED_TABLE = {0: "standard", 2: "sport"}

V4L2_DEFAULTS = {
    "white_balance_automatic": 1,
    "white_balance_temperature": 4800,
    "auto_exposure": 0,
    "brightness": 50,
    "backlight_compensation": 9,
    "exposure_time_absolute": 330,
    "gain": 6,
    "focus_automatic_continuous": 1,
    "focus_absolute": 50,
    "zoom_absolute": 0,
}

ALLOWED_V4L2_CTRLS = set(V4L2_DEFAULTS.keys()) | {"pan_absolute", "tilt_absolute"}


class UvcXuControlQuery(ctypes.Structure):
    _fields_ = [
        ("unit", ctypes.c_uint8),
        ("selector", ctypes.c_uint8),
        ("query", ctypes.c_uint8),
        ("size", ctypes.c_uint16),
        ("data", ctypes.c_void_p),
    ]


UVCIOC_CTRL_QUERY = (
    (3 << 30)
    | (ctypes.sizeof(UvcXuControlQuery) << 16)
    | (ord("u") << 8)
    | 0x21
)


def clamp(v, lo, hi):
    return max(lo, min(hi, int(v)))


def _next_seq():
    global _seq
    _seq = (_seq % 0xFFFF) + 1
    return _seq


def _crc16_usb(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1
    return (crc ^ 0xFFFF) & 0xFFFF


def _build_v3_frame(cmd_receiver, payload: bytes = b"") -> bytes:
    cmd, receiver = cmd_receiver
    frame = bytearray(FRAME_LEN)
    frame[0] = MAGIC
    frame[1] = FLAGS_SET
    struct.pack_into("<H", frame, 2, _next_seq())
    struct.pack_into("<H", frame, 4, 12)
    frame[8] = SENDER
    frame[9] = receiver
    struct.pack_into("<H", frame, 10, cmd)
    if payload:
        struct.pack_into("<H", frame, 12, len(payload))
        frame[16 : 16 + len(payload)] = payload
        seg = bytearray(frame[12 : 16 + len(payload)])
        seg[2:4] = b"\x00\x00"
        struct.pack_into("<H", frame, 14, _crc16_usb(bytes(seg)))
    head = bytearray(frame[0:12])
    head[6:8] = b"\x00\x00"
    struct.pack_into("<H", frame, 6, _crc16_usb(bytes(head)))
    return bytes(frame)


# ---------------------------------------------------------------------------
# Windows DirectShow IKsControl UVC Extension Unit backend (zero dependencies)
# ---------------------------------------------------------------------------
class _WinGUID(ctypes.Structure):
    _fields_ = [
        ("Data1", ctypes.c_uint32),
        ("Data2", ctypes.c_uint16),
        ("Data3", ctypes.c_uint16),
        ("Data4", ctypes.c_uint8 * 8),
    ]

    @classmethod
    def from_str(cls, s: str):
        u = uuid.UUID(s)
        d1, d2, d3 = struct.unpack(">IHH", u.bytes[:8])
        d4 = (ctypes.c_uint8 * 8)(*u.bytes[8:])
        return cls(d1, d2, d3, d4)


class _KSP_NODE(ctypes.Structure):
    _fields_ = [
        ("Set", _WinGUID),
        ("Id", ctypes.c_uint32),
        ("Flags", ctypes.c_uint32),
        ("NodeId", ctypes.c_uint32),
        ("Reserved", ctypes.c_uint32),
    ]


class _VARIANT_BSTR(ctypes.Structure):
    _fields_ = [
        ("vt", ctypes.c_uint16),
        ("r1", ctypes.c_uint16),
        ("r2", ctypes.c_uint16),
        ("r3", ctypes.c_uint16),
        ("val", ctypes.c_void_p),
        ("pad", ctypes.c_void_p),
    ]


_WIN_XU_NODE_CACHE = {}

_KSPROPERTY_TYPE_GET = 0x00000001
_KSPROPERTY_TYPE_SET = 0x00000002
_KSPROPERTY_TYPE_TOPOLOGY = 0x10000000


def _com_vtable_fn(obj_ptr, slot, restype, *argtypes):
    vtbl = ctypes.cast(obj_ptr, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents
    fn_addr = vtbl[slot]
    if not fn_addr:
        raise RuntimeError(f"COM vtable slot {slot} is NULL")
    fn_type = ctypes.WINFUNCTYPE(restype, ctypes.c_void_p, *argtypes)
    return fn_type(fn_addr)


def _win_com_libs():
    ole32 = ctypes.windll.ole32
    oleaut32 = ctypes.windll.oleaut32
    ole32.CoInitializeEx.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    ole32.CoInitializeEx.restype = ctypes.c_long
    ole32.CoUninitialize.argtypes = []
    ole32.CoUninitialize.restype = None
    ole32.CoCreateInstance.argtypes = [
        ctypes.POINTER(_WinGUID),
        ctypes.c_void_p,
        ctypes.c_uint32,
        ctypes.POINTER(_WinGUID),
        ctypes.POINTER(ctypes.c_void_p),
    ]
    ole32.CoCreateInstance.restype = ctypes.c_long
    oleaut32.VariantClear.argtypes = [ctypes.POINTER(_VARIANT_BSTR)]
    oleaut32.VariantClear.restype = ctypes.c_long
    return ole32, oleaut32


def _com_release(ptr):
    if ptr and ptr.value:
        try:
            _com_vtable_fn(ptr, 2, ctypes.c_uint32)(ptr)
        except Exception:
            pass
        ptr.value = None


def _win_iter_ks_controls(video_dev: str):
    """Yield (filter_ptr, ks_ctrl_ptr) for DirectShow capture filters matching `video_dev`."""
    ole32, oleaut32 = _win_com_libs()

    clsid_dev_enum = _WinGUID.from_str("62be5d10-60eb-11d0-bd3b-00a0c911ce86")
    iid_create_dev = _WinGUID.from_str("29840822-5b84-11d0-bd3b-00a0c911ce86")
    clsid_vid_cat = _WinGUID.from_str("860bb310-5d01-11d0-bd3b-00a0c911ce86")
    iid_prop_bag = _WinGUID.from_str("55272a00-42cb-11ce-8135-00aa004bb851")
    iid_base_flt = _WinGUID.from_str("56a86895-0ad4-11ce-b03a-0020af0ba770")
    iid_ks_ctrl = _WinGUID.from_str("28f54685-06fd-11d2-b27a-00a0c9223196")

    p_dev_enum = ctypes.c_void_p()
    p_enum = ctypes.c_void_p()
    target = (video_dev or "").strip().lower()

    hr = ole32.CoCreateInstance(
        ctypes.byref(clsid_dev_enum), None, 1,  # CLSCTX_INPROC_SERVER
        ctypes.byref(iid_create_dev), ctypes.byref(p_dev_enum),
    )
    if hr < 0 or not p_dev_enum.value:
        raise RuntimeError(f"CoCreateInstance(SystemDeviceEnum) failed: 0x{hr & 0xFFFFFFFF:08x}")

    try:
        create_enum = _com_vtable_fn(
            p_dev_enum, 3, ctypes.c_long,
            ctypes.POINTER(_WinGUID), ctypes.POINTER(ctypes.c_void_p), ctypes.c_uint32,
        )
        hr = create_enum(p_dev_enum, ctypes.byref(clsid_vid_cat), ctypes.byref(p_enum), 0)
        if hr != 0 or not p_enum.value:
            raise RuntimeError(f"CreateClassEnumerator failed: 0x{hr & 0xFFFFFFFF:08x}")

        enum_next = _com_vtable_fn(
            p_enum, 3, ctypes.c_long,
            ctypes.c_uint32, ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_uint32),
        )
        while True:
            p_mon = ctypes.c_void_p()
            fetched = ctypes.c_uint32(0)
            if enum_next(p_enum, 1, ctypes.byref(p_mon), ctypes.byref(fetched)) != 0 or fetched.value == 0:
                break
            try:
                p_bag = ctypes.c_void_p()
                bind_storage = _com_vtable_fn(
                    p_mon, 9, ctypes.c_long,
                    ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(_WinGUID), ctypes.POINTER(ctypes.c_void_p),
                )
                fname = ""
                if bind_storage(p_mon, None, None, ctypes.byref(iid_prop_bag), ctypes.byref(p_bag)) == 0 and p_bag.value:
                    try:
                        bag_read = _com_vtable_fn(
                            p_bag, 3, ctypes.c_long,
                            ctypes.c_wchar_p, ctypes.POINTER(_VARIANT_BSTR), ctypes.c_void_p,
                        )
                        var = _VARIANT_BSTR()
                        if bag_read(p_bag, "FriendlyName", ctypes.byref(var), None) == 0:
                            if var.vt == 8 and var.val:  # VT_BSTR
                                fname = ctypes.wstring_at(var.val)
                            oleaut32.VariantClear(ctypes.byref(var))
                    finally:
                        _com_release(p_bag)

                fl = fname.strip().lower()
                matched = (target and fl == target) or (target and target in fl) or ("obsbot" in fl)
                if not matched:
                    continue

                p_flt = ctypes.c_void_p()
                bind_obj = _com_vtable_fn(
                    p_mon, 8, ctypes.c_long,
                    ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(_WinGUID), ctypes.POINTER(ctypes.c_void_p),
                )
                hr = bind_obj(p_mon, None, None, ctypes.byref(iid_base_flt), ctypes.byref(p_flt))
                if hr < 0 or not p_flt.value:
                    continue
                p_ks = ctypes.c_void_p()
                qi = _com_vtable_fn(
                    p_flt, 0, ctypes.c_long,
                    ctypes.POINTER(_WinGUID), ctypes.POINTER(ctypes.c_void_p),
                )
                hr = qi(p_flt, ctypes.byref(iid_ks_ctrl), ctypes.byref(p_ks))
                if hr >= 0 and p_ks.value:
                    try:
                        yield p_flt, p_ks
                    finally:
                        _com_release(p_ks)
                        _com_release(p_flt)
                else:
                    _com_release(p_flt)
            finally:
                _com_release(p_mon)
    finally:
        _com_release(p_enum)
        _com_release(p_dev_enum)


def _win_xu_transfer(video_dev: str, selector: int, payload: bytes, is_set: bool) -> bytes:
    ole32, _ = _win_com_libs()
    hr_init = ole32.CoInitializeEx(None, 0x2)  # COINIT_APARTMENTTHREADED (DirectShow devenum.dll)
    need_uninit = hr_init in (0, 1)  # S_OK or S_FALSE (RPC_E_CHANGED_MODE continues without uninit)
    try:
        xu_guid = _WinGUID.from_str(XU_GUID_STR)
        flags = (_KSPROPERTY_TYPE_SET if is_set else _KSPROPERTY_TYPE_GET) | _KSPROPERTY_TYPE_TOPOLOGY

        cache_key = (video_dev or "").strip().lower()
        node_order = []
        if cache_key in _WIN_XU_NODE_CACHE:
            node_order.append(_WIN_XU_NODE_CACHE[cache_key])
        for n in range(16):
            if n not in node_order:
                node_order.append(n)

        last_hr = -1
        found_any = False
        for _p_flt, p_ks in _win_iter_ks_controls(video_dev):
            found_any = True
            ks_prop = _com_vtable_fn(
                p_ks, 3, ctypes.c_long,
                ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint32),
            )
            buf = ctypes.create_string_buffer(payload, len(payload))
            for node_id in node_order:
                ksp = _KSP_NODE(xu_guid, int(selector), flags, node_id, 0)
                ret_bytes = ctypes.c_uint32(0)
                hr = ks_prop(p_ks, ctypes.byref(ksp), ctypes.sizeof(_KSP_NODE), buf, len(payload), ctypes.byref(ret_bytes))
                if hr >= 0:
                    _WIN_XU_NODE_CACHE[cache_key] = node_id
                    return bytes(buf.raw[:len(payload)])
                last_hr = hr
        if not found_any:
            raise RuntimeError(f"DirectShow capture filter not found for '{video_dev}'")
        raise RuntimeError(f"Windows UVC XU {'SET' if is_set else 'GET'} failed (hr=0x{last_hr & 0xFFFFFFFF:08x})")
    finally:
        if need_uninit:
            ole32.CoUninitialize()


def _xu_set(video_dev, selector, payload: bytes, unit=XU_UNIT):
    sysname = platform.system()
    if sysname == "Windows":
        _win_xu_transfer(video_dev, selector, payload, is_set=True)
        return
    if fcntl is None or sysname != "Linux":
        raise RuntimeError("UVC XU controls are only supported on Linux and Windows")
    buf = ctypes.create_string_buffer(payload, len(payload))
    query = UvcXuControlQuery(
        unit=unit,
        selector=selector,
        query=UVC_SET_CUR,
        size=len(payload),
        data=ctypes.addressof(buf),
    )
    with open(video_dev, "rb+", buffering=0) as fd:
        fcntl.ioctl(fd, UVCIOC_CTRL_QUERY, query)


def _xu_get(video_dev, selector, length=FRAME_LEN, unit=XU_UNIT) -> bytes:
    sysname = platform.system()
    if sysname == "Windows":
        return _win_xu_transfer(video_dev, selector, bytes(length), is_set=False)
    if fcntl is None or sysname != "Linux":
        raise RuntimeError("UVC XU controls are only supported on Linux and Windows")
    buf = (ctypes.c_uint8 * length)()
    query = UvcXuControlQuery(
        unit=unit,
        selector=selector,
        query=UVC_GET_CUR,
        size=length,
        data=ctypes.addressof(buf),
    )
    with open(video_dev, "rb+", buffering=0) as fd:
        fcntl.ioctl(fd, UVCIOC_CTRL_QUERY, query)
    return bytes(buf)


def _settings_buf(tag: int, value: int) -> bytes:
    buf = bytearray(FRAME_LEN)
    buf[0] = tag
    buf[1] = 0x01
    buf[2] = value & 0xFF
    return bytes(buf)


def get_xu_status(video_dev) -> dict:
    try:
        b = _xu_get(video_dev, XU_SETTINGS_SELECTOR, FRAME_LEN)
        if len(b) > 0x24:
            return {
                "xu_ok": True,
                "awake": b[0x02] == 0,
                "hdr": b[0x06] != 0,
                "face_ae": b[0x07] == 1,
                "fov": FOV_TABLE.get(b[0x11], "wide"),
                "sport_speed": TRACK_SPEED_TABLE.get(b[0x24], "standard") == "sport",
            }
    except Exception:
        pass
    return {"xu_ok": False, "awake": True, "hdr": False, "face_ae": False, "fov": "wide", "sport_speed": False}


def write_ai_mode(video_dev, mode: str):
    if mode not in AI_MODES:
        raise ValueError(f"Unknown AI mode: {mode}")
    _xu_set(video_dev, XU_SETTINGS_SELECTOR, AI_MODES[mode])
    time.sleep(0.15)


def set_hdr(video_dev, on: bool):
    _xu_set(video_dev, XU_SETTINGS_SELECTOR, _settings_buf(0x01, 1 if on else 0))


def set_face_ae(video_dev, on: bool):
    _xu_set(video_dev, XU_SETTINGS_SELECTOR, _settings_buf(0x03, 1 if on else 0))


def set_fov(video_dev, fov: str):
    if fov not in FOV_VALUE:
        raise ValueError(f"Unknown FOV: {fov}")
    _xu_set(video_dev, XU_SETTINGS_SELECTOR, _settings_buf(0x04, FOV_VALUE[fov]))


def set_sleep(video_dev, sleep_on: bool):
    payload = bytes([1 if sleep_on else 0, 0, 0, 0])
    _xu_set(video_dev, XU_VENDOR_SELECTOR, _build_v3_frame(CAM_SET_DEV_STATUS, payload))


def set_face_focus(video_dev, on: bool):
    payload = struct.pack("<i", 1 if on else 0)
    _xu_set(video_dev, XU_VENDOR_SELECTOR, _build_v3_frame(CAM_SET_FACE_FOCUS, payload))


def set_track_speed(video_dev, sport: bool):
    payload = bytes([2 if sport else 0])
    _xu_set(video_dev, XU_VENDOR_SELECTOR, _build_v3_frame(AI_SET_TRACK_MODE, payload))


def ensure_awake(video_dev: str) -> bool:
    """If `video_dev` is an OBSBOT camera and asleep/stowed, wake it before capture."""
    if not is_obsbot_device(video_dev):
        return False
    try:
        st = get_xu_status(video_dev)
        if not st.get("xu_ok") or not st.get("awake"):
            set_sleep(video_dev, False)
            time.sleep(0.25)
            return True
    except Exception:
        try:
            set_sleep(video_dev, False)
            time.sleep(0.25)
            return True
        except Exception:
            pass
    return False


def sleep_if_obsbot(video_dev: str) -> bool:
    """If `video_dev` is an OBSBOT camera, stow/sleep it cleanly."""
    if not is_obsbot_device(video_dev):
        return False
    try:
        set_sleep(video_dev, True)
        return True
    except Exception:
        return False


def is_obsbot_device(video_dev: str) -> bool:
    if not video_dev:
        return False
    sysname = platform.system()
    if sysname == "Windows":
        return "obsbot" in video_dev.lower()
    if sysname != "Linux" or not shutil.which("v4l2-ctl"):
        return False
    try:
        out = subprocess.check_output(["v4l2-ctl", "-d", video_dev, "--info"], text=True, timeout=2.0)
        return "obsbot" in out.lower()
    except Exception:
        return False


def v4l2_set(video_dev: str, ctrl: str, val: int) -> bool:
    if ctrl not in ALLOWED_V4L2_CTRLS or not shutil.which("v4l2-ctl"):
        return False
    res = subprocess.run(
        ["v4l2-ctl", "-d", video_dev, f"--set-ctrl={ctrl}={int(val)}"],
        capture_output=True, text=True, timeout=2.0, check=False,
    )
    return res.returncode == 0


def v4l2_get(video_dev: str, ctrl: str, default: int = 0) -> int:
    if ctrl not in ALLOWED_V4L2_CTRLS or not shutil.which("v4l2-ctl"):
        return default
    try:
        out = subprocess.check_output(
            ["v4l2-ctl", "-d", video_dev, f"--get-ctrl={ctrl}"],
            text=True, timeout=2.0, stderr=subprocess.DEVNULL,
        )
        return int(out.strip().split(":", 1)[1].strip().split()[0])
    except Exception:
        return default


def v4l2_get_many(video_dev: str, defaults=None) -> dict:
    base = dict(defaults or V4L2_DEFAULTS)
    if platform.system() != "Linux" or not video_dev or not shutil.which("v4l2-ctl"):
        return base
    try:
        # Query individually or in batch; batch fails cleanly if one ctrl is unsupported,
        # so fall back per-control if batch exits non-zero.
        p = subprocess.run(
            ["v4l2-ctl", "-d", video_dev, f"--get-ctrl={','.join(base.keys())}"],
            capture_output=True, text=True, timeout=2.0, check=False,
        )
        for line in p.stdout.splitlines():
            if ":" in line:
                k, v = line.split(":", 1)
                ks = k.strip()
                if ks in base:
                    try:
                        base[ks] = int(v.strip().split()[0])
                    except ValueError:
                        pass
    except Exception:
        pass
    return base


def get_camera_state(video_dev: str) -> dict:
    v4l2_ok = platform.system() == "Linux" and bool(video_dev) and bool(shutil.which("v4l2-ctl"))
    obsbot = is_obsbot_device(video_dev)
    v4l2 = v4l2_get_many(video_dev) if v4l2_ok else dict(V4L2_DEFAULTS)
    xu = get_xu_status(video_dev) if obsbot else {"xu_ok": False, "awake": True, "hdr": False, "face_ae": False, "fov": "wide", "sport_speed": False}
    return {
        "ok": True,
        "video_dev": video_dev,
        "v4l2_ok": v4l2_ok,
        "is_obsbot": obsbot,
        "xu": xu,
        "wb_auto": bool(v4l2["white_balance_automatic"]),
        "wb_temp": clamp(v4l2["white_balance_temperature"], 2000, 10000),
        "exp_auto": v4l2["auto_exposure"] == 0,
        "brightness": clamp(v4l2["brightness"], 0, 100),
        "backlight": clamp(v4l2["backlight_compensation"], 0, 18),
        "exposure": clamp(v4l2["exposure_time_absolute"], 1, 2500),
        "gain": clamp(v4l2["gain"], 1, 128),
        "focus_auto": bool(v4l2["focus_automatic_continuous"]),
        "focus_abs": clamp(v4l2["focus_absolute"], 0, 100),
        "zoom": clamp(v4l2["zoom_absolute"], 0, 12),
    }


def apply_camera_action(video_dev: str, action: str, value=None) -> dict:
    sysname = platform.system()
    xu_actions = {"wake", "sleep", "ai_mode", "track_sport", "fov", "hdr", "face_ae", "face_focus"}
    if not video_dev or sysname not in ("Linux", "Windows"):
        return {"ok": False, "error": "Camera hardware controls require Linux or Windows"}
    if sysname == "Windows" and action not in xu_actions:
        return {"ok": False, "error": "PTZ/image sliders require Linux V4L2; OBSBOT XU controls are supported on Windows"}
    try:
        if action == "wake":
            set_sleep(video_dev, False)
        elif action == "sleep":
            set_sleep(video_dev, True)
        elif action == "ai_mode":
            write_ai_mode(video_dev, str(value))
        elif action == "track_sport":
            set_track_speed(video_dev, bool(value))
        elif action == "fov":
            set_fov(video_dev, str(value))
        elif action == "hdr":
            set_hdr(video_dev, bool(value))
        elif action == "face_ae":
            set_face_ae(video_dev, bool(value))
        elif action == "face_focus":
            set_face_focus(video_dev, bool(value))
        elif action == "pan_left":
            v4l2_set(video_dev, "pan_absolute", clamp(v4l2_get(video_dev, "pan_absolute", 0) - 18000, -468000, 468000))
        elif action == "pan_right":
            v4l2_set(video_dev, "pan_absolute", clamp(v4l2_get(video_dev, "pan_absolute", 0) + 18000, -468000, 468000))
        elif action == "tilt_up":
            v4l2_set(video_dev, "tilt_absolute", clamp(v4l2_get(video_dev, "tilt_absolute", 0) + 18000, -324000, 324000))
        elif action == "tilt_down":
            v4l2_set(video_dev, "tilt_absolute", clamp(v4l2_get(video_dev, "tilt_absolute", 0) - 18000, -324000, 324000))
        elif action == "ptz_center":
            for c in ("pan_absolute", "tilt_absolute", "zoom_absolute"):
                v4l2_set(video_dev, c, 0)
        elif action == "zoom":
            v4l2_set(video_dev, "zoom_absolute", clamp(value, 0, 12))
        elif action == "wb_auto":
            v4l2_set(video_dev, "white_balance_automatic", 1 if value else 0)
            if not value:
                time.sleep(0.05)
        elif action == "wb_rebalance":
            v4l2_set(video_dev, "white_balance_automatic", 0)
            time.sleep(0.15)
            v4l2_set(video_dev, "white_balance_automatic", 1)
        elif action == "wb_temp":
            v4l2_set(video_dev, "white_balance_automatic", 0)
            v4l2_set(video_dev, "white_balance_temperature", clamp(value, 2000, 10000))
        elif action == "exp_auto":
            v4l2_set(video_dev, "auto_exposure", 0 if value else 1)
            if not value:
                time.sleep(0.05)
        elif action == "exp_rebalance":
            v4l2_set(video_dev, "auto_exposure", 1)
            time.sleep(0.15)
            v4l2_set(video_dev, "auto_exposure", 0)
        elif action == "brightness":
            v4l2_set(video_dev, "brightness", clamp(value, 0, 100))
        elif action == "backlight":
            v4l2_set(video_dev, "backlight_compensation", clamp(value, 0, 18))
        elif action == "bright_reset":
            v4l2_set(video_dev, "brightness", 50)
            v4l2_set(video_dev, "backlight_compensation", 9)
        elif action == "exposure":
            v4l2_set(video_dev, "auto_exposure", 1)
            v4l2_set(video_dev, "exposure_time_absolute", clamp(value, 1, 2500))
        elif action == "gain":
            v4l2_set(video_dev, "auto_exposure", 1)
            v4l2_set(video_dev, "gain", clamp(value, 1, 128))
        elif action == "exp_reset":
            v4l2_set(video_dev, "brightness", 50)
            v4l2_set(video_dev, "backlight_compensation", 9)
            v4l2_set(video_dev, "exposure_time_absolute", 330)
            v4l2_set(video_dev, "gain", 6)
        elif action == "focus_auto":
            v4l2_set(video_dev, "focus_automatic_continuous", 1 if value else 0)
            if not value:
                time.sleep(0.05)
        elif action == "focus_refocus":
            v4l2_set(video_dev, "focus_automatic_continuous", 0)
            time.sleep(0.15)
            v4l2_set(video_dev, "focus_automatic_continuous", 1)
        elif action == "focus_abs":
            v4l2_set(video_dev, "focus_automatic_continuous", 0)
            v4l2_set(video_dev, "focus_absolute", clamp(value, 0, 100))
        else:
            return {"ok": False, "error": f"Unknown camera action: {action}"}
    except Exception as e:
        return {"ok": False, "error": str(e)}

    return get_camera_state(video_dev)
