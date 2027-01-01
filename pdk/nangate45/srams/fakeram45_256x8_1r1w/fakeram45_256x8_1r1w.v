module fakeram45_256x8_1r1w (
    input                   clk,
    input  [7:0]   ra,
    input                   re,
    output reg [7:0] dout,
    input  [7:0]   wa,
    input                   we,
    input  [7:0]    di
);
    reg [7:0] mem [0:255];
    always @(posedge clk) begin
        if (we) mem[wa] <= di;
        if (re) dout <= mem[ra];
    end
endmodule
