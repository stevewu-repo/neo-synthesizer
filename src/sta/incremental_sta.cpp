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

#include "neo/sta/incremental_sta.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <queue>
#include <unordered_set>

namespace neo::sta {

namespace {

using namespace neo::ir;
using namespace neo::tech;

bool valid_in_rf(TimingSense sense, int out_rf, int in_rf) {
    if (sense == TimingSense::PositiveUnate) return in_rf == out_rf;
    if (sense == TimingSense::NegativeUnate) return in_rf != out_rf;
    return true;
}

std::string bit_name_str(const Module& mod, WireId wid, uint32_t offset) {
    const Wire& w = mod.wires[wid];
    return w.width == 1 ? w.name : (w.name + "[" + std::to_string(offset) + "]");
}

} // namespace

IncrementalSta::BitKey IncrementalSta::resolve(BitKey k) const {
    auto it = alias_parent_.find(k);
    if (it == alias_parent_.end()) return k;
    BitKey cur = k;
    int guard = 0;
    while (guard++ < 64) {
        auto pit = alias_parent_.find(cur);
        if (pit == alias_parent_.end() || pit->second == cur) break;
        cur = pit->second;
    }
    return cur;
}

double IncrementalSta::get_wire_cap(const BitKey& bk) const {
    if (!active_wlm_) return 0.0;
    auto it = fanout_cnt_.find(bk);
    if (it == fanout_cnt_.end() || it->second == 0) return 0.0;
    double len = active_wlm_->estimate_length(it->second);
    return active_wlm_->capacitance * len * lib_->cap_scale_to_pf;
}

double IncrementalSta::get_sink_wire_delay(const BitKey& bk, double sink_pin_cap) const {
    if (!active_wlm_) return 0.0;
    auto it = fanout_cnt_.find(bk);
    if (it == fanout_cnt_.end() || it->second == 0) return 0.0;
    const uint32_t fo = it->second;
    const double len = active_wlm_->estimate_length(fo);
    const double r_tot = active_wlm_->resistance * len * lib_->res_scale_to_kohm;
    const double c_wire = active_wlm_->capacitance * len * lib_->cap_scale_to_pf;
    if (r_tot <= 0.0) return 0.0;
    const double inv_fo = 1.0 / static_cast<double>(fo);
    switch (tree_type_) {
        case WireTreeType::BestCase:
            return 0.0;
        case WireTreeType::WorstCase: {
            double c_total = load_cap_.contains(bk) ? load_cap_.at(bk) : (c_wire + sink_pin_cap);
            return r_tot * (c_total - 0.5 * c_wire);
        }
        case WireTreeType::Balanced:
        default:
            return (r_tot * inv_fo) * (0.5 * c_wire * inv_fo + sink_pin_cap);
    }
}

double IncrementalSta::degrade_slew(double in_slew, double wire_delay) const {
    if (wire_delay <= 0.0) return in_slew;
    // Matches `sta.cpp`: 2.2 * Elmore RC ramp added in quadrature with driver slew.
    const double rc_slew = 2.2 * wire_delay;
    return std::hypot(in_slew, rc_slew);
}

IncrementalSta::IncrementalSta(const Module& mod,
                               const LibertyLibrary& lib,
                               const StaConfig& cfg)
    : mod_(&mod), lib_(&lib), cfg_(cfg), sdc_(cfg_.constraints ? &(*cfg_.constraints) : nullptr) {
    eff_period_   = sdc_ ? sdc_->effective_clock_period(cfg_.clock_period_ns) : cfg_.clock_period_ns;
    eff_unc_      = sdc_ ? sdc_->effective_setup_uncertainty() : 0.0;
    eff_clk_slew_ = sdc_ ? sdc_->effective_clock_slew(cfg_.clock_slew_ns) : cfg_.clock_slew_ns;

    lib_map_.reserve(lib.cells.size() * 2);
    for (const auto& c : lib.cells) lib_map_[c.name] = &c;

    lcells_.resize(mod.cells.size(), nullptr);
    is_comb_.assign(mod.cells.size(), false);
    cell_slack_.assign(mod.cells.size(), std::numeric_limits<double>::infinity());
    cell_arrival_.assign(mod.cells.size(), 0.0);

    double total_area = 0.0;
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        if (mod.cells[i].kind != CellKind::TargetCell && mod.cells[i].kind != CellKind::Instance) continue;
        auto it = lib_map_.find(mod.cells[i].type_name);
        if (it == lib_map_.end()) continue;
        lcells_[i] = it->second;
        total_area += it->second->area;
        if (mod.cells[i].kind == CellKind::TargetCell && !it->second->is_sequential && !it->second->is_clock_gate) {
            is_comb_[i] = true;
        }
    }

    // Wire load model selection (matches sta.cpp).
    tree_type_ = cfg_.wire_tree_type.value_or(lib.default_tree_type);
    std::string req_wlm = !cfg_.wire_load_model.empty()
                              ? cfg_.wire_load_model
                              : (sdc_ ? sdc_->wire_load_model : std::string{});
    if (req_wlm == "auto") {
        std::string sel = sdc_ ? sdc_->wire_load_selection_group : std::string{};
        active_wlm_ = lib.select_wire_load(total_area, sel);
    } else if (!req_wlm.empty() && req_wlm != "none") {
        active_wlm_ = lib.find_wire_load(req_wlm);
    }

    // Build wire alias union-find from continuous assignments.
    auto uf_find = [&](BitKey k, auto& self) -> BitKey {
        auto it = alias_parent_.find(k);
        if (it == alias_parent_.end() || it->second == k) return k;
        return it->second = self(it->second, self);
    };
    for (const auto& conn : mod.connections) {
        auto lbits = conn.lhs.to_bits();
        auto rbits = conn.rhs.to_bits();
        size_t n = std::min(lbits.size(), rbits.size());
        for (size_t k = 0; k < n; ++k) {
            if (!lbits[k].is_wire() || !rbits[k].is_wire()) continue;
            BitKey lk{*lbits[k].wire, lbits[k].offset};
            BitKey rk{*rbits[k].wire, rbits[k].offset};
            BitKey rl = uf_find(lk, uf_find);
            BitKey rr = uf_find(rk, uf_find);
            if (!(rl == rr)) alias_parent_[rl] = rr;
        }
    }
    for (auto& [k, v] : alias_parent_) v = uf_find(k, uf_find);

    // Build driver, sink, fanout, and load_cap maps.
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        const LibertyCell* lc = lcells_[i];
        if (!lc) continue;
        const Cell& c = mod.cells[i];
        for (const auto& pin : lc->pins) {
            auto pit = c.ports.find(pin.name);
            if (pit == c.ports.end() || pit->second.empty()) continue;
            for (const auto& sb : pit->second.to_bits()) {
                if (!sb.is_wire()) continue;
                BitKey bk = resolve(BitKey{*sb.wire, sb.offset});
                if (pin.direction == PinDir::Output) {
                    bit_driver_[bk] = static_cast<CellId>(i);
                } else if (pin.direction == PinDir::Input) {
                    load_cap_[bk] += pin.capacitance;
                    fanout_cnt_[bk] += 1;
                    if (is_comb_[i]) bit_sinks_[bk].push_back(static_cast<CellId>(i));
                }
            }
        }
    }
    for (const auto& w : mod.wires) {
        if (w.port_dir != PortDir::Output) continue;
        for (uint32_t b = 0; b < w.width; ++b) {
            BitKey raw_bk{w.id, b};
            BitKey bk = resolve(raw_bk);
            std::string ep_name = bit_name_str(mod, w.id, b);
            double pl = sdc_ ? sdc_->output_load(ep_name, cfg_.output_load_pf) : cfg_.output_load_pf;
            load_cap_[bk] += pl;
            fanout_cnt_[bk] += 1;
        }
    }
    if (active_wlm_) {
        for (const auto& [bk, fo] : fanout_cnt_) {
            if (fo > 0) load_cap_[bk] += get_wire_cap(bk);
        }
    }

    // Topological sort + longest-path rank for priority-queue dirty-cone propagation.
    std::vector<uint32_t> indeg(mod.cells.size(), 0);
    std::vector<std::vector<CellId>> adj(mod.cells.size());
    topo_level_.assign(mod.cells.size(), 0);
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        if (!is_comb_[i]) continue;
        const LibertyCell* lc = lcells_[i];
        const Cell& c = mod.cells[i];
        std::unordered_set<CellId> seen;
        for (const auto& pin : lc->pins) {
            if (pin.direction != PinDir::Input) continue;
            auto pit = c.ports.find(pin.name);
            if (pit == c.ports.end() || pit->second.empty() || !pit->second.bit(0).is_wire()) continue;
            SigBit sb = pit->second.bit(0);
            BitKey bk = resolve(BitKey{*sb.wire, sb.offset});
            auto dit = bit_driver_.find(bk);
            if (dit != bit_driver_.end() && is_comb_[dit->second] && seen.insert(dit->second).second) {
                adj[dit->second].push_back(static_cast<CellId>(i));
                ++indeg[i];
            }
        }
    }
    std::queue<CellId> q;
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        if (is_comb_[i] && indeg[i] == 0) {
            topo_level_[i] = 1; // sequential cells stay at level 0 so DFF drivers always pop before comb sinks
            q.push(static_cast<CellId>(i));
        }
    }
    while (!q.empty()) {
        CellId u = q.front();
        q.pop();
        topo_order_.push_back(u);
        for (CellId v : adj[u]) {
            topo_level_[v] = std::max(topo_level_[v], topo_level_[u] + 1);
            if (--indeg[v] == 0) q.push(v);
        }
    }

    // Seed primary inputs & sequential outputs.
    for (const auto& w : mod.wires) {
        if (w.port_dir != PortDir::Input && w.port_dir != PortDir::InOut) continue;
        const bool is_clk = sdc_ && sdc_->is_clock_port(w.name);
        for (uint32_t b = 0; b < w.width; ++b) {
            BitKey bk = resolve(BitKey{w.id, b});
            std::string pname = bit_name_str(mod, w.id, b);
            double in_del = is_clk ? 0.0
                                   : (sdc_ ? sdc_->input_delay_max(pname, cfg_.input_delay_ns)
                                           : cfg_.input_delay_ns);
            double in_sl  = is_clk ? eff_clk_slew_
                                   : (sdc_ ? sdc_->input_slew(pname, cfg_.input_slew_ns)
                                           : cfg_.input_slew_ns);
            arrival_[bk] = {in_del, in_del};
            slew_[bk]    = {in_sl, in_sl};
        }
    }
    std::vector<BitKey> dummy_changed;
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        if (lcells_[i] && !is_comb_[i]) eval_seq_cell_forward(static_cast<CellId>(i), dummy_changed);
    }
    for (CellId cid : topo_order_) {
        eval_comb_cell_forward(cid, dummy_changed);
    }

    // Collect endpoints (POs, DFF/ICG pins, SRAM inputs).
    std::unordered_set<BitKey, BitKeyHash> dff_q_bits;
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        if (lcells_[i] && lcells_[i]->is_sequential) {
            for (const auto* op : lcells_[i]->output_pins()) {
                auto pit = mod.cells[i].ports.find(op->name);
                if (pit != mod.cells[i].ports.end() && !pit->second.empty() && pit->second.bit(0).is_wire()) {
                    SigBit qb = pit->second.bit(0);
                    dff_q_bits.insert(resolve(BitKey{*qb.wire, qb.offset}));
                }
            }
        }
    }
    for (const auto& w : mod.wires) {
        if (w.port_dir != PortDir::Output) continue;
        for (uint32_t b = 0; b < w.width; ++b) {
            BitKey raw_bk{w.id, b};
            BitKey bk = resolve(raw_bk);
            std::string ep_name = bit_name_str(mod, w.id, b);
            double out_del = sdc_ ? sdc_->output_delay_max(ep_name, cfg_.output_delay_ns) : cfg_.output_delay_ns;
            if (dff_q_bits.contains(bk) && !sdc_ && out_del == 0.0) continue;
            double pl = sdc_ ? sdc_->output_load(ep_name, cfg_.output_load_pf) : cfg_.output_load_pf;
            size_t idx = endpoints_.size();
            endpoints_.push_back({bk, ep_name, ep_name, true, kInvalidId, {}, out_del, pl, 0.0, {1e30, 1e30}});
            bit_to_endpoints_[bk].push_back(idx);
        }
    }
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        const LibertyCell* lc = lcells_[i];
        if (!lc || is_comb_[i]) continue;
        std::vector<std::string> dpins;
        if (lc->is_clock_gate && lc->icg.has_value() && !lc->icg->enable_pin.empty()) {
            dpins.push_back(lc->icg->enable_pin);
        } else if (lc->is_sequential && lc->ff.has_value()) {
            dpins.push_back(lc->ff->next_state);
            if (lc->ff->has_enable && !lc->ff->enable_pin.empty()) dpins.push_back(lc->ff->enable_pin);
        } else if (mod.cells[i].kind == CellKind::Instance) {
            for (const auto& p : lc->pins) {
                if (p.direction == PinDir::Input && !p.is_clock) dpins.push_back(p.name);
            }
        }
        for (const auto& dpin : dpins) {
            auto pit = mod.cells[i].ports.find(dpin);
            if (pit == mod.cells[i].ports.end() || pit->second.empty()) continue;
            const LibertyPin* dp = lc->find_pin(dpin);
            const double pcap = dp ? dp->capacitance : 0.0;
            for (const auto& sb : pit->second.to_bits()) {
                if (!sb.is_wire()) continue;
                BitKey bk = resolve(BitKey{*sb.wire, sb.offset});
                size_t idx = endpoints_.size();
                endpoints_.push_back({bk, mod.cells[i].name + "/" + dpin, mod.cells[i].name,
                                      false, static_cast<CellId>(i), dpin, 0.0, pcap, 0.0, {1e30, 1e30}});
                bit_to_endpoints_[bk].push_back(idx);
            }
        }
    }

    // Initial full endpoint + backward pass.
    for (size_t ei = 0; ei < endpoints_.size(); ++ei) {
        eval_endpoint(ei);
        const auto& ep = endpoints_[ei];
        auto& r = required_[ep.bit];
        if (!required_.contains(ep.bit)) r = {1e30, 1e30};
        for (int rf = 0; rf < 2; ++rf) r[rf] = std::min(r[rf], ep.req[rf]);
    }
    for (auto it = topo_order_.rbegin(); it != topo_order_.rend(); ++it) {
        eval_cell_backward_slack(*it);
    }
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        if (lcells_[i] && !is_comb_[i]) eval_cell_backward_slack(static_cast<CellId>(i));
    }
    refresh_global_summary();
}

bool IncrementalSta::eval_seq_cell_forward(CellId cid, std::vector<BitKey>& changed_bits) {
    const LibertyCell* lc = lcells_[cid];
    if (!lc || !lc->is_sequential) return false;
    const Cell& c = mod_->cells[cid];
    bool any_changed = false;
    double max_arr = 0.0;
    for (const auto* outp : lc->output_pins()) {
        auto pit = c.ports.find(outp->name);
        if (pit == c.ports.end() || pit->second.empty() || !pit->second.bit(0).is_wire()) continue;
        SigBit qb = pit->second.bit(0);
        BitKey bk = resolve(BitKey{*qb.wire, qb.offset});
        double cap = load_cap_[bk];
        Rf2 tcq = {lc->clk_to_q_delay_rf(0, cap, eff_clk_slew_),
                   lc->clk_to_q_delay_rf(1, cap, eff_clk_slew_)};
        Rf2 qsl = {lc->clk_to_q_slew_rf(0, cap, eff_clk_slew_),
                   lc->clk_to_q_slew_rf(1, cap, eff_clk_slew_)};
        max_arr = std::max(max_arr, std::max(tcq[0], tcq[1]));
        auto ait = arrival_.find(bk);
        auto sit = slew_.find(bk);
        bool diff = (ait == arrival_.end() || sit == slew_.end() ||
                     std::abs(ait->second[0] - tcq[0]) > 1e-7 ||
                     std::abs(ait->second[1] - tcq[1]) > 1e-7 ||
                     std::abs(sit->second[0] - qsl[0]) > 1e-7 ||
                     std::abs(sit->second[1] - qsl[1]) > 1e-7);
        arrival_[bk] = tcq;
        slew_[bk]    = qsl;
        if (diff) {
            changed_bits.push_back(bk);
            any_changed = true;
        }
    }
    cell_arrival_[cid] = max_arr;
    return any_changed;
}

bool IncrementalSta::eval_comb_cell_forward(CellId cid, std::vector<BitKey>& changed_bits) {
    const LibertyCell* lc = lcells_[cid];
    if (!lc) return false;
    const Cell& c = mod_->cells[cid];
    bool any_changed = false;
    double max_arr = 0.0;

    for (const auto* outp : lc->output_pins()) {
        auto opit = c.ports.find(outp->name);
        if (opit == c.ports.end() || opit->second.empty() || !opit->second.bit(0).is_wire()) continue;
        SigBit ob = opit->second.bit(0);
        BitKey obk = resolve(BitKey{*ob.wire, ob.offset});
        double cap = load_cap_[obk];

        Rf2 best_at  = {-1.0, -1.0};
        Rf2 worst_sl = {0.0, 0.0};
        auto relax = [&](const SigBit& ib, double in_cap, TimingSense sense,
                         const TimingArc* arc, double fb) {
            Rf2 in_at = {0.0, 0.0};
            Rf2 in_sl = {cfg_.input_slew_ns, cfg_.input_slew_ns};
            double wd_in = 0.0;
            if (ib.is_wire()) {
                BitKey ibk = resolve(BitKey{*ib.wire, ib.offset});
                if (auto ait = arrival_.find(ibk); ait != arrival_.end()) in_at = ait->second;
                if (auto sit = slew_.find(ibk); sit != slew_.end()) in_sl = sit->second;
                wd_in = get_sink_wire_delay(ibk, in_cap);
            }
            Rf2 pin_sl = {degrade_slew(in_sl[0], wd_in), degrade_slew(in_sl[1], wd_in)};
            for (int out_rf = 0; out_rf < 2; ++out_rf) {
                if (arc && ((out_rf == 0 && !arc->has_rise()) || (out_rf == 1 && !arc->has_fall()))) continue;
                for (int in_rf = 0; in_rf < 2; ++in_rf) {
                    if (!valid_in_rf(sense, out_rf, in_rf)) continue;
                    double d  = wd_in + (arc ? arc->delay(out_rf, cap, pin_sl[in_rf]) : fb);
                    double sl = arc ? arc->transition(out_rf, cap, pin_sl[in_rf]) : std::max(0.015, 0.8 * fb);
                    worst_sl[out_rf] = std::max(worst_sl[out_rf], sl);
                    best_at[out_rf]  = std::max(best_at[out_rf], in_at[in_rf] + d);
                }
            }
        };

        if (!outp->timing_arcs.empty()) {
            for (const auto& arc : outp->timing_arcs) {
                if (arc.related_pin.empty()) continue;
                auto ipit = c.ports.find(arc.related_pin);
                if (ipit == c.ports.end() || ipit->second.empty()) continue;
                const LibertyPin* ip = lc->find_pin(arc.related_pin);
                relax(ipit->second.bit(0), ip ? ip->capacitance : 0.0, arc.timing_sense, &arc, 0.0);
            }
        } else {
            double fb = lc->typical_delay(cap);
            for (const auto& pin : lc->pins) {
                if (pin.direction != PinDir::Input) continue;
                auto ipit = c.ports.find(pin.name);
                if (ipit == c.ports.end() || ipit->second.empty()) continue;
                relax(ipit->second.bit(0), pin.capacitance, TimingSense::NonUnate, nullptr, fb);
            }
        }

        for (int rf = 0; rf < 2; ++rf) {
            if (best_at[rf] < 0.0) best_at[rf] = 0.0;
            if (worst_sl[rf] <= 0.0) worst_sl[rf] = cfg_.input_slew_ns;
        }
        max_arr = std::max(max_arr, std::max(best_at[0], best_at[1]));
        auto ait = arrival_.find(obk);
        auto sit = slew_.find(obk);
        bool diff = (ait == arrival_.end() || sit == slew_.end() ||
                     std::abs(ait->second[0] - best_at[0]) > 1e-7 ||
                     std::abs(ait->second[1] - best_at[1]) > 1e-7 ||
                     std::abs(sit->second[0] - worst_sl[0]) > 1e-7 ||
                     std::abs(sit->second[1] - worst_sl[1]) > 1e-7);
        arrival_[obk] = best_at;
        slew_[obk]    = worst_sl;
        if (diff) {
            changed_bits.push_back(obk);
            any_changed = true;
        }
    }
    cell_arrival_[cid] = max_arr;
    return any_changed;
}

bool IncrementalSta::eval_endpoint(size_t ep_idx) {
    auto& ep = endpoints_[ep_idx];
    const double wd_ep = get_sink_wire_delay(ep.bit, ep.pin_cap);
    Rf2 at = arrival_.contains(ep.bit) ? arrival_[ep.bit] : Rf2{0.0, 0.0};
    Rf2 sl = slew_.contains(ep.bit) ? slew_[ep.bit] : Rf2{cfg_.input_slew_ns, cfg_.input_slew_ns};
    double best_sl = std::numeric_limits<double>::infinity();
    Rf2 new_req = {1e30, 1e30};
    for (int rf = 0; rf < 2; ++rf) {
        double setup = 0.0;
        if (!ep.is_port && ep.seq_cid != kInvalidId && lcells_[ep.seq_cid]) {
            const double ep_sl = degrade_slew(sl[rf], wd_ep);
            setup = lcells_[ep.seq_cid]->setup_time_rf(ep.dpin, rf, ep_sl, eff_clk_slew_);
        }
        double req = eff_period_ - eff_unc_ - ep.out_delay - setup;
        new_req[rf] = req - wd_ep;
        double slack = req - (at[rf] + wd_ep);
        if (slack < best_sl) best_sl = slack;
    }
    bool req_changed = (std::abs(new_req[0] - ep.req[0]) > 1e-7 ||
                        std::abs(new_req[1] - ep.req[1]) > 1e-7);
    ep.req = new_req;
    ep.slack_ns = best_sl;
    return req_changed;
}

void IncrementalSta::eval_cell_backward_slack(CellId cid) {
    const LibertyCell* lc = lcells_[cid];
    if (!lc) return;
    const Cell& c = mod_->cells[cid];
    double worst_sl = std::numeric_limits<double>::infinity();

    for (const auto* outp : lc->output_pins()) {
        auto opit = c.ports.find(outp->name);
        if (opit == c.ports.end() || opit->second.empty() || !opit->second.bit(0).is_wire()) continue;
        SigBit ob = opit->second.bit(0);
        BitKey obk = resolve(BitKey{*ob.wire, ob.offset});
        auto rit = required_.find(obk);
        if (rit == required_.end()) continue;
        const Rf2 out_req = rit->second;
        const Rf2 out_at  = arrival_.contains(obk) ? arrival_[obk] : Rf2{0.0, 0.0};
        for (int rf = 0; rf < 2; ++rf) {
            if (out_req[rf] < 1e20) worst_sl = std::min(worst_sl, out_req[rf] - out_at[rf]);
        }
        if (!is_comb_[cid]) continue;

        double cap = load_cap_[obk];
        auto back_arc = [&](const SigBit& ib, double in_cap, TimingSense sense,
                            const TimingArc* arc, double fb) {
            if (!ib.is_wire()) return;
            BitKey ibk = resolve(BitKey{*ib.wire, ib.offset});
            const double wd_in = get_sink_wire_delay(ibk, in_cap);
            Rf2 in_sl = slew_.contains(ibk) ? slew_[ibk] : Rf2{cfg_.input_slew_ns, cfg_.input_slew_ns};
            Rf2 pin_sl = {degrade_slew(in_sl[0], wd_in), degrade_slew(in_sl[1], wd_in)};
            auto& ir = required_[ibk];
            if (!required_.contains(ibk)) ir = {1e30, 1e30};
            for (int out_rf = 0; out_rf < 2; ++out_rf) {
                if (out_req[out_rf] >= 1e20) continue;
                if (arc && ((out_rf == 0 && !arc->has_rise()) || (out_rf == 1 && !arc->has_fall()))) continue;
                for (int in_rf = 0; in_rf < 2; ++in_rf) {
                    if (!valid_in_rf(sense, out_rf, in_rf)) continue;
                    double d = wd_in + (arc ? arc->delay(out_rf, cap, pin_sl[in_rf]) : fb);
                    ir[in_rf] = std::min(ir[in_rf], out_req[out_rf] - d);
                }
            }
        };
        if (!outp->timing_arcs.empty()) {
            for (const auto& arc : outp->timing_arcs) {
                if (arc.related_pin.empty()) continue;
                auto ipit = c.ports.find(arc.related_pin);
                if (ipit == c.ports.end() || ipit->second.empty()) continue;
                const LibertyPin* ip = lc->find_pin(arc.related_pin);
                back_arc(ipit->second.bit(0), ip ? ip->capacitance : 0.0, arc.timing_sense, &arc, 0.0);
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
    if (worst_sl < std::numeric_limits<double>::infinity()) cell_slack_[cid] = worst_sl;
}

void IncrementalSta::refresh_global_summary() {
    double min_sl = std::numeric_limits<double>::infinity();
    double tns = 0.0;
    uint32_t viol = 0;
    for (const auto& ep : endpoints_) {
        if (ep.slack_ns < min_sl) min_sl = ep.slack_ns;
        if (ep.slack_ns < -1e-9) {
            tns += ep.slack_ns;
            ++viol;
        }
    }
    min_slack_ns_ = endpoints_.empty() ? eff_period_ : min_sl;
    tns_ns_ = tns;
    violating_endpoints_ = viol;
}

void IncrementalSta::update_cell_type(CellId cid, const std::string& new_type_name) {
    last_fwd_visited_ = 0;
    last_bwd_visited_ = 0;
    if (cid >= mod_->cells.size()) return;
    auto it = lib_map_.find(new_type_name);
    if (it == lib_map_.end()) return;
    const LibertyCell* old_lc = lcells_[cid];
    const LibertyCell* new_lc = it->second;
    if (old_lc == new_lc) return;
    lcells_[cid] = new_lc;

    // 1. Incrementally adjust input-net load caps and seed forward dirty priority queue.
    using QItem = std::pair<uint32_t, CellId>;
    std::priority_queue<QItem, std::vector<QItem>, std::greater<QItem>> fwd_pq;
    std::unordered_set<CellId> in_fwd_pq;
    auto push_fwd = [&](CellId c_id) {
        if (in_fwd_pq.insert(c_id).second) fwd_pq.emplace(topo_level_[c_id], c_id);
    };

    const Cell& c = mod_->cells[cid];
    if (old_lc) {
        for (const auto& pin : old_lc->pins) {
            if (pin.direction != PinDir::Input) continue;
            auto pit = c.ports.find(pin.name);
            if (pit == c.ports.end() || pit->second.empty() || !pit->second.bit(0).is_wire()) continue;
            SigBit sb = pit->second.bit(0);
            BitKey bk = resolve(BitKey{*sb.wire, sb.offset});
            const LibertyPin* np = new_lc->find_pin(pin.name);
            const double delta_c = (np ? np->capacitance : 0.0) - pin.capacitance;
            if (std::abs(delta_c) > 1e-12) {
                load_cap_[bk] = std::max(0.0, load_cap_[bk] + delta_c);
                if (auto dit = bit_driver_.find(bk); dit != bit_driver_.end()) {
                    push_fwd(dit->second);
                }
            }
        }
    }
    push_fwd(cid);

    // 2. Dirty-cone forward AT/slew propagation in topological rank order.
    std::unordered_set<BitKey, BitKeyHash> dirty_bits;
    std::unordered_set<CellId> dirty_cone_cells;
    while (!fwd_pq.empty()) {
        CellId u = fwd_pq.top().second;
        fwd_pq.pop();
        in_fwd_pq.erase(u);
        ++last_fwd_visited_;
        dirty_cone_cells.insert(u);

        std::vector<BitKey> changed;
        bool chg = is_comb_[u] ? eval_comb_cell_forward(u, changed)
                               : eval_seq_cell_forward(u, changed);
        if (!chg && u != cid) continue;
        for (const auto& obk : changed) {
            dirty_bits.insert(obk);
            if (auto sit = bit_sinks_.find(obk); sit != bit_sinks_.end()) {
                for (CellId sink_c : sit->second) push_fwd(sink_c);
            }
        }
    }

    // 3. Refresh endpoints touched by dirty_bits (or owned by `cid` if sequential).
    std::unordered_set<size_t> touched_eps;
    for (const auto& bk : dirty_bits) {
        if (auto eit = bit_to_endpoints_.find(bk); eit != bit_to_endpoints_.end()) {
            for (size_t idx : eit->second) touched_eps.insert(idx);
        }
    }
    if (!is_comb_[cid]) {
        for (size_t ei = 0; ei < endpoints_.size(); ++ei) {
            if (endpoints_[ei].seq_cid == cid) touched_eps.insert(ei);
        }
    }

    std::unordered_set<BitKey, BitKeyHash> dirty_req_bits;
    for (size_t ei : touched_eps) {
        eval_endpoint(ei);
        dirty_req_bits.insert(endpoints_[ei].bit);
    }

    // Recompute exact required time on dirty endpoint bits and propagate backward across fanin cone.
    std::priority_queue<QItem> bwd_pq; // max-heap by topo_level_
    std::unordered_set<CellId> in_bwd_pq;
    auto push_bwd = [&](CellId c_id) {
        if (in_bwd_pq.insert(c_id).second) bwd_pq.emplace(topo_level_[c_id], c_id);
    };
    for (const auto& bk : dirty_req_bits) {
        Rf2 r = {1e30, 1e30};
        if (auto eit = bit_to_endpoints_.find(bk); eit != bit_to_endpoints_.end()) {
            for (size_t idx : eit->second) {
                for (int rf = 0; rf < 2; ++rf) r[rf] = std::min(r[rf], endpoints_[idx].req[rf]);
            }
        }
        required_[bk] = r;
        if (auto dit = bit_driver_.find(bk); dit != bit_driver_.end()) push_bwd(dit->second);
    }
    for (CellId dc : dirty_cone_cells) push_bwd(dc);

    while (!bwd_pq.empty()) {
        CellId u = bwd_pq.top().second;
        bwd_pq.pop();
        in_bwd_pq.erase(u);
        ++last_bwd_visited_;
        const LibertyCell* lc = lcells_[u];
        if (!lc) continue;
        const Cell& cu = mod_->cells[u];
        double worst_sl = std::numeric_limits<double>::infinity();
        for (const auto* outp : lc->output_pins()) {
            auto opit = cu.ports.find(outp->name);
            if (opit == cu.ports.end() || opit->second.empty() || !opit->second.bit(0).is_wire()) continue;
            SigBit ob = opit->second.bit(0);
            BitKey obk = resolve(BitKey{*ob.wire, ob.offset});
            // Recompute output bit required time from all its fanout sinks + attached endpoints.
            Rf2 out_req = {1e30, 1e30};
            if (auto eit = bit_to_endpoints_.find(obk); eit != bit_to_endpoints_.end()) {
                for (size_t idx : eit->second) {
                    for (int rf = 0; rf < 2; ++rf) out_req[rf] = std::min(out_req[rf], endpoints_[idx].req[rf]);
                }
            }
            if (auto sit = bit_sinks_.find(obk); sit != bit_sinks_.end()) {
                for (CellId sc : sit->second) {
                    const LibertyCell* slc = lcells_[sc];
                    if (!slc) continue;
                    const Cell& scell = mod_->cells[sc];
                    for (const auto* sop : slc->output_pins()) {
                        auto sopit = scell.ports.find(sop->name);
                        if (sopit == scell.ports.end() || sopit->second.empty() || !sopit->second.bit(0).is_wire()) continue;
                        SigBit sob = sopit->second.bit(0);
                        BitKey sobk = resolve(BitKey{*sob.wire, sob.offset});
                        auto srit = required_.find(sobk);
                        if (srit == required_.end()) continue;
                        const double scap = load_cap_[sobk];
                        for (const auto& arc : sop->timing_arcs) {
                            if (arc.related_pin.empty()) continue;
                            auto sipit = scell.ports.find(arc.related_pin);
                            if (sipit == scell.ports.end() || sipit->second.empty() || !sipit->second.bit(0).is_wire()) continue;
                            SigBit sib = sipit->second.bit(0);
                            if (!(resolve(BitKey{*sib.wire, sib.offset}) == obk)) continue;
                            const LibertyPin* sip = slc->find_pin(arc.related_pin);
                            const double wd_in = get_sink_wire_delay(obk, sip ? sip->capacitance : 0.0);
                            Rf2 isl = slew_.contains(obk) ? slew_[obk] : Rf2{cfg_.input_slew_ns, cfg_.input_slew_ns};
                            Rf2 psl = {degrade_slew(isl[0], wd_in), degrade_slew(isl[1], wd_in)};
                            for (int orf = 0; orf < 2; ++orf) {
                                if (srit->second[orf] >= 1e20) continue;
                                if ((orf == 0 && !arc.has_rise()) || (orf == 1 && !arc.has_fall())) continue;
                                for (int irf = 0; irf < 2; ++irf) {
                                    if (!valid_in_rf(arc.timing_sense, orf, irf)) continue;
                                    double d = wd_in + arc.delay(orf, scap, psl[irf]);
                                    out_req[irf] = std::min(out_req[irf], srit->second[orf] - d);
                                }
                            }
                        }
                    }
                }
            }
            Rf2 prev_req = required_.contains(obk) ? required_[obk] : Rf2{1e30, 1e30};
            bool req_diff = (std::abs(out_req[0] - prev_req[0]) > 1e-7 ||
                             std::abs(out_req[1] - prev_req[1]) > 1e-7);
            required_[obk] = out_req;
            const Rf2 out_at = arrival_.contains(obk) ? arrival_[obk] : Rf2{0.0, 0.0};
            for (int rf = 0; rf < 2; ++rf) {
                if (out_req[rf] < 1e20) worst_sl = std::min(worst_sl, out_req[rf] - out_at[rf]);
            }
            if (req_diff && is_comb_[u]) {
                for (const auto& pin : lc->pins) {
                    if (pin.direction != PinDir::Input) continue;
                    auto pit = cu.ports.find(pin.name);
                    if (pit == cu.ports.end() || pit->second.empty() || !pit->second.bit(0).is_wire()) continue;
                    SigBit ib = pit->second.bit(0);
                    BitKey ibk = resolve(BitKey{*ib.wire, ib.offset});
                    if (auto dit = bit_driver_.find(ibk); dit != bit_driver_.end()) push_bwd(dit->second);
                }
            }
        }
        if (worst_sl < std::numeric_limits<double>::infinity()) cell_slack_[u] = worst_sl;
    }

    refresh_global_summary();
}

double IncrementalSta::cell_slack(CellId cid) const {
    return cid < cell_slack_.size() ? cell_slack_[cid] : std::numeric_limits<double>::infinity();
}

double IncrementalSta::cell_arrival(CellId cid) const {
    return cid < cell_arrival_.size() ? cell_arrival_[cid] : 0.0;
}

} // namespace neo::sta
