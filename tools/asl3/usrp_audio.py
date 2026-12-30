#!/usr/bin/env python3
"""Audio check for two linked AllStarLink test nodes (see node_test.sh).

Speaks the chan_usrp protocol on localhost: sends a keyed 1 kHz tone to the
node that listens on <send_port>, and listens on <recv_port> for what the
other node transmits. Passes when keyed frames carrying a 1 kHz tone arrive.

Usage: usrp_audio.py <send_port> <recv_port>

A chan_usrp packet is a 32-byte header (the text USRP, then seven 32-bit
big-endian fields: sequence, memory, keyup, talkgroup, type, mpxid, reserved)
followed by 160 samples of 16-bit little-endian audio at 8 kHz (20 ms).
"""
import math
import socket
import struct
import sys
import time

RATE = 8000
FRAME = 160
TONE_HZ = 1000
AMPLITUDE = 8000
SEND_SECONDS = 4.0
LISTEN_AFTER = 2.0
MIN_GOOD_FRAMES = 50          # one second of tone out of the four sent
MIN_RMS = 500


def packet(seq, keyup, samples):
    header = b"USRP" + struct.pack(">7I", seq, 0, 1 if keyup else 0, 0, 0, 0, 0)
    return header + struct.pack("<%dh" % FRAME, *samples)


def analyse(payload):
    """Return (rms, frequency estimate in Hz) of one 20 ms frame."""
    s = struct.unpack("<%dh" % FRAME, payload[:FRAME * 2])
    rms = math.sqrt(sum(x * x for x in s) / FRAME)
    crossings = sum(1 for a, b in zip(s, s[1:]) if (a < 0) != (b < 0))
    return rms, crossings * RATE / (2.0 * FRAME)


def main():
    send_port, recv_port = int(sys.argv[1]), int(sys.argv[2])
    rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rx.bind(("127.0.0.1", recv_port))
    rx.setblocking(False)
    tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    received = keyed = good = 0
    freqs = []

    def drain():
        nonlocal received, keyed, good
        while True:
            try:
                data = rx.recv(2048)
            except BlockingIOError:
                return
            if len(data) < 32 + FRAME * 2 or data[:4] != b"USRP":
                continue
            received += 1
            if struct.unpack(">I", data[12:16])[0]:
                keyed += 1
            rms, freq = analyse(data[32:])
            if rms >= MIN_RMS and abs(freq - TONE_HZ) <= 100:
                good += 1
                freqs.append(freq)

    frames = int(SEND_SECONDS * RATE / FRAME)
    start = time.monotonic()
    for i in range(frames):
        samples = [int(AMPLITUDE * math.sin(2 * math.pi * TONE_HZ * (i * FRAME + k) / RATE))
                   for k in range(FRAME)]
        tx.sendto(packet(i, True, samples), ("127.0.0.1", send_port))
        drain()
        delay = start + (i + 1) * FRAME / RATE - time.monotonic()
        if delay > 0:
            time.sleep(delay)
    tx.sendto(packet(frames, False, [0] * FRAME), ("127.0.0.1", send_port))
    end = time.monotonic() + LISTEN_AFTER
    while time.monotonic() < end:
        drain()
        time.sleep(0.02)

    mean = sum(freqs) / len(freqs) if freqs else 0
    print("sent %d frames of %d Hz; received %d frames, %d keyed, %d with the tone (mean %.0f Hz)"
          % (frames, TONE_HZ, received, keyed, good, mean))
    return 0 if good >= MIN_GOOD_FRAMES and keyed >= MIN_GOOD_FRAMES else 1


if __name__ == "__main__":
    sys.exit(main())
