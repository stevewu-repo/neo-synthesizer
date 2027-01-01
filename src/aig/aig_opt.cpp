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

#include "neo/aig/aig_opt.hpp"
#include "neo/aig/cuts.hpp"
#include "neo/formal/sat_solver.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <queue>
#include <random>
#include <unordered_map>
#include <unordered_set>

namespace neo::aig {

// ============================================================================
// 1. Arrival-Aware Algebraic Balancing
// ============================================================================

Aig balance(const Aig& in, bool cross_shared_deep) {
    const bool preserve_shared = (in.num_ands() > 2000);
    const uint32_t deep_thresh = std::max<uint32_t>(20u, in.max_depth() / 2u);
    std::vector<uint32_t> fanouts;
    if (preserve_shared) fanouts = in.compute_fanouts();

    Aig out;
    std::vector<AigLit> memo(in.num_nodes(), UINT32_MAX);
    memo[0] = kConst0;
    for (uint32_t pi : in.pis()) {
        memo[pi] = out.make_pi();
    }

    // Detect structural AIG XOR: v == ~(A & B) & ~(~A & ~B) == A ^ B.
    auto is_xor_node = [&](uint32_t v, AigLit& xa, AigLit& xb) -> bool {
        const AigNode& n = in.node(v);
        if (!n.is_and()) return false;
        if (!aig_is_neg(n.left) || !aig_is_neg(n.right)) return false;
        const uint32_t lv = aig_var(n.left);
        const uint32_t rv = aig_var(n.right);
        const AigNode& na = in.node(lv);
        const AigNode& nb = in.node(rv);
        if (!na.is_and() || !nb.is_and()) return false;
        if ((na.left == aig_neg(nb.left) && na.right == aig_neg(nb.right)) ||
            (na.left == aig_neg(nb.right) && na.right == aig_neg(nb.left))) {
            xa = na.left;
            xb = na.right;
            return true;
        }
        return false;
    };

    // Collect maximal XOR supergate leaves (crossing both pos and neg XOR edges;
    // negation flips parity bit `inv_parity`).
    std::function<void(AigLit, uint32_t, bool&, std::vector<AigLit>&)> collect_xor =
        [&](AigLit lit, uint32_t root_v, bool& inv_parity, std::vector<AigLit>& leaves) {
            if (aig_is_neg(lit)) {
                inv_parity = !inv_parity;
                lit = aig_neg(lit);
            }
            const uint32_t v = aig_var(lit);
            AigLit xa = kConst0, xb = kConst0;
            // Every AIG XOR node uses each child twice (in a&b and ~a&~b), so an XOR child
            // exclusively owned by its parent XOR has `fanouts[v] == 2`!
            const bool can_cross = !preserve_shared || v == root_v || fanouts[v] <= 2;
            if (can_cross && leaves.size() < 256 && is_xor_node(v, xa, xb)) {
                collect_xor(xa, root_v, inv_parity, leaves);
                collect_xor(xb, root_v, inv_parity, leaves);
            } else {
                leaves.push_back(lit);
            }
        };

    // Collect maximal AND supergate leaves (crossing only non-inverted AND edges;
    // on large AIGs, stop at multi-fanout nodes so shared cones are never duplicated,
    // except optionally on very deep cones when `cross_shared_deep` is enabled).
    std::function<void(AigLit, uint32_t, bool, std::vector<AigLit>&, std::unordered_set<uint32_t>&)> collect_super =
        [&](AigLit lit, uint32_t root_v, bool allow_shared, std::vector<AigLit>& leaves,
            std::unordered_set<uint32_t>& visited) {
            uint32_t v = aig_var(lit);
            const bool can_cross = !preserve_shared || v == root_v || fanouts[v] <= 1 ||
                                   (allow_shared && leaves.size() < 64);
            if (!aig_is_neg(lit) && in.node(v).is_and() && can_cross) {
                if (!visited.insert(v).second) return;
                const AigNode& n = in.node(v);
                collect_super(n.left, root_v, allow_shared, leaves, visited);
                collect_super(n.right, root_v, allow_shared, leaves, visited);
            } else {
                leaves.push_back(lit);
            }
        };

    std::function<AigLit(AigLit)> build_bal = [&](AigLit lit) -> AigLit {
        const uint32_t v = aig_var(lit);
        const bool neg   = aig_is_neg(lit);
        if (memo[v] != UINT32_MAX) {
            return neg ? aig_neg(memo[v]) : memo[v];
        }

        // First check if `v` is the root of a multi-input XOR chain (e.g. clmul, CRC, parity, ECC).
        AigLit dummy_a = kConst0, dummy_b = kConst0;
        if (is_xor_node(v, dummy_a, dummy_b)) {
            bool parity = false;
            std::vector<AigLit> raw_xleaves;
            collect_xor(aig_pos(v), v, parity, raw_xleaves);

            // Recursively balance each XOR leaf, normalizing polarities and cancelling duplicates (x ^ x = 0).
            std::vector<AigLit> xleaves;
            xleaves.reserve(raw_xleaves.size());
            for (AigLit rl : raw_xleaves) {
                AigLit bl = build_bal(rl);
                if (aig_is_neg(bl)) {
                    parity = !parity;
                    bl = aig_neg(bl);
                }
                if (bl == kConst0) continue;
                xleaves.push_back(bl);
            }
            std::sort(xleaves.begin(), xleaves.end());
            std::vector<AigLit> uniq;
            uniq.reserve(xleaves.size());
            for (size_t i = 0; i < xleaves.size();) {
                if (i + 1 < xleaves.size() && xleaves[i] == xleaves[i + 1]) {
                    i += 2; // x ^ x == 0
                } else {
                    uniq.push_back(xleaves[i]);
                    ++i;
                }
            }

            if (uniq.empty()) {
                memo[v] = parity ? kConst1 : kConst0;
                return neg ? aig_neg(memo[v]) : memo[v];
            }
            struct XEntry {
                uint32_t level;
                AigLit lit;
                bool operator>(const XEntry& o) const {
                    return level != o.level ? level > o.level : lit > o.lit;
                }
            };
            std::priority_queue<XEntry, std::vector<XEntry>, std::greater<XEntry>> xpq;
            for (AigLit l : uniq) xpq.push(XEntry{out.node(aig_var(l)).level, l});
            while (xpq.size() > 1) {
                XEntry a = xpq.top(); xpq.pop();
                XEntry b = xpq.top(); xpq.pop();
                AigLit comb = out.make_xor(a.lit, b.lit);
                xpq.push(XEntry{out.node(aig_var(comb)).level, comb});
            }
            AigLit xres = xpq.top().lit;
            if (parity) xres = aig_neg(xres);
            memo[v] = xres;
            return neg ? aig_neg(memo[v]) : memo[v];
        }

        const bool allow_shared = cross_shared_deep && (in.node(v).level >= deep_thresh);
        std::vector<AigLit> raw_leaves;
        std::unordered_set<uint32_t> visited;
        collect_super(aig_pos(v), v, allow_shared, raw_leaves, visited);

        // Recursively balance each leaf first, deduplicating and checking contradictions.
        std::vector<AigLit> leaves;
        leaves.reserve(raw_leaves.size());
        for (AigLit rl : raw_leaves) {
            AigLit bl = build_bal(rl);
            if (bl == kConst0) {
                memo[v] = kConst0;
                return neg ? kConst1 : kConst0;
            }
            if (bl == kConst1) continue;
            leaves.push_back(bl);
        }

        std::sort(leaves.begin(), leaves.end());
        leaves.erase(std::unique(leaves.begin(), leaves.end()), leaves.end());
        for (size_t i = 0; i + 1 < leaves.size(); ++i) {
            if (leaves[i] == aig_neg(leaves[i + 1])) {
                memo[v] = kConst0;
                return neg ? kConst1 : kConst0;
            }
        }

        if (leaves.empty()) {
            memo[v] = kConst1;
            return neg ? kConst0 : kConst1;
        }

        // Rebuild as minimum-height tree using a min-heap ordered by node level.
        struct Entry {
            uint32_t level;
            AigLit lit;
            bool operator>(const Entry& o) const {
                return level != o.level ? level > o.level : lit > o.lit;
            }
        };
        std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> pq;
        for (AigLit l : leaves) {
            pq.push(Entry{out.node(aig_var(l)).level, l});
        }
        while (pq.size() > 1) {
            Entry a = pq.top();
            pq.pop();
            Entry b = pq.top();
            pq.pop();
            AigLit combined = out.make_and(a.lit, b.lit);
            pq.push(Entry{out.node(aig_var(combined)).level, combined});
        }

        memo[v] = pq.top().lit;
        return neg ? aig_neg(memo[v]) : memo[v];
    };

    for (AigLit po : in.pos()) {
        out.add_po(build_bal(po));
    }
    return out.cleanup();
}

// ============================================================================
// 2. DAG-Aware 4-Cut Truth-Table Local Rewriting (Exact 0..4-AND Library)
// ============================================================================

namespace {

inline constexpr std::array<uint16_t, 4> kVarTT = {0xAAAAu, 0xCCCCu, 0xF0F0u, 0xFF00u};

inline uint16_t canon_tt(uint16_t tt, bool& neg_out) {
    neg_out = (tt & 0x8000u) != 0u;
    return neg_out ? static_cast<uint16_t>(~tt) : tt;
}

inline uint16_t decode_tt_lit(uint16_t tt_lit) {
    const uint16_t ctt = static_cast<uint16_t>(tt_lit >> 1u);
    return (tt_lit & 1u) ? static_cast<uint16_t>(~ctt) : ctt;
}

struct Npn4Recipe {
    uint16_t left_lit  = 0;
    uint16_t right_lit = 0;
    uint8_t cost       = 0xFFu; // 0 = const/var, 1..4 = AND count
    uint8_t depth      = 0xFFu;
    uint8_t out_inv    = 0;     // 1 if (left & right) == ~ctt
    uint8_t var_mask   = 0;     // bit i set if variable x_i is referenced
    int8_t var_idx     = -1;    // 0..3 for single-variable canonical TTs, -2 for const0
};

struct Npn4Lib {
    static constexpr size_t kMaxRecipes = 2;
    std::vector<std::array<Npn4Recipe, kMaxRecipes>> table;

    Npn4Lib() : table(32768) {
        std::array<std::vector<uint16_t>, 5> by_cost;

        // Cost 0: const0 (ctt=0x0000) and 4 variables (~x0=0x5555, ~x1=0x3333, ~x2=0x0F0F, ~x3=0x00FF)
        {
            Npn4Recipe r{};
            r.cost = 0; r.depth = 0; r.var_idx = -2;
            table[0][0] = r;
        }
        for (int i = 0; i < 4; ++i) {
            bool neg = false;
            const uint16_t ctt = canon_tt(kVarTT[i], neg);
            Npn4Recipe r{};
            r.cost     = 0;
            r.depth    = 0;
            r.out_inv  = neg ? 1u : 0u; // build_ctt returns ~x_i (ctt), so var_idx + out_inv gives ctt
            r.var_mask = static_cast<uint8_t>(1u << i);
            r.var_idx  = static_cast<int8_t>(i);
            table[ctt][0] = r;
            by_cost[0].push_back(ctt);
        }

        auto try_add = [&](uint16_t l_lit, uint16_t r_lit, uint8_t cost, uint8_t depth, uint8_t vmask) {
            const uint16_t raw = static_cast<uint16_t>(decode_tt_lit(l_lit) & decode_tt_lit(r_lit));
            bool prod_neg = false;
            const uint16_t ctt = canon_tt(raw, prod_neg);
            auto& slots = table[ctt];

            // Only store recipes matching the minimum known cost for this function.
            if (slots[0].cost < cost) return;
            if (slots[0].cost == 0xFFu) {
                slots[0] = Npn4Recipe{l_lit, r_lit, cost, depth,
                                      static_cast<uint8_t>(prod_neg ? 1u : 0u), vmask, -1};
                by_cost[cost].push_back(ctt);
                return;
            }
            // Equal cost: keep up to 2 distinct recipes, preferring smaller depth in slot 0.
            if (slots[0].cost == cost) {
                if ((slots[0].left_lit == l_lit && slots[0].right_lit == r_lit) ||
                    (slots[0].left_lit == r_lit && slots[0].right_lit == l_lit)) {
                    return;
                }
                Npn4Recipe cand{l_lit, r_lit, cost, depth,
                                static_cast<uint8_t>(prod_neg ? 1u : 0u), vmask, -1};
                if (depth < slots[0].depth) {
                    slots[1] = slots[0];
                    slots[0] = cand;
                } else if (slots[1].cost == 0xFFu || depth < slots[1].depth) {
                    slots[1] = cand;
                }
            }
        };

        auto combine_levels = [&](uint8_t ca, uint8_t cb, uint8_t target_cost) {
            const auto& va = by_cost[ca];
            const auto& vb = by_cost[cb];
            const bool same = (ca == cb);
            for (size_t i = 0; i < va.size(); ++i) {
                const uint16_t ctt_a = va[i];
                const auto& ra = table[ctt_a][0];
                const size_t j_start = same ? (i + 1) : 0;
                for (size_t j = j_start; j < vb.size(); ++j) {
                    const uint16_t ctt_b = vb[j];
                    const auto& rb = table[ctt_b][0];
                    const uint8_t d  = static_cast<uint8_t>(std::max(ra.depth, rb.depth) + 1u);
                    const uint8_t vm = static_cast<uint8_t>(ra.var_mask | rb.var_mask);
                    for (uint16_t pa = 0; pa < 2u; ++pa) {
                        const uint16_t la = static_cast<uint16_t>((ctt_a << 1u) | pa);
                        for (uint16_t pb = 0; pb < 2u; ++pb) {
                            const uint16_t lb = static_cast<uint16_t>((ctt_b << 1u) | pb);
                            try_add(la, lb, target_cost, d, vm);
                        }
                    }
                }
            }
        };

        // Exact BFS over 1-, 2-, 3-, and 4-AND decompositions (< 2 ms once per process):
        // Cost 1: (0,0) -> 2-input AND/OR/NAND/NOR
        combine_levels(0, 0, 1);
        // Cost 2: (1,0) -> 3-input AND/OR, AOI21/OAI21
        combine_levels(1, 0, 2);
        // Cost 3: (1,1) balanced first (MUX2, XOR2, 4-AND/OR, AOI22/OAI22) then (2,0)
        combine_levels(1, 1, 3);
        combine_levels(2, 0, 3);
        // Cost 4: (2,1) balanced first (MAJ3, 3-input XOR/MUX variants) then (3,0)
        combine_levels(2, 1, 4);
        combine_levels(3, 0, 4);
    }
};

const Npn4Lib& get_npn4_lib() {
    static const Npn4Lib lib;
    return lib;
}

struct EvalResult {
    bool valid        = false;
    uint32_t new_ands = 0;
    uint32_t level    = 0;
};

/// Dry-run evaluate a recipe from `Npn4Lib` against `dst` using `dst.find_and` to count
/// the EXACT number of newly created AND nodes (reusing already-strashed nodes for free!)
/// and the resulting output AIG level.
EvalResult eval_recipe(const Npn4Lib& lib,
                       const Aig& dst,
                       uint16_t ctt,
                       uint8_t slot_idx,
                       const std::array<AigLit, 4>& leaves,
                       uint8_t num_leaves,
                       uint32_t max_new_ands) {
    struct LocalEntry {
        uint16_t ctt = 0;
        AigLit lit   = UINT32_MAX; // existing lit in dst, or UINT32_MAX if newly created
        uint32_t lvl = 0;
    };
    std::array<LocalEntry, 8> cache{};
    uint8_t cache_sz = 0;
    uint32_t new_ands = 0;

    auto eval_ctt = [&](uint16_t cur_ctt, uint8_t cur_slot, auto& self) -> std::pair<AigLit, uint32_t> {
        for (uint8_t i = 0; i < cache_sz; ++i) {
            if (cache[i].ctt == cur_ctt) return {cache[i].lit, cache[i].lvl};
        }
        const auto& r = lib.table[cur_ctt][cur_slot];
        if (r.cost == 0xFFu) return {UINT32_MAX, UINT32_MAX};
        if (r.cost == 0) {
            if (r.var_idx == -2) return {kConst0, 0};
            if (r.var_idx < 0 || static_cast<uint8_t>(r.var_idx) >= num_leaves) {
                return {UINT32_MAX, UINT32_MAX};
            }
            AigLit lv = leaves[static_cast<size_t>(r.var_idx)];
            AigLit ctt_lit = r.out_inv ? aig_neg(lv) : lv;
            return {ctt_lit, dst.node(aig_var(ctt_lit)).level};
        }

        const uint16_t l_ctt = static_cast<uint16_t>(r.left_lit >> 1u);
        const bool l_neg     = (r.left_lit & 1u) != 0u;
        const uint16_t r_ctt = static_cast<uint16_t>(r.right_lit >> 1u);
        const bool r_neg     = (r.right_lit & 1u) != 0u;

        auto [la, llvl] = self(l_ctt, 0, self);
        if (llvl == UINT32_MAX) return {UINT32_MAX, UINT32_MAX};
        auto [lb, rlvl] = self(r_ctt, 0, self);
        if (rlvl == UINT32_MAX) return {UINT32_MAX, UINT32_MAX};

        AigLit out_lit = UINT32_MAX;
        uint32_t out_lvl = 0;
        if (la != UINT32_MAX && lb != UINT32_MAX) {
            AigLit ela = l_neg ? aig_neg(la) : la;
            AigLit elb = r_neg ? aig_neg(lb) : lb;
            AigLit found = dst.find_and(ela, elb);
            if (found != UINT32_MAX) {
                out_lit = r.out_inv ? aig_neg(found) : found;
                out_lvl = dst.node(aig_var(out_lit)).level;
            }
        }
        if (out_lit == UINT32_MAX) {
            ++new_ands;
            if (new_ands > max_new_ands) return {UINT32_MAX, UINT32_MAX};
            out_lvl = std::max(llvl, rlvl) + 1u;
        }
        if (cache_sz < cache.size()) {
            cache[cache_sz++] = LocalEntry{cur_ctt, out_lit, out_lvl};
        }
        return {out_lit, out_lvl};
    };

    auto [_, lvl] = eval_ctt(ctt, slot_idx, eval_ctt);
    if (lvl == UINT32_MAX || new_ands > max_new_ands) return {};
    return EvalResult{true, new_ands, lvl};
}

/// Materialize a verified recipe from `Npn4Lib` inside `dst`.
AigLit build_recipe(const Npn4Lib& lib,
                    Aig& dst,
                    uint16_t ctt,
                    uint8_t slot_idx,
                    const std::array<AigLit, 4>& leaves) {
    std::array<std::pair<uint16_t, AigLit>, 8> cache{};
    uint8_t cache_sz = 0;

    auto build_ctt = [&](uint16_t cur_ctt, uint8_t cur_slot, auto& self) -> AigLit {
        for (uint8_t i = 0; i < cache_sz; ++i) {
            if (cache[i].first == cur_ctt) return cache[i].second;
        }
        const auto& r = lib.table[cur_ctt][cur_slot];
        if (r.cost == 0) {
            if (r.var_idx == -2) return kConst0;
            AigLit lv = leaves[static_cast<size_t>(r.var_idx)];
            return r.out_inv ? aig_neg(lv) : lv;
        }
        const uint16_t l_ctt = static_cast<uint16_t>(r.left_lit >> 1u);
        const bool l_neg     = (r.left_lit & 1u) != 0u;
        const uint16_t r_ctt = static_cast<uint16_t>(r.right_lit >> 1u);
        const bool r_neg     = (r.right_lit & 1u) != 0u;

        AigLit la = self(l_ctt, 0, self);
        AigLit lb = self(r_ctt, 0, self);
        if (l_neg) la = aig_neg(la);
        if (r_neg) lb = aig_neg(lb);
        AigLit prod = dst.make_and(la, lb);
        AigLit res  = r.out_inv ? aig_neg(prod) : prod;
        if (cache_sz < cache.size()) cache[cache_sz++] = {cur_ctt, res};
        return res;
    };

    return build_ctt(ctt, slot_idx, build_ctt);
}

/// Count nodes strictly owned by `root` (its MFFC inside `in`) up to `cut` leaves.
/// Zero heap allocations (stack-allocated visited array).
uint32_t estimate_mffc_size(const Aig& in,
                            uint32_t root,
                            const Cut& cut,
                            const std::vector<uint32_t>& fanouts) {
    std::array<uint32_t, 64> visited{};
    uint8_t vis_cnt = 0;

    auto is_leaf = [&](uint32_t v) -> bool {
        for (uint8_t i = 0; i < cut.size; ++i) {
            if (cut.leaves[i] == v) return true;
        }
        return false;
    };
    auto mark_visited = [&](uint32_t v) -> bool {
        for (uint8_t i = 0; i < vis_cnt; ++i) {
            if (visited[i] == v) return false;
        }
        if (vis_cnt < visited.size()) visited[vis_cnt++] = v;
        return true;
    };

    auto dfs = [&](uint32_t v, auto& self) -> uint32_t {
        if (v == 0 || in.node(v).is_pi || is_leaf(v)) return 0;
        if (v != root && fanouts[v] > 1) return 0;
        if (!mark_visited(v)) return 0;
        const AigNode& n = in.node(v);
        return 1u + self(aig_var(n.left), self) + self(aig_var(n.right), self);
    };
    return dfs(root, dfs);
}

} // namespace

Aig rewrite_4cut(const Aig& in, uint32_t* rewrites_out, bool zero_cost) {
    const Npn4Lib& npn4 = get_npn4_lib();
    auto cuts    = enumerate_cuts(in, 4, 10);
    auto fanouts = in.compute_fanouts();

    Aig out;
    std::vector<AigLit> map(in.num_nodes(), UINT32_MAX);
    map[0] = kConst0;
    for (uint32_t pi : in.pis()) {
        map[pi] = out.make_pi();
    }

    uint32_t rewrites = 0;

    for (uint32_t v = 1; v < in.num_nodes(); ++v) {
        const AigNode& node = in.node(v);
        if (node.is_pi) continue;

        AigLit nl = aig_is_neg(node.left) ? aig_neg(map[aig_var(node.left)])
                                          : map[aig_var(node.left)];
        AigLit nr = aig_is_neg(node.right) ? aig_neg(map[aig_var(node.right)])
                                           : map[aig_var(node.right)];

        // Baseline level if we keep the existing AND node (0 new ANDs if already strashed!).
        const AigLit existing_default = out.find_and(nl, nr);
        const uint32_t cur_lvl =
            (existing_default != UINT32_MAX)
                ? out.node(aig_var(existing_default)).level
                : (std::max(out.node(aig_var(nl)).level, out.node(aig_var(nr)).level) + 1u);

        bool has_best       = false;
        int best_gain       = -1; // mffc - new_ands
        uint32_t best_lvl   = cur_lvl;
        uint16_t best_ctt   = 0;
        bool best_neg       = false;
        uint8_t best_slot   = 0;
        std::array<AigLit, 4> best_leaves{};

        for (const auto& cut : cuts[v]) {
            if (cut.size == 1 && cut.leaves[0] == v) continue; // skip trivial cut
            const uint32_t mffc = estimate_mffc_size(in, v, cut, fanouts);
            if (mffc == 0) continue;

            const uint16_t raw_tt = static_cast<uint16_t>(cut.truth_table & 0xFFFFu);
            bool want_neg = false;
            const uint16_t ctt = canon_tt(raw_tt, want_neg);
            const auto& slots = npn4.table[ctt];
            if (slots[0].cost == 0xFFu) continue;

            const uint32_t max_allowed = zero_cost ? mffc : (mffc - 1u);
            const uint8_t allowed_vmask = static_cast<uint8_t>((1u << cut.size) - 1u);

            std::array<AigLit, 4> leaf_lits{};
            for (uint8_t i = 0; i < cut.size; ++i) {
                leaf_lits[i] = map[cut.leaves[i]];
            }

            for (uint8_t s = 0; s < Npn4Lib::kMaxRecipes; ++s) {
                if (slots[s].cost == 0xFFu) break;
                if ((slots[s].var_mask & ~allowed_vmask) != 0u) continue;
                // Even with maximal strash reuse, cost 0..4 recipes are fast to evaluate.
                auto ev = eval_recipe(npn4, out, ctt, s, leaf_lits, cut.size, max_allowed);
                if (!ev.valid) continue;

                const int gain = static_cast<int>(mffc) - static_cast<int>(ev.new_ands);
                if (gain < 0) continue;
                if (gain == 0 && (!zero_cost || ev.level >= cur_lvl)) continue;

                const bool better =
                    !has_best ||
                    (gain > best_gain) ||
                    (gain == best_gain && ev.level < best_lvl);
                if (better) {
                    has_best    = true;
                    best_gain   = gain;
                    best_lvl    = ev.level;
                    best_ctt    = ctt;
                    best_neg    = want_neg;
                    best_slot   = s;
                    best_leaves = leaf_lits;
                }
            }
        }

        if (has_best) {
            AigLit built = build_recipe(npn4, out, best_ctt, best_slot, best_leaves);
            map[v] = best_neg ? aig_neg(built) : built;
            ++rewrites;
        } else {
            map[v] = out.make_and(nl, nr);
        }
    }

    for (AigLit po : in.pos()) {
        AigLit m = map[aig_var(po)];
        out.add_po(aig_is_neg(po) ? aig_neg(m) : m);
    }

    if (rewrites_out) *rewrites_out = rewrites;
    return out.cleanup();
}

// ============================================================================
// 2B. 6-Input MFFC Algebraic Factoring / Support Reduction (`refactor_mffc`)
// ============================================================================

namespace {

inline constexpr std::array<uint64_t, 6> kVarTT6 = {
    0xAAAAAAAAAAAAAAAAULL,
    0xCCCCCCCCCCCCCCCCULL,
    0xF0F0F0F0F0F0F0F0ULL,
    0xFF00FF00FF00FF00ULL,
    0xFFFF0000FFFF0000ULL,
    0xFFFFFFFF00000000ULL,
};

inline uint64_t cofactor0_6(uint64_t tt, uint8_t var) {
    const uint64_t m0 = ~kVarTT6[var];
    const uint64_t lo = tt & m0;
    return lo | (lo << (1u << var));
}

inline uint64_t cofactor1_6(uint64_t tt, uint8_t var) {
    const uint64_t m1 = kVarTT6[var];
    const uint64_t hi = tt & m1;
    return hi | (hi >> (1u << var));
}

inline uint8_t support_mask_6(uint64_t tt, uint8_t num_vars) {
    uint8_t mask = 0;
    for (uint8_t i = 0; i < num_vars; ++i) {
        if (cofactor0_6(tt, i) != cofactor1_6(tt, i)) {
            mask |= static_cast<uint8_t>(1u << i);
        }
    }
    return mask;
}

/// Compress a 6-variable truth table whose true support has `k <= 4` variables (listed in `vars[0..k-1]`)
/// into a 16-bit truth table over those `k` variables.
inline uint16_t compress_to_tt16(uint64_t tt, const std::array<uint8_t, 4>& vars, uint8_t k) {
    uint16_t out = 0;
    for (uint32_t m = 0; m < 16u; ++m) {
        uint32_t idx6 = 0;
        for (uint8_t j = 0; j < k; ++j) {
            if ((m >> j) & 1u) idx6 |= (1u << vars[j]);
        }
        if ((tt >> idx6) & 1ULL) out |= static_cast<uint16_t>(1u << m);
    }
    return out;
}

struct FactorPlan {
    bool valid        = false;
    uint32_t new_ands = 0;
    // Sequence of algebraic wrappers peeled off before reaching the <=4-var Npn4Lib core:
    // op: 0 = AND (var_lit & inner), 1 = OR (var_lit | inner), 2 = XOR (var_lit ^ inner).
    struct PeelStep {
        uint8_t var_idx = 0;
        bool var_neg    = false;
        uint8_t op      = 0;
    };
    std::array<PeelStep, 4> peels{};
    uint8_t num_peels = 0;

    // <= 4-var core
    bool core_is_const  = false;
    bool core_const_val = false;
    uint16_t core_ctt   = 0;
    bool core_neg       = false;
    uint8_t core_slot   = 0;
    std::array<uint8_t, 4> core_vars{};
    uint8_t core_k      = 0;
};

FactorPlan plan_factor_6(const Npn4Lib& npn4,
                         const Aig& dst,
                         uint64_t tt,
                         const std::array<AigLit, 6>& leaf_lits,
                         uint8_t num_leaves,
                         uint32_t max_new_ands) {
    FactorPlan plan;
    uint32_t rem_budget = max_new_ands;

    while (true) {
        if (tt == 0ULL || tt == ~0ULL) {
            plan.valid          = true;
            plan.core_is_const  = true;
            plan.core_const_val = (tt != 0ULL);
            plan.new_ands       = max_new_ands - rem_budget;
            return plan;
        }

        const uint8_t smask = support_mask_6(tt, num_leaves);
        std::array<uint8_t, 4> active{};
        uint8_t ak = 0;
        uint8_t total_active = 0;
        for (uint8_t i = 0; i < num_leaves; ++i) {
            if ((smask >> i) & 1u) {
                if (ak < 4) active[ak++] = i;
                ++total_active;
            }
        }

        if (total_active <= 4) {
            const uint16_t tt16 = compress_to_tt16(tt, active, total_active);
            bool want_neg = false;
            const uint16_t ctt = canon_tt(tt16, want_neg);
            const auto& slots = npn4.table[ctt];
            if (slots[0].cost == 0xFFu) return {};

            std::array<AigLit, 4> core_lits{};
            for (uint8_t j = 0; j < total_active; ++j) core_lits[j] = leaf_lits[active[j]];
            const uint8_t allowed_vmask = static_cast<uint8_t>((1u << total_active) - 1u);

            bool found_slot = false;
            uint32_t best_core_ands = UINT32_MAX;
            uint8_t best_slot = 0;
            for (uint8_t s = 0; s < Npn4Lib::kMaxRecipes; ++s) {
                if (slots[s].cost == 0xFFu) break;
                if ((slots[s].var_mask & ~allowed_vmask) != 0u) continue;
                auto ev = eval_recipe(npn4, dst, ctt, s, core_lits, total_active, rem_budget);
                if (ev.valid && ev.new_ands < best_core_ands) {
                    best_core_ands = ev.new_ands;
                    best_slot      = s;
                    found_slot     = true;
                }
            }
            if (!found_slot) return {};

            plan.valid     = true;
            plan.new_ands  = (max_new_ands - rem_budget) + best_core_ands;
            plan.core_ctt  = ctt;
            plan.core_neg  = want_neg;
            plan.core_slot = best_slot;
            plan.core_vars = active;
            plan.core_k    = total_active;
            return plan;
        }

        // Support has 5 or 6 variables: look for an exact 1-AND algebraic factor!
        // Try variables in descending arrival-level order so late-arriving signals are placed
        // outermost (closest to the root), minimizing logic depth!
        if (rem_budget == 0 || plan.num_peels >= plan.peels.size()) return {};
        std::array<uint8_t, 6> order{};
        uint8_t ord_cnt = 0;
        for (uint8_t i = 0; i < num_leaves; ++i) {
            if ((smask >> i) & 1u) order[ord_cnt++] = i;
        }
        std::sort(order.begin(), order.begin() + ord_cnt, [&](uint8_t a, uint8_t b) {
            return dst.node(aig_var(leaf_lits[a])).level > dst.node(aig_var(leaf_lits[b])).level;
        });
        bool peeled = false;
        for (uint8_t oi = 0; oi < ord_cnt; ++oi) {
            const uint8_t i = order[oi];
            const uint64_t f0 = cofactor0_6(tt, i);
            const uint64_t f1 = cofactor1_6(tt, i);
            if (f0 == 0ULL) {
                plan.peels[plan.num_peels++] = {i, false, 0}; // x_i & f1
                tt = f1;
                --rem_budget;
                peeled = true;
                break;
            }
            if (f1 == 0ULL) {
                plan.peels[plan.num_peels++] = {i, true, 0}; // ~x_i & f0
                tt = f0;
                --rem_budget;
                peeled = true;
                break;
            }
            if (f0 == ~0ULL) {
                plan.peels[plan.num_peels++] = {i, true, 1}; // ~x_i | f1
                tt = f1;
                --rem_budget;
                peeled = true;
                break;
            }
            if (f1 == ~0ULL) {
                plan.peels[plan.num_peels++] = {i, false, 1}; // x_i | f0
                tt = f0;
                --rem_budget;
                peeled = true;
                break;
            }
            if (f0 == ~f1 && rem_budget >= 3) {
                plan.peels[plan.num_peels++] = {i, false, 2}; // x_i ^ f0
                tt = f0;
                rem_budget -= 3;
                peeled = true;
                break;
            }
        }
        if (!peeled) return {};
    }
}

AigLit build_factor_plan(const Npn4Lib& npn4,
                         Aig& dst,
                         const FactorPlan& plan,
                         const std::array<AigLit, 6>& leaf_lits) {
    AigLit cur = kConst0;
    if (plan.core_is_const) {
        cur = plan.core_const_val ? kConst1 : kConst0;
    } else {
        std::array<AigLit, 4> core_lits{};
        for (uint8_t j = 0; j < plan.core_k; ++j) core_lits[j] = leaf_lits[plan.core_vars[j]];
        AigLit built = build_recipe(npn4, dst, plan.core_ctt, plan.core_slot, core_lits);
        cur = plan.core_neg ? aig_neg(built) : built;
    }
    for (int i = static_cast<int>(plan.num_peels) - 1; i >= 0; --i) {
        const auto& st = plan.peels[static_cast<size_t>(i)];
        AigLit vl = st.var_neg ? aig_neg(leaf_lits[st.var_idx]) : leaf_lits[st.var_idx];
        if (st.op == 1)      cur = dst.make_or(vl, cur);
        else if (st.op == 2) cur = dst.make_xor(vl, cur);
        else                 cur = dst.make_and(vl, cur);
    }
    return cur;
}

} // namespace

Aig refactor_mffc(const Aig& in, uint32_t* refactors_out) {
    const Npn4Lib& npn4 = get_npn4_lib();
    auto fanouts = in.compute_fanouts();
    const uint32_t n = in.num_nodes();

    Aig out;
    std::vector<AigLit> map(n, UINT32_MAX);
    map[0] = kConst0;
    for (uint32_t pi : in.pis()) map[pi] = out.make_pi();

    uint32_t refactors = 0;

    for (uint32_t v = 1; v < n; ++v) {
        const AigNode& node = in.node(v);
        if (node.is_pi) continue;

        AigLit nl = aig_is_neg(node.left) ? aig_neg(map[aig_var(node.left)])
                                          : map[aig_var(node.left)];
        AigLit nr = aig_is_neg(node.right) ? aig_neg(map[aig_var(node.right)])
                                           : map[aig_var(node.right)];

        // Build a compact MFFC cone around `v` with <= 6 leaves and <= 16 internal nodes.
        std::array<uint32_t, 16> internal{};
        uint8_t int_cnt = 0;
        std::array<uint32_t, 8> leaves{};
        uint8_t leaf_cnt = 0;

        auto has_leaf = [&](uint32_t u) -> bool {
            for (uint8_t i = 0; i < leaf_cnt; ++i) if (leaves[i] == u) return true;
            return false;
        };
        auto add_leaf = [&](uint32_t u) {
            if (!has_leaf(u) && leaf_cnt < leaves.size()) leaves[leaf_cnt++] = u;
        };

        internal[int_cnt++] = v;
        add_leaf(aig_var(node.left));
        add_leaf(aig_var(node.right));

        // Greedily expand single-fanout AND leaves while keeping leaf_cnt <= 6 and int_cnt < 16.
        while (int_cnt < 16) {
            int expand_idx = -1;
            int best_delta = 100;
            for (uint8_t i = 0; i < leaf_cnt; ++i) {
                uint32_t lv = leaves[i];
                if (lv == 0 || in.node(lv).is_pi || fanouts[lv] > 1) continue;
                const AigNode& ln = in.node(lv);
                uint32_t c0 = aig_var(ln.left);
                uint32_t c1 = aig_var(ln.right);
                int added = (has_leaf(c0) ? 0 : 1) + ((c1 != c0 && !has_leaf(c1)) ? 1 : 0);
                int delta = added - 1;
                if (static_cast<int>(leaf_cnt) + delta <= 6 && delta < best_delta) {
                    best_delta = delta;
                    expand_idx = static_cast<int>(i);
                }
            }
            if (expand_idx < 0) break;

            uint32_t lv = leaves[static_cast<size_t>(expand_idx)];
            leaves[static_cast<size_t>(expand_idx)] = leaves[--leaf_cnt];
            internal[int_cnt++] = lv;
            const AigNode& ln = in.node(lv);
            add_leaf(aig_var(ln.left));
            add_leaf(aig_var(ln.right));
        }

        if (int_cnt >= 3 && leaf_cnt >= 1 && leaf_cnt <= 6) {
            // Sort internal nodes topologically (ascending node ID in AIG is topological!).
            std::sort(internal.begin(), internal.begin() + int_cnt);

            std::array<std::pair<uint32_t, uint64_t>, 24> tt_vals{};
            uint8_t tt_cnt = 0;
            for (uint8_t i = 0; i < leaf_cnt; ++i) {
                uint64_t val = (leaves[i] == 0) ? 0ULL : kVarTT6[i];
                tt_vals[tt_cnt++] = {leaves[i], val};
            }
            auto lookup_tt = [&](AigLit l) -> uint64_t {
                uint32_t var = aig_var(l);
                uint64_t val = 0ULL;
                for (uint8_t i = 0; i < tt_cnt; ++i) {
                    if (tt_vals[i].first == var) { val = tt_vals[i].second; break; }
                }
                return aig_is_neg(l) ? ~val : val;
            };
            uint64_t root_tt = 0ULL;
            for (uint8_t i = 0; i < int_cnt; ++i) {
                uint32_t u = internal[i];
                const AigNode& un = in.node(u);
                uint64_t tv = lookup_tt(un.left) & lookup_tt(un.right);
                tt_vals[tt_cnt++] = {u, tv};
                if (u == v) root_tt = tv;
            }

            std::array<AigLit, 6> leaf_lits{};
            for (uint8_t i = 0; i < leaf_cnt; ++i) leaf_lits[i] = map[leaves[i]];

            auto plan = plan_factor_6(npn4, out, root_tt, leaf_lits, leaf_cnt, int_cnt - 1u);
            if (plan.valid && plan.new_ands < int_cnt) {
                const uint32_t cur_lvl =
                    std::max(out.node(aig_var(nl)).level, out.node(aig_var(nr)).level) + 1u;
                AigLit built = build_factor_plan(npn4, out, plan, leaf_lits);
                // Preserve timing depth on deep cones (never worsen level on cones at depth >= 10).
                if (cur_lvl < 10u || out.node(aig_var(built)).level <= cur_lvl) {
                    map[v] = built;
                    ++refactors;
                    continue;
                }
            }
        }

        map[v] = out.make_and(nl, nr);
    }

    for (AigLit po : in.pos()) {
        AigLit m = map[aig_var(po)];
        out.add_po(aig_is_neg(po) ? aig_neg(m) : m);
    }
    if (refactors_out) *refactors_out = refactors;
    return out.cleanup();
}

// ============================================================================
// 3. Simulation-Guided SAT Sweeping (FRAIG — Small Exact & Large Local-Cone)
// ============================================================================

namespace {

struct SimSig {
    std::vector<uint64_t> words;

    bool operator==(const SimSig& o) const = default;
};

struct SimSigHash {
    size_t operator()(const SimSig& s) const {
        size_t h = 1469598103934665603ULL;
        for (uint64_t w : s.words) {
            h ^= static_cast<size_t>(w);
            h *= 1099511628211ULL;
        }
        return h;
    }
};

SimSig canonicalize_sig(const SimSig& raw, bool& inverted_out) {
    SimSig out = raw;
    inverted_out = (!out.words.empty() && (out.words[0] & 1ULL) != 0ULL);
    if (inverted_out) {
        for (uint64_t& w : out.words) w = ~w;
    }
    return out;
}

using FastSig4 = std::array<uint64_t, 4>;

struct FastSig4Hash {
    size_t operator()(const FastSig4& s) const {
        size_t h = 1469598103934665603ULL;
        for (uint64_t w : s) {
            h ^= static_cast<size_t>(w);
            h *= 1099511628211ULL;
        }
        return h;
    }
};

inline FastSig4 canon_fast_sig(const FastSig4& raw, bool& inv_out) {
    inv_out = (raw[0] & 1ULL) != 0ULL;
    if (!inv_out) return raw;
    return {~raw[0], ~raw[1], ~raw[2], ~raw[3]};
}

/// Bounded local-cone SAT proof inside `out`: proves `la == lb` over a depth-<=8, <=160-node
/// cone where frontier nodes become free SAT cutpoint variables (100% sound over-approximation!).
bool prove_local_cone_equiv(const Aig& g, AigLit la, AigLit lb) {
    if (la == lb) return true;
    if (la == aig_neg(lb)) return false;

    const uint32_t va = aig_var(la);
    const uint32_t vb = aig_var(lb);
    const bool const_check = (va == 0 || vb == 0);

    // Collect bounded fanin cone of va and vb (max depth 8, max 160 nodes total).
    constexpr uint32_t kMaxDepth = 8;
    constexpr size_t   kMaxNodes = 160;

    std::unordered_map<uint32_t, uint8_t> vis_a;
    std::unordered_map<uint32_t, uint8_t> vis_b;
    vis_a.reserve(128);
    vis_b.reserve(128);

    auto collect = [&](uint32_t root, std::unordered_map<uint32_t, uint8_t>& vis) {
        if (root == 0) return;
        std::vector<std::pair<uint32_t, uint8_t>> stk;
        stk.reserve(64);
        stk.push_back({root, 0});
        while (!stk.empty() && vis.size() < kMaxNodes) {
            auto [u, d] = stk.back();
            stk.pop_back();
            auto it = vis.find(u);
            if (it != vis.end() && it->second <= d) continue;
            vis[u] = d;
            if (d >= kMaxDepth || g.node(u).is_pi || u == 0) continue;
            const AigNode& un = g.node(u);
            stk.push_back({aig_var(un.left), static_cast<uint8_t>(d + 1)});
            stk.push_back({aig_var(un.right), static_cast<uint8_t>(d + 1)});
        }
    };

    collect(va, vis_a);
    collect(vb, vis_b);

    // Fast filter: two non-constant cones with zero shared nodes cannot be proven equivalent!
    if (!const_check) {
        bool has_shared = false;
        for (const auto& [u, _] : vis_a) {
            if (vis_b.contains(u)) { has_shared = true; break; }
        }
        if (!has_shared) return false;
    }

    auto sat = formal::make_cdcl_solver();
    const formal::Lit sat_true = sat->new_var();
    sat->add_clause({sat_true});
    const formal::Lit sat_false = -sat_true;

    std::unordered_map<uint32_t, formal::Lit> lmap;
    lmap.reserve(vis_a.size() + vis_b.size() + 4);
    lmap[0] = sat_false;

    auto encode = [&](uint32_t u, uint8_t d, auto& self) -> formal::Lit {
        if (auto it = lmap.find(u); it != lmap.end()) return it->second;
        formal::Lit y = sat->new_var();
        lmap.emplace(u, y);
        const bool in_cone = (vis_a.contains(u) || vis_b.contains(u));
        if (u != 0 && !g.node(u).is_pi && d < kMaxDepth && in_cone && lmap.size() < kMaxNodes + 16) {
            const AigNode& un = g.node(u);
            formal::Lit xl = self(aig_var(un.left), static_cast<uint8_t>(d + 1), self);
            formal::Lit xr = self(aig_var(un.right), static_cast<uint8_t>(d + 1), self);
            if (aig_is_neg(un.left)) xl = -xl;
            if (aig_is_neg(un.right)) xr = -xr;
            sat->add_clause({-y, xl});
            sat->add_clause({-y, xr});
            sat->add_clause({y, -xl, -xr});
        }
        return y;
    };

    formal::Lit fa = encode(va, 0, encode);
    formal::Lit fb = encode(vb, 0, encode);
    if (aig_is_neg(la)) fa = -fa;
    if (aig_is_neg(lb)) fb = -fb;

    formal::Lit diff = sat->new_var();
    sat->add_clause({-diff, fa, fb});
    sat->add_clause({-diff, -fa, -fb});
    sat->add_clause({diff, -fa, fb});
    sat->add_clause({diff, fa, -fb});

    return sat->solve({diff}, 24) == formal::SatStatus::Unsat;
}

Aig fraig_large(const Aig& in, uint32_t* merges_out) {
    const uint32_t n = in.num_nodes();
    std::mt19937_64 rng(0x9E3779B97F4A7C15ULL);
    std::vector<FastSig4> sigs(n);
    sigs[0] = {0ULL, 0ULL, 0ULL, 0ULL};

    for (uint32_t v = 1; v < n; ++v) {
        const AigNode& node = in.node(v);
        if (node.is_pi) {
            // Ensure bit 0 of word 0 is 0 for all-0 pattern, bit 1 is 1 for all-1 pattern!
            uint64_t w0 = (rng() & ~3ULL) | 2ULL;
            sigs[v] = {w0, rng(), rng(), rng()};
        } else {
            const uint32_t lv = aig_var(node.left);
            const uint32_t rv = aig_var(node.right);
            const uint64_t lm = aig_is_neg(node.left) ? ~0ULL : 0ULL;
            const uint64_t rm = aig_is_neg(node.right) ? ~0ULL : 0ULL;
            for (int w = 0; w < 4; ++w) {
                sigs[v][w] = (sigs[lv][w] ^ lm) & (sigs[rv][w] ^ rm);
            }
        }
    }

    std::unordered_map<FastSig4, std::vector<std::pair<uint32_t, bool>>, FastSig4Hash> classes;
    classes.reserve(n / 2);
    classes[{0ULL, 0ULL, 0ULL, 0ULL}].push_back({0u, false});

    Aig out;
    std::vector<AigLit> out_map(n, UINT32_MAX);
    out_map[0] = kConst0;
    uint32_t merges = 0;
    uint32_t sat_calls = 0;
    constexpr uint32_t kMaxSatCalls = 60000;

    for (uint32_t v = 1; v < n; ++v) {
        const AigNode& node = in.node(v);
        if (node.is_pi) {
            out_map[v] = out.make_pi();
            bool inv = false;
            classes[canon_fast_sig(sigs[v], inv)].push_back({v, inv});
            continue;
        }

        AigLit nl = aig_is_neg(node.left) ? aig_neg(out_map[aig_var(node.left)])
                                          : out_map[aig_var(node.left)];
        AigLit nr = aig_is_neg(node.right) ? aig_neg(out_map[aig_var(node.right)])
                                           : out_map[aig_var(node.right)];
        AigLit cand_out = out.make_and(nl, nr);

        bool inv_v = false;
        FastSig4 csig = canon_fast_sig(sigs[v], inv_v);
        auto& bucket = classes[csig];

        bool merged = false;
        const uint32_t cand_lvl = out.node(aig_var(cand_out)).level;
        const size_t max_checks = std::min<size_t>(bucket.size(), 3);
        for (size_t i = 0; i < max_checks; ++i) {
            const uint32_t rep  = bucket[i].first;
            const bool inv_rep  = bucket[i].second;
            const bool need_inv = (inv_v != inv_rep);
            const AigLit rep_out = need_inv ? aig_neg(out_map[rep]) : out_map[rep];

            if (rep_out == cand_out) {
                out_map[v] = rep_out;
                merged = true;
                break;
            }
            // Level-preserving FRAIG: never replace a shallow node with a deeper equivalent
            // (prevents un-balancing parallel-prefix adders / trees into serial chains!).
            if (out.node(aig_var(rep_out)).level > cand_lvl) continue;

            if (sat_calls < kMaxSatCalls) {
                ++sat_calls;
                if (prove_local_cone_equiv(out, cand_out, rep_out)) {
                    out_map[v] = rep_out;
                    merged = true;
                    ++merges;
                    break;
                }
            }
        }

        if (!merged) {
            out_map[v] = cand_out;
            if (bucket.size() < 4) {
                bucket.push_back({v, inv_v});
            } else if (!bucket.empty() && cand_lvl < out.node(aig_var(out_map[bucket[0].first])).level) {
                bucket[0] = {v, inv_v}; // prefer shallower representative for future merges
            }
        }
    }

    for (AigLit po : in.pos()) {
        AigLit m = out_map[aig_var(po)];
        out.add_po(aig_is_neg(po) ? aig_neg(m) : m);
    }
    if (merges_out) *merges_out = merges;
    return out.cleanup();
}

} // namespace

Aig fraig(const Aig& in, uint32_t sim_words, uint32_t* merges_out) {
    if (in.num_ands() > 4000) {
        return fraig_large(in, merges_out);
    }
    if (sim_words == 0) sim_words = 1;
    const uint32_t n = in.num_nodes();

    // 1. Parallel bit-vector simulation (sim_words * 64 random patterns).
    std::mt19937_64 rng(0x9E3779B97F4A7C15ULL);
    std::vector<SimSig> sigs(n);
    sigs[0].words.assign(sim_words, 0ULL);

    for (uint32_t v = 1; v < n; ++v) {
        sigs[v].words.resize(sim_words);
        const AigNode& node = in.node(v);
        if (node.is_pi) {
            for (uint32_t w = 0; w < sim_words; ++w) sigs[v].words[w] = rng();
        } else {
            const uint32_t lv = aig_var(node.left);
            const uint32_t rv = aig_var(node.right);
            const uint64_t lmask = aig_is_neg(node.left) ? ~0ULL : 0ULL;
            const uint64_t rmask = aig_is_neg(node.right) ? ~0ULL : 0ULL;
            for (uint32_t w = 0; w < sim_words; ++w) {
                sigs[v].words[w] = (sigs[lv].words[w] ^ lmask) & (sigs[rv].words[w] ^ rmask);
            }
        }
    }

    // 2. Persistent incremental CDCL SAT solver for proving candidate merges.
    auto sat = formal::make_cdcl_solver();
    const formal::Lit sat_true = sat->new_var();
    sat->add_clause({sat_true});
    const formal::Lit sat_false = -sat_true;

    std::vector<formal::Lit> sat_lit(n, 0);
    sat_lit[0] = sat_false;

    auto ensure_sat = [&](uint32_t v, auto& self) -> formal::Lit {
        if (sat_lit[v] != 0) return sat_lit[v];
        const AigNode& node = in.node(v);
        formal::Lit y = sat->new_var();
        sat_lit[v] = y;
        if (!node.is_pi) {
            formal::Lit a = self(aig_var(node.left), self);
            formal::Lit b = self(aig_var(node.right), self);
            if (aig_is_neg(node.left)) a = -a;
            if (aig_is_neg(node.right)) b = -b;
            // Tseitin AND: y <=> (a & b)
            sat->add_clause({-y, a});
            sat->add_clause({-y, b});
            sat->add_clause({y, -a, -b});
        }
        return y;
    };

    // Proves whether `va` == (inv ? ~vb : vb) across all PI assignments.
    auto prove_equiv = [&](uint32_t va, uint32_t vb, bool inv) -> bool {
        formal::Lit la = ensure_sat(va, ensure_sat);
        formal::Lit lb = ensure_sat(vb, ensure_sat);
        if (inv) lb = -lb;

        // Miter: diff <=> (la ^ lb)
        formal::Lit diff = sat->new_var();
        sat->add_clause({-diff, la, lb});
        sat->add_clause({-diff, -la, -lb});
        sat->add_clause({diff, -la, lb});
        sat->add_clause({diff, la, -lb});

        auto st = sat->solve({diff}, 50);
        if (st == formal::SatStatus::Unsat) {
            // Assert proven equivalence (la <=> lb) permanently to speed up future proofs.
            sat->add_clause({-la, lb});
            sat->add_clause({la, -lb});
            return true;
        }
        return false;
    };

    // 3. Sweep nodes in topological order, merging functionally identical nodes.
    std::unordered_map<SimSig, std::vector<std::pair<uint32_t, bool>>, SimSigHash> classes;
    {
        bool inv0 = false;
        classes[canonicalize_sig(sigs[0], inv0)].push_back({0u, inv0});
    }

    Aig out;
    std::vector<AigLit> out_map(n, UINT32_MAX);
    out_map[0] = kConst0;
    uint32_t merges = 0;

    for (uint32_t v = 1; v < n; ++v) {
        const AigNode& node = in.node(v);
        if (node.is_pi) {
            out_map[v] = out.make_pi();
            bool inv = false;
            classes[canonicalize_sig(sigs[v], inv)].push_back({v, inv});
            continue;
        }

        // First build structurally hashed equivalent in `out` from already-merged children.
        AigLit nl = aig_is_neg(node.left) ? aig_neg(out_map[aig_var(node.left)])
                                          : out_map[aig_var(node.left)];
        AigLit nr = aig_is_neg(node.right) ? aig_neg(out_map[aig_var(node.right)])
                                           : out_map[aig_var(node.right)];
        AigLit candidate_out = out.make_and(nl, nr);

        bool inv_v = false;
        SimSig csig = canonicalize_sig(sigs[v], inv_v);
        auto& bucket = classes[csig];

        bool merged = false;
        const size_t max_checks = std::min<size_t>(bucket.size(), 8);
        for (size_t i = 0; i < max_checks; ++i) {
            const uint32_t rep = bucket[i].first;
            const bool inv_rep = bucket[i].second;
            const bool need_inv = (inv_v != inv_rep);
            const AigLit rep_out = need_inv ? aig_neg(out_map[rep]) : out_map[rep];

            // Already structurally identical after child merges.
            if (rep_out == candidate_out) {
                out_map[v] = rep_out;
                merged = true;
                break;
            }

            if (prove_equiv(v, rep, need_inv)) {
                out_map[v] = rep_out;
                merged = true;
                ++merges;
                break;
            }
        }

        if (!merged) {
            out_map[v] = candidate_out;
            bucket.push_back({v, inv_v});
        }
    }

    for (AigLit po : in.pos()) {
        AigLit m = out_map[aig_var(po)];
        out.add_po(aig_is_neg(po) ? aig_neg(m) : m);
    }

    if (merges_out) *merges_out = merges;
    return out.cleanup();
}

// ============================================================================
// 4. Composite AIG Optimization Script
// ============================================================================

Aig optimize(const Aig& in, const AigOptConfig& cfg, AigOptStats* stats) {
    AigOptStats local;
    local.ands_before  = in.num_ands();
    local.depth_before = in.max_depth();

    Aig cur = in.cleanup();
    for (uint32_t iter = 0; iter < cfg.iterations; ++iter) {
        const uint32_t prev_ands  = cur.num_ands();
        const uint32_t prev_depth = cur.max_depth();

        if (cfg.run_balance) {
            Aig bal = balance(cur, false);
            if (cur.num_ands() <= 2000 || bal.num_ands() <= cur.num_ands() + (cur.num_ands() / 50)) {
                cur = std::move(bal);
            }
            if (cur.num_ands() > 2000 && cur.max_depth() >= 24) {
                Aig dbal = balance(cur, true);
                if (dbal.max_depth() < cur.max_depth() &&
                    dbal.num_ands() <= cur.num_ands() + (cur.num_ands() / 64)) {
                    cur = std::move(dbal);
                }
            }
        }
        if (cfg.run_rewrite) {
            uint32_t rw = 0;
            Aig cand = rewrite_4cut(cur, &rw, false);
            if (cand.num_ands() <= cur.num_ands()) {
                cur = std::move(cand);
                local.cut_rewrites += rw;
            }
        }
        if (cfg.run_refactor) {
            uint32_t rf = 0;
            Aig cand = refactor_mffc(cur, &rf);
            if (cand.num_ands() <= cur.num_ands()) {
                cur = std::move(cand);
                local.refactors += rf;
            }
        }
        if (cfg.run_fraig && (cur.num_ands() <= 4000 || iter <= 1)) {
            uint32_t mg = 0;
            Aig cand = fraig(cur, cfg.fraig_sim_words, &mg);
            if (cand.num_ands() <= cur.num_ands()) {
                cur = std::move(cand);
                local.fraig_merges += mg;
            }
        }
        if (cfg.run_balance) {
            Aig bal = balance(cur, false);
            if (cur.num_ands() <= 2000 || bal.num_ands() <= cur.num_ands() + (cur.num_ands() / 50)) {
                cur = std::move(bal);
            }
        }
        if (cfg.run_rewrite) {
            uint32_t rwz = 0;
            Aig cand = rewrite_4cut(cur, &rwz, true);
            if (cand.num_ands() < cur.num_ands() ||
                (cand.num_ands() <= cur.num_ands() + (cur.num_ands() / 200) &&
                 cand.max_depth() < cur.max_depth())) {
                cur = std::move(cand);
                local.cut_rewrites += rwz;
            }
        }

        if (cur.num_ands() == prev_ands && cur.max_depth() == prev_depth) break;
    }

    local.ands_after  = cur.num_ands();
    local.depth_after = cur.max_depth();
    if (stats) *stats = local;
    return cur;
}

} // namespace neo::aig
