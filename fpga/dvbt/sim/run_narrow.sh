#!/bin/bash
# Narrow channels (62.5 to 667 kHz) and 1 MHz on the clock of 6 MHz: the transmitter core with the CIC interpolator behind the 3x FIR
# into the receiver with the CIC decimator in front of its 3x FIR, QPSK rate 1/2, guard interval 1/32.
#   sim/run_narrow.sh ["R:shift_tx:shift_rx:snr ..."]     default: the ratios of 250 kHz to 1 MHz
# The noise goes in at the DAC rate, over the whole of it: in the channel the ratio is 3 * R better.
# R = 32 (62.5 kHz) takes about 70 million clocks for 300 packets.
set -u
D="$(cd "$(dirname "$0")/.." && pwd)"; TOP="$(cd "$D/../.." && pwd)"
T="${TMPDIR:-/tmp}/dvbt_narrow"; mkdir -p "$T"; cd "$D"
V="verilator --cc --exe --build -j 0 -O3 -Wno-fatal -Wno-lint -Wno-style -Irtl -CFLAGS -O2 -CFLAGS -I$TOP/app/dvbt/src"
vb() { $V "$@" || $V "$@"; }
fails=0
ok()  { echo "PASS  $*"; }
bad() { echo "FAIL  $*"; fails=$((fails + 1)); }
RX="rtl/dvbt_rx_axi.v rtl/dvbt_rx_core.v rtl/rx_slide.v rtl/decim3_fir.v rtl/cic_decim.v rtl/gi_sync.v rtl/pilot_eq.v rtl/dvbt_qam_demap.v rtl/sym_deinterleaver.v \
    rtl/dvbt_rx_fec.v rtl/dvbt_rx_depunc.v rtl/dvbt_rx_viterbi.v rtl/dvbt_rx_sync_forney.v rtl/dvbt_rx_rs204.v \
    rtl/dvbt_async_fifo.v rtl/dvbt_cdc_bus.v rtl/dvbt2_p1_detect.v rtl/dvbt2_p1_gate.v rtl/dvbt2_delay.v rtl/dvbt2_eq.v"
vb --Mdir "$T/cic" --top-module tb_cic sim/tb_cic.v rtl/cic_interp.v rtl/cic_decim.v "$D/sim/tb_cic.cpp" -o tb >"$T/cic_build.log" 2>&1 || bad "build tb_cic"
vb --Mdir "$T/slide" --top-module rx_slide rtl/rx_slide.v "$D/sim/tb_rx_slide.cpp" -o tb >"$T/slide_build.log" 2>&1 || bad "build tb_rx_slide"
"$T/slide/tb" || fails=$((fails + 1))
for a in "4 6 8" "8 9 12" "16 12 16" "32 15 20" "6 8 11" "3 5 7" "2 3 4"; do
  for f in "0.02 0" "0.139 0" "0.1 1" "0.1 2" "0.1 3"; do
    l=$("$T/cic/tb" $a $f) && ok "tb_cic ${l% OK}" || bad "tb_cic $l"
  done
done
vb --Mdir "$T/txcore" --top-module dvbt_tx_core rtl/dvbt_tx_core.v rtl/dvbt_tx_fec.v rtl/dvbt_tx_tps.v rtl/interp3_fir.v rtl/cic_interp.v \
  "$D/sim/tb_tx_core.cpp" -o tb >"$T/txcore_build.log" 2>&1 || bad "build tb_tx_core"
vb --Mdir "$T/rxaxi" --top-module dvbt_rx_axi $RX "$D/sim/tb_dvbt_rx_axi.cpp" -o tb >"$T/rxaxi_build.log" 2>&1 || bad "build tb_dvbt_rx_axi"
for cfg in ${1:-2:3:4:20 3:5:7:20 4:6:8:20 6:8:11:20 8:9:12:20}; do
  IFS=: read -r R stx srx snr <<<"$cfg"
  tag="cic$R"
  CIC_RATIO=$R CIC_SHIFT=$stx "$T/txcore/tb" "$T/$tag.cs16" 1 0 300 >"$T/tx_$tag.log" 2>&1 || bad "tb_tx_core R=$R"
  python3 "$D/sim/addnoise.py" "$T/$tag.cs16" "$T/$tag" "$snr" >/dev/null 2>&1 || bad "addnoise.py R=$R"
  n=$(( $(stat -c %s "$T/${tag}_${snr}dB.cs16") / 4 ))
  CIC_RATIO=$R CIC_SHIFT=$srx "$T/rxaxi/tb" "$T/${tag}_${snr}dB.cs16" 0 0 0 1 2 "$n" >"$T/rx_$tag.log" 2>&1
  l1=$(grep '\[axi\]\[HW_FEC\] ts_locked=' "$T/rx_$tag.log"); l2=$(grep '\[axi\]\[HW_FEC\] rate ' "$T/rx_$tag.log")
  okp=$(echo "$l1" | sed -n 's/.* ok_pkts=\([0-9]*\) .*/\1/p'); badp=$(echo "$l1" | sed -n 's/.* bad_pkts=\([0-9]*\) .*/\1/p')
  clip=$(grep -o 'clip[^,]*' "$T/tx_$tag.log" | tail -1)
  if echo "$l1" | grep -q 'ts_locked=1 ' && [ "${okp:-0}" -gt 50 ] && [ "${badp:-999}" -eq 0 ]; then
    ok "x$((3 * R)) (CIC $R): ${okp} packets, 0 bad at $snr dB over the DAC rate ($clip; ${l2#*\] })"
  else bad "x$((3 * R)) (CIC $R)"; echo "  $l1"; echo "  $l2"; tail -3 "$T/tx_$tag.log"; fi
  rm -f "$T/$tag.cs16" "$T/${tag}_${snr}dB.cs16"
done
[ "$fails" = 0 ] && echo "ALL NARROW CHANNEL CHECKS PASSED" || echo "$fails FAILED"
exit $((fails > 0))
