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

module gf256_inv_mul (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        inv_mode,
    input  logic [31:0] a_in,
    input  logic [31:0] b_in,
    output logic [31:0] y_out
);
    logic        mode_r;
    logic [31:0] a_r, b_r;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            mode_r <= 1'b0; a_r <= 32'd0; b_r <= 32'd0;
        end else begin
            mode_r <= inv_mode; a_r <= a_in; b_r <= b_in;
        end
    end

    function automatic logic [7:0] gf_mul(input logic [7:0] x, input logic [7:0] y);
        logic [7:0] p, aa;
        p  = 8'd0;
        aa = x;
        for (int i = 0; i < 8; i++) begin
            if (y[i]) p = p ^ aa;
            aa = aa[7] ? ({aa[6:0], 1'b0} ^ 8'h1B) : {aa[6:0], 1'b0};
        end
        gf_mul = p;
    endfunction

    // x^254 in GF(2^8) via squaring chain: x^2 * x^4 * x^8 * x^16 * x^32 * x^64 * x^128
    function automatic logic [7:0] gf_inv(input logic [7:0] x);
        logic [7:0] x2, x3, x6, x12, x15, x30, x60, x120, x126, x252, x254;
        x2   = gf_mul(x, x);
        x3   = gf_mul(x2, x);
        x6   = gf_mul(x3, x3);
        x12  = gf_mul(x6, x6);
        x15  = gf_mul(x12, x3);
        x30  = gf_mul(x15, x15);
        x60  = gf_mul(x30, x30);
        x120 = gf_mul(x60, x60);
        x126 = gf_mul(x120, x6);
        x252 = gf_mul(x126, x126);
        x254 = gf_mul(x252, x2);
        gf_inv = x254;
    endfunction

    logic [31:0] y_w;
    always_comb begin
        for (int lane = 0; lane < 4; lane++) begin
            logic [7:0] al, bl, m_res, i_res;
            al    = a_r[lane*8 +: 8];
            bl    = b_r[lane*8 +: 8];
            m_res = gf_mul(al, bl);
            i_res = gf_inv(al);
            y_w[lane*8 +: 8] = mode_r ? i_res : m_res;
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) y_out <= 32'd0;
        else        y_out <= y_w;
    end
endmodule
