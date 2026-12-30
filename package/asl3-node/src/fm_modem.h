// FM voice modem for asl_fm.c: samples of the radio chip <-> 8 kHz sound. No hardware in here, so that
// tools/asl3/tb_fm_modem.c can test it on a PC.
//
// One block is 20 ms: 61440 complex samples at 3.072 MS/s, 160 samples of sound.
//
// Receive: the radio is tuned 192 kHz below the channel, so that its own carrier leak at 0 Hz stays outside.
//   3.072 MS/s -(shift, /8)-> 384 kHz -(/8)-> 48 kHz -> channel filter -> FM detector
//     -> noise above the voice: squelch
//     -> /6 -> 8 kHz -> /8 -> 1 kHz: CTCSS
//                    -> 290 to 3200 Hz -> de-emphasis -> 60 ms delay (cuts the noise at the end) -> sound
// Transmit, on the channel itself (what leaks is then inside the FM signal):
//   sound -> 290 to 3200 Hz -> pre-emphasis -> x6 -> 48 kHz -> limiter -> low pass -> + CTCSS -> FM
//     -> x8 -> x8 -> 3.072 MS/s
//
// Full scale of the sound is 6.25 kHz of deviation at 1 kHz (wide) or 3.125 kHz (narrow): the usual 3 kHz (1.5 kHz)
// test tone is at -6.4 dB. Speech never deviates more than FM_LIMIT of the rated 5 (2.5) kHz.
#ifndef FM_MODEM_H
#define FM_MODEM_H
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#include <math.h>
#include <stdint.h>
#include <string.h>

#define FM_FS        3072000
#define FM_OFFSET    192000            // the receiver is tuned this much below the channel
#define FM_BLOCK     61440             // complex samples in 20 ms
#define FM_VOICE     160               // sound samples in 20 ms
#define FM_AUDIO_FS  6250.0f           // Hz at full scale, wide
#define FM_LIMIT     0.86f             // speech, of the rated deviation
#define FM_TONE_DEV  0.12f             // CTCSS, of the rated deviation (600 or 300 Hz)
#define FM_DELAY     3                 // blocks the sound waits for the squelch

#define FM_PI        3.14159265358979f
#define FM_PIECE     960               // samples taken at a time: they stay in the first-level cache
#define N384         (FM_BLOCK / 8)
#define N48          (N384 / 8)        // 960
#define T1           48                // taps
#define T2           72
#define T3           64
#define T4           72                // 48 kHz -> 8 kHz
#define T5           64                // 8 kHz -> 1 kHz
#define TV           256               // voice band
#define TU           216               // 8 kHz -> 48 kHz
#define TS           128               // behind the limiter
#define TONE_N       250               // ms the CTCSS detector looks back

// ---- filters

static inline double fm_bessel(double x) {
    double s = 1, t = 1;
    for (int k = 1; k < 40; k++) { t *= (x / (2 * k)) * (x / (2 * k)); s += t; }
    return s;
}

// Kaiser window, more than 60 dB; f1 to f2 (f1 = 0: low pass), gain 1
static void fm_fir(float* h, int n, double fs, double f1, double f2, double beta) {
    double sum = 0, c = (n - 1) / 2.0, mid = f1 > 0 ? M_PI * (f1 + f2) / fs : 0;
    for (int i = 0; i < n; i++) {
        double t = i - c, w = fm_bessel(beta * sqrt(1 - (t / c) * (t / c))) / fm_bessel(beta);
        double a = t == 0 ? 2 * f2 / fs : sin(2 * M_PI * f2 * t / fs) / (M_PI * t);
        double b = t == 0 ? 2 * f1 / fs : sin(2 * M_PI * f1 * t / fs) / (M_PI * t);
        double v = (a - (f1 > 0 ? b : 0)) * w;
        h[i] = (float)v;
        sum += v * cos(mid * t);
    }
    for (int i = 0; i < n; i++) h[i] /= (float)sum;
}

static inline float fm_dot(const float* a, const float* b, int n) {
    float s = 0;
    for (int i = 0; i < n; i++) s += a[i] * b[i];
    return s;
}

// Copies a piece out of the DMA block. That memory is not cached: read sample by sample it takes longer than real
// time on the Cortex-A9, in bursts of 64 bytes it does not matter.
static inline void fm_fetch(int16_t* to, const int16_t* from) {
#ifdef __ARM_NEON
    int n = FM_PIECE * 4 / 64;
    __asm__ volatile("1: vldmia %1!, {d0-d7}\n\tvstmia %0!, {d0-d7}\n\tsubs %2, %2, #1\n\tbne 1b"
                     : "+r"(to), "+r"(from), "+r"(n) : : "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "cc", "memory");
#else
    memcpy(to, from, FM_PIECE * 4);
#endif
}

// The complex filter of the first stage: (x + jy) with the taps (hr + j hi)
static inline void fm_dot2(const float* hr, const float* hi, const float* x, const float* y, float* re, float* im) {
#ifdef __ARM_NEON
    float32x4_t a = vdupq_n_f32(0), b = a, c = a, d = a;
    for (int i = 0; i < T1; i += 4) {
        float32x4_t r = vld1q_f32(hr + i), m = vld1q_f32(hi + i), u = vld1q_f32(x + i), v = vld1q_f32(y + i);
        a = vmlaq_f32(a, r, u);
        b = vmlaq_f32(b, m, v);
        c = vmlaq_f32(c, r, v);
        d = vmlaq_f32(d, m, u);
    }
    a = vsubq_f32(a, b);
    c = vaddq_f32(c, d);
    float32x2_t s = vpadd_f32(vadd_f32(vget_low_f32(a), vget_high_f32(a)), vadd_f32(vget_low_f32(c), vget_high_f32(c)));
    *re = vget_lane_f32(s, 0);
    *im = vget_lane_f32(s, 1);
#else
    *re = fm_dot(hr, x, T1) - fm_dot(hi, y, T1);
    *im = fm_dot(hr, y, T1) + fm_dot(hi, x, T1);
#endif
}

// buf holds taps - 1 old samples and then n new ones; the filters are symmetric
static void fm_decimate(const float* h, int taps, int by, float* buf, int n, float* out) {
    for (int i = 0; i < n / by; i++) out[i] = fm_dot(h, buf + i * by + by - 1, taps);
    memmove(buf, buf + n, (size_t)(taps - 1) * sizeof(float));
}

// The taps of an interpolator by L, sorted into L short filters and turned round
static void fm_poly(const float* h, int taps, int L, float* p) {
    int m = taps / L;
    for (int l = 0; l < L; l++)
        for (int k = 0; k < m; k++) p[l * m + m - 1 - k] = h[k * L + l] * (float)L;
}

static void fm_interpolate(const float* p, int taps, int L, float* buf, int n, float* out) {
    int m = taps / L;
    for (int i = 0; i < n; i++)
        for (int l = 0; l < L; l++) out[i * L + l] = fm_dot(p + l * m, buf + i, m);
    memmove(buf, buf + n, (size_t)(m - 1) * sizeof(float));
}

// De-emphasis: 6 dB per octave above 212 Hz (750 us), gain 1 at 1 kHz. Pre-emphasis is its exact inverse.
static void fm_emphasis(float* a, float* g) {
    *a = expf(-1.0f / (8000.0f * 750e-6f));
    float w = 2 * FM_PI * 1000 / 8000, re = 1 - *a * cosf(w), im = *a * sinf(w);
    *g = sqrtf(re * re + im * im);
}

// ---- receiver

typedef struct {
    // settings
    float rated, tone, open_db;
    float noise_ref;                   // noise power of an empty channel, dB
    // filters and what they remember
    float h1r[T1], h1i[T1], h2[T2], h3[T3], hn[T3], h4[T4], h5[T5], hv[TV];
    float b1i[T1 + FM_PIECE], b1q[T1 + FM_PIECE], b2i[T2 + N384], b2q[T2 + N384], b3i[T3 + N48], b3q[T3 + N48];
    float bn[T3 + N48], b4[T4 + N48], b5[T5 + FM_VOICE], bv[TV + FM_VOICE];
    float pi, pq, de_a, de_g, de_y;
    // CTCSS
    float tw[TONE_N], tc[TONE_N], ts[TONE_N];
    int tn, tone_on;
    // squelch
    float quiet_avg;
    int good, bad, sq, valid[FM_DELAY], pos;
    int16_t late[FM_DELAY][FM_VOICE];
    // for the status
    float level_db, quiet_db, offset_hz, off_avg;
} FmRx;

static void fm_rx_init(FmRx* r, int wide, float tone, float open_db) {
    memset(r, 0, sizeof(*r));
    r->rated = wide ? 5000 : 2500;
    r->tone = tone;
    r->open_db = open_db;
    r->noise_ref = wide ? 66.3f : 62.6f;       // measured, tb_fm_modem checks it
    fm_fir(r->h1r, T1, FM_FS, 0, 150000, 8);
    for (int i = 0; i < T1; i++) {             // the buffer runs forward in time, the last tap is the newest sample
        float h = r->h1r[i], p = 2 * FM_PI * FM_OFFSET / FM_FS * (float)(T1 - 1 - i);
        r->h1r[i] = h * cosf(p);
        r->h1i[i] = h * sinf(p);
    }
    fm_fir(r->h2, T2, 384000, 0, 24000, 7.5);
    fm_fir(r->h3, T3, 48000, 0, wide ? 8000 : 5500, 5.7);
    fm_fir(r->hn, T3, 48000, wide ? 5200 : 4300, wide ? 7600 : 5600, 5.7);
    fm_fir(r->h4, T4, 48000, 0, 3500, 5);
    fm_fir(r->h5, T5, 8000, 0, 380, 5);
    fm_fir(r->hv, TV, 8000, 290, 3200, 5);
    fm_emphasis(&r->de_a, &r->de_g);
    for (int i = 0; i < TONE_N; i++) {
        r->tc[i] = cosf(2 * FM_PI * tone * (float)i / 1000);
        r->ts[i] = sinf(2 * FM_PI * tone * (float)i / 1000);
    }
    r->pi = 1;
}

// The share of the tone in everything below 380 Hz, 0 to 1
static float fm_tone_share(const FmRx* r) {
    if (r->tn < 230) return 0;                 // a shorter look cannot tell it from the next tone of the list
    const float* x = r->tw + TONE_N - r->tn;
    float m = 0, e = 0, c = 0, s = 0;
    for (int i = 0; i < r->tn; i++) m += x[i];
    m /= (float)r->tn;
    for (int i = 0; i < r->tn; i++) { float v = x[i] - m; e += v * v; c += v * r->tc[i]; s += v * r->ts[i]; }
    if (e < 0.0002f * r->rated * r->rated * (float)r->tn) return 0;      // less than 2 % of the deviation
    return 2 * (c * c + s * s) / (e * (float)r->tn);
}

// Takes 20 ms of samples (12 bits in 16, I and Q in turn). Returns 1 when somebody is received; pcm is then his sound.
static int fm_rx_block(FmRx* r, const int16_t* iq, int16_t* pcm) {
    static float c[N48], d[N48], f[N48], n[N48], v[FM_VOICE], t[FM_VOICE / 8];
    for (int at = 0; at < FM_BLOCK; at += FM_PIECE) {
        static int16_t w[2 * FM_PIECE];
        fm_fetch(w, iq + 2 * at);
        for (int i = 0; i < FM_PIECE; i++) { r->b1i[T1 - 1 + i] = w[2 * i]; r->b1q[T1 - 1 + i] = w[2 * i + 1]; }
        for (int i = 0; i < FM_PIECE / 8; i++) {   // complex taps bring the channel to 0 Hz; the sign is the rest of the shift
            float re, im;
            fm_dot2(r->h1r, r->h1i, r->b1i + 8 * i + 7, r->b1q + 8 * i + 7, &re, &im);
            r->b2i[T2 - 1 + at / 8 + i] = i & 1 ? -re : re;
            r->b2q[T2 - 1 + at / 8 + i] = i & 1 ? -im : im;
        }
        memmove(r->b1i, r->b1i + FM_PIECE, (T1 - 1) * sizeof(float));
        memmove(r->b1q, r->b1q + FM_PIECE, (T1 - 1) * sizeof(float));
    }
    fm_decimate(r->h2, T2, 8, r->b2i, N384, r->b3i + T3 - 1);
    fm_decimate(r->h2, T2, 8, r->b2q, N384, r->b3q + T3 - 1);
    fm_decimate(r->h3, T3, 1, r->b3i, N48, c);
    fm_decimate(r->h3, T3, 1, r->b3q, N48, d);

    float pw = 0, mean = 0;
    for (int i = 0; i < N48; i++) {
        float x = c[i] * r->pi + d[i] * r->pq, y = d[i] * r->pi - c[i] * r->pq;
        pw += c[i] * c[i] + d[i] * d[i];
        f[i] = (x == 0 && y == 0) ? 0 : atan2f(y, x) * (48000 / (2 * FM_PI));
        mean += f[i];
        r->pi = c[i]; r->pq = d[i];
    }
    r->level_db = 10 * log10f(pw / N48 / (2048.0f * 2048.0f) + 1e-12f);
    r->off_avg += 0.05f * (mean / N48 - r->off_avg);

    // squelch: how much less noise than in an empty channel
    memcpy(r->bn + T3 - 1, f, sizeof(f));
    fm_decimate(r->hn, T3, 1, r->bn, N48, n);
    float e = fm_dot(n, n, N48) / N48, q = r->noise_ref - 10 * log10f(e + 1e-3f);
    r->quiet_db = q;
    int ok = pw > 0.01f * N48 && q >= (r->sq ? r->open_db - 3 : r->open_db);        // all zeros: a dead receiver, not a quiet one
    r->good = ok ? r->good + 1 : 0;
    r->bad = ok ? 0 : r->bad + 1;
    if (!r->sq && r->good >= 2) { r->sq = 1; r->tn = 0; r->quiet_avg = q; r->off_avg = mean / N48; }
    else if (r->sq && r->bad >= (r->quiet_avg > r->open_db + 10 ? 1 : 5)) r->sq = r->tone_on = 0;   // a weak signal that flutters gets time
    if (r->sq && ok) r->quiet_avg += 0.2f * (q - r->quiet_avg);
    r->offset_hz = r->sq ? r->off_avg : 0;

    // sound
    memcpy(r->b4 + T4 - 1, f, sizeof(f));
    fm_decimate(r->h4, T4, 6, r->b4, N48, v);
    memcpy(r->b5 + T5 - 1, v, sizeof(v));
    fm_decimate(r->h5, T5, 8, r->b5, FM_VOICE, t);
    memmove(r->tw, r->tw + FM_VOICE / 8, (TONE_N - FM_VOICE / 8) * sizeof(float));
    memcpy(r->tw + TONE_N - FM_VOICE / 8, t, sizeof(t));
    if (r->sq && r->tn < TONE_N) r->tn += r->tn + FM_VOICE / 8 > TONE_N ? TONE_N - r->tn : FM_VOICE / 8;
    if (r->tone > 0 && r->sq) r->tone_on = fm_tone_share(r) > (r->tone_on ? 0.35f : 0.5f);

    memcpy(r->bv + TV - 1, v, sizeof(v));
    fm_decimate(r->hv, TV, 1, r->bv, FM_VOICE, v);
    int now = r->sq && ok && (r->tone <= 0 || r->tone_on), open = now;
    memcpy(pcm, r->late[r->pos], sizeof(r->late[0]));
    if (!r->valid[r->pos]) memset(pcm, 0, sizeof(r->late[0]));
    for (int i = 0; i < FM_VOICE; i++) {
        r->de_y = r->de_g * v[i] + r->de_a * r->de_y;
        float s = r->de_y * (32767 / FM_AUDIO_FS) * (5000 / r->rated);
        r->late[r->pos][i] = (int16_t)(s > 32767 ? 32767 : s < -32767 ? -32767 : s);
    }
    r->valid[r->pos] = now;
    r->pos = (r->pos + 1) % FM_DELAY;
    for (int i = 0; i < FM_DELAY; i++) open |= r->valid[i];
    return open || (r->sq && r->bad && (r->tone <= 0 || r->tone_on));    // no key up and down in a flutter
}

// Forgets what is received: after the own transmission in simplex
static void fm_rx_close(FmRx* r) {
    r->sq = r->tone_on = r->good = r->bad = r->tn = 0;
    memset(r->valid, 0, sizeof(r->valid));
}

// ---- transmitter

typedef struct {
    float rated, tone, em_a, em_g, em_x, tone_ph, ph;
    float hv[TV], pu[TU], hs[TS], p2[T2], p1[T1];
    float bv[TV + FM_VOICE], bu[TU / 6 + FM_VOICE], bs[TS + N48], b2i[T2 / 8 + N48], b2q[T2 / 8 + N48], b1i[T1 / 8 + N384], b1q[T1 / 8 + N384];
} FmTx;

static void fm_tx_reset(FmTx* t) {
    memset(t->bv, 0, sizeof(t->bv)); memset(t->bu, 0, sizeof(t->bu)); memset(t->bs, 0, sizeof(t->bs));
    memset(t->b2i, 0, sizeof(t->b2i)); memset(t->b2q, 0, sizeof(t->b2q));
    memset(t->b1i, 0, sizeof(t->b1i)); memset(t->b1q, 0, sizeof(t->b1q));
    t->em_x = t->tone_ph = t->ph = 0;
}

static void fm_tx_init(FmTx* t, int wide, float tone) {
    float h[TU];
    memset(t, 0, sizeof(*t));
    t->rated = wide ? 5000 : 2500;
    t->tone = tone;
    fm_emphasis(&t->em_a, &t->em_g);
    fm_fir(t->hv, TV, 8000, 290, 3200, 5);
    fm_fir(h, TU, 48000, 0, 3700, 5.7);
    fm_poly(h, TU, 6, t->pu);
    fm_fir(t->hs, TS, 48000, 0, 3500, 5);
    fm_fir(h, T2, 384000, 0, 24000, 7.5);
    fm_poly(h, T2, 8, t->p2);
    fm_fir(h, T1, FM_FS, 0, 150000, 8);
    fm_poly(h, T1, 8, t->p1);
}

// 20 ms of sound (NULL: silence) into samples for the radio (16 bits, I and Q in turn)
static void fm_tx_block(FmTx* t, const int16_t* pcm, int16_t* iq) {
    static float v[FM_VOICE], s[N48], i3[N384], q3[N384], i1[FM_BLOCK], q1[FM_BLOCK];
    float lim = FM_LIMIT * t->rated;
    for (int i = 0; i < FM_VOICE; i++) t->bv[TV - 1 + i] = pcm ? (float)pcm[i] * (FM_AUDIO_FS / 32767) * (t->rated / 5000) : 0;
    fm_decimate(t->hv, TV, 1, t->bv, FM_VOICE, v);
    for (int i = 0; i < FM_VOICE; i++) {
        t->bu[TU / 6 - 1 + i] = (v[i] - t->em_a * t->em_x) / t->em_g;
        t->em_x = v[i];
    }
    fm_interpolate(t->pu, TU, 6, t->bu, FM_VOICE, t->bs + TS - 1);
    float cl = lim * 0.75f;                    // the low pass overshoots by up to a third: the last limit below is for safety
    for (int i = 0; i < N48; i++) { float* x = t->bs + TS - 1 + i; *x = *x > cl ? cl : *x < -cl ? -cl : *x; }
    fm_decimate(t->hs, TS, 1, t->bs, N48, s);
    for (int i = 0; i < N48; i++) {
        float f = s[i] > lim ? lim : s[i] < -lim ? -lim : s[i];
        if (t->tone > 0) {
            f += FM_TONE_DEV * t->rated * sinf(t->tone_ph);
            t->tone_ph += 2 * FM_PI * t->tone / 48000;
            if (t->tone_ph > FM_PI) t->tone_ph -= 2 * FM_PI;
        }
        t->ph += 2 * FM_PI * f / 48000;
        if (t->ph > FM_PI) t->ph -= 2 * FM_PI; else if (t->ph < -FM_PI) t->ph += 2 * FM_PI;
        t->b2i[T2 / 8 - 1 + i] = 26000 * cosf(t->ph);
        t->b2q[T2 / 8 - 1 + i] = 26000 * sinf(t->ph);
    }
    fm_interpolate(t->p2, T2, 8, t->b2i, N48, i3);
    fm_interpolate(t->p2, T2, 8, t->b2q, N48, q3);
    memcpy(t->b1i + T1 / 8 - 1, i3, sizeof(i3));
    memcpy(t->b1q + T1 / 8 - 1, q3, sizeof(q3));
    fm_interpolate(t->p1, T1, 8, t->b1i, N384, i1);
    fm_interpolate(t->p1, T1, 8, t->b1q, N384, q1);
    for (int i = 0; i < FM_BLOCK; i++) { iq[2 * i] = (int16_t)i1[i]; iq[2 * i + 1] = (int16_t)q1[i]; }
}

#endif
