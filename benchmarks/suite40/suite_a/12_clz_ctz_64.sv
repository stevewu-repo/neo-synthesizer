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

module clz_ctz_64 (
    input  logic        clk,
    input  logic        rst_n,
    input  logic [63:0] x_in,
    input  logic [1:0]  mode_in,
    output logic [63:0] y_out
);
    logic [63:0] x_r;
    logic [1:0]  mode_r;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            x_r <= 64'd0; mode_r <= 2'd0;
        end else begin
            x_r <= x_in; mode_r <= mode_in;
        end
    end

    logic [6:0]  clz_w, ctz_w, pop_w;
    logic [63:0] rev_w, y_w;

    always_comb begin
        clz_w = 7'd64;
        for (int i = 0; i < 64; i++) begin
            if (x_r[i]) clz_w = 7'd63 - i[6:0];
        end
        ctz_w = 7'd64;
        for (int i = 63; i >= 0; i--) begin
            if (x_r[i]) ctz_w = i[6:0];
        end
        pop_w = 7'd0;
        for (int i = 0; i < 64; i++) pop_w = pop_w + {6'd0, x_r[i]};
        for (int i = 0; i < 64; i++) rev_w[i] = x_r[63 - i];

        unique case (mode_r)
            2'd0: y_w = {57'd0, clz_w};
            2'd1: y_w = {57'd0, ctz_w};
            2'd2: y_w = {57'd0, pop_w};
            2'd3: y_w = rev_w;
        endcase
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) y_out <= 64'd0;
        else        y_out <= y_w;
    end
endmodule
