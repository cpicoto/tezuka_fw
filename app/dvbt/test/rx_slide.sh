#!/bin/bash
# The receive LO beside the channel (src/dvbt_slide.h): the receive daemon with files in place of the FPGA registers and of the
# radio. The LO, the RF filter and the FPGA's step must belong together, and nobody sees the slide in the frequency.
# Needs root (unshare), python3 and curl. Use: make dvbt_rx_daemon && sudo test/rx_slide.sh
[ -n "$SLIDE_NS" ] || exec env SLIDE_NS=1 unshare -mn bash "$0" "$@"
cd "$(dirname "$0")/.." || exit 1
mount --make-rprivate / && mount -t tmpfs none /boot && mount -t tmpfs none /tmp || exit 1
python3 - <<'P' || exit 1
import fcntl, socket, struct
fcntl.ioctl(socket.socket(), 0x8914, struct.pack("16sh14x", b"lo", 1))
P
T=$(mktemp -d); P=18089; U=localhost:$P; fail=0; RX=; Y="$T/sys"
trap 'kill $RX 2>/dev/null; wait 2>/dev/null; rm -rf "$T"' EXIT
ok() { if [ "$1" = 0 ]; then echo "PASS $2"; else echo "FAIL $2"; fail=1; fi; }
mkdir -p /boot/dvbt "$Y"; echo '{"pairing":false}' > /boot/dvbt/auth.json
${CC:-gcc} -shared -fPIC -O1 -o "$T/shim.so" test/devmem_shim.c -ldl || exit 1
export DEVMEM_FILE="$T/mem" IIO_SYSFS="$Y" DVBT_CLAIM_FILE="$T/claim.json" DVBT_DEVNAME_OWN_FILE="$T/devname" NO_SLAVE=43C50000
word() { od -An -tx4 -j $(($1)) -N 4 "$T/mem" | tr -d ' '; }
poke() { python3 - "$T/mem" "$@" <<'P'
import struct, sys
with open(sys.argv[1], "r+b") as f:
    for a in sys.argv[2:]:
        o, v = (int(x, 16) for x in a.split("=")); f.seek(o); f.write(struct.pack("<I", v))
P
}
radio() { echo 6857143 > "$Y/in_voltage_sampling_frequency"; echo 6857143 > "$Y/out_voltage_sampling_frequency"; echo 6500000 > "$Y/in_voltage_rf_bandwidth"
    echo 1265000000 > "$Y/out_altvoltage0_RX_LO_frequency"; echo 1 > "$Y/out_altvoltage1_TX_LO_powerdown"; echo slow_attack > "$Y/in_voltage0_gain_control_mode"; }
start() {
    { while head -c 4096 /dev/zero; do sleep 0.05; done; } 2>/dev/null | LD_PRELOAD="$T/shim.so" ./dvbt_rx_daemon -i - -o /dev/null -f 0x43C30000 -g 0 -r 1/2 -w $P -W web > "$T/rx.log" 2>&1 & RX=$!
    for _ in $(seq 50); do curl -s -m 1 $U/api/status > /dev/null && return; sleep 0.1; done
    echo "FAIL the daemon did not start"; tail -n 8 "$T/rx.log"; exit 1
}
stop() { kill $RX; wait $RX 2>/dev/null; }
api() { curl -s -m 5 -o "$T/o" -w '%{http_code}' -d "$2" "$U$1"; }
st() { curl -s -m 5 $U/api/status | python3 -c 'import json,sys; j=json.load(sys.stdin); print(j["freq_hz"], j["bw_mhz"], j["cfo_hz"])'; }
# NAME FREQ BW STEP FILTER: tuned to FREQ, the LO, the filter and the FPGA as they should be. The core is off for 2 ms at each
# restart, so this looks again for a second.
is() { local i m r=1; for i in 1 2 3 4 5 6 7 8 9 10; do m=$(is_now "$@") && { r=0; break; }; sleep 0.1; done; [ -z "$m" ] || echo "$m"; ok $r "$1"; }
is_now() {
    local fs=$(cat "$Y/in_voltage_sampling_frequency") lo=$(cat "$Y/out_altvoltage0_RX_LO_frequency") f=$(cat "$Y/in_voltage_rf_bandwidth") s=$((0x$(word 0x43C3007C))) c=$((0x$(word 0x43C30000))) r="$(st)"
    [ $s -gt 511 ] && s=$((s - 1024))
    python3 - "$fs" "$lo" "$f" "$s" "$c" "$2" "$4" "$5" "$3" $r <<'P'
import sys
fs, lo, f, s, c, want, step, filt = (int(x) for x in sys.argv[1:9])
ok = s == step and f == filt and abs(lo - want - s * fs / 1024) < 2 and c & 1 and int(sys.argv[10]) == want and float(sys.argv[11]) == float(sys.argv[9]) and abs(float(sys.argv[12])) < 1
if not ok: print("  rate %d, LO %d, filter %d, step %d, CTRL %08X, status %s" % (fs, lo, f, s, c, sys.argv[10:]))
sys.exit(0 if ok else 1)
P
}
tune() { local c; c=$(api /api/config "{\"freq_mhz\":$1,\"bw_mhz\":$2}"); [ "$c" = 200 ] || { ok 1 "tune $1 $2: HTTP $c"; head -c 300 "$T/o"; echo; }; }
all() {   # NAME SIGN
    local x
    for x in 0.0625:19:411000 0.125:19:511000 0.25:26:661000 0.333:35:861000 0.5:52:1261000 0.667:70:1661000 1:105:2611000 1.7:220:4261000 2:209:5061000; do
        IFS=: read -r b s f <<< "$x"
        tune 1262.5 $b
        [ $b = 1.7 ] && s=$(python3 -c "print(round(0.7*1.7e6*1024/int(open('$Y/in_voltage_sampling_frequency').read())))")
        is "$1, $b MHz" 1262500000 $b $(($2 * s)) $f
    done
    for x in 3:3500000 6:6500000 $3; do tune 1262.5 ${x%:*}; is "$1, ${x%:*} MHz: the LO on the channel" 1262500000 ${x%:*} 0 ${x#*:}; done
}
truncate -s 2G "$T/mem"
echo "== an older bitstream: as before"
poke 43C30004=44564254 43C30020=00070AFF 43C40004=44565458 43C40024=000601FF; radio; start
tune 1262.5 0.0625; is "62.5 kHz, no slide" 1262500000 0.0625 0 401000
tune 1262.5 2; is "2 MHz, no slide" 1262500000 2 0 2500000
stop; rm -f /boot/dvbt/rx_*
echo "== with the slide"
poke 43C30020=00070EFF 43C30000=0; radio; start
all "DVB-T" 1 8:8500000
[ "$(api /api/standard '{"standard":"dvbt2","bw_mhz":0.0625}')" = 200 ]; is "to DVB-T2 without a frequency" 1262500000 0.0625 19 411000
all "DVB-T2" 1
[ "$(api /api/standard '{"standard":"dvbt","bw_mhz":0.125}')" = 200 ]; is "another width without a frequency" 1262500000 0.125 19 511000
[ "$(api /api/config '{"freq_mhz":437.75,"bw_mhz":0.125}')" = 200 ]; is "another frequency" 437750000 0.125 19 511000
echo down > /boot/dvbt/rx_slide; all "below" -1 8:8500000
tune 70 0.0625; is "too low for that side: above" 70000000 0.0625 19 411000
rm /boot/dvbt/rx_slide; tune 5999.9 0.0625; is "too high for above: below" 5999900000 0.0625 -19 411000
echo off > /boot/dvbt/rx_slide; tune 1262.5 0.0625; is "switched off" 1262500000 0.0625 0 401000; rm /boot/dvbt/rx_slide
echo 0 > "$Y/out_altvoltage1_TX_LO_powerdown"; tune 1262.5 0.5; is "while the board transmits" 1262500000 0.5 52 1261000
c=$(api /api/config '{"freq_mhz":1270,"bw_mhz":8}'); [ "$c" = 409 ]; ok $? "8 MHz is refused meanwhile (HTTP $c)"; is "and nothing has changed" 1262500000 0.5 52 1261000
echo 1 > "$Y/out_altvoltage1_TX_LO_powerdown"
echo "== end and start"
sleep 6; stop
[ "$(cat "$Y/out_altvoltage0_RX_LO_frequency") $((0x$(word 0x43C3007C)))" = "1262500000 0" ]; ok $? "the end puts the LO back on the channel"
start; is "the saved channel, with the slide" 1262500000 0.5 52 1261000
{ kill -9 $RX; wait $RX; } 2>/dev/null; rm -f /boot/dvbt/rx_tune* /boot/dvbt/rx_last* /boot/dvbt/rx_std*; start; stop
[ "$(cat "$Y/out_altvoltage0_RX_LO_frequency")" = 1262500000 ]; ok $? "after a crash, without a saved channel: the slide is taken off once"
[ $fail = 0 ] && echo "ALL SLIDE CHECKS PASSED"; exit $fail
