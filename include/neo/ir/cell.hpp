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

#pragma once

#include "neo/ir/sigspec.hpp"
#include "neo/ir/types.hpp"

#include <map>
#include <string>

namespace neo::ir {

enum class CellKind : uint16_t {
    // --- Word-level RTL combinational ops ---
    Not,
    And,
    Or,
    Xor,
    ReduceAnd,
    ReduceOr,
    ReduceXor,
    LogicNot,
    Add,
    Sub,
    Mul,
    Shl,
    Shr,
    Ashr,
    Eq,
    Ne,
    Lt,
    Le,
    Gt,
    Ge,
    Mux,   // 2:1 mux: A (S=0), B (S=1), S (1-bit) -> Y
    Pmux,  // N:1 priority/one-hot mux: A (default), B (N*W), S (N-bit) -> Y
    DynMux,// Dynamic table read: A (N*W, LSB-first), S (unsigned 0-based index) -> Y (W; 0 if S>=N)

    // --- Word-level sequential & memory ops ---
    Dff,    // CLK, D -> Q
    Sdff,   // CLK, SRST, D -> Q (param SRST_VALUE, SRST_POLARITY, CLK_POLARITY)
    Adff,   // CLK, ARST, D -> Q (param ARST_VALUE, ARST_POLARITY, CLK_POLARITY)
    Dlatch, // EN, D -> Q

    // --- Generic 1-bit gate-level primitives (post-bitblast, pre-ASIC techmap) ---
    GNot,   // A -> Y
    GBuf,   // A -> Y
    GAnd,   // A, B -> Y
    GOr,    // A, B -> Y
    GXor,   // A, B -> Y
    GNand,  // A, B -> Y
    GNor,   // A, B -> Y
    GXnor,  // A, B -> Y
    GMux,   // A (S=0), B (S=1), S -> Y
    GFa,    // 1-bit Full Adder: A, B, CI -> S, CO
    GHa,    // 1-bit Half Adder: A, B -> S, CO
    GDff,   // CLK, D -> Q
    GSdff,  // CLK, SRST, D -> Q
    GAdff,  // CLK, ARST, D -> Q

    // --- Hierarchy & target technology cells (ASIC stdlib / FPGA) ---
    Instance,   // Submodule instance (type_name = child module name)
    TargetCell, // Mapped cell from Liberty .lib (e.g. NAND2_X1, DFFR_X1)
};

const char* cell_kind_name(CellKind kind);
bool is_generic_gate(CellKind kind);
bool is_sequential_cell(CellKind kind);

struct Cell {
    CellId id = kInvalidId;
    std::string name;
    /// Exact RTL hierarchical instance path for formal verification (e.g. "dynamicbp.genblk3.u0"
    /// or "tlbramline[0]"). Empty => defaults to `name`.
    std::string rtl_hier_name;
    CellKind kind = CellKind::GBuf;
    /// Module name for Instance, library cell name for TargetCell, empty for built-ins.
    std::string type_name;
    /// Ordered maps keep IR dumps deterministic across runs.
    std::map<std::string, SigSpec> ports;
    std::map<std::string, ConstBits> params;
    /// Optional 1-based source RTL arithmetic cell tag propagated across bitblast -> techmap
    /// so Pass 1 STA can identify critical ripple-carry adders to upgrade to parallel-prefix
    /// (Han-Carlson / Brent-Kung) in Pass 2. Zero means untagged.
    uint32_t arith_src_id = 0;
    /// True when OPT-1208 sequential phase inversion pushed an input inverter across this
    /// sequential TargetCell (D receives ~D_orig, QN drives Q_orig, clear/preset swapped).
    bool phase_inverted = false;
    SourceLoc loc;

    bool has_port(const std::string& p) const { return ports.contains(p); }
    const SigSpec& port(const std::string& p) const { return ports.at(p); }
    SigSpec& port(const std::string& p) { return ports.at(p); }

    bool has_param(const std::string& p) const { return params.contains(p); }
    uint64_t param_uint(const std::string& p, uint64_t fallback = 0) const {
        auto it = params.find(p);
        return it == params.end() ? fallback : it->second.to_uint64();
    }
    bool param_bool(const std::string& p, bool fallback = false) const {
        return param_uint(p, fallback ? 1 : 0) != 0;
    }
};

} // namespace neo::ir
