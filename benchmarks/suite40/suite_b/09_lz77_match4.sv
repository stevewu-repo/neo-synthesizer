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

module lz77_match4 (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        push_en,
    input  logic [7:0]  push_byte,
    input  logic [31:0] lookahead_in,
    output logic        match_vld,
    output logic [2:0]  match_dist,
    output logic [2:0]  match_len
);
    logic [7:0]  win [0:10];
    logic [31:0] la_r;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            for (int i = 0; i < 11; i++) win[i] <= 8'd0;
            la_r <= 32'd0;
        end else begin
            la_r <= lookahead_in;
            if (push_en) begin
                win[0] <= push_byte;
                for (int i = 1; i < 11; i++) win[i] <= win[i-1];
            end
        end
    end

    logic [2:0] len_cand [0:7];
    logic [2:0] l1_len [0:3], l1_idx [0:3];
    logic [2:0] l2_len [0:1], l2_idx [0:1];
    logic [2:0] best_len, best_idx;

    always_comb begin
        for (int p = 0; p < 8; p++) begin
            logic m0, m1, m2, m3;
            m0 = (win[p]   == la_r[7:0]);
            m1 = (win[p+1] == la_r[15:8]);
            m2 = (win[p+2] == la_r[23:16]);
            m3 = (win[p+3] == la_r[31:24]);
            if (!m0)      len_cand[p] = 3'd0;
            else if (!m1) len_cand[p] = 3'd1;
            else if (!m2) len_cand[p] = 3'd2;
            else if (!m3) len_cand[p] = 3'd3;
            else          len_cand[p] = 3'd4;
        end

        for (int k = 0; k < 4; k++) begin
            if (len_cand[2*k] >= len_cand[2*k+1]) begin
                l1_len[k] = len_cand[2*k];   l1_idx[k] = 3'(2*k);
            end else begin
                l1_len[k] = len_cand[2*k+1]; l1_idx[k] = 3'(2*k+1);
            end
        end
        for (int k = 0; k < 2; k++) begin
            if (l1_len[2*k] >= l1_len[2*k+1]) begin
                l2_len[k] = l1_len[2*k];   l2_idx[k] = l1_idx[2*k];
            end else begin
                l2_len[k] = l1_len[2*k+1]; l2_idx[k] = l1_idx[2*k+1];
            end
        end
        if (l2_len[0] >= l2_len[1]) begin
            best_len = l2_len[0]; best_idx = l2_idx[0];
        end else begin
            best_len = l2_len[1]; best_idx = l2_idx[1];
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            match_vld <= 1'b0; match_dist <= 3'd0; match_len <= 3'd0;
        end else begin
            match_vld  <= (best_len >= 3'd2);
            match_dist <= best_idx;
            match_len  <= best_len;
        end
    end
endmodule
