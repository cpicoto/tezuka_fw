// dvbt_fm.h - FM ATV transmission: from the transport stream to the line records of the FPGA transmitter
//
// The FPGA (fpga/dvbt/rtl/fmatv_tx_axi.v, dvbt_fmtx.h) makes the television signal and the FM; it wants
// pictures of 720x480 (NTSC) or 720x576 (PAL) and 48 kHz sound. This is the one place where the board decodes
// video: an ffmpeg process turns the transport stream into raw pictures and sound, and FmSrc hands them on one
// field at a time.
//
//   fm_src_push()   a transport stream packet, from any input. Never blocks.
//   fm_src_pump()   moves packets to ffmpeg, starts it, starts it again when it ends. Never blocks for long.
//   fm_src_state()  FM_WAIT, FM_READY (pictures are there), FM_TOO_BIG (the board cannot decode this size live)
//   fm_src_field()  the records of the next field. Always gives a field: late pictures are repeated, and
//                   before the first one there are colour bars.
//
// Pictures and sound come out of ffmpeg without time stamps, both counted from the start of the stream (filters fps
// and aresample), so picture k belongs to sound sample k * 48000 / picture rate. The transmitter runs on the
// clock of the board and the sender on its own: when pictures pile up for two seconds one is left out, when there is
// none the last one is sent again; the sound follows the picture.
//
// One thread calls these functions; a reader thread of its own takes ffmpeg's output. Exercised by test/tb_fm_src.c.
#ifndef DVBT_FM_H
#define DVBT_FM_H

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "dvbt_fmtx.h"

// ---- settings ----------------------------------------------------------------------------------------
typedef struct {
    int    pal;            // 0 = NTSC, 1 = PAL
    int    emphasis;       // ITU-R F.405-1 video pre-emphasis
    int    inverted;       // white goes down in frequency
    double dev_mhz;        // peak to peak for 1 V p-p of video
    double sound_mhz;      // subcarrier, 0 = no sound
    double sound_dev_khz;  // peak deviation of the subcarrier
} FmSet;

#define FM_SET_DEFAULT { 0, 0, 0, 8.0, 6.5, 50.0 }
#define FM_SOUND_LIST  "0,4.5,5.5,6.0,6.5,7.02,7.2"
#define FM_SOUND_LEVEL 0.12   // of the video deviation. At 0.08 colours near the carrier made clicks in the receiver

static inline int fm_set_same(const FmSet* a, const FmSet* b) {
    return a->pal == b->pal && a->emphasis == b->emphasis && a->inverted == b->inverted && fabs(a->dev_mhz - b->dev_mhz) < 1e-6 &&
           fabs(a->sound_mhz - b->sound_mhz) < 1e-6 && fabs(a->sound_dev_khz - b->sound_dev_khz) < 1e-6;
}

static inline int fm_set_valid(const FmSet* s) {
    static const double snd[] = { 0.0, 4.5, 5.5, 6.0, 6.5, 7.02, 7.2 };
    int ok = 0;
    for (size_t i = 0; i < sizeof(snd) / sizeof(snd[0]); ++i) ok |= fabs(s->sound_mhz - snd[i]) < 1e-6;
    return ok && s->dev_mhz >= 3.0 && s->dev_mhz <= 8.0 && s->sound_dev_khz >= 10.0 && s->sound_dev_khz <= 100.0;
}

// Occupied width by Carson's rule: the deviation, and twice the highest frequency sent (sound, or the video)
static inline double fm_width_mhz(const FmSet* s) {
    double top = s->pal ? 5.0 : 4.2;
    if (s->sound_mhz + 0.1 > top && s->sound_mhz > 0.0) top = s->sound_mhz + 0.1;
    // the subcarrier is small: beside the deviation it needs one side line, the video both
    double carson = s->dev_mhz + 2.0 * (s->pal ? 5.0 : 4.2);
    return carson > 2.0 * top ? carson : 2.0 * top;
}

// AM ATV: the picture carrier is on the frequency tuned, the sound carrier where television of that standard has it
typedef struct {
    int pal;               // 0 = NTSC, 1 = PAL
    int dsb;               // both sidebands; 0 = the lower one only as far as television has it (vestigial)
    int sound;
} AmSet;
#define AM_SET_DEFAULT { 0, 0, 1 }
#define AM_PEAK        1250    // sync tip, of 2047 DAC steps: with colour and sound the peaks reach 1660
#define AM_SOUND_LEVEL 0.316   // of the sync tip, -10 dB
static inline int am_set_same(const AmSet* a, const AmSet* b) { return a->pal == b->pal && a->dsb == b->dsb && a->sound == b->sound; }
static inline double am_sound_mhz(int pal) { return pal ? 5.5 : 4.5; }
static inline double am_sound_dev_khz(int pal) { return pal ? 50.0 : 25.0; }
static inline double am_width_mhz(const AmSet* s) { const double up = am_sound_mhz(s->pal) + 0.25; return s->dsb ? 2 * up : up + 1.25; }

// ---- the picture source ------------------------------------------------------------------------------
#define FM_RES      6              // pictures in reserve: the sound of a picture is decoded a little after it
#define FM_PICS     12             // pictures between ffmpeg and the transmitter; one of them is on the air
#define FM_AUD      (1u << 17)     // sound samples, 2.7 s
#define FM_XF       240            // 5 ms
#define FM_TS_PKTS  4096
#define FM_CHUNK    21             // packets in one write: less than PIPE_BUF, so all of them or none
#define FM_MAX_PIC  (720 * 576 * 3 / 2)
#define FM_MAX_SIZE (720 * 576)    // larger pictures are not decoded in real time

enum { FM_WAIT = 0, FM_READY = 1, FM_TOO_BIG = -1 };

typedef struct {
    int         pal, h;
    size_t      pic_sz;
    const char* bin;
    // transport stream waiting for ffmpeg, and what its PMT says
    uint8_t*    ts;
    uint32_t    ts_rd, ts_n;
    uint64_t    ts_drops;
    int         pmt_pid, pmt_seen, pmt_audio, v_pid;
    int         synced, have_pat;     // the next decoder starts at a key picture, after PAT and PMT
    double      t_sync;               // since when one is looked for
    uint8_t     pat[188], pmt[188];
    // ffmpeg
    pid_t       pid;
    int         in_fd, v_fd, a_fd, e_fd;
    int         flip_audio;        // ffmpeg ended without a picture: try the other way round
    double      t_retry;
    pthread_t   thr;
    int         thr_on, stop;      // atomic
    // from the reader thread, under mtx
    pthread_mutex_t mtx;
    int         dead, in_w, in_h, log_lines;
    uint64_t    v_wr, v_rd, v_base;   // pictures received / taken; the first one of this ffmpeg
    size_t      v_part;
    uint64_t    a_wr, a_rd;
    char        line[512];
    int         line_n;
    uint8_t*    pic[FM_PICS];
    int16_t*    aud;
    // transmitter side
    uint8_t*    bars;
    const uint8_t* cur;            // picture on the air, NULL = none yet
    int         fld, started, min_wait, min_cnt;
    int         n_set, settled;    // the first pictures come in a burst: on the air only when that is over
    double      t_set[6], t_first;
    uint64_t    frame;             // pictures sent
    int16_t     abuf[2048];
    int         a_n;
    double      px, py;            // sound pre-emphasis
    uint64_t    n_pics, n_repeat, n_skip, n_starts;
} FmSrc;

static double fm_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

// First sound sample of picture k
static inline uint64_t fm_audio_at(int pal, uint64_t k) { return pal ? k * 1920u : k * 8008u / 5u; }

static void fm_src_free(FmSrc* s) {
    for (int i = 0; i < FM_PICS; ++i) free(s->pic[i]);
    free(s->aud); free(s->ts); free(s->bars);
    pthread_mutex_destroy(&s->mtx);
    memset(s, 0, sizeof(*s));
    s->in_fd = s->v_fd = s->a_fd = s->e_fd = -1;
    s->pid = -1;
}

static int fm_src_open(FmSrc* s, const char* ffmpeg_bin, int pal) {
    memset(s, 0, sizeof(*s));
    s->in_fd = s->v_fd = s->a_fd = s->e_fd = -1;
    s->pid = -1;
    s->pmt_pid = -1;
    s->pal = pal;
    s->h = pal ? 576 : 480;
    s->pic_sz = (size_t)(720 * s->h * 3 / 2);
    s->bin = ffmpeg_bin;
    pthread_mutex_init(&s->mtx, NULL);
    int ok = (s->ts = (uint8_t*)malloc(FM_TS_PKTS * 188)) != NULL;
    ok &= (s->aud = (int16_t*)malloc(FM_AUD * sizeof(int16_t))) != NULL;
    ok &= (s->bars = (uint8_t*)malloc(s->pic_sz)) != NULL;
    for (int i = 0; i < FM_PICS; ++i) ok &= (s->pic[i] = (uint8_t*)malloc(s->pic_sz)) != NULL;
    if (!ok) { fm_src_free(s); return -1; }
    fmtx_bars(s->bars, s->h);
    return 0;
}

// ---- reader thread -----------------------------------------------------------------------------------
// ffmpeg's log: the size of the input picture, from "Stream #0:0...: Video: h264 (Main), yuv420p, 1280x720 [SAR ..."
static void fm_log_line(FmSrc* s, char* l) {
    const char* v = strstr(l, ": Video:");
    if (v && !s->in_w && strstr(l, "Stream #0:")) {
        for (const char* p = v; *p; ++p) {
            int w, h, n = 0;
            if (*p == ' ' && sscanf(p, " %dx%d%n", &w, &h, &n) == 2 && n > 4 && w >= 16 && h >= 16) {
                pthread_mutex_lock(&s->mtx);
                s->in_w = w; s->in_h = h;
                pthread_mutex_unlock(&s->mtx);
                break;
            }
        }
    }
    if ((v || strstr(l, "rror")) && s->log_lines < 12) { s->log_lines++; fprintf(stderr, "[fm] ffmpeg: %s\n", l); }
}

// Before the first picture is on the air: what came in while ffmpeg was starting is decoded as fast as it can. Keep only the
// newest ones, and wait until six pictures took about as long as they last (1.5 s at most). s->mtx is held.
static void fm_settle(FmSrc* s) {
    const double t = fm_now(), six = 5.0 * (s->pal ? 1.0 / 25 : 1001.0 / 30000);
    if (s->v_wr - s->v_rd > FM_RES) s->v_rd = s->v_wr - FM_RES;
    if (!s->n_set) s->t_first = t;
    if ((s->n_set >= 5 && t - s->t_set[(s->n_set - 5) % 6] > 0.8 * six) || t - s->t_first > 1.5) s->settled = 1;
    s->t_set[s->n_set++ % 6] = t;
}

static void* fm_reader(void* arg) {
    FmSrc* s = (FmSrc*)arg;
    struct sched_param sp;                       // started by the real-time modulator thread: stay below it
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = 10;
    (void)pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    int v_ok = 1, a_ok = s->a_fd >= 0, e_ok = 1;
    static const size_t A_CHUNK = 4096;
    while (!__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE) && (v_ok || a_ok)) {
        pthread_mutex_lock(&s->mtx);
        int room = s->v_wr - s->v_rd < FM_PICS - 1;
        uint64_t wr = s->v_wr;
        pthread_mutex_unlock(&s->mtx);
        struct pollfd p[3] = { { (v_ok && room) ? s->v_fd : -1, POLLIN, 0 }, { a_ok ? s->a_fd : -1, POLLIN, 0 }, { e_ok ? s->e_fd : -1, POLLIN, 0 } };
        if (poll(p, 3, room ? 50 : 5) < 0 && errno != EINTR) break;
        if (p[0].revents) {
            ssize_t n = read(s->v_fd, s->pic[wr % FM_PICS] + s->v_part, s->pic_sz - s->v_part);
            if (n == 0) v_ok = 0;
            else if (n > 0 && (s->v_part += (size_t)n) == s->pic_sz) {
                s->v_part = 0;
                pthread_mutex_lock(&s->mtx);
                s->v_wr++;
                s->n_pics++;
                if (!s->cur) fm_settle(s);
                pthread_mutex_unlock(&s->mtx);
            }
        }
        if (p[1].revents) {
            uint32_t at = (uint32_t)(s->a_wr % FM_AUD);
            size_t max = (FM_AUD - at) * sizeof(int16_t);
            // whole samples: ffmpeg writes them so, and a pipe keeps them together below its size
            ssize_t n = read(s->a_fd, s->aud + at, max < A_CHUNK ? max : A_CHUNK);
            if (n == 0) a_ok = 0;
            else if (n > 0) {
                pthread_mutex_lock(&s->mtx);
                s->a_wr += (uint64_t)n / 2;
                if (s->a_wr - s->a_rd > FM_AUD - A_CHUNK) s->a_rd = s->a_wr - (FM_AUD - A_CHUNK);   // never hold ffmpeg up for the sound
                pthread_mutex_unlock(&s->mtx);
            }
        }
        if (p[2].revents) {
            char b[512];
            ssize_t n = read(s->e_fd, b, sizeof(b));
            if (n <= 0) e_ok = 0;
            for (ssize_t i = 0; i < n; ++i) {
                if (b[i] == '\n' || b[i] == '\r') { s->line[s->line_n] = '\0'; if (s->line_n) fm_log_line(s, s->line); s->line_n = 0; }
                else if (s->line_n + 1 < (int)sizeof(s->line)) s->line[s->line_n++] = b[i];
            }
        }
    }
    pthread_mutex_lock(&s->mtx);
    s->dead = 1;
    pthread_mutex_unlock(&s->mtx);
    return NULL;
}

// ---- ffmpeg ------------------------------------------------------------------------------------------
static void fm_ff_stop(FmSrc* s) {
    if (s->in_fd >= 0) { close(s->in_fd); s->in_fd = -1; }
    if (s->pid > 0) kill(s->pid, SIGKILL);       // it has nothing to save
    if (s->thr_on) {
        __atomic_store_n(&s->stop, 1, __ATOMIC_RELEASE);
        pthread_join(s->thr, NULL);
        s->thr_on = 0;
    }
    if (s->pid > 0) { int st; (void)waitpid(s->pid, &st, 0); s->pid = -1; }
    if (s->v_fd >= 0) { close(s->v_fd); s->v_fd = -1; }
    if (s->a_fd >= 0) { close(s->a_fd); s->a_fd = -1; }
    if (s->e_fd >= 0) { close(s->e_fd); s->e_fd = -1; }
}

static int fm_ff_start(FmSrc* s) {
    int in[2], v[2] = { -1, -1 }, a[2] = { -1, -1 }, e[2] = { -1, -1 };
    const int audio = s->pmt_audio ^ s->flip_audio;
    // close on exec: no other child of the daemon may keep an end of these open
    if (pipe2(in, O_CLOEXEC) != 0) return -1;
    if (pipe2(v, O_CLOEXEC) != 0 || pipe2(a, O_CLOEXEC) != 0 || pipe2(e, O_CLOEXEC) != 0) goto fail;
    // max_probe_packets: the ffmpeg of the board has no reader for bare AAC files, so it cannot confirm what the PMT says
    // about the sound, and without this it holds everything back until probesize is full: 8 s, or for ever in a still picture
    char vf[96];
    snprintf(vf, sizeof(vf), "scale=720:%d:flags=fast_bilinear,fps=%s:start_time=0,format=yuv420p", s->h, s->pal ? "25" : "30000/1001");
    const char* av[64];
    int n = 0;
#define FM_ARG(...) do { const char* l_[] = { __VA_ARGS__ }; for (size_t i_ = 0; i_ < sizeof(l_) / sizeof(l_[0]); ++i_) av[n++] = l_[i_]; } while (0)
    FM_ARG("ffmpeg_remux", "-hide_banner", "-nostats", "-nostdin", "-loglevel", "info", "-y",
           "-fflags", "+nobuffer+genpts+discardcorrupt", "-probesize", "500000", "-analyzeduration", "500000", "-max_probe_packets", "1",
           "-threads", "2", "-f", "mpegts", "-i", "pipe:0",
           "-map", "0:v:0", "-vf", vf, "-c:v", "rawvideo", "-f", "rawvideo", "pipe:1");
    if (audio) FM_ARG("-map", "0:a:0", "-af", "aresample=48000:async=1000:first_pts=0", "-ac", "1", "-c:a", "pcm_s16le", "-f", "s16le", "pipe:3");
#undef FM_ARG
    av[n] = NULL;
    pid_t pid = fork();
    if (pid == 0) {
        // not the real-time priority of the thread that called this, but before the web pages
        struct sched_param sp;
        memset(&sp, 0, sizeof(sp));
        (void)sched_setscheduler(0, SCHED_OTHER, &sp);
        (void)setpriority(PRIO_PROCESS, 0, -5);
        int fd[4] = { fcntl(in[0], F_DUPFD, 10), fcntl(v[1], F_DUPFD, 10), fcntl(e[1], F_DUPFD, 10), fcntl(a[1], F_DUPFD, 10) };
        for (int i = 0; i < 4; ++i) { dup2(fd[i], i); close(fd[i]); }
        execv(s->bin, (char* const*)av);
        _exit(127);
    }
    if (pid < 0) goto fail;
    close(in[0]); close(v[1]); close(a[1]); close(e[1]);
    s->pid = pid;
    s->in_fd = in[1]; s->v_fd = v[0]; s->e_fd = e[0]; s->a_fd = a[0];
    (void)fcntl(s->in_fd, F_SETFL, O_NONBLOCK);
#ifdef F_SETPIPE_SZ
    (void)fcntl(s->v_fd, F_SETPIPE_SZ, 1 << 20);
#endif
    if (!audio) { close(s->a_fd); s->a_fd = -1; }
    s->dead = s->in_w = s->in_h = s->log_lines = s->line_n = 0;
    s->v_part = 0;
    s->v_wr = s->v_rd;                            // what the last one left is gone
    s->v_base = s->v_wr;
    s->a_wr = s->a_rd = 0;
    s->started = s->n_set = s->settled = 0;
    s->n_starts++;
    __atomic_store_n(&s->stop, 0, __ATOMIC_RELEASE);
    if (pthread_create(&s->thr, NULL, fm_reader, s) != 0) { fm_ff_stop(s); return -1; }
    s->thr_on = 1;
    fprintf(stderr, "[fm] decoder started (%s, %s)\n", s->pal ? "PAL 720x576" : "NTSC 720x480", audio ? "with sound" : "no sound in the input");
    return 0;
fail:
    for (int i = 0; i < 2; ++i) {
        close(in[i]);
        if (v[i] >= 0) close(v[i]);
        if (a[i] >= 0) close(a[i]);
        if (e[i] >= 0) close(e[i]);
    }
    return -1;
}

static void fm_src_close(FmSrc* s) {
    if (!s->ts) return;
    fm_ff_stop(s);
    fm_src_free(s);
}

// ---- input -------------------------------------------------------------------------------------------
// ffmpeg must be told beforehand whether there is sound: it ends when asked for a stream that does not exist
static void fm_sniff(FmSrc* s, const uint8_t* p) {
    const int pid = ((p[1] & 0x1F) << 8) | p[2];
    if (!(p[1] & 0x40) || !(p[3] & 0x10) || (pid != 0 && pid != s->pmt_pid)) return;
    int o = 4 + ((p[3] & 0x20) ? 1 + p[4] : 0);
    if (o >= 188 || (o += 1 + p[o]) + 12 > 188) return;
    const uint8_t* c = p + o;
    int end = 3 + (((c[1] & 0x0F) << 8) | c[2]) - 4;
    if (end > 188 - o) end = 188 - o;
    if (pid == 0 && c[0] == 0x00) {
        for (int i = 8; i + 4 <= end; i += 4) if (c[i] | c[i + 1]) { s->pmt_pid = ((c[i + 2] & 0x1F) << 8) | c[i + 3]; memcpy(s->pat, p, 188); s->have_pat = 1; return; }
    } else if (pid == s->pmt_pid && c[0] == 0x02) {
        int audio = 0, vp = 0;
        for (int i = 12 + (((c[10] & 0x0F) << 8) | c[11]); i + 5 <= end; ) {
            const int t = c[i], dl = ((c[i + 3] & 0x0F) << 8) | c[i + 4];
            if (!vp && (t == 0x01 || t == 0x02 || t == 0x1B || t == 0x24)) vp = ((c[i + 1] & 0x1F) << 8) | c[i + 2];
            audio |= t == 0x03 || t == 0x04 || t == 0x0F || t == 0x11 || t == 0x81 || t == 0x87;
            if (t == 0x06) for (int k = i + 5; k + 2 <= i + 5 + dl && k + 2 <= end; k += 2 + c[k + 1])
                audio |= c[k] == 0x6A || c[k] == 0x7A || c[k] == 0x7C || (c[k] == 0x05 && k + 6 <= end && !memcmp(c + k + 2, "Opus", 4));
            i += 5 + dl;
        }
        s->pmt_audio = audio;
        s->v_pid = vp;
        memcpy(s->pmt, p, 188);
        s->pmt_seen = 1;
    }
}

// First packet of a picture that decoding can start with: the random access flag, or a parameter set / sequence header
static int fm_is_key(const uint8_t* p) {
    if (!(p[1] & 0x40) || !(p[3] & 0x10)) return 0;
    int o = 4;
    if (p[3] & 0x20) {
        if (p[4] && (p[5] & 0x40)) return 1;
        o += 1 + p[4];
    }
    for (; o + 4 < 188; ++o)
        if (!p[o] && !p[o + 1] && p[o + 2] == 1 && (p[o + 3] == 0xB3 || (p[o + 3] & 0x9F) == 0x07 || p[o + 3] == 0x40)) return 1;   // MPEG-2, H.264, H.265
    return 0;
}

static void fm_queue(FmSrc* s, const uint8_t* pkt) {
    if (s->ts_n == FM_TS_PKTS) { s->ts_rd = (s->ts_rd + 1) % FM_TS_PKTS; s->ts_n--; s->ts_drops++; }
    memcpy(s->ts + 188u * ((s->ts_rd + s->ts_n) % FM_TS_PKTS), pkt, 188);
    s->ts_n++;
}

static void fm_src_push(FmSrc* s, const uint8_t* pkt) {
    if (pkt[0] != 0x47 || (pkt[1] == 0x1F && pkt[2] == 0xFF)) return;     // null packets
    if (!s->pmt_seen || s->pid <= 0) fm_sniff(s, pkt);
    if (!s->synced) {
        const double t = fm_now();
        if (s->t_sync == 0.0) s->t_sync = t;
        const int pid = ((pkt[1] & 0x1F) << 8) | pkt[2], known = s->have_pat && s->pmt_seen;
        // without a key picture for 4 s ffmpeg gets what there is
        if (!(known && pid == s->v_pid && fm_is_key(pkt)) && t - s->t_sync < 4.0) return;
        if (known) { fm_queue(s, s->pat); fm_queue(s, s->pmt); }
        s->synced = 1;
    }
    fm_queue(s, pkt);
}

static void fm_src_pump(FmSrc* s) {
    pthread_mutex_lock(&s->mtx);
    int dead = s->dead, none = s->v_wr == s->v_base;
    pthread_mutex_unlock(&s->mtx);
    if (s->pid > 0 && dead) {
        fprintf(stderr, "[fm] decoder ended%s\n", none ? " without a picture" : "");
        fm_ff_stop(s);
        if (none) s->flip_audio ^= 1;
        s->ts_n = 0;                                  // and again from the next key picture
        s->synced = 0;
        s->t_sync = 0.0;
        s->dead = 0;
        s->t_retry = fm_now() + 0.5;
    }
    if (s->pid <= 0) {
        if (!s->ts_n || fm_now() < s->t_retry || !s->synced) return;
        if (fm_ff_start(s) != 0) { s->t_retry = fm_now() + 1.0; return; }
    }
    while (s->ts_n) {
        uint32_t n = s->ts_n < FM_CHUNK ? s->ts_n : FM_CHUNK;
        if (n > FM_TS_PKTS - s->ts_rd) n = FM_TS_PKTS - s->ts_rd;
        if (write(s->in_fd, s->ts + 188u * s->ts_rd, n * 188u) != (ssize_t)(n * 188u)) break;    // full: later
        s->ts_rd = (s->ts_rd + n) % FM_TS_PKTS;
        s->ts_n -= n;
    }
}

static int fm_src_state(FmSrc* s) {
    pthread_mutex_lock(&s->mtx);
    int st = (int64_t)s->in_w * s->in_h > FM_MAX_SIZE ? FM_TOO_BIG : (s->cur || (s->settled && s->v_wr - s->v_rd >= 2)) ? FM_READY : FM_WAIT;
    pthread_mutex_unlock(&s->mtx);
    return st;
}

// ---- output ------------------------------------------------------------------------------------------
static void fm_next_picture(FmSrc* s) {
    const uint64_t a0 = fm_audio_at(s->pal, s->frame), a1 = fm_audio_at(s->pal, s->frame + 1);
    int n = (int)(a1 - a0), fresh = 0;
    s->frame++;
    pthread_mutex_lock(&s->mtx);
    uint64_t have = s->v_wr - s->v_rd;
    if (!s->started && have >= 2) {               // start with the newest ones
        if (have > FM_RES) { s->v_rd = s->v_wr - FM_RES; have = FM_RES; }
        s->started = 1;
        s->a_rd = 0;                              // the sound is looked up below
        s->min_wait = FM_PICS; s->min_cnt = 0;
    }
    if (s->started) {
        // more than the reserve all through the last 2 s: the sender is faster, or something was held up
        if ((int)have < s->min_wait) s->min_wait = (int)have;
        if (++s->min_cnt >= 60) {
            if (s->min_wait > FM_RES) { s->v_rd += (uint64_t)(s->min_wait - FM_RES); s->n_skip += (uint64_t)(s->min_wait - FM_RES); have = s->v_wr - s->v_rd; }
            s->min_wait = FM_PICS; s->min_cnt = 0;
        }
        if (have) { s->cur = s->pic[s->v_rd % FM_PICS]; s->v_rd++; fresh = 1; }
        else { s->started = 0; s->n_repeat++; }
    } else if (s->cur) s->n_repeat++;
    int got = 0, xn = 0;
    int16_t xf[FM_XF] = { 0 };                    // the sound that would have followed: a jump is faded over
    if (fresh) {
        uint64_t at = fm_audio_at(s->pal, s->v_rd - 1 - s->v_base);
        const uint64_t was = s->a_rd, old = s->a_wr > FM_AUD - 4096 ? s->a_wr - (FM_AUD - 4096) : 0;
        if (at > s->a_rd + 960 || at + 960 < s->a_rd) s->a_rd = at;       // 20 ms off: catch up; less is left alone
        if (s->a_rd < old) s->a_rd = old;
        if (s->a_rd != was) {
            xn = FM_XF;
            for (int i = 0; i < xn; ++i) if (was && was >= old && was + (uint64_t)i < s->a_wr) xf[i] = s->aud[(was + (uint64_t)i) % FM_AUD];
        }
        if (s->a_wr > s->a_rd) got = s->a_wr - s->a_rd < (uint64_t)n ? (int)(s->a_wr - s->a_rd) : n;
        for (int i = 0; i < got; ++i) s->abuf[i] = s->aud[(s->a_rd + (uint64_t)i) % FM_AUD];
        s->a_rd += (uint64_t)got;
    }
    pthread_mutex_unlock(&s->mtx);
    memset(s->abuf + got, 0, (size_t)(n - got) * sizeof(int16_t));
    for (int i = 0; i < xn; ++i) s->abuf[i] = (int16_t)(xf[i] + (s->abuf[i] - xf[i]) * (i + 1) / (xn + 1));
    s->a_n = n;
    // pre-emphasis as the receivers expect it, 75 us with NTSC and 50 us with PAL, flat again above 15 kHz
    const double k1 = 96000.0 * (s->pal ? 50e-6 : 75e-6), k2 = 96000.0 / (6.283185307179586 * 15000.0);
    const double b0 = 0.6 * (1.0 + k1) / (1.0 + k2), b1 = 0.6 * (1.0 - k1) / (1.0 + k2), c1 = (1.0 - k2) / (1.0 + k2);
    for (int i = 0; i < n; ++i) {
        double x = s->abuf[i], y = b0 * x + b1 * s->px - c1 * s->py;
        s->px = x;
        s->py = y;
        s->abuf[i] = (int16_t)(y > 32767.0 ? 32767 : y < -32767.0 ? -32767 : lrint(y));
    }
}

// Words of one field: a whole number of 64-byte lines in both systems
static inline uint32_t fm_field_words(int pal) { return (uint32_t)(pal ? 288 : 240) * FMTX_REC_WORDS; }

static void fm_src_field(FmSrc* s, uint32_t* w) {
    if (s->fld == 0) fm_next_picture(s);
    const uint8_t* y = s->cur ? s->cur : s->bars;
    const uint8_t *cb = y + 720 * s->h, *cr = cb + 180 * s->h;
    const int half = s->h / 2;
    for (int i = 0; i < half; ++i) {
        const int l = s->fld * half + i, row = 2 * i + s->fld;
        const int a0 = s->a_n * l / s->h, a1 = s->a_n * (l + 1) / s->h;
        fmtx_record(w + (size_t)i * FMTX_REC_WORDS, row, s->abuf + a0, a1 - a0, y + 720 * row, cb + 360 * (row / 2), cr + 360 * (row / 2));
    }
    s->fld ^= 1;
}

#endif // DVBT_FM_H
