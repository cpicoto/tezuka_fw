#!/usr/bin/env bash
# DVB-T RTL checks (Linux or WSL with Verilator 5 and python3 + numpy). Self-contained: no captures needed.
#   1. Verilator lint of the RX and TX cores, with and without the HW FEC
#   2. TX FEC bit-exact against app/dvbt/src/dvbt_tx_fec.h, RS(204,188) error torture
#   3. MER end to end: the TX core's own 6 MHz output plus white noise at 20 dB SNR, through the RX
#      core (tb_full_pl) and through the AXI wrapper with HW FEC (tb_dvbt_rx_axi); both must lock and
#      read the MER inside MER_LO..MER_HI (about 0.9 dB under the SNR with the unsmoothed estimator)
#   4. TPS and every code rate (QPSK), then 16-QAM and 64-QAM (CTRL[15:14]) end to end
#   5. QAM golden vectors (grdtv/make_qam_vectors.py on the TX core's 16/64-QAM output with noise):
#      dvbt_qam_demap.v and sym_deinterleaver.v bit-exact against dvbt_qam_softbits_ref.py
#   6. gi_sync locks on the matching guard interval and never on a wrong one (all 16 pairs, 6 dB SNR)
#   7. DVB-T2 symbol mode of the TX core (docs/t2_symbol_mode.md): T2 frames from
#      app/dvbt/src/dvbt2_frame.h, packed by dvbt2_symword.h, against the expected samples (EVM),
#      every guard interval, 1x and x3; with GNU Radio installed also against gr-dtv's samples
#
#   fpga/dvbt/sim/run_checks.sh            (build products in ${TMPDIR:-/tmp}/dvbt_rtl_checks)
set -uo pipefail
export PYTHONDONTWRITEBYTECODE=1                  # no __pycache__ in the source tree
D="$(cd "$(dirname "$0")/.." && pwd)"            # fpga/dvbt
TOP="$(cd "$D/../.." && pwd)"                     # repository root
T="${TMPDIR:-/tmp}/dvbt_rtl_checks"; mkdir -p "$T"; cd "$D"
SNR=20; MER_LO=18.5; MER_HI=19.7
V="verilator --cc --exe --build -j 0 -O3 -Wno-fatal -Wno-lint -Wno-style -Irtl -CFLAGS -O2 -CFLAGS -I$TOP/app/dvbt/src"
# Verilator 5.020 now and then aborts with "Internal Error: attempted to destroy locked Thread
# Pool" on a build that passes when run again: retry a failed build once.
vb() { $V "$@" || $V "$@"; }
RX="rtl/dvbt_rx_axi.v rtl/dvbt_rx_core.v rtl/decim3_fir.v rtl/gi_sync.v rtl/pilot_eq.v rtl/dvbt_qam_demap.v rtl/sym_deinterleaver.v \
    rtl/dvbt_rx_fec.v rtl/dvbt_rx_depunc.v rtl/dvbt_rx_viterbi.v rtl/dvbt_rx_sync_forney.v rtl/dvbt_rx_rs204.v \
    rtl/dvbt_async_fifo.v rtl/dvbt_cdc_bus.v"
RXCORE="${RX/rtl\/dvbt_rx_axi.v /}"
TX="rtl/dvbt_tx_axi.v rtl/dvbt_tx_core.v rtl/dvbt_tx_fec.v rtl/dvbt_tx_tps.v rtl/interp3_fir.v"
fail=0; ok() { echo "PASS  $1"; }; bad() { echo "FAIL  $1"; fail=1; }

# 1. lint
for g in 1 0; do
  verilator --lint-only -Wall -Irtl -GENABLE_HW_FEC=$g $RX --top-module dvbt_rx_axi >"$T/lint_rx$g.log" 2>&1 \
    && ok "lint RX (HW FEC $g)" || { bad "lint RX (HW FEC $g)"; head -20 "$T/lint_rx$g.log"; }
  verilator --lint-only -Wall -Irtl -GENABLE_HW_FEC=$g $TX --top-module dvbt_tx_axi >"$T/lint_tx$g.log" 2>&1 \
    && ok "lint TX (HW FEC $g)" || { bad "lint TX (HW FEC $g)"; head -20 "$T/lint_tx$g.log"; }
done
verilator --lint-only -Wall -Irtl -GENABLE_HW_FEC=1 -GFFT_IN_BITREV=1 $RX --top-module dvbt_rx_axi >"$T/lint_rx_bitrev.log" 2>&1 \
  && ok "lint RX (HW FEC 1, FFT_IN_BITREV=1)" || { bad "lint RX (FFT_IN_BITREV=1)"; head -20 "$T/lint_rx_bitrev.log"; }

# 2. FEC benches
vb --Mdir "$T/txfec" --top-module dvbt_tx_fec rtl/dvbt_tx_fec.v "$D/sim/tb_dvbt_tx_fec.cpp" -o tb >"$T/txfec_build.log" 2>&1 \
  || bad "build tb_dvbt_tx_fec"
"$T/txfec/tb" >"$T/txfec.log" 2>&1 && ok "tb_dvbt_tx_fec (TX FEC bit-exact)" || { bad "tb_dvbt_tx_fec"; tail -3 "$T/txfec.log"; }
vb --Mdir "$T/rs204" --top-module dvbt_rx_rs204 rtl/dvbt_rx_rs204.v "$D/sim/tb_dvbt_rx_rs204.cpp" -o tb >"$T/rs204_build.log" 2>&1 \
  || bad "build tb_dvbt_rx_rs204"
"$T/rs204/tb" >"$T/rs204.log" 2>&1 && ok "tb_dvbt_rx_rs204 (RS 0..9 error torture)" || { bad "tb_dvbt_rx_rs204"; tail -3 "$T/rs204.log"; }

# 3. MER end to end
vb --Mdir "$T/txcore" --top-module dvbt_tx_core rtl/dvbt_tx_core.v rtl/dvbt_tx_fec.v rtl/dvbt_tx_tps.v rtl/interp3_fir.v \
  "$D/sim/tb_tx_core.cpp" -o tb >"$T/txcore_build.log" 2>&1 || bad "build tb_tx_core"
"$T/txcore/tb" "$T/tx6.cs16" 0 1 3000 >"$T/txcore.log" 2>&1 || bad "tb_tx_core (6 MHz, 3000 packets)"
python3 "$D/sim/addnoise.py" "$T/tx6.cs16" "$T/tx6" "$SNR" >"$T/noise.log" 2>&1 || bad "addnoise.py"
NOISY="$T/tx6_${SNR}dB.cs16"

vb --Mdir "$T/fullpl" --top-module dvbt_rx_core $RXCORE "$D/sim/tb_full_pl.cpp" -o tb >"$T/fullpl_build.log" 2>&1 \
  || bad "build tb_full_pl"
"$T/fullpl/tb" "$NOISY" "$T/fullpl.s8" 0 3000000 0 0 0 0 >"$T/fullpl.log" 2>&1
m=$(sed -n 's/^MER (FPGA) *: \([0-9.]*\) dB.*/\1/p' "$T/fullpl.log")
if grep -q 'EQ locked: YES' "$T/fullpl.log" && [ -n "$m" ] && \
   awk -v m="$m" -v lo="$MER_LO" -v hi="$MER_HI" 'BEGIN { exit !(m >= lo && m <= hi) }'; then
  ok "tb_full_pl MER ${m} dB at ${SNR} dB SNR (window ${MER_LO}..${MER_HI})"
else
  bad "tb_full_pl MER '${m}' at ${SNR} dB SNR (window ${MER_LO}..${MER_HI})"; tail -8 "$T/fullpl.log"
fi

vb --Mdir "$T/rxaxi" --top-module dvbt_rx_axi $RX "$D/sim/tb_dvbt_rx_axi.cpp" -o tb >"$T/rxaxi_build.log" 2>&1 \
  || bad "build tb_dvbt_rx_axi"
"$T/rxaxi/tb" "$NOISY" 0 >"$T/rxaxi.log" 2>&1   # its RX1/RX2 verdicts expect the repeater capture; use the lines below
fec_line=$(grep '\[axi\]\[HW_FEC\] ts_locked=' "$T/rxaxi.log")
mer_line=$(grep '\[axi\]\[HW_FEC\] MER ' "$T/rxaxi.log")
ma=$(echo "$mer_line" | sed -n 's/.*-> MER \([0-9.]*\) dB.*/\1/p')
if echo "$fec_line" | grep -q 'ts_locked=1 .* bad_pkts=0 ' && echo "$mer_line" | grep -q PASS && [ -n "$ma" ] && \
   awk -v m="$ma" -v lo="$MER_LO" -v hi="$MER_HI" 'BEGIN { exit !(m >= lo && m <= hi) }'; then
  ok "tb_dvbt_rx_axi HW FEC lock, 0 bad packets, MER ${ma} dB through the AXI registers"
else
  bad "tb_dvbt_rx_axi HW FEC / MER"; echo "  $fec_line"; echo "  $mer_line"
fi

# 3b. Bit-reversed FFT input path (FFT_IN_BITREV=1, matching Vivado xfft bit_reversed_order)
vb --Mdir "$T/rxaxi_br" --top-module dvbt_rx_axi -GFFT_IN_BITREV=1 $RX "$D/sim/tb_dvbt_rx_axi.cpp" -o tb >"$T/rxaxi_br_build.log" 2>&1 \
  || bad "build tb_dvbt_rx_axi (FFT_IN_BITREV=1)"
"$T/rxaxi_br/tb" "$NOISY" 0 0 -1 0 2 600000 0 1 >"$T/rxaxi_br.log" 2>&1
if diff -u "$T/rxaxi.log" "$T/rxaxi_br.log" >"$T/rxaxi_br.diff" 2>&1; then
  ok "tb_dvbt_rx_axi FFT_IN_BITREV=1 bit-identical to FFT_IN_BITREV=0"
else
  bad "tb_dvbt_rx_axi FFT_IN_BITREV=1 mismatch"; head -20 "$T/rxaxi_br.diff"
fi

# TPS (CAP_VER bit 4) and every code rate (CAP_VER bit 5): the receiver reads the transmitter's
# parameters, and decodes the stream with the code rate set from them (as dvbt_rx_daemon does).
# tb_tx_core args: out interp3 rate(0..4 = 1/2..7/8) packets stress win gain gi [mod 0..2].
# tb_dvbt_rx_axi args: in start gi fec(0..4, -1 = auto search from 1/2) decim3 fec_clk/iq_clk samples [constellation 0..2].
# The FEC clock runs at 2x the sample clock here (7.3x in hardware): 4224 steps per 6 MHz symbol,
# enough for 7/8 (2646); on the sample clock alone (2112) only 1/2 and 2/3 fit.
tps_check() {   # <label> <rx log> <expect regex>
  local line; line=$(grep '\[axi\]\[TPS\]' "$2")
  if echo "$line" | grep -q 'PASS' && echo "$line" | grep -qE "$3"; then ok "TPS $1: ${line#*frame_num=? }"
  else bad "TPS $1"; echo "  $line"; fi
}
fec_check() {   # <label> <rx log> <expect rate> <max bad packets>
  local l1 l2 okp badp; l1=$(grep '\[axi\]\[HW_FEC\] ts_locked=' "$2"); l2=$(grep '\[axi\]\[HW_FEC\] rate ' "$2")
  okp=$(echo "$l1" | sed -n 's/.* ok_pkts=\([0-9]*\) .*/\1/p'); badp=$(echo "$l1" | sed -n 's/.* bad_pkts=\([0-9]*\) .*/\1/p')
  if echo "$l1" | grep -q 'ts_locked=1 ' && echo "$l2" | grep -q "rate $3 .*fifo_overflow=0" && \
     [ "${okp:-0}" -gt 50 ] && [ "${badp:-999}" -le "$4" ]; then
    ok "decode $1: ${okp} packets, ${badp} bad (${l2#*\] })"
  else bad "decode $1"; echo "  $l1"; echo "  $l2"; fi
}
tps_check "QPSK 2/3 GI 1/32 at ${SNR} dB" "$T/rxaxi.log" 'QPSK rate 2/3 GI 1/32 2K'
# rate gi snr rate-text gi-text interp3(2 MHz) packets rx-fec rx-samples
for cfg in "4 0 ${SNR} 7/8 1/32 0 1200 4 600000" "2 0 ${SNR} 3/4 1/32 0 1200 2 600000" \
           "3 0 ${SNR} 5/6 1/32 0 1200 3 600000" "0 1 ${SNR} 1/2 1/16 0 1200 0 600000" \
           "1 0 8 2/3 1/32 0 1200 1 600000"     "4 0 ${SNR} 7/8 1/32 1 700 4 1400000" \
           "4 2 ${SNR} 7/8 1/8 0 1600 -1 1500000"; do
  set -- $cfg
  bw=6; [ "$6" = 1 ] && bw=2
  tag="r$1_g$2_$3dB_${bw}m_f$8"
  "$T/txcore/tb" "$T/tx_$tag.cs16" "$6" "$1" "$7" 0 0 4096 "$2" >"$T/tx_$tag.log" 2>&1 || bad "tb_tx_core $tag"
  python3 "$D/sim/addnoise.py" "$T/tx_$tag.cs16" "$T/tx_$tag" "$3" >/dev/null 2>&1 || bad "addnoise.py $tag"
  "$T/rxaxi/tb" "$T/tx_${tag}_$3dB.cs16" 0 "$2" "$8" "$6" 2 "$9" >"$T/rx_$tag.log" 2>&1
  how="rate from TPS"; [ "$8" = -1 ] && how="auto search"
  tps_check "QPSK $4 GI $5 ${bw} MHz at $3 dB" "$T/rx_$tag.log" "QPSK rate $4 GI $5 2K"
  maxbad=0; [ "$3" -lt 15 ] && maxbad=1000000
  fec_check "QPSK $4 GI $5 ${bw} MHz at $3 dB, $how" "$T/rx_$tag.log" "$4" "$maxbad"
  rm -f "$T/tx_$tag.cs16" "$T/tx_${tag}_$3dB.cs16"
done

# 16-QAM and 64-QAM (CAP_VER bit 6, CTRL[15:14]; tb_tx_core 9th arg, tb_dvbt_rx_axi 8th arg).
# A QAM symbol carries 2x (16-QAM) or 3x (64-QAM) the Viterbi steps of QPSK, up to 7938 for 64-QAM
# 7/8: the FEC clock runs at 5x the sample clock here (10560 steps per 6 MHz symbol; 7.3x in hardware).
# mod rate gi snr mod-text rate-text interp3(2 MHz) packets rx-fec rx-samples
for cfg in "1 0 0 ${SNR} 16-QAM 1/2 0 2400 0 600000" "1 2 0 ${SNR} 16-QAM 3/4 0 2400 2 600000" \
           "1 1 2 ${SNR} 16-QAM 2/3 0 2400 -1 1500000" "1 4 0 23 16-QAM 7/8 1 1400 4 1400000" \
           "2 1 0 25 64-QAM 2/3 0 3000 1 600000"         "2 4 0 28 64-QAM 7/8 0 3000 4 600000"; do
  set -- $cfg
  bw=6; [ "$7" = 1 ] && bw=2
  tag="m$1_r$2_g$3_$4dB_${bw}m_f$9"
  gtxt=$(echo "1/32 1/16 1/8 1/4" | cut -d' ' -f$(( $3 + 1 )))
  "$T/txcore/tb" "$T/tx_$tag.cs16" "$7" "$2" "$8" 0 0 4096 "$3" "$1" >"$T/tx_$tag.log" 2>&1 || bad "tb_tx_core $tag"
  python3 "$D/sim/addnoise.py" "$T/tx_$tag.cs16" "$T/tx_$tag" "$4" >/dev/null 2>&1 || bad "addnoise.py $tag"
  "$T/rxaxi/tb" "$T/tx_${tag}_$4dB.cs16" 0 "$3" "$9" "$7" 5 "${10}" "$1" >"$T/rx_$tag.log" 2>&1
  how="rate from TPS"; [ "$9" = -1 ] && how="auto search"
  tps_check "$5 $6 GI $gtxt ${bw} MHz at $4 dB" "$T/rx_$tag.log" "$5 rate $6 GI $gtxt 2K"
  fec_check "$5 $6 GI $gtxt ${bw} MHz at $4 dB, $how" "$T/rx_$tag.log" "$6" 0
  # MER with the QAM slicer: like QPSK, about 1 dB under the SNR
  mq=$(sed -n 's/.*\[HW_FEC\] MER .*-> MER \([0-9.]*\) dB.*/\1/p' "$T/rx_$tag.log")
  # (6 MHz GI 1/32 only: at 2 MHz the 3x decimator filters out 2/3 of the noise, about 4.8 dB more;
  # at GI 1/8 the estimate reads about 1.5 dB lower in QPSK too)
  if [ "$bw" != 6 ] || [ "$3" != 0 ]; then
    [ -n "$mq" ] && ok "MER $5 $6 GI $gtxt ${bw} MHz at $4 dB: $mq dB (reported)" || bad "MER $5 $6 at $4 dB: none"
  elif [ -n "$mq" ] && awk -v m="$mq" -v s="$4" 'BEGIN { exit !(m >= s - 1.6 && m <= s - 0.3) }'; then
    ok "MER $5 $6 at $4 dB: $mq dB"
  else bad "MER $5 $6 at $4 dB: '$mq' (window $4 - 1.6 .. $4 - 0.3)"; fi
  rm -f "$T/tx_$tag.cs16" "$T/tx_${tag}_$4dB.cs16"
done

# 5. QAM golden vectors (one TPS frame each) through the demapper and deinterleaver RTL
vb --Mdir "$T/vdemap" --top-module dvbt_qam_demap -GW=20 -CFLAGS -DTB_DEMAP rtl/dvbt_qam_demap.v \
  "$D/sim/tb_qam_vectors.cpp" -o tb >"$T/vdemap_build.log" 2>&1 || bad "build tb_qam_vectors (demap)"
vb --Mdir "$T/vdeint" --top-module sym_deinterleaver -CFLAGS -DTB_DEINT rtl/sym_deinterleaver.v \
  "$D/sim/tb_qam_vectors.cpp" -o tb >"$T/vdeint_build.log" 2>&1 || bad "build tb_qam_vectors (deint)"
for cfg in "1 16qam 20" "2 64qam 25"; do
  set -- $cfg
  "$T/txcore/tb" "$T/vec_$2.cs16" 0 1 1500 0 0 4096 0 "$1" >/dev/null 2>&1 || bad "tb_tx_core vectors $2"
  python3 "$D/sim/addnoise.py" "$T/vec_$2.cs16" "$T/vec_$2" "$3" >/dev/null 2>&1
  python3 "$D/sim/grdtv/make_qam_vectors.py" "$T/vec_$2_$3dB.cs16" "$T/vec_$2" --mod "$2" --rate 2/3 \
    --source tb_tx_core --snr "$3" >"$T/vec_$2.log" 2>&1 || bad "make_qam_vectors $2"
  for b in vdemap vdeint; do
    r=$("$T/$b/tb" "$T/vec_$2" 2>&1 | tail -1)
    echo "$r" | grep -q PASS && ok "golden vectors $2 at $3 dB: ${r#*: }" || { bad "golden vectors $2 ($b)"; echo "  $r"; }
  done
  rm -f "$T/vec_$2.cs16" "$T/vec_$2_$3dB.cs16"
done

# 6. gi_sync against the guard interval: it must lock on the matching GI and stay unlocked on a wrong one.
#    The receiver daemon's fast GI search (app/dvbt/src/dvbt_gi_search.h) relies on exactly this.
vb --Mdir "$T/gisync" --top-module gi_sync rtl/gi_sync.v "$D/sim/tb_gi_sync.cpp" -o tb >"$T/gisync_build.log" 2>&1 \
  || bad "build tb_gi_sync"
gi_match=0; gi_wrong=0; : >"$T/gisync.log"
for g in 0 1 2 3; do
  "$T/txcore/tb" "$T/gi_$g.cs16" 0 0 500 0 0 4096 "$g" >/dev/null 2>&1 || bad "tb_tx_core GI $g"
  python3 "$D/sim/addnoise.py" "$T/gi_$g.cs16" "$T/gi_$g" 6 >/dev/null 2>&1 || bad "addnoise.py GI $g"
  n=$(( $(stat -c %s "$T/gi_${g}_6dB.cs16") / 4 ))
  for sel in 0 1 2 3; do
    r=$("$T/gisync/tb" "$T/gi_${g}_6dB.cs16" "$T/gi_out.cs16" "$sel" 0 "$n" 2>/dev/null | grep "^Locked")
    echo "signal GI $g, gi_sel $sel: $r" >>"$T/gisync.log"
    if [ "$g" = "$sel" ]; then echo "$r" | grep -q YES && gi_match=$((gi_match + 1))
    else echo "$r" | grep -q NO && gi_wrong=$((gi_wrong + 1)); fi
  done
  rm -f "$T/gi_$g.cs16" "$T/gi_${g}_6dB.cs16" "$T/gi_out.cs16"
done
[ $gi_match = 4 ] && ok "gi_sync locks on the matching GI (4 of 4, 6 dB SNR)" || { bad "gi_sync matching GI ($gi_match of 4)"; cat "$T/gisync.log"; }
[ $gi_wrong = 12 ] && ok "gi_sync stays unlocked on a wrong GI (12 of 12, 6 dB SNR)" || { bad "gi_sync wrong GI ($gi_wrong of 12 unlocked)"; cat "$T/gisync.log"; }

# 7. DVB-T2 symbol mode (TX CTRL[14], CAP_VER bit 6). tb_t2_tx_core builds T2 frames (256-QAM cells
#    unless said otherwise), drives the core and prints the error vector magnitude of the output
#    against the expected signal after removing one gain and the delay; it fails above -60 dB, on
#    any underrun inside the stream, on a wrong P1 level, on a clip or a wrong counter.
gcc -std=c99 -Wall -Wextra -pedantic -fsyntax-only -x c "$TOP/app/dvbt/src/dvbt2_symword.h" >"$T/t2_c99.log" 2>&1 \
  && ok "dvbt2_symword.h is valid C99" || { bad "dvbt2_symword.h as C99"; head -5 "$T/t2_c99.log"; }
vb --Mdir "$T/t2core" --top-module dvbt_tx_core rtl/dvbt_tx_core.v rtl/dvbt_tx_fec.v rtl/dvbt_tx_tps.v rtl/interp3_fir.v \
  "$D/sim/tb_t2_tx_core.cpp" -o tb >"$T/t2core_build.log" 2>&1 || bad "build tb_t2_tx_core"
vb --Mdir "$T/t2axi" --top-module dvbt_tx_axi -CFLAGS -DT2_TB_AXI $TX "$D/sim/tb_t2_tx_core.cpp" -o tb >"$T/t2axi_build.log" 2>&1 \
  || bad "build tb_t2_tx_core (dvbt_tx_axi)"
t2n=0
t2_check() {   # <label> <t2core|t2axi> <bench options...>
  local label=$1 tb=$2 v; shift 2; t2n=$((t2n + 1))
  "$T/$tb/tb" "$@" >"$T/t2_$t2n.log" 2>&1
  v=$(grep 'VERDICT' "$T/t2_$t2n.log")
  if echo "$v" | grep -q 'VERDICT: PASS'; then ok "T2 symbol mode, $label: ${v#*PASS  }"
  else bad "T2 symbol mode, $label (t2_$t2n.log)"; grep -E 'FAIL|core:' "$T/t2_$t2n.log" | head -6; fi
}
for g in 0 1 2 3; do
  gtxt=$(echo "1/32 1/16 1/8 1/4" | cut -d' ' -f$(( g + 1 )))
  t2_check "GI $gtxt 1x, 3 frames" t2core --gi $g
  t2_check "GI $gtxt x3, 3 frames" t2core --gi $g --interp3
done
t2_check "GI 1/4 PP1 16-QAM 1x" t2core --gi 3 --pp 1 --mod 1 --symbols 12
t2_check "GI 1/32 PP7 QPSK 1x, 5 short frames" t2core --gi 0 --pp 7 --mod 0 --symbols 7 --frames 5
t2_check "GI 1/32 1x, 16-sample window" t2core --gi 0 --win 2
t2_check "GI 1/16 x3, 8-sample window" t2core --gi 1 --win 1 --interp3
t2_check "GI 1/32 1x, gaps in the DAC requests and IFFT back-pressure" t2core --gi 0 --stress
t2_check "GI 1/8 x3, gaps in the DAC requests and IFFT back-pressure" t2core --gi 2 --stress --interp3
t2_check "GI 1/32 1x, IFFT latency of 2000 clocks" t2core --gi 0 --lat 2000
t2_check "GI 1/32 1x, DMA underrun in the second frame" t2core --gi 0 --test underrun
t2_check "GI 1/4 1x, DMA underrun in the second frame" t2core --gi 3 --test underrun
t2_check "GI 1/32 1x, stray words and a missing record" t2core --gi 0 --test errors
t2_check "GI 1/32 1x through the AXI registers" t2axi --gi 0
t2_check "GI 1/16 x3 with window through the AXI registers" t2axi --gi 1 --interp3 --win 2
# against gr-dtv's own transmitted samples, when GNU Radio is there
if python3 -c 'from gnuradio import dtv' >/dev/null 2>&1; then
  PYTHONWARNINGS=ignore python3 "$D/sim/grdtv/grdtv_t2_tx.py" "$T/t2_gr.cf32" --mod 16qam --rate 2/3 --gi 1/32 --pp 4 \
    --symbols 20 --frames 3 --dump "$T/t2_gr" >"$T/t2_gr.log" 2>&1 || bad "grdtv_t2_tx.py"
  fb=$(python3 -c "import json; print(json.load(open('$T/t2_gr/t2_dims.json'))['fecblocks'])" 2>/dev/null)
  t2_check "gr-dtv samples, 16-QAM 2/3 GI 1/32 1x" t2core --gi 0 --pp 4 --mod 1 --rate 2 --blocks "${fb:-9}" --symbols 20 --grdtv "$T/t2_gr"
  t2_check "gr-dtv samples, 16-QAM 2/3 GI 1/32 x3" t2core --gi 0 --pp 4 --mod 1 --rate 2 --blocks "${fb:-9}" --symbols 20 --grdtv "$T/t2_gr" --interp3
  rm -rf "$T/t2_gr" "$T/t2_gr.cf32"
else
  echo "SKIP  T2 symbol mode against gr-dtv samples (GNU Radio gr-dtv not installed)"
fi

[ $fail = 0 ] && echo "ALL PASS" || echo "SOME CHECKS FAILED (logs in $T)"
exit $fail
