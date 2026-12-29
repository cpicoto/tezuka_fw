`timescale 1ns / 1ps

// Rotation of P lanes of W bits, for the DVB-T2 LDPC decoder (dvbt2_ldpc_dec.v):
// q lane i = d lane (i + s) mod P, s < P. One conditional rotation by 2^k
// lanes per bit of s. Combinational.
module dvbt2_ldpc_rot #(
    parameter integer P  = 40,
    parameter integer W  = 8,
    parameter integer SW = 6
) (
    input  wire [P*W-1:0] d,
    input  wire [SW-1:0]  s,
    output wire [P*W-1:0] q
);
    genvar k, i;
    generate
        for (k = 0; k < SW; k = k + 1) begin : g_stage
            wire [P*W-1:0] x, y;
            if (k == 0) begin : g_first
                assign x = d;
            end else begin : g_next
                assign x = g_stage[k-1].y;
            end
            for (i = 0; i < P; i = i + 1) begin : g_lane
                assign y[i*W +: W] = s[k] ? x[((i + (1 << k)) % P)*W +: W] : x[i*W +: W];
            end
        end
    endgenerate
    assign q = g_stage[SW-1].y;
endmodule
