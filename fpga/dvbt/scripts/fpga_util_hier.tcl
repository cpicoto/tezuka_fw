# Hierarchical utilisation of a routed design, for the per-block shares in /api/perf "fpga.blocks".
#   vivado -mode batch -source scripts/fpga_util_hier.tcl -tclargs <system_top_routed.dcp> <out.rpt>
# Then: scripts/fpga_util_json.py <placed util .rpt> <system_top.bin> <out.json> --hier <out.rpt>
set dcp [lindex $argv 0]
set out [lindex $argv 1]
open_checkpoint $dcp
report_utilization -hierarchical -hierarchical_depth 6 -file $out
