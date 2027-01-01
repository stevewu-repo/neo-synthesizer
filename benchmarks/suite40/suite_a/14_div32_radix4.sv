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

module div32_radix4 (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        start_in,
    input  logic [31:0] dividend_in,
    input  logic [31:0] divisor_in,
    output logic [31:0] quot_out,
    output logic [31:0] rem_out,
    output logic        done_out
);
    logic        busy;
    logic [3:0]  step_cnt;
    logic [31:0] div_r, q_r;
    logic [32:0] rem_r;

    logic [32:0] r1_sh, r1_sub, r1_next;
    logic [32:0] r2_sh, r2_sub, r2_next;
    logic        b1, b2;

    assign r1_sh   = {rem_r[31:0], q_r[31]};
    assign r1_sub  = r1_sh - {1'b0, div_r};
    assign b1      = ~r1_sub[32];
    assign r1_next = b1 ? r1_sub : r1_sh;

    assign r2_sh   = {r1_next[31:0], q_r[30]};
    assign r2_sub  = r2_sh - {1'b0, div_r};
    assign b2      = ~r2_sub[32];
    assign r2_next = b2 ? r2_sub : r2_sh;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            busy <= 1'b0; step_cnt <= 4'd0; div_r <= 32'd1;
            q_r <= 32'd0; rem_r <= 33'd0; done_out <= 1'b0;
        end else if (start_in) begin
            busy <= 1'b1; step_cnt <= 4'd15; div_r <= divisor_in;
            q_r <= dividend_in; rem_r <= 33'd0; done_out <= 1'b0;
        end else if (busy) begin
            rem_r <= r2_next;
            q_r   <= {q_r[29:0], b1, b2};
            if (step_cnt == 4'd0) begin
                busy <= 1'b0;
                done_out <= 1'b1;
            end else begin
                step_cnt <= step_cnt - 4'd1;
                done_out <= 1'b0;
            end
        end else begin
            done_out <= 1'b0;
        end
    end
    assign quot_out = q_r;
    assign rem_out  = rem_r[31:0];
endmodule
