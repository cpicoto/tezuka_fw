`timescale 1ns / 1ps

// ============================================================================
// DVB-T2 receive back end: frequency de-interleaver and frame de-mapper as a
// write address (docs/t2_rx_back_end.md 4.2)
// ============================================================================
// Takes the data cells of a symbol in carrier order from dvbt2_be_corr and
// gives each the address in the cell memory (a ring of RING cells, in
// dvbt2_be_cells) where it belongs: the cells of the PLP in the order
// dvbt2_frame_demap() delivers them, FEC block after FEC block. Cells that are
// not the PLP's (L1 signalling in the P2 symbols, dummy cells after the last
// FEC block) are dropped.
//
// The frequency de-interleaver permutation H of the symbol's size is generated
// into a table when the symbol's header arrives (2048 clocks), one table per
// symbol parity; a table that already holds that size is kept.
//
// Words to the decoder clock domain (36 bits, through an asynchronous FIFO):
//   [35:34] 0  cell          [31:18] address, [17:9] I, [8:0] Q
//           1  FEC block     [31:24] frame, [23:14] block in the frame, [13:0] address of its first cell;
//                            sent when the last cell of the block is in
//           2  noise         [33:0] sum of the frame (precedes the frame end word)
//           3  frame end     [33] broken, [27:8] pilots in the noise sum, [7:0] frame
// sim/t2_be_model.h (t2be::Map, t2be::freqTable) is the bit-accurate model.
// ============================================================================

module dvbt2_be_map #(
    parameter integer RING = 12288
) (
    input  wire        clk,
    input  wire        rst_n,

    input  wire [2:0]  cfg_ppi,          // pilot pattern: 0..4 = PP1..PP5, 5 = PP7
    input  wire [10:0] cfg_l1post_cells, // L1_POST_SIZE
    input  wire [1:0]  cfg_mod,          // PLP_MOD
    input  wire [20:0] cfg_plp_cells,    // FEC blocks of a frame x cells per block

    // from dvbt2_be_corr
    input  wire        hdr_valid,
    input  wire [11:0] hdr_sym,
    input  wire [1:0]  hdr_kind,
    output reg         tab_ready,
    input  wire        p2_start,
    input  wire [11:0] p2_sym,
    input  wire [1:0]  p2_kind,
    input  wire        cell_valid,
    input  wire signed [8:0] cell_re,
    input  wire signed [8:0] cell_im,
    input  wire        sym_done,
    input  wire        frame_done,
    input  wire [33:0] noise_sum,
    input  wire [19:0] noise_cnt,
    input  wire        frame_abort,

    // to the asynchronous FIFO
    output reg         w_en,
    output reg  [35:0] w_data,
    input  wire        w_full,
    output reg         overflow          // a word was lost (the decoder clock stopped?); until reset
);

    /* verilator lint_off WIDTH */
    localparam [14:0] RING_W = RING;
    /* verilator lint_on WIDTH */

    function [10:0] f_cells; input [1:0] kind; input [2:0] p; begin
        case (kind)
        2'd0: f_cells = 11'd1118;
        2'd1: case (p) 3'd0: f_cells = 11'd1522; 3'd1: f_cells = 11'd1532; 3'd2: f_cells = 11'd1596; 3'd3: f_cells = 11'd1602; 3'd4: f_cells = 11'd1632; default: f_cells = 11'd1646; endcase
        default: case (p) 3'd0: f_cells = 11'd1136; 3'd1: f_cells = 11'd1420; 3'd2: f_cells = 11'd1420; 3'd3: f_cells = 11'd1562; 3'd4: f_cells = 11'd1562; default: f_cells = 11'd1632; endcase
        endcase
    end endfunction
    function [13:0] f_cpb; input [1:0] m; begin
        case (m) 2'd0: f_cpb = 14'd8100; 2'd1: f_cpb = 14'd4050; 2'd2: f_cpb = 14'd2700; default: f_cpb = 14'd2025; endcase
    end endfunction
    // H: the bits of the LFSR word to their places, per symbol parity; bit 10 toggles
    function [10:0] f_perm; input par; input [9:0] l; input tog; begin
        f_perm = par ? {tog, l[1], l[3], l[7], l[0], l[4], l[2], l[9], l[8], l[5], l[6]}
                     : {tog, l[2], l[5], l[8], l[3], l[7], l[0], l[1], l[4], l[6], l[9]};
    end endfunction

    wire [13:0] cpb = f_cpb(cfg_mod);
    wire [10:0] l1  = 11'd230 + {3'd0, cfg_l1post_cells[10:3]};     // L1 cells of a P2 symbol

    // ------------------------------------------------------------------ the tables
    (* ram_style = "block" *) reg [10:0] htab [0:4095];
    reg         g_we;
    reg  [11:0] g_wa;
    reg  [10:0] g_wd;
    wire [11:0] h_ra;
    reg  [10:0] h_q;
    always @(posedge clk) begin
        if (g_we) htab[g_wa] <= g_wd;
        h_q <= htab[h_ra];
    end

    reg         g_run, g_par;
    reg  [10:0] g_i, g_n, g_cnt;
    reg  [9:0]  g_lf;
    reg  [1:0]  bank_ok;
    reg  [10:0] bank_n0, bank_n1;
    wire [10:0] g_v    = f_perm(g_par, g_lf, g_i[0]);
    wire [10:0] hdr_n  = f_cells(hdr_kind, cfg_ppi);
    wire        hdr_hit = hdr_sym[0] ? (bank_ok[1] && (bank_n1 == hdr_n)) : (bank_ok[0] && (bank_n0 == hdr_n));

    // ------------------------------------------------------------------ pass 2
    reg         c_par;
    reg  [1:0]  c_kind;
    reg  [10:0] c_idx;
    reg         s1_v;
    reg  signed [8:0] s1_re, s1_im;
    reg  [21:0] ibase, blk_end;
    reg  [13:0] abase, bbase;
    reg  [9:0]  blk;
    reg  [7:0]  frame;
    assign h_ra = {c_par, c_idx};

    wire signed [12:0] off   = (c_kind == 2'd0) ? $signed({2'b00, h_q}) - $signed({2'b00, l1}) : $signed({2'b00, h_q});
    wire [22:0] pos   = {1'b0, ibase} + {11'd0, off[11:0]};
    wire        drop  = off[12] || (pos >= {2'd0, cfg_plp_cells});
    wire [14:0] a_sum = {1'b0, abase} + {3'd0, off[11:0]};
    wire [14:0] a_wr  = (a_sum >= RING_W) ? a_sum - RING_W : a_sum;

    // ------------------------------------------------------------------ end of a symbol
    localparam [2:0] E_IDLE = 3'd0, E_STEP = 3'd1, E_MARK = 3'd2, E_NOISE = 3'd3, E_END = 3'd4;
    reg  [2:0]  est;
    reg         e_frame;
    wire [10:0] c_n    = f_cells(c_kind, cfg_ppi);
    wire [10:0] step   = (c_kind == 2'd0) ? 11'd1118 - l1 : c_n;
    wire [14:0] ab_sum = {1'b0, abase} + {4'd0, step};
    wire [14:0] bb_sum = {1'b0, bbase} + {1'b0, cpb};
    wire [14:0] ab_wr  = (ab_sum >= RING_W) ? ab_sum - RING_W : ab_sum;
    wire [14:0] bb_wr  = (bb_sum >= RING_W) ? bb_sum - RING_W : bb_sum;
    wire        mark   = (blk_end <= ibase) && (blk_end <= {1'b0, cfg_plp_cells});

    always @(posedge clk) begin
        w_en <= 1'b0;
        g_we <= 1'b0;
        if (!rst_n) begin
            tab_ready <= 1'b0; g_run <= 1'b0; bank_ok <= 2'b00; bank_n0 <= 11'd0; bank_n1 <= 11'd0;
            g_par <= 1'b0; g_i <= 11'd0; g_n <= 11'd0; g_cnt <= 11'd0; g_lf <= 10'd0;
            c_par <= 1'b0; c_kind <= 2'd0; c_idx <= 11'd0; s1_v <= 1'b0;
            ibase <= 22'd0; blk_end <= 22'd0; abase <= 14'd0; bbase <= 14'd0; blk <= 10'd0; frame <= 8'd0;
            est <= E_IDLE; e_frame <= 1'b0; overflow <= 1'b0;
        end else begin
            // ---------------- table of the symbol that starts to arrive
            if (g_run) begin
                if (g_v < g_n) begin
                    g_we <= 1'b1; g_wa <= {g_par, g_cnt}; g_wd <= g_v;
                    g_cnt <= g_cnt + 11'd1;
                end
                g_i  <= g_i + 11'd1;
                g_lf <= (g_i == 11'd0) ? 10'd0 : (g_i == 11'd1) ? 10'd1 : {g_lf[0] ^ g_lf[3], g_lf[9:1]};
                if (g_i == 11'd2047) begin
                    g_run <= 1'b0; tab_ready <= 1'b1;
                    bank_ok[g_par] <= 1'b1;
                    if (g_par) bank_n1 <= g_n; else bank_n0 <= g_n;
                end
            end
            if (hdr_valid) begin
                if (hdr_hit && !(g_run && (g_par == hdr_sym[0]))) begin
                    tab_ready <= 1'b1; g_run <= 1'b0;
                end else begin
                    tab_ready <= 1'b0; g_run <= 1'b1; g_par <= hdr_sym[0]; g_n <= hdr_n;
                    g_i <= 11'd0; g_cnt <= 11'd0; g_lf <= 10'd0;
                    bank_ok[hdr_sym[0]] <= 1'b0;
                end
            end

            // ---------------- cells of pass 2
            if (p2_start) begin
                c_par <= p2_sym[0]; c_kind <= p2_kind; c_idx <= 11'd0;
                if (p2_sym == 12'd0) begin
                    ibase <= 22'd0; abase <= bbase; blk <= 10'd0; blk_end <= {8'd0, cpb};
                end
            end
            s1_v <= cell_valid; s1_re <= cell_re; s1_im <= cell_im;
            if (cell_valid) c_idx <= c_idx + 11'd1;
            if (s1_v && !drop) begin
                w_en <= 1'b1; w_data <= {2'd0, 2'd0, a_wr[13:0], s1_re, s1_im};
            end

            // ---------------- after the last cell of a symbol
            case (est)
            E_IDLE: if (sym_done) begin est <= E_STEP; e_frame <= frame_done; end
            E_STEP: begin
                ibase <= ibase + {11'd0, step};
                abase <= ab_wr[13:0];
                est   <= E_MARK;
            end
            E_MARK: if (mark) begin
                w_en <= 1'b1; w_data <= {2'd1, 2'd0, frame, blk, bbase};
                bbase   <= bb_wr[13:0];
                blk     <= blk + 10'd1;
                blk_end <= blk_end + {8'd0, cpb};
            end else est <= e_frame ? E_NOISE : E_IDLE;
            E_NOISE: begin
                w_en <= 1'b1; w_data <= {2'd2, noise_sum};
                est  <= E_END;
            end
            E_END: begin
                w_en <= 1'b1; w_data <= {2'd3, 1'b0, 5'd0, noise_cnt, frame};
                frame <= frame + 8'd1;
                est   <= E_IDLE;
            end
            default: est <= E_IDLE;
            endcase

            // ---------------- a broken frame: its end word; the next frame starts at the next block's place
            if (frame_abort) begin
                w_en <= 1'b1; w_data <= {2'd3, 1'b1, 5'd0, 20'd0, frame};
                frame <= frame + 8'd1;
                est   <= E_IDLE; s1_v <= 1'b0;
            end

            if (w_en && w_full) overflow <= 1'b1;
        end
    end

endmodule
