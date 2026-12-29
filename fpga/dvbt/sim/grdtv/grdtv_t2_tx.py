#!/usr/bin/env python3
"""gr-dtv DVB-T2 2K transmitter (no GUI): TS in, baseband IQ out, with stage dumps.

The chain of gr-dtv's own vv010-2kfft.grc example, set to the mode of the DVB-T2 plan
(doc/dvbt2/implementation_plan.md, section 4): T2-Base, SISO, one PLP, normal mode, 2K FFT,
16k FEC frames, no PAPR reduction, no time interleaving by default.

  BB header, BB scrambler, BCH, LDPC, bit interleaver, mapper, cell/time interleaver,
  frame mapper (L1-pre, L1-post, P2), frequency interleaver, pilots + IFFT, cyclic prefix,
  P1 insertion.

  grdtv_t2_tx.py out.cs16 [--mod qpsk] [--rate 1/2] [--gi 1/32] [--pp 4] [--symbols 200]
                 [--fecblocks N] [--tiblocks 0] [--rotation] [--l1mod bpsk] [--frames 4]
                 [--bw 6] [--ts in.ts] [--rms 2000] [--dump DIR]

--symbols is the number of data symbols of a T2 frame (L_data, the P2 symbols excluded).
Without --fecblocks the frame is filled with as many FEC blocks as fit. The sample rate is
8/7 x bandwidth x 1e6 (48/7 MS/s at 6 MHz); --bw only sets the L1 bandwidth field and the
printed figures. Without --ts the input is tb_tx_core's test pattern (grdtv_common.test_ts).

--dump DIR writes every stage of the first --frames T2 frames, for bit-exact checks of our
own transmit chain (see t2_dims.json there for the sizes):
  00_ts.u8          transport stream bytes
  01_bbheader.u8    BB frames, one bit per byte, Kbch bits each
  02_bbscrambler.u8 the same, scrambled
  03_bch.u8         Nbch bits per frame
  04_ldpc.u8        16200 bits per frame
  05_bitint.u8      cell labels after the bit interleaver and demultiplexer
  06_cells.cf32     constellation cells
  07_cellint.cf32   after the cell and time interleaver, one T2 frame of PLP cells at a time
  08_framemap.cf32  T2 frames of cells: L1-pre, L1-post, PLP, dummy cells
  09_freqint.cf32   after the frequency interleaver
  10_ofdm.cf32      time-domain symbols of 2048 samples (pilots inserted, no guard interval)
  11_iq.cf32        the transmitted signal: P1, P2 and data symbols with guard intervals

Run with GNU Radio 3.10 python3 (WSL) or conda run -n gnuradio python (Windows).
"""
import argparse
import json
import math
import os
import sys
import tempfile

import numpy as np
from gnuradio import blocks, digital, dtv, gr

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from grdtv_common import test_ts, write_iq  # noqa: E402

FFT = 2048
P1_LEN = 2048
N_P2 = 8            # P2 symbols of a 2K frame
C_P2 = 1118         # data cells of one 2K P2 symbol, SISO
L1PRE_CELLS = 1840
KBCH = {"1/2": 7032, "3/5": 9552, "2/3": 10632, "3/4": 11712, "4/5": 12432, "5/6": 13152,
        "1/3": 5232, "2/5": 6312}
NBCH_PARITY = 168
MODS = {"qpsk": (dtv.MOD_QPSK, 2), "16qam": (dtv.MOD_16QAM, 4),
        "64qam": (dtv.MOD_64QAM, 6), "256qam": (dtv.MOD_256QAM, 8)}
RATES = {"1/2": dtv.C1_2, "3/5": dtv.C3_5, "2/3": dtv.C2_3, "3/4": dtv.C3_4,
         "4/5": dtv.C4_5, "5/6": dtv.C5_6, "1/3": dtv.C1_3, "2/5": dtv.C2_5}
LITE_RATES = ("1/3", "2/5")   # these exist in the T2-Lite profile only (version 1.3.1): they select it
GIS = {"1/32": (dtv.GI_1_32, 32), "1/16": (dtv.GI_1_16, 16), "1/8": (dtv.GI_1_8, 8),
       "1/4": (dtv.GI_1_4, 4)}
L1MODS = {"bpsk": (dtv.L1_MOD_BPSK, 1), "qpsk": (dtv.L1_MOD_QPSK, 2),
          "16qam": (dtv.L1_MOD_16QAM, 4), "64qam": (dtv.L1_MOD_64QAM, 6)}
BWS = {"1.7": (dtv.BANDWIDTH_1_7_MHZ, 131e6 / 71), "5": (dtv.BANDWIDTH_5_0_MHZ, 40e6 / 7),
       "6": (dtv.BANDWIDTH_6_0_MHZ, 48e6 / 7), "7": (dtv.BANDWIDTH_7_0_MHZ, 8e6),
       "8": (dtv.BANDWIDTH_8_0_MHZ, 64e6 / 7)}
# 2K, normal carriers, no tone reservation: (data cells of a data symbol, cells of the frame
# closing symbol, data cells in it), from gr-dtv's frame mapper (EN 302 755 tables 47 to 49)
PP_2K = {1: (1522, 1136, 804), 2: (1532, 1420, 1309), 3: (1596, 1420, 980),
         4: (1602, 1562, 1415), 5: (1632, 1562, 1088), 7: (1646, 1632, 1396)}
# guard interval / pilot pattern pairs that end without a frame closing symbol (SISO)
NO_CLOSING = {("1/32", 4), ("1/16", 2)}
# pairs EN 302 755 table 52 allows for 2K SISO
ALLOWED_2K = {"1/32": (4, 7), "1/16": (4, 5), "1/8": (2, 3), "1/4": (1,)}


def t2_dims(mod, rate, gi, pp, symbols, fecblocks, l1mod, bw):
    """Sizes of one T2 frame, the way gr-dtv's blocks compute them."""
    bits = MODS[mod][1]
    cells_per_block = 16200 // bits
    c_data, n_fc, c_fc = PP_2K[pp]
    if (gi, pp) in NO_CLOSING:
        n_fc = c_fc = 0
    eta = L1MODS[l1mod][1]
    n_punc_temp = (6 * (7032 - 350)) // 5
    n_post_temp = 350 + NBCH_PARITY + 9000 - n_punc_temp
    n_post = math.ceil(n_post_temp / (eta * N_P2)) * eta * N_P2
    l1post_cells = n_post // eta
    if n_fc == 0:
        frame_cells = N_P2 * C_P2 + symbols * c_data
    else:
        frame_cells = N_P2 * C_P2 + (symbols - 1) * c_data + n_fc
    room = frame_cells - L1PRE_CELLS - l1post_cells - (n_fc - c_fc)
    max_blocks = room // cells_per_block
    if fecblocks is None:
        fecblocks = max_blocks
    fs = BWS[bw][1]
    sym_len = FFT + FFT // GIS[gi][1]
    frame_samples = P1_LEN + (N_P2 + symbols) * sym_len
    frame_s = frame_samples / fs
    kbch = KBCH[rate]
    return dict(
        mod=mod, rate=rate, gi=gi, pp=pp, l1mod=l1mod, bw=bw, symbols=symbols,
        bits_per_cell=bits, cells_per_block=cells_per_block, kbch=kbch,
        nbch=kbch + NBCH_PARITY, nldpc=16200, fecblocks=fecblocks, max_fecblocks=max_blocks,
        l1pre_cells=L1PRE_CELLS, l1post_cells=l1post_cells, frame_cells=frame_cells,
        closing_symbol=bool(n_fc), dummy_cells=room - fecblocks * cells_per_block,
        sym_len=sym_len, frame_samples=frame_samples, sample_rate=fs,
        frame_ms=1e3 * frame_s, ts_bitrate=fecblocks * (kbch - 80) / frame_s)


def run_tx(ts_path, out_cf32, d, tiblocks, rotation, dump=None):
    tb = gr.top_block()
    m = MODS[d["mod"]][0]
    r = RATES[d["rate"]]
    g = GIS[d["gi"]][0]
    pp = getattr(dtv, "PILOT_PP%d" % d["pp"])
    l1 = L1MODS[d["l1mod"]][0]
    rot = dtv.ROTATION_ON if rotation else dtv.ROTATION_OFF
    fs_, fb, ns = dtv.FECFRAME_SHORT, d["fecblocks"], d["symbols"]
    car, fft, pre, ver = dtv.CARRIERS_NORMAL, dtv.FFTSIZE_2K, dtv.PREAMBLE_T2_SISO, dtv.VERSION_111
    if d["rate"] in LITE_RATES:
        pre, ver = dtv.PREAMBLE_T2_LITE_SISO, dtv.VERSION_131

    src = blocks.file_source(gr.sizeof_char, ts_path, False)
    bbh = dtv.dvb_bbheader_bb(dtv.STANDARD_DVBT2, fs_, r, dtv.RO_0_35, dtv.INPUTMODE_NORMAL,
                              dtv.INBAND_OFF, fb, int(d["ts_bitrate"]))
    bbs = dtv.dvb_bbscrambler_bb(dtv.STANDARD_DVBT2, fs_, r)
    bch = dtv.dvb_bch_bb(dtv.STANDARD_DVBT2, fs_, r)
    ldpc = dtv.dvb_ldpc_bb(dtv.STANDARD_DVBT2, fs_, r, dtv.MOD_OTHER)
    bil = dtv.dvbt2_interleaver_bb(fs_, r, m)
    mp = dtv.dvbt2_modulator_bc(fs_, m, rot)
    cil = dtv.dvbt2_cellinterleaver_cc(fs_, m, fb, tiblocks)
    fm = dtv.dvbt2_framemapper_cc(fs_, r, m, rot, fb, tiblocks, car, fft, g, l1, pp, 2, ns,
                                  dtv.PAPR_OFF, ver, pre, dtv.INPUTMODE_NORMAL,
                                  dtv.RESERVED_OFF, dtv.L1_SCRAMBLED_OFF, dtv.INBAND_OFF)
    fil = dtv.dvbt2_freqinterleaver_cc(car, fft, pp, g, ns, dtv.PAPR_OFF, ver, pre)
    pg = dtv.dvbt2_pilotgenerator_cc(car, fft, pp, g, ns, dtv.PAPR_OFF, ver, pre, dtv.MISO_TX1,
                                     dtv.EQUALIZATION_OFF, BWS[d["bw"]][0], FFT)
    cp = digital.ofdm_cyclic_prefixer(FFT, d["sym_len"], 0, "")
    p1 = dtv.dvbt2_p1insertion_cc(car, fft, g, ns, pre, dtv.SHOWLEVELS_OFF, 3.3)
    snk = blocks.file_sink(gr.sizeof_gr_complex, out_cf32, False)
    snk.set_unbuffered(False)
    tb.connect(src, bbh, bbs, bch, ldpc, bil, mp, cil, fm, fil, pg, cp, p1, snk)
    if dump:
        taps = [("01_bbheader.u8", bbh, gr.sizeof_char), ("02_bbscrambler.u8", bbs, gr.sizeof_char),
                ("03_bch.u8", bch, gr.sizeof_char), ("04_ldpc.u8", ldpc, gr.sizeof_char),
                ("05_bitint.u8", bil, gr.sizeof_char), ("06_cells.cf32", mp, gr.sizeof_gr_complex),
                ("07_cellint.cf32", cil, gr.sizeof_gr_complex),
                ("08_framemap.cf32", fm, gr.sizeof_gr_complex),
                ("09_freqint.cf32", fil, gr.sizeof_gr_complex),
                ("10_ofdm.cf32", pg, gr.sizeof_gr_complex * FFT)]
        for name, blk, size in taps:
            s = blocks.file_sink(size, os.path.join(dump, name), False)
            s.set_unbuffered(False)
            tb.connect(blk, s)
    tb.run()


def trim(path, dtype, count):
    """Keep the first `count` items of a dump (the blocks before the frame mapper run ahead)."""
    a = np.fromfile(path, dtype=dtype)
    if a.size < count:
        raise SystemExit(f"{path}: {a.size} items, expected {count}")
    a[:count].tofile(path)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out", help="output IQ, .cs16 or .cf32")
    ap.add_argument("--mod", choices=list(MODS), default="qpsk")
    ap.add_argument("--rate", choices=list(RATES), default="1/2")
    ap.add_argument("--gi", choices=list(GIS), default="1/32")
    ap.add_argument("--pp", type=int, choices=sorted(PP_2K), default=4)
    ap.add_argument("--symbols", type=int, default=200, help="data symbols per T2 frame")
    ap.add_argument("--fecblocks", type=int, help="FEC blocks per T2 frame (default: as many as fit)")
    ap.add_argument("--tiblocks", type=int, default=0, help="time interleaver blocks per frame, 0 = off")
    ap.add_argument("--rotation", action="store_true", help="rotated constellation")
    ap.add_argument("--l1mod", choices=list(L1MODS), default="bpsk", help="L1-post constellation")
    ap.add_argument("--bw", choices=list(BWS), default="6")
    ap.add_argument("--frames", type=int, default=4, help="T2 frames to generate")
    ap.add_argument("--ts", help="input TS file instead of the test pattern")
    ap.add_argument("--rms", type=float, default=2000.0, help="cs16 RMS in LSB")
    ap.add_argument("--dump", help="directory for the stage dumps")
    ap.add_argument("--force", action="store_true", help="allow a GI / pilot pair outside table 52")
    a = ap.parse_args()

    if a.pp not in ALLOWED_2K[a.gi] and not a.force:
        raise SystemExit(f"GI {a.gi} with PP{a.pp} is not a 2K SISO pair "
                         f"(allowed: {', '.join('PP%d' % p for p in ALLOWED_2K[a.gi])}); --force to try")
    d = t2_dims(a.mod, a.rate, a.gi, a.pp, a.symbols, a.fecblocks, a.l1mod, a.bw)
    if d["fecblocks"] < 1 or d["fecblocks"] > d["max_fecblocks"]:
        raise SystemExit(f"{d['fecblocks']} FEC blocks do not fit (1 to {d['max_fecblocks']})")
    if d["fecblocks"] > 1023:
        raise SystemExit("more than 1023 FEC blocks per frame (PLP_NUM_BLOCKS is 10 bits)")
    if d["frame_ms"] > 250.0:
        raise SystemExit(f"T2 frame of {d['frame_ms']:.1f} ms is over the 250 ms limit")
    d.update(tiblocks=a.tiblocks, rotation=a.rotation, frames=a.frames)

    # the frame mapper only outputs whole frames; two more frames of input flush the chain
    bits_per_frame = d["fecblocks"] * (d["kbch"] - 80)
    pkts = (a.frames + 2) * bits_per_frame // 1504 + 2
    if a.dump:
        os.makedirs(a.dump, exist_ok=True)
    with tempfile.TemporaryDirectory() as td:
        ts_path = a.ts
        if not ts_path:
            ts_path = os.path.join(a.dump or td, "00_ts.u8")
            test_ts(pkts).tofile(ts_path)
        tmp = os.path.join(td, "out.cf32")
        run_tx(ts_path, tmp, d, a.tiblocks, a.rotation, a.dump)
        z = np.fromfile(tmp, dtype=np.complex64)
    n = z.size // d["frame_samples"]
    if n < a.frames:
        raise SystemExit(f"only {n} of {a.frames} T2 frames came out (input too short?)")
    z = z[:a.frames * d["frame_samples"]]
    write_iq(a.out, z, rms=a.rms)
    if a.dump:
        fb, f = d["fecblocks"] * a.frames, a.frames
        trim(os.path.join(a.dump, "01_bbheader.u8"), np.uint8, fb * d["kbch"])
        trim(os.path.join(a.dump, "02_bbscrambler.u8"), np.uint8, fb * d["kbch"])
        trim(os.path.join(a.dump, "03_bch.u8"), np.uint8, fb * d["nbch"])
        trim(os.path.join(a.dump, "04_ldpc.u8"), np.uint8, fb * 16200)
        trim(os.path.join(a.dump, "05_bitint.u8"), np.uint8, fb * d["cells_per_block"])
        trim(os.path.join(a.dump, "06_cells.cf32"), np.complex64, fb * d["cells_per_block"])
        trim(os.path.join(a.dump, "07_cellint.cf32"), np.complex64, fb * d["cells_per_block"])
        trim(os.path.join(a.dump, "08_framemap.cf32"), np.complex64, f * d["frame_cells"])
        trim(os.path.join(a.dump, "09_freqint.cf32"), np.complex64, f * d["frame_cells"])
        trim(os.path.join(a.dump, "10_ofdm.cf32"), np.complex64, f * (N_P2 + d["symbols"]) * FFT)
        z.tofile(os.path.join(a.dump, "11_iq.cf32"))
        with open(os.path.join(a.dump, "t2_dims.json"), "w") as fh:
            json.dump(d, fh, indent=1)
    print(f"[grdtv_t2_tx] {a.mod} {a.rate} GI {a.gi} PP{a.pp} {a.bw} MHz: {a.frames} T2 frames of "
          f"{N_P2}+{a.symbols} symbols ({d['frame_ms']:.1f} ms), {d['fecblocks']} FEC blocks "
          f"(max {d['max_fecblocks']}), {d['dummy_cells']} dummy cells, "
          f"TS {d['ts_bitrate'] / 1e3:.1f} kbit/s, {z.size} samples -> {a.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
