// ============================================================================
// LibreSDR Real-Time DVB-T 2K QPSK PL Front-End Bridge (Software Twin of RTL)
// ============================================================================
// Streams raw 16-bit interleaved IQ (cs16 @ 6.857143 MSPS) from stdin (e.g.,
// `iio_readdev -u ip:<sdr-ip> -b 131072 cf-ad9361-lpc voltage0 voltage1`)
// and executes the exact 4-block PL algorithm of rtl/dvbt_rx_core.v:
//   1. 2048-sample delay-and-correlate GI sync + fractional CFO & SFO tracker
//   2. 2K FFT (FFTW3 single-precision)
//   3. Integer CFO (+/-40 bins via 45 continual pilots) + scattered-pilot
//      l mod 4 sync + slope-compensated CSI-weighted linear pilot equalizer
//   4. 2K symbol de-interleaver (H / H_inv) + QPSK I1 bit de-interleaver
// Emits packed int8 soft bits [X0, Y0, X1, Y1, ...] continuously on stdout for
// `dvbt_rx_daemon` (either local or piped over SSH/TCP to LibreSDR ARM NEON).
//
// Build:
//   g++ -O3 -march=native -Wall -Wextra -Werror sw/pl_demod_live.cpp -lfftw3f -lm -o sw/pl_demod_live
// ============================================================================

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <fftw3.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int) { g_stop = 1; }

// 16 MB (4M IQ samples = ~580 ms @ 6.857 MSPS) async stdin ring buffer so
// `iio_readdev` NEVER blocks on stdout pipe backpressure!
static constexpr size_t IQ_RING_SAMPS = 4 * 1024 * 1024;
struct IqRing {
    std::vector<int16_t> buf;
    pthread_mutex_t mtx;
    pthread_cond_t  not_empty;
    pthread_cond_t  not_full;
    size_t rd = 0, wr = 0, used = 0;
    bool eof = false;
    FILE* fin = nullptr;

    IqRing() : buf(IQ_RING_SAMPS * 2) {
        pthread_mutex_init(&mtx, nullptr);
        pthread_cond_init(&not_empty, nullptr);
        pthread_cond_init(&not_full, nullptr);
    }
    ~IqRing() {
        pthread_mutex_destroy(&mtx);
        pthread_cond_destroy(&not_empty);
        pthread_cond_destroy(&not_full);
    }
};

static void* iq_reader_fn(void* arg) {
    IqRing* r = static_cast<IqRing*>(arg);
    std::vector<int16_t> tmp(32768 * 2);
    while (!g_stop) {
        size_t got = std::fread(tmp.data(), sizeof(int16_t) * 2, 32768, r->fin);
        if (got == 0) break;
        pthread_mutex_lock(&r->mtx);
        while (r->used + got > IQ_RING_SAMPS && !g_stop) {
            pthread_cond_wait(&r->not_full, &r->mtx);
        }
        if (g_stop) {
            pthread_mutex_unlock(&r->mtx);
            break;
        }
        size_t first = std::min(got, IQ_RING_SAMPS - r->wr);
        std::memcpy(&r->buf[r->wr * 2], tmp.data(), first * 4);
        if (got > first) {
            std::memcpy(&r->buf[0], tmp.data() + first * 2, (got - first) * 4);
        }
        r->wr = (r->wr + got) % IQ_RING_SAMPS;
        r->used += got;
        pthread_cond_signal(&r->not_empty);
        pthread_mutex_unlock(&r->mtx);
    }
    pthread_mutex_lock(&r->mtx);
    r->eof = true;
    pthread_cond_signal(&r->not_empty);
    pthread_mutex_unlock(&r->mtx);
    return nullptr;
}

static constexpr int N_FFT    = 2048;
static constexpr int K_MAX    = 1704;
static constexpr int K_NUM    = K_MAX + 1; // 1705
static constexpr int K_DC     = 852;
static constexpr int BASE_BIN = (N_FFT / 2) - K_DC; // 172
static constexpr int N_DATA   = 1512;
static constexpr float PI_F   = 3.14159265358979323846f;
static constexpr float TWO_PI = 6.28318530717958647692f;

static constexpr std::array<int, 45> CONTINUAL_PILOTS = {
    0, 48, 54, 87, 141, 156, 192, 201, 255, 279, 282, 333, 432, 450, 483,
    525, 531, 618, 636, 714, 759, 765, 780, 804, 873, 888, 918, 939, 942,
    969, 984, 1050, 1101, 1107, 1110, 1137, 1140, 1146, 1206, 1269, 1323,
    1377, 1491, 1683, 1704
};

static constexpr std::array<int, 17> TPS_CARRIERS = {
    34, 50, 209, 346, 413, 569, 595, 688, 790,
    901, 1073, 1219, 1262, 1286, 1469, 1594, 1687
};

struct DvbtTables {
    float prbs[K_NUM];
    int   H_perm[N_DATA];
    int   data_idx[4][N_DATA];
    int   sp_idx[4][143];
    int   sp_cnt[4];

    DvbtTables() {
        // ETSI EN 300 744 Section 4.5.2 PRBS w_k (+1/-1)
        uint8_t reg[11];
        std::fill(std::begin(reg), std::end(reg), 1);
        for (int k = 0; k < K_NUM; ++k) {
            prbs[k] = reg[10] ? -1.0f : 1.0f;
            uint8_t fb = reg[10] ^ reg[8];
            for (int i = 10; i > 0; --i) reg[i] = reg[i - 1];
            reg[0] = fb;
        }

        // ETSI EN 300 744 Section 4.3.4.2 2K H(q)
        const int bit_map[10] = {4, 3, 9, 6, 2, 8, 1, 5, 7, 0};
        int q = 0;
        int rp = 0;
        for (int i = 0; i < 2048; ++i) {
            if (i == 0 || i == 1) rp = 0;
            else if (i == 2) rp = 1;
            else {
                int msb = ((rp >> 0) ^ (rp >> 3)) & 1;
                rp = (rp >> 1) | (msb << 9);
            }
            int r = 0;
            for (int b = 0; b < 10; ++b) {
                if ((rp >> b) & 1) r |= (1 << bit_map[b]);
            }
            int h_val = ((i & 1) << 10) | r;
            if (h_val < N_DATA) H_perm[q++] = h_val;
        }

        // Precompute scattered pilot & data carrier index tables for l mod 4 in 0..3
        bool is_excl[K_NUM] = {};
        for (int k : CONTINUAL_PILOTS) is_excl[k] = true;
        for (int k : TPS_CARRIERS)     is_excl[k] = true;

        for (int lm = 0; lm < 4; ++lm) {
            int sc = 0, dc = 0;
            for (int k = 0; k < K_NUM; ++k) {
                bool is_sp = ((k % 12) == (3 * lm));
                if (is_sp) sp_idx[lm][sc++] = k;
                if (!is_sp && !is_excl[k]) data_idx[lm][dc++] = k;
            }
            sp_cnt[lm] = sc;
        }
    }
};

static inline int8_t sat8(float x) {
    int v = static_cast<int>(std::lrintf(x));
    if (v > 127) return 127;
    if (v < -127) return -127;
    return static_cast<int8_t>(v);
}

static inline float wrap_pi(float a) {
    while (a >  PI_F) a -= TWO_PI;
    while (a < -PI_F) a += TWO_PI;
    return a;
}

// 33-tap Kaiser-windowed (beta=6.5, >60 dB stopband) lowpass FIR for 3x decimation
// (6.857143 MSPS -> 2.285714 MSPS, fc = 0.160 * Fs = 1.097 MHz, passes +/-0.952 MHz 2K DVB-T flat)
static constexpr int DECIM_TAPS = 33;
static void build_decim3_fir(float h[DECIM_TAPS]) {
    auto bessel_i0 = [](double x) {
        double sum = 1.0, term = 1.0;
        for (int k = 1; k <= 20; ++k) {
            term *= (x * x) / (4.0 * k * k);
            sum += term;
        }
        return sum;
    };
    const double fc = 0.158; // normalized to Fs (0.158 * 6.857 = 1.083 MHz; stopband starts 1.334 MHz)
    const double beta = 6.5;
    const double denom = bessel_i0(beta);
    const int M = DECIM_TAPS - 1;
    double sum = 0.0;
    for (int n = 0; n < DECIM_TAPS; ++n) {
        double t = n - 0.5 * M;
        double sinc = (std::fabs(t) < 1e-9) ? 2.0 * fc : std::sin(2.0 * PI_F * fc * t) / (PI_F * t);
        double u = 2.0 * n / M - 1.0;
        double win = bessel_i0(beta * std::sqrt(std::max(0.0, 1.0 - u * u))) / denom;
        h[n] = static_cast<float>(sinc * win);
        sum += h[n];
    }
    for (int n = 0; n < DECIM_TAPS; ++n) h[n] = static_cast<float>(h[n] / sum);
}

static int read_decim_file(const char* path, int fallback) {
    if (!path || !path[0]) return fallback;
    FILE* f = std::fopen(path, "r");
    if (!f) return fallback;
    int val = fallback;
    if (std::fscanf(f, "%d", &val) != 1 || (val != 1 && val != 3)) val = fallback;
    std::fclose(f);
    return val;
}

int main(int argc, char** argv) {
    const char* in_path  = "-";
    const char* out_path = "-";
    const char* decim_ctrl = "";
    int gi_sel = 0; // 0=1/32, 1=1/16, 2=1/8, 3=1/4
    int decim  = 1; // 1=native 6MHz, 3=3x digital decimation (2MHz BW @ 6.857 MSPS shared clock)

    int opt;
    while ((opt = getopt(argc, argv, "i:o:g:d:D:h")) != -1) {
        switch (opt) {
            case 'i': in_path    = optarg; break;
            case 'o': out_path   = optarg; break;
            case 'g': gi_sel     = std::atoi(optarg) & 3; break;
            case 'd': decim      = (std::atoi(optarg) == 3) ? 3 : 1; break;
            case 'D': decim_ctrl = optarg; break;
            default:
                std::fprintf(stderr, "Usage: %s [-i in.cs16|-] [-o out.s8|-] [-g 0..3] [-d 1|3] [-D ctrl_file]\n", argv[0]);
                return 1;
        }
    }
    if (decim_ctrl[0]) decim = read_decim_file(decim_ctrl, decim);

    std::signal(SIGINT, on_sig);
    std::signal(SIGTERM, on_sig);
    std::signal(SIGPIPE, SIG_IGN);

    FILE* fin  = (std::strcmp(in_path, "-")  == 0) ? stdin  : std::fopen(in_path, "rb");
    FILE* fout = (std::strcmp(out_path, "-") == 0) ? stdout : std::fopen(out_path, "wb");
    if (!fin || !fout) { std::perror("fopen"); return 1; }
#ifdef F_SETPIPE_SZ
    if (fin == stdin)   (void)fcntl(STDIN_FILENO,  F_SETPIPE_SZ, 1048576);
    if (fout == stdout) (void)fcntl(STDOUT_FILENO, F_SETPIPE_SZ, 1048576);
#endif

    const int Ng   = 64 << gi_sel; // 64, 128, 256, 512
    const int Nsym = N_FFT + Ng;
    const int backoff = Ng / 2;    // Center FFT window in middle of GI

    DvbtTables tbl;

    // FFTW 2K single-precision plan
    fftwf_complex* fft_in  = fftwf_alloc_complex(N_FFT);
    fftwf_complex* fft_out = fftwf_alloc_complex(N_FFT);
    fftwf_plan plan = fftwf_plan_dft_1d(N_FFT, fft_in, fft_out, FFTW_FORWARD, FFTW_MEASURE);

    // GI delay-and-correlate state
    std::vector<std::complex<float>> delay_line(N_FFT, {0.0f, 0.0f});
    std::vector<std::complex<float>> prod_ring(Ng, {0.0f, 0.0f});
    std::vector<float> pwr_ring(Ng, 0.0f);
    std::vector<float> avg_mag(Nsym, 0.0f);
    std::vector<std::complex<float>> avg_corr(Nsym, {0.0f, 0.0f});
    std::vector<std::complex<float>> sym_buf(N_FFT);

    int delay_ptr = 0;
    int gi_ptr    = 0;
    std::complex<float> sum_prod(0.0f, 0.0f);
    float sum_pwr = 0.0f;

    int sym_cnt     = 0;
    int gi_locked   = 0;
    int gi_good_cnt = 0;
    int gi_bad_cnt  = 0;
    int win_emit_idx = 0;
    int emit_active  = 0;

    // Fractional CFO NCO
    double nco_phase = 0.0;
    double cfo_rad   = 0.0; // rad/sample

    // Frequency-domain EQ / ICFO / l_mod4 state
    bool eq_locked = false;
    int  icfo_bins = 0;
    int  l_mod4    = 0;
    int  acq_syms  = 0;
    std::vector<std::complex<float>> prev_Y(N_FFT, {0.0f, 0.0f});
    std::vector<std::complex<float>> cp_diff_acc(N_FFT, {0.0f, 0.0f});
    std::vector<float> cp_pwr_acc(N_FFT, 0.0f);
    float sp_pwr_acc[4] = {0, 0, 0, 0};
    int   sp_acq_syms   = 0;
    bool  icfo_locked   = false;

    std::vector<std::complex<float>> Y_shift(N_FFT);
    std::vector<std::complex<float>> Y_act(K_NUM);
    std::vector<std::complex<float>> H_est(K_NUM);
    std::vector<std::complex<float>> csi_sym(N_DATA);
    std::vector<std::complex<float>> deint_sym(N_DATA);
    int8_t b0[N_DATA], b1[N_DATA];
    int8_t out_soft[N_DATA * 2];

    uint64_t total_syms = 0;
    uint64_t total_samples = 0;

    IqRing iq_ring;
    iq_ring.fin = fin;
    pthread_t reader_tid;
    pthread_create(&reader_tid, nullptr, iq_reader_fn, &iq_ring);

    std::vector<int16_t> iq_buf(16384 * 2);

    float decim_h[DECIM_TAPS];
    build_decim3_fir(decim_h);
    std::complex<float> fir_hist[DECIM_TAPS] = {};
    int fir_pos = 0;
    int decim_phase = 0;
    int ctrl_poll_cnt = 0;
    std::fprintf(stderr, "[pl_live] Starting RX demod (decim=%dx, ctrl=%s)\n",
                 decim, decim_ctrl[0] ? decim_ctrl : "none");

    while (!g_stop) {
        if (decim_ctrl[0] && (++ctrl_poll_cnt >= 40)) {
            ctrl_poll_cnt = 0;
            int nd = read_decim_file(decim_ctrl, decim);
            if (nd != decim) {
                decim = nd;
                decim_phase = 0;
                gi_locked = 0;
                gi_good_cnt = 0;
                gi_bad_cnt = 0;
                icfo_locked = false;
                eq_locked = false;
                emit_active = 0;
                std::fill(avg_mag.begin(), avg_mag.end(), 0.0f);
                std::fill(avg_corr.begin(), avg_corr.end(), std::complex<float>(0, 0));
                std::fprintf(stderr, "[pl_live] Live RX decimation switched -> %dx (%s BW @ fixed 6.857 MSPS)\n",
                             decim, (decim == 3) ? "2 MHz" : "6 MHz");
            }
        }
        size_t got = 0;
        pthread_mutex_lock(&iq_ring.mtx);
        while (iq_ring.used == 0 && !iq_ring.eof && !g_stop) {
            pthread_cond_wait(&iq_ring.not_empty, &iq_ring.mtx);
        }
        if (iq_ring.used > 0) {
            got = std::min(iq_ring.used, static_cast<size_t>(16384));
            size_t first = std::min(got, IQ_RING_SAMPS - iq_ring.rd);
            std::memcpy(iq_buf.data(), &iq_ring.buf[iq_ring.rd * 2], first * 4);
            if (got > first) {
                std::memcpy(iq_buf.data() + first * 2, &iq_ring.buf[0], (got - first) * 4);
            }
            iq_ring.rd = (iq_ring.rd + got) % IQ_RING_SAMPS;
            iq_ring.used -= got;
            pthread_cond_signal(&iq_ring.not_full);
        }
        pthread_mutex_unlock(&iq_ring.mtx);
        if (got == 0) break;

        for (size_t n = 0; n < got; ++n) {
            std::complex<float> x(static_cast<float>(iq_buf[2 * n]),
                                  static_cast<float>(iq_buf[2 * n + 1]));
            if (decim == 3) {
                fir_hist[fir_pos] = x;
                if (++fir_pos >= DECIM_TAPS) fir_pos = 0;
                if (++decim_phase < 3) continue;
                decim_phase = 0;
                float acc_r = 0.0f, acc_i = 0.0f;
                int p = fir_pos;
                for (int k = 0; k < DECIM_TAPS; ++k) {
                    acc_r += decim_h[k] * fir_hist[p].real();
                    acc_i += decim_h[k] * fir_hist[p].imag();
                    if (++p >= DECIM_TAPS) p = 0;
                }
                x = std::complex<float>(acc_r, acc_i);
            }
            total_samples++;

            // 1. Delay-and-correlate over N_FFT = 2048, moving window Ng
            std::complex<float> xd = delay_line[delay_ptr];
            delay_line[delay_ptr] = x;
            if (++delay_ptr >= N_FFT) delay_ptr = 0;

            std::complex<float> prod = x * std::conj(xd);
            float pwr = 0.5f * (std::norm(x) + std::norm(xd));

            sum_prod += prod - prod_ring[gi_ptr];
            sum_pwr  += pwr  - pwr_ring[gi_ptr];
            prod_ring[gi_ptr] = prod;
            pwr_ring[gi_ptr]  = pwr;
            if (++gi_ptr >= Ng) gi_ptr = 0;

            // Update exponential average at current symbol offset
            float mag = std::abs(sum_prod);
            avg_mag[sym_cnt]  = 0.75f * avg_mag[sym_cnt]  + 0.25f * mag;
            avg_corr[sym_cnt] = 0.75f * avg_corr[sym_cnt] + 0.25f * sum_prod;

            // Apply fractional CFO derotation and collect 2048-sample FFT window
            if (gi_locked) {
                // Start collecting 2048 samples at sym_cnt == (Ng - backoff) .. (Nsym - 1 - backoff)
                const int win_start = Ng - backoff;
                if (sym_cnt == win_start) {
                    emit_active = 1;
                    win_emit_idx = 0;
                }
                if (emit_active) {
                    float c = static_cast<float>(std::cos(-nco_phase));
                    float s = static_cast<float>(std::sin(-nco_phase));
                    std::complex<float> rot(c, s);
                    sym_buf[win_emit_idx++] = x * rot;
                    if (win_emit_idx == N_FFT) {
                        emit_active = 0;

                        // 2. Run 2K FFT and fftshift
                        for (int k = 0; k < N_FFT; ++k) {
                            fft_in[k][0] = sym_buf[k].real();
                            fft_in[k][1] = sym_buf[k].imag();
                        }
                        fftwf_execute(plan);
                        for (int k = 0; k < N_FFT; ++k) {
                            int sk = (k + N_FFT / 2) & (N_FFT - 1);
                            Y_shift[sk] = std::complex<float>(fft_out[k][0], fft_out[k][1]);
                        }

                        total_syms++;

                        // 3a. Integer CFO acquisition via 45 continual pilots
                        if (!icfo_locked) {
                            if (acq_syms > 0) {
                                for (int k = 0; k < N_FFT; ++k) {
                                    cp_diff_acc[k] += Y_shift[k] * std::conj(prev_Y[k]);
                                    cp_pwr_acc[k]  += std::norm(Y_shift[k]);
                                }
                            }
                            prev_Y = Y_shift;
                            acq_syms++;
                            if (acq_syms >= 12) {
                                int best_dk = 0;
                                float best_coh = -1.0f;
                                for (int dk = -40; dk <= 40; ++dk) {
                                    float acc = 0.0f;
                                    for (int cp : CONTINUAL_PILOTS) {
                                        int b = BASE_BIN + cp + dk;
                                        acc += std::abs(cp_diff_acc[b]) / (cp_pwr_acc[b] + 1e-6f);
                                    }
                                    if (acc > best_coh) {
                                        best_coh = acc;
                                        best_dk = dk;
                                    }
                                }
                                if (best_coh / 45.0f > 0.65f) {
                                    icfo_bins = best_dk;
                                    icfo_locked = true;
                                    sp_acq_syms = 0;
                                    std::fill(std::begin(sp_pwr_acc), std::end(sp_pwr_acc), 0.0f);
                                } else {
                                    acq_syms = 0;
                                    std::fill(cp_diff_acc.begin(), cp_diff_acc.end(), std::complex<float>(0, 0));
                                    std::fill(cp_pwr_acc.begin(), cp_pwr_acc.end(), 0.0f);
                                }
                            }
                        } else {
                            // Extract 1705 active carriers
                            for (int k = 0; k < K_NUM; ++k) {
                                Y_act[k] = Y_shift[BASE_BIN + icfo_bins + k];
                            }

                            // Fine fractional CFO tracking + lock supervision using 45 continual pilots!
                            std::complex<float> cp_phase_acc(0.0f, 0.0f);
                            float cp_pwr_sum = 0.0f;
                            for (int cp : CONTINUAL_PILOTS) {
                                int b = BASE_BIN + icfo_bins + cp;
                                cp_phase_acc += Y_shift[b] * std::conj(prev_Y[b]);
                                cp_pwr_sum   += std::norm(Y_shift[b]);
                            }
                            prev_Y = Y_shift;
                            float cp_coh_now = std::abs(cp_phase_acc) / (cp_pwr_sum + 1e-6f);
                            if (eq_locked && cp_coh_now < 0.25f) {
                                if (++gi_bad_cnt >= 10) {
                                    std::fprintf(stderr, "[pl_live] Pilot coherence lost (%.2f) — re-acquiring...\n", cp_coh_now);
                                    gi_locked = 0;
                                    gi_good_cnt = 0;
                                    icfo_locked = false;
                                    eq_locked = false;
                                    emit_active = 0;
                                }
                            } else {
                                // Subtract exact integer-carrier GI phase jump 2*pi*icfo*(Ng/N_FFT)
                                float cp_ang = wrap_pi(std::arg(cp_phase_acc) - TWO_PI * static_cast<float>(icfo_bins) * static_cast<float>(Ng) / static_cast<float>(N_FFT));
                                cfo_rad += 0.04 * (static_cast<double>(cp_ang) / static_cast<double>(Nsym));
                            }

                            if (!eq_locked) {
                                // 3b. Scattered pilot l mod 4 acquisition
                                for (int lm = 0; lm < 4; ++lm) {
                                    int cur_lm = (lm + sp_acq_syms) & 3;
                                    float psum = 0.0f;
                                    for (int m = 0; m < tbl.sp_cnt[cur_lm]; ++m) {
                                        psum += std::norm(Y_act[tbl.sp_idx[cur_lm][m]]);
                                    }
                                    sp_pwr_acc[lm] += psum / static_cast<float>(tbl.sp_cnt[cur_lm]);
                                }
                                sp_acq_syms++;
                                if (sp_acq_syms >= 8) {
                                    int best_l0 = 0;
                                    for (int lm = 1; lm < 4; ++lm) {
                                        if (sp_pwr_acc[lm] > sp_pwr_acc[best_l0]) best_l0 = lm;
                                    }
                                    l_mod4 = (best_l0 + sp_acq_syms) & 3;
                                    eq_locked = true;
                                    std::fprintf(stderr, "[pl_live] LOCKED @ %.2f ms: icfo=%+d bins, frac_cfo=%+.1f Hz, l_mod4=%d\n",
                                                 total_samples / 6857.143, icfo_bins,
                                                 cfo_rad * (6857142.857 / TWO_PI), l_mod4);
                                }
                            } else {
                                // 3c. Slope-compensated CSI-weighted linear scattered-pilot equalizer
                                const int sc = tbl.sp_cnt[l_mod4];
                                const int* sp = tbl.sp_idx[l_mod4];

                                std::complex<float> h_sp[143];
                                for (int m = 0; m < sc; ++m) {
                                    int k = sp[m];
                                    h_sp[m] = Y_act[k] * (0.75f * tbl.prbs[k]);
                                }

                                // Estimate linear phase slope across scattered pilots (spacing 12)
                                std::complex<float> slope_acc(0.0f, 0.0f);
                                for (int m = 0; m < sc - 1; ++m) {
                                    slope_acc += h_sp[m + 1] * std::conj(h_sp[m]);
                                }
                                float slope = std::arg(slope_acc) / 12.0f;

                                // Derotate scattered pilots & active carriers so linear interp has 0 chord loss
                                std::complex<float> step_rot(std::cos(-slope), std::sin(-slope));
                                std::complex<float> cur_rot(1.0f, 0.0f);
                                for (int k = 0; k < K_NUM; ++k) {
                                    Y_act[k] *= cur_rot;
                                    cur_rot *= step_rot;
                                }
                                for (int m = 0; m < sc; ++m) {
                                    int k = sp[m];
                                    h_sp[m] = Y_act[k] * (0.75f * tbl.prbs[k]);
                                }

                                // Linear interpolation across scattered pilots (edge-clamped)
                                for (int k = 0; k < sp[0]; ++k) H_est[k] = h_sp[0];
                                for (int m = 0; m < sc - 1; ++m) {
                                    int k0 = sp[m];
                                    std::complex<float> h0 = h_sp[m];
                                    std::complex<float> dh = (h_sp[m + 1] - h0) * (1.0f / 12.0f);
                                    for (int d = 0; d < 12; ++d) {
                                        H_est[k0 + d] = h0 + dh * static_cast<float>(d);
                                    }
                                }
                                for (int k = sp[sc - 1]; k < K_NUM; ++k) H_est[k] = h_sp[sc - 1];

                                // Matched-filter CSI-weighted equalization: Y * conj(H)
                                const int* didx = tbl.data_idx[l_mod4];
                                float pwr_sum = 0.0f;
                                for (int q = 0; q < N_DATA; ++q) {
                                    int k = didx[q];
                                    std::complex<float> z = Y_act[k] * std::conj(H_est[k]);
                                    csi_sym[q] = z;
                                    pwr_sum += std::norm(z);
                                }
                                float rms = std::sqrt(pwr_sum / static_cast<float>(N_DATA) + 1e-12f);
                                float scale = 64.0f / rms;

                                // 4. 2K Symbol de-interleaver (even vs odd)
                                if ((l_mod4 & 1) == 0) {
                                    for (int q = 0; q < N_DATA; ++q) deint_sym[q] = csi_sym[tbl.H_perm[q]];
                                } else {
                                    for (int q = 0; q < N_DATA; ++q) deint_sym[tbl.H_perm[q]] = csi_sym[q];
                                }

                                // QPSK soft demap + I1 bit de-interleaver (+63 mod 126 per 126-bit block)
                                for (int q = 0; q < N_DATA; ++q) {
                                    b0[q] = sat8(deint_sym[q].real() * scale);
                                    b1[q] = sat8(deint_sym[q].imag() * scale);
                                }
                                for (int blk = 0; blk < 12; ++blk) {
                                    int base = blk * 126;
                                    for (int w = 0; w < 126; ++w) {
                                        int q = base + w;
                                        int q1 = base + ((w + 63) % 126);
                                        out_soft[2 * q]     = b0[q];
                                        out_soft[2 * q + 1] = b1[q1];
                                    }
                                }

                                if (std::fwrite(out_soft, 1, N_DATA * 2, fout) != N_DATA * 2) {
                                    g_stop = 1;
                                    break;
                                }

                                l_mod4 = (l_mod4 + 1) & 3;
                            }
                        }
                    }
                }
            }

            nco_phase += cfo_rad;
            if (nco_phase >  PI_F) nco_phase -= TWO_PI;
            if (nco_phase < -PI_F) nco_phase += TWO_PI;

            // End-of-symbol GI peak tracking & SFO adjustment
            if (++sym_cnt >= Nsym) {
                sym_cnt = 0;

                // Recompute exact sum_prod/sum_pwr once per symbol (zero FP drift over hours!)
                sum_prod = {0.0f, 0.0f};
                sum_pwr  = 0.0f;
                for (int i = 0; i < Ng; ++i) {
                    sum_prod += prod_ring[i];
                    sum_pwr  += pwr_ring[i];
                }

                // Locate correlation peak in [0 .. Nsym-1]
                int peak_idx = 0;
                float peak_val = avg_mag[0];
                float mean_val = 0.0f;
                for (int i = 0; i < Nsym; ++i) {
                    mean_val += avg_mag[i];
                    if (avg_mag[i] > peak_val) {
                        peak_val = avg_mag[i];
                        peak_idx = i;
                    }
                }
                mean_val /= static_cast<float>(Nsym);
                float ratio = peak_val / (mean_val + 1e-6f);

                if (!gi_locked) {
                    if (ratio > 3.5f) {
                        if (++gi_good_cnt >= 6) {
                            // Snap symbol counter so correlation peak sits at Nsym - 1
                            // (end of symbol: [0..Ng-1] = GI, [Ng..Nsym-1] = useful 2048 body)
                            int target = Nsym - 1;
                            int shift = peak_idx - target;
                            if (shift < 0) shift += Nsym;
                            sym_cnt = (Nsym - shift) % Nsym;
                            // Initialize fractional CFO from GI correlation angle
                            float ang = std::arg(avg_corr[peak_idx]);
                            cfo_rad = static_cast<double>(ang) / static_cast<double>(N_FFT);
                            gi_locked = 1;
                            gi_bad_cnt = 0;
                            emit_active = 0;
                            icfo_locked = false;
                            eq_locked = false;
                            acq_syms = 0;
                            std::fill(cp_diff_acc.begin(), cp_diff_acc.end(), std::complex<float>(0, 0));
                            std::fill(cp_pwr_acc.begin(), cp_pwr_acc.end(), 0.0f);
                            std::fill(avg_mag.begin(), avg_mag.end(), 0.0f);
                        }
                    } else {
                        gi_good_cnt = 0;
                    }
                } else {
                    if (ratio < 2.2f) {
                        if (++gi_bad_cnt >= 25) {
                            std::fprintf(stderr, "[pl_live] Signal lost (ratio=%.2f) — re-acquiring...\n", ratio);
                            gi_locked = 0;
                            gi_good_cnt = 0;
                            icfo_locked = false;
                            eq_locked = false;
                            emit_active = 0;
                        }
                    } else {
                        gi_bad_cnt = 0;
                        // Coarse fractional CFO loop when EQ not yet locked
                        if (!eq_locked) {
                            float ang = std::arg(avg_corr[peak_idx]);
                            double target_cfo = static_cast<double>(ang) / static_cast<double>(N_FFT);
                            cfo_rad += 0.15 * (target_cfo - cfo_rad);
                        }
                        // Slow SFO symbol-boundary tracking; if buffer drop jumped peak >= 16 samples, re-acquire immediately!
                        int target = Nsym - 1;
                        int err = peak_idx - target;
                        if (err >  Nsym / 2) err -= Nsym;
                        if (err < -Nsym / 2) err += Nsym;
                        if (std::abs(err) >= 16) {
                            std::fprintf(stderr, "[pl_live] IQ buffer jump (err=%+d samp) — fast re-acquire!\n", err);
                            gi_locked = 0;
                            gi_good_cnt = 0;
                            icfo_locked = false;
                            eq_locked = false;
                            emit_active = 0;
                            std::fill(avg_mag.begin(), avg_mag.end(), 0.0f);
                        } else if (err >= 4) {
                            sym_cnt = Nsym - 1; // delay next symbol by 1 sample
                            std::fill(avg_mag.begin(), avg_mag.end(), 0.0f);
                        } else if (err <= -4) {
                            sym_cnt = 1;        // advance next symbol by 1 sample
                            std::fill(avg_mag.begin(), avg_mag.end(), 0.0f);
                        }
                    }
                }
            }
        }
        std::fflush(fout);
    }

    g_stop = 1;
    pthread_mutex_lock(&iq_ring.mtx);
    pthread_cond_broadcast(&iq_ring.not_full);
    pthread_mutex_unlock(&iq_ring.mtx);
    pthread_join(reader_tid, nullptr);
    fftwf_destroy_plan(plan);
    fftwf_free(fft_in);
    fftwf_free(fft_out);
    if (fin != stdin) std::fclose(fin);
    if (fout != stdout) std::fclose(fout);
    return 0;
}
