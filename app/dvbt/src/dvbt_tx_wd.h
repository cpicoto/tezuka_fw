// dvbt_tx_wd.h - signal watchdog of the transmitter (doc/dvbt2/bench_regression.md, issue 66)
#ifndef DVBT_TX_WD_H
#define DVBT_TX_WD_H

#include <stdint.h>

// Signal watchdog. The FPGA counts the OFDM symbols it sends (2.3 ms each at most, 1 MHz with GI 1/4). When
// the count stands still for TX_STALL_S the chain is stuck and only a bare carrier, or nothing, is on the
// air: seen once on a PlutoSky R2, where it went unnoticed for 3.7 minutes (a stopped modulator adds one
// underrun and no more, so the underrun protection does not see it). The caller mutes and restarts.
#define TX_STALL_S         0.5
#define TX_STALL_WINDOW_S  60.0   // more than TX_STALL_MAX restarts within this long: give up
#define TX_STALL_MAX       3
typedef struct { uint32_t syms; double t; int armed; } TxStallWd;

// counter: TX_REG_SYM_COUNT; now: seconds. Armed by the first change of the count after a reset.
static int tx_stall_check(TxStallWd* w, uint32_t counter, double now) {
    if (w->t <= 0.0) { w->syms = counter; w->t = now; return 0; }
    if (counter != w->syms) { w->syms = counter; w->t = now; w->armed = 1; return 0; }
    return now - w->t > (w->armed ? TX_STALL_S : 3.0);   // 3 s: the chain never started
}

#endif // DVBT_TX_WD_H
