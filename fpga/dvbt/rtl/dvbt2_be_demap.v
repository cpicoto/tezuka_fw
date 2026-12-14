`timescale 1ns / 1ps

// ============================================================================
// DVB-T2 receive back end: soft demapper and bit de-interleaver
// (docs/t2_rx_back_end.md 4.4)
// ============================================================================
// Decoder clock domain. Takes the cells of a FEC block in de-interleaved order
// (9 + 9 bits, unit amplitude 128) and writes one LLR per clock straight to
// its place in the input buffer of dvbt2_ldpc_dec (ra_* port): the bit
// de-interleaver (de-multiplexer, column twist, parity interleaver) is the
// write address, a few counters per column and no table of 16200 entries.
// The standard's parity-interleaved order is the order of the decoder's
// memory: bit n of it is lane n mod 360 of group n / 360.
//
// LLR: max-log, per axis, piecewise linear in |y| (the function qamDemapBlock
// of the software computes), times a gain that brings the mean |LLR| of a
// block to a set value (BE_GNUM) of the 31 the decoder takes. The gain is the one measured on
// the block before (be_g0 after a reset): the decoder is min-sum, so only
// clipping and rounding depend on it. Positive = bit 0.
// sim/t2_be_model.h (t2be::metric, llrAddr, llrOf, demapBlock) is the
// bit-accurate model.
// ============================================================================

module dvbt2_be_demap (
    input  wire        clk,
    input  wire        rst_n,

    input  wire [1:0]  cfg_mod,
    input  wire [2:0]  cfg_cod,

    input  wire        i_valid,
    output wire        i_ready,
    input  wire signed [8:0] i_re,
    input  wire signed [8:0] i_im,
    input  wire        i_last,

    input  wire        dec_in_ready,
    output reg         ra_valid,
    output reg  [8:0]  ra_word,
    output reg  [5:0]  ra_lane,
    output reg  signed [5:0] ra_llr,
    output reg         ra_last,          // the block is complete (a clock of its own)

    output reg  [15:0] gain              // of the block being written
);

`include "dvbt2_be_tab.vh"

    function [5:0] f_kg; input [2:0] c; begin
        case (c) 3'd0: f_kg = 6'd20; 3'd1: f_kg = 6'd27; 3'd2: f_kg = 6'd30; 3'd3: f_kg = 6'd33; 3'd4: f_kg = 6'd35; default: f_kg = 6'd37; endcase
    end endfunction
    wire [5:0]  kg    = f_kg(cfg_cod);
    wire [5:0]  q_m1  = 6'd44 - kg;
    wire [3:0]  bits_m1 = {1'b0, cfg_mod, 1'b1};                    // 1, 3, 5, 7
    wire [3:0]  cols_m1 = (cfg_mod == 2'd2) ? 4'd11 : 4'd7;
    wire [10:0] rows_m1 = (cfg_mod == 2'd2) ? 11'd1349 : 11'd2024;

    localparam [1:0] D_WAIT = 2'd0, D_RUN = 2'd1, D_FLUSH = 2'd2;
    reg  [1:0]  dst;
    reg  [3:0]  e, t, fl;
    reg         row0;
    reg         div_run;
    assign i_ready = (dst == D_RUN) && i_valid && (e == bits_m1);
    wire        emit = (dst == D_RUN) && i_valid;

    // ------------------------------------------------------------------ write address
    // QPSK: codeword order
    reg         a_par;
    reg  [5:0]  a_g, a_r, a_u;
    reg  [3:0]  a_v;
    wire [5:0]  q_grp = a_par ? kg + a_r : a_g;
    // 16-QAM, 64-QAM, 256-QAM: where each column of the bit interleaver stands
    (* ram_style = "distributed" *) reg [26:0] cram [0:15];
    wire [3:0]  col    = be_mux(cfg_mod, t);
    wire [42:0] crom   = be_col(cfg_mod, col);
    wire [26:0] cst    = row0 ? crom[26:0] : cram[col];
    wire [5:0]  c_g    = cst[26:21];
    wire [5:0]  c_u    = cst[20:15];
    wire [3:0]  c_v    = cst[14:11];
    wire [10:0] c_pos  = cst[10:0];
    wire        v_last = (c_v == 4'd8);
    wire        u_last = (c_u == 6'd39);
    wire [26:0] cst_n  = (c_pos == rows_m1) ? {crom[42:27], 11'd0}
                       : {(v_last && u_last) ? c_g + 6'd1 : c_g, v_last ? (u_last ? 6'd0 : c_u + 6'd1) : c_u, v_last ? 4'd0 : c_v + 4'd1, c_pos + 11'd1};
    wire [5:0]  w_g    = (cfg_mod == 2'd0) ? q_grp : c_g;
    wire [3:0]  w_v    = (cfg_mod == 2'd0) ? a_v : c_v;
    wire [5:0]  w_u    = (cfg_mod == 2'd0) ? a_u : c_u;
    wire [8:0]  w_word = {w_g, 3'd0} + {3'd0, w_g} + {5'd0, w_v};

    // ------------------------------------------------------------------ metric
    wire signed [8:0] y0 = e[0] ? i_im : i_re;
    reg         s0_v, s1_v, s2_v, s3_v;
    reg  [8:0]  s0_ay, s1_ay;
    reg         s0_neg, s1_neg;
    reg  [1:0]  s0_b, s1_b;
    reg  [8:0]  s0_w, s1_w, s2_w, s3_w;
    reg  [5:0]  s0_l, s1_l, s2_l, s3_l;
    reg  [2:0]  s1_r;
    wire [2:0]  reg0 = {2'd0, s0_ay >= be_th(cfg_mod, 3'd0)} + {2'd0, s0_ay >= be_th(cfg_mod, 3'd1)} + {2'd0, s0_ay >= be_th(cfg_mod, 3'd2)}
                     + {2'd0, s0_ay >= be_th(cfg_mod, 3'd3)} + {2'd0, s0_ay >= be_th(cfg_mod, 3'd4)} + {2'd0, s0_ay >= be_th(cfg_mod, 3'd5)}
                     + {2'd0, s0_ay >= be_th(cfg_mod, 3'd6)};
    wire [17:0] sc1 = be_sc(cfg_mod, s1_b, s1_r);
    wire signed [5:0]  sc_s = sc1[17:12];
    wire signed [11:0] sc_c = sc1[11:0];
    wire signed [16:0] m1   = sc_s * $signed({1'b0, s1_ay}) + $signed({{5{sc_c[11]}}, sc_c});
    reg  signed [16:0] s2_m;
    wire [16:0] m2abs = s2_m[16] ? -s2_m : s2_m;
    wire signed [33:0] p2 = s2_m * $signed({1'b0, gain}) + 34'sd32768;
    reg  signed [17:0] s3_p;
    reg  [29:0] sum;

    // ------------------------------------------------------------------ gain of the next block: BE_GNUM / sum
    reg  [35:0] dnum;
    reg  [29:0] drem;
    reg  [35:0] dquo;
    reg  [5:0]  dit;
    reg  [15:0] gain_n;
    wire [30:0] drem_sh = {drem, dnum[35]};
    wire        dge = (drem_sh >= {1'b0, sum});

    always @(posedge clk) begin
        ra_valid <= 1'b0; ra_last <= 1'b0;
        if (!rst_n) begin
            dst <= D_WAIT; e <= 4'd0; t <= 4'd0; fl <= 4'd0; row0 <= 1'b1; div_run <= 1'b0;
            a_par <= 1'b0; a_g <= 6'd0; a_r <= 6'd0; a_u <= 6'd0; a_v <= 4'd0;
            s0_v <= 1'b0; s1_v <= 1'b0; s2_v <= 1'b0; s3_v <= 1'b0;
            sum <= 30'd0; gain <= be_g0(cfg_mod); gain_n <= be_g0(cfg_mod);

        end else begin
            case (dst)
            D_WAIT: if (i_valid && dec_in_ready && !div_run) begin
                dst <= D_RUN; e <= 4'd0; t <= 4'd0; row0 <= 1'b1;
                a_par <= 1'b0; a_g <= 6'd0; a_r <= 6'd0; a_u <= 6'd0; a_v <= 4'd0;
                sum <= 30'd0; gain <= gain_n;
            end
            D_RUN: if (emit) begin
                e <= (e == bits_m1) ? 4'd0 : e + 4'd1;
                if (cfg_mod == 2'd0) begin
                    if (!a_par) begin
                        a_v <= (a_v == 4'd8) ? 4'd0 : a_v + 4'd1;
                        if (a_v == 4'd8) begin
                            a_u <= (a_u == 6'd39) ? 6'd0 : a_u + 6'd1;
                            if (a_u == 6'd39) begin
                                a_g <= a_g + 6'd1;
                                if (a_g == kg - 6'd1) begin a_par <= 1'b1; a_g <= 6'd0; end
                            end
                        end
                    end else begin
                        a_r <= (a_r == q_m1) ? 6'd0 : a_r + 6'd1;
                        if (a_r == q_m1) begin
                            a_v <= (a_v == 4'd8) ? 4'd0 : a_v + 4'd1;
                            if (a_v == 4'd8) a_u <= (a_u == 6'd39) ? 6'd0 : a_u + 6'd1;
                        end
                    end
                end else begin
                    cram[col] <= cst_n;
                    t <= (t == cols_m1) ? 4'd0 : t + 4'd1;
                    if (t == cols_m1) row0 <= 1'b0;
                end
                if (i_ready && i_last) begin dst <= D_FLUSH; fl <= 4'd0; end
            end
            D_FLUSH: begin
                fl <= fl + 4'd1;
                if (fl == 4'd8) begin
                    ra_last <= 1'b1;
                    dnum <= BE_GNUM; drem <= 30'd0; dquo <= 36'd0; dit <= 6'd0; div_run <= 1'b1;
                    dst <= D_WAIT;
                end
            end
            default: dst <= D_WAIT;
            endcase

            // the metric and its place, four clocks behind
            s0_v <= emit; s0_ay <= y0[8] ? -y0 : y0; s0_neg <= y0[8]; s0_b <= e[2:1]; s0_w <= w_word; s0_l <= w_u;
            s1_v <= s0_v; s1_ay <= s0_ay; s1_neg <= s0_neg; s1_b <= s0_b; s1_r <= reg0; s1_w <= s0_w; s1_l <= s0_l;
            s2_v <= s1_v; s2_m <= ((s1_b == 2'd0) && s1_neg) ? -m1 : m1; s2_w <= s1_w; s2_l <= s1_l;
            s3_v <= s2_v; s3_p <= p2[33:16]; s3_w <= s2_w; s3_l <= s2_l;
            if (s2_v) sum <= sum + {13'd0, m2abs};
            if (s3_v) begin
                ra_valid <= 1'b1; ra_word <= s3_w; ra_lane <= s3_l;
                ra_llr   <= (s3_p > 18'sd31) ? 6'sd31 : (s3_p < -18'sd31) ? -6'sd31 : s3_p[5:0];
            end

            // the gain of the next block
            if (div_run) begin
                drem <= dge ? drem_sh[29:0] - sum : drem_sh[29:0];
                dquo <= {dquo[34:0], dge};
                dnum <= {dnum[34:0], 1'b0};
                dit  <= dit + 6'd1;
                if (dit == 6'd36) begin
                    div_run <= 1'b0;
                    gain_n  <= ((sum == 30'd0) || (|dquo[35:16])) ? 16'hFFFF : dquo[15:0];
                end
            end
        end
    end

endmodule
