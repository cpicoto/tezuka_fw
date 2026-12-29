// FM ATV receiver: IQ (int16, 30.72 MS/s) through the model of the FPGA front end, or packed words -> pictures and sound.
//   tb_fmrx IN [-w 720] [-std ntsc|pal|auto] [-sound 6.5] [-packed] [-yuv OUT] [-pcm OUT]
//           [-snr dB in 30.72 MHz] [-off Hz] [-gap S0 S1: noise only from S0 to S1 s]
//           [-words OUT: the packed words of the front end]
//           [-bars: compare with fmtx_bars and a 1 kHz tone, exit 1 when wrong] [-nolock: must not lock]
#include <stdio.h>
#include <time.h>
#include "../../fmatv/fmfront.h"
#include "../src/dvbt_fmrx.h"
#include "../src/dvbt_fmtx.h"
static FILE *fy, *fa, *fw;
static FmRx *g;
static uint8_t ref[720 * 576 * 3 / 2];
static uint32_t sum = 2166136261u;
static int bars, shown, right, nosum; static double lim = 12, worst, sn, cs, pw, nt;
static double at(const uint8_t *p, int st, int x, int y) { int s = 0; for (int i = -4; i < 4; i++) for (int j = -4; j < 4; j++) s += p[(y + j) * st + x + i]; return s / 64.0; }
static void pic(void *arg, const uint8_t *y, const int16_t *a, int n) {
    const int w = g->w, h = g->ph; (void)arg;
    if (fy) fwrite(y, 1, (size_t)w * (size_t)h * 3 / 2, fy);
    if (fa) fwrite(a, 2, (size_t)n, fa);
    shown++;
    if (!nosum) for (int i = 0; i < w * h * 3 / 2; i++) sum = (sum ^ y[i]) * 16777619u;
    if (bars) {
        double bad = 0;
        fmtx_bars(ref, h);
        for (int k = 0; k < 8; k++) for (int r = 0; r < 2; r++) {
            const int Y = r ? h / 2 : h / 6; double d = fabs(at(y, w, (2 * k + 1) * w / 16, Y) - ref[Y * 720 + k * 90 + 45]);
            if (d > bad) bad = d;
            for (int c = 0; c < 2; c++) {
                const uint8_t *p = y + w * h + c * w * h / 4, *q = ref + 720 * h + c * 180 * h;
                d = fabs(at(p, w / 2, (2 * k + 1) * w / 32, Y / 2) - q[Y / 2 * 360 + k * 45 + 22]); if (d > bad) bad = d;
            }
        }
        if (bad < lim) { right++; if (bad > worst) worst = bad;
            for (int i = 0; i < n; i++, nt++) { const double t = 6.283185307179586 * nt / 48.0; sn += a[i] * sin(t); cs += a[i] * cos(t); pw += (double)a[i] * a[i]; } }
        else nt += n;
    }
}
static double rnd(void) { static uint64_t s = 88172645463325252ull; s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (double)(s >> 11) / 9007199254740992.0; }
/* one turn of the sound carrier too many or too few, in a tone and noise: found and taken out, and nothing else is touched */
static int slips(void) {
    static float in[48016], y[48016]; int bad = 0;
    for (int turn = 0; turn < 2; turn++) {
        g = fmrx_new(30.72e6, 480, 0, 50e3, pic, NULL); double e = 0, worst = 0; int n = 0;
        for (int i = 0; i < 48016; i++) in[i] = (float)(700 * sin(0.1309 * i) + 300 * sin(0.8 * i) + 60 * (rnd() + rnd() + rnd() - 1.5));
        for (int i = 0; i < 48016; i++) y[i] = in[i];
        for (int i = 500; turn && i < 47000; i += 997, n++) { const float s = n & 1 ? -1.0f : 1.0f, k = 2048.0f * (float)(n % 9) / 8; y[i] += s * k; y[i + 1] += s * (2048 - k); }
        for (int i = 0; i < 48016; i++) { const float o = fmrx_slip(g, y[i]); if (i >= 100) { const double d = fabs(o - in[i - 15]); e += d; if (d > worst) worst = d; } }
        printf("  %d slips put in, %u taken out, worst error left %.0f\n", n, g->n_slips, worst);
        if ((int)g->n_slips != n || worst > (turn ? 400 : 0)) bad = 1;
        fmrx_free(g);
    }
    printf(bad ? "FAIL\n" : "PASS\n"); return bad;
}
int main(int c, char **v) {
    if (c > 1 && !strcmp(v[1], "-slips")) return slips();
    int w = 720, want = -1, packed = 0, nolock = 0, mt = 0; double snd = 6.5e6, snr = 200, off = 0, g0 = 1e9, g1 = 1e9;
    FILE *f = c > 1 ? fopen(v[1], "rb") : NULL;
    if (!f) { fprintf(stderr, "no input file\n"); return 2; }
    for (int i = 2; i < c; i++) {
        const char *o = v[i], *x = i + 1 < c ? v[i + 1] : "";
        if (!strcmp(o, "-packed")) packed = 1; else if (!strcmp(o, "-mt")) mt = 1; else if (!strcmp(o, "-nosum")) nosum = 1; else if (!strcmp(o, "-bars")) bars = 1; else if (!strcmp(o, "-nolock")) nolock = 1;
        else { i++;
            if (!strcmp(o, "-w")) w = atoi(x); else if (!strcmp(o, "-std")) want = x[0] == 'p' ? 1 : x[0] == 'n' ? 0 : -1;
            else if (!strcmp(o, "-sound")) snd = atof(x) * 1e6; else if (!strcmp(o, "-yuv")) fy = fopen(x, "wb"); else if (!strcmp(o, "-words")) fw = fopen(x, "wb"); else if (!strcmp(o, "-pcm")) fa = fopen(x, "wb");
            else if (!strcmp(o, "-snr")) { snr = atof(x); if (snr < 12) lim = 24; } else if (!strcmp(o, "-off")) off = atof(x);
            else if (!strcmp(o, "-gap") && i + 1 < c) { g0 = atof(x); g1 = atof(v[++i]); } else return 2; }
    }
    static FmFront fe; fmfront_init(&fe, 30.72e6, snd, 1);
    g = fmrx_new(30.72e6, w, want, 50e3, pic, NULL);
    if (mt && fmrx_threads(g) != 0) return 2;
    struct timespec t0, t1; double wall = 0;
    static int16_t b[2 * 65536], o[2 * 65536]; size_t n; double cpu = 0, words = 0, t = 0, ph = 0, sg = -1;
    while ((n = fread(b, 4, 65536, f)) > 0) {
        const int16_t *p = b; int m = (int)n;
        if (!packed) {
            {
                if (sg < 0) { double e = 0; for (size_t i = 0; i < 2 * n; i++) e += (double)b[i] * b[i]; sg = sqrt(e / (double)n); }
                const double k = 700 / sg, ns = 700 * pow(10, -snr / 20);
                for (size_t i = 0; i < n; i++, t += 1 / 30.72e6) {
                    const double A = t >= g0 && t < g1 ? 0 : k, r = (A == 0 && ns < 200 ? 200 : ns) * sqrt(-log(1 - rnd())), q = 6.283185307179586 * rnd(), cc = cos(ph), ss = sin(ph);
                    const double re = A * (b[2 * i] * cc - b[2 * i + 1] * ss) + r * cos(q), im = A * (b[2 * i] * ss + b[2 * i + 1] * cc) + r * sin(q);
                    b[2 * i] = (int16_t)lrint(re); b[2 * i + 1] = (int16_t)lrint(im); ph += 6.283185307179586 * off / 30.72e6;
                }
                ph = fmod(ph, 6.283185307179586);
            }
            m = 0; for (size_t i = 0; i < n; i++) m += fmfront_step(&fe, b[2 * i], b[2 * i + 1], &o[2 * m], &o[2 * m + 1]);
            p = o;
            if (fw) fwrite(o, 4, (size_t)m, fw);
        }
        clock_gettime(CLOCK_MONOTONIC, &t0); const clock_t k = clock(); fmrx_feed(g, p, m); clock_gettime(CLOCK_MONOTONIC, &t1); wall += (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9; cpu += (double)(clock() - k) / CLOCKS_PER_SEC; words += m;
    }
    struct timespec tc; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &tc); const double first = (double)tc.tv_sec + (double)tc.tv_nsec * 1e-9;
    fmrx_wait(g);
    printf("%s lines %d fields %d colour %d | T %.4f (nominal %.4f) jitter %.2f | deviation %.2f MHz p-p | burst %.3f | frames %llu fields %llu lost %llu | cpu %.2f, first thread %.2f, time %.2f of real time | sum %08x\n",
           g->opal ? "PAL" : "NTSC", g->locked, g->vlock, g->colour, g->T, fmrx_nom(g, g->pal), g->err,
           (g->blank - g->tip) / fmrx_std[g->pal].sync * (1 + fmrx_std[g->pal].sync) * 30.72 / 131072, g->bamp,
           (unsigned long long)g->n_frames, (unsigned long long)g->n_fields, (unsigned long long)g->n_lost, cpu / (words / 15.36e6), first / (words / 15.36e6), wall / (words / 15.36e6), sum);
    int bad = 0; const double sec = words / 15.36e6; const int due = (int)(sec * (g->opal ? 25 : 30000.0 / 1001));
    if (nolock) { bad = g->vlock || g->n_fields; if (bad) printf("  FAIL locked on noise\n"); }
    if (bars) {
        const double tone = 2 * (sn * sn + cs * cs) / (nt > 0 ? (double)right * (nt / shown) : 1) / (pw > 0 ? pw : 1);
        printf("  %d of %d pictures right, worst colour or level error %.1f; tone %.3f of the sound, rms %.0f\n", right, shown, worst, tone, sqrt(pw / (right * (nt / shown) + 1)));
        const int gone = g1 < 1e8 ? (int)((g1 - g0) * 30) + 4 : 0;
        if (right < due - 4 - gone) { printf("  FAIL pictures wrong\n"); bad = 1; }
        if (snd > 0 && snr > 14 && tone < (gone ? 0.6 : 0.9)) { printf("  FAIL no clean tone\n"); bad = 1; }
    }
    if (shown < due - 3 || shown > due + 1) { printf("  FAIL %d pictures given out, %d due\n", shown, due); bad = 1; }
    if (nolock || bars) printf(bad ? "FAIL\n" : "PASS\n");
    if (fw) fclose(fw);
    fmrx_free(g); return bad;
}
