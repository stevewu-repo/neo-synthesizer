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

#include "neo/formal/guidance.hpp"
#include "neo/passes/pass.hpp"
#include "neo/tech/liberty.hpp"

#include <cstdint>
#include <string>
#include <unordered_set>

namespace neo::passes {

enum class TechmapObjective : uint8_t {
    Area,
    Delay,
};

struct TechmapConfig {
    TechmapObjective objective = TechmapObjective::Area;
    bool run_aig_opt        = true;
    bool map_adders         = true;
    bool infer_clock_gating = false;
    uint32_t min_icg_fanout = 4;
    // Maximum flops driven by one ICG cell (also bounded dynamically by the chosen ICG's
    // Liberty `max_capacitance` in techmap.cpp); 96 matches DC's 1-ICG-per-entry packing on
    // 32..80-bit CAM/TLB/trie banks instead of splitting them into 2-3 smaller ICGs.
    uint32_t max_icg_fanout = 96;
    uint32_t max_cuts_per_node = 12;
    /// When > 0.0, run Delay-optimal Pass 0 + Required-Time-Constrained Exact-Area recovery
    /// (maps critical cones for minimum delay and non-critical cones for minimum exact area).
    double target_delay_ns = 0.0;
    /// Use hybrid berkeley-abc backend for AIG optimization + &dch/&nf techmapping
    /// (preserves Neo's FA1 Wallace trees, SRAM macros, OPT-1206, ICG banks, and .svf).
    /// Automatically falls back to Neo's native engine if the ABC binary is unavailable.
    bool use_abc = false;
    std::string abc_bin;
    /// Optional Pass-1 STA critical endpoint keys (`"PO:..."`, `"BB:..."`, `"DFF:..."`) for
    /// slack-partitioned ABC mapping: critical cones run depth-preserving `BalancedFast`, while
    /// positive-slack cones run full multi-pass `AreaAggressive` compaction!
    std::unordered_set<std::string> critical_endpoints;
};

struct TechmapStats {
    uint32_t aig_ands_before   = 0;
    uint32_t aig_ands_after    = 0;
    uint32_t mapped_comb_cells = 0;
    uint32_t mapped_seq_cells  = 0;
    uint32_t mapped_icg_cells  = 0;
    uint32_t mapped_fa_cells   = 0;
    uint32_t mapped_ha_cells   = 0;
    uint32_t qn_invs_absorbed  = 0;
    uint32_t seq_invs_pushed   = 0;
    uint32_t abc_crit_pos      = 0;
    uint32_t abc_area_pos      = 0;
    double total_area          = 0.0;
    bool used_abc              = false;
};

/// Maps generic 1-bit gate netlists onto ASIC standard cells from a Liberty (.lib)
/// library using 4-cut truth-table matching and area-flow / delay dynamic programming.
class TechmapPass final : public IPass {
public:
    TechmapPass(const tech::LibertyLibrary& lib,
                TechmapConfig cfg = {},
                formal::GuidanceLog* guidance = nullptr)
        : lib_(lib), cfg_(cfg), guidance_(guidance) {}

    std::string_view name() const override { return "techmap"; }
    PassResult run(ir::Design& design) override;

    const TechmapStats& last_stats() const { return last_stats_; }

private:
    const tech::LibertyLibrary& lib_;
    TechmapConfig cfg_;
    formal::GuidanceLog* guidance_ = nullptr;
    TechmapStats last_stats_;
};

} // namespace neo::passes
