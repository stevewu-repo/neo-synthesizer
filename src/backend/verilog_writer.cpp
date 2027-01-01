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

#include "neo/backend/verilog_writer.hpp"

#include <sstream>

namespace neo::backend {

namespace {

using namespace neo::ir;

void write_chunk(std::ostream& os, const Module& mod, const SigChunk& c) {
    if (c.is_const()) {
        os << c.constant.to_verilog_string();
        return;
    }
    const Wire& w = mod.wires[*c.wire];
    os << w.name;
    if (c.offset == 0 && c.width == w.width) return;
    if (c.width == 1) {
        os << "[" << c.offset << "]";
    } else {
        os << "[" << (c.offset + c.width - 1) << ":" << c.offset << "]";
    }
}

void write_sig(std::ostream& os, const Module& mod, const SigSpec& sig) {
    if (sig.empty()) {
        os << "1'b0";
        return;
    }
    const auto& chunks = sig.chunks();
    if (chunks.size() == 1) {
        write_chunk(os, mod, chunks[0]);
        return;
    }
    os << "{";
    for (auto it = chunks.rbegin(); it != chunks.rend(); ++it) {
        if (it != chunks.rbegin()) os << ", ";
        write_chunk(os, mod, *it);
    }
    os << "}";
}

std::string verilog_cell_type(const Cell& c) {
    if (c.kind == CellKind::Instance || c.kind == CellKind::TargetCell) {
        return c.type_name;
    }
    if (c.kind == CellKind::GDff) {
        return c.param_bool("CLK_POLARITY", true) ? "$_DFF_P_" : "$_DFF_N_";
    }
    if (c.kind == CellKind::GAdff) {
        const char clk_c = c.param_bool("CLK_POLARITY", true) ? 'P' : 'N';
        const char rst_c = c.param_bool("ARST_POLARITY", true) ? 'P' : 'N';
        const char val_c = (c.has_param("ARST_VALUE") &&
                            c.params.at("ARST_VALUE").bits[0] == Bit::One)
                               ? '1'
                               : '0';
        return std::string("$_DFF_") + clk_c + rst_c + val_c + "_";
    }
    if (c.kind == CellKind::GSdff) {
        const char clk_c = c.param_bool("CLK_POLARITY", true) ? 'P' : 'N';
        const char rst_c = c.param_bool("SRST_POLARITY", true) ? 'P' : 'N';
        const char val_c = (c.has_param("SRST_VALUE") &&
                            c.params.at("SRST_VALUE").bits[0] == Bit::One)
                               ? '1'
                               : '0';
        return std::string("$_SDFF_") + clk_c + rst_c + val_c + "_";
    }
    return cell_kind_name(c.kind);
}

void write_generic_defs(std::ostream& os) {
    os << R"(// Generic 1-bit gate primitive definitions (for simulation)
module \$_NOT_ (input A, output Y); assign Y = ~A; endmodule
module \$_BUF_ (input A, output Y); assign Y = A; endmodule
module \$_AND_ (input A, input B, output Y); assign Y = A & B; endmodule
module \$_OR_  (input A, input B, output Y); assign Y = A | B; endmodule
module \$_XOR_ (input A, input B, output Y); assign Y = A ^ B; endmodule
module \$_MUX_ (input A, input B, input S, output Y); assign Y = S ? B : A; endmodule
module \$_FA_  (input A, input B, input CI, output S, output CO);
  assign S = A ^ B ^ CI;
  assign CO = (A & B) | (CI & (A ^ B));
endmodule
module \$_HA_  (input A, input B, output S, output CO);
  assign S = A ^ B;
  assign CO = A & B;
endmodule
module \$_DFF_P_ (input CLK, input D, output reg Q);
  always @(posedge CLK) Q <= D;
endmodule
module \$_DFF_PP0_ (input CLK, input ARST, input D, output reg Q);
  always @(posedge CLK or posedge ARST) if (ARST) Q <= 1'b0; else Q <= D;
endmodule
module \$_DFF_PP1_ (input CLK, input ARST, input D, output reg Q);
  always @(posedge CLK or posedge ARST) if (ARST) Q <= 1'b1; else Q <= D;
endmodule
module \$_DFF_PN0_ (input CLK, input ARST, input D, output reg Q);
  always @(posedge CLK or negedge ARST) if (!ARST) Q <= 1'b0; else Q <= D;
endmodule
module \$_DFF_PN1_ (input CLK, input ARST, input D, output reg Q);
  always @(posedge CLK or negedge ARST) if (!ARST) Q <= 1'b1; else Q <= D;
endmodule

)";
}

void write_module_verilog(std::ostream& os, const Module& mod) {
    auto ports = mod.port_wires();
    // Emit IEEE 1364-1995 (non-ANSI) port headers for universal compatibility with
    // Synopsys PrimeTime, Design Compiler, Formality, Innovus, VCS, and Icarus Verilog.
    os << "module " << mod.name << " (\n";
    for (size_t i = 0; i < ports.size(); ++i) {
        const Wire& w = mod.wires[ports[i]];
        os << "  " << w.name << (i + 1 < ports.size() ? ",\n" : "\n");
    }
    os << ");\n";

    for (WireId pid : ports) {
        const Wire& w = mod.wires[pid];
        os << "  " << port_dir_name(w.port_dir) << " ";
        if (w.width > 1) os << "[" << (w.width - 1) << ":0] ";
        os << w.name << ";\n";
    }

    // Internal wires (omit Verilog-2001 `signed` keyword for strict gate-level IEEE 1364-1995
    // compatibility with Synopsys PrimeTime / Formality / Innovus netlist readers).
    for (const auto& w : mod.wires) {
        if (w.is_port()) continue;
        os << "  wire ";
        if (w.width > 1) os << "[" << (w.width - 1) << ":0] ";
        os << w.name << ";\n";
    }
    if (!mod.wires.empty()) os << "\n";

    // Structural cell instantiations
    for (const auto& c : mod.cells) {
        std::string tname = verilog_cell_type(c);
        // Escape leading '$' for IEEE Verilog identifiers.
        if (!tname.empty() && tname[0] == '$') tname = "\\" + tname + " ";
        os << "  " << tname << " " << c.name << " (";
        bool first = true;
        for (const auto& [pname, sig] : c.ports) {
            if (!first) os << ", ";
            first = false;
            os << "." << pname << "(";
            write_sig(os, mod, sig);
            os << ")";
        }
        os << ");\n";
    }

    if (!mod.cells.empty() && !mod.connections.empty()) os << "\n";

    // Continuous assignments
    for (const auto& conn : mod.connections) {
        os << "  assign ";
        write_sig(os, mod, conn.lhs);
        os << " = ";
        write_sig(os, mod, conn.rhs);
        os << ";\n";
    }

    os << "endmodule\n";
}

} // namespace

void write_verilog(std::ostream& os,
                   const ir::Design& design,
                   const VerilogWriterOptions& opts) {
    if (opts.emit_header_comment) {
        os << "// Generated by Neo Synthesizer\n\n";
    }
    if (opts.emit_generic_cell_defs) {
        write_generic_defs(os);
    }
    for (size_t i = 0; i < design.modules.size(); ++i) {
        if (i > 0) os << "\n";
        write_module_verilog(os, design.modules[i]);
    }
}

std::string to_verilog(const ir::Design& design,
                       const VerilogWriterOptions& opts) {
    std::ostringstream oss;
    write_verilog(oss, design, opts);
    return oss.str();
}

} // namespace neo::backend
