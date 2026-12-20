#!/usr/bin/env python3
"""
Golden DVB-T 2K QPSK 1/2 GI=1/32 frequency-domain front-end reference.
Reads Verilator rtl/gi_sync.v output (.cs16, exact 2048-sample symbols), runs:
  1. 2K FFT
  2. Integer CFO detection via 45 continual pilots
  3. Scattered-pilot l mod 4 sync + 1-symbol linear pilot equalizer (hardware-like)
  4. 2K symbol de-interleaver (ETSI EN 300 744 Section 4.3.4.2, even/odd parity)
  5. QPSK 8-bit signed soft demapper + QPSK bit de-interleaver (I0=id, I1=+63 mod 126)
Outputs packed int8 soft bits (X_k, Y_k, ...) ready for K=7 rate-1/2 Viterbi.
"""

import argparse
import sys
import numpy as np

FS = 48e6 / 7.0
N_FFT = 2048
K_MAX = 1704
K_DC = 852
BASE_BIN = (N_FFT // 2) - K_DC  # 172
N_DATA = 1512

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


def build_symbol_interleaver_2k() -> np.ndarray:
    """ETSI EN 300 744 Section 4.3.4.2 & Table 6: 2K H(q) for q=0..1511."""
    # Table 6: R'_i bit pos [9,8,7,6,5,4,3,2,1,0] -> R_i bit pos [0,7,5,1,8,2,6,9,3,4]
    bit_map = [4, 3, 9, 6, 2, 8, 1, 5, 7, 0]  # bit_map[src_bit] = dst_bit
    H = np.empty(N_DATA, dtype=int)
    q = 0
    rp = 0
    for i in range(2048):
        if i == 0 or i == 1:
            rp = 0
        elif i == 2:
            rp = 1
        else:
            msb = ((rp >> 0) ^ (rp >> 3)) & 1
            rp = (rp >> 1) | (msb << 9)
        r = 0
        for b in range(10):
            if (rp >> b) & 1:
                r |= (1 << bit_map[b])
        h_val = ((i & 1) << 10) | r
        if h_val < N_DATA:
            H[q] = h_val
            q += 1
    assert q == N_DATA, f"Expected {N_DATA}, got {q}"
    return H


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("in_cs16", help="Input gi_sync_out.cs16 (2048-sample symbols)")
    ap.add_argument("out_s8", help="Output int8 soft bits file")
    ap.add_argument("--skip", type=int, default=15, help="Initial symbols to skip")
    ap.add_argument("--flip-parity", action="store_true", help="Flip even/odd interleaver parity (debug)")
    args = ap.parse_args()

    raw = np.fromfile(args.in_cs16, dtype=np.int16)
    n_syms = (raw.size // 2) // N_FFT
    iq = raw[:n_syms * N_FFT * 2]
    syms = (iq[0::2].astype(np.float64) + 1j * iq[1::2].astype(np.float64)).reshape(n_syms, N_FFT)
    syms = syms[args.skip:]
    n_use = syms.shape[0]

    # 1. 2K FFT
    Y = np.fft.fftshift(np.fft.fft(syms, axis=1), axes=1)

    # 2. Integer CFO search via continual pilot temporal coherence
    diff_prod = Y[1:min(60, n_use)] * np.conj(Y[:min(60, n_use) - 1])
    mean_diff = np.mean(diff_prod, axis=0)
    bin_pwr = np.mean(np.abs(Y[:min(60, n_use)]) ** 2, axis=0)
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

    Y_act = Y[:, BASE_BIN + best_dk : BASE_BIN + best_dk + K_MAX + 1]
    print(f"[ref] Symbols: {n_use}, integer CFO = {best_dk:+d} bins, CP coherence = {best_coh:.4f}")

    # 3. Find scattered pilot mod-4 phase l0 (l = (s + l0) % 4)
    best_l0 = max(
        range(4),
        key=lambda l0: sum(
            np.mean(np.abs(Y_act[s, np.arange(3 * ((s + l0) % 4), K_MAX + 1, 12)]) ** 2)
            for s in range(min(32, n_use))
        ),
    )
    print(f"[ref] Scattered pilot l0 = {best_l0}")

    # Precompute data carrier masks for each l_mod4 in 0..3
    w = dvbt_prbs_2k()
    H_perm = build_symbol_interleaver_2k()
    cp_set = set(CONTINUAL_PILOTS_2K.tolist())
    tps_set = set(TPS_CARRIERS_2K.tolist())
    excl_base = cp_set | tps_set
    data_idx_by_mod4 = []
    sp_idx_by_mod4 = []
    for lm in range(4):
        sp = np.arange(3 * lm, K_MAX + 1, 12)
        sp_set = set(sp.tolist())
        didx = np.array([k for k in range(K_MAX + 1) if (k not in sp_set) and (k not in excl_base)], dtype=int)
        assert didx.size == N_DATA, f"l%4={lm}: expected {N_DATA} data carriers, got {didx.size}"
        data_idx_by_mod4.append(didx)
        sp_idx_by_mod4.append(sp)

    # Estimate constant linear phase slope (from cp_backoff) so linear freq interp has zero chord loss
    sp0 = sp_idx_by_mod4[best_l0]
    H0 = Y_act[0, sp0] / ((4.0 / 3.0) * w[sp0])
    slope = float(np.angle(np.mean(H0[1:] * np.conj(H0[:-1]))) / 12.0)
    k_all = np.arange(K_MAX + 1)
    derot_slope = np.exp(-1j * slope * k_all)

    # Equalize, symbol de-interleave, QPSK soft-demap, and bit de-interleave
    out_bytes = np.empty(n_use * N_DATA * 2, dtype=np.int8)
    w_ptr = 0
    mer_acc_sig = 0.0
    mer_acc_err = 0.0

    for s in range(n_use):
        lm = (s + best_l0) % 4
        sp = sp_idx_by_mod4[lm]
        didx = data_idx_by_mod4[lm]

        Ys = Y_act[s] * derot_slope
        h_sp = Ys[sp] / ((4.0 / 3.0) * w[sp])
        # Linear interpolation across scattered pilots (exact hardware model!)
        H_est = np.interp(k_all, sp, h_sp.real) + 1j * np.interp(k_all, sp, h_sp.imag)
        # Channel-weighted soft decision (matched filter / CSI-weighted LLR!):
        # For QPSK, exact ML LLR is proportional to Re(Y * conj(H)) and Im(Y * conj(H)),
        # or normalized EQ = Y / H weighted by |H|^2 / avg(|H|^2) = Y * conj(H) / avg(|H|^2)!
        # Notice Y * conj(H) needs NO DIVISION in FPGA hardware AND naturally applies optimal
        # CSI weighting (attenuated band-edge carriers get smaller soft metric)!
        avg_h2 = np.mean(np.abs(H_est[didx]) ** 2) + 1e-12
        csi_sym = (Ys[didx] * np.conj(H_est[didx])) / avg_h2  # ideal QPSK +/-1/sqrt(2) +/- j/sqrt(2)

        # MER check on zero-forcing eq
        zf = Ys[didx] / (H_est[didx] + 1e-12)
        zf /= np.sqrt(np.mean(np.abs(zf) ** 2) + 1e-12)
        dec = (np.sign(zf.real) + 1j * np.sign(zf.imag)) / np.sqrt(2.0)
        mer_acc_sig += float(np.sum(np.abs(dec) ** 2))
        mer_acc_err += float(np.sum(np.abs(zf - dec) ** 2))

        # 2K Symbol de-interleaver
        is_odd = bool((lm & 1) ^ int(args.flip_parity))
        if not is_odd:
            # Even symbol: TX did y[H[q]] = v[q] => RX v[q] = y[H[q]]
            v = csi_sym[H_perm]
        else:
            # Odd symbol: TX did y[q] = v[H[q]] => RX v[H[q]] = y[q]
            v = np.empty_like(csi_sym)
            v[H_perm] = csi_sym

        # QPSK soft demap: b0 (X) from Re, b1 (Y) from Im (positive = bit 0, negative = bit 1)
        # Scale so RMS ~ 64 -> fits cleanly in int8 [-127, +127]
        scale = 64.0 / (np.sqrt(np.mean(np.abs(v) ** 2)) + 1e-12)
        b0 = np.clip(np.round(v.real * scale), -127, 127).astype(np.int8)
        b1 = np.clip(np.round(v.imag * scale), -127, 127).astype(np.int8)

        # QPSK bit de-interleaver: 12 blocks of 126 bits per symbol (12 * 126 = 1512)
        # I0: H0(w) = w (identity)
        # I1: H1(w) = (w + 63) mod 126 (swap first 63 and last 63 of each 126-bit block)
        b1_deint = np.roll(b1.reshape(12, 126), 63, axis=1).reshape(N_DATA)

        # Multiplex back to coded stream X_0, Y_0, X_1, Y_1, ...
        out_bytes[w_ptr : w_ptr + 2 * N_DATA : 2] = b0
        out_bytes[w_ptr + 1 : w_ptr + 2 * N_DATA : 2] = b1_deint
        w_ptr += 2 * N_DATA

    mer_db = 10.0 * np.log10(mer_acc_sig / (mer_acc_err + 1e-12))
    out_bytes.tofile(args.out_s8)
    print(f"[ref] Overall ZF QPSK MER = {mer_db:.2f} dB")
    print(f"[ref] Wrote {out_bytes.size:,} int8 soft bits ({n_use} symbols) to {args.out_s8}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
