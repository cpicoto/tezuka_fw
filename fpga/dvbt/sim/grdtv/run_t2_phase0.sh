#!/usr/bin/env bash
# DVB-T2, phase T0 (doc/dvbt2/implementation_plan.md): the gr-dtv reference transmitter and the
# check of the FEC library of app/zynqrx against it. Linux/WSL with GNU Radio 3.10 (gr-dtv), g++
# and python3 + numpy. Nothing here touches a board.
#
#   1. grdtv_t2_tx.py for every constellation and code rate of 16k frames (2K, GI 1/32, PP4,
#      6 MHz, 60 data symbols), with stage dumps
#   2. t2_fec_check on each dump: mode adaptation, BB scrambler, BCH, LDPC, bit interleaver,
#      mapper and cell interleaver equal gr-dtv's; then noise is added and the library's
#      receive direction must return every BB frame
#   3. the same with rotated constellations, with the time interleaver on, with the plan's
#      200-symbol frame, and the other guard interval / pilot pattern pairs of 2K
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
    256qam-1/2) echo 16.0;; 256qam-3/5) echo 19.0;; 256qam-2/3) echo 20.5;; 256qam-3/4) echo 22.5;; 256qam-4/5) echo 24.0;; 256qam-5/6) echo 25.0;;
  esac
}

# one case: name mod rate gi pp symbols tiblocks rotation(0/1)
one() {
  local name=$1 mod=$2 rate=$3 gi=$4 pp=$5 syms=$6 ti=$7 rot=$8
  local d="$T/$name" log="$T/$name.log"
  rm -rf "$d"
  local rflag=(); [ "$rot" = 1 ] && rflag=(--rotation)
  if ! python3 "$G/grdtv_t2_tx.py" "$d.cf32" --mod "$mod" --rate "$rate" --gi "$gi" --pp "$pp" \
      --symbols "$syms" --tiblocks "$ti" --frames 2 --dump "$d" "${rflag[@]}" >"$log" 2>&1; then
    echo "FAIL  $name  gr-dtv transmitter" >"$T/res/$name"; return
  fi
  local blocks; blocks=$(python3 -c "import json,sys; print(json.load(open(sys.argv[1]))['fecblocks'])" "$d/t2_dims.json")
  local cflag=(); [ "$rot" = 1 ] && cflag=(--rot)
  if "$T/t2_fec_check" "$d" --mod "$(idx "$mod" "${MODS[@]}")" --rate "$(idx "$rate" 1/2 3/5 2/3 3/4 4/5 5/6)" \
      --blocks "$blocks" --frames 2 --ti "$ti" --snr "$(snr "$mod" "$rate")" "${cflag[@]}" >>"$log" 2>&1; then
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
for m in "${MODS[@]}"; do cases+=("rot_${m}_23 $m 2/3 1/32 4 60 0 1"); done
cases+=("ti1_16qam_23 16qam 2/3 1/32 4 60 1 0" "ti3_16qam_23 16qam 2/3 1/32 4 60 3 0" "ti3rot_64qam_23 64qam 2/3 1/32 4 60 3 1")
cases+=("plan_qpsk_12 qpsk 1/2 1/32 4 200 0 0" "plan_16qam_23 16qam 2/3 1/32 4 200 0 0")
cases+=("gi32pp7 qpsk 1/2 1/32 7 60 0 0" "gi16pp4 qpsk 1/2 1/16 4 60 0 0" "gi16pp5 qpsk 1/2 1/16 5 60 0 0" \
        "gi8pp2 qpsk 1/2 1/8 2 60 0 0" "gi8pp3 qpsk 1/2 1/8 3 60 0 0" "gi4pp1 qpsk 1/2 1/4 1 60 0 0")
run "${cases[@]}"

cat "$T"/res/* | sort
np=$(cat "$T"/res/* | grep -c '^PASS'); nf=$(cat "$T"/res/* | grep -c '^FAIL')
echo "run_t2_phase0: $np passed, $nf failed (logs in $T)"
[ "$nf" = 0 ]
