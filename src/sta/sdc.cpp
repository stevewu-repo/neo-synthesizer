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
#include <iomanip>
#include <sstream>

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

bool matches_any_pattern(const std::vector<std::string>& pats, const std::string& name) {
    if (pats.empty()) return true; // unspecified -from / -to matches anything
    const std::string base = strip_bit_index(name);
    for (const auto& p : pats) {
        if (sdc_glob_match(p, name) || sdc_glob_match(p, base)) return true;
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
    if (max_fanout) oss << "Max fanout        : " << *max_fanout << "\n";
    if (max_transition_ns) oss << "Max transition    : " << *max_transition_ns << " ns\n";
    if (max_capacitance_pf) oss << "Max capacitance   : " << *max_capacitance_pf << " pF\n";
    return oss.str();
}

} // namespace neo::sta
