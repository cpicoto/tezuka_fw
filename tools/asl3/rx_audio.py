#!/usr/bin/env python3
"""Helper of test_rx_audio.sh: plays a received signal in and watches the node.

rx_audio.py make <out.pcm> <Hz> <seconds> [<quiet from> <to>]
rx_audio.py make <out.pcm> dtmf <digits>
    Writes test sound: 48 kHz, 16 bit, mono.

rx_audio.py <node port> <listen port> <seconds> <at> <shell command> <player> <file.ts> <player port>

Runs "<player> <file.ts> <player port>" and, <at> seconds later, the command.
For <seconds> it looks at every UDP packet to <node port> on the loopback
interface, which is all that can reach the node's sound channel, and at those to
<listen port> what the linked node sends to its radio. Prints one line of JSON:
  in, first_in, last_in   packets into the node, and when (s after the start)
  pause                   longest time without one between two others
  tones                   frames of 20 ms into the node by tone (Hz)
  heard, heard_s          seconds of each tone at the linked node
  back                    frames of each tone the node sends to its own radio (<node port> + 1)
  played                  the player ran to its end
"""
import array
import json
import math
import select
import socket
import struct
import subprocess
import sys
import time

from usrp_audio import FRAME, analyse


def tone(payload):
    """The test tone in a frame, 0 for silence, "other" for anything else."""
    rms, freq = analyse(payload)
    if rms < 300:
        return 0
    return next((str(f) for f in (400, 1000) if abs(freq - f) <= 30), "other")


def make(path, what, *rest):
    if what == "dtmf":                           # each digit 150 ms, 100 ms apart
        low, high = (697, 770, 852, 941), (1209, 1336, 1477, 1633)
        keys = "123A456B789C*0#D"
        wave = [0] * 48000
        for d in rest[0]:
            f, g = low[keys.index(d) // 4], high[keys.index(d) % 4]
            wave += [int(9000 * (math.sin(2 * math.pi * f * i / 48000) + math.sin(2 * math.pi * g * i / 48000))) for i in range(7200)]
            wave += [0] * 4800
        wave += [0] * 48000
    else:
        hz, quiet = float(what), [float(x) for x in rest[1:3]] or [0, 0]
        wave = [0 if quiet[0] <= i / 48000 < quiet[1] else int(8000 * math.sin(2 * math.pi * hz * i / 48000)) for i in range(int(float(rest[0]) * 48000))]
    with open(path, "wb") as f:
        f.write(array.array("h", wave).tobytes())


def main():
    if sys.argv[1] == "make":
        make(*sys.argv[2:])
        return
    node, listen, seconds, at = int(sys.argv[1]), int(sys.argv[2]), float(sys.argv[3]), float(sys.argv[4])
    tap = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.ntohs(0x0800))
    tap.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 << 20)
    tap.bind(("lo", 0))
    player = subprocess.Popen(sys.argv[6:9])
    command = None
    times, tones, heard, back = [], {}, {}, {}
    t0 = time.monotonic()
    while True:
        now = time.monotonic() - t0
        if now >= seconds:
            break
        if command is None and now >= at:
            command = subprocess.Popen(["bash", "-c", sys.argv[5]], stdout=subprocess.DEVNULL)
        if not select.select([tap], [], [], 0.05)[0]:
            continue
        data, addr = tap.recvfrom(4096)
        ip = 14
        if addr[2] == socket.PACKET_OUTGOING or data[ip + 9] != 17:      # every packet shows up twice on lo
            continue
        udp = ip + 4 * (data[ip] & 15)
        port = struct.unpack(">H", data[udp + 2:udp + 4])[0]
        body = data[udp + 8:]
        if port not in (node, node + 1, listen):
            continue
        t = tone(body[32:]) if len(body) == 32 + 2 * FRAME else 0
        if port == node:
            times.append(time.monotonic() - t0)
            if t:
                tones[t] = tones.get(t, 0) + 1
        elif t and port == node + 1:
            back[t] = back.get(t, 0) + 1
        elif t:
            heard[t] = heard.get(t, 0) + 1
    if command:
        command.wait()
    played = player.poll() == 0
    if player.poll() is None:
        player.kill()
    # single frames: a filter's edges, or a node's own beep
    tones = {k: v for k, v in tones.items() if v > 2}
    heard = {k: round(v * 0.02, 2) for k, v in heard.items() if v > 2}
    print(json.dumps({"in": len(times), "first_in": round(times[0], 2) if times else -1, "last_in": round(times[-1], 2) if times else -1,
                      "pause": round(max([b - a for a, b in zip(times, times[1:])] or [0]), 2), "tones": tones, "heard": heard, "back": back,
                      "heard_s": round(sum(heard.values()), 2), "played": played}))


if __name__ == "__main__":
    main()
