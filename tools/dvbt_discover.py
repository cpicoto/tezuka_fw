#!/usr/bin/env python3
"""
Reference discovery client for LibreSDR DVB-T boards (see docs/API.md, section 8).

Sends an SSDP M-SEARCH for the device type, collects responses, fetches each
device's /device.json and prints a summary. App developers can port this flow
directly.

Usage:
  python3 tools/dvbt_discover.py                 # multicast search on the LAN
  python3 tools/dvbt_discover.py --unicast 192.168.2.1   # ask one host directly
  python3 tools/dvbt_discover.py --listen 10     # passively watch NOTIFY for 10 s
"""
import argparse
import json
import socket
import struct
import time
import urllib.request

SSDP_ADDR, SSDP_PORT = "239.255.255.250", 1900
DEVICE_TYPE = "urn:schemas-tezuka-dvbt:device:DvbtTransceiver:1"


def parse_headers(data):
    lines = data.decode("utf-8", "replace").split("\r\n")
    h = {}
    for ln in lines[1:]:
        if ":" in ln:
            k, v = ln.split(":", 1)
            h[k.strip().upper()] = v.strip()
    return lines[0], h


def fetch_json(url, timeout=2.0):
    with urllib.request.urlopen(url, timeout=timeout) as r:
        return json.loads(r.read().decode("utf-8"))


def local_ipv4_addrs():
    """Non-loopback IPv4 addresses of this host (best effort, stdlib only)."""
    addrs = set()
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            addrs.add(info[4][0])
    except OSError:
        pass
    try:  # the address of the default route, which getaddrinfo may miss on Linux
        t = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        t.connect((SSDP_ADDR, SSDP_PORT))
        addrs.add(t.getsockname()[0])
        t.close()
    except OSError:
        pass
    return sorted(a for a in addrs if not a.startswith("127."))


def search(timeout=3.0, mx=2, unicast=None, st=DEVICE_TYPE):
    dst = (unicast, SSDP_PORT) if unicast else (SSDP_ADDR, SSDP_PORT)
    host = f"{unicast}:{SSDP_PORT}" if unicast else f"{SSDP_ADDR}:{SSDP_PORT}"
    msg = (f"M-SEARCH * HTTP/1.1\r\nHOST: {host}\r\nMAN: \"ssdp:discover\"\r\n"
           f"MX: {mx}\r\nST: {st}\r\nUSER-AGENT: dvbt-discover/1.0 UPnP/1.1\r\n\r\n").encode()
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 2)
    s.settimeout(0.3)
    s.bind(("", 0))
    # On a host with several adapters (Windows + WSL/VPN/Hyper-V), the OS may send
    # the multicast out of the wrong one, and nothing answers. So send the
    # M-SEARCH once per local IPv4 interface. The same socket collects the replies.
    ifaces = [None] if unicast else (local_ipv4_addrs() or [None])
    for _ in range(2):              # UDP is lossy: send twice
        for ip in ifaces:
            try:
                if ip:
                    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(ip))
                s.sendto(msg, dst)
            except OSError:
                pass
    found = {}
    end = time.time() + timeout
    while time.time() < end:
        try:
            data, addr = s.recvfrom(2048)
        except socket.timeout:
            continue
        status, h = parse_headers(data)
        if not status.startswith("HTTP/1.1 200"):
            continue
        usn = h.get("USN", "")
        uuid = usn.split("::")[0]
        found.setdefault(uuid, {"addr": addr[0], "headers": h})
    s.close()
    return found


def listen(seconds):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("", SSDP_PORT))
    mreq = struct.pack("4s4s", socket.inet_aton(SSDP_ADDR), socket.inet_aton("0.0.0.0"))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, mreq)
    s.settimeout(0.5)
    end = time.time() + seconds
    seen = []
    while time.time() < end:
        try:
            data, addr = s.recvfrom(2048)
        except socket.timeout:
            continue
        status, h = parse_headers(data)
        if status.startswith("NOTIFY") and "tezuka-dvbt" in h.get("NT", "") + h.get("USN", ""):
            print(f"{addr[0]:15s} {h.get('NTS'):12s} NT={h.get('NT')}")
            seen.append(h)
    return seen


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--timeout", type=float, default=3.0)
    ap.add_argument("--unicast", help="send the M-SEARCH directly to this IP")
    ap.add_argument("--listen", type=float, help="watch NOTIFY announcements for N seconds")
    ap.add_argument("--json", action="store_true", help="print raw device.json")
    a = ap.parse_args()
    if a.listen:
        listen(a.listen)
        return
    devs = search(a.timeout, unicast=a.unicast)
    if not devs:
        print("No DVB-T devices found.")
        return 1
    for uuid, d in devs.items():
        h = d["headers"]
        url = h.get("X-DVBT-DEVICE-JSON") or h["LOCATION"].replace("/description.xml", "/device.json")
        try:
            info = fetch_json(url)
        except Exception as e:  # noqa: BLE001
            print(f"{uuid} at {d['addr']}: device.json failed: {e}")
            continue
        if a.json:
            print(json.dumps(info, indent=2))
            continue
        sv = info["services"]
        print(f"{info['friendly_name']}  [{uuid}]")
        print(f"  ip {info['ip']}  model {info['model']}  sw {info['software']}")
        print(f"  RX {'up' if sv['rx']['present'] else 'down'}: {sv['rx']['status']}  video {sv['rx']['stream']}")
        au = info.get("auth", {})
        login = f"login required ({au.get('login')})" if au.get("enabled") else "login not required"
        print(f"  TX {'up' if sv['tx']['present'] else 'down'}: {sv['tx']['status']}  ({login})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
