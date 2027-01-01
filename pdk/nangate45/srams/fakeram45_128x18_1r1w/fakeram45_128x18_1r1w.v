module fakeram45_128x18_1r1w (
    input                   clk,
    input  [6:0]   ra,
    input                   re,
    output reg [17:0] dout,
    input  [6:0]   wa,
    input                   we,
    input  [17:0]    di
);
    reg [17:0] mem [0:127];
    always @(posedge clk) begin
        if (we) mem[wa] <= di;
        if (re) dout <= mem[ra];
    end
endmodule
