// koibl's scheduler unit, design C (docs/planning/milestone15.md §4.0): a
// protocol engine beside a tile's core. It keeps no stage state: every
// stage's ready and running bits live in its home tile's words in memory,
// and the unit takes, releases and wakes with atomics on them, stealing from
// other tiles' words when its own are empty. The x86 runtime's
// KOIBL_CPU_HWSCHED=1 (hwc_take, hwc_release in koibl/koibl.h) runs the same
// protocol with real atomics.
//
// The tile port: one request at a time, answered by one reply (a load's
// data, 0 for a store) when the unit has finished it.
//   0  TAKE (load)       slot | home << 16 of a stage claimed and marked
//                        running; -1 when none; -2 once *DONE == N
//   1  RELEASE (store)   slot | home << 16 | rerun << 24 | done << 25
//   2  WAKE (store)      slot | home << 16
//   8  HOME_BASE         word address of tile 0's home words
//   9  STRIDE            words from one tile's home words to the next's
//   10 WORDS             ready words per tile (W); the running words follow them
//   11 ALLOW             word address of this tile's allow row:
//                        allow[v][w] at ALLOW + v * W + w
//   12 SUMMARY, 13 DONE  word addresses of the cell's summary and done count
//   14 N                 the cell's stage count
//   15 ME, 16 TILES      this tile, and the cell's tiles
//   (8-16 are stored at setup and read back by loads)
//   24-28 (load)         takes, steals, claims lost, give-backs, empty takes
//
// The memory port: one request outstanding. op: 0 load, 1 store, 2 amoor,
// 3 amoand, 4 amoadd; atomics answer with the old value.
//
// A take, as §4.0: home words, each word w: load ready, running and allow
// (word 0's allow row is kept after its first load, until the next
// configuration store: allow rows don't change during a run); candidates ready & ~running & allow, lowest first;
// claim with amoand(ready, ~bit) (lost if the bit was already clear); mark
// with amoor(running, bit), and if the running bit was set, give the ready
// bit back (amoor ready, amoor summary). Home empty: amoand(summary, ~me),
// look at home again (amoor(summary, me) when it holds candidates), then
// load the summary and steal from the tiles after me whose bit is set.
// A rerun release or a give-back sets the summary bit only for another
// tile's home. Only when that finds nothing is the done count loaded: -2 if every stage
// is done, else -1 (so a take that finds work costs no load of it).
module koibl_sched_c
  #(parameter int tiles_p = 16)        // the most tiles a cell can have
  (input                clk_i
   , input              reset_i

   , input              v_i
   , input              w_i
   , input [7:0]        addr_i
   , input [31:0]       data_i
   , output logic       ready_o

   , output logic       v_o
   , output logic [31:0] data_o
   , input              yumi_i

   , output logic       mem_v_o
   , output logic [2:0] mem_op_o
   , output logic [31:0] mem_addr_o
   , output logic [31:0] mem_data_o
   , input              mem_ready_i
   , input              mem_v_i
   , input [31:0]       mem_data_i
   );

  localparam int tw_lp = $clog2(tiles_p);
  localparam logic [2:0] op_load = 3'd0, op_or = 3'd2, op_and = 3'd3, op_add = 3'd4;

  typedef enum logic [4:0] {
    s_idle, s_reply,
    s_done_ld,                                   // take
    s_rd, s_run, s_allow, s_pick, s_claim, s_mark, s_gb_ready, s_gb_sum,
    s_sum_clr, s_sum_set, s_sum_ld,
    s_rel_ready, s_rel_sum, s_rel_run, s_rel_done, // release
    s_wake_ready, s_wake_sum                     // wake
  } state_e;

  state_e st_r;
  logic waiting_r;                               // the memory request went out; its response is due

  // configuration
  logic [31:0] base_r, allow_r, sum_addr_r, done_addr_r;
  logic [15:0] stride_r, words_r, n_r;
  logic [tw_lp-1:0] me_r;
  logic [tw_lp:0] tiles_r;
  logic [31:0] stat_r [5];

  // a take's or release's working registers
  logic [tw_lp-1:0] v_r;                         // the tile whose words are looked at
  logic [15:0] w_r;                              // the word
  logic [tw_lp:0] d_r;                           // steal distance (1..tiles-1)
  logic [1:0] phase_r;                           // 0 home, 1 home again, 2 steal
  logic set_back_r;                              // home again: summary bit already set back
  logic [31:0] rd_r, cand_r, sum_r;
  logic [15:0] slot_r;
  logic [tw_lp-1:0] h_r;
  logic fin_r;
  logic [31:0] reply_r;
  logic [31:0] allow_c [tiles_p];                // allow[v][0], once loaded
  logic [tiles_p-1:0] allow_cv;

  wire [31:0] mem_rdata = mem_data_i;

  // the lowest candidate
  logic [4:0] low;
  always_comb begin
    low = '0;
    for (int i = 31; i >= 0; i--) if (cand_r[i]) low = 5'(i);
  end
  wire [31:0] low_bit = 32'd1 << low;

  wire [31:0] word_addr = base_r + 32'(v_r) * 32'(stride_r) + 32'(w_r);    // ready[v][w]; running at + W
  wire [31:0] rel_word = base_r + 32'(h_r) * 32'(stride_r) + 32'(slot_r[15:5]);
  wire [31:0] rel_bit = 32'd1 << slot_r[4:0];

  // the memory request each state makes
  always_comb begin
    mem_v_o = 1'b0; mem_op_o = op_load; mem_addr_o = '0; mem_data_o = '0;
    if (!waiting_r)
      unique case (st_r)
        s_done_ld:   begin mem_v_o = 1'b1; mem_op_o = op_load; mem_addr_o = done_addr_r; end
        s_rd:        begin mem_v_o = 1'b1; mem_op_o = op_load; mem_addr_o = word_addr; end
        s_run:       begin mem_v_o = 1'b1; mem_op_o = op_load; mem_addr_o = word_addr + 32'(words_r); end
        s_allow:     begin mem_v_o = 1'b1; mem_op_o = op_load; mem_addr_o = allow_r + 32'(v_r) * 32'(words_r) + 32'(w_r); end
        s_claim:     begin mem_v_o = 1'b1; mem_op_o = op_and; mem_addr_o = word_addr; mem_data_o = ~low_bit; end
        s_mark:      begin mem_v_o = 1'b1; mem_op_o = op_or; mem_addr_o = word_addr + 32'(words_r); mem_data_o = low_bit; end
        s_gb_ready:  begin mem_v_o = 1'b1; mem_op_o = op_or; mem_addr_o = word_addr; mem_data_o = low_bit; end
        s_gb_sum:    begin mem_v_o = 1'b1; mem_op_o = op_or; mem_addr_o = sum_addr_r; mem_data_o = 32'd1 << v_r; end
        s_sum_clr:   begin mem_v_o = 1'b1; mem_op_o = op_and; mem_addr_o = sum_addr_r; mem_data_o = ~(32'd1 << me_r); end
        s_sum_set:   begin mem_v_o = 1'b1; mem_op_o = op_or; mem_addr_o = sum_addr_r; mem_data_o = 32'd1 << me_r; end
        s_sum_ld:    begin mem_v_o = 1'b1; mem_op_o = op_load; mem_addr_o = sum_addr_r; end
        s_rel_ready, s_wake_ready:
                     begin mem_v_o = 1'b1; mem_op_o = op_or; mem_addr_o = rel_word; mem_data_o = rel_bit; end
        s_rel_sum, s_wake_sum:
                     begin mem_v_o = 1'b1; mem_op_o = op_or; mem_addr_o = sum_addr_r; mem_data_o = 32'd1 << h_r; end
        s_rel_run:   begin mem_v_o = 1'b1; mem_op_o = op_and; mem_addr_o = rel_word + 32'(words_r); mem_data_o = ~rel_bit; end
        s_rel_done:  begin mem_v_o = 1'b1; mem_op_o = op_add; mem_addr_o = done_addr_r; mem_data_o = 32'd1; end
        default: ;
      endcase
  end

  assign ready_o = (st_r == s_idle);
  assign v_o = (st_r == s_reply);
  assign data_o = reply_r;

  // a load of the configuration or the counters
  function automatic logic [31:0] cfg_read(input logic [7:0] a);
    unique case (a)
      8'd8: return base_r;
      8'd9: return 32'(stride_r);
      8'd10: return 32'(words_r);
      8'd11: return allow_r;
      8'd12: return sum_addr_r;
      8'd13: return done_addr_r;
      8'd14: return 32'(n_r);
      8'd15: return 32'(me_r);
      8'd16: return 32'(tiles_r);
      8'd24, 8'd25, 8'd26, 8'd27, 8'd28: return stat_r[3'(a - 8'd24)];
      default: return 32'd0;
    endcase
  endfunction

  wire mem_go = mem_v_o & mem_ready_i;

  // the candidates of a word: ready and not running (r), and allowed (a)
  task automatic allowed(input logic [31:0] r, input logic [31:0] a);
    cand_r <= r & a;
    if (phase_r == 2'd1 && !set_back_r && (r & a) != 0) begin
      set_back_r <= 1'b1;
      st_r <= s_sum_set;                                  // home holds work again: the summary bit back
    end
    else st_r <= s_pick;
  endtask
  wire resp = waiting_r & mem_v_i;

  // after a victim's words are done: the next step of the take
  task automatic next_victim();
    if (phase_r == 2'd0) st_r <= s_sum_clr;
    else if (phase_r == 2'd1) st_r <= s_sum_ld;
    else if (d_r + 1'b1 >= tiles_r) st_r <= s_done_ld;  // nothing anywhere: done, or -1
    else begin
      d_r <= d_r + 1'b1;
      st_r <= s_pick;                                   // s_pick with cand 0 and w == words: picks the victim
      w_r <= words_r;
      cand_r <= '0;
    end
  endtask

  always_ff @(posedge clk_i) begin
    if (reset_i) begin
      st_r <= s_idle;
      waiting_r <= 1'b0;
      base_r <= '0; allow_r <= '0; sum_addr_r <= '0; done_addr_r <= '0;
      stride_r <= '0; words_r <= '0; n_r <= '0; me_r <= '0; tiles_r <= '0;
      for (int k = 0; k < 5; k++) stat_r[k] <= '0;
      reply_r <= '0;
      allow_cv <= '0;
    end
    else begin
      if (mem_go) waiting_r <= 1'b1;
      if (resp) waiting_r <= 1'b0;
      unique case (st_r)
        s_idle: if (v_i) begin
          reply_r <= 32'd0;
          if (!w_i) begin
            if (addr_i == 8'd0) begin                     // take: home first
              v_r <= me_r; w_r <= '0; phase_r <= 2'd0; d_r <= '0; set_back_r <= 1'b0;
              st_r <= (words_r == 16'd0) ? s_pick : s_rd;
              cand_r <= '0;
            end
            else begin reply_r <= cfg_read(addr_i); st_r <= s_reply; end
          end
          else begin
            if (addr_i >= 8'd8) allow_cv <= '0;          // a configuration store: the allow rows may move
            unique case (addr_i)
            8'd1: begin
              slot_r <= data_i[15:0]; h_r <= data_i[16 +: tw_lp]; fin_r <= data_i[25];
              st_r <= data_i[24] ? s_rel_ready : s_rel_run;
            end
            8'd2: begin slot_r <= data_i[15:0]; h_r <= data_i[16 +: tw_lp]; st_r <= s_wake_ready; end
            8'd8:  begin base_r <= data_i; st_r <= s_reply; end
            8'd9:  begin stride_r <= data_i[15:0]; st_r <= s_reply; end
            8'd10: begin words_r <= data_i[15:0]; st_r <= s_reply; end
            8'd11: begin allow_r <= data_i; st_r <= s_reply; end
            8'd12: begin sum_addr_r <= data_i; st_r <= s_reply; end
            8'd13: begin done_addr_r <= data_i; st_r <= s_reply; end
            8'd14: begin n_r <= data_i[15:0]; st_r <= s_reply; end
            8'd15: begin me_r <= data_i[tw_lp-1:0]; st_r <= s_reply; end
            8'd16: begin
              tiles_r <= data_i[tw_lp:0];
              for (int k = 0; k < 5; k++) stat_r[k] <= '0;
              st_r <= s_reply;
            end
            default: st_r <= s_reply;
            endcase
          end
        end

        s_reply: if (yumi_i) st_r <= s_idle;

        // ---------------------------------------------------------- take
        s_done_ld: if (resp) begin
          if (mem_rdata == 32'(n_r)) reply_r <= 32'hffff_fffe;
          else begin reply_r <= 32'hffff_ffff; stat_r[4] <= stat_r[4] + 32'd1; end
          st_r <= s_reply;
        end
        s_rd: if (resp) begin rd_r <= mem_rdata; st_r <= s_run; end
        s_run: if (resp) begin
          rd_r <= rd_r & ~mem_rdata;
          if (w_r == 16'd0 && allow_cv[v_r]) allowed(rd_r & ~mem_rdata, allow_c[v_r]);
          else st_r <= s_allow;
        end
        s_allow: if (resp) begin
          if (w_r == 16'd0) begin allow_c[v_r] <= mem_rdata; allow_cv[v_r] <= 1'b1; end
          allowed(rd_r, mem_rdata);
        end
        s_pick: begin
          if (cand_r != 0) st_r <= s_claim;
          else if (w_r + 16'd1 < words_r) begin w_r <= w_r + 16'd1; st_r <= s_rd; end
          else if (w_r < words_r) next_victim();               // this victim's last word
          else begin                                           // steal: victim me + d, if its summary bit is set
            v_r <= tw_lp'((32'(me_r) + 32'(d_r)) % 32'(tiles_r));
            if (sum_r[(32'(me_r) + 32'(d_r)) % 32'(tiles_r)] && words_r != 16'd0) begin w_r <= '0; st_r <= s_rd; end
            else next_victim();
          end
        end
        s_claim: if (resp) begin
          if ((mem_rdata & low_bit) != 0) st_r <= s_mark;
          else begin
            stat_r[2] <= stat_r[2] + 32'd1;
            cand_r <= cand_r & ~low_bit;
            st_r <= s_pick;
          end
        end
        s_mark: if (resp) begin
          if ((mem_rdata & low_bit) != 0) begin stat_r[3] <= stat_r[3] + 32'd1; st_r <= s_gb_ready; end
          else begin
            reply_r <= {8'd0, 8'(v_r), w_r[10:0], low};
            stat_r[0] <= stat_r[0] + 32'd1;
            if (v_r != me_r) stat_r[1] <= stat_r[1] + 32'd1;
            st_r <= s_reply;
          end
        end
        // at home, no summary bit: this tile looks at its home first on every
        // take, and may run the stage (it just took it)
        s_gb_ready: if (resp) begin
          if (v_r == me_r) begin cand_r <= cand_r & ~low_bit; st_r <= s_pick; end
          else st_r <= s_gb_sum;
        end
        s_gb_sum: if (resp) begin cand_r <= cand_r & ~low_bit; st_r <= s_pick; end
        s_sum_clr: if (resp) begin
          phase_r <= 2'd1; v_r <= me_r; w_r <= '0; cand_r <= '0;
          st_r <= (words_r == 16'd0) ? s_pick : s_rd;
        end
        s_sum_set: if (resp) st_r <= s_pick;
        s_sum_ld: if (resp) begin
          sum_r <= mem_rdata;
          phase_r <= 2'd2; d_r <= 1; w_r <= words_r; cand_r <= '0;
          if (tiles_r <= 1) st_r <= s_done_ld;
          else st_r <= s_pick;
        end

        // ---------------------------------------------------------- release, wake
        s_rel_ready: if (resp) st_r <= (h_r == me_r) ? s_rel_run : s_rel_sum;   // at home: no summary bit, as s_gb_ready
        s_rel_sum: if (resp) st_r <= s_rel_run;
        s_rel_run: if (resp) st_r <= fin_r ? s_rel_done : s_reply;
        s_rel_done: if (resp) st_r <= s_reply;
        s_wake_ready: if (resp) st_r <= s_wake_sum;
        s_wake_sum: if (resp) st_r <= s_reply;
        default: st_r <= s_idle;
      endcase
    end
  end

endmodule
