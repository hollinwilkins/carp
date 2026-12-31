// A koibl_tile with the bigblade machine's parameters, for lint-tile.sh.
module koibl_lint_top
  import bsg_manycore_pkg::*;
  #(localparam lw = `bsg_manycore_link_sif_width(28,32,7,7))
  (input clk_i, input reset_i, input [lw-1:0] link_sif_i, output [lw-1:0] link_sif_o
   , input barrier_data_i, output barrier_data_o, output [6:0] src_o, output [2:0] dest_o
   , input [1:0] my_x_i, input [0:0] my_y_i, input [4:0] pod_x_i, input [5:0] pod_y_i);
  koibl_tile #(.x_cord_width_p(7), .y_cord_width_p(7), .data_width_p(32), .addr_width_p(28)
    , .dmem_size_p(1024), .vcache_size_p(8192), .vcache_block_size_in_words_p(8), .vcache_sets_p(64)
    , .icache_entries_p(1024), .icache_tag_width_p(12), .icache_block_size_in_words_p(4)
    , .num_tiles_x_p(4), .num_tiles_y_p(2), .pod_x_cord_width_p(5), .pod_y_cord_width_p(6)
    , .fwd_fifo_els_p(2), .rev_fifo_els_p(2), .barrier_dirs_p(7), .ipoly_hashing_p(0))
  t (.clk_i, .reset_i, .link_sif_i, .link_sif_o, .barrier_data_i, .barrier_data_o
     , .barrier_src_r_o(src_o), .barrier_dest_r_o(dest_o), .my_x_i, .my_y_i, .pod_x_i, .pod_y_i);
endmodule
