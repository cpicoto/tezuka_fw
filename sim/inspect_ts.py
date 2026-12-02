#!/usr/bin/env python3
"""Inspect decoded 188-byte MPEG-TS packets (sync, continuity counters, PAT/PMT/SDT)."""

import sys
from collections import Counter


def main() -> int:
    path = sys.argv[1] if len(sys.argv) > 1 else "sim/pl_decoded.ts"
    with open(path, "rb") as f:
        data = f.read()

    n_pkts = len(data) // 188
    if n_pkts == 0:
        print("No TS packets.")
        return 1

    pid_cnt = Counter()
    cc_last = {}
    cc_errs = 0
    tei_cnt = 0
    bad_sync = 0
    pat_info = []
    sdt_strings = []

    for i in range(n_pkts):
        pkt = data[i * 188 : (i + 1) * 188]
        if pkt[0] != 0x47:
            bad_sync += 1
            continue
        tei = (pkt[1] >> 7) & 1
        pusi = (pkt[1] >> 6) & 1
        pid = ((pkt[1] & 0x1F) << 8) | pkt[2]
        afc = (pkt[3] >> 4) & 3
        cc = pkt[3] & 0x0F
        if tei:
            tei_cnt += 1
        pid_cnt[pid] += 1

        # Continuity counter check for non-NULL packets carrying payload
        if pid != 0x1FFF and (afc & 1):
            if pid in cc_last:
                exp = (cc_last[pid] + 1) & 0x0F
                if cc != exp:
                    cc_errs += 1
            cc_last[pid] = cc

        # Extract payload start for PAT (0x0000) and SDT (0x0011)
        if pusi and (afc & 1):
            off = 4
            if afc == 3:
                off += 1 + pkt[4]
            if off < 188:
                ptr = pkt[off]
                sec = pkt[off + 1 + ptr :]
                if pid == 0x0000 and len(sec) >= 12 and sec[0] == 0x00 and not pat_info:
                    sec_len = ((sec[1] & 0x0F) << 8) | sec[2]
                    pos = 8
                    end = min(len(sec), 3 + sec_len - 4)
                    while pos + 4 <= end:
                        prog = (sec[pos] << 8) | sec[pos + 1]
                        pmt_pid = ((sec[pos + 2] & 0x1F) << 8) | sec[pos + 3]
                        pat_info.append((prog, pmt_pid))
                        pos += 4
                elif pid == 0x0011 and len(sec) >= 20 and sec[0] == 0x42 and not sdt_strings:
                    # Extract printable ASCII runs from SDT descriptors (provider & service name)
                    cur = []
                    for b in sec[11:]:
                        if 32 <= b <= 126:
                            cur.append(chr(b))
                        else:
                            if len(cur) >= 3:
                                sdt_strings.append("".join(cur))
                            cur = []
                    if len(cur) >= 3:
                        sdt_strings.append("".join(cur))

    print(f"=== MPEG-TS Stream Inspection ({path}) ===")
    print(f"Total 188B packets : {n_pkts} ({len(data):,} bytes)")
    print(f"Sync errors        : {bad_sync} | TEI flags: {tei_cnt} | Continuity errors: {cc_errs}")
    for pid, cnt in sorted(pid_cnt.items()):
        tag = {0x0000: "PAT", 0x0010: "NIT", 0x0011: "SDT", 0x1FFF: "NULL"}.get(pid, "")
        print(f"  PID 0x{pid:04X} ({pid:4d}): {cnt:5d} pkts {tag}")
    if pat_info:
        print(f"PAT programs       : {pat_info}")
    if sdt_strings:
        print(f"SDT ASCII strings  : {sdt_strings}")
    return 0 if (bad_sync == 0 and tei_cnt == 0 and cc_errs == 0) else 1


if __name__ == "__main__":
    sys.exit(main())
