// Generic behavioral 2048x64 two-port SRAM wrapper (CORE-V-WALLY, Apache-2.0)
module ram2p1r1wbe_2048x64(
  input  logic          CLKA, CLKB, CEBA, CEBB, WEBA, WEBB,
  input  logic [10:0]   AA, AB,
  input  logic [63:0]   DA, DB, BWEBA, BWEBB,
  output logic [63:0]   QA, QB
);
  logic [63:0] mem [2047:0];
  always_ff @(posedge CLKA) if (!CEBA) QA <= mem[AA];
  always_ff @(posedge CLKB) begin
    if (!CEBB && !WEBB)
      for (int i = 0; i < 64; i++) if (!BWEBB[i]) mem[AB][i] <= DB[i];
    if (!CEBB) QB <= mem[AB];
  end
endmodule
