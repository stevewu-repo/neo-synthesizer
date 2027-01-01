module nv_ram_rwsthp_60x21 (
    input               clk,
    input  [5:0] ra,
    input               re,
    input               ore,
    output reg [20:0] dout,
    input  [5:0] wa,
    input               we,
    input  [20:0]  di,
    input               byp_sel,
    input  [20:0]  dbyp,
    input  [31:0]       pwrbus_ram_pd
);
    parameter FORCE_CONTENTION_ASSERTION_RESET_ACTIVE = 1'b0;
    wire [20:0] dout_ram;
    fakeram45_60x21_1r1w u_sram (
        .clk(clk), .ra(ra), .re(re), .dout(dout_ram),
        .wa(wa), .we(we), .di(di)
    );
    always @(posedge clk) begin
        if (ore) dout <= byp_sel ? dbyp : dout_ram;
    end
endmodule
