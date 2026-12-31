#!/usr/bin/env bash
# Tests the dashboard's way to the node, on the build machine: requests go over
# HTTP to dvbt_tx_daemon (app/dvbt/src/dvbt_asl.h, compiled for this machine),
# which runs asl_node with the image's own shell tools, which asks the image's
# own Asterisk under user-mode emulation. No board is needed or touched, and
# nothing is sent to AllStarLink (see test_node_package.sh).
#
# Usage: tools/asl3/test_api.sh [output/<board>]
#        (default: output/plutoskyr2_dvbt_asl)
# Needs root, qemu-arm-static, gcc, g++, curl and python3. The daemon keeps its files
# in /boot, so an empty one is put over it, for this script only (unshare).
#
# KEEP=1 leaves the daemon running for a look at the page, until Enter is pressed.

[ -n "${ASL_API_NS:-}" ] || exec env ASL_API_NS=1 unshare -m bash "$0" "$@"
set -u
# shellcheck source=tools/asl3/lib_node.sh
. "$(dirname "${BASH_SOURCE[0]}")/lib_node.sh"
PORT="${PORT:-18189}"
# /run and /tmp too: the radio's lock and the TX INHIBIT file of a daemon that runs outside are not touched.
mount --make-rprivate / && mount -t tmpfs none /boot && mkdir -p /boot/dvbt /boot/asl /boot/w &&
	mount --bind "$W" /boot/w && mount -t tmpfs none /run && mount -t tmpfs none /tmp && mkdir "$W" && mount --bind /boot/w "$W" || exit 2

# asl_node as on the board: the image's shell, awk, sed and so on.
mkdir "$W/bb"
for t in awk sed tr grep mountpoint; do
	printf '#!/bin/sh\nexec "%s" "%s" %s "$@"\n' "$W/qemu" "$O/target/bin/busybox" $t > "$W/bb/$t"
done
cat > "$W/asl_node" <<EOF
#!/bin/sh
[ -e "$W/off" ] && exit 9
PATH="$W/bb:\$PATH" ASL_RUN="$W/a" ASL_AUDIO_PORT=15765 exec "$W/qemu" "$O/target/bin/busybox" ash "$W/root/usr/sbin/asl_node" "\$@"
EOF
# The FM radio: compiled for this machine, with a simulated chip (iio_shim.c). Lock and TX INHIBIT are the real files.
mkdir "$W/chip"; fm_chip "$W/chip"
gcc -shared -fPIC -O1 -DSHARED_FILES -o "$W/iio.so" "$TOP/tools/asl3/iio_shim.c" -ldl &&
	gcc -D_GNU_SOURCE -O2 -ffast-math -I "$TOP/app/dvbt/src" -I "$TOP/package/asl3-node/src" "$TOP/package/asl3-node/src/asl_fm.c" -lpthread -lm -o "$W/fm" ||
	{ echo "ERROR asl_fm does not compile" >&2; exit 2; }
printf '#!/bin/sh\nLD_PRELOAD="%s" FM_SIM="%s" exec "%s" "$@"\n' "$W/iio.so" "$W/chip" "$W/fm" > "$W/radio"
chmod +x "$W/radio"
export ASL_FM="$W/radio"
chmod +x "$W"/bb/* "$W/asl_node"
b() { ASL_CONF="$W/bconf" ASL_RUN="$W/b" "$W/root/usr/sbin/asl_node" "$@" 2>&1; }
a() { "$W/asl_node" "$@" 2>&1; }
DP=
cleanup() { [ -z "$DP" ] || kill "$DP" 2> /dev/null; a stop > /dev/null; b stop > /dev/null; }
trap cleanup EXIT

# ------------------------------------------------------------------- daemon
mkdir -p "$W/src"
cp -r "$TOP/app/dvbt" "$TOP/app/zynqrx" "$W/src/"
rm -f "$W"/src/dvbt/*.o "$W/src/dvbt/dvbt_tx_daemon" "$W/src/dvbt/dvbt_ssdpd"
if ! make -C "$W/src/dvbt" -j4 CFLAGS=-O1 CXXFLAGS=-O0 dvbt_tx_daemon dvbt_ssdpd > "$W/make.log" 2>&1 ||
	! gcc -shared -fPIC -O1 -o "$W/shim.so" "$TOP/app/dvbt/test/devmem_shim.c" -ldl; then
	echo "ERROR the daemon does not compile, see $W/make.log" >&2; tail -5 "$W/make.log" >&2; exit 2
fi
if grep -q 'dvbt_asl\.h.*warning' "$W/make.log"; then fail "dvbt_asl.h compiles without a warning"; else pass "dvbt_asl.h compiles without a warning"; fi
truncate -s 2G "$W/mem"          # sparse: stands in for /dev/mem
export DEVMEM_FILE="$W/mem" DVBT_CLAIM_FILE="$W/claim.json" DVBT_DEVNAME_OWN_FILE="$W/devname" \
	DVBT_ACCESS_LOG_FILE="$W/access.log" DVBT_ASL_BIN="$W/asl_node" DVBT_ASL_AUDIO_PORT=15765 \
	DVBT_ASL_VOICE_SOCK="$W/a/run/voice.sock"
python3 - "$W/mem" <<'P'
import struct, sys
with open(sys.argv[1], "r+b") as f:
    for a, v in ((0x43C40004, 0x44565458), (0x43C40024, 0x0006007F)): f.seek(a); f.write(struct.pack("<I", v))
P
daemon() {
	(cd "$W/src/dvbt" && LD_PRELOAD="$W/shim.so" exec ./dvbt_tx_daemon -p "$PORT" -f 0x43C40000 -H "${PAGE:-web/tx_standalone.html}") >> "$W/tx.log" 2>&1 &
	DP=$!
	for ((i = 0; i < 100; i++)); do curl -s -m 1 "localhost:$PORT/api/pair/status" > /dev/null && return; sleep 0.1; done
	echo "ERROR the daemon does not start, see $W/tx.log" >&2; exit 2
}

TOKEN=
# req GET|POST <path> [body]: prints "<HTTP status> <reply>"
req() {
	local r
	r=$(curl -s -m 90 -w ' %{http_code}' -X "$1" ${3:+-d "$3"} ${TOKEN:+-H "Authorization: Bearer $TOKEN"} "localhost:$PORT$2")
	echo "$r" >> "$W/replies"
	echo "${r##* } ${r% *}"
}
# t "<what>" <HTTP status> <python expression on j> GET|POST <path> [body]
t() {
	local out; out=$(req "$4" "$5" "${6:-}")
	if [ "${out%% *}" = "$2" ] && python3 -c 'import json,sys; j=json.loads(sys.argv[1]); sys.exit(0 if eval(sys.argv[2]) else 1)' "${out#* }" "$3" 2> /dev/null
	then pass "$1"; else fail "$1"; cut -c1-300 <<< "$out" | sed 's/^/      | /'; fi
}
is() { python3 -c 'import json,sys; j=json.loads(sys.argv[1]); sys.exit(0 if eval(sys.argv[2]) else 1)' "$(req GET /api/asl/status | cut -d' ' -f2-)" "$1" 2> /dev/null; }

# --------------------------------------------------------------- permissions
daemon
for r in "GET status" "GET config" "POST config" "POST connect" "POST disconnect" "POST power" "POST test" "POST rx_gate" "POST voice"; do
	t "not paired: $r is refused" 401 "j['auth_required']" "${r% *}" "/api/asl/${r#* }" '{"node":"1998","mode":"transceive","action":"start","callsign":"W1AW","seconds":9}'
done
TOKEN=$(req POST /api/pair '{"name":"test"}' | sed -n 's/.*"token":"\([0-9a-f]*\)".*/\1/p')
[ -n "$TOKEN" ]; check "a browser pairs" $?

# ------------------------------------------------------------------ settings
S=/api/asl/status; C=/api/asl/config
big=$(python3 -c 'import json; print(json.dumps({**{k: "1" * 430 for k in "node callsign iax_port rx_audio radio fm_rx_mhz fm_tx_mhz fm_mode fm_width fm_rx_tone fm_tx_tone usb_host usb_cos timezone fm_rx_port fm_tx_port fm_tx_limit fm_ppm rx_allow fm_tx_atten fm_rx_gain".split()}, "usb_rx_boost": True}))')
t "more than fits into one request is refused, and nothing of it counts" 400 "'Too much' in j['error']" POST $C "$big"
t "no settings: the node is off" 200 "not j['configured'] and not j['running'] and j['links']==[]" GET $S
t "no settings: the form has the defaults" 200 "not j['configured'] and j['iax_port']=='4569' and not j['password_set'] and not j['stats']" GET $C
t "no settings: connecting is refused" 409 "not j['ok']" POST /api/asl/connect '{"node":"1998","mode":"transceive"}'
t "no settings: starting is refused" 409 "not j['ok']" POST /api/asl/power '{"action":"start"}'
# What only a hand edit can set keeps this node off the network.
printf '# my note\r\nNODE=1997\r\nCALLSIGN=N0CALL\r\nIAX_BIND=127.0.0.1\r\nLOOKUP=file\r\nREGISTRAR=registrar.invalid\r\n' > /boot/asl/node.conf
printf '[nodes](+)\n1998 = radio@127.0.0.1:14582/1998,127.0.0.1\n' > /boot/asl/rpt.local.conf
before=$(cat /boot/asl/node.conf)
t "a wrong callsign is refused, with the reason" 400 "'CALLSIGN' in j['error']" POST $C '{"callsign":"N0 CALL"}'
t "a line break cannot smuggle in another setting" 400 "not j['ok']" POST $C '{"callsign":"N0CALL\nLOOKUP=dns"}'
t "a wrong port is refused" 400 "'IAX_PORT' in j['error']" POST $C '{"iax_port":"99999"}'
t "an empty change is refused" 400 "not j['ok']" POST $C '{"lookup":"dns"}'
[ "$(cat /boot/asl/node.conf)" = "$before" ]; check "refused changes leave node.conf alone" $?
t "settings are saved and the node started" 200 "j['ok']" POST $C '{"node":"63998","password":"s3cret\"$HOME`x","iax_port":"14581"}'
t "they read back, without the password" 200 "j['node']=='63998' and j['iax_port']=='14581' and j['password_set'] and 'password' not in j and j['iax_bind']=='127.0.0.1' and j['lookup']=='file'" GET $C
if grep -qx '# my note' /boot/asl/node.conf && grep -qxF 'PASSWORD="s3cret"$HOME`x"' /boot/asl/node.conf; then pass "the rest of node.conf is kept, the password is stored as typed"
else fail "the rest of node.conf is kept, the password is stored as typed"; fi

# -------------------------------------------------------------------- links
mkdir "$W/bconf"
printf 'NODE=1998\nCALLSIGN=N0CALL\nIAX_PORT=14582\nIAX_BIND=127.0.0.1\nLOOKUP=file\n' > "$W/bconf/node.conf"
printf '[nodes](+)\n63998 = radio@127.0.0.1:14581/63998,127.0.0.1\n' > "$W/bconf/rpt.local.conf"
b start
b_up() { b cli "core waitfullybooted" | grep -q 'fully booted'; }
until_ok 90 is "j['ready']"; check "the node is ready" $?
until_ok 90 b_up; check "a second node runs" $?
t "status: number, callsign, registration tried" 200 "j['running'] and j['node']=='63998' and j['callsign']=='N0CALL' and j['register'] and j['registration']=='waiting' and j['uptime_s']>0 and j['links']==[]" GET $S
t "connect, monitor only" 200 "j['connected']" POST /api/asl/connect '{"node":"1998","mode":"monitor"}'
t "the link is listed as monitor" 200 "len(j['links'])==1 and [j['links'][0][k] for k in ('node','direction','mode','connected','peer')]==['1998','out','monitor',True,'127.0.0.1'] and j['network']==['1998']" GET $S
t "connecting twice is refused" 400 "'already' in j['error']" POST /api/asl/connect '{"node":"1998","mode":"transceive"}'
t "disconnect" 200 "j['ok']" POST /api/asl/disconnect '{"node":"1998"}'
t "no link is left" 200 "j['links']==[] and j['network_total']==0" GET $S
t "connect, transceive" 200 "j['connected']" POST /api/asl/connect '{"node":"1998","mode":"transceive"}'
t "the link is listed as transceive" 200 "j['links'][0]['mode']=='transceive'" GET $S
expect "the other node sees the call come in" "$(b json status)" '"node":"63998".*"direction":"in"'
t "disconnect again" 200 "j['ok']" POST /api/asl/disconnect '{"node":"1998"}'
a cli rpt cmd 63998 ilink 13 1998 > /dev/null
until_ok 20 is "j['links'] and j['links'][0]['connected']"; check "a permanent link comes up" $?
t "a permanent link can be ended too" 200 "j['ok']" POST /api/asl/disconnect '{"node":"1998"}'
t "disconnecting what is not connected is refused" 400 "'not connected' in j['error']" POST /api/asl/disconnect '{"node":"1998"}'
t "its own number is refused" 400 "'own' in j['error']" POST /api/asl/connect '{"node":"63998","mode":"transceive"}'
t "a console command in place of a number is refused" 400 "not j['ok']" POST /api/asl/connect '{"node":"1998;core stop now","mode":"transceive"}'
t "a wrong mode is refused" 400 "not j['ok']" POST /api/asl/connect '{"node":"1998","mode":"3"}'

# An unknown node keeps the request waiting; the transmitter's requests must not wait with it.
req POST /api/asl/connect '{"node":"2999","mode":"transceive"}' > "$W/slow" &
SLOW=$!
sleep 1
ms=$(curl -s -m 20 -o /dev/null -w '%{time_total}' -H "Authorization: Bearer $TOKEN" "localhost:$PORT/api/tx/status" | awk '{print int($1 * 1000)}')
if kill -0 $SLOW 2> /dev/null && [ "$ms" -lt 500 ]; then pass "the transmitter answers while the node is busy ($ms ms)"
else fail "the transmitter answers while the node is busy ($ms ms)"; fi
t "a second change meanwhile is refused" 409 "'busy' in j['error']" POST /api/asl/disconnect '{"node":"1998"}'
wait $SLOW
expect "an unknown node is reported" "$(cat "$W/slow")" '^502 .*not found'

# ------------------------------------------------------------ sound on DVB-T
t "sound on DVB-T is off unless it is asked for" 200 "not j['dvbt_audio'] and not j['audio_arrives']" GET $S
t "it can be switched on" 200 "j['ok']" POST $C '{"dvbt_audio":true}'
grep -qx 'DVBT_AUDIO=yes' /boot/asl/node.conf; check "it is saved in node.conf" $?
until_ok 60 is "j['ready'] and j['audio_arrives']"; check "the node's sound arrives at the transmit daemon" $?
req POST /api/mux/config '{"enabled":true}' > /dev/null
t "the status says so, and that the multiplexer is on" 200 "j['dvbt_audio'] and j['audio_arrives'] and j['mux_enabled']" GET $S
t "the multiplexer counts whole frames" 200 "j['mux']['link_audio']['running'] and j['mux']['link_audio']['frames']>40 and j['mux']['link_audio']['bad_frames']==0" GET /api/mux/status
t "it does not switch the transmitter on" 200 "j['on_air'] is False" GET /api/repeater/status
req POST /api/mux/config '{"enabled":false}' > /dev/null
t "it can be switched off" 200 "j['ok']" POST $C '{"dvbt_audio":false}'
quiet() { is "not j['dvbt_audio'] and not j['audio_arrives']"; }
until_ok 30 quiet; check "then no sound arrives any more" $?
until_ok 90 is "j['ready']"; check "the node is ready after the changes" $?

# ---------------------------------------------------- DVB-T sound to AllStar
G=/api/asl/rx_gate
t "received sound stays off AllStar unless it is asked for" 200 "j['rx_audio']=='off' and j['rx_allow']==''" GET $C
t "the status says so" 200 "j['rx_audio']['mode']=='off' and j['rx_audio']['state']=='off'" GET $S
t "a lease is refused then" 409 "not j['ok']" POST $G '{"callsign":"W1AW","seconds":30}'
t "there is no value that lets everybody pass" 400 "'DVBT_RX_AUDIO' in j['error']" POST $C '{"rx_audio":"all"}'
t "a list of callsigns can be switched on" 200 "j['ok']" POST $C '{"rx_audio":"list","rx_allow":"W1AW, N0CALL"}'
t "it reads back" 200 "j['rx_audio']=='list' and j['rx_allow']=='W1AW, N0CALL'" GET $C
until_ok 90 is "j['ready'] and j['rx_audio']['state']=='no_signal'"; check "the node waits for a signal" $?
pid=$(cat "$W/a/run/asterisk.pid")
t "the list alone can be changed" 200 "j['ok']" POST $C '{"rx_allow":"K7XYZ"}'
[ "$(cat "$W/a/run/asterisk.pid")" = "$pid" ] && kill -0 "$pid" && grep -qx 'ALLOW K7XYZ' "$W/a/etc/dvbt_rx.conf"; check "it counts at once, without a restart" $?
t "other characters in it are refused" 400 "'DVBT_RX_ALLOW' in j['error']" POST $C '{"rx_allow":"K7XYZ\"; reboot"}'
grep -qx 'ALLOW K7XYZ' "$W/a/etc/dvbt_rx.conf"; check "and change nothing" $?
t "a program can be put in charge" 200 "j['ok']" POST $C '{"rx_audio":"api"}'
until_ok 90 is "j['ready'] and j['rx_audio']['mode']=='api'"; check "the node runs with it" $?
for b in '{"callsign":"W1AW"}' '{"seconds":30}' '{"callsign":"W1AW","seconds":301}' '{"callsign":"W1AW K7XYZ","seconds":30}' '{"callsign":"W1AW","seconds":-1}'; do
	t "a wrong lease is refused: $b" 400 "not j['ok']" POST $G "$b"
done
[ ! -e "$W/a/etc/dvbt_rx.lease" ]; check "and leaves nothing" $?
t "a lease is given" 200 "j['ok'] and j['new'] and j['callsign']=='W1AW' and j['seconds']==30" POST $G '{"callsign":"w1aw","seconds":30}'
req POST /api/asl/connect '{"node":"2999","mode":"transceive"}' > "$W/slow" &
SLOW=$!; sleep 1
t "it can be renewed while the node is busy" 200 "j['ok'] and not j['new']" POST $G '{"callsign":"W1AW","seconds":30}'
kill -0 $SLOW 2> /dev/null; check "(it still was)" $?
wait $SLOW
t "and ended" 200 "j['ok']" POST $G '{"callsign":"W1AW","seconds":0}'
[ ! -e "$W/a/etc/dvbt_rx.lease" ]; check "then it is gone" $?
[ "$(grep -c 'ASL_RX_GATE.*W1AW' "$W/access.log")" = 1 ]; check "the access log has the lease once, not its renewal" $?
expect "and who changed the setting" "$(cat "$W/access.log")" 'ASL_CONFIG.*DVB-T sound to AllStar: api'
t "it can be switched off" 200 "j['ok']" POST $C '{"rx_audio":"off"}'
until_ok 90 is "j['ready'] and j['rx_audio']['mode']=='off'"; check "the node runs without it" $?

# ------------------------------------------------------- voice of programs
V=/api/asl/voice
t "programs cannot talk unless it is asked for" 409 "j['reason']=='voice_off'" POST $V '{"action":"open"}'
t "the settings and the status say so" 200 "j['voice']=={'enabled':False,'open':0,'talker':''}" GET $S
t "it can be switched on" 200 "j['ok']" POST $C '{"app_voice":true}'
t "it reads back" 200 "j['app_voice'] is True" GET $C
until_ok 90 is "j['ready'] and j['voice']['enabled']"; check "the node runs with it" $?
opened() { [ "$(req POST $V '{"action":"open"}' | cut -c1-3)" = 200 ]; }
until_ok 30 opened; check "a program opens the voice" $?
until_ok 5 is "j['voice']['open']==1"; check "the status counts it" $?
out=$(req POST $V '{"action":"open"}')
id=$(sed -n 's/.*"session":"\([0-9a-f]\{32\}\)".*/\1/p' <<< "$out")
expect "the reply has all that a program needs" "$out" '^200 .*"session":"[0-9a-f]{32}","udp_port":15770,"codec":"ulaw","rate":8000,"frame_ms":20,"talk_limit_s":175,"idle_timeout_s":10'
cat > "$W/say.py" <<'P'
import socket, struct, sys, time
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); fl = 0
for n in range(1, 60):
    s.sendto(b"ASV1" + struct.pack(">BBHI", 1, 1, 0, n) + bytes.fromhex(sys.argv[1]) + b"\xff" * 160, ("127.0.0.1", 15770)); time.sleep(0.02)
    if n > 50: fl |= s.recv(300)[5]
    elif n > 5: s.recv(300)
print("flags", fl & 0x86)
P
python3 "$W/say.py" "$id" > "$W/said" & sleep 0.9
is "j['voice']['talker']=='test'"; check "the status names the program that talks" $?
wait $!; expect "it is told that it keys the node" "$(cat "$W/said")" '^flags 2$'
t "a second change does not wait for it, nor the other way round" 200 "j['ok']" POST $V "{\"action\":\"close\",\"session\":\"$id\"}"
python3 "$W/say.py" "$id" > "$W/said"
expect "after that the session is worth nothing" "$(cat "$W/said")" '^flags 128$'
opened; opened; opened
t "a fifth program is refused" 409 "j['reason']=='busy'" POST $V '{"action":"open"}'
ws() { python3 "$TOP/tools/asl3/ws_test.py" "$PORT" "$@" 2>&1; }
expect "and a fifth browser, with the reason" "$(ws "$TOKEN" open)" '^101 .*"reason":"busy"'
t "a wrong action is refused" 400 "not j['ok']" POST $V '{"action":"talk"}'
t "closing needs a session" 400 "not j['ok']" POST $V '{"action":"close"}'
expect "the access log says who opened it" "$(cat "$W/access.log")" '"user":"test".*ASL_VOICE.*opened'
if grep -q "$id" "$W/access.log" "$W/tx.log"; then fail "the session is in no log"; else pass "the session is in no log"; fi
# a browser: its own way in, the same voice
until_ok 15 is "j['voice']['open']==0"; check "sessions without packets end" $?
expect "a browser that is not paired is refused" "$(ws - open)" '^401$'
expect "a page of another site too" "$(ws "$TOKEN" open https://example.com)" '^403$'
expect "the board's own page is not" "$(ws "$TOKEN" open https://127.0.0.1:443)" '^101 \{"ok":true,"talk_limit_s":175\}$'
out=$(ws "$TOKEN" talk 15766 15770)
python3 -c 'import json,sys; j=json.loads(sys.argv[1]); sys.exit(not (j["sent"] >= 70 and j["sound"] >= j["sent"] - 5 and j["last"] < 1.9 and j["released"] and j["flags"] & 2 and not j["flags"] & 0x84))' "$out"
check "what a browser says goes into the node, and ends with the button" $?; echo "      | $out"
expect "rubbish ends the connection" "$(ws "$TOKEN" bad)" '^closed$'
until_ok 5 is "j['voice']['open']==0"; check "a browser that went leaves no session" $?
expect "the access log says who talked in a browser" "$(cat "$W/access.log")" '"user":"test".*ASL_VOICE.*in a browser'
t "without a USB radio there is nothing to measure" 409 "not j['ok']" GET /api/asl/meter
# what programs look for before they show anything: the board's description, in a network of its own
printf 'import fcntl, socket, struct\nfcntl.ioctl(socket.socket(), 0x8914, struct.pack("16sH22x", b"lo", 0x49))\n' > "$W/lo.py"
for v in "$O/target/usr/sbin/asl_voice" /none; do
	unshare -n bash -c "python3 '$W/lo.py'; DVBT_ASL_VOICE_BIN='$v' timeout 4 '$W/src/dvbt/dvbt_ssdpd' -L -c /boot/dvbt -A '$W' -p 18087 -T 8089 > /dev/null 2>&1 & sleep 1.5; curl -s -m 2 127.0.0.1:18087/device.json"
	echo
done > "$W/device"
python3 - "$W/device" <<'P'
import json, sys
a, b = [json.loads(x)["services"] for x in open(sys.argv[1]).read().split("\n") if x]
sys.exit(not (a["allstar"] == {"present": True, "voice": 1, "status": "http://127.0.0.1:8089/api/asl/status"} and "allstar" not in b and a["ingest"] == b["ingest"]))
P
check "the board's description offers it only when the image has it" $?
t "it can be switched off" 200 "j['ok']" POST $C '{"app_voice":false}'
until_ok 90 is "j['ready'] and not j['voice']['enabled']"; check "the node runs without it" $?
if pgrep -f 'asl_voice .*-p 15770 ' > /dev/null; then fail "and nothing listens for programs"; else pass "and nothing listens for programs"; fi

# ---------------------------------------------------------------- FM radio
M=/api/admin/sdr_mode; T=/api/tx/status
t "the radio is DVB-T's unless told otherwise" 200 "j['radio']=='dvbt' and not j['fm_tx'] and j['fm_rx_mhz']==''" GET $C
t "FM needs a frequency" 400 "'FM_RX_MHZ' in j['error']" POST $C '{"radio":"fm"}'
t "one outside the amateur bands is refused" 400 "'FM_RX_MHZ' in j['error']" POST $C '{"radio":"fm","fm_rx_mhz":"462.5625"}'
t "DVB-T still has the radio" 200 "not j['sdr_disarmed']" GET $T
t "FM can be chosen" 200 "j['ok']" POST $C '{"radio":"fm","rx_audio":"off","fm_rx_mhz":"446.000","fm_tx_mhz":"441.000","fm_tx":true,"fm_rx_tone":"100.0","timezone":"XST-9XDT,M3.2.0,M11.1.0"}'
t "with FM no program talks" 409 "j['reason']=='radio_fm'" POST $V '{"action":"open"}'
t "FM settings read back" 200 "[j[k] for k in ('radio','fm_rx_mhz','fm_tx_mhz','fm_tx','fm_rx_tone','fm_tx_tone','fm_mode')]==['fm','446.000','441.000',True,'100.0','none','repeater']" GET $C
B=/api/asl/test
fm_on() { is "j['ready'] and j['radio']=='fm' and j['fm']['state']=='listening'"; }
until_ok 90 fm_on; check "the FM radio listens" $?
# levels, announcements
pid=$(cat "$W/a/run/asterisk.pid"); fmp=$(pgrep -f "^$W/fm " | head -1)
t "levels can be saved" 200 "j['ok']" POST $C '{"fm_tx_atten":"45","fm_rx_gain":"50","fm_rx_audio":"-3","fm_tx_audio":"4","fm_squelch":"12"}'
t "they read back" 200 "[j[k] for k in ('fm_tx_atten','fm_rx_gain','fm_rx_audio','fm_tx_audio','fm_squelch')]==['45','50','-3','4','12']" GET $C
if grep -qx 'atten 45' "$W/a/etc/fm.conf" && grep -qx 'FM_TX_ATTEN=45' /boot/asl/node.conf; then pass "for the radio and on the card"; else fail "for the radio and on the card"; fi
[ "$(stat -c '%u %a' "$W/a/etc/fm.conf")" = "0 640" ]; check "only root can change them" $?
[ "$(cat "$W/a/run/asterisk.pid")" = "$pid" ] && kill -0 "$pid" && [ "$(pgrep -f "^$W/fm " | head -1)" = "$fmp" ]; check "without a restart" $?
until_ok 5 is "j['fm']['rx_gain_db']==50"; check "the radio has the new gain" $?
for b in '{"fm_tx_atten":"90"}' '{"fm_tx_atten":"-1"}' '{"fm_rx_gain":"74"}' '{"fm_rx_gain":"max"}' '{"fm_rx_audio":"21"}' '{"fm_tx_audio":"3.5"}' '{"timezone":"../../etc/passwd"}' '{"timezone":"UTC0;x"}'; do
	t "a wrong value is refused: $b" 400 "'must be' in j['error']" POST $C "$b"
done
grep -qx 'atten 45' "$W/a/etc/fm.conf"; check "and changes nothing" $?
t "a wrong test is refused" 400 "not j['ok']" POST $B '{"action":"time;core stop now"}'
t "a test without a name is refused" 400 "not j['ok']" POST $B '{}'
ups() { grep -c 'out_altvoltage1_TX_LO_powerdown 0' "$W/chip/events"; }
sends() { [ "$(ups)" -gt "$1" ]; }
listens() { is "not j['sending']" && fm_on; }
until_ok 40 listens
a cli "logger add channel said.log verbose(4)" > /dev/null
: > "$W/chip/events"
req POST /api/tx/inhibit '{"inhibit":true}' > /dev/null; until_ok 5 is "j['fm']['state']=='inhibited'"
t "nothing is announced under TX INHIBIT" 409 "'INHIBIT' in j['error']" POST $B '{"action":"time"}'
req POST /api/tx/inhibit '{"inhibit":false}' > /dev/null; until_ok 5 fm_on
[ "$(ups)" = 0 ]; check "(and nothing was sent)" $?
for x in time id status tone; do
	n=$(ups)
	t "the node can be told: $x" 200 "j['ok']" POST $B "{\"action\":\"$x\"}"
	until_ok 20 sends "$n"; check "it transmits" $?
	until_ok 40 listens; check "and stops again" $?
done
hour=$(TZ=XST-9XDT,M3.2.0,M11.1.0 date +%I); hour=${hour#0}
said=$(sed -n "/Playing 'rpt.thetimeis/,\$s,.*Playing 'digits/\([0-9]*\).*,\1,p" "$W/a/log/said.log" | head -1)
[ -n "$said" ] && { [ "$said" = "$hour" ] || [ "$said" = $(((hour + 10) % 12 + 1)) ]; }; check "the hour it says is that of the time zone ($said)" $?
grep -q 'hardwaregain -45.00' "$W/chip/events"; check "at the level that was saved" $?
t "the parrot waits for a transmission" 200 "j['ok']" POST $B '{"action":"parrot"}'
expect "the access log says who did it" "$(cat "$W/access.log")" 'ASL_TEST.*tone'
: > "$W/chip/events"
t "DVB-T has let go of the radio" 200 "j['sdr_disarmed'] and not j['armed']" GET $T
t "DVB-T cannot take it back meanwhile" 409 "'AllStar' in j['error']" POST $M '{"armed":true}'
t "handing it to another program does not cut the FM radio off" 200 "not j.get('armed')" POST $M '{"armed":false}'
sleep 1; fm_on; check "it still listens" $?
[ "$(grep -c 'out_altvoltage1_TX_LO_powerdown 0' "$W/chip/events")" = 0 ]; check "nothing of this switched a transmitter on" $?
req POST /api/tx/inhibit '{"inhibit":true}' > /dev/null
until_ok 5 is "j['fm']['state']=='inhibited'"; check "TX INHIBIT stops the FM transmitter too" $?
req POST /api/tx/inhibit '{"inhibit":false}' > /dev/null
until_ok 5 fm_on; check "and can be taken off again" $?
kill "$DP"; wait "$DP" 2> /dev/null; daemon
t "a transmit daemon that starts later leaves the radio alone" 200 "j['sdr_disarmed']" GET $T
fm_on; check "the FM radio did not notice" $?
t "the radio can be given back" 200 "j['ok']" POST $C '{"radio":"dvbt"}'
t "DVB-T has it again" 200 "not j['sdr_disarmed']" GET $T
until_ok 90 is "j['ready'] and j['radio']=='dvbt' and j['fm']['state']=='off'"; check "the node runs without FM" $?
if pgrep -f "^$W/fm " > /dev/null; then fail "the FM radio has ended"; else pass "the FM radio has ended"; fi
req POST /api/tx/inhibit '{"inhibit":true}' > /dev/null
t "TX INHIBIT that was on before" 200 "j['ok']" POST $C '{"radio":"fm"}'
until_ok 90 is "j['fm']['state']=='inhibited'"; check "holds for the FM radio" $?
req POST /api/tx/inhibit '{"inhibit":false}' > /dev/null
t "back to DVB-T" 200 "j['ok']" POST $C '{"radio":"dvbt"}'
until_ok 90 is "j['ready']"; check "the node is ready once more" $?
expect "the access log says who changed the radio" "$(cat "$W/access.log")" 'ASL_CONFIG.*radio: fm'

# --------------------------------------------------------- start, stop, daemon
t "stop" 200 "j['ok']" POST /api/asl/power '{"action":"stop"}'
t "it is stopped" 200 "j['configured'] and not j['running'] and not j['ready']" GET $S
t "start" 200 "j['ok']" POST /api/asl/power '{"action":"start"}'
until_ok 90 is "j['ready']"; check "it is ready again" $?
t "telephone tones over a USB radio are off unless told otherwise" 200 "j['usb_dtmf'] is False" GET $C
pid=$(cat "$W/a/run/asterisk.pid"); t "they can be allowed" 200 "j['ok']" POST $C '{"usb_dtmf":true}'
t "that reads back" 200 "j['usb_dtmf'] is True" GET $C
until_ok 90 is "j['ready']" && [ "$(cat "$W/a/run/asterisk.pid")" != "$pid" ]; check "and restarts the node, to count" $?
U=/api/asl/usb_radio
t "the radio module is asked for only with a USB radio" 409 "'USB radio' in j['error']" GET $U
t "a USB radio is chosen" 200 "j['ok']" POST $C '{"radio":"usb"}'
until_ok 90 is "j['ready'] and j['radio']=='usb'"; check "the node runs with it" $?
t "without its serial port the radio cannot be set" 409 "'plug' in j['error']" POST $U '{"squelch":"3"}'
python3 "$TOP/tools/asl3/sa818_sim.py" "$W/root" "$W/sa818" > "$W/sa818.out" & SIM=$!
until_ok 10 grep -q ready "$W/sa818.out"
t "the radio's settings are read" 200 "j['connected'] and j['rx_mhz']=='435.0000' and j['width']=='narrow'" GET $U
pid=$(cat "$W/a/run/asterisk.pid"); t "they are set" 200 "j['rx_mhz']=='446.1000' and j['tx_mhz']=='435.0000' and j['tx_tone']=='88.5'" POST $U '{"rx_mhz":"446.1","tx_tone":"88.5"}'
is "j['ready'] and j['usb']['mhz']=='446.1000'" && [ "$(cat "$W/a/run/asterisk.pid")" = "$pid" ]; check "without a restart of the node" $?
t "a wrong frequency is refused" 400 "'MHz' in j['error']" POST $U '{"rx_mhz":"500"}'
t "nothing to change" 400 "not j['ok']" POST $U '{}'
expect "the access log says who changed it" "$(cat "$W/access.log")" 'ASL_USB_RADIO'
code=$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$PORT$U"); expect "not for a caller that is not paired" "$code" '^401$'
kill "$SIM"; wait "$SIM" 2> /dev/null; rm -rf "$W/root/sys" "$W/root/dev"
t "back to DVB-T again" 200 "j['ok']" POST $C '{"radio":"dvbt"}'
until_ok 90 is "j['ready'] and j['radio']=='dvbt'"; check "the node runs as before" $?
pid=$(cat "$W/a/asl_node.pid")
kill -9 "$DP"; wait "$DP" 2> /dev/null; daemon
kill -0 "$pid" && is "j['ready']"; check "the node outlives the transmit daemon" $?
[ "$(ps -o cls= -p "$pid" | tr -d ' ')" = TS ] && [ "$(ps -o ni= -p "$pid" | tr -d ' ')" = 0 ]; check "the node runs at normal priority" $?
printf 'NODE=1997\nCALLSIGN=N0CALL\nPASWORD=s3cret\n' > "$W/broken"; cp /boot/asl/node.conf "$W/keep"; cp "$W/broken" /boot/asl/node.conf
t "a node.conf broken by hand is reported" 200 "'unknown setting' in j['problem']" GET $S
cp "$W/keep" /boot/asl/node.conf

if [ -n "${KEEP:-}" ]; then echo "http://localhost:$PORT/ token $TOKEN"; read -r _; fi

# ----------------------------------------------------- status of a busy node
# Canned console output: more links than two nodes can show, and names chosen to break JSON.
cat > "$W/console" <<'EOF'
#!/bin/sh
for x; do case "$x" in
-f) exec sleep 60 ;;
"rpt xnode"*) cat << 'X'
2000      192.0.2.7           0           OUT        01:02:03            ESTABLISHED
W1ABC-LONGNAME198.51.100.20       0           IN         00:00:09            ESTABLISHED
2"2\      (none)              3           OUT        00:00:00            CONNECTING


C2, R2001, T2000, T2002, TW1ABC-LONGNAME

RPT_ALINKS=3,2000RK,W1ABC-LONGNAMETU,2"2\CU
RPT_RXKEYED=1
RPT_TXKEYED=0

parrot_ena=0
tel_mode=2
X
;;
"core show uptime"*) echo "System uptime: 93784" ;;
"rpt show reg"*) echo "192.0.2.1:443    63998    203.0.113.9:4569     180  Registered" ;;
esac; done
EOF
chmod +x "$W/console"
a stop > /dev/null
export ASL_AST="$W/console"
a start; sleep 1
expect "a busy node: valid JSON with every link" "$(a json status | python3 -c '
import json, sys
j = json.load(sys.stdin); l = j["links"]
print([(x["node"], x["mode"], x["talking"], x["connected"], x["time"]) for x in l], j["network_total"], j["registration"], j["uptime_s"], j["receiving"], j["sending"])')" \
	"^\[\('2000', 'monitor', True, True, '01:02:03'\), \('W1ABC-LONGNAME', 'transceive', False, True, '00:00:09'\), \('22', 'transceive', False, False, '00:00:00'\)\] 5 registered 93784 True False$"
a stop > /dev/null
touch "$W/off"
t "a node program that fails gives an error, not a hang" 500 "not j['ok']" GET $S
rm "$W/asl_node"
t "an image without the node says so" 404 "'no AllStarLink' in j['error']" GET $S

# ------------------------------------------------------------------- secrets
if grep -q 's3cret' "$W/replies" "$W/access.log" "$W/tx.log"; then fail "the password is in no reply and no log"
else pass "the password is in no reply and no log"; fi
expect "changes are in the access log" "$(cat "$W/access.log")" 'ASL_CONNECT.*Node 1998, monitor'
kill "$DP"; DP=
b stop > /dev/null
trap - EXIT

echo
echo "$NPASS passed, $NFAIL failed. Logs: $W"
rm -r "${W:?}/root" "${W:?}/qemu" "${W:?}/src" "${W:?}/mem"
[ "$NFAIL" -eq 0 ]
