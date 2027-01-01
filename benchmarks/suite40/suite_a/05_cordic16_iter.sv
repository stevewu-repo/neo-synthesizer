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

module cordic16_iter (
    input  logic               clk,
    input  logic               rst_n,
    input  logic signed [15:0] x_in,
    input  logic signed [15:0] y_in,
    input  logic signed [15:0] z_in,
    output logic signed [15:0] x_out,
    output logic signed [15:0] y_out,
    output logic signed [15:0] z_out
);
    logic signed [15:0] xr, yr, zr;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            xr <= 16'sd0; yr <= 16'sd0; zr <= 16'sd0;
        end else begin
            xr <= x_in; yr <= y_in; zr <= z_in;
        end
    end

    localparam logic signed [15:0] ATAN [0:3] = '{16'sd8192, 16'sd4836, 16'sd2555, 16'sd1297};
    logic signed [15:0] x [0:4], y [0:4], z [0:4];
    assign x[0] = xr; assign y[0] = yr; assign z[0] = zr;

    genvar k;
    generate
        for (k = 0; k < 4; k++) begin : g_st
            logic neg;
            assign neg = z[k][15];
            assign x[k+1] = neg ? (x[k] + (y[k] >>> k)) : (x[k] - (y[k] >>> k));
            assign y[k+1] = neg ? (y[k] - (x[k] >>> k)) : (y[k] + (x[k] >>> k));
            assign z[k+1] = neg ? (z[k] + ATAN[k])      : (z[k] - ATAN[k]);
        end
    endgenerate

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            x_out <= 16'sd0; y_out <= 16'sd0; z_out <= 16'sd0;
        end else begin
            x_out <= x[4]; y_out <= y[4]; z_out <= z[4];
        end
    end
endmodule
