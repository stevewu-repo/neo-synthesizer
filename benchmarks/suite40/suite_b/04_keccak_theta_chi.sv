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

module keccak_theta_chi (
    input  logic         clk,
    input  logic         rst_n,
    input  logic [399:0] st_in,
    input  logic [15:0]  rc_in,
    output logic [399:0] st_out
);
    logic [399:0] st_r;
    logic [15:0]  rc_r;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            st_r <= 400'd0; rc_r <= 16'd0;
        end else begin
            st_r <= st_in; rc_r <= rc_in;
        end
    end

    logic [399:0] st_w;

    always_comb begin
        logic [15:0] a [0:4][0:4];
        logic [15:0] c [0:4];
        logic [15:0] d [0:4];
        logic [15:0] t [0:4][0:4];
        logic [15:0] b [0:4][0:4];
        logic [15:0] o [0:4][0:4];

        for (int y = 0; y < 5; y++) begin
            for (int x = 0; x < 5; x++) begin
                a[x][y] = st_r[(y * 5 + x) * 16 +: 16];
            end
        end

        // Theta
        for (int x = 0; x < 5; x++) begin
            c[x] = a[x][0] ^ a[x][1] ^ a[x][2] ^ a[x][3] ^ a[x][4];
        end
        for (int x = 0; x < 5; x++) begin
            int xm, xp;
            xm = (x + 4) % 5;
            xp = (x + 1) % 5;
            d[x] = c[xm] ^ {c[xp][14:0], c[xp][15]};
        end
        for (int x = 0; x < 5; x++) begin
            for (int y = 0; y < 5; y++) begin
                t[x][y] = a[x][y] ^ d[x];
            end
        end

        // Rho + Pi (fixed lane rotations mod 16)
        for (int x = 0; x < 5; x++) begin
            for (int y = 0; y < 5; y++) begin
                int rot, nx, ny;
                rot = ((x * 3 + y * 5) & 15);
                nx  = y;
                ny  = (2 * x + 3 * y) % 5;
                b[nx][ny] = (t[x][y] << rot) | (t[x][y] >> (16 - rot));
            end
        end

        // Chi + Iota
        for (int y = 0; y < 5; y++) begin
            for (int x = 0; x < 5; x++) begin
                int x1, x2;
                x1 = (x + 1) % 5;
                x2 = (x + 2) % 5;
                o[x][y] = b[x][y] ^ ((~b[x1][y]) & b[x2][y]);
            end
        end
        o[0][0] = o[0][0] ^ rc_r;

        for (int y = 0; y < 5; y++) begin
            for (int x = 0; x < 5; x++) begin
                st_w[(y * 5 + x) * 16 +: 16] = o[x][y];
            end
        end
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) st_out <= 400'd0;
        else        st_out <= st_w;
    end
endmodule
