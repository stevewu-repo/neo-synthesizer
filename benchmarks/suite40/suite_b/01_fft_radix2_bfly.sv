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

module fft_radix2_bfly (
    input  logic               clk,
    input  logic               rst_n,
    input  logic signed [15:0] ar_in, ai_in,
    input  logic signed [15:0] br_in, bi_in,
    input  logic signed [15:0] wr_in, wi_in,
    output logic signed [15:0] yr0_out, yi0_out,
    output logic signed [15:0] yr1_out, yi1_out
);
    logic signed [15:0] ar, ai, br, bi, wr, wi;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            ar <= 16'sd0; ai <= 16'sd0; br <= 16'sd0; bi <= 16'sd0; wr <= 16'sd0; wi <= 16'sd0;
        end else begin
            ar <= ar_in; ai <= ai_in; br <= br_in; bi <= bi_in; wr <= wr_in; wi <= wi_in;
        end
    end

    logic signed [31:0] p_rr, p_ii, p_ri, p_ir;
    logic signed [32:0] tr_full, ti_full;
    logic signed [17:0] tr_q15, ti_q15, ar_e, ai_e;
    logic signed [17:0] sum_r, sum_i, diff_r, diff_i;

    assign p_rr    = br * wr;
    assign p_ii    = bi * wi;
    assign p_ri    = br * wi;
    assign p_ir    = bi * wr;
    assign tr_full = {{1{p_rr[31]}}, p_rr} - {{1{p_ii[31]}}, p_ii} + 33'sd16384;
    assign ti_full = {{1{p_ri[31]}}, p_ri} + {{1{p_ir[31]}}, p_ir} + 33'sd16384;
    assign tr_q15  = tr_full[32:15];
    assign ti_q15  = ti_full[32:15];
    assign ar_e    = {{2{ar[15]}}, ar};
    assign ai_e    = {{2{ai[15]}}, ai};

    assign sum_r   = ar_e + tr_q15;
    assign sum_i   = ai_e + ti_q15;
    assign diff_r  = ar_e - tr_q15;
    assign diff_i  = ai_e - ti_q15;

    function automatic logic signed [15:0] sat16(input logic signed [17:0] v);
        if (v > 18'sd32767)       sat16 = 16'sd32767;
        else if (v < -18'sd32768) sat16 = -16'sd32768;
        else                      sat16 = v[15:0];
    endfunction

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            yr0_out <= 16'sd0; yi0_out <= 16'sd0; yr1_out <= 16'sd0; yi1_out <= 16'sd0;
        end else begin
            yr0_out <= sat16(sum_r);
            yi0_out <= sat16(sum_i);
            yr1_out <= sat16(diff_r);
            yi1_out <= sat16(diff_i);
        end
    end
endmodule
