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

module cache_tag_4way (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        req_vld,
    input  logic        req_wr,
    input  logic [3:0]  set_idx,
    input  logic [19:0] tag_in,
    input  logic        dirty_in,
    output logic        hit_out,
    output logic [1:0]  hit_way,
    output logic [1:0]  victim_way,
    output logic        victim_dirty
);
    logic        vld_r, wr_r, dirty_r;
    logic [3:0]  idx_r;
    logic [19:0] tag_r;

    logic [19:0] tag_mem   [0:15][0:3];
    logic [3:0]  valid_mem [0:15];
    logic [3:0]  dirty_mem [0:15];
    logic [2:0]  plru_mem  [0:15];

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            vld_r <= 1'b0; wr_r <= 1'b0; dirty_r <= 1'b0; idx_r <= 4'd0; tag_r <= 20'd0;
        end else begin
            vld_r <= req_vld; wr_r <= req_wr; dirty_r <= dirty_in; idx_r <= set_idx; tag_r <= tag_in;
        end
    end

    logic [3:0] way_hit;
    logic       any_hit;
    logic [1:0] hway, vway;
    logic [2:0] cur_plru, nxt_plru;

    always_comb begin
        for (int w = 0; w < 4; w++) begin
            way_hit[w] = valid_mem[idx_r][w] && (tag_mem[idx_r][w] == tag_r);
        end
        any_hit = |way_hit;
        if      (way_hit[0]) hway = 2'd0;
        else if (way_hit[1]) hway = 2'd1;
        else if (way_hit[2]) hway = 2'd2;
        else                 hway = 2'd3;

        cur_plru = plru_mem[idx_r];
        if (!valid_mem[idx_r][0])      vway = 2'd0;
        else if (!valid_mem[idx_r][1]) vway = 2'd1;
        else if (!valid_mem[idx_r][2]) vway = 2'd2;
        else if (!valid_mem[idx_r][3]) vway = 2'd3;
        else                           vway = {cur_plru[0], cur_plru[0] ? cur_plru[2] : cur_plru[1]};

        nxt_plru = cur_plru;
        if (any_hit) begin
            nxt_plru[0] = ~hway[1];
            if (!hway[1]) nxt_plru[1] = ~hway[0];
            else          nxt_plru[2] = ~hway[0];
        end else if (wr_r) begin
            nxt_plru[0] = ~vway[1];
            if (!vway[1]) nxt_plru[1] = ~vway[0];
            else          nxt_plru[2] = ~vway[0];
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            hit_out <= 1'b0; hit_way <= 2'd0; victim_way <= 2'd0; victim_dirty <= 1'b0;
            for (int s = 0; s < 16; s++) begin
                valid_mem[s] <= 4'd0; dirty_mem[s] <= 4'd0; plru_mem[s] <= 3'd0;
                for (int w = 0; w < 4; w++) tag_mem[s][w] <= 20'd0;
            end
        end else begin
            hit_out      <= vld_r && any_hit;
            hit_way      <= hway;
            victim_way   <= vway;
            victim_dirty <= dirty_mem[idx_r][vway] && valid_mem[idx_r][vway];
            if (vld_r) begin
                plru_mem[idx_r] <= nxt_plru;
                if (wr_r && !any_hit) begin
                    tag_mem[idx_r][vway]   <= tag_r;
                    valid_mem[idx_r][vway] <= 1'b1;
                    dirty_mem[idx_r][vway] <= dirty_r;
                end else if (wr_r && any_hit) begin
                    dirty_mem[idx_r][hway] <= dirty_mem[idx_r][hway] | dirty_r;
                end
            end
        end
    end
endmodule
