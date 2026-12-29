#!/usr/bin/env python3
"""A board that is off the air must send nothing while its receiver searches (doc/tx_calibration_bursts.md).
Use: tx_off_bursts.py BOARD LISTENER [seconds, default 45]     (ssh as root with a key to both)
BOARD searches in Automatic, off the air; LISTENER is tuned to BOARD's transmit frequency. Only reads, on both boards.
Exit code: 0 no burst, 1 bursts, 2 the measurement says nothing."""
import subprocess, sys, threading, time

IIO = "/sys/bus/iio/devices/iio:device0"
LOOP = "cd %s; e=$(($(cut -d. -f1 /proc/uptime)+%d)); while [ $(cut -d. -f1 /proc/uptime) -lt $e ]; do %s; done"
READ_RX = "read x < in_voltage0_rssi; echo $x"
READ_TX = ("read c < in_voltage_sampling_frequency; read w < in_voltage_rf_bandwidth; read f < out_altvoltage1_TX_LO_frequency; "
           "read p < out_altvoltage1_TX_LO_powerdown; read m < calib_mode; echo $c $w $f $p $m")


def bursts(rssi, limit=6.0, gap=0.3):
    """[(time, dB above the background)] of (time, level) samples; the driver's rssi is dB below full scale."""
    mid = sorted(x for _, x in rssi)[len(rssi) // 2]
    out = []
    for t, x in rssi:
        if x < mid - limit:
            if out and t - out[-1][1] < gap:
                out[-1][1:] = [t, max(out[-1][2], mid - x)]
            else:
                out.append([t, t, mid - x])
    return [(a, d) for a, _, d in out]


def changes(states):
    """times at which the sample clock changed"""
    return [b[0] for a, b in zip(states, states[1:]) if a[1] != b[1]]


def run(host, what, secs, out):
    p = subprocess.Popen(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", "root@" + host, LOOP % (IIO, secs, what)],
                         stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, bufsize=1)
    for line in p.stdout:
        if line.strip():
            out.append((time.time(), line.split()))


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    secs = int(sys.argv[3]) if len(sys.argv) > 3 else 45
    rx, tx = [], []
    th = [threading.Thread(target=run, args=a, daemon=True) for a in ((sys.argv[2], READ_RX, secs, rx), (sys.argv[1], READ_TX, secs, tx))]
    for t in th: t.start()
    for t in th: t.join(secs + 20)
    if len(rx) < 10 * secs or len(tx) < 10 * secs:
        print("too few samples: %d from the listener, %d from the board" % (len(rx), len(tx))); return 2
    if any(s[3] != "1" for _, s in tx):
        print("the board was on the air"); return 2
    found = bursts([(t, float(s[0])) for t, s in rx])
    turns = changes([(t, s[0]) for t, s in tx])
    near = sum(any(abs(t - c) < 0.6 for c in turns) for t, _ in found)
    print("TX LO %.3f MHz, calib_mode %s" % (int(tx[-1][1][2]) / 1e6, "/".join(sorted({s[4] for _, s in tx}))))
    print("%d s: %d clock changes, %d bursts, %d of them at a clock change%s" % (secs, len(turns), len(found), near,
          ", up to %.0f dB above the background" % max(d for _, d in found) if found else ""))
    if found:
        print("FAIL"); return 1
    if len(turns) < 4:
        print("no result: the receiver of the board did not search"); return 2
    print("PASS"); return 0


if __name__ == "__main__":
    sys.exit(main())
