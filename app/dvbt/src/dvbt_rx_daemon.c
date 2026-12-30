// ============================================================================
// LibreSDR Real-Time DVB-T PS-Side Streaming FEC, UDP & Web Monitor Daemon
// ============================================================================
// Consumes packed 8-bit signed soft bits [X0, Y0, X1, Y1, ...] from the FPGA
// PL pipeline (via stdin pipe from `iio_readdev` or a file) and performs:
//   1. K=7 rate-1/2 Viterbi (ARM Cortex-A9 NEON SIMD butterfly kernel on ARM,
//      bit-exact scalar butterfly fallback on x86_64)
//   2. Sliding 0x47 / 0xB8 superframe sync acquisition & lock supervision
//   3. Forney convolutional byte de-interleaver (I=12, M=17)
//   4. Shortened Reed-Solomon RS(204,188) error correction (t=8)
//   5. DVB-T PRBS energy descrambler (1 + X^14 + X^15, init 0x00A9)
//   6. Outputs:
//        - Raw UDP MPEG-TS (7 x 188 = 1316 B/datagram) via -u ip:port
//        - Built-in HTTP Web UI + REST RF control + live /stream.ts for
//          in-browser mpegts.js video monitoring (no VLC/OBS needed) via -w port
//        - Optional .ts file recording via -o file.ts
//   7. Optional /dev/mem AXI4-Lite control & telemetry for rtl/dvbt_rx_axi.v
//
// Cross-compile for LibreSDR:
//   arm-linux-gnueabihf-gcc -O3 -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard
//       -static -Wall -Wextra -Werror sw/dvbt_rx_daemon.c -lpthread -o sw/dvbt_rx_daemon_arm
// ============================================================================

#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "dvbt_auth.h"
#include "dvbt_tps.h"
#include "dvbt_gi_search.h"
#include "dvbt_gain_hold.h"
#include "dvbt_auto.h"
#include "dvbt_detect.h"
#include "dvbt_devname.h"
#include "dvbt_clock.h"
#include "dvbt_amfir.h"
#include "dvbt_narrow.h"
#include "dvbt_afc.h"

// Narrow channels (62.5 to 667 kHz, dvbt_narrow.h): CAP_VER bit 9 of the receive core. Their symbols are
// long, so the times that wait for symbols, TPS frames or packets are multiplied by g_rx_stretch
// (1 MHz over the width; 1 for the widths of 1 MHz and more).
static int    g_rx_narrow  = 0;
static int    g_rx_cic_low = 0;      // CAP_VER bit 11: 667 kHz, and 1 MHz on the clock of 6 MHz
static double g_rx_stretch = 1.0;
static volatile int g_rx_fine = 1;   // narrow channels: the decimator keeps more bits (dvbt_narrow_fine)
// Narrow channels: the receive LO stands this far from the tuned frequency, where the transmitter was found
// (dvbt_afc.h). Everything that reads the LO back takes it off again (rx_lo_nominal).
static volatile long long g_rx_afc_hz = 0;
// Widths up to 2 MHz: the LO also stands beside the channel, and the FPGA turns the samples back (dvbt_slide.h).
// Set with the LO; fpga_apply_ctrl gives the step to the FPGA.
static int                g_rx_slide_ok   = 0;    // CAP_VER bit 10
static volatile int       g_rx_slide_step = 0;
static volatile long long g_rx_slide_hz   = 0;
static long long rx_lo_nominal(long long lo) { return lo - g_rx_afc_hz - g_rx_slide_hz; }
static long long rx_lo_for(long long freq_hz) { return freq_hz + g_rx_afc_hz + g_rx_slide_hz; }
static pthread_mutex_t g_rx_lo_mtx = PTHREAD_MUTEX_INITIALIZER;   // held while the LO and g_rx_afc_hz change
static uint32_t rx_cic_bits_now(void);
#include "dvbt_slide.h"
#include "iio_dma.h"
#include "dvbt_pts_probe.h"
#include "dvbt_feed.h"
#include "dvbt_asl_rx.h"
#include "dvbt_spectrum_cfg.h"
#include "dvbt_codec.h"
#include "dvbt2_demod.h"
#include "dvbt2_demod_be.h"
#include "dvbt2_search.h"
#include "dvbt2_offset.h"
#include <netdb.h>

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

// ============================================================================
// FPGA AXI4-Lite Control/Telemetry (/dev/mem, rtl/dvbt_rx_axi.v)
// ============================================================================
typedef struct {
    int fd;
    volatile uint32_t* regs;
    uint32_t base;
    int gi_sel;
    int decim3;
    int chan2;        // CTRL[5]: 1 = demodulate RX2 (AD9363 channel 2)
    int chan_sel_ok;  // bitstream supports CTRL[5] (read-back probe in fpga_open)
    int sp_smooth;    // CTRL[10:9]: pilot channel-estimate smoothing, 0=off, 1/2/3 = 3/5/7 taps
    int smooth_ok;    // bitstream supports CTRL[10:9] (read-back probe in fpga_open)
    int hw_fec_ok;    // CAP_VER[2]: bitstream includes Phase 2 HW RX FEC core
    int mer_ok;       // CAP_VER[3]: bitstream has the MER telemetry registers 0x30..0x3C
    int tps_ok;       // CAP_VER[4]: bitstream decodes TPS (registers 0x40..0x48)
    int all_rates_ok; // CAP_VER[5]: HW FEC decodes code rates 1/2 .. 7/8 (CTRL[13:11], STATUS[22:20])
    int qam_ok;       // CAP_VER[6]: HW FEC decodes 16-QAM and 64-QAM (CTRL[15:14])
    int hw_fec_en;    // CTRL[6]: 1 = HW FEC 188B MPEG-TS DMA mode active
    int fec_rate_23;  // CTRL[7]: 0 = Rate 1/2, 1 = Rate 2/3
    int fec_auto;     // CTRL[8]: 1 = HW auto-search of the code rate (1/2 <-> 2/3; all five with CAP_VER[5])
    int fec_auto_default; // fec_auto as configured; TPS turns the search off while it knows the rate
    int t2_ok;        // CAP_VER[7]: DVB-T2 front end (CTRL[16], registers 0x4C..0x5C)
    int t2be_ok;      // CAP_T2BE_BIT: DVB-T2 hardware back end (REG_T2BE_*)
} FpgaCtrl;

// Pilot smoothing requested on the command line / API, in taps (1 = off, 3, 5, 7)
static volatile int g_pilot_taps = 5;

// Pre-Viterbi BER totals (defined with pv_ber_chunk), reported in /api/status
static pthread_mutex_t g_pv_mtx;
static uint64_t g_pv_err, g_pv_bits;
static uint64_t g_pv_gen;                     // incremented on lock loss / retune to rebaseline BER window
// CPU telemetry (percent of one core, updated every 0.5 s by stage 2; protected by g_pv_mtx)
static int    g_pv_every = 8;                 // pre-Viterbi BER on 1 chunk in N (-E, 1 = every chunk)
static double g_cpu_main_s;                   // producer thread CPU time (DMA read, depuncture, soft gain)
static double g_cpu_pct_total = -1.0, g_cpu_pct_main, g_cpu_pct_acs, g_cpu_pct_ber, g_cpu_pct_stage2;
static double thread_cpu_s(void) {
    struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
static double proc_cpu_s(void) {
    struct timespec t; clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

// Viterbi soft-decision width (defined with the Viterbi), reported in /api/status
static volatile int g_vit_bits;

// Adaptive soft-bit gain state (defined with soft_gain_apply), protected by g_soft_mtx
static pthread_mutex_t g_soft_mtx = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_soft_target;
static volatile int g_soft_gain_q3;
static double g_soft_mean_ema;

static int pilot_taps_to_sel(int taps) {
    return taps >= 7 ? 3 : taps >= 5 ? 2 : taps >= 3 ? 1 : 0;
}

static int pilot_sel_to_taps(int sel) {
    return sel ? (2 * sel + 1) : 1;
}

// RF input port for the DVB-T demodulator: 1 = RX1, 2 = RX2 (needs chan_sel_ok)
static volatile int g_rf_port = 1;
// Video codec of the received program (dvbt_codec.h): fed by ts_emit_packet, read by the status JSON
static CodecSniff g_rx_codec;

// Repeater feed to the TX daemon on this board (POST /api/repeat; see ts_emit_packet)
#define REPEAT_UDP_PORT 5000
static volatile int g_repeat_out = 0;
static int g_repeat_sock = -1;
static struct sockaddr_in g_repeat_dst;
static volatile uint64_t g_repeat_pkts = 0;

static int repeat_open(void) {
    if (g_repeat_sock >= 0) return 0;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    memset(&g_repeat_dst, 0, sizeof(g_repeat_dst));
    g_repeat_dst.sin_family = AF_INET;
    g_repeat_dst.sin_port = htons(REPEAT_UDP_PORT);
    g_repeat_dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    g_repeat_sock = s;
    return 0;
}
static volatile int g_fec_rate_23 = 0;
// Code rate 3/4, 5/6 or 7/8 (2..4) set from TPS on a CAP_VER[5] bitstream; -1 = none (g_fec_rate_23 applies)
static volatile int g_fec_code_tps = -1;
// Code rate the HW FEC is decoding with while TS-locked (STATUS[22:20], CAP_VER[5]); -1 = unknown
static volatile int g_fec_code_act = -1;
// 1 = the HW FEC in use decodes every code rate (CAP_VER[5] and HW FEC mode)
static volatile int g_fec_all_rates = 0;
// 1 = the HW FEC in use decodes 16-QAM and 64-QAM (CAP_VER[6] and HW FEC mode)
static volatile int g_fec_qam = 0;
// Constellation the receiver demaps (CTRL[15:14]): 0 = QPSK, 1 = 16-QAM, 2 = 64-QAM; set from
// TPS (or the saved lock), back to QPSK on a new channel
static volatile int g_constel = 0;
// DVB-T2 (CAP_VER bit 7; fpga/dvbt/docs/t2_rx_front_end.md, dvbt2_demod.h): the FPGA sends equalized
// symbols, everything after that is software in this daemon (rx_t2_run)
static volatile double g_t2_cfo_hz = 0.0;     // DVB-T2: the signal's offset from the tuned frequency, 0 without lock
static volatile int g_rx_standard = 0;      // 0 = DVB-T, 1 = DVB-T2 (-2, POST /api/config "standard"), 2 = FM ATV, 3 = AM ATV
static volatile int g_t2_icfo_max = 8;      // whole carriers of frequency offset searched either way
                                            // (POST /api/config "t2_icfo_max", 0..40; a carrier is fs/2048)
// -H: the file of -2 -i is a recording of the stream behind the hardware back end (dvbt2_demod_be.h)
static int g_t2_be_file = 0;
typedef struct {
    int active;                 // rx_t2_run is running
    dvbt2_demod_status_t st;
    int icfo, frame_sync;
    uint32_t p1_count, p1_refused, fpga_records, fpga_dropped;
    int be_file;                // the input is a recording of the back end's stream (-H)
    int be_on;                  // the stream in use is the hardware back end's
    uint32_t be_hw_broken, be_hw_p2_dropped, be_hw_flags;   // the back end's own status (t2be_read_status)
} RxT2Snap;
static RxT2Snap g_t2_snap;
static pthread_mutex_t g_t2_mtx = PTHREAD_MUTEX_INITIALIZER;

// Code rate for /api/status and the logs
static const char* fec_rate_text(void) {
    if (g_fec_code_act >= 0) return dvbt_tps_rate_str(g_fec_code_act);
    if (g_fec_code_tps >= 2) return dvbt_tps_rate_str(g_fec_code_tps);
    return g_fec_rate_23 ? "2/3" : "1/2";
}

#define REG_CTRL        (0x00 / 4)
#define REG_MAGIC       (0x04 / 4)
#define REG_STATUS      (0x08 / 4)
#define REG_CFO_INC     (0x0C / 4)
#define REG_CORR_PEAK   (0x10 / 4)
#define REG_SYM_COUNT   (0x14 / 4)
#define REG_DMA_WORDS   (0x18 / 4)
#define REG_FFT_CFG     (0x1C / 4)
#define REG_CAP_VER     (0x20 / 4)
#define REG_TS_OK_PKTS  (0x24 / 4)
#define REG_TS_BAD_PKTS (0x28 / 4)
#define REG_TS_RS_FIXES (0x2C / 4)
#define REG_MER_ZZ      (0x30 / 4)
#define REG_MER_ZH      (0x34 / 4)
#define REG_MER_HH      (0x38 / 4)
#define REG_MER_COUNT   (0x3C / 4)
#define REG_TPS_LO      (0x40 / 4)
#define REG_TPS_MID     (0x44 / 4)
#define REG_TPS_STAT    (0x48 / 4)
#define REG_T2_CFG      (0x4C / 4)   // [7:0] whole carriers of offset (signed), [17:8] P1 threshold, [19:18] dvbt_narrow_cfo_avg, [20] P1 gate
#define REG_T2_STAT     (0x50 / 4)   // [0] frame_sync, [31:16] P1 symbols found
#define REG_T2_P1_PEAK  (0x54 / 4)
#define REG_T2_REC      (0x58 / 4)   // symbol records sent
#define REG_SLIDE       (0x7C / 4)   // [9:0] signed: 1/1024 of the sample rate (rx_slide.v)
#define REG_T2_DROP     (0x5C / 4)   // [15:0] FFT frames not turned into a record, [31:16] P1 detections the gate refused
#define DVBT_MAGIC      0x44564254U
#define CAP_HW_FEC_BIT  (1U << 2)
#define CAP_MER_BIT     (1U << 3)
#define CAP_TPS_BIT     (1U << 4)
#define CAP_ALL_RATES_BIT (1U << 5)
#define CAP_QAM_BIT       (1U << 6)
#define CAP_T2_BIT        (1U << 7)   // DVB-T2 front end: CTRL[16], registers 0x4C..0x5C

// ---------------------------------------------------------------------------------------------
// DVB-T2 hardware back end (rtl/dvbt2_rx_be.v behind the T2 front end).
//
// The registers are those of dvbt_rx_axi.v (CAP_VER bit 8, 0x60..0x78; table and behaviour in
// fpga/dvbt/docs/t2_rx_back_end.md section 8). The definitions below were compared with that
// table; the daemon has never run against the wrapper, in simulation or on a board. Without the
// capability bit t2be_ok is not set, none of the four functions below touches a register and
// the receiver is exactly the one without the back end. Everything that touches these registers
// is in t2be_enable(), t2be_disable(), t2be_is_on() and t2be_read_status(); nothing else in
// this file does.
//
// What the daemon expects of the register set:
//   - a capability bit in CAP_VER
//   - enable = 0: the DMA carries the front end's records of every symbol, as without the back
//     end; enable = 1: it carries the back end's stream (P2 records, FEC block records, frame
//     records), the change made between two records while the core runs
//   - the cfg_* inputs of dvbt2_rx_be (note, section 3); writing them and then enable = 1 is all
//     software does, also when the back end is already on (a change of mode)
//   - enable reads back 0 when the core dropped it (a write to CTRL that stops the receiver)
//   - status: frames broken, P2 records dropped, the two overflow flags
// ---------------------------------------------------------------------------------------------
#define CAP_T2BE_BIT       (1U << 8)    // CAP_VER: the back end is in the bitstream (ENABLE_T2_BE)
#define REG_T2BE_CTRL      (0x60 / 4)   // [0] enable, [1] cfg_p2_fwd, [13:8] cfg_max_iter
#define REG_T2BE_FRAME     (0x64 / 4)   // [2:0] cfg_ppi, [3] cfg_fc, [5:4] cfg_mod, [8:6] cfg_cod,
                                        // [9] cfg_ti, [27:16] cfg_data_symbols
#define REG_T2BE_CELLS     (0x68 / 4)   // [20:0] cfg_plp_cells, [31:21] cfg_l1post_cells
#define REG_T2BE_STAT      (0x6C / 4)   // [2] st_map_overflow, [3] st_overrun, [31:16] frames broken
#define REG_T2BE_GAIN      (0x74 / 4)   // [31:16] P2 records dropped
#define T2BE_CTRL_EN       (1U << 0)
#define T2BE_CTRL_P2FWD    (1U << 1)

#include "dvbt_rxfm.h"

// T2_CFG[19:18]: how long the FPGA averages its frequency estimate, in DVB-T too. An older bitstream ignores it.
static long g_cached_bw_hz_fwd(void);
static double rx_bw_from_filter(long hz);
// Read at every tuning, so that a change needs no restart. DVBT_RX_SLIDE_FILE: for the tests
static int rx_slide_side(void) {
    const char* e = getenv("DVBT_RX_SLIDE_FILE");
    char b[16] = "";
    FILE* f = fopen(e && *e ? e : DVBT_SLIDE_FILE, "r");
    if (f) { if (!fgets(b, sizeof(b), f)) b[0] = '\0'; fclose(f); }
    return strncmp(b, "off", 3) == 0 ? 0 : strncmp(b, "down", 4) == 0 ? -1 : 1;
}
static int sysfs_read_str(const char* attr, char* out, size_t len);
static int sysfs_write_str(const char* attr, const char* val);
static uint32_t cfo_avg_bits(void) { return (uint32_t)dvbt_narrow_cfo_avg(rx_bw_from_filter(g_cached_bw_hz_fwd())) << 18; }
// [20]: P1 detections at the wrong time (radar pulses) do not move the symbol grid. An older bitstream ignores it too.
static uint32_t t2_cfg_word(int icfo) { return (1U << 20) | cfo_avg_bits() | (256U << 8) | ((uint32_t)icfo & 0xffU); }

static void fpga_apply_ctrl(FpgaCtrl* f, int gi_sel, int decim3) {
    f->gi_sel = gi_sel & 3;
    f->decim3 = decim3 ? 1 : 0;
    const uint32_t cic = rx_cic_bits_now();   // CTRL[27:17], 0 for the widths of 1 MHz and more
    f->fec_rate_23 = g_fec_rate_23 ? 1 : 0;
    if (!f->regs) return;
    if (g_rx_standard >= 2) { f->regs[REG_CTRL] = 0; return; }     // FM and AM ATV: the samples pass through to its front end
    int code = (f->all_rates_ok && f->hw_fec_en && g_fec_code_tps >= 2) ? g_fec_code_tps : 0;
    // CTRL[15:14] constellation: takes effect at the next OFDM symbol; the HW FEC restarts its
    // search by itself when it changes
    uint32_t constel = (f->qam_ok && f->hw_fec_en && g_constel >= 1 && g_constel <= 2) ? (uint32_t)g_constel : 0U;
    uint32_t ctrl = (constel << 14) | ((uint32_t)code << 11) |
                    ((uint32_t)(f->smooth_ok ? (f->sp_smooth & 3) : 0) << 9) |
                    ((uint32_t)(f->fec_auto && f->hw_fec_en) << 8) |
                    ((uint32_t)(f->fec_rate_23 && f->hw_fec_en && code == 0) << 7) |
                    ((uint32_t)(f->hw_fec_en && f->hw_fec_ok) << 6) |
                    ((uint32_t)(f->chan2 && f->chan_sel_ok) << 5) |
                    ((uint32_t)f->decim3 << 4) | ((uint32_t)f->gi_sel << 1) | 1U | cic;
    // DVB-T2: CTRL[16]; the DVB-T equalizer and FEC are not used, their bits stay 0
    if (g_rx_standard == 1 && f->t2_ok)
        ctrl = (1U << 16) | ((uint32_t)(f->chan2 && f->chan_sel_ok) << 5) |
               ((uint32_t)f->decim3 << 4) | ((uint32_t)f->gi_sel << 1) | 1U | cic;
    // IMPORTANT: Never pulse soft_reset (bit 3) while running! Xilinx xfft_dvbt_2k
    // is wired to iq_rst_n (not soft_reset), so an async mid-symbol soft_reset would
    // truncate a 2048-sample FFT frame and permanently misalign xfft.
    //
    // Changing the guard interval (or the 3x decimator) on a running core is not safe
    // either: on hardware the GI sync / xfft pipeline can stall and stay stalled (no
    // OFDM symbols, no lock, even back on the right GI), or come back misaligned (EQ
    // lock with MER near 0 dB). Seen on a PlutoSky R2 with the blind GI search. So for
    // those changes the core is disabled for 2 ms first: enable = 0 holds the core and
    // the xfft (fft_aresetn) in reset together, and both restart cleanly.
    if (f->t2_ok) f->regs[REG_T2_CFG] = (f->regs[REG_T2_CFG] & 0x13ffffU) | cfo_avg_bits();
    uint32_t cur = f->regs[REG_CTRL];
    const uint32_t slide = (uint32_t)g_rx_slide_step & 0x3FFU;
    const int slide_new = g_rx_slide_ok && f->regs[REG_SLIDE] != slide;
    if ((cur & 1U) && (((cur ^ ctrl) & 0x0FFF0016U) || slide_new)) {   // [2:1] gi_sel, [4] decim3, [16] DVB-T2, [27:17] CIC
        f->regs[REG_CTRL] = ctrl & ~1U;
        struct timespec ts_off = {0, 2000000L};
        nanosleep(&ts_off, NULL);
    }
    if (slide_new) f->regs[REG_SLIDE] = slide;
    f->regs[REG_CTRL] = ctrl;
}

// DVB-T2 hardware back end, register access 1 of 4 (see the note above): the
// configuration software read from L1 (dvbt2_demod_be.h), then enable. From here the DMA carries
// the back end's stream; the back end starts with the next symbol 0, its frame counter at 0.
// Also used while it is on, for a change of mode.
static void t2be_enable(FpgaCtrl* f, const dvbt2_be_cfg_t* c) {
    if (!f || !f->regs || !f->t2be_ok || !c->valid || !c->supported) return;
    f->regs[REG_T2BE_FRAME] = (c->ppi & 7U) | ((c->fc & 1U) << 3) | ((c->mod & 3U) << 4) | ((c->cod & 7U) << 6) |
                              ((c->ti & 1U) << 9) | ((c->data_symbols & 0xfffU) << 16);
    f->regs[REG_T2BE_CELLS] = (c->plp_cells & 0x1fffffU) | ((c->l1post_cells & 0x7ffU) << 21);
    f->regs[REG_T2BE_CTRL]  = ((c->max_iter & 0x3fU) << 8) | T2BE_CTRL_P2FWD | T2BE_CTRL_EN;
}

// Register access 2 of 4: back end off and empty, the front end's records of every symbol on
// the DMA again (the all-software path).
static void t2be_disable(FpgaCtrl* f) {
    if (!f || !f->regs || !f->t2be_ok) return;
    f->regs[REG_T2BE_CTRL] = ((uint32_t)DVBT2_BE_MAX_ITER << 8) | T2BE_CTRL_P2FWD;
}

// Register access 3 of 4: 1 = enable is still set (the core clears it when the receiver is
// stopped or restarted through CTRL, e.g. for another guard interval).
static int t2be_is_on(const FpgaCtrl* f) {
    if (!f || !f->regs || !f->t2be_ok) return 0;
    return (f->regs[REG_T2BE_CTRL] & T2BE_CTRL_EN) ? 1 : 0;
}

// Register access 4 of 4: the back end's status. flags: bit 0 = map overflow (the decoder
// clock stopped), bit 1 = cell memory overrun (the decoder is too slow for the signal).
static void t2be_read_status(const FpgaCtrl* f, uint32_t* broken, uint32_t* p2_dropped, uint32_t* flags) {
    *broken = *p2_dropped = *flags = 0;
    if (!f || !f->regs || !f->t2be_ok) return;
    uint32_t st = f->regs[REG_T2BE_STAT];
    *broken = st >> 16;
    *flags = (st >> 2) & 3U;
    *p2_dropped = f->regs[REG_T2BE_GAIN] >> 16;
}

// Fresh start of the HW FEC alone (CTRL[6] low for 2 ms holds depuncturer, Viterbi, sync
// and RS in reset). Used when the equalizer regains lock: after a long time on noise the
// FEC can sit on a false byte sync, which also stops its own rate search from timing out.
static void fpga_restart_fec(FpgaCtrl* f) {
    if (!f || !f->regs || !f->hw_fec_en) return;
    uint32_t cur = f->regs[REG_CTRL];
    if (!(cur & 1U) || !(cur & (1U << 6))) return;
    f->regs[REG_CTRL] = cur & ~(1U << 6);
    struct timespec ts_off = {0, 2000000L};
    nanosleep(&ts_off, NULL);
    f->regs[REG_CTRL] = cur;
}

// Clean restart of the RX core and its xfft (enable 0 for 2 ms, settings kept): the
// re-lock watchdog uses it, since parking the LO alone does not undo a stalled or
// misaligned GI sync / xfft pipeline.
// Increase of a 32-bit FPGA counter since the last read. The core restarts (retune, GI search,
// re-lock watchdog) clear these counters to 0, so a value below the last read is a reset, and
// everything counted since then is new; only a value close to the top before a small one is a
// real 32-bit wrap. Without this, each restart added about 2^32 to the running totals.
static uint32_t hw_counter_delta(uint32_t cur, uint32_t prev) {
    if (cur >= prev) return cur - prev;
    if (prev >= 0xF0000000U && cur < 0x10000000U) return cur - prev;   // wrap (modulo 2^32)
    return cur;                                                         // counter was reset
}

static void fpga_restart_core(FpgaCtrl* f) {
    if (!f || !f->regs) return;
    uint32_t cur = f->regs[REG_CTRL];
    if (!(cur & 1U)) return;
    f->regs[REG_CTRL] = cur & ~1U;
    struct timespec ts_off = {0, 2000000L};
    nanosleep(&ts_off, NULL);
    f->regs[REG_CTRL] = cur;
}

// MER in dB from the equalizer's sums (pilot_eq MER block, CAP_VER[3]): a new set every
// 64 OFDM symbols, MER = ZH^2 / (2 ZZ HH - ZH^2). Works in HW-FEC mode, where the BER
// and SNR estimate stay empty. Returns -1 when the bitstream lacks it or no reading
// exists yet; the caller also gates it on EQ lock, since the last set stays in the
// registers after lock is lost. The registers are read one by one, so MER_COUNT is read
// before and after the sums and the read is retried if a new set arrived in between.
static double fpga_read_mer(const FpgaCtrl* f) {
    if (!f || !f->regs || !f->mer_ok) return -1.0;
    for (int tries = 0; tries < 3; ++tries) {
        uint32_t c0 = f->regs[REG_MER_COUNT] & 0xFFFFU;
        double zz = (double)f->regs[REG_MER_ZZ];
        double zh = (double)f->regs[REG_MER_ZH];
        double hh = (double)f->regs[REG_MER_HH];
        uint32_t c1 = f->regs[REG_MER_COUNT] & 0xFFFFU;
        if (c0 != c1) continue;
        if (c1 == 0 || zh <= 0.0 || hh <= 0.0) return -1.0;
        double den = 2.0 * zz * hh - zh * zh;
        if (den <= 0.0) return 50.0;
        double m = 10.0 * log10(zh * zh / den);
        return (m > 50.0) ? 50.0 : m;
    }
    return -1.0;
}

static void fpga_apply_gi(FpgaCtrl* f, int gi_sel) {
    fpga_apply_ctrl(f, gi_sel, f->decim3);
}

// ============================================================================
// TPS: the transmitter's own parameters (CAP_VER[4], RX 0x40..0x48, dvbt_tps.h)
// ============================================================================
// pilot_eq decodes each 68-symbol TPS frame (constellation, code rate, guard interval).
// Once two frames in a row agree, the receiver uses the code rate and guard interval
// they announce instead of searching, and /api/status reports them, including for a
// mode this receiver cannot decode (it decodes QPSK, 2K, non-hierarchical, code rate 1/2 and
// 2/3, and with a CAP_VER[5] bitstream in HW FEC mode also 3/4, 5/6 and 7/8; with CAP_VER[6]
// in HW FEC mode also 16-QAM and 64-QAM, the constellation then also taken from TPS).
typedef struct {
    pthread_mutex_t mtx;
    DvbtTps  last;      // last valid frame (last.valid = 0 when none or expired)
    int      stable;    // consecutive valid frames with the same parameters
    uint32_t count;     // TPS_COUNT at the last read
    int      weak;      // weak symbols in the last frame read
    double   t_valid;   // now_sec() of the last valid frame
    double   t_unlock;  // now_sec() since the equalizer is unlocked (0 = locked)
    int      applied;   // 1 = the code rate in use was set from TPS
    int      cell_hi;   // cell_id b15..b8 (TPS frames 1 and 3), -1 = not seen
    int      cell_lo;   // cell_id b7..b0 (TPS frames 2 and 4), -1 = not seen
} TpsState;
static TpsState g_tps = {.mtx = PTHREAD_MUTEX_INITIALIZER, .cell_hi = -1, .cell_lo = -1};

#define TPS_STABLE_FRAMES 2      // frames that must agree before acting on them
#define TPS_EXPIRE_S      (2.0 * g_rx_stretch)   // a reading older than this is no longer reported
#define GI_SEARCH_S       1.5    // without equalizer lock this long, try the next guard interval
                                 // (3x as long at 2 MHz, where each OFDM symbol is 3x longer)
static volatile int g_gi_search_restart = 0;   // set on retune: give the configured GI a full try
static void rx_last_hint_current(FpgaCtrl* f);   // last good lock (defined with the AD9363 helpers)

static int tps_supported(const DvbtTps* t) {
    return (t->constellation == 0 || (g_fec_qam && t->constellation <= 2)) && t->hierarchy == 0 && t->mode == 0 &&
           (t->rate_hp <= 1 || (g_fec_all_rates && t->rate_hp <= 4));
}

static void tps_reset(void) {
    pthread_mutex_lock(&g_tps.mtx);
    g_tps.last.valid = 0;
    g_tps.stable = 0;
    g_tps.applied = 0;
    g_tps.cell_hi = -1;
    g_tps.cell_lo = -1;
    pthread_mutex_unlock(&g_tps.mtx);
    g_fec_code_tps = -1;
    g_fec_code_act = -1;
    g_constel = 0;
}

// Read the latest TPS frame (called every 50 ms from the receive loop). TPS_STAT is read
// before and after the bits and the read is retried if a new frame arrived in between.
static void tps_poll(FpgaCtrl* f, int eq_locked, double now) {
    if (!f || !f->regs || !f->tps_ok) return;
    pthread_mutex_lock(&g_tps.mtx);
    if (!eq_locked) {
        if (g_tps.t_unlock == 0.0) g_tps.t_unlock = now;
        g_tps.stable = 0;
        pthread_mutex_unlock(&g_tps.mtx);
        return;
    }
    g_tps.t_unlock = 0.0;
    pthread_mutex_unlock(&g_tps.mtx);
    for (int tries = 0; tries < 3; ++tries) {
        uint32_t s0  = f->regs[REG_TPS_STAT];
        uint32_t lo  = f->regs[REG_TPS_LO];
        uint32_t mid = f->regs[REG_TPS_MID];
        uint32_t s1  = f->regs[REG_TPS_STAT];
        if (s0 != s1) continue;
        uint32_t cnt = s1 >> 16;
        DvbtTps t;
        int ok = dvbt_tps_decode(lo, mid, s1, &t);
        pthread_mutex_lock(&g_tps.mtx);
        if (cnt != g_tps.count) {
            g_tps.count = cnt;
            g_tps.weak = (int)((s1 >> 4) & 0x7FU);
            if (ok) {
                g_tps.stable = (g_tps.last.valid && dvbt_tps_same_params(&g_tps.last, &t)) ? g_tps.stable + 1 : 1;
                g_tps.last = t;
                g_tps.t_valid = now;
                if (t.length == 31) {   // cell_id: high byte in frames 1 / 3, low byte in 2 / 4
                    if (t.frame_num & 1) g_tps.cell_lo = t.cell_id_byte;
                    else                 g_tps.cell_hi = t.cell_id_byte;
                } else {
                    g_tps.cell_hi = g_tps.cell_lo = -1;
                }
            }
        }
        pthread_mutex_unlock(&g_tps.mtx);
        return;
    }
}

// 1 = a TPS frame has been decoded since t
static int tps_since(double t) {
    pthread_mutex_lock(&g_tps.mtx);
    int r = g_tps.last.valid && g_tps.t_valid > t;
    pthread_mutex_unlock(&g_tps.mtx);
    return r;
}

// Act on a stable TPS reading: take its guard interval, and for a mode this receiver
// decodes, its code rate (the 1/2 <-> 2/3 search is switched off while TPS gives the
// rate). When TPS has been gone for TPS_EXPIRE_S with the equalizer unlocked, the
// configured search comes back. Returns 1 when it changed the FPGA settings.
//
// A TS lock is not proof of the right mode. The bits of a 64-QAM 1/2 signal that a 16-QAM demapper
// sees are exactly those of 16-QAM 3/4 (the bit demultiplexer drops the two that puncturing would), so
// a receiver still on 16-QAM locks and decodes without errors, with less margin and the MER near 13 dB.
// So the constellation is followed while locked too; the code rate alone is not touched then.
static int tps_auto_apply(FpgaCtrl* f, int ts_locked, int* gi_out, double now) {
    if (!f || !f->regs || !f->tps_ok) return 0;
    pthread_mutex_lock(&g_tps.mtx);
    DvbtTps t = g_tps.last;
    int stable = g_tps.stable, applied = g_tps.applied;
    int fresh = t.valid && (now - g_tps.t_valid) <= TPS_EXPIRE_S;
    int lost = (g_tps.t_unlock > 0.0) && (now - g_tps.t_unlock) >= TPS_EXPIRE_S;
    pthread_mutex_unlock(&g_tps.mtx);

    if (!fresh || stable < TPS_STABLE_FRAMES) {
        if (applied && lost) {   // signal gone: go back to the configured search
            f->fec_auto = f->fec_auto_default;
            g_fec_code_tps = -1;
            fpga_apply_ctrl(f, f->gi_sel, f->decim3);
            rx_last_hint_current(f);   // on the saved channel: search from the saved code rate
            pthread_mutex_lock(&g_tps.mtx);
            g_tps.applied = 0;
            g_tps.last.valid = 0;
            pthread_mutex_unlock(&g_tps.mtx);
            fprintf(stderr, "[tps] signal lost: back to the configured code-rate search\n");
            return 1;
        }
        return 0;
    }
    if (t.gi != f->gi_sel) {
        fprintf(stderr, "[tps] transmitter uses GI %s: switching from GI %s\n",
                dvbt_tps_gi_str(t.gi), dvbt_tps_gi_str(f->gi_sel));
        if (gi_out) *gi_out = t.gi;
        fpga_apply_ctrl(f, t.gi, f->decim3);
        return 1;
    }
    int wrong_constel = g_fec_qam && g_constel != t.constellation;
    int want23   = (t.rate_hp == 1) ? 1 : 0;
    int want_hw  = (t.rate_hp >= 2) ? t.rate_hp : -1;   // 3/4 .. 7/8: CTRL[13:11] (CAP_VER[5])
    if (!tps_supported(&t)) return 0;
    if (!applied && !f->fec_auto && !wrong_constel && g_fec_rate_23 == want23 && g_fec_code_tps == want_hw) {
        pthread_mutex_lock(&g_tps.mtx);   // on that rate already, without a search: the TPS confirms it
        g_tps.applied = 1;
        pthread_mutex_unlock(&g_tps.mtx);
        return 0;
    }
    if (ts_locked && !wrong_constel) return 0;
    if (f->fec_auto || g_fec_rate_23 != want23 || g_fec_code_tps != want_hw || g_constel != t.constellation) {
        fprintf(stderr, "[tps] transmitter uses %s %s: setting the decoder to %s rate %s\n",
                dvbt_tps_const_str(t.constellation), dvbt_tps_rate_str(t.rate_hp),
                dvbt_tps_const_str(t.constellation), dvbt_tps_rate_str(t.rate_hp));
        f->fec_auto = 0;
        g_fec_rate_23 = want23;
        g_fec_code_tps = want_hw;
        g_constel = t.constellation;
        fpga_apply_ctrl(f, f->gi_sel, f->decim3);
        // The FEC is still searching, or locked on the wrong mode: changing its rate settings mid-search can
        // leave it without sync until the 3 s re-lock watchdog fires, so start it afresh
        fpga_restart_fec(f);
        pthread_mutex_lock(&g_tps.mtx);
        g_tps.applied = 1;
        pthread_mutex_unlock(&g_tps.mtx);
        return 1;
    }
    return 0;
}

// 1 = a fresh, stable TPS reading announces a mode this receiver cannot decode. The
// re-lock watchdogs then leave the lock alone: the receiver is synchronized, there are
// just no packets it can decode, and re-acquiring would only interrupt the TPS reading.
static int tps_unsupported_now(double now) {
    pthread_mutex_lock(&g_tps.mtx);
    int r = g_tps.last.valid && (now - g_tps.t_valid) <= TPS_EXPIRE_S &&
            g_tps.stable >= TPS_STABLE_FRAMES && !tps_supported(&g_tps.last);
    pthread_mutex_unlock(&g_tps.mtx);
    return r;
}

// 1 = the code rate in use came from TPS (the software decoder then keeps it)
static int tps_rate_applied(void) {
    pthread_mutex_lock(&g_tps.mtx);
    int r = g_tps.applied;
    pthread_mutex_unlock(&g_tps.mtx);
    return r;
}

// /api/status "tps" block and "rx_note"
static void tps_status_json(const FpgaCtrl* f, char* out, size_t out_sz, char* note, size_t note_sz) {
    note[0] = '\0';
    if (!f || !f->tps_ok) {
        snprintf(out, out_sz, "{\"available\":false}");
        return;
    }
    double now = now_sec();
    pthread_mutex_lock(&g_tps.mtx);
    DvbtTps t = g_tps.last;
    int fresh = t.valid && (now - g_tps.t_valid) <= TPS_EXPIRE_S;
    uint32_t cnt = g_tps.count;
    int weak = g_tps.weak, stable = g_tps.stable, applied = g_tps.applied;
    int cell_hi = g_tps.cell_hi, cell_lo = g_tps.cell_lo;
    double age = t.valid ? now - g_tps.t_valid : -1.0;
    pthread_mutex_unlock(&g_tps.mtx);
    if (!fresh) {
        snprintf(out, out_sz, "{\"available\":true,\"valid\":false,\"frames\":%u,\"age_s\":%.1f}", cnt, age);
        return;
    }
    int sup = tps_supported(&t);
    // cell_id: 16-bit value once both halves were seen, null when not sent (length 23) or still partial
    char cell[16];
    if (t.length == 31 && cell_hi >= 0 && cell_lo >= 0) snprintf(cell, sizeof(cell), "%d", (cell_hi << 8) | cell_lo);
    else                                                snprintf(cell, sizeof(cell), "null");
    // hierarchy: 0 = none, 1..3 = alpha 1, 2, 4
    static const char* const kHier[4] = {"none", "alpha=1", "alpha=2", "alpha=4"};
    snprintf(out, out_sz,
             "{\"available\":true,\"valid\":true,\"modulation\":\"%s\",\"constellation\":\"%s\","
             "\"code_rate\":\"%s\",\"code_rate_hp\":\"%s\",\"code_rate_lp\":\"%s\",\"guard_interval\":\"%s\","
             "\"mode\":\"%s\",\"hierarchy\":%d,\"hierarchy_text\":\"%s\",\"cell_id_present\":%s,\"cell_id\":%s,"
             "\"frame\":%d,\"frames\":%u,\"weak\":%d,\"stable\":%d,\"age_s\":%.1f,\"supported\":%s,\"applied\":%s}",
             dvbt_tps_const_str(t.constellation), dvbt_tps_const_str(t.constellation),
             dvbt_tps_rate_str(t.rate_hp), dvbt_tps_rate_str(t.rate_hp), dvbt_tps_rate_str(t.rate_lp),
             dvbt_tps_gi_str(t.gi), t.mode ? "8K" : "2K", t.hierarchy,
             (t.hierarchy >= 0 && t.hierarchy <= 3) ? kHier[t.hierarchy] : "reserved",
             t.length == 31 ? "true" : "false", cell, t.frame_num + 1,
             cnt, weak, stable, age, sup ? "true" : "false", applied ? "true" : "false");
    if (!sup)
        snprintf(note, note_sz, "Transmitter uses %s %s%s%s: this receiver decodes %s only",
                 dvbt_tps_const_str(t.constellation), dvbt_tps_rate_str(t.rate_hp),
                 t.mode ? ", 8K" : "", t.hierarchy ? ", hierarchical" : "",
                 g_fec_qam ? "QPSK, 16-QAM and 64-QAM 2K, non-hierarchical (code rates 1/2 to 7/8)"
                 : g_fec_all_rates ? "QPSK 2K (code rates 1/2 to 7/8)" : "QPSK 1/2 and 2/3");
}

// The LO back on the channel: at the end, for whatever uses the radio next, and at the start, after a daemon that could not
// do it any more (the FPGA still has its step, and the RF filter tells that nothing else has tuned the radio since)
static void rx_slide_undo(FpgaCtrl* f) {
    char lo[32], fs[32], bw[32];
    g_rx_slide_step = 0;
    g_rx_slide_hz = 0;
    if (!g_rx_slide_ok || !f->regs) return;
    int step = (int)(f->regs[REG_SLIDE] & 0x3FFU);
    if (step & 0x200) step -= 0x400;
    if (step == 0) return;
    if (sysfs_read_str("in_voltage_rf_bandwidth", bw, sizeof(bw)) == 0 && dvbt_slide_bw(strtol(bw, NULL, 10)) > 0.0 &&
        sysfs_read_str("in_voltage_sampling_frequency", fs, sizeof(fs)) == 0 && sysfs_read_str("out_altvoltage0_RX_LO_frequency", lo, sizeof(lo)) == 0) {
        snprintf(bw, sizeof(bw), "%lld", strtoll(lo, NULL, 10) - dvbt_slide_hz(step, strtol(fs, NULL, 10)));
        (void)sysfs_write_str("out_altvoltage0_RX_LO_frequency", bw);
    }
    f->regs[REG_SLIDE] = 0;
}
static int fpga_open(FpgaCtrl* f, uint32_t base, int gi_sel, int want_hw_fec, int fec_auto) {
    memset(f, 0, sizeof(*f));
    f->fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (f->fd < 0) {
        perror("[fpga] open /dev/mem");
        return -1;
    }
    void* p = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, f->fd, base);
    if (p == MAP_FAILED) {
        perror("[fpga] mmap");
        close(f->fd);
        f->fd = -1;
        return -1;
    }
    f->regs = (volatile uint32_t*)p;
    f->base = base;

    uint32_t magic = f->regs[REG_MAGIC];
    if (magic != DVBT_MAGIC) {
        fprintf(stderr, "[fpga] ERROR: expected MAGIC 0x%08X at 0x%08X, got 0x%08X\n",
                DVBT_MAGIC, base, magic);
        munmap((void*)f->regs, 0x1000);
        close(f->fd);
        f->regs = NULL;
        f->fd = -1;
        return -1;
    }
    uint32_t cap = f->regs[REG_CAP_VER];
    rxfm_open(f->fd, cap);
    f->hw_fec_ok = (cap & CAP_HW_FEC_BIT) ? 1 : 0;
    f->mer_ok    = (cap & CAP_MER_BIT) ? 1 : 0;
    f->tps_ok    = (cap & CAP_TPS_BIT) ? 1 : 0;
    f->all_rates_ok = (cap & CAP_ALL_RATES_BIT) ? 1 : 0;
    f->qam_ok    = (cap & CAP_QAM_BIT) ? 1 : 0;
    f->t2_ok     = (cap & CAP_T2_BIT) ? 1 : 0;
    g_rx_narrow  = (cap & 0x200U) ? 1 : 0;   // CAP_VER[9]: CIC decimator for the narrow channels, CTRL[27:17]
    g_rx_cic_low = (g_rx_narrow && (cap & 0x800U)) ? 1 : 0;   // CAP_VER[11]: its shifts for the ratios 2 and 3
    g_rx_slide_ok = (cap & 0x400U) ? 1 : 0;  // CAP_VER[10]: RX_SLIDE
    f->t2be_ok   = (f->t2_ok && (cap & CAP_T2BE_BIT)) ? 1 : 0;
    rx_slide_undo(f);
    f->hw_fec_en = (f->hw_fec_ok && want_hw_fec) ? 1 : 0;
    g_fec_all_rates = (f->all_rates_ok && f->hw_fec_en) ? 1 : 0;
    g_fec_qam = (f->qam_ok && f->all_rates_ok && f->hw_fec_en) ? 1 : 0;
    f->fec_auto  = (f->hw_fec_en && fec_auto) ? 1 : 0;
    f->fec_auto_default = f->fec_auto;
    // Channel-select probe: CTRL[5] reads back only on bitstreams that have it.
    // enable=0 here, so the probe never changes what the core does.
    f->regs[REG_CTRL] = 1U << 5;
    f->chan_sel_ok = ((f->regs[REG_CTRL] >> 5) & 1U) ? 1 : 0;
    // Pilot-smoothing probe: CTRL[10:9] read back only on bitstreams that have it (v1.7 layout;
    // CTRL[8:6] are the HW FEC bits, so pre-v1.7 bitstreams with smoothing at [7:6] report none).
    f->regs[REG_CTRL] = 3U << 9;
    f->smooth_ok = (((f->regs[REG_CTRL] >> 9) & 3U) == 3U) ? 1 : 0;
    f->regs[REG_CTRL] = 0U;
    f->sp_smooth = f->smooth_ok ? pilot_taps_to_sel(g_pilot_taps) : 0;
    f->chan2 = (g_rf_port == 2) ? 1 : 0;
    if (f->chan2 && !f->chan_sel_ok) {
        fprintf(stderr, "[fpga] RX2 requested but this bitstream has no channel select: using RX1\n");
        f->chan2 = 0;
        g_rf_port = 1;
    }
    fpga_apply_gi(f, gi_sel);
    fprintf(stderr, "[fpga] Enabled DVB-T RX core at 0x%08X (MAGIC=DVBT, CAP=0x%08X, gi_sel=%d, RX%d%s, fec=%s, pilot smoothing %s)\n",
            base, cap, f->gi_sel, f->chan2 ? 2 : 1,
            f->chan_sel_ok ? "" : ", no channel select",
            f->hw_fec_en ? (f->fec_auto ? "FPGA-HW-AUTO" : "FPGA-HW") : "ARM-SW-NEON",
            !f->smooth_ok ? "not in this bitstream" : f->sp_smooth ? (f->sp_smooth == 1 ? "3 taps" : f->sp_smooth == 2 ? "5 taps" : "7 taps") : "off");
    return 0;
}

static void fpga_close(FpgaCtrl* f) {
    if (f->regs) {
        f->regs[REG_CTRL] = 0U; // restore raw IQ bypass
        rx_slide_undo(f);
        munmap((void*)f->regs, 0x1000);
        f->regs = NULL;
    }
    if (f->fd >= 0) {
        close(f->fd);
        f->fd = -1;
    }
}

// ============================================================================
// AD9361 Local Sysfs Radio Control (/sys/bus/iio/devices/iio:device0)
// ============================================================================
#define AD9361_SYSFS "/sys/bus/iio/devices/iio:device0"

static int sysfs_read_str(const char* attr, char* out, size_t len) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", AD9361_SYSFS, attr);
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    if (!fgets(out, (int)len, f)) { fclose(f); return -1; }
    fclose(f);
    size_t n = strlen(out);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = '\0';
    return 0;
}

static int sysfs_write_str(const char* attr, const char* val) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", AD9361_SYSFS, attr);
    FILE* f = fopen(path, "w");
    if (!f) return -1;
    int rc = (fputs(val, f) == EOF) ? -1 : 0;
    if (fclose(f) != 0) rc = -1;
    return rc;
}

static char g_remote_sdr[64] = "";
static long long g_cached_freq_hz = 0;
static long g_cached_bw_hz = 0;
static long g_cached_bw_hz_fwd(void) { return g_cached_bw_hz; }
static long g_cached_fs_hz = 6857143;
static char g_cached_gmode[32] = "slow_attack";
static double g_cached_gain_db = 50.0;
static volatile int g_cfg_seq = 0;
static int g_rx_direct_dma = 0;

// ============================================================================
// Last good lock: try the settings that worked last time first
// ============================================================================
// A receiver watching one repeater sees the same format every time. Once the TS has
// been locked for RX_LAST_SETTLE_S, the tuning (frequency, bandwidth) and the format
// (guard interval, code rate) are saved to RX_LAST_FILE (written only when they
// change). Tuning to the same channel then starts from them, and after a loss of
// signal the GI search keeps returning to the saved GI (see the HW receive loop) and
// the FEC search starts at the saved code rate.
#define RX_LAST_FILE      "/boot/dvbt/rx_last.json"
#define RX_LAST_SETTLE_S  2.0
#define RX_LAST_FREQ_TOL  100000LL   // Hz: same channel if within this
#define RX_LAST_HOLD_S    10.0       // after a loss of signal, stay on the saved GI this long

typedef struct {
    int       valid;
    long long freq_hz;
    double    bw_mhz;
    int       gi;      // 0..3 = 1/32 .. 1/4
    int       code;    // 0..4 = 1/2 .. 7/8
    int       constel; // 0..2 = QPSK, 16-QAM, 64-QAM (0 in files saved before QAM reception)
} RxLastLock;
// The offset between the transmitter last received and this board's oscillator, in units of 1e-6 of the
// frequency: the search for a narrow channel begins there. Any DVB-T lock sets it, wide ones too; saved in
// RX_AFC_FILE when it has changed by RX_AFC_SAVE_PPM, and then not again for RX_AFC_SAVE_MIN_S: the value
// follows the received transmitter, and one that drifts (or is moved on purpose) must not make this
// board write its card every second.
#define RX_AFC_FILE     "/boot/dvbt/rx_offset"
#define RX_AFC_SAVE_PPM 0.5
#define RX_AFC_SAVE_MIN_S 300.0
static volatile double g_rx_ppm = 0.0;
static double          g_rx_ppm_saved = 0.0;
static double          g_rx_ppm_saved_t = 0.0;   // CLOCK_MONOTONIC of the last save, 0 = none since the start
static void rx_afc_load(void) {
    char b[32] = "";
    FILE* f = fopen(RX_AFC_FILE, "r");
    if (!f) return;
    if (!fgets(b, sizeof(b), f)) b[0] = '\0';
    fclose(f);
    double v = strtod(b, NULL);
    if (fabs(v) <= RX_AFC_PPM) g_rx_ppm = g_rx_ppm_saved = v;
}
static void rx_afc_note(double offset_hz, long long freq_hz) {
    if (freq_hz < 70000000LL) return;
    const double v = offset_hz / (double)freq_hz * 1e6;
    if (fabs(v) > RX_AFC_PPM) return;
    g_rx_ppm = v;
    if (fabs(v - g_rx_ppm_saved) < RX_AFC_SAVE_PPM) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const double t = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    if (g_rx_ppm_saved_t > 0.0 && t - g_rx_ppm_saved_t < RX_AFC_SAVE_MIN_S) return;
    g_rx_ppm_saved_t = t;
    char b[32];
    int n = snprintf(b, sizeof(b), "%.2f\n", v);
    g_rx_ppm_saved = v;   // a card that cannot be written is not tried again until the next change
    if (dvbt_atomic_write_file(RX_AFC_FILE, 0644, b, (size_t)n) == 0)
        fprintf(stderr, "[afc] saved: the transmitter is %+.2f ppm from this board\n", v);
}
static RxLastLock      g_rx_last;
static pthread_mutex_t g_rx_last_mtx = PTHREAD_MUTEX_INITIALIZER;
static t2_gi_mem_t     g_t2_gi_mem;     // DVB-T2: guard intervals of the last channels, not saved. With g_rx_last_mtx

// Channel bandwidths: 1 to 2 MHz run the AD9363 at three times the rate, with the FPGA's 3x decimator.
// 1.7 MHz has a sample rate of its own in DVB-T2 (131/71 MS/s, EN 302 755).
static const double g_rx_bws[] = { 1.0, 1.7, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0 };
static int rx_bw_narrow_ok(double bw) { return dvbt_narrow_have(bw, g_rx_narrow, g_rx_cic_low) != NULL; }
static double rx_bw_narrow_name(double exact) {      // 0.333 for 1/3
    for (size_t i = 0; i < DVBT_NARROW_N; ++i) if (fabs(exact - DVBT_NARROW[i].exact_mhz) < 0.001) return DVBT_NARROW[i].bw_mhz;
    return exact;
}
static double rx_bw_nearest(double bw) {
    if (rx_bw_narrow_ok(bw)) return dvbt_narrow_find(bw)->bw_mhz;
    double best = 6.0, d = 1e9;
    for (size_t i = 0; i < sizeof(g_rx_bws) / sizeof(g_rx_bws[0]); ++i)
        if (fabs(bw - g_rx_bws[i]) < d) { d = fabs(bw - g_rx_bws[i]); best = g_rx_bws[i]; }
    return best;
}
// FM ATV has two filters: 17 MHz passes all of the signal, 10 MHz is for weak ones (and cuts most sound carriers off)
#define RXFM_BWS_JSON "[17,10]"
#define RXAM_BW 9.0                  // AM ATV has one: the filter of the chip behind it (dvbt_amfir.h) makes the channel
static double g_rx_dvb_bw = 6.0;     // the DVB width before FM or AM ATV was selected
static int rx_bw_is_fm(double bw) { return bw == 10.0 || bw == 17.0; }
static int rx_bw_decim3(double bw) { return bw < 2.1; }
static long rx_bw_clock_hz(double bw, int std) {   // of the AD9363
    const int t2 = std == 1;
    if (std == 2) return RXFM_FS;
    if (std == 3) return RXAM_FS;
    const dvbt_narrow_t* n = dvbt_cic_have(bw, g_rx_narrow, g_rx_cic_low);
    if (n) return n->clock_hz;
    if (fabs(bw - 2.0) < 0.05 || fabs(bw - 6.0) < 0.05) return 6857143L;
    double fs = (t2 && fabs(bw - 1.7) < 0.05) ? 131e6 / 71.0 : bw * (8e6 / 7.0);
    return (long)(fs * (rx_bw_decim3(bw) ? 3.0 : 1.0) + 0.5);
}
// The RF filter setting also tells which width is tuned (it is read back after a restart). The narrow
// channels have theirs in DVBT_NARROW: about 400 kHz up to 333 kHz, more for the wider ones.
static long rx_bw_filter_hz(double bw, int slide) {
    if (slide && dvbt_slide_find(bw)) return dvbt_slide_find(bw)->filter_hz;
    const dvbt_narrow_t* n = dvbt_narrow_find(bw);
    if (n) return n->filter_hz;
    if (rx_bw_is_fm(bw) || bw == RXAM_BW) return (long)(bw * 1e6);
    return (long)(bw * 1e6 + 500000.5);
}
static double rx_bw_from_filter(long hz) {
    if (dvbt_slide_bw(hz) > 0.0) return dvbt_slide_bw(hz);
    for (size_t i = 0; i < DVBT_NARROW_N; ++i)
        if (labs(hz - DVBT_NARROW[i].filter_hz) < 500L) return DVBT_NARROW[i].bw_mhz;
    if (hz > 9000000L) return hz > 13500000L ? 17.0 : 10.0;     // FM ATV
    if (hz > 8900000L) return RXAM_BW;
    return hz > 0 ? rx_bw_nearest((double)hz / 1e6 - 0.5) : 6.0;
}
static long g_cached_bw_hz_fwd(void);
static uint32_t rx_cic_bits_now(void) {
    const double bw = rx_bw_from_filter(g_cached_bw_hz_fwd());
    const dvbt_narrow_t* n = dvbt_narrow_have(bw, g_rx_narrow, g_rx_cic_low);
    g_rx_stretch = n ? 1.0 / n->exact_mhz : 1.0;
    gi_fast_stretch = fmax(1.0, 0.15 * g_rx_stretch);   // gi_sync locks within about 10 symbols: 24 or more of them
    if (!n) {   // 1 MHz on the clock of 6 MHz, or no CIC
        n = dvbt_cic_have(bw, g_rx_narrow, g_rx_cic_low);
        return dvbt_cic_ctrl(n, n ? n->sh_rx : 0);
    }
    return dvbt_cic_ctrl(n, !g_rx_fine ? n->sh_rx : g_rx_cic_low ? n->sh_rx_low : n->sh_rx_fine);
}
// DVB-T2 is decoded in software. Measured on a PlutoSky R2 (dvbt2_rx_load, both cores), speed over that of the
// signal: 3 MHz 2.2 (QPSK), 1.9 (16-QAM), 1.1 (64-QAM); 4 MHz 1.7 and 1.5; 5 MHz 1.5 (QPSK); 6 MHz 1.3 (QPSK).
// A mode that is too fast loses frames (frames_skipped) and the pages say so.
// The widths of DVB-T2 as a JSON list: the narrow channels first, when the bitstream has them
static const char* t2_bw_json(void) {
    return DVBT_WIDTHS_JSON(g_rx_narrow, g_rx_cic_low, "1,1.7,2,3,4,5,6");
}
static int t2_bw_live(double bw) { return rx_bw_narrow_ok(bw) || (bw > 0.9 && bw < 6.1); }

static int rx_last_num(const char* s, const char* key, long long* out) {
    char pat[32];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char* p = strstr(s, pat);
    if (!p) return -1;
    char* end = NULL;
    long long v = strtoll(p + strlen(pat), &end, 10);
    if (end == p + strlen(pat)) return -1;
    *out = v;
    return 0;
}

static void rx_last_load(void) {
    char buf[256] = "";
    FILE* f = fopen(RX_LAST_FILE, "r");
    if (!f) return;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    long long fq, gi, code;
    const char* bp = strstr(buf, "\"bw_mhz\":");
    double bw = bp ? dvbt_narrow_saved(strtod(bp + 9, NULL)) : 0.0;
    if (rx_last_num(buf, "freq_hz", &fq) || bw <= 0.0 ||
        rx_last_num(buf, "gi", &gi) || rx_last_num(buf, "code", &code)) return;
    long long con = 0;
    if (rx_last_num(buf, "constellation", &con) || con < 0 || con > 2) con = 0;   // optional (older files)
    if (fq < 70000000LL || fq > 6000000000LL || bw < 0.03 || bw > 10 || gi < 0 || gi > 3 || code < 0 || code > 4) return;
    pthread_mutex_lock(&g_rx_last_mtx);
    g_rx_last = (RxLastLock){1, fq, rx_bw_nearest(bw), (int)gi, (int)code, (int)con};
    pthread_mutex_unlock(&g_rx_last_mtx);
    fprintf(stderr, "[last] saved lock: %.3f MHz, %.3g MHz, GI %d, code %d, %s\n", (double)fq / 1e6, bw, (int)gi,
            (int)code, dvbt_tps_const_str((int)con));
}

// The input standard chosen on the page is kept over a restart of the daemon: one word, dvbt,
// dvbt2 (and the bandwidth in MHz after dvbt2), fmatv or amatv (and their settings), in RX_STD_FILE (DVBT_RX_STD_FILE in the environment names another file). Written only
// when the standard changes. -2 on the command line wins over the file.
#define RX_STD_FILE "/boot/dvbt/rx_standard"
static const char* rx_std_path(void) {
    const char* e = getenv("DVBT_RX_STD_FILE");
    return (e && *e) ? e : RX_STD_FILE;
}
static int rx_std_load(double* bw) {      // the standard
    char buf[64] = "";
    *bw = 2.0;
    FILE* f = fopen(rx_std_path(), "r");
    if (!f) return 0;
    if (!fgets(buf, sizeof(buf), f)) buf[0] = '\0';
    fclose(f);
    if (strncmp(buf, "fmatv ", 6) == 0) {      // fmatv WIDTH LINES SOUND DEVIATION INVERTED PICTURE
        RxFmSet s = RXFM_DEFAULT;
        double b = 17.0;
        (void)sscanf(buf + 6, "%lf %d %lf %lf %d %d", &b, &s.line_std, &s.sound_mhz, &s.sound_dev_khz, &s.inverted, &s.width);
        char j[200];       // the same limits as a request
        snprintf(j, sizeof(j), "\"fm_sound_mhz\":%g,\"fm_sound_deviation_khz\":%g,\"fm_picture_width\":%d", s.sound_mhz, s.sound_dev_khz, s.width);
        if (s.line_std >= -1 && s.line_std <= 1 && !rxfm_parse(j, &s)) { s.inverted = s.inverted != 0; g_rxfm_set = s; }
        *bw = rx_bw_is_fm(b) ? b : 17.0;
        return 2;
    }
    if (strncmp(buf, "amatv ", 6) == 0) {      // amatv LINES SOUND PICTURE
        int pal = 0, sound = 1, width = 0;
        (void)sscanf(buf + 6, "%d %d %d", &pal, &sound, &width);
        g_rxam_set.width = width == 352 || width == 480 || width == 720 ? width : 0;
        rxam_line(&g_rxam_set, pal == 1, sound != 0);
        *bw = RXAM_BW;
        return 3;
    }
    if (strncmp(buf, "dvbt2", 5) != 0) return 0;
    double v = strtod(buf + 5, NULL);
    if (t2_bw_live(v)) *bw = rx_bw_nearest(v);
    return 1;
}
static void rx_std_save(int std, double bw) {
    char b[160];
    int n;
    const RxFmSet* s = &g_rxfm_set;
    if (std == 2) n = snprintf(b, sizeof(b), "fmatv %.3g %d %g %g %d %d\n", bw, s->line_std, s->sound_mhz, s->sound_dev_khz, s->inverted, s->width);
    else if (std == 3) n = snprintf(b, sizeof(b), "amatv %d %d %d\n", g_rxam_set.line_std, g_rxam_set.sound_mhz > 0, g_rxam_set.width);
    else if (std == 1) n = snprintf(b, sizeof(b), "dvbt2 %.3g\n", bw);
    else n = snprintf(b, sizeof(b), "dvbt\n");
    // through a temporary file: automatic reception calls this with nobody there, and a power cut in the
    // middle of a write in place left a damaged file
    if (n <= 0 || (size_t)n >= sizeof(b)) return;
    if (dvbt_atomic_write_file(rx_std_path(), 0644, b, (size_t)n) == 0) return;
    // no card on /boot (a board that starts from flash): in place, as before, so that it holds until the restart
    FILE* f = fopen(rx_std_path(), "w");
    if (!f) { fprintf(stderr, "[t2] cannot save the input standard to %s\n", rx_std_path()); return; }
    fputs(b, f);
    fclose(f);
}

// The receiver's channel is kept over a restart: frequency, bandwidth, RF input and gain of the last
// successful POST /api/config, with or without a signal, in RX_TUNE_FILE (DVBT_RX_TUNE_FILE in the
// environment names another file). Without it a board came up on the radio's default of 2400 MHz and a
// repeater stayed deaf until somebody tuned it again. The housekeeping thread writes the file
// RX_TUNE_SETTLE_S after the last change, so stepping through channels costs one write.
#define RX_TUNE_FILE     "/boot/dvbt/rx_tune.json"
#define RX_TUNE_SETTLE_S 3.0
typedef struct {
    long long freq_hz;   // 0 = none
    double    bw_mhz;
    int       port;      // 1 or 2
    int       manual;    // gain mode: 0 = slow_attack, 1 = manual, 2 = fast_attack
    int       gain_db;
} RxTune;
static RxTune          g_rx_tune, g_rx_tune_saved;
static double          g_rx_tune_t = 0.0;   // time of the last change that is not in the file yet, 0 = none
static pthread_mutex_t g_rx_tune_mtx = PTHREAD_MUTEX_INITIALIZER;
static const char* const g_rx_tune_gm[] = { "slow_attack", "manual", "fast_attack" };

static const char* rx_tune_path(void) {
    const char* e = getenv("DVBT_RX_TUNE_FILE");
    return (e && *e) ? e : RX_TUNE_FILE;
}
static int rx_tune_same(const RxTune* a, const RxTune* b) {
    return a->freq_hz == b->freq_hz && dvbt_bw_same(a->bw_mhz, b->bw_mhz) && a->port == b->port &&
           a->manual == b->manual && a->gain_db == b->gain_db;
}
static void rx_tune_note(long long freq_hz, double bw_mhz, int port, const char* gain_mode, int gain_db) {
    char s[64];
    if (freq_hz <= 0 && sysfs_read_str("out_altvoltage0_RX_LO_frequency", s, sizeof(s)) == 0)
        freq_hz = rx_lo_nominal(strtoll(s, NULL, 10));   // never tuned since the start: where the radio is
    if (freq_hz < 70000000LL || freq_hz > 6000000000LL) return;
    RxTune t = {freq_hz, rx_bw_nearest(bw_mhz), port == 2 ? 2 : 1, 0, 0};
    for (int i = 1; i < 3; ++i)
        if (gain_mode && strcmp(gain_mode, g_rx_tune_gm[i]) == 0) t.manual = i;
    if (t.manual == 1) t.gain_db = gain_db;   // otherwise the AGC sets it
    pthread_mutex_lock(&g_rx_tune_mtx);
    if (!rx_tune_same(&t, &g_rx_tune)) {   // the same request again does not start the wait again
        g_rx_tune = t;
        g_rx_tune_t = rx_tune_same(&t, &g_rx_tune_saved) ? 0.0 : now_sec();
    }
    pthread_mutex_unlock(&g_rx_tune_mtx);
}
// Write a change that has settled; force: write it now (the daemon stops)
static void rx_tune_flush(int force) {
    pthread_mutex_lock(&g_rx_tune_mtx);
    if (g_rx_tune_t > 0.0 && (force || now_sec() - g_rx_tune_t >= RX_TUNE_SETTLE_S)) {
        const RxTune t = g_rx_tune;
        char buf[160];
        int n = snprintf(buf, sizeof(buf),
                         "{\"freq_hz\":%lld,\"bw_mhz\":%.3g,\"rf_port\":%d,\"gain_mode\":\"%s\",\"gain_db\":%d}\n",
                         t.freq_hz, t.bw_mhz, t.port, g_rx_tune_gm[t.manual], t.gain_db);
        g_rx_tune_t = 0.0;   // a card that cannot be written is not tried again until the next change
        if (dvbt_atomic_write_file(rx_tune_path(), 0644, buf, (size_t)n) == 0) g_rx_tune_saved = t;
        else fprintf(stderr, "[tune] cannot save the channel to %s\n", rx_tune_path());
    }
    pthread_mutex_unlock(&g_rx_tune_mtx);
}
// The saved channel (1), else the channel of the last good lock (a board updated from firmware without
// RX_TUNE_FILE), else 0
static int rx_tune_load(RxTune* out) {
    char buf[256] = "";
    FILE* f = fopen(rx_tune_path(), "r");
    if (f) {
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = '\0';
        long long fq = 0, port = 1, gain = 0;
        const char* bp = strstr(buf, "\"bw_mhz\":");
        double bw = bp ? dvbt_narrow_saved(strtod(bp + 9, NULL)) : 0.0;
        (void)rx_last_num(buf, "rf_port", &port);
        (void)rx_last_num(buf, "gain_db", &gain);
        if (rx_last_num(buf, "freq_hz", &fq) == 0 && fq >= 70000000LL && fq <= 6000000000LL && (bw >= 0.95 || rx_bw_narrow_ok(bw)) && bw <= 8.05) {
            RxTune t = {fq, rx_bw_nearest(bw), port == 2 ? 2 : 1, 0, 0};
            if (strstr(buf, "\"gain_mode\":\"manual\"") && gain >= -10 && gain <= 90) { t.manual = 1; t.gain_db = (int)gain; }
            else if (strstr(buf, "\"gain_mode\":\"fast_attack\"")) t.manual = 2;
            g_rx_tune = g_rx_tune_saved = *out = t;
            return 1;
        }
        fprintf(stderr, "[tune] %s is not valid: ignored\n", rx_tune_path());
    }
    pthread_mutex_lock(&g_rx_last_mtx);
    int ok = g_rx_last.valid;
    if (ok) *out = (RxTune){g_rx_last.freq_hz, g_rx_last.bw_mhz, 1, 0, 0};
    pthread_mutex_unlock(&g_rx_last_mtx);
    return ok;
}

// Record a good lock; writes the file only when something changed
static void rx_last_record(long long freq_hz, double bw_mhz, int gi, int code, int constel) {
    RxLastLock nl = {1, freq_hz, bw_mhz, gi & 3, code, (constel >= 0 && constel <= 2) ? constel : 0};
    pthread_mutex_lock(&g_rx_last_mtx);
    int same = g_rx_last.valid && llabs(g_rx_last.freq_hz - freq_hz) <= RX_LAST_FREQ_TOL &&
               dvbt_bw_same(g_rx_last.bw_mhz, bw_mhz) && g_rx_last.gi == nl.gi && g_rx_last.code == code &&
               g_rx_last.constel == nl.constel;
    if (!same) g_rx_last = nl;
    pthread_mutex_unlock(&g_rx_last_mtx);
    if (same) return;
    char buf[192];
    int n = snprintf(buf, sizeof(buf),
                     "{\"freq_hz\":%lld,\"bw_mhz\":%.3g,\"gi\":%d,\"code\":%d,\"constellation\":%d,\"modulation\":\"%s\"}\n",
                     freq_hz, bw_mhz, nl.gi, code, nl.constel, dvbt_tps_const_str(nl.constel));
    if (n > 0 && dvbt_atomic_write_file(RX_LAST_FILE, 0644, buf, (size_t)n) == 0)
        fprintf(stderr, "[last] saved: %.3f MHz, %.3g MHz, GI %d, code %d, %s\n", (double)freq_hz / 1e6, bw_mhz, nl.gi,
                code, dvbt_tps_const_str(nl.constel));
}

// The saved lock if it is for this channel (1), else 0
static int rx_last_for(long long freq_hz, double bw_mhz, RxLastLock* out) {
    pthread_mutex_lock(&g_rx_last_mtx);
    int ok = g_rx_last.valid && llabs(g_rx_last.freq_hz - freq_hz) <= RX_LAST_FREQ_TOL &&
             dvbt_bw_same(g_rx_last.bw_mhz, bw_mhz);
    if (ok && out) *out = g_rx_last;
    pthread_mutex_unlock(&g_rx_last_mtx);
    return ok;
}

// Current tuning from the AD9363 (RX LO, and the DVB-T bandwidth from the analog filter)
static void rx_cur_tuning(long long* freq_hz, double* bw_mhz) {
    char s[64];
    *freq_hz = 0;
    *bw_mhz = 0.0;
    if (sysfs_read_str("out_altvoltage0_RX_LO_frequency", s, sizeof(s)) == 0) *freq_hz = rx_lo_nominal(strtoll(s, NULL, 10));
    if (sysfs_read_str("in_voltage_rf_bandwidth", s, sizeof(s)) == 0) *bw_mhz = rx_bw_from_filter(strtol(s, NULL, 10));
}

// The carrier offset the FPGA corrects, in Hz (positive: the signal is above the LO); valid with EQ lock
static double rx_modem_hz(const FpgaCtrl* f) {   // sample rate after the decimators, 0 = not known
    char b[32];
    if (sysfs_read_str("in_voltage_sampling_frequency", b, sizeof(b)) != 0) return 0.0;
    return strtod(b, NULL) / (double)dvbt_cic_ratio(dvbt_cic_have(rx_bw_from_filter(g_cached_bw_hz), g_rx_narrow, g_rx_cic_low), f->decim3);
}
static double rx_offset_now(const FpgaCtrl* f) {
    int icfo = (int)((f->regs[REG_STATUS] >> 9) & 0x7FU);
    if (icfo & 0x40) icfo -= 128;
    const double fs = rx_modem_hz(f);
    return (double)icfo * fs / 2048.0 + (double)(int32_t)f->regs[REG_CFO_INC] / 4294967296.0 * fs;
}

// The watchdog is about to restart the receiver core: what the core had at that moment
static void rx_wd_log(const FpgaCtrl* f, const char* what, uint64_t bad) {
    char ga[48], g[32] = "";
    const unsigned st = f->regs[REG_STATUS];
    snprintf(ga, sizeof(ga), "in_voltage%d_hardwaregain", (g_rf_port == 2) ? 1 : 0);
    if (sysfs_read_str(ga, g, sizeof(g)) != 0) snprintf(g, sizeof(g), "0");
    fprintf(stderr, "[rx_wd] GI 1/%d locked %.0f s with 0 %s pkts - forcing clean FPGA re-acquisition "
                    "(EQ lock %u, MER %.1f dB, offset %+.0f Hz, gain %.0f dB, bad pkts %llu)\n",
            32 >> (f->gi_sel & 3), 3.0 * g_rx_stretch, what, (st >> 1) & 1U, fpga_read_mer(f),
            rx_offset_now(f), strtod(g, NULL), (unsigned long long)bad);
}

// Start the FEC rate search at the saved code rate (the search itself stays on)
static void rx_last_rate_hint(const RxLastLock* l) {
    g_fec_rate_23  = (l->code == 1) ? 1 : 0;
    g_fec_code_tps = (l->code >= 2) ? l->code : -1;
    g_constel      = g_fec_qam ? l->constel : 0;
}

// On loss of signal: if the receiver is on the saved channel, point the FEC rate
// search at the saved code rate (the search stays on, so another rate still locks)
static void rx_last_hint_current(FpgaCtrl* f) {
    long long cf;
    double cbw;
    rx_cur_tuning(&cf, &cbw);
    RxLastLock last = {0};
    if (!rx_last_for(cf, cbw, &last)) return;
    int code_now = (g_fec_code_tps >= 2) ? g_fec_code_tps : g_fec_rate_23;
    if (code_now == last.code && g_constel == (g_fec_qam ? last.constel : 0)) return;
    rx_last_rate_hint(&last);
    if (f && f->regs) fpga_apply_ctrl(f, f->gi_sel, f->decim3);
}

// Narrow channels: the gain stays fixed while there is a lock (dvbt_gain_hold.h). The status keeps showing the
// gain mode that was asked for. The receive loop polls, and requests that tune give the gain back first.
static pthread_mutex_t g_gain_hold_mtx = PTHREAD_MUTEX_INITIALIZER;
static gain_hold_t     g_gain_hold;
static int             g_gain_hold_ch = 0;
static volatile int    g_gain_held = 0;     // for the status

static void rx_gain_free_locked(void) {
    if (g_gain_held) {
        char attr[48];
        snprintf(attr, sizeof(attr), "in_voltage%d_gain_control_mode", g_gain_hold_ch);
        (void)sysfs_write_str(attr, g_cached_gmode);
    }
    g_gain_held = 0;
    gain_hold_reset(&g_gain_hold);
}
static void rx_gain_free(void) {
    pthread_mutex_lock(&g_gain_hold_mtx);
    rx_gain_free_locked();
    pthread_mutex_unlock(&g_gain_hold_mtx);
}
static void rx_gain_hold(int gi, int ts, double now) {
    char attr[48], b[32];
    const int ch = (g_rf_port == 2) ? 1 : 0;
    double gain, rssi = 0.0;
    pthread_mutex_lock(&g_gain_hold_mtx);
    if (strcmp(g_cached_gmode, "manual") == 0 || rx_bw_from_filter(g_cached_bw_hz) > GAIN_HOLD_BW_MHZ ||
        (g_gain_held && ch != g_gain_hold_ch)) {
        rx_gain_free_locked();
        goto out;
    }
    snprintf(attr, sizeof(attr), "in_voltage%d_hardwaregain", ch);
    if (sysfs_read_str(attr, b, sizeof(b)) != 0) goto out;
    gain = strtod(b, NULL);
    if (g_gain_held) {
        snprintf(attr, sizeof(attr), "in_voltage%d_rssi", ch);
        if (sysfs_read_str(attr, b, sizeof(b)) != 0) goto out;
        rssi = strtod(b, NULL);
    }
    switch (gain_hold_poll(&g_gain_hold, gi, ts, gain, rssi, now)) {
    case GAIN_HOLD_FIX:
        g_gain_hold_ch = ch;
        g_gain_held = 1;
        snprintf(attr, sizeof(attr), "in_voltage%d_gain_control_mode", ch);
        (void)sysfs_write_str(attr, "manual");
        snprintf(attr, sizeof(attr), "in_voltage%d_hardwaregain", ch);
        snprintf(b, sizeof(b), "%.0f", g_gain_hold.gain_db);
        (void)sysfs_write_str(attr, b);
        fprintf(stderr, "[gain] narrow channel: gain fixed at %s dB\n", b);
        break;
    case GAIN_HOLD_FREE:
        fprintf(stderr, "[gain] signal lost or another level: automatic again\n");
        rx_gain_free_locked();
        break;
    default: break;
    }
out:
    pthread_mutex_unlock(&g_gain_hold_mtx);
}

static int rx_clock_blocked(long want_fs);

// ---- Automatic reception (dvbt_auto.h): the user gives the frequency, the receiver finds the width and the standard.
// The receive loop looks and tunes; a request that tunes holds g_auto_mtx meanwhile.
#define RX_AUTO_FILE "/boot/dvbt/rx_auto"
static pthread_mutex_t g_auto_mtx = PTHREAD_MUTEX_INITIALIZER;
static auto_rx_t       g_auto;                  // with g_auto_mtx
static volatile int    g_auto_ok = 0;           // this receiver can do it
static volatile int    g_auto_look = 0;         // the receive loop is to look at the spectrum
static struct { int state; double width_hz, centre_hz, level_db; auto_try_t cur; unsigned looks, tries, locks; } g_auto_st;
static pthread_mutex_t g_auto_st_mtx = PTHREAD_MUTEX_INITIALIZER;     // the copy for the status

static void rx_auto_publish(const det_signal_t* sig) {      // with g_auto_mtx
    pthread_mutex_lock(&g_auto_st_mtx);
    g_auto_st.state = g_auto.state;
    g_auto_st.cur = auto_cur(&g_auto);
    g_auto_st.looks = g_auto.looks;
    g_auto_st.tries = g_auto.tries;
    g_auto_st.locks = g_auto.locks;
    if (sig) { g_auto_st.width_hz = sig->width_hz; g_auto_st.centre_hz = sig->centre_hz; g_auto_st.level_db = sig->level_db; }
    pthread_mutex_unlock(&g_auto_st_mtx);
    g_auto_look = g_auto.state == AUTO_SCAN;
}
static const char* rx_auto_path(void) {
    const char* e = getenv("DVBT_RX_AUTO_FILE");
    return (e && *e) ? e : RX_AUTO_FILE;
}
static int rx_auto_load(void) {
    FILE* f = fopen(rx_auto_path(), "r");
    int c = f ? fgetc(f) : '0';
    if (f) fclose(f);
    return c == '1';
}
static int rx_auto_on(void) {
    pthread_mutex_lock(&g_auto_st_mtx);
    int on = g_auto_st.state != AUTO_OFF;
    pthread_mutex_unlock(&g_auto_st_mtx);
    return on;
}
// On (or on again: another frequency), or off. With g_auto_mtx
static void rx_auto_set(int on) {
    static const det_signal_t none;
    const int was = g_auto.state != AUTO_OFF;
    if (on) auto_start(&g_auto);
    else auto_stop(&g_auto);
    rx_auto_publish(&none);
    if (was == on) return;
    if (dvbt_atomic_write_file(rx_auto_path(), 0644, on ? "1\n" : "0\n", 2) != 0)
        fprintf(stderr, "[auto] cannot save the setting to %s\n", rx_auto_path());
    fprintf(stderr, "[auto] automatic reception %s\n", on ? "on" : "off");
}
static void rx_auto_json(char* out, size_t sz) {
    static const char* const st[] = { "off", "searching", "trying", "locked" };
    pthread_mutex_lock(&g_auto_st_mtx);
    const int k = g_auto_st.state, has = k == AUTO_TRY || k == AUTO_LOCK;
    snprintf(out, sz, "{\"supported\":%s,\"enabled\":%s,\"state\":\"%s\",\"bw_mhz\":%.3g,\"standard\":\"%s\",\"width_khz\":%.1f,"
             "\"offset_hz\":%.0f,\"level_db\":%.1f,\"looks\":%u,\"tries\":%u,\"locks\":%u}",
             g_auto_ok ? "true" : "false", k ? "true" : "false", st[k & 3], has ? g_auto_st.cur.bw_mhz : 0.0,
             !has ? "" : g_auto_st.cur.t2 ? "dvbt2" : "dvbt", has ? g_auto_st.width_hz / 1e3 : 0.0, has ? g_auto_st.centre_hz : 0.0,
             has ? g_auto_st.level_db : 0.0, g_auto_st.looks, g_auto_st.tries, g_auto_st.locks);
    pthread_mutex_unlock(&g_auto_st_mtx);
}
// AM ATV: the receive filter of the radio chip, in the format of its driver (one column: receive only). The clock lock is held.
// At 15.36 MS/s the driver takes 64 taps.
static int tx_lo_is_active(void);
static int g_am_fir = 0;           // the filter in the chip is this one
static int rx_am_fir_on(void) { char b[16]; return sysfs_read_str("in_voltage_filter_fir_en", b, sizeof(b)) == 0 && atoi(b) != 0; }
static int rx_am_fir_load(void) {
    char t[1024];
    int n = snprintf(t, sizeof(t), "RX 3 GAIN 0 DEC 1\n");
    for (size_t i = 0; i < sizeof(am_chip) / sizeof(am_chip[0]); ++i) n += snprintf(t + n, sizeof(t) - (size_t)n, "%d\n", (int)am_chip[i]);
    g_am_fir = sysfs_write_str("filter_fir_config", t) == 0 && sysfs_write_str("in_voltage_filter_fir_en", "1") == 0 && rx_am_fir_on();
    if (!g_am_fir) fprintf(stderr, "[am] the radio did not take the receive filter\n");
    return g_am_fir ? 0 : -1;
}
// After a transmission the clock is right again, but the filter is off
static void rx_am_fir_back(void) {
    char b[32];
    if (rx_am_fir_on()) return;
    const int lk = dvbt_clock_lock();
    if (!tx_lo_is_active() && !rx_am_fir_on() && sysfs_read_str("in_voltage_sampling_frequency", b, sizeof(b)) == 0 &&
        labs(strtol(b, NULL, 10) - RXAM_FS) <= 50L && g_rx_standard == 3) (void)rx_am_fir_load();
    dvbt_clock_unlock(lk);
}
// freq_mhz 0 and gain_mode NULL leave those as they are. Returns 0; -1 without a local radio, or when it did not
// take the frequency; -2 the transmitter is on the air at another sample clock; -3 the radio did not take
// the sample rate. After -2 and -3 the settings are as before.
static int ad9361_configure(double freq_mhz, double bw_mhz, int std, const char* gain_mode, int gain_db) {
    long fs_hz = rx_bw_clock_hz(bw_mhz, std);
    const int am = std == 3;
    const int slide = (g_rx_slide_ok && std < 2) ? dvbt_slide_step(bw_mhz, fs_hz, rx_slide_side(), freq_mhz >= 70.0 ? (long long)(freq_mhz * 1e6) : g_cached_freq_hz) : 0;
    long bw_hz = rx_bw_filter_hz(bw_mhz, slide);

    rx_gain_free();     // before another mode is noted below
    const long long was_freq = g_cached_freq_hz;
    const long was_fs = g_cached_fs_hz, was_bw = g_cached_bw_hz;
    if (freq_mhz >= 70.0 && freq_mhz <= 6000.0) {
        long long freq_hz = (long long)(freq_mhz * 1e6 + 0.5);
        g_cached_freq_hz = freq_hz;
    }
    long long freq_hz = (freq_mhz >= 70.0 && freq_mhz <= 6000.0) ? (long long)(freq_mhz * 1e6 + 0.5) : 0;
    g_cached_fs_hz = fs_hz;
    g_cached_bw_hz = bw_hz;
    if (gain_mode && gain_mode[0]) {
        strncpy(g_cached_gmode, gain_mode, sizeof(g_cached_gmode) - 1);
        g_cached_gmode[sizeof(g_cached_gmode) - 1] = '\0';
    }
    if (gain_mode) g_cached_gain_db = (double)gain_db;

    char buf[64];

    // Check if local AD9361 sysfs is available (on LibreSDR target)
    if (sysfs_read_str("in_voltage_sampling_frequency", buf, sizeof(buf)) == 0) {
        // For 2 MHz and 6 MHz BW, keep shared AD9363A BBPLL sampling_frequency
        // PERMANENTLY LOCKED at 6.857143 MSPS and use FPGA CTRL[4] (3x Remez FIR
        // decimator) for 2 MHz so changing RX BW NEVER disturbs active TX!
        long target_fs = fs_hz;
        g_cached_fs_hz = target_fs;
        int lk = dvbt_clock_lock();
        if (rx_clock_blocked(target_fs)) {
            dvbt_clock_unlock(lk);
            g_cached_freq_hz = was_freq; g_cached_fs_hz = was_fs; g_cached_bw_hz = was_bw;
            return -2;
        }
        (void)sysfs_read_str("in_voltage_sampling_frequency", buf, sizeof(buf));
        long cur_fs = strtol(buf, NULL, 10);
        char fbuf[32];
        long cur_out_fs = cur_fs;
        if (sysfs_read_str("out_voltage_sampling_frequency", fbuf, sizeof(fbuf)) == 0) {
            cur_out_fs = strtol(fbuf, NULL, 10);
        }
        int fir_on = 0;
        if (sysfs_read_str("in_voltage_filter_fir_en", fbuf, sizeof(fbuf)) == 0 && atoi(fbuf) != 0) fir_on = 1;
        if (sysfs_read_str("out_voltage_filter_fir_en", fbuf, sizeof(fbuf)) == 0 && atoi(fbuf) != 0) fir_on = 1;
        if (labs(cur_fs - target_fs) > 50L || labs(cur_out_fs - target_fs) > 50L || (am ? !(fir_on && g_am_fir) && !tx_lo_is_active() : fir_on)) {
            (void)sysfs_write_str("ensm_mode", "fdd");
            (void)sysfs_write_str("trx_rate_governor", "nominal");
            if (fir_on || cur_fs < 2500000L || cur_out_fs < 2500000L) {
                (void)sysfs_write_str("in_voltage_sampling_frequency", "3072000");
                (void)sysfs_write_str("out_voltage_sampling_frequency", "3072000");
                (void)sysfs_write_str("in_out_voltage_filter_fir_en", "0");
                (void)sysfs_write_str("in_voltage_filter_fir_en", "0");
                (void)sysfs_write_str("out_voltage_filter_fir_en", "0");
            }
            snprintf(buf, sizeof(buf), "%ld", target_fs);
            if (sysfs_write_str("in_voltage_sampling_frequency", buf) != 0) {
                snprintf(buf, sizeof(buf), "%ld", cur_fs);
                (void)sysfs_write_str("in_voltage_sampling_frequency", buf);
                (void)sysfs_write_str("out_voltage_sampling_frequency", buf);
                dvbt_clock_unlock(lk);
                g_cached_freq_hz = was_freq; g_cached_fs_hz = was_fs; g_cached_bw_hz = was_bw;
                return -3;
            }
            (void)sysfs_write_str("out_voltage_sampling_frequency", buf);
            (void)sysfs_write_str("in_out_voltage_filter_fir_en", "0");
            (void)sysfs_write_str("in_voltage_filter_fir_en", "0");
            (void)sysfs_write_str("out_voltage_filter_fir_en", "0");
            g_am_fir = 0;
            if (am && rx_am_fir_load() != 0) {
                snprintf(buf, sizeof(buf), "%ld", cur_fs);
                (void)sysfs_write_str("in_voltage_sampling_frequency", buf);
                (void)sysfs_write_str("out_voltage_sampling_frequency", buf);
                dvbt_clock_unlock(lk);
                g_cached_freq_hz = was_freq; g_cached_fs_hz = was_fs; g_cached_bw_hz = was_bw;
                return -3;
            }
        }
        dvbt_clock_rx_set(target_fs);
        dvbt_clock_unlock(lk);

        snprintf(buf, sizeof(buf), "%ld", bw_hz);
        (void)sysfs_write_str("in_voltage_rf_bandwidth", buf);

        // A narrow channel starts at the offset of the last lock; the others need none (the FPGA finds it). AM ATV has a fixed one
        const long long was_afc = g_rx_afc_hz, was_slide = g_rx_slide_hz;
        const int was_step = g_rx_slide_step;
        long long nom = freq_hz;
        if (nom <= 0 && (was_afc != 0 || was_slide != 0 || slide != 0 || dvbt_narrow_find(bw_mhz) || am) &&
            sysfs_read_str("out_altvoltage0_RX_LO_frequency", buf, sizeof(buf)) == 0) {
            nom = rx_lo_nominal(strtoll(buf, NULL, 10));
            if ((am || was_afc == RXAM_LO_HZ || was_slide != 0) && llabs(nom - g_cached_freq_hz) < 1000) nom = g_cached_freq_hz;    // the LO reads back some Hz off
        }
        g_rx_afc_hz = (nom > 0 && am) ? RXAM_LO_HZ : (nom > 0 && dvbt_narrow_find(bw_mhz)) ? llround(g_rx_ppm * 1e-6 * (double)nom) : 0;
        g_rx_slide_step = nom > 0 ? slide : 0;
        g_rx_slide_hz = dvbt_slide_hz(g_rx_slide_step, target_fs);
        if (nom > 0) {
            snprintf(buf, sizeof(buf), "%lld", rx_lo_for(nom));
            if (sysfs_write_str("out_altvoltage0_RX_LO_frequency", buf) != 0) {
                g_rx_afc_hz = was_afc; g_rx_slide_hz = was_slide; g_rx_slide_step = was_step;
                return -1;
            }
        }

        if (gain_mode && gain_mode[0]) {
            char attr[48];
            int ch = (g_rf_port == 2) ? 1 : 0;
            snprintf(attr, sizeof(attr), "in_voltage%d_gain_control_mode", ch);
            (void)sysfs_write_str(attr, gain_mode);
            if (strcmp(gain_mode, "manual") == 0) {
                snprintf(buf, sizeof(buf), "%d", gain_db);
                snprintf(attr, sizeof(attr), "in_voltage%d_hardwaregain", ch);
                (void)sysfs_write_str(attr, buf);
            }
        }
        return 0;
    }

    // Fallback: remote LibreSDR over libiio (iio_attr -u ip:<g_remote_sdr>)
    // For 2 MHz and 6 MHz BW, keep shared AD9363A sampling_frequency FIXED at 6.857143 MSPS
    // and switch digital 3x <-> 1x decimation in pl_demod_live (/tmp/dvbt_rx_decim),
    // so changing RX BW NEVER disturbs an active 435.25 MHz full-duplex TX!
    if (g_remote_sdr[0]) {
        char cmd[1024];
        const char* gm = "slow_attack";
        if (gain_mode) {
            if (strcmp(gain_mode, "manual") == 0) gm = "manual";
            else if (strcmp(gain_mode, "fast_attack") == 0) gm = "fast_attack";
        }
        // Validate g_remote_sdr contains only safe hostname/IP characters (prevent shell injection)
        for (const char* p = g_remote_sdr; *p; ++p) {
            unsigned char c = (unsigned char)*p;
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  c == '.' || c == '-' || c == ':')) {
                return -1;
            }
        }
        int use_fixed_clk = (fs_hz == 6857143L);
        int decim = rx_bw_decim3(bw_mhz) ? 3 : 1;
        if (use_fixed_clk) {
            g_cached_fs_hz = 6857143L;
            snprintf(cmd, sizeof(cmd),
                     "iio_attr -u ip:%s -c ad9361-phy -i voltage0 rf_bandwidth %ld >/dev/null 2>&1 && "
                     "iio_attr -u ip:%s -c ad9361-phy -o altvoltage0 frequency %lld >/dev/null 2>&1 && "
                     "iio_attr -u ip:%s -c ad9361-phy -i voltage0 gain_control_mode %s >/dev/null 2>&1",
                     g_remote_sdr, bw_hz, g_remote_sdr, freq_hz, g_remote_sdr, gm);
        } else {
            snprintf(cmd, sizeof(cmd),
                     "iio_attr -u ip:%s -c ad9361-phy -i voltage0 sampling_frequency %ld >/dev/null 2>&1 && "
                     "iio_attr -u ip:%s -c ad9361-phy -i voltage0 rf_bandwidth %ld >/dev/null 2>&1 && "
                     "iio_attr -u ip:%s -c ad9361-phy -o altvoltage0 frequency %lld >/dev/null 2>&1 && "
                     "iio_attr -u ip:%s -c ad9361-phy -i voltage0 gain_control_mode %s >/dev/null 2>&1",
                     g_remote_sdr, fs_hz, g_remote_sdr, bw_hz, g_remote_sdr, freq_hz, g_remote_sdr, gm);
        }
        FILE* df = fopen("/tmp/dvbt_rx_decim", "w");
        if (df) { fprintf(df, "%d\n", decim); fclose(df); }
        int rc = system(cmd);
        if (rc == 0 && strcmp(gm, "manual") == 0) {
            snprintf(cmd, sizeof(cmd),
                     "iio_attr -u ip:%s -c ad9361-phy -i voltage0 hardwaregain %d >/dev/null 2>&1",
                     g_remote_sdr, gain_db);
            int rc2 = system(cmd);
            if (rc2 != 0) rc = rc2;
        }
        return (rc == 0) ? 0 : -1;
    }
    return -1;
}

// ============================================================================
// Built-in Multi-Viewer HTTP/1.1 Server (Keep-Alive Control + Zero-Contention
// Shared-Ring /stream.ts Broadcaster + 1 Hz Cached Telemetry)
// ============================================================================
#define MAX_HTTP_CLIENTS  32
#define MAX_HTTP_WORKERS  48
#define SHARED_RING_SZ    (188 * 21800) // 4,098,400 B (~4.1 MB, exact 188B mult, ~7.25 s @ 4.524 Mbps)
#define STREAM_DROP_GUARD 65536         // Safety margin before writer laps slow reader
#define STREAM_FASTFWD_LAG (188 * 1400) // 263,200 B (~0.46 s behind live edge after a slow-client drop)
#define STREAM_STALL_REAP_SEC 25.0      // Auto-reap zombie/paused /stream.ts sockets after 25s of 0 bytes sent

typedef struct {
    int      fd;
    uint64_t rd_abs;
    uint64_t bytes_sent;
    uint64_t dropped_pkts;
    int      had_drop;
    double   last_progress_ts;
} StreamClient;

typedef struct {
    // Dedicated fine-grained locks (NEVER held across network send/recv or sysfs I/O)
    pthread_mutex_t ring_lock;
    pthread_mutex_t client_lock;
    pthread_mutex_t stats_lock;
    pthread_mutex_t sysfs_lock;

    int             listen_fd;
    int             wake_pipe[2];
    int             wake_pending;
    int             port;
    char            web_dir[256];
    FpgaCtrl*       fpga;
    pthread_t       stream_tid;
    int             stream_started;

    // Single shared TS broadcast ring (one memcpy in stage2 for all viewers!)
    uint8_t*        tx_ring;
    uint64_t        wr_abs;
    uint64_t        stage2_lock_wait_us_max;

    // Active /stream.ts clients (owned exclusively by stream_thread_fn once added)
    StreamClient    clients[MAX_HTTP_CLIENTS];
    int             active_stream_clients;
    uint64_t        stream_bytes_sent;
    uint64_t        stream_drops_total;
    uint64_t        stream_drops_clients;
    uint64_t        stream_zombies_reaped;

    // HTTP/1.1 Keep-Alive worker counters (atomic)
    int             active_workers;
    uint64_t        http_conns_total;
    uint64_t        http_reqs_total;
    uint64_t        http_keepalive_reuses;
    uint64_t        http_503_total;

    // 1 Hz cached AD9361 sysfs + net_lock state (eliminates 6x SPI sysfs reads per poll!)
    double          sysfs_last_ts;
    uint64_t        sysfs_reads;
    long long       sys_freq_hz;
    long            sys_bw_hz;
    long            sys_fs_hz;
    double          sys_gain_db;
    double          sys_rssi_db;
    char            sys_gain_mode[32];
    int             sys_net_lock;
    int             sys_strong_cnt;   // consecutive 1 s samples with the AGC gain at or below rx_strong_gain_db()

    // Shared FEC & runtime telemetry snapshot
    int             ts_locked;
    uint64_t        ok_pkts;
    uint64_t        bad_pkts;
    uint64_t        rs_fixes;
    double          ts_mbps;
    double          fec_mbps;
    int             gi_sel;
    int             pipe_slots_used;
    int             pipe_slots_max;
    int             pipe_slots_cap;
    uint64_t        pipe_full_stalls;
    double          vit_mbps;
    double          stage2_mbps;
    double          proc_cpu_pct;
    long            rss_kb;
} WebServer;

static WebServer g_web;

static void web_wake_stream(WebServer* w) {
    if (w->wake_pipe[1] < 0) return;
    if (__atomic_exchange_n(&w->wake_pending, 1, __ATOMIC_ACQ_REL) == 0) {
        uint8_t b = 1;
        ssize_t r = write(w->wake_pipe[1], &b, 1);
        (void)r;
    }
}

static void web_broadcast_ts(WebServer* w, const uint8_t* data, size_t len) {
    if (w->port <= 0 || !w->tx_ring || len == 0) return;

    double t0 = now_sec();
    pthread_mutex_lock(&w->ring_lock);
    double wait_us = (now_sec() - t0) * 1e6;
    if (wait_us > (double)w->stage2_lock_wait_us_max) {
        w->stage2_lock_wait_us_max = (uint64_t)(wait_us + 0.5);
    }

    size_t pos = (size_t)(w->wr_abs % SHARED_RING_SZ);
    size_t first = SHARED_RING_SZ - pos;
    if (first > len) first = len;
    memcpy(w->tx_ring + pos, data, first);
    if (len > first) memcpy(w->tx_ring, data + first, len - first);
    __atomic_store_n(&w->wr_abs, w->wr_abs + len, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&w->ring_lock);

    if (__atomic_load_n(&w->active_stream_clients, __ATOMIC_RELAXED) > 0) {
        web_wake_stream(w);
    }
}

static int send_all_blocking(int fd, const void* buf, size_t len) {
    const uint8_t* p = (const uint8_t*)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int serve_file(int fd, const char* path, const char* ctype, int keep_alive, const char* cache_ctrl) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        char r404[256];
        int hl = snprintf(r404, sizeof(r404),
                          "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: %s\r\n\r\nNot Found",
                          keep_alive ? "keep-alive" : "close");
        return send_all_blocking(fd, r404, (size_t)hl);
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0) sz = 0;
    fseek(f, 0, SEEK_SET);
    char hdr[384];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %ld\r\n"
                        "Cache-Control: %s\r\nConnection: %s\r\n%s\r\n",
                        ctype, sz,
                        cache_ctrl ? cache_ctrl : "no-cache",
                        keep_alive ? "keep-alive" : "close",
                        keep_alive ? "Keep-Alive: timeout=15, max=200\r\n" : "");
    if (send_all_blocking(fd, hdr, (size_t)hlen) != 0) { fclose(f); return -1; }
    uint8_t buf[32768];
    size_t n;
    int rc = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (send_all_blocking(fd, buf, n) != 0) { rc = -1; break; }
    }
    fclose(f);
    return rc;
}

static void sysfs_cache_invalidate(WebServer* w) {
    pthread_mutex_lock(&w->sysfs_lock);
    w->sysfs_last_ts = 0.0;
    pthread_mutex_unlock(&w->sysfs_lock);
}

// Input too strong (issue 12). With an AGC mode the AD9361 lowers its gain as the input rises. In the full
// gain table the LNA, mixer and TIA are at (or one step from) their minimum from about 9 dB above the
// bottom of the table down: below that only the baseband filter gain is left, so the AGC can no longer
// unload the front end. On the bench the MER was about 2 dB low with the gain at 7 dB on 435 MHz and normal
// 4 dB of input lower. The table starts at -1 dB below 1.3 GHz, -3 dB up to 4 GHz and -10 dB above.
// A warning level, not a measurement: the chip has no clip indicator we read.
#define RX_STRONG_MARGIN_DB 9.0
#define RX_STRONG_SAMPLES   2      // consecutive 1 s readings before the status says so
static double rx_strong_gain_db(long long freq_hz) {
    double table_min = (freq_hz < 1300000000LL) ? -1.0 : (freq_hz < 4000000000LL) ? -3.0 : -10.0;
    return table_min + RX_STRONG_MARGIN_DB;
}

static int rx_gain_is_agc(const char* gain_mode) { return strcmp(gain_mode, "manual") != 0; }

static void sysfs_cache_get(WebServer* w, long long* freq_hz, long* bw_hz, long* fs_hz,
                            char* gmode, size_t gmode_sz, double* gain_db, double* rssi_db,
                            int* net_lock_active, int* input_strong) {
    double now = now_sec();
    pthread_mutex_lock(&w->sysfs_lock);
    if (w->sysfs_last_ts == 0.0 || (now - w->sysfs_last_ts) >= 1.0) {
        char sbuf[64];
        long long fhz = g_cached_freq_hz;
        long bhz = g_cached_bw_hz, shz = g_cached_fs_hz;
        double gdb = g_cached_gain_db, rdb = 0.0;
        char gm[32];
        snprintf(gm, sizeof(gm), "%s", g_cached_gmode);

        if (sysfs_read_str("out_altvoltage0_RX_LO_frequency", sbuf, sizeof(sbuf)) == 0) fhz = rx_lo_nominal(strtoll(sbuf, NULL, 10));
        if (sysfs_read_str("in_voltage_rf_bandwidth", sbuf, sizeof(sbuf)) == 0) bhz = strtol(sbuf, NULL, 10);
        if (sysfs_read_str("in_voltage_sampling_frequency", sbuf, sizeof(sbuf)) == 0) shz = strtol(sbuf, NULL, 10);
        int rf_port = (g_rf_port == 2) ? 2 : 1;
        char rattr[48];
        snprintf(rattr, sizeof(rattr), "in_voltage%d_gain_control_mode", rf_port - 1);
        if (sysfs_read_str(rattr, sbuf, sizeof(sbuf)) == 0) {
            if (!g_gain_held) snprintf(gm, sizeof(gm), "%.31s", sbuf);
        }
        snprintf(rattr, sizeof(rattr), "in_voltage%d_hardwaregain", rf_port - 1);
        if (sysfs_read_str(rattr, sbuf, sizeof(sbuf)) == 0) gdb = strtod(sbuf, NULL);
        snprintf(rattr, sizeof(rattr), "in_voltage%d_rssi", rf_port - 1);
        if (sysfs_read_str(rattr, sbuf, sizeof(sbuf)) == 0) rdb = strtod(sbuf, NULL);

        DvbtNetLock nl;
        dvbt_net_lock_load(&nl);

        w->sys_freq_hz = fhz;
        w->sys_bw_hz = bhz;
        w->sys_fs_hz = shz;
        w->sys_gain_db = gdb;
        w->sys_rssi_db = rdb;
        snprintf(w->sys_gain_mode, sizeof(w->sys_gain_mode), "%s", gm);
        w->sys_net_lock = dvbt_net_lock_is_active(&nl);
        if (rx_gain_is_agc(gm) && gdb <= rx_strong_gain_db(fhz)) { if (w->sys_strong_cnt < 1000) w->sys_strong_cnt++; }
        else w->sys_strong_cnt = 0;
        w->sysfs_last_ts = now;
        w->sysfs_reads++;
    }
    *freq_hz = w->sys_freq_hz;
    *bw_hz = w->sys_bw_hz;
    *fs_hz = w->sys_fs_hz;
    *gain_db = w->sys_gain_db;
    *rssi_db = w->sys_rssi_db;
    snprintf(gmode, gmode_sz, "%s", w->sys_gain_mode);
    *net_lock_active = w->sys_net_lock;
    if (input_strong) *input_strong = w->sys_strong_cnt >= RX_STRONG_SAMPLES;
    pthread_mutex_unlock(&w->sysfs_lock);
}

static const char* rx_std_id(int s) { return s == 3 ? "amatv" : s == 2 ? "fmatv" : s == 1 ? "dvbt2" : "dvbt"; }
static const char* rx_std_text(int s) { return s == 3 ? "AM ATV" : s == 2 ? "FM ATV" : s == 1 ? "DVB-T2" : "DVB-T"; }
// The end of /api/status: ,"standard":..,"t2":{..}} written over the closing brace
static void rx_t2_status_json(char* out, size_t sz, const FpgaCtrl* f) {
    static const char* mods[4] = {"QPSK", "16QAM", "64QAM", "256QAM"};
    static const char* rates[8] = {"1/2", "3/5", "2/3", "3/4", "4/5", "5/6", "1/3", "2/5"};
    RxT2Snap s;
    pthread_mutex_lock(&g_t2_mtx);
    s = g_t2_snap;
    pthread_mutex_unlock(&g_t2_mtx);
    const dvbt2_demod_status_t* d = &s.st;
    int lk = s.active && d->locked;
    char aj[384];
    rx_auto_json(aj, sizeof(aj));
    snprintf(out, sz,
             ",\"auto\":%s,\"standard\":\"%s\",\"t2\":{\"supported\":%s,\"active\":%s,\"locked\":%s,"
             "\"modulation\":\"%s\",\"rate\":\"%s\",\"lite\":%s,\"gi\":\"1/%d\",\"pp\":%d,\"rotated\":%s,"
             "\"data_symbols\":%d,\"fec_blocks\":%d,\"ti\":%d,\"frame_idx\":%d,\"cell_id\":%d,\"network_id\":%d,"
             "\"t2_system_id\":%d,\"mer_db\":%.1f,\"icfo\":%d,\"frame_sync\":%s,\"p1_count\":%u,\"p1_refused\":%u,"
             "\"fpga_records\":%u,\"fpga_dropped\":%u,\"frames\":%u,\"frames_bad\":%u,\"frames_broken\":%u,"
             "\"frames_skipped\":%u,\"records\":%llu,\"resyncs\":%u,\"l1_decodes\":%u,"
             "\"l1_ok\":%u,\"l1_fail\":%u,\"mode_changes\":%u,\"blocks\":%llu,\"bad_blocks\":%llu,"
             "\"ldpc_iterations\":%.2f,\"bch_corrected\":%llu,\"stray_words\":%llu,"
             "\"hw_backend\":{\"supported\":%s,\"active\":%s,\"mode_ok\":%s,\"ldpc_fail\":%llu,"
             "\"overrun_blocks\":%llu,\"seq_errors\":%llu,\"blocks_dropped\":%llu,\"configurations\":%u,"
             "\"hw_frames_broken\":%u,\"hw_p2_dropped\":%u,\"hw_map_overflow\":%s,\"hw_overrun\":%s}}}",
             aj, rx_std_id(g_rx_standard), (f && f->t2_ok) ? "true" : "false", s.active ? "true" : "false",
             lk ? "true" : "false", lk ? mods[d->cfg.plp_mod & 3] : "", lk ? rates[d->cfg.plp_cod & 7] : "", (lk && d->cfg.lite) ? "true" : "false",
             lk ? (32 >> (d->cfg.gi & 3)) : 0, lk ? d->cfg.pp : 0, (lk && d->cfg.plp_rotation) ? "true" : "false",
             lk ? d->cfg.data_symbols : 0, lk ? d->cfg.fec_blocks : 0, lk ? d->cfg.ti_blocks : 0, lk ? d->l1.frame_idx : 0,
             lk ? d->cfg.cell_id : 0, lk ? d->cfg.network_id : 0, lk ? d->cfg.t2_system_id : 0,
             (lk && d->frames) ? (double)d->mer_db : -99.0, s.icfo, s.frame_sync ? "true" : "false", s.p1_count, s.p1_refused,
             s.fpga_records, s.fpga_dropped, d->frames, d->frames_bad, d->frames_broken,
             d->frames_skipped, (unsigned long long)d->records, d->resyncs, d->l1_decodes, d->l1_ok, d->l1_fail,
             d->mode_changes, (unsigned long long)d->blocks, (unsigned long long)d->bad_blocks,
             d->blocks ? (double)d->ldpc_iterations / (double)d->blocks : 0.0,
             (unsigned long long)d->bch_corrected, (unsigned long long)d->stray_words,
             // hw_backend: supported = the bitstream has it (or -H); active = FEC blocks are coming
             // from the hardware; mode_ok = the signal's mode is one the hardware handles
             ((f && f->t2be_ok) || s.be_file) ? "true" : "false", (s.active && s.be_on && d->locked) ? "true" : "false",
             (s.active && d->be_supported) ? "true" : "false", (unsigned long long)d->be_ldpc_fail,
             (unsigned long long)d->be_overrun, (unsigned long long)d->be_seq_errors, (unsigned long long)d->be_dropped,
             d->be_cfg_changes, s.be_hw_broken, s.be_hw_p2_dropped, (s.be_hw_flags & 1U) ? "true" : "false",
             (s.be_hw_flags & 2U) ? "true" : "false");
}

// GET and POST /api/standard
static void rx_standard_json(const WebServer* w, char* out, size_t sz) {
    int have = (w->fpga && w->fpga->t2_ok) ? 1 : 0;
    char fj[1400];
    rxfm_json(fj, sizeof(fj));
    snprintf(out, sz, "{\"ok\":true,\"standard\":\"%s\",\"t2_supported\":%s,\"standards\":[\"dvbt\"%s%s%s],"
             "\"t2_bandwidths_mhz\":%s,\"bw_mhz\":%.3g,\"fm_supported\":%s,\"fm_bandwidths_mhz\":%s,\"am_supported\":%s%s}",
             rx_std_id(g_rx_standard), have ? "true" : "false", have ? ",\"dvbt2\"" : "", g_rxfm_regs ? ",\"fmatv\"" : "", g_rxfm_am ? ",\"amatv\"" : "", t2_bw_json(),
             rx_bw_from_filter(g_cached_bw_hz), g_rxfm_regs ? "true" : "false", g_rxfm_regs ? RXFM_BWS_JSON : "[]", g_rxfm_am ? "true" : "false", fj);
}

// GET /api/capabilities (doc/dvbt_api_capabilities.md): what this board and bitstream can receive, for a
// program that fills its lists from the board. The DVB-T lists are those of "capabilities" in /api/status.
static void rx_caps_json(const WebServer* w, char* out, size_t sz) {
    const FpgaCtrl* f = w->fpga;
    int have_fpga = (f && f->regs) ? 1 : 0;
    uint32_t cap = have_fpga ? f->regs[REG_CAP_VER] : 0U;
    int have_t2 = (f && f->t2_ok) ? 1 : 0;
    char dev_name[DVBT_DEVNAME_MAX + 1];
    dvbt_device_name(dev_name, sizeof(dev_name));
    snprintf(out, sz,
        "{\"ok\":true,\"schema\":1,\"role\":\"rx\",\"device_name\":\"%s\","
        "\"fpga\":{\"present\":%s,\"cap_ver\":\"0x%08X\",\"hw_fec\":%s,\"tps\":%s,\"mer\":%s},"
        "\"standards\":[\"dvbt\"%s%s%s],"
        "\"freq_mhz\":{\"min\":70,\"max\":6000},\"rf_ports\":[1%s],"
        "\"gain_modes\":[\"slow_attack\",\"fast_attack\",\"manual\"],\"pilot_smooth\":[1%s],"
        "\"bandwidths_mhz\":[%s1,1.7,2,3,4,5,6,7,8],"
        "\"dvbt\":{\"bandwidths_mhz\":[%s1,1.7,2,3,4,5,6,7,8],\"modulations\":[%s],\"code_rates\":[%s],"
        "\"guard_intervals\":[\"1/32\",\"1/16\",\"1/8\",\"1/4\"],\"fft_modes\":[\"2K\"],\"hierarchical\":false,"
        "\"gi_search\":%s,\"code_rate_search\":%s},"
        "\"dvbt2\":{\"supported\":%s,\"bandwidths_mhz\":%s,\"hw_decoder\":%s,"
        "\"software_limits\":[{\"max_bw_mhz\":2,\"modulation\":\"256QAM\"},{\"max_bw_mhz\":4,\"modulation\":\"16QAM\"},"
        "{\"max_bw_mhz\":6,\"modulation\":\"QPSK\"}]},"
        "\"duplex\":{\"shared_clock\":true,\"free_bandwidths_mhz\":[2,6]},"
        "\"outputs\":{\"stream\":\"/stream.ts\",\"forward\":\"/api/forward\",\"spectrum_service\":\"/api/spectrum_service\"},"
        "\"standard\":\"/api/standard\"}",
        dev_name, have_fpga ? "true" : "false", (unsigned)cap,
        (f && f->hw_fec_ok) ? "true" : "false", (f && f->tps_ok) ? "true" : "false", (f && f->mer_ok) ? "true" : "false",
        have_t2 ? ",\"dvbt2\"" : "", g_rxfm_regs ? ",\"fmatv\"" : "", g_rxfm_am ? ",\"amatv\"" : "",
        (have_fpga && f->chan_sel_ok) ? ",2" : "", (have_fpga && f->smooth_ok) ? ",3,5,7" : "",
        dvbt_narrow_json(g_rx_narrow, g_rx_cic_low), dvbt_narrow_json(g_rx_narrow, g_rx_cic_low),
        g_fec_qam ? "\"QPSK\",\"16-QAM\",\"64-QAM\"" : "\"QPSK\"",
        g_fec_all_rates ? "\"1/2\",\"2/3\",\"3/4\",\"5/6\",\"7/8\"" : "\"1/2\",\"2/3\"",
        (f && f->tps_ok && f->hw_fec_en) ? "true" : "false", (f && f->fec_auto_default) ? "true" : "false",
        have_t2 ? "true" : "false", have_t2 ? t2_bw_json() : "[]", (f && f->t2be_ok) ? "true" : "false");
}

static int rx_standard_parse(const char* s) {   // 0 = DVB-T, 1 = DVB-T2, 2 = FM ATV, 3 = AM ATV, -1 = none of them
    if (!strcasecmp(s, "dvbt") || !strcasecmp(s, "dvb-t")) return 0;
    if (!strcasecmp(s, "dvbt2") || !strcasecmp(s, "dvb-t2")) return 1;
    if (!strcasecmp(s, "fmatv") || !strcasecmp(s, "fm-atv")) return 2;
    if (!strcasecmp(s, "amatv") || !strcasecmp(s, "am-atv")) return 3;
    return -1;
}
#define RX_ERR_BAD_STD "{\"ok\":false,\"code\":\"bad_standard\",\"error\":\"standard must be dvbt, dvbt2, fmatv or amatv.\"}"
#define RX_ERR_NO_AUTO "{\"ok\":false,\"code\":\"auto_unsupported\",\"error\":\"This receiver cannot find the bandwidth by itself.\"}"
#define RX_ERR_RADIO   "{\"ok\":false,\"code\":\"radio\",\"error\":\"The radio did not take the new sample rate.\"}"
#define RX_ERR_NO_FM   "{\"ok\":false,\"code\":\"fm_unsupported\",\"fm_supported\":false,\"error\":\"This FPGA bitstream has no FM ATV receiver.\"}"
#define RX_ERR_NO_AM   "{\"ok\":false,\"code\":\"am_unsupported\",\"am_supported\":false,\"error\":\"This FPGA bitstream has no AM ATV receiver.\"}"
#define RX_ERR_NO_T2   "{\"ok\":false,\"code\":\"t2_unsupported\",\"t2_supported\":false,\"error\":\"This FPGA bitstream has no DVB-T2 receive mode.\"}"
static const char* rx_err_t2_bw(char* b, size_t sz) {
    snprintf(b, sz, "{\"ok\":false,\"code\":\"t2_bandwidth\",\"t2_bandwidths_mhz\":%s,\"error\":\"DVB-T2 is received up to 6 MHz on this board (wider channels are too fast for its processor), and in narrow channels when the bitstream has them.\"}", t2_bw_json());
    return b;
}
#define RX_ERR_CLOCK   "{\"ok\":false,\"code\":\"tx_active\",\"error\":\"The transmitter is on the air and shares the sample clock: this receive bandwidth has to wait until it stops.\"}"

static void build_status_json(WebServer* w, char* out, size_t out_sz, int ok_flag, const char* err_msg) {
    long long freq_hz = g_cached_freq_hz;
    long bw_hz = g_cached_bw_hz, fs_hz = g_cached_fs_hz;
    double gain_db = g_cached_gain_db, rssi_db = 0.0;
    char gain_mode[32];
    int net_lock_active = 0, input_strong = 0;

    sysfs_cache_get(w, &freq_hz, &bw_hz, &fs_hz, gain_mode, sizeof(gain_mode),
                    &gain_db, &rssi_db, &net_lock_active, &input_strong);
    int rf_port = (g_rf_port == 2) ? 2 : 1;
    int port_sel_ok = (w->fpga && w->fpga->regs && w->fpga->chan_sel_ok) ? 1 : 0;
    int smooth_ok = (w->fpga && w->fpga->regs && w->fpga->smooth_ok) ? 1 : 0;
    // Pre-Viterbi BER over the window since the previous status call (>= 0.5 s), and the
    // QPSK SNR that gives it: BER = Q(sqrt(Es/N0)) -> Es/N0 by bisection on erfc.
    static double pv_ber = -1.0, pv_t_last = 0.0;
    static uint64_t pv_err_last = 0, pv_bits_last = 0, pv_gen_last = 0;
    double cur_pv_ber = -1.0;
    double cpu_tot = -1.0, cpu_main = 0.0, cpu_acs = 0.0, cpu_ber = 0.0, cpu_st2 = 0.0;
    {
        double tnow = now_sec();
        pthread_mutex_lock(&g_pv_mtx);
        uint64_t e = g_pv_err, nb = g_pv_bits, gen = g_pv_gen;
        if (gen != pv_gen_last) {
            pv_ber = -1.0;
            pv_err_last = e;
            pv_bits_last = nb;
            pv_t_last = tnow;
            pv_gen_last = gen;
        } else if (tnow - pv_t_last >= 0.5) {
            uint64_t de = e - pv_err_last, dn = nb - pv_bits_last;
            pv_ber = (dn >= 10000) ? (double)de / (double)dn : -1.0;
            pv_err_last = e; pv_bits_last = nb; pv_t_last = tnow;
        }
        cur_pv_ber = pv_ber;
        cpu_tot  = g_cpu_pct_total;
        cpu_main = g_cpu_pct_main;
        cpu_acs  = g_cpu_pct_acs;
        cpu_ber  = g_cpu_pct_ber;
        cpu_st2  = g_cpu_pct_stage2;
        pthread_mutex_unlock(&g_pv_mtx);
    }
    double soft_mean_snap = 0.0;
    int soft_gain_snap = 8;
    pthread_mutex_lock(&g_soft_mtx);
    soft_mean_snap = g_soft_mean_ema;
    soft_gain_snap = g_soft_gain_q3;
    pthread_mutex_unlock(&g_soft_mtx);
    double snr_est = -99.0;
    if (cur_pv_ber > 1e-7 && cur_pv_ber < 0.45) {
        double lo = -10.0, hi = 30.0;                 // dB
        for (int it = 0; it < 40; ++it) {
            double mid = 0.5 * (lo + hi);
            double ber = 0.5 * erfc(sqrt(pow(10.0, mid / 10.0)) / sqrt(2.0));
            if (ber > cur_pv_ber) lo = mid; else hi = mid;
        }
        snr_est = 0.5 * (lo + hi);
    }
    int smooth_taps = smooth_ok ? pilot_sel_to_taps(w->fpga->sp_smooth) : 1;

    int fpga_present = 0, gi_l = 0, eq_l = 0, agc = 0, icfo = 0, decim3 = 0, hw_fec = 0, mer_ok = 0;
    int hw_ts_l = 0;
    char tps_json[768], tps_note[160];
    tps_status_json(w->fpga, tps_json, sizeof(tps_json), tps_note, sizeof(tps_note));
    // rx_note: the TPS note first, then the input level warning
    char input_note[128] = "", rx_note[300];
    if (input_strong)
        snprintf(input_note, sizeof(input_note), "Input very strong (AGC gain %.0f dB): the front end may be overloaded, "
                 "reduce the level into the receiver", gain_db);
    snprintf(rx_note, sizeof(rx_note), "%s%s%s", tps_note, (tps_note[0] && input_note[0]) ? ". " : "", input_note);
    char chg_json[400], ctl_json[400];
    dvbt_control_change_json(chg_json, sizeof(chg_json));   // who last retuned this receiver (issue 16)
    dvbt_claim_status_json(ctl_json, sizeof(ctl_json));     // who holds the control claim, if anyone
    double fcfo = 0.0, mer_db = -1.0, carrier_hz = 0.0;
    uint32_t dma_w = 0;
    if (w->fpga && w->fpga->regs) {
        fpga_present = 1;
        uint32_t st = w->fpga->regs[REG_STATUS];
        hw_ts_l = (int)((st >> 16) & 1U);
        int32_t cfo = (int32_t)w->fpga->regs[REG_CFO_INC];
        dma_w = w->fpga->regs[REG_DMA_WORDS];
        decim3 = w->fpga->decim3 ? 1 : 0;
        hw_fec = w->fpga->hw_fec_en ? 1 : 0;
        gi_l = (int)(st & 1U);
        eq_l = (int)((st >> 1) & 1U);
        agc  = (int)((st >> 4) & 0x1FU);
        icfo = (int)((st >> 9) & 0x7FU);
        if (icfo & 0x40) icfo -= 128;
        double eff_fs = (double)fs_hz / (double)dvbt_cic_ratio(dvbt_cic_have(rx_bw_from_filter(g_cached_bw_hz), g_rx_narrow, g_rx_cic_low), decim3);
        fcfo = (double)cfo / 4294967296.0 * eff_fs;
        carrier_hz = eff_fs / 2048.0;            // 2K carrier spacing (one integer-CFO bin)
        mer_ok = w->fpga->mer_ok ? 1 : 0;
        // pilot_eq's MER block slices 16/64-QAM itself (CAP_VER[6]): same formula in every mode
        if (eq_l) mer_db = fpga_read_mer(w->fpga);
    }

    pthread_mutex_lock(&w->stats_lock);
    int ts_l      = w->ts_locked;
    uint64_t okp  = w->ok_pkts;
    uint64_t badp = w->bad_pkts;
    uint64_t rsf  = w->rs_fixes;
    double ts_r   = w->ts_mbps;
    double fec_r  = w->fec_mbps;
    int gi_s      = w->gi_sel;
    double cpu_p  = w->proc_cpu_pct;
    int p_used    = w->pipe_slots_used;
    int p_max     = w->pipe_slots_max;
    uint64_t p_st = w->pipe_full_stalls;
    pthread_mutex_unlock(&w->stats_lock);

    int ncli = __atomic_load_n(&w->active_stream_clients, __ATOMIC_RELAXED);
    uint64_t drops_tot = __atomic_load_n(&w->stream_drops_total, __ATOMIC_RELAXED);

    // ---- Receiver summary for the app: decoder, capabilities, locks, cfo_hz, ts_bitrate_bps ----
    const FpgaCtrl* fc = w->fpga;
    int tps_ok_cap = (fc && fc->tps_ok) ? 1 : 0;
    int tps_lock = 0, tps_applied = 0;
    {
        double tnow = now_sec();
        pthread_mutex_lock(&g_tps.mtx);
        tps_lock = g_tps.last.valid && (tnow - g_tps.t_valid) <= TPS_EXPIRE_S && g_tps.stable >= TPS_STABLE_FRAMES;
        tps_applied = g_tps.applied;
        pthread_mutex_unlock(&g_tps.mtx);
    }
    // AGC: settled once the AD9361 gain has not moved (> 0.5 dB) for 1 s; a fixed (manual) gain is settled
    static double agc_gain_last = -1000.0, agc_t_change = 0.0;
    int agc_l;
    {
        double tnow = now_sec();
        if (fabs(gain_db - agc_gain_last) > 0.5) { agc_gain_last = gain_db; agc_t_change = tnow; }
        agc_l = (strcmp(gain_mode, "manual") == 0) || (tnow - agc_t_change >= 1.0);
    }
    int fec_l = hw_fec ? hw_ts_l : ts_l;     // HW: Viterbi / sync / RS frame lock (STATUS[16])
    // DVB-T2: the DVB-T equalizer and TPS are off. Their locks stand for the same steps there, so that a client that
    // only knows DVB-T sees the stages pass: frames found, L1 read (the mode), packets.
    int eq_hw = eq_l;
    double fm_cfo = 0.0;
    if (g_rx_standard >= 2) {       // likewise: lines found, pictures found, packets
        pthread_mutex_lock(&g_rxfm_mtx);
        gi_l = g_rxfm_snap.active && g_rxfm_snap.line_locked;
        eq_l = tps_lock = g_rxfm_snap.active && g_rxfm_snap.locked;
        if (eq_l) fm_cfo = g_rxfm_snap.cfo_hz;
        pthread_mutex_unlock(&g_rxfm_mtx);
        fec_l = ts_l;
        mer_db = -1.0;
    }
    if (g_rx_standard == 1) {
        pthread_mutex_lock(&g_t2_mtx);
        int t2_lk = g_t2_snap.active && g_t2_snap.st.locked;
        gi_l = t2_lk || (g_t2_snap.active && g_t2_snap.frame_sync);
        pthread_mutex_unlock(&g_t2_mtx);
        eq_l = tps_lock = t2_lk;
        fec_l = ts_l;
    }
    // Acquisition stages in order; "stage" = the last one reached without a gap
    const char* stage = "none";
    if (agc_l) { stage = "agc";
        if (gi_l) { stage = "gi";
            if (eq_l) { stage = "eq";
                if (tps_lock || !tps_ok_cap) { stage = tps_ok_cap ? "tps" : "eq";
                    if (fec_l) { stage = "fec";
                        if (ts_l) stage = "ts"; } } } } }
    char locks_json[256];
    snprintf(locks_json, sizeof(locks_json),
             "{\"agc\":%s,\"gi\":%s,\"tps\":%s,\"eq\":%s,\"fec\":%s,\"ts\":%s,\"stage\":\"%s\"}",
             agc_l ? "true" : "false", gi_l ? "true" : "false", tps_lock ? "true" : "false",
             eq_l ? "true" : "false", fec_l ? "true" : "false", ts_l ? "true" : "false", stage);

    // What the receiver is set to decode now
    int all_rates = g_fec_all_rates;
    const char* rate_src = tps_applied ? "tps" : (fc && fc->fec_auto) ? "search" : "fixed";
    char decoder_json[384];
    snprintf(decoder_json, sizeof(decoder_json),
             "{\"modulation\":\"%s\",\"code_rate\":\"%s\",\"guard_interval\":\"%s\",\"mode\":\"2K\","
             "\"hierarchy\":\"none\",\"bandwidth_hz\":%ld,\"freq_hz\":%lld,\"follow_tps\":%s,"
             "\"code_rate_source\":\"%s\",\"code_rate_search\":%s,\"gi_search\":%s,\"hw_fec\":%s}",
             dvbt_tps_const_str(g_fec_qam ? g_constel : 0), fec_rate_text(), dvbt_tps_gi_str(gi_s), bw_hz, freq_hz, tps_ok_cap ? "true" : "false",
             rate_src, (fc && fc->fec_auto) ? "true" : "false",
             (tps_ok_cap && hw_fec) ? "true" : "false", hw_fec ? "true" : "false");

    // What this board and bitstream can decode
    char caps_json[384];
    snprintf(caps_json, sizeof(caps_json),
             "{\"modulations\":[%s],\"code_rates\":[%s],"
             "\"guard_intervals\":[\"1/32\",\"1/16\",\"1/8\",\"1/4\"],\"fft_modes\":[\"2K\"],"
             "\"hierarchical\":false,\"bandwidths_mhz\":[%s1,1.7,2,3,4,5,6,7,8],"
             "\"hw_fec\":%s,\"tps\":%s,\"mer\":%s}",
             g_fec_qam ? "\"QPSK\",\"16-QAM\",\"64-QAM\"" : "\"QPSK\"",
             all_rates ? "\"1/2\",\"2/3\",\"3/4\",\"5/6\",\"7/8\"" : "\"1/2\",\"2/3\"",
             dvbt_narrow_json(g_rx_narrow, g_rx_cic_low),
             (fc && fc->hw_fec_ok) ? "true" : "false", tps_ok_cap ? "true" : "false", mer_ok ? "true" : "false");

    // Carrier frequency offset: integer part (whole 2K carriers) + fractional part (NCO), valid with EQ lock
    // counted from the tuned frequency, also when a narrow channel was found beside it (g_rx_afc_hz)
    double cfo_hz = g_rx_standard >= 2 ? fm_cfo : g_rx_standard == 1 ? g_t2_cfo_hz : (fpga_present && eq_hw) ? (double)icfo * carrier_hz + fcfo + (double)g_rx_afc_hz : 0.0;
    char dev_name[DVBT_DEVNAME_MAX + 1];
    dvbt_device_name(dev_name, sizeof(dev_name));
    long long ts_bps = ts_l ? llround(ts_r * 1e6) : 0;

#ifdef __ARM_NEON
    const char* arch = hw_fec ? "FPGA-HW-FEC" : "ARM-NEON-DualCore";
#else
    const char* arch = hw_fec ? "FPGA-HW-FEC" : "Scalar-DualCore";
#endif

    // video codec of the received program, from its PAT / PMT; "unknown" without TS lock
    int vid_pid = 0, vid_st = 0;
    int vid_codec = ts_l ? codec_sniff_primary(&g_rx_codec, &vid_pid, &vid_st) : VC_UNKNOWN;

    snprintf(out, out_sz,
             "{\"ok\":%s,\"error\":\"%s\",\"device_name\":\"%s\",\"arch\":\"%s\",\"dma_mode\":\"%s\",\"net_lock\":%s,"
             "\"repeat_out\":%s,\"repeat_pkts\":%llu,"
             "\"ts_locked\":%s,\"ok_pkts\":%llu,\"bad_pkts\":%llu,\"rs_fixes\":%llu,"
             "\"ts_mbps\":%.3f,\"fec_mbps\":%.2f,\"http_clients\":%d,"
             "\"stream_drops\":%llu,\"proc_cpu_pct\":%.1f,\"pipe_used\":%d,\"pipe_max\":%d,\"pipe_stalls\":%llu,"
             "\"freq_hz\":%lld,\"bw_hz\":%ld,\"bw_mhz\":%.3g,\"fs_hz\":%ld,\"fec_rate\":\"%s\","
             "\"gain_mode\":\"%s\",\"gain_db\":%.2f,\"rssi_db\":%.2f,\"gi_sel\":%d,"
             "\"rf_port\":%d,\"rf_port_select\":%s,\"pilot_smooth\":%d,\"pilot_smooth_select\":%s,"
             "\"soft_target\":%d,\"soft_gain\":%.3f,\"soft_mean\":%.1f,\"vit_bits\":%d,"
             "\"pre_vit_ber\":%.3e,\"snr_est_db\":%.1f,\"mer_db\":%.1f,\"tps\":%s,\"rx_note\":\"%s\","
             "\"input_strong\":%s,\"input_note\":\"%s\",\"input_strong_gain_db\":%.0f,"
             "\"last_change\":%s,\"control\":%s,"
             "\"decoder\":%s,\"capabilities\":%s,\"locks\":%s,\"cfo_hz\":%.1f,\"lo_offset_hz\":%lld,\"ts_bitrate_bps\":%lld,"
             "\"cpu\":{\"total_pct\":%.0f,\"main_pct\":%.0f,\"viterbi_pct\":%.0f,\"ber_pct\":%.0f,\"stage2_pct\":%.0f,\"ber_every\":%d},"
             "\"video_codec\":\"%s\",\"video_stream_type\":%d,\"video_pid\":%d,"
             "\"fpga\":{\"present\":%s,\"hw_fec\":%s,\"gi_locked\":%s,\"eq_locked\":%s,\"decim3\":%s,"
             "\"icfo_bins\":%d,\"fcfo_hz\":%.2f,\"agc_shift\":%d,\"dma_words\":%u,\"mer\":%s,\"tps\":%s}}",
             ok_flag ? "true" : "false", err_msg ? err_msg : "", dev_name, arch,
             g_rx_direct_dma ? "direct_mmap" : "pipe",
             net_lock_active ? "true" : "false",
             g_repeat_out ? "true" : "false", (unsigned long long)g_repeat_pkts,
             ts_l ? "true" : "false",
             (unsigned long long)okp, (unsigned long long)badp, (unsigned long long)rsf,
             ts_r, fec_r, ncli,
             (unsigned long long)drops_tot, cpu_p, p_used, p_max, (unsigned long long)p_st,
             freq_hz, bw_hz, rx_bw_from_filter(bw_hz), fs_hz, fec_rate_text(),
             gain_mode, gain_db, rssi_db, gi_s,
             rf_port, port_sel_ok ? "true" : "false",
             smooth_taps, smooth_ok ? "true" : "false",
             g_soft_target, soft_gain_snap / 8.0, soft_mean_snap, g_vit_bits,
             ts_l ? cur_pv_ber : -1.0, ts_l ? snr_est : -99.0, mer_db, tps_json, rx_note,
             input_strong ? "true" : "false", input_note, rx_strong_gain_db(freq_hz), chg_json, ctl_json,
             decoder_json, caps_json, locks_json, cfo_hz, g_rx_afc_hz, ts_bps,
             cpu_tot, cpu_main, cpu_acs, cpu_ber, cpu_st2, g_pv_every,
             codec_name(vid_codec), vid_st, vid_pid,
             fpga_present ? "true" : "false",
             hw_fec ? "true" : "false",
             gi_l ? "true" : "false",
             eq_l ? "true" : "false",
             decim3 ? "true" : "false",
             icfo, fcfo, agc, dma_w, mer_ok ? "true" : "false",
             (w->fpga && w->fpga->tps_ok) ? "true" : "false");
    {   // DVB-T2 fields, in place of the closing brace
        size_t len = strlen(out);
        if (len > 0 && out[len - 1] == '}' && len + 1500 < out_sz) rx_t2_status_json(out + len - 1, out_sz - len + 1, w->fpga);
        len = strlen(out);
        if (len > 0 && out[len - 1] == '}' && len + 1500 < out_sz) {
            rxfm_json(out + len - 1, out_sz - len - 1);
            strcat(out, "}");
        }
    }
}

static void build_metrics_json(WebServer* w, char* out, size_t out_sz) {
    pthread_mutex_lock(&w->stats_lock);
    int ts_l      = w->ts_locked;
    uint64_t okp  = w->ok_pkts;
    uint64_t badp = w->bad_pkts;
    uint64_t rsf  = w->rs_fixes;
    double ts_r   = w->ts_mbps;
    double fec_r  = w->fec_mbps;
    int p_used    = w->pipe_slots_used;
    int p_max     = w->pipe_slots_max;
    int p_cap     = w->pipe_slots_cap;
    uint64_t p_st = w->pipe_full_stalls;
    double vit_r  = w->vit_mbps;
    double st2_r  = w->stage2_mbps;
    double cpu_p  = w->proc_cpu_pct;
    long rss_kb   = w->rss_kb;
    pthread_mutex_unlock(&w->stats_lock);

    pthread_mutex_lock(&w->ring_lock);
    uint64_t wr_abs = w->wr_abs;
    uint64_t lock_wait_us_max = w->stage2_lock_wait_us_max;
    pthread_mutex_unlock(&w->ring_lock);

    pthread_mutex_lock(&w->sysfs_lock);
    uint64_t sysfs_reads = w->sysfs_reads;
    pthread_mutex_unlock(&w->sysfs_lock);

    pthread_mutex_lock(&w->client_lock);
    int ncli = w->active_stream_clients;
    uint64_t max_lag = 0;
    for (int i = 0; i < MAX_HTTP_CLIENTS; ++i) {
        if (w->clients[i].fd >= 0 && wr_abs >= w->clients[i].rd_abs) {
            uint64_t lag = wr_abs - w->clients[i].rd_abs;
            if (lag > max_lag) max_lag = lag;
        }
    }
    uint64_t bytes_sent = w->stream_bytes_sent;
    uint64_t drops_tot = w->stream_drops_total;
    uint64_t drops_cli = w->stream_drops_clients;
    uint64_t zombies   = w->stream_zombies_reaped;
    pthread_mutex_unlock(&w->client_lock);

    int workers = __atomic_load_n(&w->active_workers, __ATOMIC_RELAXED);
    uint64_t conns = __atomic_load_n(&w->http_conns_total, __ATOMIC_RELAXED);
    uint64_t reqs  = __atomic_load_n(&w->http_reqs_total, __ATOMIC_RELAXED);
    uint64_t ka    = __atomic_load_n(&w->http_keepalive_reuses, __ATOMIC_RELAXED);
    uint64_t r503  = __atomic_load_n(&w->http_503_total, __ATOMIC_RELAXED);

    int hw_fec = (w->fpga && w->fpga->hw_fec_en) ? 1 : 0;

    snprintf(out, out_sz,
             "{\"ok\":true,\"hw_fec\":%s,\"ts_locked\":%s,\"ok_pkts\":%llu,\"bad_pkts\":%llu,\"rs_fixes\":%llu,"
             "\"ts_mbps\":%.3f,\"fec_mbps\":%.2f,\"vit_mbps\":%.2f,\"stage2_mbps\":%.2f,"
             "\"proc_cpu_pct\":%.1f,\"rss_kb\":%ld,"
             "\"pipe_slots_used\":%d,\"pipe_slots_max\":%d,\"pipe_slots_cap\":%d,\"pipe_full_stalls\":%llu,"
             "\"shared_ring_bytes\":%u,\"ring_wr_bytes\":%llu,\"client_max_lag_bytes\":%llu,"
             "\"stage2_lock_wait_us_max\":%llu,"
             "\"http_clients\":%d,\"http_clients_max\":%d,\"http_workers\":%d,"
             "\"http_conns_total\":%llu,\"http_reqs_total\":%llu,\"http_keepalive_reuses\":%llu,\"http_503_total\":%llu,"
             "\"stream_bytes_sent\":%llu,\"stream_drops_total\":%llu,\"stream_drops_clients\":%llu,\"stream_zombies_reaped\":%llu,"
             "\"sysfs_reads\":%llu}",
             hw_fec ? "true" : "false",
             ts_l ? "true" : "false",
             (unsigned long long)okp, (unsigned long long)badp, (unsigned long long)rsf,
             ts_r, fec_r, vit_r, st2_r,
             cpu_p, rss_kb,
             p_used, p_max, p_cap, (unsigned long long)p_st,
             (unsigned)SHARED_RING_SZ, (unsigned long long)wr_abs, (unsigned long long)max_lag,
             (unsigned long long)lock_wait_us_max,
             ncli, MAX_HTTP_CLIENTS, workers,
             (unsigned long long)conns, (unsigned long long)reqs, (unsigned long long)ka, (unsigned long long)r503,
             (unsigned long long)bytes_sent, (unsigned long long)drops_tot, (unsigned long long)drops_cli, (unsigned long long)zombies,
             (unsigned long long)sysfs_reads);
}

static void rx_park_for_reacquire(FpgaCtrl* fpga, int restore_lo) {
    if (!fpga || !fpga->regs || !(fpga->regs[REG_STATUS] & 1U)) return;
    char cur_fbuf[64];
    if (sysfs_read_str("out_altvoltage0_RX_LO_frequency", cur_fbuf, sizeof(cur_fbuf)) != 0) return;
    long long cur_lo = strtoll(cur_fbuf, NULL, 10);
    if (cur_lo < 70000000LL) return;
    long long park_lo = (cur_lo > 5800000000LL) ? (cur_lo - 15000000LL) : (cur_lo + 15000000LL);
    char pbuf[64];
    snprintf(pbuf, sizeof(pbuf), "%lld", park_lo);
    if (sysfs_write_str("out_altvoltage0_RX_LO_frequency", pbuf) == 0) {
        struct timespec ts_poll = {0, 2000000L}; // 2 ms
        for (int tries = 0; tries < 40; ++tries) {
            if (!(fpga->regs[REG_STATUS] & 1U)) break;
            nanosleep(&ts_poll, NULL);
        }
        if (restore_lo) {
            snprintf(pbuf, sizeof(pbuf), "%lld", cur_lo);
            (void)sysfs_write_str("out_altvoltage0_RX_LO_frequency", pbuf);
        }
    }
}

// Narrow channels: move the receive LO beside the tuned frequency and start the core again
static void rx_afc_tune(FpgaCtrl* fpga, long long offset_hz) {
    char b[64];
    pthread_mutex_lock(&g_rx_lo_mtx);
    if (g_rx_stretch > 1.0 && !g_gi_search_restart &&   // not while (or just after) a request tunes the receiver
        sysfs_read_str("out_altvoltage0_RX_LO_frequency", b, sizeof(b)) == 0) {
        // from the frequency asked for: the LO reads back some Hz off, which would add up over the steps
        long long nom = rx_lo_nominal(strtoll(b, NULL, 10));
        if (llabs(nom - g_cached_freq_hz) < 1000) nom = g_cached_freq_hz;
        snprintf(b, sizeof(b), "%lld", nom + g_rx_slide_hz + offset_hz);
        if (sysfs_write_str("out_altvoltage0_RX_LO_frequency", b) == 0) g_rx_afc_hz = offset_hz;
    }
    pthread_mutex_unlock(&g_rx_lo_mtx);
    fpga_restart_core(fpga);
}

static int tx_lo_is_active(void) {
    char pd[16] = "1";
    if (sysfs_read_str("out_altvoltage1_TX_LO_powerdown", pd, sizeof(pd)) == 0) {
        return (atoi(pd) == 0) ? 1 : 0;
    }
    return 0;
}
// For the re-lock watchdogs. While the board transmits the receive LO stays where it is: each jump of it
// costs the transmitted signal a moment, measured as one or two lost blocks of a DVB-T2 signal per jump,
// every 4.2 s for as long as the receiver hears something it cannot decode. The core restart
// (fpga_restart_core) that follows is enough to start over.
static void rx_wd_park(FpgaCtrl* fpga) {
    if (!tx_lo_is_active()) rx_park_for_reacquire(fpga, 1);
}
// The transmitter is on the air and a receive bandwidth would need another sample clock (they share it)
static int rx_clock_blocked(long want_fs) {
    char b[64];
    if (!tx_lo_is_active() || sysfs_read_str("in_voltage_sampling_frequency", b, sizeof(b)) != 0) return 0;
    return labs(strtol(b, NULL, 10) - want_fs) > 50L;
}

// Another standard or width on the frequency the receiver has; the gain and the input stay. save: also after a
// restart. Returns what ad9361_configure does. With g_auto_mtx.
static int rx_channel_set(WebServer* w, int want, double bw, int save) {
    const double cur_bw = rx_bw_from_filter(g_cached_bw_hz);
    if (g_rx_standard < 2) g_rx_dvb_bw = cur_bw;
    // another bandwidth, or 1.7 MHz, whose sample rate depends on the standard
    const int reclock = !dvbt_bw_same(bw, cur_bw) || rx_bw_clock_hz(bw, want) != rx_bw_clock_hz(cur_bw, g_rx_standard);
    // the decimator too: a look of the automatic reception changes the clock without it
    if (want == g_rx_standard && !reclock && (!w->fpga || !w->fpga->regs || w->fpga->decim3 == rx_bw_decim3(bw))) return 0;
    // let go of the lock and start the searches over
    int rc = 0;
    pthread_mutex_lock(&g_rx_lo_mtx);
    rx_park_for_reacquire(w->fpga, 1);
    if (reclock) rc = ad9361_configure(0.0, bw, want, NULL, 0);
    if (rc == 0) g_gi_search_restart = 1;
    pthread_mutex_unlock(&g_rx_lo_mtx);
    if (rc != 0) return rc;
    if (save) {
        if (want != g_rx_standard || want >= 1) rx_std_save(want, bw);
        rx_tune_note(g_cached_freq_hz, want >= 2 ? g_rx_dvb_bw : bw, g_rf_port, g_cached_gmode, (int)g_cached_gain_db);
    }
    g_rx_standard = want;
    tps_reset();
    if (w->fpga && w->fpga->regs) {
        w->fpga->fec_auto = w->fpga->fec_auto_default;
        fpga_apply_ctrl(w->fpga, w->gi_sel & 3, rx_bw_decim3(bw));
    }
    g_gi_search_restart = 1;
    sysfs_cache_invalidate(w);
    pthread_mutex_lock(&g_pv_mtx);
    g_pv_gen++;
    pthread_mutex_unlock(&g_pv_mtx);
    g_cfg_seq++;
    return 0;
}

static int parse_json_double(const char* body, const char* key, double* val) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char* p = strstr(body, pat);
    if (!p) return -1;
    p = strchr(p + strlen(pat), ':');
    if (!p) return -1;
    *val = strtod(p + 1, NULL);
    return 0;
}

static int parse_json_str(const char* body, const char* key, char* out, size_t len) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char* p = strstr(body, pat);
    if (!p) return -1;
    p = strchr(p + strlen(pat), ':');
    if (!p) return -1;
    p = strchr(p, '"');
    if (!p) return -1;
    p++;
    const char* q = strchr(p, '"');
    if (!q) return -1;
    size_t n = (size_t)(q - p);
    if (n >= len) n = len - 1;
    memcpy(out, p, n);
    out[n] = '\0';
    return 0;
}

// ---- TS forward to a repeater on another board (GET / POST /api/forward; dvbt_feed.h) --------------------
// While on, and only while the receiver has TS lock, the decoded TS also goes over one TCP connection to
// the feed slot of a repeater on another board, which carries it as one more service of its multiplex.
// The credential is that slot's feed key (made on the repeater page); it is kept on this board's SD card
// (rx_forward.json) and is never returned by the API.
#define FWD_CFG_FILE   "/boot/dvbt/rx_forward.json"
#define FWD_RING_PKTS  8192u                     // 1.5 MB: 2 s at 6 Mbit/s
typedef struct {
    pthread_mutex_t lock;                        // configuration and status
    int       enabled, port, slot;
    char      host[64];
    char      key[FEED_KEY_HEX + 1];
    unsigned  cfg_gen;                           // bumps on every configuration change: the link restarts
    int       connected;
    char      err[96];
    double    t_conn;
    uint64_t  connects;
    // ring: one producer (the decoder, ts_emit_packet) and one consumer (fwd_thread_fn)
    uint8_t*  ring;
    uint64_t  wr, rd;                            // packets (atomic)
    uint64_t  sent_pkts, drop_pkts;              // atomic
    int       active;                            // atomic: the link is up, the decoder may fill the ring
} RxFwd;
static RxFwd g_fwd = {.lock = PTHREAD_MUTEX_INITIALIZER, .port = 8089, .slot = 1};

// decoder thread: one decoded TS packet (the caller checked g_fwd.active and TS lock)
static inline void fwd_push(const uint8_t pkt[188]) {
    if (pkt[1] == 0x1F && pkt[2] == 0xFF) return;                // null packets carry nothing
    uint64_t w = __atomic_load_n(&g_fwd.wr, __ATOMIC_RELAXED);
    uint64_t r = __atomic_load_n(&g_fwd.rd, __ATOMIC_ACQUIRE);
    if (w - r >= FWD_RING_PKTS) { __atomic_fetch_add(&g_fwd.drop_pkts, 1, __ATOMIC_RELAXED); return; }
    memcpy(g_fwd.ring + (size_t)(w % FWD_RING_PKTS) * 188, pkt, 188);
    __atomic_store_n(&g_fwd.wr, w + 1, __ATOMIC_RELEASE);
}

static const char* fwd_cfg_path(void) {
    return (dvbt_boot_sd_mounted() && access("/boot/dvbt", W_OK) == 0) ? FWD_CFG_FILE : "/tmp/dvbt_rx_forward.json";
}

// caller holds g_fwd.lock
static void fwd_save_locked(void) {
    char j[320];
    int n = snprintf(j, sizeof(j), "{\"enabled\":%s,\"host\":\"%s\",\"port\":%d,\"slot\":%d,\"key\":\"%s\"}\n",
                     g_fwd.enabled ? "true" : "false", g_fwd.host, g_fwd.port, g_fwd.slot, g_fwd.key);
    if (n > 0 && dvbt_atomic_write_file(fwd_cfg_path(), 0600, j, (size_t)n) != 0)
        fprintf(stderr, "[fwd] could not write %s\n", fwd_cfg_path());
    memset(j, 0, sizeof(j));
}

static int fwd_host_ok(const char* h) {
    size_t n = strlen(h);
    if (n == 0 || n > 63) return 0;
    for (size_t i = 0; i < n; ++i) {
        char c = h[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-')) return 0;
    }
    return 1;
}

static int fwd_json_bool(const char* b, const char* k, int* out) {
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", k);
    const char* p = strstr(b, pat);
    if (!p || (p = strchr(p + strlen(pat), ':')) == NULL) return -1;
    p++;
    while (*p == ' ') p++;
    if (strncmp(p, "true", 4) == 0 || *p == '1') { *out = 1; return 0; }
    if (strncmp(p, "false", 5) == 0 || *p == '0') { *out = 0; return 0; }
    return -1;
}

// ---- Spectrum service (dvbt_spectrum.c, doc/dvbt_spectrum_service.md) -------------------------------------
// This daemon only keeps its settings file; dvbt_spectrum reads the file when it changes, and leaves its state
// in SPEC_STATUS_FILE.
static void spec_json(char* out, size_t sz) {
    SpecCfg c;
    char st[512] = "";
    (void)spec_cfg_load(&c);
    FILE* f = fopen(spec_status_path(), "r");
    if (f) {
        size_t n = fread(st, 1, sizeof(st) - 1, f);
        fclose(f);
        st[n] = '\0';
        st[strcspn(st, "\n")] = '\0';
    }
    size_t n = (size_t)snprintf(out, sz, "{\"ok\":true,");
    n += spec_cfg_json(&c, out + n, sz - n - 600);
    snprintf(out + n, sz - n, ",\"status\":%s}", st[0] == '{' ? st : "null");
}

static int spec_config_apply(const char* body, char* err, size_t err_sz) {
    static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
    SpecCfg c;
    char t[3000] = "{";
    pthread_mutex_lock(&mtx);
    (void)spec_cfg_load(&c);
    int rc = spec_cfg_apply(&c, body, err, err_sz);
    if (rc == 0) {
        size_t n = 1 + spec_cfg_json(&c, t + 1, sizeof(t) - 4);
        n += (size_t)snprintf(t + n, sizeof(t) - n, "}\n");
        if (dvbt_atomic_write_file(spec_cfg_path(), 0644, t, n) != 0) { snprintf(err, err_sz, "cannot save the settings"); rc = -2; }
    }
    pthread_mutex_unlock(&mtx);
    return rc;
}

// Is there a signal? For dvbt_spectrum, which retunes (if asked to) only when there is none.
static void spec_rx_state(void) {
    static int was = -1;
    double t = now_sec();
    pthread_mutex_lock(&g_web.stats_lock);
    int rx = g_web.ts_locked;
    pthread_mutex_unlock(&g_web.stats_lock);
    pthread_mutex_lock(&g_tps.mtx);
    rx |= g_tps.last.valid && (t - g_tps.t_valid) <= TPS_EXPIRE_S;
    pthread_mutex_unlock(&g_tps.mtx);
    pthread_mutex_lock(&g_t2_mtx);
    rx |= g_t2_snap.active && (g_t2_snap.st.locked || g_t2_snap.frame_sync);
    pthread_mutex_unlock(&g_t2_mtx);
    rx |= rx_auto_on();     // it does its own looking
    if (rx == was) return;
    if (dvbt_atomic_write_file(SPEC_RX_FILE, 0644, rx ? "1\n" : "0\n", 2) == 0) was = rx;
}

// Merge the keys given ({"enabled","host","port","slot","key"}). 0 = ok, else -1 with a message.
// from_file: no validation message needed and nothing is saved.
static int fwd_config_apply(const char* b, int from_file, char* err, size_t err_sz) {
    char host[96] = "", key[96] = "";
    double dv;
    int en = -1, have_host, have_key, port = -1, slot = -1;
    have_host = parse_json_str(b, "host", host, sizeof(host)) == 0;
    have_key = parse_json_str(b, "key", key, sizeof(key)) == 0;
    (void)fwd_json_bool(b, "enabled", &en);
    if (parse_json_double(b, "port", &dv) == 0) port = (int)dv;
    if (parse_json_double(b, "slot", &dv) == 0) slot = (int)dv;
    if (have_host && host[0] && !fwd_host_ok(host)) { snprintf(err, err_sz, "host must be an IP address or a host name"); return -1; }
    if (have_key && key[0] && !feed_is_hex(key, FEED_KEY_HEX)) { snprintf(err, err_sz, "the feed key is 64 hex digits"); return -1; }
    if (port != -1 && (port < 1 || port > 65535)) { snprintf(err, err_sz, "port must be 1..65535"); return -1; }
    if (slot != -1 && (slot < 1 || slot > 3)) { snprintf(err, err_sz, "slot must be 1..3"); return -1; }
    pthread_mutex_lock(&g_fwd.lock);
    if (have_host) snprintf(g_fwd.host, sizeof(g_fwd.host), "%.63s", host);
    if (have_key) snprintf(g_fwd.key, sizeof(g_fwd.key), "%.64s", key);
    if (port != -1) g_fwd.port = port;
    if (slot != -1) g_fwd.slot = slot;
    if (en != -1) g_fwd.enabled = en;
    int rc = 0;
    if (g_fwd.enabled && (!g_fwd.host[0] || !g_fwd.key[0])) {
        g_fwd.enabled = 0;
        if (!from_file) { snprintf(err, err_sz, "set the repeater address and the feed key first"); rc = -1; }
    }
    g_fwd.cfg_gen++;
    g_fwd.err[0] = '\0';
    if (!from_file) fwd_save_locked();
    pthread_mutex_unlock(&g_fwd.lock);
    memset(key, 0, sizeof(key));
    return rc;
}

static void fwd_config_load(void) {
    const char* paths[2] = {FWD_CFG_FILE, "/tmp/dvbt_rx_forward.json"};
    for (int i = 0; i < 2; ++i) {
        FILE* f = fopen(paths[i], "r");
        if (!f) continue;
        char b[512], err[96];
        size_t n = fread(b, 1, sizeof(b) - 1, f);
        fclose(f);
        b[n] = '\0';
        (void)fwd_config_apply(b, 1, err, sizeof(err));
        memset(b, 0, sizeof(b));
        return;
    }
}

// GET /api/forward (the key itself is never returned)
static void fwd_status_json(char* out, size_t sz, int ts_locked) {
    pthread_mutex_lock(&g_fwd.lock);
    snprintf(out, sz,
             "{\"ok\":true,\"enabled\":%s,\"host\":\"%s\",\"port\":%d,\"slot\":%d,\"key_set\":%s,"
             "\"connected\":%s,\"connected_s\":%.0f,\"connects\":%llu,\"error\":\"%s\","
             "\"sent_pkts\":%llu,\"drop_pkts\":%llu,\"ts_locked\":%s}",
             g_fwd.enabled ? "true" : "false", g_fwd.host, g_fwd.port, g_fwd.slot, g_fwd.key[0] ? "true" : "false",
             g_fwd.connected ? "true" : "false", g_fwd.connected ? now_sec() - g_fwd.t_conn : -1.0,
             (unsigned long long)g_fwd.connects, g_fwd.err,
             (unsigned long long)__atomic_load_n(&g_fwd.sent_pkts, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&g_fwd.drop_pkts, __ATOMIC_RELAXED),
             ts_locked ? "true" : "false");
    pthread_mutex_unlock(&g_fwd.lock);
}

static int fwd_connect(const char* host, int port, char* err, size_t err_sz) {
    struct addrinfo hints, *res = NULL;
    char ps[8];
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(ps, sizeof(ps), "%d", port);
    if (getaddrinfo(host, ps, &hints, &res) != 0 || !res) { snprintf(err, err_sz, "cannot resolve %.60s", host); return -1; }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { freeaddrinfo(res); snprintf(err, err_sz, "no socket"); return -1; }
    struct timeval tv = {5, 0};
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));   // also bounds connect()
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (rc != 0) { snprintf(err, err_sz, "cannot reach %.48s:%d", host, port); close(fd); return -1; }
    return fd;
}

// sleep up to ms, ending early when the daemon stops or the configuration changes
static void fwd_wait(int ms, unsigned gen) {
    for (int t = 0; t < ms && !g_stop; t += 100) {
        pthread_mutex_lock(&g_fwd.lock);
        unsigned g = g_fwd.cfg_gen;
        pthread_mutex_unlock(&g_fwd.lock);
        if (g != gen) return;
        struct timespec sl = {0, 100000000L};
        nanosleep(&sl, NULL);
    }
}

static void* fwd_thread_fn(void* arg) {
    (void)arg;
    static uint8_t null_pkt[188];
    memset(null_pkt, 0xFF, sizeof(null_pkt));
    null_pkt[0] = 0x47; null_pkt[1] = 0x1F; null_pkt[2] = 0xFF; null_pkt[3] = 0x10;
    uint8_t* buf = (uint8_t*)malloc(64 * 188);
    int backoff_ms = 5000;
    while (!g_stop && buf) {
        char host[64], key[FEED_KEY_HEX + 1], err[96] = "";
        pthread_mutex_lock(&g_fwd.lock);
        int en = g_fwd.enabled, port = g_fwd.port, slot = g_fwd.slot;
        unsigned gen = g_fwd.cfg_gen;
        snprintf(host, sizeof(host), "%s", g_fwd.host);
        snprintf(key, sizeof(key), "%s", g_fwd.key);
        pthread_mutex_unlock(&g_fwd.lock);
        if (!en) { memset(key, 0, sizeof(key)); fwd_wait(500, gen); continue; }

        int fd = fwd_connect(host, port, err, sizeof(err));
        if (fd >= 0 && feed_client_handshake(fd, host, slot, key, err, sizeof(err)) != 0) { close(fd); fd = -1; }
        memset(key, 0, sizeof(key));
        if (fd < 0) {
            pthread_mutex_lock(&g_fwd.lock);
            if (g_fwd.cfg_gen == gen) snprintf(g_fwd.err, sizeof(g_fwd.err), "%s", err);
            pthread_mutex_unlock(&g_fwd.lock);
            fwd_wait(backoff_ms, gen);                       // 5, 10, 20, 40, 60 s: stays under the repeater's limiter
            backoff_ms = backoff_ms >= 30000 ? 60000 : backoff_ms * 2;
            continue;
        }
        backoff_ms = 5000;
        pthread_mutex_lock(&g_fwd.lock);
        g_fwd.connected = 1; g_fwd.t_conn = now_sec(); g_fwd.connects++; g_fwd.err[0] = '\0';
        pthread_mutex_unlock(&g_fwd.lock);
        fprintf(stderr, "[fwd] feeding %s:%d slot %d\n", host, port, slot);
        __atomic_store_n(&g_fwd.rd, __atomic_load_n(&g_fwd.wr, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
        __atomic_store_n(&g_fwd.active, 1, __ATOMIC_RELEASE);
        double t_sent = now_sec(), t_chk = t_sent;
        const char* why = "stopped";
        while (!g_stop) {
            uint64_t r = __atomic_load_n(&g_fwd.rd, __ATOMIC_RELAXED);
            uint64_t w = __atomic_load_n(&g_fwd.wr, __ATOMIC_ACQUIRE);
            double t = now_sec();
            if (w != r) {
                int n = (w - r > 64) ? 64 : (int)(w - r);
                for (int k = 0; k < n; ++k)
                    memcpy(buf + (size_t)k * 188, g_fwd.ring + (size_t)((r + (uint64_t)k) % FWD_RING_PKTS) * 188, 188);
                if (feed_send_all(fd, buf, (size_t)n * 188) != 0) { why = "connection lost"; break; }
                __atomic_store_n(&g_fwd.rd, r + (uint64_t)n, __ATOMIC_RELEASE);
                __atomic_fetch_add(&g_fwd.sent_pkts, (uint64_t)n, __ATOMIC_RELAXED);
                t_sent = t;
            } else {
                if (t - t_sent > FEED_KEEPALIVE_MS / 1000.0) {      // nothing to send (no lock): keep the link up
                    if (feed_send_all(fd, null_pkt, 188) != 0) { why = "connection lost"; break; }
                    t_sent = t;
                }
                struct timespec sl = {0, 5000000L};
                nanosleep(&sl, NULL);
            }
            if (t - t_chk > 0.25) {                                 // configuration changed, or the repeater closed
                t_chk = t;
                char c;
                ssize_t rr = recv(fd, &c, 1, MSG_DONTWAIT);
                if (rr == 0 || (rr < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    why = "closed by the repeater"; break;
                }
                pthread_mutex_lock(&g_fwd.lock);
                unsigned g = g_fwd.cfg_gen;
                pthread_mutex_unlock(&g_fwd.lock);
                if (g != gen) { why = ""; break; }
            }
        }
        __atomic_store_n(&g_fwd.active, 0, __ATOMIC_RELEASE);
        close(fd);
        pthread_mutex_lock(&g_fwd.lock);
        g_fwd.connected = 0;
        if (g_fwd.cfg_gen == gen) snprintf(g_fwd.err, sizeof(g_fwd.err), "%s", why);
        pthread_mutex_unlock(&g_fwd.lock);
        fprintf(stderr, "[fwd] link to %s:%d ended%s%s\n", host, port, why[0] ? ": " : "", why);
        fwd_wait(2000, gen);
    }
    free(buf);
    return NULL;
}

static int send_json_resp(int fd, int code, const char* status, const char* body,
                          int keep_alive, int no_store) {
    char out[2560];
    size_t blen = strlen(body);
    int hlen = snprintf(out, sizeof(out),
                        "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n"
                        "X-Content-Type-Options: nosniff\r\nX-Frame-Options: SAMEORIGIN\r\nReferrer-Policy: no-referrer\r\n"
                        "Access-Control-Allow-Origin: *\r\n"
                        "Content-Length: %zu\r\nCache-Control: %s\r\n"
                        "Connection: %s\r\n%s\r\n",
                        code, status, blen,
                        no_store ? "no-store, no-cache, must-revalidate, private" : "no-cache",
                        keep_alive ? "keep-alive" : "close",
                        keep_alive ? "Keep-Alive: timeout=15, max=200\r\n" : "");
    if (hlen < 0) return -1;
    // Coalesce header + JSON body into a single send() to avoid TCP Delayed-ACK stalls!
    if ((size_t)hlen + blen <= sizeof(out)) {
        memcpy(out + hlen, body, blen);
        return send_all_blocking(fd, out, (size_t)hlen + blen);
    }
    if (send_all_blocking(fd, out, (size_t)hlen) != 0) return -1;
    return send_all_blocking(fd, body, blen);
}

static int req_wants_keepalive(const char* req, const char* hdr_end, const char* http_ver) {
    int ka = (strcmp(http_ver, "HTTP/1.1") == 0) ? 1 : 0;
    const char* p = req;
    while (p && p < hdr_end) {
        const char* nl = strstr(p, "\r\n");
        if (!nl || nl > hdr_end) break;
        if (strncasecmp(p, "Connection:", 11) == 0) {
            size_t vlen = (size_t)(nl - (p + 11));
            char val[128];
            if (vlen >= sizeof(val)) vlen = sizeof(val) - 1;
            memcpy(val, p + 11, vlen);
            val[vlen] = '\0';
            if (strcasestr(val, "close")) ka = 0;
            else if (strcasestr(val, "keep-alive")) ka = 1;
        }
        p = nl + 2;
    }
    return ka;
}

typedef struct {
    WebServer* w;
    int        cfd;
} HttpWorkerArg;

static void* http_worker_fn(void* arg) {
    HttpWorkerArg* wa = (HttpWorkerArg*)arg;
    WebServer* w = wa->w;
    int cfd = wa->cfd;
    free(wa);

    int one = 1;
    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    const size_t req_cap = 16384;
    char* req = (char*)malloc(req_cap);
    if (!req) {
        close(cfd);
        __atomic_fetch_sub(&w->active_workers, 1, __ATOMIC_RELAXED);
        return NULL;
    }

    char peer_ip[48] = "local";
    {
        struct sockaddr_in psa;
        socklen_t psl = sizeof(psa);
        if (getpeername(cfd, (struct sockaddr*)&psa, &psl) == 0) {
            inet_ntop(AF_INET, &psa.sin_addr, peer_ip, sizeof(peer_ip));
        }
    }

    size_t buf_len = 0;
    int handed_to_stream = 0;

    for (int req_idx = 0; req_idx < 200 && !g_stop; ++req_idx) {
        struct timeval tv = {req_idx == 0 ? 5 : 15, 0};
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        struct timeval stv = {5, 0};
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

        const char* hdr_end = NULL;
        size_t content_len = 0;
        size_t req_total = 0;

        for (;;) {
            req[buf_len] = '\0';
            if (!hdr_end) {
                hdr_end = strstr(req, "\r\n\r\n");
                if (hdr_end) {
                    const char* cl = strcasestr(req, "Content-Length:");
                    if (cl && cl < hdr_end) content_len = (size_t)strtoul(cl + 15, NULL, 10);
                    req_total = (size_t)((hdr_end + 4) - req) + content_len;
                    if (req_total >= req_cap) { buf_len = 0; hdr_end = NULL; break; }
                }
            }
            if (hdr_end && buf_len >= req_total) break;
            if (buf_len >= req_cap - 1) { hdr_end = NULL; break; }
            ssize_t n = recv(cfd, req + buf_len, req_cap - 1 - buf_len, 0);
            if (n <= 0) { hdr_end = NULL; break; }
            buf_len += (size_t)n;
        }
        if (!hdr_end || buf_len < req_total) break;

        char saved_ch = req[req_total];
        req[req_total] = '\0';

        __atomic_fetch_add(&w->http_reqs_total, 1, __ATOMIC_RELAXED);
        if (req_idx > 0) {
            __atomic_fetch_add(&w->http_keepalive_reuses, 1, __ATOMIC_RELAXED);
        }

        char method[16] = {0}, raw_path[256] = {0}, http_ver[16] = "HTTP/1.1", path[256] = {0};
        if (sscanf(req, "%15s %255s %15s", method, raw_path, http_ver) < 2) break;
        snprintf(path, sizeof(path), "%s", raw_path);
        char* qm = strchr(path, '?');
        if (qm) *qm = '\0';
        // Accept optional "/rx" prefix seamlessly so single-port :8089/:8489 Keep-Alive tunnels
        // can reuse one persistent TCP/TLS connection across multiple /rx/api/status polls!
        if (strcmp(path, "/rx") == 0) {
            strcpy(path, "/");
        } else if (strncmp(path, "/rx/", 4) == 0) {
            memmove(path, path + 3, strlen(path + 3) + 1);
        }

        int keep_alive = req_wants_keepalive(req, hdr_end, http_ver);
        int send_rc = 0;

        if (strcmp(method, "GET") == 0 && (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)) {
            char fpath[512];
            snprintf(fpath, sizeof(fpath), "%s/index.html", w->web_dir);
            send_rc = serve_file(cfd, fpath, "text/html; charset=utf-8", keep_alive, "no-cache");
        } else if (strcmp(method, "GET") == 0 && strcmp(path, "/mpegts.js") == 0) {
            char fpath[512];
            snprintf(fpath, sizeof(fpath), "%s/mpegts.js", w->web_dir);
            struct stat st;
            if (stat(fpath, &st) == 0) {
                send_rc = serve_file(cfd, fpath, "application/javascript", keep_alive, "public, max-age=300");
            } else {
                send_rc = serve_file(cfd, "/root/vendor/mpegts/mpegts.js", "application/javascript", keep_alive, "public, max-age=300");
            }
        } else if (strcmp(method, "GET") == 0 && (strcmp(path, "/h264_1slice_worker.js") == 0 || strcmp(path, "/h264_1slice.js") == 0 || strcmp(path, "/h264_1slice.wasm") == 0)) {
            char fpath[512];
            snprintf(fpath, sizeof(fpath), "%s%s", w->web_dir, path);
            const char* ctype = strstr(path, ".wasm") ? "application/wasm" : "application/javascript";
            send_rc = serve_file(cfd, fpath, ctype, keep_alive, "public, max-age=300");
        } else if (strcmp(method, "OPTIONS") == 0) {
            char r204[384];
            int hl = snprintf(r204, sizeof(r204),
                              "HTTP/1.1 204 No Content\r\n"
                              "Access-Control-Allow-Origin: *\r\n"
                              "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                              "Access-Control-Allow-Headers: Content-Type, Authorization\r\n"
                              "Content-Length: 0\r\nConnection: %s\r\n%s\r\n",
                              keep_alive ? "keep-alive" : "close",
                              keep_alive ? "Keep-Alive: timeout=15, max=200\r\n" : "");
            send_rc = send_all_blocking(cfd, r204, (size_t)hl);
        } else {
            // Paired devices only (dvbt_auth.h); a paired device holds the admin role
            int req_role = DVBT_ROLE_NONE;
            char req_user[32] = {0};
            char client_ip[48] = "local";
            dvbt_auth_client_ip(req, peer_ip, client_ip);
            char req_key[64], ctl_j[960], ctl_what[64];
            int ctl_code = 0;
            dvbt_claim_request_key(req, raw_path, client_ip, req_key, sizeof(req_key));
            snprintf(ctl_what, sizeof(ctl_what), "%.8s %.50s", method, path);

            if (!dvbt_auth_check_request_role(req, raw_path, req_user, sizeof(req_user), &req_role)) {
                send_rc = send_json_resp(cfd, 401, "Unauthorized",
                                         "{\"ok\":false,\"auth_required\":true,\"error\":\"Authentication required\"}",
                                         keep_alive, 1);
            } else if ((ctl_code = dvbt_claim_http(method, path, hdr_end ? hdr_end + 4 : "", req_key, req_user, client_ip,
                                                   dvbt_role_to_str(req_role), ctl_j, sizeof(ctl_j))) != 0) {
                // control claim: /api/control/status, /claim, /release (dvbt_auth.h; shared with the TX daemon)
                send_rc = send_json_resp(cfd, ctl_code, ctl_code == 200 ? "OK" : ctl_code == 423 ? "Locked" : ctl_code == 403 ? "Forbidden" : "Internal Server Error",
                                         ctl_j, keep_alive, 1);
            } else if (strcmp(method, "POST") == 0 && (strcmp(path, "/api/config") == 0 || strcmp(path, "/api/standard") == 0 || strcmp(path, "/api/repeat") == 0) &&
                       dvbt_claim_check(req_key, client_ip, req_user, dvbt_role_to_str(req_role), ctl_what, ctl_j, sizeof(ctl_j))) {
                // another controller holds the board: no retune, no repeater feed change
                send_rc = send_json_resp(cfd, 423, "Locked", ctl_j, keep_alive, 1);
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/status") == 0) {
                char jbuf[9216];
                build_status_json(w, jbuf, sizeof(jbuf), 1, "");
                send_rc = send_json_resp(cfd, 200, "OK", jbuf, keep_alive, 0);
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/metrics") == 0) {
                if (!dvbt_role_is_admin(req_role)) {
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "METRICS_BLOCKED", "Admin role required for /api/metrics");
                    send_rc = send_json_resp(cfd, 403, "Forbidden",
                                             "{\"ok\":false,\"error\":\"Admin role required for metrics\"}",
                                             keep_alive, 1);
                } else {
                    char jbuf[1536];
                    build_metrics_json(w, jbuf, sizeof(jbuf));
                    send_rc = send_json_resp(cfd, 200, "OK", jbuf, keep_alive, 0);
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/config") == 0) {
                DvbtNetLock nl;
                dvbt_net_lock_load(&nl);
                int net_locked = dvbt_net_lock_is_active(&nl);
                if (!dvbt_role_can_tx(req_role)) {
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "RX_TUNE_BLOCKED", "Insufficient role for RX tune");
                    send_rc = send_json_resp(cfd, 403, "Forbidden",
                                             "{\"ok\":false,\"error\":\"Operator or Admin role required to tune RX\"}",
                                             keep_alive, 1);
                } else if (net_locked && !dvbt_role_is_admin(req_role)) {
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "RX_TUNE_BLOCKED", "Net-time RX frequency lock active");
                    send_rc = send_json_resp(cfd, 403, "Forbidden",
                                             "{\"ok\":false,\"net_lock\":true,\"error\":\"RX frequency changes are restricted to admins during net times.\"}",
                                             keep_alive, 1);
                } else {
                    const char* body = hdr_end + 4;
                    // gi_sel and fec_rate are optional: the receiver finds both itself (GI search, code-rate
                    // search, TPS). Without gi_sel it starts from the guard interval it has now.
                    double freq_mhz = 0.0, bw_d = 0.0, gi_d = -1.0, gain_d = 50.0;
                    char gmode[32] = "slow_attack";
                    char fec_str[16] = "";
                    int has_freq = (parse_json_double(body, "freq_mhz", &freq_mhz) == 0);
                    (void)parse_json_double(body, "bw_mhz", &bw_d);
                    (void)parse_json_double(body, "gi_sel", &gi_d);
                    (void)parse_json_double(body, "gain_db", &gain_d);
                    (void)parse_json_str(body, "gain_mode", gmode, sizeof(gmode));
                    char std_str[16] = "";
                    int want = g_rx_standard;
                    if (parse_json_str(body, "standard", std_str, sizeof(std_str)) == 0) want = rx_standard_parse(std_str);
                    // DVB-T2: without bw_mhz the bandwidth stays (DVB-T keeps its default of 6 MHz)
                    // A value that is no channel width (0, null, text) counts as absent
                    const double bw_raw = bw_d;
                    RxFmSet* const set = want == 3 ? &g_rxam_set : &g_rxfm_set;
                    RxFmSet fmset = *set;
                    const char* fm_err = want == 3 ? rxam_parse(body, &fmset) : rxfm_parse(body, &fmset);
                    if (!((bw_d >= 0.95 || rx_bw_narrow_ok(bw_d)) && bw_d <= 8.05)) bw_d = 0.0;
                    // "auto": only the frequency, the input and the gain are taken. A request that names a width or a
                    // standard ends it; one with only a frequency leaves it on.
                    int want_auto = -1;
                    if (fwd_json_bool(body, "auto", &want_auto) != 0) want_auto = -1;
                    if (want_auto < 0) want_auto = (rx_auto_on() && bw_d == 0.0 && !std_str[0]) ? 1 : 0;
                    const double bw_was = g_rx_standard >= 2 ? g_rx_dvb_bw : rx_bw_from_filter(g_cached_bw_hz);
                    if (want_auto) { want = g_rx_standard >= 2 ? 0 : g_rx_standard; bw_d = bw_was; }
                    if (bw_d == 0.0) bw_d = (want == 1) ? bw_was : 6.0;
                    double bw_i = rx_bw_nearest(bw_d);
                    if (want == 2) bw_i = rx_bw_is_fm(bw_raw) ? bw_raw : g_rx_standard == 2 ? rx_bw_from_filter(g_cached_bw_hz) : 17.0;
                    if (want == 3) bw_i = RXAM_BW;
                    if (has_freq && (freq_mhz < 70.0 || freq_mhz > 6000.0)) {
                        send_rc = send_json_resp(cfd, 400, "Bad Request",
                                                 "{\"ok\":false,\"error\":\"Enter a valid RX frequency (70–6000 MHz).\"}",
                                                 keep_alive, 1);
                    } else if (want_auto && !g_auto_ok) {
                        send_rc = send_json_resp(cfd, 409, "Conflict", RX_ERR_NO_AUTO, keep_alive, 1);
                    } else if (want < 0) {
                        send_rc = send_json_resp(cfd, 400, "Bad Request", RX_ERR_BAD_STD, keep_alive, 1);
                    } else if (want == 2 && !g_rxfm_regs) {
                        send_rc = send_json_resp(cfd, 409, "Conflict", RX_ERR_NO_FM, keep_alive, 1);
                    } else if (want == 3 && !g_rxfm_am) {
                        send_rc = send_json_resp(cfd, 409, "Conflict", RX_ERR_NO_AM, keep_alive, 1);
                    } else if (want >= 2 && fm_err) {
                        char ef[200];
                        snprintf(ef, sizeof(ef), "{\"ok\":false,\"code\":\"bad_%s_setting\",\"error\":\"%s\"}", want == 3 ? "am" : "fm", fm_err);
                        send_rc = send_json_resp(cfd, 400, "Bad Request", ef, keep_alive, 1);
                    } else if (want == 1 && !(w->fpga && w->fpga->t2_ok)) {
                        send_rc = send_json_resp(cfd, 409, "Conflict", RX_ERR_NO_T2, keep_alive, 1);
                    } else if (want == 1 && !t2_bw_live(bw_i)) {
                        char ebw[384];
                        send_rc = send_json_resp(cfd, 409, "Conflict", rx_err_t2_bw(ebw, sizeof(ebw)), keep_alive, 1);
                    } else if (rx_clock_blocked(rx_bw_clock_hz(bw_i, want))) {
                        send_rc = send_json_resp(cfd, 409, "Conflict", RX_ERR_CLOCK,
                                                 keep_alive, 1);
                    } else {
                        pthread_mutex_lock(&g_auto_mtx);
                        if (parse_json_str(body, "fec_rate", fec_str, sizeof(fec_str)) == 0) {
                            g_fec_rate_23 = (strcmp(fec_str, "2/3") == 0) ? 1 : 0;
                        }
                        const int was_port = g_rf_port;
                        double port_d = 0.0;
                        if (parse_json_double(body, "rf_port", &port_d) == 0 && (port_d == 1.0 || port_d == 2.0)) {
                            int want2 = (port_d == 2.0) ? 1 : 0;
                            if (want2 && !(w->fpga && w->fpga->chan_sel_ok)) want2 = 0; // old bitstream: stay on RX1
                            g_rf_port = want2 ? 2 : 1;
                            if (w->fpga) w->fpga->chan2 = want2;
                        }
                        double icfo_d = 0.0;
                        if (parse_json_double(body, "t2_icfo_max", &icfo_d) == 0 && icfo_d >= 0.0 && icfo_d <= 40.0)
                            g_t2_icfo_max = (int)icfo_d;
                        double taps_d = 0.0;
                        if (parse_json_double(body, "pilot_smooth", &taps_d) == 0) {
                            int taps = (int)taps_d;
                            if (taps == 1 || taps == 3 || taps == 5 || taps == 7) {
                                g_pilot_taps = taps;
                                if (w->fpga && w->fpga->smooth_ok) w->fpga->sp_smooth = pilot_taps_to_sel(taps);
                            }
                        }
                        double vb_d = 0.0;
                        if (parse_json_double(body, "vit_bits", &vb_d) == 0 && (vb_d == 3.0 || vb_d == 4.0)) {
                            g_vit_bits = (int)vb_d;
                        }
                        double soft_d = 0.0;
                        if (parse_json_double(body, "soft_target", &soft_d) == 0 && soft_d >= 0.0 && soft_d <= 255.0) {
                            g_soft_target = (int)soft_d;
                            pthread_mutex_lock(&g_soft_mtx);
                            g_soft_mean_ema = 0.0;   // re-measure from the next chunk
                            pthread_mutex_unlock(&g_soft_mtx);
                        }
                        int gi_sel = (gi_d < 0.0) ? (w->gi_sel & 3) : (((int)gi_d) & 3);
                        int decim3 = rx_bw_decim3(bw_i);
                        // Same channel as the last good lock: start from its GI and code rate
                        RxLastLock last = {0};
                        long long tune_hz = has_freq ? llround(freq_mhz * 1e6) : g_cached_freq_hz;
                        int use_last = rx_last_for(tune_hz, bw_i, &last);
                        if (use_last) gi_sel = last.gi;
                        if (want == 1) {    // DVB-T2 has its own, the lock above is one of DVB-T
                            pthread_mutex_lock(&g_rx_last_mtx);
                            const int gi_t2 = t2_gi_mem_get(&g_t2_gi_mem, tune_hz, bw_i);
                            pthread_mutex_unlock(&g_rx_last_mtx);
                            if (gi_t2 >= 0) gi_sel = gi_t2;
                        }
                        pthread_mutex_lock(&w->stats_lock);
                        w->gi_sel = gi_sel;
                        pthread_mutex_unlock(&w->stats_lock);

                        const double was_bw = rx_bw_from_filter(g_cached_bw_hz);
                        pthread_mutex_lock(&g_rx_lo_mtx);   // the offset search keeps off the LO meanwhile
                        rx_park_for_reacquire(w->fpga, !has_freq);
                        int rc = ad9361_configure(freq_mhz, bw_i, want, gmode, (int)gain_d);
                        if (rc > -2) g_gi_search_restart = 1;
                        if (rc <= -2) {
                            // not done: back to the channel the receiver was on
                            if (g_rf_port != was_port) {
                                g_rf_port = was_port;
                                if (w->fpga) w->fpga->chan2 = (was_port == 2);
                            }
                            if (g_cached_freq_hz > 0) {
                                char lo[32];
                                snprintf(lo, sizeof(lo), "%lld", rx_lo_for(g_cached_freq_hz));
                                (void)sysfs_write_str("out_altvoltage0_RX_LO_frequency", lo);
                            }
                            pthread_mutex_unlock(&g_rx_lo_mtx);
                            pthread_mutex_unlock(&g_auto_mtx);
                            sysfs_cache_invalidate(w);
                            send_rc = (rc == -2) ? send_json_resp(cfd, 409, "Conflict", RX_ERR_CLOCK, keep_alive, 1)
                                                 : send_json_resp(cfd, 500, "Internal Server Error", RX_ERR_RADIO, keep_alive, 1);
                        } else {
                        pthread_mutex_unlock(&g_rx_lo_mtx);
                        if (g_rx_standard < 2) g_rx_dvb_bw = was_bw;
                        const int fm_new = want >= 2 && !rxfm_same(&fmset, set);
                        if (fm_new) { *set = fmset; g_rxfm_seq++; }
                        if (want != g_rx_standard || fm_new || (want >= 1 && !dvbt_bw_same(bw_i, was_bw))) rx_std_save(want, bw_i);
                        if (want != g_rx_standard) {
                            g_rx_standard = want;
                            dvbt_access_log_ctl(client_ip, req_user, dvbt_role_to_str(req_role), "RX_STANDARD",
                                            rx_std_text(want));
                        }
                        tps_reset();
                        if (use_last) {
                            rx_last_rate_hint(&last);
                            fprintf(stderr, "[last] tuned to the saved channel: starting with GI %d, code %d, %s\n",
                                    last.gi, last.code, dvbt_tps_const_str(g_constel));
                        }
                        if (w->fpga && w->fpga->regs) {
                            w->fpga->fec_auto = w->fpga->fec_auto_default;   // new channel: TPS starts over
                            fpga_apply_ctrl(w->fpga, gi_sel, decim3);
                        }
                        g_gi_search_restart = 1;
                        sysfs_cache_invalidate(w);
                        pthread_mutex_lock(&g_pv_mtx);
                        g_pv_gen++;
                        pthread_mutex_unlock(&g_pv_mtx);
                        g_cfg_seq++;
                        if (rc == 0) rx_tune_note(g_cached_freq_hz, want >= 2 ? g_rx_dvb_bw : bw_i, g_rf_port, gmode, (int)gain_d);
                        rx_auto_set(want_auto);
                        pthread_mutex_unlock(&g_auto_mtx);
                        {
                            char dt[96];
                            if (want_auto) snprintf(dt, sizeof(dt), "Tuned %.3f MHz (automatic)", freq_mhz);
                            else snprintf(dt, sizeof(dt), "Tuned %.3f MHz (BW %.3g MHz, %s%s)", freq_mhz, bw_i, want >= 2 ? rx_std_text(want) : "FEC ", want >= 2 ? "" : fec_rate_text());
                            dvbt_access_log_ctl(client_ip, req_user, dvbt_role_to_str(req_role), "RX_TUNE", dt);
                        }
                        char jbuf[9216];
                        build_status_json(w, jbuf, sizeof(jbuf), rc == 0, rc == 0 ? "" : "AD9361 sysfs unavailable (offline host?)");
                        send_rc = send_json_resp(cfd, 200, "OK", jbuf, keep_alive, 0);
                        }
                    }
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/standard") == 0) {
                char jbuf[2400];
                rx_standard_json(w, jbuf, sizeof(jbuf));
                send_rc = send_json_resp(cfd, 200, "OK", jbuf, keep_alive, 0);
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/capabilities") == 0) {
                char jbuf[2048];
                rx_caps_json(w, jbuf, sizeof(jbuf));
                send_rc = send_json_resp(cfd, 200, "OK", jbuf, keep_alive, 0);
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/standard") == 0) {
                // The input standard, and the bandwidth when given; frequency, gain and RF port stay (doc/dvbt_api_standard.md)
                DvbtNetLock nl;
                dvbt_net_lock_load(&nl);
                const char* body = hdr_end + 4;
                char v[16] = "";
                int want = (parse_json_str(body, "standard", v, sizeof(v)) == 0) ? rx_standard_parse(v) : -1;
                double cur_bw = rx_bw_from_filter(g_cached_bw_hz), bw = cur_bw;
                RxFmSet* const set = want == 3 ? &g_rxam_set : &g_rxfm_set;
                RxFmSet fmset = *set;
                const char* fm_err = want == 3 ? rxam_parse(body, &fmset) : want == 2 ? rxfm_parse(body, &fmset) : NULL;
                if (want == 2 && g_rx_standard != 2) bw = 17.0;
                if (want < 2 && g_rx_standard >= 2) bw = want == 1 && !t2_bw_live(g_rx_dvb_bw) ? 6.0 : g_rx_dvb_bw;
                int bad_bw = (parse_json_double(body, "bw_mhz", &bw) == 0) && !((bw >= 0.95 || rx_bw_narrow_ok(bw)) && bw <= 8.05);
                if (want == 2) bad_bw = !rx_bw_is_fm(bw);
                else if (want == 3) { bad_bw = 0; bw = RXAM_BW; }          // there is no choice, so bw_mhz does not matter
                else bw = rx_bw_nearest(bw);
                // another bandwidth, or 1.7 MHz, whose sample rate depends on the standard
                int reclock = !dvbt_bw_same(bw, cur_bw) || rx_bw_clock_hz(bw, want) != rx_bw_clock_hz(cur_bw, g_rx_standard);
                if (!dvbt_role_can_tx(req_role)) {
                    send_rc = send_json_resp(cfd, 403, "Forbidden",
                                             "{\"ok\":false,\"error\":\"Operator or Admin role required to tune RX\"}",
                                             keep_alive, 1);
                } else if (dvbt_net_lock_is_active(&nl) && !dvbt_role_is_admin(req_role)) {
                    send_rc = send_json_resp(cfd, 403, "Forbidden",
                                             "{\"ok\":false,\"net_lock\":true,\"error\":\"Receiver changes are restricted to admins during net times.\"}",
                                             keep_alive, 1);
                } else if (want < 0) {
                    send_rc = send_json_resp(cfd, 400, "Bad Request", RX_ERR_BAD_STD, keep_alive, 1);
                } else if (bad_bw) {
                    send_rc = send_json_resp(cfd, 400, "Bad Request",
                                             want == 2 ? "{\"ok\":false,\"code\":\"bad_bandwidth\",\"error\":\"bw_mhz must be 17 or 10 for FM ATV.\"}" :
                                             "{\"ok\":false,\"code\":\"bad_bandwidth\",\"error\":\"bw_mhz must be 1 to 8.\"}", keep_alive, 1);
                } else if (want == 2 && !g_rxfm_regs) {
                    send_rc = send_json_resp(cfd, 409, "Conflict", RX_ERR_NO_FM, keep_alive, 1);
                } else if (want == 3 && !g_rxfm_am) {
                    send_rc = send_json_resp(cfd, 409, "Conflict", RX_ERR_NO_AM, keep_alive, 1);
                } else if (fm_err) {
                    char ef[200];
                    snprintf(ef, sizeof(ef), "{\"ok\":false,\"code\":\"bad_%s_setting\",\"error\":\"%s\"}", want == 3 ? "am" : "fm", fm_err);
                    send_rc = send_json_resp(cfd, 400, "Bad Request", ef, keep_alive, 1);
                } else if (want == 1 && !(w->fpga && w->fpga->t2_ok)) {
                    send_rc = send_json_resp(cfd, 409, "Conflict", RX_ERR_NO_T2, keep_alive, 1);
                } else if (want == 1 && !t2_bw_live(bw)) {
                    char ebw[384];
                    send_rc = send_json_resp(cfd, 409, "Conflict", rx_err_t2_bw(ebw, sizeof(ebw)), keep_alive, 1);
                } else if (reclock && rx_clock_blocked(rx_bw_clock_hz(bw, want))) {
                    send_rc = send_json_resp(cfd, 409, "Conflict", RX_ERR_CLOCK, keep_alive, 1);
                } else {
                    pthread_mutex_lock(&g_auto_mtx);
                    rx_auto_set(0);
                    const int fm_new = want >= 2 && !rxfm_same(&fmset, set);
                    const int changes = want != g_rx_standard || reclock || fm_new;
                    const RxFmSet fm_was = *set;
                    if (fm_new) *set = fmset;     // rx_channel_set saves it
                    const int same = want == g_rx_standard && !reclock;
                    const int rc = rx_channel_set(w, want, bw, 1);
                    if (fm_new && rc != 0) *set = fm_was;
                    else if (fm_new) { g_rxfm_seq++; if (same) rx_std_save(want, bw); }
                    pthread_mutex_unlock(&g_auto_mtx);
                    if (rc == 0 && changes) {
                        char dt[48];
                        snprintf(dt, sizeof(dt), "%s, %.3g MHz", rx_std_text(want), bw);
                        dvbt_access_log_ctl(client_ip, req_user, dvbt_role_to_str(req_role), "RX_STANDARD", dt);
                    }
                    char jbuf[2400];
                    rx_standard_json(w, jbuf, sizeof(jbuf));
                    if (rc == 0) send_rc = send_json_resp(cfd, 200, "OK", jbuf, keep_alive, 0);
                    else if (rc == -2) send_rc = send_json_resp(cfd, 409, "Conflict", RX_ERR_CLOCK, keep_alive, 1);
                    else send_rc = send_json_resp(cfd, 500, "Internal Server Error", RX_ERR_RADIO, keep_alive, 1);
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/forward") == 0) {
                char fj[640];
                fwd_status_json(fj, sizeof(fj), w->ts_locked);
                send_rc = send_json_resp(cfd, 200, "OK", fj, keep_alive, 1);
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/forward") == 0) {
                // TS forward to a repeater on another board: {"enabled","host","port","slot","key"}. Same role as /api/repeat.
                if (!dvbt_role_can_tx(req_role)) {
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "RX_FORWARD_BLOCKED", "Insufficient role for the TS forward");
                    send_rc = send_json_resp(cfd, 403, "Forbidden",
                                             "{\"ok\":false,\"error\":\"Operator or Admin role required\"}",
                                             keep_alive, 1);
                } else {
                    char ferr[96] = "", fj[640];
                    if (fwd_config_apply(hdr_end + 4, 0, ferr, sizeof(ferr)) != 0) {
                        snprintf(fj, sizeof(fj), "{\"ok\":false,\"error\":\"%s\"}", ferr);
                        send_rc = send_json_resp(cfd, 400, "Bad Request", fj, keep_alive, 1);
                    } else {
                        char dt[160];
                        pthread_mutex_lock(&g_fwd.lock);
                        snprintf(dt, sizeof(dt), "TS forward %s -> %.63s:%d slot %d", g_fwd.enabled ? "on" : "off",
                                 g_fwd.host, g_fwd.port, g_fwd.slot);
                        pthread_mutex_unlock(&g_fwd.lock);
                        dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "RX_FORWARD_CONFIG", dt);
                        fwd_status_json(fj, sizeof(fj), w->ts_locked);
                        send_rc = send_json_resp(cfd, 200, "OK", fj, keep_alive, 1);
                    }
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/spectrum_service") == 0) {
                char sj[3600];
                spec_json(sj, sizeof(sj));
                send_rc = send_json_resp(cfd, 200, "OK", sj, keep_alive, 1);
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/spectrum_service") == 0) {
                // The spectrum picture as a transport stream for the repeater. Same role as /api/forward.
                if (!dvbt_role_can_tx(req_role)) {
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "RX_SPECTRUM_BLOCKED", "Insufficient role for the spectrum service");
                    send_rc = send_json_resp(cfd, 403, "Forbidden",
                                             "{\"ok\":false,\"error\":\"Operator or Admin role required\"}",
                                             keep_alive, 1);
                } else {
                    char serr[160] = "", sj[3600];
                    int rc = spec_config_apply(hdr_end + 4, serr, sizeof(serr));
                    if (rc != 0) {
                        snprintf(sj, sizeof(sj), "{\"ok\":false,\"error\":\"%s\"}", serr);
                        send_rc = rc == -1 ? send_json_resp(cfd, 400, "Bad Request", sj, keep_alive, 1)
                                           : send_json_resp(cfd, 500, "Internal Server Error", sj, keep_alive, 1);
                    } else {
                        dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "RX_SPECTRUM_CONFIG", "Spectrum service settings");
                        spec_json(sj, sizeof(sj));
                        send_rc = send_json_resp(cfd, 200, "OK", sj, keep_alive, 1);
                    }
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/repeat") == 0) {
                // Repeater feed on/off: {"enabled":true|false}. Same role as transmitting.
                if (!dvbt_role_can_tx(req_role)) {
                    dvbt_access_log(client_ip, req_user, dvbt_role_to_str(req_role), "RX_REPEAT_BLOCKED", "Insufficient role for the repeater feed");
                    send_rc = send_json_resp(cfd, 403, "Forbidden",
                                             "{\"ok\":false,\"error\":\"Operator or Admin role required to repeat\"}",
                                             keep_alive, 1);
                } else {
                    const char* body = hdr_end + 4;
                    double en_d = -1.0;
                    int want = -1;
                    if (strstr(body, "\"enabled\":true") || strstr(body, "\"enabled\": true")) want = 1;
                    else if (strstr(body, "\"enabled\":false") || strstr(body, "\"enabled\": false")) want = 0;
                    else if (parse_json_double(body, "enabled", &en_d) == 0) want = (en_d != 0.0);
                    if (want < 0) {
                        send_rc = send_json_resp(cfd, 400, "Bad Request",
                                                 "{\"ok\":false,\"error\":\"Send {\\\"enabled\\\":true} or {\\\"enabled\\\":false}.\"}",
                                                 keep_alive, 1);
                    } else if (want && repeat_open() != 0) {
                        send_rc = send_json_resp(cfd, 500, "Internal Server Error",
                                                 "{\"ok\":false,\"error\":\"Cannot open the repeater UDP socket\"}",
                                                 keep_alive, 1);
                    } else {
                        if (want != g_repeat_out) {
                            g_repeat_out = want;
                            dvbt_access_log_ctl(client_ip, req_user, dvbt_role_to_str(req_role), want ? "RX_REPEAT_ON" : "RX_REPEAT_OFF",
                                            want ? "Repeater feed to TX udp :5000 on" : "Repeater feed off");
                            fprintf(stderr, "[repeat] feed to 127.0.0.1:%d %s\n", REPEAT_UDP_PORT, want ? "on" : "off");
                        }
                        char jbuf[128];
                        snprintf(jbuf, sizeof(jbuf), "{\"ok\":true,\"repeat_out\":%s,\"repeat_pkts\":%llu}",
                                 g_repeat_out ? "true" : "false", (unsigned long long)g_repeat_pkts);
                        send_rc = send_json_resp(cfd, 200, "OK", jbuf, keep_alive, 0);
                    }
                }
            } else if (strcmp(method, "GET") == 0 && strcmp(path, "/stream.ts") == 0) {
                int have_room = (__atomic_load_n(&w->active_stream_clients, __ATOMIC_RELAXED) < MAX_HTTP_CLIENTS);
                if (!have_room) {
                    __atomic_fetch_add(&w->http_503_total, 1, __ATOMIC_RELAXED);
                    const char* r503 = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 17\r\nConnection: close\r\n\r\nToo many viewers\n";
                    send_all_blocking(cfd, r503, strlen(r503));
                    break;
                }
                // Send 200 OK stream header COMPLETELY UNLOCKED before joining broadcaster!
                const char* hdr =
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: video/mp2t\r\n"
                    "Cache-Control: no-cache, no-store, no-transform\r\n"
                    "X-Accel-Buffering: no\r\n"
                    "Access-Control-Allow-Origin: *\r\n"
                    "Connection: close\r\n\r\n";
                if (send_all_blocking(cfd, hdr, strlen(hdr)) != 0) break;

                int sndbuf = 262144;
                setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
                struct timeval tv0 = {0, 0};
                setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv0, sizeof(tv0));
                setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv0, sizeof(tv0));
                int flags = fcntl(cfd, F_GETFL, 0);
                fcntl(cfd, F_SETFL, flags | O_NONBLOCK);

                uint64_t live_wr = __atomic_load_n(&w->wr_abs, __ATOMIC_ACQUIRE);
                pthread_mutex_lock(&w->client_lock);
                int slot = -1;
                for (int i = 0; i < MAX_HTTP_CLIENTS; ++i) {
                    if (w->clients[i].fd < 0) { slot = i; break; }
                }
                if (slot >= 0) {
                    w->clients[slot].fd               = cfd;
                    w->clients[slot].rd_abs           = live_wr;
                    w->clients[slot].bytes_sent       = 0;
                    w->clients[slot].dropped_pkts     = 0;
                    w->clients[slot].had_drop         = 0;
                    w->clients[slot].last_progress_ts = now_sec();
                    __atomic_fetch_add(&w->active_stream_clients, 1, __ATOMIC_RELEASE);
                    handed_to_stream = 1;
                }
                pthread_mutex_unlock(&w->client_lock);

                if (handed_to_stream) {
                    web_wake_stream(w);
                } else {
                    __atomic_fetch_add(&w->http_503_total, 1, __ATOMIC_RELAXED);
                }
                break;
            } else {
                char r404[256];
                int hl = snprintf(r404, sizeof(r404),
                                  "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: %s\r\n\r\nNot Found",
                                  keep_alive ? "keep-alive" : "close");
                send_rc = send_all_blocking(cfd, r404, (size_t)hl);
            }
        }

        req[req_total] = saved_ch;
        if (send_rc != 0 || !keep_alive) break;

        size_t rem = buf_len - req_total;
        if (rem > 0) memmove(req, req + req_total, rem);
        buf_len = rem;
    }

    free(req);
    if (!handed_to_stream) close(cfd);
    __atomic_fetch_sub(&w->active_workers, 1, __ATOMIC_RELAXED);
    return NULL;
}

static void* stream_thread_fn(void* arg) {
    WebServer* w = (WebServer*)arg;
    int want_pollout[MAX_HTTP_CLIENTS];
    double last_prog[MAX_HTTP_CLIENTS];
    int tracked_fd[MAX_HTTP_CLIENTS];
    memset(want_pollout, 0, sizeof(want_pollout));
    for (int i = 0; i < MAX_HTTP_CLIENTS; ++i) {
        last_prog[i] = 0.0;
        tracked_fd[i] = -1;
    }
    uint8_t sendbuf[32768];

    while (!g_stop) {
        struct pollfd pfds[1 + MAX_HTTP_CLIENTS];
        int map[1 + MAX_HTTP_CLIENTS];
        int fds_snap[MAX_HTTP_CLIENTS];
        uint64_t rd_snap[MAX_HTTP_CLIENTS];
        int nfds = 0;

        pfds[nfds].fd = w->wake_pipe[0];
        pfds[nfds].events = POLLIN;
        map[nfds++] = -1;

        uint64_t cur_wr = __atomic_load_n(&w->wr_abs, __ATOMIC_ACQUIRE);

        pthread_mutex_lock(&w->client_lock);
        for (int i = 0; i < MAX_HTTP_CLIENTS; ++i) {
            fds_snap[i] = w->clients[i].fd;
            rd_snap[i]  = w->clients[i].rd_abs;
            if (fds_snap[i] >= 0) {
                if (tracked_fd[i] != fds_snap[i]) {
                    tracked_fd[i] = fds_snap[i];
                    last_prog[i] = w->clients[i].last_progress_ts;
                    want_pollout[i] = 0;
                }
                pfds[nfds].fd = fds_snap[i];
                short ev = POLLIN;
                if (want_pollout[i] || cur_wr > rd_snap[i]) ev |= POLLOUT;
                pfds[nfds].events = ev;
                map[nfds++] = i;
            } else {
                want_pollout[i] = 0;
                tracked_fd[i] = -1;
            }
        }
        pthread_mutex_unlock(&w->client_lock);

        int pr = poll(pfds, (nfds_t)nfds, 20);
        if (pr <= 0) continue;

        if (pfds[0].revents & POLLIN) {
            uint8_t drain[64];
            while (read(w->wake_pipe[0], drain, sizeof(drain)) > 0) {}
            __atomic_store_n(&w->wake_pending, 0, __ATOMIC_RELEASE);
        }

        cur_wr = __atomic_load_n(&w->wr_abs, __ATOMIC_ACQUIRE);
        double now = now_sec();

        for (int k = 1; k < nfds; ++k) {
            int slot = map[k];
            int cfd = fds_snap[slot];
            if (cfd < 0) continue;

            int drop_client = 0;
            int reaped_zombie = 0;
            if (pfds[k].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                drop_client = 1;
            } else if (pfds[k].revents & POLLIN) {
                char drain[64];
                ssize_t r = recv(cfd, drain, sizeof(drain), MSG_DONTWAIT);
                if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    drop_client = 1;
                }
            }

            if (drop_client) {
                close(cfd);
                want_pollout[slot] = 0;
                tracked_fd[slot] = -1;
                pthread_mutex_lock(&w->client_lock);
                if (w->clients[slot].fd == cfd) {
                    w->clients[slot].fd = -1;
                    __atomic_fetch_sub(&w->active_stream_clients, 1, __ATOMIC_RELEASE);
                }
                pthread_mutex_unlock(&w->client_lock);
                continue;
            }

            uint64_t rd = rd_snap[slot];
            if (cur_wr <= rd) {
                // Caught up (or RF unlocked with no pending data): refresh progress timer so
                // healthy viewers waiting for RF lock are NEVER falsely reaped!
                want_pollout[slot] = 0;
                last_prog[slot] = now;
                continue;
            }

            // If socket TCP send buffer was already full and POLLOUT did not fire, skip
            // redundant memcpy/send syscalls and reap if stalled >= STREAM_STALL_REAP_SEC!
            if (want_pollout[slot] && !(pfds[k].revents & POLLOUT)) {
                if ((now - last_prog[slot]) >= STREAM_STALL_REAP_SEC) {
                    fprintf(stderr, "[web] Reaping stalled/zombie /stream.ts client (slot=%d, lag=%.1f KB, stalled=%.1fs)\n",
                            slot, (double)(cur_wr - rd) / 1024.0, now - last_prog[slot]);
                    close(cfd);
                    want_pollout[slot] = 0;
                    tracked_fd[slot] = -1;
                    pthread_mutex_lock(&w->client_lock);
                    if (w->clients[slot].fd == cfd) {
                        w->clients[slot].fd = -1;
                        w->stream_zombies_reaped++;
                        __atomic_fetch_sub(&w->active_stream_clients, 1, __ATOMIC_RELEASE);
                    }
                    pthread_mutex_unlock(&w->client_lock);
                }
                continue;
            }

            // Pump up to 4 x 32 KB (128 KB) per wake while socket accepts writes;
            // ALL send() calls happen COMPLETELY UNLOCKED!
            uint64_t sent_acc = 0;
            uint64_t drop_pkts_acc = 0;
            want_pollout[slot] = 0;

            for (int burst = 0; burst < 4 && cur_wr > rd; ++burst) {
                uint64_t lag = cur_wr - rd;
                if (lag > (uint64_t)(SHARED_RING_SZ - STREAM_DROP_GUARD)) {
                    uint64_t target = (cur_wr > STREAM_FASTFWD_LAG) ? (cur_wr - STREAM_FASTFWD_LAG) : cur_wr;
                    uint64_t skip = target - rd;
                    // Always advance by an exact multiple of 188 B so 0x47 MPEG-TS sync never breaks!
                    skip = ((skip + 187ULL) / 188ULL) * 188ULL;
                    if (skip > lag) skip = (lag / 188ULL) * 188ULL;
                    rd += skip;
                    drop_pkts_acc += skip / 188ULL;
                    lag = cur_wr - rd;
                    if (lag == 0) break;
                }

                size_t want = (lag > sizeof(sendbuf)) ? sizeof(sendbuf) : (size_t)lag;
                pthread_mutex_lock(&w->ring_lock);
                uint64_t wr_now = w->wr_abs;
                if (wr_now - rd > (uint64_t)(SHARED_RING_SZ - 16384)) {
                    // Writer almost lapped during race — re-check on next burst iteration
                    cur_wr = wr_now;
                    pthread_mutex_unlock(&w->ring_lock);
                    continue;
                }
                size_t pos = (size_t)(rd % SHARED_RING_SZ);
                size_t first = SHARED_RING_SZ - pos;
                if (first > want) first = want;
                memcpy(sendbuf, w->tx_ring + pos, first);
                if (want > first) memcpy(sendbuf + first, w->tx_ring, want - first);
                pthread_mutex_unlock(&w->ring_lock);

                ssize_t sent = send(cfd, sendbuf, want, MSG_NOSIGNAL | MSG_DONTWAIT);
                if (sent > 0) {
                    rd += (uint64_t)sent;
                    sent_acc += (uint64_t)sent;
                    if ((size_t)sent < want) {
                        want_pollout[slot] = 1;
                        break;
                    }
                } else if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    want_pollout[slot] = 1;
                    break;
                } else {
                    drop_client = 1;
                    break;
                }
            }

            if (sent_acc > 0) {
                last_prog[slot] = now;
            } else if (!drop_client && (now - last_prog[slot]) >= STREAM_STALL_REAP_SEC) {
                fprintf(stderr, "[web] Reaping stalled/zombie /stream.ts client (slot=%d, lag=%.1f KB, stalled=%.1fs)\n",
                        slot, (double)(cur_wr - rd) / 1024.0, now - last_prog[slot]);
                drop_client = 1;
                reaped_zombie = 1;
            }

            if (drop_client) {
                close(cfd);
                want_pollout[slot] = 0;
                tracked_fd[slot] = -1;
                pthread_mutex_lock(&w->client_lock);
                if (w->clients[slot].fd == cfd) {
                    w->clients[slot].fd = -1;
                    if (reaped_zombie) w->stream_zombies_reaped++;
                    __atomic_fetch_sub(&w->active_stream_clients, 1, __ATOMIC_RELEASE);
                }
                pthread_mutex_unlock(&w->client_lock);
            } else if (sent_acc > 0 || drop_pkts_acc > 0) {
                pthread_mutex_lock(&w->client_lock);
                if (w->clients[slot].fd == cfd) {
                    w->clients[slot].rd_abs = rd;
                    w->clients[slot].bytes_sent += sent_acc;
                    w->clients[slot].last_progress_ts = last_prog[slot];
                    w->stream_bytes_sent += sent_acc;
                    if (drop_pkts_acc > 0) {
                        w->clients[slot].dropped_pkts += drop_pkts_acc;
                        __atomic_fetch_add(&w->stream_drops_total, drop_pkts_acc, __ATOMIC_RELAXED);
                        if (!w->clients[slot].had_drop) {
                            w->clients[slot].had_drop = 1;
                            w->stream_drops_clients++;
                        }
                    }
                }
                pthread_mutex_unlock(&w->client_lock);
            }
        }
    }
    return NULL;
}

static void* web_thread_fn(void* arg) {
    WebServer* w = (WebServer*)arg;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256 * 1024);

    while (!g_stop) {
        struct pollfd pfd = {.fd = w->listen_fd, .events = POLLIN};
        int pr = poll(&pfd, 1, 50);
        if (pr <= 0) continue;
        if (!(pfd.revents & POLLIN)) continue;

        int cfd = accept(w->listen_fd, NULL, NULL);
        if (cfd < 0) continue;
        __atomic_fetch_add(&w->http_conns_total, 1, __ATOMIC_RELAXED);

        int cur_w = __atomic_fetch_add(&w->active_workers, 1, __ATOMIC_RELAXED) + 1;
        if (cur_w > MAX_HTTP_WORKERS) {
            __atomic_fetch_sub(&w->active_workers, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&w->http_503_total, 1, __ATOMIC_RELAXED);
            const char* r503 = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 12\r\nConnection: close\r\n\r\nServer busy\n";
            send_all_blocking(cfd, r503, strlen(r503));
            close(cfd);
            continue;
        }

        HttpWorkerArg* wa = (HttpWorkerArg*)malloc(sizeof(HttpWorkerArg));
        if (!wa) {
            __atomic_fetch_sub(&w->active_workers, 1, __ATOMIC_RELAXED);
            close(cfd);
            continue;
        }
        wa->w = w;
        wa->cfd = cfd;
        pthread_t wtid;
        if (pthread_create(&wtid, &attr, http_worker_fn, wa) != 0) {
            free(wa);
            __atomic_fetch_sub(&w->active_workers, 1, __ATOMIC_RELAXED);
            close(cfd);
        }
    }

    pthread_attr_destroy(&attr);
    return NULL;
}

static int web_start(WebServer* w, int port, const char* web_dir, FpgaCtrl* fpga, int gi_sel, pthread_t* tid) {
    memset(w, 0, sizeof(*w));
    pthread_mutex_init(&w->ring_lock, NULL);
    pthread_mutex_init(&w->client_lock, NULL);
    pthread_mutex_init(&w->stats_lock, NULL);
    pthread_mutex_init(&w->sysfs_lock, NULL);
    w->port = port;
    w->fpga = fpga;
    w->gi_sel = gi_sel;
    w->listen_fd = -1;
    w->wake_pipe[0] = -1;
    w->wake_pipe[1] = -1;
    strncpy(w->web_dir, web_dir, sizeof(w->web_dir) - 1);

    for (int i = 0; i < MAX_HTTP_CLIENTS; ++i) {
        w->clients[i].fd = -1;
    }

    w->tx_ring = (uint8_t*)malloc(SHARED_RING_SZ);
    if (!w->tx_ring) {
        perror("[web] malloc shared ring");
        return -1;
    }

    if (pipe(w->wake_pipe) != 0) {
        perror("[web] pipe");
        free(w->tx_ring);
        w->tx_ring = NULL;
        return -1;
    }
    for (int i = 0; i < 2; ++i) {
        int fl = fcntl(w->wake_pipe[i], F_GETFL, 0);
        fcntl(w->wake_pipe[i], F_SETFL, fl | O_NONBLOCK);
    }

    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) { perror("[web] socket"); return -1; }
    int one = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((uint16_t)port);
    if (bind(sfd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("[web] bind");
        close(sfd);
        return -1;
    }
    if (listen(sfd, 64) < 0) {
        perror("[web] listen");
        close(sfd);
        return -1;
    }
    w->listen_fd = sfd;

    if (pthread_create(&w->stream_tid, NULL, stream_thread_fn, w) != 0) {
        perror("[web] pthread_create stream");
        close(sfd);
        return -1;
    }
    w->stream_started = 1;

    if (pthread_create(tid, NULL, web_thread_fn, w) != 0) {
        perror("[web] pthread_create accept");
        close(sfd);
        return -1;
    }
    fprintf(stderr, "[web] HTTP/1.1 Keep-Alive & shared-ring TS broadcaster listening on http://0.0.0.0:%d/ (dir=%s, max_viewers=%d, ring=%.2f MB)\n",
            port, w->web_dir, MAX_HTTP_CLIENTS, (double)SHARED_RING_SZ / (1024.0 * 1024.0));
    return 0;
}

static void web_stop(WebServer* w, pthread_t tid) {
    if (w->port <= 0) return;
    web_wake_stream(w);
    pthread_join(tid, NULL);
    if (w->stream_started) {
        pthread_join(w->stream_tid, NULL);
        w->stream_started = 0;
    }
    // Brief wait for any detached control workers to finish cleanly
    for (int i = 0; i < 40 && __atomic_load_n(&w->active_workers, __ATOMIC_RELAXED) > 0; ++i) {
        struct timespec ts = {0, 25000000L};
        nanosleep(&ts, NULL);
    }
    if (w->listen_fd >= 0) close(w->listen_fd);
    if (w->wake_pipe[0] >= 0) close(w->wake_pipe[0]);
    if (w->wake_pipe[1] >= 0) close(w->wake_pipe[1]);
    for (int i = 0; i < MAX_HTTP_CLIENTS; ++i) {
        if (w->clients[i].fd >= 0) close(w->clients[i].fd);
    }
    free(w->tx_ring);
    w->tx_ring = NULL;
    pthread_mutex_destroy(&w->ring_lock);
    pthread_mutex_destroy(&w->client_lock);
    pthread_mutex_destroy(&w->stats_lock);
    pthread_mutex_destroy(&w->sysfs_lock);
}

// ============================================================================
// K=7 Rate-1/2 Butterfly Viterbi Decoder (Zero-Load veorq NEON + Dual-Core)
// ============================================================================
// Uses 3-bit unsigned soft decisions [0..7] where (7 - u) == (u ^ 7) in 1 NEON
// veorq_u8 instruction! All branch-metric constants stay pinned in NEON Q-regs
// (ZERO vld1 inside the inner ACS loop -> zero load/store contention on A9!).
// Stateless overlapped chunks allow both Cortex-A9 cores to run NEON Viterbi
// in parallel (~6.3 Mbps/core -> ~10+ Mbps dual-core) with bit-exact output!

// Soft-decision width of the Viterbi: 3 (default) or 4 bits (-V 4). With 4 bits the branch
// metrics span 0..30, so the 8-bit path metrics are normalised every 2 steps (spread <= 6*30,
// plus 2*30 between normalisations, stays below 255).
static volatile int g_vit_bits = 4;

static uint8_t g_bm_idx[32] __attribute__((aligned(16)));
static uint8_t g_xor_x[32]  __attribute__((aligned(16)));
static uint8_t g_xor_y[32]  __attribute__((aligned(16)));

static inline uint8_t parity7(uint8_t v) {
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return v & 1;
}

static void viterbi_init_tables(void) {
    for (int j = 0; j < 32; ++j) {
        uint8_t reg = (uint8_t)(2 * j);
        uint8_t ox = parity7(reg & 0x79);
        uint8_t oy = parity7(reg & 0x5B);
        g_bm_idx[j] = (uint8_t)((oy << 1) | ox);
        g_xor_x[j]  = ox ? 0x07 : 0x00;
        g_xor_y[j]  = oy ? 0x07 : 0x00;
    }
}

#define VIT_TB_LEN  64
#define VIT_BLK     192
#define VIT_RING    256          // Power-of-2 ring: VIT_TB_LEN + VIT_BLK
#define VIT_MASK    (VIT_RING - 1)
#define VIT_PRE     96           // Forward convergence overlap (>= 16*(K-1))
#define VIT_POST    64           // Lookahead overlap for exact chunk boundary

typedef struct {
    uint8_t pm[64] __attribute__((aligned(16)));
    uint8_t surv[VIT_RING][64] __attribute__((aligned(64)));
} ViterbiWorkspace;

static __attribute__((noinline)) void vit_traceback_range(
    const ViterbiWorkspace* v, size_t cur_i, size_t emit_start, size_t emit_end, uint8_t* dst) {
    int best_s = 0;
    uint8_t best_m = v->pm[0];
    for (int s = 1; s < 64; ++s) {
        if (v->pm[s] > best_m) { best_m = v->pm[s]; best_s = s; }
    }
    int s = best_s;
    size_t p = cur_i & VIT_MASK;
    size_t tb_steps = cur_i - emit_end;
    for (size_t k = 0; k < tb_steps; ++k) {
        s = ((s & 0x1F) << 1) | (v->surv[p][s] & 1);
        p = (p - 1) & VIT_MASK;
    }
    size_t cnt = emit_end - emit_start + 1;
    for (size_t k = cnt; k > 0; --k) {
        dst[k - 1] = (uint8_t)((s >> 5) & 1);
        s = ((s & 0x1F) << 1) | (v->surv[p][s] & 1);
        p = (p - 1) & VIT_MASK;
    }
}

// Stateless overlapped chunk decoder: processes [pre_len + payload_len + post_len] pairs
// and emits bits corresponding to [pre_len .. pre_len + emit_len - 1] with full traceback depth.
// Kept noinline so GCC allocates all 16 NEON Q-registers exclusively to the ACS loop (zero spills!).
static __attribute__((noinline)) size_t vit_decode_chunk(
    ViterbiWorkspace* v,
    const int8_t* soft_xy,
    size_t pre_len,
    size_t payload_len,
    size_t post_len,
    uint8_t* bits_out) {

    size_t total = pre_len + payload_len + post_len;
    // On final EOF chunk (post_len == 0), hold back last 64 bits so every emitted bit has >=64 lookahead
    size_t emit_len = (post_len > 0) ? payload_len : ((payload_len > VIT_TB_LEN) ? (payload_len - VIT_TB_LEN) : 0);
    if (emit_len == 0) return 0;

    size_t next_emit  = pre_len;
    size_t target_end = pre_len + emit_len;
    size_t trigger_i  = next_emit + (VIT_BLK - 1) + (VIT_TB_LEN - 1);

#ifdef __ARM_NEON
    uint8x16_t pm0 = vdupq_n_u8(0);
    uint8x16_t pm1 = vdupq_n_u8(0);
    uint8x16_t pm2 = vdupq_n_u8(0);
    uint8x16_t pm3 = vdupq_n_u8(0);

    const int g4 = (g_vit_bits == 4);
    // 3-bit: masks 0x07, metric sum 14. 4-bit: masks 0x0F (= m | m << 1), metric sum 30.
    uint8x16_t t_xx0 = vld1q_u8(&g_xor_x[0]);
    uint8x16_t t_xy0 = vld1q_u8(&g_xor_y[0]);
    uint8x16_t t_xx1 = vld1q_u8(&g_xor_x[16]);
    uint8x16_t t_xy1 = vld1q_u8(&g_xor_y[16]);
    if (g4) {
        t_xx0 = vorrq_u8(t_xx0, vshlq_n_u8(t_xx0, 1));
        t_xy0 = vorrq_u8(t_xy0, vshlq_n_u8(t_xy0, 1));
        t_xx1 = vorrq_u8(t_xx1, vshlq_n_u8(t_xx1, 1));
        t_xy1 = vorrq_u8(t_xy1, vshlq_n_u8(t_xy1, 1));
    }
    const uint8x16_t xx0 = t_xx0;
    const uint8x16_t xy0 = t_xy0;
    const uint8x16_t xx1 = t_xx1;
    const uint8x16_t xy1 = t_xy1;
    const uint8x16_t c14 = vdupq_n_u8(g4 ? 30 : 14);

#define VIT_NEON_ACS_PTR(VUX, VUY, SROW) do { \
        uint8_t* const srow = (SROW); \
        uint8x16_t old_pm2 = pm2; \
        uint8x16x2_t eo0 = vuzpq_u8(pm0, pm1); \
        uint8x16_t bp = vaddq_u8(veorq_u8((VUX), xx0), veorq_u8((VUY), xy0)); \
        uint8x16_t bn = vsubq_u8(c14, bp); \
        uint8x16_t m0 = vaddq_u8(eo0.val[0], bp); \
        uint8x16_t m1 = vaddq_u8(eo0.val[1], bn); \
        pm0 = vmaxq_u8(m0, m1); \
        vst1q_u8(srow + 0, vcgtq_u8(m1, m0)); \
        m0 = vaddq_u8(eo0.val[0], bn); \
        m1 = vaddq_u8(eo0.val[1], bp); \
        pm2 = vmaxq_u8(m0, m1); \
        vst1q_u8(srow + 32, vcgtq_u8(m1, m0)); \
        uint8x16x2_t eo1 = vuzpq_u8(old_pm2, pm3); \
        bp = vaddq_u8(veorq_u8((VUX), xx1), veorq_u8((VUY), xy1)); \
        bn = vsubq_u8(c14, bp); \
        m0 = vaddq_u8(eo1.val[0], bp); \
        m1 = vaddq_u8(eo1.val[1], bn); \
        pm1 = vmaxq_u8(m0, m1); \
        vst1q_u8(srow + 16, vcgtq_u8(m1, m0)); \
        m0 = vaddq_u8(eo1.val[0], bn); \
        m1 = vaddq_u8(eo1.val[1], bp); \
        pm3 = vmaxq_u8(m0, m1); \
        vst1q_u8(srow + 48, vcgtq_u8(m1, m0)); \
    } while (0)

#define VIT_NEON_NORM() do { \
        uint8x16_t mn_ = vminq_u8(vminq_u8(pm0, pm1), vminq_u8(pm2, pm3)); \
        uint8x8_t m8_ = vmin_u8(vget_low_u8(mn_), vget_high_u8(mn_)); \
        m8_ = vpmin_u8(m8_, m8_); m8_ = vpmin_u8(m8_, m8_); m8_ = vpmin_u8(m8_, m8_); \
        uint8x16_t minq_ = vcombine_u8(m8_, m8_); \
        pm0 = vsubq_u8(pm0, minq_); pm1 = vsubq_u8(pm1, minq_); \
        pm2 = vsubq_u8(pm2, minq_); pm3 = vsubq_u8(pm3, minq_); \
    } while (0)

    // Fast path: 8 pairs per iteration purely in NEON domain (ZERO ARM->NEON stalls!
    // Unconditional normalize every 8 steps = 0 branch overhead; sbase computed once!)
    size_t i = 0;
    if (g4) {
        // 4-bit soft decisions: same ACS, normalised every 2 steps.
        for (; i + 8 <= total; i += 8) {
            uint8x8x2_t xy = vld2_u8((const uint8_t*)&soft_xy[2 * i]);
            uint8x8_t c80  = vdup_n_u8(0x80);
            uint8x8_t ux8  = vshr_n_u8(veor_u8(xy.val[0], c80), 4);
            uint8x8_t uy8  = vshr_n_u8(veor_u8(xy.val[1], c80), 4);
            uint8_t* sbase = v->surv[i & VIT_MASK];

            VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 0), vdupq_lane_u8(uy8, 0), sbase + 0 * 64);
            VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 1), vdupq_lane_u8(uy8, 1), sbase + 1 * 64);
            VIT_NEON_NORM();
            VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 2), vdupq_lane_u8(uy8, 2), sbase + 2 * 64);
            VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 3), vdupq_lane_u8(uy8, 3), sbase + 3 * 64);
            VIT_NEON_NORM();
            VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 4), vdupq_lane_u8(uy8, 4), sbase + 4 * 64);
            VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 5), vdupq_lane_u8(uy8, 5), sbase + 5 * 64);
            VIT_NEON_NORM();
            VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 6), vdupq_lane_u8(uy8, 6), sbase + 6 * 64);
            VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 7), vdupq_lane_u8(uy8, 7), sbase + 7 * 64);
            VIT_NEON_NORM();

            if (__builtin_expect(trigger_i <= i + 7, 0)) {
                vst1q_u8(&v->pm[0], pm0); vst1q_u8(&v->pm[16], pm1);
                vst1q_u8(&v->pm[32], pm2); vst1q_u8(&v->pm[48], pm3);
                size_t emit_end = next_emit + (VIT_BLK - 1);
                if (emit_end >= target_end) emit_end = target_end - 1;
                vit_traceback_range(v, i + 7, next_emit, emit_end, &bits_out[next_emit - pre_len]);
                next_emit = emit_end + 1;
                trigger_i = (next_emit < target_end) ? (next_emit + (VIT_BLK - 1) + (VIT_TB_LEN - 1)) : (size_t)-1;
            }
        }
    }
    for (; !g4 && i + 8 <= total; i += 8) {
        uint8x8x2_t xy = vld2_u8((const uint8_t*)&soft_xy[2 * i]);
        uint8x8_t c80  = vdup_n_u8(0x80);
        uint8x8_t ux8  = vshr_n_u8(veor_u8(xy.val[0], c80), 5);
        uint8x8_t uy8  = vshr_n_u8(veor_u8(xy.val[1], c80), 5);
        uint8_t* sbase = v->surv[i & VIT_MASK];

        VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 0), vdupq_lane_u8(uy8, 0), sbase + 0 * 64);
        VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 1), vdupq_lane_u8(uy8, 1), sbase + 1 * 64);
        VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 2), vdupq_lane_u8(uy8, 2), sbase + 2 * 64);
        VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 3), vdupq_lane_u8(uy8, 3), sbase + 3 * 64);
        VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 4), vdupq_lane_u8(uy8, 4), sbase + 4 * 64);
        VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 5), vdupq_lane_u8(uy8, 5), sbase + 5 * 64);
        VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 6), vdupq_lane_u8(uy8, 6), sbase + 6 * 64);
        VIT_NEON_ACS_PTR(vdupq_lane_u8(ux8, 7), vdupq_lane_u8(uy8, 7), sbase + 7 * 64);

        uint8x16_t mn = vminq_u8(vminq_u8(pm0, pm1), vminq_u8(pm2, pm3));
        uint8x8_t m8 = vmin_u8(vget_low_u8(mn), vget_high_u8(mn));
        m8 = vpmin_u8(m8, m8); m8 = vpmin_u8(m8, m8); m8 = vpmin_u8(m8, m8);
        uint8x16_t minq = vcombine_u8(m8, m8);
        pm0 = vsubq_u8(pm0, minq); pm1 = vsubq_u8(pm1, minq);
        pm2 = vsubq_u8(pm2, minq); pm3 = vsubq_u8(pm3, minq);

        if (__builtin_expect(trigger_i <= i + 7, 0)) {
            vst1q_u8(&v->pm[0], pm0); vst1q_u8(&v->pm[16], pm1);
            vst1q_u8(&v->pm[32], pm2); vst1q_u8(&v->pm[48], pm3);
            size_t emit_end = next_emit + (VIT_BLK - 1);
            if (emit_end >= target_end) emit_end = target_end - 1;
            vit_traceback_range(v, i + 7, next_emit, emit_end, &bits_out[next_emit - pre_len]);
            next_emit = emit_end + 1;
            trigger_i = (next_emit < target_end) ? (next_emit + (VIT_BLK - 1) + (VIT_TB_LEN - 1)) : (size_t)-1;
        }
    }
    for (int tail_n = 0; i < total; ++i) {
        uint8_t ux = (uint8_t)((uint8_t)(soft_xy[2 * i] ^ 0x80) >> (g4 ? 4 : 5));
        uint8_t uy = (uint8_t)((uint8_t)(soft_xy[2 * i + 1] ^ 0x80) >> (g4 ? 4 : 5));
        VIT_NEON_ACS_PTR(vdupq_n_u8(ux), vdupq_n_u8(uy), v->surv[i & VIT_MASK]);
        if (g4 && (++tail_n & 1) == 0) VIT_NEON_NORM();
        if (__builtin_expect(i == trigger_i, 0)) {
            vst1q_u8(&v->pm[0], pm0); vst1q_u8(&v->pm[16], pm1);
            vst1q_u8(&v->pm[32], pm2); vst1q_u8(&v->pm[48], pm3);
            size_t emit_end = next_emit + (VIT_BLK - 1);
            if (emit_end >= target_end) emit_end = target_end - 1;
            vit_traceback_range(v, i, next_emit, emit_end, &bits_out[next_emit - pre_len]);
            next_emit = emit_end + 1;
            trigger_i = (next_emit < target_end) ? (next_emit + (VIT_BLK - 1) + (VIT_TB_LEN - 1)) : (size_t)-1;
        }
    }
#undef VIT_NEON_ACS_PTR
#undef VIT_NEON_NORM
    if (next_emit < target_end) {
        vst1q_u8(&v->pm[0], pm0); vst1q_u8(&v->pm[16], pm1);
        vst1q_u8(&v->pm[32], pm2); vst1q_u8(&v->pm[48], pm3);
        vit_traceback_range(v, total - 1, next_emit, target_end - 1, &bits_out[next_emit - pre_len]);
    }
#else
    memset(v->pm, 0, sizeof(v->pm));
    int norm_cnt = 0;
    const int is4 = (g_vit_bits == 4);
    const int sh = is4 ? 4 : 5;
    const uint8_t umax = (uint8_t)((1 << (8 - sh)) - 1);       // 7 or 15
    const uint8_t bsum = (uint8_t)(2 * umax);                  // 14 or 30
    const int norm_every = is4 ? 2 : 8;
    for (size_t i = 0; i < total; ++i) {
        uint8_t ux = (uint8_t)((uint8_t)(soft_xy[2 * i] ^ 0x80) >> sh);
        uint8_t uy = (uint8_t)((uint8_t)(soft_xy[2 * i + 1] ^ 0x80) >> sh);
        uint8_t lut[4] = {
            (uint8_t)(ux + uy),
            (uint8_t)((ux ^ umax) + uy),
            (uint8_t)(ux + (uy ^ umax)),
            (uint8_t)((ux ^ umax) + (uy ^ umax))
        };
        uint8_t* surv_row = v->surv[i & VIT_MASK];
        uint8_t next_pm[64];
        for (int j = 0; j < 32; ++j) {
            uint8_t pe = v->pm[2 * j], po = v->pm[2 * j + 1];
            uint8_t bp = lut[g_bm_idx[j]], bn = (uint8_t)(bsum - bp);
            uint8_t m0 = (uint8_t)(pe + bp), m1 = (uint8_t)(po + bn);
            if (m1 > m0) { next_pm[j] = m1; surv_row[j] = 1; } else { next_pm[j] = m0; surv_row[j] = 0; }
            uint8_t m2 = (uint8_t)(pe + bn), m3 = (uint8_t)(po + bp);
            if (m3 > m2) { next_pm[j + 32] = m3; surv_row[j + 32] = 1; } else { next_pm[j + 32] = m2; surv_row[j + 32] = 0; }
        }
        if (++norm_cnt == norm_every) {
            norm_cnt = 0;
            uint8_t mn = next_pm[0];
            for (int s = 1; s < 64; ++s) if (next_pm[s] < mn) mn = next_pm[s];
            for (int s = 0; s < 64; ++s) v->pm[s] = (uint8_t)(next_pm[s] - mn);
        } else {
            memcpy(v->pm, next_pm, 64);
        }
        if (i == trigger_i) {
            size_t emit_end = next_emit + (VIT_BLK - 1);
            if (emit_end >= target_end) emit_end = target_end - 1;
            vit_traceback_range(v, i, next_emit, emit_end, &bits_out[next_emit - pre_len]);
            next_emit = emit_end + 1;
            trigger_i = (next_emit < target_end) ? (next_emit + (VIT_BLK - 1) + (VIT_TB_LEN - 1)) : (size_t)-1;
        }
    }
    if (next_emit < target_end) {
        vit_traceback_range(v, total - 1, next_emit, target_end - 1, &bits_out[next_emit - pre_len]);
    }
#endif

    return emit_len;
}

// ============================================================================
// Reed-Solomon RS(204, 188) over GF(2^8), poly 0x11D, fcr=0, nroots=16
// ============================================================================
static uint8_t gf_exp[512];
static uint8_t gf_log[256];
static uint8_t gf_root_mul[16][256];

static inline uint8_t gf_mul(uint8_t a, uint8_t b) {
    return (a && b) ? gf_exp[gf_log[a] + gf_log[b]] : 0;
}

static inline uint8_t gf_inv(uint8_t a) {
    return gf_exp[255 - gf_log[a]];
}

static void gf_init(void) {
    int x = 1;
    for (int i = 0; i < 255; ++i) {
        gf_exp[i] = (uint8_t)x;
        gf_log[x] = (uint8_t)i;
        x <<= 1;
        if (x & 0x100) x ^= 0x11D;
    }
    for (int i = 255; i < 512; ++i) gf_exp[i] = gf_exp[i - 255];
    gf_log[0] = 0;
    for (int j = 0; j < 16; ++j) {
        uint8_t root = gf_exp[j];
        gf_root_mul[j][0] = 0;
        for (int a = 1; a < 256; ++a) gf_root_mul[j][a] = gf_mul((uint8_t)a, root);
    }
}

static int rs204_decode(uint8_t cw[204]) {
    uint8_t S[16];
    uint8_t syn_or = 0;
    // Evaluate 4 syndrome roots in parallel per pass to eliminate Cortex-A9 load-to-use stalls
    // and cut cw[] reads by 4x (root 0 = alpha^0 = 1 is pure XOR).
    {
        const uint8_t* t1 = gf_root_mul[1];
        const uint8_t* t2 = gf_root_mul[2];
        const uint8_t* t3 = gf_root_mul[3];
        uint8_t v0 = 0, v1 = 0, v2 = 0, v3 = 0;
        for (int i = 0; i < 204; ++i) {
            uint8_t c = cw[i];
            v0 ^= c;
            v1 = t1[v1] ^ c;
            v2 = t2[v2] ^ c;
            v3 = t3[v3] ^ c;
        }
        S[0] = v0; S[1] = v1; S[2] = v2; S[3] = v3;
        syn_or = v0 | v1 | v2 | v3;
    }
    for (int j = 4; j < 16; j += 4) {
        const uint8_t* t0 = gf_root_mul[j + 0];
        const uint8_t* t1 = gf_root_mul[j + 1];
        const uint8_t* t2 = gf_root_mul[j + 2];
        const uint8_t* t3 = gf_root_mul[j + 3];
        uint8_t v0 = 0, v1 = 0, v2 = 0, v3 = 0;
        for (int i = 0; i < 204; ++i) {
            uint8_t c = cw[i];
            v0 = t0[v0] ^ c;
            v1 = t1[v1] ^ c;
            v2 = t2[v2] ^ c;
            v3 = t3[v3] ^ c;
        }
        S[j + 0] = v0; S[j + 1] = v1; S[j + 2] = v2; S[j + 3] = v3;
        syn_or |= v0 | v1 | v2 | v3;
    }
    if (__builtin_expect(!syn_or, 1)) return 0;

    uint8_t C[17] = {1}, B[17] = {1};
    int L = 0, m = 1;
    uint8_t b = 1;
    for (int n = 0; n < 16; ++n) {
        uint8_t d = S[n];
        for (int i = 1; i <= L; ++i) d ^= gf_mul(C[i], S[n - i]);
        if (d == 0) {
            m++;
        } else {
            uint8_t T[17];
            memcpy(T, C, sizeof(T));
            uint8_t coef = gf_mul(d, gf_inv(b));
            for (int i = m; i <= 16; ++i) C[i] ^= gf_mul(coef, B[i - m]);
            if (2 * L <= n) {
                L = n + 1 - L;
                memcpy(B, T, sizeof(B));
                b = d;
                m = 1;
            } else {
                m++;
            }
        }
    }
    if (L > 8) return -1;

    int err_pos[8];
    uint8_t err_xinv[8];
    int n_err = 0;
    for (int pos = 0; pos < 204; ++pos) {
        int deg = 203 - pos;
        uint8_t xinv = gf_exp[(255 - deg) % 255];
        uint8_t sum = C[0], xp = xinv;
        for (int i = 1; i <= L; ++i) {
            sum ^= gf_mul(C[i], xp);
            xp = gf_mul(xp, xinv);
        }
        if (sum == 0) {
            if (n_err >= 8) return -1;
            err_pos[n_err] = pos;
            err_xinv[n_err] = xinv;
            n_err++;
        }
    }
    if (n_err != L) return -1;

    uint8_t Omega[16] = {0};
    for (int i = 0; i < 16; ++i) {
        uint8_t acc = 0;
        for (int j = 0; j <= i && j <= L; ++j) acc ^= gf_mul(C[j], S[i - j]);
        Omega[i] = acc;
    }

    for (int k = 0; k < n_err; ++k) {
        uint8_t xinv = err_xinv[k], num = 0, xp = 1;
        for (int i = 0; i < 16; ++i) {
            num ^= gf_mul(Omega[i], xp);
            xp = gf_mul(xp, xinv);
        }
        uint8_t den = 0, xinv2 = gf_mul(xinv, xinv);
        xp = 1;
        for (int i = 1; i <= L; i += 2) {
            den ^= gf_mul(C[i], xp);
            xp = gf_mul(xp, xinv2);
        }
        if (den == 0) return -1;
        cw[err_pos[k]] ^= gf_mul(gf_inv(xinv), gf_mul(num, gf_inv(den)));
    }

    for (int j = 0; j < 16; ++j) {
        uint8_t val = 0, root = gf_exp[j];
        for (int i = 0; i < 204; ++i) val = gf_mul(val, root) ^ cw[i];
        if (val != 0) return -1;
    }
    return n_err;
}

// ============================================================================
// Forney De-interleaver (I=12, M=17) & DVB-T PRBS Energy Descrambler
// ============================================================================
typedef struct {
    uint8_t buf[12][12 * 17];
    int ptr[12];
    int branch;
} ForneyDeint;

static void forney_reset(ForneyDeint* f) { memset(f, 0, sizeof(*f)); }

static inline uint8_t forney_step(ForneyDeint* f, uint8_t in_byte) {
    int j = f->branch;
    int len = (11 - j) * 17;
    uint8_t out_byte;
    if (len == 0) {
        out_byte = in_byte;
    } else {
        int p = f->ptr[j];
        out_byte = f->buf[j][p];
        f->buf[j][p] = in_byte;
        if (++p >= len) p = 0;
        f->ptr[j] = p;
    }
    if (++f->branch >= 12) f->branch = 0;
    return out_byte;
}

static uint8_t g_prbs[8 * 188];
static void prbs_init(void) {
    uint8_t reg[15] = {1,0,0,1,0,1,0,1,0,0,0,0,0,0,0};
    for (int pkt = 0; pkt < 8; ++pkt) {
        for (int b = 0; b < 188; ++b) {
            uint8_t mask = 0;
            if (!(pkt == 0 && b == 0)) {
                for (int bit = 0; bit < 8; ++bit) {
                    uint8_t fb = reg[13] ^ reg[14];
                    for (int k = 14; k > 0; --k) reg[k] = reg[k - 1];
                    reg[0] = fb;
                    mask = (uint8_t)((mask << 1) | fb);
                }
                if (b == 0) mask = 0;
            }
            g_prbs[pkt * 188 + b] = mask;
        }
    }
}

// ============================================================================
// Streaming TS Deframer + UDP / HTTP / File Output
// ============================================================================
typedef struct {
    uint8_t  bit_buf[204 * 8 * 24];
    size_t   bit_len;
    int      locked;
    int      forney_warm;
    int      sf_synced;
    int      sf_idx;
    int      bad_streak;
    uint8_t  pkt204[204];
    int      pkt_pos;
    ForneyDeint forney;

    FILE*    out_file;
    int      udp_sock;
    struct sockaddr_in udp_dst;
    uint8_t  tx_buf[7 * 188];
    int      tx_fill;
    uint8_t  http_buf[28 * 188]; // 5,264 B (~10 ms @ 4.5 Mbps) -> 4x fewer HTTP mutex/send syscalls
    int      http_fill;
    uint8_t  rep_buf[7 * 188];   // repeater feed to the TX daemon (see g_repeat_out)
    int      rep_fill;

    uint64_t ok_pkts;
    uint64_t bad_pkts;
    uint64_t rs_bytes;
} TsPipeline;

// Repeater feed: while on (POST /api/repeat), the decoded TS also goes to the TX daemon's UDP input on
// this board (127.0.0.1:5000), but only while the receiver has TS lock, so the TX daemon's auto-key
// (VOX) keys up on a locked signal and unkeys when the signal is lost. The TX daemon's multiplexer then
// rebuilds the DVB tables (PAT/PMT/SDT/NIT/EIT/TDT) around the received program.
// (The state, g_repeat_*, is declared near the top: the status JSON reports it.)
static void repeat_send(TsPipeline* ts) {
    if (ts->rep_fill <= 0) return;
    if (g_repeat_sock >= 0) {
        (void)sendto(g_repeat_sock, ts->rep_buf, (size_t)ts->rep_fill, 0,
                     (struct sockaddr*)&g_repeat_dst, sizeof(g_repeat_dst));
    }
    ts->rep_fill = 0;
}

// The received sound for the AllStarLink node, on images that have one (dvbt_asl_rx.h). asl_dvbt_rx decides
// whether any of it goes there; while that program does not run, these datagrams go nowhere.
static AslRxTap g_asl_rx;
static int g_asl_rx_sock = -1;

static void asl_rx_send(void* ctx, const uint8_t* d, int len) {
    (void)ctx;
    (void)!send(g_asl_rx_sock, d, (size_t)len, MSG_DONTWAIT);
}

static void asl_rx_open(void) {
    const char* e = getenv("DVBT_ASL_RX_PORT");      // the tests
    if (!(e && e[0]) && access("/usr/sbin/asl_dvbt_rx", X_OK) != 0) return;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    if (bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0) { close(fd); return; }
    a.sin_port = htons((uint16_t)(e && e[0] ? atoi(e) : ASL_RX_PORT));
    if (connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0) { close(fd); return; }
    asl_rx_init(&g_asl_rx, asl_rx_send, NULL);
    g_asl_rx_sock = fd;
}

static void ts_emit_packet(TsPipeline* ts, const uint8_t pkt[188]) {
    pts_probe_pkt(pkt);
    codec_sniff_pkt(&g_rx_codec, pkt);              // status: video codec of the received program
    if (g_repeat_out && g_web.ts_locked && g_rx_standard < 2) {     // FM and AM ATV: more bits than a DVB channel takes
        memcpy(&ts->rep_buf[ts->rep_fill], pkt, 188);
        ts->rep_fill += 188;
        g_repeat_pkts++;
        if (ts->rep_fill == 7 * 188) repeat_send(ts);
    } else if (ts->rep_fill > 0) {
        ts->rep_fill = 0;   // lock lost or repeater off: drop the partial datagram
    }
    if (__atomic_load_n(&g_fwd.active, __ATOMIC_RELAXED) && g_web.ts_locked && g_rx_standard < 2) fwd_push(pkt);   // POST /api/forward
    if (g_asl_rx_sock >= 0) {
        if (g_web.ts_locked && g_rx_standard < 2) asl_rx_push(&g_asl_rx, pkt);
        else asl_rx_lost(&g_asl_rx);
    }
    if (ts->out_file) {
        fwrite(pkt, 1, 188, ts->out_file);
    }
    if (ts->udp_sock >= 0) {
        memcpy(&ts->tx_buf[ts->tx_fill], pkt, 188);
        ts->tx_fill += 188;
        if (ts->tx_fill == 7 * 188) {
            (void)sendto(ts->udp_sock, ts->tx_buf, sizeof(ts->tx_buf), 0,
                         (struct sockaddr*)&ts->udp_dst, sizeof(ts->udp_dst));
            ts->tx_fill = 0;
        }
    }
    if (g_web.port > 0) {
        memcpy(&ts->http_buf[ts->http_fill], pkt, 188);
        ts->http_fill += 188;
        if (ts->http_fill == 28 * 188) {
            web_broadcast_ts(&g_web, ts->http_buf, sizeof(ts->http_buf));
            ts->http_fill = 0;
        }
    }
}

static void ts_flush_tx(TsPipeline* ts) {
    if (g_repeat_out) repeat_send(ts);
    if (ts->tx_fill > 0 && ts->udp_sock >= 0) {
        (void)sendto(ts->udp_sock, ts->tx_buf, (size_t)ts->tx_fill, 0,
                     (struct sockaddr*)&ts->udp_dst, sizeof(ts->udp_dst));
        ts->tx_fill = 0;
    }
    if (ts->http_fill > 0) {
        web_broadcast_ts(&g_web, ts->http_buf, (size_t)ts->http_fill);
        ts->http_fill = 0;
    }
}

static void ts_feed_locked_byte(TsPipeline* ts, uint8_t raw_b) {
    uint8_t db = forney_step(&ts->forney, raw_b);
    ts->pkt204[ts->pkt_pos++] = db;
    if (ts->pkt_pos < 204) return;
    ts->pkt_pos = 0;

    if (ts->forney_warm < 11) { ts->forney_warm++; return; }

    if (!ts->sf_synced) {
        if (ts->pkt204[0] == 0xB8) {
            ts->sf_synced = 1;
            ts->sf_idx = 0;
        } else {
            if (++ts->bad_streak > 16) { ts->locked = 0; ts->bit_len = 0; }
            return;
        }
    }

    int n_corr = rs204_decode(ts->pkt204);
    if (n_corr < 0) {
        ts->bad_pkts++;
        if (++ts->bad_streak >= 8) {
            ts->locked = 0;
            ts->sf_synced = 0;
            ts->bit_len = 0;
            return;
        }
    } else {
        ts->bad_streak = 0;
        ts->ok_pkts++;
        ts->rs_bytes += (uint64_t)n_corr;

        if (ts->sf_idx == 0) ts->pkt204[0] = 0x47;
        for (int i = 0; i < 188; ++i) ts->pkt204[i] ^= g_prbs[ts->sf_idx * 188 + i];
        ts_emit_packet(ts, ts->pkt204);
    }

    ts->sf_idx = (ts->sf_idx + 1) & 7;
}

static void ts_feed_bits(TsPipeline* ts, const uint8_t* bits, size_t n_bits) {
    size_t i = 0;
    while (i < n_bits) {
        if (!ts->locked) {
            const size_t acq_need = 204 * 8 * 16;
            size_t space = acq_need - ts->bit_len;
            size_t take = (n_bits - i < space) ? (n_bits - i) : space;
            memcpy(&ts->bit_buf[ts->bit_len], &bits[i], take);
            ts->bit_len += take;
            i += take;

            if (ts->bit_len >= acq_need) {
                int best_score = 0, best_off = 0;
                for (int boff = 0; boff < 8; ++boff) {
                    int n_bytes = (int)(ts->bit_len - (size_t)boff) / 8;
                    for (int off = 0; off < 204; ++off) {
                        int np = (n_bytes - off) / 204;
                        int h47 = 0, hb8 = 0;
                        for (int p = 0; p < np; ++p) {
                            int bi = boff + (off + p * 204) * 8;
                            uint8_t b = (uint8_t)(
                                (ts->bit_buf[bi]     << 7) | (ts->bit_buf[bi + 1] << 6) |
                                (ts->bit_buf[bi + 2] << 5) | (ts->bit_buf[bi + 3] << 4) |
                                (ts->bit_buf[bi + 4] << 3) | (ts->bit_buf[bi + 5] << 2) |
                                (ts->bit_buf[bi + 6] << 1) |  ts->bit_buf[bi + 7]);
                            if (b == 0x47) h47++;
                            else if (b == 0xB8) hb8++;
                        }
                        if (h47 > hb8 * 2 && (h47 + hb8) > best_score) {
                            best_score = h47 + hb8;
                            best_off = boff + off * 8;
                        }
                    }
                }

                if (best_score >= 12) {
                    ts->locked = 1;
                    ts->forney_warm = 0;
                    ts->sf_synced = 0;
                    ts->bad_streak = 0;
                    ts->pkt_pos = 0;
                    forney_reset(&ts->forney);

                    size_t rem = ts->bit_len - (size_t)best_off;
                    size_t full_bytes = rem / 8;
                    for (size_t b_idx = 0; b_idx < full_bytes; ++b_idx) {
                        size_t bi = (size_t)best_off + b_idx * 8;
                        uint8_t bv = (uint8_t)(
                            (ts->bit_buf[bi]     << 7) | (ts->bit_buf[bi + 1] << 6) |
                            (ts->bit_buf[bi + 2] << 5) | (ts->bit_buf[bi + 3] << 4) |
                            (ts->bit_buf[bi + 4] << 3) | (ts->bit_buf[bi + 5] << 2) |
                            (ts->bit_buf[bi + 6] << 1) |  ts->bit_buf[bi + 7]);
                        ts_feed_locked_byte(ts, bv);
                        if (!ts->locked) break;
                    }
                    if (ts->locked) {
                        size_t tail = rem - full_bytes * 8;
                        memmove(ts->bit_buf, &ts->bit_buf[(size_t)best_off + full_bytes * 8], tail);
                        ts->bit_len = tail;
                    }
                } else {
                    size_t drop = 204 * 8 * 8;
                    memmove(ts->bit_buf, &ts->bit_buf[drop], ts->bit_len - drop);
                    ts->bit_len -= drop;
                }
            }
        } else {
            // Fast 8-bit direct pack when byte-aligned (99.9% of locked steady-state)
            while (ts->bit_len == 0 && i + 8 <= n_bits && ts->locked) {
                uint8_t bv = (uint8_t)(
                    (bits[i + 0] << 7) | (bits[i + 1] << 6) |
                    (bits[i + 2] << 5) | (bits[i + 3] << 4) |
                    (bits[i + 4] << 3) | (bits[i + 5] << 2) |
                    (bits[i + 6] << 1) |  bits[i + 7]);
                i += 8;
                ts_feed_locked_byte(ts, bv);
            }
            while (i < n_bits && ts->locked) {
                ts->bit_buf[ts->bit_len++] = bits[i++];
                if (ts->bit_len == 8) {
                    uint8_t bv = (uint8_t)(
                        (ts->bit_buf[0] << 7) | (ts->bit_buf[1] << 6) |
                        (ts->bit_buf[2] << 5) | (ts->bit_buf[3] << 4) |
                        (ts->bit_buf[4] << 3) | (ts->bit_buf[5] << 2) |
                        (ts->bit_buf[6] << 1) |  ts->bit_buf[7]);
                    ts->bit_len = 0;
                    ts_feed_locked_byte(ts, bv);
                    break; // return to fast aligned loop above
                }
            }
        }
    }
}

// ============================================================================
// Dual-Core Parallel Viterbi Worker Pool + Ordered Stage-2 TS Pipeline
// ============================================================================
// Both Cortex-A9 cores run NEON Viterbi in parallel on overlapped 32,768-pair
// chunks (96-pair pre-overlap + 64-pair post-lookahead = 0.49% overhead, 100%
// bit-exact continuity), while Stage-2 consumes completed slots strictly in
// sequence order for Forney + RS(204,188) + PRBS + UDP/HTTP streaming!
#define PIPE_SLOTS      64
#define NUM_VIT_WORKERS 2
#define CHUNK_PAIRS     16384
#define SLOT_IN_PAIRS   (VIT_PRE + CHUNK_PAIRS + VIT_POST)

enum { SLOT_FREE = 0, SLOT_PENDING = 1, SLOT_WORKING = 2, SLOT_DONE = 3 };

typedef struct {
    int      state;
    int8_t   soft_xy[SLOT_IN_PAIRS * 2];
    size_t   pre_len;
    size_t   payload_len;
    size_t   post_len;
    uint8_t  bits[CHUNK_PAIRS];
    size_t   n_bits;
    int      fec_rate_23; // 0 = Rate 1/2 (no puncturing), 1 = Rate 2/3 (odd-pair X punctured)
    uint32_t pv_err;      // Pre-Viterbi hard-decision mismatches for this chunk
    uint32_t pv_bits;     // Pre-Viterbi transmitted coded bits compared for this chunk
    int      reset_sync;  // 1 = new file loop iteration (reset deframer)
} PipeSlot;

typedef struct {
    pthread_mutex_t mtx;
    pthread_cond_t  can_submit;
    pthread_cond_t  can_work;
    pthread_cond_t  can_consume;
    PipeSlot        slots[PIPE_SLOTS];
    uint64_t        next_submit;   // Monotonic sequence of next slot to fill
    uint64_t        next_work;     // Monotonic sequence of next pending slot for workers
    uint64_t        next_consume;  // Monotonic sequence of next slot for Stage-2
    int             eof;

    TsPipeline*     ts;
    int             web_port;
    double          t_vit_cpu_total;
    double          t_acs_total;       // Viterbi decode proper
    double          t_ber_total;       // pre-Viterbi BER estimate
    double          t_stage2_total;
    double          t_start;
    uint64_t        pairs_processed_hint;
    int             max_slots_used;
    uint64_t        full_stalls;
} DualCorePipe;

static void pipe_init(DualCorePipe* q, TsPipeline* ts, int web_port, double t_start) {
    memset(q, 0, sizeof(*q));
    pthread_mutex_init(&q->mtx, NULL);
    pthread_cond_init(&q->can_submit, NULL);
    pthread_cond_init(&q->can_work, NULL);
    pthread_cond_init(&q->can_consume, NULL);
    q->ts = ts;
    q->web_port = web_port;
    q->t_start = t_start;
}

static void pipe_destroy(DualCorePipe* q) {
    pthread_mutex_destroy(&q->mtx);
    pthread_cond_destroy(&q->can_submit);
    pthread_cond_destroy(&q->can_work);
    pthread_cond_destroy(&q->can_consume);
}

// ----------------------------------------------------------------------------
// Live pre-Viterbi bit error rate: re-encode each decoded chunk (K=7, G1=171, G2=133 octal,
// same register layout as the decoder tables: newest input at bit 6) and compare with the
// hard decisions of the soft input (a coded 1 is a negative soft value). Only inserted
// Rate-2/3 X2 puncture erasures (odd payload pair index k) and the first 6 bits of a chunk
// (encoder warm-up) are skipped. Committed in ordered Stage-2 only while TS is locked.
// ----------------------------------------------------------------------------
static pthread_mutex_t g_pv_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_pv_err = 0, g_pv_bits = 0;      // running totals (status computes windows)
static uint64_t g_pv_gen = 0;

static void pv_ber_chunk(const int8_t* soft_xy, size_t pre_len, const uint8_t* bits, size_t n,
                         int fec_rate_23, uint32_t* out_err, uint32_t* out_bits) {
    *out_err = 0;
    *out_bits = 0;
    if (n < 16) return;
    uint32_t err = 0, cmp = 0;
    uint8_t state = 0;
    for (size_t k = 0; k < n; ++k) {
        uint8_t reg = (uint8_t)(((bits[k] & 1) << 6) | state);
        state = (uint8_t)(reg >> 1);
        if (k < 6) continue;
        uint8_t ox = parity7(reg & 0x79), oy = parity7(reg & 0x5B);
        int8_t sx = soft_xy[2 * (pre_len + k)], sy = soft_xy[2 * (pre_len + k) + 1];
        if (!fec_rate_23 || (k & 1U) == 0U) { cmp++; err += (uint32_t)((sx < 0) != ox); }
        cmp++; err += (uint32_t)((sy < 0) != oy);
    }
    *out_err = err;
    *out_bits = cmp;
}

static void* vit_worker_fn(void* arg) {
    DualCorePipe* q = (DualCorePipe*)arg;
    ViterbiWorkspace* ws = NULL;
    if (posix_memalign((void**)&ws, 64, sizeof(ViterbiWorkspace)) != 0 || !ws) {
        return NULL;
    }

    for (;;) {
        pthread_mutex_lock(&q->mtx);
        while (q->next_work == q->next_submit && !q->eof) {
            pthread_cond_wait(&q->can_work, &q->mtx);
        }
        if (q->next_work == q->next_submit && q->eof) {
            pthread_mutex_unlock(&q->mtx);
            break;
        }
        uint64_t seq = q->next_work++;
        PipeSlot* s = &q->slots[seq % PIPE_SLOTS];
        s->state = SLOT_WORKING;
        pthread_mutex_unlock(&q->mtx);

        double t0 = now_sec();
        s->n_bits = vit_decode_chunk(ws, s->soft_xy, s->pre_len, s->payload_len, s->post_len, s->bits);
        double ta = now_sec();
        // The BER estimate re-encodes every decoded bit in a scalar loop: sample 1 chunk in g_pv_every
        s->pv_err = 0;
        s->pv_bits = 0;
        if (g_pv_every <= 1 || (seq % (uint64_t)g_pv_every) == 0)
            pv_ber_chunk(s->soft_xy, s->pre_len, s->bits, s->n_bits, s->fec_rate_23, &s->pv_err, &s->pv_bits);
        double t1 = now_sec();

        pthread_mutex_lock(&q->mtx);
        q->t_vit_cpu_total += (t1 - t0);
        q->t_acs_total += (ta - t0);
        q->t_ber_total += (t1 - ta);
        s->state = SLOT_DONE;
        if (seq == q->next_consume) {
            pthread_cond_signal(&q->can_consume);
        }
        pthread_mutex_unlock(&q->mtx);
    }

    free(ws);
    return NULL;
}

// Receiver housekeeping shared by the decoder paths and rx_housekeeping_fn (1 Hz)
static pthread_mutex_t g_perf_file_mtx = PTHREAD_MUTEX_INITIALIZER;
static volatile double   g_perf_last_write   = 0.0;  // now_sec() of the last /tmp/dvbt_rx_perf.json write
static volatile double   g_rx_last_stats     = 0.0;  // last time a decoder path published stats (data flowing)
static volatile uint64_t g_adc_dma_ovf       = 0;    // 1 s intervals in which the ADC DMA overflow latch was set
static volatile int      g_adc_ovf_ok        = 0;    // axi_ad9361 REG_DMA_STATUS readable on this board
static volatile int      g_rx_fill_pct10     = -1;   // IIO RX DMA ring fill in 0.1 %, -1 = unknown
static volatile uint32_t g_rx_dma_ring_bytes = 0;    // num_blocks * block_size of the open RX DMA ring

// 1 Hz receiver stats for the TX daemon's /api/perf (board "task manager"). Written to tmpfs and renamed into
// place so a reader never sees a partial file; read locally, so it works with access control enabled.
static void rx_write_perf_file(int ts_locked, uint64_t okp, uint64_t badp, uint64_t rsf, double ts_mbps, double fec_mbps,
                               double vit_mbps, double st2_mbps, int p_used, int p_max, uint64_t p_st,
                               double proc_cpu, long rss_kb) {
    static uint64_t e_last = 0, n_last = 0;
    pthread_mutex_lock(&g_perf_file_mtx);   // decoder path and housekeeping thread both write
    pthread_mutex_lock(&g_pv_mtx);
    uint64_t e = g_pv_err, nb = g_pv_bits;
    double cpu_tot = g_cpu_pct_total, cpu_main = g_cpu_pct_main;
    double cpu_acs = g_cpu_pct_acs, cpu_ber = g_cpu_pct_ber, cpu_st2 = g_cpu_pct_stage2;
    pthread_mutex_unlock(&g_pv_mtx);
    uint64_t de = e - e_last, dn = nb - n_last;
    e_last = e; n_last = nb;
    double ber = (ts_locked && dn >= 10000) ? (double)de / (double)dn : -1.0;
    double snr = -99.0;
    if (ber > 1e-7 && ber < 0.45) {
        double lo = -10.0, hi = 30.0;
        for (int it = 0; it < 40; ++it) {
            double mid = 0.5 * (lo + hi);
            if (0.5 * erfc(sqrt(pow(10.0, mid / 10.0)) / sqrt(2.0)) > ber) lo = mid; else hi = mid;
        }
        snr = 0.5 * (lo + hi);
    }
    // Tuning / AGC from the 1 Hz sysfs cache (the same values /api/status reports)
    long long freq_hz = g_cached_freq_hz;
    long bw_hz = g_cached_bw_hz, fs_hz = g_cached_fs_hz;
    double gain_db = g_cached_gain_db, rssi_db = 0.0;
    char gmode[32] = "";
    int net_lock = 0;
    sysfs_cache_get(&g_web, &freq_hz, &bw_hz, &fs_hz, gmode, sizeof(gmode), &gain_db, &rssi_db, &net_lock, NULL);
    // Raw PL counters for /api/perf "fpga" (the TX daemon's sampler turns them into rates)
    unsigned fsym = 0, fwords = 0;
    int fdec = 1, have_f = 0, hwfec = 0;   // fdec: samples of the AD9363 per modem sample
    if (g_web.fpga && g_web.fpga->regs) {
        fsym = g_web.fpga->regs[REG_SYM_COUNT];
        fwords = g_web.fpga->regs[REG_DMA_WORDS];   // soft-bit words, or 47 TS words/packet in HW FEC mode
        fdec = dvbt_cic_ratio(dvbt_cic_have(rx_bw_from_filter(bw_hz), g_rx_narrow, g_rx_cic_low), g_web.fpga->decim3);
        hwfec = g_web.fpga->hw_fec_en ? 1 : 0;
        have_f = 1;
    }
    pthread_mutex_lock(&g_web.stats_lock);
    int gi_s = g_web.gi_sel;
    pthread_mutex_unlock(&g_web.stats_lock);
    // Optional fields: only what this board can actually measure
    char extra[96] = "";
    int xp = 0;
    if (g_adc_ovf_ok)
        xp += snprintf(extra + xp, sizeof(extra) - (size_t)xp, "\"dma_overflows\":%llu,",
                       (unsigned long long)g_adc_dma_ovf);
    if (g_rx_fill_pct10 >= 0 && xp < (int)sizeof(extra))
        xp += snprintf(extra + xp, sizeof(extra) - (size_t)xp, "\"dma_fill_pct\":%.1f,", g_rx_fill_pct10 / 10.0);
    char j[1400];
    int n = snprintf(j, sizeof(j),
                     "{%s\"ts_locked\":%s,\"hw_fec\":%s,\"freq_hz\":%lld,\"bw_hz\":%ld,\"fs_hz\":%ld,\"gi_sel\":%d,"
                     "\"fpga_present\":%d,\"fpga_decim\":%d,\"fpga_sym_count\":%u,\"fpga_dma_words\":%u,\"gain_db\":%.1f,\"rssi_db\":%.2f,"
                     "\"rf_port\":%d,\"fec_rate\":\"%s\",\"ok_pkts\":%llu,"
                     "\"bad_pkts\":%llu,\"rs_fixes\":%llu,\"ts_mbps\":%.3f,\"fec_mbps\":%.3f,\"vit_mbps\":%.2f,"
                     "\"stage2_mbps\":%.2f,\"pipe_used\":%d,\"pipe_max\":%d,\"pipe_cap\":%d,\"pipe_stalls\":%llu,"
                     "\"pre_vit_ber\":%.3e,\"snr_est_db\":%.1f,\"proc_cpu_pct\":%.1f,\"rss_kb\":%ld,"
                     "\"cpu\":{\"total_pct\":%.0f,\"main_pct\":%.0f,\"viterbi_pct\":%.0f,\"ber_pct\":%.0f,"
                     "\"stage2_pct\":%.0f,\"ber_every\":%d}}\n",
                     extra, ts_locked ? "true" : "false", hwfec ? "true" : "false", freq_hz, bw_hz, fs_hz, gi_s, have_f, fdec, fsym, fwords,
                     gain_db, rssi_db, g_rf_port == 2 ? 2 : 1,
                     fec_rate_text(), (unsigned long long)okp, (unsigned long long)badp,
                     (unsigned long long)rsf, ts_mbps, fec_mbps, vit_mbps, st2_mbps, p_used, p_max, PIPE_SLOTS,
                     (unsigned long long)p_st, ber, snr, proc_cpu, rss_kb, cpu_tot, cpu_main,
                     cpu_acs, cpu_ber, cpu_st2, g_pv_every);
    if (n > 0 && n < (int)sizeof(j)) {
        FILE* f = fopen("/tmp/.dvbt_rx_perf.tmp", "w");
        if (f) {
            size_t w = fwrite(j, 1, (size_t)n, f);
            fclose(f);
            if (w == (size_t)n) (void)rename("/tmp/.dvbt_rx_perf.tmp", "/tmp/dvbt_rx_perf.json");
        }
    }
    g_perf_last_write = now_sec();
    pthread_mutex_unlock(&g_perf_file_mtx);
}

// axi_ad9361 ADC common registers (cf-ad9361-lpc): REG_DMA_STATUS (0x88) bit 2 = DMA overflow, sticky, W1C
#define AD9361_ADC_BASE      0x79020000U
#define AD9361_REG_DMA_STAT  (0x88U / 4U)
#define AD9361_DMA_OVF_BIT   0x4U

// 1 Hz housekeeping that runs whether or not data is flowing:
//  - no decoder stats for 1.5 s (no signal / no DMA data): report unlocked with zero rates instead of the
//    last "locked" state, and keep /tmp/dvbt_rx_perf.json fresh so /api/perf never shows a stale receiver;
//  - count ADC DMA overflows from the hardware latch (cleared at start, then once per interval it is set);
//  - IIO RX ring fill from the buffer's data_available.
static void* rx_housekeeping_fn(void* arg) {
    (void)arg;
    volatile uint32_t* adc = NULL;
    int mfd = open("/dev/mem", O_RDWR | O_SYNC);
    if (mfd >= 0) {
        void* p = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, AD9361_ADC_BASE);
        if (p != MAP_FAILED) {
            uint32_t ver = ((volatile uint32_t*)p)[0];     // ADC common VERSION, e.g. 0x000A0300 (10.3)
            if (ver != 0U && ver != 0xFFFFFFFFU && (ver >> 16) >= 8U && (ver >> 16) <= 20U) {
                adc = (volatile uint32_t*)p;
                adc[AD9361_REG_DMA_STAT] = AD9361_DMA_OVF_BIT;   // drop the overflow latched before we started
                g_adc_ovf_ok = 1;
            } else {
                munmap(p, 0x1000);
            }
        }
        close(mfd);
    }
    char da_path[96] = "";
    for (int i = 0; i < 16 && !da_path[0]; ++i) {
        char np[96], nm[64] = "";
        snprintf(np, sizeof(np), "/sys/bus/iio/devices/iio:device%d/name", i);
        FILE* nf = fopen(np, "r");
        if (!nf) continue;
        if (fgets(nm, sizeof(nm), nf) && strncmp(nm, "cf-ad9361-lpc", 13) == 0)
            snprintf(da_path, sizeof(da_path), "/sys/bus/iio/devices/iio:device%d/buffer/data_available", i);
        fclose(nf);
    }
    struct rusage ru0;
    getrusage(RUSAGE_SELF, &ru0);
    double last_ru = (double)ru0.ru_utime.tv_sec + ru0.ru_utime.tv_usec * 1e-6 + (double)ru0.ru_stime.tv_sec + ru0.ru_stime.tv_usec * 1e-6;
    double last_t = now_sec();
    while (!g_stop) {
        for (int slp = 0; slp < 10 && !g_stop; ++slp) {
            struct timespec sl = {0, 100000000L}; // 100 ms steps for responsive shutdown join
            nanosleep(&sl, NULL);
        }
        if (g_stop) break;
        if (adc && (adc[AD9361_REG_DMA_STAT] & AD9361_DMA_OVF_BIT)) {
            g_adc_dma_ovf = g_adc_dma_ovf + 1;
            adc[AD9361_REG_DMA_STAT] = AD9361_DMA_OVF_BIT;
        }
        if (da_path[0] && g_rx_dma_ring_bytes > 0U) {
            FILE* df = fopen(da_path, "r");
            long avail = -1;
            if (df) {
                if (fscanf(df, "%ld", &avail) != 1) avail = -1;
                fclose(df);
            }
            if (avail >= 0) {
                long pct10 = (long)((double)avail * 1000.0 / (double)g_rx_dma_ring_bytes + 0.5);
                g_rx_fill_pct10 = (int)(pct10 > 1000 ? 1000 : pct10);
            }
        }
        double now = now_sec();
        rx_tune_flush(0);
        spec_rx_state();
        int idle = (now - g_rx_last_stats) > 1.5 * g_rx_stretch;
        uint64_t okp = 0, badp = 0, rsf = 0;
        pthread_mutex_lock(&g_web.stats_lock);
        if (idle) {
            g_web.ts_locked = 0;
            g_web.ts_mbps = 0.0;
            g_web.fec_mbps = 0.0;
            g_web.vit_mbps = 0.0;
            g_web.stage2_mbps = 0.0;
        }
        okp = g_web.ok_pkts; badp = g_web.bad_pkts; rsf = g_web.rs_fixes;
        pthread_mutex_unlock(&g_web.stats_lock);
        struct rusage ru;
        getrusage(RUSAGE_SELF, &ru);
        double rs = (double)ru.ru_utime.tv_sec + ru.ru_utime.tv_usec * 1e-6 + (double)ru.ru_stime.tv_sec + ru.ru_stime.tv_usec * 1e-6;
        double cpu = (now - last_t > 1e-3) ? (rs - last_ru) / (now - last_t) * 100.0 : 0.0;
        last_ru = rs; last_t = now;
        if (idle && (now - g_perf_last_write) > 1.2)
            rx_write_perf_file(0, okp, badp, rsf, 0.0, 0.0, 0.0, 0.0, 0, 0, 0, cpu, ru.ru_maxrss);
    }
    if (adc) munmap((void*)adc, 0x1000);
    rx_tune_flush(1);
    rx_gain_free();
    return NULL;
}

static void* stage2_thread_fn(void* arg) {
    DualCorePipe* q = (DualCorePipe*)arg;
    TsPipeline* ts = q->ts;
    double t_last_log = now_sec();
    uint64_t last_ok_pkts = 0;
    uint64_t last_pairs_hint = 0;
    double last_vit_cpu = 0.0;
    double last_st2_cpu = 0.0;
    struct rusage ru_prev;
    getrusage(RUSAGE_SELF, &ru_prev);
    double last_ru_sec = (double)ru_prev.ru_utime.tv_sec + (double)ru_prev.ru_utime.tv_usec * 1e-6
                       + (double)ru_prev.ru_stime.tv_sec + (double)ru_prev.ru_stime.tv_usec * 1e-6;
    double t_gi_stall_start = 0.0;
    double t_last_reacq = 0.0;
    double l_acs = 0.0, l_ber = 0.0, l_st2 = 0.0, l_main = 0.0, l_proc = proc_cpu_s();
    double t_last_perf = 0.0;

    for (;;) {
        pthread_mutex_lock(&q->mtx);
        for (;;) {
            if (q->next_consume < q->next_submit &&
                q->slots[q->next_consume % PIPE_SLOTS].state == SLOT_DONE) {
                break;
            }
            if (q->eof && q->next_consume == q->next_submit) {
                pthread_mutex_unlock(&q->mtx);
                return NULL;
            }
            pthread_cond_wait(&q->can_consume, &q->mtx);
        }
        uint64_t seq = q->next_consume;
        PipeSlot* s = &q->slots[seq % PIPE_SLOTS];
        size_t nb = s->n_bits;
        int do_reset = s->reset_sync;
        uint64_t pairs_hint = q->pairs_processed_hint;
        pthread_mutex_unlock(&q->mtx);

        double t0 = now_sec();
        int was_locked = ts->locked;
        if (do_reset) {
            ts->locked = 0;
            ts->bit_len = 0;
        }
        if (nb > 0) ts_feed_bits(ts, s->bits, nb);
        if (ts->locked && s->pv_bits > 0) {
            pthread_mutex_lock(&g_pv_mtx);
            g_pv_err += s->pv_err;
            g_pv_bits += s->pv_bits;
            pthread_mutex_unlock(&g_pv_mtx);
        } else if (do_reset || (was_locked && !ts->locked)) {
            pthread_mutex_lock(&g_pv_mtx);
            g_pv_gen++;
            pthread_mutex_unlock(&g_pv_mtx);
        }
        double t1 = now_sec();
        q->t_stage2_total += (t1 - t0);

        if (t1 - t_last_log >= 0.5) {
            double dt = t1 - t_last_log;
            uint64_t ok_delta = ts->ok_pkts - last_ok_pkts;
            uint64_t pairs_delta = pairs_hint - last_pairs_hint;
            double ts_mbps = (double)ok_delta * 188.0 * 8.0 / dt / 1e6;
            double fec_mbps = (double)pairs_delta / dt / 1e6;
            {
                pthread_mutex_lock(&q->mtx);
                double c_acs = q->t_acs_total, c_ber = q->t_ber_total;
                pthread_mutex_unlock(&q->mtx);
                double c_st2 = q->t_stage2_total, c_proc = proc_cpu_s();
                pthread_mutex_lock(&g_pv_mtx);
                double c_main = g_cpu_main_s;
                g_cpu_pct_acs    = 100.0 * (c_acs - l_acs) / dt;
                g_cpu_pct_ber    = 100.0 * (c_ber - l_ber) / dt;
                g_cpu_pct_stage2 = 100.0 * (c_st2 - l_st2) / dt;
                g_cpu_pct_main   = 100.0 * (c_main - l_main) / dt;
                g_cpu_pct_total  = 100.0 * (c_proc - l_proc) / dt;
                pthread_mutex_unlock(&g_pv_mtx);
                l_acs = c_acs; l_ber = c_ber; l_st2 = c_st2; l_main = c_main; l_proc = c_proc;
            }
            last_ok_pkts = ts->ok_pkts;
            last_pairs_hint = pairs_hint;
            t_last_log = t1;

            pthread_mutex_lock(&q->mtx);
            double vit_now = q->t_vit_cpu_total;
            int p_used = (int)(q->next_submit - q->next_consume);
            int p_max  = q->max_slots_used;
            uint64_t p_st = q->full_stalls;
            pthread_mutex_unlock(&q->mtx);

            double dvit = vit_now - last_vit_cpu;
            double dst2 = q->t_stage2_total - last_st2_cpu;
            last_vit_cpu = vit_now;
            last_st2_cpu = q->t_stage2_total;
            double vit_mbps = (dvit > 1e-6) ? ((double)pairs_delta / dvit / 1e6) : 0.0;
            double st2_mbps = (dst2 > 1e-6) ? ((double)pairs_delta / dst2 / 1e6) : 0.0;

            struct rusage ru_now;
            getrusage(RUSAGE_SELF, &ru_now);
            double ru_sec = (double)ru_now.ru_utime.tv_sec + (double)ru_now.ru_utime.tv_usec * 1e-6
                          + (double)ru_now.ru_stime.tv_sec + (double)ru_now.ru_stime.tv_usec * 1e-6;
            double proc_cpu_pct = (dt > 1e-6) ? ((ru_sec - last_ru_sec) / dt * 100.0) : 0.0;
            last_ru_sec = ru_sec;

            if (t1 - t_last_perf >= 0.95) {
                t_last_perf = t1;
                rx_write_perf_file(ts->locked, ts->ok_pkts, ts->bad_pkts, ts->rs_bytes, ts_mbps, fec_mbps, vit_mbps,
                                   st2_mbps, p_used, p_max, p_st, proc_cpu_pct, ru_now.ru_maxrss);
            }
            pthread_mutex_lock(&g_web.stats_lock);
            g_web.ts_locked        = ts->locked;
            if (ts->locked) g_rx_last_stats = now_sec();
            g_web.ok_pkts          = ts->ok_pkts;
            g_web.bad_pkts         = ts->bad_pkts;
            g_web.rs_fixes         = ts->rs_bytes;
            g_web.ts_mbps          = ts_mbps;
            g_web.fec_mbps         = fec_mbps;
            g_web.pipe_slots_used  = p_used;
            g_web.pipe_slots_max   = p_max;
            g_web.pipe_slots_cap   = PIPE_SLOTS;
            g_web.pipe_full_stalls = p_st;
            g_web.vit_mbps         = vit_mbps;
            g_web.stage2_mbps      = st2_mbps;
            g_web.proc_cpu_pct     = proc_cpu_pct;
            g_web.rss_kb           = ru_now.ru_maxrss;
            FpgaCtrl* fp           = g_web.fpga;
            pthread_mutex_unlock(&g_web.stats_lock);

            if (q->web_port > 0 && fp && fp->regs) {
                tps_poll(fp, (int)((fp->regs[REG_STATUS] >> 1) & 1U), t1);
                int tps_gi = -1;
                if (tps_auto_apply(fp, ts->locked, &tps_gi, t1) && tps_gi >= 0) {
                    pthread_mutex_lock(&g_web.stats_lock);
                    g_web.gi_sel = tps_gi;
                    pthread_mutex_unlock(&g_web.stats_lock);
                }
            }
            if (q->web_port > 0) {

                // RX re-lock watchdog: if FPGA GI is locked for >= 3.0 s with zero
                // decodable TS packets (e.g. scattered-pilot phase slip), force clean
                // RX LO park & restore so pilot_eq re-acquires automatically.
                if (fp && fp->regs) {
                    int gi_l = (int)(fp->regs[REG_STATUS] & 1U);
                    if (gi_l && ok_delta == 0 && !tps_unsupported_now(t1)) {
                        if (t_gi_stall_start == 0.0) t_gi_stall_start = t1;
                        if ((t1 - t_gi_stall_start) >= 3.0 * g_rx_stretch && (t1 - t_last_reacq) >= 4.0 * g_rx_stretch) {
                            rx_wd_log(fp, "TS", ts->bad_pkts);
                            rx_wd_park(fp);
                            fpga_restart_core(fp);
                            t_last_reacq = t1;
                            t_gi_stall_start = 0.0;
                        }
                    } else {
                        t_gi_stall_start = 0.0;
                    }
                }
            }
        }

        pthread_mutex_lock(&q->mtx);
        s->state = SLOT_FREE;
        q->next_consume++;
        pthread_cond_signal(&q->can_submit);
        pthread_mutex_unlock(&q->mtx);
    }
}

// Unified RX soft-bit input: supports either direct zero-copy FPGA IIO MMAP DMA (-D)
// or stdin/file FILE* (-i <path|->) with zero overhead on the hot path.
typedef struct {
    FILE*          fin;
    int            use_dma;
    IioDma         dma;
    uint32_t       cur_id;
    const uint8_t* cur_ptr;
    uint32_t       cur_len;
    uint32_t       cur_pos;
    int            has_blk;
} RxInput;

static void rx_input_close(RxInput* in) {
    if (!in) return;
    if (in->use_dma) {
        if (in->has_blk) {
            (void)iio_dma_rx_release(&in->dma, in->cur_id);
            in->has_blk = 0;
        }
        iio_dma_close(&in->dma);
        in->use_dma = 0;
    } else if (in->fin && in->fin != stdin) {
        fclose(in->fin);
        in->fin = NULL;
    }
}

static size_t rx_input_read_bytes(RxInput* in, uint8_t* dst, size_t nbytes) {
    if (!in->use_dma) {
        return fread(dst, 1, nbytes, in->fin);
    }
    size_t got = 0;
    while (got < nbytes && !g_stop) {
        if (!in->has_blk || in->cur_pos >= in->cur_len) {
            if (in->has_blk) {
                (void)iio_dma_rx_release(&in->dma, in->cur_id);
                in->has_blk = 0;
            }
            const void* ptr = NULL;
            int rc = iio_dma_rx_acquire(&in->dma, &in->cur_id, &ptr, &in->cur_len, 250);
            if (rc == 1) continue; // 250 ms timeout (e.g. unlocked RX) — re-check g_stop
            if (rc < 0) {
                if (g_stop) break;
                // Transient DMA error: brief pause and retry acquire
                struct timespec sl = {0, 20000000L};
                nanosleep(&sl, NULL);
                continue;
            }
            in->cur_ptr = (const uint8_t*)ptr;
            in->cur_pos = 0;
            in->has_blk = 1;
        }
        size_t avail = (size_t)(in->cur_len - in->cur_pos);
        size_t take = (nbytes - got < avail) ? (nbytes - got) : avail;
        memcpy(dst + got, in->cur_ptr + in->cur_pos, take);
        in->cur_pos += (uint32_t)take;
        got += take;
    }
    return got;
}

// Read up to max_pairs mother rate-1/2 (X, Y) soft pairs from RxInput.
// In rate-2/3 mode (ETSI EN 300 744 Table 4: X1=1,Y1=1, X2=0,Y2=1), reads groups of
// 3 coded bytes [c0,c1,c2] and depunctures them into 2 pairs [(c0,c1), (0,c2)].
// If shift_phase is set (while TS is unlocked), skips 1 input byte to try the next
// puncture alignment (0 -> 1 -> 2).
// ----------------------------------------------------------------------------
// Adaptive soft-bit gain ahead of the 3-bit Viterbi quantizer
// ----------------------------------------------------------------------------
// The Viterbi keeps 3 bits of each int8 soft value ((x ^ 0x80) >> 5: 8 levels, 32 counts
// each). The FPGA's power-of-2 AGC leaves soft bits near threshold at a mean |x| of ~50..80,
// so only the middle levels get used. Scaling them up (with saturation) so the mean |x|
// sits near g_soft_target uses all 8 levels: on near-threshold captures this took
// uncorrectable packets to 0 and cut RS corrections ~4-8x. Never attenuates (gain >= 1).
static volatile int g_soft_target = 140;   // -A <n>; 0 = off
static double g_soft_mean_ema = 0.0;
static volatile int g_soft_gain_q3 = 8;    // current gain x8 (8 = x1.0)
static int g_soft_lut_q3 = -1;
static int8_t g_soft_lut[256];

static void soft_gain_apply(int8_t* p, size_t n) {
    if (n == 0) return;
    int target = g_soft_target;
    if (target <= 0) {
        pthread_mutex_lock(&g_soft_mtx);
        g_soft_gain_q3 = 8;
        pthread_mutex_unlock(&g_soft_mtx);
        return;
    }
    uint64_t acc = 0;
    for (size_t i = 0; i < n; ++i) acc += (uint64_t)(p[i] < 0 ? -(int)p[i] : (int)p[i]);
    double m = (double)acc / (double)n;
    pthread_mutex_lock(&g_soft_mtx);
    double ema = (g_soft_mean_ema <= 0.0) ? m : (0.9 * g_soft_mean_ema + 0.1 * m);
    g_soft_mean_ema = ema;
    int gq = (ema > 0.5) ? (int)(8.0 * (double)target / ema + 0.5) : 32;
    if (gq < 8) gq = 8;
    if (gq > 32) gq = 32;
    g_soft_gain_q3 = gq;
    pthread_mutex_unlock(&g_soft_mtx);
    if (gq == 8) return;
    if (gq != g_soft_lut_q3) {
        for (int v = -128; v <= 127; ++v) {
            int y = (v * gq + (v >= 0 ? 4 : -4)) / 8;
            if (y > 127) y = 127;
            if (y < -127) y = -127;
            g_soft_lut[(uint8_t)(int8_t)v] = (int8_t)y;
        }
        g_soft_lut_q3 = gq;
    }
    for (size_t i = 0; i < n; ++i) p[i] = g_soft_lut[(uint8_t)p[i]];
}

// Soft values consumed from the input since it was opened. The FPGA emits whole OFDM symbols (3024 QPSK soft
// values, even), so rate-1/2 (X,Y) pairs start at even offsets. Each rate-2/3 puncture-phase shift drops one value
// and a full 2/3 search cycle shifts twice, so without realigning, a later switch to rate 1/2 at an odd offset read
// (Y,X') pairs and never locked ("GI locked, 0 TS packets" at 1/2 after a 2/3 lock with puncture phase 1).
static uint64_t g_soft_off = 0;

static size_t read_soft_pairs(RxInput* in, int8_t* dst_xy, size_t max_pairs, int fec_rate_23, int shift_phase) {
    if (!fec_rate_23) {
        if (g_soft_off & 1U) {               // realign rate-1/2 pairs to the symbol grid
            uint8_t dummy = 0;
            if (rx_input_read_bytes(in, &dummy, 1) != 1) return 0;
            g_soft_off++;
        }
        size_t nb = rx_input_read_bytes(in, (uint8_t*)dst_xy, max_pairs * 2);
        g_soft_off += nb;
        soft_gain_apply(dst_xy, nb);
        return nb / 2;
    }
    if (shift_phase) {
        uint8_t dummy = 0;
        if (rx_input_read_bytes(in, &dummy, 1) != 1) return 0;
        g_soft_off++;
    }
    size_t max_groups = max_pairs / 2;
    int8_t raw[3 * (CHUNK_PAIRS / 2)];
    if (max_groups > CHUNK_PAIRS / 2) max_groups = CHUNK_PAIRS / 2;
    size_t nb = rx_input_read_bytes(in, (uint8_t*)raw, max_groups * 3);
    g_soft_off += nb;
    soft_gain_apply(raw, nb);
    size_t got = nb / 3;
    for (size_t g = 0; g < got; ++g) {
        dst_xy[4 * g + 0] = raw[3 * g + 0];
        dst_xy[4 * g + 1] = raw[3 * g + 1];
        dst_xy[4 * g + 2] = 0; // Punctured X2 erasure
        dst_xy[4 * g + 3] = raw[3 * g + 2];
    }
    return got * 2;
}

// ============================================================================
// Automatic reception, the receive loop's part (dvbt_auto.h)
// ============================================================================
static double rx_auto_t2_max(const FpgaCtrl* f) { return f->t2_ok ? 6.1 : 0.0; }
// Tune to what is to be tried now. With g_auto_mtx
static void rx_auto_tune(double now) {
    const auto_try_t c = auto_cur(&g_auto);
    const double bw = rx_bw_nearest(c.bw_mhz);
    // -2: the transmitter came on the air at another sample clock. The try passes without a lock, the search goes on
    const int rc = rx_channel_set(&g_web, c.t2, bw, 0);
    fprintf(stderr, "[auto] t=%.3f: trying %s, %.3g MHz%s\n", now, c.t2 ? "DVB-T2" : "DVB-T", bw, rc ? ": the radio did not take it" : "");
}
// Every 50 ms. ts: packets arrive; sure: the standard is right, it only needs more time
static void rx_auto_tick(int ts, int sure, double now) {
    if (!g_auto_ok || pthread_mutex_trylock(&g_auto_mtx) != 0) return;    // a request is tuning: the next time
    const int was = g_auto.state;
    if (was == AUTO_TRY || was == AUTO_LOCK) {
        const int what = auto_poll(&g_auto, ts, sure, now);
        if (what == AUTO_TUNE) rx_auto_tune(now);
        if (was != g_auto.state) {
            const auto_try_t c = auto_cur(&g_auto);
            if (g_auto.state == AUTO_LOCK) {
                const double bw = rx_bw_nearest(c.bw_mhz);
                fprintf(stderr, "[auto] t=%.3f: receiving %s, %.3g MHz (%.2f s after it was tuned)\n", now, c.t2 ? "DVB-T2" : "DVB-T", bw, now - g_auto.t0);
                double saved;
                if (rx_std_load(&saved) != c.t2 || (c.t2 && !dvbt_bw_same(saved, bw))) rx_std_save(c.t2, bw);
                rx_tune_note(g_cached_freq_hz, bw, g_rf_port, g_cached_gmode, (int)g_cached_gain_db);
            } else {
                fprintf(stderr, "[auto] t=%.3f: %s, looking for a signal\n", now, was == AUTO_LOCK ? "signal lost" : "no lock");
            }
        }
        rx_auto_publish(NULL);
    }
    pthread_mutex_unlock(&g_auto_mtx);
}
// One look at the spectrum around the tuned frequency. The FPGA passes the samples on unchanged meanwhile.
static void rx_auto_scan(FpgaCtrl* f, RxInput* in, uint32_t restore_blk) {
    static det_fft_t fft;
    static det_work_t work;
    static unsigned n_look = 0;
    det_signal_t sig;
    int found = 0, have = 0;
    memset(&sig, 0, sizeof(sig));
    if (pthread_mutex_trylock(&g_auto_mtx) != 0) { usleep(20000); return; }
    if (g_auto.state != AUTO_SCAN) { pthread_mutex_unlock(&g_auto_mtx); return; }
    // At the clock of the 2 and 6 MHz channels, 7 and 8 MHz do not fit in: every fourth look is at theirs.
    // What the look before has seen is looked at again in the same way.
    double bw = (g_auto.seen_mhz > 6.5 || (g_auto.seen_mhz <= 0.0 && ++n_look % 4 == 0)) ? 8.0 : 6.0;
    if (rx_clock_blocked(rx_bw_clock_hz(bw, 0))) bw = 6.0;
    const int retune = !dvbt_bw_same(rx_bw_from_filter(g_cached_bw_hz), bw);
    int rc = 0;
    pthread_mutex_lock(&g_rx_lo_mtx);
    if (retune) rc = ad9361_configure(0.0, bw, 0, NULL, 0);
    if (rc >= -1) f->decim3 = rx_bw_decim3(bw);     // the clock was set; written with the next fpga_apply_ctrl
    pthread_mutex_unlock(&g_rx_lo_mtx);
    const long long freq = g_cached_freq_hz > 0 ? g_cached_freq_hz : 435000000LL;
    const int port = g_rf_port;
    const int seq = (int)g_cfg_seq;
    pthread_mutex_unlock(&g_auto_mtx);
    if (rc == 0 && in->use_dma) {
        // The transform takes time: not before the transmitter's threads
        struct sched_param was_sp, sp;
        const int was_pol = sched_getscheduler(0);
        memset(&sp, 0, sizeof(sp));
        const int low = sched_getparam(0, &was_sp) == 0 && sched_setscheduler(0, SCHED_OTHER, &sp) == 0;
        iio_dma_close(&in->dma);
        in->use_dma = 0;
        f->regs[REG_CTRL] = 0U;
        det_fft_begin(&fft);
        if (iio_dma_open_ch(&in->dma, "cf-ad9361-lpc", 0, 4U * 4U * DET_N, 4, port == 2 ? 2 : 0) == 0) {
            const double t0 = now_sec();
            const double settle = retune ? 0.25 : 0.03;      // the gain
            while (!g_stop && fft.frames < 48 && now_sec() - t0 < 1.5 && (int)g_cfg_seq == seq) {
                const void* p = NULL;
                uint32_t id = 0, len = 0;
                if (iio_dma_rx_acquire(&in->dma, &id, &p, &len, 100) != 0) continue;
                if (now_sec() - t0 > settle)
                    for (uint32_t k = 0; k + 4U * DET_N <= len; k += 4U * DET_N) det_fft_add(&fft, (const short*)((const char*)p + k));
                (void)iio_dma_rx_release(&in->dma, id);
            }
            iio_dma_close(&in->dma);
            have = fft.frames >= 48;
        }
        if (have) {
            double list[DVBT_NARROW_N + sizeof(g_rx_bws) / sizeof(g_rx_bws[0])];
            int n = 0;
            for (size_t i = 0; i < DVBT_NARROW_N; ++i) if (rx_bw_narrow_ok(DVBT_NARROW[i].bw_mhz)) list[n++] = DVBT_NARROW[i].exact_mhz;
            for (size_t i = 0; i < sizeof(g_rx_bws) / sizeof(g_rx_bws[0]); ++i) list[n++] = g_rx_bws[i];
            char b[32];     // the transmitter may have taken the clock meanwhile
            const double fs = sysfs_read_str("in_voltage_sampling_frequency", b, sizeof(b)) == 0 ? strtod(b, NULL) : 0.0;
            if (fs > 1e6) found = det_find(&work, fft.pw, fs, fs * 0.98, RX_AFC_PPM * 1e-6 * (double)freq + 2e3, list, n, &sig);
        }
        if (iio_dma_open(&in->dma, "cf-ad9361-lpc", 0, restore_blk, 6) == 0) {
            in->use_dma = 1;
        } else {
            fprintf(stderr, "[auto] ERROR: cannot reopen the RX DMA (errno=%d)\n", errno);
            g_stop = 1;
        }
        if (low) (void)sched_setscheduler(0, was_pol, &was_sp);
    }
    pthread_mutex_lock(&g_auto_mtx);
    // a request may have tuned meanwhile: then this look is void
    if (have && g_auto.state == AUTO_SCAN && (int)g_cfg_seq == seq) {
        double b[2] = { found ? sig.bw_mhz[0] : 0.0, found ? sig.bw_mhz[1] : 0.0 };
        for (int i = 0; i < 2; ++i) if (b[i] > 0.0 && b[i] < 0.9) b[i] = rx_bw_narrow_name(b[i]);
        const double now = now_sec();
        if (auto_found(&g_auto, b, sig.centre_hz, rx_auto_t2_max(f), now) == AUTO_TUNE) {
            fprintf(stderr, "[auto] t=%.3f: signal %.1f kHz wide, %+.0f Hz off, %.1f dB: %.3g MHz\n", now, sig.width_hz / 1e3,
                    sig.centre_hz, sig.level_db, b[0]);
            // a narrow channel is searched from here; the offset of the last lock is better when it agrees
            if (b[0] < 0.9 && fabs(sig.centre_hz - g_rx_ppm * 1e-6 * (double)freq) > 1000.0) g_rx_ppm = sig.centre_hz / (double)freq * 1e6;
            rx_auto_tune(now);
        }
        rx_auto_publish(&sig);
    }
    if (g_rx_standard == 0 || g_auto.state != AUTO_SCAN) fpga_apply_ctrl(f, f->gi_sel, f->decim3);
    pthread_mutex_unlock(&g_auto_mtx);
    if (!found) usleep(150000);
}

// ============================================================================
// DVB-T2 reception (g_rx_standard == 1)
// ============================================================================
// The FPGA (CTRL[16]) sends one record of 1706 words per OFDM symbol; dvbt2_demod.h turns them into
// transport stream packets. This thread takes the records out of the DMA (pilot fit, L1); the FEC blocks
// of the complete frames are decoded in a thread of their own, so that the DMA is served meanwhile. When
// the decoder is slower than the signal whole frames are left out (frames_skipped). frames_broken counts
// frames with records missing: those were lost before this program saw them.
// The FPGA does not decode P1, so this loop searches: the guard interval while the guard interval
// correlator does not lock, then the whole carriers of frequency offset (T2_CFG) while L1 does not
// decode. Runs until the standard is set back to DVB-T (or the input file ends) and returns with the
// DMA and the core as they were.
#define T2_DMA_BLK    ((uint32_t)DVBT2_RXWORD_RECORD * 4U * 48U)   // 48 symbols a block: 327 kB, 15 ms at 6 MHz
#define T2_DMA_BLOCKS 8
#define T2_DEC_QUEUE  4       // frames (about 64 ms each) that may wait for the decoder
#define T2_DEC_NICE   5       // the decoder gives way to the thread that empties the DMA
#define T2_NARROW_MAX 3       // whole carriers tried beside the offset found from the edge (dvbt2_offset.h)
#define T2_LOSS_S     1.5     // no L1 this long while decoding: the signal is gone
// With the hardware back end the stream is thinner (8 P2 records and the FEC blocks per frame, not
// every symbol): smaller blocks, so that a block does not wait for several frames
#define T2BE_DMA_BLK    ((uint32_t)DVBT2_RXWORD_RECORD * 4U * 8U)
#define T2BE_DMA_BLOCKS 32

// Hardware back end (CAP_T2BE_BIT, or a recording of its stream with -H). Reception starts on the
// all-software path: the front end's records, L1 and everything else in software. When that is
// locked to a mode the hardware handles, the back end is configured and enabled and the stream
// becomes its own (dvbt2_demod_be.h: L1 from the P2 records, BCH and BB framing per FEC block).
// It goes back to the all-software path when L1 describes a mode that is not for the hardware,
// when the signal is lost (the search for guard interval and offset runs on the front end's
// records) and when the core dropped the back end's enable.
// dvbt2_demod_be.h calls this when L1 asks for another configuration than the one written:
typedef struct {
    FpgaCtrl* fpga;
    int hw;             // 1 = there is a back end to write to (0: a recording)
    int fallback;       // set here: the mode is not one for the hardware
} T2BeCtx;

static void t2be_on_config(void* user, const dvbt2_be_cfg_t* c) {
    T2BeCtx* x = (T2BeCtx*)user;
    if (!c->supported) {
        fprintf(stderr, "[t2] hardware back end: this mode is not for it (%s)\n", c->reason);
        x->fallback = 1;
        return;
    }
    fprintf(stderr, "[t2] hardware back end: cfg_ppi %u, cfg_data_symbols %u, cfg_fc %u, cfg_l1post_cells %u, cfg_mod %u, cfg_cod %u, "
                    "cfg_plp_cells %u, cfg_ti %u, cfg_max_iter %u\n",
            c->ppi, c->data_symbols, c->fc, c->l1post_cells, c->mod, c->cod, c->plp_cells, c->ti, c->max_iter);
    if (x->hw) t2be_enable(x->fpga, c);
}

// Restart of the core and its FFT in T2 mode (enable 0 for 2 ms). As fpga_restart_core, but the
// settings written back are those of now, should another thread have changed them meanwhile.
static void t2_restart_core(FpgaCtrl* f) {
    f->regs[REG_CTRL] = f->regs[REG_CTRL] & ~1U;
    struct timespec ts_off = {0, 2000000L};
    nanosleep(&ts_off, NULL);
    fpga_apply_ctrl(f, f->gi_sel, f->decim3);
}

// DVB-T2: the offset of the transmitter last received (g_rx_ppm) in whole carriers of this channel, and
// how many RX_AFC_PPM are
static long long rx_freq_now(void) {
    char b[32];
    if (g_cached_freq_hz > 0) return g_cached_freq_hz;
    return sysfs_read_str("out_altvoltage0_RX_LO_frequency", b, sizeof(b)) == 0 ? rx_lo_nominal(strtoll(b, NULL, 10)) : 0;
}
// Narrow channels (62.5 to 667 kHz): all in software, in small DMA blocks, and the LO moves to the signal
// (g_rx_afc_hz, as in DVB-T) instead of T2_CFG alone
static int t2_narrow_now(void) { return g_rx_narrow && dvbt_narrow_find(rx_bw_from_filter(g_cached_bw_hz)) != NULL; }

// The DMA blocks for the channel that is tuned: 48 symbols would be 0.14 s at 667 kHz and 1.4 s at 62.5 kHz.
// The records may be cut anywhere, so a block is about 15 ms of the stream, or 4096 bytes (18 ms at 62.5 kHz).
static void t2_dma_size(int be_hw, uint32_t* blk, uint32_t* blocks) {
    *blk = be_hw ? T2BE_DMA_BLK : T2_DMA_BLK;
    *blocks = be_hw ? T2BE_DMA_BLOCKS : T2_DMA_BLOCKS;
    if (!t2_narrow_now()) return;
    const double fs = dvbt_bw_exact_mhz(rx_bw_from_filter(g_cached_bw_hz)) * (8e6 / 7.0);
    const uint32_t pages = (uint32_t)ceil(fs / 2112.0 * (double)DVBT2_RXWORD_RECORD * 4.0 * 0.015 / 4096.0);
    *blk = 4096U * (pages < 1U ? 1U : pages);
    *blocks = 32U;
}

static void t2_offs_tap(void* user, const uint32_t* rec) { t2_offs_record((t2_offs_t*)user, rec); }

// Narrow channels: keep more bits of a weak signal (dvbt_narrow_fine)
static void rx_level_fine(FpgaCtrl* fpga, double gain_db) {
    char rb[32], ra[48];
    snprintf(ra, sizeof(ra), "in_voltage%d_rssi", (g_rf_port == 2) ? 1 : 0);
    if (sysfs_read_str(ra, rb, sizeof(rb)) != 0) return;
    const double level = gain_db - strtod(rb, NULL);
    const int fine = dvbt_narrow_fine(g_rx_fine, level);
    if (fine == g_rx_fine) return;
    g_rx_fine = fine;
    fprintf(stderr, "[lvl] input level %.0f dB: %s\n", level, fine ? "keeping more bits" : "near full scale, normal scaling");
    fpga_apply_ctrl(fpga, fpga->gi_sel, fpga->decim3);
}

static double t2_offset_total(const FpgaCtrl* f, double ppm) {
    const double sp = rx_modem_hz(f) / 2048.0;
    if (sp <= 0.0) return 0.0;
    const double c = ppm * 1e-6 * (double)rx_freq_now() / sp;
    return fmax(-60.0, fmin(60.0, c));
}
static int t2_offset_carriers(const FpgaCtrl* f, double ppm) { return (int)lround(t2_offset_total(f, ppm)); }

// The fraction of a carrier the FPGA takes out (one carrier is 2^32 / 2048 in CFO_INC)
static double t2_offset_frac(const FpgaCtrl* f) { return (double)(int32_t)f->regs[REG_CFO_INC] / 2097152.0; }

static int rx_t2_run(FpgaCtrl* fpga, RxInput* in, TsPipeline* ts, uint32_t restore_blk) {
    static uint8_t tsbuf[188 * 256];
    static uint32_t filebuf[8192];
    dvbt2_demod_t* d = dvbt2_demod_open();
    if (!d) {
        fprintf(stderr, "[t2] out of memory\n");
        g_rx_standard = 0;
        return -1;
    }
    const dvbt2_demod_status_t* s = dvbt2_demod_status(d);
    {   // the FEC blocks of a frame over the processors there are (two on the Zynq)
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        dvbt2_demod_set_threads(d, ncpu >= 4 ? 4 : ncpu >= 2 ? 2 : 1);
        dvbt2_demod_set_nice(d, T2_DEC_NICE);
        dvbt2_demod_set_async(d, T2_DEC_QUEUE, !in->use_dma);   // a recording waits for the decoder
    }
    int have_fpga = (fpga && fpga->regs) ? 1 : 0;
    int was_locked = 0, eof = 0;
    t2_search_t srch;
    t2_align_t align;
    memset(&srch, 0, sizeof(srch));
    memset(&align, 0, sizeof(align));
    // Hardware back end: be_hw = the bitstream has it, be_file = the input file is a recording of
    // its stream; be_on = the stream is the back end's now. Without either, nothing here differs
    // from before.
    const int narrow = (have_fpga && t2_narrow_now()) ? 1 : 0;
    int be_hw = (have_fpga && fpga->t2be_ok && in->use_dma && !narrow) ? 1 : 0;   // narrow: easy for the software
    int be_file = (!have_fpga && !in->use_dma && g_t2_be_file) ? 1 : 0;
    int be_on = 0;
    T2BeCtx be_ctx = {fpga, be_hw, 0};
    double t_be_on = 0.0;
    uint32_t dma_blk, dma_blocks;
    t2_dma_size(be_hw, &dma_blk, &dma_blocks);
    // narrow channels: the offset from the edge of the signal, and the places of the LO (dvbt2_offset.h)
    static t2_offs_t offs;
    int offs_n = 0, offs_gi = 0;
    double offs_start = 0.0, t_fine = 0.0;
    const double nb_limit = narrow ? dvbt_narrow_t2_limit_s(rx_bw_from_filter(g_cached_bw_hz)) : 0.0;
    // the times of t2_align_t are for frames of 64 ms: in the narrowest channels one lasts up to 2 s
    const double align_t = 2.7 * nb_limit > 1.0 ? 2.7 * nb_limit : 1.0;
    // a whole frame of packets comes at once: the bit rate of a narrow channel is taken over three frames
    double t_rate = now_sec(), ts_rate = 0.0;
    t2_offs_reset(&offs);
    if (narrow) dvbt2_demod_set_tap(d, t2_offs_tap, &offs);
    if (in->use_dma) {
        iio_dma_close(&in->dma);
        if (iio_dma_open(&in->dma, "cf-ad9361-lpc", 0, dma_blk, dma_blocks) != 0) {
            fprintf(stderr, "[t2] ERROR: cannot open the RX DMA with %u-byte blocks (errno=%d)\n", dma_blk, errno);
            in->use_dma = 0;
            g_rx_standard = 0;
            dvbt2_demod_close(d);
            if (restore_blk && iio_dma_open(&in->dma, "cf-ad9361-lpc", 0, restore_blk, 6) == 0) in->use_dma = 1;
            return -1;
        }
        g_rx_dma_ring_bytes = in->dma.num_blocks * in->dma.block_size;
    }
    if (have_fpga && fpga->t2be_ok) t2be_disable(fpga);  // the front end's records until L1 is known
    if (be_file) {
        dvbt2_demod_be_enter(d, t2be_on_config, &be_ctx);
        be_on = 1;
    }
    if (have_fpga) {
        srch.good = srch.icfo = narrow ? 0 : t2_offset_carriers(fpga, g_rx_ppm);   // narrow: the LO is there already
        t2_search_expect(&srch, !narrow && g_rx_ppm != 0.0, t2_offset_total(fpga, g_rx_ppm));
        offs_start = (double)g_rx_afc_hz;
        fpga->regs[REG_T2_CFG] = t2_cfg_word(srch.icfo);
        fpga_apply_ctrl(fpga, fpga->gi_sel, fpga->decim3);
    }
    fprintf(stderr, "[t2] DVB-T2 reception on (%s%s)\n", in->use_dma ? "FPGA front end" : "recorded words",
            be_on ? ", hardware back end" : "");
    // Decode at normal priority. The software decoder can take all the processor time of both cores, and at real
    // time priority (the image has no limit on that) nothing else on the board runs then: a transmission on the same
    // board stops (issue 66). The DMA ring holds several hundred ms, so the reader does not need real time here.
    int old_pol = sched_getscheduler(0);
    struct sched_param old_sp, norm_sp;
    memset(&norm_sp, 0, sizeof(norm_sp));
    int was_rt = (old_pol == SCHED_FIFO || old_pol == SCHED_RR) && sched_getparam(0, &old_sp) == 0;
    if (was_rt && sched_setscheduler(0, SCHED_OTHER, &norm_sp) != 0)
        fprintf(stderr, "[t2] cannot leave real time priority (errno=%d)\n", errno);
    srch.ring = in->use_dma ? (int)dma_blocks : 0;
    double now = now_sec(), t_stat = now, t_acq = now, t_l1 = now, t_perf = 0.0, t_frame = 0.0, t_afc = 0.0;
    uint32_t prev_l1_ok = 0, prev_frames = 0, prev_bad = 0;
    auto_pkts_t pkts = {0, 0.0};
    t2_search_start(&srch, 0, now);
    t2_align_restarted(&align, now / align_t);
    uint64_t last_pkts = ts->ok_pkts;
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    double last_ru = (double)ru.ru_utime.tv_sec + (double)ru.ru_utime.tv_usec * 1e-6 + (double)ru.ru_stime.tv_sec +
                     (double)ru.ru_stime.tv_usec * 1e-6;
    pthread_mutex_lock(&g_t2_mtx);
    memset(&g_t2_snap, 0, sizeof(g_t2_snap));
    g_t2_snap.active = 1;
    g_t2_snap.be_file = be_file;
    g_t2_snap.be_on = be_on;
    pthread_mutex_unlock(&g_t2_mtx);

    int ring_empty = 0;     // the reader had to wait for the block
    g_t2_cfo_hz = 0.0;
    while (!g_stop && g_rx_standard == 1 && !g_auto_look && !eof) {
        const uint32_t* w = NULL;
        size_t cnt = 0, n;
        uint32_t bid = 0, blen = 0;
        int have_blk = 0;
        if (in->use_dma) {
            const void* ptr = NULL;
            const double t_wait = now_sec();
            int rc = iio_dma_rx_acquire(&in->dma, &bid, &ptr, &blen, 40);
            if (rc != 0 || now_sec() - t_wait > 0.002) ring_empty = 1;
            if (rc == 0 && ptr && blen > 0) {
                w = (const uint32_t*)ptr;
                cnt = blen / 4;
                have_blk = 1;
                t2_search_block(&srch, ring_empty);
                dvbt2_demod_hold(d, t2_search_old(&srch));
                ring_empty = 0;
            } else if (rc < 0 && !g_stop) {
                struct timespec sl = {0, 20000000L};
                nanosleep(&sl, NULL);
            }
        } else {
            cnt = fread(filebuf, 4, sizeof(filebuf) / 4, in->fin);
            w = filebuf;
            if (cnt == 0) eof = 1;
        }
        do {
            if (eof) dvbt2_demod_finish(d);
            n = be_on ? dvbt2_demod_be_push(d, w, cnt, tsbuf, sizeof(tsbuf)) : dvbt2_demod_push(d, w, cnt, tsbuf, sizeof(tsbuf));
            cnt = 0;
            for (size_t o = 0; o < n; o += 188) {
                ts->ok_pkts++;
                ts_emit_packet(ts, tsbuf + o);
            }
        } while (n == sizeof(tsbuf));
        if (have_blk) (void)iio_dma_rx_release(&in->dma, bid);

        now = now_sec();
        if (be_file) {
            if (be_ctx.fallback) {
                be_ctx.fallback = 0;
                fprintf(stderr, "[t2] this recording holds no FEC blocks for that mode: nothing to decode\n");
            }
        } else if (be_on) {
            // back to the all-software path?
            const char* why = NULL;
            if (be_ctx.fallback) why = "the mode is not for it";
            else if (!t2be_is_on(fpga)) why = "the receiver was restarted";
            else if (!s->locked && now - t_be_on >= T2_LOSS_S * ((fpga->decim3) ? 3.0 : 1.0)) why = "no L1 from its stream";
            if (why) {
                fprintf(stderr, "[t2] hardware back end off (%s): all-software path\n", why);
                be_ctx.fallback = 0;
                t2be_disable(fpga);
                dvbt2_demod_be_leave(d);
                be_on = 0;
                was_locked = 0;
                t2_search_try(&srch, s->l1_fail, now);
                t_l1 = now;
            }
        } else if (be_hw && s->locked) {
            // locked on the all-software path: to the hardware when the mode is one for it
            dvbt2_be_cfg_t hw;
            if (dvbt2_demod_be_possible(d, &hw)) {
                fprintf(stderr, "[t2] hardware back end on: cfg_ppi %u, cfg_data_symbols %u, cfg_fc %u, cfg_l1post_cells %u, cfg_mod %u, "
                                "cfg_cod %u, cfg_plp_cells %u, cfg_ti %u, cfg_max_iter %u\n",
                        hw.ppi, hw.data_symbols, hw.fc, hw.l1post_cells, hw.mod, hw.cod, hw.plp_cells, hw.ti, hw.max_iter);
                t2be_enable(fpga, &hw);
                dvbt2_demod_be_enter(d, t2be_on_config, &be_ctx);
                dvbt2_demod_be_prime(d, &hw);   // written already: no second configuration for the same values
                be_ctx.fallback = 0;
                be_on = 1;
                t_be_on = now;
                t_l1 = now;
            }
        }
        if (s->l1_ok != prev_l1_ok) { prev_l1_ok = s->l1_ok; t_l1 = now; }
        if (s->frames != prev_frames) {
            if (s->frames_bad == prev_bad) {    // a frame with every block decoded
                t_frame = now;
                t2_search_good(&srch);
                if (have_fpga && !srch.doubt && s->locked && now - t_afc >= 1.0) {
                    const double fs = rx_modem_hz(fpga);
                    t_afc = now;
                    // frames reach this place late: only when the core was not restarted for a while
                    if (fs > 0.0 && (fpga->regs[REG_STATUS] & 1U) && !g_gi_search_restart && now / align_t - align.t0 >= 1.0 &&
                        t2_search_total(&srch, t2_offset_frac(fpga))) {
                        // a request may tune the receiver at this moment: what was found belongs to the channel
                        // before that, so take channel and guard interval together, or nothing
                        pthread_mutex_lock(&g_rx_lo_mtx);
                        const int same = !g_gi_search_restart;
                        const long long f_now = rx_freq_now();
                        const double bw_now = rx_bw_from_filter(g_cached_bw_hz);
                        const int gi_now = fpga->gi_sel;
                        if (same) g_t2_cfo_hz = (narrow ? (double)g_rx_afc_hz : 0.0) + srch.total * fs / 2048.0;
                        pthread_mutex_unlock(&g_rx_lo_mtx);
                        if (same) {
                            rx_afc_note(g_t2_cfo_hz, f_now);
                            pthread_mutex_lock(&g_rx_last_mtx);
                            (void)t2_gi_mem_note(&g_t2_gi_mem, f_now, bw_now, gi_now);
                            pthread_mutex_unlock(&g_rx_last_mtx);
                        }
                    }
                }
            }
            prev_frames = s->frames;
            prev_bad = s->frames_bad;
        }
        if (s->locked && !was_locked) {
            t2_search_locked(&srch, s->l1_ok, s->l1_fail);
            fprintf(stderr, "[t2] L1 decoded at t=%.3f: guard 1/%d, PP%d, %d data symbols, PLP mod %d rate %d, %d FEC blocks, offset %d carriers\n",
                    now, 32 >> (s->cfg.gi & 3), s->cfg.pp, s->cfg.data_symbols, s->cfg.plp_mod, s->cfg.plp_cod,
                    s->cfg.fec_blocks, srch.icfo);
        } else if (s->locked && have_fpga && t2_search_confirm(&srch, s->l1_ok, s->l1_fail)) {
            fprintf(stderr, "[t2] that L1 was received before the last step of the search: back to %d carriers\n", srch.icfo);
            fpga->regs[REG_T2_CFG] = t2_cfg_word(srch.icfo);
        }
        if (was_locked && !s->locked && !be_on && have_fpga) {  // dropped by dvbt2_demod.h after frames without L1
            t2_search_start(&srch, s->l1_fail, now);
            fpga->regs[REG_T2_CFG] = t2_cfg_word(srch.icfo);
        }
        was_locked = s->locked;
        if (!s->locked) g_t2_cfo_hz = 0.0;
        const double slow = narrow ? t2_offs_slow(dvbt_bw_exact_mhz(rx_bw_from_filter(g_cached_bw_hz)) * (8e6 / 7.0))
                                   : (have_fpga && fpga->decim3) ? 3.0 : 1.0;
        const double loss_s = narrow ? T2_LOSS_S + 3.0 * nb_limit : T2_LOSS_S * slow;     // narrow: three frames and more
        if (s->locked && have_fpga && now - t_l1 >= loss_s) {
            fprintf(stderr, "[t2] no L1 for %.1f s: signal lost\n", now - t_l1);
            if (be_on) {    // the search runs on the front end's records
                t2be_disable(fpga);
                dvbt2_demod_be_leave(d);
                be_on = 0;
            }
            dvbt2_demod_unlock(d);
            was_locked = 0;
            t2_search_start(&srch, s->l1_fail, now);
            fpga->regs[REG_T2_CFG] = t2_cfg_word(srch.icfo);
        }
        // search, every 50 ms
        if (have_fpga && now - t_acq >= 0.05) {
            t_acq = now;
            int gi_l = (int)(fpga->regs[REG_STATUS] & 1U);
            uint32_t blk_now, blocks_now;
            t2_dma_size(be_hw, &blk_now, &blocks_now);
            if (narrow != t2_narrow_now() || (narrow && blk_now != dma_blk)) {   // retuned to a width with other DMA blocks: begin again
                g_gi_search_restart = 0;
                fprintf(stderr, "[t2] another channel width: reception starts again\n");
                break;
            }
            // L1 is the most robust part of the signal: it decodes long before the first packets do. The blocks that
            // were decoded count, not the packets: in one that was not, a CRC-8 is right by chance now and then.
            const int have_pkts = auto_pkts(&pkts, s->blocks - s->bad_blocks, loss_s, now) && s->locked;
            rx_gain_hold(gi_l, have_pkts, now);
            if (have_fpga) rx_auto_tick(have_pkts, s->locked || (fpga->regs[REG_T2_STAT] & 1U), now);
            if (narrow && now - t_fine >= 0.5) {
                char ga[48], gb[32];
                t_fine = now;
                snprintf(ga, sizeof(ga), "in_voltage%d_hardwaregain", (g_rf_port == 2) ? 1 : 0);
                if (sysfs_read_str(ga, gb, sizeof(gb)) == 0) rx_level_fine(fpga, strtod(gb, NULL));
            }
            if (gi_l && !g_gi_search_restart && now / align_t - align.t0 >= 0.04 && t2_search_side(&srch, t2_offset_frac(fpga))) {
                fpga->regs[REG_T2_CFG] = t2_cfg_word(srch.icfo);
                t2_search_try(&srch, s->l1_fail, now);
            }
            double off_sure = 0.0;
            const int off = (narrow && !s->locked && gi_l && !g_gi_search_restart && offs.n >= T2_OFFS_MIN_N) ? t2_offs_find(&offs, &off_sure) : 0;
            if (off) {
                // off frequency by so many carriers: go there, and look at L1 again
                const double sp = rx_modem_hz(fpga) / 2048.0, to = (double)g_rx_afc_hz + (double)(srch.icfo + off) * sp;
                if (fabs(to) <= 1.1e-6 * RX_AFC_PPM * (double)rx_freq_now()) {
                    fprintf(stderr, "[t2] the signal is %+d carriers off (%.0f), LO to %+.0f Hz\n", srch.icfo + off, off_sure, to);
                    srch.good = 0;
                    srch.doubt = 0;
                    t2_search_start(&srch, s->l1_fail, now);
                    fpga->regs[REG_T2_CFG] = t2_cfg_word(srch.icfo);
                    rx_afc_tune(fpga, llround(to));
                    t2_search_expect(&srch, 0, 0.0);
                    srch.old_blocks = srch.ring + 1;    // the LO moved, whatever became of icfo
                    offs_gi = 0;
                    dvbt2_demod_hold(d, 1);
                    t2_align_restarted(&align, now / align_t);
                }
                t2_offs_reset(&offs);
                continue;
            }
            if (g_gi_search_restart) {      // retuned: start over on this guard interval
                g_gi_search_restart = 0;
                if (be_on) {
                    t2be_disable(fpga);
                    dvbt2_demod_be_leave(d);
                    be_on = 0;
                }
                dvbt2_demod_reset(d);
                prev_l1_ok = 0; prev_frames = 0; prev_bad = 0;
                pkts = (auto_pkts_t){0, 0.0};
                was_locked = 0;
                t_l1 = now;
                align.broken = 0;
                align.gap = 0.0;
                srch.good = narrow ? 0 : t2_offset_carriers(fpga, g_rx_ppm);
                t2_search_expect(&srch, !narrow && g_rx_ppm != 0.0, t2_offset_total(fpga, g_rx_ppm));
                offs_start = (double)g_rx_afc_hz;
                offs_n = offs_gi = 0;
                t2_offs_reset(&offs);
                srch.doubt = 0;
                t2_search_start(&srch, 0, now);
                fpga->regs[REG_T2_CFG] = t2_cfg_word(srch.icfo);
                t2_restart_core(fpga);      // what it had of the other channel must not stay in the FFT
                t2_align_restarted(&align, now / align_t);
            } else if (t2_align_poll(&align, gi_l, s->locked, s->frames_broken, s->mer_db, now / align_t)) {
                if (s->locked) fprintf(stderr, "[t2] guard interval lock lost: receiver core restarted\n");
                t2_restart_core(fpga);
                t2_align_restarted(&align, now / align_t);
                t2_search_try(&srch, s->l1_fail, now);
            } else if (s->locked || be_on) {    // be_on: on its way to lock on the back end's stream, or back out of it above
                t2_search_try(&srch, s->l1_fail, now);
            } else {
                int todo = t2_search_poll(&srch, gi_l, s->l1_fail,
                                          narrow ? T2_NARROW_MAX : t2_search_max(&srch, g_t2_icfo_max, t2_offset_carriers(fpga, RX_AFC_PPM)),
                                          slow, now);
                if (todo != T2_SEARCH_STAY) {
                    fpga->regs[REG_T2_CFG] = t2_cfg_word(srch.icfo);
                    t2_offs_reset(&offs);
                }
                // no guard interval with a signal: the LO may be too far off to see one, in the narrowest channels
                if (narrow && todo == T2_SEARCH_GI && ++offs_gi >= 4) {
                    double to = (double)g_rx_afc_hz;
                    offs_gi = 0;
                    if (t2_offs_next(&offs_n, offs_start, T2_OFFS_STEP * rx_modem_hz(fpga) / 2048.0,
                                     RX_AFC_PPM * 1e-6 * (double)rx_freq_now(), &to)) {
                        rx_afc_tune(fpga, llround(to));
                        t2_search_expect(&srch, 0, 0.0);
                        srch.old_blocks = srch.ring + 1;
                    }
                }
                if (todo == T2_SEARCH_AGAIN) {
                    t2_restart_core(fpga);
                    t2_align_restarted(&align, now / align_t);
                } else if (todo == T2_SEARCH_GI) {
                    int ng = (fpga->gi_sel + 1) & 3;
                    fpga_apply_gi(fpga, ng);    // restarts the core
                    t2_align_restarted(&align, now / align_t);
                    pthread_mutex_lock(&g_web.stats_lock);
                    g_web.gi_sel = ng;
                    pthread_mutex_unlock(&g_web.stats_lock);
                }
            }
        }
        if (now - t_stat >= 0.5 || eof) {
            double dt = now - t_stat;
            t_stat = now;
            int eff_locked = s->locked && t_frame > 0.0 && (now - t_frame) <= loss_s;
            if (now - t_rate >= 3.0 * nb_limit || eof) {
                ts_rate = now - t_rate > 1e-6 ? (double)(ts->ok_pkts - last_pkts) * 188.0 * 8.0 / (now - t_rate) / 1e6 : 0.0;
                last_pkts = ts->ok_pkts;
                t_rate = now;
            }
            double ts_mbps = eff_locked ? ts_rate : 0.0;
            if (eff_locked) g_rx_last_stats = now;
            getrusage(RUSAGE_SELF, &ru);
            double ru_sec = (double)ru.ru_utime.tv_sec + (double)ru.ru_utime.tv_usec * 1e-6 + (double)ru.ru_stime.tv_sec +
                            (double)ru.ru_stime.tv_usec * 1e-6;
            double cpu = (dt > 1e-6) ? (ru_sec - last_ru) / dt * 100.0 : 0.0;
            last_ru = ru_sec;
            uint64_t okp = s->packets - s->crc_errors;
            if (now - t_perf >= 0.95) {
                t_perf = now;
                rx_write_perf_file(eff_locked, okp, s->crc_errors, s->bch_corrected, ts_mbps, ts_mbps, 0.0, 0.0, 0, 0, 0,
                                   cpu, ru.ru_maxrss);
            }
            pthread_mutex_lock(&g_web.stats_lock);
            g_web.ts_locked        = eff_locked;
            g_web.ok_pkts          = okp;
            g_web.bad_pkts         = s->crc_errors;
            g_web.rs_fixes         = s->bch_corrected;
            g_web.ts_mbps          = ts_mbps;
            g_web.fec_mbps         = ts_mbps;
            g_web.pipe_slots_used  = 0;
            g_web.pipe_slots_max   = 0;
            g_web.pipe_slots_cap   = 0;
            g_web.pipe_full_stalls = 0;
            g_web.vit_mbps         = 0.0;
            g_web.stage2_mbps      = 0.0;
            g_web.proc_cpu_pct     = cpu;
            g_web.rss_kb           = ru.ru_maxrss;
            pthread_mutex_unlock(&g_web.stats_lock);
            pthread_mutex_lock(&g_t2_mtx);
            g_t2_snap.st = *s;
            g_t2_snap.icfo = srch.icfo;
            g_t2_snap.be_on = be_on;
            if (be_hw) t2be_read_status(fpga, &g_t2_snap.be_hw_broken, &g_t2_snap.be_hw_p2_dropped, &g_t2_snap.be_hw_flags);
            if (have_fpga) {
                uint32_t t2s = fpga->regs[REG_T2_STAT];
                g_t2_snap.frame_sync = (int)(t2s & 1U);
                g_t2_snap.p1_count = t2s >> 16;
                g_t2_snap.fpga_records = fpga->regs[REG_T2_REC];
                g_t2_snap.fpga_dropped = fpga->regs[REG_T2_DROP] & 0xffffU;
                g_t2_snap.p1_refused = fpga->regs[REG_T2_DROP] >> 16;
            }
            pthread_mutex_unlock(&g_t2_mtx);
        }
    }

    if (was_rt) (void)sched_setscheduler(0, old_pol, &old_sp);
    fprintf(stderr, "[t2] DVB-T2 reception off: %u frames (%u with bad blocks), %u broken, %u skipped, L1 ok %u failed %u, "
                    "%llu packets, %llu CRC errors\n",
            s->frames, s->frames_bad, s->frames_broken, s->frames_skipped, s->l1_ok, s->l1_fail, (unsigned long long)s->packets,
            (unsigned long long)s->crc_errors);
    if (be_hw || be_file)
        fprintf(stderr, "[t2] hardware back end: %llu FEC blocks (%llu not decoded, %llu with LDPC parity checks failing, "
                        "%llu dropped), %u configurations\n",
                (unsigned long long)s->blocks, (unsigned long long)s->bad_blocks, (unsigned long long)s->be_ldpc_fail,
                (unsigned long long)s->be_dropped, s->be_cfg_changes);
    if (be_hw) t2be_disable(fpga);      // the back end off, the front end's records on the DMA
    int ok = (s->frames > 0 && s->frames_bad == 0) ? 0 : 1;
    pthread_mutex_lock(&g_t2_mtx);
    g_t2_snap.st = *s;
    g_t2_snap.active = 0;
    g_t2_snap.be_on = 0;
    pthread_mutex_unlock(&g_t2_mtx);
    dvbt2_demod_close(d);
    pthread_mutex_lock(&g_web.stats_lock);
    g_web.ts_locked = 0;
    g_web.ts_mbps = 0.0;
    pthread_mutex_unlock(&g_web.stats_lock);
    if (g_stop) return ok;
    if (in->use_dma) {
        iio_dma_close(&in->dma);
        in->use_dma = 0;
        if (restore_blk && iio_dma_open(&in->dma, "cf-ad9361-lpc", 0, restore_blk, 6) == 0) {
            in->use_dma = 1;
            g_rx_dma_ring_bytes = in->dma.num_blocks * in->dma.block_size;
        } else {
            fprintf(stderr, "[t2] ERROR: cannot reopen the RX DMA for DVB-T (errno=%d)\n", errno);
            g_stop = 1;
        }
    }
    if (have_fpga) fpga_apply_ctrl(fpga, fpga->gi_sel, fpga->decim3);   // g_rx_standard is 0 now: DVB-T
    g_gi_search_restart = 1;
    return ok;
}

#include "dvbt_rxfm_run.h"

static void usage(const char* prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  -i <path|->      Input int8 soft-bit stream (default: - [stdin])\n"
            "  -D               Direct in-process zero-copy FPGA RX DMA (cf-ad9361-lpc, no iio_readdev)\n"
            "  -N               Force software ARM NEON FEC even if FPGA HW FEC (CAP_VER[2]) is present\n"
            "  -o <out.ts|->    Write decoded 188B MPEG-TS to file or stdout (-)\n"
            "  -T               MPEG-TS passthrough relay mode (read 188B TS on -i, serve Web UI/UDP)\n"
            "  -2               DVB-T2. With -f: start in DVB-T2 (needs the T2 front end in the bitstream).\n"
            "                   Without -f: -i is a recording of the front end's 32-bit words\n"
            "  -H               With -2 -i and no -f: the recording is of the stream behind the hardware\n"
            "                   DVB-T2 back end (P2 records, FEC block records, frame records)\n"
            "  -u <ip:port>     Stream raw UDP MPEG-TS (7x188=1316B/pkt)\n"
            "  -w <port>        Start built-in HTTP Web UI + live /stream.ts (e.g. 8088)\n"
            "  -W <dir>         Web assets directory (default: /root/dvbt-web)\n"
            "  -f <hex_addr>    Enable FPGA dvbt_rx_axi via /dev/mem (e.g. 0x43C30000)\n"
            "  -g <0|1|2|3>     GI select for FPGA (0=1/32, 1=1/16, 2=1/8, 3=1/4)\n"
            "  -r <1/2|2/3>     Inner Viterbi FEC rate (default: 1/2; 2/3 auto-syncs puncture phase)\n"
            "  -c <1|2>         RF input port: 1 = RX1 (default), 2 = RX2 (needs the channel-select bitstream)\n"
            "  -P <1|3|5|7>     Pilot channel-estimate smoothing taps (default 5; 1 = off; needs a bitstream with it)\n"
            "  -A <n>           Adaptive soft-bit gain: target mean |soft| before the 3-bit Viterbi (default 140; 0 = off)\n"
            "  -V <3|4>         Viterbi soft-decision bits (default 4)\n"
            "  -S <sdr_ip>      Remote LibreSDR IP for /api/config iio_attr tuning on workstation\n"
            "  -F <freq_mhz>    Initial displayed frequency in MHz (when using -S remote mode)\n"
            "  -B <bw_mhz>      Initial displayed bandwidth in MHz (1, 1.7, 2..8; when using -S)\n"
            "  -b <iters>       Loop count on file input (0 = loop forever for live web demo)\n",
            prog);
}

int main(int argc, char** argv) {
    pts_probe_open();
    const char* in_path  = "-";
    const char* out_path = NULL;
    const char* udp_arg  = NULL;
    const char* web_dir  = "/root/dvbt-web";
    uint32_t fpga_base   = 0;
    int gi_sel           = 0;
    int web_port         = 0;
    int bench_iters      = 1;
    int ts_relay_mode    = 0;
    int direct_dma       = 0;
    int force_sw_fec     = 0;
    int tune_arg         = 0;   // -F: the command line names the channel

    int opt;
    while ((opt = getopt(argc, argv, "i:o:u:w:W:f:g:r:c:P:A:V:S:F:B:b:E:TDN2Hh")) != -1) {
        switch (opt) {
            case 'i': in_path = optarg; break;
            case 'D': direct_dma = 1; break;
            case 'N': force_sw_fec = 1; break;
            case 'o': out_path = optarg; break;
            case 'u': udp_arg = optarg; break;
            case 'w': web_port = atoi(optarg); break;
            case 'W': web_dir = optarg; break;
            case 'f': fpga_base = (uint32_t)strtoul(optarg, NULL, 0); break;
            case 'g': gi_sel = atoi(optarg); break;
            case 'r': g_fec_rate_23 = (strcmp(optarg, "2/3") == 0) ? 1 : 0; break;
            case 'c': g_rf_port = (atoi(optarg) == 2) ? 2 : 1; break;
            case 'V': g_vit_bits = (atoi(optarg) == 4) ? 4 : 3; break;
            case 'E': g_pv_every = atoi(optarg) >= 1 ? atoi(optarg) : 1; break;
            case 'A': g_soft_target = atoi(optarg) < 0 ? 0 : atoi(optarg); break;
            case 'P': {
                int t = atoi(optarg);
                g_pilot_taps = (t == 3 || t == 5 || t == 7) ? t : 1;
                break;
            }
            case 'S':
                strncpy(g_remote_sdr, optarg, sizeof(g_remote_sdr) - 1);
                g_remote_sdr[sizeof(g_remote_sdr) - 1] = '\0';
                break;
            case 'F': g_cached_freq_hz = (long long)(strtod(optarg, NULL) * 1e6 + 0.5); tune_arg = 1; break;
            case 'B': {
                double bm = rx_bw_nearest(atof(optarg));
                g_cached_fs_hz = rx_bw_clock_hz(bm, 0);
                g_cached_bw_hz = rx_bw_filter_hz(bm, 0);
                break;
            }
            case 'b': bench_iters = atoi(optarg); break;
            case 'T': ts_relay_mode = 1; break;
            case '2': g_rx_standard = 1; break;
            case 'H': g_t2_be_file = 1; break;
            default: usage(argv[0]); return 1;
        }
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    viterbi_init_tables();
    gf_init();
    prbs_init();

    FpgaCtrl fpga = {.fd = -1, .regs = NULL, .base = 0, .gi_sel = gi_sel};
    pthread_t web_tid;
    pthread_t hk_tid;
    int hk_started = 0;
    // Bind HTTP control port BEFORE enabling FPGA soft-bit mode so a duplicate
    // instance that exits with EADDRINUSE never disables the active instance's FPGA core!
    if (web_port > 0) {
        if (web_start(&g_web, web_port, web_dir, &fpga, gi_sel, &web_tid) != 0) {
            return 1;
        }
    } else {
        // Initialize shared telemetry state even without -w so housekeeping & /tmp/dvbt_rx_perf.json work safely
        memset(&g_web, 0, sizeof(g_web));
        pthread_mutex_init(&g_web.stats_lock, NULL);
        pthread_mutex_init(&g_web.sysfs_lock, NULL);
        g_web.fpga = &fpga;
        g_web.gi_sel = gi_sel;
        g_web.listen_fd = -1;
        g_web.wake_pipe[0] = -1;
        g_web.wake_pipe[1] = -1;
    }
#define RX_CLEANUP_THREADS() do { \
        g_stop = 1; \
        if (hk_started) { pthread_join(hk_tid, NULL); hk_started = 0; } \
        if (web_port > 0) { web_stop(&g_web, web_tid); } \
        else { pthread_mutex_destroy(&g_web.stats_lock); pthread_mutex_destroy(&g_web.sysfs_lock); } \
    } while (0)
    // 1 Hz receiver housekeeping (idle unlock, /api/perf freshness, ADC DMA overflows, ring fill)
    if (pthread_create(&hk_tid, NULL, rx_housekeeping_fn, NULL) == 0) hk_started = 1;
    {   // TS forward to a repeater on another board (POST /api/forward)
        g_fwd.ring = (uint8_t*)malloc((size_t)FWD_RING_PKTS * 188);
        fwd_config_load();
        pthread_t fwd_tid;
        if (g_fwd.ring && pthread_create(&fwd_tid, NULL, fwd_thread_fn, NULL) == 0) pthread_detach(fwd_tid);
    }
    asl_rx_open();
    rx_last_load();
    rx_afc_load();
    if (fpga_base != 0) {
        int want_hw_fec = (!force_sw_fec && !ts_relay_mode) ? 1 : 0;
        int fec_auto    = (web_port > 0) ? 1 : 0;
        if (fpga_open(&fpga, fpga_base, gi_sel, want_hw_fec, fec_auto) != 0) {
            RX_CLEANUP_THREADS();
            return 1;
        }
    }

    TsPipeline ts;
    memset(&ts, 0, sizeof(ts));
    ts.udp_sock = -1;

    if (out_path) {
        ts.out_file = (strcmp(out_path, "-") == 0) ? stdout : fopen(out_path, "wb");
        if (!ts.out_file) { perror("fopen out.ts"); RX_CLEANUP_THREADS(); fpga_close(&fpga); return 1; }
    }

    if (udp_arg) {
        char host[128];
        int port = 1234;
        const char* colon = strchr(udp_arg, ':');
        if (!colon || (size_t)(colon - udp_arg) >= sizeof(host)) {
            fprintf(stderr, "Invalid -u ip:port: %s\n", udp_arg);
            RX_CLEANUP_THREADS();
            fpga_close(&fpga);
            return 1;
        }
        memcpy(host, udp_arg, (size_t)(colon - udp_arg));
        host[colon - udp_arg] = '\0';
        port = atoi(colon + 1);

        ts.udp_sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (ts.udp_sock < 0) { perror("socket"); RX_CLEANUP_THREADS(); fpga_close(&fpga); return 1; }
        memset(&ts.udp_dst, 0, sizeof(ts.udp_dst));
        ts.udp_dst.sin_family = AF_INET;
        ts.udp_dst.sin_port = htons((uint16_t)port);
        if (inet_pton(AF_INET, host, &ts.udp_dst.sin_addr) != 1) {
            fprintf(stderr, "Invalid UDP IP: %s\n", host);
            close(ts.udp_sock);
            RX_CLEANUP_THREADS();
            fpga_close(&fpga);
            return 1;
        }
        fprintf(stderr, "[udp] Streaming raw MPEG-TS to udp://%s:%d\n", host, port);
    }

    if (fpga_base != 0) {
        // the rate the transmitter gives back when it stops: the one the radio has, if it is one of ours
        char b[32];
        int lk = dvbt_clock_lock();
        if (!tx_lo_is_active() && sysfs_read_str("in_voltage_sampling_frequency", b, sizeof(b)) == 0) {
            long cur = strtol(b, NULL, 10), fs = DVBT_CLOCK_DUPLEX_HZ;
            for (size_t i = 0; i < sizeof(g_rx_bws) / sizeof(g_rx_bws[0]); ++i)
                for (int t = 0; t < 2; ++t)
                    if (labs(cur - rx_bw_clock_hz(g_rx_bws[i], t)) <= 50L) fs = cur;
            dvbt_clock_rx_set(fs);
        }
        dvbt_clock_unlock(lk);
    }
    RxTune tune;
    if (fpga_base != 0 && !tune_arg && rx_tune_load(&tune)) {
        if (tune.port == 2 && fpga.chan_sel_ok) { g_rf_port = 2; fpga.chan2 = 1; }
        // in DVB-T2 at once with its own clock: a transmitter on the air at that clock does not block it
        double unused;
        const int t2 = fpga.t2_ok && t2_bw_live(tune.bw_mhz) && (g_rx_standard == 1 || rx_std_load(&unused) == 1);
        int rc = ad9361_configure((double)tune.freq_hz / 1e6, tune.bw_mhz, t2, g_rx_tune_gm[tune.manual], tune.gain_db);
        // -2: only the receiver was restarted, and the transmitter is on the air at another sample clock
        if (rc >= -1) {
            fpga.decim3 = rx_bw_decim3(tune.bw_mhz);
            fpga_apply_ctrl(&fpga, fpga.gi_sel, fpga.decim3);
            rx_last_hint_current(&fpga);
        }
        fprintf(stderr, "[tune] saved channel: %.3f MHz, %.3g MHz, RX%d%s\n", (double)tune.freq_hz / 1e6, tune.bw_mhz,
                g_rf_port, rc == 0 ? "" : rc == -2 ? ": not set, the transmitter is on the air" : ": the radio did not take it");
    }
    double std_bw = 2.0;
    const int std_saved = (g_rx_standard == 0 && fpga_base != 0) ? rx_std_load(&std_bw) : 0;
    if ((std_saved == 2 && g_rxfm_regs) || (std_saved == 3 && g_rxfm_am)) {
        g_rx_dvb_bw = rx_bw_from_filter(g_cached_bw_hz);
        const int rc = ad9361_configure(0.0, std_bw, std_saved, NULL, 0);
        fprintf(stderr, "[fm] input standard %s, %.3g MHz (saved)%s\n", rx_std_text(std_saved), std_bw, rc == -2 ? ": the transmitter is on the air, DVB-T for now" : "");
        if (rc >= -1) g_rx_standard = std_saved;
    }
    if (std_saved == 1 && fpga.t2_ok) {
        // the radio starts at 6 MHz (S99dvbt), which is too wide for DVB-T2 here
        int rc = ad9361_configure(0.0, std_bw, 1, NULL, 0);
        fprintf(stderr, "[t2] input standard DVB-T2, %.3g MHz (saved)%s\n", std_bw,
                rc == -2 ? ": the transmitter is on the air, the bandwidth stays" : "");
        if (rc >= -1) fpga.decim3 = rx_bw_decim3(std_bw);
        g_rx_standard = 1;
    }
    if (g_rx_standard == 1 && fpga_base != 0 && !fpga.t2_ok) {
        fprintf(stderr, "[t2] this FPGA bitstream has no DVB-T2 front end: receiving DVB-T\n");
        g_rx_standard = 0;
    }
    if (g_rx_standard == 1 && fpga_base == 0) {
        // DVB-T2 from a recording of the front end's words (-i), no FPGA: the software path alone
        RxInput rx_in;
        memset(&rx_in, 0, sizeof(rx_in));
        rx_in.dma.fd = -1;
        rx_in.fin = (strcmp(in_path, "-") == 0) ? stdin : fopen(in_path, "rb");
        if (!rx_in.fin) {
            perror("fopen input");
            RX_CLEANUP_THREADS();
            return 1;
        }
        int rc = rx_t2_run(&fpga, &rx_in, &ts, 0);
        if (rx_in.fin != stdin) fclose(rx_in.fin);
        ts_flush_tx(&ts);
        if (ts.out_file && ts.out_file != stdout) fclose(ts.out_file);
        if (ts.udp_sock >= 0) close(ts.udp_sock);
        RX_CLEANUP_THREADS();
        return rc ? 1 : 0;
    }

    if (ts_relay_mode) {
        FILE* fin = (strcmp(in_path, "-") == 0) ? stdin : fopen(in_path, "rb");
        if (!fin) { perror("fopen input"); RX_CLEANUP_THREADS(); fpga_close(&fpga); return 1; }
        uint8_t pkt[188];
        double t_last = now_sec();
        uint64_t last_ok = 0;
        while (!g_stop) {
            int c = fgetc(fin);
            if (c == EOF) break;
            if (c != 0x47) continue;
            pkt[0] = 0x47;
            if (fread(pkt + 1, 1, 187, fin) != 187) break;
            ts.ok_pkts++;
            ts_emit_packet(&ts, pkt);
            if ((ts.ok_pkts & 63) == 0) {
                double now = now_sec();
                if (now - t_last >= 0.5) {
                    double dt = now - t_last;
                    double r_mbps = (double)(ts.ok_pkts - last_ok) * 188.0 * 8.0 / dt / 1e6;
                    last_ok = ts.ok_pkts;
                    t_last = now;
                    pthread_mutex_lock(&g_web.stats_lock);
                    g_web.ts_locked = 1;
                    g_rx_last_stats = now_sec();
                    g_web.ok_pkts   = ts.ok_pkts;
                    g_web.bad_pkts  = 0;
                    g_web.rs_fixes  = 0;
                    g_web.ts_mbps   = r_mbps;
                    g_web.fec_mbps  = r_mbps * (204.0 / 188.0);
                    pthread_mutex_unlock(&g_web.stats_lock);
                }
            }
        }
        if (fin != stdin) fclose(fin);
        ts_flush_tx(&ts);
        if (ts.out_file && ts.out_file != stdout) fclose(ts.out_file);
        if (ts.udp_sock >= 0) close(ts.udp_sock);
        RX_CLEANUP_THREADS();
        fpga_close(&fpga);
        return 0;
    }

    // ------------------------------------------------------------------------
    // Phase 2 Zero-CPU FPGA Hardware FEC Pass-Through Mode (CAP_VER[2] == 1)
    // ------------------------------------------------------------------------
    // FPGA PL executes Depunc -> K=7 Viterbi -> 0x47/0xB8 Sync -> Forney ->
    // RS(204,188) -> PRBS and DMAs finished 188B MPEG-TS (47 x 32-bit words/pkt)
    // directly into DDR3! ARM skips Viterbi/Forney/RS completely (< 5% CPU!).
    if (fpga.hw_fec_en) {
        RxInput rx_in;
        memset(&rx_in, 0, sizeof(rx_in));
        rx_in.dma.fd = -1;
        if (direct_dma) {
            // 32 x 188 B = 6,016 B (= 94 x 64 B cache-aligned & exact TS multiple):
            // ~10.6 ms/blk @ 6 MHz (4.524 Mbps), ~23.9 ms/blk @ 2 MHz (2.011 Mbps).
            const uint32_t hw_blk_bytes = 32U * 188U;
            if (iio_dma_open(&rx_in.dma, "cf-ad9361-lpc", 0, hw_blk_bytes, 6) != 0) {
                fprintf(stderr, "[rx_dma] ERROR: failed to open HW-FEC direct IIO RX DMA (errno=%d)\n", errno);
                if (ts.out_file && ts.out_file != stdout) fclose(ts.out_file);
                if (ts.udp_sock >= 0) close(ts.udp_sock);
                RX_CLEANUP_THREADS();
                fpga_close(&fpga);
                return 1;
            }
            rx_in.use_dma = 1;
            g_rx_direct_dma = 1;
            g_rx_dma_ring_bytes = rx_in.dma.num_blocks * rx_in.dma.block_size;
            iio_dma_set_realtime(40);
            fprintf(stderr, "[rx_dma] FPGA HW-FEC 188B TS DMA active: %u x %u B (32 TS pkts/blk)\n",
                    rx_in.dma.num_blocks, rx_in.dma.block_size);
        } else {
            rx_in.fin = (strcmp(in_path, "-") == 0) ? stdin : fopen(in_path, "rb");
            if (!rx_in.fin) {
                perror("fopen input");
                if (ts.out_file && ts.out_file != stdout) fclose(ts.out_file);
                if (ts.udp_sock >= 0) close(ts.udp_sock);
                RX_CLEANUP_THREADS();
                fpga_close(&fpga);
                return 1;
            }
        }

        uint8_t ts_acc[6016 + 376];
        size_t acc_len = 0;
        double t_last_stat = now_sec();
        double t_last_perf = 0.0;
        double t_gi_stall = 0.0, t_last_reacq = 0.0, t_gi_search = 0.0;
        double t_unlock_start = 0.0, t_ts_lock_start = 0.0;
        int gi_step = 0, last_recorded = 0, prev_eq_l = 0, prev_ts_l = 0, sig_edge_fired = 0;
        double t_last_acq = 0.0, gain_ref = -1000.0;
        GiLog gi_log = {0, 0.0, 0.0};                    // what the slow GI search logs (dvbt_gi_search.h)
        GiFast gi_fast = {0, 0, 0.0, 0};                   // fast GI round (dvbt_gi_search.h)
        RxAfc afc = {0};                                 // offset search of the narrow channels (dvbt_afc.h)
        int afc_begin = 1;
        double t_afc_false = 0.0;                        // the false lock written to the log
        double gain_now = -1000.0, gain_lock = -1000.0;  // AGC gain: this tick, and at the last equalizer lock
        uint64_t last_rx_pkts = 0;
        uint32_t prev_hw_ok = fpga.regs[REG_TS_OK_PKTS];
        uint32_t prev_hw_bad = fpga.regs[REG_TS_BAD_PKTS];
        uint32_t prev_hw_fix = fpga.regs[REG_TS_RS_FIXES];
        uint64_t tot_hw_ok = 0, tot_hw_bad = 0, tot_hw_fix = 0;
        struct rusage ru_prev;
        getrusage(RUSAGE_SELF, &ru_prev);
        double last_ru_sec = (double)ru_prev.ru_utime.tv_sec + (double)ru_prev.ru_utime.tv_usec * 1e-6
                           + (double)ru_prev.ru_stime.tv_sec + (double)ru_prev.ru_stime.tv_usec * 1e-6;

        g_auto_ok = web_port > 0;
        if (g_auto_ok && rx_auto_load()) {
            pthread_mutex_lock(&g_auto_mtx);
            rx_auto_set(1);
            auto_resume(&g_auto, rx_bw_from_filter(g_cached_bw_hz), g_rx_standard == 1, now_sec());    // the saved channel first
            rx_auto_publish(NULL);
            pthread_mutex_unlock(&g_auto_mtx);
        }
        while (!g_stop) {
            if (g_auto_look) {
                rx_auto_scan(&fpga, &rx_in, 32U * 188U);
                acc_len = 0;
                t_gi_search = 0.0;
                prev_hw_ok = fpga.regs[REG_TS_OK_PKTS];
                prev_hw_bad = fpga.regs[REG_TS_BAD_PKTS];
                prev_hw_fix = fpga.regs[REG_TS_RS_FIXES];
                continue;
            }
            if (g_rx_standard >= 2 && g_rxfm_regs) {
                (void)gi_log_end(&gi_log);
                rx_fm_run(&fpga, &rx_in, &ts, direct_dma ? 32U * 188U : 0U);
                acc_len = 0;
                t_gi_search = 0.0;
                prev_hw_ok = fpga.regs[REG_TS_OK_PKTS];
                prev_hw_bad = fpga.regs[REG_TS_BAD_PKTS];
                prev_hw_fix = fpga.regs[REG_TS_RS_FIXES];
                continue;
            }
            if (g_rx_standard == 1 && fpga.t2_ok) {
                // DVB-T2: its own loop, until the standard is set back to DVB-T
                double t_log0 = gi_log.t_start;
                unsigned n_steps = gi_log_end(&gi_log);
                if (n_steps)
                    fprintf(stderr, "[gi] search ended at t=%.3f after %u steps in %.0f s (DVB-T2 selected)\n", now_sec(),
                            n_steps, now_sec() - t_log0);
                (void)rx_t2_run(&fpga, &rx_in, &ts, direct_dma ? 32U * 188U : 0U);
                acc_len = 0;
                t_gi_search = 0.0;
                prev_hw_ok = fpga.regs[REG_TS_OK_PKTS];
                prev_hw_bad = fpga.regs[REG_TS_BAD_PKTS];
                prev_hw_fix = fpga.regs[REG_TS_RS_FIXES];
                continue;
            }
            if (rx_in.use_dma) {
                const void* ptr = NULL;
                uint32_t bid = 0, blen = 0;
                int rc = iio_dma_rx_acquire(&rx_in.dma, &bid, &ptr, &blen, 40);
                if (rc == 0 && ptr && blen > 0) {
                    const uint8_t* src = (const uint8_t*)ptr;
                    size_t off = 0;
                    while (off < blen) {
                        size_t space = sizeof(ts_acc) - acc_len;
                        size_t take = (blen - off < space) ? (blen - off) : space;
                        memcpy(ts_acc + acc_len, src + off, take);
                        acc_len += take;
                        off += take;

                        size_t pos = 0;
                        while (pos + 188 <= acc_len) {
                            if (ts_acc[pos] == 0x47 &&
                                (pos + 376 > acc_len || ts_acc[pos + 188] == 0x47)) {
                                ts.ok_pkts++;
                                ts_emit_packet(&ts, ts_acc + pos);
                                pos += 188;
                            } else {
                                pos++;
                            }
                        }
                        if (pos > 0) {
                            size_t rem = acc_len - pos;
                            if (rem > 0) memmove(ts_acc, ts_acc + pos, rem);
                            acc_len = rem;
                        }
                    }
                    (void)iio_dma_rx_release(&rx_in.dma, bid);
                } else if (rc < 0 && !g_stop) {
                    struct timespec sl = {0, 20000000L};
                    nanosleep(&sl, NULL);
                }
            } else {
                uint8_t buf[3008];
                size_t nb = fread(buf, 1, sizeof(buf), rx_in.fin);
                if (nb == 0) break;
                size_t off = 0;
                while (off < nb) {
                    size_t space = sizeof(ts_acc) - acc_len;
                    size_t take = (nb - off < space) ? (nb - off) : space;
                    memcpy(ts_acc + acc_len, buf + off, take);
                    acc_len += take;
                    off += take;
                    size_t pos = 0;
                    while (pos + 188 <= acc_len) {
                        if (ts_acc[pos] == 0x47 &&
                            (pos + 376 > acc_len || ts_acc[pos + 188] == 0x47)) {
                            ts.ok_pkts++;
                            ts_emit_packet(&ts, ts_acc + pos);
                            pos += 188;
                        } else {
                            pos++;
                        }
                    }
                    if (pos > 0) {
                        size_t rem = acc_len - pos;
                        if (rem > 0) memmove(ts_acc, ts_acc + pos, rem);
                        acc_len = rem;
                    }
                }
            }

            double now = now_sec();
            // Acquisition (TPS, FEC restart on EQ lock, GI search) every 50 ms: the lock stages
            // follow each other within tens of ms, a 0.5 s tick added up to 0.5 s to each one
            if (now - t_last_acq >= 0.05) {
                t_last_acq = now;
                uint32_t st = fpga.regs[REG_STATUS];
                int hw_ts_l = (int)((st >> 16) & 1U);
                int hw_eq_l = (int)((st >> 1) & 1U);

                // A narrow channel just retuned: start the core again. Its symbols are up to 30 ms long, so the
                // lock from before can outlast the retune, and a false one was then never checked (dvbt_afc.h)
                if (g_gi_search_restart && g_rx_stretch > 1.0 && web_port > 0 && (st & 1U)) {
                    fpga_restart_core(&fpga);
                    st = 0;
                    hw_ts_l = hw_eq_l = 0;
                }
                // Narrow channels stay on the code rate they start with (the saved or the configured one). The
                // search gives each rate 32768 soft pairs: 0.64 s at 62.5 kHz, and about 8 s until the right one
                // has its turn again if that was too soon after the lock. The TPS names another rate before that.
                const int fec_auto = (g_rx_stretch > 1.0 && fpga.tps_ok && web_port > 0) ? 0 : fpga.fec_auto_default;
                if (fpga.fec_auto != fec_auto && !tps_rate_applied()) {
                    fpga.fec_auto = fec_auto;
                    fpga_apply_ctrl(&fpga, fpga.gi_sel, fpga.decim3);
                    // The search stops at the rate it is trying, which may be another one: only a restart of
                    // the core loads the configured rate. Not with a lock, then the rate is the right one.
                    if (!fec_auto && !hw_ts_l) {
                        fpga_restart_core(&fpga);
                        st = 0;
                        hw_eq_l = 0;
                    }
                }

                // TPS: read the transmitter's parameters and use its code rate and guard interval
                tps_poll(&fpga, hw_eq_l, now);
                if (web_port > 0) {
                    int tps_gi = -1;
                    if (tps_auto_apply(&fpga, hw_ts_l, &tps_gi, now)) {
                        if (tps_gi >= 0) {
                            pthread_mutex_lock(&g_web.stats_lock);
                            g_web.gi_sel = tps_gi;
                            pthread_mutex_unlock(&g_web.stats_lock);
                        }
                        t_ts_lock_start = 0.0;   // another mode: save it as the last good lock in its turn
                        last_recorded = 0;
                    }
                }

                // Signal arrival: the AGC gain falling 6 dB or more below its level on noise
                // means a signal has just appeared. On the channel of the last good lock, go to
                // the saved GI at once and give it a full search step, rather than finishing a
                // step on another GI (up to GI_SEARCH_S lost). No effect with manual gain.
                // The equalizer may have locked on something weak on the channel before that (what is left
                // of a transmitter that is off the air), with no packets from it. It then stays locked on
                // the new signal, whose guard interval is another, until the 3 s watchdog: restart the core.
                gain_now = -1000.0;
                if (web_port > 0 && fpga.tps_ok) {
                    char gb[32], ga[48];
                    snprintf(ga, sizeof(ga), "in_voltage%d_hardwaregain", (g_rf_port == 2) ? 1 : 0);
                    if (sysfs_read_str(ga, gb, sizeof(gb)) == 0) {
                        double g = strtod(gb, NULL);
                        gain_now = g;
                        if (hw_eq_l) gain_lock = g;
                        if (gain_ref < -500.0 || g > gain_ref) gain_ref = g;
                        else gain_ref += (g - gain_ref) * 0.01;   // follows a steady level in ~5 s
                        if (g >= gain_ref - 2.0) sig_edge_fired = 0;
                        const int eq_empty = hw_eq_l && !hw_ts_l && g_rx_stretch <= 1.0;
                        if ((!hw_eq_l || eq_empty) && !sig_edge_fired && g <= gain_ref - 6.0) {
                            sig_edge_fired = 1;
                            if (eq_empty) {
                                fpga_restart_core(&fpga);
                                st = 0;
                                hw_eq_l = 0;
                            }
                            long long cf;
                            double cbw;
                            rx_cur_tuning(&cf, &cbw);
                            RxLastLock last = {0};
                            if (rx_last_for(cf, cbw, &last)) {
                                fprintf(stderr, "[gi] signal at t=%.3f (gain %.0f -> %.0f dB): %s GI %s (last good)\n",
                                        now, gain_ref, g, (fpga.gi_sel == last.gi) ? "staying on" : "switching to",
                                        dvbt_tps_gi_str(last.gi));
                                if (fpga.gi_sel != last.gi) {
                                    fpga_apply_gi(&fpga, last.gi);
                                    pthread_mutex_lock(&g_web.stats_lock);
                                    g_web.gi_sel = last.gi;
                                    pthread_mutex_unlock(&g_web.stats_lock);
                                }
                                t_gi_search = now;
                            }
                            gi_fast_arm(&gi_fast, fpga.gi_sel);   // a signal just appeared: fast GI round
                        }
                    }
                }

                rx_gain_hold((int)(st & 1U), hw_ts_l, now);
                rx_auto_tick(hw_ts_l, tps_since(g_auto.t0), now);

                // Blind guard-interval search: TPS can only give the guard interval once the
                // receiver has locked, and it only locks with the right one. With no equalizer
                // lock for GI_SEARCH_S, try another guard interval. On the channel of the last
                // good lock (rx_last_for) the saved GI comes first: kept for RX_LAST_HOLD_S after
                // the signal goes, then every other step (saved, other, saved, other, ...);
                // elsewhere the GIs are tried in turn (1/32 -> 1/16 -> 1/8 -> 1/4). Each step
                // restarts the core cleanly, also when the GI stays the same.
                // Fast round first (dvbt_gi_search.h): while a signal is present, gi_sync still unlocked
                // after GI_FAST_S means the GI is wrong, so the other three are tried at once, one
                // GI_FAST_S each, and the round ends back on the GI it started on. It runs when a
                // signal appears (the AGC edge above) and when the equalizer loses lock with the AGC
                // gain still at its locked level (the transmitter changed GI without going off).
                // Equalizer lock regained: start the FEC afresh rather than waiting for the
                // 3 s re-lock watchdog (the FEC may have latched a false sync on noise)
                if (hw_eq_l && !prev_eq_l) {
                    fprintf(stderr, "[lock] EQ lock at t=%.3f (GI %s)%s\n", now, dvbt_tps_gi_str(fpga.gi_sel),
                            hw_ts_l ? "" : ", restarting the FEC");
                    if (!hw_ts_l) fpga_restart_fec(&fpga);
                }
                if (hw_ts_l && !prev_ts_l) fprintf(stderr, "[lock] TS lock at t=%.3f\n", now);
                prev_ts_l = hw_ts_l;
                prev_eq_l = hw_eq_l;

                if (web_port > 0 && fpga.tps_ok) {
                    if (hw_eq_l) t_unlock_start = 0.0;
                    else if (t_unlock_start == 0.0) {
                        t_unlock_start = now;
                        rx_last_hint_current(&fpga);   // FEC search starts at the saved code rate
                        // lock lost with the signal still there (gain as while locked): fast GI round
                        if (gain_now > -500.0 && gain_lock > -500.0 && gain_now <= gain_lock + GI_FAST_SIG_DB)
                            gi_fast_arm(&gi_fast, fpga.gi_sel);
                    }
                    int sig_present = sig_edge_fired ||
                        (gain_now > -500.0 && gain_lock > -500.0 && gain_now <= gain_lock + GI_FAST_SIG_DB);
                    int fast_gi = -1;
                    double afc_to = 0.0;
                    if (g_rx_stretch > 1.0 && gain_now > -500.0) rx_level_fine(&fpga, gain_now);
                    // narrow channels: a lock beside the signal is none (dvbt_afc.h)
                    int eq_true = hw_eq_l;
                    if (g_rx_stretch > 1.0 && !afc_begin) {
                        const int r = rx_afc_lock(&afc, hw_eq_l, hw_ts_l || (afc.t_eq > 0.0 && tps_since(afc.t_eq)),
                                                  hw_eq_l ? rx_offset_now(&fpga) : 0.0, now);
                        eq_true = r != RX_AFC_NONE;
                        if (r == RX_AFC_AGAIN) {
                            fprintf(stderr, "[afc] equalizer lock at %+lld %+.0f Hz without TPS or packets: once more\n",
                                    (long long)g_rx_afc_hz, afc.bad_hz);
                            fpga_restart_core(&fpga);
                        }
                        if (hw_eq_l && !eq_true && t_afc_false != afc.t_eq) {
                            t_afc_false = afc.t_eq;
                            fprintf(stderr, "[afc] equalizer lock at %+lld Hz without TPS or packets again: not the signal, going on\n",
                                    (long long)g_rx_afc_hz);
                        }
                    }
                    if (g_gi_search_restart || (eq_true && (g_rx_stretch <= 1.0 || afc.proven))) afc_begin = 1;
                    if (!eq_true && !g_gi_search_restart && g_rx_stretch > 1.0 && afc_begin) {
                        long long cf;
                        double cbw;
                        rx_cur_tuning(&cf, &cbw);
                        // from where the LO is: the last lock's offset, or what the lock just lost was on
                        rx_afc_begin(&afc, (double)cf, dvbt_bw_exact_mhz(cbw), (double)g_rx_afc_hz);
                        afc_begin = 0;
                    }
                    if (eq_true || t_gi_search == 0.0 || g_gi_search_restart) {
                        if (g_gi_search_restart) gain_lock = -1000.0;   // retuned: another channel, another level
                        if (eq_true || g_gi_search_restart) gi_fast_stop(&gi_fast);
                        // retuned: the GI in use is a guess (the last one on this channel), try them all once
                        if (g_gi_search_restart && !eq_true && g_rx_stretch <= 1.0) gi_fast_arm_blind(&gi_fast, fpga.gi_sel);
                        t_gi_search = now;
                        g_gi_search_restart = 0;
                        gi_step = 0;
                        double t_log0 = gi_log.t_start;
                        unsigned n_steps = gi_log_end(&gi_log);
                        if (n_steps)
                            fprintf(stderr, "[gi] search ended at t=%.3f after %u steps in %.0f s (%s)\n", now, n_steps,
                                    now - t_log0, eq_true ? "locked" : "search restarted");
                    } else if ((fast_gi = gi_fast_step(&gi_fast, fpga.gi_sel, (int)(st & 1U), sig_present, now)) >= 0) {
                        fprintf(stderr, "[gi] signal present, GI sync not locked with GI %s: trying GI %s (fast)\n",
                                dvbt_tps_gi_str(fpga.gi_sel), dvbt_tps_gi_str(fast_gi));
                        fpga_apply_gi(&fpga, fast_gi);
                        pthread_mutex_lock(&g_web.stats_lock);
                        g_web.gi_sel = fast_gi;
                        pthread_mutex_unlock(&g_web.stats_lock);
                        t_gi_search = now;
                        afc_begin = 1;
                    } else if (g_rx_stretch > 1.0 && rx_afc_step(&afc, (int)(st & 1U), now, &afc_to)) {
                        // narrow channel, GI sync locked and no equalizer lock: off frequency, try beside it
                        gi_fast_stop(&gi_fast);
                        rx_afc_tune(&fpga, llround(afc_to));
                        t_gi_search = now;
                    } else if (gi_fast_active(&gi_fast) && !(st & 1U)) {
                        // a round is running and timing this GI: the slow search waits for it (at most
                        // 4 x GI_FAST_S). A GI that locks gi_sync gets the slow search's full step.
                        t_gi_search = now;
                    } else if (now - t_gi_search >= fmax(fpga.decim3 ? 3.0 * GI_SEARCH_S : GI_SEARCH_S, g_rx_stretch > 1.0 ? 0.2 * g_rx_stretch : 0.0)) {
                        afc_begin = 1;
                        gi_fast_stop(&gi_fast);   // GI sync locked but no equalizer lock: back to the slow search
                        long long cf;
                        double cbw;
                        rx_cur_tuning(&cf, &cbw);
                        RxLastLock last = {0};
                        int have = rx_last_for(cf, cbw, &last);
                        int ng = (fpga.gi_sel + 1) & 3;
                        if (have && (now - t_unlock_start) < RX_LAST_HOLD_S) {
                            ng = last.gi;
                        } else if (have) {
                            ++gi_step;
                            if (gi_step & 1) {          // the other three in turn
                                int k = (gi_step >> 1) % 3, o = 0;
                                for (int g = 0; g < 4; ++g)
                                    if (g != last.gi) { if (o == k) ng = g; ++o; }
                            } else {
                                ng = last.gi;
                            }
                        }
                        if (ng == fpga.gi_sel) {
                            fpga_restart_core(&fpga);
                        } else {
                            int lg = gi_log_step(&gi_log, now);
                            if (lg == GI_LOG_STEP)
                                fprintf(stderr, "[gi] no lock for %.1f s with GI %s: trying GI %s%s%s\n",
                                        now - t_gi_search, dvbt_tps_gi_str(fpga.gi_sel), dvbt_tps_gi_str(ng),
                                        (have && ng == last.gi) ? " (last good)" : "",
                                        (gi_log.steps == GI_LOG_STEPS) ? "; the search goes on, further steps are not logged" : "");
                            else if (lg == GI_LOG_NOTE)
                                fprintf(stderr, "[gi] still no lock at t=%.3f: %u steps in %.0f s\n",
                                        now, gi_log.steps, now - gi_log.t_start);
                            fpga_apply_gi(&fpga, ng);
                            pthread_mutex_lock(&g_web.stats_lock);
                            g_web.gi_sel = ng;
                            pthread_mutex_unlock(&g_web.stats_lock);
                        }
                        t_gi_search = now;
                    }
                }
            }
            if (now - t_last_stat >= 0.5) {
                double dt = now - t_last_stat;
                t_last_stat = now;

                uint32_t st = fpga.regs[REG_STATUS];
                int hw_ts_l = (int)((st >> 16) & 1U);
                int hw_r23  = (int)((st >> 17) & 1U);
                if (hw_ts_l) g_fec_rate_23 = hw_r23;
                // CAP_VER[5]: STATUS[22:20] = code rate in use (0..4), reported while TS-locked
                g_fec_code_act = (hw_ts_l && fpga.all_rates_ok) ? (int)((st >> 20) & 7U) : -1;

                uint32_t cur_ok  = fpga.regs[REG_TS_OK_PKTS];
                uint32_t cur_bad = fpga.regs[REG_TS_BAD_PKTS];
                uint32_t cur_fix = fpga.regs[REG_TS_RS_FIXES];
                uint32_t hw_ok_delta  = hw_counter_delta(cur_ok, prev_hw_ok);
                uint32_t hw_bad_delta = hw_counter_delta(cur_bad, prev_hw_bad);
                tot_hw_ok  += hw_ok_delta;
                tot_hw_bad += hw_bad_delta;
                tot_hw_fix += hw_counter_delta(cur_fix, prev_hw_fix);
                prev_hw_ok = cur_ok; prev_hw_bad = cur_bad; prev_hw_fix = cur_fix;

                uint64_t pkts_delta = ts.ok_pkts - last_rx_pkts;
                last_rx_pkts = ts.ok_pkts;
                double ts_mbps = (double)pkts_delta * 188.0 * 8.0 / dt / 1e6;

                // Track actual decoded-packet progress so a retained HW lock bit without packets times out after 1.5 s
                if (hw_ts_l && (pkts_delta > 0 || hw_ok_delta > 0 || hw_bad_delta > 0)) {
                    g_rx_last_stats = now;
                }
                int eff_locked = hw_ts_l && (g_rx_last_stats > 0.0) && ((now - g_rx_last_stats) <= 1.5 * g_rx_stretch);

                // Last good lock: save tuning + format once the TS has stayed locked a while
                if (eff_locked) {
                    if (t_ts_lock_start == 0.0) t_ts_lock_start = now;
                    if (!last_recorded && (now - t_ts_lock_start) >= RX_LAST_SETTLE_S) {
                        long long cf;
                        double cbw;
                        rx_cur_tuning(&cf, &cbw);
                        int code = (fpga.all_rates_ok) ? (int)((st >> 20) & 7U) : (hw_r23 ? 1 : 0);
                        if (cf > 0 && cbw > 0 && code <= 4) rx_last_record(cf, cbw, fpga.gi_sel, code, g_constel);
                        rx_afc_note(rx_offset_now(&fpga) + (double)g_rx_afc_hz, cf);
                        last_recorded = 1;
                    }
                } else {
                    t_ts_lock_start = 0.0;
                    last_recorded = 0;
                }
                if (!eff_locked) ts_mbps = 0.0;

                struct rusage ru_now;
                getrusage(RUSAGE_SELF, &ru_now);
                double ru_sec = (double)ru_now.ru_utime.tv_sec + (double)ru_now.ru_utime.tv_usec * 1e-6
                              + (double)ru_now.ru_stime.tv_sec + (double)ru_now.ru_stime.tv_usec * 1e-6;
                double proc_cpu_pct = (dt > 1e-6) ? ((ru_sec - last_ru_sec) / dt * 100.0) : 0.0;
                last_ru_sec = ru_sec;

                // /api/perf receiver block (tmpfs) in HW FEC mode too; no Viterbi / pipe stages here
                if (now - t_last_perf >= 0.95) {
                    t_last_perf = now;
                    rx_write_perf_file(eff_locked, (tot_hw_ok > 0) ? tot_hw_ok : ts.ok_pkts, tot_hw_bad, tot_hw_fix,
                                       ts_mbps, ts_mbps * (204.0 / 188.0), 0.0, 0.0, 0, 0, 0,
                                       proc_cpu_pct, ru_now.ru_maxrss);
                }

                pthread_mutex_lock(&g_web.stats_lock);
                g_web.ts_locked        = eff_locked;
                g_web.ok_pkts          = (tot_hw_ok > 0) ? tot_hw_ok : ts.ok_pkts;
                g_web.bad_pkts         = tot_hw_bad;
                g_web.rs_fixes         = tot_hw_fix;
                g_web.ts_mbps          = ts_mbps;
                g_web.fec_mbps         = ts_mbps * (204.0 / 188.0);
                g_web.pipe_slots_used  = 0;
                g_web.pipe_slots_max   = 0;
                g_web.pipe_slots_cap   = 0;
                g_web.pipe_full_stalls = 0;
                g_web.vit_mbps         = 0.0;
                g_web.stage2_mbps      = 0.0;
                g_web.proc_cpu_pct     = proc_cpu_pct;
                g_web.rss_kb           = ru_now.ru_maxrss;
                pthread_mutex_unlock(&g_web.stats_lock);

                if (web_port > 0) {
                    int gi_l = (int)(st & 1U);
                    if (gi_l && pkts_delta == 0 && !tps_unsupported_now(now)) {
                        if (t_gi_stall == 0.0) t_gi_stall = now;
                        if ((now - t_gi_stall) >= 3.0 * g_rx_stretch && (now - t_last_reacq) >= 4.0 * g_rx_stretch) {
                            rx_wd_log(&fpga, "HW-FEC TS", tot_hw_bad);
                            rx_wd_park(&fpga);
                            fpga_restart_core(&fpga);
                            t_last_reacq = now;
                            t_gi_stall = 0.0;
                        }
                    } else {
                        t_gi_stall = 0.0;
                    }
                }
            }
        }

        rx_input_close(&rx_in);
        ts_flush_tx(&ts);
        if (ts.out_file && ts.out_file != stdout) fclose(ts.out_file);
        if (ts.udp_sock >= 0) close(ts.udp_sock);
        RX_CLEANUP_THREADS();
        fpga_close(&fpga);
        fprintf(stderr, "\n=== dvbt_rx_daemon (FPGA-HW-FEC) Summary ===\n"
                        "HW RS(204,188) OK  : %llu pkts | UNCORR: %llu | RS byte fixes: %llu\n",
                (unsigned long long)tot_hw_ok, (unsigned long long)tot_hw_bad, (unsigned long long)tot_hw_fix);
        return (tot_hw_ok > 0 && tot_hw_bad == 0) ? 0 : 1;
    }

    int8_t* cur_buf  = (int8_t*)malloc(CHUNK_PAIRS * 2);
    int8_t* next_buf = (int8_t*)malloc(CHUNK_PAIRS * 2);
    int8_t  pre_buf[VIT_PRE * 2];

    double t_start = now_sec();
    uint64_t total_pairs = 0;

    // Launch 2 parallel NEON Viterbi workers + Stage-2 (Forney + RS + PRBS + UDP/HTTP)
    DualCorePipe* pipe2 = (DualCorePipe*)malloc(sizeof(DualCorePipe));
    pipe_init(pipe2, &ts, web_port, t_start);
    pthread_t vit_tids[NUM_VIT_WORKERS];
    pthread_t stage2_tid;
    for (int w = 0; w < NUM_VIT_WORKERS; ++w) {
        if (pthread_create(&vit_tids[w], NULL, vit_worker_fn, pipe2) != 0) {
            perror("[vit] pthread_create");
            RX_CLEANUP_THREADS();
            fpga_close(&fpga);
            return 1;
        }
    }
    if (pthread_create(&stage2_tid, NULL, stage2_thread_fn, pipe2) != 0) {
        perror("[stage2] pthread_create");
        RX_CLEANUP_THREADS();
        fpga_close(&fpga);
        return 1;
    }

    for (int iter = 0; (bench_iters == 0 || iter < bench_iters) && !g_stop; ++iter) {
        RxInput rx_in;
        g_soft_off = 0;   // new input stream: soft values start on the symbol grid
        memset(&rx_in, 0, sizeof(rx_in));
        rx_in.dma.fd = -1;
        if (direct_dma) {
            // 6 x 32,768 B direct zero-copy FPGA RX DMA blocks:
            // 1 block = 3.34 ms @ 6 MHz (10.0 ms @ 2 MHz) steady-state latency, 20 ms overrun margin!
            if (iio_dma_open(&rx_in.dma, "cf-ad9361-lpc", 0, CHUNK_PAIRS * 2, 6) != 0) {
                fprintf(stderr, "[rx_dma] ERROR: failed to open direct IIO RX DMA (cf-ad9361-lpc, errno=%d)\n", errno);
                break;
            }
            rx_in.use_dma = 1;
            g_rx_direct_dma = 1;
            g_rx_dma_ring_bytes = rx_in.dma.num_blocks * rx_in.dma.block_size;
            iio_dma_set_realtime(40);
            fprintf(stderr, "[rx_dma] Direct zero-copy FPGA RX DMA active: %u x %u B (%.2f ms/blk @ 6 MHz)\n",
                    rx_in.dma.num_blocks, rx_in.dma.block_size,
                    (double)rx_in.dma.block_size / 9818180.0 * 1000.0);
        } else {
            rx_in.fin = (strcmp(in_path, "-") == 0) ? stdin : fopen(in_path, "rb");
            if (!rx_in.fin) { perror("fopen input"); break; }
#ifdef F_SETPIPE_SZ
            if (rx_in.fin == stdin) {
                (void)fcntl(STDIN_FILENO, F_SETPIPE_SZ, 1048576);
                setvbuf(rx_in.fin, NULL, _IONBF, 0); // Direct unbuffered pipe reads
            }
#endif
        }

        int need_reset = (iter > 0) ? 1 : 0;
        int cur_fec_23 = g_fec_rate_23;
        int cur_buf_fec_23 = cur_fec_23;
        int seen_cfg_seq = g_cfg_seq;
        int ph_tries = 0;
        uint64_t next_phase_check_seq = 6; // Wait for Stage-2 to process chunks before shifting phase/rate
        size_t pre_len = 0;
        size_t cur_len = read_soft_pairs(&rx_in, cur_buf, CHUNK_PAIRS, cur_fec_23, 0);

        while (cur_len > 0 && !g_stop) {
            int shift_ph = 0;
            int want_fec_23 = g_fec_rate_23;
            int cur_cfg_seq = g_cfg_seq;
            if (want_fec_23 != cur_fec_23 || cur_cfg_seq != seen_cfg_seq) {
                cur_fec_23 = want_fec_23;
                seen_cfg_seq = cur_cfg_seq;
                ph_tries = 0;
                need_reset = 1;
                pre_len = 0;
            }
            pthread_mutex_lock(&pipe2->mtx);
            uint64_t consumed = pipe2->next_consume;
            uint64_t submitted = pipe2->next_submit;
            pthread_mutex_unlock(&pipe2->mtx);
            if (ts.locked) {
                ph_tries = 0;
                next_phase_check_seq = submitted + (cur_fec_23 ? 6 : 10);
            } else if (consumed >= next_phase_check_seq) {
                if (cur_fec_23) {
                    if (web_port > 0 && ++ph_tries >= 3 && !tps_rate_applied()) {
                        // All 3 rate-2/3 puncture phases tried -> auto-try rate-1/2 (unless TPS gave the rate)
                        g_fec_rate_23 = 0;
                        cur_fec_23 = 0;
                        ph_tries = 0;
                        need_reset = 1;
                        pre_len = 0;
                        next_phase_check_seq = submitted + 10;
                    } else {
                        if (ph_tries >= 3) ph_tries = 0;   // TPS rate 2/3: keep cycling the puncture phase
                        shift_ph = 1;
                        next_phase_check_seq = submitted + 5;
                    }
                } else if (web_port > 0 && !tps_rate_applied()) {
                    // Rate-1/2 unlocked -> auto-try rate-2/3 (unless TPS gave the rate)
                    g_fec_rate_23 = 1;
                    cur_fec_23 = 1;
                    ph_tries = 0;
                    need_reset = 1;
                    pre_len = 0;
                    next_phase_check_seq = submitted + 5;
                }
            }
            size_t next_len = read_soft_pairs(&rx_in, next_buf, CHUNK_PAIRS, cur_fec_23, shift_ph);
            double main_cpu = thread_cpu_s();
            pthread_mutex_lock(&g_pv_mtx);
            g_cpu_main_s = main_cpu;
            pthread_mutex_unlock(&g_pv_mtx);
            size_t post_len = (next_len >= VIT_POST) ? VIT_POST : next_len;
            total_pairs += cur_len;

            // Wait for free pipeline slot (track depth & full-stall events for load testing)
            pthread_mutex_lock(&pipe2->mtx);
            int cur_used = (int)(pipe2->next_submit - pipe2->next_consume);
            if (cur_used > pipe2->max_slots_used) pipe2->max_slots_used = cur_used;
            if (cur_used >= PIPE_SLOTS) pipe2->full_stalls++;
            while ((pipe2->next_submit - pipe2->next_consume) >= PIPE_SLOTS && !g_stop) {
                pthread_cond_wait(&pipe2->can_submit, &pipe2->mtx);
            }
            if (g_stop) {
                pthread_mutex_unlock(&pipe2->mtx);
                break;
            }
            uint64_t seq = pipe2->next_submit;
            PipeSlot* s = &pipe2->slots[seq % PIPE_SLOTS];
            pthread_mutex_unlock(&pipe2->mtx);

            // Pack [pre_overlap | payload | post_lookahead] for stateless parallel Viterbi
            if (pre_len > 0) memcpy(s->soft_xy, pre_buf, pre_len * 2);
            memcpy(s->soft_xy + pre_len * 2, cur_buf, cur_len * 2);
            if (post_len > 0) memcpy(s->soft_xy + (pre_len + cur_len) * 2, next_buf, post_len * 2);
            s->pre_len     = pre_len;
            s->payload_len = cur_len;
            s->post_len    = post_len;
            s->fec_rate_23 = cur_buf_fec_23;
            s->reset_sync  = need_reset;
            need_reset     = 0;

            pthread_mutex_lock(&pipe2->mtx);
            s->state = SLOT_PENDING;
            pipe2->next_submit++;
            pipe2->pairs_processed_hint = total_pairs;
            pthread_cond_signal(&pipe2->can_work);
            pthread_mutex_unlock(&pipe2->mtx);

            // Save trailing VIT_PRE pairs of cur_buf as pre-overlap for next chunk
            if (cur_len >= VIT_PRE) {
                memcpy(pre_buf, cur_buf + (cur_len - VIT_PRE) * 2, VIT_PRE * 2);
                pre_len = VIT_PRE;
            } else {
                size_t keep = (pre_len + cur_len > VIT_PRE) ? (VIT_PRE - cur_len) : pre_len;
                if (keep > 0) memmove(pre_buf, pre_buf + (pre_len - keep) * 2, keep * 2);
                memcpy(pre_buf + keep * 2, cur_buf, cur_len * 2);
                pre_len = keep + cur_len;
            }

            // Swap cur_buf <-> next_buf
            int8_t* tmp = cur_buf;
            cur_buf = next_buf;
            next_buf = tmp;
            cur_len = next_len;
            cur_buf_fec_23 = cur_fec_23;

            // In looped file preview mode (-b 0), pace smoothly to ~4.91 Mbps DVB-T real-time rate
            if (!direct_dma && bench_iters == 0) {
                double target_t = t_start + (double)total_pairs / 4909090.0;
                double rem = target_t - now_sec();
                if (rem > 0.001) {
                    struct timespec ts_slp = {(time_t)rem, (long)((rem - (time_t)rem) * 1e9)};
                    nanosleep(&ts_slp, NULL);
                }
            }
        }

        rx_input_close(&rx_in);
    }

    // Signal EOF and drain workers + Stage-2 cleanly
    pthread_mutex_lock(&pipe2->mtx);
    pipe2->eof = 1;
    pthread_cond_broadcast(&pipe2->can_work);
    pthread_cond_broadcast(&pipe2->can_consume);
    pthread_mutex_unlock(&pipe2->mtx);

    for (int w = 0; w < NUM_VIT_WORKERS; ++w) {
        pthread_join(vit_tids[w], NULL);
    }
    pthread_mutex_lock(&pipe2->mtx);
    pthread_cond_broadcast(&pipe2->can_consume);
    pthread_mutex_unlock(&pipe2->mtx);
    pthread_join(stage2_tid, NULL);

    double t_vit_cpu  = pipe2->t_vit_cpu_total;
    double t_ts_total = pipe2->t_stage2_total;
    pipe_destroy(pipe2);
    free(pipe2);

    ts_flush_tx(&ts);
    if (ts.out_file) fclose(ts.out_file);
    if (ts.udp_sock >= 0) close(ts.udp_sock);
    RX_CLEANUP_THREADS();
#undef RX_CLEANUP_THREADS
    fpga_close(&fpga);
    free(cur_buf);
    free(next_buf);

    double elapsed = now_sec() - t_start;
    double vit_1core_mbps = (t_vit_cpu > 0.0) ? ((double)total_pairs / t_vit_cpu / 1e6) : 0.0;
    double ts_mbps  = (t_ts_total > 0.0)  ? ((double)total_pairs / t_ts_total  / 1e6) : 0.0;
    double full_mbps = (elapsed > 0.0) ? ((double)total_pairs / elapsed / 1e6) : 0.0;
#ifdef __ARM_NEON
    const char* arch = "ARM-NEON-DualCore";
#else
    const char* arch = "Scalar-DualCore";
#endif
    fprintf(stderr,
            "\n=== dvbt_rx_daemon (%s) Summary ===\n"
            "Decoded soft pairs : %llu (%.3f s -> %.2f Mbps sustained | 1-Core-Viterbi=%.2f Mbps, Forney+RS=%.2f Mbps)\n"
            "RS(204,188) OK     : %llu pkts | UNCORR: %llu | RS byte fixes: %llu\n",
            arch, (unsigned long long)total_pairs, elapsed, full_mbps, vit_1core_mbps, ts_mbps,
            (unsigned long long)ts.ok_pkts,
            (unsigned long long)ts.bad_pkts,
            (unsigned long long)ts.rs_bytes);
    fprintf(stderr, "Pre-Viterbi BER   : %.3e (%llu / %llu coded bits)\n",
            g_pv_bits ? (double)g_pv_err / (double)g_pv_bits : 0.0,
            (unsigned long long)g_pv_err, (unsigned long long)g_pv_bits);

    return (ts.ok_pkts > 0 && ts.bad_pkts == 0) ? 0 : 1;
}
