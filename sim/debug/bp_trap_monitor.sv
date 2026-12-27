// Debug-only: print every trap BlackParrot takes (mepc / mcause / mtval).
// Bound into bp_be_csr without modifying upstream RTL.  Add to a Verilator
// build with:  make build BUILD_ARGS="... $(HB_REPO)/sim/debug/bp_trap_monitor.sv"
// Signal names from black-parrot bp_be/src/v/bp_be_calculator/bp_be_csr.sv
// (exception_v_lo / mepc_li / mcause_li / mtval_li, lines ~536-553).
module bp_trap_monitor
  (input clk_i
   , input reset_i
   , input exception_v_i
   , input interrupt_v_i
   , input [63:0] epc_i
   , input [63:0] cause_i
   , input [63:0] tval_i
   );

  always_ff @(negedge clk_i)
    if (!reset_i && (exception_v_i || interrupt_v_i))
      $display("[BP-TRAP] t=%0t %m exc=%b int=%b mepc=%h mcause=%h mtval=%h",
               $time, exception_v_i, interrupt_v_i, epc_i, cause_i, tval_i);

endmodule

bind bp_be_csr bp_trap_monitor bp_trap_mon
  (.clk_i(clk_i)
   ,.reset_i(reset_i)
   ,.exception_v_i(exception_v_lo)
   ,.interrupt_v_i(interrupt_v_lo)
   ,.epc_i(64'(mepc_li))
   ,.cause_i(64'(mcause_li))
   ,.tval_i(64'(mtval_li))
   );
