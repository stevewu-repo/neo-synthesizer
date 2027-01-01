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

module chacha20_qround (
    input  logic        clk,
    input  logic        rst_n,
    input  logic [31:0] a_in, b_in, c_in, d_in,
    output logic [31:0] a_out, b_out, c_out, d_out
);
    logic [31:0] a_r, b_r, c_r, d_r;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            a_r <= 32'd0; b_r <= 32'd0; c_r <= 32'd0; d_r <= 32'd0;
        end else begin
            a_r <= a_in; b_r <= b_in; c_r <= c_in; d_r <= d_in;
        end
    end

    logic [31:0] a1, d1, c1, b1, a2, d2, c2, b2;
    logic [31:0] x1, x2, x3, x4;

    assign a1 = a_r + b_r;
    assign x1 = d_r ^ a1;
    assign d1 = {x1[15:0], x1[31:16]};

    assign c1 = c_r + d1;
    assign x2 = b_r ^ c1;
    assign b1 = {x2[19:0], x2[31:20]};

    assign a2 = a1 + b1;
    assign x3 = d1 ^ a2;
    assign d2 = {x3[23:0], x3[31:24]};

    assign c2 = c1 + d2;
    assign x4 = b1 ^ c2;
    assign b2 = {x4[24:0], x4[31:25]};

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            a_out <= 32'd0; b_out <= 32'd0; c_out <= 32'd0; d_out <= 32'd0;
        end else begin
            a_out <= a2; b_out <= b2; c_out <= c2; d_out <= d2;
        end
    end
endmodule
