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

module viterbi_acs4 (
    input  logic        clk,
    input  logic        rst_n,
    input  logic [7:0]  bm0, bm1, bm2, bm3,
    output logic [3:0]  dec_out,
    output logic [11:0] min_pm_out,
    output logic [1:0]  best_st_out
);
    logic [7:0]  bm_r [0:3];
    logic [11:0] pm   [0:3];

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            for (int i = 0; i < 4; i++) bm_r[i] <= 8'd0;
        end else begin
            bm_r[0] <= bm0; bm_r[1] <= bm1; bm_r[2] <= bm2; bm_r[3] <= bm3;
        end
    end

    logic [11:0] cand_a [0:3], cand_b [0:3], next_raw [0:3], next_norm [0:3];
    logic [3:0]  dec_w;
    logic [11:0] min01, min23, min_all;
    logic [1:0]  st01, st23, best_st_w;

    always_comb begin
        // Butterfly transitions for K=3 (4-state) trellis
        cand_a[0] = pm[0] + {4'd0, bm_r[0]};
        cand_b[0] = pm[1] + {4'd0, bm_r[3]};
        cand_a[1] = pm[2] + {4'd0, bm_r[1]};
        cand_b[1] = pm[3] + {4'd0, bm_r[2]};
        cand_a[2] = pm[0] + {4'd0, bm_r[3]};
        cand_b[2] = pm[1] + {4'd0, bm_r[0]};
        cand_a[3] = pm[2] + {4'd0, bm_r[2]};
        cand_b[3] = pm[3] + {4'd0, bm_r[1]};

        for (int s = 0; s < 4; s++) begin
            dec_w[s]    = (cand_b[s] < cand_a[s]);
            next_raw[s] = dec_w[s] ? cand_b[s] : cand_a[s];
        end

        if (next_raw[0] <= next_raw[1]) begin min01 = next_raw[0]; st01 = 2'd0; end
        else                            begin min01 = next_raw[1]; st01 = 2'd1; end
        if (next_raw[2] <= next_raw[3]) begin min23 = next_raw[2]; st23 = 2'd2; end
        else                            begin min23 = next_raw[3]; st23 = 2'd3; end
        if (min01 <= min23) begin min_all = min01; best_st_w = st01; end
        else                begin min_all = min23; best_st_w = st23; end

        for (int s = 0; s < 4; s++) begin
            next_norm[s] = next_raw[s] - min_all;
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            for (int s = 0; s < 4; s++) pm[s] <= 12'd0;
            dec_out <= 4'd0; min_pm_out <= 12'd0; best_st_out <= 2'd0;
        end else begin
            for (int s = 0; s < 4; s++) pm[s] <= next_norm[s];
            dec_out     <= dec_w;
            min_pm_out  <= min_all;
            best_st_out <= best_st_w;
        end
    end
endmodule
