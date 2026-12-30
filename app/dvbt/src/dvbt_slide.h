// ============================================================================
// The receive LO beside the channel, for the widths up to 2 MHz
// ============================================================================
// The AD9361 takes out what stands at its LO and keeps adjusting that. On the
// carriers in the middle of a narrow channel this costs 256-QAM blocks (62.5 kHz,
// rate 5/6: every fourth to fifth block, all of them with the LO right on the signal).
// So the LO goes beside the channel and the FPGA turns the samples back before its
// decimators (rx_slide.v, RX_SLIDE at 0x7C, CAP_VER bit 10), whose stopband takes the
// LO out: from 0.583 of the modem rate, which is 0.67 of the width.
//
// The widths up to 2 MHz are sampled three times as fast as they need, or more, so
// there is room. 3 MHz and wider have none and stay as they are.
//
// The slide is a whole number of 1/1024 of the sample rate; the FPGA's table is exact
// for these. The RF filter has to be wider. Its setting also tells which width is tuned
// (rx_bw_from_filter in dvbt_rx_daemon.c), so each width has a value of its own here too,
// different from the one without the slide.
// ============================================================================
#ifndef DVBT_SLIDE_H
#define DVBT_SLIDE_H

#include <math.h>
#include <stddef.h>
#include <stdlib.h>

#define DVBT_SLIDE_MIN_HZ 130000.0
#define DVBT_SLIDE_OF_BW  0.7
#define DVBT_SLIDE_FILE   "/boot/dvbt/rx_slide"   // "up" (or no file): the LO above the channel, "down": below, "off"

typedef struct { double bw_mhz; long filter_hz; } dvbt_slide_t;
#define DVBT_SLIDE_N 9
// twice the slide and the width, and some more
static const dvbt_slide_t DVBT_SLIDE[DVBT_SLIDE_N] = {
    { 0.0625, 411000L }, { 0.125, 511000L }, { 0.25, 661000L }, { 0.333, 861000L }, { 0.5, 1261000L },
    { 0.667, 1661000L }, { 1.0, 2611000L }, { 1.7, 4261000L }, { 2.0, 5061000L },
};
static inline const dvbt_slide_t* dvbt_slide_find(double bw_mhz) {
    for (size_t i = 0; i < DVBT_SLIDE_N; ++i) if (fabs(bw_mhz - DVBT_SLIDE[i].bw_mhz) < 0.001) return &DVBT_SLIDE[i];
    return NULL;
}
// The width a filter setting stands for, 0 when it is not one of these
static inline double dvbt_slide_bw(long filter_hz) {
    for (size_t i = 0; i < DVBT_SLIDE_N; ++i) if (labs(filter_hz - DVBT_SLIDE[i].filter_hz) < 500L) return DVBT_SLIDE[i].bw_mhz;
    return 0.0;
}
// How far, in 1/1024 of the sample rate; 0: the LO stays on the channel. side: 1 above, -1 below, 0 none.
// Where the radio cannot tune to one side it goes to the other.
static inline int dvbt_slide_step(double bw_mhz, long clock_hz, int side, long long freq_hz) {
    if (!side || clock_hz <= 0 || !dvbt_slide_find(bw_mhz)) return 0;
    const double hz = fmax(DVBT_SLIDE_MIN_HZ, DVBT_SLIDE_OF_BW * bw_mhz * 1e6);
    const int step = (int)lround(hz * 1024.0 / (double)clock_hz);
    if (step > 511) return 0;
    if (freq_hz > 0 && side > 0 && (double)freq_hz + hz > 5999e6) side = -1;
    if (freq_hz > 0 && side < 0 && (double)freq_hz - hz < 71e6) side = 1;
    return side > 0 ? step : -step;
}
static inline long long dvbt_slide_hz(int step, long clock_hz) { return llround((double)step * (double)clock_hz / 1024.0); }

#endif
