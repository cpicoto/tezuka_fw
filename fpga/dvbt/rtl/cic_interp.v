`timescale 1ns / 1ps

// ============================================================================
// CIC interpolator by an integer ratio R = 1..64, for the narrow channels
// ============================================================================
// Sits between interp3_fir and the DAC path. The AD9361 cannot run below about
// 2.08 MSPS with its FIR off, so a channel of 32 to 333 kHz (modem rate
// bw * 8/7) needs more than the x3 of interp3_fir: R * 3 in all.
//
// N = 4 stages: combs at the low rate, R - 1 zeros between samples, integrators
// at the high rate. The signal in front of it is the output of interp3_fir, so
// it reaches to 0.139 of the low rate at most. There the response is -1.1 dB
// (droop at the channel edge), and the nearest image, at 0.861, is at -64 dB.
// No multipliers.
//
// Gain R^(N-1); `shift` takes it out (3 * log2 R for a power of two, else the
// next whole number, and the output is a little lower). The registers are
// 16 + N * 6 = 40 bits, enough for R = 64, and wrap as a CIC may.
//
// ratio_m1 = 0: not there (combinational bypass, as interp3_en = 0).
// One sample is pulled from upstream every R requests and goes into the
// integrators at the next such request, so gaps in the requests do not move it.
// A change of ratio_m1 clears everything: integrators keep what they have.
// ============================================================================

module cic_interp (
    input  wire               clk,
    input  wire               rst_n,
    input  wire [5:0]         ratio_m1,   // R - 1
    input  wire [4:0]         shift,

    // Pull interface to interp3_fir
    output wire               in_req,
    input  wire               in_valid,
    input  wire signed [15:0] in_i,
    input  wire signed [15:0] in_q,

    // Paced output to the DAC path (1 sample per out_req)
    input  wire               out_req,
    output wire               out_valid,
    output wire signed [15:0] out_i,
    output wire signed [15:0] out_q,
    output wire               out_clip
);

    localparam W = 40;

    wire on = (ratio_m1 != 6'd0);

    reg [5:0]  ratio_d;
    reg [5:0]  cnt;
    wire       slot = out_req && (cnt == 6'd0);
    wire       clr  = !rst_n || !on || (ratio_d != ratio_m1);

    // Combs, at the low rate
    // each comb: y = x - x of the sample before; d holds the x before
    reg signed [15:0] di1, dq1;
    reg signed [16:0] di2, dq2;
    reg signed [17:0] di3, dq3;
    reg signed [18:0] di4, dq4;
    wire signed [16:0] yi1 = $signed({in_i[15], in_i}) - $signed({di1[15], di1});
    wire signed [16:0] yq1 = $signed({in_q[15], in_q}) - $signed({dq1[15], dq1});
    wire signed [17:0] yi2 = $signed({yi1[16], yi1}) - $signed({di2[16], di2});
    wire signed [17:0] yq2 = $signed({yq1[16], yq1}) - $signed({dq2[16], dq2});
    wire signed [18:0] yi3 = $signed({yi2[17], yi2}) - $signed({di3[17], di3});
    wire signed [18:0] yq3 = $signed({yq2[17], yq2}) - $signed({dq3[17], dq3});
    wire signed [19:0] yi4 = $signed({yi3[18], yi3}) - $signed({di4[18], di4});
    wire signed [19:0] yq4 = $signed({yq3[18], yq3}) - $signed({dq4[18], dq4});

    reg               pend;
    reg signed [19:0] pend_i, pend_q;

    // Integrators, at the high rate
    reg signed [W-1:0] ii1, ii2, ii3, ii4;
    reg signed [W-1:0] iq1, iq2, iq3, iq4;
    wire signed [W-1:0] inj_i = (slot && pend) ? {{(W-20){pend_i[19]}}, pend_i} : {W{1'b0}};
    wire signed [W-1:0] inj_q = (slot && pend) ? {{(W-20){pend_q[19]}}, pend_q} : {W{1'b0}};

    /* verilator lint_off UNUSEDSIGNAL */
    wire signed [W-1:0] sh_i = ii4 >>> shift;
    wire signed [W-1:0] sh_q = iq4 >>> shift;
    /* verilator lint_on UNUSEDSIGNAL */
    wire clip_i = (sh_i > 40'sd32767) || (sh_i < -40'sd32768);
    wire clip_q = (sh_q > 40'sd32767) || (sh_q < -40'sd32768);

    reg               o_valid;
    reg               o_clip;
    reg signed [15:0] o_i, o_q;

    always @(posedge clk) begin
        ratio_d <= ratio_m1;
        if (clr) begin
            cnt  <= 6'd0;
            pend <= 1'b0;
            pend_i <= 20'sd0; pend_q <= 20'sd0;
            di1 <= 16'sd0; dq1 <= 16'sd0; di2 <= 17'sd0; dq2 <= 17'sd0;
            di3 <= 18'sd0; dq3 <= 18'sd0; di4 <= 19'sd0; dq4 <= 19'sd0;
            ii1 <= {W{1'b0}}; ii2 <= {W{1'b0}}; ii3 <= {W{1'b0}}; ii4 <= {W{1'b0}};
            iq1 <= {W{1'b0}}; iq2 <= {W{1'b0}}; iq3 <= {W{1'b0}}; iq4 <= {W{1'b0}};
            o_valid <= 1'b0; o_clip <= 1'b0;
            o_i <= 16'sd0; o_q <= 16'sd0;
        end else begin
            if (out_req)
                cnt <= (cnt == ratio_m1) ? 6'd0 : (cnt + 6'd1);

            if (slot) pend <= 1'b0;
            if (in_valid) begin
                di1 <= in_i; dq1 <= in_q;
                di2 <= yi1;  dq2 <= yq1;
                di3 <= yi2;  dq3 <= yq2;
                di4 <= yi3;  dq4 <= yq3;
                pend_i <= yi4; pend_q <= yq4;
                pend   <= 1'b1;
            end

            o_valid <= out_req;
            if (out_req) begin
                ii1 <= ii1 + inj_i;  iq1 <= iq1 + inj_q;
                ii2 <= ii2 + ii1;    iq2 <= iq2 + iq1;
                ii3 <= ii3 + ii2;    iq3 <= iq3 + iq2;
                ii4 <= ii4 + ii3;    iq4 <= iq4 + iq3;
                o_i <= clip_i ? (sh_i[W-1] ? -16'sd32768 : 16'sd32767) : sh_i[15:0];
                o_q <= clip_q ? (sh_q[W-1] ? -16'sd32768 : 16'sd32767) : sh_q[15:0];
                o_clip <= clip_i || clip_q;
            end
        end
    end

    assign in_req    = on ? slot    : out_req;
    assign out_valid = on ? o_valid : in_valid;
    assign out_i     = on ? o_i     : in_i;
    assign out_q     = on ? o_q     : in_q;
    assign out_clip  = on ? (o_valid && o_clip) : 1'b0;

endmodule
