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

module fir8_sym (
    input  logic               clk,
    input  logic               rst_n,
    input  logic               en_in,
    input  logic signed [15:0] x_in,
    input  logic signed [15:0] c0, c1, c2, c3,
    output logic signed [34:0] y_out
);
    logic signed [15:0] x [0:7];
    logic signed [15:0] c [0:3];

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            for (int i = 0; i < 8; i++) x[i] <= 16'sd0;
            for (int i = 0; i < 4; i++) c[i] <= 16'sd0;
        end else if (en_in) begin
            x[0] <= x_in;
            for (int i = 1; i < 8; i++) x[i] <= x[i-1];
            c[0] <= c0; c[1] <= c1; c[2] <= c2; c[3] <= c3;
        end
    end

    logic signed [16:0] s0, s1, s2, s3;
    assign s0 = {x[0][15], x[0]} + {x[7][15], x[7]};
    assign s1 = {x[1][15], x[1]} + {x[6][15], x[6]};
    assign s2 = {x[2][15], x[2]} + {x[5][15], x[5]};
    assign s3 = {x[3][15], x[3]} + {x[4][15], x[4]};

    logic signed [32:0] p0, p1, p2, p3;
    assign p0 = s0 * c[0];
    assign p1 = s1 * c[1];
    assign p2 = s2 * c[2];
    assign p3 = s3 * c[3];

    logic signed [34:0] y_w;
    assign y_w = {{2{p0[32]}}, p0} + {{2{p1[32]}}, p1}
               + {{2{p2[32]}}, p2} + {{2{p3[32]}}, p3};

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) y_out <= 35'sd0;
        else        y_out <= y_w;
    end
endmodule
