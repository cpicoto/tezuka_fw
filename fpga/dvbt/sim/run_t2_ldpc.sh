#!/usr/bin/env bash
# Checks of the DVB-T2 LDPC decoder rtl/dvbt2_ldpc_dec.v (docs/t2_ldpc_decoder.md). Linux or WSL with
# g++ (C++20) and Verilator 5. Self-contained: no captures, no Vivado.
#   1. the generated files rtl/dvbt2_ldpc_tab.vh and rtl/dvbt2_ldpc_rom.mem are what
#      gen_t2_ldpc_tables.cpp writes from the software library's code tables today
#   2. Verilator lint (-Wall) of the decoder
#   3. the RTL against the integer model t2_ldpc_model.h, bit for bit: all six rates, clean, noisy and
#      undecodable frames, pauses on input and output, iteration limits 1 to 30 (tb_t2_ldpc rtl)
#   4. the model with another number of lanes (20): the schedule builder is not tied to 40
#   5. frame error rate of the model against the software float decoder: loss under 0.3 dB at a frame
#      error rate of 1e-2 for every rate (tb_t2_ldpc fer)
#
#   fpga/dvbt/sim/run_t2_ldpc.sh            (build products in ${TMPDIR:-/tmp}/dvbt_t2_ldpc)
#   FER_FRAMES=2000 FER_ITERS=20 ...        frames per point (default 300; 0 skips step 5) and iteration limit
#   RTL_FRAMES=8 ...                        frames per rate in step 3 (default 8)
set -uo pipefail
D="$(cd "$(dirname "$0")/.." && pwd)"            # fpga/dvbt
TOP="$(cd "$D/../.." && pwd)"                     # repository root
T="${TMPDIR:-/tmp}/dvbt_t2_ldpc"; mkdir -p "$T/gen"; cd "$D"
FER_FRAMES="${FER_FRAMES:-300}"; FER_ITERS="${FER_ITERS:-20}"; RTL_FRAMES="${RTL_FRAMES:-8}"
RTL="rtl/dvbt2_ldpc_dec.v rtl/dvbt2_ldpc_ram.v rtl/dvbt2_ldpc_ram_be.v rtl/dvbt2_ldpc_rot.v"
INC="-I$TOP/app/zynqrx/include -I$D/sim"
fail=0; ok() { echo "PASS  $1"; }; bad() { echo "FAIL  $1"; fail=1; }

# the software library's LDPC code (tables, encoder, float decoder)
LIB=""
for f in ldpc t2fec t2fec_tables; do
  g++ -std=c++20 -O2 $INC -c "$TOP/app/zynqrx/src/$f.cpp" -o "$T/$f.o" 2>"$T/lib_$f.log" || { bad "build app/zynqrx/src/$f.cpp"; tail -5 "$T/lib_$f.log"; }
  LIB="$LIB $T/$f.o"
done

# 1. generated tables
g++ -std=c++20 -O2 $INC sim/gen_t2_ldpc_tables.cpp $LIB -o "$T/gen_tables" 2>"$T/gen_build.log" || { bad "build gen_t2_ldpc_tables"; tail -5 "$T/gen_build.log"; }
"$T/gen_tables" "$T/gen" 40 >"$T/gen.log" 2>&1 || bad "gen_t2_ldpc_tables"
for f in dvbt2_ldpc_tab.vh dvbt2_ldpc_rom.mem; do
  cmp -s "$T/gen/$f" "rtl/$f" && ok "rtl/$f is the generator's output" || bad "rtl/$f differs from the generator's output (run gen_t2_ldpc_tables rtl)"
done

# 2. lint
verilator --lint-only -Wall -Irtl $RTL --top-module dvbt2_ldpc_dec >"$T/lint.log" 2>&1 \
  && ok "lint dvbt2_ldpc_dec" || { bad "lint dvbt2_ldpc_dec"; head -20 "$T/lint.log"; }

# 3. RTL against the model
V="verilator --cc --exe --build -j 0 -O3 -Wno-fatal -Wno-lint -Wno-style -Irtl -CFLAGS -O2 -CFLAGS -std=c++20 -CFLAGS -I$TOP/app/zynqrx/include -CFLAGS -I$D/sim -LDFLAGS -pthread"
# Verilator 5.020 now and then aborts with "Internal Error: attempted to destroy locked Thread Pool"
# on a build that passes when run again: retry a failed build once.
vb() { $V "$@" || $V "$@"; }
vb --Mdir "$T/vl" --top-module dvbt2_ldpc_dec $RTL "$D/sim/tb_t2_ldpc.cpp" $LIB -o tb >"$T/tb_build.log" 2>&1 || { bad "build tb_t2_ldpc"; tail -20 "$T/tb_build.log"; }
"$T/vl/tb" rtl "$D/rtl" "$RTL_FRAMES" >"$T/rtl.log" 2>&1 \
  && ok "tb_t2_ldpc rtl (RTL = model, $((RTL_FRAMES * 6)) frames, six rates): $(grep -m1 'RTL against' "$T/rtl.log")" \
  || { bad "tb_t2_ldpc rtl"; tail -12 "$T/rtl.log"; }
grep '20 iterations' "$T/rtl.log"

# 4. the model with 20 lanes
"$T/vl/tb" model 20 >"$T/model20.log" 2>&1 && ok "tb_t2_ldpc model 20 (schedule for 20 lanes decodes)" || { bad "tb_t2_ldpc model 20"; tail -8 "$T/model20.log"; }

# 5. frame error rate against the float decoder
if [ "$FER_FRAMES" != 0 ]; then
  "$T/vl/tb" fer "$FER_FRAMES" "$FER_ITERS" 12 40 >"$T/fer.log" 2>&1 \
    && ok "tb_t2_ldpc fer ($FER_FRAMES frames per point, $FER_ITERS iterations): $(grep 'largest loss' "$T/fer.log")" \
    || { bad "tb_t2_ldpc fer"; }
  grep '^rate' "$T/fer.log"
fi

[ $fail = 0 ] && echo "ALL PASS" || echo "SOME CHECKS FAILED"
exit $fail
