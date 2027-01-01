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

module scoreboard_ooo8 (
    input  logic       clk,
    input  logic       rst_n,
    input  logic       alloc_vld,
    input  logic [5:0] alloc_s1, alloc_s2, alloc_dst,
    input  logic       alloc_r1, alloc_r2,
    input  logic       wb_vld,
    input  logic [5:0] wb_tag,
    output logic       issue_vld,
    output logic [2:0] issue_idx,
    output logic [5:0] issue_dst,
    output logic       queue_full
);
    logic [7:0] vld;
    logic [7:0] rdy1, rdy2;
    logic [5:0] tag1 [0:7];
    logic [5:0] tag2 [0:7];
    logic [5:0] dst  [0:7];
    logic [7:0] age_mat [0:7]; // age_mat[i][j]=1 => entry i is older than entry j

    logic [7:0] wake1, wake2, ready_now, oldest_vec;
    logic [2:0] free_idx, iss_idx_w;
    logic       has_free, any_ready;

    always_comb begin
        for (int i = 0; i < 8; i++) begin
            wake1[i]     = rdy1[i] || (wb_vld && (tag1[i] == wb_tag));
            wake2[i]     = rdy2[i] || (wb_vld && (tag2[i] == wb_tag));
            ready_now[i] = vld[i] && wake1[i] && wake2[i];
        end

        // Oldest-first matrix select: i wins iff ready_now[i] and no j!=i is both ready and older
        for (int i = 0; i < 8; i++) begin
            logic blocked;
            blocked = 1'b0;
            for (int j = 0; j < 8; j++) begin
                if (i != j && ready_now[j] && age_mat[j][i]) blocked = 1'b1;
            end
            oldest_vec[i] = ready_now[i] && !blocked;
        end

        any_ready = |oldest_vec;
        iss_idx_w = 3'd0;
        for (int i = 7; i >= 0; i--) if (oldest_vec[i]) iss_idx_w = i[2:0];

        has_free = |(~vld);
        free_idx = 3'd0;
        for (int i = 7; i >= 0; i--) if (!vld[i]) free_idx = i[2:0];
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            vld <= 8'd0; rdy1 <= 8'd0; rdy2 <= 8'd0;
            issue_vld <= 1'b0; issue_idx <= 3'd0; issue_dst <= 6'd0; queue_full <= 1'b0;
            for (int i = 0; i < 8; i++) begin
                tag1[i] <= 6'd0; tag2[i] <= 6'd0; dst[i] <= 6'd0;
                age_mat[i] <= 8'd0;
            end
        end else begin
            issue_vld  <= any_ready;
            issue_idx  <= iss_idx_w;
            issue_dst  <= dst[iss_idx_w];
            queue_full <= !has_free;

            for (int i = 0; i < 8; i++) begin
                rdy1[i] <= wake1[i];
                rdy2[i] <= wake2[i];
                if (any_ready && oldest_vec[i]) begin
                    vld[i] <= 1'b0;
                end
            end

            if (alloc_vld && has_free) begin
                vld[free_idx]  <= 1'b1;
                tag1[free_idx] <= alloc_s1;
                tag2[free_idx] <= alloc_s2;
                dst[free_idx]  <= alloc_dst;
                rdy1[free_idx] <= alloc_r1 || (wb_vld && (alloc_s1 == wb_tag));
                rdy2[free_idx] <= alloc_r2 || (wb_vld && (alloc_s2 == wb_tag));
                // Newly allocated entry is younger than all currently valid entries
                age_mat[free_idx] <= 8'd0;
                for (int i = 0; i < 8; i++) begin
                    if (i[2:0] != free_idx) age_mat[i][free_idx] <= vld[i];
                end
            end
        end
    end
endmodule
