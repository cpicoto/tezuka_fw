#!/usr/bin/env python3
"""Offline checks of the test matrix's analysis paths (no boards, nothing keyed):

  python scripts/ci/test_matrix_offline.py --artifacts DIR [--out DIR]

  fm-clip      fm_clip: the playout clip is CLIP_FRAMES whole NTSC frames at 30.72 MS/s
  fm-good      fm_decode + fm_verdict on a clean FM ATV signal (fmatv tx --iq, standing in for a capture): PASS
  fm-noise     the same on noise: FAIL
  fm-nosound   bars without the sound subcarrier: FAIL on the tone
  dvbt-good    dvbt_iq_decode + verdict on DVB-T 6 MHz QPSK 1/2 IQ at 6.857 MS/s (sw/dvbt_tx.py --dry-run, GNU Radio): PASS
  dvbt-noise   the same on noise: FAIL
  plan         plan_check: tmpfs, foreign fmatv, :8088 receiver, on-air rules
"""
import argparse
import os
import sys
import tempfile
import types

import numpy as np

R = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(R, "scripts", "ci"))
import matrix as mx  # noqa: E402
from hostlinux import linux, wsl_path  # noqa: E402

results = []


def case(name, fn):
    print(f"\n== {name}", flush=True)
    try:
        detail = fn()
        results.append((name, True))
        print(f"  PASS  {name}  {detail or ''}")
    except Exception as e:  # noqa: BLE001
        results.append((name, False))
        print(f"  FAIL  {name}: {type(e).__name__}: {e}")


def expect_fail(fn):
    try:
        fn()
    except mx.Fail as e:
        return f"(Fail as expected: {e})"
    raise AssertionError("expected a Fail verdict")


def noise_cs16(path, samples, amp=3000):
    rng = np.random.default_rng(1)
    (rng.normal(0, amp, 2 * samples)).clip(-32767, 32767).astype("<i2").tofile(path)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--artifacts", required=True, help="dir from scripts/ci/stage_artifacts.py")
    ap.add_argument("--out", default=None)
    ap.add_argument("--only", default="", help="comma-separated case names")
    o = ap.parse_args()
    out = o.out or tempfile.mkdtemp(prefix="matrix_offline_")
    os.makedirs(out, exist_ok=True)
    art = {k: os.path.join(o.artifacts, v) for k, v in mx.ARTIFACT_FILES.items()}
    a = types.SimpleNamespace(out=out, freq=906.0, atten=-30.0, rf_port=2)
    only = {x for x in o.only.split(",") if x}
    want = lambda n: not only or n in only  # noqa: E731
    fm = mx.FM_ARGS

    def fm_clip():
        clip = mx.fm_clip(a, art)
        n = os.path.getsize(clip) // 4
        exp = round(mx.CLIP_FRAMES * 1001 / 30000 * 30.72e6)
        assert abs(n - exp) <= 1, f"{n} samples, expected {exp}"
        return f"{n} samples ({os.path.getsize(clip) >> 20} MB)"

    def fm_tx(name, extra):
        iq = os.path.join(out, name + ".iq")
        frames = round(mx.CAPTURE_S * 30000 / 1001)
        linux([wsl_path(art["fmatv_host"]), "tx", *fm, "--tone", f"{mx.TONE:.4f}", "--frames", str(frames), *extra, "--iq", wsl_path(iq)])
        return iq

    def fm_good():
        m = mx.fm_decode(a, art, fm_tx("fm_good", []), "fm_good")
        mx.fm_verdict(m)
        return m

    def fm_noise():
        iq = os.path.join(out, "fm_noise.iq")
        noise_cs16(iq, int(mx.CAPTURE_S * 30.72e6))
        return expect_fail(lambda: mx.fm_verdict(mx.fm_decode(a, art, iq, "fm_noise")))

    def fm_nosound():
        # --asub 0 after FM_ARGS overrides the 6.5 MHz subcarrier: picture fine, no tone
        iq = fm_tx("fm_nosound", ["--asub", "0"])
        m = mx.fm_decode(a, art, iq, "fm_nosound")
        assert m.get("locked"), f"picture should still lock: {m}"
        return expect_fail(lambda: mx.fm_verdict(m))

    def dvbt_good():
        cap = os.path.join(out, "dvbt_good.cs16")
        linux(["env", f"HOME={wsl_path(out)}", "python3", wsl_path(os.path.join(R, "sw", "dvbt_tx.py")), "--bw", "6", "--fec", "1/2",
               "--gi", "1/32", "--constel", "qpsk", "--source", "motion", "--duration", "2", "--dry-run", wsl_path(cap)], timeout=600)
        m = mx.dvbt_iq_decode(a, art, cap, "dvbt_good", 6)
        mx.dvbt_iq_verdict(m)
        return m

    def dvbt_noise():
        cap = os.path.join(out, "dvbt_noise.cs16")
        noise_cs16(cap, 3 * 6857143)
        # the decoder exits nonzero on noise (decode fails) or yields no packets (verdict fails): either is a Fail
        return expect_fail(lambda: mx.dvbt_iq_verdict(mx.dvbt_iq_decode(a, art, cap, "dvbt_noise", 6)))

    def plan():
        ok = {"ssh": True, "on_air": False, "rx": None, "tmpfs_free_mb": 180, "fmatv_foreign": []}
        cell = lambda drv, tx, rx, **p: {"id": "t", "driver": drv, "tx": tx, "rx": rx, "needs": ["pluto", "libre"], "params": p}  # noqa: E731
        fl = cell("fm_link", "libre/fm_atv", "pluto/fm_atv capture")
        chk = lambda c, **kw: mx.plan_check(c, a, {"pluto": dict(ok, **kw.get("pluto", {})), "libre": dict(ok, **kw.get("libre", {}))})  # noqa: E731
        assert chk(fl) == (None, None)
        assert chk(fl, pluto={"tmpfs_free_mb": 40})[0] == "SKIP", "capture needs room on the RX board"
        assert chk(fl, libre={"tmpfs_free_mb": 30})[0] == "SKIP", "clip needs room on the TX board"
        assert chk(fl, libre={"fmatv_foreign": ["/tmp/ww7/fmatv"]})[0] == "SKIP"
        assert chk(cell("detect", "libre/dvbt", "pluto/auto", signal="dvbt"), pluto={"rx": "FPGA-HW-FEC"})[0] == "SKIP"
        assert chk(cell("detect", "libre/dvbt", "pluto/auto", signal="dvbt"), libre={"tmpfs_free_mb": 1})[0] is None, "no clip for DVB-T"
        assert chk(fl, pluto={"on_air": True})[0] == "WAIT"
        assert chk(fl, libre={"ssh": False})[0] == "SKIP"
        # full-profile FM ATV must stay inside an amateur band (-8.4 / +10.5 MHz around the carrier)
        assert not mx.fm_in_band(906.0), "906 MHz reaches 897.6 MHz, below 902"
        assert not mx.fm_in_band(921.0), "921 MHz reaches 931.5 MHz, above 928"
        assert mx.fm_in_band(915.0) and mx.fm_in_band(5665.0) and mx.fm_in_band(1255.0)
        return "8 plan rules + FM band edges"

    def watch():
        # AirWatch against a fake /api/tx/status: no boards touched
        import time as _t
        state, killed, muted = {}, [], []
        fake_board = types.SimpleNamespace(host="B")
        real = (mx.tx_state, mx.kill_ours, mx.bt.make_safe)
        mx.tx_state = lambda h, timeout=1.5: state.get(h)
        mx.kill_ours = lambda b, n: killed.append((b.host, n))
        mx.bt.make_safe = lambda b: muted.append(b.host)
        mx.AirWatch.LOST_S = 1.0
        try:
            def run(setup, secs=1.6):
                state.clear(); killed.clear(); muted.clear()
                w = mx.AirWatch(["A", "B"], {"x": fake_board})
                setup(w)
                with w:
                    _t.sleep(secs)
                return w
            ok = {"on_air": False}
            w = run(lambda w: state.update(A=ok, B={"on_air": True}))
            assert w.tripped == "B" and killed, "operator key-up on B must trip and stop FM"
            try:
                w.check(); raise AssertionError("no Busy")
            except mx.Busy:
                pass
            w = run(lambda w: (state.update(A=ok, B={"on_air": True, "rf_port": 1, "freq_mhz": 906.0}), w.ours.update(B=(906.0, 2))))
            assert muted == ["B"] or muted[:1] == ["B"], "our TX on the wrong port must be muted"
            try:
                w.check(); raise AssertionError("no Fail")
            except mx.Fail:
                pass
            w = run(lambda w: (state.update(A=ok, B={"on_air": True, "rf_port": 2, "freq_mhz": 906.0}), w.ours.update(B=(906.0, 2))))
            assert w.tripped is None and not muted, "our TX on the right port / frequency must not trip"
            w = run(lambda w: state.update(A=ok), secs=1.8)
            assert w.tripped == "B" and "no TX status" in w.why, "lost telemetry must trip"
            n0 = len(killed)
            assert n0 >= 2, "a latched trip keeps stopping FM on every poll"
        finally:
            mx.tx_state, mx.kill_ours, mx.bt.make_safe = real
            mx.AirWatch.LOST_S = 3.0
        return "operator key-up, wrong port, right port, lost telemetry, latched"

    for n, f in (("watch", watch), ("fm-clip", fm_clip), ("fm-good", fm_good), ("fm-noise", fm_noise), ("fm-nosound", fm_nosound),
                 ("dvbt-good", dvbt_good), ("dvbt-noise", dvbt_noise), ("plan", plan)):
        if want(n):
            case(n, f)
    bad = [n for n, ok in results if not ok]
    print(f"\n== {len(results) - len(bad)}/{len(results)} passed" + (f"; FAILED: {', '.join(bad)}" if bad else "") + f"  (files in {out})")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
