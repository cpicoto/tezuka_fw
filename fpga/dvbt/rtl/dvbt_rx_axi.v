`timescale 1ns / 1ps

// ============================================================================
// AXI4-Lite Wrapper for the DVB-T / DVB-T2 2K RX Core (Tezuka LibreSDR Integration)
// ============================================================================
// Matches Tezuka's inline RX accelerator slot (between mux_decim_{i,q} and
// cs12_8mux_chan0 / util_ad9361_adc_pack), with safe CDC between:
//   - s_axi_aclk (100 MHz Zynq FCLK_CLK0)
//   - iq_clk     (AD9361 divclk baseband sample clock, 6.857143 MHz)
//
// Clock-Domain Crossing (CDC):
//   - Control (s_axi_aclk -> iq_clk): Coalescing req/ack toggle handshake with
//     stable shadow registers (zero torn buses, zero dropped writes, zero stall).
//   - Status  (iq_clk -> s_axi_aclk): Free-running coherent snapshot handshake
//     (atomic multi-register telemetry capture with zero torn 32-bit reads).
//
// Register Map (4 KB window, e.g. 0x43C30000):
//   0x00 CTRL        (R/W): [0] enable (0=raw IQ bypass, 1=DVB-T RX)
//                           [2:1] gi_sel (00=1/32, 01=1/16, 10=1/8, 11=1/4)
//                           [3] soft_reset (1=hold DVB-T core in reset)
//                           [4] decim3_en (0=1x 6MHz, 1=3x Remez FIR 2MHz)
//                           [5] rx_chan2 (0=RX1: I0/Q0, 1=RX2: I1/Q1)
//                           [6] hw_fec_en (0=packed soft bits, 1=HW FEC 188B TS)
//                           [7] fec_rate_23 (0=Rate 1/2, 1=Rate 2/3; used when [13:11] = 0)
//                           [8] fec_auto (1=auto-search the code rate while unlocked)
//                           [10:9] pilot_smooth: smoothing of the scattered-pilot channel
//                             estimate across frequency (00=off, 01=3, 10=5, 11=7 taps).
//                             Reset value 00 = the original single-symbol estimator.
//                             Software detects support by reading the bits back.
//                           [13:11] fec_code (CAP_VER bit 5): 0 = use [7], 1..4 = Rate
//                             2/3, 3/4, 5/6, 7/8 (Rate 1/2: 0 with [7] = 0)
//                           [15:14] constellation (CAP_VER bit 6): 0 = QPSK, 1 = 16-QAM,
//                             2 = 64-QAM (3 = QPSK). 16/64-QAM decode with the HW FEC only
//                             ([6] = 1); the soft-bit DMA mode is QPSK only. A change takes
//                             effect at the next OFDM symbol and restarts the HW FEC search
//                             (no soft reset needed). Reads 0 without the HW FEC.
//                           [16] t2_mode (CAP_VER bit 7): 1 = DVB-T2 front end
//                             (docs/t2_rx_front_end.md). The decimator, gi_sync and the FFT are
//                             shared with DVB-T; the DMA carries T2 symbol records
//                             (app/dvbt/src/dvbt2_rxword.h) and the DVB-T equalizer and FEC are
//                             held in reset. [0], [2:1], [3], [4], [5] keep their meaning;
//                             [15:6] are not used. A change of this bit resets the receiver
//                             and the FFT for 16 sample clocks by itself (no soft reset
//                             needed). Reads 0 on a core built without the T2 front end.
//   0x04 MAGIC       (RO) : 32'h44564254 ("DVBT")
//   0x08 STATUS      (RO) : [0] gi_locked (also in T2 mode, where eq_locked and ts_locked are 0),
//                           [1] eq_locked, [3:2] l_mod4,
//                           [8:4] agc_shift, [15:9] icfo_shift (signed 7-bit),
//                           [16] ts_locked, [17] active rate is 2/3,
//                           [19:18] active_punc_phase[1:0],
//                           [22:20] active code rate (0..4 = 1/2 .. 7/8),
//                           [25:23] active_punc_phase, [26] FEC FIFO overflow
//                           since reset (decoder slower than the signal)
//   0x0C CFO_INC     (RO) : signed 32-bit fractional CFO NCO phase increment
//   0x10 CORR_PEAK   (RO) : 32-bit GI correlation peak magnitude
//   0x14 SYM_COUNT   (RO) : 32-bit OFDM symbols emitted by gi_sync
//   0x18 DMA_WORDS   (RO) : 32-bit DMA words emitted (soft bits or 188B TS)
//   0x1C FFT_CFG     (R/W): [15:0] xfft s_axis_config_tdata (def 16'h0AAB)
//   0x20 CAP_VER     (RO) : 32'h000700FF (v7 RX: bit0=CDC, bit1=SP slip, bit2=HW FEC,
//                           bit3=MER telemetry at 0x30..0x3C, bit4=TPS at 0x40..0x48,
//                           bit5=HW FEC on its own 50 MHz clock with code rates
//                           1/2 .. 7/8, CTRL[13:11], STATUS[26:20],
//                           bit6=16-QAM and 64-QAM reception, CTRL[15:14], MER sums
//                           with 16/64-QAM decisions, same MER formula,
//                           bit7=DVB-T2 front end: CTRL[16], registers 0x4C..0x5C.
//                           Built with ENABLE_T2 = 0: 32'h0006007F, as before)
//   0x24 TS_OK_PKTS  (RO) : 32-bit HW RS-clean MPEG-TS packets emitted
//   0x28 TS_BAD_PKTS (RO) : 32-bit HW RS-uncorrectable packets dropped
//   0x2C TS_RS_FIXES (RO) : 32-bit HW RS byte errors corrected
//   0x30 MER_ZZ      (RO) : MER sum ZZ, bits [47:16] (pilot_eq MER block)
//   0x34 MER_ZH      (RO) : MER sum ZH, bits [47:16]
//   0x38 MER_HH      (RO) : MER sum HH, bits [47:16]
//   0x3C MER_COUNT   (RO) : [15:0] readings so far; a new set of sums each 64 symbols
//                           (cleared while EQ is unlocked). MER = ZH^2 / (2 ZZ HH - ZH^2).
//                           The four registers are read separately, so read MER_COUNT
//                           before and after the sums and retry if it changed.
//   0x40 TPS_LO      (RO) : last complete TPS frame, bits [31:0] = s36..s67 (s67 in bit 0)
//   0x44 TPS_MID     (RO) : frame bits [63:32] = s4..s35
//   0x48 TPS_STAT    (RO) : [3:0] frame bits [67:64] = s0..s3 (s0 in bit 3),
//                           [10:4] weak symbols in s1..s67, [31:16] TPS_COUNT (frames
//                           decoded; aligned on the sync word by pilot_eq, cleared while
//                           EQ is unlocked). Software checks the BCH parity. Read
//                           TPS_STAT before and after the bits and retry if it changed.
//   DVB-T2 front end (CAP_VER bit 7; all read 0 without it):
//   0x4C T2_CFG      (R/W): [7:0] icfo: whole carriers of frequency offset to take out,
//                             signed (software finds them); [17:8] p1_thr: P1 detection
//                             threshold in units of mean power, reset value 256.
//                             Takes effect at once, without a reset.
//   0x50 T2_STAT     (RO) : [0] frame_sync (a P1 was found while gi_locked: the symbols are
//                             numbered), [31:16] p1_count (P1 symbols found, wraps)
//   0x54 T2_P1_PEAK  (RO) : P1 correlation at the last P1, in units of mean power / 256
//   0x58 T2_REC_COUNT(RO) : symbol records sent to the DMA
//   0x5C T2_DROP     (RO) : [15:0] FFT frames not turned into a record
//                           The four are 0 in DVB-T mode and are cleared by enable = 0, by
//                           soft_reset and by a change of t2_mode.
// ============================================================================

module dvbt_rx_axi #(
    parameter integer C_S_AXI_ADDR_WIDTH = 7,
    parameter integer C_S_AXI_DATA_WIDTH = 32,
    parameter integer ENABLE_HW_FEC      = 1,
    parameter integer FFT_IN_BITREV      = 0,
    // 0 = build without the DVB-T2 front end (dvbt2_p1_detect, dvbt2_eq): CAP_VER bit 7 is 0,
    // CTRL[16] and 0x4C..0x5C read 0 and the core is the DVB-T receiver of CAP_VER 0x0006007F
    parameter integer ENABLE_T2          = 1
) (
    // AXI4-Lite Slave Interface (100 MHz FCLK_CLK0 domain)
    input  wire                          s_axi_aclk,
    input  wire                          s_axi_aresetn,
    input  wire [C_S_AXI_ADDR_WIDTH-1:0] s_axi_awaddr,
    input  wire                          s_axi_awvalid,
    output reg                           s_axi_awready,
    input  wire [C_S_AXI_DATA_WIDTH-1:0] s_axi_wdata,
    input  wire [3:0]                    s_axi_wstrb,
    input  wire                          s_axi_wvalid,
    output reg                           s_axi_wready,
    output reg  [1:0]                    s_axi_bresp,
    output reg                           s_axi_bvalid,
    input  wire                          s_axi_bready,
    /* verilator lint_off UNUSEDSIGNAL */
    input  wire [C_S_AXI_ADDR_WIDTH-1:0] s_axi_araddr,
    /* verilator lint_on UNUSEDSIGNAL */
    input  wire                          s_axi_arvalid,
    output reg                           s_axi_arready,
    output reg  [C_S_AXI_DATA_WIDTH-1:0] s_axi_rdata,
    output reg  [1:0]                    s_axi_rresp,
    output reg                           s_axi_rvalid,
    input  wire                          s_axi_rready,

`ifdef VERILATOR
    // HW FEC clock, driven by the bench (in hardware an MMCM makes it from s_axi_aclk)
    input  wire                          fec_clk_sim,
`endif

    // Baseband IQ Stream Interface (iq_clk = util_ad9361_divclk_clk_out)
    input  wire                          iq_clk,
    input  wire                          iq_rst_n,
    input  wire                          strobe_in,
    input  wire signed [15:0]            re_in,
    input  wire signed [15:0]            im_in,
    // Channel 2 (RX2) samples: util_ad9361_adc_fifo dout_data_2/3 (same strobe)
    input  wire signed [15:0]            re2_in,
    input  wire signed [15:0]            im2_in,
    output wire                          strobe_out,
    output wire [15:0]                   re_out,
    output wire [15:0]                   im_out,

    // Synchronized reset output for external Xilinx xfft_dvbt_2k IP
    output wire                          fft_aresetn,

    // External Xilinx xfft v9.1 2K IP Interface (iq_clk domain)
    output reg                           m_axis_fft_cfg_tvalid,
    output reg  [15:0]                   m_axis_fft_cfg_tdata,
    input  wire                          m_axis_fft_cfg_tready,

    output wire                          m_axis_fft_tvalid,
    output wire [31:0]                   m_axis_fft_tdata,
    output wire                          m_axis_fft_tlast,
    input  wire                          m_axis_fft_tready,

    input  wire                          s_axis_fft_tvalid,
    input  wire [31:0]                   s_axis_fft_tdata,
    input  wire                          s_axis_fft_tlast,
    output wire                          s_axis_fft_tready
);

    localparam [31:0] CORE_MAGIC = 32'h4456_4254; // "DVBT"
    // bit 3: MER telemetry registers 0x30..0x3C, bit 4: TPS registers 0x40..0x48,
    // bit 5: HW FEC on fec_clk with code rates 1/2 .. 7/8, bit 6: 16/64-QAM (CTRL[15:14]),
    // bit 7: DVB-T2 front end (CTRL[16], 0x4C..0x5C); the version goes up by one with it
    localparam [31:0] CAP_VER_T  = (ENABLE_HW_FEC != 0) ? 32'h0006_007F : 32'h0004_001B;
    localparam [31:0] CAP_VER    = (ENABLE_T2 != 0) ? (CAP_VER_T + 32'h0001_0080) : CAP_VER_T;

    // ------------------------------------------------------------------------
    // HW FEC clock: 50 MHz from the 100 MHz AXI clock (MMCM: VCO 1000 MHz / 20)
    // ------------------------------------------------------------------------
    wire fec_clk;
    wire fec_clk_ok;
`ifdef VERILATOR
    assign fec_clk    = fec_clk_sim;
    assign fec_clk_ok = 1'b1;
`else
    wire fec_mmcm_fb;
    wire fec_mmcm_out;
    MMCME2_BASE #(
        .BANDWIDTH        ("OPTIMIZED"),
        .CLKIN1_PERIOD    (10.0),
        .DIVCLK_DIVIDE    (1),
        .CLKFBOUT_MULT_F  (10.0),
        .CLKOUT0_DIVIDE_F (20.0)
    ) u_fec_mmcm (
        .CLKIN1   (s_axi_aclk),
        .RST      (~s_axi_aresetn),
        .PWRDWN   (1'b0),
        .CLKFBIN  (fec_mmcm_fb),
        .CLKFBOUT (fec_mmcm_fb),
        .CLKOUT0  (fec_mmcm_out),
        .LOCKED   (fec_clk_ok)
    );
    BUFG u_fec_bufg (.I(fec_mmcm_out), .O(fec_clk));
`endif

    // ------------------------------------------------------------------------
    // AXI4-Lite Control Registers (s_axi_aclk domain)
    // ------------------------------------------------------------------------
    reg        reg_enable;
    reg [1:0]  reg_gi_sel;
    reg        reg_soft_rst;
    reg        reg_decim3;
    reg        reg_chan2;
    reg [1:0]  reg_sp_smooth;
    reg        reg_hw_fec_en;
    reg        reg_fec_rate_23;
    reg        reg_fec_auto;
    reg [2:0]  reg_fec_code;
    reg [1:0]  reg_constel;
    reg [15:0] reg_fft_cfg;
    reg        reg_t2_mode;
    reg [7:0]  reg_t2_icfo;
    reg [9:0]  reg_t2_p1_thr;

    // CDC Control Shadow Registers (s_axi_aclk -> iq_clk req/ack handshake)
    reg [16:0] cdc_ctrl_shadow;
    reg [17:0] cdc_t2_shadow;
    reg [15:0] cdc_fft_shadow;
    reg        cdc_fft_pulse_shadow;
    reg        cdc_ctrl_req_tog;
    reg        cdc_ctrl_dirty;
    reg        cdc_fft_dirty;
    (* ASYNC_REG = "TRUE" *) reg cdc_ctrl_ack_s1;
    (* ASYNC_REG = "TRUE" *) reg cdc_ctrl_ack_s2;

    // CDC Telemetry Snapshot Registers (iq_clk -> s_axi_aclk coherent handshake)
    reg        cdc_snap_req_axi;
    (* ASYNC_REG = "TRUE" *) reg cdc_snap_ack_s1;
    (* ASYNC_REG = "TRUE" *) reg cdc_snap_ack_s2;
    reg [26:0] axi_stat_snap;
    reg [31:0] axi_cfo_snap;
    reg [31:0] axi_peak_snap;
    reg [31:0] axi_sym_snap;
    reg [31:0] axi_dma_snap;
    reg [31:0] axi_ts_ok_snap;
    reg [31:0] axi_ts_bad_snap;
    reg [31:0] axi_ts_fix_snap;
    reg [31:0] axi_mer_zz_snap;
    reg [31:0] axi_mer_zh_snap;
    reg [31:0] axi_mer_hh_snap;
    reg [15:0] axi_mer_cnt_snap;
    reg [67:0] axi_tps_bits_snap;
    reg [6:0]  axi_tps_weak_snap;
    reg [15:0] axi_tps_cnt_snap;
    reg        axi_t2_fsync_snap;
    reg [15:0] axi_t2_p1cnt_snap;
    reg [31:0] axi_t2_peak_snap;
    reg [31:0] axi_t2_rec_snap;
    reg [15:0] axi_t2_drop_snap;

    // Signals driven from iq_clk domain (declared here for forward visibility)
    reg        cdc_ctrl_ack_iq;
    reg        cdc_snap_ack_iq;
    reg [26:0] cdc_snap_stat_iq;
    reg [31:0] cdc_snap_cfo_iq;
    reg [31:0] cdc_snap_peak_iq;
    reg [31:0] cdc_snap_sym_iq;
    reg [31:0] cdc_snap_dma_iq;
    reg [31:0] cdc_snap_ts_ok_iq;
    reg [31:0] cdc_snap_ts_bad_iq;
    reg [31:0] cdc_snap_ts_fix_iq;
    reg [31:0] cdc_snap_mer_zz_iq;
    reg [31:0] cdc_snap_mer_zh_iq;
    reg [31:0] cdc_snap_mer_hh_iq;
    reg [15:0] cdc_snap_mer_cnt_iq;
    reg [67:0] cdc_snap_tps_bits_iq;
    reg [6:0]  cdc_snap_tps_weak_iq;
    reg [15:0] cdc_snap_tps_cnt_iq;
    reg        cdc_snap_t2_fsync_iq;
    reg [15:0] cdc_snap_t2_p1cnt_iq;
    reg [31:0] cdc_snap_t2_peak_iq;
    reg [31:0] cdc_snap_t2_rec_iq;
    reg [15:0] cdc_snap_t2_drop_iq;

    reg        aw_hold;
    reg [C_S_AXI_ADDR_WIDTH-1:0] aw_addr_hold;
    reg        w_hold;
    reg [31:0] w_data_hold;
    reg [3:0]  w_strb_hold;

    wire do_write = (aw_hold || (s_axi_awvalid && s_axi_awready)) &&
                    (w_hold  || (s_axi_wvalid  && s_axi_wready));
    /* verilator lint_off UNUSEDSIGNAL */
    wire [C_S_AXI_ADDR_WIDTH-1:0] wr_addr_eff = aw_hold ? aw_addr_hold : s_axi_awaddr;
    wire [31:0]                   wr_data_eff = w_hold  ? w_data_hold  : s_axi_wdata;
    wire [3:0]                    wr_strb_eff = w_hold  ? w_strb_hold  : s_axi_wstrb;
    /* verilator lint_on UNUSEDSIGNAL */

    always @(posedge s_axi_aclk) begin
        if (!s_axi_aresetn) begin
            s_axi_awready        <= 1'b1;
            s_axi_wready         <= 1'b1;
            s_axi_bvalid         <= 1'b0;
            s_axi_bresp          <= 2'b00;
            s_axi_arready        <= 1'b1;
            s_axi_rvalid         <= 1'b0;
            s_axi_rresp          <= 2'b00;
            s_axi_rdata          <= 32'd0;
            aw_hold              <= 1'b0;
            aw_addr_hold         <= {C_S_AXI_ADDR_WIDTH{1'b0}};
            w_hold               <= 1'b0;
            w_data_hold          <= 32'd0;
            w_strb_hold          <= 4'd0;
            reg_enable           <= 1'b0;       // Boot in raw IQ bypass!
            reg_gi_sel           <= 2'b00;      // Default GI = 1/32
            reg_soft_rst         <= 1'b0;
            reg_decim3           <= 1'b0;       // Default 1x (6 MHz)
            reg_chan2            <= 1'b0;       // Default RX1
            reg_sp_smooth        <= 2'b00;      // Default: no pilot smoothing
            reg_hw_fec_en        <= 1'b0;       // Default legacy soft-bit mode
            reg_fec_rate_23      <= 1'b0;       // Default Rate 1/2
            reg_fec_auto         <= 1'b0;       // Default manual rate
            reg_fec_code         <= 3'd0;       // Default: rate from [7]
            reg_constel          <= 2'd0;       // Default QPSK
            reg_fft_cfg          <= 16'h0AAB;   // FWD=1, SCALE_SCH=12'h555 (/64)
            reg_t2_mode          <= 1'b0;       // Default DVB-T
            reg_t2_icfo          <= 8'd0;
            reg_t2_p1_thr        <= (ENABLE_T2 != 0) ? 10'd256 : 10'd0;

            cdc_ctrl_shadow      <= 17'd0;
            cdc_t2_shadow        <= (ENABLE_T2 != 0) ? {10'd256, 8'd0} : 18'd0;
            cdc_fft_shadow       <= 16'h0AAB;
            cdc_fft_pulse_shadow <= 1'b0;
            cdc_ctrl_req_tog     <= 1'b0;
            cdc_ctrl_dirty       <= 1'b0;
            cdc_fft_dirty        <= 1'b0;
            cdc_ctrl_ack_s1      <= 1'b0;
            cdc_ctrl_ack_s2      <= 1'b0;

            cdc_snap_req_axi     <= 1'b1;       // Start free-running telemetry snapshots
            cdc_snap_ack_s1      <= 1'b0;
            cdc_snap_ack_s2      <= 1'b0;
            axi_stat_snap        <= 27'd0;
            axi_cfo_snap         <= 32'd0;
            axi_peak_snap        <= 32'd0;
            axi_sym_snap         <= 32'd0;
            axi_dma_snap         <= 32'd0;
            axi_ts_ok_snap       <= 32'd0;
            axi_ts_bad_snap      <= 32'd0;
            axi_ts_fix_snap      <= 32'd0;
            axi_mer_zz_snap      <= 32'd0;
            axi_mer_zh_snap      <= 32'd0;
            axi_mer_hh_snap      <= 32'd0;
            axi_mer_cnt_snap     <= 16'd0;
            axi_tps_bits_snap    <= 68'd0;
            axi_tps_weak_snap    <= 7'd0;
            axi_tps_cnt_snap     <= 16'd0;
            axi_t2_fsync_snap    <= 1'b0;
            axi_t2_p1cnt_snap    <= 16'd0;
            axi_t2_peak_snap     <= 32'd0;
            axi_t2_rec_snap      <= 32'd0;
            axi_t2_drop_snap     <= 16'd0;
        end else begin
            // 2-FF sync handshake acks from iq_clk
            cdc_ctrl_ack_s1 <= cdc_ctrl_ack_iq;
            cdc_ctrl_ack_s2 <= cdc_ctrl_ack_s1;
            cdc_snap_ack_s1 <= cdc_snap_ack_iq;
            cdc_snap_ack_s2 <= cdc_snap_ack_s1;

            // Launch coalesced control shadow transfer when previous req has been acked
            if ((cdc_ctrl_req_tog == cdc_ctrl_ack_s2) && cdc_ctrl_dirty) begin
                cdc_ctrl_shadow      <= {reg_t2_mode, reg_constel, reg_fec_code, reg_sp_smooth, reg_fec_auto, reg_fec_rate_23, reg_hw_fec_en,
                                         reg_chan2, reg_decim3, reg_soft_rst, reg_gi_sel, reg_enable};
                cdc_t2_shadow        <= {reg_t2_p1_thr, reg_t2_icfo};
                cdc_fft_shadow       <= reg_fft_cfg;
                cdc_fft_pulse_shadow <= cdc_fft_dirty;
                cdc_ctrl_req_tog     <= ~cdc_ctrl_req_tog;
                cdc_ctrl_dirty       <= 1'b0;
                cdc_fft_dirty        <= 1'b0;
            end

            // Atomically copy completed coherent telemetry snapshot from iq_clk and trigger next
            if (cdc_snap_ack_s2 == cdc_snap_req_axi) begin
                axi_stat_snap    <= cdc_snap_stat_iq;
                axi_cfo_snap     <= cdc_snap_cfo_iq;
                axi_peak_snap    <= cdc_snap_peak_iq;
                axi_sym_snap     <= cdc_snap_sym_iq;
                axi_dma_snap     <= cdc_snap_dma_iq;
                axi_ts_ok_snap   <= cdc_snap_ts_ok_iq;
                axi_ts_bad_snap  <= cdc_snap_ts_bad_iq;
                axi_ts_fix_snap  <= cdc_snap_ts_fix_iq;
                axi_mer_zz_snap  <= cdc_snap_mer_zz_iq;
                axi_mer_zh_snap  <= cdc_snap_mer_zh_iq;
                axi_mer_hh_snap  <= cdc_snap_mer_hh_iq;
                axi_mer_cnt_snap <= cdc_snap_mer_cnt_iq;
                axi_tps_bits_snap <= cdc_snap_tps_bits_iq;
                axi_tps_weak_snap <= cdc_snap_tps_weak_iq;
                axi_tps_cnt_snap  <= cdc_snap_tps_cnt_iq;
                axi_t2_fsync_snap <= cdc_snap_t2_fsync_iq;
                axi_t2_p1cnt_snap <= cdc_snap_t2_p1cnt_iq;
                axi_t2_peak_snap  <= cdc_snap_t2_peak_iq;
                axi_t2_rec_snap   <= cdc_snap_t2_rec_iq;
                axi_t2_drop_snap  <= cdc_snap_t2_drop_iq;
                cdc_snap_req_axi <= ~cdc_snap_req_axi;
            end

            // Capture AW/W channels independently
            if (s_axi_awvalid && s_axi_awready) begin
                aw_addr_hold  <= s_axi_awaddr;
                aw_hold       <= 1'b1;
                s_axi_awready <= 1'b0;
            end
            if (s_axi_wvalid && s_axi_wready) begin
                w_data_hold  <= s_axi_wdata;
                w_strb_hold  <= s_axi_wstrb;
                w_hold       <= 1'b1;
                s_axi_wready <= 1'b0;
            end

            // Execute write once both AW and W are received and B channel is clear
            if (do_write && !s_axi_bvalid) begin
                aw_hold       <= 1'b0;
                w_hold        <= 1'b0;
                s_axi_bvalid  <= 1'b1;
                s_axi_bresp   <= 2'b00;
                case (wr_addr_eff[6:2])
                    5'h00: begin
                        if (wr_strb_eff[0]) begin
                            reg_enable      <= wr_data_eff[0];
                            reg_gi_sel      <= wr_data_eff[2:1];
                            reg_soft_rst    <= wr_data_eff[3];
                            reg_decim3      <= wr_data_eff[4];
                            reg_chan2       <= wr_data_eff[5];
                            reg_hw_fec_en   <= (ENABLE_HW_FEC != 0) ? wr_data_eff[6] : 1'b0;
                            reg_fec_rate_23 <= (ENABLE_HW_FEC != 0) ? wr_data_eff[7] : 1'b0;
                            cdc_ctrl_dirty  <= 1'b1;
                            cdc_fft_dirty   <= 1'b1;
                        end
                        if (wr_strb_eff[1]) begin
                            reg_fec_auto    <= (ENABLE_HW_FEC != 0) ? wr_data_eff[8] : 1'b0;
                            reg_sp_smooth   <= wr_data_eff[10:9];
                            reg_fec_code    <= (ENABLE_HW_FEC != 0) ? wr_data_eff[13:11] : 3'd0;
                            reg_constel     <= (ENABLE_HW_FEC != 0) ? wr_data_eff[15:14] : 2'd0;
                            cdc_ctrl_dirty  <= 1'b1;
                        end
                        if (wr_strb_eff[2]) begin
                            reg_t2_mode     <= (ENABLE_T2 != 0) ? wr_data_eff[16] : 1'b0;
                            cdc_ctrl_dirty  <= 1'b1;
                        end
                    end
                    5'h13: begin   // T2_CFG
                        if (ENABLE_T2 != 0) begin
                            if (wr_strb_eff[0]) reg_t2_icfo        <= wr_data_eff[7:0];
                            if (wr_strb_eff[1]) reg_t2_p1_thr[7:0] <= wr_data_eff[15:8];
                            if (wr_strb_eff[2]) reg_t2_p1_thr[9:8] <= wr_data_eff[17:16];
                            if (wr_strb_eff[0] || wr_strb_eff[1] || wr_strb_eff[2])
                                cdc_ctrl_dirty <= 1'b1;
                        end
                    end
                    5'h07: begin
                        if (wr_strb_eff[0]) reg_fft_cfg[7:0]  <= wr_data_eff[7:0];
                        if (wr_strb_eff[1]) reg_fft_cfg[15:8] <= wr_data_eff[15:8];
                        if (wr_strb_eff[0] || wr_strb_eff[1]) begin
                            cdc_ctrl_dirty <= 1'b1;
                            cdc_fft_dirty  <= 1'b1;
                        end
                    end
                    default: ;
                endcase
            end

            if (s_axi_bvalid && s_axi_bready) begin
                s_axi_bvalid  <= 1'b0;
                s_axi_awready <= 1'b1;
                s_axi_wready  <= 1'b1;
            end

            // Read channel
            if (s_axi_arvalid && s_axi_arready) begin
                s_axi_arready <= 1'b0;
                s_axi_rvalid  <= 1'b1;
                s_axi_rresp   <= 2'b00;
                case (s_axi_araddr[6:2])
                    5'h00: s_axi_rdata <= {15'd0, reg_t2_mode, reg_constel, reg_fec_code, reg_sp_smooth, reg_fec_auto, reg_fec_rate_23,
                                          reg_hw_fec_en, reg_chan2, reg_decim3, reg_soft_rst, reg_gi_sel, reg_enable};
                    5'h01: s_axi_rdata <= CORE_MAGIC;
                    5'h02: s_axi_rdata <= {5'd0, axi_stat_snap};
                    5'h03: s_axi_rdata <= axi_cfo_snap;
                    5'h04: s_axi_rdata <= axi_peak_snap;
                    5'h05: s_axi_rdata <= axi_sym_snap;
                    5'h06: s_axi_rdata <= axi_dma_snap;
                    5'h07: s_axi_rdata <= {16'd0, reg_fft_cfg};
                    5'h08: s_axi_rdata <= CAP_VER;
                    5'h09: s_axi_rdata <= axi_ts_ok_snap;
                    5'h0A: s_axi_rdata <= axi_ts_bad_snap;
                    5'h0B: s_axi_rdata <= axi_ts_fix_snap;
                    5'h0C: s_axi_rdata <= axi_mer_zz_snap;
                    5'h0D: s_axi_rdata <= axi_mer_zh_snap;
                    5'h0E: s_axi_rdata <= axi_mer_hh_snap;
                    5'h0F: s_axi_rdata <= {16'd0, axi_mer_cnt_snap};
                    5'h10: s_axi_rdata <= axi_tps_bits_snap[31:0];
                    5'h11: s_axi_rdata <= axi_tps_bits_snap[63:32];
                    5'h12: s_axi_rdata <= {axi_tps_cnt_snap, 5'd0, axi_tps_weak_snap, axi_tps_bits_snap[67:64]};
                    5'h13: s_axi_rdata <= {14'd0, reg_t2_p1_thr, reg_t2_icfo};
                    5'h14: s_axi_rdata <= {axi_t2_p1cnt_snap, 15'd0, axi_t2_fsync_snap};
                    5'h15: s_axi_rdata <= axi_t2_peak_snap;
                    5'h16: s_axi_rdata <= axi_t2_rec_snap;
                    5'h17: s_axi_rdata <= {16'd0, axi_t2_drop_snap};
                    default: s_axi_rdata <= 32'd0;
                endcase
            end else if (s_axi_rvalid && s_axi_rready) begin
                s_axi_rvalid  <= 1'b0;
                s_axi_arready <= 1'b1;
            end
        end
    end

    // ------------------------------------------------------------------------
    // CDC: Control Receive (iq_clk domain) & Coherent Snapshot Capture
    // ------------------------------------------------------------------------
    (* ASYNC_REG = "TRUE" *) reg cdc_ctrl_req_iq1;
    (* ASYNC_REG = "TRUE" *) reg cdc_ctrl_req_iq2;
    (* ASYNC_REG = "TRUE" *) reg cdc_snap_req_iq1;
    (* ASYNC_REG = "TRUE" *) reg cdc_snap_req_iq2;

    reg [16:0] iq_ctrl;
    reg [17:0] iq_t2_cfg;
    reg [15:0] iq_fft_cfg;

    wire       iq_enable      = iq_ctrl[0];
    wire [1:0] iq_gi_sel      = iq_ctrl[2:1];
    wire       iq_soft_rst    = iq_ctrl[3];
    wire       iq_decim3      = iq_ctrl[4];
    wire       iq_chan2       = iq_ctrl[5];
    wire       iq_hw_fec_en   = iq_ctrl[6];
    wire       iq_fec_rate_23 = iq_ctrl[7];
    wire       iq_fec_auto    = iq_ctrl[8];
    wire [1:0] iq_sp_smooth   = iq_ctrl[10:9];
    wire [1:0] iq_constel     = iq_ctrl[15:14];
    // Code rate: CTRL[13:11] when set, else CTRL[7] (older software)
    wire [2:0] iq_fec_code    = (iq_ctrl[13:11] != 3'd0) ? iq_ctrl[13:11] : {2'b00, iq_fec_rate_23};

    // DVB-T2 (CTRL[16], T2_CFG). A change of the mode resets the receiver core and the FFT for
    // 16 sample clocks, so that gi_sync, the FFT and the equalizers start clean in the new
    // mode whatever they were doing. Without a change of that bit none of this does anything,
    // and with ENABLE_T2 = 0 it is not there.
    wire              iq_t2_mode   = (ENABLE_T2 != 0) ? iq_ctrl[16] : 1'b0;
    wire signed [7:0] iq_t2_icfo   = iq_t2_cfg[7:0];
    wire [9:0]        iq_t2_p1_thr = iq_t2_cfg[17:8];
    reg               iq_t2_mode_d;
    reg [3:0]         iq_mode_rst_cnt;
    wire              iq_mode_rst  = (iq_t2_mode != iq_t2_mode_d) || (iq_mode_rst_cnt != 4'd0);
    always @(posedge iq_clk) begin
        if (!iq_rst_n) begin
            iq_t2_mode_d    <= 1'b0;
            iq_mode_rst_cnt <= 4'd0;
        end else begin
            iq_t2_mode_d <= iq_t2_mode;
            if (iq_t2_mode != iq_t2_mode_d)
                iq_mode_rst_cnt <= 4'd15;
            else if (iq_mode_rst_cnt != 4'd0)
                iq_mode_rst_cnt <= iq_mode_rst_cnt - 4'd1;
        end
    end

    assign fft_aresetn = iq_rst_n && iq_enable && !iq_soft_rst && !iq_mode_rst;

    // ------------------------------------------------------------------------
    // DVB-T 2K QPSK RX Core Instantiation (iq_clk domain)
    // ------------------------------------------------------------------------
    /* verilator lint_off UNUSEDSIGNAL */
    wire unused_fft_tready = m_axis_fft_tready;
    /* verilator lint_on UNUSEDSIGNAL */
    assign s_axis_fft_tready = 1'b1; // pilot_eq and dvbt2_eq accept FFT bins at 100% line rate

    wire        w_gi_locked;
    wire        w_eq_locked;
    wire signed [31:0] w_cfo_inc;
    wire signed [6:0]  w_icfo_shift;
    wire [1:0]  w_l_mod4;
    wire [4:0]  w_agc_shift;
    wire [31:0] w_corr_peak;
    wire [31:0] w_sym_count;
    wire        w_ts_locked;
    wire [2:0]  w_active_fec_code;
    wire [2:0]  w_active_punc_phase;
    wire        w_fec_overflow;
    wire [31:0] w_ts_ok_pkts;
    wire [31:0] w_ts_bad_pkts;
    wire [31:0] w_ts_rs_fixes;
    wire [31:0] w_mer_zz;
    wire [31:0] w_mer_zh;
    wire [31:0] w_mer_hh;
    wire [15:0] w_mer_cnt;
    wire [67:0] w_tps_bits;
    wire [6:0]  w_tps_weak;
    wire [15:0] w_tps_cnt;
    wire        w_t2_fsync;
    wire [15:0] w_t2_p1_count;
    wire [31:0] w_t2_p1_peak;
    wire [31:0] w_t2_rec_count;
    wire [15:0] w_t2_drop_count;

    // RF channel select (RX1 / RX2): only the demodulator input switches; the
    // disabled bypass always forwards RX1 exactly as stock.
    wire               sel2       = iq_enable && iq_chan2;
    wire signed [15:0] core_re_in = sel2 ? re2_in : re_in;
    wire signed [15:0] core_im_in = sel2 ? im2_in : im_in;

    dvbt_rx_core #(
        .ENABLE_HW_FEC (ENABLE_HW_FEC),
        .FFT_IN_BITREV (FFT_IN_BITREV),
        .ENABLE_T2     (ENABLE_T2)
    ) u_dvbt_rx_core (
        .clk               (iq_clk),
        .rst_n             (iq_rst_n && !iq_soft_rst && !iq_mode_rst),
        .fec_clk           (fec_clk),
        .fec_clk_ok        (fec_clk_ok),
        .enable            (iq_enable),
        .gi_sel            (iq_gi_sel),
        .decim3_en         (iq_decim3),
        .sp_smooth         (iq_sp_smooth),
        .hw_fec_en         (iq_hw_fec_en),
        .fec_code          (iq_fec_code),
        .fec_auto          (iq_fec_auto),
        .constel           (iq_constel),
        .t2_mode           (iq_t2_mode),
        .t2_icfo           (iq_t2_icfo),
        .t2_p1_thr         (iq_t2_p1_thr),
        .in_valid          (strobe_in),
        .in_i              (core_re_in),
        .in_q              (core_im_in),
        .out_valid         (strobe_out),
        .out_i             (re_out),
        .out_q             (im_out),
        .m_axis_fft_tvalid (m_axis_fft_tvalid),
        .m_axis_fft_tdata  (m_axis_fft_tdata),
        .m_axis_fft_tlast  (m_axis_fft_tlast),
        .s_axis_fft_tvalid (s_axis_fft_tvalid),
        .s_axis_fft_tdata  (s_axis_fft_tdata),
        .s_axis_fft_tlast  (s_axis_fft_tlast),
        .gi_locked         (w_gi_locked),
        .eq_locked         (w_eq_locked),
        .cfo_phase_inc     (w_cfo_inc),
        .icfo_shift        (w_icfo_shift),
        .l_mod4            (w_l_mod4),
        .agc_shift         (w_agc_shift),
        .corr_peak_mag     (w_corr_peak),
        .sym_count         (w_sym_count),
        .mer_sum_zz        (w_mer_zz),
        .mer_sum_zh        (w_mer_zh),
        .mer_sum_hh        (w_mer_hh),
        .mer_count         (w_mer_cnt),
        .tps_bits          (w_tps_bits),
        .tps_weak          (w_tps_weak),
        .tps_count         (w_tps_cnt),
        .ts_locked         (w_ts_locked),
        .active_fec_code   (w_active_fec_code),
        .active_punc_phase (w_active_punc_phase),
        .fec_fifo_overflow (w_fec_overflow),
        .ts_ok_pkts        (w_ts_ok_pkts),
        .ts_bad_pkts       (w_ts_bad_pkts),
        .ts_rs_fixes       (w_ts_rs_fixes),
        .t2_frame_sync     (w_t2_fsync),
        .t2_p1_count       (w_t2_p1_count),
        .t2_p1_peak        (w_t2_p1_peak),
        .t2_rec_count      (w_t2_rec_count),
        .t2_drop_count     (w_t2_drop_count)
    );

    // Count emitted DMA words (iq_clk domain)
    reg [31:0] dma_word_cnt;
    always @(posedge iq_clk) begin
        if (!iq_rst_n || !iq_enable || iq_soft_rst || iq_mode_rst)
            dma_word_cnt <= 32'd0;
        else if (strobe_out)
            dma_word_cnt <= dma_word_cnt + 32'd1;
    end

    wire [26:0] status_word_iq = {w_fec_overflow, w_active_punc_phase, w_active_fec_code,
                                  w_active_punc_phase[1:0], (w_active_fec_code == 3'd1), w_ts_locked,
                                  w_icfo_shift, w_agc_shift, w_l_mod4, w_eq_locked, w_gi_locked};

    always @(posedge iq_clk) begin
        if (!iq_rst_n) begin
            cdc_ctrl_req_iq1      <= 1'b0;
            cdc_ctrl_req_iq2      <= 1'b0;
            cdc_ctrl_ack_iq       <= 1'b0;
            iq_ctrl               <= 17'd0;
            iq_t2_cfg             <= (ENABLE_T2 != 0) ? {10'd256, 8'd0} : 18'd0;
            iq_fft_cfg            <= 16'h0AAB;
            m_axis_fft_cfg_tvalid <= 1'b1; // send initial config on reset release
            m_axis_fft_cfg_tdata  <= 16'h0AAB;

            cdc_snap_req_iq1      <= 1'b0;
            cdc_snap_req_iq2      <= 1'b0;
            cdc_snap_ack_iq       <= 1'b0;
            cdc_snap_stat_iq      <= 27'd0;
            cdc_snap_cfo_iq       <= 32'd0;
            cdc_snap_peak_iq      <= 32'd0;
            cdc_snap_sym_iq       <= 32'd0;
            cdc_snap_dma_iq       <= 32'd0;
            cdc_snap_ts_ok_iq     <= 32'd0;
            cdc_snap_ts_bad_iq    <= 32'd0;
            cdc_snap_ts_fix_iq    <= 32'd0;
            cdc_snap_mer_zz_iq    <= 32'd0;
            cdc_snap_mer_zh_iq    <= 32'd0;
            cdc_snap_mer_hh_iq    <= 32'd0;
            cdc_snap_mer_cnt_iq   <= 16'd0;
            cdc_snap_tps_bits_iq  <= 68'd0;
            cdc_snap_tps_weak_iq  <= 7'd0;
            cdc_snap_tps_cnt_iq   <= 16'd0;
            cdc_snap_t2_fsync_iq  <= 1'b0;
            cdc_snap_t2_p1cnt_iq  <= 16'd0;
            cdc_snap_t2_peak_iq   <= 32'd0;
            cdc_snap_t2_rec_iq    <= 32'd0;
            cdc_snap_t2_drop_iq   <= 16'd0;
        end else begin
            // 2-FF sync request toggles from s_axi_aclk
            cdc_ctrl_req_iq1 <= cdc_ctrl_req_tog;
            cdc_ctrl_req_iq2 <= cdc_ctrl_req_iq1;
            cdc_snap_req_iq1 <= cdc_snap_req_axi;
            cdc_snap_req_iq2 <= cdc_snap_req_iq1;

            // Default FFT config handshake progression
            if (!fft_aresetn) begin
                m_axis_fft_cfg_tvalid <= 1'b1;
                m_axis_fft_cfg_tdata  <= iq_fft_cfg;
            end else if (m_axis_fft_cfg_tvalid && m_axis_fft_cfg_tready) begin
                m_axis_fft_cfg_tvalid <= 1'b0;
            end

            // Atomically latch stable control shadow registers on toggle arrival
            if (cdc_ctrl_req_iq2 != cdc_ctrl_ack_iq) begin
                iq_ctrl         <= cdc_ctrl_shadow;
                iq_t2_cfg       <= cdc_t2_shadow;
                iq_fft_cfg      <= cdc_fft_shadow;
                cdc_ctrl_ack_iq <= cdc_ctrl_req_iq2;
                if (cdc_fft_pulse_shadow) begin
                    m_axis_fft_cfg_tvalid <= 1'b1;
                    m_axis_fft_cfg_tdata  <= cdc_fft_shadow;
                end
            end

            // Atomically snapshot telemetry when requested by s_axi_aclk
            if (cdc_snap_req_iq2 != cdc_snap_ack_iq) begin
                cdc_snap_stat_iq   <= status_word_iq;
                cdc_snap_cfo_iq    <= w_cfo_inc;
                cdc_snap_peak_iq   <= w_corr_peak;
                cdc_snap_sym_iq    <= w_sym_count;
                cdc_snap_dma_iq    <= dma_word_cnt;
                cdc_snap_ts_ok_iq  <= w_ts_ok_pkts;
                cdc_snap_ts_bad_iq <= w_ts_bad_pkts;
                cdc_snap_ts_fix_iq <= w_ts_rs_fixes;
                cdc_snap_mer_zz_iq <= w_mer_zz;
                cdc_snap_mer_zh_iq <= w_mer_zh;
                cdc_snap_mer_hh_iq <= w_mer_hh;
                cdc_snap_mer_cnt_iq <= w_mer_cnt;
                cdc_snap_tps_bits_iq <= w_tps_bits;
                cdc_snap_tps_weak_iq <= w_tps_weak;
                cdc_snap_tps_cnt_iq  <= w_tps_cnt;
                cdc_snap_t2_fsync_iq <= w_t2_fsync;
                cdc_snap_t2_p1cnt_iq <= w_t2_p1_count;
                cdc_snap_t2_peak_iq  <= w_t2_p1_peak;
                cdc_snap_t2_rec_iq   <= w_t2_rec_count;
                cdc_snap_t2_drop_iq  <= w_t2_drop_count;
                cdc_snap_ack_iq    <= cdc_snap_req_iq2;
            end
        end
    end

endmodule
