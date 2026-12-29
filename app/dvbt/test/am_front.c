/* AM ATV from the transmitter model (fmtx_gen -am, 15.36 MS/s, picture carrier at 0) to the words of the FPGA front end:
 * noise, a frequency error, the receive filter of the radio chip (src/dvbt_amfir.h), then app/fmatv/fmfront.h.
 *   am_front IN OUT [-pal] [-cn DB] [-off HZ] [-level N] [-skip S]     -cn: sync tip over the noise in 6 MHz; -level: sync tip in ADC steps
 * Prints the carrier offset that the PLL found. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../fmatv/fmfront.h"
#include "../src/dvbt_amfir.h"
#define NT ((int)(sizeof(am_chip) / sizeof(am_chip[0])))
#define FS 15.36e6
#define TAU 6.283185307179586

static uint64_t seed = 88172645463325252ULL;
static double uni(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return (double)(seed >> 11) * (1.0 / 9007199254740992.0) + 1e-18; }

int main(int argc, char** argv) {
    double cn = 60, off = 0, level = 700, skip = 0;
    int pal = 0;
    if (argc < 3) return 2;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "-pal")) pal = 1;
        else if (i + 1 < argc) {
            const double v = atof(argv[i + 1]);
            if (!strcmp(argv[i], "-cn")) cn = v; else if (!strcmp(argv[i], "-off")) off = v; else if (!strcmp(argv[i], "-level")) level = v; else if (!strcmp(argv[i], "-skip")) skip = v; else return 2;
            i++;
        }
    }
    FILE *in = fopen(argv[1], "rb"), *out = fopen(argv[2], "wb");
    if (!in || !out) return 1;
    FmFront f;
    fmfront_init(&f, FS, pal ? 5.5e6 : 4.5e6, -1);
    f.am = pal ? 2 : 1;
    static float bi[2 * NT], bq[2 * NT];
    float h[NT];
    for (int k = 0; k < NT; k++) h[k] = (float)am_chip[k] / 32768.f;
    const double a = level / (1250 * 16.0), ns = level * pow(10, -cn / 20) / sqrt(2 * 6e6 / FS), step = TAU * (off - 2.75e6) / FS;
    double ph = 1, sum = 0;
    long n = 0, m = 0, w = 0;
    int16_t s[2], p[2];
    while (fread(s, 4, 1, in) == 1) {
        const double c = cos(ph), d = sin(ph), r = ns * sqrt(-2 * log(uni())), t = TAU * uni();
        ph += step;
        if (ph < -TAU) ph += TAU;
        bi[w] = bi[w + NT] = (float)(a * (s[0] * c - s[1] * d) + r * cos(t));
        bq[w] = bq[w + NT] = (float)(a * (s[0] * d + s[1] * c) + r * sin(t));
        w = (w + 1) % NT;
        float x = 0, y = 0;
        for (int k = 0; k < NT; k++) { x += h[k] * bi[w + k]; y += h[k] * bq[w + k]; }
        const int got = fmfront_step(&f, (int16_t)lrintf(x), (int16_t)lrintf(y), p, p + 1);
        if (++n <= (long)(skip * FS)) continue;
        if (got) fwrite(p, 4, 1, out);
        if (n > 5000000) { sum += f.pfi / 16.0 * FS / 4294967296.0; m++; }
    }
    fclose(in);
    if (fclose(out) != 0) return 1;
    printf("carrier found at %+.0f Hz\n", m ? sum / (double)m : 0.0);
    return 0;
}
