#!/usr/bin/env bash
# SNR threshold sweep of the RX core (tb_dvbt_rx_axi, HW FEC), TX core's own 6 MHz signal plus white
# noise (addnoise.py). For each mode it reports, per SNR, packets and bad packets, and the threshold:
# the lowest SNR from which every point up the list decodes with 0 bad packets.
#
# The SNR here is over the whole 48/7 MHz sample band; the signal occupies 1705 of 2048 carriers, so
# the in-band C/N is SNR + 0.8 dB. Reference: ETSI EN 300 744 Table A.1, Gaussian channel, C/N for
# quasi error free (BER 2e-4 after Viterbi), which includes an implementation margin of its own.
#
#   fpga/dvbt/sim/snr_sweep.sh "<mod rate snr...>" ...   (mod 0..2, rate 0..4)
#   e.g. snr_sweep.sh "1 0 7 8 9 10 11 12" "2 1 14 15 16 17 18 19 20"
# Needs the benches built by run_checks.sh (or set TB_TX / TB_RX). Work files in ${TMPDIR:-/tmp}/dvbt_snr_sweep.
set -uo pipefail
D="$(cd "$(dirname "$0")/.." && pwd)"
T="${TMPDIR:-/tmp}/dvbt_snr_sweep"; mkdir -p "$T"
TB_TX="${TB_TX:-/tmp/dvbt_rtl_checks/txcore/tb}"
TB_RX="${TB_RX:-/tmp/dvbt_rtl_checks/rxaxi/tb}"
JOBS="${JOBS:-12}"
MODS=(QPSK 16-QAM 64-QAM); RATES=(1/2 2/3 3/4 5/6 7/8)
# ETSI EN 300 744 Table A.1, Gaussian channel C/N (dB), [mod][rate]
CN=("3.1 4.9 5.9 6.9 7.7" "8.8 11.1 12.5 13.5 13.9" "14.4 16.5 18.0 19.3 20.1")

point() {   # mod rate snr
  local tag="m$1_r$2" o="$T/rx_m$1_r$2_$3.log"
  "$TB_RX" "$T/tx_${tag}_$3dB.cs16" 0 0 "$2" 0 5 600000 "$1" >"$o" 2>&1
  rm -f "$T/tx_${tag}_$3dB.cs16"
}
for cfg in "$@"; do
  set -- $cfg; m=$1; r=$2; shift 2
  tag="m${m}_r${r}"
  "$TB_TX" "$T/tx_$tag.cs16" 0 "$r" 3000 0 0 4096 0 "$m" >/dev/null 2>&1 || { echo "tb_tx_core failed"; exit 1; }
  python3 "$D/sim/addnoise.py" "$T/tx_$tag.cs16" "$T/tx_$tag" "$@" >/dev/null
  for s in "$@"; do
    while [ "$(jobs -rp | wc -l)" -ge "$JOBS" ]; do wait -n; done
    point "$m" "$r" "$s" &
  done
  wait
  rm -f "$T/tx_$tag.cs16"
  cn=$(echo "${CN[$m]}" | cut -d' ' -f$((r + 1)))
  thr=""; line=""
  for s in "$@"; do
    l=$(grep '\[axi\]\[HW_FEC\] ts_locked=' "$T/rx_${tag}_$s.log")
    okp=$(echo "$l" | sed -n 's/.* ok_pkts=\([0-9]*\) .*/\1/p'); badp=$(echo "$l" | sed -n 's/.* bad_pkts=\([0-9]*\) .*/\1/p')
    mer=$(sed -n 's/.*\[HW_FEC\] MER .*-> MER \([0-9.-]*\) dB.*/\1/p' "$T/rx_${tag}_$s.log")
    line="$line  $s dB: ${okp:-0}/${badp:-?} (MER ${mer:-?})"
    if [ "${okp:-0}" -gt 50 ] && [ "${badp:-1}" = 0 ]; then [ -z "$thr" ] && thr=$s; else thr=""; fi
  done
  echo "${MODS[$m]} ${RATES[$r]}: threshold ${thr:-none} dB SNR (C/N $( [ -n "$thr" ] && awk -v t="$thr" 'BEGIN{printf "%.1f", t + 0.8}' || echo -) dB; ETSI $cn dB)"
  echo "   ok/bad packets per SNR:$line"
done
