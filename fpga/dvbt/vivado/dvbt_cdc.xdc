# ============================================================================
# Vivado 2023.1 Clock-Domain Crossing (CDC) Constraints for DVB-T RX & TX
# ============================================================================
# Both dvbt_tx_axi (0x43C40000) and dvbt_rx_axi (0x43C30000) cross between:
#   - s_axi_aclk : 100 MHz Zynq PS7 FCLK_CLK0 (10 ns period)
#   - iq_clk     : 6.857143 MHz AD9363A divclk (145.8 ns period)
#
# All multi-bit buses are protected by req/ack toggle handshakes with static
# shadow registers (control) and coherent snapshot banks (telemetry).
# Bounding the datapath delay to 8 ns (< 1 s_axi_aclk cycle) guarantees zero
# skew relative to the 2-FF toggle synchronizers (which carry ASYNC_REG=TRUE).
# ============================================================================

# 1. Single-bit 2-FF toggle synchronizer inputs (max 8 ns datapath-only)
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *dvbt_*_0*/cdc_ctrl_req_tog_reg}] -to [get_cells -hier -filter {NAME =~ *dvbt_*_0*/cdc_ctrl_req_iq1_reg}] 8.0
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *dvbt_*_0*/cdc_ctrl_ack_iq_reg}]  -to [get_cells -hier -filter {NAME =~ *dvbt_*_0*/cdc_ctrl_ack_s1_reg}]  8.0
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *dvbt_*_0*/cdc_snap_req_axi_reg}] -to [get_cells -hier -filter {NAME =~ *dvbt_*_0*/cdc_snap_req_iq1_reg}] 8.0
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *dvbt_*_0*/cdc_snap_ack_iq_reg}]  -to [get_cells -hier -filter {NAME =~ *dvbt_*_0*/cdc_snap_ack_s1_reg}]  8.0

# 2. Control shadow buses (s_axi_aclk -> iq_clk, held static while req != ack)
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *dvbt_*_0*/cdc_*_shadow_reg*}] -to [get_cells -hier -filter {NAME =~ *dvbt_*_0*/iq_*_reg* || NAME =~ *dvbt_*_0*/m_axis_fft_cfg_*_reg*}] 8.0

# 3. Telemetry snapshot buses (iq_clk -> s_axi_aclk, held static while ack == req)
set_max_delay -datapath_only -quiet -from [get_cells -hier -filter {NAME =~ *dvbt_*_0*/cdc_snap_*_iq_reg*}] -to [get_cells -hier -filter {NAME =~ *dvbt_*_0*/axi_*_snap_reg*}] 8.0
