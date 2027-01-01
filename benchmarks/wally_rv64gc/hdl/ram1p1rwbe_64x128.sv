module ram1p1rwbe_64x128(
  input  logic          CLK,
  input  logic          CEB,
  input  logic          WEB,
  input  logic [5:0]    A,
  input  logic [127:0]  D,
  input  logic [127:0]  BWEB,
  output logic [127:0]  Q
);
  fakeram45_64x64 sram_lo (
    .clk       (CLK),
    .ce_in     (~CEB),
    .we_in     (~WEB),
    .addr_in   (A),
    .wd_in     (D[63:0]),
    .w_mask_in (~BWEB[63:0]),
    .rd_out    (Q[63:0])
  );
  fakeram45_64x64 sram_hi (
    .clk       (CLK),
    .ce_in     (~CEB),
    .we_in     (~WEB),
    .addr_in   (A),
    .wd_in     (D[127:64]),
    .w_mask_in (~BWEB[127:64]),
    .rd_out    (Q[127:64])
  );
endmodule
