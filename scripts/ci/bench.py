#!/usr/bin/env python3
"""Hardware bench suite (the over-the-air tests), for the self-hosted `rf-bench` runner or by hand.

  python scripts/ci/bench.py --pluto <pluto+> --libre <libresdr> [--stages health,quality,repeater]

Stages
  health    board_test health on both boards (read-only)
  quality   board_test quality gate, TX2 -> RX2 on --freq: Pluto+ -> LibreSDR, then the LibreSDR self-loop
  repeater  tools/repeater_sim.py: LibreSDR receives 2 MHz on --freq while sending 6 MHz on --repeater-freq
            (relay of the received stream, then mux mode with a second service)

Before keying anything it waits until neither transmitter has been on air for --idle-s seconds (the boards are
shared with their operators) and gives up after --wait-min minutes (exit 2, nothing keyed). Every stage puts
the boards back on their saved settings. Keys only TX2 at --atten into the bench's in-room antennas / loads.

The keying stages run supervised: an air watch polls both transmitters every 0.5 s and trips on a key-up on an
unexpected port / frequency (muted at once) or on lost TX telemetry; a trip, or a cancellation of this script
(SIGINT / SIGTERM / Ctrl-Break, e.g. a cancelled workflow), puts the boards under the daemon's RF inhibit before
the stage's child is told to stop, lets the child clean up, and confirms the hardware mute (falling back to a
direct AD9363 mute over SSH) before the inhibit is cleared and the saved TX settings are put back.
The quality stage runs with mux mode off (its latency probe is a bare private PID, which the mux drops) and puts
the board's saved mux setting back afterwards.
Dashboard login, if access control is on: DVBT_USER + DVBT_PASSWORD in the environment. SSH: key auth.
"""
import argparse
import json
import os
import signal
import subprocess
import sys
import threading
import time

R = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
PY = sys.executable
sys.path.insert(0, os.path.join(R, "tools"))
import board_test as bt  # noqa: E402

_boards = {}


def board(host):
    """One authenticated client per board: /api/tx/status needs the login when access control is on."""
    b = _boards.get(host)
    if b is None:
        b = _boards[host] = bt.Board(host)
        try:
            b.ensure_http_auth(os.environ.get("DVBT_USER"))
        except SystemExit as e:   # board_test exits on a refused login
            print(f"  {host}: dashboard login failed: {e}")
        except Exception as e:  # noqa: BLE001
            print(f"  {host}: no answer to /api/auth/status: {e}")
    return b


def close_boards():
    for b in _boards.values():
        b.close()
    _boards.clear()


def on_air(host):
    try:
        code, d = board(host).http(8089, "/api/tx/status", timeout=4)
        return bool(d.get("on_air")) if code == 200 else None
    except Exception:  # noqa: BLE001
        return None


def wait_idle(hosts, idle_s, wait_min):
    t0 = time.time(); quiet = {h: 0.0 for h in hosts}; last = time.time()
    while time.time() - t0 < wait_min * 60:
        time.sleep(5); now = time.time(); dt = now - last; last = now
        for h in hosts:
            s = on_air(h)
            if s is None:
                print(f"  {h}: no answer from /api/tx/status"); quiet[h] = 0.0
            elif s:
                quiet[h] = 0.0
            else:
                quiet[h] += dt
        if all(q >= idle_s for q in quiet.values()):
            print(f"idle gate: both transmitters off air for {idle_s} s"); return True
    print(f"idle gate: a board was still busy after {wait_min} min, not keying"); return False


def run(name, cmd, results):
    print(f"\n################ {name} ################\n$ {' '.join(cmd)}", flush=True)
    t = time.time(); rc = subprocess.call(cmd, cwd=R, stdin=subprocess.DEVNULL)
    results.append((name, rc, round(time.time() - t)))
    return rc


# ------------------------------------------------------------------------------------------- supervision
CANCEL = threading.Event()          # set by SIGINT / SIGTERM / Ctrl-Break


def _on_signal(signum, _frame):
    if not CANCEL.is_set():
        print(f"\n!! bench cancelled (signal {signum}): inhibiting RF and stopping the running stage", flush=True)
    CANCEL.set()


def install_signal_handlers():
    for name in ("SIGINT", "SIGTERM", "SIGBREAK"):
        sig = getattr(signal, name, None)
        if sig is not None:
            try:
                signal.signal(sig, _on_signal)
            except (ValueError, OSError):
                pass


def hw_mute(b):
    """Mute both AD9363 TX paths through sysfs (-89 dB, TX LO powered down) and read it back. Works without the
    daemon: the fallback when a transmitting program died without its own mute."""
    try:
        out = b.ssh('for d in /sys/bus/iio/devices/iio:device*; do [ "$(cat $d/name)" = ad9361-phy ] || continue; '
                    'echo -89 > $d/out_voltage0_hardwaregain; echo -89 > $d/out_voltage1_hardwaregain; '
                    'echo 1 > $d/out_altvoltage1_TX_LO_powerdown; '
                    'echo "$(cat $d/out_voltage0_hardwaregain) $(cat $d/out_voltage1_hardwaregain) $(cat $d/out_altvoltage1_TX_LO_powerdown)"; done')
        g0, _, g1, _, pd = out.split()[:5]
        return float(g0) <= -88.9 and float(g1) <= -88.9 and pd == "1"
    except Exception:  # noqa: BLE001
        return False


def tx_state(host, timeout=1.5):
    try:
        code, d = board(host).http(8089, "/api/tx/status", timeout=timeout)
        return d if code == 200 and isinstance(d, dict) else None
    except Exception:  # noqa: BLE001
        return None


class AirWatch:
    """Polls each transmitter every 0.5 s while a keying stage runs. `allowed`: host -> [(freq MHz, port), ...]
    the stage may key. On air anywhere else -> muted at once and tripped; no TX status for 3 s -> tripped."""

    POLL_S, LOST_S = 0.5, 3.0

    def __init__(self, allowed):
        self.allowed, self.tripped, self.why = allowed, None, ""
        self._stop = threading.Event()
        self._lock = threading.Lock()
        self._threads = []

    def __enter__(self):
        self._threads = [threading.Thread(target=self._run, args=(h,), daemon=True) for h in self.allowed]
        for t in self._threads:
            t.start()
        return self

    def _trip(self, host, why):
        with self._lock:
            if self.tripped is None:
                self.tripped, self.why = host, why
                print(f"  !!    {host}: {why}", flush=True)

    def _run(self, h):
        last_ok = time.time()
        while not self._stop.wait(self.POLL_S):
            st = tx_state(h)
            if st is None:
                if time.time() - last_ok >= self.LOST_S:
                    self._trip(h, f"no TX status for {self.LOST_S:.0f} s")
                continue
            last_ok = time.time()
            if not st.get("on_air"):
                continue
            freq, port = float(st.get("freq_mhz") or 0), st.get("rf_port")
            if not any(abs(freq - f) <= 0.01 and port == p for f, p in self.allowed[h]):
                bt.make_safe(board(h))
                self._trip(h, f"keyed on TX{port} {freq} MHz, not a channel this stage uses: muted")

    def __exit__(self, *exc):
        self._stop.set()
        for t in self._threads:
            t.join(timeout=10)
        return False


def restore_tx(b, tx0):
    """Put the saved TX settings back without a keying transition (as repeater_sim / board_test do)."""
    src = str(tx0.get("source") or "")
    if tx0.get("auto_key") and not src.startswith("file"):
        keep = {k: tx0.get(k) for k in bt.TX_RESTORE_KEYS}
        keep.update(source=tx0.get("source"), auto_key=True)
        b.http(8089, "/api/tx/start", {k: v for k, v in keep.items() if v is not None})
    else:
        b.http(8089, "/api/tx/start", bt.tx_restore_body(tx0))
        bt.make_safe(b)


def run_supervised(name, cmd, results, allowed, limit_s=900):
    """Runs a keying stage child under the air watch, honouring cancellation (see the module docstring)."""
    print(f"\n################ {name} ################\n$ {' '.join(cmd)}", flush=True)
    hosts = list(allowed)
    tx0 = {h: tx_state(h, timeout=4) or {} for h in hosts}
    kw = {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP} if os.name == "nt" else {"start_new_session": True}
    t = time.time()
    proc = subprocess.Popen(cmd, cwd=R, stdin=subprocess.DEVNULL, **kw)
    inhibited, reason = False, ""
    with AirWatch(allowed) as watch:
        while proc.poll() is None:
            stop = CANCEL.is_set() or watch.tripped or time.time() - t > limit_s
            if stop and not inhibited:
                reason = "cancelled" if CANCEL.is_set() else (f"air watch: {watch.why}" if watch.tripped else "time limit")
                for h in hosts:              # RF off first: neither this child nor a later phase can key now
                    try:
                        board(h).http(8089, "/api/tx/inhibit", {"inhibit": True}, timeout=4)
                    except Exception:  # noqa: BLE001
                        pass
                    try:
                        board(h).ssh("touch /tmp/dvbt_tx_inhibit")
                    except Exception:  # noqa: BLE001
                        pass
                inhibited = True
                print(f"  !!    {name}: {reason}: RF inhibited on {', '.join(hosts)}; stopping the stage", flush=True)
                try:                         # let the child run its own cleanup (finally blocks)
                    proc.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGTERM)
                except Exception:  # noqa: BLE001
                    pass
            time.sleep(0.2)
            if inhibited and time.time() - t > limit_s + 120:
                break
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=10)
    rc = proc.returncode if proc.returncode is not None else -9
    if inhibited:
        for h in hosts:
            b = board(h)
            st = tx_state(h, timeout=4) or {}
            muted = not st.get("on_air") and (bt.make_safe(b) or hw_mute(b))
            if not muted:
                print(f"  !!    {h}: mute NOT confirmed: inhibit left on, check the board by hand", flush=True)
                continue
            try:
                b.ssh("rm -f /tmp/dvbt_tx_inhibit")
            except Exception:  # noqa: BLE001
                pass
            b.http(8089, "/api/tx/inhibit", {"inhibit": False}, timeout=4)
            if tx0.get(h):
                restore_tx(b, tx0[h])
            print(f"  ..    {h}: muted (confirmed), inhibit cleared, saved TX settings restored", flush=True)
        rc = rc or 1
    results.append((name + (f" [{reason}]" if reason else ""), rc, round(time.time() - t)))
    return rc


def mux_off(host):
    """Switch a board's mux mode off for a stage that needs the plain TX path; returns the saved setting."""
    code, cfg = board(host).http(8089, "/api/mux/config", timeout=4)
    if code != 200 or not isinstance(cfg, dict):
        return None                                  # firmware without the repeater mux
    if cfg.get("enabled"):
        code, r = board(host).http(8089, "/api/mux/config", {"enabled": False}, timeout=4)
        if code != 200 or (r or {}).get("enabled"):
            raise SystemExit(f"{host}: could not switch mux mode off for the quality stage")
        print(f"  ..    {host}: mux mode off for the quality stage (was on)", flush=True)
    return cfg


def mux_restore(host, cfg):
    if cfg and cfg.get("enabled"):
        board(host).http(8089, "/api/mux/config", {"enabled": True}, timeout=4)
        print(f"  ..    {host}: mux mode back on", flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--pluto", default=os.environ.get("BENCH_PLUTO_HOST"))
    ap.add_argument("--libre", default=os.environ.get("BENCH_LIBRE_HOST"))
    ap.add_argument("--stages", default="health,quality,repeater")
    ap.add_argument("--freq", type=float, default=906.0, help="bench channel, MHz")
    ap.add_argument("--repeater-freq", type=float, default=921.0, help="repeater output channel, MHz")
    ap.add_argument("--atten", type=float, default=-30.0)
    ap.add_argument("--seconds", type=int, default=20)
    ap.add_argument("--idle-s", type=int, default=120)
    ap.add_argument("--wait-min", type=float, default=10)
    ap.add_argument("--b210-fpga", default=os.environ.get("BENCH_B210_FPGA"), help="repeater: record the output with a B210")
    ap.add_argument("--out", default=os.environ.get("RUNNER_TEMP") or os.path.join(R, "bench_out"))
    a = ap.parse_args()
    if not a.pluto or not a.libre:
        sys.exit("--pluto and --libre (or BENCH_PLUTO_HOST / BENCH_LIBRE_HOST) are required")
    os.makedirs(a.out, exist_ok=True)
    stages = [s.strip() for s in a.stages.split(",") if s.strip()]
    user = ["--user", os.environ["DVBT_USER"]] if os.environ.get("DVBT_USER") else []
    btc = [PY, "tools/board_test.py"]
    res = []

    if "health" in stages:
        run("health Pluto+", btc + [a.pluto, "health"] + user, res)
        run("health LibreSDR", btc + [a.libre, "health"] + user, res)
    keyed = [s for s in stages if s in ("quality", "repeater")]
    if keyed and not wait_idle([a.pluto, a.libre], a.idle_s, a.wait_min):
        res.append(("idle gate", 2, 0)); keyed = []
    close_boards()
    install_signal_handlers()
    q = ["--dummy-loads", "--rf-port", "2", "--freq", str(a.freq), "--atten", str(a.atten), "--seconds", str(a.seconds)] + user
    if "quality" in keyed and not CANCEL.is_set():
        saved_mux = {h: mux_off(h) for h in (a.pluto, a.libre)}
        try:
            run_supervised(f"quality Pluto+ TX2 -> LibreSDR RX2 {a.freq} MHz",
                           btc + [a.pluto, "quality", "--rx-host", a.libre] + q, res,
                           {a.pluto: [(a.freq, 2)], a.libre: []})
            if not CANCEL.is_set():
                run_supervised(f"quality LibreSDR TX2 -> RX2 self-loop {a.freq} MHz",
                               btc + [a.libre, "quality"] + q, res, {a.pluto: [], a.libre: [(a.freq, 2)]})
        finally:
            for h, cfg in saved_mux.items():
                mux_restore(h, cfg)
    if "repeater" in keyed and not CANCEL.is_set():
        cmd = [PY, "tools/repeater_sim.py", a.pluto, a.libre, "--rx-freq", str(a.freq), "--tx-freq", str(a.repeater_freq),
               "--atten", str(a.atten), "--seconds", str(a.seconds), "--capture-dir", a.out,
               "--json", os.path.join(a.out, "repeater_sim.json")]
        if a.b210_fpga:
            cmd += ["--b210-fpga", a.b210_fpga]
        run_supervised(f"repeater: RX 2 MHz {a.freq} MHz + TX 6 MHz {a.repeater_freq} MHz, relay + mux", cmd, res,
                       {a.pluto: [(a.freq, 2)], a.libre: [(a.repeater_freq, 2)]})
    if CANCEL.is_set():
        res.append(("cancelled", 1, 0))
    close_boards()

    lines = [f"| {n} | {'PASS' if rc == 0 else ('SKIPPED (busy)' if rc == 2 else 'FAIL')} | {s} s |" for n, rc, s in res]
    table = "| Stage | Result | Time |\n|---|---|---|\n" + "\n".join(lines)
    print("\n================ BENCH SUMMARY ================\n" + table)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as f:
            f.write("## Hardware bench\n\n" + table + "\n")
    return 0 if res and all(rc == 0 for _, rc, _ in res) else 1


if __name__ == "__main__":
    sys.exit(main())
