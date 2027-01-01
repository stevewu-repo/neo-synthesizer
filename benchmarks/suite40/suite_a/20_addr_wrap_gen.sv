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

module addr_wrap_gen (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        dummy_in,
    input  logic [15:0] h0, h1, h2, h3,
    input  logic [15:0] base_in, c_bias, w_bias,
    input  logic [5:0]  bank_in,
    input  logic [15:0] last_addr_in,
    output logic [15:0] addr_out,
    output logic [15:0] addr_m1_out,
    output logic        changed_out
);
    logic        dummy_r;
    logic [15:0] h0_r, h1_r, h2_r, h3_r, base_r, cb_r, wb_r, last_r;
    logic [5:0]  bank_r;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            dummy_r <= 1'b0; bank_r <= 6'd0;
            h0_r <= 16'd0; h1_r <= 16'd0; h2_r <= 16'd0; h3_r <= 16'd0;
            base_r <= 16'd0; cb_r <= 16'd0; wb_r <= 16'd0; last_r <= 16'd0;
        end else begin
            dummy_r <= dummy_in; bank_r <= bank_in;
            h0_r <= h0; h1_r <= h1; h2_r <= h2; h3_r <= h3;
            base_r <= base_in; cb_r <= c_bias; wb_r <= w_bias; last_r <= last_addr_in;
        end
    end

    logic [15:0] h_sum;
    logic [16:0] addr_sum, limit, addr_wrap;
    logic        is_wrap, is_m1_wrap;
    logic [15:0] addr_w, addr_m1, addr_m1_w;

    assign h_sum      = h0_r + h1_r + h2_r + h3_r;
    assign addr_sum   = {1'b0, base_r} + {1'b0, cb_r} + {1'b0, h_sum} + {1'b0, wb_r};
    assign limit      = {1'b0, bank_r, 10'd0};
    assign is_wrap    = (addr_sum >= limit);
    assign addr_wrap  = addr_sum - limit;
    assign addr_w     = dummy_r ? 16'hFFFF : (is_wrap ? addr_wrap[15:0] : addr_sum[15:0]);
    assign addr_m1    = addr_w - 16'd1;
    assign is_m1_wrap = ({1'b0, addr_m1} >= limit);
    assign addr_m1_w  = is_m1_wrap ? {bank_r, 10'h3FF} : addr_m1;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            addr_out <= 16'd0; addr_m1_out <= 16'd0; changed_out <= 1'b0;
        end else begin
            addr_out    <= addr_w;
            addr_m1_out <= addr_m1_w;
            changed_out <= (addr_w != last_r);
        end
    end
endmodule
