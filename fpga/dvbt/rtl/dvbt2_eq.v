`timescale 1ns / 1ps

// ============================================================================
// DVB-T2 2K SISO channel estimator and equalizer (docs/t2_rx_front_end.md)
// ============================================================================
// Takes the 2048 bins of each FFT window of a T2 frame, with the index of the
// symbol in the frame (sym_tag from gi_sync, given at the window start), and
// sends one record per symbol to the DMA: the 1705 carriers divided by the
// channel, and a channel state figure per carrier (word format:
// app/dvbt/src/dvbt2_rxword.h).
//
//   Channel   from the P2 pilots: every third carrier of the 8 P2 symbols,
//             reference = carrier PRBS xor frame PN bit. A running sum per
//             pilot carrier over the P2 symbols of the frame, linear
//             interpolation in between, held for the rest of the frame. P2
//             symbol l is divided by the sum over symbols 0..l, the data
//             symbols by the sum over all 8.
//   Output    Q = Y / H for all 1705 carriers, 12-bit I and Q, and
//             CSI = log2 |H|^2 in quarter octaves.
//
// What is left for software, per symbol (dvbt2_rxword_equalize()): one complex
// factor and one phase slope across the carriers, both from the symbol's own
// pilots, i.e. the common phase (residual frequency offset, phase noise), any
// gain change, the scale of the channel sum, and the drift of the sample
// clock since the P2 symbols. The pilot patterns, the frame closing symbol
// and the noise estimate are therefore software's; this block does not depend
// on the configuration of the signal and needs no register written from L1.
//
// The carriers are processed in order k = 0..1704 at one per clock, once the
// FFT frame is in: a pipeline of 9 stages, the carrier waiting 3 stages for
// the next pilot. FFT frames must be at least 1720 clocks apart (they are
// 2112 apart at one sample per clock with the shortest guard interval).
// ============================================================================

module dvbt2_eq #(
    parameter integer FFT_IN_BITREV = 0
) (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        gi_locked,

    input  wire        sym_start,    // gi_sync: an FFT window starts
    input  wire [11:0] sym_tag,      // its symbol index in the frame

    input  wire        s_axis_tvalid,
    input  wire [31:0] s_axis_tdata, // {Q, I}
    input  wire        s_axis_tlast,

    output reg         out_valid,
    output reg  [31:0] out_data,

    output reg  [31:0] rec_count,    // records sent
    output reg  [15:0] drop_count    // FFT frames not processed (no tag, overrun)
);

    localparam [10:0] K_LAST = 11'd1704;

    // frame PN bit of the 8 P2 symbols (pn_p2[symbol]) and the reciprocal table
    reg        pn_p2 [0:7];
    (* rom_style = "block" *) reg [11:0] recip_rom [0:2047];
    initial begin
`include "dvbt2_pilot_init.vh"
`include "dvbt2_recip_init.vh"
    end

    // ------------------------------------------------------------------------
    // Symbol tags: pushed at the window start, popped when the FFT frame is in
    // ------------------------------------------------------------------------
    reg [11:0] tag_mem [0:3];
    reg [2:0]  tag_wr, tag_rd;
    wire       tag_empty = (tag_wr == tag_rd);
    wire [11:0] tag_now  = tag_mem[tag_rd[1:0]];
    wire        tag_p2   = (tag_now < 12'd8);

    // ------------------------------------------------------------------------
    // Input buffer: two banks of 2048 bins
    // ------------------------------------------------------------------------
    (* ram_style = "block" *) reg [31:0] ibuf [0:4095];
    reg [10:0] in_cnt;
    reg        wbank, rbank;
    wire [10:0] in_addr;
    generate
        if (FFT_IN_BITREV != 0) begin : g_rev
            genvar gi;
            for (gi = 0; gi < 11; gi = gi + 1) begin : g_bit
                assign in_addr[gi] = in_cnt[10 - gi];
            end
        end else begin : g_nat
            assign in_addr = in_cnt;
        end
    endgenerate
    always @(posedge clk) begin
        if (s_axis_tvalid) ibuf[{wbank, in_addr}] <= s_axis_tdata;
    end
    wire frame_end = s_axis_tvalid && s_axis_tlast && (in_cnt == 11'd2047);

    // ------------------------------------------------------------------------
    // Carrier counter and per-symbol constants
    // ------------------------------------------------------------------------
    reg        a_run;
    reg [10:0] a_k;
    reg [11:0] a_sym;
    reg        a_isp2, a_first, a_pn;
    reg [1:0]  a_nsh;                // scale of the channel sum
    reg [3:0]  a_np2;                // P2 symbols in the channel sum used
    reg [1:0]  m3;                   // k mod 3
    reg [9:0]  jp;                   // k / 3
    reg [10:0] lfsr;                 // carrier PRBS x^11 + x^2 + 1
    reg        v1, v2, v3, v4, v5, v6, v7, v8, v9;
    wire       pipe_busy = v1 | v2 | v3 | v4 | v5 | v6 | v7 | v8 | v9;
    wire       go        = frame_end && !tag_empty && !a_run && !pipe_busy;
    wire [10:0] a0_bin   = a_k + 11'd1196;                    // carrier k is FFT bin k - 852
    wire        a0_p3    = (m3 == 2'd0);
    wire        a0_sgn   = lfsr[0] ^ a_pn;

    // ------------------------------------------------------------------------
    // A1: carrier out of the input buffer, pilot sum out of its RAM
    // ------------------------------------------------------------------------
    (* ram_style = "block" *) reg [39:0] hsum [0:1023];
    reg [31:0] y1_raw;
    reg [39:0] hs1;
    reg        sgn1, p3_1;
    reg [1:0]  r1;
    reg [10:0] k1;
    reg [9:0]  j1;
    always @(posedge clk) begin
        y1_raw <= ibuf[{rbank, a0_bin}];
        hs1    <= hsum[jp];
    end
    wire signed [15:0] y1_re = y1_raw[15:0];
    wire signed [15:0] y1_im = y1_raw[31:16];
    wire signed [19:0] hs1_re = hs1[19:0];
    wire signed [19:0] hs1_im = hs1[39:20];
    wire signed [19:0] hb_re = a_first ? 20'sd0 : hs1_re;
    wire signed [19:0] hb_im = a_first ? 20'sd0 : hs1_im;
    wire signed [19:0] ya_re = !a_isp2 ? 20'sd0 : sgn1 ? -{{4{y1_re[15]}}, y1_re} : {{4{y1_re[15]}}, y1_re};
    wire signed [19:0] ya_im = !a_isp2 ? 20'sd0 : sgn1 ? -{{4{y1_im[15]}}, y1_im} : {{4{y1_im[15]}}, y1_im};
    wire signed [19:0] hv_re = hb_re + ya_re;       // the pilot sum including this symbol
    wire signed [19:0] hv_im = hb_im + ya_im;
    always @(posedge clk) begin
        if (v1 && p3_1 && a_isp2) hsum[j1] <= {hv_im, hv_re};
    end

    // ------------------------------------------------------------------------
    // A2..A5: the carrier waits for the next pilot; h_a, h_n = the pilots around it
    // ------------------------------------------------------------------------
    reg signed [19:0] ha_re, ha_im, hn_re, hn_im;
    reg signed [15:0] y2_re, y2_im, y3_re, y3_im, y4_re, y4_im, y5_re, y5_im;
    reg [1:0]  r2, r3, r4, r5;
    reg [10:0] k2, k3, k4, k5;

    // A5 -> A6: interpolation (times 3), scaled to 18 bits
    wire signed [21:0] ha_e_re = {{2{ha_re[19]}}, ha_re}, ha_e_im = {{2{ha_im[19]}}, ha_im};
    wire signed [21:0] hn_e_re = {{2{hn_re[19]}}, hn_re}, hn_e_im = {{2{hn_im[19]}}, hn_im};
    wire               k5_last = (k5 == K_LAST);
    wire signed [21:0] hi_re = k5_last ? (hn_e_re + (hn_e_re <<< 1)) :
                               (r5 == 2'd0) ? (ha_e_re + (ha_e_re <<< 1)) :
                               (r5 == 2'd1) ? ((ha_e_re <<< 1) + hn_e_re) : (ha_e_re + (hn_e_re <<< 1));
    wire signed [21:0] hi_im = k5_last ? (hn_e_im + (hn_e_im <<< 1)) :
                               (r5 == 2'd0) ? (ha_e_im + (ha_e_im <<< 1)) :
                               (r5 == 2'd1) ? ((ha_e_im <<< 1) + hn_e_im) : (ha_e_im + (hn_e_im <<< 1));
    /* verilator lint_off UNUSEDSIGNAL */
    wire signed [21:0] hs_re = hi_re >>> a_nsh;
    wire signed [21:0] hs_im = hi_im >>> a_nsh;
    /* verilator lint_on UNUSEDSIGNAL */
    reg signed [17:0] h6_re, h6_im;
    reg signed [15:0] y6_re, y6_im;

    // A6 -> A7: M = Y conj(H), P = |H|^2
    reg signed [34:0] m7_re, m7_im;
    reg [35:0]        p7;

    // A7 -> A8: leading one of P, mantissa to the reciprocal ROM
    function [5:0] lead36;
        input [35:0] v;
        integer i;
        begin
            lead36 = 6'd0;
            for (i = 0; i < 36; i = i + 1)
                if (v[i]) lead36 = i[5:0];
        end
    endfunction
    wire [5:0]  e7    = lead36(p7);
    /* verilator lint_off UNUSEDSIGNAL */
    wire [35:0] p7n   = p7 << (6'd35 - e7);
    /* verilator lint_on UNUSEDSIGNAL */
    wire [10:0] idx7  = p7n[34:24];
    reg [11:0]  r8;
    reg signed [34:0] m8_re, m8_im;
    reg [5:0]  e8;
    reg [7:0]  csi8;
    reg        z8;
    always @(posedge clk) r8 <= recip_rom[idx7];

    // A8 -> A9: Q = M / P = M r >> (e + 1), 12 bits, 1.0 = 2048
    function signed [11:0] sat12;
        input signed [48:0] v;
        begin
            if (v > 49'sd2047)       sat12 = 12'sd2047;
            else if (v < -49'sd2048) sat12 = -12'sd2048;
            else                     sat12 = v[11:0];
        end
    endfunction
    wire [5:0]         sh8    = e8 + 6'd1;
    wire signed [48:0] rnd8   = 49'sd1 <<< e8;
    wire signed [48:0] q8f_re = ((m8_re * $signed({1'b0, r8})) + rnd8) >>> sh8;
    wire signed [48:0] q8f_im = ((m8_im * $signed({1'b0, r8})) + rnd8) >>> sh8;
    wire signed [11:0] q8_re  = z8 ? 12'sd0 : sat12(q8f_re);
    wire signed [11:0] q8_im  = z8 ? 12'sd0 : sat12(q8f_im);
    reg        hdr_pend;

    always @(posedge clk) begin
        if (!rst_n) begin
            tag_wr <= 3'd0; tag_rd <= 3'd0; in_cnt <= 11'd0; wbank <= 1'b0; rbank <= 1'b0;
            a_run <= 1'b0; a_k <= 11'd0; a_sym <= 12'd0; a_isp2 <= 1'b0; a_first <= 1'b0; a_pn <= 1'b0;
            a_nsh <= 2'd0; a_np2 <= 4'd0; m3 <= 2'd0; jp <= 10'd0; lfsr <= 11'h7FF;
            v1 <= 1'b0; v2 <= 1'b0; v3 <= 1'b0; v4 <= 1'b0; v5 <= 1'b0; v6 <= 1'b0; v7 <= 1'b0; v8 <= 1'b0; v9 <= 1'b0;
            hdr_pend <= 1'b0;
            out_valid <= 1'b0; out_data <= 32'd0; rec_count <= 32'd0; drop_count <= 16'd0;
        end else begin
            // ---- tags and FFT frames ----
            if (!gi_locked) begin
                tag_wr <= 3'd0; tag_rd <= 3'd0; in_cnt <= 11'd0;
            end else begin
                if (sym_start) begin
                    tag_mem[tag_wr[1:0]] <= sym_tag;
                    tag_wr <= tag_wr + 3'd1;
                end
                if (s_axis_tvalid) begin
                    in_cnt <= s_axis_tlast ? 11'd0 : in_cnt + 11'd1;
                    if (frame_end) begin
                        if (!tag_empty) tag_rd <= tag_rd + 3'd1;
                        if (!go) drop_count <= drop_count + 16'd1;
                    end
                end
            end

            // ---- start of a symbol, carrier counter ----
            if (go) begin
                rbank   <= wbank;
                wbank   <= ~wbank;
                a_run   <= 1'b1;
                a_k     <= 11'd0;
                a_sym   <= tag_now;
                a_isp2  <= tag_p2;
                a_first <= (tag_now == 12'd0);
                a_pn    <= tag_p2 ? pn_p2[tag_now[2:0]] : 1'b0;
                // channel sum over 1, 2, 3..4, 5..8 P2 symbols -> shift 0, 1, 2, 3
                a_nsh   <= !tag_p2 ? 2'd3 : (tag_now[2:0] == 3'd0) ? 2'd0 : (tag_now[2:0] == 3'd1) ? 2'd1 :
                           (tag_now[2:0] <= 3'd3) ? 2'd2 : 2'd3;
                a_np2   <= tag_p2 ? {1'b0, tag_now[2:0]} + 4'd1 : 4'd8;
                m3 <= 2'd0; jp <= 10'd0; lfsr <= 11'h7FF;
                hdr_pend <= 1'b1;
            end else if (a_run) begin
                a_k  <= a_k + 11'd1;
                m3   <= (m3 == 2'd2) ? 2'd0 : m3 + 2'd1;
                if (m3 == 2'd2) jp <= jp + 10'd1;
                lfsr <= {lfsr[0] ^ lfsr[2], lfsr[10:1]};
                if (a_k == K_LAST) a_run <= 1'b0;
            end

            // ---- pipeline ----
            v1 <= a_run; k1 <= a_k; sgn1 <= a0_sgn; p3_1 <= a0_p3; r1 <= m3; j1 <= jp;
            if (v1 && p3_1) begin
                ha_re <= hn_re; ha_im <= hn_im;
                hn_re <= hv_re; hn_im <= hv_im;
            end
            v2 <= v1; k2 <= k1; r2 <= r1; y2_re <= y1_re; y2_im <= y1_im;
            v3 <= v2; k3 <= k2; r3 <= r2; y3_re <= y2_re; y3_im <= y2_im;
            v4 <= v3; k4 <= k3; r4 <= r3; y4_re <= y3_re; y4_im <= y3_im;
            v5 <= v4; k5 <= k4; r5 <= r4; y5_re <= y4_re; y5_im <= y4_im;
            v6 <= v5; y6_re <= y5_re; y6_im <= y5_im;
            h6_re <= hs_re[17:0]; h6_im <= hs_im[17:0];
            v7 <= v6;
            m7_re <= y6_re * h6_re + y6_im * h6_im;
            m7_im <= y6_im * h6_re - y6_re * h6_im;
            p7    <= h6_re * h6_re + h6_im * h6_im;
            v8 <= v7;
            m8_re <= m7_re; m8_im <= m7_im; e8 <= e7; csi8 <= {e7, idx7[10:9]}; z8 <= (p7 == 36'd0);
            v9 <= v8;

            // ---- the record: header, then the carriers as they leave the pipeline ----
            out_valid <= 1'b0;
            if (hdr_pend) begin
                hdr_pend  <= 1'b0;
                out_valid <= 1'b1;
                out_data  <= {12'hD2E, 3'd0, a_isp2, a_np2, a_sym};
            end
            if (v8) begin
                out_valid <= 1'b1;
                out_data  <= {csi8, q8_im, q8_re};
            end
            if (v9 && !v8) rec_count <= rec_count + 32'd1;
        end
    end

endmodule
