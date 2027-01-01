module ram1p1rwbe_64x44(
  input  logic         CLK,
  input  logic         CEB,
  input  logic         WEB,
  input  logic [5:0]   A,
  input  logic [43:0]  D,
  input  logic [43:0]  BWEB,
  output logic [43:0]  Q
);
  logic [61:0] q_full;
  fakeram45_64x62 sram_tag (
    .clk       (CLK),
    .ce_in     (~CEB),
    .we_in     (~WEB),
    .addr_in   (A),
    .wd_in     ({18'b0, D}),
    .w_mask_in ({18'b0, ~BWEB}),
    .rd_out    (q_full)
  );
  assign Q = q_full[43:0];
endmodule
