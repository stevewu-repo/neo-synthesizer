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

#include "neo/ir/cell.hpp"
#include "neo/ir/process.hpp"
#include "neo/ir/sigspec.hpp"
#include "neo/ir/wire.hpp"

#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace neo::ir {

struct Connection {
    SigSpec lhs;
    SigSpec rhs;
};

class Module {
public:
    ModuleId id = kInvalidId;
    std::string name;
    /// Original RTL module definition name before Slang per-instance suffixing
    /// (empty when identical to `name`). Used by SVF `guide_uniquify`.
    std::string rtl_def_name;

    std::vector<Wire> wires;
    std::vector<Cell> cells;
    std::vector<Connection> connections;
    std::vector<Process> processes;

    /// Create a named wire and return its WireId.
    WireId add_wire(std::string name,
                    uint32_t width = 1,
                    PortDir dir = PortDir::None,
                    bool is_signed = false,
                    SourceLoc loc = {});

    /// Create a uniquely named internal temporary wire.
    WireId add_temp_wire(std::string prefix, uint32_t width = 1, bool is_signed = false);

    /// Lookup wire by name.
    std::optional<WireId> find_wire(const std::string& name) const;

    /// Convenience helper returning a SigSpec covering the full wire.
    SigSpec wire_sig(WireId id) const;

    /// Add a cell with explicit ports & params.
    CellId add_cell(std::string name,
                    CellKind kind,
                    std::map<std::string, SigSpec> ports = {},
                    std::map<std::string, ConstBits> params = {},
                    std::string type_name = {},
                    SourceLoc loc = {});

    /// Create a uniquely named cell.
    CellId add_anon_cell(std::string prefix,
                         CellKind kind,
                         std::map<std::string, SigSpec> ports = {},
                         std::map<std::string, ConstBits> params = {},
                         std::string type_name = {},
                         SourceLoc loc = {});

    /// Add a continuous assignment `lhs = rhs`.
    void connect(SigSpec lhs, SigSpec rhs);

    /// Add a behavioral process.
    Process& add_process(Process proc);

    /// Return ports sorted by declaration order.
    std::vector<WireId> port_wires() const;

    /// Rebuild name lookup indices (call after erasing/compacting wires).
    void rebuild_indices();

    /// Remove internal non-port wires that are not referenced by any cell,
    /// connection, or process, remapping all remaining WireIds cleanly.
    uint32_t prune_unused_wires();

private:
    std::unordered_map<std::string, WireId> wire_by_name_;
    uint32_t next_port_idx_ = 0;
    uint32_t temp_counter_  = 0;
    uint32_t cell_counter_  = 0;
};

} // namespace neo::ir
