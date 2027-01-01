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
    std::optional<double> transition_ns;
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
    enum class Kind : uint8_t { FalsePath, MulticycleSetup, MulticycleHold, MaxDelay };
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
    std::unordered_map<std::string, PortConstraint> ports;
    std::vector<TimingException> exceptions;
    std::vector<PathGroupDef> path_groups;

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
    double effective_clock_slew(double fallback_ns, const std::string& clock_name = "") const;

    double input_delay_max(const std::string& port_name, double fallback_ns) const;
    double output_delay_max(const std::string& port_name, double fallback_ns) const;
    double input_slew(const std::string& port_name, double fallback_ns) const;
    double output_load(const std::string& port_name, double fallback_pf) const;

    bool is_false_path(const std::string& from_name, const std::string& to_name) const;
    int setup_multicycle(const std::string& from_name, const std::string& to_name) const;
    std::optional<double> max_delay_override(const std::string& from_name,
                                             const std::string& to_name) const;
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
