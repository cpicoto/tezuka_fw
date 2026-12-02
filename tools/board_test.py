#!/usr/bin/env python3
"""On-board checks for a LibreSDR running the Tezuka DVB-T bitstream + daemons.

Runs from a PC over HTTP (:8088 RX, :8089 TX) and SSH (key auth, or prompts once
for an SSH password if keys are not installed on the board).

  python3 tools/board_test.py <sdr-ip> health [--expect-version 0x00040007]
  python3 tools/board_test.py <sdr-ip> tx --dummy-loads       # keys TX into dummy loads
  python3 tools/board_test.py <sdr-ip> loopback --dummy-loads
  python3 tools/board_test.py <pluto-ip> loopback --dummy-loads --rx-host <libre-ip>

health    read-only: core magics, TX CAP_VER, mute state, daemons, SSDP, API status.
tx        checks the station identity (operator profile callsign + name; set it
          with --callsign/--operator, otherwise the board's profile is used),
          keys the test card on 435.250 MHz / 2 MHz at -30 dB attenuation into a
          DUMMY LOAD, checks symbols flow with no underruns / header / sequence
          errors, then checks STOP and the out-of-band inhibit both mute.
loopback  like tx, but also retunes RX (this board, or --rx-host) to the TX channel, reports whether it
          decodes the leakage and checks the received SDT carries the callsign,
          then restores RX (default 1255 MHz / 6 MHz / 1/2).
quality   link quality gate (needs a receiving board: this one or --rx-host). Keys the test card at
          --atten on --freq and fails on any lost lock or more than --max-bad-pct bad packets; then
          runs the latency probe through the link (TCP :9002) and fails if the median latency exceeds
          --max-latency-ms, key-up takes over 1 s or unkey over 0.5 s. E.g. the bench pair:
            board_test.py <pluto> quality --dummy-loads --rf-port 2 --freq 906 --rx-host <libre>

When access control is enabled (/api/auth/status enabled=true), the script logs
in via POST /api/auth/login (prompting for username/password, or using --user /
--token / --cookie) and logs out the temporary session on exit.

RF safety: tx/loopback refuse to run without --dummy-loads. On any exit, the
script sends STOP and verifies the TX is muted; if that cannot be confirmed it
creates /tmp/dvbt_tx_inhibit on the board (delete it by hand to release).
"""
import argparse
import getpass
import json
import os
import shlex
import signal
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

TX_FREQ, TX_BW, TX_FEC, TX_ATTEN = 435.25, 2, "2/3", -30
RX_HOME = {"freq_mhz": 1255.0, "bw_mhz": 6, "fec_rate": "1/2", "gi_sel": 0,
           "gain_mode": "slow_attack", "gain_db": 50}
MUTED_DB = -89.0

results = []


def check(ok, what, detail=""):
    results.append(bool(ok))
    print(f"  {'PASS' if ok else 'FAIL'}  {what}{('  (' + detail + ')') if detail else ''}")
    return ok


def info(what):
    print(f"  ....  {what}")


class Board:
    def __init__(self, host, cookie=None, token=None, ssh_user="root"):
        self.host = host
        self.cookie = cookie
        self.token = token
        self.owns_token = False
        self.ssh_user = ssh_user
        self._askpass = None
        self._ssh_ready = False

    def _make_askpass(self, password):
        fd, path = tempfile.mkstemp(prefix=".dvbt_board_askpass_")
        os.fchmod(fd, 0o700)
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(f"#!/bin/sh\nprintf '%s\\n' {shlex.quote(password)}\n")
        self._askpass = path

    def ensure_ssh(self):
        if self._ssh_ready:
            return True
        base_opts = ["-o", "ConnectTimeout=8", "-o", "StrictHostKeyChecking=accept-new"]
        r = subprocess.run(
            ["ssh", "-o", "BatchMode=yes", *base_opts, f"{self.ssh_user}@{self.host}", "true"],
            capture_output=True, text=True, timeout=12,
        )
        if r.returncode == 0:
            self._ssh_ready = True
            return True
        pw = os.environ.get("SDR_SSH_PASS")
        if pw is None and sys.stdin.isatty():
            pw = getpass.getpass(f"SSH password for {self.ssh_user}@{self.host}: ")
        if not pw:
            info(f"SSH key auth failed ({r.stderr.strip() or 'no password provided'})")
            return False
        self._make_askpass(pw)
        env = dict(os.environ, DISPLAY=":0", SSH_ASKPASS=self._askpass, SSH_ASKPASS_REQUIRE="force")
        r2 = subprocess.run(
            ["ssh", *base_opts, f"{self.ssh_user}@{self.host}", "true"],
            capture_output=True, text=True, timeout=12, env=env, stdin=subprocess.DEVNULL,
        )
        if r2.returncode == 0:
            self._ssh_ready = True
            return True
        info(f"SSH login failed: {r2.stderr.strip() or f'exit {r2.returncode}'}")
        return False

    def ensure_http_auth(self, username=None, need_admin=False):
        _, au = self.http(8089, "/api/auth/status")
        if not au.get("enabled"):
            return au
        if au.get("authenticated") and (not need_admin or au.get("role") == "admin"):
            return au
        user = (username or "").strip()
        if not user and sys.stdin.isatty():
            user = input(f"Dashboard username for {self.host}: ").strip()
        pw = os.environ.get("DVBT_PASSWORD")
        if pw is None and user and sys.stdin.isatty():
            pw = getpass.getpass(f"Dashboard password for {user}@{self.host}: ")
        if not user or not pw:
            return au
        code, r = self.http(8089, "/api/auth/login",
                            {"username": user, "password": pw, "remember": False})
        if code == 200 and r.get("ok") and r.get("token"):
            self.token = r["token"]
            self.owns_token = True
            info(f"logged in as {r.get('username') or user} (role={r.get('role')})")
            _, au = self.http(8089, "/api/auth/status")
            return au
        sys.exit(f"Dashboard login failed (HTTP {code}): {r.get('error') or 'invalid credentials'}")

    def close(self):
        if self.owns_token and self.token:
            try:
                self.http(8089, "/api/auth/logout", {}, timeout=3)
            except Exception:  # noqa: BLE001
                pass
            self.token = None
            self.owns_token = False
        if self._askpass:
            try:
                os.unlink(self._askpass)
            except OSError:
                pass
            self._askpass = None

    def auth_headers(self, req):
        if self.token:
            req.add_header("Authorization", f"Bearer {self.token}")
        if self.cookie:
            req.add_header("Cookie", self.cookie)

    def ssh(self, cmd, timeout=20):
        base_opts = ["-o", "ConnectTimeout=8", "-o", "StrictHostKeyChecking=accept-new"]
        if self._askpass:
            env = dict(os.environ, DISPLAY=":0", SSH_ASKPASS=self._askpass, SSH_ASKPASS_REQUIRE="force")
            r = subprocess.run(
                ["ssh", *base_opts, f"{self.ssh_user}@{self.host}", cmd],
                capture_output=True, text=True, timeout=timeout, env=env, stdin=subprocess.DEVNULL,
            )
        else:
            r = subprocess.run(
                ["ssh", "-o", "BatchMode=yes", *base_opts, f"{self.ssh_user}@{self.host}", cmd],
                capture_output=True, text=True, timeout=timeout,
            )
        return r.stdout.strip()

    def http(self, port, path, body=None, timeout=8):
        data = None if body is None else json.dumps(body).encode()
        req = urllib.request.Request(f"http://{self.host}:{port}{path}", data=data,
                                     method="GET" if body is None else "POST")
        if body is not None:
            req.add_header("Content-Type", "application/json")
        self.auth_headers(req)
        try:
            with urllib.request.urlopen(req, timeout=timeout) as r:
                return r.status, json.loads(r.read().decode() or "{}")
        except urllib.error.HTTPError as e:
            try:
                return e.code, json.loads(e.read().decode() or "{}")
            except ValueError:
                return e.code, {}

    def tx_status(self):
        return self.http(8089, "/api/tx/status")[1]

    def rx_status(self):
        return self.http(8088, "/api/status")[1]

    def devmem(self, addr):
        return self.ssh(f"devmem {addr}")

    @property
    def model(self):
        if not hasattr(self, "_model"):
            self._model = self.ssh("cat /proc/device-tree/model").replace("\x00", "").strip()
        return self._model

    @property
    def tx_only(self):
        """Pluto+ (xc7z010) images carry the DVB-T TX core only: the RX core
        does not fit. Never touch the RX core's address there (unmapped).
        The PlutoSky R2 (xc7z020) has both cores."""
        m = self.model.lower()
        return "pluto" in m and "plutosky" not in m


def hw_db(st):
    try:
        return float(str(st.get("hw_atten", "")).split()[0])
    except (ValueError, IndexError):
        return None


def is_muted(st):
    return hw_db(st) is not None and hw_db(st) <= MUTED_DB + 0.5 and st.get("hw_powerdown") == 1 \
        and not st.get("on_air")


def health(b, expect_version):
    print(f"== health (read-only): {b.host} {b.model}" + (" [TX-only image]" if b.tx_only else ""))
    if not b.tx_only:
        check(b.devmem("0x43C30004") == "0x44564254", "RX core magic DVBT @0x43C30004")
    check(b.devmem("0x43C40004") == "0x44565458", "TX core magic DVTX @0x43C40004")
    ver = b.devmem("0x43C40024")
    if expect_version is not None:
        check(ver.lower() == f"0x{expect_version:08x}", "TX CAP_VER register @0x43C40024", ver)
    else:
        info(f"TX CAP_VER register = {ver}")
    info("bitstream sha256 " + b.ssh("sha256sum /boot/system_top.bin | cut -c1-16"))
    if b.tx_only:
        pid = b.ssh("pidof dvbt_tx_daemon")
        check(bool(pid), "TX daemon running", pid)
    else:
        pids = b.ssh("pidof dvbt_rx_daemon; pidof dvbt_tx_daemon").split("\n")
        check(len([p for p in pids if p.strip()]) == 2, "RX and TX daemons running", " / ".join(pids))
    ssdp = b.ssh("pidof dvbt_ssdpd")
    info(f"SSDP discovery daemon: {'running (pid ' + ssdp + ')' if ssdp else 'not running'}")
    st = b.tx_status()
    check(st.get("ok") is True, "TX API /api/tx/status answers")
    check(is_muted(st), "TX idle and muted",
          f"hw_atten={st.get('hw_atten')} powerdown={st.get('hw_powerdown')} on_air={st.get('on_air')}")
    f = st.get("fpga", {})
    check(f.get("present") is True, "TX daemon sees the FPGA core", f"v4={f.get('v4')} v5={f.get('v5')}")
    _, op = b.http(8089, "/api/operator")
    info(f"operator profile: callsign={op.get('callsign')!r} name={op.get('name')!r} "
         f"locator={op.get('locator')!r} tx_callsign={op.get('tx_callsign')!r}")
    _, au = b.http(8089, "/api/auth/status")
    info(f"access control: enabled={au.get('enabled')} authenticated={au.get('authenticated')}")
    if b.tx_only:
        return
    rx = b.rx_status()
    check(rx.get("ok") is True, "RX API /api/status answers")
    info(f"RX: {rx.get('freq_hz')} Hz bw={rx.get('bw_hz')} ts_locked={rx.get('ts_locked')}"
         f" ok_pkts={rx.get('ok_pkts')} bad_pkts={rx.get('bad_pkts')}")


def station_identity(b, callsign=None, operator=None):
    """Make sure the operator profile carries the wanted callsign and name.
    The TX daemon sends the profile callsign as the SDT service name."""
    _, op = b.http(8089, "/api/operator")
    want_cs = (callsign or op.get("callsign") or "").strip().upper()
    want_nm = (op.get("name") or "") if operator is None else operator.strip()
    if not want_cs or want_cs == "SWL":
        sys.exit("no station callsign: pass --callsign or set the operator on the dashboard")
    if op.get("callsign") != want_cs or op.get("name") != want_nm:
        code, op = b.http(8089, "/api/operator", {"name": want_nm, "callsign": want_cs,
                                                   "locator": op.get("locator", "")})
        if not check(code == 200, "operator profile updated", f"HTTP {code} {op.get('error', '')}"):
            sys.exit(f"aborting RF test: operator profile update failed (HTTP {code})")
    if not check(op.get("callsign") == want_cs and op.get("name") == want_nm,
                 f"station identity {want_cs} / {want_nm}", f"tx_callsign={op.get('tx_callsign')!r}"):
        sys.exit(f"aborting RF test: board identity {op.get('callsign')!r}/{op.get('name')!r} != {want_cs!r}/{want_nm!r}")
    return want_cs


def make_safe(b):
    """Unkey and confirm the mute; fall back to the out-of-band inhibit."""
    try:
        b.http(8089, "/api/tx/stop", {})
        time.sleep(1.0)
        if is_muted(b.tx_status()):
            return True
    except Exception as e:  # noqa: BLE001 - must never raise from here
        print(f"  !!    stop failed: {e}")
    print("  !!    could not confirm mute: creating /tmp/dvbt_tx_inhibit on the board")
    try:
        b.ssh("touch /tmp/dvbt_tx_inhibit")
    except Exception as e:  # noqa: BLE001
        print(f"  !!    inhibit failed too: {e}. MUTE THE TX BY HAND.")
    return False


RF_PORT = 1  # --rf-port: 1 = TX1/RX1, 2 = TX2/RX2 (needs the channel-select bitstream)


TX_RESTORE_KEYS = ("freq_mhz", "bw_mhz", "fec_rate", "modulation", "gi_str", "atten_db", "iq_gain_db", "rf_port")


def tx_restore_body(tx0):
    """Arm-without-keying payload that puts the operator's saved TX settings back (auto-key waits for input)."""
    body = {"source": "tcp", "auto_key": True}
    for k in TX_RESTORE_KEYS:
        if tx0.get(k) is not None:
            body[k] = tx0[k]
    return body


def key_up(b, modulation="QPSK"):
    # gi_sel 0 (1/32): the receiver side of these tests is configured for 1/32 as well
    body = {"freq_mhz": TX_FREQ, "bw_mhz": TX_BW, "fec_rate": TX_FEC, "modulation": modulation, "gi_sel": 0,
            "atten_db": TX_ATTEN, "source": "file:/boot/dvbt/test_pattern.ts", "auto_key": False, "rf_port": RF_PORT}
    code, r = b.http(8089, "/api/tx/start", body)
    check(code == 200 and r.get("ok") is not False, "TX start accepted", f"HTTP {code} {r.get('error', '')}")
    st = {}
    for _ in range(20):
        time.sleep(0.5)
        st = b.tx_status()
        if st.get("on_air"):
            break
    check(st.get("on_air") is True, "TX on air", st.get("summary", ""))
    check(st.get("rf_port", 1) == RF_PORT, f"TX on port TX{RF_PORT}", f"rf_port={st.get('rf_port')}")
    check(st.get("hw_powerdown") == 0 and hw_db(st) is not None and abs(hw_db(st) - TX_ATTEN) < 0.6,
          f"AD9363 at {TX_ATTEN} dB, LO powered up", f"hw_atten={st.get('hw_atten')}")
    return st


def tx_run(b, seconds):
    s0 = b.tx_status().get("fpga", {})
    time.sleep(seconds)
    s1 = b.tx_status().get("fpga", {})

    def d(k):
        return (s1.get(k, 0) or 0) - (s0.get(k, 0) or 0)
    exp_syms = seconds * (8e6 / 7 * TX_BW) / 2112  # 2K + GI 1/32 at 8/7 x BW samples/s (2 MHz: 1082 symbols/s)
    syms = d("sym_count")
    check(0.8 * exp_syms < syms < 1.2 * exp_syms, f"symbols flowing over {seconds} s",
          f"+{syms} (expect ~{exp_syms:.0f})")
    check(d("underruns") == 0, "no FPGA underruns", f"+{d('underruns')}")
    hdr = "hdr_errors" if "hdr_errors" in s1 else "framing_errors"
    if hdr in s1:
        check(d(hdr) == 0 and d("seq_errors") == 0, "no header / sequence errors",
              f"{hdr} +{d(hdr)} seq +{d('seq_errors')}")
    clips = "clip_count" if "clip_count" in s1 else "clips"
    if clips in s1:
        check(d(clips) == 0, "no DAC clips", f"+{d(clips)} in {seconds} s")


def tx_safety(b):
    code, _ = b.http(8089, "/api/tx/stop", {})
    time.sleep(1.0)
    st = b.tx_status()
    check(code == 200 and is_muted(st), "STOP mutes (-89 dB, LO powerdown)",
          f"hw_atten={st.get('hw_atten')} powerdown={st.get('hw_powerdown')}")
    key_up(b)
    b.ssh("touch /tmp/dvbt_tx_inhibit")
    t0 = time.time()
    muted = False
    while time.time() - t0 < 3:
        if is_muted(b.tx_status()):
            muted = True
            break
        time.sleep(0.1)
    check(muted, "out-of-band inhibit file mutes", f"{time.time() - t0:.2f} s incl. HTTP polling")
    b.ssh("rm -f /tmp/dvbt_tx_inhibit")
    code, _ = b.http(8089, "/api/tx/inhibit", {"inhibit": False})
    time.sleep(0.5)
    check(b.tx_status().get("inhibit") is False, "inhibit cleared via API", f"HTTP {code}")


def rx_config_from_status(rx0):
    """Build a /api/config payload that restores the receiver's previous state."""
    home = dict(RX_HOME)
    if rx0.get("rf_port") in (1, 2):
        home["rf_port"] = rx0["rf_port"]
    if rx0.get("freq_hz"):
        home["freq_mhz"] = rx0["freq_hz"] / 1e6
    if rx0.get("fpga", {}).get("decim3"):
        home["bw_mhz"] = 2
    elif rx0.get("bw_hz"):
        bw_hz = rx0["bw_hz"]
        # Analog RF bandwidths in dvbt_rx_daemon: 2.5->2, 4.5->4, 6.5->6, 7.5->7, 8.5->8 MHz
        home["bw_mhz"] = min((2, 4, 6, 7, 8), key=lambda m: abs((m + 0.5) * 1e6 - bw_hz))
    if rx0.get("fec_rate") in ("1/2", "2/3"):
        home["fec_rate"] = rx0["fec_rate"]
    if rx0.get("gi_sel") is not None:
        home["gi_sel"] = int(rx0["gi_sel"])
    if rx0.get("gain_mode"):
        home["gain_mode"] = rx0["gain_mode"]
    if rx0.get("gain_db") is not None:
        home["gain_db"] = int(round(float(rx0["gain_db"])))
    return home


def loopback(b, seconds, callsign=""):
    """b is the RECEIVING board: the same board as the TX (leakage loopback)
    or a second board given with --rx-host (two-board pair test)."""
    print(f"== RX on {b.host} {b.model}")
    code, r = b.http(8088, "/api/config", {"rf_port": RF_PORT,
                                           "freq_mhz": TX_FREQ, "bw_mhz": TX_BW, "fec_rate": TX_FEC,
                                           "gi_sel": 0, "gain_mode": "slow_attack", "gain_db": 50})
    check(code == 200 and r.get("ok") is not False, "RX retuned to the TX channel", f"HTTP {code} {r.get('error', '')}")
    check(b.rx_status().get("rf_port", 1) == RF_PORT, f"RX on port RX{RF_PORT}")
    p0 = b.rx_status().get("ok_pkts", 0) or 0
    locked = False
    for _ in range(seconds):
        time.sleep(1)
        if b.rx_status().get("ts_locked"):
            locked = True
    rx = b.rx_status()
    gained = (rx.get("ok_pkts", 0) or 0) - p0
    if callsign and locked:
        # The decoded TS must carry our SDT service name: proves the ID went over the air.
        buf = b""
        try:
            req = urllib.request.Request(f"http://{b.host}:8088/stream.ts")
            b.auth_headers(req)
            with urllib.request.urlopen(req, timeout=5) as resp:
                t0 = time.time()
                while time.time() - t0 < 5 and callsign.encode() not in buf:
                    chunk = resp.read(65536)
                    if not chunk:
                        break
                    buf += chunk
        except Exception as e:  # noqa: BLE001
            info(f"stream.ts read failed: {e}")
        check(callsign.encode() in buf, f"received TS carries callsign '{callsign}' (SDT)",
              f"{len(buf)} bytes read")
    info(f"loopback via {b.host}: ts_locked={locked} ok_pkts +{gained} "
         f"bad_pkts={rx.get('bad_pkts')} (informational: leakage may be too weak)")


def quality(tx, rb, seconds, max_bad_pct, max_latency_ms, modulation="QPSK"):
    """Decode-error gate at TX_ATTEN, then the one-clock latency probe through the same link."""
    import latency_probe as lp   # imports this module; import lazily to avoid a cycle
    print(f"== quality: RX on {rb.host}, {TX_FREQ} MHz, TX{RF_PORT} at {TX_ATTEN} dB")
    cfg = {"rf_port": RF_PORT, "freq_mhz": TX_FREQ, "bw_mhz": TX_BW, "fec_rate": TX_FEC, "gi_sel": 0,
           "gain_mode": "slow_attack", "gain_db": 50}
    code, r = rb.http(8088, "/api/config", cfg)
    check(code == 200 and r.get("ok") is not False, "RX tuned to the TX channel", f"HTTP {code}")
    t_key = time.time()
    key_up(tx, modulation)
    mux_bps = int(tx.tx_status().get("muxrate_bps") or 0)
    # lock time: from the key-up request until the receiver reports TS lock with packets flowing
    lock_s, pk0 = None, None
    while time.time() - t_key < 10.0:
        st = rb.rx_status()
        pk = (st.get("ok_pkts") or 0)
        if st.get("ts_locked") and pk0 is not None and pk > pk0:
            lock_s = time.time() - t_key
            break
        pk0 = pk
        time.sleep(0.1)
    info(f"RX lock after {lock_s:.2f} s from key-up" if lock_s is not None else "RX lock: none within 10 s of key-up")
    time.sleep(max(0.0, 3.0 - (time.time() - t_key)))  # RX acquisition + AGC
    s0 = rb.rx_status()
    t0 = time.time()
    unlocked = polls = stall_polls = 0
    prev_tot = (s0.get("ok_pkts") or 0) + (s0.get("bad_pkts") or 0)
    s1 = s0
    while time.time() - t0 < seconds:
        time.sleep(0.5)
        s1 = rb.rx_status()
        polls += 1
        cur_tot = (s1.get("ok_pkts") or 0) + (s1.get("bad_pkts") or 0)
        if cur_tot > prev_tot:
            prev_tot = cur_tot
            stall_polls = 0
        else:
            stall_polls += 1
        fp = s1.get("fpga") or {}
        fpga_ok = (not fp.get("present")) or (bool(fp.get("gi_locked")) and bool(fp.get("eq_locked")))
        live_lock = bool(s1.get("ts_locked")) and fpga_ok and stall_polls < 3
        unlocked += 0 if live_lock else 1
    dt = time.time() - t0
    ok = (s1.get("ok_pkts") or 0) - (s0.get("ok_pkts") or 0)
    bad = (s1.get("bad_pkts") or 0) - (s0.get("bad_pkts") or 0)
    rs = (s1.get("rs_fixes") or 0) - (s0.get("rs_fixes") or 0)
    bad_pct = 100.0 * bad / max(1, ok + bad)
    info(f"RX over {dt:.0f} s: {ok} ok, {bad} bad, {rs / dt:.0f} RS fixes/s, RSSI {s1.get('rssi_db')}, "
         f"pilot smoothing {s1.get('pilot_smooth', 'n/a')} taps, soft gain {s1.get('soft_gain', 'n/a')}, "
         f"{s1.get('vit_bits', 3)}-bit Viterbi, pre-Viterbi BER {s1.get('pre_vit_ber', 'n/a')} "
         f"(SNR est. {s1.get('snr_est_db', 'n/a')} dB)")
    check(unlocked == 0, "TS lock held for the whole run", f"{unlocked}/{polls} polls unlocked")
    # expected packet rate from the transmitter's own mux rate (any bandwidth / constellation / code rate);
    # 2 MHz QPSK 2/3 = 1337 packets/s if the daemon does not report it
    exp_pps = mux_bps / (188 * 8) if mux_bps else 1337 * (TX_BW / 2.0)
    info(f"lock / throughput: {ok / max(dt, 1e-9):.0f} packets/s against {exp_pps:.0f} expected "
         f"({mux_bps / 1e6:.3f} Mbit/s mux)" if mux_bps else f"expected ~{exp_pps:.0f} packets/s")
    check(ok > 0.8 * dt * exp_pps and bad_pct <= max_bad_pct,
          f"bad packets <= {max_bad_pct} %", f"{bad_pct:.3f} % ({bad}/{ok + bad})")
    make_safe(tx)

    # Latency: arm TCP auto-key and push timestamped probe packets through the link
    code, r = tx.http(8089, "/api/tx/start", {"freq_mhz": TX_FREQ, "bw_mhz": TX_BW, "fec_rate": TX_FEC,
                                              "atten_db": TX_ATTEN, "source": "tcp", "auto_key": True,
                                              "rf_port": RF_PORT})
    check(code == 200, "TX armed for the latency probe (TCP auto-key)", f"HTTP {code}")
    time.sleep(1.0)
    mux = int(tx.tx_status().get("muxrate_bps") or 0)
    recv = lp.Receiver(rb)
    recv.start()
    state = {}
    stop_send = threading.Event()
    sender = threading.Thread(target=lp.send_stream, daemon=True,
                              args=(tx.host, "tcp", mux, 0.9, 100.0, 10.0, state, stop_send))
    sender.start()
    try:
        while "t_first" not in state and sender.is_alive():
            time.sleep(0.001)
        t_on = lp.poll_until(lambda: tx.tx_status().get("on_air"), 10)
        sender.join()
        t_off = lp.poll_until(lambda: not tx.tx_status().get("on_air"), 10)
        time.sleep(1.0)
    finally:
        stop_send.set()
        sender.join(timeout=5.0)
        recv.stop.set()
        recv.join(timeout=5.0)
    hits = [(sq, ts, tr) for (sq, ts, tr) in recv.hits if tr > (recv.hits[0][2] + 1.0 if recv.hits else 0)]
    keyup = (t_on - state["t_first"]) if t_on else None
    unkey = (t_off - state["t_last"]) if t_off else None
    check(keyup is not None and keyup < 1.0, "key-up under 1 s", f"{keyup if keyup is None else round(keyup, 3)} s")
    check(unkey is not None and unkey < 0.5, "unkey under 0.5 s after the source closes",
          f"{unkey if unkey is None else round(unkey, 3)} s")
    if hits:
        lat = sorted((tr - ts) * 1000 for (_, ts, tr) in hits)
        med = lat[len(lat) // 2]
        p95 = lat[min(len(lat) - 1, int(0.95 * (len(lat) - 1)))]
        check(med <= max_latency_ms, f"median TS latency <= {max_latency_ms} ms",
              f"median {med:.1f} ms, p95 {p95:.1f} ms, {len(lat)} probe packets")
    else:
        check(False, f"median TS latency <= {max_latency_ms} ms", "no probe packets decoded")
    make_safe(tx)


def main():
    global RF_PORT, TX_FREQ, TX_ATTEN, TX_BW, TX_FEC
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("host")
    ap.add_argument("stage", choices=["health", "tx", "loopback", "quality"])
    ap.add_argument("--expect-version", type=lambda s: int(s, 0))
    ap.add_argument("--dummy-loads", action="store_true", help="confirm every TX port has a dummy load")
    ap.add_argument("--seconds", type=int, default=20)
    ap.add_argument("--modulation", default="QPSK", choices=["QPSK", "16QAM", "64QAM"],
                    help="TX constellation (16QAM/64QAM require FPGA v5)")
    ap.add_argument("--callsign", help="station callsign (default: the board's operator profile)")
    ap.add_argument("--operator", help="operator name (default: the board's operator profile)")
    ap.add_argument("--user", help="dashboard username (prompts for password via /api/auth/login)")
    ap.add_argument("--token", help="existing Bearer session token (alternative to --user)")
    ap.add_argument("--cookie", help="existing session cookie (alternative to --user/--token)")
    ap.add_argument("--ssh-user", default="root", help="SSH username (default: root)")
    ap.add_argument("--rf-port", type=int, choices=[1, 2], default=1,
                    help="RF port for TX and the loopback RX: 1 = TX1/RX1 (default), 2 = TX2/RX2 "
                         "(needs the channel-select bitstream on the boards)")
    ap.add_argument("--freq", type=float, default=TX_FREQ,
                    help=f"TX channel in MHz (default {TX_FREQ}); must be a frequency you are licensed for")
    ap.add_argument("--atten", type=float, default=TX_ATTEN, help=f"TX attenuation in dB (default {TX_ATTEN})")
    ap.add_argument("--bw", type=int, choices=[1, 2, 3, 4, 5, 6, 7, 8], default=TX_BW,
                    help=f"channel bandwidth in MHz (default {TX_BW}; 3..8 MHz need a full-rate TX bitstream)")
    ap.add_argument("--fec", choices=["1/2", "2/3"], default=TX_FEC,
                    help=f"code rate (default {TX_FEC}; the LibreSDR's HW RX FEC decodes 1/2 and 2/3)")
    ap.add_argument("--max-bad-pct", type=float, default=0.1, help="quality: max bad packets in %% (default 0.1)")
    ap.add_argument("--max-latency-ms", type=float, default=200.0,
                    help="quality: max median TS latency in ms (default 200)")
    ap.add_argument("--rx-host", help="loopback: receive on this second board instead of the TX board "
                                      "(e.g. Pluto+ TX -> LibreSDR RX)")
    a = ap.parse_args()
    RF_PORT = a.rf_port
    TX_FREQ, TX_ATTEN, TX_BW, TX_FEC = a.freq, a.atten, a.bw, a.fec
    b = Board(a.host, cookie=a.cookie, token=a.token, ssh_user=a.ssh_user)
    rb = b
    try:
        b.ensure_ssh()
        au = b.ensure_http_auth(username=a.user, need_admin=(a.stage != "health"))
        health(b, a.expect_version)
        if a.stage in ("loopback", "quality"):
            if a.rx_host:
                rb = Board(a.rx_host, cookie=a.cookie, token=a.token, ssh_user=a.ssh_user)
                rb.ensure_ssh()
                rb.ensure_http_auth(username=a.user, need_admin=False)
            if rb.tx_only:
                sys.exit(f"{rb.host} has a TX-only image: pass --rx-host <board with the RX core>")
            if rb is not b:
                rx = rb.rx_status()
                check(rx.get("ok") is True, f"RX API on {rb.host} answers")
                check(is_muted(rb.tx_status()), f"{rb.host} TX idle and muted")
        if a.stage != "health":
            if not a.dummy_loads:
                sys.exit("refusing to key the TX without --dummy-loads")
            if au.get("enabled") and (not au.get("authenticated") or au.get("role") != "admin"):
                sys.exit("TX access control is enabled: sign in as an Admin (--user <admin>) or pass --token/--cookie")
            if RF_PORT == 2:
                if not b.tx_status().get("rf_port_select"):
                    sys.exit(f"{b.host}: this bitstream has no TX1/TX2 channel select (--rf-port 2)")
                if a.stage in ("loopback", "quality") and not rb.rx_status().get("rf_port_select"):
                    sys.exit(f"{rb.host}: this bitstream has no RX1/RX2 channel select (--rf-port 2)")
            callsign = station_identity(b, a.callsign, a.operator)
            tx0 = b.tx_status()   # /api/tx/start saves rf_port/atten: put the operator's values back afterwards
            if tx0.get("on_air"):
                print("  !!    the transmitter is ON AIR (someone is using it): not keying; try again when it is idle")
                sys.exit(2)
            rx_restore = rx_config_from_status(rb.rx_status()) if a.stage in ("loopback", "quality") else None
            if rx_restore is not None and rb.rx_status().get("pilot_smooth_select"):
                rx_restore["pilot_smooth"] = rb.rx_status().get("pilot_smooth", 5)
            print(f"== {a.stage}: {TX_FREQ} MHz / {TX_BW} MHz / {a.modulation} / {TX_FEC}, {TX_ATTEN} dB, test card -> dummy load, "
                  f"callsign {callsign}")
            try:
                if a.stage == "quality":
                    quality(b, rb, a.seconds, a.max_bad_pct, a.max_latency_ms, a.modulation)
                else:
                    key_up(b, a.modulation)
                    tx_run(b, a.seconds)
                    if a.stage == "loopback":
                        loopback(rb, a.seconds, callsign)
                tx_safety(b)
            finally:
                check(make_safe(b), "final state: TX muted")
                try:
                    # Restore the saved TX channel, port and attenuation without keying: arm with no
                    # input (auto-key waits for a stream), then stop.
                    b.http(8089, "/api/tx/start", tx_restore_body(tx0))
                    make_safe(b)
                    st = b.tx_status()
                    check(st.get("rf_port", 1) == tx0.get("rf_port", 1) and is_muted(st),
                          f"saved TX settings restored (TX{st.get('rf_port', 1)}, {st.get('atten_db')} dB) and muted")
                except Exception as e:  # noqa: BLE001
                    print(f"  !!    could not restore the saved TX settings: {e}")
                if rx_restore is not None:
                    code, r = rb.http(8088, "/api/config", rx_restore)
                    check(code == 200 and r.get("ok") is not False,
                          f"RX on {rb.host} restored to {rx_restore['freq_mhz']:.3f} MHz / {rx_restore['bw_mhz']} MHz / FEC {rx_restore['fec_rate']}",
                          f"HTTP {code} {r.get('error', '')}")
    finally:
        b.close()
        if rb is not b:
            rb.close()
    n_fail = results.count(False)
    print(f"== {len(results) - n_fail}/{len(results)} checks passed")
    sys.exit(1 if n_fail else 0)


def graceful_signals():
    """SIGTERM / Ctrl-Break (sent by scripts/ci/bench.py on a cancellation) raise KeyboardInterrupt, so the
    `finally` blocks that mute the transmitter and put the saved settings back still run."""
    def _raise(signum, _frame):
        raise KeyboardInterrupt(f"signal {signum}")
    for name in ("SIGTERM", "SIGBREAK"):
        sig = getattr(signal, name, None)
        if sig is not None:
            try:
                signal.signal(sig, _raise)
            except (ValueError, OSError):
                pass


if __name__ == "__main__":
    graceful_signals()
    main()
