#!/usr/bin/env python3
"""Helper of codec2.sh. Reads a transport stream with Codec 2 voice by doc/dvbt_codec2_voice.md, with no code of the encoder.

codec2_check.py read <in.ts> <mode> <callsign> <ref.bit>...
    every over in the stream against the output of the library's own c2enc for the same sound; PTS, PCR, counters
codec2_check.py bits <in.ts> <out>        the codec frames of all overs, for c2dec
codec2_check.py live <UDP port> <control socket> <UDP port of the stream> <out.ts> <in.raw>
    talks to a running dvbt_c2enc as an app does, and saves the stream
"""
import os
import socket
import struct
import sys
import time

MODES = {0: ("3200", 64, 20), 1: ("2400", 48, 20), 2: ("1600", 64, 40), 3: ("1400", 56, 40), 4: ("1300", 52, 40), 5: ("1200", 48, 40), 8: ("700C", 28, 40)}
SET = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/."
bad = 0


def check(what, ok, seen=""):
    global bad
    bad += not ok
    print("%s  %s%s" % ("PASS" if ok else "FAIL", what, "" if ok else "  | %s" % (seen,)), flush=True)


def packets(path):
    d = open(path, "rb").read()
    assert len(d) % 188 == 0 and all(d[i] == 0x47 for i in range(0, len(d), 188)), "not a transport stream"
    return [d[i:i + 188] for i in range(0, len(d), 188)]


def pid(p):
    return (p[1] & 31) << 8 | p[2]


def read(path):
    """PAT, PMT, then the units: (pts, pcr before it, flags, mode, count, first, callsign, bits as text)"""
    pk = packets(path)
    pmts = set()
    es = clock = None
    for p in pk:
        if pid(p) == 0:
            s = p[5:]
            n = (s[1] & 15) << 8 | s[2]
            pmts |= {(s[i + 2] & 31) << 8 | s[i + 3] for i in range(8, n - 1, 4) if s[i] << 8 | s[i + 1]}
        elif pid(p) in pmts and p[1] & 0x40:
            s = p[5:]
            n = (s[1] & 15) << 8 | s[2]
            i = 12 + ((s[10] & 15) << 8 | s[11])
            while i < n - 1:
                dl = (s[i + 3] & 15) << 8 | s[i + 4]
                if s[i] == 6 and b"\x05\x04WC2A" in s[i + 5:i + 5 + dl]:
                    es, clock = (s[i + 1] & 31) << 8 | s[i + 2], (s[8] & 31) << 8 | s[9]
                i += 5 + dl
    units, pcr, cc, lost = [], None, None, 0
    for p in pk:
        if pid(p) == clock and p[3] & 0x20 and p[4] and p[5] & 0x10:
            pcr = int.from_bytes(p[6:11], "big") >> 7
        if pid(p) != es:
            continue
        assert p[1] & 0x40 and p[3] & 0x30 == 0x10 and p[4:8] == b"\0\0\1\xbd" and p[12] == 5, "PES"
        if cc is not None and p[3] & 15 != (cc + 1) % 16:
            lost += 1
        cc = p[3] & 15
        t = p[13:18]
        pts = (t[0] >> 1 & 7) << 30 | (t[1] << 8 | t[2]) >> 1 << 15 | (t[3] << 8 | t[4]) >> 1
        u = p[18:]
        v, call = int.from_bytes(u[8:14], "big"), ""
        while v:
            call, v = call + SET[v % 40], v // 40
        assert u[0] >> 4 == 1 and u[3] == 0, "unit header"
        bits = MODES[u[1]][1] * u[2]
        text = "".join("{:08b}".format(b) for b in u[14:])
        assert "1" not in text[bits:], "unused bits"
        units.append((pts, pcr, u[0] & 15, u[1], u[2], int.from_bytes(u[4:8], "big"), call, text[:bits]))
    return es, clock, units, lost


def overs(units):
    out = []
    for u in units:
        if u[5] == 0:
            out.append([])
        out[-1].append(u)
    return out


def as_library(text, bits):
    """codec2_encode() fills whole bytes for every frame"""
    return b"".join(int(text[i:i + bits].ljust((bits + 7) // 8 * 8, "0"), 2).to_bytes((bits + 7) // 8, "big") for i in range(0, len(text), bits))


def main():
    a = sys.argv[2:]
    if sys.argv[1] == "bits":
        open(a[1], "wb").write(b"".join(as_library(u[7], MODES[u[3]][1]) for u in read(a[0])[2]))
    elif sys.argv[1] == "read":
        es, clock, units, lost = read(a[0])
        check("%s: the PMT names the stream and its clock" % a[1], es and clock, (es, clock))
        ov = overs(units)
        check("%s: %d overs, no packet missing" % (a[1], len(a) - 3), len(ov) == len(a) - 3 and not lost, (len(ov), lost))
        name, bits, ms = MODES[units[0][3]]
        test = a[2].endswith("_TEST")
        check("%s: mode and callsign" % a[1], name == a[1] and all(u[6] + ("_TEST" if u[2] & 4 else "") == a[2] for u in units), units[0][:7])
        for k, (o, ref) in enumerate(zip(ov, a[3:])):
            n, steps = 0, True
            for u in o:
                steps &= u[5] == n and (u[0] - o[0][0]) % 2**33 == n * ms * 90
                n += u[4]
            check("%s: over %d: frame numbers and PTS go on" % (a[1], k + 1), steps)
            check("%s: over %d: only the last unit says so" % (a[1], k + 1), [u[2] & 3 for u in o] == [1] * (len(o) - 1) + [3], [u[2] for u in o][-3:])
            got, want = as_library("".join(u[7] for u in o), bits), open(ref, "rb").read()
            # the library's program leaves out a last frame that is not full
            check("%s: over %d: %d frames, as from the library" % (a[1], k + 1, n), want and got[:len(want)] == want and len(got) - len(want) in (0, (bits + 7) // 8), (len(got), len(want)))
            lead = min((u[0] - u[1]) % 2**33 for u in o) / 90000
            check("%s: over %d: PTS %.2f s or more ahead of the PCR" % (a[1], k + 1, lead), 0.1 < lead < 20, lead)
    else:
        port, ctl, ts_port, out, raw = int(a[0]), a[1], int(a[2]), a[3], open(a[4], "rb").read()

        def control(text):
            c = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            c.settimeout(2)
            c.connect(ctl)
            c.send(text.encode())
            return c.recv(64).decode()

        def ulaw(v):
            sign, v = (0x80, -v) if v < 0 else (0, v)
            v = min(v, 32635) + 132
            e = v.bit_length() - 8
            return ~(sign | e << 4 | (v >> (e + 3)) & 15) & 255

        ts = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        ts.bind(("127.0.0.1", ts_port))
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.settimeout(1)
        who = [os.urandom(16) for _ in range(5)]
        check("a wrong mode is refused", control("OPEN %s 9999 W1AW" % who[0].hex()) == "WRONG")
        check("it opens", control("OPEN %s 3200 W1AW_TEST" % who[0].hex()) == "OK %d 2" % port)
        check("and for three more", [control("OPEN %s 1300 K1ABC" % w.hex()) for w in who[1:]] == ["OK %d 2" % port] * 3 + ["BUSY"])
        seq, flags = [0] * 5, set()

        def send(i, fl, sound=b""):
            seq[i] += 1
            s.sendto(b"ASV1" + struct.pack(">BBHI", 1, fl, 0, seq[i]) + who[i] + sound, ("127.0.0.1", port))

        send(4, 1, b"\xff" * 160)
        check("an unknown session is told so", s.recv(300)[5] == 0x80)
        s.setblocking(False)
        pcm = struct.unpack("<%dh" % (len(raw) // 2), raw)
        frames = [bytes(map(ulaw, pcm[i:i + 160])) for i in range(0, len(pcm) - 159, 160)]
        t0, replies = time.monotonic(), {0: set(), 1: set()}
        plan = []                                    # (packet of 20 ms, session, flags, sound)
        plan += [(50 + k, 0, 1, f if k not in (30, 31) else None) for k, f in enumerate(frames[:75])]    # 1.5 s, two packets lost
        plan += [(125, 0, 0, b"")]
        plan += [(60 + k, 1, 1, b"\xff" * 160) for k in range(20)] + [(80, 1, 0, b"")]         # talks at the same time
        plan += [(175 + k, 1, 1, f) for k, f in enumerate(frames[:50])]                        # then alone, and is cut off
        plan += [(260 + k, 0, 1, f) for k, f in enumerate((frames * 3)[:150])] + [(412, 0, 0, b"")]        # over the limit of 2 s
        for n, i, fl, f in sorted(plan, key=lambda x: x[0]):
            time.sleep(max(0, t0 + n * 0.02 - time.monotonic()))
            if f is None:
                seq[i] += 1
                continue
            send(i, fl, f)
            while True:
                try:
                    r = s.recv(300)
                except BlockingIOError:
                    break
                replies[who.index(r[12:28])].add(r[5])
        time.sleep(0.7)
        check("the talker is told that it is sent, and when its time is over", {2, 8} <= replies[0], replies)
        check("the other that somebody talks", 4 in replies[1], replies)
        for w in who[:4]:
            control("CLOSE " + w.hex())
        ts.setblocking(False)
        with open(out, "wb") as f:
            while True:
                try:
                    f.write(ts.recv(2048))
                except BlockingIOError:
                    break
            time.sleep(0.3)
            try:
                ts.recv(2048)
                check("without a session nothing is sent", False)
            except BlockingIOError:
                check("without a session nothing is sent", True)
        ov = overs(read(out)[2])
        n = [sum(u[4] for u in o) for o in ov]
        check("three overs: 75 frames with the lost ones, 25 or a few more of 40 ms, 2 s", len(n) == 3 and n[0] == 75 and 25 <= n[1] <= 33 and 94 <= n[2] <= 102, n)
        check("each with its callsign and mode", [(o[0][6], MODES[o[0][3]][0], o[0][2] & 4) for o in ov] == [("W1AW", "3200", 4), ("K1ABC", "1300", 0), ("W1AW", "3200", 4)])
        check("each ends with a last unit", all([u[2] & 2 for u in o] == [0] * (len(o) - 1) + [2] for o in ov))
        drift = [max(abs((u[0] - o[0][0]) % 2**33 - u[5] * MODES[u[3]][2] * 90) for u in o) for o in ov]
        check("PTS follow the frame numbers", max(drift) == 0, drift)
        lead = [(u[0] - u[1]) % 2**33 / 90000 for o in ov for u in o]
        check("PTS %.2f to %.2f s ahead of the PCR" % (min(lead), max(lead)), 0.5 < min(lead) and max(lead) < 3)
    return bad != 0


sys.exit(main())
