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

#include "neo/passes/timing_opt.hpp"
#include "neo/aig/aig.hpp"
#include "neo/passes/hfn_buffer.hpp"
#include "neo/sta/incremental_sta.hpp"
#include "neo/tech/abc_bridge.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <queue>
#include <unordered_map>
#include <unordered_set>

namespace neo::passes {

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

double cell_avg_in_cap(const LibertyCell& lc) {
    double sum = 0.0;
    uint32_t cnt = 0;
    for (const auto& p : lc.pins) {
        if (p.direction == PinDir::Input && !p.is_clock) {
            sum += p.capacitance;
            ++cnt;
        }
    }
    return cnt > 0 ? (sum / static_cast<double>(cnt)) : 0.002;
}

double est_cell_delay(const LibertyCell& lc, double load_pf, double in_slew_ns) {
    if (lc.is_sequential) {
        return lc.clk_to_q_delay(load_pf, in_slew_ns);
    }
    double worst = 0.0;
    for (const auto* outp : lc.output_pins()) {
        for (const auto& p : lc.pins) {
            if (p.direction == PinDir::Input && !p.is_clock) {
                worst = std::max(worst, lc.max_arc_delay(p.name, outp->name, load_pf, in_slew_ns));
            }
        }
    }
    return worst > 0.0 ? worst : lc.typical_delay(load_pf);
}

double est_cell_slew(const LibertyCell& lc, double load_pf, double in_slew_ns) {
    if (lc.is_sequential) {
        return lc.clk_to_q_slew(load_pf, in_slew_ns);
    }
    double worst = 0.0;
    for (const auto* outp : lc.output_pins()) {
        for (const auto& p : lc.pins) {
            if (p.direction == PinDir::Input && !p.is_clock) {
                worst = std::max(worst, lc.max_arc_slew(p.name, outp->name, load_pf, in_slew_ns));
            }
        }
    }
    return worst;
}

double cell_pin_or_avg_cap(const LibertyCell& lc, const std::string& pin_name) {
    if (!pin_name.empty()) {
        if (const LibertyPin* p = lc.find_pin(pin_name); p && p->capacitance > 0.0) {
            return p->capacitance;
        }
    }
    return cell_avg_in_cap(lc);
}

double est_cell_delay_pin(const LibertyCell& lc, const std::string& pin_name,
                          double load_pf, double in_slew_ns) {
    if (lc.is_sequential) {
        return lc.clk_to_q_delay(load_pf, in_slew_ns);
    }
    if (!pin_name.empty()) {
        double worst = 0.0;
        for (const auto* outp : lc.output_pins()) {
            worst = std::max(worst, lc.max_arc_delay(pin_name, outp->name, load_pf, in_slew_ns));
        }
        if (worst > 0.0) return worst;
    }
    return est_cell_delay(lc, load_pf, in_slew_ns);
}

double est_cell_slew_pin(const LibertyCell& lc, const std::string& pin_name,
                         double load_pf, double in_slew_ns) {
    if (lc.is_sequential) {
        return lc.clk_to_q_slew(load_pf, in_slew_ns);
    }
    if (!pin_name.empty()) {
        double worst = 0.0;
        for (const auto* outp : lc.output_pins()) {
            worst = std::max(worst, lc.max_arc_slew(pin_name, outp->name, load_pf, in_slew_ns));
        }
        if (worst > 0.0) return worst;
    }
    return est_cell_slew(lc, load_pf, in_slew_ns);
}

/// First-order NLDM effective output resistance `d(D + slew_w * S) / d(C_load)` (ns/pF)
/// of a predecessor cell at its current operating point `(load_pf, in_slew_ns)`.
double est_driver_r_eff(const LibertyCell& lc, const std::string& crit_pin,
                        double load_pf, double in_slew_ns, double slew_w) {
    // 4 fF finite-difference step spans a typical single-gate drive step without crossing
    // far outside the active NLDM lookup interval; floor at 0.25 ns/pF for ultra-large drives.
    constexpr double kRdrvDeltaCapPf = 0.004;
    constexpr double kRdrvMinNsPerPf = 0.25;
    const double d0 = est_cell_delay_pin(lc, crit_pin, load_pf, in_slew_ns);
    const double d1 = est_cell_delay_pin(lc, crit_pin, load_pf + kRdrvDeltaCapPf, in_slew_ns);
    const double s0 = est_cell_slew_pin(lc, crit_pin, load_pf, in_slew_ns);
    const double s1 = est_cell_slew_pin(lc, crit_pin, load_pf + kRdrvDeltaCapPf, in_slew_ns);
    return std::max(kRdrvMinNsPerPf, ((d1 - d0) + slew_w * (s1 - s0)) / kRdrvDeltaCapPf);
}

aig::AigLit build_boolexpr_aig(aig::Aig& g,
                               const BoolExpr& expr,
                               const std::unordered_map<std::string, aig::AigLit>& env) {
    switch (expr.kind) {
        case BoolExpr::Kind::Const0: return aig::kConst0;
        case BoolExpr::Kind::Const1: return aig::kConst1;
        case BoolExpr::Kind::Var: {
            auto it = env.find(expr.var);
            return (it != env.end()) ? it->second : aig::kConst0;
        }
        case BoolExpr::Kind::Not:
            return g.make_not(build_boolexpr_aig(g, *expr.left, env));
        case BoolExpr::Kind::And:
            return g.make_and(build_boolexpr_aig(g, *expr.left, env),
                              build_boolexpr_aig(g, *expr.right, env));
        case BoolExpr::Kind::Or:
            return g.make_or(build_boolexpr_aig(g, *expr.left, env),
                             build_boolexpr_aig(g, *expr.right, env));
        case BoolExpr::Kind::Xor:
            return g.make_xor(build_boolexpr_aig(g, *expr.left, env),
                              build_boolexpr_aig(g, *expr.right, env));
    }
    return aig::kConst0;
}

bool is_better_timing(const sta::StaReport& cand, const sta::StaReport& cur) {
    if (cand.has_weighted_groups || cur.has_weighted_groups) {
        if (cand.weighted_wns_ns > cur.weighted_wns_ns + 1e-6) return true;
        if (cand.weighted_wns_ns >= cur.weighted_wns_ns - 1e-6 &&
            cand.weighted_tns_ns > cur.weighted_tns_ns + 1e-4) {
            return true;
        }
        if (std::abs(cand.weighted_wns_ns - cur.weighted_wns_ns) <= 1e-6 &&
            std::abs(cand.weighted_tns_ns - cur.weighted_tns_ns) <= 1e-4) {
            return cand.min_slack_ns > cur.min_slack_ns + 1e-6;
        }
        return false;
    }
    if (cand.min_slack_ns > cur.min_slack_ns + 1e-6) return true;
    if (cand.min_slack_ns >= cur.min_slack_ns - 1e-6 && cand.tns_ns > cur.tns_ns + 1e-4) {
        return true;
    }
    return false;
}

/// Compute functionally symmetric input pin groups of a combinational LibertyCell (k <= 5).
std::vector<std::vector<std::string>> compute_sym_groups(const LibertyCell& lc) {
    std::vector<std::vector<std::string>> groups;
    if (lc.is_sequential) return groups;
    auto ins  = lc.comb_input_names();
    auto outs = lc.output_pins();
    if (ins.size() < 2 || ins.size() > 5 || outs.empty()) return groups;

    std::vector<uint32_t> base_tts;
    for (const auto* op : outs) {
        if (!op->function.has_value()) return groups;
        base_tts.push_back(op->function->truth_table_5(ins));
    }

    const size_t k = ins.size();
    std::vector<size_t> parent(k);
    std::iota(parent.begin(), parent.end(), 0);
    auto find_root = [&](size_t x) {
        while (parent[x] != x) x = parent[x];
        return x;
    };

    for (size_t i = 0; i < k; ++i) {
        for (size_t j = i + 1; j < k; ++j) {
            auto swapped = ins;
            std::swap(swapped[i], swapped[j]);
            bool sym = true;
            for (size_t o = 0; o < outs.size(); ++o) {
                if (outs[o]->function->truth_table_5(swapped) != base_tts[o]) {
                    sym = false;
                    break;
                }
            }
            if (sym) {
                size_t ri = find_root(i), rj = find_root(j);
                if (ri != rj) parent[rj] = ri;
            }
        }
    }

    std::unordered_map<size_t, std::vector<std::string>> by_root;
    for (size_t i = 0; i < k; ++i) by_root[find_root(i)].push_back(ins[i]);
    for (auto& [_, grp] : by_root) {
        if (grp.size() >= 2) groups.push_back(std::move(grp));
    }
    return groups;
}

/// Arrival-aware symmetric pin swapping (zero area cost, 100% formally equivalent):
/// assigns latest-arriving signals to the fastest functionally symmetric input pins
/// (e.g. CI on FA1, fast inner pins on ND4/NR4/AOI21/OAI21).
uint32_t run_pin_swapping(Module& mod,
                          const LibertyLibrary& lib,
                          const sta::StaReport& rep,
                          const sta::StaConfig& sta_cfg,
                          std::unordered_map<std::string, std::vector<std::vector<std::string>>>& sym_cache) {
    // Map each wire bit -> arrival time (from driver cell or primary input delay).
    std::unordered_map<BitKey, double, BitKeyHash> bit_arr;
    const sta::TimingConstraints* sdc = sta_cfg.constraints ? &(*sta_cfg.constraints) : nullptr;
    for (const auto& w : mod.wires) {
        if (w.port_dir == PortDir::Input || w.port_dir == PortDir::InOut) {
            double d = sdc ? sdc->input_delay_max(w.name, sta_cfg.input_delay_ns)
                           : sta_cfg.input_delay_ns;
            for (uint32_t b = 0; b < w.width; ++b) bit_arr[BitKey{w.id, b}] = d;
        }
    }
    for (size_t i = 0; i < mod.cells.size(); ++i) {
        const Cell& c = mod.cells[i];
        if (c.kind != CellKind::TargetCell) continue;
        const LibertyCell* lc = lib.find_cell(c.type_name);
        if (!lc) continue;
        for (const auto* op : lc->output_pins()) {
            auto pit = c.ports.find(op->name);
            if (pit == c.ports.end() || pit->second.empty()) continue;
            SigBit sb = pit->second.bit(0);
            if (sb.is_wire()) bit_arr[BitKey{*sb.wire, sb.offset}] = rep.cell_arrival[i];
        }
    }

    uint32_t swaps = 0;
    for (size_t cid = 0; cid < mod.cells.size(); ++cid) {
        auto& c = mod.cells[cid];
        if (c.kind != CellKind::TargetCell) continue;
        const LibertyCell* lc = lib.find_cell(c.type_name);
        if (!lc || lc->is_sequential || lc->is_clock_gate) continue;

        auto sc_it = sym_cache.find(lc->name);
        if (sc_it == sym_cache.end()) {
            sc_it = sym_cache.emplace(lc->name, compute_sym_groups(*lc)).first;
        }
        if (sc_it->second.empty()) continue;

        const double load_pf = std::max(0.0005, rep.cell_load[cid]);
        const double in_sl   = std::max(0.015, rep.cell_in_slew[cid]);
        auto outs = lc->output_pins();

        for (const auto& grp : sc_it->second) {
            struct PinSlot {
                std::string name;
                double delay = 0.0;
            };
            struct SigSlot {
                SigSpec sig;
                double arr = 0.0;
            };
            std::vector<PinSlot> pins;
            std::vector<SigSlot> sigs;
            pins.reserve(grp.size());
            sigs.reserve(grp.size());

            double cur_worst = 0.0;
            bool ok = true;
            for (const auto& pname : grp) {
                auto pit = c.ports.find(pname);
                if (pit == c.ports.end() || pit->second.empty()) { ok = false; break; }
                double pdel = 0.0;
                for (const auto* op : outs) {
                    pdel = std::max(pdel, lc->max_arc_delay(pname, op->name, load_pf, in_sl));
                }
                double arr = 0.0;
                SigBit sb = pit->second.bit(0);
                if (sb.is_wire()) {
                    if (auto ait = bit_arr.find(BitKey{*sb.wire, sb.offset}); ait != bit_arr.end()) {
                        arr = ait->second;
                    }
                }
                cur_worst = std::max(cur_worst, arr + pdel);
                pins.push_back({pname, pdel});
                sigs.push_back({pit->second, arr});
            }
            if (!ok) continue;

            // Assign latest-arriving signal to fastest pin.
            std::sort(pins.begin(), pins.end(),
                      [](const PinSlot& a, const PinSlot& b) { return a.delay < b.delay; });
            std::sort(sigs.begin(), sigs.end(),
                      [](const SigSlot& a, const SigSlot& b) { return a.arr > b.arr; });

            double new_worst = 0.0;
            for (size_t k = 0; k < pins.size(); ++k) {
                new_worst = std::max(new_worst, sigs[k].arr + pins[k].delay);
            }
            if (new_worst + 2e-4 < cur_worst) {
                for (size_t k = 0; k < pins.size(); ++k) {
                    c.ports[pins[k].name] = sigs[k].sig;
                }
                ++swaps;
            }
        }
    }
    return swaps;
}

} // namespace

PassResult TimingOptPass::run(ir::Design& design) {
    PassResult res;
    last_stats_ = {};

    std::unordered_map<std::string, std::vector<std::vector<std::string>>> sym_cache;

    for (auto& mod : design.modules) {
        auto cur_rep = sta::analyze(mod, lib_, cfg_.sta_cfg);
        if (!cur_rep.ok) {
            res.ok = false;
            res.errors = cur_rep.errors;
            return res;
        }

        last_stats_.arrival_before_ns = cur_rep.worst_arrival_ns;
        last_stats_.slack_before_ns   = cur_rep.min_slack_ns;
        last_stats_.area_before       = cur_rep.total_area;

        // Lazily compute functional equivalence (drive-strength + multi-Vt) families.
        std::unordered_map<std::string, std::vector<const LibertyCell*>> families;
        auto get_family = [&](const std::string& type_name) -> const std::vector<const LibertyCell*>& {
            auto it = families.find(type_name);
            if (it != families.end()) return it->second;
            std::vector<const LibertyCell*> fam;
            if (const auto* lc = lib_.find_cell(type_name)) {
                fam = lib_.equivalent_cells(*lc);
            }
            auto [ins_it, _] = families.emplace(type_name, std::move(fam));
            const auto& stored = ins_it->second;
            for (const auto* member : stored) {
                if (!families.contains(member->name)) {
                    families.emplace(member->name, stored);
                }
            }
            return families[type_name];
        };

        auto rebuild_cell_name_map = [&]() {
            std::unordered_map<std::string, size_t> m;
            m.reserve(mod.cells.size());
            for (size_t i = 0; i < mod.cells.size(); ++i) m[mod.cells[i].name] = i;
            return m;
        };

        // Phase 0.5: Arrival-aware symmetric pin swapping (zero area cost).
        if (uint32_t ps = run_pin_swapping(mod, lib_, cur_rep, cfg_.sta_cfg, sym_cache); ps > 0) {
            last_stats_.pin_swaps += ps;
            cur_rep = sta::analyze(mod, lib_, cfg_.sta_cfg);
            res.changed = true;
        }

        // Helper: DC-style DRC max_transition & max_capacitance driver sizing (resize driver
        // BEFORE inserting any buffers — upsizing D0->D1/D2/D4 fixes >80% of DRC violations!).
        auto run_drc_slew_sizing_on = [&](Module& m, sta::StaReport& rep, bool record_stats) {
            if (!cfg_.enable_slew_buffering) return;
            for (int pass = 0; pass < 2; ++pass) {
                uint32_t fixed = 0;
                for (size_t cid = 0; cid < m.cells.size(); ++cid) {
                    auto& c = m.cells[cid];
                    if (c.kind != CellKind::TargetCell) continue;
                    const auto* cur_lc = lib_.find_cell(c.type_name);
                    if (!cur_lc || cur_lc->is_clock_gate || cur_lc->is_macro) continue;

                    const double load_pf     = std::max(0.0005, rep.cell_load[cid]);
                    const double cur_max_cap = cur_lc->max_output_capacitance();
                    const bool slew_viol =
                        (cfg_.max_transition_ns > 0.0 && rep.cell_slew[cid] > cfg_.max_transition_ns);
                    const bool cap_viol = (cur_max_cap > 0.0 && load_pf > cur_max_cap);
                    if (!slew_viol && !cap_viol) continue;

                    const auto& fam = get_family(c.type_name);
                    if (fam.size() <= 1) continue;

                    const double in_slew_ns = std::max(0.015, rep.cell_in_slew[cid]);
                    const bool is_tight     = (rep.cell_slack[cid] < 0.25);
                    // Allow buffers/inverters and tight-slack drivers to upsize up to X8/X16
                    // (4.5x + 2.0 area headroom) so DRC cap/slew violations resolve in one gate
                    // instead of triggering multi-stage serial `BUF_X2 -> BUF_X2 -> BUF_X2` trees!
                    const bool is_buf_or_inv =
                        (!cur_lc->is_sequential && cur_lc->comb_input_names().size() == 1);
                    const double max_area_add =
                        (is_tight || is_buf_or_inv)
                            ? (cur_lc->area * 4.5 + 2.0)
                            : (cur_lc->area * 1.5 + 0.90);

                    const LibertyCell* best_cand = nullptr;
                    double best_area = std::numeric_limits<double>::infinity();
                    double best_slew = std::numeric_limits<double>::infinity();
                    for (const auto* cand : fam) {
                        if (cand == cur_lc) continue;
                        if (cand->area > cur_lc->area + max_area_add) continue;
                        const double cand_max_cap = cand->max_output_capacitance();
                        if (cand_max_cap > 0.0 && load_pf > cand_max_cap) continue;
                        const double cand_slew = est_cell_slew(*cand, load_pf, in_slew_ns);
                        if (cfg_.max_transition_ns > 0.0 && cand_slew > cfg_.max_transition_ns) continue;
                        if (!best_cand || cand->area + 1e-6 < best_area ||
                            (std::abs(cand->area - best_area) <= 1e-6 && cand_slew < best_slew)) {
                            best_cand = cand;
                            best_area = cand->area;
                            best_slew = cand_slew;
                        }
                    }
                    if (best_cand) {
                        c.type_name = best_cand->name;
                        ++fixed;
                    }
                }
                if (fixed == 0) break;
                rep = sta::analyze(m, lib_, cfg_.sta_cfg);
                if (record_stats) {
                    last_stats_.upsized_cells += fixed;
                    res.changed = true;
                }
            }
        };
        auto run_drc_slew_sizing = [&]() { run_drc_slew_sizing_on(mod, cur_rep, true); };

        // Exhaustive single-cell sizing is only fast on tiny modules (<= 150 cells); medium
        // modules (151..500 cells) on 2,000-cell multi-Vt libraries use the fast batch flow.
        constexpr size_t kTinyModuleSizingMaxCells = 150u;
        if (mod.cells.size() <= kTinyModuleSizingMaxCells) {
            // Small module: exact single-cell greedy WNS+TNS upsizing / Vt-swapping.
            auto run_small_sizing = [&](uint32_t max_iters) {
                for (uint32_t iter = 0; iter < max_iters; ++iter) {
                    if (!cfg_.minimize_delay && cur_rep.min_slack_ns >= -1e-9) break;

                    int best_cid = -1;
                    std::string best_type;
                    sta::StaReport best_rep = cur_rep;

                    const double slack_thresh = cur_rep.min_slack_ns + 0.015;
                    for (size_t cid = 0; cid < mod.cells.size(); ++cid) {
                        if (cur_rep.cell_slack[cid] > slack_thresh) continue;
                        auto& c = mod.cells[cid];
                        if (c.kind != CellKind::TargetCell) continue;
                        const auto& fam = get_family(c.type_name);
                        if (fam.size() <= 1) continue;

                        size_t cur_idx = 0;
                        for (size_t k = 0; k < fam.size(); ++k) {
                            if (fam[k]->name == c.type_name) { cur_idx = k; break; }
                        }
                        std::string orig_type = c.type_name;
                        size_t max_try = std::min(fam.size(), cur_idx + 4);
                        for (size_t next_idx = cur_idx + 1; next_idx < max_try; ++next_idx) {
                            c.type_name = fam[next_idx]->name;
                            auto trial = sta::analyze(mod, lib_, cfg_.sta_cfg);
                            if (trial.ok && is_better_timing(trial, best_rep)) {
                                best_rep  = std::move(trial);
                                best_cid  = static_cast<int>(cid);
                                best_type = fam[next_idx]->name;
                            }
                        }
                        c.type_name = orig_type;
                    }

                    if (best_cid < 0) break;
                    mod.cells[best_cid].type_name = best_type;
                    cur_rep = std::move(best_rep);
                    ++last_stats_.upsized_cells;
                    res.changed = true;
                }
            };

            run_small_sizing(cfg_.max_iterations);
            run_drc_slew_sizing();

            // Post-sizing slew & capacitive-load buffering for small modules too.
            if (cfg_.enable_slew_buffering) {
                HfnBufferConfig scfg;
                scfg.slew_driven       = true;
                scfg.broadcast_only    = false;
                scfg.max_fanout        = 24;
                scfg.hard_max_fanout   = 256;
                scfg.max_transition_ns = cfg_.max_transition_ns;
                scfg.crit_load_pf      = 0.030;
                HfnBufferPass slew_hfn(lib_, scfg);
                if (slew_hfn.run_on_module(mod, &cur_rep, res)) {
                    last_stats_.slew_buffers_inserted += slew_hfn.last_stats().buffers_inserted;
                    cur_rep = sta::analyze(mod, lib_, cfg_.sta_cfg);
                    res.changed = true;
                    run_small_sizing(cfg_.max_iterations);
                }
            }
        } else {
            // Large module (>500 cells):
            // Helper: fast batch WNS+TNS multi-Vt & drive-strength sizing pass.
            // Uses exact NLDM critical-pin delay + output-slew sensitivity + actual predecessor
            // driver output resistance `R_drv` (ns/pF) so weak drivers upsize cleanly while
            // pin-skewed monster cells (e.g. OPTREPBD12 with 13 fF on non-favored pins) are
            // rejected or downsized when they would crush their predecessor.
            constexpr double kSizingSlewWeight   = 0.25; // CMOS alpha-power d(D_next)/d(S_out)
            constexpr double kSizingCritPinFrac  = 0.85; // weight on critical pin cap vs avg pin cap
            constexpr double kPiDriverRdrvNsPf   = 0.50; // low-impedance primary-input driver R_eff
            auto run_batch_sizing_on = [&](Module& m, sta::StaReport& rep,
                                           uint32_t max_passes, bool record_stats) {
                for (uint32_t pass = 0; pass < max_passes; ++pass) {
                    // Target +20 ps slack margin in batch sizing so minor Neo-vs-PrimeTime STA
                    // rounding (~15-20 ps) still closes cleanly at >= 0.00 ns in signoff.
                    constexpr double kBatchMarginNs = 0.020;
                    if (!cfg_.minimize_delay && rep.min_slack_ns >= kBatchMarginNs) break;

                    std::vector<std::pair<size_t, std::string>> prev_types;
                    prev_types.reserve(1024);

                    // Cache exact NLDM predecessor output resistance per driver cell for this pass.
                    std::unordered_map<uint32_t, double> pred_rdrv_cache;
                    auto get_pred_rdrv = [&](size_t cid) -> double {
                        if (cid >= rep.cell_crit_pred.size()) return kPiDriverRdrvNsPf;
                        const uint32_t pcid = rep.cell_crit_pred[cid];
                        if (pcid >= m.cells.size()) return kPiDriverRdrvNsPf;
                        auto it = pred_rdrv_cache.find(pcid);
                        if (it != pred_rdrv_cache.end()) return it->second;
                        const LibertyCell* plc = lib_.find_cell(m.cells[pcid].type_name);
                        double r = kPiDriverRdrvNsPf;
                        if (plc) {
                            const double pload = std::max(0.0005, rep.cell_load[pcid]);
                            const double pinsl = std::max(0.015, rep.cell_in_slew[pcid]);
                            const std::string& ppin = (pcid < rep.cell_crit_pin.size())
                                                          ? rep.cell_crit_pin[pcid]
                                                          : std::string{};
                            r = est_driver_r_eff(*plc, ppin, pload, pinsl, kSizingSlewWeight);
                        }
                        pred_rdrv_cache.emplace(pcid, r);
                        return r;
                    };

                    constexpr double kCritWindowNs          = 0.14;
                    constexpr double kVeryCritWindowNs      = 0.08;
                    // Simultaneous batch updates can upsize multiple critical fanout siblings of
                    // the same predecessor in one pass; clamp predecessor `R_drv` to [2.2, 3.5]
                    // (very-crit) / [4.5, 5.5] (normal) ns/pF so 28nm D8 drives don't overshoot
                    // while higher-impedance 45nm/65nm X1 drives (R_drv ~ 6-10 ns/pF) are never
                    // over-penalized on top of balanced-tree wire resistance (`in_rwire`).
                    constexpr double kBatchSlewWeight       = 0.12;
                    constexpr double kVeryCritPredScale     = 1.35;
                    constexpr double kNormalPredScale       = 1.75;
                    constexpr double kVeryCritRdrvFloor     = 2.2;
                    constexpr double kVeryCritRdrvCeil      = 3.5;
                    constexpr double kNormalRdrvFloor       = 4.5;
                    constexpr double kNormalRdrvCeil        = 5.5;
                    // Area penalty per +100% cell area growth: 3.5 ps on top-critical cells allows
                    // impactful D1->D2/D4 upsizes (>= 6-15 ps gain) while blocking low-ROI D4->D6/D8
                    // upsizes; 9.0 ps on non-top-critical cones curbs off-WNS drive bloat.
                    constexpr double kVeryCritAreaPenNs     = 0.0035;
                    constexpr double kNearCritAreaPenNs     = 0.0090;
                    // Absolute batch-sizing ceiling relative to family min-area prevents multi-pass
                    // geometric compounding (2.2^k -> D8/D12) on combinational logic gates; Phase 1C
                    // critical-path polish can still promote individual true bottlenecks if verified.
                    constexpr double kMaxVeryCritFamMult    = 4.5;
                    constexpr double kMaxNormalFamMult      = 2.5;
                    // Only treat non-near-critical cells as weak when genuinely high-delay/slew.
                    constexpr double kWeakCombDelayNs       = 0.110;
                    constexpr double kWeakCombSlewNs        = 0.120;
                    const double crit_thresh = rep.min_slack_ns + kCritWindowNs;
                    const double very_crit   = rep.min_slack_ns + kVeryCritWindowNs;
                    for (size_t cid = 0; cid < m.cells.size(); ++cid) {
                        const double sl = rep.cell_slack[cid];
                        if (sl >= kBatchMarginNs) continue;

                        auto& c = m.cells[cid];
                        if (c.kind != CellKind::TargetCell) continue;
                        const auto* cur_lc = lib_.find_cell(c.type_name);
                        if (!cur_lc || cur_lc->is_clock_gate) continue;
                        const auto& fam = get_family(c.type_name);
                        if (fam.size() <= 1) continue;

                        double min_fam_area = std::numeric_limits<double>::infinity();
                        for (const auto* f : fam) min_fam_area = std::min(min_fam_area, f->area);
                        const bool is_buf_or_inv =
                            (!cur_lc->is_sequential && cur_lc->comb_input_names().size() == 1u);

                        const std::string& crit_pin =
                            (!cur_lc->is_sequential && cid < rep.cell_crit_pin.size())
                                ? rep.cell_crit_pin[cid]
                                : std::string{};
                        const double load_pf    = std::max(0.0005, rep.cell_load[cid]);
                        const double in_slew_ns = std::max(0.015, rep.cell_in_slew[cid]);
                        const double cur_delay  = est_cell_delay_pin(*cur_lc, crit_pin, load_pf, in_slew_ns);
                        const double cur_slew   = est_cell_slew_pin(*cur_lc, crit_pin, load_pf, in_slew_ns);
                        const double cur_eff    = cur_delay + kBatchSlewWeight * cur_slew;
                        const double cur_cin    = kSizingCritPinFrac * cell_pin_or_avg_cap(*cur_lc, crit_pin) +
                                                  (1.0 - kSizingCritPinFrac) * cell_avg_in_cap(*cur_lc);
                        const double in_rwire   = (cid < rep.cell_in_rwire.size())
                                                      ? rep.cell_in_rwire[cid]
                                                      : 0.0;

                        const bool is_very_crit = (sl <= very_crit);
                        const bool is_near_crit = (sl <= crit_thresh);
                        const bool is_slow_or_weak =
                            cur_lc->is_sequential
                                ? ((rep.cell_slew[cid] > 0.085) || (load_pf > 0.010))
                                : ((cur_delay > kWeakCombDelayNs) || (rep.cell_slew[cid] > kWeakCombSlewNs));
                        const double max_area_mult = is_very_crit ? 2.2 : 1.6;
                        const double max_fam_area  =
                            is_buf_or_inv
                                ? std::numeric_limits<double>::infinity()
                                : (min_fam_area * (is_very_crit ? kMaxVeryCritFamMult : kMaxNormalFamMult) + 0.25);

                        const double pred_rdrv =
                            cur_lc->is_sequential ? 0.0 : get_pred_rdrv(cid);
                        const double eff_rdrv =
                            cur_lc->is_sequential
                                ? 0.0
                                : (is_very_crit
                                       ? std::clamp(pred_rdrv * kVeryCritPredScale,
                                                    kVeryCritRdrvFloor, kVeryCritRdrvCeil)
                                       : std::clamp(pred_rdrv * kNormalPredScale,
                                                    kNormalRdrvFloor, kNormalRdrvCeil));
                        // Apply RC resistive-shielding damping (`1 / (1 + 0.4 * in_rwire)`) to
                        // predecessor `eff_rdrv`: negligible when `in_rwire` is small (<= 0.5 ns/pF,
                        // e.g. 28nm), and prevents double-counting driver resistance on top of
                        // wire-dominated balanced-tree nets (in_rwire ~ 5-15 ns/pF, e.g. 45nm).
                        constexpr double kWireShieldSlope = 0.40;
                        const double shield_factor = 1.0 / (1.0 + kWireShieldSlope * in_rwire);
                        const double cap_weight = in_rwire + eff_rdrv * shield_factor;
                        const double area_pen_w = is_very_crit ? kVeryCritAreaPenNs : kNearCritAreaPenNs;

                        const LibertyCell* best_cand = nullptr;
                        double best_score = cur_eff;

                        for (const auto* cand : fam) {
                            if (cand == cur_lc) continue;
                            const bool is_same_or_smaller = (cand->area <= cur_lc->area * 1.05);
                            if (!is_same_or_smaller) {
                                if (!is_near_crit && !is_slow_or_weak) continue;
                                if (cand->area > cur_lc->area * max_area_mult + 0.30) continue;
                                if (cand->area > max_fam_area) continue;
                            }
                            const double cand_delay = est_cell_delay_pin(*cand, crit_pin, load_pf, in_slew_ns);
                            const double cand_slew  = est_cell_slew_pin(*cand, crit_pin, load_pf, in_slew_ns);
                            const double cand_eff   = cand_delay + kBatchSlewWeight * cand_slew;
                            if (!is_same_or_smaller && cand_eff >= cur_eff - 0.0015) continue;
                            const double cand_cin   = kSizingCritPinFrac * cell_pin_or_avg_cap(*cand, crit_pin) +
                                                      (1.0 - kSizingCritPinFrac) * cell_avg_in_cap(*cand);
                            const double cap_pen    = cap_weight * (cand_cin - cur_cin);
                            const double area_ratio =
                                std::max(0.0, (cand->area - cur_lc->area) / std::max(0.1, cur_lc->area));
                            const double area_pen   = is_same_or_smaller ? 0.0 : (area_pen_w * area_ratio);
                            const double score      = cand_eff + cap_pen + area_pen;
                            const double margin     = is_same_or_smaller ? 0.0005 : (is_near_crit ? 0.002 : 0.005);
                            if (score + margin < best_score) {
                                best_score = score;
                                best_cand  = cand;
                            }
                        }

                        if (best_cand) {
                            prev_types.emplace_back(cid, c.type_name);
                            c.type_name = best_cand->name;
                        }
                    }

                    if (prev_types.empty()) break;

                    auto trial = sta::analyze(m, lib_, cfg_.sta_cfg);
                    // Require meaningful WNS gain (>= 2 ps for wide batches > 32 cells, >= 0.5 ps
                    // for small polish batches) or proportional TNS gain (>= 1.5 ps/cell) so a
                    // 500-cell upsize batch never commits for a negligible sub-picosecond WNS blip.
                    constexpr size_t kSmallBatchCellLimit   = 32u;
                    constexpr double kSmallBatchMinWnsGain  = 0.0005;
                    constexpr double kLargeBatchMinWnsGain  = 0.0020;
                    constexpr double kBatchMinTnsPerCellNs  = 0.0015;
                    constexpr double kBatchTnsWnsBackoffNs  = 0.0030;
                    const double min_wns_gain = (prev_types.size() <= kSmallBatchCellLimit)
                                                    ? kSmallBatchMinWnsGain
                                                    : kLargeBatchMinWnsGain;
                    const double min_tns_gain = std::max(
                        0.05, kBatchMinTnsPerCellNs * static_cast<double>(prev_types.size()));
                    const bool wns_better = trial.min_slack_ns > rep.min_slack_ns + min_wns_gain;
                    const bool tns_better = (trial.min_slack_ns >= rep.min_slack_ns - kBatchTnsWnsBackoffNs) &&
                                            (trial.tns_ns > rep.tns_ns + min_tns_gain);
                    if (trial.ok && (wns_better || tns_better)) {
                        rep = std::move(trial);
                        if (record_stats) {
                            last_stats_.upsized_cells += static_cast<uint32_t>(prev_types.size());
                            res.changed = true;
                        }
                    } else {
                        for (const auto& [cid, old_name] : prev_types) {
                            m.cells[cid].type_name = old_name;
                        }
                        break;
                    }
                }
            };
            auto run_batch_sizing = [&](uint32_t max_passes) {
                run_batch_sizing_on(mod, cur_rep, max_passes, true);
            };

            // Phase 1A: Initial batch WNS+TNS multi-Vt & drive-strength sizing.
            // When slew buffering is enabled, size first so 20-80 fanout nets that a single
            // stronger driver handles under `max_transition_ns` require ZERO buffers!
            run_batch_sizing(cfg_.enable_slew_buffering ? 8u : 16u);

            // Phase 1A.25: DC-style DRC max_transition driver sizing (resize positive-slack
            // D0/D1 drivers FIRST so they fix slew violations with zero buffers!).
            run_drc_slew_sizing();

            // Phase 1A.5: DC-style post-sizing slew & capacitive-load buffering.
            // Dynamically buffers ONLY nets that STILL violate `max_capacitance`, `max_transition`,
            // or carry heavy critical capacitive load after sizing, then relieves over-sized drivers!
            if (cfg_.enable_slew_buffering) {
                HfnBufferConfig scfg;
                scfg.slew_driven       = true;
                scfg.broadcast_only    = false;
                scfg.max_fanout        = 24;
                scfg.hard_max_fanout   = 256;
                scfg.max_transition_ns = cfg_.max_transition_ns;
                // 45 fF capacitive-load split threshold (up from 30 fF): fast X2/X4 drivers
                // handle 30-45 fF faster unbuffered than adding a +60 ps BUF_X2 stage; 2 DRC
                // iterations prevent iterative BUF -> BUF stacking on critical paths.
                constexpr double kSlewCritLoadPf = 0.045;
                constexpr int kSlewDrcIters      = 2;
                scfg.crit_load_pf      = kSlewCritLoadPf;
                uint32_t total_new_bufs = 0;
                for (int drc_iter = 0; drc_iter < kSlewDrcIters; ++drc_iter) {
                    HfnBufferPass slew_hfn(lib_, scfg);
                    if (!slew_hfn.run_on_module(mod, &cur_rep, res)) break;
                    total_new_bufs += slew_hfn.last_stats().buffers_inserted;
                    cur_rep = sta::analyze(mod, lib_, cfg_.sta_cfg);
                    run_drc_slew_sizing();
                }
                if (total_new_bufs > 0) {
                    last_stats_.slew_buffers_inserted += total_new_bufs;

                    // Relieve oversized drivers (e.g. INVD18) whose load was just split by buffering
                    // so their predecessors' input capacitance drops immediately!
                    bool relieved = false;
                    for (size_t cid = 0; cid < mod.cells.size(); ++cid) {
                        auto& c = mod.cells[cid];
                        if (c.kind != CellKind::TargetCell) continue;
                        const auto* cur_lc = lib_.find_cell(c.type_name);
                        if (!cur_lc || cur_lc->is_sequential || cur_lc->is_clock_gate) continue;
                        const double load_pf = cur_rep.cell_load[cid];
                        if (load_pf > 0.012) continue;
                        const auto& fam = get_family(c.type_name);
                        if (fam.size() <= 1 || cur_lc->area <= fam[0]->area * 2.5) continue;
                        // Step down to a compact medium drive (~1.5x min area) for light post-buffer load.
                        const LibertyCell* pick = fam[0];
                        for (const auto* cand : fam) {
                            const double cand_mc = cand->max_output_capacitance();
                            if (cand_mc > 0.0 && load_pf > cand_mc) continue;
                            if (cand->area <= fam[0]->area * 1.6 + 0.1 &&
                                cand->typical_delay(0.005) < pick->typical_delay(0.005)) {
                                pick = cand;
                            }
                        }
                        const double pick_mc = pick->max_output_capacitance();
                        if (pick != cur_lc && (pick_mc <= 0.0 || load_pf <= pick_mc)) {
                            c.type_name = pick->name;
                            relieved = true;
                        }
                    }
                    if (relieved) {
                        cur_rep = sta::analyze(mod, lib_, cfg_.sta_cfg);
                    }
                    run_batch_sizing(12);
                } else if (cur_rep.min_slack_ns < -1e-9) {
                    run_batch_sizing(8);
                }
            }

            // Phase 1B: O(fanout) Critical-path gate cloning (load splitting on high-capacitance nets).
            // Prebuilds a net -> sinks adjacency list once so cloning runs in microseconds per
            // candidate even on 250k+ cell SoCs, splitting critical sinks onto dedicated clones!
            // Clone until +15 ps slack margin (`kCloneMarginNs`) so tight paths don't slip negative
            // in PrimeTime signoff; 80-clone budget covers multi-block high-fanout cones and exits
            // immediately once all paths clear `+15 ps`.
            constexpr double kCloneMarginNs      = 0.015;
            constexpr int    kLargeMaxCloneIters = 100;
            constexpr int    kSmallMaxCloneIters = 16;
            if (cfg_.minimize_delay || cur_rep.min_slack_ns < kCloneMarginNs) {
                struct SinkLoc { size_t cell_idx; std::string pin; };
                std::unordered_map<BitKey, std::vector<SinkLoc>, BitKeyHash> sinks_by_net;
                sinks_by_net.reserve(mod.cells.size());
                for (size_t sc = 0; sc < mod.cells.size(); ++sc) {
                    const Cell& scell = mod.cells[sc];
                    if (scell.kind != CellKind::TargetCell) continue;
                    const LibertyCell* slc = lib_.find_cell(scell.type_name);
                    if (!slc) continue;
                    for (const auto& sp : slc->pins) {
                        if (sp.direction != PinDir::Input) continue;
                        auto spit = scell.ports.find(sp.name);
                        if (spit != scell.ports.end() && !spit->second.empty()) {
                            SigBit sb = spit->second.bit(0);
                            if (sb.is_wire()) {
                                sinks_by_net[BitKey{*sb.wire, sb.offset}].push_back(SinkLoc{sc, sp.name});
                            }
                        }
                    }
                }

                auto cell_id_by_name = rebuild_cell_name_map();
                sta::StaConfig clone_sta_cfg = cfg_.sta_cfg;
                // Track top 12 worst paths during cloning so secondary violating blocks (e.g.
                // high-fanout control nets) still get cloned even if top_paths[0] has no
                // clonable high-fanout cell.
                constexpr uint32_t kCloneTopPaths = 12u;
                clone_sta_cfg.max_paths = std::max(clone_sta_cfg.max_paths, kCloneTopPaths);
                if (cur_rep.top_paths.size() < kCloneTopPaths && cur_rep.violating_endpoints > 1) {
                    cur_rep = sta::analyze(mod, lib_, clone_sta_cfg);
                }

                const int max_clone_iters = (mod.cells.size() > 50000) ? kLargeMaxCloneIters : kSmallMaxCloneIters;
                for (int clone_iter = 0; clone_iter < max_clone_iters; ++clone_iter) {
                    if (!cfg_.minimize_delay && cur_rep.min_slack_ns >= kCloneMarginNs) break;

                    bool cloned_any = false;
                    std::unordered_set<std::string> tried_cells;
                    for (size_t pidx = 0; pidx < cur_rep.top_paths.size() && !cloned_any; ++pidx) {
                        const auto& tp = cur_rep.top_paths[pidx];
                        if (pidx > 0 && !cfg_.minimize_delay && tp.slack_ns >= kCloneMarginNs) break;
                        for (const auto& step : tp.steps) {
                            if (step.load_cap_pf <= 0.008) continue;
                            if (!tried_cells.insert(step.cell_name).second) continue;
                            auto it = cell_id_by_name.find(step.cell_name);
                            if (it == cell_id_by_name.end()) continue;
                            size_t cid = it->second;
                            const Cell& orig_cell = mod.cells[cid];
                            if (orig_cell.kind != CellKind::TargetCell) continue;
                            const LibertyCell* lc = lib_.find_cell(orig_cell.type_name);
                            if (!lc || lc->is_sequential || lc->is_clock_gate || lc->is_macro ||
                                lc->output_pins().size() != 1) {
                                continue;
                            }

                            const std::string out_pin = lc->primary_output()->name;
                            auto opit = orig_cell.ports.find(out_pin);
                            if (opit == orig_cell.ports.end() || opit->second.empty()) continue;
                            SigBit orig_bit = opit->second.bit(0);
                            if (!orig_bit.is_wire()) continue;
                            const BitKey orig_key{*orig_bit.wire, orig_bit.offset};

                            auto sit = sinks_by_net.find(orig_key);
                            if (sit == sinks_by_net.end() || sit->second.size() < 3) continue;

                            struct RankedSink { size_t cell_idx; std::string pin; double slack; };
                            std::vector<RankedSink> ranked;
                            ranked.reserve(sit->second.size());
                            for (const auto& s : sit->second) {
                                const double sl = (s.cell_idx < cur_rep.cell_slack.size())
                                                      ? cur_rep.cell_slack[s.cell_idx]
                                                      : 0.0;
                                ranked.push_back({s.cell_idx, s.pin, sl});
                            }
                            std::sort(ranked.begin(), ranked.end(),
                                      [](const RankedSink& a, const RankedSink& b) { return a.slack < b.slack; });

                            // Move critical/near-critical sinks (up to half of total fanout) onto the clone.
                            size_t crit_cnt = 0;
                            const double move_thresh = tp.slack_ns + 0.25;
                            for (const auto& rs : ranked) {
                                if (rs.slack <= move_thresh) ++crit_cnt;
                            }
                            const size_t half = ranked.size() / 2;
                            size_t move_cnt = std::clamp<size_t>(crit_cnt, 1, std::max<size_t>(1, half));

                            WireId clone_w = mod.add_temp_wire("cln", 1);
                            std::map<std::string, SigSpec> clone_ports = orig_cell.ports;
                            clone_ports[out_pin] = mod.wire_sig(clone_w);
                            const CellId clone_cid = mod.add_anon_cell(
                                "cln", CellKind::TargetCell, std::move(clone_ports), {}, orig_cell.type_name);

                            for (size_t k = 0; k < move_cnt; ++k) {
                                mod.cells[ranked[k].cell_idx].ports[ranked[k].pin] = mod.wire_sig(clone_w);
                            }

                            auto trial = sta::analyze(mod, lib_, clone_sta_cfg);
                            auto clone_accepted = [&](const sta::StaReport& t) {
                                // Require >= 10 ps TNS gain on secondary paths so cloning closes
                                // secondary high-fanout bottlenecks cleanly (exiting as soon as
                                // min_slack >= +15 ps).
                                constexpr double kSecondaryCloneMinTnsGainNs = 0.01;
                                return t.ok && (is_better_timing(t, cur_rep) ||
                                                (pidx > 0 && t.min_slack_ns >= cur_rep.min_slack_ns - 1e-4 &&
                                                 t.tns_ns > cur_rep.tns_ns + kSecondaryCloneMinTnsGainNs));
                            };
                            // If same-drive cloning overloaded a weak predecessor (e.g. OAI211_X1
                            // driving two NAND2_X4 clones), try splitting into two half-drive
                            // clones (X4 -> X2 + X2): preserves predecessor input cap and total
                            // area while cutting fanout and balanced-tree wire RC in half!
                            const std::string orig_type_name = mod.cells[cid].type_name;
                            if (!clone_accepted(trial)) {
                                const auto& fam = get_family(orig_type_name);
                                const LibertyCell* half_lc = nullptr;
                                for (const auto* cand : fam) {
                                    if (cand->area < lc->area * 0.70 && cand->area >= lc->area * 0.35) {
                                        if (!half_lc || cand->area > half_lc->area) half_lc = cand;
                                    }
                                }
                                if (half_lc) {
                                    mod.cells[cid].type_name       = half_lc->name;
                                    mod.cells[clone_cid].type_name = half_lc->name;
                                    auto half_trial = sta::analyze(mod, lib_, clone_sta_cfg);
                                    if (clone_accepted(half_trial)) {
                                        trial = std::move(half_trial);
                                    } else {
                                        mod.cells[cid].type_name       = orig_type_name;
                                        mod.cells[clone_cid].type_name = orig_type_name;
                                    }
                                }
                            }
                            // Second fallback for high-fanout large drivers (e.g. OAI211_X4 driving
                            // 33 sinks / 79 fF behind a weak NAND4_X1): keep the original driver at
                            // full drive for the bulk sinks and isolate ONLY the 1..4 tightest sinks
                            // onto a compact min-drive clone (`fam[0]`), adding minimal predecessor
                            // cap while slashing critical sink load by >80%!
                            constexpr size_t kIsoMinFanout    = 6u;
                            constexpr size_t kIsoMaxSinks     = 4u;
                            constexpr double kIsoSlackBandNs  = 0.05;
                            if (!clone_accepted(trial) && ranked.size() >= kIsoMinFanout && move_cnt > 1u) {
                                const auto& fam = get_family(orig_type_name);
                                const LibertyCell* mini_lc = (!fam.empty()) ? fam[0] : lc;
                                size_t tight_cnt = 0;
                                for (const auto& rs : ranked) {
                                    if (rs.slack <= tp.slack_ns + kIsoSlackBandNs) ++tight_cnt;
                                }
                                const size_t iso_cnt =
                                    std::clamp<size_t>(tight_cnt, 1u, std::min<size_t>(kIsoMaxSinks, move_cnt - 1u));
                                for (size_t k = iso_cnt; k < move_cnt; ++k) {
                                    mod.cells[ranked[k].cell_idx].ports[ranked[k].pin] = SigSpec(orig_bit);
                                }
                                mod.cells[clone_cid].type_name = mini_lc->name;
                                auto iso_trial = sta::analyze(mod, lib_, clone_sta_cfg);
                                if (clone_accepted(iso_trial)) {
                                    trial    = std::move(iso_trial);
                                    move_cnt = iso_cnt;
                                } else {
                                    move_cnt = iso_cnt; // sinks [iso_cnt..old_move_cnt) already restored
                                    mod.cells[clone_cid].type_name = orig_type_name;
                                }
                            }
                            if (clone_accepted(trial)) {
                                cur_rep = std::move(trial);
                                ++last_stats_.cloned_cells;
                                res.changed = true;
                                cloned_any  = true;

                                // Update adjacency map and name map incrementally for the accepted clone.
                                cell_id_by_name[mod.cells[clone_cid].name] = clone_cid;
                                std::vector<SinkLoc> kept_sinks;
                                std::vector<SinkLoc> moved_sinks;
                                kept_sinks.reserve(ranked.size() - move_cnt);
                                moved_sinks.reserve(move_cnt);
                                for (size_t k = 0; k < move_cnt; ++k) {
                                    moved_sinks.push_back({ranked[k].cell_idx, ranked[k].pin});
                                }
                                for (size_t k = move_cnt; k < ranked.size(); ++k) {
                                    kept_sinks.push_back({ranked[k].cell_idx, ranked[k].pin});
                                }
                                sinks_by_net[orig_key] = std::move(kept_sinks);
                                sinks_by_net[BitKey{clone_w, 0}] = std::move(moved_sinks);
                                for (const auto& sp : lc->pins) {
                                    if (sp.direction != PinDir::Input) continue;
                                    auto ipit = mod.cells[clone_cid].ports.find(sp.name);
                                    if (ipit != mod.cells[clone_cid].ports.end() && !ipit->second.empty()) {
                                        SigBit ib = ipit->second.bit(0);
                                        if (ib.is_wire()) {
                                            sinks_by_net[BitKey{*ib.wire, ib.offset}].push_back({clone_cid, sp.name});
                                        }
                                    }
                                }
                                break; // re-evaluate updated critical paths
                            } else {
                                // Revert clone cleanly.
                                for (size_t k = 0; k < move_cnt; ++k) {
                                    mod.cells[ranked[k].cell_idx].ports[ranked[k].pin] = SigSpec(orig_bit);
                                }
                                mod.cells.pop_back();
                                mod.wires.pop_back();
                                mod.rebuild_indices();
                            }
                        }
                    }
                    if (!cloned_any) break;
                }

                // Follow up cloning with a quick post-clone batch sizing pass.
                if (last_stats_.cloned_cells > 0) {
                    run_batch_sizing(4);
                }
            }

            // Phase 1B.5: Critical-path redundant buffer collapse (STA-verified one-by-one).
            // Cloning or HFN buffering can leave back-to-back low-fanout buffers (e.g.
            // `BUF_X4(fo=2) -> BUF_X2(fo=3)`) on a critical path. Try bypassing pure `BUF_*`
            // cells on the top-8 tight/violating paths when the upstream driver remains within
            // 90% of `max_cap` and `max_transition`, accepting only verified WNS/TNS wins.
            {
                constexpr double   kCritBufMarginNs    = 0.020;
                constexpr uint32_t kCritBufTopPaths    = 8u;
                constexpr uint32_t kCritBufMaxIters    = 16u;
                constexpr double   kCritBufDrcMargin   = 0.90;
                if (cfg_.minimize_delay || cur_rep.min_slack_ns < kCritBufMarginNs) {
                    sta::StaConfig cb_sta_cfg = cfg_.sta_cfg;
                    cb_sta_cfg.max_paths = std::max(cb_sta_cfg.max_paths, kCritBufTopPaths);
                    if (cur_rep.top_paths.size() < kCritBufTopPaths) {
                        cur_rep = sta::analyze(mod, lib_, cb_sta_cfg);
                    }

                    auto is_pure_buf_cell = [](const LibertyCell* lc) -> bool {
                        if (!lc || lc->is_sequential || lc->is_clock_gate || lc->is_macro) return false;
                        auto ins = lc->comb_input_names();
                        if (ins.size() != 1 || !lc->primary_output()) return false;
                        auto tt = lc->comb_truth_table();
                        return tt.has_value() && *tt == 0xAAAAu;
                    };

                    std::unordered_set<BitKey, BitKeyHash> prot_bits;
                    for (const auto& w : mod.wires) {
                        if (w.port_dir != PortDir::None || w.formal_cut) {
                            for (uint32_t b = 0; b < w.width; ++b) prot_bits.insert(BitKey{w.id, b});
                        }
                    }
                    for (const auto& conn : mod.connections) {
                        for (const auto& sb : conn.lhs.to_bits()) {
                            if (sb.is_wire()) prot_bits.insert(BitKey{*sb.wire, sb.offset});
                        }
                        for (const auto& sb : conn.rhs.to_bits()) {
                            if (sb.is_wire()) prot_bits.insert(BitKey{*sb.wire, sb.offset});
                        }
                    }

                    struct PinSink1B { size_t cid; std::string pin; uint32_t bit_idx; };
                    std::unordered_map<BitKey, size_t, BitKeyHash> drv_of_bit;
                    std::unordered_map<BitKey, std::vector<PinSink1B>, BitKeyHash> sinks_of_bit;
                    drv_of_bit.reserve(mod.cells.size());
                    sinks_of_bit.reserve(mod.cells.size());
                    for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                        const Cell& c = mod.cells[ci];
                        if (c.kind != CellKind::TargetCell && c.kind != CellKind::Instance) continue;
                        const LibertyCell* lc = lib_.find_cell(c.type_name);
                        if (!lc) continue;
                        for (const auto& p : lc->pins) {
                            auto pit = c.ports.find(p.name);
                            if (pit == c.ports.end() || pit->second.empty()) continue;
                            auto bits = pit->second.to_bits();
                            for (uint32_t bi = 0; bi < bits.size(); ++bi) {
                                if (!bits[bi].is_wire()) continue;
                                BitKey bk{*bits[bi].wire, bits[bi].offset};
                                if (p.direction == PinDir::Output) {
                                    drv_of_bit[bk] = ci;
                                } else if (p.direction == PinDir::Input) {
                                    if (p.is_clock) prot_bits.insert(bk);
                                    sinks_of_bit[bk].push_back(PinSink1B{ci, p.name, bi});
                                }
                            }
                        }
                    }

                    auto apply_bit_1b = [&](size_t cid, const std::string& pin, uint32_t bidx, const SigBit& val) {
                        SigSpec& sig = mod.cells[cid].ports[pin];
                        if (sig.width() <= 1) {
                            sig = SigSpec(val);
                        } else {
                            auto bits = sig.to_bits();
                            if (bidx < bits.size()) bits[bidx] = val;
                            sig = SigSpec::from_bits(bits);
                        }
                    };

                    auto cid_by_name = rebuild_cell_name_map();
                    std::vector<bool> deleted(mod.cells.size(), false);
                    uint32_t removed_cnt = 0;

                    for (uint32_t iter = 0; iter < kCritBufMaxIters; ++iter) {
                        if (!cfg_.minimize_delay && cur_rep.min_slack_ns >= kCritBufMarginNs) break;
                        bool bypassed_any = false;
                        std::unordered_set<size_t> tried;

                        const size_t npaths = std::min<size_t>(kCritBufTopPaths, cur_rep.top_paths.size());
                        for (size_t pidx = 0; pidx < npaths && !bypassed_any; ++pidx) {
                            const auto& tp = cur_rep.top_paths[pidx];
                            if (pidx > 0 && !cfg_.minimize_delay && tp.slack_ns >= kCritBufMarginNs) break;
                            for (const auto& step : tp.steps) {
                                auto it = cid_by_name.find(step.cell_name);
                                if (it == cid_by_name.end()) continue;
                                const size_t ci = it->second;
                                if (deleted[ci] || !tried.insert(ci).second) continue;

                                Cell& bc = mod.cells[ci];
                                if (bc.kind != CellKind::TargetCell) continue;
                                const LibertyCell* blc = lib_.find_cell(bc.type_name);
                                if (!is_pure_buf_cell(blc)) continue;

                                const std::string in_pin  = blc->comb_input_names()[0];
                                const std::string out_pin = blc->primary_output()->name;
                                auto ipit = bc.ports.find(in_pin);
                                auto opit = bc.ports.find(out_pin);
                                if (ipit == bc.ports.end() || opit == bc.ports.end() ||
                                    ipit->second.empty() || opit->second.empty()) continue;
                                const SigBit in_b  = ipit->second.bit(0);
                                const SigBit out_b = opit->second.bit(0);
                                if (!in_b.is_wire() || !out_b.is_wire()) continue;
                                const BitKey in_k{*in_b.wire, in_b.offset};
                                const BitKey out_k{*out_b.wire, out_b.offset};
                                if (prot_bits.contains(out_k) || prot_bits.contains(in_k)) continue;

                                auto dit = drv_of_bit.find(in_k);
                                if (dit == drv_of_bit.end()) continue;
                                const size_t drv_cid = dit->second;
                                if (drv_cid == ci || deleted[drv_cid]) continue;
                                const LibertyCell* dlc = lib_.find_cell(mod.cells[drv_cid].type_name);
                                if (!dlc || dlc->is_clock_gate || dlc->is_macro) continue;

                                const LibertyPin* bip = blc->find_pin(in_pin);
                                const double buf_in_cap   = (bip && bip->capacitance > 0.0) ? bip->capacitance : 0.001;
                                const double buf_out_load = cur_rep.cell_load[ci];
                                const double new_load     = std::max(0.0005, cur_rep.cell_load[drv_cid] - buf_in_cap + buf_out_load);
                                const double drv_mc       = dlc->max_output_capacitance();
                                if (drv_mc > 0.0 && new_load > drv_mc * kCritBufDrcMargin) continue;
                                const double drv_in_sl    = std::max(0.015, cur_rep.cell_in_slew[drv_cid]);
                                if (cfg_.enable_slew_buffering && cfg_.max_transition_ns > 0.0 &&
                                    est_cell_slew(*dlc, new_load, drv_in_sl) > cfg_.max_transition_ns * kCritBufDrcMargin) {
                                    continue;
                                }

                                auto sit = sinks_of_bit.find(out_k);
                                if (sit == sinks_of_bit.end() || sit->second.empty()) continue;

                                // Temporarily detach buffer input (so driver cap reflects removal)
                                // and rewire all buffer sinks directly to `in_b`.
                                const SigSpec orig_in_sig = bc.ports[in_pin];
                                bc.ports[in_pin] = SigSpec(SigBit::from_const(Bit::Zero));
                                for (const auto& sk : sit->second) {
                                    if (!deleted[sk.cid]) {
                                        apply_bit_1b(sk.cid, sk.pin, sk.bit_idx, in_b);
                                    }
                                }

                                auto trial = sta::analyze(mod, lib_, cb_sta_cfg);
                                const bool accepted =
                                    trial.ok && (is_better_timing(trial, cur_rep) ||
                                                 (pidx > 0 && trial.min_slack_ns >= cur_rep.min_slack_ns - 1e-4 &&
                                                  trial.tns_ns > cur_rep.tns_ns + 0.005));
                                if (accepted) {
                                    cur_rep = std::move(trial);
                                    deleted[ci] = true;
                                    ++removed_cnt;
                                    bypassed_any = true;
                                    // Update `sinks_of_bit` so subsequent bypasses stay consistent.
                                    auto& in_sinks = sinks_of_bit[in_k];
                                    std::erase_if(in_sinks, [&](const PinSink1B& sk) { return sk.cid == ci; });
                                    for (const auto& sk : sit->second) {
                                        if (!deleted[sk.cid]) in_sinks.push_back(sk);
                                    }
                                    sit->second.clear();
                                    break;
                                } else {
                                    bc.ports[in_pin] = orig_in_sig;
                                    for (const auto& sk : sit->second) {
                                        if (!deleted[sk.cid]) {
                                            apply_bit_1b(sk.cid, sk.pin, sk.bit_idx, out_b);
                                        }
                                    }
                                }
                            }
                        }
                        if (!bypassed_any) break;
                    }

                    if (removed_cnt > 0) {
                        std::vector<Cell> kept;
                        kept.reserve(mod.cells.size() - removed_cnt);
                        for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                            if (!deleted[ci]) kept.push_back(std::move(mod.cells[ci]));
                        }
                        mod.cells = std::move(kept);
                        mod.rebuild_indices();
                        cur_rep = sta::analyze(mod, lib_, cb_sta_cfg);
                        last_stats_.buffers_removed += removed_cnt;
                        res.changed = true;
                    }
                }
            }

            // Phase 1C: Fine-grained critical-path polish + second pin-swap pass.
            if (uint32_t ps = run_pin_swapping(mod, lib_, cur_rep, cfg_.sta_cfg, sym_cache); ps > 0) {
                last_stats_.pin_swaps += ps;
                cur_rep = sta::analyze(mod, lib_, cfg_.sta_cfg);
                res.changed = true;
            }

            auto cell_id_by_name = rebuild_cell_name_map();
            // Greedy first-improvement critical-path polish with a strict STA-call budget
            // (`kLargeMaxPolishStaCalls = 40`, ~25s max on 280k-cell SoCs) so Phase 1C polishes
            // tight primary/secondary paths to +20 ps margin without ever blowing up runtime.
            constexpr uint32_t kLargePolishIters       = 20u;
            constexpr uint32_t kLargeMaxPolishStaCalls = 40u;
            constexpr uint32_t kPolishTopPaths         = 4u;
            constexpr double kPolishMarginNs           = 0.020;
            sta::StaConfig polish_sta_cfg              = cfg_.sta_cfg;
            polish_sta_cfg.max_paths = std::max(polish_sta_cfg.max_paths, kPolishTopPaths);
            if (!cfg_.minimize_delay && cur_rep.min_slack_ns < kPolishMarginNs &&
                cur_rep.top_paths.size() < kPolishTopPaths) {
                cur_rep = sta::analyze(mod, lib_, polish_sta_cfg);
            }
            // Up to 32 polish iterations on small/medium designs (<= 25k cells, < 0.3s) and
            // up to 3 top drive candidates per gate so exact STA evaluates intermediate drives
            // (D2/D4) as well as downsizing bloated pin-skewed cells, while keeping large SoCs
            // (> 50k cells) bounded to `kLargeMaxPolishStaCalls = 40`.
            constexpr uint32_t kMediumPolishMaxCells   = 25000u;
            constexpr uint32_t kMediumPolishIters      = 32u;
            constexpr uint32_t kMediumMaxPolishSta     = 360u;
            const uint32_t polish_iters =
                (mod.cells.size() > 50000)
                    ? kLargePolishIters
                    : ((mod.cells.size() <= kMediumPolishMaxCells)
                           ? std::min<uint32_t>(cfg_.max_iterations, kMediumPolishIters)
                           : std::min<uint32_t>(cfg_.max_iterations, 16u));
            const uint32_t max_sta_calls =
                (mod.cells.size() > 50000)
                    ? kLargeMaxPolishStaCalls
                    : ((mod.cells.size() <= kMediumPolishMaxCells) ? kMediumMaxPolishSta : 200u);
            const size_t max_drives_per_cand = (mod.cells.size() > 50000) ? 1u : 3u;
            uint32_t sta_calls_used = 0;
            for (uint32_t iter = 0; iter < polish_iters && sta_calls_used < max_sta_calls; ++iter) {
                if (!cfg_.minimize_delay && cur_rep.min_slack_ns >= kPolishMarginNs) break;

                int best_cid = -1;
                std::string best_type;
                sta::StaReport best_rep = cur_rep;
                std::unordered_set<size_t> tried_cids;

                const size_t num_paths =
                    cur_rep.top_paths.empty() ? 1u : std::min<size_t>(kPolishTopPaths, cur_rep.top_paths.size());
                for (size_t pidx = 0;
                     pidx < num_paths && best_cid < 0 && sta_calls_used < max_sta_calls;
                     ++pidx) {
                    if (pidx > 0 && !cfg_.minimize_delay &&
                        cur_rep.top_paths[pidx].slack_ns >= kPolishMarginNs) {
                        break;
                    }
                    std::vector<sta::PathStep> sorted_steps =
                        cur_rep.top_paths.empty() ? cur_rep.critical_path : cur_rep.top_paths[pidx].steps;
                    std::sort(sorted_steps.begin(), sorted_steps.end(),
                              [](const sta::PathStep& a, const sta::PathStep& b) {
                                  return a.stage_delay_ns > b.stage_delay_ns;
                              });

                    // Count only actually sizable candidates (`fam.size() > 1` with faster cells)
                    // toward the per-path candidate budget so fixed-size cells like `FA_X1` on
                    // multiplier/MAC paths cannot starve out sizable gates (`OR4_X1`, `AOI211_X1`).
                    constexpr size_t kMaxPolishCandsPerPath = 4u;
                    size_t tested_cands = 0;
                    for (size_t k = 0;
                         k < sorted_steps.size() && tested_cands < kMaxPolishCandsPerPath &&
                         best_cid < 0 && sta_calls_used < max_sta_calls;
                         ++k) {
                        auto it = cell_id_by_name.find(sorted_steps[k].cell_name);
                        if (it == cell_id_by_name.end()) continue;
                        size_t cid = it->second;
                        if (!tried_cids.insert(cid).second) continue;
                        auto& c = mod.cells[cid];
                        if (c.kind != CellKind::TargetCell) continue;
                        const auto* cur_lc = lib_.find_cell(c.type_name);
                        if (!cur_lc) continue;
                        const auto& fam = get_family(c.type_name);
                        if (fam.size() <= 1) continue;

                        const std::string& crit_pin =
                            (!cur_lc->is_sequential && cid < cur_rep.cell_crit_pin.size())
                                ? cur_rep.cell_crit_pin[cid]
                                : std::string{};
                        const double load_pf  = std::max(0.0005, cur_rep.cell_load[cid]);
                        const double in_sl    = std::max(0.015, cur_rep.cell_in_slew[cid]);
                        const double cur_d    = est_cell_delay_pin(*cur_lc, crit_pin, load_pf, in_sl);
                        const double cur_s    = est_cell_slew_pin(*cur_lc, crit_pin, load_pf, in_sl);
                        const double cur_eff  = cur_d + kSizingSlewWeight * cur_s;
                        const double cur_cin  = kSizingCritPinFrac * cell_pin_or_avg_cap(*cur_lc, crit_pin) +
                                                (1.0 - kSizingCritPinFrac) * cell_avg_in_cap(*cur_lc);
                        const double in_rwire = (cid < cur_rep.cell_in_rwire.size())
                                                    ? cur_rep.cell_in_rwire[cid]
                                                    : 0.0;
                        double pred_rdrv = 0.0;
                        if (!cur_lc->is_sequential && cid < cur_rep.cell_crit_pred.size()) {
                            const uint32_t pcid = cur_rep.cell_crit_pred[cid];
                            if (pcid < mod.cells.size()) {
                                if (const LibertyCell* plc = lib_.find_cell(mod.cells[pcid].type_name)) {
                                    const std::string& ppin = (pcid < cur_rep.cell_crit_pin.size())
                                                                  ? cur_rep.cell_crit_pin[pcid]
                                                                  : std::string{};
                                    pred_rdrv = est_driver_r_eff(
                                        *plc, ppin, std::max(0.0005, cur_rep.cell_load[pcid]),
                                        std::max(0.015, cur_rep.cell_in_slew[pcid]), kSizingSlewWeight);
                                }
                            }
                        }

                        // Rank candidates using exact critical-pin delay + output-slew gain +
                        // `(in_rwire + pred_rdrv) * delta_cin` so Phase 1C evaluates both
                        // intermediate upsizes and downsizing bloated high-cap gates.
                        constexpr double kPolishHeurSlackNs = 0.005;
                        std::vector<std::pair<double, const LibertyCell*>> faster;
                        for (const auto* cand : fam) {
                            if (cand == cur_lc) continue;
                            if (cand->area > cur_lc->area * 3.5 + 0.5) continue;
                            const double cand_cin = kSizingCritPinFrac * cell_pin_or_avg_cap(*cand, crit_pin) +
                                                    (1.0 - kSizingCritPinFrac) * cell_avg_in_cap(*cand);
                            const double cand_d   = est_cell_delay_pin(*cand, crit_pin, load_pf, in_sl);
                            const double cand_s   = est_cell_slew_pin(*cand, crit_pin, load_pf, in_sl);
                            const double cand_eff = cand_d + kSizingSlewWeight * cand_s;
                            const double score    = cand_eff + (in_rwire + pred_rdrv) * (cand_cin - cur_cin);
                            if (score < cur_eff - 1e-4 ||
                                (cand_eff < cur_eff - 0.002 && score < cur_eff + kPolishHeurSlackNs)) {
                                faster.emplace_back(score, cand);
                            }
                        }
                        if (faster.empty()) continue;
                        ++tested_cands;
                        std::sort(faster.begin(), faster.end(),
                                  [](const auto& a, const auto& b) { return a.first < b.first; });
                        if (faster.size() > max_drives_per_cand) faster.resize(max_drives_per_cand);

                        std::string orig_type = c.type_name;
                        for (const auto& [_, cand] : faster) {
                            c.type_name = cand->name;
                            ++sta_calls_used;
                            auto trial = sta::analyze(mod, lib_, polish_sta_cfg);
                            const bool secondary_tns_win =
                                (pidx > 0 && trial.min_slack_ns >= best_rep.min_slack_ns - 1e-4 &&
                                 trial.tns_ns > best_rep.tns_ns + 0.005);
                            if (trial.ok && (is_better_timing(trial, best_rep) || secondary_tns_win)) {
                                best_rep  = std::move(trial);
                                best_cid  = static_cast<int>(cid);
                                best_type = cand->name;
                            }
                        }
                        c.type_name = orig_type;
                    }
                }

                if (best_cid < 0) break;
                mod.cells[best_cid].type_name = best_type;
                cur_rep = std::move(best_rep);
                ++last_stats_.upsized_cells;
                res.changed = true;
            }

            // Phase 1D: Closed-loop NLDM critical-window fast-cell remapping (DC compile_ultra
            // incremental restructuring). When a design still violates timing after sizing,
            // cloning, and buffering, extract a convex cycle-free combinational window around
            // the worst-slack cone with exact NLDM boundary arrival/required times, re-map ONLY
            // that window using ABC's fast low-stack <=3-input cell basis (`fast_cells_only`),
            // re-size on a trial copy, and accept strictly on verified NLDM WNS improvement!
            constexpr double kCritRemapTriggerSlackNs = -0.005; // run only if >5 ps violation remains
            constexpr size_t kCritRemapMaxModCells    = 50000u; // keep 280k+ SoCs fast
            constexpr double kCritRemapSlackWindowNs  = 0.120;  // 120 ps slack window around WNS
            constexpr size_t kCritRemapMinCells       = 8u;     // skip trivial <8-gate windows
            constexpr size_t kCritRemapMaxCells       = 3500u;  // covers full critical cone without mid-cone cuts
            constexpr double kCritRemapMinWnsGainNs   = 0.005;  // require >= 5 ps verified WNS gain
            // ABC `.genlib` delay is ~0.60-0.65x of NLDM arrival; 0.50 margin ensures `&nf -D`
            // minimizes delay aggressively on the extracted violating cone while still keeping
            // exact proportional PI-arrival and PO-required slopes from NLDM STA.
            constexpr double kCritRemapDelayMargin    = 0.50;
            if (!cfg_.minimize_delay && cur_rep.min_slack_ns < kCritRemapTriggerSlackNs &&
                mod.cells.size() <= kCritRemapMaxModCells && !tech::find_abc_binary().empty()) {
                // Collect protected bits (output ports, formal cuts, continuous connections).
                std::unordered_set<BitKey, BitKeyHash> prot_bits;
                for (const auto& w : mod.wires) {
                    if (w.port_dir == PortDir::Output || w.port_dir == PortDir::InOut || w.formal_cut) {
                        for (uint32_t b = 0; b < w.width; ++b) prot_bits.insert(BitKey{w.id, b});
                    }
                }
                for (const auto& conn : mod.connections) {
                    for (const auto& sb : conn.lhs.to_bits()) {
                        if (sb.is_wire()) prot_bits.insert(BitKey{*sb.wire, sb.offset});
                    }
                    for (const auto& sb : conn.rhs.to_bits()) {
                        if (sb.is_wire()) prot_bits.insert(BitKey{*sb.wire, sb.offset});
                    }
                }

                // Build exact net-to-driver and net-to-sinks maps across all cells.
                struct WinSink { size_t cid; std::string pin; uint32_t bit_idx; };
                std::unordered_map<BitKey, size_t, BitKeyHash> drv_of;
                std::unordered_map<BitKey, std::vector<WinSink>, BitKeyHash> sinks_of;
                drv_of.reserve(mod.cells.size());
                sinks_of.reserve(mod.cells.size());
                std::vector<bool> is_comb_cell(mod.cells.size(), false);
                std::vector<bool> is_remappable(mod.cells.size(), false);
                std::vector<BitKey> cell_out_bit(mod.cells.size());
                std::vector<SigBit> cell_out_sig(mod.cells.size());

                for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                    const Cell& c = mod.cells[ci];
                    if (c.kind != CellKind::TargetCell && c.kind != CellKind::Instance) continue;
                    const LibertyCell* lc = lib_.find_cell(c.type_name);
                    if (!lc) continue;
                    const bool comb = (!lc->is_sequential && !lc->is_clock_gate && !lc->is_macro &&
                                       c.kind == CellKind::TargetCell);
                    is_comb_cell[ci] = comb;
                    for (const auto& p : lc->pins) {
                        auto pit = c.ports.find(p.name);
                        if (pit == c.ports.end() || pit->second.empty()) continue;
                        auto bits = pit->second.to_bits();
                        for (uint32_t bi = 0; bi < bits.size(); ++bi) {
                            if (!bits[bi].is_wire()) continue;
                            BitKey bk{*bits[bi].wire, bits[bi].offset};
                            if (p.direction == PinDir::Output) {
                                drv_of[bk] = ci;
                            } else if (p.direction == PinDir::Input) {
                                sinks_of[bk].push_back(WinSink{ci, p.name, bi});
                            }
                        }
                    }
                    if (!comb) continue;
                    auto outs = lc->output_pins();
                    if (outs.size() != 1 || !outs[0]->function.has_value()) continue;
                    auto ins = lc->comb_input_names();
                    if (ins.empty() || ins.size() > 6) continue;
                    auto opit = c.ports.find(outs[0]->name);
                    if (opit == c.ports.end() || opit->second.width() != 1) continue;
                    SigBit ob = opit->second.bit(0);
                    if (!ob.is_wire()) continue;
                    BitKey obk{*ob.wire, ob.offset};
                    if (prot_bits.contains(obk)) continue;
                    bool all_in_ok = true;
                    for (const auto& pn : ins) {
                        auto ipit = c.ports.find(pn);
                        if (ipit == c.ports.end() || ipit->second.width() != 1) {
                            all_in_ok = false;
                            break;
                        }
                    }
                    if (!all_in_ok) continue;
                    is_remappable[ci] = true;
                    cell_out_bit[ci]  = obk;
                    cell_out_sig[ci]  = ob;
                }

                // Seed window with worst-slack remappable cells inside the critical window.
                std::vector<std::pair<double, size_t>> crit_cands;
                const double sl_cut = cur_rep.min_slack_ns + kCritRemapSlackWindowNs;
                for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                    if (!is_remappable[ci]) continue;
                    if (ci < cur_rep.cell_slack.size() && cur_rep.cell_slack[ci] <= sl_cut) {
                        crit_cands.emplace_back(cur_rep.cell_slack[ci], ci);
                    }
                }
                std::sort(crit_cands.begin(), crit_cands.end());
                if (crit_cands.size() > kCritRemapMaxCells) crit_cands.resize(kCritRemapMaxCells);

                std::vector<bool> in_win(mod.cells.size(), false);
                size_t win_cnt = 0;
                for (const auto& [_, ci] : crit_cands) {
                    in_win[ci] = true;
                    ++win_cnt;
                }

                if (win_cnt >= kCritRemapMinCells) {
                    // Build combinational-only cell adjacency to enforce convexity (zero cycles).
                    std::vector<std::vector<size_t>> cfwd(mod.cells.size()), cbwd(mod.cells.size());
                    for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                        if (!is_comb_cell[ci]) continue;
                        const Cell& c = mod.cells[ci];
                        const LibertyCell* lc = lib_.find_cell(c.type_name);
                        for (const auto& p : lc->pins) {
                            if (p.direction != PinDir::Input) continue;
                            auto pit = c.ports.find(p.name);
                            if (pit == c.ports.end() || pit->second.empty()) continue;
                            for (const auto& sb : pit->second.to_bits()) {
                                if (!sb.is_wire()) continue;
                                auto dit = drv_of.find(BitKey{*sb.wire, sb.offset});
                                if (dit != drv_of.end() && is_comb_cell[dit->second] && dit->second != ci) {
                                    cfwd[dit->second].push_back(ci);
                                    cbwd[ci].push_back(dit->second);
                                }
                            }
                        }
                    }

                    auto compute_reach = [&](const std::vector<std::vector<size_t>>& adj) {
                        std::vector<bool> vis(mod.cells.size(), false);
                        std::queue<size_t> q;
                        for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                            if (in_win[ci]) { vis[ci] = true; q.push(ci); }
                        }
                        while (!q.empty()) {
                            size_t u = q.front(); q.pop();
                            for (size_t v : adj[u]) {
                                if (!vis[v]) { vis[v] = true; q.push(v); }
                            }
                        }
                        return vis;
                    };

                    auto rf = compute_reach(cfwd);
                    auto rb = compute_reach(cbwd);
                    std::vector<size_t> bad_bridges;
                    for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                        if (!in_win[ci] && rf[ci] && rb[ci]) {
                            if (is_remappable[ci] && win_cnt < kCritRemapMaxCells) {
                                in_win[ci] = true;
                                ++win_cnt;
                            } else {
                                bad_bridges.push_back(ci);
                            }
                        }
                    }
                    // When non-absorbable bridges (e.g. multi-output FA1 cells in MAC/FP datapaths)
                    // split the critical cone into upstream and downstream halves, prune whichever
                    // half has fewer window cells so we remap the deeper critical cone intact!
                    if (!bad_bridges.empty()) {
                        auto reach_from_bad = [&](const std::vector<std::vector<size_t>>& adj) {
                            std::vector<bool> vis(mod.cells.size(), false);
                            std::queue<size_t> q;
                            for (size_t b : bad_bridges) { vis[b] = true; q.push(b); }
                            while (!q.empty()) {
                                size_t u = q.front(); q.pop();
                                for (size_t v : adj[u]) {
                                    if (!vis[v]) { vis[v] = true; q.push(v); }
                                }
                            }
                            return vis;
                        };
                        auto down_bad = reach_from_bad(cfwd);
                        auto up_bad   = reach_from_bad(cbwd);
                        size_t down_win = 0, up_win = 0;
                        for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                            if (!in_win[ci]) continue;
                            if (down_bad[ci]) ++down_win;
                            if (up_bad[ci])   ++up_win;
                        }
                        const auto& prune_set = (down_win <= up_win) ? down_bad : up_bad;
                        for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                            if (in_win[ci] && prune_set[ci]) {
                                in_win[ci] = false;
                                --win_cnt;
                            }
                        }
                    }

                    // Final convexity verification: zero non-window nodes may lie on a win->win path.
                    bool convex_ok = (win_cnt >= kCritRemapMinCells);
                    if (convex_ok) {
                        auto rf2 = compute_reach(cfwd);
                        auto rb2 = compute_reach(cbwd);
                        for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                            if (!in_win[ci] && rf2[ci] && rb2[ci]) {
                                convex_ok = false;
                                break;
                            }
                        }
                    }

                    // Kahn's topological sort of the convex window.
                    std::vector<size_t> win_topo;
                    if (convex_ok) {
                        std::vector<uint32_t> indeg(mod.cells.size(), 0);
                        for (size_t u = 0; u < mod.cells.size(); ++u) {
                            if (!in_win[u]) continue;
                            for (size_t v : cfwd[u]) {
                                if (in_win[v]) ++indeg[v];
                            }
                        }
                        std::queue<size_t> tq;
                        for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                            if (in_win[ci] && indeg[ci] == 0) tq.push(ci);
                        }
                        win_topo.reserve(win_cnt);
                        while (!tq.empty()) {
                            size_t u = tq.front(); tq.pop();
                            win_topo.push_back(u);
                            for (size_t v : cfwd[u]) {
                                if (in_win[v] && --indeg[v] == 0) tq.push(v);
                            }
                        }
                    }

                    if (convex_ok && win_topo.size() == win_cnt) {
                        // Compute exact NLDM arrival times for PI wires of the window.
                        const sta::TimingConstraints* sdc =
                            cfg_.sta_cfg.constraints ? &(*cfg_.sta_cfg.constraints) : nullptr;
                        auto bit_arrival_ns = [&](const BitKey& bk) -> double {
                            if (auto dit = drv_of.find(bk); dit != drv_of.end()) {
                                return cur_rep.cell_arrival[dit->second];
                            }
                            if (bk.wire < mod.wires.size()) {
                                const auto& w = mod.wires[bk.wire];
                                if (w.port_dir == PortDir::Input || w.port_dir == PortDir::InOut) {
                                    return sdc ? sdc->input_delay_max(w.name, cfg_.sta_cfg.input_delay_ns)
                                               : cfg_.sta_cfg.input_delay_ns;
                                }
                            }
                            return 0.0;
                        };

                        aig::Aig win_aig;
                        std::unordered_map<BitKey, aig::AigLit, BitKeyHash> bit_to_lit;
                        std::vector<SigBit> pi_sigbits;
                        std::vector<double> pi_arr_abs;

                        for (size_t ci : win_topo) {
                            const Cell& c = mod.cells[ci];
                            const LibertyCell* lc = lib_.find_cell(c.type_name);
                            auto outs = lc->output_pins();
                            std::unordered_map<std::string, aig::AigLit> env;
                            for (const auto& pn : lc->comb_input_names()) {
                                SigBit ib = c.ports.at(pn).bit(0);
                                aig::AigLit lit = aig::kConst0;
                                if (!ib.is_wire()) {
                                    lit = (ib.constant == Bit::One) ? aig::kConst1 : aig::kConst0;
                                } else {
                                    BitKey ibk{*ib.wire, ib.offset};
                                    auto it = bit_to_lit.find(ibk);
                                    if (it != bit_to_lit.end()) {
                                        lit = it->second;
                                    } else {
                                        lit = win_aig.make_pi();
                                        bit_to_lit.emplace(ibk, lit);
                                        pi_sigbits.push_back(ib);
                                        pi_arr_abs.push_back(bit_arrival_ns(ibk));
                                    }
                                }
                                env.emplace(pn, lit);
                            }
                            aig::AigLit olit = build_boolexpr_aig(win_aig, *outs[0]->function, env);
                            bit_to_lit[cell_out_bit[ci]] = olit;
                        }

                        // Collect Window POs (outputs feeding any cell outside the window).
                        std::vector<BitKey> po_orig_keys;
                        std::vector<double> po_req_abs;
                        for (size_t ci : win_topo) {
                            const BitKey& obk = cell_out_bit[ci];
                            bool has_ext = false;
                            if (auto sit = sinks_of.find(obk); sit != sinks_of.end()) {
                                for (const auto& sk : sit->second) {
                                    if (!in_win[sk.cid]) { has_ext = true; break; }
                                }
                            }
                            if (!has_ext) continue;
                            win_aig.add_po(bit_to_lit[obk]);
                            po_orig_keys.push_back(obk);
                            // Shift required time by `-min_slack_ns` so worst-slack POs have
                            // `req == arrival` (never clamping to 0 on violating designs!) and
                            // every secondary PO preserves its exact relative slack above WNS.
                            const double rel_slack = std::max(0.0, cur_rep.cell_slack[ci] - cur_rep.min_slack_ns);
                            po_req_abs.push_back(cur_rep.cell_arrival[ci] + rel_slack);
                        }

                        if (!po_orig_keys.empty() && win_aig.num_ands() > 0) {
                            double min_pi_arr = std::numeric_limits<double>::infinity();
                            for (double a : pi_arr_abs) min_pi_arr = std::min(min_pi_arr, a);
                            if (!std::isfinite(min_pi_arr)) min_pi_arr = 0.0;

                            std::vector<double> pi_arr_rel(pi_arr_abs.size(), 0.0);
                            for (size_t i = 0; i < pi_arr_abs.size(); ++i) {
                                pi_arr_rel[i] = std::max(0.0, pi_arr_abs[i] - min_pi_arr);
                            }
                            double max_po_req = 0.05;
                            std::vector<double> po_req_rel(po_req_abs.size(), 0.05);
                            for (size_t j = 0; j < po_req_abs.size(); ++j) {
                                po_req_rel[j] = std::max(0.05, po_req_abs[j] - min_pi_arr);
                                max_po_req    = std::max(max_po_req, po_req_rel[j]);
                            }

                            Module trial_mod = mod;
                            tech::AbcMapConfig rcfg;
                            rcfg.target_delay_ns       = max_po_req;
                            rcfg.use_choices           = true;
                            rcfg.high_effort           = true;
                            rcfg.effort_mode           = tech::AbcEffortMode::BalancedFast;
                            rcfg.fast_cells_only       = true;
                            rcfg.delay_margin_override = kCritRemapDelayMargin;

                            auto ares = tech::run_abc_opt_and_map(
                                trial_mod, win_aig, pi_sigbits, pi_arr_rel, po_req_rel, lib_, rcfg);
                            if (ares.ok && ares.po_drivers.size() == po_orig_keys.size()) {
                                auto apply_bit_trial = [&](size_t cid, const std::string& pin,
                                                           uint32_t bidx, const SigBit& val) {
                                    SigSpec& sig = trial_mod.cells[cid].ports[pin];
                                    if (sig.width() <= 1) {
                                        sig = SigSpec(val);
                                    } else {
                                        auto bits = sig.to_bits();
                                        if (bidx < bits.size()) bits[bidx] = val;
                                        sig = SigSpec::from_bits(bits);
                                    }
                                };
                                for (size_t j = 0; j < po_orig_keys.size(); ++j) {
                                    auto sit = sinks_of.find(po_orig_keys[j]);
                                    if (sit == sinks_of.end()) continue;
                                    for (const auto& sk : sit->second) {
                                        if (!in_win[sk.cid]) {
                                            apply_bit_trial(sk.cid, sk.pin, sk.bit_idx, ares.po_drivers[j]);
                                        }
                                    }
                                }
                                // Delete old window cells (indices < mod.cells.size() with in_win[ci]).
                                const size_t orig_n = mod.cells.size();
                                std::vector<Cell> kept;
                                kept.reserve(trial_mod.cells.size() - win_cnt);
                                for (size_t ci = 0; ci < trial_mod.cells.size(); ++ci) {
                                    if (ci < orig_n && in_win[ci]) continue;
                                    kept.push_back(std::move(trial_mod.cells[ci]));
                                }
                                trial_mod.cells = std::move(kept);
                                trial_mod.rebuild_indices();

                                auto trial_rep = sta::analyze(trial_mod, lib_, cfg_.sta_cfg);
                                if (trial_rep.ok) {
                                    if (run_pin_swapping(trial_mod, lib_, trial_rep, cfg_.sta_cfg, sym_cache) > 0) {
                                        trial_rep = sta::analyze(trial_mod, lib_, cfg_.sta_cfg);
                                    }
                                    run_batch_sizing_on(trial_mod, trial_rep, 14u, false);
                                    run_drc_slew_sizing_on(trial_mod, trial_rep, false);
                                    if (run_pin_swapping(trial_mod, lib_, trial_rep, cfg_.sta_cfg, sym_cache) > 0) {
                                        trial_rep = sta::analyze(trial_mod, lib_, cfg_.sta_cfg);
                                    }
                                    if (trial_rep.ok &&
                                        trial_rep.min_slack_ns > cur_rep.min_slack_ns + kCritRemapMinWnsGainNs) {
                                        mod     = std::move(trial_mod);
                                        cur_rep = std::move(trial_rep);
                                        last_stats_.remapped_cells += static_cast<uint32_t>(win_cnt);
                                        res.changed = true;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        // Phase 2: Area & Leakage Recovery (downsize + LVT->RVT->HVT on positive-slack cells).
        if (cfg_.area_recovery) {
            // Exhaustive cell-by-cell recovery is O(N * |fam|) STA calls — restrict to tiny
            // modules (<= 200 cells) so 400..1000-cell modules on 2,000-cell foundry libraries
            // finish in < 1s via multi-band recovery instead of 35s+.
            constexpr size_t kTinyModuleRecoveryMaxCells = 200u;
            if (mod.cells.size() <= kTinyModuleRecoveryMaxCells) {
                const double floor_slack = std::min(0.0, cur_rep.min_slack_ns) - 1e-7;
                for (size_t cid = 0; cid < mod.cells.size(); ++cid) {
                    auto& c = mod.cells[cid];
                    if (c.kind != CellKind::TargetCell) continue;
                    const auto& fam = get_family(c.type_name);
                    if (fam.size() <= 1) continue;

                    size_t cur_idx = 0;
                    for (size_t k = 0; k < fam.size(); ++k) {
                        if (fam[k]->name == c.type_name) { cur_idx = k; break; }
                    }
                    if (cur_idx == 0) continue;

                    std::string orig_type = c.type_name;
                    for (int next_idx = static_cast<int>(cur_idx) - 1; next_idx >= 0; --next_idx) {
                        c.type_name = fam[next_idx]->name;
                        auto trial = sta::analyze(mod, lib_, cfg_.sta_cfg);
                        if (trial.ok && trial.min_slack_ns >= floor_slack &&
                            (!cfg_.minimize_delay || trial.min_slack_ns >= cur_rep.min_slack_ns - 1e-6)) {
                            cur_rep = std::move(trial);
                            orig_type = c.type_name;
                            ++last_stats_.downsized_cells;
                            res.changed = true;
                        } else {
                            c.type_name = orig_type;
                            break;
                        }
                    }
                }
            } else {
                // Large module: fast multi-band positive-slack downsizing + multi-Vt HVT recovery!
                // Start from ultra-safe high-slack bands so 75%+ of the design drops to min-area
                // immediately with zero risk, and use progressive rollback instead of all-or-nothing.
                // Helper: Vt tier (0=ULVT, 1=LVT, 2=RVT/SVT, 3=HVT) so same-area leakage swaps
                // only move to higher-Vt cells (never downgrading same-area D1 -> slow D0!).
                auto vt_tier = [](const std::string& name) -> int {
                    if (name.find("ULVT") != std::string::npos) return 0;
                    if (name.find("LVT")  != std::string::npos) return 1;
                    if (name.find("HVT")  != std::string::npos) return 3;
                    return 2;
                };
                struct RecoveryBand { double margin; double budget_cap; };
                // Preserve a +20 ps signoff guardband during area recovery (lowest band 0.04 ns
                // with >= 20 ps slack guard) so Neo-vs-PrimeTime STA rounding (~15-20 ps) never
                // turns a newly closed positive-slack path back into a PrimeTime violation.
                constexpr double kRecoveryWnsFloorNs = 0.020;
                static constexpr std::array<RecoveryBand, 8> kRecoveryBands = {{
                    {1.20, 0.50}, {0.70, 0.35}, {0.35, 0.30}, {0.15, 0.25},
                    {0.06, 0.22}, {0.04, 0.16}, {0.25, 0.14}, {0.08, 0.12},
                }};
                const double wns_floor = (cur_rep.min_slack_ns >= kRecoveryWnsFloorNs)
                                             ? kRecoveryWnsFloorNs
                                             : ((cur_rep.min_slack_ns >= 0.0)
                                                    ? (cur_rep.min_slack_ns - 0.001)
                                                    : (cur_rep.min_slack_ns - 0.005));
                const double tns_tol   = std::max(0.05, std::abs(cur_rep.tns_ns) * 0.005);
                for (const auto& band : kRecoveryBands) {
                    const double margin = band.margin;
                    std::vector<std::pair<size_t, std::string>> saved;
                    saved.reserve(4096);

                    const double slack_guard = std::max(kRecoveryWnsFloorNs, std::min(0.030, margin * 0.4));
                    for (size_t cid = 0; cid < mod.cells.size(); ++cid) {
                        const double sl = cur_rep.cell_slack[cid];
                        if (sl <= margin || sl > 1e15) continue;

                        auto& c = mod.cells[cid];
                        if (c.kind != CellKind::TargetCell) continue;
                        const auto* cur_lc = lib_.find_cell(c.type_name);
                        if (!cur_lc || cur_lc->is_clock_gate) continue;
                        const auto& fam = get_family(c.type_name);
                        if (fam.size() <= 1) continue;

                        const int cur_vt     = vt_tier(cur_lc->name);
                        const double load_pf = std::max(0.0005, cur_rep.cell_load[cid]);
                        const double in_sl   = std::max(0.015, cur_rep.cell_in_slew[cid]);
                        const double cur_d   = est_cell_delay(*cur_lc, load_pf, in_sl);
                        const double budget  = band.budget_cap * (sl - slack_guard);
                        const LibertyCell* best_down = nullptr;
                        double best_down_area = std::numeric_limits<double>::infinity();
                        int    best_down_vt   = -1;
                        double best_down_d    = std::numeric_limits<double>::infinity();
                        for (const auto* cand : fam) {
                            if (cand == cur_lc) continue;
                            const int cand_vt = vt_tier(cand->name);
                            const bool strictly_smaller = (cand->area + 1e-6 < cur_lc->area);
                            const bool same_area_higher_vt =
                                (std::abs(cand->area - cur_lc->area) <= 1e-6 && cand_vt > cur_vt);
                            if (!strictly_smaller && !same_area_higher_vt) continue;

                            const double cand_d = est_cell_delay(*cand, load_pf, in_sl);
                            if (cand_d - cur_d > budget) continue;
                            const double cand_mc = cand->max_output_capacitance();
                            if (cfg_.enable_slew_buffering && cand_mc > 0.0 && load_pf > cand_mc) {
                                continue;
                            }
                            if (cfg_.enable_slew_buffering && cfg_.max_transition_ns > 0.0 &&
                                est_cell_slew(*cand, load_pf, in_sl) > cfg_.max_transition_ns) {
                                continue;
                            }
                            const double base_d = cand->typical_delay(0.005);
                            // Allow slightly higher single-stage delay on deep-positive-slack
                            // paths (still strictly guarded by max_cap & max_transition above)
                            // so non-critical X2/X4 cells downsize cleanly to X1.
                            const double max_cand_d =
                                cur_lc->is_sequential
                                    ? 0.28
                                    : std::max(base_d * 2.5, std::min(0.36, 0.14 + 0.14 * sl));
                            if (cand_d > max_cand_d) continue;

                            // Minimize area first; on equal area prefer higher Vt (lower leakage),
                            // then FASTEST drive (e.g. D1 over same-area slow D0!).
                            bool better = false;
                            if (!best_down || cand->area + 1e-6 < best_down_area) {
                                better = true;
                            } else if (std::abs(cand->area - best_down_area) <= 1e-6) {
                                if (cand_vt > best_down_vt) better = true;
                                else if (cand_vt == best_down_vt && cand_d + 1e-6 < best_down_d) better = true;
                            }
                            if (better) {
                                best_down      = cand;
                                best_down_area = cand->area;
                                best_down_vt   = cand_vt;
                                best_down_d    = cand_d;
                            }
                        }

                        if (best_down) {
                            saved.emplace_back(cid, c.type_name);
                            c.type_name = best_down->name;
                        }
                    }

                    if (saved.empty()) continue;

                    auto trial = sta::analyze(mod, lib_, cfg_.sta_cfg);
                    if (trial.ok && trial.min_slack_ns >= wns_floor &&
                        trial.tns_ns >= cur_rep.tns_ns - tns_tol) {
                        cur_rep = std::move(trial);
                        last_stats_.downsized_cells += static_cast<uint32_t>(saved.size());
                        res.changed = true;
                    } else if (trial.ok) {
                        // Progressive selective rollback: restore only cells whose slack fell
                        // below an escalating floor (keeps thousands of safe downsizes intact!).
                        const std::array<double, 3> rb_floors = {
                            std::max(0.06, margin * 0.35),
                            std::max(0.18, margin * 0.65),
                            std::max(0.45, margin * 0.85),
                        };
                        std::vector<std::pair<size_t, std::string>> active = std::move(saved);
                        bool accepted = false;
                        for (double rbf : rb_floors) {
                            std::vector<std::pair<size_t, std::string>> still_active;
                            still_active.reserve(active.size());
                            for (const auto& [cid, old_name] : active) {
                                if (trial.cell_slack[cid] < rbf ||
                                    trial.cell_slack[cid] < cur_rep.cell_slack[cid] - 0.10) {
                                    mod.cells[cid].type_name = old_name;
                                } else {
                                    still_active.emplace_back(cid, old_name);
                                }
                            }
                            active = std::move(still_active);
                            if (active.empty()) break;
                            trial = sta::analyze(mod, lib_, cfg_.sta_cfg);
                            if (trial.ok && trial.min_slack_ns >= wns_floor &&
                                trial.tns_ns >= cur_rep.tns_ns - tns_tol) {
                                cur_rep = std::move(trial);
                                last_stats_.downsized_cells += static_cast<uint32_t>(active.size());
                                res.changed = true;
                                accepted = true;
                                break;
                            }
                        }
                        if (!accepted) {
                            for (const auto& [cid, old_name] : active) {
                                mod.cells[cid].type_name = old_name;
                            }
                        }
                    } else {
                        for (const auto& [cid, old_name] : saved) {
                            mod.cells[cid].type_name = old_name;
                        }
                    }
                }

                // Phase 2A.5: Relative-slack & tight-margin over-drive area/HVT recovery.
                // Absolute bands above stop at `sl > +0.04 ns`, so tight designs that finish near
                // `0.00..+0.04 ns` or slightly violating (`min_slack < 0`) leave 100% of upsized
                // D2/D4/D6 cells unrecovered—even on off-critical cones with >40 ps of headroom
                // above WNS. Recover those cells cleanly while protecting WNS (within 2 ps on
                // violating designs, or >= wns_floor on closed designs) and TNS (within 2%).
                {
                    struct RelBand { double min_rel_slack; double budget_frac; double min_area_mult; };
                    // Descending relative-slack bands: shed heavily upsized (D4/D6+) cells first
                    // on deep off-WNS cones, then trim moderate D2+ cells down to +15 ps above WNS.
                    static constexpr std::array<RelBand, 5> kRelBands = {{
                        {0.18, 0.25, 1.15},
                        {0.09, 0.20, 1.20},
                        {0.05, 0.16, 1.25},
                        {0.025, 0.14, 1.35},
                        {0.015, 0.12, 1.15},
                    }};
                    const double rel_wns_floor = (cur_rep.min_slack_ns >= 0.0)
                                                     ? wns_floor
                                                     : (cur_rep.min_slack_ns - 0.002);
                    const double rel_tns_tol   = (cur_rep.min_slack_ns >= 0.0)
                                                     ? tns_tol
                                                     : std::max(0.03, std::abs(cur_rep.tns_ns) * 0.02);

                    for (const auto& rb : kRelBands) {
                        std::vector<std::pair<size_t, std::string>> saved;
                        saved.reserve(2048);

                        // Predecessor output resistance cache so downsizing accounts for the
                        // predecessor load relief `pred_rdrv * (cand_cin - cur_cin) < 0`.
                        std::unordered_map<uint32_t, double> pred_rdrv_cache;
                        auto get_pred_rdrv_rel = [&](size_t cid) -> double {
                            constexpr double kPiRdrv = 0.50; // low-impedance PI driver R_eff (ns/pF)
                            if (cid >= cur_rep.cell_crit_pred.size()) return kPiRdrv;
                            const uint32_t pcid = cur_rep.cell_crit_pred[cid];
                            if (pcid >= mod.cells.size()) return kPiRdrv;
                            auto it = pred_rdrv_cache.find(pcid);
                            if (it != pred_rdrv_cache.end()) return it->second;
                            const LibertyCell* plc = lib_.find_cell(mod.cells[pcid].type_name);
                            double r = kPiRdrv;
                            if (plc) {
                                const double pload = std::max(0.0005, cur_rep.cell_load[pcid]);
                                const double pinsl = std::max(0.015, cur_rep.cell_in_slew[pcid]);
                                const std::string& ppin = (pcid < cur_rep.cell_crit_pin.size())
                                                              ? cur_rep.cell_crit_pin[pcid]
                                                              : std::string{};
                                r = est_driver_r_eff(*plc, ppin, pload, pinsl, 0.25);
                            }
                            pred_rdrv_cache.emplace(pcid, r);
                            return r;
                        };
                        // Conservative 0.50 credit for predecessor cap relief avoids over-optimism
                        // when sibling fanout cells are downsized simultaneously in one batch.
                        constexpr double kRelPredReliefFactor = 0.50;

                        const double cur_min_sl = cur_rep.min_slack_ns;
                        for (size_t cid = 0; cid < mod.cells.size(); ++cid) {
                            const double sl = cur_rep.cell_slack[cid];
                            if (sl > 1e15) continue;
                            // On closed designs, never touch cells at or below the signoff floor.
                            if (cur_min_sl >= 0.0 && sl <= rel_wns_floor + 0.005) continue;
                            const double rel_sl = sl - cur_min_sl;
                            if (rel_sl < rb.min_rel_slack) continue;

                            auto& c = mod.cells[cid];
                            if (c.kind != CellKind::TargetCell) continue;
                            const auto* cur_lc = lib_.find_cell(c.type_name);
                            if (!cur_lc || cur_lc->is_clock_gate) continue;
                            const auto& fam = get_family(c.type_name);
                            if (fam.size() <= 1) continue;

                            double min_fam_area = std::numeric_limits<double>::infinity();
                            for (const auto* f : fam) min_fam_area = std::min(min_fam_area, f->area);
                            const bool is_upsized = (cur_lc->area > min_fam_area * rb.min_area_mult);
                            const int cur_vt = vt_tier(cur_lc->name);
                            // Allow HVT swap on positive-slack cells (`sl > rel_wns_floor + 0.005`)
                            // or well-off-WNS cones (`rel_sl >= 0.05`) as well as downsizing upsized cells.
                            const bool allow_hvt =
                                (cur_vt < 3) &&
                                ((cur_min_sl >= 0.0 && sl > rel_wns_floor + 0.005) || rel_sl >= 0.05);
                            if (!is_upsized && !allow_hvt) continue;

                            const double load_pf = std::max(0.0005, cur_rep.cell_load[cid]);
                            const double in_sl   = std::max(0.015, cur_rep.cell_in_slew[cid]);
                            const double cur_d   = est_cell_delay(*cur_lc, load_pf, in_sl);
                            const double cur_cin = cell_avg_in_cap(*cur_lc);
                            const double in_rw   = (cid < cur_rep.cell_in_rwire.size())
                                                       ? cur_rep.cell_in_rwire[cid]
                                                       : 0.0;
                            const double pred_w  = cur_lc->is_sequential
                                                       ? 0.0
                                                       : (in_rw + get_pred_rdrv_rel(cid));
                            const double headroom = (cur_min_sl >= 0.0)
                                                        ? std::min(rel_sl, sl - rel_wns_floor)
                                                        : (rel_sl - 0.015);
                            if (headroom <= 0.005) continue;
                            const double budget  = rb.budget_frac * headroom;

                            const LibertyCell* best_down = nullptr;
                            double best_down_area = std::numeric_limits<double>::infinity();
                            int    best_down_vt   = -1;
                            double best_down_d    = std::numeric_limits<double>::infinity();
                            for (const auto* cand : fam) {
                                if (cand == cur_lc) continue;
                                const int cand_vt = vt_tier(cand->name);
                                const bool strictly_smaller = (cand->area + 1e-6 < cur_lc->area);
                                const bool same_area_higher_vt =
                                    (allow_hvt && std::abs(cand->area - cur_lc->area) <= 1e-6 &&
                                     cand_vt > cur_vt);
                                if (!strictly_smaller && !same_area_higher_vt) continue;

                                const double cand_d   = est_cell_delay(*cand, load_pf, in_sl);
                                const double cand_cin = cell_avg_in_cap(*cand);
                                const double net_delta =
                                    (cand_d - cur_d) +
                                    kRelPredReliefFactor * pred_w * (cand_cin - cur_cin);
                                if (net_delta > budget) continue;
                                // Keep a 0.90x max_cap / max_transition guardband during batch
                                // downsizing so simultaneous upstream+downstream downsizes never
                                // push a net across DRC limits in PrimeTime signoff.
                                constexpr double kRelRecoveryDrcMargin = 0.90;
                                const double cand_mc = cand->max_output_capacitance();
                                if (cfg_.enable_slew_buffering && cand_mc > 0.0 &&
                                    load_pf > cand_mc * kRelRecoveryDrcMargin) {
                                    continue;
                                }
                                if (cfg_.enable_slew_buffering && cfg_.max_transition_ns > 0.0 &&
                                    est_cell_slew(*cand, load_pf, in_sl) >
                                        cfg_.max_transition_ns * kRelRecoveryDrcMargin) {
                                    continue;
                                }
                                // Keep one-step downsizing smooth on tight cones (`cand->area >= 0.45 * cur`).
                                if (strictly_smaller && rel_sl < 0.12 && cand->area < cur_lc->area * 0.42) {
                                    continue;
                                }
                                bool better = false;
                                if (!best_down || cand->area + 1e-6 < best_down_area) {
                                    better = true;
                                } else if (std::abs(cand->area - best_down_area) <= 1e-6) {
                                    if (cand_vt > best_down_vt) better = true;
                                    else if (cand_vt == best_down_vt && cand_d + 1e-6 < best_down_d) better = true;
                                }
                                if (better) {
                                    best_down      = cand;
                                    best_down_area = cand->area;
                                    best_down_vt   = cand_vt;
                                    best_down_d    = cand_d;
                                }
                            }
                            if (best_down) {
                                saved.emplace_back(cid, c.type_name);
                                c.type_name = best_down->name;
                            }
                        }

                        if (saved.empty()) continue;

                        auto trial = sta::analyze(mod, lib_, cfg_.sta_cfg);
                        if (trial.ok && trial.min_slack_ns >= rel_wns_floor &&
                            trial.tns_ns >= cur_rep.tns_ns - rel_tns_tol) {
                            cur_rep = std::move(trial);
                            last_stats_.downsized_cells += static_cast<uint32_t>(saved.size());
                            res.changed = true;
                        } else if (trial.ok) {
                            // Selective rollback: revert only cells whose slack dropped too close
                            // to WNS or lost significant slack, keeping safe downsizes intact.
                            const std::array<double, 3> rel_rb_floors = {
                                cur_min_sl + std::max(0.015, rb.min_rel_slack * 0.40),
                                cur_min_sl + std::max(0.030, rb.min_rel_slack * 0.70),
                                cur_min_sl + std::max(0.050, rb.min_rel_slack * 0.90),
                            };
                            std::vector<std::pair<size_t, std::string>> active = std::move(saved);
                            bool accepted = false;
                            for (double rbf : rel_rb_floors) {
                                std::vector<std::pair<size_t, std::string>> still_active;
                                still_active.reserve(active.size());
                                for (const auto& [cid, old_name] : active) {
                                    if (trial.cell_slack[cid] < rbf ||
                                        trial.cell_slack[cid] < cur_rep.cell_slack[cid] - 0.030) {
                                        mod.cells[cid].type_name = old_name;
                                    } else {
                                        still_active.emplace_back(cid, old_name);
                                    }
                                }
                                active = std::move(still_active);
                                if (active.empty()) break;
                                trial = sta::analyze(mod, lib_, cfg_.sta_cfg);
                                if (trial.ok && trial.min_slack_ns >= rel_wns_floor &&
                                    trial.tns_ns >= cur_rep.tns_ns - rel_tns_tol) {
                                    cur_rep = std::move(trial);
                                    last_stats_.downsized_cells += static_cast<uint32_t>(active.size());
                                    res.changed = true;
                                    accepted = true;
                                    break;
                                }
                            }
                            if (!accepted) {
                                for (const auto& [cid, old_name] : active) {
                                    mod.cells[cid].type_name = old_name;
                                }
                            }
                        } else {
                            for (const auto& [cid, old_name] : saved) {
                                mod.cells[cid].type_name = old_name;
                            }
                        }
                    }
                }

                // Phase 2A.75: Exact Incremental-STA Cell-by-Cell Over-Drive & Multi-Vt Recovery.
                // Batch bands (Phase 2A / 2A.5) cannot safely reclaim individual oversized D2/D4/D6
                // cells on tight or negative-slack cones (`rel_sl < 25 ps`) because changing 500
                // near-critical cells simultaneously causes batch interference. Using dirty-cone
                // IncrementalSta, Sweep 1 reclaims ALL excess-area cells (D8/D6/D4 -> D2 -> D1 -> D0)
                // in descending excess-area order so D2 cells are never starved behind D4 cells,
                // and Sweep 2 swaps remaining positive/off-WNS LVT cells to HVT for leakage savings.
                // Probe budget scales by module size (3000 probes for <=10k cells, ~0.2-0.5s;
                // 1000 probes for 10k..20k cells) while 200k-cell SoCs stay fast via batch Phase 2A.
                constexpr size_t   kIncrRecoveryMaxCells     = 20000u;
                constexpr size_t   kIncrRecoverySmallCells   = 10000u;
                constexpr uint32_t kIncrRecoverySmallProbes  = 3000u;
                constexpr uint32_t kIncrRecoveryMedProbes    = 1000u;
                constexpr uint32_t kIncrRecoveryHvtMinProbes = 600u;  // dedicated budget for Sweep 2 HVT swaps
                constexpr double   kIncrRecoveryDrcMargin    = 0.90;
                constexpr double   kIncrRecoveryWnsTolNs     = 0.001; // <= 1 ps WNS noise tolerance
                if (mod.cells.size() <= kIncrRecoveryMaxCells) {
                    const uint32_t area_probe_budget =
                        (mod.cells.size() <= kIncrRecoverySmallCells)
                            ? kIncrRecoverySmallProbes
                            : kIncrRecoveryMedProbes;
                    struct CandCell {
                        size_t cid;
                        double excess_area;
                        double slack;
                    };
                    std::vector<CandCell> area_cands;
                    std::vector<CandCell> vt_cands;
                    area_cands.reserve(mod.cells.size() / 4);
                    vt_cands.reserve(mod.cells.size() / 4);
                    for (size_t cid = 0; cid < mod.cells.size(); ++cid) {
                        const double sl = (cid < cur_rep.cell_slack.size()) ? cur_rep.cell_slack[cid] : 1e30;
                        if (sl > 1e15) continue;
                        const Cell& c = mod.cells[cid];
                        if (c.kind != CellKind::TargetCell) continue;
                        const LibertyCell* cur_lc = lib_.find_cell(c.type_name);
                        if (!cur_lc || cur_lc->is_clock_gate) continue;
                        const auto& fam = get_family(c.type_name);
                        if (fam.size() <= 1) continue;
                        double min_fam_area = std::numeric_limits<double>::infinity();
                        for (const auto* f : fam) min_fam_area = std::min(min_fam_area, f->area);
                        const double excess = cur_lc->area - min_fam_area;
                        if (excess > 1e-4) {
                            area_cands.push_back(CandCell{cid, excess, sl});
                        } else if (vt_tier(cur_lc->name) < 3 && sl > wns_floor + 0.005) {
                            vt_cands.push_back(CandCell{cid, 0.0, sl});
                        }
                    }

                    if (!area_cands.empty() || !vt_cands.empty()) {
                        // Sweep 1: largest excess-area cells first (D8/D6/D4 -> D2 -> D1 -> D0).
                        std::sort(area_cands.begin(), area_cands.end(), [](const CandCell& a, const CandCell& b) {
                            if (std::abs(a.excess_area - b.excess_area) > 1e-4) {
                                return a.excess_area > b.excess_area;
                            }
                            return a.slack > b.slack;
                        });
                        // Sweep 2: highest-slack LVT cells first for maximum HVT hit rate.
                        std::sort(vt_cands.begin(), vt_cands.end(), [](const CandCell& a, const CandCell& b) {
                            return a.slack > b.slack;
                        });

                        sta::IncrementalSta ista(mod, lib_, cfg_.sta_cfg);
                        const double sta_tns_tol = std::max(0.02, std::abs(cur_rep.tns_ns) * 0.02);
                        const bool ista_matches =
                            (std::abs(ista.min_slack_ns() - cur_rep.min_slack_ns) <= 0.002) &&
                            (std::abs(ista.tns_ns() - cur_rep.tns_ns) <= sta_tns_tol);

                        if (ista_matches) {
                            const double inc_wns_floor =
                                (cur_rep.min_slack_ns >= kRecoveryWnsFloorNs)
                                    ? kRecoveryWnsFloorNs
                                    : (cur_rep.min_slack_ns - kIncrRecoveryWnsTolNs);
                            const double inc_tns_floor =
                                (cur_rep.min_slack_ns >= 0.0)
                                    ? -1e-6
                                    : (cur_rep.tns_ns - std::max(0.02, std::abs(cur_rep.tns_ns) * 0.02));

                            std::unordered_map<size_t, std::string> orig_snapshot;
                            orig_snapshot.reserve(area_cands.size() + vt_cands.size());
                            uint32_t accepted_cnt = 0;

                            auto record_orig = [&](size_t cid, const std::string& orig) {
                                orig_snapshot.emplace(cid, orig);
                            };

                            auto try_downsize_list = [&](const std::vector<CandCell>& list,
                                                         uint32_t max_probes,
                                                         bool allow_area_step,
                                                         bool allow_vt_step) {
                                uint32_t probes = 0;
                                for (const auto& cc : list) {
                                    if (probes >= max_probes) break;
                                    const size_t cid = cc.cid;
                                    Cell& c = mod.cells[cid];
                                    const auto& fam = get_family(c.type_name);
                                    const double load_pf = std::max(0.0005, cur_rep.cell_load[cid]);
                                    const double in_sl   = std::max(0.015, cur_rep.cell_in_slew[cid]);
                                    const std::string cell_orig = c.type_name;
                                    bool cell_changed = false;

                                    // Up to 4 tiers (e.g. D6 -> D4 -> D2 -> D1 -> D0) per cell.
                                    constexpr int kMaxStepsPerCell = 4;
                                    for (int step = 0; step < kMaxStepsPerCell && probes < max_probes; ++step) {
                                        const LibertyCell* cur_lc = lib_.find_cell(c.type_name);
                                        if (!cur_lc) break;
                                        const int cur_vt = vt_tier(cur_lc->name);
                                        const double cur_sl = ista.cell_slack(static_cast<CellId>(cid));
                                        const bool can_vt = allow_vt_step && (cur_vt < 3 && cur_sl > inc_wns_floor + 0.005);

                                        const LibertyCell* next_lc = nullptr;
                                        if (allow_area_step) {
                                            double best_smaller_area = -1.0;
                                            double best_smaller_d    = std::numeric_limits<double>::infinity();
                                            int    best_smaller_vt   = -1;
                                            for (const auto* cand : fam) {
                                                if (cand == cur_lc) continue;
                                                if (cand->area + 1e-6 >= cur_lc->area) continue;
                                                const double cand_mc = cand->max_output_capacitance();
                                                if (cfg_.enable_slew_buffering && cand_mc > 0.0 &&
                                                    load_pf > cand_mc * kIncrRecoveryDrcMargin) {
                                                    continue;
                                                }
                                                if (cfg_.enable_slew_buffering && cfg_.max_transition_ns > 0.0 &&
                                                    est_cell_slew(*cand, load_pf, in_sl) >
                                                        cfg_.max_transition_ns * kIncrRecoveryDrcMargin) {
                                                    continue;
                                                }
                                                const double cd = est_cell_delay(*cand, load_pf, in_sl);
                                                const int cvt   = vt_tier(cand->name);
                                                if (!next_lc || cand->area > best_smaller_area + 1e-6 ||
                                                    (std::abs(cand->area - best_smaller_area) <= 1e-6 &&
                                                     (cd + 1e-6 < best_smaller_d ||
                                                      (std::abs(cd - best_smaller_d) <= 1e-6 && cvt > best_smaller_vt)))) {
                                                    next_lc           = cand;
                                                    best_smaller_area = cand->area;
                                                    best_smaller_d    = cd;
                                                    best_smaller_vt   = cvt;
                                                }
                                            }
                                        }
                                        if (!next_lc && can_vt) {
                                            int best_vt = cur_vt;
                                            double best_d = std::numeric_limits<double>::infinity();
                                            for (const auto* cand : fam) {
                                                if (cand == cur_lc) continue;
                                                if (std::abs(cand->area - cur_lc->area) > 1e-6) continue;
                                                const int cvt = vt_tier(cand->name);
                                                if (cvt <= cur_vt) continue;
                                                const double cand_mc = cand->max_output_capacitance();
                                                if (cfg_.enable_slew_buffering && cand_mc > 0.0 &&
                                                    load_pf > cand_mc * kIncrRecoveryDrcMargin) {
                                                    continue;
                                                }
                                                if (cfg_.enable_slew_buffering && cfg_.max_transition_ns > 0.0 &&
                                                    est_cell_slew(*cand, load_pf, in_sl) >
                                                        cfg_.max_transition_ns * kIncrRecoveryDrcMargin) {
                                                    continue;
                                                }
                                                const double cd = est_cell_delay(*cand, load_pf, in_sl);
                                                if (cvt > best_vt || (cvt == best_vt && cd < best_d)) {
                                                    next_lc = cand;
                                                    best_vt = cvt;
                                                    best_d  = cd;
                                                }
                                            }
                                        }
                                        if (!next_lc) break;

                                        const std::string prev_name = c.type_name;
                                        c.type_name = next_lc->name;
                                        ista.update_cell_type(static_cast<CellId>(cid), c.type_name);
                                        ++probes;

                                        if (ista.min_slack_ns() >= inc_wns_floor &&
                                            ista.tns_ns() >= inc_tns_floor) {
                                            cell_changed = true;
                                            ++accepted_cnt;
                                        } else {
                                            c.type_name = prev_name;
                                            ista.update_cell_type(static_cast<CellId>(cid), prev_name);
                                            break;
                                        }
                                    }
                                    if (cell_changed) record_orig(cid, cell_orig);
                                }
                                return probes;
                            };

                            // Sweep 1: strictly excess-area downsizing (D8/D6/D4 -> D2 -> D1 -> D0).
                            const uint32_t used_area =
                                try_downsize_list(area_cands, area_probe_budget, true, false);
                            // Sweep 2: equal-area multi-Vt HVT recovery on remaining positive/off-WNS cells.
                            const uint32_t vt_budget = std::max(
                                kIncrRecoveryHvtMinProbes,
                                (area_probe_budget > used_area) ? (area_probe_budget - used_area) : 0u);
                            // Include cells that reached min-area during Sweep 1 as HVT candidates too.
                            for (const auto& cc : area_cands) {
                                if (vt_tier(mod.cells[cc.cid].type_name) < 3) {
                                    vt_cands.push_back(cc);
                                }
                            }
                            try_downsize_list(vt_cands, vt_budget, false, true);

                            if (!orig_snapshot.empty()) {
                                auto verify_rep = sta::analyze(mod, lib_, cfg_.sta_cfg);
                                if (verify_rep.ok &&
                                    verify_rep.min_slack_ns >= inc_wns_floor - 0.002 &&
                                    verify_rep.tns_ns >= inc_tns_floor - 0.02) {
                                    cur_rep = std::move(verify_rep);
                                    last_stats_.downsized_cells += accepted_cnt;
                                    res.changed = true;
                                } else {
                                    for (const auto& [cid, old_name] : orig_snapshot) {
                                        mod.cells[cid].type_name = old_name;
                                    }
                                }
                            }
                        }
                    }
                }

                // Phase 2B: Safe positive-slack redundant-buffer removal.
                // Removes pure BUF_* cells on deep-positive-slack nets when bypassing them keeps
                // the upstream driver within 90% of max_capacitance and max_transition and never
                // degrades WNS/TNS (recovers unnecessary buffers from ABC / HFN / slew passes).
                {
                    // Guardrail margins: 0.25 ns minimum slack and 0.90x cap/slew ceiling keep
                    // DRC violations at zero in PrimeTime even under slight wire-load differences.
                    constexpr double kBufBypassMinSlackNs = 0.25;
                    constexpr double kBufBypassDrcMargin  = 0.90;
                    constexpr double kBufBypassDelayFrac  = 0.20;

                    std::unordered_set<BitKey, BitKeyHash> protected_bits;
                    for (const auto& w : mod.wires) {
                        if (w.port_dir != PortDir::None || w.formal_cut) {
                            for (uint32_t b = 0; b < w.width; ++b) {
                                protected_bits.insert(BitKey{w.id, b});
                            }
                        }
                    }
                    for (const auto& conn : mod.connections) {
                        for (const auto& sb : conn.lhs.to_bits()) {
                            if (sb.is_wire()) protected_bits.insert(BitKey{*sb.wire, sb.offset});
                        }
                        for (const auto& sb : conn.rhs.to_bits()) {
                            if (sb.is_wire()) protected_bits.insert(BitKey{*sb.wire, sb.offset});
                        }
                    }

                    struct PinSink { size_t cid; std::string pin; uint32_t bit_idx; };
                    std::unordered_map<BitKey, size_t, BitKeyHash> drv_of_bit;
                    std::unordered_map<BitKey, std::vector<PinSink>, BitKeyHash> sinks_of_bit;
                    drv_of_bit.reserve(mod.cells.size());
                    sinks_of_bit.reserve(mod.cells.size());
                    for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                        const Cell& c = mod.cells[ci];
                        if (c.kind != CellKind::TargetCell && c.kind != CellKind::Instance) continue;
                        const LibertyCell* lc = lib_.find_cell(c.type_name);
                        if (!lc) continue;
                        for (const auto& p : lc->pins) {
                            auto pit = c.ports.find(p.name);
                            if (pit == c.ports.end() || pit->second.empty()) continue;
                            auto bits = pit->second.to_bits();
                            for (uint32_t bi = 0; bi < bits.size(); ++bi) {
                                if (!bits[bi].is_wire()) continue;
                                BitKey bk{*bits[bi].wire, bits[bi].offset};
                                if (p.direction == PinDir::Output) {
                                    drv_of_bit[bk] = ci;
                                } else if (p.direction == PinDir::Input) {
                                    if (p.is_clock) protected_bits.insert(bk);
                                    sinks_of_bit[bk].push_back(PinSink{ci, p.name, bi});
                                }
                            }
                        }
                    }

                    auto is_pure_buf = [](const LibertyCell* lc) -> bool {
                        if (!lc || lc->is_sequential || lc->is_clock_gate || lc->is_macro) return false;
                        auto ins = lc->comb_input_names();
                        if (ins.size() != 1 || !lc->primary_output()) return false;
                        auto tt = lc->comb_truth_table();
                        return tt.has_value() && *tt == 0xAAAAu;
                    };

                    std::vector<bool> bypassed(mod.cells.size(), false);
                    std::vector<double> extra_load(mod.cells.size(), 0.0);
                    struct RewireRec { size_t sink_cid; std::string pin; uint32_t bit_idx; SigBit old_b; SigBit new_b; };
                    std::vector<RewireRec> rewires;
                    uint32_t bypass_cnt = 0;

                    for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                        if (ci >= cur_rep.cell_slack.size()) continue;
                        const double buf_sl = cur_rep.cell_slack[ci];
                        if (buf_sl > 1e15) continue;
                        const Cell& bc = mod.cells[ci];
                        if (bc.kind != CellKind::TargetCell) continue;
                        const LibertyCell* blc = lib_.find_cell(bc.type_name);
                        if (!is_pure_buf(blc)) continue;

                        const std::string in_pin  = blc->comb_input_names()[0];
                        const std::string out_pin = blc->primary_output()->name;
                        auto ipit = bc.ports.find(in_pin);
                        auto opit = bc.ports.find(out_pin);
                        if (ipit == bc.ports.end() || opit == bc.ports.end() ||
                            ipit->second.empty() || opit->second.empty()) continue;
                        const SigBit in_b  = ipit->second.bit(0);
                        const SigBit out_b = opit->second.bit(0);
                        if (!in_b.is_wire() || !out_b.is_wire()) continue;
                        const BitKey in_k{*in_b.wire, in_b.offset};
                        const BitKey out_k{*out_b.wire, out_b.offset};
                        if (protected_bits.contains(out_k) || protected_bits.contains(in_k)) continue;

                        auto sit = sinks_of_bit.find(out_k);
                        if (buf_sl < kBufBypassMinSlackNs) continue;

                        auto dit = drv_of_bit.find(in_k);
                        if (dit == drv_of_bit.end()) continue;
                        const size_t drv_cid = dit->second;
                        if (drv_cid == ci || bypassed[drv_cid] || drv_cid >= cur_rep.cell_slack.size()) continue;
                        const double drv_sl = cur_rep.cell_slack[drv_cid];
                        if (drv_sl > 1e15 || drv_sl < kBufBypassMinSlackNs) continue;

                        const Cell& dc = mod.cells[drv_cid];
                        if (dc.kind != CellKind::TargetCell) continue;
                        const LibertyCell* dlc = lib_.find_cell(dc.type_name);
                        if (!dlc || dlc->is_clock_gate || dlc->is_macro) continue;

                        const LibertyPin* bip = blc->find_pin(in_pin);
                        const double buf_in_cap   = (bip && bip->capacitance > 0.0) ? bip->capacitance : 0.001;
                        const double buf_out_load = cur_rep.cell_load[ci];
                        const double drv_base_ld  = std::max(0.0005, cur_rep.cell_load[drv_cid]);
                        const double new_load     = std::max(0.0005, drv_base_ld + extra_load[drv_cid] - buf_in_cap + buf_out_load);
                        const double drv_mc       = dlc->max_output_capacitance();
                        if (drv_mc > 0.0 && new_load > drv_mc * kBufBypassDrcMargin) continue;

                        const double drv_in_sl = std::max(0.015, cur_rep.cell_in_slew[drv_cid]);
                        if (cfg_.enable_slew_buffering && cfg_.max_transition_ns > 0.0 &&
                            est_cell_slew(*dlc, new_load, drv_in_sl) > cfg_.max_transition_ns * kBufBypassDrcMargin) {
                            continue;
                        }
                        {
                            const double old_d = est_cell_delay(*dlc, drv_base_ld + extra_load[drv_cid], drv_in_sl);
                            const double new_d = est_cell_delay(*dlc, new_load, drv_in_sl);
                            if (new_d - old_d > kBufBypassDelayFrac * std::min(drv_sl, buf_sl)) continue;
                        }

                        // Ensure no sink of this buffer is already bypassed (keep rewiring 1-hop exact).
                        bool ok_sinks = true;
                        if (sit != sinks_of_bit.end()) {
                            for (const auto& sk : sit->second) {
                                if (sk.cid == ci || bypassed[sk.cid]) { ok_sinks = false; break; }
                            }
                        }
                        if (!ok_sinks) continue;

                        bypassed[ci] = true;
                        extra_load[drv_cid] += (buf_out_load - buf_in_cap);
                        ++bypass_cnt;
                        if (sit != sinks_of_bit.end()) {
                            for (const auto& sk : sit->second) {
                                rewires.push_back(RewireRec{sk.cid, sk.pin, sk.bit_idx, out_b, in_b});
                            }
                        }
                    }

                    if (bypass_cnt > 0) {
                        auto apply_bit = [&](size_t cid, const std::string& pin, uint32_t bidx, const SigBit& val) {
                            SigSpec& sig = mod.cells[cid].ports[pin];
                            if (sig.width() <= 1) {
                                sig = SigSpec(val);
                            } else {
                                auto bits = sig.to_bits();
                                if (bidx < bits.size()) bits[bidx] = val;
                                sig = SigSpec::from_bits(bits);
                            }
                        };
                        for (const auto& rw : rewires) {
                            apply_bit(rw.sink_cid, rw.pin, rw.bit_idx, rw.new_b);
                        }
                        std::vector<Cell> orig_cells = mod.cells;
                        std::vector<Cell> kept;
                        kept.reserve(mod.cells.size() - bypass_cnt);
                        for (size_t ci = 0; ci < mod.cells.size(); ++ci) {
                            if (!bypassed[ci]) kept.push_back(std::move(mod.cells[ci]));
                        }
                        mod.cells = std::move(kept);
                        mod.rebuild_indices();

                        auto trial = sta::analyze(mod, lib_, cfg_.sta_cfg);
                        if (trial.ok && trial.min_slack_ns >= wns_floor &&
                            trial.tns_ns >= cur_rep.tns_ns - tns_tol) {
                            cur_rep = std::move(trial);
                            last_stats_.buffers_removed += bypass_cnt;
                            res.changed = true;
                        } else {
                            mod.cells = std::move(orig_cells);
                            for (const auto& rw : rewires) {
                                apply_bit(rw.sink_cid, rw.pin, rw.bit_idx, rw.old_b);
                            }
                            mod.rebuild_indices();
                        }
                    }
                }
            }
        }

        last_stats_.arrival_after_ns = cur_rep.worst_arrival_ns;
        last_stats_.slack_after_ns   = cur_rep.min_slack_ns;
        last_stats_.area_after       = cur_rep.total_area;
    }

    return res;
}

} // namespace neo::passes
