module fakeram45_61x65_1r1w (
    input                   clk,
    input  [5:0]   ra,
    input                   re,
    output reg [64:0] dout,
    input  [5:0]   wa,
    input                   we,
    input  [64:0]    di
);
    reg [64:0] mem [0:60];
    always @(posedge clk) begin
        if (we) mem[wa] <= di;
        if (re) dout <= mem[ra];
    end
endmodule
