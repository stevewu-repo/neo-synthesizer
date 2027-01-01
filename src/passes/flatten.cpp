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

#include "neo/passes/flatten.hpp"

#include <cctype>
#include <queue>
#include <unordered_map>
#include <unordered_set>

namespace neo::passes {

namespace {

using namespace neo::ir;

SigSpec remap_sig(const SigSpec& sig, const std::vector<WireId>& wire_map) {
    SigSpec out;
    for (auto ch : sig.chunks()) {
        if (ch.is_wire()) ch.wire = wire_map[*ch.wire];
        out.append(ch);
    }
    return out;
}

std::vector<ProcStmt> remap_stmts(const std::vector<ProcStmt>& stmts,
                                  const std::vector<WireId>& wire_map) {
    std::vector<ProcStmt> out;
    out.reserve(stmts.size());
    for (const auto& stmt : stmts) {
        if (const auto* a = std::get_if<ProcAssign>(&stmt)) {
            out.push_back(ProcAssign{remap_sig(a->lhs, wire_map), remap_sig(a->rhs, wire_map)});
        } else if (const auto* sw = std::get_if<std::unique_ptr<ProcSwitch>>(&stmt)) {
            if (!*sw) continue;
            auto nsw = std::make_unique<ProcSwitch>();
            nsw->cond = remap_sig((*sw)->cond, wire_map);
            for (const auto& k : (*sw)->cases) {
                ProcCase nk;
                for (const auto& cmp : k.compare) nk.compare.push_back(remap_sig(cmp, wire_map));
                nk.body = remap_stmts(k.body, wire_map);
                nsw->cases.push_back(std::move(nk));
            }
            out.push_back(std::move(nsw));
        }
    }
    return out;
}

bool flatten_module(Design& design,
                    ModuleId mod_id,
                    std::unordered_set<ModuleId>& visiting,
                    PassResult& res,
                    bool& changed) {
    if (!visiting.insert(mod_id).second) {
        res.ok = false;
        res.errors.push_back("flatten: cyclic module instantiation detected at '" +
                             design.modules[mod_id].name + "'");
        return false;
    }

    // Check if this module has any Instance cells.
    bool has_inst = false;
    for (const auto& c : design.modules[mod_id].cells) {
        if (c.kind == CellKind::Instance) {
            has_inst = true;
            break;
        }
    }
    if (!has_inst) {
        visiting.erase(mod_id);
        return true;
    }

    // First flatten any child modules referenced by instances.
    std::vector<std::string> child_names;
    for (const auto& c : design.modules[mod_id].cells) {
        if (c.kind == CellKind::Instance) child_names.push_back(c.type_name);
    }
    for (const auto& cname : child_names) {
        Module* child = design.find_module(cname);
        if (!child) {
            // External blackbox / hard macro (e.g. SRAM) — preserve intact!
            continue;
        }
        if (!flatten_module(design, child->id, visiting, res, changed)) {
            visiting.erase(mod_id);
            return false;
        }
    }

    // Inline each resolvable Instance cell into `mod`; keep external blackboxes intact.
    Module& mod = design.modules[mod_id];
    auto orig_cells = std::move(mod.cells);
    mod.cells.clear();

    for (auto& inst : orig_cells) {
        if (inst.kind != CellKind::Instance) {
            inst.id = static_cast<CellId>(mod.cells.size());
            mod.cells.push_back(std::move(inst));
            continue;
        }

        const Module* child = design.find_module(inst.type_name);
        if (!child) {
            inst.id = static_cast<CellId>(mod.cells.size());
            mod.cells.push_back(std::move(inst));
            continue;
        }
        const std::string prefix = inst.name + "__";
        const std::string inst_rtl =
            inst.rtl_hier_name.empty() ? inst.name : inst.rtl_hier_name;

        // 1. Clone all wires of child into parent with hierarchical prefix and RTL metadata.
        std::vector<WireId> wire_map(child->wires.size(), kInvalidId);
        for (size_t i = 0; i < child->wires.size(); ++i) {
            const Wire& cw = child->wires[i];
            std::string wname = prefix + cw.name;
            uint32_t suffix = 0;
            while (mod.find_wire(wname).has_value()) {
                wname = prefix + cw.name + "_" + std::to_string(suffix++);
            }
            WireId nw = mod.add_wire(std::move(wname), cw.width, PortDir::None,
                                     cw.is_signed, cw.loc);
            const std::string cw_rtl =
                cw.rtl_hier_name.empty() ? cw.name : cw.rtl_hier_name;
            mod.wires[nw].rtl_hier_name = inst_rtl + "/" + cw_rtl;
            mod.wires[nw].dims = cw.dims;
            wire_map[i] = nw;
        }

        // 2. Wire up port connections according to port direction.
        for (const auto& cw : child->wires) {
            if (!cw.is_port()) continue;
            auto pit = inst.ports.find(cw.name);
            if (pit == inst.ports.end()) continue;
            SigSpec child_sig = mod.wire_sig(wire_map[cw.id]);
            SigSpec ext_sig   = pit->second;
            if (ext_sig.width() != child_sig.width()) {
                ext_sig = ext_sig.resized(child_sig.width(), cw.is_signed);
            }
            if (cw.port_dir == PortDir::Output) {
                mod.connect(ext_sig, child_sig);
            } else {
                mod.connect(child_sig, ext_sig);
            }
        }

        // 3. Clone child cells, connections, and processes with remapped WireIds.
        for (const auto& cc : child->cells) {
            std::map<std::string, SigSpec> remapped_ports;
            for (const auto& [pname, sig] : cc.ports) {
                remapped_ports[pname] = remap_sig(sig, wire_map);
            }
            CellId ncid = mod.add_cell(prefix + cc.name, cc.kind, std::move(remapped_ports),
                                       cc.params, cc.type_name, cc.loc);
            const std::string cc_rtl =
                cc.rtl_hier_name.empty() ? cc.name : cc.rtl_hier_name;
            mod.cells[ncid].rtl_hier_name = inst_rtl + "/" + cc_rtl;
        }

        for (const auto& conn : child->connections) {
            mod.connect(remap_sig(conn.lhs, wire_map), remap_sig(conn.rhs, wire_map));
        }

        for (const auto& cp : child->processes) {
            Process np;
            np.name      = prefix + cp.name;
            np.root_body = remap_stmts(cp.root_body, wire_map);
            np.loc       = cp.loc;
            for (const auto& s : cp.syncs) {
                ProcSync ns;
                ns.kind   = s.kind;
                ns.signal = remap_sig(s.signal, wire_map);
                for (const auto& a : s.actions) {
                    ns.actions.push_back(ProcAssign{remap_sig(a.lhs, wire_map),
                                                    remap_sig(a.rhs, wire_map)});
                }
                np.syncs.push_back(std::move(ns));
            }
            mod.add_process(std::move(np));
        }

        changed = true;
    }

    mod.rebuild_indices();
    visiting.erase(mod_id);
    return true;
}

/// Walk the pre-flatten module hierarchy top-down (BFS, parent before child) and record
/// SVF `guide_uniquify` entries for every resolvable submodule whose RTL definition is
/// instantiated more than once. Without `guide_uniquify`, Formality resolves hierarchical
/// paths in `guide_reg_constant` and `guide_reg_merging` to shared module definitions,
/// causing cross-instance collisions and rejected guidance.
void collect_uniquifies(const Design& design, ModuleId top_id, formal::GuidanceLog& guidance) {
    struct Node {
        ModuleId mod_id;
        std::string hier_path;
        std::string def_name;
    };

    std::vector<Node> bfs_nodes;
    std::unordered_map<std::string, uint32_t> def_counts;

    struct QueueItem {
        ModuleId mod_id;
        std::string prefix;
        uint32_t depth;
    };
    std::queue<QueueItem> q;
    q.push({top_id, "", 0});

    constexpr uint32_t kMaxDepth = 64;
    while (!q.empty()) {
        auto item = std::move(q.front());
        q.pop();
        if (item.depth >= kMaxDepth) continue;
        const Module& mod = design.modules[item.mod_id];
        for (const auto& c : mod.cells) {
            if (c.kind != CellKind::Instance) continue;
            const Module* child = design.find_module(c.type_name);
            if (!child) continue; // External blackbox / hard macro (e.g. SRAM)
            // Skip empty leaf sink/stub modules (no cells, no connections, no processes,
            // e.g. unused power-bus sink cells): Formality treats them as leaf blackboxes
            // and ignores ungroup on them, so omitting them avoids thousands of no-op SVF lines.
            if (child->cells.empty() && child->connections.empty() && child->processes.empty()) {
                continue;
            }
            const std::string inst_rtl = c.rtl_hier_name.empty() ? c.name : c.rtl_hier_name;
            const std::string hier = item.prefix.empty() ? inst_rtl : (item.prefix + "/" + inst_rtl);
            const std::string def = child->rtl_def_name.empty() ? child->name : child->rtl_def_name;
            def_counts[def]++;
            bfs_nodes.push_back(Node{child->id, hier, def});
            q.push({child->id, hier, item.depth + 1});
        }
    }

    auto sanitize = [](const std::string& s) {
        std::string out;
        out.reserve(s.size());
        for (unsigned char ch : s) {
            if (std::isalnum(ch) || ch == '_') out.push_back(static_cast<char>(ch));
            else out.push_back('_');
        }
        return out.empty() ? std::string("mod") : out;
    };

    std::unordered_map<std::string, uint32_t> uniq_idx;
    for (const auto& n : bfs_nodes) {
        if (def_counts[n.def_name] <= 1) continue;
        const uint32_t idx = uniq_idx[n.def_name]++;
        guidance.uniquifies.push_back(formal::UniquifyEvent{
            n.hier_path,
            sanitize(n.def_name) + "_neo_u" + std::to_string(idx),
        });
    }

    // Emit bottom-up `guide_ungroup` (deepest child first, top-level direct child last)
    // so Formality physically collapses every parent design boundary into `top` before
    // cross-module `guide_reg_merging` runs.
    const std::string& top_name = design.modules[top_id].name;
    for (auto it = bfs_nodes.rbegin(); it != bfs_nodes.rend(); ++it) {
        guidance.ungroups.push_back(formal::UngroupEvent{
            top_name,
            it->hier_path,
            it->def_name,
        });
    }
}

} // namespace

PassResult FlattenPass::run(ir::Design& design) {
    PassResult res;
    if (!design.top_module.has_value() || *design.top_module >= design.modules.size()) {
        return res;
    }

    if (guidance_) {
        collect_uniquifies(design, *design.top_module, *guidance_);
    }

    std::unordered_set<ir::ModuleId> visiting;
    bool changed = false;
    if (!flatten_module(design, *design.top_module, visiting, res, changed)) {
        return res;
    }

    if (changed) {
        // Keep only the flattened top module in Design.
        ir::Module top = std::move(design.modules[*design.top_module]);
        top.id = 0;
        design.modules.clear();
        design.modules.push_back(std::move(top));
        design.top_module = 0;
        res.changed = true;
    }
    return res;
}

} // namespace neo::passes
