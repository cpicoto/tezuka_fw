`timescale 1ns / 1ps

// ============================================================================
// DVB-T2 receive back end: records out of the LDPC decoder
// (docs/t2_rx_back_end.md 4.5)
// ============================================================================
// Decoder clock domain. Packs what dvbt2_ldpc_dec delivers for a FEC block
// (status, then the kLdpc information bits as bytes) into a record of 32-bit
// words, and the end of a T2 frame into another, for the FIFO to the output
// stream. Bit 32 of a word marks the last word of a record.
//
//   FEC block  word 0  [31:20] 0xD2B, [19:18] 1, [17] all parity checks passed,
//                      [16] cells of the block may have been overwritten,
//                      [15:10] iterations, [9:0] block in the frame
//              word 1  [31:24] frame, [18:16] PLP_COD, [15:14] PLP_MOD, [13:0] kLdpc
//              then    kLdpc / 8 bytes (the BCH codeword: first bit in bit 7 of
//                      the first byte), four to a word, first byte in bits 7:0,
//                      the last word filled with zeros
//   frame end  word 0  [31:20] 0xD2B, [19:18] 2, [17] the frame was broken, [7:0] frame
//              word 1  noise sum, bits 31:0 (sum over the pilots of the data
//                      symbols of |error|^2, unit 1/512 of the cell amplitude)
//              word 2  [31:30] noise sum, bits 33:32, [19:0] pilots in the sum
// A frame end leaves after the blocks of its frame.
// ============================================================================

module dvbt2_be_out (
    input  wire        clk,
    input  wire        rst_n,

    input  wire [1:0]  cfg_mod,
    input  wire [2:0]  cfg_cod,

    // a block went to the decoder
    input  wire        blk_done,
    input  wire [7:0]  b_frame,
    input  wire [9:0]  b_blk,
    input  wire        b_ovr,

    // decoder
    input  wire        st_valid,
    input  wire [5:0]  st_iters,
    input  wire        st_ok,
    input  wire        dec_valid,
    output wire        dec_ready,
    input  wire [7:0]  dec_data,
    input  wire        dec_last,

    // frame end
    input  wire        fe_valid,
    output reg         fe_ready,
    input  wire        fe_abort,
    input  wire [7:0]  fe_frame,
    input  wire [19:0] fe_pilots,
    input  wire [33:0] fe_noise,

    // FIFO
    output wire        w_en,
    output wire [32:0] w_data,
    input  wire        w_full
);

    function [13:0] f_k; input [2:0] c; begin
        case (c) 3'd0: f_k = 14'd7200; 3'd1: f_k = 14'd9720; 3'd2: f_k = 14'd10800; 3'd3: f_k = 14'd11880; 3'd4: f_k = 14'd12600; default: f_k = 14'd13320; endcase
    end endfunction

    // blocks with the decoder, oldest first
    reg  [18:0] inf [0:3];
    reg  [2:0]  inf_wp, inf_rp;
    wire        inf_none = (inf_wp == inf_rp);
    wire [18:0] inf_head = inf[inf_rp[1:0]];

    localparam [2:0] O_IDLE = 3'd0, O_H0 = 3'd1, O_H1 = 3'd2, O_B = 3'd3, O_F0 = 3'd4, O_F1 = 3'd5, O_F2 = 3'd6;
    reg  [2:0]  ost;
    reg  [5:0]  h_iters;
    reg         h_ok;
    reg  [18:0] h_inf;
    reg         pw_v;
    reg  [32:0] pw_d;
    reg  [23:0] acc;
    reg  [1:0]  nacc;
    assign w_en   = pw_v;
    assign w_data = pw_d;
    wire   pw_free = !pw_v || !w_full;
    assign dec_ready = (ost == O_B) && pw_free;

    always @(posedge clk) begin
        fe_ready <= 1'b0;
        if (pw_v && !w_full) pw_v <= 1'b0;
        if (!rst_n) begin
            inf_wp <= 3'd0; inf_rp <= 3'd0; ost <= O_IDLE; pw_v <= 1'b0; nacc <= 2'd0; acc <= 24'd0;
            h_iters <= 6'd0; h_ok <= 1'b0; h_inf <= 19'd0;
        end else begin
            if (blk_done) begin inf[inf_wp[1:0]] <= {b_ovr, b_frame, b_blk}; inf_wp <= inf_wp + 3'd1; end
            case (ost)
            O_IDLE: if (st_valid) begin
                h_iters <= st_iters; h_ok <= st_ok; h_inf <= inf_head; inf_rp <= inf_rp + 3'd1;
                ost <= O_H0;
            end else if (fe_valid && !fe_ready && inf_none && !blk_done) ost <= O_F0;
            O_H0: if (pw_free) begin
                pw_v <= 1'b1; pw_d <= {1'b0, 12'hD2B, 2'd1, h_ok, h_inf[18], h_iters, h_inf[9:0]};
                ost <= O_H1;
            end
            O_H1: if (pw_free) begin
                pw_v <= 1'b1; pw_d <= {1'b0, h_inf[17:10], 5'd0, cfg_cod, cfg_mod, f_k(cfg_cod)};
                nacc <= 2'd0; acc <= 24'd0;
                ost <= O_B;
            end
            O_B: if (dec_valid && dec_ready) begin
                if ((nacc == 2'd3) || dec_last) begin
                    pw_v <= 1'b1;
                    case (nacc)
                    2'd0: pw_d <= {dec_last, 24'd0, dec_data};
                    2'd1: pw_d <= {dec_last, 16'd0, dec_data, acc[7:0]};
                    2'd2: pw_d <= {dec_last, 8'd0, dec_data, acc[15:0]};
                    default: pw_d <= {dec_last, dec_data, acc};
                    endcase
                    nacc <= 2'd0;
                end else begin
                    case (nacc)
                    2'd0: acc[7:0] <= dec_data;
                    2'd1: acc[15:8] <= dec_data;
                    default: acc[23:16] <= dec_data;
                    endcase
                    nacc <= nacc + 2'd1;
                end
                if (dec_last) ost <= O_IDLE;
            end
            O_F0: if (pw_free) begin
                pw_v <= 1'b1; pw_d <= {1'b0, 12'hD2B, 2'd2, fe_abort, 9'd0, fe_frame};
                ost <= O_F1;
            end
            O_F1: if (pw_free) begin
                pw_v <= 1'b1; pw_d <= {1'b0, fe_noise[31:0]};
                ost <= O_F2;
            end
            O_F2: if (pw_free) begin
                pw_v <= 1'b1; pw_d <= {1'b1, fe_noise[33:32], 10'd0, fe_pilots};
                fe_ready <= 1'b1;
                ost <= O_IDLE;
            end
            default: ost <= O_IDLE;
            endcase
        end
    end

endmodule
