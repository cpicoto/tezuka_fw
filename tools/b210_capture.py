#!/usr/bin/env python3
"""Record IQ with a B210 (python uhd) as cs16, for an independent look at a board's transmission
(tools/iq_analyze.py analyze: MER, CFO, spectrum). Receive only: it never transmits.

  python tools/b210_capture.py --freq 906 --seconds 1 --out cap.cs16 [--fpga usrp_b210_fpga.bin] [--gain 40]

The bench B210 hears the boards over the air on RX2 A (in-room antennas). Samples are scaled to a 12000 peak
(int16), at 6.857143 MS/s by default: the boards' rate, so iq_analyze's DVB-T 2 and 6 MHz paths apply.
Prints one JSON line: {"out", "samples", "rate", "gain", "peak_dbfs_pre_scale", "rms_dbfs_pre_scale"}.
"""
import argparse
import json
import math
import time

import numpy as np
import uhd

FS = 6857143.0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--freq", type=float, required=True, help="MHz")
    ap.add_argument("--rate", type=float, default=FS)
    ap.add_argument("--seconds", type=float, default=1.0)
    ap.add_argument("--gain", type=float, default=40.0)
    ap.add_argument("--bw", type=float, default=7.5e6, help="analog RX bandwidth, Hz")
    ap.add_argument("--antenna", default="RX2")
    ap.add_argument("--channel", type=int, default=0, help="0 = A side (antennas), 1 = B side (coax loop)")
    ap.add_argument("--fpga", help="usrp_b210_fpga.bin (default: UHD's images)")
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    args = f"type=b200,master_clock_rate={a.rate * 4}" + (f",fpga={a.fpga}" if a.fpga else "")
    u = uhd.usrp.MultiUSRP(args)
    ch = a.channel
    u.set_rx_rate(a.rate, ch)
    u.set_rx_freq(uhd.types.TuneRequest(a.freq * 1e6), ch)
    u.set_rx_antenna(a.antenna, ch)
    u.set_rx_bandwidth(a.bw, ch)
    u.set_rx_gain(a.gain, ch)
    time.sleep(0.5)
    n = int(a.rate * a.seconds)
    sa = uhd.usrp.StreamArgs("fc32", "sc16")
    sa.channels = [ch]
    st = u.get_rx_stream(sa)
    buf = np.zeros((1, 8192), dtype=np.complex64)
    x = np.zeros(n, dtype=np.complex64)
    md = uhd.types.RXMetadata()
    cmd = uhd.types.StreamCMD(uhd.types.StreamMode.start_cont)
    cmd.stream_now = True
    got, deadline = 0, time.time() + a.seconds + 10.0
    st.issue_stream_cmd(cmd)
    try:
        while got < n:
            if time.time() > deadline:
                raise SystemExit(f"B210 capture stalled: {got}/{n} samples")
            k = st.recv(buf, md, 1.0)
            if md.error_code not in (uhd.types.RXMetadataErrorCode.none, uhd.types.RXMetadataErrorCode.timeout):
                # an overflow / sample loss leaves a gap; stitching across it would fake a continuous capture
                raise SystemExit(f"B210 receive error {md.error_code} after {got}/{n} samples: capture discarded "
                                 "(lower --rate, use a USB 3 port, or close other USB traffic)")
            k = min(k, n - got)
            x[got:got + k] = buf[0, :k]
            got += k
    finally:
        st.issue_stream_cmd(uhd.types.StreamCMD(uhd.types.StreamMode.stop_cont))
    x = x[int(0.05 * a.rate):]                      # drop the settling start
    pk = float(np.max(np.abs(np.concatenate([x.real, x.imag])))) or 1e-9
    rms = float(np.sqrt(np.mean(np.abs(x) ** 2))) or 1e-9
    iq = np.empty(2 * len(x), dtype=np.int16)
    iq[0::2] = np.round(x.real / pk * 12000.0)
    iq[1::2] = np.round(x.imag / pk * 12000.0)
    iq.tofile(a.out)
    print(json.dumps({"out": a.out, "samples": len(x), "rate": a.rate, "gain": a.gain,
                      "peak_dbfs_pre_scale": round(20 * math.log10(pk), 1), "rms_dbfs_pre_scale": round(20 * math.log10(rms), 1)}))


if __name__ == "__main__":
    main()
