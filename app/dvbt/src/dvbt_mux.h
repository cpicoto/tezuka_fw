// dvbt_mux.h - DVB-T transmitter multiplexer: several input programs -> one MPTS with DVB SI
//
// Each source (the RTMP feed, the repeater PC's spectrum + IAX feed over UDP, ...) is one input MPEG-TS
// program and becomes one output DVB service with its own PCR clock (no re-timing across sources).
// The modulator thread calls mux_next() once per output packet slot (CBR at the channel mux rate);
// ingest threads call mux_source_push(). Header-only; also used by the host tool sim/tb_mux.c.
//
// Output, per service i: PMT pid_base, first video pid_base+1 (carries the PCR), audio pid_base+2,
// pid_base+4, +5 ... (pid_base+3 is skipped: for service 1, base 0x640, it is the WW7T data PID 0x643).
// Service 1 therefore keeps the single-program layout receivers already know (SID 435, PMT 0x640,
// V 0x641, A 0x642, data 0x643).
//
// Tables: PAT/PMT every 100 ms, SDT / NIT / EIT p/f every 500 ms, TDT / TOT every 5 s (only once the
// clock is synced), WW7T directory (table 0xFD on 0x643) every 1 s.
//
// PCR: per source clock recovery. The source's PCR is fitted against packet arrival time (least-squares
// slope for the clock rate, lower envelope for the offset, so network jitter only ever adds delay), the
// output clock rate is steered like a PLL (no rate jumps), and every output PCR is the output slot
// time mapped into the source clock.
// The output PCR therefore follows the CBR output position exactly (no jitter from the network or the
// queue) while staying on the source's own time base, so its PTS / DTS are untouched. PCR-only packets
// are inserted when a source sends PCRs less often than every 30 ms (DVB limit 40 ms).
//
// Auxiliary input (repeater): one more input TS (a UDP / RTP endpoint, or the built-in looping test card)
// whose first video and first audio are merged into service 1 itself, not carried as a service of their
// own. PID policy (see doc/dvbt_repeater_dev.md):
//   - aux audio (AllStar)  -> 0x645, always;
//   - aux video            -> 0x641 while the input (source 0) has no video on 0x641 (no input signal, or
//                             a program without video), else 0x644 next to the retransmitted input video;
//   - clock: the input's PCR while the input is present; the aux input's PCR (on its video PID, or 0x64E)
//            while it is not. Aux PTS / DTS are mapped into the input's time base while the input owns
//            the clock (both clocks are recovered against the board's monotonic clock), so one program
//            has one PCR. A clock-owner change sets discontinuity_indicator on the next PCR.
//   - with the aux input on, the input's own audio PIDs are 0x642, 0x646, 0x647, 0x648 (0x644 / 0x645 are
//     reserved for the aux streams).
//
// Link audio (images with an AllStarLink node, package/asl3-node): the board's own node sends its audio as
// MPEG-1 layer II frames (mux_link_push()). While they arrive they are the audio on 0x645, in the place of
// the aux input's audio; the aux video stays. Audio only, so it follows whichever input owns the clock, and
// owns it itself (PCR on 0x64E, the board's clock) only when nothing else is there. It never makes the
// transmitter transmit: like every input it is only read by mux_next() while something else keyed it.
// Every layout change re-sends PAT / PMT before any media of the new layout; the PMT version is bumped
// by the content signature like any other table change.
#ifndef DVBT_MUX_H
#define DVBT_MUX_H

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include "dvbt_rtmutex.h"
#include "dvbt_si.h"
#include "dvbt_codec.h"

#define MUX_MAX_SRC     4
#define MUX_MAX_ES      8
#define MUX_Q_PKTS      4096        // per source (~1.3 s at 4.5 Mbit/s)
#define MUX_Q_MAX_NS    500000000LL // drop oldest beyond 500 ms of queued input (at ingest)
#define MUX_Q_EXPIRE_NS 1500000000LL // scheduler: drop packets this far behind the output slot clock
                                     // (> MUX_Q_MAX_NS + the slot clock's max lead over real time, 1 s)
#define MUX_RUN_NS      2000000000LL
// A narrow channel takes its packets in bursts far apart (a DVB-T2 frame lasts 0.97 s at 62.5 kHz) and queues them
// long before they go out. mux_set_hold() tells how long a packet may wait for that; the limits above and the
// output PCR allow for it. The tables and the PCR-only packets get these shares of a channel of a few packets/s:
#define MUX_NB_PAT_SLOTS 20          // PAT + PMT: at most one pair in this many packets
#define MUX_NB_SDT_SLOTS 100         // SDT, NIT and EIT
#define MUX_NB_TDT_SLOTS 400
#define MUX_NB_DIR_SLOTS 200         // WW7T directory
#define MUX_NB_PCR_SLOTS 10          // PCR-only packets
#define MUX_NB_SLOW_BPS  10000       // ... half as many in a channel slower than this, where Codec 2 voice takes 70 %
#define MUX_NB_SI_SLOTS  12          // mux_set_hold() callers add this: all the tables at once, ahead of the media
#define MUX_DATA_PID    0x0643
#define MUX_CS_N        64           // recent PCR samples for the offset envelope
#define MUX_CS_BLK      32           // 2 s blocks for the clock-rate fit (64 s)
#define MUX_PCR_GAP_NS  30000000LL   // insert a PCR-only packet after 30 ms without a PCR
#define MUX_PLL_TAU     20.0         // s: offset error is corrected through the rate over ~20 s
#define MUX_DK_MAX      2e-6         // max change of the output clock rate: 2 ppm per second
#define MUX_PCR_WRAP    ((double)(1ULL << 33) * 300.0)
#define MUX_MAIN_VPID   0x0641       // service 1 video (the input's, or the aux video when the input has none)
#define MUX_AUX_VPID    0x0644       // aux video while the input video is on 0x641
#define MUX_AUX_APID    0x0645       // aux audio (AllStar)
#define MUX_AUX_PCRPID  0x064E       // aux PCR-only PID (aux owns the clock and its PCR is not on an ES)
#define MUX_PTS_WRAP    8589934592.0 // 2^33
#define MUX_LINK_FRAME_NS 24000000LL // link audio: 1152 samples at 48 kHz
#define MUX_LINK_PES    3            // ... frames in one PES packet
#define MUX_LINK_LEAD_NS 300000000LL // ... PTS this long after the packet's output slot (set again when it is
                                     // below MIN or above MAX: the slot clock runs up to 1 s ahead of arrivals)
#define MUX_LINK_LEAD_MIN 100000000LL
#define MUX_LINK_LEAD_MAX 600000000LL
#define MUX_LINK_Q      256          // ... queued packets (about 3.5 s: a narrow channel takes them in bursts)
#define MUX_LINK_MIN_BPS 160000      // ... a channel below this cannot carry it next to the tables: left out
#define MUX_OVF_GAP_NS  2000000000LL // an overload episode ends this long after its last capacity drop
#define MUX_OVF_MIN_NS  3000000000LL // ... and is flagged (status, access log) once it has lasted this long

typedef struct { uint8_t pkt[188]; int64_t t_ns; } MuxQPkt;

typedef struct {
    uint16_t in_pid, out_pid;
    uint8_t  type;
    uint8_t  is_video, is_audio, is_data;
    uint8_t  desc[64];
    uint16_t desc_len;
    int      audio_index;            // 0.. among the source's audio streams
    uint64_t out_pkts;
    uint64_t drop_pkts;              // packets of this stream not sent (output full, or no output PID)
    int      in_cc;                  // last input continuity counter (-1 = none yet)
} MuxEs;

// PSI section reassembly for one input PID (sections may span packets)
typedef struct { uint8_t buf[1024]; int len, need; } MuxSecAsm;

// section boundary tracking on an output PID (no bytes kept): open while a section is incomplete
typedef struct { int rem; uint8_t hdr[3]; int hn; } MuxSecTrk;

typedef struct {
    // ---- configuration (under Mux.lock) ----
    int      enabled;
    char     kind[8];                // "rtmp", "udp", "tcp"
    int      port;
    char     key[48];
    uint16_t sid, lcn, pid_base;
    int      priority;               // 1 = never rate-capped (service 1)
    int      cap_kbps;               // > 0: token-bucket cap for non-priority sources
    char     name[49];               // service name ("" -> derived from the callsign)
    char     provider[33];
    char     ev_name[48], ev_text[96];
    char     audio_lang[4][4];
    char     audio_label[4][16];
    // ---- runtime (under lock) ----
    pthread_mutex_t lock;
    MuxQPkt* q;
    int      q_head, q_count;
    uint16_t in_pmt_pid;             // from the source PAT (first program)
    int      in_pmt_ver;             // -1 until parsed
    uint32_t in_pmt_crc;             // CRC of the PMT section the ES map was built from (0 = none)
    MuxSecAsm psi_asm[2];            // [0] PAT, [1] PMT
    uint16_t in_pcr_pid, out_pcr_pid;
    int      n_es;
    MuxEs    es[MUX_MAX_ES];
    int      map_gen;                // bumps whenever the ES map changes
    int      sess_gen;               // bumps when the source restarts (a new publisher session)
    int64_t  last_rx_ns;
    int64_t  hold_ns;                // mux_set_hold(): 0 but in the narrow channels
    int      disc_pending;           // set the discontinuity flag on the next PCR (source restart)
    double   tokens_bits;
    int64_t  tok_ns;
    // stats
    uint64_t in_pkts, out_pkts, drop_pkts, cap_skips, pcr_count, pcr_inserted, cs_resets, in_cc_err;
    int64_t  delay_max_ns, delay_sum_ns;
    // overload: packets dropped because the output has no room for them (queue full or too old). These
    // are the drops a too-slow output mode causes; drop_pkts also counts them, with the other causes
    // (a PMT change flushing the queue, PIDs without an output PID, unmapped aux time stamps).
    uint64_t ovf_pkts, ovf_other_pkts, ovf_episodes;   // ovf_other: PIDs outside the ES map (per-ES otherwise)
    int64_t  ovf_t0_ns, ovf_last_ns;                   // current / last episode: first and latest drop
    // clock recovery (under lock): samples of (unwrapped input PCR in ns, arrival ns)
    double   cs_x[MUX_CS_N], cs_y[MUX_CS_N];
    int      cs_n, cs_head;
    double   cs_k, cs_kest, cs_off, cs_off_target;   // model: t_arrival = cs_off + cs_k * pcr_ns
    int      cs_locked;
    int64_t  cs_upd_ns;
    double   pcr_wraps;                       // input PCR unwrap: number of 2^33*300 wraps
    double   blk_x0, blk_min, blk_minx;       // current 2 s block: start, min(arrival - pcr) and where
    int      blk_n;
    double   bx[32], bo[32];                  // block minima (x, arrival - pcr)
    int      bn, bhead;
    double   pcr_last_raw;
    int64_t  last_pcr_slot_ns;                // output slot time of the last PCR we emitted
    double   pcr_err_max_ns;                  // |restamped - model| seen at lock time (diagnostic)
    // aux input support
    int      is_aux;                          // this is Mux.aux.s (merged into service 1)
    int      no_audio;                        // aux: the link audio has taken its audio PID
    int      reserve_aux;                     // source 0 with the aux input or link audio on: audio avoids 0x644 / 0x645
    uint16_t aux_vpid;                        // aux: output PID of its video (0x641 or 0x644, by layout)
} MuxSource;

// Auxiliary input merged into service 1 (configuration under Mux.lock, runtime under s.lock)
typedef struct {
    int       enabled;                        // aux input on (mux mode only)
    int       cap_kbps;                       // > 0: token-bucket cap (it is never priority anyway)
    char      lang[4];                        // ISO 639 language of the aux audio ("" = keep the source's)
    char      label[16];                      // label of the aux audio in the WW7T directory
    int       port;                           // UDP listen port of the endpoint (0 = no endpoint)
    char      group[16];                      // optional IPv4 multicast group to join ("" = unicast)
    int       testcard;                       // play the test card while the endpoint sends nothing
    int       card_hevc;                      // the test card as H.265 (aux_testcard_hevc.ts), else H.264
    char      origin[12];                     // "endpoint", "testcard" or "" (ingest thread, under s.lock)
    MuxSource s;                              // queue, PSI parser and clock recovery of the aux TS
    uint64_t  pts_mapped, unmapped_drops, pcr_stripped;
    // test card status (ingest thread, under Mux.lock)
    int       card_ok;
    char      card_path[64];
    double    card_kbps, card_loop_s;
    uint64_t  ep_datagrams, ep_rtp;           // endpoint datagrams received, of which RTP
} MuxAux;

// Audio of the board's AllStarLink node (all under its lock)
typedef struct {
    pthread_mutex_t lock;
    int64_t   last_rx_ns;                     // arrival of the last frame
    int64_t   next_ns;                        // board time of the next frame
    int64_t   pes_ns;                         // board time of the first frame in pes[]
    uint8_t   pes[14 + MUX_LINK_PES * 1152];
    int       pes_len, pes_frames;
    struct { uint8_t pkt[188]; int64_t t_ns, pes_ns; } q[MUX_LINK_Q];   // pes_ns: board time of the PES packet that starts here, or 0
    int       q_head, q_count;
    uint64_t  frames, bad_frames, out_pkts, drop_pkts;
    int64_t   shift_ns;                       // PTS - pes_ns
    int64_t   last_pcr_slot_ns;               // while it owns the clock
    int       disc_pending;
    int64_t   hold_ns;                        // mux_set_hold()
} MuxLink;

typedef struct {
    pthread_mutex_t lock;
    int        enabled;
    int        n_src;
    MuxSource  src[MUX_MAX_SRC];
    uint16_t   tsid, onid, network_id;
    char       network_name[33];
    int        default_src;
    int        default_audio;        // index into the default source's audio streams
    uint16_t   default_audio_pid;    // 0 = by default_audio; else this output PID is the default audio of
                                     // service 1 (listed first in its PMT, default in the WW7T directory)
    MuxAux     aux;                  // auxiliary input merged into service 1
    MuxLink    link;                 // audio of the board's AllStarLink node
    // service 1 layout with the aux input (mux thread, under lock); see the header comment
    int        lay_main, lay_main_video, lay_aux, lay_owner_aux, lay_link, lay_owner_link;
    int        aux_map_gen_sent;
    SiDelivery dv;
    int        muxrate_bps;
    int64_t    hold_ns;              // mux_set_hold() (mod thread)
    // output state (mod thread)
    uint8_t    cc[8192];
    uint8_t    pend[64][188];
    int        pend_head, pend_count;
    int64_t    slot;
    int64_t    next_pat, next_sdt, next_nit, next_eit, next_tdt, next_dir;
    // table versions + content signatures (CRC of the last body) for automatic version bumps
    uint8_t    ver_pat, ver_pmt[MUX_MAX_SRC], ver_sdt, ver_nit, ver_eit[MUX_MAX_SRC][2], ver_dir;
    uint32_t   sig_pat, sig_pmt[MUX_MAX_SRC], sig_sdt, sig_nit, sig_eit[MUX_MAX_SRC][2], sig_dir;
    // output stats
    uint64_t   out_pkts, null_pkts, si_pkts, data_pkts;
    char       callsign[32];
    char       device[33];                    // the device name the owner has set ("" = none): for the default names below
    int        map_gen_sent[MUX_MAX_SRC];   // ES map generation last signalled in a PMT
    int        pend_remap;                  // the pending SI holds a changed PMT: media waits behind it
    // WW7T directory: built on its timer, sent only at a section boundary of PID 0x643
    uint8_t    dir_sec[188];
    size_t     dir_len;
    MuxSecTrk  data_trk;                    // forwarded sections on 0x643
    int64_t    data_trk_ns;                 // slot time of the last forwarded 0x643 packet
    int        data_trk_sess;               // source 1's session the open section belongs to
} Mux;

#define MUX_DATA_SEC_STALE_NS 500000000LL   // an unfinished 0x643 section older than this is abandoned

// ------------------------------------------------------------------------------------------------
static inline int64_t mux_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static inline void mux_init(Mux* m) {
    memset(m, 0, sizeof(*m));
    rt_mutex_init(&m->lock);
    m->tsid = 435; m->onid = 435; m->network_id = 435;
    snprintf(m->network_name, sizeof(m->network_name), "TEZUKA");
    for (int i = 0; i < MUX_MAX_SRC; ++i) {
        MuxSource* s = &m->src[i];
        rt_mutex_init(&s->lock);
        s->q = (MuxQPkt*)calloc(MUX_Q_PKTS, sizeof(MuxQPkt));
        s->in_pmt_ver = -1;
        s->sid = (uint16_t)(435 + i);
        s->lcn = (uint16_t)(1 + i);
        s->pid_base = (uint16_t)(0x640 + 0x10 * i);
        s->priority = (i == 0);
        snprintf(s->provider, sizeof(s->provider), "TEZUKA");
    }
    rt_mutex_init(&m->link.lock);
    {
        MuxSource* a = &m->aux.s;
        rt_mutex_init(&a->lock);
        a->q = (MuxQPkt*)calloc(MUX_Q_PKTS, sizeof(MuxQPkt));
        a->in_pmt_ver = -1;
        a->is_aux = 1;
        a->aux_vpid = MUX_MAIN_VPID;
        a->pid_base = 0x640;
        snprintf(m->aux.lang, sizeof(m->aux.lang), "eng");
        snprintf(m->aux.label, sizeof(m->aux.label), "AllStar");
        m->aux.port = 5010;
        m->aux.testcard = 1;
    }
    m->ver_pat = 1; m->ver_sdt = 1; m->ver_nit = 1; m->ver_dir = 1;
}

static inline int mux_is_video(uint8_t t) { return t == 0x01 || t == 0x02 || t == 0x10 || t == 0x1B || t == 0x24; }
static inline int mux_is_audio(uint8_t t, const uint8_t* d, int dl) {
    if (t == 0x03 || t == 0x04 || t == 0x0F || t == 0x11 || t == 0x81 || t == 0x87) return 1;
    if (t == 0x06) {   // PES private data: AC-3 / E-AC-3 / AAC descriptors mark audio, and the registration of Codec 2 voice
        for (int i = 0; i + 1 < dl; i += 2 + d[i + 1])
            if (d[i] == 0x6A || d[i] == 0x7A || d[i] == 0x7C ||
                (d[i] == 0x05 && d[i + 1] >= 4 && i + 6 <= dl && memcmp(&d[i + 2], "WC2A", 4) == 0)) return 1;
    }
    return 0;
}

// Copy only whole descriptors from a descriptor loop into dst (at most cap bytes); returns the bytes copied.
// A descriptor that does not fit, or that the loop truncates, ends the copy.
static inline int mux_copy_desc(uint8_t* dst, int cap, const uint8_t* src, int len) {
    int o = 0;
    for (int d = 0; d + 2 <= len; ) {
        int dl = 2 + src[d + 1];
        if (d + dl > len || o + dl > cap) break;
        memcpy(dst + o, src + d, (size_t)dl);
        o += dl; d += dl;
    }
    return o;
}

// Output PIDs per service (base = pid_base): +0 PMT, +1 video, +2 +4..+8 audio (+3 is 0x643 for service 1),
// +9..+0xE other streams, +0xF PCR-only. The next service starts at base + 0x10, so they never overlap.
#define MUX_OTHER_PIDS 6

// Build the output ES map for a source from its parsed PMT (under s->lock). A stream with no free output
// PID gets out_pid 0: it is left out of the PMT and its packets are dropped.
// The aux input: its first video goes on aux_vpid (set by the layout), its first audio on 0x645; nothing
// else is carried. PCR on neither: PCR-only PID 0x64E (used only while the aux input owns the clock).
static inline void mux_map_aux_es(MuxSource* s) {
    int have_video = 0, have_audio = 0;
    for (int i = 0; i < s->n_es; ++i) {
        MuxEs* e = &s->es[i];
        e->is_video = (uint8_t)(!have_video && mux_is_video(e->type));
        e->is_audio = (uint8_t)(!e->is_video && !have_audio && mux_is_audio(e->type, e->desc, e->desc_len));
        e->is_data = 0;
        e->audio_index = 0;
        e->out_pid = e->is_video ? s->aux_vpid : e->is_audio && !s->no_audio ? MUX_AUX_APID : 0;
        if (e->is_video) have_video = 1;
        if (e->is_audio) have_audio = 1;
    }
    s->out_pcr_pid = 0;
    for (int i = 0; i < s->n_es; ++i)
        if (s->es[i].in_pid == s->in_pcr_pid) s->out_pcr_pid = s->es[i].out_pid;
    if (!s->out_pcr_pid && s->in_pcr_pid != 0x1FFF) s->out_pcr_pid = MUX_AUX_PCRPID;
    s->map_gen++;
}

static inline void mux_map_es(MuxSource* s, int is_first_service) {
    if (s->is_aux) { mux_map_aux_es(s); return; }
    int next_audio = 0, next_other = 0;
    int have_video = 0;
    static const uint16_t audio_pids_std[] = {2, 4, 5, 6, 7, 8};
    static const uint16_t audio_pids_aux[] = {2, 6, 7, 8};        // 0x644 / 0x645 belong to the aux input
    const int reserve = is_first_service && s->reserve_aux;
    const uint16_t* audio_pids = reserve ? audio_pids_aux : audio_pids_std;
    const int n_audio_pids = reserve ? 4 : 6;
    for (int i = 0; i < s->n_es; ++i) {
        MuxEs* e = &s->es[i];
        e->is_video = (uint8_t)(!have_video && mux_is_video(e->type));
        e->is_audio = (uint8_t)mux_is_audio(e->type, e->desc, e->desc_len);
        int ww7t = 0;
        for (int k = 0; k + 6 <= e->desc_len && k + 2 + e->desc[k + 1] <= e->desc_len; k += 2 + e->desc[k + 1])
            if (e->desc[k] == 0x05 && e->desc[k + 1] >= 4 && memcmp(&e->desc[k + 2], "WW7T", 4) == 0) ww7t = 1;
        e->is_data = (uint8_t)(!e->is_video && !e->is_audio && (ww7t || e->in_pid == MUX_DATA_PID));
        e->out_pid = 0;
        if (e->is_video) { e->out_pid = (uint16_t)(s->pid_base + 1); have_video = 1; }
        else if (e->is_audio && next_audio < n_audio_pids) { e->audio_index = next_audio; e->out_pid = (uint16_t)(s->pid_base + audio_pids[next_audio++]); }
        else if (e->is_data && is_first_service) e->out_pid = MUX_DATA_PID;
        else if (next_other < MUX_OTHER_PIDS) e->out_pid = (uint16_t)(s->pid_base + 9 + next_other++);
        if (e->is_audio && !e->out_pid) e->is_audio = 0;
    }
    s->out_pcr_pid = 0;
    for (int i = 0; i < s->n_es; ++i)
        if (s->es[i].in_pid == s->in_pcr_pid) s->out_pcr_pid = s->es[i].out_pid;
    if (!s->out_pcr_pid && s->in_pcr_pid != 0x1FFF) s->out_pcr_pid = (uint16_t)(s->pid_base + 0xF);  // PCR-only PID
    s->map_gen++;
}

static inline void mux_parse_section(MuxSource* s, const uint8_t* sec, int len, uint16_t pid, int first_service) {
    if (len < 12 || si_crc32(sec, (size_t)len) != 0) return;
    if (pid == 0 && sec[0] == 0x00) {
        for (int i = 8; i + 4 <= len - 4; i += 4) {
            uint16_t prog = (uint16_t)((sec[i] << 8) | sec[i + 1]);
            uint16_t pmt = (uint16_t)(((sec[i + 2] & 0x1F) << 8) | sec[i + 3]);
            if (prog != 0) {
                if (pmt != s->in_pmt_pid) { s->in_pmt_pid = pmt; s->in_pmt_ver = -1; s->in_pmt_crc = 0; s->psi_asm[1].need = 0; }
                break;
            }
        }
    } else if (s->in_pmt_pid && pid == s->in_pmt_pid && sec[0] == 0x02) {
        // compare the content (its CRC), not only the version: a new publisher may reuse PID and version
        uint32_t crc = ((uint32_t)sec[len - 4] << 24) | ((uint32_t)sec[len - 3] << 16) | ((uint32_t)sec[len - 2] << 8) | sec[len - 1];
        if (s->in_pmt_crc && crc == s->in_pmt_crc) return;
        s->in_pmt_crc = crc;
        // remember the old stream list: queued packets belong to it
        int old_n = s->n_es;
        uint32_t old_key[MUX_MAX_ES];
        for (int k = 0; k < old_n; ++k) old_key[k] = ((uint32_t)s->es[k].in_pid << 8) | s->es[k].type;
        s->in_pmt_ver = (sec[5] >> 1) & 0x1F;
        s->in_pcr_pid = (uint16_t)(((sec[8] & 0x1F) << 8) | sec[9]);
        int pil = ((sec[10] & 0x0F) << 8) | sec[11];
        int i = 12 + pil, end = len - 4;
        s->n_es = 0;
        while (i + 5 <= end && s->n_es < MUX_MAX_ES) {
            MuxEs* e = &s->es[s->n_es];
            memset(e, 0, sizeof(*e));
            e->in_cc = -1;
            e->type = sec[i];
            e->in_pid = (uint16_t)(((sec[i + 1] & 0x1F) << 8) | sec[i + 2]);
            int esl = ((sec[i + 3] & 0x0F) << 8) | sec[i + 4];
            if (i + 5 + esl > end) break;
            e->desc_len = (uint16_t)mux_copy_desc(e->desc, (int)sizeof(e->desc), &sec[i + 5], esl);
            s->n_es++;
            i += 5 + esl;
        }
        // a different stream list (PIDs or stream types): the queued packets were sent under the old PMT
        // and could be a different stream or codec on a reused PID, so they are dropped, not remapped
        int changed = (old_n != s->n_es);
        for (int k = 0; !changed && k < old_n; ++k)
            changed = (old_key[k] != (((uint32_t)s->es[k].in_pid << 8) | s->es[k].type));
        if (old_n > 0 && changed && s->q_count > 0) {
            s->drop_pkts += (uint64_t)s->q_count;
            s->q_head = 0; s->q_count = 0;
            s->disc_pending = 1;
        }
        mux_map_es(s, first_service);
    }
}

// append payload bytes to a PSI section being assembled; parses every section that completes
static inline void mux_asm_bytes(MuxSource* s, MuxSecAsm* a, const uint8_t* d, int n, uint16_t pid, int first) {
    int i = 0;
    while (i < n && a->need > 0) {
        if (a->len < 3) {                                       // header: learn the section length
            a->buf[a->len++] = d[i++];
            if (a->len == 3) {
                int tot = 3 + (((a->buf[1] & 0x0F) << 8) | a->buf[2]);
                if (tot > (int)sizeof(a->buf) || tot < 12) { a->need = 0; a->len = 0; return; }
                a->need = tot;
            }
            continue;
        }
        int k = a->need - a->len;
        if (k > n - i) k = n - i;
        memcpy(a->buf + a->len, d + i, (size_t)k);
        a->len += k; i += k;
        if (a->len == a->need) {
            mux_parse_section(s, a->buf, a->len, pid, first);
            a->need = 0; a->len = 0;
            if (i < n && d[i] != 0xFF) a->need = 3;            // another section follows in this packet
        }
    }
}

// one input PAT / PMT packet (under s->lock); sections may span several packets
static inline void mux_parse_psi(MuxSource* s, const uint8_t* p, uint16_t pid, int first_service) {
    MuxSecAsm* a = &s->psi_asm[pid == 0 ? 0 : 1];
    int afc = (p[3] >> 4) & 3, off = 4;
    if (afc == 0 || afc == 2) return;
    if (afc == 3) off += 1 + p[4];
    if (off >= 188) return;
    const uint8_t* d = p + off;
    int n = 188 - off;
    if (p[1] & 0x40) {                                          // PUSI: pointer field
        int ptr = d[0];
        if (1 + ptr > n) { a->need = 0; a->len = 0; return; }
        if (a->need > 0) mux_asm_bytes(s, a, d + 1, ptr, pid, first_service);   // tail of the previous one
        a->need = 3; a->len = 0;
        mux_asm_bytes(s, a, d + 1 + ptr, n - 1 - ptr, pid, first_service);
    } else if (a->need > 0) {
        mux_asm_bytes(s, a, d, n, pid, first_service);
    }
}

// section boundary tracking on an output PID: feed every forwarded packet of that PID
static inline void mux_trk_bytes(MuxSecTrk* t, const uint8_t* d, int n) {
    int i = 0;
    while (i < n) {
        if (t->rem > 0) { int k = (n - i < t->rem) ? n - i : t->rem; t->rem -= k; i += k; continue; }
        if (t->hn == 0 && d[i] == 0xFF) return;                // stuffing to the end of the packet
        t->hdr[t->hn++] = d[i++];
        if (t->hn == 3) { t->rem = ((t->hdr[1] & 0x0F) << 8) | t->hdr[2]; t->hn = 0; }
    }
}

static inline void mux_trk_packet(MuxSecTrk* t, const uint8_t* p) {
    int afc = (p[3] >> 4) & 3, off = 4;
    if (afc == 0 || afc == 2) return;
    if (afc == 3) off += 1 + p[4];
    if (off >= 188) return;
    const uint8_t* d = p + off;
    int n = 188 - off;
    if (p[1] & 0x40) {
        int ptr = d[0];
        if (1 + ptr > n) { t->rem = 0; t->hn = 0; return; }
        mux_trk_bytes(t, d + 1, ptr);                           // finishes the previous section
        t->rem = 0; t->hn = 0;
        mux_trk_bytes(t, d + 1 + ptr, n - 1 - ptr);
    } else if (t->rem > 0 || t->hn > 0) {
        mux_trk_bytes(t, d, n);
    }
}

static inline int mux_trk_open(const MuxSecTrk* t) { return t->rem > 0 || t->hn > 0; }

// ---- clock recovery ---------------------------------------------------------------------------
static inline int mux_pcr_get(const uint8_t* p, uint64_t* pcr);

// add one (input PCR, arrival) sample (under s->lock). Model: t_arrival = cs_off + cs_k * pcr_ns.
// Clock recovery like a PLL, so the output PCR rate never jumps:
//  - cs_kest: source clock rate from a straight line through per-block minimum delays (2 s blocks, up to
//    64 s); the minimum of each block discards network jitter, the long baseline gives < 1 ppm.
//  - offset error e = lower envelope of the recent samples (least-delayed packet) - model offset.
//  - the model rate cs_k steers toward cs_kest + e / MUX_PLL_TAU, changing by at most MUX_DK_MAX per
//    second; the model stays continuous at every update. Locks on the first PCR with rate 1.
static inline void mux_cs_sample(MuxSource* s, uint64_t pcr27, int64_t t_ns) {
    double raw = (double)pcr27;
    if (s->cs_n && raw + MUX_PCR_WRAP / 2 < s->pcr_last_raw) s->pcr_wraps += 1.0;   // PCR wrapped
    s->pcr_last_raw = raw;
    double x = (raw + s->pcr_wraps * MUX_PCR_WRAP) / 0.027;                       // ns on the source clock
    double y = (double)t_ns;
    if (s->cs_locked && fabs(y - (s->cs_off + s->cs_k * x)) > 5e8 + (double)s->hold_ns) {             // jump: restart
        s->cs_n = 0; s->cs_head = 0; s->bn = 0; s->bhead = 0; s->blk_n = 0;   // the rings refill from 0
        s->cs_locked = 0; s->disc_pending = 1; s->cs_resets++;
    }
    s->cs_x[s->cs_head] = x; s->cs_y[s->cs_head] = y;
    s->cs_head = (s->cs_head + 1) % MUX_CS_N;
    if (s->cs_n < MUX_CS_N) s->cs_n++;
    // per-block minimum of (arrival - pcr) -> source clock rate estimate
    double d0 = y - x;
    if (s->blk_n == 0) { s->blk_x0 = x; s->blk_min = d0; s->blk_minx = x; }
    else if (d0 < s->blk_min) { s->blk_min = d0; s->blk_minx = x; }
    s->blk_n++;
    if (x - s->blk_x0 >= 2e9) {
        s->bx[s->bhead] = s->blk_minx; s->bo[s->bhead] = s->blk_min;
        s->bhead = (s->bhead + 1) % MUX_CS_BLK;
        if (s->bn < MUX_CS_BLK) s->bn++;
        s->blk_n = 0;
        if (s->bn >= 3) {
            double xr = s->bx[(s->bhead + MUX_CS_BLK - 1) % MUX_CS_BLK], sx = 0, so = 0, sxx = 0, sxo = 0;
            for (int i = 0; i < s->bn; ++i) { double u = s->bx[i] - xr, v = s->bo[i]; sx += u; so += v; sxx += u * u; sxo += u * v; }
            double n = (double)s->bn, den = n * sxx - sx * sx;
            double drift = (den > 0) ? (n * sxo - sx * so) / den : 0.0;
            if (drift > 300e-6) drift = 300e-6;
            if (drift < -300e-6) drift = -300e-6;
            s->cs_kest = 1.0 + drift;
        }
    }
    if (!s->cs_locked) {
        s->cs_k = 1.0; s->cs_kest = 1.0;
        s->cs_off = y - x; s->cs_locked = 1; s->cs_upd_ns = t_ns;
        return;
    }
    double env = 1e300;
    for (int i = 0; i < s->cs_n; ++i) { double o = s->cs_y[i] - s->cs_k * s->cs_x[i]; if (o < env) env = o; }
    s->cs_off_target = env;
    double e = env - s->cs_off;                             // > 0: packets arrive later than the model
    double kt = s->cs_kest + e / (MUX_PLL_TAU * 1e9);
    if (kt > s->cs_kest + 50e-6) kt = s->cs_kest + 50e-6;
    if (kt < s->cs_kest - 50e-6) kt = s->cs_kest - 50e-6;
    double dt = (double)(t_ns - s->cs_upd_ns) * 1e-9;
    double dkmax = MUX_DK_MAX * (dt > 0 ? dt : 0);
    double dk = kt - s->cs_k;
    if (dk > dkmax) dk = dkmax;
    if (dk < -dkmax) dk = -dkmax;
    double cur = s->cs_off + s->cs_k * x;                   // keep the model continuous at this point
    s->cs_k += dk;
    s->cs_off = cur - s->cs_k * x;
    s->cs_upd_ns = t_ns;
}

// output PCR (27 MHz, wrapped) for a packet leaving at t_slot_ns. It runs hold_ns late, as the packets do: their
// time stamps would otherwise be in the past when they arrive.
static inline uint64_t mux_cs_pcr(const MuxSource* s, int64_t t_slot_ns) {
    double x = ((double)(t_slot_ns - s->hold_ns) - s->cs_off) / s->cs_k;      // ns on the source clock
    double p = fmod(x * 0.027, MUX_PCR_WRAP);
    if (p < 0) p += MUX_PCR_WRAP;
    return (uint64_t)llround(p) % (uint64_t)MUX_PCR_WRAP;
}

// ---- overload accounting ------------------------------------------------------------------------
// One queued packet is dropped because the output cannot carry it (caller holds s->lock; p is the packet,
// t_ns the ingest or slot time of the drop). Counted per source and per elementary stream, and grouped
// into episodes so a status flag and a log entry can say "the output is too slow for this input".
static inline void mux_drop_ovf(MuxSource* s, const uint8_t* p, int64_t t_ns) {
    uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
    MuxEs* e = NULL;
    for (int k = 0; k < s->n_es; ++k) if (s->es[k].in_pid == pid) { e = &s->es[k]; break; }
    if (e) e->drop_pkts++; else s->ovf_other_pkts++;
    s->drop_pkts++;
    s->ovf_pkts++;
    if (!s->ovf_last_ns || t_ns - s->ovf_last_ns > MUX_OVF_GAP_NS + s->hold_ns) { s->ovf_t0_ns = t_ns; s->ovf_episodes++; }
    if (!s->ovf_last_ns || t_ns > s->ovf_last_ns) s->ovf_last_ns = t_ns;
}

// Overload state of a source at time now (caller holds s->lock): 1 while it has been dropping for at least
// MUX_OVF_MIN_NS and the last drop is no older than MUX_OVF_GAP_NS. *secs: length of the episode so far.
static inline int mux_src_overload(const MuxSource* s, int64_t now, double* secs) {
    int on = s->ovf_last_ns && now - s->ovf_last_ns <= MUX_OVF_GAP_NS + s->hold_ns &&
             s->ovf_last_ns - s->ovf_t0_ns >= MUX_OVF_MIN_NS;
    if (secs) *secs = on ? (double)(s->ovf_last_ns - s->ovf_t0_ns) * 1e-9 : 0.0;
    return on;
}

// Overload of source si for callers that hold no lock (the transmitter's log and status).
// Returns the flag; *secs the episode length, *drops the capacity drops so far (all episodes).
static inline int mux_overload_get(Mux* m, int si, double* secs, uint64_t* drops) {
    if (si < 0 || si >= MUX_MAX_SRC) { if (secs) *secs = 0.0; if (drops) *drops = 0; return 0; }
    MuxSource* s = &m->src[si];
    pthread_mutex_lock(&s->lock);
    int on = mux_src_overload(s, mux_now_ns(), secs);
    if (drops) *drops = s->ovf_pkts;
    pthread_mutex_unlock(&s->lock);
    return on;
}

// Ingest: n packets that arrived at t_ns (CLOCK_MONOTONIC) for one source (first_service: source 0)
static inline void mux_src_push(MuxSource* s, int first_service, const uint8_t* pkts, int n, int64_t t_ns) {
    int si = first_service ? 0 : 1;
    pthread_mutex_lock(&s->lock);
    if (s->last_rx_ns && t_ns - s->last_rx_ns > 1000000000LL + s->hold_ns) {    // source restarted: a new session
        s->disc_pending = 1;
        s->sess_gen++;
        s->in_pmt_crc = 0;                           // re-read its PMT even if PID and version are the same
        s->psi_asm[0].need = s->psi_asm[1].need = 0;
        for (int k = 0; k < s->n_es; ++k) s->es[k].in_cc = -1;
    }
    for (int k = 0; k < n; ++k) {
        const uint8_t* p = pkts + 188 * k;
        if (p[0] != 0x47) continue;
        uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
        s->in_pkts++;
        if (pid == 0x1FFF) continue;
        if (pid == 0 || (s->in_pmt_pid && pid == s->in_pmt_pid)) { mux_parse_psi(s, p, pid, si == 0); continue; }
        if (pid < 0x20) continue;                    // the source's own SI is replaced by ours
        uint64_t pcr_in;
        if (pid == s->in_pcr_pid && mux_pcr_get(p, &pcr_in)) mux_cs_sample(s, pcr_in, t_ns);
        // Narrow channels: a clock with packets of its own (25 a second from dvbt_c2enc) would fill the channel.
        // The output makes its own PCR packets from the clock model, as many as the channel can spare.
        if (s->hold_ns && !s->is_aux && pid == s->in_pcr_pid && !(p[3] & 0x10) && s->out_pcr_pid == s->pid_base + 0xF) {
            if (!s->last_pcr_slot_ns) s->last_pcr_slot_ns = 1;
            continue;
        }
        if (s->q_count >= MUX_Q_PKTS) {              // full: drop the oldest
            mux_drop_ovf(s, s->q[s->q_head].pkt, t_ns);
            s->q_head = (s->q_head + 1) % MUX_Q_PKTS; s->q_count--;
        }
        MuxQPkt* q = &s->q[(s->q_head + s->q_count) % MUX_Q_PKTS];
        memcpy(q->pkt, p, 188);
        q->t_ns = t_ns;
        s->q_count++;
    }
    while (s->q_count > 0 && t_ns - s->q[s->q_head].t_ns > MUX_Q_MAX_NS + s->hold_ns) {   // too old: shed
        mux_drop_ovf(s, s->q[s->q_head].pkt, t_ns);
        s->q_head = (s->q_head + 1) % MUX_Q_PKTS; s->q_count--;
    }
    s->last_rx_ns = t_ns;
    pthread_mutex_unlock(&s->lock);
}

static inline void mux_source_push(Mux* m, int si, const uint8_t* pkts, int n, int64_t t_ns) {
    if (si < 0 || si >= MUX_MAX_SRC) return;
    mux_src_push(&m->src[si], si == 0, pkts, n, t_ns);
}

// Aux input ingest (the endpoint or the test card)
static inline void mux_aux_push(Mux* m, const uint8_t* pkts, int n, int64_t t_ns) {
    mux_src_push(&m->aux.s, 0, pkts, n, t_ns);
}

// The aux input switched to another stream (endpoint <-> test card): forget its PSI, clock and queue, so
// nothing of the old stream is sent under the new one. origin: "endpoint", "testcard" or "".
static inline void mux_aux_restart(Mux* m, const char* origin) {
    MuxSource* a = &m->aux.s;
    pthread_mutex_lock(&a->lock);
    a->drop_pkts += (uint64_t)a->q_count;
    a->q_head = 0; a->q_count = 0;
    a->in_pmt_pid = 0; a->in_pmt_ver = -1; a->in_pmt_crc = 0;
    a->psi_asm[0].need = a->psi_asm[1].need = 0;
    a->in_pcr_pid = 0; a->out_pcr_pid = 0;
    a->n_es = 0;
    a->map_gen++;
    a->sess_gen++;
    a->cs_n = 0; a->cs_head = 0; a->bn = 0; a->bhead = 0; a->blk_n = 0; a->cs_locked = 0;
    a->pcr_wraps = 0; a->pcr_last_raw = 0; a->last_pcr_slot_ns = 0;
    a->disc_pending = 1;
    a->last_rx_ns = 0;
    snprintf(m->aux.origin, sizeof(m->aux.origin), "%s", origin ? origin : "");
    pthread_mutex_unlock(&a->lock);
}

// Link audio ingest: one MPEG-1 layer II frame, 48 kHz, that arrived at t_ns. Three make a PES packet.
// Returns 0, or -1 when it is not such a frame.
static inline int mux_link_push(Mux* m, const uint8_t* f, int n, int64_t t_ns) {
    static const uint16_t kbps[16] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0};
    MuxLink* l = &m->link;
    pthread_mutex_lock(&l->lock);
    // sync word, MPEG-1, layer II, 48 kHz; 144 * bit rate / 48000 bytes
    if (n < 4 || f[0] != 0xFF || (f[1] & 0xFE) != 0xFC || (f[2] & 0x0C) != 0x04 || !kbps[f[2] >> 4] ||
        n != 3 * kbps[f[2] >> 4] + ((f[2] >> 1) & 1)) {
        l->bad_frames++;
        pthread_mutex_unlock(&l->lock);
        return -1;
    }
    int64_t off = l->next_ns - t_ns;
    if (!l->last_rx_ns || off > 150000000LL || off < -150000000LL) {   // first frame, or a gap: start over
        l->next_ns = t_ns;
        l->pes_frames = 0;
    }
    l->last_rx_ns = t_ns;
    l->frames++;
    if (!l->pes_frames) { l->pes_ns = l->next_ns; l->pes_len = 14; }
    memcpy(l->pes + l->pes_len, f, (size_t)n);
    l->pes_len += n;
    l->next_ns += MUX_LINK_FRAME_NS;
    if (++l->pes_frames == MUX_LINK_PES) {
        static const uint8_t hdr[14] = {0, 0, 1, 0xC0, 0, 0, 0x84, 0x80, 5, 0x21, 0, 1, 0, 1};
        memcpy(l->pes, hdr, sizeof(hdr));
        l->pes[4] = (uint8_t)((l->pes_len - 6) >> 8);
        l->pes[5] = (uint8_t)(l->pes_len - 6);
        l->pes_frames = 0;
        for (int pos = 0; pos < l->pes_len;) {
            if (l->q_count == MUX_LINK_Q) { l->q_head = (l->q_head + 1) % MUX_LINK_Q; l->q_count--; l->drop_pkts++; }
            int k = (l->q_head + l->q_count++) % MUX_LINK_Q, left = l->pes_len - pos;
            uint8_t* p = l->q[k].pkt;
            int stuff = left < 184 ? 184 - left : 0;             // adaptation field that fills the last packet
            p[0] = 0x47;
            p[1] = (uint8_t)((pos ? 0 : 0x40) | (MUX_AUX_APID >> 8));
            p[2] = (uint8_t)(MUX_AUX_APID & 0xFF);
            p[3] = stuff ? 0x30 : 0x10;
            if (stuff) { memset(p + 4, 0xFF, (size_t)stuff); p[4] = (uint8_t)(stuff - 1); if (stuff > 1) p[5] = 0; }
            memcpy(p + 4 + stuff, l->pes + pos, (size_t)(184 - stuff));
            l->q[k].t_ns = t_ns;
            l->q[k].pes_ns = pos ? 0 : l->pes_ns;
            pos += 184 - stuff;
        }
    }
    pthread_mutex_unlock(&l->lock);
    return 0;
}

static inline int mux_link_running(MuxLink* l, int64_t now) {
    pthread_mutex_lock(&l->lock);
    int r = l->last_rx_ns && now - l->last_rx_ns < MUX_RUN_NS + l->hold_ns;
    pthread_mutex_unlock(&l->lock);
    return r;
}

// The input's audio PIDs step around 0x644 / 0x645 while the aux input is on or link audio is carried.
// Caller holds m->lock.
static inline void mux_reserve_aux(Mux* m) {
    MuxSource* s0 = &m->src[0];
    int want = m->aux.enabled || m->lay_link;
    pthread_mutex_lock(&s0->lock);
    if (s0->reserve_aux != want) {
        s0->reserve_aux = want;
        if (s0->n_es > 0) mux_map_es(s0, 1);
    }
    pthread_mutex_unlock(&s0->lock);
}

// caller holds s->lock (last_rx_ns is written by the ingest threads under it)
static inline int mux_src_running(const MuxSource* s, int64_t now) {
    return s->enabled && s->last_rx_ns && (now - s->last_rx_ns) < MUX_RUN_NS + s->hold_ns;
}

// for callers that hold only the mux lock
static inline int mux_src_running_lk(MuxSource* s, int64_t now) {
    pthread_mutex_lock(&s->lock);
    int r = mux_src_running(s, now);
    pthread_mutex_unlock(&s->lock);
    return r;
}

// ---- SI generation -------------------------------------------------------------------------------
static inline void mux_pend_section(Mux* m, const uint8_t* sec, size_t len, uint16_t pid) {
    uint8_t tmp[8][188];
    int n = si_section_to_ts(sec, len, pid, &m->cc[pid], tmp, 8);
    for (int i = 0; i < n && m->pend_count < 64; ++i) {
        memcpy(m->pend[(m->pend_head + m->pend_count) % 64], tmp[i], 188);
        m->pend_count++;
    }
}

// bump `ver` when the table body (everything except the version byte and CRC) changed
static inline void mux_version(uint8_t* sec, size_t len, uint8_t* ver, uint32_t* sig, int long_form) {
    if (!len) return;
    uint8_t save = sec[5];
    if (long_form) sec[5] = 0;
    uint32_t c = si_crc32(sec, len - (long_form ? 4 : 0));
    if (long_form) sec[5] = save;
    if (*sig && c != *sig) *ver = (uint8_t)((*ver + 1) & 0x1F);
    *sig = c;
}

static inline size_t mux_rebuild(uint8_t* sec, size_t len, uint8_t ver) {
    sec[5] = (uint8_t)(0xC1 | ((ver & 0x1F) << 1));
    uint32_t c = si_crc32(sec, len - 4);
    sec[len - 4] = (uint8_t)(c >> 24); sec[len - 3] = (uint8_t)(c >> 16);
    sec[len - 2] = (uint8_t)(c >> 8);  sec[len - 1] = (uint8_t)c;
    return len;
}

// Without a configured name, service 1 is called "CALL device name" (the call sign alone when that is over 32 characters)
static inline void mux_service_name(const Mux* m, const MuxSource* s, int i, char* out, size_t n) {
    const char* call = m->callsign[0] ? m->callsign : "TEZUKA";
    if (s->name[0]) snprintf(out, n, "%s", s->name);
    else if (i == 0) {
        int l = m->device[0] ? snprintf(out, n, "%s %s", call, m->device) : 99;
        if (l > 32 || (size_t)l >= n) snprintf(out, n, "%s", call);
    }
    else snprintf(out, n, "%.20s Spectrum", m->callsign[0] ? m->callsign : "TEZUKA");
}

static inline int mux_clock_synced(time_t now) { return now > 1735689600; }   // after 2025-01-01

// One elementary stream of an output PMT, with what the WW7T directory needs about it
typedef struct {
    SiEs     es;
    int      audio_index;      // the source's audio index (input audio), 100 = aux audio, -1 = not audio
    uint8_t  kind;             // 1 video, 2 audio, 0 other
    char     lang[4];
    char     label[16];
} MuxOutEs;

// Copy a source ES into an output PMT entry: the source's descriptors, except a language descriptor that
// a configured language replaces (lang "" = keep the source's).
static inline void mux_out_es_fill(MuxOutEs* o, const MuxEs* e, uint16_t pid, const char* lang) {
    memset(o, 0, sizeof(*o));
    o->es.stream_type = e->type;
    o->es.pid = pid;
    o->es.desc_len = 0;
    for (int d = 0; d + 2 <= e->desc_len; d += 2 + e->desc[d + 1]) {  // keep the source's descriptors
        int dl = 2 + e->desc[d + 1];
        if (d + dl > e->desc_len) break;                              // whole descriptors only
        if (lang && lang[0] && e->desc[d] == 0x0A) continue;          // ... except a replaced language
        if (o->es.desc_len + dl > (int)sizeof(o->es.desc) - 6) break;
        memcpy(&o->es.desc[o->es.desc_len], &e->desc[d], (size_t)dl);
        o->es.desc_len = (uint16_t)(o->es.desc_len + dl);
    }
    if (lang && lang[0]) o->es.desc_len = (uint16_t)(o->es.desc_len + si_desc_iso639(&o->es.desc[o->es.desc_len], lang));
    if (lang && lang[0]) snprintf(o->lang, sizeof(o->lang), "%.3s", lang);
    else {                                                            // the source's own language, if any
        snprintf(o->lang, sizeof(o->lang), "und");
        for (int d = 0; d + 6 <= e->desc_len && d + 2 + e->desc[d + 1] <= e->desc_len; d += 2 + e->desc[d + 1])
            if (e->desc[d] == 0x0A && e->desc[d + 1] >= 4) {
                for (int c = 0; c < 3; ++c) { unsigned char ch = e->desc[d + 2 + c]; o->lang[c] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : '_'; }
                o->lang[3] = 0;
                break;
            }
    }
}

// Move entry `want` ahead of the first audio entry; the others keep their order
static inline void mux_out_audio_to_front(MuxOutEs* es, int ne, int want) {
    int first = -1;
    for (int k = 0; k < ne; ++k) if (es[k].kind == 2) { first = k; break; }
    if (first < 0 || want <= first || want >= ne) return;
    MuxOutEs keep = es[want];
    for (int k = want; k > first; --k) es[k] = es[k - 1];
    es[first] = keep;
}

// Receivers such as the HiDes IT9070 IRDs play the first audio stream listed in the PMT, so the default
// audio is signalled by order: it is moved ahead of the other audio entries (the rest keep their order),
// and the WW7T directory names it as the default audio PID. Two settings, the PID one winning:
//   - default_audio: an index among the input's audio streams (out of range: no change);
//   - default_audio_pid: an output PID (e.g. 0x645, the aux / AllStar audio); 0 or a PID that is not an
//     audio stream of the service right now: no effect.
// The PMT content changes, so mux_version() bumps the version and receivers re-read it and switch audio
// without losing lock.
static inline void mux_out_default_audio(const Mux* m, MuxOutEs* es, int ne) {
    for (int k = 0; k < ne; ++k)
        if (es[k].kind == 2 && es[k].audio_index == m->default_audio) { mux_out_audio_to_front(es, ne, k); break; }
    if (m->default_audio_pid)
        for (int k = 0; k < ne; ++k)
            if (es[k].kind == 2 && es[k].es.pid == m->default_audio_pid) { mux_out_audio_to_front(es, ne, k); break; }
}

// The elementary streams of service i as they go out now (PMT order; with reorder, default audio first for
// the default service), and its PCR PID. Service 1 includes the aux streams per the current layout (lay_*). The WW7T
// data entry of service 1 is not included (the PMT adds it last). Caller holds m->lock.
static inline int mux_collect_es(Mux* m, int i, MuxOutEs* out, int cap, uint16_t* pcr_out, int reorder) {
    MuxSource* s = &m->src[i];
    int ne = 0;
    uint16_t pcr = 0x1FFF;
    int aux_on = (i == 0 && m->lay_aux);
    int link_on = (i == 0 && m->lay_link);
    int with_main = !((aux_on || link_on) && !m->lay_main);   // no input: only the aux streams and link audio
    if (with_main) {
        pthread_mutex_lock(&s->lock);
        pcr = s->out_pcr_pid ? s->out_pcr_pid : 0x1FFF;
        for (int k = 0; k < s->n_es && ne < cap && ne < MUX_MAX_ES; ++k) {
            MuxEs* e = &s->es[k];
            if (e->is_data && i == 0) continue;       // the WW7T entry is added by the PMT, once
            if (!e->out_pid) continue;                // no free output PID: not carried
            const char* lang = (e->is_audio && e->audio_index < 4) ? s->audio_lang[e->audio_index] : "";
            MuxOutEs* o = &out[ne++];
            mux_out_es_fill(o, e, e->out_pid, lang);
            o->kind = e->is_video ? 1 : e->is_audio ? 2 : 0;
            o->audio_index = e->is_audio ? e->audio_index : -1;
            if (e->is_audio && e->audio_index < 4) snprintf(o->label, sizeof(o->label), "%s", s->audio_label[e->audio_index]);
        }
        pthread_mutex_unlock(&s->lock);
    }
    if (aux_on) {
        MuxSource* a = &m->aux.s;
        pthread_mutex_lock(&a->lock);
        if (m->lay_owner_aux) pcr = a->out_pcr_pid ? a->out_pcr_pid : 0x1FFF;
        // after the input streams, so the input video stays the first video listed
        for (int k = 0; k < a->n_es && ne < cap; ++k) {
            MuxEs* e = &a->es[k];
            if (!e->out_pid || !(e->is_video || e->is_audio)) continue;
            MuxOutEs* o = &out[ne++];
            mux_out_es_fill(o, e, e->out_pid, e->is_audio ? m->aux.lang : "");
            o->kind = e->is_video ? 1 : 2;
            o->audio_index = e->is_audio ? 100 : -1;
            if (e->is_audio) snprintf(o->label, sizeof(o->label), "%s", m->aux.label);
        }
        pthread_mutex_unlock(&a->lock);
    }
    if (link_on && ne < cap) {
        MuxEs e;
        memset(&e, 0, sizeof(e));
        e.type = 0x03;                                // MPEG-1 audio
        MuxOutEs* o = &out[ne++];
        mux_out_es_fill(o, &e, MUX_AUX_APID, m->aux.lang);
        o->kind = 2;
        o->audio_index = 100;
        snprintf(o->label, sizeof(o->label), "%s", m->aux.label);
        if (m->lay_owner_link) pcr = MUX_AUX_PCRPID;
    }
    if (reorder && i == m->default_src) mux_out_default_audio(m, out, ne);
    if (pcr_out) *pcr_out = pcr;
    return ne;
}

static inline void mux_emit_pat_pmt(Mux* m) {
    uint8_t sec[SI_MAX_SECTION];
    uint16_t sids[MUX_MAX_SRC], pmts[MUX_MAX_SRC];
    int n = 0;
    for (int i = 0; i < m->n_src; ++i) if (m->src[i].enabled) { sids[n] = m->src[i].sid; pmts[n] = m->src[i].pid_base; n++; }
    size_t l = si_build_pat(sec, sizeof(sec), m->tsid, 0, SI_PID_NIT, n, sids, pmts);
    mux_version(sec, l, &m->ver_pat, &m->sig_pat, 1);
    if (l) { mux_rebuild(sec, l, m->ver_pat); mux_pend_section(m, sec, l, SI_PID_PAT); }
    for (int i = 0; i < m->n_src; ++i) {
        MuxSource* s = &m->src[i];
        if (!s->enabled) continue;
        MuxOutEs oes[MUX_MAX_ES + 2];
        SiEs es[MUX_MAX_ES + 3];
        uint16_t pcr = 0x1FFF;
        int no = mux_collect_es(m, i, oes, MUX_MAX_ES + 2, &pcr, 1);
        int ne = 0;
        for (int k = 0; k < no; ++k) es[ne++] = oes[k].es;
        if (i == 0) {
            SiEs* o = &es[ne++];
            o->stream_type = 0x05; o->pid = MUX_DATA_PID;
            o->desc_len = (uint16_t)si_desc_registration(o->desc, "WW7T");
        }
        l = si_build_pmt(sec, sizeof(sec), s->sid, 0, pcr, es, ne);
        mux_version(sec, l, &m->ver_pmt[i], &m->sig_pmt[i], 1);
        if (l) { mux_rebuild(sec, l, m->ver_pmt[i]); mux_pend_section(m, sec, l, s->pid_base); }
    }
}

static inline void mux_services(Mux* m, SiService* sv, int* n, int64_t now_ns, int eit_ok) {
    *n = 0;
    for (int i = 0; i < m->n_src; ++i) {
        MuxSource* s = &m->src[i];
        if (!s->enabled) continue;
        SiService* o = &sv[(*n)++];
        memset(o, 0, sizeof(*o));
        o->sid = s->sid; o->lcn = s->lcn;
        o->running = (uint8_t)mux_src_running_lk(s, now_ns);
        if (i == 0 && (m->lay_aux || m->lay_link)) o->running = 1;   // the aux input, test card or link audio is on air in service 1
        o->eit_pf = (uint8_t)eit_ok;
        // "TEZUKA" is the default that configuration files from before the device name hold
        int own = s->provider[0] && strcmp(s->provider, "TEZUKA") != 0;
        snprintf(o->provider, sizeof(o->provider), "%s", own ? s->provider : m->device[0] ? m->device : "TEZUKA");
        mux_service_name(m, s, i, o->name, sizeof(o->name));
    }
}

static inline void mux_emit_sdt_nit_eit(Mux* m, int64_t now_ns, time_t now) {
    uint8_t sec[SI_MAX_SECTION];
    SiService sv[MUX_MAX_SRC];
    int n = 0, eit_ok = mux_clock_synced(now);
    mux_services(m, sv, &n, now_ns, eit_ok);
    size_t l = si_build_sdt(sec, sizeof(sec), m->tsid, m->onid, 0, sv, n);
    mux_version(sec, l, &m->ver_sdt, &m->sig_sdt, 1);
    if (l) { mux_rebuild(sec, l, m->ver_sdt); mux_pend_section(m, sec, l, SI_PID_SDT); }
    // DVB-T2: the T2 delivery descriptor, under the network_id the L1 signalling carries
    l = si_build_nit(sec, sizeof(sec), m->dv.t2 ? m->dv.t2_network_id : m->network_id, 0, m->network_name,
                     m->tsid, m->onid, &m->dv, sv, n);
    mux_version(sec, l, &m->ver_nit, &m->sig_nit, 1);
    if (l) { mux_rebuild(sec, l, m->ver_nit); mux_pend_section(m, sec, l, SI_PID_NIT); }
    if (!eit_ok) return;
    int k = 0;
    for (int i = 0; i < m->n_src; ++i) {
        MuxSource* s = &m->src[i];
        if (!s->enabled) continue;
        SiEvent ev;
        memset(&ev, 0, sizeof(ev));
        time_t hour = now - (now % 3600);
        ev.event_id = (uint16_t)((hour / 3600) & 0xFFFF);
        ev.start = hour; ev.duration_s = 3600;
        ev.running = sv[k].running;
        snprintf(ev.lang, sizeof(ev.lang), "eng");
        snprintf(ev.name, sizeof(ev.name), "%s", s->ev_name[0] ? s->ev_name : (i == 0 ? "Live repeater" : "Spectrum + IAX audio"));
        snprintf(ev.text, sizeof(ev.text), "%s", s->ev_text);
        // present and following are one sub-table: both carry the version the present section drives
        // (following is always empty here)
        for (unsigned sn = 0; sn < 2; ++sn) {
            l = si_build_eit_pf(sec, sizeof(sec), s->sid, m->tsid, m->onid, 0, sn, sn == 0 ? &ev : NULL);
            if (sn == 0) mux_version(sec, l, &m->ver_eit[i][0], &m->sig_eit[i][0], 1);
            if (l) { mux_rebuild(sec, l, m->ver_eit[i][0]); mux_pend_section(m, sec, l, SI_PID_EIT); }
        }
        k++;
    }
}

static inline void mux_emit_time(Mux* m, time_t now) {
    if (!mux_clock_synced(now)) return;
    uint8_t sec[64];
    size_t l = si_build_tdt(sec, sizeof(sec), now);
    if (l) mux_pend_section(m, sec, l, SI_PID_TDT);
    l = si_build_tot(sec, sizeof(sec), now);
    if (l) mux_pend_section(m, sec, l, SI_PID_TDT);
}

static inline void mux_emit_directory(Mux* m, int64_t now_ns) {
    SiDirService dsv[MUX_MAX_SRC];
    int n = 0;
    unsigned def_sid = 0, def_v = 0, def_a = 0;
    for (int i = 0; i < m->n_src; ++i) {
        MuxSource* s = &m->src[i];
        if (!s->enabled) continue;
        SiDirService* d = &dsv[n++];
        memset(d, 0, sizeof(*d));
        d->sid = s->sid; d->lcn = s->lcn;
        mux_service_name(m, s, i, d->name, sizeof(d->name));
        d->running = (uint8_t)mux_src_running_lk(s, now_ns);
        if (i == 0 && (m->lay_aux || m->lay_link)) d->running = 1;
        // streams in PMT order without the default-audio move (the list keeps the source order); the
        // default audio is the first audio of the reordered list, the one receivers play
        MuxOutEs oes[MUX_MAX_ES + 2];
        int no = mux_collect_es(m, i, oes, MUX_MAX_ES + 2, NULL, 0);
        for (int k = 0; k < no; ++k) {
            if (oes[k].kind == 1 && !d->video_pid) d->video_pid = oes[k].es.pid;
            if (oes[k].kind == 2 && d->n_audio < 4) {
                SiDirAudio* a = &d->audio[d->n_audio++];
                a->pid = oes[k].es.pid;
                snprintf(a->lang, sizeof(a->lang), "%.3s", oes[k].lang[0] ? oes[k].lang : "und");
                snprintf(a->label, sizeof(a->label), "%s", oes[k].label);
            }
        }
        if (i == m->default_src) {
            def_sid = d->sid; def_v = d->video_pid;
            if (no > 1) mux_out_default_audio(m, oes, no);
            for (int k = 0; k < no; ++k) if (oes[k].kind == 2) { def_a = oes[k].es.pid; break; }
        }
    }
    uint8_t sec[188];
    size_t l = si_build_ww7t_directory(sec, sizeof(sec), 0, def_sid, def_v, def_a, dsv, n);
    if (!l) return;
    // directory version: bump when the body (bytes 5.. without CRC) changed
    uint32_t c = si_crc32(sec + 5, l - 9);
    if (m->sig_dir && c != m->sig_dir) m->ver_dir++;
    m->sig_dir = c;
    sec[4] = m->ver_dir;
    uint32_t crc = si_crc32(sec, l - 4);
    sec[l - 4] = (uint8_t)(crc >> 24); sec[l - 3] = (uint8_t)(crc >> 16); sec[l - 2] = (uint8_t)(crc >> 8); sec[l - 1] = (uint8_t)crc;
    // held until PID 0x643 is at a section boundary (it also carries the app's forwarded sections)
    memcpy(m->dir_sec, sec, l);
    m->dir_len = l;
}

// ---- PCR -----------------------------------------------------------------------------------------
static inline int mux_pcr_get(const uint8_t* p, uint64_t* pcr) {
    if (!(p[3] & 0x20) || p[4] < 7 || !(p[5] & 0x10)) return 0;
    uint64_t base = ((uint64_t)p[6] << 25) | ((uint64_t)p[7] << 17) | ((uint64_t)p[8] << 9) |
                    ((uint64_t)p[9] << 1) | (p[10] >> 7);
    uint64_t ext = ((uint64_t)(p[10] & 1) << 8) | p[11];
    *pcr = base * 300 + ext;
    return 1;
}

static inline void mux_pcr_set(uint8_t* p, uint64_t pcr) {
    const uint64_t wrap = (1ULL << 33) * 300ULL;
    pcr %= wrap;
    uint64_t base = pcr / 300, ext = pcr % 300;
    p[6] = (uint8_t)(base >> 25); p[7] = (uint8_t)(base >> 17); p[8] = (uint8_t)(base >> 9);
    p[9] = (uint8_t)(base >> 1);
    p[10] = (uint8_t)(((base & 1) << 7) | 0x7E | ((ext >> 8) & 1));
    p[11] = (uint8_t)ext;
}

// Remove the PCR from a packet's adaptation field (its 6 bytes become stuffing). Only when no other
// optional field follows it (OPCR / splice / private data / extension): those would have to move.
static inline int mux_pcr_strip(uint8_t* p) {
    if (!(p[3] & 0x20) || p[4] < 7 || !(p[5] & 0x10) || (p[5] & 0x0F)) return 0;
    p[5] &= (uint8_t)~0x10;
    memset(&p[6], 0xFF, 6);
    return 1;
}

// ---- aux input: clock mapping -----------------------------------------------------------------------
// A source clock model (copied out of a MuxSource under its lock)
typedef struct { double off, k, last_raw, wraps; int locked; } MuxClk;

static inline MuxClk mux_clk_of(const MuxSource* s) {
    MuxClk c = { s->cs_off, s->cs_k, s->pcr_last_raw, s->pcr_wraps, s->cs_locked };
    return c;
}

// A 90 kHz time stamp of source a (33 bit) -> the same instant on source b's clock (33 bit). The stamp is
// unwrapped around a's latest PCR, mapped to board time through a's model, and back through b's.
static inline uint64_t mux_map_ts90(const MuxClk* a, const MuxClk* b, uint64_t ts) {
    double d = fmod((double)ts - a->last_raw / 300.0, MUX_PTS_WRAP);
    if (d < -MUX_PTS_WRAP / 2) d += MUX_PTS_WRAP;
    if (d >= MUX_PTS_WRAP / 2) d -= MUX_PTS_WRAP;
    double xa = (a->last_raw + a->wraps * MUX_PCR_WRAP) / 0.027 + d / 0.00009;   // ns on a's clock
    double t = a->off + a->k * xa;                                                 // board time
    double xb = (t - b->off) / b->k;                                               // ns on b's clock
    double p = fmod(xb * 0.00009, MUX_PTS_WRAP);
    if (p < 0) p += MUX_PTS_WRAP;
    return (uint64_t)llround(p) % (uint64_t)MUX_PTS_WRAP;
}

static inline uint64_t mux_pes_ts_get(const uint8_t* b) {
    return ((uint64_t)((b[0] >> 1) & 7) << 30) | ((uint64_t)b[1] << 22) | ((uint64_t)(b[2] >> 1) << 15) |
           ((uint64_t)b[3] << 7) | (uint64_t)(b[4] >> 1);
}

static inline void mux_pes_ts_set(uint8_t* b, uint64_t v) {
    b[0] = (uint8_t)((b[0] & 0xF0) | ((v >> 29) & 0x0E) | 1);
    b[1] = (uint8_t)(v >> 22);
    b[2] = (uint8_t)(((v >> 14) & 0xFE) | 1);
    b[3] = (uint8_t)(v >> 7);
    b[4] = (uint8_t)(((v << 1) & 0xFE) | 1);
}

// Offset of the PTS in a packet that starts a PES with PTS (and of the DTS, or -1); 0 if none
static inline int mux_pes_ts_offsets(const uint8_t* p, int* dts_off) {
    *dts_off = -1;
    if (!(p[1] & 0x40)) return 0;
    int afc = (p[3] >> 4) & 3, off = 4;
    if (!(afc & 1)) return 0;
    if (afc == 3) off += 1 + p[4];
    if (off + 19 > 188) return 0;
    if (p[off] != 0 || p[off + 1] != 0 || p[off + 2] != 1) return 0;
    uint8_t sid = p[off + 3];
    if (sid == 0xBC || sid == 0xBE || sid == 0xBF || sid == 0xF0 || sid == 0xF1 || sid == 0xF2 || sid == 0xF8 || sid == 0xFF) return 0;
    if ((p[off + 6] & 0xC0) != 0x80) return 0;          // not an MPEG-2 PES header
    int f = p[off + 7] >> 6;
    if (f < 2) return 0;
    if (f == 3) *dts_off = off + 14;
    return off + 9;
}

// Rewrite the PTS / DTS of an aux packet from the aux clock into the input's (main) clock
static inline int mux_aux_map_pes(uint8_t* p, const MuxClk* aux, const MuxClk* main) {
    int dts_off;
    int pts_off = mux_pes_ts_offsets(p, &dts_off);
    if (!pts_off) return 0;
    mux_pes_ts_set(&p[pts_off], mux_map_ts90(aux, main, mux_pes_ts_get(&p[pts_off])));
    if (dts_off > 0) mux_pes_ts_set(&p[dts_off], mux_map_ts90(aux, main, mux_pes_ts_get(&p[dts_off])));
    return 1;
}

// Service 1 layout with the aux input (caller holds m->lock). Returns 1 when it changed: the PMT must go
// out again before any media of the new layout. See the header comment for the policy.
static inline int mux_aux_layout(Mux* m, int64_t now) {
    int ll = m->enabled && m->n_src > 0 && m->muxrate_bps >= MUX_LINK_MIN_BPS && mux_link_running(&m->link, now);
    int on = m->enabled && m->aux.enabled && m->n_src > 0;
    int lm = 0, lv = 0, la = 0;
    MuxSource* s0 = &m->src[0];
    MuxSource* a = &m->aux.s;
    if (on || ll) {
        pthread_mutex_lock(&s0->lock);
        lm = mux_src_running(s0, now) && s0->n_es > 0;
        for (int k = 0; lm && k < s0->n_es; ++k) if (s0->es[k].is_video && s0->es[k].out_pid) lv = 1;
        pthread_mutex_unlock(&s0->lock);
    }
    if (on) {
        pthread_mutex_lock(&a->lock);
        a->enabled = 1;
        if (a->no_audio != ll) {                         // the link audio takes 0x645, or gives it back
            a->no_audio = ll;
            if (a->n_es > 0) mux_map_aux_es(a);
        }
        int av = 0;
        for (int k = 0; k < a->n_es; ++k) if (a->es[k].is_video) av = 1;
        la = mux_src_running(a, now) && a->n_es > 0 && (av || !ll);
        pthread_mutex_unlock(&a->lock);
    } else {
        pthread_mutex_lock(&a->lock);
        a->enabled = m->aux.enabled;
        pthread_mutex_unlock(&a->lock);
    }
    int owner = !lm && la, owner_l = !lm && !la && ll;
    if (lm == m->lay_main && lv == m->lay_main_video && la == m->lay_aux && owner == m->lay_owner_aux && ll == m->lay_link) return 0;
    uint16_t vpid = lv ? MUX_AUX_VPID : MUX_MAIN_VPID;
    pthread_mutex_lock(&a->lock);
    if (a->aux_vpid != vpid) {                           // move the aux video (and a PCR carried on it)
        for (int k = 0; k < a->n_es; ++k) {
            if (!a->es[k].is_video) continue;
            if (a->out_pcr_pid == a->es[k].out_pid) a->out_pcr_pid = vpid;
            a->es[k].out_pid = vpid;
        }
        a->aux_vpid = vpid;
    }
    if (owner && !m->lay_owner_aux) a->disc_pending = 1; // the program clock jumps to the aux input's
    pthread_mutex_unlock(&a->lock);
    if (owner_l && !m->lay_owner_link) {                 // ... or to the board's own
        pthread_mutex_lock(&m->link.lock);
        m->link.disc_pending = 1;
        m->link.last_pcr_slot_ns = 0;
        pthread_mutex_unlock(&m->link.lock);
    }
    if (!owner && !owner_l && (m->lay_owner_aux || m->lay_owner_link)) {   // ... and back to the input's
        pthread_mutex_lock(&s0->lock);
        s0->disc_pending = 1;
        pthread_mutex_unlock(&s0->lock);
    }
    m->lay_main = lm; m->lay_main_video = lv; m->lay_aux = la; m->lay_owner_aux = owner;
    m->lay_owner_link = owner_l;
    if (m->lay_link != ll) { m->lay_link = ll; mux_reserve_aux(m); }
    return 1;
}

// Next packet of the link audio, its PTS on the clock of service 1. Returns 0 when there is none to send.
// Caller holds m->lock.
static inline int mux_link_next(Mux* m, uint8_t out[188], int64_t t_slot_ns) {
    MuxLink* l = &m->link;
    MuxClk clk = {0, 1.0, 0, 0, 1};                      // the board's clock, while the link audio owns it
    if (!m->lay_link || m->pend_remap) return 0;
    if (!m->lay_owner_link) {
        MuxSource* s = m->lay_owner_aux ? &m->aux.s : &m->src[0];
        pthread_mutex_lock(&s->lock);
        clk = mux_clk_of(s);
        pthread_mutex_unlock(&s->lock);
    }
    int got = 0;
    pthread_mutex_lock(&l->lock);
    // no clock yet, or too late: drop, and go on with the start of a PES packet
    while (l->q_count > 0 && (!clk.locked || t_slot_ns - l->q[l->q_head].t_ns > MUX_Q_EXPIRE_NS + l->hold_ns)) {
        do { l->q_head = (l->q_head + 1) % MUX_LINK_Q; l->q_count--; l->drop_pkts++; }
        while (l->q_count > 0 && !l->q[l->q_head].pes_ns);
    }
    if (l->q_count > 0) {
        int64_t pes_ns = l->q[l->q_head].pes_ns;
        memcpy(out, l->q[l->q_head].pkt, 188);
        l->q_head = (l->q_head + 1) % MUX_LINK_Q; l->q_count--;
        if (pes_ns) {
            int64_t lead = pes_ns + l->shift_ns - (t_slot_ns - l->hold_ns);   // over the PCR, as mux_cs_pcr()
            if (lead < MUX_LINK_LEAD_MIN || lead > MUX_LINK_LEAD_MAX + l->hold_ns) l->shift_ns += MUX_LINK_LEAD_NS - lead;
            int dts_off, off = mux_pes_ts_offsets(out, &dts_off);
            double p = fmod(((double)(pes_ns + l->shift_ns) - clk.off) / clk.k * 0.00009, MUX_PTS_WRAP);
            if (p < 0) p += MUX_PTS_WRAP;
            if (off) mux_pes_ts_set(&out[off], (uint64_t)llround(p) % (uint64_t)MUX_PTS_WRAP);
        }
        out[3] = (uint8_t)((out[3] & 0xF0) | (m->cc[MUX_AUX_APID] & 0x0F));
        m->cc[MUX_AUX_APID] = (uint8_t)((m->cc[MUX_AUX_APID] + 1) & 0x0F);
        l->out_pkts++;
        got = 1;
    }
    pthread_mutex_unlock(&l->lock);
    return got;
}

// ---- main entry: next output packet ---------------------------------------------------------------
// t_slot_ns: the time this slot goes out (same clock as the arrival times). now: wall clock for TDT/EIT.
static inline void mux_next(Mux* m, uint8_t out[188], int64_t t_slot_ns, time_t now) {
    pthread_mutex_lock(&m->lock);
    int pps = m->muxrate_bps > 0 ? m->muxrate_bps / 1504 : 1300;
    int64_t iv_pat, iv_sdt, iv_tdt, iv_dir, pcr_gap_ns = MUX_PCR_GAP_NS;     // the first four in slots
    if (pps < 50 && !m->hold_ns) pps = 50;
    if (pps < 1) pps = 1;
    iv_pat = pps / 10; iv_sdt = pps / 2; iv_tdt = pps * 5; iv_dir = pps;
    if (m->hold_ns) {
        if (iv_pat < MUX_NB_PAT_SLOTS) iv_pat = MUX_NB_PAT_SLOTS;
        if (iv_sdt < MUX_NB_SDT_SLOTS) iv_sdt = MUX_NB_SDT_SLOTS;
        if (iv_tdt < MUX_NB_TDT_SLOTS) iv_tdt = MUX_NB_TDT_SLOTS;
        if (iv_dir < MUX_NB_DIR_SLOTS) iv_dir = MUX_NB_DIR_SLOTS;
        int64_t g = (int64_t)(m->muxrate_bps < MUX_NB_SLOW_BPS ? 2 * MUX_NB_PCR_SLOTS : MUX_NB_PCR_SLOTS) * 1504000000000LL / (m->muxrate_bps > 0 ? m->muxrate_bps : 1504);
        if (pcr_gap_ns < g) pcr_gap_ns = g;
    }
    int64_t sl = m->slot++;
    // a source's ES map changed (first PMT, or a new version): signal it before any of its packets
    int remap = 0;
    for (int i = 0; i < m->n_src; ++i) {
        MuxSource* s = &m->src[i];
        pthread_mutex_lock(&s->lock);
        if (s->enabled && s->map_gen != m->map_gen_sent[i]) { m->map_gen_sent[i] = s->map_gen; remap = 1; }
        pthread_mutex_unlock(&s->lock);
    }
    {                                                    // the aux input's ES map and the service 1 layout
        MuxSource* a = &m->aux.s;
        pthread_mutex_lock(&a->lock);
        if (m->aux.enabled && a->map_gen != m->aux_map_gen_sent) { m->aux_map_gen_sent = a->map_gen; remap = 1; }
        pthread_mutex_unlock(&a->lock);
        if (mux_aux_layout(m, t_slot_ns)) remap = 1;
    }
    if (remap) { mux_emit_pat_pmt(m); m->next_pat = sl + iv_pat; m->pend_remap = 1; }
    if (m->pend_count == 0) {
        if (sl >= m->next_pat) { mux_emit_pat_pmt(m); m->next_pat = sl + iv_pat; }
        else if (sl >= m->next_sdt) { mux_emit_sdt_nit_eit(m, t_slot_ns, now); m->next_sdt = sl + iv_sdt; }
        else if (sl >= m->next_tdt) { mux_emit_time(m, now); m->next_tdt = sl + iv_tdt; }
    }
    if (!m->dir_len && sl >= m->next_dir) { mux_emit_directory(m, t_slot_ns); m->next_dir = sl + iv_dir; }
    // PCR-only packet for a source whose PCRs are further apart than MUX_PCR_GAP_NS. It may interrupt an
    // SI burst (different PIDs), so a long carousel never pushes a PCR past 40 ms; not while a changed
    // PMT is still queued (its PCR PID may be new).
    if (!m->pend_remap) {
        for (int i = 0; i <= m->n_src; ++i) {
            int is_aux = (i == m->n_src);                // last: the aux input, while it owns the clock
            MuxSource* s = is_aux ? &m->aux.s : &m->src[i];
            if (is_aux ? !(m->lay_aux && m->lay_owner_aux) : !s->enabled) continue;
            if (i == 0 && (m->lay_aux || m->lay_link) && !m->lay_main) continue;
            pthread_mutex_lock(&s->lock);
            int gen_ok = is_aux ? (s->map_gen == m->aux_map_gen_sent) : (s->map_gen == m->map_gen_sent[i]);
            int due = s->cs_locked && s->out_pcr_pid && gen_ok &&
                      mux_src_running(s, t_slot_ns) &&
                      s->last_pcr_slot_ns && (t_slot_ns - s->last_pcr_slot_ns) > pcr_gap_ns;
            if (due) {
                uint16_t opid = s->out_pcr_pid;
                memset(out, 0xFF, 188);
                out[0] = 0x47;
                out[1] = (uint8_t)((opid >> 8) & 0x1F); out[2] = (uint8_t)(opid & 0xFF);
                out[3] = (uint8_t)(0x20 | ((m->cc[opid] - 1) & 0x0F));   // adaptation only: CC of the last packet
                out[4] = 183; out[5] = 0x10;                             // PCR_flag
                if (s->disc_pending) { out[5] |= 0x80; s->disc_pending = 0; }
                mux_pcr_set(out, mux_cs_pcr(s, t_slot_ns));
                s->last_pcr_slot_ns = t_slot_ns;
                s->pcr_count++;
                s->pcr_inserted++;
                m->out_pkts++;
                pthread_mutex_unlock(&s->lock);
                pthread_mutex_unlock(&m->lock);
                return;
            }
            pthread_mutex_unlock(&s->lock);
        }
        MuxLink* l = &m->link;
        if (m->lay_owner_link) {
            pthread_mutex_lock(&l->lock);
            int due = t_slot_ns - l->last_pcr_slot_ns > pcr_gap_ns;
            if (due) {
                memset(out, 0xFF, 188);
                out[0] = 0x47; out[1] = MUX_AUX_PCRPID >> 8; out[2] = MUX_AUX_PCRPID & 0xFF;
                out[3] = (uint8_t)(0x20 | ((m->cc[MUX_AUX_PCRPID] - 1) & 0x0F));
                out[4] = 183; out[5] = l->disc_pending ? 0x90 : 0x10;
                mux_pcr_set(out, (uint64_t)(t_slot_ns - l->hold_ns) * 27 / 1000);
                l->disc_pending = 0;
                l->last_pcr_slot_ns = t_slot_ns;
                m->out_pkts++;
            }
            pthread_mutex_unlock(&l->lock);
            if (due) { pthread_mutex_unlock(&m->lock); return; }
        }
    }
    if (m->pend_count > 0) {
        memcpy(out, m->pend[m->pend_head], 188);
        m->pend_head = (m->pend_head + 1) % 64;
        m->pend_count--;
        if (m->pend_count == 0) m->pend_remap = 0;
        m->si_pkts++;
        m->out_pkts++;
        pthread_mutex_unlock(&m->lock);
        return;
    }
    // WW7T directory: only between whole sections on 0x643. An unfinished section is abandoned when service 1's
    // publisher restarted, or when no continuation came for MUX_DATA_SEC_STALE_NS (lost or expired packets):
    // receivers drop it anyway, and the directory must not wait on it forever.
    if (mux_trk_open(&m->data_trk)) {
        int sess = 0;
        if (m->n_src > 0) {                                  // written by ingest under src[0].lock
            pthread_mutex_lock(&m->src[0].lock);
            sess = m->src[0].sess_gen;
            pthread_mutex_unlock(&m->src[0].lock);
        }
        if (sess != m->data_trk_sess || t_slot_ns - m->data_trk_ns > MUX_DATA_SEC_STALE_NS + m->hold_ns) {
            m->data_trk.rem = 0; m->data_trk.hn = 0;
        }
    }
    if (m->dir_len && !mux_trk_open(&m->data_trk)) {
        uint8_t tmp[1][188];
        int n = si_section_to_ts(m->dir_sec, m->dir_len, MUX_DATA_PID, &m->cc[MUX_DATA_PID], tmp, 1);
        m->dir_len = 0;
        if (n == 1) {
            memcpy(out, tmp[0], 188);
            m->data_pkts++;
            m->si_pkts++;
            m->out_pkts++;
            pthread_mutex_unlock(&m->lock);
            return;
        }
    }
    // next source packet: priority sources (service 1) first, so overload is shed from the capped extras;
    // oldest arrival among sources of the same class. Packets too far behind the slot clock are expired.
    // Candidate n_src is the aux input (never priority: it only gets what the input leaves free).
    int best = -1;
    int64_t best_t = 0;
    for (int pass = 0; pass < 2 && best < 0; ++pass) {
        // the link audio is small and goes ahead of everything but the priority sources
        if (pass == 1 && mux_link_next(m, out, t_slot_ns)) {
            m->out_pkts++;
            pthread_mutex_unlock(&m->lock);
            return;
        }
        for (int i = 0; i <= m->n_src; ++i) {
            int is_aux = (i == m->n_src);
            MuxSource* s = is_aux ? &m->aux.s : &m->src[i];
            if (is_aux ? (pass == 0 || !m->lay_aux) : (!s->enabled || (pass == 0) != (s->priority != 0))) continue;
            if (i == 0 && (m->lay_aux || m->lay_link) && !m->lay_main) continue;   // the aux input stands in for it on 0x641
            pthread_mutex_lock(&s->lock);
            while (s->q_count > 0 && t_slot_ns - s->q[s->q_head].t_ns > MUX_Q_EXPIRE_NS + s->hold_ns) {
                mux_drop_ovf(s, s->q[s->q_head].pkt, t_slot_ns);
                s->q_head = (s->q_head + 1) % MUX_Q_PKTS; s->q_count--;
            }
            int gen_ok = is_aux ? (s->map_gen == m->aux_map_gen_sent) : (s->map_gen == m->map_gen_sent[i]);
            if (s->q_count > 0 && s->n_es > 0 && gen_ok && !m->pend_remap) {
                int ok = 1;
                if (!s->priority && s->cap_kbps > 0) {
                    if (s->tok_ns == 0) s->tok_ns = t_slot_ns;
                    s->tokens_bits += (double)(t_slot_ns - s->tok_ns) * 1e-9 * s->cap_kbps * 1000.0;
                    s->tok_ns = t_slot_ns;
                    if (s->tokens_bits > 64.0 * 1504) s->tokens_bits = 64.0 * 1504;   // burst <= 64 packets
                    if (s->tokens_bits < 1504.0) { ok = 0; s->cap_skips++; }
                }
                if (ok && (best < 0 || s->q[s->q_head].t_ns < best_t)) { best = i; best_t = s->q[s->q_head].t_ns; }
            }
            pthread_mutex_unlock(&s->lock);
        }
    }
    // aux packets while the input owns the clock: its clock model, read before the aux lock (no nesting)
    MuxClk main_clk = {0, 1.0, 0, 0, 0};
    int best_aux = (best == m->n_src);
    if (best_aux && !m->lay_owner_aux && m->n_src > 0) {
        pthread_mutex_lock(&m->src[0].lock);
        main_clk = mux_clk_of(&m->src[0]);
        pthread_mutex_unlock(&m->src[0].lock);
    }
    while (best >= 0) {
        MuxSource* s = best_aux ? &m->aux.s : &m->src[best];
        pthread_mutex_lock(&s->lock);
        // the ES map may have changed since the pick (ingest thread): never send media of a map whose PMT
        // has not gone out yet
        int gen_ok = best_aux ? (s->map_gen == m->aux_map_gen_sent) : (s->map_gen == m->map_gen_sent[best]);
        if (s->q_count == 0 || !gen_ok) { pthread_mutex_unlock(&s->lock); break; }
        MuxQPkt* q = &s->q[s->q_head];
        s->q_head = (s->q_head + 1) % MUX_Q_PKTS; s->q_count--;
        uint16_t pid = (uint16_t)(((q->pkt[1] & 0x1F) << 8) | q->pkt[2]);
        uint16_t opid = 0;
        MuxEs* e = NULL;
        for (int k = 0; k < s->n_es; ++k) if (s->es[k].in_pid == pid) { e = &s->es[k]; opid = e->out_pid; break; }
        if (!e && pid == s->in_pcr_pid) opid = s->out_pcr_pid;
        if (best_aux && !m->lay_owner_aux && !e) opid = 0;        // its PCR-only PID is not in the PMT then
        // PCR on aux audio that the link audio replaces: only the PCR goes out
        uint64_t pcr_e;
        int pcr_only = best_aux && m->lay_owner_aux && e && !opid && pid == s->in_pcr_pid && mux_pcr_get(q->pkt, &pcr_e);
        if (pcr_only) opid = s->out_pcr_pid;
        if (!opid) { s->drop_pkts++; if (e) e->drop_pkts++; pthread_mutex_unlock(&s->lock); continue; }   // not in the PMT (yet)
        if (e && (q->pkt[3] & 0x10)) {          // input continuity (losses upstream of the mux, e.g. UDP)
            int cc = q->pkt[3] & 0x0F;
            if (e->in_cc >= 0 && cc != ((e->in_cc + 1) & 0x0F) && cc != e->in_cc) s->in_cc_err++;
            e->in_cc = cc;
        }
        memcpy(out, q->pkt, 188);
        if (pcr_only) { memset(out + 5 + out[4], 0xFF, (size_t)(183 - out[4])); out[4] = 183; out[3] &= 0xEF; }
        if (best_aux && !m->lay_owner_aux) {
            // merged into the input's program: one clock. Its PTS / DTS are mapped into the input's time base
            // (dropped until both clocks are known), a PCR it carries is re-stamped on the input's clock.
            MuxClk ac = mux_clk_of(s);
            int has_pes_ts = 0;
            { int dts_off; has_pes_ts = mux_pes_ts_offsets(out, &dts_off) != 0; }
            if (has_pes_ts && !(ac.locked && main_clk.locked)) {
                s->drop_pkts++; m->aux.unmapped_drops++;
                pthread_mutex_unlock(&s->lock);
                continue;
            }
            if (has_pes_ts && mux_aux_map_pes(out, &ac, &main_clk)) m->aux.pts_mapped++;
            uint64_t apcr;
            if (mux_pcr_get(out, &apcr)) {
                if (main_clk.locked) {
                    double x = ((double)(t_slot_ns - m->hold_ns) - main_clk.off) / main_clk.k;   // as mux_cs_pcr()
                    double pp = fmod(x * 0.027, MUX_PCR_WRAP);
                    if (pp < 0) pp += MUX_PCR_WRAP;
                    mux_pcr_set(out, (uint64_t)llround(pp) % (uint64_t)MUX_PCR_WRAP);
                } else if (mux_pcr_strip(out)) {
                    m->aux.pcr_stripped++;
                }
            }
        }
        out[1] = (uint8_t)((out[1] & 0xE0) | ((opid >> 8) & 0x1F));
        out[2] = (uint8_t)(opid & 0xFF);
        if (out[3] & 0x10) { out[3] = (uint8_t)((out[3] & 0xF0) | (m->cc[opid] & 0x0F)); m->cc[opid] = (uint8_t)((m->cc[opid] + 1) & 0x0F); }
        else out[3] = (uint8_t)((out[3] & 0xF0) | ((m->cc[opid] - 1) & 0x0F));   // adaptation only: CC not incremented
        if (opid == MUX_DATA_PID) {                                             // section boundaries on 0x643
            if (s->sess_gen != m->data_trk_sess) { m->data_trk.rem = 0; m->data_trk.hn = 0; m->data_trk_sess = s->sess_gen; }
            mux_trk_packet(&m->data_trk, out);
            m->data_trk_ns = t_slot_ns;
        }
        uint64_t pcr;
        if (pid == s->in_pcr_pid && !(best_aux && !m->lay_owner_aux) && mux_pcr_get(out, &pcr)) {
            int64_t d = t_slot_ns - q->t_ns;                 // queue delay (stats)
            if (d < 0) d = 0;
            if (s->cs_locked) mux_pcr_set(out, mux_cs_pcr(s, t_slot_ns));
            else {                                           // before lock: queue-delay re-stamp
                int64_t v = (int64_t)pcr + ((d - s->hold_ns) * 27) / 1000;
                mux_pcr_set(out, (uint64_t)(v < 0 ? v + (int64_t)MUX_PCR_WRAP : v));
            }
            if (s->disc_pending) { out[5] |= 0x80; s->disc_pending = 0; }   // discontinuity_indicator
            s->last_pcr_slot_ns = t_slot_ns;
            s->pcr_count++;
            s->delay_sum_ns += d;
            if (d > s->delay_max_ns) s->delay_max_ns = d;
        }
        if (!s->priority && s->cap_kbps > 0) s->tokens_bits -= 1504.0;
        if (e) e->out_pkts++;
        s->out_pkts++;
        m->out_pkts++;
        pthread_mutex_unlock(&s->lock);
        pthread_mutex_unlock(&m->lock);
        return;
    }
    memset(out, 0xFF, 188);
    out[0] = 0x47; out[1] = 0x1F; out[2] = 0xFF; out[3] = 0x10;
    m->null_pkts++;
    m->out_pkts++;
    pthread_mutex_unlock(&m->lock);
}

// ---- helpers for the transmitter ----------------------------------------------------------------
// At key-up: the longest time from the arrival of a packet to its slot that the output itself causes, that is one
// burst (T2 frame or DMA block) and the bursts queued ahead, and MUX_NB_SI_SLOTS packets. 0 for the channels of
// 1 MHz and more, where the limits have room for it.
static inline void mux_set_hold(Mux* m, int64_t hold_ns) {
    pthread_mutex_lock(&m->lock);
    if (hold_ns != m->hold_ns) {
        m->hold_ns = hold_ns;
        for (int i = 0; i <= MUX_MAX_SRC; ++i) {
            MuxSource* s = i < MUX_MAX_SRC ? &m->src[i] : &m->aux.s;
            pthread_mutex_lock(&s->lock);
            s->hold_ns = hold_ns;
            s->disc_pending = 1;                         // the output PCR jumps with it
            pthread_mutex_unlock(&s->lock);
        }
        pthread_mutex_lock(&m->link.lock);
        m->link.hold_ns = hold_ns;
        m->link.disc_pending = 1;
        pthread_mutex_unlock(&m->link.lock);
    }
    pthread_mutex_unlock(&m->lock);
}

static inline int mux_enabled_count(Mux* m) {
    int n = 0;
    pthread_mutex_lock(&m->lock);
    for (int i = 0; i < m->n_src; ++i) n += m->src[i].enabled ? 1 : 0;
    pthread_mutex_unlock(&m->lock);
    return n;
}

// ---- status JSON ----------------------------------------------------------------------------------
// JSON string escape (quotes, backslash, control characters); out always NUL-terminated
static inline const char* mux_json_esc(const char* in, char* out, size_t n) {
    size_t o = 0;
    if (!n) return out;
    for (const unsigned char* p = (const unsigned char*)in; *p && o + 1 < n; ++p) {
        if (*p == '"' || *p == '\\') { if (o + 2 >= n) break; out[o++] = '\\'; out[o++] = (char)*p; }
        else if (*p < 0x20) { if (o + 6 >= n) break; o += (size_t)snprintf(out + o, n - o, "\\u%04x", *p); }
        else out[o++] = (char)*p;
    }
    out[o] = 0;
    return out;
}

static inline int mux_status_json(Mux* m, char* out, size_t sz) {
    int64_t now = mux_now_ns();
    size_t pos = 0;
#define MUXJ(...) do { int _n = snprintf(out + pos, pos < sz ? sz - pos : 0, __VA_ARGS__); if (_n > 0) pos += (size_t)_n; } while (0)
    pthread_mutex_lock(&m->lock);
    int any_ovl = 0;                                     // a program (not the aux input) is being cut
    for (int i = 0; i < m->n_src; ++i) {
        pthread_mutex_lock(&m->src[i].lock);
        if (m->src[i].enabled && mux_src_overload(&m->src[i], now, NULL)) any_ovl = 1;
        pthread_mutex_unlock(&m->src[i].lock);
    }
    MUXJ("{\"enabled\":%s,\"overload\":%s,\"tsid\":%u,\"muxrate_bps\":%d,\"default_service\":%u,\"out_pkts\":%llu,"
         "\"null_pkts\":%llu,\"si_pkts\":%llu,\"directory_pkts\":%llu,\"sources\":[",
         m->enabled ? "true" : "false", any_ovl ? "true" : "false", m->tsid, m->muxrate_bps,
         (m->default_src >= 0 && m->default_src < m->n_src) ? m->src[m->default_src].sid : 0,
         (unsigned long long)m->out_pkts, (unsigned long long)m->null_pkts, (unsigned long long)m->si_pkts,
         (unsigned long long)m->data_pkts);
    for (int i = 0; i < m->n_src; ++i) {
        MuxSource* s = &m->src[i];
        char nm0[49], nm[300], kd[64];
        mux_service_name(m, s, i, nm0, sizeof(nm0));
        mux_json_esc(nm0, nm, sizeof(nm));
        mux_json_esc(s->kind, kd, sizeof(kd));
        pthread_mutex_lock(&s->lock);
        double ovl_s = 0.0;
        int ovl = mux_src_overload(s, now, &ovl_s);
        MUXJ("%s{\"index\":%d,\"enabled\":%s,\"kind\":\"%s\",\"port\":%d,\"service_id\":%u,\"lcn\":%u,\"name\":\"%s\","
             "\"pmt_pid\":%u,\"running\":%s,\"in_pkts\":%llu,\"out_pkts\":%llu,\"drop_pkts\":%llu,\"cap_skips\":%llu,"
             "\"cap_kbps\":%d,\"queue_pkts\":%d,\"pcr_delay_avg_ms\":%.1f,\"pcr_delay_max_ms\":%.1f,"
             "\"clock_locked\":%s,\"clock_ppm\":%.2f,\"pcr_inserted\":%llu,\"clock_resets\":%llu,\"in_cc_errors\":%llu,"
             "\"overload\":%s,\"overload_s\":%.1f,\"overflow_drops\":%llu,\"overflow_other_drops\":%llu,"
             "\"overflow_episodes\":%llu,\"es\":[",
             i ? "," : "", i, s->enabled ? "true" : "false", kd, s->port, s->sid, s->lcn, nm, s->pid_base,
             mux_src_running(s, now) ? "true" : "false", (unsigned long long)s->in_pkts, (unsigned long long)s->out_pkts,
             (unsigned long long)s->drop_pkts, (unsigned long long)s->cap_skips, s->cap_kbps, s->q_count,
             s->pcr_count ? s->delay_sum_ns / 1e6 / (double)s->pcr_count : 0.0, s->delay_max_ns / 1e6,
             s->cs_locked ? "true" : "false", s->cs_locked ? (s->cs_k - 1.0) * 1e6 : 0.0,
             (unsigned long long)s->pcr_inserted, (unsigned long long)s->cs_resets, (unsigned long long)s->in_cc_err,
             ovl ? "true" : "false", ovl_s, (unsigned long long)s->ovf_pkts, (unsigned long long)s->ovf_other_pkts,
             (unsigned long long)s->ovf_episodes);
        for (int k = 0; k < s->n_es; ++k)
            MUXJ("%s{\"type\":%u,\"codec\":\"%s\",\"in_pid\":%u,\"out_pid\":%u,\"kind\":\"%s\",\"out_pkts\":%llu,\"drop_pkts\":%llu}", k ? "," : "",
                 s->es[k].type, codec_stream_type_name(s->es[k].type), s->es[k].in_pid, s->es[k].out_pid,
                 s->es[k].is_video ? "video" : s->es[k].is_audio ? "audio" : s->es[k].is_data ? "data" : "other",
                 (unsigned long long)s->es[k].out_pkts, (unsigned long long)s->es[k].drop_pkts);
        MUXJ("]}");
        pthread_mutex_unlock(&s->lock);
    }
    MUXJ("]");
    {   // aux input merged into service 1, and the service 1 layout it gives
        MuxSource* a = &m->aux.s;
        char org[32];
        pthread_mutex_lock(&a->lock);
        mux_json_esc(m->aux.origin, org, sizeof(org));
        uint16_t av = 0, aa = 0;
        for (int k = 0; k < a->n_es; ++k) {
            if (a->es[k].is_video) av = a->es[k].out_pid;
            if (a->es[k].is_audio) aa = a->es[k].out_pid;
        }
        MUXJ(",\"default_audio_pid\":%u,\"aux\":{\"enabled\":%s,\"origin\":\"%s\",\"running\":%s,\"on_air\":%s,"
             "\"clock_owner\":\"%s\",\"input_present\":%s,\"input_video\":%s,\"video_pid\":%u,\"audio_pid\":%u,"
             "\"pcr_pid\":%u,\"in_pkts\":%llu,\"out_pkts\":%llu,\"drop_pkts\":%llu,\"queue_pkts\":%d,"
             "\"clock_locked\":%s,\"in_cc_errors\":%llu,\"pts_mapped\":%llu,\"unmapped_drops\":%llu,\"cap_kbps\":%d,"
             "\"overflow_drops\":%llu,\"es\":[",
             m->default_audio_pid, m->aux.enabled ? "true" : "false", org,
             mux_src_running(a, now) ? "true" : "false", m->lay_aux ? "true" : "false",
             m->lay_aux && m->lay_owner_aux ? "aux" : "input", m->lay_main ? "true" : "false",
             m->lay_main_video ? "true" : "false", m->lay_aux ? av : 0, m->lay_aux ? aa : 0,
             (m->lay_aux && m->lay_owner_aux) ? a->out_pcr_pid : 0,
             (unsigned long long)a->in_pkts, (unsigned long long)a->out_pkts, (unsigned long long)a->drop_pkts,
             a->q_count, a->cs_locked ? "true" : "false", (unsigned long long)a->in_cc_err,
             (unsigned long long)m->aux.pts_mapped, (unsigned long long)m->aux.unmapped_drops, a->cap_kbps,
             (unsigned long long)a->ovf_pkts);
        for (int k = 0; k < a->n_es; ++k)
            MUXJ("%s{\"type\":%u,\"codec\":\"%s\",\"in_pid\":%u,\"out_pid\":%u,\"kind\":\"%s\",\"out_pkts\":%llu,\"drop_pkts\":%llu}", k ? "," : "",
                 a->es[k].type, codec_stream_type_name(a->es[k].type), a->es[k].in_pid, a->es[k].out_pid,
                 a->es[k].is_video ? "video" : a->es[k].is_audio ? "audio" : "dropped", (unsigned long long)a->es[k].out_pkts,
                 (unsigned long long)a->es[k].drop_pkts);
        MUXJ("]}");
        pthread_mutex_unlock(&a->lock);
        MuxLink* l = &m->link;
        int run = mux_link_running(l, now);
        pthread_mutex_lock(&l->lock);
        MUXJ(",\"link_audio\":{\"running\":%s,\"on_air\":%s,\"clock_owner\":%s,\"frames\":%llu,\"bad_frames\":%llu,"
             "\"out_pkts\":%llu,\"drop_pkts\":%llu}}", run ? "true" : "false", m->lay_link ? "true" : "false",
             m->lay_owner_link ? "true" : "false", (unsigned long long)l->frames, (unsigned long long)l->bad_frames,
             (unsigned long long)l->out_pkts, (unsigned long long)l->drop_pkts);
        pthread_mutex_unlock(&l->lock);
    }
    pthread_mutex_unlock(&m->lock);
#undef MUXJ
    return (int)pos;
}

#endif // DVBT_MUX_H
