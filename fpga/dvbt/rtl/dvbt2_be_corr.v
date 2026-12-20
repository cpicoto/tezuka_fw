`timescale 1ns / 1ps

// ============================================================================
// DVB-T2 receive back end: per-symbol correction (docs/t2_rx_back_end.md 4.1)
// ============================================================================
// Takes the word stream of dvbt2_eq (a header word, then 1705 carriers of
// 12-bit I, 12-bit Q and 8-bit CSI) and does in hardware what
// dvbt2_rxword_equalize() does in software: one complex factor and one phase
// slope per symbol, from the symbol's pilots, and the noise on the pilots.
//
//   pass 1  as the carriers arrive: turned by the slope found so far, the
//           pilots summed per half of the band with a power-of-two weight
//           from the CSI; the carriers are kept in a buffer
//   then    CORDIC on the two sums, slope step, common phase, gain (divider)
//   pass 2  the buffered carriers turned and scaled; the data carriers leave
//           as cells (9 + 9 bits, unit amplitude 128) in carrier order, the
//           pilot errors of the data symbols are squared and summed
//
// Pass 2 of a symbol runs while the next symbol arrives. It starts when the
// frequency de-interleaver table of the symbol is ready (tab_ready, from
// dvbt2_be_map) and must have started before the next header.
//
// A frame starts with the header of symbol 0 while `enable` is 1. Symbols
// must follow in order up to cfg_syms - 1; anything else aborts the frame.
// sim/t2_be_model.h (t2be::Corr) is the bit-accurate model.
// ============================================================================

module dvbt2_be_corr (
    input  wire        clk,
    input  wire        rst_n,

    input  wire        enable,
    input  wire [2:0]  cfg_ppi,      // pilot pattern: 0..4 = PP1..PP5, 5 = PP7
    input  wire [11:0] cfg_syms,     // symbols per frame, the 8 P2 symbols included
    input  wire        cfg_fc,       // the last symbol is a frame closing symbol

    input  wire        in_valid,
    input  wire [31:0] in_data,

    // to dvbt2_be_map
    output reg         hdr_valid,    // a symbol of the frame starts to arrive
    output reg  [11:0] hdr_sym,
    output reg  [1:0]  hdr_kind,     // 0 P2, 1 data, 2 frame closing
    input  wire        tab_ready,
    output reg         p2_start,     // pass 2 of a symbol starts
    output reg  [11:0] p2_sym,
    output reg  [1:0]  p2_kind,
    output reg         cell_valid,
    output reg  signed [8:0] cell_re,
    output reg  signed [8:0] cell_im,
    output reg         sym_done,     // pass 2 is through
    output reg         frame_done,   // with sym_done of the last symbol: noise_* are those of the frame
    output reg  [33:0] noise_sum,
    output reg  [19:0] noise_cnt,
    output reg         frame_abort,

    // status
    output reg  signed [19:0] theta, // slope, 2^-24 turn per carrier
    output reg  [15:0] gain,         // of the last symbol
    output reg  [17:0] cpe,          // common phase of the last symbol, 2^-18 turn
    output reg  [15:0] abort_count
);

`include "dvbt2_be_tab.vh"

    localparam [10:0] K_LAST = 11'd1704;

    // ------------------------------------------------------------------ tables
    (* rom_style = "block" *) reg [0:0]  pil_rom [0:16383];   // {select, carrier}: continual pilots, P2 reserved, PN
    (* rom_style = "block" *) reg [21:0] sc_rom  [0:1023];    // {sin, cos} of a quarter wave
    initial begin
        $readmemb("dvbt2_be_pilot.mem", pil_rom);
        $readmemh("dvbt2_be_sincos.mem", sc_rom);
    end
    wire [13:0] pil_aa, pil_ab;
    reg         pil_qa, pil_qb;
    wire [9:0]  sc_aa, sc_ab;

    reg  [21:0] sc_qa, sc_qb;
    always @(posedge clk) begin
        pil_qa <= pil_rom[pil_aa][0];
        pil_qb <= pil_rom[pil_ab][0];
        sc_qa  <= sc_rom[sc_aa];
        sc_qb  <= sc_rom[sc_ab];
    end

    // carrier buffer
    (* ram_style = "block" *) reg [23:0] cbuf [0:2047];
    reg         cb_we;
    reg  [10:0] cb_wa;
    wire [10:0] cb_ra;
    reg  [23:0] cb_wd;
    // the output register stays with the memory (Vivado would pull it into the multipliers behind it)
    (* dont_touch = "true" *) reg [23:0] cb_q;
    always @(posedge clk) begin
        if (cb_we) cbuf[cb_wa] <= cb_wd;
        cb_q <= cbuf[cb_ra];
    end

    // per pilot pattern
    function [6:0] f_dxdy; input [2:0] p; begin
        case (p) 3'd0: f_dxdy = 7'd12; 3'd1: f_dxdy = 7'd12; 3'd2: f_dxdy = 7'd24; 3'd3: f_dxdy = 7'd24; 3'd4: f_dxdy = 7'd48; default: f_dxdy = 7'd96; endcase
    end endfunction
    function [4:0] f_dx; input [2:0] p; begin
        case (p) 3'd0: f_dx = 5'd3; 3'd1: f_dx = 5'd6; 3'd2: f_dx = 5'd6; 3'd3: f_dx = 5'd12; 3'd4: f_dx = 5'd12; default: f_dx = 5'd24; endcase
    end endfunction
    function f_dy4; input [2:0] p; begin f_dy4 = (p != 3'd1) && (p != 3'd3); end endfunction
    function [1:0] f_spc; input [2:0] p; begin
        case (p) 3'd0: f_spc = 2'd1; 3'd1: f_spc = 2'd1; 3'd2: f_spc = 2'd2; 3'd3: f_spc = 2'd2; default: f_spc = 2'd3; endcase
    end endfunction
    function [9:0] f_ac; input [1:0] c; begin
        case (c) 2'd0: f_ac = 10'd285; 2'd1: f_ac = 10'd341; 2'd2: f_ac = 10'd448; default: f_ac = 10'd597; endcase
    end endfunction
    function [10:0] f_aac; input [1:0] c; begin
        case (c) 2'd0: f_aac = 11'd317; 2'd1: f_aac = 11'd455; 2'd2: f_aac = 11'd784; default: f_aac = 11'd1394; endcase
    end endfunction
    function [12:0] f_ref; input [1:0] c; begin
        case (c) 2'd0: f_ref = 13'd2281; 2'd1: f_ref = 13'd2731; 2'd2: f_ref = 13'd3584; default: f_ref = 13'd4779; endcase
    end endfunction
    wire [6:0] dxdy  = f_dxdy(cfg_ppi);
    wire [4:0] dx    = f_dx(cfg_ppi);
    wire       dy4   = f_dy4(cfg_ppi);
    wire [1:0] spcls = f_spc(cfg_ppi);

    // scattered pilot place of symbol s: carrier mod (dx dy) = dx (s mod dy)
    function [6:0] f_sptgt; input [4:0] d; input f4; input [1:0] s; begin
        f_sptgt = {2'd0, d} * {5'd0, (f4 ? s : {1'b0, s[0]})};
    end endfunction

    // is carrier (k, k mod 3, k mod dx dy) a pilot of a symbol of this kind, and of which amplitude class
    function [2:0] f_pilot;      // {pilot, class}
        input [1:0]  kind;
        input [10:0] k;
        input [1:0]  m3;
        input [6:0]  mdd;
        input [6:0]  tgt;
        input        cpbit;
        reg edge_, sp, fcp;
        begin
            edge_ = (k == 11'd0) || (k == K_LAST);
            sp    = (mdd == tgt);
            fcp   = (mdd == 7'd0) || (mdd == {2'd0, dx}) || (dy4 && ((mdd == {1'd0, dx, 1'b0}) || (mdd == {2'd0, dx} + {1'd0, dx, 1'b0})))
                    || (k == K_LAST) || ((cfg_ppi == 3'd5) && (k == 11'd1703));
            case (kind)
            2'd0:    f_pilot = {(m3 == 2'd0), 2'd0};
            2'd1:    f_pilot = (edge_ || sp) ? {1'b1, spcls} : {cpbit, 2'd1};
            default: f_pilot = {fcp, spcls};
            endcase
        end
    endfunction

    // e^{j angle}: quadrant and the quarter-wave table word
    function signed [12:0] f_rot;        // re' when part = 0, im' when part = 1
        input signed [11:0] re;
        input signed [11:0] im;
        input [1:0]  q;
        input [21:0] sc;
        input        part;
        reg signed [12:0] c, s, cr, sr;
        reg signed [25:0] acc;
        begin
            c = {2'b00, sc[10:0]};
            s = {2'b00, sc[21:11]};
            case (q)
            2'd0:    begin cr = c;  sr = s;  end
            2'd1:    begin cr = -s; sr = c;  end
            2'd2:    begin cr = -c; sr = -s; end
            default: begin cr = s;  sr = -c; end
            endcase
            acc = part ? (re * sr + im * cr + 26'sd1024) : (re * cr - im * sr + 26'sd1024);
            f_rot = acc[23:11];
        end
    endfunction

    // ------------------------------------------------------------------ records
    wire is_hdr = (in_data[31:20] == 12'hD2E) && (in_data[19:17] == 3'd0);
    wire [11:0] h_sym   = in_data[11:0];
    wire [11:0] sym_lst = cfg_syms - 12'd1;
    wire [1:0]  h_kind  = (h_sym < 12'd8) ? 2'd0 : (cfg_fc && (h_sym == sym_lst)) ? 2'd2 : 2'd1;

    reg        rx_busy, rx_proc;     // a record is arriving; it is a symbol of the frame
    reg [10:0] rx_k;
    reg        frame_act;            // more symbols of the frame are expected
    reg [11:0] expect_sym;
    reg [11:0] s_sym;                // the symbol in pass 1
    reg [1:0]  s_kind;
    reg        s_last, s_pn;
    reg [6:0]  s_tgt;
    reg        pn_pend;
    reg [23:0] ph1;                  // phase of the next carrier to arrive
    reg [5:0]  eref, emax, s_eref;     // largest CSI exponent: of the record before, of this one so far, the one pass 1 uses

    // pass 1 pipeline
    reg        r0_v, r1_v, r2_v, r3_v;
    reg [10:0] r0_k, r1_k;
    reg signed [11:0] r0_re, r0_im, r1_re, r1_im;
    reg [5:0]  r0_e, r1_e, r2_e;
    reg [23:0] r0_ph;
    reg [1:0]  r1_q;
    reg [1:0]  c1_m3;
    reg [6:0]  c1_mdd;
    reg [10:0] c1_lfsr;
    reg signed [12:0] r2_re, r2_im;
    reg        r2_pil, r2_neg, r2_h, r3_pil, r3_neg, r3_h;
    reg [1:0]  r2_cls;
    reg        r2_last, r3_last, r4_last;
    reg signed [22:0] r3_pr, r3_pi;
    reg [10:0] r3_aac;
    reg [2:0]  r3_sh;
    reg        r3_w;

    wire [2:0]  p1_pil = f_pilot(s_kind, r1_k, c1_m3, c1_mdd, s_tgt, pil_qa);
    wire signed [7:0] sh2 = $signed({2'b00, r2_e}) - $signed({2'b00, s_eref}) + 8'sd6;
    wire signed [10:0] ac2 = {1'b0, f_ac(r2_cls)};
    wire signed [43:0] pr3s = {{21{r3_pr[22]}}, r3_pr} <<< r3_sh;
    wire signed [43:0] pi3s = {{21{r3_pi[22]}}, r3_pi} <<< r3_sh;
    wire [29:0] aac3s = {19'd0, r3_aac} << r3_sh;

    reg signed [43:0] s0r, s0i, s1r, s1i;
    reg [29:0] ww0, ww1;

    // ------------------------------------------------------------------ between the passes
    localparam [3:0] M_IDLE = 4'd0, M_NORM = 4'd1, M_C0 = 4'd2, M_C0R = 4'd3, M_C1 = 4'd4, M_C1R = 4'd5,
                     M_ANG = 4'd6, M_ANG2 = 4'd7, M_DIV = 4'd8, M_PH = 4'd9, M_WAIT = 4'd10;
    reg [3:0]  mst;
    reg [30:0] wws;
    reg        z0, z1;
    reg signed [31:0] cx, cy;
    reg [17:0] cang, a0, a1;
    reg [4:0]  cit;
    reg signed [31:0] m0;
    reg signed [17:0] phi;
    reg signed [19:0] theta_n;
    reg [17:0] argc;
    reg [36:0] dnum;
    reg [29:0] dden, drem;
    reg [36:0] dquo;
    reg [5:0]  dit;
    reg [23:0] ph2_0;
    wire signed [31:0] cys = cy >>> cit[3:0];
    wire signed [31:0] cxs = cx >>> cit[3:0];
    wire [17:0] cat = {1'b0, be_atan(cit[3:0])};
    wire signed [17:0] phi_w = a1 - a0;
    wire signed [31:0] d_w = (phi * 32'sd4920 + 32'sd32768) >>> 16;
    wire signed [20:0] th_sum = {theta[19], theta} + d_w[20:0];
    wire [30:0] drem_sh = {drem, dnum[36]};
    wire        dge = (drem_sh >= {1'b0, dden});
    // 852 theta, modulo 2^24
    function [23:0] f_852; input signed [19:0] t; reg signed [23:0] e; begin
        e = {{4{t[19]}}, t};
        f_852 = (e <<< 9) + (e <<< 8) + (e <<< 6) + (e <<< 4) + (e <<< 2);
    end endfunction

    // ------------------------------------------------------------------ pass 2
    reg        p2_run;
    reg [10:0] p2_k;
    reg [23:0] p2_ph;
    reg signed [19:0] p2_theta;
    reg [15:0] p2_gain;
    reg        p2_last, p2_pn;
    reg [6:0]  p2_tgt;
    reg        t1_v, t2_v, t3_v, t4_v, t5_v, t6_v;
    reg [10:0] t1_k;
    reg [1:0]  t1_q;
    reg        t1_end, t2_end, t3_end, t4_end, t5_end, t6_end;
    reg [1:0]  d1_m3;
    reg [6:0]  d1_mdd;
    reg [10:0] d1_lfsr;
    reg signed [12:0] t2_re, t2_im;
    reg        t2_pil, t2_neg, t2_empty, t3_pil, t3_neg, t3_data;
    reg [1:0]  t2_cls, t3_cls;
    reg signed [13:0] t3_re, t3_im;
    reg signed [11:0] t4_er, t4_ei;
    reg        t4_pil, t5_pil;
    reg [23:0] t5_sq;
    reg [39:0] nacc;
    reg [19:0] ncnt;

    wire signed [11:0] cb_re = cb_q[11:0];
    wire signed [11:0] cb_im = cb_q[23:12];
    wire [2:0] p2_pil = f_pilot(p2_kind, t1_k, d1_m3, d1_mdd, p2_tgt, (p2_kind == 2'd1) && pil_qb);
    wire       p2_res = (p2_kind == 2'd0) && pil_qb;
    function signed [13:0] f_gain;
        input signed [12:0] v;
        input [15:0] g;
        reg signed [30:0] p;
        begin
            p = (v * $signed({1'b0, g}) + 31'sd2048) >>> 12;
            f_gain = (p > 31'sd8191) ? 14'sd8191 : (p < -31'sd8191) ? -14'sd8191 : p[13:0];
        end
    endfunction
    function signed [8:0] f_cell;
        input signed [13:0] v;
        reg signed [14:0] p;
        begin
            p = ($signed({v[13], v}) + 15'sd8) >>> 4;
            f_cell = (p > 15'sd255) ? 9'sd255 : (p < -15'sd255) ? -9'sd255 : p[8:0];
        end
    endfunction
    function signed [11:0] f_err;
        input signed [14:0] v;
        reg signed [15:0] p;
        begin
            p = ($signed({v[14], v}) + 16'sd2) >>> 2;
            f_err = (p > 16'sd2047) ? 12'sd2047 : (p < -16'sd2047) ? -12'sd2047 : p[11:0];
        end
    endfunction
    wire signed [14:0] ref3  = t3_neg ? -$signed({2'b00, f_ref(t3_cls)}) : $signed({2'b00, f_ref(t3_cls)});
    wire signed [14:0] e3_re = {t3_re[13], t3_re} - ref3;
    wire signed [14:0] e3_im = {t3_im[13], t3_im};
    wire [23:0] sq4 = t4_er * t4_er + t4_ei * t4_ei;

    // Headers. A carrier word never looks like one (its CSI byte is below 0x90), so a header
    // always starts a record. While a frame is on, the only header that does not break it is
    // the next symbol's, arriving after the symbol before went into pass 2. A symbol 0 that
    // breaks a frame starts the next one at once when nothing is left in the pipeline.
    wire p2_pending = (mst != M_IDLE);
    wire pipe_busy  = p2_run || t1_v || t2_v || t3_v || t4_v || t5_v || t6_v || t6_end;
    wire busy2      = p2_pending || pipe_busy;
    wire trunc      = rx_busy && rx_proc;
    wire hdr_now    = in_valid && is_hdr;
    wire hdr_first  = enable && (h_sym == 12'd0);
    wire clean_next = enable && frame_act && (h_sym == expect_sym) && !p2_pending && !trunc;
    wire can_first  = hdr_first && !busy2 && !trunc;
    wire hdr_take   = hdr_now && (frame_act ? (clean_next || can_first) : can_first);
    wire hdr_abort  = hdr_now && ((frame_act && !clean_next) || trunc || (!frame_act && hdr_first && busy2));
    wire do_abort   = hdr_abort || (!enable && (frame_act || busy2 || trunc));

    // table and buffer addresses
    reg pn_pend1;
    assign pil_aa = pn_pend ? {3'd7, s_sym[10:0]} : {cfg_ppi, r0_k};
    assign sc_aa  = r0_ph[21:12];
    assign pil_ab = {(p2_kind == 2'd0) ? 3'd6 : cfg_ppi, p2_k};
    assign sc_ab  = p2_ph[21:12];
    assign cb_ra  = p2_k;

    always @(posedge clk) begin
        hdr_valid <= 1'b0; p2_start <= 1'b0; cell_valid <= 1'b0; sym_done <= 1'b0; frame_done <= 1'b0; frame_abort <= 1'b0;
        cb_we <= 1'b0;
        pn_pend1 <= pn_pend;
        if (pn_pend1) s_pn <= pil_qa;

        if (!rst_n) begin
            rx_busy <= 1'b0; rx_proc <= 1'b0; rx_k <= 11'd0; frame_act <= 1'b0; expect_sym <= 12'd0;
            s_sym <= 12'd0; s_kind <= 2'd0; s_last <= 1'b0; s_pn <= 1'b0; s_tgt <= 7'd0; pn_pend <= 1'b0;
            ph1 <= 24'd0; eref <= 6'd0; emax <= 6'd0;
            r0_v <= 1'b0; r1_v <= 1'b0; r2_v <= 1'b0; r3_v <= 1'b0; r2_last <= 1'b0; r3_last <= 1'b0; r4_last <= 1'b0;
            mst <= M_IDLE; theta <= 20'sd0; gain <= 16'd0; cpe <= 18'd0; abort_count <= 16'd0;
            p2_run <= 1'b0; t1_v <= 1'b0; t2_v <= 1'b0; t3_v <= 1'b0; t4_v <= 1'b0; t5_v <= 1'b0; t6_v <= 1'b0; t4_pil <= 1'b0; t5_pil <= 1'b0; pn_pend1 <= 1'b0;
            t1_end <= 1'b0; t2_end <= 1'b0; t3_end <= 1'b0; t4_end <= 1'b0; t5_end <= 1'b0; t6_end <= 1'b0;
            nacc <= 40'd0; ncnt <= 20'd0; noise_sum <= 34'd0; noise_cnt <= 20'd0;
            p2_sym <= 12'd0; p2_kind <= 2'd0; hdr_sym <= 12'd0; hdr_kind <= 2'd0;
        end else begin
            // ================================================= records, pass 1
            pn_pend <= 1'b0;
            r0_v <= 1'b0;
            if (hdr_now) begin
                rx_busy <= 1'b1; rx_k <= 11'd0; rx_proc <= hdr_take;
                emax <= 6'd0;
                if (hdr_take) begin
                    s_sym <= h_sym; s_kind <= h_kind; s_last <= (h_sym == sym_lst);
                    s_tgt <= f_sptgt(dx, dy4, h_sym[1:0]);
                    frame_act  <= (h_sym != sym_lst);
                    expect_sym <= h_sym + 12'd1;
                    pn_pend    <= 1'b1;
                    s_eref     <= eref;
                    if (h_sym == 12'd0) begin theta <= 20'sd0; ph1 <= 24'd0; end
                    else ph1 <= f_852(theta);
                    s0r <= 44'sd0; s0i <= 44'sd0; s1r <= 44'sd0; s1i <= 44'sd0; ww0 <= 30'd0; ww1 <= 30'd0;
                    hdr_valid <= 1'b1; hdr_sym <= h_sym; hdr_kind <= h_kind;
                end
            end else if (in_valid && rx_busy) begin
                r0_v <= rx_proc; r0_k <= rx_k; r0_re <= in_data[11:0]; r0_im <= in_data[23:12]; r0_e <= in_data[31:26];
                r0_ph <= ph1;
                ph1   <= ph1 - {{4{theta[19]}}, theta};
                cb_we <= rx_proc; cb_wa <= rx_k; cb_wd <= in_data[23:0];
                if (in_data[31:26] > emax) emax <= in_data[31:26];
                rx_k <= rx_k + 11'd1;
                if (rx_k == K_LAST) begin
                    rx_busy <= 1'b0;
                    eref <= (in_data[31:26] > emax) ? in_data[31:26] : emax;
                end
            end
            // (the PN bit of the symbol is read with the header: in s_pn when carrier 0 is in stage 1)
            // stage 1: the table words of the carrier in r0 arrive with it
            r1_v <= r0_v; r1_k <= r0_k; r1_re <= r0_re; r1_im <= r0_im; r1_e <= r0_e; r1_q <= r0_ph[23:22];
            if (r0_v) begin
                if (r0_k == 11'd0) begin c1_m3 <= 2'd0; c1_mdd <= 7'd0; c1_lfsr <= 11'h7FF; end
                else begin
                    c1_m3   <= (c1_m3 == 2'd2) ? 2'd0 : c1_m3 + 2'd1;
                    c1_mdd  <= (c1_mdd == dxdy - 7'd1) ? 7'd0 : c1_mdd + 7'd1;
                    c1_lfsr <= {c1_lfsr[0] ^ c1_lfsr[2], c1_lfsr[10:1]};
                end
            end
            // stage 2: turned
            r2_v <= r1_v; r2_e <= r1_e; r2_last <= r1_v && (r1_k == K_LAST);
            r2_re <= f_rot(r1_re, r1_im, r1_q, sc_qa, 1'b0);
            r2_im <= f_rot(r1_re, r1_im, r1_q, sc_qa, 1'b1);
            r2_pil <= p1_pil[2]; r2_cls <= p1_pil[1:0]; r2_neg <= c1_lfsr[0] ^ s_pn; r2_h <= (r1_k >= 11'd852);
            // stage 3: times the amplitude, weight
            r3_v <= r2_v; r3_last <= r2_last; r3_pil <= r2_pil; r3_neg <= r2_neg; r3_h <= r2_h;
            r3_pr <= r2_re * ac2; r3_pi <= r2_im * ac2;
            r3_aac <= f_aac(r2_cls);
            r3_w  <= !sh2[7];
            r3_sh <= (sh2 > 8'sd7) ? 3'd7 : sh2[2:0];
            // stage 4: sums
            r4_last <= r3_last;
            if (r3_v && r3_pil && r3_w) begin
                if (!r3_h) begin
                    s0r <= r3_neg ? s0r - pr3s : s0r + pr3s; s0i <= r3_neg ? s0i - pi3s : s0i + pi3s; ww0 <= ww0 + aac3s;
                end else begin
                    s1r <= r3_neg ? s1r - pr3s : s1r + pr3s; s1i <= r3_neg ? s1i - pi3s : s1i + pi3s; ww1 <= ww1 + aac3s;
                end
            end

            // ================================================= between the passes
            case (mst)
            M_IDLE: if (r4_last) begin
                wws <= {1'b0, ww0} + {1'b0, ww1};
                z0  <= (ww0 == 30'd0); z1 <= (ww1 == 30'd0);
                mst <= M_NORM;
            end
            M_NORM: if (wws >= 31'd8192) begin
                wws <= wws >> 1;
                s0r <= s0r >>> 1; s0i <= s0i >>> 1; s1r <= s1r >>> 1; s1i <= s1i >>> 1;
            end else begin
                cx <= s0r[31] ? -s0r[31:0] : s0r[31:0]; cy <= s0r[31] ? -s0i[31:0] : s0i[31:0];
                cang <= s0r[31] ? 18'h20000 : 18'd0; cit <= 5'd0;
                mst <= M_C0;
            end
            M_C0, M_C1: begin
                if (!cy[31]) begin cx <= cx + cys; cy <= cy - cxs; cang <= cang + cat; end
                else         begin cx <= cx - cys; cy <= cy + cxs; cang <= cang - cat; end
                cit <= cit + 5'd1;
                if (cit == 5'd15) mst <= (mst == M_C0) ? M_C0R : M_C1R;
            end
            M_C0R: begin
                a0 <= cang; m0 <= cx;
                cx <= s1r[31] ? -s1r[31:0] : s1r[31:0]; cy <= s1r[31] ? -s1i[31:0] : s1i[31:0];
                cang <= s1r[31] ? 18'h20000 : 18'd0; cit <= 5'd0;
                mst <= M_C1;
            end
            M_C1R: begin
                a1 <= z1 ? a0 : cang;
                if (z0) a0 <= cang;
                dden <= m0[29:0] + cx[29:0];
                mst <= M_ANG;
            end
            M_ANG: begin
                phi  <= phi_w;
                dnum <= wws[12:0] * BE_KG;
                mst  <= M_ANG2;
            end
            M_ANG2: begin
                theta_n <= (th_sum > 21'sd524287) ? 20'sd524287 : (th_sum < -21'sd524287) ? -20'sd524287 : th_sum[19:0];
                argc    <= a0 + {phi[17], phi[17:1]};
                drem <= 30'd0; dquo <= 37'd0; dit <= 6'd0;
                mst  <= M_DIV;
            end
            M_DIV: begin
                drem <= dge ? drem_sh[29:0] - dden : drem_sh[29:0];
                dquo <= {dquo[35:0], dge};
                dnum <= {dnum[35:0], 1'b0};
                dit  <= dit + 6'd1;
                if (dit == 6'd36) mst <= M_PH;
            end
            M_PH: begin
                theta <= theta_n;
                cpe   <= argc;
                gain  <= ((dden == 30'd0) || (|dquo[36:16])) ? 16'hFFFF : dquo[15:0];
                ph2_0 <= f_852(theta_n) - {argc, 6'd0};
                mst   <= M_WAIT;
            end
            M_WAIT: if (tab_ready && !pipe_busy) begin
                mst <= M_IDLE;
                p2_run <= 1'b1; p2_k <= 11'd0; p2_ph <= ph2_0; p2_theta <= theta; p2_gain <= gain;
                p2_sym <= s_sym; p2_kind <= s_kind; p2_last <= s_last; p2_pn <= s_pn; p2_tgt <= s_tgt;
                p2_start <= 1'b1;
                if (s_sym == 12'd0) begin nacc <= 40'd0; ncnt <= 20'd0; end
            end
            default: mst <= M_IDLE;
            endcase

            // ================================================= pass 2
            // t1: the carrier, its table words and its counters
            t1_v <= p2_run; t1_k <= p2_k; t1_q <= p2_ph[23:22]; t1_end <= p2_run && (p2_k == K_LAST);
            if (p2_run) begin
                p2_k  <= p2_k + 11'd1;
                p2_ph <= p2_ph - {{4{p2_theta[19]}}, p2_theta};
                if (p2_k == K_LAST) p2_run <= 1'b0;
                if (p2_k == 11'd0) begin d1_m3 <= 2'd0; d1_mdd <= 7'd0; d1_lfsr <= 11'h7FF; end
                else begin
                    d1_m3   <= (d1_m3 == 2'd2) ? 2'd0 : d1_m3 + 2'd1;
                    d1_mdd  <= (d1_mdd == dxdy - 7'd1) ? 7'd0 : d1_mdd + 7'd1;
                    d1_lfsr <= {d1_lfsr[0] ^ d1_lfsr[2], d1_lfsr[10:1]};
                end
            end
            // t2: turned, classified
            t2_v <= t1_v; t2_end <= t1_end;
            t2_re <= f_rot(cb_re, cb_im, t1_q, sc_qb, 1'b0);
            t2_im <= f_rot(cb_re, cb_im, t1_q, sc_qb, 1'b1);
            t2_pil <= p2_pil[2]; t2_cls <= p2_pil[1:0]; t2_neg <= d1_lfsr[0] ^ p2_pn; t2_empty <= p2_res;
            // t3: times the gain
            t3_v <= t2_v; t3_end <= t2_end;
            t3_re <= f_gain(t2_re, p2_gain); t3_im <= f_gain(t2_im, p2_gain);
            t3_pil <= t2_pil; t3_cls <= t2_cls; t3_neg <= t2_neg; t3_data <= !t2_pil && !t2_empty;
            // t4: the cell leaves; error on a pilot
            t4_v <= t3_v; t4_end <= t3_end;
            cell_valid <= t3_v && t3_data;
            cell_re <= f_cell(t3_re); cell_im <= f_cell(t3_im);
            t4_er <= f_err(e3_re); t4_ei <= f_err(e3_im);
            t4_pil <= t3_v && t3_pil && (p2_kind != 2'd0);
            // t5: squared; t6: summed
            t5_v <= t4_v; t5_end <= t4_end; t5_sq <= sq4; t5_pil <= t4_pil;
            t6_v <= t5_v; t6_end <= t5_end;
            if (t5_pil) begin nacc <= nacc + {16'd0, t5_sq}; ncnt <= ncnt + 20'd1; end
            if (t6_end) begin
                sym_done <= 1'b1;
                if (p2_last) begin
                    frame_done <= 1'b1;
                    noise_sum  <= (|nacc[39:34]) ? 34'h3FFFFFFFF : nacc[33:0];
                    noise_cnt  <= ncnt;
                end
            end

            // ================================================= a broken frame
            if (do_abort) begin
                frame_abort <= 1'b1;
                abort_count <= abort_count + 16'd1;
                mst <= M_IDLE; p2_run <= 1'b0; p2_start <= 1'b0;
                t1_v <= 1'b0; t2_v <= 1'b0; t3_v <= 1'b0; t4_v <= 1'b0; t5_v <= 1'b0; t6_v <= 1'b0; t4_pil <= 1'b0; t5_pil <= 1'b0;
                t1_end <= 1'b0; t2_end <= 1'b0; t3_end <= 1'b0; t4_end <= 1'b0; t5_end <= 1'b0; t6_end <= 1'b0;
                cell_valid <= 1'b0; sym_done <= 1'b0; frame_done <= 1'b0;
                r1_v <= 1'b0; r2_v <= 1'b0; r3_v <= 1'b0; r2_last <= 1'b0; r3_last <= 1'b0; r4_last <= 1'b0;
                if (!hdr_take) begin frame_act <= 1'b0; rx_proc <= 1'b0; end
            end
        end
    end

endmodule
