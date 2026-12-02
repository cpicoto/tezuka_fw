// ============================================================================
// DVB-T PS-Side FEC Decoder (K=7 Rate-1/2 Viterbi + Forney + RS(204,188) + PRBS)
// ============================================================================
// Accepts signed int8 soft bits (positive = bit 0, negative = bit 1) in
// interleaved (X_k, Y_k) pairs from the FPGA PL pipeline (or golden Python ref),
// performs:
//   1. K=7 rate-1/2 soft-decision Viterbi (G1=171_oct, G2=133_oct), with
//      automatic 90-degree phase / X-Y swap ambiguity resolution if needed.
//   2. MPEG-TS sync byte detection (0x47 / inverted 0xB8 every 8 packets = 1632 B)
//   3. Forney convolutional byte de-interleaver (I=12, M=17)
//   4. Shortened Reed-Solomon RS(204,188) error correction (t=8 bytes/packet)
//   5. DVB-T energy dispersal PRBS descrambler (1 + X^14 + X^15, init 0x00A9)
// Outputs clean 188-byte MPEG-TS packets and prints detailed decode telemetry.
// ============================================================================

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ----------------------------------------------------------------------------
// K=7 Rate-1/2 Viterbi Decoder (ETSI EN 300 744: G1=171_oct=0x79, G2=133_oct=0x5B)
// ----------------------------------------------------------------------------
// Shift register state s in [0..63]: bit 5 is oldest (x_{n-6}), bit 0 is x_{n-1}.
// When new input bit u in {0,1} enters at MSB (or LSB):
// Standard convention: reg = (u << 6) | state  (bit 6 = current u, bit 0 = x_{n-6})
//   G1 = 171_oct = 0b1111001 = 0x79 -> taps u, x_{n-1}, x_{n-2}, x_{n-3}, x_{n-6}
//   G2 = 133_oct = 0b1011011 = 0x5B -> taps u, x_{n-2}, x_{n-3}, x_{n-5}, x_{n-6}
// Next state = (u << 5) | (state >> 1).
// Let's verify: input bit u shifts in at MSB of 6-bit state, oldest bit shifts out LSB.

static uint8_t viterbi_out_x[64][2];
static uint8_t viterbi_out_y[64][2];

static inline uint8_t parity7(uint8_t v) {
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return v & 1;
}

static void viterbi_init_tables(void) {
    for (int s = 0; s < 64; ++s) {
        for (int u = 0; u < 2; ++u) {
            uint8_t reg = (uint8_t)((u << 6) | s);
            viterbi_out_x[s][u] = parity7(reg & 0x79); // 171 oct
            viterbi_out_y[s][u] = parity7(reg & 0x5B); // 133 oct
        }
    }
}

#define TB_LEN 64  // Traceback depth (> 5*K = 35; 64 gives optimal BER)

typedef struct {
    int32_t pm[64];
    uint64_t surv[TB_LEN]; // 1 bit per state (which predecessor LSB bit won)
    int tb_pos;
    int started;
} ViterbiDec;

static void viterbi_reset(ViterbiDec* v) {
    for (int s = 0; s < 64; ++s) v->pm[s] = 0;
    memset(v->surv, 0, sizeof(v->surv));
    v->tb_pos = 0;
    v->started = 0;
}

// Feed one (sx, sy) soft pair (positive = likely 0, negative = likely 1).
// Returns decoded bit (0 or 1) once traceback buffer is full, else -1.
static inline int viterbi_step(ViterbiDec* v, int8_t sx, int8_t sy) {
    int32_t next_pm[64];
    uint64_t decisions = 0;

    // Maximize correlation metric: +s if expected bit == 0, -s if expected bit == 1
    // Predecessor of state ns = (u << 5) | (s >> 1) has:
    //   u = ns >> 5 (MSB of ns)
    //   s0 = ((ns & 0x1F) << 1) | 0
    //   s1 = ((ns & 0x1F) << 1) | 1
    int32_t max_m = -0x3FFFFFFF;
    for (int ns = 0; ns < 64; ++ns) {
        int u  = ns >> 5;
        int s0 = (ns & 0x1F) << 1;
        int s1 = s0 | 1;

        int32_t bm0 = (viterbi_out_x[s0][u] ? -sx : sx) + (viterbi_out_y[s0][u] ? -sy : sy);
        int32_t bm1 = (viterbi_out_x[s1][u] ? -sx : sx) + (viterbi_out_y[s1][u] ? -sy : sy);

        int32_t m0 = v->pm[s0] + bm0;
        int32_t m1 = v->pm[s1] + bm1;

        if (m1 > m0) {
            next_pm[ns] = m1;
            decisions |= (1ULL << ns);
            if (m1 > max_m) max_m = m1;
        } else {
            next_pm[ns] = m0;
            if (m0 > max_m) max_m = m0;
        }
    }

    // Renormalize to keep metrics bounded
    for (int s = 0; s < 64; ++s) {
        v->pm[s] = next_pm[s] - max_m;
    }

    v->surv[v->tb_pos] = decisions;
    int cur_pos = v->tb_pos;
    v->tb_pos = (v->tb_pos + 1) & (TB_LEN - 1);

    if (v->started < TB_LEN) {
        v->started++;
        return -1;
    }

    // Find best ending state
    int best_s = 0;
    int32_t best_m = v->pm[0];
    for (int s = 1; s < 64; ++s) {
        if (v->pm[s] > best_m) {
            best_m = v->pm[s];
            best_s = s;
        }
    }

    // Traceback TB_LEN-1 steps
    int s = best_s;
    int p = cur_pos;
    for (int k = 0; k < TB_LEN - 1; ++k) {
        int prev_lsb = (int)((v->surv[p] >> s) & 1ULL);
        s = ((s & 0x1F) << 1) | prev_lsb;
        p = (p - 1) & (TB_LEN - 1);
    }
    return (s >> 5) & 1;
}

// ----------------------------------------------------------------------------
// Reed-Solomon RS(204, 188) over GF(2^8), poly 0x11D, fcr=0, prim=1, nroots=16
// ----------------------------------------------------------------------------
static uint8_t gf_exp[512];
static uint8_t gf_log[256];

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
}

static inline uint8_t gf_mul(uint8_t a, uint8_t b) {
    if (a == 0 || b == 0) return 0;
    return gf_exp[gf_log[a] + gf_log[b]];
}

static inline uint8_t gf_inv(uint8_t a) {
    return gf_exp[255 - gf_log[a]];
}

// Decode a 204-byte shortened RS(204,188) codeword in-place.
// Returns number of corrected bytes (0..8), or -1 if uncorrectable.
static int rs204_decode(uint8_t cw[204]) {
    uint8_t S[16];
    int syn_nz = 0;
    // Evaluate codeword polynomial c(x) = sum_{i=0}^{203} cw[i] * x^{203-i} at alpha^j (j=0..15)
    for (int j = 0; j < 16; ++j) {
        uint8_t val = 0;
        uint8_t root = gf_exp[j];
        for (int i = 0; i < 204; ++i) {
            val = gf_mul(val, root) ^ cw[i];
        }
        S[j] = val;
        if (val) syn_nz = 1;
    }
    if (!syn_nz) return 0;

    // Berlekamp-Massey
    uint8_t C[17] = {1};
    uint8_t B[17] = {1};
    int L = 0, m = 1;
    uint8_t b = 1;

    for (int n = 0; n < 16; ++n) {
        uint8_t d = S[n];
        for (int i = 1; i <= L; ++i) {
            d ^= gf_mul(C[i], S[n - i]);
        }
        if (d == 0) {
            m++;
        } else {
            uint8_t T[17];
            memcpy(T, C, sizeof(T));
            uint8_t coef = gf_mul(d, gf_inv(b));
            for (int i = m; i <= 16; ++i) {
                C[i] ^= gf_mul(coef, B[i - m]);
            }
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

    // Chien search over the 204 valid codeword positions (x^{203-pos} => X = alpha^{203-pos}, X^-1 = alpha^{255-(203-pos)})
    int err_pos[8];
    uint8_t err_xinv[8];
    int n_err = 0;
    for (int pos = 0; pos < 204; ++pos) {
        int deg = 203 - pos;
        uint8_t xinv = gf_exp[(255 - deg) % 255];
        uint8_t sum = C[0];
        uint8_t xp = xinv;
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

    // Error evaluator polynomial Omega(x) = (S(x) * C(x)) mod x^16
    uint8_t Omega[16] = {0};
    for (int i = 0; i < 16; ++i) {
        uint8_t acc = 0;
        for (int j = 0; j <= i && j <= L; ++j) {
            acc ^= gf_mul(C[j], S[i - j]);
        }
        Omega[i] = acc;
    }

    // Forney algorithm (fcr = 0 => e_k = X_k * Omega(X_k^-1) / C'(X_k^-1))
    for (int k = 0; k < n_err; ++k) {
        uint8_t xinv = err_xinv[k];
        uint8_t num = 0;
        uint8_t xp = 1;
        for (int i = 0; i < 16; ++i) {
            num ^= gf_mul(Omega[i], xp);
            xp = gf_mul(xp, xinv);
        }
        // Formal derivative C'(x) in GF(2^m): odd terms only, C_odd(x) = sum_{odd i} C[i] x^{i-1}
        uint8_t den = 0;
        uint8_t xinv2 = gf_mul(xinv, xinv);
        xp = 1;
        for (int i = 1; i <= L; i += 2) {
            den ^= gf_mul(C[i], xp);
            xp = gf_mul(xp, xinv2);
        }
        if (den == 0) return -1;
        uint8_t x_val = gf_inv(xinv);
        uint8_t err_mag = gf_mul(x_val, gf_mul(num, gf_inv(den)));
        cw[err_pos[k]] ^= err_mag;
    }

    // Verify all syndromes are now zero
    for (int j = 0; j < 16; ++j) {
        uint8_t val = 0;
        uint8_t root = gf_exp[j];
        for (int i = 0; i < 204; ++i) val = gf_mul(val, root) ^ cw[i];
        if (val != 0) return -1;
    }
    return n_err;
}

// ----------------------------------------------------------------------------
// Forney Convolutional De-interleaver (I = 12, M = 17)
// ----------------------------------------------------------------------------
// Branch j (0..11) has FIFO delay of (11 - j) * 17 bytes.
// Branch 0 is aligned to sync byte (0x47 / 0xB8), delay = 11*17 = 187 bytes.
typedef struct {
    uint8_t buf[12][12 * 17];
    int ptr[12];
    int branch;
} ForneyDeint;

static void forney_reset(ForneyDeint* f) {
    memset(f, 0, sizeof(*f));
}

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
        p++;
        if (p >= len) p = 0;
        f->ptr[j] = p;
    }
    f->branch++;
    if (f->branch >= 12) f->branch = 0;
    return out_byte;
}

// ----------------------------------------------------------------------------
// DVB-T Energy Dispersal PRBS (ETSI EN 300 744 Section 4.3.1)
// 1 + X^14 + X^15, initialized to 100101010000000 (0x00A9 reversed / bit-order)
// Let's use explicit 15-bit array matching ETSI Figure 4:
//   reg[0..14] initialized to [1,0,0,1,0,1,0,1,0,0,0,0,0,0,0]
//   clocked 8 times per byte (MSB first): out_bit = reg[13] ^ reg[14], shift right, reg[0]=out_bit.
//   Sync byte (byte 0 of each 188-byte packet) is NOT XORed with PRBS;
//   for packets 1..7, PRBS IS clocked 8 times during the sync byte without XORing!
//   On packet 0 (0xB8), PRBS is reset to init and NOT clocked during the 0xB8 byte.
// ----------------------------------------------------------------------------
static uint8_t prbs_seq[8 * 188];

static void prbs_init(void) {
    uint8_t reg[15] = {1,0,0,1,0,1,0,1,0,0,0,0,0,0,0};
    for (int pkt = 0; pkt < 8; ++pkt) {
        for (int b = 0; b < 188; ++b) {
            uint8_t byte_mask = 0;
            if (pkt == 0 && b == 0) {
                // Initialized on 0xB8, not clocked during 0xB8
                byte_mask = 0;
            } else {
                for (int bit = 0; bit < 8; ++bit) {
                    uint8_t fb = reg[13] ^ reg[14];
                    for (int k = 14; k > 0; --k) reg[k] = reg[k - 1];
                    reg[0] = fb;
                    byte_mask = (uint8_t)((byte_mask << 1) | fb);
                }
                if (b == 0) byte_mask = 0; // Do not XOR 0x47 sync byte
            }
            prbs_seq[pkt * 188 + b] = byte_mask;
        }
    }
}

// Try decoding soft bits under a given (rot_mode: 0..3 for 90-deg QPSK phase/sign,
// bit_swap: 0..1 for X/Y swap). Returns count of locked 0x47/0xB8 sync hits.
static void transform_pair(int8_t in_x, int8_t in_y, int mode, int8_t* ox, int8_t* oy) {
    // 8 possible sign/swap ambiguities: bit0=invert X, bit1=invert Y, bit2=swap X/Y
    int8_t x = (mode & 4) ? in_y : in_x;
    int8_t y = (mode & 4) ? in_x : in_y;
    if (mode & 1) x = (int8_t)(-x);
    if (mode & 2) y = (int8_t)(-y);
    *ox = x;
    *oy = y;
}

static int run_viterbi_stream(const int8_t* soft, size_t n_pairs, int mode, uint8_t* bits_out) {
    ViterbiDec v;
    viterbi_reset(&v);
    size_t out_n = 0;
    for (size_t i = 0; i < n_pairs; ++i) {
        int8_t sx, sy;
        transform_pair(soft[2 * i], soft[2 * i + 1], mode, &sx, &sy);
        int bit = viterbi_step(&v, sx, sy);
        if (bit >= 0) bits_out[out_n++] = (uint8_t)bit;
    }
    return (int)out_n;
}

// Search bit stream for 204-byte periodic (7x 0x47 + 1x 0xB8) superframe sync
static int find_ts_sync(const uint8_t* bits, int n_bits, int* best_bit_off) {
    int best_score = 0;
    *best_bit_off = 0;

    int n_bytes_total = (n_bits - 8) / 8;
    if (n_bytes_total < 204 * 12) return 0;

    for (int boff = 0; boff < 8; ++boff) {
        int n_bytes = (n_bits - boff) / 8;
        for (int off = 0; off < 204; ++off) {
            int n_pkts = (n_bytes - off) / 204;
            if (n_pkts > 64) n_pkts = 64;
            int hits_47 = 0;
            int hits_b8 = 0;
            for (int p = 0; p < n_pkts; ++p) {
                int bit_i = boff + (off + p * 204) * 8;
                uint8_t b = 0;
                for (int k = 0; k < 8; ++k) b = (uint8_t)((b << 1) | bits[bit_i + k]);
                if (b == 0x47) hits_47++;
                else if (b == 0xB8) hits_b8++;
            }
            // True polarity has ~7x more 0x47 than 0xB8 (inverted stream has ~7x more 0xB8)
            if (hits_47 > hits_b8 * 2 && (hits_47 + hits_b8) > best_score) {
                best_score = hits_47 + hits_b8;
                *best_bit_off = boff + off * 8;
            }
        }
    }
    return best_score;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <softbits.s8> [out.ts]\n", argv[0]);
        return 1;
    }
    const char* in_path = argv[1];
    const char* out_ts  = (argc > 2) ? argv[2] : "sim/decoded.ts";

    viterbi_init_tables();
    gf_init();
    prbs_init();

    FILE* fin = fopen(in_path, "rb");
    if (!fin) { perror("fopen input"); return 1; }
    fseek(fin, 0, SEEK_END);
    long fsz = ftell(fin);
    fseek(fin, 0, SEEK_SET);
    int8_t* soft = (int8_t*)malloc((size_t)fsz);
    if (!soft) { fprintf(stderr, "OOM\n"); fclose(fin); return 1; }
    if (fread(soft, 1, (size_t)fsz, fin) != (size_t)fsz) { perror("fread"); return 1; }
    fclose(fin);

    size_t n_pairs = (size_t)fsz / 2;
    printf("[fec] Loaded %zu soft-bit pairs (%.1f KB)\n", n_pairs, fsz / 1024.0);

    // Search ambiguity modes on first 80,000 pairs (~49 packets) for instant lock
    size_t probe_pairs = (n_pairs < 80000) ? n_pairs : 80000;
    uint8_t* probe_bits = (uint8_t*)malloc(probe_pairs);
    int best_mode = -1, best_score = 0, best_bit_off = 0;

    for (int mode = 0; mode < 8; ++mode) {
        int nb = run_viterbi_stream(soft, probe_pairs, mode, probe_bits);
        int boff = 0;
        int sc = find_ts_sync(probe_bits, nb, &boff);
        if (sc > best_score) {
            best_score = sc;
            best_mode = mode;
            best_bit_off = boff;
        }
    }
    free(probe_bits);

    printf("[fec] Best Viterbi ambiguity mode=%d (invX=%d, invY=%d, swapXY=%d), sync_score=%d, bit_off=%d\n",
           best_mode, best_mode & 1, (best_mode >> 1) & 1, (best_mode >> 2) & 1, best_score, best_bit_off);

    if (best_score < 20) {
        printf("[fec] FAILED to find 0x47/0xB8 MPEG-TS sync!\n");
        free(soft);
        return 1;
    }

    // Run full Viterbi decode with best_mode
    uint8_t* bits = (uint8_t*)malloc(n_pairs);
    int n_bits = run_viterbi_stream(soft, n_pairs, best_mode, bits);
    free(soft);

    // Pack aligned bytes starting at best_bit_off
    int n_bytes = (n_bits - best_bit_off) / 8;
    uint8_t* vbytes = (uint8_t*)malloc((size_t)n_bytes);
    for (int i = 0; i < n_bytes; ++i) {
        uint8_t b = 0;
        int bi = best_bit_off + i * 8;
        for (int k = 0; k < 8; ++k) b = (uint8_t)((b << 1) | bits[bi + k]);
        vbytes[i] = b;
    }
    free(bits);

    // Forney de-interleave (aligned so byte 0 = branch 0 = sync byte!)
    ForneyDeint forney;
    forney_reset(&forney);
    uint8_t* dbytes = (uint8_t*)malloc((size_t)n_bytes);
    for (int i = 0; i < n_bytes; ++i) {
        dbytes[i] = forney_step(&forney, vbytes[i]);
    }
    free(vbytes);

    // After Forney de-interleaver, the first 11 packets are pipeline flush (delay = 11*17*12 = 11*204 bytes!).
    // Find the first 0xB8 sync byte on a 204-byte boundary after packet 11!
    int total_pkts = n_bytes / 204;
    int first_b8_pkt = -1;
    for (int p = 11; p < total_pkts; ++p) {
        if (dbytes[p * 204] == 0xB8) {
            first_b8_pkt = p;
            break;
        }
    }
    printf("[fec] Total 204B packets after Viterbi+Forney: %d, first 0xB8 superframe start at pkt %d\n",
           total_pkts, first_b8_pkt);

    if (first_b8_pkt < 0) {
        printf("[fec] Could not locate 0xB8 superframe sync after Forney!\n");
        free(dbytes);
        return 1;
    }

    FILE* fout = fopen(out_ts, "wb");
    if (!fout) { perror("fopen out_ts"); free(dbytes); return 1; }

    int ok_pkts = 0, bad_pkts = 0, total_rs_errs = 0;
    int pid_counts[8192] = {0};

    for (int p = first_b8_pkt; p < total_pkts; ++p) {
        int sf_idx = (p - first_b8_pkt) & 7;
        uint8_t cw[204];
        memcpy(cw, &dbytes[p * 204], 204);

        int n_corr = rs204_decode(cw);
        if (n_corr < 0) {
            bad_pkts++;
            continue;
        }
        total_rs_errs += n_corr;
        ok_pkts++;

        // Restore 0xB8 -> 0x47 and XOR with DVB-T PRBS descrambler
        if (sf_idx == 0) cw[0] = 0x47;
        for (int b = 0; b < 188; ++b) {
            cw[b] ^= prbs_seq[sf_idx * 188 + b];
        }

        if (cw[0] == 0x47) {
            int pid = ((cw[1] & 0x1F) << 8) | cw[2];
            pid_counts[pid]++;
        }
        fwrite(cw, 1, 188, fout);
    }

    fclose(fout);
    free(dbytes);

    printf("\n=== DVB-T End-to-End FEC Decode Results ===\n");
    printf("RS(204,188) OK packets : %d\n", ok_pkts);
    printf("RS(204,188) UNCORR     : %d\n", bad_pkts);
    printf("Total RS byte fixes    : %d (avg %.3f bytes/pkt)\n",
           total_rs_errs, ok_pkts ? (double)total_rs_errs / ok_pkts : 0.0);
    printf("Decoded MPEG-TS file   : %s (%d bytes)\n", out_ts, ok_pkts * 188);
    printf("Active MPEG-TS PIDs    :\n");
    for (int pid = 0; pid < 8192; ++pid) {
        if (pid_counts[pid] > 0) {
            const char* tag = "";
            if (pid == 0x0000) tag = " (PAT)";
            else if (pid == 0x0011) tag = " (SDT/BAT)";
            else if (pid == 0x0010) tag = " (NIT)";
            else if (pid == 0x1FFF) tag = " (NULL stuffing)";
            printf("  PID 0x%04X (%4d): %5d pkts%s\n", pid, pid, pid_counts[pid], tag);
        }
    }

    return (ok_pkts >= 50 && bad_pkts == 0) ? 0 : 1;
}
