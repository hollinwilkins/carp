# Out-of-context synthesis of one tile's processor (bsg_manycore_proc_vanilla:
# core, endpoint, network units) or the context unit alone, on the KV260's
# part at 40 MHz:  vivado -mode batch -source synth.tcl -tclargs NAME OUT FILELIST INCDIRS
lassign $argv name out list incs
set part xck26-sfvc784-2LV-c
if {$name eq "unit"} {
    read_verilog -sv [lsearch -inline [split [read [set f [open $list]]] "\n"] */koibl_ctx_unit.sv]
    synth_design -top koibl_ctx_unit -part $part -mode out_of_context
} else {
    set f [open $list]; set files [split [string trim [read $f]] "\n"]; close $f
    # a project, so that only what the tile uses is compiled, in order
    create_project -in_memory -part $part
    add_files -norecurse $files
    set_property file_type SystemVerilog [get_files {*.sv *.v}]
    set_property file_type {Verilog Header} [get_files *.svh]
    set_property include_dirs [split $incs ,] [current_fileset]
    set_property source_mgmt_mode All [current_project]
    set_property top bsg_manycore_proc_vanilla [current_fileset]
    update_compile_order -fileset [current_fileset]
    # as in the 2x2 cells of manycore2c (pod_X2Y1_mesh_X2Y2)
    synth_design -top bsg_manycore_proc_vanilla -part $part -mode out_of_context \
        -generic [list \
        x_cord_width_p=7 y_cord_width_p=7 pod_x_cord_width_p=6 pod_y_cord_width_p=6 \
        data_width_p=32 addr_width_p=28 icache_tag_width_p=12 icache_entries_p=1024 \
        dmem_size_p=1024 vcache_size_p=2048 vcache_block_size_in_words_p=8 vcache_sets_p=64 \
        num_tiles_x_p=2 num_tiles_y_p=2 icache_block_size_in_words_p=4 ipoly_hashing_p=0 \
        rev_fifo_els_p=3 fwd_fifo_els_p=3 barrier_dirs_p=7]
}
create_clock -period 25.0 -name clk [get_ports clk_i]
report_utilization -file $out/util_$name.txt
report_utilization -hierarchical -hierarchical_depth 3 -file $out/hier_$name.txt
report_timing_summary -file $out/timing_$name.txt
report_timing -max_paths 1 -file $out/path_$name.txt
