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

#include "neo/sta/sdc.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <map>
#include <sstream>
#include <tuple>

namespace neo::sta {

bool sdc_glob_match(std::string_view pat, std::string_view str) {
    size_t p = 0, s = 0, star = std::string_view::npos, match = 0;
    while (s < str.size()) {
        if (p < pat.size() && (pat[p] == '?' || pat[p] == str[s])) {
            ++p;
            ++s;
        } else if (p < pat.size() && pat[p] == '*') {
            star  = p++;
            match = s;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            s = ++match;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

namespace {

std::string strip_bit_index(const std::string& name) {
    auto pos = name.find('[');
    return pos == std::string::npos ? name : name.substr(0, pos);
}

std::string strip_pin_suffix(const std::string& name) {
    auto pos = name.find('/');
    return pos == std::string::npos ? name : name.substr(0, pos);
}

bool matches_any_pattern(const std::vector<std::string>& pats, const std::string& name) {
    if (pats.empty()) return true; // unspecified -from / -to matches anything
    const std::string base = strip_bit_index(name);
    const std::string cell = strip_pin_suffix(name);
    const std::string cell_base = strip_bit_index(cell);
    for (const auto& p : pats) {
        if (sdc_glob_match(p, name) || sdc_glob_match(p, base) ||
            sdc_glob_match(p, cell) || sdc_glob_match(p, cell_base)) {
            return true;
        }
    }
    return false;
}

} // namespace

ClockDef* TimingConstraints::find_clock(const std::string& name) {
    for (auto& c : clocks) {
        if (c.name == name) return &c;
    }
    return nullptr;
}

const ClockDef* TimingConstraints::find_clock(const std::string& name) const {
    for (const auto& c : clocks) {
        if (c.name == name) return &c;
    }
    return nullptr;
}

bool TimingConstraints::is_clock_port(const std::string& port_name) const {
    const std::string base = strip_bit_index(port_name);
    for (const auto& c : clocks) {
        for (const auto& p : c.port_names) {
            if (p == port_name || p == base || sdc_glob_match(p, port_name)) return true;
        }
    }
    return false;
}

double TimingConstraints::effective_clock_period(double fallback_ns,
                                                 const std::string& clock_name) const {
    if (!clock_name.empty()) {
        if (const auto* c = find_clock(clock_name)) return c->period_ns;
    }
    if (!clocks.empty()) return clocks.front().period_ns;
    return fallback_ns;
}

double TimingConstraints::effective_setup_uncertainty(const std::string& clock_name) const {
    if (!clock_name.empty()) {
        if (const auto* c = find_clock(clock_name)) return c->uncertainty_setup_ns;
    }
    if (!clocks.empty()) return clocks.front().uncertainty_setup_ns;
    return 0.0;
}

double TimingConstraints::effective_hold_uncertainty(const std::string& clock_name) const {
    if (!clock_name.empty()) {
        if (const auto* c = find_clock(clock_name)) return c->uncertainty_hold_ns;
    }
    if (!clocks.empty()) return clocks.front().uncertainty_hold_ns;
    return 0.0;
}

double TimingConstraints::effective_clock_latency(const std::string& clock_name) const {
    if (!clock_name.empty()) {
        if (const auto* c = find_clock(clock_name)) return c->latency_ns;
    }
    if (!clocks.empty()) return clocks.front().latency_ns;
    return 0.0;
}

std::string TimingConstraints::port_clock(const std::string& port_name) const {
    if (auto it = ports.find(port_name); it != ports.end() && !it->second.clock_name.empty()) {
        return it->second.clock_name;
    }
    const std::string base = strip_bit_index(port_name);
    if (auto it = ports.find(base); it != ports.end() && !it->second.clock_name.empty()) {
        return it->second.clock_name;
    }
    return clocks.empty() ? std::string{} : clocks.front().name;
}

bool TimingConstraints::are_clocks_exclusive(const std::string& clk_a,
                                             const std::string& clk_b) const {
    if (clk_a.empty() || clk_b.empty() || clk_a == clk_b) return false;
    for (const auto& cg : clock_groups) {
        int grp_a = -1, grp_b = -1;
        for (size_t gi = 0; gi < cg.groups.size(); ++gi) {
            for (const auto& pat : cg.groups[gi]) {
                if (sdc_glob_match(pat, clk_a)) grp_a = static_cast<int>(gi);
                if (sdc_glob_match(pat, clk_b)) grp_b = static_cast<int>(gi);
            }
        }
        if (grp_a >= 0 && grp_b >= 0 && grp_a != grp_b) return true;
    }
    return false;
}

double TimingConstraints::setup_capture_window(const std::string& launch_clk,
                                               const std::string& capture_clk,
                                               int multicycle,
                                               double fallback_period_ns) const {
    const ClockDef* lc = find_clock(launch_clk);
    const ClockDef* cc = find_clock(capture_clk);
    const double lp = lc ? lc->period_ns : fallback_period_ns;
    const double cp = cc ? cc->period_ns : fallback_period_ns;
    const double lat_diff = (cc ? cc->latency_ns : 0.0) - (lc ? lc->latency_ns : 0.0);
    const int mc = std::max(1, multicycle);
    if (!lc || !cc || launch_clk == capture_clk || std::abs(lp - cp) < 1e-6) {
        return cp * static_cast<double>(mc) + lat_diff;
    }
    // Exact minimum positive synchronous launch -> capture edge separation across up to 64 cycles.
    const double l_off = lc->rise_edge_ns;
    const double c_off = cc->rise_edge_ns;
    double best = std::min(lp, cp);
    bool found = false;
    for (int i = 0; i < 64; ++i) {
        const double te_launch = l_off + static_cast<double>(i) * lp;
        const int j_start = std::max(0, static_cast<int>(std::floor((te_launch - c_off) / cp)));
        for (int j = j_start; j <= j_start + 2; ++j) {
            const double te_cap = c_off + static_cast<double>(j) * cp;
            const double diff = te_cap - te_launch;
            if (diff > 1e-6 && (!found || diff < best)) {
                best = diff;
                found = true;
            }
        }
    }
    return (found ? best : cp) + static_cast<double>(mc - 1) * cp + lat_diff;
}

double TimingConstraints::effective_clock_slew(double fallback_ns,
                                               const std::string& clock_name) const {
    if (!clock_name.empty()) {
        if (const auto* c = find_clock(clock_name); c && c->transition_ns.has_value()) {
            return *c->transition_ns;
        }
    }
    if (!clocks.empty() && clocks.front().transition_ns.has_value()) {
        return *clocks.front().transition_ns;
    }
    return fallback_ns;
}

double TimingConstraints::input_delay_max(const std::string& port_name,
                                          double fallback_ns) const {
    if (auto it = ports.find(port_name); it != ports.end() && it->second.input_delay_max_ns) {
        return *it->second.input_delay_max_ns;
    }
    const std::string base = strip_bit_index(port_name);
    if (auto it = ports.find(base); it != ports.end() && it->second.input_delay_max_ns) {
        return *it->second.input_delay_max_ns;
    }
    return fallback_ns;
}

double TimingConstraints::input_delay_min(const std::string& port_name,
                                          double fallback_ns) const {
    if (auto it = ports.find(port_name); it != ports.end()) {
        if (it->second.input_delay_min_ns) return *it->second.input_delay_min_ns;
        if (it->second.input_delay_max_ns) return *it->second.input_delay_max_ns;
    }
    const std::string base = strip_bit_index(port_name);
    if (auto it = ports.find(base); it != ports.end()) {
        if (it->second.input_delay_min_ns) return *it->second.input_delay_min_ns;
        if (it->second.input_delay_max_ns) return *it->second.input_delay_max_ns;
    }
    return fallback_ns;
}

double TimingConstraints::output_delay_max(const std::string& port_name,
                                           double fallback_ns) const {
    if (auto it = ports.find(port_name); it != ports.end() && it->second.output_delay_max_ns) {
        return *it->second.output_delay_max_ns;
    }
    const std::string base = strip_bit_index(port_name);
    if (auto it = ports.find(base); it != ports.end() && it->second.output_delay_max_ns) {
        return *it->second.output_delay_max_ns;
    }
    return fallback_ns;
}

double TimingConstraints::output_delay_min(const std::string& port_name,
                                           double fallback_ns) const {
    if (auto it = ports.find(port_name); it != ports.end()) {
        if (it->second.output_delay_min_ns) return *it->second.output_delay_min_ns;
        if (it->second.output_delay_max_ns) return *it->second.output_delay_max_ns;
    }
    const std::string base = strip_bit_index(port_name);
    if (auto it = ports.find(base); it != ports.end()) {
        if (it->second.output_delay_min_ns) return *it->second.output_delay_min_ns;
        if (it->second.output_delay_max_ns) return *it->second.output_delay_max_ns;
    }
    return fallback_ns;
}

double TimingConstraints::input_slew(const std::string& port_name,
                                     double fallback_ns) const {
    if (auto it = ports.find(port_name); it != ports.end() && it->second.input_transition_ns) {
        return *it->second.input_transition_ns;
    }
    const std::string base = strip_bit_index(port_name);
    if (auto it = ports.find(base); it != ports.end() && it->second.input_transition_ns) {
        return *it->second.input_transition_ns;
    }
    return fallback_ns;
}

double TimingConstraints::output_load(const std::string& port_name,
                                      double fallback_pf) const {
    if (auto it = ports.find(port_name); it != ports.end() && it->second.load_pf) {
        return *it->second.load_pf;
    }
    const std::string base = strip_bit_index(port_name);
    if (auto it = ports.find(base); it != ports.end() && it->second.load_pf) {
        return *it->second.load_pf;
    }
    return fallback_pf;
}

bool TimingConstraints::is_false_path(const std::string& from_name,
                                      const std::string& to_name) const {
    for (const auto& ex : exceptions) {
        if (ex.kind != TimingException::Kind::FalsePath) continue;
        if (ex.from_patterns.empty() && ex.to_patterns.empty()) continue;
        if (matches_any_pattern(ex.from_patterns, from_name) &&
            matches_any_pattern(ex.to_patterns, to_name)) {
            return true;
        }
    }
    return false;
}

bool TimingConstraints::is_arc_disabled(const std::string& cell_name,
                                        const std::string& from_pin,
                                        const std::string& to_pin) const {
    for (const auto& dt : disable_timings) {
        if (!sdc_glob_match(dt.cell_pattern, cell_name)) continue;
        if (!dt.from_pin.empty() && !sdc_glob_match(dt.from_pin, from_pin)) continue;
        if (!dt.to_pin.empty() && !sdc_glob_match(dt.to_pin, to_pin)) continue;
        return true;
    }
    return false;
}

int TimingConstraints::setup_multicycle(const std::string& from_name,
                                        const std::string& to_name) const {
    int mult = 1;
    for (const auto& ex : exceptions) {
        if (ex.kind != TimingException::Kind::MulticycleSetup) continue;
        if (matches_any_pattern(ex.from_patterns, from_name) &&
            matches_any_pattern(ex.to_patterns, to_name)) {
            mult = ex.multiplier;
        }
    }
    return mult;
}

int TimingConstraints::hold_multicycle(const std::string& from_name,
                                       const std::string& to_name) const {
    int mult = 0;
    for (const auto& ex : exceptions) {
        if (ex.kind != TimingException::Kind::MulticycleHold) continue;
        if (matches_any_pattern(ex.from_patterns, from_name) &&
            matches_any_pattern(ex.to_patterns, to_name)) {
            mult = ex.multiplier;
        }
    }
    return mult;
}

std::optional<double> TimingConstraints::max_delay_override(const std::string& from_name,
                                                            const std::string& to_name) const {
    std::optional<double> val;
    for (const auto& ex : exceptions) {
        if (ex.kind != TimingException::Kind::MaxDelay) continue;
        if (matches_any_pattern(ex.from_patterns, from_name) &&
            matches_any_pattern(ex.to_patterns, to_name)) {
            val = ex.delay_ns;
        }
    }
    return val;
}

std::optional<double> TimingConstraints::min_delay_override(const std::string& from_name,
                                                            const std::string& to_name) const {
    std::optional<double> val;
    for (const auto& ex : exceptions) {
        if (ex.kind != TimingException::Kind::MinDelay) continue;
        if (matches_any_pattern(ex.from_patterns, from_name) &&
            matches_any_pattern(ex.to_patterns, to_name)) {
            val = ex.delay_ns;
        }
    }
    return val;
}

double TimingConstraints::effective_max_time_borrow(const std::string& cell_name,
                                                    double window_limit_ns) const {
    double lim = std::max(0.0, window_limit_ns);
    if (max_time_borrow_ns.has_value()) {
        lim = std::min(lim, std::max(0.0, *max_time_borrow_ns));
    }
    for (const auto& [pat, val] : cell_max_time_borrow_ns) {
        if (pat == cell_name || sdc_glob_match(pat, cell_name)) {
            lim = std::min(lim, std::max(0.0, val));
        }
    }
    return lim;
}

ResolvedPathGroup TimingConstraints::resolve_path_group(const std::string& from_name,
                                                        const std::string& to_name,
                                                        bool start_is_port,
                                                        bool end_is_port) const {
    // 1. Check explicit user-defined group_path rules with -from/-to (last match wins, matching DC).
    for (auto it = path_groups.rbegin(); it != path_groups.rend(); ++it) {
        const auto& pg = *it;
        if (pg.from_patterns.empty() && pg.to_patterns.empty()) continue;
        if (matches_any_pattern(pg.from_patterns, from_name) &&
            matches_any_pattern(pg.to_patterns, to_name)) {
            return {pg.name, pg.weight, pg.critical_range_ns, true};
        }
    }

    // 2. Automatic default group by endpoint/startpoint topology.
    std::string def_name;
    if (!start_is_port && !end_is_port) {
        def_name = "reg2reg";
    } else if (start_is_port && !end_is_port) {
        def_name = "in2reg";
    } else if (!start_is_port && end_is_port) {
        def_name = "reg2out";
    } else {
        def_name = "in2out";
    }

    // 3. Apply any weight/critical_range override targeting this default group name (no -from/-to).
    for (auto it = path_groups.rbegin(); it != path_groups.rend(); ++it) {
        const auto& pg = *it;
        if (!pg.from_patterns.empty() || !pg.to_patterns.empty()) continue;
        if (pg.name == def_name) {
            return {def_name, pg.weight, pg.critical_range_ns, true};
        }
    }
    return {def_name, 1.0, 0.0, false};
}

bool TimingConstraints::has_weighted_path_groups() const {
    for (const auto& pg : path_groups) {
        if (std::abs(pg.weight - 1.0) > 1e-6) return true;
    }
    return false;
}

std::string TimingConstraints::summary() const {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(5);
    oss << "Clocks (" << clocks.size() << "):\n";
    for (const auto& c : clocks) {
        oss << "  " << c.name << "  period=" << c.period_ns << " ns"
            << "  unc_setup=" << c.uncertainty_setup_ns << " ns"
            << "  unc_hold=" << c.uncertainty_hold_ns << " ns  ports={";
        for (size_t i = 0; i < c.port_names.size(); ++i) {
            if (i > 0) oss << " ";
            oss << c.port_names[i];
        }
        oss << "}\n";
    }
    oss << "Constrained ports : " << ports.size() << "\n";
    oss << "Timing exceptions : " << exceptions.size() << "\n";
    oss << "Path groups       : " << path_groups.size() << "\n";
    if (max_fanout) oss << "Max fanout        : " << *max_fanout << "\n";
    if (max_transition_ns) oss << "Max transition    : " << *max_transition_ns << " ns\n";
    if (max_capacitance_pf) oss << "Max capacitance   : " << *max_capacitance_pf << " pF\n";
    return oss.str();
}

namespace {

std::string format_sdc_double(double v) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(5) << v;
    std::string s = oss.str();
    while (s.size() > 1 && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.push_back('0');
    return s;
}

std::string join_braced_list(const std::vector<std::string>& items) {
    std::ostringstream oss;
    oss << "{";
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) oss << " ";
        oss << items[i];
    }
    oss << "}";
    return oss.str();
}

std::string format_exception_targets(const std::vector<std::string>& pats,
                                     const std::unordered_set<std::string>* design_ports) {
    if (design_ports && !design_ports->empty()) {
        bool all_ports = !pats.empty();
        for (const auto& p : pats) {
            if (!design_ports->count(p)) {
                all_ports = false;
                break;
            }
        }
        if (all_ports) {
            return "[get_ports " + join_braced_list(pats) + "]";
        }
    }
    return join_braced_list(pats);
}

} // namespace

std::string TimingConstraints::to_sdc(
    double cap_scale_to_pf,
    const std::unordered_set<std::string>* design_ports) const {
    const double inv_cap = (cap_scale_to_pf > 1e-15) ? (1.0 / cap_scale_to_pf) : 1.0;

    std::ostringstream oss;
    oss << "# Generated by Neo Synthesizer\n";
    oss << "set sdc_version 2.1\n\n";

    // 1. Clocks & clock properties
    for (const auto& c : clocks) {
        if (c.is_generated) {
            oss << "create_generated_clock -name {" << c.name << "}";
            if (!c.master_clock.empty()) oss << " -master_clock {" << c.master_clock << "}";
            if (!c.source_pin.empty()) oss << " -source {" << c.source_pin << "}";
            if (c.divide_by > 1) oss << " -divide_by " << c.divide_by;
            if (c.multiply_by > 1) oss << " -multiply_by " << c.multiply_by;
            if (!c.port_names.empty()) {
                oss << " " << format_exception_targets(c.port_names, design_ports);
            }
            oss << "\n";
        } else {
            oss << "create_clock -name {" << c.name << "} -period "
                << format_sdc_double(c.period_ns);
            if (!c.port_names.empty()) {
                oss << " [get_ports " << join_braced_list(c.port_names) << "]";
            }
            oss << "\n";
        }
        if (std::abs(c.latency_ns) > 1e-9) {
            oss << "set_clock_latency " << format_sdc_double(c.latency_ns)
                << " [get_clocks {" << c.name << "}]\n";
        }
        if (c.uncertainty_setup_ns > 0.0) {
            oss << "set_clock_uncertainty -setup "
                << format_sdc_double(c.uncertainty_setup_ns)
                << " [get_clocks {" << c.name << "}]\n";
        }
        if (c.uncertainty_hold_ns > 0.0) {
            oss << "set_clock_uncertainty -hold "
                << format_sdc_double(c.uncertainty_hold_ns)
                << " [get_clocks {" << c.name << "}]\n";
        }
        if (c.transition_ns.has_value()) {
            oss << "set_clock_transition "
                << format_sdc_double(*c.transition_ns)
                << " [get_clocks {" << c.name << "}]\n";
        }
    }
    for (const auto& cg : clock_groups) {
        oss << "set_clock_groups ";
        switch (cg.kind) {
            case ClockGroupDef::Kind::Asynchronous:        oss << "-asynchronous"; break;
            case ClockGroupDef::Kind::LogicallyExclusive:  oss << "-logically_exclusive"; break;
            case ClockGroupDef::Kind::PhysicallyExclusive: oss << "-physically_exclusive"; break;
        }
        for (const auto& g : cg.groups) {
            oss << " -group " << join_braced_list(g);
        }
        oss << "\n";
    }

    // 2. Port constraints grouped by (value, clock) for compact, deterministic SDC
    std::vector<std::string> sorted_ports;
    sorted_ports.reserve(ports.size());
    for (const auto& kv : ports) sorted_ports.push_back(kv.first);
    std::sort(sorted_ports.begin(), sorted_ports.end());

    using DelayKey = std::pair<std::string, std::string>; // (clock_name, formatted_val)
    std::map<DelayKey, std::vector<std::string>> in_max_grp, in_min_grp, out_max_grp, out_min_grp;
    std::map<std::string, std::vector<std::string>> in_slew_grp, load_grp;

    for (const auto& pname : sorted_ports) {
        const auto& pc = ports.at(pname);
        if (pc.input_delay_max_ns)
            in_max_grp[{pc.clock_name, format_sdc_double(*pc.input_delay_max_ns)}].push_back(pname);
        if (pc.input_delay_min_ns)
            in_min_grp[{pc.clock_name, format_sdc_double(*pc.input_delay_min_ns)}].push_back(pname);
        if (pc.output_delay_max_ns)
            out_max_grp[{pc.clock_name, format_sdc_double(*pc.output_delay_max_ns)}].push_back(pname);
        if (pc.output_delay_min_ns)
            out_min_grp[{pc.clock_name, format_sdc_double(*pc.output_delay_min_ns)}].push_back(pname);
        if (pc.input_transition_ns)
            in_slew_grp[format_sdc_double(*pc.input_transition_ns)].push_back(pname);
        if (pc.load_pf)
            load_grp[format_sdc_double(*pc.load_pf * inv_cap)].push_back(pname);
    }

    auto emit_io_delays = [&](const char* cmd, const char* bound,
                              const std::map<DelayKey, std::vector<std::string>>& grps) {
        for (const auto& kv : grps) {
            oss << cmd << " " << bound << " " << kv.first.second;
            if (!kv.first.first.empty()) {
                oss << " -clock {" << kv.first.first << "}";
            }
            oss << " [get_ports " << join_braced_list(kv.second) << "]\n";
        }
    };
    if (!in_max_grp.empty() || !in_min_grp.empty() || !out_max_grp.empty() ||
        !out_min_grp.empty() || !in_slew_grp.empty() || !load_grp.empty()) {
        oss << "\n";
    }
    emit_io_delays("set_input_delay", "-max", in_max_grp);
    emit_io_delays("set_input_delay", "-min", in_min_grp);
    emit_io_delays("set_output_delay", "-max", out_max_grp);
    emit_io_delays("set_output_delay", "-min", out_min_grp);
    for (const auto& kv : in_slew_grp) {
        oss << "set_input_transition " << kv.first
            << " [get_ports " << join_braced_list(kv.second) << "]\n";
    }
    for (const auto& kv : load_grp) {
        oss << "set_load " << kv.first
            << " [get_ports " << join_braced_list(kv.second) << "]\n";
    }

    // 3. Timing exceptions
    if (!exceptions.empty()) oss << "\n";
    for (const auto& ex : exceptions) {
        switch (ex.kind) {
            case TimingException::Kind::FalsePath:
                oss << "set_false_path";
                break;
            case TimingException::Kind::MulticycleSetup:
                oss << "set_multicycle_path " << ex.multiplier << " -setup";
                break;
            case TimingException::Kind::MulticycleHold:
                oss << "set_multicycle_path " << ex.multiplier << " -hold";
                break;
            case TimingException::Kind::MaxDelay:
                oss << "set_max_delay " << format_sdc_double(ex.delay_ns);
                break;
            case TimingException::Kind::MinDelay:
                oss << "set_min_delay " << format_sdc_double(ex.delay_ns);
                break;
        }
        if (!ex.from_patterns.empty()) {
            oss << " -from " << format_exception_targets(ex.from_patterns, design_ports);
        }
        if (!ex.to_patterns.empty()) {
            oss << " -to " << format_exception_targets(ex.to_patterns, design_ports);
        }
        oss << "\n";
    }

    // 3b. Path groups
    if (!path_groups.empty()) oss << "\n";
    for (const auto& pg : path_groups) {
        oss << "group_path -name {" << pg.name << "}";
        if (!pg.from_patterns.empty()) {
            oss << " -from " << format_exception_targets(pg.from_patterns, design_ports);
        }
        if (!pg.to_patterns.empty()) {
            oss << " -to " << format_exception_targets(pg.to_patterns, design_ports);
        }
        if (std::abs(pg.weight - 1.0) > 1e-6) {
            oss << " -weight " << format_sdc_double(pg.weight);
        }
        if (pg.critical_range_ns > 0.0) {
            oss << " -critical_range " << format_sdc_double(pg.critical_range_ns);
        }
        oss << "\n";
    }

    // 3c. Case analysis & disabled timing arcs
    if (!case_analysis.empty() || !disable_timings.empty()) oss << "\n";
    std::vector<std::string> sorted_cases;
    sorted_cases.reserve(case_analysis.size());
    for (const auto& kv : case_analysis) sorted_cases.push_back(kv.first);
    std::sort(sorted_cases.begin(), sorted_cases.end());
    for (const auto& target : sorted_cases) {
        std::vector<std::string> one{target};
        oss << "set_case_analysis " << static_cast<int>(case_analysis.at(target))
            << " " << format_exception_targets(one, design_ports) << "\n";
    }
    for (const auto& dt : disable_timings) {
        oss << "set_disable_timing {" << dt.cell_pattern << "}";
        if (!dt.from_pin.empty()) oss << " -from {" << dt.from_pin << "}";
        if (!dt.to_pin.empty()) oss << " -to {" << dt.to_pin << "}";
        oss << "\n";
    }

    // 4. Design-rule & wire-load constraints
    bool has_drc = max_fanout || max_transition_ns || max_capacitance_pf || max_area ||
                   !wire_load_model.empty() || !wire_load_mode.empty() ||
                   !wire_load_selection_group.empty();
    if (has_drc) oss << "\n";
    if (max_fanout) {
        oss << "set_max_fanout " << *max_fanout << " [current_design]\n";
    }
    if (max_transition_ns) {
        oss << "set_max_transition " << format_sdc_double(*max_transition_ns)
            << " [current_design]\n";
    }
    if (max_capacitance_pf) {
        oss << "set_max_capacitance " << format_sdc_double(*max_capacitance_pf)
            << " [current_design]\n";
    }
    if (max_area) {
        oss << "set_max_area " << format_sdc_double(*max_area) << "\n";
    }
    if (max_time_borrow_ns) {
        oss << "set_max_time_borrow " << format_sdc_double(*max_time_borrow_ns) << " [current_design]\n";
    }
    for (const auto& [pat, val] : cell_max_time_borrow_ns) {
        oss << "set_max_time_borrow " << format_sdc_double(val) << " {" << pat << "}\n";
    }
    if (!wire_load_model.empty()) {
        oss << "set_wire_load_model -name {" << wire_load_model << "}\n";
    }
    if (!wire_load_mode.empty()) {
        oss << "set_wire_load_mode " << wire_load_mode << "\n";
    }
    if (!wire_load_selection_group.empty()) {
        oss << "set_wire_load_selection_group {" << wire_load_selection_group << "}\n";
    }

    return oss.str();
}

} // namespace neo::sta
