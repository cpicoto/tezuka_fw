// Bit-accurate integer model of the DVB-T2 16k LDPC decoder rtl/dvbt2_ldpc_dec.v, and the
// construction of its schedule ROM from the software library's code tables
// (app/zynqrx: dect2::ldpcFor). Used by gen_t2_ldpc_tables.cpp (writes the ROM the RTL reads)
// and by tb_t2_ldpc.cpp (RTL against this model; this model against the float decoder).
//
// The code, seen by the decoder (docs/t2_ldpc_decoder.md):
//   16200 bits = 45 groups of 360; group g < K/360 holds information bits g*360 .. g*360+359,
//   group K/360 + r holds the parity bits r + q*m (m = 0..359). Check r + q*m ("layer r, lane m")
//   reads, for each (group, shift) of layer r, bit (m - shift) mod 360 of that group, its own
//   parity bit (group K/360+r, lane m) and the parity bit before it (group K/360+r-1, lane m;
//   for r = 0 group K/360+q-1, lane m-1, and nothing for m = 0).
//   With P lanes in parallel (P divides 360, B = 360/P) lane m = v + B*u: a memory word holds the
//   P values u = 0..P-1 of one (group, v), and "sub-layer" (r, v) is P checks whose every
//   connection is one word, rotated by a number of lanes.
//
// The schedule: sub-layers in the order r outer, v inner, each padded with idle entries to the
// same length Lc. The ROM holds one word per connection of a layer; the B sub-layers of the layer
// use the same words in the same order, each with its own v (LayerEntry::at). Stream A (read,
// subtract the old message, minimum search) handles one entry per clock; stream B (new message
// minus old message, rotated back, added to the stored value)
// handles the same entries Lc + 5 clocks later; its write lands 4 clocks after that. So a read
// of entry x sees the writes of entries <= x - (Lc + 9). The order inside a layer is chosen
// so that the same word never comes twice within 3 entries (stream B reads and rewrites it) and
// never exactly Lc + 8 entries apart (a read and a write of one word on the same clock edge).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "dect2/ldpc.h"
#include "dect2/t2fec.h"

namespace t2ldpc {

constexpr int kN = 16200, kZ = 360, kGroups = 45;
constexpr int kLMax = 127;      // stored (posterior) values, 8 bits, symmetric
constexpr int kMagMax = 63;     // |value - old message| is clamped to 6 bits for the minimum search
constexpr int kPipeB = 5;       // stream B runs Lc + kPipeB clocks behind stream A
constexpr int kPipeW = 4;       // and its write lands kPipeW clocks later

struct Entry {                   // one schedule entry of one sub-layer, as the streams see it
    bool nop = true, mask = false;
    int word = 0, shift = 0;     // check lane u reads lane (u + shift) mod P of the word
};

struct LayerEntry {              // one ROM word: a connection of layer r, the same for its B sub-layers
    bool nop = true, mask0 = false;   // mask0: lane 0 is masked in sub-layer v = 0
    int gb = 0;                  // group * B, the first word of the group
    int sv = 0;                  // sub-layer v reads word gb + (v - sv) mod B
    int sh0 = 0;                 // rotation when v >= sv; one lane less (mod P) when v < sv
    Entry at(int v, int P, int B) const {
        Entry e;
        e.nop = nop;
        if (nop) return e;
        e.mask = mask0 && v == 0;
        e.word = gb + (v >= sv ? v - sv : v - sv + B);
        e.shift = v >= sv ? sh0 : (sh0 == 0 ? P - 1 : sh0 - 1);
        return e;
    }
};

struct Code {
    int rate = 0, P = 0, B = 0, K = 0, q = 0, kg = 0, lc = 0, nsub = 0, ne = 0, edges = 0;
    std::vector<LayerEntry> lrom; // q * lc ROM words
    std::vector<Entry> rom;       // the same expanded: ne = nsub * lc entries, sub-layer (r, v) at (r * B + v) * lc
    int words() const { return kGroups * B; }
    int clocksPerIteration() const { return ne + lc + kPipeB + 8; }
};

inline int scale(int x) { return (13 * x + 8) >> 4; }   // normalised min-sum, 13/16 (as the 8-bit software decoder)

inline Code build(int rate, int P) {
    dect2::PlpFec f;
    f.shortFrame = true; f.rate = rate; f.mod = 0;
    const dect2::LdpcCode& c = dect2::ldpcFor(f);
    Code k;
    k.rate = rate; k.P = P; k.B = kZ / P; k.K = c.k(); k.q = c.q(); k.kg = c.groups();
    if (kZ % P || c.n() != kN || k.kg * kZ != k.K || (k.kg + k.q) != kGroups) { fprintf(stderr, "t2ldpc: unexpected code\n"); exit(2); }
    const int B = k.B;
    std::vector<std::vector<LayerEntry>> layers;
    for (int r = 0; r < k.q; r++) {
        std::vector<LayerEntry> es;
        auto add = [&](int group, int shift, bool mask0) {
            LayerEntry e;
            e.nop = false; e.mask0 = mask0; e.gb = group * B; e.sv = shift % B; e.sh0 = (P - shift / B) % P;
            es.push_back(e);
        };
        for (const auto& cn : c.layers()[(size_t)r]) add(cn.group, cn.shift, false);
        add(k.kg + r, 0, false);
        if (r > 0) add(k.kg + r - 1, 0, false);
        else add(k.kg + k.q - 1, 1, true);      // lane 0 of sub-layer (0, 0) is check 0: no parity bit before it
        k.edges += (int)es.size() * kZ - (r == 0 ? 1 : 0);
        if ((int)es.size() > k.lc) k.lc = (int)es.size();
        layers.push_back(es);
    }
    k.nsub = k.q * B;
    k.ne = k.nsub * k.lc;
    // order inside each layer (the same for its B sub-layers)
    const int far = k.lc + kPipeB + kPipeW - 1;     // read and write on the same clock edge
    uint32_t seed = 12345u + (uint32_t)rate * 977u + (uint32_t)P;
    auto rnd = [&]() { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    for (int r = 0; r < k.q; r++) {
        std::vector<LayerEntry> es = layers[(size_t)r];
        es.resize((size_t)k.lc);
        const size_t base = k.rom.size();
        bool placed = false;
        for (int attempt = 0; attempt < 200000 && !placed; attempt++) {
            if (attempt) for (int i = k.lc - 1; i > 0; i--) std::swap(es[(size_t)i], es[(size_t)(rnd() % (uint32_t)(i + 1))]);
            k.rom.resize(base);
            for (int v = 0; v < B; v++) for (int i = 0; i < k.lc; i++) k.rom.push_back(es[(size_t)i].at(v, P, B));
            placed = true;
            for (size_t x = base; x < k.rom.size() && placed; x++) {
                if (k.rom[x].nop) continue;
                for (int d : {1, 2, far}) {
                    if (x < (size_t)d) continue;
                    const Entry& o = k.rom[x - (size_t)d];
                    if (!o.nop && o.word == k.rom[x].word) placed = false;
                }
            }
        }
        if (!placed) { fprintf(stderr, "t2ldpc: no valid order for rate %d layer %d\n", rate, r); exit(2); }
        k.lrom.insert(k.lrom.end(), es.begin(), es.end());
    }
    return k;
}

// The decoder. llr: N values in codeword order, -32..31, positive = bit 0.
struct Model {
    const Code& k;
    std::vector<int8_t> L;                       // [words][P]
    std::vector<uint8_t> m1, m2, idx, tot;       // records [nsub][P]
    std::vector<uint8_t> sgn;                    // [ne][P]
    std::vector<int8_t> fRold;                   // [ne][P] the old message, kept from stream A for stream B
    std::vector<uint8_t> fQs;
    explicit Model(const Code& code) : k(code) {
        L.assign((size_t)k.words() * k.P, 0);
        m1.assign((size_t)k.nsub * k.P, 0); m2 = m1; idx = m1; tot = m1;
        sgn.assign((size_t)k.ne * k.P, 0); fQs = sgn;
        fRold.assign((size_t)k.ne * k.P, 0);
    }
    void wordLane(int bit, int& word, int& lane) const {
        int g, m;
        if (bit < k.K) { g = bit / kZ; m = bit % kZ; }
        else { const int j = bit - k.K; g = k.kg + j % k.q; m = j / k.q; }
        word = g * k.B + m % k.B; lane = m / k.B;
    }
    // returns true when the decoder reports the parity checks as passed; hard = N decided bits
    bool decode(const int8_t* llr, int maxIter, std::vector<uint8_t>& hard, int* iters) {
        const int P = k.P, lc = k.lc, ne = k.ne;
        for (int i = 0; i < kN; i++) { int w, l; wordLane(i, w, l); L[(size_t)w * P + l] = llr[i]; }
        const int delta = lc + kPipeB + kPipeW;
        std::vector<uint8_t> am1(P), am2(P), aidx(P), atot(P), par(P);
        std::vector<uint8_t> om1(P), om2(P), oidx(P), otot(P);
        if (maxIter < 1) maxIter = 1;
        bool ok = false;
        int it = 0;
        for (; it < maxIter; it++) {
            bool synFail = false, flip = false;
            for (int x = 0; x < ne + delta; x++) {
                const int y = x - delta;
                if (y >= 0) {                                    // stream B
                    const Entry& e = k.rom[(size_t)y];
                    if (!e.nop) {
                        const int sub = y / lc, pos = y % lc;
                        const size_t rb = (size_t)sub * P;
                        for (int u = 0; u < P; u++) {
                            if (e.mask && u == 0) continue;
                            const int mag = pos == idx[rb + u] ? m2[rb + u] : m1[rb + u];
                            const int rnew = (tot[rb + u] ^ fQs[(size_t)y * P + u]) ? -mag : mag;
                            const int d = rnew - fRold[(size_t)y * P + u];
                            int8_t& l = L[(size_t)e.word * P + (u + e.shift) % P];
                            int nv = l + d;
                            nv = nv > kLMax ? kLMax : (nv < -kLMax ? -kLMax : nv);
                            if ((nv < 0) != (l < 0)) flip = true;
                            l = (int8_t)nv;
                        }
                    }
                }
                if (x < ne) {                                    // stream A
                    const Entry& e = k.rom[(size_t)x];
                    const int sub = x / lc, pos = x % lc;
                    const size_t rb = (size_t)sub * P;
                    if (pos == 0) for (int u = 0; u < P; u++) {
                        om1[u] = it ? m1[rb + u] : 0; om2[u] = it ? m2[rb + u] : 0; oidx[u] = it ? idx[rb + u] : 0; otot[u] = it ? tot[rb + u] : 0;
                        am1[u] = am2[u] = kMagMax; aidx[u] = 0; atot[u] = 0; par[u] = 0;
                    }
                    for (int u = 0; u < P; u++) {
                        const bool kill = e.nop || (e.mask && u == 0);
                        const int l = L[(size_t)e.word * P + (u + e.shift) % P];
                        const int mag = pos == oidx[u] ? om2[u] : om1[u];
                        const int os = it ? sgn[(size_t)x * P + u] : 0;
                        const int rold = (otot[u] ^ os) ? -mag : mag;
                        const int t = l - rold;
                        const int qs = kill ? 0 : (t < 0);
                        int a = t < 0 ? -t : t;
                        a = kill ? kMagMax : (a > kMagMax ? kMagMax : a);
                        if (!kill) par[u] ^= (uint8_t)(l < 0);
                        if (a < am1[u]) { am2[u] = am1[u]; am1[u] = (uint8_t)a; aidx[u] = (uint8_t)pos; }
                        else if (a < am2[u]) am2[u] = (uint8_t)a;
                        atot[u] ^= (uint8_t)qs;
                        sgn[(size_t)x * P + u] = (uint8_t)qs;
                        fQs[(size_t)x * P + u] = (uint8_t)qs;
                        fRold[(size_t)x * P + u] = (int8_t)rold;
                    }
                    if (pos == lc - 1) for (int u = 0; u < P; u++) {
                        if (par[u]) synFail = true;
                        m1[rb + u] = (uint8_t)scale(am1[u]); m2[rb + u] = (uint8_t)scale(am2[u]); idx[rb + u] = aidx[u]; tot[rb + u] = atot[u];
                    }
                }
            }
            if (!synFail && !flip) { ok = true; it++; break; }
        }
        hard.assign(kN, 0);
        for (int i = 0; i < kN; i++) { int w, l; wordLane(i, w, l); hard[(size_t)i] = L[(size_t)w * P + l] < 0; }
        if (iters) *iters = it > maxIter ? maxIter : it;
        return ok;
    }
};

} // namespace t2ldpc
