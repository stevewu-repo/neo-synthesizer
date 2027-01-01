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
                                            const std::string& group_filter) const {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(std::clamp(sig_digits, 2, 6));
    oss << "****************************************\n"
        << "Report : timing\n"
        << "        -path full\n"
        << "        -delay max\n";
    if (!group_filter.empty()) {
        oss << "        -group " << group_filter << "\n";
    }
    oss << "        -max_paths " << max_paths << "\n"
        << "Tool   : Neo Synthesizer\n"
        << "****************************************\n\n";

    const std::vector<TimingPath>* src_paths = &top_paths;
    if (!group_filter.empty()) {
        const PathGroupReport* pg = find_path_group(group_filter);
        if (!pg || pg->top_paths.empty()) {
            oss << "No constrained timing paths found in path group '" << group_filter << "'.\n";
            return oss.str();
        }
        src_paths = &pg->top_paths;
    }

    if (src_paths->empty()) {
        oss << "No constrained timing paths found.\n";
        return oss.str();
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
            << "  Path Type:  max\n\n"
            << "  Point                                              Incr       Path\n"
            << "  --------------------------------------------------------------------\n";

        if (tp.input_delay_ns > 0.0) {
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

        oss << "  " << std::left << std::setw(48)
            << ("clock " + (tp.clock_name.empty() ? std::string("default") : tp.clock_name) + " (rise edge)")
            << std::right << std::setw(10) << tp.clock_period_ns
            << std::setw(10) << tp.clock_period_ns << "\n";
        double running_req = tp.clock_period_ns;
        if (tp.clock_uncertainty_ns > 0.0) {
            running_req -= tp.clock_uncertainty_ns;
            oss << "  " << std::left << std::setw(48) << "clock uncertainty"
                << std::right << std::setw(10) << (-tp.clock_uncertainty_ns)
                << std::setw(10) << running_req << "\n";
        }
        if (tp.endpoint_is_port && tp.output_delay_ns != 0.0) {
            running_req -= tp.output_delay_ns;
            oss << "  " << std::left << std::setw(48) << "output external delay"
                << std::right << std::setw(10) << (-tp.output_delay_ns)
                << std::setw(10) << running_req << "\n";
        } else if (!tp.endpoint_is_port && tp.setup_ns > 0.0) {
            running_req -= tp.setup_ns;
            oss << "  " << std::left << std::setw(48) << "library setup time"
                << std::right << std::setw(10) << (-tp.setup_ns)
                << std::setw(10) << running_req << "\n";
        }
        oss << "  " << std::left << std::setw(48) << "data required time"
            << std::right << std::setw(20) << tp.data_required_ns << "\n"
            << "  --------------------------------------------------------------------\n"
            << "  " << std::left << std::setw(48)
            << (tp.slack_ns >= -1e-9 ? "slack (MET)" : "slack (VIOLATED)")
            << std::right << std::setw(20) << tp.slack_ns << "\n\n";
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
            << "No. of Violating Paths:       " << violating_endpoints << "\n\n";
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

    // Forward pass: Separate Rise (0) / Fall (1) Arrival Time (AT), 2D NLDM Slew propagation,
    // and unate-aware Startpoint tracking (matches PrimeTime timing_sense semantics).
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
    // Dual-tag launch propagation so faster reg2reg paths are never shadowed by slower
    // in2reg paths at shared muxes/cones (matches Synopsys DC / PrimeTime multi-tag STA):
    //   kTagReg  (0) = launched from sequential cell / macro (feeds reg2reg, reg2out)
    //   kTagPort (1) = launched from primary input port      (feeds in2reg,  in2out)
    constexpr int8_t kTagReg  = 0;
    constexpr int8_t kTagPort = 1;
    struct TagState {
        Rf2 at  = {-1.0, -1.0}; // < 0 means this launch domain has not reached this net
        Rf2 ind = {0.0, 0.0};
        std::array<std::string, 2> sp;
        std::array<PredInfo, 2> pred;
    };
    std::unordered_map<BitKey, Rf2, BitKeyHash> arrival;
    std::unordered_map<BitKey, Rf2, BitKeyHash> slew;
    std::unordered_map<BitKey, std::array<PredInfo, 2>, BitKeyHash> pred;
    std::unordered_map<BitKey, std::array<std::string, 2>, BitKeyHash> startpoint;
    std::unordered_map<BitKey, Rf2, BitKeyHash> start_in_delay;
    std::unordered_map<BitKey, std::array<TagState, 2>, BitKeyHash> tag_state;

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
                std::string pname = bit_name(mod, bk);
                double in_del = is_clk ? 0.0
                                       : (sdc ? sdc->input_delay_max(pname, cfg.input_delay_ns)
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
                    auto& ts = tag_state[bk][kTagPort];
                    ts.at  = {in_del, in_del};
                    ts.ind = {in_del, in_del};
                    ts.sp  = {pname, pname};
                }
            }
        }
    }
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        const LibertyCell* lc = lcells[i];
        if (!lc) continue;
        if (mod.cells[i].kind == CellKind::Instance) {
            for (const auto& pin : lc->pins) {
                if (pin.direction != PinDir::Output) continue;
                auto pit = mod.cells[i].ports.find(pin.name);
                if (pit == mod.cells[i].ports.end() || pit->second.empty()) continue;
                for (const auto& qb : pit->second.to_bits()) {
                    if (!qb.is_wire()) continue;
                    BitKey bk = resolve(BitKey{*qb.wire, qb.offset});
                    double cap = load_cap[bk];
                    Rf2 tcq = {0.0, 0.0};
                    Rf2 qsl = {eff_clk_slew, eff_clk_slew};
                    for (const auto& arc : pin.timing_arcs) {
                        if (arc.timing_type == "rising_edge" || arc.timing_type == "falling_edge") {
                            for (int rf = 0; rf < 2; ++rf) {
                                tcq[rf] = std::max(tcq[rf], arc.delay(rf, cap, eff_clk_slew));
                                qsl[rf] = std::max(qsl[rf], arc.transition(rf, cap, eff_clk_slew));
                            }
                        }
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
                        auto& ts = tag_state[bk][kTagReg];
                        ts.at   = tcq;
                        ts.ind  = {0.0, 0.0};
                        ts.sp   = {mod.cells[i].name, mod.cells[i].name};
                        ts.pred = pred[bk];
                    }
                    double max_tcq = std::max(tcq[0], tcq[1]);
                    double max_qsl = std::max(qsl[0], qsl[1]);
                    rep.cell_arrival[i] = std::max(rep.cell_arrival[i], max_tcq);
                    rep.cell_delay[i]   = std::max(rep.cell_delay[i], max_tcq);
                    rep.cell_load[i]    = std::max(rep.cell_load[i], cap);
                    rep.cell_slew[i]    = std::max(rep.cell_slew[i], max_qsl);
                    rep.cell_in_slew[i] = eff_clk_slew;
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
            double cap = load_cap[bk];
            double wc  = get_wire_cap(bk);
            auto pin_tcq_rf = [&](int rf) -> double {
                double worst = 0.0;
                for (const auto& arc : outp->timing_arcs) {
                    if (arc.timing_type == "rising_edge" || arc.timing_type == "falling_edge" ||
                        arc.timing_type.empty()) {
                        worst = std::max(worst, arc.delay(rf, cap, eff_clk_slew));
                    }
                }
                return worst > 0.0 ? worst : lc->clk_to_q_delay_rf(rf, cap, eff_clk_slew);
            };
            auto pin_qsl_rf = [&](int rf) -> double {
                double worst = 0.0;
                for (const auto& arc : outp->timing_arcs) {
                    if (arc.timing_type == "rising_edge" || arc.timing_type == "falling_edge" ||
                        arc.timing_type.empty()) {
                        worst = std::max(worst, arc.transition(rf, cap, eff_clk_slew));
                    }
                }
                return worst > 0.0 ? worst : lc->clk_to_q_slew_rf(rf, cap, eff_clk_slew);
            };
            Rf2 tcq = {pin_tcq_rf(0), pin_tcq_rf(1)};
            Rf2 qsl = {pin_qsl_rf(0), pin_qsl_rf(1)};
            arrival[bk]        = tcq;
            slew[bk]           = qsl;
            startpoint[bk]     = {mod.cells[i].name, mod.cells[i].name};
            start_in_delay[bk] = {0.0, 0.0};
            pred[bk] = {
                PredInfo{false, static_cast<CellId>(i), bk, 0, tcq[0], cap, qsl[0], 0.0, wc},
                PredInfo{false, static_cast<CellId>(i), bk, 1, tcq[1], cap, qsl[1], 0.0, wc},
            };
            {
                auto& ts = tag_state[bk][kTagReg];
                ts.at   = tcq;
                ts.ind  = {0.0, 0.0};
                ts.sp   = {mod.cells[i].name, mod.cells[i].name};
                ts.pred = pred[bk];
            }
            rep.cell_arrival[i] = std::max(rep.cell_arrival[i], std::max(tcq[0], tcq[1]));
            rep.cell_delay[i]   = std::max(rep.cell_delay[i],   std::max(tcq[0], tcq[1]));
            rep.cell_load[i]    = std::max(rep.cell_load[i],    cap);
            rep.cell_slew[i]    = std::max(rep.cell_slew[i],    std::max(qsl[0], qsl[1]));
            rep.cell_in_slew[i] = eff_clk_slew;
        }
    }

    for (CellId cid : topo) {
        const Cell& c = mod.cells[cid];
        const LibertyCell* lc = lcells[cid];
        for (const auto* outp : lc->output_pins()) {
            auto opit = c.ports.find(outp->name);
            if (opit == c.ports.end() || opit->second.empty()) continue;
            SigBit ob = opit->second.bit(0);
            if (!ob.is_wire()) continue;
            BitKey obk = resolve(BitKey{*ob.wire, ob.offset});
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
            std::array<TagState, 2> best_tag;
            for (int t = 0; t < 2; ++t) {
                best_tag[t].pred[0].cell = cid; best_tag[t].pred[0].load_pf = cap; best_tag[t].pred[0].wire_cap = wc;
                best_tag[t].pred[1].cell = cid; best_tag[t].pred[1].load_pf = cap; best_tag[t].pred[1].wire_cap = wc;
            }

            auto relax_arc = [&](const std::string& in_pin_name, const SigBit& ib,
                                 double in_pin_cap, TimingSense sense,
                                 const TimingArc* arc, double fallback_d) {
                Rf2 in_at = {0.0, 0.0};
                Rf2 in_sl = {cfg.input_slew_ns, cfg.input_slew_ns};
                BitKey ibk{};
                double wd_in = 0.0;
                bool has_in_wire = ib.is_wire();
                const std::array<TagState, 2>* in_tags = nullptr;
                if (has_in_wire) {
                    ibk = resolve(BitKey{*ib.wire, ib.offset});
                    if (auto ait = arrival.find(ibk); ait != arrival.end()) in_at = ait->second;
                    if (auto sit = slew.find(ibk); sit != slew.end()) in_sl = sit->second;
                    if (auto tit = tag_state.find(ibk); tit != tag_state.end()) in_tags = &tit->second;
                    wd_in = get_sink_wire_delay(ibk, in_pin_cap);
                }
                const Rf2 pin_sl = {degrade_slew(in_sl[0], wd_in), degrade_slew(in_sl[1], wd_in)};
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
                        // Independent dual-tag relaxation (kTagReg and kTagPort).
                        if (in_tags) {
                            for (int t = 0; t < 2; ++t) {
                                const double tat = (*in_tags)[t].at[in_rf];
                                if (tat < 0.0) continue;
                                if (tat + d > best_tag[t].at[out_rf]) {
                                    best_tag[t].at[out_rf]               = tat + d;
                                    best_tag[t].ind[out_rf]              = (*in_tags)[t].ind[in_rf];
                                    best_tag[t].sp[out_rf]               = (*in_tags)[t].sp[in_rf];
                                    best_tag[t].pred[out_rf].has_pred    = true;
                                    best_tag[t].pred[out_rf].in_bit      = ibk;
                                    best_tag[t].pred[out_rf].in_rf       = static_cast<uint8_t>(in_rf);
                                    best_tag[t].pred[out_rf].stage_delay = d;
                                    best_tag[t].pred[out_rf].wire_delay  = wd_in;
                                    best_tag[t].pred[out_rf].out_slew    = sl;
                                }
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
            }
            arrival[obk]        = best_at;
            slew[obk]           = worst_sl;
            pred[obk]           = best_pred;
            startpoint[obk]     = std::move(best_sp);
            start_in_delay[obk] = best_ind;
            if (best_tag[0].at[0] >= 0.0 || best_tag[0].at[1] >= 0.0 ||
                best_tag[1].at[0] >= 0.0 || best_tag[1].at[1] >= 0.0) {
                tag_state[obk] = std::move(best_tag);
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

    // Collect timing endpoints (primary outputs, DFF D/E pins, SRAM inputs) & seed Rise/Fall Required Times.
    struct Endpoint {
        BitKey bit;
        uint8_t end_rf        = 0; // 0 = Rise, 1 = Fall (whichever has worse slack)
        std::string name;
        std::string startpoint;
        double in_delay_ns    = 0.0;
        double required_ns    = 0.0;
        double setup_ns       = 0.0;
        double out_delay_ns   = 0.0;
        double end_wire_ns    = 0.0; // wire RC delay from last driver to endpoint pin/port
        double eff_period_ns  = 0.0;
        double slack_ns       = 0.0;
        double arrival_ns     = 0.0;
        bool is_port          = false;
        CellId seq_cell       = kInvalidId;
        bool start_is_port    = false;
        int8_t launch_tag     = -1;  // -1 = untagged fallback, 0 = kTagReg, 1 = kTagPort
        std::string path_group;
        double group_weight   = 1.0;
        double crit_range_ns  = 0.0;
    };
    std::vector<Endpoint> endpoints;       // 1 physical worst-slack entry per endpoint pin (global metrics)
    std::vector<Endpoint> group_endpoints; // per-(endpoint, launch_tag) entries so reg2reg is never shadowed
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
                                double out_del,
                                double wd_ep,
                                auto&& setup_fn) {
        auto eval_domain = [&](int8_t tag, const Rf2& dom_at, const Rf2& dom_ind,
                               const std::array<std::string, 2>& dom_sp,
                               Endpoint& out_ep) -> bool {
            bool has = false;
            for (int rf = 0; rf < 2; ++rf) {
                if (tag >= 0 && dom_at[rf] < 0.0) continue;
                const std::string& sp = dom_sp[rf];
                if (sdc && sdc->is_false_path(sp, ex_target)) continue;
                const double setup = setup_fn(rf);
                double per = eff_period;
                if (sdc) {
                    if (auto md = sdc->max_delay_override(sp, ex_target)) {
                        per = *md;
                    } else {
                        per = eff_period * static_cast<double>(sdc->setup_multicycle(sp, ex_target));
                    }
                }
                const double req = per - eff_unc - out_del - setup;
                tighten_req(bk, rf, req - wd_ep);
                const double arr = (dom_at[rf] > 0.0 ? dom_at[rf] : 0.0) + wd_ep;
                const double sl  = req - arr;
                if (!has || sl < out_ep.slack_ns) {
                    has    = true;
                    out_ep = {bk, static_cast<uint8_t>(rf), ep_name, sp, dom_ind[rf],
                              req, setup, out_del, wd_ep, per, sl, arr, is_port, seq_cell,
                              (tag == kTagPort), tag, {}, 1.0, 0.0};
                }
            }
            return has;
        };

        Endpoint worst_phys;
        bool has_phys = false;
        auto tit = tag_state.find(bk);
        if (tit != tag_state.end()) {
            for (int8_t tag = 0; tag < 2; ++tag) {
                Endpoint dom_ep;
                if (eval_domain(tag, tit->second[tag].at, tit->second[tag].ind,
                                tit->second[tag].sp, dom_ep)) {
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
            if (eval_domain(-1, at, ind, sp, fb_ep)) {
                fb_ep.start_is_port =
                    !fb_ep.startpoint.empty() && input_port_names.contains(fb_ep.startpoint);
                worst_phys = fb_ep;
                has_phys   = true;
                group_endpoints.push_back(std::move(fb_ep));
            }
        }
        if (has_phys) endpoints.push_back(std::move(worst_phys));
    };

    for (const auto& w : mod.wires) {
        if (w.port_dir != PortDir::Output) continue;
        for (uint32_t b = 0; b < w.width; ++b) {
            BitKey raw_bk{w.id, b};
            BitKey bk = resolve(raw_bk);
            std::string ep_name = bit_name(mod, raw_bk);
            double out_del = sdc ? sdc->output_delay_max(ep_name, cfg.output_delay_ns) : cfg.output_delay_ns;
            if (dff_q_bits.contains(bk) && !sdc && out_del == 0.0) continue;
            const double port_load = sdc ? sdc->output_load(ep_name, cfg.output_load_pf) : cfg.output_load_pf;
            const double wd_ep     = get_sink_wire_delay(bk, port_load);

            collect_endpoint(bk, ep_name, ep_name, true, kInvalidId, out_del, wd_ep,
                             [](int) { return 0.0; });
        }
    }
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        const LibertyCell* lc = lcells[i];
        if (!lc) continue;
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
                    collect_endpoint(bk, ep_name, mod.cells[i].name, false, static_cast<CellId>(i),
                                     0.0, wd_ep, [&](int rf) {
                                         const double ep_sl = degrade_slew(d_sl[rf], wd_ep);
                                         double setup = 0.0;
                                         for (const auto& arc : pin.timing_arcs) {
                                             if (arc.timing_type == "setup_rising" ||
                                                 arc.timing_type == "setup_falling") {
                                                 setup = std::max(setup, arc.delay(rf, ep_sl, eff_clk_slew));
                                             }
                                         }
                                         return setup;
                                     });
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
            collect_endpoint(bk, ep_name, mod.cells[i].name, false, static_cast<CellId>(i),
                             0.0, wd_ep, [&](int rf) {
                                 const double ep_sl = degrade_slew(d_sl[rf], wd_ep);
                                 return lc->setup_time_rf(dpin, rf, ep_sl, eff_clk_slew);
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
        BitKey cur = ep.bit;
        uint8_t cur_rf = ep.end_rf;
        const bool use_tag = (ep.launch_tag == kTagReg || ep.launch_tag == kTagPort);
        for (int hops = 0; hops < 256; ++hops) {
            const PredInfo* pp = nullptr;
            double stage_arr = 0.0;
            if (use_tag) {
                auto tit = tag_state.find(cur);
                if (tit != tag_state.end() && tit->second[ep.launch_tag].pred[cur_rf].cell != kInvalidId) {
                    pp = &tit->second[ep.launch_tag].pred[cur_rf];
                    stage_arr = tit->second[ep.launch_tag].at[cur_rf];
                }
            }
            if (!pp) {
                auto pit = pred.find(cur);
                if (pit == pred.end() || pit->second[cur_rf].cell == kInvalidId) break;
                pp = &pit->second[cur_rf];
                stage_arr = arrival.contains(cur) ? arrival[cur][cur_rf] : 0.0;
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
            if (!p.has_pred) break;
            cur    = p.in_bit;
            cur_rf = p.in_rf;
        }
        std::reverse(rev_path.begin(), rev_path.end());

        TimingPath tp;
        tp.startpoint           = ep.startpoint;
        tp.endpoint             = ep.name;
        tp.clock_name           = primary_clk;
        tp.path_group           = ep.path_group;
        tp.path_group_weight    = ep.group_weight;
        tp.input_delay_ns       = ep.in_delay_ns;
        tp.output_delay_ns      = ep.out_delay_ns;
        tp.setup_ns             = ep.setup_ns;
        tp.clock_uncertainty_ns = eff_unc;
        tp.clock_period_ns      = ep.eff_period_ns;
        tp.data_arrival_ns      = ep.arrival_ns;
        tp.data_required_ns     = ep.required_ns;
        tp.slack_ns             = ep.slack_ns;
        tp.startpoint_is_port   = ep.start_is_port;
        tp.endpoint_is_port     = ep.is_port;
        tp.steps                = std::move(rev_path);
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

    // Extract global top-K worst endpoints (partial_sort for speed on large designs).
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

    return rep;
}

} // namespace neo::sta
