///////////////////////////////////////////
// ram1p1rwbe_64x22.sv
//
// Purpose: 64x22 single-port SRAM macro wrapper (open-source FakeRAM45).
//
// A component of the CORE-V-WALLY configurable RISC-V project.
// https://github.com/openhwfoundation/cvw
//
// SPDX-License-Identifier: Apache-2.0 WITH SHL-2.1
////////////////////////////////////////////////////////////////////////////////////////////////

module ram1p1rwbe_64x22(
  input  logic          CLK,
  input  logic          CEB,
  input  logic          WEB,
  input  logic [5:0]    A,
  input  logic [21:0]   D,
  input  logic [21:0]   BWEB,
  output logic [21:0]   Q
);
  logic [31:0] Qfull;
  fakeram45_64x32 sramIP (
    .clk       (CLK),
    .ce_in     (~CEB),
    .we_in     (~WEB),
    .addr_in   (A),
    .wd_in     ({10'b0, D[21:0]}),
    .w_mask_in ({10'b0, ~BWEB[21:0]}),
    .rd_out    (Qfull)
  );
  assign Q = Qfull[21:0];
endmodule
