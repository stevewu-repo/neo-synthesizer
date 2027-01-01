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

#include "neo/formal/cec.hpp"
#include "neo/formal/sat_solver.hpp"

#include <sstream>
#include <unordered_map>

namespace neo::formal {

std::string Counterexample::to_string() const {
    std::ostringstream oss;
    oss << "Counterexample:\n";
    oss << "  Inputs / DFF Q state:\n";
    for (const auto& [name, val] : inputs) {
        oss << "    " << name << " = " << (val ? "1" : "0") << "\n";
    }
    oss << "  Mismatched outputs:\n";
    for (const auto& m : mismatches) {
        oss << "    " << m.signal_name << "[" << m.bit_index << "]"
            << (m.is_dff_next_state ? " (DFF.D)" : "")
            << ": gold=" << (m.gold_val ? "1" : "0")
            << ", gate=" << (m.gate_val ? "1" : "0") << "\n";
    }
    return oss.str();
}

namespace {

using namespace neo::ir;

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

struct DffInfo {
    std::string q_name;
    uint32_t q_bit = 0;
    CellKind kind = CellKind::GDff;
    SigBit q;
    SigBit clk;
    SigBit d;
    std::optional<SigBit> en;
    std::optional<SigBit> rst;
    bool clk_polarity = true;
    bool en_polarity  = true;
    bool rst_polarity = true;
    bool rst_value = false;
    bool phase_inverted = false;
};

struct TseitinEncoder {
    ISatSolver& sat;
    Lit const_true;
    Lit const_false;

    explicit TseitinEncoder(ISatSolver& s) : sat(s) {
        const_true = sat.new_var();
        sat.add_clause({const_true});
        const_false = -const_true;
    }

    // y <=> ~a
    void eq_not(Lit y, Lit a) {
        sat.add_clause({-y, -a});
        sat.add_clause({y, a});
    }

    // y <=> a
    void eq_buf(Lit y, Lit a) {
        sat.add_clause({-y, a});
        sat.add_clause({y, -a});
    }

    // y <=> (a & b)
    void eq_and(Lit y, Lit a, Lit b) {
        sat.add_clause({-y, a});
        sat.add_clause({-y, b});
        sat.add_clause({y, -a, -b});
    }

    // y <=> (a | b)
    void eq_or(Lit y, Lit a, Lit b) {
        sat.add_clause({-y, a, b});
        sat.add_clause({y, -a});
        sat.add_clause({y, -b});
    }

    // y <=> (a ^ b)
    void eq_xor(Lit y, Lit a, Lit b) {
        sat.add_clause({-y, a, b});
        sat.add_clause({-y, -a, -b});
        sat.add_clause({y, -a, b});
        sat.add_clause({y, a, -b});
    }

    // y <=> (s ? b : a)
    void eq_mux(Lit y, Lit a, Lit b, Lit s) {
        // When s=0: y <=> a
        sat.add_clause({s, -y, a});
        sat.add_clause({s, y, -a});
        // When s=1: y <=> b
        sat.add_clause({-s, -y, b});
        sat.add_clause({-s, y, -b});
        // Redundant consensus clauses help unit propagation when a == b
        sat.add_clause({-y, a, b});
        sat.add_clause({y, -a, -b});
    }

    Lit make_xor(Lit a, Lit b) {
        Lit y = sat.new_var();
        eq_xor(y, a, b);
        return y;
    }
};

struct CircuitEncoding {
    std::unordered_map<BitKey, Lit, BitKeyHash> bit_to_lit;
    std::map<std::string, DffInfo> dffs; // keyed by "wire[bit]"

    Lit lit_of(const SigBit& b, TseitinEncoder& enc) {
        if (b.is_const()) {
            if (b.constant == Bit::One) return enc.const_true;
            if (b.constant == Bit::Zero) return enc.const_false;
            // X/Z treated as free unconstrained variable (conservative).
            return enc.sat.new_var();
        }
        BitKey key{*b.wire, b.offset};
        auto it = bit_to_lit.find(key);
        if (it != bit_to_lit.end()) return it->second;
        Lit v = enc.sat.new_var();
        bit_to_lit.emplace(key, v);
        return v;
    }
};

std::string format_bit_name(const Module& mod, const SigBit& b) {
    if (!b.is_wire()) return "<const>";
    return mod.wires[*b.wire].name + "[" + std::to_string(b.offset) + "]";
}

Lit encode_bool_expr(const tech::BoolExpr& expr,
                     const Cell& cell,
                     TseitinEncoder& enc,
                     CircuitEncoding& out) {
    switch (expr.kind) {
        case tech::BoolExpr::Kind::Const0: return enc.const_false;
        case tech::BoolExpr::Kind::Const1: return enc.const_true;
        case tech::BoolExpr::Kind::Var: {
            auto it = cell.ports.find(expr.var);
            if (it == cell.ports.end() || it->second.empty()) return enc.const_false;
            return out.lit_of(it->second.bit(0), enc);
        }
        case tech::BoolExpr::Kind::Not:
            return -encode_bool_expr(*expr.left, cell, enc, out);
        case tech::BoolExpr::Kind::And: {
            Lit a = encode_bool_expr(*expr.left, cell, enc, out);
            Lit b = encode_bool_expr(*expr.right, cell, enc, out);
            Lit y = enc.sat.new_var();
            enc.eq_and(y, a, b);
            return y;
        }
        case tech::BoolExpr::Kind::Or: {
            Lit a = encode_bool_expr(*expr.left, cell, enc, out);
            Lit b = encode_bool_expr(*expr.right, cell, enc, out);
            Lit y = enc.sat.new_var();
            enc.eq_or(y, a, b);
            return y;
        }
        case tech::BoolExpr::Kind::Xor: {
            Lit a = encode_bool_expr(*expr.left, cell, enc, out);
            Lit b = encode_bool_expr(*expr.right, cell, enc, out);
            Lit y = enc.sat.new_var();
            enc.eq_xor(y, a, b);
            return y;
        }
    }
    return enc.const_false;
}

bool encode_module(const Module& mod,
                   TseitinEncoder& enc,
                   CircuitEncoding& out,
                   const std::map<std::string, Lit>& shared_inputs,
                   const tech::LibertyLibrary* lib,
                   EquivResult& res,
                   const std::string& label) {
    if (!mod.processes.empty()) {
        res.errors.push_back(label + " module '" + mod.name +
                             "': still contains unlowered processes");
        return false;
    }

    // Bind primary inputs to shared SAT literals.
    for (const auto& w : mod.wires) {
        if (w.port_dir == PortDir::Input) {
            for (uint32_t i = 0; i < w.width; ++i) {
                std::string key = w.name + "[" + std::to_string(i) + "]";
                auto it = shared_inputs.find(key);
                if (it != shared_inputs.end()) {
                    out.bit_to_lit[BitKey{w.id, i}] = it->second;
                }
            }
        }
    }

    // First scan sequential cells so their Q bits can be tied as pseudo-primary inputs.
    for (const auto& c : mod.cells) {
        if (c.kind == CellKind::GDff || c.kind == CellKind::GSdff || c.kind == CellKind::GAdff) {
            SigBit q_bit = c.port("Q").bit(0);
            if (!q_bit.is_wire()) {
                res.errors.push_back(label + " cell " + c.name + ": DFF Q is not a wire");
                return false;
            }
            DffInfo info;
            info.q_name = mod.wires[*q_bit.wire].name;
            info.q_bit  = q_bit.offset;
            info.kind   = c.kind;
            info.clk    = c.port("CLK").bit(0);
            info.d      = c.port("D").bit(0);
            info.clk_polarity = c.param_bool("CLK_POLARITY", true);
            if (c.kind == CellKind::GAdff) {
                info.rst = c.port("ARST").bit(0);
                info.rst_polarity = c.param_bool("ARST_POLARITY", true);
                info.rst_value = c.has_param("ARST_VALUE") &&
                                 c.params.at("ARST_VALUE").bits[0] == Bit::One;
            } else if (c.kind == CellKind::GSdff) {
                info.rst = c.port("SRST").bit(0);
                info.rst_polarity = c.param_bool("SRST_POLARITY", true);
                info.rst_value = c.has_param("SRST_VALUE") &&
                                 c.params.at("SRST_VALUE").bits[0] == Bit::One;
            }
            std::string key = format_bit_name(mod, q_bit);
            auto it = shared_inputs.find("DFF:" + key);
            if (it != shared_inputs.end()) {
                out.bit_to_lit[BitKey{*q_bit.wire, q_bit.offset}] = it->second;
            }
            out.dffs[key] = std::move(info);
        } else if (c.kind == CellKind::Dlatch) {
            SigBit q_bit = c.port("Q").bit(0);
            if (!q_bit.is_wire()) {
                res.errors.push_back(label + " latch " + c.name + ": Q is not a wire");
                return false;
            }
            DffInfo info;
            info.q_name       = mod.wires[*q_bit.wire].name;
            info.q_bit        = q_bit.offset;
            info.q            = q_bit;
            info.kind         = CellKind::Dlatch;
            info.clk          = c.port("EN").bit(0);
            info.d            = c.port("D").bit(0);
            info.clk_polarity = c.param_bool("EN_POLARITY", true);
            std::string key = format_bit_name(mod, q_bit);
            auto it = shared_inputs.find("DFF:" + key);
            if (it != shared_inputs.end()) {
                out.bit_to_lit[BitKey{*q_bit.wire, q_bit.offset}] = it->second;
            }
            out.dffs[key] = std::move(info);
        } else if (c.kind == CellKind::TargetCell && lib != nullptr) {
            const tech::LibertyCell* lc = lib->find_cell(c.type_name);
            if (lc && lc->is_latch && lc->latch.has_value() && lc->primary_output()) {
                const auto& lat = *lc->latch;
                SigBit q_bit = c.port(lc->primary_output()->name).bit(0);
                if (!q_bit.is_wire()) {
                    res.errors.push_back(label + " cell " + c.name + ": Liberty latch Q is not a wire");
                    return false;
                }
                DffInfo info;
                info.q_name       = mod.wires[*q_bit.wire].name;
                info.q_bit        = q_bit.offset;
                info.q            = q_bit;
                info.kind         = CellKind::Dlatch;
                info.clk          = c.port(lat.enable_pin).bit(0);
                info.d            = c.port(lat.data_pin).bit(0);
                info.clk_polarity = lat.enable_active_high;
                std::string key = format_bit_name(mod, q_bit);
                auto it = shared_inputs.find("DFF:" + key);
                if (it != shared_inputs.end()) {
                    out.bit_to_lit[BitKey{*q_bit.wire, q_bit.offset}] = it->second;
                }
                out.dffs[key] = std::move(info);
            } else if (lc && lc->is_sequential && lc->ff.has_value() && lc->primary_output()) {
                const auto& ff = *lc->ff;
                auto find_inv_q_pin = [&]() -> const tech::LibertyPin* {
                    for (const auto* op : lc->output_pins()) {
                        if (op == lc->primary_output() || !op->function.has_value()) continue;
                        const auto& fn = *op->function;
                        if ((fn.kind == tech::BoolExpr::Kind::Var && !ff.iqn_name.empty() &&
                             fn.var == ff.iqn_name) ||
                            (fn.kind == tech::BoolExpr::Kind::Not && fn.left &&
                             fn.left->kind == tech::BoolExpr::Kind::Var &&
                             fn.left->var == ff.iq_name)) {
                            return op;
                        }
                    }
                    return nullptr;
                };
                const auto* qn_pin = find_inv_q_pin();
                const auto* logical_q_pin =
                    (c.phase_inverted && qn_pin) ? qn_pin : lc->primary_output();
                if (!c.has_port(logical_q_pin->name) || c.port(logical_q_pin->name).empty()) {
                    res.errors.push_back(label + " cell " + c.name + ": Liberty DFF output pin missing");
                    return false;
                }
                SigBit q_bit = c.port(logical_q_pin->name).bit(0);
                if (!q_bit.is_wire()) {
                    res.errors.push_back(label + " cell " + c.name + ": Liberty DFF Q is not a wire");
                    return false;
                }
                DffInfo info;
                info.q_name         = mod.wires[*q_bit.wire].name;
                info.q_bit          = q_bit.offset;
                info.q              = q_bit;
                info.clk            = c.port(ff.clocked_on).bit(0);
                info.d              = c.port(ff.next_state).bit(0);
                info.clk_polarity   = ff.clk_posedge;
                info.phase_inverted = c.phase_inverted;
                if (ff.has_enable) {
                    info.en          = c.port(ff.enable_pin).bit(0);
                    info.en_polarity = ff.enable_active_high;
                }
                if (ff.has_clear) {
                    info.kind         = CellKind::GAdff;
                    info.rst          = c.port(ff.clear).bit(0);
                    info.rst_polarity = ff.clear_active_high;
                    info.rst_value    = c.phase_inverted ? true : false;
                } else if (ff.has_preset) {
                    info.kind         = CellKind::GAdff;
                    info.rst          = c.port(ff.preset).bit(0);
                    info.rst_polarity = ff.preset_active_high;
                    info.rst_value    = c.phase_inverted ? false : true;
                } else {
                    info.kind = CellKind::GDff;
                }
                std::string key = format_bit_name(mod, q_bit);
                auto it = shared_inputs.find("DFF:" + key);
                if (it != shared_inputs.end()) {
                    out.bit_to_lit[BitKey{*q_bit.wire, q_bit.offset}] = it->second;
                    // Also bind any connected complementary output pin (QN for normal DFF,
                    // or Q for phase-inverted OPT-1208 DFF) to ~Q_logical!
                    const auto* comp_pin =
                        c.phase_inverted ? lc->primary_output() : qn_pin;
                    if (comp_pin) {
                        auto cpit = c.ports.find(comp_pin->name);
                        if (cpit != c.ports.end() && !cpit->second.empty()) {
                            SigBit cb = cpit->second.bit(0);
                            if (cb.is_wire()) {
                                out.bit_to_lit[BitKey{*cb.wire, cb.offset}] = -(it->second);
                            }
                        }
                    }
                }
                out.dffs[key] = std::move(info);
            }
        }
    }

    // Encode all combinational generic 1-bit gate cells via Tseitin clauses.
    for (const auto& c : mod.cells) {
        switch (c.kind) {
            case CellKind::GDff:
            case CellKind::GSdff:
            case CellKind::GAdff:
            case CellKind::Dlatch:
                break; // cutpoints handled above

            case CellKind::GNot:
                enc.eq_not(out.lit_of(c.port("Y").bit(0), enc),
                           out.lit_of(c.port("A").bit(0), enc));
                break;

            case CellKind::GBuf:
                enc.eq_buf(out.lit_of(c.port("Y").bit(0), enc),
                           out.lit_of(c.port("A").bit(0), enc));
                break;

            case CellKind::GAnd:
                enc.eq_and(out.lit_of(c.port("Y").bit(0), enc),
                           out.lit_of(c.port("A").bit(0), enc),
                           out.lit_of(c.port("B").bit(0), enc));
                break;

            case CellKind::GNand:
                enc.eq_and(-out.lit_of(c.port("Y").bit(0), enc),
                           out.lit_of(c.port("A").bit(0), enc),
                           out.lit_of(c.port("B").bit(0), enc));
                break;

            case CellKind::GOr:
                enc.eq_or(out.lit_of(c.port("Y").bit(0), enc),
                          out.lit_of(c.port("A").bit(0), enc),
                          out.lit_of(c.port("B").bit(0), enc));
                break;

            case CellKind::GNor:
                enc.eq_or(-out.lit_of(c.port("Y").bit(0), enc),
                          out.lit_of(c.port("A").bit(0), enc),
                          out.lit_of(c.port("B").bit(0), enc));
                break;

            case CellKind::GXor:
                enc.eq_xor(out.lit_of(c.port("Y").bit(0), enc),
                           out.lit_of(c.port("A").bit(0), enc),
                           out.lit_of(c.port("B").bit(0), enc));
                break;

            case CellKind::GXnor:
                enc.eq_xor(-out.lit_of(c.port("Y").bit(0), enc),
                           out.lit_of(c.port("A").bit(0), enc),
                           out.lit_of(c.port("B").bit(0), enc));
                break;

            case CellKind::GMux:
                enc.eq_mux(out.lit_of(c.port("Y").bit(0), enc),
                           out.lit_of(c.port("A").bit(0), enc),
                           out.lit_of(c.port("B").bit(0), enc),
                           out.lit_of(c.port("S").bit(0), enc));
                break;

            case CellKind::GFa: {
                Lit a  = out.lit_of(c.port("A").bit(0), enc);
                Lit b  = out.lit_of(c.port("B").bit(0), enc);
                Lit ci = out.lit_of(c.port("CI").bit(0), enc);
                Lit axb = enc.make_xor(a, b);
                enc.eq_xor(out.lit_of(c.port("S").bit(0), enc), axb, ci);
                Lit ab = enc.sat.new_var();
                enc.eq_and(ab, a, b);
                Lit cx = enc.sat.new_var();
                enc.eq_and(cx, ci, axb);
                enc.eq_or(out.lit_of(c.port("CO").bit(0), enc), ab, cx);
                break;
            }

            case CellKind::GHa: {
                Lit a = out.lit_of(c.port("A").bit(0), enc);
                Lit b = out.lit_of(c.port("B").bit(0), enc);
                enc.eq_xor(out.lit_of(c.port("S").bit(0), enc), a, b);
                enc.eq_and(out.lit_of(c.port("CO").bit(0), enc), a, b);
                break;
            }

            case CellKind::TargetCell: {
                if (!lib) {
                    res.errors.push_back(label + " cell " + c.name +
                                         ": Liberty library required to verify TargetCell");
                    return false;
                }
                const tech::LibertyCell* lc = lib->find_cell(c.type_name);
                if (!lc) {
                    res.errors.push_back(label + " cell " + c.name + ": unknown Liberty cell '" +
                                         c.type_name + "'");
                    return false;
                }
                if (lc->is_sequential) break; // cutpoint handled above
                for (const auto& pin : lc->pins) {
                    if (pin.direction != tech::PinDir::Output || !pin.function.has_value()) continue;
                    auto pit = c.ports.find(pin.name);
                    if (pit == c.ports.end() || pit->second.empty()) continue;
                    Lit y = out.lit_of(pit->second.bit(0), enc);
                    Lit f = encode_bool_expr(*pin.function, c, enc, out);
                    enc.eq_buf(y, f);
                }
                break;
            }

            default:
                res.errors.push_back(label + " cell " + c.name + " (" +
                                     cell_kind_name(c.kind) +
                                     "): run bitblast before SAT CEC");
                return false;
        }
    }

    // Encode continuous connections (lhs[i] <=> rhs[i]).
    for (const auto& conn : mod.connections) {
        auto lb = conn.lhs.to_bits();
        auto rb = conn.rhs.to_bits();
        for (size_t i = 0; i < lb.size(); ++i) {
            enc.eq_buf(out.lit_of(lb[i], enc), out.lit_of(rb[i], enc));
        }
    }

    return true;
}

} // namespace

EquivResult check_equiv(const ir::Module& gold,
                        const ir::Module& gate,
                        const tech::LibertyLibrary* lib) {
    EquivResult res;

    // 1. Validate matching ports between gold and gate.
    std::map<std::string, const ir::Wire*> gold_ports, gate_ports;
    for (const auto& w : gold.wires) {
        if (w.is_port()) gold_ports[w.name] = &w;
    }
    for (const auto& w : gate.wires) {
        if (w.is_port()) gate_ports[w.name] = &w;
    }

    if (gold_ports.size() != gate_ports.size()) {
        res.errors.push_back("port count mismatch between gold (" +
                             std::to_string(gold_ports.size()) + ") and gate (" +
                             std::to_string(gate_ports.size()) + ")");
        return res;
    }
    for (const auto& [name, gw] : gold_ports) {
        auto it = gate_ports.find(name);
        if (it == gate_ports.end()) {
            res.errors.push_back("port '" + name + "' missing in gate module");
            return res;
        }
        if (gw->width != it->second->width || gw->port_dir != it->second->port_dir) {
            res.errors.push_back("port '" + name + "' direction/width mismatch");
            return res;
        }
    }

    auto sat = make_cdcl_solver();
    TseitinEncoder enc(*sat);

    // 2. Allocate shared SAT variables for primary inputs and matching DFF Q cutpoints.
    std::map<std::string, Lit> shared_inputs;
    for (const auto& [name, gw] : gold_ports) {
        if (gw->port_dir == ir::PortDir::Input) {
            for (uint32_t i = 0; i < gw->width; ++i) {
                shared_inputs[name + "[" + std::to_string(i) + "]"] = sat->new_var();
            }
        }
    }
    for (const auto& c : gold.cells) {
        if (c.kind == ir::CellKind::GDff || c.kind == ir::CellKind::GSdff ||
            c.kind == ir::CellKind::GAdff || c.kind == ir::CellKind::Dlatch) {
            ir::SigBit qb = c.port("Q").bit(0);
            if (qb.is_wire()) {
                std::string key = "DFF:" + format_bit_name(gold, qb);
                if (!shared_inputs.contains(key)) {
                    shared_inputs[key] = sat->new_var();
                }
            }
        } else if (c.kind == ir::CellKind::TargetCell && lib != nullptr) {
            const tech::LibertyCell* lc = lib->find_cell(c.type_name);
            if (lc && lc->is_sequential && lc->primary_output()) {
                ir::SigBit qb = c.port(lc->primary_output()->name).bit(0);
                if (qb.is_wire()) {
                    std::string key = "DFF:" + format_bit_name(gold, qb);
                    if (!shared_inputs.contains(key)) {
                        shared_inputs[key] = sat->new_var();
                    }
                }
            }
        }
    }

    CircuitEncoding gold_enc, gate_enc;
    if (!encode_module(gold, enc, gold_enc, shared_inputs, lib, res, "gold")) return res;
    if (!encode_module(gate, enc, gate_enc, shared_inputs, lib, res, "gate")) return res;

    // 3. Build miter over primary outputs and DFF next-state (D) cutpoints.
    struct CheckPoint {
        std::string signal_name;
        uint32_t bit_index;
        bool is_dff;
        Lit gold_lit;
        Lit gate_lit;
        Lit diff_lit;
    };
    std::vector<CheckPoint> checkpoints;

    for (const auto& [name, gw] : gold_ports) {
        if (gw->port_dir != ir::PortDir::Output) continue;
        const ir::Wire* tw = gate_ports.at(name);
        for (uint32_t i = 0; i < gw->width; ++i) {
            Lit gl = gold_enc.lit_of(ir::SigBit::from_wire(gw->id, i), enc);
            Lit tl = gate_enc.lit_of(ir::SigBit::from_wire(tw->id, i), enc);
            Lit diff = enc.make_xor(gl, tl);
            checkpoints.push_back({name, i, false, gl, tl, diff});
            ++res.checked_output_bits;
        }
    }

    if (gold_enc.dffs.size() != gate_enc.dffs.size()) {
        res.errors.push_back("DFF count mismatch: gold=" + std::to_string(gold_enc.dffs.size()) +
                             ", gate=" + std::to_string(gate_enc.dffs.size()));
        return res;
    }

    for (const auto& [key, gdff] : gold_enc.dffs) {
        auto it = gate_enc.dffs.find(key);
        if (it == gate_enc.dffs.end()) {
            res.errors.push_back("DFF driving '" + key + "' missing in gate module");
            return res;
        }
        const DffInfo& tdff = it->second;
        const bool is_latch = (gdff.kind == ir::CellKind::Dlatch);
        if (gdff.kind != tdff.kind ||
            (!is_latch && gdff.clk_polarity != tdff.clk_polarity) ||
            gdff.rst_value != tdff.rst_value) {
            res.errors.push_back("DFF '" + key + "' type/polarity/reset-value mismatch");
            return res;
        }
        // Check DFF D next-state logic equivalence (expanding enable-DFF mux: en ? D : Q,
        // and accounting for OPT-1208 sequential phase inversion where D receives ~D_orig).
        auto effective_d = [&](CircuitEncoding& ce, const DffInfo& df) -> Lit {
            Lit d_lit = ce.lit_of(df.d, enc);
            if (df.phase_inverted) d_lit = -d_lit;
            if (!df.en.has_value()) return d_lit;
            Lit q_lit = ce.lit_of(df.q, enc);
            Lit e_lit = ce.lit_of(*df.en, enc);
            if (!df.en_polarity) e_lit = -e_lit;
            Lit eff = enc.sat.new_var();
            enc.eq_mux(eff, q_lit, d_lit, e_lit);
            return eff;
        };
        Lit gl = effective_d(gold_enc, gdff);
        Lit tl = effective_d(gate_enc, tdff);
        Lit diff = enc.make_xor(gl, tl);
        checkpoints.push_back({gdff.q_name, gdff.q_bit, true, gl, tl, diff});
        ++res.checked_dff_bits;

        // Also check clock / latch-enable signal equivalence (normalizing polarity for latches
        // so active-low !gn vs inverter+DLH proves equivalent).
        Lit gclk = gold_enc.lit_of(gdff.clk, enc);
        Lit tclk = gate_enc.lit_of(tdff.clk, enc);
        if (is_latch) {
            if (!gdff.clk_polarity) gclk = -gclk;
            if (!tdff.clk_polarity) tclk = -tclk;
        }
        if (gclk != tclk) {
            Lit cdiff = enc.make_xor(gclk, tclk);
            checkpoints.push_back({gdff.q_name + (is_latch ? ".EN" : ".CLK"),
                                   gdff.q_bit, true, gclk, tclk, cdiff});
        }
        // Compare effective active-high async/sync reset signals (handles active-high -> active-low inversion!).
        if (gdff.rst && tdff.rst) {
            Lit grst = gold_enc.lit_of(*gdff.rst, enc);
            if (!gdff.rst_polarity) grst = -grst;
            Lit trst = gate_enc.lit_of(*tdff.rst, enc);
            if (!tdff.rst_polarity) trst = -trst;
            if (grst != trst) {
                Lit rdiff = enc.make_xor(grst, trst);
                checkpoints.push_back({gdff.q_name + ".RST", gdff.q_bit, true, grst, trst, rdiff});
            }
        }
    }

    if (checkpoints.empty()) {
        res.status = EquivStatus::Equivalent;
        res.num_sat_vars = sat->num_vars();
        res.num_sat_clauses = sat->num_clauses();
        return res;
    }

    // Miter clause: at least one checkpoint differs (OR of all diff_lits).
    std::vector<Lit> miter_or;
    miter_or.reserve(checkpoints.size());
    for (const auto& cp : checkpoints) miter_or.push_back(cp.diff_lit);
    sat->add_clause(miter_or);

    res.num_sat_vars    = sat->num_vars();
    res.num_sat_clauses = sat->num_clauses();

    SatStatus st = sat->solve();
    if (st == SatStatus::Unsat) {
        res.status = EquivStatus::Equivalent;
    } else if (st == SatStatus::Sat) {
        res.status = EquivStatus::NotEquivalent;
        for (const auto& [name, lit] : shared_inputs) {
            res.counterexample.inputs[name] = sat->model_value(lit);
        }
        for (const auto& cp : checkpoints) {
            if (sat->model_value(cp.diff_lit)) {
                res.counterexample.mismatches.push_back(OutputMismatch{
                    cp.signal_name,
                    cp.bit_index,
                    cp.is_dff,
                    sat->model_value(cp.gold_lit),
                    sat->model_value(cp.gate_lit),
                });
            }
        }
    } else {
        res.status = EquivStatus::Error;
        res.errors.push_back("SAT solver returned Unknown");
    }

    return res;
}

EquivResult check_equiv(const ir::Design& gold,
                        const ir::Design& gate,
                        const tech::LibertyLibrary* lib) {
    EquivResult res;
    const ir::Module* gm = gold.top();
    const ir::Module* tm = gate.top();
    if (!gm || !tm) {
        res.errors.push_back("both gold and gate designs must specify a top module");
        return res;
    }
    return check_equiv(*gm, *tm, lib);
}

} // namespace neo::formal
