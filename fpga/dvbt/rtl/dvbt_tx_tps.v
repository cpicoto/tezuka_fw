`timescale 1ns / 1ps

// ============================================================================
// ETSI EN 300 744 68-Symbol DVB-T TPS Generator + BCH(67,53) Parity
// ============================================================================
// Computes exact 68-bit TPS frame s[0..67] for 2K non-hierarchical mode
// with configurable constellation (QPSK, 16-QAM, 64-QAM), FEC code rate
// (1/2, 2/3, 3/4, 5/6, 7/8), Guard Interval (1/32, 1/16, 1/8, 1/4),
// and frame number (0..3).
//
// BCH(67,53) generator polynomial (ETSI EN 300 744 Section 4.6.2.10):
//   h(x) = x^14 + x^9 + x^8 + x^6 + x^5 + x^4 + x^2 + x + 1  (15'h4377)
// ============================================================================

module dvbt_tx_tps (
    input  wire [1:0] mod_sel,    // 00=QPSK, 01=16-QAM, 10=64-QAM
    input  wire [2:0] fec_code,   // 000=1/2, 001=2/3, 010=3/4, 011=5/6, 100=7/8
    input  wire [1:0] gi_sel,     // 00=1/32, 01=1/16, 10=1/8, 11=1/4
    input  wire [1:0] frame_num,  // 0..3 within superframe
    input  wire [6:0] sym_idx,    // 0..67 within OFDM frame
    output wire       tps_bit     // s[sym_idx] (0 = keep phase, 1 = pi flip)
);

    // Sync words (s1..s16): even frames 0/2 = 0x35EE, odd frames 1/3 = 0xCA11
    wire [15:0] sync_word = frame_num[0] ? 16'hCA11 : 16'h35EE;

    // 53-bit TPS information vector s[1..53] (MSB = s1, LSB = s53):
    //   s1..s16  : sync_word (16b)
    //   s17..s22 : length indicator = 6'b010111 (23, no cell ID)
    //   s23..s24 : frame_num (2b)
    //   s25..s26 : constellation = mod_sel (00=QPSK, 01=16-QAM, 10=64-QAM)
    //   s27..s29 : hierarchy = 3'b000 (non-hierarchical)
    //   s30..s32 : HP code rate = fec_code (3b)
    //   s33..s35 : LP code rate = fec_code (3b)
    //   s36..s37 : guard interval = gi_sel (2b)
    //   s38..s39 : mode = 2'b00 (2K)
    //   s40..s53 : cell ID (0) + reserved (14b = 0)
    wire [52:0] info53 = {
        sync_word,   // [52:37] = s1..s16
        6'b010111,   // [36:31] = s17..s22 (length=23)
        frame_num,   // [30:29] = s23..s24
        mod_sel,     // [28:27] = s25..s26 (QPSK / 16-QAM / 64-QAM)
        3'b000,      // [26:24] = s27..s29 (non-hierarchical)
        fec_code,    // [23:21] = s30..s32 (HP rate)
        fec_code,    // [20:18] = s33..s35 (LP rate)
        gi_sel,      // [17:16] = s36..s37 (GI)
        2'b00,       // [15:14] = s38..s39 (2K)
        14'd0        // [13:0]  = s40..s53
    };

    // Combinational BCH(67,53) parity calculation (tiny XOR tree — info53 changes once per frame!)
    reg [13:0] bch_par;
    integer i;
    reg fb;
    always @(*) begin
        bch_par = 14'd0;
        for (i = 52; i >= 0; i = i - 1) begin
            fb = bch_par[13] ^ info53[i];
            bch_par = {bch_par[12:0], 1'b0} ^ (fb ? 14'h0377 : 14'd0);
        end
    end

    // Assemble full 68-bit frame: s0 (init=0), s1..s53, s54..s67 (BCH parity)
    wire [67:0] frame68 = {1'b0, info53, bch_par};
    wire [6:0]  idx_clamped = (sym_idx <= 7'd67) ? sym_idx : 7'd67;

    assign tps_bit = frame68[7'd67 - idx_clamped];

endmodule
