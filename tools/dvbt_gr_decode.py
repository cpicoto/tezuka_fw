#!/usr/bin/env python3
"""Decode a DVB-T 2K capture (.cs16, sampled at the channel's OFDM rate) with GNU Radio's gr-dtv receiver.

An independent receiver for the modes the boards' QPSK-only RX core cannot decode (16-QAM / 64-QAM, FEC 3/4..7/8).
Needs GNU Radio 3.10 with gr-dtv (e.g. a conda env); prints one JSON line with what came out.

  python tools/dvbt_gr_decode.py cap.cs16 --mod 16QAM --fec 2/3 [--gi 1/32] [--decim 3] [--out cap.ts]

The capture is first resampled to the transmitter's sample clock: gr-dtv's symbol acquisition does not follow
a drifting symbol position, and two boards on their own oscillators are 10..30 ppm apart (--no-drift skips it).

--decim 3: a 2 MHz channel captured at the boards' 6.857 MS/s (the receiver wants 8/7 x the bandwidth).
"""
import argparse
import json
import os
import sys
import tempfile


def fix_clock_drift(path, out_path, cp, decim):
    """Resample so the cyclic prefix stays put: returns the drift in ppm that was removed."""
    import numpy as np
    x = np.fromfile(path, dtype=np.int16)
    z = x[0::2].astype(np.float32) + 1j * x[1::2].astype(np.float32)
    n, sym, cpl = len(z), (2048 + cp) * decim, cp * decim

    def cp_pos(b):
        seg = z[b * sym:(b + 3) * sym]
        c = seg[:-2048 * decim] * np.conj(seg[2048 * decim:])
        k = np.abs(np.convolve(c, np.ones(cpl, dtype=np.complex64), "valid")[:sym])
        return int(np.argmax(k))

    nsym = n // sym
    if nsym < 400:
        return None
    b0, b1 = nsym // 10, nsym - nsym // 10 - 3
    d = ((cp_pos(b1) - cp_pos(b0) + sym // 2) % sym) - sym // 2
    ppm = d / float((b1 - b0) * sym)
    m = int(round(n * (1.0 - ppm)))
    if m == n:
        return 0.0
    zf = np.fft.fft(z)
    h = min(n, m) // 2
    yf = np.zeros(m, dtype=np.complex64)
    yf[:h] = zf[:h]; yf[-h:] = zf[-h:]
    y = np.fft.ifft(yf) * (m / float(n))
    o = np.empty(2 * m, dtype=np.int16)
    o[0::2] = np.clip(np.round(y.real), -32768, 32767); o[1::2] = np.clip(np.round(y.imag), -32768, 32767)
    o.tofile(out_path)
    return round(ppm * 1e6, 2)


def ts_stats(path):
    """Packets, transport errors and continuity errors of a decoded TS (first aligned run of 0x47)."""
    d = open(path, "rb").read()
    off = next((o for o in range(188) if len(d) > o + 188 * 8 and all(d[o + 188 * k] == 0x47 for k in range(8))), None)
    if off is None:
        return {"bytes": len(d), "packets": 0, "synced": False}
    n = (len(d) - off) // 188
    sync = tei = tei_late = cc_err = nulls = 0
    last = {}
    pids = {}
    for k in range(n):
        p = d[off + 188 * k: off + 188 * k + 4]
        if p[0] != 0x47:
            continue
        sync += 1
        if p[1] & 0x80:
            tei += 1
            tei_late += 1 if k >= n // 10 else 0     # after the receiver's start-up
            continue
        pid = ((p[1] & 0x1F) << 8) | p[2]
        pids[pid] = pids.get(pid, 0) + 1
        if pid == 0x1FFF:
            nulls += 1
            continue
        if p[3] & 0x10:                              # payload present: the counter must advance by one
            cc = p[3] & 0x0F
            if pid in last and cc != ((last[pid] + 1) & 0x0F) and cc != last[pid]:
                cc_err += 1
            last[pid] = cc
    top = sorted(pids.items(), key=lambda kv: -kv[1])[:6]
    return {"bytes": len(d), "packets": n, "synced": True, "sync_ok": sync, "tei": tei, "tei_after_start": tei_late, "cc_errors": cc_err,
            "null_pkts": nulls, "pids": {f"0x{p:04X}": c for p, c in top}}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("file")
    ap.add_argument("--mod", choices=["QPSK", "16QAM", "64QAM"], required=True)
    ap.add_argument("--fec", choices=["1/2", "2/3", "3/4", "5/6", "7/8"], required=True)
    ap.add_argument("--gi", choices=["1/32", "1/16", "1/8", "1/4"], default="1/32")
    ap.add_argument("--decim", type=int, default=1)
    ap.add_argument("--no-drift", action="store_true", help="do not resample to the transmitter's sample clock")
    ap.add_argument("--out")
    a = ap.parse_args()

    from gnuradio import blocks, dtv, fft, filter as grfilter, gr
    from gnuradio.fft import window

    mod = {"QPSK": dtv.MOD_QPSK, "16QAM": dtv.MOD_16QAM, "64QAM": dtv.MOD_64QAM}[a.mod]
    rate = {"1/2": dtv.C1_2, "2/3": dtv.C2_3, "3/4": dtv.C3_4, "5/6": dtv.C5_6, "7/8": dtv.C7_8}[a.fec]
    gi = {"1/32": dtv.GI_1_32, "1/16": dtv.GI_1_16, "1/8": dtv.GI_1_8, "1/4": dtv.GI_1_4}[a.gi]
    cp = {"1/32": 64, "1/16": 128, "1/8": 256, "1/4": 512}[a.gi]
    out = a.out or os.path.join(tempfile.gettempdir(), "dvbt_gr_decode.ts")

    src, ppm = a.file, None
    if not a.no_drift:
        tmp = out + ".drift.cs16"
        ppm = fix_clock_drift(a.file, tmp, cp, a.decim)
        if ppm:
            src = tmp
    tb = gr.top_block()
    chain = [blocks.file_source(gr.sizeof_short, src, False),
             blocks.interleaved_short_to_complex(False, False, 2048.0)]
    if a.decim > 1:
        taps = grfilter.firdes.low_pass(1.0, 1.0, 0.45 / a.decim, 0.08 / a.decim)
        chain.append(grfilter.fir_filter_ccf(a.decim, taps))
    chain += [dtv.dvbt_ofdm_sym_acquisition(1, 2048, 1705, cp, 30),
              fft.fft_vcc(2048, True, window.rectangular(2048), True, 1),
              dtv.dvbt_demod_reference_signals(gr.sizeof_gr_complex, 2048, 1512, mod, dtv.NH, rate, rate, gi, dtv.T2k, 0, 0),
              dtv.dvbt_demap(1512, mod, dtv.NH, dtv.T2k, 1),
              dtv.dvbt_symbol_inner_interleaver(1512, dtv.T2k, 0),
              dtv.dvbt_bit_inner_deinterleaver(1512, mod, dtv.NH, dtv.T2k),
              blocks.vector_to_stream(gr.sizeof_char, 1512),
              dtv.dvbt_viterbi_decoder(mod, dtv.NH, rate, 768),
              dtv.dvbt_convolutional_deinterleaver(136, 12, 17),
              dtv.dvbt_reed_solomon_dec(2, 8, 0x11d, 255, 239, 8, 51, 8),
              dtv.dvbt_energy_descramble(8),
              blocks.file_sink(gr.sizeof_char, out)]
    chain[-1].set_unbuffered(True)
    tb.connect(*chain)
    tb.run()
    del tb, chain                                # the file source holds the resampled copy open
    if src != a.file:
        import gc
        gc.collect()
        try:
            os.remove(src)
        except OSError:
            pass
    st = ts_stats(out)
    st.update(clock_drift_ppm=ppm, mod=a.mod, fec=a.fec, samples=os.path.getsize(a.file) // 4 // a.decim, ts=out)
    print(json.dumps(st))
    return 0 if st.get("packets") else 1


if __name__ == "__main__":
    sys.exit(main())
