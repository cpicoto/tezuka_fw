#!/bin/bash
# dvbt2_p1_gate.v on its own: lint and tb_p1_gate.cpp, a few seconds
set -eu
cd "$(dirname "$0")/.."
T="${TMPDIR:-/tmp}/dvbt_p1gate"; mkdir -p "$T"
verilator --lint-only -Wall rtl/dvbt2_p1_gate.v
verilator --cc --exe --build -j 0 -O3 --Mdir "$T" --top-module dvbt2_p1_gate rtl/dvbt2_p1_gate.v "$PWD/sim/tb_p1_gate.cpp" -o tb >"$T/build.log" 2>&1 || { tail -20 "$T/build.log"; exit 1; }
"$T/tb"
