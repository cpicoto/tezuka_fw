// card.c -- renders the beacon identification card (callsign, locator, time)
// SPDX-License-Identifier: GPL-3.0-or-later
#include <string.h>
#include "beacon.h"
#include "third_party/font8x8/font8x8_basic.h"

static void fill(uint8_t *rgb, int w, int h, int x0, int y0, int x1, int y1,
		 uint8_t r, uint8_t g, uint8_t b)
{
	int x, y;

	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > w) x1 = w;
	if (y1 > h) y1 = h;
	for (y = y0; y < y1; y++)
		for (x = x0; x < x1; x++) {
			uint8_t *p = &rgb[(y * w + x) * 3];
			p[0] = r;
			p[1] = g;
			p[2] = b;
		}
}

static void text(uint8_t *rgb, int w, int h, int x0, int y0, int sx, int sy,
		 const char *s, uint8_t r, uint8_t g, uint8_t b)
{
	int row, col;

	for (; *s; s++, x0 += 8 * sx) {
		const char *glyph = font8x8_basic[(unsigned char)*s & 0x7f];
		for (row = 0; row < 8; row++)
			for (col = 0; col < 8; col++)
				if (glyph[row] & (1 << col)) {
					int xx = x0 + col * sx, yy = y0 + row * sy;
					// 1 px dark outline improves legibility over the bars
					fill(rgb, w, h, xx - 1, yy - 1, xx + sx + 1, yy + sy + 1, 0, 0, 0);
				}
		for (row = 0; row < 8; row++)
			for (col = 0; col < 8; col++)
				if (glyph[row] & (1 << col))
					fill(rgb, w, h, x0 + col * sx, y0 + row * sy,
					     x0 + (col + 1) * sx, y0 + (row + 1) * sy, r, g, b);
	}
}

// Scale so that "len" characters fit in "avail" pixels, capped to "maxs".
static int fit(int len, int avail, int maxs)
{
	int s = len ? avail / (8 * len) : maxs;
	if (s > maxs)
		s = maxs;
	return s < 1 ? 1 : s;
}

void render_card(uint8_t *rgb, int w, int h, const char *const *lines, int nlines)
{
	static const uint8_t bars[8][3] = {
		{ 235, 235, 235 }, { 235, 235, 16 }, { 16, 235, 235 }, { 16, 235, 16 },
		{ 235, 16, 235 }, { 235, 16, 16 }, { 16, 16, 235 }, { 16, 16, 16 },
	};
	int barh = h / 7, top, avail, y, i, sx, sy, gap;
	int heights[8];

	if (nlines > 8)
		nlines = 8;
	fill(rgb, w, h, 0, 0, w, h, 16, 28, 72);
	fill(rgb, w, h, 0, 0, w, h / 64 + 1, 235, 180, 16);
	for (i = 0; i < 8; i++)
		fill(rgb, w, h, i * w / 8, h - barh, (i + 1) * w / 8, h, bars[i][0], bars[i][1], bars[i][2]);

	// Callsign as big as possible, the other lines at a common smaller size.
	avail = h - barh - h / 16;
	top = h / 32 + 2;
	heights[0] = 0;
	for (i = 0; i < nlines; i++) {
		int len = (int)strlen(lines[i]);
		int maxs = i == 0 ? avail / 24 : avail / 48;
		sx = fit(len, w - w / 16, maxs < 1 ? 1 : maxs);
		heights[i] = 8 * sx;
	}
	{
		int total = 0;
		for (i = 0; i < nlines; i++)
			total += heights[i];
		gap = nlines > 1 ? (avail - total) / (nlines + 1) : (avail - total) / 2;
		if (gap < 2)
			gap = 2;
	}
	y = top + gap;
	for (i = 0; i < nlines; i++) {
		int len = (int)strlen(lines[i]);
		sy = heights[i] / 8;
		sx = sy;
		text(rgb, w, h, (w - len * 8 * sx) / 2, y, sx, sy, lines[i],
		     i == 0 ? 255 : 240, i == 0 ? 210 : 240, i == 0 ? 40 : 240);
		y += heights[i] + gap;
	}
}
