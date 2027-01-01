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

module fifo_sync_16x32 (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        wr_en,
    input  logic        rd_en,
    input  logic [31:0] wr_data,
    output logic [31:0] rd_data,
    output logic        full,
    output logic        empty,
    output logic [4:0]  count_out
);
    logic        wr_r, rd_r;
    logic [31:0] wdata_r;
    logic [31:0] mem [0:15];
    logic [4:0]  wptr, rptr;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            wr_r <= 1'b0; rd_r <= 1'b0; wdata_r <= 32'd0;
        end else begin
            wr_r <= wr_en; rd_r <= rd_en; wdata_r <= wr_data;
        end
    end

    logic [4:0] cnt;
    logic       do_wr, do_rd;
    assign cnt   = wptr - rptr;
    assign full  = (cnt == 5'd16);
    assign empty = (cnt == 5'd0);
    assign do_wr = wr_r & (~full | rd_r);
    assign do_rd = rd_r & ~empty;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            wptr <= 5'd0; rptr <= 5'd0; rd_data <= 32'd0; count_out <= 5'd0;
            for (int i = 0; i < 16; i++) mem[i] <= 32'd0;
        end else begin
            if (do_wr) begin
                mem[wptr[3:0]] <= wdata_r;
                wptr <= wptr + 5'd1;
            end
            if (do_rd) begin
                rd_data <= mem[rptr[3:0]];
                rptr <= rptr + 5'd1;
            end
            count_out <= cnt + (do_wr ? 5'd1 : 5'd0) - (do_rd ? 5'd1 : 5'd0);
        end
    end
endmodule
