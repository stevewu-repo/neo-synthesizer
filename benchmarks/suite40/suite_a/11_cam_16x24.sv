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

module cam_16x24 (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        wr_en,
    input  logic [3:0]  wr_idx,
    input  logic [23:0] wr_key,
    input  logic [23:0] wr_mask,
    input  logic [23:0] lookup_key,
    output logic        hit_out,
    output logic [3:0]  hit_idx,
    output logic [4:0]  match_cnt
);
    logic        wr_r;
    logic [3:0]  widx_r;
    logic [23:0] wkey_r, wmask_r, lkey_r;
    logic [23:0] keys [0:15];
    logic [23:0] masks [0:15];
    logic [15:0] valid;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            wr_r <= 1'b0; widx_r <= 4'd0; wkey_r <= 24'd0; wmask_r <= 24'd0; lkey_r <= 24'd0;
        end else begin
            wr_r <= wr_en; widx_r <= wr_idx; wkey_r <= wr_key; wmask_r <= wr_mask; lkey_r <= lookup_key;
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            valid <= 16'd0;
            for (int i = 0; i < 16; i++) begin
                keys[i]  <= 24'd0;
                masks[i] <= 24'd0;
            end
        end else if (wr_r) begin
            keys[widx_r]  <= wkey_r;
            masks[widx_r] <= wmask_r;
            valid[widx_r] <= 1'b1;
        end
    end

    logic [15:0] match_vec;
    logic        hit_w;
    logic [3:0]  idx_w;
    logic [4:0]  cnt_w;

    always_comb begin
        for (int i = 0; i < 16; i++) begin
            match_vec[i] = valid[i] && (((lkey_r ^ keys[i]) & ~masks[i]) == 24'd0);
        end
        hit_w = |match_vec;
        idx_w = 4'd0;
        for (int i = 15; i >= 0; i--) begin
            if (match_vec[i]) idx_w = i[3:0];
        end
        cnt_w = 5'd0;
        for (int i = 0; i < 16; i++) cnt_w = cnt_w + {4'd0, match_vec[i]};
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            hit_out <= 1'b0; hit_idx <= 4'd0; match_cnt <= 5'd0;
        end else begin
            hit_out <= hit_w; hit_idx <= idx_w; match_cnt <= cnt_w;
        end
    end
endmodule
