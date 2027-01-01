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

#include "neo/ir/module.hpp"

#include <algorithm>
#include <stdexcept>

namespace neo::ir {

WireId Module::add_wire(std::string name,
                        uint32_t width,
                        PortDir dir,
                        bool is_signed,
                        SourceLoc loc) {
    if (width == 0) {
        throw std::invalid_argument("Wire width must be >= 1: " + name);
    }
    if (wire_by_name_.contains(name)) {
        throw std::invalid_argument("Duplicate wire name in module " + this->name + ": " + name);
    }

    Wire w;
    w.id        = static_cast<WireId>(wires.size());
    w.name      = std::move(name);
    w.width     = width;
    w.is_signed = is_signed;
    w.port_dir  = dir;
    if (dir != PortDir::None) {
        w.port_idx = next_port_idx_++;
    }
    w.loc = std::move(loc);

    wire_by_name_.emplace(w.name, w.id);
    wires.push_back(std::move(w));
    return wires.back().id;
}

WireId Module::add_temp_wire(std::string prefix, uint32_t width, bool is_signed) {
    while (true) {
        std::string candidate = "_" + prefix + "_" + std::to_string(temp_counter_++) + "_";
        if (!wire_by_name_.contains(candidate)) {
            return add_wire(std::move(candidate), width, PortDir::None, is_signed);
        }
    }
}

std::optional<WireId> Module::find_wire(const std::string& name) const {
    auto it = wire_by_name_.find(name);
    if (it == wire_by_name_.end()) return std::nullopt;
    return it->second;
}

SigSpec Module::wire_sig(WireId id) const {
    if (id >= wires.size()) {
        throw std::out_of_range("Module::wire_sig invalid WireId");
    }
    return SigSpec::wire(id, wires[id].width, 0);
}

CellId Module::add_cell(std::string name,
                        CellKind kind,
                        std::map<std::string, SigSpec> ports,
                        std::map<std::string, ConstBits> params,
                        std::string type_name,
                        SourceLoc loc) {
    Cell c;
    c.id        = static_cast<CellId>(cells.size());
    c.name      = std::move(name);
    c.kind      = kind;
    c.type_name = std::move(type_name);
    c.ports     = std::move(ports);
    c.params    = std::move(params);
    c.loc       = std::move(loc);
    cells.push_back(std::move(c));
    return cells.back().id;
}

CellId Module::add_anon_cell(std::string prefix,
                             CellKind kind,
                             std::map<std::string, SigSpec> ports,
                             std::map<std::string, ConstBits> params,
                             std::string type_name,
                             SourceLoc loc) {
    std::string name = "_" + prefix + "_" + std::to_string(cell_counter_++) + "_";
    return add_cell(std::move(name), kind, std::move(ports), std::move(params),
                    std::move(type_name), std::move(loc));
}

void Module::connect(SigSpec lhs, SigSpec rhs) {
    connections.push_back(Connection{std::move(lhs), std::move(rhs)});
}

Process& Module::add_process(Process proc) {
    processes.push_back(std::move(proc));
    return processes.back();
}

std::vector<WireId> Module::port_wires() const {
    std::vector<WireId> ports;
    for (const auto& w : wires) {
        if (w.is_port()) ports.push_back(w.id);
    }
    std::sort(ports.begin(), ports.end(), [this](WireId a, WireId b) {
        return wires[a].port_idx < wires[b].port_idx;
    });
    return ports;
}

void Module::rebuild_indices() {
    wire_by_name_.clear();
    for (uint32_t i = 0; i < wires.size(); ++i) {
        wires[i].id = i;
        wire_by_name_.emplace(wires[i].name, i);
    }
    for (uint32_t i = 0; i < cells.size(); ++i) {
        cells[i].id = i;
    }
}

namespace {

void mark_sig(const SigSpec& sig, std::vector<bool>& used) {
    for (const auto& c : sig.chunks()) {
        if (c.is_wire() && *c.wire < used.size()) used[*c.wire] = true;
    }
}

void mark_stmts(const std::vector<ProcStmt>& stmts, std::vector<bool>& used) {
    for (const auto& stmt : stmts) {
        if (const auto* a = std::get_if<ProcAssign>(&stmt)) {
            mark_sig(a->lhs, used);
            mark_sig(a->rhs, used);
        } else if (const auto* sw = std::get_if<std::unique_ptr<ProcSwitch>>(&stmt)) {
            if (!*sw) continue;
            mark_sig((*sw)->cond, used);
            for (const auto& k : (*sw)->cases) {
                for (const auto& cmp : k.compare) mark_sig(cmp, used);
                mark_stmts(k.body, used);
            }
        }
    }
}

void remap_sig(SigSpec& sig, const std::vector<WireId>& old_to_new) {
    SigSpec rebuilt;
    for (auto ch : sig.chunks()) {
        if (ch.is_wire()) ch.wire = old_to_new[*ch.wire];
        rebuilt.append(ch);
    }
    sig = std::move(rebuilt);
}

void remap_stmts(std::vector<ProcStmt>& stmts, const std::vector<WireId>& old_to_new) {
    for (auto& stmt : stmts) {
        if (auto* a = std::get_if<ProcAssign>(&stmt)) {
            remap_sig(a->lhs, old_to_new);
            remap_sig(a->rhs, old_to_new);
        } else if (auto* sw = std::get_if<std::unique_ptr<ProcSwitch>>(&stmt)) {
            if (!*sw) continue;
            remap_sig((*sw)->cond, old_to_new);
            for (auto& k : (*sw)->cases) {
                for (auto& cmp : k.compare) remap_sig(cmp, old_to_new);
                remap_stmts(k.body, old_to_new);
            }
        }
    }
}

} // namespace

uint32_t Module::prune_unused_wires() {
    std::vector<bool> used(wires.size(), false);
    for (size_t i = 0; i < wires.size(); ++i) {
        if (wires[i].is_port()) used[i] = true;
    }
    for (const auto& c : cells) {
        for (const auto& [_, sig] : c.ports) mark_sig(sig, used);
    }
    for (const auto& conn : connections) {
        mark_sig(conn.lhs, used);
        mark_sig(conn.rhs, used);
    }
    for (const auto& p : processes) {
        mark_stmts(p.root_body, used);
        for (const auto& s : p.syncs) {
            mark_sig(s.signal, used);
            for (const auto& a : s.actions) {
                mark_sig(a.lhs, used);
                mark_sig(a.rhs, used);
            }
        }
    }

    bool any_unused = false;
    for (bool u : used) {
        if (!u) { any_unused = true; break; }
    }
    if (!any_unused) return 0;

    std::vector<WireId> old_to_new(wires.size(), kInvalidId);
    std::vector<Wire> kept;
    kept.reserve(wires.size());
    for (size_t i = 0; i < wires.size(); ++i) {
        if (used[i]) {
            old_to_new[i] = static_cast<WireId>(kept.size());
            kept.push_back(std::move(wires[i]));
        }
    }
    const uint32_t removed = static_cast<uint32_t>(wires.size() - kept.size());

    wires = std::move(kept);
    for (auto& c : cells) {
        for (auto& [_, sig] : c.ports) remap_sig(sig, old_to_new);
    }
    for (auto& conn : connections) {
        remap_sig(conn.lhs, old_to_new);
        remap_sig(conn.rhs, old_to_new);
    }
    for (auto& p : processes) {
        remap_stmts(p.root_body, old_to_new);
        for (auto& s : p.syncs) {
            remap_sig(s.signal, old_to_new);
            for (auto& a : s.actions) {
                remap_sig(a.lhs, old_to_new);
                remap_sig(a.rhs, old_to_new);
            }
        }
    }
    rebuild_indices();
    return removed;
}

} // namespace neo::ir
