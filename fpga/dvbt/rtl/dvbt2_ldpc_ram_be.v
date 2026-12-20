`timescale 1ns / 1ps

// Simple dual-port block RAM with one write enable per byte, one clock,
// registered read: the input buffer of the DVB-T2 LDPC decoder
// (dvbt2_ldpc_dec.v), where one LLR of a word of P is written at a time.
// Inferred, no vendor primitives.
module dvbt2_ldpc_ram_be #(
    parameter integer NB    = 40,
    parameter integer AW    = 9,
    parameter integer DEPTH = 512
) (
    input  wire            clk,
    input  wire [NB-1:0]   we,
    input  wire [AW-1:0]   wa,
    input  wire [NB*8-1:0] wd,
    input  wire [AW-1:0]   ra,
    output reg  [NB*8-1:0] rd
);
    (* ram_style = "block" *) reg [NB*8-1:0] mem [0:DEPTH-1];
    integer i;
    always @(posedge clk) begin
        for (i = 0; i < NB; i = i + 1)
            if (we[i]) mem[wa][i*8 +: 8] <= wd[i*8 +: 8];
        rd <= mem[ra];
    end
endmodule
