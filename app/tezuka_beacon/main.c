// tezuka_beacon -- beacon transmitter for AD9361/AD9363 SDR boards
// Modes: CW, RTTY, FT8, Q65, SSTV (M1/S1/R36), FM-TV and AM-TV.
// SPDX-License-Identifier: GPL-3.0-or-later
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include "beacon.h"

#define NCO_BITS 14
#define NCO_N (1 << NCO_BITS)
#define MAX_LINES 8

enum { M_CW, M_RTTY, M_FT8, M_Q65, M_SSTV, M_FMTV, M_AMTV };
enum { P_DIRECT, P_DOUBLER, P_XVTR };

static const char *mode_names[] = { "cw", "rtty", "ft8", "q65", "sstv", "fmtv", "amtv" };
static volatile sig_atomic_t stop;
static float costab[NCO_N];

typedef struct {
	int mode, plan, xvtr_high, interp, tv_ntsc, sstv, nbfm, info, nlines;
	double freq, xvtr_lo, offset, off_a, off_b, gain, gain2, tx2_level, level;
	double wpm, cw_tail, rtty_baud, rtty_shift, audio, fm_dev, duration, at;
	double tv_rate, tv_dev, tv_sound, wav_rate;
	long long rate;
	int q65_period;
	char q65_sub;
	const char *text, *uri, *out, *wav, *ptt_file;
	const char *lines[MAX_LINES];
} opts_t;

// Result of the frequency planner.
typedef struct {
	double lo;      // TX LO to request
	double bb;      // baseband offset of the signal (TX1)
	double tx2;     // TX2 DDS tone offset (doubler)
	int sign;       // -1: inverted spectrum (high-side transverter)
	double ifreq;   // frequency at the SDR output
} plan_t;

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: tezuka_beacon --mode cw|rtty|ft8|q65|sstv|fmtv|amtv --freq HZ [options]\n"
		"  --text S        message (CW/RTTY text, FT8/Q65 message)\n"
		"  --line S        ID card line for SSTV/TV (repeatable, first = callsign)\n"
		"  --wpm N --cw-tail S --rtty-baud B --rtty-shift HZ\n"
		"  --audio HZ      FT8/Q65 audio offset above --freq (default 1500)\n"
		"  --q65-period S  15|30|60|120|300 --q65-sub A..E\n"
		"  --sstv m1|s1|r36   --fm (narrowband FM sub-modulation, --fm-dev HZ)\n"
		"  --tv pal|ntsc --tv-rate HZ --tv-dev HZ --tv-sound HZ --duration S\n"
		"  --plan direct|doubler|xvtr --xvtr-lo HZ --xvtr-side low|high\n"
		"  --offset HZ     baseband offset (direct/xvtr) --off-a HZ --off-b HZ (doubler)\n"
		"  --gain DB --gain2 DB --tx2-level 0..1 --level 0..1 --rate SPS --no-interp\n"
		"  --at EPOCH      start time (UNIX seconds, fractional)\n"
		"  --uri URI       IIO context (default local)\n"
		"  --out F.cs16    write IQ instead of transmitting  --wav F.wav --wav-rate HZ\n"
		"  --ptt-file F    hold PTT through watchconsoletx.sh while on air\n"
		"                  (default /tmp/ptt_hold, empty to disable)\n"
		"  --info          print the plan and capabilities as JSON and exit\n");
}

static int is_tv(int m)
{
	return m == M_FMTV || m == M_AMTV;
}

static int make_plan(const opts_t *o, plan_t *p)
{
	memset(p, 0, sizeof(*p));
	p->sign = 1;
	p->ifreq = o->freq;
	switch (o->plan) {
	case P_DIRECT:
		p->bb = o->offset;
		break;
	case P_XVTR:
		if (o->xvtr_lo <= 0)
			return -1;
		p->ifreq = o->xvtr_high ? o->xvtr_lo - o->freq : o->freq - o->xvtr_lo;
		p->sign = o->xvtr_high ? -1 : 1;
		p->bb = o->offset;
		break;
	case P_DOUBLER:
		// Sum product of TX1 (LO + a, modulated) and TX2 (LO + b, DDS tone):
		// RF = 2 LO + a + b
		p->bb = o->off_a;
		p->tx2 = o->off_b;
		p->ifreq = (o->freq - p->bb - p->tx2) / 2 + p->bb;
		break;
	}
	if (o->plan == P_DOUBLER)
		p->lo = (o->freq - p->bb - p->tx2) / 2;
	else
		p->lo = p->ifreq - p->bb;
	if (p->lo < 70e6 || p->lo > 6e9) {
		fprintf(stderr, "LO %.0f Hz out of range (70 MHz .. 6 GHz)\n", p->lo);
		return -1;
	}
	return 0;
}

// Re-centre the baseband offset on the LO actually achieved by the PLL.
static void replan(const opts_t *o, plan_t *p, double lo_act)
{
	if (o->plan == P_DOUBLER)
		p->bb = o->freq - p->tx2 - 2 * lo_act;
	else
		p->bb = p->ifreq - lo_act;
	p->lo = lo_act;
}

static int build_src(const opts_t *o, src_t *s)
{
	switch (o->mode) {
	case M_CW:
		return mode_cw(s, o->text, o->wpm, o->cw_tail);
	case M_RTTY:
		return mode_rtty(s, o->text, o->rtty_baud, o->rtty_shift);
	case M_FT8:
		return mode_ft8(s, o->text, o->audio);
	case M_Q65:
		return mode_q65(s, o->text, o->audio, o->q65_period, o->q65_sub);
	case M_SSTV: {
		int w, h, r;
		uint8_t *rgb;
		sstv_size(o->sstv, &w, &h);
		rgb = malloc((size_t)w * h * 3);
		if (!rgb)
			return -1;
		render_card(rgb, w, h, o->lines, o->nlines);
		r = mode_sstv(s, o->sstv, rgb);
		free(rgb);
		return r;
	}
	}
	return -1;
}

static inline float shape(float env)
{
	return 0.5f - 0.5f * costab[(int)(env * (NCO_N / 2 - 1))];
}

// Narrowband IQ synthesiser: phase-accumulator NCO with a cosine table.
typedef struct {
	src_t *s;
	double fs, bb, dev, amp;
	int sign, fm;
	uint32_t ph, aph;
	double scale;
} synth_t;

static int synth(synth_t *y, int16_t *iq, size_t n)
{
	const double k = 4294967296.0 / y->fs;
	size_t i;
	float f, a;
	int live = 1;

	for (i = 0; i < n; i++) {
		double fo;
		float g;
		if (!live || !src_next(y->s, 1.0 / y->fs, &f, &a)) {
			live = 0;
			iq[2 * i] = iq[2 * i + 1] = 0;
			continue;
		}
		g = shape(a);
		if (y->fm) {
			// Audio tone (f + wav_base) frequency-modulates a constant carrier.
			y->aph += (uint32_t)(int64_t)((f + y->s->wav_base) * k);
			fo = y->bb + y->sign * y->dev * g * costab[y->aph >> (32 - NCO_BITS)];
			g = 1;
		} else {
			fo = y->bb + y->sign * f;
		}
		y->ph += (uint32_t)(int64_t)llround(fo * k);
		{
			uint32_t idx = y->ph >> (32 - NCO_BITS);
			iq[2 * i] = (int16_t)lrintf(y->scale * g * costab[idx]);
			iq[2 * i + 1] = (int16_t)lrintf(y->scale * g * costab[(idx - NCO_N / 4) & (NCO_N - 1)]);
		}
	}
	return live;
}

static void wav_header(FILE *f, int rate, uint32_t nsamp)
{
	uint32_t v32;
	uint16_t v16;

	fwrite("RIFF", 1, 4, f);
	v32 = 36 + nsamp * 2; fwrite(&v32, 4, 1, f);
	fwrite("WAVEfmt ", 1, 8, f);
	v32 = 16; fwrite(&v32, 4, 1, f);
	v16 = 1; fwrite(&v16, 2, 1, f);
	v16 = 1; fwrite(&v16, 2, 1, f);
	v32 = rate; fwrite(&v32, 4, 1, f);
	v32 = rate * 2; fwrite(&v32, 4, 1, f);
	v16 = 2; fwrite(&v16, 2, 1, f);
	v16 = 16; fwrite(&v16, 2, 1, f);
	fwrite("data", 1, 4, f);
	v32 = nsamp * 2; fwrite(&v32, 4, 1, f);
}

// Audio rendering (USB receiver view) for checking with WSJT-X / fldigi / QSSTV.
static int write_wav(const opts_t *o, src_t *s)
{
	int rate = o->wav_rate > 0 ? (int)o->wav_rate : 12000;
	// WSJT-X starts FT8 and short Q65 periods 0.5 s in, Q65 >= 60 s at 1 s.
	double lead = o->mode == M_Q65 && o->q65_period >= 60 ? 1.0 :
		      o->mode == M_FT8 || o->mode == M_Q65 ? 0.5 : 0.2, ph = 0;
	uint32_t n = 0, i, nlead = (uint32_t)(lead * rate);
	FILE *f = fopen(o->wav, "wb");
	float fr, a;

	if (!f) {
		perror(o->wav);
		return -1;
	}
	wav_header(f, rate, 0);
	for (i = 0; i < nlead; i++, n++)
		fwrite(&(int16_t){ 0 }, 2, 1, f);
	while (src_next(s, 1.0 / rate, &fr, &a)) {
		int16_t v;
		ph += 2 * M_PI * (fr + s->wav_base) / rate;
		if (ph > M_PI)
			ph -= 2 * M_PI;
		v = (int16_t)lrint(0.5 * 32767 * (0.5 - 0.5 * cos(M_PI * a)) * cos(ph));
		fwrite(&v, 2, 1, f);
		n++;
	}
	// Pad so FT8/Q65 files cover a whole period for jt9.
	if (o->mode == M_FT8 || o->mode == M_Q65) {
		uint32_t want = (uint32_t)((o->mode == M_FT8 ? 15 : o->q65_period) * rate);
		for (; n < want; n++)
			fwrite(&(int16_t){ 0 }, 2, 1, f);
	}
	fseek(f, 0, SEEK_SET);
	wav_header(f, rate, n);
	fclose(f);
	return 0;
}

static void wait_until(double at)
{
	struct timespec ts;
	double now;

	if (at <= 0)
		return;
	for (;;) {
		clock_gettime(CLOCK_REALTIME, &ts);
		now = ts.tv_sec + ts.tv_nsec * 1e-9;
		if (now >= at || stop)
			return;
		ts.tv_sec = 0;
		ts.tv_nsec = (long)((at - now > 0.2 ? 0.2 : at - now) * 1e9);
		nanosleep(&ts, NULL);
	}
}

static void sleep_for(double s)
{
	while (s > 0 && !stop) {
		struct timespec ts = { 0, 100000000 };
		nanosleep(&ts, NULL);
		s -= 0.1;
	}
}

static int run_tv(const opts_t *o, iiotx_t *t, const plan_t *p0)
{
	tv_cfg_t c = { 0 };
	plan_t p = *p0;
	iiotx_cfg_t ic = { 0 };
	long long lo_act = 0;
	double dma;
	int w, h, r = -1;
	uint8_t *rgb;
	int16_t *iq;
	size_t n;

	c.ntsc = o->tv_ntsc;
	c.am = o->mode == M_AMTV;
	c.rate = o->tv_rate > 0 ? o->tv_rate : (c.am ? 16e6 : 20e6);
	c.dev = o->tv_dev;
	c.sound = o->tv_sound;
	c.sign = p.sign;
	c.level = o->level;

	if (t) {
		ic.lo = llround(p.lo);
		ic.rate = (long long)c.rate;
		ic.bw = (long long)(c.am ? 8e6 : fmin(c.rate * 0.9, 18e6));
		ic.gain = o->gain;
		ic.gain2 = o->gain2;
		ic.tx2 = o->plan == P_DOUBLER;
		ic.tx2_freq = p.tx2;
		ic.tx2_scale = o->tx2_level;
		if (iiotx_setup(t, &ic, &lo_act, &dma))
			return -1;
		replan(o, &p, (double)lo_act);
		c.rate = dma;
	}
	c.bb_off = p.bb;

	tv_image_size(c.ntsc, &w, &h);
	rgb = malloc((size_t)w * h * 3);
	if (!rgb)
		return -1;
	render_card(rgb, w, h, o->lines, o->nlines);
	iq = tv_build(&c, rgb, w, h, &n);
	free(rgb);

	if (o->out) {
		FILE *f = fopen(o->out, "wb");
		if (f) {
			r = fwrite(iq, 4, n, f) == n ? 0 : -1;
			fclose(f);
		}
	} else if (t) {
		wait_until(o->at);
		// The FPGA DMA replays the frame forever; the CPU just waits.
		if (!stop && iiotx_cyclic(t, iq, n) == 0) {
			fprintf(stderr, "on air: %s, %zu-sample cyclic frame\n", mode_names[o->mode], n);
			sleep_for(o->duration > 0 ? o->duration : 30);
			r = 0;
		}
	}
	free(iq);
	return r;
}

static int run_nb(const opts_t *o, iiotx_t *t, const plan_t *p0)
{
	src_t s;
	synth_t y = { 0 };
	plan_t p = *p0;
	iiotx_cfg_t ic = { 0 };
	long long lo_act = 0;
	double dma = 0;
	int r = -1;

	if (build_src(o, &s)) {
		fprintf(stderr, "cannot build %s transmission\n", mode_names[o->mode]);
		return -1;
	}
	if (o->wav) {
		r = write_wav(o, &s);
		src_free(&s);
		return r;
	}
	y.s = &s;
	y.sign = p.sign;
	y.fm = o->nbfm;
	y.dev = o->fm_dev > 0 ? o->fm_dev : 3000;
	y.scale = o->level * 32767;

	if (t) {
		long long cur = iiotx_get_rate(t);
		ic.lo = llround(p.lo);
		ic.rate = o->rate > 0 ? o->rate : (cur >= 2000000 && cur <= 6200000 ? 0 : 2400000);
		ic.bw = 1500000;
		ic.gain = o->gain;
		ic.gain2 = o->gain2;
		ic.interp = o->interp;
		ic.tx2 = o->plan == P_DOUBLER;
		ic.tx2_freq = p.tx2;
		ic.tx2_scale = o->tx2_level;
		if (iiotx_setup(t, &ic, &lo_act, &dma))
			goto out;
		replan(o, &p, (double)lo_act);
	} else {
		dma = o->rate > 0 ? (double)o->rate : 300000;
	}
	y.fs = dma;
	y.bb = p.bb;
	if (fabs(p.bb) + 5000 > dma / 2 * 0.8) {
		fprintf(stderr, "baseband offset %.0f Hz does not fit %.0f sps\n", p.bb, dma);
		goto out;
	}
	fprintf(stderr, "%s: LO %.0f Hz, baseband %+.0f Hz, %.0f sps%s, %.1f s\n",
		mode_names[o->mode], p.lo, p.bb, dma,
		t && dma < iiotx_get_rate(t) ? " (FPGA 8x interpolation)" : "", s.total);

	if (o->out) {
		size_t blk = 65536;
		int16_t *buf = malloc(blk * 4);
		FILE *f = fopen(o->out, "wb");
		if (!buf || !f) {
			free(buf);
			if (f)
				fclose(f);
			goto out;
		}
		for (;;) {
			int live = synth(&y, buf, blk);
			fwrite(buf, 4, blk, f);
			if (!live)
				break;
		}
		fclose(f);
		free(buf);
		r = 0;
	} else if (t) {
		size_t blk = (size_t)(dma / 20);
		int i, live;
		if (blk < 4096)
			blk = 4096;
		if (iiotx_stream_begin(t, blk))
			goto out;
		live = synth(&y, iiotx_stream_ptr(t), blk);
		wait_until(o->at);
		while (!stop) {
			if (iiotx_stream_push(t))
				goto out;
			if (!live)
				break;
			live = synth(&y, iiotx_stream_ptr(t), blk);
		}
		// Flush the kernel queue with silence so the tail is fully sent.
		for (i = 0; i < 4 && !stop; i++) {
			memset(iiotx_stream_ptr(t), 0, blk * 4);
			iiotx_stream_push(t);
		}
		r = 0;
	}
out:
	src_free(&s);
	return r;
}

static int parse_mode(const char *m)
{
	unsigned i;
	for (i = 0; i < sizeof(mode_names) / sizeof(*mode_names); i++)
		if (!strcasecmp(m, mode_names[i]))
			return (int)i;
	return -1;
}

int main(int argc, char **argv)
{
	enum {
		O_TEXT = 256, O_LINE, O_WPM, O_CWTAIL, O_RBAUD, O_RSHIFT, O_AUDIO, O_QP, O_QS,
		O_SSTV, O_FM, O_FMDEV, O_TV, O_TVRATE, O_TVDEV, O_TVSND, O_DUR, O_PLAN,
		O_XLO, O_XSIDE, O_OFF, O_OFFA, O_OFFB, O_GAIN, O_GAIN2, O_TX2L, O_LEVEL,
		O_RATE, O_NOINTERP, O_AT, O_URI, O_OUT, O_WAV, O_WAVRATE, O_INFO, O_MODE, O_FREQ,
		O_PTT
	};
	static const struct option lo[] = {
		{ "mode", 1, 0, O_MODE }, { "freq", 1, 0, O_FREQ }, { "text", 1, 0, O_TEXT },
		{ "line", 1, 0, O_LINE }, { "wpm", 1, 0, O_WPM }, { "cw-tail", 1, 0, O_CWTAIL },
		{ "rtty-baud", 1, 0, O_RBAUD }, { "rtty-shift", 1, 0, O_RSHIFT },
		{ "audio", 1, 0, O_AUDIO }, { "q65-period", 1, 0, O_QP }, { "q65-sub", 1, 0, O_QS },
		{ "sstv", 1, 0, O_SSTV }, { "fm", 0, 0, O_FM }, { "fm-dev", 1, 0, O_FMDEV },
		{ "tv", 1, 0, O_TV }, { "tv-rate", 1, 0, O_TVRATE }, { "tv-dev", 1, 0, O_TVDEV },
		{ "tv-sound", 1, 0, O_TVSND }, { "duration", 1, 0, O_DUR }, { "plan", 1, 0, O_PLAN },
		{ "xvtr-lo", 1, 0, O_XLO }, { "xvtr-side", 1, 0, O_XSIDE }, { "offset", 1, 0, O_OFF },
		{ "off-a", 1, 0, O_OFFA }, { "off-b", 1, 0, O_OFFB }, { "gain", 1, 0, O_GAIN },
		{ "gain2", 1, 0, O_GAIN2 }, { "tx2-level", 1, 0, O_TX2L }, { "level", 1, 0, O_LEVEL },
		{ "rate", 1, 0, O_RATE }, { "no-interp", 0, 0, O_NOINTERP }, { "at", 1, 0, O_AT },
		{ "uri", 1, 0, O_URI }, { "out", 1, 0, O_OUT }, { "wav", 1, 0, O_WAV },
		{ "wav-rate", 1, 0, O_WAVRATE }, { "info", 0, 0, O_INFO },
		{ "ptt-file", 1, 0, O_PTT }, { "help", 0, 0, 'h' },
		{ 0, 0, 0, 0 }
	};
	opts_t o = {
		.mode = -1, .plan = P_DIRECT, .interp = 1, .gain = -10, .gain2 = -10,
		.tx2_level = 0.5, .level = 0.7, .wpm = 20, .rtty_baud = 45.45, .rtty_shift = 170,
		.audio = 1500, .q65_period = 60, .q65_sub = 'A', .duration = 30,
		.offset = NAN, .off_a = NAN, .off_b = NAN, .text = "", .ptt_file = "/tmp/ptt_hold",
	};
	iiotx_t *t = NULL;
	plan_t p = { 0 };
	int c, r, i;

	for (i = 0; i < NCO_N; i++)
		costab[i] = (float)cos(2 * M_PI * i / NCO_N);

	while ((c = getopt_long(argc, argv, "h", lo, NULL)) != -1) {
		switch (c) {
		case O_MODE: o.mode = parse_mode(optarg); break;
		case O_FREQ: o.freq = atof(optarg); break;
		case O_TEXT: o.text = optarg; break;
		case O_LINE:
			if (o.nlines < MAX_LINES)
				o.lines[o.nlines++] = optarg;
			break;
		case O_WPM: o.wpm = atof(optarg); break;
		case O_CWTAIL: o.cw_tail = atof(optarg); break;
		case O_RBAUD: o.rtty_baud = atof(optarg); break;
		case O_RSHIFT: o.rtty_shift = atof(optarg); break;
		case O_AUDIO: o.audio = atof(optarg); break;
		case O_QP: o.q65_period = atoi(optarg); break;
		case O_QS: o.q65_sub = optarg[0]; break;
		case O_SSTV: o.sstv = sstv_parse(optarg); break;
		case O_FM: o.nbfm = 1; break;
		case O_FMDEV: o.fm_dev = atof(optarg); break;
		case O_TV: o.tv_ntsc = !strcasecmp(optarg, "ntsc"); break;
		case O_TVRATE: o.tv_rate = atof(optarg); break;
		case O_TVDEV: o.tv_dev = atof(optarg); break;
		case O_TVSND: o.tv_sound = atof(optarg); break;
		case O_DUR: o.duration = atof(optarg); break;
		case O_PLAN:
			o.plan = !strcasecmp(optarg, "doubler") ? P_DOUBLER :
				 !strcasecmp(optarg, "xvtr") ? P_XVTR : P_DIRECT;
			break;
		case O_XLO: o.xvtr_lo = atof(optarg); break;
		case O_XSIDE: o.xvtr_high = !strcasecmp(optarg, "high"); break;
		case O_OFF: o.offset = atof(optarg); break;
		case O_OFFA: o.off_a = atof(optarg); break;
		case O_OFFB: o.off_b = atof(optarg); break;
		case O_GAIN: o.gain = atof(optarg); break;
		case O_GAIN2: o.gain2 = atof(optarg); break;
		case O_TX2L: o.tx2_level = atof(optarg); break;
		case O_LEVEL: o.level = atof(optarg); break;
		case O_RATE: o.rate = atoll(optarg); break;
		case O_NOINTERP: o.interp = 0; break;
		case O_AT: o.at = atof(optarg); break;
		case O_URI: o.uri = optarg; break;
		case O_OUT: o.out = optarg; break;
		case O_WAV: o.wav = optarg; break;
		case O_WAVRATE: o.wav_rate = atof(optarg); break;
		case O_INFO: o.info = 1; break;
		case O_PTT: o.ptt_file = optarg; break;
		default:
			usage();
			return 2;
		}
	}
	if (o.level <= 0 || o.level > 1)
		o.level = 0.7;
	if (o.gain > 0)
		o.gain = 0;
	if (o.gain2 > 0)
		o.gain2 = 0;
	// Narrowband signals sit away from the LO (leakage, DC); TV is centred.
	if (isnan(o.offset))
		o.offset = is_tv(o.mode) ? 0 : 50000;
	if (isnan(o.off_a))
		o.off_a = is_tv(o.mode) ? 0 : 50000;
	if (isnan(o.off_b))
		o.off_b = is_tv(o.mode) ? 0 : 40000;
	// SSTV/TV card lines default to the "|"-separated --text.
	if (!o.nlines && *o.text && (o.mode == M_SSTV || is_tv(o.mode))) {
		char *dup = strdup(o.text), *tok, *save = NULL;
		for (tok = strtok_r(dup, "|", &save); tok && o.nlines < MAX_LINES;
		     tok = strtok_r(NULL, "|", &save))
			o.lines[o.nlines++] = tok;
	}

	if (o.info && o.mode < 0) {
		t = iiotx_open(o.uri);
		if (!t)
			return 1;
		printf("{\"tx2\":%s,\"interp\":%s,\"rate\":%lld}\n",
		       iiotx_has_tx2(t) ? "true" : "false",
		       iiotx_has_interp(t) ? "true" : "false", iiotx_get_rate(t));
		iiotx_close(t);
		return 0;
	}
	if (o.mode < 0 || o.freq <= 0) {
		usage();
		return 2;
	}
	if (o.wav && !is_tv(o.mode))
		return run_nb(&o, NULL, &p) ? 1 : 0;
	if (make_plan(&o, &p))
		return 1;
	if (o.info) {
		printf("{\"mode\":\"%s\",\"freq\":%.0f,\"lo\":%.0f,\"bb\":%.0f,\"tx2\":%.0f,"
		       "\"if\":%.0f,\"inverted\":%s}\n",
		       mode_names[o.mode], o.freq, p.lo, p.bb, p.tx2, p.ifreq,
		       p.sign < 0 ? "true" : "false");
		return 0;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	if (!o.out && !o.wav) {
		t = iiotx_open(o.uri);
		if (!t)
			return 1;
		if (o.plan == P_DOUBLER && !iiotx_has_tx2(t)) {
			fprintf(stderr, "doubler plan needs TX2: fw_setenv mode 2r2t and reboot\n");
			iiotx_close(t);
			return 1;
		}
	}
	// Keyed before the first sample (the DMA-interrupt watcher alone would
	// key up to 1 s late, and may see no interrupts in cyclic mode).
	if (t && o.ptt_file && *o.ptt_file) {
		FILE *f = fopen(o.ptt_file, "w");
		if (f) {
			fprintf(f, "%d\n", (int)getpid());
			fclose(f);
		}
	}
	r = is_tv(o.mode) ? run_tv(&o, t, &p) : run_nb(&o, t, &p);
	iiotx_close(t);
	if (t && o.ptt_file && *o.ptt_file)
		unlink(o.ptt_file);
	return r ? 1 : 0;
}
