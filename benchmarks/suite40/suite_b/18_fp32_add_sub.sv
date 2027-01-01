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

module fp32_add_sub (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        sub_in,
    input  logic [31:0] a_in,
    input  logic [31:0] b_in,
    output logic [31:0] y_out
);
    logic        sub_r;
    logic [31:0] a_r, b_r;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            sub_r <= 1'b0; a_r <= 32'd0; b_r <= 32'd0;
        end else begin
            sub_r <= sub_in; a_r <= a_in; b_r <= b_in;
        end
    end

    logic [31:0] y_w;

    always_comb begin
        logic        sa, sb, sb_eff, swap, big_s, sml_s, eff_sub;
        logic [7:0]  ea, eb, big_e, sml_e, ediff;
        logic [23:0] ma, mb, big_m, sml_m;
        logic [4:0]  sh;
        logic [26:0] big_ext, sml_ext, sml_sh;
        logic [27:0] sum_m;
        logic [4:0]  lzd;
        logic [27:0] norm_m;
        logic signed [9:0] exp_n;
        logic [23:0] frac_rnd;
        logic        round_up;

        sa     = a_r[31]; ea = a_r[30:23]; ma = {|ea, a_r[22:0]};
        sb     = b_r[31]; eb = b_r[30:23]; mb = {|eb, b_r[22:0]};
        sb_eff = sb ^ sub_r;

        swap = (eb > ea) || ((eb == ea) && (mb > ma));
        if (swap) begin
            big_s = sb_eff; big_e = eb; big_m = mb;
            sml_s = sa;     sml_e = ea; sml_m = ma;
        end else begin
            big_s = sa;     big_e = ea; big_m = ma;
            sml_s = sb_eff; sml_e = eb; sml_m = mb;
        end

        ediff   = big_e - sml_e;
        sh      = (ediff > 8'd27) ? 5'd27 : ediff[4:0];
        big_ext = {big_m, 3'b000};
        sml_ext = {sml_m, 3'b000};
        sml_sh  = sml_ext >> sh;
        eff_sub = big_s ^ sml_s;

        sum_m = eff_sub ? ({1'b0, big_ext} - {1'b0, sml_sh})
                        : ({1'b0, big_ext} + {1'b0, sml_sh});

        lzd = 5'd27;
        for (int i = 0; i < 28; i++) begin
            if (sum_m[i]) lzd = 5'd27 - i[4:0];
        end

        norm_m   = sum_m << lzd;
        exp_n    = $signed({2'b00, big_e}) + 10'sd1 - $signed({5'd0, lzd});
        round_up = norm_m[3] && (norm_m[2] | norm_m[1] | norm_m[0] | norm_m[4]);
        frac_rnd = {1'b0, norm_m[26:4]} + {23'd0, round_up};

        if (sum_m == 28'd0 || exp_n <= 10'sd0) begin
            y_w = {big_s, 31'd0};
        end else if (exp_n >= 10'sd255) begin
            y_w = {big_s, 8'hFF, 23'd0};
        end else if (frac_rnd[23]) begin
            y_w = {big_s, exp_n[7:0] + 8'd1, frac_rnd[22:0]};
        end else begin
            y_w = {big_s, exp_n[7:0], frac_rnd[22:0]};
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) y_out <= 32'd0;
        else        y_out <= y_w;
    end
endmodule
