// A register file with a bank for each context, in block RAM: one copy for
// each read port. Same behaviour as regfile_synth with {bank, register} as
// the address: an address is taken when r_v_i, its data is out the next
// cycle and stays, following any write to it, until the next r_v_i.
module koibl_ctx_regfile
  #(parameter width_p = 32
    , parameter els_p = 32
    , parameter ctxs_p = 8
    , parameter num_rs_p = 2
    , parameter x0_tied_to_zero_p = 1
    , localparam addr_width_lp = $clog2(els_p)
    , localparam lg_ctxs_lp = $clog2(ctxs_p)
  )
  (
    input clk_i
    , input reset_i

    , input w_v_i
    , input [lg_ctxs_lp-1:0] w_ctx_i
    , input [addr_width_lp-1:0] w_addr_i
    , input [width_p-1:0] w_data_i

    , input [num_rs_p-1:0] r_v_i
    , input [lg_ctxs_lp-1:0] r_ctx_i
    , input [num_rs_p-1:0][addr_width_lp-1:0] r_addr_i
    , output logic [num_rs_p-1:0][width_p-1:0] r_data_o
  );
  localparam full_width_lp = lg_ctxs_lp + addr_width_lp;
  wire [full_width_lp-1:0] w_full = {w_ctx_i, w_addr_i};

  for (genvar i = 0; i < num_rs_p; i++) begin: port
    (* ram_style = "block" *) logic [width_p-1:0] mem [ctxs_p*els_p-1:0];
    logic [width_p-1:0] q_r;          // the RAM's output: holds without a read
    logic [full_width_lp-1:0] addr_r;
    logic over_r;                     // a write came at or after the read
    logic [width_p-1:0] over_data_r;
    wire [full_width_lp-1:0] r_full = {r_ctx_i, r_addr_i[i]};
    wire hit = w_v_i & (w_full == (r_v_i[i] ? r_full : addr_r));

    always_ff @(posedge clk_i) begin
      if (w_v_i) mem[w_full] <= w_data_i;
      if (r_v_i[i]) q_r <= mem[r_full];
    end
    always_ff @(posedge clk_i) begin
      if (reset_i) begin
        over_r <= 1'b0;
        addr_r <= '0;
      end
      else begin
        if (r_v_i[i]) addr_r <= r_full;
        if (hit) over_r <= 1'b1;
        else if (r_v_i[i]) over_r <= 1'b0;
      end
      if (hit) over_data_r <= w_data_i;
    end
    assign r_data_o[i] = ((x0_tied_to_zero_p != 0) & (addr_r[0+:addr_width_lp] == '0))
      ? '0 : (over_r ? over_data_r : q_r);
  end
endmodule
