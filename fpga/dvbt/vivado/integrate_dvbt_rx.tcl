# ============================================================================
# Vivado 2023.1 Block Design Integration Hook for LibreSDR Tezuka (maia-hdl)
# ============================================================================
# Source this Tcl snippet at the end of:
#   F5OEO/maia-sdr/maia-hdl/projects/tezuka/system_bd.tcl
# (after dvbs2_symfront and cs12_8mux_chan0 are instantiated, before
#  assign_bd_address / validate_bd_design).
#
# What it does:
#   1. Adds rtl/{dvbt_rx_axi.v, dvbt_rx_core.v, gi_sync.v, pilot_eq.v,
#      sym_deinterleaver.v, dvbt_qam_demap.v, dvbt_2k_prbs_init.vh,
#      dvbt_2k_perm_init.vh, dvbt_2k_slot_init.vh} and the DVB-T2 front end
#      rtl/{dvbt2_p1_detect.v, dvbt2_p1_gate.v, dvbt2_delay.v, dvbt2_eq.v, dvbt2_pilot_init.vh,
#      dvbt2_recip_init.vh, dvbt2_p1rot_init.vh} (CTRL[16], docs/t2_rx_front_end.md)
#      to the Vivado project sources. DVBT_RX_ENABLE_T2=0 in the environment
#      builds the receiver without the DVB-T2 front end (ENABLE_T2 = 0).
#      DVBT_RX_ENABLE_T2_BE=1 in the environment adds the DVB-T2 hardware back end
#      (ENABLE_T2_BE = 1, CAP_VER bit 8, registers 0x60..0x78; docs/t2_rx_back_end.md
#      section 8): rtl/{dvbt2_rx_be.v, dvbt2_be_*.v, dvbt2_ldpc_*.v} with their .vh and
#      .mem files, and its decoder clock dclk on the 100 MHz sys_cpu_clk.
#      Built with Vivado 2023.2 for both 7020 boards (15 Dec 2026), without the
#      Maia core (DVBT_NO_MAIA=1), and run on both boards (16 Dec 2026).
#   2. Instantiates Xilinx free xfft:9.1 (2K Pipelined Streaming I/O,
#      Bit-Reversed Order, Scaled fixed-point 16-bit).
#   3. Instantiates dvbt_rx_axi inline on RX Channel 0 between
#      dvbs2_symfront (or mux_decim_{i,q}) and cs12_8mux_chan0.
#      - Boots in bypass mode (CTRL=0) -> stock Tezuka/iio_readdev unchanged!
#      - Enable via AXI-Lite 0x43C30000 CTRL=1 -> streams packed 8-bit DVB-T
#        soft bits through util_ad9361_adc_pack -> axi_ad9361_adc_dma -> DDR3!
# ============================================================================

set ::dvbt_rx_script_dir [file dirname [file normalize [info script]]]

proc add_dvbt_rx_to_tezuka_bd { dvbt_rtl_dir } {
    # 1. Add Verilog RTL sources + Verilog header (.vh) files
    add_files -norecurse [list \
        "${dvbt_rtl_dir}/dvbt_2k_prbs_init.vh" \
        "${dvbt_rtl_dir}/dvbt_2k_perm_init.vh" \
        "${dvbt_rtl_dir}/dvbt_2k_slot_init.vh" \
        "${dvbt_rtl_dir}/dvbt2_pilot_init.vh" \
        "${dvbt_rtl_dir}/dvbt2_recip_init.vh" \
        "${dvbt_rtl_dir}/dvbt2_p1rot_init.vh" \
        "${dvbt_rtl_dir}/dvbt2_p1_detect.v" \
        "${dvbt_rtl_dir}/dvbt2_p1_gate.v" \
        "${dvbt_rtl_dir}/dvbt2_delay.v" \
        "${dvbt_rtl_dir}/dvbt2_eq.v" \
        "${dvbt_rtl_dir}/decim3_fir.v" \
        "${dvbt_rtl_dir}/cic_decim.v" \
        "${dvbt_rtl_dir}/rx_slide.v" \
        "${dvbt_rtl_dir}/rx_slide_init.vh" \
        "${dvbt_rtl_dir}/dvbt_rx_axi.v" \
        "${dvbt_rtl_dir}/dvbt_rx_core.v" \
        "${dvbt_rtl_dir}/dvbt_rx_depunc.v" \
        "${dvbt_rtl_dir}/dvbt_rx_viterbi.v" \
        "${dvbt_rtl_dir}/dvbt_rx_sync_forney.v" \
        "${dvbt_rtl_dir}/dvbt_rx_rs204.v" \
        "${dvbt_rtl_dir}/dvbt_rx_fec.v" \
        "${dvbt_rtl_dir}/dvbt_async_fifo.v" \
        "${dvbt_rtl_dir}/dvbt_cdc_bus.v" \
        "${dvbt_rtl_dir}/gi_sync.v" \
        "${dvbt_rtl_dir}/pilot_eq.v" \
        "${dvbt_rtl_dir}/dvbt_qam_demap.v" \
        "${dvbt_rtl_dir}/sym_deinterleaver.v" \
    ]
    set_property file_type {Verilog Header} [get_files [list "${dvbt_rtl_dir}/dvbt_2k_prbs_init.vh" "${dvbt_rtl_dir}/dvbt_2k_perm_init.vh" "${dvbt_rtl_dir}/dvbt_2k_slot_init.vh" \
        "${dvbt_rtl_dir}/dvbt2_pilot_init.vh" "${dvbt_rtl_dir}/dvbt2_recip_init.vh" "${dvbt_rtl_dir}/dvbt2_p1rot_init.vh" "${dvbt_rtl_dir}/rx_slide_init.vh"]]
    set_property include_dirs [concat [get_property include_dirs [current_fileset]] [list "${dvbt_rtl_dir}"]] [current_fileset]

    # DVB-T2 hardware back end (DVBT_RX_ENABLE_T2_BE=1; needs the T2 front end).
    # The .mem files are read with $readmemb / $readmemh by name: they must be sources of the
    # project (Vivado then finds them whatever its working directory is).
    set dvbt_rx_t2_be [expr {[info exists ::env(DVBT_RX_ENABLE_T2_BE)] && $::env(DVBT_RX_ENABLE_T2_BE) eq "1"}]
    if {$dvbt_rx_t2_be && [info exists ::env(DVBT_RX_ENABLE_T2)] && $::env(DVBT_RX_ENABLE_T2) eq "0"} {
        error "dvbt_rx: DVBT_RX_ENABLE_T2_BE=1 needs the DVB-T2 front end (DVBT_RX_ENABLE_T2 must not be 0)"
    }
    if {$dvbt_rx_t2_be} {
        add_files -norecurse [list \
            "${dvbt_rtl_dir}/dvbt2_be_tab.vh" \
            "${dvbt_rtl_dir}/dvbt2_ldpc_tab.vh" \
            "${dvbt_rtl_dir}/dvbt2_be_pilot.mem" \
            "${dvbt_rtl_dir}/dvbt2_be_sincos.mem" \
            "${dvbt_rtl_dir}/dvbt2_ldpc_rom.mem" \
            "${dvbt_rtl_dir}/dvbt2_rx_be.v" \
            "${dvbt_rtl_dir}/dvbt2_be_corr.v" \
            "${dvbt_rtl_dir}/dvbt2_be_map.v" \
            "${dvbt_rtl_dir}/dvbt2_be_cells.v" \
            "${dvbt_rtl_dir}/dvbt2_be_demap.v" \
            "${dvbt_rtl_dir}/dvbt2_be_out.v" \
            "${dvbt_rtl_dir}/dvbt2_ldpc_dec.v" \
            "${dvbt_rtl_dir}/dvbt2_ldpc_ram.v" \
            "${dvbt_rtl_dir}/dvbt2_ldpc_ram_be.v" \
            "${dvbt_rtl_dir}/dvbt2_ldpc_rot.v" \
        ]
        set_property file_type {Verilog Header} [get_files [list "${dvbt_rtl_dir}/dvbt2_be_tab.vh" "${dvbt_rtl_dir}/dvbt2_ldpc_tab.vh"]]
        set_property file_type {Memory Initialization Files} [get_files [list "${dvbt_rtl_dir}/dvbt2_be_pilot.mem" \
            "${dvbt_rtl_dir}/dvbt2_be_sincos.mem" "${dvbt_rtl_dir}/dvbt2_ldpc_rom.mem"]]
    }
    update_compile_order -fileset sources_1

    # 2. Instantiate free Xilinx 2K FFT IP (xfft v9.1)
    set xfft_dvbt [create_bd_cell -type ip -vlnv xilinx.com:ip:xfft:9.1 xfft_dvbt_2k]
    set_property -dict [list \
        CONFIG.transform_length {2048} \
        CONFIG.implementation_options {pipelined_streaming_io} \
        CONFIG.data_format {fixed_point} \
        CONFIG.input_width {16} \
        CONFIG.phase_factor_width {16} \
        CONFIG.scaling_options {scaled} \
        CONFIG.rounding_modes {convergent_rounding} \
        CONFIG.output_ordering {bit_reversed_order} \
        CONFIG.cyclic_prefix_insertion {false} \
        CONFIG.aresetn {true} \
        CONFIG.throttle_scheme {nonrealtime} \
        CONFIG.number_of_stages_using_block_ram_for_data_and_phase_factors {3} \
    ] $xfft_dvbt

    # 3. Instantiate dvbt_rx_axi module reference (FFT_IN_BITREV=1 matches bit_reversed_order -> -2 BRAM36)
    set dvbt_rx [create_bd_cell -type module -reference dvbt_rx_axi dvbt_rx_0]
    set_property CONFIG.FFT_IN_BITREV {1} $dvbt_rx
    # DVB-T2 front end (ENABLE_T2, default 1: CTRL[16], CAP_VER bit 7). It adds multipliers and block
    # RAM (docs/t2_rx_front_end.md, "Logic estimate"); DVBT_RX_ENABLE_T2=0 builds without it.
    if {[info exists ::env(DVBT_RX_ENABLE_T2)] && $::env(DVBT_RX_ENABLE_T2) eq "0"} {
        set_property CONFIG.ENABLE_T2 {0} $dvbt_rx
    }
    # DVB-T2 hardware back end (ENABLE_T2_BE, default 0: CAP_VER bit 8, registers 0x60..0x78). It adds
    # about 13.5 block RAM tiles, 20 DSP48 and 3500 LUT, and the LDPC decoder 27.5 tiles more
    # (docs/t2_rx_back_end.md section 5, docs/t2_ldpc_decoder.md).
    if {$dvbt_rx_t2_be} {
        set_property CONFIG.ENABLE_T2_BE {1} $dvbt_rx
    }

    # 4. Clocks & resets
    # AXI-Lite: 100 MHz sys_cpu_clk; IQ datapath & xfft: util_ad9361_divclk/clk_out (6.857 MHz)
    ad_connect sys_cpu_clk dvbt_rx_0/s_axi_aclk
    ad_connect sys_cpu_resetn dvbt_rx_0/s_axi_aresetn
    # Decoder clock of the DVB-T2 back end: the same 100 MHz net (the core treats dclk as
    # asynchronous to iq_clk; it needs 88 MHz or more for 256-QAM in 6 MHz). Without the back
    # end the pin is not used inside the core; it is connected all the same so that it is not
    # left open.
    ad_connect sys_cpu_clk dvbt_rx_0/dclk

    ad_connect util_ad9361_divclk/clk_out dvbt_rx_0/iq_clk
    ad_connect util_ad9361_divclk/clk_out xfft_dvbt_2k/aclk
    ad_connect util_ad9361_divclk_reset/peripheral_aresetn dvbt_rx_0/iq_rst_n
    connect_bd_net [get_bd_pins dvbt_rx_0/fft_aresetn] [get_bd_pins xfft_dvbt_2k/aresetn]

    # 5. Wire dvbt_rx_0 <-> xfft_dvbt_2k AXI4-Stream ports
    connect_bd_net [get_bd_pins dvbt_rx_0/m_axis_fft_cfg_tvalid] [get_bd_pins xfft_dvbt_2k/s_axis_config_tvalid]
    connect_bd_net [get_bd_pins dvbt_rx_0/m_axis_fft_cfg_tdata]  [get_bd_pins xfft_dvbt_2k/s_axis_config_tdata]
    connect_bd_net [get_bd_pins xfft_dvbt_2k/s_axis_config_tready] [get_bd_pins dvbt_rx_0/m_axis_fft_cfg_tready]

    connect_bd_net [get_bd_pins dvbt_rx_0/m_axis_fft_tvalid] [get_bd_pins xfft_dvbt_2k/s_axis_data_tvalid]
    connect_bd_net [get_bd_pins dvbt_rx_0/m_axis_fft_tdata]  [get_bd_pins xfft_dvbt_2k/s_axis_data_tdata]
    connect_bd_net [get_bd_pins dvbt_rx_0/m_axis_fft_tlast]  [get_bd_pins xfft_dvbt_2k/s_axis_data_tlast]
    connect_bd_net [get_bd_pins xfft_dvbt_2k/s_axis_data_tready] [get_bd_pins dvbt_rx_0/m_axis_fft_tready]

    connect_bd_net [get_bd_pins xfft_dvbt_2k/m_axis_data_tvalid] [get_bd_pins dvbt_rx_0/s_axis_fft_tvalid]
    connect_bd_net [get_bd_pins xfft_dvbt_2k/m_axis_data_tdata]  [get_bd_pins dvbt_rx_0/s_axis_fft_tdata]
    connect_bd_net [get_bd_pins xfft_dvbt_2k/m_axis_data_tlast]  [get_bd_pins dvbt_rx_0/s_axis_fft_tlast]
    connect_bd_net [get_bd_pins dvbt_rx_0/s_axis_fft_tready] [get_bd_pins xfft_dvbt_2k/m_axis_data_tready]

    # 6. Splice dvbt_rx_0 inline between dvbs2_symfront (or mux_decim_{i,q}) and cs12_8mux_chan0/1
    if {[llength [get_bd_cells -quiet dvbs2_symfront]] > 0} {
        ad_disconnect dvbs2_symfront/re_out     cs12_8mux_chan0/I0
        ad_disconnect dvbs2_symfront/im_out     cs12_8mux_chan0/Q0
        ad_disconnect dvbs2_symfront/strobe_out cs12_8mux_chan0/valid_in
        if {[llength [get_bd_cells -quiet cs12_8mux_chan1]] > 0} {
            ad_disconnect dvbs2_symfront/strobe_out cs12_8mux_chan1/valid_in
        }
        ad_connect dvbs2_symfront/re_out     dvbt_rx_0/re_in
        ad_connect dvbs2_symfront/im_out     dvbt_rx_0/im_in
        ad_connect dvbs2_symfront/strobe_out dvbt_rx_0/strobe_in
    } else {
        ad_disconnect mux_decim_i/data_out  cs12_8mux_chan0/I0
        ad_disconnect mux_decim_q/data_out  cs12_8mux_chan0/Q0
        ad_disconnect mux_decim_i/valid_out cs12_8mux_chan0/valid_in
        if {[llength [get_bd_cells -quiet cs12_8mux_chan1]] > 0} {
            ad_disconnect mux_decim_i/valid_out cs12_8mux_chan1/valid_in
        }
        ad_connect mux_decim_i/data_out  dvbt_rx_0/re_in
        ad_connect mux_decim_q/data_out  dvbt_rx_0/im_in
        ad_connect mux_decim_i/valid_out dvbt_rx_0/strobe_in
    }

    # RX2 samples (AD9363 channel 2, same divclk strobe as channel 1) for the
    # CTRL[5] channel select. The pins are also used by cs12_8mux_chan1;
    # this only adds a load.
    ad_connect util_ad9361_adc_fifo/dout_data_2 dvbt_rx_0/re2_in
    ad_connect util_ad9361_adc_fifo/dout_data_3 dvbt_rx_0/im2_in

    ad_connect dvbt_rx_0/re_out     cs12_8mux_chan0/I0
    ad_connect dvbt_rx_0/im_out     cs12_8mux_chan0/Q0
    ad_connect dvbt_rx_0/strobe_out cs12_8mux_chan0/valid_in
    if {[llength [get_bd_cells -quiet cs12_8mux_chan1]] > 0} {
        ad_connect dvbt_rx_0/strobe_out cs12_8mux_chan1/valid_in
    }

    # 7. Attach AXI4-Lite slave to PS7 GP0 interconnect at 0x43C30000 via ADI helper
    ad_cpu_interconnect 0x43C30000 dvbt_rx_0

    # 8. Add CDC timing constraints if present alongside this script
    set cdc_xdc [file join $::dvbt_rx_script_dir "dvbt_cdc.xdc"]
    if {[file exists $cdc_xdc] && [llength [get_files -quiet "*dvbt_cdc.xdc"]] == 0} {
        add_files -fileset constrs_1 -norecurse $cdc_xdc
        puts "dvbt_rx: added CDC constraints $cdc_xdc"
    }

    # 9. Sample-rate multicycle on the DVB-T core internals (dvbt_timing.xdc).
    #    divclk = sample rate; ADI constrains it at 125 MHz, the cores run at
    #    6.857 MSPS. Implementation only: the cells exist by name only in the
    #    full netlist (the cores are synthesized out of context).
    set timing_xdc [file join $::dvbt_rx_script_dir "dvbt_timing.xdc"]
    if {![file exists $timing_xdc]} {
        error "dvbt_rx: required timing constraints missing: $timing_xdc"
    }
    if {[llength [get_files -quiet "*dvbt_timing.xdc"]] == 0} {
        add_files -fileset constrs_1 -norecurse $timing_xdc
        set_property used_in_synthesis false [get_files $timing_xdc]
        set_property used_in_implementation true [get_files $timing_xdc]
        set_property processing_order LATE [get_files $timing_xdc]
        puts "dvbt_rx: added sample-rate multicycle constraints $timing_xdc"
    }
}

# Call after the project's OOC runs exist (after ADI's adi_project, before
# adi_project_run). Vivado 2023.1 on Windows crashed (EXCEPTION_ACCESS_VIOLATION)
# synthesizing dvbt_rx_0 with the default directive; RuntimeOptimized avoids it.
# scripts/build_bitstream.sh calls this; the timing-clean 2023.2 builds used it.
proc set_dvbt_rx_synth_options {} {
    foreach r [get_runs -quiet -filter {NAME =~ "*_dvbt_rx_0_*synth_1"}] {
        set_property STEPS.SYNTH_DESIGN.ARGS.DIRECTIVE RuntimeOptimized $r
        puts "DVB-T RX: $r -> synth directive RuntimeOptimized"
    }
    # xc7z010 (Pluto+): every slice is in use. With the shifts for the 667 kHz and
    # 1 MHz channels the placer was 6 slices short, and the timing-driven placement
    # (ExtraTimingOpt) used until then spreads the logic too much. Optimizing for
    # area and merging control sets takes out about 1000 LUT; with that the default
    # placement fits and meets timing (WNS +0.119 ns, WHS +0.008 ns in the trial run).
    set impl [get_runs -quiet impl_1]
    if {$impl ne "" && [string match "xc7z010*" [get_property PART [current_project]]]} {
        set_property STEPS.OPT_DESIGN.ARGS.DIRECTIVE ExploreArea $impl
        set_property STEPS.OPT_DESIGN.TCL.POST "$::env(LIBRESDR_DVBT_REPO)/vivado/merge_control_sets.tcl" $impl
        set_property STEPS.PLACE_DESIGN.ARGS.DIRECTIVE Default $impl
        set_property STEPS.PHYS_OPT_DESIGN.ARGS.DIRECTIVE AggressiveExplore $impl
        set_property STEPS.ROUTE_DESIGN.ARGS.DIRECTIVE AggressiveExplore $impl
        set_property STEPS.POST_ROUTE_PHYS_OPT_DESIGN.IS_ENABLED true $impl
        set_property STEPS.POST_ROUTE_PHYS_OPT_DESIGN.ARGS.DIRECTIVE AggressiveExplore $impl
        puts "DVB-T: impl_1 on [get_property PART [current_project]] -> opt ExploreArea, place Default, route/phys_opt AggressiveExplore"
    }
}
