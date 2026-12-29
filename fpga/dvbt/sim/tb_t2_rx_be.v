`timescale 1ns / 1ps
// Bench top of tb_t2_rx_be.cpp: the T2 front end (dvbt2_rx_core) with the back end (dvbt2_rx_be)
// behind its word stream. The 2K FFT is in the bench, as for tb_t2_rx_core.cpp.
module tb_t2_rx_be (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        dclk,
    input  wire        drst_n,
    input  wire [1:0]  gi_sel,
    input  wire signed [7:0] icfo,
    input  wire        in_valid,
    input  wire signed [15:0] in_i,
    input  wire signed [15:0] in_q,
    output wire        m_axis_fft_tvalid,
    output wire [31:0] m_axis_fft_tdata,
    output wire        m_axis_fft_tlast,
    input  wire        s_axis_fft_tvalid,
    input  wire [31:0] s_axis_fft_tdata,
    input  wire        s_axis_fft_tlast,
    output wire        gi_locked,
    output wire        frame_sync,
    output wire [31:0] rec_count,
    output wire [15:0] drop_count,

    input  wire        enable,
    input  wire        cfg_p2_fwd,
    input  wire [2:0]  cfg_ppi,
    input  wire [11:0] cfg_data_symbols,
    input  wire        cfg_fc,
    input  wire [10:0] cfg_l1post_cells,
    input  wire [1:0]  cfg_mod,
    input  wire [2:0]  cfg_cod,
    input  wire [20:0] cfg_plp_cells,
    input  wire        cfg_ti,
    input  wire [5:0]  cfg_max_iter,
    output wire        out_valid,
    input  wire        out_ready,
    output wire [31:0] out_data,
    output wire        out_last,
    output wire [19:0] st_theta,
    output wire [15:0] st_gain,
    output wire [15:0] st_aborts,
    output wire [15:0] st_p2_dropped,
    output wire        st_map_overflow,
    output wire        st_overrun
);
    wire        fe_valid;
    wire [15:0] fe_i, fe_q;
    wire [31:0] nc0, nc1, nc2, nc3;
    wire [15:0] nc4;
    dvbt2_rx_core u_fe (
        .clk(clk), .rst_n(rst_n), .enable(1'b1), .gi_sel(gi_sel), .decim3_en(1'b0), .icfo(icfo), .p1_thr(10'd256),
        .in_valid(in_valid), .in_i(in_i), .in_q(in_q),
        .out_valid(fe_valid), .out_i(fe_i), .out_q(fe_q),
        .m_axis_fft_tvalid(m_axis_fft_tvalid), .m_axis_fft_tdata(m_axis_fft_tdata), .m_axis_fft_tlast(m_axis_fft_tlast),
        .s_axis_fft_tvalid(s_axis_fft_tvalid), .s_axis_fft_tdata(s_axis_fft_tdata), .s_axis_fft_tlast(s_axis_fft_tlast),
        .gi_locked(gi_locked), .frame_sync(frame_sync), .cfo_phase_inc(nc0), .corr_peak_mag(nc1), .sym_count(nc2),
        .p1_count(nc4), .p1_peak(nc3), .rec_count(rec_count), .drop_count(drop_count));
    dvbt2_rx_be u_be (
        .clk(clk), .rst_n(rst_n), .dclk(dclk), .drst_n(drst_n),
        .enable(enable), .cfg_p2_fwd(cfg_p2_fwd), .cfg_ppi(cfg_ppi), .cfg_data_symbols(cfg_data_symbols), .cfg_fc(cfg_fc),
        .cfg_l1post_cells(cfg_l1post_cells), .cfg_mod(cfg_mod), .cfg_cod(cfg_cod), .cfg_plp_cells(cfg_plp_cells), .cfg_ti(cfg_ti),
        .cfg_max_iter(cfg_max_iter),
        .in_valid(fe_valid), .in_data({fe_q, fe_i}),
        .out_valid(out_valid), .out_ready(out_ready), .out_data(out_data), .out_last(out_last),
        .st_theta(st_theta), .st_gain(st_gain), .st_aborts(st_aborts), .st_p2_dropped(st_p2_dropped),
        .st_map_overflow(st_map_overflow), .st_overrun(st_overrun));
endmodule
