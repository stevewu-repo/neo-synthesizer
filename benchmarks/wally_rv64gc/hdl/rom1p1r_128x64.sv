// Generic behavioral 128x64 ROM wrapper (CORE-V-WALLY, Apache-2.0)
module rom1p1r_128x64(
  input  logic        CLK,
  input  logic        CEB,
  input  logic [6:0]  A,
  output logic [63:0] Q
);
  logic [63:0] rom [127:0];
  always_ff @(posedge CLK) if (!CEB) Q <= rom[A];
endmodule
