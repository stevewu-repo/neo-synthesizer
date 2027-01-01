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
    /// When true, re-evaluates exact single-path slew (PBA) on extracted top-K paths.
    bool pba_mode = false;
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
    std::string clock_name;        // capture clock name
    std::string launch_clock_name; // launch clock name (same as clock_name for single-clock)
    std::string path_group;
    double path_group_weight    = 1.0;
    double input_delay_ns       = 0.0;
    double output_delay_ns      = 0.0;
    double setup_ns             = 0.0;
    double hold_ns              = 0.0;
    double clock_uncertainty_ns = 0.0;
    double clock_period_ns      = 1.0;
    double data_arrival_ns      = 0.0;
    double data_required_ns     = 0.0;
    double slack_ns             = 0.0;
    double gba_slack_ns         = 0.0;
    double time_borrowed_ns     = 0.0;
    bool is_hold                = false;
    bool is_pba                 = false;
    bool is_latch_endpoint      = false;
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
    // Hold (min-delay) timing summary
    double min_hold_slack_ns          = 0.0;
    double hold_wns_ns                = 0.0;
    double hold_tns_ns                = 0.0;
    uint32_t hold_violating_endpoints = 0;
    // Case analysis / disabled arcs / latch time borrowing diagnostics
    uint32_t case_constant_nets       = 0;
    uint32_t disabled_arc_count       = 0;
    uint32_t latch_cells              = 0;
    double max_time_borrowed_ns       = 0.0;
    // Active clock domain count
    uint32_t num_clocks               = 1;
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
    // Hold (min-delay) timing summary
    double min_hold_slack_ns          = 0.0;
    double hold_wns_ns                = 0.0;
    double hold_tns_ns                = 0.0;
    uint32_t hold_violating_endpoints = 0;
    // Case analysis / disabled arcs / latch time borrowing diagnostics
    uint32_t case_constant_nets       = 0;
    uint32_t disabled_arc_count       = 0;
    uint32_t latch_cells              = 0;
    double max_time_borrowed_ns       = 0.0;
    // Active clock domain count
    uint32_t num_clocks               = 1;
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
    std::vector<TimingPath> hold_top_paths;
    std::vector<PathGroupReport> path_groups;
    std::vector<std::string> errors;

    const PathGroupReport* find_path_group(const std::string& name) const;

    std::string to_string() const;
    std::string format_report_timing(uint32_t max_paths = 1,
                                     int sig_digits = 4,
                                     bool show_nets = false,
                                     const std::string& group_filter = "",
                                     const std::string& delay_type = "max") const;
    std::string format_report_area(const std::string& design_name) const;
    std::string format_report_qor(const std::string& design_name) const;
};

struct HierPowerEntry {
    std::string name;
    uint32_t cell_count = 0;
    double internal_w   = 0.0;
    double switching_w  = 0.0;
    double leakage_w    = 0.0;
    double total_w() const { return internal_w + switching_w + leakage_w; }
};

struct PowerReport {
    bool ok = true;
    double voltage_v         = 1.0;
    double clock_period_ns   = 1.0;
    double toggle_rate       = 0.2;
    double internal_power_w  = 0.0;
    double switching_power_w = 0.0;
    double leakage_power_w   = 0.0;
    double comb_power_w      = 0.0;
    double seq_power_w       = 0.0;
    double macro_power_w     = 0.0;
    std::vector<HierPowerEntry> hierarchy;

    double total_power_w() const { return internal_power_w + switching_power_w + leakage_power_w; }
    std::string format_report_power(const std::string& design_name,
                                    bool show_hierarchy = false) const;
};

/// Run Static Timing Analysis on a Liberty-mapped Module.
StaReport analyze(const ir::Module& mod,
                  const tech::LibertyLibrary& lib,
                  const StaConfig& cfg = {});

/// Compute static (leakage) and dynamic (internal + switching) power on a Liberty-mapped Module.
PowerReport analyze_power(const ir::Module& mod,
                          const tech::LibertyLibrary& lib,
                          const StaReport& sta_rep,
                          const StaConfig& cfg = {});

} // namespace neo::sta
