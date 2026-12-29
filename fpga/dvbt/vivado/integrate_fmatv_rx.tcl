# ============================================================================
# Vivado 2023.2 block-design hook: FM ATV receive front end (Tezuka / maia-hdl)
# ============================================================================
# Sourced by the hook block that scripts/build_bitstream.sh appends to
# maia-hdl/projects/tezuka/system_bd.tcl when DVBT_FM=1 (LibreSDR).
#
# What it does:
#   1. Adds rtl/{fmatv_rx_axi.v, fmatv_rx_front.v, fmatv_front_coef.vh,
#      fmatv_front_sine.mem} to the project.
#   2. Splices fmatv_rx_0 inline on RX channel 0 between mux_decim_{i,q} and
#      cs12_8mux_chan0 (the slot dvbt_rx_0 uses on the LibreSDR).
#      - Boots in bypass (CTRL = 0): stock Tezuka / iio_readdev unchanged.
#      - CTRL = 1 at 0x43C50000: the ADC DMA carries the packed FM front-end
#        stream (app/fmatv/fmfront.h) at half the sample rate.
#   3. AXI-Lite slave at 0x43C50000 on the PS7 GP0 interconnect.
#   4. CDC constraints (vivado/fmatv_cdc.xdc). The datapath has no multicycle:
#      it meets the full 125 MHz divclk constraint.
# ============================================================================

set ::fmatv_rx_script_dir [file dirname [file normalize [info script]]]

proc add_fmatv_rx_to_tezuka_bd { rtl_dir } {
    # 1. sources
    add_files -norecurse [list \
        "${rtl_dir}/fmatv_front_coef.vh" \
        "${rtl_dir}/fmatv_am_coef.vh" \
        "${rtl_dir}/fmatv_front_sine.mem" \
        "${rtl_dir}/fmatv_rx_front.v" \
        "${rtl_dir}/fmatv_rx_axi.v" \
    ]
    set_property file_type {Verilog Header} [get_files "${rtl_dir}/fmatv_front_coef.vh"]
    set_property file_type {Verilog Header} [get_files "${rtl_dir}/fmatv_am_coef.vh"]
    set_property file_type {Memory Initialization Files} [get_files "${rtl_dir}/fmatv_front_sine.mem"]
    set_property include_dirs [concat [get_property include_dirs [current_fileset]] [list "${rtl_dir}"]] [current_fileset]
    update_compile_order -fileset sources_1

    # 2. module reference; the sine table by absolute path ($readmemh in OOC synthesis)
    set fm [create_bd_cell -type module -reference fmatv_rx_axi fmatv_rx_0]
    set_property CONFIG.SINE_MEM "${rtl_dir}/fmatv_front_sine.mem" $fm

    ad_connect sys_cpu_clk    fmatv_rx_0/s_axi_aclk
    ad_connect sys_cpu_resetn fmatv_rx_0/s_axi_aresetn
    ad_connect util_ad9361_divclk/clk_out                fmatv_rx_0/iq_clk
    ad_connect util_ad9361_divclk_reset/peripheral_aresetn fmatv_rx_0/iq_rst_n

    # Source of the RX slot: mux_decim_{i,q} on the Pluto+; on the LibreSDR the DVB-T RX core already sits
    # there, so the front end goes after it (dvbt_rx_0 -> fmatv_rx_0 -> cs12_8mux_chan0). Each core passes
    # its input through untouched while disabled, so either one can be enabled on its own.
    if {[llength [get_bd_cells -quiet dvbt_rx_0]] > 0} {
        set src_i dvbt_rx_0/re_out; set src_q dvbt_rx_0/im_out; set src_v dvbt_rx_0/strobe_out
    } else {
        set src_i mux_decim_i/data_out; set src_q mux_decim_q/data_out; set src_v mux_decim_i/valid_out
    }
    ad_disconnect $src_i cs12_8mux_chan0/I0
    ad_disconnect $src_q cs12_8mux_chan0/Q0
    ad_disconnect $src_v cs12_8mux_chan0/valid_in
    if {[llength [get_bd_cells -quiet cs12_8mux_chan1]] > 0} {
        ad_disconnect $src_v cs12_8mux_chan1/valid_in
    }
    ad_connect $src_i fmatv_rx_0/re_in
    ad_connect $src_q fmatv_rx_0/im_in
    ad_connect $src_v fmatv_rx_0/strobe_in
    # RX2 for CTRL[2] (an extra load on the pins cs12_8mux_chan1 uses)
    ad_connect util_ad9361_adc_fifo/dout_data_2 fmatv_rx_0/re2_in
    ad_connect util_ad9361_adc_fifo/dout_data_3 fmatv_rx_0/im2_in

    ad_connect fmatv_rx_0/re_out     cs12_8mux_chan0/I0
    ad_connect fmatv_rx_0/im_out     cs12_8mux_chan0/Q0
    ad_connect fmatv_rx_0/strobe_out cs12_8mux_chan0/valid_in
    if {[llength [get_bd_cells -quiet cs12_8mux_chan1]] > 0} {
        ad_connect fmatv_rx_0/strobe_out cs12_8mux_chan1/valid_in
    }

    # TX1 / TX2 channel select (CTRL[4] route, CTRL[5] TX2), like dvbt_tx_axi CTRL[12]: the data lines
    # util_ad9361_dac_upack/fifo_rd_data_N -> axi_ad9361_dac_fifo/din_data_N go through fmatv_rx_0,
    # which forces the unused DAC channel to zero. Valid / read enable stay stock. CTRL[4] = 0 is the
    # stock wiring (combinational pass-through).
    # Not where the DVB-T TX core is in that path (LibreSDR): it has its own TX1/TX2 select (CTRL[12]).
    if {[llength [get_bd_cells -quiet dvbt_tx_0]] == 0} {
        foreach {n i o} {0 upack_i_in dac_i_out 1 upack_q_in dac_q_out 2 upack_i2_in dac_i2_out 3 upack_q2_in dac_q2_out} {
            ad_disconnect util_ad9361_dac_upack/fifo_rd_data_$n axi_ad9361_dac_fifo/din_data_$n
            ad_connect    util_ad9361_dac_upack/fifo_rd_data_$n fmatv_rx_0/$i
            ad_connect    fmatv_rx_0/$o axi_ad9361_dac_fifo/din_data_$n
        }
    }

    # 3. AXI-Lite
    ad_cpu_interconnect 0x43C50000 fmatv_rx_0

    # 4. CDC constraints
    set cdc_xdc [file join $::fmatv_rx_script_dir "fmatv_cdc.xdc"]
    if {![file exists $cdc_xdc]} { error "fmatv_rx: missing $cdc_xdc" }
    if {[llength [get_files -quiet "*fmatv_cdc.xdc"]] == 0} {
        add_files -fileset constrs_1 -norecurse $cdc_xdc
        set_property used_in_synthesis false [get_files $cdc_xdc]
        set_property used_in_implementation true [get_files $cdc_xdc]
        puts "fmatv_rx: added CDC constraints $cdc_xdc"
    }
}
