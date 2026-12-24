`timescale 1ns / 1ps

// ============================================================================
// CIC decimator by an integer ratio R = 1..64, for the narrow channels
// ============================================================================
// Sits in front of decim3_fir. The AD9361 cannot run below about 2.08 MSPS with
// its FIR off, so a channel of 32 to 333 kHz (modem rate bw * 8/7) needs more
// than the x3 of decim3_fir: R * 3 in all.
//
// N = 4 stages: integrators at the input rate, combs at the output rate. What
// folds onto the channel (up to 0.139 of the output rate) comes from 0.861 and
// above and is at -64 dB or less; the rest of what folds lands in the stopband
// of decim3_fir. Droop at the channel edge 1.1 dB, which the equaliser takes
// out. No multipliers.
//
// Gain R^N; `shift` takes it out (4 * log2 R for a power of two, else the next
// whole number). The registers are 16 + N * 6 = 40 bits, enough for R = 64.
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

    localparam W = 40;

    wire on = (ratio_m1 != 6'd0);

    reg [5:0] ratio_d;
    reg [5:0] cnt;
    wire      clr = !rst_n || !on || (ratio_d != ratio_m1);

    reg signed [W-1:0] ii1, ii2, ii3, ii4;
    reg signed [W-1:0] iq1, iq2, iq3, iq4;

    reg                take;
    reg signed [W-1:0] di1, di2, di3, di4;
    reg signed [W-1:0] dq1, dq2, dq3, dq4;
    wire signed [W-1:0] yi1 = ii4 - di1;
    wire signed [W-1:0] yq1 = iq4 - dq1;
    wire signed [W-1:0] yi2 = yi1 - di2;
    wire signed [W-1:0] yq2 = yq1 - dq2;
    wire signed [W-1:0] yi3 = yi2 - di3;
    wire signed [W-1:0] yq3 = yq2 - dq3;
    wire signed [W-1:0] yi4 = yi3 - di4;
    wire signed [W-1:0] yq4 = yq3 - dq4;

    /* verilator lint_off UNUSEDSIGNAL */
    wire signed [W-1:0] sh_i = yi4 >>> shift;
    wire signed [W-1:0] sh_q = yq4 >>> shift;
    /* verilator lint_on UNUSEDSIGNAL */
    wire clip_i = (sh_i > 40'sd32767) || (sh_i < -40'sd32768);
    wire clip_q = (sh_q > 40'sd32767) || (sh_q < -40'sd32768);

    reg               o_valid;
    reg signed [15:0] o_i, o_q;

    always @(posedge clk) begin
        ratio_d <= ratio_m1;
        if (clr) begin
            cnt  <= 6'd0;
            take <= 1'b0;
            ii1 <= {W{1'b0}}; ii2 <= {W{1'b0}}; ii3 <= {W{1'b0}}; ii4 <= {W{1'b0}};
            iq1 <= {W{1'b0}}; iq2 <= {W{1'b0}}; iq3 <= {W{1'b0}}; iq4 <= {W{1'b0}};
            di1 <= {W{1'b0}}; di2 <= {W{1'b0}}; di3 <= {W{1'b0}}; di4 <= {W{1'b0}};
            dq1 <= {W{1'b0}}; dq2 <= {W{1'b0}}; dq3 <= {W{1'b0}}; dq4 <= {W{1'b0}};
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
                di1 <= ii4;  dq1 <= iq4;
                di2 <= yi1;  dq2 <= yq1;
                di3 <= yi2;  dq3 <= yq2;
                di4 <= yi3;  dq4 <= yq3;
                o_i <= clip_i ? (sh_i[W-1] ? -16'sd32768 : 16'sd32767) : sh_i[15:0];
                o_q <= clip_q ? (sh_q[W-1] ? -16'sd32768 : 16'sd32767) : sh_q[15:0];
            end
        end
    end

    assign out_valid = on ? o_valid : in_valid;
    assign out_i     = on ? o_i     : in_i;
    assign out_q     = on ? o_q     : in_q;

endmodule
