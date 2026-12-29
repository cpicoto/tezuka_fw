#!/usr/bin/env python3
"""Helper of test_bridge.sh: the DVB-T daemon's side of the audio bridge.

link_audio.py record <audio port> <seconds> <out.mp2> [<tone port> <from> <to>]
    Receives what asl_dvbt_bridge sends to the DVB-T daemon's port and writes the
    frames to a file. With a tone port, a keyed 1 kHz tone goes to the USRP
    channel on that port from second <from> to second <to>. At the same time it
    counts every UDP packet on the loopback interface by destination port.
    Prints one line of JSON.

link_audio.py tone <in.pcm>
    Finds the 1 kHz tone in 48 kHz 16-bit stereo sound. Prints one line of JSON.
"""
import json
import math
import select
import socket
import struct
import sys
import time

from usrp_audio import AMPLITUDE, FRAME, RATE, TONE_HZ, packet


def record(port, seconds, out, tone_port=0, start=0.0, stop=0.0):
    rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rx.bind(("127.0.0.1", port))
    tap = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.ntohs(0x0800))
    tap.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
    tap.bind(("lo", 0))
    tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    frames, sizes, seen, sent, late = [], set(), {}, 0, 0.0
    t0 = last = time.monotonic()
    while True:
        now = time.monotonic() - t0
        if now >= seconds:
            break
        wait = seconds - now
        if tone_port and sent <= (stop - start) * RATE / FRAME:
            due = start + sent * FRAME / RATE
            if now >= due:
                key = sent < int((stop - start) * RATE / FRAME)
                wave = [int(AMPLITUDE * math.sin(2 * math.pi * TONE_HZ * (sent * FRAME + k) / RATE)) for k in range(FRAME)]
                tx.sendto(packet(sent, key, wave), ("127.0.0.1", tone_port))
                sent += 1
                continue
            wait = min(wait, due - now)
        for s in select.select([rx, tap], [], [], wait)[0]:
            if s is rx:
                data = rx.recv(4096)
                frames.append(data)
                sizes.add(len(data))
                t = time.monotonic()
                late = max(late, t - last)
                last = t
            else:
                data, addr = s.recvfrom(4096)
                ip = 14
                if addr[2] == socket.PACKET_OUTGOING or data[ip + 9] != 17:      # every packet shows up twice on lo
                    continue
                udp = ip + 4 * (data[ip] & 15)
                dst = struct.unpack(">H", data[udp + 2:udp + 4])[0]
                seen[dst] = seen.get(dst, 0) + 1
    with open(out, "wb") as f:
        f.write(b"".join(frames))
    print(json.dumps({"frames": len(frames), "sizes": sorted(sizes), "gap_ms": round(late * 1000), "sent": sent, "ports": seen}))


def tone(path):
    with open(path, "rb") as f:
        data = f.read()
    n = len(data) // 4
    s = struct.unpack("<%dh" % (2 * n), data[:4 * n])
    left, right = s[0::2], s[1::2]
    block = 1152
    quiet, run, best = 0, [], []
    for i in range(0, n - block, block):
        b = left[i:i + block]
        rms = math.sqrt(sum(x * x for x in b) / block)
        quiet += rms < 3
        freq = sum(1 for x, y in zip(b, b[1:]) if (x < 0) != (y < 0)) * 48000 / (2.0 * block)
        if rms <= 500 or abs(freq - TONE_HZ) >= 50:
            run = []
            continue
        # how much of it is the tone: correlation with 1 kHz
        c = sum(x * math.cos(2 * math.pi * TONE_HZ * k / 48000) for k, x in enumerate(b)) * 2 / block
        d = sum(x * math.sin(2 * math.pi * TONE_HZ * k / 48000) for k, x in enumerate(b)) * 2 / block
        power = (c * c + d * d) / 2
        other = math.sqrt(sum(x * x for x in right[i:i + block]) / block)
        run.append((i / 48000, freq, 10 * math.log10(power / max(rms * rms - power, 1e-9)), 20 * math.log10(max(other, 1) / rms)))
        if len(run) > len(best):               # the longest one: a node's own signals are tones too
            best = list(run)
    middle = lambda k: sorted(x[k] for x in best)[len(best) // 2] if best else 0
    print(json.dumps({"seconds": round(n / 48000, 2), "tone_s": round(len(best) * block / 48000, 2),
                      "from_s": round(best[0][0], 2) if best else -1, "quiet_s": round(quiet * block / 48000, 2),
                      "hz": round(sum(x[1] for x in best) / len(best), 1) if best else 0,
                      "snr_db": round(middle(2), 1), "right_db": round(middle(3), 2)}))


if __name__ == "__main__":
    if sys.argv[1] == "record":
        a = sys.argv
        record(int(a[2]), float(a[3]), a[4], *([int(a[5]), float(a[6]), float(a[7])] if len(a) > 5 else []))
    else:
        tone(sys.argv[2])
