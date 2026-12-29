`timescale 1ns / 1ps

// ============================================================================
// DVB-T2 receive back end: cell memory and cell de-interleaver
// (docs/t2_rx_back_end.md 4.3)
// ============================================================================
// Decoder clock domain. Takes the words of dvbt2_be_map out of the
// asynchronous FIFO: cells go into the cell memory (a ring of RING cells of
// 9 + 9 bits) at the address they carry; a FEC block word queues the block.
// A queued block is read out in de-interleaved order, one cell at a time on
// o_valid / o_ready: the cell de-interleaver is the read address, the
// permutation coming from its LFSR as it is needed (no table). With cfg_ti = 1
// (time interleaving with one FEC block per TI block) the row / column step
// of the time de-interleaver is folded into the same address.
//
// A block's cells stay in the ring until the block is read; a cell written
// onto a block that is still waiting sets `b_ovr` for the blocks then in the
// ring (the decoder was too slow for the signal).
//
// The frame end word waits its turn in the same queue and leaves on
// fe_valid / fe_ready, after the blocks of its frame.
// sim/t2_be_model.h (t2be::cellOrder) is the bit-accurate model.
// ============================================================================

module dvbt2_be_cells #(
    parameter integer RING = 12288
) (
    input  wire        clk,
    input  wire        rst_n,

    input  wire [1:0]  cfg_mod,
    input  wire        cfg_ti,

    // asynchronous FIFO, read side
    input  wire        r_empty,
    input  wire [35:0] r_data,
    output wire        r_en,

    // cells of the block being read, de-interleaved order
    output reg         o_valid,
    input  wire        o_ready,
    output reg  signed [8:0] o_re,
    output reg  signed [8:0] o_im,
    output reg         o_last,
    output reg  [7:0]  b_frame,
    output reg  [9:0]  b_blk,
    output reg         b_ovr,
    input  wire        blk_done,         // the block is with the decoder: the next may start

    // frame end
    output reg         fe_valid,
    input  wire        fe_ready,
    output reg         fe_abort,
    output reg  [7:0]  fe_frame,
    output reg  [19:0] fe_pilots,
    output reg  [33:0] fe_noise,

    output reg         overrun           // a block was overwritten; until reset
);

    /* verilator lint_off WIDTH */
    localparam [14:0] RING_W = RING;
    /* verilator lint_on WIDTH */

    function [13:0] f_cpb; input [1:0] m; begin
        case (m) 2'd0: f_cpb = 14'd8100; 2'd1: f_cpb = 14'd4050; 2'd2: f_cpb = 14'd2700; default: f_cpb = 14'd2025; endcase
    end endfunction
    wire [13:0] cpb  = f_cpb(cfg_mod);
    wire [12:0] rows = (cfg_mod == 2'd0) ? 13'd1620 : (cfg_mod == 2'd1) ? 13'd810 : (cfg_mod == 2'd2) ? 13'd540 : 13'd405;

    // ------------------------------------------------------------------ cell memory
    // RING / 2048 memories of 2048 x 18, one block RAM each (one array of 12288 x 18 is built
    // from 16K x 1 primitives by Vivado: 9 tiles instead of 6)
    localparam integer NBANK = RING / 2048;
    reg         cw_we;
    reg  [13:0] cw_a, rd_a;
    reg  [17:0] cw_d;
    wire [17:0] bank_q [0:NBANK-1];
    reg  [2:0]  rd_bank;
    genvar gb;
    generate
        for (gb = 0; gb < NBANK; gb = gb + 1) begin : g_ring
            (* ram_style = "block" *) reg [17:0] mem [0:2047];
            reg [17:0] q;
            /* verilator lint_off WIDTH */
            localparam [2:0] BK = gb;
            /* verilator lint_on WIDTH */
            always @(posedge clk) begin
                if (cw_we && (cw_a[13:11] == BK)) mem[cw_a[10:0]] <= cw_d;
                q <= mem[rd_a[10:0]];
            end
            assign bank_q[gb] = q;
        end
    endgenerate
    always @(posedge clk) rd_bank <= rd_a[13:11];
    wire [17:0] ring_q = bank_q[rd_bank];

    // ------------------------------------------------------------------ words from the FIFO, queue
    (* ram_style = "distributed" *) reg [63:0] qmem [0:15];
    reg  [4:0]  q_wp, q_rp;
    wire [4:0]  q_cnt  = q_wp - q_rp;
    wire        q_some = (q_cnt != 5'd0);
    wire        q_full = q_cnt[4];
    wire [63:0] q_head = qmem[q_rp[3:0]];
    reg         r_v;
    reg  [33:0] noise_hold;
    assign r_en = rst_n && !r_empty;

    reg  [14:0] pend;                    // cells of the blocks queued or being read
    reg  [13:0] prot;                    // address of the first of them
    wire [14:0] w_d0   = {1'b0, r_data[31:18]} - {1'b0, prot};
    wire [14:0] w_dist = w_d0[14] ? w_d0 + RING_W : w_d0;
    wire        enq_blk = r_v && (r_data[35:34] == 2'd1) && !q_full;
    reg         blk_free;                // a block has been read
    wire [14:0] prot_s = {1'b0, prot} + {1'b0, cpb};
    wire [14:0] prot_n = (prot_s >= RING_W) ? prot_s - RING_W : prot_s;

    // ------------------------------------------------------------------ read order
    localparam [1:0] P_IDLE = 2'd0, P_RUN = 2'd1, P_DONE = 2'd2, P_FE = 2'd3;
    reg  [1:0]  pst;
    reg  [13:0] base, gi, cnt;
    reg  [11:0] lf;
    reg         gen_end, nx_v, rd1, rd2, rd1_last, rd2_last;
    reg  [13:0] nx_a;
    wire        fb   = (cfg_mod == 2'd0) ? lf[0] ^ lf[1] ^ lf[4] ^ lf[6] : (cfg_mod == 2'd3) ? lf[0] ^ lf[3] : lf[0] ^ lf[2];
    wire [11:0] lf_n = (cfg_mod == 2'd0) ? {fb, lf[11:1]} : (cfg_mod == 2'd3) ? {2'b00, fb, lf[9:1]} : {1'b0, fb, lf[10:1]};
    wire [12:0] lv   = (cfg_mod == 2'd0) ? {gi[0], lf} : (cfg_mod == 2'd3) ? {2'b00, gi[0], lf[9:0]} : {1'b0, gi[0], lf[10:0]};
    wire [13:0] gi_end = (cfg_mod == 2'd0) ? 14'd8192 : (cfg_mod == 2'd3) ? 14'd2048 : 14'd4096;
    // time de-interleaver, one FEC block: de-interleaved cell l sits at 5 (l mod rows) + l / rows
    wire        ge1 = (lv >= rows), ge2 = (lv >= {rows[11:0], 1'b0}), ge3 = (lv >= {rows[11:0], 1'b0} + rows), ge4 = (lv >= {rows[10:0], 2'b00});
    wire [2:0]  tq  = {2'd0, ge1} + {2'd0, ge2} + {2'd0, ge3} + {2'd0, ge4};
    wire [12:0] trm = lv - (ge4 ? {rows[10:0], 2'b00} : ge3 ? {rows[11:0], 1'b0} + rows : ge2 ? {rows[11:0], 1'b0} : ge1 ? rows : 13'd0);
    wire [13:0] ta  = {trm[11:0], 2'b00} + {1'b0, trm} + {11'd0, tq};
    wire [13:0] la  = cfg_ti ? ta : {1'b0, lv};
    wire [14:0] ra_sum = {1'b0, base} + {1'b0, nx_a};
    wire [14:0] ra_wr  = (ra_sum >= RING_W) ? ra_sum - RING_W : ra_sum;
    wire        slot = !rd1 && !rd2 && (!o_valid || o_ready);

    always @(posedge clk) begin
        cw_we <= 1'b0;
        blk_free <= 1'b0;
        r_v <= r_en;
        if (!rst_n) begin
            q_wp <= 5'd0; q_rp <= 5'd0; r_v <= 1'b0; noise_hold <= 34'd0;
            pend <= 15'd0; prot <= 14'd0; overrun <= 1'b0; b_ovr <= 1'b0;
            pst <= P_IDLE; o_valid <= 1'b0; o_last <= 1'b0; fe_valid <= 1'b0;
            nx_v <= 1'b0; rd1 <= 1'b0; rd2 <= 1'b0; rd1_last <= 1'b0; rd2_last <= 1'b0; gen_end <= 1'b1;
            base <= 14'd0; gi <= 14'd0; cnt <= 14'd0; lf <= 12'd0;
            b_frame <= 8'd0; b_blk <= 10'd0;
        end else begin
            // ---------------- words from the FIFO
            if (r_v) begin
                case (r_data[35:34])
                2'd0: begin
                    cw_we <= 1'b1; cw_a <= r_data[31:18]; cw_d <= r_data[17:0];
                    if (w_dist < pend) begin overrun <= 1'b1; b_ovr <= 1'b1; end
                end
                2'd1: if (!q_full) begin qmem[q_wp[3:0]] <= {1'b0, 31'd0, r_data[31:0]}; q_wp <= q_wp + 5'd1; end
                      else begin overrun <= 1'b1; b_ovr <= 1'b1; end      // more blocks waiting than the queue holds: this one is lost
                2'd2: noise_hold <= r_data[33:0];
                default: if (!q_full) begin qmem[q_wp[3:0]] <= {1'b1, r_data[33], r_data[27:8], r_data[7:0], noise_hold}; q_wp <= q_wp + 5'd1; end
                         else overrun <= 1'b1;
                endcase
            end
            pend <= pend + (enq_blk ? {1'b0, cpb} : 15'd0) - (blk_free ? {1'b0, cpb} : 15'd0);
            if (blk_free) begin
                prot <= prot_n[13:0];
                if ((pend == {1'b0, cpb}) && !enq_blk) b_ovr <= 1'b0;
            end

            // ---------------- the head of the queue
            case (pst)
            P_IDLE: if (q_some) begin
                if (q_head[63]) begin
                    fe_valid <= 1'b1; fe_abort <= q_head[62]; fe_pilots <= q_head[61:42]; fe_frame <= q_head[41:34]; fe_noise <= q_head[33:0];
                    pst <= P_FE;
                end else begin
                    b_frame <= q_head[31:24]; b_blk <= q_head[23:14]; base <= q_head[13:0]; prot <= q_head[13:0];
                    gi <= 14'd0; lf <= 12'd0; cnt <= 14'd0; gen_end <= 1'b0; nx_v <= 1'b0;
                    pst <= P_RUN;
                end
            end
            P_RUN: begin
                // the next place of the permutation that is inside the block
                if (!nx_v && !gen_end) begin
                    if (lv < cpb[12:0]) begin nx_v <= 1'b1; nx_a <= la; end
                    gi <= gi + 14'd1;
                    lf <= (gi == 14'd0) ? 12'd0 : (gi == 14'd1) ? 12'd1 : lf_n;
                    if (gi == gi_end - 14'd1) gen_end <= 1'b1;
                end
                // read it
                if (nx_v && slot) begin
                    rd_a <= ra_wr[13:0]; rd1 <= 1'b1; rd1_last <= (cnt == cpb - 14'd1);
                    cnt <= cnt + 14'd1; nx_v <= 1'b0;
                end
                if (o_valid && o_ready && o_last) pst <= P_DONE;
            end
            P_DONE: if (blk_done) begin
                blk_free <= 1'b1;
                q_rp <= q_rp + 5'd1;
                pst  <= P_IDLE;
            end
            default: if (fe_ready) begin
                fe_valid <= 1'b0;
                q_rp <= q_rp + 5'd1;
                pst  <= P_IDLE;
            end
            endcase

            if (rd1) rd1 <= 1'b0;
            rd2 <= rd1; rd2_last <= rd1_last;
            if (o_valid && o_ready) o_valid <= 1'b0;
            if (rd2) begin
                o_valid <= 1'b1; o_re <= ring_q[17:9]; o_im <= ring_q[8:0]; o_last <= rd2_last;
            end
        end
    end

endmodule
