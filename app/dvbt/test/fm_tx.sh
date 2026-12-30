#!/bin/bash
# FM and AM ATV in the transmit daemon (src/dvbt_fm.h): the standard, its settings, when it keys and what it reports. As
# test/tx_keying.sh: a file in place of the FPGA registers, a script in place of the radio's sample input.
# Needs root (unshare), python3, curl and ffmpeg with libx264. Use: make all && sudo test/fm_tx.sh
[ -n "$FM_TX_NS" ] || exec env FM_TX_NS=1 unshare -mn bash "$0" "$@"
cd "$(dirname "$0")/.." || exit 1
mount --make-rprivate / && mount -t tmpfs none /boot && mount -t tmpfs none /run && mount -t tmpfs none /tmp || exit 1
python3 - <<'P' || exit 1
import fcntl, socket, struct
fcntl.ioctl(socket.socket(), 0x8914, struct.pack("16sh14x", b"lo", 1))
P
T=$(mktemp -d); P=18089; U=localhost:$P; fail=0; FEED=; TX=; REGS=
trap 'kill $TX $REGS $FEED 2>/dev/null; wait 2>/dev/null; rm -rf "$T"' EXIT
mkdir -p /boot/dvbt "$T/bin" || exit 1
echo '{"pairing":false}' > /boot/dvbt/auth.json
FF=$(command -v ffmpeg); [ -x /usr/bin/ffmpeg_remux ] || ln -s "$FF" /boot/dvbt/ffmpeg_remux
${CC:-gcc} -shared -fPIC -O1 -o "$T/shim.so" test/devmem_shim.c -ldl || exit 1
cat > "$T/bin/iio_writedev" <<'P'
#!/usr/bin/env python3
# takes line records at the speed of the picture (NTSC 240, PAL 288 lines of 1452 bytes per field) and counts bad ones
import os, struct, time
t0 = time.monotonic(); n = 0; bad = 0; buf = b""
while True:
    b = os.read(0, 65536)
    if not b: break
    n += len(b); buf += b
    while len(buf) >= 1452:
        if struct.unpack_from("<I", buf)[0] >> 16 != 0xFA7E: bad += 1
        buf = buf[1452:]
    open(os.environ["FM_COUNT"], "w").write("%d %d" % (n // 1452, bad))
    d = t0 + n / 20.888e6 - time.monotonic()
    if d > 0: time.sleep(d)
P
chmod +x "$T/bin/iio_writedev"
cat > "$T/regs.py" <<'P'
import mmap, struct, sys, time
f = open(sys.argv[1], "r+b"); cap = int(sys.argv[2], 16); ver = int(sys.argv[3], 16)
m = mmap.mmap(f.fileno(), 0x1000, offset=0x43C40000); q = mmap.mmap(f.fileno(), 0x1000, offset=0x43C60000); k = 0
rd = lambda a: struct.unpack("<I", q[a:a+4])[0]
def wr(d, a, v): d[a:a+4] = struct.pack("<I", v)
wr(m, 0x24, cap); wr(q, STATUS, 0)
if cap & 0x200: wr(q, MAGIC, 0x464D5458); wr(q, VERSION, ver)
wr(m, 4, 0x44565458)
while True:                                     # running follows the enable bit, and the line counter runs
    on = rd(CTRL) & 1; k = k + 157 if on else 0
    wr(q, STATUS, on); wr(q, LINES, k); time.sleep(0.01)
P
reg() { grep -oE "FMTX_REG_$1 = 0x[0-9A-Fa-f]+" src/dvbt_fmtx.h | sed "s/.*= //"; }
sed -i "s/STATUS/$(reg STATUS)/g; s/MAGIC/$(reg MAGIC)/g; s/CTRL/$(reg CTRL)/g; s/LINES/$(reg LINES)/g; s/VERSION/$(reg VERSION)/g" "$T/regs.py"
export PATH="$T/bin:$PATH" DEVMEM_FILE="$T/mem" DVBT_CLAIM_FILE="$T/claim.json" DVBT_DEVNAME_OWN_FILE="$T/devname" FM_COUNT="$T/count"
ok() { if [ "$1" = 0 ]; then echo "PASS $2"; else echo "FAIL $2"; fail=1; fi; }
st() { curl -s -m 5 $U/api/tx/status | python3 -c 'import json,sys; j=json.load(sys.stdin); sys.exit(0 if eval(sys.argv[1]) else 1)' "$1" 2> /dev/null; }
until_st() { for _ in $(seq $(($2 * 10))); do st "$1" && return 0; sleep 0.1; done; return 1; }
never_st() { for _ in $(seq $(($2 * 10))); do st "$1" && return 1; sleep 0.1; done; return 0; }
post() { curl -s -m 5 -o /dev/null -d "$2" $U$1; }
t() {   # NAME HTTP-CODE PYTHON-EXPRESSION-ON-j PATH [BODY]
    local c; if [ -n "$5" ]; then c=$(curl -s -m 5 -o "$T/o" -w '%{http_code}' -d "$5" "$U$4"); else c=$(curl -s -m 5 -o "$T/o" -w '%{http_code}' "$U$4"); fi
    [ "$c" = "$2" ] && python3 -c 'import json,sys; j=json.load(open(sys.argv[1])); sys.exit(0 if eval(sys.argv[2]) else 1)' "$T/o" "$3"
    local r=$?; ok $r "$1"; [ $r = 0 ] || { echo "  HTTP $c"; head -c 700 "$T/o"; echo; }
}
word() { od -An -tx4 -j $(($1)) -N 4 "$T/mem" | tr -d ' '; }
daemon() {   # CAP [VERSION of the FM core]
    rm -f "$T/mem"; truncate -s 2G "$T/mem"; python3 "$T/regs.py" "$T/mem" $1 ${2:-00010000} & REGS=$!
    for _ in $(seq 50); do [ "$(word 0x43C40004)" = 44565458 ] && break; sleep 0.1; done
    LD_PRELOAD="$T/shim.so" ./dvbt_tx_daemon -p $P -f 0x43C40000 -H web/tx_standalone.html > "$T/tx.log" 2>&1 & TX=$!
    until_st 1 10 || { echo "FAIL the daemon did not start"; tail -n 8 "$T/tx.log"; exit 1; }
    post /api/tx/inhibit '{"inhibit":true}'; post /api/tx/inhibit '{"inhibit":false}'
}
stop() { kill $TX $REGS; wait $TX $REGS 2>/dev/null; }
feed() {   # SIZE
    "$FF" -v error -re -f lavfi -i testsrc=s=$1:r=30000/1001 -f lavfi -i sine=r=48000 -c:v libx264 -preset ultrafast -bf 0 -g 30 -pix_fmt yuv420p -b:v 1500k \
        -c:a aac -f mpegts "udp://127.0.0.1:5000?pkt_size=1316" < /dev/null 2> /dev/null & FEED=$!
}
nofeed() { kill $FEED 2>/dev/null; wait $FEED 2>/dev/null; FEED=; }
S='"freq_mhz":5665,"standard":"fmatv","source":"udp","require_heartbeat":false'

echo "== a bitstream without FM ATV"
daemon 0006007F
t "not offered" 200 "j['standards']==['dvbt','dvbt2'] and not j['fm_supported']" /api/tx/standard
t "refused" 409 "j['code']=='fm_unsupported'" /api/tx/standard '{"standard":"fmatv"}'
t "a start is refused too" 409 "j['code']=='fm_unsupported'" /api/tx/start "{$S}"
stop
echo "== a bitstream with FM ATV only"
daemon 0006027F
t "AM ATV is not offered" 200 "'amatv' not in j['standards'] and not j['am_supported'] and not j['am']['supported']" /api/tx/standard
t "refused" 409 "j['code']=='am_unsupported'" /api/tx/standard '{"standard":"amatv"}'
t "a start is refused too" 409 "j['code']=='am_unsupported'" /api/tx/start '{"freq_mhz":5665,"standard":"amatv","source":"udp","require_heartbeat":false}'
st 'j["standard"]=="dvbt" and not j["on_air"]'; ok $? "the standard is as before"
echo "== settings"
t "offered, DVB-T stays the standard" 200 "j['standards']==['dvbt','dvbt2','fmatv'] and j['standard']=='dvbt' and j['fm']['deviation_mhz']==8 and j['fm']['sound_mhz']==6.5" /api/tx/standard
t "taken without keying" 200 "j['standard']=='fmatv' and j['fm']['line_standard']=='pal' and j['fm']['max_height']==576 and j['fm']['deviation_mhz']==5 and j['fm']['sound_mhz']==6 and j['fm']['video_emphasis'] and j['fm']['polarity']=='inverted' and not j['on_air']" \
    /api/tx/standard '{"standard":"fmatv","fm_line_standard":"pal","fm_deviation_mhz":5,"fm_sound_mhz":6.0,"fm_video_emphasis":true,"fm_polarity":"inverted"}'
for b in '"fm_deviation_mhz":20' '"fm_sound_mhz":5' '"fm_line_standard":"secam"' '"fm_polarity":"x"' '"fm_video_emphasis":"yes"'; do
    t "refused: $b" 400 "j['code']=='bad_mode'" /api/tx/standard "{\"standard\":\"fmatv\",$b}"; done
t "a refused request changed nothing" 200 "j['fm']['deviation_mhz']==5 and j['fm']['line_standard']=='pal'" /api/tx/standard
t "list of settings" 200 "j['standard']=='fmatv' and 6.5 in j['sound_mhz']" '/api/tx/modes?standard=fmatv'
st 'j["standard"]=="fmatv" and j["fm"]["line_standard"]=="pal" and not j["on_air"]'; ok $? "status"
kill $TX; wait $TX 2>/dev/null
LD_PRELOAD="$T/shim.so" ./dvbt_tx_daemon -p $P -f 0x43C40000 -H web/tx_standalone.html > "$T/tx.log" 2>&1 & TX=$!
until_st 'j["standard"]=="fmatv" and j["fm"]["line_standard"]=="pal" and j["fm"]["polarity"]=="inverted" and not j["on_air"]' 8; ok $? "kept over a restart, off the air"
post /api/tx/inhibit '{"inhibit":true}'; post /api/tx/inhibit '{"inhibit":false}'
t "back to NTSC" 200 "j['fm']['line_standard']=='ntsc' and j['fm']['sound_mhz']==6.5" /api/tx/standard '{"standard":"fmatv","fm_line_standard":"ntsc","fm_deviation_mhz":8,"fm_sound_mhz":6.5,"fm_video_emphasis":false,"fm_polarity":"normal"}'
echo "== keying with an input"
post /api/tx/start "{$S,\"auto_key\":true}"
never_st 'j["on_air"]' 1; ok $? "armed, off the air without an input"
feed 720x480; until_st 'j["on_air"]' 8; ok $? "on the air with the input"
[ $((0x$(word 0x43C60000+$(reg CTRL)) & 1)) = 1 ] && [ $((0x$(word 0x43C40008-8) & 1)) = 0 ]; ok $? "the FM core sends, the DVB-T core passes it on"
sleep 3; st 'j["on_air"] and j["fm"]["pictures"]>60 and j["fm"]["picture_width"]==720 and j["fm"]["error"]==""'; ok $? "pictures are decoded"
t "no other standard on the air" 409 "j['code']=='on_air'" /api/tx/standard '{"standard":"dvbt"}'
read -r n bad < "$T/count"; [ "$n" -gt 20000 ] && [ "$bad" = 0 ]; ok $? "line records arrive ($n, bad $bad)"
post /api/tx/stop '{}'; until_st 'not j["on_air"]' 1 && never_st 'j["on_air"]' 3; ok $? "a stop holds while the input goes on"
[ $((0x$(word 0x43C60000+$(reg CTRL)) & 1)) = 0 ]; ok $? "the FM core is off"
nofeed; until_st 'not j["stop_hold"]' 5
feed 720x480; until_st 'j["on_air"]' 8; ok $? "the next input keys"; nofeed
until_st 'not j["on_air"] and j["latency"]["unkey_reason"]=="idle"' 6; ok $? "the end of the input takes it off the air"
echo "== a picture that is too large"
feed 1280x720; until_st 'j["fm"]["error"]=="picture_size" and j["fm"]["picture_width"]==1280' 8; ok $? "reported"
never_st 'j["on_air"]' 3; ok $? "not transmitted"; nofeed; until_st 'j["fm"]["error"]==""' 6; ok $? "cleared after the input"
echo "== without an input"
post /api/tx/start "{$S,\"auto_key\":true,\"prekey_s\":10}"; until_st 'j["on_air"]' 4; ok $? "pre-key: colour bars"
post /api/tx/stop '{}'; until_st 'not j["on_air"]' 1; ok $? "stopped"
t "back to DVB-T" 200 "j['standard']=='dvbt'" /api/tx/standard '{"standard":"dvbt"}'
stop
echo "== AM ATV"
rm -f /boot/dvbt/tx_rf.json; mkdir -p "$T/sys"; export IIO_SYSFS="$T/sys"; Y="$T/sys"
echo 6857143 > "$Y/in_voltage_sampling_frequency"; echo 6857143 > "$Y/out_voltage_sampling_frequency"; echo 0 > "$Y/in_voltage_filter_fir_en"; echo 0 > "$Y/out_voltage_filter_fir_en"
echo 1 > "$Y/out_altvoltage1_TX_LO_powerdown"; echo -89 > "$Y/out_voltage0_hardwaregain"; rm -f /tmp/dvbt_rx_clock
daemon 0006027F 00010001
A='"freq_mhz":5665,"standard":"amatv","source":"udp","require_heartbeat":false'
t "offered" 200 "j['standards']==['dvbt','dvbt2','fmatv','amatv'] and j['am_supported'] and j['am']['line_standard']=='ntsc' and j['am']['sideband']=='vsb' and j['am']['sound'] and j['am']['sound_mhz']==4.5" /api/tx/standard
t "taken without keying" 200 "j['standard']=='amatv' and j['am']['line_standard']=='pal' and j['am']['sideband']=='dsb' and not j['am']['sound'] and j['am']['sound_mhz']==5.5 and j['am']['max_height']==576 and j['fm']['line_standard']=='ntsc' and not j['on_air']" \
    /api/tx/standard '{"standard":"amatv","am_line_standard":"pal","am_sideband":"dsb","am_sound":false}'
for b in '"am_line_standard":"secam"' '"am_sideband":"lsb"' '"am_sound":"yes"'; do t "refused: $b" 400 "j['code']=='bad_mode'" /api/tx/standard "{\"standard\":\"amatv\",$b}"; done
t "list of settings" 200 "j['standard']=='amatv' and j['supported'] and j['sidebands']==['vsb','dsb']" '/api/tx/modes?standard=amatv'
kill $TX; wait $TX 2>/dev/null
LD_PRELOAD="$T/shim.so" ./dvbt_tx_daemon -p $P -f 0x43C40000 -H web/tx_standalone.html > "$T/tx.log" 2>&1 & TX=$!
until_st 'j["standard"]=="amatv" and j["am"]["line_standard"]=="pal" and j["am"]["sideband"]=="dsb" and not j["am"]["sound"] and not j["on_air"]' 8; ok $? "kept over a restart, off the air"
[ "$(curl -s $U/api/tx/status | wc -c)" -lt 6500 ]; ok $? "the status has room ($(curl -s $U/api/tx/status | wc -c) bytes)"
post /api/tx/inhibit '{"inhibit":true}'; post /api/tx/inhibit '{"inhibit":false}'
post /api/tx/start "{$A,\"atten_db\":-20,\"am_line_standard\":\"ntsc\",\"am_sideband\":\"vsb\",\"am_sound\":true,\"auto_key\":true}"
never_st 'j["on_air"]' 1; ok $? "armed, off the air without an input"
feed 720x480; until_st 'j["on_air"]' 8; ok $? "on the air with the input"
[ "$(word 0x43C60000+$(reg CTRL))" = 00000011 ]; ok $? "the core sends AM, NTSC, one sideband"
[ "$(cat "$Y/out_voltage_sampling_frequency") $(cat "$Y/out_voltage_rf_bandwidth") $(cat "$Y/out_altvoltage1_TX_LO_frequency")" = "15360000 14000000 5665000000" ]; ok $? "radio at 15.36 MS/s, 14 MHz, the carrier on the frequency"
sleep 1; [ "$(cat "$Y/out_voltage0_hardwaregain")" = "-30.50" ]; ok $? "the sync tip has the power that DVB-T would have ($(cat "$Y/out_voltage0_hardwaregain") dB)"
sleep 2; st 'j["on_air"] and j["am"]["pictures"]>60 and j["am"]["picture_width"]==720 and j["am"]["error"]=="" and "AM ATV" in j["summary"] and j["session"]["standard"]=="amatv" and j["session"]["modulation"]=="AM"'; ok $? "pictures are decoded"
t "no other standard on the air" 409 "j['code']=='on_air'" /api/tx/standard '{"standard":"fmatv"}'
read -r n bad < "$T/count"; [ "$n" -gt 20000 ] && [ "$bad" = 0 ]; ok $? "line records arrive ($n, bad $bad)"
post /api/tx/stop '{}'; until_st 'not j["on_air"]' 1; ok $? "stopped"
[ $((0x$(word 0x43C60000+$(reg CTRL)) & 1)) = 0 ]; ok $? "the core is off"
sleep 0.5; [ "$(cat "$Y/out_voltage_sampling_frequency") $(cat "$Y/out_voltage0_hardwaregain") $(cat "$Y/out_altvoltage1_TX_LO_powerdown")" = "6857143 -89.00 1" ]; ok $? "muted, and the clock is the receiver's again"
nofeed; until_st 'not j["stop_hold"]' 5
post /api/tx/start "{$A,\"am_line_standard\":\"pal\",\"am_sideband\":\"dsb\",\"auto_key\":true,\"prekey_s\":10}"; until_st 'j["on_air"]' 4; ok $? "pre-key: colour bars"
[ "$(word 0x43C60000+$(reg CTRL))" = 00000033 ]; ok $? "PAL, both sidebands"
post /api/tx/stop '{}'; until_st 'not j["on_air"]' 1
t "to FM ATV" 200 "j['standard']=='fmatv' and j['fm']['deviation_mhz']==8" /api/tx/standard '{"standard":"fmatv"}'
post /api/tx/start "{$S,\"auto_key\":true,\"prekey_s\":10}"; until_st 'j["on_air"]' 4
[ "$(word 0x43C60000+$(reg CTRL)) $(cat "$Y/out_voltage_sampling_frequency")" = "00000001 30720000" ]; ok $? "FM after AM: its own registers and clock"
post /api/tx/stop '{}'; until_st 'not j["on_air"]' 1
echo "== more IQ gain for one transmission"
saved() { python3 -c 'import json,sys; j=json.load(open("/boot/dvbt/tx_rf.json")); sys.exit(0 if j["iq_gain_db"]==float(sys.argv[1]) else 1)' $1; }
hw() { cat "$Y/out_voltage0_hardwaregain"; }
K='"auto_key":true,"prekey_s":10'
post /api/tx/iq_gain '{"iq_gain_db":9.4}'; saved 9.4; ok $? "a gain that is set is saved"
for x in "FM ATV|$S|-23.80|-13.80" "AM ATV|$A|-20.50|-10.50"; do
    IFS='|' read -r n b low high <<< "$x"
    post /api/tx/start "{$b,$K,\"atten_db\":-10,\"iq_gain_db\":19.4}"; until_st 'j["on_air"] and j["iq_gain_db"]==19.4' 4; r=$?; sleep 1
    [ $r = 0 ] && python3 -c "import sys; sys.exit(abs($(hw)-($high))>0.3)" && saved 9.4; ok $? "$n: a start raises it ($(hw) dB), not saved"
    post /api/tx/start "{$b,$K,\"atten_db\":-10}"; sleep 0.5; st 'j["iq_gain_db"]==19.4'; ok $? "$n: kept by a second start on the air"
    post /api/tx/stop '{}'; until_st 'not j["on_air"] and j["iq_gain_db"]==9.4' 2; ok $? "$n: the saved gain is back after the stop"
    post /api/tx/start "{$b,$K}"; until_st 'j["on_air"] and j["iq_gain_db"]==9.4' 4; r=$?; sleep 1
    [ $r = 0 ] && python3 -c "import sys; sys.exit(abs($(hw)-($low))>0.3)"; ok $? "$n: the next one has the saved gain ($(hw) dB)"
    post /api/tx/stop '{}'; until_st 'not j["on_air"]' 1
done
post /api/tx/start "{$S,\"auto_key\":true,\"iq_gain_db\":15}"; st 'j["iq_gain_db"]==15 and not j["on_air"]' && post /api/tx/standard '{"standard":"dvbt"}'; st 'j["iq_gain_db"]==9.4 and j["standard"]=="dvbt"'; ok $? "another standard: the saved gain"
post /api/tx/start "{$S,\"auto_key\":true,\"iq_gain_db\":15}"; post /api/tx/inhibit '{"inhibit":true}'; st 'j["iq_gain_db"]==9.4'; ok $? "inhibit: the saved gain"; post /api/tx/inhibit '{"inhibit":false}'
post /api/tx/start "{$S,\"auto_key\":true,\"iq_gain_db\":3}"; post /api/tx/stop '{}'; st 'j["iq_gain_db"]==3' && saved 3; ok $? "less gain is remembered"
post /api/tx/start '{"freq_mhz":1265,"standard":"dvbt","source":"udp","auto_key":true,"require_heartbeat":false,"iq_gain_db":12}'; post /api/tx/stop '{}'; st 'j["iq_gain_db"]==12' && saved 12; ok $? "DVB-T: a start saves it, as before"
stop
[ $fail = 0 ] || { grep -v '^\[fm\] ffmpeg' "$T/tx.log" | tail -n 30; }
[ $fail = 0 ] && echo "ALL PASS" || echo "FAILED"
exit $fail
