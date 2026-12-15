#!/bin/bash
# GET/POST /api/tx/standard (transmit daemon) and /api/standard (receive daemon), doc/dvbt_api_standard.md.
# Runs both daemons on a PC with a file in place of /dev/mem (devmem_shim.c). Needs root: /boot is replaced
# by an empty one for this script only (unshare). Use: make all && sudo test/api_standard.sh
[ -n "$API_STD_NS" ] || exec env API_STD_NS=1 unshare -m bash "$0" "$@"
cd "$(dirname "$0")/.." || exit 1
T=$(mktemp -d); TXP=18089; RXP=18088; fail=0
trap 'kill $TX $RX 2>/dev/null; wait 2>/dev/null; rm -rf "$T"' EXIT
mount --make-rprivate / && mount -t tmpfs none /boot && mkdir -p /boot/dvbt || exit 1
echo '{"pairing":false}' > /boot/dvbt/auth.json
${CC:-gcc} -shared -fPIC -O1 -o "$T/shim.so" test/devmem_shim.c -ldl || exit 1
export DEVMEM_FILE="$T/mem" DVBT_RX_STD_FILE=/boot/dvbt/rx_standard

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
    LD_PRELOAD="$T/shim.so" ./dvbt_rx_daemon -i - -o /dev/null -f 0x43C30000 -g 0 -r 1/2 -B 2 -w $RXP -W web \
        < <(while head -c 65536 /dev/zero; do sleep 0.02; done 2>/dev/null) > "$T/rx.log" 2>&1 & RX=$!   # no DMA on a PC: input without a signal
    for _ in $(seq 50); do curl -s -m 1 localhost:$TXP/api/tx/status > /dev/null && curl -s -m 1 localhost:$RXP/api/status > /dev/null && return; sleep 0.1; done
    echo "FAIL daemons did not start"; tail -n 8 "$T/tx.log"; tail -n 8 "$T/rx.log"; exit 1
}
stop() { kill $TX $RX; wait $TX $RX 2>/dev/null; }
# t NAME HTTP-CODE PYTHON-EXPRESSION-ON-j PORT PATH [BODY]
t() {
    local c; if [ -n "$6" ]; then c=$(curl -s -m 5 -o "$T/o" -w '%{http_code}' -d "$6" "localhost:$4$5"); else c=$(curl -s -m 5 -o "$T/o" -w '%{http_code}' "localhost:$4$5"); fi
    if [ "$c" = "$2" ] && python3 -c 'import json,sys; j=json.load(open(sys.argv[1])); sys.exit(0 if eval(sys.argv[2]) else 1)' "$T/o" "$3"
    then echo "PASS $1"; else echo "FAIL $1 (HTTP $c): $(head -c 300 "$T/o")"; fail=1; fi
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
t "tx: bad rate refused" 400 "j['code']=='bad_mode'" $TXP /api/tx/standard '{"standard":"dvbt","t2_modulation":"64QAM","t2_rate":"7/8"}'
t "tx: a refused request changed nothing" 200 "j['standard']=='dvbt2' and j['t2_modulation']=='QPSK' and j['t2_rate']=='3/5'" $TXP /api/tx/standard
t "tx: start with an unknown standard refused" 400 "j['code']=='bad_standard'" $TXP /api/tx/start '{"freq_mhz":1265,"standard":"x"}'
t "tx: DVB-T2 at 6 MHz refused" 409 "j['code']=='t2_bandwidth' and j['t2_bandwidths_mhz']==[1,1.7,2]" $TXP /api/tx/standard '{"standard":"dvbt2","bw_mhz":6}'
t "tx: start in DVB-T2 at 3 MHz refused" 409 "j['code']=='t2_bandwidth'" $TXP /api/tx/start '{"freq_mhz":1265,"bw_mhz":3}'
for b in 1 1.7 2; do t "tx: DVB-T2 at $b MHz" 200 "j['bw_mhz']==$b and j['standard']=='dvbt2'" $TXP /api/tx/standard "{\"standard\":\"dvbt2\",\"bw_mhz\":$b}"; done
t "tx: modes listed" 200 "j['supported'] and len(j['modes'])==24" $TXP "/api/tx/modes?standard=dvbt2&bw_mhz=2&gi_sel=0"
curl -s localhost:$RXP/api/status > "$T/before"
t "rx: starts in DVB-T, DVB-T2 offered" 200 "j['standard']=='dvbt' and j['t2_supported'] and j['standards']==['dvbt','dvbt2']" $RXP /api/standard
t "rx: to DVB-T2" 200 "j['standard']=='dvbt2'" $RXP /api/standard '{"standard":"dvbt2"}'
sleep 0.5
t "rx: tuning kept" 200 "j['standard']=='dvbt2' and all(j[k]==json.load(open('$T/before'))[k] for k in ('freq_hz','bw_hz','fs_hz','rf_port','gain_mode'))" $RXP /api/status
[ $((0x$(ctrl 43C30000) >> 16 & 1)) = 1 ] && echo "PASS rx: CTRL[16] set" || { echo "FAIL rx: CTRL $(ctrl 43C30000)"; fail=1; }
t "rx: unknown standard refused" 400 "j['code']=='bad_standard'" $RXP /api/standard '{"standard":"dvbs2"}'
curl -s -d '{"freq_mhz":435.25,"bw_mhz":null}' localhost:$RXP/api/config > /dev/null
t "rx: a bandwidth of null keeps the one in use" 200 "j['bw_mhz']==2" $RXP /api/status
t "rx: DVB-T2 at 6 MHz refused" 409 "j['code']=='t2_bandwidth'" $RXP /api/standard '{"standard":"dvbt2","bw_mhz":6}'
t "rx: config in DVB-T2 at 6 MHz refused" 409 "j['code']=='t2_bandwidth'" $RXP /api/config '{"freq_mhz":435.25,"bw_mhz":6}'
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
stop
[ $fail = 0 ] && echo "ALL PASS" || echo "FAILED"
exit $fail
