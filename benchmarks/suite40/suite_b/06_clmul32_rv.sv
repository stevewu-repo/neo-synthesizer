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

module clmul32_rv (
    input  logic        clk,
    input  logic        rst_n,
    input  logic [1:0]  op_sel,
    input  logic [31:0] a_in,
    input  logic [31:0] b_in,
    output logic [31:0] y_out
);
    logic [1:0]  op_r;
    logic [31:0] a_r, b_r;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            op_r <= 2'd0; a_r <= 32'd0; b_r <= 32'd0;
        end else begin
            op_r <= op_sel; a_r <= a_in; b_r <= b_in;
        end
    end

    logic [63:0] prod;
    logic [31:0] y_w;
    always_comb begin
        prod = 64'd0;
        for (int i = 0; i < 32; i++) begin
            if (b_r[i]) prod = prod ^ ({32'd0, a_r} << i);
        end
        case (op_r)
            2'd0:    y_w = prod[31:0];   // clmul
            2'd1:    y_w = prod[63:32];  // clmulh
            2'd2:    y_w = prod[62:31];  // clmulr
            default: y_w = prod[31:0] ^ prod[63:32];
        endcase
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) y_out <= 32'd0;
        else        y_out <= y_w;
    end
endmodule
