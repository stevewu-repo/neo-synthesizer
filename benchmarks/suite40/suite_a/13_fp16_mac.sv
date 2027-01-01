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

module fp16_mac (
    input  logic        clk,
    input  logic        rst_n,
    input  logic [15:0] a_in,
    input  logic [15:0] b_in,
    input  logic [15:0] c_in,
    output logic [15:0] y_out
);
    logic [15:0] a_r, b_r, c_r;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            a_r <= 16'd0; b_r <= 16'd0; c_r <= 16'd0;
        end else begin
            a_r <= a_in; b_r <= b_in; c_r <= c_in;
        end
    end

    logic        sa, sb, sc, sp;
    logic [4:0]  ea, eb, ec;
    logic [10:0] ma, mb, mc;
    assign sa = a_r[15];
    assign ea = a_r[14:10];
    assign ma = {|ea, a_r[9:0]};
    assign sb = b_r[15];
    assign eb = b_r[14:10];
    assign mb = {|eb, b_r[9:0]};
    assign sc = c_r[15];
    assign ec = c_r[14:10];
    assign mc = {|ec, c_r[9:0]};

    assign sp = sa ^ sb;
    logic [21:0] prod_m;
    logic signed [6:0] exp_p, exp_c, exp_diff, exp_max;
    assign prod_m = ma * mb;
    assign exp_p  = $signed({2'b00, ea}) + $signed({2'b00, eb}) - 7'sd15;
    assign exp_c  = $signed({2'b00, ec});

    logic [23:0] p_ext, c_ext, p_sh, c_sh;
    logic [4:0]  sh_amt;
    logic [15:0] y_w;
    assign p_ext = {2'b00, prod_m};
    assign c_ext = {3'b000, mc, 10'd0};

    always_comb begin
        logic signed [25:0] s_p, s_c, s_sum;
        logic [24:0] mag;
        logic        res_s;
        logic [4:0]  lzd;
        logic [24:0] norm;
        logic signed [6:0] exp_norm;
        logic [4:0]  exp_out;
        logic [9:0]  frac_out;

        if (exp_p >= exp_c) begin
            exp_max  = exp_p;
            exp_diff = exp_p - exp_c;
            sh_amt   = (exp_diff > 7'sd23) ? 5'd23 : exp_diff[4:0];
            p_sh     = p_ext;
            c_sh     = c_ext >> sh_amt;
        end else begin
            exp_max  = exp_c;
            exp_diff = exp_c - exp_p;
            sh_amt   = (exp_diff > 7'sd23) ? 5'd23 : exp_diff[4:0];
            p_sh     = p_ext >> sh_amt;
            c_sh     = c_ext;
        end

        s_p   = sp ? -$signed({2'b00, p_sh}) : $signed({2'b00, p_sh});
        s_c   = sc ? -$signed({2'b00, c_sh}) : $signed({2'b00, c_sh});
        s_sum = s_p + s_c;
        res_s = s_sum[25];
        mag   = res_s ? (-s_sum[24:0]) : s_sum[24:0];

        lzd = 5'd24;
        for (int i = 0; i < 25; i++) begin
            if (mag[i]) lzd = 5'd24 - i[4:0];
        end
        norm     = mag << lzd;
        exp_norm = exp_max + 7'sd4 - $signed({2'b00, lzd});

        if (mag == 25'd0 || exp_norm <= 7'sd0) begin
            exp_out  = 5'd0;
            frac_out = 10'd0;
        end else if (exp_norm >= 7'sd31) begin
            exp_out  = 5'd31;
            frac_out = 10'd0;
        end else begin
            exp_out  = exp_norm[4:0];
            frac_out = norm[23:14] + {9'd0, norm[13]};
        end
        y_w = {res_s, exp_out, frac_out};
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) y_out <= 16'd0;
        else        y_out <= y_w;
    end
endmodule
