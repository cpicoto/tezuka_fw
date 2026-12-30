#!/bin/bash
# When the transmitter keys and when it stays off: a stop while the input goes on (issue 72), the reason and the log of
# a stop (issue 73), an RTMP publisher that changes its codec (issue 74). Runs the transmit daemon on a PC: a file in
# place of the FPGA registers (devmem_shim.c), and a script named iio_writedev that takes the samples at the speed
# of the radio. Needs root (unshare), python3, curl and ffmpeg. Use: make all && sudo test/tx_keying.sh
[ -n "$TX_KEY_NS" ] || exec env TX_KEY_NS=1 unshare -mn bash "$0" "$@"
cd "$(dirname "$0")/.." || exit 1
mount --make-rprivate / && mount -t tmpfs none /boot && mount -t tmpfs none /run && mount -t tmpfs none /tmp || exit 1   # no settings of this PC
python3 - <<'P' || exit 1                     # and a network of its own (ports, no NTP): switch its loopback on
import fcntl, socket, struct
fcntl.ioctl(socket.socket(), 0x8914, struct.pack("16sh14x", b"lo", 1))
P
T=$(mktemp -d); P=18089; U=localhost:$P; fail=0; FEED=
trap 'kill $TX $REGS $FEED 2>/dev/null; wait 2>/dev/null; rm -rf "$T"' EXIT
mkdir -p /boot/dvbt "$T/bin" || exit 1
K=Abc123_fake-KEY_4567
echo '{"pairing":false}' > /boot/dvbt/auth.json; echo "{\"rtmp_key\":\"$K\"}" > /boot/dvbt/tx_rf.json
[ -x /usr/bin/ffmpeg_remux ] || ln -s "$(command -v ffmpeg)" /boot/dvbt/ffmpeg_remux
${CC:-gcc} -shared -fPIC -O1 -o "$T/shim.so" test/devmem_shim.c -ldl || exit 1
cat > "$T/bin/iio_writedev" <<'P'
#!/usr/bin/env python3
import os, time
rate = float(open(os.environ["TX_RATE_FILE"]).read()); t0 = time.monotonic(); n = 0
while True:
    b = os.read(0, 16384)
    if not b: break
    n += len(b); d = t0 + n / rate - time.monotonic()
    if d > 0: time.sleep(d)
P
chmod +x "$T/bin/iio_writedev"
cat > "$T/regs.py" <<'P'
import mmap, struct, sys, time
f = open(sys.argv[1], "r+b"); m = mmap.mmap(f.fileno(), 0x1000, offset=0x43C40000); k = 0
m[4:8] = struct.pack("<I", 0x44565458); m[0x24:0x28] = struct.pack("<I", 0x0006007F)
while True:                                     # modulator active, and its symbol counter runs
    k += 20; m[8:12] = struct.pack("<I", 1); m[12:16] = struct.pack("<I", k); time.sleep(0.02)
P
cat > "$T/feed.py" <<'P'
import socket, sys, time
tcp = len(sys.argv) > 1                         # feed.py SECONDS: over TCP, and then closed
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM if tcp else socket.SOCK_DGRAM); s.connect(("127.0.0.1", 5000)); cc = 0; n = 0; t0 = time.monotonic()
while not tcp or time.monotonic() - t0 < float(sys.argv[1]):
    b = b""
    for _ in range(7): b += bytes([0x47, 1, 0, 0x10 | cc]) + bytes(184); cc = (cc + 1) & 15
    try: s.send(b)
    except ConnectionRefusedError: pass
    n += 1
    d = t0 + n * 7 * 1504 / 1.2e6 - time.monotonic()
    if d > 0: time.sleep(d)
P
export PATH="$T/bin:$PATH" TX_RATE_FILE="$T/rate" DEVMEM_FILE="$T/mem" DVBT_CLAIM_FILE="$T/claim.json" DVBT_DEVNAME_OWN_FILE="$T/devname"
truncate -s 2G "$T/mem"; python3 "$T/regs.py" "$T/mem" & REGS=$!
for _ in $(seq 50); do [ "$(od -An -tx4 -j $((0x43C40004)) -N 4 "$T/mem")" = " 44565458" ] && break; sleep 0.1; done
ok() { if [ "$1" = 0 ]; then echo "PASS $2"; else echo "FAIL $2"; fail=1; fi; }
st() { curl -s -m 5 $U/api/tx/status | python3 -c 'import json,sys; j=json.load(sys.stdin); sys.exit(0 if eval(sys.argv[1]) else 1)' "$1" 2> /dev/null; }
until_st() { for _ in $(seq $(($2 * 10))); do st "$1" && return 0; sleep 0.1; done; return 1; }   # EXPRESSION SECONDS
never_st() { for _ in $(seq $(($2 * 10))); do st "$1" && return 1; sleep 0.1; done; return 0; }
logged() { grep -c "$1" "$T/tx.log"; }
post() { curl -s -m 5 -o /dev/null -d "$2" $U$1; }
feed() { python3 "$T/feed.py" & FEED=$!; }
nofeed() { kill $FEED 2>/dev/null; wait $FEED 2>/dev/null; FEED=; }
start_tx() {   # STANDARD
    [ "$1" = dvbt ] && echo 180000 > "$T/rate" || echo 5000000 > "$T/rate"
    post /api/tx/start '{"freq_mhz":1265,"bw_mhz":2,"standard":"'$1'","modulation":"16QAM","fec":"2/3","t2_modulation":"QPSK","t2_rate":"5/6","source":"udp","auto_key":true,"require_heartbeat":false}'
}
daemon() {
    LD_PRELOAD="$T/shim.so" ./dvbt_tx_daemon -p $P -f 0x43C40000 -H web/tx_standalone.html > "$T/tx.log" 2>&1 & TX=$!
    until_st 1 10 || { echo "FAIL the daemon did not start"; tail -n 8 "$T/tx.log"; exit 1; }
    post /api/tx/inhibit '{"inhibit":true}'; post /api/tx/inhibit '{"inhibit":false}'
}

for s in dvbt dvbt2; do
    echo "== $s: stop while the input goes on"
    daemon; start_tx $s; feed
    until_st 'j["on_air"]' 5; ok $? "$s: on the air"
    sleep 2.5; post /api/tx/stop '{}'
    until_st 'not j["on_air"]' 1; ok $? "$s: the stop takes it off the air"
    never_st 'j["on_air"]' 5; ok $? "$s: it stays off while the input goes on"
    st 'j["stop_hold"] and j["armed"]'; ok $? "$s: the status says why"
    st 'j["latency"]["unkey_reason"]=="stop" and j["session"]["unkey_reason"]=="stop"'; ok $? "$s: the reason is stop"
    [ "$(logged '^\[tx\] unkey (stop)')" = 1 ] && [ "$(logged '^\[tx\] session: ')" = 1 ]; ok $? "$s: one unkey and one session line"
    start_tx $s; until_st 'j["on_air"] and not j["stop_hold"]' 3; ok $? "$s: a start keys while the input goes on"
    sleep 1; post /api/tx/stop '{}'; sleep 0.5; nofeed
    until_st 'not j["stop_hold"]' 4; ok $? "$s: the hold ends with the input"
    st 'not j["on_air"] and j["armed"]'; ok $? "$s: armed, off the air"
    feed; until_st 'j["on_air"]' 3; ok $? "$s: the next input keys the armed board"
    sleep 1; nofeed; until_st 'not j["on_air"] and j["latency"]["unkey_reason"]=="idle"' 5; ok $? "$s: the end of the input is reported as idle"
    feed; until_st 'j["on_air"]' 3; sleep 0.5
    n=$(logged '(restart)'); post /api/tx/start '{"freq_mhz":1265,"bw_mhz":2,"standard":"'$s'","gi":"1/8","modulation":"QPSK","fec":"1/2","t2_modulation":"QPSK","t2_rate":"1/2","source":"udp","auto_key":true,"require_heartbeat":false}'
    sleep 1.5; [ "$(logged '(restart)')" -gt "$n" ] && st 'j["on_air"]'; ok $? "$s: a new mode on the air is still a restart"
    nofeed; sleep 3; post /api/tx/stop '{}'; feed; until_st 'j["on_air"]' 2; ok $? "$s: a stop with nothing running holds nothing"
    nofeed; until_st 'not j["on_air"]' 5
    post /api/tx/start '{"freq_mhz":1265,"bw_mhz":2,"standard":"'$s'","modulation":"QPSK","fec":"1/2","t2_modulation":"QPSK","t2_rate":"1/2","source":"udp","auto_key":true,"prekey_s":10,"require_heartbeat":false}'
    until_st 'j["on_air"]' 3; ok $? "$s: pre-key: on the air before the input"
    post /api/tx/stop '{}'; until_st 'not j["on_air"]' 1 && never_st 'j["on_air"]' 5; ok $? "$s: a stop ends the pre-key"
    python3 "$T/feed.py" 3; post /api/tx/stop '{}'; sleep 0.3; python3 "$T/feed.py" 4 & FEED=$!
    until_st 'j["on_air"]' 3; ok $? "$s: a stop just after a TCP source has closed does not hold the next one"
    wait $FEED; until_st 'not j["on_air"]' 5
    kill $TX; wait $TX 2>/dev/null
    [ "$(logged 'key-up at')" = "$(logged '^\[tx\] unkey')" ] || [ "$(logged 'key-up at')" = $(($(logged '^\[tx\] unkey') + 1)) ]; ok $? "$s: every transmission has its unkey line"
done

for mux in false true; do
echo "== RTMP: the publisher changes its codec, multiplexer $mux"
daemon; post /api/mux/config '{"enabled":'$mux'}'
# one ffmpeg process that does not connect again, as the app; its exit code tells whether the board kept the connection
publish() {   # ENCODER SECONDS
    local o; [ "$1" = libx265 ] && o="-x265-params log-level=none:keyint=30" || o="-g 30 -pix_fmt yuv420p"
    timeout -k 2 $(($2 + 12)) ffmpeg -v error -re -f lavfi -i testsrc=s=320x180:r=30 -f lavfi -i sine=r=44100 -t $2 -c:v $1 -preset ultrafast $o -b:v 600k \
        -c:a aac -f flv "rtmp://127.0.0.1:1935/live/$K" < /dev/null > "$T/pub.log" 2>&1
}
for c in libx264 libx265 libx265 libx264; do
    n=$(logged '^Output #0'); start_tx dvbt2; publish $c 6 & PUB=$!
    [ $c = libx265 ] && v=hevc || v=h264
    until_st 'j["on_air"] and j["video_codec"]=="'$v'"' 6; ok $? "rtmp $v: on the air at the first try"
    wait $PUB; ok $? "rtmp $v: the publisher kept its connection"
    until_st 'not j["on_air"]' 5; [ "$(logged '^Output #0')" = $((n + 1)) ]; ok $? "rtmp $v: one output, off the air at the end"
done
[ "$(logged '^\[rtmp\] publisher .* filters$')" = 2 ] && [ "$(logged 'publisher kept')" -ge 2 ]; ok $? "rtmp: two codec changes"
publish libx264 8 & PUB=$!; until_st 'j["on_air"]' 6
timeout 5 ffmpeg -v error -f lavfi -i testsrc=s=320x180:r=30 -t 1 -c:v libx264 -f flv "rtmp://127.0.0.1:1935/live/$K" < /dev/null > /dev/null 2>&1
[ $? != 0 ] && st 'j["on_air"]'; ok $? "rtmp: a second publisher is refused, the first goes on"
post /api/tx/stop '{}'; until_st 'not j["on_air"]' 1 && never_st 'j["on_air"]' 2; ok $? "rtmp: a stop holds while the publisher goes on"
wait $PUB; until_st 'not j["stop_hold"]' 3; ok $? "rtmp: the hold ends with the publisher"
publish libx264 4 & PUB=$!; until_st 'j["on_air"]' 6; ok $? "rtmp: the next publisher keys the armed board"; wait $PUB
kill $TX; wait $TX 2>/dev/null
[ $fail = 0 ] || { tail -n 40 "$T/tx.log" | sed -E "s/$K/<key>/g"; break; }
done
[ $fail = 0 ] && echo "ALL PASS" || echo "FAILED"
exit $fail
