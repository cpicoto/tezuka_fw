#!/usr/bin/env python3
"""Over-the-air test matrix: every transmission mode against every reception mode on the bench equipment.

  python scripts/ci/matrix.py --pluto <pluto+> --libre <libresdr> [--cells PATTERN,...] [--tags dvbt,fmatv]
                              [--artifacts DIR] [--allow outdoor_5g] [--plan] [--out DIR]

The cells are in scripts/ci/matrix.json (TX board/mode, RX board/mode, driver, equipment, artifacts,
approval). Each cell ends as:
  PASS / FAIL      measured against its pass criteria (metrics in the cell's JSON)
  SKIP             equipment not answering, an artifact missing, or an approval not given for this run
  PENDING          the mode is still being built (the reason says where)
  BUSY             a transmitter was on air: nothing keyed
  ERROR            the driver itself failed (a bench problem, not a verdict on the mode)

Drivers
  dvbt_link    tools/board_test.py quality gate (TX2 -> RX2, test pattern, packet errors, latency)
  dvbt_iq_pc   the Pluto+ dvbt_iq path the app uses: dvbt_rxmoded keeps the AD9363 on the channel, the PC
               reads IQ through iiod (tools/iiod_capture.c), demodulates with sw/pl_demod_live and decodes the
               TS with dvbt_rx_daemon -i; checks the TS and the status fields the app reads
  detect       dvbt_rxmoded auto mode on the Pluto+: a DVB-T or FM ATV signal from the LibreSDR -> rx_mode
  fm_link      FM ATV: "fmatv play" of a colour-bar + 1 kHz clip on one board, "fmatv capture" (30.72 MS/s)
               on the other, decoded on the PC: line lock, bar colours, tone
  arbitration  Pluto+: FM ATV receive in progress, DVB-T TX gets input -> rx_paused_for_tx, TX on air,
               then back to FM ATV receive
  fm_rc832     FM ATV at 5665 MHz into the RC832 FPV receiver, its picture and sound through the USB3
               capture card (tools/fpv_capture_check.py); outdoor antenna, so --allow outdoor_5g

Safety: manual runs only; the bench idle gate (both transmitters off air for --idle-s) before any keying;
during a cell, DVB-T going on air on a board the cell did not key stops the cell's FM playout (BUSY);
TX2 at --atten (-30 dB) on the bench channel into the in-room antennas, except cells with an approval;
every driver puts the boards back (TX/RX settings, stock daemons, tmpfs files) on the way out. Board files
live in /tmp/ww7/matrix only; other people's files and processes in /tmp/ww7 are left alone. SSH key auth only.
--artifacts: scripts/ci/stage_artifacts.py. Offline checks of the analysis: scripts/ci/test_matrix_offline.py.
Linux tools (fmatv host build, pl_demod_live, iiod_capture) run directly on Linux or through WSL on Windows.
"""
import argparse
import fnmatch
import json
import os
import re
import shlex
import subprocess
import sys
import tempfile
import types
import threading
import time
import traceback

import numpy as np

R = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(R, "tools"))
sys.path.insert(0, os.path.join(R, "scripts", "ci"))
import board_test as bt  # noqa: E402
import bench  # noqa: E402
from hostlinux import WIN, linux, sha, wsl_path  # noqa: E402

PY = sys.executable
BOARD_TMP = "/tmp/ww7/matrix"   # tmpfs; other sessions keep their own files in /tmp/ww7: never touch those
# test tone: 33 cycles per NTSC frame (30000/1001 * 33 = 989.01 Hz), so a clip of any whole number of frames
# loops without a click; the clip length is a multiple of 6 frames so the 6.5 MHz sound and 3.58 MHz colour
# subcarriers wrap in phase too
TONE = 30000 / 1001 * 33
CLIP_FRAMES = 6                 # 0.2 s, 24.6 MB at 30.72 MS/s: fits the boards' tmpfs next to a capture
CAPTURE_S = 0.5                 # 61 MB at 30.72 MS/s


class Skip(Exception):
    pass


class Fail(Exception):
    def __init__(self, msg, metrics=None):
        super().__init__(msg)
        self.metrics = metrics or {}


# ---- host helpers ------------------------------------------------------------------------------------------
def log(msg):
    print(f"  ....  {msg}", flush=True)


# ---- equipment ------------------------------------------------------------------------------------------
def probe(eq, a):
    """name -> (present, detail)"""
    out = {}
    pnp = ""
    if WIN:
        try:
            pnp = subprocess.run(["powershell", "-NoProfile", "-Command",
                                  "Get-PnpDevice -PresentOnly | ForEach-Object { $_.FriendlyName + ' ' + $_.InstanceId }"],
                                 capture_output=True, text=True, timeout=60).stdout
        except Exception:  # noqa: BLE001
            pnp = ""
    dshow = ""
    if WIN:
        try:
            dshow = subprocess.run(["ffmpeg", "-hide_banner", "-list_devices", "true", "-f", "dshow", "-i", "dummy"],
                                   capture_output=True, text=True, timeout=30).stderr
        except Exception:  # noqa: BLE001
            dshow = ""
    for name, e in eq.items():
        kind = e.get("probe")
        if kind == "board":
            host = a.pluto if name == "pluto" else a.libre
            ok = bool(host) and bench.on_air(host) is not None
            if not ok and host:
                # no answer on :8089. Accept the board as "SSH only" (another image, e.g. the Pluto+ FM bitstream)
                # only when SSH shows no DVB-T TX daemon at all; a daemon that runs but does not answer could
                # be on air, so the board is then treated as not answering (fail closed)
                try:
                    r = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=6", f"root@{host}",
                                        "pidof dvbt_tx_daemon >/dev/null && echo TXD || echo NOTXD"],
                                       capture_output=True, text=True, timeout=15)
                    seen = r.stdout.strip() if r.returncode == 0 else ""
                except subprocess.TimeoutExpired:
                    seen = ""
                if seen == "NOTXD":
                    a.no_dvbt_tx.add(name)
                    out[name] = (True, f"{host} (SSH only: no DVB-T TX daemon running)")
                elif seen == "TXD":
                    out[name] = (False, f"{host}: dvbt_tx_daemon runs but :8089 does not answer")
                else:
                    out[name] = (False, f"{host}: no answer")
            else:
                out[name] = (ok, host or "no host given")
        elif kind == "dshow":
            ok = f'"{e["video"]}"' in dshow
            out[name] = (ok, e["video"] if ok else "capture device not found")
        elif kind == "pnp":
            ok = e["match"] in pnp
            out[name] = (ok, e["match"] if ok else f"{e['match']} not present")
        else:
            out[name] = (False, "unknown probe")
    return out


# ---- board helpers ----------------------------------------------------------------------------------------
WATCH = None   # AirWatch of the running cell


class Busy(Exception):
    pass


def board(host, tx_api=True):
    """Board over SSH key auth only (never a password: no SDR_SSH_PASS, no prompt) + HTTP. tx_api False: an image
    with no DVB-T TX daemon (probe found it SSH only), so no dashboard login on :8089."""
    b = bt.Board(host)
    r = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=8", "-o", "StrictHostKeyChecking=accept-new",
                        f"{b.ssh_user}@{host}", "true"], capture_output=True, text=True, timeout=15)
    if r.returncode != 0:
        raise Skip(f"{host}: SSH key auth failed ({r.stderr.strip()[:120]})")
    b._ssh_ready = True
    if tx_api:
        b.ensure_http_auth(os.environ.get("DVBT_USER"))
    return b


# -O: the legacy SCP protocol. The boards' Dropbear has no SFTP subsystem, and OpenSSH >= 9.0 defaults scp to SFTP.
SCP = ["scp", "-O", "-q", "-o", "BatchMode=yes"]


def scp_to(b, local, remote):
    """Copy a file to the board unless the same content is already there."""
    want = sha(local)
    have = b.ssh(f"sha256sum {remote} 2>/dev/null | cut -d' ' -f1", timeout=60).strip()
    if have == want:
        return
    b.ssh(f"mkdir -p {os.path.dirname(remote)}")
    subprocess.run([*SCP, local, f"{b.ssh_user}@{b.host}:{remote}"], check=True, timeout=600)


def scp_from(b, remote, local):
    subprocess.run([*SCP, f"{b.ssh_user}@{b.host}:{remote}", local], check=True, timeout=600)


def tmpfs_free_mb(b):
    return int(b.ssh("df -m /tmp | tail -1 | awk '{print $4}'").strip() or 0)


def kill_ours(b, name):
    """Stop the copies of `name` this runner started (exe in BOARD_TMP), never anybody else's."""
    b.ssh(f'for p in $(pidof {name}); do [ "$(readlink /proc/$p/exe)" = "{BOARD_TMP}/{name}" ] && kill $p; done; '
          f'for i in $(seq 30); do s=0; for p in $(pidof {name}); do [ "$(readlink /proc/$p/exe)" = "{BOARD_TMP}/{name}" ] && s=1; done; '
          f'[ $s = 0 ] && break; sleep 0.1; done; true')


def foreign(b, name):
    """Executables of running `name` processes this runner did not start."""
    out = b.ssh(f"for p in $(pidof {name}); do readlink /proc/$p/exe; done")
    return [x for x in out.split() if x and x != f"{BOARD_TMP}/{name}"]


def restore_tx(b, tx0):
    """Put the operator's TX settings back without keying. The daemon has no configure-only call, so this arms
    with auto-key on a network source: it waits for input and never keys by itself (auto_key false, or a file
    source, keys at once, so neither is ever sent; sw/dvbt_tx_daemon.c should_key). If the snapshot was not
    armed, it is stopped again; /api/tx/stop leaves the daemon in its usual armed-UDP standby, which is the
    closest the API gets to the snapshot. It cannot run under an RF inhibit: the daemon ignores /api/tx/start
    while inhibited, and clearing the inhibit re-arms UDP standby by itself. An armed snapshot is the operator's
    own standby, so input arriving afterwards keys exactly as it would have before the cell."""
    body = bt.tx_restore_body(tx0)
    body["source"] = tx0["source"] if tx0.get("source") in ("udp", "tcp", "rtmp") else "udp"
    body["auto_key"] = True
    code, _ = b.http(8089, "/api/tx/start", body)
    if not tx0.get("armed"):
        bt.make_safe(b)
    st = b.tx_status()
    diff = [k for k in bt.TX_RESTORE_KEYS if tx0.get(k) is not None and st.get(k) != tx0.get(k)]
    log(f"{b.host}: TX settings restored (HTTP {code}, armed {st.get('armed')}, on_air {st.get('on_air')})"
        + (f"  !! differs: {', '.join(f'{k} {st.get(k)} != {tx0.get(k)}' for k in diff)}" if diff else ""))


HALT = None   # set when a transmitter could not be confirmed muted: no further cells run


def halt(why):
    global HALT
    HALT = why
    print(f"  !!    HALT: {why}: no further cells will run; check the board by hand", flush=True)


def hw_mute(b):
    """Mute both AD9363 TX paths through sysfs (-89 dB, TX LO powered down) and read it back. Works on every
    image (no daemon needed): the fallback when a transmitting program died without its own mute."""
    out = b.ssh('for d in /sys/bus/iio/devices/iio:device*; do [ "$(cat $d/name)" = ad9361-phy ] || continue; '
                'echo -89 > $d/out_voltage0_hardwaregain; echo -89 > $d/out_voltage1_hardwaregain; '
                'echo 1 > $d/out_altvoltage1_TX_LO_powerdown; '
                'echo "$(cat $d/out_voltage0_hardwaregain) $(cat $d/out_voltage1_hardwaregain) $(cat $d/out_altvoltage1_TX_LO_powerdown)"; done')
    try:
        g0, _, g1, _, pd = out.split()[:5]
        return float(g0) <= -88.9 and float(g1) <= -88.9 and pd == "1"
    except ValueError:
        return False


def tx_state(host, timeout=1.5):
    """/api/tx/status of a board, or None if it does not answer within `timeout` (through bench.board's
    client, so the dashboard login is used when access control is on)."""
    try:
        code, d = bench.board(host).http(8089, "/api/tx/status", timeout=timeout)
        return d if code == 200 and isinstance(d, dict) else None
    except Exception:  # noqa: BLE001
        return None


class AirWatch:
    """While a cell runs, one thread per DVB-T-capable board polls /api/tx/status every 0.5 s (1.5 s timeout):
    - DVB-T on air on a board the cell did not key (the operator's own transmission) -> trip;
    - a transmitter the cell keyed (`ours`: host -> (freq MHz, port)) on another port or frequency -> mute it, trip;
    - no answer for 3 s -> trip (fail safe on lost telemetry).
    A trip latches: the cell ends BUSY / FAIL, and every board's FM playout is stopped at once and again on every
    later poll, so a playout that starts while the trip is being handled is stopped too."""

    POLL_S, LOST_S = 0.5, 3.0

    def __init__(self, hosts, boards):
        self.hosts, self.boards, self.ours, self.tripped, self.why = [h for h in hosts if h], boards, {}, None, ""
        self._stop = threading.Event()
        self._lock = threading.Lock()

    def __enter__(self):
        self._threads = [threading.Thread(target=self._run, args=(h,), daemon=True) for h in self.hosts]
        for t in self._threads:
            t.start()
        return self

    def _board(self, host):
        return next((b for b in self.boards.values() if b.host == host), None)

    def _stop_fm(self):
        ts = [threading.Thread(target=self._kill_fm, args=(b,), daemon=True) for b in list(self.boards.values())]
        for t in ts:
            t.start()
        for t in ts:
            t.join(timeout=15)

    @staticmethod
    def _kill_fm(b):
        try:
            kill_ours(b, "fmatv")
        except Exception:  # noqa: BLE001
            pass

    def _trip(self, host, why):
        with self._lock:
            first = self.tripped is None
            if first:
                self.tripped, self.why = host, why
        if first:
            print(f"  !!    {host}: {why}: stopping the cell's FM playout", flush=True)
        self._stop_fm()

    def _run(self, h):
        last_ok = time.time()
        while not self._stop.wait(self.POLL_S):
            st = tx_state(h)
            if st is None:
                if time.time() - last_ok >= self.LOST_S:
                    self._trip(h, f"no TX status for {self.LOST_S:.0f} s")
                continue
            last_ok = time.time()
            if self.tripped:
                self._stop_fm()                       # latched: keep FM off until the cell has unwound
            if not st.get("on_air"):
                continue
            want = self.ours.get(h)
            if want is None:
                self._trip(h, "DVB-T went on air (not keyed by this cell)")
            elif st.get("rf_port") != want[1] or abs(float(st.get("freq_mhz") or 0) - want[0]) > 0.01:
                b = self._board(h)
                if b:
                    bt.make_safe(b)
                self._trip(h, f"keyed on TX{st.get('rf_port')} {st.get('freq_mhz')} MHz instead of TX{want[1]} {want[0]} MHz: muted")

    def check(self):
        if self.tripped:
            if "instead of" in self.why:
                raise Fail(f"{self.tripped}: {self.why}")
            raise Busy(f"{self.tripped}: {self.why}: cell stopped")

    def __exit__(self, *exc):
        self._stop.set()
        for t in self._threads:
            t.join(timeout=10)
        return False


def watch_check():
    if WATCH:
        WATCH.check()


class DaemonSwap:
    """Run the claim-protocol build of a DVB-T daemon from BOARD_TMP for the duration of a cell, then put the
    board's own binary back with its original arguments and settings (a reboot also restores it: tmpfs).
    A daemon that already runs from /tmp/ww7 is a claim-protocol build someone staged: left alone."""

    def __init__(self, b, name, local):
        self.b, self.name, self.local, self.orig = b, name, local, None

    def __enter__(self):
        b, n = self.b, self.name
        pid = b.ssh(f"pidof {n} | cut -d' ' -f1").strip()
        if not pid:
            raise Skip(f"{n} not running on {b.host}")
        exe = b.ssh(f"readlink /proc/{pid}/exe").strip()
        if exe.startswith("/tmp/ww7/"):
            log(f"{b.host}: {n} already a tmpfs build ({exe}): left as it is")
            return self
        args = b.ssh(f"tr '\\0' '\\n' < /proc/{pid}/cmdline | tail -n +2").strip().splitlines()
        cwd = b.ssh(f"readlink /proc/{pid}/cwd").strip() or "/"
        state = b.tx_status() if n == "dvbt_tx_daemon" else b.rx_status()
        if n == "dvbt_tx_daemon" and state.get("on_air"):
            raise Busy(f"{b.host}: DVB-T on air, not swapping the TX daemon")
        scp_to(b, self.local, f"{BOARD_TMP}/{n}")
        self.orig = (exe, args, cwd, state)
        # from here the board's own daemon may be gone: any failure (an SSH timeout included, whose remote side
        # may still have completed) rolls back to it before the error propagates; __exit__ is not called for a
        # failed __enter__
        try:
            b.ssh(f"chmod +x {BOARD_TMP}/{n}; kill {pid}; for i in $(seq 50); do pidof {n} >/dev/null || break; sleep 0.1; done; "
                  f"cd {shlex.quote(cwd)}; setsid nohup {BOARD_TMP}/{n} {' '.join(shlex.quote(x) for x in args)} "
                  f"> {BOARD_TMP}/{n}.log 2>&1 < /dev/null &", timeout=30)
            self._wait_up()
            if not b.ssh(f"pidof {n}").strip():
                raise Fail(f"{b.host}: {BOARD_TMP}/{n} did not start: {b.ssh(f'tail -3 {BOARD_TMP}/{n}.log')}")
        except BaseException:
            self._restore()
            raise
        log(f"{b.host}: {n} -> claim-protocol build (was {exe})")
        return self

    def _wait_up(self):
        port = 8089 if self.name == "dvbt_tx_daemon" else 8088
        for _ in range(40):
            time.sleep(0.25)
            try:
                if self.b.http(port, "/api/tx/status" if port == 8089 else "/api/status", timeout=2)[0] == 200:
                    return
            except Exception:  # noqa: BLE001 - not listening yet
                pass

    def _restore(self):
        if not self.orig:
            return
        exe, args, cwd, state = self.orig
        n, b = self.name, self.b
        kill_ours(b, n)
        rlog = f"/tmp/{n}.restore.log"
        # start the board's own binary only if no copy of it runs (the swap may never have stopped it): no duplicate
        b.ssh(f'for p in $(pidof {n}); do [ "$(readlink /proc/$p/exe)" = {shlex.quote(exe)} ] && exit 0; done; '
              f"cd {shlex.quote(cwd)}; setsid nohup {exe} {' '.join(shlex.quote(x) for x in args)} > {rlog} 2>&1 < /dev/null &",
              timeout=30)
        self._wait_up()
        up = bool(b.ssh(f"pidof {n}").strip())
        if up and n == "dvbt_tx_daemon":
            restore_tx(b, state)
        elif up and state.get("freq_hz"):
            cfg = bt.rx_config_from_status(state)
            for k in ("vit_bits", "soft_target", "pilot_smooth"):     # decoder settings a restart resets
                if state.get(k) is not None and (k != "pilot_smooth" or state.get("pilot_smooth_select")):
                    cfg[k] = state[k]
            code, _ = b.http(8088, "/api/config", cfg)
            log(f"{b.host}: RX settings restored (HTTP {code})")
        log(f"{b.host}: {n} back to {exe}" + ("" if up else f"  !! NOT RUNNING: {b.ssh(f'tail -3 {rlog}')}"))
        self.orig = None

    def __exit__(self, *exc):
        self._restore()
        return False


class TxGuard:
    """Remember the TX settings; on exit unkey and put the operator's settings back."""

    def __init__(self, b):
        self.b = b

    def __enter__(self):
        self.tx0 = self.b.tx_status()
        if self.tx0.get("on_air"):
            raise Busy(f"{self.b.host}: DVB-T on air")
        return self

    def __exit__(self, *exc):
        bt.make_safe(self.b)
        if WATCH:
            WATCH.ours.pop(self.b.host, None)
        restore_tx(self.b, self.tx0)
        return False


class RxModed:
    """dvbt_rxmoded on the Pluto+ for a cell: use the running one, or start one from BOARD_TMP (with the
    claim-protocol TX daemon, so FM ATV receive and DVB-T TX share the radio) and stop it after."""

    def __init__(self, b, art):
        self.b, self.art, self.started, self.cfg0, self.swap = b, art, False, None, None

    def status(self):
        watch_check()
        try:
            code, s = self.b.http(8088, "/api/status", timeout=4)
        except OSError:          # nothing listening on :8088 (yet)
            return {}
        return s if code == 200 and isinstance(s, dict) else {}

    def config(self, body, expect=200):
        code, r = self.b.http(8088, "/api/config", body)
        if code != expect:
            raise Fail(f"POST /api/config {body} -> HTTP {code} {r}")
        return r

    def __enter__(self):
        b = self.b
        s = self.status()
        if s.get("receiver") == "rxmoded":
            self.cfg0 = {k: s[k] for k in ("freq_hz", "bw_hz", "rf_port")} | {"mode": s.get("mode_req", "auto")}
            return self
        if s:
            raise Skip(f"{b.host}:8088 is another receiver ({s.get('arch', 'dvbt_rx_daemon')})")
        other = foreign(b, "fmatv")
        if other:
            raise Skip(f"{b.host}: fmatv already running ({other[0]})")
        try:
            if b.ssh("pidof dvbt_tx_daemon").strip():
                self.swap = DaemonSwap(b, "dvbt_tx_daemon", self.art["tx_daemon_arm"]).__enter__()
            scp_to(b, self.art["rxmoded_arm"], f"{BOARD_TMP}/dvbt_rxmoded")
            scp_to(b, self.art["fmatv_arm"], f"{BOARD_TMP}/fmatv")
            b.ssh(f"chmod +x {BOARD_TMP}/dvbt_rxmoded {BOARD_TMP}/fmatv; rm -f {BOARD_TMP}/rxmode.json; "
                  f"setsid nohup {BOARD_TMP}/dvbt_rxmoded -c {BOARD_TMP}/rxmode.json -f {BOARD_TMP}/fmatv "
                  f"> {BOARD_TMP}/rxmoded.log 2>&1 < /dev/null &")
            self.started = True
            for _ in range(40):
                time.sleep(0.25)
                if self.status().get("receiver") == "rxmoded":
                    log(f"{b.host}: dvbt_rxmoded started from {BOARD_TMP}")
                    return self
            raise Fail(f"dvbt_rxmoded did not answer on :8088: {b.ssh(f'tail -3 {BOARD_TMP}/rxmoded.log')}")
        except BaseException:
            self.__exit__(None, None, None)
            raise

    def __exit__(self, *exc):
        b = self.b
        if self.started:
            kill_ours(b, "dvbt_rxmoded")
            kill_ours(b, "fmatv")
            log(f"{b.host}: dvbt_rxmoded stopped; log tail: {b.ssh(f'tail -2 {BOARD_TMP}/rxmoded.log')}")
            b.ssh(f"rm -f {BOARD_TMP}/rxmode.json")
            self.started = False
        elif self.cfg0:
            b.http(8088, "/api/config", self.cfg0)
        if self.swap:
            self.swap.__exit__(None, None, None)
            self.swap = None
        return False


def wait_status(get, pred, seconds, what):
    t0, s = time.time(), {}
    while time.time() - t0 < seconds:
        watch_check()
        s = get()
        if pred(s):
            return s
        time.sleep(0.5)
    brief = {k: s[k] for k in ("rx_mode", "mode_seq", "detect", "fm_atv", "rx_paused_for_tx", "on_air", "summary") if k in s}
    raise Fail(f"timeout ({seconds} s) waiting for {what}; last: {json.dumps(brief or s)[:600]}", {"last_status": s})


# ---- FM ATV clip + playout ----------------------------------------------------------------------------------
FM_ARGS = ["--profile", "full", "--std", "ntsc", "--asub", "6.5e6"]


def fm_clip(a, art, frames=CLIP_FRAMES):
    """Colour bars + test tone, NTSC, 6.5 MHz sound, looping seamlessly: built once per fmatv build."""
    clip = os.path.join(a.out, f"fm_bars_{frames}f_{sha(art['fmatv_host'])[:8]}.iq")
    if os.path.exists(clip):
        return clip
    raw = clip + ".raw"
    linux([wsl_path(art["fmatv_host"]), "tx", *FM_ARGS, "--tone", f"{TONE:.4f}", "--frames", str(frames), "--iq", wsl_path(raw)])
    linux(["python3", wsl_path(art["make_clip"]), wsl_path(raw), wsl_path(clip), "30720000"])
    os.unlink(raw)
    return clip


# Full-profile FM ATV (NTSC, 6.5 MHz sound, the clip): 99.9 % of the power lies within -8.4 / +10.5 MHz of the
# carrier (measured 2026-11-28 by the fmatv-fpga-front session). A carrier must keep that inside a US amateur band.
FM_OCCUPIED_MHZ = (-8.4, 10.5)
AMATEUR_BANDS_MHZ = ((902.0, 928.0), (1240.0, 1300.0), (2390.0, 2450.0), (3300.0, 3500.0), (5650.0, 5925.0),
                     (10000.0, 10500.0))


def fm_in_band(freq_mhz):
    lo, hi = freq_mhz + FM_OCCUPIED_MHZ[0], freq_mhz + FM_OCCUPIED_MHZ[1]
    return any(b0 <= lo and hi <= b1 for b0, b1 in AMATEUR_BANDS_MHZ)


def fm_freq(c, a):
    """The FM cells' carrier: the cell's freq_mhz (matrix.json), else the bench channel."""
    return float(c.get("params", {}).get("freq_mhz", a.freq))


class FmPlay:
    """fmatv play of the clip on a board's TX for the duration of a with-block."""

    def __init__(self, b, art, clip, freq_mhz, atten, port, seconds=600):
        self.b, self.art, self.clip, self.freq, self.atten, self.port, self.seconds = b, art, clip, freq_mhz, atten, port, seconds

    def __enter__(self):
        b = self.b
        if not fm_in_band(self.freq):
            lo, hi = self.freq + FM_OCCUPIED_MHZ[0], self.freq + FM_OCCUPIED_MHZ[1]
            raise Fail(f"refusing FM ATV at {self.freq} MHz: it occupies {lo:.1f}-{hi:.1f} MHz, outside the amateur bands")
        st = tx_state(b.host, timeout=4)
        if st is not None and st.get("on_air"):
            raise Busy(f"{b.host}: DVB-T on air, not keying FM")
        if st is None and b.ssh("pidof dvbt_tx_daemon").strip():
            raise Busy(f"{b.host}: the DVB-T TX daemon runs but its status does not answer: not keying FM")
        other = foreign(b, "fmatv")
        if other:
            raise Skip(f"{b.host}: fmatv already running ({other[0]})")
        kill_ours(b, "fmatv")
        b.ssh(f"rm -f {BOARD_TMP}/clip.iq")
        need = os.path.getsize(self.clip) // (1 << 20) + 20
        if tmpfs_free_mb(b) < need:
            raise Skip(f"{b.host}: tmpfs has less than {need} MB free for the clip")
        scp_to(b, self.art["fmatv_arm"], f"{BOARD_TMP}/fmatv")
        scp_to(b, self.clip, f"{BOARD_TMP}/clip.iq")
        watch_check()                             # the uploads take seconds: a trip meanwhile means no launch
        # from the launch on, any failure (an SSH timeout, a trip that raced the launch) stops the playout and
        # removes the clip before the error propagates; __exit__ is not called for a failed __enter__
        try:
            b.ssh(f"chmod +x {BOARD_TMP}/fmatv; setsid nohup {BOARD_TMP}/fmatv play --iq {BOARD_TMP}/clip.iq "
                  f"--port {self.port} --freq {self.freq * 1e6:.0f} --gain {self.atten} --seconds {self.seconds} "
                  f"> {BOARD_TMP}/play.log 2>&1 < /dev/null &")
            time.sleep(3)
            watch_check()
            if not b.ssh("pidof fmatv").strip():
                raise Fail(f"fmatv play exited: {b.ssh(f'tail -3 {BOARD_TMP}/play.log')}")
        except BaseException:
            self.__exit__(None, None, None)
            raise
        print(f"  ....  {b.host}: FM ATV clip on TX{self.port} {self.freq} MHz {self.atten} dB", flush=True)
        return self

    def __exit__(self, *exc):
        b = self.b
        kill_ours(b, "fmatv")
        left = b.ssh(f'for p in $(pidof fmatv); do [ "$(readlink /proc/$p/exe)" = "{BOARD_TMP}/fmatv" ] && echo $p; done')
        if left.strip():                          # did not stop on SIGTERM: force it; SIGKILL skips fmatv's own mute
            b.ssh(f"kill -9 {left.split()[0]}")
            if hw_mute(b):
                print(f"  !!    {b.host}: fmatv play needed SIGKILL; AD9363 TX muted directly (-89 dB, TX LO off)", flush=True)
            else:
                halt(f"{b.host}: fmatv play needed SIGKILL and the AD9363 TX mute could not be confirmed")
        log(f"{b.host}: FM playout stopped: {b.ssh(f'tail -1 {BOARD_TMP}/play.log')}")
        b.ssh(f"rm -f {BOARD_TMP}/clip.iq")
        return False


NTSC_ROWS, NTSC_FPS = 240, 30000 / 1001
BARS = np.array([[191, 191, 191], [191, 191, 0], [0, 191, 191], [0, 191, 0], [191, 0, 191], [191, 0, 0], [0, 0, 191], [0, 0, 0]])


def iq_dbfs(path, n=2_000_000):
    """RMS level of a cs16 capture (middle n samples), dBFS: tells "no signal" from "signal, no decode"."""
    try:
        x = np.fromfile(path, "<i2")
        x = x[max(0, len(x) // 2 - n):len(x) // 2 + n].astype(float)
        return round(float(10 * np.log10(np.mean(x * x) / 32768.0 ** 2 + 1e-20)), 1)
    except (OSError, ValueError):
        return None


def fm_decode(a, art, iq, name):
    """Offline decode of a 30.72 MS/s capture: line lock, bar colours, tone."""
    ts = os.path.join(a.out, name + ".ts")
    for f in (ts, os.path.join(a.out, name + ".png")):     # never judge an earlier run's output
        if os.path.exists(f):
            os.unlink(f)
    m = {"iq_dbfs": iq_dbfs(iq)}
    r = linux([wsl_path(art["fmatv_host"]), "rx", *FM_ARGS, "--iq", wsl_path(iq), "--output", wsl_path(ts)], check=False, capture=True)
    # "fmatv rx: N frames, M active lines decoded": locked = at least half the active lines (fmatv's own
    # --status criterion, which needs > 1 s of IQ; a capture is shorter)
    hit = re.search(r"(\d+) frames, (\d+) active lines decoded", (r.stdout or "") + (r.stderr or ""))
    if r.returncode != 0 or not hit:
        raise Fail(f"fmatv rx failed (exit {r.returncode}): {((r.stderr or '') + (r.stdout or '')).strip()[-300:]}")
    frames, rows = int(hit.group(1)), int(hit.group(2))
    m |= {"frames": frames, "lines_per_s": round(rows / max(frames, 1) * NTSC_FPS),
         "line_fraction": round(rows / max(1, frames * NTSC_ROWS), 3), "locked": frames > 0 and rows >= 0.5 * NTSC_ROWS * frames}
    # a frame from the middle against fmatv's test pattern: 8 full-height 75 % bars (app/fmatv pattern()),
    # sampled away from the bar edges and the top / bottom lines
    at = f"{min(0.25, frames / NTSC_FPS / 2):.3f}"
    png = os.path.join(a.out, name + ".png")
    subprocess.run(["ffmpeg", "-v", "error", "-y", "-ss", at, "-i", ts, "-frames:v", "1", png], check=False)
    raw = subprocess.run(["ffmpeg", "-v", "error", "-ss", at, "-i", ts, "-frames:v", "1", "-vf", "scale=80:60",
                          "-pix_fmt", "rgb24", "-f", "rawvideo", "-"], capture_output=True).stdout
    if len(raw) == 80 * 60 * 3:
        img = np.frombuffer(raw, np.uint8).reshape(60, 80, 3).astype(float)
        bars = np.array([img[8:52, k * 10 + 3:k * 10 + 7].reshape(-1, 3).mean(0) for k in range(8)])
        m["bar_error"] = round(float(np.abs(bars - BARS).mean()), 1)
    pcm = subprocess.run(["ffmpeg", "-v", "error", "-i", ts, "-vn", "-ac", "1", "-ar", "48000", "-f", "s16le", "-"],
                         capture_output=True).stdout
    x = np.frombuffer(pcm[:len(pcm) // 2 * 2], "<i2").astype(float)[4800:]
    if len(x) > 4800:
        f = np.abs(np.fft.rfft(x * np.hanning(len(x)))) ** 2
        fr = np.fft.rfftfreq(len(x), 1 / 48000)
        m["tone_fraction"] = round(float(f[(fr > TONE - 20) & (fr < TONE + 20)].sum() / (f[fr > 20].sum() + 1e-20)), 4)
    return m


def fm_verdict(m):
    bad = []
    if not m.get("locked"):
        bad.append(f"no line lock ({m.get('line_fraction', 0):.0%} of the active lines)")
    if m.get("bar_error", 999) > 30:
        bad.append(f"bar colours off by {m.get('bar_error')}")
    if m.get("tone_fraction", 0) < 0.9:
        bad.append(f"test tone {m.get('tone_fraction', 0):.2f} of the sound")
    if bad:
        raise Fail("; ".join(bad) + (f" (IQ {m['iq_dbfs']} dBFS)" if "iq_dbfs" in m else ""), m)


# ---- drivers ------------------------------------------------------------------------------------------------
RTL_POWER = os.environ.get("RTL_POWER") or next((p for p in (r"C:\Program Files\PothosSDR\bin\rtl_power.exe",
                                                               "/usr/bin/rtl_power", "/usr/local/bin/rtl_power")
                                                    if os.path.exists(p)), "")


def rtl_spectrum(freq_mhz, bw_mhz, seconds=4, gain=20):
    """Independent spectrum check with an RTL-SDR (rtl_power): channel power, 99 % occupied bandwidth and the
    first-adjacent shoulder (mean PSD 0.5..1.5 MHz outside the channel edge, relative to the in-channel mean).
    None if no RTL-SDR / rtl_power."""
    if not RTL_POWER:
        return None
    span = max(6.0, bw_mhz * 2 + 4)
    out = os.path.join(tempfile.gettempdir(), f"rtl_{os.getpid()}.csv")
    cmd = [RTL_POWER, "-f", f"{freq_mhz - span / 2:.3f}M:{freq_mhz + span / 2:.3f}M:25k", "-i", "1", "-e", f"{seconds}s",
           "-g", str(gain), "-c", "0.2", out]
    try:
        subprocess.run(cmd, capture_output=True, timeout=seconds + 30)
        rows = [ln.split(",") for ln in open(out) if ln.count(",") > 6]
    except Exception:  # noqa: BLE001
        return None
    finally:
        if os.path.exists(out):
            os.unlink(out)
    acc = {}
    for r in rows:
        lo, step = float(r[2]), float(r[4])
        for i, v in enumerate(r[6:]):
            try:
                f = round((lo + (i + 0.5) * step) / 1e6, 4)
                acc.setdefault(f, []).append(10 ** (float(v) / 10))
            except ValueError:
                pass
    if not acc:
        return None
    fr = np.array(sorted(acc))
    p = np.array([np.mean(acc[f]) for f in fr])
    off = fr - freq_mhz
    inb = np.abs(off) <= bw_mhz / 2 * 0.9
    adj = (np.abs(off) >= bw_mhz / 2 + 0.5) & (np.abs(off) <= bw_mhz / 2 + 1.5)
    far = np.abs(off) >= span / 2 - 1.0
    c = np.cumsum(p * (np.abs(off) <= bw_mhz / 2 + 2)); c /= c[-1] or 1
    occ = fr[np.searchsorted(c, 0.995)] - fr[np.searchsorted(c, 0.005)]
    return {"rtl_inband_db": round(float(10 * np.log10(p[inb].mean())), 1),
            "rtl_shoulder_dbc": round(float(10 * np.log10(p[adj].mean() / p[inb].mean())), 1),
            "rtl_floor_dbc": round(float(10 * np.log10(p[far].mean() / p[inb].mean())), 1),
            "rtl_occupied_mhz": round(float(occ), 2)}


def parse_quality(out):
    """Metrics from board_test.py quality output."""
    m = {}
    pats = {
        "lock_s": r"RX lock after ([\d.]+) s",
        "ok_pkts": r"RX over \d+ s: (\d+) ok", "bad_pkts": r"RX over \d+ s: \d+ ok, (\d+) bad",
        "rs_fixes_per_s": r"(\d+) RS fixes/s", "rssi": r"RSSI ([\d.-]+)",
        "pre_vit_ber": r"pre-Viterbi BER ([\d.eE+-]+)", "snr_est_db": r"SNR est\. ([\d.-]+) dB",
        "pkts_per_s": r"lock / throughput: (\d+) packets/s", "expected_pps": r"against (\d+) expected",
        "mux_mbps": r"\(([\d.]+) Mbit/s mux\)",
        "latency_median_ms": r"median ([\d.]+) ms", "latency_p95_ms": r"p95 ([\d.]+) ms",
        "keyup_s": r"key-up under 1 s\s+\(([\d.]+) s\)", "unkey_s": r"unkey under 0\.5 s[^(]*\(([\d.]+) s\)",
        "checks": r"== (\d+/\d+) checks passed",
    }
    for k, pat in pats.items():
        hit = re.search(pat, out)
        if hit:
            v = hit.group(1)
            try:
                m[k] = v if k == "checks" else (float(v) if "." in v or "e" in v.lower() else int(v))
            except ValueError:
                m[k] = v
    if "ok_pkts" in m:
        m["bad_pct"] = round(100.0 * m.get("bad_pkts", 0) / max(1, m["ok_pkts"] + m.get("bad_pkts", 0)), 4)
    m["failed_checks"] = [ln.split("FAIL", 1)[1].strip()[:120] for ln in out.splitlines() if ln.strip().startswith("FAIL")]
    return m


class IqGain:
    """--iq-gain for a cell: set the transmitter's FPGA IQ gain (dB) for the duration, then put the board's
    own value back. None = leave the board's setting."""

    def __init__(self, boards, host, db):
        self.b, self.db, self.old = next((x for x in boards.values() if x.host == host), None), db, None

    def __enter__(self):
        if self.db is not None and self.b:
            self.old = (self.b.tx_status() or {}).get("iq_gain_db")
            self.b.http(8089, "/api/tx/iq_gain", {"iq_gain_db": self.db})
        return self

    def __exit__(self, *exc):
        if self.old is not None:
            self.b.http(8089, "/api/tx/iq_gain", {"iq_gain_db": self.old})
        return False


def run_cancellable(cmd, env, tx_host, boards, limit_s=300):
    """Run a keying child (board_test.py) while honouring the air watch: on a trip the child's transmitter is
    put under the daemon's RF inhibit at once (API + /tmp/dvbt_tx_inhibit), so neither this phase nor a later
    one (latency probe, safety test) can key it; the child then finishes its own cleanup, after which the
    inhibit is cleared and the operator's TX settings are put back."""
    b = next((x for x in boards.values() if x.host == tx_host), None)
    tx0 = tx_state(tx_host, timeout=4) or {}
    proc = subprocess.Popen(cmd, cwd=R, stdin=subprocess.DEVNULL, env=env, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)
    lines = []
    reader = threading.Thread(target=lambda: lines.extend(proc.stdout), daemon=True)
    reader.start()
    t0, inhibited = time.time(), False
    while proc.poll() is None and time.time() - t0 < limit_s:
        if WATCH and WATCH.tripped and not inhibited and b:
            b.http(8089, "/api/tx/inhibit", {"inhibit": True})
            b.ssh("touch /tmp/dvbt_tx_inhibit")
            inhibited = True
            print(f"  !!    {tx_host}: air watch tripped during the cell: TX inhibited", flush=True)
        time.sleep(0.2)
    try:
        proc.wait(timeout=120 if inhibited else 1)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=10)
        if b and not bt.make_safe(b) and not hw_mute(b):
            halt(f"{tx_host}: board_test was killed and the TX mute could not be confirmed")
    reader.join(timeout=5)
    if inhibited and b:
        st = tx_state(tx_host, timeout=4) or {}
        if st.get("on_air") or not hw_mute(b):
            halt(f"{tx_host}: still on air under inhibit")
        else:
            b.ssh("rm -f /tmp/dvbt_tx_inhibit")
            b.http(8089, "/api/tx/inhibit", {"inhibit": False})
            if tx0:
                restore_tx(b, tx0)
    return types.SimpleNamespace(stdout="".join(lines), returncode=proc.returncode if proc.returncode is not None else -9)


def drv_dvbt_tx(c, a, art, boards):
    """board_test.py tx on one TX mode, for modes no bench receiver decodes (16/64-QAM: the LibreSDR's RX core is
    QPSK-only): symbols flowing at the mode's rate, no FPGA underruns, header / sequence errors or DAC clips,
    STOP and the out-of-band inhibit mute. Bench level only."""
    p = c.get("params", {})
    tx = a.libre if p.get("self") else a.pluto
    bw, fec, mod = int(p.get("bw_mhz", 2)), p.get("fec", "2/3"), p.get("modulation", "QPSK")
    cmd = [PY, os.path.join(R, "tools", "board_test.py"), tx, "tx", "--dummy-loads", "--rf-port", str(a.rf_port),
           "--freq", str(a.freq), "--atten", str(a.atten), "--seconds", str(a.seconds), "--modulation", mod,
           "--bw", str(bw), "--fec", fec]
    if os.environ.get("DVBT_USER"):
        cmd += ["--user", os.environ["DVBT_USER"]]
    if WATCH:
        WATCH.ours[tx] = (a.freq, a.rf_port)
    env = {k: v for k, v in os.environ.items() if k != "SDR_SSH_PASS"}
    with IqGain(boards, tx, a.iq_gain):
        r = run_cancellable(cmd, env, tx, boards)
    if WATCH:
        WATCH.ours.pop(tx, None)
    sys.stdout.write(r.stdout[-2500:])
    m = {"atten_db": a.atten, "iq_gain_db": a.iq_gain, "exit": r.returncode, "checks": (re.search(r"== (\d+/\d+) checks passed", r.stdout) or [None, None])[1],
         "failed_checks": [ln.split("FAIL", 1)[1].strip()[:120] for ln in r.stdout.splitlines() if ln.strip().startswith("FAIL")]}
    hit = re.search(r"symbols flowing over \d+ s\s+\(\+(\d+) \(expect ~(\d+)\)", r.stdout)
    if hit:
        m["symbols"], m["expected_symbols"] = int(hit.group(1)), int(hit.group(2))
    for k, pat in (("underruns", r"no FPGA underruns\s+\(\+(\d+)\)"), ("clips", r"no DAC clips\s+\(\+(\d+)")):
        h = re.search(pat, r.stdout)
        if h:
            m[k] = int(h.group(1))
    if r.returncode == 2:
        raise Busy("board_test: the transmitter was on air")
    watch_check()
    if r.returncode != 0:
        raise Fail("board_test tx: " + "; ".join(m["failed_checks"][:3]), m)
    return m


def drv_dvbt_link(c, a, art, boards):
    """board_test.py quality on one TX mode, from the bench level up an attenuation ladder until it passes
    (params.ladder, default [bench]); the RTL-SDR (if present) sweeps the channel while it is keyed."""
    p = c.get("params", {})
    tx = a.libre if p.get("self") else a.pluto
    bw, fec, mod = int(p.get("bw_mhz", 2)), p.get("fec", "2/3"), p.get("modulation", "QPSK")
    ladder = [x for x in p.get("ladder", [a.atten]) if x <= a.atten_max]
    tries, m = [], {}
    for att in ladder:
        cmd = [PY, os.path.join(R, "tools", "board_test.py"), tx, "quality", "--dummy-loads", "--rf-port", str(a.rf_port),
               "--freq", str(a.freq), "--atten", str(att), "--seconds", str(a.seconds), "--modulation", mod,
               "--bw", str(bw), "--fec", fec]
        if not p.get("self"):
            cmd += ["--rx-host", a.libre]
        if os.environ.get("DVBT_USER"):
            cmd += ["--user", os.environ["DVBT_USER"]]
        if WATCH:
            WATCH.ours[tx] = (a.freq, a.rf_port)   # board_test keys it; the watch checks port / frequency
        env = {k: v for k, v in os.environ.items() if k != "SDR_SSH_PASS"}
        rtl = {}

        def sweep():
            # wait for the test card to be on air (key-up comes after board_test's health checks), then sweep
            t0 = time.time()
            while time.time() - t0 < 30:
                st = tx_state(tx)
                if st and st.get("on_air"):
                    time.sleep(1.0)
                    rtl.update(rtl_spectrum(a.freq, bw) or {})
                    return
                time.sleep(0.3)
        th = threading.Thread(target=sweep, daemon=True)
        th.start()
        with IqGain(boards, tx, a.iq_gain):
            r = run_cancellable(cmd, env, tx, boards)
        th.join(timeout=40)
        if WATCH:
            WATCH.ours.pop(tx, None)
        sys.stdout.write(r.stdout[-3000:])
        m = parse_quality(r.stdout) | rtl | {"atten_db": att, "exit": r.returncode}
        tries.append({k: m.get(k) for k in ("atten_db", "exit", "bad_pct", "pkts_per_s", "lock_s", "failed_checks")})
        if r.returncode == 2:
            raise Busy("board_test: the transmitter was on air")
        watch_check()
        if r.returncode == 0:
            break
    m["tries"] = tries
    if m.get("exit") != 0:
        raise Fail(f"board_test quality failed at every level {ladder}: " + "; ".join(m.get("failed_checks", [])[:3]), m)
    return m


def key_dvbt(b, freq, bw, fec="1/2"):
    """Key the DVB-T test pattern on the bench channel, TX port PORT at ATTEN (TxGuard puts it back)."""
    bt.TX_FREQ, bt.TX_BW, bt.TX_FEC, bt.TX_ATTEN, bt.RF_PORT = freq, bw, fec, ATTEN, PORT
    if WATCH:
        WATCH.ours[b.host] = (freq, PORT)
    st = bt.key_up(b)
    if st.get("on_air") and (st.get("rf_port") != PORT or abs(float(st.get("freq_mhz", 0)) - freq) > 0.01):
        bt.make_safe(b)
        raise Fail(f"{b.host}: keyed on TX{st.get('rf_port')} {st.get('freq_mhz')} MHz instead of TX{PORT} {freq} MHz: unkeyed")
    if not st.get("on_air"):
        raise Fail(f"{b.host}: DVB-T did not key ({st.get('summary', '')})")
    return st


def drv_dvbt_iq_pc(c, a, art, boards):
    p, pluto, libre = c.get("params", {}), boards["pluto"], boards["libre"]
    bw = p.get("bw_mhz", 6)
    cap = os.path.join(a.out, c["id"] + ".cs16")
    with RxModed(pluto, art) as rxm, TxGuard(libre):
        rxm.config({"mode": "dvbt_iq", "freq_mhz": a.freq, "bw_mhz": bw, "rf_port": a.rf_port})
        s = wait_status(rxm.status, lambda s: s.get("rx_mode") == "dvbt_iq" and s.get("freq_hz") == a.freq * 1e6, 10,
                        "rx_mode dvbt_iq on the bench channel")
        iq = s.get("iq", {})
        for k, want in (("port", 30431), ("fs_hz", 6857143), ("format", "cs16"), ("channel", a.rf_port)):
            if iq.get(k) != want:
                raise Fail(f"status iq.{k} = {iq.get(k)}, expected {want}")
        if s.get("bw_hz") != bw * 1e6:
            raise Fail(f"status bw_hz {s.get('bw_hz')}")
        key_dvbt(libre, a.freq, bw)
        time.sleep(2)
        r = linux([wsl_path(art["iiod_capture"]), a.pluto, str(iq["channel"]), str(int(3 * 6857143)), wsl_path(cap)],
                  check=False, timeout=120)
        if r.returncode != 0:
            raise Fail(f"iiod_capture exit {r.returncode}")
        s2 = rxm.status()
        watch_check()
    m = {"iq_dbfs": iq_dbfs(cap)} | dvbt_iq_decode(a, art, cap, c["id"], bw)
    m.update({"rx_mode_during_tx": s2.get("rx_mode"), "iq_fs_hz": iq.get("fs_hz")})
    os.unlink(cap)
    if s2.get("rx_mode") != "dvbt_iq":
        raise Fail(f"rx_mode changed to {s2.get('rx_mode')} while the PC read IQ")
    dvbt_iq_verdict(m)
    return m


def dvbt_iq_decode(a, art, cap, name, bw):
    """The app's PC side of dvbt_iq: cs16 IQ at 6.857 MS/s -> pl_demod_live -> dvbt_rx_daemon -i -> TS."""
    soft, ts = os.path.join(a.out, name + ".s8"), os.path.join(a.out, name + ".ts")
    for f in (soft, ts):                   # never judge an earlier run's output
        if os.path.exists(f):
            os.unlink(f)
    r = linux([wsl_path(art["pl_demod_live"]), "-i", wsl_path(cap), "-o", wsl_path(soft), "-g", "0", "-d", "3" if bw == 2 else "1"],
              check=False, capture=True, timeout=300)
    locked = "LOCKED" in (r.stdout or "") + (r.stderr or "")
    if r.returncode != 0:
        raise Fail(f"pl_demod_live exit {r.returncode}: {(r.stderr or '').strip()[-200:]}")
    r = linux([wsl_path(art["rx_daemon_host"]), "-i", wsl_path(soft), "-o", wsl_path(ts), "-r", "1/2", "-g", "0"],
              check=False, capture=True, timeout=300)
    if os.path.exists(soft):
        os.unlink(soft)
    if r.returncode != 0:
        raise Fail(f"dvbt_rx_daemon -i exit {r.returncode}: {(r.stderr or '').strip()[-200:]}")
    data = open(ts, "rb").read() if os.path.exists(ts) else b""
    n = len(data) // 188
    good = sum(1 for k in range(n) if data[188 * k] == 0x47 and not data[188 * k + 1] & 0x80)
    return {"demod_locked": locked, "ts_packets": n, "good_packets": good, "good_pct": round(100 * good / max(1, n), 2)}


def dvbt_iq_verdict(m, min_packets=1000):
    if m["ts_packets"] < min_packets or m["good_packets"] < 0.99 * m["ts_packets"]:
        raise Fail(f"TS from IQ: {m['good_packets']}/{m['ts_packets']} good packets (demod {'locked' if m['demod_locked'] else 'no lock'}"
                   + (f", IQ {m['iq_dbfs']} dBFS)" if "iq_dbfs" in m else ")"), m)


def drv_detect(c, a, art, boards):
    sig, pluto, libre = c["params"]["signal"], boards["pluto"], boards["libre"]
    f = fm_freq(c, a) if sig == "fm" else a.freq
    with RxModed(pluto, art) as rxm:
        rxm.config({"mode": "auto", "freq_mhz": f, "bw_mhz": 6, "rf_port": a.rf_port})
        s0 = wait_status(rxm.status, lambda s: s.get("freq_hz") == f * 1e6, 10, "retune")
        if sig == "dvbt":
            with TxGuard(libre):
                key_dvbt(libre, a.freq, 6)
                s = wait_status(rxm.status, lambda s: s.get("detect", {}).get("verdict") == "ofdm" and 0 <= s["detect"]["age_s"] < 6,
                                20, "detector verdict ofdm")
                if s.get("rx_mode") != "dvbt_iq":
                    raise Fail(f"rx_mode {s.get('rx_mode')} on DVB-T")
                return {"verdict": "ofdm", "cp_metric": s["detect"]["cp_metric"], "cp_gi": s["detect"]["cp_gi"],
                        "power_dbfs": s["detect"]["power_dbfs"], "rx_mode": s["rx_mode"]}
        clip = fm_clip(a, art)
        with DaemonSwap(libre, "dvbt_tx_daemon", art["tx_daemon_arm"]), DaemonSwap(libre, "dvbt_rx_daemon", art["rx_daemon_arm"]), \
                FmPlay(libre, art, clip, f, ATTEN, PORT):
            s = wait_status(rxm.status, lambda s: s.get("rx_mode") == "fm_atv", 25, "rx_mode fm_atv")
            if s["mode_seq"] <= s0.get("mode_seq", 0):
                raise Fail("mode_seq did not move")
            s = wait_status(rxm.status, lambda s: s.get("fm_atv", {}).get("locked"), 15, "FM ATV lock on the Pluto+")
            return {"rx_mode": "fm_atv", "line_corr": s["detect"]["line_corr"], "mode_seq": s["mode_seq"],
                    "lines_per_s": s["fm_atv"]["lines_per_s"]}


def drv_fm_link(c, a, art, boards):
    tx_name, rx_name = c["tx"].split("/")[0], c["rx"].split("/")[0]
    txb, rxb = boards[tx_name], boards[rx_name]
    f = fm_freq(c, a)
    clip = fm_clip(a, art)
    cap_local = os.path.join(a.out, c["id"] + ".iq")
    other = foreign(rxb, "fmatv")
    if other:
        raise Skip(f"{rxb.host}: fmatv already running ({other[0]})")
    swaps = []
    for b in (txb, rxb):
        for n, k in (("dvbt_tx_daemon", "tx_daemon_arm"), ("dvbt_rx_daemon", "rx_daemon_arm")):
            if b.ssh(f"pidof {n}").strip():
                swaps.append(DaemonSwap(b, n, art[k]))
    entered = []
    try:
        for s in swaps:
            entered.append(s.__enter__())
        with FmPlay(txb, art, clip, f, ATTEN, PORT):
            need = int(CAPTURE_S * 30.72e6 * 4) // (1 << 20) + 10
            if tmpfs_free_mb(rxb) < need:
                raise Skip(f"{rxb.host}: tmpfs has less than {need} MB free for the capture")
            scp_to(rxb, art["fmatv_arm"], f"{BOARD_TMP}/fmatv")
            out = rxb.ssh(f"chmod +x {BOARD_TMP}/fmatv; {BOARD_TMP}/fmatv capture --iq {BOARD_TMP}/cap.iq --port {PORT} "
                          f"--freq {f * 1e6:.0f} --seconds {CAPTURE_S} --skip 0.3 2>&1 | tail -2", timeout=60)
            log(out.strip())
            watch_check()
            try:
                scp_from(rxb, f"{BOARD_TMP}/cap.iq", cap_local)
            finally:
                rxb.ssh(f"rm -f {BOARD_TMP}/cap.iq")
    finally:
        for s in reversed(entered):
            s.__exit__(None, None, None)
    m = fm_decode(a, art, cap_local, c["id"])
    fm_verdict(m)                   # a failed capture stays in --out for a look
    os.unlink(cap_local)
    return m


def drv_arbitration(c, a, art, boards):
    pluto, m = boards["pluto"], {}
    with DaemonSwap(pluto, "dvbt_tx_daemon", art["tx_daemon_arm"]), TxGuard(pluto) as g, RxModed(pluto, art) as rxm:
        # arm DVB-T on the bench channel with auto-key, no input yet
        body = {"freq_mhz": a.freq, "bw_mhz": 2, "fec_rate": "1/2", "modulation": "QPSK", "gi_sel": 0, "atten_db": ATTEN,
                "rf_port": PORT, "source": "udp", "auto_key": True}
        code, r = pluto.http(8089, "/api/tx/start", body)
        if code != 200:
            raise Fail(f"arm TX: HTTP {code} {r}")
        rxm.config({"mode": "fm_atv", "freq_mhz": a.freq, "rf_port": a.rf_port})
        wait_status(rxm.status, lambda s: s.get("fm_atv", {}).get("running"), 15, "fmatv receiving")
        if pluto.tx_status().get("on_air"):
            raise Busy(f"{pluto.host}: DVB-T keyed before the cell fed it (someone else's stream on UDP)")
        udp = int(g.tx0.get("udp_port") or 5000)
        WATCH.ours[pluto.host] = (a.freq, PORT)
        feeder = subprocess.Popen(["ffmpeg", "-hide_banner", "-loglevel", "error", "-re", "-f", "lavfi", "-i",
                                   "testsrc=size=320x240:rate=25", "-t", "40", "-c:v", "mpeg2video", "-b:v", "800k",
                                   "-f", "mpegts", f"udp://{a.pluto}:{udp}?pkt_size=1316"], stdin=subprocess.DEVNULL)
        try:
            s = wait_status(rxm.status, lambda s: s.get("rx_paused_for_tx"), 20, "rx_paused_for_tx")
            if s.get("rx_mode") != "fm_atv":
                raise Fail(f"rx_mode changed to {s.get('rx_mode')} while paused")
            st = wait_status(pluto.tx_status, lambda s: s.get("on_air"), 20, "DVB-T TX on air")
            # the board's own view at key-up: fmatv processes and the radio claims (sw/dvbt_radio.h)
            at_key = pluto.ssh("echo fmatv: $(pidof fmatv); for f in /tmp/dvbt_radio/*.claim /tmp/dvbt_radio/*.yielded; do "
                               "[ -e $f ] && echo $(basename $f): $(cat $f); done; true")
            m["at_key"] = at_key
            held = re.search(r"rx\.claim: (\d+) fmatv \d+ 1", at_key)
            if held and re.search(rf"fmatv:.*\b{held.group(1)}\b", at_key):
                m["rxmoded_log"] = pluto.ssh(f"tail -8 {BOARD_TMP}/rxmoded.log")
                raise Fail(f"DVB-T keyed while fmatv (pid {held.group(1)}) still held the radio exclusively: {at_key}", m)
            if st.get("rf_port") != PORT or abs(float(st.get("freq_mhz", 0)) - a.freq) > 0.01:
                bt.make_safe(pluto)
                raise Fail(f"keyed on TX{st.get('rf_port')} {st.get('freq_mhz')} MHz: unkeyed", m)
            # rxmoded raises rx_paused_for_tx first and stops fmatv after (SIGTERM, up to 3 s, then SIGKILL)
            try:
                wait_status(rxm.status, lambda s: not s.get("fm_atv", {}).get("running"), 4, "fmatv stopped")
            except Fail:
                m["rxmoded_log"] = pluto.ssh(f"tail -8 {BOARD_TMP}/rxmoded.log")
                raise Fail(f"fmatv still running 4 s after DVB-T keyed; at key-up: {at_key}", m)
            m["rxmoded_log"] = pluto.ssh(f"tail -6 {BOARD_TMP}/rxmoded.log")
        finally:
            feeder.terminate()
            feeder.wait(timeout=10)
        wait_status(pluto.tx_status, lambda s: not s.get("on_air"), 30, "TX unkey after the input stops")
        WATCH.ours.pop(pluto.host, None)
        s = wait_status(rxm.status, lambda s: not s.get("rx_paused_for_tx") and s.get("fm_atv", {}).get("running"), 20,
                        "FM ATV receive resumed")
        return m | {"paused_then_resumed": True, "mode_seq": s.get("mode_seq")}


def drv_fm_rc832(c, a, art, boards):
    libre, p = boards["libre"], c["params"]
    clip = fm_clip(a, art)
    js = os.path.join(a.out, c["id"] + ".json")
    eq = a.equipment["rc832"]
    with DaemonSwap(libre, "dvbt_tx_daemon", art["tx_daemon_arm"]), DaemonSwap(libre, "dvbt_rx_daemon", art["rx_daemon_arm"]), \
            FmPlay(libre, art, clip, p["freq_mhz"], p["atten_db"], PORT):
        time.sleep(3)
        subprocess.run([PY, os.path.join(R, "tools", "fpv_capture_check.py"), "--capture", "30", "--out",
                        os.path.join(a.out, c["id"] + ".mkv"), "--video", eq["video"], "--audio", eq["audio"],
                        "--tone", f"{TONE:.4f}", "--json", js], check=True, stdin=subprocess.DEVNULL)
        watch_check()
    m = json.load(open(js))
    v = m["video"]
    if v["no_signal_pct"] > 2 or v["steady_pct"] < 99 or v["jumps_per_min"] > 4:
        raise Fail(f"picture: no signal {v['no_signal_pct']} %, steady {v['steady_pct']} %, {v['jumps_per_min']} jumps/min", m)
    return m    # sound is reported (m["audio"]), not judged: the RC832's audio path is still under investigation


DRIVERS = {"dvbt_link": drv_dvbt_link, "dvbt_tx": drv_dvbt_tx, "dvbt_iq_pc": drv_dvbt_iq_pc, "detect": drv_detect, "fm_link": drv_fm_link,
           "arbitration": drv_arbitration, "fm_rc832": drv_fm_rc832}
ATTEN, PORT = -30.0, 2


def preflight(host):
    """Read-only board state for --plan: SSH key auth, TX state, :8088 receiver, tmpfs, running fmatv."""
    st = {"host": host, "ssh": False}
    b = bench.board(host)             # logged in when access control is on
    tx = bench.on_air(host)
    st["on_air"] = tx
    try:
        st["armed"] = b.tx_status().get("armed")
        code, rx = b.http(8088, "/api/status", timeout=3)
        st["rx"] = (rx.get("receiver") or rx.get("arch") or "?") if code == 200 else None
    except Exception:  # noqa: BLE001
        st["rx"] = None
    r = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=6", f"root@{host}",
                        "df -m /tmp | tail -1 | awk '{print $4}'; for p in $(pidof fmatv); do readlink /proc/$p/exe; done"],
                       capture_output=True, text=True, timeout=20)
    if r.returncode == 0:
        lines = r.stdout.split()
        st.update(ssh=True, tmpfs_free_mb=int(lines[0]) if lines else 0,
                  fmatv_foreign=[x for x in lines[1:] if x != f"{BOARD_TMP}/fmatv"])
    return st


def plan_check(c, a, pre):
    """Why a cell would SKIP / BUSY on the boards as they are now (the drivers check the same at run time)."""
    clip_mb = int(CLIP_FRAMES * 1001 / 30000 * 30.72e6 * 4) // (1 << 20) + 20
    cap_mb = int(CAPTURE_S * 30.72e6 * 4) // (1 << 20) + 10
    need = {}                                            # board -> tmpfs MB
    tx_b, rx_b = c["tx"].split("/")[0], c["rx"].split("/")[0]
    fm = c["driver"] in ("fm_link", "fm_rc832") or (c["driver"] == "detect" and c["params"]["signal"] == "fm")
    if fm:
        need[tx_b] = clip_mb
    if c["driver"] == "fm_link":
        need[rx_b] = need.get(rx_b, 0) + cap_mb
    for n in c.get("needs", []):
        s = pre.get(n)
        if not s:
            continue
        if not s["ssh"]:
            return "SKIP", f"{n}: SSH key auth failed"
        if n in need and s.get("tmpfs_free_mb", 0) < need[n]:
            return "SKIP", f"{n}: tmpfs {s['tmpfs_free_mb']} MB free, the cell needs {need[n]} MB"
        if (n in need or (n == "pluto" and c["driver"] in ("detect", "dvbt_iq_pc", "arbitration"))) and s.get("fmatv_foreign"):
            return "SKIP", f"{n}: fmatv already running ({s['fmatv_foreign'][0]})"
        if n == "pluto" and c["driver"] in ("detect", "dvbt_iq_pc", "arbitration") and s.get("rx") not in (None, "rxmoded"):
            return "SKIP", f"pluto:8088 is another receiver ({s['rx']})"
    if any(pre[n].get("on_air") for n in c.get("needs", []) if n in pre):
        return "WAIT", "a transmitter is on air now: the idle gate would wait for it"
    return None, None


ARTIFACT_FILES = {"fmatv_arm": "fmatv_arm", "fmatv_host": "fmatv", "make_clip": "make_clip.py", "rxmoded_arm": "dvbt_rxmoded_arm",
                  "tx_daemon_arm": "dvbt_tx_daemon_arm", "rx_daemon_arm": "dvbt_rx_daemon_arm", "pl_demod_live": "pl_demod_live",
                  "rx_daemon_host": "dvbt_rx_daemon", "iiod_capture": "iiod_capture"}


def main():
    global ATTEN, PORT, WATCH
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--pluto", default=os.environ.get("BENCH_PLUTO_HOST"))
    ap.add_argument("--libre", default=os.environ.get("BENCH_LIBRE_HOST"))
    ap.add_argument("--matrix", default=os.path.join(R, "scripts", "ci", "matrix.json"))
    ap.add_argument("--cells", default="*", help="comma-separated id patterns (fnmatch)")
    ap.add_argument("--tags", default="", help="only cells with one of these tags")
    ap.add_argument("--artifacts", default=os.environ.get("BENCH_ARTIFACTS", ""),
                    help="dir from scripts/ci/stage_artifacts.py (fmatv_arm, fmatv, make_clip.py, dvbt_*_arm, pl_demod_live, ...)")
    ap.add_argument("--allow", default="", help="comma-separated approvals for this run, e.g. outdoor_5g")
    ap.add_argument("--plan", action="store_true", help="show what would run and why, key nothing")
    ap.add_argument("--freq", type=float, default=None, help="bench channel MHz (matrix.json bench.freq_mhz)")
    ap.add_argument("--atten", type=float, default=None)
    ap.add_argument("--seconds", type=int, default=20)
    ap.add_argument("--iq-gain", type=float, help="DVB-T cells: TX FPGA IQ gain in dB for the run (default: the board's own)")
    ap.add_argument("--idle-s", type=int, default=120)
    ap.add_argument("--wait-min", type=float, default=10)
    ap.add_argument("--out", default=os.environ.get("RUNNER_TEMP") and os.path.join(os.environ["RUNNER_TEMP"], "matrix")
                    or os.path.join(R, "bench_out", "matrix"))
    a = ap.parse_args()
    M = json.load(open(a.matrix))
    a.freq = a.freq or M["bench"]["freq_mhz"]
    a.atten = a.atten if a.atten is not None else M["bench"]["atten_db"]
    a.rf_port = M["bench"]["rf_port"]
    a.equipment = M["equipment"]
    ATTEN, PORT = a.atten, a.rf_port
    os.makedirs(a.out, exist_ok=True)
    pats = [p.strip() for p in a.cells.split(",") if p.strip()]
    tags = {t.strip() for t in a.tags.split(",") if t.strip()}
    allow = {x.strip() for x in a.allow.split(",") if x.strip()}
    if a.atten > M["bench"]["atten_db"] and "bench_power" not in allow:
        sys.exit(f"--atten {a.atten} dB is above the bench's {M['bench']['atten_db']} dB: needs --allow bench_power for this run")
    for c in M["cells"]:                      # FM carriers come from the cells (fm_in_band guards them at playout too)
        if "freq_mhz" in c.get("params", {}) and c["driver"] in ("fm_link", "detect", "fm_rc832") and not fm_in_band(c["params"]["freq_mhz"]):
            sys.exit(f"matrix.json: {c['id']} FM ATV at {c['params']['freq_mhz']} MHz would leave the amateur band")
    # DVB-T cells step up an attenuation ladder until they pass; above the bench level only with bench_power
    a.atten_max = 0.0 if "bench_power" in allow else a.atten
    if a.freq not in (906.0, 921.0) and "bench_freq" not in allow:
        sys.exit(f"--freq {a.freq} MHz is not a bench channel (906 / 921): needs --allow bench_freq for this run")
    cells = [c for c in M["cells"] if any(fnmatch.fnmatch(c["id"], p) for p in pats) and (not tags or tags & set(c.get("tags", [])))]

    art = {k: os.path.join(a.artifacts, v) for k, v in ARTIFACT_FILES.items()} if a.artifacts else {}
    have_art = {k for k, p in art.items() if os.path.isfile(p)}
    manifest = {}
    if a.artifacts and os.path.isfile(os.path.join(a.artifacts, "manifest.json")):
        manifest = json.load(open(os.path.join(a.artifacts, "manifest.json")))
    a.no_dvbt_tx = set()
    eq = probe(M["equipment"], a)
    print("Equipment:")
    for n, (ok, d) in eq.items():
        print(f"  {'yes' if ok else 'no ':3s} {n:7s} {d}")
    print(f"Artifacts: {', '.join(sorted(have_art)) or 'none'}" + (f" (from {a.artifacts})" if a.artifacts else " (--artifacts not given)")
          + (f", {manifest.get('ref')} @ {manifest.get('commit', '')[:10]}" if manifest else ""))
    print(f"Bench: {a.freq} MHz, {a.atten} dB, TX{a.rf_port}/RX{a.rf_port}" + (f"; approvals: {', '.join(sorted(allow))}" if allow else ""))

    pre = {}
    if a.plan:
        for n, h in (("pluto", a.pluto), ("libre", a.libre)):
            if h and eq.get(n, (False,))[0]:
                pre[n] = preflight(h)
                s = pre[n]
                print(f"  {n}: SSH key auth {'ok' if s['ssh'] else 'FAILED'}, TX {'ON AIR' if s['on_air'] else 'off air'}"
                      f"{' (armed)' if s.get('armed') else ''}, :8088 {s.get('rx') or 'none'}, tmpfs {s.get('tmpfs_free_mb', '?')} MB free"
                      + (f", fmatv running: {', '.join(s['fmatv_foreign'])}" if s.get("fmatv_foreign") else ""))
    results, keyed_ok, boards = [], None, {}
    for c in cells:
        if HALT:
            results.append({"id": c["id"], "tx": c["tx"], "rx": c["rx"], "status": "SKIP", "reason": f"matrix halted: {HALT}",
                            "seconds": 0, "metrics": {}})
            continue
        r = {"id": c["id"], "tx": c["tx"], "rx": c["rx"], "status": "", "reason": "", "seconds": 0, "metrics": {}}
        results.append(r)
        missing_eq = [n for n in c.get("needs", []) if not eq.get(n, (False,))[0]]
        missing_art = [x for x in c.get("artifacts", []) if x not in have_art]
        if c["driver"] == "pending":
            r.update(status="PENDING", reason=c.get("reason", "") + (f" (not attached now: {', '.join(missing_eq)})" if missing_eq else ""))
        elif missing_eq:
            r.update(status="SKIP", reason="not attached / not answering: " + ", ".join(missing_eq))
        elif {c["tx"].split("/")[0]} & a.no_dvbt_tx and c["tx"].split("/")[1].startswith("dvbt"):
            r.update(status="SKIP", reason=f"{c['tx'].split('/')[0]} has no DVB-T TX daemon (runs another image)")
        elif missing_art:
            r.update(status="SKIP", reason="artifacts missing: " + ", ".join(missing_art))
        elif c.get("approval") and c["approval"] not in allow:
            r.update(status="SKIP", reason=f"needs --allow {c['approval']}")
        elif a.plan and plan_check(c, a, pre)[0]:
            st, why = plan_check(c, a, pre)
            r.update(status=st, reason=why)
        elif a.plan:
            p = c.get("params", {})
            where = f"{p.get('freq_mhz', a.freq)} MHz {p.get('atten_db', a.atten)} dB"
            r.update(status="WOULD RUN", reason=f"{c['driver']}, {where}" + (f", approved: {c['approval']}" if c.get("approval") else ""))
        if r["status"]:
            continue
        if keyed_ok is None:
            hosts = [h for n, h in (("pluto", a.pluto), ("libre", a.libre)) if h and n not in a.no_dvbt_tx]
            keyed_ok = bench.wait_idle(hosts, a.idle_s, a.wait_min)
        if not keyed_ok:
            r.update(status="BUSY", reason="a transmitter stayed on air: nothing keyed")
            continue
        print(f"\n################ {c['id']}: {c['tx']} -> {c['rx']} ################", flush=True)
        t0 = time.time()
        try:
            for n in ("pluto", "libre"):
                if n in c.get("needs", []) and n not in boards:
                    boards[n] = board(a.pluto if n == "pluto" else a.libre, tx_api=n not in a.no_dvbt_tx)
            for n, h in (("pluto", a.pluto), ("libre", a.libre)):
                if h and n not in a.no_dvbt_tx:
                    st = tx_state(h, timeout=4)
                    if st is None or st.get("on_air"):
                        raise Busy(f"{h}: " + ("TX status not answering" if st is None else "a transmitter went on air"))
            with AirWatch([h for n, h in (("pluto", a.pluto), ("libre", a.libre)) if h and n not in a.no_dvbt_tx], boards) as WATCH:
                try:
                    m = DRIVERS[c["driver"]](c, a, art, boards)
                except Exception:
                    if WATCH.tripped:
                        WATCH.check()
                    raise
                WATCH.check()
            r.update(status="PASS", metrics=m or {})
        except Busy as e:
            r.update(status="BUSY", reason=str(e))
        except Skip as e:
            r.update(status="SKIP", reason=str(e))
        except Fail as e:
            r.update(status="FAIL", reason=str(e), metrics=e.metrics)
        except Exception as e:  # noqa: BLE001 - one broken cell must not stop the matrix
            traceback.print_exc()
            r.update(status="ERROR", reason=f"{type(e).__name__}: {e}")
        WATCH = None
        r["seconds"] = round(time.time() - t0)
        print(f"  ==>  {r['status']} {r['reason']}", flush=True)
        with open(os.path.join(a.out, c["id"] + ".result.json"), "w") as f:
            json.dump(r, f, indent=1)

    for b in boards.values():
        try:
            # the cells' binaries and files; nothing of ours may still run from there
            b.ssh(f"for n in fmatv dvbt_rxmoded dvbt_tx_daemon dvbt_rx_daemon; do for p in $(pidof $n); do "
                  f"[ \"$(readlink /proc/$p/exe)\" = {BOARD_TMP}/$n ] && exit 0; done; done; rm -rf {BOARD_TMP}")
            b.close()
        except Exception:  # noqa: BLE001
            pass
    with open(os.path.join(a.out, "matrix_results.json"), "w") as f:
        json.dump({"freq_mhz": a.freq, "atten_db": a.atten, "plan": a.plan, "allow": sorted(allow), "artifacts": manifest,
                   "equipment": {k: v[0] for k, v in eq.items()},
                   "results": results}, f, indent=1)
    rows = "\n".join(f"| `{r['id']}` | {r['tx']} | {r['rx']} | **{r['status']}** | {r['reason']} | {r['seconds']} s |"
                     for r in results)
    table = "| Cell | TX | RX | Result | Notes | Time |\n|---|---|---|---|---|---|\n" + rows
    print("\n================ TEST MATRIX ================\n" + table)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as f:
            f.write(f"## Over-the-air test matrix ({a.freq} MHz, {a.atten} dB)\n\n" + table + "\n")
    hard = [r for r in results if r["status"] in ("FAIL", "ERROR")]
    return 1 if hard else (2 if any(r["status"] == "BUSY" for r in results) else 0)


if __name__ == "__main__":
    try:
        rc = main()
    finally:
        bench.close_boards()          # log out the discovery / idle-gate / watch clients (dashboard sessions)
    sys.exit(rc)
