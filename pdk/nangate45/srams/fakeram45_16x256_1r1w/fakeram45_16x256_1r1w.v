module fakeram45_16x256_1r1w (
    input                   clk,
    input  [3:0]   ra,
    input                   re,
    output reg [255:0] dout,
    input  [3:0]   wa,
    input                   we,
    input  [255:0]    di
);
    reg [255:0] mem [0:15];
    always @(posedge clk) begin
        if (we) mem[wa] <= di;
        if (re) dout <= mem[ra];
    end
endmodule
