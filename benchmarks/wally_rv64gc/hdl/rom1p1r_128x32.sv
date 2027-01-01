// Generic behavioral 128x32 ROM wrapper (CORE-V-WALLY, Apache-2.0)
module rom1p1r_128x32(
  input  logic          CLK,
  input  logic          CEB,
  input  logic [6:0]    A,
  output logic [31:0]   Q
);
  logic [31:0] rom [127:0];
  always_ff @(posedge CLK) if (!CEB) Q <= rom[A];
endmodule
