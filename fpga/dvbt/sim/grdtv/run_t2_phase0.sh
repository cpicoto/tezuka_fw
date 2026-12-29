#!/usr/bin/env bash
# DVB-T2, phase T0 (doc/dvbt2/implementation_plan.md): the gr-dtv reference transmitter and the
# checks of our transmit chain against it: the FEC library of app/zynqrx and the frame builder
# of app/dvbt/src/dvbt2_frame.h. Linux/WSL with GNU Radio 3.10 (gr-dtv), g++ and python3 +
# numpy. Nothing here touches a board.
#
#   1. grdtv_t2_tx.py for every constellation and code rate of 16k frames (2K, GI 1/32, PP4,
#      6 MHz, 60 data symbols), with stage dumps
#   2. t2_fec_check on each dump: mode adaptation, BB scrambler, BCH, LDPC, bit interleaver,
#      mapper and cell interleaver equal gr-dtv's; then noise is added and the library's
#      receive direction must return every BB frame
#   3. t2_frame_check on each dump: L1-pre, L1-post, frame mapper, frequency interleaver,
#      pilots, guard interval and P1 equal gr-dtv's (cells equal, samples to 1e-5)
#   4. t2_tx_check on each dump: the whole software chain of app/dvbt/src/dvbt2_tx.h, from the
#      transport stream bytes to the frequency-interleaved cells, equals gr-dtv's
#   5. t2_rx_model on gr-dtv's transmitted samples: our reference receiver (FFT and pilots in
#      the tool, L1 and PLP decoding in app/dvbt/src/dvbt2_rx.h) reads the whole mode from the
#      L1 signalling and returns the transport stream gr-dtv was given, clean and with white
#      noise 2 dB above the level of step 2
#   6. the same with rotated constellations, with the time interleaver on, with the plan's
#      200-symbol frame, the other guard interval / pilot pattern pairs of 2K, and the other
#      L1-post constellations
#
#   7. t2_tx_model into t2_rx_model, without GNU Radio: our transmitter's samples through our
#      receiver for the L1 options gr-dtv does not make (T2 version 1.2.1 and 1.3.1, scrambled
#      L1-post, a superframe of 5 frames). This only shows the two agree with each other.
#   8. t2_mod_check into t2_rx_model: the modulator of the transmit daemon
#      (app/dvbt/src/dvbt2_mod.h), fed packet by packet with the frame it picks itself for a
#      bandwidth; its DMA words are read as the FPGA core reads them and decoded.
#   9. t2_rx_model --track on our transmitter's samples made to look like captures
#      (t2_impair.py): frequency offsets up to 12 carrier spacings, sample clocks up to 30 ppm
#      off, other levels, noise, 16-bit samples. The same file without --track must not decode.
#
#   fpga/dvbt/sim/grdtv/run_t2_phase0.sh [quick]     (work files in ${TMPDIR:-/tmp}/dvbt_t2_phase0)
# "quick" runs code rates 1/2 and 2/3 only.
set -uo pipefail
G="$(cd "$(dirname "$0")" && pwd)"               # fpga/dvbt/sim/grdtv
TOP="$(cd "$G/../../../.." && pwd)"
T="${TMPDIR:-/tmp}/dvbt_t2_phase0"; mkdir -p "$T/res"; rm -f "$T"/res/*
JOBS="${JOBS:-8}"
export PYTHONWARNINGS=ignore

Z="$TOP/app/zynqrx"
g++ -std=c++20 -O3 -march=native -I "$Z/include" -I "$Z/src" "$G/t2_fec_check.cpp" "$Z/src/t2fec.cpp" \
  "$Z/src/t2fec_tables.cpp" "$Z/src/ldpc.cpp" -lpthread -o "$T/t2_fec_check" >"$T/build.log" 2>&1 \
  || { echo "FAIL  build t2_fec_check (see $T/build.log)"; exit 1; }
g++ -std=c++17 -O2 -Wall -Wextra -I "$TOP/app/dvbt/src" "$G/t2_frame_check.cpp" -o "$T/t2_frame_check" >>"$T/build.log" 2>&1 \
  || { echo "FAIL  build t2_frame_check (see $T/build.log)"; exit 1; }
g++ -std=c++20 -O3 -march=native -I "$TOP/app/dvbt/src" -I "$Z/include" -I "$Z/src" "$G/t2_tx_check.cpp" \
  "$TOP/app/dvbt/src/dvbt2_tx.cpp" "$Z/src/t2fec.cpp" "$Z/src/t2fec_tables.cpp" "$Z/src/ldpc.cpp" -lpthread \
  -o "$T/t2_tx_check" >>"$T/build.log" 2>&1 \
  || { echo "FAIL  build t2_tx_check (see $T/build.log)"; exit 1; }
g++ -std=c++20 -O3 -march=native -I "$TOP/app/dvbt/src" -I "$Z/include" -I "$Z/src" "$G/t2_rx_model.cpp" \
  "$TOP/app/dvbt/src/dvbt2_rx.cpp" "$Z/src/t2fec.cpp" "$Z/src/t2fec_tables.cpp" "$Z/src/ldpc.cpp" -lpthread \
  -o "$T/t2_rx_model" >>"$T/build.log" 2>&1 \
  || { echo "FAIL  build t2_rx_model (see $T/build.log)"; exit 1; }
g++ -std=c++20 -O3 -march=native -I "$TOP/app/dvbt/src" -I "$Z/include" -I "$Z/src" "$G/t2_tx_model.cpp" \
  "$TOP/app/dvbt/src/dvbt2_tx.cpp" "$Z/src/t2fec.cpp" "$Z/src/t2fec_tables.cpp" "$Z/src/ldpc.cpp" -lpthread \
  -o "$T/t2_tx_model" >>"$T/build.log" 2>&1 \
  || { echo "FAIL  build t2_tx_model (see $T/build.log)"; exit 1; }
g++ -std=c++20 -O3 -march=native -I "$TOP/app/dvbt/src" -I "$Z/include" -I "$Z/src" "$G/t2_mod_check.cpp" \
  "$TOP/app/dvbt/src/dvbt2_tx.cpp" "$Z/src/t2fec.cpp" "$Z/src/t2fec_tables.cpp" "$Z/src/ldpc.cpp" -lpthread \
  -o "$T/t2_mod_check" >>"$T/build.log" 2>&1 \
  || { echo "FAIL  build t2_mod_check (see $T/build.log)"; exit 1; }
gcc -std=c99 -Wall -Wextra -pedantic -fsyntax-only -x c "$TOP/app/dvbt/src/dvbt2_mod.h" >>"$T/build.log" 2>&1 \
  || { echo "FAIL  dvbt2_mod.h is not valid C99 (see $T/build.log)"; exit 1; }
# the frame builder is a C header of the transmit daemon: it must also pass as C99
gcc -std=c99 -Wall -Wextra -pedantic -fsyntax-only -x c "$TOP/app/dvbt/src/dvbt2_frame.h" >>"$T/build.log" 2>&1 \
  || { echo "FAIL  dvbt2_frame.h is not valid C99 (see $T/build.log)"; exit 1; }

MODS=(qpsk 16qam 64qam 256qam); RATES=(1/2 3/5 2/3 3/4 4/5 5/6)
[ "${1:-}" = quick ] && RATES=(1/2 2/3)
idx() { local x=$1; shift; local i=0; for y in "$@"; do [ "$x" = "$y" ] && { echo $i; return; }; i=$((i+1)); done; }
# Noise level of the receive check: about 2 dB above where a 16k frame of that mode decodes in
# white noise (EN 302 755 / TS 102 831 figures for 64k frames plus a margin). It checks that
# the decode direction works, it is not a threshold measurement.
snr() {
  case "$1-$2" in
    qpsk-1/2) echo 3.0;;   qpsk-3/5) echo 4.5;;   qpsk-2/3) echo 5.5;;   qpsk-3/4) echo 6.5;;   qpsk-4/5) echo 7.0;;   qpsk-5/6) echo 7.5;;
    16qam-1/2) echo 8.5;;  16qam-3/5) echo 10.0;; 16qam-2/3) echo 11.5;; 16qam-3/4) echo 12.5;; 16qam-4/5) echo 13.5;; 16qam-5/6) echo 14.0;;
    64qam-1/2) echo 12.5;; 64qam-3/5) echo 14.5;; 64qam-2/3) echo 16.0;; 64qam-3/4) echo 17.5;; 64qam-4/5) echo 18.5;; 64qam-5/6) echo 19.5;;
    qpsk-1/3) echo 0.5;; qpsk-2/5) echo 1.5;; 16qam-1/3) echo 5.5;; 16qam-2/5) echo 6.5;;
    64qam-1/3) echo 9.0;; 64qam-2/5) echo 10.5;; 256qam-1/3) echo 12.5;; 256qam-2/5) echo 14.0;;
    256qam-1/2) echo 16.0;; 256qam-3/5) echo 19.0;; 256qam-2/3) echo 20.5;; 256qam-3/4) echo 22.5;; 256qam-4/5) echo 24.0;; 256qam-5/6) echo 25.0;;
  esac
}

# one case: name mod rate gi pp symbols tiblocks rotation(0/1) [L1-post constellation]
one() {
  local name=$1 mod=$2 rate=$3 gi=$4 pp=$5 syms=$6 ti=$7 rot=$8 l1=${9:-bpsk}
  local d="$T/$name" log="$T/$name.log"
  rm -rf "$d"
  local rflag=(); [ "$rot" = 1 ] && rflag=(--rotation)
  if ! python3 "$G/grdtv_t2_tx.py" "$d.cf32" --mod "$mod" --rate "$rate" --gi "$gi" --pp "$pp" \
      --symbols "$syms" --tiblocks "$ti" --l1mod "$l1" --frames 2 --dump "$d" "${rflag[@]}" >"$log" 2>&1; then
    echo "FAIL  $name  gr-dtv transmitter" >"$T/res/$name"; return
  fi
  local blocks; blocks=$(python3 -c "import json,sys; print(json.load(open(sys.argv[1]))['fecblocks'])" "$d/t2_dims.json")
  local cflag=(); [ "$rot" = 1 ] && cflag=(--rot)
  local m r ok=1; m=$(idx "$mod" "${MODS[@]}"); r=$(idx "$rate" 1/2 3/5 2/3 3/4 4/5 5/6 1/3 2/5)
  "$T/t2_fec_check" "$d" --mod "$m" --rate "$r" --blocks "$blocks" --frames 2 --ti "$ti" \
      --snr "$(snr "$mod" "$rate")" "${cflag[@]}" >>"$log" 2>&1 || ok=0
  "$T/t2_frame_check" "$d" --mod "$m" --rate "$r" --blocks "$blocks" --frames 2 --ti "$ti" \
      --symbols "$syms" --gi "$(idx "$gi" 1/32 1/16 1/8 1/4)" --pp "$pp" \
      --l1mod "$(idx "$l1" bpsk qpsk 16qam 64qam)" "${cflag[@]}" >>"$log" 2>&1 || ok=0
  "$T/t2_tx_check" "$d" --mod "$m" --rate "$r" --blocks "$blocks" --frames 2 --ti "$ti" \
      --symbols "$syms" --gi "$(idx "$gi" 1/32 1/16 1/8 1/4)" --pp "$pp" \
      --l1mod "$(idx "$l1" bpsk qpsk 16qam 64qam)" "${cflag[@]}" >>"$log" 2>&1 || ok=0
  echo "--- reference receiver, clean" >>"$log"
  "$T/t2_rx_model" "$d/11_iq.cf32" --ref "$d/00_ts.u8" --expect-frames 2 >>"$log" 2>&1 || ok=0
  echo "--- reference receiver, with noise" >>"$log"
  "$T/t2_rx_model" "$d/11_iq.cf32" --ref "$d/00_ts.u8" --expect-frames 2 --quiet \
      --snr "$(python3 -c "print($(snr "$mod" "$rate") + 2.0)")" >>"$log" 2>&1 || ok=0
  if [ "$ok" = 1 ]; then
    echo "PASS  $name  $(grep -o 'T2 frames of.*kbit/s' "$log")" >"$T/res/$name"
  else
    echo "FAIL  $name  $(grep FAIL "$log" | head -3 | tr '\n' ';')" >"$T/res/$name"
  fi
  rm -rf "$d" "$d.cf32"
}
export -f one idx snr; export G T MODS_S="${MODS[*]}"
# bash arrays are not exported: rebuild MODS inside the workers
run() { printf '%s\n' "$@" | xargs -P "$JOBS" -I{} bash -c 'MODS=($MODS_S); one {}'; }

cases=()
for m in "${MODS[@]}"; do for r in "${RATES[@]}"; do
  cases+=("base_${m}_${r/\//} $m $r 1/32 4 60 0 0")
done; done
# T2-Lite: its own two code rates, the signalling with them
for m in "${MODS[@]}"; do for r in 1/3 2/5; do cases+=("lite_${m}_${r/\//} $m $r 1/32 4 60 0 0"); done; done
cases+=("liteti_qpsk_13 qpsk 1/3 1/8 2 60 1 0")
for m in "${MODS[@]}"; do cases+=("rot_${m}_23 $m 2/3 1/32 4 60 0 1"); done
cases+=("ti1_16qam_23 16qam 2/3 1/32 4 60 1 0" "ti3_16qam_23 16qam 2/3 1/32 4 60 3 0" "ti3rot_64qam_23 64qam 2/3 1/32 4 60 3 1")
cases+=("plan_qpsk_12 qpsk 1/2 1/32 4 200 0 0" "plan_16qam_23 16qam 2/3 1/32 4 200 0 0")
cases+=("gi32pp7 qpsk 1/2 1/32 7 60 0 0" "gi16pp4 qpsk 1/2 1/16 4 60 0 0" "gi16pp5 qpsk 1/2 1/16 5 60 0 0" \
        "gi8pp2 qpsk 1/2 1/8 2 60 0 0" "gi8pp3 qpsk 1/2 1/8 3 60 0 0" "gi4pp1 qpsk 1/2 1/4 1 60 0 0")
cases+=("l1qpsk qpsk 1/2 1/32 4 60 0 0 qpsk" "l116qam 16qam 2/3 1/32 4 60 0 0 16qam" "l164qam 64qam 2/3 1/16 4 60 0 0 64qam")
run "${cases[@]}"

# our transmitter into our receiver: name, then t2_tx_model options
loop() {
  local name=$1; shift
  local log="$T/$name.log"
  if "$T/t2_tx_model" "$T/loop_in.ts" "$T/$name.cf32" --symbols 60 --frames 6 "$@" >"$log" 2>&1 \
     && "$T/t2_rx_model" "$T/$name.cf32" --ref "$T/loop_in.ts" --expect-frames 6 >>"$log" 2>&1; then
    echo "PASS  $name  $(grep -o 'L1: version [0-9]*' "$log"), $(grep -o '[0-9]* bytes compared' "$log")" >"$T/res/$name"
  else
    echo "FAIL  $name  $(grep FAIL "$log" | head -3 | tr '\n' ';')" >"$T/res/$name"
  fi
  rm -f "$T/$name.cf32"
}
python3 -c "import sys; sys.path.insert(0, sys.argv[1]); from grdtv_common import test_ts; test_ts(6000).tofile(sys.argv[2])" "$G" "$T/loop_in.ts"
loop loop_v121 --version 1
loop loop_v131 --version 2
loop loop_v131_scrambled --version 2 --l1scramble
loop loop_v131_all --version 2 --l1scramble --l1mod 3 --mod 3 --rate 5 --rot --ti 2 --gi 2 --pp 2 --superframe 5 --cell 0x1234

# the daemon's modulator: name, then t2_mod_check options
modc() {
  local name=$1; shift
  local log="$T/$name.log"
  if "$T/t2_mod_check" "$T/loop_in.ts" "$T/$name.cf32" --frames 3 "$@" >"$log" 2>&1 \
     && "$T/t2_rx_model" "$T/$name.cf32" --ref "$T/loop_in.ts" --expect-frames 3 >>"$log" 2>&1; then
    echo "PASS  $name  $(grep -o 'TS [0-9.]* kbit/s' "$log"), $(grep -o '[0-9]* bytes compared' "$log")" >"$T/res/$name"
  else
    echo "FAIL  $name  $(grep FAIL "$log" | head -3 | tr '\n' ';')" >"$T/res/$name"
  fi
  rm -f "$T/$name.cf32"
}
python3 -c "import sys; sys.path.insert(0, sys.argv[1]); from grdtv_common import test_ts; test_ts(30000).tofile(sys.argv[2])" "$G" "$T/loop_in.ts"
# captures: name, "t2_tx_model options", carrier offset in spacings, ppm, gain, SNR, lead, format
trk() {
  local name=$1 log="$T/$1.log" ext=$8 extra=""
  [ "$ext" = cs16 ] && extra="--cs16"
  if "$T/t2_tx_model" "$T/loop_in.ts" "$T/$name.clean" --frames 5 $2 >"$log" 2>&1 \
     && python3 "$G/t2_impair.py" "$T/$name.clean" "$T/$name.$ext" "$3" "$4" "$5" "$6" "$7" "$ext" >>"$log" 2>&1 \
     && "$T/t2_rx_model" "$T/$name.$ext" --track $extra --ref "$T/loop_in.ts" --expect-frames 5 >>"$log" 2>&1 \
     && ! "$T/t2_rx_model" "$T/$name.$ext" --search $extra --ref "$T/loop_in.ts" --quiet >>"$log" 2>&1; then
    echo "PASS  $name  $(grep -o 'frequency offset [-0-9.]* carrier spacings' "$log"), $(grep -o '[0-9]* bytes compared' "$log" | head -1)" >"$T/res/$name"
  else
    echo "FAIL  $name  $(grep FAIL "$log" | head -3 | tr '\n' ';')" >"$T/res/$name"
  fi
  rm -f "$T/$name.clean" "$T/$name.$ext"
}
trk track_16qam23 "--mod 1 --rate 2 --symbols 198" 3.37 15 0.05 20 23456 cf32
trk track_64qam34_gi8_cs16 "--mod 2 --rate 3 --gi 2 --pp 2 --symbols 100" -7.8 -25 0.6 25 777 cs16
trk track_256qam35_gi4 "--mod 3 --rate 1 --gi 3 --pp 1 --symbols 60" 0.49 5 1 28 100000 cf32
trk track_256qam56_gi16 "--mod 3 --rate 5 --gi 1 --symbols 150" -2.2 -10 1 30 100000 cf32
trk track_qpsk12_pp7 "--mod 0 --rate 0 --pp 7 --symbols 198" -11.5 30 0.3 6 5000 cf32
trk track_qpsk12_4db "--mod 0 --rate 0 --symbols 198" 11.9 -30 2 4 5000 cf32
modc mod_lite_qpsk13_2mhz --mod 0 --rate 6 --gi 0 --bw 2
modc mod_lite_16qam25_1p7mhz --mod 1 --rate 7 --gi 2 --bw 1.7
modc mod_qpsk12_6mhz --mod 0 --rate 0 --gi 0 --bw 6
modc mod_16qam23_2mhz --mod 1 --rate 2 --gi 1 --bw 2
modc mod_64qam34_6mhz_30ms --mod 2 --rate 3 --gi 2 --bw 6 --frame-ms 30
modc mod_256qam56_8mhz --mod 3 --rate 5 --gi 3 --bw 8
modc mod_16qam23_1p7mhz --mod 1 --rate 2 --gi 0 --bw 1.7
modc mod_16qam35_1mhz_pp7 --mod 1 --rate 1 --gi 0 --pp 7 --bw 1 --frame-ms 250
rm -f "$T/loop_in.ts"

cat "$T"/res/* | sort
np=$(cat "$T"/res/* | grep -c '^PASS'); nf=$(cat "$T"/res/* | grep -c '^FAIL')
echo "run_t2_phase0: $np passed, $nf failed (logs in $T)"
[ "$nf" = 0 ]
