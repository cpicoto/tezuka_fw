// dvbt_slate.c - render the repeater's idle slate: a seamless MPEG-TS loop (doc/dvbt_repeater.md, "Idle slate")
//
// The slate is what a repeater in netmode sends while no input has any activity: a generated nature scene
// (sky, sun, drifting clouds, hills, a few birds) with the provider name and "waiting for signal lock" in
// big letters, and wind and birdsong. dvbt_tx_daemon runs this tool (at low priority) whenever the provider
// name changes, then loops the file as its aux input, like the test card (dvbt_aux.h).
//
// The board's ffmpeg has no H.264 encoder, no lavfi sources and no drawtext, so everything is made here:
//   - frames: drawn in RGB, converted to YUV 4:2:0, encoded with minih264e (wasm_h264/minih264e.h, the
//     encoder of the browser webcam page; NEON on the board). The motion is periodic in the loop length,
//     and the loop starts on an IDR frame, so the end runs straight into the start;
//   - text: a signed distance field font (dvbt_slate_font.h, from tools/gen_slate_font.py), any size;
//   - sound: wind (filtered noise with gusts) and synthesized bird calls, periodic in the loop length;
//     ffmpeg encodes it to AAC (3 loops of it; the middle loop's frames are kept, so the loop point has
//     no encoder start-up or end and the audio loops without a click);
//   - container: this tool writes a plain TS of both streams, then ffmpeg remuxes it at a constant mux
//     rate (PCRs and pacing; dvbt_aux.h drops the null packets and keeps the pacing).
// Without ffmpeg (or if the audio step fails) the slate is written video-only, by this tool alone.
//
//   dvbt_slate -p "WW7ATS" -o /boot/dvbt/idle_slate.ts
//
// Exit status 0 when the output file is complete (written to <out>.tmp, then renamed).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "dvbt_slate_font.h"

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wmisleading-indentation"
#pragma GCC diagnostic ignored "-Wshift-negative-value"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#pragma GCC diagnostic ignored "-Wtype-limits"
#pragma GCC diagnostic ignored "-Wold-style-declaration"
#endif
#define H264E_SVC_API 0
#define H264E_MAX_THREADS 0
#define H264E_ENABLE_DENOISE 0
#define MINIH264_IMPLEMENTATION
#include "../wasm_h264/minih264e.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#define SR 48000                  // audio sample rate
#define AAC_FRAME 1024
#define PID_PMT 0x100
#define PID_VID 0x101
#define PID_AUD 0x102

typedef struct {
    int W, H, fps, loop_s, vkbps, akbps, muxkbps;
    const char* provider;
    const char* line2;
    const char* out;
    const char* ffmpeg;
    const char* tmpdir;
    int quiet;
} Opt;

static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

static uint32_t rng_state = 0x2545F491u;
static uint32_t rnd(void) {
    uint32_t x = rng_state;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return rng_state = x;
}
static double frnd(void) { return (rnd() & 0xFFFFFF) / (double)0x1000000; }   // [0, 1)

static inline double clampd(double v, double a, double b) { return v < a ? a : (v > b ? b : v); }
static inline double smooth(double e0, double e1, double x) {
    double t = clampd((x - e0) / (e1 - e0), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}
static inline double mixd(double a, double b, double t) { return a + (b - a) * t; }

// ---------------------------------------------------------------------------------------------------------
// Images: RGB float for the static layers (built once), premultiplied RGBA for the foreground.
typedef struct { int w, h; float* p; } Img;   // 3 floats per pixel (rgb) or 4 (premultiplied rgba)

static Img img_new(int w, int h, int ch) {
    Img m = {w, h, (float*)calloc((size_t)w * h * ch, sizeof(float))};
    if (!m.p) { fprintf(stderr, "dvbt_slate: out of memory\n"); exit(2); }
    return m;
}

// "over" onto premultiplied RGBA
static inline void pm_over(float* d, double r, double g, double b, double a) {
    if (a <= 0.0) return;
    d[0] = (float)(d[0] * (1.0 - a) + r * a);
    d[1] = (float)(d[1] * (1.0 - a) + g * a);
    d[2] = (float)(d[2] * (1.0 - a) + b * a);
    d[3] = (float)(d[3] * (1.0 - a) + a);
}

// ---------------------------------------------------------------------------------------------------------
// Text (SDF font)
static int sdf_lut_ok;
static signed char sdf_lut[128];

static double glyph_dist(const SlateGlyph* g, double u, double v) {   // atlas px; > 0 inside
    if (!sdf_lut_ok) {
        memset(sdf_lut, -1, sizeof(sdf_lut));
        for (int i = 0; i < 64; ++i) sdf_lut[(int)SLATE_FONT_ALPHABET[i]] = (signed char)i;
        sdf_lut_ok = 1;
    }
    // u, v: position in the cell, pixel centres at i + 0.5
    double x = u - 0.5, y = v - 0.5;
    int x0 = (int)floor(x), y0 = (int)floor(y);
    double fx = x - x0, fy = y - y0;
    double s[4];
    for (int k = 0; k < 4; ++k) {
        int xi = x0 + (k & 1), yi = y0 + (k >> 1);
        if (xi < 0 || yi < 0 || xi >= g->w || yi >= g->h) { s[k] = -SLATE_FONT_SPREAD; continue; }
        int q = sdf_lut[(int)SLATE_FONT_SDF[g->off + (unsigned)yi * g->w + (unsigned)xi] & 127];
        s[k] = (q / 63.0 - 0.5) * 2.0 * SLATE_FONT_SPREAD;
    }
    return mixd(mixd(s[0], s[1], fx), mixd(s[2], s[3], fx), fy);
}

static const SlateGlyph* glyph_of(char c) {
    unsigned char u = (unsigned char)c;
    if (u < 32 || u > 126) u = '?';
    return &SLATE_FONT_GLYPHS[u - 32];
}

static double text_width(const char* s, double scale) {   // scale: output px per atlas px
    double w = 0;
    for (; *s; ++s) w += glyph_of(*s)->adv16 / 16.0;
    return w * scale;
}

// Draw a string onto premultiplied RGBA: soft shadow, outline, then fill. (x, top): pen start, line top.
static void draw_text(Img* fg, const char* s, double x, double top, double scale, const double fill[3]) {
    const double outline = 0.09 * SLATE_FONT_LINE_H * scale / 8.0 + 1.2;   // px
    const double sh_dx = 0.05 * SLATE_FONT_LINE_H * scale / 4.0 + 1.0, sh_dy = sh_dx;
    // the shadow fades out inside the distance field's range (+-SPREAD atlas px): beyond it every sample
    // of the glyph cell reads the same clipped distance, and the cell would show as a box
    double sh_e0 = -outline - 5.0;
    if (sh_e0 < -0.9 * SLATE_FONT_SPREAD * scale) sh_e0 = -0.9 * SLATE_FONT_SPREAD * scale;
    for (int pass = 0; pass < 3; ++pass) {
        double pen = x;
        for (const char* c = s; *c; ++c) {
            const SlateGlyph* g = glyph_of(*c);
            if (g->w) {
                double ox = pen + g->x0 * scale + (pass == 0 ? sh_dx : 0.0);
                double oy = top + g->y0 * scale + (pass == 0 ? sh_dy : 0.0);
                int xa = (int)floor(ox), ya = (int)floor(oy);
                int xb = (int)ceil(ox + g->w * scale), yb = (int)ceil(oy + g->h * scale);
                for (int py = ya; py < yb; ++py) {
                    if (py < 0 || py >= fg->h) continue;
                    for (int px = xa; px < xb; ++px) {
                        if (px < 0 || px >= fg->w) continue;
                        double d = glyph_dist(g, (px + 0.5 - ox) / scale, (py + 0.5 - oy) / scale) * scale;
                        float* p = fg->p + 4 * ((size_t)py * fg->w + px);
                        if (pass == 0) pm_over(p, 0.0, 0.0, 0.0, 0.45 * smooth(sh_e0, -outline + 1.0, d));
                        else if (pass == 1) pm_over(p, 0.04, 0.08, 0.16, clampd(d + outline + 0.5, 0.0, 1.0));
                        else pm_over(p, fill[0], fill[1], fill[2], clampd(d + 0.5, 0.0, 1.0));
                    }
                }
            }
            pen += g->adv16 / 16.0 * scale;
        }
    }
}

// ---------------------------------------------------------------------------------------------------------
// Clouds: periodic (in x) fractal value noise, made into soft cumulus with a lit top
static double lattice(int ix, int iy, int period, uint32_t seed) {
    ix %= period; if (ix < 0) ix += period;
    uint32_t h = (uint32_t)ix * 374761393u + (uint32_t)iy * 668265263u + seed * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= h >> 16;
    return (h & 0xFFFF) / 65535.0;
}

static double vnoise(double x, double y, int period, uint32_t seed) {
    int ix = (int)floor(x), iy = (int)floor(y);
    double fx = x - ix, fy = y - iy;
    fx = fx * fx * (3 - 2 * fx); fy = fy * fy * (3 - 2 * fy);
    double a = lattice(ix, iy, period, seed), b = lattice(ix + 1, iy, period, seed);
    double c = lattice(ix, iy + 1, period, seed), d = lattice(ix + 1, iy + 1, period, seed);
    return mixd(mixd(a, b, fx), mixd(c, d, fx), fy);
}

// fBm periodic in x with period tw px (cells: cw x ch px at the first octave, tw / cw cells per period)
static double fbm(double x, double y, int tw, double cw, double ch, uint32_t seed) {
    double v = 0, amp = 0.5, norm = 0;
    int per = (int)lround(tw / cw);
    for (int o = 0; o < 5; ++o) {
        v += amp * vnoise(x / cw * (1 << o), y / ch * (1 << o), per << o, seed + (uint32_t)o * 17u);
        norm += amp; amp *= 0.5;
    }
    return v / norm;
}

typedef struct { int tw, th, y0; uint8_t* a; uint8_t* rgb; int wraps; } CloudLayer;

static void cloud_layer(CloudLayer* L, int tw, int y0, int th, double cw, double chh, double cover, double opacity,
                        const double lit[3], const double dark[3], uint32_t seed, int wraps) {
    L->tw = tw; L->th = th; L->y0 = y0; L->wraps = wraps;
    L->a = (uint8_t*)calloc((size_t)tw * th, 1);
    L->rgb = (uint8_t*)calloc((size_t)tw * th * 3, 1);
    float* den = (float*)calloc((size_t)tw * th, sizeof(float));
    for (int y = 0; y < th; ++y) {
        double yy = (double)y / th;
        double prof = smooth(0.0, 0.25, yy) * (1.0 - smooth(0.6, 1.0, yy));   // fade at band top / bottom
        for (int x = 0; x < tw; ++x) {
            double n = fbm(x, y, tw, cw, chh, seed);
            den[y * tw + x] = (float)((n - (1.0 - cover)) * prof);
        }
    }
    for (int y = 0; y < th; ++y) {
        for (int x = 0; x < tw; ++x) {
            double d = den[y * tw + x];
            double a = smooth(0.0, 0.16, d) * opacity;
            int yu = y - 5 < 0 ? 0 : y - 5;
            double up = den[yu * tw + (x + 3) % tw];
            double shade = clampd((d - up) * 6.0 + 0.25 + 0.5 * smooth(0.0, 0.35, d) * 0.0 + 0.25 * ((double)y / th), 0.0, 1.0);
            uint8_t* c = L->rgb + 3 * ((size_t)y * tw + x);
            for (int k = 0; k < 3; ++k) c[k] = (uint8_t)lround(255.0 * mixd(lit[k], dark[k], shade));
            L->a[y * tw + x] = (uint8_t)lround(255.0 * a);
        }
    }
    free(den);
}

// ---------------------------------------------------------------------------------------------------------
// Scene
typedef struct {
    int W, H, nframes, fps;
    uint8_t* bg;        // static composite, RGB: sky + sun, then hills and text over it
    uint8_t* sky;       // sky + sun only, RGB
    uint8_t* fg;        // hills + text, premultiplied RGBA (8 bit)
    int band_h;         // rows that clouds can reach
    CloudLayer cl[2];
    Img dots_fg;        // unused placeholder (dots are drawn per frame)
    double dots_x, dots_top, dots_scale;
} Scene;

static void sky_color(double x, double y, int W, int H, double sx, double sy, double out[3]) {
    double t = clampd(y / (H * 0.62), 0.0, 1.0);
    double top[3] = {0.16, 0.38, 0.72}, hor[3] = {0.68, 0.83, 0.93};
    double e = pow(t, 1.4);
    for (int k = 0; k < 3; ++k) out[k] = mixd(top[k], hor[k], e);
    // warm glow around the sun
    double dx = (x - sx) / W, dy = (y - sy) / H;
    double r = sqrt(dx * dx + dy * dy * 0.6);
    double glow = exp(-r * 6.0) * 0.35;
    double warm[3] = {1.0, 0.93, 0.75};
    for (int k = 0; k < 3; ++k) out[k] = mixd(out[k], warm[k], glow);
}

static double hill_top(int layer, double x, int W, int H) {
    double u = x / W;
    switch (layer) {
    case 0: return H * 0.56 - 22 * sin(u * 5.1 + 0.6) - 14 * sin(u * 11.3 + 2.1) - 6 * sin(u * 23.0);
    case 1: return H * 0.67 - 30 * sin(u * 3.7 + 2.4) - 10 * sin(u * 9.2 + 0.4)
                   - 5.0 * fabs(sin(u * 140.0)) * (0.5 + 0.5 * sin(u * 7.0 + 1.0));   // tree line
    default: return H * 0.80 - 18 * sin(u * 2.9 + 4.0) - 8 * sin(u * 7.7 + 1.3);
    }
}

static void scene_build(Scene* sc, const Opt* o) {
    int W = o->W, H = o->H;
    sc->W = W; sc->H = H; sc->fps = o->fps;
    sc->nframes = o->fps * o->loop_s;
    double sx = W * 0.84, sy = H * 0.47;
    Img sky = img_new(W, H, 3), fg = img_new(W, H, 4);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            double c[3];
            sky_color(x + 0.5, y + 0.5, W, H, sx, sy, c);
            // sun disc
            double dx = x + 0.5 - sx, dy = y + 0.5 - sy;
            double d = sqrt(dx * dx + dy * dy);
            double a = clampd(26.0 - d + 0.5, 0.0, 1.0);
            double sun[3] = {1.0, 0.97, 0.86};
            for (int k = 0; k < 3; ++k) c[k] = mixd(c[k], sun[k], a);
            float* p = sky.p + 3 * ((size_t)y * W + x);
            p[0] = (float)c[0]; p[1] = (float)c[1]; p[2] = (float)c[2];
        }
    // hills, back to front: colour by depth, darker downwards, a soft lighter rim
    const double hc[3][3] = {{0.42, 0.58, 0.58}, {0.24, 0.48, 0.25}, {0.13, 0.36, 0.14}};
    for (int l = 0; l < 3; ++l)
        for (int x = 0; x < W; ++x) {
            double yt = hill_top(l, x + 0.5, W, H);
            for (int y = (int)floor(yt) - 1; y < H; ++y) {
                if (y < 0) continue;
                double a = clampd(y + 0.5 - yt + 0.5, 0.0, 1.0);
                double depth = clampd((y - yt) / (H * 0.35), 0.0, 1.0);
                double c[3];
                for (int k = 0; k < 3; ++k) c[k] = hc[l][k] * (1.0 - 0.35 * depth) + 0.06 * (1.0 - smooth(0.0, 6.0, y - yt));
                pm_over(fg.p + 4 * ((size_t)y * W + x), c[0], c[1], c[2], a);
            }
        }
    // text: the provider (as big as fits), then the second line
    const char* p1 = o->provider && o->provider[0] ? o->provider : "TEZUKA";
    const char* p2 = o->line2;
    double maxw = W * 0.92;
    double s1 = (H * 0.15) / SLATE_FONT_LINE_H;
    if (text_width(p1, s1) > maxw) s1 = maxw / text_width(p1, 1.0);
    double s2 = (H * 0.075) / SLATE_FONT_LINE_H;
    double dots_w = text_width("...", s2);
    if (text_width(p2, s2) + dots_w > maxw) s2 = maxw / (text_width(p2, 1.0) + text_width("...", 1.0));
    dots_w = text_width("...", s2);
    double top1 = H * 0.13, top2 = top1 + SLATE_FONT_LINE_H * s1 + H * 0.02;
    const double white[3] = {1.0, 1.0, 1.0}, pale[3] = {1.0, 0.95, 0.70};
    draw_text(&fg, p1, (W - text_width(p1, s1)) / 2.0, top1, s1, white);
    double x2 = (W - text_width(p2, s2) - dots_w) / 2.0;
    draw_text(&fg, p2, x2, top2, s2, pale);
    sc->dots_x = x2 + text_width(p2, s2);
    sc->dots_top = top2;
    sc->dots_scale = s2;
    // to 8 bit
    sc->sky = (uint8_t*)malloc((size_t)W * H * 3);
    sc->bg = (uint8_t*)malloc((size_t)W * H * 3);
    sc->fg = (uint8_t*)malloc((size_t)W * H * 4);
    for (size_t i = 0; i < (size_t)W * H; ++i) {
        const float* s = sky.p + 3 * i;
        const float* f = fg.p + 4 * i;
        for (int k = 0; k < 3; ++k) {
            sc->sky[3 * i + k] = (uint8_t)lround(255.0 * clampd(s[k], 0, 1));
            sc->bg[3 * i + k] = (uint8_t)lround(255.0 * clampd(s[k] * (1.0 - f[3]) + f[k], 0, 1));
            sc->fg[4 * i + k] = (uint8_t)lround(255.0 * clampd(f[k], 0, 1));
        }
        sc->fg[4 * i + 3] = (uint8_t)lround(255.0 * clampd(f[3], 0, 1));
    }
    free(sky.p); free(fg.p);
    // clouds: a far layer (smaller, bluer, one wrap per loop) and a near one (two wraps: parallax)
    sc->band_h = (int)(H * 0.62);
    const double lit0[3] = {0.93, 0.95, 0.98}, dark0[3] = {0.66, 0.73, 0.83};
    const double lit1[3] = {1.00, 1.00, 1.00}, dark1[3] = {0.70, 0.74, 0.80};
    cloud_layer(&sc->cl[0], W, (int)(H * 0.02), (int)(H * 0.40), W / 6.0, H / 14.0, 0.40, 0.80, lit0, dark0, 7u, 1);
    cloud_layer(&sc->cl[1], W, (int)(H * 0.00), (int)(H * 0.50), W / 3.0, H / 9.0, 0.36, 0.95, lit1, dark1, 23u, 2);
}

// A bird: two wing strokes from the body, flapping
static void draw_bird(uint8_t* rgb, int W, int H, double bx, double by, double sz, double flap) {
    double tipy = -sz * 0.55 * flap, midy = -sz * 0.15 * flap + sz * 0.12;
    double seg[4][4] = {{bx, by, bx - sz * 0.5, by + midy}, {bx - sz * 0.5, by + midy, bx - sz, by + tipy},
                        {bx, by, bx + sz * 0.5, by + midy}, {bx + sz * 0.5, by + midy, bx + sz, by + tipy}};
    int x0 = (int)(bx - sz - 3), x1 = (int)(bx + sz + 3), y0 = (int)(by - sz - 3), y1 = (int)(by + sz + 3);
    for (int y = y0; y <= y1; ++y) {
        if (y < 0 || y >= H) continue;
        for (int x = x0; x <= x1; ++x) {
            if (x < 0 || x >= W) continue;
            double dmin = 1e9;
            for (int s = 0; s < 4; ++s) {
                double ax = seg[s][0], ay = seg[s][1], ex = seg[s][2] - ax, ey = seg[s][3] - ay;
                double t = clampd(((x + 0.5 - ax) * ex + (y + 0.5 - ay) * ey) / (ex * ex + ey * ey), 0, 1);
                double dx = x + 0.5 - (ax + t * ex), dy = y + 0.5 - (ay + t * ey);
                double d = sqrt(dx * dx + dy * dy);
                if (d < dmin) dmin = d;
            }
            double a = clampd(1.3 - dmin, 0.0, 1.0);
            if (a <= 0) continue;
            uint8_t* p = rgb + 3 * ((size_t)y * W + x);
            p[0] = (uint8_t)lround(p[0] * (1 - a) + 34 * a);
            p[1] = (uint8_t)lround(p[1] * (1 - a) + 38 * a);
            p[2] = (uint8_t)lround(p[2] * (1 - a) + 48 * a);
        }
    }
}

// The animated "..." after the second line, straight onto RGB
static void draw_dots(const Scene* sc, uint8_t* rgb, int n) {
    if (n <= 0) return;
    char s[4] = "...";
    s[n] = '\0';
    Img tmp = img_new(sc->W, (int)ceil(SLATE_FONT_LINE_H * sc->dots_scale + 16), 4);
    int top = (int)floor(sc->dots_top) - 4;
    const double pale[3] = {1.0, 0.95, 0.70};
    draw_text(&tmp, s, sc->dots_x, sc->dots_top - top, sc->dots_scale, pale);
    for (int y = 0; y < tmp.h; ++y) {
        int yy = top + y;
        if (yy < 0 || yy >= sc->H) continue;
        for (int x = 0; x < sc->W; ++x) {
            const float* f = tmp.p + 4 * ((size_t)y * sc->W + x);
            if (f[3] <= 0.0f) continue;
            uint8_t* p = rgb + 3 * ((size_t)yy * sc->W + x);
            for (int k = 0; k < 3; ++k) p[k] = (uint8_t)lround(clampd(p[k] * (1.0 - f[3]) + 255.0 * f[k], 0, 255));
        }
    }
    free(tmp.p);
}

static void scene_frame(const Scene* sc, int f, uint8_t* rgb) {
    int W = sc->W, H = sc->H;
    memcpy(rgb, sc->bg, (size_t)W * H * 3);
    double ph = (double)f / sc->nframes;            // loop phase [0, 1)
    int off[2];
    for (int l = 0; l < 2; ++l) {
        const CloudLayer* L = &sc->cl[l];
        off[l] = (int)lround(ph * L->wraps * L->tw) % L->tw;
    }
    for (int y = 0; y < sc->band_h; ++y) {
        for (int x = 0; x < W; ++x) {
            const uint8_t* fgp = sc->fg + 4 * ((size_t)y * W + x);
            if (fgp[3] == 255) continue;
            int r, g, b, any = 0;
            const uint8_t* s = sc->sky + 3 * ((size_t)y * W + x);
            r = s[0]; g = s[1]; b = s[2];
            for (int l = 0; l < 2; ++l) {
                const CloudLayer* L = &sc->cl[l];
                int ty = y - L->y0;
                if (ty < 0 || ty >= L->th) continue;
                int tx = x - off[l];                  // drifts to the right
                tx %= L->tw; if (tx < 0) tx += L->tw;
                int a = L->a[ty * L->tw + tx];
                if (!a) continue;
                const uint8_t* c = L->rgb + 3 * ((size_t)ty * L->tw + tx);
                r += (c[0] - r) * a / 255; g += (c[1] - g) * a / 255; b += (c[2] - b) * a / 255;
                any = 1;
            }
            if (!any) continue;
            int ia = 255 - fgp[3];
            uint8_t* p = rgb + 3 * ((size_t)y * W + x);
            p[0] = (uint8_t)((r * ia + fgp[0] * 255) / 255);
            p[1] = (uint8_t)((g * ia + fgp[1] * 255) / 255);
            p[2] = (uint8_t)((b * ia + fgp[2] * 255) / 255);
        }
    }
    // birds: each crosses the sky a whole number of times per loop, flapping on an 8-frame cycle
    static const double by[5] = {0.36, 0.40, 0.33, 0.44, 0.38}, bph[5] = {0.0, 0.07, 0.45, 0.52, 0.80};
    static const double bsz[5] = {9, 7, 8, 6, 7};
    static const int bwr[5] = {1, 1, 1, 2, 1};
    for (int i = 0; i < 5; ++i) {
        double u = fmod(ph * bwr[i] + bph[i], 1.0);
        double x = -40 + (W + 80) * u;
        double y = H * by[i] + 6.0 * sin(2 * M_PI * (ph * 3 + bph[i]));
        double flap = sin(2 * M_PI * ((f + 3 * i) % 8) / 8.0);
        draw_bird(rgb, W, H, x, y, bsz[i], flap);
    }
    // "..." cycling 0..3 dots, about 0.6 s per step, a whole number of cycles per loop
    int cycles = (int)lround(sc->nframes / (4.0 * 0.6 * sc->fps));
    if (cycles < 1) cycles = 1;
    int step = (int)((long long)f * cycles * 4 / sc->nframes) % 4;
    draw_dots(sc, rgb, step);
}

// BT.601 limited range
static void rgb_to_yuv420(const uint8_t* rgb, int W, int H, uint8_t* Y, uint8_t* U, uint8_t* V) {
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const uint8_t* p = rgb + 3 * ((size_t)y * W + x);
            Y[y * W + x] = (uint8_t)((66 * p[0] + 129 * p[1] + 25 * p[2] + 128) / 256 + 16);
        }
    for (int y = 0; y < H / 2; ++y)
        for (int x = 0; x < W / 2; ++x) {
            int r = 0, g = 0, b = 0;
            for (int k = 0; k < 4; ++k) {
                const uint8_t* p = rgb + 3 * ((size_t)(2 * y + (k >> 1)) * W + 2 * x + (k & 1));
                r += p[0]; g += p[1]; b += p[2];
            }
            r = (r + 2) / 4; g = (g + 2) / 4; b = (b + 2) / 4;
            U[y * (W / 2) + x] = (uint8_t)((-38 * r - 74 * g + 112 * b + 128) / 256 + 128);
            V[y * (W / 2) + x] = (uint8_t)((112 * r - 94 * g - 18 * b + 128) / 256 + 128);
        }
}

// ---------------------------------------------------------------------------------------------------------
// Sound: wind and birds, periodic in n samples
static void lp1(float* x, int n, double fc, int passes) {   // one-pole low-pass, circular (run around twice)
    double a = 1.0 - exp(-2.0 * M_PI * fc / SR);
    for (int p = 0; p < passes; ++p) {
        double y = 0;
        for (int r = 0; r < 2; ++r)
            for (int i = 0; i < n; ++i) {
                y += a * (x[i] - y);
                if (r == 1) x[i] = (float)y;
            }
    }
}

static void add_tone(float* out, int n, double t0, double dur, double f0, double f1, double amp, double am_hz) {
    int i0 = (int)lround(t0 * SR), len = (int)lround(dur * SR);
    double ph = frnd() * 2 * M_PI;
    for (int k = 0; k < len; ++k) {
        double u = (double)k / len;
        double f = f0 * pow(f1 / f0, u);
        ph += 2 * M_PI * f / SR;
        double env = sin(M_PI * u); env *= env;
        if (am_hz > 0) env *= 0.5 + 0.5 * sin(2 * M_PI * am_hz * k / SR);
        double s = sin(ph) + 0.18 * sin(2 * ph);
        int idx = (i0 + k) % n; if (idx < 0) idx += n;
        out[idx] += (float)(amp * env * s);
    }
}

static void synth_audio(float* out, int n, double L) {
    rng_state = 0x9E3779B9u;
    float* lo = (float*)malloc(sizeof(float) * n);
    float* hi = (float*)malloc(sizeof(float) * n);
    float* hi2 = (float*)malloc(sizeof(float) * n);
    for (int i = 0; i < n; ++i) lo[i] = hi[i] = (float)(frnd() * 2 - 1);
    lp1(lo, n, 260.0, 2);
    lp1(hi, n, 1400.0, 2);
    memcpy(hi2, hi, sizeof(float) * n);
    lp1(hi2, n, 450.0, 1);
    double rl = 0, rh = 0;
    for (int i = 0; i < n; ++i) { hi[i] -= hi2[i]; rl += lo[i] * lo[i]; rh += hi[i] * hi[i]; }
    rl = sqrt(rl / n) + 1e-9; rh = sqrt(rh / n) + 1e-9;
    for (int i = 0; i < n; ++i) {
        double t = (double)i / SR, w = 2 * M_PI * t / L;
        double g = 0.5 + 0.25 * sin(w + 0.3) + 0.15 * sin(3 * w + 1.1) + 0.10 * sin(7 * w + 2.0);   // gusts
        out[i] = (float)(0.10 * lo[i] / rl * (0.45 + 0.55 * g) + 0.06 * hi[i] / rh * g * g);
    }
    free(lo); free(hi); free(hi2);
    // birds: a call every few seconds, three kinds, pitch and loudness varied
    float* b = (float*)calloc((size_t)n, sizeof(float));
    int ne = (int)(L / 2.6);
    for (int e = 0; e < ne; ++e) {
        double t = (e + 0.2 + 0.6 * frnd()) * L / ne;
        double ps = 0.85 + 0.35 * frnd(), amp = 0.10 + 0.12 * frnd();
        switch (rnd() % 3) {
        case 0: {                                           // tweets: 2-4 rising notes
            int notes = 2 + (int)(rnd() % 3);
            for (int k = 0; k < notes; ++k) add_tone(b, n, t + k * 0.21, 0.09, 2800 * ps, 4300 * ps, amp, 0);
            break;
        }
        case 1:                                             // trill
            add_tone(b, n, t, 0.65, 4900 * ps, 4500 * ps, amp * 0.8, 24.0);
            break;
        default:                                            // whistle: a falling note, a pause, a low one
            add_tone(b, n, t, 0.32, 3900 * ps, 2500 * ps, amp, 0);
            add_tone(b, n, t + 0.42, 0.22, 2550 * ps, 2450 * ps, amp * 0.8, 0);
            add_tone(b, n, t + 0.70, 0.06, 3600 * ps, 4200 * ps, amp * 0.6, 0);
        }
    }
    int dl = (int)(0.075 * SR);                             // a little space: one echo
    for (int i = 0; i < n; ++i) out[i] += b[i] + 0.25f * b[(i - dl + n) % n];
    free(b);
    float pk = 1e-9f;
    for (int i = 0; i < n; ++i) if (fabsf(out[i]) > pk) pk = fabsf(out[i]);
    float k = 0.7f / pk;
    for (int i = 0; i < n; ++i) out[i] *= k;
}

// ---------------------------------------------------------------------------------------------------------
// Plain TS writer (PAT, PMT, PES); ffmpeg then remuxes it at a constant rate
typedef struct { FILE* f; uint8_t cc[8192]; } Ts;

static uint32_t crc32_mpeg(const uint8_t* d, int n) {
    uint32_t c = 0xFFFFFFFFu;
    for (int i = 0; i < n; ++i) {
        c ^= (uint32_t)d[i] << 24;
        for (int k = 0; k < 8; ++k) c = (c & 0x80000000u) ? (c << 1) ^ 0x04C11DB7u : c << 1;
    }
    return c;
}

static void ts_section(Ts* t, int pid, const uint8_t* sec, int len) {
    uint8_t p[188];
    memset(p, 0xFF, 188);
    p[0] = 0x47; p[1] = (uint8_t)(0x40 | (pid >> 8)); p[2] = (uint8_t)pid;
    p[3] = (uint8_t)(0x10 | (t->cc[pid]++ & 15));
    p[4] = 0;
    memcpy(p + 5, sec, (size_t)len);
    fwrite(p, 1, 188, t->f);
}

static void ts_psi(Ts* t, int with_audio) {
    uint8_t s[64];
    int n = 0;
    s[n++] = 0x00; s[n++] = 0xB0; s[n++] = 13; s[n++] = 0; s[n++] = 1; s[n++] = 0xC1; s[n++] = 0; s[n++] = 0;
    s[n++] = 0; s[n++] = 1; s[n++] = (uint8_t)(0xE0 | (PID_PMT >> 8)); s[n++] = (uint8_t)PID_PMT;
    uint32_t c = crc32_mpeg(s, n);
    s[n++] = (uint8_t)(c >> 24); s[n++] = (uint8_t)(c >> 16); s[n++] = (uint8_t)(c >> 8); s[n++] = (uint8_t)c;
    ts_section(t, 0, s, n);
    n = 0;
    int slen = 9 + 4 + 5 + (with_audio ? 5 : 0);
    s[n++] = 0x02; s[n++] = 0xB0; s[n++] = (uint8_t)slen; s[n++] = 0; s[n++] = 1; s[n++] = 0xC1; s[n++] = 0; s[n++] = 0;
    s[n++] = (uint8_t)(0xE0 | (PID_VID >> 8)); s[n++] = (uint8_t)PID_VID; s[n++] = 0xF0; s[n++] = 0;
    s[n++] = 0x1B; s[n++] = (uint8_t)(0xE0 | (PID_VID >> 8)); s[n++] = (uint8_t)PID_VID; s[n++] = 0xF0; s[n++] = 0;
    if (with_audio) { s[n++] = 0x0F; s[n++] = (uint8_t)(0xE0 | (PID_AUD >> 8)); s[n++] = (uint8_t)PID_AUD; s[n++] = 0xF0; s[n++] = 0; }
    c = crc32_mpeg(s, n);
    s[n++] = (uint8_t)(c >> 24); s[n++] = (uint8_t)(c >> 16); s[n++] = (uint8_t)(c >> 8); s[n++] = (uint8_t)c;
    ts_section(t, PID_PMT, s, n);
}

static void put_ts90(uint8_t* b, int marker, uint64_t v) {
    b[0] = (uint8_t)((marker << 4) | (((v >> 30) & 7) << 1) | 1);
    b[1] = (uint8_t)(v >> 22); b[2] = (uint8_t)(((v >> 15) & 0x7F) << 1 | 1);
    b[3] = (uint8_t)(v >> 7); b[4] = (uint8_t)((v & 0x7F) << 1 | 1);
}

static void ts_pes(Ts* t, int pid, int sid, uint64_t pts, const uint8_t* data, int len, int pcr) {
    uint8_t h[14];
    h[0] = 0; h[1] = 0; h[2] = 1; h[3] = (uint8_t)sid;
    int plen = sid >= 0xE0 ? 0 : len + 8;
    if (plen > 65535) plen = 0;
    h[4] = (uint8_t)(plen >> 8); h[5] = (uint8_t)plen;
    h[6] = 0x84; h[7] = 0x80; h[8] = 5;                    // data alignment, PTS
    put_ts90(h + 9, 2, pts);
    int hn = 14, pos = 0, first = 1;
    while (pos < len || first) {
        uint8_t p[188];
        p[0] = 0x47; p[1] = (uint8_t)((first ? 0x40 : 0) | (pid >> 8)); p[2] = (uint8_t)pid;
        int af = 0;                                         // adaptation field bytes (incl. its length byte)
        uint8_t afb[16];
        if (first && pcr) {
            uint64_t base = pts > 45000 ? pts - 45000 : 0;  // PCR half a second before the PTS
            afb[0] = 7; afb[1] = 0x10;
            afb[2] = (uint8_t)(base >> 25); afb[3] = (uint8_t)(base >> 17); afb[4] = (uint8_t)(base >> 9);
            afb[5] = (uint8_t)(base >> 1); afb[6] = (uint8_t)(((base & 1) << 7) | 0x7E); afb[7] = 0;
            af = 8;
        }
        int room = 184 - af - (first ? hn : 0);
        int take = len - pos < room ? len - pos : room;
        int stuff = room - take;
        if (stuff > 0) {
            if (af == 0) {
                if (stuff == 1) { afb[0] = 0; af = 1; }
                else { afb[0] = (uint8_t)(stuff - 1); afb[1] = 0; af = 2; }
                stuff -= af;
            } else {
                afb[0] = (uint8_t)(afb[0] + stuff);
            }
        }
        p[3] = (uint8_t)((af ? 0x30 : 0x10) | (t->cc[pid]++ & 15));
        int o = 4;
        if (af) {
            memcpy(p + o, afb, (size_t)af); o += af;
            if (stuff > 0) { memset(p + o, 0xFF, (size_t)stuff); o += stuff; }
        }
        if (first) { memcpy(p + o, h, (size_t)hn); o += hn; }
        memcpy(p + o, data + pos, (size_t)take);
        o += take; pos += take;
        if (o != 188) { fprintf(stderr, "dvbt_slate: TS packet size %d\n", o); exit(3); }
        fwrite(p, 1, 188, t->f);
        first = 0;
    }
}

// ---------------------------------------------------------------------------------------------------------
static int run(char* const argv[], int quiet) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (quiet) {
            int nul = open("/dev/null", O_WRONLY);
            if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); }
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    int st;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static const char* find_ffmpeg(const char* given) {
    if (given) return given;
    static const char* cand[] = {"/usr/bin/ffmpeg_remux", "/boot/dvbt/ffmpeg_remux", "/usr/bin/ffmpeg", "/usr/local/bin/ffmpeg"};
    for (unsigned i = 0; i < sizeof(cand) / sizeof(cand[0]); ++i) if (access(cand[i], X_OK) == 0) return cand[i];
    return NULL;
}

typedef struct { uint8_t* d; int n, cap; } Buf;
static void buf_add(Buf* b, const uint8_t* d, int n) {
    if (b->n + n > b->cap) {
        b->cap = (b->n + n) * 2 + 4096;
        b->d = (uint8_t*)realloc(b->d, (size_t)b->cap);
        if (!b->d) { fprintf(stderr, "dvbt_slate: out of memory\n"); exit(2); }
    }
    memcpy(b->d + b->n, d, (size_t)n);
    b->n += n;
}

static void usage(const char* a0) {
    fprintf(stderr,
            "Usage: %s -p provider -o out.ts [-l line2] [-W 720] [-H 480] [-r 15] [-L 32] [-b video_kbps (250)]\n"
            "          [-a audio_kbps (64, 0 = none)] [-m mux_kbps (520)] [-f ffmpeg] [-T tmpdir] [-q]\n", a0);
}

int main(int argc, char** argv) {
    Opt o = {720, 480, 15, 32, 250, 64, 520, NULL, "waiting for signal lock", NULL, NULL, "/tmp", 0};
    int c;
    while ((c = getopt(argc, argv, "p:o:l:W:H:r:L:b:a:m:f:T:qh")) != -1) {
        switch (c) {
        case 'p': o.provider = optarg; break;
        case 'o': o.out = optarg; break;
        case 'l': o.line2 = optarg; break;
        case 'W': o.W = atoi(optarg); break;
        case 'H': o.H = atoi(optarg); break;
        case 'r': o.fps = atoi(optarg); break;
        case 'L': o.loop_s = atoi(optarg); break;
        case 'b': o.vkbps = atoi(optarg); break;
        case 'a': o.akbps = atoi(optarg); break;
        case 'm': o.muxkbps = atoi(optarg); break;
        case 'f': o.ffmpeg = optarg; break;
        case 'T': o.tmpdir = optarg; break;
        case 'q': o.quiet = 1; break;
        default: usage(argv[0]); return 1;
        }
    }
    if (!o.out || o.W < 64 || o.H < 64 || (o.W & 15) || (o.H & 15) || o.fps < 1 || o.fps > 60 || o.loop_s < 8) {
        usage(argv[0]);
        return 1;
    }
    o.loop_s = (o.loop_s + 7) / 8 * 8;     // whole AAC frames per loop: a multiple of 8 s at 48 kHz
    if (90000 % o.fps) { fprintf(stderr, "dvbt_slate: frame rate must divide 90000\n"); return 1; }
    double t_start = now_s();

    // ---- scene and video
    Scene sc;
    memset(&sc, 0, sizeof(sc));
    scene_build(&sc, &o);
    double t_scene = now_s();
    int W = o.W, H = o.H, nf = sc.nframes, gop = o.fps * 2;
    while (nf % gop) gop--;                  // the loop point is an IDR frame
    H264E_create_param_t cp;
    memset(&cp, 0, sizeof(cp));
    cp.width = W; cp.height = H; cp.gop = gop;
    cp.const_input_flag = 1;
    cp.enableNEON = 1;
    int szp = 0, szs = 0;
    if (H264E_sizeof(&cp, &szp, &szs)) { fprintf(stderr, "dvbt_slate: bad encoder parameters\n"); return 2; }
    H264E_persist_t* enc = (H264E_persist_t*)calloc(1, (size_t)szp);
    H264E_scratch_t* scr = (H264E_scratch_t*)calloc(1, (size_t)szs);
    if (!enc || !scr || H264E_init(enc, &cp)) { fprintf(stderr, "dvbt_slate: encoder init failed\n"); return 2; }
    uint8_t* rgb = (uint8_t*)malloc((size_t)W * H * 3);
    uint8_t* Y = (uint8_t*)malloc((size_t)W * H);
    uint8_t* U = (uint8_t*)malloc((size_t)W * H / 4);
    uint8_t* V = (uint8_t*)malloc((size_t)W * H / 4);
    Buf* fr = (Buf*)calloc((size_t)nf, sizeof(Buf));
    double t_draw = 0, t_enc = 0;
    long long vbytes = 0;
    for (int f = 0; f < nf; ++f) {
        double a = now_s();
        scene_frame(&sc, f, rgb);
        rgb_to_yuv420(rgb, W, H, Y, U, V);
        double b = now_s();
        H264E_io_yuv_t io;
        io.yuv[0] = Y; io.yuv[1] = U; io.yuv[2] = V;
        io.stride[0] = W; io.stride[1] = W / 2; io.stride[2] = W / 2;
        H264E_run_param_t rp;
        memset(&rp, 0, sizeof(rp));
        rp.frame_type = (f % gop) == 0 ? H264E_FRAME_TYPE_KEY : H264E_FRAME_TYPE_P;
        rp.encode_speed = 1;
        rp.desired_frame_bytes = o.vkbps * 1000 / 8 / o.fps;
        rp.qp_min = 18; rp.qp_max = 36;
        uint8_t* out = NULL;
        int on = 0;
        if (H264E_encode(enc, scr, &rp, &io, &out, &on)) { fprintf(stderr, "dvbt_slate: encode failed at %d\n", f); return 2; }
        buf_add(&fr[f], out, on);
        vbytes += on;
        t_draw += b - a;
        t_enc += now_s() - b;
    }
    double t_video = now_s();

    // ---- audio: 3 loops encoded, the middle loop's frames kept
    char pcm_path[512], aac_path[512], mid_path[512], tmp_out[512];
    snprintf(pcm_path, sizeof(pcm_path), "%s/slate_%d.pcm", o.tmpdir, (int)getpid());
    snprintf(aac_path, sizeof(aac_path), "%s/slate_%d.aac", o.tmpdir, (int)getpid());
    snprintf(mid_path, sizeof(mid_path), "%s/slate_%d.ts", o.tmpdir, (int)getpid());
    snprintf(tmp_out, sizeof(tmp_out), "%s.tmp", o.out);
    const char* ff = find_ffmpeg(o.ffmpeg);
    int na = o.loop_s * SR / AAC_FRAME;     // AAC frames per loop
    uint8_t** af = NULL;
    int* afl = NULL;
    int have_audio = 0;
    if (o.akbps > 0 && ff) {
        int n = o.loop_s * SR;
        float* a = (float*)calloc((size_t)n, sizeof(float));
        synth_audio(a, n, o.loop_s);
        FILE* pf = fopen(pcm_path, "wb");
        if (pf) {
            int16_t* s16 = (int16_t*)malloc(sizeof(int16_t) * n);
            for (int i = 0; i < n; ++i) s16[i] = (int16_t)lround(clampd(a[i], -1, 1) * 32767.0);
            for (int r = 0; r < 3; ++r) fwrite(s16, sizeof(int16_t), (size_t)n, pf);
            fclose(pf);
            free(s16);
            char br[16];
            snprintf(br, sizeof(br), "%dk", o.akbps);
            char* av[] = {(char*)ff, "-hide_banner", "-nostdin", "-loglevel", "error", "-y", "-f", "s16le", "-ar", "48000",
                          "-ac", "1", "-i", pcm_path, "-c:a", "aac", "-b:a", br, "-f", "adts", aac_path, NULL};
            int rc = run(av, 0);
            FILE* qf = rc == 0 ? fopen(aac_path, "rb") : NULL;
            if (qf) {
                fseek(qf, 0, SEEK_END);
                long sz = ftell(qf);
                fseek(qf, 0, SEEK_SET);
                uint8_t* d = (uint8_t*)malloc((size_t)sz);
                size_t rd = fread(d, 1, (size_t)sz, qf);
                fclose(qf);
                // ADTS frames; frame 0 is the encoder's priming frame, so frame 1 + j holds samples j * 1024 on
                int cap = 4 * na + 16, cnt = 0;
                uint8_t** fp = (uint8_t**)calloc((size_t)cap, sizeof(uint8_t*));
                int* fl = (int*)calloc((size_t)cap, sizeof(int));
                for (size_t pos = 0; pos + 7 <= rd && cnt < cap;) {
                    if (d[pos] != 0xFF || (d[pos + 1] & 0xF0) != 0xF0) break;
                    int len = ((d[pos + 3] & 3) << 11) | (d[pos + 4] << 3) | (d[pos + 5] >> 5);
                    if (len < 7 || pos + (size_t)len > rd) break;
                    fp[cnt] = d + pos; fl[cnt] = len; cnt++;
                    pos += (size_t)len;
                }
                int first = 1 + na;
                if (cnt >= first + na) {
                    af = fp + first; afl = fl + first;
                    have_audio = 1;
                } else {
                    fprintf(stderr, "dvbt_slate: audio: %d AAC frames, need %d; video only\n", cnt, first + na);
                }
            } else {
                fprintf(stderr, "dvbt_slate: audio encode failed (%d); video only\n", rc);
            }
        }
        free(a);
        unlink(pcm_path);
    }
    double t_audio = now_s();

    // ---- plain TS of both streams, in time order
    Ts ts;
    memset(&ts, 0, sizeof(ts));
    const char* plain = ff ? mid_path : tmp_out;
    ts.f = fopen(plain, "wb");
    if (!ts.f) { fprintf(stderr, "dvbt_slate: cannot write %s (%s)\n", plain, strerror(errno)); return 2; }
    const uint64_t base = 90000, vdur = 90000 / (uint64_t)o.fps, adur = 1920;   // 1024 samples at 48 kHz
    const int agrp = 4;                         // AAC frames per PES
    int vi = 0, ai = 0;
    while (vi < nf || (have_audio && ai < na)) {
        uint64_t vt = base + (uint64_t)vi * vdur, at = base + (uint64_t)ai * adur;
        int do_video = vi < nf && (!have_audio || ai >= na || vt <= at);
        if (do_video) {
            if (vi % gop == 0) ts_psi(&ts, have_audio);
            ts_pes(&ts, PID_VID, 0xE0, vt, fr[vi].d, fr[vi].n, 1);
            vi++;
        } else {
            Buf g = {0};
            int k;
            for (k = 0; k < agrp && ai + k < na; ++k) buf_add(&g, af[ai + k], afl[ai + k]);
            ts_pes(&ts, PID_AUD, 0xC0, at, g.d, g.n, 0);
            free(g.d);
            ai += k;
        }
    }
    fclose(ts.f);
    unlink(aac_path);

    // ---- constant mux rate (PCR and pacing) with ffmpeg
    int ok = 1;
    if (ff) {
        char mr[24];
        snprintf(mr, sizeof(mr), "%d", o.muxkbps * 1000);
        char* av[] = {(char*)ff, "-hide_banner", "-nostdin", "-loglevel", "error", "-y", "-i", mid_path, "-map", "0",
                      "-c", "copy", "-muxrate", mr, "-pcr_period", "40", "-f", "mpegts", tmp_out, NULL};
        int rc = run(av, 0);
        unlink(mid_path);
        if (rc != 0) { fprintf(stderr, "dvbt_slate: ffmpeg remux failed (%d)\n", rc); ok = 0; }
    }
    if (ok && rename(tmp_out, o.out) != 0) {
        fprintf(stderr, "dvbt_slate: rename to %s failed (%s)\n", o.out, strerror(errno));
        ok = 0;
    }
    if (!ok) { unlink(tmp_out); return 2; }
    double t_end = now_s();
    if (!o.quiet)
        fprintf(stderr,
                "dvbt_slate: %s: %dx%d %d fps, %d s loop (%d frames, IDR every %d), video %.0f kbps%s; "
                "time %.1f s (scene %.1f, draw %.1f, encode %.1f, audio %.1f, mux %.1f)\n",
                o.out, W, H, o.fps, o.loop_s, nf, gop, vbytes * 8.0 / o.loop_s / 1000.0,
                have_audio ? ", AAC audio" : ", no audio", t_end - t_start, t_scene - t_start, t_draw, t_enc,
                t_audio - t_video, t_end - t_audio);
    return 0;
}
