module nv_ram_rws_128x18 (
    input               clk,
    input  [6:0] ra,
    input               re,
    output [17:0]  dout,
    input  [6:0] wa,
    input               we,
    input  [17:0]  di,
    input  [31:0]       pwrbus_ram_pd
);
    parameter FORCE_CONTENTION_ASSERTION_RESET_ACTIVE = 1'b0;
    fakeram45_128x18_1r1w u_sram (
        .clk(clk), .ra(ra), .re(re), .dout(dout),
        .wa(wa), .we(we), .di(di)
    );
endmodule
