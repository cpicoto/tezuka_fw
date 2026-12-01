// q65enc.h -- Q65 channel encoder (13 GF(64) symbols -> 63 symbols)
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef Q65ENC_H
#define Q65ENC_H

int q65enc_encode(const int msg[13], int codeword[63]);

#endif
