module nv_ram_rws_16x256 (
    input               clk,
    input  [3:0] ra,
    input               re,
    output [255:0]  dout,
    input  [3:0] wa,
    input               we,
    input  [255:0]  di,
    input  [31:0]       pwrbus_ram_pd
);
    parameter FORCE_CONTENTION_ASSERTION_RESET_ACTIVE = 1'b0;
    fakeram45_16x256_1r1w u_sram (
        .clk(clk), .ra(ra), .re(re), .dout(dout),
        .wa(wa), .we(we), .di(di)
    );
endmodule
