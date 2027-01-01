#!/usr/bin/env python3
"""Helper of test_api.sh: a browser at /ws/asl of dvbt_tx_daemon (app/dvbt/src/dvbt_asl_ws.h).

ws_test.py <port> <token or -> <what>
  open [origin]          prints the HTTP status, and the first message when there is one
  talk <usrp port> <voice port>
                         holds the button for 1.5 s, prints as JSON what came to the first UDP port on this machine, whether
                         the end of the button came to the second, and the flags
  bad                    sends rubbish, prints "closed" when the daemon ends the connection
"""
import base64
import json
import os
import socket
import struct
import sys
import time

port, token, what = int(sys.argv[1]), sys.argv[2], sys.argv[3]
s = socket.create_connection(("127.0.0.1", port), 10)
s.settimeout(10)
q = "" if token == "-" else "?token=" + token
origin = "Origin: %s\r\n" % sys.argv[4] if what == "open" and len(sys.argv) > 4 else ""
s.sendall(("GET /ws/asl%s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n%s"
           "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n" % (q, port, origin, base64.b64encode(os.urandom(16)).decode())).encode())
buf = b""
while b"\r\n\r\n" not in buf:
    d = s.recv(4096)
    if not d:
        break
    buf += d
head, _, buf = buf.partition(b"\r\n\r\n")
status = head.split()[1].decode()


def message(timeout):
    """(opcode, data), or None after so long"""
    global buf
    end = time.monotonic() + timeout
    while True:
        if len(buf) >= 2:
            n, h = buf[1] & 127, 2
            if n == 126 and len(buf) >= 4:
                n, h = struct.unpack(">H", buf[2:4])[0], 4
            if n != 126 or h == 4:
                if len(buf) >= h + n:
                    m = buf[0] & 15, buf[h:h + n]
                    buf = buf[h + n:]
                    return m
        left = end - time.monotonic()
        if left <= 0:
            return None
        s.settimeout(left)
        try:
            d = s.recv(4096)
        except TimeoutError:
            return None
        except OSError:
            return 8, b""
        if not d:
            return 8, b""
        buf += d


def send(op, data):
    m = os.urandom(4)
    h = bytes([0x80 | op, 0x80 | len(data)]) if len(data) < 126 else struct.pack(">BBH", 0x80 | op, 0xFE, len(data))
    s.sendall(h + m + bytes(c ^ m[i & 3] for i, c in enumerate(data)))


if status != "101":
    print(status)
    sys.exit()
first = message(10)
if what == "open":
    print(status, first[1].decode() if first else "")
    sys.exit()
if what == "bad":
    s.sendall(b"\x82\x7f" + os.urandom(3000))
    m = message(5)
    while m and m[0] != 8:
        m = message(5)
    print("closed" if m else "open")
    sys.exit()

raw = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.ntohs(0x0800))
raw.bind(("lo", 0))
raw.setblocking(False)
sound, released, flags = 0, False, 0
t0 = time.monotonic()
k = 0
last = 0
while time.monotonic() - t0 < 2.5:
    now = time.monotonic() - t0
    if now < 1.5 and now >= k * 0.02:
        send(2, b"\1" + bytes([0x90, 0x10] * 80))
        k += 1
        if k == 75:
            send(2, b"\0")
    m = message(0.004)
    if m and m[0] == 2:
        flags |= m[1][0]
    while True:
        try:
            d, a = raw.recvfrom(4096)
        except BlockingIOError:
            break
        u = 14 + 4 * (d[14] & 15)
        if k >= 75 and a[2] != socket.PACKET_OUTGOING and d[23] == 17 and struct.unpack(">H", d[u + 2:u + 4])[0] == int(sys.argv[5]) and d[u + 8:u + 12] == b"ASV1" and not d[u + 13] & 1:
            released = True
        if a[2] != socket.PACKET_OUTGOING and d[23] == 17 and struct.unpack(">H", d[u + 2:u + 4])[0] == int(sys.argv[4]) and d[u + 8:u + 12] == b"USRP" and d[u + 8 + 15] == 1:
            sound += 1
            last = round(time.monotonic() - t0, 2)
print(json.dumps({"sent": k, "sound": sound, "last": last, "released": released, "flags": flags, "hello": json.loads(first[1])}))
