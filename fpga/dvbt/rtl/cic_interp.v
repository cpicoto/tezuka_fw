`timescale 1ns / 1ps

// ============================================================================
// CIC interpolator by an integer ratio R = 1..32, for the narrow channels
// ============================================================================
// Sits between interp3_fir and the DAC path. The AD9361 cannot run below about
// 2.08 MSPS with its FIR off, so a channel of 62.5 to 667 kHz (modem rate
// bw * 8/7) needs more than the x3 of interp3_fir: R * 3 in all.
//
// N = 4 stages: combs at the low rate, R - 1 zeros between samples, integrators
// at the high rate. The signal in front of it is the output of interp3_fir, so
// it reaches to 0.139 of the low rate at most. There the response is -1.1 dB
// (droop at the channel edge), and the nearest image, at 0.861, is at -64 dB
// (R = 3: -60 dB, R = 2: -53 dB).
// No multipliers.
//
// Gain R^(N-1); `shift` takes it out (3 * log2 R for a power of two, else the
// next whole number, and the output is a little lower). To stay small on the
// boards that are nearly full:
//   - R is 1..32, and each integrator has the width its own gain needs
//     (8, 4 R, 2 R^2, R^3: 20, 24, 28 and 32 bits);
//   - `shift` is one of 3, 5, 6, 8, 9, 12, 15 (R = 2, 3, 4, 6, 8, 16, 32); any other value
//     is taken as 15.
//
// ratio_m1 = 0: not there (combinational bypass, as interp3_en = 0).
// One sample is pulled from upstream every R requests and goes into the
// integrators two such requests later, so gaps in the requests do not move it:
// interp3_fir answers after 3 clocks, and at R = 2 and 3 the next request can
// come before that. So up to two samples wait here.
// A change of ratio_m1 clears everything: integrators keep what they have.
// ============================================================================

module cic_interp #(
    parameter integer USE_DSP_INT = 0   // 1 = the 8 integrators in DSP blocks: about 200 LUTs and registers less
) (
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

    reg        [1:0]  held;             // samples that wait, 0..2: the newest in new_*, the one before in old_*
    reg        [1:0]  first;            // the first two requests find none: 2, 1, 0
    reg signed [19:0] new_i, new_q, old_i, old_q;
    wire              take = slot && (first == 2'd0) && (held != 2'd0);

    // Integrators, at the high rate
    /* verilator lint_off UNUSEDPARAM */   // for synthesis only
    localparam INT_DSP = (USE_DSP_INT != 0) ? "yes" : "no";
    /* verilator lint_on UNUSEDPARAM */
    (* use_dsp = INT_DSP *) reg signed [19:0] ii1, iq1;
    (* use_dsp = INT_DSP *) reg signed [23:0] ii2, iq2;
    (* use_dsp = INT_DSP *) reg signed [27:0] ii3, iq3;
    /* verilator lint_off UNUSEDSIGNAL */   // no shift takes the lowest bits
    (* use_dsp = INT_DSP *) reg signed [31:0] ii4, iq4;
    /* verilator lint_on UNUSEDSIGNAL */
    wire signed [19:0] inj_i = !take ? 20'sd0 : held[1] ? old_i : new_i;
    wire signed [19:0] inj_q = !take ? 20'sd0 : held[1] ? old_q : new_q;

    // 16 bits and 2 more for the clip test
    reg signed [17:0] sh_i, sh_q;
    always @(*) begin
        case (shift)
            5'd3:    begin sh_i = ii4[ 3 +: 18]; sh_q = iq4[ 3 +: 18]; end
            5'd5:    begin sh_i = ii4[ 5 +: 18]; sh_q = iq4[ 5 +: 18]; end
            5'd6:    begin sh_i = ii4[ 6 +: 18]; sh_q = iq4[ 6 +: 18]; end
            5'd8:    begin sh_i = ii4[ 8 +: 18]; sh_q = iq4[ 8 +: 18]; end
            5'd9:    begin sh_i = ii4[ 9 +: 18]; sh_q = iq4[ 9 +: 18]; end
            5'd12:   begin sh_i = ii4[12 +: 18]; sh_q = iq4[12 +: 18]; end
            default: begin sh_i = {ii4[31], ii4[31:15]}; sh_q = {iq4[31], iq4[31:15]}; end
        endcase
    end
    wire clip_i = (sh_i[17:15] != {3{sh_i[15]}});
    wire clip_q = (sh_q[17:15] != {3{sh_q[15]}});

    reg               o_valid;
    reg               o_clip;
    reg signed [15:0] o_i, o_q;

    always @(posedge clk) begin
        ratio_d <= ratio_m1;
        if (clr) begin
            cnt  <= 6'd0;
            held <= 2'd0; first <= 2'd2;
            new_i <= 20'sd0; new_q <= 20'sd0; old_i <= 20'sd0; old_q <= 20'sd0;
            di1 <= 16'sd0; dq1 <= 16'sd0; di2 <= 17'sd0; dq2 <= 17'sd0;
            di3 <= 18'sd0; dq3 <= 18'sd0; di4 <= 19'sd0; dq4 <= 19'sd0;
            ii1 <= 20'sd0; ii2 <= 24'sd0; ii3 <= 28'sd0; ii4 <= 32'sd0;
            iq1 <= 20'sd0; iq2 <= 24'sd0; iq3 <= 28'sd0; iq4 <= 32'sd0;
            o_valid <= 1'b0; o_clip <= 1'b0;
            o_i <= 16'sd0; o_q <= 16'sd0;
        end else begin
            if (out_req)
                cnt <= (cnt == ratio_m1) ? 6'd0 : (cnt + 6'd1);

            if (slot && first != 2'd0) first <= first - 2'd1;
            if (in_valid && !take && !held[1]) held <= held + 2'd1;
            if (!in_valid && take)             held <= held - 2'd1;
            if (in_valid) begin
                di1 <= in_i; dq1 <= in_q;
                di2 <= yi1;  dq2 <= yq1;
                di3 <= yi2;  dq3 <= yq2;
                di4 <= yi3;  dq4 <= yq3;
                old_i <= new_i; old_q <= new_q;
                new_i <= yi4;   new_q <= yq4;
            end

            o_valid <= out_req;
            if (out_req) begin
                ii1 <= ii1 + inj_i;  iq1 <= iq1 + inj_q;
                ii2 <= ii2 + {{4{ii1[19]}}, ii1};  iq2 <= iq2 + {{4{iq1[19]}}, iq1};
                ii3 <= ii3 + {{4{ii2[23]}}, ii2};  iq3 <= iq3 + {{4{iq2[23]}}, iq2};
                ii4 <= ii4 + {{4{ii3[27]}}, ii3};  iq4 <= iq4 + {{4{iq3[27]}}, iq3};
                o_i <= clip_i ? (sh_i[17] ? -16'sd32768 : 16'sd32767) : sh_i[15:0];
                o_q <= clip_q ? (sh_q[17] ? -16'sd32768 : 16'sd32767) : sh_q[15:0];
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
