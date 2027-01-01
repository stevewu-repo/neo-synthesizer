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

module sobel_3x3_edge (
    input  logic       clk,
    input  logic       rst_n,
    input  logic [7:0] p00, p01, p02,
    input  logic [7:0] p10, p11, p12,
    input  logic [7:0] p20, p21, p22,
    input  logic [9:0] thresh_in,
    output logic [7:0] mag_out,
    output logic       edge_out,
    output logic [2:0] dir_out
);
    logic [7:0] r00, r01, r02, r10, r12, r20, r21, r22;
    logic [9:0] th_r;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            r00 <= 8'd0; r01 <= 8'd0; r02 <= 8'd0;
            r10 <= 8'd0; r12 <= 8'd0;
            r20 <= 8'd0; r21 <= 8'd0; r22 <= 8'd0;
            th_r <= 10'd0;
        end else begin
            r00 <= p00; r01 <= p01; r02 <= p02;
            r10 <= p10; r12 <= p12;
            r20 <= p20; r21 <= p21; r22 <= p22;
            th_r <= thresh_in;
        end
    end

    logic signed [11:0] gx, gy;
    logic [11:0]        ax, ay, l1;
    logic [2:0]         dir_w;

    assign gx = $signed({4'd0, r02}) + $signed({3'd0, r12, 1'b0}) + $signed({4'd0, r22})
              - $signed({4'd0, r00}) - $signed({3'd0, r10, 1'b0}) - $signed({4'd0, r20});
    assign gy = $signed({4'd0, r20}) + $signed({3'd0, r21, 1'b0}) + $signed({4'd0, r22})
              - $signed({4'd0, r00}) - $signed({3'd0, r01, 1'b0}) - $signed({4'd0, r02});

    assign ax = gx[11] ? (-gx) : gx;
    assign ay = gy[11] ? (-gy) : gy;
    assign l1 = ax + ay;

    always_comb begin
        // Quantize gradient angle into 8 octants (sign_x, sign_y, |ay| > |ax|)
        dir_w = {gx[11], gy[11], (ay > ax)};
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            mag_out <= 8'd0; edge_out <= 1'b0; dir_out <= 3'd0;
        end else begin
            mag_out  <= (l1 > 12'd255) ? 8'd255 : l1[7:0];
            edge_out <= (l1 >= {2'd0, th_r});
            dir_out  <= dir_w;
        end
    end
endmodule
