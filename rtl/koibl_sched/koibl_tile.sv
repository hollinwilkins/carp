// koibl_tile (docs/planning/milestone15.md H2): a tile position holding the
// stock vanilla core and a design C scheduler unit (koibl_sched_c), for
// bsg_manycore_hetero_socket's type 9. A link switch joins three links:
//
//   R  the router's P port (a non-vanilla type: plain valid/ready, 2-element FIFOs)
//   C  bsg_manycore_proc_vanilla's link (credits, as a vanilla router gives it:
//      3-element FIFOs, a credit back a cycle after each dequeue)
//   U  the unit's bsg_manycore_endpoint_standard
//
// Routes:
//   - requests to tile EPA words 0x2000-0x20ff go to the unit, from the
//     router (wakes from other tiles or the host) or straight from this tile's
//     core (its takes and releases, which never leave the tile);
//   - everything else from the router goes to the core;
//   - the unit's responses go to the core when they answer it, else out;
//   - the unit's own requests (loads and atomics on home words in DRAM)
//     go out with reg_id 31, and int_wb responses with reg_id 31 come back
//     to the unit while it has one outstanding. A core load or atomic with
//     rd = x31 waits while the unit has a request out, and the unit waits
//     while the core has one: only one side ever expects such a response.
// Every input of the switch has a FIFO with a bypass (koibl_tile_bypass_fifo):
// a packet that finds its FIFO empty goes on in the cycle it arrives, so a
// core's remote load costs no more cycles than on a stock tile (milestone15.md
// H3b). A FIFO's readiness and credits come from its own state alone, so a
// valid depends on valids, never on a ready.

`include "bsg_manycore_defines.svh"

// A FIFO that an arriving item passes through when it is empty and the sink
// takes the item in that cycle. ready_param_o is the FIFO's own (independent
// of v_i), so a valid/ready source may treat v_i & ready_param_o as accepted,
// and a credit source's credit is a cycle after yumi_i, as without the bypass.
// Order is kept: the bypass is used only when nothing is queued.
module koibl_tile_bypass_fifo
  #(`BSG_INV_PARAM(width_p), `BSG_INV_PARAM(els_p))
  (input clk_i, input reset_i
   , input v_i, input [width_p-1:0] data_i, output logic ready_param_o
   , output logic v_o, output logic [width_p-1:0] data_o, input yumi_i);

  logic q_v, q_enq;
  logic [width_p-1:0] q_d;
  assign v_o = q_v | v_i;
  assign data_o = q_v ? q_d : data_i;
  // queue it unless it passed straight through
  assign q_enq = v_i & ready_param_o & ~(~q_v & yumi_i);

  if (els_p == 2) begin : els_2
    bsg_two_fifo #(.width_p(width_p)) f (
      .clk_i, .reset_i, .v_i(q_enq), .data_i, .ready_param_o
      , .v_o(q_v), .data_o(q_d), .yumi_i(q_v & yumi_i));
  end
  else begin : els_n
    bsg_fifo_1r1w_small #(.width_p(width_p), .els_p(els_p)) f (
      .clk_i, .reset_i, .v_i(q_enq), .data_i, .ready_param_o
      , .v_o(q_v), .data_o(q_d), .yumi_i(q_v & yumi_i));
  end
endmodule

`BSG_ABSTRACT_MODULE(koibl_tile_bypass_fifo)

module koibl_tile
  import bsg_manycore_pkg::*;
  #(`BSG_INV_PARAM(x_cord_width_p)
    , `BSG_INV_PARAM(y_cord_width_p)
    , `BSG_INV_PARAM(data_width_p)
    , `BSG_INV_PARAM(addr_width_p)
    , `BSG_INV_PARAM(dmem_size_p)
    , `BSG_INV_PARAM(vcache_size_p)
    , `BSG_INV_PARAM(vcache_block_size_in_words_p)
    , `BSG_INV_PARAM(vcache_sets_p)
    , debug_p = 0
    , `BSG_INV_PARAM(icache_entries_p)
    , `BSG_INV_PARAM(icache_tag_width_p)
    , `BSG_INV_PARAM(icache_block_size_in_words_p)
    , `BSG_INV_PARAM(num_tiles_x_p)
    , `BSG_INV_PARAM(num_tiles_y_p)
    , `BSG_INV_PARAM(pod_x_cord_width_p)
    , `BSG_INV_PARAM(pod_y_cord_width_p)
    , `BSG_INV_PARAM(fwd_fifo_els_p)       // the router's (2): not used inside
    , `BSG_INV_PARAM(rev_fifo_els_p)
    , `BSG_INV_PARAM(barrier_dirs_p)
    , `BSG_INV_PARAM(ipoly_hashing_p)
    , localparam x_subcord_width_lp = `BSG_SAFE_CLOG2(num_tiles_x_p)
    , y_subcord_width_lp = `BSG_SAFE_CLOG2(num_tiles_y_p)
    , barrier_lg_dirs_lp = `BSG_SAFE_CLOG2(barrier_dirs_p+1)
    , link_sif_width_lp = `bsg_manycore_link_sif_width(addr_width_p,data_width_p,x_cord_width_p,y_cord_width_p)
    )
  (input clk_i
   , input reset_i

   , input [link_sif_width_lp-1:0] link_sif_i
   , output [link_sif_width_lp-1:0] link_sif_o

   , input barrier_data_i
   , output barrier_data_o
   , output [barrier_dirs_p-1:0] barrier_src_r_o
   , output [barrier_lg_dirs_lp-1:0] barrier_dest_r_o

   , input [x_subcord_width_lp-1:0] my_x_i
   , input [y_subcord_width_lp-1:0] my_y_i
   , input [pod_x_cord_width_p-1:0] pod_x_i
   , input [pod_y_cord_width_p-1:0] pod_y_i
   );

  `declare_bsg_manycore_link_sif_s(addr_width_p,data_width_p,x_cord_width_p,y_cord_width_p);
  `declare_bsg_manycore_packet_s(addr_width_p,data_width_p,x_cord_width_p,y_cord_width_p);
  localparam pkt_w_lp = $bits(bsg_manycore_packet_s);
  localparam ret_w_lp = $bits(bsg_manycore_return_packet_s);
  localparam logic [bsg_manycore_reg_id_width_gp-1:0] tag_lp = '1;   // reg_id 31
  localparam core_els_lp = 3;                                        // a vanilla router's P FIFOs

  bsg_manycore_link_sif_s r_li, r_lo, c_li, c_lo, u_li, u_lo;
  assign r_li = link_sif_i;
  assign link_sif_o = r_lo;

  wire [x_cord_width_p-1:0] me_x = {pod_x_i, my_x_i};
  wire [y_cord_width_p-1:0] me_y = {pod_y_i, my_y_i};

  // ------------------------------------------------------------ the core
  bsg_manycore_proc_vanilla #(
    .x_cord_width_p(x_cord_width_p), .y_cord_width_p(y_cord_width_p)
    , .pod_x_cord_width_p(pod_x_cord_width_p), .pod_y_cord_width_p(pod_y_cord_width_p)
    , .data_width_p(data_width_p), .addr_width_p(addr_width_p)
    , .icache_tag_width_p(icache_tag_width_p), .icache_entries_p(icache_entries_p)
    , .dmem_size_p(dmem_size_p), .vcache_size_p(vcache_size_p)
    , .vcache_block_size_in_words_p(vcache_block_size_in_words_p), .vcache_sets_p(vcache_sets_p)
    , .num_tiles_x_p(num_tiles_x_p), .num_tiles_y_p(num_tiles_y_p)
    , .icache_block_size_in_words_p(icache_block_size_in_words_p), .ipoly_hashing_p(ipoly_hashing_p)
    , .rev_fifo_els_p(core_els_lp), .fwd_fifo_els_p(core_els_lp)
    , .debug_p(debug_p), .barrier_dirs_p(barrier_dirs_p)
  ) core (
    .clk_i, .reset_i
    , .link_sif_i(c_li), .link_sif_o(c_lo)
    , .barrier_data_i, .barrier_data_o, .barrier_src_r_o, .barrier_dest_r_o
    , .my_x_i, .my_y_i, .pod_x_i, .pod_y_i
  );

  // ------------------------------------------------------------ the unit and its endpoint
  logic in_v, in_we, in_yumi;
  logic [addr_width_p-1:0] in_addr;
  logic [data_width_p-1:0] in_data;
  logic ret_v;
  logic [data_width_p-1:0] ret_data;
  bsg_manycore_packet_s mem_pkt;
  logic mem_v, mem_ready;
  logic [2:0] mem_op;
  logic [31:0] mem_addr, mem_wdata;
  logic got_v;
  logic [data_width_p-1:0] got_data;
  logic unit_v_o, unit_ready_o;
  logic [31:0] unit_data_o;

  bsg_manycore_endpoint_standard #(
    .x_cord_width_p(x_cord_width_p), .y_cord_width_p(y_cord_width_p)
    , .fifo_els_p(2), .data_width_p(data_width_p), .addr_width_p(addr_width_p)
    , .icache_block_size_in_words_p(icache_block_size_in_words_p)
    , .rev_fifo_els_p(core_els_lp)
  ) uep (
    .clk_i, .reset_i
    , .link_sif_i(u_li), .link_sif_o(u_lo)
    , .in_v_o(in_v), .in_data_o(in_data), .in_mask_o(), .in_addr_o(in_addr), .in_we_o(in_we)
    , .in_load_info_o(), .in_src_x_cord_o(), .in_src_y_cord_o(), .in_yumi_i(in_yumi)
    , .returning_data_i(ret_data), .returning_v_i(ret_v)
    , .out_v_i(mem_v), .out_packet_i(mem_pkt), .out_credit_or_ready_o(mem_ready)
    , .returned_data_r_o(got_data), .returned_reg_id_r_o(), .returned_v_r_o(got_v)
    , .returned_pkt_type_r_o(), .returned_yumi_i(got_v), .returned_fifo_full_o()
    , .returned_credit_v_r_o(), .returned_credit_reg_id_r_o(), .out_credits_used_o()
    , .global_x_i(me_x), .global_y_i(me_y)
  );

  koibl_sched_c #(.tiles_p(16)) unit (
    .clk_i, .reset_i
    , .v_i(in_v), .w_i(in_we), .addr_i(in_addr[7:0]), .data_i(in_data), .ready_o(unit_ready_o)
    , .v_o(unit_v_o), .data_o(unit_data_o), .yumi_i(unit_v_o)
    , .mem_v_o(mem_v), .mem_op_o(mem_op), .mem_addr_o(mem_addr), .mem_data_o(mem_wdata)
    , .mem_ready_i(mem_ready), .mem_v_i(got_v), .mem_data_i(got_data)
  );
  assign in_yumi = in_v & unit_ready_o;
  assign ret_v = unit_v_o;
  assign ret_data = unit_data_o;

  // the unit's word addresses are DRAM EVAs >> 2
  logic [x_cord_width_p-1:0] mem_x;
  logic [y_cord_width_p-1:0] mem_y;
  logic [addr_width_p-1:0] mem_epa;
  bsg_manycore_eva_to_npa #(
    .data_width_p(data_width_p), .addr_width_p(addr_width_p)
    , .x_cord_width_p(x_cord_width_p), .y_cord_width_p(y_cord_width_p)
    , .pod_x_cord_width_p(pod_x_cord_width_p), .pod_y_cord_width_p(pod_y_cord_width_p)
    , .num_tiles_x_p(num_tiles_x_p), .num_tiles_y_p(num_tiles_y_p)
    , .vcache_block_size_in_words_p(vcache_block_size_in_words_p)
    , .vcache_size_p(vcache_size_p), .vcache_sets_p(vcache_sets_p), .ipoly_hashing_p(ipoly_hashing_p)
  ) e2n (
    .eva_i({mem_addr[29:0], 2'b00}), .tgo_x_i('0), .tgo_y_i('0), .pod_x_i, .pod_y_i
    , .x_cord_o(mem_x), .y_cord_o(mem_y), .epa_o(mem_epa), .is_invalid_addr_o()
  );
  always_comb begin
    mem_pkt = '0;
    mem_pkt.addr = mem_epa;
    unique case (mem_op)
      3'd0: mem_pkt.op_v2 = e_remote_load;
      3'd1: mem_pkt.op_v2 = e_remote_sw;
      3'd2: mem_pkt.op_v2 = e_remote_amoor;
      3'd3: mem_pkt.op_v2 = e_remote_amoand;
      default: mem_pkt.op_v2 = e_remote_amoadd;
    endcase
    mem_pkt.reg_id = tag_lp;
    if (mem_op == 3'd0) mem_pkt.payload = '0;                // a word load, int_wb
    else mem_pkt.payload = mem_wdata;
    mem_pkt.src_x_cord = me_x;
    mem_pkt.src_y_cord = me_y;
    mem_pkt.x_cord = mem_x;
    mem_pkt.y_cord = mem_y;
  end

  // ------------------------------------------------------------ the switch's input FIFOs
  // C's requests and responses: credit FIFOs, as a vanilla router's P port
  logic cf_v, cf_yumi, cr_v, cr_yumi, uf_v, uf_yumi, ur_v, ur_yumi, rf_v, rf_yumi, rr_v, rr_yumi;
  bsg_manycore_packet_s cf_d, uf_d, rf_d;
  bsg_manycore_return_packet_s cr_d, ur_d, rr_d;
  logic cf_ready, cr_ready, uf_ready, ur_ready, rf_ready, rr_ready;

  koibl_tile_bypass_fifo #(.width_p(pkt_w_lp), .els_p(core_els_lp)) cf_fifo (
    .clk_i, .reset_i, .v_i(c_lo.fwd.v), .data_i(c_lo.fwd.data), .ready_param_o(cf_ready)
    , .v_o(cf_v), .data_o(cf_d), .yumi_i(cf_yumi));
  koibl_tile_bypass_fifo #(.width_p(ret_w_lp), .els_p(core_els_lp)) cr_fifo (
    .clk_i, .reset_i, .v_i(c_lo.rev.v), .data_i(c_lo.rev.data), .ready_param_o(cr_ready)
    , .v_o(cr_v), .data_o(cr_d), .yumi_i(cr_yumi));
  // U: its requests by valid/ready (use_credits_for_local_fifo_p = 0), its responses by credits
  koibl_tile_bypass_fifo #(.width_p(pkt_w_lp), .els_p(2)) uf_fifo (
    .clk_i, .reset_i, .v_i(u_lo.fwd.v), .data_i(u_lo.fwd.data), .ready_param_o(uf_ready)
    , .v_o(uf_v), .data_o(uf_d), .yumi_i(uf_yumi));
  koibl_tile_bypass_fifo #(.width_p(ret_w_lp), .els_p(core_els_lp)) ur_fifo (
    .clk_i, .reset_i, .v_i(u_lo.rev.v), .data_i(u_lo.rev.data), .ready_param_o(ur_ready)
    , .v_o(ur_v), .data_o(ur_d), .yumi_i(ur_yumi));
  // R: valid/ready both ways
  koibl_tile_bypass_fifo #(.width_p(pkt_w_lp), .els_p(2)) rf_fifo (
    .clk_i, .reset_i, .v_i(r_li.fwd.v), .data_i(r_li.fwd.data), .ready_param_o(rf_ready)
    , .v_o(rf_v), .data_o(rf_d), .yumi_i(rf_yumi));
  koibl_tile_bypass_fifo #(.width_p(ret_w_lp), .els_p(2)) rr_fifo (
    .clk_i, .reset_i, .v_i(r_li.rev.v), .data_i(r_li.rev.data), .ready_param_o(rr_ready)
    , .v_o(rr_v), .data_o(rr_d), .yumi_i(rr_yumi));

  // credits back to C and to U's response side: a cycle after each dequeue
  logic cf_cr_r, cr_cr_r, ur_cr_r;
  always_ff @(posedge clk_i) begin
    if (reset_i) begin cf_cr_r <= 1'b0; cr_cr_r <= 1'b0; ur_cr_r <= 1'b0; end
    else begin cf_cr_r <= cf_yumi; cr_cr_r <= cr_yumi; ur_cr_r <= ur_yumi; end
  end

  // ------------------------------------------------------------ routing
  function automatic logic in_window(input logic [addr_width_p-1:0] a);
    return a[addr_width_p-1:8] == (addr_width_p-8)'('h20);
  endfunction
  function automatic logic expects_int_wb(input bsg_manycore_packet_s p);
    return (p.op_v2 == e_remote_load && !p.payload.load_info_s.load_info.float_wb
            && !p.payload.load_info_s.load_info.icache_fetch)
        || p.op_v2 inside {e_remote_amoswap, e_remote_amoadd, e_remote_amoxor, e_remote_amoand,
                           e_remote_amoor, e_remote_amomin, e_remote_amomax, e_remote_amominu, e_remote_amomaxu};
  endfunction

  wire cf_to_u = (cf_d.x_cord == me_x) && (cf_d.y_cord == me_y) && in_window(cf_d.addr);   // the core to its own unit
  wire cf_tag = expects_int_wb(cf_d) && (cf_d.reg_id == tag_lp);
  wire rf_to_u = in_window(rf_d.addr);
  wire ur_to_c = (ur_d.x_cord == me_x) && (ur_d.y_cord == me_y);
  wire rr_tag = (rr_d.pkt_type == e_return_int_wb) && (rr_d.reg_id == tag_lp);

  logic [1:0] unit_out_r;                       // the unit's tagged requests out (0 or 1)
  logic [7:0] core_tag_r;                       // the core's
  wire rr_to_u = rr_tag && (unit_out_r != 0);

  // round-robin bits, one per two-source sink
  logic rr_rf_r, rr_rr_r, rr_cin_r, rr_uin_r;

  // R fwd out: cf (not to its unit; tagged ones wait for the unit) or uf (waits for the core's tagged ones)
  wire want_cf_r = cf_v & ~cf_to_u & ~(cf_tag & (unit_out_r != 0));
  wire want_uf_r = uf_v & (core_tag_r == 0);
  wire pick_uf_r = want_uf_r & (~want_cf_r | rr_rf_r);
  assign r_lo.fwd.v = want_cf_r | want_uf_r;
  assign r_lo.fwd.data = pick_uf_r ? uf_d : cf_d;
  wire r_fwd_go = r_lo.fwd.v & r_li.fwd.ready_and_rev;
  wire cf_out_go = r_fwd_go & ~pick_uf_r;
  wire uf_out_go = r_fwd_go & pick_uf_r;

  // R rev out: cr, or ur not for this core
  wire want_cr_r = cr_v;
  wire want_ur_r = ur_v & ~ur_to_c;
  wire pick_ur_r = want_ur_r & (~want_cr_r | rr_rr_r);
  assign r_lo.rev.v = want_cr_r | want_ur_r;
  assign r_lo.rev.data = pick_ur_r ? ur_d : cr_d;
  wire r_rev_go = r_lo.rev.v & r_li.rev.ready_and_rev;

  // C fwd in: rf not for the unit
  assign c_li.fwd.v = rf_v & ~rf_to_u;
  assign c_li.fwd.data = rf_d;
  wire c_fwd_in_go = c_li.fwd.v & c_lo.fwd.ready_and_rev;

  // C rev in (the core always takes it): rr not for the unit, or ur for this core
  wire want_rr_c = rr_v & ~rr_to_u;
  wire want_ur_c = ur_v & ur_to_c;
  wire pick_ur_c = want_ur_c & (~want_rr_c | rr_cin_r);
  assign c_li.rev.v = want_rr_c | want_ur_c;
  assign c_li.rev.data = pick_ur_c ? ur_d : rr_d;
  wire c_rev_in_go = c_li.rev.v;                // ready is always 1
  // credits to C: one a cycle after each dequeue of its FIFOs
  assign c_li.fwd.ready_and_rev = cf_cr_r;
  assign c_li.rev.ready_and_rev = cr_cr_r;

  // U fwd in: rf for the unit, or cf to its own unit
  wire want_rf_u = rf_v & rf_to_u;
  wire want_cf_u = cf_v & cf_to_u;
  wire pick_cf_u = want_cf_u & (~want_rf_u | rr_uin_r);
  assign u_li.fwd.v = want_rf_u | want_cf_u;
  assign u_li.fwd.data = pick_cf_u ? cf_d : rf_d;
  wire u_fwd_in_go = u_li.fwd.v & u_lo.fwd.ready_and_rev;

  // U rev in: rr for the unit (it always takes it)
  assign u_li.rev.v = rr_v & rr_to_u;
  assign u_li.rev.data = rr_d;
  // U's requests by ready, its responses by credits
  assign u_li.fwd.ready_and_rev = uf_ready;
  assign u_li.rev.ready_and_rev = ur_cr_r;

  // R: our readiness to take its requests and responses
  assign r_lo.fwd.ready_and_rev = rf_ready;
  assign r_lo.rev.ready_and_rev = rr_ready;

  // dequeues
  assign cf_yumi = cf_out_go | (u_fwd_in_go & pick_cf_u);
  assign uf_yumi = uf_out_go;
  assign cr_yumi = r_rev_go & ~pick_ur_r;
  assign ur_yumi = (r_rev_go & pick_ur_r) | (c_rev_in_go & pick_ur_c);
  assign rf_yumi = c_fwd_in_go | (u_fwd_in_go & ~pick_cf_u);
  assign rr_yumi = (c_rev_in_go & ~pick_ur_c) | (u_li.rev.v);

  always_ff @(posedge clk_i) begin
    if (reset_i) begin
      unit_out_r <= '0; core_tag_r <= '0;
      rr_rf_r <= 1'b0; rr_rr_r <= 1'b0; rr_cin_r <= 1'b0; rr_uin_r <= 1'b0;
    end
    else begin
      unit_out_r <= unit_out_r + (uf_out_go ? 2'd1 : 2'd0) - (u_li.rev.v ? 2'd1 : 2'd0);
      core_tag_r <= core_tag_r + ((cf_out_go & cf_tag) ? 8'd1 : 8'd0)
                  - ((c_rev_in_go & ~pick_ur_c & rr_tag) ? 8'd1 : 8'd0);
      if (r_fwd_go) rr_rf_r <= ~pick_uf_r;
      if (r_rev_go) rr_rr_r <= ~pick_ur_r;
      if (c_rev_in_go) rr_cin_r <= ~pick_ur_c;
      if (u_fwd_in_go) rr_uin_r <= ~pick_cf_u;
    end
  end

  // synopsys translate_off
  always_ff @(negedge clk_i) begin
    if (!reset_i) begin
      assert (unit_out_r <= 2'd1) else $error("[koibl_tile] the unit has two requests out");
      assert (!(unit_out_r != 0 && core_tag_r != 0)) else $error("[koibl_tile] the core and the unit both expect a reg_id 31 response");
      if (c_lo.fwd.v) assert (cf_ready) else $error("[koibl_tile] the core sent a request with no credit");
      if (c_lo.rev.v) assert (cr_ready) else $error("[koibl_tile] the core sent a response with no credit");
      if (u_lo.rev.v) assert (ur_ready) else $error("[koibl_tile] the unit's endpoint sent a response with no credit");
    end
  end
  // synopsys translate_on

endmodule

`BSG_ABSTRACT_MODULE(koibl_tile)
