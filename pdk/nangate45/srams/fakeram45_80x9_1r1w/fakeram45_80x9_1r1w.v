module fakeram45_80x9_1r1w (
    input                   clk,
    input  [6:0]   ra,
    input                   re,
    output reg [8:0] dout,
    input  [6:0]   wa,
    input                   we,
    input  [8:0]    di
);
    reg [8:0] mem [0:79];
    always @(posedge clk) begin
        if (we) mem[wa] <= di;
        if (re) dout <= mem[ra];
    end
endmodule
