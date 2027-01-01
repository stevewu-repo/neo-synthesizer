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

module crc32_eth (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        en_in,
    input  logic        init_in,
    input  logic [63:0] data_in,
    output logic [31:0] crc_out
);
    logic        en_r, init_r;
    logic [63:0] data_r;
    logic [31:0] crc_r;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            en_r <= 1'b0; init_r <= 1'b0; data_r <= 64'd0;
        end else begin
            en_r <= en_in; init_r <= init_in; data_r <= data_in;
        end
    end

    function automatic logic [31:0] next_crc32_64(input logic [31:0] c, input logic [63:0] d);
        logic [31:0] cur;
        logic        fb;
        cur = c;
        for (int i = 0; i < 64; i++) begin
            fb = cur[31] ^ d[63 - i];
            cur = {cur[30:0], 1'b0} ^ (fb ? 32'h04C11DB7 : 32'h00000000);
        end
        return cur;
    endfunction

    logic [31:0] crc_seed, crc_next;
    assign crc_seed = init_r ? 32'hFFFF_FFFF : crc_r;
    assign crc_next = next_crc32_64(crc_seed, data_r);

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n)    crc_r <= 32'hFFFF_FFFF;
        else if (en_r) crc_r <= crc_next;
    end
    assign crc_out = ~crc_r;
endmodule
