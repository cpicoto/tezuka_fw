#!/bin/bash
# GET/POST /api/tx/standard (transmit daemon) and /api/standard (receive daemon), doc/dvbt_api_standard.md,
# TX start while inhibited, the receiver following the transmitter's constellation, and its channel over a restart.
# Runs both daemons on a PC with a file in place of /dev/mem (devmem_shim.c). Needs root: /boot is replaced
# by an empty one for this script only (unshare). Use: make all && sudo test/api_standard.sh
[ -n "$API_STD_NS" ] || exec env API_STD_NS=1 unshare -m bash "$0" "$@"
cd "$(dirname "$0")/.." || exit 1
T=$(mktemp -d); TXP=18089; RXP=18088; fail=0
trap 'kill $TX $RX 2>/dev/null; wait 2>/dev/null; rm -rf "$T"' EXIT
mount --make-rprivate / && mount -t tmpfs none /boot && mount -t tmpfs none /run && mkdir -p /boot/dvbt || exit 1
echo '{"pairing":false}' > /boot/dvbt/auth.json
${CC:-gcc} -shared -fPIC -O1 -o "$T/shim.so" test/devmem_shim.c -ldl || exit 1
export DEVMEM_FILE="$T/mem" DVBT_CLAIM_FILE="$T/claim.json" DVBT_DEVNAME_OWN_FILE="$T/devname" DVBT_RX_STD_FILE=/boot/dvbt/rx_standard

poke() { python3 - "$T/mem" "$@" <<'P'
import struct, sys
with open(sys.argv[1], "r+b") as f:
    for a in sys.argv[2:]:
        o, v = (int(x, 16) for x in a.split("=")); f.seek(o); f.write(struct.pack("<I", v))
P
}
start() {   # RX CAP, TX CAP
    truncate -s 0 "$T/mem"; truncate -s 2G "$T/mem"
    poke 43C30004=44564254 43C30020=$1 43C40004=44565458 43C40024=$2
    LD_PRELOAD="$T/shim.so" ./dvbt_tx_daemon -p $TXP -f 0x43C40000 -H web/tx_standalone.html > "$T/tx.log" 2>&1 & TX=$!
    start_rx
    for _ in $(seq 50); do curl -s -m 1 localhost:$TXP/api/tx/status > /dev/null && curl -s -m 1 localhost:$RXP/api/status > /dev/null && return; sleep 0.1; done
    echo "FAIL daemons did not start"; tail -n 8 "$T/tx.log"; tail -n 8 "$T/rx.log"; exit 1
}
start_rx() {
    LD_PRELOAD="$T/shim.so" ./dvbt_rx_daemon -i - -o /dev/null -f 0x43C30000 -g 0 -r 1/2 -B 2 -w $RXP -W web \
        < <(while head -c 65536 /dev/zero; do sleep 0.02; done 2>/dev/null) > "$T/rx.log" 2>&1 & RX=$!   # no DMA on a PC: input without a signal
}
stop() { kill $TX $RX; wait $TX $RX 2>/dev/null; }
# t NAME HTTP-CODE PYTHON-EXPRESSION-ON-j PORT PATH [BODY]
t() {
    local c; if [ -n "$6" ]; then c=$(curl -s -m 5 -o "$T/o" -w '%{http_code}' -d "$6" "localhost:$4$5"); else c=$(curl -s -m 5 -o "$T/o" -w '%{http_code}' "localhost:$4$5"); fi
    if [ "$c" = "$2" ] && python3 -c 'import json,sys; j=json.load(open(sys.argv[1])); sys.exit(0 if eval(sys.argv[2]) else 1)' "$T/o" "$3"
    then echo "PASS $1"; else echo "FAIL $1 (HTTP $c): $(head -c 300 "$T/o") ... $(tail -c 200 "$T/o")"; fail=1; fi
}
ctrl() { python3 -c 'import struct,sys; f=open(sys.argv[1],"rb"); f.seek(int(sys.argv[2],16)); print("%08X" % struct.unpack("<I",f.read(4)))' "$T/mem" $1; }

echo "== bitstream with DVB-T2"
start 000700FF 0006007F
curl -s -d '{"inhibit":true}' localhost:$TXP/api/tx/inhibit > /dev/null; curl -s -d '{"inhibit":false}' localhost:$TXP/api/tx/inhibit > /dev/null
curl -s localhost:$TXP/api/tx/status > "$T/before"
t "tx: starts in DVB-T, DVB-T2 offered" 200 "j['standard']=='dvbt' and j['t2_supported'] and j['standards']==['dvbt','dvbt2'] and not j['on_air']" $TXP /api/tx/standard
t "tx: to DVB-T2 with a mode" 200 "j['standard']=='dvbt2' and j['t2_modulation']=='QPSK' and j['t2_rate']=='3/5' and j['muxrate_bps']>0 and not j['on_air']" $TXP /api/tx/standard '{"standard":"dvbt2","t2_modulation":"QPSK","t2_rate":"3/5"}'
sleep 0.5
t "tx: the switch changed no keying state" 200 "all(j[k]==json.load(open('$T/before'))[k] for k in ('running','on_air','armed','auto_key','inhibit','source','freq_mhz','bw_mhz','atten_db')) and not j['on_air'] and j['standard']=='dvbt2'" $TXP /api/tx/status
t "tx: unknown standard refused" 400 "j['code']=='bad_standard'" $TXP /api/tx/standard '{"standard":"dvbs2"}'
t "tx: no standard refused" 400 "j['code']=='bad_standard'" $TXP /api/tx/standard '{"t2_rate":"1/2"}'
t "tx: time interleaving on" 200 "j['t2_ti']==1" $TXP /api/tx/standard '{"standard":"dvbt2","t2_ti":1}'
t "tx: time interleaving off" 200 "j['t2_ti']==0" $TXP /api/tx/standard '{"standard":"dvbt2","t2_ti":0}'
t "tx: T2-Lite rate taken" 200 "j['t2_rate']=='1/3' and j['muxrate_bps']>0" $TXP /api/tx/standard '{"standard":"dvbt2","t2_rate":"1/3"}'
t "tx: T2-Lite in the list of modes" 200 "len(j['modes'])==32 and j['modes'][0]['rate']=='1/3'" $TXP '/api/tx/modes?standard=dvbt2&bw_mhz=2'
t "tx: back to 3/5" 200 "j['t2_rate']=='3/5'" $TXP /api/tx/standard '{"standard":"dvbt2","t2_rate":"3/5"}'
t "tx: bad time interleaving refused" 400 "j['code']=='bad_mode'" $TXP /api/tx/standard '{"standard":"dvbt2","t2_ti":2}'
t "tx: bad rate refused" 400 "j['code']=='bad_mode'" $TXP /api/tx/standard '{"standard":"dvbt","t2_modulation":"64QAM","t2_rate":"7/8"}'
t "tx: a refused request changed nothing" 200 "j['standard']=='dvbt2' and j['t2_modulation']=='QPSK' and j['t2_rate']=='3/5'" $TXP /api/tx/standard
t "tx: start with an unknown standard refused" 400 "j['code']=='bad_standard'" $TXP /api/tx/start '{"freq_mhz":1265,"standard":"x"}'
t "tx: DVB-T2 at 6 MHz" 200 "j['bw_mhz']==6 and 6 in j['t2_bandwidths_mhz'] and 5e6<j['muxrate_bps']<27e6" $TXP /api/tx/standard '{"standard":"dvbt2","bw_mhz":6}'
t "tx: DVB-T2 at 8 MHz" 200 "j['bw_mhz']==8" $TXP /api/tx/standard '{"standard":"dvbt2","bw_mhz":8}'
t "tx: and back to 2 MHz" 200 "j['bw_mhz']==2" $TXP /api/tx/standard '{"standard":"dvbt2","bw_mhz":2}'
for b in 1 1.7 2; do t "tx: DVB-T2 at $b MHz" 200 "j['bw_mhz']==$b and j['standard']=='dvbt2'" $TXP /api/tx/standard "{\"standard\":\"dvbt2\",\"bw_mhz\":$b}"; done
t "tx: modes listed" 200 "j['supported'] and len(j['modes'])==32" $TXP "/api/tx/modes?standard=dvbt2&bw_mhz=2&gi_sel=0"
t "tx: modes for another pilot pattern, frame length and interleaving" 200 "j['pp_setting']==7 and j['frame_ms']==200 and j['ti']==1 and len(j['modes'])==32 and all(m['pp']==7 for m in j['modes'])" $TXP "/api/tx/modes?standard=dvbt2&bw_mhz=2&gi_sel=0&t2_pp=7&t2_frame_ms=200&t2_ti=1"
t "tx: asking changed no setting" 200 "j['t2_pp']==0 and j['t2_frame_ms']==64 and j['t2_ti']==0" $TXP /api/tx/standard
t "tx: status has the pilot pattern in use and the setting" 200 "j['t2']['pp']==4 and j['t2']['pp_setting']==0" $TXP /api/tx/status
t "tx: capabilities" 200 "j['schema']==1 and j['role']=='tx' and j['standards']==['dvbt','dvbt2'] and j['dvbt2']['supported'] and j['dvbt2']['bandwidths_mhz']==[1,1.7,2,3,4,5,6,7,8] and j['dvbt']['modulations']==['QPSK','16QAM','64QAM'] and j['fpga']=={'present':True,'cap_ver':'0x0006007F','hw_fec':True} and j['mux']['services']==4 and j['output_stream']['max_clients']==4 and j['inputs']['udp_port']==5000" $TXP /api/tx/capabilities
curl -s localhost:$TXP/api/tx/capabilities > "$T/caps"
t "tx: capabilities and /api/tx/standard agree" 200 "j['t2_bandwidths_mhz']==json.load(open('$T/caps'))['dvbt2']['bandwidths_mhz'] and j['standards']==json.load(open('$T/caps'))['standards']" $TXP /api/tx/standard
t "rx: capabilities" 200 "j['schema']==1 and j['role']=='rx' and j['standards']==['dvbt','dvbt2'] and j['dvbt2']['supported'] and j['dvbt2']['bandwidths_mhz']==[1,1.7,2,3,4,5,6] and j['bandwidths_mhz']==[1,1.7,2,3,4,5,6,7,8] and j['fpga']['cap_ver']=='0x000700FF' and j['freq_mhz']=={'min':70,'max':6000}" $RXP /api/capabilities
t "rx: the status lists every bandwidth" 200 "j['capabilities']['bandwidths_mhz']==[1,1.7,2,3,4,5,6,7,8]" $RXP /api/status
curl -s localhost:$RXP/api/status > "$T/before"
t "rx: starts in DVB-T, DVB-T2 offered" 200 "j['standard']=='dvbt' and j['t2_supported'] and j['standards']==['dvbt','dvbt2']" $RXP /api/standard
t "rx: to DVB-T2" 200 "j['standard']=='dvbt2'" $RXP /api/standard '{"standard":"dvbt2"}'
sleep 0.5
t "rx: tuning kept" 200 "j['standard']=='dvbt2' and all(j[k]==json.load(open('$T/before'))[k] for k in ('freq_hz','bw_hz','fs_hz','rf_port','gain_mode'))" $RXP /api/status
[ $((0x$(ctrl 43C30000) >> 16 & 1)) = 1 ] && echo "PASS rx: CTRL[16] set" || { echo "FAIL rx: CTRL $(ctrl 43C30000)"; fail=1; }
t "rx: unknown standard refused" 400 "j['code']=='bad_standard'" $RXP /api/standard '{"standard":"dvbs2"}'
curl -s -d '{"freq_mhz":435.25,"bw_mhz":null}' localhost:$RXP/api/config > /dev/null
t "rx: a bandwidth of null keeps the one in use" 200 "j['bw_mhz']==2" $RXP /api/status
t "rx: DVB-T2 at 8 MHz refused" 409 "j['code']=='t2_bandwidth' and j['t2_bandwidths_mhz']==[1,1.7,2,3,4,5,6]" $RXP /api/standard '{"standard":"dvbt2","bw_mhz":8}'
t "rx: config in DVB-T2 at 7 MHz refused" 409 "j['code']=='t2_bandwidth'" $RXP /api/config '{"freq_mhz":435.25,"bw_mhz":7}'
t "rx: config with an unknown standard refused" 400 "j['code']=='bad_standard'" $RXP /api/config '{"freq_mhz":435.25,"bw_mhz":2,"standard":"x"}'
curl -s -d '{"freq_mhz":435.25,"bw_mhz":1.7}' localhost:$RXP/api/config > /dev/null   # no radio on a PC: ok is false, the figures are set
t "rx: 1.7 MHz in DVB-T2 takes 3 x 131/71 MS/s" 200 "j['bw_mhz']==1.7 and j['fs_hz']==5535211 and j['fpga']['decim3']" $RXP /api/status
curl -s -d '{"freq_mhz":435.25,"bw_mhz":2}' localhost:$RXP/api/config > /dev/null
t "repeater status shows the input standard" 200 "j['input_standard']=='dvbt2' and j['output']['standard']=='dvbt2'" $TXP /api/repeater/status
stop; start 000700FF 0006007F
t "tx: kept over a restart" 200 "j['standard']=='dvbt2' and j['t2_rate']=='3/5'" $TXP /api/tx/standard
t "rx: kept over a restart" 200 "j['standard']=='dvbt2'" $RXP /api/standard
t "tx: back to DVB-T" 200 "j['standard']=='dvbt'" $TXP /api/tx/standard '{"standard":"dvbt"}'
t "rx: back to DVB-T" 200 "j['standard']=='dvbt'" $RXP /api/standard '{"standard":"dvbt"}'
sleep 1
[ $((0x$(ctrl 43C30000) >> 16 & 1)) = 0 ] && echo "PASS rx: CTRL[16] cleared" || { echo "FAIL rx: CTRL $(ctrl 43C30000)"; fail=1; }
stop
echo "== bitstream without DVB-T2"
start 0006007F 0006003F
t "tx: DVB-T2 not offered" 200 "j['standards']==['dvbt'] and not j['t2_supported']" $TXP /api/tx/standard
t "tx: DVB-T2 refused" 409 "j['code']=='t2_unsupported'" $TXP /api/tx/standard '{"standard":"dvbt2"}'
t "tx: start in DVB-T2 refused" 409 "j['code']=='t2_unsupported'" $TXP /api/tx/start '{"freq_mhz":1265,"standard":"dvbt2"}'
t "tx: still DVB-T" 200 "j['standard']=='dvbt' and not j['on_air']" $TXP /api/tx/status
t "rx: DVB-T2 refused" 409 "j['code']=='t2_unsupported'" $RXP /api/standard '{"standard":"dvbt2"}'
t "tx: capabilities without DVB-T2" 200 "j['standards']==['dvbt'] and not j['dvbt2']['supported'] and j['dvbt2']['bandwidths_mhz']==[] and 8 in j['dvbt']['bandwidths_mhz']" $TXP /api/tx/capabilities
t "rx: capabilities without DVB-T2" 200 "j['standards']==['dvbt'] and not j['dvbt2']['supported'] and j['dvbt2']['bandwidths_mhz']==[]" $RXP /api/capabilities
stop; start 0006007F 0005000F
t "tx: capabilities of a bitstream for 1 to 2 MHz" 200 "j['bandwidths_mhz']==[1,1.7,2] and j['dvbt']['bandwidths_mhz']==[1,1.7,2] and not j['fpga']['hw_fec']" $TXP /api/tx/capabilities
stop

echo "== TX INHIBIT (issue 68)"
start 000700FF 0006007F
curl -s -d '{"inhibit":true}' localhost:$TXP/api/tx/inhibit > /dev/null
curl -s localhost:$TXP/api/tx/status > "$T/before"; : > /boot/dvbt/access.log
t "tx: start refused while inhibited" 409 "j['ok'] is False and j['code']=='inhibited' and 'INHIBIT' in j['error']" $TXP /api/tx/start '{"freq_mhz":1266,"standard":"dvbt","source":"udp","auto_key":true}'
t "tx: the refused start changed nothing" 200 "j['inhibit'] and not j['armed'] and all(j[k]==json.load(open('$T/before'))[k] for k in ('on_air','auto_key','freq_mhz','bw_mhz'))" $TXP /api/tx/status
grep -q TX_START /boot/dvbt/access.log && { echo "FAIL tx: TX_START in the access log"; fail=1; } || echo "PASS tx: no TX_START in the access log"
curl -s -d '{"inhibit":false}' localhost:$TXP/api/tx/inhibit > /dev/null
t "tx: start accepted again" 200 "j['ok'] and j['armed'] and j['freq_mhz']==1266" $TXP /api/tx/start '{"freq_mhz":1266,"standard":"dvbt","source":"udp","auto_key":true}'
grep -q TX_START /boot/dvbt/access.log && echo "PASS tx: TX_START logged" || { echo "FAIL tx: no TX_START in the access log"; fail=1; }
stop

echo "== stream keys stay out of the log"
if command -v ffmpeg > /dev/null && [ ! -x /usr/bin/ffmpeg_remux ]; then
    ln -s "$(command -v ffmpeg)" /boot/dvbt/ffmpeg_remux
    K=Abc123_fake-KEY_4567; echo "{\"rtmp_key\":\"$K\"}" > /boot/dvbt/tx_rf.json
    start 000700FF 0006007F
    publish() { timeout 20 ffmpeg -v error -f lavfi -i testsrc=s=320x180:r=30 -t 2 -c:v libx264 -preset ultrafast -pix_fmt yuv420p -f flv "rtmp://127.0.0.1:1935/live/$1" < /dev/null > /dev/null 2>&1; }
    logged() { for _ in $(seq 50); do grep -q "$1" "$T/tx.log" && return 0; sleep 0.1; done; return 1; }
    for _ in $(seq 50); do grep -q ':078F ' /proc/net/tcp && break; sleep 0.1; done
    publish someone_elses; logged 'Unexpected stream' && echo "PASS a wrong key is reported" || { echo "FAIL no line about the wrong key"; fail=1; }
    publish "$K"; logged 'Input #0, flv' && echo "PASS the right key is accepted" || { echo "FAIL the right key was not accepted"; fail=1; }
    stop
    grep -qE "$K|someone_elses" "$T/tx.log" && { echo "FAIL a stream key is in the log"; fail=1; } || echo "PASS no stream key in the log"
    rm -f /boot/dvbt/ffmpeg_remux /boot/dvbt/tx_rf.json
else echo "SKIP no ffmpeg"; fi

echo "== test cards (issue 34)"
cp assets/aux_testcard.ts /boot/dvbt/test_one.ts; cp assets/aux_testcard_hevc.ts /boot/dvbt/test_one_hevc.ts; cp assets/aux_testcard.ts /boot/dvbt/test_one_500k.ts
start 000700FF 0006007F
t "tx: cards listed with their codec" 200 "[(c['source'],c['codec']) for c in j['cards']]==[('file:/boot/dvbt/test_one.ts','h264'),('file:/boot/dvbt/test_one_hevc.ts','hevc')]" $TXP /api/tx/cards
t "repeater: aux card is H.264" 200 "j['aux_testcard'] and j['aux_testcard_codec']=='h264'" $TXP /api/repeater/config
t "repeater: aux card as H.265" 200 "j['ok']" $TXP /api/repeater/config '{"aux_testcard_codec":"hevc"}'
t "repeater: unknown codec ignored" 200 "j['ok']" $TXP /api/repeater/config '{"aux_testcard_codec":"vp9"}'
stop; start 000700FF 0006007F
t "repeater: the choice is kept over a restart" 200 "j['aux_testcard'] and j['aux_testcard_codec']=='hevc'" $TXP /api/repeater/config
stop; rm -f /boot/dvbt/test_one*

echo "== device name in the service name (issue 3)"
start 000700FF 0006007F
t "service name is the call sign" 200 "j['service_name']=='' and ' ' not in j['service_name_on_air']" $TXP /api/repeater/config
echo 'Site A (hill) "x' > "$T/devname"; sleep 2.5
t "with the device name after it, quotes left out" 200 "j['service_name']=='' and j['service_name_on_air'].endswith(' Site A (hill) x')" $TXP /api/repeater/config
echo 'A name of thirty-two characters.' > "$T/devname"; sleep 2.5
t "too long together: the call sign alone" 200 "' ' not in j['service_name_on_air']" $TXP /api/repeater/config
rm "$T/devname"; stop

echo "== who changed the board, and the control claim (issue 16)"
rm -f "$DVBT_CLAIM_FILE"
start 000700FF 0006007F
t "no change yet" 200 "j['last_change']=={'seq':0} and j['control']=={'claimed':False}" $TXP /api/tx/status
t "tx: switch" 200 "j['ok']" $TXP /api/tx/standard '{"standard":"dvbt2"}'
t "tx: the status says who switched" 200 "j['last_change']['seq']==1 and j['last_change']['event']=='TX_STANDARD'" $TXP /api/tx/status
t "rx: switch" 200 "j['standard']=='dvbt2'" $RXP /api/standard '{"standard":"dvbt2"}'
t "rx: the status says who switched" 200 "j['last_change']['seq']==1 and j['last_change']['event']=='RX_STANDARD'" $RXP /api/status
t "claim" 200 "j['control']['mine'] and j['control']['purpose']=='test'" $TXP /api/control/claim '{"purpose":"test","ttl_s":60}'
t "both daemons show it" 200 "j['control']['claimed'] and not j['control']['enforced']" $RXP /api/status
# another controller: the same file with another owner
sed -i 's/"key":"[^"]*"/"key":"ip:192.0.2.1"/; s/"name":"[^"]*"/"name":"Other"/' "$DVBT_CLAIM_FILE"
t "warn only: goes through" 200 "j['ok']" $RXP /api/standard '{"standard":"dvbt"}'
grep -q CONTROL_WARN /boot/dvbt/access.log && echo "PASS and is logged" || { echo "FAIL no CONTROL_WARN in the access log"; fail=1; }
echo enforce > /boot/dvbt/control_claim_mode
t "enforced: receiver refused" 423 "j['code']=='control_claimed'" $RXP /api/standard '{"standard":"dvbt2"}'
t "enforced: transmitter refused" 423 "j['code']=='control_claimed' and 'Other' in j['message']" $TXP /api/tx/standard '{"standard":"dvbt"}'
t "enforced: stop never refused" 200 "True" $TXP /api/tx/stop '{}'
t "claim needs override" 423 "not j['ok']" $TXP /api/control/claim '{}'
t "take over" 200 "j['control']['mine']" $TXP /api/control/claim '{"override":true}'
t "then it goes through" 200 "j['ok']" $TXP /api/tx/standard '{"standard":"dvbt"}'
t "release" 200 "not j['control']['claimed']" $TXP /api/control/release '{}'
stop; rm -f /boot/dvbt/control_claim_mode

echo "== constellation from TPS (issue 19): a 64-QAM 1/2 signal also decodes as 16-QAM 3/4"
tps() {   # STATUS constellation rate: three TPS frames, GI 1/32
    for n in 1 2 3; do
        poke 43C30008=$1 $(python3 - $2 $3 $n <<'P'
import sys
c, r, n = (int(x) for x in sys.argv[1:]); f = lambda v, w: [v >> i & 1 for i in range(w - 1, -1, -1)]
b = f(0x35EE, 16) + f(23, 6) + f(0, 2) + f(c, 2) + f(0, 3) + f(r, 3) + f(0, 3) + f(0, 2) + f(0, 2) + [0] * 14
p = 0
for x in b:
    fb = p >> 13 & 1 ^ x; p = (p << 1 & 0x3FFF) ^ (0x377 if fb else 0)
v = int("0" + "".join(map(str, b + f(p, 14))), 2)
print("43C30040=%X 43C30044=%X 43C30048=%X" % (v & 0xFFFFFFFF, v >> 32 & 0xFFFFFFFF, v >> 64 | n + 10 * c + 100 * r << 16))
P
        ); sleep 0.3
    done
}
mode() { local c=$((0x$(ctrl 43C30000))); echo "$((c >> 14 & 3)) $((c >> 11 & 7))"; }
is() { [ "$2" = "$3" ] && echo "PASS $1" || { echo "FAIL $1: $2, not $3"; fail=1; }; }
echo dvbt > /boot/dvbt/rx_standard; start 000700FF 0006007F
tps 3 1 4; is "rx: 16-QAM 7/8 set from TPS" "$(mode)" "1 4"
tps 210003 2 0; is "rx: locked as 16-QAM 3/4, TPS says 64-QAM 1/2: follows TPS" "$(mode)" "2 0"
tps 10003 2 0; is "rx: no further change" "$(mode) $(grep -c 'setting the decoder to 64-QAM' "$T/rx.log")" "2 0 1"
t "rx: reports 64-QAM 1/2" 200 "(j['decoder']['modulation'],j['decoder']['code_rate'])==('64-QAM','1/2') and j['tps']['modulation']=='64-QAM' and j['tps']['applied']" $RXP /api/status
tps 10003 2 1; is "rx: same constellation while locked: the code rate stays" "$(mode) $((0x$(ctrl 43C30000) >> 7 & 1))" "2 0 0"
stop

echo "== receiver channel over a restart (files in place of the radio)"
mount -t tmpfs none /sys/bus && mkdir -p /sys/bus/iio/devices/iio:device0 || exit 1
IIO=/sys/bus/iio/devices/iio:device0
radio_boot() {   # the radio as S99dvbt leaves it
    echo 2400000000 > $IIO/out_altvoltage0_RX_LO_frequency; echo 6857143 > $IIO/in_voltage_sampling_frequency
    echo 6857143 > $IIO/out_voltage_sampling_frequency; echo 6500000 > $IIO/in_voltage_rf_bandwidth
    echo 1 > $IIO/out_altvoltage1_TX_LO_powerdown; echo slow_attack > $IIO/in_voltage0_gain_control_mode
    echo slow_attack > $IIO/in_voltage1_gain_control_mode; echo -89 > $IIO/out_voltage0_hardwaregain; echo -89 > $IIO/out_voltage1_hardwaregain
}
tuned() { t "$1" 200 "(j['freq_hz'],j['bw_mhz'],j['standard'])==($2)" $RXP /api/status; }
F=/boot/dvbt/rx_tune.json
rm -f $F /boot/dvbt/rx_last.json; echo dvbt > /boot/dvbt/rx_standard; radio_boot
start 000700FF 0006007F; sleep 1.5
tuned "rx: no saved channel: the radio stays as it is" "2400000000,6,'dvbt'"
t "rx: tune" 200 "j['ok']" $RXP /api/config '{"freq_mhz":435.25,"bw_mhz":2,"rf_port":1}'
t "rx: automatic is offered and off" 200 "j['auto']['supported'] and not j['auto']['enabled'] and j['auto']['state']=='off'" $RXP /api/status
t "rx: automatic on" 200 "j['ok'] and j['auto']['enabled'] and j['auto']['state']=='searching' and j['freq_hz']==1265000000" $RXP /api/config '{"freq_mhz":1265,"auto":true}'
is "rx: automatic is saved" "$(cat /boot/dvbt/rx_auto)" 1
t "rx: another frequency alone leaves it on" 200 "j['auto']['enabled'] and j['freq_hz']==435250000" $RXP /api/config '{"freq_mhz":435.25}'
t "rx: a bandwidth ends it" 200 "not j['auto']['enabled'] and j['bw_mhz']==2" $RXP /api/config '{"freq_mhz":435.25,"bw_mhz":2}'
is "rx: and that is saved" "$(cat /boot/dvbt/rx_auto)" 0
t "rx: on again" 200 "j['auto']['enabled']" $RXP /api/config '{"freq_mhz":435.25,"auto":true}'
t "rx: a standard ends it" 200 "j['standard']=='dvbt'" $RXP /api/standard '{"standard":"dvbt","bw_mhz":2}'
t "rx: it is off" 200 "not j['auto']['enabled'] and j['bw_mhz']==2" $RXP /api/status
t "rx: automatic off by name" 200 "not j['auto']['enabled']" $RXP /api/config '{"freq_mhz":435.25,"bw_mhz":2,"auto":false}'
[ -e $F ] && { echo "FAIL rx: channel written at once"; fail=1; }
sleep 5; [ -e $F ] && echo "PASS rx: channel saved after it settled" || { echo "FAIL rx: channel not saved"; fail=1; }
M=$(stat -c %Y%i $F); curl -s -d '{"freq_mhz":435.25,"bw_mhz":2,"rf_port":1}' localhost:$RXP/api/config > /dev/null; sleep 5
[ "$M" = "$(stat -c %Y%i $F)" ] && echo "PASS rx: the same channel again writes nothing" || { echo "FAIL rx: file written again"; fail=1; }
stop; radio_boot; start 000700FF 0006007F; sleep 1.5
tuned "rx: 435.25 MHz, 2 MHz kept over a restart" "435250000,2,'dvbt'"
[ $((0x$(ctrl 43C30000) >> 4 & 1)) = 1 ] && echo "PASS rx: CTRL[4] set for 2 MHz" || { echo "FAIL rx: CTRL $(ctrl 43C30000)"; fail=1; }
curl -s -d '{"freq_mhz":1255,"bw_mhz":6,"gain_mode":"manual","gain_db":31}' localhost:$RXP/api/config > /dev/null
stop; radio_boot; start 000700FF 0006007F; sleep 1.5
tuned "rx: a change just before the stop is kept" "1255000000,6,'dvbt'"
[ "$(cat $IIO/in_voltage0_gain_control_mode) $(cat $IIO/in_voltage0_hardwaregain)" = "manual 31" ] && echo "PASS rx: manual gain kept" || { echo "FAIL rx: gain $(cat $IIO/in_voltage0_gain_control_mode)"; fail=1; }
t "rx: DVB-T2 at 1.7 MHz" 200 "j['ok']" $RXP /api/config '{"freq_mhz":435.25,"bw_mhz":1.7,"standard":"dvbt2"}'
stop; radio_boot; start 000700FF 0006007F; sleep 1.5
tuned "rx: DVB-T2 channel kept over a restart" "435250000,1.7,'dvbt2'"
[ "$(cat $IIO/in_voltage_sampling_frequency)" = 5535211 ] && echo "PASS rx: DVB-T2 sample rate" || { echo "FAIL rx: rate $(cat $IIO/in_voltage_sampling_frequency)"; fail=1; }
kill $RX; wait $RX 2>/dev/null; radio_boot   # the receiver alone restarts while the transmitter is on the air at the DVB-T2 clock
echo 5535211 > $IIO/in_voltage_sampling_frequency; echo 5535211 > $IIO/out_voltage_sampling_frequency; echo 0 > $IIO/out_altvoltage1_TX_LO_powerdown
start_rx; sleep 2
[ "$(cat $IIO/out_altvoltage0_RX_LO_frequency) $(cat $IIO/out_voltage_sampling_frequency)" = "435250000 5535211" ] && echo "PASS rx: DVB-T2 channel set while transmitting at its clock" || { echo "FAIL rx: LO $(cat $IIO/out_altvoltage0_RX_LO_frequency) rate $(cat $IIO/out_voltage_sampling_frequency)"; grep tune "$T/rx.log"; fail=1; }
stop; rm -f $F; echo dvbt > /boot/dvbt/rx_standard; radio_boot; start 000700FF 0006007F; sleep 1
for _ in 1 2 3 4 5 6; do curl -s -d '{"bw_mhz":3}' localhost:$RXP/api/config > /dev/null; sleep 1; done
grep -q '"freq_hz":2400000000,"bw_mhz":3,' $F && echo "PASS rx: width alone saved, also when the request repeats every second" || { echo "FAIL rx: saved: $(cat $F 2>&1)"; fail=1; }
stop; echo '{"freq_hz":12,"bw_mhz":2}' > $F; echo dvbt > /boot/dvbt/rx_standard; radio_boot
echo '{"freq_hz":1265000000,"bw_mhz":6,"gi":0,"code":1,"constellation":0,"modulation":"QPSK"}' > /boot/dvbt/rx_last.json
start 000700FF 0006007F; sleep 1.5
tuned "rx: a damaged file is ignored, the last good lock is used" "1265000000,6,'dvbt'"
stop

echo "== narrow channels (issue 101)"
LO=$IIO/out_altvoltage0_RX_LO_frequency
rm -f $F /boot/dvbt/rx_last.json /boot/dvbt/rx_offset; radio_boot; start 000700FF 0006007F; sleep 1
t "rx: no narrow channels without them in the bitstream" 200 "0.333 not in j['capabilities']['bandwidths_mhz']" $RXP /api/status
t "tx: the same" 200 "not j['fpga']['narrow']" $TXP /api/tx/status
t "tx: DVB-T2 does not list them" 200 "j['t2_bandwidths_mhz'][0]==1" $TXP /api/tx/standard
t "rx: the same" 200 "j['t2_bandwidths_mhz'][0]==1" $RXP /api/standard
t "tx: 250 kHz refused" 400 "not j['ok']" $TXP /api/tx/standard '{"standard":"dvbt","bw_mhz":0.25}'
t "tx: 1 MHz has a clock of its own" 200 "j['fpga']['duplex_mhz']==[2,6]" $TXP /api/tx/status
stop; rm -f $F; radio_boot; start 000703FF 000600FF; sleep 1
t "rx: a bitstream without the shifts of 667 kHz" 200 "j['capabilities']['bandwidths_mhz'][:6]==[0.0625,0.125,0.25,0.333,0.5,1]" $RXP /api/status
t "tx: the same" 200 "j['fpga']['duplex_mhz']==[0.0625,0.125,0.25,0.333,0.5,2,6]" $TXP /api/tx/status
t "tx: 667 kHz refused" 400 "not j['ok']" $TXP /api/tx/standard '{"standard":"dvbt","bw_mhz":0.667}'
t "rx: 1 MHz" 200 "j['ok']" $RXP /api/config '{"freq_mhz":1265,"bw_mhz":1}'
is "rx: on its own clock, no CIC" "$(cat $IIO/in_voltage_sampling_frequency) $((0x$(ctrl 43C30000) >> 17 & 2047))" "3428571 0"
stop; rm -f $F; radio_boot; start 00070BFF 000601FF; sleep 1
t "tx: widths that leave the receiver 6 MHz" 200 "j['fpga']['duplex_mhz']==[0.0625,0.125,0.25,0.333,0.5,0.667,1,2,6]" $TXP /api/tx/status
t "tx: a width of the older firmware is refused" 400 "not j['ok']" $TXP /api/tx/standard '{"standard":"dvbt","bw_mhz":0.256}'
t "rx: 1 MHz on the clock of 6 MHz" 200 "j['ok']" $RXP /api/config '{"freq_mhz":1265,"bw_mhz":1}'
is "rx: its clock, ratio 2 and shift 4 in CTRL" "$(cat $IIO/in_voltage_sampling_frequency) $((0x$(ctrl 43C30000) >> 17 & 63)) $((0x$(ctrl 43C30000) >> 23 & 31))" "6857143 1 4"
t "rx: 1 MHz is not a narrow channel" 200 "j['bw_mhz']==1 and j['lo_offset_hz']==0" $RXP /api/status
t "rx: narrow channels listed" 200 "all(b in j['capabilities']['bandwidths_mhz'] for b in (0.0625,0.125,0.25,0.333,0.5,0.667))" $RXP /api/status
t "tx: the same" 200 "j['fpga']['narrow']" $TXP /api/tx/status
for b in 0.0625:47126 0.125:94251 0.25:188503 0.333:251337 0.5:377005 0.667:502674; do
    t "tx: ${b%:*} MHz" 200 "j['bw_mhz']==${b%:*}" $TXP /api/tx/standard "{\"standard\":\"dvbt\",\"bw_mhz\":${b%:*}}"
    t "tx: its rate" 200 "[m['muxrate_bps'] for m in j['modes'] if (m['modulation'],m['rate'])==('QPSK','1/2')]==[${b#*:}]" $TXP "/api/tx/modes?standard=dvbt&bw_mhz=${b%:*}&gi_sel=0"
done
t "tx: DVB-T2 lists the narrow channels" 200 "j['t2_bandwidths_mhz'][:7]==[0.0625,0.125,0.25,0.333,0.5,0.667,1]" $TXP /api/tx/standard
t "tx: capabilities list the narrow channels" 200 "all(x[:7]==[0.0625,0.125,0.25,0.333,0.5,0.667,1] for x in (j['bandwidths_mhz'],j['dvbt']['bandwidths_mhz'],j['dvbt2']['bandwidths_mhz'])) and 0.0625 in j['duplex']['free_bandwidths_mhz']" $TXP /api/tx/capabilities
for b in 0.0625:35657 0.125:71314 0.333:179294 0.5:268940 0.667:358587; do   # QPSK 1/2, the rates of fpga/dvbt/sim/run_t2_narrow.sh
    t "tx: DVB-T2 at ${b%:*} MHz" 200 "(j['standard'],j['bw_mhz'],j['muxrate_bps'])==('dvbt2',${b%:*},${b#*:})" $TXP /api/tx/standard "{\"standard\":\"dvbt2\",\"t2_modulation\":\"QPSK\",\"t2_rate\":\"1/2\",\"bw_mhz\":${b%:*}}"
done
t "tx: its modes" 200 "j['live'] and len(j['modes'])==32 and all(16<=m['data_symbols']<=30 for m in j['modes'])" $TXP "/api/tx/modes?standard=dvbt2&bw_mhz=0.0625&gi_sel=0"
t "tx: back to DVB-T" 200 "j['standard']=='dvbt'" $TXP /api/tx/standard '{"standard":"dvbt","bw_mhz":0.333}'
t "rx: DVB-T2 lists the narrow channels" 200 "j['t2_bandwidths_mhz'][:7]==[0.0625,0.125,0.25,0.333,0.5,0.667,1]" $RXP /api/standard
t "rx: capabilities list the narrow channels" 200 "all(x[:7]==[0.0625,0.125,0.25,0.333,0.5,0.667,1] for x in (j['bandwidths_mhz'],j['dvbt']['bandwidths_mhz'],j['dvbt2']['bandwidths_mhz']))" $RXP /api/capabilities
t "rx: DVB-T2 at 500 kHz" 200 "j['ok']" $RXP /api/config '{"freq_mhz":1265,"bw_mhz":0.5,"standard":"dvbt2"}'
sleep 0.5; is "rx: DVB-T2 bit and CIC ratio 4 in CTRL" "$((0x$(ctrl 43C30000) >> 16 & 1)) $((0x$(ctrl 43C30000) >> 17 & 63))" "1 3"
t "rx: back to DVB-T" 200 "j['ok']" $RXP /api/config '{"freq_mhz":1265,"bw_mhz":6,"standard":"dvbt"}'
t "rx: 333 kHz" 200 "j['bw_mhz']==0.333 and j['lo_offset_hz']==0" $RXP /api/config '{"freq_mhz":1265,"bw_mhz":0.333}'
is "rx: ratio 6 and shift 7 (4 bits more) in CTRL" "$((0x$(ctrl 43C30000) >> 17 & 63)) $((0x$(ctrl 43C30000) >> 23 & 31))" "5 7"
sleep 1.5; is "rx: without a signal the LO stays" "$(cat $LO)" 1265000000
poke 43C30008=1; n=0; seen=""   # gi_sync locked, the equalizer not
while [ $((n++)) -lt 40 ]; do l=$(cat $LO); case "$seen" in *"$l"*) ;; *) seen="$seen $l";; esac; [ "$l" -gt 1265015000 ] && { poke 43C30008=10003; break; }; sleep 0.1; done
is "rx: off frequency: looks on both sides in steps of 50 carriers" "$seen" " 1265000000 1265009301 1264990699 1265018601"
for n in 1 2 3 4 5 6 7 8 9 A; do poke 43C30024=$n; sleep 0.4; done   # packets arrive
sleep 4; t "rx: locked there, reports the tuned frequency" 200 "j['freq_hz']==1265000000 and j['lo_offset_hz']==18601 and j['cfo_hz']==18601" $RXP /api/status
is "rx: offset saved in ppm" "$(cat /boot/dvbt/rx_offset 2>&1)" 14.70
curl -s -d '{"freq_mhz":1265,"bw_mhz":6}' localhost:$RXP/api/config > /dev/null; is "rx: a wide channel has no LO offset" "$(cat $LO)" 1265000000
poke 43C30008=0; curl -s -d '{"freq_mhz":435.25,"bw_mhz":0.0625}' localhost:$RXP/api/config > /dev/null; is "rx: a narrow one starts at the saved offset" "$(cat $LO)" 435256400
sleep 4; stop; is "rx: the tuned frequency is saved, not the LO" "$(grep -o '"freq_hz":[0-9]*,"bw_mhz":[0-9.]*' $F)" '"freq_hz":435250000,"bw_mhz":0.0625'
sed -i 's/"bw_mhz":0.0625/"bw_mhz":0.064/' $F   # as an older firmware saved it
radio_boot; start 00070BFF 000601FF; sleep 1.5; tuned "rx: 64 kHz of an older firmware is 62.5 kHz after the restart" "435250000,0.0625,'dvbt'"
is "rx: with the offset" "$(cat $LO)" 435256398
stop

# The choice of the FPGA file (doc/dvbt2/hardware_decoder.md), without loading one
export DVBT_T2FPGA_BIN="$T/t2fpga" DVBT_T2FPGA_BIT="$T/be.bin.xz" DVBT_T2FPGA_ACTIVE="$T/t2fpga_active"
install -m 755 "$(dirname "$0")/../t2fpga/dvbt_t2fpga" "$DVBT_T2FPGA_BIN"
radio_boot; start 000700FF 0006007F; sleep 1.5
t "fpga: no file with the decoder in the image" 200 "not j['available'] and not j['enabled']" $TXP /api/admin/t2_decoder
t "fpga: refused without the file" 409 "not j['ok']" $TXP /api/admin/t2_decoder '{"enabled":true}'
echo x > "$DVBT_T2FPGA_BIT"
t "fpga: a missing value is refused" 400 "not j['ok']" $TXP /api/admin/t2_decoder '{"on":1}'
t "fpga: decoder chosen, restart needed" 200 "j['available'] and j['enabled'] and not j['active'] and j['restart_needed']" $TXP /api/admin/t2_decoder '{"enabled":true}'
[ -e /boot/dvbt/t2_decoder ] && echo "PASS fpga: switch file written" || { echo "FAIL fpga: no switch file"; fail=1; }
: > "$DVBT_T2FPGA_ACTIVE"
t "fpga: decoder loaded" 200 "j['active'] and not j['restart_needed']" $TXP /api/admin/t2_decoder
t "fpga: back to Maia" 200 "not j['enabled'] and j['restart_needed']" $TXP /api/admin/t2_decoder '{"enabled":false}'
[ ! -e /boot/dvbt/t2_decoder ] && echo "PASS fpga: switch file removed" || { echo "FAIL fpga: switch file left"; fail=1; }

# Settings of the spectrum service (doc/dvbt_spectrum_service.md)
S=/api/spectrum_service
t "spectrum: off by default" 200 "not j['enabled'] and j['low_mhz']==0 and j['markers']==[]" $RXP $S
t "spectrum: no start without a host" 400 "'host' in j['error']" $RXP $S '{"enabled":true}'
t "spectrum: band and markers" 200 "j['enabled'] and j['name']=='Site A' and j['high_mhz']==442 and [m['label'] for m in j['markers']]==['1L','PSRG.dmr'] and j['markers'][1]['color']=='#ff8800'" $RXP $S \
    '{"enabled":true,"name":"Site A","host":"192.0.2.7","low_mhz":432,"high_mhz":442,"markers":[{"label":"1L","freq_mhz":434.25},{"freq_mhz":440.8,"label":"PSRG.dmr","color":"#FF8800"}]}'
t "spectrum: one key alone" 200 "j['program_number']==7 and j['name']=='Site A' and len(j['markers'])==2 and j['enabled']" $RXP $S '{"program_number":7}'
for b in '{"low_mhz":442,"high_mhz":432}' '{"name":"a\"b"}' '{"markers":[{"label":"x"}]}' '{"pmt_pid":4001}' '{"host":"a;b"}' '{"fps":50}' 'x' '{"markers":[{"label":"x","freq_mhz":1'; do
    t "spectrum: refused $b" 400 "not j['ok']" $RXP $S "$b"
done
t "spectrum: refused requests changed nothing" 200 "j['program_number']==7 and j['high_mhz']==442 and len(j['markers'])==2" $RXP $S
stop; start 000700FF 0006007F
t "spectrum: kept over a restart" 200 "j['enabled'] and j['program_number']==7 and j['markers'][0]['freq_mhz']==434.25" $RXP $S
stop
[ $fail = 0 ] && echo "ALL PASS" || echo "FAILED"
exit $fail
