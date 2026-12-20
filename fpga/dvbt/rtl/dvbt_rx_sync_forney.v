`timescale 1ns / 1ps

// ============================================================================
// DVB-T RX FEC Stage 3: 0x47/0xB8 Byte Sync + Forney De-interleaver (I=12,M=17)
//                       + 8-Packet Superframe Sync
// ============================================================================
// Accepts decoded serial bits from dvbt_rx_viterbi.v and performs:
//   1. Streaming 0x47 / 0xB8 MPEG-TS 204-byte sync acquisition (zero giant bit
//      buffer — locks in ~5 packets = 1.6 ms @ 4.5 Mbps; tolerates 1 bit-error
//      sync miss during acquisition)
//   2. Forney convolutional byte de-interleaver (I=12, M=17, total delay = 1122
//      bytes in a single 2048x8 RAMB18E1; branch 11 bypassed)
//   3. 11-packet Forney warmup + 0xB8 superframe boundary sync (sf_idx 0..7)
//   4. Emits de-interleaved 204-byte codewords to dvbt_rx_rs204.v
// ============================================================================

module dvbt_rx_sync_forney (
    input  wire       clk,
    input  wire       rst_n,
    input  wire       flush,
    input  wire       rs_lost_sync,  // Pulse from RS decoder on >=8 consecutive bad pkts

    input  wire       in_valid,
    input  wire       in_bit,

    output reg        out_valid,
    output reg  [7:0] out_byte,
    output reg  [7:0] out_pos,       // 0..203 within 204-byte RS codeword
    output reg  [2:0] out_sf_idx,    // 0..7 within 8-packet superframe

    output wire       byte_locked,   // 0x47/0xB8 204-byte boundary locked
    output wire       sf_locked      // Full superframe (0xB8) locked
);

    // ------------------------------------------------------------------------
    // 1. Streaming 0x47 / 0xB8 Bit-to-Byte Sync Acquisition & Lock Monitor
    // ------------------------------------------------------------------------
    reg [6:0]  sr;
    wire [7:0] sr_next = {sr, in_bit};
    wire       is_47   = (sr_next == 8'h47);
    wire       is_b8   = (sr_next == 8'hB8);
    wire       is_sync = is_47 || is_b8;

    reg        sync_locked;
    reg        cand_active;
    reg [10:0] cand_bit_cnt; // 0..1631 (204*8 = 1632 bits between sync bytes)
    reg [3:0]  cand_hits;
    reg [3:0]  cand_h47;
    reg [1:0]  cand_misses;

    reg [2:0]  bit_idx;
    reg [7:0]  rx_pkt_pos;
    reg [3:0]  sync_miss_cnt;

    reg        raw_byte_v;
    reg [7:0]  raw_byte;
    reg        forney_rst_pulse;

    assign byte_locked = sync_locked;

    // ------------------------------------------------------------------------
    // 2. Forney Convolutional De-interleaver (I=12, M=17, 1 x RAMB18E1 2048x8)
    // ------------------------------------------------------------------------
    // Branch j (0..10) length = (11 - j) * 17; branch 11 length = 0 (bypass)
    // Base offsets in 2048x8 BRAM:
    //   0:0, 1:187, 2:357, 3:510, 4:646, 5:765, 6:867, 7:952, 8:1020, 9:1071, 10:1105
    (* ram_style = "block" *) reg [7:0] forney_mem [0:2047];

    reg [7:0]  f_ptr [0:10];
    reg [3:0]  f_branch;

    function [10:0] branch_base;
        input [3:0] b;
        begin
            case (b)
                4'd0:  branch_base = 11'd0;
                4'd1:  branch_base = 11'd187;
                4'd2:  branch_base = 11'd357;
                4'd3:  branch_base = 11'd510;
                4'd4:  branch_base = 11'd646;
                4'd5:  branch_base = 11'd765;
                4'd6:  branch_base = 11'd867;
                4'd7:  branch_base = 11'd952;
                4'd8:  branch_base = 11'd1020;
                4'd9:  branch_base = 11'd1071;
                default: branch_base = 11'd1105;
            endcase
        end
    endfunction

    function [7:0] branch_last;
        input [3:0] b;
        begin
            case (b)
                4'd0:  branch_last = 8'd186;
                4'd1:  branch_last = 8'd169;
                4'd2:  branch_last = 8'd152;
                4'd3:  branch_last = 8'd135;
                4'd4:  branch_last = 8'd118;
                4'd5:  branch_last = 8'd101;
                4'd6:  branch_last = 8'd84;
                4'd7:  branch_last = 8'd67;
                4'd8:  branch_last = 8'd50;
                4'd9:  branch_last = 8'd33;
                default: branch_last = 8'd16;
            endcase
        end
    endfunction

    // Two-cycle BRAM read-then-write per byte (bytes arrive at most every 8 clocks!)
    reg        f_st_wr;
    reg [10:0] f_wr_addr;
    reg [7:0]  f_wr_data;
    reg [7:0]  f_rd_q;
    reg        f_out_v;
    reg        f_out_bypass;
    reg [7:0]  f_bypass_data;

    wire [7:0]  cur_ptr = (f_branch < 4'd11) ? f_ptr[f_branch] : 8'd0;
    wire [10:0] cur_ram_addr = branch_base(f_branch) + {3'd0, cur_ptr};
    wire        f_do_rd = raw_byte_v && (f_branch < 4'd11);

    // Reset-free Single-Port Block RAM (read cycle 0, write cycle 1 -> 0 conflicts)
    always @(posedge clk) begin
        if (f_st_wr) begin
            forney_mem[f_wr_addr] <= f_wr_data;
        end else if (f_do_rd) begin
            f_rd_q <= forney_mem[cur_ram_addr];
        end
    end

    // ------------------------------------------------------------------------
    // 3. Warmup (11 Packets) & Superframe (0xB8) Sync State
    // ------------------------------------------------------------------------
    reg [3:0]  warm_pkts;   // 0..11
    reg        sf_synced;
    reg [2:0]  sf_idx;
    reg [7:0]  deint_pos;   // 0..203
    reg [4:0]  sf_miss_pkts;
    reg        sf_lost_pulse;

    assign sf_locked = sync_locked && sf_synced;

    wire [7:0] deint_byte = f_out_bypass ? f_bypass_data : f_rd_q;

    integer bi;
    always @(posedge clk) begin
        if (!rst_n || flush) begin
            sr               <= 7'd0;
            sync_locked      <= 1'b0;
            cand_active      <= 1'b0;
            cand_bit_cnt     <= 11'd0;
            cand_hits        <= 4'd0;
            cand_h47         <= 4'd0;
            cand_misses      <= 2'd0;
            bit_idx          <= 3'd0;
            rx_pkt_pos       <= 8'd0;
            sync_miss_cnt    <= 4'd0;
            raw_byte_v       <= 1'b0;
            raw_byte         <= 8'd0;
            forney_rst_pulse <= 1'b0;

            for (bi = 0; bi < 11; bi = bi + 1) f_ptr[bi] <= 8'd0;
            f_branch         <= 4'd0;
            f_st_wr          <= 1'b0;
            f_wr_addr        <= 11'd0;
            f_wr_data        <= 8'd0;
            f_out_v          <= 1'b0;
            f_out_bypass     <= 1'b0;
            f_bypass_data    <= 8'd0;

            warm_pkts        <= 4'd0;
            sf_synced        <= 1'b0;
            sf_idx           <= 3'd0;
            deint_pos        <= 8'd0;
            sf_miss_pkts     <= 5'd0;
            sf_lost_pulse    <= 1'b0;

            out_valid        <= 1'b0;
            out_byte         <= 8'd0;
            out_pos          <= 8'd0;
            out_sf_idx       <= 3'd0;
        end else begin
            raw_byte_v       <= 1'b0;
            forney_rst_pulse <= 1'b0;
            sf_lost_pulse    <= 1'b0;

            // External unlock from RS (8 consecutive uncorrectables) or SF search timeout
            if (rs_lost_sync || sf_lost_pulse) begin
                sync_locked   <= 1'b0;
                cand_active   <= 1'b0;
                sync_miss_cnt <= 4'd0;
                sf_synced     <= 1'b0;
            end else if (in_valid) begin
                sr <= sr_next[6:0];

                if (!sync_locked) begin
                    if (!cand_active) begin
                        if (is_sync) begin
                            cand_active  <= 1'b1;
                            cand_bit_cnt <= 11'd0;
                            cand_hits    <= 4'd1;
                            cand_h47     <= is_47 ? 4'd1 : 4'd0;
                            cand_misses  <= 2'd0;
                        end
                    end else begin
                        if (cand_bit_cnt == 11'd1631) begin
                            cand_bit_cnt <= 11'd0;
                            if (is_sync) begin
                                if ((cand_hits >= 4'd4) && ((cand_h47 + (is_47 ? 4'd1 : 4'd0)) >= 4'd3)) begin
                                    // Lock immediately on this sync byte (pkt_pos = 0)!
                                    sync_locked      <= 1'b1;
                                    cand_active      <= 1'b0;
                                    bit_idx          <= 3'd0;
                                    rx_pkt_pos       <= 8'd1;
                                    sync_miss_cnt    <= 4'd0;
                                    raw_byte_v       <= 1'b1;
                                    raw_byte         <= sr_next;
                                    forney_rst_pulse <= 1'b1;
                                end else begin
                                    cand_hits <= cand_hits + 4'd1;
                                    if (is_47) cand_h47 <= cand_h47 + 4'd1;
                                end
                            end else begin
                                if (cand_misses >= 2'd1) begin
                                    cand_active <= 1'b0;
                                end else begin
                                    cand_misses <= cand_misses + 2'd1;
                                end
                            end
                        end else begin
                            cand_bit_cnt <= cand_bit_cnt + 11'd1;
                        end
                    end
                end else begin
                    // Locked byte assembly (8 bits -> 1 byte)
                    if (bit_idx == 3'd7) begin
                        bit_idx    <= 3'd0;
                        raw_byte_v <= 1'b1;
                        raw_byte   <= sr_next;

                        if (rx_pkt_pos == 8'd0) begin
                            if (is_sync) begin
                                sync_miss_cnt <= 4'd0;
                            end else if (sync_miss_cnt >= 4'd7) begin
                                sync_locked   <= 1'b0;
                                cand_active   <= 1'b0;
                                sync_miss_cnt <= 4'd0;
                                sf_synced     <= 1'b0;
                                raw_byte_v    <= 1'b0;
                            end else begin
                                sync_miss_cnt <= sync_miss_cnt + 4'd1;
                            end
                        end

                        rx_pkt_pos <= (rx_pkt_pos == 8'd203) ? 8'd0 : (rx_pkt_pos + 8'd1);
                    end else begin
                        bit_idx <= bit_idx + 3'd1;
                    end
                end
            end

            // Stage 2: Forney De-interleaver (reset pointers cleanly on fresh lock)
            f_st_wr <= 1'b0;
            f_out_v <= 1'b0;
            if (forney_rst_pulse) begin
                for (bi = 0; bi < 11; bi = bi + 1) f_ptr[bi] <= 8'd0;
                // First locked sync byte is already arriving on raw_byte_v -> branch 0!
                f_wr_addr    <= 11'd0;
                f_wr_data    <= raw_byte;
                f_st_wr      <= 1'b1;
                f_out_v      <= 1'b1;
                f_out_bypass <= 1'b0;
                f_ptr[0]     <= 8'd1;
                f_branch     <= 4'd1;

                warm_pkts    <= 4'd0;
                sf_synced    <= 1'b0;
                sf_idx       <= 3'd0;
                deint_pos    <= 8'd0;
                sf_miss_pkts <= 5'd0;
            end else if (raw_byte_v) begin
                if (f_branch == 4'd11) begin
                    f_out_v       <= 1'b1;
                    f_out_bypass  <= 1'b1;
                    f_bypass_data <= raw_byte;
                    f_branch      <= 4'd0;
                end else begin
                    f_wr_addr     <= cur_ram_addr;
                    f_wr_data     <= raw_byte;
                    f_st_wr       <= 1'b1;
                    f_out_v       <= 1'b1;
                    f_out_bypass  <= 1'b0;
                    if (f_ptr[f_branch] == branch_last(f_branch))
                        f_ptr[f_branch] <= 8'd0;
                    else
                        f_ptr[f_branch] <= f_ptr[f_branch] + 8'd1;
                    f_branch <= f_branch + 4'd1;
                end
            end

            // Stage 3: Warmup (11 packets) + 0xB8 superframe sync + RS codeword stream
            out_valid <= 1'b0;
            if (f_out_v && sync_locked) begin
                if (warm_pkts < 4'd11) begin
                    if (deint_pos == 8'd203) begin
                        deint_pos <= 8'd0;
                        warm_pkts <= warm_pkts + 4'd1;
                    end else begin
                        deint_pos <= deint_pos + 8'd1;
                    end
                end else if (!sf_synced) begin
                    if (deint_pos == 8'd0) begin
                        if (deint_byte == 8'hB8) begin
                            sf_synced  <= 1'b1;
                            sf_idx     <= 3'd0;
                            out_valid  <= 1'b1;
                            out_byte   <= deint_byte;
                            out_pos    <= 8'd0;
                            out_sf_idx <= 3'd0;
                        end else begin
                            if (sf_miss_pkts >= 5'd16) begin
                                sf_lost_pulse <= 1'b1;
                            end else begin
                                sf_miss_pkts <= sf_miss_pkts + 5'd1;
                            end
                        end
                    end
                    deint_pos <= (deint_pos == 8'd203) ? 8'd0 : (deint_pos + 8'd1);
                end else begin
                    out_valid  <= 1'b1;
                    out_byte   <= deint_byte;
                    out_pos    <= deint_pos;
                    out_sf_idx <= sf_idx;
                    if (deint_pos == 8'd203) begin
                        deint_pos <= 8'd0;
                        sf_idx    <= sf_idx + 3'd1;
                    end else begin
                        deint_pos <= deint_pos + 8'd1;
                    end
                end
            end
        end
    end

endmodule
