#!/bin/bash
# DVB-T2 in the narrow channels: dvbt2_mod.h -> transmit core -> 3x FIR -> CIC, then CIC -> 3x FIR -> receive core ->
# dvbt2_demod.h. The transport stream must come out as it went in.
#   sim/run_t2_narrow.sh ["bw:mod:cod:gi:frames:snr:cfo:icfo ..."]
#     WANDER=file: a drifting oscillator, CFOAVG=0..3: averaging of the frequency estimate,
#     SLIDE=1: the LO beside the channel as the board has it (rx_slide.v), -1: on the other side; LOFAULT=1: with
#     the faults of the radio at its LO
#     P1GATE=1, FALSEP1=S,S..: refuse false P1 detections, send some (tb_t2_rx_axi.cpp)
#     mod 0..3 = QPSK to 256-QAM, cod 0..7 = 1/2 3/5 2/3 3/4 4/5 5/6 1/3 2/5, snr in the channel
# The signals run side by side. One frame of 62.5 kHz is 6.7 million clocks.
set -u
D="$(cd "$(dirname "$0")/.." && pwd)"; TOP="$(cd "$D/../.." && pwd)"
T="${TMPDIR:-/tmp}/dvbt_t2narrow"; mkdir -p "$T"; cd "$D"
S="$TOP/app/dvbt/src"; Z="$TOP/app/zynqrx"; ZS="$Z/src/t2fec.cpp $Z/src/t2fec_tables.cpp $Z/src/ldpc.cpp"
V="verilator --cc --exe --build -j 0 -O3 -Wno-fatal -Wno-lint -Wno-style -Irtl -CFLAGS -O2 -CFLAGS -I$S -LDFLAGS -lpthread"
vb() { $V "$@" || $V "$@"; }
RX="rtl/dvbt_rx_axi.v rtl/dvbt_rx_core.v rtl/rx_slide.v rtl/decim3_fir.v rtl/cic_decim.v rtl/gi_sync.v rtl/pilot_eq.v rtl/dvbt_qam_demap.v rtl/sym_deinterleaver.v \
    rtl/dvbt_rx_fec.v rtl/dvbt_rx_depunc.v rtl/dvbt_rx_viterbi.v rtl/dvbt_rx_sync_forney.v rtl/dvbt_rx_rs204.v \
    rtl/dvbt_async_fifo.v rtl/dvbt_cdc_bus.v rtl/dvbt2_p1_detect.v rtl/dvbt2_p1_gate.v rtl/dvbt2_delay.v rtl/dvbt2_eq.v"
vb --Mdir "$T/tx" --top-module dvbt_tx_core -CFLAGS "-std=c++20 -I$Z/include -I$Z/src" rtl/dvbt_tx_core.v rtl/dvbt_tx_fec.v rtl/dvbt_tx_tps.v \
  rtl/interp3_fir.v rtl/cic_interp.v "$D/sim/tb_t2_narrow_tx.cpp" "$S/dvbt2_tx.cpp" $ZS -o tb >"$T/tx_build.log" 2>&1 &
b1=$!
vb --Mdir "$T/rx" --top-module dvbt_rx_axi -GFFT_IN_BITREV=1 -CFLAGS "-std=c++20 -I$Z/include -I$Z/src" $RX "$D/sim/tb_t2_rx_axi.cpp" "$S/dvbt2_rx.cpp" $ZS \
  -o tb >"$T/rx_build.log" 2>&1 &
b2=$!
wait $b1 || { echo "FAIL  build tb_t2_narrow_tx ($T/tx_build.log)"; exit 1; }
wait $b2 || { echo "FAIL  build tb_t2_rx_axi ($T/rx_build.log)"; exit 1; }
one() {
  IFS=: read -r bw mod cod gi frames snr cfo icfo <<<"$1"
  local n; n=$(echo "$1" | tr ':.' '__')
  case $bw in 0.667) cic=3:7;; 0.5) cic=4:8;; 0.333) cic=6:11;; 0.25) cic=8:12;; 0.125) cic=16:16;; 0.0625) cic=32:20;; *) echo "FAIL  no width $bw"; return;; esac
  local sl=""; [ -n "${SLIDE:-}" ] && sl="--slide $(awk -v b="$bw" -v s="$SLIDE" 'BEGIN { h = 0.7 * b * 1e6; if (h < 130000) h = 130000; print s * int(h * 1024 / 6857142.857 + 0.5) }')"
  if ! "$T/tx/tb" "$T/$n.cs16" "$T/$n.ts" "$bw" "$mod" "$cod" "$gi" "$frames" >"$T/tx_$n.log" 2>&1; then
    echo "FAIL  $1 transmit: $(tail -1 "$T/tx_$n.log")"; return; fi
  "$T/rx/tb" "$T/$n.cs16" --ref "$T/$n.ts" --gi "$gi" --snr "$snr" --cfo "$cfo" --icfo "$icfo" --frames $((frames - 2)) --cic $cic --bitrev \
    --words "$T/$n.words" ${WANDER:+--wander "$WANDER"} --cfoavg "${CFOAVG:-0}" ${P1GATE:+--p1gate} $sl ${LOFAULT:+--lo-fault} ${FALSEP1:+--false-p1 "$FALSEP1"} >"$T/rx_$n.log" 2>&1
  if grep -q 'VERDICT: PASS' "$T/rx_$n.log"; then
    echo "PASS  $1: $(sed -n 's/^\[tx\] [0-9.]* MHz: //p' "$T/tx_$n.log"); $(sed -n 's/.*VERDICT: PASS  //p' "$T/rx_$n.log" | sed 's/ (from its byte [0-9]*)//; s/; registers.*//')"
  else echo "FAIL  $1"; grep -E 'FAIL|status|dvbt2_demod' "$T/rx_$n.log" | head -8; fi
  : >"$T/$n.cs16"     # up to 100 MB
}
list="${1:-0.333:0:0:0:5:12:0:0 0.333:3:3:0:5:30:0.3:0 0.667:0:0:0:5:12:0.2:0 0.667:3:3:0:5:30:0:0 0.5:2:3:0:5:24:1.3:1 0.25:1:2:1:5:20:-1.6:-2 0.125:0:0:0:4:12:0.2:0 0.0625:0:0:0:4:12:0.4:0}"
i=0; for c in $list; do one "$c" >"$T/out_$i" 2>&1 & i=$((i + 1)); done
wait
f=0; for ((k = 0; k < i; k++)); do cat "$T/out_$k"; f=$((f + $(grep -c '^FAIL' "$T/out_$k"))); done
[ "$f" = 0 ] && echo "ALL NARROW DVB-T2 CHECKS PASSED" || echo "$f FAILED"
exit $((f > 0))
