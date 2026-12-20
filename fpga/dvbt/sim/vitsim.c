// vitsim: DVB-T inner code model. K=7 (171,133), puncturing, Gray PAM per axis (QPSK/16/64-QAM),
// AWGN, max-log LLR -> 8-bit signed (scale A, sat 127) -> SW-bit unsigned -> Viterbi like the RTL
// (max correlation metric, erasures 0) with block traceback: blocks of L, warmup TB steps, start
// state 0 (RTL) or best state. Reports BER at Viterbi output.
// usage: vitsim m(1..3 bits/axis) rate(0..4) esn0_dB SW(0=float) A TB L best nbits [seed]
//   gcc -O2 -o vitsim vitsim.c -lm
//   e.g. 64-QAM 7/8, 4-bit, scale 96, 128-step blocks and traceback from state 0 (the RTL):
//        ./vitsim 3 4 20 4 96 128 128 0 3000000      -> "es errors bits BER"
// Coded bits are randomly interleaved onto the axes (stands in for the bit/symbol interleavers).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

static uint64_t rs = 88172645463325252ULL;
static inline uint64_t xr(void){ rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }
static double gauss(void){ double u1=((xr()>>11)+1.0)/9007199254740993.0, u2=((xr()>>11)+0.5)/9007199254740992.0; return sqrt(-2*log(u1))*cos(2*M_PI*u2); }

static const char *PUN[5][2] = { {"1","1"}, {"10","11"}, {"101","110"}, {"10101","11010"}, {"1000101","1111010"} };

int main(int argc, char **argv){
  if (argc < 10) { fprintf(stderr,"args\n"); return 1; }
  int m = atoi(argv[1]), rate = atoi(argv[2]); double es = atof(argv[3]); int SW = atoi(argv[4]);
  double A = atof(argv[5]); int TB = atoi(argv[6]), L = atoi(argv[7]), best = atoi(argv[8]); long nb = atol(argv[9]);
  if (argc > 10) rs ^= (uint64_t)atol(argv[10]) * 0x9E3779B97F4A7C15ULL;
  int M = 1 << m; // PAM levels per axis
  // Gray PAM levels: index g -> level; bits b0 (MSB=sign) .. ; DVB-T per-axis: y0 sign, then gray
  double lev[8]; int gbits[8];
  for (int i = 0; i < M; i++) { lev[i] = 2*i - (M-1); int g = i ^ (i >> 1); gbits[i] = g; }
  double norm = 0; for (int i = 0; i < M; i++) norm += lev[i]*lev[i]; norm /= M; // per-axis energy
  double sigma = sqrt(norm / pow(10, es/10.0)); // Es = 2*norm per complex symbol, N0 = 2 sigma^2
  const char *px = PUN[rate][0], *py = PUN[rate][1]; int P = strlen(px);
  // encode
  int *u = malloc(sizeof(int)*nb); int sr = 0;
  int ncmax = nb*2 + 64; double *llr = malloc(sizeof(double)*ncmax); int *era = malloc(sizeof(int)*ncmax);
  int *cb = malloc(sizeof(int)*ncmax); int nc = 0; // transmitted coded bits
  int *mx = malloc(sizeof(int)*nb*2), *my = malloc(sizeof(int)*nb*2);
  for (long i = 0; i < nb; i++) {
    u[i] = (i < nb - 64) ? (int)(xr() & 1) : 0;
    sr = ((sr << 1) | u[i]) & 0x7f;
    int x = __builtin_parity(sr & 0x79), y = __builtin_parity(sr & 0x5b);
    mx[i] = x; my[i] = y;
  }
  // puncture (X then Y within a step)
  long *pos = malloc(sizeof(long)*ncmax);
  for (long i = 0; i < nb; i++) { int k = i % P;
    if (px[k]=='1') { pos[nc] = 2*i; cb[nc++] = mx[i]; }
    if (py[k]=='1') { pos[nc] = 2*i+1; cb[nc++] = my[i]; } }
  // random interleave coded bits onto axes (m bits per axis sample)
  long ns = (nc + m - 1) / m; long *perm = malloc(sizeof(long)*ns*m);
  for (long i = 0; i < ns*m; i++) perm[i] = i;
  for (long i = ns*m-1; i > 0; i--) { long j = xr() % (i+1); long t = perm[i]; perm[i] = perm[j]; perm[j] = t; }
  double *L8 = malloc(sizeof(double)*ns*m);
  for (long s = 0; s < ns; s++) {
    int g = 0; for (int b = 0; b < m; b++) { long k = perm[s*m+b]; int bit = (k < nc) ? cb[k] : (int)(xr()&1); g = (g<<1) | bit; }
    int idx = 0; for (int i = 0; i < M; i++) if (gbits[i] == g) idx = i;
    double r = lev[idx] + sigma * gauss();
    for (int b = 0; b < m; b++) { // max-log LLR, positive = bit 0
      double d0 = 1e30, d1 = 1e30;
      for (int i = 0; i < M; i++) { double d = (r-lev[i])*(r-lev[i]); if ((gbits[i] >> (m-1-b)) & 1) { if (d < d1) d1 = d; } else { if (d < d0) d0 = d; } }
      L8[s*m+b] = (d1 - d0) / 4.0; // in units of level spacing
    }
  }
  // back to mother code order; soft value in [0, Q] (Q = 2^SW - 1, high = bit 0? RTL: u = s^0x80>>..., s>0 -> bit... )
  // RTL metric: bit 0 scores u, bit 1 scores Q-u, so u large = bit 0. s positive = bit 0.
  int Q = SW ? (1 << SW) - 1 : 0;
  double *sx = calloc(nb, sizeof(double)), *sy = calloc(nb, sizeof(double)); char *ex = malloc(nb), *ey = malloc(nb);
  memset(ex, 1, nb); memset(ey, 1, nb);
  for (long s = 0; s < ns; s++) for (int b = 0; b < m; b++) { long k = perm[s*m+b]; if (k >= nc) continue;
    double v = L8[s*m+b]; double q;
    if (SW) { double t = round(A * v); if (t > 127) t = 127; if (t < -127) t = -127; int s8 = (int)t; q = (double)(((s8 + 128) & 255) >> (8 - SW)); }
    else q = v;
    long p = pos[k]; if (p & 1) { sy[p>>1] = q; ey[p>>1] = 0; } else { sx[p>>1] = q; ex[p>>1] = 0; } }
  // Viterbi (maximize), survivors
  double pm[64], npm[64]; for (int i = 0; i < 64; i++) pm[i] = 0;
  uint64_t *sv = malloc(sizeof(uint64_t)*nb); int *dec = calloc(nb, sizeof(int));
  int ox[128], oy[128]; for (int r = 0; r < 128; r++) { ox[r] = __builtin_parity(r & 0x79); oy[r] = __builtin_parity(r & 0x5b); }
  int *bstate = malloc(sizeof(int)*nb);
  for (long i = 0; i < nb; i++) {
    double b0x, b1x, b0y, b1y;
    if (SW) { b0x = ex[i]?0:sx[i]; b1x = ex[i]?0:Q-sx[i]; b0y = ey[i]?0:sy[i]; b1y = ey[i]?0:Q-sy[i]; }
    else { b0x = ex[i]?0:sx[i]; b1x = ex[i]?0:-sx[i]; b0y = ey[i]?0:sy[i]; b1y = ey[i]?0:-sy[i]; }
    uint64_t w = 0; double bm = -1e300; int bs = 0;
    for (int ns2 = 0; ns2 < 64; ns2++) {
      // new state ns2 = ((s<<1)|u)&63 ; predecessors s = (ns2>>1) | (h<<5), h=0/1; input u = ns2&1
      double best_m = -1e300; int bh = 0;
      for (int h = 0; h < 2; h++) { int s = (ns2 >> 1) | (h << 5); int r = (s << 1) | (ns2 & 1);
        double mm = pm[s] + (ox[r] ? b1x : b0x) + (oy[r] ? b1y : b0y);
        if (mm > best_m) { best_m = mm; bh = h; } }
      npm[ns2] = best_m; if (bh) w |= 1ULL << ns2; if (best_m > bm) { bm = best_m; bs = ns2; }
    }
    memcpy(pm, npm, sizeof pm); sv[i] = w; bstate[i] = bs;
  }
  // block traceback: decode block [b*L, b*L+L) by starting at end e = b*L+L-1+TB
  long err = 0, cnt = 0;
  for (long b0 = 0; b0 + L + TB <= nb; b0 += L) {
    long e = b0 + L - 1 + TB; int st = best ? bstate[e] : 0;
    for (long i = e; i >= b0; i--) { if (i < b0 + L) dec[i] = st & 1; int h = (sv[i] >> st) & 1; st = (st >> 1) | (h << 5); }
    for (long i = b0; i < b0 + L; i++) { if (i > 200) { err += dec[i] != u[i]; cnt++; } }
  }
  printf("%g %ld %ld %.3e\n", es, err, cnt, cnt ? (double)err/cnt : 0.0);
  return 0;
}
