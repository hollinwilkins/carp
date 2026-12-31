# Out-of-context synthesis of one scheduler unit on the KV260's part
# (milestone15.md H1): utilization and timing at 40 MHz.
#   vivado -mode batch -source synth.tcl -tclargs STAGES OUTDIR       design B, STAGES ready bits
#   vivado -mode batch -source synth.tcl -tclargs c OUTDIR            design C (koibl_sched_c)
set stages [lindex $argv 0]
set out [lindex $argv 1]
file mkdir $out
set dir [file dirname [info script]]
if {$stages eq "c"} {
    read_verilog -sv [file join $dir koibl_sched_c.sv]
    synth_design -top koibl_sched_c -part xck26-sfvc784-2LV-c -mode out_of_context
} else {
    read_verilog -sv [file join $dir koibl_sched_unit.sv]
    synth_design -top koibl_sched_unit -part xck26-sfvc784-2LV-c -mode out_of_context -generic stages_p=$stages
}
create_clock -period 25.0 -name clk [get_ports clk_i]
report_utilization -file $out/util_$stages.txt
report_timing_summary -file $out/timing_$stages.txt
