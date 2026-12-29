# Out-of-context synthesis, place and route of the DVB-T2 receive back end without the LDPC
# decoder (rtl/dvbt2_rx_be.v with a stand-in of a few registers for dvbt2_ldpc_dec) for the Zynq-7020, to measure the
# size and speed of the new blocks (docs/t2_rx_back_end.md). The decoder has its own run
# (t2_ldpc_ooc.tcl). No bitstream, no project; nothing is written to the repository: the sources
# are copied to <output directory>/src and Vivado runs there.
#
#   vivado -mode batch -nojournal -log <output directory>/vivado.log \
#          -source fpga/dvbt/sim/t2_be_ooc.tcl -tclargs <output directory> [clk ns] [dclk ns] [synth|route]
#
# The output directory must be outside the repository. Defaults: sample clock 16 ns (61.44 MHz, the
# fastest the AD936x interface runs), decoder clock 10 ns, "route".
# Reports: synth_util.rpt, route_util.rpt, route_util_hier.rpt, route_timing.rpt.
# On this PC Vivado 2023.2 is D:\Xilinx\Vivado\2023.2\bin\vivado.bat, started from PowerShell.

if {[llength $argv] < 1} { puts "usage: -tclargs <output directory> \[clk ns\] \[dclk ns\] \[synth|route\]"; exit 2 }
set outdir [file normalize [lindex $argv 0]]
set pclk   [expr {[llength $argv] > 1 ? [lindex $argv 1] : 16.0}]
set pdclk  [expr {[llength $argv] > 2 ? [lindex $argv 2] : 10.0}]
set upto   [expr {[llength $argv] > 3 ? [lindex $argv 3] : "route"}]
set part   xc7z020clg400-1
set here   [file normalize [file dirname [info script]]]
set repo   [file normalize [file join $here .. .. ..]]
set rtl    [file join $here .. rtl]
if {[string first [string tolower $repo] [string tolower $outdir]] == 0} { puts "the output directory must be outside the repository"; exit 2 }

set srcs {dvbt2_rx_be.v dvbt2_be_corr.v dvbt2_be_map.v dvbt2_be_cells.v dvbt2_be_demap.v dvbt2_be_out.v dvbt_async_fifo.v}
file mkdir [file join $outdir src]
foreach f [concat $srcs {dvbt2_be_tab.vh dvbt2_be_pilot.mem dvbt2_be_sincos.mem}] {
    file copy -force [file join $rtl $f] [file join $outdir src $f]
}
cd [file join $outdir src]

# a stand-in for the decoder (a few registers that use every port; opt_design takes no black box)
set fp [open ldpc_stub.v w]
puts $fp {module dvbt2_ldpc_dec (
    input wire clk, input wire rst_n, input wire [2:0] cfg_rate, input wire [5:0] cfg_max_iter,
    input wire in_valid, output wire in_ready, input wire [5:0] in_llr,
    input wire ra_valid, input wire [8:0] ra_word, input wire [5:0] ra_lane, input wire [5:0] ra_llr, input wire ra_last,
    output wire out_valid, input wire out_ready, output wire [7:0] out_data, output wire out_last,
    output wire st_valid, output wire [5:0] st_iters, output wire st_ok, output wire busy);
    reg [15:0] s;
    always @(posedge clk) s <= !rst_n ? 16'd0 : {s[14:0], ^{cfg_rate, cfg_max_iter, in_valid, in_llr, ra_valid, ra_word, ra_lane, ra_llr, ra_last, out_ready}};
    assign in_ready = s[0]; assign out_valid = s[1]; assign out_data = s[9:2]; assign out_last = s[10];
    assign st_valid = s[11]; assign st_iters = s[15:10]; assign st_ok = s[12]; assign busy = s[13];
endmodule}
close $fp

read_verilog [concat $srcs ldpc_stub.v]
synth_design -top dvbt2_rx_be -part $part -mode out_of_context -include_dirs .
create_clock -name clk -period $pclk [get_ports clk]
create_clock -name dclk -period $pdclk [get_ports dclk]
set_clock_groups -asynchronous -group clk -group dclk
report_utilization -file [file join $outdir synth_util.rpt]
report_utilization -hierarchical -file [file join $outdir synth_util_hier.rpt]

if {$upto eq "route"} {
    opt_design
    place_design
    phys_opt_design
    route_design
    report_utilization -file [file join $outdir route_util.rpt]
    report_utilization -hierarchical -file [file join $outdir route_util_hier.rpt]
    report_timing_summary -file [file join $outdir route_timing.rpt]
}
puts "t2_be_ooc: done, reports in $outdir"
