// tb_si_t2.c - host check of the NIT in DVB-T and DVB-T2, and of the multiplexer at a DVB-T2 output rate.
//
//   1. DVB-T: si_build_nit() gives, byte for byte, what it gave before the DVB-T2 descriptor was added:
//      against a copy of the previous builder over every mode, and against a section recorded from it.
//   2. DVB-T2: the NIT carries the T2_delivery_system_descriptor (EN 300 468 clause 6.4.6.3, extension
//      descriptor 0x7F / 0x04) and no terrestrial_delivery_system_descriptor; every field is parsed and
//      compared; the rest of the section (name, service list, logical channels) is as in DVB-T.
//   3. The values are those of the L1 signalling: taken from the dvbt2_cfg_t that dvbt2_mod_default_cfg()
//      returns, with the frequency set as the transmit daemon sets it at key-up.
//   4. Through the multiplexer: the NIT on PID 0x0010 in both standards, the network_id of the L1 in
//      DVB-T2, and a new version_number when the standard changes.
//   5. Repeater, DVB-T in / DVB-T2 out: a program at a DVB-T rate into the multiplexer running at the
//      exact DVB-T2 rate of dvbt2_mod_ts_bps(): above the input rate everything is forwarded and the
//      rest is null packets; below it the overload accounting counts what did not fit.
// Build and run: make -C app/dvbt test
#include <math.h>
#include "../src/dvbt_mux.h"
#include "../src/dvbt2_mod.h"

static int g_fail = 0, g_checks = 0;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

// ---- the NIT builder as it was before the DVB-T2 descriptor (dvbt_si.h at commit 2a51dd4), verbatim ------
typedef struct {
    uint32_t freq_hz;
    double   bw_mhz;
    int      mod_code;
    int      fec_code;
    int      gi_sel;
} RefDelivery;

static size_t ref_build_nit(uint8_t* out, size_t cap, unsigned network_id, unsigned version,
                            const char* network_name, unsigned tsid, unsigned onid, const RefDelivery* dv,
                            const SiService* sv, int n) {
    size_t pos = si_long_header(out, 0x40, 0xF0, network_id, version, 0, 0);
    size_t nl = network_name ? strlen(network_name) : 0;
    if (nl > 32) nl = 32;
    if (pos + 2 + 2 + nl + 2 > cap) return 0;
    si_put16(&out[pos], 0xF000 | (unsigned)(2 + nl)); pos += 2;
    out[pos++] = 0x40; out[pos++] = (uint8_t)nl; memcpy(&out[pos], network_name, nl); pos += nl;
    size_t ts_loop_len_at = pos; pos += 2;
    size_t ts_start = pos;
    si_put16(&out[pos], tsid); si_put16(&out[pos + 2], onid); pos += 4;
    size_t td_len_at = pos; pos += 2;
    size_t td_start = pos;
    // terrestrial_delivery_system_descriptor (0x5A)
    if (pos + 13 > cap) return 0;
    out[pos++] = 0x5A; out[pos++] = 11;
    uint32_t f10 = dv ? dv->freq_hz / 10U : 0;
    out[pos++] = (uint8_t)(f10 >> 24); out[pos++] = (uint8_t)(f10 >> 16);
    out[pos++] = (uint8_t)(f10 >> 8);  out[pos++] = (uint8_t)f10;
    unsigned bwc = 2;
    if (dv) bwc = (dv->bw_mhz >= 7.5) ? 0 : (dv->bw_mhz >= 6.5) ? 1 : (dv->bw_mhz >= 5.5) ? 2 : 3;
    out[pos++] = (uint8_t)((bwc << 5) | 0x1F);
    unsigned con = dv ? (unsigned)(dv->mod_code & 3) : 0, cr = dv ? (unsigned)(dv->fec_code & 7) : 0;
    out[pos++] = (uint8_t)((con << 6) | (0 << 3) | cr);
    unsigned gi = dv ? (unsigned)(dv->gi_sel & 3) : 0;
    out[pos++] = (uint8_t)((0 << 5) | (gi << 3) | (0 << 1) | 0);
    out[pos++] = 0xFF; out[pos++] = 0xFF; out[pos++] = 0xFF; out[pos++] = 0xFF;
    // service_list_descriptor (0x41)
    if (pos + 2 + 3 * (size_t)n > cap) return 0;
    out[pos++] = 0x41; out[pos++] = (uint8_t)(3 * n);
    for (int i = 0; i < n; ++i) { si_put16(&out[pos], sv[i].sid); out[pos + 2] = 0x01; pos += 3; }
    // private_data_specifier (EACEM 0x00000028) + logical_channel_descriptor (0x83)
    if (pos + 6 + 2 + 4 * (size_t)n + 4 > cap) return 0;
    out[pos++] = 0x5F; out[pos++] = 4; out[pos++] = 0; out[pos++] = 0; out[pos++] = 0; out[pos++] = 0x28;
    out[pos++] = 0x83; out[pos++] = (uint8_t)(4 * n);
    for (int i = 0; i < n; ++i) {
        si_put16(&out[pos], sv[i].sid);
        si_put16(&out[pos + 2], 0xFC00 | (sv[i].lcn & 0x3FF));
        pos += 4;
    }
    si_put16(&out[td_len_at], 0xF000 | (unsigned)(pos - td_start));
    si_put16(&out[ts_loop_len_at], 0xF000 | (unsigned)(pos - ts_start));
    return si_finish(out, pos, 1, cap);
}

// A NIT recorded from the builder at commit 2a51dd4 (built from that commit's header, not from this file):
// network 435 "TEZUKA", TSID / ONID 435, 437.000 MHz, 6 MHz, 16-QAM 3/4, GI 1/16, services 435 (LCN 1), 436 (LCN 2)
static const uint8_t golden_dvbt_nit[] = {
    0x40, 0xF0, 0x40, 0x01, 0xB3, 0xC1, 0x00, 0x00, 0xF0, 0x08, 0x40, 0x06, 0x54, 0x45, 0x5A, 0x55,
    0x4B, 0x41, 0xF0, 0x2B, 0x01, 0xB3, 0x01, 0xB3, 0xF0, 0x25, 0x5A, 0x0B, 0x02, 0x9A, 0xCF, 0x20,
    0x5F, 0x42, 0x08, 0xFF, 0xFF, 0xFF, 0xFF, 0x41, 0x06, 0x01, 0xB3, 0x01, 0x01, 0xB4, 0x01, 0x5F,
    0x04, 0x00, 0x00, 0x00, 0x28, 0x83, 0x08, 0x01, 0xB3, 0xFC, 0x01, 0x01, 0xB4, 0xFC, 0x02, 0x4E,
    0x09, 0xC3, 0x76,
};

// ---- NIT parser -------------------------------------------------------------------------------------
typedef struct {
    int      ok;                       // syntax and lengths consistent, CRC good
    unsigned network_id, version, tsid, onid;
    char     name[40];
    int      n_ts;                     // transport streams in the loop
    // descriptors of the transport stream (second loop)
    int      n_5a, n_t2, n_41, n_5f, n_83, n_other;
    uint8_t  d5a[11];                  // terrestrial_delivery_system_descriptor body
    uint8_t  dt2[64]; int dt2_len;     // T2_delivery_system_descriptor body (after tag and length)
    uint8_t  d41[64]; int d41_len;
    uint8_t  d83[64]; int d83_len;
    int      first_tag;                // tag of the first descriptor of the transport stream
} Nit;

static void nit_parse(const uint8_t* s, size_t len, Nit* n) {
    memset(n, 0, sizeof(*n));
    n->first_tag = -1;
    if (len < 16 || s[0] != 0x40) return;
    if ((s[1] & 0xF0) != 0xF0) return;                                   // syntax 1, reserved bits set
    size_t slen = (size_t)(((s[1] & 0x0F) << 8) | s[2]);
    if (slen + 3 != len || slen > 1021) return;
    if (si_crc32(s, len) != 0) return;                                   // CRC over the section with its CRC is 0
    n->network_id = (unsigned)((s[3] << 8) | s[4]);
    if ((s[5] & 0xC1) != 0xC1) return;                                   // reserved, current_next 1
    n->version = (s[5] >> 1) & 0x1F;
    if (s[6] != 0 || s[7] != 0) return;
    size_t end = len - 4, pos = 8;
    size_t ndl = (size_t)(((s[pos] & 0x0F) << 8) | s[pos + 1]); pos += 2;
    if (pos + ndl + 2 > end) return;
    for (size_t p = pos; p < pos + ndl; ) {
        if (p + 2 > pos + ndl || p + 2 + s[p + 1] > pos + ndl) return;
        if (s[p] == 0x40) { size_t l = s[p + 1] < 39 ? s[p + 1] : 39; memcpy(n->name, &s[p + 2], l); n->name[l] = 0; }
        p += 2 + (size_t)s[p + 1];
    }
    pos += ndl;
    size_t tll = (size_t)(((s[pos] & 0x0F) << 8) | s[pos + 1]); pos += 2;
    if (pos + tll != end) return;
    while (pos < end) {
        if (pos + 6 > end) return;
        n->tsid = (unsigned)((s[pos] << 8) | s[pos + 1]);
        n->onid = (unsigned)((s[pos + 2] << 8) | s[pos + 3]);
        size_t tdl = (size_t)(((s[pos + 4] & 0x0F) << 8) | s[pos + 5]); pos += 6;
        if (pos + tdl > end) return;
        for (size_t p = pos; p < pos + tdl; ) {
            if (p + 2 > pos + tdl || p + 2 + s[p + 1] > pos + tdl) return;
            unsigned tag = s[p], dl = s[p + 1];
            const uint8_t* b = &s[p + 2];
            if (n->first_tag < 0) n->first_tag = (int)tag;
            if (tag == 0x5A) { n->n_5a++; if (dl != 11) return; memcpy(n->d5a, b, 11); }
            else if (tag == 0x7F && dl >= 1 && b[0] == 0x04) { n->n_t2++; if (dl - 1 > sizeof(n->dt2)) return; n->dt2_len = (int)dl - 1; memcpy(n->dt2, b + 1, dl - 1); }
            else if (tag == 0x41) { n->n_41++; if (dl > sizeof(n->d41)) return; n->d41_len = (int)dl; memcpy(n->d41, b, dl); }
            else if (tag == 0x5F) { n->n_5f++; if (dl != 4 || b[0] || b[1] || b[2] || b[3] != 0x28) return; }
            else if (tag == 0x83) { n->n_83++; if (dl > sizeof(n->d83)) return; n->d83_len = (int)dl; memcpy(n->d83, b, dl); }
            else n->n_other++;
            p += 2 + dl;
        }
        pos += tdl;
        n->n_ts++;
    }
    n->ok = 1;
}

// The fields of a T2_delivery_system_descriptor body (after descriptor_tag_extension), EN 300 468 6.4.6.3
typedef struct {
    int      ok;
    unsigned plp_id, t2_system_id, siso_miso, bandwidth, reserved, guard, mode, other_freq, tfs;
    int      n_cells;
    unsigned cell_id, subcell_len;
    uint32_t centre_freq_10hz;
} T2Desc;

static void t2desc_parse(const uint8_t* b, int len, T2Desc* d) {
    memset(d, 0, sizeof(*d));
    if (len < 3) return;
    d->plp_id = b[0];
    d->t2_system_id = (unsigned)((b[1] << 8) | b[2]);
    if (len == 3) { d->ok = 1; return; }                                  // short form
    if (len < 5) return;
    d->siso_miso = b[3] >> 6; d->bandwidth = (b[3] >> 2) & 0x0F; d->reserved = b[3] & 3;
    d->guard = b[4] >> 5; d->mode = (b[4] >> 2) & 7; d->other_freq = (b[4] >> 1) & 1; d->tfs = b[4] & 1;
    int p = 5;
    while (p < len) {
        if (p + 2 > len) return;
        unsigned cell = (unsigned)((b[p] << 8) | b[p + 1]); p += 2;
        uint32_t f = 0;
        if (d->tfs) {
            if (p + 1 > len) return;
            int fl = b[p++];
            if (fl % 4 || p + fl > len) return;
            if (fl >= 4) f = ((uint32_t)b[p] << 24) | ((uint32_t)b[p + 1] << 16) | ((uint32_t)b[p + 2] << 8) | b[p + 3];
            p += fl;
        } else {
            if (p + 4 > len) return;
            f = ((uint32_t)b[p] << 24) | ((uint32_t)b[p + 1] << 16) | ((uint32_t)b[p + 2] << 8) | b[p + 3];
            p += 4;
        }
        if (p + 1 > len) return;
        unsigned sl = b[p++];
        if (sl % 5 || p + (int)sl > len) return;
        p += (int)sl;
        if (d->n_cells == 0) { d->cell_id = cell; d->centre_freq_10hz = f; d->subcell_len = sl; }
        d->n_cells++;
    }
    d->ok = 1;
}

static void services(SiService* sv, int n) {
    memset(sv, 0, sizeof(SiService) * (size_t)n);
    for (int i = 0; i < n; ++i) { sv[i].sid = (uint16_t)(435 + i); sv[i].lcn = (uint16_t)(1 + i); sv[i].running = 1; }
}

// ---- 1. DVB-T unchanged -----------------------------------------------------------------------------
static void test_dvbt_identical(void) {
    static const double bws[] = {1, 2, 3, 4, 5, 6, 7, 8};
    static const uint32_t freqs[] = {70000000U, 437000000U, 1255000000U, 4294967295U};
    uint8_t a[SI_MAX_SECTION], b[SI_MAX_SECTION];
    SiService sv[4];
    int cases = 0, diff = 0;
    for (int n = 1; n <= 4; ++n) {
        services(sv, n);
        for (size_t bi = 0; bi < sizeof(bws) / sizeof(bws[0]); ++bi)
            for (int mod = 0; mod < 3; ++mod)
                for (int fec = 0; fec < 5; ++fec)
                    for (int gi = 0; gi < 4; ++gi)
                        for (size_t fi = 0; fi < sizeof(freqs) / sizeof(freqs[0]); ++fi) {
                            SiDelivery dv;
                            memset(&dv, 0, sizeof(dv));
                            dv.freq_hz = freqs[fi]; dv.bw_mhz = bws[bi]; dv.mod_code = mod; dv.fec_code = fec; dv.gi_sel = gi;
                            // T2 ids left over from an earlier DVB-T2 key-up must not matter while t2 is 0
                            dv.t2_plp_id = 7; dv.t2_system_id = 0x8001; dv.t2_cell_id = 9; dv.t2_network_id = 0x3085;
                            RefDelivery rd = {freqs[fi], bws[bi], mod, fec, gi};
                            size_t la = si_build_nit(a, sizeof(a), 435, (unsigned)(cases & 31), "TEZUKA", 435, 435, &dv, sv, n);
                            size_t lb = ref_build_nit(b, sizeof(b), 435, (unsigned)(cases & 31), "TEZUKA", 435, 435, &rd, sv, n);
                            if (la == 0 || la != lb || memcmp(a, b, la) != 0) diff++;
                            cases++;
                        }
    }
    CHECK(diff == 0, "DVB-T NIT differs from the previous builder in %d of %d cases", diff, cases);
    // dv == NULL (not used by the multiplexer, but part of the old behaviour)
    services(sv, 1);
    size_t la = si_build_nit(a, sizeof(a), 435, 0, "TEZUKA", 435, 435, NULL, sv, 1);
    size_t lb = ref_build_nit(b, sizeof(b), 435, 0, "TEZUKA", 435, 435, NULL, sv, 1);
    CHECK(la && la == lb && !memcmp(a, b, la), "DVB-T NIT with no delivery data differs from the previous builder");
    // the recorded section
    services(sv, 2);
    SiDelivery dv;
    memset(&dv, 0, sizeof(dv));
    dv.freq_hz = 437000000U; dv.bw_mhz = 6.0; dv.mod_code = 1; dv.fec_code = 2; dv.gi_sel = 1;
    la = si_build_nit(a, sizeof(a), 435, 0, "TEZUKA", 435, 435, &dv, sv, 2);
    CHECK(la == sizeof(golden_dvbt_nit) && !memcmp(a, golden_dvbt_nit, la), "DVB-T NIT differs from the recorded section (%u bytes, recorded %u)",
          (unsigned)la, (unsigned)sizeof(golden_dvbt_nit));
    Nit n;
    nit_parse(a, la, &n);
    CHECK(n.ok && n.n_5a == 1 && n.n_t2 == 0 && n.first_tag == 0x5A, "DVB-T NIT: parse %d, 0x5A x%d, T2 x%d", n.ok, n.n_5a, n.n_t2);
    uint32_t f10 = ((uint32_t)n.d5a[0] << 24) | ((uint32_t)n.d5a[1] << 16) | ((uint32_t)n.d5a[2] << 8) | n.d5a[3];
    CHECK(f10 == 43700000U && (n.d5a[4] >> 5) == 2 && (n.d5a[5] >> 6) == 1 && (n.d5a[5] & 7) == 2 && ((n.d5a[6] >> 3) & 3) == 1,
          "DVB-T NIT: terrestrial descriptor fields");
    printf("DVB-T: %d sections equal to the previous builder, and the recorded section\n", cases + 1);
}

// ---- 2. the T2 descriptor ---------------------------------------------------------------------------
static void test_t2_fields(void) {
    static const struct { double bw; unsigned code; } bwc[] = {
        {8, 0}, {7, 1}, {6, 2}, {5, 3}, {4, 3}, {3, 5}, {2, 5}, {1.7, 5}, {1, 5}};
    uint8_t a[SI_MAX_SECTION], b[SI_MAX_SECTION];
    SiService sv[4];
    int cases = 0;
    for (int n = 1; n <= 4; ++n) {
        services(sv, n);
        for (size_t bi = 0; bi < sizeof(bwc) / sizeof(bwc[0]); ++bi)
            for (int gi = 0; gi < 4; ++gi) {
                uint32_t freq = 437000000U + 1000U * (uint32_t)cases + 5U;       // not a multiple of 10 Hz
                unsigned plp = (unsigned)(cases * 37) & 0xFF, sys = 0x8001U + (unsigned)cases, cell = 0x1234U + (unsigned)cases;
                SiDelivery dv;
                memset(&dv, 0, sizeof(dv));
                dv.mod_code = 2; dv.fec_code = 4;                                  // DVB-T settings: must not appear
                si_delivery_set_t2(&dv, freq, bwc[bi].bw, gi, (int)plp, (int)sys, (int)cell, 0x3085);
                size_t la = si_build_nit(a, sizeof(a), 0x3085, 3, "TEZUKA", 435, 435, &dv, sv, n);
                Nit nt;
                nit_parse(a, la, &nt);
                CHECK(la > 0 && nt.ok, "T2 NIT case %d: section does not parse or CRC is bad (%u bytes)", cases, (unsigned)la);
                CHECK(nt.network_id == 0x3085 && nt.version == 3 && nt.tsid == 435 && nt.onid == 435 && nt.n_ts == 1 && !strcmp(nt.name, "TEZUKA"),
                      "T2 NIT case %d: header", cases);
                CHECK(nt.n_t2 == 1 && nt.n_5a == 0 && nt.first_tag == 0x7F && nt.n_41 == 1 && nt.n_5f == 1 && nt.n_83 == 1 && nt.n_other == 0,
                      "T2 NIT case %d: descriptors (T2 x%d, 0x5A x%d, first 0x%02X, other %d)", cases, nt.n_t2, nt.n_5a, nt.first_tag, nt.n_other);
                T2Desc d;
                t2desc_parse(nt.dt2, nt.dt2_len, &d);
                CHECK(d.ok && nt.dt2_len == 12, "T2 NIT case %d: descriptor body %d bytes (12 expected), parse %d", cases, nt.dt2_len, d.ok);
                CHECK(d.plp_id == plp && d.t2_system_id == (sys & 0xFFFF), "T2 NIT case %d: plp_id %u / T2_system_id 0x%04X", cases, d.plp_id, d.t2_system_id);
                CHECK(d.siso_miso == 0 && d.reserved == 3 && d.mode == 0 && d.other_freq == 0 && d.tfs == 0,
                      "T2 NIT case %d: SISO %u, reserved %u, mode %u, other_frequency %u, tfs %u", cases, d.siso_miso, d.reserved, d.mode, d.other_freq, d.tfs);
                CHECK(d.bandwidth == bwc[bi].code, "T2 NIT case %d: bandwidth code %u for %.1f MHz (expected %u)", cases, d.bandwidth, bwc[bi].bw, bwc[bi].code);
                CHECK(d.guard == (unsigned)gi, "T2 NIT case %d: guard interval %u (expected %d)", cases, d.guard, gi);
                CHECK(d.n_cells == 1 && d.cell_id == (cell & 0xFFFF) && d.centre_freq_10hz == freq / 10U && d.subcell_len == 0,
                      "T2 NIT case %d: cell loop (%d cells, id 0x%04X, %u x 10 Hz)", cases, d.n_cells, d.cell_id, (unsigned)d.centre_freq_10hz);
                // the rest of the section is what DVB-T has
                dv.t2 = 0;
                size_t lb = si_build_nit(b, sizeof(b), 0x3085, 3, "TEZUKA", 435, 435, &dv, sv, n);
                Nit nd;
                nit_parse(b, lb, &nd);
                CHECK(nd.ok && la == lb + 2 && nd.d41_len == nt.d41_len && !memcmp(nd.d41, nt.d41, (size_t)nd.d41_len) &&
                      nd.d83_len == nt.d83_len && !memcmp(nd.d83, nt.d83, (size_t)nd.d83_len) && nt.d41_len == 3 * n && nt.d83_len == 4 * n,
                      "T2 NIT case %d: service list / logical channels differ from DVB-T", cases);
                cases++;
            }
    }
    // the exact bytes of one descriptor, written out by hand from the standard's table:
    // plp 0, system 0x8001, SISO 6 MHz, GI 1/8, 2k, cell 0, 437.000000 MHz = 43700000 x 10 Hz = 0x029ACF20
    {
        static const uint8_t want[15] = {0x7F, 13, 0x04, 0x00, 0x80, 0x01, 0x0B, 0x40, 0x00, 0x00, 0x02, 0x9A, 0xCF, 0x20, 0x00};
        uint8_t got[15];
        SiDelivery dv;
        memset(&dv, 0, sizeof(dv));
        si_delivery_set_t2(&dv, 437000000U, 6.0, 2, 0, 0x8001, 0, 0x3085);
        CHECK(si_desc_t2_delivery(got, &dv) == 15 && !memcmp(got, want, 15), "T2 descriptor bytes differ from the hand-written ones");
    }
    // no room: the builder says so instead of writing past the end
    {
        SiDelivery dv;
        memset(&dv, 0, sizeof(dv));
        si_delivery_set_t2(&dv, 437000000U, 6.0, 0, 0, 0x8001, 0, 0x3085);
        services(sv, 1);
        size_t full = si_build_nit(a, sizeof(a), 0x3085, 0, "TEZUKA", 435, 435, &dv, sv, 1);
        int bad = 0;
        for (size_t cap = 0; cap < full; ++cap) {
            memset(b, 0xEE, sizeof(b));
            if (si_build_nit(b, cap, 0x3085, 0, "TEZUKA", 435, 435, &dv, sv, 1) != 0) bad++;
            // from the delivery descriptor on (the section and loop headers before it are written without a
            // check, as before: every caller passes SI_MAX_SECTION)
            if (cap < 26) continue;
            for (size_t i = cap; i < sizeof(b); ++i) if (b[i] != 0xEE) { bad++; break; }
        }
        CHECK(bad == 0 && si_build_nit(b, full, 0x3085, 0, "TEZUKA", 435, 435, &dv, sv, 1) == full, "T2 NIT: capacity checks (%d bad)", bad);
    }
    printf("DVB-T2: %d sections parsed, T2 delivery descriptor fields as given\n", cases);
}

// ---- 3. values of the L1 signalling -----------------------------------------------------------------
// what dvbt_tx_daemon does at key-up: t2_cfg_for() -> cfg.frequency -> si_delivery_set_t2()
static int t2_delivery(SiDelivery* dv, dvbt2_cfg_t* c, int mod, int cod, int gi, double bw, double freq_mhz) {
    int rc = dvbt2_mod_default_cfg(c, mod, cod, gi, 0, bw, 64.0);
    if (rc) return rc;
    c->frequency = (uint32_t)(freq_mhz * 1e6 + 0.5);
    memset(dv, 0, sizeof(*dv));
    si_delivery_set_t2(dv, c->frequency, bw, c->gi, c->plp_id, c->t2_system_id, c->cell_id, c->network_id);
    return 0;
}

static void test_l1_values(void) {
    static const struct { int mod, cod, gi; double bw, f; } m[] = {
        {1, 2, 0, 6.0, 437.0}, {2, 3, 1, 6.0, 1255.0}, {0, 0, 3, 2.0, 437.0}, {3, 5, 2, 8.0, 1291.0}, {1, 2, 0, 1.0, 437.0}};
    SiService sv[1];
    services(sv, 1);
    for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); ++i) {
        dvbt2_cfg_t c;
        SiDelivery dv;
        uint8_t a[SI_MAX_SECTION];
        int rc = t2_delivery(&dv, &c, m[i].mod, m[i].cod, m[i].gi, m[i].bw, m[i].f);
        CHECK(rc == 0, "L1 case %u: no T2 configuration (%d)", (unsigned)i, rc);
        if (rc) continue;
        size_t l = si_build_nit(a, sizeof(a), dv.t2_network_id, 0, "TEZUKA", 435, 435, &dv, sv, 1);
        Nit nt; T2Desc d;
        nit_parse(a, l, &nt);
        t2desc_parse(nt.dt2, nt.dt2_len, &d);
        CHECK(nt.ok && d.ok, "L1 case %u: NIT does not parse", (unsigned)i);
        // L1-pre: CELL_ID, NETWORK_ID, T2_SYSTEM_ID, GUARD_INTERVAL, S1 = SISO, S2 = 2K; L1-post: FREQUENCY, PLP_ID
        CHECK(d.cell_id == (unsigned)c.cell_id && nt.network_id == (unsigned)c.network_id && d.t2_system_id == (unsigned)c.t2_system_id,
              "L1 case %u: cell %u / network 0x%04X / system 0x%04X against the L1's %d / 0x%04X / 0x%04X", (unsigned)i,
              d.cell_id, nt.network_id, d.t2_system_id, c.cell_id, c.network_id, c.t2_system_id);
        CHECK(d.guard == (unsigned)c.gi && d.plp_id == (unsigned)c.plp_id && d.centre_freq_10hz == c.frequency / 10U,
              "L1 case %u: guard %u, plp %u, frequency %u x 10 Hz", (unsigned)i, d.guard, d.plp_id, (unsigned)d.centre_freq_10hz);
        CHECK(d.siso_miso == 0 && d.mode == 0 && DVBT2_FFT == 2048, "L1 case %u: SISO / 2K", (unsigned)i);
        // the defaults the modulator signals today
        CHECK(c.cell_id == 0 && c.network_id == 0x3085 && c.t2_system_id == 0x8001 && c.plp_id == 0,
              "L1 case %u: defaults changed (cell %d, network 0x%04X, system 0x%04X, plp %d)", (unsigned)i,
              c.cell_id, c.network_id, c.t2_system_id, c.plp_id);
    }
    printf("DVB-T2: NIT values equal to the L1 configuration in %u modes\n", (unsigned)(sizeof(m) / sizeof(m[0])));
}

// ---- 4 and 5: through the multiplexer ---------------------------------------------------------------
#define VPID 0x100
#define APID 0x101
#define PMT_PID 0x1000

typedef struct {
    uint8_t  cc_v, cc_a, cc_pat, cc_pmt;
    uint64_t v_in, a_in, v_out, a_out, cc_err, slots, nulls;
    int      last_cc_v, last_cc_a;
    // NIT sections seen on PID 0x0010
    uint8_t  sec[SI_MAX_SECTION]; size_t sec_fill, sec_len;
    uint8_t  nit[SI_MAX_SECTION]; size_t nit_len; int nit_count;
    // PCR of the video PID against the slot clock
    int      pcr_n; uint64_t pcr0, pcr1; int64_t t_pcr0, t_pcr1, max_pcr_gap;
    double   v_acc, a_acc;
    int64_t  next_psi, next_pcr, k, t0;
} Bench;

static void bench_init(Bench* b, int64_t t0) {
    memset(b, 0, sizeof(*b));
    b->last_cc_v = b->last_cc_a = -1;
    b->t0 = t0; b->next_psi = t0; b->next_pcr = t0;
}

static void media_pkt(uint8_t* p, uint16_t pid, uint8_t* cc, int with_pcr, int64_t t_ns) {
    memset(p, 0xAA, 188);
    p[0] = 0x47; p[1] = (uint8_t)((pid >> 8) & 0x1F); p[2] = (uint8_t)pid;
    p[3] = (uint8_t)(0x10 | (*cc & 0x0F));
    *cc = (uint8_t)((*cc + 1) & 0x0F);
    if (with_pcr) {
        p[3] |= 0x20; p[4] = 7; p[5] = 0x10;
        mux_pcr_set(p, (uint64_t)((double)t_ns * 0.027));
    }
}

static void push_psi(Mux* m, Bench* b, int64_t t) {
    uint8_t sec[256], pk[2][188];
    uint16_t sid = 1, pmt = PMT_PID;
    size_t l = si_build_pat(sec, sizeof(sec), 1, 0, 0x10, 1, &sid, &pmt);
    if (si_section_to_ts(sec, l, 0, &b->cc_pat, pk, 2) == 1) mux_source_push(m, 0, pk[0], 1, t);
    SiEs es[2];
    memset(es, 0, sizeof(es));
    es[0].stream_type = 0x1B; es[0].pid = VPID;
    es[1].stream_type = 0x0F; es[1].pid = APID;
    l = si_build_pmt(sec, sizeof(sec), 1, 0, VPID, es, 2);
    if (si_section_to_ts(sec, l, PMT_PID, &b->cc_pmt, pk, 2) == 1) mux_source_push(m, 0, pk[0], 1, t);
}

static void out_pkt(Bench* b, const uint8_t* p, int64_t t_slot) {
    uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
    int has_pl = p[3] & 0x10, cc = p[3] & 0x0F;
    b->slots++;
    if (p[0] != 0x47) b->cc_err++;
    if (pid == 0x1FFF) b->nulls++;
    else if (pid == 0x641) {
        uint64_t pcr;
        if (mux_pcr_get(p, &pcr)) {
            if (!b->pcr_n) { b->pcr0 = pcr; b->t_pcr0 = t_slot; }
            else if (t_slot - b->t_pcr1 > b->max_pcr_gap) b->max_pcr_gap = t_slot - b->t_pcr1;
            b->pcr1 = pcr; b->t_pcr1 = t_slot; b->pcr_n++;
        }
        if (has_pl) {
            if (b->last_cc_v >= 0 && cc != ((b->last_cc_v + 1) & 0x0F)) b->cc_err++;
            b->last_cc_v = cc; b->v_out++;
        }
    } else if (pid == 0x642 && has_pl) {
        if (b->last_cc_a >= 0 && cc != ((b->last_cc_a + 1) & 0x0F)) b->cc_err++;
        b->last_cc_a = cc; b->a_out++;
    } else if (pid == SI_PID_NIT && has_pl) {
        const uint8_t* d = p + 4;
        size_t n = 184;
        if (p[1] & 0x40) { d += 1 + d[0]; n = (size_t)(p + 188 - d); b->sec_fill = 0; b->sec_len = 0; }
        else if (!b->sec_fill) return;
        if (b->sec_fill + n > sizeof(b->sec)) n = sizeof(b->sec) - b->sec_fill;
        memcpy(b->sec + b->sec_fill, d, n);
        b->sec_fill += n;
        if (!b->sec_len && b->sec_fill >= 3) b->sec_len = 3 + (size_t)(((b->sec[1] & 0x0F) << 8) | b->sec[2]);
        if (b->sec_len && b->sec_fill >= b->sec_len) {
            memcpy(b->nit, b->sec, b->sec_len);
            b->nit_len = b->sec_len; b->nit_count++;
            b->sec_fill = 0; b->sec_len = 0;
        }
    }
}

// [t0, t1) of simulated time, 1 ms steps: video at v_pps and audio at a_pps into source 0 (0 = no input);
// output slots on the daemon's slot clock, slot k at t0 + k * 1504e9 / muxrate
static void run(Mux* m, Bench* b, int64_t t0, int64_t t1, double v_pps, double a_pps) {
    for (int64_t t = t0; t < t1; t += 1000000) {
        uint8_t p[188];
        if (v_pps > 0 || a_pps > 0) {
            if (t >= b->next_psi) { push_psi(m, b, t); b->next_psi = t + 100000000LL; }
            b->v_acc += v_pps * 1e-3; b->a_acc += a_pps * 1e-3;
            while (b->v_acc >= 1.0) {
                int pcr = (t >= b->next_pcr);
                if (pcr) b->next_pcr = t + 20000000LL;
                media_pkt(p, VPID, &b->cc_v, pcr, t);
                mux_source_push(m, 0, p, 1, t);
                b->v_in++; b->v_acc -= 1.0;
            }
            while (b->a_acc >= 1.0) { media_pkt(p, APID, &b->cc_a, 0, t); mux_source_push(m, 0, p, 1, t); b->a_in++; b->a_acc -= 1.0; }
        }
        for (;;) {
            int64_t t_slot = b->t0 + (int64_t)((double)b->k * 1504.0e9 / (double)m->muxrate_bps);
            if (t_slot > t) break;
            b->k++;
            mux_next(m, p, t_slot, (time_t)1800000000);
            out_pkt(b, p, t_slot);
        }
    }
}

static void mux_setup(Mux* m) {
    mux_init(m);
    m->enabled = 1; m->n_src = 1; m->src[0].enabled = 1;
    snprintf(m->src[0].kind, sizeof(m->src[0].kind), "udp");
}

static void test_mux_nit(void) {
    static Mux m;
    Bench b;
    const int64_t S = 1000000000LL;
    int64_t t0 = mux_now_ns();
    mux_setup(&m);
    bench_init(&b, t0);
    // DVB-T, 6 MHz 16-QAM 3/4 GI 1/16, as the daemon fills it
    m.muxrate_bps = 15805714;
    m.dv.freq_hz = 437000000U; m.dv.bw_mhz = 6.0; m.dv.mod_code = 1; m.dv.fec_code = 2; m.dv.gi_sel = 1;
    run(&m, &b, t0, t0 + 2 * S, 700, 100);
    Nit n1;
    nit_parse(b.nit, b.nit_len, &n1);
    CHECK(b.nit_count >= 3 && n1.ok, "mux DVB-T: %d NIT sections, parse %d", b.nit_count, n1.ok);
    CHECK(n1.network_id == 435 && n1.n_5a == 1 && n1.n_t2 == 0, "mux DVB-T: network %u, 0x5A x%d, T2 x%d", n1.network_id, n1.n_5a, n1.n_t2);
    {
        // equal to the previous builder's section but for the version the multiplexer stamps
        uint8_t ref[SI_MAX_SECTION];
        SiService sv[MUX_MAX_SRC];
        int n = 0;
        mux_services(&m, sv, &n, t0 + 2 * S, 1);
        RefDelivery rd = {437000000U, 6.0, 1, 2, 1};
        size_t l = ref_build_nit(ref, sizeof(ref), 435, n1.version, "TEZUKA", 435, 435, &rd, sv, n);
        CHECK(l == b.nit_len && !memcmp(ref, b.nit, l), "mux DVB-T: the NIT on air differs from the previous builder's");
    }
    // the same multiplexer keyed again in DVB-T2: 6 MHz 64-QAM 3/4 GI 1/16
    dvbt2_cfg_t c;
    int rc = t2_delivery(&m.dv, &c, 2, 3, 1, 6.0, 437.0);
    CHECK(rc == 0, "mux DVB-T2: no T2 configuration");
    m.dv.mod_code = 1; m.dv.fec_code = 2;                                      // the daemon leaves the DVB-T settings in place
    m.muxrate_bps = (int)(dvbt2_mod_ts_bps(&c, 6.0) + 0.5);
    b.nit_count = 0;
    b.t0 = t0 + 2 * S; b.k = 0;
    run(&m, &b, t0 + 2 * S, t0 + 4 * S, 700, 100);
    Nit n2; T2Desc d;
    nit_parse(b.nit, b.nit_len, &n2);
    t2desc_parse(n2.dt2, n2.dt2_len, &d);
    CHECK(b.nit_count >= 3 && n2.ok && d.ok, "mux DVB-T2: %d NIT sections, parse %d / %d", b.nit_count, n2.ok, d.ok);
    CHECK(n2.network_id == 0x3085 && n2.n_t2 == 1 && n2.n_5a == 0, "mux DVB-T2: network 0x%04X, T2 x%d, 0x5A x%d", n2.network_id, n2.n_t2, n2.n_5a);
    CHECK(d.t2_system_id == 0x8001 && d.plp_id == 0 && d.cell_id == 0 && d.bandwidth == 2 && d.guard == 1 && d.mode == 0 &&
          d.siso_miso == 0 && d.centre_freq_10hz == 43700000U, "mux DVB-T2: T2 descriptor fields on air");
    CHECK(n2.version != n1.version, "mux: the NIT kept version %u when the standard changed", n1.version);
    CHECK(n2.tsid == n1.tsid && n2.onid == n1.onid && n2.d41_len == n1.d41_len && !memcmp(n2.d41, n1.d41, (size_t)n1.d41_len),
          "mux: transport stream ids or service list changed with the standard");
    // and back to DVB-T
    m.dv.t2 = 0;
    m.muxrate_bps = 15805714;
    b.nit_count = 0;
    b.t0 = t0 + 4 * S; b.k = 0;
    run(&m, &b, t0 + 4 * S, t0 + 6 * S, 700, 100);
    Nit n3;
    nit_parse(b.nit, b.nit_len, &n3);
    CHECK(n3.ok && n3.network_id == 435 && n3.n_5a == 1 && n3.n_t2 == 0 && n3.version != n2.version &&
          !memcmp(n3.d5a, n1.d5a, 11), "mux: back in DVB-T the NIT is not the DVB-T one");
    printf("mux: NIT on air in DVB-T (version %u), DVB-T2 (version %u) and DVB-T again (version %u)\n", n1.version, n2.version, n3.version);
}

// DVB-T rate (bit/s) of the receive side, for the input figures below
static double dvbt_bps(double bw, int mod_bits, int fnum, int fden, int gi_den) {
    return bw * (8.0e6 / 7.0) / (2048.0 * (1.0 + 1.0 / gi_den)) * 1512.0 * mod_bits * fnum / fden * 188.0 / 204.0;
}

static void test_repeat_rate(void) {
    const int64_t S = 1000000000LL;
    // input: what a DVB-T signal delivers, of which 80 % is program (the rest null packets, which the
    // receiver side of the multiplexer does not queue); output: DVB-T2 modes above and below it
    static const struct {
        const char* what;
        double in_bw; int in_bits, in_fn, in_fd;       // DVB-T input, GI 1/32
        int mod, cod, gi; double bw;                    // DVB-T2 output
        int fits;
    } cs[] = {
        {"2 MHz QPSK 1/2 in, 2 MHz T2 16-QAM 2/3 out",   2.0, 2, 1, 2, 1, 2, 0, 2.0, 1},
        {"2 MHz QPSK 1/2 in, 6 MHz T2 64-QAM 3/4 out",   2.0, 2, 1, 2, 2, 3, 0, 6.0, 1},
        {"6 MHz 16-QAM 2/3 in, 6 MHz T2 256-QAM 5/6 out", 6.0, 4, 2, 3, 3, 5, 0, 6.0, 1},
        {"6 MHz QPSK 2/3 in, 2 MHz T2 256-QAM 3/4 out",  6.0, 2, 2, 3, 3, 3, 1, 2.0, 1},
        {"6 MHz 64-QAM 7/8 in, 2 MHz T2 QPSK 1/2 out",   6.0, 6, 7, 8, 0, 0, 0, 2.0, 0},
        {"6 MHz 16-QAM 3/4 in, 6 MHz T2 QPSK 1/2 out",   6.0, 4, 3, 4, 0, 0, 3, 6.0, 0},
    };
    for (size_t i = 0; i < sizeof(cs) / sizeof(cs[0]); ++i) {
        static Mux m;
        Bench b;
        dvbt2_cfg_t c;
        int64_t t0 = mux_now_ns();
        mux_setup(&m);
        bench_init(&b, t0);
        int rc = t2_delivery(&m.dv, &c, cs[i].mod, cs[i].cod, cs[i].gi, cs[i].bw, 437.0);
        CHECK(rc == 0, "%s: no T2 configuration (%d)", cs[i].what, rc);
        if (rc) continue;
        double out_bps = dvbt2_mod_ts_bps(&c, cs[i].bw);
        m.muxrate_bps = (int)(out_bps + 0.5);
        // one T2 frame takes frame_bytes of transport stream and lasts frame_samples: that is the rate
        double frame_s = (double)dvbt2_mod_cfg_frame_samples(&c) / (cs[i].bw * (8.0e6 / 7.0));
        CHECK(fabs((double)dvbt2_mod_cfg_frame_bytes(&c) * 8.0 / frame_s - out_bps) < 1e-3, "%s: T2 rate is not frame bytes over frame time", cs[i].what);
        double in_bps = dvbt_bps(cs[i].in_bw, cs[i].in_bits, cs[i].in_fn, cs[i].in_fd, 32);
        double in_pps = in_bps / 1504.0 * 0.80, v_pps = in_pps * 0.92, a_pps = in_pps * 0.08;
        MuxSource* s = &m.src[0];
        const int secs = 8;
        run(&m, &b, t0, t0 + secs * S, v_pps, a_pps);
        uint64_t in_media = b.v_in + b.a_in, out_media = b.v_out + b.a_out;
        // slots at or before the last 1 ms step of run(), the first at t0
        double slots_expected = floor((double)m.muxrate_bps * ((double)secs - 0.001) / 1504.0) + 1.0;
        // constant rate out, whatever comes in: one packet per slot, the slots at the T2 rate
        CHECK(fabs((double)b.slots - slots_expected) <= 1.0, "%s: %llu output packets, %.1f expected", cs[i].what,
              (unsigned long long)b.slots, slots_expected);
        CHECK(b.cc_err == 0, "%s: %llu continuity or sync errors", cs[i].what, (unsigned long long)b.cc_err);
        CHECK(b.nit_count >= secs && b.nit_len > 0, "%s: %d NIT sections in %d s", cs[i].what, b.nit_count, secs);
        if (cs[i].fits) {
            CHECK(s->ovf_pkts == 0 && s->drop_pkts == 0, "%s: drops with an input that fits (overflow %llu, drop %llu)", cs[i].what,
                  (unsigned long long)s->ovf_pkts, (unsigned long long)s->drop_pkts);
            CHECK(in_media == out_media + (uint64_t)s->q_count, "%s: in %llu != out %llu + queued %d", cs[i].what,
                  (unsigned long long)in_media, (unsigned long long)out_media, s->q_count);
            CHECK((double)s->q_count < in_pps * 0.6 + 8, "%s: %d packets queued at the end (input %.0f packets/s)", cs[i].what, s->q_count, in_pps);
            // what the program does not use is null packets
            double null_expected = slots_expected - (double)out_media;
            CHECK(b.nulls > 0 && (double)b.nulls > null_expected * 0.90 && (double)b.nulls <= null_expected,
                  "%s: %llu null packets, about %.0f expected", cs[i].what, (unsigned long long)b.nulls, null_expected);
            CHECK(!mux_src_overload(s, t0 + secs * S, NULL), "%s: overload flag set", cs[i].what);
            // the program clock on air runs at the input's pace on the output's slot clock
            double pcr_s = (double)(b.pcr1 - b.pcr0) / 27.0e6, slot_s = (double)(b.t_pcr1 - b.t_pcr0) * 1e-9;
            CHECK(b.pcr_n > 100 && fabs(pcr_s - slot_s) < 0.002, "%s: PCR ran %.6f s over %.6f s of output (%d PCRs)", cs[i].what, pcr_s, slot_s, b.pcr_n);
            CHECK(b.max_pcr_gap <= 45000000LL, "%s: %.1f ms between two PCRs", cs[i].what, (double)b.max_pcr_gap * 1e-6);
            printf("%s: %.3f Mbit/s program into %.3f Mbit/s, %llu packets forwarded, %llu null (%.0f %%), PCR gap %.1f ms\n", cs[i].what,
                   in_pps * 1504e-6, out_bps * 1e-6, (unsigned long long)out_media, (unsigned long long)b.nulls,
                   100.0 * (double)b.nulls / (double)b.slots, (double)b.max_pcr_gap * 1e-6);
        } else {
            uint64_t es_out = 0, es_drops = 0;
            for (int k = 0; k < s->n_es; ++k) { es_out += s->es[k].out_pkts; es_drops += s->es[k].drop_pkts; }
            CHECK(in_media == es_out + s->ovf_pkts + (uint64_t)s->q_count, "%s: in %llu != out %llu + dropped %llu + queued %d", cs[i].what,
                  (unsigned long long)in_media, (unsigned long long)es_out, (unsigned long long)s->ovf_pkts, s->q_count);
            CHECK(es_out == out_media, "%s: counted out %llu, seen %llu", cs[i].what, (unsigned long long)es_out, (unsigned long long)out_media);
            CHECK(es_drops + s->ovf_other_pkts == s->ovf_pkts && s->ovf_pkts > 0, "%s: per-stream drops %llu + other %llu != %llu", cs[i].what,
                  (unsigned long long)es_drops, (unsigned long long)s->ovf_other_pkts, (unsigned long long)s->ovf_pkts);
            CHECK(mux_src_overload(s, t0 + secs * S, NULL), "%s: no overload flag after %d s", cs[i].what, secs);
            // the output is still full rate and carries as much of the program as fits
            CHECK((double)out_media > slots_expected * 0.85, "%s: only %llu of %.0f slots carry the program", cs[i].what,
                  (unsigned long long)out_media, slots_expected);
            printf("%s: %.3f Mbit/s program into %.3f Mbit/s, %llu forwarded, %llu dropped and counted, overload flagged\n", cs[i].what,
                   in_pps * 1504e-6, out_bps * 1e-6, (unsigned long long)out_media, (unsigned long long)s->ovf_pkts);
        }
        for (int k = 0; k < MUX_MAX_SRC; ++k) free(m.src[k].q);
        free(m.aux.s.q);
    }
}

int main(void) {
    test_dvbt_identical();
    test_t2_fields();
    test_l1_values();
    test_mux_nit();
    test_repeat_rate();
    if (g_fail) printf("tb_si_t2: %d of %d checks FAILED\n", g_fail, g_checks);
    else printf("tb_si_t2: all checks passed (%d checks)\n", g_checks);
    return g_fail ? 1 : 0;
}
