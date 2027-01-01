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
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace neo::sta {

/// Glob matcher (`*`, `?`) shared by SDC pattern resolution and collections.
bool sdc_glob_match(std::string_view pattern, std::string_view text);

struct ClockDef {
    std::string name;
    double period_ns = 1.0;
    std::vector<std::string> port_names;
    double uncertainty_setup_ns = 0.0;
    double uncertainty_hold_ns  = 0.0;
    double latency_ns           = 0.0;
    double rise_edge_ns         = 0.0;
    double fall_edge_ns         = -1.0; // < 0 => 50% duty cycle (period_ns * 0.5)
    std::optional<double> transition_ns;
    // Generated clock fields (create_generated_clock)
    bool is_generated           = false;
    std::string master_clock;
    std::string source_pin;
    int divide_by               = 1;
    int multiply_by             = 1;
};

struct ClockGroupDef {
    enum class Kind : uint8_t { Asynchronous, LogicallyExclusive, PhysicallyExclusive };
    Kind kind = Kind::Asynchronous;
    std::vector<std::vector<std::string>> groups;
};

struct DisableTiming {
    std::string cell_pattern;
    std::string from_pin; // empty => any input pin
    std::string to_pin;   // empty => any output pin
};

struct SwitchingActivity {
    double static_prob = 0.5;
    double toggle_rate = 0.2; // toggles per clock cycle
};

struct PortConstraint {
    std::optional<double> input_delay_max_ns;
    std::optional<double> input_delay_min_ns;
    std::optional<double> output_delay_max_ns;
    std::optional<double> output_delay_min_ns;
    std::optional<double> input_transition_ns;
    std::optional<double> load_pf;
    std::string clock_name;
};

struct TimingException {
    enum class Kind : uint8_t { FalsePath, MulticycleSetup, MulticycleHold, MaxDelay, MinDelay };
    Kind kind = Kind::FalsePath;
    std::vector<std::string> from_patterns;
    std::vector<std::string> to_patterns;
    int multiplier = 1;
    double delay_ns = 0.0;
};

struct PathGroupDef {
    std::string name;
    std::vector<std::string> from_patterns;
    std::vector<std::string> to_patterns;
    double weight            = 1.0;
    double critical_range_ns = 0.0;
};

struct ResolvedPathGroup {
    std::string name;
    double weight            = 1.0;
    double critical_range_ns = 0.0;
    bool is_custom           = false;
};

/// Collected SDC timing and design-rule constraints.
struct TimingConstraints {
    std::vector<ClockDef> clocks;
    std::vector<ClockGroupDef> clock_groups;
    std::unordered_map<std::string, PortConstraint> ports;
    std::vector<TimingException> exceptions;
    std::vector<PathGroupDef> path_groups;
    std::unordered_map<std::string, uint8_t> case_analysis; // port/pin -> 0 or 1
    std::vector<DisableTiming> disable_timings;
    std::unordered_map<std::string, SwitchingActivity> switching_activity;
    double default_toggle_rate = 0.2; // Synopsys DC default 0.2 toggles/cycle
    std::optional<double> max_time_borrow_ns;
    std::unordered_map<std::string, double> cell_max_time_borrow_ns;

    std::optional<uint32_t> max_fanout;
    std::optional<double> max_transition_ns;
    std::optional<double> max_capacitance_pf;
    std::optional<double> max_area;
    std::vector<std::string> dont_use_patterns;
    std::string wire_load_model;
    std::string wire_load_mode;
    std::string wire_load_selection_group;

    ClockDef* find_clock(const std::string& name);
    const ClockDef* find_clock(const std::string& name) const;

    bool has_clocks() const { return !clocks.empty(); }
    bool is_clock_port(const std::string& port_name) const;

    double effective_clock_period(double fallback_ns, const std::string& clock_name = "") const;
    double effective_setup_uncertainty(const std::string& clock_name = "") const;
    double effective_hold_uncertainty(const std::string& clock_name = "") const;
    double effective_clock_slew(double fallback_ns, const std::string& clock_name = "") const;
    double effective_clock_latency(const std::string& clock_name = "") const;
    std::string port_clock(const std::string& port_name) const;
    bool are_clocks_exclusive(const std::string& clk_a, const std::string& clk_b) const;
    /// Exact synchronous launch -> capture setup window (ns) between two clocks (including latencies).
    double setup_capture_window(const std::string& launch_clk,
                                const std::string& capture_clk,
                                int multicycle,
                                double fallback_period_ns) const;

    double input_delay_max(const std::string& port_name, double fallback_ns) const;
    double input_delay_min(const std::string& port_name, double fallback_ns) const;
    double output_delay_max(const std::string& port_name, double fallback_ns) const;
    double output_delay_min(const std::string& port_name, double fallback_ns) const;
    double input_slew(const std::string& port_name, double fallback_ns) const;
    double output_load(const std::string& port_name, double fallback_pf) const;

    bool is_false_path(const std::string& from_name, const std::string& to_name) const;
    bool is_arc_disabled(const std::string& cell_name,
                         const std::string& from_pin,
                         const std::string& to_pin) const;
    int setup_multicycle(const std::string& from_name, const std::string& to_name) const;
    int hold_multicycle(const std::string& from_name, const std::string& to_name) const;
    std::optional<double> max_delay_override(const std::string& from_name,
                                             const std::string& to_name) const;
    std::optional<double> min_delay_override(const std::string& from_name,
                                             const std::string& to_name) const;
    double effective_max_time_borrow(const std::string& cell_name,
                                     double window_limit_ns) const;
    ResolvedPathGroup resolve_path_group(const std::string& from_name,
                                         const std::string& to_name,
                                         bool start_is_port,
                                         bool end_is_port) const;
    bool has_weighted_path_groups() const;

    std::string summary() const;

    /// Emit valid Tcl/SDC 2.1 commands reproducible by `read_sdc`, PrimeTime, and OpenSTA.
    /// `cap_scale_to_pf` converts library cap units -> pF (e.g. 0.001 for fF libs, 1.0 for pF libs),
    /// so `set_load` divides internal pF back into the active library's capacitance unit.
    std::string to_sdc(double cap_scale_to_pf = 1.0,
                       const std::unordered_set<std::string>* design_ports = nullptr) const;
};

} // namespace neo::sta
