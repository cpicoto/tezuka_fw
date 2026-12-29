/* FM ATV transmitter model to a file: colour bars (or raw yuv420p pictures) and a tone -> cs16 at 30.72 MS/s.
 *   fmtx_gen [-pal] [-emph] [-inv] [-dev HZ] [-sound HZ] [-seconds S] [-yuv FILE] [-tone HZ] [-level L] [-comp FILE] OUT.cs16 */
#include <stdio.h>
#include <stdlib.h>
#include "fmtx_model.h"

typedef struct { int pal, h, i; long frame; long asent; double tone; uint8_t *yuv; FILE *f; } Src;

int src_next(void *arg, uint32_t *rec) {
    Src *s = (Src *)arg;
    int half = s->h / 2, row = s->i < half ? 2 * s->i : 2 * (s->i - half) + 1;
    if (s->i == 0 && s->f && fread(s->yuv, 1, 720 * s->h * 3 / 2, s->f) != (size_t)(720 * s->h * 3 / 2)) {
        rewind(s->f);
        if (!fread(s->yuv, 1, 720 * s->h * 3 / 2, s->f)) return 0;
    }
    /* sound at exactly 48 kHz: 8008 samples in 5 pictures (525), 1920 in one (625) */
    long due = s->pal ? s->frame * 1920 + 1920L * (s->i + 1) / s->h : (s->frame * 8008 + 8008L * (s->i + 1) / s->h) / 5;
    int16_t a[4]; int n = (int)(due - s->asent);
    for (int k = 0; k < n; k++) a[k] = (int16_t)lrint(16384 * sin(6.283185307179586 * s->tone * (double)(s->asent + k) / 48000));
    s->asent = due;
    fmtx_record(rec, row, a, n, s->yuv + 720 * row, s->yuv + 720 * s->h + 360 * (row / 2), s->yuv + 720 * s->h * 5 / 4 + 360 * (row / 2));
    if (++s->i == s->h) { s->i = 0; s->frame++; }
    return 1;
}

#ifndef FMTX_NO_MAIN
int main(int argc, char **argv) {
    int pal = 0, emph = 0, inv = 0, am = 0, dsb = 0; double level = 0.12, dev = 8e6, sound = 6.5e6, sec = 0.5; const char *yuv = 0, *comp = 0, *out = 0;
    static Src s; static FmtxModel m; s.tone = 1000;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-pal")) pal = 1; else if (!strcmp(argv[i], "-am")) am = 1; else if (!strcmp(argv[i], "-dsb")) am = dsb = 1; else if (!strcmp(argv[i], "-emph")) emph = 1; else if (!strcmp(argv[i], "-inv")) inv = 1;
        else if (argv[i][0] != '-') out = argv[i];
        else if (i + 1 < argc) {
            const char *o = argv[i], *v = argv[++i];
            if (!strcmp(o, "-level")) level = atof(v); else if (!strcmp(o, "-dev")) dev = atof(v); else if (!strcmp(o, "-sound")) sound = atof(v); else if (!strcmp(o, "-seconds")) sec = atof(v);
            else if (!strcmp(o, "-tone")) s.tone = atof(v); else if (!strcmp(o, "-yuv")) yuv = v; else if (!strcmp(o, "-comp")) comp = v;
        }
    }
    if (!out) return 2;
    s.pal = pal; s.h = pal ? 576 : 480; s.yuv = (uint8_t *)malloc(720 * 576 * 3 / 2); fmtx_bars(s.yuv, s.h);
    if (yuv && !(s.f = fopen(yuv, "rb"))) return 1;
    FmtxParams p; fmtx_params(&p, pal, emph, inv, dev, sound, 50e3, level); if (am) fmtx_params_am(&p, pal, dsb, pal ? 5.5e6 : 4.5e6, pal ? 50e3 : 25e3, 1250, 0.316);
    fmtx_model_init(&m, &p, src_next, &s);
    FILE *f = fopen(out, "wb"), *c = comp ? fopen(comp, "wb") : 0;
    if (!f) return 1;
    for (long n = lrint(sec * FMTX_RATE / (am ? 2 : 1)); n--;) {
        int16_t iq[2]; int v; fmtx_model_step(&m, iq, iq + 1, &v);
        fwrite(iq, 4, 1, f); if (c) { int16_t v16 = (int16_t)v; fwrite(&v16, 2, 1, c); }
    }
    fprintf(stderr, "lines %u, lines without a record %u, sound samples left %u\n", m.lines, m.missed, m.aw - m.ar);
    fclose(f); if (c) fclose(c);
    return 0;
}
#endif
