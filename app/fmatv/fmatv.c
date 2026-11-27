/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include "media.h"
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef FMATV_IIO
#include <iio.h>
#endif

#define TAU 6.283185307179586
#define AUDIO_RATE 48000
#define BLOCK 65536
#define LUT_SIZE 16384
#define RING_SIZE (1u << 18)
#define RING_MASK (RING_SIZE - 1)

typedef struct {
    const char *name;
    double line, burst_start, burst_length, active_start, active_length, chroma;
    int slots, equalize, first_row, rows, fps_num, fps_den, pal;
    double sound;
} Standard;

static const Standard standards[] = {
    {"ntsc", 1.0 / 15734.2657342657, 5.3e-6, 2.5e-6, 9.4e-6, 52e-6,
     3579545.454545, 525, 6, 11, 240, 30000, 1001, 0, 4.5e6},
    {"pal", 64e-6, 5.6e-6, 2.25e-6, 10.5e-6, 51.7e-6,
     4433618.75, 625, 5, 17, 288, 25, 1, 1, 6e6}
};

typedef struct {
    const Standard *standard;
    const char *stream, *iq, *uri;
    double rate, frequency, deviation, sound, audio_dev, gain, bandwidth;
    double audio_level, emphasis;
    int width, height, tx, frames, polarity, bitrate;
    double tone;
} Config;

static volatile sig_atomic_t stopped;
static float sine[LUT_SIZE];
static int16_t oscillator[LUT_SIZE][2];
static void stop_handler(int sig) { (void)sig; stopped = 1; }

static void *allocate(size_t n, size_t size) {
    void *p = calloc(n, size);
    if (!p) { fprintf(stderr, "fmatv: out of memory\n"); exit(1); }
    return p;
}

static float sinphase(uint32_t phase) { return sine[phase >> 18]; }
static float cosphase(uint32_t phase) { return sinphase(phase + 0x40000000u); }
static uint32_t increment(double turns) {
    return (uint32_t)(int64_t)llround(turns * 4294967296.0);
}

static inline float atan_unit(float x) {
    float x2 = x*x;
    return x*(0.9998660f + x2*(-0.3302995f + x2*(0.1801410f +
           x2*(-0.0851330f + x2*0.0208351f))));
}

static inline float atan2_fast(float y, float x) {
    float ax = fabsf(x), ay = fabsf(y), high = fmaxf(ax, ay);
    if (high < 1e-20f) return 0;
    float angle = atan_unit(fminf(ax, ay)/high);
    if (ay > ax) angle = 1.57079632679f-angle;
    if (x < 0) angle = 3.14159265359f-angle;
    return copysignf(angle, y);
}

typedef struct {
    FILE *file;
    int tx, active;
    int16_t *samples;
    size_t used;
#ifdef FMATV_IIO
    struct iio_context *ctx;
    struct iio_device *device;
    struct iio_channel *i, *q, *lo;
    struct iio_buffer *buffer;
    int bits, shift;
#endif
} IO;

#ifdef FMATV_IIO
static int attribute(struct iio_channel *ch, const char *name, long long value) {
    int rc = iio_channel_attr_write_longlong(ch, name, value);
    if (rc < 0) {
        fprintf(stderr, "fmatv iio: %s=%lld: %s\n", name, value, strerror(-rc));
        return -1;
    }
    return 0;
}
#endif

static int io_close(IO *io) {
    int rc = 0;
#ifdef FMATV_IIO
    /* Mute before releasing DMA, including on every error path. */
    if (io->tx && io->lo && attribute(io->lo, "powerdown", 1) < 0) rc = -1;
    if (io->buffer) iio_buffer_destroy(io->buffer);
    if (io->ctx) iio_context_destroy(io->ctx);
#endif
    if (io->file && fclose(io->file)) { perror("fmatv: close IQ"); rc = -1; }
    free(io->samples);
    return rc;
}

static int io_open(IO *io, const Config *c) {
    io->tx = c->tx;
    io->samples = allocate(BLOCK * 2, sizeof(int16_t));
    if (c->iq) {
        io->file = fopen(c->iq, c->tx ? "wb" : "rb");
        if (!io->file) { perror(c->iq); return -1; }
        return 0;
    }
#ifdef FMATV_IIO
    io->ctx = c->uri ? iio_create_context_from_uri(c->uri) : iio_create_default_context();
    if (!io->ctx) { fprintf(stderr, "fmatv iio: cannot open context\n"); return -1; }
    iio_context_set_timeout(io->ctx, 2000);
    struct iio_device *phy = iio_context_find_device(io->ctx, "ad9361-phy");
    io->device = iio_context_find_device(io->ctx, c->tx ? "cf-ad9361-dds-core-lpc" : "cf-ad9361-lpc");
    if (!phy || !io->device) { fprintf(stderr, "fmatv iio: AD936x devices missing\n"); return -1; }
    struct iio_channel *cfg = iio_device_find_channel(phy, "voltage0", c->tx);
    struct iio_channel *rx = iio_device_find_channel(phy, "voltage0", false);
    struct iio_channel *tx = iio_device_find_channel(phy, "voltage0", true);
    io->lo = iio_device_find_channel(phy, c->tx ? "altvoltage1" : "altvoltage0", true);
    if (!cfg || !rx || !tx || !io->lo) {
        fprintf(stderr, "fmatv iio: RF configuration channels missing\n"); return -1;
    }
    if (c->tx && attribute(io->lo, "powerdown", 1) < 0) return -1;
    int rc = iio_device_attr_write(phy, "ensm_mode", "fdd");
    if (rc < 0) { fprintf(stderr, "fmatv iio: FDD mode: %s\n", strerror(-rc)); return -1; }
    if (attribute(rx, "filter_fir_en", 0) < 0 || attribute(tx, "filter_fir_en", 0) < 0 ||
        attribute(cfg, "sampling_frequency", llround(c->rate)) < 0 ||
        attribute(cfg, "rf_bandwidth", llround(c->bandwidth)) < 0 ||
        attribute(io->lo, "frequency", llround(c->frequency)) < 0) return -1;
    if (!c->tx) {
        rc = iio_channel_attr_write(cfg, "gain_control_mode",
                                    isnan(c->gain) ? "slow_attack" : "manual");
        if (rc < 0) { fprintf(stderr, "fmatv iio: gain mode: %s\n", strerror(-rc)); return -1; }
    }
    if (!isnan(c->gain)) {
        rc = iio_channel_attr_write_double(cfg, "hardwaregain", c->gain);
        if (rc < 0) { fprintf(stderr, "fmatv iio: gain: %s\n", strerror(-rc)); return -1; }
    }
    /* Disable every scan channel before choosing RX1/TX1: other apps may
       have left a second receiver or an 8-bit scan format enabled. */
    for (unsigned k = 0; k < iio_device_get_channels_count(io->device); k++) {
        struct iio_channel *ch = iio_device_get_channel(io->device, k);
        if (iio_channel_is_scan_element(ch)) iio_channel_disable(ch);
    }
    io->i = iio_device_find_channel(io->device, "voltage0", c->tx);
    io->q = iio_device_find_channel(io->device, "voltage1", c->tx);
    if (!io->i || !io->q) { fprintf(stderr, "fmatv iio: IQ channels missing\n"); return -1; }
    const struct iio_data_format *fi = iio_channel_get_data_format(io->i);
    const struct iio_data_format *fq = iio_channel_get_data_format(io->q);
    if (fi->length != 16 || fq->length != 16 || !fi->is_signed || !fq->is_signed ||
        fi->is_be || fq->is_be || fi->repeat > 1 || fq->repeat > 1 ||
        fi->bits != fq->bits || fi->shift != fq->shift || fi->bits < 12) {
        fprintf(stderr, "fmatv iio: select signed little-endian 16-bit IQ scan channels first\n");
        return -1;
    }
    io->bits = fi->bits; io->shift = fi->shift;
    iio_channel_enable(io->i); iio_channel_enable(io->q);
    io->buffer = iio_device_create_buffer(io->device, BLOCK, false);
    if (!io->buffer) { fprintf(stderr, "fmatv iio: DMA buffer: %s\n", strerror(errno)); return -1; }
    if (!c->tx && attribute(io->lo, "powerdown", 0) < 0) return -1;
    return 0;
#else
    fprintf(stderr, "fmatv: built without libiio; specify --iq FILE\n");
    return -1;
#endif
}

static int io_flush(IO *io) {
    if (!io->used) return 0;
    if (io->file) {
        if (fwrite(io->samples, 4, io->used, io->file) != io->used) {
            perror("fmatv: write IQ"); return -1;
        }
    }
#ifdef FMATV_IIO
    else {
        ptrdiff_t step = iio_buffer_step(io->buffer);
        char *ip = iio_buffer_first(io->buffer, io->i);
        char *qp = iio_buffer_first(io->buffer, io->q);
        for (size_t k = 0; k < io->used; k++, ip += step, qp += step) {
            int16_t iv = (int16_t)((io->samples[2*k] >> (16 - io->bits)) * (1 << io->shift));
            int16_t qv = (int16_t)((io->samples[2*k+1] >> (16 - io->bits)) * (1 << io->shift));
            memcpy(ip, &iv, 2); memcpy(qp, &qv, 2);
        }
        if (!io->active) {
            if (attribute(io->lo, "powerdown", 0) < 0) return -1;
            io->active = 1;
        }
        ssize_t rc = iio_buffer_push_partial(io->buffer, io->used);
        if (rc < 0) { fprintf(stderr, "fmatv iio: push: %s\n", strerror((int)-rc)); return -1; }
        if ((size_t)rc != io->used * (size_t)step) {
            fprintf(stderr, "fmatv iio: incomplete DMA push\n"); return -1;
        }
    }
#endif
    io->used = 0;
    return 0;
}

static int io_sample(IO *io, uint32_t phase) {
    const int16_t *q = oscillator[phase >> 18];
    io->samples[2*io->used] = q[0]; io->samples[2*io->used+1] = q[1];
    return ++io->used == BLOCK ? io_flush(io) : 0;
}

static int io_read(IO *io) {
    if (io->file) {
        size_t bytes = fread(io->samples, 1, BLOCK * 4, io->file);
        if (ferror(io->file)) { perror("fmatv: read IQ"); return -1; }
        if (bytes % 4) { fprintf(stderr, "fmatv: truncated cs16 IQ sample\n"); return -1; }
        return (int)(bytes / 4);
    }
#ifdef FMATV_IIO
    ssize_t bytes = iio_buffer_refill(io->buffer);
    if (bytes < 0) { fprintf(stderr, "fmatv iio: refill: %s\n", strerror((int)-bytes)); return -1; }
    ptrdiff_t step = iio_buffer_step(io->buffer);
    size_t count = (size_t)bytes / step;
    if (count > BLOCK) { fprintf(stderr, "fmatv iio: oversized DMA buffer\n"); return -1; }
    const char *ip = iio_buffer_first(io->buffer, io->i);
    const char *qp = iio_buffer_first(io->buffer, io->q);
    for (size_t k = 0; k < count; k++, ip += step, qp += step) {
        memcpy(io->samples + 2*k, ip, 2); memcpy(io->samples + 2*k+1, qp, 2);
    }
    return (int)count;
#else
    return -1;
#endif
}

static void pattern(uint8_t *rgb, int width, int height) {
    static const uint8_t bars[8][3] = {
        {191,191,191}, {191,191,0}, {0,191,191}, {0,191,0},
        {191,0,191}, {191,0,0}, {0,0,191}, {0,0,0}
    };
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++)
            memcpy(rgb + 3*((size_t)y*width+x), bars[x*8/width], 3);
}

static void pulse(float *line, int length, int width, double rate) {
    int ramp = (int)fmax(1, rate * 0.2e-6);
    if (width > length) width = length;
    for (int k = 0; k < width; k++) {
        float weight = fminf(1, fminf((k+0.5f)/ramp, (width-k-0.5f)/ramp));
        line[k] = -0.3f * weight;
    }
}

static void video_line(const Config *c, const uint8_t *rgb, float *line, int length,
                       int row, int field, int vsign, uint32_t phase, uint32_t delta) {
    const Standard *s = c->standard;
    memset(line, 0, length * sizeof *line);
    pulse(line, length, (int)llround(4.7e-6*c->rate), c->rate);
    int begin = (int)llround(s->burst_start*c->rate);
    int end = (int)llround((s->burst_start+s->burst_length)*c->rate);
    uint32_t burst = increment(0.5 - (s->pal ? vsign/8.0 : 0));
    for (int k = begin; k < end; k++)
        line[k] = 0.15f*sinphase(phase + delta*(uint32_t)k + burst);
    if (row < 0) return;
    int y = (row*2+field)*c->height/(s->rows*2);
    const uint8_t *src = rgb + (size_t)y*c->width*3;
    begin = (int)llround(s->active_start*c->rate);
    end = (int)llround((s->active_start+s->active_length)*c->rate);
    for (int k = begin; k < end && k < length; k++) {
        int x = (k-begin)*c->width/(end-begin);
        float red = src[3*x]/255.f, green = src[3*x+1]/255.f, blue = src[3*x+2]/255.f;
        float luma = 0.299f*red + 0.587f*green + 0.114f*blue;
        float u = 0.492f*(blue-luma), v = 0.877f*(red-luma);
        uint32_t p = phase + delta*(uint32_t)k;
        line[k] = 0.7f*(luma+u*sinphase(p)+v*vsign*cosphase(p));
    }
}

static int audio_count(const Standard *s, int64_t frame) {
    return (int)(llround((frame+1)*48000.0*s->fps_den/s->fps_num) -
                 llround(frame*48000.0*s->fps_den/s->fps_num));
}

static int transmit(const Config *c, IO *io, Media *media) {
    const Standard *s = c->standard;
    uint8_t *rgb = allocate((size_t)c->width*c->height, 3);
    float *audio = allocate(2000, sizeof *audio);
    int line_size = (int)ceil(s->line*c->rate)+4;
    float *line = allocate(line_size, sizeof *line);
    pattern(rgb, c->width, c->height);
    uint32_t chroma = 0, sound = 0, fm = 0, cd = increment(s->chroma/c->rate);
    uint32_t ad = increment(c->sound/c->rate);
    double half = s->line*c->rate/2, previous_audio = 0, previous_emphasis = 0;
    int first = s->equalize*3, vsign = 1, rc = 0;
    int64_t slot = 0, generated = 0;
    for (int64_t frame = 0; !stopped && (!c->frames || frame < c->frames); frame++) {
        int ac = audio_count(s, frame);
        if (media) {
            int status = media_read(media, rgb, audio, ac);
            if (status <= 0) { rc = status < 0 ? -1 : 0; break; }
        } else {
            for (int k = 0; k < ac; k++) audio[k] = (float)(0.5*sin(TAU*c->tone*(frame*48000.0*s->fps_den/s->fps_num+k)/AUDIO_RATE));
        }
        for (int k = 0; k < ac; k++) {
            double value = audio[k];
            /* Matched, configurable single-pole pre/de-emphasis; zero is flat. */
            if (c->emphasis > 0) {
                double alpha = 1-exp(-1.0/(AUDIO_RATE*c->emphasis));
                double emphasized = (value-(1-alpha)*previous_audio)/alpha;
                previous_audio = value;
                previous_emphasis += 0.8*(emphasized-previous_emphasis);
                value = previous_emphasis;
            }
            audio[k] = (float)fmax(-1, fmin(1, value));
        }
        int64_t frame_start = llround(slot*half);
        for (int field = 0; field < 2 && !stopped; field++) {
            int offset = 0;
            for (int j = 0; j < s->slots; j++, slot++) {
                int64_t start = llround(slot*half);
                int n = (int)(llround((slot+1)*half)-start);
                const float *source = line;
                if (j < first) {
                    memset(line, 0, n*sizeof *line);
                    double width = j >= s->equalize && j < s->equalize*2 ? s->line/2-4.7e-6 : 2.35e-6;
                    pulse(line, n, (int)llround(width*c->rate), c->rate);
                } else if (!((j-first)&1)) {
                    int row = (j-first)/2-s->first_row;
                    int full = (int)(llround((slot+2)*half)-start);
                    vsign = s->pal ? -vsign : 1;
                    video_line(c, rgb, line, full, row >= 0 && row < s->rows ? row : -1,
                               field, vsign, chroma, cd);
                    offset = n;
                } else source = line+offset;
                for (int k = 0; k < n; k++) {
                    double pos = (start+k-frame_start)*48000.0/c->rate;
                    int a = (int)pos;
                    if (a >= ac) a = ac-1;
                    int next = a+1 < ac ? a+1 : a;
                    float value = audio[a] + (audio[next]-audio[a])*(float)(pos-a);
                    sound += ad + increment(c->audio_dev*value/c->rate);
                    float composite = source[k] + (float)c->audio_level*sinphase(sound);
                    fm += increment(c->polarity*c->deviation*(composite-0.2)/c->rate);
                    if (io_sample(io, fm) < 0) { rc = -1; goto done; }
                    chroma += cd;
                }
            }
        }
        generated++;
    }
done:
    if (rc == 0 && !stopped && io_flush(io) < 0) rc = -1;
    fprintf(stderr, "fmatv tx: %lld frames\n", (long long)generated);
    free(rgb); free(audio); free(line);
    return rc;
}

typedef struct {
    const Config *c;
    float *ring;
    uint8_t *rgb;
    double tip, blank, height, fall, last, broad, previous;
    int low, locked, broad_run, have_field, field, boot;
    uint64_t read, total;
    int rows;
} VideoRx;

static float get_sample(const VideoRx *v, int64_t index) { return v->ring[(uint64_t)index & RING_MASK]; }

static double average(const VideoRx *v, double start, double end) {
    int64_t a = (int64_t)ceil(start), b = (int64_t)floor(end);
    double sum = 0;
    for (int64_t k = a; k <= b; k++) sum += get_sample(v, k);
    return sum/(b-a+1);
}

static void decode_line(VideoRx *v, double fall, int row, int field) {
    const Config *c = v->c; const Standard *s = c->standard;
    double scale = 0.3/v->height, w = TAU*s->chroma/c->rate;
    int64_t base = (int64_t)floor(fall);
    int64_t start = (int64_t)ceil(fall+s->burst_start*c->rate);
    int64_t end = (int64_t)floor(fall+(s->burst_start+s->burst_length)*c->rate);
    double re = 0, im = 0;
    for (int64_t k = start; k <= end; k++) {
        double value = (get_sample(v, k)-v->blank)*scale;
        re += value*sin(w*(k-base)); im += value*cos(w*(k-base));
    }
    int color = 2*hypot(re, im)/(end-start+1) > 0.04;
    double angle = atan2(im, re);
    /* PAL reverses V on successive scan lines; the burst phase by itself
       cannot identify the sign because the continuous subcarrier advances
       by 283.75 cycles per line. */
    double vsign = s->pal ? (((row+s->first_row+field)&1) ? -1 : 1) : 1;
    double ref = angle-TAU/2 + (s->pal ? vsign*TAU/8 : 0);
    int y = (2*row+v->field)*c->height/(2*s->rows);
    int yend = (2*row+v->field+1)*c->height/(2*s->rows);
    if (yend <= y || y >= c->height) return;
    double period = c->rate/s->chroma;
    double cw = cos(w), sw = sin(w);
    double weight_step = TAU/(2*period);
    double weight_cw = cos(weight_step), weight_sw = sin(weight_step);
    for (int x = 0; x < c->width; x++) {
        double center = fall+s->active_start*c->rate+(x+0.5)*s->active_length*c->rate/c->width;
        double luma = 0, u = 0, vv = 0;
        int64_t a = (int64_t)ceil(center-period), b = (int64_t)floor(center+period);
        double weights = 0;
        double carrier_phase = w*(a-base)+ref;
        double si = sin(carrier_phase), co = cos(carrier_phase);
        double weight_phase = TAU*(a-center)/(2*period);
        double wsi = sin(weight_phase), wco = cos(weight_phase);
        for (int64_t k = a; k <= b; k++) {
            double weight = 0.5+0.5*wco;
            double sample = (get_sample(v, k)-v->blank)*scale/0.7;
            luma += sample*weight; weights += weight;
            u += sample*si*weight;
            vv += sample*co*weight;
            double next = si*cw+co*sw; co = co*cw-si*sw; si = next;
            next = wsi*weight_cw+wco*weight_sw;
            wco = wco*weight_cw-wsi*weight_sw; wsi = next;
        }
        luma /= weights;
        u = color ? 2*u/weights : 0; vv = color ? vsign*2*vv/weights : 0;
        double red = luma+vv/0.877, blue = luma+u/0.492;
        double channels[] = {red, (luma-0.299*red-0.114*blue)/0.587, blue};
        for (int yy = y; yy < yend && yy < c->height; yy++)
            for (int q = 0; q < 3; q++)
                v->rgb[3*((size_t)yy*c->width+x)+q] = (uint8_t)lrint(255*fmax(0, fmin(1, channels[q])));
    }
    v->rows++;
}

static void sync_pulse(VideoRx *v, double fall, double width) {
    const Config *c = v->c; const Standard *s = c->standard;
    if (width > 15e-6) {
        if (!v->broad_run) {
            if (v->have_field) v->field ^= 1;
            v->broad = fall; v->have_field = 1;
        }
        v->broad_run++;
    } else if (width > 3.3e-6 && width < 6.5e-6) {
        v->broad_run = 0;
        double tip = average(v, fall+1e-6*c->rate, fall+3.5e-6*c->rate);
        double blank = average(v, fall+(s->burst_start+s->burst_length+0.3e-6)*c->rate,
                                   fall+(s->active_start-0.3e-6)*c->rate);
        if (!v->locked) { v->tip = tip; v->blank = blank; v->locked = 1; }
        else { v->tip += 0.2*(tip-v->tip); v->blank += 0.2*(blank-v->blank); }
        if (v->blank-v->tip > 0) v->height = v->blank-v->tip;
        v->last = fall;
        if (!v->have_field) return;
        double slot = (fall-v->broad)/(s->line*c->rate/2);
        int index = (int)llround(slot)+s->equalize;
        if (fabs(slot-round(slot)) > 0.3 || index < 3*s->equalize || ((index-3*s->equalize)&1)) return;
        int row = (index-3*s->equalize)/2-s->first_row;
        if (row >= 0 && row < s->rows) decode_line(v, fall, row, v->field);
    }
}

static void video_detect(VideoRx *v) {
    const Config *c = v->c;
    uint64_t margin = (uint64_t)ceil(80e-6*c->rate);
    while (v->read+margin < v->total) {
        uint64_t k = v->read++;
        if (k < 2) continue;
        double smooth = (get_sample(v, k-1)+get_sample(v, k)+get_sample(v, k+1)+get_sample(v, k+2))/4;
        if (v->boot < 65536) {
            if (!v->boot || smooth < v->tip) v->tip = smooth;
            v->boot++; v->previous = smooth; v->last = k;
            continue;
        }
        double threshold = v->tip+0.5*v->height;
        if (!v->low && smooth < threshold) {
            v->low = 1;
            double diff = v->previous-smooth;
            v->fall = k-1+(diff > 0 ? (v->previous-threshold)/diff : 0);
        } else if (v->low && smooth > threshold+0.08*v->height) {
            v->low = 0;
            double diff = smooth-v->previous;
            double rise = k-1+(diff > 0 ? (threshold-v->previous)/diff : 0);
            sync_pulse(v, v->fall, (rise-v->fall)/c->rate);
        } else if (v->low && k-v->fall > 45e-6*c->rate) v->low = 0;
        v->previous = smooth;
        if (k-v->last > 3*c->standard->line*c->rate) {
            double minimum = 1e30;
            uint64_t span = (uint64_t)(3*c->standard->line*c->rate);
            for (uint64_t i = k-span; i < k; i++) minimum = fmin(minimum, get_sample(v, i));
            v->tip = minimum; v->height = 0.3*c->deviation*TAU/c->rate;
            v->locked = 0; v->last = k;
        }
    }
}

static int receive(const Config *c, IO *io, Media *media) {
    const Standard *s = c->standard;
    VideoRx v = {.c = c, .height = 0.3*c->deviation*TAU/c->rate};
    v.ring = allocate(RING_SIZE, sizeof(float));
    v.rgb = allocate((size_t)c->width*c->height, 3);
    float *audio = allocate(2000, sizeof *audio);
    double interval = c->rate*s->fps_den/s->fps_num;
    uint32_t sound_phase = 0, sound_delta = increment(c->sound/c->rate);
    double zr = 0, zi = 0, oldr = 0, oldi = 0, lp1 = 0, lp2 = 0, emphasis = 0;
    double coeff = 1-exp(-TAU*100000/c->rate);
    double audio_alpha = 1-exp(-TAU*10000*64/c->rate);
    int ac = 0, rc = 0;
    int64_t frame = 0, output_samples = 0;
    double previous_i = 0, previous_q = 0;
    uint64_t next_frame = (uint64_t)llround(interval);
    uint64_t next_audio = (uint64_t)llround(c->rate/AUDIO_RATE);
    while (!stopped && (!c->frames || frame < c->frames)) {
        int count = io_read(io);
        if (count <= 0) { if (count < 0) rc = -1; break; }
        for (int k = 0; k < count; k++) {
            float iv = io->samples[2*k], qv = io->samples[2*k+1];
            float sample = c->polarity*atan2_fast(qv*(float)previous_i-iv*(float)previous_q,
                                                   iv*(float)previous_i+qv*(float)previous_q);
            previous_i = iv; previous_q = qv;
            uint64_t index = v.total;
            v.ring[index & RING_MASK] = sample; v.total++;
            if (c->sound > 0) {
                double mr = sample*cosphase(sound_phase), mi = -sample*sinphase(sound_phase);
                zr += coeff*(mr-zr); zi += coeff*(mi-zi);
                sound_phase += sound_delta;
            }
            /* Discriminate well above twice the sound deviation, then
               low-pass before the final 48 kHz decimation. */
            if (!(v.total & 63)) {
                double a = c->sound > 0 ? atan2(zi*oldr-zr*oldi, zr*oldr+zi*oldi)*c->rate/(64*TAU*c->audio_dev) : 0;
                oldr = zr; oldi = zi;
                lp1 += audio_alpha*(a-lp1); lp2 += audio_alpha*(lp1-lp2);
            }
            if (v.total >= next_audio) {
                double a;
                if (c->emphasis > 0) {
                    double ec = 1-exp(-1/(AUDIO_RATE*c->emphasis));
                    emphasis += ec*(lp2-emphasis); a = emphasis;
                } else a = lp2;
                if (ac >= 2000) { fprintf(stderr, "fmatv: audio clock overflow\n"); rc = -1; goto done; }
                audio[ac++] = (float)fmax(-1, fmin(1, a));
                next_audio = (uint64_t)llround(++output_samples*c->rate/AUDIO_RATE+c->rate/AUDIO_RATE);
            }
            if (v.total >= next_frame) {
                video_detect(&v);
                if (v.have_field && v.total-v.broad > 3*interval) {
                    memset(v.rgb, 0, (size_t)c->width*c->height*3);
                    v.have_field = 0;
                }
                if (media_write(media, v.rgb, audio, ac) < 0) { rc = -1; goto done; }
                ac = 0;
                next_frame = (uint64_t)llround(++frame*interval+interval);
                if (c->frames && frame >= c->frames) goto done;
            }
            /* Keep the sync detector less than a DMA block behind its ring. */
            if (!(v.total & 4095)) video_detect(&v);
        }
    }
done:
    fprintf(stderr, "fmatv rx: %lld frames, %d active lines decoded\n", (long long)frame, v.rows);
    free(v.ring); free(v.rgb); free(audio);
    return rc;
}

static double number(const char *arg) {
    char *end;
    errno = 0;
    double n = strtod(arg, &end);
    if (errno || end == arg || *end || !isfinite(n)) {
        fprintf(stderr, "fmatv: invalid numeric value: %s\n", arg); exit(2);
    }
    return n;
}

static void usage(void) {
    fprintf(stderr,
        "fmatv tx|rx [options]\n"
        "  --input URL       TX compressed MPEG-TS (UDP or file); absent = color bars\n"
        "  --output URL      RX multiplexed MPEG-2 video + MP2 audio MPEG-TS (required)\n"
        "  --std ntsc|pal    default ntsc (30000/1001 fps); pal = 25 fps\n"
        "  --freq Hz         default 1255e6; --rate Hz default 30.72e6\n"
        "  --dev Hz          sync-to-white frequency span per 1 V; default 8e6\n"
        "  --asub Hz         sound subcarrier; default 4.5e6 NTSC, 6e6 PAL; 0 = off\n"
        "  --adev Hz         sound peak deviation; default 50e3\n"
        "  --emphasis us     audio time constant; 0 (flat), 50 or 75; default 0\n"
        "  --polarity 1|-1   video modulation polarity; default 1\n"
        "  --size WxH        codec picture size, even, default 320x240\n"
        "  --bitrate bps     RX video bitrate; default 1000000\n"
        "  --gain dB         TX attenuation (default -30); RX default AGC\n"
        "  --bw Hz           RF filter bandwidth; default 0.9 x rate\n"
        "  --uri URI         libiio context; default local\n"
        "  --iq FILE         offline little-endian interleaved signed 16-bit IQ\n"
        "  --frames N        finite run for testing; default until EOF or signal\n"
        "  --tone Hz         TX test tone when no compressed input\n"
        "No service is started at boot. Stop competing IIO/DATV apps before use.\n");
}

int main(int argc, char **argv) {
    Config c = {.standard = standards, .rate = 30.72e6, .frequency = 1255e6,
                .deviation = 8e6, .sound = -1, .audio_dev = 50e3, .gain = NAN,
                .audio_level = 0.08, .width = 320, .height = 240, .polarity = 1,
                .bitrate = 1000000};
    if (argc == 2 && !strcmp(argv[1], "--help")) { usage(); return 0; }
    if (argc < 2 || (strcmp(argv[1], "tx") && strcmp(argv[1], "rx"))) { usage(); return 2; }
    c.tx = !strcmp(argv[1], "tx");
    enum { INPUT = 256, OUTPUT, STANDARD, FREQ, RATE, DEV, ASUB, ADEV, SIZE,
           BITRATE, GAIN, BW, URI, IQ, FRAMES, TONE, POLARITY, EMPHASIS };
    const struct option options[] = {
        {"input",1,0,INPUT}, {"output",1,0,OUTPUT}, {"std",1,0,STANDARD},
        {"freq",1,0,FREQ}, {"rate",1,0,RATE}, {"dev",1,0,DEV}, {"asub",1,0,ASUB},
        {"adev",1,0,ADEV}, {"size",1,0,SIZE}, {"bitrate",1,0,BITRATE},
        {"gain",1,0,GAIN}, {"bw",1,0,BW}, {"uri",1,0,URI}, {"iq",1,0,IQ},
        {"frames",1,0,FRAMES}, {"tone",1,0,TONE}, {"polarity",1,0,POLARITY},
        {"emphasis",1,0,EMPHASIS}, {"help",0,0,'h'}, {0,0,0,0}
    };
    optind = 2;
    int opt;
    while ((opt = getopt_long(argc, argv, "", options, NULL)) != -1) {
        switch (opt) {
        case INPUT: case OUTPUT:
            if ((opt == INPUT) != c.tx) { fprintf(stderr, "fmatv: input is TX-only, output is RX-only\n"); return 2; }
            c.stream = optarg; break;
        case STANDARD:
            if (!strcmp(optarg, "ntsc")) c.standard = standards;
            else if (!strcmp(optarg, "pal")) c.standard = standards+1;
            else { fprintf(stderr, "fmatv: standard must be ntsc or pal\n"); return 2; }
            break;
        case FREQ: c.frequency = number(optarg); break;
        case RATE: c.rate = number(optarg); break;
        case DEV: c.deviation = number(optarg); break;
        case ASUB:
            c.sound = number(optarg);
            if (c.sound < 0) { fprintf(stderr, "fmatv: subcarrier cannot be negative\n"); return 2; }
            break;
        case ADEV: c.audio_dev = number(optarg); break;
        case GAIN: c.gain = number(optarg); break;
        case BW: c.bandwidth = number(optarg); break;
        case URI: c.uri = optarg; break;
        case IQ: c.iq = optarg; break;
        case TONE: c.tone = number(optarg); break;
        case EMPHASIS: c.emphasis = number(optarg)*1e-6; break;
        case POLARITY: {
            double p = number(optarg);
            if (p != 1 && p != -1) { fprintf(stderr, "fmatv: polarity must be 1 or -1\n"); return 2; }
            c.polarity = (int)p; break;
        }
        case FRAMES: case BITRATE: {
            double n = number(optarg);
            if (n < 0 || n > 100000000 || floor(n) != n) {
                fprintf(stderr, "fmatv: invalid integer option\n"); return 2;
            }
            if (opt == FRAMES) c.frames = (int)n; else c.bitrate = (int)n;
            break;
        }
        case SIZE: {
            char tail;
            if (sscanf(optarg, "%dx%d%c", &c.width, &c.height, &tail) != 2) {
                fprintf(stderr, "fmatv: size must be WxH\n"); return 2;
            }
            break;
        }
        case 'h': usage(); return 0;
        default: usage(); return 2;
        }
    }
    if (optind != argc || (!c.tx && !c.stream)) { usage(); return 2; }
    if (c.sound < 0) c.sound = c.standard->sound;
    if (!c.bandwidth) c.bandwidth = c.rate*0.9;
    if (c.tx && isnan(c.gain)) c.gain = -30;
    if (c.width < 32 || c.width > 720 || (c.width & 1) ||
        c.height < 32 || c.height > c.standard->rows*2 || (c.height & 1) ||
        c.rate < 16e6 || c.rate > 61.44e6 || c.frequency < 70e6 || c.frequency > 6e9 ||
        c.deviation <= 0 || c.deviation*1.5 >= c.rate/2 ||
        c.sound < 0 || c.sound+c.audio_dev+15000 >= c.rate/2 ||
        c.audio_dev < 1000 || c.audio_dev > 100000 || c.tone < 0 || c.tone > 15000 ||
        c.bitrate < 100000 || c.bitrate > 10000000 ||
        c.bandwidth < 10e6 || c.bandwidth > 56e6 ||
        (c.emphasis != 0 && fabs(c.emphasis-50e-6) > 1e-12 && fabs(c.emphasis-75e-6) > 1e-12) ||
        (!isnan(c.gain) && (c.tx ? c.gain < -89.75 || c.gain > 0 : c.gain < 0 || c.gain > 73))) {
        fprintf(stderr, "fmatv: settings outside supported range or sample rate too low for deviation/subcarrier\n");
        return 2;
    }
    if (!c.sound) c.audio_level = 0;
    for (int k = 0; k < LUT_SIZE; k++) {
        sine[k] = (float)sin(TAU*k/LUT_SIZE);
        oscillator[k][0] = (int16_t)lrint(0.7*32767*cos(TAU*k/LUT_SIZE));
        oscillator[k][1] = (int16_t)lrint(0.7*32767*sin(TAU*k/LUT_SIZE));
    }
    struct sigaction sa = {.sa_handler = stop_handler};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL); sigaction(SIGTERM, &sa, NULL);
    fprintf(stderr, "fmatv %s: %s, %.3f MHz, %.2f MS/s, sound %.2f MHz (experimental; no IC-905 hardware validation)\n",
            c.tx ? "tx" : "rx", c.standard->name, c.frequency/1e6, c.rate/1e6, c.sound/1e6);
    Media *media = c.stream ? media_open(c.stream, c.tx, c.width, c.height,
                      c.standard->fps_num, c.standard->fps_den, c.bitrate, &stopped) : NULL;
    if (c.stream && !media) return 1;
    IO io = {0};
    int rc = io_open(&io, &c);
    if (rc == 0) rc = c.tx ? transmit(&c, &io, media) : receive(&c, &io, media);
    if (io_close(&io) < 0) rc = -1;
    if (media_close(media) < 0) rc = -1;
    return rc < 0 ? 1 : 0;
}
