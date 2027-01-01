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

module fsm_axi_ctrl (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        cmd_vld,
    input  logic [31:0] cmd_base,
    input  logic [15:0] cmd_len,
    input  logic [7:0]  cmd_burst,
    input  logic        axi_ready,
    input  logic        resp_vld,
    output logic        axi_vld,
    output logic [31:0] axi_addr,
    output logic [7:0]  axi_len,
    output logic        busy_out,
    output logic        err_out
);
    typedef enum logic [2:0] {IDLE, CHECK, ISSUE, WAIT_CR, DRAIN, DONE_ST, ERR_ST} state_t;
    state_t      st, st_n;
    logic [31:0] cur_addr, cur_addr_n;
    logic [15:0] rem_beats, rem_beats_n;
    logic [7:0]  max_burst, cur_blen;
    logic [4:0]  credits, credits_n;
    logic [11:0] page_rem;

    assign page_rem = 12'd4096 - cur_addr[11:0];

    always_comb begin
        logic [15:0] page_beats, cap1, cap2;
        page_beats  = {8'd0, page_rem[11:4]};
        cap1        = (rem_beats < {8'd0, max_burst}) ? rem_beats : {8'd0, max_burst};
        cap2        = (page_beats != 16'd0 && page_beats < cap1) ? page_beats : cap1;
        cur_blen    = (cap2 > 16'd0) ? (cap2[7:0] - 8'd1) : 8'd0;

        st_n        = st;
        cur_addr_n  = cur_addr;
        rem_beats_n = rem_beats;
        credits_n   = credits + (resp_vld ? 5'd1 : 5'd0);
        axi_vld     = 1'b0;
        axi_addr    = cur_addr;
        axi_len     = cur_blen;

        case (st)
            IDLE: if (cmd_vld) begin
                cur_addr_n  = cmd_base;
                rem_beats_n = cmd_len;
                st_n        = (cmd_len == 16'd0 || cmd_burst == 8'd0) ? ERR_ST : CHECK;
            end
            CHECK: begin
                if (rem_beats == 16'd0) st_n = DRAIN;
                else if (credits == 5'd0) st_n = WAIT_CR;
                else st_n = ISSUE;
            end
            WAIT_CR: if (credits != 5'd0) st_n = ISSUE;
            ISSUE: begin
                axi_vld = 1'b1;
                if (axi_ready) begin
                    cur_addr_n  = cur_addr + {20'd0, cur_blen + 8'd1, 4'd0};
                    rem_beats_n = rem_beats - {8'd0, cur_blen + 8'd1};
                    credits_n   = credits - 5'd1 + (resp_vld ? 5'd1 : 5'd0);
                    st_n        = (rem_beats <= {8'd0, cur_blen + 8'd1}) ? DRAIN : CHECK;
                end
            end
            DRAIN:   if (credits == 5'd16) st_n = DONE_ST;
            DONE_ST: st_n = IDLE;
            ERR_ST:  st_n = IDLE;
            default: st_n = IDLE;
        endcase
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            st <= IDLE; cur_addr <= 32'd0; rem_beats <= 16'd0;
            max_burst <= 8'd16; credits <= 5'd16;
            busy_out <= 1'b0; err_out <= 1'b0;
        end else begin
            st        <= st_n;
            cur_addr  <= cur_addr_n;
            rem_beats <= rem_beats_n;
            credits   <= credits_n;
            if (st == IDLE && cmd_vld) max_burst <= cmd_burst;
            busy_out  <= (st_n != IDLE);
            err_out   <= (st_n == ERR_ST);
        end
    end
endmodule
