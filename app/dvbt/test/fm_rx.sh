#!/bin/bash
# FM and AM ATV reception: the decoder (src/dvbt_fmrx.h) with the signal of the transmitter's FPGA model, then the receive daemon
# with a file in place of the FPGA registers and the words of the front end at the speed of the radio on its input.
# Needs root (unshare), python3, curl and ffmpeg with ffprobe. Use: make dvbt_rx_daemon tb_fmrx tb_m2v fmtx_gen am_front && sudo test/fm_rx.sh
[ -n "$FM_RX_NS" ] || exec env FM_RX_NS=1 unshare -mn bash "$0" "$@"
cd "$(dirname "$0")/.." || exit 1
mount --make-rprivate / && mount -t tmpfs none /boot && mount -t tmpfs none /tmp || exit 1
python3 - <<'P' || exit 1
import fcntl, socket, struct
fcntl.ioctl(socket.socket(), 0x8914, struct.pack("16sh14x", b"lo", 1))
P
T=$(mktemp -d); P=18088; U=localhost:$P; fail=0; RX=
trap 'kill $RX 2>/dev/null; wait 2>/dev/null; rm -rf "$T"' EXIT
ok() { if [ "$1" = 0 ]; then echo "PASS $2"; else echo "FAIL $2"; fail=1; fi; }

echo "== decoder"
# 1.001 s is 30 NTSC pictures and 1 s is 25 PAL pictures: the words can be repeated without a step
./fmtx_gen -seconds 1.001 "$T/n" 2>/dev/null & ./fmtx_gen -pal -seconds 1 "$T/p" 2>/dev/null & ./fmtx_gen -dev 4e6 -sound 6e6 -seconds 1 "$T/d" 2>/dev/null &
./fmtx_gen -inv -seconds 1 "$T/i" 2>/dev/null & wait
d() { local n=$1; shift; ./tb_fmrx "$@" > "$T/l_$n" 2>&1; }
w="$T/n:ntsc -bars|$T/p:pal -bars|$T/n:ntsc_480 -bars -w 480|$T/p:pal_352 -bars -w 352|$T/d:4_MHz_sound_6.0 -bars -sound 6|$T/n:snr_15 -bars -snr 15|$T/n:snr_8 -bars -snr 8|$T/p:pal_snr_8 -bars -snr 8|$T/n:700_kHz_high -bars -off 700e3|$T/p:700_kHz_low -bars -off -700e3|$T/n:gap -bars -gap 0.3 0.5|$T/n:noise -nolock -snr -40|$T/n:words_ntsc -words $T/nw|$T/p:words_pal -words $T/pw|$T/n:words_noise -snr -40 -words $T/xw"
IFS='|' read -ra L <<< "$w"
for x in "${L[@]}"; do set -- $x; d "${x%% *}" 2>/dev/null; f=${1%%:*}; n=${1#*:}; shift; d "$n" "$f" "$@" & done; wait
for x in "${L[@]}"; do set -- $x; n=${1#*:}; case $n in words_*) continue;; esac; grep -q '^PASS' "$T/l_$n"; r=$?; ok $r "$n"; [ $r = 0 ] || cat "$T/l_$n"; done
./tb_fmrx -slips > "$T/slips"; ok $? "clicks of the sound carrier are taken out"; grep -q PASS "$T/slips" || cat "$T/slips"
for x in n p; do
    ./tb_fmrx "$T/${x}w" -packed > "$T/one" & ./tb_fmrx "$T/${x}w" -packed -mt > "$T/two"; wait
    [ -s "$T/one" ] && [ "$(sed 's/.*sum//' "$T/one")" = "$(sed 's/.*sum//' "$T/two")" ]; ok $? "two threads give the same pictures ($x)"
done
rm -f "$T/n" "$T/p" "$T/d" "$T/i"
echo "== AM ATV: transmitter model, noise, the filter of the radio chip, front end, decoder"
# twice as long as the pictures: the first half, where the PLL and the loops start, is left out of the words
./fmtx_gen -am -seconds 2.002 "$T/an" 2>/dev/null & ./fmtx_gen -dsb -seconds 1.001 "$T/ad" 2>/dev/null & ./fmtx_gen -am -pal -seconds 2 "$T/ap" 2>/dev/null & wait
a() { local n=$1 f=$2; shift 2; ./am_front "$T/$f" "$T/w_$n" "$@" > "$T/l_$n" && ./tb_fmrx "$T/w_$n" -packed -bars -w 480 >> "$T/l_$n" 2>&1; rm -f "$T/w_$n"; }
w="ntsc an|dsb ad|pal ap -pal|60_kHz_low an -off -60e3|30_kHz_high an -off 30e3|weak_in_the_ADC an -cn 40 -level 200|strong_in_the_ADC an -cn 40 -level 1500"
IFS='|' read -ra L <<< "$w"
for x in "${L[@]}"; do a $x & done; wait
for x in "${L[@]}"; do set -- $x; grep -q '^PASS' "$T/l_$1"; r=$?; ok $r "AM $1: $(head -n 1 "$T/l_$1")"; [ $r = 0 ] || cat "$T/l_$1"; done
./am_front "$T/an" "$T/aw" -off 5e3 -cn 40 -skip 1.001 > /dev/null & ./am_front "$T/ap" "$T/bw" -pal -off 5e3 -cn 40 -skip 1 > /dev/null & wait
rm -f "$T/an" "$T/ad" "$T/ap"

mkdir -p /boot/dvbt "$T/sys" || exit 1
echo '{"pairing":false}' > /boot/dvbt/auth.json
FF=$(command -v ffmpeg); [ -x /usr/bin/ffmpeg_remux ] || ln -s "$FF" /boot/dvbt/ffmpeg_remux
${CC:-gcc} -shared -fPIC -O1 -o "$T/shim.so" test/devmem_shim.c -ldl || exit 1
export DEVMEM_FILE="$T/mem" IIO_SYSFS="$T/sys" DVBT_CLAIM_FILE="$T/claim.json" DVBT_DEVNAME_OWN_FILE="$T/devname"
cat > "$T/words.py" <<'P'
# the words of the file named in FM_SIG, over and over, at 15.36 MS/s
import os, sys, time
d = {k: open(os.environ["FM_DIR"] + "/" + k + "w", "rb").read() for k in "npxab"}
t0 = time.monotonic(); n = 0; o = 0; was = ""
while True:
    k = open(os.environ["FM_DIR"] + "/sig").read().strip() or "x"
    if k != was: was = k; o = 0
    b = d[k][o:o + 262144]; o += 262144
    if o >= len(d[k]): o = 0
    try: os.write(1, b) if len(b) <= 0 else sys.stdout.buffer.write(b)
    except BrokenPipeError: sys.exit(0)
    n += len(b); w = t0 + n / 61.44e6 - time.monotonic()
    if w > 0: time.sleep(w)
P
echo x > "$T/sig"
word() { od -An -tx4 -j $(($1)) -N 4 "$T/mem" | tr -d ' '; }
poke() { python3 - "$T/mem" "$@" <<'P'
import struct, sys
with open(sys.argv[1], "r+b") as f:
    for a in sys.argv[2:]:
        o, v = (int(x, 16) for x in a.split("=")); f.seek(o); f.write(struct.pack("<I", v))
P
}
st() { curl -s -m 5 $U/api/status | python3 -c 'import json,sys; j=json.load(sys.stdin); f=j["fm"]; sys.exit(0 if eval(sys.argv[1]) else 1)' "$1" 2> /dev/null; }
until_st() { for _ in $(seq $(($2 * 10))); do st "$1" && return 0; sleep 0.1; done; return 1; }
t() {   # NAME HTTP-CODE PYTHON-EXPRESSION-ON-j PATH [BODY]
    local c; if [ -n "$5" ]; then c=$(curl -s -m 5 -o "$T/o" -w '%{http_code}' -d "$5" "$U$4"); else c=$(curl -s -m 5 -o "$T/o" -w '%{http_code}' "$U$4"); fi
    [ "$c" = "$2" ] && python3 -c 'import json,sys; j=json.load(open(sys.argv[1])); f=j.get("fm"); sys.exit(0 if eval(sys.argv[2]) else 1)' "$T/o" "$3"
    local r=$?; ok $r "$1"; [ $r = 0 ] || { echo "  HTTP $c"; head -c 900 "$T/o"; echo; }
}
radio() { echo 6857143 > "$T/sys/in_voltage_sampling_frequency"; echo 6857143 > "$T/sys/out_voltage_sampling_frequency"; echo 6500000 > "$T/sys/in_voltage_rf_bandwidth"
    echo 1265000000 > "$T/sys/out_altvoltage0_RX_LO_frequency"; echo 1 > "$T/sys/out_altvoltage1_TX_LO_powerdown"; echo slow_attack > "$T/sys/in_voltage0_gain_control_mode"; }
start() {
    FM_DIR="$T" python3 "$T/words.py" 2>/dev/null | LD_PRELOAD="$T/shim.so" ./dvbt_rx_daemon -i - -o /dev/null -f 0x43C30000 -g 0 -r 1/2 -w $P -W web > "$T/rx.log" 2>&1 & RX=$!
    for _ in $(seq 50); do curl -s -m 1 $U/api/status > /dev/null && return; sleep 0.1; done
    echo "FAIL the daemon did not start"; tail -n 8 "$T/rx.log"; exit 1
}
stop() { kill $RX; wait 2>/dev/null; }
stream() {   # SECONDS: what a client gets
    curl -s -m $1 $U/stream.ts > "$T/ts"
    ffprobe -v error -count_packets -show_entries stream=codec_name,width,height,r_frame_rate,nb_read_packets,sample_rate,start_time -of json "$T/ts" > "$T/pr"
    ffmpeg -v error -nostdin -i "$T/ts" -map 0:a -f s16le -ac 1 -ar 48000 "$T/a" -map 0:v -frames:v 1 -ss 0.5 -f rawvideo -pix_fmt yuv420p "$T/v" -y 2> "$T/fferr"
}
pr() { python3 - "$T" "$1" <<'P'
import json, sys, struct, math
T = sys.argv[1]; s = json.load(open(T + "/pr"))["streams"]
v = [x for x in s if x["codec_name"] == "mpeg2video"][0]; a = [x for x in s if x["codec_name"] == "mp2"][0]; n = int(v["nb_read_packets"])
d = open(T + "/a", "rb").read(); p = struct.unpack("<%dh" % (len(d) // 2), d)[4800:52800]
q = sum(x * x for x in p) or 1; c = sum(x * math.cos(2 * math.pi * i / 48) for i, x in enumerate(p)); z = sum(x * math.sin(2 * math.pi * i / 48) for i, x in enumerate(p))
tone = 2 * (c * c + z * z) / len(p) / q if p else 0
y = open(T + "/v", "rb").read(); w, h = v["width"], v["height"]
bars = [y[h // 6 * w + (2 * k + 1) * w // 16] for k in range(8)] if len(y) >= w * h else []
drop = len(bars) == 8 and all(bars[i] > bars[i + 1] + 5 for i in range(7))
ok = eval(sys.argv[2])
if not ok: print("  ", v, a, n, "tone %.3f" % tone, bars)
sys.exit(0 if ok else 1)
P
}
whole() { python3 - "$T/ts" <<'P'
import sys
d = open(sys.argv[1], "rb").read(); cc = {}; bad = 0; pcr = []; o = d.find(b"\x47")
for i in range(o, len(d) - 187, 188):
    p = d[i:i + 188]; pid = (p[1] & 31) << 8 | p[2]
    if p[0] != 0x47: bad += 1; continue
    if pid in cc and p[3] & 15 != (cc[pid] + 1) % 16: bad += 1
    cc[pid] = p[3] & 15
    if p[3] & 32 and p[4] and p[5] & 16: pcr.append((p[6] << 25 | p[7] << 17 | p[8] << 9 | p[9] << 1 | p[10] >> 7) / 9e4)
k = [i for i in range(o, len(d) - 187, 188) if d[i + 1] & 31 == 0 and d[i + 2] == 0]      # whole pictures from table to table
open(sys.argv[1] + "2", "wb").write(d[k[0]:k[-1]])
gap = max(b - a for a, b in zip(pcr, pcr[1:])); back = min(b - a for a, b in zip(pcr, pcr[1:]))
if bad or gap > 0.045 or back <= 0: print("  ", bad, "bad packets, clock steps", back, gap); sys.exit(1)
P
}

# the addresses as the FPGA source documents them, not as the daemon believes them to be
reg() { printf '%X' $((0x43C50000 + $(grep -oE "0x[0-9A-F]+ $1 " ../../fpga/dvbt/rtl/fmatv_rx_axi.v | head -n 1 | cut -d' ' -f1))); }
CTL=$(reg CTRL); MAG=$(reg MAGIC); VER=$(reg VERSION); NCO=$(reg NCO_INC)

echo "== the MPEG-2 coder: what ffmpeg decodes is the picture"
for s in "720x480 8000 30" "480x480 6000 30" "352x576 4000 28" "720x576 8000 30"; do
    set -- $s; w=${1%x*} h=${1#*x}
    ffmpeg -v error -nostdin -f lavfi -i "testsrc2=size=$1:rate=25" -frames:v 40 -pix_fmt yuv420p -f rawvideo "$T/m.yuv" -y
    ./tb_m2v "$T/m.yuv" $w $h $2 "$T/m.m2v" > "$T/m.txt"
    ffmpeg -v error -nostdin -f mpegvideo -i "$T/m.m2v" -f rawvideo -pix_fmt yuv420p "$T/m2.yuv" -y 2> "$T/m.err"
    python3 - "$T/m.yuv" "$T/m2.yuv" $3 "$T/m.err" <<'P'
import sys, math
a, b = (open(f, "rb").read() for f in sys.argv[1:3])
e = sum((x - y) ** 2 for x, y in zip(a[-600000:], b[-600000:])) / 600000; p = 10 * math.log10(65025 / max(e, 1e-9))
print("  %.1f dB" % p); sys.exit(0 if len(a) == len(b) and p > float(sys.argv[3]) and not open(sys.argv[4]).read() else 1)
P
    ok $? "$1 $(cat "$T/m.txt")"
done

echo "== a bitstream without the front end"
rm -f "$T/mem"; truncate -s 2G "$T/mem"; poke 43C30004=44564254 43C30020=000700FF; radio
export NO_SLAVE=43C40000; start; sleep 0.5
t "an old one: the transmit core is not looked for" 200 "not j['fm_supported']" /api/standard; stop
export NO_SLAVE=43C50000; poke 43C30020=00070AFF 43C40004=44565458 43C40024=000601FF; start; sleep 0.5      # NO_SLAVE: reading there ends the daemon
t "not offered" 200 "j['standards']==['dvbt','dvbt2'] and not j['fm_supported'] and j['fm_bandwidths_mhz']==[]" /api/standard
t "refused" 409 "j['code']=='fm_unsupported'" /api/standard '{"standard":"fmatv"}'
t "refused with a frequency" 409 "j['code']=='fm_unsupported'" /api/config '{"freq_mhz":1280,"standard":"fmatv"}'
stop; unset NO_SLAVE

echo "== with it"
poke 43C40024=000603FF $MAG=464D5456 $VER=00010001 $CTL=0000001F 43C30000=0; radio; echo n > "$T/sig"; start
[ "$(word 0x$CTL)" = 00000000 ]; ok $? "the front end is off at the start"
[ $((0x$(word 0x43C30000) & 1)) = 1 ]; ok $? "the DVB core is on"
t "offered" 200 "j['standards'][-1]=='fmatv' and j['fm_supported'] and j['fm_bandwidths_mhz']==[17,10] and j['standard']=='dvbt'" /api/standard
t "AM ATV is not offered" 200 "'amatv' not in j['standards'] and not j['am_supported'] and not j['am']['supported']" /api/standard
t "AM ATV is refused" 409 "j['code']=='am_unsupported'" /api/standard '{"standard":"amatv"}'
t "AM ATV is refused with a frequency" 409 "j['code']=='am_unsupported'" /api/config '{"freq_mhz":1280,"standard":"amatv"}'
t "selected" 200 "j['standard']=='fmatv' and j['bw_mhz']==17 and f['line_standard']=='auto' and f['sound_mhz']==6.5" /api/standard '{"standard":"fmatv"}'
until_st "f['locked'] and j['ts_locked'] and f['width']==480" 10; ok $? "480 wide by itself"
t "720 on request" 200 "f['picture_width']==720" /api/standard '{"standard":"fmatv","fm_picture_width":720}'
until_st "f['locked'] and j['ts_locked'] and f['width']==720" 10; ok $? "NTSC picture found"
[ "$(cat "$T/sys/in_voltage_sampling_frequency") $(cat "$T/sys/in_voltage_rf_bandwidth")" = "30720000 17000000" ]; ok $? "radio at 30.72 MS/s, 17 MHz"
[ "$(word 0x43C30000) $(word 0x$CTL) $(word 0x$NCO)" = "00000000 00000001 362aaaab" ]; ok $? "DVB core off, front end on, sound at 6.5 MHz"
stream 6; pr "n >= 150 and (v['width'], v['height'], v['r_frame_rate']) == (720, 480, '30000/1001')"; ok $? "stream: MPEG-2 720x480, 30 pictures a second"
pr "tone > 0.9 and a['sample_rate'] == '48000'"; ok $? "stream: the 1 kHz tone"
whole; ok $? "stream: no packet missing, steady clock"
ffmpeg -v error -nostdin -i "$T/ts2" -f null - 2>&1 | head -n 3 > "$T/dec"; [ ! -s "$T/dec" ]; ok $? "stream: decodes without errors"; cat "$T/dec"
pr "drop"; ok $? "stream: the bars from light to dark"
pr "abs(float(v['start_time']) - float(a['start_time'])) < 0.3"; ok $? "stream: sound and picture begin together"
t "status" 200 "j['standard']=='fmatv' and f['received_standard']=='ntsc' and f['colour'] and abs(f['cfo_hz'])<150e3 and 7.4<f['deviation_mhz']<8.4 and f['snr_db']>25 and j['locks']['stage']=='ts' and j['bw_mhz']==17 and 5<j['ts_mbps']<12 and j['video_codec'] != 'unknown'" /api/status
echo p > "$T/sig"
until_st "f['received_standard']=='pal' and j['ts_locked'] and f['height']==576" 10; ok $? "PAL found by itself"
stream 4; pr "n >= 80 and (v['height'], v['r_frame_rate']) == (576, '25/1') and tone > 0.9 and drop"; ok $? "stream: PAL"
echo x > "$T/sig"; until_st "not j['ts_locked'] and not f['locked']" 6; ok $? "signal gone: no lock"
sleep 2; st "not j['ts_locked'] and not f['locked']"; ok $? "noise is not taken for a signal"
echo n > "$T/sig"; until_st "f['received_standard']=='ntsc' and j['ts_locked']" 10; ok $? "and back"
t "settings refused" 400 "j['code']=='bad_fm_setting'" /api/standard '{"standard":"fmatv","fm_sound_mhz":5}'
t "width refused" 400 "j['code']=='bad_bandwidth'" /api/standard '{"standard":"fmatv","bw_mhz":6}'
t "settings taken" 200 "f['line_standard']=='ntsc' and f['sound_mhz']==6 and f['polarity']=='inverted' and f['picture_width']==480 and j['bw_mhz']==10" /api/standard '{"standard":"fmatv","bw_mhz":10,"fm_line_standard":"ntsc","fm_sound_mhz":6.0,"fm_polarity":"inverted","fm_picture_width":480}'
until_st "f['width']==480 and j['ts_locked']" 10; ok $? "pictures 480 wide"
[ "$(cat "$T/sys/in_voltage_rf_bandwidth") $(word 0x$CTL) $(word 0x$NCO)" = "10000000 00000003 32000000" ]; ok $? "10 MHz filter, inverted, sound at 6 MHz"
t "a frequency alone keeps FM ATV" 200 "j['standard']=='fmatv' and j['freq_hz']==1280000000 and j['bw_mhz']==10" /api/config '{"freq_mhz":1280}'
until_st "j['ts_locked']" 10
echo 0 > "$T/sys/out_altvoltage1_TX_LO_powerdown"
until_st "not f['locked'] and not j['ts_locked'] and 'pauses' in f['note']" 5; ok $? "pauses while this board transmits"
sleep 1; st "f['decoder_cpu_pct'] < 15 and f['encoder_cpu_pct'] < 5"; ok $? "and leaves the processor to the transmitter"
echo 1 > "$T/sys/out_altvoltage1_TX_LO_powerdown"
until_st "f['locked'] and j['ts_locked'] and f['note'] == ''" 10; ok $? "goes on afterwards"
sleep 3.5; stop
start
until_st "j['standard']=='fmatv' and j['bw_mhz']==10 and f['line_standard']=='ntsc' and f['sound_mhz']==6 and f['picture_width']==480 and j['freq_hz']==1280000000 and j['ts_locked']" 10; ok $? "all of it kept over a restart"
echo 6857143 > "$T/sys/in_voltage_sampling_frequency"; echo 0 > "$T/sys/out_altvoltage1_TX_LO_powerdown"
until_st "'transmitter' in f['note']" 5; ok $? "says so when the transmitter has taken the clock"
echo 30720000 > "$T/sys/in_voltage_sampling_frequency"
t "transmitter on the air at this clock: DVB has to wait" 409 "j['code']=='tx_active'" /api/standard '{"standard":"dvbt"}'
echo 1 > "$T/sys/out_altvoltage1_TX_LO_powerdown"
t "back to DVB-T, with the width of before" 200 "j['standard']=='dvbt' and j['bw_mhz']==6" /api/standard '{"standard":"dvbt"}'
sleep 1; [ "$(word 0x$CTL)" = 00000000 ] && [ $((0x$(word 0x43C30000) & 1)) = 1 ]; ok $? "front end off, DVB core on"
[ "$(cat "$T/sys/in_voltage_sampling_frequency")" = 6857143 ]; ok $? "the clock of DVB"
t "to FM ATV with a frequency" 200 "j['standard']=='fmatv' and j['bw_mhz']==17 and f['sound_mhz']==6.5" /api/config '{"freq_mhz":1290,"standard":"fmatv","bw_mhz":2,"fm_line_standard":"auto","fm_sound_mhz":6.5,"fm_polarity":"normal","fm_picture_width":0}'
until_st "j['ts_locked']" 10; ok $? "received"
t "to DVB-T2" 200 "j['standard']=='dvbt2' and j['bw_mhz']==6" /api/standard '{"standard":"dvbt2"}'
sleep 1; [ $((0x$(word 0x43C30000) >> 16 & 1)) = 1 ]; ok $? "DVB-T2 core on"
pgrep -f 'f s16le' > /dev/null; [ $? = 1 ]; ok $? "no ffmpeg left behind"
stop

echo "== AM ATV in the daemon"
rm -f /boot/dvbt/rx_*; poke $VER=00010002 $CTL=0 43C30000=0; radio; Y="$T/sys"; echo 0 > "$Y/in_voltage_filter_fir_en"; echo 0 > "$Y/out_voltage_filter_fir_en"; rm -f "$Y/filter_fir_config"
echo a > "$T/sig"; start
t "offered" 200 "j['standards'][-1]=='amatv' and j['am_supported'] and j['standard']=='dvbt' and j['am']['line_standard']=='ntsc' and j['am']['sound_mhz']==4.5" /api/standard
t "selected" 200 "j['standard']=='amatv' and j['bw_mhz']==9" /api/standard '{"standard":"amatv"}'
until_st "j['am']['locked'] and j['ts_locked']" 10; ok $? "NTSC picture found"
[ "$(cat "$Y/in_voltage_sampling_frequency") $(cat "$Y/in_voltage_rf_bandwidth") $(cat "$Y/out_altvoltage0_RX_LO_frequency")" = "15360000 9000000 1267750000" ]; ok $? "radio at 15.36 MS/s, 2.75 MHz above the picture carrier"
[ "$(cat "$Y/in_voltage_filter_fir_en") $(head -n 1 "$Y/filter_fir_config") $(wc -l < "$Y/filter_fir_config")" = "1 RX 3 GAIN 0 DEC 1 65" ]; ok $? "the filter of 64 taps is in the radio chip"
[ "$(word 0x43C30000) $(word 0x$CTL) $(word 0x$NCO)" = "00000000 00000043 4b000000" ]; ok $? "front end: AM, NTSC, sound at 4.5 MHz"
stream 5; pr "n >= 110 and (v['width'], v['height'], v['r_frame_rate']) == (480, 480, '30000/1001')"; ok $? "stream: MPEG-2 480x480, 30 pictures a second"
pr "tone > 0.9"; ok $? "stream: the 1 kHz tone"; pr "drop"; ok $? "stream: the bars from light to dark"; whole; ok $? "stream: no packet missing, steady clock"
t "status" 200 "j['standard']=='amatv' and j['freq_hz']==1265000000 and j['am']['received_standard']=='ntsc' and j['am']['colour'] and j['am']['snr_db']>20 and not f['active'] and not f['locked'] and j['locks']['stage']=='ts' and j['bw_mhz']==9" /api/status
[ "$(curl -s $U/api/status | wc -c)" -lt 8500 ]; ok $? "the status has room ($(curl -s $U/api/status | wc -c) bytes)"
t "another frequency" 200 "j['standard']=='amatv' and j['freq_hz']==1280000000" /api/config '{"freq_mhz":1280}'
[ "$(cat "$Y/out_altvoltage0_RX_LO_frequency") $(cat "$Y/in_voltage_filter_fir_en")" = "1282750000 1" ]; ok $? "the radio follows, with the filter"
echo b > "$T/sig"
t "PAL" 200 "j['am']['line_standard']=='pal' and j['am']['sound_mhz']==5.5 and j['bw_mhz']==9" /api/standard '{"standard":"amatv","am_line_standard":"pal","bw_mhz":6}'
until_st "j['am']['received_standard']=='pal' and j['ts_locked'] and j['am']['height']==576" 10; ok $? "PAL picture found"
[ "$(word 0x$CTL) $(word 0x$NCO)" = "000000c3 5baaaaab" ]; ok $? "front end: PAL filter, sound at 5.5 MHz"
stream 4; pr "n >= 80 and v['height'] == 576 and tone > 0.9 and drop"; ok $? "stream: PAL"
for b in '"am_line_standard":"auto"' '"am_sound":"yes"' '"am_picture_width":100'; do t "refused: $b" 400 "j['code']=='bad_am_setting'" /api/standard "{\"standard\":\"amatv\",$b}"; done
echo 0 > "$Y/out_altvoltage1_TX_LO_powerdown"; until_st "not j['am']['locked'] and 'pauses' in j['am']['note'] and f['note']==''" 5; ok $? "pauses while this board transmits"
echo 0 > "$Y/in_voltage_filter_fir_en"; sleep 1.5; [ "$(cat "$Y/in_voltage_filter_fir_en")" = 0 ]; ok $? "leaves the radio alone meanwhile"
echo 1 > "$Y/out_altvoltage1_TX_LO_powerdown"; until_st "j['am']['locked'] and j['ts_locked']" 10; ok $? "goes on afterwards"
[ "$(cat "$Y/in_voltage_filter_fir_en")" = 1 ]; ok $? "with the filter that the transmitter had switched off"
sleep 3.5; stop; radio; echo 0 > "$Y/in_voltage_filter_fir_en"; start
until_st "j['standard']=='amatv' and j['am']['line_standard']=='pal' and j['freq_hz']==1280000000 and j['ts_locked']" 10; ok $? "kept over a restart"
[ "$(cat "$Y/out_altvoltage0_RX_LO_frequency") $(cat "$Y/in_voltage_filter_fir_en")" = "1282750000 1" ]; ok $? "the radio too"
echo n > "$T/sig"
t "to FM ATV" 200 "j['standard']=='fmatv' and j['bw_mhz']==17" /api/standard '{"standard":"fmatv"}'
until_st "f['locked'] and j['ts_locked'] and not j['am']['active']" 10; ok $? "received"
[ "$(cat "$Y/in_voltage_sampling_frequency") $(cat "$Y/out_altvoltage0_RX_LO_frequency") $(cat "$Y/in_voltage_filter_fir_en") $(word 0x$CTL)" = "30720000 1280000000 0 00000001" ]; ok $? "on the frequency itself, without the filter"
t "to AM ATV with a frequency" 200 "j['standard']=='amatv' and j['freq_hz']==1290000000" /api/config '{"freq_mhz":1290,"standard":"amatv","am_line_standard":"ntsc"}'
echo a > "$T/sig"; until_st "j['am']['locked'] and j['ts_locked']" 10; ok $? "received"
t "back to DVB-T, with the width of before" 200 "j['standard']=='dvbt' and j['bw_mhz']==6" /api/standard '{"standard":"dvbt"}'
sleep 1; [ "$(cat "$Y/in_voltage_sampling_frequency") $(cat "$Y/out_altvoltage0_RX_LO_frequency") $(cat "$Y/in_voltage_filter_fir_en") $(word 0x$CTL)" = "6857143 1290000000 0 00000000" ]; ok $? "the radio and the front end as before"
t "a tab or a new line after the colon" 200 "j['am']['line_standard']=='pal' and not j['am']['sound']" /api/standard $'{"standard":"amatv","am_line_standard":\t"pal","am_sound":\n false}'
stop
if [ $fail = 0 ]; then echo "ALL PASS"; else tail -n 30 "$T/rx.log"; fi
exit $fail
