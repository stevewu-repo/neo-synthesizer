module counter (
    input  logic       clk,
    input  logic       rst,
    input  logic       en,
    output logic [3:0] q
);
    always_ff @(posedge clk) begin
        if (rst) begin
            q <= 4'd0;
        end else if (en) begin
            q <= q + 4'd2; // subtle bug: increments by 2 instead of 1
        end
    end
endmodule
