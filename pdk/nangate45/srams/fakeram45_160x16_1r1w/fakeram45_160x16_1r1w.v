module fakeram45_160x16_1r1w (
    input                   clk,
    input  [7:0]   ra,
    input                   re,
    output reg [15:0] dout,
    input  [7:0]   wa,
    input                   we,
    input  [15:0]    di
);
    reg [15:0] mem [0:159];
    always @(posedge clk) begin
        if (we) mem[wa] <= di;
        if (re) dout <= mem[ra];
    end
endmodule
