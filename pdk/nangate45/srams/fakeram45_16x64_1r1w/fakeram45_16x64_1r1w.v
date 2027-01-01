module fakeram45_16x64_1r1w (
    input                   clk,
    input  [3:0]   ra,
    input                   re,
    output reg [63:0] dout,
    input  [3:0]   wa,
    input                   we,
    input  [63:0]    di
);
    reg [63:0] mem [0:15];
    always @(posedge clk) begin
        if (we) mem[wa] <= di;
        if (re) dout <= mem[ra];
    end
endmodule
