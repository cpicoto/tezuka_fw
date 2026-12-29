/*
 * MPEG-2 video (ISO/IEC 13818-2, main profile) out of progressive 4:2:0 pictures, key pictures only: no search for motion
 * and no reconstruction. For the FM ATV receiver on the two slow cores of the Zynq, where the coder of ffmpeg takes a whole
 * core for 720x480. NEON and plain C give the same bits. test/tb_m2v.c compares with what ffmpeg decodes.
 */
#ifndef DVBT_M2V_H
#define DVBT_M2V_H
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_NEON) && !defined(FMRX_PLAIN)
#include <arm_neon.h>
#define M2V_NEON 1
#endif

/* Table B-14: levels 1.. for each run, code and length without the sign */
static const uint8_t m2v_nlev[32] = { 40, 18, 5, 4, 3, 3, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
static const uint8_t m2v_b14[111][2] = {
    {3,2},{4,4},{5,5},{6,7},{38,8},{33,8},{10,10},{29,12},{24,12},{19,12},{16,12},{26,13},{25,13},{24,13},{23,13},{31,14},{30,14},{29,14},
    {28,14},{27,14},{26,14},{25,14},{24,14},{23,14},{22,14},{21,14},{20,14},{19,14},{18,14},{17,14},{16,14},{24,15},{23,15},{22,15},{21,15},
    {20,15},{19,15},{18,15},{17,15},{16,15},
    {3,3},{6,6},{37,8},{12,10},{27,12},{22,13},{21,13},{31,15},{30,15},{29,15},{28,15},{27,15},{26,15},{25,15},{19,16},{18,16},{17,16},{16,16},
    {5,4},{4,7},{11,10},{20,12},{20,13}, {7,5},{36,8},{28,12},{19,13}, {6,5},{15,10},{18,12}, {7,6},{9,10},{18,13}, {5,6},{30,12},{20,16},
    {4,6},{21,12}, {7,7},{17,12}, {5,7},{17,13}, {39,8},{16,13}, {35,8},{26,16}, {34,8},{25,16}, {32,8},{24,16}, {14,10},{23,16},
    {13,10},{22,16}, {8,10},{21,16},
    {31,12},{26,12},{25,12},{23,12},{22,12},{31,13},{30,13},{29,13},{28,13},{27,13},{31,16},{30,16},{29,16},{28,16},{27,16} };
/* sizes 0 to 11 of the DC difference */
static const uint16_t m2v_dcy[12][2] = { {4,3},{0,2},{1,2},{5,3},{6,3},{14,4},{30,5},{62,6},{126,7},{254,8},{510,9},{511,9} };
static const uint16_t m2v_dcc[12][2] = { {0,2},{1,2},{2,2},{6,3},{14,4},{30,5},{62,6},{126,7},{254,8},{510,9},{1022,10},{1023,10} };
static const uint8_t m2v_w[64] = { 8,16,19,22,26,27,29,34, 16,16,22,24,27,29,34,37, 19,22,26,27,29,34,34,38, 22,22,26,27,29,34,37,40,
    22,26,27,29,32,35,40,48, 26,27,29,32,35,40,48,58, 26,27,29,34,38,46,56,69, 27,29,35,38,46,56,69,83 };

typedef struct {
    int      w, h, pal, kbps, q_now;
    double   q;                             /* quantiser_scale / 2 */
    uint32_t vlc[32][41];                   /* code and sign bit 0 << 8, length with the sign; 0: escape */
    uint8_t  zz[64], nat[64];               /* zigzag place of a coefficient of the transposed block, and back */
    uint16_t rec[64];
    uint8_t *p; uint32_t acc; int left;     /* bits */
    unsigned n;
} M2v;

static inline void m2v_put(M2v *e, int n, uint32_t v) {                    /* n < 32 */
    if (n < e->left) { e->acc = (e->acc << n) | v; e->left -= n; return; }
    uint32_t a = e->left == 32 ? 0 : e->acc << e->left;
    a |= v >> (n - e->left);
    e->p[0] = (uint8_t)(a >> 24); e->p[1] = (uint8_t)(a >> 16); e->p[2] = (uint8_t)(a >> 8); e->p[3] = (uint8_t)a;
    e->p += 4; e->left += 32 - n; e->acc = v;
}
static void m2v_align(M2v *e) {
    int n = 32 - e->left;                   /* bits waiting */
    if (n & 7) { m2v_put(e, 8 - (n & 7), 0); n = 32 - e->left; }
    for (; n > 0; n -= 8) *e->p++ = (uint8_t)(e->acc >> (n - 8));
    e->acc = 0; e->left = 32;
}
static void m2v_start(M2v *e, uint32_t code) { m2v_align(e); m2v_put(e, 24, 1); m2v_put(e, 8, code); }

static M2v *m2v_new(int w, int h, int pal, int kbps) {
    M2v *e = (M2v *)calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->w = w; e->h = h; e->pal = pal; e->kbps = kbps; e->q = 6; e->left = 32;
    for (int r = 0, k = 0; r < 32; r++) for (int l = 1; l <= m2v_nlev[r]; l++, k++) e->vlc[r][l] = (uint32_t)m2v_b14[k][0] << 9 | (uint32_t)(m2v_b14[k][1] + 1);
    for (int k = 0, x = 0, y = 0; k < 64; k++) {
        e->zz[x * 8 + y] = (uint8_t)k; e->nat[k] = (uint8_t)(x * 8 + y);
        if ((x + y) & 1) { if (y == 7) x++; else if (x == 0) y++; else { x--; y++; } }
        else { if (x == 7) y++; else if (y == 0) x++; else { x++; y--; } }
    }
    return e;
}
/* quantiser_scale of the codes 1 to 31, q_scale_type 1: noise needs more than the 62 of the other table */
static inline int m2v_scale(int code) { return code <= 8 ? code : code <= 16 ? 2 * code - 8 : code <= 24 ? 4 * code - 40 : 8 * code - 136; }
static void m2v_quant(M2v *e, int code) {
    const int scale = m2v_scale(code);
    e->q_now = code;
    for (int u = 0; u < 8; u++) for (int v = 0; v < 8; v++) {              /* the transform leaves its factors to this */
        const double s = (u ? sqrt(2) * cos(u * M_PI / 16) : 1) * (v ? sqrt(2) * cos(v * M_PI / 16) : 1);
        e->rec[u * 8 + v] = (uint16_t)lrint(65536.0 * 16 / (8 * s * m2v_w[v * 8 + u] * scale));
    }
}

/* DCT of Arai, Agui and Nakajima. Leaves the levels transposed in l[], returns the DC and in *m which levels are not 0 */
#ifdef M2V_NEON
static inline void m2v_dct8(int16x8_t *d) {
    const int16x8_t a0 = vaddq_s16(d[0], d[7]), a7 = vsubq_s16(d[0], d[7]), a1 = vaddq_s16(d[1], d[6]), a6 = vsubq_s16(d[1], d[6]);
    const int16x8_t a2 = vaddq_s16(d[2], d[5]), a5 = vsubq_s16(d[2], d[5]), a3 = vaddq_s16(d[3], d[4]), a4 = vsubq_s16(d[3], d[4]);
    const int16x8_t b0 = vaddq_s16(a0, a3), b3 = vsubq_s16(a0, a3), b1 = vaddq_s16(a1, a2), b2 = vsubq_s16(a1, a2);
    const int16x8_t z1 = vqdmulhq_n_s16(vaddq_s16(b2, b3), 23170);
    d[0] = vaddq_s16(b0, b1); d[4] = vsubq_s16(b0, b1); d[2] = vaddq_s16(b3, z1); d[6] = vsubq_s16(b3, z1);
    const int16x8_t c0 = vaddq_s16(a4, a5), c1 = vaddq_s16(a5, a6), c2 = vaddq_s16(a6, a7);
    const int16x8_t z5 = vqdmulhq_n_s16(vsubq_s16(c0, c2), 12540), z2 = vaddq_s16(vqdmulhq_n_s16(c0, 17734), z5);
    const int16x8_t z4 = vaddq_s16(vaddq_s16(c2, vqdmulhq_n_s16(c2, 10045)), z5), z3 = vqdmulhq_n_s16(c1, 23170);
    const int16x8_t y1 = vaddq_s16(a7, z3), y3 = vsubq_s16(a7, z3);
    d[5] = vaddq_s16(y3, z2); d[3] = vsubq_s16(y3, z2); d[1] = vaddq_s16(y1, z4); d[7] = vsubq_s16(y1, z4);
}
static inline void m2v_turn(int16x8_t *d) {
    const int16x8x2_t a = vtrnq_s16(d[0], d[1]), b = vtrnq_s16(d[2], d[3]), c = vtrnq_s16(d[4], d[5]), e = vtrnq_s16(d[6], d[7]);
#define T32(x, y) vtrnq_s32(vreinterpretq_s32_s16(x), vreinterpretq_s32_s16(y))
    const int32x4x2_t f = T32(a.val[0], b.val[0]), g = T32(a.val[1], b.val[1]), h = T32(c.val[0], e.val[0]), i = T32(c.val[1], e.val[1]);
#undef T32
#define LO(x, y) vreinterpretq_s16_s32(vcombine_s32(vget_low_s32(x), vget_low_s32(y)))
#define HI(x, y) vreinterpretq_s16_s32(vcombine_s32(vget_high_s32(x), vget_high_s32(y)))
    d[0] = LO(f.val[0], h.val[0]); d[1] = LO(g.val[0], i.val[0]); d[2] = LO(f.val[1], h.val[1]); d[3] = LO(g.val[1], i.val[1]);
    d[4] = HI(f.val[0], h.val[0]); d[5] = HI(g.val[0], i.val[0]); d[6] = HI(f.val[1], h.val[1]); d[7] = HI(g.val[1], i.val[1]);
#undef LO
#undef HI
}
static inline int m2v_block(const M2v *e, const uint8_t *s, int st, int16_t *l, uint32_t *m) {
    int16x8_t d[8]; uint8x8_t k[8];
    const uint8x8_t mid = vdup_n_u8(128);
    static const uint8_t bits[8] = { 1, 2, 4, 8, 16, 32, 64, 128 };
    const uint8x8_t bv = vld1_u8(bits); const uint32x4_t bias = vdupq_n_u32(24576);
    for (int i = 0; i < 8; i++) d[i] = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(s + i * st), mid));
    m2v_dct8(d); m2v_turn(d); m2v_dct8(d);
    const int dc = vgetq_lane_s16(d[0], 0);
    for (int i = 0; i < 8; i++) {
        const uint16x8_t a = vreinterpretq_u16_s16(vabsq_s16(d[i])), r = vld1q_u16(e->rec + 8 * i);
        const uint16x8_t v = vcombine_u16(vaddhn_u32(vmull_u16(vget_low_u16(a), vget_low_u16(r)), bias), vaddhn_u32(vmull_u16(vget_high_u16(a), vget_high_u16(r)), bias));
        const int16x8_t sg = vshrq_n_s16(d[i], 15);
        vst1q_s16(l + 8 * i, vsubq_s16(veorq_s16(vreinterpretq_s16_u16(v), sg), sg));
        k[i] = vand_u8(vmovn_u16(vtstq_u16(v, v)), bv);
    }
    const uint8x8_t p = vpadd_u8(vpadd_u8(vpadd_u8(k[0], k[1]), vpadd_u8(k[2], k[3])), vpadd_u8(vpadd_u8(k[4], k[5]), vpadd_u8(k[6], k[7])));
    vst1_u32(m, vreinterpret_u32_u8(p));
    return dc;
}
#else
static inline int16_t m2v_mul(int16_t a, int16_t b) { return (int16_t)((2 * (int32_t)a * b) >> 16); }
static inline void m2v_dct8(int16_t *d, int s) {
#define D(i) d[(i) * s]
    const int16_t a0 = (int16_t)(D(0) + D(7)), a7 = (int16_t)(D(0) - D(7)), a1 = (int16_t)(D(1) + D(6)), a6 = (int16_t)(D(1) - D(6));
    const int16_t a2 = (int16_t)(D(2) + D(5)), a5 = (int16_t)(D(2) - D(5)), a3 = (int16_t)(D(3) + D(4)), a4 = (int16_t)(D(3) - D(4));
    const int16_t b0 = (int16_t)(a0 + a3), b3 = (int16_t)(a0 - a3), b1 = (int16_t)(a1 + a2), b2 = (int16_t)(a1 - a2);
    const int16_t z1 = m2v_mul((int16_t)(b2 + b3), 23170);
    D(0) = (int16_t)(b0 + b1); D(4) = (int16_t)(b0 - b1); D(2) = (int16_t)(b3 + z1); D(6) = (int16_t)(b3 - z1);
    const int16_t c0 = (int16_t)(a4 + a5), c1 = (int16_t)(a5 + a6), c2 = (int16_t)(a6 + a7);
    const int16_t z5 = m2v_mul((int16_t)(c0 - c2), 12540), z2 = (int16_t)(m2v_mul(c0, 17734) + z5);
    const int16_t z4 = (int16_t)(c2 + m2v_mul(c2, 10045) + z5), z3 = m2v_mul(c1, 23170);
    const int16_t y1 = (int16_t)(a7 + z3), y3 = (int16_t)(a7 - z3);
    D(5) = (int16_t)(y3 + z2); D(3) = (int16_t)(y3 - z2); D(1) = (int16_t)(y1 + z4); D(7) = (int16_t)(y1 - z4);
#undef D
}
static inline int m2v_block(const M2v *e, const uint8_t *s, int st, int16_t *l, uint32_t *m) {
    int16_t d[64];
    for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) d[x * 8 + y] = (int16_t)(s[y * st + x] - 128);
    for (int i = 0; i < 8; i++) m2v_dct8(d + 8 * i, 1);
    for (int i = 0; i < 8; i++) m2v_dct8(d + i, 8);
    m[0] = m[1] = 0;
    for (int i = 0; i < 64; i++) {
        const int a = abs(d[i]), v = (int)(((uint32_t)a * e->rec[i] + 24576) >> 16);
        l[i] = (int16_t)(d[i] < 0 ? -v : v); if (v) m[i >> 5] |= 1u << (i & 31);
    }
    return d[0];
}
#endif

static inline void m2v_code(M2v *e, const uint8_t *s, int st, int *pred, const uint16_t (*dct)[2]) {
    int16_t l[64]; uint32_t m[2], z[2] = { 0, 0 };
    const int raw = m2v_block(e, s, st, l, m);
    int dc = ((raw + 32) >> 6) + 128; dc = dc < 0 ? 0 : dc > 255 ? 255 : dc;
    const int df = dc - *pred; *pred = dc;
    const unsigned a = (unsigned)(df < 0 ? -df : df); const int n = a ? 32 - __builtin_clz(a) : 0;
    m2v_put(e, dct[n][1] + n, (uint32_t)dct[n][0] << n | (n ? (uint32_t)(df < 0 ? df + (1 << n) - 1 : df) : 0));
    m[0] &= ~1u;
    for (int i = 0; i < 2; i++) for (uint32_t b = m[i]; b; b &= b - 1) { const int k = e->zz[32 * i + __builtin_ctz(b)]; z[k >> 5] |= 1u << (k & 31); }
    int last = 0;
    for (int i = 0; i < 2; i++) for (uint32_t b = z[i]; b; b &= b - 1) {
        const int k = 32 * i + __builtin_ctz(b), run = k - last - 1, v = l[e->nat[k]], w = v < 0 ? -v : v;
        const uint32_t c = run < 32 && w <= 40 ? e->vlc[run][w] : 0;
        last = k;
        if (c) m2v_put(e, (int)(c & 255), c >> 8 | (uint32_t)(v < 0));
        else m2v_put(e, 24, 1u << 18 | (uint32_t)run << 12 | ((uint32_t)v & 4095));
    }
    m2v_put(e, 2, 2);
}

#define M2V_MAX (720 * 576 * 3)             /* room for one picture */
/* yuv: planes of the size given to m2v_new. Returns the bytes of the picture */
static size_t m2v_encode(M2v *e, const uint8_t *yuv, uint8_t *out) {
    const int w = e->w, h = e->h;
    int q = 1;                                                             /* the code next to it */
    while (q < 31 && m2v_scale(q) + m2v_scale(q + 1) < 4 * e->q) q++;
    if (q != e->q_now) m2v_quant(e, q);
    e->p = out; e->left = 32; e->acc = 0;
    const uint32_t br = (uint32_t)e->kbps * 5 / 2;                         /* 400 bit/s */
    m2v_start(e, 0xB3); m2v_put(e, 24, (uint32_t)w << 12 | (uint32_t)h); m2v_put(e, 8, e->pal ? 0x23 : 0x24);
    m2v_put(e, 18, br); m2v_put(e, 1, 1); m2v_put(e, 10, 112); m2v_put(e, 3, 0);
    m2v_start(e, 0xB5); m2v_put(e, 12, 0x148); m2v_put(e, 3, 5); m2v_put(e, 16, 0); m2v_put(e, 1, 1); m2v_put(e, 8, 0); m2v_put(e, 8, 0x80);
    m2v_start(e, 0xB8); m2v_put(e, 25, 1u << 12); m2v_put(e, 2, 2);
    m2v_start(e, 0); m2v_put(e, 13, 1); m2v_put(e, 16, 0xFFFF); m2v_put(e, 1, 0);
    /* frame picture, frame DCT, progressive, DC of 8 bit */
    m2v_start(e, 0xB5); m2v_put(e, 20, 0x8FFFF); m2v_put(e, 4, 3); m2v_put(e, 8, 0x51); m2v_put(e, 2, 2);
    const uint8_t *cb = yuv + w * h, *cr = cb + w * h / 4;
    for (int y = 0; y < h / 16; y++) {
        int py = 128, pb = 128, pr = 128;
        m2v_start(e, (uint32_t)(y + 1)); m2v_put(e, 6, (uint32_t)q << 1);
        const uint8_t *s = yuv + y * 16 * w, *b = cb + y * 4 * w, *r = cr + y * 4 * w;
        for (int x = 0; x < w; x += 16, s += 16, b += 8, r += 8) {
            __builtin_prefetch(s + 32); __builtin_prefetch(s + 8 * w + 32);
            m2v_put(e, 2, 3);
            m2v_code(e, s, w, &py, m2v_dcy); m2v_code(e, s + 8, w, &py, m2v_dcy);
            m2v_code(e, s + 8 * w, w, &py, m2v_dcy); m2v_code(e, s + 8 * w + 8, w, &py, m2v_dcy);
            m2v_code(e, b, w / 2, &pb, m2v_dcc); m2v_code(e, r, w / 2, &pr, m2v_dcc);
        }
    }
    m2v_align(e);
    const size_t n = (size_t)(e->p - out);
    /* the next picture is most often like this one */
    double g = (double)n * 8 * (e->pal ? 25 : 30000.0 / 1001) / (e->kbps * 1000.0);
    g = pow(g < 0.3 ? 0.3 : g > 4 ? 4 : g, 0.7);
    e->q *= g; if (e->q < 2) e->q = 2; if (e->q > 56) e->q = 56;
    e->n++;
    return n;
}
#endif
