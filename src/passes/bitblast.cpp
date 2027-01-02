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

#include "neo/passes/bitblast.hpp"
#include "neo/dw/arith_ip.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace neo::passes {

namespace {

using namespace neo::ir;

class GateBuilder {
public:
    explicit GateBuilder(Module& mod) : mod_(mod) {}

    SigBit g_not(SigBit a) {
        if (a.is_const()) {
            Bit v = a.constant;
            return SigBit::from_const(v == Bit::Zero ? Bit::One : (v == Bit::One ? Bit::Zero : Bit::X));
        }
        WireId y = mod_.add_temp_wire("not", 1);
        mod_.add_anon_cell("not", CellKind::GNot, {{"A", SigSpec(a)}, {"Y", mod_.wire_sig(y)}});
        return SigBit::from_wire(y, 0);
    }

    SigBit g_and(SigBit a, SigBit b) {
        if (a.is_const()) {
            if (a.constant == Bit::Zero) return SigBit::from_const(Bit::Zero);
            if (a.constant == Bit::One) return b;
        }
        if (b.is_const()) {
            if (b.constant == Bit::Zero) return SigBit::from_const(Bit::Zero);
            if (b.constant == Bit::One) return a;
        }
        if (a == b) return a;
        WireId y = mod_.add_temp_wire("and", 1);
        mod_.add_anon_cell("and", CellKind::GAnd,
                           {{"A", SigSpec(a)}, {"B", SigSpec(b)}, {"Y", mod_.wire_sig(y)}});
        return SigBit::from_wire(y, 0);
    }

    SigBit g_or(SigBit a, SigBit b) {
        if (a.is_const()) {
            if (a.constant == Bit::One) return SigBit::from_const(Bit::One);
            if (a.constant == Bit::Zero) return b;
        }
        if (b.is_const()) {
            if (b.constant == Bit::One) return SigBit::from_const(Bit::One);
            if (b.constant == Bit::Zero) return a;
        }
        if (a == b) return a;
        WireId y = mod_.add_temp_wire("or", 1);
        mod_.add_anon_cell("or", CellKind::GOr,
                           {{"A", SigSpec(a)}, {"B", SigSpec(b)}, {"Y", mod_.wire_sig(y)}});
        return SigBit::from_wire(y, 0);
    }

    SigBit g_xor(SigBit a, SigBit b) {
        if (a.is_const()) {
            if (a.constant == Bit::Zero) return b;
            if (a.constant == Bit::One) return g_not(b);
        }
        if (b.is_const()) {
            if (b.constant == Bit::Zero) return a;
            if (b.constant == Bit::One) return g_not(a);
        }
        if (a == b) return SigBit::from_const(Bit::Zero);
        WireId y = mod_.add_temp_wire("xor", 1);
        mod_.add_anon_cell("xor", CellKind::GXor,
                           {{"A", SigSpec(a)}, {"B", SigSpec(b)}, {"Y", mod_.wire_sig(y)}});
        return SigBit::from_wire(y, 0);
    }

    SigBit g_mux(SigBit a, SigBit b, SigBit s) {
        if (a == b) return a;
        if (s.is_const()) {
            if (s.constant == Bit::Zero) return a;
            if (s.constant == Bit::One) return b;
        }
        WireId y = mod_.add_temp_wire("mux", 1);
        mod_.add_anon_cell("mux", CellKind::GMux,
                           {{"A", SigSpec(a)},
                            {"B", SigSpec(b)},
                            {"S", SigSpec(s)},
                            {"Y", mod_.wire_sig(y)}});
        return SigBit::from_wire(y, 0);
    }

    std::pair<SigBit, SigBit> full_adder(SigBit a, SigBit b, SigBit cin) {
        SigBit axb = g_xor(a, b);
        SigBit sum = g_xor(axb, cin);
        SigBit ab  = g_and(a, b);
        SigBit cax = g_and(cin, axb);
        SigBit cout = g_or(ab, cax);
        return {sum, cout};
    }

    /// Ripple-carry adder/subtractor. When `subtract == true`, computes a + ~b + 1.
    std::pair<std::vector<SigBit>, SigBit> ripple_add(const std::vector<SigBit>& a,
                                                      const std::vector<SigBit>& b,
                                                      bool subtract) {
        const size_t w = a.size();
        std::vector<SigBit> sum(w);
        SigBit carry = SigBit::from_const(subtract ? Bit::One : Bit::Zero);
        for (size_t i = 0; i < w; ++i) {
            SigBit bi = subtract ? g_not(b[i]) : b[i];
            auto [s, c] = full_adder(a[i], bi, carry);
            sum[i] = s;
            carry  = c;
        }
        return {std::move(sum), carry};
    }

    /// Kogge-Stone parallel-prefix adder/subtractor: O(log W) depth for wide words.
    std::pair<std::vector<SigBit>, SigBit> prefix_add(const std::vector<SigBit>& a,
                                                      const std::vector<SigBit>& b,
                                                      bool subtract) {
        const size_t w = a.size();
        if (w < 16) return ripple_add(a, b, subtract);

        std::vector<SigBit> p0(w), g(w), p(w);
        for (size_t i = 0; i < w; ++i) {
            SigBit bi = subtract ? g_not(b[i]) : b[i];
            p0[i] = g_xor(a[i], bi);
            p[i]  = p0[i];
            g[i]  = g_and(a[i], bi);
        }

        // Fold initial carry-in = 1 (for subtraction) into bit 0's generate.
        const SigBit cin0 = SigBit::from_const(subtract ? Bit::One : Bit::Zero);
        if (subtract) {
            g[0] = g_or(g[0], p[0]); // g0 | (p0 & 1)
        }

        // Kogge-Stone prefix doubling: O(log2 W) stages!
        for (size_t dist = 1; dist < w; dist <<= 1) {
            std::vector<SigBit> g_next = g;
            std::vector<SigBit> p_next = p;
            for (size_t i = dist; i < w; ++i) {
                g_next[i] = g_or(g[i], g_and(p[i], g[i - dist]));
                p_next[i] = g_and(p[i], p[i - dist]);
            }
            g = std::move(g_next);
            p = std::move(p_next);
        }

        std::vector<SigBit> sum(w);
        sum[0] = g_xor(p0[0], cin0);
        for (size_t i = 1; i < w; ++i) {
            sum[i] = g_xor(p0[i], g[i - 1]);
        }
        return {std::move(sum), g[w - 1]};
    }

    SigBit reduce_tree(std::vector<SigBit> cur, Bit empty_val,
                       SigBit (GateBuilder::*op)(SigBit, SigBit)) {
        if (cur.empty()) return SigBit::from_const(empty_val);
        while (cur.size() > 1) {
            std::vector<SigBit> next;
            next.reserve((cur.size() + 1) / 2);
            for (size_t i = 0; i < cur.size(); i += 2) {
                if (i + 1 < cur.size()) {
                    next.push_back((this->*op)(cur[i], cur[i + 1]));
                } else {
                    next.push_back(cur[i]);
                }
            }
            cur = std::move(next);
        }
        return cur[0];
    }

    SigBit reduce_or(const std::vector<SigBit>& bits) {
        return reduce_tree(bits, Bit::Zero, &GateBuilder::g_or);
    }

    SigBit reduce_and(const std::vector<SigBit>& bits) {
        return reduce_tree(bits, Bit::One, &GateBuilder::g_and);
    }

    SigBit reduce_xor(const std::vector<SigBit>& bits) {
        return reduce_tree(bits, Bit::Zero, &GateBuilder::g_xor);
    }

private:
    Module& mod_;
};

bool bitblast_cell(Module& mod, const Cell& c, const BitblastConfig& cfg, PassResult& res) {
    if (is_generic_gate(c.kind) || c.kind == CellKind::Instance ||
        c.kind == CellKind::TargetCell) {
        return false; // keep as-is
    }

    GateBuilder gb(mod);

    switch (c.kind) {
        case CellKind::Not: {
            const uint32_t w = c.port("Y").width();
            auto a = c.port("A").resized(w, c.param_bool("A_SIGNED")).to_bits();
            std::vector<SigBit> y(w);
            for (uint32_t i = 0; i < w; ++i) y[i] = gb.g_not(a[i]);
            mod.connect(c.port("Y"), SigSpec::from_bits(y));
            return true;
        }

        case CellKind::And:
        case CellKind::Or:
        case CellKind::Xor: {
            const uint32_t w = c.port("Y").width();
            auto a = c.port("A").resized(w, c.param_bool("A_SIGNED")).to_bits();
            auto b = c.port("B").resized(w, c.param_bool("B_SIGNED")).to_bits();
            std::vector<SigBit> y(w);
            for (uint32_t i = 0; i < w; ++i) {
                if (c.kind == CellKind::And) y[i] = gb.g_and(a[i], b[i]);
                else if (c.kind == CellKind::Or) y[i] = gb.g_or(a[i], b[i]);
                else y[i] = gb.g_xor(a[i], b[i]);
            }
            mod.connect(c.port("Y"), SigSpec::from_bits(y));
            return true;
        }

        case CellKind::ReduceAnd: {
            SigBit bit = gb.reduce_and(c.port("A").to_bits());
            mod.connect(c.port("Y"), SigSpec(bit).resized(c.port("Y").width()));
            return true;
        }
        case CellKind::ReduceOr: {
            SigBit bit = gb.reduce_or(c.port("A").to_bits());
            mod.connect(c.port("Y"), SigSpec(bit).resized(c.port("Y").width()));
            return true;
        }
        case CellKind::ReduceXor: {
            SigBit bit = gb.reduce_xor(c.port("A").to_bits());
            mod.connect(c.port("Y"), SigSpec(bit).resized(c.port("Y").width()));
            return true;
        }
        case CellKind::LogicNot: {
            SigBit any = gb.reduce_or(c.port("A").to_bits());
            mod.connect(c.port("Y"), SigSpec(gb.g_not(any)).resized(c.port("Y").width()));
            return true;
        }

        case CellKind::Add:
        case CellKind::Sub: {
            const uint32_t w = c.port("Y").width();
            const bool is_signed = c.param_bool("A_SIGNED") && c.param_bool("B_SIGNED");
            auto is_single_lsb = [](const std::vector<SigBit>& bits) -> bool {
                if (bits.empty()) return false;
                if (bits[0].is_const() && bits[0].constant == Bit::Zero) return false;
                for (size_t i = 1; i < bits.size(); ++i) {
                    if (!bits[i].is_const() || bits[i].constant != Bit::Zero) return false;
                }
                return true;
            };
            auto a = c.port("A").resized(w, is_signed).to_bits();
            auto b = c.port("B").resized(w, is_signed).to_bits();
            const uint32_t src_id = c.id + 1u;
            if (c.kind == CellKind::Add && is_single_lsb(b)) {
                auto sum = dw::build_inc_dec(mod, a, false, b[0]);
                mod.connect(c.port("Y"), SigSpec::from_bits(sum));
                return true;
            }
            if (c.kind == CellKind::Add && is_single_lsb(a)) {
                auto sum = dw::build_inc_dec(mod, b, false, a[0]);
                mod.connect(c.port("Y"), SigSpec::from_bits(sum));
                return true;
            }
            if (c.kind == CellKind::Sub && is_single_lsb(b)) {
                auto diff = dw::build_inc_dec(mod, a, true, b[0]);
                mod.connect(c.port("Y"), SigSpec::from_bits(diff));
                return true;
            }
            // Unary two's-complement negation `0 - B == (~B) + 1`: lower via Kogge-Stone
            // prefix-AND incrementer (`build_inc_dec`) instead of a full 2-operand subtractor
            // (half the gates and minimum ceil(log2 W) AND-tree depth!).
            if (c.kind == CellKind::Sub) {
                bool a_is_zero = true;
                for (const auto& bit : a) {
                    if (!bit.is_const() || bit.constant != Bit::Zero) {
                        a_is_zero = false;
                        break;
                    }
                }
                if (a_is_zero) {
                    std::vector<SigBit> nb(w);
                    for (uint32_t i = 0; i < w; ++i) nb[i] = gb.g_not(b[i]);
                    auto neg = dw::build_inc_dec(mod, nb, false, SigBit::from_const(Bit::One));
                    mod.connect(c.port("Y"), SigSpec::from_bits(neg));
                    return true;
                }
            }
            dw::AdderArch arch = dw::AdderArch::Auto;
            // In Pass 1 (`prefer_compact_adders`), lower standalone Add/Sub cells of width 3..32
            // (and 33..96 when `probe_wide_adders` is set) as tagged ripple chains. Pass-1 STA
            // promotes violating adders to minimum-depth `KoggeStone` (ceil(log2 W) stages,
            // matching DC `pparch` speed — 2 fewer stages than Han-Carlson on 33..96-bit cones!)
            // while non-critical <=32-bit adders stay compact FA/HA and >32-bit use Han-Carlson.
            constexpr uint32_t kMinCompactAdderWidth = 3;
            constexpr uint32_t kMaxCompactAdderWidth = 32;
            constexpr uint32_t kMaxProbeAdderWidth   = 96; // covers 40..89-bit datapaths without bloating 108b+ FMA
            // Width threshold separating Brent-Kung (minimal ~2W prefix area for narrow <=10-bit
            // adders) from Han-Carlson (log2(W)+1 depth at half Kogge-Stone prefix area for >=11-bit).
            constexpr uint32_t kMaxBrentKungWidth    = 10;
            if (cfg.prefer_compact_adders &&
                w >= kMinCompactAdderWidth && w <= kMaxProbeAdderWidth) {
                if (cfg.fast_adder_ids.contains(src_id)) {
                    arch = dw::AdderArch::KoggeStone;
                } else if (cfg.med_adder_ids.contains(src_id)) {
                    arch = (w <= kMaxBrentKungWidth) ? dw::AdderArch::BrentKung
                                                     : dw::AdderArch::HanCarlson;
                } else if (w <= kMaxCompactAdderWidth || cfg.probe_wide_adders) {
                    arch = dw::AdderArch::Ripple;
                } else {
                    arch = dw::AdderArch::HanCarlson;
                }
            }
            auto [sum, _] = dw::build_adder(mod, a, b, c.kind == CellKind::Sub, arch, src_id);
            mod.connect(c.port("Y"), SigSpec::from_bits(sum));
            return true;
        }

        case CellKind::Mul: {
            // Neo DesignWare IP: Baugh-Wooley/Booth + Dadda 3:2 CSA Tree + slack-aware CPA.
            // In Pass 1 (`prefer_compact_adders`), probe multiplier CPAs (12..32-bit, or up to
            // 96-bit when `probe_wide_adders` is set) as tagged ripple chains; Pass-1 STA
            // promotes violating CPAs (e.g. 40b/49b critical multipliers) to minimum-depth
            // `KoggeStone` in Pass 2 while non-critical >32-bit CPAs stay `HanCarlson`.
            const uint32_t w = c.port("Y").width();
            const bool is_signed = c.param_bool("A_SIGNED") && c.param_bool("B_SIGNED");
            auto a = c.port("A").to_bits();
            auto b = c.port("B").to_bits();
            const uint32_t src_id = c.id + 1u;
            dw::AdderArch cpa_arch = dw::AdderArch::Auto;
            uint32_t cpa_tag = 0;
            constexpr uint32_t kMinCompactMulCpaWidth = 12;
            constexpr uint32_t kMaxCompactMulCpaWidth = 32;
            constexpr uint32_t kMaxProbeMulCpaWidth   = 96; // covers 40..64-bit critical multipliers
            constexpr uint32_t kMaxBrentKungMulCpaW  = 10;
            if (cfg.prefer_compact_adders &&
                w >= kMinCompactMulCpaWidth && w <= kMaxProbeMulCpaWidth) {
                if (cfg.fast_adder_ids.contains(src_id)) {
                    cpa_arch = dw::AdderArch::KoggeStone;
                } else if (cfg.med_adder_ids.contains(src_id)) {
                    cpa_arch = (w <= kMaxBrentKungMulCpaW) ? dw::AdderArch::BrentKung
                                                           : dw::AdderArch::HanCarlson;
                } else if (w <= kMaxCompactMulCpaWidth || cfg.probe_wide_adders) {
                    cpa_arch = dw::AdderArch::Ripple;
                    cpa_tag  = src_id;
                } else {
                    cpa_arch = dw::AdderArch::HanCarlson;
                }
            }
            auto prod = dw::build_multiplier(mod, a, b, w, is_signed,
                                             dw::MulArch::Auto, nullptr, cpa_arch, cpa_tag);
            mod.connect(c.port("Y"), SigSpec::from_bits(prod));
            return true;
        }

        case CellKind::Eq:
        case CellKind::Ne: {
            const uint32_t w = std::max(c.port("A").width(), c.port("B").width());
            const bool is_signed = c.param_bool("A_SIGNED") && c.param_bool("B_SIGNED");
            auto a = c.port("A").resized(w, is_signed).to_bits();
            auto b = c.port("B").resized(w, is_signed).to_bits();
            std::vector<SigBit> diffs(w);
            for (uint32_t i = 0; i < w; ++i) diffs[i] = gb.g_xor(a[i], b[i]);
            SigBit ne = gb.reduce_or(diffs);
            SigBit out = (c.kind == CellKind::Ne) ? ne : gb.g_not(ne);
            mod.connect(c.port("Y"), SigSpec(out).resized(c.port("Y").width()));
            return true;
        }

        case CellKind::Lt:
        case CellKind::Le:
        case CellKind::Gt:
        case CellKind::Ge: {
            // Neo DesignWare DW_cmp: direct parallel-prefix magnitude comparator (ceil(log2 W) depth).
            const uint32_t w = std::max(c.port("A").width(), c.port("B").width());
            const bool is_signed = c.param_bool("A_SIGNED") && c.param_bool("B_SIGNED");
            auto lhs = c.port("A").resized(w, is_signed).to_bits();
            auto rhs = c.port("B").resized(w, is_signed).to_bits();

            const bool swap_ops = (c.kind == CellKind::Gt || c.kind == CellKind::Le);
            const bool invert   = (c.kind == CellKind::Ge || c.kind == CellKind::Le);
            if (swap_ops) std::swap(lhs, rhs);

            SigBit lt = dw::build_lt_comparator(mod, lhs, rhs, is_signed);
            SigBit out = invert ? gb.g_not(lt) : lt;
            mod.connect(c.port("Y"), SigSpec(out).resized(c.port("Y").width()));
            return true;
        }

        case CellKind::Shl:
        case CellKind::Shr:
        case CellKind::Ashr: {
            const uint32_t w = c.port("Y").width();
            const bool a_signed = c.param_bool("A_SIGNED") && (c.kind == CellKind::Ashr);
            auto cur = c.port("A").resized(w, a_signed).to_bits();
            auto sh  = c.port("B").to_bits();
            const SigBit fill = a_signed ? cur[w - 1] : SigBit::from_const(Bit::Zero);

            for (size_t stage = 0; stage < sh.size() && stage < 16; ++stage) {
                const uint32_t shift_amt = 1u << stage;
                std::vector<SigBit> next(w);
                for (uint32_t i = 0; i < w; ++i) {
                    SigBit shifted = fill;
                    if (c.kind == CellKind::Shl) {
                        if (i >= shift_amt) shifted = cur[i - shift_amt];
                    } else {
                        if (i + shift_amt < w) shifted = cur[i + shift_amt];
                    }
                    next[i] = gb.g_mux(cur[i], shifted, sh[stage]);
                }
                cur = std::move(next);
            }
            mod.connect(c.port("Y"), SigSpec::from_bits(cur));
            return true;
        }

        case CellKind::Mux: {
            const uint32_t w = c.port("Y").width();
            auto a = c.port("A").to_bits();
            auto b = c.port("B").to_bits();
            SigBit s = c.port("S").bit(0);
            std::vector<SigBit> y(w);
            for (uint32_t i = 0; i < w; ++i) y[i] = gb.g_mux(a[i], b[i], s);
            mod.connect(c.port("Y"), SigSpec::from_bits(y));
            return true;
        }

        case CellKind::DynMux: {
            const uint32_t elem_w = c.port("Y").width();
            const uint32_t num_elems = c.port("A").width() / elem_w;
            auto a_bits = c.port("A").to_bits();
            auto s_bits = c.port("S").to_bits();
            const uint32_t bits = static_cast<uint32_t>(s_bits.size());

            // Wide multi-way array reads (e.g. 32x64 regfile/fregfile/TLB/BTB): lower as a
            // shared hierarchical 1-hot decoder + balanced OR-of-ANDs tree! Maps naturally to
            // AOI22/AOI222 + ND4 + NR4 (~30% less area and shallower depth than binary muxes).
            // Thresholds (num_elems >= 6, elem_w >= 8, 3 <= bits <= 8) preserve the exact
            // sweet spot where shared 1-hot decode amortizes over wide data elements.
            constexpr uint32_t kMinOneHotElems = 6u;
            constexpr uint32_t kMinOneHotWidth = 8u;
            constexpr uint32_t kMinOneHotBits  = 3u;
            constexpr uint32_t kMaxOneHotBits  = 8u;
            if (num_elems >= kMinOneHotElems && elem_w >= kMinOneHotWidth &&
                bits >= kMinOneHotBits && bits <= kMaxOneHotBits) {
                std::vector<SigBit> dec = {SigBit::from_const(Bit::One)};
                // Iterate MSB -> LSB so dec[i] matches exact binary index `i`.
                for (uint32_t b = bits; b-- > 0;) {
                    SigBit sb = s_bits[b];
                    SigBit nsb = gb.g_not(sb);
                    std::vector<SigBit> next_dec;
                    const bool last_lvl = (b == 0);
                    next_dec.reserve(last_lvl ? num_elems : dec.size() * 2);
                    for (size_t i = 0; i < dec.size(); ++i) {
                        const size_t idx0 = i * 2;
                        const size_t idx1 = i * 2 + 1;
                        if (!last_lvl || idx0 < num_elems) next_dec.push_back(gb.g_and(dec[i], nsb));
                        if (!last_lvl || idx1 < num_elems) next_dec.push_back(gb.g_and(dec[i], sb));
                    }
                    dec = std::move(next_dec);
                }

                std::vector<SigBit> y(elem_w, SigBit::from_const(Bit::Zero));
                for (uint32_t k = 0; k < elem_w; ++k) {
                    std::vector<SigBit> terms;
                    terms.reserve(num_elems);
                    for (uint32_t i = 0; i < num_elems; ++i) {
                        SigBit eb = a_bits[static_cast<size_t>(i) * elem_w + k];
                        if (eb.is_const() && eb.constant == Bit::Zero) continue;
                        terms.push_back(gb.g_and(eb, dec[i]));
                    }
                    if (!terms.empty()) {
                        y[k] = gb.reduce_or(terms);
                    }
                }
                mod.connect(c.port("Y"), SigSpec::from_bits(y));
                return true;
            }

            // General binary mux tree of depth `bits` (out-of-range indices >= num_elems pad with 0).
            const uint32_t pow2 = (bits < 24u) ? (1u << bits) : num_elems;
            std::vector<SigBit> y(elem_w, SigBit::from_const(Bit::Zero));
            for (uint32_t k = 0; k < elem_w; ++k) {
                std::vector<SigBit> cur(pow2, SigBit::from_const(Bit::Zero));
                for (uint32_t i = 0; i < num_elems && i < pow2; ++i) {
                    cur[i] = a_bits[static_cast<size_t>(i) * elem_w + k];
                }
                for (uint32_t b = 0; b < bits && cur.size() > 1; ++b) {
                    std::vector<SigBit> next;
                    next.reserve(cur.size() / 2);
                    for (size_t i = 0; i + 1 < cur.size(); i += 2) {
                        next.push_back(gb.g_mux(cur[i], cur[i + 1], s_bits[b]));
                    }
                    cur = std::move(next);
                }
                if (!cur.empty()) y[k] = cur[0];
            }
            mod.connect(c.port("Y"), SigSpec::from_bits(y));
            return true;
        }

        case CellKind::Dff: {
            const uint32_t w = c.port("Q").width();
            auto d = c.port("D").to_bits();
            auto q = c.port("Q").to_bits();
            SigSpec clk = c.port("CLK");
            auto params = c.params;
            for (uint32_t i = 0; i < w; ++i) {
                mod.add_anon_cell("dff", CellKind::GDff,
                                  {{"CLK", clk}, {"D", SigSpec(d[i])}, {"Q", SigSpec(q[i])}},
                                  params, {}, c.loc);
            }
            return true;
        }

        case CellKind::Dlatch: {
            const uint32_t w = c.port("Q").width();
            if (w <= 1) return false;
            auto d = c.port("D").to_bits();
            auto q = c.port("Q").to_bits();
            SigSpec en = c.port("EN");
            auto params = c.params;
            params["WIDTH"] = ConstBits::from_uint(1, 32);
            for (uint32_t i = 0; i < w; ++i) {
                mod.add_cell(c.name + "_" + std::to_string(i), CellKind::Dlatch,
                             {{"EN", en}, {"D", SigSpec(d[i])}, {"Q", SigSpec(q[i])}},
                             params, {}, c.loc);
            }
            return true;
        }

        case CellKind::Sdff: {
            const uint32_t w = c.port("Q").width();
            auto d = c.port("D").to_bits();
            auto q = c.port("Q").to_bits();
            SigSpec clk  = c.port("CLK");
            SigSpec srst = c.port("SRST");
            ConstBits rval = c.has_param("SRST_VALUE") ? c.params.at("SRST_VALUE")
                                                       : ConstBits::fill(Bit::Zero, w);
            for (uint32_t i = 0; i < w; ++i) {
                std::map<std::string, ConstBits> p = c.params;
                p["SRST_VALUE"] = ConstBits({i < rval.width() ? rval.bits[i] : Bit::Zero});
                mod.add_anon_cell("sdff", CellKind::GSdff,
                                  {{"CLK", clk},
                                   {"SRST", srst},
                                   {"D", SigSpec(d[i])},
                                   {"Q", SigSpec(q[i])}},
                                  std::move(p), {}, c.loc);
            }
            return true;
        }

        case CellKind::Adff: {
            const uint32_t w = c.port("Q").width();
            auto d = c.port("D").to_bits();
            auto q = c.port("Q").to_bits();
            SigSpec clk  = c.port("CLK");
            SigSpec arst = c.port("ARST");
            ConstBits rval = c.has_param("ARST_VALUE") ? c.params.at("ARST_VALUE")
                                                       : ConstBits::fill(Bit::Zero, w);
            for (uint32_t i = 0; i < w; ++i) {
                std::map<std::string, ConstBits> p = c.params;
                p["ARST_VALUE"] = ConstBits({i < rval.width() ? rval.bits[i] : Bit::Zero});
                mod.add_anon_cell("adff", CellKind::GAdff,
                                  {{"CLK", clk},
                                   {"ARST", arst},
                                   {"D", SigSpec(d[i])},
                                   {"Q", SigSpec(q[i])}},
                                  std::move(p), {}, c.loc);
            }
            return true;
        }

        case CellKind::Instance:
            // Preserve external blackbox / hard macro instances (e.g. SRAMs).
            return false;

        default:
            res.warnings.push_back("bitblast: cell kind " +
                                   std::string(cell_kind_name(c.kind)) + " not yet lowered");
            return false;
    }
}

} // namespace

PassResult BitblastPass::run(ir::Design& design) {
    PassResult res;
    for (auto& mod : design.modules) {
        if (!mod.processes.empty()) {
            res.ok = false;
            res.errors.push_back("module " + mod.name +
                                 ": run proc_lower before bitblast");
            return res;
        }

        auto original_cells = std::move(mod.cells);
        mod.cells.clear();

        // Multi-operand CSA adder-tree extraction (DC DP_OP style):
        // Detect trees/chains of >= 2 same-width `Add`/`Sub` cells whose intermediate
        // results have single-use fanout (e.g. NVDLA CMAC 8-term dot-product sum
        // `m0 + m1 + ... + m7`) and lower the whole tree in ONE Dadda 3:2 CSA tree
        // + ONE Han-Carlson prefix CPA instead of N-1 serial carry-propagate adders!
        auto full_wire_id = [&](const SigSpec& s) -> std::optional<WireId> {
            if (s.chunks().size() != 1) return std::nullopt;
            const auto& ch = s.chunks()[0];
            if (!ch.is_wire() || ch.offset != 0) return std::nullopt;
            if (ch.width != mod.wires[*ch.wire].width) return std::nullopt;
            return *ch.wire;
        };

        std::unordered_map<WireId, size_t> wire_driver;
        std::unordered_map<WireId, uint32_t> wire_uses;
        for (const auto& w : mod.wires) {
            if (w.port_dir == PortDir::Output || w.port_dir == PortDir::InOut) {
                wire_uses[w.id] += 2; // never absorb a port wire
            }
        }
        auto count_sig_wires = [&](const SigSpec& s) {
            // Deduplicate per port so sign-extension concatenations like `{{2{p[31]}}, p}`
            // count as 1 consumer of `p` rather than 3, enabling single-use DP_OP fusion.
            std::vector<WireId> seen_port_wids;
            for (const auto& ch : s.chunks()) {
                if (!ch.is_wire()) continue;
                if (std::find(seen_port_wids.begin(), seen_port_wids.end(), *ch.wire) ==
                    seen_port_wids.end()) {
                    seen_port_wids.push_back(*ch.wire);
                    wire_uses[*ch.wire] += 1;
                }
            }
        };
        for (const auto& conn : mod.connections) {
            count_sig_wires(conn.rhs);
            // If a wire is also driven by a connection, mark driver invalid.
            for (const auto& ch : conn.lhs.chunks()) {
                if (ch.is_wire()) wire_driver[*ch.wire] = original_cells.size();
            }
        }
        for (size_t idx = 0; idx < original_cells.size(); ++idx) {
            const auto& c = original_cells[idx];
            if ((c.kind == CellKind::Add || c.kind == CellKind::Sub ||
                 c.kind == CellKind::Mul || c.kind == CellKind::And ||
                 c.kind == CellKind::Mux || c.kind == CellKind::Xor) &&
                c.has_port("Y")) {
                if (auto wid = full_wire_id(c.port("Y"))) {
                    auto [it, ins] = wire_driver.emplace(*wid, idx);
                    if (!ins) it->second = original_cells.size(); // multi-driven
                }
            }
            for (const auto& [pname, sig] : c.ports) {
                if (pname == "Y" || pname == "Q") continue;
                count_sig_wires(sig);
            }
        }

        // Identify single-use same-width Add/Sub child -> parent edges so we only start
        // CSA extraction at the root of each maximal additive tree.
        auto can_absorb_child = [&](const SigSpec& op_sig, uint32_t parent_w) -> std::optional<size_t> {
            auto wid = full_wire_id(op_sig);
            if (!wid) return std::nullopt;
            auto uit = wire_uses.find(*wid);
            if (uit == wire_uses.end() || uit->second != 1u) return std::nullopt;
            auto dit = wire_driver.find(*wid);
            if (dit == wire_driver.end() || dit->second >= original_cells.size()) return std::nullopt;
            const auto& child = original_cells[dit->second];
            if (child.kind != CellKind::Add && child.kind != CellKind::Sub) return std::nullopt;
            if (child.port("Y").width() != parent_w) return std::nullopt;
            return dit->second;
        };

        std::vector<bool> is_absorbed_child(original_cells.size(), false);
        for (size_t idx = 0; idx < original_cells.size(); ++idx) {
            const auto& c = original_cells[idx];
            if (c.kind != CellKind::Add && c.kind != CellKind::Sub) continue;
            const uint32_t w = c.port("Y").width();
            if (w < 4) continue;
            if (auto ci = can_absorb_child(c.port("A"), w); ci && *ci != idx) {
                is_absorbed_child[*ci] = true;
            }
            if (auto ci = can_absorb_child(c.port("B"), w); ci && *ci != idx) {
                is_absorbed_child[*ci] = true;
            }
        }

        std::vector<bool> consumed(original_cells.size(), false);
        GateBuilder gb(mod);

        // Compute lightweight topological RTL combinational depth per wire so multi-operand
        // CSA trees feed earliest-arriving operands into Stage 1 (FA_X1) and bypass the
        // latest-arriving operand (e.g. a cascaded upstream adder) directly to the final
        // dissolved stage / CPA. Weights reflect approximate relative gate depth (arithmetic=8,
        // mux/cmp/shift=2, simple logic=1; seq/PI/const=0).
        constexpr uint32_t kRtlDepthArith   = 8;
        constexpr uint32_t kRtlDepthMedium  = 2;
        constexpr uint32_t kRtlDepthSimple  = 1;
        constexpr uint32_t kMaxDepthSweeps  = 16;
        std::vector<uint32_t> rtl_wire_depth(mod.wires.size(), 0u);
        auto cell_depth_cost = [](CellKind kind) -> uint32_t {
            switch (kind) {
                case CellKind::Add:
                case CellKind::Sub:
                case CellKind::Mul:
                    return kRtlDepthArith;
                case CellKind::Mux:
                case CellKind::Pmux:
                case CellKind::Eq:
                case CellKind::Ne:
                case CellKind::Lt:
                case CellKind::Le:
                case CellKind::Gt:
                case CellKind::Ge:
                case CellKind::Shl:
                case CellKind::Shr:
                    return kRtlDepthMedium;
                case CellKind::Dff:
                case CellKind::Adff:
                case CellKind::Sdff:
                case CellKind::Dlatch:
                case CellKind::GDff:
                case CellKind::GAdff:
                case CellKind::GSdff:
                case CellKind::Instance:
                    return 0u;
                default:
                    return kRtlDepthSimple;
            }
        };
        auto sig_max_depth = [&](const SigSpec& s) -> uint32_t {
            uint32_t d = 0;
            for (const auto& ch : s.chunks()) {
                if (ch.is_wire() && *ch.wire < rtl_wire_depth.size()) {
                    d = std::max(d, rtl_wire_depth[*ch.wire]);
                }
            }
            return d;
        };
        for (uint32_t sweep = 0; sweep < kMaxDepthSweeps; ++sweep) {
            bool changed_d = false;
            for (const auto& conn : mod.connections) {
                const uint32_t rd = sig_max_depth(conn.rhs);
                for (const auto& ch : conn.lhs.chunks()) {
                    if (ch.is_wire() && *ch.wire < rtl_wire_depth.size() &&
                        rd > rtl_wire_depth[*ch.wire]) {
                        rtl_wire_depth[*ch.wire] = rd;
                        changed_d = true;
                    }
                }
            }
            for (const auto& c : original_cells) {
                const uint32_t cost = cell_depth_cost(c.kind);
                if (cost == 0u || !c.has_port("Y")) continue;
                uint32_t in_d = 0;
                for (const auto& [pname, sig] : c.ports) {
                    if (pname == "Y" || pname == "Q") continue;
                    in_d = std::max(in_d, sig_max_depth(sig));
                }
                const uint32_t out_d = in_d + cost;
                for (const auto& ch : c.port("Y").chunks()) {
                    if (ch.is_wire() && *ch.wire < rtl_wire_depth.size() &&
                        out_d > rtl_wire_depth[*ch.wire]) {
                        rtl_wire_depth[*ch.wire] = out_d;
                        changed_d = true;
                    }
                }
            }
            if (!changed_d) break;
        }

        for (size_t idx = 0; idx < original_cells.size(); ++idx) {
            if (consumed[idx] || is_absorbed_child[idx]) continue;
            const auto& root = original_cells[idx];
            if (root.kind != CellKind::Add && root.kind != CellKind::Sub) continue;
            const uint32_t w = root.port("Y").width();
            if (w < 4) continue;

            struct LeafOp {
                std::vector<SigBit> bits;
                bool negate = false;
                uint32_t depth = 0;
            };
            struct MulLeaf {
                std::vector<SigBit> a_bits;
                std::vector<SigBit> b_bits;
                bool is_signed = false;
                bool negate    = false; // true for subtracted products (`a*b - c*d`) via Booth sign flip
                std::optional<SigBit> gate_en; // optional 1-bit enable mask from `(a*b) & {W{en}}`
            };
            std::vector<LeafOp> leaves;
            std::vector<MulLeaf> mul_leaves;
            std::vector<size_t> tree_cells;
            std::unordered_set<size_t> visited;

            auto single_use_driver = [&](const SigSpec& s) -> std::optional<size_t> {
                auto wid = full_wire_id(s);
                if (!wid) return std::nullopt;
                auto uit = wire_uses.find(*wid);
                if (uit == wire_uses.end() || uit->second != 1u) return std::nullopt;
                auto dit = wire_driver.find(*wid);
                if (dit == wire_driver.end() || dit->second >= original_cells.size()) return std::nullopt;
                if (consumed[dit->second] || visited.contains(dit->second)) return std::nullopt;
                return dit->second;
            };

            auto extract_replicated_bit = [](const SigSpec& s) -> std::optional<SigBit> {
                if (s.width() < 2) return std::nullopt;
                auto bits = s.to_bits();
                const SigBit first = bits[0];
                if (!first.is_wire()) return std::nullopt;
                for (size_t i = 1; i < bits.size(); ++i) {
                    if (bits[i] != first) return std::nullopt;
                }
                return first;
            };

            // Peel explicit sign-extension (`{{K{w[mw-1]}}, w}`) or zero-extension (`{K'd0, w}`)
            // from a full-wire base so DP_OP multiplier fusion and conditional-negate absorption
            // work seamlessly across explicit Verilog width extensions.
            struct PeeledSig {
                SigSpec base;
                bool extended   = false;
                bool ext_signed = false;
            };
            auto peel_ext = [&](const SigSpec& s) -> PeeledSig {
                if (full_wire_id(s).has_value()) return PeeledSig{s, false, false};
                auto bits = s.to_bits();
                if (bits.size() < 2 || !bits[0].is_wire()) return PeeledSig{s, false, false};
                const WireId wid = *bits[0].wire;
                const uint32_t mw = mod.wires[wid].width;
                if (mw == 0 || mw >= bits.size() || bits[0].offset != 0) {
                    return PeeledSig{s, false, false};
                }
                for (uint32_t k = 0; k < mw; ++k) {
                    if (!bits[k].is_wire() || *bits[k].wire != wid || bits[k].offset != k) {
                        return PeeledSig{s, false, false};
                    }
                }
                const SigBit msb = bits[mw - 1];
                bool all_sign = true;
                bool all_zero = true;
                for (size_t k = mw; k < bits.size(); ++k) {
                    if (bits[k] != msb) all_sign = false;
                    if (!bits[k].is_const() || bits[k].constant != Bit::Zero) all_zero = false;
                }
                if (all_sign) return PeeledSig{mod.wire_sig(wid), true, true};
                if (all_zero) return PeeledSig{mod.wire_sig(wid), true, false};
                return PeeledSig{s, false, false};
            };

            auto is_all_zero_sig = [](const SigSpec& s) -> bool {
                if (!s.is_const() || s.empty()) return false;
                for (Bit b : s.as_const().bits) {
                    if (b != Bit::Zero) return false;
                }
                return true;
            };

            // Try to match a single-use `Mul(a, b)`, `And(Mul(a, b), {W{en}})`, or
            // `Mux(0, Mul(a, b), en)` / `Mux(Mul(a, b), 0, en)` leaf (including explicit
            // sign/zero extensions like `{{2{p[31]}}, p}`) for direct DC DP_OP CSA fusion.
            auto try_fuse_mul_leaf = [&](const SigSpec& raw_s, bool parent_signed, bool op_neg) -> bool {
                PeeledSig ps = peel_ext(raw_s);
                const SigSpec& s = ps.base;
                const bool eff_ext_signed = ps.extended ? ps.ext_signed : parent_signed;

                auto drv = single_use_driver(s);
                if (!drv) return false;
                const auto& dc = original_cells[*drv];

                std::optional<size_t> mul_idx;
                std::optional<size_t> gate_idx;
                std::optional<SigBit> gate_en;
                uint32_t leaf_w = s.width();

                if (dc.kind == CellKind::Mul) {
                    mul_idx = *drv;
                } else if (dc.kind == CellKind::And && dc.port("Y").width() == leaf_w) {
                    if (auto en = extract_replicated_bit(dc.port("B"))) {
                        if (auto md = single_use_driver(dc.port("A"));
                            md && original_cells[*md].kind == CellKind::Mul) {
                            mul_idx  = *md;
                            gate_idx = *drv;
                            gate_en  = *en;
                        }
                    } else if (auto en = extract_replicated_bit(dc.port("A"))) {
                        if (auto md = single_use_driver(dc.port("B"));
                            md && original_cells[*md].kind == CellKind::Mul) {
                            mul_idx  = *md;
                            gate_idx = *drv;
                            gate_en  = *en;
                        }
                    }
                } else if (dc.kind == CellKind::Mux && dc.port("Y").width() == leaf_w &&
                           dc.port("S").width() == 1) {
                    const SigBit sb = dc.port("S").bit(0);
                    if (is_all_zero_sig(dc.port("A"))) {
                        if (auto md = single_use_driver(dc.port("B"));
                            md && original_cells[*md].kind == CellKind::Mul) {
                            mul_idx  = *md;
                            gate_idx = *drv;
                            gate_en  = sb;
                        }
                    } else if (is_all_zero_sig(dc.port("B"))) {
                        if (auto md = single_use_driver(dc.port("A"));
                            md && original_cells[*md].kind == CellKind::Mul) {
                            mul_idx  = *md;
                            gate_idx = *drv;
                            gate_en  = gb.g_not(sb);
                        }
                    }
                }
                if (!mul_idx) return false;

                const auto& mc = original_cells[*mul_idx];
                const uint32_t mw = mc.port("Y").width();
                const bool m_signed = mc.param_bool("A_SIGNED") && mc.param_bool("B_SIGNED");
                auto trim_mul_op = [](std::vector<SigBit> bits, bool is_sig) -> std::vector<SigBit> {
                    if (bits.size() <= 1) return bits;
                    if (is_sig) {
                        const SigBit sign = bits.back();
                        while (bits.size() > 1 && bits[bits.size() - 2] == sign) {
                            bits.pop_back();
                        }
                    } else {
                        while (bits.size() > 1 && bits.back().is_const() &&
                               bits.back().constant == Bit::Zero) {
                            bits.pop_back();
                        }
                    }
                    return bits;
                };
                auto a_eff = trim_mul_op(mc.port("A").to_bits(), m_signed);
                auto b_eff = trim_mul_op(mc.port("B").to_bits(), m_signed);
                const uint32_t aw = static_cast<uint32_t>(a_eff.size());
                const uint32_t bw = static_cast<uint32_t>(b_eff.size());

                // Exact modular equivalence conditions:
                //   1) `mw == w` (same width mod 2^w), OR
                //   2) `mw < w` AND `m_signed == eff_ext_signed` AND `aw + bw <= mw`
                //      (the product never overflows `mw` bits, so sign/zero-extending to `w`
                //      is 100% bit-exact to evaluating `a * b` directly at width `w`!).
                const bool exact_width = (mw == w);
                const bool exact_ext   = (mw < w && m_signed == eff_ext_signed && (aw + bw) <= mw);
                if (!exact_width && !exact_ext) return false;
                if (gate_idx && mw != leaf_w) return false;

                visited.insert(*mul_idx);
                tree_cells.push_back(*mul_idx);
                if (gate_idx) {
                    visited.insert(*gate_idx);
                    tree_cells.push_back(*gate_idx);
                }
                mul_leaves.push_back(
                    MulLeaf{std::move(a_eff), std::move(b_eff), m_signed, op_neg, gate_en});
                return true;
            };

            // Absorb sign-extended conditional negates (`{{K{y[mw-1]}}, y}` where
            // `y = Add(Xor(val, {mw{sel}}), zext(sel))` and `val[mw-1] == 0`, so `-val` never
            // overflows signed `mw`-bit 2's complement) directly into the W-bit CSA bit heap!
            auto try_absorb_sext_cond_neg = [&](const SigSpec& raw_s) -> bool {
                PeeledSig ps = peel_ext(raw_s);
                if (!ps.extended || !ps.ext_signed) return false;
                auto adrv = single_use_driver(ps.base);
                if (!adrv) return false;
                const auto& ac = original_cells[*adrv];
                const uint32_t mw = ac.port("Y").width();
                if (ac.kind != CellKind::Add || mw >= w || mw < 4) return false;

                auto extract_zext_1bit = [](const SigSpec& sig) -> std::optional<SigBit> {
                    auto b = sig.to_bits();
                    if (b.empty() || !b[0].is_wire()) return std::nullopt;
                    for (size_t i = 1; i < b.size(); ++i) {
                        if (!b[i].is_const() || b[i].constant != Bit::Zero) return std::nullopt;
                    }
                    return b[0];
                };
                SigSpec xor_op;
                std::optional<SigBit> sel_bit;
                if (auto sb = extract_zext_1bit(ac.port("B"))) {
                    sel_bit = *sb;
                    xor_op  = ac.port("A");
                } else if (auto sb = extract_zext_1bit(ac.port("A"))) {
                    sel_bit = *sb;
                    xor_op  = ac.port("B");
                } else {
                    return false;
                }
                auto xdrv = single_use_driver(xor_op);
                if (!xdrv) return false;
                const auto& xc = original_cells[*xdrv];
                if (xc.kind != CellKind::Xor || xc.port("Y").width() != mw) return false;

                SigSpec val_sig;
                if (auto rb = extract_replicated_bit(xc.port("B")); rb && *rb == *sel_bit) {
                    val_sig = xc.port("A");
                } else if (auto rb = extract_replicated_bit(xc.port("A")); rb && *rb == *sel_bit) {
                    val_sig = xc.port("B");
                } else {
                    return false;
                }
                auto vbits = val_sig.resized(mw, false).to_bits();
                // Require MSB of `val` to be constant 0 so `0 <= val <= 2^(mw-1)-1` and `-val`
                // cannot overflow signed `mw`-bit two's complement (`sext(-val, w) == -zext(val, w)`).
                if (!vbits[mw - 1].is_const() || vbits[mw - 1].constant != Bit::Zero) return false;

                visited.insert(*adrv);
                visited.insert(*xdrv);
                tree_cells.push_back(*adrv);
                tree_cells.push_back(*xdrv);

                std::vector<SigBit> ext_xor(w);
                for (uint32_t k = 0; k < w; ++k) {
                    SigBit vb = (k < mw) ? vbits[k] : SigBit::from_const(Bit::Zero);
                    ext_xor[k] = (vb.is_const() && vb.constant == Bit::Zero)
                                     ? *sel_bit
                                     : gb.g_xor(vb, *sel_bit);
                }
                const uint32_t d = sig_max_depth(val_sig) + 1u;
                leaves.push_back(LeafOp{std::move(ext_xor), false, d});
                std::vector<SigBit> cin_leaf(w, SigBit::from_const(Bit::Zero));
                cin_leaf[0] = *sel_bit;
                leaves.push_back(LeafOp{std::move(cin_leaf), false, sig_max_depth(SigSpec(*sel_bit))});
                return true;
            };

            auto collect = [&](size_t cid, bool neg, auto& self) -> void {
                if (!visited.insert(cid).second) return;
                tree_cells.push_back(cid);
                const auto& c = original_cells[cid];
                const bool is_sub = (c.kind == CellKind::Sub);
                const bool is_signed = c.param_bool("A_SIGNED") && c.param_bool("B_SIGNED");

                auto handle_op = [&](const SigSpec& s, bool op_neg) {
                    if (auto child_idx = can_absorb_child(s, w);
                        child_idx && !consumed[*child_idx] && !visited.contains(*child_idx)) {
                        self(*child_idx, op_neg, self);
                    } else if (mul_leaves.size() < cfg_.max_fused_muls &&
                               try_fuse_mul_leaf(s, is_signed, op_neg)) {
                        // Fused directly into unified DP_OP Booth+Dadda CSA heap (positive or negated)!
                    } else if (!op_neg && try_absorb_sext_cond_neg(s)) {
                        // Absorbed sign-extended conditional negate directly into CSA heap!
                    } else {
                        const uint32_t lf_depth = sig_max_depth(s) + (op_neg ? 1u : 0u);
                        leaves.push_back(LeafOp{s.resized(w, is_signed).to_bits(), op_neg, lf_depth});
                    }
                };
                handle_op(c.port("A"), neg);
                handle_op(c.port("B"), is_sub ? !neg : neg);
            };

            collect(idx, false, collect);
            if (!mul_leaves.empty() || (tree_cells.size() >= 2 && leaves.size() >= 3)) {
                for (size_t tc : tree_cells) consumed[tc] = true;
                // Sort additive leaves by ascending RTL combinational depth so earliest-arriving
                // operands (e.g. direct FF outputs) enter early CSA FA_X1 stages while the
                // latest-arriving operand (e.g. a cascaded upstream adder) bypasses Stage 1 and
                // enters the final dissolved stage / CPA directly.
                std::stable_sort(leaves.begin(), leaves.end(),
                                 [](const LeafOp& a, const LeafOp& b) {
                                     return a.depth < b.depth;
                                 });
                std::vector<std::vector<SigBit>> cols(w);
                for (const auto& ml : mul_leaves) {
                    std::vector<SigBit> ab = ml.a_bits;
                    if (ml.gate_en.has_value()) {
                        for (auto& bit : ab) bit = gb.g_and(bit, *ml.gate_en);
                    }
                    dw::append_mul_partial_products(mod, cols, ab, ml.b_bits, w, ml.is_signed,
                                                    dw::MulArch::Auto, nullptr, ml.negate);
                }
                for (const auto& lf : leaves) {
                    if (!lf.negate) {
                        for (uint32_t k = 0; k < w; ++k) cols[k].push_back(lf.bits[k]);
                    } else {
                        for (uint32_t k = 0; k < w; ++k) cols[k].push_back(gb.g_not(lf.bits[k]));
                        cols[0].push_back(SigBit::from_const(Bit::One));
                    }
                }
                const uint32_t csa_src_id = root.id + 1u;
                // For critical pure-additive CSA trees:
                //   - Narrow-width sums (`w <= 8`, e.g. 16..64-bit popcounts) or small-operand
                //     narrow/medium sums (`w <= 16 && leaves <= 6`, e.g. 3x3 Sobel / 4-op address
                //     sums) have only ~16..60 FAs total, so dissolving ALL Dadda stages into gates
                //     lets ABC replace slow serial ~75 ps FA1 cells with fast AOI/OAI/XOR2.
                //   - Larger critical <=8-operand sums dissolve ONLY the final Dadda stage (`target==2`)
                //     so ABC fuses it with Stage 0 of the prefix CPA without global `-D` relaxation.
                constexpr size_t   kMaxDissolveCsaLeaves       = 8;
                constexpr uint32_t kMaxDissolveAllCsaWidth     = 8;
                constexpr uint32_t kMaxDissolveSmallCsaWidth   = 16;
                constexpr size_t   kMaxDissolveSmallCsaLeaves  = 6;
                const bool csa_is_crit_pure =
                    cfg_.prefer_compact_adders && cfg_.fast_adder_ids.contains(csa_src_id) &&
                    mul_leaves.empty();
                const bool dissolve_all_csa =
                    csa_is_crit_pure &&
                    (w <= kMaxDissolveAllCsaWidth ||
                     (w <= kMaxDissolveSmallCsaWidth && leaves.size() <= kMaxDissolveSmallCsaLeaves));
                const bool use_gate_csa =
                    csa_is_crit_pure && (leaves.size() <= kMaxDissolveCsaLeaves || dissolve_all_csa);
                auto [row0, row1] =
                    dw::build_dadda_csa(mod, std::move(cols), nullptr, use_gate_csa, dissolve_all_csa);
                dw::AdderArch csa_cpa_arch =
                    (w >= 12 ? dw::AdderArch::HanCarlson : dw::AdderArch::Auto);
                uint32_t csa_cpa_tag = 0;
                // Try compact FA/HA ripple CPA down to 3 bits (and up to 96 bits during Pass-1
                // probe); Pass-1 STA promotes violating CSA CPAs to minimum-depth `KoggeStone`
                // while non-critical <=32-bit CPAs stay compact FA/HA and >32-bit use `HanCarlson`.
                constexpr uint32_t kMinCompactCsaWidth = 3;
                constexpr uint32_t kMaxCompactCsaWidth = 32;
                constexpr uint32_t kMaxProbeCsaWidth   = 96;
                constexpr uint32_t kMaxBrentKungCsaW   = 10;
                if (cfg_.prefer_compact_adders &&
                    w >= kMinCompactCsaWidth && w <= kMaxProbeCsaWidth) {
                    if (cfg_.fast_adder_ids.contains(csa_src_id)) {
                        csa_cpa_arch = dw::AdderArch::KoggeStone;
                    } else if (cfg_.med_adder_ids.contains(csa_src_id)) {
                        csa_cpa_arch = (w <= kMaxBrentKungCsaW) ? dw::AdderArch::BrentKung
                                                                : dw::AdderArch::HanCarlson;
                    } else if (w <= kMaxCompactCsaWidth || cfg_.probe_wide_adders) {
                        csa_cpa_arch = dw::AdderArch::Ripple;
                        csa_cpa_tag  = csa_src_id;
                    } else {
                        csa_cpa_arch = dw::AdderArch::HanCarlson;
                    }
                }
                auto [sum, _] = dw::build_adder(mod, row0, row1, false, csa_cpa_arch, csa_cpa_tag);
                mod.connect(root.port("Y"), SigSpec::from_bits(sum));
                res.changed = true;
            }
        }

        for (size_t idx = 0; idx < original_cells.size(); ++idx) {
            if (consumed[idx]) continue;
            auto& c = original_cells[idx];
            if (bitblast_cell(mod, c, cfg_, res)) {
                res.changed = true;
            } else {
                c.id = static_cast<ir::CellId>(mod.cells.size());
                mod.cells.push_back(std::move(c));
            }
        }
        mod.rebuild_indices();
    }
    return res;
}

} // namespace neo::passes
