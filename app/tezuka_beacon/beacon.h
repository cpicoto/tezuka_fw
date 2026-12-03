// beacon.h -- shared types for tezuka_beacon
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef TEZUKA_BEACON_H
#define TEZUKA_BEACON_H

#include <stddef.h>
#include <stdint.h>

// ---------------------------------------------------------------------------
// Tone source: a mode is described as an instantaneous frequency (Hz,
// relative to the beacon frequency) plus an amplitude envelope over time.
// Either a list of constant-frequency segments, or a sampled frequency table
// (used for GFSK-smoothed FT8).
// ---------------------------------------------------------------------------
typedef struct {
	double dur;
	float f;
	float a;
} seg_t;

typedef struct {
	seg_t *seg;
	size_t n, cap, i;
	float *tab;
	size_t ntab;
	double tab_rate;
	double ramp;      // envelope rise/fall time (s), raised-cosine shaped
	double total;     // total duration (s)
	double t, tseg, env;
	double wav_base;  // audio frequency added when rendering to a WAV file
} src_t;

void src_init(src_t *s, double ramp);
void src_add(src_t *s, double dur, double f, double a);
void src_set_table(src_t *s, float *tab, size_t n, double rate);
void src_finish(src_t *s);
// Returns 0 at the end; *a is the linear envelope (0..1), to be shaped as
// 0.5 - 0.5 cos(pi * a) by the caller.
int src_next(src_t *s, double dt, float *f, float *a);
void src_free(src_t *s);

// ---------------------------------------------------------------------------
// Modes (modes.c)
// ---------------------------------------------------------------------------
int mode_cw(src_t *s, const char *text, double wpm, double tail_s);
int mode_rtty(src_t *s, const char *text, double baud, double shift);
int mode_ft8(src_t *s, const char *msg, double f0);
int mode_q65(src_t *s, const char *msg, double f0, int period, char submode);

enum { SSTV_M1, SSTV_S1, SSTV_R36 };
int sstv_parse(const char *name);
void sstv_size(int sstv, int *w, int *h);
int mode_sstv(src_t *s, int sstv, const uint8_t *rgb);

// ---------------------------------------------------------------------------
// Identification card renderer (card.c)
// ---------------------------------------------------------------------------
void render_card(uint8_t *rgb, int w, int h, const char *const *lines, int nlines);

// ---------------------------------------------------------------------------
// Analog TV frame (tv.c)
// ---------------------------------------------------------------------------
typedef struct {
	int ntsc;          // 0 = 625/50, 1 = 525/60 (monochrome)
	int am;            // 0 = FM-TV, 1 = AM-TV (negative modulation, VSB)
	double rate;       // sample rate (Hz)
	double dev;        // FM: peak deviation (Hz) for sync tip / peak white
	double sound;      // sound subcarrier/carrier offset (Hz), 0 = none
	double bb_off;     // baseband offset of the vision carrier (Hz)
	int sign;          // -1 inverts the modulation (high-side xvtr), not bb_off
	double level;      // peak output level (0..1 of DAC full scale)
} tv_cfg_t;

// Returns interleaved int16 samples (I,Q) for exactly one frame, suitable
// for replay by the FPGA DMA in cyclic mode.
int16_t *tv_build(const tv_cfg_t *c, const uint8_t *rgb, int w, int h, size_t *nsamp);
void tv_image_size(int ntsc, int *w, int *h);
// Rounds f to the nearest frequency that is periodic over one frame.
double tv_frame_periodic(int ntsc, double f);

// ---------------------------------------------------------------------------
// IIO transmit (iio_tx.c)
//
// The sample path is always TX1 via the FPGA DMA (streamed or cyclic). The
// FPGA resources used to improve quality and offload the CPU:
//  - the AXI-DDS tone generator drives TX2 for the doubler plan, while TX1
//    keeps its DMA source (per-channel DAC_DDS_SEL);
//  - the 8x TX FIR interpolator, when the bitstream has one (LibreSDR),
//    so narrowband modes are fed at 1/8 of the converter rate;
//  - the DMA cyclic mode replays whole TV frames with no CPU involvement.
// ---------------------------------------------------------------------------
typedef struct iiotx iiotx_t;

typedef struct {
	long long lo;        // requested TX LO (Hz)
	long long rate;      // converter (AD9361) sample rate, 0 = keep current
	long long bw;        // RF bandwidth, 0 = keep current
	double gain, gain2;  // TX1/TX2 hardware gain (dB, <= 0)
	int interp;          // try to enable the FPGA 8x interpolator
	int tx2;             // drive TX2 from the FPGA DDS
	double tx2_freq;     // TX2 DDS tone offset (Hz)
	double tx2_scale;    // TX2 DDS tone amplitude (0..1)
} iiotx_cfg_t;

iiotx_t *iiotx_open(const char *uri);
int iiotx_has_tx2(iiotx_t *t);
int iiotx_has_interp(iiotx_t *t);
long long iiotx_get_rate(iiotx_t *t);
// Saves the current TX state, then applies cfg. On return *lo_actual is the
// LO read back from the driver and *dma_rate the rate at which DMA samples
// are consumed (converter rate, or converter rate / 8 when interpolating).
int iiotx_setup(iiotx_t *t, const iiotx_cfg_t *cfg, long long *lo_actual, double *dma_rate);
int iiotx_stream_begin(iiotx_t *t, size_t nsamp);
int16_t *iiotx_stream_ptr(iiotx_t *t);
int iiotx_stream_push(iiotx_t *t);
int iiotx_cyclic(iiotx_t *t, const int16_t *iq, size_t nsamp);
void iiotx_close(iiotx_t *t); // destroys buffers and restores saved state

#endif
