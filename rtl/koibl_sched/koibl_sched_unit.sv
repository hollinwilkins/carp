// koibl's scheduler unit, design B (docs/planning/milestone15.md §3.2, §4;
// the fallback to design C, §4.0): the ready bits of the stages pinned to
// one tile, in the unit's own registers, beside that tile's core. H1: the unit
// alone, with a plain request and reply interface; H2 puts it behind a
// bsg_manycore_endpoint in the tile's hetero socket.
//
// One request a cycle, each answered by one reply, in order: a load's data,
// or 0 for a store. A request is accepted when the reply register is free,
// or is being taken (yumi_i) in the same cycle.
//
// Word addresses (the C model, koibl_hw_op in koibl/koibl.h, is the
// reference and uses the same):
//   0   TAKE (load)      the lowest set ready bit j, cleared; -1 when none
//                        is set; -2 once every stage has finished (done == n)
//   1   RELEASE (store)  j | rerun << 16 | done << 17: rerun sets bit j (j < n)
//                        again; done counts one more finished stage
//   2   WAKE (store)     lo | hi << 16: sets bits lo..hi (none when lo > hi)
//   3   SETUP (store)    n: n stages, every bit set, done 0, counters 0
//   4-7 STAT (load)      takes, empty takes, wakes, reruns
//   8   DONE (load)      stages finished
//   9   N (load)         stages
//   32+w WAKE_BITS (store) bits 32w..32w+31 |= data
//   64+w READY (load)    bits 32w..32w+31
// Bits at or above n are never set. Other addresses: loads read 0, stores
// do nothing.
module koibl_sched_unit
  #(parameter int stages_p = 64        // a multiple of 32, at most 512
    , localparam int words_lp = stages_p / 32
    , localparam int idx_width_lp = $clog2(stages_p)
    )
  (input                clk_i
   , input              reset_i

   , input              v_i
   , input              w_i            // 1: a store
   , input [7:0]        addr_i         // word address
   , input [31:0]       data_i
   , output logic       ready_o

   , output logic       v_o
   , output logic [31:0] data_o
   , input              yumi_i
   );

  localparam logic [7:0] a_take_lp = 8'd0, a_release_lp = 8'd1, a_wake_lp = 8'd2, a_setup_lp = 8'd3,
                         a_stat_lp = 8'd4, a_done_lp = 8'd8, a_n_lp = 8'd9,
                         a_wake_bits_lp = 8'd32, a_ready_lp = 8'd64;

  logic [stages_p-1:0] ready_r, ready_n;
  logic [15:0]         n_r, n_n, done_r, done_n;
  logic [31:0]         stat_r [4];
  logic [31:0]         stat_n [4];
  logic                v_r;
  logic [31:0]         data_r, data_n;

  assign ready_o = ~v_r | yumi_i;
  wire go = v_i & ready_o;

  // the stages that exist (below n)
  logic [stages_p-1:0] valid_mask;
  always_comb
    for (int i = 0; i < stages_p; i++)
      valid_mask[i] = (i < n_r);

  // the lowest set ready bit
  logic                any_ready;
  logic [idx_width_lp-1:0] low;
  always_comb begin
    any_ready = 1'b0;
    low = '0;
    for (int i = stages_p - 1; i >= 0; i--)
      if (ready_r[i]) begin
        any_ready = 1'b1;
        low = idx_width_lp'(i);
      end
  end

  // a wake's range
  wire [15:0] lo = data_i[15:0], hi = data_i[31:16];
  logic [stages_p-1:0] range_mask;
  always_comb
    for (int i = 0; i < stages_p; i++)
      range_mask[i] = (i >= lo) && (i <= hi);

  always_comb begin
    ready_n = ready_r;
    n_n = n_r;
    done_n = done_r;
    for (int k = 0; k < 4; k++) stat_n[k] = stat_r[k];
    data_n = 32'd0;
    if (go) begin
      if (!w_i) begin
        if (addr_i == a_take_lp) begin
          if (done_r == n_r) data_n = 32'hffff_fffe;               // -2: all finished
          else if (any_ready) begin
            data_n = 32'(low);
            ready_n[low] = 1'b0;
            stat_n[0] = stat_r[0] + 32'd1;
          end else begin
            data_n = 32'hffff_ffff;                                 // -1: none ready
            stat_n[1] = stat_r[1] + 32'd1;
          end
        end
        else if (addr_i >= a_stat_lp && addr_i < a_stat_lp + 8'd4) data_n = stat_r[addr_i[1:0]];
        else if (addr_i >= a_ready_lp && addr_i < a_ready_lp + 8'(words_lp))
          data_n = ready_r[(addr_i - a_ready_lp) * 32 +: 32];
        else if (addr_i == a_done_lp) data_n = 32'(done_r);
        else if (addr_i == a_n_lp) data_n = 32'(n_r);
      end
      else begin
        if (addr_i == a_release_lp) begin
          if (data_i[16] && data_i[15:0] < n_r) begin
            ready_n[data_i[idx_width_lp-1:0]] = 1'b1;
            stat_n[3] = stat_r[3] + 32'd1;
          end
          if (data_i[17]) done_n = done_r + 16'd1;
        end
        else if (addr_i == a_wake_lp) begin
          ready_n = ready_r | range_mask;
          stat_n[2] = stat_r[2] + 32'd1;
        end
        else if (addr_i == a_setup_lp) begin
          n_n = (data_i[15:0] > 16'(stages_p)) ? 16'(stages_p) : data_i[15:0];
          done_n = 16'd0;
          for (int k = 0; k < 4; k++) stat_n[k] = 32'd0;
          for (int i = 0; i < stages_p; i++) ready_n[i] = (i < n_n);
        end
        else if (addr_i >= a_wake_bits_lp && addr_i < a_wake_bits_lp + 8'(words_lp)) begin
          ready_n[(addr_i - a_wake_bits_lp) * 32 +: 32] = ready_r[(addr_i - a_wake_bits_lp) * 32 +: 32] | data_i;
          stat_n[2] = stat_r[2] + 32'd1;
        end
      end
      if (!(w_i && addr_i == a_setup_lp)) ready_n = ready_n & valid_mask;   // never a bit at or above n
    end
  end

  always_ff @(posedge clk_i) begin
    if (reset_i) begin
      ready_r <= '0;
      n_r <= '0;
      done_r <= '0;
      for (int k = 0; k < 4; k++) stat_r[k] <= '0;
      v_r <= 1'b0;
      data_r <= '0;
    end
    else begin
      ready_r <= ready_n;
      n_r <= n_n;
      done_r <= done_n;
      for (int k = 0; k < 4; k++) stat_r[k] <= stat_n[k];
      if (go) begin
        v_r <= 1'b1;
        data_r <= data_n;
      end
      else if (yumi_i) v_r <= 1'b0;
    end
  end

  assign v_o = v_r;
  assign data_o = data_r;

endmodule
