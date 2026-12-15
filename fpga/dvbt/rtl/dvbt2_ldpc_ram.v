`timescale 1ns / 1ps

// Memories of the DVB-T2 LDPC decoder (dvbt2_ldpc_dec.v). Inferred, no vendor
// primitives.
//
// Simple dual-port block RAM, one clock, registered read. A read of the
// address being written returns the old word; the decoder never does that
// (see the schedule rules in sim/t2_ldpc_model.h).
module dvbt2_ldpc_ram #(
    parameter integer DW    = 8,
    parameter integer AW    = 9,
    parameter integer DEPTH = 512
) (
    input  wire          clk,
    input  wire          we,
    input  wire [AW-1:0] wa,
    input  wire [DW-1:0] wd,
    input  wire [AW-1:0] ra,
    output reg  [DW-1:0] rd
);
    (* ram_style = "block" *) reg [DW-1:0] mem [0:DEPTH-1];
    always @(posedge clk) begin
        if (we) mem[wa] <= wd;
        rd <= mem[ra];
    end
endmodule
