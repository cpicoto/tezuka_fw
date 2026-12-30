#!/usr/bin/env bash
# Tests the way from the node to the DVB-T transmitter (DVBT_AUDIO=yes) on the
# build machine: two of the image's Asterisk nodes, linked, and the image's
# asl_dvbt_bridge run under user-mode emulation. A tone goes into one node, over
# the link, out of the other, through the bridge and the transmitter's
# multiplexer (compiled for this machine), and the image's own ffmpeg decodes
# PID 0x645 of the result. No board is needed or touched, nothing is transmitted
# and nothing is sent to AllStarLink (see test_node_package.sh).
#
# It also counts every packet on the loopback interface: none may go into the
# node that feeds the transmitter.
#
# Usage: tools/asl3/test_bridge.sh [output/<board>]
#        (default: output/plutoskyr2_dvbt_asl)
# Needs root, qemu-arm-static, gcc and python3.

set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/asl3/lib_node.sh
. "$HERE/lib_node.sh"

# On the board 15645 to 15647. a feeds the transmitter; b is a linked node whose
# USRP channel stands in for someone's radio.
AP=15745; BP=15755
node() {
	local n=$1 p=$AP; shift; [ "$n" = a ] || p=$BP
	ASL_AUDIO_PORT=$p ASL_CONF="$W/$n/conf" ASL_RUN="$W/$n/run" "$W/root/usr/sbin/asl_node" "$@" 2>&1
}
cleanup() { for n in a b; do node $n stop > /dev/null; done; }
trap cleanup EXIT
mkdir -p "$W/a/conf" "$W/b/conf"
A="$W/a/conf/node.conf"
json() { python3 -c 'import json,sys; j=json.loads(sys.argv[1]); sys.exit(0 if eval(sys.argv[2]) else 1)' "$1" "$2" 2> /dev/null; }
is() { if json "$2" "$3"; then pass "$1"; else fail "$1"; echo "      | $2" | cut -c1-300; fi; }

CC_LOG="$W/cc.log"
gcc -O2 -Wall -Wextra "$TOP/app/dvbt/test/tb_mux_link.c" -lm -lpthread -o "$W/mux" 2> "$CC_LOG" ||
	{ echo "ERROR the multiplexer does not compile, see $CC_LOG" >&2; exit 2; }
if out=$("$W/mux"); then pass "the multiplexer carries such audio next to every other input"
else fail "the multiplexer carries such audio next to every other input"; grep FAIL <<< "$out" | head -5; fi

# ---------------------------------------------------------------- the setting
base='CALLSIGN=N0CALL\nIAX_BIND=127.0.0.1\nLOOKUP=file\n'
printf "NODE=1997\nIAX_PORT=14591\n$base" > "$A"
expect "without the setting the node has no part in DVB-T" "$(node a check)" 'DVB-T audio no,'
printf "NODE=1997\nIAX_PORT=14591\n${base}DVBT_AUDIO=1\n" > "$A"
expect "a value other than yes or no is refused" "$(node a check)" 'DVBT_AUDIO must be yes or no'
printf "NODE=1997\nIAX_PORT=14591\n${base}DVBT_AUDIO=yes\n" > "$A"
printf "NODE=1998\nIAX_PORT=14592\n${base}DVBT_AUDIO=yes\n" > "$W/b/conf/node.conf"
printf '[nodes](+)\n1998 = radio@127.0.0.1:14592/1998,127.0.0.1\n' > "$W/a/conf/rpt.local.conf"
printf '[nodes](+)\n1997 = radio@127.0.0.1:14591/1997,127.0.0.1\n' > "$W/b/conf/rpt.local.conf"

up() { node "$1" cli "core waitfullybooted" | grep -q 'fully booted'; }
apid() { cat "$W/$1/run/run/asterisk.pid" 2> /dev/null; }
bpid() { pgrep -f "asl_dvbt_bridge .*-o $AP\$" | head -1; }
node a start; node b start
until_ok 90 up a; check "the node starts with the DVB-T transmitter as its radio" $?
until_ok 90 up b; check "a second node starts" $?
expect "its radio channel is the bridge's" "$(node a cli rpt show channels 1997)" "(USRP|usrp)/127.0.0.1:$((AP + 2)):$((AP + 1))"
[ -n "$(bpid)" ]; check "the bridge runs" $?
uid=$(awk -F: '$1 == "asterisk" {print $3}' "$W/root/etc/passwd")
[ -n "$uid" ] && [ "$(awk '/^Uid:/ {print $2 $3 $4}' "/proc/$(bpid)/status")" = "$uid$uid$uid" ]; check "it does not run as root" $?
# every UDP and TCP port of the node and the bridge, by socket inode
ports() {
	for p in "$(apid a)" "$(bpid)"; do ls -l "/proc/$p/fd" | sed -n 's/.*socket:\[\([0-9]*\)\]/\1/p'; done | while read -r i; do
		awk -v i="$i" '$10 == i && ($4 == "0A" || $4 == "07") && $2 !~ /:0000$/ {print $2}' /proc/net/udp /proc/net/udp6 /proc/net/tcp /proc/net/tcp6
	done | sort -u | tr '\n' ' '
}
want=$(for p in 14591 $((AP + 1)) $((AP + 2)); do printf '0100007F:%04X\n' "$p"; done | sort | tr '\n' ' ')
got=$(ports)
if [ "$got" = "$want" ]; then pass "the ports for the sound listen on 127.0.0.1 only"
else fail "the ports for the sound listen on 127.0.0.1 only (found $got, want $want)"; fi

# ------------------------------------------------------------------ the sound
linked() { node a cli rpt lstats 1997 | grep -q '1998.*ESTABLISHED'; }
node a cli rpt cmd 1997 ilink 3 1998 > /dev/null
until_ok 30 linked; check "the nodes are linked" $?
sleep 6                                  # until the announcement of the link is over
decode() { # <name>: through the multiplexer, then PID 0x645 with the image's decoder
	"$W/mux" "$W/$1.mp2" "$W/$1.ts" > "$W/$1.log" || { echo '{}'; return; }
	timeout 60 "$W/qemu" "$O/target/usr/bin/ffmpeg" -v error -i "$W/$1.ts" -map 0:i:0x645 -f s16le -ac 2 -ar 48000 -y "$W/$1.pcm" >> "$W/$1.log" 2>&1
	python3 "$HERE/link_audio.py" tone "$W/$1.pcm" || echo '{}'
}
r=$(python3 "$HERE/link_audio.py" record $AP 12 "$W/tone.mp2" $((BP + 1)) 3 8)
is "sound comes all the time, also when nobody talks (41.7 frames a second)" "$r" "abs(j['frames'] - 500) <= 8 and j['sizes'] == [288]"
is "the measurement sees packets: the tone into node b, node a's sound to the bridge" "$r" \
	"j['ports'].get('$((BP + 1))', 0) == j['sent'] == 251 and j['ports'].get('$((AP + 2))', 0) > 200"
is "nothing is sent into the node that feeds the transmitter" "$r" "'$((AP + 1))' not in j['ports']"
expect "and it never counts as receiving" "$(node a json status)" '"receiving":false'
s=$(decode tone)
is "the tone from the linked node is on PID 0x645" "$s" "4.8 <= j['tone_s'] <= 5.1 and abs(j['hz'] - 1000) < 5 and abs(j['right_db']) < 0.5"
is "clean (more than 25 dB over noise and distortion)" "$s" "j['snr_db'] > 25"
is "silence before it" "$s" "j['quiet_s'] > 2"
echo "INFO  tone sent for 5 s from 3.00 s on; sound out: $s; longest pause between frames $(sed 's/.*"gap_ms": \([0-9]*\).*/\1/' <<< "$r") ms"

# ------------------------------------------------------------ crash, stop, off
old=$(bpid); kill -9 "$old"
back() { [ -n "$(bpid)" ] && [ "$(bpid)" != "$old" ]; }
until_ok 20 back; check "the bridge is started again after a crash" $?
node b stop > /dev/null
node a stop > /dev/null; check "the node stops" $?
sleep 1
if pgrep -f "$W/(qemu|a/run)" > /dev/null; then fail "and leaves nothing behind"; pgrep -af "$W/(qemu|a/run)" | head -4; else pass "and leaves nothing behind"; fi
sed -i '/^DVBT_AUDIO/d' "$A"
node a start; until_ok 90 up a; check "it starts without the setting" $?
if [ -z "$(bpid)" ] && ! node a cli module show like chan_usrp | grep -q 'chan_usrp.so' &&
	node a cli rpt show channels 1997 | grep -q 'Local/pseudo'; then pass "then there is no bridge and no sound channel"
else fail "then there is no bridge and no sound channel"; fi
node a stop > /dev/null
trap - EXIT
if grep -Elq 'Segmentation|stack smashing|buffer overflow|double free' "$W"/[ab]/run/log/*; then fail "no crash or memory-check message in the logs"
else pass "no crash or memory-check message in the logs"; fi

echo
echo "$NPASS passed, $NFAIL failed. Logs: $W/<a|b>/run/log"
rm -r "${W:?}/root" "${W:?}/qemu"
[ "$NFAIL" -eq 0 ]
