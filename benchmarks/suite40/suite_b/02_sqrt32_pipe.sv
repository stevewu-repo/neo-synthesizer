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

module sqrt32_pipe (
    input  logic        clk,
    input  logic        rst_n,
    input  logic [31:0] rem_in,
    input  logic [15:0] root_in,
    input  logic [7:0]  rad_bits_in,
    output logic [31:0] rem_out,
    output logic [15:0] root_out
);
    logic [31:0] rem_r;
    logic [15:0] root_r;
    logic [7:0]  rad_r;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            rem_r <= 32'd0; root_r <= 16'd0; rad_r <= 8'd0;
        end else begin
            rem_r <= rem_in; root_r <= root_in; rad_r <= rad_bits_in;
        end
    end

    logic [31:0] rem_w;
    logic [15:0] root_w;

    always_comb begin
        logic [33:0] r;
        logic [15:0] q;
        r = {2'b00, rem_r};
        q = root_r;
        for (int k = 3; k >= 0; k--) begin
            logic [33:0] r_shift, trial;
            logic [34:0] diff;
            r_shift = {r[31:0], rad_r[2*k +: 2]};
            trial   = {16'd0, q, 2'b01};
            diff    = {1'b0, r_shift} - {1'b0, trial};
            if (!diff[34]) begin
                r = diff[33:0];
                q = {q[14:0], 1'b1};
            end else begin
                r = r_shift;
                q = {q[14:0], 1'b0};
            end
        end
        rem_w  = r[31:0];
        root_w = q;
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            rem_out <= 32'd0; root_out <= 16'd0;
        end else begin
            rem_out <= rem_w; root_out <= root_w;
        end
    end
endmodule
