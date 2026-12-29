`timescale 1ns / 1ps

// ============================================================================
// DVB-T2 receive back end (docs/t2_rx_back_end.md)
// ============================================================================
// Between the T2 front end (the word stream of dvbt2_eq inside dvbt2_rx_core)
// and software: per-symbol correction, frequency de-interleaver, frame
// de-mapper, cell de-interleaver, soft demapper, bit de-interleaver and LDPC
// decoder of the one PLP. Out come the BCH-coded baseband frames, one record
// per FEC block (dvbt2_be_out.v has the format), a record at every frame end,
// and the P2 symbols' records as the front end sent them (L1 is decoded in
// software, which then writes the cfg_* inputs).
//
//   clk    the front end's clock (one sample per clock at most): dvbt2_be_corr,
//          dvbt2_be_map, the output stream
//   dclk   the decoder's clock (100 MHz for 256-QAM in 6 MHz, see
//          docs/t2_ldpc_decoder.md): dvbt2_be_cells, dvbt2_be_demap,
//          dvbt2_ldpc_dec, dvbt2_be_out
// The two are asynchronous; all data crosses in two dvbt_async_fifo. The cfg_*
// inputs are read in both domains and must only change while `enable` is 0;
// enable = 0 for at least 8 clocks of the slower clock empties everything.
//
// Output stream: out_valid / out_ready, records never interleaved, out_last on
// the last word of each. Records of P2 symbols start with 0xD2E (1706 words),
// the back end's own with 0xD2B.
// ============================================================================

module dvbt2_rx_be (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        dclk,
    input  wire        drst_n,

    input  wire        enable,
    input  wire        cfg_p2_fwd,       // 1 = pass the records of the P2 symbols on
    input  wire [2:0]  cfg_ppi,          // pilot pattern: 0..4 = PP1..PP5, 5 = PP7
    input  wire [11:0] cfg_data_symbols, // data symbols of a frame (the frame closing symbol included)
    input  wire        cfg_fc,           // the last symbol is a frame closing symbol
    input  wire [10:0] cfg_l1post_cells, // L1_POST_SIZE
    input  wire [1:0]  cfg_mod,          // PLP_MOD
    input  wire [2:0]  cfg_cod,          // PLP_COD
    input  wire [20:0] cfg_plp_cells,    // FEC blocks of a frame x cells per block
    input  wire        cfg_ti,           // 1 = time interleaving, one FEC block per TI block; 0 = off
    input  wire [5:0]  cfg_max_iter,

    input  wire        in_valid,         // the word stream of dvbt2_eq
    input  wire [31:0] in_data,

    output reg         out_valid,
    input  wire        out_ready,
    output reg  [31:0] out_data,
    output reg         out_last,

    // status (clk domain unless noted)
    output wire signed [19:0] st_theta,  // slope of the last symbol, 2^-24 turn per carrier
    output wire [15:0] st_gain,
    output wire [15:0] st_aborts,        // frames broken
    output reg  [15:0] st_p2_dropped,    // P2 records not passed on (output stream too slow)
    output wire        st_map_overflow,  // words lost on the way to the decoder clock
    output wire        st_overrun        // dclk domain: FEC blocks overwritten in the cell memory
);

    // ------------------------------------------------------------------ enable as a reset in both domains
    reg        en_q;
    wire       be_rst_n = rst_n && en_q;
    always @(posedge clk) en_q <= rst_n && enable;
    (* ASYNC_REG = "TRUE" *) reg en_d1;
    (* ASYNC_REG = "TRUE" *) reg en_d2;
    reg        en_d3;
    wire       bd_rst_n = drst_n && en_d3;
    always @(posedge dclk) begin en_d1 <= enable; en_d2 <= en_d1; en_d3 <= drst_n && en_d2; end

    // ------------------------------------------------------------------ sample clock: correction, addresses
    wire        hdr_valid, tab_ready, p2_start, cell_valid, sym_done, frame_done, frame_abort;
    wire [11:0] hdr_sym, p2_sym;
    wire [1:0]  hdr_kind, p2_kind;
    wire signed [8:0] cell_re, cell_im;
    wire [33:0] noise_sum;
    wire [19:0] noise_cnt;
    wire [17:0] cpe_nc;
    wire [11:0] cfg_syms = cfg_data_symbols + 12'd8;

    dvbt2_be_corr u_corr (
        .clk(clk), .rst_n(rst_n), .enable(en_q), .cfg_ppi(cfg_ppi), .cfg_syms(cfg_syms), .cfg_fc(cfg_fc),
        .in_valid(in_valid), .in_data(in_data),
        .hdr_valid(hdr_valid), .hdr_sym(hdr_sym), .hdr_kind(hdr_kind), .tab_ready(tab_ready),
        .p2_start(p2_start), .p2_sym(p2_sym), .p2_kind(p2_kind), .cell_valid(cell_valid), .cell_re(cell_re), .cell_im(cell_im),
        .sym_done(sym_done), .frame_done(frame_done), .noise_sum(noise_sum), .noise_cnt(noise_cnt), .frame_abort(frame_abort),
        .theta(st_theta), .gain(st_gain), .cpe(cpe_nc), .abort_count(st_aborts));

    wire        mw_en, mw_full, cr_en, cr_empty;
    wire [35:0] mw_data, cr_data;
    dvbt2_be_map u_map (
        .clk(clk), .rst_n(be_rst_n), .cfg_ppi(cfg_ppi), .cfg_l1post_cells(cfg_l1post_cells), .cfg_mod(cfg_mod), .cfg_plp_cells(cfg_plp_cells),
        .hdr_valid(hdr_valid), .hdr_sym(hdr_sym), .hdr_kind(hdr_kind), .tab_ready(tab_ready),
        .p2_start(p2_start), .p2_sym(p2_sym), .p2_kind(p2_kind), .cell_valid(cell_valid), .cell_re(cell_re), .cell_im(cell_im),
        .sym_done(sym_done), .frame_done(frame_done), .noise_sum(noise_sum), .noise_cnt(noise_cnt), .frame_abort(frame_abort && en_q),
        .w_en(mw_en), .w_data(mw_data), .w_full(mw_full), .overflow(st_map_overflow));

    dvbt_async_fifo #(.W(36), .AW(4), .BLOCK_RAM(0)) u_cfifo (
        .wclk(clk), .wrst_n(be_rst_n), .w_en(mw_en), .w_data(mw_data), .w_full(mw_full),
        .rclk(dclk), .rrst_n(bd_rst_n), .r_en(cr_en), .r_data(cr_data), .r_empty(cr_empty));

    // ------------------------------------------------------------------ decoder clock: cells, LLRs, decoder, records
    wire        c_valid, c_ready, c_last, b_ovr, fe_valid, fe_ready, fe_abort;
    wire signed [8:0] c_re, c_im;
    wire [7:0]  b_frame, fe_frame;
    wire [9:0]  b_blk;
    wire [19:0] fe_pilots;
    wire [33:0] fe_noise;
    wire        ra_valid, ra_last, dec_in_ready;
    wire [8:0]  ra_word;
    wire [5:0]  ra_lane;
    wire signed [5:0] ra_llr;
    wire [15:0] llr_gain_nc;

    dvbt2_be_cells u_cells (
        .clk(dclk), .rst_n(bd_rst_n), .cfg_mod(cfg_mod), .cfg_ti(cfg_ti),
        .r_empty(cr_empty), .r_data(cr_data), .r_en(cr_en),
        .o_valid(c_valid), .o_ready(c_ready), .o_re(c_re), .o_im(c_im), .o_last(c_last),
        .b_frame(b_frame), .b_blk(b_blk), .b_ovr(b_ovr), .blk_done(ra_last),
        .fe_valid(fe_valid), .fe_ready(fe_ready), .fe_abort(fe_abort), .fe_frame(fe_frame), .fe_pilots(fe_pilots), .fe_noise(fe_noise),
        .overrun(st_overrun));

    dvbt2_be_demap u_demap (
        .clk(dclk), .rst_n(bd_rst_n), .cfg_mod(cfg_mod), .cfg_cod(cfg_cod),
        .i_valid(c_valid), .i_ready(c_ready), .i_re(c_re), .i_im(c_im), .i_last(c_last),
        .dec_in_ready(dec_in_ready),
        .ra_valid(ra_valid), .ra_word(ra_word), .ra_lane(ra_lane), .ra_llr(ra_llr), .ra_last(ra_last),
        .gain(llr_gain_nc));

    wire        d_valid, d_ready, d_last, d_st_valid, d_st_ok, d_busy_nc;
    wire [7:0]  d_data;
    wire [5:0]  d_st_iters;
    dvbt2_ldpc_dec u_dec (
        .clk(dclk), .rst_n(bd_rst_n), .cfg_rate(cfg_cod), .cfg_max_iter(cfg_max_iter),
        .in_valid(1'b0), .in_ready(dec_in_ready), .in_llr(6'd0),
        .ra_valid(ra_valid), .ra_word(ra_word), .ra_lane(ra_lane), .ra_llr(ra_llr), .ra_last(ra_last),
        .out_valid(d_valid), .out_ready(d_ready), .out_data(d_data), .out_last(d_last),
        .st_valid(d_st_valid), .st_iters(d_st_iters), .st_ok(d_st_ok), .busy(d_busy_nc));

    wire        ow_en, ow_full, or_en, or_empty;
    wire [32:0] ow_data, or_data;
    dvbt2_be_out u_out (
        .clk(dclk), .rst_n(bd_rst_n), .cfg_mod(cfg_mod), .cfg_cod(cfg_cod),
        .blk_done(ra_last), .b_frame(b_frame), .b_blk(b_blk), .b_ovr(b_ovr),
        .st_valid(d_st_valid), .st_iters(d_st_iters), .st_ok(d_st_ok),
        .dec_valid(d_valid), .dec_ready(d_ready), .dec_data(d_data), .dec_last(d_last),
        .fe_valid(fe_valid), .fe_ready(fe_ready), .fe_abort(fe_abort), .fe_frame(fe_frame), .fe_pilots(fe_pilots), .fe_noise(fe_noise),
        .w_en(ow_en), .w_data(ow_data), .w_full(ow_full));

    dvbt_async_fifo #(.W(33), .AW(10), .BLOCK_RAM(1)) u_ofifo (
        .wclk(dclk), .wrst_n(bd_rst_n), .w_en(ow_en), .w_data(ow_data), .w_full(ow_full),
        .rclk(clk), .rrst_n(be_rst_n), .r_en(or_en), .r_data(or_data), .r_empty(or_empty));

    // ------------------------------------------------------------------ output stream (clk)
    // the decoder's records: two words ahead of the FIFO's registered output
    reg         or_v;
    reg  [32:0] rb0, rb1;
    reg  [1:0]  rb_n;
    wire        rb_pop;
    assign or_en = !or_empty && ({1'b0, rb_n} + {2'd0, or_v} < 3'd2);

    // the P2 records: a whole record fits, and one is taken only when it will
    (* ram_style = "block" *) reg [31:0] p2mem [0:2047];
    reg  [11:0] p2_wp, p2_rp;
    reg  [31:0] p2_q;
    reg         p2_hv, p2_cap;
    wire        p2_pop;
    wire [11:0] p2_rp_n  = p2_rp + {11'd0, p2_pop};
    wire [11:0] p2_cnt   = p2_wp - p2_rp;
    wire        in_hdr   = in_valid && (in_data[31:20] == 12'hD2E) && (in_data[19:17] == 3'd0);
    wire        p2_take  = in_hdr && in_data[16] && cfg_p2_fwd && (p2_cnt <= 12'd340);
    wire        p2_push  = in_valid && (p2_take || (p2_cap && !in_hdr));

    localparam [1:0] A_IDLE = 2'd0, A_P2 = 2'd1, A_REC = 2'd2;
    reg  [1:0]  ast;
    reg  [10:0] a_cnt;
    wire        can_load = !out_valid || out_ready;
    assign p2_pop = (ast == A_P2) && can_load && p2_hv;
    assign rb_pop = (ast == A_REC) && can_load && (rb_n != 2'd0);

    always @(posedge clk) begin
        if (p2_push) p2mem[p2_wp[10:0]] <= in_data;
        p2_q  <= p2mem[p2_rp_n[10:0]];
        p2_hv <= (p2_wp != p2_rp_n);
        or_v  <= or_en;
        if (!rst_n) begin
            p2_wp <= 12'd0; p2_rp <= 12'd0; p2_hv <= 1'b0; p2_cap <= 1'b0; st_p2_dropped <= 16'd0;
            ast <= A_IDLE; a_cnt <= 11'd0; out_valid <= 1'b0; out_last <= 1'b0;
        end else begin
            if (in_hdr) begin
                p2_cap <= p2_take;
                if (in_data[16] && cfg_p2_fwd && !p2_take) st_p2_dropped <= st_p2_dropped + 16'd1;
            end
            if (p2_push) p2_wp <= p2_wp + 12'd1;
            p2_rp <= p2_rp_n;

            if (out_valid && out_ready) out_valid <= 1'b0;
            case (ast)
            A_IDLE: if (p2_hv) begin ast <= A_P2; a_cnt <= 11'd1705; end
                    else if (rb_n != 2'd0) ast <= A_REC;
            A_P2: if (p2_pop) begin
                out_valid <= 1'b1; out_data <= p2_q; out_last <= (a_cnt == 11'd0);
                a_cnt <= a_cnt - 11'd1;
                if (a_cnt == 11'd0) ast <= A_IDLE;
            end
            A_REC: if (rb_pop) begin
                out_valid <= 1'b1; out_data <= rb0[31:0]; out_last <= rb0[32];
                if (rb0[32]) ast <= A_IDLE;
            end
            default: ast <= A_IDLE;
            endcase
        end
        // the two words ahead (emptied with the back end)
        if (!be_rst_n) begin
            rb_n <= 2'd0; or_v <= 1'b0;
            if (ast == A_REC) ast <= A_IDLE;      // a record cut off by enable = 0
        end
        else begin
            case ({or_v, rb_pop})
            2'b10: begin if (rb_n == 2'd0) rb0 <= or_data; else rb1 <= or_data; rb_n <= rb_n + 2'd1; end
            2'b01: begin rb0 <= rb1; rb_n <= rb_n - 2'd1; end
            2'b11: begin if (rb_n == 2'd1) rb0 <= or_data; else begin rb0 <= rb1; rb1 <= or_data; end end
            default: ;
            endcase
        end
    end

endmodule
