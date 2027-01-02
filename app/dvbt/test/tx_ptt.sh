#!/bin/bash
# Amplifier keying in the transmit daemon (fpga/dvbt/docs/amp_ptt.md): PTT before the RF and off after it, for a stop,
# TX INHIBIT, the end of the input and a hung program; off by default. Runs on a PC like tx_keying.sh, with a model of
# the FPGA register and its 0.5 s watchdog. Needs root, python3 and curl. Use: make all && sudo test/tx_ptt.sh
[ -n "$TX_PTT_NS" ] || exec env TX_PTT_NS=1 unshare -mn bash "$0" "$@"
cd "$(dirname "$0")/.." || exit 1
mount --make-rprivate / && mount -t tmpfs none /boot && mount -t tmpfs none /run && mount -t tmpfs none /tmp || exit 1
python3 -c 'import fcntl,socket,struct; fcntl.ioctl(socket.socket(), 0x8914, struct.pack("16sh14x", b"lo", 1))' || exit 1
T=$(mktemp -d); P=18090; U=localhost:$P; fail=0; FEED=
trap 'kill -CONT $TX 2>/dev/null; kill $TX $REGS $FEED 2>/dev/null; wait 2>/dev/null; rm -rf "$T"' EXIT
mkdir -p /boot/dvbt "$T/bin" "$T/iio" || exit 1
echo '{"pairing":false}' > /boot/dvbt/auth.json
echo -89 > "$T/iio/out_voltage0_hardwaregain"; cp "$T/iio/out_voltage0_hardwaregain" "$T/iio/out_voltage1_hardwaregain"
${CC:-gcc} -shared -fPIC -O1 -o "$T/shim.so" test/devmem_shim.c -ldl || exit 1
cat > "$T/bin/iio_writedev" <<'P'
#!/usr/bin/env python3
import os, time
rate = 180000.0; t0 = time.monotonic(); n = 0
while True:
    b = os.read(0, 16384)
    if not b: break
    n += len(b); d = t0 + n / rate - time.monotonic()
    if d > 0: time.sleep(d)
P
chmod +x "$T/bin/iio_writedev"
cat > "$T/regs.py" <<'P'
# Modulator active; register 0x28 with its watchdog (4 = the model has seen the last write); every change of PTT and RF, in ms
import mmap, struct, sys, time
f = open(sys.argv[1], "r+b"); m = mmap.mmap(f.fileno(), 0x1000, offset=0x43C40000); cap = int(sys.argv[4], 16)
m[4:8] = struct.pack("<I", 0x44565458); m[0x24:0x28] = struct.pack("<I", cap)
log = open(sys.argv[3], "a", buffering=1); k = 0; on = False; last = 0.0; rf = False
while True:
    t = time.monotonic(); k += 1
    m[8:12] = struct.pack("<I", 1); m[12:16] = struct.pack("<I", k)
    v = struct.unpack("<I", m[0x28:0x2C])[0]; was = on
    if cap & 0x400:
        if v == 3: on = True; last = t
        elif v == 1: last = t
        elif v == 0: on = False
        if on and t - last > 0.5: on = False
        if v != (5 if on else 0): m[0x28:0x2C] = struct.pack("<I", 5 if on else 0)
    if on != was: print("ptt", int(on), int(t * 1000), file=log)
    try: r = float(open(sys.argv[2] + "/out_voltage0_hardwaregain").read() or -89) > -80
    except ValueError: r = rf
    if r != rf: rf = r; print("rf", int(rf), int(t * 1000), file=log)
    time.sleep(0.001)
P
cat > "$T/feed.py" <<'P'
import socket, time
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.connect(("127.0.0.1", 5000)); cc = 0; n = 0; t0 = time.monotonic()
while True:
    b = b""
    for _ in range(7): b += bytes([0x47, 1, 0, 0x10 | cc]) + bytes(184); cc = (cc + 1) & 15
    try: s.send(b)
    except ConnectionRefusedError: pass
    n += 1; d = t0 + n * 7 * 1504 / 1.2e6 - time.monotonic()
    if d > 0: time.sleep(d)
P
export PATH="$T/bin:$PATH" DEVMEM_FILE="$T/mem" IIO_SYSFS="$T/iio" DVBT_CLAIM_FILE="$T/claim.json" DVBT_DEVNAME_OWN_FILE="$T/devname"
truncate -s 2G "$T/mem"; E="$T/events"
ok() { if [ "$1" = 0 ]; then echo "PASS $2"; else echo "FAIL $2"; fail=1; cat "$E"; fi; }
st() { curl -s -m 5 $U/api/tx/status | python3 -c 'import json,sys; j=json.load(sys.stdin); sys.exit(0 if eval(sys.argv[1]) else 1)' "$1" 2> /dev/null; }
until_st() { for _ in $(seq $(($2 * 10))); do st "$1" && return 0; sleep 0.1; done; return 1; }
post() { curl -s -m 5 -d "$2" $U$1; }
code() { curl -s -m 5 -o /dev/null -w '%{http_code}' -d "$2" $U$1; }
model() { kill $REGS 2>/dev/null; wait $REGS 2>/dev/null; python3 "$T/regs.py" "$T/mem" "$T/iio" "$E" $1 & REGS=$!; sleep 0.5; }
feed() { python3 "$T/feed.py" & FEED=$!; }
nofeed() { kill $FEED 2>/dev/null; wait $FEED 2>/dev/null; FEED=; }
key() { : > "$E"; post /api/tx/start '{"freq_mhz":1265,"bw_mhz":2,"standard":"dvbt","modulation":"16QAM","fec":"2/3","source":"udp","auto_key":true,"require_heartbeat":false}' > /dev/null; }
daemon() {
    LD_PRELOAD="$T/shim.so" ./dvbt_tx_daemon -p $P -f 0x43C40000 -H web/tx_standalone.html > "$T/tx.log" 2>&1 & TX=$!
    until_st 1 10 || { echo "FAIL the daemon did not start"; tail -n 8 "$T/tx.log"; exit 1; }
    post /api/tx/inhibit '{"inhibit":true}' > /dev/null; post /api/tx/inhibit '{"inhibit":false}' > /dev/null
}
quit() { kill $TX; wait $TX 2>/dev/null; }
# The model looks once a millisecond and can be a few late; the daemon's own times are checked at the end.
# the events since key(): "ptt 1, rf 1, rf 0, ptt 0", RF at least LEAD ms after PTT, PTT off at least 15 ms after the RF
order() { python3 - "$E" $1 <<'P'
import sys
e = [l.split() for l in open(sys.argv[1])]; lead = int(sys.argv[2])
t = [int(x[2]) for x in e]
sys.exit(0 if [x[0] + x[1] for x in e] == ["ptt1", "rf1", "rf0", "ptt0"] and lead - 15 <= t[1] - t[0] <= lead + 150 and 15 <= t[3] - t[2] <= 100 else 1)
P
}

echo "== a bitstream without the output"
model 0x0006007F; daemon
st 'not j["ptt"]["supported"]'; ok $? "the status says that there is none"
[ "$(code /api/admin/tx_rf '{"ptt":true}')" = 400 ]; ok $? "it cannot be switched on"
quit
echo "== with the output"
model 0x0006047F; daemon
st 'j["ptt"]["supported"] and not j["ptt"]["enabled"]'; ok $? "off by default"
key; feed; until_st 'j["on_air"]' 5; sleep 1; post /api/tx/stop '{}' > /dev/null; sleep 0.5
grep -q "rf 1" "$E" && ! grep -q ptt "$E"; ok $? "off: the board transmits without it"
nofeed; sleep 3
[ "$(code /api/admin/tx_rf '{"ptt":true,"ptt_lead_ms":5000}')" = 400 ]; ok $? "a lead out of range is refused"
post /api/admin/tx_rf '{"ptt":true}' | grep -q '"ptt":true,"ptt_lead_ms":100'; ok $? "switched on, 100 ms"
grep -q '"ptt":1,"ptt_lead_ms":100' /boot/dvbt/tx_rf.json; ok $? "saved"
quit; daemon; st 'j["ptt"]["enabled"] and j["ptt"]["lead_ms"]==100'; ok $? "still on after a restart"
key; feed; until_st 'j["ptt"]["on"]' 5; ok $? "the status shows it on the air"
post /api/admin/tx_rf '{"atten_db":-20}' > /dev/null
[ "$(code /api/admin/tx_rf '{"ptt":false}')" = 409 ]; ok $? "no change of the setting on the air"
sleep 2; post /api/tx/stop '{}' > /dev/null; sleep 0.5; order 100; ok $? "stop: PTT, 100 ms, RF; RF off, PTT off"
nofeed; sleep 3
key; feed; until_st 'j["on_air"]' 5; sleep 1.5; post /api/tx/inhibit '{"inhibit":true}' > /dev/null; sleep 0.5; order 100; ok $? "TX INHIBIT: the same order"
nofeed; post /api/tx/inhibit '{"inhibit":false}' > /dev/null; sleep 3
key; feed; until_st 'j["on_air"]' 5; sleep 1.5; nofeed; until_st 'not j["on_air"]' 5; sleep 0.2; order 100; ok $? "end of the input: the same order"
post /api/admin/tx_rf '{"ptt":true,"ptt_lead_ms":300}' > /dev/null
key; feed; until_st 'j["on_air"]' 5; sleep 1.5; touch /tmp/dvbt_tx_inhibit; sleep 0.5; order 300; ok $? "emergency stop file, 300 ms: the same order"
rm -f /tmp/dvbt_tx_inhibit; post /api/tx/inhibit '{"inhibit":false}' > /dev/null; nofeed; sleep 3
key; feed; until_st 'j["on_air"]' 5; sleep 1.5; kill -STOP $TX; sleep 1
grep -q "ptt 0" "$E"; ok $? "a hung program: PTT off without it"
kill -CONT $TX; sleep 2
python3 - "$E" <<'P'
import sys
e = [l.split() for l in open(sys.argv[1])]
# after the program goes on: RF off, PTT on, 300 ms, RF on
t = [int(x[2]) for x in e]
n = [x[0] + x[1] for x in e]
if len(t) == 6 and t[3] == t[4] and n[3] == 'ptt1': n[3], n[4] = n[4], n[3]      # both in one look of the model
sys.exit(0 if n == ["ptt1", "rf1", "ptt0", "rf0", "ptt1", "rf1"] and 400 <= t[2] - t[1] and t[5] - t[4] >= 285 else 1)
P
ok $? "when it goes on: RF off first, PTT, 300 ms, RF"
kill -KILL $TX; wait $TX 2>/dev/null; sleep 1; [ "$(grep ptt "$E" | tail -n 1 | cut -d' ' -f2)" = 0 ]; ok $? "a killed program: PTT off"
nofeed
[ "$(grep -c 'amplifier keyed' "$T/tx.log")" = 6 ] && awk '/amplifier keyed/ { n++; if ($4 < (n <= 3 ? 100 : 300)) bad = 1 } END { exit bad }' "$T/tx.log"; ok $? "the daemon's own times: never less than the setting"
[ $fail = 0 ] && echo "ALL PASS" || { tail -n 30 "$T/tx.log"; echo FAILED; }
exit $fail
