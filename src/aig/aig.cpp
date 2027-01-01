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

#include "neo/aig/aig.hpp"

#include <algorithm>
#include <functional>

namespace neo::aig {

Aig::Aig() {
    // Node 0 is always constant 0.
    nodes_.push_back(AigNode{kConst0, kConst0, 0, false});
}

AigLit Aig::make_pi() {
    const uint32_t id = static_cast<uint32_t>(nodes_.size());
    nodes_.push_back(AigNode{kConst0, kConst0, 0, true});
    pis_.push_back(id);
    return aig_pos(id);
}

uint32_t Aig::add_po(AigLit lit) {
    const uint32_t idx = static_cast<uint32_t>(pos_.size());
    pos_.push_back(lit);
    return idx;
}

AigLit Aig::find_and(AigLit a, AigLit b) const {
    if (a == kConst0 || b == kConst0) return kConst0;
    if (a == kConst1) return b;
    if (b == kConst1) return a;
    if (a == b) return a;
    if (a == aig_neg(b)) return kConst0;

    if (!aig_is_neg(a)) {
        const AigNode& na = nodes_[aig_var(a)];
        if (na.is_and()) {
            if (b == na.left || b == na.right) return a;
            if (b == aig_neg(na.left) || b == aig_neg(na.right)) return kConst0;
        }
    } else if (nodes_[aig_var(a)].is_and()) {
        const AigNode& na = nodes_[aig_var(a)];
        if (b == aig_neg(na.left) || b == aig_neg(na.right)) return b;
    }
    if (!aig_is_neg(b)) {
        const AigNode& nb = nodes_[aig_var(b)];
        if (nb.is_and()) {
            if (a == nb.left || a == nb.right) return b;
            if (a == aig_neg(nb.left) || a == aig_neg(nb.right)) return kConst0;
        }
    } else if (nodes_[aig_var(b)].is_and()) {
        const AigNode& nb = nodes_[aig_var(b)];
        if (a == aig_neg(nb.left) || a == aig_neg(nb.right)) return a;
    }

    if (a > b) std::swap(a, b);
    auto it = strash_.find(pair_key(a, b));
    if (it != strash_.end()) return aig_pos(it->second);
    return UINT32_MAX;
}

AigLit Aig::make_and(AigLit a, AigLit b) {
    // 1-level algebraic identities
    if (a == kConst0 || b == kConst0) return kConst0;
    if (a == kConst1) return b;
    if (b == kConst1) return a;
    if (a == b) return a;
    if (a == aig_neg(b)) return kConst0;

    // 2-level local absorption / contradiction rules (Brummayer-Biere complete 2-level rules)
    const bool a_is_and = nodes_[aig_var(a)].is_and();
    const bool b_is_and = nodes_[aig_var(b)].is_and();

    if (!aig_is_neg(a) && a_is_and) {
        const AigNode& na = nodes_[aig_var(a)];
        if (b == na.left || b == na.right) return a;
        if (b == aig_neg(na.left) || b == aig_neg(na.right)) return kConst0;
    }
    if (!aig_is_neg(b) && b_is_and) {
        const AigNode& nb = nodes_[aig_var(b)];
        if (a == nb.left || a == nb.right) return b;
        if (a == aig_neg(nb.left) || a == aig_neg(nb.right)) return kConst0;
    }

    // 2-level complementary absorption & dual absorption:
    //   ~(x & y) & x  == ~y & x
    //   ~(x & y) & ~x == ~x
    if (aig_is_neg(a) && a_is_and) {
        const AigNode& na = nodes_[aig_var(a)];
        if (b == na.left) return make_and(aig_neg(na.right), b);
        if (b == na.right) return make_and(aig_neg(na.left), b);
        if (b == aig_neg(na.left) || b == aig_neg(na.right)) return b;
    }
    if (aig_is_neg(b) && b_is_and) {
        const AigNode& nb = nodes_[aig_var(b)];
        if (a == nb.left) return make_and(a, aig_neg(nb.right));
        if (a == nb.right) return make_and(a, aig_neg(nb.left));
        if (a == aig_neg(nb.left) || a == aig_neg(nb.right)) return a;
    }

    // 2-level pairs where both operands are AND nodes
    if (a_is_and && b_is_and) {
        const AigNode& na = nodes_[aig_var(a)];
        const AigNode& nb = nodes_[aig_var(b)];
        const bool na_neg = aig_is_neg(a);
        const bool nb_neg = aig_is_neg(b);

        if (!na_neg && !nb_neg) {
            // (x & y) & (~x & v) == 0
            if (na.left == aig_neg(nb.left) || na.left == aig_neg(nb.right) ||
                na.right == aig_neg(nb.left) || na.right == aig_neg(nb.right)) {
                return kConst0;
            }
        } else if (!na_neg && nb_neg) {
            // (x & y) & ~(~x & v) == (x & y)
            if (na.left == aig_neg(nb.left) || na.left == aig_neg(nb.right) ||
                na.right == aig_neg(nb.left) || na.right == aig_neg(nb.right)) {
                return a;
            }
        } else if (na_neg && !nb_neg) {
            // ~(~u & y) & (u & v) == (u & v)
            if (nb.left == aig_neg(na.left) || nb.left == aig_neg(na.right) ||
                nb.right == aig_neg(na.left) || nb.right == aig_neg(na.right)) {
                return b;
            }
        } else {
            // Resolution: ~(x & y) & ~(~x & y) == ~y
            if ((na.left == aig_neg(nb.left) && na.right == nb.right) ||
                (na.left == aig_neg(nb.right) && na.right == nb.left)) {
                return aig_neg(na.right);
            }
            if ((na.right == aig_neg(nb.left) && na.left == nb.right) ||
                (na.right == aig_neg(nb.right) && na.left == nb.left)) {
                return aig_neg(na.left);
            }
        }
    }

    // Canonical operand order for structural hashing
    if (a > b) std::swap(a, b);

    const uint64_t key = pair_key(a, b);
    auto it = strash_.find(key);
    if (it != strash_.end()) {
        return aig_pos(it->second);
    }

    const uint32_t id = static_cast<uint32_t>(nodes_.size());
    const uint32_t lvl = std::max(nodes_[aig_var(a)].level, nodes_[aig_var(b)].level) + 1;
    nodes_.push_back(AigNode{a, b, lvl, false});
    strash_.emplace(key, id);
    return aig_pos(id);
}

AigLit Aig::make_xor(AigLit a, AigLit b) {
    if (a == kConst0) return b;
    if (b == kConst0) return a;
    if (a == kConst1) return aig_neg(b);
    if (b == kConst1) return aig_neg(a);
    if (a == b) return kConst0;
    if (a == aig_neg(b)) return kConst1;
    // a ^ b = (a | b) & ~(a & b) = ~(~a & ~b) & ~(a & b)
    AigLit n_ab   = aig_neg(make_and(a, b));
    AigLit n_nanb = aig_neg(make_and(aig_neg(a), aig_neg(b)));
    return make_and(n_ab, n_nanb);
}

AigLit Aig::make_mux(AigLit a, AigLit b, AigLit s) {
    // s ? b : a
    if (s == kConst0) return a;
    if (s == kConst1) return b;
    if (a == b) return a;
    if (a == kConst0) return make_and(s, b);
    if (b == kConst0) return make_and(aig_neg(s), a);
    if (a == kConst1) return make_or(aig_neg(s), b);
    if (b == kConst1) return make_or(s, a);
    if (a == aig_neg(b)) return make_xor(s, a);
    AigLit t1 = make_and(s, b);
    AigLit t0 = make_and(aig_neg(s), a);
    return make_or(t1, t0);
}

Aig Aig::cleanup() const {
    Aig out;
    std::vector<AigLit> map(nodes_.size(), UINT32_MAX);
    map[0] = kConst0;

    // Preserve exact PI order.
    for (uint32_t pi_var : pis_) {
        map[pi_var] = out.make_pi();
    }

    std::function<AigLit(AigLit)> rebuild = [&](AigLit lit) -> AigLit {
        const uint32_t v = aig_var(lit);
        const bool neg   = aig_is_neg(lit);
        if (map[v] == UINT32_MAX) {
            const AigNode& n = nodes_[v];
            AigLit nl = rebuild(n.left);
            AigLit nr = rebuild(n.right);
            map[v] = out.make_and(nl, nr);
        }
        return neg ? aig_neg(map[v]) : map[v];
    };

    for (AigLit po : pos_) {
        out.add_po(rebuild(po));
    }
    return out;
}

uint32_t Aig::num_ands() const {
    uint32_t count = 0;
    for (uint32_t i = 1; i < nodes_.size(); ++i) {
        if (nodes_[i].is_and()) ++count;
    }
    return count;
}

uint32_t Aig::max_depth() const {
    uint32_t d = 0;
    for (AigLit po : pos_) {
        d = std::max(d, nodes_[aig_var(po)].level);
    }
    return d;
}

std::vector<uint32_t> Aig::compute_fanouts() const {
    std::vector<uint32_t> refs(nodes_.size(), 0);
    for (uint32_t i = 1; i < nodes_.size(); ++i) {
        if (nodes_[i].is_and()) {
            ++refs[aig_var(nodes_[i].left)];
            ++refs[aig_var(nodes_[i].right)];
        }
    }
    for (AigLit po : pos_) {
        ++refs[aig_var(po)];
    }
    return refs;
}

} // namespace neo::aig
