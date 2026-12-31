#!/usr/bin/env bash
# Tests the voice of paired programs (APP_VOICE=yes, doc/allstar_voice.md) on the
# build machine, and above all that the node is keyed only while a program holds
# its button: the image's node and its asl_voice run under user-mode emulation, a
# second node is linked to it, and voice_test.py is the programs. No board is
# needed or touched, and nothing is sent to AllStarLink. The way over HTTP is in
# test_api.sh.
#
# Usage: tools/asl3/test_voice.sh [output/<board>]
#        (default: output/plutoskyr2_dvbt_asl)
# WITH=usb: the same with RADIO=usb, where asl_voice is a client of the node (no interface is plugged in here).
# Needs root, qemu-arm-static, gcc and python3.

set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/asl3/lib_node.sh
. "$HERE/lib_node.sh"
AP=15825; BP=15835; IA=14593; IB=14594; WITH="${WITH:-}"
[ "$WITH" != usb ] || { AP=15865; BP=15875; IA=14599; IB=14600; }
export ASL_VOICE="$ASL_VOICE -l 5"
node() {
	local n=$1 p=$AP; shift; [ "$n" = a ] || p=$BP
	ASL_AUDIO_PORT=$p ASL_CONF="$W/$n/conf" ASL_RUN="$W/$n/run" "$W/root/usr/sbin/asl_node" "$@" 2>&1
}
cleanup() { for n in a b; do node $n stop > /dev/null; done; }
trap cleanup EXIT
mkdir -p "$W/a/conf" "$W/b/conf"
A="$W/a/conf/node.conf"
base='CALLSIGN=N0CALL\nIAX_BIND=127.0.0.1\nLOOKUP=file\n'

printf "NODE=1995\nIAX_PORT=$IA\n${base}" > "$A"
expect "off by default" "$(node a json config)" '"app_voice":false'
expect "and the reason is given" "$(node a json voice)" '"reason":"voice_off"'
printf "NODE=1995\nIAX_PORT=$IA\n${base}APP_VOICE=maybe\n" > "$A"
expect "another value is refused" "$(node a check)" 'APP_VOICE must be yes or no'
printf "NODE=1995\nIAX_PORT=$IA\n${base}APP_VOICE=yes\nRADIO=fm\nFM_RX_MHZ=435\nFM_MODE=simplex\n" > "$A"
expect "with the radio on FM it says so" "$(node a json voice)" '"reason":"radio_fm"'
printf "NODE=1995\nIAX_PORT=$IA\n${base}APP_VOICE=yes\nDVBT_AUDIO=yes\nDVBT_RX_AUDIO=list\nDVBT_RX_ALLOW=W1AW\n" > "$A"
if [ "$WITH" = usb ]; then
	cp -a "$O/target/usr/share/alsa" "$W/root/usr/share/"; export ALSA_CONFIG_DIR="$W/root/usr/share/alsa"
	echo RADIO=usb >> "$A"
fi
expect "a node that is off says so" "$(node a json voice)" '"reason":"node_off"'
printf "NODE=1996\nIAX_PORT=$IB\n${base}DVBT_AUDIO=yes\n" > "$W/b/conf/node.conf"
printf "[nodes](+)\n1996 = radio@127.0.0.1:$IB/1996,127.0.0.1\n" > "$W/a/conf/rpt.local.conf"
printf "[nodes](+)\n1995 = radio@127.0.0.1:$IA/1995,127.0.0.1\n" > "$W/b/conf/rpt.local.conf"

up() { node "$1" cli "core waitfullybooted" | grep -q 'fully booted'; }
linked() { node a cli rpt lstats 1995 | grep -q '1996.*ESTABLISHED'; }
pid() { pgrep -f "asl_voice .*-p $((AP + 5)) " | head -1; }
node a start; node b start
until_ok 90 up a; check "the node starts with the voice of programs" $?
until_ok 90 up b; check "a second node starts" $?
[ -n "$(pid)" ]; check "asl_voice runs" $?
uid=$(awk -F: '$1 == "asterisk" {print $3}' "$W/root/etc/passwd")
[ -n "$uid" ] && [ "$(awk '/^Uid:/ {print $2 $3 $4}' "/proc/$(pid)/status")" = "$uid$uid$uid" ]; check "it does not run as root" $?
got=$(ls -l "/proc/$(pid)/fd" | sed -n 's/.*socket:\[\([0-9]*\)\]/\1/p' | while read -r i; do
	awk -v i="$i" '$10 == i {print $2}' /proc/net/udp /proc/net/udp6; done | grep -v '^0100007F:')
[ "$got" = "00000000:$(printf %04X $((AP + 5)))" ]; check "only the port for the programs is open to the network" $?
[ "$(stat -c %a "$W/a/run/run/voice.sock")" = 700 ]; check "only root and the node open sessions" $?
node a cli rpt cmd 1995 ilink 3 1996 > /dev/null
until_ok 30 linked; check "the nodes are linked" $?
if [ "$WITH" = usb ]; then
	client() { node a cli core show channels concise | grep -q -i '^usrp/.*!Rpt!1995,X!'; }
	until_ok 20 client; check "asl_voice is a client of the node" $?
	expect "the node's radio is the USB interface" "$(node a cli rpt show channels 1995)" '^rxchannel *: *SimpleUSB/1995'
	if node a cli rpt lstats 1995 | grep -qi usrp; then fail "it is not among the links"; else pass "it is not among the links"; fi
	expect "nor does the other node hear of it" "$(node b cli rpt xnode 1996 | grep ALINKS)" '^RPT_ALINKS=1,1995T'
fi
sleep 6                                  # until the announcement of the link is over

out=$(python3 "$HERE/voice_test.py" $AP $BP "$W/a/run/run/voice.sock" 5 $WITH 2> "$W/py.log")
echo "$out"
NPASS=$((NPASS + $(grep -c '^PASS' <<< "$out"))); NFAIL=$((NFAIL + $(grep -c '^FAIL' <<< "$out")))
[ ! -s "$W/py.log" ]; check "the programs ran to their end" $?
[ -s "$W/py.log" ] && tail -5 "$W/py.log"
linked; check "the tones did not command the node" $?

# Received DVB-T sound has its own gate, which stays in place.
if [ "$WITH" != usb ]; then
gcc -O2 "$TOP/app/dvbt/test/tb_asl_rx.c" -o "$W/tap" 2> /dev/null || { echo "ERROR tb_asl_rx.c does not compile" >&2; exit 2; }
for s in "good:W1AW Board-3A7F" "bad:K7XYZ"; do
	python3 "$HERE/rx_audio.py" make "$W/${s%%:*}.pcm" 1000 4
	timeout 100 "$W/qemu" "$O/target/usr/bin/ffmpeg" -v error -y -f s16le -ar 48000 -ac 1 -i "$W/${s%%:*}.pcm" -ac 2 -c:a mp2 -b:a 128k \
		-metadata service_name="${s#*:}" -metadata service_provider=TEST -f mpegts "$W/${s%%:*}.ts" >> "$W/ff.log" 2>&1
done
hear() { python3 "$HERE/rx_audio.py" $((AP + 1)) $((BP + 2)) "$1" 0 true "$W/tap" "$W/$2.ts" $((AP + 3)); }
is() { if python3 -c 'import json,sys; j=json.loads(sys.argv[1]); sys.exit(0 if eval(sys.argv[2]) else 1)' "$2" "$3" 2> /dev/null; then pass "$1"; else fail "$1"; echo "      | $2" | cut -c1-400; fi; }
is "an allowed DVB-T station still gets through" "$(hear 7 good)" "j['played'] and 2.5 <= j['heard'].get('1000', 0) <= 4.2"
is "another one still does not" "$(hear 6 bad)" "j['played'] and j['in'] == 0"
else
	n=$(node a cli core show channels concise | grep -ci "^usrp/")
	[ "$n" = 1 ]; check "there is still one client" $?
	node a cli channel request hangup "$(node a cli core show channels concise | sed -n "s/!.*//;/^usrp/Ip")" > /dev/null
	sleep 1; until_ok 20 client; check "it comes back when it was hung up" $?
fi

old=$(pid); kill -9 "$old"
back() { [ -n "$(pid)" ] && [ "$(pid)" != "$old" ] && [ -S "$W/a/run/run/voice.sock" ]; }
until_ok 20 back; check "asl_voice is started again when it ends" $?
node a stop > /dev/null; check "the node stops" $?
sleep 1
[ -z "$(pid)" ]; check "and leaves nothing behind" $?
cleanup
trap - EXIT
if grep -Elq 'Segmentation|stack smashing|buffer overflow|double free' "$W"/[ab]/run/log/*; then fail "no crash or memory-check message in the logs"
else pass "no crash or memory-check message in the logs"; fi

echo
echo "$NPASS passed, $NFAIL failed. Logs: $W/<a|b>/run/log"
rm -r "${W:?}/root" "${W:?}/qemu"
[ "$NFAIL" -eq 0 ]
