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

#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace neo::aig {

/// Encoded AIG literal: (node_id << 1) | inverted.
/// Node 0 is always constant 0 => lit 0 = const 0, lit 1 = const 1.
using AigLit = uint32_t;

inline constexpr AigLit kConst0 = 0u;
inline constexpr AigLit kConst1 = 1u;

inline constexpr uint32_t aig_var(AigLit lit) { return lit >> 1u; }
inline constexpr bool aig_is_neg(AigLit lit) { return (lit & 1u) != 0u; }
inline constexpr AigLit aig_neg(AigLit lit) { return lit ^ 1u; }
inline constexpr AigLit aig_pos(uint32_t var) { return var << 1u; }
inline constexpr AigLit aig_make_lit(uint32_t var, bool neg) { return (var << 1u) | (neg ? 1u : 0u); }
inline constexpr bool aig_is_const(AigLit lit) { return aig_var(lit) == 0u; }

struct AigNode {
    AigLit left  = kConst0;
    AigLit right = kConst0;
    uint32_t level = 0;
    bool is_pi = false;

    bool is_const() const { return !is_pi && left == kConst0 && right == kConst0; }
    bool is_and() const { return !is_pi && !(left == kConst0 && right == kConst0); }
};

/// Compact, structurally hashed And-Inverter Graph (AIG).
/// All combinational logic is represented using 2-input AND nodes + 1-bit edge inversions.
class Aig {
public:
    Aig();

    /// Create a new primary input (or DFF Q cutpoint) and return its positive literal.
    AigLit make_pi();

    /// Register a primary output (or DFF D cutpoint) literal.
    uint32_t add_po(AigLit lit);

    /// Structurally hashed 2-input AND with 1- and 2-level algebraic simplification.
    AigLit make_and(AigLit a, AigLit b);

    /// Read-only lookup: returns the existing literal if `a & b` simplifies to a constant/operand
    /// or already exists in the structural hash table (0 new AND nodes); otherwise `UINT32_MAX`.
    AigLit find_and(AigLit a, AigLit b) const;

    /// Derived combinational builders (all lowered to strashed AND + edge inversion).
    AigLit make_not(AigLit a) const { return aig_neg(a); }
    AigLit make_or(AigLit a, AigLit b) { return aig_neg(make_and(aig_neg(a), aig_neg(b))); }
    AigLit make_nand(AigLit a, AigLit b) { return aig_neg(make_and(a, b)); }
    AigLit make_nor(AigLit a, AigLit b) { return make_and(aig_neg(a), aig_neg(b)); }
    AigLit make_xor(AigLit a, AigLit b);
    AigLit make_xnor(AigLit a, AigLit b) { return aig_neg(make_xor(a, b)); }
    AigLit make_mux(AigLit a, AigLit b, AigLit s); // s ? b : a

    /// Rebuild a clean, compacted AIG containing only nodes reachable from POs.
    Aig cleanup() const;

    const std::vector<AigNode>& nodes() const { return nodes_; }
    const AigNode& node(uint32_t var) const { return nodes_[var]; }
    const std::vector<uint32_t>& pis() const { return pis_; }
    const std::vector<AigLit>& pos() const { return pos_; }
    std::vector<AigLit>& mutable_pos() { return pos_; }

    uint32_t num_nodes() const { return static_cast<uint32_t>(nodes_.size()); }
    uint32_t num_pis() const { return static_cast<uint32_t>(pis_.size()); }
    uint32_t num_pos() const { return static_cast<uint32_t>(pos_.size()); }
    uint32_t num_ands() const;
    uint32_t max_depth() const;

    /// Compute fanout reference counts for every node (including PO references).
    std::vector<uint32_t> compute_fanouts() const;

private:
    static uint64_t pair_key(AigLit a, AigLit b) {
        return (static_cast<uint64_t>(a) << 32) | static_cast<uint64_t>(b);
    }

    std::vector<AigNode> nodes_;
    std::vector<uint32_t> pis_;
    std::vector<AigLit> pos_;
    std::unordered_map<uint64_t, uint32_t> strash_;
};

} // namespace neo::aig
