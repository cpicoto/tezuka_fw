// FM and AM ATV reception: the decoder threads, the coders (pictures dvbt_m2v.h, sound ffmpeg) and the loop of the receive daemon. Included by dvbt_rx_daemon.c where the
// receive DMA and the transport stream output are known; the rest is in dvbt_rxfm.h.
#ifndef DVBT_RXFM_RUN_H
#define DVBT_RXFM_RUN_H
#include "dvbt_fmrx.h"
#include "dvbt_fmts.h"
#include "dvbt_m2v.h"
#include "dvbt_rxfm.h"

typedef struct { int w, h, na; uint8_t* yuv; int16_t aud[2048]; } RxFmPic;

typedef struct {
    // shared, with g_rxfm_mtx
    pthread_cond_t  cond;
    RxFmPic  q[RXFM_Q];
    unsigned q_wr, q_rd;
    int      enc_w, enc_h;          // what the running coders take
    int      quit;                  // the writer ends
    // decoder thread
    volatile int stop, restart, fail, pause;
    int      am;
    RxInput* in;
    FmRx*    r;
    int      hold, was, width;      // pictures still sent after the lock is gone
    // coders
    pid_t     pid;
    int       a_fd, o_fd;
    pthread_t wthr;
    M2v*      m2v;
    uint8_t*  es;
    FmTs      mux;                  // with ts_mtx: the pictures and the sound come from two threads
    TsPipeline* ts;
    pthread_mutex_t ts_mtx;
} RxFm;

static RxFm               g_rxfm = { .cond = PTHREAD_COND_INITIALIZER, .ts_mtx = PTHREAD_MUTEX_INITIALIZER };

// ---- pictures and sound to the coders -----------------------------------------------------------------------------
static void rxfm_picture(void* arg, const uint8_t* yuv, const int16_t* aud, int na) {
    RxFm* f = (RxFm*)arg;
    const FmRx* r = f->r;
    if (r->vlock && r->have == 3) f->hold = r->ph == 576 ? 25 : 30;   // a second of the last picture when the signal goes
    else if (f->hold > 0) f->hold--;
    pthread_mutex_lock(&g_rxfm_mtx);
    RxFmSnap* s = &g_rxfm_snap;
    s->line_locked = r->locked;
    s->locked = r->vlock && r->have == 3;
    s->pal = r->ppal; s->colour = r->colour; s->width = r->w; s->height = r->ph;
    s->losses = r->n_lost;
    const FmrxStd* st = &fmrx_std[r->ppal];
    const double white = (double)(r->blank - r->tip) / (double)st->sync;     // blanking to white
    s->dev_mhz = r->vlock && !f->am ? white * (1 + (double)st->sync) * (double)RXFM_FS / 131072.0 / 1e6 : 0;
    s->cfo_hz = r->vlock && !f->am ? ((double)r->tip + 0.5 * white * (1 + (double)st->sync)) * (double)RXFM_FS / 131072.0 : 0;
    s->snr_db = r->vlock && r->noise > 0 ? 20 * log10(white / sqrt((double)r->noise)) : -99;
    if (f->hold > 0) {
        if (f->q_wr - f->q_rd >= RXFM_Q) s->left_out++;       // picture and sound together: they stay in step
        else {
            RxFmPic* p = &f->q[f->q_wr % RXFM_Q];
            const size_t n = (size_t)r->w * (size_t)r->ph * 3 / 2;
            p->w = r->w; p->h = r->ph; p->na = na < 2048 ? na : 2048;
            memcpy(p->yuv, yuv, n);
            if (s->sound) memcpy(p->aud, aud, (size_t)p->na * 2); else memset(p->aud, 0, sizeof(p->aud));
            f->q_wr++;
            s->pictures++;
            pthread_cond_broadcast(&f->cond);
        }
    }
    pthread_mutex_unlock(&g_rxfm_mtx);
}

static int rxfm_write(int fd, const void* p, size_t n) {
    const char* c = (const char*)p;
    while (n > 0) {
        ssize_t k = write(fd, c, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return -1;
        c += k; n -= (size_t)k;
    }
    return 0;
}
static void rxfm_packet(void* arg, const uint8_t* pkt) {
    RxFm* f = (RxFm*)arg;
    f->ts->ok_pkts++;
    ts_emit_packet(f->ts, pkt);
}
static void* rxfm_writer(void* arg) {
    RxFm* f = (RxFm*)arg;
    (void)setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 0);       // after the rest of the daemon
    int ok = 1;
    pthread_mutex_lock(&g_rxfm_mtx);
    while (!f->quit) {
        if (f->q_rd == f->q_wr || f->q[f->q_rd % RXFM_Q].h != f->enc_h || f->q[f->q_rd % RXFM_Q].w != f->enc_w) {
            pthread_cond_wait(&f->cond, &g_rxfm_mtx);             // another size: rx_fm_run starts another ffmpeg
            continue;
        }
        RxFmPic* p = &f->q[f->q_rd % RXFM_Q];
        pthread_mutex_unlock(&g_rxfm_mtx);
        if (ok) ok = rxfm_write(f->a_fd, p->aud, (size_t)p->na * 2) == 0;
        if (ok) {
            const size_t n = m2v_encode(f->m2v, p->yuv, f->es);
            pthread_mutex_lock(&f->ts_mtx);
            fmts_picture(&f->mux, f->es, n);
            pthread_mutex_unlock(&f->ts_mtx);
        }
        pthread_mutex_lock(&g_rxfm_mtx);
        f->q_rd++;
    }
    pthread_mutex_unlock(&g_rxfm_mtx);
    return NULL;
}

static void rxfm_enc_stop(RxFm* f) {
    if (f->pid <= 0) return;
    kill(f->pid, SIGKILL);                   // a writer that waits in write() gets its error now
    pthread_mutex_lock(&g_rxfm_mtx);
    f->quit = 1;
    pthread_cond_broadcast(&f->cond);
    pthread_mutex_unlock(&g_rxfm_mtx);
    pthread_join(f->wthr, NULL);
    int st;
    (void)waitpid(f->pid, &st, 0);
    close(f->a_fd); close(f->o_fd);
    free(f->m2v); f->m2v = NULL;
    f->pid = -1;
    f->enc_w = f->enc_h = 0;
}
static int rxfm_enc_start(RxFm* f, int w, int h) {
    int p[4] = { -1, -1, -1, -1 };
    const char* bin = access("/usr/bin/ffmpeg_remux", X_OK) == 0 ? "/usr/bin/ffmpeg_remux" : "/boot/dvbt/ffmpeg_remux";
    const int kbps = w >= 720 ? RXFM_KBPS : w >= 480 ? RXFM_KBPS * 3 / 4 : RXFM_KBPS / 2;
    if (pipe2(p, O_CLOEXEC) != 0 || pipe2(p + 2, O_CLOEXEC) != 0) goto fail;
    if (!(f->m2v = m2v_new(w, h, h == 576, kbps))) goto fail;
    // the sound only, each frame at once (FMTS_ABYTES is its size)
    const char* av[] = { "ffmpeg_remux", "-hide_banner", "-nostats", "-nostdin", "-loglevel", "error", "-y",
        "-probesize", "32", "-analyzeduration", "0", "-f", "s16le", "-ar", "48000", "-ac", "1", "-i", "pipe:0",
        "-c:a", "mp2", "-b:a", "128k", "-pes_payload_size", "0", "-flush_packets", "1", "-f", "mpegts", "pipe:1", NULL };
    const pid_t pid = fork();
    if (pid == 0) {
        const int in = fcntl(p[0], F_DUPFD, 10), out = fcntl(p[3], F_DUPFD, 10);
        dup2(in, 0); dup2(out, 1);
        close(in); close(out);
        execv(bin, (char* const*)av);
        _exit(127);
    }
    if (pid < 0) goto fail;
    close(p[0]); close(p[3]);
    f->pid = pid; f->a_fd = p[1]; f->o_fd = p[2];
    pthread_mutex_lock(&f->ts_mtx);
    fmts_start(&f->mux, h == 576);
    pthread_mutex_unlock(&f->ts_mtx);
    pthread_mutex_lock(&g_rxfm_mtx);
    f->enc_w = w; f->enc_h = h; f->quit = 0;
    pthread_mutex_unlock(&g_rxfm_mtx);
    if (pthread_create(&f->wthr, NULL, rxfm_writer, f) != 0) {
        kill(pid, SIGKILL);
        int st; (void)waitpid(pid, &st, 0);
        close(f->a_fd); close(f->o_fd);
        free(f->m2v); f->m2v = NULL;
        f->pid = -1;
        return -1;
    }
    fprintf(stderr, "[fm] receiving %s: MPEG-2 %dx%d, %d kbit/s\n", h == 576 ? "PAL" : "NTSC", w, h, kbps);
    return 0;
fail:
    for (int i = 0; i < 4; ++i) if (p[i] >= 0) close(p[i]);
    free(f->m2v); f->m2v = NULL;
    return -1;
}

// ---- the decoder ------------------------------------------------------------------------------------
static double rxfm_cpu(clockid_t c) { struct timespec t; return clock_gettime(c, &t) == 0 ? (double)t.tv_sec + (double)t.tv_nsec * 1e-9 : 0; }

static double rxfm_thread_cpu(pthread_t t) { clockid_t c; return pthread_getcpuclockid(t, &c) == 0 ? rxfm_cpu(c) : 0; }

// The two threads of the decoder need more than half a core each: on the same one for some 10 ms, samples are lost.
// The first keeps away from core 0, where the interrupts are
static void rxfm_core(pthread_t t, int core) {
    cpu_set_t c;
    if (sysconf(_SC_NPROCESSORS_ONLN) != 2) return;
    CPU_ZERO(&c); CPU_SET(core, &c);
    (void)pthread_setaffinity_np(t, sizeof(c), &c);
}

static void* rxfm_decoder(void* arg) {
    RxFm* f = (RxFm*)arg;
    static int16_t fbuf[2 * 32768];
    unsigned seq = g_rxfm_seq - 1U;
    int port = 0, slow = 0;
    double t_stat = now_sec(), cpu = 0, cpu2 = 0;
    uint32_t words = 0; uint64_t got = 0, made = 0; unsigned long long left = 0;
    (void)setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10);     // before the coders: the DMA does not wait
    while (!f->stop) {
        if (seq != g_rxfm_seq || port != g_rf_port) {
            seq = g_rxfm_seq; port = g_rf_port;
            const RxFmSet s = f->am ? g_rxam_set : g_rxfm_set;
            fmrx_free(f->r);
            f->width = s.width ? s.width : RXFM_WIDTH;       // never changed by itself: players may not follow
            const struct sched_param sn = { .sched_priority = 0 };
            (void)pthread_setschedparam(pthread_self(), SCHED_OTHER, &sn);      // for the thread it starts
            // AM: half the sample rate and a word for each sample, so the words come as in FM
            f->r = fmrx_new((double)RXFM_FS, f->width, s.line_std, s.sound_dev_khz * 1e3, rxfm_picture, f);
            if (!f->r || fmrx_threads(f->r) != 0) { f->fail = 1; break; }
            rxfm_core(pthread_self(), 1); rxfm_core(f->r->jt, 0);
            // Both before the coders: when the second thread is late the first has to wait, and then samples are lost.
            // Too little time shows as pictures left out instead
            const struct sched_param sp = { .sched_priority = 1 };
            (void)pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
            (void)pthread_setschedparam(f->r->jt, SCHED_FIFO, &sp);
            cpu2 = 0;
            f->hold = 0;
            pthread_mutex_lock(&g_rxfm_mtx);
            g_rxfm_snap.sound = s.sound_mhz > 0;
            pthread_mutex_unlock(&g_rxfm_mtx);
            rxfm_front(&s, 1, f->am);
            words = g_rxfm_regs[FMRX_REG_WORDS]; got = made = 0;
        }
        if (f->restart) {
            f->restart = 0; fmrx_unlock(f->r); f->hold = 0;
        }
        if (f->in->use_dma) {
            const void* p = NULL; uint32_t id = 0, len = 0;
            const int rc = iio_dma_rx_acquire(&f->in->dma, &id, &p, &len, 40);
            if (rc == 0 && p && len > 0) {
                if (!f->pause) fmrx_feed(f->r, (const int16_t*)p, (int)(len / 4));
                got += len / 4;
                (void)iio_dma_rx_release(&f->in->dma, id);
            } else if (rc < 0) usleep(20000);
        } else {
            const size_t n = f->in->fin ? fread(fbuf, 4, sizeof(fbuf) / 4, f->in->fin) : 0;
            if (n && !f->pause) fmrx_feed(f->r, fbuf, (int)n);
            else usleep(20000);
        }
        if (f->pause && f->r->locked) {
            fmrx_unlock(f->r); f->hold = 0;
            pthread_mutex_lock(&g_rxfm_mtx);
            g_rxfm_snap.locked = g_rxfm_snap.line_locked = 0;
            pthread_mutex_unlock(&g_rxfm_mtx);
        }
        const double now = now_sec();
        if (now - t_stat >= 1.0) {
            const double c = rxfm_cpu(CLOCK_THREAD_CPUTIME_ID), c2 = rxfm_thread_cpu(f->r->jt);
            const uint32_t wn = g_rxfm_regs[FMRX_REG_WORDS];
            made += (uint32_t)(wn - words); words = wn;
            // some blocks may be on their way; what stays missing is counted once
            const uint64_t lost = f->in->use_dma && made > got + 2 * (RXFM_DMA_BLK / 4) ? made - got : 0;
            got += lost;
            pthread_mutex_lock(&g_rxfm_mtx);
            g_rxfm_snap.dec_cpu = (c - cpu + c2 - cpu2) / (now - t_stat) * 100;
            g_rxfm_snap.lost_words += lost;
            const int busy = g_rxfm_snap.locked && (lost > 0 || g_rxfm_snap.left_out > left);
            left = g_rxfm_snap.left_out;
            pthread_mutex_unlock(&g_rxfm_mtx);
            cpu = c; cpu2 = c2; t_stat = now;
            slow = busy ? slow + 1 : slow > 0 ? slow - 1 : 0;
            if (slow == 4 && f->width > 352) fprintf(stderr, "[fm] too much for this processor at %d wide: pictures are left out\n", f->width);
        }
    }
    return NULL;
}

static double rxfm_child_cpu(pid_t pid) {      // seconds
    char p[40], b[512];
    snprintf(p, sizeof(p), "/proc/%d/stat", (int)pid);
    FILE* f = fopen(p, "r");
    if (!f) return 0;
    const size_t n = fread(b, 1, sizeof(b) - 1, f);
    fclose(f);
    b[n] = '\0';
    const char* c = strrchr(b, ')');
    unsigned long u = 0, s = 0;
    if (!c || sscanf(c + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &u, &s) != 2) return 0;
    return (double)(u + s) / (double)sysconf(_SC_CLK_TCK);
}

static int rxfm_clock_ok(long fs) {
    char b[32];
    return sysfs_read_str("in_voltage_sampling_frequency", b, sizeof(b)) != 0 || labs(strtol(b, NULL, 10) - fs) <= 50L;
}

// Until the standard is set back; returns with the DMA and the core as they were
static void rx_fm_run(FpgaCtrl* fpga, RxInput* in, TsPipeline* ts, uint32_t restore_blk) {
    static uint8_t buf[188 * 512];
    RxFm* f = &g_rxfm;
    size_t fill = 0;
    pthread_t dthr;
    f->in = in; f->pause = 0; f->stop = f->restart = f->fail = f->hold = 0; f->q_wr = f->q_rd = 0; f->pid = -1; f->r = NULL;
    const int std = g_rx_standard, am = f->am = std == 3, w0 = am ? g_rxam_set.width : g_rxfm_set.width;
    const char* name = am ? "AM" : "FM";
    f->width = w0 ? w0 : RXFM_WIDTH;
    f->ts = ts; f->mux.out = rxfm_packet; f->mux.arg = f; f->m2v = NULL;
    memset(&g_rxfm_snap, 0, sizeof(g_rxfm_snap));
    int ok = (f->es = (uint8_t*)malloc(M2V_MAX)) != NULL;
    for (int i = 0; i < RXFM_Q; ++i) if (!(f->q[i].yuv = (uint8_t*)malloc(720 * 576 * 3 / 2))) ok = 0;
    fpga_apply_ctrl(fpga, fpga->gi_sel, fpga->decim3);     // DVB core off: the samples go through it to the front end
    if (in->use_dma) {
        iio_dma_close(&in->dma);
        int blks = RXFM_DMA_BLKS;                          // with less in reserve where memory is short
        while (blks >= 6 && iio_dma_open(&in->dma, "cf-ad9361-lpc", 0, RXFM_DMA_BLK, blks) != 0) blks -= 2;
        if (blks < 6) {
            fprintf(stderr, "[fm] ERROR: cannot open the RX DMA (errno=%d)\n", errno);
            in->use_dma = 0;
            ok = 0;
        } else {
            g_rx_dma_ring_bytes = in->dma.num_blocks * in->dma.block_size;
            fprintf(stderr, "[fm] %.0f ms of samples in reserve\n", (double)g_rx_dma_ring_bytes / 4 / (RXFM_FS / 2.0) * 1e3);
        }
    }
    // Normal priority, as in DVB-T2: this takes most of the processor time there is
    const int old_pol = sched_getscheduler(0);
    struct sched_param old_sp, norm_sp;
    memset(&norm_sp, 0, sizeof(norm_sp));
    const int was_rt = (old_pol == SCHED_FIFO || old_pol == SCHED_RR) && sched_getparam(0, &old_sp) == 0;
    if (was_rt) (void)sched_setscheduler(0, SCHED_OTHER, &norm_sp);
    g_gi_search_restart = 0;
    const int thr = ok && pthread_create(&dthr, NULL, rxfm_decoder, f) == 0;
    if (!thr) ok = 0;
    fprintf(stderr, "[fm] %s ATV reception %s\n", name, ok ? "on" : "not possible");
    pthread_mutex_lock(&g_rxfm_mtx);
    g_rxfm_snap.active = ok; g_rxfm_snap.clock_ok = 1;
    pthread_mutex_unlock(&g_rxfm_mtx);
    double t_stat = now_sec(), t_pkt = 0, t_perf = 0, t_try = 0, enc_cpu = 0, last_vc = 0, last_ru = rxfm_cpu(CLOCK_PROCESS_CPUTIME_ID);
    uint64_t last_pkts = ts->ok_pkts;
    while (ok && !g_stop && g_rx_standard == std && !f->fail) {
        if (g_gi_search_restart) { g_gi_search_restart = 0; f->restart = 1; }      // retuned
        int w = 0, h = 0;
        pthread_mutex_lock(&g_rxfm_mtx);
        if (f->q_wr != f->q_rd) { w = f->q[f->q_rd % RXFM_Q].w; h = f->q[f->q_rd % RXFM_Q].h; }
        const int other = w && (w != f->enc_w || h != f->enc_h);
        pthread_mutex_unlock(&g_rxfm_mtx);
        double now = now_sec();
        if (other && now - t_try >= 0.5) {
            t_try = now;
            rxfm_enc_stop(f);
            fill = 0; enc_cpu = last_vc = 0;
            if (rxfm_enc_start(f, w, h) != 0) fprintf(stderr, "[fm] ffmpeg does not start (errno=%d)\n", errno);
        }
        if (f->pid > 0) {
            struct pollfd pf = { .fd = f->o_fd, .events = POLLIN, .revents = 0 };
            if (poll(&pf, 1, 20) > 0) {
                const ssize_t n = read(f->o_fd, buf + fill, sizeof(buf) - fill);
                if (n > 0) {
                    fill += (size_t)n;
                    size_t o = 0;
                    for (; o + 188 <= fill; o += 188) {
                        if (buf[o] != 0x47) { size_t k = o + 1; while (k < fill && buf[k] != 0x47) k++; o = k; if (o + 188 > fill) break; }
                        pthread_mutex_lock(&f->ts_mtx);
                        fmts_sound(&f->mux, buf + o);
                        pthread_mutex_unlock(&f->ts_mtx);
                    }
                    if (o > fill) o = fill;
                    memmove(buf, buf + o, fill - o);
                    fill -= o;
                    t_pkt = now;
                } else if (n == 0) {
                    fprintf(stderr, "[fm] ffmpeg ended, starting it again\n");
                    rxfm_enc_stop(f);
                }
            }
        } else usleep(10000);
        now = now_sec();
        if (now - t_stat >= 0.5) {
            const double dt = now - t_stat, ru = rxfm_cpu(CLOCK_PROCESS_CPUTIME_ID), vc = f->pid > 0 ? rxfm_thread_cpu(f->wthr) : 0, ec = f->pid > 0 ? rxfm_child_cpu(f->pid) + vc : 0;
            const int clk = rxfm_clock_ok(am ? RXAM_FS : RXFM_FS);
            // The transmitter needs the processor to decode its input, and the receiver would only hear this board
            f->pause = tx_lo_is_active();
            if (am && clk && !f->pause) rx_am_fir_back();        // the transmitter switches it off
            pthread_mutex_lock(&g_rxfm_mtx);
            const int lk = f->hold > 0 && t_pkt > 0 && now - t_pkt < 1.0;
            g_rxfm_snap.clock_ok = clk; g_rxfm_snap.paused = f->pause;
            g_rxfm_snap.enc_cpu = ec > enc_cpu ? (ec - enc_cpu) / dt * 100 : 0;
            const double cpu = (ru - last_ru) / dt * 100 + (ec > enc_cpu ? (ec - vc - (enc_cpu - last_vc)) / dt * 100 : 0);
            pthread_mutex_unlock(&g_rxfm_mtx);
            const double mbps = lk ? (double)(ts->ok_pkts - last_pkts) * 188 * 8 / dt / 1e6 : 0;
            last_pkts = ts->ok_pkts; last_ru = ru; enc_cpu = ec; last_vc = vc; t_stat = now;
            if (lk) g_rx_last_stats = now;
            struct rusage u;
            getrusage(RUSAGE_SELF, &u);
            if (now - t_perf >= 0.95) {
                t_perf = now;
                rx_write_perf_file(lk, ts->ok_pkts, 0, 0, mbps, mbps, 0.0, 0.0, 0, 0, 0, cpu, u.ru_maxrss);
            }
            pthread_mutex_lock(&g_web.stats_lock);
            g_web.ts_locked = lk;
            g_web.ok_pkts = ts->ok_pkts; g_web.bad_pkts = 0; g_web.rs_fixes = 0;
            g_web.ts_mbps = g_web.fec_mbps = mbps;
            g_web.pipe_slots_used = g_web.pipe_slots_max = g_web.pipe_slots_cap = 0;
            g_web.pipe_full_stalls = 0;
            g_web.vit_mbps = g_web.stage2_mbps = 0.0;
            g_web.proc_cpu_pct = cpu;
            g_web.rss_kb = u.ru_maxrss;
            pthread_mutex_unlock(&g_web.stats_lock);
        }
    }
    f->stop = 1;
    if (thr) pthread_join(dthr, NULL);
    rxfm_enc_stop(f);
    rxfm_front(NULL, 0, 0);
    pthread_mutex_lock(&g_rxfm_mtx);
    fprintf(stderr, "[fm] %s ATV reception off: %llu pictures, %llu left out, signal lost %llu times, %llu words lost\n",
            name, g_rxfm_snap.pictures, g_rxfm_snap.left_out, g_rxfm_snap.losses, g_rxfm_snap.lost_words);
    g_rxfm_snap.active = g_rxfm_snap.locked = g_rxfm_snap.line_locked = 0;
    g_rxfm_snap.dec_cpu = g_rxfm_snap.enc_cpu = 0;
    pthread_mutex_unlock(&g_rxfm_mtx);
    fmrx_free(f->r); f->r = NULL;
    for (int i = 0; i < RXFM_Q; ++i) { free(f->q[i].yuv); f->q[i].yuv = NULL; }
    free(f->es); f->es = NULL;
    if (was_rt) (void)sched_setscheduler(0, old_pol, &old_sp);
    pthread_mutex_lock(&g_web.stats_lock);
    g_web.ts_locked = 0;
    g_web.ts_mbps = 0.0;
    pthread_mutex_unlock(&g_web.stats_lock);
    if (g_stop) return;
    if (!ok && g_rx_standard == std) g_rx_standard = 0;
    if (restore_blk) {
        if (in->use_dma) iio_dma_close(&in->dma);
        in->use_dma = 0;
        if (iio_dma_open(&in->dma, "cf-ad9361-lpc", 0, restore_blk, 6) == 0) {
            in->use_dma = 1;
            g_rx_dma_ring_bytes = in->dma.num_blocks * in->dma.block_size;
        } else {
            fprintf(stderr, "[fm] ERROR: cannot reopen the RX DMA (errno=%d)\n", errno);
            g_stop = 1;
        }
    }
    fpga_apply_ctrl(fpga, fpga->gi_sel, fpga->decim3);
    g_gi_search_restart = 1;
}
#endif
