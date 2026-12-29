`timescale 1ns / 1ps
// ============================================================================
// AXI4-Lite wrapper for the FM ATV receive front end (rtl/fmatv_rx_front.v)
// ============================================================================
// Sits in the RX accelerator slot (between mux_decim_{i,q} and cs12_8mux_chan0
// / util_ad9361_adc_pack), like dvbt_rx_axi. Boots in raw IQ bypass (CTRL = 0),
// so stock iio_readdev behaves exactly as without the core.
//
// Clock domains: s_axi_aclk (100 MHz FCLK_CLK0) and iq_clk (util_ad9361_divclk,
// = the sample rate). Control crosses with a req/ack toggle handshake over
// static shadow registers; the counters cross as a coherent snapshot.
//
// Register map (0x43C50000 in the plutoplus-fm bitstream):
//   0x00 CTRL    (R/W) [0] enable (0 = raw IQ bypass, 1 = FM front end)
//                      [1] polarity (0 = +1, 1 = -1: inverted discriminator)
//                      [2] rx2 (front end input from RX2; the bypass is always RX1)
//                      [3] soft reset (hold the front end in reset)
//                      [4] tx_route: TX channel select on (0 = stock DAC data pass-through)
//                      [5] tx2: with tx_route, the DMA samples of TX2 (I1/Q1) drive DAC channel 2
//                          and DAC channel 1 is forced to zero; without tx2 the reverse. Same rule
//                          as dvbt_tx_axi CTRL[12]: the unused port carries no signal.
//                      [6] AM ATV: radio at 15.36 MS/s, 2.75 MHz above the picture carrier; [7] its PAL filter
//                          Change [7:6] only while [0] is 0
//   0x04 MAGIC   (RO)  32'h464D5456 ("FMTV")
//   0x08 VERSION (RO)  32'h00010002 (1.2: AM; 1.1: packed format of app/fmatv/fmfront.h; 1.1 adds the TX
//                      channel select)
//   0x0C NCO_INC (R/W) sound subcarrier / interface rate x 2^32
//                      (reset 0x362AAAAB = 6.5 MHz at 30.72 MS/s)
//   0x10 STATUS  (RO)  [0] the iq_clk domain has applied the last CTRL/NCO write
//                      [1] the front end is running (enabled, not in reset)
//   0x14 WORDS   (RO)  packed words emitted since enable (snapshot)
//   0x18 AUDIO   (RO)  audio samples emitted since enable (snapshot)
//   0x1C SAMPLES (RO)  iq_clk input strobes seen (snapshot; free running)
// ============================================================================

module fmatv_rx_axi #(
    parameter integer C_S_AXI_ADDR_WIDTH = 6,
    parameter integer C_S_AXI_DATA_WIDTH = 32,
    parameter         SINE_MEM           = "rtl/fmatv_front_sine.mem"
) (
    input  wire                          s_axi_aclk,
    input  wire                          s_axi_aresetn,
    input  wire [C_S_AXI_ADDR_WIDTH-1:0] s_axi_awaddr,
    input  wire                          s_axi_awvalid,
    output reg                           s_axi_awready,
    input  wire [C_S_AXI_DATA_WIDTH-1:0] s_axi_wdata,
    /* verilator lint_off UNUSEDSIGNAL */
    input  wire [3:0]                    s_axi_wstrb,
    /* verilator lint_on UNUSEDSIGNAL */
    input  wire                          s_axi_wvalid,
    output reg                           s_axi_wready,
    output wire [1:0]                    s_axi_bresp,
    output reg                           s_axi_bvalid,
    input  wire                          s_axi_bready,
    /* verilator lint_off UNUSEDSIGNAL */
    input  wire [C_S_AXI_ADDR_WIDTH-1:0] s_axi_araddr,
    /* verilator lint_on UNUSEDSIGNAL */
    input  wire                          s_axi_arvalid,
    output reg                           s_axi_arready,
    output reg  [C_S_AXI_DATA_WIDTH-1:0] s_axi_rdata,
    output wire [1:0]                    s_axi_rresp,
    output reg                           s_axi_rvalid,
    input  wire                          s_axi_rready,

    input  wire                          iq_clk,
    input  wire                          iq_rst_n,
    input  wire                          strobe_in,
    input  wire signed [15:0]            re_in,
    input  wire signed [15:0]            im_in,
    input  wire signed [15:0]            re2_in,
    input  wire signed [15:0]            im2_in,
    output wire                          strobe_out,
    output wire [15:0]                   re_out,
    output wire [15:0]                   im_out,

    // TX data path: util_ad9361_dac_upack fifo_rd_data_0..3 -> axi_ad9361_dac_fifo din_data_0..3
    // (data only; the valid / read-enable wiring stays stock)
    input  wire [15:0]                   upack_i_in,
    input  wire [15:0]                   upack_q_in,
    input  wire [15:0]                   upack_i2_in,
    input  wire [15:0]                   upack_q2_in,
    output wire [15:0]                   dac_i_out,
    output wire [15:0]                   dac_q_out,
    output wire [15:0]                   dac_i2_out,
    output wire [15:0]                   dac_q2_out
);

    localparam [31:0] MAGIC       = 32'h464D_5456;   // "FMTV"
    localparam [31:0] VERSION     = 32'h0001_0002;
    localparam [31:0] NCO_DEFAULT = 32'h362A_AAAB;   // 6.5 MHz / 30.72 MS/s

    assign s_axi_bresp = 2'b00;
    assign s_axi_rresp = 2'b00;

    // ------------------------------------------------------------------------
    // AXI side
    // ------------------------------------------------------------------------
    reg [7:0]  reg_ctrl;
    reg [31:0] reg_nco;

    reg [39:0] cdc_cfg_shadow;           // {ctrl, nco}, static while req != ack
    reg        cdc_cfg_req_tog;
    reg        cdc_cfg_dirty;
    (* ASYNC_REG = "TRUE" *) reg cdc_cfg_ack_s1;
    (* ASYNC_REG = "TRUE" *) reg cdc_cfg_ack_s2;
    reg        cdc_cfg_ack_iq;           // iq_clk domain

    reg        cdc_snap_req_axi;
    (* ASYNC_REG = "TRUE" *) reg cdc_snap_ack_s1;
    (* ASYNC_REG = "TRUE" *) reg cdc_snap_ack_s2;
    reg        cdc_snap_ack_iq;          // iq_clk domain
    reg [32*3:0] cdc_snap_iq;            // {running, words, audio, samples}, iq_clk domain
    reg [32*3:0] axi_snap;

    reg        aw_hold, w_hold;
    /* verilator lint_off UNUSEDSIGNAL */
    reg [C_S_AXI_ADDR_WIDTH-1:0] aw_addr;
    /* verilator lint_on UNUSEDSIGNAL */
    reg [31:0] w_data;

    wire       applied = (cdc_cfg_req_tog == cdc_cfg_ack_s2) && !cdc_cfg_dirty;

    always @(posedge s_axi_aclk) begin
        if (!s_axi_aresetn) begin
            s_axi_awready <= 1'b1; s_axi_wready <= 1'b1; s_axi_bvalid <= 1'b0;
            s_axi_arready <= 1'b1; s_axi_rvalid <= 1'b0; s_axi_rdata <= 32'd0;
            aw_hold <= 1'b0; w_hold <= 1'b0; aw_addr <= 0; w_data <= 32'd0;
            reg_ctrl <= 8'd0;                 // boot in raw IQ bypass
            reg_nco  <= NCO_DEFAULT;
            cdc_cfg_shadow <= {8'd0, NCO_DEFAULT};
            cdc_cfg_req_tog <= 1'b0; cdc_cfg_dirty <= 1'b0;
            cdc_cfg_ack_s1 <= 1'b0; cdc_cfg_ack_s2 <= 1'b0;
            cdc_snap_req_axi <= 1'b0; cdc_snap_ack_s1 <= 1'b0; cdc_snap_ack_s2 <= 1'b0;
            axi_snap <= 0;
        end else begin
            cdc_cfg_ack_s1  <= cdc_cfg_ack_iq;
            cdc_cfg_ack_s2  <= cdc_cfg_ack_s1;
            cdc_snap_ack_s1 <= cdc_snap_ack_iq;
            cdc_snap_ack_s2 <= cdc_snap_ack_s1;

            // free-running snapshot: once the iq side answers, the bank is static
            if (cdc_snap_ack_s2 == cdc_snap_req_axi) begin
                axi_snap <= cdc_snap_iq;
                cdc_snap_req_axi <= ~cdc_snap_req_axi;
            end

            // send the latest configuration whenever the previous one was taken
            if ((cdc_cfg_req_tog == cdc_cfg_ack_s2) && cdc_cfg_dirty) begin
                cdc_cfg_shadow  <= {reg_ctrl, reg_nco};
                cdc_cfg_req_tog <= ~cdc_cfg_req_tog;
                cdc_cfg_dirty   <= 1'b0;
            end

            // write channel
            if (s_axi_awvalid && s_axi_awready) begin aw_hold <= 1'b1; aw_addr <= s_axi_awaddr; s_axi_awready <= 1'b0; end
            if (s_axi_wvalid && s_axi_wready)   begin w_hold <= 1'b1; w_data <= s_axi_wdata; s_axi_wready <= 1'b0; end
            if (aw_hold && w_hold && !s_axi_bvalid) begin
                case (aw_addr[C_S_AXI_ADDR_WIDTH-1:2])
                    4'h0: begin reg_ctrl <= w_data[7:0]; cdc_cfg_dirty <= 1'b1; end
                    4'h3: begin reg_nco  <= w_data;      cdc_cfg_dirty <= 1'b1; end
                    default: ;
                endcase
                aw_hold <= 1'b0; w_hold <= 1'b0;
                s_axi_bvalid <= 1'b1;
            end
            if (s_axi_bvalid && s_axi_bready) begin
                s_axi_bvalid <= 1'b0; s_axi_awready <= 1'b1; s_axi_wready <= 1'b1;
            end

            // read channel
            if (s_axi_arvalid && s_axi_arready) begin
                s_axi_arready <= 1'b0;
                s_axi_rvalid  <= 1'b1;
                case (s_axi_araddr[C_S_AXI_ADDR_WIDTH-1:2])
                    4'h0: s_axi_rdata <= {24'd0, reg_ctrl};
                    4'h1: s_axi_rdata <= MAGIC;
                    4'h2: s_axi_rdata <= VERSION;
                    4'h3: s_axi_rdata <= reg_nco;
                    4'h4: s_axi_rdata <= {30'd0, axi_snap[96], applied};
                    4'h5: s_axi_rdata <= axi_snap[95:64];
                    4'h6: s_axi_rdata <= axi_snap[63:32];
                    4'h7: s_axi_rdata <= axi_snap[31:0];
                    default: s_axi_rdata <= 32'd0;
                endcase
            end
            if (s_axi_rvalid && s_axi_rready) begin
                s_axi_rvalid <= 1'b0; s_axi_arready <= 1'b1;
            end
        end
    end

    // ------------------------------------------------------------------------
    // iq_clk side
    // ------------------------------------------------------------------------
    (* ASYNC_REG = "TRUE" *) reg cdc_cfg_req_iq1;
    (* ASYNC_REG = "TRUE" *) reg cdc_cfg_req_iq2;
    (* ASYNC_REG = "TRUE" *) reg cdc_snap_req_iq1;
    (* ASYNC_REG = "TRUE" *) reg cdc_snap_req_iq2;
    reg [7:0]  iq_ctrl;
    reg [31:0] iq_nco;
    reg [31:0] sample_cnt;
    wire [31:0] word_cnt, audio_cnt;

    wire iq_enable = iq_ctrl[0];
    wire iq_pol    = iq_ctrl[1];
    wire iq_rx2    = iq_ctrl[2];
    wire iq_srst   = iq_ctrl[3];
    wire iq_txr    = iq_ctrl[4];
    wire iq_tx2    = iq_ctrl[5];
    wire running   = iq_enable && !iq_srst;

    always @(posedge iq_clk) begin
        if (!iq_rst_n) begin
            cdc_cfg_req_iq1 <= 1'b0; cdc_cfg_req_iq2 <= 1'b0; cdc_cfg_ack_iq <= 1'b0;
            cdc_snap_req_iq1 <= 1'b0; cdc_snap_req_iq2 <= 1'b0; cdc_snap_ack_iq <= 1'b0;
            iq_ctrl <= 8'd0; iq_nco <= NCO_DEFAULT;
            cdc_snap_iq <= 0; sample_cnt <= 32'd0;
        end else begin
            cdc_cfg_req_iq1 <= cdc_cfg_req_tog;
            cdc_cfg_req_iq2 <= cdc_cfg_req_iq1;
            if (cdc_cfg_req_iq2 != cdc_cfg_ack_iq) begin
                iq_ctrl <= cdc_cfg_shadow[39:32];
                iq_nco  <= cdc_cfg_shadow[31:0];
                cdc_cfg_ack_iq <= cdc_cfg_req_iq2;
            end
            cdc_snap_req_iq1 <= cdc_snap_req_axi;
            cdc_snap_req_iq2 <= cdc_snap_req_iq1;
            if (cdc_snap_req_iq2 != cdc_snap_ack_iq) begin
                cdc_snap_iq <= {running, word_cnt, audio_cnt, sample_cnt};
                cdc_snap_ack_iq <= cdc_snap_req_iq2;
            end
            if (strobe_in) sample_cnt <= sample_cnt + 32'd1;
        end
    end

    // front end input: RX1, or RX2 when selected (only while enabled)
    wire               sel2  = running && iq_rx2;
    wire signed [15:0] fe_i  = sel2 ? re2_in : re_in;
    wire signed [15:0] fe_q  = sel2 ? im2_in : im_in;

    fmatv_rx_front #(.SINE_MEM(SINE_MEM)) u_fmatv_rx_front (
        .clk          (iq_clk),
        .rst_n        (iq_rst_n && !iq_srst),
        .enable       (iq_enable),
        .polarity_neg (iq_pol),
        .am           (iq_ctrl[6]),
        .am_pal       (iq_ctrl[7]),
        .nco_inc      (iq_nco),
        .in_valid     (strobe_in),
        .in_i         (fe_i),
        .in_q         (fe_q),
        .raw_i        (re_in),
        .raw_q        (im_in),
        .out_valid    (strobe_out),
        .out_i        (re_out),
        .out_q        (im_out),
        .word_count   (word_cnt),
        .audio_count  (audio_cnt)
    );

    // TX channel select (TX1 / TX2), combinational like the stock wiring it replaces
    assign dac_i_out  = (iq_txr &&  iq_tx2) ? 16'd0 : upack_i_in;
    assign dac_q_out  = (iq_txr &&  iq_tx2) ? 16'd0 : upack_q_in;
    assign dac_i2_out = (iq_txr && !iq_tx2) ? 16'd0 : upack_i2_in;
    assign dac_q2_out = (iq_txr && !iq_tx2) ? 16'd0 : upack_q2_in;

endmodule
