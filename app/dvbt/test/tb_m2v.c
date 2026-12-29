// MPEG-2 coder: tb_m2v IN.yuv WIDTH HEIGHT KBPS OUT.m2v -> size, quantiser, time and a checksum (the same on every machine)
#include <stdio.h>
#include <time.h>
#include "../src/dvbt_m2v.h"
int main(int c, char **v) {
    if (c < 6) return 2;
    const int w = atoi(v[2]), h = atoi(v[3]); FILE *f = fopen(v[1], "rb"), *o = fopen(v[5], "wb");
    if (!f || !o) return 2;
    // each prefix code must be unique
    for (int i = 0; i < 111; i++) for (int j = 0; j < 111; j++) if (i != j && m2v_b14[i][1] <= m2v_b14[j][1] && m2v_b14[j][0] >> (m2v_b14[j][1] - m2v_b14[i][1]) == m2v_b14[i][0]) { printf("FAIL codes %d %d\n", i, j); return 1; }
    M2v *e = m2v_new(w, h, h == 576, atoi(v[4])); const size_t n = (size_t)w * (size_t)h * 3 / 2;
    uint8_t *p = malloc(n), *b = malloc(M2V_MAX); uint32_t s = 2166136261u; double t = 0, tot = 0; int k = 0;
    while (fread(p, 1, n, f) == n) {
        const clock_t t0 = clock(); const size_t m = m2v_encode(e, p, b); t += (double)(clock() - t0) / CLOCKS_PER_SEC;
        for (size_t i = 0; i < m; i++) s = (s ^ b[i]) * 16777619u;
        fwrite(b, 1, m, o); tot += (double)m; k++;
    }
    const double sec = k / (h == 576 ? 25 : 30000.0 / 1001);
    printf("%d pictures, %.0f kbit/s, quantiser %.1f, cpu %.2f of real time, sum %08x\n", k, tot * 8 / sec / 1000, e->q, t / sec, s);
    free(p); free(b); free(e); fclose(f); fclose(o); return 0;
}
