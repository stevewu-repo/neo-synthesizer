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

module sha256_round (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        load_in,
    input  logic [31:0] k_in,
    input  logic [31:0] w_in,
    input  logic [31:0] init_a, init_b, init_c, init_d,
    input  logic [31:0] init_e, init_f, init_g, init_h,
    output logic [31:0] out_a, out_e
);
    logic        load_r;
    logic [31:0] k_r, w_r;
    logic [31:0] a, b, c, d, e, f, g, h;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            load_r <= 1'b0; k_r <= 32'd0; w_r <= 32'd0;
        end else begin
            load_r <= load_in; k_r <= k_in; w_r <= w_in;
        end
    end

    logic [31:0] s0, s1, ch, maj, t1, t2;
    assign s1  = {e[5:0], e[31:6]} ^ {e[10:0], e[31:11]} ^ {e[24:0], e[31:25]};
    assign ch  = (e & f) ^ ((~e) & g);
    assign t1  = h + s1 + ch + k_r + w_r;
    assign s0  = {a[1:0], a[31:2]} ^ {a[12:0], a[31:13]} ^ {a[21:0], a[31:22]};
    assign maj = (a & b) ^ (a & c) ^ (b & c);
    assign t2  = s0 + maj;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            a <= 32'd0; b <= 32'd0; c <= 32'd0; d <= 32'd0;
            e <= 32'd0; f <= 32'd0; g <= 32'd0; h <= 32'd0;
        end else if (load_r) begin
            a <= init_a; b <= init_b; c <= init_c; d <= init_d;
            e <= init_e; f <= init_f; g <= init_g; h <= init_h;
        end else begin
            h <= g; g <= f; f <= e; e <= d + t1;
            d <= c; c <= b; b <= a; a <= t1 + t2;
        end
    end
    assign out_a = a;
    assign out_e = e;
endmodule
