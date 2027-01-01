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

module regfile_2r1w_16x32 (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        wr_en,
    input  logic [3:0]  wr_be,
    input  logic [3:0]  wr_addr,
    input  logic [31:0] wr_data,
    input  logic [3:0]  rd0_addr,
    input  logic [3:0]  rd1_addr,
    output logic [31:0] rd0_data,
    output logic [31:0] rd1_data
);
    logic [31:0] regs [0:15];
    logic        we_r;
    logic [3:0]  be_r, wa_r, ra0_r, ra1_r;
    logic [31:0] wd_r;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            we_r <= 1'b0; be_r <= 4'd0; wa_r <= 4'd0; ra0_r <= 4'd0; ra1_r <= 4'd0; wd_r <= 32'd0;
        end else begin
            we_r <= wr_en; be_r <= wr_be; wa_r <= wr_addr;
            ra0_r <= rd0_addr; ra1_r <= rd1_addr; wd_r <= wr_data;
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            for (int i = 0; i < 16; i++) regs[i] <= 32'd0;
        end else if (we_r && wa_r != 4'd0) begin
            if (be_r[0]) regs[wa_r][7:0]   <= wd_r[7:0];
            if (be_r[1]) regs[wa_r][15:8]  <= wd_r[15:8];
            if (be_r[2]) regs[wa_r][23:16] <= wd_r[23:16];
            if (be_r[3]) regs[wa_r][31:24] <= wd_r[31:24];
        end
    end

    logic [31:0] r0_raw, r1_raw, r0_fwd, r1_fwd;
    logic        hit0, hit1;

    always_comb begin
        r0_raw = (ra0_r == 4'd0) ? 32'd0 : regs[ra0_r];
        r1_raw = (ra1_r == 4'd0) ? 32'd0 : regs[ra1_r];
        hit0   = we_r && (wa_r != 4'd0) && (wa_r == ra0_r);
        hit1   = we_r && (wa_r != 4'd0) && (wa_r == ra1_r);
        for (int b = 0; b < 4; b++) begin
            r0_fwd[b*8 +: 8] = (hit0 && be_r[b]) ? wd_r[b*8 +: 8] : r0_raw[b*8 +: 8];
            r1_fwd[b*8 +: 8] = (hit1 && be_r[b]) ? wd_r[b*8 +: 8] : r1_raw[b*8 +: 8];
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            rd0_data <= 32'd0; rd1_data <= 32'd0;
        end else begin
            rd0_data <= r0_fwd; rd1_data <= r1_fwd;
        end
    end
endmodule
