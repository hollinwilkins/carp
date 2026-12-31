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
// Work stealing: this unit lends a step of one of its contexts to another
// tile; the context stays here (counters, PC, registers, ring).
//   - A context is lendable at a wait that says so (its state is in memory,
//     not in registers), once this tile's own requests have all been
//     answered since (settled: the thief's writes can't overtake its own).
//   - A steal is a load from another tile. The answer is a context that is
//     lendable, ready at its thresholds, not lent, and whose tile rectangle
//     holds the sender (from the packet's own source coordinates); the same
//     cycle marks it lent. A lent context is not picked and not lent again.
//   - The thief runs the step, waits for its own requests to be answered,
//     then gives the context back with a store. The step may have ended at
//     another wait than the one it began at: then the store brings that
//     wait's masks, and the context can be lent again at once, without a
//     turn on its own tile.
// This tile takes the lowest ready context, a thief gets the highest.
//
// An idle wait is for the context that steals: it is ready only when no other
// context has been for a number of cycles.
//
// Counters change through one read-modify-write port a cycle: the core's own
// operation when its instruction issues, else one from the network.
module koibl_ctx_unit
  #(parameter ctxs_p = 8
    , parameter lanes_p = 8
    , parameter cnt_width_p = 16
    , parameter pc_width_p = 22
    , parameter x_width_p = 1      // a tile's coordinates in its cell
    , parameter y_width_p = 1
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
    , input [31:0] sw_arg_i            // any | all << 8 | lend << 16 | idle << 17 |
                                       //   the idle wait's cycles / 4 << 18
    , input [pc_width_p-1:0] sw_pc_i   // where the running context goes on
    , output logic sw_v_o
    , output logic sw_redirect_o
    , output logic [pc_width_p-1:0] sw_pc_o
    , input sw_yumi_i
    , output logic [lg_ctxs_lp-1:0] ctx_o   // the running context (its bank)
    , input settled_i          // the core has no request out (as a fence waits for)

    // from the network: add n to a lane (and close it), or read it; with
    // net_sched_i, a load steals and a store gives context net_id_i back
    // (net_n_i[0]: and only this tile runs its next step). With net_id_i[3]
    // net_n_i is its new any | all << 8, and net_close_i says "only this tile"
    , input net_v_i
    , input net_w_i
    , input net_sched_i
    , input net_src_v_i                     // the sender is a tile of this cell, and which
    , input [x_width_p-1:0] net_src_x_i
    , input [y_width_p-1:0] net_src_y_i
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
    , sel_ctx_lp   = 4'd3     // read running | alive << 16 | lent << 24
    , sel_spawn_lp = 4'd4     // write pc (bytes) | context << 24
    , sel_ladd_lp  = 4'd5     // write n | id << 16 | close << 31: a lane of this tile
    , sel_cycle_lp = 4'd6     // read: cycles
    , sel_idle_lp  = 4'd7     // read: cycles a wait found nothing ready
    , sel_sw_lp    = 4'd8     // read: switches
    , sel_share_lp = 4'd9;    // write x0 | y0 << 6 | x1 << 12 | y1 << 18 | context << 24 |
                              //   on << 31: the tiles that may steal from it (both ends in)

  logic [lg_ctxs_lp-1:0] cur_r;
  logic [ctxs_p-1:0] alive_r, fresh_r;
  logic [ctxs_p-1:0][lanes_p-1:0] any_r, all_r;
  logic [ctxs_p-1:0][lanes_p-1:0] lvl_r, some_r, closed_r, input_r;
  logic [ctxs_p-1:0] lend_r, idler_r, settled_r, lent_r, share_r;
  logic [ctxs_p-1:0][x_width_p-1:0] x0_r, x1_r;
  logic [ctxs_p-1:0][y_width_p-1:0] y0_r, y1_r;
  logic [31:0] cycle_r, idle_r, switches_r;
  wire [2*lanes_p-1:0] sw_mask_i = sw_arg_i[0+:2*lanes_p];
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
  wire op_v = core_op | (net_v_i & net_w_i & ~net_sched_i);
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
  logic grant_v;
  logic [lg_ctxs_lp-1:0] grant_c;
  assign net_data_o = net_sched_i
    ? {grant_v, {(31-lg_ctxs_lp){1'b0}}, grant_c}
    : {closed_r[op_c][op_l], {(31-cnt_width_p){1'b0}}, op_old};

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
  logic [ctxs_p-1:0] full, part, fresh, idler, spare;
  for (genvar c = 0; c < ctxs_p; c++) begin: rdy
    wire me = (cur_r == lg_ctxs_lp'(c));
    wire here = alive_r[c] & ~lent_r[c] & ~(me & sw_exit_i);
    wire can = here & ~(me ? sw_arg_i[17] : idler_r[c]);
    wire [lanes_p-1:0] any = me ? sw_mask_i[0+:lanes_p] : any_r[c];
    wire [lanes_p-1:0] all = me ? sw_mask_i[lanes_p+:lanes_p] : all_r[c];
    assign full[c] = can & ((any == '0) | (|(any & lvl_r[c]))) & ((all & ~lvl_r[c]) == '0);
    assign part[c] = can & ((any == '0) | (|(any & some_r[c]))) & ((all & ~some_r[c]) == '0);
    assign fresh[c] = fresh_r[c] & ~(me & is_yield);
    assign idler[c] = here & (me ? sw_arg_i[17] : idler_r[c]);
    assign spare[c] = full[c] & ~me & lend_r[c] & settled_r[c] & share_r[c]
      & (net_src_x_i >= x0_r[c]) & (net_src_x_i <= x1_r[c])
      & (net_src_y_i >= y0_r[c]) & (net_src_y_i <= y1_r[c]);
  end

  // the steal: not in a cycle where the core is about to pick
  always_comb begin
    grant_c = '0;
    for (int c = 0; c < ctxs_p; c++) if (spare[c]) grant_c = lg_ctxs_lp'(c);
  end
  assign grant_v = (|spare) & net_src_v_i & ~sw_req_i;
  wire do_grant = net_yumi_o & net_sched_i & ~net_w_i & grant_v;
  wire do_back = net_yumi_o & net_sched_i & net_w_i;
  wire [lg_ctxs_lp-1:0] back_c = net_id_i[0+:lg_ctxs_lp];
  wire back_wait = net_id_i[lg_ctxs_lp];

  // the idle wait
  logic [9:0] quiet_r;           // cycles nobody else was ready
  logic [7:0] delay_r;
  wire idler_v = (|idler) & (quiet_r[2+:8] >= (sw_arg_i[17] & ~sw_exit_i ? sw_arg_i[18+:8] : delay_r));
  wire [ctxs_p-1:0] first = full & fresh, second = part & fresh;
  wire stale = ~(|first) & ~(|second);
  wire [ctxs_p-1:0] work = (|first) ? first : ((|second) ? second : full);
  wire [ctxs_p-1:0] from = (|work) ? work : (idler_v ? idler : '0);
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
      lend_r <= '0;  idler_r <= '0;  delay_r <= '0;
    end
    else if (sw_yumi_i) begin
      cur_r <= pick;
      lend_r[cur_r] <= sw_arg_i[16];
      idler_r[cur_r] <= sw_arg_i[17];
      if (sw_arg_i[17]) delay_r <= sw_arg_i[18+:8];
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
      lend_r[spawn_c] <= 1'b0;
      idler_r[spawn_c] <= 1'b0;
    end
    if (do_back & ~reset_i) begin
      if (back_wait ? net_close_i : net_n_i[0]) lend_r[back_c] <= 1'b0;
      if (back_wait) begin
        any_r[back_c] <= net_n_i[0+:lanes_p];
        all_r[back_c] <= net_n_i[lanes_p+:lanes_p];
      end
    end
  end

  // lent, settled, and the tile rectangles
  wire do_share = csr_w_i & (csr_sel_i == sel_share_lp);
  wire [lg_ctxs_lp-1:0] share_c = csr_data_i[24+:lg_ctxs_lp];
  always_ff @(posedge clk_i) begin
    if (reset_i) begin
      lent_r <= '0;  settled_r <= '0;  share_r <= '0;  quiet_r <= '0;
    end
    else begin
      if (do_grant) lent_r[grant_c] <= 1'b1;
      if (do_back) lent_r[back_c] <= 1'b0;
      if (settled_i) settled_r <= '1;
      else if (sw_yumi_i) settled_r[cur_r] <= 1'b0;
      if (do_share) share_r[share_c] <= csr_data_i[31];
      if (sw_yumi_i) quiet_r <= '0;
      else if (sw_req_i & ~(|work) & ~(&quiet_r)) quiet_r <= quiet_r + 1'b1;
    end
  end
  always_ff @(posedge clk_i) begin
    if (do_share) begin
      x0_r[share_c] <= csr_data_i[0+:x_width_p];
      y0_r[share_c] <= csr_data_i[6+:y_width_p];
      x1_r[share_c] <= csr_data_i[12+:x_width_p];
      y1_r[share_c] <= csr_data_i[18+:y_width_p];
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
      sel_ctx_lp:   csr_data_o = {8'(lent_r), 8'(alive_r), 16'(cur_r)};
      sel_cycle_lp: csr_data_o = cycle_r;
      sel_idle_lp:  csr_data_o = idle_r;
      sel_sw_lp:    csr_data_o = switches_r;
      default:      csr_data_o = '0;
    endcase
  end
endmodule
