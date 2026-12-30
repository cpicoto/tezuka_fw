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
#   8. DVB-T2 receive front end (docs/t2_rx_front_end.md): rtl/dvbt2_rx_core.v with T2 samples (clean,
#      noise, frequency, timing and sample clock offsets, echo, 2 MHz path), its DMA words through
#      dvbt2_rxword.h and the software back end to the transport stream; decoding thresholds next to
#      the reference receiver's; then front end and search software in a closed loop (tb_t2_rx_lock:
#      offset, guard interval, signal lost and found again)
#   9. The same front end as it is built into the receiver (rtl/dvbt_rx_axi.v, CTRL[16], registers
#      0x4C..0x5C): registers over AXI-Lite, DMA words through app/dvbt/src/dvbt2_demod.h to the
#      transport stream; DVB-T, then DVB-T2, then DVB-T again in one run; a core built without the
#      T2 front end (ENABLE_T2=0)
#  10. DVB-T2 hardware LDPC decoder (sim/run_t2_ldpc.sh, without its frame error rate step)
#  11. DVB-T2 hardware receive back end by itself (sim/run_t2_be.sh)
#  12. The back end as it is built into the receiver (rtl/dvbt_rx_axi.v with ENABLE_T2_BE=1, registers
#      0x60..0x78, decoder clock dclk; docs/t2_rx_back_end.md section 8): lint with and without it,
#      registers over AXI-Lite, L1 from the P2 records, FEC block records to the transport stream;
#      symbol records -> back end -> symbol records -> DVB-T in one run; a core built without it
#  13. FM ATV (DVBT_FM=1): lint, then the receive front end (rtl/fmatv_rx_*.v) and the transmitter
#      (rtl/fmatv_tx_*.v) bit for bit against their C models: NTSC and PAL, missing and damaged records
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
RX="rtl/dvbt_rx_axi.v rtl/dvbt_rx_core.v rtl/rx_slide.v rtl/decim3_fir.v rtl/cic_decim.v rtl/gi_sync.v rtl/pilot_eq.v rtl/dvbt_qam_demap.v rtl/sym_deinterleaver.v \
    rtl/dvbt_rx_fec.v rtl/dvbt_rx_depunc.v rtl/dvbt_rx_viterbi.v rtl/dvbt_rx_sync_forney.v rtl/dvbt_rx_rs204.v \
    rtl/dvbt_async_fifo.v rtl/dvbt_cdc_bus.v rtl/dvbt2_p1_detect.v rtl/dvbt2_p1_gate.v rtl/dvbt2_delay.v rtl/dvbt2_eq.v"
RXCORE="${RX/rtl\/dvbt_rx_axi.v /}"
TX="rtl/dvbt_tx_axi.v rtl/dvbt_tx_core.v rtl/dvbt_tx_fec.v rtl/dvbt_tx_tps.v rtl/interp3_fir.v rtl/cic_interp.v"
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
# The lines above are the receiver with the DVB-T2 front end (ENABLE_T2=1, the default); without it:
for g in 1 0; do
  verilator --lint-only -Wall -Irtl -GENABLE_HW_FEC=$g -GENABLE_T2=0 $RX --top-module dvbt_rx_axi >"$T/lint_rx${g}_not2.log" 2>&1 \
    && ok "lint RX (HW FEC $g, without the T2 front end)" || { bad "lint RX (HW FEC $g, without the T2 front end)"; head -20 "$T/lint_rx${g}_not2.log"; }
done
verilator --lint-only -Wall -Irtl -GENABLE_T2=0 -GFFT_IN_BITREV=1 $RX --top-module dvbt_rx_axi >"$T/lint_rx_bitrev_not2.log" 2>&1 \
  && ok "lint RX (without the T2 front end, FFT_IN_BITREV=1)" || { bad "lint RX (without the T2 front end, FFT_IN_BITREV=1)"; head -20 "$T/lint_rx_bitrev_not2.log"; }

# 1b. DVB-T2: P1 detections at the wrong time are refused (docs/t2_rx_front_end.md, dvbt2_p1_gate.v)
bash "$D/sim/run_p1_gate.sh" >"$T/p1_gate.log" 2>&1 && ok "dvbt2_p1_gate: $(grep -c '^PASS' "$T/p1_gate.log") cases" || { bad "dvbt2_p1_gate"; tail -20 "$T/p1_gate.log"; }

# 2. FEC benches
vb --Mdir "$T/txfec" --top-module dvbt_tx_fec rtl/dvbt_tx_fec.v "$D/sim/tb_dvbt_tx_fec.cpp" -o tb >"$T/txfec_build.log" 2>&1 \
  || bad "build tb_dvbt_tx_fec"
"$T/txfec/tb" >"$T/txfec.log" 2>&1 && ok "tb_dvbt_tx_fec (TX FEC bit-exact)" || { bad "tb_dvbt_tx_fec"; tail -3 "$T/txfec.log"; }
vb --Mdir "$T/rs204" --top-module dvbt_rx_rs204 rtl/dvbt_rx_rs204.v "$D/sim/tb_dvbt_rx_rs204.cpp" -o tb >"$T/rs204_build.log" 2>&1 \
  || bad "build tb_dvbt_rx_rs204"
"$T/rs204/tb" >"$T/rs204.log" 2>&1 && ok "tb_dvbt_rx_rs204 (RS 0..9 error torture)" || { bad "tb_dvbt_rx_rs204"; tail -3 "$T/rs204.log"; }

# 3. MER end to end
vb --Mdir "$T/txcore" --top-module dvbt_tx_core rtl/dvbt_tx_core.v rtl/dvbt_tx_fec.v rtl/dvbt_tx_tps.v rtl/interp3_fir.v rtl/cic_interp.v \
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

# 4b. Frequency offset at and across half a carrier spacing, where the fractional estimate of gi_sync is
# at the end of its range: it must follow the offset on, not jump back by a whole carrier (the lock is lost then).
# sim/addoffset.py arguments: offset in carriers at the start and at the end of the signal
if "$T/txcore/tb" "$T/tx_half.cs16" 0 0 1200 0 0 4096 0 >"$T/tx_half.log" 2>&1; then
  for cfg in "0 0 12" "0.5 0.5 12" "-0.5 -0.5 12" "0.5 0.5 6" "2.5 2.5 12" "-7.5 -7.5 12" "0.4 1.8 12" "-0.4 -1.8 12"; do
    set -- $cfg
    ( n="half_$1_$2_$3"
      python3 "$D/sim/addoffset.py" "$T/tx_half.cs16" "$T/$n.cs16" "$1" "$2" \
        && python3 "$D/sim/addnoise.py" "$T/$n.cs16" "$T/$n" "$3" >/dev/null \
        && "$T/rxaxi/tb" "$T/${n}_$3dB.cs16" 0 0 0 0 2 600000 >"$T/rx_$n.log" 2>&1
      rm -f "$T/$n.cs16" "$T/${n}_$3dB.cs16" ) &
  done; wait
  for cfg in "0 0 12" "0.5 0.5 12" "-0.5 -0.5 12" "0.5 0.5 6" "2.5 2.5 12" "-7.5 -7.5 12" "0.4 1.8 12" "-0.4 -1.8 12"; do
    set -- $cfg
    fec_check "QPSK 1/2 GI 1/32 at $3 dB, frequency offset $1 to $2 carriers" "$T/rx_half_$1_$2_$3.log" 1/2 0
  done
  rm -f "$T/tx_half.cs16"
else bad "tb_tx_core for the frequency offsets"; fi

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
vb --Mdir "$T/t2core" --top-module dvbt_tx_core rtl/dvbt_tx_core.v rtl/dvbt_tx_fec.v rtl/dvbt_tx_tps.v rtl/interp3_fir.v rtl/cic_interp.v \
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

# 8. DVB-T2 receive front end (docs/t2_rx_front_end.md): rtl/dvbt2_rx_core.v = decimator, P1 detector,
#    gi_sync in its T2 frame mode, channel estimate from the P2 pilots. tb_t2_rx_core feeds it T2
#    samples from our own transmitter model (grdtv/t2_tx_model.cpp), impaired, takes the DMA words,
#    unpacks them with app/dvbt/src/dvbt2_rxword.h, runs the software back end (dvbt2_rx_l1,
#    dvbt2_rx_frame) and passes only when the transport stream equals the transmitter's input.
#    Then the lowest SNR at which each mode decodes, next to what the floating point reference
#    receiver (grdtv/t2_rx_model.cpp) needs on the same samples: the implementation loss.
Z="$TOP/app/zynqrx"; ZS="$Z/src/t2fec.cpp $Z/src/t2fec_tables.cpp $Z/src/ldpc.cpp"
T2RX="rtl/dvbt2_rx_core.v rtl/dvbt2_p1_detect.v rtl/dvbt2_delay.v rtl/dvbt2_eq.v rtl/gi_sync.v rtl/decim3_fir.v"
gcc -std=c99 -Wall -Wextra -pedantic -fsyntax-only -x c "$TOP/app/dvbt/src/dvbt2_rxword.h" >"$T/t2rx_c99.log" 2>&1 \
  && ok "dvbt2_rxword.h is valid C99" || { bad "dvbt2_rxword.h as C99"; head -5 "$T/t2rx_c99.log"; }
mkdir -p "$T/t2rx_tab"
if g++ -std=c++17 -O1 -I "$TOP/app/dvbt/src" "$D/sim/gen_t2_rx_tables.cpp" -o "$T/gen_t2_rx_tables" >"$T/t2rx_gen.log" 2>&1 \
   && "$T/gen_t2_rx_tables" "$T/t2rx_tab" >>"$T/t2rx_gen.log" 2>&1 \
   && ( for v in dvbt2_pilot_init dvbt2_recip_init dvbt2_p1rot_init; do diff -q "$T/t2rx_tab/$v.vh" "rtl/$v.vh" >>"$T/t2rx_gen.log" 2>&1 || exit 1; done ); then
  ok "T2 RX tables in rtl/ equal the ones generated from dvbt2_frame.h"
else bad "T2 RX tables (gen_t2_rx_tables.cpp against rtl/dvbt2_*_init.vh)"; tail -3 "$T/t2rx_gen.log"; fi
verilator --lint-only -Wall -Irtl $T2RX --top-module dvbt2_rx_core >"$T/lint_t2rx.log" 2>&1 \
  && ok "lint T2 RX (dvbt2_rx_core)" || { bad "lint T2 RX"; head -20 "$T/lint_t2rx.log"; }
verilator --lint-only -Wall -Irtl -GFFT_IN_BITREV=1 $T2RX --top-module dvbt2_rx_core >"$T/lint_t2rx_br.log" 2>&1 \
  && ok "lint T2 RX (FFT_IN_BITREV=1)" || { bad "lint T2 RX (FFT_IN_BITREV=1)"; head -20 "$T/lint_t2rx_br.log"; }
t2rx_ready=1
for m in tx rx; do
  g++ -std=c++20 -O3 -march=native -I "$TOP/app/dvbt/src" -I "$Z/include" -I "$Z/src" "$D/sim/grdtv/t2_${m}_model.cpp" \
    "$TOP/app/dvbt/src/dvbt2_$m.cpp" $ZS -o "$T/t2_${m}_model" -lpthread >"$T/t2_${m}_model_build.log" 2>&1 \
    || { bad "build t2_${m}_model"; t2rx_ready=0; }
done
vb --Mdir "$T/t2rx" --top-module dvbt2_rx_core -CFLAGS "-std=c++20 -I$Z/include -I$Z/src" -LDFLAGS -lpthread $T2RX \
  "$D/sim/tb_t2_rx_core.cpp" "$TOP/app/dvbt/src/dvbt2_rx.cpp" $ZS -o tb >"$T/t2rx_build.log" 2>&1 \
  || { bad "build tb_t2_rx_core"; t2rx_ready=0; }
python3 -c "import sys; sys.path.insert(0, sys.argv[1]); from grdtv_common import test_ts; test_ts(30000).tofile(sys.argv[2])" \
  "$D/sim/grdtv" "$T/t2rx_in.ts" || { bad "test transport stream"; t2rx_ready=0; }
if [ $t2rx_ready = 1 ]; then
  # signals: 5 T2 frames of 8 + 24 symbols each (the first frame is spent on the guard interval lock)
  #          name       mod rate gi pp   text
  T2SIG=("q12   0 0 0 4 QPSK 1/2 GI 1/32 PP4"            "q16   1 2 3 1 16-QAM 2/3 GI 1/4 PP1 (frame closing symbol)" \
         "q64   2 3 0 7 64-QAM 3/4 GI 1/32 PP7 (frame closing symbol)" "q256  3 3 0 4 256-QAM 3/4 GI 1/32 PP4" \
         "q256g 3 3 3 1 256-QAM 3/4 GI 1/4 PP1 (frame closing symbol)" "q16b  1 1 1 2 16-QAM 3/5 GI 1/16 PP2" \
         "q64b  2 2 2 3 64-QAM 2/3 GI 1/8 PP3 (frame closing symbol)"  "q12b  0 3 1 5 QPSK 3/4 GI 1/16 PP5 (frame closing symbol)")
  declare -A T2GI T2TXT
  for s in "${T2SIG[@]}"; do
    set -- $s; n=$1; T2GI[$n]=$4; T2TXT[$n]="${*:6}"
    "$T/t2_tx_model" "$T/t2rx_in.ts" "$T/t2rx_$n.cf32" --mod "$2" --rate "$3" --gi "$4" --pp "$5" --symbols 24 --frames 5 \
      >"$T/t2rx_sig_$n.log" 2>&1 || bad "t2_tx_model $n"
  done
  t2rn=0
  t2rx_check() {   # <signal> <what> <bench options...>
    local n=$1 what=$2 v; shift 2; t2rn=$((t2rn + 1))
    "$T/t2rx/tb" "$T/t2rx_$n.cf32" --ref "$T/t2rx_in.ts" --gi "${T2GI[$n]}" --frames 4 "$@" >"$T/t2rx_$t2rn.log" 2>&1
    v=$(grep 'VERDICT' "$T/t2rx_$t2rn.log")
    if echo "$v" | grep -q 'VERDICT: PASS'; then
      ok "T2 RX, ${T2TXT[$n]}, $what: $(echo "$v" | sed 's/.*PASS  \(.*\) all decoded.*, \(noise [0-9.-]* dB\) below.*/\1, \2 below the cells/')"
    else bad "T2 RX, ${T2TXT[$n]}, $what (t2rx_$t2rn.log)"; grep -E 'FAIL|core:' "$T/t2rx_$t2rn.log" | head -6; fi
  }
  for n in q12 q16 q64 q256 q256g q16b q64b q12b; do t2rx_check $n "clean"; done
  # the receive daemon's software (app/dvbt/src/dvbt2_demod.h) on the words of three of those runs, played
  # one after the other with junk in between: word stream cut anywhere, mode changes, packet alignment
  for n in q16 q64 q12b; do
    "$T/t2rx/tb" "$T/t2rx_$n.cf32" --ref "$T/t2rx_in.ts" --gi "${T2GI[$n]}" --frames 4 --snr 25 --rec "$T/t2rx_$n.u32" >"$T/t2rx_rec_$n.log" 2>&1
  done
  if gcc -O2 -Wall -Wextra -I "$TOP/app/dvbt/src" -c "$TOP/app/dvbt/test/dvbt2_demod_check.c" -o "$T/dvbt2_demod_check.o" >"$T/t2rx_demod.log" 2>&1 \
     && g++ -std=c++20 -O3 -I "$TOP/app/dvbt/src" -I "$Z/include" -I "$Z/src" "$T/dvbt2_demod_check.o" "$TOP/app/dvbt/src/dvbt2_rx.cpp" $ZS \
          -lpthread -o "$T/dvbt2_demod_check" >>"$T/t2rx_demod.log" 2>&1 \
     && "$T/dvbt2_demod_check" "$T/t2rx_q16.u32" "$T/t2rx_q64.u32" "$T/t2rx_q12b.u32" "$T/t2rx_q16.u32" --ref "$T/t2rx_in.ts" \
          --frames 16 --junk 5000 --changes 3 >>"$T/t2rx_demod.log" 2>&1; then
    ok "T2 RX, dvbt2_demod.h on recorded words: $(grep -o '[0-9]* frames (0 bad, [0-9]* broken)' "$T/t2rx_demod.log"), $(grep -o '[0-9]* mode changes' "$T/t2rx_demod.log")"
  else bad "T2 RX, dvbt2_demod.h on recorded words (t2rx_demod.log)"; grep FAIL "$T/t2rx_demod.log" | head -5; fi
  rm -f "$T"/t2rx_*.u32
  t2rx_check q12   "white noise, 2 dB SNR" --snr 2
  t2rx_check q64   "white noise, 17 dB SNR" --snr 17
  t2rx_check q256g "white noise, 22 dB SNR" --snr 22
  t2rx_check q12   "frequency offset 0.37 carriers" --cfo 0.37
  t2rx_check q256  "frequency offset -0.45 carriers, 26 dB SNR" --cfo -0.45 --snr 26
  t2rx_check q16   "frequency offset 3.3 carriers, 3 of them set in the core (ICFO)" --cfo 3.3 --icfo 3
  t2rx_check q64   "timing offset 1234 samples" --lead 1234
  t2rx_check q256g "timing offset 2999 samples, 26 dB SNR" --lead 2999 --snr 26
  t2rx_check q12   "echo -6 dB at 40 samples" --echo 40,-6,70
  t2rx_check q256  "echo -10 dB at 24 samples, 30 dB SNR" --echo 24,-10,120 --snr 30
  t2rx_check q16   "echo -6 dB at 120 samples, 25 dB SNR" --echo 120,-6,70 --snr 25
  t2rx_check q64   "18 dB SNR, 0.45 carriers, 777 samples late, echo -9 dB at 30 samples" --snr 18 --cfo 0.45 --lead 777 --echo 30,-9,200
  t2rx_check q256  "sample clock +20 ppm" --sfo 20
  t2rx_check q12   "sample clock -20 ppm, 3 dB SNR" --sfo -20 --snr 3
  t2rx_check q256  "2 MHz path (x3 decimator), 24 dB SNR" --decim3 --snr 24
  t2rx_check q12b  "2 MHz path (x3 decimator), 6 dB SNR" --decim3 --snr 6
  t2rx_check q16   "a sample every third clock, 12 dB SNR" --gap 2 --snr 12
  t2rx_check q256  "FFT latency 3000 clocks" --lat 3000
  t2rx_check q256  "input 12 dB lower (100 LSB RMS)" --level 100
  t2rx_check q64   "input 5 dB higher (700 LSB RMS, clipping at 2047)" --level 700

  # P1 found 3 to 11 samples earlier than on a clean signal, as filters and echoes do: at GI 1/16 one of these places
  # is the one where an FFT window would start, and no window may start inside a P1
  mkdir -p "$T/p1at"
  "$T/t2_tx_model" "$T/t2rx_in.ts" "$T/t2rx_p1at.cf32" --mod 0 --rate 0 --gi 1 --pp 4 --symbols 24 --frames 7 >"$T/t2rx_sig_p1at.log" 2>&1 || bad "t2_tx_model p1at"
  p1at() {   # <samples after the peak>
    local w="$T/p1at/$1"; mkdir -p "$w"
    sed "s/age == 11'd127/age == 11'd$1/" rtl/dvbt2_p1_detect.v >"$w/dvbt2_p1_detect.v"
    grep -q "age == 11'd$1" "$w/dvbt2_p1_detect.v" || return 1
    vb --Mdir "$w/o" --top-module dvbt2_rx_core -CFLAGS "-std=c++20 -I$Z/include -I$Z/src" -LDFLAGS -lpthread \
      ${T2RX/rtl\/dvbt2_p1_detect.v/$w\/dvbt2_p1_detect.v} "$D/sim/tb_t2_rx_core.cpp" "$TOP/app/dvbt/src/dvbt2_rx.cpp" $ZS -o tb >"$w/build.log" 2>&1 || return 1
    "$w/o/tb" "$T/t2rx_p1at.cf32" --ref "$T/t2rx_in.ts" --gi 1 --frames 5 --snr 25 >"$w/run.log" 2>&1
  }
  p1bad=""
  for a in 116 118 119 120 121 122 124; do p1at $a || p1bad="$p1bad $a"; done
  [ -z "$p1bad" ] && ok "T2 RX, QPSK 1/2 GI 1/16: every frame decodes with the P1 found up to 11 samples early" \
    || bad "T2 RX, GI 1/16, P1 found early: frames lost at$p1bad ($T/p1at)"
  rm -f "$T/t2rx_p1at.cf32"

  # no signal: noise alone must give no P1 and no record
  python3 -c "import sys, numpy as np; r = np.random.default_rng(7); (r.standard_normal(600000) * 0.7).astype(np.float32).tofile(sys.argv[1])" "$T/t2rx_noise.cf32"
  for g in 0 3; do
    c=$("$T/t2rx/tb" "$T/t2rx_noise.cf32" --gi $g 2>&1 | grep '^core:')
    echo "$c" | grep -q ' 0 P1 symbols .* 0 records' && ok "T2 RX, noise only, GI setting $g: no P1 found, no record sent" \
      || { bad "T2 RX, noise only, GI setting $g"; echo "  $c"; }
  done
  rm -f "$T/t2rx_noise.cf32"

  # Thresholds: white noise in steps of 0.25 dB downwards from <start>, on frames 1..4 of the signal,
  # the same noisy samples for the RTL (with gi_sync, P1 detection and all) and for t2_rx_model
  # (told where frame 1 starts). "Decodes" = every FEC block of the 4 frames, stream equal.
  t2rx_thr() {   # <signal> <start SNR>
    local n=$1 gi=${T2GI[$1]} s d i rtl=none mdl=none rdone=0 mdone=0
    local off=$(( 2048 + 32 * (2048 + (2048 >> (5 - gi))) ))
    for i in $(seq 0 31); do
      s=$(awk -v a="$2" -v i="$i" 'BEGIN { printf "%.2f", a - 0.25 * i }'); d="$T/t2rx_thr_${n}_$s.cf32"
      if "$T/t2rx/tb" "$T/t2rx_$n.cf32" --ref "$T/t2rx_in.ts" --gi "$gi" --frames 4 --snr "$s" --dump "$d" --quiet >/dev/null 2>&1; then
        [ $rdone = 0 ] && rtl=$s
      else rdone=1; fi
      if [ $mdone = 0 ]; then
        if "$T/t2_rx_model" "$d" --ref "$T/t2rx_in.ts" --offset "$off" --expect-frames 4 --quiet >/dev/null 2>&1; then mdl=$s; else mdone=1; fi
      fi
      rm -f "$d"
      [ $rdone = 1 ] && [ $mdone = 1 ] && break
    done
    echo "$rtl $mdl" >"$T/t2rx_thr_$n.txt"
  }
  for c in "q12 3" "q16 11" "q64 17.5" "q256 22.5" "q256g 22.5"; do t2rx_thr $c & done; wait
  for n in q12 q16 q64 q256 q256g; do
    read -r rtl mdl <"$T/t2rx_thr_$n.txt"
    if [ "$rtl" != none ] && [ "$mdl" != none ] && awk -v r="$rtl" -v m="$mdl" 'BEGIN { exit !(r - m <= 1.0) }'; then
      ok "T2 RX threshold, ${T2TXT[$n]}: RTL decodes down to $rtl dB SNR, t2_rx_model down to $mdl dB (loss $(awk -v r="$rtl" -v m="$mdl" 'BEGIN { printf "%.2f", r - m }') dB)"
    else bad "T2 RX threshold, ${T2TXT[$n]}: RTL $rtl dB, t2_rx_model $mdl dB (loss above 1 dB, or no decode at the start SNR)"; fi
  done

  # Front end and search software (app/dvbt/src/dvbt2_search.h) in a closed loop, with an FFT that counts
  # samples as the Xilinx xfft does: lock within 5 s from any offset and guard interval, and the full MER
  # after the signal was away. The search as it was before (--old) must fail both, or the bench shows nothing.
  if vb --Mdir "$T/t2lock" --top-module dvbt2_rx_core -CFLAGS "-std=c++20 -O3 -I$Z/include -I$Z/src" -LDFLAGS -lpthread $T2RX \
       "$D/sim/tb_t2_rx_lock.cpp" "$TOP/app/dvbt/src/dvbt2_rx.cpp" $ZS -o tb >"$T/t2lock_build.log" 2>&1; then
    for c in "a 0 0 4" "b 1 2 1"; do
      set -- $c
      "$T/t2_tx_model" "$T/t2rx_in.ts" "$T/t2lock_$1.cf32" --mod "$2" --rate 2 --gi "$3" --pp "$4" --symbols 60 --frames 6 \
        >"$T/t2lock_sig_$1.log" 2>&1 || bad "t2_tx_model t2lock_$1"
    done
    t2lock() {   # <signal> <expected: PASS or FAIL> <what> <bench options...>
      local n=$1 want=$2 what=$3; shift 3
      local l="$T/t2lock_$(echo "$what" | tr -c 'a-z0-9\n' _).log"
      "$T/t2lock/tb" "$T/t2lock_$n.cf32" --max-lock 5.5 --min-mer 23 "$@" >"$l" 2>&1
      if grep -q "VERDICT: $want" "$l"; then
        ok "T2 lock, $what: $(grep -o 'after [0-9.-]* s' "$l" | tr '\n' ' ')/ MER $(grep -o 'end [0-9.-]* dB' "$l" | sed 's/end //' | tr '\n' ' ')"
      else bad "T2 lock, $what ($l)"; cat "$l"; fi
    }
    t2lock a PASS "offset -5.8 carriers, starts on the next guard interval" --cfo -5.826 --gi 1 --seconds 6
    t2lock b PASS "16-qam, offset 4.4 carriers, starts on the next guard interval" --cfo 4.4 --gi 3 --seconds 6
    t2lock a PASS "offset 0.5 carriers" --cfo 0.5 --gi 0 --seconds 4
    t2lock b PASS "16-qam, offset -2.5 carriers, starts on the next guard interval" --cfo -2.5 --gi 3 --seconds 6
    t2lock a PASS "signal away for 33, 54 and 271 ms" --off 60000 --off 100000 --off 500000 --on 3
    t2lock a PASS "signal away for 4, 44 and 163 ms" --off 7655 --off 80586 --off 300060 --on 4 --seconds 4
    t2lock b PASS "16-qam, signal away for 10, 6 and 5 ms" --off 17800 --off 10923 --off 8646 --on 4 --seconds 4
    # Near half a carrier each restart of the core may take the fraction from the other side: a gap of a few
    # frames, and not the 2 to 5 s of a search
    t2lock a PASS "offset 1.5 carriers, core restarted every 1.5 s" --cfo 1.5 --snr 20 --seconds 14.4 --kick 1.5 --max-gap 0.6 --min-mer 17
    t2lock a PASS "offset -0.5 carriers, core restarted every 1.5 s" --cfo -0.5 --snr 20 --seconds 14.4 --kick 1.5 --max-gap 0.6 --min-mer 17
    t2lock a FAIL "offset 0.5 carriers, core restarted, without the correction (must fail)" --cfo 0.5 --snr 20 --seconds 14.4 --kick 1.5 --max-gap 0.6 --min-mer 17 --no-side
    t2lock a FAIL "the old search, offset -5.8 carriers (must fail)" --cfo -5.826 --gi 1 --seconds 6 --old
    t2lock a FAIL "the old search, signal away for 33, 54 and 271 ms (must fail)" --off 60000 --off 100000 --off 500000 --on 3 --old
    rm -f "$T"/t2lock_*.cf32
  else bad "build tb_t2_rx_lock"; fi

  # gr-dtv's transmitter, when GNU Radio is there
  if python3 -c 'from gnuradio import dtv' >/dev/null 2>&1; then
    for c in "16qam 2/3 1/32 4 0 12" "64qam 3/5 1/4 1 3 19"; do
      set -- $c
      rm -rf "$T/t2rx_gr"
      PYTHONWARNINGS=ignore python3 "$D/sim/grdtv/grdtv_t2_tx.py" "$T/t2rx_gr.cf32" --mod "$1" --rate "$2" --gi "$3" --pp "$4" \
        --symbols 24 --frames 5 --dump "$T/t2rx_gr" >"$T/t2rx_gr.log" 2>&1 || bad "grdtv_t2_tx.py $1 $2"
      t2rn=$((t2rn + 1))
      "$T/t2rx/tb" "$T/t2rx_gr.cf32" --ref "$T/t2rx_gr/00_ts.u8" --gi "$5" --frames 4 --snr "$6" >"$T/t2rx_$t2rn.log" 2>&1
      v=$(grep 'VERDICT' "$T/t2rx_$t2rn.log")
      if echo "$v" | grep -q 'VERDICT: PASS'; then
        ok "T2 RX, gr-dtv samples $1 $2 GI $3 PP$4, $6 dB SNR: $(echo "$v" | sed 's/.*PASS  \(.*\) all decoded.*, \(noise [0-9.-]* dB\) below.*/\1, \2 below the cells/')"
      else bad "T2 RX, gr-dtv samples $1 $2 GI $3 PP$4 (t2rx_$t2rn.log)"; grep -E 'FAIL|core:' "$T/t2rx_$t2rn.log" | head -6; fi
    done
    rm -rf "$T/t2rx_gr" "$T/t2rx_gr.cf32"
  else
    echo "SKIP  T2 RX against gr-dtv samples (GNU Radio gr-dtv not installed)"
  fi

  # 9. The T2 front end as built into the receiver: rtl/dvbt_rx_axi.v with CTRL[16] = 1. It shares the
  #    decimator, gi_sync and the FFT port with DVB-T. tb_t2_rx_axi writes and reads the registers over
  #    AXI-Lite on a clock of its own (CTRL, T2_CFG 0x4C, FFT_CFG; STATUS, CFO_INC, SYM_COUNT, DMA_WORDS,
  #    T2_STAT 0x50, T2_P1_PEAK 0x54, T2_REC_COUNT 0x58, T2_DROP 0x5C, polled while the samples run),
  #    gives the DMA words to app/dvbt/src/dvbt2_demod.h and passes only when the transport stream
  #    equals the transmitter's input and the status registers agree with what went over the ports.
  #    With --dvbt it receives a DVB-T signal (HW FEC) before and after the T2 signal, writing CTRL only.
  t2axi_ready=1
  for b in "t2rxaxi" "t2rxaxi_not2 -GENABLE_T2=0" "t2rxaxi_br -GFFT_IN_BITREV=1"; do
    set -- $b
    vb --Mdir "$T/$1" --top-module dvbt_rx_axi ${2:-} -CFLAGS "-std=c++20 -I$Z/include -I$Z/src" -LDFLAGS -lpthread $RX \
      "$D/sim/tb_t2_rx_axi.cpp" "$TOP/app/dvbt/src/dvbt2_rx.cpp" $ZS -o tb >"$T/$1_build.log" 2>&1 \
      || { bad "build tb_t2_rx_axi ($1)"; t2axi_ready=0; }
  done
  if [ $t2axi_ready = 1 ]; then
    t2an=0
    t2axi_check() {   # <build> <signal> <what> <bench options...>
      local b=$1 n=$2 what=$3 v; shift 3; t2an=$((t2an + 1))
      "$T/$b/tb" "$T/t2rx_$n.cf32" --ref "$T/t2rx_in.ts" --gi "${T2GI[$n]}" "$@" >"$T/t2rxaxi_$t2an.log" 2>&1
      v=$(grep 'VERDICT' "$T/t2rxaxi_$t2an.log")
      if echo "$v" | grep -q 'VERDICT: PASS'; then
        ok "T2 RX in dvbt_rx_axi, ${T2TXT[$n]}, $what: $(echo "$v" | sed 's/.*PASS  //; s/ (from its byte [0-9]*)//')"
      else bad "T2 RX in dvbt_rx_axi, ${T2TXT[$n]}, $what (t2rxaxi_$t2an.log)"; grep -E 'FAIL|status' "$T/t2rxaxi_$t2an.log" | head -8; fi
    }
    t2axi_check t2rxaxi q12   "clean"
    t2axi_check t2rxaxi q256  "clean"
    t2axi_check t2rxaxi q64   "white noise, 17 dB SNR" --snr 17
    t2axi_check t2rxaxi q16   "frequency offset 3.3 carriers, 3 of them in T2_CFG" --cfo 3.3 --icfo 3
    t2axi_check t2rxaxi q16b  "frequency offset -2.4 carriers, -2 in T2_CFG, 15 dB SNR, on RX2 (CTRL[5])" --cfo -2.4 --icfo -2 --snr 15 --rx2
    t2axi_check t2rxaxi q256  "2 MHz path (CTRL[4]), 24 dB SNR" --decim3 --snr 24
    t2axi_check t2rxaxi q64   "FFT_CFG 0x0AA9 (FFT scaled by 32, not 64), FFT latency 3000 clocks" --fftcfg 0AA9 --lat 3000
    t2axi_check t2rxaxi_br q256 "core built with FFT_IN_BITREV=1, 26 dB SNR" --bitrev --snr 26
    # DVB-T (QPSK 2/3 at ${SNR} dB, HW FEC), then this T2 signal, then the DVB-T signal again: CTRL writes only
    t2axi_check t2rxaxi q16   "after DVB-T and before DVB-T in one run, P1 threshold 300" --thr 300 --dvbt "$NOISY"
    sw_log="$T/t2rxaxi_$t2an.log"
    t2axi_check t2rxaxi_br q16 "after DVB-T and before DVB-T, core built with FFT_IN_BITREV=1" --bitrev --dvbt "$NOISY"
    # without T2_CFG the same offset must not decode: the register is what takes the whole carriers out
    "$T/t2rxaxi/tb" "$T/t2rx_q16.cf32" --ref "$T/t2rx_in.ts" --gi 3 --cfo 3.3 >"$T/t2rxaxi_noicfo.log" 2>&1
    if grep -q 'VERDICT: FAIL' "$T/t2rxaxi_noicfo.log" && grep -q 'did not find the mode' "$T/t2rxaxi_noicfo.log" \
       && ! grep -q 'T2_REC_COUNT [0-9]*, DMA_WORDS' "$T/t2rxaxi_noicfo.log"; then
      ok "T2 RX in dvbt_rx_axi, 3.3 carriers of offset with T2_CFG left at 0: records come, L1 does not decode (as it must)"
    else bad "T2 RX in dvbt_rx_axi, offset without T2_CFG (t2rxaxi_noicfo.log)"; fi
    # a core built without the T2 front end: no capability bit, the registers read 0, and DVB-T gives the
    # same words as the core with the front end gave before it was ever put in T2 mode
    "$T/t2rxaxi_not2/tb" "$T/t2rx_q16.cf32" --ref "$T/t2rx_in.ts" --no-t2 --dvbt "$NOISY" >"$T/t2rxaxi_not2.log" 2>&1
    v=$(grep 'VERDICT' "$T/t2rxaxi_not2.log")
    echo "$v" | grep -q 'VERDICT: PASS' && ok "dvbt_rx_axi built with ENABLE_T2=0: ${v#*PASS  }" \
      || { bad "dvbt_rx_axi built with ENABLE_T2=0 (t2rxaxi_not2.log)"; grep FAIL "$T/t2rxaxi_not2.log" | head -5; }
    a0=$(grep '^dvbt\[A\]' "$T/t2rxaxi_not2.log"); a1=$(grep '^dvbt\[A\]' "$sw_log"); b1=$(grep '^dvbt\[B\]' "$sw_log")
    if [ -n "$a0" ] && [ "$a0" = "$a1" ] && [ "${a1#*: }" = "${b1#*: }" ]; then
      ok "DVB-T words equal with and without the T2 front end, and before and after T2 mode: ${a0#*ts_locked=1 }"
    else bad "DVB-T words with / without the T2 front end, before / after T2 mode"; echo "  $a0"; echo "  $a1"; echo "  $b1"; fi
  fi
  rm -f "$T"/t2rx_q*.cf32
fi

# ---- 10. DVB-T2 hardware LDPC decoder (rtl/dvbt2_ldpc_dec.v, docs/t2_ldpc_decoder.md) ----
# Its own script: tables, lint, RTL against the integer model. The frame error rate step is
# left out here (about 5 minutes); run sim/run_t2_ldpc.sh by itself for it.
TMPDIR="$T" FER_FRAMES=0 bash "$D/sim/run_t2_ldpc.sh" >"$T/t2_ldpc.log" 2>&1
grep -E '^(PASS|FAIL)' "$T/t2_ldpc.log" | sed 's/^PASS  /PASS  T2 LDPC: /; s/^FAIL  /FAIL  T2 LDPC: /'
grep -q '^FAIL' "$T/t2_ldpc.log" && fail=1
grep -q '^PASS' "$T/t2_ldpc.log" || { bad "T2 LDPC checks did not run (t2_ldpc.log)"; }

# ---- 11. DVB-T2 hardware receive back end (rtl/dvbt2_rx_be.v, docs/t2_rx_back_end.md) ----
# Its own script: tables and maps against the software, each block against its model, and the
# chain front end + back end + LDPC decoder to a transport stream.
TMPDIR="$T" bash "$D/sim/run_t2_be.sh" >"$T/t2_be.log" 2>&1
grep -E '^(PASS|FAIL)' "$T/t2_be.log" | sed 's/^PASS  /PASS  T2 back end: /; s/^FAIL  /FAIL  T2 back end: /'
grep -q '^FAIL' "$T/t2_be.log" && fail=1
grep -q '^PASS' "$T/t2_be.log" || { bad "T2 back end checks did not run (t2_be.log)"; }

# ---- 12. The DVB-T2 hardware back end as built into the receiver (docs/t2_rx_back_end.md, section 8) ----
# rtl/dvbt_rx_axi.v with ENABLE_T2_BE=1: dvbt2_rx_be behind the T2 front end, its registers at 0x60..0x78,
# the decoder clock dclk. tb_t2_rx_axi_be is the driver and the software behind the DMA: registers over
# AXI-Lite on a clock of its own, L1 from the P2 records, T2_BE_FRAME / T2_BE_CELLS / T2_BE_CTRL written
# while the samples run, then the FEC block records through BCH, de-scrambling and de-framing to a
# transport stream that must equal the transmitter's input. dclk runs at 14.6 times the sample clock
# (100 MHz against 48/7 MS/s) unless said otherwise. The bench runs in rtl/ (the .mem files).
BEV="rtl/dvbt2_rx_be.v rtl/dvbt2_be_corr.v rtl/dvbt2_be_map.v rtl/dvbt2_be_cells.v rtl/dvbt2_be_demap.v rtl/dvbt2_be_out.v \
     rtl/dvbt2_ldpc_dec.v rtl/dvbt2_ldpc_ram.v rtl/dvbt2_ldpc_ram_be.v rtl/dvbt2_ldpc_rot.v"
# Lint: the wrapper and dvbt_rx_core.v under the full -Wall of section 1; the back end's own files with the
# style warnings off that run_t2_be.sh has off for them (blocking assignments in functions, unused bits).
{ echo '`verilator_config'
  for f in 'dvbt2_be_*.v' 'dvbt2_rx_be.v' 'dvbt2_ldpc_*.v'; do
    for r in BLKSEQ UNUSEDSIGNAL UNUSEDPARAM DECLFILENAME PINCONNECTEMPTY; do echo "lint_off -rule $r -file \"*/$f\""; done
  done; } >"$T/t2be_lint.vlt"
for c in "be1 -GENABLE_T2_BE=1|HW FEC 1" "be1_nofec -GENABLE_T2_BE=1 -GENABLE_HW_FEC=0|HW FEC 0" "be1_br -GENABLE_T2_BE=1 -GFFT_IN_BITREV=1|HW FEC 1, FFT_IN_BITREV=1"; do
  set -- ${c%%|*}; n=$1; shift
  verilator --lint-only -Wall -Irtl "$@" "$T/t2be_lint.vlt" $RX $BEV --top-module dvbt_rx_axi >"$T/lint_rx_$n.log" 2>&1 \
    && ok "lint RX with the T2 back end (${c#*|})" || { bad "lint RX with the T2 back end (${c#*|})"; head -20 "$T/lint_rx_$n.log"; }
done
verilator --lint-only -Wall -Irtl -GENABLE_T2_BE=0 $RX --top-module dvbt_rx_axi >"$T/lint_rx_be0.log" 2>&1 \
  && ok "lint RX (ENABLE_T2_BE=0 given: without the T2 back end, as the lines of section 1)" || { bad "lint RX (ENABLE_T2_BE=0)"; head -20 "$T/lint_rx_be0.log"; }
verilator --lint-only -Wall -Irtl -GENABLE_T2=0 -GENABLE_T2_BE=1 $RX --top-module dvbt_rx_axi >"$T/lint_rx_be1_not2.log" 2>&1 \
  && ok "lint RX (ENABLE_T2_BE=1 without the T2 front end: no back end is built)" || { bad "lint RX (ENABLE_T2_BE=1, ENABLE_T2=0)"; head -20 "$T/lint_rx_be1_not2.log"; }
if [ "${t2rx_ready:-0}" = 1 ]; then
  t2be_ready=1
  for b in "t2be -GENABLE_T2_BE=1 $BEV" "t2be0"; do
    set -- $b; n=$1; shift
    vb --Mdir "$T/$n" --top-module dvbt_rx_axi -CFLAGS "-std=c++20 -I$Z/include -I$Z/src -I$D/sim" -LDFLAGS -lpthread "$@" $RX \
      "$D/sim/tb_t2_rx_axi_be.cpp" "$TOP/app/dvbt/src/dvbt2_rx.cpp" $ZS -o tb >"$T/${n}_build.log" 2>&1 \
      || { bad "build tb_t2_rx_axi_be ($n)"; t2be_ready=0; }
  done
  #        name   mod rate gi pp frames
  for s in "q12   0 0 0 4 5" "q16   1 2 3 1 5" "q64   2 3 0 7 5" "q256  3 3 0 4 5" "q16l  1 2 0 4 9" "q256l 3 3 0 4 9"; do
    set -- $s
    "$T/t2_tx_model" "$T/t2rx_in.ts" "$T/t2be_$1.cf32" --mod "$2" --rate "$3" --gi "$4" --pp "$5" --symbols 24 --frames "$6" \
      >"$T/t2be_sig_$1.log" 2>&1 &
  done
  wait
  for n in q12 q16 q64 q256 q16l q256l; do [ -s "$T/t2be_$n.cf32" ] || { bad "t2_tx_model $n (section 12)"; t2be_ready=0; }; done
  if [ $t2be_ready = 1 ]; then
    #      tag     build signal gi  text | bench options
    BEC=("q12     t2be  q12   0 QPSK 1/2 GI 1/32 PP4, clean|"
         "q16     t2be  q16   3 16-QAM 2/3 GI 1/4 PP1 (frame closing symbol), clean|"
         "q64n    t2be  q64   0 64-QAM 3/4 GI 1/32 PP7 (frame closing symbol), white noise, 18 dB SNR|--snr 18"
         "q256    t2be  q256  0 256-QAM 3/4 GI 1/32 PP4, clean|"
         "q256s   t2be  q256  0 256-QAM 3/4 GI 1/32 PP4, sample clock +20 ppm|--sfo 20"
         "q256sn  t2be  q256  0 256-QAM 3/4 GI 1/32 PP4, sample clock -20 ppm, 24 dB SNR|--sfo -20 --snr 24"
         "q12sn   t2be  q12   0 QPSK 1/2 GI 1/32 PP4, sample clock +20 ppm, 3 dB SNR, 0.37 carriers of frequency offset|--sfo 20 --snr 3 --cfo 0.37"
         "q64slow t2be  q64   0 64-QAM 3/4 GI 1/32 PP7, dclk 8.6 times the sample clock, no P2 records (T2_BE_CTRL[1] = 0)|--dclk 17 --nofwd"
         "q12fast t2be  q12   0 QPSK 1/2 GI 1/32 PP4, dclk 20.9 times the sample clock, 30 iterations allowed|--dclk 7 --iters 30"
         "seq16   t2be  q16l  0 16-QAM 2/3: symbol records, back end, restart by a register write, symbol records, DVB-T; writes in the middle of a record|--seq --frames 2 --delay 900 --rewrite --dvbt $NOISY"
         "seq256  t2be  q256l 0 256-QAM 3/4 at 26 dB SNR: symbol records, back end, symbol records; writes in the middle of a record|--seq --frames 2 --delay 1300 --snr 26"
         "seq16b  t2be  q16l  0 16-QAM 2/3: symbol records, back end, symbol records; writes right after a record|--seq --frames 2"
         "idle    t2be  q12   0 QPSK 1/2, back end never enabled|--idle"
         "nobe    t2be0 q12   0 QPSK 1/2, core built with ENABLE_T2_BE=0|--no-be")
    for c in "${BEC[@]}"; do
      set -- ${c%%|*}
      ( cd rtl && "$T/$2/tb" "$T/t2be_$3.cf32" --ref "$T/t2rx_in.ts" --gi "$4" ${c#*|} ) >"$T/t2be_$1.log" 2>&1 &
    done
    wait
    for c in "${BEC[@]}"; do
      set -- ${c%%|*}
      v=$(grep 'VERDICT' "$T/t2be_$1.log")
      if echo "$v" | grep -q 'VERDICT: PASS'; then ok "T2 back end in dvbt_rx_axi, ${*:5}: ${v#*PASS  }"
      else bad "T2 back end in dvbt_rx_axi, ${*:5} (t2be_$1.log)"; grep -E 'FAIL|stream:' "$T/t2be_$1.log" | head -8; fi
    done
    # without the back end the DMA words of a T2 run are those of a core that has it and never enables it
    d0=$(grep '^dma: ' "$T/t2be_nobe.log"); d1=$(grep '^dma: ' "$T/t2be_idle.log")
    if [ -n "$d0" ] && [ "$d0" = "$d1" ]; then ok "T2 symbol records equal with and without the back end in the build: ${d0#dma: }"
    else bad "T2 symbol records with / without the back end in the build"; echo "  $d0"; echo "  $d1"; fi
    # DVB-T after the back end was used: the words of section 9's DVB-T pass (same signal, core without the back end)
    b2=$(grep '^dvbt\[B\]' "$T/t2be_seq16.log"); a1=""; [ -n "${sw_log:-}" ] && a1=$(grep '^dvbt\[A\]' "$sw_log")
    if [ -n "$b2" ] && [ "${a1#*: }" = "${b2#*: }" ]; then ok "DVB-T words after the T2 back end equal those of the core without it (section 9): ${b2#*ts_locked=1 }"
    else bad "DVB-T words after the T2 back end against section 9"; echo "  $a1"; echo "  $b2"; fi
  fi
  rm -f "$T"/t2be_*.cf32
else
  bad "T2 back end in dvbt_rx_axi: not run (section 8 did not build its signal generator)"
fi

# 13. FM ATV. The benches read their tables from rtl/ (transmitter) and rtl/fmatv_front_sine.mem (receiver).
FTX="fmatv_tx_axi.v fmatv_tx_core.v fmatv_afifo.v"; FRX="fmatv_rx_axi.v fmatv_rx_front.v"
(
  cd "$D/rtl" || exit 1; fail=0
  for m in "fmatv_tx_axi $FTX" "fmatv_rx_axi $FRX"; do
    set -- $m; top=$1; shift
    verilator --lint-only -Wall "$@" --top-module $top >"$T/lint_$top.log" 2>&1 && ok "lint $top" || { bad "lint $top"; head -20 "$T/lint_$top.log"; }
  done
  F="verilator --cc --exe --build -j 0 -O3 -Wno-fatal -Wno-lint"
  fb() { $F "$@" || $F "$@"; }
  fb -CFLAGS "-O2 -I$TOP/app/dvbt" --Mdir "$T/fmtx" --top-module fmatv_tx_axi $FTX "$D/sim/tb_fmatv_tx.cpp" -o tb >"$T/fmtx_build.log" 2>&1 || bad "build tb_fmatv_tx"
  fb -CFLAGS "-O2 -I$TOP/app/fmatv" --Mdir "$T/fmrx" --top-module fmatv_rx_axi $FRX "$D/sim/tb_fmatv_front.cpp" -o tb >"$T/fmrx_build.log" 2>&1 || bad "build tb_fmatv_front"
  n=0
  while read -r a; do n=$((n + 1)); ( timeout 120 "$T/fmtx/tb" $a >"$T/fmtx_$n.log" 2>&1; echo "rc=$? $a" >>"$T/fmtx_$n.log" ) & done <<L
-samples 1100000
-pal -samples 1300000
-emph -samples 1100000
-pal -emph -noise -samples 1300000
-inv -tx2 -noise -samples 1100000
-pal -tx2 -dev 4e6 -sound 6.0e6 -samples 1300000
-fault -samples 1900000
-pal -fault -samples 1900000
-am -samples 600000
-am -pal -noise -tx2 -samples 700000
-dsb -samples 600000
-am -fault -samples 1000000
L
  ( cd "$D" && timeout 120 "$T/fmrx/tb" --synth fm:300000 --synth loud:60000 --synth flip:60000 --synth noise:60000 --rx2 1 --gaps 0.3 --pol -1 --synth fm:100000 --rx2 0 --rate 15.36e6 --sound 4.5e6 --am 1 --synth am:300000 --synth noise:60000 --gaps 0 --am 2 --sound 5.5e6 --pol 1 --synth am:300000 --synth zero:5000 ) >"$T/fmrx.log" 2>&1; r=$?
  wait
  for i in $(seq $n); do grep -q '^rc=0' "$T/fmtx_$i.log" && ok "tb_fmatv_tx $(sed -n 's/^rc=0 //p' "$T/fmtx_$i.log")" || { bad "tb_fmatv_tx"; tail -3 "$T/fmtx_$i.log"; }; done
  [ $r = 0 ] && ok "tb_fmatv_front (bit-exact)" || { bad "tb_fmatv_front"; tail -3 "$T/fmrx.log"; }
  exit $fail
) || fail=1

[ $fail = 0 ] && echo "ALL PASS" || echo "SOME CHECKS FAILED (logs in $T)"
exit $fail
