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

#include "neo/passes/pass.hpp"
#include "neo/sta/sta.hpp"
#include "neo/tech/liberty.hpp"

#include <cstdint>
#include <optional>

namespace neo::passes {

struct HfnBufferConfig {
    uint32_t max_fanout = 32;
    /// When true, buffer based on actual STA slew (`max_transition_ns`) and critical load
    /// capacitance (`crit_load_pf`) rather than a blanket fanout limit.
    bool slew_driven = false;
    /// When true (with `slew_driven`), only split extreme broadcast nets (`fo > hard_max_fanout`,
    /// e.g. 256 for global reset) before sizing; normal nets are handled post-sizing in TimingOpt!
    bool broadcast_only = false;
    double max_transition_ns = 0.30;
    double crit_load_pf      = 0.030;
    uint32_t hard_max_fanout = 256;
    bool skip_clock_nets = true;
    bool skip_primary_inputs = true;
    /// Optional STA config for slack-aware HFN buffering: keeps critical/near-critical
    /// sinks directly on the root driver (or shallowest branch) while isolating non-critical
    /// sinks behind a trunk buffer tree so critical paths pay zero extra buffer stages!
    std::optional<sta::StaConfig> sta_cfg;
};

struct HfnBufferStats {
    uint32_t nets_buffered    = 0;
    uint32_t buffers_inserted = 0;
    uint32_t max_fanout_before = 0;
    uint32_t max_fanout_after  = 0;
};

/// High-Fanout Net Buffering pass.
/// Splits nets violating `max_fanout` (explicit SDC mode) or `max_transition_ns` /
/// `crit_load_pf` (DC-style slew-driven mode) using slack-aware buffer / inverter trees.
class HfnBufferPass final : public IPass {
public:
    HfnBufferPass(const tech::LibertyLibrary& lib, HfnBufferConfig cfg = {})
        : lib_(lib), cfg_(cfg) {}

    std::string_view name() const override { return "hfn_buffer"; }
    PassResult run(ir::Design& design) override;

    /// Run directly on a single module, optionally reusing an already-computed STA report
    /// (used for zero-overhead post-sizing slew/cap buffering inside TimingOptPass).
    bool run_on_module(ir::Module& mod,
                       const sta::StaReport* precomputed_sta,
                       PassResult& res);

    const HfnBufferStats& last_stats() const { return last_stats_; }

private:
    const tech::LibertyLibrary& lib_;
    HfnBufferConfig cfg_;
    HfnBufferStats last_stats_;
};

} // namespace neo::passes
