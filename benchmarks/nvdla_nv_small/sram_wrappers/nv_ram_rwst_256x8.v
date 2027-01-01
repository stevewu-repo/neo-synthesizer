module nv_ram_rwst_256x8 (
    input               clk,
    input  [7:0] ra,
    input               re,
    output [7:0]  dout,
    input  [7:0] wa,
    input               we,
    input  [7:0]  di,
    input  [31:0]       pwrbus_ram_pd
);
    parameter FORCE_CONTENTION_ASSERTION_RESET_ACTIVE = 1'b0;
    fakeram45_256x8_1r1w u_sram (
        .clk(clk), .ra(ra), .re(re), .dout(dout),
        .wa(wa), .we(we), .di(di)
    );
endmodule
