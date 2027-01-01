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

module noc_router_vc4 (
    input  logic        clk,
    input  logic        rst_n,
    input  logic [1:0]  my_x, my_y,
    input  logic [3:0]  in_vld,
    input  logic [31:0] in_flit [0:3],
    input  logic [3:0]  out_rdy,
    output logic [3:0]  in_gnt,
    output logic [3:0]  out_vld,
    output logic [31:0] out_flit [0:3]
);
    logic [3:0]  vld_r, rdy_r;
    logic [31:0] flit_r [0:3];
    logic [1:0]  rr_ptr [0:3];

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            vld_r <= 4'd0; rdy_r <= 4'd0;
            for (int i = 0; i < 4; i++) flit_r[i] <= 32'd0;
        end else begin
            vld_r <= in_vld; rdy_r <= out_rdy;
            for (int i = 0; i < 4; i++) flit_r[i] <= in_flit[i];
        end
    end

    logic [3:0]  req_mat [0:3]; // req_mat[out_p][in_p]
    logic [3:0]  gnt_mat [0:3]; // gnt_mat[out_p][in_p]
    logic [3:0]  in_gnt_w, out_vld_w;
    logic [31:0] out_flit_w [0:3];
    logic [1:0]  next_ptr [0:3];

    always_comb begin
        for (int op = 0; op < 4; op++) req_mat[op] = 4'd0;

        // XY dimension-order routing (dest_x = flit[31:30], dest_y = flit[29:28])
        for (int ip = 0; ip < 4; ip++) begin
            logic [1:0] dx, dy, target_p;
            dx = flit_r[ip][31:30];
            dy = flit_r[ip][29:28];
            if (dx > my_x)      target_p = 2'd0; // East
            else if (dx < my_x) target_p = 2'd1; // West
            else if (dy > my_y) target_p = 2'd2; // North
            else                target_p = 2'd3; // South/Local
            if (vld_r[ip] && rdy_r[target_p]) req_mat[target_p][ip] = 1'b1;
        end

        in_gnt_w = 4'd0;
        for (int op = 0; op < 4; op++) begin
            logic [3:0] r, mask, mreq, gm, gu, g;
            logic [1:0] win_ip;
            r    = req_mat[op];
            mask = 4'hF << rr_ptr[op];
            mreq = r & mask;
            gm   = mreq & (~mreq + 4'd1);
            gu   = r    & (~r    + 4'd1);
            g    = (|mreq) ? gm : gu;
            gnt_mat[op] = g;
            out_vld_w[op] = |g;
            in_gnt_w = in_gnt_w | g;

            win_ip = 2'd0;
            for (int ip = 3; ip >= 0; ip--) if (g[ip]) win_ip = ip[1:0];
            next_ptr[op]   = (|g) ? (win_ip + 2'd1) : rr_ptr[op];
            out_flit_w[op] = flit_r[win_ip];
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            in_gnt <= 4'd0; out_vld <= 4'd0;
            for (int op = 0; op < 4; op++) begin
                rr_ptr[op]   <= 2'd0;
                out_flit[op] <= 32'd0;
            end
        end else begin
            in_gnt  <= in_gnt_w;
            out_vld <= out_vld_w;
            for (int op = 0; op < 4; op++) begin
                rr_ptr[op]   <= next_ptr[op];
                out_flit[op] <= out_flit_w[op];
            end
        end
    end
endmodule
