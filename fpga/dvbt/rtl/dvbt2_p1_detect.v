`timescale 1ns / 1ps

// ============================================================================
// DVB-T2 P1 symbol detector (docs/t2_rx_front_end.md)
// ============================================================================
// The P1 symbol is C | A | B: A is a 1K OFDM symbol of 1024 samples, C a copy
// of its first 542 samples and B a copy of its last 482, both shifted up in
// frequency by one 1K carrier (1/1024 of the sample rate). Two correlators
// look for that:
//
//   u[n]  = x[n] exp(-j 2 pi n / 1024)                 the input shifted down
//   sC[n] = sum over 542 samples of x[n] conj(u[n - 542])     (C against A)
//   sB[n] = sum over 482 samples of u[n] conj(x[n - 482])     (A against B)
//   m[n]  = |sC[n - 964]| + |sB[n]|
//
// Both sums peak at their full length on the last sample of P1 (the peak of sC
// is 964 samples earlier, hence the delay), and m is about 1024 times the mean
// power of the signal there. Ordinary OFDM symbols and noise give about 40
// times the mean power. A P1 is declared when m exceeds thr times the mean
// power (thr = 256: a quarter of the clean peak, reached down to about -4 dB
// SNR). The detector then follows the maximum and gives p1_strobe 128 samples
// after the last new maximum, i.e. 128 samples (plus a few of pipeline, plus
// or minus the noise on the position of the maximum) after the end of P1.
//
// p1_hold is high from the threshold crossing to the strobe. gi_sync uses it
// to freeze its tracker over the P1 (which has no guard interval) and the
// strobe to move its symbol grid by the P1 length; neither needs the position
// of P1 to better than a few hundred samples, because the grid itself is
// exact. That is why a plain maximum search is enough here.
//
// All stages advance on in_valid.
// ============================================================================

module dvbt2_p1_detect (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        in_valid,
    input  wire signed [15:0] in_i,
    input  wire signed [15:0] in_q,
    input  wire [9:0]  thr,          // m > thr * mean power declares a P1 (256 = 1/4 of the clean peak)

    output reg         p1_hold,      // threshold crossed, strobe not given yet
    output reg         p1_strobe,    // one clock, about 128 samples after the end of P1
    output reg  [31:0] p1_peak,      // m at the last detected peak, in units of mean power / 256
    output reg  [15:0] p1_count      // P1 symbols detected since reset
);

    wire en = in_valid;

    // 1024-step rotation table {sin, cos}, 9-bit signed
    (* rom_style = "block" *) reg [17:0] rot_rom [0:1023];
    initial begin
`include "dvbt2_p1rot_init.vh"
    end

    // ---- stage 1: sample, rotation phase, x delayed by 482 ----
    reg [9:0]  ph;
    reg [17:0] w1;
    reg signed [15:0] x1_i, x1_q;
    wire [31:0] xd1;
    dvbt2_delay #(.W(32), .LEN(482), .AW(9)) u_dx (
        .clk(clk), .rst_n(rst_n), .en(en), .d({in_q, in_i}), .q(xd1));
    always @(posedge clk) begin
        if (!rst_n) begin
            ph <= 10'd0; w1 <= 18'd0; x1_i <= 16'sd0; x1_q <= 16'sd0;
        end else if (en) begin
            ph   <= ph + 10'd1;
            w1   <= rot_rom[ph];
            x1_i <= in_i;
            x1_q <= in_q;
        end
    end
    wire signed [8:0] w_c = w1[8:0];
    wire signed [8:0] w_s = w1[17:9];

    // ---- stage 2: u = x conj(w) / 256, u delayed by 542 ----
    /* verilator lint_off UNUSEDSIGNAL */
    wire signed [25:0] u_re_full = x1_i * w_c + x1_q * w_s;
    wire signed [25:0] u_im_full = x1_q * w_c - x1_i * w_s;
    /* verilator lint_on UNUSEDSIGNAL */
    wire signed [16:0] u_re = u_re_full[24:8];
    wire signed [16:0] u_im = u_im_full[24:8];
    reg signed [16:0] u2_i, u2_q;
    reg signed [15:0] x2_i, x2_q, xd2_i, xd2_q;
    wire [33:0] ud2;
    dvbt2_delay #(.W(34), .LEN(542), .AW(10)) u_du (
        .clk(clk), .rst_n(rst_n), .en(en), .d({u_im, u_re}), .q(ud2));
    always @(posedge clk) begin
        if (!rst_n) begin
            u2_i <= 17'sd0; u2_q <= 17'sd0; x2_i <= 16'sd0; x2_q <= 16'sd0; xd2_i <= 16'sd0; xd2_q <= 16'sd0;
        end else if (en) begin
            u2_i  <= u_re;        u2_q  <= u_im;
            x2_i  <= x1_i;        x2_q  <= x1_q;
            xd2_i <= xd1[15:0];   xd2_q <= xd1[31:16];
        end
    end
    wire signed [16:0] ud2_i = ud2[16:0];
    wire signed [16:0] ud2_q = ud2[33:17];

    // ---- stage 3: the two products and the power, each / 256 ----
    /* verilator lint_off UNUSEDSIGNAL */
    wire signed [34:0] pc_re_full = x2_i * ud2_i + x2_q * ud2_q;      // x[n] conj(u[n-542])
    wire signed [34:0] pc_im_full = x2_q * ud2_i - x2_i * ud2_q;
    wire signed [34:0] pb_re_full = u2_i * xd2_i + u2_q * xd2_q;      // u[n] conj(x[n-482])
    wire signed [34:0] pb_im_full = u2_q * xd2_i - u2_i * xd2_q;
    wire signed [32:0] pw_full    = x2_i * x2_i + x2_q * x2_q;
    /* verilator lint_on UNUSEDSIGNAL */
    wire signed [24:0] pc_re = pc_re_full[32:8], pc_im = pc_im_full[32:8];
    wire signed [24:0] pb_re = pb_re_full[32:8], pb_im = pb_im_full[32:8];
    reg signed [24:0] pc3_re, pc3_im, pb3_re, pb3_im;
    reg [24:0]        pw3;
    wire [49:0] pcd3, pbd3;
    dvbt2_delay #(.W(50), .LEN(542), .AW(10)) u_dpc (
        .clk(clk), .rst_n(rst_n), .en(en), .d({pc_im, pc_re}), .q(pcd3));
    dvbt2_delay #(.W(50), .LEN(482), .AW(9)) u_dpb (
        .clk(clk), .rst_n(rst_n), .en(en), .d({pb_im, pb_re}), .q(pbd3));
    always @(posedge clk) begin
        if (!rst_n) begin
            pc3_re <= 25'sd0; pc3_im <= 25'sd0; pb3_re <= 25'sd0; pb3_im <= 25'sd0; pw3 <= 25'd0;
        end else if (en) begin
            pc3_re <= pc_re; pc3_im <= pc_im; pb3_re <= pb_re; pb3_im <= pb_im;
            pw3    <= pw_full[32:8];
        end
    end
    wire signed [24:0] pcd3_re = pcd3[24:0], pcd3_im = pcd3[49:25];
    wire signed [24:0] pbd3_re = pbd3[24:0], pbd3_im = pbd3[49:25];

    // ---- stage 4: moving sums over 542 and 482 samples, mean power (time constant 512 samples) ----
    reg signed [35:0] sc_re, sc_im, sb_re, sb_im;
    reg [33:0]        pw_iir;                           // mean power / 256, 9 fraction bits
    wire [33:0]       pw_iir_next = pw_iir - {9'd0, pw_iir[33:9]} + {9'd0, pw3};
    // The threshold follows the largest mean power of the last 2000 samples or so: the sums look back
    // 1500 samples, and a signal that stops must not look like a P1 against the power that is left.
    reg [33:0]        pw_hold;
    wire [33:0]       pw_dec = pw_hold - {11'd0, pw_hold[33:11]};
    always @(posedge clk) begin
        if (!rst_n) begin
            sc_re <= 36'sd0; sc_im <= 36'sd0; sb_re <= 36'sd0; sb_im <= 36'sd0; pw_iir <= 34'd0; pw_hold <= 34'd0;
        end else if (en) begin
            sc_re  <= sc_re + {{11{pc3_re[24]}}, pc3_re} - {{11{pcd3_re[24]}}, pcd3_re};
            sc_im  <= sc_im + {{11{pc3_im[24]}}, pc3_im} - {{11{pcd3_im[24]}}, pcd3_im};
            sb_re  <= sb_re + {{11{pb3_re[24]}}, pb3_re} - {{11{pbd3_re[24]}}, pbd3_re};
            sb_im  <= sb_im + {{11{pb3_im[24]}}, pb3_im} - {{11{pbd3_im[24]}}, pbd3_im};
            pw_iir <= pw_iir_next;
            pw_hold <= (pw_iir_next > pw_dec) ? pw_iir_next : pw_dec;
        end
    end

    // ---- stage 5: magnitudes (max + 3/8 min), |sC| delayed by 964 ----
    function [35:0] mag36;
        input signed [35:0] re;
        input signed [35:0] im;
        /* verilator lint_off UNUSEDSIGNAL */
        reg [35:0] a, b, mx, mn;
        /* verilator lint_on UNUSEDSIGNAL */
        begin
            a  = re[35] ? (~re + 36'd1) : re;
            b  = im[35] ? (~im + 36'd1) : im;
            mx = (a >= b) ? a : b;
            mn = (a >= b) ? b : a;
            mag36 = mx + {2'b0, mn[35:2]} + {3'b0, mn[35:3]};
        end
    endfunction
    wire [35:0] mag_c = mag36(sc_re, sc_im);
    wire [35:0] mag_b = mag36(sb_re, sb_im);
    reg  [35:0] mb5;
    wire [35:0] mcd5;
    dvbt2_delay #(.W(36), .LEN(964), .AW(10)) u_dmc (
        .clk(clk), .rst_n(rst_n), .en(en), .d(mag_c), .q(mcd5));
    always @(posedge clk) begin
        if (!rst_n) mb5 <= 36'd0;
        else if (en) mb5 <= mag_b;
    end

    // ---- stage 6: metric, threshold, maximum search ----
    wire [36:0] m6      = {1'b0, mcd5} + {1'b0, mb5};
    wire [34:0] thr_val = thr * pw_hold[33:9];
    localparam [1:0] ST_IDLE = 2'd0, ST_TRACK = 2'd1, ST_OFF = 2'd2;
    reg [1:0]  st;
    reg [36:0] m_max;
    reg [10:0] age;
    reg [11:0] warm;                                     // no detection until the delay lines are full
    always @(posedge clk) begin
        if (!rst_n) begin
            st <= ST_IDLE; m_max <= 37'd0; age <= 11'd0; warm <= 12'd0;
            p1_hold <= 1'b0; p1_strobe <= 1'b0; p1_peak <= 32'd0; p1_count <= 16'd0;
        end else begin
            p1_strobe <= 1'b0;
            if (en) begin
                if (warm != 12'd2600) warm <= warm + 12'd1;
                case (st)
                    ST_IDLE: begin
                        if (warm == 12'd2600 && m6 > {2'b0, thr_val} && pw_hold[33:9] != 25'd0) begin
                            st <= ST_TRACK; m_max <= m6; age <= 11'd0; p1_hold <= 1'b1;
                        end
                    end
                    ST_TRACK: begin
                        if (m6 > m_max) begin
                            m_max <= m6; age <= 11'd0;
                        end else if (age == 11'd127) begin
                            st <= ST_OFF; age <= 11'd0; p1_hold <= 1'b0; p1_strobe <= 1'b1;
                            p1_peak  <= (|m_max[36:32]) ? 32'hFFFF_FFFF : m_max[31:0];
                            p1_count <= p1_count + 16'd1;
                        end else begin
                            age <= age + 11'd1;
                        end
                    end
                    default: begin                       // nothing for 1024 samples after a P1
                        if (age == 11'd1023) st <= ST_IDLE;
                        else age <= age + 11'd1;
                    end
                endcase
            end
        end
    end

endmodule
