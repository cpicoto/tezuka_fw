#!/usr/bin/env python3
"""Plays a bench signal on a USRP B210. WITH --transmit THIS PUTS A SIGNAL ON THE AIR.

  b210_play.py FILE.cs16                                             check only, transmitter not used
  b210_play.py FILE.cs16 --transmit --mhz F --gain G --sec N [--record RXGAIN] [--lo-offset MHZ]

Sends from the TX/RX port of RF A, 300 s at most, looping the file. The licensed operator decides
frequency, level and time: none of them has a default. --record also receives 3 s on RX2 of RF A
into FILE.own.cs16, to decode with t2_rx_model. --lo-offset puts the local oscillator beside the
signal: the bench B210 leaks a carrier there, 5 dB under a 1.7 MHz signal at gain 72 and only 1 dB at
gain 50, which keeps our receiver from locking (issue 61). The carrier is then at F + MHZ instead: it is
still on the air, so that frequency needs the operator's OK too. The name must end in _6.cs16 or _1.7.cs16.
B210_FPGA names the FPGA image of a clone board (a stock B210 needs none).
Windows: run with the UHD environment's python and its Library/bin on PATH.
"""
import argparse
import os
import re
import sys
import threading
import time

import numpy as np
import uhd

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("file")
ap.add_argument("--transmit", action="store_true")
ap.add_argument("--mhz", type=float)
ap.add_argument("--gain", type=float)
ap.add_argument("--sec", type=float)
ap.add_argument("--record", type=float, metavar="RXGAIN")
ap.add_argument("--lo-offset", type=float, default=0.0, metavar="MHZ")
a = ap.parse_args()
m = re.search(r"_(6|1\.7)\.cs16$", a.file)
if not m:
    sys.exit("the file name must end in _6.cs16 or _1.7.cs16")
if not -5 <= a.lo_offset <= 5:
    sys.exit("--lo-offset is -5 to 5 MHz")
if a.transmit and (None in (a.mhz, a.gain, a.sec) or not 0 < a.sec <= 300 or not 0 <= a.gain <= 89):
    sys.exit("--transmit needs --mhz, --gain 0..89 and --sec up to 300")
fs, mult, filt = {"6": (48e6 / 7, 8, 6e6), "1.7": (131e6 / 71, 32, 2e6)}[m[1]]
iq = np.fromfile(a.file, np.int16)
z = iq.view(np.int32)       # one 32-bit word per I/Q pair
peak = 20 * np.log10(np.abs(iq.astype(np.int32)).max() / 32768)
print(f"{a.file}: {z.size / fs:.2f} s, peak {peak:.1f} dBFS")
args = f"type=b200,master_clock_rate={fs * mult}"
if os.environ.get("B210_FPGA"):
    args += ",fpga=" + os.environ["B210_FPGA"]
u = uhd.usrp.MultiUSRP(args)
if not a.transmit:
    u.set_rx_rate(fs, 0)
    got = u.get_rx_rate(0)
    print(f"sample rate {got:.1f}, {1e6 * (got / fs - 1):+.2f} ppm off; check only, nothing sent")
    sys.exit(0)


def record():
    time.sleep(2.0)
    sa = uhd.usrp.StreamArgs("sc16", "sc16")
    sa.channels = [0]
    rs = u.get_rx_stream(sa)
    want, got, errs, t = int(fs * 3), 0, 0, time.time()
    out, buf = np.zeros(want, np.int32), np.zeros((1, rs.get_max_num_samps() * 8), np.int32)
    md = uhd.types.RXMetadata()
    cmd = uhd.types.StreamCMD(uhd.types.StreamMode.start_cont)
    cmd.stream_now = True
    rs.issue_stream_cmd(cmd)
    while got < want and time.time() - t < 8:
        k = min(rs.recv(buf, md, 1.0), want - got)
        errs += md.error_code != uhd.types.RXMetadataErrorCode.none
        out[got:got + k] = buf[0, :k]
        got += k
    rs.issue_stream_cmd(uhd.types.StreamCMD(uhd.types.StreamMode.stop_cont))
    out[:got].tofile(a.file[:-5] + ".own.cs16")
    print(f"recorded {got / fs:.2f} s, {errs} errors")


tune = uhd.types.TuneRequest(a.mhz * 1e6)
txtune = uhd.types.TuneRequest(a.mhz * 1e6, a.lo_offset * 1e6) if a.lo_offset else tune
u.set_tx_rate(fs, 0)
u.set_tx_bandwidth(filt + 2e6 * abs(a.lo_offset), 0)
u.set_tx_antenna("TX/RX", 0)
u.set_tx_gain(a.gain, 0)
u.set_tx_freq(txtune, 0)
if a.record is not None:
    u.set_rx_rate(fs, 0)
    u.set_rx_bandwidth(filt, 0)
    u.set_rx_antenna("RX2", 0)
    u.set_rx_gain(a.record, 0)
    u.set_rx_freq(tune, 0)
time.sleep(0.3)
sa = uhd.usrp.StreamArgs("sc16", "sc16")
sa.channels = [0]
st = u.get_tx_stream(sa)
rec = None
if a.record is not None:
    rec = threading.Thread(target=record)
    rec.start()
md = uhd.types.TXMetadata()
md.start_of_burst, md.end_of_burst, md.has_time_spec = True, False, False
ev = uhd.types.TXAsyncMetadata()
blk, pos, sent, under, t0 = st.get_max_num_samps() * 32, 0, 0, 0, time.time()
print(f"ON AIR {a.mhz} MHz, gain {a.gain}, {a.sec:.0f} s" + (f", carrier leak at {a.mhz + a.lo_offset} MHz" if a.lo_offset else ""), flush=True)
try:
    while sent < a.sec * fs and time.time() - t0 < a.sec + 2:
        c = z[pos:pos + blk]
        pos = (pos + c.size) % z.size
        k = st.send(c.reshape(1, -1), md, 1.0)
        md.start_of_burst = False
        sent += k
        if k != c.size:
            print("short send, stopping")
            break
        while st.recv_async_msg(ev, 0.0):
            under += "underflow" in str(ev.event_code)
finally:
    md.end_of_burst = True
    st.send(np.zeros((1, 1), np.int32), md, 1.0)
    time.sleep(0.2)
    u.set_tx_gain(0, 0)
    print(f"OFF AIR after {time.time() - t0:.1f} s, {under} underruns", flush=True)
if rec:
    rec.join()
