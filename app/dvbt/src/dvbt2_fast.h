// ============================================================================
// DVB-T2 coding on whole words: what dvbt2_tx.cpp and dvbt2_rx.cpp share (C++)
// ============================================================================
// The T2 library of app/zynqrx works on one byte per bit and moves cells from
// buffer to buffer, one interleaver after the other. On the Cortex-A9 that
// costs more than the arithmetic. This header has the parts that let both
// directions do it in one pass:
//
//   CodeBytes    BCH and LDPC encoder on packed bits, the BB scrambler
//   ColumnMap    the bit interleaver as runs: for every modulation but QPSK
//                each bit of a cell label walks through the codeword one bit at
//                a time, when the parity bits are in the order of the LDPC
//                layers ("layer order": information bits, then parity bit
//                q * t + r at k + 360 * r + t). Read out of the library's
//                table, not written down a second time.
//   Helper       a second thread that shares the items of a job
//
// Everything is checked against the library: at open (CodeBytes, ColumnMap)
// and by test/dvbt2_fast_check.cpp.
// ============================================================================

#ifndef DVBT2_FAST_H
#define DVBT2_FAST_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "dect2/t2fec.h"
#include "dvbt2_frame.h"

namespace t2fast {

// 360 bits, bit t in w[t >> 5] bit (t & 31); bits 360..383 are 0
struct W360 { uint32_t w[12]; };

// The same 360 bits twice in a row, so that a rotation is a read from another place
struct D360 {
    uint32_t w[25];
    void set(const W360& x) {
        for (int i = 0; i < 11; i++) w[i] = x.w[i];
        w[11] = x.w[11] | (x.w[0] << 8);
        for (int i = 1; i < 12; i++) w[11 + i] = (x.w[i - 1] >> 24) | (x.w[i] << 8);
        w[23] = w[24] = 0;
    }
};

// acc ^= x rotated so that bit t goes to (t + s) mod 360; leaves rubbish in bits 360..383
inline void xorRot(W360& acc, const D360& x, int s) {
    const int from = 360 - s, k = from >> 5, b = from & 31;
    const uint32_t* p = x.w + k;
    uint32_t* __restrict a = acc.w;
    for (int i = 0; i < 12; i++) a[i] ^= (p[i] >> b) | ((p[i + 1] << 1) << (31 - b));
}

// the bits of each byte in the opposite order
inline uint32_t mirrorBytes(uint32_t v) {
    v = ((v >> 1) & 0x55555555u) | ((v & 0x55555555u) << 1);
    v = ((v >> 2) & 0x33333333u) | ((v & 0x33333333u) << 2);
    return ((v >> 4) & 0x0F0F0F0Fu) | ((v & 0x0F0F0F0Fu) << 4);
}

struct CodeBytes {
    int q = 0, groups = 0, kLdpc = 0, kBch = 0;
    std::vector<std::vector<dect2::LdpcCode::Conn>> layers;
    uint32_t bchTab[256][6];              // the 168 bits of the register, highest power first, left-aligned
    uint64_t spreadM[256], spreadL[256];  // a byte as 8 bytes of one bit each; first in memory: its MSB / its LSB
    std::vector<uint8_t> prbs;            // BB scrambler, packed

    void init(const dvbt2_frame_t& f, const dect2::LdpcCode& ldpc, int kbch) {
        q = ldpc.q(); groups = ldpc.groups(); kLdpc = ldpc.k(); kBch = kbch;
        layers = ldpc.layers();
        const uint64_t top40 = ((uint64_t)1 << 40) - 1;
        for (int v = 0; v < 256; v++) {
            // the register after the 8 bits of v, from zero (dvbt2_bch_encode, a byte at a time)
            uint64_t s0 = 0, s1 = 0, s2 = 0;
            for (int i = 7; i >= 0; i--) {
                unsigned fb = ((unsigned)v >> i & 1) ^ (unsigned)((s2 >> 39) & 1);
                s2 = ((s2 << 1) | (s1 >> 63)) & top40;
                s1 = (s1 << 1) | (s0 >> 63);
                s0 <<= 1;
                if (fb) { s0 ^= f.bch_g[0]; s1 ^= f.bch_g[1]; s2 ^= f.bch_g[2]; }
            }
            uint32_t* t = bchTab[v];
            t[0] = (uint32_t)(s2 >> 8);
            t[1] = (uint32_t)(s2 << 24) | (uint32_t)(s1 >> 40);
            t[2] = (uint32_t)(s1 >> 8);
            t[3] = (uint32_t)(s1 << 24) | (uint32_t)(s0 >> 40);
            t[4] = (uint32_t)(s0 >> 8);
            t[5] = (uint32_t)(s0 << 24);
            uint8_t m[8], l[8];
            for (int i = 0; i < 8; i++) { l[i] = (uint8_t)((v >> i) & 1); m[7 - i] = l[i]; }
            memcpy(&spreadM[v], m, 8);
            memcpy(&spreadL[v], l, 8);
        }
        const uint8_t* pr = dect2::bbRandomiser();
        prbs.assign((size_t)kbch / 8, 0);
        for (int i = 0; i < kbch; i++) prbs[(size_t)(i >> 3)] |= (uint8_t)(pr[i] << (7 - (i & 7)));
    }

    // The 21 parity bytes of kBch / 8 message bytes (first bit = MSB)
    void bch(const uint8_t* bytes, uint8_t parity[21]) const {
        uint32_t r0 = 0, r1 = 0, r2 = 0, r3 = 0, r4 = 0, r5 = 0;
        for (int i = 0, n = kBch / 8; i < n; i++) {
            const uint32_t* t = bchTab[(r0 >> 24) ^ bytes[i]];
            r0 = ((r0 << 8) | (r1 >> 24)) ^ t[0];
            r1 = ((r1 << 8) | (r2 >> 24)) ^ t[1];
            r2 = ((r2 << 8) | (r3 >> 24)) ^ t[2];
            r3 = ((r3 << 8) | (r4 >> 24)) ^ t[3];
            r4 = ((r4 << 8) | (r5 >> 24)) ^ t[4];
            r5 = (r5 << 8) ^ t[5];
        }
        const uint32_t r[6] = {r0, r1, r2, r3, r4, r5};
        for (int i = 0; i < 21; i++) parity[i] = (uint8_t)(r[i >> 2] >> (24 - 8 * (i & 3)));
    }

    struct Work { std::vector<D360> info; std::vector<W360> par; };   // one per thread

    // The LDPC parity of kLdpc / 8 packed bytes into wk.par: bit t of row r is parity bit q * t + r
    void ldpc(const uint8_t* bytes, Work& wk) const {
        wk.info.resize((size_t)groups);
        wk.par.resize((size_t)q);
        for (int g = 0; g < groups; g++) {
            W360 x;
            x.w[11] = 0;
            memcpy(x.w, bytes + g * 45, 45);      // little endian: byte 0 has the bits 0..7
            for (int i = 0; i < 12; i++) x.w[i] = mirrorBytes(x.w[i]);
            wk.info[(size_t)g].set(x);
        }
        // before accumulation bit t of row r is the sum of the groups that reach row r, rotated
        W360 all = {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}};
        for (int r = 0; r < q; r++) {
            W360 row = {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}};
            for (const dect2::LdpcCode::Conn& c : layers[(size_t)r]) xorRot(row, wk.info[(size_t)c.group], c.shift);
            row.w[11] &= 0xFFu;
            for (int i = 0; i < 12; i++) all.w[i] ^= row.w[i];
            wk.par[(size_t)r] = row;
        }
        // accumulator p[j] ^= p[j-1] over j = q*t + r. The last row ends up as the running sum over t of `all`
        W360 prev;
        uint32_t carry = 0;
        for (int i = 0; i < 12; i++) {
            uint32_t x = all.w[i];
            x ^= x << 1; x ^= x << 2; x ^= x << 4; x ^= x << 8; x ^= x << 16;
            if (carry) x = ~x;
            carry = x >> 31;
            prev.w[i] = x;
        }
        prev.w[11] &= 0xFFu;
        // row 0 takes the last row of the column before; then each row adds the one above
        for (int i = 11; i >= 0; i--) prev.w[i] = (prev.w[i] << 1) | (i ? prev.w[i - 1] >> 31 : 0);
        prev.w[11] &= 0xFFu;
        for (int r = 0; r < q; r++) {
            W360& row = wk.par[(size_t)r];
            for (int i = 0; i < 12; i++) { row.w[i] ^= prev.w[i]; prev.w[i] = row.w[i]; }
        }
    }
};

// The bit interleaver of 16-QAM, 64-QAM and 256-QAM. A group of `cols` bits makes `cells` cells; bit e of group j is the
// bit at(e, j) of the codeword in layer order, which runs on with j but for one jump (the column twist).
struct ColumnMap {
    bool ok = false;
    int cols = 0, cells = 0, bits = 0, rows = 0;
    int start[16], jump[16], base[16];
    std::vector<int> cuts;   // rows where some run jumps, with 0 and `rows`

    int at(int e, int j) const { return j < jump[e] ? start[e] + j : base[e] + (j - jump[e]); }
    void init(const dect2::PlpFec& fec, const dect2::FecDims& d) {
        ok = false;
        if (fec.mod == 0 || !fec.shortFrame) return;
        const std::vector<int>& map = dect2::bitInterleaverMap(fec);
        bits = d.bitsPerCell;
        cols = fec.mod == 2 ? 12 : 8;
        cells = cols / bits;
        rows = d.nLdpc / cols;
        cuts.assign(1, 0);
        for (int e = 0; e < cols; e++) {
            int last = 0, jumps = 0;
            jump[e] = rows;
            base[e] = 0;
            for (int j = 0; j < rows; j++) {
                int i = map[(size_t)(j * cols + e)];
                if (i >= d.kLdpc) { const int p = i - d.kLdpc; i = d.kLdpc + 360 * (p % d.q) + p / d.q; }
                if (j == 0) start[e] = i;
                else if (i != last + 1) { jump[e] = j; base[e] = i; jumps++; cuts.push_back(j); }
                last = i;
            }
            if (jumps > 1) return;
        }
        cuts.push_back(rows);
        for (size_t i = 1; i < cuts.size(); i++)
            for (size_t k = i; k > 0 && cuts[k] < cuts[k - 1]; k--) std::swap(cuts[k], cuts[k - 1]);
        ok = true;
    }
};

// Where each item of a sequence goes: offsets from the lowest place of its part (a FEC block, an OFDM symbol), in 16 bits
// when they fit, which without time interleaving they do. 0 = nowhere.
struct Places {
    std::vector<int32_t> low;       // per part
    std::vector<uint16_t> near_;
    std::vector<int32_t> far_;
    bool wide = false;
    // place[i] < 0 = nowhere. Part p is the items first[p] .. first[p + 1].
    void init(const std::vector<int32_t>& place, const std::vector<int>& first) {
        const size_t parts = first.size() - 1;
        low.assign(parts, 0);
        near_.assign(place.size(), 0);
        wide = false;
        for (size_t p = 0; p < parts && !wide; p++) {
            int32_t lo = INT32_MAX, hi = -1;
            for (int i = first[p]; i < first[p + 1]; i++) if (place[(size_t)i] >= 0) { lo = std::min(lo, place[(size_t)i]); hi = std::max(hi, place[(size_t)i]); }
            if (hi < 0) continue;
            if (hi - lo + 1 > 0xFFFF) { wide = true; break; }
            low[p] = lo - 1;
            for (int i = first[p]; i < first[p + 1]; i++) near_[(size_t)i] = place[(size_t)i] < 0 ? 0 : (uint16_t)(place[(size_t)i] - low[p]);
        }
        if (wide) { far_ = place; near_.clear(); }
    }
};

// One helper thread next to the caller's. run() hands out the items 0..n-1 to both and returns when all are
// done. The thread inherits the scheduling of the thread that starts it (real time in the transmit daemon).
struct Helper {
    typedef void (*Fn)(void* ctx, int item, int thread);
    std::thread th;
    std::mutex m;
    std::condition_variable cv_go, cv_done;
    std::atomic<int> next{0};
    Fn fn = nullptr;
    void* ctx = nullptr;
    int n = 0;
    unsigned gen = 0, seen = 0;     // under m; seen == gen: the helper has finished the last job
    bool stop = false;

    void items(int t) { for (int i; (i = next.fetch_add(1)) < n;) fn(ctx, i, t); }
    bool running() const { return th.joinable(); }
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
    void run(int count, Fn f, void* c) {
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

} // namespace t2fast

#endif // DVBT2_FAST_H
