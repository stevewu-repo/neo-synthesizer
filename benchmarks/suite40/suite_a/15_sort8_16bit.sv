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

module sort8_16bit (
    input  logic        clk,
    input  logic        rst_n,
    input  logic [15:0] d_in  [0:7],
    output logic [15:0] d_out [0:7]
);
    logic [15:0] r0 [0:7];
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            for (int i = 0; i < 8; i++) r0[i] <= 16'd0;
        end else begin
            for (int i = 0; i < 8; i++) r0[i] <= d_in[i];
        end
    end

    logic [15:0] s1 [0:7], s2 [0:7], s3 [0:7], s4 [0:7], s5 [0:7], s6 [0:7];

    always_comb begin
        // Stage 1: pairs (0,1) asc, (2,3) desc, (4,5) asc, (6,7) desc
        s1[0] = (r0[0] < r0[1]) ? r0[0] : r0[1]; s1[1] = (r0[0] < r0[1]) ? r0[1] : r0[0];
        s1[2] = (r0[2] > r0[3]) ? r0[2] : r0[3]; s1[3] = (r0[2] > r0[3]) ? r0[3] : r0[2];
        s1[4] = (r0[4] < r0[5]) ? r0[4] : r0[5]; s1[5] = (r0[4] < r0[5]) ? r0[5] : r0[4];
        s1[6] = (r0[6] > r0[7]) ? r0[6] : r0[7]; s1[7] = (r0[6] > r0[7]) ? r0[7] : r0[6];

        // Stage 2: (0,2),(1,3) asc; (4,6),(5,7) desc
        s2[0] = (s1[0] < s1[2]) ? s1[0] : s1[2]; s2[2] = (s1[0] < s1[2]) ? s1[2] : s1[0];
        s2[1] = (s1[1] < s1[3]) ? s1[1] : s1[3]; s2[3] = (s1[1] < s1[3]) ? s1[3] : s1[1];
        s2[4] = (s1[4] > s1[6]) ? s1[4] : s1[6]; s2[6] = (s1[4] > s1[6]) ? s1[6] : s1[4];
        s2[5] = (s1[5] > s1[7]) ? s1[5] : s1[7]; s2[7] = (s1[5] > s1[7]) ? s1[7] : s1[5];

        // Stage 3: (0,1),(2,3) asc; (4,5),(6,7) desc
        s3[0] = (s2[0] < s2[1]) ? s2[0] : s2[1]; s3[1] = (s2[0] < s2[1]) ? s2[1] : s2[0];
        s3[2] = (s2[2] < s2[3]) ? s2[2] : s2[3]; s3[3] = (s2[2] < s2[3]) ? s2[3] : s2[2];
        s3[4] = (s2[4] > s2[5]) ? s2[4] : s2[5]; s3[5] = (s2[4] > s2[5]) ? s2[5] : s2[4];
        s3[6] = (s2[6] > s2[7]) ? s2[6] : s2[7]; s3[7] = (s2[6] > s2[7]) ? s2[7] : s2[6];

        // Stage 4: (0,4),(1,5),(2,6),(3,7) asc
        for (int i = 0; i < 4; i++) begin
            s4[i]   = (s3[i] < s3[i+4]) ? s3[i]   : s3[i+4];
            s4[i+4] = (s3[i] < s3[i+4]) ? s3[i+4] : s3[i];
        end

        // Stage 5: (0,2),(1,3),(4,6),(5,7) asc
        s5[0] = (s4[0] < s4[2]) ? s4[0] : s4[2]; s5[2] = (s4[0] < s4[2]) ? s4[2] : s4[0];
        s5[1] = (s4[1] < s4[3]) ? s4[1] : s4[3]; s5[3] = (s4[1] < s4[3]) ? s4[3] : s4[1];
        s5[4] = (s4[4] < s4[6]) ? s4[4] : s4[6]; s5[6] = (s4[4] < s4[6]) ? s4[6] : s4[4];
        s5[5] = (s4[5] < s4[7]) ? s4[5] : s4[7]; s5[7] = (s4[5] < s4[7]) ? s4[7] : s4[5];

        // Stage 6: (0,1),(2,3),(4,5),(6,7) asc
        for (int i = 0; i < 8; i += 2) begin
            s6[i]   = (s5[i] < s5[i+1]) ? s5[i]   : s5[i+1];
            s6[i+1] = (s5[i] < s5[i+1]) ? s5[i+1] : s5[i];
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            for (int i = 0; i < 8; i++) d_out[i] <= 16'd0;
        end else begin
            for (int i = 0; i < 8; i++) d_out[i] <= s6[i];
        end
    end
endmodule
