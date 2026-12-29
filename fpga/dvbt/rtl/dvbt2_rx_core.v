`timescale 1ns / 1ps

// ============================================================================
// DVB-T2 2K SISO receive front end (docs/t2_rx_front_end.md)
// ============================================================================
// Baseband samples of a T2-Base signal in, one record of equalized carriers
// per OFDM symbol out (app/dvbt/src/dvbt2_rxword.h); the software back end
// (app/dvbt/src/dvbt2_rx.h) does L1, de-interleaving, LDPC and BCH.
//
//   decim3_fir        as in the DVB-T receiver (2 MHz: 3x decimation)
//   dvbt2_p1_detect   P1 symbol: start of a T2 frame
//   gi_sync           guard interval correlation, symbol timing, fractional
//                     frequency offset, in its T2 frame mode: steps over the
//                     P1 symbol and numbers the symbols of the frame
//   [2K FFT]          external, the same xfft as the DVB-T receiver
//   dvbt2_eq          channel estimate from the P2 pilots, division by it,
//                     records (the per-symbol correction from the other
//                     pilots is software: dvbt2_rxword_equalize)
//
// Same ports towards the sample stream, the FFT and the DMA as dvbt_rx_core.v.
// This module is the front end alone, for the bench sim/tb_t2_rx_core.cpp. In
// the receiver the same blocks are inside dvbt_rx_core.v (ENABLE_T2, t2_mode;
// registers in dvbt_rx_axi.v), where the decimator, gi_sync and the FFT are
// shared with DVB-T: a change here must be made there too.
// ============================================================================

module dvbt2_rx_core #(
    parameter integer FFT_IN_BITREV = 0
) (
    input  wire        clk,
    input  wire        rst_n,

    input  wire        enable,       // 0 = raw IQ bypass, 1 = T2 front end
    input  wire [1:0]  gi_sel,       // 00=1/32, 01=1/16, 10=1/8, 11=1/4
    input  wire        decim3_en,    // 0 = 1x, 1 = 3x FIR decimator
    input  wire signed [7:0] icfo,   // whole carriers of frequency offset to take out (software finds them)
    input  wire [9:0]  p1_thr,       // P1 detection threshold (256)

    input  wire        in_valid,
    input  wire signed [15:0] in_i,
    input  wire signed [15:0] in_q,

    // to the DMA: records of 32-bit words, {out_q, out_i}
    output wire        out_valid,
    output wire [15:0] out_i,
    output wire [15:0] out_q,

    // external 2K FFT
    output wire        m_axis_fft_tvalid,
    output wire [31:0] m_axis_fft_tdata,
    output wire        m_axis_fft_tlast,
    input  wire        s_axis_fft_tvalid,
    input  wire [31:0] s_axis_fft_tdata,
    input  wire        s_axis_fft_tlast,

    // status
    output wire        gi_locked,
    output wire        frame_sync,   // a P1 was found while gi_locked: symbols are numbered
    output wire signed [31:0] cfo_phase_inc,
    output wire [31:0] corr_peak_mag,
    output wire [31:0] sym_count,    // FFT windows sent
    output wire [15:0] p1_count,     // P1 symbols detected
    output wire [31:0] p1_peak,      // P1 correlation at the last one, in units of mean power / 256
    output wire [31:0] rec_count,    // records sent
    output wire [15:0] drop_count    // FFT frames not turned into a record
);

    wire core_rst_n = rst_n & enable;

    wire        s_valid;
    wire signed [15:0] s_i, s_q;
    decim3_fir u_decim3_fir (
        .clk       (clk),
        .rst_n     (core_rst_n),
        .decim3_en (decim3_en),
        .in_valid  (in_valid),
        .in_i      (in_i),
        .in_q      (in_q),
        .out_valid (s_valid),
        .out_i     (s_i),
        .out_q     (s_q)
    );

    wire p1_hold, p1_strobe;
    dvbt2_p1_detect u_p1 (
        .clk       (clk),
        .rst_n     (core_rst_n),
        .in_valid  (s_valid),
        .in_i      (s_i),
        .in_q      (s_q),
        .thr       (p1_thr),
        .p1_hold   (p1_hold),
        .p1_strobe (p1_strobe),
        .p1_peak   (p1_peak),
        .p1_count  (p1_count)
    );

    wire        sym_start;
    wire [11:0] sym_tag;
    gi_sync #(
        .N_FFT(2048)
    ) u_gi_sync (
        .clk           (clk),
        .rst_n         (core_rst_n),
        .gi_sel        (gi_sel),
        .in_valid      (s_valid),
        .in_i          (s_i),
        .in_q          (s_q),
        .t2_mode       (1'b1),
        .t2_icfo       (icfo),
        .cfo_avg       (2'd0),
        .p1_hold       (p1_hold),
        .p1_jump       (p1_strobe),
        .sym_tag       (sym_tag),
        .t2_fsync      (frame_sync),
        .m_axis_tvalid (m_axis_fft_tvalid),
        .m_axis_tdata  (m_axis_fft_tdata),
        .m_axis_tlast  (m_axis_fft_tlast),
        .sym_start     (sym_start),
        .locked        (gi_locked),
        .cfo_phase_inc (cfo_phase_inc),
        .corr_peak_mag (corr_peak_mag),
        .sym_count     (sym_count)
    );

    wire        eq_valid;
    wire [31:0] eq_data;
    dvbt2_eq #(
        .FFT_IN_BITREV (FFT_IN_BITREV)
    ) u_eq (
        .clk           (clk),
        .rst_n         (core_rst_n),
        .gi_locked     (gi_locked),
        .sym_start     (sym_start),
        .sym_tag       (sym_tag),
        .s_axis_tvalid (s_axis_fft_tvalid),
        .s_axis_tdata  (s_axis_fft_tdata),
        .s_axis_tlast  (s_axis_fft_tlast),
        .out_valid     (eq_valid),
        .out_data      (eq_data),
        .rec_count     (rec_count),
        .drop_count    (drop_count)
    );

    assign out_valid = enable ? eq_valid : in_valid;
    assign out_i     = enable ? eq_data[15:0]  : in_i;
    assign out_q     = enable ? eq_data[31:16] : in_q;

endmodule
