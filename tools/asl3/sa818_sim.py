#!/usr/bin/env python3
"""A made-up SA818 radio module on a pseudo terminal, for test_usb.sh and test_api.sh.

Usage: sa818_sim.py <board root> <state file>

Puts the serial port where asl_node looks for it (dev/ttyUSB0, with a CH340 in sys) and answers until killed.
The state file holds the group as the module reports it. <state file>.mode makes it misbehave:
refuse (settings), other (takes other settings), silent, noise (a stray line before each answer).
<state file>.log lists the commands.
"""
import os, re, sys, tty

root, state = sys.argv[1:3]
master, slave = os.openpty()
tty.setraw(slave)
usb = f"{root}/sys/usbsim/1-1"
os.makedirs(f"{usb}/1-1:1.0/ttyUSB0", exist_ok=True)
os.makedirs(f"{root}/sys/class/tty/ttyUSB0", exist_ok=True)
os.makedirs(f"{root}/dev", exist_ok=True)
open(f"{usb}/idVendor", "w").write("1a86\n")
open(f"{usb}/idProduct", "w").write("7523\n")
for path, to in ((f"{root}/sys/class/tty/ttyUSB0/device", f"{os.path.abspath(usb)}/1-1:1.0/ttyUSB0"), (f"{root}/dev/ttyUSB0", os.ttyname(slave))):
    if os.path.lexists(path):
        os.remove(path)
    os.symlink(to, path)
if not os.path.exists(state):
    open(state, "w").write("0,435.0000,435.0000,0000,1,0000")
print("ready", flush=True)

TONE = r"(00[0-3]\d|[0-7]{3}[NI])"
buf = b""
while True:
    buf += os.read(master, 256)
    while b"\r\n" in buf:
        line, buf = buf.split(b"\r\n", 1)
        cmd = line.decode("ascii", "replace")
        open(state + ".log", "a").write(cmd + "\n")
        mode = open(state + ".mode").read().strip() if os.path.exists(state + ".mode") else ""
        if mode == "silent":
            continue
        out = "+DMOERROR"
        if cmd == "AT+DMOCONNECT":
            out = "+DMOCONNECT:0"
        elif cmd == "AT+DMOREADGROUP":
            out = "+DMOREADGROUP:" + open(state).read()
        elif cmd.startswith("AT+DMOSETGROUP="):
            v = cmd.split("=", 1)[1]
            m = re.fullmatch(rf"[01],(\d{{3}}\.\d{{4}}),(\d{{3}}\.\d{{4}}),{TONE},[0-8],{TONE}", v)
            good = m and all(400 <= float(f) <= 480 for f in m.group(1, 2)) and mode != "refuse"
            if good:
                open(state, "w").write("0,433.0000,433.0000,0000,4,0000" if mode == "other" else v)
            out = "+DMOSETGROUP:" + ("0" if good else "1")
        elif re.fullmatch(r"AT\+DMOSETVOLUME=[1-8]", cmd):
            out = "+DMOSETVOLUME:0"
        if mode == "noise":
            os.write(master, b"RSSI=042\r\n")
        os.write(master, out.encode() + b"\r\n")
