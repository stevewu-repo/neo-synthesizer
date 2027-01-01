module fakeram45_80x15_1r1w (
    input                   clk,
    input  [6:0]   ra,
    input                   re,
    output reg [14:0] dout,
    input  [6:0]   wa,
    input                   we,
    input  [14:0]    di
);
    reg [14:0] mem [0:79];
    always @(posedge clk) begin
        if (we) mem[wa] <= di;
        if (re) dout <= mem[ra];
    end
endmodule
