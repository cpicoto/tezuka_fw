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
    rtl/dvbt_rx_fec.v rtl/dvbt_rx_depunc.v rtl/dvbt_rx_viterbi.v rtl/dvbt_rx_sync_forney.v rtl/dvbt_rx_rs204.v"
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

# TPS (CAP_VER bit 4): the receiver reads the transmitter's parameters, also for a code rate
# it cannot decode. tb_tx_core arg 3 = TPS code rate (0..4 = 1/2..7/8), arg 8 = GI (0..3).
tps_check() {   # <label> <tx log> <expect regex>
  local line; line=$(grep '\[axi\]\[TPS\]' "$2")
  if echo "$line" | grep -q 'PASS' && echo "$line" | grep -qE "$3"; then ok "TPS $1: ${line#*frame_num=? }"
  else bad "TPS $1"; echo "  $line"; fi
}
tps_check "QPSK 2/3 GI 1/32 at ${SNR} dB" "$T/rxaxi.log" 'QPSK rate 2/3 GI 1/32 2K'
for cfg in "4 0 ${SNR} 7/8 1/32" "0 1 ${SNR} 1/2 1/16" "1 0 8 2/3 1/32"; do
  set -- $cfg
  "$T/txcore/tb" "$T/tps_$1_$2.cs16" 0 "$1" 1200 0 0 4096 "$2" >"$T/tps_tx_$1_$2.log" 2>&1 || bad "tb_tx_core rate $1 GI $2"
  python3 "$D/sim/addnoise.py" "$T/tps_$1_$2.cs16" "$T/tps_$1_$2" "$3" >/dev/null 2>&1 || bad "addnoise.py rate $1 GI $2"
  "$T/rxaxi/tb" "$T/tps_$1_$2_$3dB.cs16" 0 "$2" >"$T/tps_rx_$1_$2_$3.log" 2>&1
  tps_check "QPSK $4 GI $5 at $3 dB" "$T/tps_rx_$1_$2_$3.log" "QPSK rate $4 GI $5 2K"
done

[ $fail = 0 ] && echo "ALL PASS" || echo "SOME CHECKS FAILED (logs in $T)"
exit $fail
