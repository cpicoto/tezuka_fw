`timescale 1ns / 1ps
// Bench top for tb_cic.cpp: cic_interp into cic_decim, with the 3 clocks of interp3_fir between
// the request and the sample
module tb_cic (
    input  wire               clk,
    input  wire               rst_n,
    input  wire [5:0]         ratio_m1,
    input  wire [4:0]         shift_tx,
    input  wire [4:0]         shift_rx,
    output wire               src_req,
    input  wire               src_valid,
    input  wire signed [15:0] src_i,
    input  wire signed [15:0] src_q,
    input  wire               dac_req,
    output wire               dac_valid,
    output wire signed [15:0] dac_i,
    output wire signed [15:0] dac_q,
    output wire               dac_clip,
    output wire               rx_valid,
    output wire signed [15:0] rx_i,
    output wire signed [15:0] rx_q
);
    cic_interp u_tx (.clk(clk), .rst_n(rst_n), .ratio_m1(ratio_m1), .shift(shift_tx),
                     .in_req(src_req), .in_valid(src_valid), .in_i(src_i), .in_q(src_q),
                     .out_req(dac_req), .out_valid(dac_valid), .out_i(dac_i), .out_q(dac_q), .out_clip(dac_clip));
    cic_decim  u_rx (.clk(clk), .rst_n(rst_n), .ratio_m1(ratio_m1), .shift(shift_rx),
                     .in_valid(dac_valid), .in_i(dac_i), .in_q(dac_q),
                     .out_valid(rx_valid), .out_i(rx_i), .out_q(rx_q));
endmodule
