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

#include <cstdint>

namespace neo::aig {

struct AigOptConfig {
    bool run_balance  = true;
    bool run_rewrite  = true;
    bool run_refactor = true;
    bool run_fraig    = true;
    uint32_t iterations = 2;
    uint32_t fraig_sim_words = 4; // 4 * 64 = 256 random parallel simulation patterns
};

struct AigOptStats {
    uint32_t ands_before  = 0;
    uint32_t ands_after   = 0;
    uint32_t depth_before = 0;
    uint32_t depth_after  = 0;
    uint32_t fraig_merges = 0;
    uint32_t cut_rewrites = 0;
    uint32_t refactors    = 0;
};

/// Arrival-aware algebraic AND-tree and XOR-tree balancing (minimizes logic depth).
Aig balance(const Aig& in, bool cross_shared_deep = false);

/// DAG-aware local 4-cut truth-table rewriting using a precomputed exact 0..4-AND
/// library and structural-hash reuse. When `zero_cost` is true, also accepts
/// equal-AND-cost rewrites that strictly reduce logic depth.
Aig rewrite_4cut(const Aig& in, uint32_t* rewrites_out = nullptr, bool zero_cost = false);

/// 6-input MFFC algebraic factoring & support reduction (simplifies 5- and 6-input cones).
Aig refactor_mffc(const Aig& in, uint32_t* refactors_out = nullptr);

/// Simulation-guided SAT sweeping (FRAIG) powered by Neo's CDCL SAT solver.
/// Uses full-cone incremental SAT on small AIGs (<= 4k ANDs) and bounded local-cone SAT
/// on large SoC AIGs (100k-500k+ ANDs) to prove and merge functionally equivalent nodes.
Aig fraig(const Aig& in, uint32_t sim_words = 4, uint32_t* merges_out = nullptr);

/// Full AIG optimization script: balance -> rewrite_4cut -> fraig -> balance.
Aig optimize(const Aig& in, const AigOptConfig& cfg = {}, AigOptStats* stats = nullptr);

} // namespace neo::aig
