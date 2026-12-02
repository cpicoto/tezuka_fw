#!/usr/bin/env python3
"""
Analyze any DVB-T 2K IQ capture (2, 3, 6, 7, 8 MHz BW) and decode full ETSI EN 300 744
TPS signaling (constellation, hierarchy, FEC code rate, Guard Interval, 2K/8K, Cell ID).
"""

import argparse
import sys
import numpy as np

N_FFT = 2048
K_MAX = 1704
K_DC = 852
BASE_BIN = (N_FFT // 2) - K_DC  # 172

CONTINUAL_PILOTS_2K = np.array([
    0, 48, 54, 87, 141, 156, 192, 201, 255, 279, 282, 333, 432, 450, 483,
    525, 531, 618, 636, 714, 759, 765, 780, 804, 873, 888, 918, 939, 942,
    969, 984, 1050, 1101, 1107, 1110, 1137, 1140, 1146, 1206, 1269, 1323,
    1377, 1491, 1683, 1704
], dtype=int)

TPS_CARRIERS_2K = np.array([
    34, 50, 209, 346, 413, 569, 595, 688, 790,
    901, 1073, 1219, 1262, 1286, 1469, 1594, 1687
], dtype=int)

CONSTEL_MAP = {0b00: "QPSK", 0b01: "16-QAM", 0b10: "64-QAM", 0b11: "Reserved"}
HIER_MAP = {0b000: "Non-hierarchical", 0b001: "alpha=1", 0b010: "alpha=2", 0b011: "alpha=4"}
RATE_MAP = {0b000: "1/2", 0b001: "2/3", 0b010: "3/4", 0b011: "5/6", 0b100: "7/8"}
GI_MAP = {0b00: "1/32", 0b01: "1/16", 0b10: "1/8", 0b11: "1/4"}
MODE_MAP = {0b00: "2K", 0b01: "8K", 0b10: "4K", 0b11: "Reserved"}

SYNC_EVEN = [0, 0, 1, 1, 0, 1, 0, 1, 1, 1, 1, 0, 1, 1, 1, 0]  # 0x35EE
SYNC_ODD  = [1, 1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 1]  # 0xCA11


def bits_to_int(bits):
    v = 0
    for b in bits:
        v = (v << 1) | int(b)
    return v


def measure_spectrum(iq: np.ndarray, fs: float):
    n_blk = min(1000, iq.size // N_FFT)
    seg = iq[:n_blk * N_FFT].reshape(n_blk, N_FFT)
    win = np.hanning(N_FFT)
    psd = np.mean(np.abs(np.fft.fftshift(np.fft.fft(seg * win, axis=1), axes=1)) ** 2, axis=0)
    psd_db = 10.0 * np.log10(psd + 1e-12)
    freqs = np.fft.fftshift(np.fft.fftfreq(N_FFT, d=1.0 / fs))
    peak_db = float(np.percentile(psd_db, 95))
    floor_db = float(np.percentile(psd_db, 10))
    above_10 = freqs[psd_db > (peak_db - 10.0)]
    bw_est = float(above_10[-1] - above_10[0]) if above_10.size > 2 else 0.0
    center_est = float(0.5 * (above_10[-1] + above_10[0])) if above_10.size > 2 else 0.0
    print(f"=== Raw Spectrum ({fs/1e6:.6f} MSPS) ===")
    print(f"Peak PSD: {peak_db:.1f} dB | Floor PSD: {floor_db:.1f} dB | SNR: {peak_db - floor_db:.1f} dB")
    print(f"-10 dB Occupied BW: {bw_est/1e6:.3f} MHz | Center offset: {center_est/1e3:+.1f} kHz")
    return bw_est, center_est


def decimate_fir(iq: np.ndarray, decim: int) -> np.ndarray:
    if decim <= 1:
        return iq
    # Clean windowed-sinc lowpass FIR before decimation
    ntaps = 63
    fc = 0.46 / decim
    n = np.arange(ntaps) - (ntaps - 1) / 2.0
    h = np.sinc(2.0 * fc * n) * np.hanning(ntaps)
    h /= np.sum(h)
    filt = np.convolve(iq, h, mode="valid")
    return filt[::decim]


def analyze_dvbt(iq: np.ndarray, fs: float):
    x = iq - np.mean(iq)
    prod = x[N_FFT:] * np.conj(x[:-N_FFT])
    pwr = 0.5 * (np.abs(x[N_FFT:]) ** 2 + np.abs(x[:-N_FFT]) ** 2)

    n_use = min(prod.size, int(0.5 * fs))
    cs_p = np.concatenate(([0.0 + 0.0j], np.cumsum(prod[:n_use])))
    cs_e = np.concatenate(([0.0], np.cumsum(pwr[:n_use])))

    print(f"\n=== 2K GI Sweep @ {fs/1e6:.6f} MSPS ===")
    best = None
    for gi_name, ng in [("1/32", 64), ("1/16", 128), ("1/8", 256), ("1/4", 512)]:
        nsym = N_FFT + ng
        wp = cs_p[ng:] - cs_p[:-ng]
        we = cs_e[ng:] - cs_e[:-ng]
        metric = np.abs(wp) / (we + 1e-12)
        ns = metric.size // nsym
        if ns < 10:
            continue
        prof = np.mean(metric[:ns * nsym].reshape(ns, nsym), axis=0)
        pidx = int(np.argmax(prof))
        pval = float(prof[pidx])
        mval = float(np.median(prof))
        ratio = pval / (mval + 1e-12)
        avg_c = np.mean(wp[:ns * nsym].reshape(ns, nsym)[:, pidx])
        df_frac = float(np.angle(avg_c)) * fs / (2.0 * np.pi * N_FFT)
        print(f"  GI {gi_name:4s} (Ng={ng:3d}, Nsym={nsym:4d}): peak={pval:.4f}, ratio={ratio:.2f}x, off={pidx:4d}, frac_CFO={df_frac:+.1f} Hz")
        if best is None or ratio > best[0]:
            best = (ratio, gi_name, ng, nsym, pidx, df_frac)

    ratio, gi_name, ng, nsym, pidx, df_frac = best
    print(f"--> Best GI: {gi_name} (ratio={ratio:.2f}x, frac_CFO={df_frac:+.1f} Hz)")
    if ratio < 1.8:
        print("WARNING: Weak/no 2K DVB-T GI lock at this rate.")
        return

    # Demodulate symbols with fractional CFO removed
    t = np.arange(x.size, dtype=np.float64)
    xc = x * np.exp(-1j * 2.0 * np.pi * df_frac * t / fs)
    # pidx is the end of the GI correlation peak in prod (shifted by N_FFT relative to x)
    # Start useful window at (pidx + 1) + ng//2? Wait: x[n] correlates with x[n-2048], so peak at prod[pidx]
    # means x[N_FFT + pidx] is end of symbol! Symbol start is N_FFT + pidx - (nsym - 1) = pidx + 1 - ng.
    sym0 = (pidx + 1 - ng) % nsym
    n_syms = (xc.size - sym0 - nsym) // nsym
    start_idx = sym0 + ng // 2  # middle of GI
    syms = np.empty((n_syms, N_FFT), dtype=np.complex128)
    for s in range(n_syms):
        i0 = start_idx + s * nsym
        syms[s] = xc[i0 : i0 + N_FFT]

    Y = np.fft.fftshift(np.fft.fft(syms, axis=1), axes=1)

    # Integer CFO search via 45 continual pilots
    n_chk = min(80, n_syms)
    diff_p = Y[1:n_chk] * np.conj(Y[:n_chk - 1])
    norm_coh = np.abs(np.mean(diff_p, axis=0)) / (np.mean(np.abs(Y[:n_chk]) ** 2, axis=0) + 1e-12)
    best_dk, best_coh = 0, -1.0
    for dk in range(-120, 121):
        bins = BASE_BIN + CONTINUAL_PILOTS_2K + dk
        if np.any(bins < 0) or np.any(bins >= N_FFT):
            continue
        c = float(np.mean(norm_coh[bins]))
        if c > best_coh:
            best_coh = c
            best_dk = dk

    df_tot = best_dk * (fs / N_FFT) + df_frac
    print(f"Integer CFO : {best_dk:+d} bins (CP coherence={best_coh:.4f}), Total CFO={df_tot:+.1f} Hz")
    if best_coh < 0.4:
        print("WARNING: Continual pilots did not lock.")
        return

    # DBPSK decode TPS across all 17 TPS carriers (compensating CP inter-symbol phase)
    Y_act = Y[:, BASE_BIN + best_dk : BASE_BIN + best_dk + K_MAX + 1]
    cp_rot = np.mean(Y_act[1:, CONTINUAL_PILOTS_2K] * np.conj(Y_act[:-1, CONTINUAL_PILOTS_2K]), axis=1)
    cp_phase = np.angle(cp_rot)
    tps_diff = Y_act[1:, TPS_CARRIERS_2K] * np.conj(Y_act[:-1, TPS_CARRIERS_2K]) * np.exp(-1j * cp_phase[:, None])
    tps_sum = np.sum(tps_diff, axis=1)
    tps_bits = (tps_sum.real < 0).astype(int)  # 0 = no phase change, 1 = pi flip

    # Search for 16-bit TPS sync word (s1..s16)
    print(f"\n=== TPS Frame Decode ({tps_bits.size} symbols) ===")
    found = 0
    for i in range(tps_bits.size - 68):
        w = tps_bits[i + 1 : i + 17].tolist()
        if w == SYNC_EVEN or w == SYNC_ODD:
            frame = tps_bits[i : i + 68]
            frame_num = bits_to_int(frame[23:25])
            constel = bits_to_int(frame[25:27])
            hier = bits_to_int(frame[27:30])
            hp_rate = bits_to_int(frame[30:33])
            lp_rate = bits_to_int(frame[33:36])
            gi_code = bits_to_int(frame[36:38])
            mode = bits_to_int(frame[38:40])
            cell_id = bits_to_int(frame[40:48])
            sync_type = "EVEN" if w == SYNC_EVEN else "ODD"
            print(
                f"  [sym {i:4d}, {sync_type}, F#{frame_num}] "
                f"Mode={MODE_MAP.get(mode,'?')}, Constel={CONSTEL_MAP.get(constel,'?')}, "
                f"Hier={HIER_MAP.get(hier,'?')}, HP_FEC={RATE_MAP.get(hp_rate,'?')}, "
                f"LP_FEC={RATE_MAP.get(lp_rate,'?')}, GI={GI_MAP.get(gi_code,'?')}, CellID=0x{cell_id:02X}"
            )
            found += 1
            if found >= 4:
                break
    if found == 0:
        print("No valid TPS sync word found.")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("in_cs16")
    ap.add_argument("--fs", type=float, default=48e6 / 7.0, help="Capture sample rate Hz")
    ap.add_argument("--decim", type=int, default=3, help="Decimation factor (3 -> 2 MHz DVB-T)")
    args = ap.parse_args()

    raw = np.fromfile(args.in_cs16, dtype=np.int16)
    n = (raw.size // 2) * 2
    iq = raw[:n:2].astype(np.float64) + 1j * raw[1:n:2].astype(np.float64)
    print(f"Loaded {iq.size:,} samples ({iq.size/args.fs:.3f} s), RMS={np.sqrt(np.mean(np.abs(iq)**2)):.1f} LSB, Peak={np.max(np.abs(raw))} LSB")

    measure_spectrum(iq, args.fs)
    iq_d = decimate_fir(iq, args.decim)
    analyze_dvbt(iq_d, args.fs / args.decim)


if __name__ == "__main__":
    sys.exit(main())
