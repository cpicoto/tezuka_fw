#!/usr/bin/env bash
# DVB-T RTL checks (Linux or WSL with Verilator 5 and python3 + numpy). Self-contained: no captures needed.
#   1. Verilator lint of the RX and TX cores, with and without the HW FEC
#   2. TX FEC bit-exact against app/dvbt/src/dvbt_tx_fec.h, RS(204,188) error torture
#   3. MER end to end: the TX core's own 6 MHz output plus white noise at 20 dB SNR, through the RX
#      core (tb_full_pl) and through the AXI wrapper with HW FEC (tb_dvbt_rx_axi); both must lock and
#      read the MER inside MER_LO..MER_HI (about 0.9 dB under the SNR with the unsmoothed estimator)
#
#   fpga/dvbt/sim/run_checks.sh            (build products in ${TMPDIR:-/tmp}/dvbt_rtl_checks)
set -uo pipefail
D="$(cd "$(dirname "$0")/.." && pwd)"            # fpga/dvbt
TOP="$(cd "$D/../.." && pwd)"                     # repository root
T="${TMPDIR:-/tmp}/dvbt_rtl_checks"; mkdir -p "$T"; cd "$D"
SNR=20; MER_LO=18.5; MER_HI=19.7
V="verilator --cc --exe --build -j 0 -O3 -Wno-fatal -Wno-lint -Wno-style -Irtl -CFLAGS -O2 -CFLAGS -I$TOP/app/dvbt/src"
RX="rtl/dvbt_rx_axi.v rtl/dvbt_rx_core.v rtl/decim3_fir.v rtl/gi_sync.v rtl/pilot_eq.v rtl/sym_deinterleaver.v \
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

# 2. FEC benches
$V --Mdir "$T/txfec" --top-module dvbt_tx_fec rtl/dvbt_tx_fec.v "$D/sim/tb_dvbt_tx_fec.cpp" -o tb >"$T/txfec_build.log" 2>&1 \
  || bad "build tb_dvbt_tx_fec"
"$T/txfec/tb" >"$T/txfec.log" 2>&1 && ok "tb_dvbt_tx_fec (TX FEC bit-exact)" || { bad "tb_dvbt_tx_fec"; tail -3 "$T/txfec.log"; }
$V --Mdir "$T/rs204" --top-module dvbt_rx_rs204 rtl/dvbt_rx_rs204.v "$D/sim/tb_dvbt_rx_rs204.cpp" -o tb >"$T/rs204_build.log" 2>&1 \
  || bad "build tb_dvbt_rx_rs204"
"$T/rs204/tb" >"$T/rs204.log" 2>&1 && ok "tb_dvbt_rx_rs204 (RS 0..9 error torture)" || { bad "tb_dvbt_rx_rs204"; tail -3 "$T/rs204.log"; }

# 3. MER end to end
$V --Mdir "$T/txcore" --top-module dvbt_tx_core rtl/dvbt_tx_core.v rtl/dvbt_tx_fec.v rtl/dvbt_tx_tps.v rtl/interp3_fir.v \
  "$D/sim/tb_tx_core.cpp" -o tb >"$T/txcore_build.log" 2>&1 || bad "build tb_tx_core"
"$T/txcore/tb" "$T/tx6.cs16" 0 1 3000 >"$T/txcore.log" 2>&1 || bad "tb_tx_core (6 MHz, 3000 packets)"
python3 "$D/sim/addnoise.py" "$T/tx6.cs16" "$T/tx6" "$SNR" >"$T/noise.log" 2>&1 || bad "addnoise.py"
NOISY="$T/tx6_${SNR}dB.cs16"

$V --Mdir "$T/fullpl" --top-module dvbt_rx_core $RXCORE "$D/sim/tb_full_pl.cpp" -o tb >"$T/fullpl_build.log" 2>&1 \
  || bad "build tb_full_pl"
"$T/fullpl/tb" "$NOISY" "$T/fullpl.s8" 0 3000000 0 0 0 0 >"$T/fullpl.log" 2>&1
m=$(sed -n 's/^MER (FPGA) *: \([0-9.]*\) dB.*/\1/p' "$T/fullpl.log")
if grep -q 'EQ locked: YES' "$T/fullpl.log" && [ -n "$m" ] && \
   awk -v m="$m" -v lo="$MER_LO" -v hi="$MER_HI" 'BEGIN { exit !(m >= lo && m <= hi) }'; then
  ok "tb_full_pl MER ${m} dB at ${SNR} dB SNR (window ${MER_LO}..${MER_HI})"
else
  bad "tb_full_pl MER '${m}' at ${SNR} dB SNR (window ${MER_LO}..${MER_HI})"; tail -8 "$T/fullpl.log"
fi

$V --Mdir "$T/rxaxi" --top-module dvbt_rx_axi $RX "$D/sim/tb_dvbt_rx_axi.cpp" -o tb >"$T/rxaxi_build.log" 2>&1 \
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

# TPS (CAP_VER bit 4) and every code rate (CAP_VER bit 5): the receiver reads the transmitter's
# parameters, and decodes the stream with the code rate set from them (as dvbt_rx_daemon does).
# tb_tx_core args: out interp3 rate(0..4 = 1/2..7/8) packets stress win gain gi.
# tb_dvbt_rx_axi args: in start gi fec(0..4, -1 = auto search from 1/2) decim3 fec_clk/iq_clk samples.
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

[ $fail = 0 ] && echo "ALL PASS" || echo "SOME CHECKS FAILED (logs in $T)"
exit $fail
