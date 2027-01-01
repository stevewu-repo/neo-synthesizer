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

module rgb_to_yuv_csc (
    input  logic               clk,
    input  logic               rst_n,
    input  logic [7:0]         r_in, g_in, b_in,
    input  logic signed [9:0]  c00, c01, c02,
    input  logic signed [9:0]  c10, c11, c12,
    input  logic signed [9:0]  c20, c21, c22,
    output logic [7:0]         y_out, cb_out, cr_out
);
    logic signed [9:0] rr, gr, br;
    logic signed [9:0] k00, k01, k02, k10, k11, k12, k20, k21, k22;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            rr <= 10'sd0; gr <= 10'sd0; br <= 10'sd0;
            k00 <= 10'sd0; k01 <= 10'sd0; k02 <= 10'sd0;
            k10 <= 10'sd0; k11 <= 10'sd0; k12 <= 10'sd0;
            k20 <= 10'sd0; k21 <= 10'sd0; k22 <= 10'sd0;
        end else begin
            rr <= $signed({2'b00, r_in}); gr <= $signed({2'b00, g_in}); br <= $signed({2'b00, b_in});
            k00 <= c00; k01 <= c01; k02 <= c02;
            k10 <= c10; k11 <= c11; k12 <= c12;
            k20 <= c20; k21 <= c21; k22 <= c22;
        end
    end

    logic signed [19:0] p00, p01, p02, p10, p11, p12, p20, p21, p22;
    logic signed [21:0] sy, scb, scr;

    assign p00 = rr * k00; assign p01 = gr * k01; assign p02 = br * k02;
    assign p10 = rr * k10; assign p11 = gr * k11; assign p12 = br * k12;
    assign p20 = rr * k20; assign p21 = gr * k21; assign p22 = br * k22;

    assign sy  = {{2{p00[19]}}, p00} + {{2{p01[19]}}, p01} + {{2{p02[19]}}, p02} + 22'sd4224;  // +16.5*256
    assign scb = {{2{p10[19]}}, p10} + {{2{p11[19]}}, p11} + {{2{p12[19]}}, p12} + 22'sd32896; // +128.5*256
    assign scr = {{2{p20[19]}}, p20} + {{2{p21[19]}}, p21} + {{2{p22[19]}}, p22} + 22'sd32896;

    function automatic logic [7:0] clamp8(input logic signed [13:0] v);
        if (v < 14'sd0)        clamp8 = 8'd0;
        else if (v > 14'sd255) clamp8 = 8'd255;
        else                   clamp8 = v[7:0];
    endfunction

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            y_out <= 8'd0; cb_out <= 8'd0; cr_out <= 8'd0;
        end else begin
            y_out  <= clamp8(sy[21:8]);
            cb_out <= clamp8(scb[21:8]);
            cr_out <= clamp8(scr[21:8]);
        end
    end
endmodule
