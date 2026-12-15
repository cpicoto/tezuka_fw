// DVB-T2 transmit chain, see dvbt2_tx.h. The coding is the T2 library of app/zynqrx
// (dect2/t2fec.h); the framing is dvbt2_frame.h.
//
// Build: C++20, with app/zynqrx/src/t2fec.cpp, t2fec_tables.cpp and ldpc.cpp,
//        -I app/zynqrx/include -I app/zynqrx/src
#include "dvbt2_tx.h"

#include <atomic>
#include <complex>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

#include "dect2/t2fec.h"

using namespace dect2;

static_assert(sizeof(cf32) == sizeof(dvbt2_cf), "cell layouts differ");

// ---------------------------------------------------------------------------
// Fast encoders. The library's BCH and LDPC encoders work a bit at a time,
// which is most of the transmit time. These do the same work a byte and a
// 360-bit word at a time; dvbt2_tx_open checks them against the library on
// random data and falls back to the library if they ever disagree.
// ---------------------------------------------------------------------------
namespace {

// 360 bits, bit t in w[t >> 6] bit (t & 63); bits 360..383 stay 0
struct W360 { uint64_t w[6]; };
const uint64_t kTop40 = ((uint64_t)1 << 40) - 1;

inline void xorRotl(W360& acc, const W360& x, int s) { // acc ^= x rotated so that bit t goes to (t + s) mod 360
    if (s == 0) { for (int i = 0; i < 6; i++) acc.w[i] ^= x.w[i]; return; }
    uint64_t lo[6] = {0, 0, 0, 0, 0, 0}, hi[6] = {0, 0, 0, 0, 0, 0};
    int ws = s >> 6, bs = s & 63;                 // x << s
    for (int i = 5; i >= ws; i--) {
        uint64_t v = x.w[i - ws] << bs;
        if (bs && i - ws - 1 >= 0) v |= x.w[i - ws - 1] >> (64 - bs);
        lo[i] = v;
    }
    int r = 360 - s, wr = r >> 6, br = r & 63;    // x >> (360 - s)
    for (int i = 0; i + wr < 6; i++) {
        uint64_t v = x.w[i + wr] >> br;
        if (br && i + wr + 1 < 6) v |= x.w[i + wr + 1] << (64 - br);
        hi[i] = v;
    }
    for (int i = 0; i < 5; i++) acc.w[i] ^= lo[i] | hi[i];
    acc.w[5] ^= (lo[5] | hi[5]) & kTop40;
}

struct FastEnc {
    bool ok = false;
    int q = 0, groups = 0, kLdpc = 0, kBch = 0;
    std::vector<std::vector<LdpcCode::Conn>> layers;
    uint64_t bchTab[256][3];
    uint64_t spread[256];                 // a byte as 8 bytes of one bit each, first bit first in memory
    std::vector<uint8_t> prbsBytes;       // BB scrambler, packed
    struct Work { std::vector<W360> info, par; };   // one per thread

    void init(const dvbt2_frame_t& f, const LdpcCode& ldpc, int kbch) {
        q = ldpc.q(); groups = ldpc.groups(); kLdpc = ldpc.k(); kBch = kbch;
        layers = ldpc.layers();
        for (int v = 0; v < 256; v++) {
            // BCH: the register after the 8 bits of v, from zero (dvbt2_bch_encode, a byte at a time)
            uint64_t s0 = 0, s1 = 0, s2 = 0;
            for (int i = 7; i >= 0; i--) {
                unsigned fb = ((unsigned)v >> i & 1) ^ (unsigned)((s2 >> 39) & 1);
                s2 = ((s2 << 1) | (s1 >> 63)) & kTop40;
                s1 = (s1 << 1) | (s0 >> 63);
                s0 <<= 1;
                if (fb) { s0 ^= f.bch_g[0]; s1 ^= f.bch_g[1]; s2 ^= f.bch_g[2]; }
            }
            bchTab[v][0] = s0; bchTab[v][1] = s1; bchTab[v][2] = s2;
            uint8_t b[8];
            for (int i = 0; i < 8; i++) b[i] = (uint8_t)((v >> (7 - i)) & 1);
            memcpy(&spread[v], b, 8);
        }
        const uint8_t* pr = bbRandomiser();
        prbsBytes.assign((size_t)kbch / 8, 0);
        for (int i = 0; i < kbch; i++) prbsBytes[(size_t)(i >> 3)] |= (uint8_t)(pr[i] << (7 - (i & 7)));
    }

    // BCH parity of `bytes` (kBch / 8 of them, first bit = MSB), written as 168 bits of one byte each
    void bch(const uint8_t* bytes, uint8_t* parity) const {
        uint64_t s0 = 0, s1 = 0, s2 = 0;
        for (int i = 0, n = kBch / 8; i < n; i++) {
            const uint64_t* t = bchTab[(unsigned)((s2 >> 32) & 0xFF) ^ bytes[i]];
            s2 = (((s2 << 8) | (s1 >> 56)) & kTop40) ^ t[2];
            s1 = ((s1 << 8) | (s0 >> 56)) ^ t[1];
            s0 = (s0 << 8) ^ t[0];
        }
        for (int i = 0; i < 168; i++) {
            parity[i] = (uint8_t)((s2 >> 39) & 1);
            s2 = ((s2 << 1) | (s1 >> 63)) & kTop40;
            s1 = (s1 << 1) | (s0 >> 63);
            s0 <<= 1;
        }
    }

    // LDPC parity: bits[0..kLdpc) in, bits[kLdpc..n) out, one byte per bit
    void ldpc(uint8_t* bits, Work& wk) const {
        wk.info.resize((size_t)groups);
        wk.par.resize((size_t)q);
        std::vector<W360>& info = wk.info;
        std::vector<W360>& par = wk.par;
        for (int g = 0; g < groups; g++) {
            const uint8_t* b = bits + g * 360;
            W360& x = info[(size_t)g];
            for (int w = 0; w < 6; w++) {
                uint64_t v = 0;
                for (int i = 0, n = w < 5 ? 64 : 40; i < n; i++) v |= (uint64_t)b[w * 64 + i] << i;
                x.w[w] = v;
            }
        }
        // parity bit q*t + r, before accumulation, is bit t of row r: the sum of the groups that reach row r, rotated
        W360 all = {{0, 0, 0, 0, 0, 0}};
        for (int r = 0; r < q; r++) {
            W360& row = par[(size_t)r];
            row = W360{{0, 0, 0, 0, 0, 0}};
            for (const LdpcCode::Conn& c : layers[(size_t)r]) xorRotl(row, info[(size_t)c.group], c.shift);
            for (int i = 0; i < 6; i++) all.w[i] ^= row.w[i];
        }
        // accumulator p[j] ^= p[j-1] over j = q*t + r. The last row ends up as the running sum over t of `all`
        W360 last;
        uint64_t carry = 0;
        for (int i = 0; i < 6; i++) {
            uint64_t x = all.w[i];
            x ^= x << 1; x ^= x << 2; x ^= x << 4; x ^= x << 8; x ^= x << 16; x ^= x << 32;
            if (carry) x = ~x;
            carry = x >> 63;
            last.w[i] = x;
        }
        last.w[5] &= kTop40;
        // row 0 takes the last row of the column before; then each row adds the one above
        W360 prev;
        for (int i = 5; i >= 0; i--) prev.w[i] = (last.w[i] << 1) | (i ? last.w[i - 1] >> 63 : 0);
        prev.w[5] &= kTop40;
        uint8_t* p = bits + kLdpc;
        for (int r = 0; r < q; r++) {
            W360& row = par[(size_t)r];
            for (int i = 0; i < 6; i++) { row.w[i] ^= prev.w[i]; prev.w[i] = row.w[i]; }
            for (int t = 0; t < 360; t++) p[q * t + r] = (uint8_t)((row.w[t >> 6] >> (t & 63)) & 1);
        }
    }
};

// One helper thread next to the caller's. run() hands out the items 0..n-1 to both and returns when all are
// done. The thread inherits the scheduling of the thread that opened the transmitter (real time in the daemon).
struct Helper {
    std::thread th;
    std::mutex m;
    std::condition_variable cv_go, cv_done;
    std::atomic<int> next{0};
    dvbt2_tx_item_fn fn = nullptr;
    void* ctx = nullptr;
    int n = 0;
    unsigned gen = 0, seen = 0;     // under m; seen == gen: the helper has finished the last job
    bool stop = false;

    void items(int t) { for (int i; (i = next.fetch_add(1)) < n;) fn(ctx, i, t); }
    void start() {
        if (th.joinable()) return;
        th = std::thread([this] {
            std::unique_lock<std::mutex> l(m);
            for (;;) {
                cv_go.wait(l, [this] { return stop || seen != gen; });
                if (stop) return;
                l.unlock();
                items(1);
                l.lock();
                seen = gen;
                cv_done.notify_one();
            }
        });
    }
    void run(int count, dvbt2_tx_item_fn f, void* c) {
        if (!th.joinable()) { for (int i = 0; i < count; i++) f(c, i, 0); return; }
        {
            std::lock_guard<std::mutex> l(m);
            fn = f; ctx = c; n = count;
            next = 0;
            gen++;
        }
        cv_go.notify_one();
        items(0);
        std::unique_lock<std::mutex> l(m);
        cv_done.wait(l, [this] { return seen == gen; });
    }
    void end() {
        if (!th.joinable()) return;
        { std::lock_guard<std::mutex> l(m); stop = true; }
        cv_go.notify_one();
        th.join();
        stop = false;
    }
    ~Helper() { end(); }
};

} // namespace

struct dvbt2_tx {
    struct Scratch { FastEnc::Work enc; std::vector<uint8_t> bits; std::vector<uint16_t> labels; std::vector<cf32> block; };
    Scratch scratch[2];                // the caller's thread, the helper
    Helper helper;
    FastEnc fast;
    std::vector<uint8_t> bytes;
    dvbt2_frame_t frame;
    PlpFec fec;
    FecDims dims;
    int dfl = 0;          // data field bits of a BB frame (Kbch - 80, no padding)
    int frame_idx = 0;
    int pkt_pos = 0;      // byte position in the current 188-byte packet at the next input byte
    uint8_t crc = 0;      // CRC-8 of the packet in progress (sent in place of the next sync byte)
    uint8_t crc_tab[256];
    std::vector<cf32> plp, plp_il;
    std::vector<dvbt2_cf> mapped;
};

static int frame_cfg_ok(const dvbt2_cfg_t* cfg, dvbt2_frame_t* f) { return dvbt2_frame_init(f, cfg); }

extern "C" int dvbt2_tx_max_fec_blocks(const dvbt2_cfg_t* cfg) {
    dvbt2_frame_t* f = new (std::nothrow) dvbt2_frame_t;
    if (!f) return 0;
    dvbt2_cfg_t c = *cfg;
    c.fec_blocks = 1;
    int n = 0;
    if (frame_cfg_ok(&c, f) == 0) n = (f->plp_cells + f->dummy_cells) / f->cells_per_block;
    delete f;
    return n > 1023 ? 1023 : n;
}

extern "C" dvbt2_tx_t* dvbt2_tx_open(const dvbt2_cfg_t* cfg, int* err) {
    dvbt2_tx* tx = new (std::nothrow) dvbt2_tx;
    if (!tx) { if (err) *err = -4; return nullptr; }
    int rc = dvbt2_frame_init(&tx->frame, cfg);
    tx->fec.shortFrame = true;
    tx->fec.rate = cfg->plp_cod;
    tx->fec.mod = cfg->plp_mod;
    tx->fec.rotation = cfg->plp_rotation != 0;
    tx->dims = fecDims(tx->fec);
    if (rc == 0 && (!tx->dims.ok || tx->dims.cellsPerBlock != tx->frame.cells_per_block)) rc = -1;
    // the time interleaver splits the frame's FEC blocks over ti_blocks interleaver blocks
    if (rc == 0 && (cfg->ti_blocks > cfg->fec_blocks || cfg->hem)) rc = -1; // high efficiency mode is not built
    if (rc) { if (err) *err = rc; delete tx; return nullptr; }
    tx->dfl = tx->dims.kBch - 80;
    // CRC-8 of the baseband framing, x^8 + x^7 + x^6 + x^4 + x^2 + 1, a byte at a time
    for (int v = 0; v < 256; v++) {
        unsigned c = (unsigned)v;
        for (int k = 0; k < 8; k++) c = (c & 0x80) ? ((c << 1) ^ 0xD5) : (c << 1);
        tx->crc_tab[v] = (uint8_t)c;
    }
    // the fast encoders, checked against the library on three random blocks
    {
        const int kbch = tx->dims.kBch, kl = tx->dims.kLdpc, n = tx->dims.nLdpc;
        const BchCode& bch = bchFor(tx->fec);
        const LdpcCode& ldpc = ldpcFor(tx->fec);
        tx->fast.init(tx->frame, ldpc, kbch);
        tx->bytes.resize((size_t)kbch / 8);
        bool same = ldpc.q() * 360 == n - kl && ldpc.groups() * 360 == kl && kbch % 8 == 0 && kl == kbch + 168;
        uint32_t lfsr = 0x1234567u;
        std::vector<uint8_t> a, b;
        for (int trial = 0; trial < 3 && same; trial++) {
            a.assign((size_t)n, 0);
            for (int i = 0; i < kbch / 8; i++) {
                lfsr = lfsr * 1664525u + 1013904223u;
                uint8_t byte = trial == 2 ? 0xFF : (uint8_t)(lfsr >> 24);
                tx->bytes[(size_t)i] = byte;
                memcpy(&a[(size_t)i * 8], &tx->fast.spread[byte], 8);
            }
            b.assign(a.begin(), a.begin() + kbch);
            tx->fast.bch(tx->bytes.data(), &a[(size_t)kbch]);
            tx->fast.ldpc(a.data(), tx->scratch[0].enc);
            bch.encode(b, kbch);
            b.resize((size_t)n);
            ldpc.encode(b);
            same = a == b;
        }
        tx->fast.ok = same;
    }
    for (auto& sc : tx->scratch) {
        sc.bits.resize((size_t)tx->dims.nLdpc);
        sc.labels.resize((size_t)tx->dims.cellsPerBlock);
    }
    tx->bytes.resize((size_t)cfg->fec_blocks * (size_t)(tx->dims.kBch / 8));
    tx->plp.resize((size_t)tx->frame.plp_cells);
    tx->mapped.resize((size_t)tx->frame.frame_cells);
    if (err) *err = 0;
    return tx;
}

extern "C" void dvbt2_tx_close(dvbt2_tx_t* tx) { delete tx; }
extern "C" int dvbt2_tx_fast(const dvbt2_tx_t* tx) { return tx->fast.ok ? 1 : 0; }
extern "C" void dvbt2_tx_set_fast(dvbt2_tx_t* tx, int on) { if (!on) tx->fast.ok = false; }
extern "C" void dvbt2_tx_set_threads(dvbt2_tx_t* tx, int threads) {
    if (threads < 2) { tx->helper.end(); return; }
    try { tx->helper.start(); } catch (...) {}   // no thread to be had: go on with one
}
extern "C" void dvbt2_tx_parallel(dvbt2_tx_t* tx, int n, dvbt2_tx_item_fn fn, void* ctx) { tx->helper.run(n, fn, ctx); }
extern "C" int dvbt2_tx_frame_bytes(const dvbt2_tx_t* tx) { return tx->frame.cfg.fec_blocks * tx->dfl / 8; }
extern "C" const dvbt2_frame_t* dvbt2_tx_layout(const dvbt2_tx_t* tx) { return &tx->frame; }

// One FEC block from its BB frame (tx->bytes, scrambled): BCH, LDPC, bit interleaver, mapper. The blocks of a
// frame do not depend on each other.
static void encodeBlock(void* ctx, int b, int t) {
    dvbt2_tx* tx = static_cast<dvbt2_tx*>(ctx);
    dvbt2_tx::Scratch& s = tx->scratch[t];
    const int kbch = tx->dims.kBch, n = tx->dims.nLdpc, cpb = tx->dims.cellsPerBlock, bpc = tx->dims.bitsPerCell;
    const std::vector<int>& map = bitInterleaverMap(tx->fec);
    std::vector<uint8_t>& v = s.bits;
    const uint8_t* by = &tx->bytes[(size_t)b * (size_t)(kbch / 8)];
    v.resize((size_t)n);
    for (int i = 0; i < kbch / 8; i++) memcpy(&v[(size_t)i * 8], &tx->fast.spread[by[i]], 8);
    if (tx->fast.ok) {
        tx->fast.bch(by, &v[(size_t)kbch]);
        tx->fast.ldpc(v.data(), s.enc);
    } else {
        v.resize((size_t)kbch);
        bchFor(tx->fec).encode(v, kbch);
        v.resize((size_t)n);
        ldpcFor(tx->fec).encode(v);
    }
    for (int c = 0; c < cpb; c++) {
        unsigned l = 0;
        for (int p = 0; p < bpc; p++) l = (l << 1) | v[(size_t)map[(size_t)(c * bpc + p)]];
        s.labels[(size_t)c] = (uint16_t)l;
    }
    qamMapBlock(tx->fec, s.labels, s.block);
    std::copy(s.block.begin(), s.block.end(), tx->plp.begin() + (size_t)b * (size_t)cpb);
}

extern "C" void dvbt2_tx_frame(dvbt2_tx_t* tx, const uint8_t* ts, dvbt2_cf* cells) {
    const int kbch = tx->dims.kBch;
    const int blocks = tx->frame.cfg.fec_blocks, dfl_bytes = tx->dfl / 8;
    const uint8_t* pb = tx->fast.prbsBytes.data();

    // the BB frames, scrambled, as bytes: in order, the packet CRCs run on from block to block
    for (int b = 0; b < blocks; b++) {
        // BBHEADER, normal mode: TS, single stream, CCM, no ISSY, no null-packet deletion
        BbHeader h;
        uint8_t hdr[80];
        h.dfl = tx->dfl;
        h.syncd = tx->pkt_pos ? (188 - tx->pkt_pos) * 8 : 0; // bits to the first packet start
        buildBbHeader(h, hdr);
        uint8_t* by = &tx->bytes[(size_t)b * (size_t)(kbch / 8)];
        for (int i = 0; i < 10; i++) {
            unsigned x = 0;
            for (int k = 0; k < 8; k++) x = (x << 1) | hdr[i * 8 + k];
            by[i] = (uint8_t)(x ^ pb[i]);
        }
        // data field: the TS bytes, each sync byte replaced by the CRC-8 of the packet before it
        for (int i = 0; i < dfl_bytes; i++) {
            uint8_t byte = *ts++;
            if (tx->pkt_pos == 0) {
                byte = tx->crc;
                tx->crc = 0;
            } else {
                tx->crc = tx->crc_tab[tx->crc ^ byte];
            }
            if (++tx->pkt_pos == 188) tx->pkt_pos = 0;
            by[10 + i] = (uint8_t)(byte ^ pb[10 + i]);
        }
    }
    tx->helper.run(blocks, encodeBlock, tx);
    cellInterleave(tx->fec, blocks, tx->frame.cfg.ti_blocks, tx->plp, tx->plp_il);
    dvbt2_frame_map(&tx->frame, tx->frame_idx, reinterpret_cast<const dvbt2_cf*>(tx->plp_il.data()), tx->mapped.data());
    dvbt2_freq_interleave(&tx->frame, tx->mapped.data(), cells);
    tx->frame_idx = (tx->frame_idx + 1) % tx->frame.cfg.num_t2_frames;
}
