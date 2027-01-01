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
#include "neo/ir/module.hpp"
#include "neo/tech/liberty.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace neo::tech {

enum class AbcEffortMode : uint8_t {
    /// Standard fast choice-based mapping (`&dch -f; &nf -D 0.80`).
    Default,
    /// Depth-preserving timing-champion mapping for critical cones (`balance; &synch2 -f; &nf -D 0.78`).
    BalancedFast,
    /// Aggressive multi-pass boolean/GIA area compaction for positive-slack cones
    /// (`resyn2 + resub -K 8 + &dc2 + &syn2 -R 30 + &dch + &nf -D 0.95`).
    AreaAggressive,
};

struct AbcMapConfig {
    /// Path to ABC executable (if empty, auto-discovered via NEO_ABC_BIN / build dir / PATH).
    std::string abc_bin;
    /// Target combinational delay in ns (<= 0.0 means area-focused mapping).
    double target_delay_ns = 0.0;
    /// Run structural choices (`&dch -f` / `&synch2 -f`) before `&nf` mapping.
    bool use_choices = true;
    /// High-effort mode (`compile_ultra`).
    bool high_effort = true;
    /// Optimization profile for slack-partitioned mapping.
    AbcEffortMode effort_mode = AbcEffortMode::Default;
    /// Restrict `.genlib` to fast low-stack <=3-input cells (Liberty-measured delay within
    /// `1.95x` of the fastest 2-input inverting gate) for closed-loop critical-window remapping.
    bool fast_cells_only = false;
    /// Optional explicit delay margin multiplier for `.constr` & `&nf -D` (<= 0 uses mode default).
    double delay_margin_override = 0.0;
    /// Keep temporary files on disk for debugging (deleted automatically when false).
    bool keep_temp_files = false;
};

struct AbcMapResult {
    bool ok = false;
    std::string error;
    std::vector<ir::SigBit> po_drivers;
    uint32_t aig_ands_after    = 0;
    uint32_t mapped_comb_cells = 0;
    double mapped_area         = 0.0;
};

/// Locate an executable ABC binary (explicit path, env NEO_ABC_BIN, compile-time path, or PATH).
std::string find_abc_binary(const std::string& explicit_path = {});

/// Hybrid ABC backend:
///   1. Exports `aig` as binary AIGER + `lib` as `.genlib` + per-PI/PO boundary timing `.constr`
///   2. Runs ABC AIG optimization (resyn2 / resub / dc2 / &fraig) + `&dch -f; &nf` techmapping
///   3. Imports the mapped standard-cell netlist directly into `mod` and returns `po_drivers`.
AbcMapResult run_abc_opt_and_map(ir::Module& mod,
                                 const aig::Aig& aig,
                                 const std::vector<ir::SigBit>& pi_sigbits,
                                 const std::vector<double>& pi_arrivals_ns,
                                 const std::vector<double>& po_required_ns,
                                 const LibertyLibrary& lib,
                                 const AbcMapConfig& cfg = {});

} // namespace neo::tech
