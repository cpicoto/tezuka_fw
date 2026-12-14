`timescale 1ns / 1ps

// ============================================================================
// Top-Level DVB-T 2K QPSK RX PL Core (Tezuka Inline Slot Compatible)
// ============================================================================
// Drops directly into the Tezuka RX Channel-0 inline slot between
// mux_decim_{i,q} and cs12_8mux_chan0 / util_ad9361_adc_pack:
//   - enable == 0 (bypass): passes raw 16-bit I/Q untouched for iio_readdev
//   - enable == 1, hw_fec_en == 0 (legacy soft-bit RX):
//       gi_sync -> [external Xilinx 2K xfft IP] -> pilot_eq ->
//       sym_deinterleaver -> packed 32-bit 8-bit soft bits {Y1, X1, Y0, X0}
//   - enable == 1, hw_fec_en == 1 (Phase 2 full hardware FEC RX):
//       ... -> sym_deinterleaver -> dvbt_rx_fec (Depunc + K=7 Viterbi +
//       0x47/0xB8 Sync + Forney I=12,M=17 + RS(204,188) + PRBS) ->
//       packed 32-bit 188-byte MPEG-TS stream (47 words/pkt, {B3,B2,B1,B0})
//   - enable == 1, t2_mode == 1 (ENABLE_T2 != 0; docs/t2_rx_front_end.md): DVB-T2 front end.
//       The decimator, gi_sync (in its T2 frame mode) and the external FFT are the same
//       instances as in DVB-T; dvbt2_p1_detect and dvbt2_eq are added:
//       decim3 -> dvbt2_p1_detect + gi_sync -> [xfft] -> dvbt2_eq -> symbol records
//       (app/dvbt/src/dvbt2_rxword.h). pilot_eq, the de-interleaver and the HW FEC are
//       held in reset meanwhile, and the T2 blocks are held in reset in DVB-T.
//       Whoever changes t2_mode must reset this core (and the FFT) around the change:
//       dvbt_rx_axi.v does.
// ============================================================================

module dvbt_rx_core #(
    parameter integer ENABLE_HW_FEC = 1,
    parameter integer FFT_IN_BITREV = 0,
    parameter integer ENABLE_T2     = 1     // 0 = build without the DVB-T2 front end (t2_mode ignored)
) (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        fec_clk,      // HW FEC decoder clock (see dvbt_rx_fec.v)
    input  wire        fec_clk_ok,   // fec_clk running (MMCM locked)

    // Control inputs (from AXI-Lite control register)
    input  wire        enable,       // 0 = raw IQ bypass, 1 = DVB-T RX
    input  wire [1:0]  gi_sel,       // 00=1/32, 01=1/16, 10=1/8, 11=1/4
    input  wire        decim3_en,    // 0 = 1x (6 MHz @ 6.857M), 1 = 3x FIR (2 MHz @ 2.286M)
    input  wire [1:0]  sp_smooth,    // pilot channel-estimate smoothing: 0=off, 1/2/3 = 3/5/7 taps
    input  wire        hw_fec_en,    // 0 = soft-bit DMA, 1 = HW FEC 188B MPEG-TS DMA
    input  wire [2:0]  fec_code,     // 0..4 = Rate 1/2, 2/3, 3/4, 5/6, 7/8
    input  wire        fec_auto,     // 1 = auto-search all code rates while unlocked
    input  wire [1:0]  constel,      // 0 = QPSK, 1 = 16-QAM, 2 = 64-QAM (3 = QPSK); HW FEC only for QAM
    input  wire        t2_mode,      // 1 = DVB-T2 front end (symbol records to the DMA)
    input  wire signed [7:0] t2_icfo,   // T2: whole carriers of frequency offset to take out
    input  wire [9:0]  t2_p1_thr,    // T2: P1 detection threshold (256)

    // Baseband RX IQ input (from mux_decim_{i,q})
    input  wire        in_valid,
    input  wire signed [15:0] in_i,
    input  wire signed [15:0] in_q,

    // Output to util_ad9361_adc_pack -> axi_ad9361_adc_dma
    // Bypass: raw 16-bit I/Q; Soft-bit: {Y1,X1,Y0,X0}; HW FEC: {B3,B2,B1,B0} TS
    output wire        out_valid,
    output wire [15:0] out_i,
    output wire [15:0] out_q,

    // External 2K FFT AXI4-Stream interface (connects to Xilinx xfft v9.1 IP)
    output wire        m_axis_fft_tvalid,
    output wire [31:0] m_axis_fft_tdata,
    output wire        m_axis_fft_tlast,

    input  wire        s_axis_fft_tvalid,
    input  wire [31:0] s_axis_fft_tdata,
    input  wire        s_axis_fft_tlast,

    // Status / telemetry (to AXI-Lite status registers)
    output wire        gi_locked,
    output wire        eq_locked,
    output wire signed [31:0] cfo_phase_inc,
    output wire signed [6:0]  icfo_shift,
    output wire [1:0]  l_mod4,
    output wire [4:0]  agc_shift,
    output wire [31:0] corr_peak_mag,
    output wire [31:0] sym_count,
    // MER telemetry from pilot_eq (see the MER block there)
    output wire [31:0] mer_sum_zz,
    output wire [31:0] mer_sum_zh,
    output wire [31:0] mer_sum_hh,
    output wire [15:0] mer_count,
    // TPS telemetry from pilot_eq (see the TPS block there)
    output wire [67:0] tps_bits,
    output wire [6:0]  tps_weak,
    output wire [15:0] tps_count,

    // Hardware FEC status / telemetry
    output wire        ts_locked,
    output wire [2:0]  active_fec_code,
    output wire [2:0]  active_punc_phase,
    output wire        fec_fifo_overflow,
    output wire [31:0] ts_ok_pkts,
    output wire [31:0] ts_bad_pkts,
    output wire [31:0] ts_rs_fixes,

    // DVB-T2 front end status (all 0 in DVB-T and without ENABLE_T2)
    output wire        t2_frame_sync,   // a P1 was found while gi_locked: symbols are numbered
    output wire [15:0] t2_p1_count,     // P1 symbols detected
    output wire [31:0] t2_p1_peak,      // P1 correlation at the last one, in units of mean power / 256
    output wire [31:0] t2_rec_count,    // records sent
    output wire [15:0] t2_drop_count    // FFT frames not turned into a record
);

    wire        core_rst_n = rst_n & enable;
    // T2 selected and built. The DVB-T blocks behind the FFT run only without it and the T2
    // blocks only with it; with ENABLE_T2 = 0 this is the constant 0 and nothing changes.
    wire        t2_on      = (ENABLE_T2 != 0) ? t2_mode : 1'b0;
    wire        dvbt_rst_n = core_rst_n & ~t2_on;
    wire        t2_rst_n   = core_rst_n & t2_on;

    // Optional inline 41-tap symmetric 3x FIR decimator (6.857 -> 2.286 MSPS)
    wire        gi_in_valid;
    wire signed [15:0] gi_in_i;
    wire signed [15:0] gi_in_q;

    decim3_fir u_decim3_fir (
        .clk       (clk),
        .rst_n     (core_rst_n),
        .decim3_en (decim3_en),
        .in_valid  (in_valid),
        .in_i      (in_i),
        .in_q      (in_q),
        .out_valid (gi_in_valid),
        .out_i     (gi_in_i),
        .out_q     (gi_in_q)
    );

    // DVB-T2: P1 symbol detector (start of a T2 frame) on the same samples as gi_sync, and the
    // equalizer on the same FFT output as pilot_eq
    wire        p1_hold, p1_strobe;
    wire        gi_sym_start;
    wire [11:0] gi_sym_tag;
    wire        gi_t2_fsync;
    wire        t2_eq_valid;
    wire [31:0] t2_eq_data;

    generate
        if (ENABLE_T2 != 0) begin : gen_t2
            dvbt2_p1_detect u_p1 (
                .clk       (clk),
                .rst_n     (t2_rst_n),
                .in_valid  (gi_in_valid),
                .in_i      (gi_in_i),
                .in_q      (gi_in_q),
                .thr       (t2_p1_thr),
                .p1_hold   (p1_hold),
                .p1_strobe (p1_strobe),
                .p1_peak   (t2_p1_peak),
                .p1_count  (t2_p1_count)
            );

            // Channel estimate from the P2 pilots, division by it, symbol records
            dvbt2_eq #(
                .FFT_IN_BITREV (FFT_IN_BITREV)
            ) u_t2_eq (
                .clk           (clk),
                .rst_n         (t2_rst_n),
                .gi_locked     (gi_locked),
                .sym_start     (gi_sym_start),
                .sym_tag       (gi_sym_tag),
                .s_axis_tvalid (s_axis_fft_tvalid),
                .s_axis_tdata  (s_axis_fft_tdata),
                .s_axis_tlast  (s_axis_fft_tlast),
                .out_valid     (t2_eq_valid),
                .out_data      (t2_eq_data),
                .rec_count     (t2_rec_count),
                .drop_count    (t2_drop_count)
            );
            assign t2_frame_sync = gi_t2_fsync & t2_on;
        end else begin : gen_no_t2
            /* verilator lint_off UNUSEDSIGNAL */
            wire unused_t2 = t2_mode ^ (^t2_icfo) ^ (^t2_p1_thr) ^ gi_sym_start ^ (^gi_sym_tag) ^
                             gi_t2_fsync ^ t2_rst_n;
            /* verilator lint_on UNUSEDSIGNAL */
            assign p1_hold       = 1'b0;
            assign p1_strobe     = 1'b0;
            assign t2_eq_valid   = 1'b0;
            assign t2_eq_data    = 32'd0;
            assign t2_frame_sync = 1'b0;
            assign t2_p1_count   = 16'd0;
            assign t2_p1_peak    = 32'd0;
            assign t2_rec_count  = 32'd0;
            assign t2_drop_count = 16'd0;
        end
    endgenerate

    // Block 1: GI Sync & Fractional CFO Corrector (DVB-T, and DVB-T2 in its T2 frame mode)
    gi_sync #(
        .N_FFT(2048)
    ) u_gi_sync (
        .clk           (clk),
        .rst_n         (core_rst_n),
        .gi_sel        (gi_sel),
        .in_valid      (gi_in_valid),
        .in_i          (gi_in_i),
        .in_q          (gi_in_q),
        // DVB-T2 frame mode: off in DVB-T, where the block is the DVB-T one bit for bit
        .t2_mode       (t2_on),
        .t2_icfo       (t2_icfo),
        .p1_hold       (p1_hold),
        .p1_jump       (p1_strobe),
        .sym_tag       (gi_sym_tag),
        .t2_fsync      (gi_t2_fsync),
        .m_axis_tvalid (m_axis_fft_tvalid),
        .m_axis_tdata  (m_axis_fft_tdata),
        .m_axis_tlast  (m_axis_fft_tlast),
        .sym_start     (gi_sym_start),
        .locked        (gi_locked),
        .cfo_phase_inc (cfo_phase_inc),
        .corr_peak_mag (corr_peak_mag),
        .sym_count     (sym_count)
    );

    // Block 3: Integer CFO Finder + Scattered/Continual Pilot QPSK Equalizer
    wire        eq_valid;
    wire signed [7:0] eq_re;
    wire signed [7:0] eq_im;
    wire [47:0] eq_llr;
    wire [10:0] eq_q;
    wire        eq_sym_odd;
    wire        eq_last;

    pilot_eq #(
        .FFT_IN_BITREV (FFT_IN_BITREV)
    ) u_pilot_eq (
        .clk           (clk),
        .rst_n         (dvbt_rst_n),
        .gi_locked     (gi_locked),
        .sp_smooth     (sp_smooth),
        .constel       (constel),
        .llr_hi_rate   (fec_code >= 3'd2),
        .s_axis_tvalid (s_axis_fft_tvalid),
        .s_axis_tdata  (s_axis_fft_tdata),
        .s_axis_tlast  (s_axis_fft_tlast),
        .out_valid     (eq_valid),
        .out_re        (eq_re),
        .out_im        (eq_im),
        .out_llr       (eq_llr),
        .out_q         (eq_q),
        .out_sym_odd   (eq_sym_odd),
        .out_last      (eq_last),
        .eq_locked     (eq_locked),
        .icfo_shift    (icfo_shift),
        .l_mod4_out    (l_mod4),
        .agc_shift_out (agc_shift),
        .mer_sum_zz    (mer_sum_zz),
        .mer_sum_zh    (mer_sum_zh),
        .mer_sum_hh    (mer_sum_hh),
        .mer_count     (mer_count),
        .tps_bits      (tps_bits),
        .tps_weak      (tps_weak),
        .tps_count     (tps_count)
    );

    // Block 4: 2K Symbol + Bit De-interleaver + Demux (QPSK/16-QAM/64-QAM) + 32-bit DMA Packer
    wire        soft_out_valid;
    wire [15:0] soft_out_i;
    wire [15:0] soft_out_q;
    wire        grp_valid;
    wire [47:0] grp_llr;
    /* verilator lint_off UNUSEDSIGNAL */
    wire [1:0]  grp_constel;
    wire [15:0] unused_eq_soft = {eq_re, eq_im};   // the QPSK soft bits are also in eq_llr
    /* verilator lint_on UNUSEDSIGNAL */

    sym_deinterleaver u_sym_deinterleaver (
        .clk         (clk),
        .rst_n       (dvbt_rst_n),
        .constel     (constel),
        .in_valid    (eq_valid),
        .in_llr      (eq_llr),
        .in_q        (eq_q),
        .in_sym_odd  (eq_sym_odd),
        .in_last     (eq_last),
        .out_valid   (soft_out_valid),
        .out_i       (soft_out_i),
        .out_q       (soft_out_q),
        .grp_valid   (grp_valid),
        .grp_llr     (grp_llr),
        .grp_constel (grp_constel)
    );

    // Block 5: Optional Phase 2 Full Hardware RX FEC (Depunc -> Viterbi -> Sync/Forney -> RS204 -> PRBS)
    wire        fec_out_valid;
    wire [15:0] fec_out_i;
    wire [15:0] fec_out_q;
    wire        use_hw_fec;

    generate
        if (ENABLE_HW_FEC != 0) begin : gen_hw_fec
            assign use_hw_fec = hw_fec_en;
            dvbt_rx_fec u_dvbt_rx_fec (
                .clk               (clk),
                .rst_n             (dvbt_rst_n & hw_fec_en),
                .fec_clk           (fec_clk),
                .fec_clk_ok        (fec_clk_ok),
                .fec_code_cfg      (fec_code),
                .fec_auto          (fec_auto),
                .constel           (constel),
                .in_valid          (grp_valid),
                .in_grp            (grp_llr),
                .out_valid         (fec_out_valid),
                .out_i             (fec_out_i),
                .out_q             (fec_out_q),
                .ts_locked         (ts_locked),
                .active_fec_code   (active_fec_code),
                .active_punc_phase (active_punc_phase),
                .fifo_overflow     (fec_fifo_overflow),
                .ts_ok_pkts        (ts_ok_pkts),
                .ts_bad_pkts       (ts_bad_pkts),
                .ts_rs_fixes       (ts_rs_fixes)
            );
        end else begin : gen_no_hw_fec
            /* verilator lint_off UNUSEDSIGNAL */
            wire unused_fec_cfg = hw_fec_en ^ (^fec_code) ^ fec_auto ^ grp_valid ^ (^grp_llr) ^
                                  fec_clk ^ fec_clk_ok;
            /* verilator lint_on UNUSEDSIGNAL */
            assign use_hw_fec        = 1'b0;
            assign fec_out_valid     = 1'b0;
            assign fec_out_i         = 16'd0;
            assign fec_out_q         = 16'd0;
            assign ts_locked         = 1'b0;
            assign active_fec_code   = 3'd0;
            assign active_punc_phase = 3'd0;
            assign fec_fifo_overflow = 1'b0;
            assign ts_ok_pkts        = 32'd0;
            assign ts_bad_pkts       = 32'd0;
            assign ts_rs_fixes       = 32'd0;
        end
    endgenerate

    wire        dvbt_out_valid = use_hw_fec ? fec_out_valid : soft_out_valid;
    wire [15:0] dvbt_out_i     = use_hw_fec ? fec_out_i     : soft_out_i;
    wire [15:0] dvbt_out_q     = use_hw_fec ? fec_out_q     : soft_out_q;

    // DVB-T2: the symbol records take the place of the DVB-T output
    wire        rx_out_valid = t2_on ? t2_eq_valid       : dvbt_out_valid;
    wire [15:0] rx_out_i     = t2_on ? t2_eq_data[15:0]  : dvbt_out_i;
    wire [15:0] rx_out_q     = t2_on ? t2_eq_data[31:16] : dvbt_out_q;

    // Bypass mux: enable=0 -> raw IQ; enable=1 -> soft bits, HW-decoded 188B TS or T2 records
    assign out_valid = enable ? rx_out_valid : in_valid;
    assign out_i     = enable ? rx_out_i     : in_i;
    assign out_q     = enable ? rx_out_q     : in_q;

endmodule
