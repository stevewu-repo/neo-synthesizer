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

module bch_ecc_64 (
    input  logic        clk,
    input  logic        rst_n,
    input  logic [63:0] data_in,
    input  logic [7:0]  ecc_in,
    output logic [63:0] data_out,
    output logic        single_err,
    output logic        double_err
);
    logic [63:0] d_r;
    logic [7:0]  e_r;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin d_r <= 64'd0; e_r <= 8'd0; end
        else        begin d_r <= data_in; e_r <= ecc_in; end
    end

    logic [6:0]  syn;
    logic        par_all;
    logic [63:0] flip_mask;

    always_comb begin
        syn = e_r[6:0];
        for (int i = 0; i < 64; i++) begin
            logic [6:0] code;
            code = i[6:0] + 7'd3; // non-zero, non-power-of-2-safe index
            if (d_r[i]) syn ^= code;
        end
        par_all = (^d_r) ^ (^e_r);
        for (int i = 0; i < 64; i++) begin
            logic [6:0] code;
            code = i[6:0] + 7'd3;
            flip_mask[i] = par_all && (syn == code);
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            data_out <= 64'd0; single_err <= 1'b0; double_err <= 1'b0;
        end else begin
            data_out   <= d_r ^ flip_mask;
            single_err <= par_all;
            double_err <= (~par_all) && (syn != 7'd0);
        end
    end
endmodule
