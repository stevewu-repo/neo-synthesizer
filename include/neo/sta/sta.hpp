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

#include "neo/ir/design.hpp"
#include "neo/sta/sdc.hpp"
#include "neo/tech/liberty.hpp"

#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace neo::sta {

struct StaConfig {
    double clock_period_ns = 1.0;
    double input_delay_ns  = 0.0;
    double output_delay_ns = 0.0;
    double output_load_pf  = 0.015;
    double input_slew_ns   = 0.025;
    double clock_slew_ns   = 0.020;
    uint32_t max_paths     = 5;
    /// Optional Liberty Wire Load Model name (or "auto" to pick from wire_load_selection).
    /// Empty uses SDC `constraints->wire_load_model`, or zero-wireload if unset.
    std::string wire_load_model;
    std::optional<tech::WireTreeType> wire_tree_type;
    std::optional<TimingConstraints> constraints;
};

struct PathStep {
    std::string cell_name;
    std::string cell_type;
    std::string signal_name;
    double stage_delay_ns = 0.0;
    double arrival_ns     = 0.0;
    double load_cap_pf    = 0.0;
    double output_slew_ns = 0.0;
    char transition       = 'r'; // 'r' = Rise, 'f' = Fall
    double wire_delay_ns  = 0.0;
    double wire_cap_pf    = 0.0;
};

struct TimingPath {
    std::string startpoint;
    std::string endpoint;
    std::string clock_name;
    std::string path_group;
    double path_group_weight    = 1.0;
    double input_delay_ns       = 0.0;
    double output_delay_ns      = 0.0;
    double setup_ns             = 0.0;
    double clock_uncertainty_ns = 0.0;
    double clock_period_ns      = 1.0;
    double data_arrival_ns      = 0.0;
    double data_required_ns     = 0.0;
    double slack_ns             = 0.0;
    bool startpoint_is_port     = false;
    bool endpoint_is_port       = false;
    std::vector<PathStep> steps;
};

struct PathGroupReport {
    std::string name;
    double weight              = 1.0;
    double critical_range_ns   = 0.0;
    double worst_arrival_ns    = 0.0;
    double min_slack_ns        = 0.0;
    double wns_ns              = 0.0;
    double tns_ns              = 0.0;
    uint32_t violating_endpoints = 0;
    uint32_t total_endpoints     = 0;
    uint32_t critical_levels     = 0;
    std::vector<TimingPath> top_paths;
};

struct StaReport {
    bool ok = true;
    double clock_period_ns       = 1.0;
    double clock_uncertainty_ns  = 0.0;
    double worst_arrival_ns      = 0.0;
    double min_slack_ns          = 0.0; // positive => timing met with margin; negative => violation
    double wns_ns                = 0.0; // min(0.0, min_slack_ns)
    double tns_ns                = 0.0; // sum of all negative endpoint slacks
    double weighted_wns_ns       = 0.0; // worst group weight * min(0.0, group_min_slack)
    double weighted_tns_ns       = 0.0; // sum over violating endpoints of weight * slack
    bool has_weighted_groups     = false;
    uint32_t violating_endpoints = 0;
    uint32_t total_endpoints     = 0;
    std::string active_wire_load;
    double total_wire_cap_pf     = 0.0;
    double total_area            = 0.0;
    double comb_area             = 0.0;
    double seq_area              = 0.0;
    double macro_area            = 0.0;
    uint32_t comb_cells          = 0;
    uint32_t seq_cells           = 0;
    uint32_t macro_cells         = 0;
    std::map<std::string, uint32_t> cell_counts;
    /// Per-cell worst slack, arrival, stage delay, output load, output slew, input slew,
    /// max balanced-tree branch wire resistance (ns/pF) on input nets, critical input pin
    /// name, and critical predecessor CellId (UINT32_MAX if primary input or sequential).
    std::vector<double> cell_slack;
    std::vector<double> cell_arrival;
    std::vector<double> cell_delay;
    std::vector<double> cell_load;
    std::vector<double> cell_slew;
    std::vector<double> cell_in_slew;
    std::vector<double> cell_in_rwire;
    std::vector<std::string> cell_crit_pin;
    std::vector<uint32_t> cell_crit_pred;
    /// Per-endpoint worst capture slack keyed by canonical Pass-1/Pass-2 stable key:
    ///   - `"PO:<wire>[bit]"` for primary outputs
    ///   - `"BB:<cell>/<pin>[bit]"` for black-box/SRAM input pins
    ///   - `"DFF:<q_wire>[bit]"` for sequential D-pin & ICG-enable capture endpoints
    std::unordered_map<std::string, double> endpoint_slacks;
    std::vector<PathStep> critical_path;
    std::vector<TimingPath> top_paths;
    std::vector<PathGroupReport> path_groups;
    std::vector<std::string> errors;

    const PathGroupReport* find_path_group(const std::string& name) const;

    std::string to_string() const;
    std::string format_report_timing(uint32_t max_paths = 1,
                                     int sig_digits = 4,
                                     bool show_nets = false,
                                     const std::string& group_filter = "") const;
    std::string format_report_area(const std::string& design_name) const;
    std::string format_report_qor(const std::string& design_name) const;
};

/// Run Static Timing Analysis on a Liberty-mapped Module.
StaReport analyze(const ir::Module& mod,
                  const tech::LibertyLibrary& lib,
                  const StaConfig& cfg = {});

} // namespace neo::sta
