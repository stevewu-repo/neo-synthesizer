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

module dot4_int16 (
    input  logic               clk,
    input  logic               rst_n,
    input  logic [3:0]         vld_in,
    input  logic signed [15:0] a0, a1, a2, a3,
    input  logic signed [15:0] b0, b1, b2, b3,
    input  logic signed [33:0] bias_in,
    output logic signed [33:0] sum_out
);
    logic [3:0]         vld_r;
    logic signed [15:0] a0_r, a1_r, a2_r, a3_r;
    logic signed [15:0] b0_r, b1_r, b2_r, b3_r;
    logic signed [33:0] bias_r;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            vld_r <= 4'd0; bias_r <= 34'sd0;
            a0_r <= 16'sd0; a1_r <= 16'sd0; a2_r <= 16'sd0; a3_r <= 16'sd0;
            b0_r <= 16'sd0; b1_r <= 16'sd0; b2_r <= 16'sd0; b3_r <= 16'sd0;
        end else begin
            vld_r <= vld_in; bias_r <= bias_in;
            a0_r <= a0; a1_r <= a1; a2_r <= a2; a3_r <= a3;
            b0_r <= b0; b1_r <= b1; b2_r <= b2; b3_r <= b3;
        end
    end

    logic signed [31:0] m0, m1, m2, m3;
    assign m0 = vld_r[0] ? (a0_r * b0_r) : 32'sd0;
    assign m1 = vld_r[1] ? (a1_r * b1_r) : 32'sd0;
    assign m2 = vld_r[2] ? (a2_r * b2_r) : 32'sd0;
    assign m3 = vld_r[3] ? (a3_r * b3_r) : 32'sd0;

    logic signed [33:0] sum_w;
    assign sum_w = bias_r + {{2{m0[31]}}, m0} + {{2{m1[31]}}, m1}
                          + {{2{m2[31]}}, m2} + {{2{m3[31]}}, m3};

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) sum_out <= 34'sd0;
        else        sum_out <= sum_w;
    end
endmodule
