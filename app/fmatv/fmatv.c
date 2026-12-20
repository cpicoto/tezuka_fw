/*
 * fmatv: analogue FM-TV (amateur "FM ATV") transmitter and receiver for the AD936x boards.
 *
 *   tx: raw video frames (and optionally audio) -> PAL/NTSC composite -> wideband FM -> IQ -> radio (or a cs16 file)
 *   rx: IQ from the radio (or a cs16 file) -> FM discriminator -> sync separation -> raw video frames (and audio)
 *
 * The signal is the one commercial FM-TV gear (Icom IC-905 ATV, analogue ATV receivers) uses: interlaced 625/50 or 525/60
 * composite video, positive video modulation (white = highest frequency), FM audio on a sub-carrier above the video band.
 * Everything that is not fixed by the TV standard (deviation, audio sub-carrier, audio deviation) is a command line option.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <complex.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef FMATV_IIO
#include <iio.h>
#endif

#define VERSION "1.0"
#define TWO_PI 6.283185307179586

typedef struct {
    const char *name;
    double line_us, hsync_us, eq_us, broad_us;
    double burst_start_us, burst_us;
    double act_start_us, act_us;
    double fsc, asub;
    int field_slots;                // half lines per field
    int pre_eq, broad, post_eq;     // vertical sync pulses, one per half line
    int j0, rows;                   // first active line (counted from the first normal line of the field) and active lines per field
    int pal;
} Std;

static const Std STD_PAL = {"pal", 64.0, 4.7, 2.35, 27.3, 5.6, 2.25, 10.5, 51.7, 4433618.75, 6.0e6, 625, 5, 5, 5, 17, 288, 1};
static const Std STD_NTSC = {"ntsc", 63.5556, 4.7, 2.3, 27.1, 5.3, 2.5, 9.4, 52.0, 3579545.45, 4.5e6, 525, 6, 6, 6, 11, 240, 0};

typedef struct {
    const Std *st;
    double fs, freq, bw, dev, adev, asub, alevel, level, gain;
    int w, h, gray;
    const char *uri, *video, *audio, *file;
    double tone;
    long max_fields;
    int swap, noweave;
} Cfg;

static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }

#define LUT_BITS 12
#define LUT_N (1 << LUT_BITS)
static float g_sin[LUT_N];
static int16_t g_iq[LUT_N][2];

static void init_luts(double level) {
    for (int i = 0; i < LUT_N; i++) {
        g_sin[i] = (float)sin(TWO_PI * i / LUT_N);
        g_iq[i][0] = (int16_t)lrint(32767.0 * level * cos(TWO_PI * i / LUT_N));
        g_iq[i][1] = (int16_t)lrint(32767.0 * level * sin(TWO_PI * i / LUT_N));
    }
}
#define SIN_U32(ph) g_sin[(uint32_t)(ph) >> (32 - LUT_BITS)]
#define COS_U32(ph) g_sin[(((uint32_t)(ph) >> (32 - LUT_BITS)) + LUT_N / 4) & (LUT_N - 1)]

/* ------------------------------------------------------------------------------------------------------------------ */
/* Radio                                                                                                               */
/* ------------------------------------------------------------------------------------------------------------------ */

#ifdef FMATV_IIO
typedef struct {
    struct iio_context *ctx;
    struct iio_device *phy, *dev;
    struct iio_channel *c0, *c1;
    struct iio_buffer *buf;
    size_t block;
} Radio;

static long long attr_ll(struct iio_channel *c, const char *a, long long v) { return iio_channel_attr_write_longlong(c, a, v); }

static int radio_open(Radio *r, const Cfg *c, int tx) {
    memset(r, 0, sizeof *r);
    r->ctx = c->uri ? iio_create_context_from_uri(c->uri) : iio_create_default_context();
    if (!r->ctx) { fprintf(stderr, "iio: cannot open context %s\n", c->uri ? c->uri : "(default)"); return -1; }
    r->phy = iio_context_find_device(r->ctx, "ad9361-phy");
    r->dev = iio_context_find_device(r->ctx, tx ? "cf-ad9361-dds-core-lpc" : "cf-ad9361-lpc");
    if (!r->phy || !r->dev) { fprintf(stderr, "iio: ad9361 devices not found\n"); return -1; }
    struct iio_channel *rxc = iio_device_find_channel(r->phy, "voltage0", false);
    struct iio_channel *txc = iio_device_find_channel(r->phy, "voltage0", true);
    struct iio_channel *rxlo = iio_device_find_channel(r->phy, "altvoltage0", true);
    struct iio_channel *txlo = iio_device_find_channel(r->phy, "altvoltage1", true);
    if (!rxc || !txc || !rxlo || !txlo) { fprintf(stderr, "iio: ad9361-phy channels not found\n"); return -1; }
    char ensm[32] = {0};
    if (iio_device_attr_read(r->phy, "ensm_mode", ensm, sizeof ensm) > 0 && strncmp(ensm, "fdd", 3) != 0) iio_device_attr_write(r->phy, "ensm_mode", "fdd");
    /* the wideband FM signal needs a converter rate the default narrow FIR does not allow: FIR off on both paths */
    attr_ll(rxc, "filter_fir_en", 0);
    attr_ll(txc, "filter_fir_en", 0);
    long long bw = (long long)(c->bw > 0 ? c->bw : c->fs * 0.9);
    if (attr_ll(rxc, "sampling_frequency", (long long)c->fs) < 0 || attr_ll(txc, "sampling_frequency", (long long)c->fs) < 0) {
        fprintf(stderr, "iio: the radio refused %.3f Msps\n", c->fs / 1e6);
        return -1;
    }
    if (tx) {
        if (attr_ll(txc, "rf_bandwidth", bw) < 0 || attr_ll(txlo, "frequency", (long long)c->freq) < 0) { fprintf(stderr, "iio: the radio refused the TX settings\n"); return -1; }
        iio_channel_attr_write_double(txc, "hardwaregain", c->gain);
    } else {
        if (attr_ll(rxc, "rf_bandwidth", bw) < 0 || attr_ll(rxlo, "frequency", (long long)c->freq) < 0) { fprintf(stderr, "iio: the radio refused the RX settings\n"); return -1; }
        if (c->gain > -90) {
            iio_channel_attr_write(rxc, "gain_control_mode", "manual");
            iio_channel_attr_write_double(rxc, "hardwaregain", c->gain);
        } else
            iio_channel_attr_write(rxc, "gain_control_mode", "slow_attack");
    }
    r->c0 = iio_device_find_channel(r->dev, "voltage0", tx);
    r->c1 = iio_device_find_channel(r->dev, "voltage1", tx);
    if (!r->c0 || !r->c1) { fprintf(stderr, "iio: data channels not found\n"); return -1; }
    iio_channel_enable(r->c0);
    iio_channel_enable(r->c1);
    r->block = 1 << 17;
    iio_device_set_kernel_buffers_count(r->dev, 8);
    r->buf = iio_device_create_buffer(r->dev, r->block, false);
    if (!r->buf) { fprintf(stderr, "iio: cannot create the %s buffer\n", tx ? "TX" : "RX"); return -1; }
    return 0;
}

static void radio_close(Radio *r) {
    if (r->buf) iio_buffer_destroy(r->buf);
    if (r->ctx) iio_context_destroy(r->ctx);
}
#endif

/* ------------------------------------------------------------------------------------------------------------------ */
/* TX                                                                                                                  */
/* ------------------------------------------------------------------------------------------------------------------ */

typedef struct {
    pthread_mutex_t mu;
    uint8_t *front, *back, *used;   // triple buffer of RGB24 frames
    int fresh, w, h, gray;
    FILE *fp;
} VideoIn;

static void *video_thread(void *arg) {
    VideoIn *v = arg;
    const size_t px = (size_t)v->w * v->h, n = px * (v->gray ? 1 : 3);
    uint8_t *raw = malloc(n);
    while (!g_stop && fread(raw, 1, n, v->fp) == n) {
        if (v->gray)
            for (size_t i = 0; i < px; i++) v->back[3 * i] = v->back[3 * i + 1] = v->back[3 * i + 2] = raw[i];
        else
            memcpy(v->back, raw, n);
        pthread_mutex_lock(&v->mu);
        uint8_t *t = v->front; v->front = v->back; v->back = t;
        v->fresh = 1;
        pthread_mutex_unlock(&v->mu);
    }
    free(raw);
    return NULL;
}

#define AUD_RING (1 << 16)
typedef struct {
    float ring[AUD_RING];
    volatile uint64_t wr;
    double rd;
    const char *path;
} AudioIn;

static void *audio_thread(void *arg) {
    AudioIn *a = arg;
    int16_t buf[1024];
    int fd = -1;
    while (!g_stop) {
        if (fd < 0 && (fd = open(a->path, O_RDONLY | O_NONBLOCK)) < 0) { usleep(100000); continue; }
        if (a->wr - (uint64_t)a->rd > AUD_RING / 2) { usleep(5000); continue; }   // regular files are read no faster than they play
        ssize_t n = read(fd, buf, sizeof buf);
        if (n > 1) {
            for (ssize_t i = 0; i < n / 2; i++) a->ring[(a->wr + i) & (AUD_RING - 1)] = buf[i] / 32768.0f;
            __atomic_store_n(&a->wr, a->wr + n / 2, __ATOMIC_RELEASE);
        } else if (n == 0) {   // writer gone: wait for the next one
            close(fd); fd = -1; usleep(100000);
        } else
            usleep(5000);
    }
    return NULL;
}

typedef struct {
    const Cfg *c;
    const Std *st;
    VideoIn *vin;
    AudioIn *ain;
    const uint8_t *frame;       // RGB24 picture being transmitted
    uint32_t sc_ph, sc_inc, a_ph, fm_ph;
    float fm_k, a_inc;
    double tone_ph;
    int vsw;
    float *line;
    float *yy, *uu, *vv;
} Tx;

static void make_pattern(uint8_t *p, int w, int h) {
    static const uint8_t bars[8][3] = {{191, 191, 191}, {191, 191, 0}, {0, 191, 191}, {0, 191, 0}, {191, 0, 191}, {191, 0, 0}, {0, 0, 191}, {0, 0, 0}};
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t *q = p + 3 * ((size_t)y * w + x);
            if (y < h * 2 / 3) memcpy(q, bars[x * 8 / w], 3);
            else q[0] = q[1] = q[2] = (uint8_t)(x * 255 / (w - 1));
            if (x < 4 || y < 4 || x >= w - 4 || y >= h - 4) q[0] = q[1] = q[2] = 255;
        }
}

static float audio_next(Tx *t) {
    if (t->c->tone > 0) {
        t->tone_ph += TWO_PI * t->c->tone * 64.0 / t->c->fs;
        if (t->tone_ph > TWO_PI) t->tone_ph -= TWO_PI;
        return 0.7f * (float)sin(t->tone_ph);
    }
    if (!t->ain) return 0;
    AudioIn *a = t->ain;
    uint64_t wr = __atomic_load_n(&a->wr, __ATOMIC_ACQUIRE);
    uint64_t i = (uint64_t)a->rd;
    if (i + 1 >= wr) return 0;   // underrun
    float f = (float)(a->rd - (double)i);
    float s = a->ring[i & (AUD_RING - 1)] * (1 - f) + a->ring[(i + 1) & (AUD_RING - 1)] * f;
    a->rd += 48000.0 * 64.0 / t->c->fs;
    return s;
}

static void convert_row(Tx *t, int frame_row, int nrows) {
    const Cfg *c = t->c;
    int y = (int)(((int64_t)frame_row * 2 + 1) * c->h / (2 * (int64_t)nrows));
    if (y >= c->h) y = c->h - 1;
    const uint8_t *s = t->frame + (size_t)y * c->w * 3;
    for (int x = 0; x < c->w; x++, s += 3) {
        float r = s[0] / 255.0f, g = s[1] / 255.0f, b = s[2] / 255.0f;
        float Y = 0.299f * r + 0.587f * g + 0.114f * b;
        t->yy[x] = Y;
        t->uu[x] = 0.492f * (b - Y);
        t->vv[x] = 0.877f * (r - Y);
    }
}

static void pulse(float *v, int n, int w, int ramp, float level) {
    if (w > n) w = n;
    for (int i = 0; i < w; i++) {
        float k = 1;
        if (i < ramp) k = (i + 0.5f) / ramp;
        else if (i >= w - ramp) k = (w - i - 0.5f) / ramp;
        v[i] = level * k;
    }
}

/* One full normal line of N samples (sync, burst, picture); row < 0: no picture */
static void synth_line(Tx *t, int N, int row, int field) {
    const Cfg *c = t->c;
    const Std *st = t->st;
    float *v = t->line;
    const double usx = c->fs * 1e-6;
    const int ramp = (int)fmax(1, 0.2 * usx);
    t->sc_ph = 0;   // sub-carrier phase locked to line start, so the burst swing alone tells the V-switch
    if (st->pal) t->vsw = -t->vsw;
    memset(v, 0, N * sizeof *v);
    pulse(v, N, (int)lrint(st->hsync_us * usx), ramp, -0.3f);
    const int b0 = (int)lrint(st->burst_start_us * usx), b1 = b0 + (int)lrint(st->burst_us * usx);
    const double bph = st->pal ? M_PI - t->vsw * M_PI / 4 : M_PI;
    const uint32_t boff = (uint32_t)(int64_t)llround(bph / TWO_PI * 4294967296.0);
    for (int i = b0; i < b1 && i < N; i++) v[i] = 0.15f * SIN_U32(t->sc_ph + t->sc_inc * (uint32_t)i + boff);
    if (row < 0) return;
    convert_row(t, row * 2 + field, st->rows * 2);
    const int a0 = (int)lrint(st->act_start_us * usx), a1 = a0 + (int)lrint(st->act_us * usx);
    const float dx = (float)c->w / (float)(a1 - a0);
    float fx = 0.5f * dx - 0.5f;
    const int edge = 6;
    for (int i = a0; i < a1 && i < N; i++, fx += dx) {
        int ix = (int)floorf(fx);
        float f = fx - (float)ix;
        int i0 = ix < 0 ? 0 : ix, i1 = ix + 1 >= c->w ? c->w - 1 : ix + 1;
        if (i0 >= c->w) i0 = c->w - 1;
        float Y = t->yy[i0] + (t->yy[i1] - t->yy[i0]) * f;
        float U = t->uu[i0] + (t->uu[i1] - t->uu[i0]) * f;
        float V = t->vv[i0] + (t->vv[i1] - t->vv[i0]) * f;
        uint32_t p = t->sc_ph + t->sc_inc * (uint32_t)i;
        float s = Y + U * SIN_U32(p) + t->vsw * V * COS_U32(p);
        float w = 1;
        if (i - a0 < edge) w = (float)(i - a0 + 1) / edge;
        else if (a1 - i <= edge) w = (float)(a1 - i) / edge;
        v[i] = 0.7f * s * w;
    }
}

typedef struct {
    int16_t *buf;
    size_t cap, n;
    FILE *fp;
#ifdef FMATV_IIO
    Radio radio;
    int use_radio;
#endif
} Sink;

static int sink_flush(Sink *s) {
    if (!s->n) return 0;
#ifdef FMATV_IIO
    if (s->use_radio) {
        memcpy(iio_buffer_start(s->radio.buf), s->buf, s->cap * 4);
        s->n = 0;
        ssize_t r = iio_buffer_push(s->radio.buf);
        if (r < 0) { fprintf(stderr, "iio: push failed (%d)\n", (int)r); return -1; }
        return 0;
    }
#endif
    size_t r = fwrite(s->buf, 4, s->n, s->fp);
    s->n = 0;
    return r ? 0 : -1;
}

static int sink_put(Sink *s, const int16_t *iq, size_t n) {
    while (n) {
        size_t k = s->cap - s->n < n ? s->cap - s->n : n;
        memcpy(s->buf + 2 * s->n, iq, k * 4);
        s->n += k; iq += 2 * k; n -= k;
        if (s->n == s->cap && sink_flush(s) < 0) return -1;
    }
    return 0;
}

static int run_tx(Cfg *c) {
    const Std *st = c->st;
    Tx t;
    memset(&t, 0, sizeof t);
    t.c = c; t.st = st; t.vsw = 1;
    const size_t frame_bytes = (size_t)c->w * c->h * 3;
    uint8_t *pattern = malloc(frame_bytes);
    make_pattern(pattern, c->w, c->h);
    t.frame = pattern;
    VideoIn vin;
    if (c->video) {
        memset(&vin, 0, sizeof vin);
        pthread_mutex_init(&vin.mu, NULL);
        vin.w = c->w; vin.h = c->h; vin.gray = c->gray;
        vin.front = malloc(frame_bytes); vin.back = malloc(frame_bytes); vin.used = malloc(frame_bytes);
        memcpy(vin.front, pattern, frame_bytes); memcpy(vin.used, pattern, frame_bytes);
        vin.fp = strcmp(c->video, "-") ? fopen(c->video, "rb") : stdin;
        if (!vin.fp) { perror(c->video); return 1; }
        pthread_t th;
        pthread_create(&th, NULL, video_thread, &vin);
        pthread_detach(th);
        t.vin = &vin;
        t.frame = vin.used;
    }
    if (c->audio) {
        t.ain = calloc(1, sizeof *t.ain);
        t.ain->path = c->audio;
        pthread_t ta;
        pthread_create(&ta, NULL, audio_thread, t.ain);
        pthread_detach(ta);
    }
    const double half = st->line_us * 1e-6 * c->fs / 2.0;   // samples per half line
    const int max_n = (int)ceil(half * 2) + 8;
    t.sc_inc = (uint32_t)llround(st->fsc / c->fs * 4294967296.0);
    t.fm_k = (float)(c->dev / c->fs * 4294967296.0);
    t.line = calloc(max_n, sizeof(float));
    t.yy = malloc(c->w * sizeof(float)); t.uu = malloc(c->w * sizeof(float)); t.vv = malloc(c->w * sizeof(float));
    float *comp = calloc(max_n, sizeof(float));
    int16_t *iq = malloc((size_t)max_n * 4);
    Sink sk;
    memset(&sk, 0, sizeof sk);
    sk.cap = 1 << 16;
    if (c->file) {
        sk.fp = strcmp(c->file, "-") ? fopen(c->file, "wb") : stdout;
        if (!sk.fp) { perror(c->file); return 1; }
    } else {
#ifdef FMATV_IIO
        if (radio_open(&sk.radio, c, 1) < 0) return 1;
        sk.use_radio = 1;
        sk.cap = sk.radio.block;
#else
        fprintf(stderr, "this build has no libiio: use -o FILE\n");
        return 1;
#endif
    }
    sk.buf = malloc(sk.cap * 4);
    fprintf(stderr, "fmatv tx: %s, %.3f Msps, %.3f MHz, deviation %.2f MHz p-p, audio sub-carrier %.3f MHz\n", st->name, c->fs / 1e6, c->freq / 1e6, c->dev / 1e6, c->asub / 1e6);

    const int ramp = (int)fmax(1, 0.2 * c->fs * 1e-6);
    const int first_normal = st->pre_eq + st->broad + st->post_eq;
    const float a_base = (float)(c->asub / c->fs * 4294967296.0), a_dev = (float)(c->adev / c->fs * 4294967296.0);
    int64_t G = 0;
    int first_half = 0;
    for (long fields = 0; !g_stop && (c->max_fields <= 0 || fields < c->max_fields); fields++) {
        if (t.vin && (fields & 1) == 0) {
            pthread_mutex_lock(&t.vin->mu);
            if (t.vin->fresh) { uint8_t *x = t.vin->front; t.vin->front = t.vin->used; t.vin->used = x; t.vin->fresh = 0; t.frame = t.vin->used; }
            pthread_mutex_unlock(&t.vin->mu);
        }
        const int field = (int)(fields & 1);
        for (int s = 0; s < st->field_slots; s++, G++) {
            const int64_t b0 = llround(G * half), b1 = llround((G + 1) * half), b2 = llround((G + 2) * half);
            const int n = (int)(b1 - b0);
            memset(comp, 0, n * sizeof(float));
            if (s < first_normal) {
                const int broad = s >= st->pre_eq && s < st->pre_eq + st->broad;
                pulse(comp, n, (int)lrint((broad ? st->broad_us : st->eq_us) * c->fs * 1e-6), ramp, -0.3f);
                t.sc_ph += t.sc_inc * (uint32_t)n;
            } else if (((s - first_normal) & 1) == 0) {
                int j = (s - first_normal) / 2;
                synth_line(&t, (int)(b2 - b0), (j >= st->j0 && j < st->j0 + st->rows) ? j - st->j0 : -1, field);
                first_half = n;
                memcpy(comp, t.line, n * sizeof(float));
                t.sc_ph += t.sc_inc * (uint32_t)(b2 - b0);   // the whole line, here; its second half adds nothing
            } else {
                const int rest = (int)(b2 - b1);
                memcpy(comp, t.line + first_half, (size_t)(n < rest ? n : rest) * sizeof(float));
            }
            for (int i = 0; i < n; i++) {
                if ((i & 63) == 0) t.a_inc = a_base + a_dev * audio_next(&t);
                t.a_ph += (uint32_t)(int32_t)t.a_inc;
                float vt = comp[i] + (float)c->alevel * SIN_U32(t.a_ph);
                t.fm_ph += (uint32_t)(int32_t)(int64_t)(t.fm_k * (vt - 0.2f));
                const int16_t *q = g_iq[t.fm_ph >> (32 - LUT_BITS)];
                iq[2 * i] = q[0];
                iq[2 * i + 1] = q[1];
            }
            if (sink_put(&sk, iq, n) < 0) { g_stop = 1; break; }
        }
    }
    if (c->file) sink_flush(&sk);
#ifdef FMATV_IIO
    if (sk.use_radio) radio_close(&sk.radio);
#endif
    if (sk.fp && sk.fp != stdout) fclose(sk.fp);
    return 0;
}

/* ------------------------------------------------------------------------------------------------------------------ */
/* RX                                                                                                                  */
/* ------------------------------------------------------------------------------------------------------------------ */

#define RING_BITS 21
#define RING_N (1u << RING_BITS)
#define RING_MASK (RING_N - 1)
#define ABLK 128

typedef struct {
    const Cfg *c;
    const Std *st;
    float *ring;                // FM discriminator output, radians per sample
    uint64_t n;                 // samples in the ring
    uint64_t m;                 // sync detection position, a line behind n
    uint64_t margin;
    int sm_n;                   // length of the sync-detection average: whole cycles of the audio sub-carrier
    int low;
    double t_fall, prev_sm;
    double tip, blank, hs, hs0;
    int locked, have_b0, broad_run, retry, bootstrapped;
    double t_b0, last_event;
    uint64_t boot_n;
    uint8_t *field, *frame;
    int field_rows_done, fields_seen;
    long frames_out;
    long long fields_total;
    float *pre, *pu, *pv, *xs;
    size_t pcap;
    double prev_th, prev_vs;
    double nb[3], na[2], gc, gph;   // audio sub-carrier notch (unity at DC) and its gain and phase at the chroma sub-carrier
    FILE *vout, *aout;
    /* audio */
    uint64_t an;
    float *atab_c, *atab_s;
    double a_w, apos;
    float pzr, pzi, lp1, lp2, alast;
} Rx;

static inline float cget(const Rx *r, uint64_t i) { return r->ring[i & RING_MASK]; }

static double mean_range(const Rx *r, double a, double b) {
    int64_t i0 = (int64_t)ceil(a), i1 = (int64_t)floor(b);
    if (i1 < i0) i1 = i0;
    double s = 0;
    for (int64_t i = i0; i <= i1; i++) s += cget(r, (uint64_t)i);
    return s / (double)(i1 - i0 + 1);
}

static void emit_picture(Rx *r, const uint8_t *src, int src_rows) {
    const Cfg *c = r->c;
    const size_t rowb = (size_t)c->w * 3;
    uint8_t *g = c->gray ? malloc(c->w) : NULL;
    for (int y = 0; y < c->h; y++) {
        const uint8_t *row = src + (size_t)((int64_t)y * src_rows / c->h) * rowb;
        if (g) {
            for (int x = 0; x < c->w; x++) g[x] = (uint8_t)((row[3 * x] * 77 + row[3 * x + 1] * 150 + row[3 * x + 2] * 29) >> 8);
            fwrite(g, 1, c->w, r->vout);
        } else
            fwrite(row, 1, rowb, r->vout);
    }
    free(g);
    fflush(r->vout);
    r->frames_out++;
}

static void finish_field(Rx *r) {
    const Std *st = r->st;
    r->fields_total++;
    if (r->field_rows_done * 2 >= st->rows) {
        const size_t rowb = (size_t)r->c->w * 3;
        if (r->c->noweave) {
            emit_picture(r, r->field, st->rows);
        } else {
            int parity = (r->fields_seen & 1) ^ r->c->swap;
            for (int k = 0; k < st->rows; k++) memcpy(r->frame + (size_t)(2 * k + parity) * rowb, r->field + (size_t)k * rowb, rowb);
            if (parity == 1) emit_picture(r, r->frame, st->rows * 2);
        }
    }
    r->fields_seen++;
    r->field_rows_done = 0;
}

static void decode_line(Rx *r, double t_fall, int row) {
    const Cfg *c = r->c;
    const Std *st = r->st;
    const double usx = c->fs * 1e-6;
    const double p0 = t_fall + st->act_start_us * usx;
    const double alen = st->act_us * usx;
    const int pad = 12;
    const int64_t i0 = (int64_t)floor(p0) - pad, i1 = (int64_t)ceil(p0 + alen) + pad;
    const size_t len = (size_t)(i1 - i0);
    const int warm = 48;
    const int64_t ix0 = (int64_t)floor(t_fall + st->burst_start_us * usx) - warm;
    const size_t xlen = (size_t)(i1 - ix0);
    if (xlen + 1 > r->pcap) {
        r->pcap = xlen + 64;
        r->xs = realloc(r->xs, r->pcap * sizeof(float));
        r->pre = realloc(r->pre, r->pcap * sizeof(float)); r->pu = realloc(r->pu, r->pcap * sizeof(float)); r->pv = realloc(r->pv, r->pcap * sizeof(float));
    }
    const double scale = 0.3 / r->hs;
    {
        // the audio sub-carrier would beat with the chroma demodulator: notch it out, line by line, before anything else
        double x1 = cget(r, (uint64_t)ix0), x2 = x1, y1 = x1, y2 = x1;
        for (size_t k = 0; k < xlen; k++) {
            const double x = cget(r, (uint64_t)(ix0 + (int64_t)k));
            const double y = r->nb[0] * x + r->nb[1] * x1 + r->nb[2] * x2 - r->na[0] * y1 - r->na[1] * y2;
            x2 = x1; x1 = x; y2 = y1; y1 = y;
            r->xs[k] = (float)((y - r->blank) * scale);
        }
    }
    const double w = TWO_PI * st->fsc / c->fs;
    const double cw = cos(w), sw = sin(w);
    const int64_t ib = (int64_t)floor(t_fall);

    const int64_t bs = (int64_t)ceil(t_fall + st->burst_start_us * usx), be = (int64_t)floor(t_fall + (st->burst_start_us + st->burst_us) * usx);
    double ss = 0, sc = 0;
    {
        const double a0 = w * (double)(bs - ib);
        double si = sin(a0), co = cos(a0);
        for (int64_t i = bs; i <= be; i++) {
            double v = r->xs[i - ix0];
            ss += v * si; sc += v * co;
            double ns = si * cw + co * sw; co = co * cw - si * sw; si = ns;
        }
    }
    const double amp = 2.0 * hypot(ss, sc) / (double)(be - bs + 1) / r->gc;
    const int color = amp > 0.05;
    double ref = 0, vs = 1;
    if (color) {
        const double th = atan2(sc, ss);
        if (st->pal) {
            // the absolute burst phase depends on the sync timing estimate; the line-to-line swing (-90 deg: +V line) does not
            const double dth = remainder(th - r->prev_th, TWO_PI);
            vs = fabs(dth) > M_PI / 4 && fabs(dth) < 3 * M_PI / 4 ? (dth < 0 ? 1 : -1) : -r->prev_vs;
            r->prev_th = th; r->prev_vs = vs;
            ref = th - M_PI + vs * M_PI / 4;
        } else
            ref = th - M_PI;
    }
    const double a0 = w * (double)(i0 - ib) + ref;
    double si = sin(a0), co = cos(a0);
    r->pre[0] = r->pu[0] = r->pv[0] = 0;
    for (size_t k = 0; k < len; k++) {
        float v = r->xs[(size_t)(i0 - ix0) + k];
        r->pre[k + 1] = r->pre[k] + v;
        r->pu[k + 1] = r->pu[k] + v * (float)si;
        r->pv[k + 1] = r->pv[k] + v * (float)co;
        double ns = si * cw + co * sw; co = co * cw - si * sw; si = ns;
    }
    const double L = c->fs / st->fsc;
    uint8_t *out = r->field + (size_t)row * c->w * 3;
#define PFX(arr, x) ({ double xx = (x) - (double)i0; int q = (int)xx; double f = xx - q; (arr)[q] + ((arr)[q + 1] - (arr)[q]) * f; })
    for (int k = 0; k < c->w; k++) {
        const double x = p0 + (k + 0.5) * alen / c->w;
        const double Y = (PFX(r->pre, x + L / 2) - PFX(r->pre, x - L / 2)) / L / 0.7;
        double U = 0, V = 0;
        if (color) {
            U = (PFX(r->pu, x + L) - PFX(r->pu, x - L)) / L / 0.7 / r->gc;
            V = vs * (PFX(r->pv, x + L) - PFX(r->pv, x - L)) / L / 0.7 / r->gc;
        }
        const double R = Y + V / 0.877, B = Y + U / 0.492, Gc = (Y - 0.299 * R - 0.114 * B) / 0.587;
        const double rgb[3] = {R, Gc, B};
        for (int q = 0; q < 3; q++) {
            double v = rgb[q] < 0 ? 0 : rgb[q] > 1 ? 1 : rgb[q];
            out[3 * k + q] = (uint8_t)lrint(v * 255.0);
        }
    }
#undef PFX
    r->field_rows_done++;
}

static void on_hsync(Rx *r, double t_fall) {
    const Std *st = r->st;
    const double usx = r->c->fs * 1e-6;
    const double tipm = mean_range(r, t_fall + 1.0 * usx, t_fall + 3.5 * usx);
    const double blm = mean_range(r, t_fall + (st->burst_start_us + st->burst_us + 0.3) * usx, t_fall + (st->act_start_us - 0.3) * usx);
    if (!r->locked) { r->tip = tipm; r->blank = blm; r->locked = 1; }
    else { r->tip += 0.2 * (tipm - r->tip); r->blank += 0.2 * (blm - r->blank); }
    if (r->blank - r->tip > 0) r->hs = r->blank - r->tip;
    r->last_event = t_fall;
    r->retry = 0;
    if (!r->have_b0) return;
    const double dt = (t_fall - r->t_b0) / (st->line_us * usx / 2);
    const double rd = round(dt);
    if (fabs(dt - rd) > 0.3) return;
    const int s = (int)rd + st->pre_eq, first = st->pre_eq + st->broad + st->post_eq;
    if (s < first || ((s - first) & 1)) return;
    const int j = (s - first) / 2;
    if (j < st->j0 || j >= st->j0 + st->rows) return;
    decode_line(r, t_fall, j - st->j0);
}

static void on_pulse(Rx *r, double t_fall, double width_us) {
    const Std *st = r->st;
    if (width_us > 3.0 * st->hsync_us) {
        if (r->broad_run == 0) {
            if (r->have_b0) finish_field(r);
            r->t_b0 = t_fall;
            r->have_b0 = 1;
        }
        r->broad_run++;
    } else if (width_us > 0.7 * st->hsync_us && width_us < 1.5 * st->hsync_us) {
        r->broad_run = 0;
        on_hsync(r, t_fall);
    }
}

static void rx_detect(Rx *r) {
    const double usx = r->c->fs * 1e-6;
    const double line = r->st->line_us * usx;
    while (r->m + r->margin < r->n) {
        const uint64_t m = r->m++;
        if (m < 2) continue;
        double sm = 0;
        for (int k = 0; k < r->sm_n; k++) sm += cget(r, m - 1 + k);
        sm /= r->sm_n;
        if (!r->bootstrapped) {
            if (r->boot_n++ == 0 || sm < r->tip) r->tip = sm;
            if (r->boot_n >= (1u << 16)) { r->bootstrapped = 1; r->hs = r->hs0; r->last_event = (double)m; r->prev_sm = sm; }
            continue;
        }
        const double slice = r->tip + 0.5 * r->hs;
        if (!r->low) {
            if (sm < slice) {
                const double d = r->prev_sm - sm;
                r->low = 1;
                r->t_fall = (double)(m - 1) + (d > 0 ? (r->prev_sm - slice) / d : 0);
            }
        } else if (sm > slice + 0.08 * r->hs) {
            const double d = sm - r->prev_sm;
            const double t_rise = (double)(m - 1) + (d > 0 ? (slice - r->prev_sm) / d : 0);
            r->low = 0;
            on_pulse(r, r->t_fall, (t_rise - r->t_fall) / usx);
        } else if ((double)m - r->t_fall > 45 * usx)
            r->low = 0;
        r->prev_sm = sm;
        if ((double)m - r->last_event > 3 * line) {
            // no sync for three lines: look for the sync tip again, with another guess of its height
            static const double tries[] = {1.0, 0.6, 1.6, 0.4, 2.5};
            double mn = 1e30;
            for (uint64_t i = m - (uint64_t)(3 * line); i < m; i++) mn = fmin(mn, cget(r, i));
            r->tip = mn + 0.1 * r->hs0;
            r->hs = r->hs0 * tries[r->retry++ % 5];
            r->locked = 0;
            r->last_event = (double)m;
        }
    }
}

static void rx_audio(Rx *r) {
    if (!r->aout) return;
    const Cfg *c = r->c;
    const double step = c->fs / ABLK / 48000.0;
    while (r->an + ABLK <= r->n) {
        const float *x = r->ring + (r->an & RING_MASK);
        float re = 0, im = 0;
        for (int i = 0; i < ABLK; i++) { re += x[i] * r->atab_c[i]; im += x[i] * r->atab_s[i]; }
        const double ph = fmod(r->a_w * (double)r->an, TWO_PI);
        const float pc = (float)cos(ph), ps = (float)sin(ph);
        const float zr = re * pc + im * ps, zi = im * pc - re * ps;   // times exp(-j ph): the block's mixer started at phase ph
        const float cr = zi * r->pzr - zr * r->pzi, dt = zr * r->pzr + zi * r->pzi;
        r->pzr = zr; r->pzi = zi;
        r->an += ABLK;
        float a = atan2f(cr, dt) * (float)(c->fs / ABLK / TWO_PI / c->adev);
        a = fmaxf(-1.5f, fminf(1.5f, a));
        r->lp1 += 0.35f * (a - r->lp1);
        r->lp2 += 0.35f * (r->lp1 - r->lp2);
        double pos = r->apos;
        while (pos < 1.0) {
            float v = r->alast + (r->lp2 - r->alast) * (float)pos;
            int16_t s = (int16_t)lrintf(fmaxf(-1.f, fminf(1.f, v)) * 30000.f);
            fwrite(&s, 2, 1, r->aout);
            pos += step;
        }
        r->apos = pos - 1.0;
        r->alast = r->lp2;
    }
    fflush(r->aout);
}

/* atan2 to about 1e-4 rad; branch-free so that GCC vectorises the discriminator loop (a sample can turn by more than 1 rad at 4 MHz deviation) */
static inline float fast_atan2(float y, float x) {
    const float ax = fabsf(x), ay = fabsf(y);
    const float a = fminf(ax, ay) / (fmaxf(ax, ay) + 1e-20f), s = a * a;
    float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
    r = ay > ax ? 1.57079637f - r : r;
    r = x < 0 ? 3.14159274f - r : r;
    return y < 0 ? -r : r;
}

static void rx_feed(Rx *r, const float *d, size_t n) {
    for (size_t i = 0; i < n; i++) r->ring[(r->n + i) & RING_MASK] = d[i];
    r->n += n;
    rx_detect(r);
    rx_audio(r);
}

static int run_rx(Cfg *c) {
    const Std *st = c->st;
    Rx *r = calloc(1, sizeof *r);
    r->c = c; r->st = st;
    r->ring = calloc(RING_N, sizeof(float));
    r->margin = (uint64_t)ceil(80e-6 * c->fs);
    r->hs0 = 0.3 * c->dev * TWO_PI / c->fs;
    {
        const double w0 = TWO_PI * c->asub / c->fs, pr = 0.92, wc = TWO_PI * st->fsc / c->fs;
        const double g = (1 - 2 * pr * cos(w0) + pr * pr) / (2 - 2 * cos(w0));
        r->nb[0] = g; r->nb[1] = -2 * g * cos(w0); r->nb[2] = g;
        r->na[0] = -2 * pr * cos(w0); r->na[1] = pr * pr;
        const double complex z1 = cexp(-_Complex_I * wc), z2 = z1 * z1;
        const double complex h = (r->nb[0] + r->nb[1] * z1 + r->nb[2] * z2) / (1 + r->na[0] * z1 + r->na[1] * z2);
        r->gc = cabs(h);
        r->gph = carg(h);
    }
    {
        double best = 1e9;
        for (int k = 1; k <= 4; k++) {
            const double x = k * c->fs / c->asub, e = fabs(x - round(x));
            if (e < best - 1e-9) { best = e; r->sm_n = (int)round(x); }
        }
    }
    const size_t fb = (size_t)c->w * st->rows * 3;
    r->field = calloc(1, fb);
    r->frame = calloc(1, fb * 2);
    r->vout = c->video && strcmp(c->video, "-") ? fopen(c->video, "wb") : stdout;
    if (!r->vout) { perror(c->video); return 1; }
    if (c->audio) {
        r->aout = strcmp(c->audio, "-") ? fopen(c->audio, "wb") : stderr;
        if (!r->aout) { perror(c->audio); return 1; }
        r->atab_c = malloc(ABLK * sizeof(float)); r->atab_s = malloc(ABLK * sizeof(float));
        r->a_w = TWO_PI * c->asub / c->fs;
        for (int i = 0; i < ABLK; i++) {
            const double h = 0.5 - 0.5 * cos(TWO_PI * (i + 0.5) / ABLK);
            r->atab_c[i] = (float)(h * cos(r->a_w * i));
            r->atab_s[i] = (float)(-h * sin(r->a_w * i));
        }
    }
    const size_t blk = 1 << 16;
    float *di = malloc(blk * sizeof(float)), *dq = malloc(blk * sizeof(float)), *d = malloc(blk * sizeof(float));
    int16_t *raw = NULL;
    FILE *fp = NULL;
#ifdef FMATV_IIO
    Radio radio;
    int use_radio = 0;
#endif
    if (c->file) {
        fp = strcmp(c->file, "-") ? fopen(c->file, "rb") : stdin;
        if (!fp) { perror(c->file); return 1; }
        raw = malloc(blk * 4);
    } else {
#ifdef FMATV_IIO
        if (radio_open(&radio, c, 0) < 0) return 1;
        use_radio = 1;
#else
        fprintf(stderr, "this build has no libiio: use -i FILE\n");
        return 1;
#endif
    }
    fprintf(stderr, "fmatv rx: %s, %.3f Msps, %.3f MHz, %dx%d %s\n", st->name, c->fs / 1e6, c->freq / 1e6, c->w, c->h, c->gray ? "gray8" : "rgb24");
    float pi = 0, pq = 0;
    const float inv = c->file ? 1.0f / 32768.0f : 1.0f / 2048.0f;
    while (!g_stop) {
        size_t got = 0;
        const int16_t *src = raw;
        if (fp) {
            got = fread(raw, 4, blk, fp);
        }
#ifdef FMATV_IIO
        else {
            ssize_t k = iio_buffer_refill(radio.buf);
            if (k < 0) { fprintf(stderr, "iio: refill failed (%d)\n", (int)k); break; }
            got = (size_t)k / 4;
            src = (const int16_t *)iio_buffer_start(radio.buf);
        }
#endif
        if (!got) break;
        for (size_t o = 0; o < got; o += blk) {
            const size_t k = got - o < blk ? got - o : blk;
            for (size_t i = 0; i < k; i++) { di[i] = src[2 * (o + i)] * inv; dq[i] = src[2 * (o + i) + 1] * inv; }
            for (size_t i = 0; i < k; i++) {
                d[i] = fast_atan2(dq[i] * pi - di[i] * pq, di[i] * pi + dq[i] * pq);
                pi = di[i]; pq = dq[i];
            }
            rx_feed(r, d, k);
        }
    }
    if (r->have_b0) finish_field(r);
    fprintf(stderr, "fmatv rx: %lld fields, %ld pictures\n", r->fields_total, r->frames_out);
#ifdef FMATV_IIO
    if (use_radio) radio_close(&radio);
#endif
    return 0;
}

/* ------------------------------------------------------------------------------------------------------------------ */

static void usage(const char *p) {
    fprintf(stderr,
            "fmatv " VERSION " - analogue FM-TV (FM ATV) transmitter / receiver\n\n"
            "usage: %s tx|rx [options]\n\n"
            "common:\n"
            "  -s, --std pal|ntsc       TV standard (default pal: 625/50; ntsc: 525/60)\n"
            "  -f, --freq HZ            RF frequency (default 1255e6)\n"
            "  -r, --rate HZ            sample rate (default 20e6; the FM-TV signal is about 17-20 MHz wide)\n"
            "  -b, --bw HZ              analogue filter bandwidth (default 0.9 x rate)\n"
            "  -u, --uri URI            IIO context (default: local, e.g. ip:192.168.2.1)\n"
            "  -d, --dev HZ             video deviation, peak to peak for 1 V of composite (default 8e6)\n"
            "      --asub HZ            audio sub-carrier (default 6.0e6 pal, 4.5e6 ntsc)\n"
            "      --adev HZ            audio deviation (default 50e3)\n"
            "      --size WxH           raw picture size (default 640x480)\n"
            "      --gray               raw pictures are gray8 instead of rgb24\n"
            "tx:\n"
            "  -v, --video FILE|-       raw frames in; default is a colour bar test pattern\n"
            "  -a, --audio PATH         s16le 48 kHz mono file or FIFO; or --tone HZ for a test tone\n"
            "  -o, --out FILE|-         write cs16 IQ instead of transmitting\n"
            "  -g, --gain DB            TX attenuation, -89.75..0 (default -10)\n"
            "      --level X            IQ amplitude of the cs16 output, 0..1 (default 0.7)\n"
            "      --alevel X           audio sub-carrier level, fraction of 1 V (default 0.1)\n"
            "      --fields N           stop after N fields\n"
            "rx:\n"
            "  -i, --in FILE|-          read cs16 IQ instead of the radio\n"
            "  -v, --video FILE|-       raw frames out (default stdout)\n"
            "  -a, --audio PATH         s16le 48 kHz mono out ('-' = stderr)\n"
            "  -g, --gain DB            RX gain (default: slow attack AGC)\n"
            "      --fields-out         output one picture per field instead of woven frames\n"
            "      --swap               swap the field order of woven frames\n",
            p);
}

int main(int argc, char **argv) {
    Cfg c = {.st = &STD_PAL, .fs = 20e6, .freq = 1255e6, .dev = 8e6, .adev = 50e3, .alevel = 0.1, .level = 0.7, .gain = 1e9, .w = 640, .h = 480};
    double asub = -1;
    enum { O_ASUB = 256, O_ADEV, O_SIZE, O_GRAY, O_TONE, O_LEVEL, O_ALEVEL, O_FIELDS, O_FIELDS_OUT, O_SWAP };
    static const struct option lo[] = {{"std", 1, 0, 's'}, {"freq", 1, 0, 'f'}, {"rate", 1, 0, 'r'}, {"bw", 1, 0, 'b'}, {"uri", 1, 0, 'u'}, {"dev", 1, 0, 'd'},
                                       {"asub", 1, 0, O_ASUB}, {"adev", 1, 0, O_ADEV}, {"size", 1, 0, O_SIZE}, {"gray", 0, 0, O_GRAY}, {"video", 1, 0, 'v'},
                                       {"audio", 1, 0, 'a'}, {"tone", 1, 0, O_TONE}, {"out", 1, 0, 'o'}, {"in", 1, 0, 'i'}, {"gain", 1, 0, 'g'},
                                       {"level", 1, 0, O_LEVEL}, {"alevel", 1, 0, O_ALEVEL}, {"fields", 1, 0, O_FIELDS}, {"fields-out", 0, 0, O_FIELDS_OUT},
                                       {"swap", 0, 0, O_SWAP}, {"help", 0, 0, 'h'}, {0, 0, 0, 0}};
    if (argc < 2 || (strcmp(argv[1], "tx") && strcmp(argv[1], "rx"))) { usage(argv[0]); return 2; }
    const int tx = !strcmp(argv[1], "tx");
    argv[1] = argv[0]; argv++; argc--;
    int o;
    while ((o = getopt_long(argc, argv, "s:f:r:b:u:d:v:a:o:i:g:h", lo, NULL)) != -1) {
        switch (o) {
        case 's': c.st = !strcmp(optarg, "ntsc") ? &STD_NTSC : !strcmp(optarg, "pal") ? &STD_PAL : NULL;
                  if (!c.st) { fprintf(stderr, "unknown standard %s\n", optarg); return 2; }
                  break;
        case 'f': c.freq = atof(optarg); break;
        case 'r': c.fs = atof(optarg); break;
        case 'b': c.bw = atof(optarg); break;
        case 'u': c.uri = optarg; break;
        case 'd': c.dev = atof(optarg); break;
        case 'v': c.video = optarg; break;
        case 'a': c.audio = optarg; break;
        case 'o': case 'i': c.file = optarg; break;
        case 'g': c.gain = atof(optarg); break;
        case O_ASUB: asub = atof(optarg); break;
        case O_ADEV: c.adev = atof(optarg); break;
        case O_SIZE: if (sscanf(optarg, "%dx%d", &c.w, &c.h) != 2 || c.w < 16 || c.h < 16) { fprintf(stderr, "bad --size\n"); return 2; } break;
        case O_GRAY: c.gray = 1; break;
        case O_TONE: c.tone = atof(optarg); break;
        case O_LEVEL: c.level = atof(optarg); break;
        case O_ALEVEL: c.alevel = atof(optarg); break;
        case O_FIELDS: c.max_fields = atol(optarg); break;
        case O_FIELDS_OUT: c.noweave = 1; break;
        case O_SWAP: c.swap = 1; break;
        default: usage(argv[0]); return 2;
        }
    }
    c.asub = asub > 0 ? asub : c.st->asub;
    if (c.fs < 12e6 || c.fs > 61.44e6) { fprintf(stderr, "the sample rate must be 12 - 61.44 Msps\n"); return 2; }
    if (c.gain > 1e8) c.gain = tx ? -10 : -100;
    init_luts(c.level);
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    return tx ? run_tx(&c) : run_rx(&c);
}
