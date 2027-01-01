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

#include "neo/ir/printer.hpp"

#include <sstream>

namespace neo::ir {

namespace {

void print_chunk(std::ostream& os, const Module& mod, const SigChunk& c) {
    if (c.is_const()) {
        os << c.constant.to_verilog_string();
        return;
    }
    const WireId wid = *c.wire;
    if (wid >= mod.wires.size()) {
        os << "<invalid_wire:" << wid << ">";
        return;
    }
    const Wire& w = mod.wires[wid];
    os << w.name;
    if (c.offset == 0 && c.width == w.width) return;
    if (c.width == 1) {
        os << "[" << c.offset << "]";
    } else {
        os << "[" << (c.offset + c.width - 1) << ":" << c.offset << "]";
    }
}

void indent(std::ostream& os, int depth) {
    for (int i = 0; i < depth; ++i) os << "  ";
}

void print_stmts(std::ostream& os, const Module& mod,
                 const std::vector<ProcStmt>& stmts, int depth) {
    for (const auto& stmt : stmts) {
        if (const auto* assign = std::get_if<ProcAssign>(&stmt)) {
            indent(os, depth);
            os << "assign ";
            print_sigspec(os, mod, assign->lhs);
            os << " = ";
            print_sigspec(os, mod, assign->rhs);
            os << "\n";
        } else if (const auto* sw_ptr = std::get_if<std::unique_ptr<ProcSwitch>>(&stmt)) {
            const auto& sw = **sw_ptr;
            indent(os, depth);
            os << "switch ";
            print_sigspec(os, mod, sw.cond);
            os << "\n";
            for (const auto& kase : sw.cases) {
                indent(os, depth + 1);
                if (kase.is_default()) {
                    os << "default:\n";
                } else {
                    os << "case ";
                    for (size_t i = 0; i < kase.compare.size(); ++i) {
                        if (i > 0) os << ", ";
                        print_sigspec(os, mod, kase.compare[i]);
                    }
                    os << ":\n";
                }
                print_stmts(os, mod, kase.body, depth + 2);
            }
            indent(os, depth);
            os << "end\n";
        }
    }
}

} // namespace

void print_sigspec(std::ostream& os, const Module& mod, const SigSpec& sig) {
    if (sig.empty()) {
        os << "{}";
        return;
    }
    const auto& chunks = sig.chunks();
    if (chunks.size() == 1) {
        print_chunk(os, mod, chunks[0]);
        return;
    }
    // Print MSB-first (standard Verilog concatenation order).
    os << "{ ";
    for (auto it = chunks.rbegin(); it != chunks.rend(); ++it) {
        if (it != chunks.rbegin()) os << ", ";
        print_chunk(os, mod, *it);
    }
    os << " }";
}

void print_module(std::ostream& os, const Module& mod) {
    os << "module " << mod.name << "\n";

    for (const auto& w : mod.wires) {
        os << "  " << port_dir_name(w.port_dir);
        if (w.is_signed) os << " signed";
        if (w.width > 1) os << " [" << (w.width - 1) << ":0]";
        os << " " << w.name << "\n";
    }

    for (const auto& c : mod.cells) {
        const std::string kind_str =
            (c.kind == CellKind::Instance || c.kind == CellKind::TargetCell)
                ? c.type_name
                : std::string(cell_kind_name(c.kind));
        os << "  cell " << kind_str << " " << c.name << "\n";
        for (const auto& [pname, pval] : c.params) {
            os << "    param " << pname << " " << pval.to_verilog_string() << "\n";
        }
        for (const auto& [port_name, sig] : c.ports) {
            os << "    connect ." << port_name << " ";
            print_sigspec(os, mod, sig);
            os << "\n";
        }
        os << "  end\n";
    }

    for (const auto& proc : mod.processes) {
        os << "  process " << proc.name << "\n";
        print_stmts(os, mod, proc.root_body, 2);
        for (const auto& sync : proc.syncs) {
            os << "    sync " << sync_kind_name(sync.kind);
            if (!sync.signal.empty()) {
                os << " ";
                print_sigspec(os, mod, sync.signal);
            }
            os << "\n";
            for (const auto& act : sync.actions) {
                os << "      update ";
                print_sigspec(os, mod, act.lhs);
                os << " <= ";
                print_sigspec(os, mod, act.rhs);
                os << "\n";
            }
        }
        os << "  end\n";
    }

    for (const auto& conn : mod.connections) {
        os << "  connect ";
        print_sigspec(os, mod, conn.lhs);
        os << " = ";
        print_sigspec(os, mod, conn.rhs);
        os << "\n";
    }

    os << "end\n";
}

void print_design(std::ostream& os, const Design& design) {
    if (design.top_module && *design.top_module < design.modules.size()) {
        os << "# top: " << design.modules[*design.top_module].name << "\n";
    }
    for (size_t i = 0; i < design.modules.size(); ++i) {
        if (i > 0) os << "\n";
        print_module(os, design.modules[i]);
    }
}

std::string dump_ir(const Module& mod) {
    std::ostringstream oss;
    print_module(oss, mod);
    return oss.str();
}

std::string dump_ir(const Design& design) {
    std::ostringstream oss;
    print_design(oss, design);
    return oss.str();
}

} // namespace neo::ir
