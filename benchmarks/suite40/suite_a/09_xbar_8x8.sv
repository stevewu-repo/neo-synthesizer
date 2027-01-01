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

module xbar_8x8 (
    input  logic        clk,
    input  logic        rst_n,
    input  logic [7:0]  req_in [0:7],
    input  logic [31:0] data_in [0:7],
    output logic [7:0]  gnt_out [0:7],
    output logic [31:0] data_out [0:7]
);
    logic [7:0]  req_r [0:7];
    logic [31:0] data_r [0:7];
    logic [2:0]  rr_ptr [0:7];

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            for (int i = 0; i < 8; i++) begin
                req_r[i]  <= 8'd0;
                data_r[i] <= 32'd0;
            end
        end else begin
            for (int i = 0; i < 8; i++) begin
                req_r[i]  <= req_in[i];
                data_r[i] <= data_in[i];
            end
        end
    end

    logic [7:0]  gnt_w [0:7];
    logic [31:0] mux_w [0:7];
    logic [2:0]  next_ptr [0:7];

    always_comb begin
        for (int o = 0; o < 8; o++) begin
            logic [7:0] col_req;
            for (int i = 0; i < 8; i++) col_req[i] = req_r[i][o];
            gnt_w[o]    = 8'd0;
            mux_w[o]    = 32'd0;
            next_ptr[o] = rr_ptr[o];
            for (int k = 0; k < 8; k++) begin
                logic [2:0] idx;
                idx = rr_ptr[o] + k[2:0];
                if (gnt_w[o] == 8'd0 && col_req[idx]) begin
                    gnt_w[o][idx] = 1'b1;
                    mux_w[o]      = data_r[idx];
                    next_ptr[o]   = idx + 3'd1;
                end
            end
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            for (int o = 0; o < 8; o++) begin
                rr_ptr[o]   <= 3'd0;
                gnt_out[o]  <= 8'd0;
                data_out[o] <= 32'd0;
            end
        end else begin
            for (int o = 0; o < 8; o++) begin
                rr_ptr[o]   <= next_ptr[o];
                gnt_out[o]  <= gnt_w[o];
                data_out[o] <= mux_w[o];
            end
        end
    end
endmodule
