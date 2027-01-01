// 256 KB on-chip AHB SRAM built from open-source FakeRAM45 512x64 (4 KB) macros
module ram_ahb_256kb_sram (
  input  logic        clk,
  input  logic        ce,
  input  logic [14:0] addr,
  input  logic        we,
  input  logic [63:0] din,
  input  logic [7:0]  bwe,
  output logic [63:0] dout
);
  logic [5:0]  bank_sel, bank_sel_q;
  logic [8:0]  word_addr;
  logic [63:0] wmask_bits;
  logic [63:0] bank_q [63:0];

  assign bank_sel  = addr[14:9];
  assign word_addr = addr[8:0];

  // Expand 8-bit active-high byte write enable to 64-bit active-high bit write mask
  genvar b;
  generate
    for (b = 0; b < 8; b = b + 1) begin : gen_wmask
      assign wmask_bits[b*8 +: 8] = {8{bwe[b]}};
    end
  endgenerate

  // Register selected bank for synchronous read output muxing
  always_ff @(posedge clk) begin
    if (ce & ~we) bank_sel_q <= bank_sel;
  end

  genvar k;
  generate
    for (k = 0; k < 64; k = k + 1) begin : gen_bank
      logic bank_ce;
      assign bank_ce = ce & (bank_sel == k[5:0]);
      fakeram45_512x64 u_sram_4k (
        .clk       (clk),
        .ce_in     (bank_ce),
        .we_in     (we),
        .addr_in   (word_addr),
        .wd_in     (din),
        .w_mask_in (wmask_bits),
        .rd_out    (bank_q[k])
      );
    end
  endgenerate

  assign dout = bank_q[bank_sel_q];
endmodule
