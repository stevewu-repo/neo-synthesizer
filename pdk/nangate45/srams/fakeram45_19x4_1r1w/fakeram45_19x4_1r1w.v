module fakeram45_19x4_1r1w (
    input                   clk,
    input  [4:0]   ra,
    input                   re,
    output reg [3:0] dout,
    input  [4:0]   wa,
    input                   we,
    input  [3:0]    di
);
    reg [3:0] mem [0:18];
    always @(posedge clk) begin
        if (we) mem[wa] <= di;
        if (re) dout <= mem[ra];
    end
endmodule
