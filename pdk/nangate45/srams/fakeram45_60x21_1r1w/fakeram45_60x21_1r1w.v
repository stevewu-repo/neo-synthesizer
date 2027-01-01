module fakeram45_60x21_1r1w (
    input                   clk,
    input  [5:0]   ra,
    input                   re,
    output reg [20:0] dout,
    input  [5:0]   wa,
    input                   we,
    input  [20:0]    di
);
    reg [20:0] mem [0:59];
    always @(posedge clk) begin
        if (we) mem[wa] <= di;
        if (re) dout <= mem[ra];
    end
endmodule
