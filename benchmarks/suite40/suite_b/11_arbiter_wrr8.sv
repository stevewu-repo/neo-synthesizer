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

module arbiter_wrr8 (
    input  logic       clk,
    input  logic       rst_n,
    input  logic [7:0] req_in,
    input  logic [3:0] weight_in [0:7],
    output logic [7:0] gnt_out,
    output logic [2:0] gnt_id_out,
    output logic       gnt_vld_out
);
    logic [7:0] req_r;
    logic [3:0] cred [0:7];
    logic [3:0] age  [0:7];
    logic [2:0] ptr;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) req_r <= 8'd0;
        else        req_r <= req_in;
    end

    logic [7:0] has_cred, aged_req, elig_req, mask_hi, masked_req;
    logic [7:0] gnt_masked, gnt_unmasked, gnt_w;
    logic [2:0] gnt_id_w;
    logic       any_aged, any_cred, reload_creds;

    always_comb begin
        for (int i = 0; i < 8; i++) begin
            has_cred[i] = (cred[i] != 4'd0);
            aged_req[i] = req_r[i] && (age[i] == 4'd15);
        end
        any_aged     = |aged_req;
        any_cred     = |(req_r & has_cred);
        reload_creds = (|req_r) && !any_cred;
        elig_req     = any_aged ? aged_req : (any_cred ? (req_r & has_cred) : req_r);

        mask_hi    = 8'hFF << ptr;
        masked_req = elig_req & mask_hi;

        gnt_masked   = masked_req & (~masked_req + 8'd1);
        gnt_unmasked = elig_req   & (~elig_req   + 8'd1);
        gnt_w        = (|masked_req) ? gnt_masked : gnt_unmasked;

        gnt_id_w = 3'd0;
        for (int i = 7; i >= 0; i--) begin
            if (gnt_w[i]) gnt_id_w = i[2:0];
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            ptr <= 3'd0;
            gnt_out <= 8'd0; gnt_id_out <= 3'd0; gnt_vld_out <= 1'b0;
            for (int i = 0; i < 8; i++) begin
                cred[i] <= 4'd1;
                age[i]  <= 4'd0;
            end
        end else begin
            gnt_out     <= gnt_w;
            gnt_id_out  <= gnt_id_w;
            gnt_vld_out <= |gnt_w;
            if (|gnt_w) ptr <= gnt_id_w + 3'd1;
            for (int i = 0; i < 8; i++) begin
                if (reload_creds) begin
                    cred[i] <= (weight_in[i] == 4'd0) ? 4'd1 : weight_in[i];
                end else if (gnt_w[i] && cred[i] != 4'd0) begin
                    cred[i] <= cred[i] - 4'd1;
                end
                if (gnt_w[i] || !req_r[i]) age[i] <= 4'd0;
                else if (age[i] != 4'd15)  age[i] <= age[i] + 4'd1;
            end
        end
    end
endmodule
