#!/usr/bin/env bash
# Tests the FM voice radio of the node (RADIO=fm, package/asl3-node/src/asl_fm.c) on the build machine:
#   1. its modem, with signals made here (tb_fm_modem.c), compiled for this machine
#   2. asl_fm on a simulated radio chip (iio_shim.c, fm_radio_sim.py): what it does to the chip, in which order and
#      when, and that the transmitter goes off whatever fails
#   3. the image's own node with it: received FM goes over a link to another node, and that node's sound is sent as FM
#   4. the image's own asl_fm (ARM) starts, and its modem gives the same results as on this machine
# No radio and no board are needed or touched, nothing is transmitted, and nothing is sent to AllStarLink.
# What only a board can show: the real driver, the signal on the air, sensitivity, and the load of the board's CPU.
#
# Usage: tools/asl3/test_fm.sh [output/<board>]        (default: output/plutoskyr2_dvbt_asl)
# Needs root, qemu-arm-static, gcc and python3 with numpy.

set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/asl3/lib_node.sh
. "$HERE/lib_node.sh"
SRC="$TOP/package/asl3-node/src"
A="$W/a/conf/node.conf"
mkdir -p "$W/a/conf" "$W/b/conf" "$W/sim" "$W/chip"
{
	gcc -O3 -ffast-math -Wall -Wextra -I "$SRC" "$HERE/tb_fm_modem.c" -lm -o "$W/tb" &&
	gcc -shared -fPIC -O1 -o "$W/shim.so" "$HERE/iio_shim.c" -ldl &&
	gcc -D_GNU_SOURCE -O3 -ffast-math -Wall -Wextra -I "$TOP/app/dvbt/src" -I "$SRC" "$SRC/asl_fm.c" -lpthread -lm -o "$W/fm" &&
	"$O/host/bin/arm-linux-gcc" -O3 -ffast-math -I "$SRC" "$HERE/tb_fm_modem.c" -static -lm -o "$W/tb_arm"
} 2> "$W/cc.log" || { echo "ERROR it does not compile, see $W/cc.log" >&2; exit 2; }

# The parts below share nothing, so they run at the same time.
"$W/tb" > "$W/modem.out" 2>&1 & P1=$!
"$W/qemu" "$W/tb_arm" quick > "$W/modem_arm.out" 2>&1 & P2=$!
python3 "$HERE/fm_radio_sim.py" "$W/fm" "$W/shim.so" "$W/tb" "$W/sim" > "$W/sim.out" 2>&1 & P3=$!

AP=15845; BP=15855
# The node's radio program: compiled for this machine (the emulator is too slow), with the simulated chip behind it.
cat > "$W/radio" <<EOS
#!/bin/sh
LD_PRELOAD="$W/shim.so" FM_SIM="$W/chip" exec "$W/fm" "\$@"
EOS
chmod +x "$W/radio"
node() {
	local n=$1 p=$AP; shift; [ "$n" = a ] || p=$BP
	ASL_FM="$W/radio" ASL_AUDIO_PORT=$p ASL_CONF="$W/$n/conf" ASL_RUN="$W/$n/run" "$W/root/usr/sbin/asl_node" "$@" 2>&1
}
cleanup() { for n in a b; do node $n stop > /dev/null; done; }
trap cleanup EXIT

# --------------------------------------------------------------- the settings
base='NODE=1985\nIAX_PORT=14605\nCALLSIGN=N0CALL\nIAX_BIND=127.0.0.1\nLOOKUP=file\n'
printf "$base" > "$A"
expect "without the setting the radio stays with DVB-T" "$(node a radio)" '^dvbt$'
try() { printf "${base}RADIO=fm\nFM_RX_MHZ=446.000\n$2" > "$A"; expect "$1" "$(node a check)" "$3"; }
try "an FM radio only listens unless told otherwise" "" 'receive 446.000 MHz, transmit off'
expect "asl_node says who has the radio" "$(node a radio)" '^fm$'
try "a frequency outside the bands is refused" "FM_RX_MHZ=462.5625\n" 'FM_RX_MHZ must be'
try "the edge of the band is refused" "FM_RX_MHZ=450.000\n" 'FM_RX_MHZ must be'
try "2 m is accepted" "FM_RX_MHZ=146.520\n" 'receive 146.520 MHz'
try "a repeater needs its transmit frequency" "FM_TX=yes\n" 'FM_TX_MHZ is needed'
try "a repeater needs two frequencies" "FM_TX=yes\nFM_TX_MHZ=446.000\n" 'needs 0.1 MHz or more'
try "simplex needs only one" "FM_TX=yes\nFM_MODE=simplex\n" 'transmit 446.000 MHz at -30 dB'
try "a tone that does not exist is refused" "FM_RX_TONE=100\n" 'FM_RX_TONE must be'
try "two tones are refused" 'FM_RX_TONE=100.0 67.0\n' 'FM_RX_TONE must be'
try "a wrong time limit is refused" "FM_TX_LIMIT=0\n" 'FM_TX_LIMIT must be'
try "a wrong correction is refused" "FM_PPM=-101\n" 'FM_PPM must be'
try "a wrong radio is refused" "RADIO=am\n" 'RADIO must be'
expect "wrong settings leave the radio to DVB-T" "$(node a radio)" '^dvbt$'

# ------------------------------------------------------------------ the chip
C="$W/chip"
fm_chip "$C"

# ----------------------------------------------------------------- the nodes
printf "${base}RADIO=fm\nFM_RX_MHZ=446.000\nFM_TX_MHZ=441.000\nFM_TX=yes\nFM_RX_TONE=100.0\nFM_TX_TONE=100.0\nDVBT_AUDIO=yes\nDVBT_RX_AUDIO=list\n" > "$A"
printf "NODE=1986\nIAX_PORT=14606\nCALLSIGN=N0CALL\nIAX_BIND=127.0.0.1\nLOOKUP=file\nDVBT_AUDIO=yes\n" > "$W/b/conf/node.conf"
printf '[nodes](+)\n1986 = radio@127.0.0.1:14606/1986,127.0.0.1\n' > "$W/a/conf/rpt.local.conf"
printf '[nodes](+)\n1985 = radio@127.0.0.1:14605/1985,127.0.0.1\n' > "$W/b/conf/rpt.local.conf"
up() { node "$1" cli "core waitfullybooted" | grep -q 'fully booted'; }
st() { node a json status | python3 -c 'import json,sys; j=json.load(sys.stdin); sys.exit(0 if eval(sys.argv[1]) else 1)' "$1" 2> /dev/null; }
node a start; node b start
until_ok 90 up a; check "the node starts with the FM radio" $?
until_ok 90 up b; check "a second node starts" $?
until_ok 10 st "j['radio']=='fm' and j['fm']['state']=='listening' and j['fm']['transmit'] and j['fm']['rx_mhz']=='446.000'"; check "the status shows it" $?
if pgrep -f "$W/qemu.*asl_dvbt_(bridge .*-o $AP|rx .*-o $((AP + 1)))\$" > /dev/null; then fail "the DVB-T programs do not run next to it"; else pass "the DVB-T programs do not run next to it"; fi
[ "$(stat -c '%u %a' "$W/a/run/etc/fm.conf")" = "0 640" ]; check "only root can change what it transmits on" $?
node a cli rpt cmd 1985 ilink 3 1986 > /dev/null
linked() { node a cli rpt lstats 1985 | grep -q '1986.*ESTABLISHED'; }
until_ok 30 linked; check "the nodes are linked" $?
idle() { st "not j['sending']"; }
sleep 6; until_ok 40 idle; check "the node is quiet" $?

# FM signal -> radio -> node a -> link -> node b -> its radio channel. The recording is played from its start when asl_fm is started again.
"$W/tb" make "$W/on.iq" 5 1000 100
python3 - $((BP + 2)) 14 "$W/heard.pcm" "$W/on.iq" "$C" "$(pgrep -f "^$W/fm " | head -1)" > "$W/heard.json" <<'P' &
import json, os, signal, socket, sys, time
# listens in place of node b's radio (its bridge has the port: SO_REUSEPORT is not set there, so read the loopback interface)
port, secs, out = int(sys.argv[1]), float(sys.argv[2]), open(sys.argv[3], 'wb')
s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(0x0800)); s.bind(('lo', 0)); s.settimeout(0.2)
os.symlink(sys.argv[4], sys.argv[5] + '/rx.iq')
os.kill(int(sys.argv[6]), signal.SIGTERM)
end, n = time.monotonic() + secs, 0
while time.monotonic() < end:
    try: b, a = s.recvfrom(4000)
    except socket.timeout: continue
    if a[2] == 4 or b[23] != 17 or int.from_bytes(b[36:38], 'big') != port: continue
    p = b[42:]
    if len(p) == 352 and p[:4] == b'USRP' and p[15]: out.write(p[32:]); n += 1
print(json.dumps({'frames': n}))
P
HEAR=$!
seen() { st "j['fm']['state'] in ('receiving','both') and j['receiving'] and j['fm']['quieting_db']>20"; }
until_ok 13 seen; check "a received signal keys the node" $?
wait $HEAR
r=$(python3 - "$W/heard.pcm" <<'P'
import numpy as np, sys, json
x = np.fromfile(sys.argv[1], '<i2').astype(float); w = 1600; best = 0; good = 0
for i in range(0, len(x) - w, w):
    y = x[i:i + w]; f = np.exp(-2j * np.pi * 1000 * np.arange(w) / 8000); c = (y * f).mean(); a = 2 * abs(c); r = (y - 2 * (c / f).real).std()
    if a > 3000 and 20 * np.log10(a / 1.414 / (r + 1)) > 20: good += 1; best = max(best, a)
print(json.dumps({'tone_s': good * 0.2, 'level': round(best)}))
P
)
if python3 -c 'import json,sys; j=json.loads(sys.argv[1]); sys.exit(not (j["tone_s"] >= 4 and 13000 < j["level"] < 18500))' "$r"; then pass "a linked node hears what is received, clean and at the right level"
else fail "a linked node hears what is received, clean and at the right level: $r"; fi
rm -f "$C/rx.iq" "$W/on.iq"; pkill -TERM -f "^$W/fm "; sleep 7; until_ok 40 idle

# node b's radio -> link -> node a -> FM transmitter
rm -f "$C/tx.iq"; : > "$C/events"
python3 - $((BP + 1)) <<'P'
import math, socket, struct, time
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); t = time.monotonic()
for k in range(250):
    s.sendto(b'USRP' + struct.pack('>7I', k + 1, 0, 1, 0, 0, 0, 0) + b''.join(struct.pack('<h', int(12000 * math.sin(2 * math.pi * (k * 160 + i) / 8))) for i in range(160)), ('127.0.0.1', int(__import__('sys').argv[1])))
    time.sleep(max(0, t + (k + 1) * 0.02 - time.monotonic()))
P
until_ok 20 idle; sleep 2
r=$("$W/tb" look "$C/tx.iq" 2> /dev/null || echo '{}')
if python3 -c 'import json,sys; j=json.loads(sys.argv[1]); sys.exit(not (j["seconds"] > 4.5 and 1900 < j["tone_1000"] < 2700 and 550 < j["tone_100"] < 650 and j["peak_hz"] < 5000))' "$r"; then pass "what a linked node says is transmitted, with the CTCSS tone"
else fail "what a linked node says is transmitted, with the CTCSS tone: $r"; fi
expect "on its frequency and at its level" "$(cat "$C/events")" 'out_voltage0_hardwaregain -30.00'
expect "the transmitter is off again" "$(tail -8 "$C/events")" 'TX_LO_powerdown 1'
rm -f "$C/tx.iq"
echo "INFO  sent: $r"

# the parrot, on one frequency: what is received is played back once
printf 'FM_MODE=simplex\nFM_TX_MHZ=\nFM_RX_TONE=none\n' | node a json set > /dev/null; check "the settings change to simplex" $?
node a stop > /dev/null; node a start
until_ok 90 up a; until_ok 20 st "j['ready'] and j['fm']['state']=='listening'"; check "the node is back" $?
sleep 6; until_ok 40 idle
node a cli "logger add channel said.log verbose(4)" > /dev/null
node a json test parrot > /dev/null; check "the parrot is told to listen" $?
rm -f "$C/tx.iq"
"$W/tb" make "$W/on.iq" 3 1000 100; ln -s "$W/on.iq" "$C/rx.iq"; pkill -TERM -f "^$W/fm "
played() { grep -q "Playing '/tmp/parrot_1985" "$W/a/run/log/said.log"; }
until_ok 25 played; check "it plays the next transmission back" $?
sleep 5; until_ok 20 idle; rm -f "$C/rx.iq" "$W/on.iq"
r=$("$W/tb" look "$C/tx.iq" 2> /dev/null || echo '{}')
if python3 -c 'import json,sys; j=json.loads(sys.argv[1]); sys.exit(not (j["seconds"] > 2.5 and j["tone_1000"] > 700))' "$r"; then pass "and that is on the air"; else fail "and that is on the air: $r"; fi
rm -f "$C/tx.iq"

# ---------------------------------------------------------------- the end
old=$(pgrep -f "^$W/fm " | head -1)
kill -9 "$old"
back() { local n; n=$(pgrep -f "^$W/fm " | head -1); [ -n "$n" ] && [ "$n" != "$old" ] && st "j['fm']['state']=='listening'"; }
until_ok 20 back; check "the radio program is started again after a crash" $?
node b stop > /dev/null
node a stop > /dev/null; check "the node stops" $?
sleep 1
if pgrep -f "^$W/fm |$W/(qemu|a/run)" | grep -vx "$P2" > /dev/null; then fail "and leaves nothing behind"; pgrep -af "$W/(fm|qemu|a/run)" | head -4; else pass "and leaves nothing behind"; fi
if [ "$(cat "$C/phy/out_altvoltage1_TX_LO_powerdown")" = 1 ] && [ "$(cat "$C/phy/out_voltage0_hardwaregain")" = -89.00 ]; then pass "the transmitter is off then"; else fail "the transmitter is off then"; fi
trap - EXIT

# ------------------------------------------------------------ the other parts
part() { # <name> <file> <process>
	wait "$3"; local rc=$?
	grep -E '^(PASS|FAIL|INFO)' "$2" | sed "s/^\(....\)  /\1  $1: /"
	NPASS=$((NPASS + $(grep -c '^PASS' "$2"))); NFAIL=$((NFAIL + $(grep -c '^FAIL' "$2")))
	if [ $rc != 0 ] && ! grep -q '^FAIL' "$2"; then fail "$1 ran to its end"; tail -5 "$2"; fi
}
part "radio" "$W/sim.out" $P3
part "modem" "$W/modem.out" $P1
part "modem on ARM" "$W/modem_arm.out" $P2
expect "the image's own asl_fm runs" "$("$W/qemu" "$W/root/usr/sbin/asl_fm" -c /nonexistent 2>&1)" 'nonexistent: No such file'

echo
echo "$NPASS passed, $NFAIL failed. Logs: $W"
rm -r "${W:?}/root" "${W:?}/qemu" "${W:?}/sim" "${W:?}/tb_arm"
[ "$NFAIL" -eq 0 ]
