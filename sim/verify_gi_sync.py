#!/usr/bin/env python3
"""
Verify Verilator rtl/gi_sync.v output (exact 2048-sample OFDM symbols).
Takes 2K FFTs with ZERO additional timing or fractional-CFO correction in Python,
then checks:
  1. Integer CFO carrier shift (+7 carriers on the 1255 MHz capture)
  2. True residual fractional CFO after accounting for integer-carrier GI phase advance
  3. Continual pilot temporal coherence & +2.50 dB power boost
  4. DVB-T TPS frame sync & parameter decode (2K, QPSK, 1/2 FEC, GI=1/32)
  5. Scattered-pilot equalized QPSK MER
"""

import sys
import numpy as np

FS = 48e6 / 7.0
N_FFT = 2048
N_G = 64
N_SYM = N_FFT + N_G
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


def dvbt_prbs_2k() -> np.ndarray:
    """ETSI EN 300 744 Section 4.5.2 PRBS w_k for k=0..1704 (+1/-1)."""
    reg = [1] * 11
    w = np.empty(K_MAX + 1, dtype=np.float64)
    for k in range(K_MAX + 1):
        w[k] = 1.0 - 2.0 * reg[10]
        fb = reg[10] ^ reg[8]
        reg = [fb] + reg[:-1]
    return w


def decode_tps(Y_act: np.ndarray) -> list[dict]:
    cp_step = np.angle(np.sum(Y_act[1:, CONTINUAL_PILOTS_2K] * np.conj(Y_act[:-1, CONTINUAL_PILOTS_2K]), axis=1))
    tps_diff = np.sum(Y_act[1:, TPS_CARRIERS_2K] * np.conj(Y_act[:-1, TPS_CARRIERS_2K]), axis=1) * np.exp(-1j * cp_step)
    bits = (tps_diff.real < 0).astype(int)
    sync_even = np.array([0, 0, 1, 1, 0, 1, 0, 1, 1, 1, 1, 0, 1, 1, 1, 0])
    sync_odd = 1 - sync_even
    frames = []
    for idx in range(len(bits) - 67):
        w = bits[idx:idx + 16]
        if np.array_equal(w, sync_even) or np.array_equal(w, sync_odd):
            s = lambda k: int(bits[idx + k - 1])
            frames.append({
                "idx": idx,
                "kind": "EVEN" if np.array_equal(w, sync_even) else "ODD",
                "frame": (s(23) << 1) | s(24),
                "mod": {(0, 0): "QPSK", (0, 1): "16-QAM", (1, 0): "64-QAM"}.get((s(25), s(26)), "?"),
                "fec": {(0, 0, 0): "1/2", (0, 0, 1): "2/3", (0, 1, 0): "3/4", (0, 1, 1): "5/6", (1, 0, 0): "7/8"}.get((s(30), s(31), s(32)), "?"),
                "gi": {(0, 0): "1/32", (0, 1): "1/16", (1, 0): "1/8", (1, 1): "1/4"}[(s(36), s(37))],
                "mode": {(0, 0): "2K", (0, 1): "8K", (1, 0): "4K"}.get((s(38), s(39)), "?"),
            })
    return frames


def main() -> int:
    path = sys.argv[1] if len(sys.argv) > 1 else "sim/gi_sync_out.cs16"
    raw = np.fromfile(path, dtype=np.int16)
    n_syms = (raw.size // 2) // N_FFT
    if n_syms < 20:
        print(f"ERROR: only {n_syms} symbols in {path}")
        return 1

    iq = raw[:n_syms * N_FFT * 2]
    syms = (iq[0::2].astype(np.float64) + 1j * iq[1::2].astype(np.float64)).reshape(n_syms, N_FFT)
    syms = syms[15:]  # skip initial CFO IIR settle
    n_use = syms.shape[0]

    # 2K FFTs (ZERO additional timing or fractional CFO correction!)
    Y = np.fft.fftshift(np.fft.fft(syms, axis=1), axes=1)

    diff_prod = Y[1:] * np.conj(Y[:-1])
    mean_diff = np.mean(diff_prod, axis=0)
    bin_pwr = np.mean(np.abs(Y) ** 2, axis=0)
    norm_coh = np.abs(mean_diff) / (bin_pwr + 1e-12)

    best_dk = 0
    best_coh = -1.0
    for dk in range(-60, 61):
        bins = BASE_BIN + CONTINUAL_PILOTS_2K + dk
        if np.any(bins < 0) or np.any(bins >= N_FFT):
            continue
        c = float(np.mean(norm_coh[bins]))
        if c > best_coh:
            best_coh = c
            best_dk = dk

    cp_bins = BASE_BIN + CONTINUAL_PILOTS_2K + best_dk
    all_active = np.arange(BASE_BIN + best_dk, BASE_BIN + best_dk + K_MAX + 1)
    Y_act = Y[:, all_active]

    # True residual fractional CFO after subtracting exact integer-carrier GI phase advance
    avg_cp_diff = np.mean(diff_prod[:, cp_bins])
    int_cfo_phase = 2.0 * np.pi * best_dk * N_G / N_FFT
    resid_phase_rad = float(np.angle(avg_cp_diff * np.exp(-1j * int_cfo_phase)))
    resid_cfo_hz = resid_phase_rad * FS / (2.0 * np.pi * N_SYM)

    cp_pwr_db = 10.0 * np.log10(np.median(bin_pwr[cp_bins]) + 1e-12)
    data_pwr_db = 10.0 * np.log10(np.median(bin_pwr[all_active]) + 1e-12)

    # TPS frame decode
    tps_frames = decode_tps(Y_act)

    # 1-symbol scattered-pilot equalization (removing linear timing slope first)
    w = dvbt_prbs_2k()
    best_l0 = max(
        range(4),
        key=lambda l0: sum(
            np.mean(np.abs(Y_act[s, np.arange(3 * ((s + l0) % 4), K_MAX + 1, 12)]) ** 2)
            for s in range(min(20, n_use))
        ),
    )
    sp0 = np.arange(3 * ((0 + best_l0) % 4), K_MAX + 1, 12)
    H0 = Y_act[0, sp0] / ((4.0 / 3.0) * w[sp0])
    slope = float(np.angle(np.mean(H0[1:] * np.conj(H0[:-1]))) / 12.0)
    timing_samp = slope * N_FFT / (2.0 * np.pi)
    k_all = np.arange(K_MAX + 1)
    Y_flat = Y_act * np.exp(-1j * slope * k_all[None, :])

    excl = set(CONTINUAL_PILOTS_2K.tolist()) | set(TPS_CARRIERS_2K.tolist())
    eq_data = []
    for s in range(min(60, n_use)):
        spk = np.arange(3 * ((s + best_l0) % 4), K_MAX + 1, 12)
        h = Y_flat[s, spk] / ((4.0 / 3.0) * w[spk])
        H_est = np.interp(k_all, spk, h.real) + 1j * np.interp(k_all, spk, h.imag)
        sp_set = set(spk.tolist())
        didx = [k for k in range(12, K_MAX - 12) if (k not in sp_set) and (k not in excl)]
        eq_data.append(Y_flat[s, didx] / (H_est[didx] + 1e-12))

    eq_all = np.concatenate(eq_data)
    eq_all /= np.sqrt(np.mean(np.abs(eq_all) ** 2))
    decided = (np.sign(eq_all.real) + 1j * np.sign(eq_all.imag)) / np.sqrt(2.0)
    mer_db = 10.0 * np.log10(np.mean(np.abs(decided) ** 2) / (np.mean(np.abs(eq_all - decided) ** 2) + 1e-12))

    print("=== Verilator RTL gi_sync.v Output Verification ===")
    print(f"Symbols verified     : {n_use} (skipped initial 15 settle symbols)")
    print(f"Integer CFO shift    : {best_dk:+d} carriers ({best_dk * FS / N_FFT:+.1f} Hz)")
    print(f"True residual CFO    : {resid_cfo_hz:+.2f} Hz ({resid_phase_rad:+.5f} rad/sym)")
    print(f"FFT window timing    : {timing_samp:+.2f} samples (expected ~-8.0 from cp_backoff=8)")
    print(f"Continual pilot coh  : {best_coh:.4f}")
    print(f"Continual pilot boost: {cp_pwr_db - data_pwr_db:+.2f} dB (theoretical +2.50 dB)")
    print(f"Equalized QPSK MER   : {mer_db:.2f} dB (QPSK 1/2 QEF threshold = 3.1 dB)")
    print(f"Decoded TPS frames   : {len(tps_frames)}")
    for f in tps_frames:
        print(f"  TPS {f['kind']:4s} @sym {f['idx']:3d}: frame={f['frame']} mode={f['mode']} mod={f['mod']} FEC={f['fec']} GI={f['gi']}")

    ok = (
        abs(resid_cfo_hz) < 10.0
        and best_coh > 0.90
        and mer_db > 10.0
        and len(tps_frames) >= 2
        and all(f["mode"] == "2K" and f["mod"] == "QPSK" and f["fec"] == "1/2" and f["gi"] == "1/32" for f in tps_frames)
    )
    print(f"VERDICT              : {'PASS' if ok else 'FAIL'}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
