`timescale 1ns / 1ps
// ============================================================================
// FM ATV transmitter: line records in, IQ at 30.72 MS/s out. One clock (100 MHz).
// ============================================================================
// Bit-exact with app/dvbt/test/fmtx_model.h; the record format is in app/dvbt/src/dvbt_fmtx.h.
//
//   loader  -> two line buffers, sound FIFO
//   encoder    raster, sync, burst, NTSC / PAL colour at 13.5 MS/s, one sample per five
//              clocks or slower
//   emphasis   ITU-R F.405-1, first order, at 13.5 MS/s
//   resampler  13.5 -> 30.72 MS/s, exactly 512/225: 12 taps, 512 phases, 4 multipliers
//   modulator  sound FM on its subcarrier, video + sound FM on the carrier: three clocks
//              per sample, one multiplier
//
// Each of the two pipelines (encoder with emphasis, resampler with modulator) starts a sample
// with a strobe that then runs down a shift register, s[t] and r[t]: the step of clock t is done
// under s[t]. Nothing stalls on the way; a new sample starts only if its result has room. The
// multipliers are shared by steps at different t modulo 5 (encoder) and 3 (modulator).
//
// The sample rate comes from the reader of the output (o_ready), nothing here counts time.
// AM ATV (am): 15.36 MS/s, 6 clocks per sample in both pipelines. Between encoder and resampler a filter gives the part
// in phase and the part a quarter turn away that takes the lower sideband off (dsb: not). The resampler does both, the
// modulator makes carrier - video, and adds the sound carrier. 4 more DSP48.
// Multipliers: 4 resampler, 2 colour encoder, 1 emphasis, 1 modulator = 8 DSP48.
// ============================================================================
module fmatv_tx_core #(
    parameter SINE_MEM  = "fmatv_front_sine.mem",
    parameter IQ_MEM    = "fmatv_tx_iq.mem",
    parameter COEF0_MEM = "fmatv_tx_coef0.mem",
    parameter COEF1_MEM = "fmatv_tx_coef1.mem",
    parameter COEF2_MEM = "fmatv_tx_coef2.mem",
    parameter COEF3_MEM = "fmatv_tx_coef3.mem"
) (
    input  wire               clk,
    input  wire               rst_n,
    // configuration, static while running
    input  wire               pal,
    input  wire               emphasis,
    input  wire               am,
    input  wire               dsb,
    input  wire signed [17:0] vgain,
    input  wire        [31:0] center,
    input  wire        [31:0] sinc,
    input  wire signed [17:0] again,
    input  wire signed [17:0] slevel,
    // record words
    input  wire               i_empty,
    output wire               i_ren,          // i_data is valid the clock after
    input  wire        [31:0] i_data,
    // samples: at most 16 more after o_ready falls
    input  wire               o_ready,
    output reg                o_valid,
    output reg  signed [11:0] o_i,
    output reg  signed [11:0] o_q,
    // counters
    output reg         [31:0] lines,          // picture lines sent
    output reg         [31:0] missed,         // picture lines without their record (black)
    output reg         [15:0] errors          // words skipped while looking for a record
);

    /* verilator lint_off UNUSEDSIGNAL */
    `include "fmatv_am_coef.vh"
    /* verilator lint_on UNUSEDSIGNAL */

    // ------------------------------------------------------------------------
    // 1. loader
    // ------------------------------------------------------------------------
    reg  [1:0]  full;
    reg         wslot, rslot;
    reg  [9:0]  slot_row [0:1];
    reg  [8:0]  idx;                          // word of the record
    reg         rd_q;                         // i_data is a word
    reg  [2:0]  n_aud;
    reg         release_slot;
    assign i_ren = !i_empty && !rd_q && !full[wslot];

    (* ram_style = "block" *) reg [31:0] lbuf [0:1023];
    reg         lb_we;
    reg  [9:0]  lb_wa;
    reg  [31:0] lb_wd;
    reg  [9:0]  lb_ra;
    reg  [31:0] lb_rd;
    always @(posedge clk) begin
        if (lb_we) lbuf[lb_wa] <= lb_wd;
        lb_rd <= lbuf[lb_ra];
    end

    // sound FIFO, 512 samples; a word of the record gives up to two
    (* ram_style = "block" *) reg signed [15:0] abuf [0:511];
    reg  [9:0]  aw, ar;
    reg         a_we;
    reg  [15:0] a_wd, a_hi;
    reg         a_hi_v;
    reg  signed [15:0] a_rd;
    always @(posedge clk) begin
        if (a_we) abuf[aw[8:0]] <= a_wd;
        a_rd <= abuf[ar[8:0]];
    end

    wire [8:0] lb_col = idx - 9'd3;
    always @(posedge clk) begin
        lb_we <= 1'b0;
        a_we  <= 1'b0;
        if (!rst_n) begin
            full <= 2'b00; wslot <= 1'b0; rslot <= 1'b0; idx <= 9'd0; rd_q <= 1'b0; n_aud <= 3'd0;
            slot_row[0] <= 10'd0; slot_row[1] <= 10'd0;
            aw <= 10'd0; a_hi_v <= 1'b0; a_hi <= 16'd0; a_wd <= 16'd0; errors <= 16'd0;
            lb_wa <= 10'd0; lb_wd <= 32'd0;
        end else begin
            rd_q <= i_ren;
            if (a_we) aw <= aw + 10'd1;
            if (a_hi_v) begin a_we <= 1'b1; a_wd <= a_hi; a_hi_v <= 1'b0; end
            if (release_slot) begin full[rslot] <= 1'b0; rslot <= ~rslot; end
            if (rd_q) begin
                idx <= idx + 9'd1;
                if (idx == 9'd0) begin
                    slot_row[wslot] <= i_data[9:0];
                    n_aud <= i_data[14:12];
                    if (i_data[31:16] != 16'hFA7E) begin
                        idx <= 9'd0;
                        errors <= errors + 16'd1;
                    end
                end else if (idx <= 9'd2) begin
                    if (n_aud > (idx[1] ? 3'd2 : 3'd0)) begin a_we <= 1'b1; a_wd <= i_data[15:0]; end
                    if (n_aud > (idx[1] ? 3'd3 : 3'd1)) begin a_hi_v <= 1'b1; a_hi <= i_data[31:16]; end
                end else begin
                    lb_we <= 1'b1;
                    lb_wa <= {wslot, lb_col};
                    lb_wd <= i_data;
                    if (idx == 9'd362) begin
                        idx <= 9'd0;
                        full[wslot] <= 1'b1;
                        wslot <= ~wslot;
                    end
                end
            end
        end
    end

    // ------------------------------------------------------------------------
    // 2. constants of the line standard (13.5 MHz samples, half lines, levels)
    // ------------------------------------------------------------------------
    wire        [9:0]  c_half  = pal ? 10'd432  : 10'd429;
    wire signed [11:0] c_act   = pal ? 12'sd133 : 12'sd123;
    wire        [9:0]  c_eq    = pal ? 10'd32   : 10'd31;
    wire        [9:0]  c_broad = pal ? 10'd368  : 10'd366;
    wire        [10:0] c_bs    = pal ? 11'd76   : 11'd72;       // burst, up to sample 105
    wire        [9:0]  c_hl    = pal ? 10'd625  : 10'd525;      // half lines of a field
    wire        [9:0]  c_vs    = pal ? 10'd0    : 10'd6;        // broad pulses from .. to
    wire        [9:0]  c_ve    = pal ? 10'd5    : 10'd12;
    wire        [9:0]  c_ve2   = pal ? 10'd10   : 10'd18;       // equalizing pulses until
    wire        [9:0]  c_pre   = pal ? 10'd620  : 10'd1023;     // and again from
    wire        [9:0]  c_vend  = pal ? 10'd620  : 10'd524;      // last picture half line + 1, field 1
    wire signed [15:0] c_sync  = pal ? -16'sd5376 : -16'sd5120;
    wire signed [15:0] c_black = pal ? 16'sd0 : 16'sd960;
    wire signed [15:0] c_bu    = pal ? -16'sd1901 : -16'sd2560;
    wire signed [15:0] c_bv    = pal ? 16'sd1901 : 16'sd0;
    wire signed [17:0] c_ky    = pal ? 18'sd14663 : 18'sd13840;
    wire signed [17:0] c_ku    = pal ? 18'sd12524 : 18'sd11822;
    wire signed [17:0] c_kv    = pal ? 18'sd17627 : 18'sd16638;
    wire        [31:0] c_scinc = pal ? 32'd1410536854 : 32'd1138817086;
    wire signed [17:0] c_emb   = pal ? 18'sd36174 : 18'sd22433;
    wire signed [17:0] c_emlo  = pal ? 18'sd18471 : 18'sd20724;
    wire signed [17:0] c_emhi  = pal ? 18'sd73894 : 18'sd76224;

    // ------------------------------------------------------------------------
    // 3. raster: stands still from s[0] to s[4]
    // ------------------------------------------------------------------------
    reg  [4:0]  sf_level;                     // samples waiting for the resampler
    reg  [2:0]  q;
    wire        s0 = (q == 3'd0) && (sf_level <= (am ? 5'd8 : 5'd10));   // five (AM: seven) more are on their way at most
    reg  [20:1] s;

    reg  [9:0]  nh;                           // sample of the half line
    reg  [10:0] n;                            // sample of the line
    reg  [9:0]  hm;                           // half line of the field
    reg         fld, second;                  // field 2; second half of the line
    reg         vsw, show, gate_f;
    // field 1: lines from half line 44 (line 23); field 2: from half line 45 (line 286 / 336)
    wire        vis  = (hm >= 10'd44 + {9'd0, fld}) && (hm < c_vend + {9'd0, fld});
    /* verilator lint_off UNUSEDSIGNAL */
    wire [9:0]  hrow = hm - 10'd44 - {9'd0, fld};               // even at the start of a line
    /* verilator lint_on UNUSEDSIGNAL */
    wire        have = full[rslot];
    wire        hit  = have && (slot_row[rslot] == {hrow[9:1], fld});
    wire        later = (slot_row[rslot][0] == fld) && (slot_row[rslot] > {hrow[9:1], fld});

    wire signed [11:0] x    = $signed({1'b0, n}) - c_act;       // pixel
    wire signed [11:0] cidx = (x >>> 1) + 12'sd2;               // chroma sample to fetch

    wire        is_broad = (hm >= c_vs) && (hm < c_ve);
    wire        is_eq    = (hm < c_vs) || (hm >= c_ve && hm < c_ve2) || (hm >= c_pre);
    wire        in_burst = !is_broad && !is_eq && (n >= c_bs) && (n < 11'd106);
    wire [1:0]  b_edge   = (n == c_bs || n == 11'd105) ? 2'd0 : (n == c_bs + 11'd1 || n == 11'd104) ? 2'd1 : 2'd3;

    function automatic signed [15:0] ramp(input signed [15:0] f, input [9:0] p, input [9:0] w);
        // pulse of w samples, edges of three samples: 1/8 1/2 7/8
        reg [9:0] e;
        begin
            e = (p < 10'd3) ? p : (p >= w) ? (w + 10'd2 - p) : 10'd3;
            ramp = (p > w + 10'd2) ? 16'sd0 : (e == 10'd0) ? (f >>> 3) : (e == 10'd1) ? (f >>> 1) :
                   (e == 10'd2) ? (f - (f >>> 3)) : f;
        end
    endfunction
    function automatic signed [15:0] shape(input signed [15:0] v, input [1:0] e);
        // edges of the picture and the burst: 1/4 1/2 3/4
        shape = (e == 2'd0) ? (v >>> 2) : (e == 2'd1) ? (v >>> 1) : (e == 2'd2) ? (v - (v >>> 2)) : v;
    endfunction
    function automatic signed [11:0] cfilt(input [7:0] g0, input [7:0] g1, input [7:0] g2, input [7:0] g3, input odd);
        // chroma low-pass 1 2 1, then x2 by linear interpolation; gain 8, grey (1024) taken off
        reg [11:0] f0, f1;
        begin
            f0 = {4'd0, g0} + {3'd0, g1, 1'b0} + {4'd0, g2};
            f1 = {4'd0, g1} + {3'd0, g2, 1'b0} + {4'd0, g3};
            cfilt = $signed(f0 + (odd ? f1 : f0)) - 12'sd1024;
        end
    endfunction

    // ------------------------------------------------------------------------
    // 4. encoder and emphasis
    // ------------------------------------------------------------------------
    (* ram_style = "block" *) reg signed [15:0] sine [0:1023];
    initial $readmemh(SINE_MEM, sine);
    reg  [9:0]          sn_a, sn2_a;
    reg  signed [15:0]  sn_d, sn2_d;          // second port: sound subcarrier

    reg                 cok, cf;              // chroma sample exists; this pixel takes one
    reg  [1:0]          ysel, csel;
    reg  [7:0]          a_y;
    reg  [31:0]         gb, gr;               // the four chroma samples around the pixel, oldest low
    wire [7:0]          cbyte = cok ? lb_rd[8*csel +: 8] : 8'd128;
    // F1, F2: what the raster says of the sample
    reg  signed [15:0]  f1_v, f1_u, f1_w, f2_v, f2_u, f2_w;
    reg                 f1_pic, f1_odd, f1_neg, f1_gate, f2_pic, f2_neg, f2_gate;
    reg  [1:0]          f1_edge, f2_edge;
    reg  signed [11:0]  b_cb, b_cr;
    reg  signed [17:0]  m1_a, m1_b, m2_a, m2_b, m3_b;
    reg  signed [24:0]  m3_a;
    /* verilator lint_off UNUSEDSIGNAL */
    reg  signed [35:0]  m1_p;
    reg  signed [42:0]  m3_p;
    /* verilator lint_on UNUSEDSIGNAL */
    reg  signed [35:0]  m2_p, m2_s;
    reg  signed [42:0]  m3_s;
    reg  signed [15:0]  y_s, u_s, w_s, c_v, c_u, c_w, d_x, d_x1, e_x;
    wire signed [15:0]  w_pic = f2_pic ? shape(w_s, f2_edge) : f2_w;
    reg                 c_gate, d_gate, e_gate;
    reg  [31:0]         sc;
    reg  signed [23:0]  lp;                   // low part of the emphasis, 6 fraction bits
    wire signed [24:0]  d_x6  = {{3{d_x[15]}}, d_x, 6'd0};
    wire signed [24:0]  d_x16 = {{3{d_x1[15]}}, d_x1, 6'd0};
    /* verilator lint_off UNUSEDSIGNAL */
    wire signed [36:0]  c_sum = {m2_s[35], m2_s} + {m2_p[35], m2_p};
    wire signed [43:0]  e_sum = {m3_s[42], m3_s} + {m3_p[42], m3_p};
    /* verilator lint_on UNUSEDSIGNAL */
    wire signed [21:0]  e_sh  = e_sum[43:22];
    wire signed [15:0]  e_out = !emphasis ? e_x : (e_sh > 22'sd32767) ? 16'sh7FFF : (e_sh < -22'sd32768) ? 16'sh8000 : e_sh[15:0];

    // AM: 47 taps, the odd ones and the centre. Sums of a pair for the part in phase, differences for the other one, in turn.
    reg  [12:1]         u;                    // runs down after s[20]
    reg  [5:0]          dw;                   // the sample just stored
    reg  signed [15:0]  cdl [0:23];
    reg                 ug, ug2;
    reg                 neg1;
    reg  [1:0]          uj1;
    reg  signed [36:0]  uacc, uacc_d, ut01, ut23;
    wire signed [36:0]  uinit = u[7] ? 37'sd65536 : dsb ? {{4{cdl[23][15]}}, cdl[23], 17'h10000} : {{5{cdl[23][15]}}, cdl[23], 16'h0} + 37'sd65536;
    wire signed [19:0]  ush_i = uacc_d[36:17], ush_q = uacc[36:17];
    wire signed [15:0]  u_i = (ush_i > 20'sd32767) ? 16'sh7FFF : (ush_i < -20'sd32768) ? 16'sh8000 : ush_i[15:0];
    wire signed [15:0]  u_q = (ush_q > 20'sd32767) ? 16'sh7FFF : (ush_q < -20'sd32768) ? 16'sh8000 : ush_q[15:0];
    wire signed [34:0]  up [0:3];
    genvar g;
    generate for (g = 0; g < 4; g = g + 1) begin : vsb
        localparam [5:0] G2 = 6'd2 * g;
        localparam [31:0] G = g;
        (* ram_style = "block" *) reg signed [15:0] mem [0:63];
        reg         we;
        reg  [5:0]  aa, ab;
        reg  signed [15:0] wd, ra, rb;
        reg  signed [16:0] pd;
        reg  signed [17:0] ucf;
        reg  signed [34:0] pr;
        assign up[g] = pr;
        always @(posedge clk) begin
            if (we) mem[aa] <= wd; else ra <= mem[aa];
            rb <= mem[ab];
            we <= !rst_n || (am && s[20]);
            wd <= rst_n ? e_out : 16'sd0;
            if (!rst_n) aa <= aa + 6'd1;
            else if (s[20]) aa <= dw + 6'd1;
            else if (u[1] || u[3] || u[5]) aa <= dw - 6'd24 - G2 - {u[5], u[3], 3'd0};
            if (u[1] || u[3] || u[5]) ab <= dw - 6'd22 + G2 + {u[5], u[3], 3'd0};
            pd <= neg1 ? ra - rb : ra + rb;
            ucf <= dsb ? 18'sd0 : neg1 ? am_txq({28'd0, uj1, G[1:0]}) : am_txi({28'd0, uj1, G[1:0]});
            pr <= pd * ucf;
        end
    end endgenerate
    integer ci;
    always @(posedge clk) begin
        // ra, rb: pair 0..3 in clocks 3 and 4, 4..7 in 5 and 6, 8..11 in 7 and 8
        neg1 <= u[3] || u[5] || u[7];
        if (u[2] || u[4] || u[6]) uj1 <= u[6] ? 2'd2 : u[4] ? 2'd1 : 2'd0;
        ut01 <= {{2{up[0][34]}}, up[0]} + {{2{up[1][34]}}, up[1]};
        ut23 <= {{2{up[2][34]}}, up[2]} + {{2{up[3][34]}}, up[3]};
        uacc   <= ((u[6] || u[7]) ? uinit : uacc_d) + ut01 + ut23;
        uacc_d <= uacc;
        if (!rst_n || s[20]) begin
            cdl[0] <= rst_n ? e_out : 16'sd0;
            for (ci = 1; ci < 24; ci = ci + 1) cdl[ci] <= cdl[ci-1];
        end
        if (s[20]) ug <= e_gate;
        if (u[6]) ug2 <= ug;
        if (!rst_n) begin u <= 12'd0; dw <= 6'd0; end
        else begin
            u <= {u[11:1], am && s[20]};
            if (s[20]) dw <= dw + 6'd1;
        end
    end

    // samples waiting for the resampler: {sound runs, sample}
    reg  [16:0]         sf [0:15];
    reg  [3:0]          sf_w, sf_r;
    wire                sf_pop;
    wire [16:0]         sf_q = sf[sf_r];
    reg  [15:0]         sg [0:15];            // AM: the part a quarter turn away
    wire                sf_push = am ? u[12] : s[20];

    always @(posedge clk) begin
        sn_d <= sine[sn_a];
        sn2_d <= sine[sn2_a];
        m1_p <= m1_a * m1_b;
        m2_p <= m2_a * m2_b;
        m3_p <= m3_a * m3_b;
        release_slot <= 1'b0;
        if (!rst_n) begin
            q <= 3'd0; s <= 20'd0; nh <= 10'd0; n <= 11'd0; hm <= 10'd0; fld <= 1'b0; second <= 1'b0;
            vsw <= 1'b0; show <= 1'b0; gate_f <= 1'b0; lines <= 32'd0; missed <= 32'd0;
            sc <= 32'd0; lp <= 24'sd0; d_x <= 16'sd0; d_x1 <= 16'sd0;
            gb <= {4{8'd128}}; gr <= {4{8'd128}};
            sf_w <= 4'd0; sf_r <= 4'd0; sf_level <= 5'd0;
        end else begin
            s <= {s[19:1], s0};
            if (s0 || q != 3'd0) q <= (q == (am ? 3'd5 : 3'd4)) ? 3'd0 : q + 3'd1;

            if (s0) begin
                if (n == 11'd0) begin
                    vsw  <= ~vsw;
                    show <= vis && hit;
                    if (hm == 10'd80 && !fld) gate_f <= 1'b1;
                    if (vis) begin
                        if (hit) lines <= lines + 32'd1; else missed <= missed + 32'd1;
                        // a wrong row is dropped, unless it is the start of a field or a later row
                        // of this one: that waits for its line
                        if (have && !hit && !later && slot_row[rslot] > 10'd1) release_slot <= 1'b1;
                    end
                end
                lb_ra <= {rslot, x[10:2]};
                ysel  <= x[1:0];
            end
            if (s[1]) begin
                lb_ra <= {rslot, 9'd180 + cidx[10:2]};
                csel  <= cidx[1:0];
                cok   <= show && (cidx >= 12'sd0) && (cidx < 12'sd360);
                cf    <= !x[0];
            end
            if (s[2]) begin
                a_y   <= lb_rd[8*ysel +: 8];
                lb_ra <= {rslot, 9'd270 + cidx[10:2]};
            end
            if (s[3] && cf) gb <= {cbyte, gb[31:8]};
            if (s[4]) begin
                if (cf) gr <= {cbyte, gr[31:8]};
                f1_v <= is_broad ? ramp(c_sync, nh, c_broad) : is_eq ? ramp(c_sync, nh, c_eq) :
                        !second ? ramp(c_sync, nh, 10'd63) : 16'sd0;
                f1_u <= in_burst ? shape(c_bu, b_edge) : 16'sd0;
                f1_w <= in_burst ? shape(c_bv, b_edge) : 16'sd0;
                f1_pic  <= show && !is_eq && (x >= 12'sd0) && (x < 12'sd720);
                f1_edge <= (x == 12'sd0 || x == 12'sd719) ? 2'd0 : (x == 12'sd1 || x == 12'sd718) ? 2'd1 :
                           (x == 12'sd2 || x == 12'sd717) ? 2'd2 : 2'd3;
                f1_odd  <= x[0];
                f1_neg  <= pal && vsw;
                f1_gate <= gate_f;
                if (show && x == 12'sd719) release_slot <= 1'b1;
                if (nh == c_half - 10'd1) begin
                    nh <= 10'd0;
                    second <= ~second;
                    n <= second ? 11'd0 : n + 11'd1;
                    if (hm == c_hl - 10'd1) begin hm <= 10'd0; fld <= ~fld; end
                    else hm <= hm + 10'd1;
                end else begin
                    nh <= nh + 10'd1;
                    n  <= n + 11'd1;
                end
            end
            // scaling to composite units
            if (s[5]) begin
                b_cb <= cfilt(gb[7:0], gb[15:8], gb[23:16], gb[31:24], f1_odd);
                b_cr <= cfilt(gr[7:0], gr[15:8], gr[23:16], gr[31:24], f1_odd);
                m1_a <= $signed({10'd0, a_y}) - 18'sd16;
                m1_b <= c_ky;
            end
            if (s[6]) begin m1_a <= {{6{b_cb[11]}}, b_cb}; m1_b <= c_ku; end
            if (s[7]) begin m1_a <= {{6{b_cr[11]}}, b_cr}; m1_b <= c_kv; y_s <= m1_p[23:8] + c_black; end
            if (s[8]) begin
                u_s <= m1_p[26:11];
                f2_v <= f1_v; f2_u <= f1_u; f2_w <= f1_w; f2_pic <= f1_pic; f2_edge <= f1_edge;
                f2_neg <= f1_neg; f2_gate <= f1_gate;
            end
            // colour subcarrier
            if (s[9]) begin w_s <= m1_p[26:11]; sn_a <= sc[31:22]; end
            if (s[10]) begin
                c_v <= f2_pic ? shape(y_s, f2_edge) : f2_v;
                c_u <= f2_pic ? shape(u_s, f2_edge) : f2_u;
                c_w <= f2_neg ? -w_pic : w_pic;
                c_gate <= f2_gate;
                sn_a <= sc[31:22] + 10'd256;
                sc <= sc + c_scinc;
            end
            if (s[11]) begin m2_a <= {{2{c_u[15]}}, c_u}; m2_b <= {{2{sn_d[15]}}, sn_d}; end
            if (s[12]) begin m2_a <= {{2{c_w[15]}}, c_w}; m2_b <= {{2{sn_d[15]}}, sn_d}; end
            if (s[13]) m2_s <= m2_p;
            if (s[14]) begin d_x <= c_v + c_sum[30:15]; d_x1 <= d_x; d_gate <= c_gate; end
            // emphasis: low part, then x * low gain + (x - low part) * high gain
            if (s[15]) begin m3_a <= d_x6 + d_x16 - {lp, 1'b0}; m3_b <= c_emb; end
            if (s[17]) begin lp <= lp + m3_p[40:17]; m3_a <= d_x6; m3_b <= c_emlo; end
            if (s[18]) begin m3_a <= d_x6 - {lp[23], lp}; m3_b <= c_emhi; e_x <= d_x; e_gate <= d_gate; end
            if (s[19]) m3_s <= m3_p;
            if (sf_push) begin
                sf[sf_w] <= am ? {ug2, u_i} : {e_gate, e_out};
                sg[sf_w] <= u_q;
                sf_w <= sf_w + 4'd1;
            end
            if (sf_pop) sf_r <= sf_r + 4'd1;
            sf_level <= sf_level + {4'd0, sf_push} - {4'd0, sf_pop};
        end
    end

    // ------------------------------------------------------------------------
    // 5. resampler and modulator
    // ------------------------------------------------------------------------
    reg  [2:0]          rq;
    reg  [8:0]          rpos;                 // position between two samples, 1/512
    wire [9:0]          rnext = {1'b0, rpos} + (am ? 10'd450 : 10'd225);
    wire                r0 = (rq == 3'd0) && o_ready && (!rnext[9] || sf_level != 5'd0);
    reg  [16:1]         r;
    reg  signed [15:0]  hist [0:11];
    reg  signed [15:0]  hisq [0:11];          // AM: the other part, in the second three clocks
    wire                hq   = am && (r[3] || r[4] || r[5]);
    wire                rend = am ? r[5] : r[2];
    reg                 gate;
    reg  [8:1]          rg;                   // the gate as it was when the sample started
    assign sf_pop = rend && rnext[9];

    (* ram_style = "block" *) reg signed [15:0] coef0 [0:2047];
    (* ram_style = "block" *) reg signed [15:0] coef1 [0:2047];
    (* ram_style = "block" *) reg signed [15:0] coef2 [0:2047];
    (* ram_style = "block" *) reg signed [15:0] coef3 [0:2047];
    initial begin
        $readmemh(COEF0_MEM, coef0); $readmemh(COEF1_MEM, coef1);
        $readmemh(COEF2_MEM, coef2); $readmemh(COEF3_MEM, coef3);
    end
    wire [1:0]          rj = rend || r[2] ? 2'd2 : r[1] || (am && r[4]) ? 2'd1 : 2'd0;
    reg  [10:0]         co_a;
    reg  signed [15:0]  co_d [0:3];
    reg  signed [15:0]  hs [0:3];
    reg  signed [15:0]  hs2 [0:3];
    reg  signed [31:0]  mp [0:3];
    reg  signed [33:0]  acc [0:3];
    reg  signed [35:0]  t01, t23;
    /* verilator lint_off UNUSEDSIGNAL */
    wire signed [35:0]  tsum = t01 + t23;
    /* verilator lint_on UNUSEDSIGNAL */
    wire signed [20:0]  tsh  = tsum[35:15];
    wire signed [15:0]  tsat = (tsh > 21'sd32767) ? 16'sh7FFF : (tsh < -21'sd32768) ? 16'sh8000 : tsh[15:0];
    reg  signed [15:0]  v, vq;

    reg  signed [15:0]  a0, a1;
    reg  [9:0]          atick;
    wire                alast = (atick == (am ? 10'd319 : 10'd639));
    /* verilator lint_off UNUSEDSIGNAL */
    reg  signed [25:0]  aacc;
    /* verilator lint_on UNUSEDSIGNAL */
    reg  signed [17:0]  m4_a, m4_b;
    reg  signed [35:0]  m4_p;
    reg  [31:0]         sph, ph, vi;

    (* ram_style = "block" *) reg signed [11:0] iqt [0:4095];
    initial $readmemh(IQ_MEM, iqt);
    reg  [11:0]         iq_a, iq_b;
    reg  signed [11:0]  t_i, t_q;
    /* verilator lint_off UNUSEDSIGNAL */
    reg  signed [31:0]  am_i, am_q;           // AM: 1/2^18 DAC step
    /* verilator lint_on UNUSEDSIGNAL */
    function automatic signed [11:0] sat12(input signed [13:0] a);
        sat12 = (a > 14'sd2047) ? 12'sd2047 : (a < -14'sd2048) ? -12'sd2048 : a[11:0];
    endfunction

    integer m;
    always @(posedge clk) begin
        co_a <= {rpos, rj};
        co_d[0] <= coef0[co_a]; co_d[1] <= coef1[co_a]; co_d[2] <= coef2[co_a]; co_d[3] <= coef3[co_a];
        for (m = 0; m < 4; m = m + 1) begin
            hs[m]  <= hq ? hisq[{rj, 2'b00} + m[3:0]] : hist[{rj, 2'b00} + m[3:0]];
            hs2[m] <= hs[m];
            mp[m]  <= co_d[m] * hs2[m];
            if (r[3] || (am && r[6])) acc[m] <= {{2{mp[m][31]}}, mp[m]};
            else if (r[4] || r[5] || (am && (r[7] || r[8]))) acc[m] <= acc[m] + {{2{mp[m][31]}}, mp[m]};
        end
        m4_p <= m4_a * m4_b;
        t_i  <= iqt[iq_b];
        t_q  <= iqt[iq_a];
        o_i  <= am ? sat12(am_i[31:18]) : t_i;
        o_q  <= am ? sat12(am_q[31:18]) : t_q;
        if (!rst_n) begin
            rq <= 3'd0; r <= 16'd0; rg <= 8'd0; rpos <= 9'd0; gate <= 1'b0;
            for (m = 0; m < 12; m = m + 1) begin hist[m] <= 16'sd0; hisq[m] <= 16'sd0; end
            a0 <= 16'sd0; a1 <= 16'sd0; atick <= 10'd0; aacc <= 26'sd0; ar <= 10'd0;
            sph <= 32'd0; ph <= 32'd0; o_valid <= 1'b0;
        end else begin
            if (r0 || rq != 3'd0) rq <= (rq == (am ? 3'd5 : 3'd2)) ? 3'd0 : rq + 3'd1;
            r  <= {r[15:1], r0};
            rg <= {rg[7:1], gate};
            if (rend) begin
                rpos <= rnext[8:0];
                if (rnext[9]) begin
                    for (m = 0; m < 11; m = m + 1) begin hist[m] <= hist[m+1]; hisq[m] <= hisq[m+1]; end
                    hist[11] <= sf_q[15:0];
                    hisq[11] <= sg[sf_r];
                    gate <= sf_q[16];
                end
            end
            if (r[6] || (am && r[9])) begin
                t01 <= {{2{acc[0][33]}}, acc[0]} + {{2{acc[1][33]}}, acc[1]};
                t23 <= {{2{acc[2][33]}}, acc[2]} + {{2{acc[3][33]}}, acc[3]} + 36'sd16384;
            end
            if (r[7]) v <= tsat;
            if (r[10]) vq <= tsat;
            // sound: 48 kHz samples joined by straight lines, 640 steps each (AM: 320)
            if (r[8]) begin
                m4_a <= aacc[25:8]; m4_b <= again;
                sn2_a <= sph[31:22];
                if (rg[8]) begin
                    aacc <= aacc + {{10{a1[15]}}, a1} - {{10{a0[15]}}, a0};
                    atick <= alast ? 10'd0 : atick + 10'd1;
                    if (alast) begin
                        a0 <= a1;
                        if (ar != aw) begin a1 <= a_rd; ar <= ar + 10'd1; end
                    end
                end
            end
            if (r[9])  begin m4_a <= {{2{v[15]}}, v}; m4_b <= vgain; if (am) sn2_a <= sph[31:22] + 10'd256; end
            if (r[10]) begin
                m4_a <= {{2{sn2_d[15]}}, sn2_d}; m4_b <= slevel;
                sph <= sph + sinc + (am ? {{4{m4_p[35]}}, m4_p[35:8]} : {{6{m4_p[35]}}, m4_p[35:10]});
            end
            if (r[11]) vi <= center + (am ? ~m4_p[31:0] : m4_p[31:0]);
            if (am) begin
                if (r[11]) begin m4_a <= {{2{sn2_d[15]}}, sn2_d}; m4_b <= slevel; end
                if (r[12]) begin m4_a <= {{2{vq[15]}}, vq}; m4_b <= vgain; am_q <= m4_p[31:0] + 32'd131073; end
                if (r[13]) am_i <= vi + m4_p[31:0];
                if (r[14]) am_q <= am_q + ~m4_p[31:0];
            end
            if (r[12]) begin
                iq_a <= ph[31:20]; iq_b <= ph[31:20] + 12'd1024;
                ph <= ph + vi + m4_p[31:0];
            end
            o_valid <= am ? r[15] : r[14];
        end
    end
    /* verilator lint_off UNUSEDSIGNAL */
    wire unused = r[16];
    /* verilator lint_on UNUSEDSIGNAL */
endmodule
