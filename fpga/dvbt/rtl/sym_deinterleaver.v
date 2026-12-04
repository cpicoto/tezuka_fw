`timescale 1ns / 1ps

// ============================================================================
// Block 4: DVB-T 2K Symbol De-interleaver + QPSK Bit De-interleaver + DMA Pack
// ============================================================================
// Accepts 1512 equalized QPSK soft pairs (in_re[7:0], in_im[7:0]) per OFDM
// symbol from pilot_eq.v and performs in a single ping-pong BRAM pass:
//   1. 2K Symbol De-interleaver (ETSI EN 300 744 Section 4.3.4.2, Table 6):
//        Even symbol: v[q] = y[H(q)]
//        Odd  symbol: v[q] = y[H_inv(q)]
//   2. QPSK Bit De-interleaver (ETSI EN 300 744 Section 4.3.4.1):
//        Stream X (Re, I0): H0(w) = w (identity)
//        Stream Y (Im, I1): H1(w) = (w + 63) mod 126 within each 126-bit block
//   3. 32-bit DMA Packer compatible with Tezuka util_ad9361_adc_pack / axi_dmac:
//        Packs two (X, Y) soft pairs into {Y1, X1, Y0, X0} -> {out_q, out_i}
//        (756 words = 3024 bytes per OFDM symbol, little-endian byte stream
//         [X0, Y0, X1, Y1, ...] directly consumable by ARM NEON Viterbi).
// ============================================================================

module sym_deinterleaver (
    input  wire        clk,
    input  wire        rst_n,

    // From pilot_eq.v (1512 data carriers per symbol)
    input  wire        in_valid,
    input  wire signed [7:0] in_re,
    input  wire signed [7:0] in_im,
    input  wire [10:0] in_q,
    input  wire        in_sym_odd,
    input  wire        in_last,

    // Packed 32-bit soft-bit words -> Tezuka util_ad9361_adc_pack (I0, Q0)
    // Little-endian byte order in DDR3: X0, Y0, X1, Y1
    output reg         out_valid,
    output reg  [15:0] out_i,  // {Y0[7:0], X0[7:0]}
    output reg  [15:0] out_q,  // {Y1[7:0], X1[7:0]}

    // Direct 1-pair-per-clock soft-bit tap for on-chip HW FEC (dvbt_rx_fec)
    output wire        pair_valid,
    output wire signed [7:0] pair_x,
    output wire signed [7:0] pair_y
);

    localparam integer N_DATA = 1512;

    // ------------------------------------------------------------------------
    // Dual-port 2K Permutation Block ROMs (H_even and H_odd = H_inv)
    // ------------------------------------------------------------------------
    (* rom_style = "block" *) reg [10:0] h_even_rom [0:2047];
    (* rom_style = "block" *) reg [10:0] h_odd_rom  [0:2047];
    `include "dvbt_2k_perm_init.vh"

    // ------------------------------------------------------------------------
    // Ping-pong 1512 x 8-bit soft-bit Block RAMs (combined 4K x 8 SDP BRAMs)
    // ------------------------------------------------------------------------
    (* ram_style = "block" *) reg signed [7:0] re_mem [0:4095];
    (* ram_style = "block" *) reg signed [7:0] im_mem [0:4095];

    integer init_i;
    initial begin
        for (init_i = 0; init_i < 4096; init_i = init_i + 1) begin
            re_mem[init_i] = 8'sd0;
            im_mem[init_i] = 8'sd0;
        end
    end

    reg        wr_bank;
    reg        rd_bank;
    reg        rd_sym_odd;
    reg        rd_active;
    reg [10:0] rd_q;
    reg [6:0]  rd_w;       // 0 .. 125 within each 126-bit block

    // QPSK I1 bit de-interleaver index: (w + 63) mod 126 within the current 126-bit block
    wire [10:0] rd_q_i1 = (rd_w < 7'd63) ? (rd_q + 11'd63) : (rd_q - 11'd63);

    // Stage 1: Block ROM lookup (1 cycle latency, reset-free so Vivado infers RAMB36E1!)
    reg        r1_valid;
    reg        r1_bank;
    reg        r1_sym_odd;
    reg [10:0] h_even_re_q, h_even_im_q;
    reg [10:0] h_odd_re_q,  h_odd_im_q;
    wire [10:0] r1_re_addr = r1_sym_odd ? h_odd_re_q : h_even_re_q;
    wire [10:0] r1_im_addr = r1_sym_odd ? h_odd_im_q : h_even_im_q;

    // Stage 2: Ping-pong BRAM read (1 cycle latency, reset-free!)
    reg        r2_valid;
    reg signed [7:0] r2_x;
    reg signed [7:0] r2_y;

    assign pair_valid = r2_valid;
    assign pair_x     = r2_x;
    assign pair_y     = r2_y;

    // Stage 3: Pack 2 consecutive (X, Y) pairs -> 32-bit {out_q, out_i}
    reg        pack_half;
    reg [15:0] pack_lo;

    // Dedicated reset-free Block ROM dual-port reads
    always @(posedge clk) begin
        if (rd_active) begin
            h_even_re_q <= h_even_rom[rd_q];
            h_even_im_q <= h_even_rom[rd_q_i1];
            h_odd_re_q  <= h_odd_rom[rd_q];
            h_odd_im_q  <= h_odd_rom[rd_q_i1];
        end
    end

    // Dedicated reset-free Simple Dual-Port Block RAMs for Re & Im ping-pong banks
    always @(posedge clk) begin
        if (rst_n && in_valid) begin
            re_mem[{wr_bank, in_q}] <= in_re;
            im_mem[{wr_bank, in_q}] <= in_im;
        end
        if (r1_valid) begin
            r2_x <= re_mem[{r1_bank, r1_re_addr}];
            r2_y <= im_mem[{r1_bank, r1_im_addr}];
        end
    end

    always @(posedge clk) begin
        if (!rst_n) begin
            wr_bank    <= 1'b0;
            rd_bank    <= 1'b0;
            rd_sym_odd <= 1'b0;
            rd_active  <= 1'b0;
            rd_q       <= 11'd0;
            rd_w       <= 7'd0;
            r1_valid   <= 1'b0;
            r1_bank    <= 1'b0;
            r1_sym_odd <= 1'b0;
            r2_valid   <= 1'b0;
            pack_half  <= 1'b0;
            pack_lo    <= 16'd0;
            out_valid  <= 1'b0;
            out_i      <= 16'd0;
            out_q      <= 16'd0;
        end else begin
            // Write side: advance ping-pong bank at end of 1512 carriers
            if (in_valid) begin
                if (in_last || (in_q == 11'd1511)) begin
                    wr_bank    <= ~wr_bank;
                    rd_bank    <= wr_bank;
                    rd_sym_odd <= in_sym_odd;
                    rd_active  <= 1'b1;
                    rd_q       <= 11'd0;
                    rd_w       <= 7'd0;
                end
            end

            // Read Stage 1: Look up de-interleaved carrier addresses for X (I0) and Y (I1)
            r1_valid   <= rd_active;
            r1_bank    <= rd_bank;
            r1_sym_odd <= rd_sym_odd;
            if (rd_active) begin
                if (rd_q == (N_DATA[10:0] - 11'd1)) begin
                    rd_active <= 1'b0;
                end else begin
                    rd_q <= rd_q + 11'd1;
                    rd_w <= (rd_w == 7'd125) ? 7'd0 : (rd_w + 7'd1);
                end
            end

            // Read Stage 2: Fetch soft bits from inactive ping-pong BRAM
            r2_valid <= r1_valid;

            // Read Stage 3: Pack two (X, Y) pairs -> 32-bit word {out_q, out_i}
            out_valid <= 1'b0;
            if (r2_valid) begin
                if (!pack_half) begin
                    pack_lo   <= {r2_y, r2_x};
                    pack_half <= 1'b1;
                end else begin
                    out_i     <= pack_lo;
                    out_q     <= {r2_y, r2_x};
                    out_valid <= 1'b1;
                    pack_half <= 1'b0;
                end
            end
        end
    end

endmodule
