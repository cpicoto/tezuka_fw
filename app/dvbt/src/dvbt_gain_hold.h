// ============================================================================
// Narrow channels: keep the receiver's gain still while there is a lock
// ============================================================================
// The AGC of the AD9361 measures the power for about 2 ms at most, and a symbol of a channel of 62.5 kHz
// to 1 MHz takes 2 to 30 ms: the gain follows the signal's own ups and downs, over 4 to 5 dB and about once a
// second. Each step falls into the middle of a symbol. QPSK stands that, 16-QAM and 64-QAM lose packets
// (435 MHz, 125 kHz, 64-QAM 2/3 at 23 dB: 56 in 70 s, and none with the gain fixed). A longer measurement in
// the AD9361 does not cure it at 62.5 kHz.
//
// So the AGC finds the gain, and with a guard interval lock that has lasted GAIN_HOLD_SEE_S it is fixed at the
// mean of that time, 1 dB down. That early because the driver switches the receiver off for a moment to change
// the gain mode: after the first packets it costs some (10 at each start of DVB-T2 at 62.5 kHz). And with
// 64-QAM the moving gain can keep the first packets away for good. A lock on noise does no harm: the AGC gets
// the gain back when the level is another, and when the lock or the packets are gone.
//
// The decisions only, without the radio, so that the daemon and test/tb_gain_hold.c run the same ones.
// ============================================================================

#ifndef DVBT_GAIN_HOLD_H
#define DVBT_GAIN_HOLD_H

#include <math.h>

#define GAIN_HOLD_BW_MHZ   1.05   // for channels up to 1 MHz
#define GAIN_HOLD_SEE_S    0.7    // s of lock before the gain is fixed
#define GAIN_HOLD_SPAN_DB  8.0    // the AGC is still on its way when the gain moved by more than this
#define GAIN_HOLD_LOST_S   1.0    // s without a guard interval lock: back to the AGC
#define GAIN_HOLD_NO_TS_S  20.0   // s without packets (the first ones can take 8 s at 62.5 kHz)
#define GAIN_HOLD_REF_S    1.5    // s after fixing it: the level then is what later ones are compared with
#define GAIN_HOLD_UP_DB    5.0    // stronger by this much: the converter could be overloaded
#define GAIN_HOLD_DOWN_DB  6.0    // weaker by this much
#define GAIN_HOLD_TAU_S    1.0    // s; the level is averaged over this

typedef struct {
    int    held;            // the gain is fixed
    double gain_db;         // at this
    double t0;              // start of the lock (not held) or of the hold
    double sum, lo, hi;     // the gains since t0
    int    n;
    double t_gi, t_ts;      // last guard interval lock, last packets
    double level, ref;      // RSSI in -dB, averaged; and that of the first GAIN_HOLD_REF_S
    double t_level;
    int    level_n;
} gain_hold_t;

enum { GAIN_HOLD_STAY = 0, GAIN_HOLD_FIX = 1, GAIN_HOLD_FREE = 2 };

static inline void gain_hold_reset(gain_hold_t* h) { *h = (gain_hold_t){0}; }

// gi, ts: guard interval lock and packets now. gain_db: the gain now. rssi: as in_voltageN_rssi has it, more is
// weaker; needed while held only. FIX: write h->gain_db. FREE: back to the AGC (the state is reset).
static inline int gain_hold_poll(gain_hold_t* h, int gi, int ts, double gain_db, double rssi, double now) {
    if (!h->held) {
        if (!gi) { gain_hold_reset(h); return GAIN_HOLD_STAY; }
        if (h->n == 0) { h->t0 = now; h->lo = h->hi = gain_db; }
        h->n++;
        h->sum += gain_db;
        if (gain_db < h->lo) h->lo = gain_db;
        if (gain_db > h->hi) h->hi = gain_db;
        if (now - h->t0 < GAIN_HOLD_SEE_S || h->n < 8) return GAIN_HOLD_STAY;
        if (h->hi - h->lo > GAIN_HOLD_SPAN_DB) {     // look for a while more
            gain_hold_reset(h);
            return GAIN_HOLD_STAY;
        }
        const double g = floor(h->sum / h->n + 0.5) - 1.0;
        gain_hold_reset(h);
        h->held = 1;
        h->gain_db = g;
        h->t0 = h->t_gi = h->t_ts = h->t_level = now;
        return GAIN_HOLD_FIX;
    }
    if (gi) h->t_gi = now;
    if (ts) h->t_ts = now;
    if (h->level_n == 0) h->level = rssi;
    else {
        const double a = (now - h->t_level) / GAIN_HOLD_TAU_S;
        h->level += (rssi - h->level) * (a > 1.0 ? 1.0 : a);
    }
    h->t_level = now;
    h->level_n++;
    if (now - h->t0 < GAIN_HOLD_REF_S) h->ref = h->level;
    if (now - h->t_gi > GAIN_HOLD_LOST_S || now - h->t_ts > GAIN_HOLD_NO_TS_S ||
        h->level < h->ref - GAIN_HOLD_UP_DB || h->level > h->ref + GAIN_HOLD_DOWN_DB) {
        gain_hold_reset(h);
        return GAIN_HOLD_FREE;
    }
    return GAIN_HOLD_STAY;
}

#endif
