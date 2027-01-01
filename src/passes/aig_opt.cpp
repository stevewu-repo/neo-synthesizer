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

#include "neo/passes/aig_opt.hpp"
#include "neo/aig/aig.hpp"

#include <unordered_map>
#include <unordered_set>

namespace neo::passes {

namespace {

using namespace neo::ir;
using namespace neo::aig;

struct BitKey {
    WireId wire;
    uint32_t offset;
    bool operator==(const BitKey&) const = default;
};

struct BitKeyHash {
    size_t operator()(const BitKey& k) const {
        return (static_cast<size_t>(k.wire) << 16) ^ static_cast<size_t>(k.offset);
    }
};

struct Driver {
    const Cell* cell = nullptr;
    std::optional<SigBit> alias;
    bool is_cout = false;
};

bool optimize_module_aig(Module& mod,
                         const AigOptConfig& cfg,
                         AigOptStats& total_stats,
                         PassResult& res) {
    if (!mod.processes.empty()) {
        res.ok = false;
        res.errors.push_back("module " + mod.name + ": run proc_lower and bitblast before aig_opt");
        return false;
    }

    // Verify all cells are generic 1-bit gates (skip modules with unlowered cells/instances).
    std::vector<Cell> seq_cells;
    std::unordered_map<BitKey, Driver, BitKeyHash> drivers;
    std::unordered_set<BitKey, BitKeyHash> dff_q_bits;

    for (const auto& c : mod.cells) {
        if (!is_generic_gate(c.kind)) {
            res.warnings.push_back("module " + mod.name + ": skipping aig_opt due to non-generic cell " +
                                   c.name + " (" + cell_kind_name(c.kind) + ")");
            return false;
        }
        if (c.kind == CellKind::GDff || c.kind == CellKind::GSdff || c.kind == CellKind::GAdff) {
            seq_cells.push_back(c);
            SigBit qb = c.port("Q").bit(0);
            if (qb.is_wire()) dff_q_bits.insert(BitKey{*qb.wire, qb.offset});
        } else if (c.kind == CellKind::GFa || c.kind == CellKind::GHa) {
            SigBit sb = c.port("S").bit(0);
            SigBit cb = c.port("CO").bit(0);
            if (sb.is_wire()) drivers[BitKey{*sb.wire, sb.offset}] = Driver{&c, std::nullopt, false};
            if (cb.is_wire()) drivers[BitKey{*cb.wire, cb.offset}] = Driver{&c, std::nullopt, true};
        } else {
            SigBit yb = c.port("Y").bit(0);
            if (yb.is_wire()) {
                drivers[BitKey{*yb.wire, yb.offset}] = Driver{&c, std::nullopt, false};
            }
        }
    }

    for (const auto& conn : mod.connections) {
        auto lb = conn.lhs.to_bits();
        auto rb = conn.rhs.to_bits();
        for (size_t i = 0; i < lb.size(); ++i) {
            if (lb[i].is_wire()) {
                BitKey k{*lb[i].wire, lb[i].offset};
                if (!drivers.contains(k)) {
                    drivers[k] = Driver{nullptr, rb[i]};
                }
            }
        }
    }

    // Build AIG from combinational cones.
    Aig aig;
    std::unordered_map<BitKey, AigLit, BitKeyHash> bit_to_lit;
    std::vector<SigBit> pi_index_to_sigbit; // maps AIG PI index -> original SigBit

    auto register_pi = [&](const SigBit& sb) -> AigLit {
        BitKey k{*sb.wire, sb.offset};
        auto it = bit_to_lit.find(k);
        if (it != bit_to_lit.end()) return it->second;
        AigLit lit = aig.make_pi();
        bit_to_lit.emplace(k, lit);
        pi_index_to_sigbit.push_back(sb);
        return lit;
    };

    // Register primary inputs and DFF Q outputs as AIG PIs.
    for (const auto& w : mod.wires) {
        if (w.port_dir == PortDir::Input || w.port_dir == PortDir::InOut) {
            for (uint32_t i = 0; i < w.width; ++i) {
                register_pi(SigBit::from_wire(w.id, i));
            }
        }
    }
    for (const auto& c : seq_cells) {
        SigBit qb = c.port("Q").bit(0);
        if (qb.is_wire()) register_pi(qb);
    }

    std::unordered_set<BitKey, BitKeyHash> visiting;
    bool comb_loop = false;

    auto eval_bit = [&](const SigBit& sb, auto& self) -> AigLit {
        if (sb.is_const()) {
            return (sb.constant == Bit::One) ? kConst1 : kConst0;
        }
        BitKey k{*sb.wire, sb.offset};
        if (auto it = bit_to_lit.find(k); it != bit_to_lit.end()) {
            return it->second;
        }
        auto dit = drivers.find(k);
        if (dit == drivers.end()) {
            // Undriven internal bit: treat as PI so we preserve structure conservatively.
            return register_pi(sb);
        }
        if (!visiting.insert(k).second) {
            comb_loop = true;
            return kConst0;
        }

        AigLit out = kConst0;
        const Driver& d = dit->second;
        if (d.alias.has_value()) {
            out = self(*d.alias, self);
        } else if (d.cell) {
            const Cell& c = *d.cell;
            switch (c.kind) {
                case CellKind::GBuf:
                    out = self(c.port("A").bit(0), self);
                    break;
                case CellKind::GNot:
                    out = aig.make_not(self(c.port("A").bit(0), self));
                    break;
                case CellKind::GAnd:
                    out = aig.make_and(self(c.port("A").bit(0), self),
                                       self(c.port("B").bit(0), self));
                    break;
                case CellKind::GNand:
                    out = aig.make_nand(self(c.port("A").bit(0), self),
                                        self(c.port("B").bit(0), self));
                    break;
                case CellKind::GOr:
                    out = aig.make_or(self(c.port("A").bit(0), self),
                                      self(c.port("B").bit(0), self));
                    break;
                case CellKind::GNor:
                    out = aig.make_nor(self(c.port("A").bit(0), self),
                                       self(c.port("B").bit(0), self));
                    break;
                case CellKind::GXor:
                    out = aig.make_xor(self(c.port("A").bit(0), self),
                                       self(c.port("B").bit(0), self));
                    break;
                case CellKind::GXnor:
                    out = aig.make_xnor(self(c.port("A").bit(0), self),
                                        self(c.port("B").bit(0), self));
                    break;
                case CellKind::GMux:
                    out = aig.make_mux(self(c.port("A").bit(0), self),
                                       self(c.port("B").bit(0), self),
                                       self(c.port("S").bit(0), self));
                    break;
                case CellKind::GFa: {
                    AigLit a  = self(c.port("A").bit(0), self);
                    AigLit b  = self(c.port("B").bit(0), self);
                    AigLit ci = self(c.port("CI").bit(0), self);
                    AigLit ab = aig.make_xor(a, b);
                    out = d.is_cout
                              ? aig.make_or(aig.make_and(a, b), aig.make_and(ci, ab))
                              : aig.make_xor(ab, ci);
                    break;
                }
                case CellKind::GHa: {
                    AigLit a = self(c.port("A").bit(0), self);
                    AigLit b = self(c.port("B").bit(0), self);
                    out = d.is_cout ? aig.make_and(a, b) : aig.make_xor(a, b);
                    break;
                }
                default:
                    break;
            }
        }
        visiting.erase(k);
        bit_to_lit.emplace(k, out);
        return out;
    };

    // Collect POs: primary outputs (not directly driven by DFF Q) + DFF D/CLK/RST inputs.
    struct PoTarget {
        enum class Kind { PrimaryOut, DffD, DffClk, DffRst } kind;
        SigBit out_bit;       // for PrimaryOut
        size_t seq_idx = 0;   // for Dff*
        std::string rst_port; // "ARST" or "SRST"
    };
    std::vector<PoTarget> po_targets;

    for (const auto& w : mod.wires) {
        if (w.port_dir == PortDir::Output) {
            for (uint32_t i = 0; i < w.width; ++i) {
                BitKey k{w.id, i};
                if (dff_q_bits.contains(k)) continue; // driven directly by DFF Q
                AigLit l = eval_bit(SigBit::from_wire(w.id, i), eval_bit);
                aig.add_po(l);
                po_targets.push_back(PoTarget{PoTarget::Kind::PrimaryOut,
                                              SigBit::from_wire(w.id, i), 0, {}});
            }
        }
    }

    for (size_t i = 0; i < seq_cells.size(); ++i) {
        const auto& c = seq_cells[i];
        aig.add_po(eval_bit(c.port("D").bit(0), eval_bit));
        po_targets.push_back(PoTarget{PoTarget::Kind::DffD, {}, i, {}});

        aig.add_po(eval_bit(c.port("CLK").bit(0), eval_bit));
        po_targets.push_back(PoTarget{PoTarget::Kind::DffClk, {}, i, {}});

        if (c.kind == CellKind::GAdff) {
            aig.add_po(eval_bit(c.port("ARST").bit(0), eval_bit));
            po_targets.push_back(PoTarget{PoTarget::Kind::DffRst, {}, i, "ARST"});
        } else if (c.kind == CellKind::GSdff) {
            aig.add_po(eval_bit(c.port("SRST").bit(0), eval_bit));
            po_targets.push_back(PoTarget{PoTarget::Kind::DffRst, {}, i, "SRST"});
        }
    }

    if (comb_loop) {
        res.ok = false;
        res.errors.push_back("module " + mod.name + ": combinational loop detected during aig_opt");
        return false;
    }

    // Run AIG optimization pipeline!
    AigOptStats st;
    Aig opt = aig::optimize(aig, cfg, &st);
    total_stats.ands_before  += st.ands_before;
    total_stats.ands_after   += st.ands_after;
    total_stats.depth_before = std::max(total_stats.depth_before, st.depth_before);
    total_stats.depth_after  = std::max(total_stats.depth_after, st.depth_after);
    total_stats.fraig_merges += st.fraig_merges;
    total_stats.cut_rewrites += st.cut_rewrites;

    // Write optimized AIG back into Module as clean generic 1-bit gates ($_AND_, $_NOT_) + DFFs.
    mod.cells.clear();
    mod.connections.clear();

    const uint32_t n = opt.num_nodes();
    std::vector<SigBit> pos_sig(n, SigBit::from_const(Bit::Zero));
    std::vector<std::optional<SigBit>> neg_sig(n);
    neg_sig[0] = SigBit::from_const(Bit::One);

    // Map optimized AIG PIs back to original module SigBits.
    for (size_t i = 0; i < opt.pis().size(); ++i) {
        pos_sig[opt.pis()[i]] = pi_index_to_sigbit[i];
    }

    auto get_lit_sig = [&](AigLit lit) -> SigBit {
        const uint32_t v = aig_var(lit);
        if (!aig_is_neg(lit)) return pos_sig[v];
        if (!neg_sig[v].has_value()) {
            WireId nw = mod.add_temp_wire("aig_n", 1);
            mod.add_anon_cell("not", CellKind::GNot,
                              {{"A", SigSpec(pos_sig[v])}, {"Y", mod.wire_sig(nw)}});
            neg_sig[v] = SigBit::from_wire(nw, 0);
        }
        return *neg_sig[v];
    };

    for (uint32_t v = 1; v < n; ++v) {
        const AigNode& node = opt.node(v);
        if (!node.is_and()) continue;
        SigBit a_bit = get_lit_sig(node.left);
        SigBit b_bit = get_lit_sig(node.right);
        WireId yw = mod.add_temp_wire("aig", 1);
        mod.add_anon_cell("and", CellKind::GAnd,
                          {{"A", SigSpec(a_bit)},
                           {"B", SigSpec(b_bit)},
                           {"Y", mod.wire_sig(yw)}});
        pos_sig[v] = SigBit::from_wire(yw, 0);
    }

    // Reconnect all POs and sequential cells.
    for (size_t i = 0; i < po_targets.size(); ++i) {
        SigBit drv = get_lit_sig(opt.pos()[i]);
        const auto& t = po_targets[i];
        switch (t.kind) {
            case PoTarget::Kind::PrimaryOut:
                if (drv != t.out_bit) {
                    mod.connect(SigSpec(t.out_bit), SigSpec(drv));
                }
                break;
            case PoTarget::Kind::DffD:
                seq_cells[t.seq_idx].ports["D"] = SigSpec(drv);
                break;
            case PoTarget::Kind::DffClk:
                seq_cells[t.seq_idx].ports["CLK"] = SigSpec(drv);
                break;
            case PoTarget::Kind::DffRst:
                seq_cells[t.seq_idx].ports[t.rst_port] = SigSpec(drv);
                break;
        }
    }

    for (auto& sc : seq_cells) {
        sc.id = static_cast<CellId>(mod.cells.size());
        mod.cells.push_back(std::move(sc));
    }
    mod.rebuild_indices();
    mod.prune_unused_wires();
    return true;
}

} // namespace

PassResult AigOptPass::run(ir::Design& design) {
    PassResult res;
    last_stats_ = {};
    for (auto& mod : design.modules) {
        if (optimize_module_aig(mod, cfg_, last_stats_, res)) {
            res.changed = true;
        }
        if (!res.ok) return res;
    }
    return res;
}

} // namespace neo::passes
