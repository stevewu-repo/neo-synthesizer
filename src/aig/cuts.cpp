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

#include "neo/aig/cuts.hpp"

#include <algorithm>

namespace neo::aig {

namespace {

inline constexpr std::array<uint32_t, 5> kElemTT = {
    0xAAAAAAAAu, 0xCCCCCCCCu, 0xF0F0F0F0u, 0xFF00FF00u, 0xFFFF0000u
};

/// Expand 32-bit truth table `tt` defined over `src` leaves into the larger sorted leaf set `dst`.
uint32_t expand_tt(uint32_t tt, const Cut& src, const Cut& dst) {
    // Map each leaf index i in src to its position pos[i] in dst.
    std::array<uint8_t, kMaxCutSize> pos{};
    for (uint8_t i = 0; i < src.size; ++i) {
        for (uint8_t j = 0; j < dst.size; ++j) {
            if (dst.leaves[j] == src.leaves[i]) {
                pos[i] = j;
                break;
            }
        }
    }

    uint32_t out = 0;
    const uint32_t limit = (dst.size <= 4) ? 16u : 32u;
    for (uint32_t m = 0; m < limit; ++m) {
        uint32_t sub = 0;
        for (uint8_t i = 0; i < src.size; ++i) {
            if ((m >> pos[i]) & 1u) sub |= (1u << i);
        }
        if ((tt >> sub) & 1u) out |= (1u << m);
    }
    if (dst.size <= 4) out |= (out << 16);
    return out;
}

/// Returns true if `a` is a subset of `b` (meaning `a` dominates `b`).
bool is_subset(const Cut& a, const Cut& b) {
    if (a.size > b.size) return false;
    uint8_t ia = 0, ib = 0;
    while (ia < a.size && ib < b.size) {
        if (a.leaves[ia] == b.leaves[ib]) {
            ++ia;
            ++ib;
        } else if (a.leaves[ia] > b.leaves[ib]) {
            ++ib;
        } else {
            return false;
        }
    }
    return ia == a.size;
}

/// Merge two sorted cuts into `out` if their union has <= k leaves.
bool merge_cuts(const Cut& a, const Cut& b, uint32_t k, Cut& out) {
    uint8_t ia = 0, ib = 0, sz = 0;
    while (ia < a.size || ib < b.size) {
        uint32_t next_v = 0;
        if (ia < a.size && (ib >= b.size || a.leaves[ia] < b.leaves[ib])) {
            next_v = a.leaves[ia++];
        } else if (ib < b.size && (ia >= a.size || b.leaves[ib] < a.leaves[ia])) {
            next_v = b.leaves[ib++];
        } else {
            next_v = a.leaves[ia++];
            ++ib;
        }
        if (sz >= k) return false;
        out.leaves[sz++] = next_v;
    }
    out.size = sz;
    return true;
}

void insert_cut_dominance(CutSet& set, const Cut& cand) {
    // Discard if dominated by an existing cut.
    for (const auto& existing : set) {
        if (is_subset(existing, cand)) return;
    }
    // Remove any existing cuts dominated by cand.
    size_t write = 0;
    for (size_t i = 0; i < set.size(); ++i) {
        if (!is_subset(cand, set[i])) {
            set[write++] = set[i];
        }
    }
    set.resize(write);
    set.push_back(cand);
}

} // namespace

std::vector<CutSet> enumerate_cuts(const Aig& aig, uint32_t k, uint32_t max_cuts_per_node) {
    if (k > kMaxCutSize) k = kMaxCutSize;

    const uint32_t n = aig.num_nodes();
    std::vector<CutSet> all_cuts(n);

    // Node 0: constant 0
    {
        Cut c;
        c.size = 0;
        c.truth_table = 0x0000u;
        all_cuts[0].push_back(c);
    }

    for (uint32_t v = 1; v < n; ++v) {
        const AigNode& node = aig.node(v);
        Cut trivial;
        trivial.leaves[0] = v;
        trivial.size = 1;
        trivial.truth_table = kElemTT[0];

        if (node.is_pi) {
            all_cuts[v].push_back(trivial);
            continue;
        }

        const uint32_t lv = aig_var(node.left);
        const uint32_t rv = aig_var(node.right);
        const bool lneg   = aig_is_neg(node.left);
        const bool rneg   = aig_is_neg(node.right);

        CutSet merged;
        for (const auto& cl : all_cuts[lv]) {
            for (const auto& cr : all_cuts[rv]) {
                Cut u;
                if (!merge_cuts(cl, cr, k, u)) continue;
                uint32_t ttl = expand_tt(cl.truth_table, cl, u);
                uint32_t ttr = expand_tt(cr.truth_table, cr, u);
                if (lneg) ttl = ~ttl;
                if (rneg) ttr = ~ttr;
                u.truth_table = ttl & ttr;
                insert_cut_dominance(merged, u);
            }
        }

        // Prefer smaller cuts first, cap to max_cuts_per_node - 1, then keep trivial cut.
        std::sort(merged.begin(), merged.end(),
                  [](const Cut& a, const Cut& b) { return a.size < b.size; });
        if (merged.size() + 1 > max_cuts_per_node) {
            merged.resize(max_cuts_per_node - 1);
        }
        merged.push_back(trivial);
        all_cuts[v] = std::move(merged);
    }

    return all_cuts;
}

} // namespace neo::aig
