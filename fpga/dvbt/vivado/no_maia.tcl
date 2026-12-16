# ============================================================================
# Tezuka block design without the Maia SDR core (DVBT_NO_MAIA=1)
# ============================================================================
# Sourced by the patched system_bd.tcl in place of common/maia.tcl,
# common/maiafirtoiq.tcl and common/sweeper.tcl (scripts/build_bitstream.sh).
# It makes room for the DVB-T2 hardware back end (DVBT_RX_ENABLE_T2_BE=1).
#
# Left out: maia_sdr (spectrometer, recorder, DDC; 0x7C460000, IRQ ps-11), its
# clock generator, its HP1 port, and the fastlock sweeper, which runs on the
# clock and profile pins of maia_sdr. The DDS tone generators of axi_ad9361 are
# turned off too: the DVB-T transmitter plays its samples through the DMA.
#
# Software: nothing answers at 0x7C460000 with this bitstream, so the maia-sdr
# kernel module and maia-httpd must not be started with it.
#
# Kept: mux_decim_{i,q}, always on the direct path, because cs12_cs8.tcl and
# integrate_dvbt_rx.tcl connect to them by name; and adc_{i,q}_slice, without a
# load, because boards/libre/xo_corrector.tcl rewires their inputs.
# ============================================================================

ad_ip_parameter axi_ad9361 CONFIG.DAC_DDS_DISABLE 1

# Memory ports of the two IIO DMAs (maia.tcl makes these connections)
ad_ip_parameter sys_ps7 CONFIG.PCW_USE_S_AXI_HP1 {0}
ad_mem_hp2_interconnect sys_cpu_clk sys_ps7/S_AXI_HP2
ad_mem_hp2_interconnect sys_cpu_clk axi_ad9361_adc_dma/m_dest_axi
ad_mem_hp2_interconnect sys_cpu_clk axi_ad9361_dac_dma/m_src_axi

# RX channel 0: the multiplexers of maiafirtoiq.tcl without the decimated input
ad_disconnect util_ad9361_adc_fifo/dout_data_0 util_ad9361_adc_pack/fifo_wr_data_0
ad_disconnect util_ad9361_adc_fifo/dout_data_1 util_ad9361_adc_pack/fifo_wr_data_1
ad_disconnect util_ad9361_adc_pack/fifo_wr_en util_ad9361_adc_fifo/dout_valid_0
ad_disconnect util_ad9361_adc_fifo/dout_enable_0 util_ad9361_adc_pack/enable_0
ad_disconnect util_ad9361_adc_fifo/dout_enable_1 util_ad9361_adc_pack/enable_1

foreach {name ch pack} {mux_decim_i 0 0 mux_decim_q 1 1} {
    create_bd_cell -type module -reference ad_bus_mux $name
    ad_connect $name/select_path GND
    ad_connect $name/valid_in_1  GND
    ad_connect $name/enable_in_1 GND
    ad_connect $name/data_in_1   GND
    ad_connect util_ad9361_adc_fifo/dout_valid_$ch  $name/valid_in_0
    ad_connect util_ad9361_adc_fifo/dout_enable_$ch $name/enable_in_0
    ad_connect util_ad9361_adc_fifo/dout_data_$ch   $name/data_in_0
    ad_connect $name/data_out   util_ad9361_adc_pack/fifo_wr_data_$pack
    ad_connect $name/enable_out util_ad9361_adc_pack/enable_$pack
}
ad_connect mux_decim_i/valid_out util_ad9361_adc_pack/fifo_wr_en

foreach {name ch} {adc_i_slice 0 adc_q_slice 1} {
    ad_ip_instance xlslice $name
    ad_ip_parameter $name CONFIG.DIN_WIDTH 16
    ad_ip_parameter $name CONFIG.DOUT_WIDTH 12
    ad_ip_parameter $name CONFIG.DIN_FROM 11
    ad_connect util_ad9361_adc_fifo/dout_data_$ch $name/Din
}

puts "dvbt: block design without maia_sdr, sweeper and DDS (DVBT_NO_MAIA=1)"
