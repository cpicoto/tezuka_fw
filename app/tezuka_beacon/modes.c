// modes.c -- CW, RTTY, FT8, Q65 and SSTV tone schedules
// SPDX-License-Identifier: GPL-3.0-or-later
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "beacon.h"
#include "third_party/ft8/constants.h"
#include "third_party/ft8/encode.h"
#include "third_party/ft8/message.h"
#include "q65enc.h"

// ---------------------------------------------------------------------------
// CW: carrier keyed at the beacon frequency, raised-cosine 5 ms edges.
// ---------------------------------------------------------------------------
static const char *morse(int c)
{
	static const char *alpha[26] = {
		".-", "-...", "-.-.", "-..", ".", "..-.", "--.", "....", "..", ".---",
		"-.-", ".-..", "--", "-.", "---", ".--.", "--.-", ".-.", "...", "-",
		"..-", "...-", ".--", "-..-", "-.--", "--.."
	};
	static const char *digit[10] = {
		"-----", ".----", "..---", "...--", "....-",
		".....", "-....", "--...", "---..", "----."
	};
	c = toupper(c);
	if (c >= 'A' && c <= 'Z')
		return alpha[c - 'A'];
	if (c >= '0' && c <= '9')
		return digit[c - '0'];
	switch (c) {
	case '/': return "-..-.";
	case '?': return "..--..";
	case '.': return ".-.-.-";
	case ',': return "--..--";
	case '=': return "-...-";
	case '-': return "-....-";
	case '+': return ".-.-.";
	case ':': return "---...";
	case '(': return "-.--.";
	case ')': return "-.--.-";
	case '\'': return ".----.";
	case '@': return ".--.-.";
	}
	return NULL;
}

int mode_cw(src_t *s, const char *text, double wpm, double tail_s)
{
	double dot;
	const char *p, *m;
	int pending_gap = 0; // in dot units, emitted lazily

	if (wpm < 5 || wpm > 60)
		wpm = 20;
	dot = 1.2 / wpm;
	src_init(s, 0.005);
	s->wav_base = 700;
	for (p = text; *p; p++) {
		if (*p == ' ') {
			pending_gap = 7;
			continue;
		}
		m = morse(*p);
		if (!m)
			continue;
		if (pending_gap)
			src_add(s, pending_gap * dot, 0, 0);
		for (; *m; m++) {
			src_add(s, (*m == '-' ? 3 : 1) * dot, 0, 1);
			if (m[1])
				src_add(s, dot, 0, 0);
		}
		pending_gap = 3;
	}
	if (tail_s > 0) {
		src_add(s, 3 * dot, 0, 0);
		src_add(s, tail_s, 0, 1);
	}
	src_finish(s);
	return s->n ? 0 : -1;
}

// ---------------------------------------------------------------------------
// RTTY: ITA2, 1 start / 5 data (LSB first) / 1.5 stop. Mark is the beacon
// frequency, space is "shift" Hz below.
// ---------------------------------------------------------------------------
static const char ita2_ltrs[32] = {
	0, 'E', '\n', 'A', ' ', 'S', 'I', 'U', '\r', 'D', 'R', 'J', 'N', 'F', 'C', 'K',
	'T', 'Z', 'L', 'W', 'H', 'Y', 'P', 'Q', 'O', 'B', 'G', 0, 'M', 'X', 'V', 0
};
static const char ita2_figs[32] = {
	0, '3', '\n', '-', ' ', '\'', '8', '7', '\r', 0, '4', 0, ',', '!', ':', '(',
	'5', '+', ')', '2', '#', '6', '0', '1', '9', '?', '&', 0, '.', '/', '=', 0
};
#define ITA2_FIGS 0x1b
#define ITA2_LTRS 0x1f

static void rtty_char(src_t *s, int code, double bit, double shift)
{
	int i;

	src_add(s, bit, -shift, 1);
	for (i = 0; i < 5; i++)
		src_add(s, bit, (code >> i) & 1 ? 0 : -shift, 1);
	src_add(s, 1.5 * bit, 0, 1);
}

int mode_rtty(src_t *s, const char *text, double baud, double shift)
{
	double bit;
	int figs = 0, i, c;
	const char *p;

	if (baud < 10 || baud > 300)
		baud = 45.45;
	if (shift < 20 || shift > 1000)
		shift = 170;
	bit = 1.0 / baud;
	src_init(s, 0.004);
	s->wav_base = 2125 + shift;
	src_add(s, 1.0, 0, 1); // mark idle
	rtty_char(s, ITA2_LTRS, bit, shift);
	rtty_char(s, 0x08, bit, shift);
	rtty_char(s, 0x02, bit, shift);
	for (p = text; *p; p++) {
		c = toupper((unsigned char)*p);
		if (c == '\n') {
			rtty_char(s, 0x08, bit, shift);
			rtty_char(s, 0x02, bit, shift);
			continue;
		}
		for (i = 0; i < 32; i++)
			if (c && ita2_ltrs[i] == c)
				break;
		if (i < 32) {
			if (figs && c != ' ') {
				rtty_char(s, ITA2_LTRS, bit, shift);
				figs = 0;
			}
			rtty_char(s, i, bit, shift);
			continue;
		}
		for (i = 0; i < 32; i++)
			if (c && ita2_figs[i] == c)
				break;
		if (i < 32) {
			if (!figs) {
				rtty_char(s, ITA2_FIGS, bit, shift);
				figs = 1;
			}
			rtty_char(s, i, bit, shift);
		}
	}
	rtty_char(s, 0x08, bit, shift);
	rtty_char(s, 0x02, bit, shift);
	src_add(s, 0.5, 0, 1);
	src_finish(s);
	return 0;
}

// ---------------------------------------------------------------------------
// FT8 / Q65 message packing (77 bits, shared by both modes)
// ---------------------------------------------------------------------------
static void squeeze(const char *in, char *out, size_t n)
{
	size_t j = 0;
	int sp = 1;

	for (; *in && j + 1 < n; in++) {
		if (*in == ' ') {
			if (!sp)
				out[j++] = ' ';
			sp = 1;
		} else {
			out[j++] = (char)toupper((unsigned char)*in);
			sp = 0;
		}
	}
	if (j && out[j - 1] == ' ')
		j--;
	out[j] = 0;
}

// Encode and check by decoding: messages that only survive as hashed
// callsigns ("<...>") are useless for a beacon, so fall back to free text.
static int pack77(const char *msg, uint8_t payload[10])
{
	ftx_message_t m;
	ftx_message_offsets_t off;
	char up[40], back[FTX_MAX_MESSAGE_LENGTH], cmp[40];

	squeeze(msg, up, sizeof(up));
	ftx_message_init(&m);
	if (ftx_message_encode(&m, NULL, up) == FTX_MESSAGE_RC_OK &&
	    ftx_message_decode(&m, NULL, back, &off) == FTX_MESSAGE_RC_OK) {
		squeeze(back, cmp, sizeof(cmp));
		if (!strcmp(cmp, up)) {
			memcpy(payload, m.payload, 10);
			return 0;
		}
	}
	ftx_message_init(&m);
	if (strlen(up) <= 13 && ftx_message_encode_free(&m, up) == FTX_MESSAGE_RC_OK) {
		memcpy(payload, m.payload, 10);
		return 0;
	}
	fprintf(stderr, "message '%s' cannot be sent as a standard or 13-character free-text message\n", msg);
	return -1;
}

// FT8: 79 symbols of 8-GFSK (BT = 2), 6.25 Hz spacing, 160 ms symbols.
// The GFSK-smoothed frequency is precomputed at 12 kHz.
int mode_ft8(src_t *s, const char *msg, double f0)
{
	const int rate = 12000, nsps = 1920; // 0.16 s
	const double k = M_PI * sqrt(2.0 / log(2.0)), bt = 2.0;
	uint8_t payload[10], tones[FT8_NN];
	int ext[FT8_NN + 2];
	float *tab, *pulse;
	int i, j, n = FT8_NN * nsps;

	if (pack77(msg, payload))
		return -1;
	ft8_encode(payload, tones);

	pulse = malloc(3 * nsps * sizeof(float));
	tab = malloc(n * sizeof(float));
	if (!pulse || !tab)
		abort();
	for (i = 0; i < 3 * nsps; i++) {
		double t = i / (double)nsps - 1.5;
		pulse[i] = (float)((erf(k * bt * (t + 0.5)) - erf(k * bt * (t - 0.5))) / 2);
	}
	ext[0] = tones[0];
	for (i = 0; i < FT8_NN; i++)
		ext[i + 1] = tones[i];
	ext[FT8_NN + 1] = tones[FT8_NN - 1];
	for (i = 0; i < n; i++)
		tab[i] = (float)f0;
	// Symbol j of ext[] is centred at (j - 0.5) symbols from the start.
	for (j = 0; j < FT8_NN + 2; j++) {
		int start = (j - 2) * nsps; // pulse spans 3 symbols around centre
		for (i = 0; i < 3 * nsps; i++) {
			int idx = start + i;
			if (idx >= 0 && idx < n)
				tab[idx] += (float)(6.25 * ext[j] * pulse[i]);
		}
	}
	free(pulse);
	src_init(s, 0.02); // 1/8 symbol ramp, as WSJT-X
	src_set_table(s, tab, n, rate);
	src_finish(s);
	return 0;
}

// Q65: 85 symbols (22 sync at tone 0, 63 data at tone 1..64).
int mode_q65(src_t *s, const char *msg, double f0, int period, char submode)
{
	static const int isync[22] = { 1, 9, 12, 13, 15, 22, 23, 26, 27, 33, 35,
				       38, 46, 50, 55, 60, 62, 66, 69, 74, 76, 85 };
	uint8_t payload[10];
	int dgen[13], cw[63], i, j, k, nsps, tone;
	double sym, df;

	switch (period) {
	case 15: nsps = 1800; break;
	case 30: nsps = 3600; break;
	case 60: nsps = 7200; break;
	case 120: nsps = 16000; break;
	case 300: nsps = 41472; break;
	default:
		fprintf(stderr, "invalid Q65 period %d\n", period);
		return -1;
	}
	submode = (char)toupper((unsigned char)submode);
	if (submode < 'A' || submode > 'E')
		submode = 'A';
	if (pack77(msg, payload))
		return -1;
	// 77 bits -> 12 six-bit symbols + one 5-bit symbol shifted left by one.
	for (i = 0; i < 13; i++) {
		int v = 0, nb = i < 12 ? 6 : 5;
		for (j = 0; j < nb; j++) {
			int bit = i * 6 + j;
			v = (v << 1) | ((payload[bit / 8] >> (7 - bit % 8)) & 1);
		}
		dgen[i] = i < 12 ? v : v << 1;
	}
	if (q65enc_encode(dgen, cw))
		return -1;

	sym = nsps / 12000.0;
	df = (12000.0 / nsps) * (1 << (submode - 'A'));
	src_init(s, 0.005);
	for (i = 1, j = 0, k = 0; i <= 85; i++) {
		if (j < 22 && i == isync[j]) {
			j++;
			tone = 0;
		} else {
			tone = cw[k++] + 1;
		}
		src_add(s, sym, f0 + tone * df, 1);
	}
	src_finish(s);
	return 0;
}

// ---------------------------------------------------------------------------
// SSTV: Martin M1, Scottie S1, Robot 36 (colour). 1500 Hz black, 2300 Hz
// white, 1200 Hz sync.
// ---------------------------------------------------------------------------
int sstv_parse(const char *name)
{
	if (!strcasecmp(name, "s1") || !strcasecmp(name, "scottie1"))
		return SSTV_S1;
	if (!strcasecmp(name, "r36") || !strcasecmp(name, "robot36"))
		return SSTV_R36;
	return SSTV_M1;
}

void sstv_size(int sstv, int *w, int *h)
{
	*w = 320;
	*h = sstv == SSTV_R36 ? 240 : 256;
}

static double lum2f(double v)
{
	if (v < 0)
		v = 0;
	if (v > 255)
		v = 255;
	return 1500.0 + v * 800.0 / 255.0;
}

static void vis(src_t *s, int code)
{
	int i, par = 0;

	src_add(s, 0.300, 1900, 1);
	src_add(s, 0.010, 1200, 1);
	src_add(s, 0.300, 1900, 1);
	src_add(s, 0.030, 1200, 1);
	for (i = 0; i < 7; i++) {
		int b = (code >> i) & 1;
		par ^= b;
		src_add(s, 0.030, b ? 1100 : 1300, 1);
	}
	src_add(s, 0.030, par ? 1100 : 1300, 1);
	src_add(s, 0.030, 1200, 1);
}

static void scan(src_t *s, const uint8_t *rgb, int w, int y, int c, double dur)
{
	int x;
	for (x = 0; x < w; x++)
		src_add(s, dur / w, lum2f(rgb[(y * w + x) * 3 + c]), 1);
}

int mode_sstv(src_t *s, int sstv, const uint8_t *rgb)
{
	int w, h, y, x;

	sstv_size(sstv, &w, &h);
	src_init(s, 0.003);
	// 500 ms leader at 1900 Hz helps receivers' AFC before the VIS.
	src_add(s, 0.5, 1900, 1);
	switch (sstv) {
	case SSTV_M1:
		vis(s, 44);
		for (y = 0; y < h; y++) {
			src_add(s, 0.004862, 1200, 1);
			src_add(s, 0.000572, 1500, 1);
			scan(s, rgb, w, y, 1, 0.146432);
			src_add(s, 0.000572, 1500, 1);
			scan(s, rgb, w, y, 2, 0.146432);
			src_add(s, 0.000572, 1500, 1);
			scan(s, rgb, w, y, 0, 0.146432);
			src_add(s, 0.000572, 1500, 1);
		}
		break;
	case SSTV_S1:
		vis(s, 60);
		src_add(s, 0.009, 1200, 1);
		for (y = 0; y < h; y++) {
			src_add(s, 0.0015, 1500, 1);
			scan(s, rgb, w, y, 1, 0.138240);
			src_add(s, 0.0015, 1500, 1);
			scan(s, rgb, w, y, 2, 0.138240);
			src_add(s, 0.009, 1200, 1);
			src_add(s, 0.0015, 1500, 1);
			scan(s, rgb, w, y, 0, 0.138240);
		}
		break;
	case SSTV_R36:
		vis(s, 8);
		for (y = 0; y < h; y++) {
			int even = !(y & 1), y2 = even ? y + 1 : y - 1;
			if (y2 >= h)
				y2 = y;
			src_add(s, 0.009, 1200, 1);
			src_add(s, 0.003, 1500, 1);
			for (x = 0; x < w; x++) {
				const uint8_t *p = &rgb[(y * w + x) * 3];
				double Y = 16 + (65.738 * p[0] + 129.057 * p[1] + 25.064 * p[2]) / 256;
				src_add(s, 0.088 / w, lum2f(Y), 1);
			}
			// Even lines carry R-Y, odd lines B-Y, both averaged over the
			// line pair (as decoders reuse each one for two lines).
			src_add(s, 0.0045, even ? 1500 : 2300, 1);
			src_add(s, 0.0015, 1900, 1);
			for (x = 0; x < w / 2; x++) {
				double r = 0, g = 0, b = 0, c;
				int yy, xx;
				for (yy = 0; yy < 2; yy++)
					for (xx = 0; xx < 2; xx++) {
						const uint8_t *p = &rgb[((yy ? y2 : y) * w + 2 * x + xx) * 3];
						r += p[0] / 4.0;
						g += p[1] / 4.0;
						b += p[2] / 4.0;
					}
				if (even)
					c = 128 + (112.439 * r - 94.154 * g - 18.285 * b) / 256;
				else
					c = 128 + (-37.945 * r - 74.494 * g + 112.439 * b) / 256;
				src_add(s, 0.044 / (w / 2), lum2f(c), 1);
			}
		}
		break;
	}
	src_add(s, 0.3, 1500, 1);
	src_finish(s);
	return 0;
}
