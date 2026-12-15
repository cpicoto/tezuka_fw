#!/usr/bin/env bash
# Checks of the DVB-T2 hardware receive back end (docs/t2_rx_back_end.md): rtl/dvbt2_be_*.v and
# rtl/dvbt2_rx_be.v. Linux or WSL with g++ (C++20), Verilator 5 and python3 with numpy (the test
# transport stream of sim/grdtv). Self-contained: no captures, no Vivado.
#   1. the generated files rtl/dvbt2_be_tab.vh, dvbt2_be_pilot.mem, dvbt2_be_sincos.mem are what
#      gen_t2_be_tables.cpp writes today; the maps of the model t2_be_model.h equal the software's
#      (dvbt2_frame.h, app/zynqrx t2fec), exactly
#   2. Verilator lint of the new blocks
#      (the benches run in rtl/, where the RTL reads its .mem files)
#   3. per-symbol correction (dvbt2_be_corr): RTL = model on recorded front end words with noise,
#      frequency offset, echo and +-20 ppm sample clock error; model against the software equalizer
#   4. frequency de-interleaver, frame de-mapper, cell de-interleaver (dvbt2_be_map, dvbt2_be_cells)
#   5. demapper and bit de-interleaver into the LDPC decoder (dvbt2_be_demap)
#   6. the chain (dvbt2_rx_core + dvbt2_rx_be + LDPC decoder in RTL, two clocks): transport stream
#      against the transmitter's, and the loss near the threshold against the all-software chain
#
#   fpga/dvbt/sim/run_t2_be.sh              (build products in ${TMPDIR:-/tmp}/dvbt_t2_be)
#   STAGES="1 2 3" ...                      only these steps
set -uo pipefail
D="$(cd "$(dirname "$0")/.." && pwd)"            # fpga/dvbt
TOP="$(cd "$D/../.." && pwd)"                     # repository root
T="${TMPDIR:-/tmp}/dvbt_t2_be"; mkdir -p "$T/gen"; cd "$D"
STAGES="${STAGES:-1 2 3 4 5 6}"
export PYTHONDONTWRITEBYTECODE=1
Z="$TOP/app/zynqrx"
INC="-I$TOP/app/dvbt/src -I$Z/include -I$Z/src -I$D/sim"
LDPC="rtl/dvbt2_ldpc_dec.v rtl/dvbt2_ldpc_ram.v rtl/dvbt2_ldpc_ram_be.v rtl/dvbt2_ldpc_rot.v"
T2RX="rtl/dvbt2_rx_core.v rtl/dvbt2_p1_detect.v rtl/dvbt2_delay.v rtl/dvbt2_eq.v rtl/gi_sync.v rtl/decim3_fir.v"
BE="rtl/dvbt2_rx_be.v rtl/dvbt2_be_corr.v rtl/dvbt2_be_map.v rtl/dvbt2_be_cells.v rtl/dvbt2_be_demap.v rtl/dvbt2_be_out.v rtl/dvbt_async_fifo.v"
fail=0; ok() { echo "PASS  $1"; }; bad() { echo "FAIL  $1"; fail=1; }
want() { case " $STAGES " in *" $1 "*) return 0;; esac; return 1; }
V="verilator --cc --exe --build -j 0 -O3 -Wno-fatal -Wno-lint -Wno-style -Irtl -CFLAGS -O2 -CFLAGS -std=c++20 -CFLAGS -I$TOP/app/dvbt/src -CFLAGS -I$Z/include -CFLAGS -I$Z/src -CFLAGS -I$D/sim -LDFLAGS -pthread"
# Verilator 5.020 now and then aborts with "Internal Error: attempted to destroy locked Thread Pool"
# on a build that passes when run again: retry a failed build once.
vb() { $V "$@" || $V "$@"; }

# the software library's T2 FEC (tables, interleavers, demapper, LDPC, BCH)
LIB=""
for f in ldpc t2fec t2fec_tables; do
  g++ -std=c++20 -O2 $INC -c "$Z/src/$f.cpp" -o "$T/$f.o" 2>"$T/lib_$f.log" || { bad "build app/zynqrx/src/$f.cpp"; tail -5 "$T/lib_$f.log"; }
  LIB="$LIB $T/$f.o"
done

# ---------------------------------------------------------------------------------------------
# signals and front end recordings, shared by steps 3 and 6
# ---------------------------------------------------------------------------------------------
#          name       mod rate gi pp   text
T2SIG=("q12   0 0 0 4 QPSK 1/2 GI 1/32 PP4"            "q16   1 2 3 1 16-QAM 2/3 GI 1/4 PP1 (frame closing symbol)" \
       "q64   2 3 0 7 64-QAM 3/4 GI 1/32 PP7 (frame closing symbol)" "q256  3 3 0 4 256-QAM 3/4 GI 1/32 PP4" \
       "q256g 3 3 3 1 256-QAM 3/4 GI 1/4 PP1 (frame closing symbol)" "q16b  1 1 1 2 16-QAM 3/5 GI 1/16 PP2" \
       "q64b  2 2 2 3 64-QAM 2/3 GI 1/8 PP3 (frame closing symbol)"  "q12b  0 3 1 5 QPSK 3/4 GI 1/16 PP5 (frame closing symbol)")
declare -A T2MOD T2COD T2GI T2PP T2TXT
for s in "${T2SIG[@]}"; do set -- $s; T2MOD[$1]=$2; T2COD[$1]=$3; T2GI[$1]=$4; T2PP[$1]=$5; T2TXT[$1]="${*:6}"; done
# the same as q16 with time interleaving, one FEC block per TI block (10 FEC blocks in a frame)
T2GI[q16t]=3; T2PP[q16t]=1; T2TXT[q16t]="16-QAM 2/3 GI 1/4 PP1, time interleaving with one FEC block per TI block"
sig_ready=0
signals() {
  [ $sig_ready = 1 ] && return 0
  sig_ready=1
  g++ -std=c++20 -O3 -march=native $INC "$D/sim/grdtv/t2_tx_model.cpp" "$TOP/app/dvbt/src/dvbt2_tx.cpp" $LIB -o "$T/t2_tx_model" -lpthread \
    >"$T/t2_tx_model_build.log" 2>&1 || { bad "build t2_tx_model"; return 1; }
  python3 -c "import sys; sys.path.insert(0, sys.argv[1]); from grdtv_common import test_ts; test_ts(30000).tofile(sys.argv[2])" \
    "$D/sim/grdtv" "$T/in.ts" || { bad "test transport stream"; return 1; }
  for n in "${!T2MOD[@]}"; do
    "$T/t2_tx_model" "$T/in.ts" "$T/sig_$n.cf32" --mod "${T2MOD[$n]}" --rate "${T2COD[$n]}" --gi "${T2GI[$n]}" --pp "${T2PP[$n]}" --symbols 24 --frames 5 \
      >"$T/sig_$n.log" 2>&1 &
  done
  "$T/t2_tx_model" "$T/in.ts" "$T/sig_q16t.cf32" --mod 1 --rate 2 --gi 3 --pp 1 --symbols 24 --frames 5 --ti 10 >"$T/sig_q16t.log" 2>&1 &
  wait
  for n in "${!T2GI[@]}"; do [ -s "$T/sig_$n.cf32" ] || { bad "t2_tx_model $n"; return 1; }; done
  return 0
}

# ---------------------------------------------------------------------------------------------
# 1. generated tables, maps of the model
# ---------------------------------------------------------------------------------------------
if want 1; then
  if g++ -std=c++20 -O2 -Wall $INC sim/gen_t2_be_tables.cpp $LIB -o "$T/gen_be" -lpthread 2>"$T/gen_build.log"; then
    "$T/gen_be" gen "$T/gen" >"$T/gen.log" 2>&1 || bad "gen_t2_be_tables gen"
    for f in dvbt2_be_tab.vh dvbt2_be_pilot.mem dvbt2_be_sincos.mem; do
      cmp -s "$T/gen/$f" "rtl/$f" && ok "rtl/$f is the generator's output" || bad "rtl/$f differs from the generator's output (run gen_t2_be_tables gen rtl)"
    done
    "$T/gen_be" check >"$T/gen_check.log" 2>&1 || fail=1
    grep -E '^(PASS|FAIL)' "$T/gen_check.log"
  else bad "build gen_t2_be_tables"; tail -5 "$T/gen_build.log"; fi
fi

# ---------------------------------------------------------------------------------------------
# 2. lint (the style warnings of -Wall are off: blocking assignments in functions, unused bits)
# ---------------------------------------------------------------------------------------------
LINT="verilator --lint-only -Wall -Wno-BLKSEQ -Wno-UNUSEDSIGNAL -Wno-UNUSEDPARAM -Wno-DECLFILENAME -Wno-PINCONNECTEMPTY -Irtl"
if want 2; then
  for m in dvbt2_be_corr dvbt2_be_map dvbt2_be_cells dvbt2_be_demap dvbt2_be_out; do
    [ -f "rtl/$m.v" ] || continue
    $LINT "rtl/$m.v" --top-module $m >"$T/lint_$m.log" 2>&1 && ok "lint $m" || { bad "lint $m"; head -20 "$T/lint_$m.log"; }
  done
  if [ -f rtl/dvbt2_rx_be.v ]; then
    $LINT $BE $LDPC --top-module dvbt2_rx_be >"$T/lint_rx_be.log" 2>&1 && ok "lint dvbt2_rx_be (with the LDPC decoder)" || { bad "lint dvbt2_rx_be"; head -20 "$T/lint_rx_be.log"; }
  fi
fi

# ---------------------------------------------------------------------------------------------
# 3. per-symbol correction
# ---------------------------------------------------------------------------------------------
if want 3 && signals; then
  vb --Mdir "$T/fe" --top-module dvbt2_rx_core $T2RX "$D/sim/tb_t2_rx_core.cpp" "$TOP/app/dvbt/src/dvbt2_rx.cpp" $LIB -o tb >"$T/fe_build.log" 2>&1 \
    || { bad "build tb_t2_rx_core"; tail -5 "$T/fe_build.log"; }
  vb --Mdir "$T/corr" --top-module dvbt2_be_corr rtl/dvbt2_be_corr.v "$D/sim/tb_t2_be_corr.cpp" -o tb >"$T/corr_build.log" 2>&1 \
    || { bad "build tb_t2_be_corr"; tail -5 "$T/corr_build.log"; }
  #        name  signal  limits (cells dB, slope samples, noise dB)   front end bench options
  CORR=("clean12   q12   -40 0.02 9   "
        "clean16   q16   -40 0.02 9   "
        "clean64   q64   -40 0.02 9   "
        "clean256  q256  -40 0.02 9   "
        "clean16b  q16b  -40 0.02 9   "
        "clean64b  q64b  -40 0.02 9   "
        "clean12b  q12b  -40 0.02 9   "
        "n12       q12   -20 0.30 0.5 --snr 2"
        "n64       q64   -30 0.10 0.5 --snr 17"
        "n256g     q256g -30 0.10 0.5 --snr 22"
        "cfo16     q16   -40 0.02 9   --cfo 3.3 --icfo 3"
        "mix64     q64   -30 0.10 0.5 --snr 18 --cfo 0.45 --lead 777 --echo 30,-9,200"
        "echo16    q16   -30 0.10 0.5 --echo 120,-6,70 --snr 25"
        "sfo256p   q256  -40 0.02 9   --sfo 20"
        "sfo256m   q256  -30 0.10 0.5 --sfo -20 --snr 26"
        "sfo12b    q12b  -30 0.10 0.5 --sfo 20 --snr 10"
        "sfo64b    q64b  -30 0.10 0.5 --sfo -20 --cfo 0.3 --snr 22")
  for s in "${CORR[@]}"; do
    set -- $s; n=$1; g=$2
    "$T/fe/tb" "$T/sig_$g.cf32" --ref "$T/in.ts" --gi "${T2GI[$g]}" --frames 4 "${@:6}" --rec "$T/rec_$n.u32" >"$T/rec_$n.log" 2>&1 &
  done
  wait
  for s in "${CORR[@]}"; do
    set -- $s; n=$1; g=$2
    if ( cd rtl && "$T/corr/tb" "$T/rec_$n.u32" --gi "${T2GI[$g]}" --pp "${T2PP[$g]}" --symbols 24 --cells "$3" --slope "$4" --noise "$5" ) >"$T/corr_$n.log" 2>&1; then
      ok "correction, ${T2TXT[$g]}, ${*:6}${6:+: }$(grep VERDICT "$T/corr_$n.log" | sed 's/VERDICT PASS *//')"
    else bad "correction, ${T2TXT[$g]}, ${*:6} (corr_$n.log)"; grep -E 'mismatch|VERDICT|limit|lost' "$T/corr_$n.log" | head -8; fi
  done
fi


# ---------------------------------------------------------------------------------------------
# 4. frequency de-interleaver, frame de-mapper, cell de-interleaver
# ---------------------------------------------------------------------------------------------
if want 4; then
  vb --Mdir "$T/cells" --top-module tb_t2_be_cells "$D/sim/tb_t2_be_cells.v" rtl/dvbt2_be_map.v rtl/dvbt2_be_cells.v rtl/dvbt_async_fifo.v \
    "$D/sim/tb_t2_be_cells.cpp" $LIB -o tb >"$T/cells_build.log" 2>&1 || { bad "build tb_t2_be_cells"; tail -5 "$T/cells_build.log"; }
  if "$T/cells/tb" all >"$T/cells.log" 2>&1; then
    ok "cells in place (dvbt2_be_map + dvbt2_be_cells = dvbt2_freq_deinterleave + dvbt2_frame_demap + cellDeinterleave): $(grep VERDICT "$T/cells.log" | sed 's/VERDICT PASS *//')"
  else bad "cells in place (cells.log)"; grep -E 'FAIL|mismatch' "$T/cells.log" | head -12; fi
fi


# ---------------------------------------------------------------------------------------------
# 5. demapper and bit de-interleaver
# ---------------------------------------------------------------------------------------------
if want 5; then
  vb --Mdir "$T/demap" --top-module dvbt2_be_demap rtl/dvbt2_be_demap.v "$D/sim/tb_t2_be_demap.cpp" $LIB -o tb >"$T/demap_build.log" 2>&1 \
    || { bad "build tb_t2_be_demap"; tail -5 "$T/demap_build.log"; }
  if "$T/demap/tb" 3 >"$T/demap.log" 2>&1; then
    ok "LLRs in place (dvbt2_be_demap), 4 constellations x 6 rates x 3 noise levels: $(grep VERDICT "$T/demap.log" | sed 's/VERDICT PASS *//')"
  else bad "LLRs in place (demap.log)"; grep -E 'model|VERDICT' "$T/demap.log" | head -12; fi
fi


# ---------------------------------------------------------------------------------------------
# 6. the chain: front end + back end + LDPC decoder in RTL on two clocks, the rest in the bench
# ---------------------------------------------------------------------------------------------
if want 6 && signals; then
  [ -x "$T/fe/tb" ] || vb --Mdir "$T/fe" --top-module dvbt2_rx_core $T2RX "$D/sim/tb_t2_rx_core.cpp" "$TOP/app/dvbt/src/dvbt2_rx.cpp" $LIB -o tb >"$T/fe_build.log" 2>&1 \
    || { bad "build tb_t2_rx_core"; tail -5 "$T/fe_build.log"; }
  vb --Mdir "$T/chain" --top-module tb_t2_rx_be "$D/sim/tb_t2_rx_be.v" $BE $LDPC $T2RX "$D/sim/tb_t2_rx_be.cpp" "$TOP/app/dvbt/src/dvbt2_rx.cpp" $LIB -o tb \
    >"$T/chain_build.log" 2>&1 || { bad "build tb_t2_rx_be"; tail -5 "$T/chain_build.log"; }
  hw() { ( cd rtl && "$T/chain/tb" "$T/sig_$1.cf32" --ref "$T/in.ts" --gi "${T2GI[$1]}" "${@:2}" ); }
  sw() { "$T/fe/tb" "$T/sig_$1.cf32" --ref "$T/in.ts" --gi "${T2GI[$1]}" --frames 4 "${@:2}"; }
  #         name     signal  options
  CHAIN=("clean12   q12"   "clean16   q16"   "clean64   q64"   "clean256  q256"  "clean256g q256g" "clean16b  q16b"  "clean64b  q64b"  "clean12b  q12b"
         "sfo256p   q256  --sfo 20"
         "sfo64bm   q64b  --sfo -20 --snr 22"
         "sfo12bp   q12b  --sfo 20 --snr 10"
         "mix64     q64   --snr 18 --cfo 0.45 --lead 777 --echo 30,-9,200"
         "cfo16     q16   --cfo 3.3 --icfo 3"
         "echo16    q16   --echo 120,-6,70 --snr 25"
         "ti16      q16t"
         "ti16n     q16t  --snr 12 --sfo -20"
         "stall256  q256  --stall"
         "slow64    q64   --dclk 146,17"
         "fast12    q12   --dclk 146,7")
  for s in "${CHAIN[@]}"; do set -- $s; hw "$2" "${@:3}" >"$T/chain_$1.log" 2>&1 & done
  # near the threshold: the same noisy samples through this chain and through the all-software chain
  #       signal  SNR from, to (dB), step 0.25
  SWEEP=("q12 0.00 3.00" "q64 13.50 17.50" "q256 18.00 22.00")
  for s in "${SWEEP[@]}"; do
    set -- $s
    for v in $(seq "$2" 0.25 "$3"); do
      hw "$1" --snr "$v" >"$T/thr_hw_$1_$v.log" 2>&1 &
      sw "$1" --snr "$v" >"$T/thr_sw_$1_$v.log" 2>&1 &
    done
  done
  wait
  for s in "${CHAIN[@]}"; do
    set -- $s
    if grep -q 'VERDICT: PASS' "$T/chain_$1.log"; then ok "chain, ${T2TXT[$2]}${3:+, }${*:3}: $(grep VERDICT "$T/chain_$1.log" | sed 's/VERDICT: PASS *//')"
    else bad "chain, ${T2TXT[$2]}, ${*:3} (chain_$1.log)"; grep -E 'FAIL|core:' "$T/chain_$1.log" | head -6; fi
  done
  # lowest SNR of the grid from which on every point passes
  thr() { local t=none v; for v in $(seq "$3" -0.25 "$2"); do grep -q 'VERDICT: PASS' "$T/thr_$1_$v.log" && t=$v || break; done; echo $t; }
  for s in "${SWEEP[@]}"; do
    set -- $s
    h=$(thr "hw_$1" "$2" "$3"); w=$(thr "sw_$1" "$2" "$3")
    if [ "$h" = none ] || [ "$w" = none ]; then bad "threshold, ${T2TXT[$1]}: hardware chain $h, software chain $w in $2 .. $3 dB"; continue; fi
    loss=$(awk -v h="$h" -v w="$w" 'BEGIN { printf "%.2f", h - w }')
    txt="threshold, ${T2TXT[$1]}, white noise, 0.25 dB steps, same samples: hardware chain (22 iterations) clean from $h dB, all-software chain from $w dB: loss $loss dB"
    txt="$txt ($(grep STATS "$T/thr_hw_$1_$h.log" | grep -o 'blocks [0-9]\+') per point in hardware, $(grep 'STATS' "$T/thr_hw_$1_$h.log" | grep -o 'iters [0-9.]*') at the threshold)"
    awk -v l="$loss" 'BEGIN { exit !(l <= 0.5) }' && ok "$txt" || bad "$txt: more than 0.5 dB"
  done
fi

[ $fail = 0 ] && echo "ALL PASS" || echo "SOME FAILED"
exit $fail
