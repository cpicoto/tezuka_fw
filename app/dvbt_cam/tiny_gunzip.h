#pragma once
// Tiny self-contained RFC-1951/1952 gunzip fallback for non-gzip HTTP clients (zero external libs).

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace tinygz {

struct BitReader {
    const uint8_t* p;
    size_t len;
    size_t pos = 0;
    uint32_t bitbuf = 0;
    int bitcnt = 0;

    bool ensure(int n) {
        while (bitcnt < n) {
            if (pos >= len) return false;
            bitbuf |= static_cast<uint32_t>(p[pos++]) << bitcnt;
            bitcnt += 8;
        }
        return true;
    }
    int bits(int n) {
        if (!ensure(n)) return -1;
        int v = static_cast<int>(bitbuf & ((1u << n) - 1u));
        bitbuf >>= n;
        bitcnt -= n;
        return v;
    }
    void align_byte() {
        bitbuf >>= (bitcnt & 7);
        bitcnt &= ~7;
    }
};

struct Huff {
    uint16_t count[16]{};
    uint16_t sym[288]{};
    bool build(const uint8_t* lens, int n) {
        std::memset(count, 0, sizeof(count));
        for (int i = 0; i < n; ++i) if (lens[i] < 16) count[lens[i]]++;
        count[0] = 0;
        uint16_t offs[16]{};
        for (int b = 1; b < 15; ++b) offs[b + 1] = static_cast<uint16_t>(offs[b] + count[b]);
        for (int i = 0; i < n; ++i) if (lens[i]) sym[offs[lens[i]]++] = static_cast<uint16_t>(i);
        return true;
    }
    int decode(BitReader& br) const {
        int code = 0, first = 0, idx = 0;
        for (int len = 1; len <= 15; ++len) {
            int bit = br.bits(1);
            if (bit < 0) return -1;
            code |= bit;
            int cnt = count[len];
            if (code - cnt < first) return sym[idx + (code - first)];
            idx += cnt;
            first = (first + cnt) << 1;
            code <<= 1;
        }
        return -1;
    }
};

inline bool gunzip(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    out.clear();
    if (len < 18 || src[0] != 0x1F || src[1] != 0x8B || src[2] != 8) return false;
    uint8_t flg = src[3];
    size_t pos = 10;
    if (flg & 4) {
        if (pos + 2 > len) return false;
        pos += 2 + (src[pos] | (src[pos + 1] << 8));
    }
    if (flg & 8)  { while (pos < len && src[pos]) ++pos; ++pos; }
    if (flg & 16) { while (pos < len && src[pos]) ++pos; ++pos; }
    if (flg & 2)  pos += 2;
    if (pos + 8 > len) return false;

    uint32_t isize = src[len - 4] | (src[len - 3] << 8) | (src[len - 2] << 16) | (src[len - 1] << 24);
    if (isize > 0 && isize <= 16u * 1024u * 1024u) out.reserve(isize);

    BitReader br{ src + pos, len - pos - 8 };
    static const uint16_t lbase[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const uint8_t  lext[29]  = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const uint16_t dbase[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static const uint8_t  dext[30]  = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    static const uint8_t  clord[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};

    int bfinal = 0;
    while (!bfinal) {
        bfinal = br.bits(1);
        int btype = br.bits(2);
        if (bfinal < 0 || btype < 0 || btype == 3) return false;
        if (btype == 0) {
            br.align_byte();
            int lo = br.bits(16), nlo = br.bits(16);
            if (lo < 0 || nlo < 0 || ((lo ^ 0xFFFF) != nlo) || br.pos + static_cast<size_t>(lo) > br.len) return false;
            out.insert(out.end(), br.p + br.pos, br.p + br.pos + lo);
            br.pos += static_cast<size_t>(lo);
        } else {
            Huff lit, dist;
            if (btype == 1) {
                uint8_t ll[288], dl[32];
                for (int i = 0; i <= 143; ++i) ll[i] = 8;
                for (int i = 144; i <= 255; ++i) ll[i] = 9;
                for (int i = 256; i <= 279; ++i) ll[i] = 7;
                for (int i = 280; i <= 287; ++i) ll[i] = 8;
                std::memset(dl, 5, sizeof(dl));
                lit.build(ll, 288);
                dist.build(dl, 32);
            } else {
                int hlit = br.bits(5) + 257;
                int hdist = br.bits(5) + 1;
                int hclen = br.bits(4) + 4;
                if (hlit > 286 || hdist > 30) return false;
                uint8_t cl[19]{};
                for (int i = 0; i < hclen; ++i) { int v = br.bits(3); if (v < 0) return false; cl[clord[i]] = static_cast<uint8_t>(v); }
                Huff ch;
                ch.build(cl, 19);
                uint8_t lens[320]{};
                int idx = 0, total = hlit + hdist;
                while (idx < total) {
                    int s = ch.decode(br);
                    if (s < 0) return false;
                    if (s < 16) { lens[idx++] = static_cast<uint8_t>(s); }
                    else if (s == 16) {
                        if (idx == 0) return false;
                        int rep = br.bits(2) + 3; uint8_t prev = lens[idx - 1];
                        while (rep-- > 0 && idx < total) lens[idx++] = prev;
                    } else {
                        int rep = (s == 17) ? (br.bits(3) + 3) : (br.bits(7) + 11);
                        while (rep-- > 0 && idx < total) lens[idx++] = 0;
                    }
                }
                lit.build(lens, hlit);
                dist.build(lens + hlit, hdist);
            }
            for (;;) {
                int s = lit.decode(br);
                if (s < 0) return false;
                if (s < 256) { out.push_back(static_cast<uint8_t>(s)); }
                else if (s == 256) { break; }
                else {
                    int li = s - 257;
                    if (li >= 29) return false;
                    int ex = lext[li] ? br.bits(lext[li]) : 0;
                    if (ex < 0) return false;
                    size_t mlen = static_cast<size_t>(lbase[li] + ex);
                    int di = dist.decode(br);
                    if (di < 0 || di >= 30) return false;
                    int dex = dext[di] ? br.bits(dext[di]) : 0;
                    if (dex < 0) return false;
                    size_t d = static_cast<size_t>(dbase[di] + dex);
                    if (d == 0 || d > out.size()) return false;
                    size_t start = out.size() - d;
                    for (size_t i = 0; i < mlen; ++i) out.push_back(out[start + i]);
                }
            }
        }
    }
    return true;
}

} // namespace tinygz
