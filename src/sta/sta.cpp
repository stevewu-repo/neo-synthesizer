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

#include "neo/sta/sta.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <queue>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace neo::sta {

std::string StaReport::to_string() const {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(3);
    oss << "=== Neo STA & Area Report ===\n";
    oss << "  Clock period   : " << clock_period_ns << " ns";
    if (clock_uncertainty_ns > 0.0) {
        oss << " (uncertainty: -" << clock_uncertainty_ns << " ns)";
    }
    oss << "\n";
    oss << "  Worst arrival  : " << worst_arrival_ns << " ns\n";
    oss << "  Min slack      : " << min_slack_ns << " ns ("
        << (min_slack_ns >= -1e-9 ? "MET" : "VIOLATED") << ")\n";
    oss << "  WNS / TNS      : " << wns_ns << " ns / " << tns_ns << " ns"
        << " (" << violating_endpoints << "/" << total_endpoints << " violating)\n";
    if (!active_wire_load.empty()) {
        oss << "  Wire load model: " << active_wire_load
            << " (total Cwire=" << std::setprecision(4) << total_wire_cap_pf << " pF)\n"
            << std::setprecision(3);
    }
    oss << "  Total area     : " << total_area << " um^2\n";
    oss << "  Cells          : " << (comb_cells + seq_cells + macro_cells)
        << " (" << comb_cells << " comb, " << seq_cells << " seq";
    if (macro_cells > 0) oss << ", " << macro_cells << " macro";
    oss << ")\n";
    if (!cell_counts.empty()) {
        oss << "  Cell breakdown :";
        for (const auto& [name, cnt] : cell_counts) {
            oss << " " << name << "=" << cnt;
        }
        oss << "\n";
    }
    if (!critical_path.empty()) {
        oss << "  Critical path  :\n";
        for (const auto& st : critical_path) {
            oss << "    +" << std::setw(6) << st.stage_delay_ns << " ns"
                << " -> " << std::setw(6) << st.arrival_ns << " ns " << st.transition
                << "  [" << st.cell_type << " " << st.cell_name << "]"
                << "  net=" << st.signal_name
                << " (Cload=" << std::setprecision(4) << st.load_cap_pf << " pF"
                << ", slew=" << std::setprecision(3) << st.output_slew_ns << " ns)\n";
        }
    }
    return oss.str();
}

const PathGroupReport* StaReport::find_path_group(const std::string& name) const {
    for (const auto& pg : path_groups) {
        if (pg.name == name) return &pg;
    }
    return nullptr;
}

std::string StaReport::format_report_timing(uint32_t max_paths,
                                            int sig_digits,
                                            bool show_nets,
                                            const std::string& group_filter,
                                            const std::string& delay_type) const {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(std::clamp(sig_digits, 2, 6));

    auto emit_block = [&](const std::string& mode_str,
                          const std::vector<TimingPath>* src_paths) {
        oss << "****************************************\n"
            << "Report : timing\n"
            << "        -path full\n"
            << "        -delay " << mode_str << "\n";
        if (!group_filter.empty()) {
            oss << "        -group " << group_filter << "\n";
        }
        oss << "        -max_paths " << max_paths << "\n";
        if (src_paths && !src_paths->empty() && src_paths->front().is_pba) {
            oss << "        -pba_mode path\n";
        }
        oss << "Tool   : Neo Synthesizer\n"
            << "****************************************\n\n";

        if (!src_paths || src_paths->empty()) {
            if (!group_filter.empty()) {
                oss << "No constrained timing paths found in path group '" << group_filter << "'.\n";
            } else {
                oss << "No constrained timing paths found.\n";
            }
            return;
        }

        const size_t count = std::min<size_t>(max_paths, src_paths->size());
        for (size_t idx = 0; idx < count; ++idx) {
            const auto& tp = (*src_paths)[idx];
            const std::string grp_label = !tp.path_group.empty()
                                              ? tp.path_group
                                              : (tp.clock_name.empty() ? std::string("default") : tp.clock_name);
            oss << "  Startpoint: " << tp.startpoint << "\n"
                << "  Endpoint:   " << tp.endpoint << "\n"
                << "  Path Group: " << grp_label << "\n"
                << "  Path Type:  " << (tp.is_hold ? "min" : "max")
                << (tp.is_pba ? " [PBA]" : "") << "\n";
            if (!tp.launch_clock_name.empty() && tp.launch_clock_name != tp.clock_name) {
                oss << "  Launch Clk: " << tp.launch_clock_name
                    << " -> Capture Clk: " << tp.clock_name << "\n";
            }
            oss << "\n"
                << "  Point                                              Incr       Path\n"
                << "  --------------------------------------------------------------------\n";

            if (tp.input_delay_ns != 0.0) {
                oss << "  " << std::left << std::setw(48) << ("input external delay (" + tp.startpoint + ")")
                    << std::right << std::setw(10) << tp.input_delay_ns
                    << std::setw(10) << tp.input_delay_ns << "\n";
            }
            for (const auto& st : tp.steps) {
                std::string label = st.cell_name + " (" + st.cell_type + ")";
                oss << "  " << std::left << std::setw(48) << label
                    << std::right << std::setw(10) << st.stage_delay_ns
                    << std::setw(10) << st.arrival_ns << " " << st.transition << "\n";
                if (show_nets) {
                    oss << "    net: " << st.signal_name
                        << " (cap=" << st.load_cap_pf << " pF";
                    if (st.wire_cap_pf > 0.0 || st.wire_delay_ns > 0.0) {
                        oss << ", Cwire=" << st.wire_cap_pf << " pF, Rwire_d=" << st.wire_delay_ns << " ns";
                    }
                    oss << ", slew=" << st.output_slew_ns << " ns)\n";
                }
            }
            oss << "  " << std::left << std::setw(48) << "data arrival time"
                << std::right << std::setw(20) << tp.data_arrival_ns << "\n\n";

            const double clk_edge = tp.is_hold ? 0.0 : tp.clock_period_ns;
            oss << "  " << std::left << std::setw(48)
                << ("clock " + (tp.clock_name.empty() ? std::string("default") : tp.clock_name) + " (rise edge)")
                << std::right << std::setw(10) << clk_edge
                << std::setw(10) << clk_edge << "\n";
            double running_req = clk_edge;
            if (tp.clock_uncertainty_ns > 0.0) {
                const double unc_delta = tp.is_hold ? tp.clock_uncertainty_ns : -tp.clock_uncertainty_ns;
                running_req += unc_delta;
                oss << "  " << std::left << std::setw(48) << "clock uncertainty"
                    << std::right << std::setw(10) << unc_delta
                    << std::setw(10) << running_req << "\n";
            }
            if (tp.endpoint_is_port && tp.output_delay_ns != 0.0) {
                running_req -= tp.output_delay_ns;
                oss << "  " << std::left << std::setw(48) << "output external delay"
                    << std::right << std::setw(10) << (-tp.output_delay_ns)
                    << std::setw(10) << running_req << "\n";
            } else if (!tp.endpoint_is_port && tp.is_hold && tp.hold_ns != 0.0) {
                running_req += tp.hold_ns;
                oss << "  " << std::left << std::setw(48) << "library hold time"
                    << std::right << std::setw(10) << tp.hold_ns
                    << std::setw(10) << running_req << "\n";
            } else if (!tp.endpoint_is_port && !tp.is_hold && !tp.is_latch_endpoint && tp.setup_ns > 0.0) {
                running_req -= tp.setup_ns;
                oss << "  " << std::left << std::setw(48) << "library setup time"
                    << std::right << std::setw(10) << (-tp.setup_ns)
                    << std::setw(10) << running_req << "\n";
            }
            if (tp.time_borrowed_ns > 1e-9) {
                running_req += tp.time_borrowed_ns;
                oss << "  " << std::left << std::setw(48) << "time borrowed from endpoint"
                    << std::right << std::setw(10) << tp.time_borrowed_ns
                    << std::setw(10) << running_req << "\n";
            }
            oss << "  " << std::left << std::setw(48) << "data required time"
                << std::right << std::setw(20) << tp.data_required_ns << "\n"
                << "  --------------------------------------------------------------------\n"
                << "  " << std::left << std::setw(48)
                << (tp.slack_ns >= -1e-9 ? "slack (MET)" : "slack (VIOLATED)")
                << std::right << std::setw(20) << tp.slack_ns << "\n";
            if (tp.is_pba) {
                oss << "  " << std::left << std::setw(48) << "pba slack recovery (vs GBA)"
                    << std::right << std::setw(20) << (tp.slack_ns - tp.gba_slack_ns) << "\n";
            }
            oss << "\n";
        }
    };

    const bool want_max = (delay_type != "min");
    const bool want_min = (delay_type == "min" || delay_type == "min_max");
    if (want_max) {
        const std::vector<TimingPath>* src = &top_paths;
        if (!group_filter.empty()) {
            const PathGroupReport* pg = find_path_group(group_filter);
            src = pg ? &pg->top_paths : nullptr;
        }
        emit_block("max", src);
    }
    if (want_min) {
        std::vector<TimingPath> filtered_hold;
        const std::vector<TimingPath>* src = &hold_top_paths;
        if (!group_filter.empty()) {
            for (const auto& hp : hold_top_paths) {
                if (hp.path_group == group_filter) filtered_hold.push_back(hp);
            }
            src = &filtered_hold;
        }
        emit_block("min", src);
    }
    return oss.str();
}

std::string StaReport::format_report_area(const std::string& design_name) const {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(6);
    oss << "****************************************\n"
        << "Report : area\n"
        << "Design : " << design_name << "\n"
        << "Tool   : Neo Synthesizer\n"
        << "****************************************\n\n"
        << "Number of cells:                  " << (comb_cells + seq_cells + macro_cells) << "\n"
        << "Number of combinational cells:    " << comb_cells << "\n"
        << "Number of sequential cells:       " << seq_cells << "\n"
        << "Number of macros/black boxes:     " << macro_cells << "\n\n"
        << "Combinational area:               " << comb_area << "\n"
        << "Noncombinational area:            " << seq_area << "\n"
        << "Macro/Black Box area:             " << macro_area << "\n"
        << "Total cell area:                  " << total_area << "\n";
    return oss.str();
}

std::string StaReport::format_report_qor(const std::string& design_name) const {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(5);
    oss << "****************************************\n"
        << "Report : qor\n"
        << "Design : " << design_name << "\n"
        << "Tool   : Neo Synthesizer\n"
        << "****************************************\n\n";
    if (!path_groups.empty()) {
        for (const auto& pg : path_groups) {
            oss << "Timing Path Group '" << pg.name << "'";
            if (std::abs(pg.weight - 1.0) > 1e-6) {
                oss << " (weight " << std::setprecision(2) << pg.weight << std::setprecision(5) << ")";
            }
            oss << "\n"
                << "-----------------------------------\n"
                << "Levels of Logic:              " << pg.critical_levels << "\n"
                << "Critical Path Length:         " << pg.worst_arrival_ns << "\n"
                << "Critical Path Slack:          " << pg.min_slack_ns << "\n"
                << "Total Negative Slack:         " << pg.tns_ns << "\n"
                << "No. of Violating Paths:       " << pg.violating_endpoints << "\n"
                << "Total Endpoints:              " << pg.total_endpoints << "\n\n";
        }
        oss << "Design Summary (All Path Groups)\n"
            << "-----------------------------------\n"
            << "Critical Path Slack (WNS):    " << min_slack_ns << "\n"
            << "Total Negative Slack (TNS):   " << tns_ns << "\n"
            << "No. of Violating Paths:       " << violating_endpoints << "\n"
            << "Worst Hold Slack:             " << min_hold_slack_ns << "\n"
            << "Total Hold Violation:         " << hold_tns_ns << "\n"
            << "No. of Hold Violating Paths:  " << hold_violating_endpoints << "\n\n";
    } else {
        oss << "Timing Path Group '" << (top_paths.empty() || top_paths[0].clock_name.empty()
                                            ? "default"
                                            : top_paths[0].clock_name)
            << "'\n"
            << "-----------------------------------\n"
            << "Levels of Logic:              " << critical_path.size() << "\n"
            << "Critical Path Length:         " << worst_arrival_ns << "\n"
            << "Critical Path Slack:          " << min_slack_ns << "\n"
            << "Total Negative Slack:         " << tns_ns << "\n"
            << "No. of Violating Paths:       " << violating_endpoints << "\n\n";
    }
    oss << "Cell Count\n"
        << "-----------------------------------\n"
        << "Leaf Cell Count:              " << (comb_cells + seq_cells + macro_cells) << "\n"
        << "Combinational Cell Count:     " << comb_cells << "\n"
        << "Sequential Cell Count:        " << seq_cells << "\n"
        << "Macro Cell Count:             " << macro_cells << "\n\n"
        << "Area\n"
        << "-----------------------------------\n"
        << "Combinational Area:           " << comb_area << "\n"
        << "Noncombinational Area:        " << seq_area << "\n"
        << "Macro/Black Box Area:         " << macro_area << "\n"
        << "Cell Area:                    " << total_area << "\n";
    return oss.str();
}

namespace {

using namespace neo::ir;
using namespace neo::tech;

struct BitKey {
    WireId wire;
    uint32_t offset;
    bool operator==(const BitKey&) const = default;
};

struct BitKeyHash {
    size_t operator()(const BitKey& k) const {
        return (static_cast<size_t>(k.wire) << 16) ^ static_cast<size_t>(k.offset);
    }
};

std::string bit_name(const Module& mod, const BitKey& k) {
    const Wire& w = mod.wires[k.wire];
    if (w.width == 1) return w.name;
    return w.name + "[" + std::to_string(k.offset) + "]";
}

} // namespace

StaReport analyze(const ir::Module& mod,
                  const tech::LibertyLibrary& lib,
                  const StaConfig& cfg) {
    StaReport rep;
    const TimingConstraints* sdc = cfg.constraints ? &(*cfg.constraints) : nullptr;
    const double eff_period   = sdc ? sdc->effective_clock_period(cfg.clock_period_ns) : cfg.clock_period_ns;
    const double eff_unc      = sdc ? sdc->effective_setup_uncertainty() : 0.0;
    const double eff_clk_slew = sdc ? sdc->effective_clock_slew(cfg.clock_slew_ns) : cfg.clock_slew_ns;
    const std::string primary_clk = (sdc && !sdc->clocks.empty()) ? sdc->clocks.front().name : "default";

    rep.clock_period_ns      = eff_period;
    rep.clock_uncertainty_ns = eff_unc;
    rep.cell_slack.assign(mod.cells.size(), std::numeric_limits<double>::infinity());
    rep.cell_arrival.assign(mod.cells.size(), 0.0);
    rep.cell_delay.assign(mod.cells.size(), 0.0);
    rep.cell_load.assign(mod.cells.size(), 0.0);
    rep.cell_slew.assign(mod.cells.size(), 0.0);
    rep.cell_in_slew.assign(mod.cells.size(), eff_clk_slew);
    rep.cell_in_rwire.assign(mod.cells.size(), 0.0);
    rep.cell_crit_pin.assign(mod.cells.size(), {});
    rep.cell_crit_pred.assign(mod.cells.size(), std::numeric_limits<uint32_t>::max());

    // Build alias map from continuous connections (lhs -> rhs canonical bit).
    std::unordered_map<BitKey, BitKey, BitKeyHash> alias_to_src;
    for (const auto& conn : mod.connections) {
        auto lb = conn.lhs.to_bits();
        auto rb = conn.rhs.to_bits();
        for (size_t i = 0; i < lb.size(); ++i) {
            if (lb[i].is_wire() && rb[i].is_wire()) {
                alias_to_src[BitKey{*lb[i].wire, lb[i].offset}] = BitKey{*rb[i].wire, rb[i].offset};
            }
        }
    }

    auto resolve = [&](BitKey k) -> BitKey {
        for (int depth = 0; depth < 16; ++depth) {
            auto it = alias_to_src.find(k);
            if (it == alias_to_src.end() || it->second == k) break;
            k = it->second;
        }
        return k;
    };

    // Map each cell to its LibertyCell and accumulate area / counts / pin loads / fanouts.
    std::vector<const LibertyCell*> lcells(mod.cells.size(), nullptr);
    std::unordered_map<BitKey, double, BitKeyHash> pin_load_cap;
    std::unordered_map<BitKey, uint32_t, BitKeyHash> fanout_count;
    std::unordered_map<BitKey, CellId, BitKeyHash> driver_cell;
    std::unordered_set<BitKey, BitKeyHash> dff_q_bits;

    for (size_t i = 0; i < mod.cells.size(); ++i) {
        const Cell& c = mod.cells[i];
        if (c.kind == CellKind::Instance) {
            ++rep.macro_cells;
            const LibertyCell* lc = lib.find_cell(c.type_name);
            lcells[i] = lc;
            ++rep.cell_counts[c.type_name];
            if (!lc) continue;
            rep.total_area += lc->area;
            rep.macro_area += lc->area;
            for (const auto& pin : lc->pins) {
                auto pit = c.ports.find(pin.name);
                if (pit == c.ports.end() || pit->second.empty()) continue;
                for (const auto& sb : pit->second.to_bits()) {
                    if (!sb.is_wire()) continue;
                    BitKey bk = resolve(BitKey{*sb.wire, sb.offset});
                    if (pin.direction == PinDir::Input) {
                        pin_load_cap[bk] += pin.capacitance;
                        ++fanout_count[bk];
                    } else if (pin.direction == PinDir::Output) {
                        driver_cell[bk] = static_cast<CellId>(i);
                        dff_q_bits.insert(bk);
                    }
                }
            }
            continue;
        }
        if (c.kind != CellKind::TargetCell) {
            rep.ok = false;
            rep.errors.push_back("STA requires Liberty-mapped TargetCells (found " + c.name + ")");
            return rep;
        }
        const LibertyCell* lc = lib.find_cell(c.type_name);
        if (!lc) {
            rep.ok = false;
            rep.errors.push_back("STA: Liberty cell '" + c.type_name + "' not found in library");
            return rep;
        }
        lcells[i] = lc;
        rep.total_area += lc->area;
        ++rep.cell_counts[lc->name];
        if (lc->is_sequential || lc->is_clock_gate) {
            ++rep.seq_cells;
            rep.seq_area += lc->area;
        } else {
            ++rep.comb_cells;
            rep.comb_area += lc->area;
        }

        for (const auto& pin : lc->pins) {
            auto pit = c.ports.find(pin.name);
            if (pit == c.ports.end() || pit->second.empty()) continue;
            SigBit sb = pit->second.bit(0);
            if (!sb.is_wire()) continue;
            BitKey bk = resolve(BitKey{*sb.wire, sb.offset});
            if (pin.direction == PinDir::Input) {
                pin_load_cap[bk] += pin.capacitance;
                ++fanout_count[bk];
            } else if (pin.direction == PinDir::Output) {
                if (!lc->is_clock_gate) {
                    driver_cell[bk] = static_cast<CellId>(i);
                    if (lc->is_sequential) dff_q_bits.insert(bk);
                }
            }
        }
    }

    // Add per-port primary output load capacitance.
    for (const auto& w : mod.wires) {
        if (w.port_dir == PortDir::Output) {
            for (uint32_t b = 0; b < w.width; ++b) {
                BitKey bk = resolve(BitKey{w.id, b});
                std::string pname = bit_name(mod, BitKey{w.id, b});
                double port_load = sdc ? sdc->output_load(pname, cfg.output_load_pf) : cfg.output_load_pf;
                pin_load_cap[bk] += port_load;
                ++fanout_count[bk];
            }
        }
    }

    // Apply Liberty Wire Load Model (WLM) if explicitly requested via StaConfig or SDC:
    // adds wire capacitance to driver load and computes exact per-sink Elmore RC wire delay
    // matching PrimeTime's `balanced_tree` / `worst_case_tree` / `best_case_tree` formulas.
    std::unordered_map<BitKey, double, BitKeyHash> load_cap = pin_load_cap;
    struct WireNetRc {
        double r_branch      = 0.0; // Balanced: r_wire / fo (ns/pF); 0 otherwise
        double c_wire_branch = 0.0; // Balanced: c_wire / fo (pF); 0 otherwise
        double flat_delay    = 0.0; // WorstCase: r_wire * (c_pins + c_wire) (ns); 0 otherwise
    };
    std::unordered_map<BitKey, WireNetRc, BitKeyHash> net_wire_rc;
    std::unordered_map<BitKey, double, BitKeyHash> net_wire_cap;

    const std::string req_wlm = !cfg.wire_load_model.empty()
                                    ? cfg.wire_load_model
                                    : (sdc ? sdc->wire_load_model : std::string{});
    const WireLoadModel* wlm = nullptr;
    if (req_wlm == "auto") {
        wlm = lib.select_wire_load(rep.total_area, sdc ? sdc->wire_load_selection_group : "");
    } else if (!req_wlm.empty()) {
        wlm = lib.find_wire_load(req_wlm);
    }
    if (wlm) {
        rep.active_wire_load = wlm->name;
        const WireTreeType tree = cfg.wire_tree_type.value_or(lib.default_tree_type);
        for (const auto& [bk, fo] : fanout_count) {
            if (fo == 0) continue;
            const double len = wlm->estimate_length(fo);
            if (len <= 0.0) continue;
            const double c_wire = wlm->capacitance * len * lib.cap_scale_to_pf;
            // In Synopsys Liberty, wire_load resistance is expressed in library RC units
            // (`time_unit / capacitive_load_unit`, e.g. 1ns / 1ff = 1000 ns/pF on Nangate45),
            // NOT `pulling_resistance_unit`, matching PrimeTime's exact net delay calculation.
            const double r_wire = wlm->resistance * len * (lib.time_scale_to_ns / lib.cap_scale_to_pf);
            const double c_pins = pin_load_cap.contains(bk) ? pin_load_cap[bk] : 0.0;
            load_cap[bk] = c_pins + c_wire;
            net_wire_cap[bk] = c_wire;
            rep.total_wire_cap_pf += c_wire;

            if (r_wire > 0.0 && tree != WireTreeType::BestCase) {
                WireNetRc rc;
                if (tree == WireTreeType::Balanced) {
                    // Exact PrimeTime balanced_tree per-sink formula:
                    //   wire_delay(sink) = (r_wire / fo) * (c_sink_pin + c_wire / fo)
                    const double inv_fo = 1.0 / static_cast<double>(fo);
                    rc.r_branch      = r_wire * inv_fo;
                    rc.c_wire_branch = c_wire * inv_fo;
                } else {
                    // worst_case_tree: full wire resistance drives full wire + all pin loads
                    rc.flat_delay = r_wire * (c_pins + c_wire);
                }
                net_wire_rc[bk] = rc;
            }
        }
    }

    auto get_sink_wire_delay = [&](const BitKey& bk, double sink_pin_cap_pf) -> double {
        auto it = net_wire_rc.find(bk);
        if (it == net_wire_rc.end()) return 0.0;
        const auto& rc = it->second;
        if (rc.r_branch > 0.0) return rc.r_branch * (sink_pin_cap_pf + rc.c_wire_branch);
        return rc.flat_delay;
    };
    auto get_net_r_branch = [&](const BitKey& bk) -> double {
        auto it = net_wire_rc.find(bk);
        return (it == net_wire_rc.end()) ? 0.0 : it->second.r_branch;
    };
    auto get_wire_cap = [&](const BitKey& bk) -> double {
        auto it = net_wire_cap.find(bk);
        return it == net_wire_cap.end() ? 0.0 : it->second;
    };
    // Synopsys PrimeTime wire-load models add balanced/worst-case Elmore delay to pin arrival
    // without inflating sink transition time (`Trans(sink_in) == Trans(drv_out)`).
    auto degrade_slew = [](double drv_slew, double /*wire_delay*/) -> double {
        return drv_slew;
    };

    // Topological sort of combinational cells.
    auto is_comb_cell = [&](size_t idx) {
        return mod.cells[idx].kind == CellKind::TargetCell && lcells[idx] &&
               !lcells[idx]->is_sequential && !lcells[idx]->is_clock_gate && !lcells[idx]->is_macro;
    };
    std::vector<uint32_t> indeg(mod.cells.size(), 0);
    std::vector<std::vector<CellId>> adj(mod.cells.size());
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        if (!is_comb_cell(i)) continue;
        const LibertyCell* lc = lcells[i];
        const Cell& c = mod.cells[i];
        std::unordered_set<CellId> seen_preds;
        for (const auto& pin : lc->pins) {
            if (pin.direction != PinDir::Input) continue;
            auto pit = c.ports.find(pin.name);
            if (pit == c.ports.end() || pit->second.empty()) continue;
            SigBit sb = pit->second.bit(0);
            if (!sb.is_wire()) continue;
            BitKey bk = resolve(BitKey{*sb.wire, sb.offset});
            auto dit = driver_cell.find(bk);
            if (dit != driver_cell.end() && is_comb_cell(dit->second)) {
                if (seen_preds.insert(dit->second).second) {
                    adj[dit->second].push_back(static_cast<CellId>(i));
                    ++indeg[i];
                }
            }
        }
    }

    std::queue<CellId> q;
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        if (is_comb_cell(i) && indeg[i] == 0) q.push(static_cast<CellId>(i));
    }
    std::vector<CellId> topo;
    topo.reserve(rep.comb_cells);
    while (!q.empty()) {
        CellId u = q.front();
        q.pop();
        topo.push_back(u);
        for (CellId v : adj[u]) {
            if (--indeg[v] == 0) q.push(v);
        }
    }

    // --- Case analysis (set_case_analysis) constant propagation ---
    std::unordered_map<BitKey, uint8_t, BitKeyHash> case_const;
    if (sdc && !sdc->case_analysis.empty()) {
        for (const auto& w : mod.wires) {
            for (uint32_t b = 0; b < w.width; ++b) {
                BitKey raw_bk{w.id, b};
                std::string bnm = bit_name(mod, raw_bk);
                if (auto it = sdc->case_analysis.find(bnm); it != sdc->case_analysis.end()) {
                    case_const[resolve(raw_bk)] = it->second;
                } else if (auto it2 = sdc->case_analysis.find(w.name); it2 != sdc->case_analysis.end()) {
                    case_const[resolve(raw_bk)] = it2->second;
                }
            }
        }
        // Also match explicit cell/pin targets (e.g. u_mux/Z or u_reg/Q).
        for (size_t i = 0; i < mod.cells.size(); ++i) {
            const Cell& c = mod.cells[i];
            for (const auto& [pname, sig] : c.ports) {
                std::string cp = c.name + "/" + pname;
                if (auto it = sdc->case_analysis.find(cp); it != sdc->case_analysis.end()) {
                    for (const auto& sb : sig.to_bits()) {
                        if (sb.is_wire()) case_const[resolve(BitKey{*sb.wire, sb.offset})] = it->second;
                    }
                }
            }
        }
        // Propagate constants forward through combinational gates via exact Liberty BoolExpr evaluation.
        for (CellId cid : topo) {
            const Cell& c = mod.cells[cid];
            const LibertyCell* lc = lcells[cid];
            std::map<std::string, uint8_t> known_in;
            std::vector<std::string> unk_in;
            for (const auto& pin : lc->pins) {
                if (pin.direction != PinDir::Input) continue;
                auto pit = c.ports.find(pin.name);
                if (pit == c.ports.end() || pit->second.empty()) continue;
                SigBit sb = pit->second.bit(0);
                if (sb.is_const()) {
                    known_in[pin.name] = (sb.constant == Bit::One) ? 1 : 0;
                } else if (sb.is_wire()) {
                    BitKey bk = resolve(BitKey{*sb.wire, sb.offset});
                    if (auto cit = case_const.find(bk); cit != case_const.end()) {
                        known_in[pin.name] = cit->second;
                    } else {
                        unk_in.push_back(pin.name);
                    }
                }
            }
            if (known_in.empty() || unk_in.size() > 4) continue;
            for (const auto* outp : lc->output_pins()) {
                if (!outp->function.has_value()) continue;
                auto opit = c.ports.find(outp->name);
                if (opit == c.ports.end() || opit->second.empty() || !opit->second.bit(0).is_wire()) continue;
                bool seen0 = false, seen1 = false;
                const uint32_t combos = 1u << unk_in.size();
                std::map<std::string, bool> env;
                for (const auto& [k, v] : known_in) env[k] = (v != 0);
                for (uint32_t m = 0; m < combos; ++m) {
                    for (size_t ui = 0; ui < unk_in.size(); ++ui) env[unk_in[ui]] = ((m >> ui) & 1u) != 0;
                    if (outp->function->eval(env)) seen1 = true;
                    else seen0 = true;
                    if (seen0 && seen1) break;
                }
                if (seen0 != seen1) {
                    SigBit ob = opit->second.bit(0);
                    case_const[resolve(BitKey{*ob.wire, ob.offset})] = seen1 ? 1 : 0;
                }
            }
        }
        rep.case_constant_nets = static_cast<uint32_t>(case_const.size());
    }

    auto is_arc_pruned = [&](CellId cid, const std::string& in_pin, const LibertyPin* outp) -> bool {
        const Cell& c = mod.cells[cid];
        const LibertyCell* lc = lcells[cid];
        if (sdc && !sdc->disable_timings.empty() &&
            sdc->is_arc_disabled(c.name, in_pin, outp->name)) {
            rep.disabled_arc_count++;
            return true;
        }
        if (case_const.empty()) return false;
        auto ipit = c.ports.find(in_pin);
        if (ipit != c.ports.end() && !ipit->second.empty() && ipit->second.bit(0).is_wire()) {
            SigBit sb = ipit->second.bit(0);
            if (case_const.contains(resolve(BitKey{*sb.wire, sb.offset}))) return true;
        }
        // Check if known case_analysis inputs block sensitivity of outp wrt in_pin (e.g. MUX select).
        if (!outp->function.has_value()) return false;
        std::map<std::string, uint8_t> known_in;
        std::vector<std::string> unk_other;
        for (const auto& pin : lc->pins) {
            if (pin.direction != PinDir::Input || pin.name == in_pin) continue;
            auto pit = c.ports.find(pin.name);
            if (pit == c.ports.end() || pit->second.empty()) continue;
            SigBit sb = pit->second.bit(0);
            if (sb.is_const()) {
                known_in[pin.name] = (sb.constant == Bit::One) ? 1 : 0;
            } else if (sb.is_wire()) {
                BitKey bk = resolve(BitKey{*sb.wire, sb.offset});
                if (auto cit = case_const.find(bk); cit != case_const.end()) {
                    known_in[pin.name] = cit->second;
                } else {
                    unk_other.push_back(pin.name);
                }
            }
        }
        if (known_in.empty() || unk_other.size() > 4) return false;
        const uint32_t combos = 1u << unk_other.size();
        std::map<std::string, bool> env;
        for (const auto& [k, v] : known_in) env[k] = (v != 0);
        for (uint32_t m = 0; m < combos; ++m) {
            for (size_t ui = 0; ui < unk_other.size(); ++ui) env[unk_other[ui]] = ((m >> ui) & 1u) != 0;
            env[in_pin] = false;
            bool v0 = outp->function->eval(env);
            env[in_pin] = true;
            bool v1 = outp->function->eval(env);
            if (v0 != v1) return false; // sensitive!
        }
        return true; // completely insensitive under case_analysis
    };

    // --- Multi-clock domain resolution ---
    std::vector<std::string> clock_names;
    std::unordered_map<std::string, int> clock_name_to_idx;
    if (sdc && !sdc->clocks.empty()) {
        for (const auto& cd : sdc->clocks) {
            clock_name_to_idx[cd.name] = static_cast<int>(clock_names.size());
            clock_names.push_back(cd.name);
        }
    } else {
        clock_name_to_idx[primary_clk] = 0;
        clock_names.push_back(primary_clk);
    }
    rep.num_clocks = static_cast<uint32_t>(clock_names.size());

    // Map clock net bits -> clock index (propagated through buffers/inverters/ICGs).
    std::unordered_map<BitKey, int, BitKeyHash> bit_clock_idx;
    if (sdc && sdc->clocks.size() > 1) {
        for (size_t ci_idx = 0; ci_idx < sdc->clocks.size(); ++ci_idx) {
            const auto& cd = sdc->clocks[ci_idx];
            for (const auto& pn : cd.port_names) {
                for (const auto& w : mod.wires) {
                    if (w.name == pn || sdc_glob_match(pn, w.name)) {
                        for (uint32_t b = 0; b < w.width; ++b) {
                            bit_clock_idx[resolve(BitKey{w.id, b})] = static_cast<int>(ci_idx);
                        }
                    }
                }
            }
            if (cd.is_generated && !cd.source_pin.empty()) {
                for (size_t i = 0; i < mod.cells.size(); ++i) {
                    const Cell& c = mod.cells[i];
                    for (const auto& [pname, sig] : c.ports) {
                        std::string cp = c.name + "/" + pname;
                        if (cp == cd.source_pin || c.name == cd.source_pin) {
                            for (const auto& sb : sig.to_bits()) {
                                if (sb.is_wire()) bit_clock_idx[resolve(BitKey{*sb.wire, sb.offset})] = static_cast<int>(ci_idx);
                            }
                        }
                    }
                }
            }
        }
        // Propagate clock tags through clock buffers/inverters (topo) and ICGs.
        for (int pass = 0; pass < 2; ++pass) {
            for (CellId cid : topo) {
                const Cell& c = mod.cells[cid];
                const LibertyCell* lc = lcells[cid];
                int found_clk = -1;
                for (const auto& pin : lc->pins) {
                    if (pin.direction != PinDir::Input) continue;
                    auto pit = c.ports.find(pin.name);
                    if (pit == c.ports.end() || pit->second.empty() || !pit->second.bit(0).is_wire()) continue;
                    SigBit sb = pit->second.bit(0);
                    if (auto it = bit_clock_idx.find(resolve(BitKey{*sb.wire, sb.offset})); it != bit_clock_idx.end()) {
                        found_clk = it->second;
                        break;
                    }
                }
                if (found_clk >= 0) {
                    for (const auto* outp : lc->output_pins()) {
                        auto opit = c.ports.find(outp->name);
                        if (opit != c.ports.end() && !opit->second.empty() && opit->second.bit(0).is_wire()) {
                            SigBit ob = opit->second.bit(0);
                            BitKey obk = resolve(BitKey{*ob.wire, ob.offset});
                            if (!bit_clock_idx.contains(obk)) bit_clock_idx[obk] = found_clk;
                        }
                    }
                }
            }
            for (size_t i = 0; i < mod.cells.size(); ++i) {
                const LibertyCell* lc = lcells[i];
                if (!lc || !lc->is_clock_gate || !lc->icg.has_value()) continue;
                auto cpit = mod.cells[i].ports.find(lc->icg->clk_pin);
                auto opit = mod.cells[i].ports.find(lc->icg->out_pin);
                if (cpit == mod.cells[i].ports.end() || opit == mod.cells[i].ports.end() ||
                    cpit->second.empty() || opit->second.empty()) continue;
                SigBit cb = cpit->second.bit(0), ob = opit->second.bit(0);
                if (cb.is_wire() && ob.is_wire()) {
                    if (auto it = bit_clock_idx.find(resolve(BitKey{*cb.wire, cb.offset})); it != bit_clock_idx.end()) {
                        bit_clock_idx[resolve(BitKey{*ob.wire, ob.offset})] = it->second;
                    }
                }
            }
        }
    }

    std::vector<int> cell_clock_idx(mod.cells.size(), 0);
    if (clock_names.size() > 1) {
        for (size_t i = 0; i < mod.cells.size(); ++i) {
            const LibertyCell* lc = lcells[i];
            if (!lc) continue;
            std::string clk_pin;
            if (lc->is_clock_gate && lc->icg.has_value()) clk_pin = lc->icg->clk_pin;
            else if (lc->is_latch && lc->latch.has_value()) clk_pin = lc->latch->enable_pin;
            else if (lc->is_sequential && lc->ff.has_value()) clk_pin = lc->ff->clocked_on;
            else if (mod.cells[i].kind == CellKind::Instance) {
                for (const auto& p : lc->pins) {
                    if (p.is_clock) { clk_pin = p.name; break; }
                }
            }
            if (clk_pin.empty()) continue;
            auto pit = mod.cells[i].ports.find(clk_pin);
            if (pit != mod.cells[i].ports.end() && !pit->second.empty() && pit->second.bit(0).is_wire()) {
                SigBit cb = pit->second.bit(0);
                if (auto it = bit_clock_idx.find(resolve(BitKey{*cb.wire, cb.offset})); it != bit_clock_idx.end()) {
                    cell_clock_idx[i] = it->second;
                }
            }
        }
    }

    // Forward pass: Separate Rise (0) / Fall (1) Max & Min Arrival Time (AT), 2D NLDM Slew propagation,
    // and multi-domain tag tracking (per clock domain + from-reg vs from-port).
    using Rf2 = std::array<double, 2>;
    struct PredInfo {
        bool has_pred = false;
        CellId cell = kInvalidId;
        BitKey in_bit{};
        uint8_t in_rf = 0; // 0 = Rise, 1 = Fall
        double stage_delay = 0.0;
        double load_pf = 0.0;
        double out_slew = 0.0;
        double wire_delay = 0.0;
        double wire_cap = 0.0;
    };
    // Multi-tag launch propagation:
    //   tag_id = clock_idx * 2 + (is_port ? 1 : 0)
    // Every net stores only the active TagSlots reaching it (typically 1-2 per net).
    struct TagSlot {
        int tag_id = 0; // clock_idx * 2 + (is_port ? 1 : 0)
        Rf2 at  = {-1.0, -1.0};
        Rf2 ind = {0.0, 0.0};
        std::array<std::string, 2> sp;
        std::array<PredInfo, 2> pred;
    };
    auto find_or_add_slot = [](std::vector<TagSlot>& vec, int tag_id) -> TagSlot& {
        for (auto& s : vec) {
            if (s.tag_id == tag_id) return s;
        }
        vec.push_back(TagSlot{});
        vec.back().tag_id = tag_id;
        return vec.back();
    };
    auto find_slot_const = [](const std::vector<TagSlot>& vec, int tag_id) -> const TagSlot* {
        for (const auto& s : vec) {
            if (s.tag_id == tag_id) return &s;
        }
        return nullptr;
    };

    std::unordered_map<BitKey, Rf2, BitKeyHash> arrival;
    std::unordered_map<BitKey, Rf2, BitKeyHash> slew;
    std::unordered_map<BitKey, std::array<PredInfo, 2>, BitKeyHash> pred;
    std::unordered_map<BitKey, std::array<std::string, 2>, BitKeyHash> startpoint;
    std::unordered_map<BitKey, Rf2, BitKeyHash> start_in_delay;
    std::unordered_map<BitKey, std::vector<TagSlot>, BitKeyHash> tag_slots;

    // Early (min-delay / hold) forward state
    std::unordered_map<BitKey, Rf2, BitKeyHash> min_arrival;
    std::unordered_map<BitKey, Rf2, BitKeyHash> min_slew;
    std::unordered_map<BitKey, std::array<PredInfo, 2>, BitKeyHash> min_pred;
    std::unordered_map<BitKey, std::array<std::string, 2>, BitKeyHash> min_sp;
    std::unordered_map<BitKey, Rf2, BitKeyHash> min_ind;
    std::unordered_map<BitKey, std::array<int, 2>, BitKeyHash> min_tag_id;

    auto valid_in_rf = [](TimingSense sense, int out_rf, int in_rf) -> bool {
        if (sense == TimingSense::PositiveUnate) return in_rf == out_rf;
        if (sense == TimingSense::NegativeUnate) return in_rf != out_rf;
        return true; // NonUnate: both rise and fall inputs can cause out_rf
    };

    for (const auto& w : mod.wires) {
        if (w.port_dir == PortDir::Input || w.port_dir == PortDir::InOut) {
            const bool is_clk = sdc && sdc->is_clock_port(w.name);
            for (uint32_t b = 0; b < w.width; ++b) {
                BitKey bk{w.id, b};
                BitKey rbk = resolve(bk);
                if (case_const.contains(rbk)) continue; // forced constant by set_case_analysis
                std::string pname = bit_name(mod, bk);
                int pclk_idx = 0;
                if (sdc && !is_clk) {
                    std::string pclk = sdc->port_clock(pname);
                    if (auto cit = clock_name_to_idx.find(pclk); cit != clock_name_to_idx.end()) {
                        pclk_idx = cit->second;
                    }
                }
                double in_del = is_clk ? 0.0
                                       : (sdc ? sdc->input_delay_max(pname, cfg.input_delay_ns)
                                              : cfg.input_delay_ns);
                double in_del_min = is_clk ? 0.0
                                           : (sdc ? sdc->input_delay_min(pname, cfg.input_delay_ns)
                                                  : cfg.input_delay_ns);
                double in_sl  = is_clk ? eff_clk_slew
                                       : (sdc ? sdc->input_slew(pname, cfg.input_slew_ns)
                                              : cfg.input_slew_ns);
                // Store driver-side arrival/slew; per-sink wire RC delay is applied at each
                // downstream sink pin using its exact Liberty pin capacitance.
                arrival[bk]        = {in_del, in_del};
                slew[bk]           = {in_sl, in_sl};
                startpoint[bk]     = {pname, pname};
                start_in_delay[bk] = {in_del, in_del};
                if (!is_clk) {
                    const int tid = pclk_idx * 2 + 1;
                    auto& ts = find_or_add_slot(tag_slots[bk], tid);
                    ts.at  = {in_del, in_del};
                    ts.ind = {in_del, in_del};
                    ts.sp  = {pname, pname};

                    min_arrival[bk] = {in_del_min, in_del_min};
                    min_slew[bk]    = {in_sl, in_sl};
                    min_sp[bk]      = {pname, pname};
                    min_ind[bk]     = {in_del_min, in_del_min};
                    min_tag_id[bk]  = {tid, tid};
                }
            }
        }
    }
    // Track transparent latches for Tier-1/Tier-2 iterative time borrowing.
    struct LatchState {
        CellId cid           = kInvalidId;
        int clk_idx          = 0;
        bool en_pos          = true;
        double period        = 1.0;
        double t_open_cap    = 1.0; // incoming opening edge (T for DLH, T/2 for DLL)
        double t_launch_base = 0.0; // outgoing launch base  (0 for DLH, T/2 for DLL)
        double window_ns     = 0.5; // transparent window duration
        double borrowed_ns   = 0.0;
        double max_borrow_ns = 0.0;
    };
    std::vector<LatchState> latches;
    std::unordered_map<CellId, size_t> cell_to_latch_idx;

    for (size_t i = 0; i < mod.cells.size(); ++i) {
        const LibertyCell* lc = lcells[i];
        if (!lc) continue;
        if (lc->is_latch && lc->latch.has_value()) {
            const int cclk_l = cell_clock_idx[i];
            const std::string& lclk_nm = clock_names[static_cast<size_t>(cclk_l)];
            const double per = sdc ? sdc->effective_clock_period(cfg.clock_period_ns, lclk_nm) : eff_period;
            double fall_edge = per * 0.5;
            if (sdc) {
                if (const auto* cd = sdc->find_clock(lclk_nm); cd && cd->fall_edge_ns > 0.0) {
                    fall_edge = cd->fall_edge_ns;
                }
            }
            const bool en_pos = lc->latch->enable_active_high;
            LatchState ls;
            ls.cid           = static_cast<CellId>(i);
            ls.clk_idx       = cclk_l;
            ls.en_pos        = en_pos;
            ls.period        = per;
            ls.window_ns     = en_pos ? fall_edge : std::max(0.0, per - fall_edge);
            ls.t_open_cap    = en_pos ? per : fall_edge;
            ls.t_launch_base = en_pos ? 0.0 : fall_edge;
            ls.max_borrow_ns = ls.window_ns;
            cell_to_latch_idx[ls.cid] = latches.size();
            latches.push_back(ls);
            rep.latch_cells++;
        }
        const int cclk = cell_clock_idx[i];
        const int reg_tid = cclk * 2;
        const double clk_sl_i = sdc ? sdc->effective_clock_slew(cfg.clock_slew_ns, clock_names[cclk])
                                    : eff_clk_slew;
        if (mod.cells[i].kind == CellKind::Instance) {
            for (const auto& pin : lc->pins) {
                if (pin.direction != PinDir::Output) continue;
                auto pit = mod.cells[i].ports.find(pin.name);
                if (pit == mod.cells[i].ports.end() || pit->second.empty()) continue;
                for (const auto& qb : pit->second.to_bits()) {
                    if (!qb.is_wire()) continue;
                    BitKey bk = resolve(BitKey{*qb.wire, qb.offset});
                    if (case_const.contains(bk)) continue;
                    double cap = load_cap[bk];
                    Rf2 tcq = {0.0, 0.0};
                    Rf2 tcq_min = {std::numeric_limits<double>::infinity(),
                                   std::numeric_limits<double>::infinity()};
                    Rf2 qsl = {clk_sl_i, clk_sl_i};
                    for (const auto& arc : pin.timing_arcs) {
                        if (arc.timing_type == "rising_edge" || arc.timing_type == "falling_edge") {
                            for (int rf = 0; rf < 2; ++rf) {
                                double d = arc.delay(rf, cap, clk_sl_i);
                                tcq[rf]     = std::max(tcq[rf], d);
                                tcq_min[rf] = std::min(tcq_min[rf], d);
                                qsl[rf]     = std::max(qsl[rf], arc.transition(rf, cap, clk_sl_i));
                            }
                        }
                    }
                    for (int rf = 0; rf < 2; ++rf) {
                        if (!std::isfinite(tcq_min[rf])) tcq_min[rf] = tcq[rf];
                    }
                    double wc = get_wire_cap(bk);
                    arrival[bk]        = tcq;
                    slew[bk]           = qsl;
                    startpoint[bk]     = {mod.cells[i].name, mod.cells[i].name};
                    start_in_delay[bk] = {0.0, 0.0};
                    pred[bk] = {
                        PredInfo{false, static_cast<CellId>(i), bk, 0, tcq[0], cap, qsl[0], 0.0, wc},
                        PredInfo{false, static_cast<CellId>(i), bk, 1, tcq[1], cap, qsl[1], 0.0, wc},
                    };
                    {
                        auto& ts = find_or_add_slot(tag_slots[bk], reg_tid);
                        ts.at   = tcq;
                        ts.ind  = {0.0, 0.0};
                        ts.sp   = {mod.cells[i].name, mod.cells[i].name};
                        ts.pred = pred[bk];
                    }
                    min_arrival[bk] = tcq_min;
                    min_slew[bk]    = qsl;
                    min_sp[bk]      = {mod.cells[i].name, mod.cells[i].name};
                    min_ind[bk]     = {0.0, 0.0};
                    min_tag_id[bk]  = {reg_tid, reg_tid};
                    min_pred[bk]    = {
                        PredInfo{false, static_cast<CellId>(i), bk, 0, tcq_min[0], cap, qsl[0], 0.0, wc},
                        PredInfo{false, static_cast<CellId>(i), bk, 1, tcq_min[1], cap, qsl[1], 0.0, wc},
                    };
                    double max_tcq = std::max(tcq[0], tcq[1]);
                    double max_qsl = std::max(qsl[0], qsl[1]);
                    rep.cell_arrival[i] = std::max(rep.cell_arrival[i], max_tcq);
                    rep.cell_delay[i]   = std::max(rep.cell_delay[i], max_tcq);
                    rep.cell_load[i]    = std::max(rep.cell_load[i], cap);
                    rep.cell_slew[i]    = std::max(rep.cell_slew[i], max_qsl);
                    rep.cell_in_slew[i] = clk_sl_i;
                }
            }
            continue;
        }
        if (!lc->is_sequential) continue;
        // Launch exact per-pin clk-to-Q/QN arrival and slew across every connected sequential
        // output pin (both Q and QN when DFF.QN inverter absorption is active).
        for (const auto* outp : lc->output_pins()) {
            auto pit = mod.cells[i].ports.find(outp->name);
            if (pit == mod.cells[i].ports.end() || pit->second.empty()) continue;
            SigBit qb = pit->second.bit(0);
            if (!qb.is_wire()) continue;
            BitKey bk = resolve(BitKey{*qb.wire, qb.offset});
            if (case_const.contains(bk)) continue;
            double cap = load_cap[bk];
            double wc  = get_wire_cap(bk);
            auto pin_tcq_rf = [&](int rf, bool take_min) -> double {
                double best = take_min ? std::numeric_limits<double>::infinity() : 0.0;
                bool found = false;
                for (const auto& arc : outp->timing_arcs) {
                    if (arc.timing_type == "rising_edge" || arc.timing_type == "falling_edge" ||
                        arc.timing_type.empty()) {
                        double d = arc.delay(rf, cap, clk_sl_i);
                        best = take_min ? std::min(best, d) : std::max(best, d);
                        found = true;
                    }
                }
                return found ? best : lc->clk_to_q_delay_rf(rf, cap, clk_sl_i);
            };
            auto pin_qsl_rf = [&](int rf) -> double {
                double worst = 0.0;
                for (const auto& arc : outp->timing_arcs) {
                    if (arc.timing_type == "rising_edge" || arc.timing_type == "falling_edge" ||
                        arc.timing_type.empty()) {
                        worst = std::max(worst, arc.transition(rf, cap, clk_sl_i));
                    }
                }
                return worst > 0.0 ? worst : lc->clk_to_q_slew_rf(rf, cap, clk_sl_i);
            };
            const double launch_base =
                (lc->is_latch && cell_to_latch_idx.contains(static_cast<CellId>(i)))
                    ? latches[cell_to_latch_idx[static_cast<CellId>(i)]].t_launch_base
                    : 0.0;
            Rf2 tcq     = {launch_base + pin_tcq_rf(0, false), launch_base + pin_tcq_rf(1, false)};
            Rf2 tcq_min = {launch_base + pin_tcq_rf(0, true),  launch_base + pin_tcq_rf(1, true)};
            Rf2 qsl     = {pin_qsl_rf(0),                      pin_qsl_rf(1)};
            arrival[bk]        = tcq;
            slew[bk]           = qsl;
            startpoint[bk]     = {mod.cells[i].name, mod.cells[i].name};
            start_in_delay[bk] = {0.0, 0.0};
            pred[bk] = {
                PredInfo{false, static_cast<CellId>(i), bk, 0, pin_tcq_rf(0, false), cap, qsl[0], 0.0, wc},
                PredInfo{false, static_cast<CellId>(i), bk, 1, pin_tcq_rf(1, false), cap, qsl[1], 0.0, wc},
            };
            {
                auto& ts = find_or_add_slot(tag_slots[bk], reg_tid);
                ts.at   = tcq;
                ts.ind  = {0.0, 0.0};
                ts.sp   = {mod.cells[i].name, mod.cells[i].name};
                ts.pred = pred[bk];
            }
            min_arrival[bk] = tcq_min;
            min_slew[bk]    = qsl;
            min_sp[bk]      = {mod.cells[i].name, mod.cells[i].name};
            min_ind[bk]     = {0.0, 0.0};
            min_tag_id[bk]  = {reg_tid, reg_tid};
            min_pred[bk]    = {
                PredInfo{false, static_cast<CellId>(i), bk, 0, tcq_min[0], cap, qsl[0], 0.0, wc},
                PredInfo{false, static_cast<CellId>(i), bk, 1, tcq_min[1], cap, qsl[1], 0.0, wc},
            };
            rep.cell_arrival[i] = std::max(rep.cell_arrival[i], std::max(tcq[0], tcq[1]));
            rep.cell_delay[i]   = std::max(rep.cell_delay[i],   std::max(tcq[0], tcq[1]));
            rep.cell_load[i]    = std::max(rep.cell_load[i],    cap);
            rep.cell_slew[i]    = std::max(rep.cell_slew[i],    std::max(qsl[0], qsl[1]));
            rep.cell_in_slew[i] = clk_sl_i;
        }
    }

    auto run_comb_topo_pass = [&]() {
    for (CellId cid : topo) {
        const Cell& c = mod.cells[cid];
        const LibertyCell* lc = lcells[cid];
        for (const auto* outp : lc->output_pins()) {
            auto opit = c.ports.find(outp->name);
            if (opit == c.ports.end() || opit->second.empty()) continue;
            SigBit ob = opit->second.bit(0);
            if (!ob.is_wire()) continue;
            BitKey obk = resolve(BitKey{*ob.wire, ob.offset});
            if (case_const.contains(obk)) continue; // output forced constant by set_case_analysis
            double cap = load_cap[obk];
            double wc  = get_wire_cap(obk);

            Rf2 best_at  = {-1.0, -1.0};
            Rf2 worst_sl = {0.0, 0.0};
            double worst_in_sl = cfg.input_slew_ns;
            std::array<PredInfo, 2> best_pred;
            best_pred[0].cell = cid; best_pred[0].load_pf = cap; best_pred[0].wire_cap = wc;
            best_pred[1].cell = cid; best_pred[1].load_pf = cap; best_pred[1].wire_cap = wc;
            std::array<std::string, 2> best_sp;
            std::array<std::string, 2> best_in_pin;
            Rf2 best_ind = {0.0, 0.0};
            std::vector<TagSlot> best_tags;

            // Early / min-delay state for hold checking
            Rf2 early_at = {std::numeric_limits<double>::infinity(),
                            std::numeric_limits<double>::infinity()};
            Rf2 early_sl = {std::numeric_limits<double>::infinity(),
                            std::numeric_limits<double>::infinity()};
            std::array<PredInfo, 2> early_pred;
            early_pred[0].cell = cid; early_pred[0].load_pf = cap; early_pred[0].wire_cap = wc;
            early_pred[1].cell = cid; early_pred[1].load_pf = cap; early_pred[1].wire_cap = wc;
            std::array<std::string, 2> early_sp;
            Rf2 early_ind = {0.0, 0.0};
            std::array<int, 2> early_tid = {-1, -1};

            auto relax_arc = [&](const std::string& in_pin_name, const SigBit& ib,
                                 double in_pin_cap, TimingSense sense,
                                 const TimingArc* arc, double fallback_d) {
                if (is_arc_pruned(cid, in_pin_name, outp)) return;
                Rf2 in_at = {0.0, 0.0};
                Rf2 in_sl = {cfg.input_slew_ns, cfg.input_slew_ns};
                BitKey ibk{};
                double wd_in = 0.0;
                bool has_in_wire = ib.is_wire();
                const std::vector<TagSlot>* in_tvec = nullptr;
                const Rf2* in_min_at_ptr = nullptr;
                const Rf2* in_min_sl_ptr = nullptr;
                const std::array<std::string, 2>* in_min_sp_ptr = nullptr;
                const Rf2* in_min_ind_ptr = nullptr;
                const std::array<int, 2>* in_min_tid_ptr = nullptr;
                if (has_in_wire) {
                    ibk = resolve(BitKey{*ib.wire, ib.offset});
                    if (auto ait = arrival.find(ibk); ait != arrival.end()) in_at = ait->second;
                    if (auto sit = slew.find(ibk); sit != slew.end()) in_sl = sit->second;
                    if (auto tit = tag_slots.find(ibk); tit != tag_slots.end()) in_tvec = &tit->second;
                    if (auto mit = min_arrival.find(ibk); mit != min_arrival.end()) {
                        in_min_at_ptr = &mit->second;
                        if (auto msit = min_slew.find(ibk); msit != min_slew.end()) in_min_sl_ptr = &msit->second;
                        if (auto mspit = min_sp.find(ibk); mspit != min_sp.end()) in_min_sp_ptr = &mspit->second;
                        if (auto midit = min_ind.find(ibk); midit != min_ind.end()) in_min_ind_ptr = &midit->second;
                        if (auto mtit = min_tag_id.find(ibk); mtit != min_tag_id.end()) in_min_tid_ptr = &mtit->second;
                    }
                    wd_in = get_sink_wire_delay(ibk, in_pin_cap);
                }
                const Rf2 pin_sl = {degrade_slew(in_sl[0], wd_in), degrade_slew(in_sl[1], wd_in)};
                const Rf2 min_pin_sl = in_min_sl_ptr
                    ? Rf2{degrade_slew((*in_min_sl_ptr)[0], wd_in), degrade_slew((*in_min_sl_ptr)[1], wd_in)}
                    : pin_sl;
                worst_in_sl = std::max(worst_in_sl, std::max(pin_sl[0], pin_sl[1]));

                for (int out_rf = 0; out_rf < 2; ++out_rf) {
                    if (arc && ((out_rf == 0 && !arc->has_rise()) || (out_rf == 1 && !arc->has_fall()))) {
                        continue;
                    }
                    for (int in_rf = 0; in_rf < 2; ++in_rf) {
                        if (!valid_in_rf(sense, out_rf, in_rf)) continue;
                        const double cell_d = arc ? arc->delay(out_rf, cap, pin_sl[in_rf]) : fallback_d;
                        const double d      = wd_in + cell_d;
                        const double sl     = arc ? arc->transition(out_rf, cap, pin_sl[in_rf])
                                                  : std::max(0.015, 0.8 * fallback_d);
                        worst_sl[out_rf] = std::max(worst_sl[out_rf], sl);
                        if (in_at[in_rf] + d >= best_at[out_rf]) {
                            best_at[out_rf]               = in_at[in_rf] + d;
                            best_pred[out_rf].has_pred    = has_in_wire;
                            best_pred[out_rf].in_bit      = ibk;
                            best_pred[out_rf].in_rf       = static_cast<uint8_t>(in_rf);
                            best_pred[out_rf].stage_delay = d;
                            best_pred[out_rf].wire_delay  = wd_in;
                            best_pred[out_rf].out_slew    = sl;
                            best_in_pin[out_rf]           = in_pin_name;
                            if (has_in_wire) {
                                if (auto spit = startpoint.find(ibk); spit != startpoint.end()) {
                                    best_sp[out_rf] = spit->second[in_rf];
                                }
                                if (auto idit = start_in_delay.find(ibk); idit != start_in_delay.end()) {
                                    best_ind[out_rf] = idit->second[in_rf];
                                }
                            }
                        }
                        // Independent multi-clock / dual-tag relaxation.
                        if (in_tvec) {
                            for (const auto& islot : *in_tvec) {
                                const double tat = islot.at[in_rf];
                                if (tat < 0.0) continue;
                                auto& dslot = find_or_add_slot(best_tags, islot.tag_id);
                                if (tat + d > dslot.at[out_rf]) {
                                    dslot.at[out_rf]               = tat + d;
                                    dslot.ind[out_rf]              = islot.ind[in_rf];
                                    dslot.sp[out_rf]               = islot.sp[in_rf];
                                    dslot.pred[out_rf].cell        = cid;
                                    dslot.pred[out_rf].load_pf     = cap;
                                    dslot.pred[out_rf].wire_cap    = wc;
                                    dslot.pred[out_rf].has_pred    = true;
                                    dslot.pred[out_rf].in_bit      = ibk;
                                    dslot.pred[out_rf].in_rf       = static_cast<uint8_t>(in_rf);
                                    dslot.pred[out_rf].stage_delay = d;
                                    dslot.pred[out_rf].wire_delay  = wd_in;
                                    dslot.pred[out_rf].out_slew    = sl;
                                }
                            }
                        }
                        // Early / min-delay relaxation for hold checking.
                        if (in_min_at_ptr && std::isfinite((*in_min_at_ptr)[in_rf])) {
                            const double cell_d_min = arc ? arc->delay(out_rf, cap, min_pin_sl[in_rf]) : fallback_d;
                            const double d_min      = wd_in + cell_d_min;
                            const double sl_min     = arc ? arc->transition(out_rf, cap, min_pin_sl[in_rf])
                                                          : std::max(0.015, 0.8 * fallback_d);
                            early_sl[out_rf] = std::min(early_sl[out_rf], sl_min);
                            if ((*in_min_at_ptr)[in_rf] + d_min < early_at[out_rf]) {
                                early_at[out_rf]               = (*in_min_at_ptr)[in_rf] + d_min;
                                early_pred[out_rf].has_pred    = has_in_wire;
                                early_pred[out_rf].in_bit      = ibk;
                                early_pred[out_rf].in_rf       = static_cast<uint8_t>(in_rf);
                                early_pred[out_rf].stage_delay = d_min;
                                early_pred[out_rf].wire_delay  = wd_in;
                                early_pred[out_rf].out_slew    = sl_min;
                                if (in_min_sp_ptr)  early_sp[out_rf]  = (*in_min_sp_ptr)[in_rf];
                                if (in_min_ind_ptr) early_ind[out_rf] = (*in_min_ind_ptr)[in_rf];
                                if (in_min_tid_ptr) early_tid[out_rf] = (*in_min_tid_ptr)[in_rf];
                            }
                        }
                    }
                }
            };

            if (!outp->timing_arcs.empty()) {
                for (const auto& arc : outp->timing_arcs) {
                    if (arc.related_pin.empty()) continue;
                    auto ipit = c.ports.find(arc.related_pin);
                    if (ipit == c.ports.end() || ipit->second.empty()) continue;
                    const LibertyPin* ip = lc->find_pin(arc.related_pin);
                    const double in_cap  = ip ? ip->capacitance : 0.0;
                    relax_arc(arc.related_pin, ipit->second.bit(0), in_cap, arc.timing_sense, &arc, 0.0);
                }
            } else {
                double fb = lc->typical_delay(cap);
                for (const auto& pin : lc->pins) {
                    if (pin.direction != PinDir::Input) continue;
                    auto ipit = c.ports.find(pin.name);
                    if (ipit == c.ports.end() || ipit->second.empty()) continue;
                    relax_arc(pin.name, ipit->second.bit(0), pin.capacitance, TimingSense::NonUnate, nullptr, fb);
                }
            }

            for (int rf = 0; rf < 2; ++rf) {
                if (best_at[rf] < 0.0) best_at[rf] = 0.0;
                if (worst_sl[rf] <= 0.0) worst_sl[rf] = cfg.input_slew_ns;
                if (!std::isfinite(early_sl[rf]) || early_sl[rf] <= 0.0) early_sl[rf] = cfg.input_slew_ns;
            }
            arrival[obk]        = best_at;
            slew[obk]           = worst_sl;
            pred[obk]           = best_pred;
            startpoint[obk]     = std::move(best_sp);
            start_in_delay[obk] = best_ind;
            if (!best_tags.empty()) {
                tag_slots[obk] = std::move(best_tags);
            }
            if (std::isfinite(early_at[0]) || std::isfinite(early_at[1])) {
                min_arrival[obk] = early_at;
                min_slew[obk]    = early_sl;
                min_pred[obk]    = early_pred;
                min_sp[obk]      = std::move(early_sp);
                min_ind[obk]     = early_ind;
                min_tag_id[obk]  = early_tid;
            }

            const int crit_rf = (best_at[1] > best_at[0]) ? 1 : 0;
            const bool is_worst_out = (best_at[crit_rf] >= rep.cell_arrival[cid]);
            rep.cell_arrival[cid] = std::max(rep.cell_arrival[cid], best_at[crit_rf]);
            rep.cell_delay[cid]   = std::max(rep.cell_delay[cid], best_pred[crit_rf].stage_delay);
            rep.cell_load[cid]    = std::max(rep.cell_load[cid], cap);
            rep.cell_slew[cid]    = std::max(rep.cell_slew[cid], std::max(worst_sl[0], worst_sl[1]));
            rep.cell_in_slew[cid] = std::max(rep.cell_in_slew[cid], worst_in_sl);
            if (is_worst_out) {
                rep.cell_crit_pin[cid] = best_in_pin[crit_rf];
                if (best_pred[crit_rf].has_pred) {
                    rep.cell_in_rwire[cid] =
                        std::max(rep.cell_in_rwire[cid], get_net_r_branch(best_pred[crit_rf].in_bit));
                    if (auto pit = pred.find(best_pred[crit_rf].in_bit); pit != pred.end()) {
                        rep.cell_crit_pred[cid] = pit->second[best_pred[crit_rf].in_rf].cell;
                    }
                }
            } else if (best_pred[crit_rf].has_pred) {
                rep.cell_in_rwire[cid] =
                    std::max(rep.cell_in_rwire[cid], get_net_r_branch(best_pred[crit_rf].in_bit));
            }
        }
    }
    }; // end run_comb_topo_pass

    run_comb_topo_pass();

    // Tier-2 Transparent Latch Time Borrowing: iterative relaxation across latch stages
    // (converges in 1-2 passes for 1-latch pipelines and is cycle-safe for latch loops).
    if (!latches.empty()) {
        for (int b_iter = 0; b_iter < 6; ++b_iter) {
            bool any_borrowed_changed = false;
            for (auto& ls : latches) {
                const Cell& c = mod.cells[ls.cid];
                const LibertyCell* lc = lcells[ls.cid];
                if (!lc || !lc->latch.has_value()) continue;
                const std::string& dpin = lc->latch->data_pin;
                auto dpit = c.ports.find(dpin);
                if (dpit == c.ports.end() || dpit->second.empty() || !dpit->second.bit(0).is_wire()) continue;
                SigBit db = dpit->second.bit(0);
                BitKey dbk = resolve(BitKey{*db.wire, db.offset});
                if (case_const.contains(dbk)) continue;

                const LibertyPin* dp = lc->find_pin(dpin);
                const double wd_d = get_sink_wire_delay(dbk, dp ? dp->capacitance : 0.0);
                Rf2 dat = arrival.contains(dbk) ? arrival[dbk] : Rf2{0.0, 0.0};
                Rf2 dsl = slew.contains(dbk) ? slew[dbk] : Rf2{cfg.input_slew_ns, cfg.input_slew_ns};
                const std::string& lclk_nm = clock_names[static_cast<size_t>(ls.clk_idx)];
                const double unc_s = sdc ? sdc->effective_setup_uncertainty(lclk_nm) : eff_unc;
                const double clk_sl_i = sdc ? sdc->effective_clock_slew(cfg.clock_slew_ns, lclk_nm) : eff_clk_slew;

                double max_su = 0.0;
                for (int rf = 0; rf < 2; ++rf) {
                    max_su = std::max(max_su, lc->setup_time_rf(dpin, rf, degrade_slew(dsl[rf], wd_d), clk_sl_i));
                }
                const double raw_win = std::max(0.0, ls.window_ns - max_su - unc_s);
                ls.max_borrow_ns = sdc ? sdc->effective_max_time_borrow(c.name, raw_win) : raw_win;

                const double at_d_max = std::max(dat[0], dat[1]) + wd_d;
                const double new_b = std::clamp(at_d_max - ls.t_open_cap, 0.0, ls.max_borrow_ns);
                if (std::abs(new_b - ls.borrowed_ns) > 1e-6) {
                    ls.borrowed_ns = new_b;
                    any_borrowed_changed = true;
                    rep.max_time_borrowed_ns = std::max(rep.max_time_borrowed_ns, new_b);

                    // Transparently launch Q at (t_launch_base + borrowed + D->Q delay).
                    const int reg_tid = ls.clk_idx * 2;
                    for (const auto* outp : lc->output_pins()) {
                        auto qpit = c.ports.find(outp->name);
                        if (qpit == c.ports.end() || qpit->second.empty() || !qpit->second.bit(0).is_wire()) continue;
                        SigBit qb = qpit->second.bit(0);
                        BitKey qbk = resolve(BitKey{*qb.wire, qb.offset});
                        const double qcap = load_cap[qbk];
                        const double qwc  = get_wire_cap(qbk);
                        Rf2 qat{}, qsl{};
                        for (int rf = 0; rf < 2; ++rf) {
                            const double pin_sl = degrade_slew(dsl[rf], wd_d);
                            const double tdq = lc->d_to_q_delay_rf(rf, qcap, pin_sl);
                            const double sdq = lc->d_to_q_slew_rf(rf, qcap, pin_sl);
                            const double rf_b = std::clamp((dat[rf] + wd_d) - ls.t_open_cap, 0.0, ls.max_borrow_ns);
                            qat[rf] = ls.t_launch_base + rf_b + tdq;
                            qsl[rf] = sdq;
                        }
                        arrival[qbk] = qat;
                        slew[qbk]    = qsl;
                        pred[qbk] = {
                            PredInfo{false, ls.cid, qbk, 0, qat[0] - ls.t_launch_base, qcap, qsl[0], 0.0, qwc},
                            PredInfo{false, ls.cid, qbk, 1, qat[1] - ls.t_launch_base, qcap, qsl[1], 0.0, qwc},
                        };
                        auto& ts = find_or_add_slot(tag_slots[qbk], reg_tid);
                        ts.at   = qat;
                        ts.ind  = {0.0, 0.0};
                        ts.sp   = {c.name, c.name};
                        ts.pred = pred[qbk];
                    }
                }
            }
            if (!any_borrowed_changed) break;
            run_comb_topo_pass();
        }
    }

    // Collect timing endpoints (primary outputs, DFF D/E pins, SRAM inputs) & seed Rise/Fall Required Times.
    struct Endpoint {
        BitKey bit;
        uint8_t end_rf        = 0; // 0 = Rise, 1 = Fall (whichever has worse slack)
        std::string name;
        std::string startpoint;
        double in_delay_ns    = 0.0;
        double required_ns    = 0.0;
        double setup_ns       = 0.0;
        double hold_ns        = 0.0;
        double out_delay_ns   = 0.0;
        double end_wire_ns    = 0.0; // wire RC delay from last driver to endpoint pin/port
        double eff_period_ns  = 0.0;
        double slack_ns       = 0.0;
        double arrival_ns     = 0.0;
        bool is_port          = false;
        CellId seq_cell       = kInvalidId;
        bool start_is_port    = false;
        bool is_hold          = false;
        bool is_latch_ep      = false;
        double time_borrowed  = 0.0;
        int launch_tag        = -1;  // -1 = untagged fallback, else clock_idx*2 + (is_port?1:0)
        int launch_clk_idx    = 0;
        int capture_clk_idx   = 0;
        std::string path_group;
        double group_weight   = 1.0;
        double crit_range_ns  = 0.0;
    };
    std::vector<Endpoint> endpoints;       // 1 physical worst-slack setup entry per endpoint pin
    std::vector<Endpoint> group_endpoints; // per-(endpoint, launch_tag) setup entries
    std::vector<Endpoint> hold_endpoints;  // early/min-delay hold endpoints
    std::unordered_map<BitKey, Rf2, BitKeyHash> required;

    std::unordered_set<std::string> input_port_names;
    for (const auto& w : mod.wires) {
        if (w.port_dir != PortDir::Input && w.port_dir != PortDir::InOut) continue;
        input_port_names.insert(w.name);
        for (uint32_t b = 0; b < w.width; ++b) {
            input_port_names.insert(bit_name(mod, BitKey{w.id, b}));
        }
    }

    auto tighten_req = [&](const BitKey& k, int rf, double r) {
        auto it = required.find(k);
        if (it == required.end()) {
            Rf2 init = {std::numeric_limits<double>::infinity(),
                        std::numeric_limits<double>::infinity()};
            init[rf] = r;
            required.emplace(k, init);
        } else if (r < it->second[rf]) {
            it->second[rf] = r;
        }
    };

    auto collect_endpoint = [&](BitKey bk,
                                const std::string& ep_name,
                                const std::string& ex_target,
                                bool is_port,
                                CellId seq_cell,
                                int cap_clk_idx,
                                double out_del,
                                double out_del_min,
                                double wd_ep,
                                auto&& setup_fn,
                                auto&& hold_fn) {
        if (case_const.contains(bk)) return; // forced constant endpoint
        const std::string& cap_clk = clock_names[static_cast<size_t>(cap_clk_idx)];
        const double cap_unc_setup = sdc ? sdc->effective_setup_uncertainty(cap_clk) : eff_unc;
        const double cap_unc_hold  = sdc ? sdc->effective_hold_uncertainty(cap_clk)  : 0.0;
        const double cap_period    = sdc ? sdc->effective_clock_period(cfg.clock_period_ns, cap_clk) : eff_period;
        const double cap_lat       = sdc ? sdc->effective_clock_latency(cap_clk) : 0.0;

        auto eval_domain = [&](int tag_id, int lclk_idx, bool s_is_port,
                               const Rf2& dom_at, const Rf2& dom_ind,
                               const std::array<std::string, 2>& dom_sp,
                               Endpoint& out_ep) -> bool {
            const std::string& lclk = clock_names[static_cast<size_t>(lclk_idx)];
            if (sdc && sdc->are_clocks_exclusive(lclk, cap_clk)) return false;
            bool has = false;
            for (int rf = 0; rf < 2; ++rf) {
                if (tag_id >= 0 && dom_at[rf] < 0.0) continue;
                const std::string& sp = dom_sp[rf];
                if (sdc && sdc->is_false_path(sp, ex_target)) continue;
                const double setup = setup_fn(rf);
                double per = cap_period;
                if (sdc) {
                    if (auto md = sdc->max_delay_override(sp, ex_target)) {
                        per = *md;
                    } else {
                        int mc = sdc->setup_multicycle(sp, ex_target);
                        per = sdc->setup_capture_window(lclk, cap_clk, mc, cfg.clock_period_ns);
                    }
                }
                const double req = per - cap_unc_setup - out_del - setup;
                tighten_req(bk, rf, req - wd_ep);
                const double arr = (dom_at[rf] > 0.0 ? dom_at[rf] : 0.0) + wd_ep;
                const double sl  = req - arr;
                if (!has || sl < out_ep.slack_ns) {
                    has    = true;
                    out_ep = {bk, static_cast<uint8_t>(rf), ep_name, sp, dom_ind[rf],
                              req, setup, 0.0, out_del, wd_ep, per, sl, arr, is_port, seq_cell,
                              s_is_port, false, false, 0.0, tag_id, lclk_idx, cap_clk_idx, {}, 1.0, 0.0};
                }
            }
            return has;
        };

        Endpoint worst_phys;
        bool has_phys = false;
        auto tit = tag_slots.find(bk);
        if (tit != tag_slots.end()) {
            for (const auto& slot : tit->second) {
                const int lclk_idx = slot.tag_id / 2;
                const bool s_is_port = (slot.tag_id % 2) != 0;
                Endpoint dom_ep;
                if (eval_domain(slot.tag_id, lclk_idx, s_is_port, slot.at, slot.ind, slot.sp, dom_ep)) {
                    if (!has_phys || dom_ep.slack_ns < worst_phys.slack_ns) {
                        has_phys   = true;
                        worst_phys = dom_ep;
                    }
                    group_endpoints.push_back(std::move(dom_ep));
                }
            }
        }
        if (!has_phys) {
            Rf2 at  = arrival.contains(bk) ? arrival[bk] : Rf2{0.0, 0.0};
            Rf2 ind = start_in_delay.contains(bk) ? start_in_delay[bk] : Rf2{0.0, 0.0};
            std::array<std::string, 2> sp =
                startpoint.contains(bk) ? startpoint[bk] : std::array<std::string, 2>{};
            Endpoint fb_ep;
            if (eval_domain(-1, 0, false, at, ind, sp, fb_ep)) {
                fb_ep.start_is_port =
                    !fb_ep.startpoint.empty() && input_port_names.contains(fb_ep.startpoint);
                worst_phys = fb_ep;
                has_phys   = true;
                group_endpoints.push_back(std::move(fb_ep));
            }
        }
        if (has_phys) endpoints.push_back(std::move(worst_phys));

        // Hold (early / min-delay) check at this endpoint.
        if (auto mit = min_arrival.find(bk); mit != min_arrival.end()) {
            const Rf2& mat = mit->second;
            const auto& msp = min_sp[bk];
            const auto& mind = min_ind[bk];
            const auto& mtid = min_tag_id[bk];
            Endpoint best_hold;
            bool has_hold = false;
            for (int rf = 0; rf < 2; ++rf) {
                if (!std::isfinite(mat[rf])) continue;
                const int tid = mtid[rf];
                const int lclk_idx = (tid >= 0) ? (tid / 2) : 0;
                const bool s_is_port = (tid >= 0) ? ((tid % 2) != 0) : input_port_names.contains(msp[rf]);
                const std::string& lclk = clock_names[static_cast<size_t>(lclk_idx)];
                if (sdc && sdc->are_clocks_exclusive(lclk, cap_clk)) continue;
                if (sdc && sdc->is_false_path(msp[rf], ex_target)) continue;

                const double htime = hold_fn(rf);
                const double launch_lat = sdc ? sdc->effective_clock_latency(lclk) : 0.0;
                const double lat_diff = cap_lat - launch_lat;
                double hreq = 0.0;
                if (sdc && sdc->min_delay_override(msp[rf], ex_target).has_value()) {
                    hreq = *sdc->min_delay_override(msp[rf], ex_target) + cap_unc_hold;
                } else if (is_port) {
                    hreq = -out_del_min + cap_unc_hold + lat_diff;
                } else {
                    const int hmc = sdc ? sdc->hold_multicycle(msp[rf], ex_target) : 0;
                    hreq = htime + cap_unc_hold + lat_diff - static_cast<double>(hmc) * cap_period;
                }
                const double arr = mat[rf] + wd_ep;
                const double hsl = arr - hreq; // positive => hold MET, negative => hold VIOLATED
                if (!has_hold || hsl < best_hold.slack_ns) {
                    has_hold = true;
                    best_hold = {bk, static_cast<uint8_t>(rf), ep_name, msp[rf], mind[rf],
                                 hreq, 0.0, htime, out_del_min, wd_ep, 0.0, hsl, arr, is_port, seq_cell,
                                 s_is_port, true, false, 0.0, tid, lclk_idx, cap_clk_idx, {}, 1.0, 0.0};
                }
            }
            if (has_hold) hold_endpoints.push_back(std::move(best_hold));
        }
    };

    for (const auto& w : mod.wires) {
        if (w.port_dir != PortDir::Output) continue;
        for (uint32_t b = 0; b < w.width; ++b) {
            BitKey raw_bk{w.id, b};
            BitKey bk = resolve(raw_bk);
            std::string ep_name = bit_name(mod, raw_bk);
            double out_del     = sdc ? sdc->output_delay_max(ep_name, cfg.output_delay_ns) : cfg.output_delay_ns;
            double out_del_min = sdc ? sdc->output_delay_min(ep_name, cfg.output_delay_ns) : cfg.output_delay_ns;
            if (dff_q_bits.contains(bk) && !sdc && out_del == 0.0) continue;
            const double port_load = sdc ? sdc->output_load(ep_name, cfg.output_load_pf) : cfg.output_load_pf;
            const double wd_ep     = get_sink_wire_delay(bk, port_load);
            int pclk_idx = 0;
            if (sdc) {
                std::string pclk = sdc->port_clock(ep_name);
                if (auto cit = clock_name_to_idx.find(pclk); cit != clock_name_to_idx.end()) {
                    pclk_idx = cit->second;
                }
            }
            collect_endpoint(bk, ep_name, ep_name, true, kInvalidId, pclk_idx, out_del, out_del_min, wd_ep,
                             [](int) { return 0.0; },
                             [](int) { return 0.0; });
        }
    }
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        const LibertyCell* lc = lcells[i];
        if (!lc) continue;
        const int cclk = cell_clock_idx[i];
        const double clk_sl_i = sdc ? sdc->effective_clock_slew(cfg.clock_slew_ns, clock_names[cclk])
                                    : eff_clk_slew;
        if (mod.cells[i].kind == CellKind::Instance) {
            for (const auto& pin : lc->pins) {
                if (pin.direction != PinDir::Input || pin.is_clock) continue;
                auto pit = mod.cells[i].ports.find(pin.name);
                if (pit == mod.cells[i].ports.end() || pit->second.empty()) continue;
                auto bits = pit->second.to_bits();
                for (size_t b = 0; b < bits.size(); ++b) {
                    if (!bits[b].is_wire()) continue;
                    BitKey bk = resolve(BitKey{*bits[b].wire, bits[b].offset});
                    std::string ep_name = mod.cells[i].name + "/" + pin.name;
                    if (bits.size() > 1) ep_name += "[" + std::to_string(b) + "]";

                    const double wd_ep = get_sink_wire_delay(bk, pin.capacitance);
                    Rf2 d_sl = slew.contains(bk) ? slew[bk] : Rf2{cfg.input_slew_ns, cfg.input_slew_ns};
                    Rf2 m_sl = min_slew.contains(bk) ? min_slew[bk] : d_sl;
                    collect_endpoint(bk, ep_name, mod.cells[i].name, false, static_cast<CellId>(i),
                                     cclk, 0.0, 0.0, wd_ep,
                                     [&](int rf) {
                                         const double ep_sl = degrade_slew(d_sl[rf], wd_ep);
                                         double setup = 0.0;
                                         for (const auto& arc : pin.timing_arcs) {
                                             if (arc.timing_type == "setup_rising" ||
                                                 arc.timing_type == "setup_falling") {
                                                 setup = std::max(setup, arc.delay(rf, ep_sl, clk_sl_i));
                                             }
                                         }
                                         return setup;
                                     },
                                     [&](int rf) {
                                         const double ep_sl = degrade_slew(m_sl[rf], wd_ep);
                                         return lc->hold_time_rf(pin.name, rf, ep_sl, clk_sl_i);
                                     });
                }
            }
            continue;
        }
        if (lc->is_latch && lc->latch.has_value()) {
            const std::string& dpin = lc->latch->data_pin;
            auto pit = mod.cells[i].ports.find(dpin);
            if (pit != mod.cells[i].ports.end() && !pit->second.empty() && pit->second.bit(0).is_wire()) {
                SigBit db = pit->second.bit(0);
                BitKey bk = resolve(BitKey{*db.wire, db.offset});
                if (!case_const.contains(bk)) {
                    const auto& ls = latches[cell_to_latch_idx[static_cast<CellId>(i)]];
                    std::string ep_name = mod.cells[i].name + "/" + dpin;
                    const LibertyPin* dp = lc->find_pin(dpin);
                    const double wd_ep = get_sink_wire_delay(bk, dp ? dp->capacitance : 0.0);
                    Rf2 d_sl = slew.contains(bk) ? slew[bk] : Rf2{cfg.input_slew_ns, cfg.input_slew_ns};
                    Rf2 m_sl = min_slew.contains(bk) ? min_slew[bk] : d_sl;
                    const std::string& cap_clk = clock_names[static_cast<size_t>(cclk)];
                    const double cap_unc_s = sdc ? sdc->effective_setup_uncertainty(cap_clk) : eff_unc;
                    const double cap_unc_h = sdc ? sdc->effective_hold_uncertainty(cap_clk)  : 0.0;

                    auto eval_latch_dom = [&](int tag_id, int lclk_idx, bool s_is_port,
                                              const Rf2& dom_at, const Rf2& dom_ind,
                                              const std::array<std::string, 2>& dom_sp,
                                              Endpoint& out_ep) -> bool {
                        const std::string& lclk = clock_names[static_cast<size_t>(lclk_idx)];
                        if (sdc && sdc->are_clocks_exclusive(lclk, cap_clk)) return false;
                        bool has = false;
                        for (int rf = 0; rf < 2; ++rf) {
                            if (tag_id >= 0 && dom_at[rf] < 0.0) continue;
                            const std::string& sp = dom_sp[rf];
                            if (sdc && sdc->is_false_path(sp, mod.cells[i].name)) continue;
                            const double ep_sl = degrade_slew(d_sl[rf], wd_ep);
                            const double setup = lc->setup_time_rf(dpin, rf, ep_sl, clk_sl_i);
                            const double raw_win = std::max(0.0, ls.window_ns - setup - cap_unc_s);
                            const double max_b = sdc ? sdc->effective_max_time_borrow(mod.cells[i].name, raw_win) : raw_win;
                            const double arr = (dom_at[rf] > 0.0 ? dom_at[rf] : 0.0) + wd_ep;
                            const double borrowed = std::clamp(arr - ls.t_open_cap, 0.0, max_b);
                            const double req = ls.t_open_cap + borrowed;
                            tighten_req(bk, rf, ls.t_open_cap + max_b - wd_ep);
                            const double sl = req - arr;
                            if (!has || sl < out_ep.slack_ns) {
                                has = true;
                                out_ep = {bk, static_cast<uint8_t>(rf), ep_name, sp, dom_ind[rf],
                                          req, setup, 0.0, 0.0, wd_ep, ls.t_open_cap, sl, arr,
                                          false, static_cast<CellId>(i), s_is_port, false, true, borrowed,
                                          tag_id, lclk_idx, cclk, {}, 1.0, 0.0};
                            }
                        }
                        return has;
                    };

                    Endpoint worst_phys;
                    bool has_phys = false;
                    if (auto tit = tag_slots.find(bk); tit != tag_slots.end()) {
                        for (const auto& slot : tit->second) {
                            Endpoint dom_ep;
                            if (eval_latch_dom(slot.tag_id, slot.tag_id / 2, (slot.tag_id % 2) != 0,
                                               slot.at, slot.ind, slot.sp, dom_ep)) {
                                if (!has_phys || dom_ep.slack_ns < worst_phys.slack_ns) {
                                    has_phys = true;
                                    worst_phys = dom_ep;
                                }
                                group_endpoints.push_back(std::move(dom_ep));
                            }
                        }
                    }
                    if (has_phys) endpoints.push_back(std::move(worst_phys));

                    // Hold check at latch D pin.
                    if (auto mit = min_arrival.find(bk); mit != min_arrival.end()) {
                        Endpoint best_h;
                        bool has_h = false;
                        for (int rf = 0; rf < 2; ++rf) {
                            if (!std::isfinite(mit->second[rf])) continue;
                            const double htime = lc->hold_time_rf(dpin, rf, degrade_slew(m_sl[rf], wd_ep), clk_sl_i);
                            const double hreq = htime + cap_unc_h;
                            const double arr = mit->second[rf] + wd_ep;
                            const double hsl = arr - hreq;
                            const int tid = min_tag_id[bk][rf];
                            if (!has_h || hsl < best_h.slack_ns) {
                                has_h = true;
                                best_h = {bk, static_cast<uint8_t>(rf), ep_name, min_sp[bk][rf], min_ind[bk][rf],
                                          hreq, 0.0, htime, 0.0, wd_ep, 0.0, hsl, arr, false, static_cast<CellId>(i),
                                          tid >= 0 ? ((tid % 2) != 0) : false, true, true, 0.0, tid,
                                          tid >= 0 ? (tid / 2) : 0, cclk, {}, 1.0, 0.0};
                            }
                        }
                        if (has_h) hold_endpoints.push_back(std::move(best_h));
                    }
                }
            }
            continue;
        }
        std::vector<std::string> data_pins;
        if (lc->is_clock_gate && lc->icg.has_value()) {
            if (!lc->icg->enable_pin.empty()) data_pins.push_back(lc->icg->enable_pin);
        } else if (lc->is_sequential && lc->ff.has_value()) {
            data_pins.push_back(lc->ff->next_state);
            if (lc->ff->has_enable && !lc->ff->enable_pin.empty()) {
                data_pins.push_back(lc->ff->enable_pin);
            }
        } else {
            continue;
        }
        for (const auto& dpin : data_pins) {
            auto pit = mod.cells[i].ports.find(dpin);
            if (pit == mod.cells[i].ports.end() || pit->second.empty()) continue;
            SigBit db = pit->second.bit(0);
            if (!db.is_wire()) continue;
            BitKey bk = resolve(BitKey{*db.wire, db.offset});
            std::string ep_name = mod.cells[i].name + "/" + dpin;

            const LibertyPin* dp = lc->find_pin(dpin);
            const double wd_ep   = get_sink_wire_delay(bk, dp ? dp->capacitance : 0.0);
            Rf2 d_sl = slew.contains(bk) ? slew[bk] : Rf2{cfg.input_slew_ns, cfg.input_slew_ns};
            Rf2 m_sl = min_slew.contains(bk) ? min_slew[bk] : d_sl;
            collect_endpoint(bk, ep_name, mod.cells[i].name, false, static_cast<CellId>(i),
                             cclk, 0.0, 0.0, wd_ep,
                             [&](int rf) {
                                 const double ep_sl = degrade_slew(d_sl[rf], wd_ep);
                                 return lc->setup_time_rf(dpin, rf, ep_sl, clk_sl_i);
                             },
                             [&](int rf) {
                                 const double ep_sl = degrade_slew(m_sl[rf], wd_ep);
                                 return lc->hold_time_rf(dpin, rf, ep_sl, clk_sl_i);
                             });
        }
    }

    // Backward pass: Rise/Fall Required Time (RT) supporting unate arcs & multi-output cells.
    for (auto it = topo.rbegin(); it != topo.rend(); ++it) {
        CellId cid = *it;
        const Cell& c = mod.cells[cid];
        const LibertyCell* lc = lcells[cid];
        double worst_cell_slack = std::numeric_limits<double>::infinity();

        for (const auto* outp : lc->output_pins()) {
            auto opit = c.ports.find(outp->name);
            if (opit == c.ports.end() || opit->second.empty()) continue;
            SigBit ob = opit->second.bit(0);
            if (!ob.is_wire()) continue;
            BitKey obk = resolve(BitKey{*ob.wire, ob.offset});

            auto rit = required.find(obk);
            if (rit == required.end()) continue;
            const Rf2 out_req = rit->second;
            const Rf2 out_at  = arrival.contains(obk) ? arrival[obk] : Rf2{0.0, 0.0};
            for (int out_rf = 0; out_rf < 2; ++out_rf) {
                if (out_req[out_rf] < 1e20) {
                    worst_cell_slack = std::min(worst_cell_slack, out_req[out_rf] - out_at[out_rf]);
                }
            }

            double cap = load_cap[obk];
            auto back_arc = [&](const SigBit& ib, double in_pin_cap, TimingSense sense,
                                const TimingArc* arc, double fallback_d) {
                if (!ib.is_wire()) return;
                BitKey ibk = resolve(BitKey{*ib.wire, ib.offset});
                const double wd_in = get_sink_wire_delay(ibk, in_pin_cap);
                Rf2 in_sl = slew.contains(ibk) ? slew[ibk] : Rf2{cfg.input_slew_ns, cfg.input_slew_ns};
                const Rf2 pin_sl = {degrade_slew(in_sl[0], wd_in), degrade_slew(in_sl[1], wd_in)};
                for (int out_rf = 0; out_rf < 2; ++out_rf) {
                    if (out_req[out_rf] >= 1e20) continue;
                    if (arc && ((out_rf == 0 && !arc->has_rise()) || (out_rf == 1 && !arc->has_fall()))) {
                        continue;
                    }
                    for (int in_rf = 0; in_rf < 2; ++in_rf) {
                        if (!valid_in_rf(sense, out_rf, in_rf)) continue;
                        double d = (arc ? arc->delay(out_rf, cap, pin_sl[in_rf]) : fallback_d) + wd_in;
                        tighten_req(ibk, in_rf, out_req[out_rf] - d);
                    }
                }
            };

            if (!outp->timing_arcs.empty()) {
                for (const auto& arc : outp->timing_arcs) {
                    if (arc.related_pin.empty()) continue;
                    if (is_arc_pruned(cid, arc.related_pin, outp)) continue;
                    auto ipit = c.ports.find(arc.related_pin);
                    if (ipit == c.ports.end() || ipit->second.empty()) continue;
                    const LibertyPin* ip = lc->find_pin(arc.related_pin);
                    const double in_cap  = ip ? ip->capacitance : 0.0;
                    back_arc(ipit->second.bit(0), in_cap, arc.timing_sense, &arc, 0.0);
                }
            } else {
                double fb = lc->typical_delay(cap);
                for (const auto& pin : lc->pins) {
                    if (pin.direction != PinDir::Input) continue;
                    if (is_arc_pruned(cid, pin.name, outp)) continue;
                    auto ipit = c.ports.find(pin.name);
                    if (ipit == c.ports.end() || ipit->second.empty()) continue;
                    back_arc(ipit->second.bit(0), pin.capacitance, TimingSense::NonUnate, nullptr, fb);
                }
            }
        }
        if (worst_cell_slack < std::numeric_limits<double>::infinity()) {
            rep.cell_slack[cid] = worst_cell_slack;
        }
    }

    // Propagate worst slack across all connected sequential output pins (Q and QN).
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        const LibertyCell* lc = lcells[i];
        if (!lc || mod.cells[i].kind != CellKind::TargetCell || !lc->is_sequential) continue;
        double sl = std::numeric_limits<double>::infinity();
        for (const auto* outp : lc->output_pins()) {
            auto pit = mod.cells[i].ports.find(outp->name);
            if (pit == mod.cells[i].ports.end() || pit->second.empty()) continue;
            SigBit qb = pit->second.bit(0);
            if (!qb.is_wire()) continue;
            BitKey bk = resolve(BitKey{*qb.wire, qb.offset});
            if (required.contains(bk) && arrival.contains(bk)) {
                for (int rf = 0; rf < 2; ++rf) {
                    if (required[bk][rf] < 1e20) {
                        sl = std::min(sl, required[bk][rf] - arrival[bk][rf]);
                    }
                }
            }
        }
        if (sl < std::numeric_limits<double>::infinity()) rep.cell_slack[i] = sl;
    }

    // Compute summary metrics & reconstruct top-K worst timing paths (following exact Rise/Fall transitions).
    double min_slack = std::numeric_limits<double>::infinity();
    double worst_arr = 0.0;
    double tns       = 0.0;
    uint32_t viol    = 0;

    // Map gated-clock nets -> Q wire names of flops driven by that ICG so tight ICG enable
    // endpoints propagate their slack directly onto their controlled flops' canonical DFF keys.
    std::unordered_map<BitKey, std::vector<std::string>, BitKeyHash> gclk_to_dff_keys;
    // Map each ICG gated-clock net -> all downstream DFF endpoint keys (`DFF:<q_wire>`),
    // checking both Q and QN output pins so OPT-1208 phase-inverted (QN-only) flops are included.
    auto find_seq_out_bit = [](const Cell& c, const LibertyCell& lc, SigBit& out_b) -> bool {
        if (const LibertyPin* po = lc.primary_output()) {
            auto it = c.ports.find(po->name);
            if (it != c.ports.end() && !it->second.empty() && it->second.bit(0).is_wire()) {
                out_b = it->second.bit(0);
                return true;
            }
        }
        for (const LibertyPin* op : lc.output_pins()) {
            auto it = c.ports.find(op->name);
            if (it != c.ports.end() && !it->second.empty() && it->second.bit(0).is_wire()) {
                out_b = it->second.bit(0);
                return true;
            }
        }
        return false;
    };

    for (size_t i = 0; i < mod.cells.size(); ++i) {
        const LibertyCell* lc = lcells[i];
        if (!lc || mod.cells[i].kind != CellKind::TargetCell ||
            !lc->is_sequential || !lc->ff.has_value()) {
            continue;
        }
        auto cpit = mod.cells[i].ports.find(lc->ff->clocked_on);
        SigBit qb;
        if (cpit == mod.cells[i].ports.end() || cpit->second.empty() ||
            !find_seq_out_bit(mod.cells[i], *lc, qb)) {
            continue;
        }
        SigBit cb = cpit->second.bit(0);
        if (cb.is_wire() && qb.is_wire()) {
            gclk_to_dff_keys[resolve(BitKey{*cb.wire, cb.offset})].push_back(
                "DFF:" + bit_name(mod, BitKey{*qb.wire, qb.offset}));
        }
    }

    auto record_ep_slack = [&](const std::string& key, double sl) {
        auto [it, inserted] = rep.endpoint_slacks.emplace(key, sl);
        if (!inserted && sl < it->second) it->second = sl;
    };

    auto resolve_ep_group = [&](Endpoint& ep) {
        ResolvedPathGroup pg;
        if (sdc) {
            pg = sdc->resolve_path_group(ep.startpoint, ep.name, ep.start_is_port, ep.is_port);
        } else {
            if (!ep.start_is_port && !ep.is_port) pg.name = "reg2reg";
            else if (ep.start_is_port && !ep.is_port) pg.name = "in2reg";
            else if (!ep.start_is_port && ep.is_port) pg.name = "reg2out";
            else pg.name = "in2out";
        }
        ep.path_group    = pg.name;
        ep.group_weight  = pg.weight;
        ep.crit_range_ns = pg.critical_range_ns;
    };

    // 1. Physical endpoint summary (1 entry per physical endpoint pin so global WNS/TNS/counts stay exact).
    for (auto& ep : endpoints) {
        resolve_ep_group(ep);
        const double eff_arr = ep.arrival_ns + ep.setup_ns + ep.out_delay_ns;
        if (eff_arr > worst_arr) worst_arr = eff_arr;
        if (ep.slack_ns < -1e-9) {
            tns += ep.slack_ns;
            ++viol;
        }
        if (ep.slack_ns < min_slack) min_slack = ep.slack_ns;

        if (ep.is_port) {
            record_ep_slack("PO:" + ep.name, ep.slack_ns);
        } else if (ep.seq_cell != kInvalidId && ep.seq_cell < mod.cells.size()) {
            const Cell& ec = mod.cells[ep.seq_cell];
            const LibertyCell* elc = lcells[ep.seq_cell];
            if (ec.kind == CellKind::Instance) {
                record_ep_slack("BB:" + ep.name, ep.slack_ns);
            } else if (elc && elc->is_clock_gate && elc->icg.has_value()) {
                auto gpit = ec.ports.find(elc->icg->out_pin);
                if (gpit != ec.ports.end() && !gpit->second.empty() && gpit->second.bit(0).is_wire()) {
                    SigBit gb = gpit->second.bit(0);
                    auto git = gclk_to_dff_keys.find(resolve(BitKey{*gb.wire, gb.offset}));
                    if (git != gclk_to_dff_keys.end()) {
                        for (const auto& dk : git->second) record_ep_slack(dk, ep.slack_ns);
                    }
                }
            } else if (elc && elc->is_sequential) {
                SigBit qb;
                if (find_seq_out_bit(ec, *elc, qb)) {
                    record_ep_slack("DFF:" + bit_name(mod, BitKey{*qb.wire, qb.offset}), ep.slack_ns);
                }
            }
        }
    }

    // 2. Dual-tag Path Group aggregation (every active launch domain per endpoint reported independently).
    std::map<std::string, std::vector<size_t>> group_ep_indices;
    std::map<std::string, PathGroupReport> group_map;
    double weighted_tns = 0.0;
    double weighted_wns = std::numeric_limits<double>::infinity();
    bool any_weighted_group = sdc && sdc->has_weighted_path_groups();

    for (size_t gi = 0; gi < group_endpoints.size(); ++gi) {
        auto& ep = group_endpoints[gi];
        resolve_ep_group(ep);
        if (std::abs(ep.group_weight - 1.0) > 1e-6) any_weighted_group = true;
        const double eff_arr = ep.arrival_ns + ep.setup_ns + ep.out_delay_ns;
        if (ep.slack_ns < -1e-9) {
            weighted_tns += ep.group_weight * ep.slack_ns;
        }

        auto& gr = group_map[ep.path_group];
        if (gr.name.empty()) {
            gr.name              = ep.path_group;
            gr.weight            = ep.group_weight;
            gr.critical_range_ns = ep.crit_range_ns;
            gr.min_slack_ns      = std::numeric_limits<double>::infinity();
        }
        gr.total_endpoints++;
        if (eff_arr > gr.worst_arrival_ns) gr.worst_arrival_ns = eff_arr;
        if (ep.slack_ns < gr.min_slack_ns) gr.min_slack_ns = ep.slack_ns;
        if (ep.slack_ns < -1e-9) {
            gr.tns_ns += ep.slack_ns;
            gr.violating_endpoints++;
        }
        group_ep_indices[ep.path_group].push_back(gi);
    }

    auto reconstruct_timing_path = [&](const Endpoint& ep) -> TimingPath {
        std::vector<PathStep> rev_path;
        std::vector<std::pair<CellId, BitKey>> rev_meta;
        BitKey cur = ep.bit;
        uint8_t cur_rf = ep.end_rf;
        for (int hops = 0; hops < 256; ++hops) {
            const PredInfo* pp = nullptr;
            double stage_arr = 0.0;
            if (ep.is_hold) {
                auto mit = min_pred.find(cur);
                if (mit == min_pred.end() || mit->second[cur_rf].cell == kInvalidId) break;
                pp = &mit->second[cur_rf];
                stage_arr = min_arrival.contains(cur) ? min_arrival[cur][cur_rf] : 0.0;
            } else {
                if (ep.launch_tag >= 0) {
                    auto tit = tag_slots.find(cur);
                    if (tit != tag_slots.end()) {
                        if (const TagSlot* ts = find_slot_const(tit->second, ep.launch_tag)) {
                            if (ts->pred[cur_rf].cell != kInvalidId) {
                                pp = &ts->pred[cur_rf];
                                stage_arr = ts->at[cur_rf];
                            }
                        }
                    }
                }
                if (!pp) {
                    auto pit = pred.find(cur);
                    if (pit == pred.end() || pit->second[cur_rf].cell == kInvalidId) break;
                    pp = &pit->second[cur_rf];
                    stage_arr = arrival.contains(cur) ? arrival[cur][cur_rf] : 0.0;
                }
            }
            const PredInfo& p = *pp;
            const Cell& c = mod.cells[p.cell];
            rev_path.push_back(PathStep{
                c.name,
                c.type_name,
                bit_name(mod, cur),
                p.stage_delay,
                stage_arr,
                p.load_pf,
                p.out_slew,
                cur_rf == 0 ? 'r' : 'f',
                p.wire_delay,
                p.wire_cap,
            });
            rev_meta.emplace_back(p.cell, cur);
            if (!p.has_pred) break;
            cur    = p.in_bit;
            cur_rf = p.in_rf;
        }
        std::reverse(rev_path.begin(), rev_path.end());
        std::reverse(rev_meta.begin(), rev_meta.end());

        const std::string& cap_clk = clock_names[static_cast<size_t>(ep.capture_clk_idx)];
        const std::string& l_clk   = clock_names[static_cast<size_t>(ep.launch_clk_idx)];
        const double unc_val = ep.is_hold
            ? (sdc ? sdc->effective_hold_uncertainty(cap_clk) : 0.0)
            : (sdc ? sdc->effective_setup_uncertainty(cap_clk) : eff_unc);

        TimingPath tp;
        tp.startpoint           = ep.startpoint;
        tp.endpoint             = ep.name;
        tp.clock_name           = cap_clk;
        tp.launch_clock_name    = l_clk;
        tp.path_group           = ep.path_group;
        tp.path_group_weight    = ep.group_weight;
        tp.input_delay_ns       = ep.in_delay_ns;
        tp.output_delay_ns      = ep.out_delay_ns;
        tp.setup_ns             = ep.setup_ns;
        tp.hold_ns              = ep.hold_ns;
        tp.clock_uncertainty_ns = unc_val;
        tp.clock_period_ns      = ep.eff_period_ns;
        tp.data_arrival_ns      = ep.arrival_ns;
        tp.data_required_ns     = ep.required_ns;
        tp.slack_ns             = ep.slack_ns;
        tp.gba_slack_ns         = ep.slack_ns;
        tp.time_borrowed_ns     = ep.time_borrowed;
        tp.is_hold              = ep.is_hold;
        tp.is_pba               = false;
        tp.is_latch_endpoint    = ep.is_latch_ep;
        tp.startpoint_is_port   = ep.start_is_port;
        tp.endpoint_is_port     = ep.is_port;
        tp.steps                = std::move(rev_path);

        // Optional Top-K Path-Based Analysis (PBA): re-propagate exact single-path slew
        // to eliminate GBA worst-case fanin slew pessimism.
        if (cfg.pba_mode && !tp.steps.empty()) {
            double cur_at = tp.input_delay_ns;
            double cur_sl = tp.startpoint_is_port
                ? (sdc ? sdc->input_slew(tp.startpoint, cfg.input_slew_ns) : cfg.input_slew_ns)
                : (sdc ? sdc->effective_clock_slew(cfg.clock_slew_ns, l_clk) : eff_clk_slew);
            BitKey prev_bk{};
            bool has_prev_bk = false;
            int prev_rf = 0;

            for (size_t si = 0; si < tp.steps.size(); ++si) {
                auto& st = tp.steps[si];
                const CellId cid = rev_meta[si].first;
                const BitKey obk = rev_meta[si].second;
                const Cell& c = mod.cells[cid];
                const LibertyCell* lc = lcells[cid];
                const int out_rf = (st.transition == 'r') ? 0 : 1;
                if (!lc) {
                    cur_at = st.arrival_ns;
                    cur_sl = st.output_slew_ns;
                    prev_bk = obk;
                    has_prev_bk = true;
                    prev_rf = out_rf;
                    continue;
                }
                const double cap = st.load_cap_pf;
                if (lc->is_sequential || c.kind == CellKind::Instance) {
                    double d = st.stage_delay_ns;
                    double sl = st.output_slew_ns;
                    if (lc->is_sequential && c.kind == CellKind::TargetCell) {
                        d  = lc->clk_to_q_delay_rf(out_rf, cap, cur_sl);
                        sl = lc->clk_to_q_slew_rf(out_rf, cap, cur_sl);
                    }
                    st.stage_delay_ns = d;
                    cur_at = d;
                    st.arrival_ns = cur_at;
                    st.output_slew_ns = sl;
                    cur_sl = sl;
                } else {
                    const double pin_sl = degrade_slew(cur_sl, st.wire_delay_ns);
                    const LibertyPin* outp = nullptr;
                    for (const auto* op : lc->output_pins()) {
                        auto opit = c.ports.find(op->name);
                        if (opit != c.ports.end() && !opit->second.empty() && opit->second.bit(0).is_wire()) {
                            SigBit ob = opit->second.bit(0);
                            if (resolve(BitKey{*ob.wire, ob.offset}) == obk) { outp = op; break; }
                        }
                    }
                    if (!outp) outp = lc->primary_output();
                    double best_d = -1.0;
                    double best_sl = st.output_slew_ns;
                    if (outp && !outp->timing_arcs.empty()) {
                        for (const auto& arc : outp->timing_arcs) {
                            if (arc.related_pin.empty()) continue;
                            if (has_prev_bk) {
                                auto ipit = c.ports.find(arc.related_pin);
                                if (ipit == c.ports.end() || ipit->second.empty() || !ipit->second.bit(0).is_wire()) continue;
                                SigBit ib = ipit->second.bit(0);
                                if (resolve(BitKey{*ib.wire, ib.offset}) != prev_bk) continue;
                            }
                            if (has_prev_bk && !valid_in_rf(arc.timing_sense, out_rf, prev_rf)) continue;
                            double cd = arc.delay(out_rf, cap, pin_sl);
                            double os = arc.transition(out_rf, cap, pin_sl);
                            if (best_d < 0.0 || (ep.is_hold ? (cd < best_d) : (cd > best_d))) {
                                best_d = cd;
                                best_sl = os;
                            }
                        }
                    }
                    if (best_d >= 0.0) {
                        st.stage_delay_ns = st.wire_delay_ns + best_d;
                        cur_at += st.stage_delay_ns;
                        st.arrival_ns = cur_at;
                        st.output_slew_ns = best_sl;
                        cur_sl = best_sl;
                    } else {
                        cur_at += st.stage_delay_ns;
                        st.arrival_ns = cur_at;
                        cur_sl = st.output_slew_ns;
                    }
                }
                prev_bk = obk;
                has_prev_bk = true;
                prev_rf = out_rf;
            }
            tp.data_arrival_ns = cur_at + ep.end_wire_ns;
            // Re-evaluate endpoint setup/hold time with exact PBA arrival slew.
            if (!ep.is_port && ep.seq_cell != kInvalidId && ep.seq_cell < mod.cells.size() && lcells[ep.seq_cell]) {
                const double ep_pba_sl = degrade_slew(cur_sl, ep.end_wire_ns);
                const double cap_clk_sl = sdc ? sdc->effective_clock_slew(cfg.clock_slew_ns, cap_clk) : eff_clk_slew;
                size_t sl_pos = ep.name.rfind('/');
                std::string dpin = (sl_pos != std::string::npos) ? ep.name.substr(sl_pos + 1) : std::string{};
                if (ep.is_hold) {
                    const double new_hold = lcells[ep.seq_cell]->hold_time_rf(dpin, ep.end_rf, ep_pba_sl, cap_clk_sl);
                    tp.data_required_ns += (new_hold - tp.hold_ns);
                    tp.hold_ns = new_hold;
                } else {
                    const double new_setup = lcells[ep.seq_cell]->setup_time_rf(dpin, ep.end_rf, ep_pba_sl, cap_clk_sl);
                    tp.data_required_ns -= (new_setup - tp.setup_ns);
                    tp.setup_ns = new_setup;
                }
            }
            tp.slack_ns = ep.is_hold ? (tp.data_arrival_ns - tp.data_required_ns)
                                     : (tp.data_required_ns - tp.data_arrival_ns);
            tp.is_pba = true;
        }
        return tp;
    };

    const uint32_t k_per_group = std::max<uint32_t>(1, cfg.max_paths);
    for (auto& [gname, gr] : group_map) {
        if (!std::isfinite(gr.min_slack_ns)) gr.min_slack_ns = eff_period;
        gr.wns_ns = std::min(0.0, gr.min_slack_ns);
        double w_sl = (gr.min_slack_ns < 0.0) ? (gr.weight * gr.min_slack_ns) : gr.min_slack_ns;
        if (w_sl < weighted_wns) weighted_wns = w_sl;

        auto& idxs = group_ep_indices[gname];
        const size_t kg = std::min<size_t>(k_per_group, idxs.size());
        if (kg > 0) {
            std::partial_sort(idxs.begin(), idxs.begin() + static_cast<ptrdiff_t>(kg), idxs.end(),
                              [&](size_t a, size_t b) {
                                  return group_endpoints[a].slack_ns < group_endpoints[b].slack_ns;
                              });
            gr.top_paths.reserve(kg);
            for (size_t j = 0; j < kg; ++j) {
                gr.top_paths.push_back(reconstruct_timing_path(group_endpoints[idxs[j]]));
            }
            gr.critical_levels = static_cast<uint32_t>(gr.top_paths.front().steps.size());
        }
        rep.path_groups.push_back(std::move(gr));
    }
    std::sort(rep.path_groups.begin(), rep.path_groups.end(),
              [](const PathGroupReport& a, const PathGroupReport& b) {
                  if (std::abs(a.min_slack_ns - b.min_slack_ns) > 1e-6) {
                      return a.min_slack_ns < b.min_slack_ns;
                  }
                  if (std::abs(a.weight - b.weight) > 1e-6) return a.weight > b.weight;
                  return a.name < b.name;
              });

    rep.worst_arrival_ns    = worst_arr;
    rep.min_slack_ns        = endpoints.empty() ? eff_period : min_slack;
    rep.wns_ns              = std::min(0.0, rep.min_slack_ns);
    rep.tns_ns              = tns;
    rep.weighted_wns_ns     = endpoints.empty() ? rep.min_slack_ns : weighted_wns;
    rep.weighted_tns_ns     = weighted_tns;
    rep.has_weighted_groups = any_weighted_group;
    rep.violating_endpoints = viol;
    rep.total_endpoints     = static_cast<uint32_t>(endpoints.size());

    // Extract global top-K worst setup endpoints (partial_sort for speed on large designs).
    const size_t k = std::min<size_t>(std::max<uint32_t>(1, cfg.max_paths), endpoints.size());
    if (k > 0) {
        std::partial_sort(endpoints.begin(), endpoints.begin() + static_cast<ptrdiff_t>(k),
                          endpoints.end(),
                          [](const Endpoint& a, const Endpoint& b) { return a.slack_ns < b.slack_ns; });

        for (size_t idx = 0; idx < k; ++idx) {
            rep.top_paths.push_back(reconstruct_timing_path(endpoints[idx]));
        }
        rep.critical_path = rep.top_paths.front().steps;
    }

    // Aggregate Hold (min-delay) timing summary and top-K worst hold paths.
    double min_hold_slack = std::numeric_limits<double>::infinity();
    double hold_tns = 0.0;
    uint32_t hold_viol = 0;
    for (auto& hp : hold_endpoints) {
        resolve_ep_group(hp);
        if (hp.slack_ns < min_hold_slack) min_hold_slack = hp.slack_ns;
        if (hp.slack_ns < -1e-9) {
            hold_tns += hp.slack_ns;
            ++hold_viol;
        }
    }
    rep.min_hold_slack_ns        = hold_endpoints.empty() ? 0.0 : min_hold_slack;
    rep.hold_wns_ns              = std::min(0.0, rep.min_hold_slack_ns);
    rep.hold_tns_ns              = hold_tns;
    rep.hold_violating_endpoints = hold_viol;

    const size_t kh = std::min<size_t>(std::max<uint32_t>(1, cfg.max_paths), hold_endpoints.size());
    if (kh > 0) {
        std::partial_sort(hold_endpoints.begin(), hold_endpoints.begin() + static_cast<ptrdiff_t>(kh),
                          hold_endpoints.end(),
                          [](const Endpoint& a, const Endpoint& b) { return a.slack_ns < b.slack_ns; });
        for (size_t idx = 0; idx < kh; ++idx) {
            rep.hold_top_paths.push_back(reconstruct_timing_path(hold_endpoints[idx]));
        }
    }

    return rep;
}

std::string PowerReport::format_report_power(const std::string& design_name,
                                             bool show_hierarchy) const {
    const double tot = total_power_w();
    auto pct = [&](double w) { return tot > 1e-18 ? (100.0 * w / tot) : 0.0; };
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(4);
    oss << "****************************************\n"
        << "Report : power\n"
        << "Design : " << design_name << "\n"
        << "Tool   : Neo Synthesizer\n"
        << "****************************************\n\n"
        << "  Operating Voltage : " << std::setprecision(3) << voltage_v << " V\n"
        << "  Clock Period      : " << clock_period_ns << " ns ("
        << std::setprecision(2) << (clock_period_ns > 1e-9 ? (1000.0 / clock_period_ns) : 0.0) << " MHz)\n"
        << "  Default Toggle    : " << std::setprecision(3) << toggle_rate << " toggles/cycle\n\n"
        << std::setprecision(4)
        << "  Power Component            Power (mW)     Share\n"
        << "  -------------------------------------------------\n"
        << "  Internal Power        " << std::setw(14) << (internal_power_w * 1e3)
        << std::setw(10) << std::setprecision(2) << pct(internal_power_w) << "%\n"
        << std::setprecision(4)
        << "  Switching Power       " << std::setw(14) << (switching_power_w * 1e3)
        << std::setw(10) << std::setprecision(2) << pct(switching_power_w) << "%\n"
        << std::setprecision(4)
        << "  Leakage Power         " << std::setw(14) << (leakage_power_w * 1e3)
        << std::setw(10) << std::setprecision(2) << pct(leakage_power_w) << "%\n"
        << "  -------------------------------------------------\n"
        << std::setprecision(4)
        << "  Total Power           " << std::setw(14) << (tot * 1e3)
        << std::setw(10) << std::setprecision(2) << 100.0 << "%\n\n"
        << std::setprecision(4)
        << "  Group Breakdown            Power (mW)     Share\n"
        << "  -------------------------------------------------\n"
        << "  Combinational         " << std::setw(14) << (comb_power_w * 1e3)
        << std::setw(10) << std::setprecision(2) << pct(comb_power_w) << "%\n"
        << std::setprecision(4)
        << "  Sequential            " << std::setw(14) << (seq_power_w * 1e3)
        << std::setw(10) << std::setprecision(2) << pct(seq_power_w) << "%\n"
        << std::setprecision(4)
        << "  Macro / Black Box     " << std::setw(14) << (macro_power_w * 1e3)
        << std::setw(10) << std::setprecision(2) << pct(macro_power_w) << "%\n";

    if (show_hierarchy && !hierarchy.empty()) {
        oss << "\n  Hierarchy                  Cells     Int(mW)     Sw(mW)   Leak(mW)  Total(mW)\n"
            << "  -----------------------------------------------------------------------------\n";
        for (size_t i = 0; i < std::min<size_t>(hierarchy.size(), 24); ++i) {
            const auto& h = hierarchy[i];
            oss << "  " << std::left << std::setw(24) << h.name.substr(0, 23)
                << std::right << std::setw(7) << h.cell_count
                << std::setprecision(4)
                << std::setw(12) << (h.internal_w * 1e3)
                << std::setw(11) << (h.switching_w * 1e3)
                << std::setw(11) << (h.leakage_w * 1e3)
                << std::setw(11) << (h.total_w() * 1e3) << "\n";
        }
    }
    return oss.str();
}

PowerReport analyze_power(const ir::Module& mod,
                          const tech::LibertyLibrary& lib,
                          const StaReport& sta_rep,
                          const StaConfig& cfg) {
    PowerReport pr;
    const TimingConstraints* sdc = cfg.constraints ? &(*cfg.constraints) : nullptr;
    pr.voltage_v       = lib.nom_voltage_v > 0.0 ? lib.nom_voltage_v : 1.0;
    pr.clock_period_ns = sdc ? sdc->effective_clock_period(cfg.clock_period_ns) : cfg.clock_period_ns;
    pr.toggle_rate     = sdc ? sdc->default_toggle_rate : 0.2;
    const double freq_hz   = (pr.clock_period_ns > 1e-9) ? (1e9 / pr.clock_period_ns) : 0.0;
    const double v2        = pr.voltage_v * pr.voltage_v;
    const double e_scale_j = lib.power_energy_scale_to_j();

    std::unordered_map<std::string, const LibertyCell*> lib_map;
    lib_map.reserve(lib.cells.size() * 2);
    for (const auto& c : lib.cells) lib_map[c.name] = &c;

    auto hier_key = [](const std::string& cname) -> std::string {
        auto pos = cname.find("__");
        if (pos != std::string::npos && pos > 0) return cname.substr(0, pos);
        auto slash = cname.find('/');
        if (slash != std::string::npos && slash > 0) return cname.substr(0, slash);
        return "(top)";
    };

    std::unordered_map<std::string, HierPowerEntry> hmap;
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        const auto& c = mod.cells[i];
        auto it = lib_map.find(c.type_name);
        if (it == lib_map.end()) continue;
        const LibertyCell* lc = it->second;

        double tr = pr.toggle_rate;
        if (sdc && !sdc->switching_activity.empty()) {
            if (auto ait = sdc->switching_activity.find(c.name); ait != sdc->switching_activity.end()) {
                tr = ait->second.toggle_rate;
            }
        }
        const double load_pf = (i < sta_rep.cell_load.size()) ? sta_rep.cell_load[i] : 0.0;
        const double in_sl   = (i < sta_rep.cell_in_slew.size() && sta_rep.cell_in_slew[i] > 0.0)
                                   ? sta_rep.cell_in_slew[i]
                                   : cfg.input_slew_ns;

        // 1. Static leakage power (Watts)
        const double p_leak = lc->leakage_power_w;
        // 2. Output net switching power: P_sw = 0.5 * toggle_rate * f_clk * C_load * Vdd^2
        const double p_sw   = 0.5 * tr * freq_hz * (load_pf * 1e-12) * v2;
        // 3. Internal power from Liberty internal_power tables:
        //    Sequential cells toggle their clock pin 2x per cycle + data toggles at `tr`.
        double p_int = 0.0;
        const double out_e_j = lc->internal_energy_j({}, load_pf, in_sl, e_scale_j);
        p_int += 0.5 * tr * freq_hz * out_e_j;
        if (lc->is_sequential || lc->is_clock_gate) {
            for (const auto& p : lc->pins) {
                if (!p.is_clock || p.internal_powers.empty()) continue;
                double clk_e = 0.0;
                for (const auto& pa : p.internal_powers) clk_e += pa.avg_energy(load_pf, cfg.clock_slew_ns);
                clk_e = (clk_e / static_cast<double>(p.internal_powers.size())) * e_scale_j;
                p_int += freq_hz * clk_e; // rising + falling clock edges = 2 * 0.5 * f_clk
            }
        }

        pr.leakage_power_w   += p_leak;
        pr.switching_power_w += p_sw;
        pr.internal_power_w  += p_int;
        const double p_tot = p_leak + p_sw + p_int;
        if (c.kind == CellKind::Instance || lc->is_macro) pr.macro_power_w += p_tot;
        else if (lc->is_sequential || lc->is_clock_gate) pr.seq_power_w += p_tot;
        else pr.comb_power_w += p_tot;

        auto& he = hmap[hier_key(c.name)];
        if (he.name.empty()) he.name = hier_key(c.name);
        he.cell_count++;
        he.internal_w  += p_int;
        he.switching_w += p_sw;
        he.leakage_w   += p_leak;
    }

    pr.hierarchy.reserve(hmap.size());
    for (auto& [k, v] : hmap) pr.hierarchy.push_back(std::move(v));
    std::sort(pr.hierarchy.begin(), pr.hierarchy.end(),
              [](const HierPowerEntry& a, const HierPowerEntry& b) {
                  return a.total_w() > b.total_w();
              });
    return pr;
}

} // namespace neo::sta
