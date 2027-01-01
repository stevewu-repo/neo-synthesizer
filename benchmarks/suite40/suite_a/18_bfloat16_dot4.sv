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

module bfloat16_dot4 (
    input  logic        clk,
    input  logic        rst_n,
    input  logic [15:0] a_in [0:3],
    input  logic [15:0] b_in [0:3],
    output logic [15:0] y_out
);
    logic [15:0] a_r [0:3], b_r [0:3];
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            for (int i = 0; i < 4; i++) begin a_r[i] <= 16'd0; b_r[i] <= 16'd0; end
        end else begin
            for (int i = 0; i < 4; i++) begin a_r[i] <= a_in[i]; b_r[i] <= b_in[i]; end
        end
    end

    logic        ps [0:3];
    logic [8:0]  pe [0:3];
    logic [15:0] pm [0:3];
    logic [8:0]  e01, e23, emax;
    logic signed [18:0] aligned [0:3];
    logic signed [20:0] acc;
    logic [15:0] y_w;

    always_comb begin
        for (int i = 0; i < 4; i++) begin
            logic [7:0] ea, eb, ma, mb;
            ps[i] = a_r[i][15] ^ b_r[i][15];
            ea = a_r[i][14:7]; eb = b_r[i][14:7];
            ma = {|ea, a_r[i][6:0]}; mb = {|eb, b_r[i][6:0]};
            pe[i] = {1'b0, ea} + {1'b0, eb};
            pm[i] = ma * mb;
        end
        e01  = (pe[0] > pe[1]) ? pe[0] : pe[1];
        e23  = (pe[2] > pe[3]) ? pe[2] : pe[3];
        emax = (e01 > e23) ? e01 : e23;

        for (int i = 0; i < 4; i++) begin
            logic [8:0]  ediff;
            logic [3:0]  sh;
            logic [15:0] msh;
            ediff = emax - pe[i];
            sh    = (ediff > 9'd15) ? 4'd15 : ediff[3:0];
            msh   = pm[i] >> sh;
            aligned[i] = ps[i] ? -$signed({3'b000, msh}) : $signed({3'b000, msh});
        end

        acc = {{2{aligned[0][18]}}, aligned[0]} + {{2{aligned[1][18]}}, aligned[1]}
            + {{2{aligned[2][18]}}, aligned[2]} + {{2{aligned[3][18]}}, aligned[3]};

        begin
            logic        rs;
            logic [19:0] mag, norm;
            logic [4:0]  lzd;
            logic signed [9:0] en;
            rs  = acc[20];
            mag = rs ? (-acc[19:0]) : acc[19:0];
            lzd = 5'd19;
            for (int i = 0; i < 20; i++) if (mag[i]) lzd = 5'd19 - i[4:0];
            norm = mag << lzd;
            en   = $signed({1'b0, emax}) - 10'sd127 + 10'sd5 - $signed({5'd0, lzd});
            if (mag == 20'd0 || en <= 10'sd0)       y_w = 16'd0;
            else if (en >= 10'sd255)                y_w = {rs, 8'hFF, 7'd0};
            else                                    y_w = {rs, en[7:0], norm[18:12] + {6'd0, norm[11]}};
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) y_out <= 16'd0;
        else        y_out <= y_w;
    end
endmodule
