#!/usr/bin/env python3
"""Helper of test_voice.sh: programs that talk through asl_voice, and what comes out of it.

voice_test.py <first port of node a> <first port of node b> <voice.sock> <limit in s> [usb]

usb: node a has a USB radio, so asl_voice is its client and there is no DVB-T sound.

Speaks the protocol of doc/allstar_voice.md as an app does. Every UDP packet on the loopback interface that
goes into node a's sound channel is counted, and the radio of the linked node b is listened to. Prints
PASS or FAIL lines, for test_voice.sh to count.
"""
import math
import os
import random
import select
import socket
import struct
import sys
import threading
import time

from usrp_audio import FRAME, analyse, packet

A, B, SOCK, LIMIT = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3], float(sys.argv[4])
USB = sys.argv[5:] == ["usb"]
SOUND, KEYED, TAKEN, OVER, UNKNOWN = 1, 2, 4, 8, 0x80
VOICE = ("127.0.0.1", A + 5)


def check(what, ok, seen=""):
    print("%s  %s" % ("PASS" if ok else "FAIL", what), flush=True)
    if not ok:
        print("      | %s" % (seen,), flush=True)


def ulaw(v):
    sign, v = (0x80, -v) if v < 0 else (0, v)
    v = min(v, 32635) + 132
    e = v.bit_length() - 8
    return ~(sign | e << 4 | (v >> (e + 3)) & 15) & 255


def linear(u):
    u = ~u & 255
    v = ((((u & 15) << 3) + 132) << (u >> 4 & 7)) - 132
    return -v if u & 128 else v


def tone(payload):
    rms, freq = analyse(payload)
    if rms < 300:
        return 0
    return next((f for f in (400, 700, 1000) if abs(freq - f) <= 30), -1)


def wave(freqs, k):
    return [int(8000 / len(freqs) * sum(math.sin(2 * math.pi * f * (k * FRAME + i) / 8000) for f in freqs)) for i in range(FRAME)]


def control(text):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    s.settimeout(3)
    s.connect(SOCK)
    s.send(text.encode())
    return s.recv(100).decode()


class Tap(threading.Thread):
    """What goes into node a, to its bridge, and to node b's radio: (time, tone)."""

    def __init__(self):
        super().__init__(daemon=True)
        self.s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.ntohs(0x0800))
        self.s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 << 20)
        self.s.bind(("lo", 0))
        self.seen = {A + 1: [], A + 4: [], B + 2: []}

    def run(self):
        while True:
            data, addr = self.s.recvfrom(4096)
            if addr[2] == socket.PACKET_OUTGOING or data[23] != 17:
                continue
            udp = 14 + 4 * (data[14] & 15)
            port, body = struct.unpack(">H", data[udp + 2:udp + 4])[0], data[udp + 8:]
            if port in self.seen and len(body) == 32 + 2 * FRAME and body[15] == 1:
                self.seen[port].append((time.monotonic(), tone(body[32:])))


class App:
    """One program. talk: a list of tones while its button is held."""

    def __init__(self, name):
        self.id, self.seq, self.k, self.talk, self.got, self.next, self.beat = os.urandom(16), 0, 0, None, [], 0, 0
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.s.bind(("127.0.0.1", 0))
        self.reply = control("OPEN %s %s" % (self.id.hex(), name))

    def send(self, flags=0, sound=b"", seq=None):
        if seq is None:
            self.seq += 1
            seq = self.seq
        p = b"ASV1" + struct.pack(">BBHI", 1, flags, 0, seq) + self.id + sound
        self.s.sendto(p, VOICE)
        return p

    def step(self, now):
        while select.select([self.s], [], [], 0)[0]:
            d = self.s.recv(500)
            t = tone(struct.pack("<160h", *map(linear, d[28:]))) if len(d) == 188 else None
            self.got.append((now, d[5], t, len(d), d[12:28] == self.id and d[:5] == b"ASV1\2"))
        if self.talk is not None and now >= self.next:
            self.next = max(self.next + 0.02, now - 0.1)
            self.send(1, bytes(map(ulaw, wave(self.talk, self.k))))
            self.k += 1
            self.beat = now
        elif self.talk is None and now - self.beat >= 1:
            self.send()
            self.beat = now

    def press(self, *freqs):
        self.talk, self.next = freqs, time.monotonic()

    def release(self):
        self.talk = None
        for _ in range(3):
            self.send()


apps = []


def run(seconds, *also):
    """Lets everything go on for so long, and returns when it began."""
    t0 = time.monotonic()
    while time.monotonic() - t0 < seconds:
        now = time.monotonic()
        for a in apps:
            a.step(now)
        for f in also:
            f(now - t0)
        time.sleep(0.002)
    return t0


def since(port, t0):
    return [(t - t0, f) for t, f in tap.seen[port] if t >= t0]


def secs(rows, f):
    return round(sum(1 for r in rows if r[1] == f) * 0.02, 2)


def tones(app, t0):
    return [(t - t0, f) for t, _, f, _, _ in app.got if t >= t0 and f is not None]


def flags(app, t0):
    r = 0
    for t, f, *_ in app.got:
        r |= f if t >= t0 else 0
    return r


tap = Tap()
tap.start()
a = App("First app")
check("a session opens, with the port and the time limit", a.reply == "OK %d %d" % (A + 5, LIMIT), a.reply)
apps = [a]
t = run(3)
while time.monotonic() - t < 30 and flags(a, time.monotonic() - 2) & SOUND:
    run(0.5)                                     # the node may still announce the link
t = run(3)
check("open, but the button is not held: nothing goes into the node", not since(A + 1, t), since(A + 1, t)[:3])
quiet = [g for g in a.got if g[0] >= t + 1]
check("the board answers about every 500 ms, without sound", 2 <= len(quiet) <= 6 and all(g[4] for g in quiet) and all(g[3] == 28 for g in quiet), quiet)

for _ in range(3):
    step = time.time() - time.monotonic()
    t = time.monotonic()
    a.press(1000)
    run(3)
    u = time.monotonic()
    a.release()
    run(2.5)
    step = abs(time.time() - time.monotonic() - step)
    if step < 0.05:
        break                                    # else Asterisk drops sound between the nodes: not a fair try
    print("INFO  the clock of this machine jumped by %.2f s: once more" % step, flush=True)
r = since(A + 1, t)
check("the button keys the node within 0.1 s", r and r[0][0] < 0.1, r[:2])
check("the voice goes into the node without gaps", secs(r, 1000) > 2.8 and set(f for _, f in r) <= {0, 1000, -1}, (len(r), secs(r, 1000)))
heard = [f for _, f in since(B + 2, t)]
check("the linked node hears it", secs(since(B + 2, t), 1000) > 2.6, {f: heard.count(f) for f in set(heard)})
check("the program is told that it is on the air", flags(a, t) & KEYED and not flags(a, t) & (TAKEN | OVER | UNKNOWN), flags(a, t))
check("letting go releases the node within 0.2 s", r and r[-1][0] < u - t + 0.2, (r and r[-1][0], u - t))
check("the program does not get its own voice back", secs(tones(a, t), 1000) < 0.1, secs(tones(a, t), 1000))
if not USB:
    check("nor do the DVB-T viewers", secs(since(A + 4, t), 1000) < 0.1, secs(since(A + 4, t), 1000))

t = time.monotonic()
a.press(1000)
run(1)
for _ in range(10):                              # an app may send its last sound all at once
    a.send(1, bytes(map(ulaw, wave([1000], a.k))))
    a.k += 1
a.release()
u = time.monotonic()
run(1.5)
r = since(A + 1, t)
last = sum(1 for w, f in r if f == 1000 and w > u - t)
check("ten packets at once and then the release: all of it is played", 10 <= last <= 15 and r[-1][0] < u - t + 0.4, (last, r[-1][0] - (u - t)))

t = time.monotonic()
a.press(1000)
run(1)
a.talk, a.beat = None, time.monotonic() + 3      # the program hangs: no packet any more
u = time.monotonic()
run(1.5)
r = since(A + 1, t)
check("a program that dies while it talks: released within 0.6 s", r and r[-1][0] < u - t + 0.6, r and r[-1][0] - (u - t))

a.beat = 0
t = run(1.5)
old = [b"ASV1" + struct.pack(">BBHI", 1, 1, 0, n) + a.id + bytes(160) for n in range(1, 60)]
x = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)


def replay(now):
    if old and now > 0.3:
        x.sendto(old.pop(), VOICE)


t = run(1.5, replay)
check("packets that are played in a second time do nothing", not since(A + 1, t), len(since(A + 1, t)))
bad = App("Never opened")
control("CLOSE " + bad.id.hex())
apps.append(bad)
bad.press(1000)
t = run(1)
apps.remove(bad)
check("a session that was closed cannot talk", not since(A + 1, t), len(since(A + 1, t)))
check("and is told that it is unknown, in a short packet", bad.got and all(g[1] == UNKNOWN and g[3] == 28 and g[4] for g in bad.got), bad.got[:3])
rnd = random.Random(1)
for n in range(3000):
    d = bytearray(rnd.randbytes(rnd.choice((0, 5, 27, 28, 29, 188, 189, 1400))))
    if n % 2:
        d[:5] = b"ASV1\1"[:len(d)]
    if n % 3 == 0 and len(d) >= 28 and len(d) not in (28, 188):
        d[12:28] = a.id
    x.sendto(d, VOICE)
t = run(1)
check("rubbish does nothing", not since(A + 1, t), len(since(A + 1, t)))
check("and the session still works", any(g[0] >= t and g[4] and not g[1] & UNKNOWN for g in a.got), a.got[-3:])

b = App("Second app")
apps.append(b)
run(1.2)
t = time.monotonic()
a.press(1000)
run(0.5)
b.press(400)
run(1.5)
u = time.monotonic()
r = since(A + 1, t)
check("two hold the button: the first one has the voice", secs(r, 1000) > 1.7 and secs(r, 400) == 0, (secs(r, 1000), secs(r, 400)))
check("the second is told so", flags(b, t + 0.6) & TAKEN and not flags(b, t) & KEYED, flags(b, t))
check("and hears the first one", secs(tones(b, t), 1000) > 1.5, secs(tones(b, t), 1000))
a.release()
run(1.5)
r = since(A + 1, u)
check("when the first lets go the second has it", secs(r, 400) > 1.2 and flags(b, u) & KEYED, (secs(r, 400), flags(b, u)))
b.release()
run(1)
more = [App("App %d" % i) for i in (3, 4, 5)]
check("four sessions, not five", [m.reply[:2] for m in more] == ["OK", "OK", "BU"], [m.reply for m in more])
for m in more:
    control("CLOSE " + m.id.hex())

t = time.monotonic()
a.press(1000)
run(LIMIT + 1.5)
r = since(A + 1, t)
check("the time limit ends the transmission", LIMIT - 0.2 < r[-1][0] < LIMIT + 0.4, r[-1][0])
check("and says so", flags(a, t + LIMIT + 0.5) & OVER and not flags(a, t + LIMIT + 0.5) & KEYED, flags(a, t + LIMIT + 0.5))
a.release()
run(0.5)
t = time.monotonic()
a.press(1000)
run(1)
check("after letting go it can talk again", secs(since(A + 1, t), 1000) > 0.8, secs(since(A + 1, t), 1000))
a.release()
run(3)

n = [0]


def far(now):                                    # somebody talks on the linked node
    if n[0] * 0.02 <= now < 3:
        x.sendto(packet(n[0], True, wave([700], n[0])), ("127.0.0.1", B + 1))
        n[0] += 1


t = run(5, far)
for who in (a, b):
    check("a program hears the linked node", 2.4 < secs(tones(who, t), 700) < 3.2, secs(tones(who, t), 700))
check("and is told that there is sound", flags(a, t) & SOUND and not flags(a, t) & (KEYED | TAKEN), flags(a, t))
if not USB:
    check("the DVB-T viewers hear it too", secs(since(A + 4, t), 700) > 2.4, secs(since(A + 4, t), 700))
check("and nothing goes back into the node", not since(A + 1, t), len(since(A + 1, t)))

t = time.monotonic()
apps = [a]
run(11.5)
b.send()
b.talk = None
apps = [a, b]
t = run(1)
check("a session without packets ends after 10 s, one with goes on", flags(b, t) & UNKNOWN and not flags(a, t) & UNKNOWN, (flags(b, t), flags(a, t)))



def delay():
    """How long the voice takes to the linked node, in s."""
    t = time.monotonic()
    a.press(1000)
    run(2)
    a.release()
    run(2)
    got = [w for w, f in since(B + 2, t) if f == 1000]
    return round(got[2], 2) if len(got) > 20 else 99


before = delay()
low, high = (697, 770, 852, 941), (1209, 1336, 1477, 1633)
t = time.monotonic()
for d in "*11996":                               # hangs up node 1996, where a node takes commands from its radio
    k = "123A456B789C*0#D".index(d)
    a.press(low[k // 4], high[k % 4])
    run(0.16)
    a.press(1)
    run(0.1)
a.release()
run(4)
check("telephone tones go in as sound", len(since(A + 1, t)) > 60, len(since(A + 1, t)))
after = delay()
check("the voice takes no longer to the linked node after them", after < before + 0.3, (before, after))
print("INFO  delay before %s s, after %s s" % (before, after))
control("CLOSE " + a.id.hex())
