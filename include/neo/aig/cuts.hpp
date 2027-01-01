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

#include "neo/aig/aig.hpp"

#include <array>
#include <cstdint>
#include <vector>

namespace neo::aig {

inline constexpr uint32_t kMaxCutSize = 5;

/// A K-feasible cut (K <= 5) of an AIG node, storing sorted leaf node IDs
/// and the exact 32-bit truth table of the node in terms of those leaves.
///
/// Elementary leaf truth tables:
///   leaf[0] -> 0xAAAAAAAA, leaf[1] -> 0xCCCCCCCC, leaf[2] -> 0xF0F0F0F0,
///   leaf[3] -> 0xFF00FF00, leaf[4] -> 0xFFFF0000
struct Cut {
    std::array<uint32_t, kMaxCutSize> leaves{};
    uint8_t size = 0;
    uint32_t truth_table = 0;

    bool operator==(const Cut& other) const {
        if (size != other.size) return false;
        for (uint8_t i = 0; i < size; ++i) {
            if (leaves[i] != other.leaves[i]) return false;
        }
        return true;
    }
};

using CutSet = std::vector<Cut>;

/// Enumerate up to `max_cuts_per_node` K-feasible cuts (K <= 5) for every node
/// in `aig`, with dominance pruning and exact 32-bit truth tables.
/// Shared by both AIG rewriting and Liberty ASIC standard-cell technology mapping.
std::vector<CutSet> enumerate_cuts(const Aig& aig,
                                   uint32_t k = kMaxCutSize,
                                   uint32_t max_cuts_per_node = 8);

} // namespace neo::aig
