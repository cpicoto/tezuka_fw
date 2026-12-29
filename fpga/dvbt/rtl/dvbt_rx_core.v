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
//   - the same with be_enable == 1 (ENABLE_T2_BE != 0; docs/t2_rx_back_end.md): the hardware
//       back end dvbt2_rx_be (per-symbol correction, de-interleavers, demapper, LDPC decoder on
//       dclk) takes the records of dvbt2_eq and the DMA carries its stream instead: the P2
//       records passed on, FEC block records, frame records. The sequencer here arms it, and
//       changes the stream over only between records (section 8 of the note).
// ============================================================================

module dvbt_rx_core #(
    parameter integer ENABLE_HW_FEC = 1,
    parameter integer FFT_IN_BITREV = 0,
    parameter integer ENABLE_T2     = 1,    // 0 = build without the DVB-T2 front end (t2_mode ignored)
    parameter integer ENABLE_T2_BE  = 0     // 1 = with the DVB-T2 hardware back end (needs ENABLE_T2)
) (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        fec_clk,      // HW FEC decoder clock (see dvbt_rx_fec.v)
    input  wire        fec_clk_ok,   // fec_clk running (MMCM locked)
    input  wire        dclk,         // T2 back end: decoder clock (100 MHz), asynchronous to clk

    // Control inputs (from AXI-Lite control register)
    input  wire        enable,       // 0 = raw IQ bypass, 1 = DVB-T RX
    input  wire [1:0]  gi_sel,       // 00=1/32, 01=1/16, 10=1/8, 11=1/4
    input  wire        decim3_en,    // 0 = 1x (6 MHz @ 6.857M), 1 = 3x FIR (2 MHz @ 2.286M)
    input  wire [5:0]  cic_ratio_m1, // narrow channels: CIC decimator by this + 1 in front of the 3x FIR, 0 = none
    input  wire [4:0]  cic_shift,    // its output shift (see cic_decim.v)
    input  wire [1:0]  sp_smooth,    // pilot channel-estimate smoothing: 0=off, 1/2/3 = 3/5/7 taps
    input  wire        hw_fec_en,    // 0 = soft-bit DMA, 1 = HW FEC 188B MPEG-TS DMA
    input  wire [2:0]  fec_code,     // 0..4 = Rate 1/2, 2/3, 3/4, 5/6, 7/8
    input  wire        fec_auto,     // 1 = auto-search all code rates while unlocked
    input  wire [1:0]  constel,      // 0 = QPSK, 1 = 16-QAM, 2 = 64-QAM (3 = QPSK); HW FEC only for QAM
    input  wire        t2_mode,      // 1 = DVB-T2 front end (symbol records to the DMA)
    input  wire [1:0]  cfo_avg,      // averaging of the frequency estimate, see gi_sync.v
    input  wire signed [7:0] t2_icfo,   // T2: whole carriers of frequency offset to take out
    input  wire [9:0]  t2_p1_thr,    // T2: P1 detection threshold (256)
    input  wire        t2_p1_gate,   // T2: refuse P1 detections at the wrong time (dvbt2_p1_gate.v)
    // T2 hardware back end: what software asks for (the cfg_* inputs of dvbt2_rx_be). They may
    // change at any time: the sequencer below takes the back end down, applies them and arms it again.
    input  wire        be_enable,
    input  wire        be_p2_fwd,
    input  wire [2:0]  be_ppi,
    input  wire [11:0] be_data_symbols,
    input  wire        be_fc,
    input  wire [10:0] be_l1post_cells,
    input  wire [1:0]  be_mod,
    input  wire [2:0]  be_cod,
    input  wire [20:0] be_plp_cells,
    input  wire        be_ti,
    input  wire [5:0]  be_max_iter,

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
    output wire [15:0] t2_p1_refused,   // P1 detections not used (t2_p1_gate)
    output wire [15:0] t2_drop_count,   // FFT frames not turned into a record

    // DVB-T2 hardware back end status (all 0 without ENABLE_T2_BE)
    output wire        be_active,       // the DMA carries the back end's stream
    output wire        be_armed,        // the back end is enabled with the configuration asked for
    output wire        be_map_overflow, // since it was armed: words lost on the way to dclk
    output wire        be_overrun,      // since it was armed: FEC blocks overwritten in the cell memory
    output wire signed [19:0] be_theta, // slope of the last symbol, 2^-24 turn per carrier
    output wire [15:0] be_gain,
    output wire [15:0] be_aborts,       // frames broken
    output wire [15:0] be_p2_dropped,   // P2 records not passed on
    output wire [15:0] be_blocks,       // since it was armed: FEC block records sent to the DMA
    output wire [15:0] be_frames        // since it was armed: frame records sent to the DMA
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

    // CIC decimator for the narrow channels (62.5 to 667 kHz), by cic_ratio_m1 + 1
    wire        cic_valid;
    wire signed [15:0] cic_i;
    wire signed [15:0] cic_q;

    cic_decim u_cic_decim (
        .clk       (clk),
        .rst_n     (core_rst_n),
        .ratio_m1  (cic_ratio_m1),
        .shift     (cic_shift),
        .in_valid  (in_valid),
        .in_i      (in_i),
        .in_q      (in_q),
        .out_valid (cic_valid),
        .out_i     (cic_i),
        .out_q     (cic_q)
    );

    decim3_fir u_decim3_fir (
        .clk       (clk),
        .rst_n     (core_rst_n),
        .decim3_en (decim3_en),
        .in_valid  (cic_valid),
        .in_i      (cic_i),
        .in_q      (cic_q),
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
            wire p1_hold_raw, p1_strobe_raw;
            dvbt2_p1_detect u_p1 (
                .clk       (clk),
                .rst_n     (t2_rst_n),
                .in_valid  (gi_in_valid),
                .in_i      (gi_in_i),
                .in_q      (gi_in_q),
                .thr       (t2_p1_thr),
                .p1_hold   (p1_hold_raw),
                .p1_strobe (p1_strobe_raw),
                .p1_peak   (t2_p1_peak),
                .p1_count  (t2_p1_count)
            );
            /* verilator lint_off PINCONNECTEMPTY */
            dvbt2_p1_gate u_p1_gate (
                .clk        (clk),
                .rst_n      (t2_rst_n),
                .in_valid   (gi_in_valid),
                .enable     (t2_p1_gate),
                .hold_in    (p1_hold_raw),
                .strobe_in  (p1_strobe_raw),
                .hold_out   (p1_hold),
                .strobe_out (p1_strobe),
                .armed      (),
                .refused    (t2_p1_refused)
            );
            /* verilator lint_on PINCONNECTEMPTY */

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
            wire unused_t2 = t2_mode ^ (^t2_icfo) ^ (^t2_p1_thr) ^ t2_p1_gate ^ gi_sym_start ^ (^gi_sym_tag) ^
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
            assign t2_p1_refused = 16'd0;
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
        .cfo_avg       (cfo_avg),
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

    // DVB-T2 hardware back end (docs/t2_rx_back_end.md, section 8) behind the word stream of
    // dvbt2_eq. t2_out_* is what goes to the DMA in T2 mode: the symbol records, or the back
    // end's stream while be_active.
    wire        t2_out_valid;
    wire [31:0] t2_out_data;

    generate
        if (ENABLE_T2 != 0 && ENABLE_T2_BE != 0) begin : gen_t2_be
            // ---- reset of the decoder clock side: t2_rst_n registered, then two flip-flops on dclk
            reg be_rst_q;
            (* ASYNC_REG = "TRUE" *) reg be_drst_s1;
            (* ASYNC_REG = "TRUE" *) reg be_drst_s2;
            always @(posedge clk)  be_rst_q <= t2_rst_n;
            always @(posedge dclk) begin be_drst_s1 <= be_rst_q; be_drst_s2 <= be_drst_s1; end

            // ---- the back end; its output is taken at once (the DMA port has no back pressure)
            reg         be_en;                 // its enable
            reg  [59:0] be_cfg;                // the configuration it runs with (static while be_en)
            wire        bo_valid, bo_last, bo_map_ovf, bo_overrun_d;
            wire [31:0] bo_data;
            dvbt2_rx_be u_t2_be (
                .clk              (clk),
                .rst_n            (t2_rst_n),
                .dclk             (dclk),
                .drst_n           (be_drst_s2),
                .enable           (be_en),
                .cfg_p2_fwd       (be_p2_fwd),
                .cfg_ppi          (be_cfg[2:0]),
                .cfg_data_symbols (be_cfg[14:3]),
                .cfg_fc           (be_cfg[15]),
                .cfg_l1post_cells (be_cfg[26:16]),
                .cfg_mod          (be_cfg[28:27]),
                .cfg_cod          (be_cfg[31:29]),
                .cfg_plp_cells    (be_cfg[52:32]),
                .cfg_ti           (be_cfg[53]),
                .cfg_max_iter     (be_cfg[59:54]),
                .in_valid         (t2_eq_valid),
                .in_data          (t2_eq_data),
                .out_valid        (bo_valid),
                .out_ready        (1'b1),
                .out_data         (bo_data),
                .out_last         (bo_last),
                .st_theta         (be_theta),
                .st_gain          (be_gain),
                .st_aborts        (be_aborts),
                .st_p2_dropped    (be_p2_dropped),
                .st_map_overflow  (bo_map_ovf),
                .st_overrun       (bo_overrun_d)
            );
            (* ASYNC_REG = "TRUE" *) reg be_ovr_s1;
            (* ASYNC_REG = "TRUE" *) reg be_ovr_s2;
            always @(posedge clk) begin be_ovr_s1 <= bo_overrun_d; be_ovr_s2 <= be_ovr_s1; end

            // ---- sequencer. Software's request (be_enable and the be_* values) can change at
            // any time and in any order. The back end is enabled only with values that were
            // applied while it was off, it is off for at least 32 clocks before it is enabled
            // again (it needs 8 clocks of the slower clock to empty), and the stream to the DMA
            // changes between the symbol records and the back end's only when neither has a
            // record under way: no record is cut, none is sent twice.
            wire [59:0] be_req = {be_max_iter, be_ti, be_plp_cells, be_cod, be_mod, be_l1post_cells,
                                  be_fc, be_data_symbols, be_ppi};
            localparam [2:0] Q_HOLD = 3'd0, Q_OFF = 3'd1, Q_ARM = 3'd2, Q_ON = 3'd3, Q_LEAVE = 3'd4;
            reg  [2:0]  q_st;
            reg  [5:0]  q_cnt;
            reg  [16:0] q_to;
            reg         be_sel;                // 1 = the back end's stream goes to the DMA
            reg         eq_busy;               // a symbol record is under way (1706 words)
            reg  [10:0] eq_left;
            reg         bo_busy;               // a record of the back end is under way
            reg         bo_p2;                 // ... and it is a P2 record (not cut by be_en = 0)
            reg         f_map_ovf, f_overrun;
            reg  [15:0] n_blocks, n_frames;
            wire        quiet    = !t2_eq_valid && !eq_busy && !bo_valid && !bo_busy;
            wire        bo_first = bo_valid && !bo_busy;
            wire        want_off = !be_enable || (be_req != be_cfg);

            always @(posedge clk) begin
                if (!t2_rst_n) begin
                    q_st <= Q_HOLD; q_cnt <= 6'd32; q_to <= 17'd0;
                    be_en <= 1'b0; be_sel <= 1'b0; be_cfg <= 60'd0;
                    eq_busy <= 1'b0; eq_left <= 11'd0; bo_busy <= 1'b0; bo_p2 <= 1'b0;
                    f_map_ovf <= 1'b0; f_overrun <= 1'b0; n_blocks <= 16'd0; n_frames <= 16'd0;
                end else begin
                    // records under way
                    if (t2_eq_valid) begin
                        if (!eq_busy) begin eq_busy <= 1'b1; eq_left <= 11'd1705; end
                        else begin
                            eq_left <= eq_left - 11'd1;
                            if (eq_left == 11'd1) eq_busy <= 1'b0;
                        end
                    end
                    if (bo_valid) begin
                        if (!bo_busy) begin bo_p2 <= (bo_data[31:20] == 12'hD2E); bo_busy <= !bo_last; end
                        else if (bo_last) bo_busy <= 1'b0;
                    end
                    // status kept after the back end is taken down, cleared when it is armed
                    if (bo_map_ovf) f_map_ovf <= 1'b1;
                    if (be_ovr_s2)  f_overrun <= 1'b1;
                    if (be_sel && bo_first && bo_data[31:20] == 12'hD2B) begin
                        if (bo_data[19:18] == 2'd1) n_blocks <= n_blocks + 16'd1;
                        if (bo_data[19:18] == 2'd2) n_frames <= n_frames + 16'd1;
                    end

                    case (q_st)
                    Q_HOLD: begin                              // off, emptying
                        q_cnt <= q_cnt - 6'd1;
                        if (q_cnt == 6'd0) begin
                            q_st <= Q_OFF;
                            if (!bo_p2) bo_busy <= 1'b0;       // a block or frame record cut by be_en = 0
                        end
                    end
                    Q_OFF: if (be_enable) begin
                        be_cfg <= be_req;
                        f_map_ovf <= 1'b0; f_overrun <= 1'b0; n_blocks <= 16'd0; n_frames <= 16'd0;
                        q_cnt <= 6'd7;
                        q_st <= Q_ARM;
                    end
                    Q_ARM: begin                               // the configuration settles
                        q_cnt <= q_cnt - 6'd1;
                        if (q_cnt == 6'd0) begin be_en <= 1'b1; q_st <= Q_ON; end
                    end
                    Q_ON: begin
                        if (want_off) begin q_st <= Q_LEAVE; q_to <= 17'd131071; end
                        else if (!be_sel && quiet) be_sel <= 1'b1;
                    end
                    Q_LEAVE: begin                             // back to the symbol records, then off
                        // (the limit, 62 OFDM symbols, is for a stream that stopped inside a
                        // record: dclk gone. The record is cut then.)
                        q_to <= q_to - 17'd1;
                        if (!be_sel || quiet || q_to == 17'd0) begin
                            be_sel <= 1'b0; be_en <= 1'b0;
                            q_cnt <= 6'd32;
                            q_st <= Q_HOLD;
                        end
                    end
                    default: q_st <= Q_HOLD;
                    endcase
                end
            end

            assign t2_out_valid    = be_sel ? bo_valid : t2_eq_valid;
            assign t2_out_data     = be_sel ? bo_data  : t2_eq_data;
            assign be_active       = be_sel;
            assign be_armed        = be_en;
            assign be_map_overflow = f_map_ovf;
            assign be_overrun      = f_overrun;
            assign be_blocks       = n_blocks;
            assign be_frames       = n_frames;
        end else begin : gen_no_t2_be
            /* verilator lint_off UNUSEDSIGNAL */
            wire unused_t2_be = dclk ^ be_enable ^ be_p2_fwd ^ (^be_ppi) ^ (^be_data_symbols) ^ be_fc ^
                                (^be_l1post_cells) ^ (^be_mod) ^ (^be_cod) ^ (^be_plp_cells) ^ be_ti ^
                                (^be_max_iter);
            /* verilator lint_on UNUSEDSIGNAL */
            assign t2_out_valid    = t2_eq_valid;
            assign t2_out_data     = t2_eq_data;
            assign be_active       = 1'b0;
            assign be_armed        = 1'b0;
            assign be_map_overflow = 1'b0;
            assign be_overrun      = 1'b0;
            assign be_theta        = 20'sd0;
            assign be_gain         = 16'd0;
            assign be_aborts       = 16'd0;
            assign be_p2_dropped   = 16'd0;
            assign be_blocks       = 16'd0;
            assign be_frames       = 16'd0;
        end
    endgenerate

    // DVB-T2: the symbol records (or the back end's records) take the place of the DVB-T output
    wire        rx_out_valid = t2_on ? t2_out_valid       : dvbt_out_valid;
    wire [15:0] rx_out_i     = t2_on ? t2_out_data[15:0]  : dvbt_out_i;
    wire [15:0] rx_out_q     = t2_on ? t2_out_data[31:16] : dvbt_out_q;

    // Bypass mux: enable=0 -> raw IQ; enable=1 -> soft bits, HW-decoded 188B TS or T2 records
    assign out_valid = enable ? rx_out_valid : in_valid;
    assign out_i     = enable ? rx_out_i     : in_i;
    assign out_q     = enable ? rx_out_q     : in_q;

endmodule
