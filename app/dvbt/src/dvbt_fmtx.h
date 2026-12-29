/*
 * FM ATV transmitter in the FPGA (fpga/dvbt/rtl/fmatv_tx_*.v): what the software sends it.
 *
 * The DMA carries line records of 32-bit words (low half = I, high half = Q of the DMA sample):
 *   word 0       0xFA7E << 16 | audio samples in this record (0..4) << 12 | picture row (0 = top)
 *   word 1, 2    up to four 48 kHz sound samples, signed 16 bits, first one in the low half of word 1
 *   word 3..182  720 luma bytes, first pixel in the low byte
 *   then 90      360 Cb bytes, then 90 words with 360 Cr bytes
 * Rows are sent in the order of the transmission: 0, 2, 4 ... (field 1), then 1, 3, 5 ... (field 2).
 * The FPGA makes everything else: sync, burst, colour subcarrier, emphasis, sound subcarrier, FM.
 */
#ifndef DVBT_FMTX_H
#define DVBT_FMTX_H
#include <math.h>
#include <stdint.h>
#include <string.h>

#define FMTX_RATE       30720000u          /* sample rate of the radio */
#define FMTX_MAGIC      0x464D5458u        /* "FMTX", register 0x04 */
#define FMTX_VERSION_AM 0x00010001u        /* register 0x08: from here on it has FMTX_CTRL_AM */
#define FMTX_REC_SYNC   0xFA7Eu
#define FMTX_WIDTH      720
#define FMTX_REC_WORDS  363
#define FMTX_REC_AUDIO  4
#define FMTX_VPP        17920              /* 1 V p-p (sync tip to white) in composite units */

/* registers (0x43C60000) */
enum {
    FMTX_REG_CTRL = 0x00, FMTX_REG_MAGIC = 0x04, FMTX_REG_VERSION = 0x08, FMTX_REG_STATUS = 0x0C,
    FMTX_REG_VGAIN = 0x10, FMTX_REG_CENTER = 0x14, FMTX_REG_SINC = 0x18, FMTX_REG_AGAIN = 0x1C,
    FMTX_REG_SLEVEL = 0x20, FMTX_REG_LINES = 0x24, FMTX_REG_MISSED = 0x28, FMTX_REG_ERRORS = 0x2C
};
#define FMTX_CTRL_ENABLE   0x01u
#define FMTX_CTRL_PAL      0x02u
#define FMTX_CTRL_EMPH     0x04u           /* ITU-R F.405-1 video pre-emphasis */
#define FMTX_CTRL_TX2      0x08u
#define FMTX_CTRL_AM       0x10u           /* AM ATV; the radio runs at 15.36 MS/s, the picture carrier is on its frequency */
#define FMTX_CTRL_DSB      0x20u           /* AM: both sidebands */

typedef struct {
    int      pal, emphasis;
    int32_t  vgain;                        /* phase step per composite unit, 18 bits signed (sign = polarity) */
    uint32_t center;                       /* phase step at composite 0 */
    uint32_t sinc;                         /* sound subcarrier phase step */
    int32_t  again;                        /* sound deviation, 18 bits */
    int32_t  slevel;                       /* sound subcarrier level, 18 bits */
    int      am, dsb;
} FmtxParams;

/* deviation_hz: p-p for 1 V p-p; sound_hz 0 = no sound; sound_level: p-p of the subcarrier / 1 V p-p.
 * The middle between sync tip and white is on the carrier frequency. */
static inline void fmtx_params(FmtxParams *p, int pal, int emphasis, int inverted, double deviation_hz,
                               double sound_hz, double sound_dev_hz, double sound_level) {
    const double turn = 4294967296.0 / FMTX_RATE;
    const double mid = pal ? 0.5 * FMTX_VPP - 5376 : 0.5 * FMTX_VPP - 5120;
    const double dc = emphasis ? pow(10.0, (pal ? -11.0 : -10.0) / 20.0) : 1.0;
    double k = deviation_hz * turn / FMTX_VPP;
    if (inverted) k = -k;
    p->pal = pal; p->emphasis = emphasis; p->am = p->dsb = 0;
    p->vgain = (int32_t)lrint(k);
    p->center = (uint32_t)(int64_t)llrint(-(double)p->vgain * mid * dc);
    p->sinc = (uint32_t)llrint(sound_hz * turn);
    p->again = (int32_t)lrint(sound_dev_hz * turn * 1024.0 / (32767.0 * 640.0 / 256.0));
    p->slevel = sound_hz > 0 ? (int32_t)lrint(sound_level * deviation_hz * 0.5 * turn / 32767.0) : 0;
}

/* AM: sync tip 100 %, blanking 75 %, white 12.5 % of the carrier. peak: level of the sync tip in DAC steps (of 2047);
 * sound_level: amplitude of the sound carrier to that. The registers are in 1/2^18 DAC step. */
static inline void fmtx_params_am(FmtxParams *p, int pal, int dsb, double sound_hz, double sound_dev_hz, double peak, double sound_level) {
    const double turn = 4294967296.0 / (FMTX_RATE / 2), one = 262144.0 * peak;
    const double k = 0.875 * one / FMTX_VPP;
    p->pal = pal; p->emphasis = 0; p->am = 1; p->dsb = dsb;
    p->vgain = (int32_t)lrint(k);
    p->center = (uint32_t)llrint(one - k * (pal ? 5376 : 5120)) + 131073u;      /* half a step for the rounding */
    p->sinc = (uint32_t)llrint(sound_hz * turn);
    p->again = (int32_t)lrint(sound_dev_hz * turn * 256.0 / (32767.0 * 320.0 / 256.0));
    p->slevel = sound_hz > 0 ? (int32_t)lrint(sound_level * one / 32767.0) : 0;
}

static inline void fmtx_record(uint32_t *w, int row, const int16_t *audio, int n_audio,
                               const uint8_t *y, const uint8_t *cb, const uint8_t *cr) {
    int16_t a[FMTX_REC_AUDIO] = {0, 0, 0, 0};
    for (int i = 0; i < n_audio; i++) a[i] = audio[i];
    w[0] = FMTX_REC_SYNC << 16 | (uint32_t)n_audio << 12 | (uint32_t)row;
    memcpy(w + 1, a, 8);
    memcpy(w + 3, y, FMTX_WIDTH);
    memcpy(w + 183, cb, FMTX_WIDTH / 2);
    memcpy(w + 273, cr, FMTX_WIDTH / 2);
}
/* Colour bars (75 %) over a grey ramp, 720 x h yuv420p */
static inline void fmtx_bars(uint8_t *b, int h) {
    static const int rgb[8] = {7, 6, 3, 2, 5, 4, 1, 0};
    uint8_t *y = b, *u = b + 720 * h, *v = u + 180 * h;
    for (int r = 0; r < h; r++) for (int x = 0; x < 720; x++) {
        int k = rgb[x / 90];
        double R = (k >> 2 & 1) * .75, G = (k >> 1 & 1) * .75, B = (k & 1) * .75, Y = .299 * R + .587 * G + .114 * B;
        if (r >= h * 2 / 3) { Y = x / 719.0; R = G = B = Y; }
        y[r * 720 + x] = (uint8_t)lrint(16 + 219 * Y);
        if (!(r & 1) && !(x & 1)) {
            u[r / 2 * 360 + x / 2] = (uint8_t)lrint(128 + 112 * (B - Y) / .886);
            v[r / 2 * 360 + x / 2] = (uint8_t)lrint(128 + 112 * (R - Y) / .701);
        }
    }
}
#endif
