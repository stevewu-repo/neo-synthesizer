// Generic behavioral 1024x68 two-port SRAM wrapper (CORE-V-WALLY, Apache-2.0)
module ram2p1r1wbe_1024x68(
  input  logic          CLKA, CLKB, CEBA, CEBB, WEBA, WEBB,
  input  logic [9:0]    AA, AB,
  input  logic [67:0]   DA, DB, BWEBA, BWEBB,
  output logic [67:0]   QA, QB
);
  logic [67:0] mem [1023:0];
  always_ff @(posedge CLKA) if (!CEBA) QA <= mem[AA];
  always_ff @(posedge CLKB) begin
    if (!CEBB && !WEBB)
      for (int i = 0; i < 68; i++) if (!BWEBB[i]) mem[AB][i] <= DB[i];
    if (!CEBB) QB <= mem[AB];
  end
endmodule
