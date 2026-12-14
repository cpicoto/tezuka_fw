#!/usr/bin/env bash
# Recordings of the word stream behind the hardware DVB-T2 back end, and the host checks on them:
# test/dvbt2_demod_be_check.c (dvbt2_demod_be.h) and the receive daemon on a file (-2 -H -i).
# Linux or WSL with g++ (C++20), Verilator 5 and python3 with numpy. Nothing is built in the
# repository: everything goes to ${TMPDIR:-/tmp}/dvbt2_be_rec (app/dvbt and app/zynqrx are copied
# there).
#
# The recordings come from the chain bench of fpga/dvbt/sim/run_t2_be.sh, step 6 (front end, back
# end and LDPC decoder in RTL, signals of t2_tx_model). fpga/dvbt/sim/tb_t2_rx_be.cpp has no
# option to write its output words, so this script builds a copy of it with three lines added
# (--rec FILE, and a line with the configuration it wrote); when the bench gets --rec itself, the
# sed below goes.
#
#   app/dvbt/test/dvbt2_demod_be_rec.sh
set -uo pipefail
TOP="$(cd "$(dirname "$0")/../../.." && pwd)"     # repository root
D="$TOP/fpga/dvbt"
T="${TMPDIR:-/tmp}/dvbt2_be_rec"; mkdir -p "$T"
export PYTHONDONTWRITEBYTECODE=1
fail=0; ok() { echo "PASS  $1"; }; bad() { echo "FAIL  $1"; fail=1; }

# ---- the software under test, in a copy
rm -rf "$T/app"; mkdir -p "$T/app"
cp -r "$TOP/app/dvbt" "$TOP/app/zynqrx" "$T/app/"
A="$T/app/dvbt"; Z="$T/app/zynqrx"
( cd "$A" && make clean >/dev/null && make -j"$(nproc)" dvbt2_demod_be_check dvbt_rx_daemon ) >"$T/make.log" 2>&1 || { bad "make dvbt2_demod_be_check dvbt_rx_daemon (make.log)"; tail -20 "$T/make.log"; exit 1; }
LIB="$A/ldpc.o $A/t2fec.o $A/t2fec_tables.o"
INC="-I$A/src -I$Z/include -I$Z/src -I$D/sim"

# ---- signals
g++ -std=c++20 -O3 -march=native $INC "$D/sim/grdtv/t2_tx_model.cpp" "$A/src/dvbt2_tx.cpp" $LIB -o "$T/t2_tx_model" -lpthread >"$T/t2_tx_model_build.log" 2>&1 \
  || { bad "build t2_tx_model"; exit 1; }
python3 -c "import sys; sys.path.insert(0, sys.argv[1]); from grdtv_common import test_ts; test_ts(30000).tofile(sys.argv[2])" "$D/sim/grdtv" "$T/in.ts" \
  || { bad "test transport stream"; exit 1; }
#     name   gi  transmitter options
SIG=("q12b  1 --mod 0 --rate 3 --gi 1 --pp 5"
     "q16   3 --mod 1 --rate 2 --gi 3 --pp 1"
     "q64   0 --mod 2 --rate 3 --gi 0 --pp 7"
     "q256  0 --mod 3 --rate 3 --gi 0 --pp 4"
     "q16t  3 --mod 1 --rate 2 --gi 3 --pp 1 --ti 10"
     "q16r  3 --mod 1 --rate 2 --gi 3 --pp 1 --rot"
     "q16p  3 --mod 1 --rate 2 --gi 3 --pp 1 --ti 5")
declare -A GI
for s in "${SIG[@]}"; do
  set -- $s; GI[$1]=$2
  "$T/t2_tx_model" "$T/in.ts" "$T/sig_$1.cf32" "${@:3}" --symbols 24 --frames 5 >"$T/sig_$1.log" 2>&1 &
done
wait
for n in "${!GI[@]}"; do [ -s "$T/sig_$n.cf32" ] || { bad "t2_tx_model $n"; exit 1; }; done

# ---- the chain bench with --rec
sed -e 's|bool echo = false, stall = false;|& FILE* recFp = nullptr;|' \
    -e 's|else if (a == "--stall") stall = true;|& else if (a == "--rec") recFp = fopen(val().c_str(), "wb");|' \
    -e 's|^            words++;|& if (recFp) fwrite(\&ow, 4, 1, recFp);|' \
    -e 's|^        dut->enable = 1;|& printf("CFG %d,%d,%d,%d,%d,%d,%d,%d\\n", (int)dut->cfg_ppi, (int)dut->cfg_data_symbols, (int)dut->cfg_fc, (int)dut->cfg_l1post_cells, (int)dut->cfg_mod, (int)dut->cfg_cod, (int)dut->cfg_plp_cells, (int)dut->cfg_ti);|' \
    "$D/sim/tb_t2_rx_be.cpp" >"$T/tb_t2_rx_be_rec.cpp"
[ "$(grep -c 'recFp' "$T/tb_t2_rx_be_rec.cpp")" = 3 ] && grep -q 'printf("CFG' "$T/tb_t2_rx_be_rec.cpp" || { bad "tb_t2_rx_be.cpp changed: the --rec lines did not go in"; exit 1; }
LDPC="rtl/dvbt2_ldpc_dec.v rtl/dvbt2_ldpc_ram.v rtl/dvbt2_ldpc_ram_be.v rtl/dvbt2_ldpc_rot.v"
T2RX="rtl/dvbt2_rx_core.v rtl/dvbt2_p1_detect.v rtl/dvbt2_delay.v rtl/dvbt2_eq.v rtl/gi_sync.v rtl/decim3_fir.v"
BE="rtl/dvbt2_rx_be.v rtl/dvbt2_be_corr.v rtl/dvbt2_be_map.v rtl/dvbt2_be_cells.v rtl/dvbt2_be_demap.v rtl/dvbt2_be_out.v rtl/dvbt_async_fifo.v"
V="verilator --cc --exe --build -j 0 -O3 -Wno-fatal -Wno-lint -Wno-style -Irtl -CFLAGS -O2 -CFLAGS -std=c++20 -CFLAGS -I$A/src -CFLAGS -I$Z/include -CFLAGS -I$Z/src -CFLAGS -I$D/sim -LDFLAGS -pthread"
vb() { $V "$@" || $V "$@"; }   # Verilator 5.020 now and then fails a build that passes when run again
( cd "$D" && vb --Mdir "$T/chain" --top-module tb_t2_rx_be "$D/sim/tb_t2_rx_be.v" $BE $LDPC $T2RX "$T/tb_t2_rx_be_rec.cpp" "$A/src/dvbt2_rx.cpp" $LIB -o tb ) \
  >"$T/chain_build.log" 2>&1 || { bad "build the chain bench (chain_build.log)"; tail -5 "$T/chain_build.log"; exit 1; }

#     recording  signal  bench options
REC=("q12b   q12b"
     "q16    q16"
     "q64    q64"
     "q256   q256"
     "q16t   q16t"
     "n64    q64   --snr 18 --cfo 0.45 --lead 777 --echo 30,-9,200"
     "q16r   q16r"
     "q16p   q16p")
for s in "${REC[@]}"; do
  set -- $s
  ( cd "$D/rtl" && "$T/chain/tb" "$T/sig_$2.cf32" --ref "$T/in.ts" --gi "${GI[$2]}" "${@:3}" --rec "$T/be_$1.u32" ) >"$T/rec_$1.log" 2>&1 &
done
wait
cfg() { grep '^CFG ' "$T/rec_$1.log" | head -1 | cut -d' ' -f2; }
for n in q12b q16 q64 q256 q16t n64; do
  grep -q 'VERDICT: PASS' "$T/rec_$n.log" && [ -s "$T/be_$n.u32" ] || { bad "recording $n: the bench did not pass (rec_$n.log)"; grep -E 'FAIL|core:' "$T/rec_$n.log" | head -4; }
done
for n in q16r q16p; do
  grep -q 'outside the back end' "$T/rec_$n.log" && [ -s "$T/be_$n.u32" ] || bad "recording $n: the bench was to refuse this mode (rec_$n.log)"
done
[ $fail = 0 ] || exit 1

# ---- dvbt2_demod_be.h
C="$A/dvbt2_demod_be_check"
run() { # name, text, arguments
  if "$C" "${@:3}" >"$T/check_$1.log" 2>&1; then ok "$2: $(grep '^status' "$T/check_$1.log" | sed 's/^status: //')"
  else bad "$2 (check_$1.log)"; grep -E '^FAIL' "$T/check_$1.log" | head -8; fi
}
run plain "one recording, 16-QAM 2/3 PP1 with frame closing symbol" "$T/be_q16.u32" --ref "$T/in.ts" --frames 3 --cfg "$(cfg q16)" --cfg-changes 1 --changes 0 --out "$T/check_q16.ts"
run change "four recordings in a row (16-QAM, 64-QAM, QPSK, 16-QAM again), junk between the records" \
  "$T/be_q16.u32" "$T/be_q64.u32" "$T/be_q12b.u32" "$T/be_q16.u32" --ref "$T/in.ts" --frames 12 --junk 3 --changes 3 --cfg-changes 4 \
  --cfg "$(cfg q16)" --cfg "$(cfg q64)" --cfg "$(cfg q12b)" --cfg "$(cfg q16)"
run ldpc "256-QAM, then 16-QAM with time interleaving; every third block marked as failed by LDPC with 12 wrong bits" \
  "$T/be_q256.u32" "$T/be_q16t.u32" --ref "$T/in.ts" --frames 6 --junk 2 --noflag 3 --flip 12 --changes 1 --cfg-changes 2 --cfg "$(cfg q256)" --cfg "$(cfg q16t)"
run noise "64-QAM 3/4 at 18 dB with frequency offset, delay and echo" "$T/be_n64.u32" --ref "$T/in.ts" --frames 3 --cfg "$(cfg n64)"
run unsup "rotated constellation, and time interleaving over part of a frame: not for the hardware" "$T/be_q16r.u32" "$T/be_q16p.u32" --unsupported 2 --cfg-changes 1
run back "not for the hardware, then a mode that is" "$T/be_q16r.u32" "$T/be_q64.u32" --ref "$T/in.ts" --unsupported 1 --frames 3 --changes 1 --cfg-changes 2

# ---- the receive daemon on a recording (no FPGA): -2 -H -i
echo '{"pairing":false}' >"$T/auth.json"
if DVBT_AUTH_FILE="$T/auth.json" DVBT_ACCESS_LOG_FILE="$T/access.log" DVBT_RX_STD_FILE="$T/rx_std" "$A/dvbt_rx_daemon" -2 -H -i "$T/be_q16.u32" -o "$T/daemon_q16.ts" >"$T/daemon_q16.log" 2>&1 \
   && cmp -s "$T/daemon_q16.ts" "$T/check_q16.ts" && [ -s "$T/daemon_q16.ts" ]; then
  ok "dvbt_rx_daemon -2 -H -i: $(stat -c %s "$T/daemon_q16.ts") bytes, the same as dvbt2_demod_be_check gives"
else bad "dvbt_rx_daemon -2 -H -i (daemon_q16.log)"; tail -5 "$T/daemon_q16.log"; fi

[ $fail = 0 ] && echo "ALL PASS" || echo "SOME FAILED"
exit $fail
