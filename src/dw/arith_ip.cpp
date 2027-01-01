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

#include "neo/dw/arith_ip.hpp"

#include <algorithm>
#include <deque>

namespace neo::dw {

namespace {

using namespace neo::ir;

class DwGateBuilder {
public:
    explicit DwGateBuilder(Module& mod) : mod_(mod) {}

    SigBit g_not(SigBit a) {
        if (a.is_const()) {
            Bit v = a.constant;
            return SigBit::from_const(v == Bit::Zero ? Bit::One : (v == Bit::One ? Bit::Zero : Bit::X));
        }
        WireId y = mod_.add_temp_wire("dw_not", 1);
        mod_.add_anon_cell("dw_not", CellKind::GNot, {{"A", SigSpec(a)}, {"Y", mod_.wire_sig(y)}});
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
        WireId y = mod_.add_temp_wire("dw_and", 1);
        mod_.add_anon_cell("dw_and", CellKind::GAnd,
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
        WireId y = mod_.add_temp_wire("dw_or", 1);
        mod_.add_anon_cell("dw_or", CellKind::GOr,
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
        WireId y = mod_.add_temp_wire("dw_xor", 1);
        mod_.add_anon_cell("dw_xor", CellKind::GXor,
                           {{"A", SigSpec(a)}, {"B", SigSpec(b)}, {"Y", mod_.wire_sig(y)}});
        return SigBit::from_wire(y, 0);
    }

    /// Half adder emitting `CellKind::GHa` when both inputs are non-constant.
    std::pair<SigBit, SigBit> emit_ha(SigBit a, SigBit b, uint32_t* ha_cnt = nullptr,
                                      uint32_t arith_src_id = 0) {
        auto is0 = [](const SigBit& s) { return s.is_const() && s.constant == Bit::Zero; };
        auto is1 = [](const SigBit& s) { return s.is_const() && s.constant == Bit::One; };

        if (is0(a)) return {b, SigBit::from_const(Bit::Zero)};
        if (is0(b)) return {a, SigBit::from_const(Bit::Zero)};
        if (is1(a)) return {g_not(b), b};
        if (is1(b)) return {g_not(a), a};
        if (a == b) return {SigBit::from_const(Bit::Zero), a};

        WireId ws = mod_.add_temp_wire("dw_ha_s", 1);
        WireId wc = mod_.add_temp_wire("dw_ha_co", 1);
        CellId cid = mod_.add_anon_cell("dw_ha", CellKind::GHa,
                                        {{"A", SigSpec(a)},
                                         {"B", SigSpec(b)},
                                         {"S", mod_.wire_sig(ws)},
                                         {"CO", mod_.wire_sig(wc)}});
        if (arith_src_id != 0) mod_.cells[cid].arith_src_id = arith_src_id;
        if (ha_cnt) ++(*ha_cnt);
        return {SigBit::from_wire(ws, 0), SigBit::from_wire(wc, 0)};
    }

    /// Full adder emitting `CellKind::GFa` when all 3 inputs are non-constant.
    std::pair<SigBit, SigBit> emit_fa(SigBit a, SigBit b, SigBit ci,
                                      uint32_t* fa_cnt = nullptr,
                                      uint32_t* ha_cnt = nullptr,
                                      uint32_t arith_src_id = 0) {
        auto is0 = [](const SigBit& s) { return s.is_const() && s.constant == Bit::Zero; };
        auto is1 = [](const SigBit& s) { return s.is_const() && s.constant == Bit::One; };

        if (is0(ci)) {
            const size_t before = mod_.cells.size();
            auto r = emit_ha(a, b, ha_cnt);
            if (arith_src_id != 0 && mod_.cells.size() > before) {
                mod_.cells.back().arith_src_id = arith_src_id;
            }
            return r;
        }
        if (is0(b)) {
            const size_t before = mod_.cells.size();
            auto r = emit_ha(a, ci, ha_cnt);
            if (arith_src_id != 0 && mod_.cells.size() > before) {
                mod_.cells.back().arith_src_id = arith_src_id;
            }
            return r;
        }
        if (is0(a)) {
            const size_t before = mod_.cells.size();
            auto r = emit_ha(b, ci, ha_cnt);
            if (arith_src_id != 0 && mod_.cells.size() > before) {
                mod_.cells.back().arith_src_id = arith_src_id;
            }
            return r;
        }

        if (is1(ci)) return {g_not(g_xor(a, b)), g_or(a, b)};
        if (is1(b))  return {g_not(g_xor(a, ci)), g_or(a, ci)};
        if (is1(a))  return {g_not(g_xor(b, ci)), g_or(b, ci)};

        if (a == b)  return {ci, a};
        if (a == ci) return {b, a};
        if (b == ci) return {a, b};

        WireId ws = mod_.add_temp_wire("dw_fa_s", 1);
        WireId wc = mod_.add_temp_wire("dw_fa_co", 1);
        CellId cid = mod_.add_anon_cell("dw_fa", CellKind::GFa,
                                        {{"A", SigSpec(a)},
                                         {"B", SigSpec(b)},
                                         {"CI", SigSpec(ci)},
                                         {"S", mod_.wire_sig(ws)},
                                         {"CO", mod_.wire_sig(wc)}});
        if (arith_src_id != 0) mod_.cells[cid].arith_src_id = arith_src_id;
        if (fa_cnt) ++(*fa_cnt);
        return {SigBit::from_wire(ws, 0), SigBit::from_wire(wc, 0)};
    }

    /// Pure gate-level full adder (used by reference ripple adder / dissolved critical CSAs).
    /// When `keep_dissolved` is true, tags emitted gates with `arith_src_id = 1` so `extract_fa`
    /// never re-packs intentionally dissolved critical CSA stages back into opaque `FA_X1` cells.
    std::pair<SigBit, SigBit> gate_fa(SigBit a, SigBit b, SigBit ci, bool keep_dissolved = false) {
        const size_t before = mod_.cells.size();
        SigBit axb  = g_xor(a, b);
        SigBit sum  = g_xor(axb, ci);
        SigBit ab   = g_and(a, b);
        SigBit cax  = g_and(ci, axb);
        SigBit cout = g_or(ab, cax);
        if (keep_dissolved) {
            for (size_t i = before; i < mod_.cells.size(); ++i) mod_.cells[i].arith_src_id = 1u;
        }
        return {sum, cout};
    }

    /// Pure gate-level half adder (used when dissolving critical small CSAs into ABC).
    std::pair<SigBit, SigBit> gate_ha(SigBit a, SigBit b, bool keep_dissolved = false) {
        const size_t before = mod_.cells.size();
        SigBit s = g_xor(a, b);
        SigBit c = g_and(a, b);
        if (keep_dissolved) {
            for (size_t i = before; i < mod_.cells.size(); ++i) mod_.cells[i].arith_src_id = 1u;
        }
        return {s, c};
    }

private:
    Module& mod_;
};

std::pair<std::vector<SigBit>, SigBit> ripple_add_impl(DwGateBuilder& gb,
                                                       const std::vector<SigBit>& a,
                                                       const std::vector<SigBit>& b,
                                                       bool subtract,
                                                       uint32_t arith_src_id = 0) {
    const size_t w = a.size();
    std::vector<SigBit> sum(w);
    SigBit carry = SigBit::from_const(subtract ? Bit::One : Bit::Zero);
    for (size_t i = 0; i < w; ++i) {
        SigBit bi = subtract ? gb.g_not(b[i]) : b[i];
        // Emit native GFa/GHa primitives directly so techmap maps compact ripple-carry
        // chains to standard-cell FA/HA cells (and preserves `arith_src_id` for Pass-1 STA).
        auto [s, c] = gb.emit_fa(a[i], bi, carry, nullptr, nullptr, arith_src_id);
        sum[i] = s;
        carry  = c;
    }
    return {std::move(sum), carry};
}

std::pair<std::vector<SigBit>, SigBit> kogge_stone_impl(DwGateBuilder& gb,
                                                        const std::vector<SigBit>& a,
                                                        const std::vector<SigBit>& b,
                                                        bool subtract) {
    const size_t w = a.size();
    std::vector<SigBit> p0(w), g(w), p(w);
    for (size_t i = 0; i < w; ++i) {
        SigBit bi = subtract ? gb.g_not(b[i]) : b[i];
        p0[i] = gb.g_xor(a[i], bi);
        // OR-propagate (`a | b'`) produces identical carries to XOR-propagate (`g | ((a|b')&c) ==
        // g | ((a^b')&c)` by absorption) while cutting 2 AIG levels / front-end XOR2 and enabling
        // direct AOI21/OAI21 fusion with `g = a & b'`. `p0` (XOR) stays off the carry path.
        p[i]  = gb.g_or(a[i], bi);
        g[i]  = gb.g_and(a[i], bi);
    }

    const SigBit cin0 = SigBit::from_const(subtract ? Bit::One : Bit::Zero);
    if (subtract) {
        // For cin=1: c1 = g[0] | (p[0] & 1) = (a[0] & bi) | (a[0] | bi) = p[0].
        g[0] = p[0];
    }

    for (size_t dist = 1; dist < w; dist <<= 1) {
        std::vector<SigBit> g_next = g;
        std::vector<SigBit> p_next = p;
        for (size_t i = dist; i < w; ++i) {
            g_next[i] = gb.g_or(g[i], gb.g_and(p[i], g[i - dist]));
            if (i + dist < w || (dist << 1) < w) {
                p_next[i] = gb.g_and(p[i], p[i - dist]);
            }
        }
        g = std::move(g_next);
        p = std::move(p_next);
    }

    std::vector<SigBit> sum(w);
    sum[0] = gb.g_xor(p0[0], cin0);
    for (size_t i = 1; i < w; ++i) {
        sum[i] = gb.g_xor(p0[i], g[i - 1]);
    }
    return {std::move(sum), g[w - 1]};
}

std::pair<std::vector<SigBit>, SigBit> brent_kung_impl(DwGateBuilder& gb,
                                                       const std::vector<SigBit>& a,
                                                       const std::vector<SigBit>& b,
                                                       bool subtract) {
    const size_t w = a.size();
    std::vector<SigBit> p0(w), g(w), p(w);
    for (size_t i = 0; i < w; ++i) {
        SigBit bi = subtract ? gb.g_not(b[i]) : b[i];
        p0[i] = gb.g_xor(a[i], bi);
        // OR-propagate (`a | b'`) produces identical carries to XOR-propagate (`g | ((a|b')&c) ==
        // g | ((a^b')&c)` by absorption) while cutting 2 AIG levels / front-end XOR2 and enabling
        // direct AOI21/OAI21 fusion with `g = a & b'`. `p0` (XOR) stays off the carry path.
        p[i]  = gb.g_or(a[i], bi);
        g[i]  = gb.g_and(a[i], bi);
    }

    const SigBit cin0 = SigBit::from_const(subtract ? Bit::One : Bit::Zero);
    if (subtract) {
        // For cin=1: c1 = g[0] | (p[0] & 1) = (a[0] & bi) | (a[0] | bi) = p[0].
        g[0] = p[0];
    }

    // Up-sweep (reduction tree)
    size_t step = 2;
    for (; step <= w; step <<= 1) {
        const size_t half = step >> 1;
        for (size_t i = step - 1; i < w; i += step) {
            g[i] = gb.g_or(g[i], gb.g_and(p[i], g[i - half]));
            p[i] = gb.g_and(p[i], p[i - half]);
        }
    }

    // Down-sweep (inverse tree)
    for (step >>= 1; step >= 2; step >>= 1) {
        const size_t half = step >> 1;
        for (size_t i = step + half - 1; i < w; i += step) {
            g[i] = gb.g_or(g[i], gb.g_and(p[i], g[i - half]));
            p[i] = gb.g_and(p[i], p[i - half]);
        }
    }

    std::vector<SigBit> sum(w);
    sum[0] = gb.g_xor(p0[0], cin0);
    for (size_t i = 1; i < w; ++i) {
        sum[i] = gb.g_xor(p0[i], g[i - 1]);
    }
    return {std::move(sum), g[w - 1]};
}

std::pair<std::vector<SigBit>, SigBit> han_carlson_impl(DwGateBuilder& gb,
                                                        const std::vector<SigBit>& a,
                                                        const std::vector<SigBit>& b,
                                                        bool subtract) {
    const size_t w = a.size();
    std::vector<SigBit> p0(w), g(w), p(w);
    for (size_t i = 0; i < w; ++i) {
        SigBit bi = subtract ? gb.g_not(b[i]) : b[i];
        p0[i] = gb.g_xor(a[i], bi);
        // OR-propagate (`a | b'`) produces identical carries to XOR-propagate (`g | ((a|b')&c) ==
        // g | ((a^b')&c)` by absorption) while cutting 2 AIG levels / front-end XOR2 and enabling
        // direct AOI21/OAI21 fusion with `g = a & b'`. `p0` (XOR) stays off the carry path.
        p[i]  = gb.g_or(a[i], bi);
        g[i]  = gb.g_and(a[i], bi);
    }

    const SigBit cin0 = SigBit::from_const(subtract ? Bit::One : Bit::Zero);
    if (subtract) {
        // For cin=1: c1 = g[0] | (p[0] & 1) = (a[0] & bi) | (a[0] | bi) = p[0].
        g[0] = p[0];
    }

    // Level 1: combine even->odd pairs (odd indices i = 1, 3, 5, ...).
    for (size_t i = 1; i < w; i += 2) {
        g[i] = gb.g_or(g[i], gb.g_and(p[i], g[i - 1]));
        p[i] = gb.g_and(p[i], p[i - 1]);
    }

    // Levels 2..log2(w): Kogge-Stone prefix tree on odd indices only (dist = 2, 4, 8, ...).
    for (size_t dist = 2; dist < w; dist <<= 1) {
        std::vector<SigBit> g_next = g;
        std::vector<SigBit> p_next = p;
        for (size_t i = dist + 1; i < w; i += 2) {
            g_next[i] = gb.g_or(g[i], gb.g_and(p[i], g[i - dist]));
            if (i + dist < w || (dist << 1) < w) {
                p_next[i] = gb.g_and(p[i], p[i - dist]);
            }
        }
        g = std::move(g_next);
        p = std::move(p_next);
    }

    // Final level: fill even indices (i = 2, 4, 6, ...) from their preceding odd prefix.
    for (size_t i = 2; i < w; i += 2) {
        g[i] = gb.g_or(g[i], gb.g_and(p[i], g[i - 1]));
    }

    std::vector<SigBit> sum(w);
    sum[0] = gb.g_xor(p0[0], cin0);
    for (size_t i = 1; i < w; ++i) {
        sum[i] = gb.g_xor(p0[i], g[i - 1]);
    }
    return {std::move(sum), g[w - 1]};
}

bool is_const0(const SigBit& s) { return s.is_const() && s.constant == Bit::Zero; }
bool is_const1(const SigBit& s) { return s.is_const() && s.constant == Bit::One; }

std::vector<SigBit> resize_bits(const std::vector<SigBit>& in, uint32_t w, bool is_signed) {
    std::vector<SigBit> out(w, SigBit::from_const(Bit::Zero));
    if (in.empty()) return out;
    const SigBit fill = is_signed ? in.back() : SigBit::from_const(Bit::Zero);
    for (uint32_t i = 0; i < w; ++i) {
        out[i] = (i < in.size()) ? in[i] : fill;
    }
    return out;
}

} // namespace

std::pair<std::vector<ir::SigBit>, ir::SigBit>
build_adder(ir::Module& mod,
            const std::vector<ir::SigBit>& a,
            const std::vector<ir::SigBit>& b,
            bool subtract,
            AdderArch arch,
            uint32_t arith_src_id) {
    const size_t w = a.size();
    if (w == 0) return {{}, SigBit::from_const(Bit::Zero)};

    DwGateBuilder gb(mod);
    if (arch == AdderArch::Auto) {
        if (w < 6) arch = AdderArch::Ripple;
        else if (w < 24) arch = AdderArch::BrentKung;
        else arch = AdderArch::HanCarlson;
    }
    switch (arch) {
        case AdderArch::Ripple:     return ripple_add_impl(gb, a, b, subtract, arith_src_id);
        case AdderArch::BrentKung:  return brent_kung_impl(gb, a, b, subtract);
        case AdderArch::HanCarlson: return han_carlson_impl(gb, a, b, subtract);
        case AdderArch::KoggeStone: return kogge_stone_impl(gb, a, b, subtract);
        case AdderArch::Auto:       return han_carlson_impl(gb, a, b, subtract);
    }
    return ripple_add_impl(gb, a, b, subtract, arith_src_id);
}

std::pair<std::vector<ir::SigBit>, std::vector<ir::SigBit>>
build_dadda_csa(ir::Module& mod,
                std::vector<std::vector<ir::SigBit>> raw_cols,
                MulStats* stats,
                bool use_gate_csa,
                bool dissolve_all_stages) {
    const size_t w = raw_cols.size();
    if (w == 0) return {{}, {}};

    DwGateBuilder gb(mod);
    std::vector<std::deque<SigBit>> cols(w);

    // Pre-fold constants per column (strip Const0, carry pairs of Const1 upward).
    uint32_t carry_ones = 0;
    for (size_t k = 0; k < w; ++k) {
        uint32_t ones = carry_ones;
        for (const auto& b : raw_cols[k]) {
            if (is_const0(b)) continue;
            if (is_const1(b)) {
                ++ones;
            } else {
                cols[k].push_back(b);
            }
        }
        carry_ones = ones >> 1;
        if (ones & 1u) {
            cols[k].push_front(SigBit::from_const(Bit::One));
        }
    }

    auto max_height = [&]() {
        size_t m = 0;
        for (const auto& c : cols) m = std::max(m, c.size());
        return m;
    };

    // Build standard Dadda target-height sequence: 2, 3, 4, 6, 9, 13, 19, 28, 42, 63, ...
    const size_t init_h = max_height();
    std::vector<size_t> targets;
    for (size_t d = 2; d < init_h; d = (3 * d) / 2) {
        targets.push_back(d);
    }

    uint32_t fa_cnt = 0;
    uint32_t ha_cnt = 0;
    uint32_t stages = 0;

    // Reduce from largest Dadda target down to 2.
    // When `use_gate_csa` is true on a critical small CSA tree, dissolve ONLY the final
    // reduction stage (`target == 2`) into 1-bit gates so ABC fuses it seamlessly with Stage 0
    // of the Kogge-Stone CPA while earlier stages (`target > 2`) stay compact `FA_X1` cells
    // (matching DC's `FA_X1 -> OR2/NAND2/OAI21` topology without creating an over-deep merged
    // cone that triggers global `-D` relaxation in ABC).
    for (auto it = targets.rbegin(); it != targets.rend(); ++it) {
        const size_t target = *it;
        const bool dissolve_this_stage = dissolve_all_stages || (use_gate_csa && (target == 2));
        bool stage_used = false;
        std::vector<std::vector<SigBit>> next_sums(w);
        std::vector<std::vector<SigBit>> next_carries(w);

        for (size_t k = 0; k < w; ++k) {
            // Note: carries arriving from column k-1 during this stage count toward column k's
            // post-stage height!
            size_t cur_h = cols[k].size() + next_sums[k].size() + next_carries[k].size();
            while (cur_h > target) {
                stage_used = true;
                if (cur_h >= target + 2 && cols[k].size() >= 3) {
                    SigBit x0 = cols[k].front(); cols[k].pop_front();
                    SigBit x1 = cols[k].front(); cols[k].pop_front();
                    SigBit x2 = cols[k].front(); cols[k].pop_front();
                    // When `use_gate_csa` is set, tag earlier-stage (`target > 2`) FA_X1 cells
                    // with `arith_src_id = 1` so `techmap` preserves them as compact 1-stage CSA
                    // cells (matching DC's `FA_X1 -> OR2/NAND2/OAI21` structure) while the final
                    // `target == 2` stage dissolves into ABC to fuse directly with the prefix CPA.
                    const uint32_t keep_fa_tag = use_gate_csa ? 1u : 0u;
                    auto [s, c] = dissolve_this_stage
                                      ? gb.gate_fa(x0, x1, x2, /*keep_dissolved=*/true)
                                      : gb.emit_fa(x0, x1, x2, &fa_cnt, &ha_cnt, keep_fa_tag);
                    if (!is_const0(s)) next_sums[k].push_back(s);
                    if (k + 1 < w && !is_const0(c)) next_carries[k + 1].push_back(c);
                } else if (cols[k].size() >= 2) {
                    SigBit x0 = cols[k].front(); cols[k].pop_front();
                    SigBit x1 = cols[k].front(); cols[k].pop_front();
                    auto [s, c] = dissolve_this_stage
                                      ? gb.gate_ha(x0, x1, /*keep_dissolved=*/true)
                                      : gb.emit_ha(x0, x1, &ha_cnt);
                    if (!is_const0(s)) next_sums[k].push_back(s);
                    if (k + 1 < w && !is_const0(c)) next_carries[k + 1].push_back(c);
                } else {
                    break;
                }
                cur_h = cols[k].size() + next_sums[k].size() + next_carries[k].size();
            }
        }

        // Push faster carries (`FA/CO`, ~80 ps) BEFORE slower sums (`FA/S`, ~140 ps) so the
        // latest-arriving sum bit lands in `x2` (`CI` of `FA_X1` / single-XOR `ci` of `gate_fa`),
        // saving a full XOR2 stage (~70 ps) per CSA level on the critical path!
        for (size_t k = 0; k < w; ++k) {
            for (const auto& b : next_carries[k]) cols[k].push_back(b);
            for (const auto& b : next_sums[k]) cols[k].push_back(b);
        }
        if (stage_used) ++stages;
    }

    // Safety drain in case any column still exceeds height 2 (e.g. from cascade carries).
    while (max_height() > 2) {
        std::vector<std::vector<SigBit>> next_sums(w);
        std::vector<std::vector<SigBit>> next_carries(w);
        for (size_t k = 0; k < w; ++k) {
            while (cols[k].size() + next_sums[k].size() + next_carries[k].size() > 2) {
                if (cols[k].size() >= 3) {
                    SigBit x0 = cols[k].front(); cols[k].pop_front();
                    SigBit x1 = cols[k].front(); cols[k].pop_front();
                    SigBit x2 = cols[k].front(); cols[k].pop_front();
                    auto [s, c] = use_gate_csa ? gb.gate_fa(x0, x1, x2, /*keep_dissolved=*/true)
                                               : gb.emit_fa(x0, x1, x2, &fa_cnt, &ha_cnt);
                    if (!is_const0(s)) next_sums[k].push_back(s);
                    if (k + 1 < w && !is_const0(c)) next_carries[k + 1].push_back(c);
                } else if (cols[k].size() >= 2) {
                    SigBit x0 = cols[k].front(); cols[k].pop_front();
                    SigBit x1 = cols[k].front(); cols[k].pop_front();
                    auto [s, c] = use_gate_csa ? gb.gate_ha(x0, x1, /*keep_dissolved=*/true)
                                               : gb.emit_ha(x0, x1, &ha_cnt);
                    if (!is_const0(s)) next_sums[k].push_back(s);
                    if (k + 1 < w && !is_const0(c)) next_carries[k + 1].push_back(c);
                } else {
                    break;
                }
            }
        }
        for (size_t k = 0; k < w; ++k) {
            for (const auto& b : next_carries[k]) cols[k].push_back(b);
            for (const auto& b : next_sums[k]) cols[k].push_back(b);
        }
        ++stages;
    }

    if (stats) {
        stats->csa_fas    += fa_cnt;
        stats->csa_has    += ha_cnt;
        stats->csa_stages += stages;
    }

    std::vector<SigBit> row0(w, SigBit::from_const(Bit::Zero));
    std::vector<SigBit> row1(w, SigBit::from_const(Bit::Zero));
    for (size_t k = 0; k < w; ++k) {
        if (!cols[k].empty()) row0[k] = cols[k][0];
        if (cols[k].size() >= 2) row1[k] = cols[k][1];
    }
    return {std::move(row0), std::move(row1)};
}

std::vector<ir::SigBit>
build_inc_dec(ir::Module& mod,
              const std::vector<ir::SigBit>& a,
              bool decrement,
              ir::SigBit cin) {
    const size_t w = a.size();
    if (w == 0) return {};
    if (is_const0(cin)) return a;
    DwGateBuilder gb(mod);

    const bool const_one = is_const1(cin);
    std::vector<SigBit> sum(w);
    sum[0] = const_one ? gb.g_not(a[0]) : gb.g_xor(a[0], cin);
    if (w == 1) return sum;

    // p[i] = carry-propagate bit into position i+1 (a[i] for inc, ~a[i] for dec).
    const size_t m = w - 1;
    std::vector<SigBit> c(m);
    for (size_t i = 0; i < m; ++i) {
        c[i] = decrement ? gb.g_not(a[i]) : a[i];
    }
    if (!const_one) {
        c[0] = gb.g_and(c[0], cin);
    }

    // Compute prefix AND c[i] = cin & p[0] & p[1] & ... & p[i] for i = 0..m-1.
    // For tiny widths (<= 6) a ripple AND chain is smallest; for wider incrementers
    // (including 32..64-bit rounding/address incrementers) use a minimum-depth Kogge-Stone
    // prefix-AND tree (ceil(log2 m) stages vs Brent-Kung's 2*log2(m), only 1 AND2 per node).
    constexpr size_t kIncRippleMaxWidth = 6;
    if (m <= kIncRippleMaxWidth) {
        for (size_t i = 1; i < m; ++i) {
            c[i] = gb.g_and(c[i], c[i - 1]);
        }
    } else {
        for (size_t dist = 1; dist < m; dist <<= 1) {
            std::vector<SigBit> c_next = c;
            for (size_t i = dist; i < m; ++i) {
                c_next[i] = gb.g_and(c[i], c[i - dist]);
            }
            c = std::move(c_next);
        }
    }

    for (size_t i = 1; i < w; ++i) {
        sum[i] = gb.g_xor(a[i], c[i - 1]);
    }
    return sum;
}

ir::SigBit
build_lt_comparator(ir::Module& mod,
                    const std::vector<ir::SigBit>& a_in,
                    const std::vector<ir::SigBit>& b_in,
                    bool is_signed) {
    const size_t w = std::max(a_in.size(), b_in.size());
    if (w == 0) return SigBit::from_const(Bit::Zero);

    DwGateBuilder gb(mod);
    auto a = resize_bits(a_in, static_cast<uint32_t>(w), is_signed);
    auto b = resize_bits(b_in, static_cast<uint32_t>(w), is_signed);

    // Exact two's-complement reduction: signed(a) < signed(b) iff
    // unsigned(a ^ 2^(w-1)) < unsigned(b ^ 2^(w-1)).
    if (is_signed) {
        a[w - 1] = gb.g_not(a[w - 1]);
        b[w - 1] = gb.g_not(b[w - 1]);
    }

    // Exact carry-out formulation: unsigned(a) < unsigned(b) iff (~a) + b produces carry-out 1.
    // Using OR-propagate `p[i] = (~a[i]) | b[i]` and generate `g[i] = (~a[i]) & b[i]` avoids
    // W expensive XNOR2 equality gates (each 3 AIG ANDs -> 1 AIG AND) while preserving the
    // exact O(log2 W) prefix tree depth and strictly improving both area and delay!
    struct CmpNode {
        SigBit lt;   // carry-generate: slice strictly satisfies a < b
        SigBit prop; // carry-propagate: slice satisfies a <= b (OR-form carry propagate)
    };
    std::vector<CmpNode> cur(w);
    for (size_t i = 0; i < w; ++i) {
        SigBit na = gb.g_not(a[i]);
        cur[i].lt   = gb.g_and(na, b[i]);
        cur[i].prop = gb.g_or(na, b[i]);
    }

    // Balanced O(log2 W) binary prefix tree reduction (MSB dominates LSB).
    while (cur.size() > 1) {
        const bool is_final = (cur.size() == 2);
        std::vector<CmpNode> next;
        next.reserve((cur.size() + 1) / 2);
        for (size_t i = 0; i < cur.size(); i += 2) {
            if (i + 1 < cur.size()) {
                const auto& lo = cur[i];
                const auto& hi = cur[i + 1];
                SigBit lt   = gb.g_or(hi.lt, gb.g_and(hi.prop, lo.lt));
                SigBit prop = is_final ? SigBit::from_const(Bit::Zero)
                                       : gb.g_and(hi.prop, lo.prop);
                next.push_back(CmpNode{lt, prop});
            } else {
                next.push_back(cur[i]);
            }
        }
        cur = std::move(next);
    }
    return cur[0].lt;
}

void append_mul_partial_products(ir::Module& mod,
                                 std::vector<std::vector<ir::SigBit>>& cols,
                                 const std::vector<ir::SigBit>& a_in,
                                 const std::vector<ir::SigBit>& b_in,
                                 uint32_t out_width,
                                 bool is_signed,
                                 MulArch arch,
                                 MulStats* stats,
                                 bool negate) {
    if (out_width == 0) return;
    if (cols.size() < out_width) cols.resize(out_width);

    DwGateBuilder gb(mod);
    auto a_ext = resize_bits(a_in, out_width, is_signed);
    auto b_ext = resize_bits(b_in, out_width, is_signed);

    // Trim known constant-0 MSBs (unsigned) or redundant sign-extension bits (signed).
    uint32_t wa = out_width;
    uint32_t wb = out_width;
    if (!is_signed) {
        while (wa > 1 && is_const0(a_ext[wa - 1])) --wa;
        while (wb > 1 && is_const0(b_ext[wb - 1])) --wb;
        if ((wa == 1 && is_const0(a_ext[0])) || (wb == 1 && is_const0(b_ext[0]))) {
            return;
        }
    } else {
        while (wa > 1 && a_ext[wa - 1] == a_ext[wa - 2]) --wa;
        while (wb > 1 && b_ext[wb - 1] == b_ext[wb - 2]) --wb;
        if ((wa == 1 && is_const0(a_ext[0])) || (wb == 1 && is_const0(b_ext[0]))) {
            return;
        }
    }

    // Put the narrower operand in `b` to minimize the number of Radix-4 Booth rows.
    if (wb > wa) {
        std::swap(a_ext, b_ext);
        std::swap(wa, wb);
    }

    // Tiny-operand AND-matrix / Baugh-Wooley fast-path when Auto (`wb <= 4`):
    // For operands <= 4 bits wide, direct AND/Baugh-Wooley PPs avoid Booth encoder overhead.
    // At >= 5 bits (e.g. 8x8 MACs), Radix-4 Booth halves partial-product rows and FA_X1 count,
    // which wins in stdcell libraries where FA_X1 is ~5x the area of NAND2_X1.
    constexpr uint32_t kMaxDirectAndMulWidth = 4;
    if (!negate && arch == MulArch::Auto && wb <= kMaxDirectAndMulWidth) {
        if (!is_signed) {
            for (uint32_t i = 0; i < wb; ++i) {
                if (is_const0(b_ext[i])) continue;
                for (uint32_t j = 0; j < wa && i + j < out_width; ++j) {
                    SigBit p = gb.g_and(a_ext[j], b_ext[i]);
                    if (!is_const0(p)) cols[i + j].push_back(p);
                }
            }
            return;
        }
        if (wa >= 2 && wb >= 2) {
            // Exact Baugh-Wooley two's-complement partial-product matrix (mod 2^out_width):
            //   - Interior (i < wb-1, j < wa-1) and sign*sign (i == wb-1, j == wa-1): +(a_j & b_i)
            //   - Negative cross terms (i == wb-1 xor j == wa-1): +~(a_j & b_i)
            //   - Constant bias: +2^(wb-1) + 2^(wa-1) - 2^(wa+wb-1) (mod 2^out_width),
            //     where -2^(wa+wb-1) adds +1 to every column k in [wa+wb-1, out_width).
            for (uint32_t i = 0; i < wb; ++i) {
                for (uint32_t j = 0; j < wa && i + j < out_width; ++j) {
                    const bool neg_term = ((i == wb - 1) != (j == wa - 1));
                    SigBit p = gb.g_and(a_ext[j], b_ext[i]);
                    if (neg_term) p = gb.g_not(p);
                    if (!is_const0(p)) cols[i + j].push_back(p);
                }
            }
            if (wb - 1 < out_width) cols[wb - 1].push_back(SigBit::from_const(Bit::One));
            if (wa - 1 < out_width) cols[wa - 1].push_back(SigBit::from_const(Bit::One));
            for (uint32_t k = wa + wb - 1; k < out_width; ++k) {
                cols[k].push_back(SigBit::from_const(Bit::One));
            }
            return;
        }
        // Fallback for 1-bit signed operand (`0` or `-1`): sign-extended AND array.
        for (uint32_t i = 0; i < out_width; ++i) {
            if (is_const0(b_ext[i])) continue;
            for (uint32_t j = 0; j < out_width && i + j < out_width; ++j) {
                SigBit p = gb.g_and(a_ext[j], b_ext[i]);
                if (!is_const0(p)) cols[i + j].push_back(p);
            }
        }
        return;
    }

    // Radix-4 Modified Booth Encoding + Constant-Bias Sign Extension directly into `cols`.
    const uint32_t pp_w = wa + 2;
    const SigBit a_sign = is_signed ? a_ext[wa - 1] : SigBit::from_const(Bit::Zero);
    const SigBit b_sign = is_signed ? b_ext[wb - 1] : SigBit::from_const(Bit::Zero);

    auto get_a = [&](int idx) -> SigBit {
        if (idx < 0) return SigBit::from_const(Bit::Zero);
        if (static_cast<uint32_t>(idx) < wa) return a_ext[static_cast<uint32_t>(idx)];
        return a_sign;
    };
    auto get_b = [&](int idx) -> SigBit {
        if (idx < 0) return SigBit::from_const(Bit::Zero);
        if (static_cast<uint32_t>(idx) < wb) return b_ext[static_cast<uint32_t>(idx)];
        return b_sign;
    };

    const uint32_t raw_rows = is_signed ? ((wb + 1) / 2) : ((wb / 2) + 1);
    const uint32_t max_rows = (out_width + 1) / 2;
    const uint32_t num_rows = std::min(raw_rows, max_rows);
    if (stats) stats->booth_rows += num_rows;

    std::vector<bool> const_bias(out_width, false);
    auto sub_pow2 = [&](uint32_t k) {
        for (uint32_t i = k; i < out_width; ++i) {
            if (const_bias[i]) {
                const_bias[i] = false;
                break;
            }
            const_bias[i] = true;
        }
    };

    for (uint32_t r = 0; r < num_rows; ++r) {
        const uint32_t sh = 2 * r;
        const SigBit b0 = get_b(static_cast<int>(2 * r) - 1);
        const SigBit b1 = get_b(static_cast<int>(2 * r));
        const SigBit b2 = get_b(static_cast<int>(2 * r) + 1);

        const SigBit single = gb.g_xor(b1, b0);
        const SigBit nb2    = gb.g_not(b2);
        const SigBit nb1    = gb.g_not(b1);
        const SigBit nb0    = gb.g_not(b0);
        const SigBit dbl    = gb.g_or(gb.g_and(nb2, gb.g_and(b1, b0)),
                                      gb.g_and(b2, gb.g_and(nb1, nb0)));
        // Negating `a * b` in Radix-4 Booth simply flips the sign bit of every Booth digit
        // (`neg = ~b2` instead of `b2`): `~0 + 1 == 0`, `~(+k*a) + 1 == -k*a`, `+(+k*a) == -(-k*a)`.
        // Exact mod 2^out_width with zero extra gates or delay!
        const SigBit neg    = negate ? nb2 : b2;

        if (!is_const0(neg)) {
            cols[sh].push_back(neg);
        }

        const bool needs_sext = (sh + pp_w < out_width);
        const uint32_t lim = needs_sext ? pp_w : (out_width - sh);

        for (uint32_t j = 0; j < lim; ++j) {
            const SigBit a_cur = get_a(static_cast<int>(j));
            const SigBit a_prv = get_a(static_cast<int>(j) - 1);
            const SigBit mag   = gb.g_or(gb.g_and(single, a_cur), gb.g_and(dbl, a_prv));
            SigBit pp          = gb.g_xor(mag, neg);

            if (needs_sext && j == pp_w - 1) {
                pp = gb.g_not(pp);
                sub_pow2(sh + j);
            }
            if (!is_const0(pp)) {
                cols[sh + j].push_back(pp);
            }
        }
    }

    for (uint32_t k = 0; k < out_width; ++k) {
        if (const_bias[k]) {
            cols[k].push_back(SigBit::from_const(Bit::One));
        }
    }
}

std::vector<ir::SigBit>
build_multiplier(ir::Module& mod,
                 const std::vector<ir::SigBit>& a_in,
                 const std::vector<ir::SigBit>& b_in,
                 uint32_t out_width,
                 bool is_signed,
                 MulArch arch,
                 MulStats* stats,
                 AdderArch cpa_arch,
                 uint32_t arith_src_id) {
    if (out_width == 0) return {};

    DwGateBuilder gb(mod);
    if (arch == MulArch::Array) {
        auto a_ext = resize_bits(a_in, out_width, is_signed);
        auto b_ext = resize_bits(b_in, out_width, is_signed);
        std::vector<SigBit> acc(out_width, SigBit::from_const(Bit::Zero));
        for (uint32_t i = 0; i < out_width; ++i) {
            if (is_const0(b_ext[i])) continue;
            std::vector<SigBit> partial(out_width, SigBit::from_const(Bit::Zero));
            for (uint32_t j = 0; j + i < out_width; ++j) {
                partial[i + j] = gb.g_and(a_ext[j], b_ext[i]);
            }
            acc = ripple_add_impl(gb, acc, partial, false).first;
        }
        return acc;
    }

    // Trim redundant sign-extension (signed) or leading-zero (unsigned) operand bits
    // introduced by Verilog context-determined expression sizing (e.g. 18-bit
    // `($signed(a8) * $signed(b8)) & mask` passes 18-bit sign-extended operands!).
    auto trim_operand = [&](std::vector<SigBit> v) {
        if (is_signed) {
            while (v.size() > 2 && v.back() == v[v.size() - 2]) v.pop_back();
        } else {
            while (v.size() > 1 && is_const0(v.back())) v.pop_back();
        }
        return v;
    };
    const auto a_eff = trim_operand(a_in);
    const auto b_eff = trim_operand(b_in);

    // Exact product width is at most `a_eff.size() + b_eff.size()` (for all unsigned and
    // for signed when both operands are >= 2 bits, since (-2^{n-1})*(-2^{m-1}) = 2^{n+m-2}
    // < 2^{n+m-1}). Computing at `eff_w` and sign/zero-extending upper bits saves CSA/CPA
    // gates and matches Formality's structural sign-extension on over-wide products.
    const uint32_t nat_w = static_cast<uint32_t>(a_eff.size() + b_eff.size());
    const bool can_narrow = (!is_signed || (a_eff.size() >= 2 && b_eff.size() >= 2)) &&
                            nat_w > 0 && nat_w < out_width;
    const uint32_t eff_w = can_narrow ? nat_w : out_width;

    std::vector<std::vector<SigBit>> cols(eff_w);
    append_mul_partial_products(mod, cols, a_eff, b_eff, eff_w, is_signed, arch, stats);
    auto [row0, row1] = build_dadda_csa(mod, std::move(cols), stats);
    const AdderArch resolved_cpa =
        (cpa_arch != AdderArch::Auto)
            ? cpa_arch
            : (eff_w >= 16 ? AdderArch::KoggeStone : AdderArch::Ripple);
    auto [prod, _] = build_adder(mod, row0, row1, false, resolved_cpa, arith_src_id);
    if (eff_w < out_width) {
        const SigBit ext = is_signed ? prod.back() : SigBit::from_const(Bit::Zero);
        prod.resize(out_width, ext);
    }
    return prod;
}

} // namespace neo::dw
