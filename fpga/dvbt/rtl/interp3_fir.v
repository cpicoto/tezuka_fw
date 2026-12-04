`timescale 1ns / 1ps

// ============================================================================
// 57-Tap Polyphase 3x Interpolating FIR Filter (Remez Equiripple, -67.6 dB SB)
// ============================================================================
// Upsamples 2.285714 MSPS (2 MHz DVB-T) -> 6.857143 MSPS (fixed full-duplex
// AD9363A DAC clock) in hardware so TX never touches the shared AD9363A clock
// and achieves a clean >65 dB out-of-band spectral shoulder!
//
// Passband [0 .. 0.952 MHz] (1705 active 2K carriers): +/- 0.065 dB ripple
// Stopband [1.334 .. 3.429 MHz] (alias image band)   : -67.62 dB attenuation
// Architecture: 3-phase polyphase MAC (19 taps/phase = 19 DSPs I + 19 DSPs Q)
//   - interp3_en == 0: zero-latency bypass (1x @ 6.857 MSPS for 6 MHz TX)
//   - interp3_en == 1: requests 1 input sample every 3 out_req ticks
// ============================================================================

module interp3_fir (
    input  wire               clk,
    input  wire               rst_n,
    input  wire               interp3_en,

    // Pull interface to upstream GI inserter
    output wire               in_req,
    input  wire               in_valid,
    input  wire signed [15:0] in_i,
    input  wire signed [15:0] in_q,

    // Paced output to DAC path (1 sample per out_req tick)
    input  wire               out_req,
    output wire               out_valid,
    output wire signed [15:0] out_i,
    output wire signed [15:0] out_q,
    output wire               out_clip
);

    // 19-entry shift register at baseband (2.285714 MSPS) rate + pending sample buffer
    // Decoupling in_valid capture (pend_i/q) from sr_i/q shift (only on out_req && ph==0)
    // ensures all 3 polyphase branches multiply the EXACT same shift-register state even
    // when out_req has arbitrary gaps (e.g., 6.857 MHz DAC requests inside a 100 MHz clock).
    reg signed [15:0] sr_i [0:18];
    reg signed [15:0] sr_q [0:18];
    reg signed [15:0] pend_i;
    reg signed [15:0] pend_q;
    reg [1:0]         ph; // 0, 1, 2

    // Polyphase branch coefficient ROM (Q15, scaled x3 for exact unity gain)
    function signed [15:0] poly_coef;
        input [1:0] p;
        input [4:0] k;
        begin
            case (p)
                2'd0: case (k)
                    5'd0:  poly_coef =  16'sd73;
                    5'd1:  poly_coef = -16'sd44;
                    5'd2:  poly_coef = -16'sd153;
                    5'd3:  poly_coef =  16'sd233;
                    5'd4:  poly_coef = -16'sd547;
                    5'd5:  poly_coef =  16'sd956;
                    5'd6:  poly_coef = -16'sd1690;
                    5'd7:  poly_coef =  16'sd2983;
                    5'd8:  poly_coef = -16'sd6089;
                    5'd9:  poly_coef =  16'sd26765;
                    5'd10: poly_coef =  16'sd13945;
                    5'd11: poly_coef = -16'sd5523;
                    5'd12: poly_coef =  16'sd3236;
                    5'd13: poly_coef = -16'sd2104;
                    5'd14: poly_coef =  16'sd1369;
                    5'd15: poly_coef = -16'sd912;
                    5'd16: poly_coef =  16'sd515;
                    5'd17: poly_coef = -16'sd373;
                    default: poly_coef = 16'sd122;
                endcase
                2'd1: case (k)
                    5'd0:  poly_coef =  16'sd138;
                    5'd1:  poly_coef = -16'sd280;
                    5'd2:  poly_coef =  16'sd273;
                    5'd3:  poly_coef = -16'sd451;
                    5'd4:  poly_coef =  16'sd531;
                    5'd5:  poly_coef = -16'sd668;
                    5'd6:  poly_coef =  16'sd756;
                    5'd7:  poly_coef = -16'sd844;
                    5'd8:  poly_coef =  16'sd889;
                    5'd9:  poly_coef =  16'sd32095;
                    5'd10: poly_coef =  16'sd889;
                    5'd11: poly_coef = -16'sd844;
                    5'd12: poly_coef =  16'sd756;
                    5'd13: poly_coef = -16'sd668;
                    5'd14: poly_coef =  16'sd531;
                    5'd15: poly_coef = -16'sd451;
                    5'd16: poly_coef =  16'sd273;
                    5'd17: poly_coef = -16'sd280;
                    default: poly_coef = 16'sd138;
                endcase
                default: case (k) // phase 2 = exact mirror of phase 0
                    5'd0:  poly_coef =  16'sd122;
                    5'd1:  poly_coef = -16'sd373;
                    5'd2:  poly_coef =  16'sd515;
                    5'd3:  poly_coef = -16'sd912;
                    5'd4:  poly_coef =  16'sd1369;
                    5'd5:  poly_coef = -16'sd2104;
                    5'd6:  poly_coef =  16'sd3236;
                    5'd7:  poly_coef = -16'sd5523;
                    5'd8:  poly_coef =  16'sd13945;
                    5'd9:  poly_coef =  16'sd26765;
                    5'd10: poly_coef = -16'sd6089;
                    5'd11: poly_coef =  16'sd2983;
                    5'd12: poly_coef = -16'sd1690;
                    5'd13: poly_coef =  16'sd956;
                    5'd14: poly_coef = -16'sd547;
                    5'd15: poly_coef =  16'sd233;
                    5'd16: poly_coef = -16'sd153;
                    5'd17: poly_coef = -16'sd44;
                    default: poly_coef = 16'sd73;
                endcase
            endcase
        end
    endfunction

    // Request a new baseband sample on phase 0 of every 3 out_req pulses
    assign in_req = interp3_en ? (out_req && (ph == 2'd0)) : out_req;

    // Pipeline Stage 1: 19 parallel multiplies per channel (38 DSP48E1)
    reg               st1_valid;
    reg signed [31:0] prod_i [0:18];
    reg signed [31:0] prod_q [0:18];

    // Pipeline Stage 2: 4-group partial sums (high Fmax adder tree)
    reg               st2_valid;
    reg signed [35:0] grp_i [0:3];
    reg signed [35:0] grp_q [0:3];

    // Pipeline Stage 3: Final sum + round + saturate to signed 16-bit
    reg               fir_valid;
    reg               fir_clip;
    reg signed [15:0] fir_i;
    reg signed [15:0] fir_q;

    /* verilator lint_off UNUSEDSIGNAL */
    wire signed [36:0] tot_i_rnd =
        $signed({grp_i[0][35], grp_i[0]}) +
        $signed({grp_i[1][35], grp_i[1]}) +
        $signed({grp_i[2][35], grp_i[2]}) +
        $signed({grp_i[3][35], grp_i[3]}) + 37'sd16384;
    wire signed [36:0] tot_q_rnd =
        $signed({grp_q[0][35], grp_q[0]}) +
        $signed({grp_q[1][35], grp_q[1]}) +
        $signed({grp_q[2][35], grp_q[2]}) +
        $signed({grp_q[3][35], grp_q[3]}) + 37'sd16384;
    /* verilator lint_on UNUSEDSIGNAL */
    wire signed [21:0] sc_i = tot_i_rnd[36:15];
    wire signed [21:0] sc_q = tot_q_rnd[36:15];
    wire               clip_i = (sc_i > 22'sd32767) || (sc_i < -22'sd32768);
    wire               clip_q = (sc_q > 22'sd32767) || (sc_q < -22'sd32768);

    function signed [15:0] sat16;
        input signed [21:0] v;
        begin
            if (v > 22'sd32767)
                sat16 = 16'sd32767;
            else if (v < -22'sd32768)
                sat16 = -16'sd32768;
            else
                sat16 = v[15:0];
        end
    endfunction

    // Select current phase's input operands into a single shared 19x2 DSP multiplier bank
    wire signed [15:0] tap_i [0:18];
    wire signed [15:0] tap_q [0:18];
    assign tap_i[0] = (ph == 2'd0) ? pend_i : sr_i[0];
    assign tap_q[0] = (ph == 2'd0) ? pend_q : sr_q[0];
    genvar g;
    generate
        for (g = 1; g < 19; g = g + 1) begin : gen_tap_mux
            assign tap_i[g] = (ph == 2'd0) ? sr_i[g - 1] : sr_i[g];
            assign tap_q[g] = (ph == 2'd0) ? sr_q[g - 1] : sr_q[g];
        end
    endgenerate

    integer k;
    always @(posedge clk) begin
        if (!rst_n || !interp3_en) begin
            ph        <= 2'd0;
            pend_i    <= 16'sd0;
            pend_q    <= 16'sd0;
            st1_valid <= 1'b0;
            st2_valid <= 1'b0;
            fir_valid <= 1'b0;
            fir_clip  <= 1'b0;
            fir_i     <= 16'sd0;
            fir_q     <= 16'sd0;
            for (k = 0; k < 19; k = k + 1) begin
                sr_i[k]   <= 16'sd0;
                sr_q[k]   <= 16'sd0;
                prod_i[k] <= 32'sd0;
                prod_q[k] <= 32'sd0;
            end
            for (k = 0; k < 4; k = k + 1) begin
                grp_i[k] <= 36'sd0;
                grp_q[k] <= 36'sd0;
            end
        end else begin
            // Capture incoming baseband sample into pending buffer (arrives 2 cycles after in_req)
            if (in_valid) begin
                pend_i <= in_i;
                pend_q <= in_q;
            end

            // Stage 1: Evaluate current polyphase branch on each out_req.
            // Shift pend_i/q into sr_i/q ONLY on ph == 0 so ph 0, 1, 2 all see the exact same baseband history!
            st1_valid <= out_req;
            if (out_req) begin
                ph <= (ph == 2'd2) ? 2'd0 : (ph + 2'd1);
                if (ph == 2'd0) begin
                    sr_i[0] <= pend_i;
                    sr_q[0] <= pend_q;
                    for (k = 1; k < 19; k = k + 1) begin
                        sr_i[k] <= sr_i[k - 1];
                        sr_q[k] <= sr_q[k - 1];
                    end
                end
                for (k = 0; k < 19; k = k + 1) begin
                    prod_i[k] <= tap_i[k] * poly_coef(ph, k[4:0]);
                    prod_q[k] <= tap_q[k] * poly_coef(ph, k[4:0]);
                end
            end

            // Stage 2: Partial sums (5+5+5+4 terms)
            st2_valid <= st1_valid;
            if (st1_valid) begin
                grp_i[0] <= $signed({{4{prod_i[0][31]}},  prod_i[0]})  +
                            $signed({{4{prod_i[1][31]}},  prod_i[1]})  +
                            $signed({{4{prod_i[2][31]}},  prod_i[2]})  +
                            $signed({{4{prod_i[3][31]}},  prod_i[3]})  +
                            $signed({{4{prod_i[4][31]}},  prod_i[4]});
                grp_i[1] <= $signed({{4{prod_i[5][31]}},  prod_i[5]})  +
                            $signed({{4{prod_i[6][31]}},  prod_i[6]})  +
                            $signed({{4{prod_i[7][31]}},  prod_i[7]})  +
                            $signed({{4{prod_i[8][31]}},  prod_i[8]})  +
                            $signed({{4{prod_i[9][31]}},  prod_i[9]});
                grp_i[2] <= $signed({{4{prod_i[10][31]}}, prod_i[10]}) +
                            $signed({{4{prod_i[11][31]}}, prod_i[11]}) +
                            $signed({{4{prod_i[12][31]}}, prod_i[12]}) +
                            $signed({{4{prod_i[13][31]}}, prod_i[13]}) +
                            $signed({{4{prod_i[14][31]}}, prod_i[14]});
                grp_i[3] <= $signed({{4{prod_i[15][31]}}, prod_i[15]}) +
                            $signed({{4{prod_i[16][31]}}, prod_i[16]}) +
                            $signed({{4{prod_i[17][31]}}, prod_i[17]}) +
                            $signed({{4{prod_i[18][31]}}, prod_i[18]});

                grp_q[0] <= $signed({{4{prod_q[0][31]}},  prod_q[0]})  +
                            $signed({{4{prod_q[1][31]}},  prod_q[1]})  +
                            $signed({{4{prod_q[2][31]}},  prod_q[2]})  +
                            $signed({{4{prod_q[3][31]}},  prod_q[3]})  +
                            $signed({{4{prod_q[4][31]}},  prod_q[4]});
                grp_q[1] <= $signed({{4{prod_q[5][31]}},  prod_q[5]})  +
                            $signed({{4{prod_q[6][31]}},  prod_q[6]})  +
                            $signed({{4{prod_q[7][31]}},  prod_q[7]})  +
                            $signed({{4{prod_q[8][31]}},  prod_q[8]})  +
                            $signed({{4{prod_q[9][31]}},  prod_q[9]});
                grp_q[2] <= $signed({{4{prod_q[10][31]}}, prod_q[10]}) +
                            $signed({{4{prod_q[11][31]}}, prod_q[11]}) +
                            $signed({{4{prod_q[12][31]}}, prod_q[12]}) +
                            $signed({{4{prod_q[13][31]}}, prod_q[13]}) +
                            $signed({{4{prod_q[14][31]}}, prod_q[14]});
                grp_q[3] <= $signed({{4{prod_q[15][31]}}, prod_q[15]}) +
                            $signed({{4{prod_q[16][31]}}, prod_q[16]}) +
                            $signed({{4{prod_q[17][31]}}, prod_q[17]}) +
                            $signed({{4{prod_q[18][31]}}, prod_q[18]});
            end

            // Stage 3: Final sum + round + saturate
            fir_valid <= st2_valid;
            fir_clip  <= st2_valid && (clip_i || clip_q);
            if (st2_valid) begin
                fir_i <= sat16(sc_i);
                fir_q <= sat16(sc_q);
            end
        end
    end

    assign out_valid = interp3_en ? fir_valid : in_valid;
    assign out_i     = interp3_en ? fir_i     : in_i;
    assign out_q     = interp3_en ? fir_q     : in_q;
    assign out_clip  = interp3_en ? fir_clip  : 1'b0;

endmodule
