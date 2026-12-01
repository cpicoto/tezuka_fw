// iio_tx.c -- AD9361 transmit through the FPGA (DMA, DDS, interpolator)
// SPDX-License-Identifier: GPL-3.0-or-later
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <iio.h>
#include "beacon.h"

// cf_axi_dds pcore register access through debugfs (bit 31 selects the
// FPGA core instead of the converter's SPI registers).
#define PCORE_REG(a)          (0x80000000u | (a))
#define REG_CHAN_CNTRL_7(c)   (0x0418 + (c) * 0x40)
#define DATA_SEL_DDS          0

#define MAX_SAVED 32

typedef struct {
	struct iio_channel *ch;
	char attr[40];
	char val[64];
} saved_t;

struct iiotx {
	struct iio_context *ctx;
	struct iio_device *phy, *dds;
	struct iio_channel *out0, *out1, *lo, *d0, *d1;
	struct iio_channel *t2[4]; // TX2_I_F1, TX2_I_F2, TX2_Q_F1, TX2_Q_F2
	struct iio_buffer *buf;
	size_t nsamp;
	int tx2_used;
	saved_t saved[MAX_SAVED];
	int nsaved;
};

static void save(iiotx_t *t, struct iio_channel *ch, const char *attr)
{
	saved_t *s;

	if (!ch || t->nsaved >= MAX_SAVED || !iio_channel_find_attr(ch, attr))
		return;
	s = &t->saved[t->nsaved];
	if (iio_channel_attr_read(ch, attr, s->val, sizeof(s->val)) <= 0)
		return;
	s->ch = ch;
	snprintf(s->attr, sizeof(s->attr), "%s", attr);
	t->nsaved++;
}

static int wr_ll(struct iio_channel *ch, const char *attr, long long v)
{
	int r = ch ? iio_channel_attr_write_longlong(ch, attr, v) : -ENODEV;
	if (r < 0)
		fprintf(stderr, "iio: cannot write %s=%lld: %s\n", attr, v, strerror(-r));
	return r;
}

static int wr_d(struct iio_channel *ch, const char *attr, double v)
{
	int r = ch ? iio_channel_attr_write_double(ch, attr, v) : -ENODEV;
	if (r < 0)
		fprintf(stderr, "iio: cannot write %s=%g: %s\n", attr, v, strerror(-r));
	return r;
}

iiotx_t *iiotx_open(const char *uri)
{
	static const char *t2n[4] = { "TX2_I_F1", "TX2_I_F2", "TX2_Q_F1", "TX2_Q_F2" };
	iiotx_t *t = calloc(1, sizeof(*t));
	int i;

	if (!t)
		return NULL;
	t->ctx = uri && *uri ? iio_create_context_from_uri(uri) : iio_create_default_context();
	if (!t->ctx) {
		fprintf(stderr, "iio: no context\n");
		free(t);
		return NULL;
	}
	t->phy = iio_context_find_device(t->ctx, "ad9361-phy");
	t->dds = iio_context_find_device(t->ctx, "cf-ad9361-dds-core-lpc");
	if (!t->phy || !t->dds) {
		fprintf(stderr, "iio: ad9361-phy / cf-ad9361-dds-core-lpc not found\n");
		iio_context_destroy(t->ctx);
		free(t);
		return NULL;
	}
	t->out0 = iio_device_find_channel(t->phy, "voltage0", true);
	t->out1 = iio_device_find_channel(t->phy, "voltage1", true);
	t->lo = iio_device_find_channel(t->phy, "altvoltage1", true);
	t->d0 = iio_device_find_channel(t->dds, "voltage0", true);
	t->d1 = iio_device_find_channel(t->dds, "voltage1", true);
	for (i = 0; i < 4; i++)
		t->t2[i] = iio_device_find_channel(t->dds, t2n[i], true);
	return t;
}

int iiotx_has_tx2(iiotx_t *t)
{
	return t->out1 && t->t2[0] && t->t2[2];
}

int iiotx_has_interp(iiotx_t *t)
{
	char buf[128];
	long long a, b;

	if (!t->d0 || !iio_channel_find_attr(t->d0, "sampling_frequency_available"))
		return 0;
	if (iio_channel_attr_read(t->d0, "sampling_frequency_available", buf, sizeof(buf)) <= 0)
		return 0;
	return sscanf(buf, "%lld %lld", &a, &b) == 2 && a != b;
}

long long iiotx_get_rate(iiotx_t *t)
{
	long long r = 0;
	if (iio_channel_attr_read_longlong(t->out0, "sampling_frequency", &r) < 0)
		return 0;
	return r;
}

int iiotx_setup(iiotx_t *t, const iiotx_cfg_t *c, long long *lo_actual, double *dma_rate)
{
	long long rate, dr = 0;
	int i;

	// Saved in application order; restored in reverse.
	save(t, t->out0, "sampling_frequency");
	save(t, t->d0, "sampling_frequency");
	save(t, t->out0, "rf_bandwidth");
	save(t, t->out0, "hardwaregain");
	save(t, t->out1, "hardwaregain");
	save(t, t->lo, "frequency");
	save(t, t->lo, "powerdown");

	if (c->rate > 0 && wr_ll(t->out0, "sampling_frequency", c->rate) < 0)
		return -1;
	rate = iiotx_get_rate(t);
	if (c->bw > 0)
		wr_ll(t->out0, "rf_bandwidth", c->bw);
	wr_d(t->out0, "hardwaregain", c->gain);
	if (c->tx2 && t->out1)
		wr_d(t->out1, "hardwaregain", c->gain2);
	if (wr_ll(t->lo, "frequency", c->lo) < 0)
		return -1;
	if (iio_channel_attr_read_longlong(t->lo, "frequency", lo_actual) < 0)
		*lo_actual = c->lo;
	wr_ll(t->lo, "powerdown", 0);

	// FPGA 8x FIR interpolator (TX1 path): the DMA then runs at rate / 8,
	// and the fabric does the image rejection instead of the CPU.
	*dma_rate = (double)rate;
	if (t->d0) {
		long long want = c->interp && iiotx_has_interp(t) ? rate / 8 : rate;
		if (iio_channel_find_attr(t->d0, "sampling_frequency")) {
			wr_ll(t->d0, "sampling_frequency", want);
			if (iio_channel_attr_read_longlong(t->d0, "sampling_frequency", &dr) == 0 && dr > 0)
				*dma_rate = (double)dr;
		}
	}

	// TX2 carries a clean CW tone from the FPGA DDS (no DMA bandwidth, no
	// CPU, and no quantisation noise from a software NCO).
	if (c->tx2) {
		static const char *attrs[3] = { "frequency", "scale", "phase" };
		double f = c->tx2_freq < 0 ? -c->tx2_freq : c->tx2_freq;
		double sc = c->tx2_scale > 0 && c->tx2_scale <= 1 ? c->tx2_scale : 0.5;

		if (!iiotx_has_tx2(t)) {
			fprintf(stderr, "iio: TX2 not available (set mode=2r2t in u-boot env)\n");
			return -1;
		}
		for (i = 0; i < 4; i++)
			for (int a = 0; a < 3; a++)
				save(t, t->t2[i], attrs[a]);
		save(t, t->t2[0], "raw");
		for (i = 0; i < 4; i++)
			wr_ll(t->t2[i], "frequency", (long long)(f + 0.5));
		wr_d(t->t2[1], "scale", 0);
		wr_d(t->t2[3], "scale", 0);
		wr_d(t->t2[0], "scale", sc);
		wr_d(t->t2[2], "scale", sc);
		// I = cos, Q = +/-sin -> single tone above / below the LO
		wr_ll(t->t2[0], "phase", 90000);
		wr_ll(t->t2[2], "phase", c->tx2_freq < 0 ? 180000 : 0);
		wr_ll(t->t2[0], "raw", 1);
		t->tx2_used = 1;
	}
	return 0;
}

// Enabling the DMA buffer switches every DAC channel to DMA; give TX2
// (channels 2 and 3) back to the DDS.
static void tx2_to_dds(iiotx_t *t)
{
	int ch;

	if (!t->tx2_used)
		return;
	for (ch = 2; ch < 4; ch++)
		if (iio_device_reg_write(t->dds, PCORE_REG(REG_CHAN_CNTRL_7(ch)), DATA_SEL_DDS) < 0)
			fprintf(stderr, "iio: cannot select DDS for DAC channel %d\n", ch);
}

static int create(iiotx_t *t, size_t n, int cyclic)
{
	if (!t->d0 || !t->d1)
		return -1;
	iio_channel_enable(t->d0);
	iio_channel_enable(t->d1);
	if (!cyclic)
		iio_device_set_kernel_buffers_count(t->dds, 4);
	t->buf = iio_device_create_buffer(t->dds, n, cyclic);
	if (!t->buf) {
		fprintf(stderr, "iio: cannot create %zu-sample buffer: %s\n", n, strerror(errno));
		return -1;
	}
	if (iio_buffer_step(t->buf) != 4) {
		fprintf(stderr, "iio: unexpected buffer layout\n");
		return -1;
	}
	t->nsamp = n;
	tx2_to_dds(t);
	return 0;
}

int iiotx_stream_begin(iiotx_t *t, size_t nsamp)
{
	return create(t, nsamp, 0);
}

int16_t *iiotx_stream_ptr(iiotx_t *t)
{
	return t->buf ? iio_buffer_start(t->buf) : NULL;
}

int iiotx_stream_push(iiotx_t *t)
{
	ssize_t r = iio_buffer_push(t->buf);
	if (r < 0) {
		fprintf(stderr, "iio: push failed: %s\n", strerror((int)-r));
		return -1;
	}
	return 0;
}

int iiotx_cyclic(iiotx_t *t, const int16_t *iq, size_t nsamp)
{
	if (create(t, nsamp, 1))
		return -1;
	memcpy(iio_buffer_start(t->buf), iq, nsamp * 4);
	return iiotx_stream_push(t);
}

void iiotx_close(iiotx_t *t)
{
	int i;

	if (!t)
		return;
	if (t->buf)
		iio_buffer_destroy(t->buf);
	for (i = t->nsaved - 1; i >= 0; i--)
		iio_channel_attr_write(t->saved[i].ch, t->saved[i].attr, t->saved[i].val);
	iio_context_destroy(t->ctx);
	free(t);
}
