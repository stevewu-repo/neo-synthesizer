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

namespace neo::passes {

struct TimingOptConfig {
    sta::StaConfig sta_cfg;
    uint32_t max_iterations = 64;
    /// If true, upsize critical cells even when slack is already positive to minimize delay.
    bool minimize_delay = false;
    bool area_recovery  = true;
    /// Interleave DC-style post-sizing slew/capacitance-driven buffering inside TimingOptPass
    /// (buffers only nets that still violate `max_transition_ns` or heavy critical load after
    /// initial driver sizing, eliminating artificial blanket `max_fanout` limits!).
    bool enable_slew_buffering = false;
    double max_transition_ns   = 0.30;
};

struct TimingOptStats {
    double arrival_before_ns = 0.0;
    double arrival_after_ns  = 0.0;
    double slack_before_ns   = 0.0;
    double slack_after_ns    = 0.0;
    double area_before       = 0.0;
    double area_after        = 0.0;
    uint32_t upsized_cells         = 0;
    uint32_t downsized_cells       = 0;
    uint32_t pin_swaps             = 0;
    uint32_t cloned_cells          = 0;
    uint32_t slew_buffers_inserted = 0;
    uint32_t buffers_removed       = 0;
    uint32_t remapped_cells        = 0;
};

/// Iterative STA-guided gate sizing & area recovery pass.
/// Upsizes critical-path cells to higher drive strengths (e.g. X1 -> X2 -> X4) to
/// meet `clock_period_ns`, then downsizes positive-slack cells to recover area.
class TimingOptPass final : public IPass {
public:
    TimingOptPass(const tech::LibertyLibrary& lib, TimingOptConfig cfg = {})
        : lib_(lib), cfg_(cfg) {}

    std::string_view name() const override { return "timing_opt"; }
    PassResult run(ir::Design& design) override;

    const TimingOptStats& last_stats() const { return last_stats_; }

private:
    const tech::LibertyLibrary& lib_;
    TimingOptConfig cfg_;
    TimingOptStats last_stats_;
};

} // namespace neo::passes
