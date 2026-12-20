// ============================================================================
// ETSI EN 300 744 2K QPSK / 16-QAM / 64-QAM DVB-T TX FEC & Interleaver (C/C++)
// ============================================================================
// Transforms 188-byte MPEG-TS packets into packed 32-bit OFDM symbol words
// ready for rtl/dvbt_tx_core.v (FPGA v4 QPSK / FPGA v5 QPSK+16QAM+64QAM):
//   - QPSK   (mod_code=0):  96 words/sym (1 hdr +  95 data, 16x 2b/word, last=8)
//   - 16-QAM (mod_code=1): 190 words/sym (1 hdr + 189 data,  8x 4b/word, exact)
//   - 64-QAM (mod_code=2): 304 words/sym (1 hdr + 303 data,  5x 6b/word, last=2)
//   1. Energy dispersal PRBS (1 + X^14 + X^15, init 0x00A9, 0xB8 superframe)
//   2. Shortened Reed-Solomon RS(204,188) over GF(256) poly 0x11D (NEON/LUT)
//   3. Forney convolutional byte interleaver (I=12, M=17)
//   4. K=7 convolutional encoder (G1=0171, G2=0133) + Rate 1/2..7/8 puncturer
//      (4-bit L1 LUT + branchless puncturing)
//   5. Fused bit demux + 6-branch bit interleaver + 2K symbol interleaver +
//      32-bit symbol packer via precomputed permutation (zero % 126 divides)
//   6. 0xD7BF / 0xD7B7 superframe sync header
// ============================================================================

#ifndef DVBT_TX_FEC_H
#define DVBT_TX_FEC_H

#include <stdint.h>
#include <string.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define DVBT_TX_USE_NEON 1
#else
#define DVBT_TX_USE_NEON 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define DVBT_TX_N_DATA        1512
#define DVBT_TX_SYM_WORDS     96    // QPSK words/symbol (backward-compat macro)
#define DVBT_TX_SYM_WORDS_16Q 190   // 16-QAM words/symbol (1 hdr + 189x8)
#define DVBT_TX_SYM_WORDS_64Q 304   // 64-QAM words/symbol (1 hdr + 303x5, last=2)
#define DVBT_TX_MAX_SYM_WORDS 304   // Maximum words/symbol across all modulations
#define DVBT_TX_MAGIC_NORM    0xD7B7U
#define DVBT_TX_MAGIC_SYNC    0xD7BFU

// ETSI EN 300 744 FEC code indices (matching TPS bits s30..s32 & FPGA CTRL[7:5])
#define DVBT_FEC_12         0
#define DVBT_FEC_23         1
#define DVBT_FEC_34         2
#define DVBT_FEC_56         3
#define DVBT_FEC_78         4

// ETSI EN 300 744 constellation indices (matching TPS bits s25..s26 & FPGA CTRL[11:10])
#define DVBT_MOD_QPSK       0
#define DVBT_MOD_16QAM      1
#define DVBT_MOD_64QAM      2

static inline int dvbt_tx_fec_bits_per_carrier(int mod_code) {
    if (mod_code == DVBT_MOD_16QAM) return 4;
    if (mod_code == DVBT_MOD_64QAM) return 6;
    return 2;
}

static inline int dvbt_tx_fec_sym_words(int mod_code) {
    if (mod_code == DVBT_MOD_16QAM) return DVBT_TX_SYM_WORDS_16Q;
    if (mod_code == DVBT_MOD_64QAM) return DVBT_TX_SYM_WORDS_64Q;
    return DVBT_TX_SYM_WORDS;
}

typedef struct {
    // Tables
    uint8_t  prbs[8 * 188];
    uint8_t  gf_exp[512];
    uint8_t  gf_log[256];
    uint8_t  rs_gen[16];     // RS(204,188) generator coeffs g0..g15 (g16=1 implicit)
    // Precomputed RS feedback table: rs_tbl[fb][k] = gf_mul(fb, rs_gen[k]) (4 KB, L1-resident)
    uint8_t  rs_tbl[256][16] __attribute__((aligned(16)));
    // Precomputed K=7 4-bit convolutional LUT:
    //   index = (prev_state6 << 4) | nibble4 (MSB-first 4 input bits)
    //   bits [3:0] = 4 X outputs (bit 3 = first bit, bit 0 = 4th bit)
    //   bits [7:4] = 4 Y outputs (bit 7 = first bit, bit 4 = 4th bit)
    //   bits [13:8] = next 6-bit state
    uint16_t conv_nib[64][16];
    uint16_t h_perm[DVBT_TX_N_DATA];
    // Precomputed fused (demux + bit-interleaver + symbol-interleaver) source index
    // in bit_ring[0 .. 1512*v - 1] for [sym_parity 0=even/1=odd][q * v + e]
    uint16_t sym_bit_src[2][DVBT_TX_N_DATA * 6];

    // Runtime state
    int      fec_code;      // 0=1/2, 1=2/3, 2=3/4, 3=5/6, 4=7/8
    int      mod_code;      // 0=QPSK, 1=16-QAM, 2=64-QAM
    int      sf_pkt_idx;    // 0 .. 7 (MPEG-TS superframe)
    uint8_t  forney_buf[12][12 * 17];
    int      forney_ptr[12];
    int      forney_branch;
    uint8_t  conv_state;    // 6-bit shift register (bit 5 = newest previous bit)
    int      punc_idx;      // 0 .. period-1 for ETSI puncturer

    // Coded bit accumulator (up to 1512 * 6 = 9072 coded bits -> 1 OFDM symbol)
    uint8_t  bit_ring[DVBT_TX_N_DATA * 6 + 64];
    int      bit_fill;
    int      sym_idx;       // 0 .. 67 within OFDM frame
    int      frame_num;     // 0 .. 3 within superframe
} DvbtTxFec;

static inline uint8_t tx_gf_mul(const DvbtTxFec* ctx, uint8_t a, uint8_t b) {
    return (a && b) ? ctx->gf_exp[ctx->gf_log[a] + ctx->gf_log[b]] : 0;
}

static inline uint8_t tx_parity7(uint8_t v) {
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return v & 1;
}

static inline void tx_rs_encode_188(const DvbtTxFec* ctx, uint8_t cw[204]) {
#if DVBT_TX_USE_NEON
    uint8x16_t rem = vdupq_n_u8(0);
    const uint8x16_t zero = vdupq_n_u8(0);
    for (int i = 0; i < 188; ++i) {
        uint8_t fb = (uint8_t)(cw[i] ^ vgetq_lane_u8(rem, 15));
        uint8x16_t shifted = vextq_u8(zero, rem, 15); // [0, rem[0..14]]
        uint8x16_t prod    = vld1q_u8(ctx->rs_tbl[fb]);
        rem = veorq_u8(shifted, prod);
    }
    uint8_t out_rem[16] __attribute__((aligned(16)));
    vst1q_u8(out_rem, rem);
    for (int k = 0; k < 16; ++k) {
        cw[188 + k] = out_rem[15 - k];
    }
#else
    uint8_t rem[16] = {0};
    for (int i = 0; i < 188; ++i) {
        uint8_t fb = (uint8_t)(cw[i] ^ rem[15]);
        const uint8_t* t = ctx->rs_tbl[fb];
        for (int k = 15; k >= 1; --k) {
            rem[k] = (uint8_t)(rem[k - 1] ^ t[k]);
        }
        rem[0] = t[0];
    }
    for (int k = 0; k < 16; ++k) {
        cw[188 + k] = rem[15 - k];
    }
#endif
}

static void dvbt_tx_fec_init_ex(DvbtTxFec* ctx, int fec_code, int mod_code) {
    memset(ctx, 0, sizeof(*ctx));
    if (fec_code < DVBT_FEC_12 || fec_code > DVBT_FEC_78) fec_code = DVBT_FEC_23;
    if (mod_code < DVBT_MOD_QPSK || mod_code > DVBT_MOD_64QAM) mod_code = DVBT_MOD_QPSK;
    ctx->fec_code = fec_code;
    ctx->mod_code = mod_code;

    // 1. PRBS energy dispersal table (1 + X^14 + X^15, init 0x00A9)
    uint8_t reg[15] = {1,0,0,1,0,1,0,1,0,0,0,0,0,0,0};
    for (int pkt = 0; pkt < 8; ++pkt) {
        for (int b = 0; b < 188; ++b) {
            uint8_t mask = 0;
            if (!(pkt == 0 && b == 0)) {
                for (int bit = 0; bit < 8; ++bit) {
                    uint8_t fb = reg[13] ^ reg[14];
                    for (int k = 14; k > 0; --k) reg[k] = reg[k - 1];
                    reg[0] = fb;
                    mask = (uint8_t)((mask << 1) | fb);
                }
                if (b == 0) mask = 0;
            }
            ctx->prbs[pkt * 188 + b] = mask;
        }
    }

    // 2. GF(256) tables (poly 0x11D), RS(204,188) generator poly, and 256x16 LUT
    int x = 1;
    for (int i = 0; i < 255; ++i) {
        ctx->gf_exp[i] = (uint8_t)x;
        ctx->gf_log[x] = (uint8_t)i;
        x <<= 1;
        if (x & 0x100) x ^= 0x11D;
    }
    for (int i = 255; i < 512; ++i) ctx->gf_exp[i] = ctx->gf_exp[i - 255];
    ctx->gf_log[0] = 0;

    uint8_t g[17] = {0};
    g[0] = 1;
    for (int j = 0; j < 16; ++j) {
        uint8_t root = ctx->gf_exp[j];
        for (int k = j + 1; k >= 1; --k) {
            g[k] = (uint8_t)(g[k - 1] ^ tx_gf_mul(ctx, g[k], root));
        }
        g[0] = tx_gf_mul(ctx, g[0], root);
    }
    for (int k = 0; k < 16; ++k) ctx->rs_gen[k] = g[k];

    for (int fb = 0; fb < 256; ++fb) {
        for (int k = 0; k < 16; ++k) {
            ctx->rs_tbl[fb][k] = tx_gf_mul(ctx, (uint8_t)fb, ctx->rs_gen[k]);
        }
    }

    // 2b. Precompute K=7 4-bit convolutional encoder LUT (G1=0171=0x79, G2=0133=0x5B)
    for (int st = 0; st < 64; ++st) {
        for (int nib = 0; nib < 16; ++nib) {
            uint8_t sr = (uint8_t)st;
            uint8_t xs = 0, ys = 0;
            for (int b = 3; b >= 0; --b) {
                uint8_t bit = (uint8_t)((nib >> b) & 1);
                uint8_t reg7 = (uint8_t)(sr | (bit << 6));
                xs = (uint8_t)((xs << 1) | tx_parity7((uint8_t)(reg7 & 0x79)));
                ys = (uint8_t)((ys << 1) | tx_parity7((uint8_t)(reg7 & 0x5B)));
                sr = (uint8_t)(reg7 >> 1);
            }
            ctx->conv_nib[st][nib] = (uint16_t)((uint16_t)sr << 8 | ((uint16_t)ys << 4) | xs);
        }
    }

    // 3. ETSI EN 300 744 Section 4.3.4.2 2K symbol interleaver H(q) + inverse H_inv(q)
    static const int perm2k[10] = {4, 3, 9, 6, 2, 8, 1, 5, 7, 0};
    uint16_t h_inv[DVBT_TX_N_DATA];
    int rp = 0;
    int q = 0;
    for (int i = 0; i < 2048; ++i) {
        if (i == 0 || i == 1) rp = 0;
        else if (i == 2) rp = 1;
        else {
            int msb = ((rp >> 0) ^ (rp >> 3)) & 1;
            rp = (rp >> 1) | (msb << 9);
        }
        int r_val = 0;
        for (int b = 0; b < 10; ++b) {
            if ((rp >> b) & 1) r_val |= (1 << perm2k[b]);
        }
        int h = ((i & 1) << 10) | r_val;
        if (h < DVBT_TX_N_DATA) {
            ctx->h_perm[q] = (uint16_t)h;
            h_inv[h] = (uint16_t)q;
            q++;
        }
    }

    // 4. Precompute fused (bit demux + 6-branch bit interleaver + 2K symbol interleaver)
    //    For carrier p (0..1511) and constellation bit e (0..v-1):
    //      Even symbol: y_sym[p] = a_sym[h_inv[p]]
    //      Odd  symbol: y_sym[p] = a_sym[h_perm[p]]
    //      a_sym[blk*126 + w] bit e = b[e][blk*126 + (w + bit_shift[e]) % 126]
    //      b[e][src_q] = bit_ring[v * src_q + inv_demux[e]]
    static const int inv_demux[3][6] = {
        { 0, 1, 0, 0, 0, 0 }, // QPSK   (v=2): b0<-x0, b1<-x1
        { 0, 2, 1, 3, 0, 0 }, // 16-QAM (v=4): b0<-x0, b1<-x2, b2<-x1, b3<-x3
        { 0, 3, 1, 4, 2, 5 }, // 64-QAM (v=6): b0<-x0, b1<-x3, b2<-x1, b3<-x4, b4<-x2, b5<-x5
    };
    static const int bit_shift[6] = { 0, 63, 105, 42, 21, 84 };
    int v = dvbt_tx_fec_bits_per_carrier(mod_code);
    for (int par = 0; par < 2; ++par) {
        for (int p = 0; p < DVBT_TX_N_DATA; ++p) {
            int a_idx = (par == 0) ? (int)h_inv[p] : (int)ctx->h_perm[p];
            int blk   = a_idx / 126;
            int w     = a_idx - blk * 126;
            int base  = blk * 126;
            for (int e = 0; e < v; ++e) {
                int w2 = w + bit_shift[e];
                if (w2 >= 126) w2 -= 126;
                int src_q = base + w2;
                ctx->sym_bit_src[par][p * v + e] = (uint16_t)(src_q * v + inv_demux[mod_code][e]);
            }
        }
    }

    // Pre-warm Forney interleaver with 12 PRBS-scrambled null TS packets (PID 0x1FFF)
    // so symbol 0 starts with whitened random data (normal ~11 dB PAPR, zero startup spike!)
    uint8_t null_pkt[188];
    memset(null_pkt, 0xFF, sizeof(null_pkt));
    null_pkt[0] = 0x47; null_pkt[1] = 0x1F; null_pkt[2] = 0xFF; null_pkt[3] = 0x10;
    uint8_t dummy_cw[204];
    for (int p = 0; p < 12; ++p) {
        dummy_cw[0] = (p == 0 || p == 8) ? 0xB8 : 0x47;
        const uint8_t* pm = &ctx->prbs[(p & 7) * 188];
        for (int i = 1; i < 188; ++i) dummy_cw[i] = (uint8_t)(null_pkt[i] ^ pm[i]);
        tx_rs_encode_188(ctx, dummy_cw);
        for (int i = 0; i < 204; ++i) {
            int j = ctx->forney_branch;
            int len = j * 17;
            if (len > 0) {
                int ptr = ctx->forney_ptr[j];
                ctx->forney_buf[j][ptr] = dummy_cw[i];
                if (++ptr >= len) ptr = 0;
                ctx->forney_ptr[j] = ptr;
            }
            if (++ctx->forney_branch >= 12) ctx->forney_branch = 0;
        }
    }
    ctx->sf_pkt_idx = 0;
}

static inline void dvbt_tx_fec_init(DvbtTxFec* ctx, int fec_code) {
    dvbt_tx_fec_init_ex(ctx, fec_code, DVBT_MOD_QPSK);
}

static void tx_pack_symbol(DvbtTxFec* ctx, uint32_t* out_words) {
    // Word 0: Header (0xD7BF sync on sym_idx==0, else 0xD7B7)
    uint32_t magic = (ctx->sym_idx == 0) ? DVBT_TX_MAGIC_SYNC : DVBT_TX_MAGIC_NORM;
    out_words[0] = (magic << 16) | ((uint32_t)(ctx->sym_idx & 0x7F) << 2) | (uint32_t)(ctx->frame_num & 3);

    const uint8_t*  br  = ctx->bit_ring;
    const uint16_t* src = ctx->sym_bit_src[ctx->sym_idx & 1];
    int mc = ctx->mod_code;

    // Direct single-pass fused demux + bit-interleave + symbol-interleave + word packing!
    if (mc == DVBT_MOD_QPSK) {
        // 94 full words of 16x 2b (32 bits/word) + 1 final word of 8x 2b (16 bits)
        for (int w = 0; w < 94; ++w) {
            const uint16_t* s = src + w * 32;
            uint32_t word = 0;
            for (int b = 0; b < 32; b += 4) {
                word |= ((uint32_t)br[s[b + 0]] << (b + 0)) |
                        ((uint32_t)br[s[b + 1]] << (b + 1)) |
                        ((uint32_t)br[s[b + 2]] << (b + 2)) |
                        ((uint32_t)br[s[b + 3]] << (b + 3));
            }
            out_words[1 + w] = word;
        }
        {
            const uint16_t* s = src + 94 * 32;
            uint32_t word = 0;
            for (int b = 0; b < 16; ++b) {
                word |= ((uint32_t)br[s[b]] << b);
            }
            out_words[95] = word;
        }
    } else if (mc == DVBT_MOD_16QAM) {
        // 189 full words of 8x 4b (32 bits/word exact)
        for (int w = 0; w < 189; ++w) {
            const uint16_t* s = src + w * 32;
            uint32_t word = 0;
            for (int b = 0; b < 32; b += 4) {
                word |= ((uint32_t)br[s[b + 0]] << (b + 0)) |
                        ((uint32_t)br[s[b + 1]] << (b + 1)) |
                        ((uint32_t)br[s[b + 2]] << (b + 2)) |
                        ((uint32_t)br[s[b + 3]] << (b + 3));
            }
            out_words[1 + w] = word;
        }
    } else {
        // 64-QAM: 302 full words of 5x 6b (30 bits/word) + 1 final word of 2x 6b (12 bits)
        for (int w = 0; w < 302; ++w) {
            const uint16_t* s = src + w * 30;
            uint32_t word = 0;
            for (int b = 0; b < 30; b += 6) {
                word |= ((uint32_t)br[s[b + 0]] << (b + 0)) |
                        ((uint32_t)br[s[b + 1]] << (b + 1)) |
                        ((uint32_t)br[s[b + 2]] << (b + 2)) |
                        ((uint32_t)br[s[b + 3]] << (b + 3)) |
                        ((uint32_t)br[s[b + 4]] << (b + 4)) |
                        ((uint32_t)br[s[b + 5]] << (b + 5));
            }
            out_words[1 + w] = word;
        }
        {
            const uint16_t* s = src + 302 * 30;
            uint32_t word = 0;
            for (int b = 0; b < 12; ++b) {
                word |= ((uint32_t)br[s[b]] << b);
            }
            out_words[303] = word;
        }
    }

    // Advance symbol & frame index (0..67, frames 0..3)
    if (++ctx->sym_idx >= 68) {
        ctx->sym_idx = 0;
        ctx->frame_num = (ctx->frame_num + 1) & 3;
    }
}

// Feed one 188-byte MPEG-TS packet; appends 0, 1, or 2 complete symbols into out_syms
// (stride = dvbt_tx_fec_sym_words(ctx->mod_code); caller must provide at least
// 2 * DVBT_TX_MAX_SYM_WORDS = 608 uint32_t words).
// Returns number of complete symbols emitted.
static int dvbt_tx_fec_feed_ts(DvbtTxFec* ctx, const uint8_t pkt188[188], uint32_t* out_syms) {
    uint8_t cw[204];
    int sf = ctx->sf_pkt_idx;
    cw[0] = (sf == 0) ? 0xB8 : 0x47;
    const uint8_t* pmask = &ctx->prbs[sf * 188];
    for (int i = 1; i < 188; ++i) {
        cw[i] = (uint8_t)(pkt188[i] ^ pmask[i]);
    }
    ctx->sf_pkt_idx = (sf + 1) & 7;

    // 1. Systematic RS(204,188) encoder (NEON/LUT accelerated)
    tx_rs_encode_188(ctx, cw);

    // 2. Forney convolutional byte interleaver (I=12, M=17) -> ibuf[204]
    uint8_t ibuf[204];
    int fb = ctx->forney_branch;
    for (int i = 0; i < 204; ++i) {
        int len = fb * 17;
        if (len == 0) {
            ibuf[i] = cw[i];
        } else {
            int p = ctx->forney_ptr[fb];
            ibuf[i] = ctx->forney_buf[fb][p];
            ctx->forney_buf[fb][p] = cw[i];
            if (++p >= len) p = 0;
            ctx->forney_ptr[fb] = p;
        }
        if (++fb >= 12) fb = 0;
    }
    ctx->forney_branch = fb;

    // 3. K=7 4-bit LUT convolutional encoder + branchless ETSI Table 3 puncturer
    static const int punc_period[5] = { 1, 2, 3, 5, 7 };
    static const uint8_t punc_x[5][7] = {
        {1, 0, 0, 0, 0, 0, 0}, // 1/2: X1
        {1, 0, 0, 0, 0, 0, 0}, // 2/3: X1
        {1, 0, 1, 0, 0, 0, 0}, // 3/4: X1, X3
        {1, 0, 1, 0, 1, 0, 0}, // 5/6: X1, X3, X5
        {1, 0, 0, 0, 1, 0, 1}, // 7/8: X1, X5, X7
    };
    static const uint8_t punc_y[5][7] = {
        {1, 0, 0, 0, 0, 0, 0}, // 1/2: Y1
        {1, 1, 0, 0, 0, 0, 0}, // 2/3: Y1, Y2
        {1, 1, 0, 0, 0, 0, 0}, // 3/4: Y1, Y2
        {1, 1, 0, 1, 0, 0, 0}, // 5/6: Y1, Y2, Y4
        {1, 1, 1, 1, 0, 1, 0}, // 7/8: Y1, Y2, Y3, Y4, Y6
    };
    const int fc        = ctx->fec_code;
    const int pp        = punc_period[fc];
    const uint8_t* px   = punc_x[fc];
    const uint8_t* py   = punc_y[fc];
    const int sym_bits  = DVBT_TX_N_DATA * dvbt_tx_fec_bits_per_carrier(ctx->mod_code);
    const int sym_words = dvbt_tx_fec_sym_words(ctx->mod_code);
    uint8_t* br         = ctx->bit_ring;
    uint8_t st          = ctx->conv_state;
    int pidx            = ctx->punc_idx;
    int fill            = ctx->bit_fill;
    int emitted         = 0;

    for (int i = 0; i < 204; ++i) {
        uint8_t byte = ibuf[i];
        // Process high nibble then low nibble via 2 KB L1 LUT (zero tx_parity7!)
        uint16_t e0 = ctx->conv_nib[st][byte >> 4];
        st = (uint8_t)(e0 >> 8);
        uint16_t e1 = ctx->conv_nib[st][byte & 0x0F];
        st = (uint8_t)(e1 >> 8);

        uint8_t xb = (uint8_t)(((e0 & 0x0F) << 4) | (e1 & 0x0F));
        uint8_t yb = (uint8_t)((e0 & 0xF0) | ((e1 >> 4) & 0x0F));

        if (fc == DVBT_FEC_12) {
            // Fast path for Rate 1/2 (16 output bits per input byte)
            br[fill +  0] = (uint8_t)((xb >> 7) & 1); br[fill +  1] = (uint8_t)((yb >> 7) & 1);
            br[fill +  2] = (uint8_t)((xb >> 6) & 1); br[fill +  3] = (uint8_t)((yb >> 6) & 1);
            br[fill +  4] = (uint8_t)((xb >> 5) & 1); br[fill +  5] = (uint8_t)((yb >> 5) & 1);
            br[fill +  6] = (uint8_t)((xb >> 4) & 1); br[fill +  7] = (uint8_t)((yb >> 4) & 1);
            br[fill +  8] = (uint8_t)((xb >> 3) & 1); br[fill +  9] = (uint8_t)((yb >> 3) & 1);
            br[fill + 10] = (uint8_t)((xb >> 2) & 1); br[fill + 11] = (uint8_t)((yb >> 2) & 1);
            br[fill + 12] = (uint8_t)((xb >> 1) & 1); br[fill + 13] = (uint8_t)((yb >> 1) & 1);
            br[fill + 14] = (uint8_t)( xb       & 1); br[fill + 15] = (uint8_t)( yb       & 1);
            fill += 16;
        } else if (fc == DVBT_FEC_23) {
            // Fast path for Rate 2/3 (pidx is always 0 at byte boundary since 8 % 2 == 0,
            // handle arbitrary pidx=0/1 cleanly: 12 output bits per input byte)
            for (int b = 7; b >= 0; --b) {
                br[fill] = (uint8_t)((xb >> b) & 1); fill += (pidx ^ 1);
                br[fill] = (uint8_t)((yb >> b) & 1); fill += 1;
                pidx ^= 1;
            }
        } else {
            // Branchless puncturing for 3/4, 5/6, 7/8
            for (int b = 7; b >= 0; --b) {
                br[fill] = (uint8_t)((xb >> b) & 1); fill += px[pidx];
                br[fill] = (uint8_t)((yb >> b) & 1); fill += py[pidx];
                if (++pidx == pp) pidx = 0;
            }
        }

        if (fill >= sym_bits) {
            ctx->bit_fill = fill;
            tx_pack_symbol(ctx, out_syms + emitted * sym_words);
            emitted++;
            int rem_bits = fill - sym_bits;
            if (rem_bits > 0) {
                memmove(br, br + sym_bits, (size_t)rem_bits);
            }
            fill = rem_bits;
        }
    }

    ctx->conv_state = st;
    ctx->punc_idx   = pidx;
    ctx->bit_fill   = fill;
    return emitted;
}

#ifdef __cplusplus
}
#endif

#endif // DVBT_TX_FEC_H
