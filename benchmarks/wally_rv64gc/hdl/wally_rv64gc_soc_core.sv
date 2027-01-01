import cvw::*;
`include "config.vh"
`include "parameter-defs.vh"

module wally_rv64gc_soc_core (
  input  logic        clk,
  input  logic        reset_ext,
  output logic        reset,
  // Bidirectional GPIO split for IO pads (32 pads)
  input  logic [31:0] GPIOIN,
  output logic [31:0] GPIOOUT,
  output logic [31:0] GPIOEN,
  // UART (2 pads)
  input  logic        UARTSin,
  output logic        UARTSout,
  // SPI (7 pads)
  input  logic        SPIIn,
  output logic        SPIOut,
  output logic [3:0]  SPICS,
  output logic        SPICLK,
  // PWM (4 pads)
  output logic [3:0]  PWMGPIO
);
  // External AHB bus kept 100% internal (EXT_MEM_SUPPORTED = 0, 256 KB on-chip SRAM)
  logic                 HSELEXT, HCLK, HRESETn, HWRITE, HMASTLOCK, HREADY;
  logic [P.PA_BITS-1:0] HADDR;
  logic [P.AHBW-1:0]    HWDATA;
  logic [P.XLEN/8-1:0]  HWSTRB;
  logic [2:0]           HSIZE, HBURST;
  logic [3:0]           HPROT;
  logic [1:0]           HTRANS;
  logic                 SDCCmd, SDCCLK;
  logic [3:0]           SDCCS;

  wallypipelinedsoc #(P) u_soc (
    .clk           (clk),
    .reset_ext     (reset_ext),
    .reset         (reset),
    .HRDATAEXT     ({P.AHBW{1'b0}}),
    .HREADYEXT     (1'b1),
    .HRESPEXT      (1'b0),
    .HSELEXT       (HSELEXT),
    .ExternalStall (1'b0),
    .HCLK          (HCLK),
    .HRESETn       (HRESETn),
    .HADDR         (HADDR),
    .HWDATA        (HWDATA),
    .HWSTRB        (HWSTRB),
    .HWRITE        (HWRITE),
    .HSIZE         (HSIZE),
    .HBURST        (HBURST),
    .HPROT         (HPROT),
    .HTRANS        (HTRANS),
    .HMASTLOCK     (HMASTLOCK),
    .HREADY        (HREADY),
    .GPIOIN        (GPIOIN),
    .GPIOOUT       (GPIOOUT),
    .GPIOEN        (GPIOEN),
    .UARTSin       (UARTSin),
    .UARTSout      (UARTSout),
    .SPIIn         (SPIIn),
    .SPIOut        (SPIOut),
    .SPICS         (SPICS),
    .SPICLK        (SPICLK),
    .SDCIn         (1'b0),
    .SDCCmd        (SDCCmd),
    .SDCCS         (SDCCS),
    .SDCCLK        (SDCCLK),
    .PWMGPIO       (PWMGPIO)
  );
endmodule
