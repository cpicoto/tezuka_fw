#!/bin/bash
# Makes and checks the DVB-T2 bench signals (doc/dvbt2/bench_regression.md). Sends nothing.
#   CALL=N0CALL ./make_signals.sh OUTDIR [SECONDS]      Linux or WSL: GNU Radio 3.10, ffmpeg, g++
# OUTDIR gets six .cs16 files (gr8k, gr2k, our2k at 6 and 1.7 MHz) and the .ts each one carries.
# Run from a clean state: exits non-zero when a 2K file does not decode back to its own .ts.
set -eo pipefail
: "${CALL:?set CALL to your station call sign, it goes in the picture and the service name}"
OUT=${1:?usage: CALL=... make_signals.sh OUTDIR [SECONDS]}; SEC=${2:-20}
H=$(cd "$(dirname "$0")" && pwd); R=$(cd "$H/../.." && pwd); G=$R/fpga/dvbt/sim/grdtv; A=$R/app
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd); W=$(mktemp -d); trap 'rm -rf "$W"' EXIT; cd "$W"
I="-I $A/dvbt/src -I $A/zynqrx/include -I $A/zynqrx/src"
Z="$A/zynqrx/src/t2fec.cpp $A/zynqrx/src/t2fec_tables.cpp $A/zynqrx/src/ldpc.cpp"
g++ -std=c++20 -O3 $I "$G/t2_tx_model.cpp" "$A/dvbt/src/dvbt2_tx.cpp" $Z -o txm -lpthread
g++ -std=c++20 -O3 $I "$G/t2_rx_model.cpp" "$A/dvbt/src/dvbt2_rx.cpp" $Z -o rxm -lpthread

# frames (even: two T2 frames make a superframe) and the exact transport stream rate of a mode
plan() { python3 - "$@" <<'P'
import sys
from fractions import Fraction as F
bw, kind, ns, fb, sec = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5])
fs = F(48000000, 7) if bw == '6' else F(131000000, 71)
if kind == '8k':    # 64-QAM 3/5, 64800-bit frames, high efficiency mode (no sync bytes sent)
    n, bits = 2048 + (2 + ns) * 8704, F(fb * (38688 - 80) * 188, 187)
else:               # QPSK 2/3, 16200-bit frames, normal mode
    n, bits = 2048 + (8 + ns) * 2112, F(fb * (10632 - 80))
print(int(F(sec) * fs / n) // 2 * 2, round(bits * fs / n))
P
}
ts() {  # file rate label service
  local v=$(( $2 * 80 / 100 - 140000 )); [ $v -gt 4000000 ] && v=4000000
  ffmpeg -nostdin -y -v error -f lavfi -i "smptehdbars=s=720x480:r=30000/1001" -f lavfi -i "sine=f=1000:r=48000" -t $((SEC + 3)) \
    -vf "drawtext=text='$3':fontsize=44:fontcolor=white:box=1:boxcolor=black:x=(w-tw)/2:y=160,drawtext=text='%{n}':fontsize=44:fontcolor=white:box=1:boxcolor=black:x=(w-tw)/2:y=240" \
    -c:v libx264 -profile:v main -pix_fmt yuv420p -preset medium -g 15 -bf 0 -b:v $v -maxrate $v -bufsize $v \
    -c:a mp2 -b:a 96k -af volume=0.1 -metadata service_name="$4" -metadata service_provider="$CALL" \
    -f mpegts -muxrate "$2" -pat_period 0.1 -sdt_period 0.5 -pcr_period 20 "$1"
}
for bw in 6 1.7; do
  if [ $bw = 6 ]; then n8=59 b8=36 n2=198 b2=39; else n8=47 b8=28 n2=46 b2=9; fi
  read -r fr rate < <(plan $bw 8k $n8 $b8 "$SEC"); echo "gr8k_$bw: $fr T2 frames, $rate bit/s"
  ts "gr8k_$bw.ts" "$rate" "$CALL  8K reference  $bw MHz" "REF 8K"
  python3 "$H/gr8k.py" "gr8k_$bw.ts" "gr8k_$bw.cf32" $bw $n8 $b8 "$fr"
  read -r fr rate < <(plan $bw 2k $n2 $b2 "$SEC"); echo "gr2k_$bw, our2k_$bw: $fr T2 frames, $rate bit/s"
  ts "gr2k_$bw.ts" "$rate" "$CALL  2K GNU Radio  $bw MHz" "REF 2K"
  ts "our2k_$bw.ts" "$rate" "$CALL  2K tezuka  $bw MHz" "TEZUKA 2K"
  python3 "$G/grdtv_t2_tx.py" "gr2k_$bw.cf32" --ts "gr2k_$bw.ts" --rate 2/3 --symbols $n2 --bw $bw --frames "$fr"
  ./txm "our2k_$bw.ts" "our2k_$bw.cf32" --mod 0 --rate 2 --symbols $n2 --blocks $b2 --frames "$fr" --freq 435250000 > /dev/null
  # our encoder on GNU Radio's input, with its signalling values: must give the same signal
  ./txm "gr2k_$bw.ts" "cmp_$bw.cf32" --mod 0 --rate 2 --symbols $n2 --blocks $b2 --frames 8 > /dev/null
done
python3 "$H/check_signals.py" "$W" "$OUT"
for n in gr2k_6 gr2k_1.7 our2k_6 our2k_1.7; do
  echo "decode $n"; ./rxm "$OUT/$n.cs16" --cs16 --track --quiet --ref $n.ts | tail -1
done
cp -- *.ts "$OUT"; cp rxm "$OUT/t2_rx_model"; echo "all signals made and checked: $OUT"
