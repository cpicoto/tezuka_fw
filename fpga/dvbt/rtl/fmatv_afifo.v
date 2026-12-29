`timescale 1ns / 1ps
// Dual-clock FIFO with the fill level on the write side (Gray pointers, 2-FF synchronizers).
// 2^AW words; r_data holds the word the cycle after a read (r_en && !r_empty). Hold both sides in
// reset together. The pointers cross with set_max_delay -datapath_only (vivado/fmatv_cdc.xdc).
module fmatv_afifo #(
    parameter integer W  = 32,
    parameter integer AW = 9
) (
    input  wire         wclk,
    input  wire         wrst_n,
    input  wire         w_en,
    input  wire [W-1:0] w_data,
    output reg  [AW:0]  w_level,         // never less than the true level seen from this side
    input  wire         rclk,
    input  wire         rrst_n,
    input  wire         r_en,
    output reg  [W-1:0] r_data,
    output wire         r_empty
);
    reg [AW:0] wbin, wgray, rbin, rgray;
    (* ASYNC_REG = "TRUE" *) reg [AW:0] sync_r1;
    (* ASYNC_REG = "TRUE" *) reg [AW:0] sync_r2;
    (* ASYNC_REG = "TRUE" *) reg [AW:0] sync_w1;
    (* ASYNC_REG = "TRUE" *) reg [AW:0] sync_w2;
    (* ram_style = "block" *) reg [W-1:0] mem [0:(1<<AW)-1];

    reg [AW:0] rbin_w;                   // read pointer in the write domain, binary
    integer k;
    always @* begin
        rbin_w[AW] = sync_r2[AW];
        for (k = AW - 1; k >= 0; k = k - 1) rbin_w[k] = rbin_w[k+1] ^ sync_r2[k];
    end
    wire        w_do   = w_en && (w_level != {1'b1, {AW{1'b0}}});
    wire        r_do   = r_en && !r_empty;
    wire [AW:0] wbin_n = wbin + {{AW{1'b0}}, w_do};
    wire [AW:0] rbin_n = rbin + {{AW{1'b0}}, r_do};
    assign r_empty = (rgray == sync_w2);

    always @(posedge wclk) begin
        if (!wrst_n) begin
            wbin <= 0; wgray <= 0; sync_r1 <= 0; sync_r2 <= 0; w_level <= 0;
        end else begin
            sync_r1 <= rgray; sync_r2 <= sync_r1;
            wbin <= wbin_n; wgray <= (wbin_n >> 1) ^ wbin_n;
            w_level <= wbin_n - rbin_w;
        end
    end
    always @(posedge rclk) begin
        if (!rrst_n) begin
            rbin <= 0; rgray <= 0; sync_w1 <= 0; sync_w2 <= 0;
        end else begin
            sync_w1 <= wgray; sync_w2 <= sync_w1;
            rbin <= rbin_n; rgray <= (rbin_n >> 1) ^ rbin_n;
        end
    end
    always @(posedge wclk) if (w_do) mem[wbin[AW-1:0]] <= w_data;
    always @(posedge rclk) if (r_do) r_data <= mem[rbin[AW-1:0]];
endmodule
