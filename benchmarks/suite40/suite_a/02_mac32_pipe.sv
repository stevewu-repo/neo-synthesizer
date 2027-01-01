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

module mac32_pipe (
    input  logic               clk,
    input  logic               rst_n,
    input  logic               en_in,
    input  logic               clr_in,
    input  logic signed [31:0] a_in,
    input  logic signed [31:0] b_in,
    output logic signed [63:0] acc_out
);
    logic               en_r, clr_r;
    logic signed [31:0] a_r, b_r;
    logic signed [63:0] acc_r;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            en_r <= 1'b0; clr_r <= 1'b0; a_r <= 32'sd0; b_r <= 32'sd0;
        end else begin
            en_r <= en_in; clr_r <= clr_in; a_r <= a_in; b_r <= b_in;
        end
    end

    logic signed [63:0] prod, acc_next;
    assign prod     = a_r * b_r;
    assign acc_next = clr_r ? prod : (acc_r + prod);

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) acc_r <= 64'sd0;
        else if (en_r) acc_r <= acc_next;
    end
    assign acc_out = acc_r;
endmodule
