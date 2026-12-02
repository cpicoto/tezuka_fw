#!/usr/bin/env python3
"""
Analyze a 6 MHz 2K DVB-T IQ capture (int16 interleaved I,Q at 6.857143 MSPS).
Performs:
  1. Signal health (RMS, peak/clipping, DC offset, occupied bandwidth)
  2. 2048-sample delay-and-correlate for Guard Interval (1/32, 1/16, 1/8, 1/4)
  3. Fractional CFO estimate from cyclic-prefix phase
  4. Integer CFO & continual-pilot verification (ETSI EN 300 744 2K mode)
"""

import argparse
import sys
import numpy as np

FS = 48e6 / 7.0  # 6,857,142.857 Hz (exact 6 MHz DVB-T elementary rate)
N_FFT = 2048
K_MAX = 1704     # 1705 active carriers: k = 0..1704, DC at k = 852
K_DC = 852

# ETSI EN 300 744 Table 44: 45 continual pilot carrier indices (2K mode)
CONTINUAL_PILOTS_2K = np.array([
    0, 48, 54, 87, 141, 156, 192, 201, 255, 279, 282, 333, 432, 450, 483,
    525, 531, 618, 636, 714, 759, 765, 780, 804, 873, 888, 918, 939, 942,
    969, 984, 1050, 1101, 1107, 1110, 1137, 1140, 1146, 1206, 1269, 1323,
    1377, 1491, 1683, 1704
], dtype=int)

GI_OPTIONS = [
    ("1/32", 64),
    ("1/16", 128),
    ("1/8",  256),
    ("1/4",  512),
]


def load_cs16(path: str, max_samples: int, offset_samples: int = 0) -> np.ndarray:
    byte_offset = offset_samples * 4
    count = max_samples * 2 if max_samples > 0 else -1
    raw = np.fromfile(path, dtype=np.int16, count=count, offset=byte_offset)
    if raw.size < 2 * (N_FFT + 512):
        raise ValueError(f"Capture too short: {raw.size // 2} complex samples")
    n = (raw.size // 2) * 2
    raw = raw[:n]
    iq = raw[0::2].astype(np.float64) + 1j * raw[1::2].astype(np.float64)
    return iq


def check_health(iq: np.ndarray) -> None:
    i_vals = iq.real
    q_vals = iq.imag
    peak_i = np.max(np.abs(i_vals))
    peak_q = np.max(np.abs(q_vals))
    clip_frac = np.mean((np.abs(i_vals) >= 2040) | (np.abs(q_vals) >= 2040))
    rms = np.sqrt(np.mean(np.abs(iq) ** 2))
    print("=== IQ Signal Health ===")
    print(f"Samples analyzed : {iq.size:,} ({iq.size / FS:.3f} s @ {FS/1e6:.6f} MSPS)")
    print(f"DC offset (I, Q) : ({np.mean(i_vals):+.2f}, {np.mean(q_vals):+.2f}) LSB")
    print(f"RMS magnitude    : {rms:.1f} LSB (full-scale 12-bit peak = 2047)")
    print(f"Peak |I|, |Q|    : {peak_i:.0f}, {peak_q:.0f} (clip >=2040 frac: {clip_frac*100:.4f}%)")

    # Quick PSD check (averaged 2048-pt FFT)
    n_blocks = min(500, iq.size // N_FFT)
    seg = iq[:n_blocks * N_FFT].reshape(n_blocks, N_FFT)
    win = np.hanning(N_FFT)
    psd = np.mean(np.abs(np.fft.fftshift(np.fft.fft(seg * win, axis=1), axes=1)) ** 2, axis=0)
    psd_db = 10.0 * np.log10(psd + 1e-12)
    freqs = np.fft.fftshift(np.fft.fftfreq(N_FFT, d=1.0 / FS))
    inband = np.abs(freqs) <= 2.75e6
    outband = np.abs(freqs) >= 3.10e6
    in_db = np.median(psd_db[inband])
    out_db = np.median(psd_db[outband])
    print(f"PSD in-band med  : {in_db:.1f} dB | out-of-band (>=3.1 MHz): {out_db:.1f} dB | shoulder SNR: {in_db - out_db:.1f} dB")


def detect_gi_and_cfo(iq: np.ndarray) -> tuple[str, int, int, float]:
    # Remove residual DC
    x = iq - np.mean(iq)
    # 2048-sample delay-and-correlate
    # prod[n] = x[n] * conj(x[n - 2048])
    # If x[n] has CFO +df: x[n] = s[n] * exp(j*2*pi*df*n/Fs)
    # Then prod[n] = |s[n]|^2 * exp(j*2*pi*df*2048/Fs) during cyclic prefix!
    prod = x[N_FFT:] * np.conj(x[:-N_FFT])
    pwr = 0.5 * (np.abs(x[N_FFT:]) ** 2 + np.abs(x[:-N_FFT]) ** 2)

    print("\n=== 2048-Sample Delay-and-Correlate GI Sweep ===")
    best_score = -1.0
    best_cfg = None

    # Use up to ~200 ms (~1.37M samples) for GI detection
    n_use = min(prod.size, int(0.2 * FS))
    p_seg = prod[:n_use]
    e_seg = pwr[:n_use]
    cs_p = np.concatenate(([0.0 + 0.0j], np.cumsum(p_seg)))
    cs_e = np.concatenate(([0.0], np.cumsum(e_seg)))

    for gi_name, n_g in GI_OPTIONS:
        n_sym = N_FFT + n_g
        # Moving sum of length n_g
        win_p = cs_p[n_g:] - cs_p[:-n_g]
        win_e = cs_e[n_g:] - cs_e[:-n_g]
        metric = np.abs(win_p) / (win_e + 1e-12)

        # Fold modulo n_sym to coherently average symbol timing peaks!
        n_syms = metric.size // n_sym
        folded = metric[:n_syms * n_sym].reshape(n_syms, n_sym)
        mean_profile = np.mean(folded, axis=0)
        peak_idx = int(np.argmax(mean_profile))
        peak_val = float(mean_profile[peak_idx])
        median_val = float(np.median(mean_profile))
        ratio = peak_val / (median_val + 1e-12)

        # Complex folded sum at peak_idx for fractional CFO
        folded_p = win_p[:n_syms * n_sym].reshape(n_syms, n_sym)
        avg_complex_peak = np.mean(folded_p[:, peak_idx])
        phase_rad = float(np.angle(avg_complex_peak))
        # phase = 2*pi*df*N_FFT/Fs => df = phase * Fs / (2*pi*N_FFT)
        df_frac = phase_rad * FS / (2.0 * np.pi * N_FFT)

        # Also check peak width (FWHM) in samples
        half_lvl = median_val + 0.5 * (peak_val - median_val)
        fwhm = int(np.sum(mean_profile >= half_lvl))

        print(
            f"  GI {gi_name:4s} (Ng={n_g:3d}, Nsym={n_sym}): "
            f"peak={peak_val:.4f}, floor={median_val:.4f}, peak/floor={ratio:.2f}x, "
            f"FWHM={fwhm:3d} samp, sym_off={peak_idx:4d}, frac_CFO={df_frac:+.1f} Hz"
        )
        # Score by excess correlation height weighted by peak-to-floor sharpness
        score = (peak_val - median_val) * ratio
        if score > best_score:
            best_score = score
            best_cfg = (gi_name, n_g, peak_idx, df_frac)

    gi_name, n_g, peak_idx, df_frac = best_cfg
    print(f"--> Best GI match: {gi_name} (Ng={n_g}, Nsym={N_FFT + n_g}), frac CFO = {df_frac:+.1f} Hz")
    return best_cfg


def check_integer_cfo_and_pilots(iq: np.ndarray, n_g: int, peak_idx: int, df_frac: float) -> None:
    """Apply fractional CFO correction, take 2K FFTs, search integer CFO via continual pilots."""
    x = iq - np.mean(iq)
    n_sym = N_FFT + n_g
    # peak_idx in win_p corresponds to the end of the GI window in prod (= x[N_FFT:] * conj(x[:-N_FFT])).
    # Specifically, win_p[m] sums prod[m .. m+n_g-1], which correlates x[m+N_FFT .. m+N_FFT+n_g-1]
    # with x[m .. m+n_g-1]. When the CP starts at sample s0, the useful symbol is [s0+n_g .. s0+n_g+N_FFT-1],
    # and the CP is [s0 .. s0+n_g-1] matching [s0+N_FFT .. s0+N_FFT+n_g-1], so peak occurs at m = s0!
    # Therefore useful FFT window starts at s0 + n_g (or slightly backed off into CP by e.g. n_g//4).
    backoff = min(16, n_g // 4)
    start = peak_idx + n_g - backoff

    n_syms = min(120, (x.size - start - N_FFT) // n_sym)
    if n_syms < 10:
        print("\nNot enough symbols for integer CFO / pilot check.")
        return

    # Correct fractional CFO across the selected segment
    seg_len = start + n_syms * n_sym + N_FFT
    n_idx = np.arange(seg_len, dtype=np.float64)
    x_corr = x[:seg_len] * np.exp(-1j * 2.0 * np.pi * df_frac * n_idx / FS)

    # Extract 2K FFTs (shifted so DC is at bin 1024)
    Y = np.empty((n_syms, N_FFT), dtype=np.complex128)
    for s in range(n_syms):
        i0 = start + s * n_sym
        Y[s] = np.fft.fftshift(np.fft.fft(x_corr[i0:i0 + N_FFT]))

    # Continual pilots are boosted (+4/3 amplitude, +2.5 dB power) AND temporally constant across symbols!
    # Compute temporal correlation |mean_s(Y[s, k] * conj(Y[s-1, k]))| per bin:
    # For continual pilots (same PRBS phase every symbol), Y[s]*conj(Y[s-1]) adds coherently!
    # For data carriers, it averages to ~0!
    temp_corr = np.abs(np.mean(Y[1:] * np.conj(Y[:-1]), axis=0))
    bin_pwr = np.mean(np.abs(Y) ** 2, axis=0)
    norm_temp = temp_corr / (bin_pwr + 1e-12)

    # Search integer CFO shift delta_k in [-60, +60] carriers (~ +/-200 kHz)
    # Carrier k=0..1704 maps to fftshift bin: (N_FFT//2 - K_DC) + k + delta_k = 172 + k + delta_k
    base_bin = (N_FFT // 2) - K_DC  # 1024 - 852 = 172
    best_dk = 0
    best_val = -1.0
    scores = []
    for dk in range(-60, 61):
        bins = base_bin + CONTINUAL_PILOTS_2K + dk
        if np.any(bins < 0) or np.any(bins >= N_FFT):
            continue
        val = float(np.mean(norm_temp[bins]))
        scores.append((dk, val))
        if val > best_val:
            best_val = val
            best_dk = dk

    med_score = float(np.median([s[1] for s in scores]))
    carrier_spacing = FS / N_FFT
    total_cfo = best_dk * carrier_spacing + df_frac
    print("\n=== Integer CFO & 2K Continual Pilot Check ===")
    print(f"Best integer shift  : {best_dk:+d} carriers ({best_dk * carrier_spacing:+.1f} Hz)")
    print(f"Pilot coherence     : {best_val:.4f} vs background median {med_score:.4f} ({best_val/(med_score+1e-12):.1f}x)")
    print(f"Total estimated CFO : {total_cfo:+.1f} Hz (carrier spacing = {carrier_spacing:.2f} Hz)")

    # Also check boosted power of continual pilots at best_dk
    cp_bins = base_bin + CONTINUAL_PILOTS_2K + best_dk
    all_active = np.arange(base_bin + best_dk, base_bin + best_dk + K_MAX + 1)
    cp_pwr_db = 10.0 * np.log10(np.median(bin_pwr[cp_bins]) + 1e-12)
    data_pwr_db = 10.0 * np.log10(np.median(bin_pwr[all_active]) + 1e-12)
    print(f"Continual pilot boost: {cp_pwr_db - data_pwr_db:+.2f} dB (theoretical 4/3 = +2.50 dB)")


def main() -> int:
    ap = argparse.ArgumentParser(description="Analyze 6 MHz 2K DVB-T cs16 capture")
    ap.add_argument("path", help="Path to .cs16 file")
    ap.add_argument("--max-samples", type=int, default=int(1.0 * FS), help="Max complex samples to load (default: 1.0 s)")
    ap.add_argument("--offset", type=int, default=0, help="Skip initial N complex samples")
    args = ap.parse_args()

    iq = load_cs16(args.path, args.max_samples, args.offset)
    check_health(iq)
    gi_name, n_g, peak_idx, df_frac = detect_gi_and_cfo(iq)
    check_integer_cfo_and_pilots(iq, n_g, peak_idx, df_frac)
    return 0


if __name__ == "__main__":
    sys.exit(main())
