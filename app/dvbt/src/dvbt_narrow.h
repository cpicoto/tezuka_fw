// ============================================================================
// Narrow DVB-T channels for amateur use: 62.5, 125, 250, 333, 500 and 667 kHz
// ============================================================================
// The modem rate is bw * 8/7 as for every other width. The AD9361 cannot go that
// low, so the FPGA cores change the rate by 3 (their FIR) times `cic` (cic_interp.v
// in the transmitter, CAP_VER bit 7; cic_decim.v in the receiver, CAP_VER bit 9).
// Both set the ratio and the output shift of the CIC in CTRL[27:17].
//
// Every one is 2 MHz over a whole number, so all of them run on 6.857143 MSPS, the
// AD9361 clock of 2 and 6 MHz: the board receives 6 MHz while it transmits any of
// them. 1 MHz does so too (ratio 2) with the output shifts of a newer bitstream
// (`low`: CAP_VER bit 8 of the transmitter, bit 11 of the receiver), else it has a
// clock of its own, 3.428571 MSPS. 667 kHz needs those shifts.
//
// Firmware up to v0.3.24-dvbt.13 had 32, 64, 128 and 256 kHz instead, on a clock
// that no wide channel uses.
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
    int    sh_rx_fine;  // the same with up to 4 more bits kept (see dvbt_narrow_fine), of the shifts every cic_decim.v has
    int    sh_rx_low;   // the same with the shifts of a newer bitstream
    int    low;         // needs a newer bitstream
    long   filter_hz;   // RF filter of the receiver. No two are the same: it tells which width is tuned
    long   clock_hz;    // AD9361 sample rate
} dvbt_narrow_t;

#define DVBT_NARROW_N 6

static const dvbt_narrow_t DVBT_NARROW[DVBT_NARROW_N] = {
    { 0.0625, 0.0625,    32, 15, 20, 16, 16, 0, 401000L, 6857143L },
    { 0.125,  0.125,     16, 12, 16, 12, 12, 0, 402000L, 6857143L },
    { 0.25,   0.25,       8,  9, 12,  8,  8, 0, 403000L, 6857143L },
    { 0.333,  1.0 / 3.0,  6,  8, 11,  8,  7, 0, 404000L, 6857143L },
    { 0.5,    0.5,        4,  6,  8,  8,  4, 0, 605000L, 6857143L },
    { 0.667,  2.0 / 3.0,  3,  5,  7,  7,  4, 1, 806000L, 6857143L },
};
// 1 MHz on the same clock. Not a narrow channel in any other way.
static const dvbt_narrow_t DVBT_ONE_MHZ = { 1.0, 1.0, 2, 3, 4, 4, 4, 1, 1500000L, 6857143L };

// The narrow channel of this width, NULL for the widths of 1 MHz and more. The older names (0.032, 0.064,
// 0.128, 0.256) find nothing: a station that still has them is not received in the width next to it.
static inline const dvbt_narrow_t* dvbt_narrow_find(double bw_mhz) {
    for (size_t i = 0; i < DVBT_NARROW_N; ++i)
        if (fabs(bw_mhz - DVBT_NARROW[i].bw_mhz) < 0.001) return &DVBT_NARROW[i];
    return NULL;
}

// Averaging of the receiver's frequency estimate (gi_sync.v, T2_CFG[19:18]): over about 8, 4, 2 symbols or none (0..3).
// An OFDM symbol of 62.5 kHz lasts 30 ms and its carriers are 35 Hz apart. A board whose oscillator drifts by a few Hz
// within 8 symbols then loses 256-QAM. Wide channels keep the long average, which is the better one in noise.
static inline int dvbt_narrow_cfo_avg(double bw_mhz) {
    return bw_mhz < 0.1 ? 3 : bw_mhz < 0.2 ? 2 : bw_mhz < 0.4 ? 1 : 0;
}

// For settings and presets saved by an older firmware: the narrow width that took the place of theirs
static inline double dvbt_narrow_saved(double bw_mhz) {
    static const double was[4] = { 0.032, 0.064, 0.128, 0.256 }, now[4] = { 0.0625, 0.0625, 0.125, 0.25 };
    for (int i = 0; i < 4; ++i)
        if (fabs(bw_mhz - was[i]) < 0.0005) return now[i];
    return bw_mhz;
}

// The same for a bitstream with narrow channels (`have`) and with the newer shifts (`low`)
static inline const dvbt_narrow_t* dvbt_narrow_have(double bw_mhz, int have, int low) {
    const dvbt_narrow_t* n = have ? dvbt_narrow_find(bw_mhz) : NULL;
    return (n && n->low && !low) ? NULL : n;
}

// What the CIC does for this width, 1 MHz included; NULL: nothing
static inline const dvbt_narrow_t* dvbt_cic_have(double bw_mhz, int have, int low) {
    if (have && low && fabs(bw_mhz - 1.0) < 0.05) return &DVBT_ONE_MHZ;
    return dvbt_narrow_have(bw_mhz, have, low);
}

// The narrow widths as the beginning of a JSON list, "" without them
static inline const char* dvbt_narrow_json(int have, int low) {
    return !have ? "" : low ? "0.0625,0.125,0.25,0.333,0.5,0.667," : "0.0625,0.125,0.25,0.333,0.5,";
}
// A JSON list of widths: the narrow ones the bitstream has, then `wide` (a string literal). Constant texts, as
// several requests may ask at the same time.
#define DVBT_WIDTHS_JSON(have, low, wide) (!(have) ? "[" wide "]" : (low) ? "[0.0625,0.125,0.25,0.333,0.5,0.667," wide "]" \
                                                                        : "[0.0625,0.125,0.25,0.333,0.5," wide "]")

// The width the sample and bit rates follow from (1/3 MHz for "0.333")
static inline double dvbt_bw_exact_mhz(double bw_mhz) {
    const dvbt_narrow_t* n = dvbt_narrow_find(bw_mhz);
    return n ? n->exact_mhz : bw_mhz;
}

// CTRL[27:17] of the transmit or receive core; 0 for NULL
static inline uint32_t dvbt_cic_ctrl(const dvbt_narrow_t* n, int shift) {
    return n ? ((uint32_t)(n->cic - 1) << 17) | ((uint32_t)shift << 23) : 0U;
}

// The receive core's gi_sync takes no notice of a signal of less than about 2 steps rms, and in a narrow channel
// even a good signal can be that small: most of what fills the converter is noise beside it. The samples are 12 bits
// wide in 16, so the decimator can keep 4 more bits (older bitstreams: 3 at 333 kHz, none at 500 kHz).
// Not with a level near full scale, where the sums of gi_sync could overflow: level_db is the receiver's gain
// less its RSSI figure, about -22 when the AGC is in charge, -40 without a signal.
static inline int dvbt_narrow_fine(int fine_now, double level_db) {
    return level_db < (fine_now ? -10.0 : -14.0);
}

// AD9361 samples per modem sample: 1, 3, or 3 times the CIC ratio
static inline int dvbt_cic_ratio(const dvbt_narrow_t* n, int x3) { return n ? 3 * n->cic : (x3 ? 3 : 1); }

// DVB-T2 (dvbt2_mod.h): how many times longer than asked for a frame is made in a narrow channel.
// P1 and the 8 P2 symbols take as many samples in every channel, so a frame of 64 ms would have room for them
// alone, or not even for them. The duration grows as the width shrinks, and with it, below 250 kHz, the limit
// of 250 ms: EN 302 755 has no such channels, and the shortest frame there is, 16 data symbols, lasts 0.37 s
// at 125 kHz and 0.74 s at 62.5 kHz. The frame says in L1 how many symbols it has, as any other.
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
