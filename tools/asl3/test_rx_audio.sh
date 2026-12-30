#!/usr/bin/env bash
# Tests the way from received DVB-T to AllStarLink (DVBT_RX_AUDIO=list or api) on
# the build machine, and above all that nobody else's sound gets through: the
# image's node and its asl_dvbt_rx run under user-mode emulation, a second node is
# linked to it. Transport streams of different stations are played in as
# dvbt_rx_daemon does (its own code, dvbt_asl_rx.h, compiled for this machine).
# Every packet that goes into the node is counted on the loopback interface, and
# the second node's radio is listened to. No board is needed or touched, and
# nothing is sent to AllStarLink (see test_node_package.sh).
#
# Usage: tools/asl3/test_rx_audio.sh [output/<board>]
#        (default: output/plutoskyr2_dvbt_asl)
#        PART=list and PART=api do one half each; run_all.sh runs them side by side.
# Needs root, qemu-arm-static, gcc and python3.

set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/asl3/lib_node.sh
. "$HERE/lib_node.sh"

# Ports as on the board, 15645 to 15648, further up. a has the receiver, b is linked.
PART="${PART:-both}"
AP=15785; BP=15795; IA=14595; IB=14596
[ "$PART" != api ] || { AP=15805; BP=15815; IA=14597; IB=14598; }
node() {
	local n=$1 p=$AP; shift; [ "$n" = a ] || p=$BP
	ASL_AUDIO_PORT=$p ASL_CONF="$W/$n/conf" ASL_RUN="$W/$n/run" "$W/root/usr/sbin/asl_node" "$@" 2>&1
}
cleanup() { for n in a b; do node $n stop > /dev/null; done; }
trap cleanup EXIT
mkdir -p "$W/a/conf" "$W/b/conf"
A="$W/a/conf/node.conf"
is() { if python3 -c 'import json,sys; j=json.loads(sys.argv[1]); sys.exit(0 if eval(sys.argv[2]) else 1)' "$2" "$3" 2> /dev/null; then pass "$1"; else fail "$1"; echo "      | $2" | cut -c1-400; fi; }

gcc -O2 -Wall -Wextra "$TOP/app/dvbt/test/tb_asl_rx.c" -o "$W/tap" 2> "$W/cc.log" ||
	{ echo "ERROR the receiver's side does not compile, see $W/cc.log" >&2; exit 2; }
if out=$("$W/tap"); then pass "the receiver never sends a name from before the signal changed"
else fail "the receiver never sends a name from before the signal changed"; grep FAIL <<< "$out" | head -5; fi

# Stations: 1 kHz for the allowed one, 400 Hz for the other, so that it shows who is heard.
ts() { # <file> <service name> <codec> <sound for rx_audio.py make>
	local f=$1 name=$2 codec=$3; shift 3
	python3 "$HERE/rx_audio.py" make "$W/$f.pcm" "$@"
	timeout 100 "$W/qemu" "$O/target/usr/bin/ffmpeg" -v error -y -f s16le -ar 48000 -ac 1 -i "$W/$f.pcm" -ac 2 -c:a "$codec" -b:a 128k \
		-metadata service_name="$name" -metadata service_provider=TEST -f mpegts "$W/$f.ts" >> "$W/ff.log" 2>&1
}
ts good "AD7NP LibreSDR-3A7F" mp2 1000 6 &
ts aac  "ad7np_sdr" aac 1000 6 &
ts bad  "K7XYZ" mp2 400 6 &
ts near "AD7NPX" mp2 400 4 &
ts none "Channel One" mp2 400 4 &
ts pause "AD7NP" mp2 1000 9 3 6 &
ts dtmf "AD7NP" mp2 dtmf '*31996' &     # connects node 1996, where a node takes commands from its radio
wait
for f in good aac bad near none pause dtmf; do [ -s "$W/$f.ts" ] || { echo "ERROR no $f.ts, see $W/ff.log" >&2; exit 2; }; done
cat "$W/good.ts" "$W/bad.ts" > "$W/switch.ts"

base='CALLSIGN=N0CALL\nIAX_BIND=127.0.0.1\nLOOKUP=file\n'
printf "NODE=1995\nIAX_PORT=$IA\n$base" > "$A"
expect "without the setting nothing goes to AllStar" "$(node a check)" 'DVB-T to AllStar off$'
printf "NODE=1995\nIAX_PORT=$IA\n${base}DVBT_RX_AUDIO=all\n" > "$A"
expect "there is no setting that lets everybody pass" "$(node a check)" 'must be off, list or api'
printf "NODE=1995\nIAX_PORT=$IA\n${base}DVBT_RX_AUDIO=list\nDVBT_RX_ALLOW=W1AW;AD7NP\n" > "$A"
expect "a list with other characters is refused" "$(node a check)" 'must be callsigns'
printf "NODE=1995\nIAX_PORT=$IA\n${base}DVBT_RX_AUDIO=list\nDVBT_RX_ALLOW=w1aw,ad7np\n" > "$A"
[ "$PART" != api ] || printf "NODE=1995\nIAX_PORT=$IA\n${base}DVBT_AUDIO=yes\nDVBT_RX_AUDIO=api\nDVBT_RX_ALLOW=AD7NP\n" > "$A"
printf "NODE=1996\nIAX_PORT=$IB\n${base}DVBT_AUDIO=yes\n" > "$W/b/conf/node.conf"
printf "[nodes](+)\n1996 = radio@127.0.0.1:$IB/1996,127.0.0.1\n" > "$W/a/conf/rpt.local.conf"
printf "[nodes](+)\n1995 = radio@127.0.0.1:$IA/1995,127.0.0.1\n" > "$W/b/conf/rpt.local.conf"

up() { node "$1" cli "core waitfullybooted" | grep -q 'fully booted'; }
rxpid() { pgrep -f "asl_dvbt_rx .*-o $((AP + 1))\$" | head -1; }
linked() { node a cli rpt lstats 1995 | grep -q '1996.*ESTABLISHED'; }
state() { node a json status | python3 -c 'import json,sys; r=json.load(sys.stdin)["rx_audio"]; print(r["mode"], r["state"], r["callsign"] or "-", r["lease_s"])'; }
node a start; node b start
until_ok 90 up a; check "the node starts with the received sound as its radio" $?
until_ok 90 up b; check "a second node starts" $?
[ -n "$(rxpid)" ]; check "the program with the gate runs" $?
uid=$(awk -F: '$1 == "asterisk" {print $3}' "$W/root/etc/passwd")
[ -n "$uid" ] && [ "$(awk '/^Uid:/ {print $2 $3 $4}' "/proc/$(rxpid)/status")" = "$uid$uid$uid" ]; check "it does not run as root" $?
got=$(ls -l "/proc/$(rxpid)/fd" | sed -n 's/.*socket:\[\([0-9]*\)\]/\1/p' | while read -r i; do
	awk -v i="$i" '$10 == i {print $2}' /proc/net/udp /proc/net/udp6; done | grep -v '^0100007F:')
[ -z "$got" ]; check "it listens on 127.0.0.1 only $got" $?
expect "no signal, and the status says so" "$(state)" '^(list|api) no_signal - 0$'
node a cli rpt cmd 1995 ilink 3 1996 > /dev/null
until_ok 30 linked; check "the nodes are linked" $?
sleep 6                                  # until the announcement of the link is over

# hear <seconds> <file> [<command at> <command>]: plays a stream, and prints what went into the node
# (packets, and which tones) and what the second node's radio got.
hear() { python3 "$HERE/rx_audio.py" $((AP + 1)) $((BP + 2)) "$1" "${3:-0}" "${4:-true}" "$W/tap" "$W/$2.ts" $((AP + 3)); }
export -f node; export W AP BP
closed() { is "$1: not one packet goes into the node" "$2" "j['in'] == 0 and j['played'] and not {'400', '1000'} & set(j['heard'])"; }

if [ "$PART" != api ]; then
# ------------------------------------------------------------------- the list
r=$(hear 9 good)
is "an allowed station is heard on the linked node" "$r" "j['in'] > 200 and 4.0 <= j['heard'].get('1000', 0) <= 6.2"
is "only its own sound" "$r" "set(j['tones']) == {'1000'} and '400' not in j['heard']"
is "and the node is released when it stops" "$r" "j['last_in'] < 8.5"
r=$(hear 9 aac)
is "with AAC sound, and _SDR after the callsign in small letters" "$r" "4.0 <= j['heard'].get('1000', 0) <= 6.2"
closed "a station that is not on the list" "$(hear 6 bad 3 'node a json status > $W/seen')"
is "the status names it" "$(cat "$W/seen")" "j['rx_audio']['state'] == 'not_allowed' and j['rx_audio']['callsign'] == 'K7XYZ'"
closed "a callsign that only begins like an allowed one" "$(hear 5 near)"
closed "a signal that names no callsign" "$(hear 5 none 3 'node a json status > $W/seen')"
is "the status says that" "$(cat "$W/seen")" "j['rx_audio']['state'] == 'no_callsign' and j['rx_audio']['station'] == 'Channel One'"
r=$(hear 14 switch)
is "another station takes over: the first is heard, the second never" "$r" "j['heard'].get('1000', 0) > 4 and set(j['tones']) == {'1000'} and '400' not in j['heard'] and j['last_in'] < 8"
r=$(hear 8 good 3 'printf "DVBT_RX_ALLOW=W1AW\n" | node a json set')
is "taken off the list while talking: silent within a second" "$r" "2 < j['last_in'] < 4.5 and j['in'] > 50"
linked; check "and the links stay up" $?
closed "and it stays so" "$(hear 7 good)"
printf 'DVBT_RX_ALLOW=\n' | node a json set > /dev/null
closed "an empty list" "$(hear 7 good)"
expect "a lease is refused while the list decides" "$(node a json allow AD7NP 30)" 'do not leave this to a program'
printf 'DVBT_RX_ALLOW=AD7NP\n' | node a json set > /dev/null
old=$(rxpid); r=$(hear 8 good 2 "kill -9 $old")
is "the program is killed: nothing more goes in until it runs again" "$r" "j['in'] > 10"
back() { [ -n "$(rxpid)" ] && [ "$(rxpid)" != "$old" ]; }
until_ok 20 back; check "and it is started again" $?
fi

if [ "$PART" != list ]; then

# -------------------------------------------------------------- a program decides
if [ "$PART" = both ]; then
	printf 'DVBT_RX_AUDIO=api\nDVBT_RX_ALLOW=AD7NP\n' | node a json set > /dev/null
	node a restart; until_ok 90 up a; node a cli rpt cmd 1995 ilink 3 1996 > /dev/null
	until_ok 30 linked; check "the node runs with a program in charge" $?
	sleep 6
fi
closed "nobody allowed it, though it is on the list" "$(hear 7 good)"
r=$(hear 9 good 2 'node a json allow ad7np 3 > $W/lease; node a json status > $W/seen')
is "a lease lets it pass" "$(cat "$W/lease")" "j['ok'] and j['new'] and j['callsign'] == 'AD7NP'"
is "from then until it runs out" "$r" "2 <= j['first_in'] and j['last_in'] - j['first_in'] < 3.6 and j['heard'].get('1000', 0) > 1.5"
is "with DVBT_AUDIO=yes too, viewers do not get the station's own sound a second time" "$r" "j['back'].get('1000', 0) < 10"
is "the status shows the time left" "$(cat "$W/seen")" "j['rx_audio']['mode'] == 'api' and 0 <= j['rx_audio']['lease_s'] <= 3"
node a json allow K7XYZ 60 > /dev/null
closed "a lease for somebody else" "$(hear 7 good)"
r=$(hear 14 switch 1 'node a json allow AD7NP 60 > /dev/null')
is "the lease does not pass on to the next station" "$r" "j['heard'].get('1000', 0) > 3 and set(j['tones']) == {'1000'} and j['last_in'] < 8"
expect "a renewal is not a new permission" "$(node a json allow AD7NP 60)" '"new":false'
r=$(hear 8 good 3 'node a json allow AD7NP 0 > /dev/null')
is "ended by the program while talking: silent within a second" "$r" "2 < j['last_in'] < 4.5"
expect "wrong times are refused" "$(node a json allow AD7NP 301; node a json allow AD7NP -1; node a json allow 'AD7NP K7XYZ' 5)" 'false.*'
[ "$(node a json allow AD7NP 301; node a json allow 'AD7NP K7XYZ' 5)" = "$(printf '%s\n%s' '{"ok":false,"error":"The time must be 0 to 300 seconds."}' '{"ok":false,"error":"Specify the callsign."}')" ]; check "a wrong callsign too" $?

# ------------------------------------------------------------- tones, quiet, off
node a json allow AD7NP 200 > /dev/null
r=$(hear 12 pause)
is "a pause releases the node" "$r" "1.5 <= j['pause'] <= 2.5"
node a cli rpt cmd 1995 ilink 11 1996 > /dev/null; sleep 4
r=$(hear 9 dtmf)
is "telephone tones go in" "$r" "j['in'] > 60"
if linked; then fail "but do not command the node"; else pass "but do not command the node"; fi
node a stop > /dev/null; check "the node stops" $?
sleep 1
if pgrep -f "$W/(qemu|a/run)" | xargs -r ps -o args= -p | grep -q "$W/a/\|-o $((AP + 1))"; then fail "and leaves nothing behind"; else pass "and leaves nothing behind"; fi
printf 'DVBT_AUDIO=no\nDVBT_RX_AUDIO=off\n' | node a json set > /dev/null
node a start; until_ok 90 up a; check "it starts with the setting off" $?
if [ -z "$(rxpid)" ] && ! node a cli module show like chan_usrp | grep -q 'chan_usrp.so'; then pass "then there is no program and no sound channel"
else fail "then there is no program and no sound channel"; fi
expect "the status says off" "$(state)" '^off off - 0$'
fi
cleanup
trap - EXIT
if grep -Elq 'Segmentation|stack smashing|buffer overflow|double free' "$W"/[ab]/run/log/*; then fail "no crash or memory-check message in the logs"
else pass "no crash or memory-check message in the logs"; fi

echo
echo "$NPASS passed, $NFAIL failed. Logs: $W/<a|b>/run/log"
rm -r "${W:?}/root" "${W:?}/qemu"
[ "$NFAIL" -eq 0 ]
