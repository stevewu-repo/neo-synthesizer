module fakeram45_16x272_1r1w (
    input                   clk,
    input  [3:0]   ra,
    input                   re,
    output reg [271:0] dout,
    input  [3:0]   wa,
    input                   we,
    input  [271:0]    di
);
    reg [271:0] mem [0:15];
    always @(posedge clk) begin
        if (we) mem[wa] <= di;
        if (re) dout <= mem[ra];
    end
endmodule
