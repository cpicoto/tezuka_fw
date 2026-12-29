# ============================================================================
# CDC constraints for fmatv_rx_axi (FM ATV front end, 0x43C50000)
# ============================================================================
# s_axi_aclk (100 MHz FCLK_CLK0) <-> iq_clk (util_ad9361_divclk). Every bus is
# held static by a req/ack toggle handshake (control) or a snapshot bank
# (counters); the toggles go through 2-FF ASYNC_REG synchronizers. Bounding the
# datapath to 8 ns (< one s_axi_aclk period) keeps the bus ahead of its toggle.
# Every rule has both -from and -to (a -to-only set_max_delay -datapath_only is
# dropped by Vivado, CRITICAL WARNING 18-540). Implementation only.
# ============================================================================

# 1. toggle synchronizer inputs
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *fmatv_rx_0*/cdc_cfg_req_tog_reg}]  -to [get_cells -hier -filter {NAME =~ *fmatv_rx_0*/cdc_cfg_req_iq1_reg}]  8.0
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *fmatv_rx_0*/cdc_cfg_ack_iq_reg}]   -to [get_cells -hier -filter {NAME =~ *fmatv_rx_0*/cdc_cfg_ack_s1_reg}]   8.0
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *fmatv_rx_0*/cdc_snap_req_axi_reg}] -to [get_cells -hier -filter {NAME =~ *fmatv_rx_0*/cdc_snap_req_iq1_reg}] 8.0
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *fmatv_rx_0*/cdc_snap_ack_iq_reg}]  -to [get_cells -hier -filter {NAME =~ *fmatv_rx_0*/cdc_snap_ack_s1_reg}]  8.0

# 2. control shadow (s_axi_aclk -> iq_clk)
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *fmatv_rx_0*/cdc_cfg_shadow_reg*}] -to [get_cells -hier -filter {NAME =~ *fmatv_rx_0*/iq_ctrl_reg* || NAME =~ *fmatv_rx_0*/iq_nco_reg*}] 8.0

# 3. counter snapshot (iq_clk -> s_axi_aclk)
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *fmatv_rx_0*/cdc_snap_iq_reg*}] -to [get_cells -hier -filter {NAME =~ *fmatv_rx_0*/axi_snap_reg*}] 8.0

# 4. FM ATV transmitter (fmatv_tx_axi, 0x43C60000): single bits into 2-FF synchronizers
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *fmatv_tx_0*/run_reg*}]         -to [get_cells -hier -filter {NAME =~ *fmatv_tx_0*/cdc_run_iq1_reg}] 8.0
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *fmatv_tx_0*/ctrl_reg*}]        -to [get_cells -hier -filter {NAME =~ *fmatv_tx_0*/cdc_sel_iq1_reg || NAME =~ *fmatv_tx_0*/cdc_tx2_iq1_reg || NAME =~ *fmatv_tx_0*/cdc_am_iq1_reg}] 8.0
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *fmatv_tx_0*/primed_reg}]       -to [get_cells -hier -filter {NAME =~ *fmatv_tx_0*/cdc_go_iq1_reg}] 8.0
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *fmatv_tx_0*/cdc_und_tog_reg}]  -to [get_cells -hier -filter {NAME =~ *fmatv_tx_0*/cdc_und_s1_reg}] 8.0

# 5. its two FIFOs (block RAM): Gray pointers into their synchronizers, skew below one 100 MHz period
#    (the top Gray bit is the top binary bit: synthesis keeps one register, under either name)
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *fmatv_tx_0*/u_*/wgray_reg* || NAME =~ *fmatv_tx_0*/u_*/wbin_reg*}] -to [get_cells -hier -filter {NAME =~ *fmatv_tx_0*/u_*/sync_w1_reg*}] 8.0
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *fmatv_tx_0*/u_*/rgray_reg* || NAME =~ *fmatv_tx_0*/u_*/rbin_reg*}] -to [get_cells -hier -filter {NAME =~ *fmatv_tx_0*/u_*/sync_r1_reg*}] 8.0
