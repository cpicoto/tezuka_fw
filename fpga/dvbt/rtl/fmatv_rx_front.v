`timescale 1ns / 1ps
// ============================================================================
// FM ATV receive front end (iq_clk domain). Bit-exact with app/fmatv/fmfront.h.
// ============================================================================
// In : raw AD936x IQ (12-bit values in 16-bit words), one sample per in_valid.
// Out: enable = 0 -> the input, untouched and combinational (stock iio_readdev).
//      enable = 1 -> one packed word per two input samples (fmfront.h):
//        out_i  video: CORDIC FM discriminator, 47-tap low-pass, decimated by 2,
//               1 LSB = 2^-17 turn per input sample, saturated to 16 bits.
//        out_q  [15] 0, [14] audio valid, [13:0] audio (6.5 MHz NTSC sound at
//               30.72 MS/s, 48 kHz): NCO mix, CIC 3/80, CORDIC, 8-sum + pair.
//
// Every register moves on in_valid (the clock enable), so all latencies are a
// fixed number of input samples whatever the strobe pattern is. Registers that
// carry state (phase, history, NCO, integrators, counters) also wait for the
// valid bit of their stage, so the zeros that fill the pipeline after reset
// never reach them: the first real sample sees the same state as the C model
// after fmfront_init(). The audio sample computed for input n is attached to
// the output word of the same input (as in the model) by delaying the video
// words VDELAY samples, which is longer than the audio path.
//
// Resources (xc7z010): 12 DSP48 (FIR, pre-adder, time-shared over the 2:1
// decimation) + 2 DSP48 (NCO mix), 1 BRAM18 (sine, two ports), the rest LUT.
// ============================================================================

module fmatv_rx_front #(
    parameter SINE_MEM = "rtl/fmatv_front_sine.mem",
    parameter integer VDELAY = 24
) (
    input  wire               clk,
    input  wire               rst_n,
    input  wire               enable,        // 0 = raw IQ bypass, 1 = FM front end
    input  wire               polarity_neg,  // 1 = invert the discriminator (polarity -1)
    input  wire               am,            // AM ATV at 15.36 MS/s, one word per sample (fmfront.h)
    input  wire               am_pal,        // ... with the video filter for the 5.5 MHz sound
    input  wire [31:0]        nco_inc,       // sound subcarrier / rate x 2^32
    input  wire               in_valid,
    input  wire signed [15:0] in_i,
    input  wire signed [15:0] in_q,
    // raw RX1 for the bypass (the front end may be fed from RX2)
    input  wire signed [15:0] raw_i,
    input  wire signed [15:0] raw_q,
    output wire               out_valid,
    output wire [15:0]        out_i,
    output wire [15:0]        out_q,
    output reg  [31:0]        word_count,    // packed words emitted
    output reg  [31:0]        audio_count    // audio samples emitted
);

/* verilator lint_off UNUSEDPARAM */
`include "fmatv_front_coef.vh"
`include "fmatv_am_coef.vh"
/* verilator lint_on UNUSEDPARAM */

    localparam integer W  = 21;   // CORDIC x / y
    localparam integer PB = 20;   // phase bits (= PHASE_BITS)
    localparam integer NS = 16;   // CORDIC stages (= CORDIC_STAGES)
    localparam integer CW = 40;   // CIC register width (wraps; |result| < 2^36)

    wire ce  = in_valid;
    wire rst = !rst_n || !enable;

    // ------------------------------------------------------------------------
    // 1. input: clamp to 12 bits, x16
    // ------------------------------------------------------------------------
    function automatic signed [W-1:0] sat12x16(input signed [15:0] v);
        reg signed [11:0] s;
        begin
            s = (v > 16'sd2047) ? 12'sd2047 : (v < -16'sd2048) ? -12'sd2048 : v[11:0];
            sat12x16 = {{(W-16){s[11]}}, s, 4'b0000};
        end
    endfunction

    reg signed [W-1:0] cx [0:NS+1];
    reg signed [W-1:0] cy [0:NS+1];
    reg        [PB-1:0] cp [0:NS+1];
    reg        [NS+1:0] cv;          // stage valid

    integer s;
    always @(posedge clk) begin
        if (rst) begin
            cv <= {(NS+2){1'b0}};
            for (s = 0; s <= NS+1; s = s + 1) begin
                cx[s] <= {W{1'b0}}; cy[s] <= {W{1'b0}}; cp[s] <= {PB{1'b0}};
            end
        end else if (ce) begin
            // stage 0: clamp + scale
            cx[0] <= sat12x16(in_i);
            cy[0] <= sat12x16(in_q);
            cp[0] <= {PB{1'b0}};
            cv[0] <= 1'b1;
            // stage 1: fold the left half plane
            if (cx[0][W-1]) begin
                cx[1] <= -cx[0]; cy[1] <= -cy[0]; cp[1] <= {1'b1, {(PB-1){1'b0}}};
            end else begin
                cx[1] <= cx[0];  cy[1] <= cy[0];  cp[1] <= {PB{1'b0}};
            end
            cv[1] <= cv[0];
            // stages 2..NS+1: micro-rotations i = 0..NS-1
            for (s = 0; s < NS; s = s + 1) begin
                if (!cy[s+1][W-1]) begin
                    cx[s+2] <= cx[s+1] + (cy[s+1] >>> s);
                    cy[s+2] <= cy[s+1] - (cx[s+1] >>> s);
                    cp[s+2] <= cp[s+1] + cordic_atan(s);
                end else begin
                    cx[s+2] <= cx[s+1] - (cy[s+1] >>> s);
                    cy[s+2] <= cy[s+1] + (cx[s+1] >>> s);
                    cp[s+2] <= cp[s+1] - cordic_atan(s);
                end
                cv[s+2] <= cv[s+1];
            end
        end
    end

    wire [PB-1:0] ph   = cp[NS+1];
    wire          ph_v = cv[NS+1];

    // ------------------------------------------------------------------------
    // 2. discriminator: phase difference >> 2, polarity, 18 bits
    // ------------------------------------------------------------------------
    // AM: a PLL on the carrier; the part in phase with it, instead of the phase difference
    localparam [31:0]         AM_CARRIER = -32'd768955733;           // -2.75 / 15.36 turn
    localparam signed [31:0]  AM_PFI     = 32'sh3FFF_FFFF;
    (* ram_style = "block" *) reg signed [15:0] sine2 [0:(1<<SINE_BITS)-1];
    initial $readmemh(SINE_MEM, sine2);
    reg  [31:0]        pth, pinc;
    reg  signed [31:0] pfi;
    /* verilator lint_off UNUSEDSIGNAL */
    wire [PB-1:0]      ediff = ph - pth[31:12];
    reg  signed [33:0] ppc, pps;
    /* verilator lint_on UNUSEDSIGNAL */
    reg  [9:0]         e1;
    reg  signed [17:0] mag1, mag2;
    reg  signed [15:0] ec, es;
    reg  signed [18:0] pq;
    reg  [2:0]         pv;
    wire signed [31:0] pfi_n = pfi + {{11{pq[18]}}, pq, 2'b00};
    wire signed [17:0] am_d  = ppc[32:15];
    always @(posedge clk) begin
        if (ce) begin                // BRAM read port (no reset)
            ec <= sine2[{e1[9:8] + 2'd1, e1[7:0]}];
            es <= sine2[e1];
        end
    end
    always @(posedge clk) begin
        if (rst || !am) begin
            pth <= 32'd0; pinc <= AM_CARRIER; pfi <= 32'sd0; e1 <= 10'd0; mag1 <= 18'sd0; mag2 <= 18'sd0;
            ppc <= 34'sd0; pps <= 34'sd0; pq <= 19'sd0; pv <= 3'd0;
        end else if (ce) begin
            pv <= {pv[1:0], ph_v};
            e1 <= ediff[19:10];  mag1 <= cx[NS+1][17:0];
            mag2 <= mag1;
            ppc <= mag2 * ec;    pps <= mag2 * es;
            pq <= pps[33:15];
            if (ph_v) begin
                pth  <= pth + pinc;
                pinc <= AM_CARRIER + {{4{pfi[31]}}, pfi[31:4]} + {{5{pq[18]}}, pq, 8'd0};
                pfi  <= (pfi_n > AM_PFI) ? AM_PFI : (pfi_n < -AM_PFI) ? -AM_PFI : pfi_n;
            end
        end
    end

    reg  [PB-1:0]      prev_phase;
    reg  signed [17:0] dreg;
    reg                dv;           // dreg holds a real sample
    /* verilator lint_off UNUSEDSIGNAL */
    wire [PB-1:0]      d20  = ph - prev_phase;     // >> 2: the low bits drop
    /* verilator lint_on UNUSEDSIGNAL */
    wire signed [17:0] d18  = d20[PB-1:2];
    wire signed [17:0] dpol = !polarity_neg ? d18 :
                              (d18 == -18'sd131072) ? 18'sd131071 : -d18;
    always @(posedge clk) begin
        if (rst) begin
            prev_phase <= {PB{1'b0}};
            dreg <= 18'sd0;
            dv <= 1'b0;
        end else if (ce) begin
            dreg <= !am ? dpol : polarity_neg ? -am_d : am_d;
            dv <= am ? pv[2] : ph_v;
            if (ph_v) prev_phase <= ph;
        end
    end
    wire dstep = ce && dv;           // one discriminator sample enters the d domain

    // ------------------------------------------------------------------------
    // 3. d-domain counters: output phase, CIC dump, audio word tag
    // ------------------------------------------------------------------------
    reg       odd;                   // the next sample is an output (FIR) sample
    reg [6:0] cic_cnt;
    reg [2:0] dump_cnt;              // = the model's a_count, one step ahead
    reg       aud_pend;              // audio produced, not yet given an output word
    reg       h_out;                 // the sample just shifted in makes an output word
    reg       h_tag;                 // ... and that word carries the audio sample
    wire      dump_now = (cic_cnt == (am ? 7'd39 : 7'd79));
    wire      owrd     = odd || am;  // AM: every sample makes a word
    wire      aud_now  = dump_now && (dump_cnt == 3'd7);
    always @(posedge clk) begin
        if (rst) begin
            odd <= 1'b0; cic_cnt <= 7'd0; dump_cnt <= 3'd0; aud_pend <= 1'b0;
            h_out <= 1'b0; h_tag <= 1'b0;
        end else if (ce) begin
            h_out  <= dv && owrd;
            h_tag  <= dv && owrd && (aud_now || aud_pend);
            if (dv) begin
                odd      <= !odd;
                cic_cnt  <= dump_now ? 7'd0 : cic_cnt + 7'd1;
                if (dump_now) dump_cnt <= dump_cnt + 3'd1;
                aud_pend <= (aud_now || aud_pend) && !owrd;
            end
        end
    end

    // ------------------------------------------------------------------------
    // 4. video FIR: 47 taps, symmetric, odd samples only. 12 DSP48 with
    //    pre-adders; phase A (taps 0..11) on the output sample, phase B
    //    (taps 12..23, centre) one sample later from the shifted history.
    //    AM: 23 taps, 12 products, every sample is a phase A.
    // ------------------------------------------------------------------------
    reg signed [17:0] hist [0:VLPF_TAPS-1];
    integer k;
    always @(posedge clk) begin
        if (rst) begin
            for (k = 0; k < VLPF_TAPS; k = k + 1) hist[k] <= 18'sd0;
        end else if (dstep) begin
            hist[0] <= dreg;
            for (k = 1; k < VLPF_TAPS; k = k + 1) hist[k] <= hist[k-1];
        end
    end

    localparam integer NM = 12;
    // flags per stage: pa = phase-A operands, pb = phase-B operands, tg = audio tag
    reg               pa1, pb1, pa2, pb2, pa3, pb3, done4;
    reg               tg1, tg2, tg3, tg4, tg5;
    reg signed [17:0] fa  [0:NM-1];
    reg signed [17:0] fd  [0:NM-1];
    reg signed [17:0] fb  [0:NM-1];
    reg signed [18:0] fad [0:NM-1];
    reg signed [17:0] fb2 [0:NM-1];
    reg signed [36:0] fm  [0:NM-1];
    reg signed [38:0] fp  [0:NM-1];
    integer m;
    always @(posedge clk) begin
        if (rst) begin
            pa1 <= 1'b0; pb1 <= 1'b0; pa2 <= 1'b0; pb2 <= 1'b0; pa3 <= 1'b0; pb3 <= 1'b0; done4 <= 1'b0;
            tg1 <= 1'b0; tg2 <= 1'b0; tg3 <= 1'b0; tg4 <= 1'b0; tg5 <= 1'b0;
            for (m = 0; m < NM; m = m + 1) begin
                fa[m] <= 18'sd0; fd[m] <= 18'sd0; fb[m] <= 18'sd0;
                fad[m] <= 19'sd0; fb2[m] <= 18'sd0; fm[m] <= 37'sd0; fp[m] <= 39'sd0;
            end
        end else if (ce) begin
            // operands. After h_out, hist[0] is the output sample: phase A.
            // One sample later hist has shifted once more: phase B, index + 1.
            for (m = 0; m < NM; m = m + 1) begin
                if (!pa1 || am) begin
                    fa[m] <= hist[m];
                    fd[m] <= !am ? hist[VLPF_TAPS-1-m] : (m == NM-1) ? 18'sd0 : hist[22-m];
                    fb[m] <= !am ? vlpf_coef(m) : am_pal ? am_vlpf_pal(m) : am_vlpf(m);
                end else begin
                    fa[m] <= hist[13+m];
                    fd[m] <= (m == NM-1) ? 18'sd0 : hist[35-m];   // centre tap once
                    fb[m] <= vlpf_coef(12+m);
                end
            end
            pa1 <= h_out;  pb1 <= pa1;  tg1 <= h_tag;
            // pre-add (DSP48 AD register), B pipeline
            for (m = 0; m < NM; m = m + 1) begin
                fad[m] <= fa[m] + fd[m];
                fb2[m] <= fb[m];
            end
            pa2 <= pa1;  pb2 <= pb1;  tg2 <= tg1;
            // multiply (M register)
            for (m = 0; m < NM; m = m + 1) fm[m] <= fad[m] * fb2[m];
            pa3 <= pa2;  pb3 <= pb2;  tg3 <= tg2;
            // accumulate the two phases (P register)
            for (m = 0; m < NM; m = m + 1)
                fp[m] <= pa3 ? {{2{fm[m][36]}}, fm[m]} : fp[m] + {{2{fm[m][36]}}, fm[m]};
            done4 <= am ? pa3 : pb3;  tg4 <= tg3;  tg5 <= tg4;      // tg5 lines up with done4
        end
    end

    // adder tree (12 -> 6 -> 3 -> 2 -> 1, rounding constant folded in), shift 18, saturate
    reg signed [39:0] t1 [0:5];
    reg signed [40:0] t2 [0:2];
    reg signed [41:0] t3a, t3b;
    /* verilator lint_off UNUSEDSIGNAL */
    reg signed [42:0] t4;            // bits 17:0 drop in the shift
    /* verilator lint_on UNUSEDSIGNAL */
    reg        [3:0]  tv;            // tree stage holds a finished output
    reg        [3:0]  ttag;
    reg signed [15:0] vword;
    reg               vword_v, vword_tag;
    wire signed [24:0] rsh = t4[42:18];
    always @(posedge clk) begin
        if (rst) begin
            for (m = 0; m < 6; m = m + 1) t1[m] <= 40'sd0;
            for (m = 0; m < 3; m = m + 1) t2[m] <= 41'sd0;
            t3a <= 42'sd0; t3b <= 42'sd0; t4 <= 43'sd0; tv <= 4'd0; ttag <= 4'd0;
            vword <= 16'sd0; vword_v <= 1'b0; vword_tag <= 1'b0;
        end else if (ce) begin
            for (m = 0; m < 6; m = m + 1) t1[m] <= fp[2*m] + fp[2*m+1];
            for (m = 0; m < 3; m = m + 1) t2[m] <= t1[2*m] + t1[2*m+1];
            t3a <= t2[0] + t2[1];
            t3b <= t2[2] + 41'sd131072;
            t4  <= t3a + t3b;
            tv   <= {tv[2:0], done4};
            ttag <= {ttag[2:0], am ? tg4 : tg5};
            vword     <= (rsh > 25'sd32767) ? 16'sd32767 : (rsh < -25'sd32768) ? -16'sd32768 : rsh[15:0];
            vword_v   <= tv[3];
            vword_tag <= ttag[3];
        end
    end

    // ------------------------------------------------------------------------
    // 5. sound: NCO mix (cos, -sin) >> 15
    // ------------------------------------------------------------------------
    reg signed [15:0] sine_rom [0:(1<<SINE_BITS)-1];
    initial $readmemh(SINE_MEM, sine_rom);

    reg [31:0]          nco;
    reg [SINE_BITS-1:0] addr_c, addr_s;
    reg signed [17:0]   md1, md2;
    reg signed [15:0]   rc, rs;
    reg signed [33:0]   pc, ps;
    reg signed [CW-1:0] mix_c, mix_s;
    reg [3:0]           mv;          // mix pipeline valid
    reg [3:0]           mdump;
    wire [SINE_BITS-1:0] idx = nco[31:32-SINE_BITS];
    always @(posedge clk) begin
        if (ce) begin                // BRAM read port (no reset)
            rc <= sine_rom[addr_c];
            rs <= sine_rom[addr_s];
        end
    end
    wire signed [33:0] pc_sh = pc >>> 15;
    wire signed [33:0] ps_sh = ps >>> 15;
    always @(posedge clk) begin
        if (rst) begin
            nco <= 32'd0; addr_c <= 0; addr_s <= 0;
            md1 <= 18'sd0; md2 <= 18'sd0; pc <= 34'sd0; ps <= 34'sd0;
            mix_c <= {CW{1'b0}}; mix_s <= {CW{1'b0}}; mv <= 4'd0; mdump <= 4'd0;
        end else if (ce) begin
            if (dv) nco <= nco + nco_inc;
            addr_c <= idx + (1 << (SINE_BITS-2));
            addr_s <= idx;
            md1 <= dreg;
            md2 <= md1;
            pc <= md2 * rc;
            ps <= md2 * rs;
            mix_c <= {{(CW-34){pc_sh[33]}}, pc_sh};
            mix_s <= -{{(CW-34){ps_sh[33]}}, ps_sh};
            mv    <= {mv[2:0], dv};
            mdump <= {mdump[2:0], dv && dump_now};
        end
    end

    // ------------------------------------------------------------------------
    // 6. CIC order 3, R = 80: integrators at the input rate (skewed one
    //    sample per stage), combs in the audio sequencer below
    // ------------------------------------------------------------------------
    reg signed [CW-1:0] i0c, i0s, i1c, i1s, i2c, i2s;
    reg [1:0] iv;
    reg [2:0] idump;
    always @(posedge clk) begin
        if (rst) begin
            i0c <= 0; i0s <= 0; i1c <= 0; i1s <= 0; i2c <= 0; i2s <= 0;
            iv <= 2'd0; idump <= 3'd0;
        end else if (ce) begin
            if (mv[3]) begin i0c <= i0c + mix_c; i0s <= i0s + mix_s; end
            if (iv[0]) begin i1c <= i1c + i0c;   i1s <= i1s + i0s;   end
            if (iv[1]) begin i2c <= i2c + i1c;   i2s <= i2s + i1s;   end
            iv    <= {iv[0], mv[3]};
            idump <= {idump[1:0], mv[3] && mdump[3]};
        end
    end

    // ------------------------------------------------------------------------
    // 7. audio sequencer (one step per input sample; 80 available per frame):
    //    comb x3, >> 19 sat 16, CORDIC (16 iterations), phase step,
    //    sum of 8 steps, triangular pair >> 10 sat 14
    // ------------------------------------------------------------------------
    localparam [4:0] A_IDLE = 5'd0, A_C1 = 5'd1, A_C2 = 5'd2, A_C3 = 5'd3, A_INIT = 5'd4,
                     A_ROT = 5'd5, A_DIFF = 5'd6, A_OUT = 5'd7;
    reg [4:0]           ast;
    reg [3:0]           ait;
    reg signed [CW-1:0] wc, ws;
    reg signed [CW-1:0] cb0c, cb0s, cb1c, cb1s, cb2c, cb2s;
    reg signed [W-1:0]  ax, ay;
    reg [PB-1:0]        aph, a_prev;
    reg signed [23:0]   a_sum, a_last;
    reg [2:0]           a_cnt;
    reg [13:0]          audio_word;

    /* verilator lint_off UNUSEDSIGNAL */
    function automatic signed [W-1:0] cic_out(input signed [CW-1:0] v);
        reg signed [CW-17:0] sh;                 // gain 80^3 or, AM, 40^3
        begin
            sh = am ? v[CW-1:16] : {{3{v[CW-1]}}, v[CW-1:19]};
            cic_out = (sh > 32767) ? 32767 : (sh < -32768) ? -32768 : {{(W-16){sh[15]}}, sh[15:0]};
        end
    endfunction

    wire signed [W-1:0] zc = cic_out(wc);
    wire signed [W-1:0] zs = cic_out(ws);
    wire [PB-1:0]       a_d20 = aph - a_prev;
    wire signed [23:0]  a_d   = {{(24-PB){a_d20[PB-1]}}, a_d20};
    wire signed [24:0]  a_pair = a_sum + a_last;
    /* verilator lint_on UNUSEDSIGNAL */
    wire signed [14:0]  a_psh  = a_pair[24:10];

    always @(posedge clk) begin
        if (rst) begin
            ast <= A_IDLE; ait <= 4'd0;
            wc <= 0; ws <= 0;
            cb0c <= 0; cb0s <= 0; cb1c <= 0; cb1s <= 0; cb2c <= 0; cb2s <= 0;
            ax <= 0; ay <= 0; aph <= 0; a_prev <= 0;
            a_sum <= 0; a_last <= 0; a_cnt <= 0; audio_word <= 14'd0;
        end else if (ce) begin
            case (ast)
            A_IDLE: if (idump[2]) begin wc <= i2c; ws <= i2s; ast <= A_C1; end
            A_C1: begin cb0c <= wc; cb0s <= ws; wc <= wc - cb0c; ws <= ws - cb0s; ast <= A_C2; end
            A_C2: begin cb1c <= wc; cb1s <= ws; wc <= wc - cb1c; ws <= ws - cb1s; ast <= A_C3; end
            A_C3: begin cb2c <= wc; cb2s <= ws; wc <= wc - cb2c; ws <= ws - cb2s; ast <= A_INIT; end
            A_INIT: begin
                if (zc[W-1]) begin ax <= -zc; ay <= -zs; aph <= {1'b1, {(PB-1){1'b0}}}; end
                else         begin ax <= zc;  ay <= zs;  aph <= {PB{1'b0}}; end
                ait <= 4'd0;
                ast <= A_ROT;
            end
            A_ROT: begin
                if (!ay[W-1]) begin
                    ax <= ax + (ay >>> ait); ay <= ay - (ax >>> ait); aph <= aph + cordic_atan({28'd0, ait});
                end else begin
                    ax <= ax - (ay >>> ait); ay <= ay + (ax >>> ait); aph <= aph - cordic_atan({28'd0, ait});
                end
                ait <= ait + 4'd1;
                if (ait == 4'd15) ast <= A_DIFF;
            end
            A_DIFF: begin
                a_sum  <= a_sum + a_d;
                a_prev <= aph;
                ast    <= (a_cnt == 3'd7) ? A_OUT : A_IDLE;
                a_cnt  <= a_cnt + 3'd1;
            end
            A_OUT: begin
                audio_word <= (a_psh > 15'sd8191) ? 14'h1FFF : (a_psh < -15'sd8192) ? 14'h2000 : a_psh[13:0];
                a_last <= a_sum;
                a_sum  <= 24'sd0;
                ast    <= A_IDLE;
            end
            default: ast <= A_IDLE;
            endcase
        end
    end

    // ------------------------------------------------------------------------
    // 8. output: delay the video words past the audio path, attach audio
    // ------------------------------------------------------------------------
    reg [17:0] vdl [0:VDELAY-1];
    integer j;
    always @(posedge clk) begin
        if (rst) begin
            for (j = 0; j < VDELAY; j = j + 1) vdl[j] <= 18'd0;
        end else if (ce) begin
            vdl[0] <= {vword_v, vword_tag, vword};
            for (j = 1; j < VDELAY; j = j + 1) vdl[j] <= vdl[j-1];
        end
    end
    wire [17:0] vend = vdl[VDELAY-1];

    reg        fm_valid;
    reg [15:0] fm_i, fm_q;
    always @(posedge clk) begin
        if (rst) begin
            fm_valid <= 1'b0; fm_i <= 16'd0; fm_q <= 16'd0;
            word_count <= 32'd0; audio_count <= 32'd0;
        end else begin
            fm_valid <= ce && vend[17];
            if (ce && vend[17]) begin
                fm_i <= vend[15:0];
                fm_q <= vend[16] ? {2'b01, audio_word} : 16'd0;
                word_count <= word_count + 32'd1;
                if (vend[16]) audio_count <= audio_count + 32'd1;
            end
        end
    end

    assign out_valid = enable ? fm_valid : in_valid;
    assign out_i     = enable ? fm_i     : raw_i;
    assign out_q     = enable ? fm_q     : raw_q;

endmodule
