module counter (
    input  logic       clk,
    input  logic       rst,
    input  logic       en,
    output logic [3:0] q
);
    logic [3:0] next_q;
    assign next_q = rst ? 4'd0 : (en ? (q + 4'd1) : q);

    always_ff @(posedge clk) begin
        q <= next_q;
    end
endmodule
