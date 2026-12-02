#!/usr/bin/env python3
"""Offline IQ quality analysis of a received DVB-T 2K QPSK signal.

Captures raw IQ from a board's AD9363 (the same samples the FPGA demodulator
sees), demodulates it on the PC in floating point, and reports how good the
signal is and how much of that the receiver's channel estimator throws away.

  capture  raw IQ from a board to a .cs16 file (stops the RX daemon briefly)
  analyze  a .cs16 file: MER, CFO, clock offset, phase noise, spectrum, plots
  run      key a TX board's test card, capture on the RX board, analyze, unkey

MER is reported for three channel estimators on the same samples:
  lin1    single-symbol linear interpolation between scattered pilots
          (12 carriers apart) -- what rtl/pilot_eq.v does today
  time4   pilots of the last 4 symbols combined (3 carriers apart), after
          removing each symbol's common phase error
  genie   the channel averaged over the whole capture: the ceiling set by the
          transmitter, the RF path and the ADC, with a perfect estimator

  python tools/iq_analyze.py run <tx-host> --rx-host <rx-host> --dummy-loads \
      --rf-port 2 --atten -10 --callsign <CALL> --plot link.png
"""
import argparse
from fractions import Fraction
import json
import os
import subprocess
import sys
import time

import numpy as np
from scipy import signal

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "sim"))
from dvbt_softbits_ref import (CONTINUAL_PILOTS_2K, TPS_CARRIERS_2K, K_MAX, N_FFT,  # noqa: E402
                               BASE_BIN, N_DATA, dvbt_prbs_2k)

GI_SAMPS = {0: 64, 1: 128, 2: 256, 3: 512}


def db(x):
    return 10.0 * np.log10(np.maximum(x, 1e-30))


# ----------------------------------------------------------------------------
# Capture
# ----------------------------------------------------------------------------
def ssh(host, cmd, timeout=30, binary_out=None):
    args = ["ssh", "-o", "BatchMode=yes", f"root@{host}", cmd]
    if binary_out:
        with open(binary_out, "wb") as f:
            return subprocess.run(args, stdout=f, stderr=subprocess.PIPE, timeout=timeout).returncode
    return subprocess.run(args, capture_output=True, text=True, timeout=timeout).stdout.strip()


def capture(host, out_path, rf_port=1, seconds=0.5, fs=None, rx_board=None):
    """Raw IQ from cf-ad9361-lpc. The RX daemon owns the DMA, so it is stopped
    for the capture and relaunched afterwards with direct DMA (-D) and its live config."""
    import board_test as bt
    if fs is None:
        fs_str = ssh(host, "cat /sys/bus/iio/devices/iio:device0/in_voltage_sampling_frequency 2>/dev/null")
        fs = int(float(fs_str)) if fs_str else 6857143
    live_rx_cfg = None
    own_rx = None
    try:
        rb = rx_board
        if rb is None:
            own_rx = bt.Board(host)
            try:
                own_rx.ensure_http_auth(need_admin=False)
                rb = own_rx
            except Exception:  # noqa: BLE001
                rb = None
        if rb is not None:
            st0 = rb.rx_status()
            if st0:
                live_rx_cfg = bt.rx_config_from_status(st0)
                if st0.get("pilot_smooth_select"):
                    live_rx_cfg["pilot_smooth"] = st0.get("pilot_smooth", 5)
    except Exception:  # noqa: BLE001
        live_rx_cfg = None

    n = int(seconds * fs)
    ch = "voltage2 voltage3" if rf_port == 2 else "voltage0 voltage1"
    cmdline = ssh(host, "p=$(pidof dvbt_rx_daemon | cut -d' ' -f1); [ -n \"$p\" ] && tr '\\000' ' ' < /proc/$p/cmdline")
    # Put the RX core in bypass, except on a Pluto+: its image has no RX core, and touching
    # an unmapped AXI address can hang the board. The PlutoSky R2 has one.
    ssh(host, "killall -q iio_readdev dvbt_rx_daemon; sleep 0.5; "
              "case \"$(tr -d '\\000' < /proc/device-tree/model 2>/dev/null)\" in *PlutoSky*) devmem 0x43C30000 32 0 ;; *Pluto*) ;; "
              "*) devmem 0x43C30000 32 0 ;; esac")
    try:
        # Capture to the board's RAM disk first: streaming 27 MB/s through ssh drops buffers.
        ssh(host, f"iio_readdev -b 262144 -s {n} cf-ad9361-lpc {ch} > /tmp/iq_capture.cs16 2>/tmp/iq_capture.err",
            timeout=60 + int(seconds * 20))
        rc = ssh(host, "cat /tmp/iq_capture.cs16; rm -f /tmp/iq_capture.cs16",
                 timeout=120 + int(seconds * 60), binary_out=out_path)
        gain = ssh(host, f"cat /sys/bus/iio/devices/iio:device0/in_voltage{rf_port - 1}_hardwaregain")
    finally:
        if cmdline:
            relaunch = cmdline.replace(" -i - ", " -D ").strip()
            ssh(host, f"(nice -n -10 {relaunch} >/tmp/dvbt_rx.log 2>&1 </dev/null &); sleep 2")
            if live_rx_cfg is not None and rb is not None:
                for _ in range(10):
                    try:
                        code, _r = rb.http(8088, "/api/config", live_rx_cfg)
                        if code == 200:
                            break
                    except Exception:  # noqa: BLE001
                        pass
                    time.sleep(0.5)
        if own_rx is not None:
            own_rx.close()
    got = os.path.getsize(out_path) // 4
    if rc != 0 or got < n // 2:
        raise RuntimeError(f"capture on {host} failed (rc={rc}, {got}/{n} samples)")
    return {"samples": got, "rx_gain": gain, "fs": fs}


# ----------------------------------------------------------------------------
# Analysis
# ----------------------------------------------------------------------------
def front_end(x, fs, bw_mhz):
    """Measurements on the raw capture, before any demodulation."""
    r = {}
    p = np.mean(np.abs(x) ** 2)
    r["rms_dbfs"] = round(float(db(p / (2 * 2047.0 ** 2))), 1)          # 12-bit ADC, sign-extended
    r["adc_clip_pct"] = round(100.0 * float(np.mean((np.abs(x.real) >= 2040) | (np.abs(x.imag) >= 2040))), 4)
    r["dc_dbc"] = round(float(db(np.abs(np.mean(x)) ** 2 / p)), 1)
    r["iq_image_dbc"] = round(float(db(np.abs(np.mean(x * x)) ** 2 / p ** 2)), 1)
    f, psd = signal.welch(x, fs=fs, nperseg=4096, return_onesided=False)
    f, psd = np.fft.fftshift(f), np.fft.fftshift(psd)
    half = bw_mhz * 1e6 * (8.0 / 7.0) * (K_MAX + 1) / N_FFT / 2.0        # occupied half-width
    inband = np.mean(psd[np.abs(f) < 0.85 * half])
    sh = (np.abs(f) > 1.10 * half) & (np.abs(f) < 1.30 * half)
    r["shoulder_dbc"] = round(float(db(np.mean(psd[sh]) / inband)), 1)
    far = (np.abs(f) > min(2.5 * half, 0.40 * fs)) & (np.abs(f) < 0.46 * fs)
    if np.any(far):
        r["floor_dbc"] = round(float(db(np.mean(psd[far]) / inband)), 1)
    return r, (f, psd)


def analyze(path, fs=6857143.0, bw_mhz=2.0, gi_sel=0, plot=None, max_syms=600):
    raw = np.fromfile(path, dtype=np.int16)
    x = raw[0::2].astype(np.float64) + 1j * raw[1::2].astype(np.float64)
    x = x[int(0.02 * fs):]                                               # skip AGC settling
    res = {"file": os.path.basename(path), "bw_mhz": bw_mhz}
    fe, (pf, ppsd) = front_end(x, fs, bw_mhz)
    res["front_end"] = fe

    # Resample to the OFDM rate (bw * 8/7 MSPS) using exact rational resampling
    fs_sig = bw_mhz * 8e6 / 7.0
    if abs(fs - fs_sig) / fs_sig > 1e-3:
        frac = Fraction(fs_sig / fs).limit_denominator(1000)
        x = signal.resample_poly(x, frac.numerator, frac.denominator)
    G = GI_SAMPS[gi_sel]
    L = N_FFT + G

    # --- timing and fractional CFO from the cyclic prefix -------------------
    if x.size <= N_FFT + G:
        res["error"] = f"capture too short ({x.size} samples after settling)"
        return res
    c = x[:-N_FFT] * np.conj(x[N_FFT:])
    cs = np.concatenate(([0], np.cumsum(c)))
    P = cs[G:] - cs[:-G]                                                 # P[n] = sum c[n..n+G-1]
    n_sym_total = P.size // L
    blk = 32
    if n_sym_total < blk:
        res["error"] = f"capture too short ({n_sym_total} usable OFDM symbols; need at least {blk})"
        return res
    Pm = P[:n_sym_total * L].reshape(n_sym_total, L)
    t_est, s_mid = [], []
    for b in range(0, n_sym_total - blk + 1, blk):
        prof = np.abs(np.sum(Pm[b:b + blk], axis=0))
        t_est.append(int(np.argmax(prof)))
        s_mid.append(b + blk / 2)
    t_est = np.unwrap(np.array(t_est) * 2 * np.pi / L) * L / (2 * np.pi)
    slope, t0 = np.polyfit(s_mid, t_est, 1) if len(t_est) > 2 else (0.0, t_est[0])
    res["clock_offset_ppm"] = round(float(slope / L * 1e6), 2)
    peak = Pm[:, int(round(t_est[0])) % L]
    eps = -np.angle(np.sum(peak)) / (2 * np.pi)                          # carrier spacings
    spacing = fs_sig / N_FFT
    x = x * np.exp(-2j * np.pi * eps * np.arange(x.size) / N_FFT)

    # --- FFT every symbol, window placed inside the cyclic prefix ------------
    backoff = G // 4
    n_use = min(max_syms, n_sym_total - 2)
    Y = np.empty((n_use, N_FFT), dtype=complex)
    for s in range(n_use):
        st = int(round(t0 + slope * s)) + s * L + G - backoff
        if st < 0:
            st += L
        Y[s] = np.fft.fftshift(np.fft.fft(x[st:st + N_FFT])) / np.sqrt(N_FFT)

    # --- integer CFO from continual-pilot coherence ---------------------------
    dp = np.mean(Y[1:] * np.conj(Y[:-1]), axis=0)
    coh = np.abs(dp) / (np.mean(np.abs(Y) ** 2, axis=0) + 1e-12)
    cands = [dk for dk in range(-60, 61) if BASE_BIN + dk >= 0 and BASE_BIN + dk + K_MAX < N_FFT]
    dk = max(cands, key=lambda d: float(np.mean(coh[BASE_BIN + CONTINUAL_PILOTS_2K + d])))
    res["cfo_hz"] = round(float((dk + eps) * spacing), 1)
    res["cp_coherence"] = round(float(np.mean(coh[BASE_BIN + CONTINUAL_PILOTS_2K + dk])), 3)
    Ya = Y[:, BASE_BIN + dk: BASE_BIN + dk + K_MAX + 1]
    if res["cp_coherence"] < 0.3:
        res["error"] = "no DVB-T signal found (continual pilots not coherent)"
        return res

    # --- carrier maps ---------------------------------------------------------
    w = dvbt_prbs_2k()
    k_all = np.arange(K_MAX + 1)
    kc = k_all - K_MAX / 2.0
    l0 = max(range(4), key=lambda q: sum(
        np.mean(np.abs(Ya[s, np.arange(3 * ((s + q) % 4), K_MAX + 1, 12)]) ** 2) for s in range(min(32, n_use))))
    excl = set(CONTINUAL_PILOTS_2K.tolist()) | set(TPS_CARRIERS_2K.tolist())
    sp_by, data_by = [], []
    for lm in range(4):
        sp = np.arange(3 * lm, K_MAX + 1, 12)
        sps = set(sp.tolist())
        sp_by.append(sp)
        data_by.append(np.array([k for k in k_all if k not in sps and k not in excl], dtype=int))
        assert data_by[-1].size == N_DATA
    cp = CONTINUAL_PILOTS_2K
    pil = 4.0 / 3.0

    # --- per-symbol timing slope and common phase error ----------------------
    Yd = np.empty_like(Ya)
    cpe = np.zeros(n_use)
    ref_cp = None
    for s in range(n_use):
        sp = sp_by[(s + l0) % 4]
        h = Ya[s, sp] / (pil * w[sp])
        sl = np.angle(np.mean(h[1:] * np.conj(h[:-1]))) / 12.0
        ys = Ya[s] * np.exp(-1j * sl * kc)
        hc = ys[cp] / (pil * w[cp])
        if ref_cp is None:
            ref_cp = hc
        cpe[s] = np.angle(np.sum(hc * np.conj(ref_cp)))
        Yd[s] = ys
    cpe_u = np.unwrap(cpe)
    sym_rate = fs_sig / L
    trend = np.polyfit(np.arange(n_use), cpe_u, 1)
    # An integer offset of dk carriers is only shifted in bins, so it still advances the
    # phase by 2*pi*dk*G/N every symbol: remove that before calling the rest "residual".
    adv = (trend[0] - 2 * np.pi * dk * G / N_FFT + np.pi) % (2 * np.pi) - np.pi
    res["residual_cfo_hz"] = round(float(adv * sym_rate / (2 * np.pi)), 2)
    res["phase_noise_deg_rms"] = round(float(np.degrees(np.std(cpe_u - np.polyval(trend, np.arange(n_use))))), 2)
    Yc = Yd * np.exp(-1j * cpe_u)[:, None]                               # CPE removed

    def interp(grid_k, grid_h):
        return np.interp(k_all, grid_k, grid_h.real) + 1j * np.interp(k_all, grid_k, grid_h.imag)

    def mer_of(zs, ds):
        z = np.concatenate(zs)
        d = (np.sign(z.real) + 1j * np.sign(z.imag)) / np.sqrt(2.0)
        return float(db(np.sum(np.abs(d) ** 2) / np.sum(np.abs(z - d) ** 2))), z

    # lin1: this symbol's scattered pilots only (no CPE knowledge needed)
    z1, z4, ds = [], [], []
    for s in range(3, n_use):
        lm = (s + l0) % 4
        d = data_by[lm]
        sp = sp_by[lm]
        z1.append(Yd[s, d] / (interp(sp, Yd[s, sp] / (pil * w[sp]))[d] + 1e-12))
        # time4: pilots of symbols s-3..s (CPE already removed), 3 carriers apart
        gk, gh = [], []
        for t in range(s - 3, s + 1):
            spt = sp_by[(t + l0) % 4]
            gk.append(spt)
            gh.append(Yc[t, spt] / (pil * w[spt]))
        gk = np.concatenate(gk)
        gh = np.concatenate(gh)
        o = np.argsort(gk)
        z4.append(Yc[s, d] / (interp(gk[o], gh[o])[d] + 1e-12))
        ds.append(d)
    res["mer_lin1_db"], zz1 = mer_of(z1, ds)
    res["mer_time4_db"], zz4 = mer_of(z4, ds)

    # genie: decision-directed channel averaged over the whole capture
    num = np.zeros(K_MAX + 1, dtype=complex)
    den = np.zeros(K_MAX + 1)
    for i, s in enumerate(range(3, n_use)):
        d = ds[i]
        dec = (np.sign(z4[i].real) + 1j * np.sign(z4[i].imag)) / np.sqrt(2.0)
        num[d] += Yc[s, d] * np.conj(dec)
        den[d] += 0.5 * 2
    Hg = num / np.maximum(den, 1e-12)
    zg = [Yc[s, ds[i]] / (Hg[ds[i]] + 1e-12) for i, s in enumerate(range(3, n_use))]
    res["mer_genie_db"], zzg = mer_of(zg, ds)
    for k in ("mer_lin1_db", "mer_time4_db", "mer_genie_db"):
        res[k] = round(res[k], 2)
    res["estimator_loss_db"] = round(res["mer_genie_db"] - res["mer_lin1_db"], 2)
    res["symbols"] = n_use

    # per-carrier MER with the genie channel (shows notches and band-edge droop)
    err = np.zeros(K_MAX + 1)
    cnt = np.zeros(K_MAX + 1)
    for i in range(len(zg)):
        d = ds[i]
        dec = (np.sign(zg[i].real) + 1j * np.sign(zg[i].imag)) / np.sqrt(2.0)
        err[d] += np.abs(zg[i] - dec) ** 2
        cnt[d] += 1
    ok = cnt > 0
    mer_k = np.full(K_MAX + 1, np.nan)
    mer_k[ok] = -db(err[ok] / cnt[ok])
    res["mer_carrier_p10_db"] = round(float(np.nanpercentile(mer_k, 10)), 2)
    hmag = db(np.abs(Hg[ok]) ** 2)
    res["channel_ripple_db"] = round(float(np.max(hmag) - np.min(hmag)), 2)

    if plot:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
        fig, ax = plt.subplots(2, 3, figsize=(15, 9))
        for a, z, name, key in ((ax[0, 0], zz1, "lin1 (FPGA today)", "mer_lin1_db"),
                                (ax[0, 1], zz4, "time4 + CPE", "mer_time4_db"),
                                (ax[0, 2], zzg, "genie channel", "mer_genie_db")):
            pts = z[:: max(1, z.size // 20000)]
            a.plot(pts.real, pts.imag, ".", ms=1, alpha=0.4)
            a.set_xlim(-1.6, 1.6)
            a.set_ylim(-1.6, 1.6)
            a.set_aspect("equal")
            a.grid(alpha=0.3)
            a.set_title(f"{name}: MER {res[key]:.1f} dB")
        ax[1, 0].plot(pf / 1e6, db(ppsd / np.max(ppsd)))
        ax[1, 0].set_title(f"spectrum (shoulder {fe['shoulder_dbc']} dBc)")
        ax[1, 0].set_xlabel("MHz")
        ax[1, 0].set_ylim(-70, 3)
        ax[1, 0].grid(alpha=0.3)
        ax[1, 1].plot(k_all[ok], mer_k[ok], ".", ms=2)
        ax[1, 1].set_title("MER per carrier (genie)")
        ax[1, 1].set_xlabel("carrier k")
        ax[1, 1].grid(alpha=0.3)
        ax[1, 2].plot(k_all[ok], hmag - np.max(hmag))
        ax[1, 2].set_title(f"channel magnitude (ripple {res['channel_ripple_db']} dB)")
        ax[1, 2].set_xlabel("carrier k")
        ax[1, 2].grid(alpha=0.3)
        fig.suptitle(f"{res['file']}  CFO {res['cfo_hz']} Hz, clock {res['clock_offset_ppm']} ppm, "
                     f"phase noise {res['phase_noise_deg_rms']} deg rms")
        fig.tight_layout()
        fig.savefig(plot, dpi=110)
        plt.close(fig)
        res["plot"] = plot
    return res


def report(res):
    fe = res["front_end"]
    print(f"== IQ analysis: {res['file']} ({res['bw_mhz']} MHz)")
    print(f"  front end : level {fe['rms_dbfs']} dBFS, ADC clipping {fe['adc_clip_pct']} %, "
          f"DC {fe['dc_dbc']} dBc, IQ image {fe['iq_image_dbc']} dBc")
    print(f"  spectrum  : shoulders {fe['shoulder_dbc']} dBc, far floor {fe.get('floor_dbc')} dBc")
    if "error" in res:
        print(f"  !!        : {res['error']}")
        return
    print(f"  carrier   : CFO {res['cfo_hz']} Hz, clock offset {res['clock_offset_ppm']} ppm, "
          f"phase noise {res['phase_noise_deg_rms']} deg rms")
    print(f"  MER       : lin1 (FPGA today) {res['mer_lin1_db']} dB | time4+CPE {res['mer_time4_db']} dB | "
          f"genie {res['mer_genie_db']} dB")
    print(f"  estimator : loses {res['estimator_loss_db']} dB vs a perfect channel estimate; "
          f"worst 10% of carriers at {res['mer_carrier_p10_db']} dB; channel ripple {res['channel_ripple_db']} dB")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("capture")
    c.add_argument("host")
    c.add_argument("out")
    c.add_argument("--rf-port", type=int, choices=[1, 2], default=1)
    c.add_argument("--seconds", type=float, default=0.5)
    an = sub.add_parser("analyze")
    an.add_argument("file")
    r = sub.add_parser("run")
    r.add_argument("host", help="TX board")
    r.add_argument("--rx-host", required=True)
    r.add_argument("--dummy-loads", action="store_true")
    r.add_argument("--rf-port", type=int, choices=[1, 2], default=1)
    r.add_argument("--atten", type=float, default=-30.0)
    r.add_argument("--iq-gain", type=float, help="TX FPGA IQ gain in dB (default: leave as set)")
    r.add_argument("--seconds", type=float, default=0.5)
    r.add_argument("--callsign")
    r.add_argument("--operator")
    r.add_argument("--keep", help="keep the capture at this path")
    r.add_argument("--freq", type=float, default=435.25,
                    help="channel centre in MHz (default 435.25); must be a frequency you are licensed for")
    for p in (an, r):
        p.add_argument("--bw", type=float, default=2.0)
        p.add_argument("--fs", type=float, default=None, help="ADC sample rate in Hz (default: read from board or 6857143)")
        p.add_argument("--plot")
        p.add_argument("--json")
    a = ap.parse_args()

    if a.cmd == "capture":
        print(capture(a.host, a.out, a.rf_port, a.seconds))
        return
    if a.cmd == "analyze":
        res = analyze(a.file, fs=(a.fs or 6857143.0), bw_mhz=a.bw, plot=a.plot)
    else:
        import board_test as bt
        if not a.dummy_loads:
            sys.exit("refusing to key the TX without --dummy-loads")
        bt.RF_PORT, bt.TX_ATTEN, bt.TX_BW = a.rf_port, a.atten, a.bw
        bt.TX_FREQ = a.freq
        tx, rx = bt.Board(a.host), bt.Board(a.rx_host)
        path = a.keep or os.path.join(os.environ.get("TEMP", "."), "iq_analyze_capture.cs16")
        rx_restore, tx0, res, tx_owned = None, {}, {}, False
        try:
            tx.ensure_http_auth(need_admin=True)
            rx.ensure_http_auth(need_admin=False)
            tx0 = tx.tx_status()
            if tx0.get("on_air"):
                print("  !!    the transmitter is ON AIR (someone is using it): not keying; try again when it is idle")
                sys.exit(2)
            bt.station_identity(tx, a.callsign, a.operator)
            rx_restore = bt.rx_config_from_status(rx.rx_status())
            code, rr = rx.http(8088, "/api/config", {"rf_port": a.rf_port, "freq_mhz": bt.TX_FREQ, "bw_mhz": a.bw,
                                                     "fec_rate": bt.TX_FEC, "gi_sel": 0,
                                                     "gain_mode": "slow_attack", "gain_db": 50})
            if code != 200 or rr.get("ok") is False:
                sys.exit(f"RX tune failed before capture: HTTP {code} {rr.get('error', '')}")
            tx_owned = True
            if a.iq_gain is not None:
                tx.http(8089, "/api/tx/iq_gain", {"iq_gain_db": a.iq_gain})
            st = bt.key_up(tx)
            time.sleep(2.0)                                              # RX AGC settles
            rx_fs = a.fs or (rx.rx_status().get("fs_hz") or None)
            cap = capture(a.rx_host, path, a.rf_port, a.seconds, fs=rx_fs, rx_board=rx)
            st1 = tx.tx_status()
            res = analyze(path, fs=float(cap["fs"]), bw_mhz=a.bw, plot=a.plot)
            res["tx"] = {"atten_db": a.atten, "iq_gain_db": st.get("iq_gain_db"),
                         "clips": st1.get("fpga", {}).get("clip_count"), "rf_port": a.rf_port}
            res["rx_gain"] = cap["rx_gain"]
        finally:
            if tx_owned:
                bt.check(bt.make_safe(tx), "final state: TX muted")
                try:
                    tx.http(8089, "/api/tx/start", bt.tx_restore_body(tx0))
                    bt.make_safe(tx)
                    if a.iq_gain is not None and tx0.get("iq_gain_db") is not None:
                        tx.http(8089, "/api/tx/iq_gain", {"iq_gain_db": tx0["iq_gain_db"]})
                except Exception as e:  # noqa: BLE001
                    print(f"  !!    could not restore the saved TX settings: {e}")
            if rx_restore is not None:
                for _ in range(10):
                    code, _r = rx.http(8088, "/api/config", rx_restore)
                    if code == 200:
                        break
                    time.sleep(1)
                bt.check(code == 200, f"RX on {rx.host} restored")
            tx.close()
            rx.close()
            if not a.keep and os.path.exists(path):
                os.remove(path)
        if res.get("tx"):
            print(f"  link      : TX{a.rf_port} {a.atten} dB, IQ gain {res['tx']['iq_gain_db']} dB, "
                  f"{res['tx']['clips']} DAC clips, RX gain {res['rx_gain']}")
    if res:
        report(res)
        if a.json:
            with open(a.json, "w", encoding="utf-8") as f:
                json.dump(res, f, indent=2)


if __name__ == "__main__":
    main()
