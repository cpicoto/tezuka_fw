// Test of the FM voice modem (package/asl3-node/src/fm_modem.h) with signals made here: no radio.
//   gcc -O2 -ffast-math -I package/asl3-node/src tools/asl3/tb_fm_modem.c -lm -o tb && ./tb
// For test_fm.sh:
//   tb make <out.iq> <seconds> <audio Hz> <CTCSS Hz or 0>    a receive recording: 1 s of noise, the signal, 1 s of noise
//   tb quick                                                 only the main checks, for the slow ARM emulator
//   tb look <in.iq>                                          what a transmit recording carries, one line of JSON
#include <complex.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "fm_modem.h"

static int npass, nfail;
static void ok(int good, const char* what, const char* fmt, double a, double b) {
    char s[160];
    snprintf(s, sizeof(s), fmt, a, b);
    printf("%s  %s (%s)\n", good ? "PASS" : "FAIL", what, s);
    if (good) npass++; else nfail++;
}

static uint32_t rs = 1;
static float rnd(void) { rs = rs * 1664525u + 1013904223u; return (float)(rs >> 8) / 16777216.0f - 0.5f; }
static float gauss(void) { float s = 0; for (int i = 0; i < 6; i++) s += rnd(); return s * 1.41421f; }

// A transmitter that is not ours: exact FM at the full rate, on the receiver's channel
typedef struct { double ph, ap, tp; } Gen;
typedef struct { double hz, dev, tone, tone_dev, off, amp, noise, spur; } Sig;
static void gen(Gen* g, const Sig* s, int16_t* iq) {
    for (int i = 0; i < FM_BLOCK; i++) {
        double f = FM_OFFSET + s->off + s->dev * sin(g->ap) + (s->tone > 0 ? s->tone_dev * sin(g->tp) : 0);
        g->ap += 2 * M_PI * s->hz / FM_FS; g->tp += 2 * M_PI * s->tone / FM_FS;
        g->ph += 2 * M_PI * f / FM_FS;
        if (g->ph > M_PI) g->ph -= 2 * M_PI;
        double re = s->amp * cos(g->ph) + s->noise * gauss() + s->spur, im = s->amp * sin(g->ph) + s->noise * gauss() + s->spur;
        iq[2 * i] = (int16_t)lrint(re < -2047 ? -2047 : re > 2047 ? 2047 : re);
        iq[2 * i + 1] = (int16_t)lrint(im < -2047 ? -2047 : im > 2047 ? 2047 : im);
    }
}

// Amplitude of hz in x, and the ratio of it to everything else, dB
static double tone_at(const float* x, int n, double fs, double hz, double* sinad) {
    double c = 0, s = 0, e = 0, w = 0;
    for (int i = 0; i < n; i++) {
        double h = 0.5 - 0.5 * cos(2 * M_PI * i / n), p = 2 * M_PI * hz * i / fs;
        c += h * x[i] * cos(p); s += h * x[i] * sin(p); w += h;
    }
    c = 2 * c / w; s = 2 * s / w;
    for (int i = 0; i < n; i++) {
        double p = 2 * M_PI * hz * i / fs, h = 0.5 - 0.5 * cos(2 * M_PI * i / n), d = x[i] - c * cos(p) - s * sin(p);
        e += h * d * d;
    }
    if (sinad) *sinad = 10 * log10((c * c + s * s) / 2 / (e / w + 1e-12));
    return sqrt(c * c + s * s);
}

static int16_t iq[2 * FM_BLOCK], pcm[FM_VOICE];
static float snd[8000 * 20], wavef[FM_FS / 2];
static int nsnd, opened, first_open, last_open;
static FmRx rx;
static FmTx tx;

static void run(Gen* g, const Sig* s, int blocks) {          // appends to snd
    for (int b = 0; b < blocks; b++) {
        gen(g, s, iq);
        int o = fm_rx_block(&rx, iq, pcm);
        if (o) { if (first_open < 0) first_open = nsnd / FM_VOICE; last_open = nsnd / FM_VOICE; opened++; }
        for (int i = 0; i < FM_VOICE; i++) snd[nsnd++] = o ? pcm[i] : 0;
    }
}
static void fresh(int wide, float tone) { fm_rx_init(&rx, wide, tone, 10); nsnd = opened = 0; first_open = last_open = -1; }

// The deviation over time of a transmitted recording, at 48 kHz, by a detector that is not the receiver's
static int detect(const int16_t* s, long n, float* out) {
    static double complex acc; double complex prev = 0; int k = 0;
    acc = 0;
    for (long i = 0; i < n; i++) {
        double complex z = s[2 * i] + I * s[2 * i + 1];
        if (i && cabs(z) > 0 && cabs(prev) > 0) acc += carg(z * conj(prev)) * FM_FS / (2 * M_PI);
        prev = z;
        if (i % 64 == 63) { out[k++] = (float)(creal(acc) / 64); acc = 0; }
    }
    return k;
}

static int cmd_make(char** v) {
    FILE* f = fopen(v[2], "wb");
    if (!f) return 2;
    Gen g = {0};
    Sig sig = {.hz = atof(v[4]), .dev = 3000, .tone = atof(v[5]), .tone_dev = 600, .off = 200, .amp = 600, .noise = 4}, none = {.noise = 4};
    int n = (int)(atof(v[3]) * 50);
    for (int b = 0; b < n + 100; b++) { gen(&g, b < 50 || b >= n + 50 ? &none : &sig, iq); fwrite(iq, 4, FM_BLOCK, f); }
    return fclose(f) != 0;
}

static int cmd_look(char** v) {
    FILE* f = fopen(v[2], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END);
    long n = ftell(f) / 4;
    rewind(f);
    int16_t* s = malloc((size_t)n * 4 + 4);
    float* d = malloc(((size_t)n / 64 + 2) * sizeof(float));
    if (!s || !d || fread(s, 4, (size_t)n, f) != (size_t)n) return 2;
    fclose(f);
    int k = detect(s, n, d);
    // the loudest second
    int best = 0; double be = -1;
    for (int o = 0; o + 48000 <= k; o += 4800) {
        double e = 0;
        for (int i = 0; i < 48000; i++) e += d[o + i] * d[o + i];
        if (e > be) { be = e; best = o; }
    }
    double peak = 0, sin1 = 0, a1 = 0, a2 = 0;
    for (int i = 480; i + 480 < k; i++) if (fabs(d[i]) > peak) peak = fabs(d[i]);
    if (k >= 48000) { a1 = tone_at(d + best, 48000, 48000, 1000, &sin1); a2 = tone_at(d + best, 48000, 48000, 100, NULL); }
    printf("{\"seconds\":%.2f,\"peak_hz\":%.0f,\"tone_1000\":%.0f,\"tone_100\":%.0f}\n", (double)n / FM_FS, peak, a1, a2);
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 6 && !strcmp(argv[1], "make")) return cmd_make(argv);
    if (argc == 3 && !strcmp(argv[1], "look")) return cmd_look(argv);
    const int quick = argc == 2 && !strcmp(argv[1], "quick"), nq = quick ? 60 : 500;
    double sinad, a;

    // ---- receiver
    for (int wide = 1; wide >= quick; wide--) {
        const char* w = wide ? "wide" : "narrow";
        double r = wide ? 1 : 0.5, sum = 0;
        char what[120];
        Gen g = {0};
        Sig empty = {.noise = 20}, s = {.hz = 1000, .dev = 3000 * r, .amp = 500, .noise = 2, .spur = 300};
        printf("--- %s\n", w);
        fresh(wide, 0);
        double top = -99;
        for (int i = 0; i < nq; i++) { run(&g, &empty, 1); if (i > 5) { sum += rx.quiet_db; if (rx.quiet_db > top) top = rx.quiet_db; } nsnd = 0; }
        snprintf(what, sizeof(what), "%s: noise reads 0 dB of quieting", w); ok(fabs(sum / (nq - 6)) < 0.5, what, "mean %.2f, highest %.1f dB", sum / (nq - 6), top);
        snprintf(what, sizeof(what), "%s: noise alone does not open the squelch", w); ok(opened == 0, what, "%.0f blocks, limit %.0f dB", opened, rx.open_db);

        Sig dead = {0};
        opened = 0; run(&g, &dead, 50); nsnd = 0;
        snprintf(what, sizeof(what), "%s: a dead receiver (all zeros) does not open it", w); ok(opened == 0, what, "%.0f blocks%.0s", opened, 0);
        run(&g, &empty, 10); nsnd = 0; first_open = -1;
        run(&g, &s, 100);
        snprintf(what, sizeof(what), "%s: a signal opens it", w); ok(first_open >= 0 && first_open <= 3, what, "after %.0f ms, quieting %.0f dB", first_open * 20.0 + 20, rx.quiet_db);
        a = tone_at(snd + 8000, 8000, 8000, 1000, &sinad);
        snprintf(what, sizeof(what), "%s: usual test tone has its level", w); ok(fabs(20 * log10(a / 32767) + 6.4) < 0.4, what, "%.2f dB, wanted %.1f", 20 * log10(a / 32767), -6.4);
        snprintf(what, sizeof(what), "%s: clean, next to a strong carrier leak", w); ok(sinad > 38, what, "SINAD %.1f dB%.0s", sinad, 0);
        int end = nsnd / FM_VOICE; last_open = -1;
        run(&g, &empty, 25);
        snprintf(what, sizeof(what), "%s: it closes at the end", w); ok(last_open - end <= 4, what, "after %.0f ms%.0s", (last_open - end + 1) * 20.0, 0);
        double burst = 0, voice = 0;
        for (int i = 0; i < nsnd - end * FM_VOICE; i++) if (fabs(snd[end * FM_VOICE + i]) > burst) burst = fabs(snd[end * FM_VOICE + i]);
        for (int i = 8000; i < 16000; i++) if (fabs(snd[i]) > voice) voice = fabs(snd[i]);
        snprintf(what, sizeof(what), "%s: without a burst of noise", w); ok(burst < voice * 1.05, what, "highest sample %.0f, the tone has %.0f", burst, voice);
        if (quick) continue;

        // full deviation at the top of the voice band must not look like noise
        Sig hard = {.hz = 2800, .dev = 4400 * r, .tone = 100, .tone_dev = 600 * r, .off = 300 * r, .amp = 500, .noise = 2};
        fresh(wide, 0); run(&g, &hard, 100);
        snprintf(what, sizeof(what), "%s: loud speech does not close it", w); ok(opened >= 97, what, "%.0f of 100 blocks, quieting %.0f dB", opened, rx.quiet_db);

        // level response
        double lv[4]; const double fr[4] = {400, 1000, 2000, 3000};
        for (int k = 0; k < 4; k++) {       // what a transmitter with pre-emphasis sends for the same sound
            Sig p = {.hz = fr[k], .dev = 800 * r * sqrt((1 + pow(fr[k] / 212.2, 2)) / (1 + pow(1000 / 212.2, 2))), .amp = 500, .noise = 2};
            fresh(wide, 0); run(&g, &p, 60); lv[k] = 20 * log10(tone_at(snd + 4000, 5000, 8000, fr[k], NULL));
        }
        double hi = -99, lo = 99; for (int k = 0; k < 4; k++) { double x = lv[k] - lv[1]; if (x > hi) hi = x; if (x < lo) lo = x; }
        snprintf(what, sizeof(what), "%s: flat from 400 to 3000 Hz behind the de-emphasis", w); ok(hi < 2 && lo > -3, what, "%+.1f to %+.1f dB", lo, hi);

        // weak signals: noise bandwidth is what the channel filter lets through
        double bw = wide ? 16000 : 11000;
        for (int k = 0; k < 2; k++) {
            double cn = k ? 3 : 12, n1 = 20, amp = sqrt(2 * n1 * n1 * bw / FM_FS * pow(10, cn / 10));
            Sig weak = {.hz = 1000, .dev = 3000 * r, .amp = amp, .noise = n1};
            fresh(wide, 0); run(&g, &empty, 10); nsnd = opened = 0; run(&g, &weak, 200);
            tone_at(snd + 8000, 16000, 8000, 1000, &sinad);
            snprintf(what, sizeof(what), k ? "%s: a signal at 3 dB is too weak" : "%s: a weak signal at 12 dB is heard", w);
            ok(k ? opened < 20 : opened > 190 && sinad > 12, what, k ? "%.0f of 200 blocks open%.0s" : "%.0f of 200 blocks open, SINAD %.1f dB", opened, sinad);
        }

        // the next channels, 40 dB stronger
        Gen g2 = {0}; Sig near = {.hz = 700, .dev = 3000 * r, .off = wide ? 25000 : 12500, .amp = 1500, .noise = 3};
        fresh(wide, 0); run(&g2, &near, 100);
        snprintf(what, sizeof(what), "%s: a strong signal in the next channel does not open it", w); ok(opened == 0, what, "%.0f blocks, channel level %.0f dB", opened, rx.level_db);
    }

    // ---- CTCSS
    Gen g = {0};
    if (quick) goto send;
    printf("--- CTCSS\n");
    static const double tones[] = {67.0, 71.9, 100.0, 103.5, 127.3, 203.5, 250.3};
    int miss = 0, wrong = 0, late = 0;
    for (int k = 0; k < 7; k++) {
        Sig s = {.hz = 1000, .dev = 2500, .tone = tones[k], .tone_dev = 500, .amp = 300, .noise = 5};
        fresh(1, (float)tones[k]); run(&g, &s, 100);
        miss += last_open != 99 || opened < 80; if (first_open > late) late = first_open;
        s.tone *= 1.036;                       // the next tone of the list
        fresh(1, (float)tones[k]); run(&g, &s, 100); wrong += opened > 0;
    }
    ok(miss == 0, "the right tone opens", "%.0f of 7 missed, slowest %.0f ms", miss, late * 20 + 20);
    ok(wrong == 0, "the next tone of the list does not", "%.0f of 7 wrong%.0s", wrong, 0);
    Sig s = {.hz = 1000, .dev = 3000, .amp = 300, .noise = 5};
    fresh(1, 100); run(&g, &s, 200); ok(opened == 0, "no tone: stays closed", "%.0f of 200 blocks%.0s", opened, 0);
    s.hz = 130; s.dev = 1500; fresh(1, 100); run(&g, &s, 200); ok(opened == 0, "a low voice is no tone", "%.0f of 200 blocks%.0s", opened, 0);
    s = (Sig){.hz = 1000, .dev = 3000, .tone = 100, .tone_dev = 600, .amp = 300, .noise = 5};
    fresh(1, 100); run(&g, &s, 100);
    a = tone_at(snd + 8000, 8000, 8000, 100, NULL); double v1 = tone_at(snd + 8000, 8000, 8000, 1000, NULL);
    ok(20 * log10(a / v1) < -35, "the tone is not heard on the node", "%.0f dB below the voice%.0s", 20 * log10(a / v1), 0);
    s = (Sig){.hz = 1000, .dev = 3000, .tone = 100, .tone_dev = 600, .amp = 57, .noise = 100};       // 12 dB in the channel
    fresh(1, 100); run(&g, &s, 200); ok(opened > 150, "a weak signal with the tone opens", "%.0f of 200 blocks, quieting %.0f dB", opened, rx.quiet_db);

    // ---- transmitter
send:
    for (int wide = 1; wide >= quick; wide--) {
        const char* w = wide ? "wide" : "narrow";
        double r = wide ? 1 : 0.5;
        char what[120];
        printf("--- transmitter, %s\n", w);
        static int16_t rec[2 * FM_BLOCK * 60];
        int16_t in[FM_VOICE];
        fm_tx_init(&tx, wide, 100);
        long k = 0;
        for (int b = 0; b < 60; b++) {
            for (int i = 0; i < FM_VOICE; i++, k++) in[i] = (int16_t)lrint(15729 * sin(2 * M_PI * 1000 * k / 8000.0));
            fm_tx_block(&tx, in, rec + 2 * FM_BLOCK * b);
        }
        int n = detect(rec, 60L * FM_BLOCK, wavef);
        a = tone_at(wavef + 9600, 48000, 48000, 1000, NULL);
        snprintf(what, sizeof(what), "%s: usual test tone has its deviation", w); ok(fabs(a - 3000 * r) < 100 * r, what, "%.0f Hz, wanted %.0f", a, 3000 * r);
        a = tone_at(wavef + 9600, 48000, 48000, 100, NULL);
        snprintf(what, sizeof(what), "%s: CTCSS deviation", w); ok(fabs(a - 600 * r) < 30 * r, what, "%.0f Hz, wanted %.0f", a, 600 * r);

        // far too loud, all kinds of sound
        for (int b = 0; b < 60; b++) {
            for (int i = 0; i < FM_VOICE; i++) in[i] = b < 20 ? (rnd() > 0 ? 32767 : -32767) : b < 40 ? (int16_t)(65534 * rnd()) : (i / 4 & 1 ? 32767 : -32767);
            fm_tx_block(&tx, in, rec + 2 * FM_BLOCK * b);
        }
        n = detect(rec, 60L * FM_BLOCK, wavef);
        double peak = 0; for (int i = 960; i < n - 10; i++) if (fabs(wavef[i]) > peak) peak = fabs(wavef[i]);
        snprintf(what, sizeof(what), "%s: never more than the rated deviation", w); ok(peak < 5000 * r * 1.02, what, "peak %.0f of %.0f Hz", peak, 5000 * r);
        // power outside the channel: windowed spectrum by direct sums, over the loudest part
        double in_p = 0, out_p = 0; int L = 32768;
        if (quick) goto loop;
        for (int f = -48; f <= 48; f++) for (int part = 0; part < 4; part++) {
            double hz = f * 500.0, wsum = 0; double complex z = 0, rot = cexp(-2 * M_PI * I * hz / FM_FS), p = 1;
            const int16_t* q = rec + 2 * (FM_BLOCK * 3L + part * 400000L);
            for (int i = 0; i < L; i++) { double h = 0.5 - 0.5 * cos(2 * M_PI * i / L); z += h * (q[2 * i] + I * q[2 * i + 1]) * p; p *= rot; wsum += h; }
            double e = creal(z * conj(z)) / (wsum * wsum);
            if (fabs(hz) <= (wide ? 8000 : 5500)) in_p += e; else if (fabs(hz) >= (wide ? 17000 : 7500)) out_p += e;
        }
        // narrow: a pure 3 kHz tone at 2.5 kHz has its third sideband pair at -36 dB there, no filter can help that
        snprintf(what, sizeof(what), "%s: loudest sound stays out of the next channel", w); ok(10 * log10(out_p / in_p) < (wide ? -60 : -40), what, "%.0f dB%.0s", 10 * log10(out_p / in_p), 0);
        // images of the interpolators and the rest of the band
        double worst = -200, at = 0, car = 0;
        fm_tx_reset(&tx);
        for (int b = 0; b < 8; b++) fm_tx_block(&tx, NULL, rec + 2 * FM_BLOCK * b);
        for (int f = 0; f <= 330; f++) {
            double hz = f * 4000.0 * (f & 1 ? -1 : 1); double complex z = 0, rot = cexp(-2 * M_PI * I * hz / FM_FS), p = 1; double wsum = 0;
            for (int i = 0; i < L; i++) { double h = 0.5 - 0.5 * cos(2 * M_PI * i / L); z += h * (rec[2 * (FM_BLOCK * 2 + i)] + I * rec[2 * (FM_BLOCK * 2 + i) + 1]) * p; p *= rot; wsum += h; }
            double e = 20 * log10(cabs(z) / wsum + 1e-9);
            if (f == 0) car = e; else if (fabs(hz) > 20000 && e > worst) { worst = e; at = hz; }
        }
        snprintf(what, sizeof(what), "%s: nothing else in the band", w); ok(worst - car < -65, what, "%.0f dB at %.0f kHz", worst - car, at / 1000);

        // and through the own receiver
loop:;
        static float shift; shift = 0;
        fm_tx_init(&tx, wide, 100); fresh(wide, 100); k = 0;
        for (int b = 0; b < 100; b++) {
            for (int i = 0; i < FM_VOICE; i++, k++) in[i] = (int16_t)lrint(8000 * sin(2 * M_PI * 1000 * k / 8000.0));
            fm_tx_block(&tx, in, iq);
            for (int i = 0; i < FM_BLOCK; i++) {
                float c = cosf(shift), d = sinf(shift), x = iq[2 * i] / 50.0f, y = iq[2 * i + 1] / 50.0f;
                iq[2 * i] = (int16_t)lrintf(x * c - y * d); iq[2 * i + 1] = (int16_t)lrintf(x * d + y * c);
                shift += 2 * FM_PI * FM_OFFSET / FM_FS; if (shift > FM_PI) shift -= 2 * FM_PI;
            }
            int o = fm_rx_block(&rx, iq, pcm); opened += o;
            for (int i = 0; i < FM_VOICE; i++) snd[nsnd++] = o ? pcm[i] : 0;
        }
        a = tone_at(snd + 8000, 8000, 8000, 1000, &sinad);
        snprintf(what, sizeof(what), "%s: sound out is sound in", w); ok(fabs(20 * log10(a / 8000)) < 0.5 && sinad > 35, what, "%+.2f dB, SINAD %.0f dB", 20 * log10(a / 8000), sinad);
    }

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int b = 0; b < 100; b++) { fm_tx_block(&tx, pcm, iq); fm_rx_block(&rx, iq, pcm); }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("INFO  receiver and transmitter together take %.1f %% of one core of this machine\n", ((double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9) / 2 * 100);
    printf("\n%d passed, %d failed.\n", npass, nfail);
    return nfail != 0;
}
