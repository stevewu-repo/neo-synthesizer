module fakeram45_128x11_1r1w (
    input                   clk,
    input  [6:0]   ra,
    input                   re,
    output reg [10:0] dout,
    input  [6:0]   wa,
    input                   we,
    input  [10:0]    di
);
    reg [10:0] mem [0:127];
    always @(posedge clk) begin
        if (we) mem[wa] <= di;
        if (re) dout <= mem[ra];
    end
endmodule
