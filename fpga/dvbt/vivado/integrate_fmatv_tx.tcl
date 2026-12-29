# ============================================================================
# Vivado 2023.2 block-design hook: FM ATV transmitter (DVBT_FM=1, LibreSDR)
# ============================================================================
# Call after add_dvbt_tx_to_tezuka_bd. Puts fmatv_tx_0 between util_ad9361_dac_upack and
# dvbt_tx_0, registers at 0x43C60000. With CTRL[0] = 0 it is a wire, so DVB-T, DVB-T2 and plain IQ
# are as without it; with CTRL[0] = 1 dvbt_tx_0 stays in bypass and passes the FM samples on.
# ============================================================================

set ::fmatv_tx_script_dir [file dirname [file normalize [info script]]]

proc add_fmatv_tx_to_tezuka_bd { rtl_dir } {
    set mems [list fmatv_front_sine fmatv_tx_iq fmatv_tx_coef0 fmatv_tx_coef1 fmatv_tx_coef2 fmatv_tx_coef3]
    foreach f $mems {
        if {[llength [get_files -quiet "${rtl_dir}/$f.mem"]] == 0} { add_files -norecurse "${rtl_dir}/$f.mem" }
        set_property file_type {Memory Initialization Files} [get_files "${rtl_dir}/$f.mem"]
    }
    add_files -norecurse [list "${rtl_dir}/fmatv_afifo.v" "${rtl_dir}/fmatv_tx_core.v" "${rtl_dir}/fmatv_tx_axi.v"]
    update_compile_order -fileset sources_1

    set_property CONFIG.ENABLE_FM 1 [get_bd_cells dvbt_tx_0]      ;# CAP_VER bit 9: the software may look at 0x43C60000
    set fm [create_bd_cell -type module -reference fmatv_tx_axi fmatv_tx_0]
    foreach {p f} {SINE_MEM fmatv_front_sine IQ_MEM fmatv_tx_iq COEF0_MEM fmatv_tx_coef0 COEF1_MEM fmatv_tx_coef1
                   COEF2_MEM fmatv_tx_coef2 COEF3_MEM fmatv_tx_coef3} {
        set_property CONFIG.$p "${rtl_dir}/$f.mem" $fm      ;# absolute path: $readmemh in out-of-context synthesis
    }
    ad_connect sys_cpu_clk    fmatv_tx_0/s_axi_aclk
    ad_connect sys_cpu_resetn fmatv_tx_0/s_axi_aresetn
    ad_connect util_ad9361_divclk/clk_out                  fmatv_tx_0/iq_clk
    ad_connect util_ad9361_divclk_reset/peripheral_aresetn fmatv_tx_0/iq_rst_n

    dvbt_tx_disconnect_sink util_ad9361_dac_upack/fifo_rd_en
    dvbt_tx_disconnect_sink dvbt_tx_0/upack_rd_valid
    ad_connect dvbt_tx_0/upack_rd_en               fmatv_tx_0/dn_rd_en
    ad_connect fmatv_tx_0/up_rd_en                 util_ad9361_dac_upack/fifo_rd_en
    ad_connect util_ad9361_dac_upack/fifo_rd_valid fmatv_tx_0/up_rd_valid
    ad_connect fmatv_tx_0/dn_rd_valid              dvbt_tx_0/upack_rd_valid
    foreach {n s} {0 i 1 q 2 i2 3 q2} {
        dvbt_tx_disconnect_sink dvbt_tx_0/upack_${s}_in
        ad_connect util_ad9361_dac_upack/fifo_rd_data_$n fmatv_tx_0/up_${s}_in
        ad_connect fmatv_tx_0/dn_${s}_out                dvbt_tx_0/upack_${s}_in
    }
    ad_cpu_interconnect 0x43C60000 fmatv_tx_0

    set cdc_xdc [file join $::fmatv_tx_script_dir "fmatv_cdc.xdc"]
    if {![file exists $cdc_xdc]} { error "fmatv_tx: missing $cdc_xdc" }
    if {[llength [get_files -quiet "*fmatv_cdc.xdc"]] == 0} {
        add_files -fileset constrs_1 -norecurse $cdc_xdc
        set_property used_in_synthesis false [get_files $cdc_xdc]
        set_property used_in_implementation true [get_files $cdc_xdc]
    }
}
