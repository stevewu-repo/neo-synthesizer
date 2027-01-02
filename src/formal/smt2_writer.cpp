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

#include "neo/formal/smt2_writer.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>

namespace neo::formal {

namespace {

using namespace neo::ir;

std::string smt_sym(const std::string& prefix, const std::string& name) {
    return "|" + prefix + "__" + name + "|";
}

std::string smt_const_bits(const ConstBits& bits) {
    std::string s = "#b";
    for (auto it = bits.bits.rbegin(); it != bits.bits.rend(); ++it) {
        s.push_back(*it == Bit::One ? '1' : '0');
    }
    return s;
}

std::string smt_chunk(const Module& mod, const std::string& prefix, const SigChunk& c) {
    if (c.is_const()) return smt_const_bits(c.constant);
    const Wire& w = mod.wires[*c.wire];
    std::string base = smt_sym(prefix, w.name);
    if (c.offset == 0 && c.width == w.width) return base;
    uint32_t hi = c.offset + c.width - 1;
    return "((_ extract " + std::to_string(hi) + " " + std::to_string(c.offset) + ") " + base + ")";
}

std::string smt_sig(const Module& mod, const std::string& prefix, const SigSpec& sig) {
    const auto& chunks = sig.chunks();
    if (chunks.empty()) return "#b0";
    if (chunks.size() == 1) return smt_chunk(mod, prefix, chunks[0]);
    // SMT-LIB2 concat is MSB-first; chunks are stored LSB-first.
    std::string acc = smt_chunk(mod, prefix, chunks.back());
    for (int i = static_cast<int>(chunks.size()) - 2; i >= 0; --i) {
        acc = "(concat " + acc + " " + smt_chunk(mod, prefix, chunks[i]) + ")";
    }
    return acc;
}

std::string smt_resize(const std::string& expr, uint32_t from_w, uint32_t to_w, bool is_signed) {
    if (from_w == to_w) return expr;
    if (to_w < from_w) {
        return "((_ extract " + std::to_string(to_w - 1) + " 0) " + expr + ")";
    }
    uint32_t pad = to_w - from_w;
    std::string ext = is_signed ? "sign_extend" : "zero_extend";
    return "((_ " + ext + " " + std::to_string(pad) + ") " + expr + ")";
}

std::string smt_bool_to_bv1(const std::string& b) {
    return "(ite " + b + " #b1 #b0)";
}

std::string smt_bv1_to_bool(const std::string& v) {
    return "(= " + v + " #b1)";
}

struct ModuleSmtState {
    // Map: "wire[bit]" -> SMT expression for DFF next-state D bit
    std::map<std::string, std::string> dff_d_by_qbit;
    std::set<std::string> dff_q_wires;
};

bool emit_module_smt(std::ostream& os,
                     const Module& mod,
                     const std::string& prefix,
                     ModuleSmtState& state,
                     std::string* error_out) {
    if (!mod.processes.empty()) {
        if (error_out) {
            *error_out = prefix + " module '" + mod.name +
                         "': run proc_lower before SMT-LIB2 export";
        }
        return false;
    }

    os << "; --- " << prefix << " module: " << mod.name << " ---\n";
    for (const auto& w : mod.wires) {
        os << "(declare-const " << smt_sym(prefix, w.name) << " (_ BitVec " << w.width << "))\n";
    }

    // Continuous connections
    for (const auto& conn : mod.connections) {
        os << "(assert (= " << smt_sig(mod, prefix, conn.lhs) << " "
           << smt_sig(mod, prefix, conn.rhs) << "))\n";
    }

    // Cells
    for (const auto& c : mod.cells) {
        switch (c.kind) {
            case CellKind::Dff:
            case CellKind::Sdff:
            case CellKind::Adff:
            case CellKind::GDff:
            case CellKind::GSdff:
            case CellKind::GAdff: {
                auto q_bits = c.port("Q").to_bits();
                auto d_bits = c.port("D").to_bits();
                for (size_t i = 0; i < q_bits.size(); ++i) {
                    if (!q_bits[i].is_wire()) continue;
                    const Wire& w = mod.wires[*q_bits[i].wire];
                    state.dff_q_wires.insert(w.name);
                    std::string qkey = w.name + "[" + std::to_string(q_bits[i].offset) + "]";
                    state.dff_d_by_qbit[qkey] = smt_sig(mod, prefix, SigSpec(d_bits[i]));
                }
                break;
            }

            case CellKind::GBuf:
                os << "(assert (= " << smt_sig(mod, prefix, c.port("Y")) << " "
                   << smt_sig(mod, prefix, c.port("A")) << "))\n";
                break;

            case CellKind::GNot:
            case CellKind::Not: {
                uint32_t w = c.port("Y").width();
                std::string a = smt_resize(smt_sig(mod, prefix, c.port("A")),
                                           c.port("A").width(), w, c.param_bool("A_SIGNED"));
                os << "(assert (= " << smt_sig(mod, prefix, c.port("Y")) << " (bvnot " << a
                   << ")))\n";
                break;
            }

            case CellKind::GAnd:
            case CellKind::GOr:
            case CellKind::GXor:
            case CellKind::GNand:
            case CellKind::GNor:
            case CellKind::GXnor:
            case CellKind::And:
            case CellKind::Or:
            case CellKind::Xor:
            case CellKind::Add:
            case CellKind::Sub:
            case CellKind::Mul: {
                uint32_t w = c.port("Y").width();
                bool a_s = c.param_bool("A_SIGNED");
                bool b_s = c.param_bool("B_SIGNED");
                bool both_s = a_s && b_s;
                std::string a = smt_resize(smt_sig(mod, prefix, c.port("A")),
                                           c.port("A").width(), w,
                                           (c.kind == CellKind::Add || c.kind == CellKind::Sub ||
                                            c.kind == CellKind::Mul)
                                               ? both_s
                                               : a_s);
                std::string b = smt_resize(smt_sig(mod, prefix, c.port("B")),
                                           c.port("B").width(), w,
                                           (c.kind == CellKind::Add || c.kind == CellKind::Sub ||
                                            c.kind == CellKind::Mul)
                                               ? both_s
                                               : b_s);
                std::string op;
                switch (c.kind) {
                    case CellKind::GAnd:
                    case CellKind::And:   op = "(bvand " + a + " " + b + ")"; break;
                    case CellKind::GOr:
                    case CellKind::Or:    op = "(bvor " + a + " " + b + ")"; break;
                    case CellKind::GXor:
                    case CellKind::Xor:   op = "(bvxor " + a + " " + b + ")"; break;
                    case CellKind::GNand: op = "(bvnot (bvand " + a + " " + b + "))"; break;
                    case CellKind::GNor:  op = "(bvnot (bvor " + a + " " + b + "))"; break;
                    case CellKind::GXnor: op = "(bvnot (bvxor " + a + " " + b + "))"; break;
                    case CellKind::Add:   op = "(bvadd " + a + " " + b + ")"; break;
                    case CellKind::Sub:   op = "(bvsub " + a + " " + b + ")"; break;
                    case CellKind::Mul:   op = "(bvmul " + a + " " + b + ")"; break;
                    default: break;
                }
                os << "(assert (= " << smt_sig(mod, prefix, c.port("Y")) << " " << op << "))\n";
                break;
            }

            case CellKind::Shl:
            case CellKind::Shr:
            case CellKind::Ashr: {
                uint32_t w = c.port("Y").width();
                bool a_s = c.param_bool("A_SIGNED") && c.kind == CellKind::Ashr;
                std::string a = smt_resize(smt_sig(mod, prefix, c.port("A")),
                                           c.port("A").width(), w, a_s);
                std::string b = smt_resize(smt_sig(mod, prefix, c.port("B")),
                                           c.port("B").width(), w, false);
                const char* fn = (c.kind == CellKind::Shl)
                                     ? "bvshl"
                                     : (c.kind == CellKind::Ashr ? "bvashr" : "bvlshr");
                os << "(assert (= " << smt_sig(mod, prefix, c.port("Y")) << " (" << fn << " " << a
                   << " " << b << ")))\n";
                break;
            }

            case CellKind::Eq:
            case CellKind::Ne:
            case CellKind::Lt:
            case CellKind::Le:
            case CellKind::Gt:
            case CellKind::Ge: {
                uint32_t w = std::max(c.port("A").width(), c.port("B").width());
                bool is_s = c.param_bool("A_SIGNED") && c.param_bool("B_SIGNED");
                std::string a = smt_resize(smt_sig(mod, prefix, c.port("A")),
                                           c.port("A").width(), w, is_s);
                std::string b = smt_resize(smt_sig(mod, prefix, c.port("B")),
                                           c.port("B").width(), w, is_s);
                std::string pred;
                switch (c.kind) {
                    case CellKind::Eq: pred = "(= " + a + " " + b + ")"; break;
                    case CellKind::Ne: pred = "(distinct " + a + " " + b + ")"; break;
                    case CellKind::Lt: pred = (is_s ? "(bvslt " : "(bvult ") + a + " " + b + ")"; break;
                    case CellKind::Le: pred = (is_s ? "(bvsle " : "(bvule ") + a + " " + b + ")"; break;
                    case CellKind::Gt: pred = (is_s ? "(bvsgt " : "(bvugt ") + a + " " + b + ")"; break;
                    case CellKind::Ge: pred = (is_s ? "(bvsge " : "(bvuge ") + a + " " + b + ")"; break;
                    default: break;
                }
                std::string bv = smt_resize(smt_bool_to_bv1(pred), 1, c.port("Y").width(), false);
                os << "(assert (= " << smt_sig(mod, prefix, c.port("Y")) << " " << bv << "))\n";
                break;
            }

            case CellKind::ReduceOr:
            case CellKind::LogicNot: {
                uint32_t aw = c.port("A").width();
                std::string a = smt_sig(mod, prefix, c.port("A"));
                std::string zero = smt_const_bits(ConstBits::fill(Bit::Zero, aw));
                std::string pred = (c.kind == CellKind::ReduceOr)
                                       ? "(distinct " + a + " " + zero + ")"
                                       : "(= " + a + " " + zero + ")";
                std::string bv = smt_resize(smt_bool_to_bv1(pred), 1, c.port("Y").width(), false);
                os << "(assert (= " << smt_sig(mod, prefix, c.port("Y")) << " " << bv << "))\n";
                break;
            }

            case CellKind::ReduceAnd: {
                uint32_t aw = c.port("A").width();
                std::string a = smt_sig(mod, prefix, c.port("A"));
                std::string ones = smt_const_bits(ConstBits::fill(Bit::One, aw));
                std::string bv =
                    smt_resize(smt_bool_to_bv1("(= " + a + " " + ones + ")"), 1, c.port("Y").width(), false);
                os << "(assert (= " << smt_sig(mod, prefix, c.port("Y")) << " " << bv << "))\n";
                break;
            }

            case CellKind::Mux:
            case CellKind::GMux: {
                std::string a = smt_sig(mod, prefix, c.port("A"));
                std::string b = smt_sig(mod, prefix, c.port("B"));
                std::string s = smt_bv1_to_bool(smt_sig(mod, prefix, c.port("S")));
                os << "(assert (= " << smt_sig(mod, prefix, c.port("Y")) << " (ite " << s << " "
                   << b << " " << a << ")))\n";
                break;
            }

            case CellKind::DynMux: {
                const uint32_t ew = c.port("Y").width();
                const uint32_t sw = c.port("S").width();
                const uint32_t num_elems = c.port("A").width() / ew;
                std::string s = smt_sig(mod, prefix, c.port("S"));
                std::string expr = "(_ bv0 " + std::to_string(ew) + ")";
                for (uint32_t i = num_elems; i-- > 0;) {
                    std::string elem = smt_sig(mod, prefix, c.port("A").slice(i * ew, ew));
                    expr = "(ite (= " + s + " (_ bv" + std::to_string(i) + " " +
                           std::to_string(sw) + ")) " + elem + " " + expr + ")";
                }
                os << "(assert (= " << smt_sig(mod, prefix, c.port("Y")) << " " << expr << "))\n";
                break;
            }

            default:
                if (error_out) {
                    *error_out = prefix + " cell " + c.name + " (" + cell_kind_name(c.kind) +
                                 "): unsupported in SMT-LIB2 emitter";
                }
                return false;
        }
    }
    return true;
}

} // namespace

bool write_smt2_equiv(std::ostream& os,
                      const ir::Module& gold,
                      const ir::Module& gate,
                      std::string* error_out) {
    os << "; Neo Synthesizer - Word-level vs Gate-level Formal Equivalence Proof (QF_BV)\n"
       << "; Expected result: unsat (proven equivalent)\n"
       << "(set-logic QF_BV)\n\n";

    ModuleSmtState gold_state, gate_state;
    if (!emit_module_smt(os, gold, "gold", gold_state, error_out)) return false;
    os << "\n";
    if (!emit_module_smt(os, gate, "gate", gate_state, error_out)) return false;
    os << "\n";

    // Tie primary inputs and matching DFF state registers together.
    os << "; --- Tie primary inputs and DFF Q state cutpoints ---\n";
    std::vector<std::string> get_value_syms;
    for (const auto& w : gold.wires) {
        if (w.port_dir == PortDir::Input) {
            os << "(assert (= " << smt_sym("gold", w.name) << " " << smt_sym("gate", w.name)
               << "))\n";
            get_value_syms.push_back(smt_sym("gold", w.name));
        }
    }
    for (const auto& qname : gold_state.dff_q_wires) {
        if (gate_state.dff_q_wires.contains(qname)) {
            os << "(assert (= " << smt_sym("gold", qname) << " " << smt_sym("gate", qname)
               << "))\n";
            get_value_syms.push_back(smt_sym("gold", qname));
        }
    }

    // Miter: assert at least one output or DFF next-state bit differs.
    std::vector<std::string> diffs;
    for (const auto& w : gold.wires) {
        if (w.port_dir == PortDir::Output) {
            diffs.push_back("(distinct " + smt_sym("gold", w.name) + " " +
                            smt_sym("gate", w.name) + ")");
        }
    }
    for (const auto& [qbit, gd] : gold_state.dff_d_by_qbit) {
        auto it = gate_state.dff_d_by_qbit.find(qbit);
        if (it != gate_state.dff_d_by_qbit.end()) {
            diffs.push_back("(distinct " + gd + " " + it->second + ")");
        }
    }

    os << "\n; --- Miter assertion (SAT => bug / counterexample, UNSAT => equivalent) ---\n";
    if (diffs.empty()) {
        os << "(assert false)\n";
    } else if (diffs.size() == 1) {
        os << "(assert " << diffs[0] << ")\n";
    } else {
        os << "(assert (or\n";
        for (const auto& d : diffs) os << "  " << d << "\n";
        os << "))\n";
    }

    os << "\n(check-sat)\n";
    if (!get_value_syms.empty()) {
        os << "; Uncomment to print counterexample on SAT:\n; (get-value (";
        for (size_t i = 0; i < get_value_syms.size(); ++i) {
            if (i > 0) os << " ";
            os << get_value_syms[i];
        }
        os << "))\n";
    }
    return true;
}

std::string to_smt2_equiv(const ir::Module& gold,
                          const ir::Module& gate,
                          std::string* error_out) {
    std::ostringstream oss;
    if (!write_smt2_equiv(oss, gold, gate, error_out)) return {};
    return oss.str();
}

} // namespace neo::formal
