#!/usr/bin/env bash
# Amplifier keying register and watchdog of dvbt_tx_axi.v (docs/amp_ptt.md), with and without the pin. Needs Verilator 5.
set -euo pipefail
cd "$(dirname "$0")/.."
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
TX="rtl/dvbt_tx_axi.v rtl/dvbt_tx_core.v rtl/dvbt_tx_fec.v rtl/dvbt_tx_tps.v rtl/interp3_fir.v rtl/cic_interp.v"
for h in 1 0; do
    verilator --lint-only -Wall -Irtl -GHAS_PTT=$h $TX --top-module dvbt_tx_axi && echo "PASS lint, HAS_PTT=$h"
    verilator --cc --exe --build -j 0 -Wno-fatal -Wno-lint -Wno-style -Irtl -GHAS_PTT=$h -GPTT_TIMEOUT=1000 -CFLAGS -DHAS=$h \
        $TX "$PWD/sim/tb_ptt.cpp" --top-module dvbt_tx_axi --Mdir "$T/o$h" -o tb > "$T/log" 2>&1 || { tail -20 "$T/log"; exit 1; }
    "$T/o$h/tb"
done
