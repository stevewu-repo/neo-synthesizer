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

module lpm_trie_ipv4 (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        wr_en,
    input  logic [3:0]  wr_idx,
    input  logic [31:0] wr_prefix,
    input  logic [31:0] wr_mask,
    input  logic [4:0]  wr_plen,
    input  logic [3:0]  wr_nhop,
    input  logic [31:0] ip_in,
    output logic        hit_out,
    output logic [3:0]  nhop_out,
    output logic [4:0]  plen_out
);
    logic [31:0] pref_mem [0:15];
    logic [31:0] mask_mem [0:15];
    logic [4:0]  plen_mem [0:15];
    logic [3:0]  nhop_mem [0:15];
    logic [15:0] vld_mem;
    logic [31:0] ip_r;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            ip_r    <= 32'd0;
            vld_mem <= 16'd0;
            for (int i = 0; i < 16; i++) begin
                pref_mem[i] <= 32'd0; mask_mem[i] <= 32'd0;
                plen_mem[i] <= 5'd0;  nhop_mem[i] <= 4'd0;
            end
        end else begin
            ip_r <= ip_in;
            if (wr_en) begin
                vld_mem[wr_idx]  <= 1'b1;
                pref_mem[wr_idx] <= wr_prefix;
                mask_mem[wr_idx] <= wr_mask;
                plen_mem[wr_idx] <= wr_plen;
                nhop_mem[wr_idx] <= wr_nhop;
            end
        end
    end

    logic [15:0] hit_vec;
    logic [5:0]  s0_key [0:15];
    logic [3:0]  s0_hop [0:15];
    logic [5:0]  s1_key [0:7];  logic [3:0] s1_hop [0:7];
    logic [5:0]  s2_key [0:3];  logic [3:0] s2_hop [0:3];
    logic [5:0]  s3_key [0:1];  logic [3:0] s3_hop [0:1];
    logic [5:0]  best_key;      logic [3:0] best_hop;

    always_comb begin
        for (int i = 0; i < 16; i++) begin
            hit_vec[i] = vld_mem[i] && (((ip_r ^ pref_mem[i]) & mask_mem[i]) == 32'd0);
            s0_key[i]  = hit_vec[i] ? {1'b1, plen_mem[i]} : 6'd0;
            s0_hop[i]  = nhop_mem[i];
        end
        for (int i = 0; i < 8; i++) begin
            if (s0_key[2*i] >= s0_key[2*i+1]) begin s1_key[i] = s0_key[2*i]; s1_hop[i] = s0_hop[2*i]; end
            else                              begin s1_key[i] = s0_key[2*i+1]; s1_hop[i] = s0_hop[2*i+1]; end
        end
        for (int i = 0; i < 4; i++) begin
            if (s1_key[2*i] >= s1_key[2*i+1]) begin s2_key[i] = s1_key[2*i]; s2_hop[i] = s1_hop[2*i]; end
            else                              begin s2_key[i] = s1_key[2*i+1]; s2_hop[i] = s1_hop[2*i+1]; end
        end
        for (int i = 0; i < 2; i++) begin
            if (s2_key[2*i] >= s2_key[2*i+1]) begin s3_key[i] = s2_key[2*i]; s3_hop[i] = s2_hop[2*i]; end
            else                              begin s3_key[i] = s2_key[2*i+1]; s3_hop[i] = s2_hop[2*i+1]; end
        end
        if (s3_key[0] >= s3_key[1]) begin best_key = s3_key[0]; best_hop = s3_hop[0]; end
        else                        begin best_key = s3_key[1]; best_hop = s3_hop[1]; end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            hit_out <= 1'b0; nhop_out <= 4'd0; plen_out <= 5'd0;
        end else begin
            hit_out  <= best_key[5];
            nhop_out <= best_hop;
            plen_out <= best_key[4:0];
        end
    end
endmodule
