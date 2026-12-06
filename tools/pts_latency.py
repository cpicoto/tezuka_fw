#!/usr/bin/env python3
"""Over-the-air latency from the DVB-T daemons' PTS probe logs (app/dvbt/src/dvbt_pts_probe.h).

Usage: pts_latency.py TX_LOG RX_LOG

Each log line is "<monotonic s> <PID> <PTS>". Every video PTS received is matched to the most recent
transmission of the same PTS no more than 30 s earlier; the difference is TX + RF + repeater + RX.
Output: one line per transmission (received frames separated by a gap of more than 2 s).
"""
import bisect
import statistics
import sys

MAX_DELAY_S = 30.0
GAP_S = 2.0


def read(path):
    rows = []
    with open(path) as f:
        for line in f:
            parts = line.split()
            if len(parts) == 3:
                rows.append((float(parts[0]), int(parts[1]), int(parts[2])))
    return rows


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    tx, rx = read(sys.argv[1]), read(sys.argv[2])
    sent = {}
    for t, _pid, pts in tx:
        sent.setdefault(pts, []).append(t)

    sessions, cur, last_t, unmatched = [], [], None, 0
    for t, _pid, pts in rx:
        if last_t is not None and t - last_t > GAP_S and cur:
            sessions.append(cur)
            cur = []
        last_t = t
        times = sent.get(pts)
        if not times:
            unmatched += 1
            continue
        i = bisect.bisect_right(times, t) - 1
        if i < 0 or t - times[i] > MAX_DELAY_S:
            unmatched += 1
            continue
        cur.append((t, t - times[i]))
    if cur:
        sessions.append(cur)

    print(f"TX video PES: {len(tx)}, RX video PES: {len(rx)}, RX not matched: {unmatched}")
    for n, s in enumerate(sessions, 1):
        d = [x[1] * 1000.0 for x in s]
        print(f"#{n} t={s[0][0]:.1f}..{s[-1][0]:.1f}: {len(d)} frames, delay ms "
              f"first {d[0]:.0f}, min {min(d):.0f}, median {statistics.median(d):.0f}, "
              f"max {max(d):.0f}, last {d[-1]:.0f}")


if __name__ == "__main__":
    main()
