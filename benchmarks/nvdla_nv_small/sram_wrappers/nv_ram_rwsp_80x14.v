module nv_ram_rwsp_80x14 (
    input               clk,
    input  [6:0] ra,
    input               re,
    input               ore,
    output reg [13:0] dout,
    input  [6:0] wa,
    input               we,
    input  [13:0]  di,
    input  [31:0]       pwrbus_ram_pd
);
    parameter FORCE_CONTENTION_ASSERTION_RESET_ACTIVE = 1'b0;
    wire [13:0] dout_ram;
    fakeram45_80x14_1r1w u_sram (
        .clk(clk), .ra(ra), .re(re), .dout(dout_ram),
        .wa(wa), .we(we), .di(di)
    );
    always @(posedge clk) begin
        if (ore) dout <= dout_ram;
    end
endmodule
