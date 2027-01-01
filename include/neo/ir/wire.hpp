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

#include "neo/ir/types.hpp"

#include <string>
#include <vector>

namespace neo::ir {

struct ArrayDim {
    int32_t lo            = 0;
    int32_t hi            = 0;
    bool is_little_endian = true;

    uint32_t size() const { return static_cast<uint32_t>(hi - lo + 1); }
    int32_t index_from_pos(uint32_t pos) const {
        return is_little_endian ? (lo + static_cast<int32_t>(pos))
                                : (hi - static_cast<int32_t>(pos));
    }
};

enum class PortDir : uint8_t {
    None   = 0,
    Input  = 1,
    Output = 2,
    InOut  = 3,
};

inline const char* port_dir_name(PortDir dir) {
    switch (dir) {
        case PortDir::None:   return "wire";
        case PortDir::Input:  return "input";
        case PortDir::Output: return "output";
        case PortDir::InOut:  return "inout";
    }
    return "wire";
}

struct Wire {
    WireId id          = kInvalidId;
    std::string name;
    /// Exact RTL hierarchical path for formal verification ('/' for instances,
    /// '.' for generate blocks, '[i]' for instance/generate arrays). Empty => derive from name.
    std::string rtl_hier_name;
    uint32_t width     = 1;
    bool is_signed     = false;
    PortDir port_dir   = PortDir::None;
    uint32_t port_idx  = 0; // declaration order for module ports
    /// Declared packed/unpacked array dimensions (outermost first).
    /// Empty for scalar wires (`logic x`), non-empty for vectors (`logic [0:0] q`, `logic [63:0] rf[31:1]`).
    std::vector<ArrayDim> dims;
    /// Preserve this wire's bits as ABC AIG cut-points (PO upstream / PI downstream) so
    /// downstream formal equivalence tools (e.g. Formality) can match key arithmetic
    /// boundaries like multiplier products without exponential multi-lane MAC blowup.
    bool formal_cut    = false;
    SourceLoc loc;

    bool is_port() const { return port_dir != PortDir::None; }
};

} // namespace neo::ir
