#!/usr/bin/env python3
"""A board that is off the air must send nothing while its receiver searches (doc/tx_calibration_bursts.md).
Use: tx_off_bursts.py BOARD LISTENER [seconds, default 45]     (ssh as root with a key to both)
BOARD searches in Automatic, off the air; LISTENER is tuned to BOARD's transmit frequency. Only reads, on both boards.
--self-test checks the judgement on made-up samples, without a board.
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
    out.append((time.time(), p.wait()))      # the last entry: how it ended


def incomplete(name, samples, end, secs):
    """What is wrong with a recording, "" if it covers the whole time."""
    if end != 0:
        return "the connection to %s broke off (%s)" % (name, end)
    if len(samples) < 10 * secs:
        return "only %d samples from %s" % (len(samples), name)
    t = [x[0] for x in samples]
    if t[-1] - t[0] < secs - 3:
        return "%s was read for %.0f s of %d" % (name, t[-1] - t[0], secs)
    gap = max(b - a for a, b in zip(t, t[1:]))
    return "%s was not read for %.1f s" % (name, gap) if gap > 1.5 else ""


def judge(rx, rx_end, tx, tx_end, secs):
    """(exit code, text). A burst counts whatever else is wrong; "no burst" only from two whole recordings."""
    if any(s[3] != "1" for _, s in tx):
        return 2, "the board was on the air"
    found = bursts([(t, float(s[0])) for t, s in rx]) if rx else []
    # clock changes while the listener did not listen say nothing
    turns = [t for t in changes([(t, s[0]) for t, s in tx]) if rx and rx[0][0] <= t <= rx[-1][0]]
    near = sum(any(abs(t - c) < 0.6 for c in turns) for t, _ in found)
    text = "%d s: %d clock changes, %d bursts, %d of them at a clock change%s" % (secs, len(turns), len(found), near,
           ", up to %.0f dB above the background" % max(d for _, d in found) if found else "")
    bad = incomplete("the listener", rx, rx_end, secs) or incomplete("the board", tx, tx_end, secs)
    if bad:
        return 2, text + "\nno result: " + bad
    if found:
        return 1, text + "\nFAIL"
    if len(turns) < 4:
        return 2, text + "\nno result: the receiver of the board did not search"
    return 0, text + "\nPASS"


def self_test():
    n, secs = 0, 20
    tx = [(i / 50, [str(1 + i // 125 % 2), "0", "0", "1", "auto"]) for i in range(50 * secs)]     # a change every 2.5 s
    quiet = [(i / 50, ["100"]) for i in range(50 * secs)]
    burst = [(t, ["70"] if 2.5 <= t % 5 < 2.6 else x) for t, x in quiet]
    still = [(t, ["1"] + s[1:]) for t, s in tx]
    for name, want, a in (
            ("quiet", 0, (quiet, 0, tx, 0)), ("bursts", 1, (burst, 0, tx, 0)), ("no search", 2, (quiet, 0, still, 0)),
            ("the listener's connection breaks at the end", 2, (quiet, 255, tx, 0)), ("the board's does", 2, (quiet, 0, tx, 255)),
            ("the listener stops half way", 2, (quiet[:500], 0, tx, 0)), ("the board does", 2, (quiet, 0, tx[:500], 0)),
            ("a hole in the listener's samples", 2, (quiet[:300] + quiet[400:], 0, tx, 0)), ("no samples", 2, ([], 255, tx, 0)),
            ("on the air", 2, (quiet, 0, [(t, s[:3] + ["0", "auto"]) for t, s in tx], 0)),
            ("changes only before the listener starts", 2, ([(t + 20, x) for t, x in quiet], 0, tx, 0))):
        got = judge(*a, secs)[0]
        print("%s  %s" % ("PASS" if got == want else "FAIL (%s, wanted %s)" % (got, want), name))
        n += got != want
    return 1 if n else 0


def main():
    if sys.argv[1:] == ["--self-test"]:
        return self_test()
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    secs = int(sys.argv[3]) if len(sys.argv) > 3 else 45
    rx, tx = [], []
    th = [threading.Thread(target=run, args=a, daemon=True) for a in ((sys.argv[2], READ_RX, secs, rx), (sys.argv[1], READ_TX, secs, tx))]
    for t in th: t.start()
    for t in th: t.join(secs + 20)
    ends = [x.pop()[1] if x and isinstance(x[-1][1], int) else "no end" for x in (rx, tx)]
    code, text = judge(list(rx), ends[0], list(tx), ends[1], secs)
    if tx:
        print("TX LO %.3f MHz, calib_mode %s" % (int(tx[-1][1][2]) / 1e6, "/".join(sorted({s[4] for _, s in tx}))))
    print(text)
    return code


if __name__ == "__main__":
    sys.exit(main())
