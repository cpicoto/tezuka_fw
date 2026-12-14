`timescale 1ns / 1ps
// Bench top of tb_t2_be_cells.cpp: dvbt2_be_map, the FIFO and dvbt2_be_cells on one clock.
module tb_t2_be_cells (
    input  wire        clk,
    input  wire        rst_n,
    input  wire [2:0]  cfg_ppi,
    input  wire [10:0] cfg_l1post_cells,
    input  wire [1:0]  cfg_mod,
    input  wire [20:0] cfg_plp_cells,
    input  wire        cfg_ti,
    input  wire        hdr_valid,
    input  wire [11:0] hdr_sym,
    input  wire [1:0]  hdr_kind,
    output wire        tab_ready,
    input  wire        p2_start,
    input  wire [11:0] p2_sym,
    input  wire [1:0]  p2_kind,
    input  wire        cell_valid,
    input  wire [8:0]  cell_re,
    input  wire [8:0]  cell_im,
    input  wire        sym_done,
    input  wire        frame_done,
    input  wire [33:0] noise_sum,
    input  wire [19:0] noise_cnt,
    input  wire        frame_abort,
    output wire        o_valid,
    input  wire        o_ready,
    output wire [8:0]  o_re,
    output wire [8:0]  o_im,
    output wire        o_last,
    output wire [7:0]  b_frame,
    output wire [9:0]  b_blk,
    output wire        b_ovr,
    input  wire        blk_done,
    output wire        fe_valid,
    input  wire        fe_ready,
    output wire        fe_abort,
    output wire [7:0]  fe_frame,
    output wire [19:0] fe_pilots,
    output wire [33:0] fe_noise,
    output wire        overflow,
    output wire        overrun
);
    wire        w_en, w_full, r_en, r_empty;
    wire [35:0] w_data, r_data;
    dvbt2_be_map u_map (
        .clk(clk), .rst_n(rst_n), .cfg_ppi(cfg_ppi), .cfg_l1post_cells(cfg_l1post_cells), .cfg_mod(cfg_mod), .cfg_plp_cells(cfg_plp_cells),
        .hdr_valid(hdr_valid), .hdr_sym(hdr_sym), .hdr_kind(hdr_kind), .tab_ready(tab_ready),
        .p2_start(p2_start), .p2_sym(p2_sym), .p2_kind(p2_kind), .cell_valid(cell_valid), .cell_re(cell_re), .cell_im(cell_im),
        .sym_done(sym_done), .frame_done(frame_done), .noise_sum(noise_sum), .noise_cnt(noise_cnt), .frame_abort(frame_abort),
        .w_en(w_en), .w_data(w_data), .w_full(w_full), .overflow(overflow));
    dvbt_async_fifo #(.W(36), .AW(4), .BLOCK_RAM(0)) u_fifo (
        .wclk(clk), .wrst_n(rst_n), .w_en(w_en), .w_data(w_data), .w_full(w_full),
        .rclk(clk), .rrst_n(rst_n), .r_en(r_en), .r_data(r_data), .r_empty(r_empty));
    dvbt2_be_cells u_cells (
        .clk(clk), .rst_n(rst_n), .cfg_mod(cfg_mod), .cfg_ti(cfg_ti), .r_empty(r_empty), .r_data(r_data), .r_en(r_en),
        .o_valid(o_valid), .o_ready(o_ready), .o_re(o_re), .o_im(o_im), .o_last(o_last),
        .b_frame(b_frame), .b_blk(b_blk), .b_ovr(b_ovr), .blk_done(blk_done),
        .fe_valid(fe_valid), .fe_ready(fe_ready), .fe_abort(fe_abort), .fe_frame(fe_frame), .fe_pilots(fe_pilots), .fe_noise(fe_noise),
        .overrun(overrun));
endmodule
