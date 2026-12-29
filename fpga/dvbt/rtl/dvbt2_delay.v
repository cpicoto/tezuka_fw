`timescale 1ns / 1ps

// ============================================================================
// DVB-T2 P1 detector helper (dvbt2_p1_detect.v): a delay line in a block RAM
// ============================================================================
// Delay of exactly LEN enabled samples in a block RAM; reads zero until LEN samples are in
module dvbt2_delay #(
    parameter integer W   = 32,
    parameter integer LEN = 482,
    parameter integer AW  = 10
) (
    input  wire         clk,
    input  wire         rst_n,
    input  wire         en,
    input  wire [W-1:0] d,
    output wire [W-1:0] q
);
    (* ram_style = "block" *) reg [W-1:0] mem [0:(1<<AW)-1];
    reg [AW-1:0] ptr;
    reg [AW:0]   fill;
    reg [W-1:0]  q_r;
    reg          q_ok;
    /* verilator lint_off WIDTH */
    wire         last = (ptr == LEN - 1);
    wire         full = (fill == LEN);
    /* verilator lint_on WIDTH */
    integer i;
    initial begin
        for (i = 0; i < (1 << AW); i = i + 1) mem[i] = {W{1'b0}};
    end
    always @(posedge clk) begin
        if (rst_n && en) begin
            q_r      <= mem[ptr];
            mem[ptr] <= d;
        end
    end
    always @(posedge clk) begin
        if (!rst_n) begin
            ptr  <= {AW{1'b0}};
            fill <= {(AW+1){1'b0}};
            q_ok <= 1'b0;
        end else if (en) begin
            ptr  <= last ? {AW{1'b0}} : ptr + 1'b1;
            q_ok <= full;
            if (!full) fill <= fill + 1'b1;
        end
    end
    assign q = q_ok ? q_r : {W{1'b0}};
endmodule
