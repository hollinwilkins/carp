// One tile's context unit (docs/research/r19-one-cycle-scheduling.md, design D):
// which hardware context runs next, decided every cycle from queue counters.
//
// A context is one resident stage: a register bank and a PC in the core. It
// owns lanes_p lanes. A lane is one end of one queue: a count (items ready
// on an input, free slots on an output), a threshold, and a level bit that
// is always (count >= threshold | closed). A waiting context names the lanes
// it needs, as an any-mask and an all-mask, and is ready exactly while
//     (any == 0 | any & level) & (all & ~level) == 0.
// Readiness is a function of the counters, not a bit somebody sets, so no
// wake-up can be lost.
//
// The pick is a priority encoder, lowest context first (number them
// downstream first), over the first of these that isn't empty:
//   1. contexts at their thresholds, a yielder (mask 0) once a round;
//   2. contexts with any input at all: a partial batch;
//   3. the yielders again: a new round.
// The running context takes part with the mask it is waiting with now, so it
// goes on without a switch if it is the best one.
//
// Nothing here changes until the wait issues (sw_yumi_i): it may be flushed.
//
// Counters change through one read-modify-write port a cycle: the core's own
// operation when its instruction issues, else one from the network.
module koibl_ctx_unit
  #(parameter ctxs_p = 8
    , parameter lanes_p = 8
    , parameter cnt_width_p = 16
    , parameter pc_width_p = 22
    , localparam lg_ctxs_lp = $clog2(ctxs_p)
    , localparam lg_lanes_lp = $clog2(lanes_p)
    , localparam id_width_lp = lg_ctxs_lp + lg_lanes_lp
    , localparam els_lp = ctxs_p * lanes_p
  )
  (
    input clk_i
    , input reset_i            // the core's reset (its freeze bit)
    , input net_reset_i        // the network's

    // CSR reads and writes from ID
    , input [3:0] csr_sel_i    // sel_* below
    , input [lg_lanes_lp-1:0] csr_lane_i
    , input csr_w_i            // it writes, and issues this cycle
    , input [31:0] csr_data_i
    , output logic [31:0] csr_data_o

    // a wait or an exit sits in ID with nothing outstanding; the core issues
    // it (sw_yumi_i) once sw_v_o, and jumps to sw_pc_o if sw_redirect_o
    , input sw_req_i
    , input sw_exit_i
    , input [2*lanes_p-1:0] sw_mask_i  // {all, any}
    , input [pc_width_p-1:0] sw_pc_i   // where the running context goes on
    , output logic sw_v_o
    , output logic sw_redirect_o
    , output logic [pc_width_p-1:0] sw_pc_o
    , input sw_yumi_i
    , output logic [lg_ctxs_lp-1:0] ctx_o   // the running context (its bank)

    // from the network: add n to a lane (and close it), or read it
    , input net_v_i
    , input net_w_i
    , input [id_width_lp-1:0] net_id_i      // {context, lane}
    , input [cnt_width_p-1:0] net_n_i
    , input net_close_i
    , output logic net_yumi_o
    , output logic [31:0] net_data_o        // same cycle, valid with net_yumi_o
  );

  // csr_sel_i
  localparam sel_lane_lp = 4'd1     // read {closed, 0, count}; write n: count -= n
    , sel_open_lp  = 4'd2     // write thr | input << 16 | keep << 17 | id << 24: a lane of
                              //   this tile; the threshold, and unless keep, count = 0, open
    , sel_ctx_lp   = 4'd3     // read running | alive << 16
    , sel_spawn_lp = 4'd4     // write pc (bytes) | context << 24
    , sel_ladd_lp  = 4'd5     // write n | id << 16 | close << 31: a lane of this tile
    , sel_cycle_lp = 4'd6     // read: cycles
    , sel_idle_lp  = 4'd7     // read: cycles a wait found nothing ready
    , sel_sw_lp    = 4'd8;    // read: switches

  logic [lg_ctxs_lp-1:0] cur_r;
  logic [ctxs_p-1:0] alive_r, fresh_r;
  logic [ctxs_p-1:0][lanes_p-1:0] any_r, all_r;
  logic [ctxs_p-1:0][lanes_p-1:0] lvl_r, some_r, closed_r, input_r;
  logic [31:0] cycle_r, idle_r, switches_r;
  assign ctx_o = cur_r;

  // ---- counters: one read-modify-write a cycle
  logic [cnt_width_p-1:0] cnt_mem [els_lp-1:0];
  logic [cnt_width_p-1:0] thr_mem [els_lp-1:0];
  wire [id_width_lp-1:0] csr_id = {cur_r, csr_lane_i};

  wire do_take = csr_w_i & (csr_sel_i == sel_lane_lp);
  wire do_open = csr_w_i & (csr_sel_i == sel_open_lp);
  wire do_ladd = csr_w_i & (csr_sel_i == sel_ladd_lp);
  wire core_op = do_take | do_open | do_ladd;
  assign net_yumi_o = net_v_i & ~core_op;

  wire op_keep = csr_data_i[17];
  wire op_v = core_op | (net_v_i & net_w_i);
  wire [id_width_lp-1:0] op_id = do_take ? csr_id
    : (do_open ? csr_data_i[24+:id_width_lp]
    : (do_ladd ? csr_data_i[16+:id_width_lp] : net_id_i));
  wire [lg_ctxs_lp-1:0] op_c = op_id[lg_lanes_lp+:lg_ctxs_lp];
  wire [lg_lanes_lp-1:0] op_l = op_id[0+:lg_lanes_lp];
  wire op_close = do_ladd ? csr_data_i[31] : (~core_op & net_close_i);
  wire [cnt_width_p-1:0] op_old = cnt_mem[op_id];
  wire [cnt_width_p-1:0] op_n = core_op ? csr_data_i[0+:cnt_width_p] : net_n_i;
  wire [cnt_width_p-1:0] op_thr = do_open ? op_n : thr_mem[op_id];
  wire [cnt_width_p-1:0] op_new = do_open ? (op_keep ? op_old : '0)
    : (do_take ? op_old - op_n : op_old + op_n);
  wire op_input = do_open ? csr_data_i[16] : input_r[op_c][op_l];
  wire op_closed = (do_open & ~op_keep) ? 1'b0 : (closed_r[op_c][op_l] | op_close);
  assign net_data_o = {closed_r[op_c][op_l], {(31-cnt_width_p){1'b0}}, op_old};

  always_ff @(posedge clk_i) begin
    if (op_v) cnt_mem[op_id] <= op_new;
    if (do_open) thr_mem[op_id] <= op_n;
  end
  always_ff @(posedge clk_i) begin
    if (net_reset_i) begin
      lvl_r <= '0;  some_r <= '0;  closed_r <= '0;  input_r <= '0;
    end
    else if (op_v) begin
      closed_r[op_c][op_l] <= op_closed;
      input_r[op_c][op_l] <= op_input;
      lvl_r[op_c][op_l] <= (op_new >= op_thr) | op_closed;
      // the weaker test: any item at all on an input
      some_r[op_c][op_l] <= (op_new >= op_thr) | op_closed | (op_input & (op_new != '0));
    end
  end

  // ---- readiness and the pick
  wire is_yield = (sw_mask_i == '0) & ~sw_exit_i;
  logic [ctxs_p-1:0] full, part, fresh;
  for (genvar c = 0; c < ctxs_p; c++) begin: rdy
    wire me = (cur_r == lg_ctxs_lp'(c));
    wire can = alive_r[c] & ~(me & sw_exit_i);
    wire [lanes_p-1:0] any = me ? sw_mask_i[0+:lanes_p] : any_r[c];
    wire [lanes_p-1:0] all = me ? sw_mask_i[lanes_p+:lanes_p] : all_r[c];
    assign full[c] = can & ((any == '0) | (|(any & lvl_r[c]))) & ((all & ~lvl_r[c]) == '0);
    assign part[c] = can & ((any == '0) | (|(any & some_r[c]))) & ((all & ~some_r[c]) == '0);
    assign fresh[c] = fresh_r[c] & ~(me & is_yield);
  end
  wire [ctxs_p-1:0] first = full & fresh, second = part & fresh;
  wire stale = ~(|first) & ~(|second);
  wire [ctxs_p-1:0] from = (|first) ? first : ((|second) ? second : full);
  logic [lg_ctxs_lp-1:0] pick;
  always_comb begin
    pick = '0;
    for (int c = ctxs_p - 1; c >= 0; c--) if (from[c]) pick = lg_ctxs_lp'(c);
  end

  logic [pc_width_p-1:0] pc_mem [ctxs_p-1:0];
  assign sw_v_o = |from;
  assign sw_redirect_o = (pick != cur_r);
  assign sw_pc_o = pc_mem[pick];

  wire do_spawn = csr_w_i & (csr_sel_i == sel_spawn_lp);
  wire [lg_ctxs_lp-1:0] spawn_c = csr_data_i[24+:lg_ctxs_lp];
  always_ff @(posedge clk_i) begin
    if (sw_yumi_i) pc_mem[cur_r] <= sw_pc_i;
    else if (do_spawn) pc_mem[spawn_c] <= csr_data_i[2+:pc_width_p];
  end

  always_ff @(posedge clk_i) begin
    if (reset_i) begin
      cur_r <= '0;
      alive_r <= ctxs_p'(1);          // context 0 starts at the reset PC
      fresh_r <= '1;
      any_r <= '0;  all_r <= '0;
    end
    else if (sw_yumi_i) begin
      cur_r <= pick;
      any_r[cur_r] <= sw_mask_i[0+:lanes_p];
      all_r[cur_r] <= sw_mask_i[lanes_p+:lanes_p];
      if (sw_exit_i) alive_r[cur_r] <= 1'b0;
      fresh_r <= stale ? '1 : fresh;
    end
    else if (do_spawn) begin
      alive_r[spawn_c] <= 1'b1;
      fresh_r[spawn_c] <= 1'b1;
      any_r[spawn_c] <= '0;
      all_r[spawn_c] <= '0;
    end
  end

  always_ff @(posedge clk_i) begin
    if (reset_i) begin
      cycle_r <= '0;  idle_r <= '0;  switches_r <= '0;
    end
    else begin
      cycle_r <= cycle_r + 1'b1;
      if (sw_req_i & ~sw_v_o) idle_r <= idle_r + 1'b1;
      if (sw_yumi_i & sw_redirect_o) switches_r <= switches_r + 1'b1;
    end
  end

  // ---- CSR reads
  wire [cnt_width_p-1:0] csr_cnt = cnt_mem[csr_id];
  always_comb begin
    unique case (csr_sel_i)
      sel_lane_lp:  csr_data_o = {closed_r[cur_r][csr_lane_i], {(31-cnt_width_p){1'b0}}, csr_cnt};
      sel_ctx_lp:   csr_data_o = {16'(alive_r), 16'(cur_r)};
      sel_cycle_lp: csr_data_o = cycle_r;
      sel_idle_lp:  csr_data_o = idle_r;
      sel_sw_lp:    csr_data_o = switches_r;
      default:      csr_data_o = '0;
    endcase
  end
endmodule
