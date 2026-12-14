# Out-of-context synthesis, place and route of the DVB-T2 LDPC decoder alone
# (rtl/dvbt2_ldpc_dec.v) for the Zynq-7020, to measure its size and speed
# (docs/t2_ldpc_decoder.md). No bitstream, no project; nothing is written to the
# repository: the sources are copied to <output directory>/src and Vivado runs there.
#
#   vivado -mode batch -nojournal -log <output directory>/vivado.log \
#          -source fpga/dvbt/sim/t2_ldpc_ooc.tcl -tclargs <output directory> [clock period ns] [synth|route]
#
# The output directory must be outside the repository. Default period 10 ns, default "route"
# (synthesis, opt, place, phys_opt, route); "synth" stops after synthesis.
# Reports: synth_util.rpt, synth_timing.rpt, route_util.rpt, route_util_hier.rpt,
# route_timing.rpt, ram_modes.txt (the write mode Vivado chose for each block RAM).
# On this PC Vivado 2023.2 is D:\Xilinx\Vivado\2023.2\bin\vivado.bat, started from PowerShell.

if {[llength $argv] < 1} { puts "usage: -tclargs <output directory> \[period ns\] \[synth|route\]"; exit 2 }
set outdir [file normalize [lindex $argv 0]]
set period [expr {[llength $argv] > 1 ? [lindex $argv 1] : 10.0}]
set upto   [expr {[llength $argv] > 2 ? [lindex $argv 2] : "route"}]
set part   xc7z020clg400-1
set here   [file normalize [file dirname [info script]]]
set repo   [file normalize [file join $here .. .. ..]]
set rtl    [file join $here .. rtl]
if {[string first [string tolower $repo] [string tolower $outdir]] == 0} { puts "the output directory must be outside the repository"; exit 2 }

file mkdir [file join $outdir src]
foreach f {dvbt2_ldpc_dec.v dvbt2_ldpc_ram.v dvbt2_ldpc_ram_be.v dvbt2_ldpc_rot.v dvbt2_ldpc_tab.vh dvbt2_ldpc_rom.mem} {
    file copy -force [file join $rtl $f] [file join $outdir src $f]
}
cd [file join $outdir src]

read_verilog {dvbt2_ldpc_dec.v dvbt2_ldpc_ram.v dvbt2_ldpc_ram_be.v dvbt2_ldpc_rot.v}
synth_design -top dvbt2_ldpc_dec -part $part -mode out_of_context -include_dirs .
create_clock -name clk -period $period [get_ports clk]
report_utilization -file [file join $outdir synth_util.rpt]
report_timing_summary -file [file join $outdir synth_timing.rpt]

set fp [open [file join $outdir ram_modes.txt] w]
foreach c [get_cells -hierarchical -filter {PRIMITIVE_TYPE =~ BMEM.*.*}] {
    puts $fp "$c [get_property REF_NAME $c] RAM_MODE=[get_property RAM_MODE $c] WRITE_MODE_A=[get_property WRITE_MODE_A $c] WRITE_MODE_B=[get_property WRITE_MODE_B $c]"
}
close $fp

if {$upto eq "route"} {
    opt_design
    place_design
    phys_opt_design
    route_design
    report_utilization -file [file join $outdir route_util.rpt]
    report_utilization -hierarchical -file [file join $outdir route_util_hier.rpt]
    report_timing_summary -file [file join $outdir route_timing.rpt]
    write_checkpoint -force [file join $outdir routed.dcp]
}
puts "t2_ldpc_ooc: done, reports in $outdir"
