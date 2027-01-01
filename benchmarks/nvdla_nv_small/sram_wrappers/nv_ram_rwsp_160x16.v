module nv_ram_rwsp_160x16 (
    input               clk,
    input  [7:0] ra,
    input               re,
    input               ore,
    output reg [15:0] dout,
    input  [7:0] wa,
    input               we,
    input  [15:0]  di,
    input  [31:0]       pwrbus_ram_pd
);
    parameter FORCE_CONTENTION_ASSERTION_RESET_ACTIVE = 1'b0;
    wire [15:0] dout_ram;
    fakeram45_160x16_1r1w u_sram (
        .clk(clk), .ra(ra), .re(re), .dout(dout_ram),
        .wa(wa), .we(we), .di(di)
    );
    always @(posedge clk) begin
        if (ore) dout <= dout_ram;
    end
endmodule
