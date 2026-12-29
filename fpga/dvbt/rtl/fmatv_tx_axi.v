`timescale 1ns / 1ps
// ============================================================================
// FM ATV transmitter with its registers (0x43C60000), between the DMA and the DVB-T transmitter
// ============================================================================
// util_ad9361_dac_upack -> fmatv_tx_axi -> dvbt_tx_axi -> DAC. Off (CTRL[0] = 0, the reset state):
// a wire, both ways, so DVB-T, DVB-T2 and plain IQ are untouched. On: the DMA carries line records
// (app/dvbt/src/dvbt_fmtx.h), read from I/Q of the selected channel, and the DVB-T transmitter, which is in
// bypass then, passes the FM samples on. The other channel gets zeros. The radio runs at 30.72 MS/s.
//
//   0x00 CTRL    [0] enable  [1] 1 = PAL, 0 = NTSC  [2] video pre-emphasis F.405-1  [3] TX2
//                [4] AM ATV, the radio runs at 15.36 MS/s  [5] AM with both sidebands
//                Change [5:1] and the registers below only while [0] is 0.
//                Start the DMA after STATUS[0] is 1, stop it before [0] goes to 0.
//   0x04 MAGIC   "FMTX"      0x08 VERSION
//   0x0C STATUS  [0] running, [31:16] samples the radio asked for too early
//   0x10 VGAIN   phase step (2^32 = one turn) per composite unit, 18 bits signed; 17920 units = 1 V p-p
//   0x14 CENTER  phase step at composite 0
//   0x18 SINC    phase step of the sound subcarrier
//   0x1C AGAIN   sound deviation, 18 bits     0x20 SLEVEL  subcarrier level, 18 bits
//                AM: VGAIN, CENTER, SLEVEL in 1/2^18 DAC step: envelope = CENTER - VGAIN * composite, sound carrier
//   0x24 LINES   picture lines sent           0x28 MISSED  picture lines without a record: black
//   0x2C ERRORS  words skipped while looking for a record
// ============================================================================
module fmatv_tx_axi #(
    parameter integer C_S_AXI_ADDR_WIDTH = 6,
    parameter integer C_S_AXI_DATA_WIDTH = 32,
    parameter SINE_MEM  = "fmatv_front_sine.mem",
    parameter IQ_MEM    = "fmatv_tx_iq.mem",
    parameter COEF0_MEM = "fmatv_tx_coef0.mem",
    parameter COEF1_MEM = "fmatv_tx_coef1.mem",
    parameter COEF2_MEM = "fmatv_tx_coef2.mem",
    parameter COEF3_MEM = "fmatv_tx_coef3.mem"
) (
    input  wire                          s_axi_aclk,
    input  wire                          s_axi_aresetn,
    /* verilator lint_off UNUSEDSIGNAL */
    input  wire [C_S_AXI_ADDR_WIDTH-1:0] s_axi_awaddr,
    /* verilator lint_on UNUSEDSIGNAL */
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
    // DMA side: util_ad9361_dac_upack
    output wire                          up_rd_en,
    input  wire                          up_rd_valid,
    input  wire [15:0]                   up_i_in,
    input  wire [15:0]                   up_q_in,
    input  wire [15:0]                   up_i2_in,
    input  wire [15:0]                   up_q2_in,
    // DVB-T transmitter side: the same signals
    input  wire                          dn_rd_en,
    output wire                          dn_rd_valid,
    output wire [15:0]                   dn_i_out,
    output wire [15:0]                   dn_q_out,
    output wire [15:0]                   dn_i2_out,
    output wire [15:0]                   dn_q2_out
);
    localparam [31:0] MAGIC   = 32'h464D_5458;     // "FMTX"
    localparam [31:0] VERSION = 32'h0001_0001;
    assign s_axi_bresp = 2'b00;
    assign s_axi_rresp = 2'b00;

    // ------------------------------------------------------------------------
    // registers, all in the clock of the core
    // ------------------------------------------------------------------------
    reg  [5:0]  ctrl;
    reg  signed [17:0] vgain, again, slevel;
    reg  [31:0] center, sinc;
    wire [31:0] n_lines, n_missed;
    wire [15:0] n_errors;
    reg         aw_hold, w_hold;
    reg  [3:0]  aw_a;
    reg  [31:0] w_d;

    // Run: held off for 64 clocks after every stop, so that both sides of the FIFOs have been reset.
    reg  [6:0]  hold;
    reg         run;
    always @(posedge s_axi_aclk) begin
        if (!s_axi_aresetn || !ctrl[0]) begin
            run <= 1'b0;
            if (!s_axi_aresetn || run) hold <= 7'd64;
            else if (hold != 7'd0) hold <= hold - 7'd1;
        end else begin
            if (hold != 7'd0) hold <= hold - 7'd1;
            run <= (hold == 7'd0);
        end
    end

    (* ASYNC_REG = "TRUE" *) reg cdc_und_s1;
    (* ASYNC_REG = "TRUE" *) reg cdc_und_s2;
    reg         und_s3;
    reg         cdc_und_tog;                       // iq_clk: toggles with every sample that was not there
    reg  [15:0] n_und;
    always @(posedge s_axi_aclk) begin
        cdc_und_s1 <= cdc_und_tog; cdc_und_s2 <= cdc_und_s1; und_s3 <= cdc_und_s2;
        if (!s_axi_aresetn || !run) n_und <= 16'd0;
        else if (und_s3 != cdc_und_s2 && n_und != 16'hFFFF) n_und <= n_und + 16'd1;
    end

    always @(posedge s_axi_aclk) begin
        if (!s_axi_aresetn) begin
            s_axi_awready <= 1'b1; s_axi_wready <= 1'b1; s_axi_bvalid <= 1'b0;
            s_axi_arready <= 1'b1; s_axi_rvalid <= 1'b0; s_axi_rdata <= 32'd0;
            aw_hold <= 1'b0; w_hold <= 1'b0; aw_a <= 4'd0; w_d <= 32'd0;
            ctrl <= 6'd0; vgain <= 18'sd0; again <= 18'sd0; slevel <= 18'sd0; center <= 32'd0; sinc <= 32'd0;
        end else begin
            if (s_axi_awvalid && s_axi_awready) begin aw_hold <= 1'b1; aw_a <= s_axi_awaddr[5:2]; s_axi_awready <= 1'b0; end
            if (s_axi_wvalid && s_axi_wready)   begin w_hold <= 1'b1; w_d <= s_axi_wdata; s_axi_wready <= 1'b0; end
            if (aw_hold && w_hold && !s_axi_bvalid) begin
                case (aw_a)
                    4'h0: ctrl   <= w_d[5:0];
                    4'h4: vgain  <= w_d[17:0];
                    4'h5: center <= w_d;
                    4'h6: sinc   <= w_d;
                    4'h7: again  <= w_d[17:0];
                    4'h8: slevel <= w_d[17:0];
                    default: ;
                endcase
                aw_hold <= 1'b0; w_hold <= 1'b0; s_axi_bvalid <= 1'b1;
            end
            if (s_axi_bvalid && s_axi_bready) begin s_axi_bvalid <= 1'b0; s_axi_awready <= 1'b1; s_axi_wready <= 1'b1; end
            if (s_axi_arvalid && s_axi_arready) begin
                s_axi_arready <= 1'b0; s_axi_rvalid <= 1'b1;
                case (s_axi_araddr[5:2])
                    4'h0: s_axi_rdata <= {26'd0, ctrl};
                    4'h1: s_axi_rdata <= MAGIC;
                    4'h2: s_axi_rdata <= VERSION;
                    4'h3: s_axi_rdata <= {n_und, 15'd0, run};
                    4'h4: s_axi_rdata <= {{14{vgain[17]}}, vgain};
                    4'h5: s_axi_rdata <= center;
                    4'h6: s_axi_rdata <= sinc;
                    4'h7: s_axi_rdata <= {{14{again[17]}}, again};
                    4'h8: s_axi_rdata <= {{14{slevel[17]}}, slevel};
                    4'h9: s_axi_rdata <= n_lines;
                    4'hA: s_axi_rdata <= n_missed;
                    4'hB: s_axi_rdata <= {16'd0, n_errors};
                    default: s_axi_rdata <= 32'd0;
                endcase
            end
            if (s_axi_rvalid && s_axi_rready) begin s_axi_rvalid <= 1'b0; s_axi_arready <= 1'b1; end
        end
    end

    // ------------------------------------------------------------------------
    // the radio's clock: enable, record words in, samples out
    // ------------------------------------------------------------------------
    (* ASYNC_REG = "TRUE" *) reg cdc_run_iq1;
    (* ASYNC_REG = "TRUE" *) reg cdc_run_iq2;
    (* ASYNC_REG = "TRUE" *) reg cdc_tx2_iq1;
    (* ASYNC_REG = "TRUE" *) reg cdc_tx2_iq2;
    (* ASYNC_REG = "TRUE" *) reg cdc_am_iq1;
    (* ASYNC_REG = "TRUE" *) reg cdc_am_iq2;
    (* ASYNC_REG = "TRUE" *) reg cdc_sel_iq1;
    (* ASYNC_REG = "TRUE" *) reg cdc_sel_iq2;
    // sel: this core has the DAC. on: it runs. Between the two (start and stop) the DAC gets zeros
    // and the DMA is not read, so that records never go out as samples.
    wire        on  = cdc_run_iq2;
    wire        sel = cdc_sel_iq2 || cdc_run_iq2;
    (* ASYNC_REG = "TRUE" *) reg cdc_go_iq1;
    (* ASYNC_REG = "TRUE" *) reg cdc_go_iq2;
    reg         primed;                            // the output FIFO was half full once: the DAC may start
    wire        dac_rd = dn_rd_en && on && cdc_go_iq2;
    reg  [1:0]  up_cnt;
    wire [9:0]  if_level;
    wire        want = on && (up_cnt == 2'd0) && (if_level < 10'd500);
    reg         of_ren_q, of_any;
    wire        of_empty;
    wire [23:0] of_data;

    always @(posedge iq_clk) begin
        cdc_run_iq1 <= run && iq_rst_n;
        cdc_run_iq2 <= cdc_run_iq1;
        cdc_sel_iq1 <= ctrl[0] && iq_rst_n;
        cdc_sel_iq2 <= cdc_sel_iq1;
        cdc_go_iq1  <= primed;
        cdc_go_iq2  <= cdc_go_iq1;
        cdc_am_iq1  <= ctrl[4];
        cdc_am_iq2  <= cdc_am_iq1;
        cdc_tx2_iq1 <= ctrl[3];
        cdc_tx2_iq2 <= cdc_tx2_iq1;
        if (!iq_rst_n || !on) begin
            up_cnt <= 2'd0; of_ren_q <= sel && dn_rd_en; of_any <= 1'b0;
            if (!iq_rst_n) cdc_und_tog <= 1'b0;
        end else begin
            // one word every four samples (AM: two) at most: 7.68 M words/s, the picture needs 5.3
            if (want || up_cnt != 2'd0) up_cnt <= (cdc_am_iq2 && up_cnt == 2'd1) ? 2'd0 : up_cnt + 2'd1;
            of_ren_q <= dn_rd_en;
            if (dac_rd && !of_empty) of_any <= 1'b1;
            if (dac_rd && of_empty) cdc_und_tog <= ~cdc_und_tog;
        end
    end
    assign up_rd_en = sel ? want : dn_rd_en;

    wire        if_empty, if_ren;
    wire [31:0] if_data;
    fmatv_afifo #(.W(32), .AW(9)) u_in (
        .wclk(iq_clk), .wrst_n(on), .w_en(up_rd_valid && on),
        .w_data(cdc_tx2_iq2 ? {up_q2_in, up_i2_in} : {up_q_in, up_i_in}), .w_level(if_level),
        .rclk(s_axi_aclk), .rrst_n(run), .r_en(if_ren), .r_data(if_data), .r_empty(if_empty));

    wire        o_valid;
    wire signed [11:0] o_i, o_q;
    wire [9:0]  of_level;
    always @(posedge s_axi_aclk) primed <= run && (primed || of_level >= 10'd256);
    fmatv_tx_core #(.SINE_MEM(SINE_MEM), .IQ_MEM(IQ_MEM), .COEF0_MEM(COEF0_MEM), .COEF1_MEM(COEF1_MEM),
                    .COEF2_MEM(COEF2_MEM), .COEF3_MEM(COEF3_MEM)) u_core (
        .clk(s_axi_aclk), .rst_n(run), .pal(ctrl[1]), .emphasis(ctrl[2]), .am(ctrl[4]), .dsb(ctrl[5]),
        .vgain(vgain), .center(center), .sinc(sinc), .again(again), .slevel(slevel),
        .i_empty(if_empty), .i_ren(if_ren), .i_data(if_data),
        .o_ready(of_level < 10'd480), .o_valid(o_valid), .o_i(o_i), .o_q(o_q),
        .lines(n_lines), .missed(n_missed), .errors(n_errors));
    fmatv_afifo #(.W(24), .AW(9)) u_out (
        .wclk(s_axi_aclk), .wrst_n(run), .w_en(o_valid), .w_data({o_q, o_i}), .w_level(of_level),
        .rclk(iq_clk), .rrst_n(on), .r_en(dac_rd), .r_data(of_data), .r_empty(of_empty));

    // the last sample stays if there is no new one; zeros before the first
    wire [15:0] fi = of_any ? {of_data[11:0], 4'd0} : 16'd0;
    wire [15:0] fq = of_any ? {of_data[23:12], 4'd0} : 16'd0;
    assign dn_rd_valid = sel ? of_ren_q : up_rd_valid;
    assign dn_i_out  = !sel? up_i_in  : cdc_tx2_iq2 ? 16'd0 : fi;
    assign dn_q_out  = !sel? up_q_in  : cdc_tx2_iq2 ? 16'd0 : fq;
    assign dn_i2_out = !sel? up_i2_in : cdc_tx2_iq2 ? fi : 16'd0;
    assign dn_q2_out = !sel? up_q2_in : cdc_tx2_iq2 ? fq : 16'd0;
endmodule
