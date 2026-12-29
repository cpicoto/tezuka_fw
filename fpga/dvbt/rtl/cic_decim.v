`timescale 1ns / 1ps

// ============================================================================
// CIC decimator by an integer ratio R = 1..32, for the narrow channels
// ============================================================================
// Sits in front of decim3_fir. The AD9361 cannot run below about 2.08 MSPS with
// its FIR off, so a channel of 62.5 to 667 kHz (modem rate bw * 8/7) needs more
// than the x3 of decim3_fir: R * 3 in all.
//
// N = 4 stages: integrators at the input rate, combs at the output rate. What
// folds onto the channel (up to 0.139 of the output rate) comes from 0.861 and
// above and is at -64 dB or less (R = 3: -60 dB, R = 2: -53 dB); the rest of what folds lands in the stopband
// of decim3_fir. Droop at the channel edge 1.1 dB, which the equaliser takes
// out. No multipliers.
//
// Gain R^N; `shift` takes it out (4 * log2 R for a power of two, else the next
// whole number). To stay small on the boards that are nearly full:
//   - R is 1..32 (the registers are 16 + N * 5 = 36 bits);
//   - `shift` is one of 4, 7, 8, 11, 12, 16, 20 (R = 2, 3, 4, 6, 8, 16, 32); any other value
//     is taken as 20;
//   - all but the last 4 bits of the shift are done before the combs, which then
//     need 20 bits only (the arithmetic is modulo 2^20; the result has 16). The
//     4 bits kept make the rounding error at most half an output step;
//   - no clip test: the impulse response has no negative part and with these
//     shifts its sum is 1 or less, so the output cannot exceed the input.
//
// ratio_m1 = 0: not there (combinational bypass, as decim3_en = 0).
// A change of ratio_m1 clears everything.
// ============================================================================

module cic_decim (
    input  wire               clk,
    input  wire               rst_n,
    input  wire [5:0]         ratio_m1,   // R - 1
    input  wire [4:0]         shift,

    input  wire               in_valid,
    input  wire signed [15:0] in_i,
    input  wire signed [15:0] in_q,

    output wire               out_valid,
    output wire signed [15:0] out_i,
    output wire signed [15:0] out_q
);

    localparam W  = 36;   // integrators
    localparam WC = 20;   // combs: 16 + 4 kept bits

    wire on = (ratio_m1 != 6'd0);

    reg [5:0] ratio_d;
    reg [5:0] cnt;
    wire      clr = !rst_n || !on || (ratio_d != ratio_m1);

    reg signed [W-1:0] ii1, ii2, ii3, ii4;
    reg signed [W-1:0] iq1, iq2, iq3, iq4;

    reg                take;

    // shift - 4, before the combs
    reg signed [WC-1:0] pre_i, pre_q;
    always @(*) begin
        case (shift)
            5'd4:    begin pre_i = ii4[ 0 +: WC]; pre_q = iq4[ 0 +: WC]; end
            5'd7:    begin pre_i = ii4[ 3 +: WC]; pre_q = iq4[ 3 +: WC]; end
            5'd8:    begin pre_i = ii4[ 4 +: WC]; pre_q = iq4[ 4 +: WC]; end
            5'd11:   begin pre_i = ii4[ 7 +: WC]; pre_q = iq4[ 7 +: WC]; end
            5'd12:   begin pre_i = ii4[ 8 +: WC]; pre_q = iq4[ 8 +: WC]; end
            5'd16:   begin pre_i = ii4[12 +: WC]; pre_q = iq4[12 +: WC]; end
            default: begin pre_i = ii4[16 +: WC]; pre_q = iq4[16 +: WC]; end
        endcase
    end

    reg signed [WC-1:0] di1, di2, di3, di4;
    reg signed [WC-1:0] dq1, dq2, dq3, dq4;
    wire signed [WC-1:0] yi1 = pre_i - di1;
    wire signed [WC-1:0] yq1 = pre_q - dq1;
    wire signed [WC-1:0] yi2 = yi1 - di2;
    wire signed [WC-1:0] yq2 = yq1 - dq2;
    wire signed [WC-1:0] yi3 = yi2 - di3;
    wire signed [WC-1:0] yq3 = yq2 - dq3;
    /* verilator lint_off UNUSEDSIGNAL */
    wire signed [WC-1:0] yi4 = yi3 - di4;
    wire signed [WC-1:0] yq4 = yq3 - dq4;
    /* verilator lint_on UNUSEDSIGNAL */

    // the last 4 bits of the shift are dropped at the output

    reg               o_valid;
    reg signed [15:0] o_i, o_q;

    always @(posedge clk) begin
        ratio_d <= ratio_m1;
        if (clr) begin
            cnt  <= 6'd0;
            take <= 1'b0;
            ii1 <= {W{1'b0}}; ii2 <= {W{1'b0}}; ii3 <= {W{1'b0}}; ii4 <= {W{1'b0}};
            iq1 <= {W{1'b0}}; iq2 <= {W{1'b0}}; iq3 <= {W{1'b0}}; iq4 <= {W{1'b0}};
            di1 <= {WC{1'b0}}; di2 <= {WC{1'b0}}; di3 <= {WC{1'b0}}; di4 <= {WC{1'b0}};
            dq1 <= {WC{1'b0}}; dq2 <= {WC{1'b0}}; dq3 <= {WC{1'b0}}; dq4 <= {WC{1'b0}};
            o_valid <= 1'b0;
            o_i <= 16'sd0; o_q <= 16'sd0;
        end else begin
            take <= 1'b0;
            if (in_valid) begin
                ii1 <= ii1 + {{(W-16){in_i[15]}}, in_i};
                iq1 <= iq1 + {{(W-16){in_q[15]}}, in_q};
                ii2 <= ii2 + ii1;  iq2 <= iq2 + iq1;
                ii3 <= ii3 + ii2;  iq3 <= iq3 + iq2;
                ii4 <= ii4 + ii3;  iq4 <= iq4 + iq3;
                cnt  <= (cnt == ratio_m1) ? 6'd0 : (cnt + 6'd1);
                take <= (cnt == ratio_m1);
            end

            // Combs, the clock after the R-th sample: ii4 is then what the integrators held after
            // it, also when the next sample comes in this very clock
            o_valid <= take;
            if (take) begin
                di1 <= pre_i;  dq1 <= pre_q;
                di2 <= yi1;  dq2 <= yq1;
                di3 <= yi2;  dq3 <= yq2;
                di4 <= yi3;  dq4 <= yq3;
                o_i <= yi4[WC-1:4];
                o_q <= yq4[WC-1:4];
            end
        end
    end

    assign out_valid = on ? o_valid : in_valid;
    assign out_i     = on ? o_i     : in_i;
    assign out_q     = on ? o_q     : in_q;

endmodule
