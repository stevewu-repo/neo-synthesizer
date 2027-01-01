module nv_ram_rwsp_61x65 (
    input               clk,
    input  [5:0] ra,
    input               re,
    input               ore,
    output reg [64:0] dout,
    input  [5:0] wa,
    input               we,
    input  [64:0]  di,
    input  [31:0]       pwrbus_ram_pd
);
    parameter FORCE_CONTENTION_ASSERTION_RESET_ACTIVE = 1'b0;
    wire [64:0] dout_ram;
    fakeram45_61x65_1r1w u_sram (
        .clk(clk), .ra(ra), .re(re), .dout(dout_ram),
        .wa(wa), .we(we), .di(di)
    );
    always @(posedge clk) begin
        if (ore) dout <= dout_ram;
    end
endmodule
