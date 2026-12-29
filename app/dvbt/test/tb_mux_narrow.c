// tb_mux_narrow.c - host check of the multiplexer in the narrow channels (dvbt_mux.h, mux_set_hold).
//
// The transmitter takes the packets of a whole DVB-T2 frame, or of a DMA block in DVB-T, in one go and well ahead
// of the air: at 32 kHz every 1.9 s, and 3 s ahead. This runs mux_next() in the same bursts on simulated time, fed
// with a sound program (PAT, PMT, one audio PID with PCR and PTS) that uses half of the channel, in the five
// widths and both standards. Every audio packet must come out, in order, with its time stamps still ahead of the
// PCR, the tables must not take the channel, and the tables must be there. Without mux_set_hold() the same run at
// 32 kHz must lose sound: that is what was wrong, and shows that this test would see it.
// Build and run: make -C app/dvbt test
#include "../src/dvbt_mux.h"
#include "../src/dvbt_narrow.h"

#define APID 0x101
#define PMT_PID 0x1000
#define LEAD_S 0.7                       // PTS ahead of the PCR at the input, as ffmpeg makes it

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

typedef struct {
    uint32_t in, out, order_err, psi, nulls, slots, pcrs, pat;
    double   min_lead, max_lead, max_pcr_gap;
    int      overload;
    uint64_t drops, resets;
} Res;

// one input packet: a PES start with PTS and PCR every 8th, a serial number in the payload of all of them
static void audio_pkt(uint8_t* p, uint32_t n, double t_s) {
    memset(p, 0x55, 188);
    p[0] = 0x47; p[1] = APID >> 8; p[2] = APID & 0xFF; p[3] = (uint8_t)(0x10 | (n & 15));
    if (n % 8 == 0) {
        p[1] |= 0x40; p[3] |= 0x20; p[4] = 7; p[5] = 0x10;
        mux_pcr_set(p, (uint64_t)(t_s * 27e6));
        uint8_t* b = p + 12;
        const uint8_t h[9] = {0, 0, 1, 0xC0, 0, 0, 0x80, 0x80, 5};
        memcpy(b, h, 9);
        b[9] = 0x20;
        mux_pes_ts_set(b + 9, (uint64_t)((t_s + LEAD_S) * 90000.0));
    }
    p[180] = (uint8_t)(n >> 24); p[181] = (uint8_t)(n >> 16); p[182] = (uint8_t)(n >> 8); p[183] = (uint8_t)n;
}

static void push_psi(Mux* m, int64_t t, uint8_t* cc0, uint8_t* cc1) {
    uint8_t sec[256], pk[2][188];
    uint16_t sid = 1, pmt = PMT_PID;
    size_t l = si_build_pat(sec, sizeof(sec), 1, 0, 0x10, 1, &sid, &pmt);
    if (si_section_to_ts(sec, l, 0, cc0, pk, 2) == 1) mux_source_push(m, 0, pk[0], 1, t);
    SiEs es[1];
    memset(es, 0, sizeof(es));
    es[0].stream_type = 0x0F; es[0].pid = APID;
    l = si_build_pmt(sec, sizeof(sec), 1, 0, APID, es, 1);
    if (si_section_to_ts(sec, l, PMT_PID, cc1, pk, 2) == 1) mux_source_push(m, 0, pk[0], 1, t);
}

// rate: output bit/s; burst: packets taken in one go; ahead: bursts queued before the transmitter waits;
// share: of the channel, for the sound; dgram: packets that arrive together
static Res run(double rate, int burst, double ahead, int hold, double share, int dgram, double secs) {
    static Mux m;
    Res r;
    memset(&r, 0, sizeof(r));
    r.min_lead = 1e9; r.max_lead = -1e9;
    mux_init(&m);
    m.enabled = 1; m.n_src = 1; m.src[0].enabled = 1;
    snprintf(m.src[0].kind, sizeof(m.src[0].kind), "udp");
    snprintf(m.callsign, sizeof(m.callsign), "N0CALL");             // tables of a usual size
    snprintf(m.src[0].provider, sizeof(m.src[0].provider), "Amateur Television Society");
    snprintf(m.src[0].ev_name, sizeof(m.src[0].ev_name), "Live repeater");
    snprintf(m.src[0].ev_text, sizeof(m.src[0].ev_text), "Sound only, sent in a narrow channel for the tests of the multiplexer");
    m.muxrate_bps = (int)rate;
    const double pps = rate / 1504.0, burst_s = burst / pps, a_pps = pps * share;
    if (hold) mux_set_hold(&m, (int64_t)(1e9 * (burst_s * (1.0 + ahead) + MUX_NB_SI_SLOTS / pps)));
    const int64_t t0 = mux_now_ns();
    uint8_t c0 = 0, c1 = 0;
    uint32_t next = 0;
    int have = 0;
    double psi_t = 0, pcr_t = -1, pcr_v = 0;
    int64_t slot = 0;
    for (double now = 0.5; now < secs; ) {
        for (;;) {                                                  // what has arrived by now
            double ta = (double)(next / (uint32_t)dgram * (uint32_t)dgram + (uint32_t)dgram - 1) / a_pps;
            if (ta > now) break;
            if (ta >= psi_t) { push_psi(&m, t0 + (int64_t)(ta * 1e9), &c0, &c1); psi_t = ta + 1.0; }
            uint8_t p[188];
            audio_pkt(p, next, 100.0 + (double)next / a_pps);
            mux_source_push(&m, 0, p, 1, t0 + (int64_t)(ta * 1e9));
            next++;
        }
        for (int i = 0; i < burst; ++i) {
            uint8_t p[188];
            double ts = 0.53 + (double)slot++ / pps;                // seconds, as t0
            mux_next(&m, p, t0 + (int64_t)(ts * 1e9), (time_t)1800000000);
            uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
            r.slots++;
            if (pid == 0x1FFF) { r.nulls++; continue; }
            if (pid == 0) r.pat++;
            if (pid != 0x642) { r.psi++; continue; }
            uint64_t pcr;
            if (mux_pcr_get(p, &pcr)) {
                if (pcr_t >= 0 && ts - pcr_t > r.max_pcr_gap) r.max_pcr_gap = ts - pcr_t;
                pcr_t = ts; pcr_v = (double)pcr / 27e6; r.pcrs++;
            }
            if (!(p[3] & 0x10)) { r.psi++; continue; }
            uint32_t n = ((uint32_t)p[180] << 24) | ((uint32_t)p[181] << 16) | ((uint32_t)p[182] << 8) | p[183];
            if (r.out && n != (uint32_t)have + 1) r.order_err++;
            have = (int)n; r.out++;
            int dts, po = mux_pes_ts_offsets(p, &dts);
            if (po && pcr_t >= 0 && ts > 20.0) {
                double lead = (double)mux_pes_ts_get(&p[po]) / 90000.0 - (pcr_v + ts - pcr_t);
                if (lead < r.min_lead) r.min_lead = lead;
                if (lead > r.max_lead) r.max_lead = lead;
            }
        }
        if (mux_src_overload(&m.src[0], t0 + (int64_t)(now * 1e9), NULL)) r.overload = 1;
        // the transmitter waits until the last of this burst fits in the queue
        double t_next = 0.53 + (double)slot / pps - ahead * burst_s;
        if (t_next > now) now = t_next;
    }
    r.in = next;
    r.drops = m.src[0].drop_pkts;
    r.resets = m.src[0].cs_resets;
    CHECK(r.in == r.out + r.drops + (uint32_t)m.src[0].q_count, "in %u, out %u, dropped %llu, queued %d", r.in, r.out,
          (unsigned long long)r.drops, m.src[0].q_count);
    return r;
}

int main(void) {
    // DVB-T2 QPSK 1/2, GI 1/32: bit rate and packets of a frame, as the transmitter makes them; the 8 DMA blocks
    // hold 0.58 of the smallest frame. DVB-T QPSK 1/2: 3 blocks of 16 packets.
    static const struct { double bw, t2_bps; int t2_pkts; } W[] = {
        {0.0625, 35657, 23}, {0.125, 71314, 23}, {0.25, 142627, 23}, {0.333, 179294, 23}, {0.5, 268940, 23}, {0.667, 358587, 23}};
    for (size_t i = 0; i < sizeof(W) / sizeof(W[0]); ++i) {
        double t_bps = 6.0321e6 / 8.0 * dvbt_bw_exact_mhz(W[i].bw);
        for (int t2 = 1; t2 >= 0; --t2) for (int dg = 1; dg <= 7; dg += 6) {
            double rate = t2 ? W[i].t2_bps : t_bps;
            Res r = run(rate, t2 ? W[i].t2_pkts : 16, t2 ? 0.58 : 3.0, 1, 0.55, dg, 120.0);
            printf("%-6s %.3f MHz %6.0f bit/s, %d at a time: %5u in %5u out, %llu dropped, tables and PCR %2.0f %%, nulls %2.0f %%, "
                   "PTS ahead %.2f to %.2f s, PCR gap %.2f s\n", t2 ? "DVB-T2" : "DVB-T", W[i].bw, rate, dg, r.in, r.out,
                   (unsigned long long)r.drops, 100.0 * r.psi / r.slots, 100.0 * r.nulls / r.slots, r.min_lead, r.max_lead, r.max_pcr_gap);
            CHECK(r.drops == 0 && r.order_err == 0, "sound lost: %llu dropped, %u out of order", (unsigned long long)r.drops, r.order_err);
            CHECK(!r.overload, "overload shown for an input that fits");
            CHECK(r.min_lead > 0.35, "time stamps %.2f s before the PCR", r.min_lead);
            CHECK(r.psi * 100 < 30 * r.slots, "tables and PCR take %u of %u packets", r.psi, r.slots);
            CHECK(r.pat > 10, "PAT sent %u times", r.pat);
            CHECK(r.resets == 0, "the clock was found again %llu times", (unsigned long long)r.resets);
        }
    }
    Res bad = run(18256, 23, 0.58, 0, 0.55, 1, 120.0);
    printf("without mux_set_hold at 32 kHz: %u in, %u out\n", bad.in, bad.out);
    CHECK(bad.out < bad.in / 2, "the run without mux_set_hold loses nothing: this test sees no fault");
    Res ovl = run(18256, 23, 0.58, 1, 2.0, 1, 60.0);
    printf("twice the channel at 32 kHz: %llu dropped, overload %d\n", (unsigned long long)ovl.drops, ovl.overload);
    CHECK(ovl.overload && ovl.drops > 0, "no overload shown for an input of twice the channel");
    printf(g_fail ? "tb_mux_narrow: %d FAILED\n" : "tb_mux_narrow: all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
