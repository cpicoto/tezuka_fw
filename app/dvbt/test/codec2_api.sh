#!/bin/bash
# The way of the voice through dvbt_tx_daemon: POST /api/asl/voice with "target":"dvbt", dvbt_c2enc, the multiplexer.
# On a PC, with a file in place of /dev/mem (devmem_shim.c). Called by codec2.sh: codec2_api.sh <dvbt_c2enc> <raw sound>
# Above all: voice must not key an armed transmitter, which an input on UDP port 5000 does.
[ -n "$C2_NS" ] || exec env C2_NS=1 unshare -m bash "$0" "$@"
cd "$(dirname "$0")/.." || exit 1
ENC=$1; RAW=$2; T=$(mktemp -d); PORT=18289; fail=0; TX=; EN=
trap 'kill $TX $EN 2>/dev/null; wait 2>/dev/null; rm -rf "$T"' EXIT
mount --make-rprivate / && mount -t tmpfs none /boot && mount -t tmpfs none /run && mkdir -p /boot/dvbt || exit 1
echo '{"pairing":false}' > /boot/dvbt/auth.json
make -s dvbt_tx_daemon && ${CC:-gcc} -shared -fPIC -O1 -o "$T/shim.so" test/devmem_shim.c -ldl || exit 1
export DEVMEM_FILE="$T/mem" DVBT_CLAIM_FILE="$T/claim.json" DVBT_DEVNAME_OWN_FILE="$T/devname" DVBT_ASL_BIN=/none
export DVBT_C2_SOCK="$T/codec2.sock" DVBT_C2_TS_PORT=25662
# in place of the radio: takes the packets at the rate of 2 MHz, QPSK 2/3, and holds few of them, as the DMA does
mkdir "$T/bin"
cat > "$T/bin/iio_writedev" <<'P'
#!/usr/bin/env python3
import fcntl, os, time
while True:
    try: fcntl.fcntl(0, 1031, 8192); break             # F_SETPIPE_SZ: not while there is more in it
    except OSError: os.read(0, 8192)
t = time.monotonic()
while True:
    b = os.read(0, 4096)
    if not b: break
    t = max(t, time.monotonic() - 0.05) + len(b) * 8 / 2010695
    time.sleep(max(0, t - time.monotonic()))
P
chmod +x "$T/bin/iio_writedev"; export PATH="$T/bin:$PATH"
truncate -s 2G "$T/mem"
python3 - "$T/mem" <<'P'
import struct, sys
with open(sys.argv[1], "r+b") as f:
    for a, v in ((0x43C40004, 0x44565458), (0x43C40024, 0x0006007F)): f.seek(a); f.write(struct.pack("<I", v))
P
start() {
    LD_PRELOAD="$T/shim.so" DVBT_C2_BIN=$1 ./dvbt_tx_daemon -p $PORT -f 0x43C40000 -H web/tx_standalone.html > "$T/tx.log" 2>&1 & TX=$!
    for _ in $(seq 50); do curl -s -m 1 localhost:$PORT/api/tx/status > /dev/null && return; sleep 0.1; done
    echo "FAIL  the daemon does not start"; tail -n 8 "$T/tx.log"; exit 1
}
t() {   # NAME HTTP-CODE PYTHON-EXPRESSION-ON-j PATH [BODY]
    local c; if [ -n "$5" ]; then c=$(curl -s -m 5 -o "$T/o" -w '%{http_code}' -d "$5" "localhost:$PORT$4"); else c=$(curl -s -m 5 -o "$T/o" -w '%{http_code}' "localhost:$PORT$4"); fi
    if [ "$c" = "$2" ] && python3 -c 'import json,sys; j=json.load(open(sys.argv[1])); sys.exit(0 if eval(sys.argv[2]) else 1)' "$T/o" "$3"
    then echo "PASS  $1"; else echo "FAIL  $1 (HTTP $c): $(head -c 400 "$T/o")"; fail=1; fi
}
V=/api/asl/voice; OPEN='{"action":"open","target":"dvbt"}'
start /none
t "an image without the encoder says so" 404 "not j['ok']" $V "$OPEN"
t "and in its capabilities" 200 "j['mux']['codec2_voice'] is False" /api/tx/capabilities
kill $TX; wait $TX 2> /dev/null
start "$ENC"
t "an image with it" 200 "j['mux']['codec2_voice'] is True" /api/tx/capabilities
t "the AllStar voice is still the default" 404 "'AllStarLink' in j['error']" $V '{"action":"open"}'
t "the multiplexer is needed" 409 "j['reason']=='mux_off'" $V "$OPEN"
t "the multiplexer goes on" 200 "True" /api/mux/config '{"enabled":true}'
t "the encoder is needed" 409 "j['reason']=='starting'" $V "$OPEN"
"$ENC" -p 25661 -o 25662 -s "$T" & EN=$!
sleep 0.3
t "a wrong mode is refused" 400 "'codec2_mode' in j['error']" $V '{"action":"open","target":"dvbt","codec2_mode":"9600"}'
t "a wrong target is refused" 404 "not j['ok']" $V '{"action":"open","target":"radio"}'
t "the transmitter is armed" 200 "j['ok'] and j['armed']" /api/tx/start '{"freq_mhz":1266,"standard":"dvbt","source":"udp","auto_key":true,"callsign":"W1AW_TEST"}'
sleep 3
t "and off the air" 200 "j['armed'] and not j['on_air']" /api/tx/status
t "the voice opens" 200 "j['udp_port']==25661 and j['codec']=='ulaw' and j['target']=='dvbt' and j['codec2_mode']=='3200'" $V "$OPEN"
ID=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["session"])' "$T/o")
cat > "$T/say.py" <<'P'
import socket, struct, sys, time
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
for n in range(1, int(sys.argv[2]) + 1):
    s.sendto(b"ASV1" + struct.pack(">BBHI", 1, 1, 0, n) + bytes.fromhex(sys.argv[1]) + b"\x8f" * 160, ("127.0.0.1", 25661)); time.sleep(0.02)
P
( for _ in $(seq 40); do curl -s -m 1 localhost:$PORT/api/tx/status; echo; sleep 0.1; done ) > "$T/during" & W=$!
python3 "$T/say.py" "$ID" 200
wait $W
python3 - "$T/during" <<'P' || fail=1
import json, sys
j = [json.loads(x) for x in open(sys.argv[1]) if x.strip()]
ok = len(j) > 20 and not any(x["on_air"] for x in j) and all(x["armed"] for x in j)
print("PASS" if ok else "FAIL", " talking for 4 s does not key the armed transmitter (%d looks)" % len(j))
sys.exit(not ok)
P
grep -q "$ID" "$T/tx.log" /boot/dvbt/access.log && { echo "FAIL  the session is in a log"; fail=1; } || echo "PASS  the session is in no log"
grep -q 'DVBT_VOICE' /boot/dvbt/access.log && echo "PASS  the access log says that it was opened" || { echo "FAIL  access log"; fail=1; }
# the same kind of stream on the input port: this one keys, so the looks above would have seen it
"$ENC" -t "$T/in.ts" "$RAW"
python3 - "$T/in.ts" <<'P' &
import socket, sys, time
d = open(sys.argv[1], "rb").read(); s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
for i in range(0, len(d) - 187, 188): s.sendto(d[i:i + 188], ("127.0.0.1", 5000)); time.sleep(0.02)
P
IN=$!; sleep 1.5
t "a stream on UDP port 5000 does key it" 200 "j['on_air']" /api/tx/status
t "and then no voice is taken" 409 "j['reason']=='input_active'" $V "$OPEN"
t "nor did the session end for it" 200 "j['ok']" $V "{\"action\":\"close\",\"target\":\"dvbt\",\"session\":\"$ID\"}"
wait $IN; sleep 3
# on the air by the operator, without an input: now the voice is in what goes out
t "the operator keys the transmitter" 200 "j['ok']" /api/tx/start '{"freq_mhz":1266,"standard":"dvbt","source":"udp","auto_key":false,"callsign":"W1AW_TEST"}'
sleep 1.5
t "on the air" 200 "j['on_air']" /api/tx/status
t "the voice opens" 200 "j['codec2_mode']=='1300'" $V '{"action":"open","target":"dvbt","codec2_mode":"1300"}'
ID=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["session"])' "$T/o")
curl -s -N -m 8 localhost:$PORT/stream.ts > "$T/air.ts" & W=$!
sleep 1; python3 "$T/say.py" "$ID" 200
t "the multiplexer has it as the sound of service 1" 200 "(lambda s: s['running'] and s['clock_locked'] and not s['drop_pkts'] and [(e['kind'],e['out_pid']) for e in s['es']]==[('audio',0x642)])(j['mux']['sources'][0])" /api/mux/status
wait $W
python3 - "$T/air.ts" <<'P' || fail=1
import sys
sys.argv, path = ["codec2_check.py", "none"], sys.argv[1]
exec(open("test/codec2_check.py").read().rsplit("sys.exit(main())", 1)[0])
es, clock, units, lost = read(path)
ov = overs(units)
n = [sum(u[4] for u in o) for o in ov]
check("what goes out has 4 s of it, whole, with the callsign of the transmission", es == 0x642 and not lost and len(n) == 1 and 98 <= n[0] <= 115 and ov[0][-1][2] & 2 and
      all((u[3], u[6], u[2] & 4) == (4, "W1AW", 4) for u in units), (es, lost, n))
check("its clock is right", all(0 < (u[0] - u[1]) % 2**33 < 3 * 90000 for u in units), [((u[0] - u[1]) % 2**33) / 90000 for u in units])
sys.exit(bad != 0)
P
t "it closes" 200 "j['ok']" $V "{\"action\":\"close\",\"target\":\"dvbt\",\"session\":\"$ID\"}"
exit $fail
