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

#include "neo/frontend/slang_frontend.hpp"

#ifdef NEO_HAS_SLANG
#include <slang/ast/ASTContext.h>
#include <slang/ast/ASTVisitor.h>
#include <slang/ast/Compilation.h>
#include <slang/ast/EvalContext.h>
#include <slang/ast/Expression.h>
#include <slang/ast/Statement.h>
#include <slang/ast/expressions/AssertionExpr.h>
#include <slang/ast/expressions/AssignmentExpressions.h>
#include <slang/ast/expressions/CallExpression.h>
#include <slang/ast/expressions/ConversionExpression.h>
#include <slang/ast/expressions/LiteralExpressions.h>
#include <slang/ast/expressions/MiscExpressions.h>
#include <slang/ast/expressions/OperatorExpressions.h>
#include <slang/ast/expressions/SelectExpressions.h>
#include <slang/ast/statements/ConditionalStatements.h>
#include <slang/ast/statements/LoopStatements.h>
#include <slang/ast/statements/MiscStatements.h>
#include <slang/ast/symbols/BlockSymbols.h>
#include <slang/ast/symbols/CompilationUnitSymbols.h>
#include <slang/ast/symbols/InstanceSymbols.h>
#include <slang/ast/symbols/MemberSymbols.h>
#include <slang/ast/symbols/ParameterSymbols.h>
#include <slang/ast/symbols/PortSymbols.h>
#include <slang/ast/symbols/SubroutineSymbols.h>
#include <slang/ast/symbols/VariableSymbols.h>
#include <slang/ast/types/AllTypes.h>
#include <slang/ast/types/Type.h>
#include <slang/diagnostics/DiagnosticEngine.h>
#include <slang/parsing/Lexer.h>
#include <slang/parsing/Preprocessor.h>
#include <slang/diagnostics/TextDiagnosticClient.h>
#include <slang/numeric/SVInt.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/text/SourceManager.h>

#include <algorithm>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#endif

namespace neo::frontend {

bool SlangFrontend::is_available() {
#ifdef NEO_HAS_SLANG
    return true;
#else
    return false;
#endif
}

#ifndef NEO_HAS_SLANG

FrontendResult SlangFrontend::load(const FrontendOptions&) {
    FrontendResult res;
    res.ok = false;
    res.errors.push_back(
        "slang frontend is not enabled in this build (reconfigure with -DNEO_ENABLE_SLANG=ON)");
    return res;
}

#else

namespace {

using namespace neo::ir;

ConstBits svint_to_const(const slang::SVInt& val) {
    const uint32_t w = val.getBitWidth();
    ConstBits out;
    out.bits.reserve(w);
    for (uint32_t i = 0; i < w; ++i) {
        auto lv = val[static_cast<int32_t>(i)];
        if (lv.isUnknown()) {
            out.bits.push_back(lv.value == slang::logic_t::Z_VALUE ? Bit::Z : Bit::X);
        } else {
            out.bits.push_back(lv.value == 1 ? Bit::One : Bit::Zero);
        }
    }
    return out;
}

/// Manages lowering of a full multi-module slang elaboration hierarchy into NeoIR.
class DesignLowerer {
public:
    explicit DesignLowerer(FrontendResult& res) : res_(res) {}

    ModuleId lower_body(const slang::ast::InstanceBodySymbol& body,
                        const std::string& preferred_name);

private:
    FrontendResult& res_;
    std::unordered_map<const slang::ast::InstanceBodySymbol*, ModuleId> body_to_mod_;
    uint32_t unique_mod_suffix_ = 0;
};

class ModuleLowerer {
public:
    ModuleLowerer(DesignLowerer& parent, ModuleId mod_id, FrontendResult& res)
        : parent_(parent), mod_id_(mod_id), res_(res) {}

    void lower_instance(const slang::ast::InstanceBodySymbol& body) {
        body_ = &body;
        // 1. Create wires for ports first (preserving declaration order).
        for (const auto* port_sym : body.getPortList()) {
            if (port_sym->kind != slang::ast::SymbolKind::Port) continue;
            const auto& port = port_sym->as<slang::ast::PortSymbol>();
            if (!port.internalSymbol) continue;

            PortDir dir = PortDir::None;
            switch (port.direction) {
                case slang::ast::ArgumentDirection::In:    dir = PortDir::Input; break;
                case slang::ast::ArgumentDirection::Out:   dir = PortDir::Output; break;
                case slang::ast::ArgumentDirection::InOut: dir = PortDir::InOut; break;
                default: break;
            }
            const auto& type = port.getType();
            const uint32_t w = type_bit_width(type);
            const uint32_t eff_w = w > 0 ? w : 1;
            const bool is_signed = type.isSigned();
            WireId wid = mod().add_wire(std::string(port.name), eff_w, dir, is_signed);
            mod().wires[wid].rtl_hier_name = std::string(port.name);
            mod().wires[wid].dims = extract_dims(type, eff_w);
            sym_to_wire_[port.internalSymbol] = wid;
        }

        // 2. Recursively collect internal wires (including inside generate blocks).
        collect_wires(body, "", "");

        // 3. Recursively lower continuous assigns, procedural blocks, and submodule instances.
        lower_members(body, "", "");
    }

private:
    Module& mod() { return res_.design.modules[mod_id_]; }

    static uint32_t type_bit_width(const slang::ast::Type& t) {
        if (t.isIntegral()) return static_cast<uint32_t>(t.getBitWidth());
        if (t.isFixedSize()) return static_cast<uint32_t>(t.getBitstreamWidth());
        return 0;
    }

    /// Extract outermost-first packed/unpacked array dimensions for Formality register naming.
    /// Returns empty for scalars (`logic x`) and non-array aggregates (structs/enums).
    static std::vector<ArrayDim> extract_dims(const slang::ast::Type& raw_type,
                                              uint32_t total_width) {
        std::vector<ArrayDim> dims;
        const slang::ast::Type* cur = &raw_type.getCanonicalType();
        uint64_t prod = 1;
        while (cur) {
            if (cur->isUnpackedArray() || cur->isPackedArray()) {
                auto r = cur->getFixedRange();
                ArrayDim d{r.lower(), r.upper(), r.isLittleEndian()};
                prod *= d.size();
                dims.push_back(d);
                cur = cur->getArrayElementType();
                if (cur) cur = &cur->getCanonicalType();
            } else {
                break;
            }
        }
        if (dims.empty() || prod != total_width) return {};
        return dims;
    }

    static SigSpec safe_slice(const SigSpec& base, int64_t offset, uint32_t width) {
        if (width == 0) return {};
        if (base.empty()) return SigSpec::constant(0, width);
        if (offset >= 0 && static_cast<uint64_t>(offset) + width <= base.width()) {
            return base.slice(static_cast<uint32_t>(offset), width);
        }
        // Out-of-bounds bits pad with 0 per IEEE 1800 safe slicing.
        std::vector<SigBit> bits;
        bits.reserve(width);
        for (uint32_t i = 0; i < width; ++i) {
            int64_t pos = offset + static_cast<int64_t>(i);
            if (pos >= 0 && static_cast<uint64_t>(pos) < base.width()) {
                bits.push_back(base.bit(static_cast<uint32_t>(pos)));
            } else {
                bits.push_back(SigBit::from_const(Bit::Zero));
            }
        }
        return SigSpec::from_bits(bits);
    }

    /// Build a log2(N)-depth binary mux tree selecting `elem_w` bits from `base` using `sel`.
    SigSpec build_dynamic_mux(const SigSpec& base,
                              const SigSpec& sel,
                              uint32_t num_elems,
                              uint32_t elem_w,
                              int32_t range_right,
                              bool little_endian) {
        if (num_elems == 0 || elem_w == 0) return SigSpec::constant(0, elem_w ? elem_w : 1);
        if (num_elems == 1) return safe_slice(base, 0, elem_w);

        // Normalize selector: norm_sel = little_endian ? (sel - range_right) : (range_right - sel).
        SigSpec norm_sel = sel;
        if (range_right != 0 || !little_endian) {
            const uint32_t sw = std::max<uint32_t>(sel.width(), 1u);
            WireId nw = mod().add_temp_wire("idx", sw);
            if (little_endian) {
                mod().add_anon_cell("sub", CellKind::Sub,
                                    {{"A", sel}, {"B", SigSpec::constant(static_cast<uint64_t>(range_right), sw)},
                                     {"Y", mod().wire_sig(nw)}});
            } else {
                mod().add_anon_cell("sub", CellKind::Sub,
                                    {{"A", SigSpec::constant(static_cast<uint64_t>(range_right), sw)},
                                     {"B", sel}, {"Y", mod().wire_sig(nw)}});
            }
            norm_sel = mod().wire_sig(nw);
        }

        // Pad to power of 2 for clean binary mux tree / 1-hot decoder.
        uint32_t pow2 = 1;
        uint32_t bits = 0;
        while (pow2 < num_elems) { pow2 <<= 1; ++bits; }

        SigSpec sel_ext = norm_sel.resized(bits, false);

        // Wide multi-way array reads (e.g. 32x64 regfile/fregfile/TLB/BTB): lower as a
        // shared hierarchical 1-hot decoder + balanced OR-of-ANDs tree! This naturally maps
        // to AOI22/AOI222 + ND4 + NR4 (~30% less area and shallower depth than binary muxes).
        if (num_elems >= 6 && elem_w >= 8 && bits >= 3 && bits <= 8) {
            std::vector<SigBit> dec = {SigBit::from_const(Bit::One)};
            // Iterate MSB -> LSB so dec[i] matches exact binary index `i` (not bit-reversed!).
            for (uint32_t b = bits; b-- > 0;) {
                SigBit sb = sel_ext.bit(b);
                WireId nsb_w = mod().add_temp_wire("decn", 1);
                mod().add_anon_cell("not", CellKind::GNot,
                                    {{"A", SigSpec(sb)}, {"Y", mod().wire_sig(nsb_w)}});
                SigBit nsb = SigBit::from_wire(nsb_w, 0);

                std::vector<SigBit> next_dec;
                const bool last_lvl = (b == 0);
                next_dec.reserve(last_lvl ? num_elems : dec.size() * 2);
                for (size_t i = 0; i < dec.size(); ++i) {
                    const size_t idx0 = i * 2;
                    const size_t idx1 = i * 2 + 1;
                    auto mk_and = [&](SigBit a, SigBit c) -> SigBit {
                        if (a.is_const() && a.constant == Bit::One) return c;
                        WireId aw = mod().add_temp_wire("dec", 1);
                        mod().add_anon_cell("and", CellKind::GAnd,
                                            {{"A", SigSpec(a)}, {"B", SigSpec(c)},
                                             {"Y", mod().wire_sig(aw)}});
                        return SigBit::from_wire(aw, 0);
                    };
                    if (!last_lvl || idx0 < num_elems) next_dec.push_back(mk_and(dec[i], nsb));
                    if (!last_lvl || idx1 < num_elems) next_dec.push_back(mk_and(dec[i], sb));
                }
                dec = std::move(next_dec);
            }

            std::vector<SigSpec> terms;
            terms.reserve(num_elems);
            for (uint32_t i = 0; i < num_elems; ++i) {
                SigSpec elem = safe_slice(base, static_cast<int64_t>(i) * elem_w, elem_w);
                if (elem.is_const()) {
                    const auto& cbits = elem.as_const().bits;
                    bool all_zero = true;
                    for (Bit cb : cbits) {
                        if (cb != Bit::Zero) { all_zero = false; break; }
                    }
                    if (all_zero) continue;
                }
                std::vector<SigBit> rep(elem_w, dec[i]);
                WireId mw = mod().add_temp_wire("amask", elem_w);
                mod().add_anon_cell("and", CellKind::And,
                                    {{"A", elem}, {"B", SigSpec::from_bits(rep)},
                                     {"Y", mod().wire_sig(mw)}});
                terms.push_back(mod().wire_sig(mw));
            }
            if (terms.empty()) return SigSpec::constant(0, elem_w);
            while (terms.size() > 1) {
                std::vector<SigSpec> next;
                next.reserve((terms.size() + 1) / 2);
                for (size_t i = 0; i < terms.size(); i += 2) {
                    if (i + 1 < terms.size()) {
                        WireId ow = mod().add_temp_wire("aor", elem_w);
                        mod().add_anon_cell("or", CellKind::Or,
                                            {{"A", terms[i]}, {"B", terms[i + 1]},
                                             {"Y", mod().wire_sig(ow)}});
                        next.push_back(mod().wire_sig(ow));
                    } else {
                        next.push_back(terms[i]);
                    }
                }
                terms = std::move(next);
            }
            return terms[0];
        }

        std::vector<SigSpec> cur;
        cur.reserve(pow2);
        for (uint32_t i = 0; i < num_elems; ++i) {
            cur.push_back(safe_slice(base, static_cast<int64_t>(i) * elem_w, elem_w));
        }
        while (cur.size() < pow2) cur.push_back(SigSpec::constant(0, elem_w));

        for (uint32_t b = 0; b < bits; ++b) {
            SigSpec sbit = sel_ext.slice(b, 1);
            std::vector<SigSpec> next;
            next.reserve(cur.size() / 2);
            for (size_t i = 0; i < cur.size(); i += 2) {
                if (cur[i] == cur[i + 1]) {
                    next.push_back(cur[i]);
                } else {
                    WireId mw = mod().add_temp_wire("amux", elem_w);
                    mod().add_anon_cell("mux", CellKind::Mux,
                                        {{"A", cur[i]}, {"B", cur[i + 1]},
                                         {"S", sbit}, {"Y", mod().wire_sig(mw)}});
                    next.push_back(mod().wire_sig(mw));
                }
            }
            cur = std::move(next);
        }
        return cur[0];
    }

    void collect_wires(const slang::ast::Scope& scope,
                       const std::string& prefix,
                       const std::string& rtl_prefix) {
        for (const auto& member : scope.members()) {
            if (member.kind == slang::ast::SymbolKind::Variable ||
                member.kind == slang::ast::SymbolKind::Net) {
                if (sym_to_wire_.contains(&member)) continue;
                const auto& val = member.as<slang::ast::ValueSymbol>();
                const auto& type = val.getType();
                const uint32_t w = type_bit_width(type);
                if (w == 0) continue;
                std::string wname = prefix + std::string(val.name);
                uint32_t dup = 0;
                while (mod().find_wire(wname).has_value()) {
                    wname = prefix + std::string(val.name) + "_" + std::to_string(dup++);
                }
                WireId wid = mod().add_wire(std::move(wname), w,
                                            PortDir::None, type.isSigned());
                mod().wires[wid].rtl_hier_name = rtl_prefix + std::string(val.name);
                mod().wires[wid].dims = extract_dims(type, w);
                sym_to_wire_[&member] = wid;
            } else if (member.kind == slang::ast::SymbolKind::GenerateBlock) {
                const auto& gb = member.as<slang::ast::GenerateBlockSymbol>();
                if (!gb.isUninstantiated) {
                    const std::string gname = gb.getExternalName();
                    collect_wires(gb, prefix + gname + "_", rtl_prefix + gname + ".");
                }
            } else if (member.kind == slang::ast::SymbolKind::GenerateBlockArray) {
                const auto& gba = member.as<slang::ast::GenerateBlockArraySymbol>();
                const std::string gname = gba.getExternalName();
                for (size_t i = 0; i < gba.entries.size(); ++i) {
                    const auto* entry = gba.entries[i];
                    if (entry && !entry->isUninstantiated) {
                        int64_t idx = static_cast<int64_t>(i);
                        if (entry->arrayIndex) {
                            if (auto v = entry->arrayIndex->as<int64_t>()) idx = *v;
                        }
                        std::string p  = prefix + gname + "_" + std::to_string(idx) + "_";
                        std::string rp = rtl_prefix + gname + "[" + std::to_string(idx) + "].";
                        collect_wires(*entry, p, rp);
                    }
                }
            }
        }
    }

    void lower_members(const slang::ast::Scope& scope,
                       const std::string& prefix,
                       const std::string& rtl_prefix) {
        for (const auto& member : scope.members()) {
            if (member.kind == slang::ast::SymbolKind::Net) {
                const auto& net = member.as<slang::ast::NetSymbol>();
                if (net.getInitializer() && sym_to_wire_.contains(&member)) {
                    SigSpec lhs = mod().wire_sig(sym_to_wire_.at(&member));
                    SigSpec rhs = lower_expr(*net.getInitializer());
                    if (lhs.width() != rhs.width()) {
                        rhs = rhs.resized(lhs.width(), net.getInitializer()->type->isSigned());
                    }
                    mod().connect(lhs, rhs);
                }
            } else if (member.kind == slang::ast::SymbolKind::ContinuousAssign) {
                const auto& ca = member.as<slang::ast::ContinuousAssignSymbol>();
                const auto& expr = ca.getAssignment();
                if (expr.kind == slang::ast::ExpressionKind::Assignment) {
                    const auto& assign = expr.as<slang::ast::AssignmentExpression>();
                    SigSpec lhs = lower_lvalue(assign.left());
                    const auto* prev_lv = active_lvalue_;
                    active_lvalue_ = &assign.left();
                    SigSpec rhs = lower_expr(assign.right());
                    active_lvalue_ = prev_lv;
                    if (lhs.width() != rhs.width()) {
                        rhs = rhs.resized(lhs.width(), assign.right().type->isSigned());
                    }
                    mod().connect(lhs, rhs);
                }
            } else if (member.kind == slang::ast::SymbolKind::ProceduralBlock) {
                lower_procedural_block(member.as<slang::ast::ProceduralBlockSymbol>());
            } else if (member.kind == slang::ast::SymbolKind::Instance) {
                lower_sub_instance(member.as<slang::ast::InstanceSymbol>(), prefix, rtl_prefix);
            } else if (member.kind == slang::ast::SymbolKind::InstanceArray) {
                lower_instance_array(member.as<slang::ast::InstanceArraySymbol>(), prefix, rtl_prefix);
            } else if (member.kind == slang::ast::SymbolKind::UninstantiatedDef) {
                lower_blackbox_instance(member.as<slang::ast::UninstantiatedDefSymbol>(), prefix);
            } else if (member.kind == slang::ast::SymbolKind::GenerateBlock) {
                const auto& gb = member.as<slang::ast::GenerateBlockSymbol>();
                if (!gb.isUninstantiated) {
                    const std::string gname = gb.getExternalName();
                    lower_members(gb, prefix + gname + "_", rtl_prefix + gname + ".");
                }
            } else if (member.kind == slang::ast::SymbolKind::GenerateBlockArray) {
                const auto& gba = member.as<slang::ast::GenerateBlockArraySymbol>();
                const std::string gname = gba.getExternalName();
                for (size_t i = 0; i < gba.entries.size(); ++i) {
                    const auto* entry = gba.entries[i];
                    if (entry && !entry->isUninstantiated) {
                        int64_t idx = static_cast<int64_t>(i);
                        if (entry->arrayIndex) {
                            if (auto v = entry->arrayIndex->as<int64_t>()) idx = *v;
                        }
                        std::string p  = prefix + gname + "_" + std::to_string(idx) + "_";
                        std::string rp = rtl_prefix + gname + "[" + std::to_string(idx) + "].";
                        lower_members(*entry, p, rp);
                    }
                }
            }
        }
    }

    void lower_sub_instance(const slang::ast::InstanceSymbol& inst,
                            const std::string& prefix,
                            const std::string& rtl_prefix,
                            const std::string& name_override = {},
                            const std::string& rtl_name_override = {}) {
        // Note: lowering child body may push to res_.design.modules, so always access mod() via mod_id_!
        ModuleId child_id = parent_.lower_body(inst.body, std::string(inst.getDefinition().name));
        const std::string child_mod_name = res_.design.modules[child_id].name;

        std::map<std::string, SigSpec> ports;
        for (const auto* conn : inst.getPortConnections()) {
            const auto* expr = conn->getExpression();
            if (!expr) continue;
            std::string pname(conn->port.name);

            // Handle output port AssignmentExpression (slang wraps output connections as Assignment).
            if (expr->kind == slang::ast::ExpressionKind::Assignment) {
                const auto& ae = expr->as<slang::ast::AssignmentExpression>();
                ports[pname] = lower_lvalue(ae.left());
            } else {
                ports[pname] = lower_expr(*expr);
            }
        }

        std::string cell_name = name_override.empty()
                                    ? (prefix + std::string(inst.name))
                                    : name_override;
        std::string rtl_name  = rtl_name_override.empty()
                                    ? (rtl_prefix + std::string(inst.name))
                                    : rtl_name_override;
        CellId cid = mod().add_cell(std::move(cell_name), CellKind::Instance,
                                    std::move(ports), {}, child_mod_name);
        mod().cells[cid].rtl_hier_name = std::move(rtl_name);
    }

    void lower_instance_array(const slang::ast::InstanceArraySymbol& arr,
                              const std::string& prefix,
                              const std::string& rtl_prefix) {
        const std::string base_flat = arr.name.empty() ? prefix : (prefix + std::string(arr.name));
        const std::string base_rtl  = arr.name.empty() ? rtl_prefix : (rtl_prefix + std::string(arr.name));
        for (size_t i = 0; i < arr.elements.size(); ++i) {
            const auto* elem = arr.elements[i];
            if (!elem) continue;
            const int32_t idx = arr.range.lower() + static_cast<int32_t>(i);
            const std::string idx_s = std::to_string(idx);
            if (elem->kind == slang::ast::SymbolKind::Instance) {
                std::string elem_flat = base_flat + "_" + idx_s;
                std::string elem_rtl  = base_rtl + "[" + idx_s + "]";
                lower_sub_instance(elem->as<slang::ast::InstanceSymbol>(),
                                   prefix, rtl_prefix, elem_flat, elem_rtl);
            } else if (elem->kind == slang::ast::SymbolKind::InstanceArray) {
                std::string sub_flat = base_flat + "_" + idx_s;
                std::string sub_rtl  = base_rtl + "[" + idx_s + "]";
                lower_instance_array(elem->as<slang::ast::InstanceArraySymbol>(),
                                     sub_flat, sub_rtl);
            }
        }
    }

    void lower_blackbox_instance(const slang::ast::UninstantiatedDefSymbol& udef,
                                 const std::string& prefix) {
        std::map<std::string, SigSpec> ports;
        auto pnames = udef.getPortNames();
        auto pconns = udef.getPortConnections();
        for (size_t i = 0; i < pconns.size(); ++i) {
            const auto* aexpr = pconns[i];
            if (!aexpr || aexpr->kind != slang::ast::AssertionExprKind::Simple) continue;
            const auto& expr = aexpr->as<slang::ast::SimpleAssertionExpr>().expr;
            std::string pname = (i < pnames.size() && !pnames[i].empty())
                                    ? std::string(pnames[i])
                                    : ("P" + std::to_string(i));
            if (expr.kind == slang::ast::ExpressionKind::Assignment) {
                ports[pname] = lower_lvalue(expr.as<slang::ast::AssignmentExpression>().left());
            } else {
                ports[pname] = lower_expr(expr);
            }
        }
        std::string cell_name = prefix + std::string(udef.name);
        mod().add_cell(std::move(cell_name), CellKind::Instance, std::move(ports), {},
                       std::string(udef.definitionName));
    }

    /// Evaluate a compile-time constant expression using slang's EvalContext (enums, struct
    /// parameters like `P.XLEN`, `$clog2`, `2**N`, etc.) when not dependent on a runtime loop var.
    std::optional<slang::SVInt> eval_slang_const(const slang::ast::Expression& expr) {
        if (expr.constant && expr.constant->isInteger()) {
            return expr.constant->integer();
        }
        if (expr.kind == slang::ast::ExpressionKind::NamedValue) {
            const auto& sym = expr.as<slang::ast::NamedValueExpression>().symbol;
            if (sym.kind == slang::ast::SymbolKind::EnumValue) {
                const auto& cv = sym.as<slang::ast::EnumValueSymbol>().getValue();
                if (cv.isInteger()) return cv.integer();
            } else if (sym.kind == slang::ast::SymbolKind::Parameter) {
                const auto& cv = sym.as<slang::ast::ParameterSymbol>().getValue();
                if (cv.isInteger()) return cv.integer();
            }
            return std::nullopt;
        }
        if (!body_ || !loop_vars_.empty()) return std::nullopt;
        slang::ast::ASTContext ast_ctx(*body_, slang::ast::LookupLocation::max);
        slang::ast::EvalContext eval_ctx(ast_ctx);
        auto cv = expr.eval(eval_ctx);
        if (cv && cv.isInteger()) return cv.integer();
        return std::nullopt;
    }

    std::optional<int64_t> try_eval_int(const slang::ast::Expression& expr) {
        if (expr.constant && expr.constant->isInteger()) {
            return expr.constant->integer().as<int64_t>();
        }
        switch (expr.kind) {
            case slang::ast::ExpressionKind::IntegerLiteral:
                return expr.as<slang::ast::IntegerLiteral>().getValue().as<int64_t>();
            case slang::ast::ExpressionKind::NamedValue: {
                const auto& nv = expr.as<slang::ast::NamedValueExpression>();
                auto it = loop_vars_.find(&nv.symbol);
                if (it != loop_vars_.end()) return it->second;
                if (nv.symbol.kind == slang::ast::SymbolKind::Parameter) {
                    const auto& cv = nv.symbol.as<slang::ast::ParameterSymbol>().getValue();
                    if (cv.isInteger()) return cv.integer().as<int64_t>();
                } else if (nv.symbol.kind == slang::ast::SymbolKind::EnumValue) {
                    const auto& cv = nv.symbol.as<slang::ast::EnumValueSymbol>().getValue();
                    if (cv.isInteger()) return cv.integer().as<int64_t>();
                }
                return std::nullopt;
            }
            case slang::ast::ExpressionKind::MemberAccess:
            case slang::ast::ExpressionKind::Call: {
                if (body_) {
                    slang::ast::ASTContext ast_ctx(*body_, slang::ast::LookupLocation::max);
                    slang::ast::EvalContext eval_ctx(ast_ctx);
                    auto cv = expr.eval(eval_ctx);
                    if (cv && cv.isInteger()) return cv.integer().as<int64_t>();
                }
                return std::nullopt;
            }
            case slang::ast::ExpressionKind::LValueReference:
                return active_lvalue_ ? try_eval_int(*active_lvalue_) : std::nullopt;
            case slang::ast::ExpressionKind::Conversion:
                return try_eval_int(expr.as<slang::ast::ConversionExpression>().operand());
            case slang::ast::ExpressionKind::UnaryOp: {
                const auto& u = expr.as<slang::ast::UnaryExpression>();
                auto v = try_eval_int(u.operand());
                if (!v) return std::nullopt;
                if (u.op == slang::ast::UnaryOperator::Minus) return -(*v);
                if (u.op == slang::ast::UnaryOperator::Plus) return *v;
                if (u.op == slang::ast::UnaryOperator::BitwiseNot) return ~(*v);
                if (u.op == slang::ast::UnaryOperator::LogicalNot) return (*v == 0) ? 1 : 0;
                return std::nullopt;
            }
            case slang::ast::ExpressionKind::BinaryOp: {
                const auto& b = expr.as<slang::ast::BinaryExpression>();
                auto l = try_eval_int(b.left());
                auto r = try_eval_int(b.right());
                if (!l || !r) return std::nullopt;
                switch (b.op) {
                    case slang::ast::BinaryOperator::Add:              return *l + *r;
                    case slang::ast::BinaryOperator::Subtract:         return *l - *r;
                    case slang::ast::BinaryOperator::Multiply:         return *l * *r;
                    case slang::ast::BinaryOperator::Divide:           return *r != 0 ? std::optional<int64_t>(*l / *r) : std::nullopt;
                    case slang::ast::BinaryOperator::Mod:              return *r != 0 ? std::optional<int64_t>(*l % *r) : std::nullopt;
                    case slang::ast::BinaryOperator::Power: {
                        if (*r < 0 || *r > 62) return std::nullopt;
                        int64_t p = 1;
                        for (int64_t i = 0; i < *r; ++i) p *= *l;
                        return p;
                    }
                    case slang::ast::BinaryOperator::BinaryAnd:        return (*l) & (*r);
                    case slang::ast::BinaryOperator::BinaryOr:         return (*l) | (*r);
                    case slang::ast::BinaryOperator::BinaryXor:        return (*l) ^ (*r);
                    case slang::ast::BinaryOperator::LogicalShiftLeft:
                    case slang::ast::BinaryOperator::ArithmeticShiftLeft:  return (*r >= 0 && *r < 63) ? std::optional<int64_t>((*l) << (*r)) : std::nullopt;
                    case slang::ast::BinaryOperator::LogicalShiftRight:
                    case slang::ast::BinaryOperator::ArithmeticShiftRight: return (*r >= 0 && *r < 63) ? std::optional<int64_t>((*l) >> (*r)) : std::nullopt;
                    case slang::ast::BinaryOperator::LogicalAnd:       return (*l != 0 && *r != 0) ? 1 : 0;
                    case slang::ast::BinaryOperator::LogicalOr:        return (*l != 0 || *r != 0) ? 1 : 0;
                    case slang::ast::BinaryOperator::LessThan:         return *l < *r ? 1 : 0;
                    case slang::ast::BinaryOperator::LessThanEqual:    return *l <= *r ? 1 : 0;
                    case slang::ast::BinaryOperator::GreaterThan:      return *l > *r ? 1 : 0;
                    case slang::ast::BinaryOperator::GreaterThanEqual: return *l >= *r ? 1 : 0;
                    case slang::ast::BinaryOperator::Equality:         return *l == *r ? 1 : 0;
                    case slang::ast::BinaryOperator::Inequality:       return *l != *r ? 1 : 0;
                    default: return std::nullopt;
                }
            }
            default:
                if (auto sv = eval_slang_const(expr)) return sv->as<int64_t>();
                return std::nullopt;
        }
    }

    SigSpec lower_lvalue(const slang::ast::Expression& expr) {
        switch (expr.kind) {
            case slang::ast::ExpressionKind::NamedValue: {
                const auto& nv = expr.as<slang::ast::NamedValueExpression>();
                auto it = sym_to_wire_.find(&nv.symbol);
                if (it != sym_to_wire_.end()) {
                    return mod().wire_sig(it->second);
                }
                res_.errors.push_back("unresolved signal '" + std::string(nv.symbol.name) + "'");
                res_.ok = false;
                return {};
            }
            case slang::ast::ExpressionKind::MemberAccess: {
                const auto& ma = expr.as<slang::ast::MemberAccessExpression>();
                SigSpec base = lower_lvalue(ma.value());
                if (ma.member.kind == slang::ast::SymbolKind::Field) {
                    const auto& fld = ma.member.as<slang::ast::FieldSymbol>();
                    uint32_t fw = expr.type ? type_bit_width(*expr.type) : 1;
                    return safe_slice(base, static_cast<int64_t>(fld.bitOffset), fw);
                }
                break;
            }
            case slang::ast::ExpressionKind::RangeSelect: {
                const auto& rs = expr.as<slang::ast::RangeSelectExpression>();
                SigSpec base = lower_lvalue(rs.value());
                const auto& vtype = *rs.value().type;
                auto range = vtype.getFixedRange();
                const auto* etype = vtype.getArrayElementType();
                const uint32_t elem_w = etype ? std::max<uint32_t>(1u, type_bit_width(*etype)) : 1u;

                auto lv = try_eval_int(rs.left());
                auto rv = try_eval_int(rs.right());
                if (lv && rv) {
                    int32_t lo_i = 0, hi_i = 0;
                    switch (rs.getSelectionKind()) {
                        case slang::ast::RangeSelectionKind::Simple: {
                            int32_t t0 = range.translateIndex(static_cast<int32_t>(*lv));
                            int32_t t1 = range.translateIndex(static_cast<int32_t>(*rv));
                            lo_i = std::min(t0, t1);
                            hi_i = std::max(t0, t1);
                            break;
                        }
                        case slang::ast::RangeSelectionKind::IndexedUp: {
                            int32_t w = static_cast<int32_t>(*rv);
                            int32_t start = static_cast<int32_t>(*lv);
                            int32_t end = range.isLittleEndian() ? (start + w - 1) : (start - w + 1);
                            int32_t t0 = range.translateIndex(start);
                            int32_t t1 = range.translateIndex(end);
                            lo_i = std::min(t0, t1);
                            hi_i = std::max(t0, t1);
                            break;
                        }
                        case slang::ast::RangeSelectionKind::IndexedDown: {
                            int32_t w = static_cast<int32_t>(*rv);
                            int32_t start = static_cast<int32_t>(*lv);
                            int32_t end = range.isLittleEndian() ? (start - w + 1) : (start + w - 1);
                            int32_t t0 = range.translateIndex(start);
                            int32_t t1 = range.translateIndex(end);
                            lo_i = std::min(t0, t1);
                            hi_i = std::max(t0, t1);
                            break;
                        }
                    }
                    uint32_t cnt = static_cast<uint32_t>(hi_i - lo_i + 1);
                    return safe_slice(base, static_cast<int64_t>(lo_i) * elem_w, cnt * elem_w);
                }
                break;
            }
            case slang::ast::ExpressionKind::ElementSelect: {
                const auto& es = expr.as<slang::ast::ElementSelectExpression>();
                SigSpec base = lower_lvalue(es.value());
                const auto& vtype = *es.value().type;
                auto range = vtype.getFixedRange();
                const auto* etype = vtype.getArrayElementType();
                const uint32_t elem_w = etype ? std::max<uint32_t>(1u, type_bit_width(*etype)) : 1u;
                if (auto idx = try_eval_int(es.selector())) {
                    int32_t pos = range.translateIndex(static_cast<int32_t>(*idx));
                    return safe_slice(base, static_cast<int64_t>(pos) * elem_w, elem_w);
                }
                break;
            }
            case slang::ast::ExpressionKind::Concatenation: {
                const auto& cat = expr.as<slang::ast::ConcatenationExpression>();
                std::vector<SigSpec> parts;
                for (const auto* op : cat.operands()) {
                    parts.push_back(lower_lvalue(*op));
                }
                return SigSpec::concat_msb_first(parts);
            }
            case slang::ast::ExpressionKind::Conversion:
                return lower_lvalue(expr.as<slang::ast::ConversionExpression>().operand());
            default:
                break;
        }
        res_.warnings.push_back(std::string("slang: unsupported lvalue kind: ") +
                                std::string(slang::ast::toString(expr.kind)));
        return {};
    }

    SigSpec lower_expr(const slang::ast::Expression& expr) {
        // IEEE 1800 §11.4.12.1: zero-count replication `{0{...}}` inside a concatenation
        // contributes 0 bits (must check before `result_w = max(1, ...)` clamping!).
        if (expr.kind == slang::ast::ExpressionKind::Replication) {
            const auto& rep = expr.as<slang::ast::ReplicationExpression>();
            if (auto cnt = try_eval_int(rep.count()); cnt && *cnt == 0) {
                return {};
            }
        }
        const uint32_t result_w =
            expr.type ? std::max<uint32_t>(1u, type_bit_width(*expr.type)) : 1u;

        if (auto sv = eval_slang_const(expr)) {
            return SigSpec::constant(svint_to_const(*sv)).resized(result_w, sv->isSigned());
        }
        if (auto cv = try_eval_int(expr)) {
            return SigSpec::constant(static_cast<uint64_t>(*cv), result_w);
        }

        switch (expr.kind) {
            case slang::ast::ExpressionKind::Call: {
                const auto& call = expr.as<slang::ast::CallExpression>();
                if (!call.isSystemCall()) {
                    if (const auto* const* sub_ptr =
                            std::get_if<const slang::ast::SubroutineSymbol*>(&call.subroutine);
                        sub_ptr && *sub_ptr &&
                        (*sub_ptr)->subroutineKind == slang::ast::SubroutineKind::Function) {
                        return lower_function_call(call, **sub_ptr, result_w);
                    }
                }
                std::string_view fname = call.getSubroutineName();
                if ((fname == "$signed" || fname == "$unsigned") && !call.arguments().empty()) {
                    return lower_expr(*call.arguments()[0]).resized(result_w, fname == "$signed");
                }
                if (fname == "$countones" && !call.arguments().empty()) {
                    SigSpec arg = lower_expr(*call.arguments()[0]);
                    SigSpec sum = SigSpec::constant(0, result_w);
                    for (uint32_t i = 0; i < arg.width(); ++i) {
                        WireId nw = mod().add_temp_wire("cnt", result_w);
                        mod().add_anon_cell("add", CellKind::Add,
                                            {{"A", sum},
                                             {"B", arg.slice(i, 1).resized(result_w, false)},
                                             {"Y", mod().wire_sig(nw)}});
                        sum = mod().wire_sig(nw);
                    }
                    return sum;
                }
                if (fname == "$test$plusargs") {
                    return SigSpec::constant(0, result_w);
                }
                res_.warnings.push_back("slang: unsupported call: " + std::string(fname));
                return SigSpec::constant(0, result_w);
            }
            case slang::ast::ExpressionKind::IntegerLiteral: {
                const auto& lit = expr.as<slang::ast::IntegerLiteral>();
                return SigSpec::constant(svint_to_const(lit.getValue()));
            }
            case slang::ast::ExpressionKind::UnbasedUnsizedIntegerLiteral: {
                const auto& lit = expr.as<slang::ast::UnbasedUnsizedIntegerLiteral>();
                auto lv = lit.getLiteralValue();
                Bit b = Bit::Zero;
                if (lv.isUnknown()) b = (lv.value == slang::logic_t::Z_VALUE) ? Bit::Z : Bit::X;
                else if (lv.value == 1) b = Bit::One;
                return SigSpec(ConstBits(std::vector<Bit>(result_w, b)));
            }
            case slang::ast::ExpressionKind::LValueReference:
                return active_lvalue_ ? lower_expr(*active_lvalue_) : SigSpec::constant(0, result_w);

            case slang::ast::ExpressionKind::NamedValue: {
                const auto& nv = expr.as<slang::ast::NamedValueExpression>();
                auto wit = sym_to_wire_.find(&nv.symbol);
                if (wit != sym_to_wire_.end()) {
                    auto bit_it = blocking_env_.find(wit->second);
                    if (bit_it != blocking_env_.end()) {
                        return SigSpec::from_bits(bit_it->second);
                    }
                }
                return lower_lvalue(expr);
            }

            case slang::ast::ExpressionKind::MemberAccess: {
                const auto& ma = expr.as<slang::ast::MemberAccessExpression>();
                SigSpec base = lower_expr(ma.value());
                if (ma.member.kind == slang::ast::SymbolKind::Field) {
                    const auto& fld = ma.member.as<slang::ast::FieldSymbol>();
                    return safe_slice(base, static_cast<int64_t>(fld.bitOffset), result_w);
                }
                return SigSpec::constant(0, result_w);
            }

            case slang::ast::ExpressionKind::ElementSelect: {
                const auto& es = expr.as<slang::ast::ElementSelectExpression>();
                const auto& vtype = *es.value().type;
                auto range = vtype.getFixedRange();
                const auto* etype = vtype.getArrayElementType();
                const uint32_t elem_w = etype ? std::max<uint32_t>(1u, type_bit_width(*etype)) : 1u;
                if (auto idx = try_eval_int(es.selector())) {
                    int32_t pos = range.translateIndex(static_cast<int32_t>(*idx));
                    // O(1) fast path for constant element select on an SSA-tracked blocking wire (e.g. clmul.sv S[...]).
                    if (es.value().kind == slang::ast::ExpressionKind::NamedValue) {
                        const auto& nv = es.value().as<slang::ast::NamedValueExpression>();
                        auto wit = sym_to_wire_.find(&nv.symbol);
                        if (wit != sym_to_wire_.end()) {
                            auto bit_it = blocking_env_.find(wit->second);
                            if (bit_it != blocking_env_.end()) {
                                const auto& bits = bit_it->second;
                                std::vector<SigBit> out_bits;
                                out_bits.reserve(elem_w);
                                const int64_t start = static_cast<int64_t>(pos) * elem_w;
                                for (uint32_t k = 0; k < elem_w; ++k) {
                                    int64_t p = start + static_cast<int64_t>(k);
                                    out_bits.push_back(
                                        (p >= 0 && static_cast<uint64_t>(p) < bits.size())
                                            ? bits[static_cast<size_t>(p)]
                                            : SigBit::from_const(Bit::Zero));
                                }
                                return SigSpec::from_bits(out_bits);
                            }
                        }
                    }
                    SigSpec base = lower_expr(es.value());
                    return safe_slice(base, static_cast<int64_t>(pos) * elem_w, elem_w);
                }
                SigSpec base = lower_expr(es.value());
                SigSpec sel = lower_expr(es.selector());
                return build_dynamic_mux(base, sel, static_cast<uint32_t>(range.width()),
                                         elem_w, range.right, range.isLittleEndian());
            }

            case slang::ast::ExpressionKind::RangeSelect: {
                const auto& rs = expr.as<slang::ast::RangeSelectExpression>();
                SigSpec base = lower_expr(rs.value());
                const auto& vtype = *rs.value().type;
                auto range = vtype.getFixedRange();
                const auto* etype = vtype.getArrayElementType();
                const uint32_t elem_w = etype ? std::max<uint32_t>(1u, type_bit_width(*etype)) : 1u;
                auto lv = try_eval_int(rs.left());
                auto rv = try_eval_int(rs.right());
                if (lv && rv) {
                    int32_t lo_i = 0, hi_i = 0;
                    switch (rs.getSelectionKind()) {
                        case slang::ast::RangeSelectionKind::Simple: {
                            int32_t t0 = range.translateIndex(static_cast<int32_t>(*lv));
                            int32_t t1 = range.translateIndex(static_cast<int32_t>(*rv));
                            lo_i = std::min(t0, t1);
                            hi_i = std::max(t0, t1);
                            break;
                        }
                        case slang::ast::RangeSelectionKind::IndexedUp: {
                            int32_t w = static_cast<int32_t>(*rv);
                            int32_t start = static_cast<int32_t>(*lv);
                            int32_t end = range.isLittleEndian() ? (start + w - 1) : (start - w + 1);
                            int32_t t0 = range.translateIndex(start);
                            int32_t t1 = range.translateIndex(end);
                            lo_i = std::min(t0, t1);
                            hi_i = std::max(t0, t1);
                            break;
                        }
                        case slang::ast::RangeSelectionKind::IndexedDown: {
                            int32_t w = static_cast<int32_t>(*rv);
                            int32_t start = static_cast<int32_t>(*lv);
                            int32_t end = range.isLittleEndian() ? (start - w + 1) : (start + w - 1);
                            int32_t t0 = range.translateIndex(start);
                            int32_t t1 = range.translateIndex(end);
                            lo_i = std::min(t0, t1);
                            hi_i = std::max(t0, t1);
                            break;
                        }
                    }
                    uint32_t cnt = static_cast<uint32_t>(hi_i - lo_i + 1);
                    return safe_slice(base, static_cast<int64_t>(lo_i) * elem_w, cnt * elem_w);
                }
                // Dynamic indexed part-select: `base[dyn_idx +: W]` or `base[dyn_idx -: W]`
                if (rv) {
                    const uint32_t w_elems = static_cast<uint32_t>(*rv);
                    const uint32_t out_w   = w_elems * elem_w;
                    SigSpec dyn_left = lower_expr(rs.left());
                    const uint32_t sw = std::max<uint32_t>(dyn_left.width(), 1u);
                    // Compute LSB bit offset = (start_elem - range.right) * elem_w
                    int32_t adj = range.right;
                    if (rs.getSelectionKind() == slang::ast::RangeSelectionKind::IndexedDown &&
                        range.isLittleEndian()) {
                        adj += static_cast<int32_t>(w_elems) - 1;
                    }
                    SigSpec shift_elems = dyn_left;
                    if (adj != 0) {
                        WireId aw = mod().add_temp_wire("ps_idx", sw);
                        mod().add_anon_cell("sub", CellKind::Sub,
                                            {{"A", dyn_left},
                                             {"B", SigSpec::constant(static_cast<uint64_t>(adj), sw)},
                                             {"Y", mod().wire_sig(aw)}});
                        shift_elems = mod().wire_sig(aw);
                    }
                    SigSpec shift_bits = shift_elems;
                    if (elem_w > 1) {
                        uint32_t bw = sw + 8;
                        WireId mw = mod().add_temp_wire("ps_sh", bw);
                        mod().add_anon_cell("mul", CellKind::Mul,
                                            {{"A", shift_elems.resized(bw, false)},
                                             {"B", SigSpec::constant(elem_w, bw)},
                                             {"Y", mod().wire_sig(mw)}});
                        shift_bits = mod().wire_sig(mw);
                    }
                    WireId shw = mod().add_temp_wire("ps_shr", base.width());
                    mod().add_anon_cell("shr", CellKind::Shr,
                                        {{"A", base}, {"B", shift_bits}, {"Y", mod().wire_sig(shw)}});
                    return safe_slice(mod().wire_sig(shw), 0, out_w);
                }
                return SigSpec::constant(0, result_w);
            }

            case slang::ast::ExpressionKind::SimpleAssignmentPattern:
            case slang::ast::ExpressionKind::StructuredAssignmentPattern:
            case slang::ast::ExpressionKind::ReplicatedAssignmentPattern: {
                const auto& ap = static_cast<const slang::ast::AssignmentPatternExpressionBase&>(expr);
                std::vector<SigSpec> parts;
                for (const auto* op : ap.elements()) {
                    parts.push_back(lower_expr(*op));
                }
                return SigSpec::concat_msb_first(parts).resized(result_w, false);
            }

            case slang::ast::ExpressionKind::Streaming: {
                const auto& sc = expr.as<slang::ast::StreamingConcatenationExpression>();
                std::vector<SigSpec> parts;
                for (const auto& stream : sc.streams()) {
                    parts.push_back(lower_expr(*stream.operand));
                }
                SigSpec flat = SigSpec::concat_msb_first(parts);
                // StreamingConcatenationExpression has UnpackedStreaming/void type in slang,
                // so use sc.getBitstreamWidth() (or flat.width()) instead of result_w (which is 1).
                const uint32_t stream_w =
                    sc.getBitstreamWidth() > 0 ? static_cast<uint32_t>(sc.getBitstreamWidth())
                                               : flat.width();
                if (sc.getSliceSize() > 0) {
                    const uint32_t slice_w = static_cast<uint32_t>(sc.getSliceSize());
                    std::vector<SigSpec> rev_slices;
                    for (uint32_t off = 0; off < flat.width(); off += slice_w) {
                        uint32_t w = std::min(slice_w, flat.width() - off);
                        rev_slices.push_back(flat.slice(off, w));
                    }
                    // concat_msb_first puts index 0 at MSB, reversing LSB->MSB slices!
                    return SigSpec::concat_msb_first(rev_slices).resized(stream_w, false);
                }
                return flat.resized(stream_w, false);
            }

            case slang::ast::ExpressionKind::Inside: {
                const auto& ins = expr.as<slang::ast::InsideExpression>();
                SigSpec lhs = lower_expr(ins.left());
                SigSpec acc = SigSpec::constant(0, 1);
                for (const auto* r : ins.rangeList()) {
                    SigSpec match_bit;
                    if (r->kind == slang::ast::ExpressionKind::ValueRange) {
                        const auto& vr = r->as<slang::ast::ValueRangeExpression>();
                        SigSpec lo = lower_expr(vr.left()).resized(lhs.width(), lhs.width() > 0 && ins.left().type->isSigned());
                        SigSpec hi = lower_expr(vr.right()).resized(lhs.width(), lhs.width() > 0 && ins.left().type->isSigned());
                        WireId ge = mod().add_temp_wire("in_ge", 1);
                        WireId le = mod().add_temp_wire("in_le", 1);
                        WireId ok = mod().add_temp_wire("in_rng", 1);
                        mod().add_anon_cell("ge", CellKind::Ge, {{"A", lhs}, {"B", lo}, {"Y", mod().wire_sig(ge)}});
                        mod().add_anon_cell("le", CellKind::Le, {{"A", lhs}, {"B", hi}, {"Y", mod().wire_sig(le)}});
                        mod().add_anon_cell("and", CellKind::And, {{"A", mod().wire_sig(ge)}, {"B", mod().wire_sig(le)}, {"Y", mod().wire_sig(ok)}});
                        match_bit = mod().wire_sig(ok);
                    } else {
                        SigSpec rv = lower_expr(*r).resized(lhs.width(), false);
                        WireId eq = mod().add_temp_wire("in_eq", 1);
                        mod().add_anon_cell("eq", CellKind::Eq, {{"A", lhs}, {"B", rv}, {"Y", mod().wire_sig(eq)}});
                        match_bit = mod().wire_sig(eq);
                    }
                    if (acc.is_const() && acc.as_const().bits[0] == Bit::Zero) {
                        acc = match_bit;
                    } else {
                        WireId ow = mod().add_temp_wire("in_or", 1);
                        mod().add_anon_cell("or", CellKind::Or, {{"A", acc}, {"B", match_bit}, {"Y", mod().wire_sig(ow)}});
                        acc = mod().wire_sig(ow);
                    }
                }
                return acc;
            }

            case slang::ast::ExpressionKind::Concatenation: {
                const auto& cat = expr.as<slang::ast::ConcatenationExpression>();
                std::vector<SigSpec> parts;
                for (const auto* op : cat.operands()) {
                    parts.push_back(lower_expr(*op));
                }
                return SigSpec::concat_msb_first(parts);
            }

            case slang::ast::ExpressionKind::Replication: {
                const auto& rep = expr.as<slang::ast::ReplicationExpression>();
                auto count = try_eval_int(rep.count());
                if (count && *count == 0) return {};
                SigSpec inner = lower_expr(rep.concat());
                if (count && *count > 0) {
                    std::vector<SigSpec> parts(static_cast<size_t>(*count), inner);
                    return SigSpec::concat_msb_first(parts);
                }
                return SigSpec::constant(0, result_w);
            }

            case slang::ast::ExpressionKind::Conversion: {
                const auto& conv = expr.as<slang::ast::ConversionExpression>();
                SigSpec inner = lower_expr(conv.operand());
                return inner.resized(result_w, conv.operand().type->isSigned());
            }

            case slang::ast::ExpressionKind::UnaryOp: {
                const auto& u = expr.as<slang::ast::UnaryExpression>();
                SigSpec a = lower_expr(u.operand());
                CellKind kind = CellKind::Not;
                switch (u.op) {
                    case slang::ast::UnaryOperator::BitwiseNot: kind = CellKind::Not; break;
                    case slang::ast::UnaryOperator::LogicalNot: kind = CellKind::LogicNot; break;
                    case slang::ast::UnaryOperator::BitwiseAnd: kind = CellKind::ReduceAnd; break;
                    case slang::ast::UnaryOperator::BitwiseOr:  kind = CellKind::ReduceOr; break;
                    case slang::ast::UnaryOperator::BitwiseXor: kind = CellKind::ReduceXor; break;
                    case slang::ast::UnaryOperator::BitwiseNand:
                    case slang::ast::UnaryOperator::BitwiseNor:
                    case slang::ast::UnaryOperator::BitwiseXnor: {
                        CellKind rk = (u.op == slang::ast::UnaryOperator::BitwiseNand)
                                          ? CellKind::ReduceAnd
                                          : (u.op == slang::ast::UnaryOperator::BitwiseNor
                                                 ? CellKind::ReduceOr
                                                 : CellKind::ReduceXor);
                        WireId t = mod().add_temp_wire("red", 1);
                        WireId y = mod().add_temp_wire("nred", 1);
                        mod().add_anon_cell("red", rk, {{"A", a}, {"Y", mod().wire_sig(t)}});
                        mod().add_anon_cell("not", CellKind::Not, {{"A", mod().wire_sig(t)}, {"Y", mod().wire_sig(y)}});
                        return mod().wire_sig(y);
                    }
                    case slang::ast::UnaryOperator::Plus:       return a.resized(result_w, u.type->isSigned());
                    case slang::ast::UnaryOperator::Minus: {
                        WireId y = mod().add_temp_wire("neg", result_w);
                        mod().add_anon_cell("sub", CellKind::Sub,
                                            {{"A", SigSpec::constant(0, result_w)},
                                             {"B", a.resized(result_w, u.operand().type->isSigned())},
                                             {"Y", mod().wire_sig(y)}});
                        return mod().wire_sig(y);
                    }
                    default:
                        res_.warnings.push_back("slang: unsupported unary op");
                        return SigSpec::constant(0, result_w);
                }
                WireId y = mod().add_temp_wire("uop", result_w);
                mod().add_anon_cell("uop", kind, {{"A", a}, {"Y", mod().wire_sig(y)}});
                return mod().wire_sig(y);
            }

            case slang::ast::ExpressionKind::BinaryOp: {
                const auto& b = expr.as<slang::ast::BinaryExpression>();
                SigSpec lhs = lower_expr(b.left());
                SigSpec rhs = lower_expr(b.right());
                CellKind kind = CellKind::Add;
                switch (b.op) {
                    case slang::ast::BinaryOperator::Add:                  kind = CellKind::Add; break;
                    case slang::ast::BinaryOperator::Subtract:             kind = CellKind::Sub; break;
                    case slang::ast::BinaryOperator::Multiply:             kind = CellKind::Mul; break;
                    case slang::ast::BinaryOperator::BinaryAnd:            kind = CellKind::And; break;
                    case slang::ast::BinaryOperator::BinaryOr:             kind = CellKind::Or; break;
                    case slang::ast::BinaryOperator::BinaryXor:            kind = CellKind::Xor; break;
                    case slang::ast::BinaryOperator::BinaryXnor: {
                        WireId t = mod().add_temp_wire("xr", result_w);
                        WireId y = mod().add_temp_wire("xnr", result_w);
                        mod().add_anon_cell("xor", CellKind::Xor,
                                            {{"A", lhs}, {"B", rhs}, {"Y", mod().wire_sig(t)}});
                        mod().add_anon_cell("not", CellKind::Not,
                                            {{"A", mod().wire_sig(t)}, {"Y", mod().wire_sig(y)}});
                        return mod().wire_sig(y);
                    }
                    case slang::ast::BinaryOperator::LogicalShiftLeft:
                    case slang::ast::BinaryOperator::ArithmeticShiftLeft:  kind = CellKind::Shl; break;
                    case slang::ast::BinaryOperator::LogicalShiftRight:    kind = CellKind::Shr; break;
                    case slang::ast::BinaryOperator::ArithmeticShiftRight: kind = CellKind::Ashr; break;
                    case slang::ast::BinaryOperator::Equality:
                    case slang::ast::BinaryOperator::CaseEquality:         kind = CellKind::Eq; break;
                    case slang::ast::BinaryOperator::Inequality:
                    case slang::ast::BinaryOperator::CaseInequality:       kind = CellKind::Ne; break;
                    case slang::ast::BinaryOperator::LessThan:             kind = CellKind::Lt; break;
                    case slang::ast::BinaryOperator::LessThanEqual:        kind = CellKind::Le; break;
                    case slang::ast::BinaryOperator::GreaterThan:          kind = CellKind::Gt; break;
                    case slang::ast::BinaryOperator::GreaterThanEqual:     kind = CellKind::Ge; break;
                    case slang::ast::BinaryOperator::LogicalAnd: {
                        SigSpec la = to_bool_bit(lhs);
                        SigSpec rb = to_bool_bit(rhs);
                        WireId y = mod().add_temp_wire("land", 1);
                        mod().add_anon_cell("and", CellKind::And,
                                            {{"A", la}, {"B", rb}, {"Y", mod().wire_sig(y)}});
                        return mod().wire_sig(y);
                    }
                    case slang::ast::BinaryOperator::LogicalOr: {
                        SigSpec la = to_bool_bit(lhs);
                        SigSpec rb = to_bool_bit(rhs);
                        WireId y = mod().add_temp_wire("lor", 1);
                        mod().add_anon_cell("or", CellKind::Or,
                                            {{"A", la}, {"B", rb}, {"Y", mod().wire_sig(y)}});
                        return mod().wire_sig(y);
                    }
                    case slang::ast::BinaryOperator::Power: {
                        // Synthesize `2 ** rhs` as `1 << rhs` (used e.g. in swbytemask).
                        if (auto lv = try_eval_int(b.left()); lv && *lv == 2) {
                            WireId y = mod().add_temp_wire("pow2", result_w);
                            mod().add_anon_cell("shl", CellKind::Shl,
                                                {{"A", SigSpec::constant(1, result_w)},
                                                 {"B", rhs},
                                                 {"Y", mod().wire_sig(y)}});
                            return mod().wire_sig(y);
                        }
                        res_.warnings.push_back("slang: unsupported runtime Power base");
                        return SigSpec::constant(0, result_w);
                    }
                    case slang::ast::BinaryOperator::Divide:
                    case slang::ast::BinaryOperator::Mod: {
                        // Synthesize division/mod by constant power-of-2 as shift/mask.
                        if (auto rv = try_eval_int(b.right()); rv && *rv > 0 && ((*rv & (*rv - 1)) == 0)) {
                            uint32_t sh = 0;
                            for (int64_t t = *rv; t > 1; t >>= 1) ++sh;
                            if (b.op == slang::ast::BinaryOperator::Divide) {
                                WireId y = mod().add_temp_wire("div2", result_w);
                                mod().add_anon_cell("shr", CellKind::Shr,
                                                    {{"A", lhs.resized(result_w, b.left().type->isSigned())},
                                                     {"B", SigSpec::constant(sh, 8)},
                                                     {"Y", mod().wire_sig(y)}});
                                return mod().wire_sig(y);
                            } else {
                                SigSpec mask = SigSpec::constant(static_cast<uint64_t>(*rv - 1), result_w);
                                WireId y = mod().add_temp_wire("mod2", result_w);
                                mod().add_anon_cell("and", CellKind::And,
                                                    {{"A", lhs.resized(result_w, false)},
                                                     {"B", mask},
                                                     {"Y", mod().wire_sig(y)}});
                                return mod().wire_sig(y);
                            }
                        }
                        res_.warnings.push_back(std::string("slang: unsupported binary op: ") +
                                                std::string(slang::ast::toString(b.op)));
                        return SigSpec::constant(0, result_w);
                    }
                    default:
                        res_.warnings.push_back(std::string("slang: unsupported binary op: ") +
                                                std::string(slang::ast::toString(b.op)));
                        return SigSpec::constant(0, result_w);
                }
                WireId y = mod().add_temp_wire("bop", result_w);
                mod().add_anon_cell(
                    "bop", kind,
                    {{"A", lhs}, {"B", rhs}, {"Y", mod().wire_sig(y)}},
                    {{"A_SIGNED", ConstBits::from_bool(b.left().type->isSigned())},
                     {"B_SIGNED", ConstBits::from_bool(b.right().type->isSigned())}});
                return mod().wire_sig(y);
            }

            case slang::ast::ExpressionKind::ConditionalOp: {
                const auto& c = expr.as<slang::ast::ConditionalExpression>();
                SigSpec sel = to_bool_bit(lower_expr(*c.conditions[0].expr));
                SigSpec tval = lower_expr(c.left()).resized(result_w, c.left().type->isSigned());
                SigSpec fval = lower_expr(c.right()).resized(result_w, c.right().type->isSigned());
                WireId y = mod().add_temp_wire("cond", result_w);
                mod().add_anon_cell("mux", CellKind::Mux,
                                    {{"A", fval}, {"B", tval}, {"S", sel}, {"Y", mod().wire_sig(y)}});
                return mod().wire_sig(y);
            }

            default:
                res_.warnings.push_back(std::string("slang: unsupported expression kind: ") +
                                        std::string(slang::ast::toString(expr.kind)));
                return SigSpec::constant(0, result_w);
        }
    }

    SigSpec to_bool_bit(const SigSpec& sig) {
        if (sig.width() == 1) return sig;
        WireId y = mod().add_temp_wire("bool", 1);
        mod().add_anon_cell("reduce_or", CellKind::ReduceOr, {{"A", sig}, {"Y", mod().wire_sig(y)}});
        return mod().wire_sig(y);
    }

    bool exec_loop_step(const slang::ast::Expression& step) {
        if (step.kind == slang::ast::ExpressionKind::UnaryOp) {
            const auto& u = step.as<slang::ast::UnaryExpression>();
            if (u.operand().kind == slang::ast::ExpressionKind::NamedValue) {
                const auto* sym = &u.operand().as<slang::ast::NamedValueExpression>().symbol;
                auto it = loop_vars_.find(sym);
                if (it == loop_vars_.end()) return false;
                if (u.op == slang::ast::UnaryOperator::Preincrement ||
                    u.op == slang::ast::UnaryOperator::Postincrement) {
                    it->second += 1;
                    return true;
                }
                if (u.op == slang::ast::UnaryOperator::Predecrement ||
                    u.op == slang::ast::UnaryOperator::Postdecrement) {
                    it->second -= 1;
                    return true;
                }
            }
        } else if (step.kind == slang::ast::ExpressionKind::Assignment) {
            const auto& ae = step.as<slang::ast::AssignmentExpression>();
            if (ae.left().kind == slang::ast::ExpressionKind::NamedValue) {
                const auto* sym = &ae.left().as<slang::ast::NamedValueExpression>().symbol;
                const auto* prev_lv = active_lvalue_;
                active_lvalue_ = &ae.left();
                auto val = try_eval_int(ae.right());
                active_lvalue_ = prev_lv;
                if (val) {
                    loop_vars_[sym] = *val;
                    return true;
                }
            }
        }
        return false;
    }

    /// Scan a combinational procedural block to identify symbols that are both written by
    /// blocking assignments (`=`) and read inside the same block (requiring SSA forwarding).
    struct SsaScanVisitor : public slang::ast::ASTVisitor<SsaScanVisitor, true, true> {
        std::unordered_set<const slang::ast::Symbol*> written_blocking;
        std::unordered_set<const slang::ast::Symbol*> read_syms;
        std::unordered_set<const slang::ast::Symbol*> nonblocking_lhs;

        void scan_lhs(const slang::ast::Expression& lhs) {
            switch (lhs.kind) {
                case slang::ast::ExpressionKind::NamedValue:
                    written_blocking.insert(&lhs.as<slang::ast::NamedValueExpression>().symbol);
                    return;
                case slang::ast::ExpressionKind::ElementSelect: {
                    const auto& es = lhs.as<slang::ast::ElementSelectExpression>();
                    es.selector().visit(*this);
                    scan_lhs(es.value());
                    return;
                }
                case slang::ast::ExpressionKind::RangeSelect: {
                    const auto& rs = lhs.as<slang::ast::RangeSelectExpression>();
                    rs.left().visit(*this);
                    rs.right().visit(*this);
                    scan_lhs(rs.value());
                    return;
                }
                case slang::ast::ExpressionKind::MemberAccess:
                    scan_lhs(lhs.as<slang::ast::MemberAccessExpression>().value());
                    return;
                case slang::ast::ExpressionKind::Concatenation:
                    for (const auto* op : lhs.as<slang::ast::ConcatenationExpression>().operands()) {
                        scan_lhs(*op);
                    }
                    return;
                default:
                    lhs.visit(*this);
                    return;
            }
        }

        void handle(const slang::ast::AssignmentExpression& ae) {
            ae.right().visit(*this);
            if (!ae.isNonBlocking()) {
                scan_lhs(ae.left());
            } else {
                auto mark_nb = [&](const slang::ast::Expression& e, auto& self) -> void {
                    if (e.kind == slang::ast::ExpressionKind::NamedValue) {
                        nonblocking_lhs.insert(&e.as<slang::ast::NamedValueExpression>().symbol);
                    } else if (e.kind == slang::ast::ExpressionKind::ElementSelect) {
                        e.as<slang::ast::ElementSelectExpression>().selector().visit(*this);
                        self(e.as<slang::ast::ElementSelectExpression>().value(), self);
                    } else if (e.kind == slang::ast::ExpressionKind::RangeSelect) {
                        e.as<slang::ast::RangeSelectExpression>().left().visit(*this);
                        e.as<slang::ast::RangeSelectExpression>().right().visit(*this);
                        self(e.as<slang::ast::RangeSelectExpression>().value(), self);
                    } else if (e.kind == slang::ast::ExpressionKind::MemberAccess) {
                        self(e.as<slang::ast::MemberAccessExpression>().value(), self);
                    }
                };
                mark_nb(ae.left(), mark_nb);
            }
        }

        void handle(const slang::ast::VariableDeclStatement& vd) {
            if (vd.symbol.getInitializer()) {
                vd.symbol.getInitializer()->visit(*this);
                written_blocking.insert(&vd.symbol);
            }
        }

        void handle(const slang::ast::NamedValueExpression& nv) {
            read_syms.insert(&nv.symbol);
        }
    };

    /// Apply a blocking assignment `lhs = rhs`, updating `blocking_env_` for SSA-tracked wires
    /// and emitting `ProcAssign` only for non-tracked wires.
    void apply_blocking_assign(const SigSpec& lhs,
                               const SigSpec& rhs,
                               std::vector<ProcStmt>& out,
                               std::vector<SigSpec>& assigned_targets) {
        if (ssa_tracked_wires_.empty()) {
            assigned_targets.push_back(lhs);
            out.push_back(ProcAssign{lhs, rhs});
            return;
        }
        uint32_t bit_off = 0;
        for (const auto& ch : lhs.chunks()) {
            SigSpec sub_rhs = rhs.slice(bit_off, ch.width);
            bit_off += ch.width;
            if (ch.is_wire() && ssa_tracked_wires_.contains(*ch.wire)) {
                WireId wid = *ch.wire;
                auto& bits = blocking_env_[wid];
                if (bits.empty()) bits = mod().wire_sig(wid).to_bits();
                for (uint32_t k = 0; k < ch.width; ++k) {
                    const uint32_t dst = ch.offset + k;
                    if (dst < bits.size()) bits[dst] = sub_rhs.bit(k);
                }
            } else {
                SigSpec sub_lhs(ch);
                assigned_targets.push_back(sub_lhs);
                out.push_back(ProcAssign{sub_lhs, sub_rhs});
            }
        }
    }

    /// Merge two SSA environments under a 1-bit select (`sel_bit ? env_true : env_false`),
    /// emitting compact Mux cells ONLY for bits that actually differ.
    void merge_two_envs(const std::unordered_map<WireId, std::vector<SigBit>>& env_false,
                        const std::unordered_map<WireId, std::vector<SigBit>>& env_true,
                        const SigSpec& sel_bit,
                        std::unordered_map<WireId, std::vector<SigBit>>& dst) {
        std::unordered_set<WireId> keys;
        for (const auto& [k, _] : env_false) keys.insert(k);
        for (const auto& [k, _] : env_true)  keys.insert(k);
        for (WireId wid : keys) {
            auto it_f = env_false.find(wid);
            auto it_t = env_true.find(wid);
            const std::vector<SigBit> bf =
                (it_f != env_false.end()) ? it_f->second : mod().wire_sig(wid).to_bits();
            const std::vector<SigBit> bt =
                (it_t != env_true.end()) ? it_t->second : mod().wire_sig(wid).to_bits();
            if (bf == bt) {
                dst[wid] = bf;
                continue;
            }
            std::vector<uint32_t> diff_idx;
            std::vector<SigBit> fa, tb;
            for (uint32_t b = 0; b < bf.size() && b < bt.size(); ++b) {
                if (bf[b] != bt[b]) {
                    diff_idx.push_back(b);
                    fa.push_back(bf[b]);
                    tb.push_back(bt[b]);
                }
            }
            std::vector<SigBit> merged = bf;
            if (!diff_idx.empty()) {
                const uint32_t dw = static_cast<uint32_t>(diff_idx.size());
                WireId mw = mod().add_temp_wire("ssamux", dw);
                mod().add_anon_cell("mux", CellKind::Mux,
                                    {{"A", SigSpec::from_bits(fa)},
                                     {"B", SigSpec::from_bits(tb)},
                                     {"S", sel_bit},
                                     {"Y", mod().wire_sig(mw)}});
                for (uint32_t k = 0; k < dw; ++k) {
                    merged[diff_idx[k]] = SigBit::from_wire(mw, k);
                }
            }
            dst[wid] = std::move(merged);
        }
    }

    void lower_stmt(const slang::ast::Statement& stmt,
                    std::vector<ProcStmt>& out,
                    std::vector<SigSpec>& assigned_targets) {
        switch (stmt.kind) {
            case slang::ast::StatementKind::Empty:
                return;
            case slang::ast::StatementKind::VariableDeclaration: {
                const auto& vd = stmt.as<slang::ast::VariableDeclStatement>();
                const uint32_t w = type_bit_width(vd.symbol.getType());
                if (w > 0 && (in_function_call_ || !sym_to_wire_.contains(&vd.symbol))) {
                    if (in_function_call_) {
                        auto prev_it = sym_to_wire_.find(&vd.symbol);
                        fn_saved_syms_.emplace_back(
                            &vd.symbol,
                            prev_it != sym_to_wire_.end() ? std::optional<WireId>(prev_it->second)
                                                          : std::nullopt);
                    }
                    std::string wname = "loc_" + std::string(vd.symbol.name) + "_" +
                                        std::to_string(mod().wires.size());
                    WireId wid = mod().add_wire(std::move(wname), w, PortDir::None,
                                                vd.symbol.getType().isSigned());
                    sym_to_wire_[&vd.symbol] = wid;
                    if (in_function_call_) {
                        ssa_tracked_syms_.insert(&vd.symbol);
                        ssa_tracked_wires_.insert(wid);
                        blocking_env_[wid] = std::vector<SigBit>(w, SigBit::from_const(Bit::Zero));
                    } else if (ssa_tracked_syms_.contains(&vd.symbol)) {
                        ssa_tracked_wires_.insert(wid);
                    }
                }
                if (vd.symbol.getInitializer()) {
                    if (auto v = try_eval_int(*vd.symbol.getInitializer())) {
                        loop_vars_[&vd.symbol] = *v;
                    }
                    if (sym_to_wire_.contains(&vd.symbol)) {
                        SigSpec lhs = mod().wire_sig(sym_to_wire_.at(&vd.symbol));
                        SigSpec rhs = lower_expr(*vd.symbol.getInitializer())
                                          .resized(lhs.width(), vd.symbol.getInitializer()->type->isSigned());
                        apply_blocking_assign(lhs, rhs, out, assigned_targets);
                    }
                }
                return;
            }
            case slang::ast::StatementKind::Return: {
                const auto& ret = stmt.as<slang::ast::ReturnStatement>();
                if (ret.expr && active_return_wire_.has_value()) {
                    const WireId rwid = *active_return_wire_;
                    SigSpec lhs = mod().wire_sig(rwid);
                    SigSpec rhs = lower_expr(*ret.expr).resized(lhs.width(), ret.expr->type->isSigned());
                    if (active_returned_flag_.has_value()) {
                        auto fit = blocking_env_.find(*active_returned_flag_);
                        bool const_zero = (fit != blocking_env_.end() &&
                                           fit->second.size() == 1 &&
                                           fit->second[0].is_const() &&
                                           fit->second[0].constant == Bit::Zero);
                        if (!const_zero && fit != blocking_env_.end()) {
                            SigSpec prev = SigSpec::from_bits(blocking_env_[rwid]);
                            SigSpec flag = SigSpec::from_bits(fit->second);
                            WireId mw = mod().add_temp_wire("fnret", lhs.width());
                            mod().add_anon_cell("mux", CellKind::Mux,
                                                {{"A", rhs}, {"B", prev}, {"S", flag},
                                                 {"Y", mod().wire_sig(mw)}});
                            rhs = mod().wire_sig(mw);
                        }
                        apply_blocking_assign(mod().wire_sig(*active_returned_flag_),
                                              SigSpec::constant(1, 1), out, assigned_targets);
                    }
                    apply_blocking_assign(lhs, rhs, out, assigned_targets);
                }
                return;
            }
            case slang::ast::StatementKind::List: {
                const auto& list = stmt.as<slang::ast::StatementList>();
                for (const auto* s : list.list) lower_stmt(*s, out, assigned_targets);
                return;
            }
            case slang::ast::StatementKind::Block: {
                const auto& blk = stmt.as<slang::ast::BlockStatement>();
                lower_stmt(blk.body, out, assigned_targets);
                return;
            }
            case slang::ast::StatementKind::ExpressionStatement: {
                const auto& es = stmt.as<slang::ast::ExpressionStatement>();
                if (es.expr.kind == slang::ast::ExpressionKind::Assignment) {
                    const auto& assign = es.expr.as<slang::ast::AssignmentExpression>();
                    if (!assign.isNonBlocking() &&
                        assign.left().kind == slang::ast::ExpressionKind::NamedValue) {
                        const auto* sym = &assign.left().as<slang::ast::NamedValueExpression>().symbol;
                        if (sym->kind == slang::ast::SymbolKind::Variable) {
                            const auto& vs = sym->as<slang::ast::VariableSymbol>();
                            // Track only scalar integer loop counters (e.g. `integer i; i = 0;`)
                            if (vs.getType().isSigned() && vs.getType().getBitWidth() == 32 &&
                                (!sym_to_wire_.contains(sym) || !mod().wires[sym_to_wire_[sym]].is_port())) {
                                if (auto v = try_eval_int(assign.right())) {
                                    loop_vars_[sym] = *v;
                                } else {
                                    loop_vars_.erase(sym);
                                }
                            }
                        }
                    }
                    if (assign.left().kind == slang::ast::ExpressionKind::RangeSelect) {
                        const auto& rs = assign.left().as<slang::ast::RangeSelectExpression>();
                        if (rs.value().kind == slang::ast::ExpressionKind::ElementSelect) {
                            const auto& el = rs.value().as<slang::ast::ElementSelectExpression>();
                            auto lv = try_eval_int(rs.left());
                            auto rv = try_eval_int(rs.right());
                            if (!try_eval_int(el.selector()).has_value() && lv && rv) {
                                SigSpec base = lower_lvalue(el.value());
                                SigSpec sel  = lower_expr(el.selector());
                                SigSpec rhs  = lower_expr(assign.right());
                                const auto& vtype = *el.value().type;
                                auto arr_range = vtype.getFixedRange();
                                const auto* etype = vtype.getArrayElementType();
                                const uint32_t elem_w = etype ? std::max<uint32_t>(1u, type_bit_width(*etype)) : 1u;
                                auto elem_range = rs.value().type->getFixedRange();
                                const auto* sub_etype = rs.value().type->getArrayElementType();
                                const uint32_t sub_ew = sub_etype ? std::max<uint32_t>(1u, type_bit_width(*sub_etype)) : 1u;

                                int32_t lo_i = 0, hi_i = 0;
                                switch (rs.getSelectionKind()) {
                                    case slang::ast::RangeSelectionKind::Simple: {
                                        int32_t t0 = elem_range.translateIndex(static_cast<int32_t>(*lv));
                                        int32_t t1 = elem_range.translateIndex(static_cast<int32_t>(*rv));
                                        lo_i = std::min(t0, t1);
                                        hi_i = std::max(t0, t1);
                                        break;
                                    }
                                    case slang::ast::RangeSelectionKind::IndexedUp: {
                                        int32_t w = static_cast<int32_t>(*rv);
                                        int32_t start = static_cast<int32_t>(*lv);
                                        int32_t end = elem_range.isLittleEndian() ? (start + w - 1) : (start - w + 1);
                                        int32_t t0 = elem_range.translateIndex(start);
                                        int32_t t1 = elem_range.translateIndex(end);
                                        lo_i = std::min(t0, t1);
                                        hi_i = std::max(t0, t1);
                                        break;
                                    }
                                    case slang::ast::RangeSelectionKind::IndexedDown: {
                                        int32_t w = static_cast<int32_t>(*rv);
                                        int32_t start = static_cast<int32_t>(*lv);
                                        int32_t end = elem_range.isLittleEndian() ? (start - w + 1) : (start + w - 1);
                                        int32_t t0 = elem_range.translateIndex(start);
                                        int32_t t1 = elem_range.translateIndex(end);
                                        lo_i = std::min(t0, t1);
                                        hi_i = std::max(t0, t1);
                                        break;
                                    }
                                }
                                const uint32_t sub_off = static_cast<uint32_t>(lo_i) * sub_ew;
                                const uint32_t sub_w   = static_cast<uint32_t>(hi_i - lo_i + 1) * sub_ew;
                                if (rhs.width() != sub_w) {
                                    rhs = rhs.resized(sub_w, assign.right().type->isSigned());
                                }
                                auto sw = std::make_unique<ProcSwitch>();
                                sw->cond = sel;
                                for (int32_t idx = arr_range.lower(); idx <= arr_range.upper(); ++idx) {
                                    int32_t pos = arr_range.translateIndex(idx);
                                    SigSpec elem_lhs = safe_slice(
                                        base, static_cast<int64_t>(pos) * elem_w + sub_off, sub_w);
                                    ProcCase kc;
                                    kc.compare.push_back(SigSpec::constant(static_cast<uint64_t>(idx), sel.width()));
                                    kc.body.push_back(ProcAssign{elem_lhs, rhs});
                                    sw->cases.push_back(std::move(kc));
                                }
                                assigned_targets.push_back(base);
                                out.push_back(std::move(sw));
                                return;
                            }
                        }
                    }
                    // Handle arbitrary-depth dynamic ElementSelect lvalues (e.g. `mem[i] <= x`,
                    // `tag_mem[idx][way] <= tag`, `valid[idx][way] <= 1'b1`, `arr[i][3:0] <= x`)
                    // by peeling ElementSelect/RangeSelect/MemberAccess steps down to a static
                    // base lvalue and emitting nested ProcSwitches for each dynamic index.
                    {
                        struct LvalStep {
                            bool is_dynamic = false;
                            // Static step: bit offset and width within current base.
                            int64_t static_off = 0;
                            uint32_t static_w  = 0;
                            // Dynamic ElementSelect step:
                            const slang::ast::Expression* sel_expr = nullptr;
                            slang::ConstantRange range{};
                            uint32_t elem_w = 1;
                        };
                        std::vector<LvalStep> steps;
                        bool has_dynamic_step = false;
                        bool chain_ok         = true;
                        const slang::ast::Expression* cur = &assign.left();
                        while (cur) {
                            if (cur->kind == slang::ast::ExpressionKind::ElementSelect) {
                                const auto& el = cur->as<slang::ast::ElementSelectExpression>();
                                const auto& vtype = *el.value().type;
                                auto range = vtype.getFixedRange();
                                const auto* etype = vtype.getArrayElementType();
                                const uint32_t elem_w =
                                    etype ? std::max<uint32_t>(1u, type_bit_width(*etype)) : 1u;
                                if (auto idx = try_eval_int(el.selector())) {
                                    int32_t pos = range.translateIndex(static_cast<int32_t>(*idx));
                                    steps.push_back(LvalStep{false, static_cast<int64_t>(pos) * elem_w, elem_w});
                                } else {
                                    has_dynamic_step = true;
                                    steps.push_back(LvalStep{true, 0, 0, &el.selector(), range, elem_w});
                                }
                                cur = &el.value();
                            } else if (cur->kind == slang::ast::ExpressionKind::MemberAccess) {
                                const auto& ma = cur->as<slang::ast::MemberAccessExpression>();
                                if (ma.member.kind == slang::ast::SymbolKind::Field) {
                                    const auto& fld = ma.member.as<slang::ast::FieldSymbol>();
                                    uint32_t fw = cur->type ? type_bit_width(*cur->type) : 1u;
                                    steps.push_back(LvalStep{false, static_cast<int64_t>(fld.bitOffset), fw});
                                    cur = &ma.value();
                                } else {
                                    chain_ok = false;
                                    break;
                                }
                            } else if (cur->kind == slang::ast::ExpressionKind::RangeSelect) {
                                const auto& rs = cur->as<slang::ast::RangeSelectExpression>();
                                const auto& vtype = *rs.value().type;
                                auto range = vtype.getFixedRange();
                                const auto* etype = vtype.getArrayElementType();
                                const uint32_t elem_w =
                                    etype ? std::max<uint32_t>(1u, type_bit_width(*etype)) : 1u;
                                auto lv = try_eval_int(rs.left());
                                auto rv = try_eval_int(rs.right());
                                if (!lv || !rv) {
                                    chain_ok = false;
                                    break;
                                }
                                int32_t lo_i = 0, hi_i = 0;
                                switch (rs.getSelectionKind()) {
                                    case slang::ast::RangeSelectionKind::Simple: {
                                        int32_t t0 = range.translateIndex(static_cast<int32_t>(*lv));
                                        int32_t t1 = range.translateIndex(static_cast<int32_t>(*rv));
                                        lo_i = std::min(t0, t1);
                                        hi_i = std::max(t0, t1);
                                        break;
                                    }
                                    case slang::ast::RangeSelectionKind::IndexedUp: {
                                        int32_t w = static_cast<int32_t>(*rv);
                                        int32_t start = static_cast<int32_t>(*lv);
                                        int32_t end = range.isLittleEndian() ? (start + w - 1) : (start - w + 1);
                                        int32_t t0 = range.translateIndex(start);
                                        int32_t t1 = range.translateIndex(end);
                                        lo_i = std::min(t0, t1);
                                        hi_i = std::max(t0, t1);
                                        break;
                                    }
                                    case slang::ast::RangeSelectionKind::IndexedDown: {
                                        int32_t w = static_cast<int32_t>(*rv);
                                        int32_t start = static_cast<int32_t>(*lv);
                                        int32_t end = range.isLittleEndian() ? (start - w + 1) : (start + w - 1);
                                        int32_t t0 = range.translateIndex(start);
                                        int32_t t1 = range.translateIndex(end);
                                        lo_i = std::min(t0, t1);
                                        hi_i = std::max(t0, t1);
                                        break;
                                    }
                                }
                                uint32_t cnt = static_cast<uint32_t>(hi_i - lo_i + 1);
                                steps.push_back(LvalStep{false, static_cast<int64_t>(lo_i) * elem_w, cnt * elem_w});
                                cur = &rs.value();
                            } else {
                                break;
                            }
                        }

                        if (chain_ok && has_dynamic_step && cur) {
                            std::reverse(steps.begin(), steps.end());
                            SigSpec root_base = lower_lvalue(*cur);
                            const auto* prev_lv = active_lvalue_;
                            active_lvalue_ = &assign.left();
                            SigSpec rhs_val = lower_expr(assign.right());
                            active_lvalue_ = prev_lv;
                            const bool rhs_signed = assign.right().type && assign.right().type->isSigned();

                            // Pre-lower every dynamic selector expression once before branching.
                            std::vector<SigSpec> dyn_sels(steps.size());
                            for (size_t si = 0; si < steps.size(); ++si) {
                                if (steps[si].is_dynamic) {
                                    dyn_sels[si] = lower_expr(*steps[si].sel_expr);
                                }
                            }

                            // If this is a blocking (`=`) assignment to an SSA-tracked combinational
                            // variable (e.g. `req_mat[target_p][ip] = 1'b1;` inside `always_comb`),
                            // update `blocking_env_` directly with conditional Muxes so subsequent
                            // statements in the same block observe the updated dynamic element!
                            bool touches_ssa = false;
                            if (!assign.isNonBlocking() && !ssa_tracked_wires_.empty()) {
                                for (const auto& ch : root_base.chunks()) {
                                    if (ch.is_wire() && ssa_tracked_wires_.contains(*ch.wire)) {
                                        touches_ssa = true;
                                        break;
                                    }
                                }
                            }
                            if (touches_ssa) {
                                auto apply_nested_ssa = [&](size_t si, const SigSpec& cur_base,
                                                            const SigSpec& guard,
                                                            auto& self) -> void {
                                    if (si == steps.size()) {
                                        SigSpec r = (rhs_val.width() == cur_base.width())
                                                        ? rhs_val
                                                        : rhs_val.resized(cur_base.width(), rhs_signed);
                                        if (guard.is_const() && !guard.empty() &&
                                            guard.as_const().bits[0] == Bit::One) {
                                            apply_blocking_assign(cur_base, r, out, assigned_targets);
                                        } else {
                                            auto env_old = blocking_env_;
                                            apply_blocking_assign(cur_base, r, out, assigned_targets);
                                            auto env_new = blocking_env_;
                                            std::unordered_map<WireId, std::vector<SigBit>> merged;
                                            merge_two_envs(env_old, env_new, guard, merged);
                                            blocking_env_ = std::move(merged);
                                        }
                                        return;
                                    }
                                    const auto& st = steps[si];
                                    if (!st.is_dynamic) {
                                        self(si + 1, safe_slice(cur_base, st.static_off, st.static_w),
                                             guard, self);
                                        return;
                                    }
                                    const SigSpec& sel_s = dyn_sels[si];
                                    const bool guard_is_one =
                                        guard.is_const() && !guard.empty() &&
                                        guard.as_const().bits[0] == Bit::One;
                                    for (int32_t idx = st.range.lower(); idx <= st.range.upper(); ++idx) {
                                        int32_t pos = st.range.translateIndex(idx);
                                        SigSpec elem_base = safe_slice(
                                            cur_base, static_cast<int64_t>(pos) * st.elem_w, st.elem_w);
                                        WireId eq_w = mod().add_temp_wire("dyneq", 1);
                                        mod().add_anon_cell(
                                            "eq", CellKind::Eq,
                                            {{"A", sel_s},
                                             {"B", SigSpec::constant(static_cast<uint64_t>(idx), sel_s.width())},
                                             {"Y", mod().wire_sig(eq_w)}});
                                        SigSpec sub_guard = mod().wire_sig(eq_w);
                                        if (!guard_is_one) {
                                            WireId aw = mod().add_temp_wire("dyng", 1);
                                            mod().add_anon_cell(
                                                "and", CellKind::And,
                                                {{"A", guard}, {"B", sub_guard}, {"Y", mod().wire_sig(aw)}});
                                            sub_guard = mod().wire_sig(aw);
                                        }
                                        self(si + 1, elem_base, sub_guard, self);
                                    }
                                };
                                apply_nested_ssa(0, root_base, SigSpec::constant(1, 1), apply_nested_ssa);
                                return;
                            }

                            auto emit_nested = [&](size_t si, const SigSpec& cur_base,
                                                   std::vector<ProcStmt>& dst, auto& self) -> void {
                                if (si == steps.size()) {
                                    SigSpec r = (rhs_val.width() == cur_base.width())
                                                    ? rhs_val
                                                    : rhs_val.resized(cur_base.width(), rhs_signed);
                                    dst.push_back(ProcAssign{cur_base, r});
                                    return;
                                }
                                const auto& st = steps[si];
                                if (!st.is_dynamic) {
                                    self(si + 1, safe_slice(cur_base, st.static_off, st.static_w), dst, self);
                                    return;
                                }
                                auto sw = std::make_unique<ProcSwitch>();
                                sw->cond = dyn_sels[si];
                                for (int32_t idx = st.range.lower(); idx <= st.range.upper(); ++idx) {
                                    int32_t pos = st.range.translateIndex(idx);
                                    SigSpec elem_base =
                                        safe_slice(cur_base, static_cast<int64_t>(pos) * st.elem_w, st.elem_w);
                                    ProcCase kc;
                                    kc.compare.push_back(
                                        SigSpec::constant(static_cast<uint64_t>(idx), sw->cond.width()));
                                    self(si + 1, elem_base, kc.body, self);
                                    sw->cases.push_back(std::move(kc));
                                }
                                dst.push_back(std::move(sw));
                            };

                            emit_nested(0, root_base, out, emit_nested);
                            assigned_targets.push_back(root_base);
                            return;
                        }
                    }
                    SigSpec lhs = lower_lvalue(assign.left());
                    const auto* prev_lv = active_lvalue_;
                    active_lvalue_ = &assign.left();
                    SigSpec rhs = lower_expr(assign.right());
                    active_lvalue_ = prev_lv;
                    if (lhs.width() != rhs.width()) {
                        rhs = rhs.resized(lhs.width(), assign.right().type->isSigned());
                    }
                    if (!assign.isNonBlocking()) {
                        apply_blocking_assign(lhs, rhs, out, assigned_targets);
                    } else {
                        assigned_targets.push_back(lhs);
                        out.push_back(ProcAssign{lhs, rhs});
                    }
                }
                return;
            }
            case slang::ast::StatementKind::Conditional: {
                const auto& cond = stmt.as<slang::ast::ConditionalStatement>();
                auto sw = std::make_unique<ProcSwitch>();
                sw->cond = to_bool_bit(lower_expr(*cond.conditions[0].expr));

                auto saved_lv  = loop_vars_;
                auto saved_env = blocking_env_;
                ProcCase then_case;
                then_case.compare.push_back(SigSpec::constant(1, 1));
                lower_stmt(cond.ifTrue, then_case.body, assigned_targets);
                auto env_then = blocking_env_;
                sw->cases.push_back(std::move(then_case));

                loop_vars_    = saved_lv;
                blocking_env_ = saved_env;
                if (cond.ifFalse) {
                    ProcCase else_case;
                    lower_stmt(*cond.ifFalse, else_case.body, assigned_targets);
                    sw->cases.push_back(std::move(else_case));
                }
                auto env_else = blocking_env_;
                loop_vars_ = saved_lv;
                if (!ssa_tracked_wires_.empty() && (env_then != saved_env || env_else != saved_env)) {
                    blocking_env_.clear();
                    merge_two_envs(env_else, env_then, sw->cond, blocking_env_);
                }
                out.push_back(std::move(sw));
                return;
            }
            case slang::ast::StatementKind::Case: {
                const auto& cs = stmt.as<slang::ast::CaseStatement>();
                auto sw = std::make_unique<ProcSwitch>();
                sw->cond = lower_expr(cs.expr);
                auto saved_lv  = loop_vars_;
                auto saved_env = blocking_env_;
                std::vector<std::unordered_map<WireId, std::vector<SigBit>>> item_envs;
                std::vector<std::vector<SigSpec>> item_cmps;
                bool any_env_changed = false;

                for (const auto& item : cs.items) {
                    loop_vars_    = saved_lv;
                    blocking_env_ = saved_env;
                    ProcCase kase;
                    for (const auto* e : item.expressions) {
                        kase.compare.push_back(lower_expr(*e).resized(sw->cond.width()));
                    }
                    lower_stmt(*item.stmt, kase.body, assigned_targets);
                    if (!ssa_tracked_wires_.empty()) {
                        if (blocking_env_ != saved_env) any_env_changed = true;
                        item_envs.push_back(blocking_env_);
                        item_cmps.push_back(kase.compare);
                    }
                    sw->cases.push_back(std::move(kase));
                }
                auto def_env = saved_env;
                if (cs.defaultCase) {
                    loop_vars_    = saved_lv;
                    blocking_env_ = saved_env;
                    ProcCase def;
                    lower_stmt(*cs.defaultCase, def.body, assigned_targets);
                    if (!ssa_tracked_wires_.empty()) {
                        if (blocking_env_ != saved_env) any_env_changed = true;
                        def_env = blocking_env_;
                    }
                    sw->cases.push_back(std::move(def));
                }
                loop_vars_ = saved_lv;
                if (any_env_changed) {
                    auto acc_env = def_env;
                    for (int idx = static_cast<int>(item_envs.size()) - 1; idx >= 0; --idx) {
                        if (item_envs[idx] == acc_env) continue;
                        SigSpec match_bit = SigSpec::constant(0, 1);
                        for (const auto& cmp : item_cmps[idx]) {
                            WireId ew = mod().add_temp_wire("scmp", 1);
                            mod().add_anon_cell("eq", CellKind::Eq,
                                                {{"A", sw->cond}, {"B", cmp}, {"Y", mod().wire_sig(ew)}});
                            if (match_bit == SigSpec::constant(0, 1)) {
                                match_bit = mod().wire_sig(ew);
                            } else {
                                WireId ow = mod().add_temp_wire("sor", 1);
                                mod().add_anon_cell("or", CellKind::Or,
                                                    {{"A", match_bit},
                                                     {"B", mod().wire_sig(ew)},
                                                     {"Y", mod().wire_sig(ow)}});
                                match_bit = mod().wire_sig(ow);
                            }
                        }
                        std::unordered_map<WireId, std::vector<SigBit>> next_env;
                        merge_two_envs(acc_env, item_envs[idx], match_bit, next_env);
                        acc_env = std::move(next_env);
                    }
                    blocking_env_ = std::move(acc_env);
                } else {
                    blocking_env_ = saved_env;
                }
                out.push_back(std::move(sw));
                return;
            }
            case slang::ast::StatementKind::ForLoop: {
                const auto& fl = stmt.as<slang::ast::ForLoopStatement>();
                // Initialize static loop variables.
                // Only erase loop-scoped `for (int j = ...)` variables after the loop;
                // outer-scoped `integer j; for (j = ...)` variables retain their exit value
                // per IEEE 1800 (used e.g. in clmul.sv: `ClmulResult[i] = S[WIDTH*i+j-1]`).
                std::vector<const slang::ast::Symbol*> loop_scoped_syms;
                for (const auto* init_expr : fl.initializers) {
                    if (init_expr->kind == slang::ast::ExpressionKind::Assignment) {
                        const auto& ae = init_expr->as<slang::ast::AssignmentExpression>();
                        if (ae.left().kind == slang::ast::ExpressionKind::NamedValue) {
                            const auto* sym = &ae.left().as<slang::ast::NamedValueExpression>().symbol;
                            if (auto v = try_eval_int(ae.right())) {
                                loop_vars_[sym] = *v;
                            }
                        }
                    }
                }
                for (const auto* lv : fl.loopVars) {
                    if (lv->getInitializer()) {
                        if (auto v = try_eval_int(*lv->getInitializer())) {
                            loop_vars_[lv] = *v;
                            loop_scoped_syms.push_back(lv);
                        }
                    }
                }

                // Fast-path: balanced O(log2 N) adder tree for conditional-increment / popcount loops
                // (e.g. `popcnt.sv`: `for (int i=0; i<WIDTH; i++) sum = num[i] ? sum + 1 : sum;`).
                // Addition mod 2^W is associative & commutative, so replacing a 64-stage serial ripple
                // chain with a 6-level binary adder tree preserves 100% bit-exact equivalence while
                // cutting delay from ~7.8 ns to < 1 ns and area by ~5x.
                if (!ssa_tracked_wires_.empty()) {
                    auto strip_conv = [](const slang::ast::Expression* e) -> const slang::ast::Expression* {
                        while (e && e->kind == slang::ast::ExpressionKind::Conversion) {
                            e = &e->as<slang::ast::ConversionExpression>().operand();
                        }
                        return e;
                    };
                    auto is_sym_ref = [&](const slang::ast::Expression* e,
                                          const slang::ast::Symbol* target,
                                          bool allow_lvref) -> bool {
                        e = strip_conv(e);
                        if (!e) return false;
                        if (allow_lvref && e->kind == slang::ast::ExpressionKind::LValueReference) {
                            return true;
                        }
                        return e->kind == slang::ast::ExpressionKind::NamedValue &&
                               &e->as<slang::ast::NamedValueExpression>().symbol == target;
                    };
                    auto is_sym_plus_one = [&](const slang::ast::Expression* e,
                                               const slang::ast::Symbol* target,
                                               bool allow_lvref) -> bool {
                        e = strip_conv(e);
                        if (!e || e->kind != slang::ast::ExpressionKind::BinaryOp) return false;
                        const auto& bin = e->as<slang::ast::BinaryExpression>();
                        if (bin.op != slang::ast::BinaryOperator::Add) return false;
                        if (is_sym_ref(&bin.left(), target, allow_lvref)) {
                            auto rv = try_eval_int(bin.right());
                            return rv && *rv == 1;
                        }
                        if (is_sym_ref(&bin.right(), target, allow_lvref)) {
                            auto lv = try_eval_int(bin.left());
                            return lv && *lv == 1;
                        }
                        return false;
                    };
                    struct SymRefFinder : public slang::ast::ASTVisitor<SymRefFinder, false, true> {
                        const slang::ast::Symbol* target = nullptr;
                        bool found = false;
                        void handle(const slang::ast::NamedValueExpression& nv) {
                            if (&nv.symbol == target) found = true;
                        }
                    };

                    const slang::ast::Symbol* acc_sym = nullptr;
                    const slang::ast::Expression* cond_expr = nullptr;
                    bool invert_cond = false;
                    const slang::ast::Statement* body_u = unwrap_block(&fl.body);

                    if (body_u && body_u->kind == slang::ast::StatementKind::ExpressionStatement) {
                        const auto& bes = body_u->as<slang::ast::ExpressionStatement>();
                        if (bes.expr.kind == slang::ast::ExpressionKind::Assignment) {
                            const auto& ae = bes.expr.as<slang::ast::AssignmentExpression>();
                            if (!ae.isNonBlocking() &&
                                ae.left().kind == slang::ast::ExpressionKind::NamedValue) {
                                const auto* sym = &ae.left().as<slang::ast::NamedValueExpression>().symbol;
                                const auto* rhs = strip_conv(&ae.right());
                                if (rhs && rhs->kind == slang::ast::ExpressionKind::ConditionalOp) {
                                    const auto& ce = rhs->as<slang::ast::ConditionalExpression>();
                                    if (ce.conditions.size() == 1 && !ce.conditions[0].pattern) {
                                        if (is_sym_plus_one(&ce.left(), sym, false) &&
                                            is_sym_ref(&ce.right(), sym, false)) {
                                            acc_sym = sym;
                                            cond_expr = ce.conditions[0].expr;
                                            invert_cond = false;
                                        } else if (is_sym_ref(&ce.left(), sym, false) &&
                                                   is_sym_plus_one(&ce.right(), sym, false)) {
                                            acc_sym = sym;
                                            cond_expr = ce.conditions[0].expr;
                                            invert_cond = true;
                                        }
                                    }
                                } else if (rhs && rhs->kind == slang::ast::ExpressionKind::BinaryOp) {
                                    const auto& bin = rhs->as<slang::ast::BinaryExpression>();
                                    if (bin.op == slang::ast::BinaryOperator::Add) {
                                        const slang::ast::Expression* other = nullptr;
                                        if (is_sym_ref(&bin.left(), sym, true)) {
                                            other = strip_conv(&bin.right());
                                        } else if (is_sym_ref(&bin.right(), sym, true)) {
                                            other = strip_conv(&bin.left());
                                        }
                                        if (other && other->type && type_bit_width(*other->type) == 1) {
                                            acc_sym = sym;
                                            cond_expr = other;
                                            invert_cond = false;
                                        }
                                    }
                                }
                            }
                        }
                    } else if (body_u && body_u->kind == slang::ast::StatementKind::Conditional) {
                        const auto& cs = body_u->as<slang::ast::ConditionalStatement>();
                        if (!cs.ifFalse && cs.conditions.size() == 1 && !cs.conditions[0].pattern) {
                            const slang::ast::Statement* tu = unwrap_block(&cs.ifTrue);
                            if (tu && tu->kind == slang::ast::StatementKind::ExpressionStatement) {
                                const auto& bes = tu->as<slang::ast::ExpressionStatement>();
                                if (bes.expr.kind == slang::ast::ExpressionKind::Assignment) {
                                    const auto& ae = bes.expr.as<slang::ast::AssignmentExpression>();
                                    if (!ae.isNonBlocking() &&
                                        ae.left().kind == slang::ast::ExpressionKind::NamedValue) {
                                        const auto* sym =
                                            &ae.left().as<slang::ast::NamedValueExpression>().symbol;
                                        if (is_sym_plus_one(&ae.right(), sym, true)) {
                                            acc_sym = sym;
                                            cond_expr = cs.conditions[0].expr;
                                            invert_cond = false;
                                        }
                                    }
                                }
                            }
                        }
                    }

                    if (acc_sym && cond_expr) {
                        auto wit = sym_to_wire_.find(acc_sym);
                        SymRefFinder finder;
                        finder.target = acc_sym;
                        cond_expr->visit(finder);
                        if (wit != sym_to_wire_.end() && ssa_tracked_wires_.contains(wit->second) &&
                            !finder.found) {
                            // Trial-unroll the loop variable sequence to ensure >= 4 clean iterations.
                            auto saved_lv = loop_vars_;
                            std::vector<SigSpec> count_bits;
                            constexpr int kMaxPopUnroll = 1024;
                            int iter = 0;
                            bool ok = true;
                            while (iter++ < kMaxPopUnroll) {
                                if (fl.stopExpr) {
                                    auto cond_val = try_eval_int(*fl.stopExpr);
                                    if (!cond_val || *cond_val == 0) break;
                                }
                                SigSpec cb = to_bool_bit(lower_expr(*cond_expr));
                                if (invert_cond) {
                                    WireId nw = mod().add_temp_wire("pnot", 1);
                                    mod().add_anon_cell("not", CellKind::Not,
                                                        {{"A", cb}, {"Y", mod().wire_sig(nw)}});
                                    cb = mod().wire_sig(nw);
                                }
                                count_bits.push_back(cb);
                                for (const auto* st : fl.steps) {
                                    if (!exec_loop_step(*st)) { ok = false; break; }
                                }
                                if (!ok) break;
                            }
                            if (ok && count_bits.size() >= 4) {
                                const WireId vwid = wit->second;
                                const uint32_t vw = mod().wires[vwid].width;
                                std::vector<std::pair<SigSpec, uint32_t>> cur;
                                cur.reserve(count_bits.size());
                                for (const auto& cb : count_bits) cur.emplace_back(cb, 1u);

                                // Build balanced O(log2 N) binary adder tree with exact minimal widths.
                                while (cur.size() > 1) {
                                    std::vector<std::pair<SigSpec, uint32_t>> next;
                                    next.reserve((cur.size() + 1) / 2);
                                    for (size_t k = 0; k < cur.size(); k += 2) {
                                        if (k + 1 == cur.size()) {
                                            next.push_back(std::move(cur[k]));
                                            continue;
                                        }
                                        const uint32_t smax = cur[k].second + cur[k + 1].second;
                                        uint32_t sw = 1;
                                        while ((1ULL << sw) <= smax && sw < vw) ++sw;
                                        WireId aw = mod().add_temp_wire("popadd", sw);
                                        mod().add_anon_cell(
                                            "add", CellKind::Add,
                                            {{"A", cur[k].first.resized(sw, false)},
                                             {"B", cur[k + 1].first.resized(sw, false)},
                                             {"Y", mod().wire_sig(aw)}});
                                        next.emplace_back(mod().wire_sig(aw), smax);
                                    }
                                    cur = std::move(next);
                                }

                                SigSpec tree_sum = cur[0].first.resized(vw, false);
                                auto& env_bits = blocking_env_[vwid];
                                if (env_bits.empty()) env_bits = mod().wire_sig(vwid).to_bits();
                                bool init_zero = true;
                                for (const auto& b : env_bits) {
                                    if (!b.is_const() || b.constant != Bit::Zero) {
                                        init_zero = false;
                                        break;
                                    }
                                }
                                SigSpec final_sig = tree_sum;
                                if (!init_zero) {
                                    WireId fw = mod().add_temp_wire("popfin", vw);
                                    mod().add_anon_cell(
                                        "add", CellKind::Add,
                                        {{"A", SigSpec::from_bits(env_bits)},
                                         {"B", tree_sum},
                                         {"Y", mod().wire_sig(fw)}});
                                    final_sig = mod().wire_sig(fw);
                                }
                                env_bits = final_sig.to_bits();
                                for (const auto* sym : loop_scoped_syms) loop_vars_.erase(sym);
                                return;
                            }
                            loop_vars_ = std::move(saved_lv);
                        }
                    }
                }

                constexpr int kMaxUnroll = 1024;
                int iter = 0;
                while (iter++ < kMaxUnroll) {
                    if (fl.stopExpr) {
                        auto cond_val = try_eval_int(*fl.stopExpr);
                        if (!cond_val || *cond_val == 0) break;
                    }
                    lower_stmt(fl.body, out, assigned_targets);
                    bool stepped = true;
                    for (const auto* st : fl.steps) {
                        if (!exec_loop_step(*st)) { stepped = false; break; }
                    }
                    if (!stepped) break;
                }
                for (const auto* sym : loop_scoped_syms) loop_vars_.erase(sym);
                return;
            }
            case slang::ast::StatementKind::WhileLoop: {
                const auto& wl = stmt.as<slang::ast::WhileLoopStatement>();
                auto saved_loop_vars = loop_vars_;
                constexpr int kMaxWhileUnroll = 256;

                // Fast-path: counter-search `while` loop (e.g. leading-zero counter `lzc.sv`:
                // `while ((i < WIDTH) && (!num[WIDTH-1-i])) i = i + 1;`).
                // Lowering as a balanced O(log2 N) divide-and-conquer priority tree slashes
                // 163 serial mux levels down to 8 levels!
                const slang::ast::Statement* body_u = unwrap_block(&wl.body);
                if (body_u && body_u->kind == slang::ast::StatementKind::ExpressionStatement) {
                    const auto& bes = body_u->as<slang::ast::ExpressionStatement>();
                    if (bes.expr.kind == slang::ast::ExpressionKind::Assignment) {
                        const auto& bae = bes.expr.as<slang::ast::AssignmentExpression>();
                        if (!bae.isNonBlocking() &&
                            bae.left().kind == slang::ast::ExpressionKind::NamedValue) {
                            const auto* lsym = &bae.left().as<slang::ast::NamedValueExpression>().symbol;
                            if (loop_vars_.contains(lsym) && sym_to_wire_.contains(lsym)) {
                                auto trial_vars = loop_vars_;
                                std::vector<SigSpec> stops;
                                std::vector<int64_t> vals;
                                bool ok = true;
                                int64_t fallthrough_val = loop_vars_[lsym];

                                for (int depth = 0; depth < kMaxWhileUnroll; ++depth) {
                                    if (auto cv = try_eval_int(wl.cond)) {
                                        if (*cv == 0) {
                                            fallthrough_val = loop_vars_[lsym];
                                            break;
                                        }
                                        // Unconditionally true step: advance without runtime guard.
                                        auto nv = try_eval_int(bae.right());
                                        if (!nv) { ok = false; break; }
                                        loop_vars_[lsym] = *nv;
                                        fallthrough_val  = *nv;
                                        continue;
                                    }

                                    const slang::ast::Expression* rt_cond = &wl.cond;
                                    if (wl.cond.kind == slang::ast::ExpressionKind::BinaryOp) {
                                        const auto& bin = wl.cond.as<slang::ast::BinaryExpression>();
                                        if (bin.op == slang::ast::BinaryOperator::LogicalAnd) {
                                            if (auto lv = try_eval_int(bin.left())) {
                                                if (*lv == 0) {
                                                    fallthrough_val = loop_vars_[lsym];
                                                    break;
                                                }
                                                rt_cond = &bin.right();
                                            } else if (auto rv = try_eval_int(bin.right())) {
                                                if (*rv == 0) {
                                                    fallthrough_val = loop_vars_[lsym];
                                                    break;
                                                }
                                                rt_cond = &bin.left();
                                            }
                                        }
                                    }

                                    // Loop stops when rt_cond == 0 (i.e. stop_bit == !rt_cond).
                                    SigSpec stop_bit;
                                    if (rt_cond->kind == slang::ast::ExpressionKind::UnaryOp) {
                                        const auto& uo = rt_cond->as<slang::ast::UnaryExpression>();
                                        if (uo.op == slang::ast::UnaryOperator::LogicalNot ||
                                            (uo.op == slang::ast::UnaryOperator::BitwiseNot &&
                                             uo.operand().type && type_bit_width(*uo.operand().type) == 1)) {
                                            stop_bit = to_bool_bit(lower_expr(uo.operand()));
                                        }
                                    }
                                    if (stop_bit.empty()) {
                                        SigSpec cbit = to_bool_bit(lower_expr(*rt_cond));
                                        WireId nw = mod().add_temp_wire("wstop", 1);
                                        mod().add_anon_cell("not", CellKind::Not,
                                                            {{"A", cbit}, {"Y", mod().wire_sig(nw)}});
                                        stop_bit = mod().wire_sig(nw);
                                    }

                                    auto nv = try_eval_int(bae.right());
                                    if (!nv) { ok = false; break; }
                                    stops.push_back(stop_bit);
                                    vals.push_back(loop_vars_[lsym]);
                                    loop_vars_[lsym] = *nv;
                                    fallthrough_val  = *nv;
                                }

                                if (ok && !stops.empty()) {
                                    const WireId lwid = sym_to_wire_.at(lsym);
                                    const uint32_t full_w = mod().wires[lwid].width;
                                    // Compute compact bit-width needed for all non-negative candidate values.
                                    bool all_nonneg = (fallthrough_val >= 0);
                                    int64_t max_v = fallthrough_val;
                                    for (int64_t v : vals) {
                                        if (v < 0) all_nonneg = false;
                                        if (v > max_v) max_v = v;
                                    }
                                    uint32_t val_w = full_w;
                                    if (all_nonneg) {
                                        uint32_t bits = 1;
                                        uint64_t umax = static_cast<uint64_t>(max_v);
                                        while ((1ULL << bits) <= umax && bits < full_w) ++bits;
                                        val_w = bits;
                                    }

                                    auto build_prio = [&](size_t lo, size_t hi,
                                                          auto& self) -> std::pair<SigSpec, SigSpec> {
                                        if (lo == hi) {
                                            return {stops[lo],
                                                    SigSpec::constant(static_cast<uint64_t>(vals[lo]), val_w)};
                                        }
                                        size_t mid = lo + (hi - lo) / 2;
                                        auto [lh, lv] = self(lo, mid, self);
                                        auto [rh, rv] = self(mid + 1, hi, self);
                                        WireId hw = mod().add_temp_wire("phit", 1);
                                        mod().add_anon_cell("or", CellKind::Or,
                                                            {{"A", lh}, {"B", rh}, {"Y", mod().wire_sig(hw)}});
                                        WireId vw = mod().add_temp_wire("pval", val_w);
                                        mod().add_anon_cell("mux", CellKind::Mux,
                                                            {{"A", rv}, {"B", lv}, {"S", lh},
                                                             {"Y", mod().wire_sig(vw)}});
                                        return {mod().wire_sig(hw), mod().wire_sig(vw)};
                                    };

                                    auto [root_hit, root_val] = build_prio(0, stops.size() - 1, build_prio);
                                    WireId fw = mod().add_temp_wire("pfin", val_w);
                                    mod().add_anon_cell(
                                        "mux", CellKind::Mux,
                                        {{"A", SigSpec::constant(static_cast<uint64_t>(fallthrough_val), val_w)},
                                         {"B", root_val},
                                         {"S", root_hit},
                                         {"Y", mod().wire_sig(fw)}});

                                    SigSpec lhs = mod().wire_sig(lwid);
                                    SigSpec rhs = mod().wire_sig(fw).resized(full_w, !all_nonneg);
                                    apply_blocking_assign(lhs, rhs, out, assigned_targets);
                                    loop_vars_.erase(lsym);
                                    return;
                                }
                                loop_vars_ = trial_vars;
                            }
                        }
                    }
                }

                std::function<void(int, std::vector<ProcStmt>&)> unroll_while =
                    [&](int depth, std::vector<ProcStmt>& dst) {
                        if (depth >= kMaxWhileUnroll) return;
                        if (auto cv = try_eval_int(wl.cond)) {
                            if (*cv == 0) return;
                            lower_stmt(wl.body, dst, assigned_targets);
                            unroll_while(depth + 1, dst);
                            return;
                        }
                        const slang::ast::Expression* rt_cond = &wl.cond;
                        if (wl.cond.kind == slang::ast::ExpressionKind::BinaryOp) {
                            const auto& bin = wl.cond.as<slang::ast::BinaryExpression>();
                            if (bin.op == slang::ast::BinaryOperator::LogicalAnd) {
                                if (auto lv = try_eval_int(bin.left())) {
                                    if (*lv == 0) return;
                                    rt_cond = &bin.right();
                                } else if (auto rv = try_eval_int(bin.right())) {
                                    if (*rv == 0) return;
                                    rt_cond = &bin.left();
                                }
                            }
                        }
                        SigSpec cbit = to_bool_bit(lower_expr(*rt_cond));
                        auto sw = std::make_unique<ProcSwitch>();
                        sw->cond = cbit;
                        ProcCase tc;
                        tc.compare.push_back(SigSpec::constant(1, 1));
                        lower_stmt(wl.body, tc.body, assigned_targets);
                        unroll_while(depth + 1, tc.body);
                        sw->cases.push_back(std::move(tc));
                        dst.push_back(std::move(sw));
                    };
                unroll_while(0, out);
                for (auto it = loop_vars_.begin(); it != loop_vars_.end();) {
                    auto sit = saved_loop_vars.find(it->first);
                    if (sit == saved_loop_vars.end() || sit->second != it->second) {
                        it = loop_vars_.erase(it);
                    } else {
                        ++it;
                    }
                }
                return;
            }
            default:
                res_.warnings.push_back(std::string("slang: unsupported statement kind: ") +
                                        std::string(slang::ast::toString(stmt.kind)));
                return;
        }
    }

    /// Helper: unwrap single-statement begin/end blocks.
    static const slang::ast::Statement* unwrap_block(const slang::ast::Statement* s) {
        while (s && s->kind == slang::ast::StatementKind::Block) {
            s = &s->as<slang::ast::BlockStatement>().body;
        }
        return s;
    }

    /// Extract reset assignments from an async-reset `if` branch (`rst` or `!rst_n`).
    void collect_const_assigns(const slang::ast::Statement& stmt,
                               std::vector<ProcAssign>& out,
                               std::vector<SigSpec>& targets) {
        switch (stmt.kind) {
            case slang::ast::StatementKind::Block:
                collect_const_assigns(stmt.as<slang::ast::BlockStatement>().body, out, targets);
                return;
            case slang::ast::StatementKind::List:
                for (const auto* s : stmt.as<slang::ast::StatementList>().list) {
                    collect_const_assigns(*s, out, targets);
                }
                return;
            case slang::ast::StatementKind::ExpressionStatement: {
                const auto& es = stmt.as<slang::ast::ExpressionStatement>();
                if (es.expr.kind == slang::ast::ExpressionKind::Assignment) {
                    const auto& ae = es.expr.as<slang::ast::AssignmentExpression>();
                    SigSpec lhs = lower_lvalue(ae.left());
                    SigSpec rhs = lower_expr(ae.right());
                    if (lhs.width() != rhs.width()) {
                        rhs = rhs.resized(lhs.width(), ae.right().type->isSigned());
                    }
                    targets.push_back(lhs);
                    out.push_back(ProcAssign{lhs, rhs});
                }
                return;
            }
            case slang::ast::StatementKind::ForLoop: {
                const auto& fl = stmt.as<slang::ast::ForLoopStatement>();
                std::vector<const slang::ast::Symbol*> loop_scoped_syms;
                for (const auto* init_expr : fl.initializers) {
                    if (init_expr->kind == slang::ast::ExpressionKind::Assignment) {
                        const auto& ae = init_expr->as<slang::ast::AssignmentExpression>();
                        if (ae.left().kind == slang::ast::ExpressionKind::NamedValue) {
                            const auto* sym = &ae.left().as<slang::ast::NamedValueExpression>().symbol;
                            if (auto v = try_eval_int(ae.right())) {
                                loop_vars_[sym] = *v;
                            }
                        }
                    }
                }
                for (const auto* lv : fl.loopVars) {
                    if (lv->getInitializer()) {
                        if (auto v = try_eval_int(*lv->getInitializer())) {
                            loop_vars_[lv] = *v;
                            loop_scoped_syms.push_back(lv);
                        }
                    }
                }
                // Cap static async-reset loop unrolling at 1024 iterations (matches lower_stmt's
                // kMaxUnroll so malformed unbounded loops cannot hang elaboration).
                constexpr int kMaxResetUnroll = 1024;
                int iter = 0;
                while (iter++ < kMaxResetUnroll) {
                    if (fl.stopExpr) {
                        auto cond_val = try_eval_int(*fl.stopExpr);
                        if (!cond_val || *cond_val == 0) break;
                    }
                    collect_const_assigns(fl.body, out, targets);
                    bool stepped = true;
                    for (const auto* st : fl.steps) {
                        if (!exec_loop_step(*st)) { stepped = false; break; }
                    }
                    if (!stepped) break;
                }
                for (const auto* sym : loop_scoped_syms) loop_vars_.erase(sym);
                return;
            }
            default:
                return;
        }
    }

    void lower_procedural_block(const slang::ast::ProceduralBlockSymbol& pb) {
        loop_vars_.clear();
        ssa_tracked_syms_.clear();
        ssa_tracked_wires_.clear();
        blocking_env_.clear();
        Process proc;
        proc.name = "$proc_" + std::to_string(proc_idx_++);

        const slang::ast::Statement* body_stmt = &pb.getBody();
        std::vector<std::pair<SyncKind, SigSpec>> edges;

        if (body_stmt->kind == slang::ast::StatementKind::Timed) {
            const auto& timed = body_stmt->as<slang::ast::TimedStatement>();
            auto collect_event = [&](const slang::ast::TimingControl& tc, auto& self) -> void {
                if (tc.kind == slang::ast::TimingControlKind::SignalEvent) {
                    const auto& ev = tc.as<slang::ast::SignalEventControl>();
                    SyncKind sk = SyncKind::Always;
                    if (ev.edge == slang::ast::EdgeKind::PosEdge) sk = SyncKind::Posedge;
                    else if (ev.edge == slang::ast::EdgeKind::NegEdge) sk = SyncKind::Negedge;
                    if (sk != SyncKind::Always) {
                        edges.emplace_back(sk, lower_expr(ev.expr));
                    }
                } else if (tc.kind == slang::ast::TimingControlKind::EventList) {
                    const auto& el = tc.as<slang::ast::EventListControl>();
                    for (const auto* e : el.events) self(*e, self);
                }
            };
            collect_event(timed.timing, collect_event);
            body_stmt = &timed.stmt;
        }

        // For combinational blocks (`always_comb` / `always @(*)`), enable SSA forwarding for
        // variables that are both written by blocking `=` and read inside the same block
        // (e.g. `popcnt.sv` accumulator, `zbkx.sv` loop temp, `clmul.sv` partial chain).
        if (edges.empty()) {
            SsaScanVisitor scan;
            body_stmt->visit(scan);
            for (const auto* sym : scan.written_blocking) {
                if (scan.read_syms.contains(sym) && !scan.nonblocking_lhs.contains(sym)) {
                    ssa_tracked_syms_.insert(sym);
                    if (auto wit = sym_to_wire_.find(sym); wit != sym_to_wire_.end()) {
                        ssa_tracked_wires_.insert(wit->second);
                    }
                }
            }
        }

        std::vector<SigSpec> targets;
        std::optional<ProcSync> arst_sync;

        // Async reset pattern: `always_ff @(posedge clk or negedge rst_n) if (!rst_n) ... else ...`
        if (edges.size() == 2) {
            const slang::ast::Statement* inner = unwrap_block(body_stmt);
            if (inner && inner->kind == slang::ast::StatementKind::Conditional) {
                const auto& cond = inner->as<slang::ast::ConditionalStatement>();
                ProcSync rs;
                rs.kind   = edges[1].first;
                rs.signal = edges[1].second;
                collect_const_assigns(cond.ifTrue, rs.actions, targets);
                if (!rs.actions.empty()) {
                    arst_sync = std::move(rs);
                    if (cond.ifFalse) {
                        lower_stmt(*cond.ifFalse, proc.root_body, targets);
                    }
                } else {
                    lower_stmt(*body_stmt, proc.root_body, targets);
                }
            } else {
                lower_stmt(*body_stmt, proc.root_body, targets);
            }
        } else {
            lower_stmt(*body_stmt, proc.root_body, targets);
        }

        // Flush final SSA values of tracked blocking variables once into proc.root_body.
        if (!blocking_env_.empty()) {
            std::vector<WireId> env_wids;
            env_wids.reserve(blocking_env_.size());
            for (const auto& [wid, _] : blocking_env_) env_wids.push_back(wid);
            std::sort(env_wids.begin(), env_wids.end());
            for (WireId wid : env_wids) {
                SigSpec lhs = mod().wire_sig(wid);
                SigSpec rhs = SigSpec::from_bits(blocking_env_.at(wid));
                targets.push_back(lhs);
                proc.root_body.push_back(ProcAssign{lhs, rhs});
            }
            blocking_env_.clear();
        }
        ssa_tracked_syms_.clear();
        ssa_tracked_wires_.clear();

        // Deduplicate assigned target wires.
        std::vector<WireId> unique_wires;
        for (const auto& t : targets) {
            for (const auto& ch : t.chunks()) {
                if (ch.is_wire() &&
                    std::find(unique_wires.begin(), unique_wires.end(), *ch.wire) == unique_wires.end()) {
                    unique_wires.push_back(*ch.wire);
                }
            }
        }

        if (edges.empty()) {
            ProcSync sync;
            sync.kind = SyncKind::Always;
            for (WireId wid : unique_wires) {
                sync.actions.push_back(ProcAssign{mod().wire_sig(wid), mod().wire_sig(wid)});
            }
            proc.syncs.push_back(std::move(sync));
        } else {
            ProcSync clk_sync;
            clk_sync.kind   = edges[0].first;
            clk_sync.signal = edges[0].second;
            for (WireId wid : unique_wires) {
                clk_sync.actions.push_back(ProcAssign{mod().wire_sig(wid), mod().wire_sig(wid)});
            }
            proc.syncs.push_back(std::move(clk_sync));
            if (arst_sync.has_value()) {
                proc.syncs.push_back(std::move(*arst_sync));
            }
        }

        mod().add_process(std::move(proc));
    }

    /// Inline a combinational user-defined Verilog/SystemVerilog `function` call
    /// directly into combinational NeoIR gates via pure SSA evaluation.
    SigSpec lower_function_call(const slang::ast::CallExpression& call,
                                const slang::ast::SubroutineSymbol& sub,
                                uint32_t result_w) {
        if (func_call_depth_ >= 32) {
            res_.warnings.push_back("slang: max function inline depth exceeded: " +
                                    std::string(sub.name));
            return SigSpec::constant(0, result_w);
        }

        // 1. Evaluate actual arguments in the CALLER's environment first.
        const auto formals = sub.getArguments();
        const auto actuals = call.arguments();
        std::vector<SigSpec> arg_vals;
        arg_vals.reserve(actuals.size());
        for (const auto* arg_expr : actuals) {
            arg_vals.push_back(lower_expr(*arg_expr));
        }

        // 2. Save caller SSA/loop/function state and start a fresh callee frame.
        auto saved_ssa_syms     = std::move(ssa_tracked_syms_);
        auto saved_ssa_wires    = std::move(ssa_tracked_wires_);
        auto saved_blocking_env = std::move(blocking_env_);
        auto saved_loop_vars    = std::move(loop_vars_);
        auto saved_ret_wire     = active_return_wire_;
        auto saved_ret_flag     = active_returned_flag_;
        bool saved_in_fn        = in_function_call_;
        const size_t saved_syms_mark = fn_saved_syms_.size();

        ssa_tracked_syms_.clear();
        ssa_tracked_wires_.clear();
        blocking_env_.clear();
        loop_vars_.clear();
        in_function_call_ = true;
        ++func_call_depth_;

        std::unordered_set<const slang::ast::Symbol*> bound_here;
        auto bind_local = [&](const slang::ast::Symbol* sym,
                              uint32_t w,
                              bool is_signed,
                              std::vector<SigBit> init_bits) -> WireId {
            auto prev_it = sym_to_wire_.find(sym);
            fn_saved_syms_.emplace_back(
                sym,
                prev_it != sym_to_wire_.end() ? std::optional<WireId>(prev_it->second)
                                              : std::nullopt);
            const uint32_t safe_w = std::max<uint32_t>(1u, w);
            std::string wname = "fn_" + std::string(sym->name) + "_" +
                                std::to_string(mod().wires.size());
            WireId wid = mod().add_wire(std::move(wname), safe_w, PortDir::None, is_signed);
            sym_to_wire_[sym] = wid;
            ssa_tracked_syms_.insert(sym);
            ssa_tracked_wires_.insert(wid);
            if (init_bits.size() != safe_w) {
                init_bits.resize(safe_w, SigBit::from_const(Bit::Zero));
            }
            blocking_env_[wid] = std::move(init_bits);
            bound_here.insert(sym);
            return wid;
        };

        // 3. Bind formal arguments.
        for (size_t i = 0; i < formals.size(); ++i) {
            const auto* farg = formals[i];
            const uint32_t fw = std::max<uint32_t>(1u, type_bit_width(farg->getType()));
            const bool fsigned = farg->getType().isSigned();
            SigSpec aval = (i < arg_vals.size())
                               ? arg_vals[i].resized(fw, fsigned)
                               : SigSpec::constant(0, fw);
            bind_local(farg, fw, fsigned, aval.to_bits());
        }

        // 4. Bind function-scope variables (local regs/integers and returnValVar).
        for (const auto& m : sub.members()) {
            if (m.kind != slang::ast::SymbolKind::Variable) continue;
            if (bound_here.contains(&m)) continue;
            const auto& vs = m.as<slang::ast::VariableSymbol>();
            const uint32_t vw = std::max<uint32_t>(1u, type_bit_width(vs.getType()));
            std::vector<SigBit> init_bits(vw, SigBit::from_const(Bit::Zero));
            if (vs.getInitializer()) {
                init_bits = lower_expr(*vs.getInitializer())
                                .resized(vw, vs.getType().isSigned())
                                .to_bits();
            }
            bind_local(&vs, vw, vs.getType().isSigned(), std::move(init_bits));
        }

        WireId ret_wid = kInvalidId;
        if (sub.returnValVar) {
            if (bound_here.contains(sub.returnValVar)) {
                ret_wid = sym_to_wire_.at(sub.returnValVar);
            } else {
                const uint32_t rw =
                    std::max<uint32_t>(1u, type_bit_width(sub.returnValVar->getType()));
                ret_wid = bind_local(sub.returnValVar, rw, sub.returnValVar->getType().isSigned(),
                                     std::vector<SigBit>(rw, SigBit::from_const(Bit::Zero)));
            }
        } else {
            ret_wid = mod().add_temp_wire("fn_ret", result_w);
            ssa_tracked_wires_.insert(ret_wid);
            blocking_env_[ret_wid] = std::vector<SigBit>(result_w, SigBit::from_const(Bit::Zero));
        }
        active_return_wire_ = ret_wid;

        WireId ret_flag = mod().add_temp_wire("fn_rflag", 1);
        ssa_tracked_wires_.insert(ret_flag);
        blocking_env_[ret_flag] = {SigBit::from_const(Bit::Zero)};
        active_returned_flag_ = ret_flag;

        // 5. Lower the function body directly into combinational gates via SSA.
        std::vector<ProcStmt> dummy_stmts;
        std::vector<SigSpec> dummy_targets;
        lower_stmt(sub.getBody(), dummy_stmts, dummy_targets);

        SigSpec ret_val = SigSpec::from_bits(blocking_env_.at(ret_wid))
                              .resized(result_w, sub.getReturnType().isSigned());

        // 6. Restore caller state in reverse binding order.
        while (fn_saved_syms_.size() > saved_syms_mark) {
            auto [sym, prev_wid] = fn_saved_syms_.back();
            fn_saved_syms_.pop_back();
            if (prev_wid.has_value()) {
                sym_to_wire_[sym] = *prev_wid;
            } else {
                sym_to_wire_.erase(sym);
            }
        }
        ssa_tracked_syms_     = std::move(saved_ssa_syms);
        ssa_tracked_wires_    = std::move(saved_ssa_wires);
        blocking_env_         = std::move(saved_blocking_env);
        loop_vars_            = std::move(saved_loop_vars);
        active_return_wire_   = saved_ret_wire;
        active_returned_flag_ = saved_ret_flag;
        in_function_call_     = saved_in_fn;
        --func_call_depth_;

        return ret_val;
    }

    DesignLowerer& parent_;
    ModuleId mod_id_;
    FrontendResult& res_;
    const slang::ast::InstanceBodySymbol* body_ = nullptr;
    const slang::ast::Expression* active_lvalue_ = nullptr;
    std::unordered_map<const slang::ast::Symbol*, WireId> sym_to_wire_;
    std::unordered_map<const slang::ast::Symbol*, int64_t> loop_vars_;
    std::unordered_set<const slang::ast::Symbol*> ssa_tracked_syms_;
    std::unordered_set<WireId> ssa_tracked_wires_;
    std::unordered_map<WireId, std::vector<SigBit>> blocking_env_;
    std::vector<std::pair<const slang::ast::Symbol*, std::optional<WireId>>> fn_saved_syms_;
    std::optional<WireId> active_return_wire_;
    std::optional<WireId> active_returned_flag_;
    bool in_function_call_ = false;
    uint32_t func_call_depth_ = 0;
    uint32_t proc_idx_ = 0;
};

ModuleId DesignLowerer::lower_body(const slang::ast::InstanceBodySymbol& body,
                                   const std::string& preferred_name) {
    if (auto it = body_to_mod_.find(&body); it != body_to_mod_.end()) {
        return it->second;
    }
    std::string mname = preferred_name;
    while (res_.design.find_module(mname) != nullptr) {
        mname = preferred_name + "_" + std::to_string(unique_mod_suffix_++);
    }
    Module& m = res_.design.add_module(std::move(mname));
    m.rtl_def_name = preferred_name;
    ModuleId mid = m.id;
    body_to_mod_.emplace(&body, mid);

    ModuleLowerer ml(*this, mid, res_);
    ml.lower_instance(body);
    return mid;
}

} // namespace

FrontendResult SlangFrontend::load(const FrontendOptions& opts) {
    FrontendResult res;
    if (opts.files.empty()) {
        res.ok = false;
        res.errors.push_back("no input SystemVerilog files specified");
        return res;
    }

    slang::SourceManager sm;
    for (const auto& inc : opts.include_dirs) {
        sm.addUserDirectories(inc);
    }

    slang::Bag bag;
    slang::ast::CompilationOptions comp_opts;
    comp_opts.flags |= slang::ast::CompilationFlags::IgnoreUnknownModules;
    comp_opts.defaultTimeScale = slang::TimeScale::fromString("1ns/1ps");
    if (!opts.top_module.empty()) {
        comp_opts.topModules.emplace(opts.top_module);
    }
    bag.set(comp_opts);

    slang::parsing::LexerOptions lex_opts;
    lex_opts.commentHandlers["synopsys"]["translate_off"]  = {slang::parsing::CommentHandler::TranslateOff, "translate_on"};
    lex_opts.commentHandlers["synthesis"]["translate_off"] = {slang::parsing::CommentHandler::TranslateOff, "translate_on"};
    lex_opts.commentHandlers["pragma"]["translate_off"]    = {slang::parsing::CommentHandler::TranslateOff, "translate_on"};
    lex_opts.commentHandlers["cadence"]["translate_off"]   = {slang::parsing::CommentHandler::TranslateOff, "translate_on"};
    bag.set(lex_opts);

    slang::parsing::PreprocessorOptions pp_opts;
    pp_opts.predefines.push_back("SYNTHESIS=1");
    for (const auto& def : opts.defines) {
        if (!def.empty()) pp_opts.predefines.push_back(def);
    }
    bag.set(pp_opts);

    slang::ast::Compilation compilation(bag);
    for (const auto& file : opts.files) {
        auto tree_or_err = slang::syntax::SyntaxTree::fromFile(file, sm, bag);
        if (!tree_or_err) {
            res.ok = false;
            res.errors.push_back("failed to read file: " + file);
            return res;
        }
        compilation.addSyntaxTree(tree_or_err.value());
    }

    auto diags = compilation.getAllDiagnostics();
    slang::DiagnosticEngine engine(sm);
    auto client = std::make_shared<slang::TextDiagnosticClient>();
    engine.addClient(client);
    for (const auto& d : diags) {
        engine.issue(d);
    }
    if (engine.getNumErrors() > 0) {
        res.ok = false;
        res.errors.push_back(client->getString());
        return res;
    }

    DesignLowerer dl(res);
    const auto& root = compilation.getRoot();
    for (const auto* top_inst : root.topInstances) {
        ModuleId mid = dl.lower_body(top_inst->body, std::string(top_inst->name));
        if (!res.design.top_module.has_value()) {
            res.design.top_module = mid;
        }
    }

    return res;
}

#endif

} // namespace neo::frontend
