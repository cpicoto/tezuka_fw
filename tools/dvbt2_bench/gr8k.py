#!/usr/bin/env python3
"""GNU Radio 8K DVB-T2 transmitter, the broadcast-like reference of the bench signals.

  gr8k.py in.ts out.cf32 BW(6|1.7) DATA_SYMBOLS FEC_BLOCKS T2_FRAMES

Set like gr-dtv's own V&V example vv005 (8K extended, GI 1/16, PP8, 64800-bit FEC 3/5, rotated,
3 TI blocks, high efficiency mode), but with 64-QAM instead of 256-QAM.
"""
import os
import sys

from gnuradio import blocks, digital, dtv, gr

ts, out, bw = sys.argv[1:4]
nsym, fec, frames = map(int, sys.argv[4:7])
N, S, R, M = dtv.FECFRAME_NORMAL, dtv.STANDARD_DVBT2, dtv.C3_5, dtv.MOD_64QAM
car, fft, gi, pp = dtv.CARRIERS_EXTENDED, dtv.FFTSIZE_8K, dtv.GI_1_16, dtv.PILOT_PP8
pre, ver, rot, off = dtv.PREAMBLE_T2_SISO, dtv.VERSION_111, dtv.ROTATION_ON, dtv.PAPR_OFF
width = {"1.7": dtv.BANDWIDTH_1_7_MHZ, "6": dtv.BANDWIDTH_6_0_MHZ}[bw]
frame = 2048 + (2 + nsym) * 8704
chain = [
    blocks.file_source(1, ts, False),
    dtv.dvb_bbheader_bb(S, N, R, dtv.RO_0_35, dtv.INPUTMODE_HIEFF, dtv.INBAND_OFF, fec, 4000000),
    dtv.dvb_bbscrambler_bb(S, N, R), dtv.dvb_bch_bb(S, N, R), dtv.dvb_ldpc_bb(S, N, R, dtv.MOD_OTHER),
    dtv.dvbt2_interleaver_bb(N, R, M), dtv.dvbt2_modulator_bc(N, M, rot),
    dtv.dvbt2_cellinterleaver_cc(N, M, fec, 3),
    dtv.dvbt2_framemapper_cc(N, R, M, rot, fec, 3, car, fft, gi, dtv.L1_MOD_64QAM, pp, 2, nsym, off,
                             ver, pre, dtv.INPUTMODE_NORMAL, dtv.RESERVED_OFF, dtv.L1_SCRAMBLED_OFF,
                             dtv.INBAND_OFF),
    dtv.dvbt2_freqinterleaver_cc(car, fft, pp, gi, nsym, off, ver, pre),
    dtv.dvbt2_pilotgenerator_cc(car, fft, pp, gi, nsym, off, ver, pre, dtv.MISO_TX1,
                                dtv.EQUALIZATION_OFF, width, 8192),
    digital.ofdm_cyclic_prefixer(8192, 8704, 0, ""),
    dtv.dvbt2_p1insertion_cc(car, fft, gi, nsym, pre, dtv.SHOWLEVELS_OFF, 3.3),
    blocks.head(gr.sizeof_gr_complex, frame * frames), blocks.file_sink(gr.sizeof_gr_complex, out, False)]
tb = gr.top_block()
tb.connect(*chain)
tb.run()
chain[-1].close()
got = os.path.getsize(out) / 8 / frame
if got != frames:
    sys.exit(f"{out}: {got} T2 frames, wanted {frames} (input too short?)")
