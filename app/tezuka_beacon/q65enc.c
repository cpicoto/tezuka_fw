// q65enc.c -- Q65 channel encoder
//
// CRC-12 and the puncturing follow q65_encode() in WSJT-X lib/qra/q65/q65.c,
// (c) 2020 Nico Palermo IV3NWV, GPL-3.0-or-later. The (65,15) QRA code over
// GF(64) and its encoder come from third_party/q65 unchanged.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "q65enc.h"
#include "third_party/q65/qracodes.h"
#include "third_party/q65/qra15_65_64_irr_e23.h"

#define CRC12_GEN_POL 0xF01

static void crc12(int *y, const int *x, int sz)
{
	int k, j, t, sr = 0;

	for (k = 0; k < sz; k++) {
		t = x[k];
		for (j = 0; j < 6; j++) {
			if ((t ^ sr) & 0x01)
				sr = (sr >> 1) ^ CRC12_GEN_POL;
			else
				sr = sr >> 1;
			t >>= 1;
		}
	}
	y[0] = sr & 0x3F;
	y[1] = sr >> 6;
}

int q65enc_encode(const int msg[13], int codeword[63])
{
	const qracode *code = &qra15_65_64_irr_e23;
	int x[15], y[65], k;

	if (code->K != 15 || code->N != 65 || code->type != QRATYPE_CRCPUNCTURED2)
		return -1;
	for (k = 0; k < 13; k++)
		x[k] = msg[k] & 0x3F;
	crc12(x + 13, x, 13);
	qra_encode(code, y, x);
	// Drop the two (punctured) CRC symbols.
	for (k = 0; k < 13; k++)
		codeword[k] = y[k];
	for (k = 15; k < 65; k++)
		codeword[k - 2] = y[k];
	return 0;
}
