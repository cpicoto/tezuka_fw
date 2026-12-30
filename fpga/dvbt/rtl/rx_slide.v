`timescale 1ns / 1ps

// ============================================================================
// Frequency shift of the receiver's input samples by step / 1024 of their rate
// ============================================================================
// The AD9361 takes out whatever stands at its LO (DC offset and LO leakage) and
// keeps adjusting that. In a narrow channel this ruins the carriers in the
// middle, and 256-QAM loses blocks. So software tunes the LO beside the channel,
// by `step` times rate / 1024, and this block turns the samples back by the same
// amount before the decimators, whose stopband then takes the LO out.
//
//   out = in * exp(+j 2 pi step n / 1024)
//
// LO above the wanted frequency by step * rate / 1024: the same step, positive.
// The phase is a whole number of 1/1024 turns, for which the table (a quarter of
// a sine, 256 entries) is exact: no phase truncation and no spurs from it.
//
// step = 0: not there (combinational bypass, as cic_decim and decim3_fir).
// 4 multipliers, no block RAM. Latency 5 clocks. The result is rounded to the
// scale of the input and limited to 16 bits.
// ============================================================================

module rx_slide (
    input  wire               clk,
    input  wire               rst_n,
    input  wire signed [9:0]  step,

    input  wire               in_valid,
    input  wire signed [15:0] in_i,
    input  wire signed [15:0] in_q,

    output wire               out_valid,
    output wire signed [15:0] out_i,
    output wire signed [15:0] out_q
);

    wire on = (step != 10'sd0);

    // round(32767 * sin(pi / 2 * i / 256)), i = 0..255; i = 256 is 32767
    (* rom_style = "distributed" *) reg [14:0] slide_rom [0:255];
    `include "rx_slide_init.vh"

    reg  [9:0] ph;
    reg  [4:0] v;

    // 1: the two table addresses. sin(a) in the quarters 0..3: T(a), T(256 - a), -T(a), -T(256 - a);
    //    the cosine is the sine a quarter further
    reg  [7:0] as, ac;
    reg        one_s, one_c, neg_s, neg_c;
    reg signed [15:0] i1, q1;
    wire [7:0] a  = ph[7:0];
    wire [7:0] na = 8'd0 - ph[7:0];

    // 2: the table
    reg [14:0] ms, mc;
    reg        neg_s2, neg_c2;
    reg signed [15:0] i2, q2;

    // 3: with the sign
    reg signed [15:0] s3, c3, i3, q3;

    // 4: the products
    (* use_dsp = "yes" *) reg signed [31:0] ic, qs, qc, is;

    // 5: the sums, rounded and limited
    wire signed [32:0] si = ic - qs + 33'sd16384;
    wire signed [32:0] sq = qc + is + 33'sd16384;
    reg  signed [15:0] oi, oq;

    /* verilator lint_off UNUSEDSIGNAL */
    function signed [15:0] lim(input signed [32:0] x);
        lim = (x[32:30] == {3{x[32]}}) ? x[30:15] : {x[32], {15{~x[32]}}};
    endfunction
    /* verilator lint_on UNUSEDSIGNAL */

    always @(posedge clk) begin
        if (!rst_n || !on) begin
            ph <= 10'd0;
            v  <= 5'd0;
        end else begin
            v <= {v[3:0], in_valid};
            if (in_valid) ph <= ph + step;
        end

        as    <= ph[8] ? na : a;
        one_s <= ph[8] && (a == 8'd0);
        neg_s <= ph[9];
        ac    <= ph[8] ? a : na;
        one_c <= !ph[8] && (a == 8'd0);
        neg_c <= ph[9] ^ ph[8];
        i1 <= in_i;
        q1 <= in_q;

        ms <= one_s ? 15'd32767 : slide_rom[as];
        mc <= one_c ? 15'd32767 : slide_rom[ac];
        neg_s2 <= neg_s;
        neg_c2 <= neg_c;
        i2 <= i1;
        q2 <= q1;

        s3 <= neg_s2 ? -$signed({1'b0, ms}) : $signed({1'b0, ms});
        c3 <= neg_c2 ? -$signed({1'b0, mc}) : $signed({1'b0, mc});
        i3 <= i2;
        q3 <= q2;

        ic <= i3 * c3;
        qs <= q3 * s3;
        qc <= q3 * c3;
        is <= i3 * s3;

        oi <= lim(si);
        oq <= lim(sq);
    end

    assign out_valid = on ? v[4] : in_valid;
    assign out_i     = on ? oi   : in_i;
    assign out_q     = on ? oq   : in_q;

endmodule
