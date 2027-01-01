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

module huffman_dec8 (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        dec_en,
    input  logic        refill_en,
    input  logic [15:0] refill_data,
    input  logic [7:0]  first_code [0:7],
    input  logic [7:0]  base_idx   [0:7],
    output logic        sym_vld,
    output logic [7:0]  sym_idx_out,
    output logic [3:0]  code_len_out,
    output logic        need_refill
);
    logic [31:0] bitbuf;
    logic [5:0]  bits_avail;
    logic [7:0]  fc_r [0:7];
    logic [7:0]  bi_r [0:7];

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            for (int i = 0; i < 8; i++) begin fc_r[i] <= 8'd0; bi_r[i] <= 8'd0; end
        end else begin
            for (int i = 0; i < 8; i++) begin fc_r[i] <= first_code[i]; bi_r[i] <= base_idx[i]; end
        end
    end

    logic [7:0]  hit_len;
    logic [2:0]  sel_l;
    logic [7:0]  prefix_val [0:7];
    logic [7:0]  sym_w;
    logic [3:0]  clen_w;
    logic [31:0] shifted_buf, next_buf;
    logic [5:0]  rem_bits, next_avail;

    always_comb begin
        for (int l = 0; l < 8; l++) begin
            prefix_val[l] = bitbuf[31:24] >> (7 - l);
            hit_len[l]    = (prefix_val[l] >= fc_r[l]);
        end
        // Lowest length that satisfies canonical limit
        sel_l = 3'd7;
        for (int l = 7; l >= 0; l--) begin
            if (hit_len[l]) sel_l = l[2:0];
        end
        clen_w      = {1'b0, sel_l} + 4'd1;
        sym_w       = bi_r[sel_l] + (prefix_val[sel_l] - fc_r[sel_l]);
        shifted_buf = dec_en ? (bitbuf << clen_w) : bitbuf;
        rem_bits    = dec_en ? (bits_avail - {2'd0, clen_w}) : bits_avail;
        if (refill_en && rem_bits <= 6'd16) begin
            next_buf   = shifted_buf | ({16'd0, refill_data} << (6'd16 - rem_bits));
            next_avail = rem_bits + 6'd16;
        end else begin
            next_buf   = shifted_buf;
            next_avail = rem_bits;
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            bitbuf <= 32'd0; bits_avail <= 6'd0;
            sym_vld <= 1'b0; sym_idx_out <= 8'd0; code_len_out <= 4'd0; need_refill <= 1'b1;
        end else begin
            bitbuf       <= next_buf;
            bits_avail   <= next_avail;
            sym_vld      <= dec_en && (bits_avail >= {2'd0, clen_w});
            sym_idx_out  <= sym_w;
            code_len_out <= clen_w;
            need_refill  <= (next_avail <= 6'd16);
        end
    end
endmodule
