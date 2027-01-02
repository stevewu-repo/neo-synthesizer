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

#include "neo/ir/verifier.hpp"

#include <unordered_set>

namespace neo::ir {

namespace {

void check_sigspec(const Module& mod,
                   const SigSpec& sig,
                   const std::string& ctx,
                   VerificationResult& res) {
    uint32_t sum_width = 0;
    for (const auto& c : sig.chunks()) {
        sum_width += c.width;
        if (c.is_const()) {
            if (c.constant.width() != c.width) {
                res.add_error(ctx + ": constant chunk width mismatch");
            }
        } else {
            const WireId wid = *c.wire;
            if (wid >= mod.wires.size()) {
                res.add_error(ctx + ": references invalid WireId " + std::to_string(wid));
            } else {
                const Wire& w = mod.wires[wid];
                if (c.offset + c.width > w.width) {
                    res.add_error(ctx + ": slice [" + std::to_string(c.offset + c.width - 1) +
                                  ":" + std::to_string(c.offset) + "] exceeds width " +
                                  std::to_string(w.width) + " of wire '" + w.name + "'");
                }
            }
        }
    }
    if (sum_width != sig.width()) {
        res.add_error(ctx + ": cached SigSpec width does not match chunk sum");
    }
}

void check_stmts(const Module& mod,
                 const std::vector<ProcStmt>& stmts,
                 const std::string& ctx,
                 VerificationResult& res) {
    for (const auto& stmt : stmts) {
        if (const auto* assign = std::get_if<ProcAssign>(&stmt)) {
            check_sigspec(mod, assign->lhs, ctx + " assign lhs", res);
            check_sigspec(mod, assign->rhs, ctx + " assign rhs", res);
            if (assign->lhs.width() != assign->rhs.width()) {
                res.add_error(ctx + ": process assignment width mismatch (" +
                              std::to_string(assign->lhs.width()) + " vs " +
                              std::to_string(assign->rhs.width()) + ")");
            }
        } else if (const auto* sw_ptr = std::get_if<std::unique_ptr<ProcSwitch>>(&stmt)) {
            const auto& sw = **sw_ptr;
            check_sigspec(mod, sw.cond, ctx + " switch cond", res);
            for (const auto& kase : sw.cases) {
                for (const auto& cmp : kase.compare) {
                    check_sigspec(mod, cmp, ctx + " case compare", res);
                    if (cmp.width() != sw.cond.width()) {
                        res.add_error(ctx + ": switch case width mismatch (" +
                                      std::to_string(cmp.width()) + " vs " +
                                      std::to_string(sw.cond.width()) + ")");
                    }
                }
                check_stmts(mod, kase.body, ctx, res);
            }
        }
    }
}

void require_port(const Cell& cell,
                  const std::string& port,
                  const std::string& ctx,
                  VerificationResult& res) {
    if (!cell.has_port(port)) {
        res.add_error(ctx + ": missing required port '" + port + "'");
    }
}

void require_width(const Cell& cell,
                   const std::string& port,
                   uint32_t expected,
                   const std::string& ctx,
                   VerificationResult& res) {
    if (cell.has_port(port) && cell.port(port).width() != expected) {
        res.add_error(ctx + ": port '" + port + "' expected width " +
                      std::to_string(expected) + ", got " +
                      std::to_string(cell.port(port).width()));
    }
}

} // namespace

VerificationResult verify(const Module& mod) {
    VerificationResult res;
    std::unordered_set<std::string> wire_names;
    std::unordered_set<std::string> cell_names;

    for (size_t i = 0; i < mod.wires.size(); ++i) {
        const auto& w = mod.wires[i];
        if (w.id != i) {
            res.add_error("module " + mod.name + ": wire '" + w.name + "' has mismatched id");
        }
        if (w.width == 0) {
            res.add_error("module " + mod.name + ": wire '" + w.name + "' has zero width");
        }
        if (!wire_names.insert(w.name).second) {
            res.add_error("module " + mod.name + ": duplicate wire name '" + w.name + "'");
        }
    }

    for (size_t i = 0; i < mod.cells.size(); ++i) {
        const auto& c = mod.cells[i];
        const std::string ctx = "module " + mod.name + " cell " + c.name;
        if (c.id != i) {
            res.add_error(ctx + ": mismatched cell id");
        }
        if (!cell_names.insert(c.name).second) {
            res.add_error(ctx + ": duplicate cell name");
        }
        for (const auto& [pname, sig] : c.ports) {
            check_sigspec(mod, sig, ctx + "." + pname, res);
        }

        // Basic port checks for key built-in cell kinds
        switch (c.kind) {
            case CellKind::Mux:
                require_port(c, "A", ctx, res);
                require_port(c, "B", ctx, res);
                require_port(c, "S", ctx, res);
                require_port(c, "Y", ctx, res);
                require_width(c, "S", 1, ctx, res);
                if (c.has_port("A") && c.has_port("B") && c.has_port("Y")) {
                    const uint32_t w = c.port("Y").width();
                    if (c.port("A").width() != w || c.port("B").width() != w) {
                        res.add_error(ctx + ": $mux A/B/Y widths must match");
                    }
                }
                break;
            case CellKind::DynMux:
                require_port(c, "A", ctx, res);
                require_port(c, "S", ctx, res);
                require_port(c, "Y", ctx, res);
                if (c.has_port("A") && c.has_port("S") && c.has_port("Y")) {
                    const uint32_t ew = c.port("Y").width();
                    const uint32_t aw = c.port("A").width();
                    if (ew == 0 || c.port("S").width() == 0 || aw < ew || (aw % ew) != 0) {
                        res.add_error(ctx + ": $dynmux A width must be a positive multiple of Y width");
                    }
                }
                break;
            case CellKind::Dff:
            case CellKind::Sdff:
            case CellKind::Adff:
                require_port(c, "CLK", ctx, res);
                require_port(c, "D", ctx, res);
                require_port(c, "Q", ctx, res);
                require_width(c, "CLK", 1, ctx, res);
                if (c.kind == CellKind::Sdff) {
                    require_port(c, "SRST", ctx, res);
                    require_width(c, "SRST", 1, ctx, res);
                }
                if (c.kind == CellKind::Adff) {
                    require_port(c, "ARST", ctx, res);
                    require_width(c, "ARST", 1, ctx, res);
                }
                if (c.has_port("D") && c.has_port("Q") &&
                    c.port("D").width() != c.port("Q").width()) {
                    res.add_error(ctx + ": D and Q widths must match");
                }
                break;
            case CellKind::GNot:
            case CellKind::GBuf:
                require_port(c, "A", ctx, res);
                require_port(c, "Y", ctx, res);
                require_width(c, "A", 1, ctx, res);
                require_width(c, "Y", 1, ctx, res);
                break;
            case CellKind::GAnd:
            case CellKind::GOr:
            case CellKind::GXor:
            case CellKind::GNand:
            case CellKind::GNor:
            case CellKind::GXnor:
                require_port(c, "A", ctx, res);
                require_port(c, "B", ctx, res);
                require_port(c, "Y", ctx, res);
                require_width(c, "A", 1, ctx, res);
                require_width(c, "B", 1, ctx, res);
                require_width(c, "Y", 1, ctx, res);
                break;
            case CellKind::GMux:
                require_port(c, "A", ctx, res);
                require_port(c, "B", ctx, res);
                require_port(c, "S", ctx, res);
                require_port(c, "Y", ctx, res);
                require_width(c, "A", 1, ctx, res);
                require_width(c, "B", 1, ctx, res);
                require_width(c, "S", 1, ctx, res);
                require_width(c, "Y", 1, ctx, res);
                break;
            case CellKind::GFa:
                require_port(c, "A", ctx, res);
                require_port(c, "B", ctx, res);
                require_port(c, "CI", ctx, res);
                require_port(c, "S", ctx, res);
                require_port(c, "CO", ctx, res);
                require_width(c, "A", 1, ctx, res);
                require_width(c, "B", 1, ctx, res);
                require_width(c, "CI", 1, ctx, res);
                require_width(c, "S", 1, ctx, res);
                require_width(c, "CO", 1, ctx, res);
                break;
            case CellKind::GHa:
                require_port(c, "A", ctx, res);
                require_port(c, "B", ctx, res);
                require_port(c, "S", ctx, res);
                require_port(c, "CO", ctx, res);
                require_width(c, "A", 1, ctx, res);
                require_width(c, "B", 1, ctx, res);
                require_width(c, "S", 1, ctx, res);
                require_width(c, "CO", 1, ctx, res);
                break;
            case CellKind::GDff:
            case CellKind::GSdff:
            case CellKind::GAdff:
                require_port(c, "CLK", ctx, res);
                require_port(c, "D", ctx, res);
                require_port(c, "Q", ctx, res);
                require_width(c, "CLK", 1, ctx, res);
                require_width(c, "D", 1, ctx, res);
                require_width(c, "Q", 1, ctx, res);
                break;
            default:
                break;
        }
    }

    for (size_t i = 0; i < mod.connections.size(); ++i) {
        const auto& conn = mod.connections[i];
        const std::string ctx = "module " + mod.name + " connection #" + std::to_string(i);
        check_sigspec(mod, conn.lhs, ctx + " lhs", res);
        check_sigspec(mod, conn.rhs, ctx + " rhs", res);
        if (conn.lhs.width() != conn.rhs.width()) {
            res.add_error(ctx + ": width mismatch (" +
                          std::to_string(conn.lhs.width()) + " vs " +
                          std::to_string(conn.rhs.width()) + ")");
        }
    }

    for (const auto& proc : mod.processes) {
        const std::string ctx = "module " + mod.name + " process " + proc.name;
        check_stmts(mod, proc.root_body, ctx, res);
        for (const auto& sync : proc.syncs) {
            if (sync.kind != SyncKind::Always) {
                check_sigspec(mod, sync.signal, ctx + " sync signal", res);
                if (sync.signal.width() != 1) {
                    res.add_error(ctx + ": sync signal must be 1-bit");
                }
            }
            for (const auto& act : sync.actions) {
                check_sigspec(mod, act.lhs, ctx + " sync lhs", res);
                check_sigspec(mod, act.rhs, ctx + " sync rhs", res);
                if (act.lhs.width() != act.rhs.width()) {
                    res.add_error(ctx + ": sync action width mismatch (" +
                                  std::to_string(act.lhs.width()) + " vs " +
                                  std::to_string(act.rhs.width()) + ")");
                }
            }
        }
    }

    return res;
}

VerificationResult verify(const Design& design) {
    VerificationResult total;
    std::unordered_set<std::string> mod_names;

    if (design.top_module && *design.top_module >= design.modules.size()) {
        total.add_error("design: top_module index out of bounds");
    }

    for (size_t i = 0; i < design.modules.size(); ++i) {
        const auto& m = design.modules[i];
        if (m.id != i) {
            total.add_error("design: module '" + m.name + "' has mismatched id");
        }
        if (!mod_names.insert(m.name).second) {
            total.add_error("design: duplicate module name '" + m.name + "'");
        }
        auto r = verify(m);
        for (auto& e : r.errors) total.add_error(std::move(e));
        for (auto& w : r.warnings) total.add_warning(std::move(w));
    }

    return total;
}

} // namespace neo::ir
