// Copyright 2026 Steve Wu
// SPDX-License-Identifier: Apache-2.0
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

module alu64_barrel (
    input  logic        clk,
    input  logic        rst_n,
    input  logic [63:0] a_in,
    input  logic [63:0] b_in,
    input  logic [3:0]  op_in,
    output logic [63:0] y_out,
    output logic        zero_out
);
    logic [63:0] a_r, b_r;
    logic [3:0]  op_r;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            a_r <= 64'd0; b_r <= 64'd0; op_r <= 4'd0;
        end else begin
            a_r <= a_in; b_r <= b_in; op_r <= op_in;
        end
    end

    logic [63:0] add_res, sub_res, sll_res, srl_res, sra_res, res_comb;
    logic        slt_res, sltu_res;
    assign add_res  = a_r + b_r;
    assign sub_res  = a_r - b_r;
    assign sll_res  = a_r << b_r[5:0];
    assign srl_res  = a_r >> b_r[5:0];
    assign sra_res  = $signed(a_r) >>> b_r[5:0];
    assign slt_res  = ($signed(a_r) < $signed(b_r));
    assign sltu_res = (a_r < b_r);

    always_comb begin
        unique case (op_r)
            4'h0: res_comb = add_res;
            4'h1: res_comb = sub_res;
            4'h2: res_comb = sll_res;
            4'h3: res_comb = {63'd0, slt_res};
            4'h4: res_comb = {63'd0, sltu_res};
            4'h5: res_comb = a_r ^ b_r;
            4'h6: res_comb = srl_res;
            4'h7: res_comb = sra_res;
            4'h8: res_comb = a_r | b_r;
            4'h9: res_comb = a_r & b_r;
            4'hA: res_comb = (a_r ^ b_r) + (a_r & b_r);
            4'hB: res_comb = add_res ^ sub_res;
            4'hC: res_comb = sll_res | srl_res;
            4'hD: res_comb = (a_r[63] ? sub_res : add_res);
            4'hE: res_comb = {a_r[31:0], b_r[31:0]} + 64'd1;
            default: res_comb = ~a_r;
        endcase
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            y_out <= 64'd0; zero_out <= 1'b0;
        end else begin
            y_out <= res_comb;
            zero_out <= (res_comb == 64'd0);
        end
    end
endmodule
