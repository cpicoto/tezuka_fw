// ============================================================================
// ETSI EN 302 755 DVB-T2 frame builder, 2K FFT, SISO, one PLP (C/C++)
// ============================================================================
// Takes the PLP cells of one T2 frame (after the cell / time interleaver) and
// builds what the modulator needs for that frame:
//   1. L1-pre and L1-post signalling: fields, CRC-32, BCH, 16200-bit LDPC,
//      shortening and puncturing, bit interleaver, mapping
//   2. T2 frame of cells: L1 cells spread over the 8 P2 symbols, PLP cells,
//      dummy cells
//   3. Frequency interleaver
//   4. Per OFDM symbol, the 1705 carriers with P2, scattered, continual and
//      edge pilots inserted (the input of the IFFT)
//   5. The P1 symbol, 2048 time-domain samples
//
// The limits are those of the first DVB-T2 version of this firmware
// (doc/dvbt2/implementation_plan.md): T2-Base, 2K, normal carriers, no PAPR
// reduction, no FEF, one PLP of type 1, one RF channel. The PLP coding (BCH,
// LDPC, interleavers, mapping) is not here; it is the T2 library of
// app/zynqrx.
//
// Checked cell for cell against GNU Radio gr-dtv by
// fpga/dvbt/sim/grdtv/t2_frame_check.cpp (run_t2_phase0.sh).
// ============================================================================

#ifndef DVBT2_FRAME_H
#define DVBT2_FRAME_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DVBT2_FFT            2048
#define DVBT2_K_TOTAL        1705   // carriers of a 2K symbol, 0..1704, centre 852
#define DVBT2_N_P2           8      // P2 symbols of a 2K frame
#define DVBT2_C_P2           1118   // data cells of one 2K P2 symbol (SISO)
#define DVBT2_L1PRE_CELLS    1840
#define DVBT2_L1POST_MAX     1504   // L1-post cells, BPSK (QPSK 752, 16-QAM 376, 64-QAM 256)
#define DVBT2_L1POST_INFO    318    // L1-post bits of one PLP, without the CRC
#define DVBT2_P1_LEN         2048
#define DVBT2_PN_CHIPS       2624
// The IFFT output of gr-dtv is scaled by 5 / sqrt(27 * K_total): unit mean power with the pilots
#define DVBT2_IFFT_SCALE     (5.0 / sqrt(27.0 * DVBT2_K_TOTAL))

#define DVBT2_S1_LITE        3      // S1 of a T2-Lite SISO signal (T2-Base SISO is 0)

// Carrier types of dvbt2_frame_t.map_*
#define DVBT2_CAR_DATA       0
#define DVBT2_CAR_P2         1
#define DVBT2_CAR_EMPTY      2      // reserved for tone reservation, sent as zero
#define DVBT2_CAR_SCATTERED  3
#define DVBT2_CAR_CONTINUAL  4

typedef struct { float re, im; } dvbt2_cf;

typedef struct {
    int plp_mod;        // PLP_MOD: 0 QPSK, 1 16-QAM, 2 64-QAM, 3 256-QAM
    int plp_cod;        // PLP_COD: 0 1/2, 1 3/5, 2 2/3, 3 3/4, 4 4/5, 5 5/6; T2-Lite only: 6 1/3, 7 2/5
    int plp_rotation;   // 1 = rotated constellation
    int fec_blocks;     // 16200-bit FEC blocks per T2 frame
    int ti_blocks;      // TIME_IL_LENGTH: time interleaver blocks per frame, 0 = off
    int gi;             // 0 1/32, 1 1/16, 2 1/8, 3 1/4
    int pp;             // pilot pattern 1..7 (2K has 1, 2, 3, 4, 5 and 7)
    int l1_mod;         // L1-post constellation: 0 BPSK, 1 QPSK, 2 16-QAM, 3 64-QAM
    int data_symbols;   // data symbols per frame (L_data), the P2 symbols excluded
    int num_t2_frames;  // T2 frames per superframe (at least 2)
    int t2_version;     // 0 = 1.1.1, 1 = 1.2.1, 2 = 1.3.1
    int l1_scrambled;   // scramble the L1-post (only signalled from version 1.3.1)
    int hem;            // 1 = the PLP uses high efficiency mode (PLP_MODE, from version 1.2.1)
    int cell_id, network_id, t2_system_id;
    uint32_t frequency; // centre frequency in Hz (L1-post FREQUENCY)
    int plp_id, plp_group_id;
    int lite;           // 1 = T2-Lite profile (P1 and L1-pre say so; version 1.3.1, rates 1/3 to 3/4)
} dvbt2_cfg_t;

typedef struct {
    dvbt2_cfg_t cfg;
    int c_data, n_fc, c_fc;         // data cells of a data symbol; cells and data cells of the closing symbol (0 = none)
    int dx, dy;
    int symbols;                    // P2 + data symbols
    int cells_per_block, plp_cells; // PLP cells per FEC block and per frame
    int n_post, n_punc, l1post_cells;
    int dummy_cells, frame_cells;
    float sp_amp, cp_amp, p2_amp;
    uint64_t bch_g[3];              // generator polynomial without its x^168 term
    dvbt2_cf l1pre[DVBT2_L1PRE_CELLS];
    uint16_t h_p2[2][DVBT2_C_P2];   // frequency interleaver, [symbol parity][output cell] -> input cell
    uint16_t h_data[2][DVBT2_K_TOTAL];
    uint16_t h_fc[2][DVBT2_K_TOTAL];
    uint8_t map_p2[DVBT2_K_TOTAL];
    uint8_t map_fc[DVBT2_K_TOTAL];
    uint8_t map_data[4][DVBT2_K_TOTAL]; // by symbol index modulo dy
    uint8_t prbs[DVBT2_K_TOTAL];
    uint8_t pn[DVBT2_PN_CHIPS];
    dvbt2_cf p1[DVBT2_P1_LEN];
    uint8_t work[16200];
} dvbt2_frame_t;

// PN sequence of the frame, one bit per OFDM symbol, MSB first (EN 302 755 annex, 2624 chips)
static const uint8_t dvbt2_pn_table[328] = {
    0x4D, 0xC2, 0xAF, 0x7B, 0xD8, 0xC3, 0xC9, 0xA1, 0xE7, 0x6C, 0x9A, 0x09, 0x0A, 0xF1, 0xC3,
    0x11, 0x4F, 0x07, 0xFC, 0xA2, 0x80, 0x8E, 0x94, 0x62, 0xE9, 0xAD, 0x7B, 0x71, 0x2D, 0x6F,
    0x4A, 0xC8, 0xA5, 0x9B, 0xB0, 0x69, 0xCC, 0x50, 0xBF, 0x11, 0x49, 0x92, 0x7E, 0x6B, 0xB1,
    0xC9, 0xFC, 0x8C, 0x18, 0xBB, 0x94, 0x9B, 0x30, 0xCD, 0x09, 0xDD, 0xD7, 0x49, 0xE7, 0x04,
    0xF5, 0x7B, 0x41, 0xDE, 0xC7, 0xE7, 0xB1, 0x76, 0xE1, 0x2C, 0x56, 0x57, 0x43, 0x2B, 0x51,
    0xB0, 0xB8, 0x12, 0xDF, 0x0E, 0x14, 0x88, 0x7E, 0x24, 0xD8, 0x0C, 0x97, 0xF0, 0x93, 0x74,
    0xAD, 0x76, 0x27, 0x0E, 0x58, 0xFE, 0x17, 0x74, 0xB2, 0x78, 0x1D, 0x8D, 0x38, 0x21, 0xE3,
    0x93, 0xF2, 0xEA, 0x0F, 0xFD, 0x4D, 0x24, 0xDE, 0x20, 0xC0, 0x5D, 0x0B, 0xA1, 0x70, 0x3D,
    0x10, 0xE5, 0x2D, 0x61, 0xE0, 0x13, 0xD8, 0x37, 0xAA, 0x62, 0xD0, 0x07, 0xCC, 0x2F, 0xD7,
    0x6D, 0x23, 0xA3, 0xE1, 0x25, 0xBD, 0xE8, 0xA9, 0xA7, 0xC0, 0x2A, 0x98, 0xB7, 0x02, 0x51,
    0xC5, 0x56, 0xF6, 0x34, 0x1E, 0xBD, 0xEC, 0xB8, 0x01, 0xAA, 0xD5, 0xD9, 0xFB, 0x8C, 0xBE,
    0xA8, 0x0B, 0xB6, 0x19, 0x09, 0x65, 0x27, 0xA8, 0xC4, 0x75, 0xB3, 0xD8, 0xDB, 0x28, 0xAF,
    0x85, 0x43, 0xA0, 0x0E, 0xC3, 0x48, 0x0D, 0xFF, 0x1E, 0x2C, 0xDA, 0x9F, 0x98, 0x5B, 0x52,
    0x3B, 0x87, 0x90, 0x07, 0xAA, 0x5D, 0x0C, 0xE5, 0x8D, 0x21, 0xB1, 0x86, 0x31, 0x00, 0x66,
    0x17, 0xF6, 0xF7, 0x69, 0xEB, 0x94, 0x7F, 0x92, 0x4E, 0xA5, 0x16, 0x1E, 0xC2, 0xC0, 0x48,
    0x8B, 0x63, 0xED, 0x79, 0x93, 0xBA, 0x8E, 0xF4, 0xE5, 0x52, 0xFA, 0x32, 0xFC, 0x3F, 0x1B,
    0xDB, 0x19, 0x92, 0x39, 0x02, 0xBC, 0xBB, 0xE5, 0xDD, 0xAB, 0xB8, 0x24, 0x12, 0x6E, 0x08,
    0x45, 0x9C, 0xA6, 0xCF, 0xA0, 0x26, 0x7E, 0x52, 0x94, 0xA9, 0x8C, 0x63, 0x25, 0x69, 0x79,
    0x1E, 0x60, 0xEF, 0x65, 0x9A, 0xEE, 0x95, 0x18, 0xCD, 0xF0, 0x8D, 0x87, 0x83, 0x36, 0x90,
    0xC1, 0xB7, 0x91, 0x83, 0xED, 0x12, 0x7E, 0x53, 0x36, 0x0C, 0xD8, 0x65, 0x14, 0x85, 0x9A,
    0x28, 0xB5, 0x49, 0x4F, 0x51, 0xAA, 0x48, 0x82, 0x41, 0x9A, 0x25, 0xA2, 0xD0, 0x1A, 0x5F,
    0x47, 0xAA, 0x27, 0x30, 0x1E, 0x79, 0xA5, 0x37, 0x0C, 0xCB, 0x3E, 0x19, 0x7F
};

// P2 carriers reserved for tone reservation, 2K (always left empty in P2)
static const uint16_t dvbt2_p2_reserved_2k[18] = {
    113, 124, 262, 467, 479, 727, 803, 862, 910, 946, 980, 1201, 1322, 1342, 1396, 1397, 1562,
    1565
};

// Continual pilot groups CP1 and CP2 per pilot pattern (carrier index modulo 1632 in 2K)
static const uint16_t dvbt2_cp_pp1[45] = {
    116, 255, 285, 430, 518, 546, 601, 646, 744, 1662, 1893, 1995, 2322, 3309, 3351, 3567, 3813,
    4032, 5568, 5706, 1022, 1224, 1302, 1371, 1495, 2261, 2551, 2583, 2649, 2833, 2925, 3192,
    4266, 5395, 5710, 5881, 8164, 10568, 11069, 11560, 12631, 12946, 13954, 16745, 21494
};

static const uint16_t dvbt2_cp_pp2[42] = {
    116, 318, 390, 430, 474, 518, 601, 646, 708, 726, 1752, 1758, 1944, 2100, 2208, 2466, 3792,
    5322, 5454, 5640, 1022, 1092, 1369, 1416, 1446, 1495, 2598, 2833, 2928, 3144, 4410, 4800,
    5710, 5881, 6018, 6126, 10568, 11515, 12946, 13954, 15559, 16681
};

static const uint16_t dvbt2_cp_pp3[42] = {
    116, 318, 342, 426, 430, 518, 582, 601, 646, 816, 1758, 1764, 2400, 3450, 3504, 3888, 4020,
    4932, 5154, 5250, 5292, 5334, 1022, 1495, 2261, 2551, 2802, 2820, 2833, 2922, 4422, 4752,
    4884, 5710, 8164, 10568, 11069, 11560, 12631, 12946, 16745, 21494
};

static const uint16_t dvbt2_cp_pp4[43] = {
    108, 116, 144, 264, 288, 430, 518, 564, 636, 646, 828, 2184, 3360, 3396, 3912, 4032, 4932,
    5220, 5676, 5688, 601, 1022, 1092, 1164, 1369, 1392, 1452, 1495, 2261, 2580, 2833, 3072,
    4320, 4452, 5710, 5881, 6048, 10568, 11515, 12946, 13954, 15559, 16681
};

static const uint16_t dvbt2_cp_pp5[42] = {
    108, 116, 228, 430, 518, 601, 646, 804, 1644, 1680, 1752, 1800, 1836, 3288, 3660, 4080,
    4932, 4968, 5472, 852, 1022, 1495, 2508, 2551, 2604, 2664, 2736, 2833, 3120, 4248, 4512,
    4836, 5710, 5940, 6108, 8164, 10568, 11069, 11560, 12946, 13954, 21494
};

static const uint16_t dvbt2_cp_pp7[45] = {
    264, 360, 1848, 2088, 2112, 2160, 2256, 2280, 3936, 3960, 3984, 5016, 5136, 5208, 5664, 116,
    430, 518, 601, 646, 1022, 1296, 1368, 1369, 1495, 2833, 3024, 4416, 4608, 4776, 5710, 5881,
    6168, 7013, 8164, 10568, 10709, 11515, 12946, 15559, 23239, 24934, 25879, 26308, 26674
};

// P1: active carriers, S1 and S2 modulation patterns
static const uint16_t dvbt2_p1_carriers[384] = {
    44, 45, 47, 51, 54, 59, 62, 64, 65, 66, 70, 75, 78, 80, 81, 82, 84, 85, 87, 88, 89, 90, 94,
    96, 97, 98, 102, 107, 110, 112, 113, 114, 116, 117, 119, 120, 121, 122, 124, 125, 127, 131,
    132, 133, 135, 136, 137, 138, 142, 144, 145, 146, 148, 149, 151, 152, 153, 154, 158, 160,
    161, 162, 166, 171, 172, 173, 175, 179, 182, 187, 190, 192, 193, 194, 198, 203, 206, 208,
    209, 210, 212, 213, 215, 216, 217, 218, 222, 224, 225, 226, 230, 235, 238, 240, 241, 242,
    244, 245, 247, 248, 249, 250, 252, 253, 255, 259, 260, 261, 263, 264, 265, 266, 270, 272,
    273, 274, 276, 277, 279, 280, 281, 282, 286, 288, 289, 290, 294, 299, 300, 301, 303, 307,
    310, 315, 318, 320, 321, 322, 326, 331, 334, 336, 337, 338, 340, 341, 343, 344, 345, 346,
    350, 352, 353, 354, 358, 363, 364, 365, 367, 371, 374, 379, 382, 384, 385, 386, 390, 395,
    396, 397, 399, 403, 406, 411, 412, 413, 415, 419, 420, 421, 423, 424, 425, 426, 428, 429,
    431, 435, 438, 443, 446, 448, 449, 450, 454, 459, 462, 464, 465, 466, 468, 469, 471, 472,
    473, 474, 478, 480, 481, 482, 486, 491, 494, 496, 497, 498, 500, 501, 503, 504, 505, 506,
    508, 509, 511, 515, 516, 517, 519, 520, 521, 522, 526, 528, 529, 530, 532, 533, 535, 536,
    537, 538, 542, 544, 545, 546, 550, 555, 558, 560, 561, 562, 564, 565, 567, 568, 569, 570,
    572, 573, 575, 579, 580, 581, 583, 584, 585, 586, 588, 589, 591, 595, 598, 603, 604, 605,
    607, 611, 612, 613, 615, 616, 617, 618, 622, 624, 625, 626, 628, 629, 631, 632, 633, 634,
    636, 637, 639, 643, 644, 645, 647, 648, 649, 650, 654, 656, 657, 658, 660, 661, 663, 664,
    665, 666, 670, 672, 673, 674, 678, 683, 684, 689, 692, 696, 698, 699, 701, 702, 703, 704,
    706, 707, 708, 712, 714, 715, 717, 718, 719, 720, 722, 723, 725, 726, 727, 729, 733, 734,
    735, 736, 738, 739, 740, 744, 746, 747, 748, 753, 756, 760, 762, 763, 765, 766, 767, 768,
    770, 771, 772, 776, 778, 779, 780, 785, 788, 792, 794, 795, 796, 801, 805, 806, 807, 809
};

static const uint8_t dvbt2_p1_s1[64] = {
    0x12, 0x47, 0x21, 0x74, 0x1D, 0x48, 0x2E, 0x7B, 0x47, 0x12, 0x74, 0x21, 0x48, 0x1D, 0x7B,
    0x2E, 0x21, 0x74, 0x12, 0x47, 0x2E, 0x7B, 0x1D, 0x48, 0x74, 0x21, 0x47, 0x12, 0x7B, 0x2E,
    0x48, 0x1D, 0x1D, 0x48, 0x2E, 0x7B, 0x12, 0x47, 0x21, 0x74, 0x48, 0x1D, 0x7B, 0x2E, 0x47,
    0x12, 0x74, 0x21, 0x2E, 0x7B, 0x1D, 0x48, 0x21, 0x74, 0x12, 0x47, 0x7B, 0x2E, 0x48, 0x1D,
    0x74, 0x21, 0x47, 0x12
};

static const uint8_t dvbt2_p1_s2[512] = {
    0x12, 0x1D, 0x47, 0x48, 0x21, 0x2E, 0x74, 0x7B, 0x1D, 0x12, 0x48, 0x47, 0x2E, 0x21, 0x7B,
    0x74, 0x12, 0xE2, 0x47, 0xB7, 0x21, 0xD1, 0x74, 0x84, 0x1D, 0xED, 0x48, 0xB8, 0x2E, 0xDE,
    0x7B, 0x8B, 0x47, 0x48, 0x12, 0x1D, 0x74, 0x7B, 0x21, 0x2E, 0x48, 0x47, 0x1D, 0x12, 0x7B,
    0x74, 0x2E, 0x21, 0x47, 0xB7, 0x12, 0xE2, 0x74, 0x84, 0x21, 0xD1, 0x48, 0xB8, 0x1D, 0xED,
    0x7B, 0x8B, 0x2E, 0xDE, 0x21, 0x2E, 0x74, 0x7B, 0x12, 0x1D, 0x47, 0x48, 0x2E, 0x21, 0x7B,
    0x74, 0x1D, 0x12, 0x48, 0x47, 0x21, 0xD1, 0x74, 0x84, 0x12, 0xE2, 0x47, 0xB7, 0x2E, 0xDE,
    0x7B, 0x8B, 0x1D, 0xED, 0x48, 0xB8, 0x74, 0x7B, 0x21, 0x2E, 0x47, 0x48, 0x12, 0x1D, 0x7B,
    0x74, 0x2E, 0x21, 0x48, 0x47, 0x1D, 0x12, 0x74, 0x84, 0x21, 0xD1, 0x47, 0xB7, 0x12, 0xE2,
    0x7B, 0x8B, 0x2E, 0xDE, 0x48, 0xB8, 0x1D, 0xED, 0x1D, 0x12, 0x48, 0x47, 0x2E, 0x21, 0x7B,
    0x74, 0x12, 0x1D, 0x47, 0x48, 0x21, 0x2E, 0x74, 0x7B, 0x1D, 0xED, 0x48, 0xB8, 0x2E, 0xDE,
    0x7B, 0x8B, 0x12, 0xE2, 0x47, 0xB7, 0x21, 0xD1, 0x74, 0x84, 0x48, 0x47, 0x1D, 0x12, 0x7B,
    0x74, 0x2E, 0x21, 0x47, 0x48, 0x12, 0x1D, 0x74, 0x7B, 0x21, 0x2E, 0x48, 0xB8, 0x1D, 0xED,
    0x7B, 0x8B, 0x2E, 0xDE, 0x47, 0xB7, 0x12, 0xE2, 0x74, 0x84, 0x21, 0xD1, 0x2E, 0x21, 0x7B,
    0x74, 0x1D, 0x12, 0x48, 0x47, 0x21, 0x2E, 0x74, 0x7B, 0x12, 0x1D, 0x47, 0x48, 0x2E, 0xDE,
    0x7B, 0x8B, 0x1D, 0xED, 0x48, 0xB8, 0x21, 0xD1, 0x74, 0x84, 0x12, 0xE2, 0x47, 0xB7, 0x7B,
    0x74, 0x2E, 0x21, 0x48, 0x47, 0x1D, 0x12, 0x74, 0x7B, 0x21, 0x2E, 0x47, 0x48, 0x12, 0x1D,
    0x7B, 0x8B, 0x2E, 0xDE, 0x48, 0xB8, 0x1D, 0xED, 0x74, 0x84, 0x21, 0xD1, 0x47, 0xB7, 0x12,
    0xE2, 0x12, 0xE2, 0x47, 0xB7, 0x21, 0xD1, 0x74, 0x84, 0x1D, 0xED, 0x48, 0xB8, 0x2E, 0xDE,
    0x7B, 0x8B, 0x12, 0x1D, 0x47, 0x48, 0x21, 0x2E, 0x74, 0x7B, 0x1D, 0x12, 0x48, 0x47, 0x2E,
    0x21, 0x7B, 0x74, 0x47, 0xB7, 0x12, 0xE2, 0x74, 0x84, 0x21, 0xD1, 0x48, 0xB8, 0x1D, 0xED,
    0x7B, 0x8B, 0x2E, 0xDE, 0x47, 0x48, 0x12, 0x1D, 0x74, 0x7B, 0x21, 0x2E, 0x48, 0x47, 0x1D,
    0x12, 0x7B, 0x74, 0x2E, 0x21, 0x21, 0xD1, 0x74, 0x84, 0x12, 0xE2, 0x47, 0xB7, 0x2E, 0xDE,
    0x7B, 0x8B, 0x1D, 0xED, 0x48, 0xB8, 0x21, 0x2E, 0x74, 0x7B, 0x12, 0x1D, 0x47, 0x48, 0x2E,
    0x21, 0x7B, 0x74, 0x1D, 0x12, 0x48, 0x47, 0x74, 0x84, 0x21, 0xD1, 0x47, 0xB7, 0x12, 0xE2,
    0x7B, 0x8B, 0x2E, 0xDE, 0x48, 0xB8, 0x1D, 0xED, 0x74, 0x7B, 0x21, 0x2E, 0x47, 0x48, 0x12,
    0x1D, 0x7B, 0x74, 0x2E, 0x21, 0x48, 0x47, 0x1D, 0x12, 0x1D, 0xED, 0x48, 0xB8, 0x2E, 0xDE,
    0x7B, 0x8B, 0x12, 0xE2, 0x47, 0xB7, 0x21, 0xD1, 0x74, 0x84, 0x1D, 0x12, 0x48, 0x47, 0x2E,
    0x21, 0x7B, 0x74, 0x12, 0x1D, 0x47, 0x48, 0x21, 0x2E, 0x74, 0x7B, 0x48, 0xB8, 0x1D, 0xED,
    0x7B, 0x8B, 0x2E, 0xDE, 0x47, 0xB7, 0x12, 0xE2, 0x74, 0x84, 0x21, 0xD1, 0x48, 0x47, 0x1D,
    0x12, 0x7B, 0x74, 0x2E, 0x21, 0x47, 0x48, 0x12, 0x1D, 0x74, 0x7B, 0x21, 0x2E, 0x2E, 0xDE,
    0x7B, 0x8B, 0x1D, 0xED, 0x48, 0xB8, 0x21, 0xD1, 0x74, 0x84, 0x12, 0xE2, 0x47, 0xB7, 0x2E,
    0x21, 0x7B, 0x74, 0x1D, 0x12, 0x48, 0x47, 0x21, 0x2E, 0x74, 0x7B, 0x12, 0x1D, 0x47, 0x48,
    0x7B, 0x8B, 0x2E, 0xDE, 0x48, 0xB8, 0x1D, 0xED, 0x74, 0x84, 0x21, 0xD1, 0x47, 0xB7, 0x12,
    0xE2, 0x7B, 0x74, 0x2E, 0x21, 0x48, 0x47, 0x1D, 0x12, 0x74, 0x7B, 0x21, 0x2E, 0x47, 0x48,
    0x12, 0x1D
};

// 16200-bit LDPC codes of the L1 signalling: rows of [count, addresses...], zero padded
static const uint16_t dvbt2_ldpc_1_4s[117] = {
    12, 6295, 9626, 304, 7695, 4839, 4936, 1660, 144, 11203, 5567, 6347, 12557, 12, 10691, 4988,
    3859, 3734, 3071, 3494, 7687, 10313, 5964, 8069, 8296, 11090, 12, 10774, 3613, 5208, 11177,
    7676, 3549, 8746, 6583, 7239, 12265, 2674, 4292, 12, 11869, 3708, 5981, 8718, 4908, 10650,
    6805, 3334, 2627, 10461, 9285, 11120, 3, 7844, 3079, 10773, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3,
    3385, 10854, 5747, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 1360, 12010, 12202, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 3, 6189, 4241, 2343, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 9840, 12726, 4977, 0, 0, 0, 0, 0, 0,
    0, 0, 0
};

static const uint16_t dvbt2_ldpc_1_2s[180] = {
    8, 20, 712, 2386, 6354, 4061, 1062, 5045, 5158, 8, 21, 2543, 5748, 4822, 2348, 3089, 6328,
    5876, 8, 22, 926, 5701, 269, 3693, 2438, 3190, 3507, 8, 23, 2802, 4520, 3577, 5324, 1091,
    4667, 4449, 8, 24, 5140, 2003, 1263, 4742, 6497, 1185, 6202, 3, 0, 4046, 6934, 0, 0, 0, 0,
    0, 3, 1, 2855, 66, 0, 0, 0, 0, 0, 3, 2, 6694, 212, 0, 0, 0, 0, 0, 3, 3, 3439, 1158, 0, 0, 0,
    0, 0, 3, 4, 3850, 4422, 0, 0, 0, 0, 0, 3, 5, 5924, 290, 0, 0, 0, 0, 0, 3, 6, 1467, 4049, 0,
    0, 0, 0, 0, 3, 7, 7820, 2242, 0, 0, 0, 0, 0, 3, 8, 4606, 3080, 0, 0, 0, 0, 0, 3, 9, 4633,
    7877, 0, 0, 0, 0, 0, 3, 10, 3884, 6868, 0, 0, 0, 0, 0, 3, 11, 8935, 4996, 0, 0, 0, 0, 0, 3,
    12, 3028, 764, 0, 0, 0, 0, 0, 3, 13, 5988, 1057, 0, 0, 0, 0, 0, 3, 14, 7411, 3450, 0, 0, 0,
    0, 0
};

// Parity groups punctured, in order: L1-pre, then L1-post for BPSK/QPSK, 16-QAM, 64-QAM
static const uint8_t dvbt2_punc_pre[36] = {
    27, 13, 29, 32, 5, 0, 11, 21, 33, 20, 25, 28, 18, 35, 8, 3, 9, 31, 22, 24, 7, 14, 17, 4, 2,
    26, 16, 34, 19, 10, 12, 23, 1, 6, 30, 15
};

static const uint8_t dvbt2_punc_post_qpsk[25] = {
    6, 4, 18, 9, 13, 8, 15, 20, 5, 17, 2, 24, 10, 22, 12, 3, 16, 23, 1, 14, 0, 21, 19, 7, 11
};

static const uint8_t dvbt2_punc_post_16[25] = {
    6, 4, 13, 9, 18, 8, 15, 20, 5, 17, 2, 22, 24, 7, 12, 1, 16, 23, 14, 0, 21, 10, 19, 11, 3
};

static const uint8_t dvbt2_punc_post_64[25] = {
    6, 15, 13, 10, 3, 17, 21, 8, 5, 19, 2, 23, 16, 24, 7, 18, 1, 12, 20, 0, 4, 14, 9, 11, 22
};

// The 12 factors of the t = 12 BCH generator of 16200-bit frames, coefficient of x^0 first
static const uint8_t dvbt2_bch_factors[180] = {
    1, 1, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0, 1, 0, 0, 1, 1,
    1, 1, 0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 0, 1, 1, 0, 0, 0, 1, 0, 0, 1, 1, 0, 1, 0, 1, 0, 1, 1, 0,
    1, 0, 1, 0, 1, 0, 1, 1, 0, 1, 0, 1, 1, 1, 0, 0, 1, 0, 0, 0, 1, 1, 1, 0, 0, 0, 1, 1, 1, 0, 1,
    0, 0, 1, 1, 1, 0, 0, 1, 1, 0, 1, 1, 1, 0, 0, 0, 0, 1, 0, 0, 1, 1, 1, 1, 0, 0, 1, 1, 1, 1, 1,
    0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 1, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 1, 1, 0, 1, 1, 0, 0, 0, 1,
    0, 0, 0, 0, 0, 0, 1, 1, 0, 1, 1, 1, 1, 1, 0, 1, 1, 1, 1, 0, 1, 0, 0, 1, 1
};

// ---------------------------------------------------------------------------
// bit helpers
// ---------------------------------------------------------------------------
static inline int dvbt2_put(uint8_t* bits, int pos, uint32_t value, int n) {
    for (int i = n - 1; i >= 0; i--) bits[pos++] = (uint8_t)((value >> i) & 1);
    return pos;
}

// CRC-32 (0x04C11DB7, start 0xFFFFFFFF, not inverted) over n bits, appended MSB first
static inline int dvbt2_crc32(uint8_t* bits, int n) {
    uint32_t crc = 0xffffffffu;
    for (int i = 0; i < n; i++) {
        uint32_t b = bits[i] ^ (crc >> 31);
        crc <<= 1;
        if (b) crc ^= 0x04C11DB7u;
    }
    return dvbt2_put(bits, n, crc, 32);
}

// 15-bit PRBS 1 + x^14 + x^15 from state 100101010000000 (the BB scrambler sequence):
// scrambles the L1-post and gives the dummy cells
static inline int dvbt2_prbs15(int* sr) {
    int b = (*sr ^ (*sr >> 1)) & 1;
    *sr >>= 1;
    if (b) *sr |= 0x4000;
    return b;
}

static inline void dvbt2_bch_init(dvbt2_frame_t* f) {
    uint8_t g[200], t[200];
    int len = 1;
    memset(g, 0, sizeof g);
    g[0] = 1;
    for (int k = 0; k < 12; k++) {
        const uint8_t* p = &dvbt2_bch_factors[k * 15];
        memset(t, 0, sizeof t);
        for (int i = 0; i < len; i++)
            if (g[i])
                for (int j = 0; j < 15; j++) t[i + j] ^= p[j];
        len += 14;
        memcpy(g, t, sizeof g);
    }
    f->bch_g[0] = f->bch_g[1] = f->bch_g[2] = 0;
    for (int i = 0; i < 168; i++)
        if (g[i]) f->bch_g[i >> 6] |= (uint64_t)1 << (i & 63);
}

// Systematic BCH (t = 12, 168 parity bits): bits[0..k) in, parity written to bits[k..k+168)
static inline void dvbt2_bch_encode(const dvbt2_frame_t* f, uint8_t* bits, int k) {
    uint64_t s0 = 0, s1 = 0, s2 = 0;
    const uint64_t m40 = ((uint64_t)1 << 40) - 1;
    for (int i = 0; i < k; i++) {
        unsigned fb = bits[i] ^ (unsigned)((s2 >> 39) & 1);
        s2 = ((s2 << 1) | (s1 >> 63)) & m40;
        s1 = (s1 << 1) | (s0 >> 63);
        s0 <<= 1;
        if (fb) { s0 ^= f->bch_g[0]; s1 ^= f->bch_g[1]; s2 ^= f->bch_g[2]; }
    }
    for (int i = 0; i < 168; i++) {
        bits[k + i] = (uint8_t)((s2 >> 39) & 1);
        s2 = ((s2 << 1) | (s1 >> 63)) & m40;
        s1 = (s1 << 1) | (s0 >> 63);
        s0 <<= 1;
    }
}

// 16200-bit LDPC parity: cw[0..k) in, cw[k..16200) out. `tab` has `rows` rows of `cols` entries.
static inline void dvbt2_ldpc_encode(uint8_t* cw, int k, const uint16_t* tab, int rows, int cols, int q) {
    int m = 16200 - k;
    uint8_t* p = cw + k;
    memset(p, 0, (size_t)m);
    for (int r = 0; r < rows; r++) {
        const uint16_t* row = &tab[r * cols];
        for (int n = 0; n < 360; n++) {
            if (!cw[r * 360 + n]) continue;
            for (int c = 1; c <= row[0]; c++) p[(row[c] + n * q) % m] ^= 1;
        }
    }
    for (int j = 1; j < m; j++) p[j] ^= p[j - 1];
}

// Mark `n_punc` parity bits as punctured (value 2): whole groups in the order of `order`, then part of the next
static inline void dvbt2_puncture(uint8_t* parity, const uint8_t* order, int n_punc, int q) {
    int full = n_punc / 360;
    for (int c = 0; c < full; c++)
        for (int i = 0; i < 360; i++) parity[i * q + order[c]] = 2;
    for (int i = 0; i < n_punc - full * 360; i++) parity[i * q + order[full]] = 2;
}

// L1 constellations (EN 302 755 clause 7.3.3.2), `v` holds the cell's bits, first bit in the MSB
static inline dvbt2_cf dvbt2_l1_point(int l1_mod, unsigned v) {
    static const double l16[4] = {3.0, 1.0, -3.0, -1.0};
    static const double l64[8] = {7.0, 5.0, 1.0, 3.0, -7.0, -5.0, -1.0, -3.0};
    dvbt2_cf c;
    double n;
    switch (l1_mod) {
    case 0:
        c.re = v ? -1.0f : 1.0f;
        c.im = 0.0f;
        break;
    case 1:
        n = sqrt(2.0);
        c.re = (float)((v & 2 ? -1.0 : 1.0) / n);
        c.im = (float)((v & 1 ? -1.0 : 1.0) / n);
        break;
    case 2:
        n = sqrt(10.0);
        c.re = (float)(l16[((v & 8) >> 2) | ((v & 2) >> 1)] / n);
        c.im = (float)(l16[((v & 4) >> 1) | (v & 1)] / n);
        break;
    default:
        n = sqrt(42.0);
        c.re = (float)(l64[((v & 0x20) >> 3) | ((v & 8) >> 2) | ((v & 2) >> 1)] / n);
        c.im = (float)(l64[((v & 0x10) >> 2) | ((v & 4) >> 1) | (v & 1)] / n);
        break;
    }
    return c;
}

// ---------------------------------------------------------------------------
// L1-pre: 168 bits + CRC-32, BCH, LDPC rate 1/4, 11488 parity bits punctured, 1840 BPSK cells
// ---------------------------------------------------------------------------
static inline void dvbt2_l1pre_encode(dvbt2_frame_t* f) {
    const dvbt2_cfg_t* c = &f->cfg;
    uint8_t* cw = f->work;
    int n = 0, o = 0;
    memset(cw, 0, 3072);
    n = dvbt2_put(cw, n, 0, 8);                         // TYPE: transport stream
    n = dvbt2_put(cw, n, 0, 1);                         // BWT_EXT
    n = dvbt2_put(cw, n, c->lite ? DVBT2_S1_LITE : 0u, 3); // S1: T2-Base SISO or T2-Lite SISO
    n = dvbt2_put(cw, n, 0, 4);                         // S2: 2K, not mixed
    n = dvbt2_put(cw, n, 0, 1);                         // L1_REPETITION_FLAG
    n = dvbt2_put(cw, n, (uint32_t)c->gi, 3);           // GUARD_INTERVAL
    n = dvbt2_put(cw, n, 0, 4);                         // PAPR
    n = dvbt2_put(cw, n, (uint32_t)c->l1_mod, 4);       // L1_MOD
    n = dvbt2_put(cw, n, 0, 2);                         // L1_COD: 1/2
    n = dvbt2_put(cw, n, 0, 2);                         // L1_FEC_TYPE: 16k
    n = dvbt2_put(cw, n, (uint32_t)f->l1post_cells, 18);// L1_POST_SIZE
    n = dvbt2_put(cw, n, DVBT2_L1POST_INFO, 18);        // L1_POST_INFO_SIZE
    n = dvbt2_put(cw, n, (uint32_t)(c->pp - 1), 4);     // PILOT_PATTERN
    n = dvbt2_put(cw, n, 0, 8);                         // TX_ID_AVAILABILITY
    n = dvbt2_put(cw, n, (uint32_t)c->cell_id, 16);
    n = dvbt2_put(cw, n, (uint32_t)c->network_id, 16);
    n = dvbt2_put(cw, n, (uint32_t)c->t2_system_id, 16);
    n = dvbt2_put(cw, n, (uint32_t)c->num_t2_frames, 8);
    n = dvbt2_put(cw, n, (uint32_t)c->data_symbols, 12);
    n = dvbt2_put(cw, n, 0, 3);                         // REGEN_FLAG
    n = dvbt2_put(cw, n, 0, 1);                         // L1_POST_EXTENSION
    n = dvbt2_put(cw, n, 1, 3);                         // NUM_RF
    n = dvbt2_put(cw, n, 0, 3);                         // CURRENT_RF_IDX
    n = dvbt2_put(cw, n, (uint32_t)c->t2_version, 4);
    n = dvbt2_put(cw, n, (c->t2_version >= 2 && c->l1_scrambled) ? 1u : 0u, 1);
    n = dvbt2_put(cw, n, 0, 1);                         // T2_BASE_LITE
    n = dvbt2_put(cw, n, 0, 4);                         // reserved
    n = dvbt2_crc32(cw, n);                             // 200 bits, the rest of the 3072 is zero padding
    dvbt2_bch_encode(f, cw, 3072);
    dvbt2_ldpc_encode(cw, 3240, dvbt2_ldpc_1_4s, 9, 13, 36);
    dvbt2_puncture(cw + 3240, dvbt2_punc_pre, 31 * 360 + 328, 36);
    for (int i = 0; i < n; i++) f->l1pre[o++] = dvbt2_l1_point(0, cw[i]);
    for (int i = 0; i < 168; i++) f->l1pre[o++] = dvbt2_l1_point(0, cw[3072 + i]);
    for (int i = 0; i < 12960; i++)
        if (cw[3240 + i] != 2) f->l1pre[o++] = dvbt2_l1_point(0, cw[3240 + i]);
}

// ---------------------------------------------------------------------------
// L1-post of T2 frame `frame_idx`: 318 bits + CRC-32, BCH, LDPC rate 1/2, shortened and
// punctured to n_post bits, bit interleaved (16-QAM, 64-QAM), mapped to l1post_cells cells
// ---------------------------------------------------------------------------
static inline void dvbt2_l1post_encode(dvbt2_frame_t* f, int frame_idx, dvbt2_cf* out) {
    const dvbt2_cfg_t* c = &f->cfg;
    uint8_t* cw = f->work;
    uint8_t b[1536], d[1536];
    int n = 0, o = 0, bits = c->l1_mod == 0 ? 1 : 2 * c->l1_mod;
    const uint8_t* order = c->l1_mod == 2 ? dvbt2_punc_post_16 : c->l1_mod == 3 ? dvbt2_punc_post_64 : dvbt2_punc_post_qpsk;
    memset(cw, 0, 7032);
    // configurable part
    n = dvbt2_put(cw, n, 1, 15);                        // SUB_SLICES_PER_FRAME
    n = dvbt2_put(cw, n, 1, 8);                         // NUM_PLP
    n = dvbt2_put(cw, n, 0, 4);                         // NUM_AUX
    n = dvbt2_put(cw, n, 0, 8);                         // AUX_CONFIG_RFU
    n = dvbt2_put(cw, n, 0, 3);                         // RF_IDX
    n = dvbt2_put(cw, n, c->frequency, 32);
    n = dvbt2_put(cw, n, (uint32_t)c->plp_id, 8);
    n = dvbt2_put(cw, n, 1, 3);                         // PLP_TYPE: data type 1
    n = dvbt2_put(cw, n, 3, 5);                         // PLP_PAYLOAD_TYPE: TS
    n = dvbt2_put(cw, n, 0, 1);                         // FF_FLAG
    n = dvbt2_put(cw, n, 0, 3);                         // FIRST_RF_IDX
    n = dvbt2_put(cw, n, 0, 8);                         // FIRST_FRAME_IDX
    n = dvbt2_put(cw, n, (uint32_t)c->plp_group_id, 8);
    n = dvbt2_put(cw, n, (uint32_t)c->plp_cod, 3);
    n = dvbt2_put(cw, n, (uint32_t)c->plp_mod, 3);
    n = dvbt2_put(cw, n, c->plp_rotation ? 1u : 0u, 1);
    n = dvbt2_put(cw, n, 0, 2);                         // PLP_FEC_TYPE: 16k
    n = dvbt2_put(cw, n, (uint32_t)c->fec_blocks, 10);  // PLP_NUM_BLOCKS_MAX
    n = dvbt2_put(cw, n, 1, 8);                         // FRAME_INTERVAL
    n = dvbt2_put(cw, n, (uint32_t)c->ti_blocks, 8);    // TIME_IL_LENGTH
    n = dvbt2_put(cw, n, 0, 1);                         // TIME_IL_TYPE
    n = dvbt2_put(cw, n, 0, 1);                         // IN_BAND_A_FLAG
    n = dvbt2_put(cw, n, 0, 1);                         // IN_BAND_B_FLAG
    n = dvbt2_put(cw, n, 0, 11);                        // reserved
    n = dvbt2_put(cw, n, c->t2_version == 0 ? 0u : (c->hem ? 2u : 1u), 2); // PLP_MODE
    n = dvbt2_put(cw, n, 0, 1);                         // STATIC_FLAG
    n = dvbt2_put(cw, n, 0, 1);                         // STATIC_PADDING_FLAG
    n = dvbt2_put(cw, n, 0, 2);                         // FEF_LENGTH_MSB
    n = dvbt2_put(cw, n, 0, 30);                        // reserved
    // dynamic part
    n = dvbt2_put(cw, n, (uint32_t)(frame_idx % c->num_t2_frames), 8); // FRAME_IDX
    n = dvbt2_put(cw, n, 0, 22);                        // SUB_SLICE_INTERVAL
    n = dvbt2_put(cw, n, 0, 22);                        // TYPE_2_START
    n = dvbt2_put(cw, n, 0, 8);                         // L1_CHANGE_COUNTER
    n = dvbt2_put(cw, n, 0, 3);                         // START_RF_IDX
    n = dvbt2_put(cw, n, 0, 8);                         // reserved
    n = dvbt2_put(cw, n, (uint32_t)c->plp_id, 8);
    n = dvbt2_put(cw, n, 0, 22);                        // PLP_START
    n = dvbt2_put(cw, n, (uint32_t)c->fec_blocks, 10);  // PLP_NUM_BLOCKS
    n = dvbt2_put(cw, n, 0, 8);                         // reserved
    n = dvbt2_put(cw, n, 0, 8);                         // reserved
    n = dvbt2_crc32(cw, n);                             // 350 bits
    if (c->t2_version >= 2 && c->l1_scrambled) {
        int sr = 0x4A80;
        for (int i = 0; i < n; i++) cw[i] ^= (uint8_t)dvbt2_prbs15(&sr);
    }
    // With 350 bits the zero padding of the 7032-bit BCH message is every group but the first,
    // and the last 10 bits of the first: the signalling stays in bits 0..349.
    dvbt2_bch_encode(f, cw, 7032);
    dvbt2_ldpc_encode(cw, 7200, dvbt2_ldpc_1_2s, 20, 9, 25);
    dvbt2_puncture(cw + 7200, order, f->n_punc, 25);
    for (int i = 0; i < n; i++) b[o++] = cw[i];
    for (int i = 0; i < 168; i++) b[o++] = cw[7032 + i];
    for (int i = 0; i < 9000; i++)
        if (cw[7200 + i] != 2) b[o++] = cw[7200 + i];
    // o == n_post
    if (c->l1_mod >= 2) {
        // column-wise write, row-wise read, then the demultiplexer of two cells at a time
        static const uint8_t mux16[8] = {7, 1, 3, 5, 2, 4, 6, 0};
        static const uint8_t mux64[12] = {11, 8, 5, 2, 10, 7, 4, 1, 9, 6, 3, 0};
        const uint8_t* mux = c->l1_mod == 2 ? mux16 : mux64;
        int cols = 2 * bits, rows = f->n_post / cols;
        for (int k = 0; k < rows; k++)
            for (int w = 0; w < cols; w++) d[k * cols + w] = b[rows * w + k];
        for (int k = 0; k < rows; k++) {
            unsigned v = 0;
            for (int e = 0; e < cols; e++) v = (v << 1) | d[k * cols + mux[e]];
            *out++ = dvbt2_l1_point(c->l1_mod, v >> bits);
            *out++ = dvbt2_l1_point(c->l1_mod, v & ((1u << bits) - 1));
        }
    } else {
        for (int i = 0; i < f->n_post; i += bits) {
            unsigned v = 0;
            for (int e = 0; e < bits; e++) v = (v << 1) | b[i + e];
            *out++ = dvbt2_l1_point(c->l1_mod, v);
        }
    }
}

// ---------------------------------------------------------------------------
// P1 symbol (EN 302 755 clause 9.8): 384 DBPSK carriers of a 1K symbol, parts C, A, B
// ---------------------------------------------------------------------------
static inline void dvbt2_p1_build(dvbt2_frame_t* f, int s1, int s2) {
    static double cs[1024][2];
    uint8_t m[384];
    double x[384];
    int n = 0, sr = 0x4e46;
    const double pi2 = 6.283185307179586476925286766559;
    for (int i = 0; i < 1024; i++) {
        cs[i][0] = cos(pi2 * i / 1024.0);
        cs[i][1] = sin(pi2 * i / 1024.0);
    }
    for (int i = 0; i < 8; i++)
        for (int j = 7; j >= 0; j--) m[n++] = (dvbt2_p1_s1[s1 * 8 + i] >> j) & 1;
    for (int i = 0; i < 32; i++)
        for (int j = 7; j >= 0; j--) m[n++] = (dvbt2_p1_s2[s2 * 32 + i] >> j) & 1;
    for (int i = 0; i < 8; i++)
        for (int j = 7; j >= 0; j--) m[n++] = (dvbt2_p1_s1[s1 * 8 + i] >> j) & 1;
    double v = 1.0; // DBPSK from a reference of +1, then the scrambling sequence
    for (int i = 0; i < 384; i++) {
        if (m[i]) v = -v;
        x[i] = dvbt2_prbs15(&sr) ? -v : v;
    }
    for (int t = 0; t < 1024; t++) {
        double ar = 0, ai = 0, br = 0, bi = 0;
        for (int i = 0; i < 384; i++) {
            int bin = dvbt2_p1_carriers[i] + 86 - 512; // carrier 0..852 of the 1K symbol, centre 426
            int ia = (bin * t) & 1023, ib = ((bin + 1) * t) & 1023;
            ar += x[i] * cs[ia][0];
            ai += x[i] * cs[ia][1];
            br += x[i] * cs[ib][0]; // the same symbol shifted up by one carrier, for parts C and B
            bi += x[i] * cs[ib][1];
        }
        double sc = 1.0 / sqrt(384.0);
        f->p1[542 + t].re = (float)(ar * sc);
        f->p1[542 + t].im = (float)(ai * sc);
        if (t < 542) {
            f->p1[t].re = (float)(br * sc);
            f->p1[t].im = (float)(bi * sc);
        } else {
            f->p1[1024 + t].re = (float)(br * sc);
            f->p1[1024 + t].im = (float)(bi * sc);
        }
    }
}

// ---------------------------------------------------------------------------
// Set-up. Returns 0, or a negative number: -1 mode not supported, -2 the FEC blocks do not
// fit in the frame, -3 internal check failed (carrier maps do not match the cell counts).
// ---------------------------------------------------------------------------
static inline int dvbt2_frame_init(dvbt2_frame_t* f, const dvbt2_cfg_t* cfg) {
    //                               PP1   PP2   PP3   PP4   PP5   PP6   PP7
    static const int16_t c_data[7] = {1522, 1532, 1596, 1602, 1632, 0, 1646};
    static const int16_t n_fc[7] = {1136, 1420, 1420, 1562, 1562, 0, 1632};
    static const int16_t c_fc[7] = {804, 1309, 980, 1415, 1088, 0, 1396};
    static const uint8_t dxs[7] = {3, 6, 6, 12, 12, 24, 24}, dys[7] = {4, 2, 4, 2, 4, 2, 4};
    static const float sp[7] = {4.0f / 3.0f, 4.0f / 3.0f, 7.0f / 4.0f, 7.0f / 4.0f, 7.0f / 3.0f, 7.0f / 3.0f, 7.0f / 3.0f};
    static const uint16_t* const cps[7] = {dvbt2_cp_pp1, dvbt2_cp_pp2, dvbt2_cp_pp3, dvbt2_cp_pp4, dvbt2_cp_pp5, 0, dvbt2_cp_pp7};
    static const uint8_t ncp[7] = {45, 42, 42, 43, 42, 0, 45};
    static const uint8_t perm[2][10] = {{4, 3, 9, 6, 2, 8, 1, 5, 7, 0}, {6, 9, 4, 8, 5, 1, 0, 7, 2, 3}};
    int p, eta, n_punc_temp, n_post_temp, room, lfsr = 0, q[2][3] = {{0, 0, 0}, {0, 0, 0}};

    memset(f, 0, sizeof *f);
    f->cfg = *cfg;
    if (cfg->pp < 1 || cfg->pp > 7 || cfg->pp == 6 || cfg->gi < 0 || cfg->gi > 3) return -1;
    if (cfg->plp_mod < 0 || cfg->plp_mod > 3 || cfg->plp_cod < 0 || cfg->plp_cod > 7) return -1;
    // EN 302 755 annex I: 1/3 and 2/5 exist in T2-Lite only, 4/5 and 5/6 not in T2-Lite, which came with version 1.3.1
    if (cfg->lite ? (cfg->plp_cod == 4 || cfg->plp_cod == 5 || cfg->t2_version < 2) : cfg->plp_cod > 5) return -1;
    if (cfg->l1_mod < 0 || cfg->l1_mod > 3 || cfg->t2_version < 0 || cfg->t2_version > 2) return -1;
    if (cfg->num_t2_frames < 2 || cfg->num_t2_frames > 255) return -1;
    if (cfg->data_symbols < 1 || DVBT2_N_P2 + cfg->data_symbols > DVBT2_PN_CHIPS) return -1;
    if (cfg->fec_blocks < 1 || cfg->fec_blocks > 1023 || cfg->ti_blocks < 0 || cfg->ti_blocks > 255) return -1;
    p = cfg->pp - 1;
    f->c_data = c_data[p];
    f->n_fc = n_fc[p];
    f->c_fc = c_fc[p];
    // these pairs end on an ordinary data symbol (EN 302 755 table 51)
    if ((cfg->gi == 0 && cfg->pp == 4) || (cfg->gi == 1 && cfg->pp == 2)) f->n_fc = f->c_fc = 0;
    f->dx = dxs[p];
    f->dy = dys[p];
    f->sp_amp = sp[p];
    f->cp_amp = 4.0f / 3.0f; // 1K and 2K; 4K has 4 sqrt(2) / 3, 8K and above 8 / 3
    f->p2_amp = (float)(sqrt(31.0) / 5.0);
    f->symbols = DVBT2_N_P2 + cfg->data_symbols;

    // sizes (EN 302 755 clause 7.3.1.2 for the L1-post)
    eta = cfg->l1_mod == 0 ? 1 : 2 * cfg->l1_mod;
    n_punc_temp = (6 * (7032 - 350)) / 5;
    n_post_temp = 350 + 168 + 9000 - n_punc_temp;
    f->n_post = (n_post_temp + eta * DVBT2_N_P2 - 1) / (eta * DVBT2_N_P2) * eta * DVBT2_N_P2;
    f->n_punc = n_punc_temp - (f->n_post - n_post_temp);
    f->l1post_cells = f->n_post / eta;
    f->cells_per_block = 16200 / (2 * (cfg->plp_mod + 1));
    f->plp_cells = cfg->fec_blocks * f->cells_per_block;
    if (f->n_fc)
        f->frame_cells = DVBT2_N_P2 * DVBT2_C_P2 + (cfg->data_symbols - 1) * f->c_data + f->n_fc;
    else
        f->frame_cells = DVBT2_N_P2 * DVBT2_C_P2 + cfg->data_symbols * f->c_data;
    room = f->frame_cells - DVBT2_L1PRE_CELLS - f->l1post_cells - (f->n_fc - f->c_fc);
    if (f->plp_cells > room) return -2;
    f->dummy_cells = room - f->plp_cells;

    // reference sequences of the pilots: PRBS x^11 + x^2 + 1 per carrier, PN per symbol
    {
        int sr = 0x7ff;
        for (int i = 0; i < DVBT2_K_TOTAL; i++) {
            int b = (sr ^ (sr >> 2)) & 1;
            f->prbs[i] = (uint8_t)(sr & 1);
            sr >>= 1;
            if (b) sr |= 0x400;
        }
        for (int i = 0; i < DVBT2_PN_CHIPS; i++) f->pn[i] = (dvbt2_pn_table[i >> 3] >> (7 - (i & 7))) & 1;
    }

    // carrier maps: P2, data symbols by (symbol mod dy), frame closing symbol
    for (int i = 0; i < DVBT2_K_TOTAL; i++) f->map_p2[i] = (i % 3 == 0) ? DVBT2_CAR_P2 : DVBT2_CAR_DATA;
    for (int i = 0; i < 18; i++) f->map_p2[dvbt2_p2_reserved_2k[i]] = DVBT2_CAR_EMPTY;
    for (int s = 0; s < f->dy; s++) {
        uint8_t* m = f->map_data[s];
        for (int i = 0; i < ncp[p]; i++) m[cps[p][i] % 1632] = DVBT2_CAR_CONTINUAL;
        for (int i = 0; i < DVBT2_K_TOTAL; i++)
            if (i % (f->dx * f->dy) == f->dx * s) m[i] = DVBT2_CAR_SCATTERED;
        m[0] = m[DVBT2_K_TOTAL - 1] = DVBT2_CAR_SCATTERED; // edge pilots
    }
    for (int i = 0; i < DVBT2_K_TOTAL; i += f->dx) f->map_fc[i] = DVBT2_CAR_SCATTERED;
    if (cfg->pp == 7) f->map_fc[DVBT2_K_TOTAL - 2] = DVBT2_CAR_SCATTERED;
    f->map_fc[0] = f->map_fc[DVBT2_K_TOTAL - 1] = DVBT2_CAR_SCATTERED;
    {
        int n = 0;
        for (int i = 0; i < DVBT2_K_TOTAL; i++) n += f->map_p2[i] == DVBT2_CAR_DATA;
        if (n != DVBT2_C_P2) return -3;
        for (int s = 0; s < f->dy; s++) {
            n = 0;
            for (int i = 0; i < DVBT2_K_TOTAL; i++) n += f->map_data[s][i] == DVBT2_CAR_DATA;
            if (n != f->c_data) return -3;
        }
        n = 0;
        for (int i = 0; i < DVBT2_K_TOTAL; i++) n += f->map_fc[i] == DVBT2_CAR_DATA;
        if (f->n_fc && n != f->n_fc) return -3;
    }

    // frequency interleaver (EN 302 755 clause 8.5): 10-bit sequence, one bit permutation for the
    // even symbols of the frame and one for the odd, kept where it addresses an existing cell
    for (int i = 0; i < 2048; i++) {
        if (i < 2)
            lfsr = 0;
        else if (i == 2)
            lfsr = 1;
        else
            lfsr = (lfsr >> 1) | (((lfsr ^ (lfsr >> 3)) & 1) << 9);
        for (int par = 0; par < 2; par++) {
            int h = (i & 1) * 1024;
            for (int n = 0; n < 10; n++) h |= ((lfsr >> n) & 1) << perm[par][n];
            if (h < DVBT2_C_P2) f->h_p2[par][q[par][0]++] = (uint16_t)h;
            if (h < f->c_data) f->h_data[par][q[par][1]++] = (uint16_t)h;
            if (h < f->n_fc) f->h_fc[par][q[par][2]++] = (uint16_t)h;
        }
    }
    for (int par = 0; par < 2; par++)
        if (q[par][0] != DVBT2_C_P2 || q[par][1] != f->c_data || q[par][2] != f->n_fc) return -3;

    dvbt2_bch_init(f);
    dvbt2_l1pre_encode(f);
    dvbt2_p1_build(f, cfg->lite ? DVBT2_S1_LITE : 0, 0); // S2 = 2K, not mixed
    return 0;
}

// ---------------------------------------------------------------------------
// One T2 frame of cells (frame_cells of them) from the plp_cells PLP cells of that frame.
// Cell stream: L1-pre, L1-post, PLP, dummy cells, then the unmodulated cells of the frame closing
// symbol. The L1 cells go row by row over the 8 P2 symbols (cell i to symbol i mod 8), each P2
// symbol starting with its L1-pre cells, then its L1-post cells; everything else is in order.
// ---------------------------------------------------------------------------
static inline void dvbt2_frame_map(dvbt2_frame_t* f, int frame_idx, const dvbt2_cf* plp, dvbt2_cf* out) {
    dvbt2_cf post[DVBT2_L1POST_MAX];
    const dvbt2_cf zero = {0.0f, 0.0f};
    int pre_sym = DVBT2_L1PRE_CELLS / DVBT2_N_P2, post_sym = f->l1post_cells / DVBT2_N_P2;
    int rest = DVBT2_C_P2 - pre_sym - post_sym; // cells left in each P2 symbol
    int pos = 0, sym = 0, left = rest, sr = 0x4A80;
    dvbt2_cf* o = out + pre_sym + post_sym;

    dvbt2_l1post_encode(f, frame_idx, post);
    for (int n = 0; n < DVBT2_N_P2; n++) {
        dvbt2_cf* s = out + n * DVBT2_C_P2;
        for (int j = 0; j < pre_sym; j++) s[j] = f->l1pre[n + j * DVBT2_N_P2];
        for (int j = 0; j < post_sym; j++) s[pre_sym + j] = post[n + j * DVBT2_N_P2];
    }
    // the other cells: the rest of each P2 symbol, then the data symbols
    for (int i = 0; i < f->frame_cells - DVBT2_L1PRE_CELLS - f->l1post_cells; i++) {
        dvbt2_cf v;
        if (pos < f->plp_cells) {
            v = plp[pos];
        } else if (pos < f->plp_cells + f->dummy_cells) {
            v.re = dvbt2_prbs15(&sr) ? -1.0f : 1.0f;
            v.im = 0.0f;
        } else {
            v = zero;
        }
        pos++;
        *o++ = v;
        if (sym < DVBT2_N_P2 && --left == 0) {
            sym++;
            left = rest;
            if (sym < DVBT2_N_P2) o += pre_sym + post_sym;
        }
    }
}

// Frequency interleaver over one frame of cells. `in` and `out` must not overlap.
static inline void dvbt2_freq_interleave(const dvbt2_frame_t* f, const dvbt2_cf* in, dvbt2_cf* out) {
    for (int l = 0; l < f->symbols; l++) {
        const uint16_t* h;
        int n;
        if (l < DVBT2_N_P2) {
            h = f->h_p2[l & 1];
            n = DVBT2_C_P2;
        } else if (f->n_fc && l == f->symbols - 1) {
            h = f->h_fc[l & 1];
            n = f->n_fc;
        } else {
            h = f->h_data[l & 1];
            n = f->c_data;
        }
        for (int i = 0; i < n; i++) out[i] = in[h[i]];
        in += n;
        out += n;
    }
}

// Carriers 0..1704 of OFDM symbol `sym` (0 = first P2) from the interleaved cells of that
// symbol: data cells in place, pilots at their boosted amplitude, reserved carriers zero.
// Carrier k is at frequency (k - 852) / T_U. Returns the number of cells used.
static inline int dvbt2_symbol_carriers(const dvbt2_frame_t* f, int sym, const dvbt2_cf* cells, dvbt2_cf* car) {
    const uint8_t* map;
    int used = 0, pn = f->pn[sym];
    if (sym < DVBT2_N_P2)
        map = f->map_p2;
    else if (f->n_fc && sym == f->symbols - 1)
        map = f->map_fc;
    else
        map = f->map_data[sym % f->dy];
    for (int k = 0; k < DVBT2_K_TOTAL; k++) {
        float a;
        switch (map[k]) {
        case DVBT2_CAR_DATA:
            car[k] = cells[used++];
            continue;
        case DVBT2_CAR_P2:
            a = f->p2_amp;
            break;
        case DVBT2_CAR_SCATTERED:
            a = f->sp_amp;
            break;
        case DVBT2_CAR_CONTINUAL:
            a = f->cp_amp;
            break;
        default:
            a = 0.0f;
            break;
        }
        car[k].re = (f->prbs[k] ^ pn) ? -a : a;
        car[k].im = 0.0f;
    }
    return used;
}

// ---------------------------------------------------------------------------
// Receive direction: the inverses of the three functions above
// ---------------------------------------------------------------------------

// Data cells of OFDM symbol `sym` out of its 1705 (equalized) carriers. Returns their number.
static inline int dvbt2_symbol_cells(const dvbt2_frame_t* f, int sym, const dvbt2_cf* car, dvbt2_cf* cells) {
    const uint8_t* map;
    int n = 0;
    if (sym < DVBT2_N_P2)
        map = f->map_p2;
    else if (f->n_fc && sym == f->symbols - 1)
        map = f->map_fc;
    else
        map = f->map_data[sym % f->dy];
    for (int k = 0; k < DVBT2_K_TOTAL; k++)
        if (map[k] == DVBT2_CAR_DATA) cells[n++] = car[k];
    return n;
}

// Number of cells of symbol `sym` (the P2 symbols do not depend on the configuration)
static inline int dvbt2_symbol_size(const dvbt2_frame_t* f, int sym) {
    if (sym < DVBT2_N_P2) return DVBT2_C_P2;
    return (f->n_fc && sym == f->symbols - 1) ? f->n_fc : f->c_data;
}

// Frequency de-interleaver of one symbol. `in` and `out` must not overlap.
static inline void dvbt2_freq_deinterleave_sym(const dvbt2_frame_t* f, int sym, const dvbt2_cf* in, dvbt2_cf* out) {
    const uint16_t* h;
    int n = dvbt2_symbol_size(f, sym);
    if (sym < DVBT2_N_P2)
        h = f->h_p2[sym & 1];
    else if (f->n_fc && sym == f->symbols - 1)
        h = f->h_fc[sym & 1];
    else
        h = f->h_data[sym & 1];
    for (int i = 0; i < n; i++) out[h[i]] = in[i];
}

static inline void dvbt2_freq_deinterleave(const dvbt2_frame_t* f, const dvbt2_cf* in, dvbt2_cf* out) {
    for (int l = 0; l < f->symbols; l++) {
        int n = dvbt2_symbol_size(f, l);
        dvbt2_freq_deinterleave_sym(f, l, in, out);
        in += n;
        out += n;
    }
}

// L1 cells out of the 8 de-interleaved P2 symbols (8 * 1118 cells): 1840 L1-pre cells, then
// `l1post_cells` L1-post cells (pass 0 when the L1-pre is not decoded yet).
static inline void dvbt2_l1_demap(const dvbt2_cf* p2, int l1post_cells, dvbt2_cf* pre, dvbt2_cf* post) {
    int pre_sym = DVBT2_L1PRE_CELLS / DVBT2_N_P2, post_sym = l1post_cells / DVBT2_N_P2;
    for (int n = 0; n < DVBT2_N_P2; n++) {
        const dvbt2_cf* s = p2 + n * DVBT2_C_P2;
        for (int j = 0; j < pre_sym; j++) pre[n + j * DVBT2_N_P2] = s[j];
        for (int j = 0; j < post_sym; j++) post[n + j * DVBT2_N_P2] = s[pre_sym + j];
    }
}

// The PLP cells (plp_cells of them) out of one de-interleaved frame of cells
static inline void dvbt2_frame_demap(const dvbt2_frame_t* f, const dvbt2_cf* frame, dvbt2_cf* plp) {
    int l1_sym = (DVBT2_L1PRE_CELLS + f->l1post_cells) / DVBT2_N_P2;
    int rest = DVBT2_C_P2 - l1_sym, got = 0;
    for (int n = 0; n < DVBT2_N_P2 && got < f->plp_cells; n++) {
        int take = f->plp_cells - got < rest ? f->plp_cells - got : rest;
        memcpy(plp + got, frame + n * DVBT2_C_P2 + l1_sym, sizeof(dvbt2_cf) * (size_t)take);
        got += take;
    }
    if (got < f->plp_cells)
        memcpy(plp + got, frame + DVBT2_N_P2 * DVBT2_C_P2, sizeof(dvbt2_cf) * (size_t)(f->plp_cells - got));
}

#ifdef __cplusplus
}
#endif

#endif // DVBT2_FRAME_H
