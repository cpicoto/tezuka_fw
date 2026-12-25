// ============================================================================
// Narrow DVB-T channels for amateur use: 32, 64, 128, 256 and 333 kHz
// ============================================================================
// The modem rate is bw * 8/7 as for every other width. The AD9361 cannot go that
// low, so the FPGA cores change the rate by 3 (their FIR) times `cic` (cic_interp.v
// in the transmitter, CAP_VER bit 7; cic_decim.v in the receiver, CAP_VER bit 9).
// Both set the ratio and the output shift of the CIC in CTRL[27:17].
//
// 32 to 256 kHz share one AD9361 clock, 3.510857 MSPS. 333 kHz is 1/3 MHz exactly:
// with a ratio of 18 it runs on 6.857143 MSPS, the clock of the 2 MHz and 6 MHz
// duplex modes.
// ============================================================================
#ifndef DVBT_NARROW_H
#define DVBT_NARROW_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    double bw_mhz;      // as named in the API
    double exact_mhz;   // the width the rates follow from
    int    cic;         // CIC ratio; the whole ratio is 3 times this
    int    sh_tx;       // 3 * log2(cic), rounded up
    int    sh_rx;       // 4 * log2(cic), rounded up
    int    sh_rx_fine;  // the same with up to 4 more bits kept (see dvbt_narrow_fine), of the shifts cic_decim.v has
    long   clock_hz;    // AD9361 sample rate
} dvbt_narrow_t;

#define DVBT_NARROW_N 5
#define DVBT_NARROW_BW_JSON "[0.032,0.064,0.128,0.256,0.333]"

static const dvbt_narrow_t DVBT_NARROW[DVBT_NARROW_N] = {
    { 0.032, 0.032,       32, 15, 20, 16, 3510857L },
    { 0.064, 0.064,       16, 12, 16, 12, 3510857L },
    { 0.128, 0.128,        8,  9, 12,  8, 3510857L },
    { 0.256, 0.256,        4,  6,  8,  8, 3510857L },
    { 0.333, 1.0 / 3.0,    6,  8, 11,  8, 6857143L },
};

// The narrow channel of this width, NULL for the widths of 1 MHz and more
static inline const dvbt_narrow_t* dvbt_narrow_find(double bw_mhz) {
    for (size_t i = 0; i < DVBT_NARROW_N; ++i)
        if (fabs(bw_mhz - DVBT_NARROW[i].bw_mhz) < 0.0045) return &DVBT_NARROW[i];
    return NULL;
}

// The width the sample and bit rates follow from (1/3 MHz for "0.333")
static inline double dvbt_bw_exact_mhz(double bw_mhz) {
    const dvbt_narrow_t* n = dvbt_narrow_find(bw_mhz);
    return n ? n->exact_mhz : bw_mhz;
}

// CTRL[27:17] of the transmit (tx = 1) or receive core; 0 for the widths of 1 MHz and more
static inline uint32_t dvbt_narrow_ctrl(double bw_mhz, int tx) {
    const dvbt_narrow_t* n = dvbt_narrow_find(bw_mhz);
    if (!n) return 0U;
    return ((uint32_t)(n->cic - 1) << 17) | ((uint32_t)(tx ? n->sh_tx : n->sh_rx) << 23);
}

// The receive core's gi_sync takes no notice of a signal of less than about 2 steps rms, and in a narrow channel
// even a good signal can be that small: most of what fills the converter is noise beside it. The samples are 12 bits
// wide in 16, so the decimator can keep 4 more bits (3 at 333 kHz; the bitstream has no such shift for 256 kHz).
// Not with a level near full scale, where the sums of gi_sync could overflow: level_db is the receiver's gain
// less its RSSI figure, about -22 when the AGC is in charge, -40 without a signal.
static inline int dvbt_narrow_fine(int fine_now, double level_db) {
    return level_db < (fine_now ? -10.0 : -14.0);
}

// Modem samples per AD9361 sample: 1, 3, or 3 times the CIC ratio
static inline int dvbt_bw_ratio(double bw_mhz, int x3) {
    const dvbt_narrow_t* n = dvbt_narrow_find(bw_mhz);
    return n ? 3 * n->cic : (x3 ? 3 : 1);
}

// DVB-T2 (dvbt2_mod.h): how many times longer than asked for a frame is made in a narrow channel.
// P1 and the 8 P2 symbols take as many samples in every channel, so a frame of 64 ms would have room for them
// alone, or not even for them. The duration grows as the width shrinks, and with it, below 250 kHz, the limit
// of 250 ms: EN 302 755 has no such channels, and the shortest frame there is, 16 data symbols, lasts 0.36 s
// at 128 kHz and 1.45 s at 32 kHz. The frame says in L1 how many symbols it has, as any other.
static inline double dvbt_narrow_t2_stretch(double bw_mhz) {
    const dvbt_narrow_t* n = dvbt_narrow_find(bw_mhz);
    return n ? 1.0 / n->exact_mhz : 1.0;
}
static inline double dvbt_narrow_t2_limit_s(double bw_mhz) {
    const double s = dvbt_narrow_t2_stretch(bw_mhz);
    return s > 4.0 ? 0.250 * s / 4.0 : 0.250;
}

// Two widths are the same channel
static inline int dvbt_bw_same(double a, double b) { return fabs(a - b) < 0.0045; }

#endif
