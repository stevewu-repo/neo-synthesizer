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

module uart_spi_crc_tx (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        start_tx,
    input  logic [15:0] baud_div,
    input  logic [31:0] payload_in,
    input  logic [2:0]  nbytes_in,
    output logic        tx_bit,
    output logic        tx_busy,
    output logic        tx_done,
    output logic [15:0] crc_out
);
    typedef enum logic [2:0] {S_IDLE, S_START, S_DATA, S_CRC, S_STOP, S_DONE} st_t;
    st_t         st;
    logic [15:0] div_cnt, crc_reg;
    logic [31:0] sh_reg;
    logic [5:0]  bit_cnt;
    logic [15:0] crc_next;
    logic        tick, cur_bit, fb;

    assign tick    = (div_cnt == 16'd0);
    assign cur_bit = (st == S_CRC) ? crc_reg[15] : sh_reg[0];
    assign fb      = cur_bit ^ crc_reg[15];
    assign crc_next = {crc_reg[14:0], 1'b0} ^ (fb ? 16'h1021 : 16'h0000);

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            st <= S_IDLE; div_cnt <= 16'd0; crc_reg <= 16'hFFFF;
            sh_reg <= 32'd0; bit_cnt <= 6'd0;
            tx_bit <= 1'b1; tx_busy <= 1'b0; tx_done <= 1'b0; crc_out <= 16'd0;
        end else begin
            tx_done <= 1'b0;
            if (st != S_IDLE) begin
                div_cnt <= tick ? baud_div : (div_cnt - 16'd1);
            end
            case (st)
                S_IDLE: begin
                    tx_bit  <= 1'b1;
                    tx_busy <= 1'b0;
                    if (start_tx) begin
                        st      <= S_START;
                        div_cnt <= baud_div;
                        sh_reg  <= payload_in;
                        bit_cnt <= {nbytes_in, 3'd0};
                        crc_reg <= 16'hFFFF;
                        tx_busy <= 1'b1;
                    end
                end
                S_START: if (tick) begin
                    tx_bit <= 1'b0;
                    st     <= (bit_cnt == 6'd0) ? S_CRC : S_DATA;
                end
                S_DATA: if (tick) begin
                    tx_bit  <= sh_reg[0];
                    sh_reg  <= {1'b0, sh_reg[31:1]};
                    crc_reg <= crc_next;
                    if (bit_cnt == 6'd1) begin
                        st      <= S_CRC;
                        bit_cnt <= 6'd16;
                    end else begin
                        bit_cnt <= bit_cnt - 6'd1;
                    end
                end
                S_CRC: if (tick) begin
                    tx_bit  <= crc_reg[15];
                    crc_reg <= {crc_reg[14:0], 1'b0};
                    if (bit_cnt == 6'd1) st <= S_STOP;
                    else                 bit_cnt <= bit_cnt - 6'd1;
                end
                S_STOP: if (tick) begin
                    tx_bit <= 1'b1;
                    st     <= S_DONE;
                end
                S_DONE: begin
                    tx_done <= 1'b1;
                    tx_busy <= 1'b0;
                    crc_out <= crc_reg;
                    st      <= S_IDLE;
                end
                default: st <= S_IDLE;
            endcase
        end
    end
endmodule
