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

module iir_biquad16 (
    input  logic               clk,
    input  logic               rst_n,
    input  logic               en_in,
    input  logic signed [15:0] x_in,
    input  logic signed [15:0] b0, b1, b2, a1, a2,
    output logic signed [15:0] y_out
);
    logic               en_r;
    logic signed [15:0] x0, x1, x2, y1, y2;
    logic signed [15:0] cb0, cb1, cb2, ca1, ca2;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            en_r <= 1'b0;
            cb0 <= 16'sd0; cb1 <= 16'sd0; cb2 <= 16'sd0; ca1 <= 16'sd0; ca2 <= 16'sd0;
        end else begin
            en_r <= en_in;
            cb0 <= b0; cb1 <= b1; cb2 <= b2; ca1 <= a1; ca2 <= a2;
        end
    end

    logic signed [31:0] m0, m1, m2, m3, m4;
    logic signed [34:0] acc;
    logic signed [20:0] scaled;
    logic signed [15:0] y_sat;

    assign m0 = x0 * cb0;
    assign m1 = x1 * cb1;
    assign m2 = x2 * cb2;
    assign m3 = y1 * ca1;
    assign m4 = y2 * ca2;

    assign acc = {{3{m0[31]}}, m0} + {{3{m1[31]}}, m1} + {{3{m2[31]}}, m2}
               - {{3{m3[31]}}, m3} - {{3{m4[31]}}, m4} + 35'sd8192;
    assign scaled = acc[34:14];

    always_comb begin
        if (scaled > 21'sd32767)       y_sat = 16'sd32767;
        else if (scaled < -21'sd32768) y_sat = -16'sd32768;
        else                           y_sat = scaled[15:0];
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            x0 <= 16'sd0; x1 <= 16'sd0; x2 <= 16'sd0;
            y1 <= 16'sd0; y2 <= 16'sd0; y_out <= 16'sd0;
        end else if (en_r) begin
            x0 <= x_in; x1 <= x0; x2 <= x1;
            y2 <= y1;   y1 <= y_sat;
            y_out <= y_sat;
        end
    end
endmodule
