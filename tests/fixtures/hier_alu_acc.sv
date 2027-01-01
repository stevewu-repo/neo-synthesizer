module alu_unit #(
    parameter int W = 8
) (
    input  logic [W-1:0] a,
    input  logic [W-1:0] b,
    input  logic [1:0]   op,
    output logic [W-1:0] y
);
    logic [W-1:0] rev_a;

    always_comb begin
        for (int i = 0; i < W; i = i + 1) begin
            rev_a[i] = a[W - 1 - i];
        end
    end

    always_comb begin
        case (op)
            2'd0:    y = a + b;
            2'd1:    y = a - b;
            2'd2:    y = a ^ b;
            default: y = rev_a;
        endcase
    end
endmodule

module alu_acc (
    input  logic       clk,
    input  logic       rst_n,
    input  logic       en,
    input  logic [1:0] op,
    input  logic [7:0] din,
    output logic [7:0] acc
);
    logic [7:0] alu_out;

    alu_unit #(.W(8)) u_alu (
        .a  (acc),
        .b  (din),
        .op (op),
        .y  (alu_out)
    );

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            acc <= 8'd0;
        end else if (en) begin
            acc <= alu_out;
        end
    end
endmodule
